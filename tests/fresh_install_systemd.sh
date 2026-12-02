#!/bin/bash
# Exercise the shipped archive in an empty systemd root filesystem on native ARM64 CI.
set -euo pipefail
image=openbaud-install-ci
name=openbaud-install-guest
docker build -t "$image" -f - . <<'DOCKER'
FROM ubuntu:24.04
ENV container=docker
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends systemd-sysv dbus python3 libcurl4t64 ca-certificates util-linux && rm -rf /var/lib/apt/lists/*
COPY .build/libcrypto.so.1.1 /usr/local/lib/
RUN ldconfig && systemctl set-default multi-user.target && truncate -s 0 /etc/machine-id
STOPSIGNAL SIGRTMIN+3
CMD ["/sbin/init"]
DOCKER
docker run -d --privileged --cgroupns=private --tmpfs /run --tmpfs /tmp \
    --name "$name" -v "$PWD/.build/release:/release:ro" "$image"
cleanup() {
    if [[ $1 != 0 ]]; then
        docker logs "$name" || true
        docker exec "$name" journalctl -u gw-agent.service --no-pager -n 30 || true
    fi
    docker rm -f "$name" >/dev/null
}
trap 'cleanup $?' EXIT
guest() { docker exec "$name" "$@"; }
ready() {
    for i in {1..45}; do
        if guest systemctl show-environment >/dev/null 2>&1; then return 0; fi
        sleep 1
    done
    return 1
}
ready
guest bash -euc 'cd /release; sha256sum -c SHA256SUMS; tar -C /opt -xzf openbaud-*-linux-arm64.tar.gz
    cd /opt/openbaud-*-linux-arm64; ./install.sh; ./install.sh
    test "$(stat -c %a /etc/gw-agent/auth.env)" = 600
    test -f /root/plugins/gateway-plugin-builder/.mcp.json
    test -f /usr/local/gw-agent/plugin-sdk/gw_plugin.h
    test -f /etc/codex/requirements.toml
    test ! -e /usr/local/bin/codex
    systemctl is-enabled --quiet gw-agent.service
    ! systemctl show -p ExecStart gw-agent.service | grep -q -- --manage-hardware'
probe() {
    docker exec -i "$name" python3 - "$1" <<'PY'
import json, os, sys
from http.client import HTTPConnection
from pathlib import Path

os.umask(0o077)
admin = Path("/etc/gw-agent/auth.env").read_text().strip().split("=", 1)[1]
record = Path("/root/ci-readonly-key.json")
keys = "/api/settings/api-keys"

def api(path, credential, body=None, expected=200):
    client = HTTPConnection("127.0.0.1", 8080, timeout=4)
    try:
        headers = {"X-GW-Token": credential, "Content-Type": "application/json", "X-GW-Setup": "1"}
        client.request("POST" if body is not None else "GET", path, json.dumps(body) if body is not None else None, headers)
        response = client.getresponse()
        assert response.status == expected, (path, response.status, expected)
        return response.read()
    finally:
        client.close()

assert json.loads(api("/api/settings/gateway-update", admin))["configured"]
assert b"OpenBaud" in api("/api-docs.html", admin)
if sys.argv[1] == "before":
    result = json.loads(api(keys + "/create", admin, {"name": "CI integration"}))
    record.write_text(json.dumps(result))
created = json.loads(record.read_text())
api("/api/history/status", created["token"])
if sys.argv[1] == "after":
    api(keys + "/revoke", admin, {"id": created["id"]})
    api("/api/history/status", created["token"], expected=401)
    record.unlink()
    print("PASS fresh installation, login after a second boot, update helper and persistent read-only key with revocation")
PY
}
probe before
previous=$(guest sha256sum /etc/gw-agent/auth.env)
docker stop -t 30 "$name" >/dev/null
docker start "$name" >/dev/null
ready
# install.sh on a completed installation only verifies the existing process and HTTP login.
guest bash -euc 'cd /opt/openbaud-*-linux-arm64; ./install.sh'
test "$previous" = "$(guest sha256sum /etc/gw-agent/auth.env)"
probe after
