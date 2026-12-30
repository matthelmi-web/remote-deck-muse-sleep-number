"""Sleep Number firmness control for one explicitly selected dual-side bed."""
from __future__ import annotations

import asyncio
import concurrent.futures
import ctypes
import hashlib
import json
import os
from pathlib import Path
import secrets
import sys
import threading
import time
from ctypes import wintypes as wt

ROOT = Path(__file__).resolve().parent
CONFIG = ROOT / ".secrets" / "sleep_number.dpapi"
WHEEL = ROOT / "vendor" / "asyncsleepiq-1.9.2-py3-none-any.whl"
WHEEL_HASH = "579adf645f4749019b813afecfa1b0163cf9b701ff0c5600539c2f58db02a1c9"
SIDES = ("left", "right")


class BedError(Exception):
    """A display-safe status code. Never pass through a remote error message."""


class Blob(ctypes.Structure):
    _fields_ = [("size", wt.DWORD), ("data", ctypes.c_void_p)]


def protect(raw: bytes, *, decrypt=False) -> bytes:
    """Windows DPAPI, current-user scope. No passwords in process arguments."""
    buf = ctypes.create_string_buffer(raw)
    src, dst = Blob(len(raw), ctypes.addressof(buf)), Blob()
    lib = ctypes.WinDLL("crypt32", use_last_error=True)
    fn = lib.CryptUnprotectData if decrypt else lib.CryptProtectData
    fn.argtypes = [ctypes.POINTER(Blob), ctypes.c_void_p, ctypes.c_void_p,
                   ctypes.c_void_p, ctypes.c_void_p, wt.DWORD, ctypes.POINTER(Blob)]
    fn.restype = wt.BOOL
    free = ctypes.WinDLL("kernel32").LocalFree
    free.argtypes, free.restype = [ctypes.c_void_p], ctypes.c_void_p
    try:
        if not fn(ctypes.byref(src), None, None, None, None, 1, ctypes.byref(dst)):
            raise BedError("setup")
        return ctypes.string_at(dst.data, dst.size)
    finally:
        ctypes.memset(buf, 0, len(raw))
        if dst.data:
            ctypes.memset(dst.data, 0, dst.size)
            free(dst.data)


def save_config(config, path=CONFIG):
    protected = protect(json.dumps(config).encode("utf-8"))
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix("." + secrets.token_hex(6))
    try:
        tmp.write_bytes(protected)
        os.replace(tmp, path)
    finally:
        tmp.unlink(missing_ok=True)


def read_config(path=CONFIG):
    try:
        return json.loads(protect(path.read_bytes(), decrypt=True))
    except (OSError, ValueError):
        raise BedError("setup") from None


def valid_level(x):
    return type(x) is int and 5 <= x <= 100 and x % 5 == 0


def import_client():
    if hashlib.sha256(WHEEL.read_bytes()).hexdigest() != WHEEL_HASH:
        raise BedError("library")
    if str(WHEEL) not in sys.path:
        sys.path.insert(0, str(WHEEL))
    from asyncsleepiq.api import SleepIQAPI
    from asyncsleepiq.consts import LOGIN_COOKIE
    from asyncsleepiq.exceptions import SleepIQConnectionException, SleepIQLoginException
    return SleepIQAPI, LOGIN_COOKIE, SleepIQConnectionException, SleepIQLoginException


class CloudBed:
    """Use SleepIQ controls only. Never fetch sleep reports or sleeper profiles."""

    def __init__(self, config):
        self.config = config
        self.api = None
        self.bed = None
        self.fuzion = False

    async def close(self):
        if self.api:
            await self.api.close_session()
        self.api = self.bed = None

    async def connect(self):
        api_cls, cookie, transient, login_error = import_client()
        self.api = api_cls(self.config["email"], self.config["password"], login_method=cookie)
        try:
            await self.api.login()
            result = await self.api.get("bed", params={})
        except transient:
            raise BedError("offline") from None
        except login_error:
            raise BedError("login") from None
        beds = [b for b in result["beds"] if b.get("bedId") and b.get("sleeperLeftId")
                and b.get("sleeperRightId") and b["sleeperLeftId"] != b["sleeperRightId"]]
        if not beds:
            raise BedError("dual")
        return beds

    def select(self, beds, ident):
        from asyncsleepiq.bed import SleepIQBed
        from asyncsleepiq.fuzion.bed import SleepIQFuzionBed
        row = next((b for b in beds if b["bedId"] == ident), None)
        if row is None:
            raise BedError("select")
        self.fuzion = str(row.get("generation", "")).lower() == "fuzion"
        if self.fuzion:
            if not row.get("accountId"):
                raise BedError("select")
            self.api._account_id = row["accountId"]
        self.bed = (SleepIQFuzionBed if self.fuzion else SleepIQBed)(self.api, row)
        self.sides = {s.side_full.lower(): s for s in self.bed.sleepers}
        if set(self.sides) != set(SIDES):
            raise BedError("dual")

    async def levels(self):
        if self.bed is None:
            self.select(await self.connect(), self.config["bed"])
        if self.fuzion:
            values = {}
            for side in SIDES:
                state = await self.api.bamkey(self.bed.id, "GetSleepNumberControls", [side])
                moving, _, setting = state.split()
                if moving.lower() not in ("0", "false", "idle"):
                    raise BedError("busy")
                values[side] = int(setting)
        else:
            status = await self.api.get("bed/familyStatus", params={})
            row = next((b for b in status["beds"] if b["bedId"] == self.bed.id), None)
            if not row or row.get("isOnline") is False:
                raise BedError("offline")
            values = {}
            for side in SIDES:
                part = row.get(side + "Side") or {}
                if part.get("isAdjusting") or part.get("isAdjustingSleepNumber"):
                    raise BedError("busy")
                values[side] = part.get("sleepNumber")
        if not all(valid_level(v) for v in values.values()):
            raise BedError("reading")
        return values

    async def apply(self, side, level):
        if side not in SIDES or not valid_level(level):
            raise BedError("invalid")
        await self.sides[side].set_sleepnumber(level)


class BedController:
    """Serializes one pump, retains a login and rejects stale or replayed edits."""

    def __init__(self, path=CONFIG, factory=CloudBed, clock=time.monotonic):
        self.path, self.factory, self.clock = path, factory, clock
        self.lock = threading.Lock()
        self.worker = concurrent.futures.ThreadPoolExecutor(max_workers=1, thread_name_prefix="DeckBed")
        self.runner = None
        self.client = self.stamp = self.snapshot = None
        self.revision = ""
        self.valid_until = self.busy_until = 0

    def request(self, command=None):
        if command is not None and (
            not isinstance(command, dict) or set(command) != {"side", "value", "revision"}
            or command["side"] not in SIDES or not valid_level(command["value"])
            or not isinstance(command["revision"], str) or len(command["revision"]) != 16
        ):
            return {"ok": False, "error": "invalid"}
        if not self.lock.acquire(False):
            return {"ok": False, "error": "busy"}
        try:
            return self.worker.submit(self._run, command).result()
        finally:
            self.lock.release()

    def _run(self, command):
        if self.runner is None:
            self.runner = asyncio.Runner()
        return self.runner.run(self._bounded(command))

    async def _bounded(self, command):
        self._in_apply = False
        try:
            async with asyncio.timeout(20):
                return await self._execute(command)
        except BedError as exc:
            code = str(exc)
        except Exception:
            code = "uncertain" if (command and self._in_apply) else "offline"
        if code not in ("busy", "stale", "invalid"):
            await self._reset()
        return {"ok": False, "error": code}

    async def _reset(self):
        old, self.client = self.client, None
        self.revision = ""
        self.snapshot = None
        if old:
            try:
                await old.close()
            except Exception:
                pass

    async def _execute(self, command):
        try:
            stamp = hashlib.sha256(self.path.read_bytes()).digest()
        except OSError:
            raise BedError("setup") from None
        had_client = self.stamp == stamp and self.client is not None
        if not had_client:
            await self._reset()
            self.client = self.factory(read_config(self.path))
            self.stamp = stamp
        if command and (command["revision"] != self.revision or self.clock() > self.valid_until):
            raise BedError("stale")
        if command and self.clock() < self.busy_until:
            raise BedError("busy")
        self.revision = ""
        try:
            levels = await self.client.levels()
        except BedError as exc:
            if not had_client or str(exc) != "offline":
                raise
            saved_snapshot = self.snapshot
            await self._reset()
            self.client = self.factory(read_config(self.path))
            self.stamp = stamp
            self.snapshot = saved_snapshot
            levels = await self.client.levels()
        except Exception:
            if not had_client:
                raise
            saved_snapshot = self.snapshot
            await self._reset()
            self.client = self.factory(read_config(self.path))
            self.stamp = stamp
            self.snapshot = saved_snapshot
            levels = await self.client.levels()
        if command:
            side, value = command["side"], command["value"]
            if self.snapshot != levels:
                raise BedError("stale")
            if levels[side] != value:
                self.busy_until = self.clock() + 15
                self._in_apply = True
                await self.client.apply(side, value)
                self._in_apply = False
                # An accepted request is not a measured value. Read back on the next refresh.
                return {"ok": True, "sent": True, "side": side, "value": value}
        self.snapshot = levels.copy()
        self.revision = secrets.token_hex(8)
        self.valid_until = self.clock() + 120
        return {"ok": True, **levels, "revision": self.revision}

    def close(self):
        def finish():
            if self.runner:
                self.runner.run(self._reset())
                self.runner.close()
        self.worker.submit(finish).result()
        self.worker.shutdown()
