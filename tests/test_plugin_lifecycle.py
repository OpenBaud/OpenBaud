"""Plugin lifecycle regressions through the C HTTP server and isolated live I/O."""
from concurrent.futures import ThreadPoolExecutor
import http.client
import io
import json
import os
from pathlib import Path
import tarfile
import tempfile
import time

from test_plugin_creation import Api, port

ROOT = Path(__file__).resolve().parents[1]
REGISTRY = """#!/usr/bin/python3
import json, os, sys
from pathlib import Path

registry = Path('registry.json')
installed = json.loads(registry.read_text()) if registry.exists() else {}
verb = sys.argv[2]
if verb == 'list':
    print(json.dumps({'installed': list(installed.values())}))
    sys.exit()
name, market = sys.argv[3].split('@')
if verb == 'add':
    manifest = json.loads((Path('plugins') / name / '.codex-plugin/plugin.json').read_text())
    scratch = (Path(os.environ.get('CODEX_HOME','.')) / 'plugins/cache').is_symlink()
    enabled = installed.get(name, {}).get('enabled', True) if scratch else True
    installed[name] = dict(name=name, marketplaceName=market, version=manifest['version'], enabled=enabled)
elif verb == 'remove':
    if Path('fail-remove').exists():
        sys.exit(1)
    installed.pop(name, None)
else:
    sys.exit(2)
registry.write_text(json.dumps(installed))
if verb == 'remove' and Path('fail-after-remove').exists():
    sys.exit(1)
print('{}')
"""


def create_registry_cli(home):
    mock = home / 'registry-cli'
    mock.write_text(REGISTRY)
    mock.chmod(0o755)
    return str(mock)


def main():
    with tempfile.TemporaryDirectory(prefix='gw-plugin-lifecycle-') as name:
        home = Path(name)
        os.environ['GW_CODEX_BIN'] = create_registry_cli(home)
        api = Api(ROOT, home, {})
        root = home / 'gateway'

        def catalog(collection, ident):
            return next(row for row in api.action('list')[collection] if row['id'] == ident)

        def wait_runtime(ident, phase, version=None):
            until = time.monotonic() + 5
            while time.monotonic() < until:
                row = next((r for r in api.action('list')['runtime'] if r['id'] == ident), {})
                if row.get('phase') == phase and (not version or row['version'] == version):
                    if phase != 'running' or row.get('data', {}).get('state') == 'listening':
                        return row
                time.sleep(.025)
            raise AssertionError(row)

        def upload(files):
            with io.BytesIO() as output:
                with tarfile.open(fileobj=output, mode='w:gz', format=tarfile.USTAR_FORMAT) as archive:
                    for path, data in files.items():
                        entry = tarfile.TarInfo(path)
                        entry.size = len(data)
                        archive.addfile(entry, io.BytesIO(data))
                package = output.getvalue()
            conn = http.client.HTTPConnection('127.0.0.1', api.port, timeout=5)
            headers = {'X-GW-Token': api.env['GW_TOKEN'], 'X-GW-Setup': '1'}
            try:
                def send(path, data):
                    conn.request('POST', '/api/uploads' + path, data, headers)
                    reply = conn.getresponse()
                    body = json.load(reply)
                    assert reply.status == 200, body
                    return body
                ident = send('', json.dumps(dict(name='fixture.tar.gz', mime='application/gzip', size=len(package))))['id']
                send(f'/{ident}/0', package)
                send(f'/{ident}/complete', '{}')
                return ident
            finally:
                conn.close()

        try:
            submission = dict(requestId='creation-replay', goal='Read temperature', protocol='auto',
                              answers=dict(connection='serial', port='COM1'), matchSubmission=True)
            task = api.action('task.create', **submission)
            assert api.action('task.create', **submission)['id'] == task['id']
            for edits in (dict(goal='Read humidity'), dict(protocol='modbus-tcp'),
                          dict(answers=dict(connection='serial', port='COM2'))):
                conflict = api.action('task.create', expected=409, **{**submission, **edits})
                assert conflict['code'] == 'task_request_changed'
            edited = api.action('task.create', **{**submission, 'requestId':'creation-edit', 'goal':'Read humidity'})
            assert edited['id'] != task['id'] and edited['goal'] == 'Read humidity'
            print('PASS identical creation retries reuse the task and changed submissions require a fresh request ID', flush=True)

            def bind(thread):
                try:
                    return api.action('task.update', id=task['id'], threadId=thread, bindThread=True, phase='working')
                except AssertionError as failure:
                    action, status, body = failure.args[0]
                    assert action == 'task.update' and status == 409, failure
                    return body

            with ThreadPoolExecutor(max_workers=2) as pool:
                bindings = list(pool.map(bind, ['first-creation-thread', 'second-creation-thread']))
            winner = next(result['threadId'] for result in bindings if result.get('threadId'))
            loser = next(result for result in bindings if result.get('code'))
            assert loser['code'] == 'task_thread_conflict' and loser['task']['threadId'] == winner
            progressed = api.action('task.update', id=task['id'], phase='needs_input', protocol='modbus-rtu',
                                    questions=[dict(id='port', title='Which port?')])
            assert bind(winner) == progressed
            assert api.action('task.create', **submission)['id'] == task['id']
            conn = http.client.HTTPConnection('127.0.0.1', api.port, timeout=5)
            try:
                conn.request('POST', '/api/threads', json.dumps(dict(pluginTaskId=task['id'], reuseBound=True)),
                             {'Content-Type': 'application/json', 'X-GW-Token': api.env['GW_TOKEN']})
                reply = conn.getresponse()
                opened = json.load(reply)
                assert reply.status == 200 and opened['thread']['id'] == winner and opened['pluginTask'] == progressed
            finally:
                conn.close()
            print('PASS concurrent bindings retain the winner and repeated opens preserve protocol progress and questions', flush=True)

            index = root / 'state.json'
            import hashlib
            context=root/'conversation-cards/plugin-setup'/(hashlib.sha256(winner.encode()).hexdigest()+'.json')
            index_snapshot,context_snapshot=index.read_bytes(),context.read_bytes()
            blocker=context.with_suffix('.json.tmp');blocker.mkdir()
            try:
                api.action('task.update', expected=503, id=task['id'], message='New progress')
                transient=api.action('task.create', **{**submission, 'requestId':'new-during-failure'})
                assert index.read_bytes()==index_snapshot and context.read_bytes()==context_snapshot
                assert not Path(transient['workspace'],'task.json').exists()
                assert api.action('task.get', id=task['id'])==progressed and not api.action('list')['tasks']
            finally:
                blocker.rmdir()
            assert api.action('task.update',id=task['id'],message='New progress')['message']=='New progress'
            print('PASS failed chat writes preserve the previous confirmation and independent submissions have no saved task',flush=True)

            plugin = 'lifecycle'
            first = dict(id=plugin, name='Lifecycle meter', version='1.0.0', protocol='modbus-tcp',
                         points=[dict(key='meter', name='Meter', function=3, address=0, type='uint16')])
            package = api.action('native.save', definition=first)
            api.packages.append(plugin)
            directory = Path(package['directory'])
            manifest = directory / 'gateway-plugin.json'
            original = manifest.read_bytes()
            manifest.unlink()
            meter = dict(channels={'device': dict(transport='tcp', host='127.0.0.1', port=port())},
                         unitId=1, pollInterval=10, timeoutMs=500)
            for _ in range(2):
                api.action('instance.save', expected=422, plugin=plugin, name='Retry', config=meter, enabled=True)
            assert not api.action('list')['instances']
            assert not json.loads((root / 'state.json').read_text())['instances']
            manifest.write_bytes(original)
            import_files = {path: (directory / path).read_bytes()
                            for path in ('gateway-plugin.json', '.codex-plugin/plugin.json')}

            second = dict(id=plugin, name='Lifecycle broker', version='2.0.0', protocol='mqtt-broker')
            api.action('native.save', definition=second, baseHash=api.action('plugin.get',id=plugin)['baseHash'])
            mqtt = dict(transportSecurity='none', listenAddress='127.0.0.1', port=port(), maxConnections=16,
                        accounts=[dict(username='fixture', password='fixture-pass', clientPrefix='meter-',
                                       publishPrefix='local/', subscribePrefix='local/')])
            create = dict(createId='a' * 32, plugin=plugin, name='Loopback broker', enabled=True, config=mqtt)
            saved = api.action('instance.save', **create)
            ident = saved['id']
            api.instances.append(ident)
            running = wait_runtime(ident, 'running', '2.0.0')['runtimeGeneration']
            assert api.action('instance.save', **create)['id'] == ident
            assert wait_runtime(ident, 'running', '2.0.0')['runtimeGeneration'] == running
            assert len(api.action('list')['instances']) == 1
            api.action('instance.stop', id=ident)
            wait_runtime(ident, 'stopped')
            rename = dict(id=ident, plugin=plugin, config=mqtt, name='Renamed', enabled=True)
            stale = api.action('instance.save', expected=409, revision=saved['revision'], **rename)
            assert stale['code'] == 'instance_conflict' and not catalog('instances', ident)['enabled']
            api.action('instance.save', revision=catalog('instances', ident)['revision'], **rename)
            running = wait_runtime(ident, 'running', '2.0.0')['runtimeGeneration']
            print('PASS failed creates leave no duplicate, creation replay is idempotent and stale edits cannot restart a stopped device', flush=True)

            for failure in ('fail-remove', 'fail-after-remove'):
                flag = home / failure
                flag.touch()
                api.action('uninstall', expected=502, id=plugin)
                flag.unlink()
                assert plugin in json.loads((home / 'registry.json').read_text())
                assert catalog('plugins', plugin)['installed'] and catalog('instances', ident)['enabled']
                assert wait_runtime(ident, 'running', '2.0.0')['runtimeGeneration'] == running
            api.action('rollback', expected=422, id=plugin)
            assert catalog('plugins', plugin)['version'] == '2.0.0'
            assert wait_runtime(ident, 'running', '2.0.0')['runtimeGeneration'] == running
            state = root / 'state.json'
            backup = root / 'state.backup'
            state.rename(backup)
            state.mkdir()
            try:
                api.action('instance.save', expected=503, **{**rename, 'name': 'Unsaved'})
                assert catalog('instances', ident)['name'] == 'Renamed'
                wait_runtime(ident, 'running', '2.0.0')
            finally:
                state.rmdir()
                backup.rename(state)
            api.action('native.save', definition={**second, 'version': '2.1.0'}, baseHash=api.action('plugin.get',id=plugin)['baseHash'])
            wait_runtime(ident, 'running', '2.1.0')
            api.action('rollback', id=plugin)
            assert catalog('plugins', plugin)['version'] == '2.0.0'
            wait_runtime(ident, 'running', '2.0.0')
            api.action('uninstall', id=plugin)
            wait_runtime(ident, 'stopped')
            assert not catalog('plugins', plugin)['installed'] and not catalog('instances', ident)['enabled']
            print('PASS failed uninstall and incompatible rollback leave the running broker in place; compatible rollback and uninstall still succeed', flush=True)

            incoming = root / 'incoming'
            before = set(incoming.iterdir())
            invalid = upload({'README.txt': b'Not a gateway plugin'})
            for _ in range(2):
                api.action('import', expected=422, uploadId=invalid)
                assert set(incoming.iterdir()) == before
            valid = upload(import_files)
            assert api.action('import', uploadId=valid)['id'] == plugin
            assert set(incoming.iterdir()) == before
            print('PASS successful and failed imports clean their extraction directories', flush=True)
        finally:
            api.close()


if __name__ == '__main__':
    main()
