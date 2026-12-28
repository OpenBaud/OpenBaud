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
install -m 0644 deploy/finalize-install.py "$pkg/"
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
Read the randomly generated console token with sudo cat /etc/gw-agent/auth.env.
To choose the initial token, run sudo ./install.sh --token-stdin and enter it when prompted.
Open port 8080 on your trusted LAN, install Codex from Settings and configure your model provider.
Run sudo python3 ./finalize-install.py to set up the Builder and verify C/WASM and updates.
On a clean M150UB, add --m150ub to prepare and verify field interconnection.
The service starts at boot. Existing gateways from v0.3.1 through v0.3.10 with updates enabled
can install this release from Device maintenance. Existing v0.3.0 systemd services
can bootstrap with sudo ./enable-updates.sh. See the guides for dependencies.

新网关：校验 SHA256SUMS，解压后执行 sudo ./install.sh，用 sudo cat /etc/gw-agent/auth.env 查看随机生成的初始口令。
自选初始口令时，运行 sudo ./install.sh --token-stdin 并按提示输入。
在局域网访问网关的 8080 端口，在设置内安装 Codex 并配置模型服务。
执行 sudo python3 ./finalize-install.py 启用 Builder 并验收 C/WASM 和在线升级。
新装 M150UB 加 --m150ub 参数，初始化并验收现场互联。
已启用在线升级的网关请使用「设备维护」，已有 v0.3.0 服务请使用 enable-updates.sh。
https://github.com/OpenBaud/OpenBaud/blob/v$version/README.md
https://github.com/OpenBaud/OpenBaud/blob/v$version/README.en.md
SDK: /usr/local/gw-agent/plugin-sdk. Builder: /root/plugins/gateway-plugin-builder.
EOF
tar -czf "$out/$name.tar.gz" -C "$dest" "$name"
(cd "$out" && sha256sum "$name.tar.gz" > SHA256SUMS && sha256sum -c SHA256SUMS)
