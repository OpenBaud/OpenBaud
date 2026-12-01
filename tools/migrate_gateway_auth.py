#!/usr/bin/env python3
"""Move GW_TOKEN out of systemd's public Environment property. Never print secrets.

Run --apply before restarting gw-agent in the guarded deployment, then --verify.
The old binary also understands EnvironmentFile; binary rollback must retain this migration.
"""
import argparse
import http.client
import json
import os
from pathlib import Path
import shlex
import stat
import subprocess
import tempfile


def run(*args):
    return subprocess.check_output(args, text=True, timeout=15).strip()


def quote(value, specifiers=False):
    if '\x00' in value or '\n' in value or '\r' in value:
        raise ValueError('Multiline environment value requires manual migration')
    if specifiers:
        value = value.replace('%', '%%')
    return '"' + value.replace('\\', '\\\\').replace('"', '\\"') + '"'


def strip_token(text):
    """Only rewrite simple Environment assignments; reject ambiguous token syntax."""
    result = []
    for line in text.splitlines(keepends=True):
        stripped = line.strip()
        if stripped.startswith(('#', ';')) or 'GW_TOKEN' not in line:
            result.append(line)
            continue
        if not stripped.startswith('Environment=') or stripped.endswith('\\') or '\\' in stripped:
            raise ValueError('Unsupported GW_TOKEN directive; no changes made')
        entries = shlex.split(stripped[len('Environment='):], posix=True)
        if not any(x.startswith('GW_TOKEN=') for x in entries):
            raise ValueError('Unrecognized GW_TOKEN assignment; no changes made')
        kept = [x for x in entries if not x.startswith('GW_TOKEN=')]
        # Never emit an empty Environment= here: that would reset unrelated settings.
        result.append('Environment=' + ' '.join(quote(x) for x in kept) + '\n' if kept else '')
    return ''.join(result)


def atomic(path, data, mode):
    fd, tmp = tempfile.mkstemp(prefix='.auth-', dir=path.parent)
    try:
        os.fchmod(fd, mode)
        with os.fdopen(fd, 'w', encoding='utf-8', newline='\n') as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
        directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def read_private_token(text):
    values = []
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith(('#', ';')):
            continue
        key, separator, value = line.partition('=')
        if separator and key.rstrip() == 'GW_TOKEN':
            value = value.strip()
            if value.startswith(('"', "'")):
                parts = shlex.split(value)
                if len(parts) != 1:
                    raise ValueError('Unsupported credential quoting')
                value = parts[0]
            values.append(value)
    if len(values) != 1 or not values[0]:
        raise ValueError('Missing or ambiguous gateway credential')
    return values[0]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--apply', action='store_true')
    p.add_argument('--verify', action='store_true')
    args = p.parse_args()
    if os.geteuid() != 0:
        raise RuntimeError('Run as root')
    os.umask(0o077)
    unit = 'gw-agent.service'
    public = run('systemctl', 'show', unit, '-p', 'Environment', '--value')
    pid = int(run('systemctl', 'show', unit, '-p', 'MainPID', '--value'))
    root = Path('/etc/gw-agent')
    secret = root / 'auth.env'
    if args.verify:
        if any(x.startswith('GW_TOKEN=') for x in shlex.split(public)):
            raise RuntimeError('GW_TOKEN is still exposed by systemd')
        st = secret.lstat()
        parent = root.lstat()
        if not stat.S_ISDIR(parent.st_mode) or parent.st_uid != 0 or stat.S_IMODE(parent.st_mode) != 0o700:
            raise RuntimeError('Credential directory permissions are unsafe')
        if not stat.S_ISREG(st.st_mode) or st.st_uid != 0 or stat.S_IMODE(st.st_mode) != 0o600:
            raise RuntimeError('Credential file permissions are unsafe')
        token = read_private_token(secret.read_text())
        args_on_host = Path('/proc/%d/cmdline' % pid).read_bytes().split(b'\0')
        ports = [args_on_host[i + 1] for i, value in enumerate(args_on_host[:-1]) if value == b'--port']
        connection = http.client.HTTPConnection('127.0.0.1', int(ports[-1]) if ports else 8080, timeout=5)
        try:
            connection.request('GET', '/api/status', headers={'X-GW-Token': token})
            response = connection.getresponse()
            if response.status != 200 or not json.load(response).get('auth'):
                raise RuntimeError('Credential file and live authentication do not match')
        finally:
            connection.close()
        print('PASS: private credential file matches the running gateway; public Environment has no GW_TOKEN')
        return
    env = dict(x.split(b'=', 1) for x in Path('/proc/%d/environ' % pid).read_bytes().split(b'\0') if b'=' in x)
    token = env.get(b'GW_TOKEN', b'').decode()
    if not token:
        raise RuntimeError('Running gateway has no token; migration refused')
    expected = 'GW_TOKEN=' + quote(token) + '\n'
    paths = [Path(run('systemctl', 'show', unit, '-p', 'FragmentPath', '--value'))]
    paths += [Path(x) for x in shlex.split(run('systemctl', 'show', unit, '-p', 'DropInPaths', '--value'))]
    changes = []
    for path in paths:
        text = path.read_text()
        if 'GW_TOKEN' not in text:
            continue
        try:
            path.relative_to('/etc/systemd/system')
            editable = True
        except ValueError:
            editable = False
        if path.is_symlink() or not editable:
            raise RuntimeError('Token directive outside editable system unit directory')
        clean = strip_token(text)
        if clean != text:
            changes.append((path, text, clean, stat.S_IMODE(path.stat().st_mode)))
    dropin = Path('/etc/systemd/system/gw-agent.service.d/zz-gw-private-auth.conf')
    desired = '[Service]\nEnvironmentFile=/etc/gw-agent/auth.env\n'
    if dropin.exists() and dropin.read_text() != desired:
        raise RuntimeError('Private-auth drop-in already exists with different content')
    if not args.apply:
        print('Prepared migration: %d unit files; run --apply during guarded deployment' % len(changes))
        return
    if root.exists() and (root.is_symlink() or not root.is_dir()):
        raise RuntimeError('Unsafe credential directory')
    root.mkdir(mode=0o700, exist_ok=True)
    root.chmod(0o700)
    if secret.is_symlink() or (secret.exists() and secret.read_text() != expected):
        raise RuntimeError('Existing credential differs; migration refused')
    atomic(secret, expected, 0o600)
    dropin.parent.mkdir(mode=0o755, exist_ok=True)
    # Credential file and injection are durable before removing the public assignments.
    atomic(dropin, desired, 0o600)
    backup = root / 'migration-backup'
    backup.mkdir(mode=0o700, exist_ok=True)
    for index, (path, original, clean, mode) in enumerate(changes):
        saved = backup / ('%d.conf' % index)
        if not saved.exists():
            atomic(saved, original, 0o600)
        atomic(path, clean, mode)
    run('systemctl', 'daemon-reload')
    public = run('systemctl', 'show', unit, '-p', 'Environment', '--value')
    if any(x.startswith('GW_TOKEN=') for x in shlex.split(public)):
        raise RuntimeError('Public token remains; do not commit deployment')
    print('Migrated private credential. Restart gw-agent in the guarded deployment, then run --verify.')


if __name__ == '__main__':
    try:
        main()
    except Exception as error:
        # Exceptions from subprocess or parsing can include secret-bearing arguments/output.
        print('Credential migration failed (%s); inspect configuration locally. No secrets logged.' % type(error).__name__)
        raise SystemExit(1)
