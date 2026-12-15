#!/bin/bash
# Install a verified release on a new systemd gateway. Existing field services use the updater.
set -euo pipefail
cd -- "$(dirname -- "$0")"
die() { echo "$*" >&2; exit 1; }
[[ $# == 0 || ( $# == 1 && $1 == --token-stdin ) ]] || die "Usage: sudo ./install.sh [--token-stdin]"
[[ $EUID == 0 ]] || die "Run sudo ./install.sh"
[[ $(uname -m) == aarch64 && -d /run/systemd/system ]] || die "AArch64 Linux with systemd is required."
for item in gw-agent openbaud-update openbaud-update.conf gw-agent.service codex-requirements.toml plugin-sdk/gw_plugin.h gateway-plugin-builder/.mcp.json; do
    [[ -f $item ]] || die "Missing package member: $item"
done
/usr/bin/python3 -c 'import fcntl, hashlib, ssl, tarfile, secrets'
version=$(./gw-agent --version)
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "The gateway executable could not report its version."
home=/usr/local/gw-agent
auth=/etc/gw-agent/auth.env
unit=/etc/systemd/system/gw-agent.service
helper=/usr/local/libexec/openbaud-update
builder=/root/plugins/gateway-plugin-builder
marker=/var/lib/openbaud-install
exec 9>/run/openbaud-install.lock
flock -n 9 || die "Another installation is running."

health() {
    /usr/bin/python3 - "$auth" "$version" <<'PY'
import json, pathlib, shlex, subprocess, sys, time
from http.client import HTTPConnection
value = next(line.split("=", 1)[1] for line in pathlib.Path(sys.argv[1]).read_text().splitlines() if line.startswith("GW_TOKEN="))
token = shlex.split(value)[0] if value.startswith('"') else value
for _ in range(25):
    conn = HTTPConnection("127.0.0.1", 8080, timeout=2)
    try:
        pid = int(subprocess.check_output(["systemctl", "show", "-p", "MainPID", "--value", "gw-agent.service"]))
        if pid and pathlib.Path("/proc/%d/exe" % pid).samefile("/usr/local/gw-agent/gw-agent"):
            conn.request("GET", "/api/status", headers={"X-GW-Token": token})
            response = conn.getresponse()
            if response.status == 200:
                status = json.load(response)
                if status.get("app") == "gw-agent" and status.get("version") == sys.argv[2]:
                    break
    except (OSError, ValueError, subprocess.CalledProcessError):
        pass
    finally:
        conn.close()
    time.sleep(1)
else:
    sys.exit("Service health check failed. Inspect journalctl -u gw-agent.service, then retry.")
PY
}
if [[ -f $marker/complete ]]; then
    [[ $(cat "$marker/complete") == "$version" ]] || die "Existing installation: use the gateway update panel."
    health
    echo "OpenBaud $version is already installed."
    exit 0
fi
if [[ ! -f $marker/pending ]]; then
    for target in "$home" "$auth" "$helper" "$unit" "$unit.d" "$builder" /var/lib/openbaud-update; do
        [[ ! -e $target && ! -L $target ]] || die "Existing installation at $target. Use the existing-service instructions."
    done
    [[ $(systemctl show -p LoadState --value gw-agent.service) == not-found ]] || die "An existing gw-agent.service was found."
    /usr/bin/python3 -c 'import socket; s=socket.socket(); s.bind(("",8080)); s.close()'
else
    [[ $(cat "$marker/pending") == "$version" ]] || die "Complete the interrupted installation with its original package."
fi
initial_token=
if [[ $# == 1 && ! -f $auth ]]; then
    IFS= read -r -s -p 'Initial console token: ' initial_token || [[ -n $initial_token ]] || die "Expected a console token on stdin."
    if [[ -t 0 ]]; then printf '\n' >&2; fi
    (LC_ALL=C; [[ $initial_token =~ ^[!-~]{8,95}$ ]]) || die "The console token must be 8–95 printable ASCII characters without spaces."
    initial_token=${initial_token//\\/\\\\}
    initial_token=${initial_token//\"/\\\"}
    initial_token="\"$initial_token\""
fi
if [[ ! -f $marker/pending ]]; then
    install -d -m 0700 "$marker"
    printf '%s\n' "$version" > "$marker/pending.new"
    mv "$marker/pending.new" "$marker/pending"
fi
install -d -m 0755 "$home" /usr/local/libexec "$unit.d" /root/plugins
install -d -m 0700 /etc/gw-agent
# Codex app-server requires an existing CODEX_HOME on a fresh gateway.
if [[ ! -d /root/.codex ]]; then
    mkdir -m 0700 /root/.codex
fi
if [[ ! -f $auth ]]; then
    if [[ -n $initial_token ]]; then
        (umask 077; printf 'GW_TOKEN=%s\n' "$initial_token" > "$auth.new")
    else
        (umask 077; /usr/bin/python3 -c 'import secrets; print("GW_TOKEN="+secrets.token_hex(32))' > "$auth.new")
    fi
    mv "$auth.new" "$auth"
fi
unset initial_token
# All destinations above were checked on the first attempt. Atomic binary replacements
# also allow a retry after systemd has already started the service.
for pair in "gw-agent:$home/gw-agent" "openbaud-update:$helper"; do
    dest=${pair#*:}
    if ! cmp -s "${pair%%:*}" "$dest"; then
        install -m 0755 "${pair%%:*}" "$dest.new"
        mv "$dest.new" "$dest"
    fi
done
cp -RT --no-preserve=ownership plugin-sdk "$home/plugin-sdk"
cp -RT --no-preserve=ownership gateway-plugin-builder "$builder"
if [[ ! -e /etc/codex/requirements.toml ]]; then
    install -d -m 0755 /etc/codex
    install -m 0644 codex-requirements.toml /etc/codex/requirements.toml
fi
install -m 0644 gw-agent.service "$unit"
install -m 0644 openbaud-update.conf "$unit.d/openbaud-update.conf"
systemctl daemon-reload
systemctl enable --now gw-agent.service
health
mv "$marker/pending" "$marker/complete"
echo "OpenBaud $version is running on port 8080. Read the console token with: sudo cat /etc/gw-agent/auth.env"
