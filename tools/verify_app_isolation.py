#!/usr/bin/env python3
"""Compare isolation drift with its pre-deployment baseline, without printing application data.

Capture before deployment: --capture baseline.json
Verify afterwards: --baseline baseline.json
Known drift must not fail an unrelated release. Newly introduced drift must fail it.
"""
import argparse
import json
from pathlib import Path


def state(home, units):
    registry = json.loads((home / 'apps.json').read_text())
    declared = {u for a in registry.get('apps', []) if a.get('isolation', {}).get('on') for u in a.get('units', []) if u.endswith('.service')}
    present = {p.parent.name[:-2] for p in units.glob('*.service.d/50-gw-app-isolation.conf')}
    return {'missing': sorted(declared - present), 'orphan': sorted(present - declared)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--home', type=Path, default=Path('/usr/local/gw-agent/apps'))
    parser.add_argument('--units', type=Path, default=Path('/etc/systemd/system'))
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--capture', type=Path)
    group.add_argument('--baseline', type=Path)
    args = parser.parse_args()
    now = state(args.home, args.units)
    if args.capture:
        with args.capture.open('x') as f:
            json.dump(now, f)
        print('Captured isolation consistency baseline')
    else:
        old = json.loads(args.baseline.read_text())
        # Reconciliation may mark formerly missing drop-ins as drift; only new orphan drop-ins fail.
        allowed_orphans = set(old['orphan']) | set(old['missing'])
        if set(now['missing']) - set(old['missing']) or set(now['orphan']) - allowed_orphans:
            raise SystemExit('FAIL: deployment introduced isolation inconsistency')
        print('PASS: no new isolation inconsistency')


if __name__ == '__main__':
    main()
