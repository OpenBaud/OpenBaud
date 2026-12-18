"""Regression requests against the real HTTP server using a fake connector."""
import hashlib
import http.client
import json
import os
import pathlib
import socket
import subprocess
import time
from urllib.parse import quote

ROOT = pathlib.Path(__file__).resolve().parents[1]
TOKEN = "regression+token/test"  # Synthetic credential, never a gateway secret.


def run():
    no_token = dict(os.environ)
    no_token.pop("GW_TOKEN", None)
    for value in (None, "", " \t"):
        if value is not None:
            no_token["GW_TOKEN"] = value
        result = subprocess.run([str(ROOT / "gw-agent")], env=no_token, capture_output=True, timeout=3)
        assert result.returncode == 2 and b"GW_TOKEN is required" in result.stderr
    print("PASS gateway service refuses missing, empty and whitespace-only credentials", flush=True)

    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    goal = "温度过高时发邮件"
    device = '[GW-AGENT plugin devices v1]\n{"devices":[{"name":"温度表","points":[{"value":26.38}]}]}'
    plugin = '[GW-AGENT plugin devices v1]\n{"devices":[],"plugins":[{"name":"Modbus RTU"}]}'
    app = '[GW-AGENT gateway apps v1]\n{"apps":[{"name":"温度看板","dir":"/private/app"}]}'
    history = '[GW-AGENT device history v1]\n{"references":[{"device":"温度表"}]}'
    preview = goal + "\n\n请为当前网关创建应用。" + device
    cases = [
        ({"preview": preview}, goal),
        ({"preview": "Notify me\n\nCreate an app for this gateway." + app}, "Notify me"),
        ({"preview": "只看趋势 " + history + device + app}, "只看趋势"),
        ({"preview": "看设备" + device + app}, "看设备"),
        ({"preview": "导出记录[GW-AGENT delivery context v1]\nInstructions"}, "导出记录"),
        ({"preview": "调整插件" + plugin}, "调整插件"),
        ({"preview": "更新看板" + app}, "更新看板"),
        ({"preview": "报告\n\n请为当前网关创建应用。"}, "报告"),
        ({"preview": history}, "历史数据 · 温度表"),
        ({"preview": device}, "设备 · 温度表"),
        ({"preview": plugin}, "插件 · Modbus RTU"),
        ({"preview": app}, "网关应用 · 温度看板"),
        ({"preview": device[:device.index("points")]}, "设备"),
        ({"name": "手动命名", "preview": preview}, "手动命名"),
        ({"title": "备用标题"}, "备用标题"),
        ({"preview": "解释 [GW-AGENT plugin devices v1] 的含义"}, "解释 [GW-AGENT plugin devices v1] 的含义"),
        ({"preview": "请为当前网关创建应用。"}, "请为当前网关创建应用。"),
    ]
    threads = [dict(row, id=str(i)) for i, (row, _) in enumerate(cases)]
    env = dict(os.environ, GW_TOKEN=TOKEN, GW_TEST_THREAD_LIST=json.dumps({"data": threads}))
    proc = subprocess.Popen([str(ROOT / "tests/httpd_fixture"), str(port)], env=env)
    streams = []

    def request(path, method="GET", body=None, token=None, extra=None):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
        headers = {"X-GW-Token": token} if token is not None else {}
        headers.update(extra or {})
        conn.request(method, path, body=body, headers=headers)
        response = conn.getresponse()
        status, payload = response.status, response.read()
        conn.close()
        return status, payload

    try:
        for _ in range(100):
            try:
                if request("/")[0] == 200:
                    break
            except OSError:
                time.sleep(0.02)
        else:
            raise AssertionError("fixture failed to start")

        def cached_get(path, headers=None):
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
            conn.request("GET", path, headers=headers or {})
            response = conn.getresponse()
            result = response.status, dict(response.getheaders()), response.read()
            conn.close()
            return result

        status, headers, body = cached_get("/api-docs.html")
        assert status == 200 and headers["Content-Type"].startswith("text/html")
        assert body == (ROOT / "web" / "api-docs.html").read_bytes()

        for name in ("app.js", "markdown-it.min.js", "style.css", "style.darkteal.css", "language.en.js", "setup.js", "lanbridge.js", "speech.js", "plugins.js", "plugins.css", "library.js", "library.css", "cards.js", "cards.css", "history.js", "history.css", "apps.js", "apps.css"):
            source = (ROOT / "web" / name).read_bytes()
            status, headers, body = cached_get("/" + name + "?v=regression")
            tag = '"' + hashlib.sha256(source).hexdigest() + '"'
            assert status == 200 and body == source, name
            assert headers["Content-Type"].startswith("text/css" if name.endswith('.css') else "application/javascript"),name
            assert headers["ETag"] == tag
            assert headers["Cache-Control"] == "public, no-cache"
            assert headers["Content-Length"] == str(len(source)) and headers["Date"]
            for value in (tag, "W/" + tag, '"old", W/' + tag, '"a,b", ' + tag, "*"):
                status, headers, body = cached_get("/" + name, {"if-none-match": value})
                assert status == 304 and body == b"", (name, value, status)
                assert headers["ETag"] == tag
                assert headers["Content-Length"] == str(len(source))
            for value in ('"old"', tag + "junk", "junk" + tag, "W/\"wrong\"", '"unclosed'):
                status, _, body = cached_get("/" + name, {"If-None-Match": value})
                assert status == 200 and body == source, (name, value)
        js_tag = '"' + hashlib.sha256((ROOT / "web/app.js").read_bytes()).hexdigest() + '"'
        assert cached_get("/style.css", {"If-None-Match": js_tag})[0] == 200
        for path, token, expected in (("/", None, 200), ("/api/status", None, 401),
                                      ("/api/status", TOKEN, 200)):
            headers = {"If-None-Match": "*"}
            if token is not None:
                headers["X-GW-Token"] = token
            status, headers, body = cached_get(path, headers)
            assert status == expected and body
            assert headers["Cache-Control"] == "no-store" and "ETag" not in headers
            if path == "/":
                assert headers["Content-Security-Policy"] == "frame-ancestors 'none'"
                assert headers["X-Frame-Options"] == "DENY"
        print("PASS content ETags, conditional GET lists/weak tags; HTML/API remain no-store", flush=True)

        for path in ("/api/threads", "/api/threads?search=" + quote("温度")):
            status, body = request(path, token=TOKEN)
            assert status == 200
            results = json.loads(body)["threads"]
            assert len(results) == len(cases)
            for thread, (_, expected) in zip(results, cases):
                assert thread["title"] == expected, (path, thread["id"], thread["title"][:80])
        print("PASS thread list and search hide generated context and keep user titles", flush=True)

        for path in ("/api/status", "//api/status", "///api//status/", "//api/threads", "/api//threads"):
            assert request(path)[0] == 401, path
            assert request(path, token="wrong")[0] == 401, path
            assert request(path, token=TOKEN)[0] == 200, path
        assert request("//api/threads", "POST", "{}")[0] == 401
        for path in ("/api/status", "/api/events"):
            assert request(path + "?token=" + quote(TOKEN, safe=""))[0] == 401
        assert request("/api/events/ticket", "POST", token=TOKEN)[0] == 403
        assert request("/api/events/ticket", "POST", extra={"X-GW-Setup": "1"})[0] == 401
        print("PASS credentials are accepted in headers; URL passwords and unprotected ticket requests are rejected", flush=True)

        for size in (4000, 16000, 16001):
            body = json.dumps({"text": "x" * size})
            status, _ = request("/api/threads/fixture/turns", "POST", body, TOKEN)
            assert status == (200 if size <= 16000 else 400), (size, status)
        status, body = request("/api/threads/fixture/items", token=TOKEN)
        assert status == 200
        assert json.loads(body)["items"] == [{"type": "agent_message", "text": "history reply", "id":"answer-1", "turnId":"turn-1", "phase":"final_answer"}]

        # Exactly HEAD_MAX bytes must leave room for the parser's NUL terminator.
        head = ("GET /api/status HTTP/1.1\r\nHost: localhost\r\nX-GW-Token: " + TOKEN + "\r\nX-Pad: ").encode()
        head += b"x" * (65536 - len(head) - 4) + b"\r\n\r\n"
        with socket.create_connection(("127.0.0.1", port), timeout=3) as sock:
            sock.sendall(head)
            assert sock.recv(1024).startswith(b"HTTP/1.1 200")
        print("PASS message limits, history contract and 64 KiB header boundary", flush=True)

        def raw_status(head, half_close=False):
            with socket.create_connection(("127.0.0.1", port), timeout=3) as sock:
                sock.sendall(head)
                if half_close:
                    sock.shutdown(socket.SHUT_WR)
                return int(sock.recv(4096).split(b" ")[1])

        for header in (b"Content-Length: 0\r\nContent-Length: 0", b"Content-Length: 2junk",
                       b"Content-Length: -1", b"Content-Length: +2", b"Content-Length:",
                       b"Transfer-Encoding: chunked", b"Bad Header: x"):
            assert raw_status(b"POST /api/threads HTTP/1.1\r\n" + header + b"\r\n\r\n") == 400, header
        assert raw_status(b"POST /api/threads HTTP/1.1\r\nContent-Length: 9999999999999999999999\r\n\r\n") == 413
        assert raw_status(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n", True) == 200
        assert raw_status(b"GET /" + b"x"*192 + b" HTTP/1.1\r\n\r\n") == 414
        assert request('/api/threads/fixture/turns', 'POST', '{"text":"valid"}junk', TOKEN)[0] == 400
        assert request('/api/threads/fixture/turns', 'POST', b'{"text":"a\\u0000b"}', TOKEN)[0] == 400
        assert request('/api/threads/fixture/turns', 'POST', b'{"text":"\xc0\xaf"}', TOKEN)[0] == 400
        assert request('/api/approvals/not-an-id', 'POST', '{"decision":"accept"}', TOKEN)[0] == 400
        assert request('/api/approvals/1', 'POST', '{"id":2,"decision":"accept"}', TOKEN)[0] == 400
        assert request('/api/approvals/1', 'POST', '{"decision":"accept"}', TOKEN)[0] == 400
        print("PASS strict HTTP framing, JSON/approval validation and half-closed request", flush=True)

        for thread, expected, message in (
            ('cx-busy', 503, 'codex 请求队列忙'),
            ('cx-too-large', 413, 'codex 请求参数超过长度限制'),
            ('cx-unavailable', 503, 'codex 未就绪'),
            ('cx-invalid', 400, 'codex 请求参数无效'),
        ):
            status, raw = request('/api/threads/' + thread + '/items', token=TOKEN)
            assert status == expected and json.loads(raw)['error'] == message, (thread, status, raw)
        print('PASS connector saturation, parameter overflow, unavailable and invalid requests have distinct HTTP errors', flush=True)

        for _ in range(8):
            status, payload = request("/api/events/ticket", "POST", token=TOKEN, extra={"X-GW-Setup": "1"})
            assert status == 200
            ticket = json.loads(payload)["ticket"]
            assert len(ticket) == 32
            assert request("/api/status?ticket=" + ticket)[0] == 401
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            conn.request("GET", "/api/events?ticket=" + ticket)
            response = conn.getresponse()
            assert response.status == 200 and response.getheader('Cache-Control') == 'no-store'
            assert request("/api/events?ticket=" + ticket)[0] == 401
            streams.append((conn, response))
            started = time.monotonic()
            while response.fp.readline().strip() != b"event: fixture_tick":
                assert time.monotonic() - started < 1, "SSE worker wakeup delayed"
        assert request("/api/events", token=TOKEN)[0] == 429
        conn, response = streams.pop()
        response.close(); conn.close()
        # Closing the client and reclaiming its server slot are asynchronous.
        # Wait for the observable outcome, retaining a bounded reclamation deadline.
        deadline = time.monotonic() + 2
        while True:
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            conn.request("GET", "/api/events", headers={"X-GW-Token": TOKEN})
            response = conn.getresponse()
            if response.status == 200:
                streams.append((conn, response))
                break
            status = response.status
            response.close(); conn.close()
            assert status == 429 and time.monotonic() < deadline, ("SSE slot not reclaimed", status)
            time.sleep(0.025)
        print("PASS 8 SSE clients, ninth rejected, slot reclaimed and prompt worker delivery", flush=True)
    finally:
        for conn, response in streams:
            response.close(); conn.close()
        proc.terminate()
        try:
            proc.wait(timeout=float(os.environ.get('GW_TEST_EXIT_TIMEOUT', '5')))
        except subprocess.TimeoutExpired:
            proc.kill(); proc.wait()
        assert proc.returncode == 0, proc.returncode


if __name__ == "__main__":
    run()
