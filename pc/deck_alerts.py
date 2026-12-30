"""Local, content-free response and choice alerts for the paired Remote Deck."""
from __future__ import annotations

from dataclasses import dataclass
import json
from pathlib import Path
import secrets
import threading
import time


TEST_FLAG = Path(__file__).resolve().parent / "tts_work" / "deck_alert_test"
SOURCES = {
    "codex": (Path.home() / ".codex/sessions", "*/*/*/rollout*.jsonl"),
    "antigravity": (Path.home() / ".gemini/antigravity/brain",
                    "*/.system_generated/logs/transcript.jsonl"),
}


def event_kind(app, row):
    """Return an event category only. Never forward text, arguments, IDs or paths."""
    if not isinstance(row, dict):
        return None
    if app == "codex":
        p = row.get("payload")
        if not isinstance(p, dict):
            return None
        kind = p.get("type")
        if row.get("type") == "event_msg":
            if kind in ("task_started", "turn_aborted", "user_message"):
                return "clear"
            if kind == "task_complete" and p.get("last_agent_message"):
                return "ready"
            if kind in ("request_user_input", "exec_approval_request", "apply_patch_approval_request"):
                return "choice"
        if row.get("type") == "response_item":
            if kind == "message" and p.get("role") == "user":
                return "clear"
            if kind in ("function_call", "custom_tool_call") and p.get("name") in (
                "request_user_input", "request_user_input_async", "functions.request_user_input_async"
            ):
                return "choice"
        return None
    if app == "antigravity":
        if row.get("type") == "USER_INPUT":
            return "clear"
        if row.get("type") != "PLANNER_RESPONSE" or row.get("status") != "DONE":
            return None
        calls = row.get("tool_calls") or []
        if any(isinstance(c, dict) and c.get("name") == "ask_question" for c in calls):
            return "choice"
        if not calls and row.get("content"):
            return "ready"
    return None


@dataclass
class Cursor:
    offset: int
    stamp: int
    skip: bool = False
    overflow: bool = False


class DeckAlerts:
    """Follow new records only. Keep one pending event per conversation in RAM."""

    def __init__(self, push, sources=None, clock=time.monotonic, test_flag=TEST_FLAG):
        self.sources = SOURCES if sources is None else sources
        self.push = push
        self.clock = clock
        self.test_flag = test_flag
        self.lock = threading.Lock()
        self.pending = {}
        self.cursors = {}
        self.peer = None
        self.stop = threading.Event()
        self.scan(initial=True)

    def start(self):
        threading.Thread(target=self._watch, name="DeckReady", daemon=True).start()

    def _watch(self):
        while not self.stop.wait(1.0):
            try:
                self.scan()
            except (OSError, ValueError, TypeError, RecursionError):
                continue

    def _emit(self, app, key, kind):
        with self.lock:
            prior = self.pending.get(key)
            if kind == "clear":
                if not self.pending.pop(key, None):
                    return
            else:
                if prior and prior[2] == kind:
                    return
                if len(self.pending) >= 32:
                    self.pending.pop(next(iter(self.pending)))
                self.pending[key] = (secrets.token_hex(8), app, kind, self.clock())
            peer = self.peer
        if peer and self.clock() - peer[1] < 75:
            try:
                self.push(peer[0])
            except OSError:
                pass  # periodic HTTPS reconciliation still delivers the event

    def status(self, ip):
        now = self.clock()
        with self.lock:
            self.peer = (ip, now)
            self.pending = {k: v for k, v in self.pending.items() if now - v[3] < 1800}
            if not self.pending:
                return None
            # Keep a pending decision visible until it is dismissed or answered.
            id_, app, kind, _ = min(self.pending.values(), key=lambda v: (v[2] != "choice", v[3]))
            return {"id": id_, "app": app, "kind": kind, "count": len(self.pending)}

    def acknowledge(self, ident):
        # Acknowledgement only hides the alert. No app controls are invoked.
        with self.lock:
            self.pending = {k: v for k, v in self.pending.items() if v[0] != ident}

    def scan(self, initial=False):
        for app, (root, pattern) in self.sources.items():
            for path in root.glob(pattern):
                try:
                    st = path.stat()
                    cursor = self.cursors.get(path)
                    if initial:
                        with path.open("rb") as f:
                            head = f.readline(8192)
                        skip = app == "codex" and b'"subagent"' in head and b'"session_meta"' in head
                        self.cursors[path] = Cursor(st.st_size, st.st_mtime_ns, skip)
                        continue
                    if not cursor or st.st_size < cursor.offset:
                        cursor = self.cursors[path] = Cursor(0, 0)
                    if cursor.skip or (cursor.offset == st.st_size and cursor.stamp == st.st_mtime_ns):
                        continue
                    self._read(path, cursor, app)
                    cursor.stamp = st.st_mtime_ns
                except OSError:
                    continue
        if self.test_flag and self.test_flag.exists():
            self.test_flag.unlink(missing_ok=True)
            if not initial:
                self._emit("test", "test", "choice")

    def _read(self, path, cursor, app):
        # Ignore partial lines until complete, and skip large tool outputs in chunks.
        with path.open("rb") as src:
            src.seek(cursor.offset)
            while line := src.readline(512 * 1024):
                if not line.endswith(b"\n"):
                    if len(line) < 512 * 1024:
                        break
                    cursor.overflow = True
                    cursor.offset = src.tell()
                    continue
                cursor.offset = src.tell()
                if cursor.overflow:
                    cursor.overflow = False
                    continue
                if app == "codex" and b'"session_meta"' in line[:256] and b'"subagent"' in line[:8192]:
                    cursor.skip = True
                    return
                try:
                    kind = event_kind(app, json.loads(line))
                except (ValueError, TypeError, RecursionError):
                    continue
                if kind:
                    self._emit(app, path, kind)


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="Send a local test alert to the Waveshare Remote Deck")
    parser.add_argument("--test", required=True, action="store_true")
    parser.parse_args()
    TEST_FLAG.parent.mkdir(exist_ok=True)
    TEST_FLAG.touch()
