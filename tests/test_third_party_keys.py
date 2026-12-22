"""HTTP contract of independent, persistent, read-only integration credentials."""
import concurrent.futures
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time

FIXTURE = Path(__file__).resolve().with_name("httpd_fixture")
ADMIN = "test-admin-access"
ROUTE = "/api/settings/api-keys"


def run():
    with tempfile.TemporaryDirectory() as scratch:
        home = Path(scratch)
        keyfile = home / "third-party-keys.json"
        env = dict(os.environ, GW_TOKEN=ADMIN, GW_AUTH_FILE=str(home / "auth.env"))
        with socket.socket() as bound:
            bound.bind(("127.0.0.1", 0))
            port = bound.getsockname()[1]

        def request(path, token=ADMIN, body=None, setup=True):
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            headers = {"X-GW-Token": token}
            if body is not None:
                headers["Content-Type"] = "application/json"
                if setup:
                    headers["X-GW-Setup"] = "1"
            try:
                connection.request("POST" if body is not None else "GET", path,
                                   json.dumps(body) if body is not None else None, headers)
                response = connection.getresponse()
                return response.status, json.loads(response.read())
            finally:
                connection.close()

        def start():
            child = subprocess.Popen([str(FIXTURE), str(port)], env=env)
            for _ in range(100):
                try:
                    request(ROUTE)
                    return child
                except OSError:
                    time.sleep(.03)
            child.terminate()
            child.wait(timeout=5)
            raise AssertionError("HTTP fixture did not become ready")

        def create(name):
            return request(ROUTE+"/create", body={"name":name})

        service = start()
        try:
            assert request(ROUTE) == (200, {"items":[]})
            assert request(ROUTE+"/create",body={"name":"unauthorized"},setup=False)[0] == 403
            assert create(" ")[0] == 400
            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                attempts = list(pool.map(create, ["报表系统"]*2))
            assert sorted(status for status, _ in attempts) == [200,409]
            first = next(reply for status,reply in attempts if status==200)
            status, second = create("第二个系统")
            assert status==200 and first["id"] != second["id"] and first["token"] != second["token"]
            keys = request(ROUTE)[1]["items"]
            assert len(keys)==2 and all(set(key)=={"id","name","createdAt"} for key in keys)
            assert first["token"] not in keyfile.read_text() and keyfile.stat().st_mode & 0o777 == 0o600
            key = first["token"]
            assert request("/api/history/status",key)[0] == 200
            assert request("/api/status",key)[0] == 403
            assert request("/api/settings/hardware",key)[0] == 403
            assert request("/api/settings/hardware/serial",key,{"port":"COM1"})[0] == 403
            assert request("/api/settings/hardware/do",key,{"port":"DO1","expected":False})[0] == 403
            assert request(ROUTE,key)[0] == 403
            assert request(ROUTE+"/create",key,{"name":"nested"})[0] == 403
            assert request(ROUTE+"/revoke",key,{"id":second["id"]})[0] == 403
            assert request("/api/plugins",key,{"action":"list"})[0] == 403
            service.terminate(); service.wait(timeout=8)
            service = start()
            assert request("/api/history/status",key)[0] == 200
            assert request(ROUTE+"/revoke",body={"id":first["id"]})[0] == 200
            assert request("/api/history/status",key)[0] == 401
            assert request("/api/history/status",second["token"])[0] == 200
            service.terminate(); service.wait(timeout=8)
            service = start()
            assert request("/api/history/status",key)[0] == 401
            assert [k["id"] for k in request(ROUTE)[1]["items"]] == [second["id"]]
            service.terminate(); service.wait(timeout=8)
            keyfile.write_text("{incomplete")
            service = start()
            assert request("/api/history/status",second["token"])[0] == 401
            assert create("example")[0] == 503 and keyfile.read_text()=="{incomplete"
        finally:
            if service.poll() is None:
                service.terminate(); service.wait(timeout=8)
    print("PASS third-party keys: concurrent creation, scope, redaction, durable revocation and fail-closed reload")


if __name__ == "__main__":
    run()
