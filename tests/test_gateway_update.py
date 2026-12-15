"""Transaction regressions on a disposable filesystem. Run with python3."""
import hashlib
import io
import json
import runpy
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, call, patch

SOURCE = Path(__file__).resolve().parents[1] / "tools/openbaud-update"


class InstallationCheckTest(unittest.TestCase):
    def setUp(self):
        script = SOURCE.parents[1] / "deploy/finalize-install.py"
        self.check = runpy.run_path(str(script))["check_online_update"]
        self.start = {"job": "first", "phase": "checking"}

    def test_waits_for_result_of_same_job(self):
        for phase in ("current", "available"):
            api = Mock(side_effect=[self.start, self.start, {"job": "first", "phase": phase}])
            with self.subTest(phase=phase), patch("time.sleep"), patch.dict(self.check.__globals__, api=api):
                self.check("token")
                endpoint = "/api/settings/gateway-update"
                self.assertEqual(api.call_args_list, [
                    call("token", endpoint + "/check", {}), call("token", endpoint), call("token", endpoint)
                ])

    def test_failed_or_replaced_check_does_not_pass(self):
        for status in ({"job": "first", "phase": "failed"}, {"job": "other", "phase": "current"}):
            api = Mock(side_effect=[self.start, status])
            with self.subTest(status=status), patch("time.sleep"), patch.dict(self.check.__globals__, api=api):
                with self.assertRaises(RuntimeError):
                    self.check("token")

    def test_update_check_timeout(self):
        with patch.dict(self.check.__globals__, api=lambda *args: self.start), \
                patch("time.monotonic", side_effect=[0, 61]):
            with self.assertRaisesRegex(RuntimeError, "timed out"):
                self.check("token")


class GatewayUpdateTest(unittest.TestCase):
    def setUp(self):
        self.u = runpy.run_path(str(SOURCE))
        self.globals = self.u["install"].__globals__
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.bin = self.root / "gw-agent"
        self.bin.write_bytes(b"old executable")
        self.c = {"tag":"v0.3.2", "digest":"a"*64, "size":3, "url":"https://github.com/test"}
        self.s = {"job":"123", "port":8080, "current":"v0.3.1", "phase":"downloading", "release":self.c}
        self.restore_checks = []
        def health(port, tag, required):
            self.assertEqual(required, {"sensor"})
            self.restore_checks.append(tag)
        self.globals.update(ROOT=self.root, BIN=self.bin, candidate=lambda ref: self.c,
            active_binary=lambda: None, verify_guard=lambda: None,
            gateway=lambda port,path: {"version":"0.3.1","app":"gw-agent"},
            running=lambda port: {"sensor"}, systemctl=lambda *args: "",
            healthy=health, download=lambda c,p: p.write_bytes(b"pkg"),
            unpack=lambda src,dst,tag: dst.write_bytes(b"new executable"))
        self.globals["save"]("state.json",self.s)
        self.addCleanup(patch.stopall)
        patch("platform.machine", return_value="aarch64").start()

    def work(self):
        self.u["worker"]("123")
        return self.u["read"]("state.json")

    def test_install_and_retry_after_success(self):
        self.assertEqual(self.work()["phase"], "installed")
        self.assertEqual(self.bin.read_bytes(),b"new executable")
        self.assertEqual(self.restore_checks,["v0.3.2"])
        self.assertFalse(self.u["read"]("transaction.json"))
        self.assertEqual(self.work()["phase"],"installed")
        self.assertEqual(self.restore_checks,["v0.3.2"])

    def test_failed_health_rolls_back_and_verifies_old_instances(self):
        original = self.globals["healthy"]
        def health(port,tag,ids):
            original(port,tag,ids)
            if tag == "v0.3.2":
                raise self.u["UpdateError"]("Collection missing")
        self.globals["healthy"] = health
        self.assertEqual(self.work()["phase"],"rolledBack")
        self.assertEqual(self.restore_checks,["v0.3.2","v0.3.1"])
        self.assertEqual(self.bin.read_bytes(),b"old executable")

    def test_unhealthy_old_service_stops_retrying_and_keeps_boot_recovery(self):
        def unavailable(*args): raise self.u["UpdateError"]("Health unavailable")
        self.globals["healthy"]=unavailable
        self.assertEqual(self.work()["phase"],"recoveryRequired")
        self.assertEqual(self.bin.read_bytes(),b"old executable")
        self.assertTrue(self.u["read"]("transaction.json"))
        self.u["recover"]()
        self.assertEqual(self.u["read"]("state.json")["phase"],"rolledBack")

    def test_boot_after_interruption(self):
        class PowerLoss(BaseException): pass
        def off(*args): raise PowerLoss()
        self.globals["systemctl"] = off
        with self.assertRaises(PowerLoss): self.work()
        self.assertEqual(self.bin.read_bytes(),b"new executable")
        self.u["recover"]()
        self.assertEqual(self.bin.read_bytes(),b"old executable")
        self.assertFalse(self.u["read"]("transaction.json"))

    def test_changed_release_and_stale_confirmation(self):
        self.globals["candidate"] = lambda ref: dict(self.c,digest="b"*64)
        self.assertEqual(self.work()["phase"],"failed")
        self.assertEqual(self.bin.read_bytes(),b"old executable")
        self.u["state"](self.s,"available")
        with self.assertRaises(self.u["UpdateError"]):
            self.u["enqueue"]("install","v0.3.1",8080,"v0.3.2","b"*64)
        with self.u["lock"]():
            with self.assertRaises(BlockingIOError):self.u["enqueue"]("check","v0.3.1",8080)

    def test_bad_digest_and_size(self):
        self.globals["open_release"] = lambda url: io.BytesIO(b"pkg")
        for c in [dict(self.c),dict(self.c,size=1)]:
            with self.assertRaises(self.u["UpdateError"]):
                self.u["download"](c,self.root/"pkg")
        self.u["download"](dict(self.c,digest=hashlib.sha256(b"pkg").hexdigest()),self.root/"pkg")
        self.assertGreater(self.u["version"]("v0.10.0"),self.u["version"]("v0.9.9"))

    def test_collection_health_uses_running_instances(self):
        self.globals["gateway"]=lambda *args: {"runtime":[{"id":"a","phase":"running"},{"id":"b","phase":"failed"}]}
        self.assertEqual(self.u["running"](8080),{"a"})

    def test_health_requires_original_instances_and_stable_process(self):
        probe = self.u["healthy"]
        self.globals["gateway"] = lambda *args: {"app":"gw-agent", "version":"0.3.2"}
        pid = iter([5,5,6,6,6,6])
        self.globals["active_binary"] = lambda: next(pid)
        readings = iter([{"sensor"}]*3 + [set()] + [{"sensor"}]*2)
        self.globals["running"] = lambda port: next(readings)
        with patch("time.sleep"), patch("time.monotonic", side_effect=[0,0,1,2,3,4,5,95]):
            with self.assertRaises(self.u["UpdateError"]):
                probe(8080,"v0.3.2",{"sensor"})

    def test_interrupted_check_can_be_retried(self):
        self.u["recover"]()
        self.assertEqual(self.u["read"]("state.json")["phase"],"failed")

if __name__ == "__main__":
    unittest.main()
