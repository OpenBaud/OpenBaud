"""Run only on a fresh, disposable, native ARM64 CI VM with systemd as PID 1."""
import hashlib
import io
import json
import os
import platform
import shutil
import subprocess
import tarfile
import tempfile
import time
from pathlib import Path
from urllib.request import Request, urlopen
from urllib.error import HTTPError

ROOT = Path(__file__).resolve().parents[1]
GW = Path("/usr/local/gw-agent/gw-agent")
DIR = Path("/var/lib/openbaud-ci")
UNIT = Path("/etc/systemd/system/gw-agent.service")
STATE = Path("/var/lib/openbaud-update/state.json")
PORT = 18436
TOKEN = "isolated-ci-gateway-test"
OLD = "v0.3.0"
OLD_HASH = "a29bef4b6b2567f03b64a9046b1a0ca871f85a8f0bfd1377d0ea62b3c3a9bc5b"
HELPER = Path("/usr/local/libexec/openbaud-update")
AUTH = Path("/etc/gw-agent/auth.env")


def run(*args, **kwargs):
    return subprocess.run(args, check=True, timeout=240, **kwargs)


def api(path, body=None, key=TOKEN):
    req = Request("http://127.0.0.1:%d/api/%s" % (PORT,path),
                  headers={"X-GW-Token":key,"Content-Type":"application/json","X-GW-Setup":"1"},
                  data=json.dumps(body).encode() if body is not None else None)
    with urlopen(req, timeout=5) as r:
        return json.load(r)


def wait_for(fn, timeout):
    deadline = time.monotonic()+timeout
    while time.monotonic()<deadline:
        try:
            if fn(): return
        except (OSError,ValueError):pass
        time.sleep(1)
    raise RuntimeError("Timed out waiting for service state")


def executable(path, data):
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(data)
    path.chmod(0o755)


def main():
    if not (os.geteuid()==0 and os.getenv("OPENBAUD_EPHEMERAL_CI")=="yes" and
            platform.machine()=="aarch64" and Path("/proc/1/comm").read_text().strip()=="systemd"):
        raise RuntimeError("Requires the disposable ARM64 CI runner")
    for p in (GW.parent, UNIT, DIR, STATE.parent, HELPER, AUTH):
        if p.exists():raise RuntimeError("Fixture would overwrite "+str(p))
    DIR.mkdir(mode=0o700)
    AUTH.parent.mkdir(parents=True,exist_ok=True)
    AUTH.write_text("GW_TOKEN="+TOKEN+"\n")
    AUTH.chmod(0o600)
    # Supply the focal ABI on this newer runner, just as on a target gateway.
    abi=Path("/usr/local/lib/openbaud-ci")
    abi.mkdir()
    shutil.copy(ROOT/".build/libcrypto.so.1.1",abi)
    Path("/etc/ld.so.conf.d/openbaud-ci.conf").write_text(str(abi)+"\n")
    run("ldconfig")
    asset="openbaud-0.3.0-linux-arm64"
    with urlopen("https://github.com/OpenBaud/OpenBaud/releases/download/"+OLD+"/"+asset+".tar.gz",timeout=30) as r:
        old=r.read(4*1024*1024)
    assert hashlib.sha256(old).hexdigest()==OLD_HASH
    with tarfile.open(fileobj=io.BytesIO(old)) as t:
        executable(GW,t.extractfile(asset+"/gw-agent").read())
    pkg=next((ROOT/".build/release").glob("*.tar.gz"))
    shutil.copy(pkg,DIR/"candidate.tgz")
    version = pkg.name[len("openbaud-"):-len("-linux-arm64.tar.gz")]
    major, minor, patch = map(int, version.split("."))
    next_version = "%d.%d.%d" % (major, minor, patch + 1)
    (DIR/"candidate-version").write_text(version)
    name=pkg.name[:-7]
    with tarfile.open(pkg) as t:
        for n in ("gw-agent","openbaud-update","openbaud-update.conf","enable-updates.sh"):
            executable(DIR/n,t.extractfile(name+"/"+n).read())
    (DIR/"openbaud-update").rename(DIR/"shipped-helper")
    # Only GitHub delivery is simulated for the as-yet unpublished candidate.
    # Queueing, download digest, extraction, task locking and service restarts use production code.
    (DIR/"openbaud-update").write_text("""#!/usr/bin/python3
import io,json,hashlib,runpy,sys
from pathlib import Path
root=Path('/var/lib/openbaud-ci')
u=runpy.run_path(str(root/'shipped-helper'))
g=u['main'].__globals__
def fixture(url):
    newer=(root/'next.tgz').exists()
    pkg=root/('next.tgz' if newer else 'candidate.tgz')
    if url.startswith(g['API']+'/'):
        v=(root/'candidate-version').read_text()
        if newer:
            a,b,c=map(int,v.split('.'));v='%d.%d.%d' % (a,b,c+1)
        tag='v'+v;name='openbaud-'+v+'-linux-arm64.tar.gz'
        meta={'tag_name':tag,'draft':False,'prerelease':False,'assets':[{'name':name,'state':'uploaded','size':pkg.stat().st_size,'digest':'sha256:'+hashlib.sha256(pkg.read_bytes()).hexdigest(),'browser_download_url':g['RELEASES']+'/download/'+tag+'/'+name}]}
        return io.BytesIO(json.dumps(meta).encode())
    return pkg.open('rb')
g['open_release']=fixture
sys.exit(u['cli'](sys.argv[1:]))
""")
    (DIR/"openbaud-update").chmod(0o755)
    # The first trial prevents just the new executable from starting. The same binary
    # runs normally for the second trial. The old executable is always able to start.
    launcher=DIR/"start"
    executable(launcher,('''#!/bin/sh
if test -f /var/lib/openbaud-ci/fail-new && test "$(/usr/local/gw-agent/gw-agent --version 2>/dev/null)" = "$(cat /var/lib/openbaud-ci/candidate-version)"; then exit 1; fi
exec /usr/local/gw-agent/gw-agent --port 18436
''').encode())
    UNIT.write_text("[Service]\nType=simple\nWorkingDirectory=/usr/local/gw-agent\nEnvironmentFile=/etc/gw-agent/auth.env\nExecStart="+str(launcher)+"\nRestart=on-failure\nRestartSec=1\n")
    run("systemctl","daemon-reload")
    run("systemctl","start","gw-agent.service")
    wait_for(lambda:api("status")["version"]=="0.3.0",30)
    old_bin=GW.read_bytes()
    (DIR/"fail-new").touch()
    result=subprocess.run(["sh",str(DIR/"enable-updates.sh"),str(PORT)],timeout=210)
    assert result.returncode!=0 and json.loads(STATE.read_text())["phase"]=="rolledBack"
    assert GW.read_bytes()==old_bin and api("status")["version"]=="0.3.0"
    print("PASS failed upgraded service restored the original ARM64 binary and HTTP endpoint",flush=True)
    (DIR/"fail-new").unlink()
    run("sh",str(DIR/"enable-updates.sh"),str(PORT))
    assert api("status")["version"]==version
    # Check the actual post-restart HTTP output, including the field UI fixes.
    assets=(ROOT/"web/assets.list").read_text().split()
    assert assets and len(assets)==len(set(assets))
    for name in assets:
        route="/" if name=="index.html" else "/"+name
        with urlopen("http://127.0.0.1:%d%s" % (PORT,route),timeout=5) as r:
            assert r.read()==(ROOT/"web"/name).read_bytes(),name
    print("PASS all %d embedded web assets match the tagged source after upgrade" % len(assets),flush=True)
    key="settings/gateway-update"
    assert api(key)["phase"]=="installed"
    try:api(key+"/install",{"tag":"v"+version,"digest":"0"*64},key="invalid")
    except HTTPError as e:assert e.code==401
    else:raise AssertionError("Management API accepted an invalid token")
    assert api(key+"/check",{})["phase"]=="checking"
    wait_for(lambda:api(key)["phase"]=="current",15)
    print("PASS v0.3.0 bootstrap, native systemd restart, authenticated version check and no downgrade",flush=True)

    # Verify the published one-click client against the candidate as well as
    # the original v0.3.0 bootstrap. This VM has no access to a field gateway.
    prev="openbaud-0.3.2-linux-arm64"
    release_url="https://github.com/OpenBaud/OpenBaud/releases/download/v0.3.2/"+prev+".tar.gz"
    with urlopen(release_url,timeout=30) as response:
        previous=response.read(4*1024*1024)
    assert hashlib.sha256(previous).hexdigest()=="f8dc7767827abb89dba696ee8c976e15a7a87faef41902eadb6417de7f01d7a6"
    run("systemctl","stop","gw-agent.service")
    original_helper=(DIR/"shipped-helper").read_bytes()
    with tarfile.open(fileobj=io.BytesIO(previous)) as t:
        executable(GW,t.extractfile(prev+"/gw-agent").read())
        executable(DIR/"shipped-helper",t.extractfile(prev+"/openbaud-update").read())
    run("systemctl","start","gw-agent.service")
    wait_for(lambda:api("status")["version"]=="0.3.2",30)
    confirm_release(key, version)
    print("PASS published v0.3.2 one-click upgrade to the release candidate",flush=True)

    verify_builder_upgrade(key, version)
    executable(DIR/"shipped-helper",original_helper)
    shutil.copy(ROOT/".build/ci-next.tgz", DIR/"next.tgz")
    confirm_release(key, next_version)
    print("PASS candidate one-click upgrade to a test-only newer version",flush=True)


def verify_builder_upgrade(key, version):
    """Upgrade an installed v0.3.6 with stale source and a separately pinned Codex cache."""
    package = "openbaud-0.3.6-linux-arm64"
    url = "https://github.com/OpenBaud/OpenBaud/releases/download/v0.3.6/" + package + ".tar.gz"
    with urlopen(url, timeout=30) as response:
        previous = response.read(4 * 1024 * 1024)
    assert hashlib.sha256(previous).hexdigest() == "2b2b77cc32840fd64e313ea8762f39f8b0af0bc7bd478fb4ae7b477e9e611459"
    run("systemctl", "stop", "gw-agent.service")
    name = "gateway-plugin-builder"
    relative = Path("skills") / name / "SKILL.md"
    expected = (ROOT / "plugins" / name / relative).read_bytes()
    home, codex = DIR / "builder-user", DIR / "builder-codex"
    source = home / "plugins" / name
    active = codex / "plugins/cache/personal" / name / "1.12.0"
    inactive = active.parent / "1.14.0"
    other = codex / "plugins/cache/unrelated" / name / "1.12.0"
    with tarfile.open(fileobj=io.BytesIO(previous)) as t:
        executable(GW, t.extractfile(package + "/gw-agent").read())
        executable(DIR / "shipped-helper", t.extractfile(package + "/openbaud-update").read())
        entry = "/gateway-plugin-builder/.codex-plugin/plugin.json"
        manifest = json.load(t.extractfile(package + entry))
    stale = b"?" + expected[1:]
    for target in (source, active, inactive, other):
        metadata = target / ".codex-plugin/plugin.json"
        metadata.parent.mkdir(parents=True)
        metadata.write_text(json.dumps(dict(manifest, version=target.name if target != source else "1.14.0")))
        (target / relative).parent.mkdir(parents=True)
        (target / relative).write_bytes(stale)
    catalog = home / ".agents/plugins/marketplace.json"
    catalog.parent.mkdir(parents=True)
    catalog.write_text(json.dumps({"name": "personal", "plugins": [{"name": name, "source": {
        "source": "local", "path": "./plugins/" + name}}]}))
    installed = [{"name": name, "version": "1.12.0", "marketplaceName": "personal", "enabled": False},
                 {"name": name, "version": "1.12.0", "marketplaceName": "unrelated", "enabled": True}]
    cli = DIR / "builder-codex-list"
    executable(cli, ("#!/bin/sh\n" + """test "$*" = "plugin list --json" || exit 1\n""" +
                     "echo '" + json.dumps({"installed": installed}) + "'\n").encode())
    dropin = Path(str(UNIT) + ".d/builder-fixture.conf")
    dropin.parent.mkdir(exist_ok=True)
    dropin.write_text(f"[Service]\nEnvironment=GW_PLUGIN_USER_HOME={home} CODEX_HOME={codex} GW_CODEX_BIN={cli}\n")
    run("systemctl", "daemon-reload")
    run("systemctl", "start", "gw-agent.service")
    wait_for(lambda: api("status")["version"] == "0.3.6", 30)
    assert all((target / relative).read_bytes() == stale for target in (source, active, inactive, other))
    confirm_release(key, version)
    for target in (source, active):
        assert (target / relative).read_bytes() == expected
    assert (inactive / relative).read_bytes() == (other / relative).read_bytes() == stale
    stable = (active / relative).stat()
    (source / relative).unlink()
    cli.chmod(0o644)  # Offline Codex cannot identify its active cache.
    run("systemctl", "restart", "gw-agent.service")
    wait_for(lambda: api("status")["version"] == version, 30)
    assert (source / relative).read_bytes() == expected
    assert (inactive / relative).read_bytes() == stale
    cli.chmod(0o755)
    current = (active / relative).stat()
    assert (current.st_ino, current.st_mtime_ns) == (stable.st_ino, stable.st_mtime_ns)
    print("PASS v0.3.6 one-click upgrade syncs builder source and active cache, preserves other copies and skips identical files", flush=True)


def confirm_release(key, expected_version):
    api(key+"/check",{})
    wait_for(lambda:api(key)["phase"]=="available",20)
    c=api(key)["release"]
    assert c["tag"]=="v"+expected_version
    try:api(key+"/install",{"tag":c["tag"],"digest":"0"*64})
    except HTTPError as e:assert e.code==409
    else:raise AssertionError("Gateway installed a stale selection")
    response=api(key+"/install",{"tag":c["tag"],"digest":c["digest"]})
    assert response["phase"]=="downloading"
    wait_for(lambda:api(key)["phase"]=="installed" and api("status")["version"]==expected_version,100)


if __name__=="__main__":
    main()
