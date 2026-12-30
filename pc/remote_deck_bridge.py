"""Authenticated HTTPS + UDP discovery bridge for the AMOLED Antigravity & Codex GUI Remote Deck.

Listens on port 18766 (TLS using .secrets/voice_relay.json cert & bearer token) plus UDP
discovery on port 18766 so the Waveshare 2.16" AMOLED dual-boot Remote Deck OS (ota_1)
discovers and controls both Antigravity GUI and OpenAI Codex GUI over local Wi-Fi with
zero hardcoded credentials in firmware.
"""
from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import datetime as dt
import hashlib
import hmac
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import secrets
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
import wave

from deck_alerts import DeckAlerts
from bed_remote import BedController

BASE = Path(__file__).resolve().parent
SECRETS_PATH = BASE / ".secrets" / "voice_relay.json"
VIBESTICK_ENV_PATH = Path.home() / "AppData" / "Local" / "VibeStick" / ".env"
DEFAULT_PORT = 18766
DEFAULT_VIBESTICK_PORT = 8765
DEFAULT_VIBESTICK_UDP_PORT = 8766
EST_TZ = dt.timezone(dt.timedelta(hours=-5))
MAX_AUDIO_BYTES = 16000 * 2 * 185  # Up to 185s of 16 kHz 16-bit mono PCM

VIBESTICK_EVENT_ACTIONS = {
    "front_short": "approve",
    "front_double": "focus",
    "side_short": "stop",
    "side_double": "new_chat",
    "side_long": "plan",
}


def _load_vibestick_env(path: Path | None = None) -> dict[str, str]:
    """Read VibeStick .env key/value pairs in memory without printing secrets."""
    target = path or VIBESTICK_ENV_PATH
    out: dict[str, str] = {}
    if not target.exists():
        return out
    try:
        for raw in target.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip().strip('"').strip("'")
    except OSError:
        return {}
    return out


def format_est_12h(now: dt.datetime | None = None) -> dict[str, str]:
    """Return 12-hour EST clock strings (e.g. '2:45 PM', 'Dec 20', 'Sun.')."""
    cur = now.astimezone(EST_TZ) if now is not None else dt.datetime.now(EST_TZ)
    hour12 = cur.hour % 12 or 12
    ampm = "AM" if cur.hour < 12 else "PM"
    return {
        "time": f"{hour12}:{cur.minute:02d} {ampm}",
        "date": f"{cur.strftime('%b')} {cur.day}",
        "weekday": f"{cur.strftime('%a')}.",
    }


def _pick_priority_target(wins: dict[str, list[dict]], force_antigravity_if_none: bool = False) -> str:
    """Always prioritize Antigravity GUI over Codex GUI when both or Antigravity is open."""
    if wins.get("antigravity"):
        return "antigravity"
    if wins.get("codex"):
        return "codex"
    return "antigravity" if force_antigravity_if_none else "antigravity"

ANTIGRAVITY_AUMID = "electron.app.Antigravity"
CODEX_AUMID = "OpenAI.Codex_2p2nqsd0c76g0!App"

QUICK_MACROS = {
    "plan": "/plan ",
    "boost": "/boost ",
    "test": "Run the test suite and fix any failures.",
    "status_prompt": "Give me a concise status update and next steps.",
}


def log(msg: str) -> None:
    if sys.stdout is not None:
        stamp = dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds")
        print(f"{stamp} [remote-deck] {msg}", flush=True)


# ---- Win32 Window Discovery & Input Helpers ----

user32 = ctypes.WinDLL("user32", use_last_error=True) if os.name == "nt" else None
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True) if os.name == "nt" else None

VK_RETURN = 0x0D
VK_ESCAPE = 0x1B
VK_CONTROL = 0x11
VK_MENU = 0x12
VK_SHIFT = 0x10
VK_PRIOR = 0x21  # PageUp
VK_NEXT = 0x22   # PageDown
VK_L = 0x4C
VK_N = 0x4E
VK_V = 0x56
KEYEVENTF_KEYUP = 0x0002
SW_RESTORE = 9
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


def _proc_image_path(pid: int) -> str:
    if os.name != "nt" or not pid:
        return ""
    h = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not h:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(1024)
        sz = wintypes.DWORD(1024)
        if kernel32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(sz)):
            return buf.value
        return ""
    finally:
        kernel32.CloseHandle(h)


def list_target_windows() -> dict[str, list[dict]]:
    """Discover visible top-level windows for Antigravity GUI and Codex GUI."""
    found: dict[str, list[dict]] = {"antigravity": [], "codex": []}
    if os.name != "nt":
        return found

    WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def _cb(hwnd, _lparam):
        if not user32.IsWindowVisible(hwnd):
            return True
        length = user32.GetWindowTextLengthW(hwnd)
        if length <= 0:
            return True
        buf = ctypes.create_unicode_buffer(length + 1)
        user32.GetWindowTextW(hwnd, buf, length + 1)
        title = buf.value.strip()
        if not title:
            return True
        pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        img = _proc_image_path(pid.value)
        low_img = img.lower()
        low_title = title.lower()
        entry = {"hwnd": int(hwnd), "pid": int(pid.value), "title": title, "exe": Path(img).name if img else ""}
        if "antigravity.exe" in low_img or low_title.endswith("- antigravity"):
            found["antigravity"].append(entry)
        elif (
            "openai.codex" in low_img
            or "codex.exe" in low_img
            or "chatgpt.exe" in low_img
            or low_title in ("codex", "chatgpt")
            or "codex" in low_title and "chrome" not in low_img
        ):
            found["codex"].append(entry)
        return True

    user32.EnumWindows(WNDENUMPROC(_cb), 0)
    return found


def focus_or_launch(app: str) -> tuple[bool, str]:
    """Bring Antigravity or Codex GUI window to front, launching it if not open."""
    wins = list_target_windows().get(app, [])
    if not wins:
        aumid = ANTIGRAVITY_AUMID if app == "antigravity" else CODEX_AUMID
        subprocess.Popen(["explorer.exe", f"shell:AppsFolder\\{aumid}"])
        for _ in range(16):
            time.sleep(0.25)
            wins = list_target_windows().get(app, [])
            if wins:
                break
    if not wins:
        return False, f"{app} launched (window still opening)"

    hwnd = wins[0]["hwnd"]
    if user32.IsIconic(hwnd):
        user32.ShowWindow(hwnd, SW_RESTORE)
    fg = user32.GetForegroundWindow()
    fg_tid = user32.GetWindowThreadProcessId(fg, None) if fg else 0
    cur_tid = kernel32.GetCurrentThreadId()
    attached = False
    if fg_tid and fg_tid != cur_tid:
        attached = bool(user32.AttachThreadInput(cur_tid, fg_tid, True))
    try:
        user32.BringWindowToTop(hwnd)
        user32.SetForegroundWindow(hwnd)
    finally:
        if attached:
            user32.AttachThreadInput(cur_tid, fg_tid, False)
    time.sleep(0.12)
    return True, wins[0]["title"]


def _tap_vk(*vks: int) -> None:
    if os.name != "nt":
        return
    for vk in vks:
        user32.keybd_event(vk, 0, 0, 0)
        time.sleep(0.015)
    for vk in reversed(vks):
        user32.keybd_event(vk, 0, KEYEVENTF_KEYUP, 0)
        time.sleep(0.015)


def _set_clipboard_and_paste(text: str, auto_send: bool) -> None:
    """Copy text to Windows clipboard, paste with Ctrl+V, and optionally press Enter."""
    proc = subprocess.run(
        ["powershell.exe", "-NoProfile", "-Command", "Set-Clipboard -Value ([Console]::In.ReadToEnd())"],
        input=text,
        text=True,
        capture_output=True,
        timeout=5,
    )
    if proc.returncode != 0:
        raise RuntimeError("Clipboard update failed")
    time.sleep(0.08)
    _tap_vk(VK_CONTROL, VK_V)
    if auto_send:
        time.sleep(0.12)
        _tap_vk(VK_RETURN)


def _uia_click_button(pid: int, names: tuple[str, ...]) -> bool:
    """Try clicking a matching UI Automation button (Proceed, Accept, Approve, Stop, etc.) in target PID."""
    if os.name != "nt" or not pid:
        return False
    quoted = ",".join(f"'{n.lower()}'" for n in names)
    ps = (
        "Add-Type -AssemblyName UIAutomationClient,UIAutomationTypes; "
        f"$root = [System.Windows.Automation.AutomationElement]::RootElement; "
        f"$pCond = New-Object System.Windows.Automation.PropertyCondition("
        f"[System.Windows.Automation.AutomationElement]::ProcessIdProperty, {int(pid)}); "
        "$win = $root.FindFirst([System.Windows.Automation.TreeScope]::Children, $pCond); "
        "if (-not $win) { exit 1 }; "
        "$bCond = New-Object System.Windows.Automation.PropertyCondition("
        "[System.Windows.Automation.AutomationElement]::ControlTypeProperty, "
        "[System.Windows.Automation.ControlType]::Button); "
        "$btns = $win.FindAll([System.Windows.Automation.TreeScope]::Descendants, $bCond); "
        f"$want = @({quoted}); "
        "foreach ($b in $btns) { "
        "  $n = ($b.Current.Name + '').Trim().ToLower(); "
        "  foreach ($w in $want) { "
        "    if ($n -eq $w -or $n.StartsWith($w + ' ')) { "
        "      $inv = $null; "
        "      if ($b.TryGetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern, [ref]$inv)) { "
        "        $inv.Invoke(); Write-Output $b.Current.Name; exit 0 "
        "      } "
        "    } "
        "  } "
        "} "
        "exit 2"
    )
    try:
        r = subprocess.run(["powershell.exe", "-NoProfile", "-Command", ps], capture_output=True, text=True, timeout=3.5)
        return r.returncode == 0
    except Exception:
        return False


def perform_gui_action(target: str, action: str, text: str = "", auto_send: bool = True) -> dict:
    """Execute a Remote Deck action on 'antigravity', 'codex', or 'both'."""
    apps = ["antigravity", "codex"] if target == "both" else [target if target in ("antigravity", "codex") else "antigravity"]
    results = []
    for app in apps:
        ok, title = focus_or_launch(app)
        wins = list_target_windows().get(app, [])
        pid = wins[0]["pid"] if wins else 0
        detail = title
        if action == "focus":
            detail = f"Focused {title}"
        elif action == "approve":
            if _uia_click_button(pid, ("proceed", "accept", "accept all", "approve", "allow", "run", "continue")):
                detail = f"Clicked approve in {app}"
            else:
                _tap_vk(VK_MENU, VK_RETURN)  # Alt+Enter standard accept shortcut
                detail = f"Sent Approve shortcut to {app}"
        elif action == "stop":
            if _uia_click_button(pid, ("stop", "cancel", "reject")):
                detail = f"Clicked stop in {app}"
            else:
                _tap_vk(VK_ESCAPE)
                detail = f"Sent Stop (Esc) to {app}"
        elif action == "new_chat":
            if app == "antigravity":
                _tap_vk(VK_CONTROL, VK_L)
            else:
                _tap_vk(VK_CONTROL, VK_N)
            detail = f"Opened new chat in {app}"
        elif action == "scroll_up":
            _tap_vk(VK_PRIOR)
            detail = f"Scrolled up in {app}"
        elif action == "scroll_down":
            _tap_vk(VK_NEXT)
            detail = f"Scrolled down in {app}"
        elif action in QUICK_MACROS:
            payload = QUICK_MACROS[action]
            send_now = auto_send and not payload.endswith(" ")
            _set_clipboard_and_paste(payload, auto_send=send_now)
            detail = f"Inserted {payload.strip()} in {app}"
        elif action == "prompt":
            if not text or not text.strip():
                return {"ok": False, "error": "empty_prompt"}
            _set_clipboard_and_paste(text.strip(), auto_send=auto_send)
            detail = f"{'Sent' if auto_send else 'Drafted'} prompt in {app}"
        else:
            return {"ok": False, "error": f"unknown_action:{action}"}
        results.append({"app": app, "ok": ok, "detail": detail})
    return {"ok": True, "action": action, "target": target, "results": results}


# ---- Voice Dictation Transcription (16 kHz 16-bit Mono PCM -> Text) ----

def pcm16_to_wav_bytes(pcm: bytes, sample_rate: int = 16000) -> bytes:
    buf = io.BytesIO()
    with wave.open(buf, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sample_rate)
        wf.writeframes(pcm)
    return buf.getvalue()


def _openai_compatible_transcribe(base_url: str, api_key: str, model: str, language: str, wav_bytes: bytes) -> str:
    url = base_url.rstrip("/") + "/audio/transcriptions"
    boundary = "----AntigravityDeckBoundary7MA4YWxk"
    parts = [
        f"--{boundary}\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n{model}\r\n".encode("utf-8"),
    ]
    if language:
        parts.append(
            f"--{boundary}\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n{language}\r\n".encode("utf-8")
        )
    parts.append(
        (
            f"--{boundary}\r\n"
            f'Content-Disposition: form-data; name="file"; filename="speech.wav"\r\n'
            f"Content-Type: audio/wav\r\n\r\n"
        ).encode("utf-8")
        + wav_bytes
        + f"\r\n--{boundary}--\r\n".encode("utf-8")
    )
    req = urllib.request.Request(
        url,
        data=b"".join(parts),
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": f"multipart/form-data; boundary={boundary}",
        },
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=25) as resp:
        j = json.loads(resp.read().decode("utf-8"))
        return (j.get("text") or "").strip()


def transcribe_pcm16(pcm: bytes, sample_rate: int = 16000) -> str:
    """Transcribe 16 kHz mono PCM using Groq Whisper (.env), OpenAI Whisper, or Windows Speech."""
    if len(pcm) < sample_rate * 2 // 4:  # < 250 ms
        return ""
    wav_bytes = pcm[:4] == b"RIFF" and pcm or pcm16_to_wav_bytes(pcm, sample_rate)

    venv = _load_vibestick_env()
    vs_key = venv.get("VIBE_STICK_ASR_API_KEY", "").strip()
    if vs_key:
        vs_base = venv.get("VIBE_STICK_ASR_BASE_URL", "https://api.groq.com/openai/v1").strip()
        vs_model = venv.get("VIBE_STICK_ASR_MODEL", "whisper-large-v3-turbo").strip() or "whisper-large-v3-turbo"
        vs_lang = venv.get("VIBE_STICK_ASR_LANGUAGE", "en").strip() or "en"
        try:
            txt = _openai_compatible_transcribe(vs_base, vs_key, vs_model, vs_lang, wav_bytes)
            if txt:
                return txt
        except Exception as exc:
            log(f"Primary ASR fallback ({type(exc).__name__})")

    api_key = os.environ.get("OPENAI_API_KEY", "").strip()
    if api_key:
        try:
            txt = _openai_compatible_transcribe("https://api.openai.com/v1", api_key, "whisper-1", "en", wav_bytes)
            if txt:
                return txt
        except Exception as exc:
            log(f"OpenAI transcription fallback ({type(exc).__name__})")

    # Built-in Windows System.Speech offline/OS recognizer on temporary WAV file
    if os.name == "nt":
        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
            tf.write(wav_bytes)
            wav_path = tf.name
        try:
            ps = (
                "Add-Type -AssemblyName System.Speech; "
                "$rec = New-Object System.Speech.Recognition.SpeechRecognitionEngine; "
                "$rec.LoadGrammar((New-Object System.Speech.Recognition.DictationGrammar)); "
                f"$rec.SetInputToWaveFile('{wav_path}'); "
                "$sb = New-Object System.Text.StringBuilder; "
                "while ($true) { $r = $rec.Recognize(); if (-not $r) { break }; [void]$sb.Append($r.Text + ' ') }; "
                "$rec.Dispose(); Write-Output $sb.ToString().Trim()"
            )
            r = subprocess.run(["powershell.exe", "-NoProfile", "-Command", ps], capture_output=True, text=True, timeout=25)
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
        finally:
            Path(wav_path).unlink(missing_ok=True)
    return ""


# ---- Authenticated HTTP/HTTPS + UDP Discovery Server ----

class DeckHTTPServer(ThreadingHTTPServer):
    """A sleeping Wi-Fi client must never hold the accept loop in a TLS handshake."""
    request_queue_size = 16
    handshake_seconds = 5.0

    def __init__(self, address, handler):
        self._slots = threading.BoundedSemaphore(12)
        super().__init__(address, handler)

    def process_request(self, request, client_address):
        if not self._slots.acquire(blocking=False):
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except BaseException:
            self._slots.release()
            raise

    def process_request_thread(self, request, client_address):
        try:
            if isinstance(request, ssl.SSLSocket):
                request.settimeout(self.handshake_seconds)
                request.do_handshake()
            request.settimeout(25.0)
            self.finish_request(request, client_address)
        except (TimeoutError, ConnectionError, ssl.SSLError):
            pass  # A disconnected deck may be in the middle of a status poll.
        except Exception:
            self.handle_error(request, client_address)
        finally:
            try:
                self.shutdown_request(request)
            finally:
                self._slots.release()


class DeckBridgeServer:
    def __init__(
        self,
        token: str,
        host: str = "0.0.0.0",
        port: int = DEFAULT_PORT,
        cert_file: str | None = None,
        key_file: str | None = None,
        action_runner=perform_gui_action,
        transcriber=transcribe_pcm16,
        window_lister=list_target_windows,
        enable_alerts: bool = False,
        bed=None,
    ):
        if not token or len(token) < 12:
            raise ValueError("Deck bridge token must be at least 12 characters")
        self.token = token
        self.action_runner = action_runner
        self.transcriber = transcriber
        self.window_lister = window_lister
        self._udp_sock: socket.socket | None = None
        self._stop_evt = threading.Event()
        self.alerts = DeckAlerts(self.push_hint) if enable_alerts else None
        self.bed = bed

        bridge = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                return

            def _check_auth(self) -> bool:
                hdr = self.headers.get("Authorization", "")
                expected = f"Bearer {bridge.token}"
                return hmac.compare_digest(hdr, expected)

            def _send_json(self, status: int, obj: dict) -> None:
                raw = (json.dumps(obj) + "\n").encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(raw)
                self.close_connection = True

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                if parsed.path == "/health":
                    self._send_json(HTTPStatus.OK, {"ok": True, "service": "ag-codex-remote-bridge"})
                    return
                if not self._check_auth():
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "unauthorized"})
                    return
                if self.path == "/api/bed" and bridge.bed:
                    result = bridge.bed.request()
                    log(f"bed get ok={result.get('ok')} err={result.get('error', '')}")
                    self._send_json(HTTPStatus.OK, result)
                    return
                if parsed.path == "/api/status":
                    wins = bridge.window_lister()
                    if bridge.alerts and urllib.parse.parse_qs(parsed.query).get("alerts") == ["1"]:
                        self._send_json(HTTPStatus.OK, {
                            "ok": True,
                            "antigravity_open": bool(wins.get("antigravity")),
                            "codex_open": bool(wins.get("codex")),
                            "alert": bridge.alerts.status(self.client_address[0]),
                        })
                        return
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": True,
                            "antigravity_open": len(wins.get("antigravity", [])) > 0,
                            "antigravity_title": wins["antigravity"][0]["title"][:44] if wins.get("antigravity") else "Closed",
                            "codex_open": len(wins.get("codex", [])) > 0,
                            "codex_title": wins["codex"][0]["title"][:44] if wins.get("codex") else "Closed",
                        },
                    )
                    return
                self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not_found"})

            def do_POST(self):
                if not self._check_auth():
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "unauthorized"})
                    return
                if self.path == "/api/dismiss" and bridge.alerts:
                    if self.headers.get("Content-Length") != "16":
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False})
                        return
                    event_id = self.rfile.read(16).decode("ascii", "ignore")
                    if len(event_id) != 16 or any(c not in "0123456789abcdef" for c in event_id):
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False})
                        return
                    bridge.alerts.acknowledge(event_id)
                    self._send_json(HTTPStatus.OK, {"ok": True})
                    return
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                except ValueError:
                    length = -1

                if self.path == "/api/bed" and bridge.bed:
                    if not 0 < length <= 160 or self.headers.get_content_type() != "application/json":
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid"})
                        return
                    try:
                        command = json.loads(self.rfile.read(length))
                    except ValueError:
                        command = None
                    if not isinstance(command, dict):
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid"})
                        return
                    result = bridge.bed.request(command)
                    log(f"bed post side={command.get('side')} ok={result.get('ok')} err={result.get('error', '')}")
                    self._send_json(HTTPStatus.OK if result.get("error") != "invalid" else HTTPStatus.BAD_REQUEST, result)
                    return
                if parsed.path == "/api/action":
                    if length <= 0 or length > 32768:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_length"})
                        return
                    try:
                        payload = json.loads(self.rfile.read(length).decode("utf-8"))
                    except Exception:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_json"})
                        return
                    target = str(payload.get("target", "antigravity")).lower()
                    action = str(payload.get("action", "focus")).lower()
                    text = str(payload.get("text", ""))
                    auto_send = bool(payload.get("auto_send", True))
                    res = bridge.action_runner(target, action, text, auto_send)
                    log(f"action target={target} action={action} ok={res.get('ok')}")
                    self._send_json(HTTPStatus.OK if res.get("ok") else HTTPStatus.BAD_REQUEST, res)
                    return

                if parsed.path == "/api/dictate":
                    if length <= 0 or length > MAX_AUDIO_BYTES:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_audio_length"})
                        return
                    pcm = self.rfile.read(length)
                    target = (qs.get("target", ["antigravity"])[0] or "antigravity").lower()
                    auto_send = (qs.get("auto_send", ["1"])[0] or "1") not in ("0", "false", "no")
                    rate = int(qs.get("rate", ["16000"])[0] or "16000")
                    t0 = time.monotonic()
                    transcript = bridge.transcriber(pcm, rate)
                    dt_s = time.monotonic() - t0
                    if not transcript:
                        log(f"dictate empty ({len(pcm)} bytes, {dt_s:.2f}s)")
                        self._send_json(HTTPStatus.OK, {"ok": False, "error": "no_speech", "transcript": ""})
                        return
                    res = bridge.action_runner(target, "prompt", transcript, auto_send)
                    log(f"dictate target={target} bytes={len(pcm)} secs={dt_s:.2f} chars={len(transcript)}")
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": bool(res.get("ok")),
                            "transcript": transcript,
                            "target": target,
                            "auto_send": auto_send,
                            "results": res.get("results", []),
                        },
                    )
                    return

                self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not_found"})

        self.httpd = DeckHTTPServer((host, port), Handler)
        self.tls_enabled = bool(cert_file and key_file)
        if self.tls_enabled:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.minimum_version = ssl.TLSVersion.TLSv1_2
            ctx.load_cert_chain(certfile=cert_file, keyfile=key_file)
            self.httpd.socket = ctx.wrap_socket(
                self.httpd.socket, server_side=True, do_handshake_on_connect=False
            )

    @property
    def server_port(self) -> int:
        return int(self.httpd.server_address[1])

    def push_hint(self, ip: str) -> None:
        # UDP can only request a fresh HTTPS check. It carries no event details.
        if self._udp_sock:
            try:
                self._udp_sock.sendto(b"DECK_REFRESH", (ip, 18767))
            except OSError:
                pass

    def start_udp_discovery(self, udp_port: int | None = None) -> None:
        port = udp_port or self.server_port
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SIO_UDP_CONNRESET"):
            try:
                sock.ioctl(socket.SIO_UDP_CONNRESET, False)
            except OSError:
                pass
        sock.bind(("0.0.0.0", port))
        sock.settimeout(0.5)
        self._udp_sock = sock

        def _loop():
            while not self._stop_evt.is_set():
                try:
                    data, addr = sock.recvfrom(256)
                except (socket.timeout, ConnectionResetError):
                    continue
                except OSError:
                    break
                if data.strip() == b"AG_DECK_DISCOVER":
                    reply = json.dumps(
                        {"service": "ag-codex-remote-bridge", "port": self.server_port, "tls": self.tls_enabled}
                    ).encode("utf-8")
                    try:
                        sock.sendto(reply, addr)
                    except OSError:
                        pass

        threading.Thread(target=_loop, daemon=True).start()

    def serve_forever(self) -> None:
        if self.alerts:
            self.alerts.start()
        self.httpd.serve_forever()

    def close(self) -> None:
        self._stop_evt.set()
        if self.alerts:
            self.alerts.stop.set()
        if self.bed:
            self.bed.close()
        if self._udp_sock:
            try:
                self._udp_sock.close()
            except OSError:
                pass
        self.httpd.shutdown()
        self.httpd.server_close()


class VibeStickCompatServer:
    """StickS3 VibeStick-Codex v0.3.1 compatible HTTP + UDP server (Antigravity-first, 12h EST)."""

    def __init__(
        self,
        token: str,
        host: str = "0.0.0.0",
        port: int = DEFAULT_VIBESTICK_PORT,
        action_runner=perform_gui_action,
        transcriber=transcribe_pcm16,
        window_lister=list_target_windows,
        clock_fn=format_est_12h,
    ):
        if not token or len(token) < 16:
            raise ValueError("VibeStick bridge token must be at least 16 characters")
        self.token = token
        self.action_runner = action_runner
        self.transcriber = transcriber
        self.window_lister = window_lister
        self.clock_fn = clock_fn
        self._sessions: dict[str, bytearray] = {}
        self._sessions_lock = threading.Lock()
        self._udp_sock: socket.socket | None = None
        self._stop_evt = threading.Event()

        compat = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                return

            def _check_auth(self) -> bool:
                hdr = self.headers.get("X-Vibe-Stick-Token", "")
                return hmac.compare_digest(hdr, compat.token)

            def _send_json(self, status: int, obj: dict) -> None:
                raw = (json.dumps(obj) + "\n").encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(raw)
                self.close_connection = True

            def _read_body(self, max_len: int) -> bytes | None:
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                except ValueError:
                    return None
                if length < 0 or length > max_len:
                    return None
                return self.rfile.read(length) if length > 0 else b""

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                if parsed.path == "/health":
                    self._send_json(
                        HTTPStatus.OK,
                        {"ok": True, "bridge_name": "vibestick-bridge", "bridge_version": "0.3.1"},
                    )
                    return
                if not self._check_auth():
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "unauthorized"})
                    return
                if parsed.path == "/state":
                    wins = compat.window_lister()
                    clock = compat.clock_fn()
                    ag_wins = wins.get("antigravity", [])
                    cx_wins = wins.get("codex", [])
                    if ag_wins:
                        provider_id = "antigravity"
                        display_name = "Antigrav"
                        status_str = "ONLINE"
                        project = (ag_wins[0].get("title") or "Antigravity")[:24]
                    elif cx_wins:
                        provider_id = "codex"
                        display_name = "Codex"
                        status_str = "ONLINE"
                        project = (cx_wins[0].get("title") or "Codex")[:24]
                    else:
                        provider_id = "antigravity"
                        display_name = "Antigrav"
                        status_str = "OFFLINE"
                        project = "Closed"

                    metrics = {
                        "status": status_str,
                        "project": project,
                        "quota_5h_remaining": 100 if status_str == "ONLINE" else 0,
                        "quota_5h_reset_minutes": 0,
                        "quota_7d_remaining": 100 if status_str == "ONLINE" else 0,
                        "quota_7d_reset_days": 0,
                        "quota_7d_reset_minutes": 0,
                        "quota_updated_at": clock["time"],
                        "quota_stale": False,
                        "funds_balance": None,
                        "today_spend": None,
                        "today_tokens": 0,
                        "month_cost_usd": None,
                        "month_tokens": 0,
                        "today_used_percent": 0,
                        "running_tasks": 1 if status_str == "ONLINE" else 0,
                        "waiting_tasks": 0,
                        "finished_tasks": 0,
                    }
                    provider_obj = {"id": provider_id, "display_name": display_name, "implemented": True, **metrics}
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "time": clock["time"],
                            "date": clock["date"],
                            "weekday": clock["weekday"],
                            "wifi": True,
                            "ble": False,
                            "battery": None,
                            "active_provider": provider_id,
                            "provider": provider_obj,
                            "codex": metrics,
                            "alert": {"event_id": "", "type": "NONE", "message": ""},
                            "bridge_name": "vibestick-bridge",
                            "bridge_version": "0.3.1",
                        },
                    )
                    return
                self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not_found"})

            def do_POST(self):
                if not self._check_auth():
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "unauthorized"})
                    return
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)

                if parsed.path == "/quota/refresh":
                    self._send_json(HTTPStatus.OK, {"ok": True})
                    return

                if parsed.path == "/event":
                    raw = self._read_body(16384)
                    if raw is None:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_length"})
                        return
                    try:
                        payload = json.loads(raw.decode("utf-8")) if raw else {}
                    except Exception:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_json"})
                        return
                    ev = str(payload.get("event", "")).strip()
                    action = VIBESTICK_EVENT_ACTIONS.get(ev)
                    if not action:
                        self._send_json(HTTPStatus.OK, {"ok": True, "ignored": ev})
                        return
                    wins = compat.window_lister()
                    target = "antigravity" if ev == "front_double" else _pick_priority_target(wins, force_antigravity_if_none=True)
                    res = compat.action_runner(target, action, "", True)
                    log(f"vibestick event={ev} -> target={target} action={action} ok={res.get('ok')}")
                    self._send_json(HTTPStatus.OK, {"ok": bool(res.get("ok")), "target": target, "action": action})
                    return

                if parsed.path == "/recording/start":
                    raw = self._read_body(16384)
                    if raw is None:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_length"})
                        return
                    try:
                        payload = json.loads(raw.decode("utf-8")) if raw else {}
                    except Exception:
                        payload = {}
                    sid = str(payload.get("session_id") or secrets.token_hex(8))
                    with compat._sessions_lock:
                        compat._sessions[sid] = bytearray()
                    self._send_json(HTTPStatus.OK, {"ok": True, "session_id": sid, "status": "recording"})
                    return

                if parsed.path == "/recording/audio":
                    sid = (qs.get("session_id", [""])[0] or "").strip()
                    raw = self._read_body(MAX_AUDIO_BYTES)
                    if not sid or raw is None:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_audio"})
                        return
                    with compat._sessions_lock:
                        buf = compat._sessions.setdefault(sid, bytearray())
                        if len(buf) + len(raw) <= MAX_AUDIO_BYTES:
                            buf.extend(raw)
                    self._send_json(HTTPStatus.OK, {"ok": True, "session_id": sid, "bytes": len(raw)})
                    return

                if parsed.path == "/recording/stop":
                    raw = self._read_body(16384)
                    if raw is None:
                        self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid_length"})
                        return
                    try:
                        payload = json.loads(raw.decode("utf-8")) if raw else {}
                    except Exception:
                        payload = {}
                    sid = str(payload.get("session_id") or (qs.get("session_id", [""])[0] or "")).strip()
                    with compat._sessions_lock:
                        if sid and sid in compat._sessions:
                            pcm = bytes(compat._sessions.pop(sid))
                        elif len(compat._sessions) == 1:
                            sid, buf = compat._sessions.popitem()
                            pcm = bytes(buf)
                        else:
                            pcm = b""
                    if not pcm:
                        self._send_json(HTTPStatus.OK, {"ok": False, "status": "no_speech", "session_id": sid, "transcript": ""})
                        return
                    transcript = compat.transcriber(pcm, 16000)
                    if not transcript:
                        self._send_json(HTTPStatus.OK, {"ok": False, "status": "no_speech", "session_id": sid, "transcript": ""})
                        return
                    wins = compat.window_lister()
                    target = _pick_priority_target(wins, force_antigravity_if_none=True)
                    auto_send = bool(payload.get("submit", True))
                    res = compat.action_runner(target, "prompt", transcript, auto_send)
                    log(f"vibestick dictate -> target={target} chars={len(transcript)} ok={res.get('ok')}")
                    self._send_json(
                        HTTPStatus.OK,
                        {
                            "ok": bool(res.get("ok")),
                            "status": "ok" if res.get("ok") else "paste_failed",
                            "session_id": sid,
                            "target": target,
                            "transcript": transcript,
                        },
                    )
                    return

                self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not_found"})

        self.httpd = ThreadingHTTPServer((host, port), Handler)

    @property
    def server_port(self) -> int:
        return int(self.httpd.server_address[1])

    def start_udp_discovery(self, udp_port: int = DEFAULT_VIBESTICK_UDP_PORT) -> None:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SIO_UDP_CONNRESET"):
            try:
                sock.ioctl(socket.SIO_UDP_CONNRESET, False)
            except OSError:
                pass
        sock.bind(("0.0.0.0", udp_port))
        sock.settimeout(0.5)
        self._udp_sock = sock

        def _loop():
            while not self._stop_evt.is_set():
                try:
                    data, addr = sock.recvfrom(256)
                except (socket.timeout, ConnectionResetError):
                    continue
                except OSError:
                    break
                text = data.decode("utf-8", "ignore").strip()
                if text.startswith("VIBESTICK_DISCOVER_V1 "):
                    nonce = text.split(" ", 1)[1].strip()
                    if not nonce or len(nonce) > 64:
                        continue
                    msg = f"VIBESTICK_DISCOVERY_V1:{nonce}:{self.server_port}".encode("utf-8")
                    proof = hmac.new(self.token.encode("utf-8"), msg, hashlib.sha256).hexdigest()
                    reply = json.dumps(
                        {
                            "bridge_name": "vibestick-bridge",
                            "port": self.server_port,
                            "nonce": nonce,
                            "proof": proof,
                        }
                    ).encode("utf-8")
                    try:
                        sock.sendto(reply, addr)
                    except OSError:
                        pass

        threading.Thread(target=_loop, daemon=True).start()

    def serve_forever(self) -> None:
        self.httpd.serve_forever()

    def close(self) -> None:
        self._stop_evt.set()
        if self._udp_sock:
            try:
                self._udp_sock.close()
            except OSError:
                pass
        self.httpd.shutdown()
        self.httpd.server_close()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--vibestick-port", type=int, default=DEFAULT_VIBESTICK_PORT)
    parser.add_argument("--vibestick-udp-port", type=int, default=DEFAULT_VIBESTICK_UDP_PORT)
    parser.add_argument("--no-vibestick", action="store_true", help="Disable StickS3 VibeStick compatibility listener")
    parser.add_argument("--no-tls", action="store_true", help="Run plain HTTP on LAN (default uses .secrets TLS cert if desired)")
    args = parser.parse_args()
    cfg = json.loads(SECRETS_PATH.read_text(encoding="utf-8"))
    cert = None if args.no_tls else cfg["certificate"]
    key = None if args.no_tls else (cfg.get("key") or cfg.get("private_key"))
    srv = DeckBridgeServer(token=cfg["token"], port=args.port, cert_file=cert, key_file=key,
                           enable_alerts=bool(cert and key), bed=BedController() if cert and key else None)
    srv.start_udp_discovery(args.port)
    log(f"listening on {'https' if srv.tls_enabled else 'http'}://0.0.0.0:{srv.server_port} (+ UDP discovery)")

    vs_srv: VibeStickCompatServer | None = None
    if not args.no_vibestick:
        vs_token = _load_vibestick_env().get("VIBE_STICK_BRIDGE_TOKEN", "")
        if len(vs_token) >= 16:
            try:
                vs_srv = VibeStickCompatServer(token=vs_token, port=args.vibestick_port)
                vs_srv.start_udp_discovery(args.vibestick_udp_port)
                threading.Thread(target=vs_srv.serve_forever, daemon=True).start()
                log(
                    f"vibestick compat listening on http://0.0.0.0:{vs_srv.server_port} "
                    f"(+ UDP {args.vibestick_udp_port}, Antigravity-first, 12h EST)"
                )
            except OSError as exc:
                log(f"vibestick compat skipped ({type(exc).__name__}: port {args.vibestick_port}/{args.vibestick_udp_port} in use)")

    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        if vs_srv is not None:
            vs_srv.close()
        srv.close()


if __name__ == "__main__":
    main()
