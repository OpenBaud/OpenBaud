"""Real C state machine, private GPIO/locks; reboot spawning is link-wrapped."""
import fcntl
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = Path(os.environ.get('GW_BUTTON_TEST_FIXTURE', str(ROOT / 'tests/button_fixture')))
# LeakSanitizer's exit scan on embedded ARM is separate from module shutdown.
EXIT_TIMEOUT = float(os.environ.get('GW_TEST_EXIT_TIMEOUT', '2'))


class Buttons(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='gw-buttons-')
        self.path = Path(self.tmp.name)
        for pin in (96, 103):
            folder = self.path / f'gpio{pin}'
            folder.mkdir()
            (folder / 'direction').write_text('in\n')
            (folder / 'value').write_text('1\n')
        self.reboot_gate = self.path / 'finish-reboot'
        self.env = dict(os.environ, GW_GPIO_ROOT=str(self.path),
                        GW_BUTTON_LOCK=str(self.path / 'owner.lock'),
                        GW_BUTTON_PRIMARY_LOCK=str(self.path / 'primary.lock'),
                        GW_BUTTON_ENTRY=str(self.path / 'entry.sh'),
                        GW_BUTTON_TEST_REBOOT_GATE=str(self.reboot_gate))
        (self.path / 'entry.sh').write_bytes((ROOT / 'deploy/btn_reboot.sh').read_bytes())
        self.children = []

    def tearDown(self):
        for proc, stream in self.children:
            if proc.poll() is None:
                proc.terminate()
            try:
                self.assertEqual(proc.wait(timeout=EXIT_TIMEOUT), 0)
            finally:
                if proc.poll() is None:
                    proc.kill(); proc.wait()
                stream.close()
        self.tmp.cleanup()

    def start(self, mode='primary'):
        name = self.path / f'out-{len(self.children)}'
        stream = name.open('w')
        proc = subprocess.Popen([str(FIXTURE), mode], env=self.env,
                                stdout=stream, stderr=subprocess.STDOUT)
        proc.output_path = name
        self.children.append((proc, stream))
        return proc

    def state(self, proc):
        lines = proc.output_path.read_text().splitlines(keepends=True)
        states = [json.loads(s) for s in lines if s.startswith('{') and s.endswith('\n')]
        return states[-1] if states else {}

    def wait(self, proc, condition, timeout=3):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            state = self.state(proc)
            if condition(state):
                return state
            self.assertIsNone(proc.poll(), state)
            time.sleep(.02)
        self.fail(str(self.state(proc)))

    def ready(self, proc):
        return self.wait(proc, lambda s: s.get('managed') and s.get('armed'))

    def value(self, value, pin=96):
        # Preserve the inode and avoid transient empty values from file truncation.
        with (self.path / f'gpio{pin}' / 'value').open('r+b', buffering=0) as stream:
            os.pwrite(stream.fileno(), (str(value) + '\n').encode(), 0)

    def test_debounce_once_per_press_and_reset_ignored(self):
        proc = self.start(); self.ready(proc)
        self.value(0, 103); time.sleep(.7)
        self.assertEqual(self.state(proc)['requests'], 0)
        for _ in range(3):
            self.value(0); time.sleep(.17); self.value(1); time.sleep(.17)
        self.assertEqual(self.state(proc)['requests'], 0)
        self.value(0)
        state = self.wait(proc, lambda s: s.get('requests') == 1)
        self.assertEqual(state['phase'], 'reboot-requested')
        time.sleep(.8); self.assertEqual(self.state(proc)['requests'], 1)
        self.value(1); self.ready(proc); self.value(0)
        self.wait(proc, lambda s: s.get('requests') == 2)

    def test_boot_held_requires_release(self):
        self.value(0); proc = self.start()
        self.wait(proc, lambda s: s.get('managed'))
        time.sleep(.8); self.assertEqual(self.state(proc)['requests'], 0)
        self.value(1); self.ready(proc); self.value(0)
        self.wait(proc, lambda s: s.get('requests') == 1)

    def test_sample_gap_does_not_join_two_presses(self):
        proc = self.start()
        self.ready(proc)
        self.value(0)
        self.wait(proc, lambda s: s.get('phase') == 'debouncing')
        proc.send_signal(signal.SIGSTOP)
        try:
            _, status = os.waitpid(proc.pid, os.WUNTRACED)
            self.assertTrue(os.WIFSTOPPED(status))
            rows = len(proc.output_path.read_text().splitlines())
            self.value(1)
            time.sleep(.55)
            self.value(0)
        finally:
            proc.send_signal(signal.SIGCONT)
        state = self.wait(proc, lambda _: len(proc.output_path.read_text().splitlines()) >= rows + 3)
        self.assertEqual(state['requests'], 0)
        self.value(1)
        self.wait(proc, lambda s: s.get('level') == 1 and s.get('armed'))
        self.value(0)
        self.wait(proc, lambda s: s.get('requests') == 1)

    def test_binary_only_upgrade_waits_for_entry_migration(self):
        entry = self.path / 'entry.sh'
        native = entry.read_bytes(); entry.write_text('#!/bin/sh\n# original legacy script\n')
        proc = self.start()
        self.wait(proc, lambda s: s.get('phase') == 'legacy-script')
        self.value(0); time.sleep(.7)
        self.assertFalse(self.state(proc)['managed'])
        self.assertEqual(self.state(proc)['requests'], 0)
        entry.write_bytes(native)
        self.wait(proc, lambda s: s.get('managed'))
        time.sleep(.6); self.assertEqual(self.state(proc)['requests'], 0)
        self.value(1); self.ready(proc)

    def test_unreadable_input_recovers_without_reboot(self):
        proc = self.start(); self.ready(proc); self.value('x')
        self.wait(proc, lambda s: s.get('phase') == 'gpio-unavailable')
        self.value(0); time.sleep(1.3)
        self.assertEqual(self.state(proc)['requests'], 0)
        self.value(1); self.ready(proc)

    def test_output_pin_is_never_reconfigured(self):
        direction = self.path / 'gpio96/direction'
        direction.write_text('out\n'); proc = self.start()
        self.wait(proc, lambda s: s.get('phase') == 'gpio-unavailable')
        self.assertEqual(direction.read_text(), 'out\n')
        direction.write_text('in\n'); self.ready(proc)

    def test_missing_gpio_recovers(self):
        value = self.path / 'gpio96/value'; value.unlink(); proc = self.start()
        self.wait(proc, lambda s: s.get('phase') == 'gpio-unavailable')
        value.write_text('1\n'); self.ready(proc)

    def test_fallback_handoff(self):
        fallback = self.start('fallback'); self.ready(fallback)
        primary = self.start(); self.ready(primary)
        self.assertEqual(fallback.wait(timeout=max(3, EXIT_TIMEOUT)), 0)
        self.assertEqual(self.state(fallback)['phase'], 'handed-over')
        self.value(0); self.wait(primary, lambda s: s.get('requests') == 1)
        self.assertEqual(self.state(fallback)['requests'], 0)

    def test_fallback_handoff_preserves_pending_reboot(self):
        fallback = self.start('fallback-spawn')
        self.ready(fallback)
        self.value(0)
        self.wait(fallback, lambda s: s.get('rebootResult') == 'pending')
        primary = self.start()
        self.wait(primary, lambda s: s.get('managed'))
        state = self.wait(fallback, lambda s: s.get('phase') == 'handed-over')
        self.assertEqual(state['rebootResult'], 'pending')
        self.assertIsNone(fallback.poll())
        self.assertEqual(self.state(primary)['requests'], 0)
        self.reboot_gate.touch()
        self.assertEqual(fallback.wait(timeout=max(3, EXIT_TIMEOUT)), 0)
        self.assertEqual(self.state(fallback)['rebootResult'], 'accepted')

    def test_primary_first_fallback_exits(self):
        primary = self.start(); self.ready(primary)
        fallback = self.start('fallback')
        self.assertEqual(fallback.wait(timeout=max(3, EXIT_TIMEOUT)), 0)
        self.assertTrue(self.state(primary)['managed'])

    def test_primary_dies_before_handoff_fallback_resumes(self):
        fallback = self.start('fallback'); self.ready(fallback)
        # A gate models a primary that announced intent but died before ownership.
        with (self.path / 'primary.lock').open('r+') as gate:
            fcntl.flock(gate, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.wait(fallback, lambda s: s.get('phase') == 'yielding')
        self.ready(fallback); self.value(0)
        self.wait(fallback, lambda s: s.get('requests') == 1)

    def test_duplicate_primary_and_fallback_cannot_act(self):
        primary = self.start(); self.ready(primary)
        duplicate = self.start()
        self.wait(duplicate, lambda s: s.get('phase') == 'primary-busy')
        self.value(0); self.wait(primary, lambda s: s.get('requests') == 1)
        self.assertEqual(self.state(duplicate)['requests'], 0)
        primary.terminate(); self.assertEqual(primary.wait(timeout=EXIT_TIMEOUT), 0)
        self.wait(duplicate, lambda s: s.get('managed'))
        time.sleep(.7); self.assertEqual(self.state(duplicate)['requests'], 0)
        self.value(1); self.ready(duplicate)

    def test_duplicate_fallback_exits(self):
        first = self.start('fallback'); self.ready(first)
        other = self.start('fallback'); self.assertEqual(other.wait(timeout=max(3, EXIT_TIMEOUT)), 0)
        self.assertEqual(self.state(other)['phase'], 'duplicate')

    def test_symlink_lock_refused(self):
        target = self.path / 'target'; target.write_text('keep')
        (self.path / 'owner.lock').symlink_to(target)
        proc = self.start(); self.wait(proc, lambda s: s.get('phase') == 'waiting-owner')
        self.value(0); time.sleep(.8)
        self.assertEqual(self.state(proc)['requests'], 0)
        self.assertEqual(target.read_text(), 'keep')

    def test_request_failure_is_latched_until_release(self):
        proc = self.start('request-fail'); self.ready(proc); self.value(0)
        self.wait(proc, lambda s: s.get('phase') == 'reboot-failed')
        time.sleep(.7); self.assertEqual(self.state(proc)['requests'], 1)
        self.value(1); self.ready(proc); self.value(0)
        self.wait(proc, lambda s: s.get('requests') == 2)

    def test_reboot_failure_after_release_remains_visible(self):
        proc = self.start('spawn-gated-fail')
        self.ready(proc)
        self.value(0)
        self.wait(proc, lambda s: s.get('rebootResult') == 'pending')
        self.value(1)
        self.ready(proc)
        self.reboot_gate.touch()
        state = self.wait(proc, lambda s: s.get('rebootResult') == 'failed')
        self.assertEqual(state['phase'], 'watching')
        time.sleep(.2)
        self.assertEqual(self.state(proc)['rebootResult'], 'failed')

    def test_safe_spawn_success_error_nonzero_and_timeout(self):
        for mode in ('spawn-ok', 'spawn-error', 'spawn-fail', 'spawn-timeout'):
            with self.subTest(mode=mode):
                self.value(1); proc = self.start(mode); self.ready(proc); self.value(0)
                self.wait(proc, lambda s: s.get('requests') == 1)
                expected = 'reboot-requested' if mode == 'spawn-ok' else 'reboot-timeout' if mode == 'spawn-timeout' else 'reboot-failed'
                self.wait(proc, lambda s: s.get('phase') == expected, timeout=7)
                result = 'accepted' if mode == 'spawn-ok' else 'timeout' if mode == 'spawn-timeout' else 'failed'
                self.wait(proc, lambda s: s.get('rebootResult') == result)
                self.assertEqual(self.state(proc)['requests'], 1)
                proc.terminate(); self.assertEqual(proc.wait(timeout=EXIT_TIMEOUT), 0)


if __name__ == '__main__':
    unittest.main(verbosity=2)
