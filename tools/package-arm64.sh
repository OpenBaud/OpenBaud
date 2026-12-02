#!/bin/sh
# Run on an ARM64 Linux build host after compiling gw-agent.
set -eu
test "$(uname -m)" = aarch64
version=$(./gw-agent --version)
name="openbaud-$version-linux-arm64"
out=${1:?output directory required}
mkdir -p "$out"
dest=$(mktemp -d)
trap 'rm -rf -- "$dest"' EXIT
pkg="$dest/$name"
mkdir "$pkg"
install -m 0755 gw-agent tools/openbaud-update deploy/enable-updates.sh deploy/install.sh "$pkg/"
install -m 0644 deploy/openbaud-update.conf deploy/codex-requirements.toml LICENSE "$pkg/"
install -m 0644 deploy/gw-agent-generic.service "$pkg/gw-agent.service"
cp -R sdk "$pkg/plugin-sdk"
cp -R plugins/gateway-plugin-builder "$pkg/"
mkdir -p "$pkg/licenses"
(cd vendor && find . -type f \( -iname '*license*' -o -iname 'notice*' -o -iname 'copying*' \) -exec cp --parents '{}' "$pkg/licenses/" \;)
cat > "$pkg/RUNNING.txt" <<EOF
OpenBaud $version for AArch64 Linux
Embedded Web console, local gateway, plugin SDK and Gateway Plugin Builder.

New systemd gateway: verify SHA256SUMS, extract the package and run sudo ./install.sh.
Read the generated console token with sudo cat /etc/gw-agent/auth.env. Open port 8080
on your trusted LAN, install Codex from Settings and configure your model provider.
The service starts at boot. Existing v0.3.1/v0.3.2 gateways with updates enabled
can install this release from Device maintenance. Existing v0.3.0 systemd services
can bootstrap with sudo ./enable-updates.sh. See the guides for dependencies.

新网关：校验 SHA256SUMS，解压后执行 sudo ./install.sh，再查看 /etc/gw-agent/auth.env
中的控制台口令。在局域网访问网关的 8080 端口，在设置内安装 Codex 并配置模型服务。
已启用在线升级的网关请使用「设备维护」，已有 v0.3.0 服务请使用 enable-updates.sh。
https://github.com/OpenBaud/OpenBaud/blob/v$version/README.md
https://github.com/OpenBaud/OpenBaud/blob/v$version/README.en.md
SDK: /usr/local/gw-agent/plugin-sdk. Builder: /root/plugins/gateway-plugin-builder.
EOF
tar -czf "$out/$name.tar.gz" -C "$dest" "$name"
(cd "$out" && sha256sum "$name.tar.gz" > SHA256SUMS && sha256sum -c SHA256SUMS)
