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
install -m 0755 gw-agent tools/openbaud-update deploy/enable-updates.sh "$pkg/"
install -m 0644 deploy/openbaud-update.conf LICENSE "$pkg/"
cp -R sdk "$pkg/plugin-sdk"
cp -R plugins/gateway-plugin-builder "$pkg/"
mkdir -p "$pkg/licenses"
(cd vendor && find . -type f \( -iname '*license*' -o -iname 'notice*' -o -iname 'copying*' \) -exec cp --parents '{}' "$pkg/licenses/" \;)
cat > "$pkg/RUNNING.txt" <<EOF
OpenBaud $version for AArch64 Linux
Embedded Web console, local gateway, plugin SDK and Gateway Plugin Builder.

Previously installed v0.3.0 as gw-agent.service? Verify SHA256SUMS, unpack on
the gateway, and run sudo ./enable-updates.sh (optionally append the HTTP port).
The bootstrap installs the update supervisor, fetches this release from GitHub
and waits for the live gateway and its previously running collection instances.
Requires Python 3, systemd, /etc/gw-agent/auth.env and the service executable
/usr/local/gw-agent/gw-agent. It preserves the service configuration.
Then use Settings > Device maintenance > OpenBaud updates.

已有 v0.3.0 系统服务：核对 SHA256SUMS，解压，在网关上运行 sudo ./enable-updates.sh。
端口默认为 8080；其他端口可作为参数传入。以后进入「设备维护 → OpenBaud 在线升级」。
手动启动、依赖、源码构建及首次部署说明：
https://github.com/OpenBaud/OpenBaud/blob/v$version/README.md
https://github.com/OpenBaud/OpenBaud/blob/v$version/README.en.md
SDK: /usr/local/gw-agent/plugin-sdk. Builder: /root/plugins/gateway-plugin-builder.
EOF
tar -czf "$out/$name.tar.gz" -C "$dest" "$name"
(cd "$out" && sha256sum "$name.tar.gz" > SHA256SUMS && sha256sum -c SHA256SUMS)
