"""Exercise bed control without touching a real account or pump."""
import http.client
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import threading
import unittest
from unittest.mock import AsyncMock, Mock

import bed_remote as b
from remote_deck_bridge import DeckBridgeServer


class FakeBed:
    def __init__(self, config):
        self.values = {"left": 35, "right": 80}
        self.writes = []
        self.drop = False

    async def close(self):
        pass

    async def levels(self):
        return self.values.copy()

    async def apply(self, side, level):
        self.writes.append((side, level))
        self.values[side] = level
        if self.drop:
            raise TimeoutError()


@unittest.skipUnless(os.name == "nt", "Windows DPAPI")
class TestController(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name) / "test.dpapi"
        self.bed = FakeBed({})
        self.clock = 1000
        self.c = b.BedController(self.path, lambda cfg: self.bed, lambda: self.clock)
        self.addCleanup(self.c.close)
        b.save_config({"password": "fixture-secret", "bed": "fixture-bed"}, self.path)

    def edit(self, side="left", value=40):
        return {"side": side, "value": value, "revision": self.c.request()["revision"]}

    def test_missing_setup_and_encrypted_storage(self):
        self.assertNotIn(b"fixture-secret", self.path.read_bytes())
        self.assertEqual(b.read_config(self.path)["password"], "fixture-secret")
        self.path.unlink()
        self.assertEqual(self.c.request()["error"], "setup")

    def test_single_side_and_duplicate_prevention(self):
        cmd = self.edit()
        self.assertTrue(self.c.request(cmd)["sent"])
        self.assertEqual(self.c.request(cmd)["error"], "stale")
        self.assertEqual(self.bed.values, {"left": 40, "right": 80})
        self.assertEqual(self.bed.writes, [("left", 40)])

    def test_right_does_not_change_left(self):
        self.c.request(self.edit("right", 75))
        self.assertEqual(self.bed.values, {"left": 35, "right": 75})
        self.assertEqual(self.bed.writes, [("right", 75)])

    def test_shared_pump_rest(self):
        self.c.request(self.edit())
        cmd = self.edit("right", 90)
        self.assertEqual(self.c.request(cmd)["error"], "busy")
        self.clock += 16
        self.assertTrue(self.c.request(cmd)["sent"])

    def test_invalid_commands(self):
        cmd = self.edit()
        for change in ({"value": v} for v in (-5, 0, 37, 105, 40.0, True, "35", None)):
            self.assertEqual(self.c.request(cmd | change)["error"], "invalid")
        for change in [{"side": "both"}, {"side": "L"}, {"bed": "override"}, {"revision": 1}]:
            self.assertEqual(self.c.request(cmd | change)["error"], "invalid")
        self.assertEqual(self.bed.writes, [])

    def test_outside_change_and_stale_snapshot(self):
        cmd = self.edit()
        self.bed.values["right"] = 75
        self.assertEqual(self.c.request(cmd)["error"], "stale")
        cmd = self.edit()
        self.clock += 121
        self.assertEqual(self.c.request(cmd)["error"], "stale")
        self.assertEqual(self.bed.writes, [])

    def test_bed_switch_cancels_pending_edits(self):
        cmd = self.edit()
        b.save_config({"bed": "another-bed"}, self.path)
        self.assertEqual(self.c.request(cmd)["error"], "stale")
        self.assertFalse(self.bed.writes)

    def test_do_not_retry_on_timeout(self):
        self.bed.drop = True
        cmd = self.edit()
        self.assertEqual(self.c.request(cmd)["error"], "uncertain")
        self.assertEqual(self.c.request(cmd)["error"], "stale")
        self.assertEqual(self.bed.writes, [("left", 40)])

    def test_no_change_and_lock(self):
        self.assertTrue(self.c.request(self.edit("right", 80))["ok"])
        with self.c.lock:
            self.assertEqual(self.c.request()["error"], "busy")
        self.assertFalse(self.bed.writes)

    def test_stale_cached_client_resets_and_retries_levels_once(self):
        created = []
        state = {"values": {"left": 35, "right": 80}, "writes": []}

        class FlakyClient:
            def __init__(self, idx, fail_levels=0, fail_exc=RuntimeError("session expired")):
                self.idx = idx
                self.fail_levels = fail_levels
                self.fail_exc = fail_exc
                self.calls = 0

            async def close(self):
                pass

            async def levels(self):
                self.calls += 1
                if self.fail_levels > 0:
                    self.fail_levels -= 1
                    raise self.fail_exc
                return state["values"].copy()

            async def apply(self, side, level):
                state["writes"].append((side, level))
                state["values"][side] = level

        def factory(_cfg):
            idx = len(created)
            client = FlakyClient(idx, fail_levels=0)
            created.append(client)
            return client

        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        path = Path(temp.name) / "flaky.dpapi"
        b.save_config({"password": "fixture-secret", "bed": "fixture-bed"}, path)
        ctrl = b.BedController(path, factory, lambda: self.clock)
        self.addCleanup(ctrl.close)

        # Warm the cached client.
        r1 = ctrl.request()
        self.assertTrue(r1["ok"])
        self.assertEqual(len(created), 1)

        # Simulate an expired session / disconnected keep-alive on the cached client.
        created[0].fail_levels = 1
        r2 = ctrl.request()
        self.assertTrue(r2["ok"])
        self.assertEqual(len(created), 2)
        self.assertEqual(r2["left"], 35)

        # Same recovery on pre-write levels() check inside POST.
        created[1].fail_levels = 1
        created[1].fail_exc = b.BedError("offline")
        r3 = ctrl.request({"side": "left", "value": 40, "revision": r2["revision"]})
        self.assertTrue(r3["ok"])
        self.assertTrue(r3["sent"])
        self.assertEqual(len(created), 3)
        self.assertEqual(state["writes"], [("left", 40)])

    def test_pre_apply_levels_failure_returns_offline_not_uncertain(self):
        created = []

        class FailingClient:
            def __init__(self, fail_next=False):
                self.fail_next = fail_next
                self.writes = []

            async def close(self):
                pass

            async def levels(self):
                if self.fail_next:
                    raise ConnectionError("socket reset")
                return {"left": 35, "right": 80}

            async def apply(self, side, level):
                self.writes.append((side, level))

        def factory(_cfg):
            c = FailingClient(fail_next=bool(created))
            created.append(c)
            return c

        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        path = Path(temp.name) / "fail.dpapi"
        b.save_config({"password": "fixture-secret", "bed": "fixture-bed"}, path)
        ctrl = b.BedController(path, factory, lambda: self.clock)
        self.addCleanup(ctrl.close)

        rev = ctrl.request()["revision"]
        created[0].fail_next = True
        res = ctrl.request({"side": "left", "value": 40, "revision": rev})
        self.assertEqual(res, {"ok": False, "error": "offline"})
        self.assertEqual(sum(len(c.writes) for c in created), 0)


@unittest.skipUnless(importlib.util.find_spec("aiohttp"), "use the bridge interpreter for SleepIQ client tests")
class TestProvider(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        b.import_client()
        self.bed = b.CloudBed({})
        self.bed.api = AsyncMock()
        self.record = dict(bedId="bed-1", name="test", macAddress="fixture", accountId="fixture",
                           sleeperLeftId="left-1", sleeperRightId="right-2")

    async def test_classic_library_side_mapping(self):
        self.bed.select([self.record], "bed-1")
        self.bed.api.get.return_value = {"beds": [dict(bedId="bed-1", leftSide={"sleepNumber": 50},
                                                      rightSide={"sleepNumber": 65})]}
        self.assertEqual(await self.bed.levels(), {"left": 50, "right": 65})
        for side, label in [("left", "L"), ("right", "R")]:
            await self.bed.apply(side, 45)
            self.bed.api.put.assert_awaited_with("bed/bed-1/sleepNumber", {"sleepNumber": 45, "side": label})

    async def test_invalid_reading_cannot_be_mistaken_for_a_setting(self):
        self.bed.select([self.record], "bed-1")
        self.bed.api.get.return_value = {"beds": [dict(bedId="bed-1", leftSide={"sleepNumber": 50})]}
        with self.assertRaisesRegex(b.BedError, "reading"):
            await self.bed.levels()
        self.bed.api.put.assert_not_called()

    async def test_fuzion_and_adjustment_in_progress(self):
        self.bed.select([self.record | {"generation": "fuzion"}], "bed-1")
        self.bed.api.bamkey.side_effect = ["0 38 40", "0 26 25", "1 20 25", "OK"]
        self.assertEqual(await self.bed.levels(), {"left": 40, "right": 25})
        with self.assertRaisesRegex(b.BedError, "busy"):
            await self.bed.levels()
        await self.bed.apply("right", 30)
        self.bed.api.bamkey.assert_awaited_with("bed-1", "StartSleepNumberAdjustment", args=["right", "30"])


class TestRoute(unittest.TestCase):
    def test_authorized_read_and_write_no_gui_events(self):
        bed = Mock()
        bed.request.return_value = {"ok": True}
        runner = Mock()
        token = "fixture-bridge-token"
        server = DeckBridgeServer(token, host="127.0.0.1", port=0, bed=bed, action_runner=runner)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.close)
        for method, auth, body, expected in [
            ("GET", False, None, 401), ("POST", False, "{}", 401), ("POST", True, "null", 400),
            ("POST", True, "x" * 161, 400), ("GET", True, None, 200),
            ("POST", True, '{"side":"right","value":45,"revision":"0123456789abcdef"}', 200)
        ]:
            c = http.client.HTTPConnection("127.0.0.1", server.server_port, timeout=2)
            headers = {"Content-Type": "application/json"}
            if auth:
                headers["Authorization"] = "Bearer " + token
            c.request(method, "/api/bed", body, headers)
            r = c.getresponse()
            self.assertEqual(r.status, expected)
            r.read()
            c.close()
        self.assertEqual(bed.request.call_count, 2)
        bed.request.assert_called_with({"side": "right", "value": 45, "revision": "0123456789abcdef"})
        runner.assert_not_called()
