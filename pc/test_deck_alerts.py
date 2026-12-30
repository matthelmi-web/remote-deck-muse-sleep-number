import json
from pathlib import Path
import tempfile
import unittest
from deck_alerts import DeckAlerts, event_kind


class TestAlerts(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.dir = Path(td.name)
        self.cx = self.dir / "cx.jsonl"
        self.ag = self.dir / "ag.jsonl"
        self.ready = {"type":"event_msg", "payload":{"type":"task_complete",
                      "last_agent_message":"sensitive sample"}}
        self.choice = {"type":"response_item", "payload":{"type":"function_call",
                       "name":"request_user_input_async", "arguments":"private"}}
        self.cx.write_text(json.dumps(self.ready) + "\n")
        self.sent = []
        self.now = 0
        self.inbox = DeckAlerts(self.sent.append,
            {"codex": (self.dir, "cx.jsonl"), "antigravity": (self.dir, "ag.jsonl")},
            lambda: self.now, None)
        self.assertIsNone(self.status())

    def status(self):
        return self.inbox.status("127.0.0.1")

    def emit(self, file, obj):
        with file.open("a") as stream:
            stream.write(json.dumps(obj) + "\n")
        self.inbox.scan()

    def test_no_replay_one_push_and_no_conversation_in_payload(self):
        self.emit(self.cx, self.ready)
        first = self.status()
        self.emit(self.cx, self.ready)
        self.assertEqual(self.sent, ["127.0.0.1"])
        self.assertEqual(first, self.status())
        self.assertEqual(first["kind"], "ready")
        self.assertNotIn("sensitive", json.dumps(first))
        self.inbox.acknowledge(first["id"])
        self.assertIsNone(self.status())

    def test_decision_first_and_stale_ack_cannot_clear_another(self):
        self.emit(self.ag, {"type":"PLANNER_RESPONSE", "status":"DONE", "content":"private"})
        ready = self.status()
        self.emit(self.cx, self.choice)
        pending = self.status()
        self.assertEqual((pending["app"],pending["kind"],pending["count"]), ("codex","choice",2))
        self.inbox.acknowledge("0000000000000000")
        self.assertEqual(pending, self.status())
        self.inbox.acknowledge(pending["id"])
        self.assertEqual(ready, self.status())
        self.now = 1801
        self.assertIsNone(self.status())

    def test_user_response_clears_choice_and_new_turn_can_alert(self):
        self.emit(self.cx, self.choice)
        self.emit(self.cx, {"type":"response_item","payload":{"type":"message","role":"user"}})
        self.assertIsNone(self.status())
        self.emit(self.cx, self.ready)
        self.assertEqual(self.status()["kind"], "ready")

    def test_antigravity_tool_work_is_silent_but_question_alerts(self):
        row = {"type":"PLANNER_RESPONSE", "status":"DONE", "content":"x",
               "tool_calls":[{"name":"read_file"}]}
        self.emit(self.ag, row)
        self.assertIsNone(self.status())
        row["tool_calls"][0]["name"] = "ask_question"
        self.emit(self.ag, row)
        self.assertEqual(self.status()["kind"], "choice")
        self.emit(self.ag, {"type":"USER_INPUT"})
        self.assertIsNone(self.status())

    def test_partial_record_and_bad_line(self):
        raw = json.dumps(self.choice)
        with self.cx.open("a") as f:
            f.write("broken\n" + raw[:-1])
        self.inbox.scan()
        self.assertIsNone(self.status())
        with self.cx.open("a") as f:
            f.write(raw[-1:] + "\n")
        self.inbox.scan()
        self.assertEqual(self.status()["kind"], "choice")

    def test_expired_peer_has_no_datagram_and_reconnect_reads_pending(self):
        self.now = 120
        self.emit(self.cx, self.ready)
        self.assertFalse(self.sent)
        self.assertEqual(self.status()["kind"], "ready")
        self.assertIsNone(event_kind("codex", {"type":"event_msg", "payload":{"type":"token_count"}}))
