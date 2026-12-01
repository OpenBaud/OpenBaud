"""Real HTTP/storage fixtures, private files and fake Codex only."""
import contextlib
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import stat
import subprocess
import tempfile
import time

from test_plugin_lifecycle import REGISTRY

ROOT = Path(__file__).resolve().parents[1]


class Gateway:
    def __init__(self, base, legacy=False):
        self.base = base
        self.uploads = base / 'uploads'
        self.plugins = base / 'plugins'
        self.uploads.mkdir(exist_ok=True)
        self.plugins.mkdir(exist_ok=True)
        (base / 'codex').mkdir(exist_ok=True)
        registry_cli = base / 'registry-cli'
        registry_cli.write_text(REGISTRY)
        registry_cli.chmod(0o755)
        self.legacy_id = 'a' * 32
        self.legacy_task = 'b' * 32
        if legacy:
            (self.uploads / (self.legacy_id + '.data')).write_bytes(b'old chat file')
            (self.uploads / (self.legacy_id + '.json')).write_text(json.dumps({
                'id': self.legacy_id, 'name': 'earlier.txt', 'mime': 'application/octet-stream',
                'size': 13, 'image': False, 'pinned': True}))
            workspace = self.plugins / 'workspaces' / self.legacy_task
            (workspace / 'materials').mkdir(parents=True)
            material = workspace / 'materials' / ('c' * 32)
            material.write_bytes(b'legacy task document')
            task = {'id': self.legacy_task, 'requestId': 'old-request', 'phase': 'failed',
                    'goal': 'Earlier device task', 'workspace': str(workspace),
                    'references': [{'name': 'earlier-device.txt', 'path': str(material), 'mime': 'text/plain'}]}
            (workspace / 'task.json').write_text(json.dumps(task))
            (self.plugins / 'state.json').write_text(json.dumps({'schema': 1, 'plugins': [], 'instances': [], 'tasks': [task]}))
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            self.port = sock.getsockname()[1]
        self.env = dict(os.environ, CODEX_HOME=str(base / 'codex'), HOME=str(base),
                        GW_CODEX_BIN=str(registry_cli),
                        GW_UPLOAD_DIR=str(self.uploads), GW_PLUGIN_HOME=str(self.plugins),
                        GW_PLUGIN_USER_HOME=str(base), GW_SETTINGS_PATH=str(base / 'settings.json'),
                        GW_PERMISSIONS_PATH=str(base / 'permissions.json'), GW_DISABLE_NETWORK_SETUP='1',
                        GW_DISABLE_LANBRIDGE='1', GW_RNDIS_CONFIG=str(base / 'rndis.ini'),
                        GW_NTP_CONFIG=str(base / 'ntp.conf'), GW_TOKEN='library-token',
                        FAKE_STATE=str(base / 'fake-state'), FAKE_MODE='')
        self.log = (base / 'server.log').open('a+')
        self.start()

    def start(self):
        self.proc = subprocess.Popen([str(ROOT / 'tests/event_fixture'), str(self.port),
                                      str(ROOT / 'tests/fake_codex.py'), str(self.base)],
                                     env=self.env, stdout=self.log, stderr=self.log)
        self.ready()

    def ready(self):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            try:
                if self.request('/api/status')[1]['conn']['state'] == 'ready':
                    return
            except (OSError, http.client.HTTPException, KeyError):
                pass
            if self.proc.poll() is not None:
                break
            time.sleep(.02)
        self.log.seek(0)
        raise AssertionError('Fixture not ready: ' + self.log.read())

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(timeout=10)
        assert self.proc.returncode == 0

    def request(self, path, body=None, token=True, setup=True):
        conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=15)
        headers = {}
        if token:
            headers['X-GW-Token'] = 'library-token'
        if setup:
            headers['X-GW-Setup'] = '1'
        binary = isinstance(body, bytes)
        headers['Content-Type'] = 'application/octet-stream' if binary else 'application/json'
        try:
            conn.request('GET' if body is None else 'POST', path,
                         body if binary else None if body is None else json.dumps(body), headers)
            res = conn.getresponse()
            raw = res.read()
            return res.status, raw if 'application/json' not in res.getheader('Content-Type', '') else json.loads(raw)
        finally:
            conn.close()

    def ok(self, path, body=None):
        code, result = self.request(path, body)
        assert code in (200, 202), (path, code, result)
        return result

    def action(self, **body):
        return self.ok('/api/library', body)

    def upload(self, name, content):
        item = self.ok('/api/uploads', {'name': name, 'size': len(content), 'mime': 'application/octet-stream'})
        ident = item['id']
        for offset in range(0, len(content), 48 * 1024):
            self.ok('/api/uploads/' + ident + '/' + str(offset), content[offset:offset + 48 * 1024])
        item = self.ok('/api/uploads/' + ident + '/complete', {})
        assert item['id'] == ident
        return ident

    def age(self, ident):
        path = self.uploads / (ident + '.json')
        metadata = json.loads(path.read_text())
        metadata.update(createdAt=int(time.time()) - 9 * 86400, lastUsedAt=0)
        path.write_text(json.dumps(metadata))


with tempfile.TemporaryDirectory(prefix='gw-library-') as name:
    gateway = Gateway(Path(name))
    try:
        assert gateway.request('/api/library', token=False)[0] == 401
        assert gateway.request('/api/library', {'action': 'list'}, setup=False)[0] == 403
        assert gateway.request('/api/library', {'action': 'delete', 'id': '../outside', 'confirm': True})[0] == 404
        assert gateway.request('/api/library?cursor=abc')[0] == 400
        assert gateway.request('/api/library?search=x&search=y')[0] == 400

        first = gateway.upload('register-map.txt', b'device documentation\n')
        alias = gateway.upload('same-content-other-name.txt', b'device documentation\n')
        assert first != alias
        assert (gateway.uploads / (alias + '.data')).is_symlink()
        assert gateway.ok('/api/uploads/' + alias + '/content') == b'device documentation\n'
        library = gateway.ok('/api/library')
        assert len(library['files']) == 1 and library['files'][0]['copies'] == 2
        assert library['storage']['usedBytes'] == len(b'device documentation\n')
        assert library['storage']['deduplicatedBytes'] == len(b'device documentation\n')
        assert len(gateway.ok('/api/library?search=other-name')['files']) == 1
        print('PASS authenticated library, query validation, immutable IDs, content deduplication and shared downloads', flush=True)

        gateway.action(action='keep', id=first, kept=True)
        assert gateway.request('/api/uploads/' + alias + '/delete', {})[0] == 409
        gateway.action(action='keep', id=first, kept=False)
        task = gateway.ok('/api/plugins', {'action': 'task.create', 'requestId': 'library-task-one',
                                          'goal': 'Read this device', 'attachments': [alias], 'protocol': 'custom'})
        assert task['references'][0]['fileId'] == alias
        assert task['references'][0]['path'] == str(gateway.uploads / (alias + '.data'))
        assert not (Path(task['workspace']) / 'materials').exists()
        detail = gateway.action(action='detail', id=first)
        assert detail['protected'] and detail['references'][0]['owner'] == task['id']
        assert gateway.request('/api/library', {'action': 'delete', 'id': first, 'confirm': True})[0] == 409
        assert gateway.request('/api/uploads/' + first + '/delete', {})[0] == 200
        assert gateway.ok('/api/uploads/' + alias + '/content') == b'device documentation\n'
        second_task = gateway.ok('/api/plugins', {'action': 'task.create', 'requestId': 'library-task-two',
                                                 'goal': 'Another device', 'attachments': [alias], 'protocol': 'custom'})
        assert len(gateway.action(action='detail', id=alias)['references']) == 2
        print('PASS plugin reuse without material copies, aggregate usage protection and stable alias paths after original ID removal', flush=True)

        chat = gateway.upload('chat-note.txt', b'reuse this in a conversation')
        gateway.ok('/api/threads', {})
        gateway.ok('/api/threads/fixture/turns', {'text': 'reuse only', 'attachments': [chat]})
        gateway.ready()
        detail = gateway.action(action='detail', id=chat)
        assert detail['references'][0]['kind'] == 'thread'
        assert gateway.request('/api/library', {'action': 'delete', 'id': chat, 'confirm': True})[0] == 409
        gateway.ok('/api/threads/fixture/delete', {'confirm': True})
        assert not gateway.action(action='detail', id=chat).get('protected')
        assert gateway.ok('/api/uploads/' + chat + '/content') == b'reuse this in a conversation'
        print('PASS conversation references, deletion protection and reference release without deleting library data', flush=True)

        expired = gateway.upload('expired.txt', b'expired temporary material')
        retained = gateway.upload('retained.txt', b'explicitly retained material')
        recent = gateway.upload('recent.txt', b'recent temporary material')
        touched = gateway.upload('selected-recently.txt', b'old upload selected again')
        gateway.age(expired)
        gateway.age(retained)
        gateway.age(touched)
        gateway.action(action='keep', id=retained, kept=True)
        gateway.action(action='touch', id=touched)
        workspace = Path(task['workspace'])
        (workspace / 'src').mkdir()
        (workspace / 'src/main.c').write_text('/* preserve source */')
        (workspace / 'materials').mkdir()
        (workspace / 'materials/original.pdf').write_bytes(b'preserve original copy')
        (workspace / 'build').mkdir()
        (workspace / 'build/module.o').write_bytes(b'disposable object' * 100)
        (workspace / '.cache').mkdir()
        (workspace / '.cache/temporary').write_bytes(b'disposable cache' * 100)
        outside = gateway.base / 'outside'
        outside.mkdir()
        (outside / 'keep').write_text('not in a workspace')
        (workspace / 'build/outside').symlink_to(outside, target_is_directory=True)
        working = Path(second_task['workspace'])
        (working / 'build').mkdir()
        (working / 'build/active.o').write_bytes(b'active task cache')
        gateway.ok('/api/plugins', {'action': 'task.update', 'id': task['id'], 'phase': 'failed'})
        gateway.ok('/api/plugins', {'action': 'task.update', 'id': second_task['id'], 'phase': 'working'})
        preview = gateway.action(action='cleanup-preview', refresh=True)
        assert preview['storage']['expiredBytes'] == len(b'expired temporary material')
        assert preview['workspaces']['reclaimableBuildBytes'] > 0
        assert gateway.request('/api/library', {'action': 'cleanup'})[0] == 400
        result = gateway.action(action='cleanup', confirm=True, includeBuild=True)
        assert result['removed'] == 1 and result['workspaces']['releasedBytes'] > 0
        assert gateway.request('/api/uploads/' + expired)[0] == 404
        for ident in (retained, recent, touched, alias):
            gateway.ok('/api/uploads/' + ident + '/content')
        assert not (workspace / 'build').exists() and not (workspace / '.cache').exists()
        assert (workspace / 'src/main.c').read_text() == '/* preserve source */'
        assert (workspace / 'materials/original.pdf').read_bytes() == b'preserve original copy'
        assert (outside / 'keep').read_text() == 'not in a workspace'
        assert (working / 'build/active.o').read_bytes() == b'active task cache'
        print('PASS retention, recent selection lease, expiration, cache accounting and bounded cleanup preserving active work, sources, materials and symlink targets', flush=True)

        bad = gateway.uploads / ('e' * 32 + '.json')
        bad.write_text('{corrupt')
        assert gateway.ok('/api/library')['storage']['invalidFiles'] == 1
        assert gateway.request('/api/library', {'action': 'delete', 'id': recent, 'confirm': True})[0] == 409
        assert gateway.action(action='cleanup', confirm=True)['blocked']
        bad.unlink()
        gateway.action(action='delete', id=recent, confirm=True)
        assert gateway.request('/api/uploads/' + recent)[0] == 404
        gateway.close()
        gateway.start()
        detail = gateway.action(action='detail', id=alias)
        assert detail['protected'] and len(detail['references']) == 2
        assert gateway.action(action='detail', id=retained)['kept']
        assert gateway.ok('/api/uploads/' + alias + '/content') == b'device documentation\n'
        print('PASS corrupt-index fail-closed cleanup, explicit deletion and reference/retention/dedup restart persistence', flush=True)

        for index in range(52):
            gateway.upload('page-%02d.txt' % index, ('unique pagination %d' % index).encode())
        page = gateway.ok('/api/library?search=page-')
        assert len(page['files']) == 50 and page['nextCursor']
        following = gateway.ok('/api/library?search=page-&cursor=' + page['nextCursor'])
        assert len(following['files']) == 2 and following['nextCursor'] is None
        assert not ({item['id'] for item in page['files']} & {item['id'] for item in following['files']})
        assert len(gateway.ok('/api/library?search=page-17')['files']) == 1
        print('PASS bounded pagination and search across all registered files', flush=True)
    finally:
        gateway.close()
        gateway.log.close()

with tempfile.TemporaryDirectory(prefix='gw-library-task-lifecycle-') as name:
    gateway = Gateway(Path(name))
    try:
        original = gateway.upload('installed-device.txt', b'completed plugin creation reference')
        alias = gateway.upload('same-device.txt', b'completed plugin creation reference')
        task = gateway.ok('/api/plugins', {'action':'task.create', 'requestId':'completed-device',
            'goal':'Create a meter', 'protocol':'modbus-tcp', 'attachments':[original]})
        definition = {'id':'lifecycle-meter', 'name':'Lifecycle meter', 'version':'1.0.0', 'protocol':'modbus-tcp',
            'points':[{'key':'value', 'name':'Value', 'function':3, 'address':0, 'type':'uint16'}]}
        gateway.ok('/api/plugins', {'action':'native.prepare', 'taskId':task['id'], 'definition':definition})
        installed = gateway.ok('/api/plugins', {'action':'native.save', 'taskId':task['id'], 'definition':definition})
        assert gateway.ok('/api/plugins', {'action':'task.get', 'id':task['id']})['phase'] == 'installed'
        detail = gateway.action(action='detail', id=original)
        assert not detail.get('protected') and detail['references'][0]['blocking'] is False
        other = gateway.ok('/api/plugins', {'action':'task.create', 'requestId':'shared-active-device',
            'goal':'Another task', 'attachments':[alias]})
        detail = gateway.action(action='detail', id=alias)
        assert detail['protected'] and sorted(ref['blocking'] for ref in detail['references']) == [False, True]
        assert gateway.request('/api/library', {'action':'delete', 'id':original, 'confirm':True})[0] == 409
        gateway.ok('/api/plugins', {'action':'task.update', 'id':other['id'], 'phase':'failed'})
        assert not gateway.action(action='detail', id=original).get('protected')
        assert gateway.request('/api/library', {'action':'delete', 'id':original})[0] == 409
        gateway.age(original); gateway.age(alias)
        assert gateway.ok('/api/library')['storage']['expiredBytes'] == 0
        assert gateway.action(action='cleanup', confirm=True)['removed'] == 0
        assert gateway.ok('/api/uploads/'+original+'/content') == b'completed plugin creation reference'
        gateway.close(); gateway.start()
        detail = gateway.action(action='detail', id=original)
        assert not detail.get('protected') and len(detail['references']) == 2
        gateway.ok('/api/plugins', {'action':'task.update', 'id':task['id'], 'phase':'working'})
        assert gateway.action(action='detail', id=alias)['protected']
        assert gateway.request('/api/library', {'action':'delete', 'id':alias, 'confirm':True})[0] == 409
        gateway.ok('/api/plugins', {'action':'task.update', 'id':task['id'], 'phase':'installed', 'plugin':definition['id']})
        # A later conversation in the same task also holds the file while running.
        gateway.ok('/api/plugins', {'action':'task.update', 'id':task['id'], 'threadId':'fixture'})
        gateway.ok('/api/threads', {})
        gateway.ok('/api/threads/fixture/turns', {'text':'approval-reconnect'})
        assert gateway.action(action='detail', id=original)['protected']
        assert gateway.request('/api/library', {'action':'delete', 'id':original, 'confirm':True})[0] == 409
        gateway.close(); gateway.start()
        gateway.action(action='delete', id=alias, confirm=True)
        for ident in (original, alias):
            assert gateway.request('/api/uploads/'+ident+'/content')[0] == 404
        for owner in (task['id'], other['id']):
            saved = gateway.ok('/api/plugins', {'action':'task.get', 'id':owner})
            assert saved['references'][0]['deleted'] is True
            assert json.loads(Path(saved['workspace'],'task.json').read_text())['references'][0]['deleted'] is True
        gateway.ok('/api/plugins', {'action':'task.update', 'id':task['id'], 'phase':'working'})
        gateway.close(); gateway.start()
        assert not gateway.ok('/api/library')['migrationPending']
        assert gateway.ok('/api/library')['storage']['fileCount'] == 0
        listing = gateway.ok('/api/plugins')
        package = next(item for item in listing['plugins'] if item['id'] == definition['id'])
        assert package['installed'] and package['version'] == definition['version']
        persisted = json.loads((gateway.plugins / 'state.json').read_text())
        assert next(item for item in persisted['plugins'] if item['id'] == definition['id'])['packageHash'] == installed['packageHash']
        assert (Path(installed['directory'])/'gateway-plugin.json').is_file()
        print('PASS installed/failed task history permits confirmed deletion, shared active/reopened/running tasks block it and automatic cleanup preserves originals', flush=True)
        print('PASS deleted task reference markers survive restart without reimport, catalog errors or installed package changes', flush=True)
    finally:
        gateway.close()
        gateway.log.close()

with tempfile.TemporaryDirectory(prefix='gw-library-tamper-') as name:
    gateway = Gateway(Path(name))
    try:
        original = gateway.upload('original.txt', b'validate the cached digest target')
        outside_link = gateway.base / 'outside-hardlink'
        os.link(gateway.uploads / (original + '.data'), outside_link)
        duplicate = gateway.upload('duplicate.txt', b'validate the cached digest target')
        assert not (gateway.uploads / (duplicate + '.data')).is_symlink()
        assert gateway.request('/api/uploads/' + original + '/content')[0] == 404
        outside_link.unlink()
        assert gateway.ok('/api/uploads/' + original + '/content') == b'validate the cached digest target'
        ident = gateway.ok('/api/uploads', {'name': 'changed.txt', 'size': 2, 'mime': 'text/plain'})['id']
        gateway.ok('/api/uploads/' + ident + '/0', b'ok')
        with (gateway.uploads / (ident + '.part')).open('ab') as part:
            part.write(b'unexpected bytes')
        assert gateway.request('/api/uploads/' + ident + '/complete', {})[0] == 503
        assert not (gateway.uploads / (ident + '.data')).exists()
        gateway.ok('/api/uploads/' + ident + '/delete', {})
        print('PASS cached deduplication rejects hardlinked targets and completion rejects changed part sizes', flush=True)
    finally:
        gateway.close()
        gateway.log.close()

with tempfile.TemporaryDirectory(prefix='gw-library-recovery-') as name:
    gateway = Gateway(Path(name))
    try:
        original = gateway.upload('original.txt', b'keep through alias')
        alias = gateway.upload('alias.txt', b'keep through alias')
        gateway.ok('/api/uploads/' + original + '/delete', {})
        missing = gateway.upload('missing.txt', b'body will be missing')
        expired = gateway.upload('expired.txt', b'retain while index is incomplete')
        orphan = 'e' * 32
        orphan_data = gateway.uploads / (orphan + '.data')
        orphan_part = gateway.uploads / (orphan + '.part')
        unreadable = gateway.uploads / ('f' * 32 + '.json')
        gateway.close()
        (gateway.uploads / (missing + '.data')).unlink()
        gateway.age(expired)
        orphan_data.write_bytes(b'interrupted between committing payload and index')
        os.link(orphan_data, orphan_part)
        unreadable.write_text('{interrupted')

        gateway.start()
        assert gateway.ok('/api/uploads/' + alias + '/content') == b'keep through alias'
        assert orphan_data.exists() and not orphan_part.exists()
        preview = gateway.action(action='cleanup-preview', refresh=True)
        assert preview['storage']['cleanupBlocked'] and preview['storage']['expiredBytes'] == 0
        assert gateway.action(action='cleanup', confirm=True)['blocked']
        assert gateway.ok('/api/uploads/' + expired + '/content') == b'retain while index is incomplete'
        gateway.close()
        unreadable.unlink()
        gateway.start()
        assert gateway.ok('/api/uploads/' + alias + '/content') == b'keep through alias'
        assert not orphan_data.exists()
        assert gateway.request('/api/uploads/' + missing)[0] == 404
        assert gateway.request('/api/uploads/' + missing + '/content')[0] == 404
        assert gateway.request('/api/library', {'action':'touch', 'id':missing})[0] == 404
        preview = gateway.action(action='cleanup-preview', refresh=True)
        assert next(row for row in preview['files'] if row['id'] == missing)['available'] is False
        assert preview['storage']['invalidFiles'] == preview['storage']['unavailableFiles'] == 1
        assert not preview['storage']['cleanupBlocked']
        assert preview['storage']['usedBytes'] <= len(b'keep through alias') + len(b'retain while index is incomplete')
        assert not gateway.action(action='cleanup', confirm=True)['blocked']
        assert gateway.request('/api/uploads/' + expired + '/content')[0] == 404
        gateway.action(action='delete', id=missing, confirm=True)
        assert gateway.ok('/api/library')['storage']['invalidFiles'] == 0
        print('PASS interrupted payload reconciliation preserves aliases; unreadable index blocks cleanup and known missing originals are unavailable', flush=True)
    finally:
        gateway.close()
        gateway.log.close()

with tempfile.TemporaryDirectory(prefix='gw-library-legacy-') as name:
    gateway = Gateway(Path(name), legacy=True)
    try:
        library = gateway.ok('/api/library')
        assert not library['migrationPending'] and len(library['files']) == 2
        legacy = gateway.action(action='detail', id=gateway.legacy_id)
        assert legacy['legacyProtected'] and legacy['legacyUsageUnknown'] and legacy['kept']
        assert not legacy.get('protected') and not legacy['references']
        assert gateway.request('/api/library', {'action': 'delete', 'id': gateway.legacy_id})[0] == 409
        assert gateway.request('/api/uploads/' + gateway.legacy_id + '/delete', {})[0] == 409
        gateway.action(action='keep', id=gateway.legacy_id, kept=False)
        gateway.age(gateway.legacy_id)
        gateway.close(); gateway.start()
        assert not gateway.action(action='detail', id=gateway.legacy_id).get('protected')
        assert gateway.action(action='cleanup-preview')['storage']['expiredBytes'] == 0
        assert gateway.action(action='cleanup', confirm=True)['removed'] == 0
        assert gateway.ok('/api/uploads/' + gateway.legacy_id + '/content') == b'old chat file'
        task = gateway.ok('/api/plugins', {'action': 'task.get', 'id': gateway.legacy_task})
        material = task['references'][0]
        assert material['fileId'] and Path(material['path']).read_bytes() == b'legacy task document'
        assert gateway.ok('/api/uploads/' + material['fileId'] + '/content') == b'legacy task document'
        assert gateway.action(action='detail', id=material['fileId'])['references'][0]['owner'] == gateway.legacy_task
        assert not gateway.action(action='detail', id=material['fileId']).get('protected')
        assert hashlib.sha256(Path(material['path']).read_bytes()).hexdigest() == hashlib.sha256(b'legacy task document').hexdigest()
        print('PASS legacy metadata permits confirmed library deletion while draft deletion and automatic cleanup stay guarded; original copies preserved', flush=True)
        gateway.action(action='delete', id=material['fileId'], confirm=True)
        assert Path(material['path']).read_bytes() == b'legacy task document'
        gateway.close(); gateway.start()
        library = gateway.ok('/api/library')
        assert not library['migrationPending'] and len(library['files']) == 1
        assert gateway.ok('/api/plugins', {'action':'task.get', 'id':gateway.legacy_task})['references'][0]['deleted'] is True
        print('PASS confirmed deletion of imported completed-task material never resurrects the independent legacy copy', flush=True)
        alias = gateway.upload('legacy-alias.txt', b'old chat file')
        active = gateway.ok('/api/plugins', {'action':'task.create', 'requestId':'legacy-shared-active',
            'goal':'Private active task', 'attachments':[gateway.legacy_id]})
        detail = gateway.action(action='detail', id=alias)
        assert detail['legacyUsageUnknown'] and detail['protected'] and detail['copies'] == 2
        assert gateway.request('/api/library', {'action':'delete', 'id':alias, 'confirm':True})[0] == 409
        gateway.ok('/api/plugins', {'action':'task.update', 'id':active['id'], 'phase':'failed'})
        detail = gateway.action(action='detail', id=alias)
        assert detail['legacyUsageUnknown'] and not detail.get('protected')
        assert json.loads((gateway.uploads / (gateway.legacy_id+'.json')).read_text())['legacyProtected'] is True
        gateway.action(action='delete', id=alias, confirm=True)
        for ident in (gateway.legacy_id, alias):
            assert gateway.request('/api/uploads/'+ident+'/content')[0] == 404
        assert gateway.ok('/api/plugins', {'action':'task.get', 'id':active['id']})['references'][0]['deleted'] is True
        gateway.close(); gateway.start()
        library = gateway.ok('/api/library')
        assert not library['migrationPending'] and library['storage']['fileCount'] == 0 and library['storage']['invalidFiles'] == 0
        assert Path(material['path']).read_bytes() == b'legacy task document'
        print('PASS active references on shared legacy aliases still block deletion; finished references, explicit legacy flags and restart do not recreate a lock', flush=True)
    finally:
        gateway.close()
        gateway.log.close()

with tempfile.TemporaryDirectory(prefix='gw-library-read-error-') as name:
    base = Path(name)
    interposer = base / 'slow_fs.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-o', str(interposer),
                    str(ROOT / 'tests/slow_fs.c'), '-ldl', '-pthread'], check=True)
    gateway = Gateway(base)
    try:
        marker = base / 'read-error'
        gateway.close()
        gateway.env.update(LD_PRELOAD=str(interposer), GW_READDIR_ERROR_MARKER=str(marker))
        gateway.start()
        content = b'attachment shared with a live conversation'
        original = gateway.upload('original.txt', content)
        alias = gateway.upload('alias.txt', content)
        gateway.ok('/api/threads', {})
        gateway.ok('/api/threads/fixture/turns', {'text': 'use the alias', 'attachments': [alias]})
        gateway.ready()
        marker.touch()
        assert gateway.request('/api/uploads/' + original + '/delete', {})[0] == 503
        assert not marker.exists()
        assert gateway.ok('/api/uploads/' + original + '/content') == content
        assert gateway.ok('/api/uploads/' + alias + '/content') == content
        marker.touch()
        assert gateway.request('/api/library')[0] == 503
        assert not marker.exists()
        gateway.ok('/api/uploads/' + original + '/delete', {})
        assert gateway.ok('/api/uploads/' + alias + '/content') == content
        print('PASS directory read faults preserve referenced original bytes and reject partial library results', flush=True)

        original = gateway.upload('report.txt', b'normal contents')
        stored = gateway.uploads / (original + '.data')
        info = stored.stat()
        stored.write_bytes(b'damaged content')
        os.utime(stored, ns=(info.st_atime_ns, info.st_mtime_ns))
        repaired = gateway.upload('reuploaded.txt', b'normal contents')
        assert (gateway.uploads / (repaired + '.data')).is_file()
        assert not (gateway.uploads / (repaired + '.data')).is_symlink()
        assert gateway.ok('/api/uploads/' + repaired + '/content') == b'normal contents'
        print('PASS reupload stores correct bytes when the cached digest matches a damaged original', flush=True)
    finally:
        gateway.close()
        gateway.log.close()

with tempfile.TemporaryDirectory(prefix='gw-library-result-commit-') as name:
    gateway = Gateway(Path(name))
    route = '/api/threads/fixture/files'
    try:
        ident = gateway.upload('unpublished.txt', b'unpublished file')
        stage = gateway.uploads / 'results.tmp'
        stage.mkdir()
        assert gateway.request(route, {'id': ident})[0] == 503
        assert gateway.ok(route)['files'] == []
        assert not gateway.action(action='detail', id=ident).get('protected')
        stage.rmdir()
        # Older releases can leave a pin without a matching committed result.
        metadata = gateway.uploads / (ident + '.json')
        legacy = json.loads(metadata.read_text())
        legacy.update(pinned=True, references=[{'kind': 'result', 'owner': 'fixture'}])
        metadata.write_text(json.dumps(legacy))
        gateway.close()
        gateway.start()
        gateway.ok('/api/uploads/' + ident + '/delete', {})
        print('PASS failed publish and old orphan result pins do not protect an unpublished file after restart', flush=True)

        gateway.ok('/api/threads', {})
        result = gateway.upload('published.txt', b'published file')
        gateway.ok(route, {'id': result})
        assert gateway.action(action='detail', id=result)['references'][0]['kind'] == 'result'
        index = gateway.uploads / 'results.json'
        committed = json.loads(index.read_text())
        gateway.close()
        index.write_text('{corrupt')
        gateway.start()
        assert gateway.request('/api/uploads/' + result + '/delete', {})[0] == 503
        assert gateway.action(action='cleanup', confirm=True)['blocked']
        # Keep one real publication and fill the legacy catalog with missing metadata.
        index.write_text(json.dumps(committed + [{'id': f'{n:032x}', 'threadId': 'fixture'} for n in range(1023)]))
        assert [item['id'] for item in gateway.ok(route)['files']] == [result]
        assert gateway.request('/api/uploads/' + result + '/delete', {})[0] == 409
        unrelated = gateway.upload('other.txt', b'another conversation')
        gateway.ok('/api/threads/other/files', {'id': unrelated})
        assert len(json.loads(index.read_text())) == 2
        print('PASS a corrupt result catalog blocks deletion and stale entries release publication quota', flush=True)

        attachment = gateway.upload('attachment.txt', b'still available after conversation removal')
        gateway.ok('/api/threads/fixture/turns', {'text': 'bind attachment', 'attachments': [attachment]})
        gateway.ready()
        blocked_metadata = gateway.uploads / (attachment + '.meta')
        blocked_metadata.mkdir()
        assert gateway.request('/api/threads/fixture/delete', {'confirm': True})[0] == 503
        assert len(list(gateway.uploads.glob('deleted-thread-*'))) == 1
        assert gateway.action(action='detail', id=attachment)['protected']
        gateway.close()
        blocked_metadata.rmdir()
        gateway.start()
        assert gateway.ok(route)['files'] == []
        assert not list(gateway.uploads.glob('deleted-thread-*'))
        assert not gateway.action(action='detail', id=result).get('protected')
        assert not gateway.action(action='detail', id=attachment).get('protected')
        assert gateway.ok('/api/uploads/' + attachment + '/content') == b'still available after conversation removal'
        assert [entry['id'] for entry in json.loads(index.read_text())] == [unrelated]
        gateway.action(action='delete', id=result, confirm=True)
        print('PASS conversation cleanup resumes after restart and removes only the deleted conversation result rows', flush=True)

        held = gateway.upload('reserved-deletion.txt', b'recovered using the preallocated reserve')
        gateway.ok('/api/threads/fixture/turns', {'text': 'bind attachment again', 'attachments': [held]})
        gateway.ready()
        marker = gateway.uploads / ('deleted-thread-' + 'fixture'.encode().hex())
        marker.mkdir()
        blocked_metadata = gateway.uploads / (held + '.meta')
        blocked_metadata.mkdir()
        reserve = gateway.uploads / '.thread-delete-reserve'
        assert gateway.request('/api/threads/fixture/delete', {'confirm': True})[0] == 503
        assert b'fixture\0' in reserve.read_bytes() and gateway.action(action='detail', id=held)['protected']
        gateway.close()
        blocked_metadata.rmdir()
        gateway.start()
        assert not gateway.action(action='detail', id=held).get('protected')
        assert gateway.ok('/api/uploads/' + held + '/content') == b'recovered using the preallocated reserve'
        assert marker.is_dir() and not any(reserve.read_bytes())
        print('PASS preallocated deletion receipt survives restart without creating a marker file', flush=True)

        gateway.close()
        reserve.unlink()
        reserve.mkdir()
        marker.rmdir()
        gateway.start()
        held = gateway.upload('blocked-delete.txt', b'deletion must wait for durable storage')
        gateway.ok('/api/threads/fixture/turns', {'text': 'bind another attachment', 'attachments': [held]})
        gateway.ready()
        assert gateway.request('/api/threads/fixture/delete', {'confirm': True})[0] == 503
        assert not marker.exists() and gateway.action(action='detail', id=held)['protected']
        print('PASS unavailable receipt reserve prevents sending a conversation deletion', flush=True)
    finally:
        gateway.close()
        gateway.log.close()
