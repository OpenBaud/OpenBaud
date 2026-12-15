#!/usr/bin/env python3
"""Prepare and verify the full OpenBaud installation on a new ARM64 gateway."""

import argparse
import base64
import fcntl
import hashlib
import hmac
import json
import os
import platform
import re
import shlex
import shutil
import subprocess
import tempfile
import time
from http.client import HTTPConnection
from pathlib import Path
from urllib.parse import urlsplit


GATEWAY = Path("/usr/local/gw-agent/gw-agent")
CODEX = Path("/usr/local/bin/codex")
ROOT_HOME = Path("/root")
BUILDER = "gateway-plugin-builder"
SERVICE = "gw-agent.service"


def run(*args, capture=False, cwd=None):
    return subprocess.run(
        args, check=True, cwd=cwd, text=True,
        stdout=subprocess.PIPE if capture else None,
    ).stdout


def api(token, path, payload=None):
    conn = HTTPConnection("127.0.0.1", 8080, timeout=25)
    headers = {"X-GW-Token": token, "X-GW-Setup": "1"}
    try:
        if payload is None:
            conn.request("GET", path, headers=headers)
        else:
            headers["Content-Type"] = "application/json"
            conn.request("POST", path, json.dumps(payload), headers)
        response = conn.getresponse()
        if response.status != 200:
            raise RuntimeError(f"{path} returned HTTP {response.status}")
        return json.load(response)
    finally:
        conn.close()


def save_json(path, content):
    if path.is_symlink():
        raise RuntimeError(f"Unexpected symbolic link: {path}")
    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, delete=False) as output:
        temporary = Path(output.name)
        try:
            json.dump(content, output, indent=2)
            output.write("\n")
            output.close()
            temporary.replace(path)
        finally:
            if temporary.exists():
                temporary.unlink()


def https_mirror(value):
    url = urlsplit(value)
    if (url.scheme != "https" or not url.hostname or url.username is not None
            or url.query or url.fragment or any(char.isspace() for char in value)):
        raise argparse.ArgumentTypeError("expected an HTTPS Ubuntu Ports mirror URL")
    return value.rstrip("/")


def ensure_toolchain(mirror):
    tools = [Path(os.environ.get("GW_PLUGIN_CC", "/usr/bin/clang")),
             Path(os.environ.get("GW_PLUGIN_LD", "/usr/bin/wasm-ld-10"))]
    if all(os.access(tool, os.X_OK) for tool in tools):
        return
    release = dict(line.split("=", 1) for line in Path("/etc/os-release").read_text().splitlines()
                   if line and not line.startswith("#") and "=" in line)
    if (release.get("ID", "").strip('"'), release.get("VERSION_ID", "").strip('"')) != ("ubuntu", "20.04"):
        raise RuntimeError("Install Clang and the WebAssembly linker for this system, then rerun.")
    if any(name in os.environ for name in ("GW_PLUGIN_CC", "GW_PLUGIN_LD")):
        raise RuntimeError("Check the configured compiler and linker paths, then rerun.")
    gcc = subprocess.run(["dpkg-query", "-W", "-f=${Version}", "gcc-9-base"],
                         text=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    with tempfile.TemporaryDirectory(prefix="openbaud-apt-") as directory:
        sources = Path(directory, "sources.list")
        apt = ["apt-get", "-o", f"Dir::Etc::sourcelist={sources}", "-o", "Dir::Etc::sourceparts=-",
               "-o", "Acquire::Languages=none", "-o", "Acquire::Retries=1",
               "-o", "DPkg::Lock::Timeout=60"]
        repositories = [("focal", "main universe"), ("focal-updates", "main universe"),
                        ("focal-security", "main universe")]
        packages = ["clang", "lld-10"]
        if gcc.returncode == 0 and gcc.stdout.strip() == "9.4.0-1ubuntu1~20.04.3":
            repositories.append(("focal-proposed", "universe"))
            packages.append("libobjc-9-dev=9.4.0-1ubuntu1~20.04.3")
            preferences = Path(directory, "preferences")
            preferences.write_text(
                "Package: libobjc-9-dev\nPin: release a=focal-proposed\nPin-Priority: 100\n\n"
                "Package: *\nPin: release a=focal-proposed\nPin-Priority: -1\n"
            )
            apt.extend(["-o", f"Dir::Etc::preferences={preferences}", "-o", "Dir::Etc::preferencesparts=-"])
        sources.write_text("".join(
            f"deb [arch=arm64 signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg] {mirror} {suite} {components}\n"
            for suite, components in repositories
        ))
        run(*apt, "update")
        install = [*apt, "--no-install-recommends", "--no-remove", "--no-upgrade", "install", *packages]
        plan = run(*install, "-s", capture=True)
        if re.search(r"^Remv |^Inst \S+ \[", plan, re.M):
            raise RuntimeError("APT would change existing packages. Review the compiler dependencies.")
        run(*install, "-y")
    if not all(os.access(tool, os.X_OK) for tool in tools):
        raise RuntimeError("Clang or the WebAssembly linker is still missing.")


def ensure_codex(binary, digest):
    if CODEX.is_file() and os.access(CODEX, os.X_OK):
        return False
    if CODEX.exists() or CODEX.is_symlink():
        raise RuntimeError(f"Existing Codex path requires attention: {CODEX}")
    if binary is None:
        raise RuntimeError("Install Codex in Settings or supply a verified ARM64 Codex binary.")
    with tempfile.NamedTemporaryFile(dir=CODEX.parent, delete=False) as output:
        temporary = Path(output.name)
        try:
            with binary.open("rb") as source:
                shutil.copyfileobj(source, output)
            output.close()
            checksum = hashlib.sha256()
            with temporary.open("rb") as candidate:
                for block in iter(lambda: candidate.read(1024 * 1024), b""):
                    checksum.update(block)
            if not hmac.compare_digest(checksum.hexdigest(), digest.lower()):
                raise RuntimeError("Codex SHA-256 mismatch.")
            temporary.chmod(0o755)
            version = run(temporary, "--version", capture=True).strip()
            if not version.startswith("codex-cli "):
                raise RuntimeError("The supplied file did not report a Codex CLI version.")
            temporary.replace(CODEX)
        finally:
            if temporary.exists():
                temporary.unlink()
    return True


def enable_builder():
    def installed():
        response = json.loads(run(CODEX, "plugin", "list", "--json", cwd=ROOT_HOME, capture=True))
        return any(plugin.get("name") == BUILDER and plugin.get("enabled", True)
                   for plugin in response["installed"])

    if installed():
        return
    marketplace = ROOT_HOME / ".agents/plugins/marketplace.json"
    marketplace.parent.mkdir(parents=True, exist_ok=True)
    catalog = (json.loads(marketplace.read_text()) if marketplace.exists()
               else {"name": "personal", "interface": {"displayName": "Personal plugins"}, "plugins": []})
    entries = catalog["plugins"]
    if not any(entry.get("name") == BUILDER for entry in entries):
        entries.append({"name": BUILDER, "source": {"source": "local", "path": f"./plugins/{BUILDER}"},
                        "policy": {"installation": "AVAILABLE", "authentication": "ON_INSTALL"},
                        "category": "Productivity"})
        save_json(marketplace, catalog)
    run(CODEX, "plugin", "add", f"{BUILDER}@{catalog['name']}", cwd=ROOT_HOME)
    if not installed():
        raise RuntimeError("Gateway Plugin Builder is not enabled.")


def prepare_field_interconnect():
    model = Path("/proc/device-tree/model").read_bytes().rstrip(b"\0").strip()
    if model != b"M150UB":
        raise RuntimeError("The factory field interconnection procedure is for M150UB.")
    root = Path("/etc/lanbridge")
    trust, native = root / "trust.json", root / "gw-native.json"
    if trust.is_symlink() or native.is_symlink():
        raise RuntimeError("Unexpected symbolic link in the field interconnection settings.")
    if trust.is_file() and native.is_file():
        return False
    interfaces = run("/usr/local/bin/wg", "show", "interfaces", capture=True).strip()
    legacy = subprocess.run(["systemctl", "is-enabled", "lanbridge-gateway.service"],
                            check=False, text=True, stdout=subprocess.PIPE).stdout.strip()
    if interfaces or Path("/sys/class/net/br0").exists() or legacy != "disabled":
        raise RuntimeError("An existing field interconnection needs the migration procedure.")

    def setting(text, name):
        matches = re.findall(r'^' + name + r'=(?:"([^"\r\n]+)"|([^\s#]+))[ \t]*$', text, re.M)
        if len(matches) != 1:
            raise RuntimeError(f"Missing or ambiguous factory setting: {name}")
        return "".join(matches[0])

    factory = Path("/usr/local/bin/lanbridge-setup").read_text()
    gateway = (root / "gateway.conf").read_text()
    hub = setting(factory, "HUB_PUBKEY_PIN")
    signing = setting(factory, "SIGN_PUBKEY")
    url = setting(factory, "PROVISION_URL")
    endpoint = urlsplit(url)
    if (hub != setting(gateway, "HUB_PUBKEY")
            or any(len(base64.b64decode(key, validate=True)) != 32 for key in (hub, signing))
            or endpoint.scheme not in ("http", "https") or not endpoint.hostname
            or endpoint.path != "/provision" or endpoint.username is not None
            or endpoint.query or endpoint.fragment):
        raise RuntimeError("Factory field interconnection trust did not validate.")
    with (root / "wg.key").open("rb") as key:
        public_key = subprocess.check_output(["/usr/local/bin/wg", "pubkey"], stdin=key, text=True)
    if public_key.strip() != (root / "wg.pub").read_text().strip():
        raise RuntimeError("Factory WireGuard identity did not validate.")
    if not trust.exists():
        save_json(trust, {"schema": 1, "hubPublicKey": hub, "signingPublicKey": signing, "provisionUrl": url})
    if not native.exists():
        boot_id = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        save_json(native, {"schema": 1, "enabled": False, "autostart": False, "bootId": boot_id, "adopt": {}})
    return True


def check_online_update(token):
    endpoint = "/api/settings/gateway-update"
    state = api(token, endpoint + "/check", {})
    job = state["job"]
    deadline = time.monotonic() + 60
    while state["phase"] == "checking":
        if time.monotonic() >= deadline:
            raise RuntimeError("Online update check timed out.")
        time.sleep(1)
        state = api(token, endpoint)
        if state.get("job") != job:
            raise RuntimeError("Another update operation replaced the installation check.")
    if state["phase"] not in ("current", "available"):
        raise RuntimeError("Online update check failed. Review Device maintenance for details.")


def finalize(args):
    if os.geteuid() != 0 or platform.machine() != "aarch64":
        raise RuntimeError("Run as root on the new ARM64 gateway.")
    marker = Path("/var/lib/openbaud-install/complete")
    if not marker.is_file():
        raise RuntimeError("Complete the release install.sh first.")
    version = marker.read_text().strip()
    auth = Path("/etc/gw-agent/auth.env").read_text().splitlines()
    token = next((line.split("=", 1)[1] for line in auth if line.startswith("GW_TOKEN=")), "")
    if token.startswith('"'):
        token = shlex.split(token)[0]
    if not token:
        raise RuntimeError("The console token is missing.")
    status = api(token, "/api/status")
    if status["version"] != version:
        raise RuntimeError("The running gateway does not match the first installation.")
    ensure_toolchain(args.apt_mirror)
    changed = ensure_codex(args.codex_binary, args.codex_sha256)
    enable_builder()
    if args.m150ub:
        changed |= prepare_field_interconnect()
        changed |= not api(token, "/api/settings/lanbridge")["available"]
    if changed or status["conn"]["state"] != "ready":
        run("systemctl", "restart", SERVICE)
    for attempt in range(30):
        try:
            if api(token, "/api/status")["conn"]["state"] == "ready":
                break
        except (OSError, RuntimeError):
            if attempt == 29:
                raise
        time.sleep(1)
    else:
        raise RuntimeError("The local Codex connection did not become ready.")
    if args.m150ub:
        field = api(token, "/api/settings/lanbridge")
        if not field["available"] or not field["serviceKnown"]:
            raise RuntimeError("Field interconnection settings are unavailable.")
        print("Field interconnection settings are available.")
    with tempfile.TemporaryDirectory(prefix="openbaud-sdk-") as directory:
        example = Path(directory, "example")
        shutil.copytree(GATEWAY.parent / "plugin-sdk/example", example)
        run(GATEWAY, "--plugin", "build", example)
        run(GATEWAY, "--plugin", "test", example)
    check_online_update(token)
    print("Online update check passed.")
    model = api(token, "/api/settings")["model"]
    print("Model configured." if model["configured"] else "AI chat requires model settings and an API key.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--m150ub", action="store_true", help="initialize and verify factory field interconnection")
    parser.add_argument("--apt-mirror", type=https_mirror, default="https://ports.ubuntu.com/ubuntu-ports")
    parser.add_argument("--codex-binary", type=Path, help="verified Linux ARM64 Codex executable")
    parser.add_argument("--codex-sha256", help="SHA-256 from the trusted Codex artifact")
    args = parser.parse_args()
    if ((args.codex_binary is None) != (args.codex_sha256 is None)
            or (args.codex_sha256 and not re.fullmatch(r"[0-9a-fA-F]{64}", args.codex_sha256))):
        parser.error("--codex-binary and a 64-digit --codex-sha256 must be provided together")
    try:
        with open("/run/openbaud-install.lock", "a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            finalize(args)
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"OpenBaud: {error}\n")


if __name__ == "__main__":
    main()
