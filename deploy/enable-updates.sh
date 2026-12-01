#!/bin/sh
# Bootstrap the updater for an existing systemd-managed OpenBaud gateway.
set -eu
cd "$(dirname "$0")"
test "$(id -u)" = 0 || { echo 'Run this script as root.' >&2; exit 1; }
test "$(uname -m)" = aarch64 || { echo 'An AArch64 Linux gateway is required.' >&2; exit 1; }
test -r /etc/gw-agent/auth.env || { echo 'Missing /etc/gw-agent/auth.env.' >&2; exit 1; }
systemctl is-active --quiet gw-agent.service || { echo 'Start gw-agent.service before enabling updates.' >&2; exit 1; }
port=${1:-8080}
version=$(./gw-agent --version)
test -n "$version"
/usr/bin/python3 -c 'import fcntl, hashlib, ssl, tarfile'
install -d -m 0755 /usr/local/libexec /etc/systemd/system/gw-agent.service.d
install -m 0755 openbaud-update /usr/local/libexec/.openbaud-update.new
mv -f /usr/local/libexec/.openbaud-update.new /usr/local/libexec/openbaud-update
install -m 0644 openbaud-update.conf /etc/systemd/system/gw-agent.service.d/.openbaud-update.new
mv -f /etc/systemd/system/gw-agent.service.d/.openbaud-update.new /etc/systemd/system/gw-agent.service.d/openbaud-update.conf
systemctl daemon-reload
exec systemd-run --quiet --wait --pipe --collect --property=EnvironmentFile=/etc/gw-agent/auth.env /usr/local/libexec/openbaud-update bootstrap "v$version" "$port"
