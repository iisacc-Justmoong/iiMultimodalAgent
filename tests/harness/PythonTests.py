"""End-to-end host calls. No device, model network, application, or desktop is opened."""
import sys
import unittest
import tempfile
from pathlib import Path

sys.path.insert(0, sys.argv.pop(1))
import iiMultimodalAgent as agent
import iiAgentHarness as previous


class HarnessTests(unittest.TestCase):
    def test_legacy_name_reuses_the_same_extension(self):
        self.assertIs(previous.Harness, agent.RuntimeMount)
        self.assertIs(previous.Host, agent.Host)

    def test_persistent_engine_uses_one_history_and_host_permission(self):
        captured, reviews = [], []

        def plan(turn):
            captured.append(turn)
            if turn["messages"][-1]["role"] == "tool":
                return agent.Answer(turn["messages"][-1]["text"])
            if len(captured) == 1:
                return agent.Call("document.title", "current")
            return agent.Answer("continued")

        def approve(review):
            reviews.append(review)
            return review["name"] == "document.title"

        with tempfile.TemporaryDirectory() as root:
            workspace = Path(root, "workspace")
            workspace.mkdir()
            path = str(Path(root, "state"))
            mount = agent.RuntimeMount(agent.Host(1, 8), inspect=agent.Grant.allow)
            tool = agent.Slot("document.title", "Read the active title", agent.Grant.ask,
                              agent.Access.read, lambda j: agent.Reply("Draft " + str(j["snapshot"]["workers"])))
            self.assertEqual(mount.execute(tool)["status"], agent.Status.ready)
            config = dict(value_unit="test", estimates={"run": (10, 1, 0, .99), "document.title": (10, 1, 0, .99)})
            session = agent.Engine(path, str(workspace), "offline", plan, approve=approve, **config)
            request = agent.Start([agent.Input(agent.Kind.text, "text/plain", b"Read")])
            one = session.execute(request, mount)
            self.assertEqual(one["status"], "completed", one)
            self.assertEqual(one["text"], "Draft 1")
            self.assertEqual(len(reviews), 1)
            self.assertEqual(one["turns"], 2)
            self.assertTrue(any(t["name"] == "runtime.inspect" for t in captured[0]["tools"]))
            del session
            # Only paired messages survive. No native mount or pending approval is restored.
            resumed = agent.Engine(path, str(workspace), "offline", plan, session_id=one["session_id"], **config)
            two = resumed.execute(request)
            self.assertEqual(two["text"], "continued", two)
            self.assertEqual(two["session_id"], one["session_id"])
            self.assertFalse(any(t["name"] == "document.title" for t in captured[-1]["tools"]))
            self.assertTrue(any(m["role"] == "tool" and m["text"] == "Draft 1" for m in captured[-1]["messages"]))
            del resumed

    def test_runtime_queue_limit_is_independent_of_in_memory_history(self):
        # Fill the compact history almost completely, then reuse its mount for a durable run.
        host = agent.Host(1, 8)
        mount = agent.RuntimeMount(host, lambda turn: agent.Answer("ok"), max_bytes=4096,
                                   inspect=agent.Grant.allow)
        prefix = agent.Start([agent.Input(agent.Kind.text, "text/plain", b"x" * 4078)])
        self.assertEqual(mount.execute(prefix)["status"], agent.Status.completed)

        def plan(turn):
            last = turn["messages"][-1]
            return agent.Answer(last["text"]) if last["role"] == "tool" else agent.Call("runtime.queues", "")

        with tempfile.TemporaryDirectory() as root:
            workspace = Path(root, "work")
            workspace.mkdir()
            session = agent.Engine(str(Path(root, "state")), str(workspace), "offline", plan, approve=lambda _: True,
                                   value_unit="test", estimates={"run": (10, 1, 0, .99), "runtime.queues": (10, 1, 0, .99)})
            query = agent.Start([agent.Input(agent.Kind.text, "text/plain", b"queues")])
            result = session.execute(query, mount)
            self.assertEqual(result["status"], "completed", result)
            self.assertIn('"index":0', result["text"])
            self.assertEqual(mount.execute(query)["status"], agent.Status.limit)
            del session

    def test_video_decoder_and_session_identity(self):
        captured, decoded = [], []

        def plan(turn):
            captured.append(turn["messages"][-1]["content"])
            return agent.Answer("ok")

        def frames(mime, data):
            decoded.append((mime, data))
            return [(0, "image/png", b"first"), (40, "image/png", b"next")]

        with tempfile.TemporaryDirectory() as root:
            workspace = Path(root, "work")
            workspace.mkdir()
            path = str(Path(root, "state"))
            session = agent.Engine(path, str(workspace), "offline", plan, value_unit="test",
                                   estimates={"run": (10, 1, 0, .99)})
            batch = agent.Start([agent.Input(agent.Kind.video, "video/mp4", b"clip"),
                                 agent.Input(agent.Kind.audio, "audio/wav", b"sound")])
            with self.assertRaises((ValueError, RuntimeError)):
                session.execute(batch)
            self.assertEqual(captured, [])
            result = session.execute(batch, video_frames=frames)
            self.assertEqual(result["status"], "completed", result)
            self.assertEqual(decoded, [("video/mp4", b"clip")])
            self.assertEqual([block["type"] for block in captured[0]], ["video", "audio"])
            self.assertEqual(captured[0][0]["frames"][1]["timestamp_ms"], 40)
            self.assertEqual(captured[0][0]["frames"][0]["data"], "Zmlyc3Q=")
            del session
            with self.assertRaises(ValueError):
                agent.Engine(path, str(workspace), "other", plan, session_id=result["session_id"])
            with self.assertRaises(ValueError):
                agent.Engine(path, root, "offline", plan, session_id=result["session_id"])

    def test_oversized_control_receipt_cannot_change_core(self):
        host = agent.Host(1, 8)
        mount = agent.RuntimeMount(host, inspect=agent.Grant.allow, resize=agent.Grant.ask,
                                   max_workers=2, max_bytes=16)
        slot = agent.Slot("test.propose", "Suggest a worker change", agent.Grant.allow, agent.Access.control,
                          lambda job: agent.Reply("1234567890123456", 2))
        self.assertEqual(mount.execute(slot)["status"], agent.Status.ready)
        approvals = []

        def plan(turn):
            last = turn["messages"][-1]
            return agent.Answer(last["text"]) if last["role"] == "tool" else agent.Call("test.propose", "")

        with tempfile.TemporaryDirectory() as root:
            workspace = Path(root, "work")
            workspace.mkdir()
            estimates = {name: (10, 1, 0, .99) for name in ("run", "test.propose", "runtime.resize")}
            session = agent.Engine(str(Path(root, "state")), str(workspace), "offline", plan,
                                   approve=lambda review: not approvals.append(review["name"]),
                                   value_unit="test", estimates=estimates)
            query = agent.Start([agent.Input(agent.Kind.text, "text/plain", b"size")])
            result = session.execute(query, mount)
            self.assertEqual(result["status"], "completed", result)
            self.assertEqual(mount.execute(agent.Observe())["snapshot"]["workers"], 1)
            self.assertNotIn("runtime.resize", approvals)
            self.assertIn("limit", result["text"])
            del session

    def test_durable_default_policy_defers_without_host_evidence(self):
        with tempfile.TemporaryDirectory() as root:
            workspace = Path(root, "workspace")
            workspace.mkdir()
            called = []
            session = agent.Engine(str(Path(root, "sessions")), str(workspace), "offline", lambda t: called.append(t))
            request = agent.Start([agent.Input(agent.Kind.text, "text/plain", b"Check")])
            self.assertEqual(session.execute(request)["status"], "deferred")
            self.assertFalse(called)
            del session

    def test_multimodal_approval(self):
        host = agent.Host(1, 8)
        seen = []

        def plan(turn):
            seen.append(turn)
            if turn["step"] == 1:
                return agent.Call("sample.annotate", "apply")
            return agent.Answer(turn["history"][-1]["result"])

        def annotate(job):
            self.assertEqual(job["snapshot"]["workers"], 1)
            return agent.Reply("accepted")

        session = agent.Harness(host, plan, inspect=agent.Grant.allow)
        slot = agent.Slot("sample.annotate", "Annotate only this object", agent.Grant.ask, agent.Access.read, annotate)
        self.assertEqual(session.execute(slot)["status"], agent.Status.ready)
        request = agent.Start([agent.Input(agent.Kind.image, "image/png", b"\xff\x00"),
                               agent.Input(agent.Kind.text, "text/plain", "test".encode())])
        review = session.execute(request)
        self.assertEqual(review["status"], agent.Status.waiting)
        self.assertEqual(review["pending"]["argument"], "apply")
        self.assertEqual(seen[0]["history"][0]["inputs"][0]["data"], b"\xff\x00")
        self.assertNotIn("ticket", seen[0])
        resolve = agent.Resolve(review["ticket"], True)
        answer = session.execute(resolve)
        self.assertEqual(answer["status"], agent.Status.completed)
        self.assertEqual(answer["text"], "accepted")
        self.assertEqual(session.execute(resolve)["status"], agent.Status.stale)
        self.assertEqual(session.execute(agent.Remove("sample.annotate"))["status"], agent.Status.ready)
        self.assertIn("samples", session.execute(agent.Observe())["snapshot"])
        self.assertEqual(session.execute(agent.Reset())["status"], agent.Status.ready)

    def test_runtime_counters_and_live_revocation(self):
        host = agent.Host(1, 8)
        reviews = []

        def permit(review):
            reviews.append(review)
            return len(reviews) == 1

        session = agent.Harness(host, lambda step: agent.Call("runtime.resize", "2"),
                                resize=agent.Grant.ask, max_workers=2, authorize=permit)
        pending = session.execute(agent.Start([agent.Input(agent.Kind.runtime, "application/json", b"{}")]))
        self.assertEqual(pending["status"], agent.Status.waiting)
        self.assertEqual(session.execute(agent.Resolve(pending["ticket"], True))["status"], agent.Status.denied)
        self.assertEqual(len(reviews), 2)
        view = session.execute(agent.Observe())["snapshot"]
        self.assertEqual(view["workers"], 1)
        self.assertEqual(view["monitoring"], 1)
        self.assertEqual(view["state"], 0)
        self.assertIn("high_watermark", view)
        self.assertIn("queues", view)

    def test_session_memory_and_media(self):
        host = agent.Host()
        seen = []

        def model(step):
            seen.append(step)
            return agent.Answer("ok")

        session = agent.Harness(host, model)
        batch = [agent.Input(kind, "application/octet-stream", b"data") for kind in
                 (agent.Kind.structured, agent.Kind.audio, agent.Kind.video, agent.Kind.resource,
                  agent.Kind.pointer, agent.Kind.keyboard, agent.Kind.touch, agent.Kind.application)]
        session.execute(agent.Start(batch))
        session.execute(agent.Start(batch))
        self.assertEqual(len(seen[-1]["history"]), 3)
        self.assertEqual(seen[-1]["history"][1]["answer"], "ok")
        self.assertEqual(len(seen[-1]["history"][0]["inputs"]), len(batch))
        self.assertFalse(seen[-1]["tools"])

    def test_cancellation_and_no_implicit_access(self):
        host = agent.Host()
        session = agent.Harness(host, lambda turn: agent.Call("runtime.inspect", ""))
        data = [agent.Input(agent.Kind.text, "text/plain", b"test")]
        self.assertEqual(session.execute(agent.Start(data))["status"], agent.Status.denied)
        stop = agent.Cancellation()
        stop.cancel()
        self.assertEqual(session.execute(agent.Start(data, stop))["status"], agent.Status.cancelled)


if __name__ == "__main__":
    unittest.main()
