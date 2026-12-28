#!/usr/bin/env python3
"""Opt-in, connect-only HTTPS probe using the gateway's actual native driver."""
import argparse
import json
import os
import subprocess
import tempfile
import time
from pathlib import Path
from urllib.parse import urlsplit


def probe(fixture, origin, certificate, private):
    url = urlsplit(origin)
    if (url.scheme != 'https' or not url.hostname or url.username is not None or
            url.password is not None or url.path not in ('', '/') or url.query or url.fragment):
        raise ValueError('Use an HTTPS origin without path, credentials, query or fragment')
    with tempfile.TemporaryDirectory() as tmp:
        with subprocess.Popen([str(fixture)], text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              env=dict(os.environ, GW_PLUGIN_HOME=tmp)) as proc:
            def call(action, **parameters):
                proc.stdin.write(json.dumps(dict(action=action, id='trial-https', **parameters))+'\n')
                proc.stdin.flush()
                reply = json.loads(proc.stdout.readline())
                if reply['status']:
                    raise RuntimeError(reply.get('result', reply['status']))
                return reply['result']
            try:
                config = dict(baseUrl=origin, httpTest='connect', connectTimeoutMs=12000,
                              allowPrivate=private, caCertificate=certificate,
                              reports=[dict(key='connect', mode='push', method='POST', path='/', template='{}')])
                call('start', native=dict(protocol='http-client'), plugin='http-probe',
                     version='1.0.0', config=config, trial=True)
                end = time.monotonic()+18
                while True:
                    status = call('inspect')
                    if status['phase'] != 'running' or time.monotonic() > end:
                        break
                    time.sleep(.05)
                report = status.get('data', {}).get('reports', [{}])[0]
                call('remove')
                return dict(host=url.hostname, trust='provided' if certificate else 'system',
                            connected=status['phase']=='trial_success' and report.get('result')=='connected',
                            elapsedMs=report.get('elapsedMs'), error=report.get('error') or status.get('error', ''))
            finally:
                proc.stdin.close()
                proc.wait(timeout=10)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('origin', nargs='+')
    parser.add_argument('--ca', type=Path, help='Trusted PEM bundle for the selected origin(s)')
    parser.add_argument('--allow-private', action='store_true', help='Allow private cloud addresses')
    parser.add_argument('--fixture', type=Path, default=Path(__file__).with_name('plugin_runtime_fixture'))
    args = parser.parse_args()
    failed = False
    for origin in args.origin:
        result = probe(args.fixture.resolve(), origin, args.ca.read_text() if args.ca else '', args.allow_private)
        print(json.dumps(result, ensure_ascii=False), flush=True)
        failed |= not result['connected']
    raise SystemExit(int(failed))
