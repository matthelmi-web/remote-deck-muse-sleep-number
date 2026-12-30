"""Unit tests for the Antigravity & Codex GUI Remote Deck PC bridge."""
import datetime as dt
import hashlib
import hmac
import json
import socket
import ssl
import http.client
import threading
import unittest
import urllib.error
import urllib.request

import remote_deck_bridge as bridge


class TestDeckTLS(unittest.TestCase):
    @unittest.skipUnless(bridge.SECRETS_PATH.exists(), "requires the local relay certificate")
    def test_stalled_handshake_cannot_block_a_second_client(self):
        cfg = json.loads(bridge.SECRETS_PATH.read_text(encoding="utf-8"))
        srv = bridge.DeckBridgeServer(
            token="local-test-bridge-only", host="127.0.0.1", port=0,
            cert_file=cfg["certificate"], key_file=cfg.get("key") or cfg["private_key"])
        srv.httpd.handshake_seconds = 2
        ctx = ssl.create_default_context(cafile=cfg["certificate"])
        ctx.check_hostname = False  # Loopback test with the local relay's pinned certificate.
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.close)
        with socket.create_connection(("127.0.0.1", srv.server_port), timeout=4) as idle:
            client = http.client.HTTPSConnection("127.0.0.1", srv.server_port, context=ctx, timeout=1.5)
            try:
                client.request("GET", "/health")
                response = client.getresponse()
                self.assertEqual(response.status, 200)
                self.assertTrue(json.loads(response.read())["ok"])
            finally:
                client.close()
            self.assertEqual(idle.recv(1), b"")


class TestRemoteDeckBridge(unittest.TestCase):
    def setUp(self):
        self.calls = []

        def fake_runner(target, action, text="", auto_send=True):
            self.calls.append((target, action, text, auto_send))
            return {"ok": True, "action": action, "target": target, "results": [{"app": target, "ok": True, "detail": "ok"}]}

        def fake_transcriber(pcm, rate=16000):
            return "Refactor the auth middleware" if len(pcm) >= 100 else ""

        def fake_windows():
            return {
                "antigravity": [{"hwnd": 1, "pid": 100, "title": "ESP32 - Antigravity", "exe": "Antigravity.exe"}],
                "codex": [{"hwnd": 2, "pid": 200, "title": "Codex", "exe": "Codex.exe"}],
            }

        self.token = "test_secret_token_1234567890"
        self.srv = bridge.DeckBridgeServer(
            token=self.token,
            host="127.0.0.1",
            port=0,
            action_runner=fake_runner,
            transcriber=fake_transcriber,
            window_lister=fake_windows,
        )
        self.thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thread.start()
        self.base_url = f"http://127.0.0.1:{self.srv.server_port}"

    def tearDown(self):
        self.srv.close()

    def test_health_is_public_and_api_requires_bearer_token(self):
        with urllib.request.urlopen(f"{self.base_url}/health", timeout=3) as resp:
            data = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(data["ok"])

        with self.assertRaises(urllib.error.HTTPError) as ctx:
            urllib.request.urlopen(f"{self.base_url}/api/status", timeout=3)
        self.assertEqual(ctx.exception.code, 401)

    def test_status_and_gui_actions_dispatch_to_antigravity_codex_and_both(self):
        req = urllib.request.Request(
            f"{self.base_url}/api/status",
            headers={"Authorization": f"Bearer {self.token}"},
        )
        with urllib.request.urlopen(req, timeout=3) as resp:
            st = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(st["antigravity_open"])
            self.assertTrue(st["codex_open"])

        body = json.dumps({"target": "both", "action": "approve", "auto_send": True}).encode("utf-8")
        act_req = urllib.request.Request(
            f"{self.base_url}/api/action",
            data=body,
            headers={"Authorization": f"Bearer {self.token}", "Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(act_req, timeout=3) as resp:
            out = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(out["ok"])
        self.assertEqual(self.calls[-1], ("both", "approve", "", True))

    def test_voice_dictation_transcribes_and_routes_to_selected_gui(self):
        pcm = b"\x10\x00" * 400
        req = urllib.request.Request(
            f"{self.base_url}/api/dictate?target=codex&auto_send=0&rate=16000",
            data=pcm,
            headers={"Authorization": f"Bearer {self.token}", "Content-Type": "application/octet-stream"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=3) as resp:
            out = json.loads(resp.read().decode("utf-8"))
            self.assertTrue(out["ok"])
            self.assertEqual(out["transcript"], "Refactor the auth middleware")
        self.assertEqual(self.calls[-1], ("codex", "prompt", "Refactor the auth middleware", False))

    def test_udp_discovery_returns_bridge_port(self):
        self.srv.start_udp_discovery(0)
        udp_port = self.srv._udp_sock.getsockname()[1]
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(2.0)
        try:
            s.sendto(b"AG_DECK_DISCOVER", ("127.0.0.1", udp_port))
            raw, _ = s.recvfrom(512)
            info = json.loads(raw.decode("utf-8"))
            self.assertEqual(info["service"], "ag-codex-remote-bridge")
            self.assertEqual(info["port"], self.srv.server_port)
            # Pushing a hint to an unbound port triggers ICMP Port Unreachable (WSAECONNRESET on Windows);
            # discovery must stay alive afterwards.
            self.srv.push_hint("127.0.0.1")
            s.sendto(b"AG_DECK_DISCOVER", ("127.0.0.1", udp_port))
            raw2, _ = s.recvfrom(512)
            info2 = json.loads(raw2.decode("utf-8"))
            self.assertEqual(info2["service"], "ag-codex-remote-bridge")
        finally:
            s.close()


class TestVibeStickCompatServer(unittest.TestCase):
    def setUp(self):
        self.calls = []
        self.ag_open = True
        self.cx_open = True

        def fake_runner(target, action, text="", auto_send=True):
            self.calls.append((target, action, text, auto_send))
            return {"ok": True, "action": action, "target": target, "results": [{"app": target, "ok": True, "detail": "ok"}]}

        def fake_transcriber(pcm, rate=16000):
            return "Check the ESP32 logs" if len(pcm) >= 100 else ""

        def fake_windows():
            return {
                "antigravity": [{"hwnd": 1, "pid": 100, "title": "ESP32 - Antigravity", "exe": "Antigravity.exe"}] if self.ag_open else [],
                "codex": [{"hwnd": 2, "pid": 200, "title": "Codex", "exe": "Codex.exe"}] if self.cx_open else [],
            }

        self.token = "vibestick_test_token_0123456789abcdef"
        self.srv = bridge.VibeStickCompatServer(
            token=self.token,
            host="127.0.0.1",
            port=0,
            action_runner=fake_runner,
            transcriber=fake_transcriber,
            window_lister=fake_windows,
            clock_fn=lambda: bridge.format_est_12h(dt.datetime(2026, 12, 20, 19, 45, tzinfo=dt.timezone.utc)),
        )
        self.thread = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.thread.start()
        self.base_url = f"http://127.0.0.1:{self.srv.server_port}"

    def tearDown(self):
        self.srv.close()

    def test_state_requires_token_uses_12h_est_and_prioritizes_antigravity(self):
        with self.assertRaises(urllib.error.HTTPError) as ctx:
            urllib.request.urlopen(f"{self.base_url}/state", timeout=3)
        self.assertEqual(ctx.exception.code, 401)

        req = urllib.request.Request(f"{self.base_url}/state", headers={"X-Vibe-Stick-Token": self.token})
        with urllib.request.urlopen(req, timeout=3) as resp:
            st = json.loads(resp.read().decode("utf-8"))
        self.assertEqual(st["time"], "2:45 PM")
        self.assertEqual(st["date"], "Dec 20")
        self.assertEqual(st["weekday"], "Sun.")
        self.assertEqual(st["active_provider"], "antigravity")
        self.assertEqual(st["provider"]["display_name"], "Antigrav")
        self.assertEqual(st["provider"]["status"], "ONLINE")

    def test_event_prioritizes_antigravity_and_falls_back_to_codex(self):
        body = json.dumps({"event": "front_short", "source": "sticks3"}).encode("utf-8")
        req = urllib.request.Request(
            f"{self.base_url}/event",
            data=body,
            headers={"X-Vibe-Stick-Token": self.token, "Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=3) as resp:
            out = json.loads(resp.read().decode("utf-8"))
        self.assertEqual(out["target"], "antigravity")
        self.assertEqual(self.calls[-1], ("antigravity", "approve", "", True))

        self.ag_open = False
        req2 = urllib.request.Request(
            f"{self.base_url}/event",
            data=body,
            headers={"X-Vibe-Stick-Token": self.token, "Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req2, timeout=3) as resp:
            out2 = json.loads(resp.read().decode("utf-8"))
        self.assertEqual(out2["target"], "codex")
        self.assertEqual(self.calls[-1], ("codex", "approve", "", True))

    def test_recording_flow_transcribes_and_routes_to_antigravity_first(self):
        hdrs = {"X-Vibe-Stick-Token": self.token, "Content-Type": "application/json"}
        start_req = urllib.request.Request(
            f"{self.base_url}/recording/start",
            data=json.dumps({"session_id": "s1"}).encode("utf-8"),
            headers=hdrs,
            method="POST",
        )
        with urllib.request.urlopen(start_req, timeout=3) as resp:
            self.assertTrue(json.loads(resp.read())["ok"])

        aud_req = urllib.request.Request(
            f"{self.base_url}/recording/audio?session_id=s1",
            data=b"\x01\x00" * 400,
            headers={"X-Vibe-Stick-Token": self.token, "Content-Type": "application/octet-stream"},
            method="POST",
        )
        with urllib.request.urlopen(aud_req, timeout=3) as resp:
            self.assertTrue(json.loads(resp.read())["ok"])

        stop_req = urllib.request.Request(
            f"{self.base_url}/recording/stop",
            data=json.dumps({"session_id": "s1", "submit": True}).encode("utf-8"),
            headers=hdrs,
            method="POST",
        )
        with urllib.request.urlopen(stop_req, timeout=3) as resp:
            out = json.loads(resp.read().decode("utf-8"))
        self.assertTrue(out["ok"])
        self.assertEqual(out["target"], "antigravity")
        self.assertEqual(out["transcript"], "Check the ESP32 logs")
        self.assertEqual(self.calls[-1], ("antigravity", "prompt", "Check the ESP32 logs", True))

    def test_udp_discovery_hmac_proof(self):
        self.srv.start_udp_discovery(0)
        udp_port = self.srv._udp_sock.getsockname()[1]
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(2.0)
        try:
            nonce = "0123456789abcdef"
            s.sendto(f"VIBESTICK_DISCOVER_V1 {nonce}".encode("utf-8"), ("127.0.0.1", udp_port))
            raw, _ = s.recvfrom(512)
            info = json.loads(raw.decode("utf-8"))
            self.assertEqual(info["bridge_name"], "vibestick-bridge")
            self.assertEqual(info["port"], self.srv.server_port)
            expected = hmac.new(
                self.token.encode("utf-8"),
                f"VIBESTICK_DISCOVERY_V1:{nonce}:{self.srv.server_port}".encode("utf-8"),
                hashlib.sha256,
            ).hexdigest()
            self.assertEqual(info["proof"], expected)
        finally:
            s.close()


if __name__ == "__main__":
    unittest.main()
