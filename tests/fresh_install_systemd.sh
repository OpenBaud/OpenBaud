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
previous=$(guest sha256sum /etc/gw-agent/auth.env)
docker stop -t 30 "$name" >/dev/null
docker start "$name" >/dev/null
ready
# install.sh on a completed installation only verifies the existing process and HTTP login.
guest bash -euc 'cd /opt/openbaud-*-linux-arm64; ./install.sh'
test "$previous" = "$(guest sha256sum /etc/gw-agent/auth.env)"
docker exec -i "$name" python3 - <<'PY'
import json
from pathlib import Path
from urllib.request import Request, urlopen
token = Path("/etc/gw-agent/auth.env").read_text().strip().split("=",1)[1]
def get(path):
    with urlopen(Request("http://127.0.0.1:8080"+path, headers={"X-GW-Token":token}),timeout=5) as response:
        return response.read()
assert json.loads(get("/api/settings/gateway-update"))["configured"]
assert b"OpenBaud" in get("/api-docs.html")
print("PASS clean ARM64 install, authenticated console after a second boot, persistent credentials and active update helper")
PY
