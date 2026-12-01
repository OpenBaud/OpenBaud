#!/usr/bin/env python3
"""Stand-in for systemctl, journalctl, useradd, userdel and chown in the gateway apps tests (docs/95, docs/96);
never touches the real system.
State lives in FAKE_SYSTEMCTL_STATE: {"units": {name: {"active", "file", "pid", "port"}}, "proc": dir, "calls": [...]}."""
import json, os, sys
from pathlib import Path

state_path = Path(os.environ['FAKE_SYSTEMCTL_STATE'])
state = json.loads(state_path.read_text())
argv = sys.argv[1:]
state.setdefault('calls', []).append([Path(sys.argv[0]).name] + argv)

def save():
    state_path.write_text(json.dumps(state))

def drop_port(unit):
    """A stopped service no longer listens: remove its socket line from the fake /proc/net/tcp."""
    info = state['units'].get(unit, {})
    port, proc = info.get('port'), state.get('proc')
    if not port or not proc:
        return
    tcp = Path(proc) / 'net/tcp'
    lines = tcp.read_text().splitlines(True)
    tcp.write_text(''.join(l for i, l in enumerate(lines) if i == 0 or not l.split()[1].upper().endswith(':%04X' % port)))

def add_port(unit):
    """A started service listens again (once)."""
    info = state['units'].get(unit, {})
    port, inode, proc = info.get('port'), info.get('inode'), state.get('proc')
    if not port or not inode or not proc:
        return
    tcp = Path(proc) / 'net/tcp'
    lines = tcp.read_text().splitlines(True)
    if any(i and l.split()[1].upper().endswith(':%04X' % port) for i, l in enumerate(lines)):
        return
    lines.append('%4d: 00000000:%04X 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 %d 1 0000000000000000 100 0 0 10 0\n' % (len(lines), port, inode))
    tcp.write_text(''.join(lines))

tool = Path(sys.argv[0]).name
if tool.startswith(('fake_useradd', 'fake_userdel', 'fake_chown')):   # app isolation (docs/96): recorded, never run
    save(); sys.exit(state.get('tool_exit', {}).get(tool.split('_')[1], 0))

if Path(sys.argv[0]).name.startswith('fake_journalctl'):
    token = state.get('leak', '')
    print('2026-11-09T10:00:00+0800 gw python3[42]: started on 8090')
    print('2026-11-09T10:00:01+0800 gw python3[42]: using token ' + token)
    save(); sys.exit(0)

names = [a for a in argv[argv.index('--') + 1:]] if '--' in argv else []
verb = argv[0] if argv else ''
if state.get('fail_before') == verb:
    print('Failed to %s unit: Access denied' % verb, file=sys.stderr); save(); sys.exit(1)
if verb == 'show':
    for n in names:
        u = state['units'].get(n)
        # systemd245 emits numeric properties before Id; parsers must not depend on ordering.
        print('MainPID=' + str((u or {}).get('pid', 0) if (u or {}).get('active') == 'active' else 0))
        print('NRestarts=' + str((u or {}).get('restarts', 0)))
        print('Id=' + n)
        print('LoadState=' + ('loaded' if u else 'not-found'))
        print('ActiveState=' + (u or {}).get('active', 'inactive'))
        print('SubState=' + ('running' if (u or {}).get('active') == 'active' else 'dead'))
        print('UnitFileState=' + (u or {}).get('file', ''))
        print('Result=' + (u or {}).get('result', 'success'))
        if u and state.get('crash_loop'):
            u['pid'] = u.get('pid', 4242) + 1
            u['restarts'] = u.get('restarts', 0) + 1
        print()
elif verb in ('start', 'restart'):
    for n in names:
        broken = verb == 'restart' and state.get('restart_breaks')
        if state.get('hold_restart') and verb == 'restart':
            continue
        state['units'].setdefault(n, {})['active'] = 'failed' if broken else 'active'
        state['units'][n]['pid'] = state['units'][n].get('pid', 4242) + 1
        if broken: drop_port(n)
        else: add_port(n)
    if verb == 'restart': state['restart_breaks'] = False
elif verb == 'stop':
    for n in names:
        state['units'].setdefault(n, {})['active'] = 'inactive'
        drop_port(n)
elif verb in ('enable', 'disable'):
    for n in names:
        state['units'].setdefault(n, {})['file'] = 'enabled' if verb == 'enable' else 'disabled'
elif verb in ('daemon-reload', 'reset-failed'):
    pass
else:
    print('unknown verb ' + verb, file=sys.stderr); save(); sys.exit(1)
if state.get('fail') == verb:
    print('Failed to %s unit: Access denied' % verb, file=sys.stderr); save(); sys.exit(1)
save()
