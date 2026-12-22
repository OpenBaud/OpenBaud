"""HTTP hardware checks with no plugin registry, plugin worker or physical I/O."""
from concurrent.futures import ThreadPoolExecutor
import contextlib
import errno
import fcntl
import http.client
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import tempfile
import termios
import time
from tty import setraw

FIXTURE = Path(__file__).with_name("httpd_fixture").resolve()


@contextlib.contextmanager
def gateway(home, tty):
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    env = dict(os.environ, GW_TOKEN="hardware-test", GW_AUTH_FILE=str(home / "auth.env"),
               GW_PLUGIN_SERIAL_PORTS=tty, GW_DEVICE_TYPE=str(home / "model"),
               GW_DEVICE_CONFIG=str(home / "config"), GW_GPIO_ROOT=str(home),
               GW_GPIO_DEBUG=str(home / "debug"))
    env.pop("GW_PLUGIN_HOME", None)  # httpd_fixture skips plugins_init and plugin_runtime_start

    def read(token="hardware-test", expected=200, body=None, setup=True, route="serial", disconnect=False):
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as conn:
            headers = {"X-GW-Token": token}
            if body is None:
                conn.request("GET", "/api/settings/hardware", headers=headers)
            else:
                if setup:
                    headers["X-GW-Setup"] = "1"
                headers["Content-Type"] = "application/json"
                conn.request("POST", "/api/settings/hardware/" + route,
                             body if isinstance(body, str) else json.dumps(body), headers)
                if disconnect:
                    return
            response = conn.getresponse()
            assert response.status == expected, response.status
            assert response.getheader("Cache-Control") == "no-store"
            return json.loads(response.read())

    proc = subprocess.Popen([str(FIXTURE), str(port)], env=env)
    read.process = proc
    try:
        for _ in range(100):
            try:
                read("wrong", 401)
                break
            except OSError:
                time.sleep(.02)
        else:
            raise AssertionError("HTTP fixture did not start")
        yield read
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def frame(*values):
    crc = 0xffff
    for byte in values:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xA001 if crc & 1 else 0)
    return bytes(values) + crc.to_bytes(2, "little")


def take_request(fd):
    # The gateway opens and closes the slave end for every check. Linux
    # returns EIO on the master while the slave is closed.
    pending = b""
    until = time.monotonic() + 2
    while time.monotonic() < until and len(pending) < 8:
        if not select.select([fd], [], [], .1)[0]:
            continue
        try:
            pending += os.read(fd, 128)
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            time.sleep(.002)
    assert pending == bytes.fromhex("01 03 00 00 00 01 84 0a"), pending
    return pending


def check_rtu(home):
    with contextlib.ExitStack() as stack, ThreadPoolExecutor(1) as pool:
        ports, masters, saved = {}, {}, {}
        for i in range(1, 6):
            name = "COM%d" % i
            master, slave = os.openpty()
            stack.callback(os.close, master)
            masters[name] = master
            ports[name] = os.ttyname(slave)
            if name == "COM2":
                # Preserve binary bytes arriving after the fixture has closed the port.
                setraw(slave)
            saved[name] = termios.tcgetattr(slave)
            os.close(slave)
        (home / "config").write_text(json.dumps({"M150UB":{"file-map":ports}}))
        with gateway(home, ":".join(ports.values())) as read:
            def test(name, expected=200):
                return read(body={"port":name}, expected=expected)

            def released(name):
                fd = os.open(ports[name], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                try:
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    assert termios.tcgetattr(fd) == saved[name]
                    assert fcntl.ioctl(fd, 0x80045440, bytes(4)) == bytes(4)  # Linux TIOCGEXCL
                    assert not select.select([masters[name]], [], [], 0)[0]  # no retransmission
                finally:
                    os.close(fd)

            read(token="wrong", body={"port":"COM1"}, expected=401)
            read(body={"port":"COM1"}, setup=False, expected=403)
            for body in ({}, {"port":ports["COM1"]}, {"port":"COM6"}, {"port":"COM1","function":6},
                         {"port":"COM1","path":ports["COM2"]}, '{"port":"COM1","port":"COM2"}'):
                read(body=body, expected=400)
            with open(ports["COM1"], "rb", buffering=0) as occupied:
                assert read()["serial"][0]["state"] == "busy"
                assert test("COM1", 409)["status"] == "busy"  # visible owner without flock
                fcntl.flock(occupied, fcntl.LOCK_EX | fcntl.LOCK_NB)
                assert test("COM1", 409)["status"] == "busy"
                assert not select.select([masters["COM1"]], [], [], 0)[0]
            reply = frame(1, 3, 2, 0x12, 0x34)
            for name in ports:
                future = pool.submit(test, name)
                request = take_request(masters[name])
                if name == "COM1":
                    assert test("COM2", 409)["status"] == "checking"
                    assert read()["serial"][0]["state"] == "busy"
                    os.write(masters[name], request)  # real reply after adapter echo
                    time.sleep(.02)
                os.write(masters[name], reply[:3])
                os.write(masters[name], reply[3:])
                r = future.result(timeout=3)
                assert r["port"] == name and r["status"] == "ok" and r["value"] == 0x1234, r
                released(name)

            master = masters["COM2"]
            def fresh_read():
                # No fixture-side flush. Require a new request and a different value.
                future = pool.submit(test, "COM2")
                take_request(master)
                os.write(master, frame(1, 3, 2, 0, 42))
                result = future.result(timeout=3)
                assert result["status"] == "ok" and result["value"] == 42, result
                released("COM2")

            # A driver can deliver several continuous 9600 8N1 characters at once.
            for batch in (2, 3, 4, 5):
                future = pool.submit(test, "COM2")
                take_request(master)
                for offset in range(0, len(reply), batch):
                    chunk = reply[offset:offset+batch]
                    time.sleep(len(chunk) * 10 / 9600)
                    os.write(master, chunk)
                result = future.result(timeout=3)
                assert result["status"] == "ok" and result["value"] == 0x1234, result
                released("COM2")

            def check_cooldown(result):
                assert result["retryAfterMs"] == 1000, result
                blocked = test("COM2", 409)
                assert blocked["status"] == "cooldown" and 0 < blocked["retryAfterMs"] <= 1000
                released("COM2")  # no bytes sent on an early retry
                # The guard only applies to the timed-out port.
                future = pool.submit(test, "COM3")
                take_request(masters["COM3"])
                os.write(masters["COM3"], reply)
                assert future.result()["status"] == "ok"
                released("COM3")
                os.write(master, reply)  # old frame arriving while the port is cooling down
                time.sleep(blocked["retryAfterMs"] / 1000)
                fresh_read()  # a new request and new response are required after the wait

            for gap in (.02, .80):
                future = pool.submit(test, "COM2")
                take_request(master)
                os.write(master, reply[:3])
                time.sleep(gap)
                os.write(master, reply[3:])
                assert future.result()["status"] == "invalid"
                fresh_read()  # four leftover bytes from the split reply

            # The first read may deliver an entire late frame after a scheduler stall.
            future = pool.submit(test, "COM2")
            take_request(master)
            time.sleep(.02)
            try:
                read.process.send_signal(signal.SIGSTOP)
                time.sleep(1.10)
                os.write(master, reply)
            finally:
                read.process.send_signal(signal.SIGCONT)
            late = future.result(timeout=3)
            assert late["status"] == "timeout" and "value" not in late, late
            check_cooldown(late)

            # Incoming traffic during the quiet window must still prevent transmission.
            future = pool.submit(test, "COM2", 409)
            end = time.monotonic() + 2
            while not future.done() and time.monotonic() < end:
                os.write(master, b"U")
                time.sleep(.002)
            assert future.result(timeout=3)["status"] == "busy"
            released("COM2")
            fresh_read()

            for send, status in [(frame(1,0x83,2),"exception"), (reply[:-1]+bytes([reply[-1]^1]),"crc"),
                                 (frame(2,3,2,0,1),"invalid"), (frame(1,4,2,0,1),"invalid"),
                                 (frame(1,3,4,0,1),"invalid"), (reply[:3],"invalid"), (reply+b"x","invalid"),
                                 ("echo","echo"), (None,"timeout")]:
                future = pool.submit(test, "COM2")
                request = take_request(masters["COM2"])
                if send:
                    os.write(masters["COM2"], request if send == "echo" else send)
                r = future.result(timeout=3)
                assert r["status"] == status and "value" not in r, r
                if status == "exception":
                    assert r["exception"] == 2
                released("COM2")
                if status in ("timeout", "echo"):
                    check_cooldown(r)
            print("PASS batched RTU input, split frames, late responses and per-port cooldown without retransmission")
            assert all(item["state"] == "detected" for item in read()["serial"])
    print("PASS 5 isolated RTU ports, single FC03, busy guard, malformed/exception/echo/timeout, restore and release")


def wait_level(path, value, timeout=3):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        if path.read_text().strip() == str(int(value)):
            return time.monotonic()
        time.sleep(.005)
    raise AssertionError((path, value))


def check_outputs(home, outputs):
    files = [p / "value" for p in outputs]
    for gpio, initial in zip(outputs, ("0", "1")):
        (gpio / "direction").write_text("out\n")
        (gpio / "active_low").write_text("0\n")
        (gpio / "value").write_text(initial + "\n")
    stamps = lambda: [(p.stat().st_mtime_ns, p.read_bytes()) for p in files]
    low = {"port":"DO1","expected":False}
    high = {"port":"DO2","expected":True}
    with gateway(home, "") as read, ThreadPoolExecutor(1) as pool:
        def pulse(body, **kw):
            return read(body=body, route="do", **kw)

        before = stamps()
        pulse(low, token="wrong", expected=401)
        pulse(low, setup=False, expected=403)
        for bad in ({}, {"port":"DO1"}, {"PORT":"DO1","expected":False}, dict(low, port="DI1"), dict(low, port="DO3"),
                    dict(low, port="COM1"), dict(low, expected=0), dict(low, expected=None),
                    dict(low, duration=1), dict(low, value=True), dict(low, path=str(files[1])),
                    '{"port":"DO1","expected":false,"expected":true}'):
            pulse(bad, expected=400)
        assert pulse(dict(low, expected=True), expected=409)["status"] == "changed"
        for path, value in [(home / "model","OTHER"),(outputs[0]/"direction","in"),
                            (outputs[0]/"active_low","1")]:
            old = path.read_text()
            path.write_text(value + "\n")
            assert pulse(low)["status"] == "unavailable"
            path.write_text(old)
        assert stamps() == before
        intervals = []
        for i, body in enumerate([low, high]):
            other = stamps()[1-i]
            job = pool.submit(pulse, body)
            start = wait_level(files[i], not body["expected"])
            assert read()["digital"][2+i].get("checking") and not job.done()
            # The existing HTTP check thread does all of the work.
            tasks = Path("/proc/%d/task" % read.process.pid)
            assert not any(p.read_text().strip() for p in tasks.glob("*/children") if p.exists())
            assert not list(home.glob("*.pending"))
            assert pulse(low, expected=409)["status"] == "checking"
            assert pulse(high, expected=409)["status"] == "checking"
            assert read(body={"port":"COM1"}, expected=409)["status"] == "checking"
            end = wait_level(files[i], body["expected"])
            reply = job.result()
            assert reply["status"] == "ok" and reply["level"] is body["expected"], reply
            assert reply["port"] == body["port"] and reply["sampledAtMs"] > 0
            assert 1.9 < end-start < 2.6, end-start
            intervals.append(round(end-start,3))
            assert other == stamps()[1-i]
            assert read()["digital"][2+i] == {"name":body["port"],"level":body["expected"],"direction":"output"}
        # A readback failure must not prevent the write back to the original fd.
        job = pool.submit(pulse, low)
        wait_level(files[0], True)
        direction = outputs[0]/"direction"
        saved = direction.read_bytes()
        direction.unlink()
        failed = job.result()
        assert failed["status"] == "restore_failed" and "level" not in failed
        assert files[0].read_text().strip() == "0"
        # A matching value alone is not enough while the board cannot be verified.
        model = home / "model"
        saved_model = model.read_bytes()
        model.write_text("OTHER\n")
        try:
            pending = read()["digital"][2]
            assert pending["restoreFailed"] and pending["level"] is None
        finally:
            model.write_bytes(saved_model)
        warning = read()["digital"][2]
        assert warning["restoreFailed"] and warning["original"] is False and warning["level"] is None
        direction.write_bytes(saved)
        before = stamps()
        assert read()["digital"][2] == {"name":"DO1","direction":"output","level":False}
        assert stamps() == before  # a matching read clears the warning without another write
        # A failed hold cannot be reported as a successful test.
        job = pool.submit(pulse, high)
        wait_level(files[1], False)
        time.sleep(.05)
        files[1].write_text("1\n")
        assert job.result()["status"] == "test_failed" and files[1].read_text().strip() == "1"
        # Drop the browser connection after the request. No client-side restore call.
        pulse(low, disconnect=True)
        start = wait_level(files[0], True)
        assert 1.9 < wait_level(files[0], False) - start < 2.6
    # A normal SIGTERM while the output is flipped waits for restoration.
    with gateway(home, "") as read:
        read(body=high, route="do", disconnect=True)
        wait_level(files[1], False)
    assert [f.read_text().strip() for f in files] == ["0","1"]
    print("PASS DO1 0->1->0, DO2 1->0->1, seconds:", intervals,
          "authorization, stale state, overlap, disconnect, shutdown and readback failures")


def check_readback(home):
    output = home/"gpio15/value"
    low = {"port":"DO1", "expected":False}
    with gateway(home, "") as read, ThreadPoolExecutor(1) as pool:
        job = pool.submit(read, body=low, route="do")
        wait_level(output, True)
        # Simulate a pin that still reads high after writing back to the open fd.
        replacement = home/"replacement"
        replacement.write_bytes(output.read_bytes())
        replacement.replace(output)
        assert job.result()["status"] == "restore_failed"
        before = output.stat().st_mtime_ns
        for _ in range(2):
            state = read()["digital"][2]
            assert state["restoreFailed"] and state["level"] is True and state["original"] is False
        # Losing the board model must not hide a pending restore or read GPIO.
        model = home/"model"
        saved = model.read_bytes()
        model.unlink()
        try:
            for _ in range(2):
                rows = read()["digital"]
                assert len(rows) == 4 and all(row["level"] is None for row in rows), rows
                assert rows[2]["restoreFailed"] and rows[2]["original"] is False
                assert rows[2]["name"] == "DO1" and "restoreFailed" not in rows[3]
            assert output.stat().st_mtime_ns == before
        finally:
            model.write_bytes(saved)
        assert read()["digital"][2]["restoreFailed"]  # model restored, pin still high
        assert read(body=dict(low,expected=True),route="do")["status"] == "restore_failed"
        assert output.stat().st_mtime_ns == before and not list(home.glob("*.pending"))
        assert read()["digital"][3]["level"] is True
    # Starting the service only observes the current level. It cannot replay an old pulse.
    with gateway(home, "") as read:
        assert read()["digital"][2] == {"name":"DO1","direction":"output","level":True}
        assert output.stat().st_mtime_ns == before
        output.write_text("0\n")
        assert read()["digital"][2]["level"] is False
    print("PASS in-process pulse, read-only refresh, unconfirmed level warning and no restart write")


def run():
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        home = Path(tmp)
        master, slave = os.openpty()
        stack.callback(os.close, master)
        stack.callback(os.close, slave)
        tty = os.ttyname(slave)
        initial = termios.tcgetattr(slave)
        (home / "model").write_text("M150UB\n")
        mapping = {"COM2":"/dev/ttyS987654", "COM1":tty, "Mod4G":"/dev/ttyUSB0"}
        (home / "config").write_text(json.dumps({"M150UB":{"file-map":mapping}}))
        (home / "debug").write_text(" gpio-19 ( |di1 ) in  hi\n gpio-18 ( |di2 ) in  lo\n")
        outputs = [home / "gpio15", home / "gpio20"]
        for gpio, level in zip(outputs, ("0","1")):
            gpio.mkdir()
            (gpio / "direction").write_text("out\n")
            (gpio / "active_low").write_text("0\n")
            (gpio / "value").write_text(level + "\n")

        def stamps():
            return [(p.read_bytes(), p.stat().st_mtime_ns) for gpio in outputs for p in sorted(gpio.iterdir())]

        before = stamps()
        with gateway(home, tty) as read:
            first = read()
            assert first["serialMappingStatus"] == "ready"
            assert first["serial"] == [{"name":"COM1","state":"busy"},{"name":"COM2","state":"missing"}],first
            assert first["digital"] == [
                {"name":"DI1","direction":"input","level":True},
                {"name":"DI2","direction":"input","level":False},
                {"name":"DO1","direction":"output","level":False},
                {"name":"DO2","direction":"output","level":True}]
            fcntl.flock(slave, fcntl.LOCK_EX | fcntl.LOCK_NB)
            (home / "debug").write_text(" gpio-19 ( |di1 ) in  lo\n gpio-18 ( |other ) in  hi\n")
            second = read()
            assert second["sampledAtMs"] >= first["sampledAtMs"] > 0
            assert second["serial"][0]["state"] == "busy", second
            assert [p["level"] for p in second["digital"]] == [False, None, False, True]
            assert stamps() == before
            fcntl.flock(slave, fcntl.LOCK_UN)
            (outputs[0] / "direction").write_text("in\n")
            (outputs[1] / "active_low").write_text("1\n")
            third = read()
            assert third["serial"][0]["state"] == "busy"  # still open after LOCK_UN
            assert [p["level"] for p in third["digital"]] == [False, None, None, None]
            assert termios.tcgetattr(slave) == initial and not select.select([master], [], [], 0)[0]

        check_rtu(home)
        check_outputs(home, outputs)
        check_readback(home)
        (home / "model").write_text("OTHER\n")
        with gateway(home, tty) as read:
            unknown = read()
            assert unknown["serialMappingStatus"] == "unavailable"
            assert unknown["serial"] == unknown["digital"] == []
    print("PASS standalone status: fresh levels, locks, no passive serial traffic or output writes")


if __name__ == "__main__":
    run()
