"""Gateway apps (docs/95) through the real C HTTP server: baseline and discovery, registration checks,
read-only app credentials, service control, log redaction, file preview, export, credential rotation,
persistence and delete. Fake systemctl/journalctl, a fake /proc tree and temporary directories only."""
import gzip, http.client, io, json, os, shlex, socket, stat, subprocess, tarfile, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOKEN = 'apps-fixture-master-token'

def tcp_line(n, port, inode, local='00000000'):
    return '%4d: %s:%04X 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 %d 1 0000000000000000 100 0 0 10 0\n' % (n, local, port, inode)

class Gateway:
    def __init__(self, tmp, env):
        self.tmp, self.env = tmp, env
    def start(self):
        with socket.socket() as s:
            s.bind(('127.0.0.1', 0)); self.port = s.getsockname()[1]
        self.log = (self.tmp / 'log').open('a+')
        self.proc = subprocess.Popen([str(ROOT / 'tests/event_fixture'), str(self.port), str(ROOT / 'tests/fake_codex.py'), str(self.tmp)],
                                     env=dict(self.env, FAKE_STATE=str(self.tmp / 'boots')), stdout=self.log, stderr=self.log)
        until = time.monotonic() + 8
        while True:
            try:
                code, status = self.request('/api/status')
                if code == 200: break
            except OSError: pass
            assert self.proc.poll() is None and time.monotonic() < until, (self.tmp / 'log').read_text()[-2000:]
            time.sleep(.05)
    def stop(self):
        self.proc.terminate(); self.proc.wait(10); self.log.close()
    def request(self, path, body=None, token=TOKEN, setup=True, raw=False):
        conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=30)
        try:
            headers = {'X-GW-Token': token} if token else {}
            if setup and body is not None: headers['X-GW-Setup'] = '1'
            conn.request('POST' if body is not None else 'GET', path, json.dumps(body).encode() if body is not None else None, headers)
            r = conn.getresponse(); data = r.read()
            if raw: return r.status, data
            return r.status, json.loads(data) if 'json' in r.getheader('Content-Type', '') else data
        finally: conn.close()
    def act(self, body, expect=200, **kw):
        code, data = self.request('/api/apps', body, **kw)
        assert code == expect, (body.get('action'), code, data)
        return data

def run():
    with tempfile.TemporaryDirectory(prefix='gw-apps-test-') as t:
        tmp = Path(t)
        units, proc, cron, home, roots = tmp / 'units', tmp / 'proc', tmp / 'cron.d', tmp / 'apps-home', tmp / 'root'
        for d in (units, units / 'multi-user.target.wants', proc / 'net', cron, roots, tmp / 'etc', tmp / 'bin', tmp / 'lib-units'): d.mkdir(parents=True)
        # A system service (baseline) and a program Codex deployed before the feature existed (found, not baseline).
        (units / 'sshd.service').write_text('[Service]\nExecStart=/usr/sbin/sshd -D\n')
        app_dir = roots / 'legacy'; (app_dir / 'data').mkdir(parents=True); (app_dir / '__pycache__').mkdir(); (app_dir / 'static').mkdir()
        (app_dir / 'server.py').write_text('print("dashboard")\nTOKEN = "%s"\n' % TOKEN)
        (app_dir / 'static/index.html').write_text('<h1>legacy</h1>')
        (app_dir / 'data/samples.csv').write_text('t,v\n1,2\n')
        (app_dir / '__pycache__/server.cpython-38.pyc').write_bytes(b'\x00cache')
        binary_contents = os.urandom(160 * 1024)
        (app_dir / 'blob.bin').write_bytes(binary_contents)
        os.symlink('/etc/hostname', app_dir / 'link-out')
        env_file = tmp / 'etc/legacy.env'; env_file.write_text('GW_TOKEN=%s\nLEGACY_MODE=1\n' % TOKEN); env_file.chmod(0o600)
        (units / 'legacy.service').write_text('[Unit]\nDescription=Legacy dashboard\n[Service]\nWorkingDirectory=%s\nEnvironmentFile=%s\n'
                                              'ExecStart=/usr/bin/python3 %s/server.py\n' % (app_dir, env_file, app_dir))
        os.symlink('../legacy.service', units / 'multi-user.target.wants/legacy.service')
        (cron / 'legacy').write_text('# sync\nSHELL=/bin/sh\n*/5 * * * * root %s/sync.sh\n0 3 * * * root /usr/sbin/logrotate /etc/logrotate.conf\n' % app_dir)
        # Fake /proc: sshd on 22 (baseline), the legacy service on 8090 (LAN), a tool in an ssh session on 18160
        # (loopback) and a program Codex started with nohup inside gw-agent.service on 9000.
        procs = {100: ('sshd.service', '/usr/sbin/sshd', 22, 1001, '00000000'), 4242: ('legacy.service', '/usr/bin/python3', 8090, 1002, '00000000'),
                 4343: ('session-3.scope', str(roots / 'tool/run'), 18160, 1003, '0100007F'), 4444: ('gw-agent.service', '/usr/bin/python3', 9000, 1004, '00000000')}
        tcp = ['  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n']
        for i, (pid, (unit, exe, port, inode, local)) in enumerate(procs.items()):
            p = proc / str(pid); (p / 'fd').mkdir(parents=True)
            os.symlink('socket:[%d]' % inode, p / 'fd/3')
            os.symlink(exe, p / 'exe')
            (p / 'cgroup').write_text('1:name=systemd:/system.slice/%s\n0::/system.slice/%s\n' % (unit, unit))
            (p / 'cmdline').write_bytes(('/usr/sbin/sshd\0-D\0' if pid == 100 else '%s\0%s/app.py\0' % (exe, roots / 'x')).encode())
            tcp.append(tcp_line(i, port, inode, local))
        (proc / 'net/tcp').write_text(''.join(tcp)); (proc / 'net/tcp6').write_text(tcp[0])
        fake = ROOT / 'tests/fake_systemctl.py'; fake.chmod(0o755)
        journal = tmp / 'bin/fake_journalctl'; os.symlink(fake, journal)
        tools = {n: tmp / 'bin' / ('fake_' + n) for n in ('useradd', 'userdel', 'chown')}
        for link in tools.values(): os.symlink(fake, link)
        sysstate = tmp / 'systemctl.json'
        sysstate.write_text(json.dumps({'units': {'legacy.service': {'active': 'active', 'file': 'enabled', 'pid': 4242, 'port': 8090, 'inode': 1002},
                                                  'sshd.service': {'active': 'active', 'file': 'enabled'}}, 'proc': str(proc), 'leak': ''}))
        def calls(): return json.loads(sysstate.read_text())['calls']
        def refuse(verb=None):
            state = json.loads(sysstate.read_text())
            if verb: state['fail_before'] = verb
            else: state.pop('fail_before', None)
            sysstate.write_text(json.dumps(state))
        auth_file = tmp / 'etc/gateway-auth.env'
        auth_contents = 'GW_TOKEN=' + TOKEN + '\n'
        auth_file.write_text(auth_contents); auth_file.chmod(0o600)
        env = dict(os.environ, GW_TOKEN=TOKEN, GW_AUTH_FILE=str(auth_file), GW_APPS_HOME=str(home), GW_APPS_UNIT_DIR=str(units), GW_APPS_PROC=str(proc),
                   GW_APPS_CRON_DIR=str(cron), GW_APPS_CRONTAB=str(tmp / 'crontab'), GW_SYSTEMCTL=str(fake), GW_JOURNALCTL=str(journal),
                   GW_USERADD=str(tools['useradd']), GW_USERDEL=str(tools['userdel']), GW_CHOWN=str(tools['chown']),
                   GW_APPS_ROOTS=str(roots), GW_APPS_USER_ROOTS=str(roots), GW_APPS_SYSTEM_UNITS=str(tmp / 'lib-units'),
                   FAKE_SYSTEMCTL_STATE=str(sysstate), GW_HISTORY_HOME='', GW_UPLOAD_DIR=str(tmp / 'uploads'))
        env.pop('GW_HISTORY_DIR', None); env.pop('GW_PLUGIN_HOME', None)
        interposer = tmp / 'slow_fs.so'
        subprocess.run(['cc', '-shared', '-fPIC', '-o', str(interposer), str(ROOT / 'tests/slow_fs.c'),
                        '-ldl', '-pthread'], check=True)
        env.update(LD_PRELOAD=str(interposer), GW_TEST_APP_STORAGE=str(home))
        gw = Gateway(tmp, env); gw.start()
        try:
            baseline = json.loads((home / 'baseline.json').read_text())
            assert baseline['units'] == ['sshd.service'], baseline
            assert [p['port'] for p in baseline['ports']] == [22], baseline
            assert len(baseline['cron']) == 1, baseline   # logrotate is the system's, the sync script is not
            listed = gw.act({'action': 'scan'})
            found = {c['key']: c for c in listed['discovered']}
            legacy = found['unit:legacy.service']
            assert legacy['kind'] == 'service' and legacy['fullToken'] and legacy['enabled'] and legacy['ports'] == [{'port': 8090, 'lan': True}], legacy
            assert legacy['environmentFiles'] == [str(env_file)]
            tool = found['port:18160:%s' % (roots / 'tool/run')]
            assert tool['kind'] == 'process' and tool['lan'] is False and tool['scope'] == 'session-3.scope', tool
            assert found['port:9000:/usr/bin/python3']['kind'] == 'temporary'
            assert [c['kind'] for c in listed['discovered']].count('cron') == 1 and not any(c.get('port') == 22 for c in listed['discovered'])
            assert listed['apps'] == []
            # Only the master credential may manage apps; the page needs the setup header for changes.
            assert gw.request('/api/apps', token='wrong')[0] == 401
            assert gw.request('/api/apps', {'action': 'list'}, setup=False)[0] == 403
            # Registration checks.
            prefill = gw.act({'action': 'adopt', 'key': 'unit:legacy.service'})
            assert prefill['dir'] == str(app_dir) and prefill['units'] == ['legacy.service'] and prefill['port'] == 8090 and prefill['extraFiles'] == [str(env_file)], prefill
            assert gw.act({'action': 'adopt', 'key': tool['key']}, 409)
            base = dict(prefill, action='register', source='page', name='Legacy dashboard', data=['data'])
            for change, code in [({'dir': '/etc'}, 400), ({'dir': str(roots)}, 400), ({'dir': str(app_dir) + '/'}, 400), ({'units': ['sshd.service']}, 400),
                                 ({'units': ['missing.service']}, 400), ({'units': ['bad name.service']}, 400), ({'port': 8091}, 409), ({'port': 80}, 400),
                                 ({'extraFiles': ['/etc/passwd']}, 400), ({'data': ['../x']}, 400), ({'name': ''}, 400), ({'thread': 'not a thread!'}, 400)]:
                gw.act(dict(base, **change), code)
            os.symlink(app_dir, roots / 'alias')
            gw.act(dict(base, dir=str(roots / 'alias')), 400)
            reg = gw.act(base)
            app = reg['app']; app_id = app['id']
            assert app['state'] == 'running' and app['listening'] and app['lan'] and app['enabled'] and app['stats']['fullToken'], app
            assert app['extraFiles'] == [str(env_file)] and app['data'] == ['data'] and app['source'] == 'page'
            cred = Path(reg['credentialPath'])
            assert stat.S_IMODE(cred.stat().st_mode) == 0o600 and stat.S_IMODE(cred.parent.stat().st_mode) == 0o700
            fields = dict(l.split('=', 1) for l in cred.read_text().splitlines() if '=' in l and not l.startswith('#'))
            app_token = fields['GW_TOKEN']
            assert app_token.startswith('gwa_') and len(app_token) == 68 and fields['GW_AGENT_URL'].startswith('http://127.0.0.1:')
            assert app_token not in (home / 'apps.json').read_text() and 'tokenSha256' not in json.dumps(reg)
            gw.act(dict(base, name='Again'), 409)
            listed = gw.act({'action': 'list'})
            assert [a['id'] for a in listed['apps']] == [app_id] and 'unit:legacy.service' not in {c['key'] for c in listed['discovered']}
            # The app credential reads device data and history only.
            for path, body, ok in [('/api/history/status', None, True), ('/api/history/datasets', None, True),
                                   ('/api/plugins', {'action': 'variables'}, True), ('/api/plugins', {'action': 'list'}, False),
                                   ('/api/plugins', {'action': 'instance.stop', 'id': 'x'}, False), ('/api/threads', None, False),
                                   ('/api/status', None, False), ('/api/apps', None, False), ('/api/apps', {'action': 'list'}, False),
                                   ('/api/settings', None, False), ('/api/history/exports', {'datasetId': 'x'}, False),
                                   ('/api/history/manage', {'action': 'stop'}, False), ('/api/threads/a/turns', {'text': 'hi'}, False),
                                   ('/api/events/ticket', {}, False),
                                   ('/api/plugins/mcp', {'jsonrpc': '2.0'}, False)]:
                code, data = gw.request(path, body, token=app_token)
                assert (code not in (401, 403)) if ok else code == 403, (path, body, code, data)
            assert gw.request('/api/events?token=' + app_token, token=None)[0] == 401
            assert gw.request('/api/threads')[0] == 200   # the master credential is unchanged
            # Service control goes through systemctl with the app's units only.
            out = gw.act({'action': 'stop', 'id': app_id})
            assert out['app']['state'] == 'stopped' and ['fake_systemctl.py', 'stop', '--', 'legacy.service'] in calls(), calls()[-3:]
            out = gw.act({'action': 'start', 'id': app_id})
            assert out['app']['state'] == 'running' and out['app']['listening']
            gw.act({'action': 'stop', 'id': app_id}); st = json.loads(sysstate.read_text()); st['units']['legacy.service']['active'] = 'active'; sysstate.write_text(json.dumps(st))
            assert gw.act({'action': 'detail', 'id': app_id})['state'] == 'no-port'   # running, but not listening
            gw.act({'action': 'start', 'id': app_id})
            gw.act({'action': 'disable', 'id': app_id})
            assert ['fake_systemctl.py', 'disable', '--no-reload', '--', 'legacy.service'] in calls() and ['fake_systemctl.py', 'daemon-reload'] in calls()
            gw.act({'action': 'enable', 'id': app_id})
            st = json.loads(sysstate.read_text()); st['fail'] = 'restart'; sysstate.write_text(json.dumps(st))
            code, data = gw.request('/api/apps', {'action': 'restart', 'id': app_id})
            assert code == 502 and 'Access denied' in data['error'], (code, data)
            st = json.loads(sysstate.read_text()); st.pop('fail'); st['leak'] = TOKEN + ' and ' + app_token; sysstate.write_text(json.dumps(st))
            logs = gw.act({'action': 'logs', 'id': app_id})
            assert 'started on 8090' in logs['text'] and TOKEN not in logs['text'] and app_token not in logs['text'] and 'gwa_****' in logs['text'], logs
            # Read-only previews inside the directory, without links or binaries; secrets are masked.
            f = gw.act({'action': 'file', 'id': app_id, 'path': 'server.py'})
            assert 'dashboard' in f['text'] and TOKEN not in f['text']
            for path, code in [('../legacy.env', 400), ('/etc/hostname', 400), ('link-out', 404), ('blob.bin', 415), ('static', 404), ('nope.txt', 404)]:
                gw.act({'action': 'file', 'id': app_id, 'path': path}, code)
            detail = gw.act({'action': 'detail', 'id': app_id})
            paths = {e['path']: e['type'] for e in detail['files']}
            assert paths['static/index.html'] == 'file' and paths['link-out'] == 'link' and paths['data'] == 'dir', paths
            assert gw.request('/api/apps/' + app_id)[1]['id'] == app_id
            # Export: directory without data and caches, the unit, the environment file without GW_TOKEN; no credentials.
            code, blob = gw.request('/api/apps/%s/package' % app_id, raw=True)
            assert code == 409, (code, blob[:200])
            (app_dir / 'server.py').write_text('print("dashboard")\n')
            env_file.write_text('LEGACY_MODE=1\n')
            code, blob = gw.request('/api/apps/%s/package' % app_id, raw=True)
            assert code == 200 and len(blob) > 64 * 1024, (code, blob[:200])
            names, contents = [], {}
            with tarfile.open(fileobj=io.BytesIO(blob), mode='r:gz') as tar:
                for m in tar.getmembers():
                    names.append(m.name)
                    if m.isfile(): contents[m.name] = tar.extractfile(m).read()
            assert 'app.json' in names and 'files/server.py' in names and 'files/static/index.html' in names and 'units/legacy.service' in names, names
            assert not any('data/' in n or '__pycache__' in n for n in names), names
            assert 'files/link-out' in names
            assert contents['files/blob.bin'] == binary_contents and not list(home.glob('export-*'))
            extra = contents['extra' + str(env_file)].decode()
            assert 'LEGACY_MODE=1' in extra and 'GW_TOKEN' not in extra
            (app_dir / 'server.py').write_text('print("dashboard")\nTOKEN = "%s"\n' % TOKEN)
            assert not any(app_token.encode() in v for v in contents.values()) and b'tokenSha256' not in contents['app.json']
            assert json.loads(contents['app.json'])['format'] == 'gw-app-export-1'
            assert gw.request('/api/apps/%s/package' % ('0' * 32))[0] == 404 and gw.request('/api/apps/bad/package')[0] == 404
            (app_dir / 'server.py').write_text('print("dashboard")\n')
            large = app_dir / 'large.bin'
            payload = bytearray(4 * 1024 * 1024 + 257)
            large.write_bytes(payload)
            package = '/api/apps/%s/package' % app_id
            code, blob = gw.request(package, raw=True); assert code == 200
            with tarfile.open(fileobj=io.BytesIO(blob), mode='r:gz') as tar:
                offset = tar.getmember('files/large.bin').offset_data
            begin = (65534 - offset) % 65536
            payload[begin:begin + len(TOKEN)] = TOKEN.encode()
            large.write_bytes(payload)
            assert gw.request(package, raw=True)[0] == 409
            payload[begin:begin + len(app_token)] = app_token.encode()
            large.write_bytes(payload)
            assert gw.request(package, raw=True)[0] == 409
            payload[begin:begin + len(app_token)] = b'gwa_' + b'0' * 64
            large.write_bytes(payload)
            assert gw.request(package, raw=True)[0] == 200
            large.unlink()
            sensitive_link = app_dir / 'metadata-link'
            sensitive_link.symlink_to(TOKEN)
            assert gw.request(package, raw=True)[0] == 409
            sensitive_link.unlink()
            saved = env_file.read_bytes()
            env_file.write_bytes(b'A' * (1024 * 1024 + 1))
            assert gw.request(package, raw=True)[0] == 503
            env_file.write_bytes(saved)
            (app_dir / 'server.py').write_text('print("dashboard")\nTOKEN = "%s"\n' % TOKEN)
            print('PASS complete app export rejects secrets in oversized files across read boundaries and link metadata, and fails closed on unreadable content', flush=True)
            for alias in (auth_file, tmp / 'etc/auth-alias', tmp / 'etc-alias/gateway-auth.env'):
                if alias.name == 'auth-alias': os.link(auth_file, alias)
                if alias.parent.name == 'etc-alias': alias.parent.symlink_to(auth_file.parent)
                gw.act({'action': 'update', 'id': app_id, 'extraFiles': [str(alias)]}, 400)
            assert auth_file.read_text() == auth_contents
            # Discovered programs can be ignored and restored.
            listed = gw.act({'action': 'ignore', 'key': tool['key']})
            assert {c['key']: c['ignored'] for c in listed['discovered']}[tool['key']] is True
            assert tool['key'] in json.loads((home / 'ignored.json').read_text())['items']
            listed = gw.act({'action': 'unignore', 'key': tool['key']})
            assert {c['key']: c['ignored'] for c in listed['discovered']}[tool['key']] is False
            gw.act({'action': 'ignore', 'key': 'rm -rf'}, 400)
            # An ignored program that is gone leaves the ignore list at the next check (no leftovers).
            gw.act({'action': 'ignore', 'key': tool['key']})
            lines = (proc / 'net/tcp').read_text().splitlines(True)
            (proc / 'net/tcp').write_text(''.join(l for l in lines if ':%04X ' % 18160 not in l))
            listed = gw.act({'action': 'scan'})
            assert tool['key'] not in {c['key'] for c in listed['discovered']}
            assert tool['key'] not in json.loads((home / 'ignored.json').read_text())['items']
            # The CLI Codex uses: list, a refused registration with a readable reason, update.
            cli_env = dict(env, GW_AGENT_URL='http://127.0.0.1:%d' % gw.port)
            r = subprocess.run([str(ROOT / 'gw-agent'), '--app', 'list'], env=cli_env, capture_output=True, text=True, timeout=30)
            assert r.returncode == 0 and app_id in r.stdout and TOKEN not in r.stdout + r.stderr, (r.returncode, r.stderr)
            r = subprocess.run([str(ROOT / 'gw-agent'), '--app', 'register', '--name', 'X', '--dir', str(app_dir), '--service', 'legacy.service'],
                               env=cli_env, capture_output=True, text=True, timeout=30)
            assert r.returncode == 1 and 'HTTP 409' in r.stderr and app_id in r.stderr, r.stderr
            r = subprocess.run([str(ROOT / 'gw-agent'), '--app', 'update', app_id, '--description', 'Eight channels'], env=cli_env, capture_output=True, text=True, timeout=30)
            assert r.returncode == 0 and json.loads(r.stdout)['app']['description'] == 'Eight channels', r.stderr
            assert subprocess.run([str(ROOT / 'gw-agent'), '--app', 'bogus'], env=cli_env, capture_output=True, timeout=30).returncode == 2
            r = subprocess.run([str(ROOT / 'gw-agent'), '--app', 'list'], env=dict(cli_env, GW_AGENT_URL='http://example.com'), capture_output=True, timeout=30)
            assert r.returncode == 2
            # No service receives the replacement until its recovery state is durable.
            rotation = {'action': 'credential', 'id': app_id}
            staged = cred.with_name('credential.next')
            original_credential = cred.read_bytes()
            for target in (staged, home / 'apps.json'):
                fault = Path(str(target) + '.fail-sync')
                fault.touch()
                before = len(calls())
                gw.act(rotation, 503)
                assert not fault.exists() and cred.read_bytes() == original_credential
                assert ['fake_systemctl.py', 'restart', '--', 'legacy.service'] not in calls()[before:]
                gw.stop(); gw.start()
                assert gw.request('/api/history/status', token=app_token)[0] == 200
            install_fault = Path(str(cred) + '.fail-sync')
            install_fault.touch()
            gw.act(rotation, 503)
            assert not install_fault.exists() and staged.exists()
            staged_contents = staged.read_bytes()
            gw.stop(); gw.start()
            assert gw.act({'action': 'detail', 'id': app_id})['credential']['rotationPending']
            # The old credential survives a failed restart, including a gateway restart before retrying.
            refuse('restart')
            before_pid = json.loads(sysstate.read_text())['units']['legacy.service']['pid']
            gw.act({'action': 'credential', 'id': app_id}, 502)
            staged_token = next(l.split('=', 1)[1] for l in cred.read_text().splitlines() if l.startswith('GW_TOKEN='))
            assert staged_token != app_token and json.loads(sysstate.read_text())['units']['legacy.service']['pid'] == before_pid
            assert cred.read_bytes() == staged_contents
            gw.stop(); gw.start()
            assert gw.act({'action': 'detail', 'id': app_id})['credential']['rotationPending']
            for token in (app_token, staged_token):
                assert gw.request('/api/history/status', token=token)[0] not in (401, 403)
            # Both digests are valid during recovery, including the one no longer on disk.
            program = app_dir / 'server.py'
            saved_program = program.read_bytes()
            try:
                program.write_text('print("dashboard")\n')
                assert gw.request(package, raw=True)[0] == 200
                for token in (app_token, staged_token):
                    program.write_bytes(token.encode())
                    assert gw.request(package, raw=True)[0] == 409
            finally:
                program.write_bytes(saved_program)
            refuse()
            skip = home / 'apps.json.skip-sync'
            fault = home / 'apps.json.fail-sync'
            skip.touch(); fault.touch()
            gw.act(rotation, 503)
            assert not skip.exists() and not fault.exists() and staged.read_bytes() == staged_contents
            gw.stop(); gw.start()
            assert gw.act({'action': 'detail', 'id': app_id})['credential']['rotationPending']
            assert gw.request('/api/history/status', token=app_token)[0] == 200
            before = len(calls())
            assert gw.act({'action': 'credential', 'id': app_id})['restarted'] == 1
            assert ['fake_systemctl.py', 'restart', '--', 'legacy.service'] in calls()[before:]
            new_token = dict(l.split('=', 1) for l in cred.read_text().splitlines() if '=' in l and not l.startswith('#'))['GW_TOKEN']
            assert new_token == staged_token and gw.request('/api/history/status', token=app_token)[0] == 401
            assert not gw.act({'action': 'detail', 'id': app_id})['credential']['rotationPending']
            assert gw.request('/api/history/status', token=new_token)[0] not in (401, 403)
            print('PASS app export checks both rotation credentials; directory sync failures recover across restart', flush=True)
            # May the page be embedded (docs/96 §2)? One GET on 127.0.0.1, headers only, cached per port and entry.
            import http.server, threading
            def serve(headers):
                class H(http.server.BaseHTTPRequestHandler):   # GET only: HEAD gets a bare 501, as with the TP1608 dashboard
                    def do_GET(self):
                        self.send_response(200)
                        for k, v in headers: self.send_header(k, v)
                        self.end_headers()
                    def log_message(self, *a): pass
                s = http.server.HTTPServer(('127.0.0.1', 0), H); threading.Thread(target=s.serve_forever, daemon=True).start(); return s
            assert gw.act({'action': 'detail', 'id': app_id})['embed'] in ('unknown', 'yes')   # 8090 itself: nothing real behind it here
            servers = []
            for i, (headers, expected) in enumerate([([], 'yes'), ([('X-Frame-Options', 'SAMEORIGIN')], 'frame-options'),
                                                     ([('Content-Security-Policy', "default-src 'self'; frame-ancestors 'self'")], 'csp'),
                                                     ([('Content-Security-Policy', 'frame-ancestors *')], 'yes'), ([('Content-Security-Policy', "default-src 'self'")], 'yes'),
                                                     # what the apps instructions ask for: the gateway page (its port, any host) may embed
                                                     ([('Content-Security-Policy', "default-src 'self'; frame-ancestors 'self' http://*:%d" % gw.port)], 'yes'),
                                                     ([('Content-Security-Policy', "frame-ancestors http://192.0.2.7:%d/" % gw.port)], 'yes'),
                                                     ([('Content-Security-Policy', "frame-ancestors 'self' http://*:%d" % (gw.port + 1))], 'csp')]):
                s = serve(headers); servers.append(s); port = s.server_address[1]
                with (proc / 'net/tcp').open('a') as fp: fp.write(tcp_line(30 + i, port, 3000 + i))
                gw.act({'action': 'update', 'id': app_id, 'port': port})
                assert 'embed' not in gw.request('/api/apps')[1]['apps'][0], 'the list does not probe an unchecked entry'
                assert gw.act({'action': 'detail', 'id': app_id})['embed'] == expected, (headers, expected)
                assert gw.request('/api/apps')[1]['apps'][0]['embed'] == expected
            servers[-1].shutdown(); servers[-1].server_close()
            assert gw.act({'action': 'detail', 'id': app_id})['embed'] == expected == 'csp', 'answered within 5 minutes: cached'
            gw.act({'action': 'restart', 'id': app_id})   # a change of the app asks again (found live: stale for 5 minutes after a fix)
            assert gw.act({'action': 'detail', 'id': app_id})['embed'] == 'unknown', 'nothing answers on that port any more'
            for s in servers[:-1]: s.shutdown(); s.server_close()
            gw.act({'action': 'update', 'id': app_id, 'port': 8090})
            # Phase 2: attaching the app to a message saves a version first and hands Codex what it needs, never a secret.
            fixture_state = tmp / 'boots'
            assert gw.request('/api/threads/fixture/turns', {'text': 'x', 'resources': [{'kind': 'app', 'id': '0' * 32}]})[0] == 404
            assert gw.request('/api/threads/fixture/turns', {'text': 'x', 'resources': [{'kind': 'app', 'id': app_id}] * 3})[0] == 400
            original = (app_dir / 'server.py').read_text()
            (app_dir / 'venv/bin').mkdir(parents=True)
            os.symlink('/usr/bin/python3', app_dir / 'venv/bin/python')
            long_file = app_dir / ('a' * 150) / ('b' * 150) / 'payload'
            long_file.parent.mkdir(parents=True); long_file.write_text('long path')
            owned = app_dir / 'owned'; owned.write_text('owned')
            owner_uid = 65534 if os.geteuid() == 0 else os.geteuid()
            if os.geteuid() == 0: os.chown(owned, owner_uid, 65534)
            code, data = gw.request('/api/threads/fixture/turns', {'text': 'delay 1.5 turn-a', 'resources': [{'kind': 'app', 'id': app_id}]})
            assert code == 200, (code, data)
            versions = gw.act({'action': 'versions', 'id': app_id})['versions']
            assert [(v['seq'], v['kind'], v.get('thread')) for v in versions] == [(1, 'turn', 'fixture')], versions
            assert json.loads((home / 'apps.json').read_text())['apps'][0]['pending'][0]['seq'] == 1
            sent = json.loads(Path(str(fixture_state) + '.apps-input.json').read_text())
            block = next(x['text'] for x in sent if x['text'].startswith('[GW-AGENT gateway apps v1]'))
            ctx = json.loads(block.split('\n', 1)[1])['apps'][0]
            assert ctx['id'] == app_id and ctx['savedVersion'] == 1 and ctx['credentialFile'] == str(cred) and 'server.py' in ctx['files'] and ctx['units'] == ['legacy.service']
            assert TOKEN not in block and new_token not in block and 'GW_TOKEN' in json.loads(block.split('\n', 1)[1])['instructions']
            # What Codex changes in that turn becomes a record once the turn ends; data subdirectories are not part of it.
            (app_dir / 'server.py').write_text(original + '# changed by the turn\n'); (app_dir / 'new.txt').write_text('new')
            (app_dir / 'static/index.html').unlink(); (app_dir / 'data/samples.csv').write_text('t,v\n9,9\n')
            until = time.monotonic() + 15
            while not gw.act({'action': 'versions', 'id': app_id})['changes']:
                assert time.monotonic() < until, 'no change record'; time.sleep(.2)
            record = gw.act({'action': 'versions', 'id': app_id})['changes'][0]
            assert (record['seq'], record['kind'], record['thread']) == (1, 'turn', 'fixture') and record['added'] == ['new.txt'] and record['modified'] == ['server.py'] and record['removed'] == ['static/index.html'], record
            assert record['state'] == 'running' and record['listening'], record
            # The record knows its turn, and the conversation gets one card under that turn (docs/96).
            assert record['turnId'] == 'turn-a', record
            gw.act({'action': 'turn-cards', 'thread': 'bad thread!'}, 400)
            assert gw.request('/api/apps/turn-cards/fixture')[1]['cards'] == gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards']   # the page reads them with GET
            assert gw.request('/api/apps/turn-cards/bad%22thread')[0] == 400 and gw.request('/api/apps/turn-cards/' + 'x' * 80)[0] == 400
            assert gw.request('/api/apps/turn-cards/fixture', token=new_token)[0] == 403   # app credentials never see conversations
            assert gw.act({'action': 'turn-cards', 'thread': 'other-thread'})['cards'] == []
            cards = gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards']
            assert len(cards) == 1, cards
            c = cards[0]
            assert (c['appId'], c['name'], c['turnId'], c['kind'], c['seq']) == (app_id, 'Legacy dashboard', 'turn-a', 'turn', 1), c
            assert (c['added'], c['addedCount'], c['modifiedCount'], c['removedCount']) == (['new.txt'], 1, 1, 1), c
            assert c['canUndo'] and not c['undone'] and not c['deleted'] and c['state'] == 'running' and c['port'] == 8090 and c['lan'], c
            assert json.loads((home / 'apps.json').read_text())['apps'][0]['pending'] == []
            # A turn without changes leaves no record and no version.
            gw.request('/api/threads/fixture/turns', {'text': 'quiet', 'resources': [{'kind': 'app', 'id': app_id}]})
            until = time.monotonic() + 15
            while json.loads((home / 'apps.json').read_text())['apps'][0]['pending']:
                assert time.monotonic() < until; time.sleep(.2)
            v = gw.act({'action': 'versions', 'id': app_id})
            assert [x['seq'] for x in v['versions']] == [1] and len(v['changes']) == 1, v
            # Rollback restores the files (data stays as it is now), saves the state it replaces, restarts what ran.
            before = len(calls())
            out = gw.act({'action': 'rollback', 'id': app_id, 'seq': 1})
            assert (app_dir / 'server.py').read_text() == original and not (app_dir / 'new.txt').exists() and (app_dir / 'static/index.html').read_text() == '<h1>legacy</h1>'
            assert (app_dir / 'data/samples.csv').read_text() == 't,v\n9,9\n' and Path('/etc/hostname').exists()
            assert os.readlink(app_dir / 'venv/bin/python') == '/usr/bin/python3'
            assert long_file.read_text() == 'long path' and owned.stat().st_uid == owner_uid
            metadata_path = home / app_id / 'versions/1.json'
            metadata = metadata_path.read_text(); old = json.loads(metadata); old['format'] = 1
            metadata_path.write_text(json.dumps(old))
            before_calls = len(calls())
            assert not gw.act({'action': 'versions', 'id': app_id})['versions'][0]['restorable']
            gw.act({'action': 'rollback', 'id': app_id, 'seq': 1}, 409)
            assert not any(c[1] == 'stop' for c in calls()[before_calls:])
            metadata_path.write_text(metadata)
            archive_path = home / app_id / 'versions/1.tar.gz'
            archive = archive_path.read_bytes(); archive_path.write_bytes(archive[:-20])
            gw.act({'action': 'rollback', 'id': app_id, 'seq': 1}, 422)
            assert long_file.read_text() == 'long path' and owned.stat().st_uid == owner_uid
            archive_path.write_bytes(archive)
            verbs = [c[1] for c in calls()[before:]]
            assert verbs.index('stop') < verbs.index('daemon-reload') < verbs.index('start'), verbs
            v = gw.act({'action': 'versions', 'id': app_id})
            assert [(x['seq'], x['kind']) for x in v['versions']] == [(1, 'turn'), (3, 'before-rollback')] and v['changes'][0]['kind'] == 'rollback' and v['changes'][0]['to'] == 1, v
            assert out['savedVersion'] == 3 and out['app']['state'] == 'running'
            c = gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards'][0]
            assert c['undone'] and not c['canUndo'], c   # undone; only the latest change can be undone from its card
            gw.act({'action': 'rollback', 'id': app_id, 'seq': 3})   # and back again
            assert not gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards'][0]['undone']
            assert (app_dir / 'new.txt').read_text() == 'new' and not (app_dir / 'static/index.html').exists()
            gw.act({'action': 'rollback', 'id': app_id, 'seq': 99}, 404); gw.act({'action': 'rollback', 'id': app_id, 'seq': 'x'}, 400)
            # A directory added to runtime data after a snapshot stays intact, even if the rollback's service fails to start.
            gw.act({'action': 'update', 'id': app_id, 'data': ['data', 'static']})
            protected = app_dir / 'static/index.html'
            protected.write_text('current runtime data')
            refuse('start')
            gw.act({'action': 'rollback', 'id': app_id, 'seq': 1}, 502)
            assert protected.read_text() == 'current runtime data'
            after = gw.act({'action': 'detail', 'id': app_id})
            assert after['state'] == 'stopped' and after['changes'][0]['error']
            refuse()
            gw.act({'action': 'start', 'id': app_id})
            gw.act({'action': 'update', 'id': app_id, 'data': ['data']})
            protected.unlink()

            # Saved archive numbering survives registry write failure and a restart.
            code_file = app_dir / 'server.py'
            marker = original + '# state before failed save'
            code_file.write_text(marker)
            stored = json.loads((home / 'apps.json').read_text())['apps'][0]['versionSeq']
            blocker = home / 'apps.json.fail-rename'
            blocker.touch()
            try:
                gw.act({'action': 'rollback', 'id': app_id, 'seq': 1}, 503)
            finally:blocker.unlink()
            recovery = home / app_id / f'versions/{stored+1}.tar.gz'
            digest = recovery.read_bytes()
            assert code_file.read_text() == original
            gw.stop(); gw.start()
            restored = gw.act({'action': 'rollback', 'id': app_id, 'seq': stored + 1})
            assert restored['savedVersion'] > stored + 1 and code_file.read_text() == marker and recovery.read_bytes() == digest
            # Switching to the read-only credential: a service that does not come back is put back as it was.
            unit_before, env_before = (units / 'legacy.service').read_text(), env_file.read_text()
            st = json.loads(sysstate.read_text()); st['restart_breaks'] = True; sysstate.write_text(json.dumps(st))
            code, data = gw.request('/api/apps', {'action': 'use-credential', 'id': app_id})
            assert code == 502 and '已自动恢复' in data['error'], (code, data)
            assert (units / 'legacy.service').read_text() == unit_before and env_file.read_text() == env_before
            st = json.loads(sysstate.read_text()); st['restart_breaks'] = False; st['units']['legacy.service']['active'] = 'active'; sysstate.write_text(json.dumps(st))
            gw.act({'action': 'start', 'id': app_id})
            out = gw.act({'action': 'use-credential', 'id': app_id})
            unit_after = (units / 'legacy.service').read_text()
            assert 'EnvironmentFile=%s\n' % cred in unit_after and unit_after.index('EnvironmentFile=%s' % env_file) < unit_after.index('EnvironmentFile=%s' % cred)
            assert 'GW_TOKEN' not in env_file.read_text() and 'LEGACY_MODE=1' in env_file.read_text()
            assert out['app']['state'] == 'running' and '仍有完整口令' in out['warning']   # server.py still carries it
            assert gw.act({'action': 'versions', 'id': app_id})['changes'][0]['kind'] == 'credential'
            assert len(gw.act({'action': 'versions', 'id': app_id})['versions']) <= 5
            legacy_version = out['savedVersion']
            gw.act({'action': 'isolate', 'id': app_id}, 409)
            (app_dir / 'server.py').write_text('print("dashboard")\n')
            good_credential = cred.read_bytes()
            cred.write_text('GW_TOKEN=' + TOKEN + '\n')
            gw.act({'action': 'isolate', 'id': app_id}, 409)
            cred.write_bytes(good_credential)
            # Isolation: a drop-in next to the unit, the app's own user, and a checked read-only credential.
            user, dropin = 'gwa-' + app_id[:8], units / 'legacy.service.d/50-gw-app-isolation.conf'
            blocker.mkdir()
            try:
                gw.act({'action': 'isolate', 'id': app_id}, 503)
                assert dropin.is_file() and (home / app_id / 'isolation-pending.json').is_file()
            finally:blocker.rmdir()
            gw.stop(); gw.start()
            assert gw.act({'action': 'detail', 'id': app_id})['isolation']['drift']
            assert not gw.act({'action': 'unisolate', 'id': app_id})['app']['isolation']['on']
            assert not dropin.exists() and not (home / app_id / 'isolation-pending.json').exists()
            unit_text, before = (units / 'legacy.service').read_text(), len(calls())
            out = gw.act({'action': 'isolate', 'id': app_id})
            assert out['app']['isolation']['on'] and out['app']['isolation']['user'] == user and out['app']['state'] == 'running', out['app']['isolation']
            lines = dropin.read_text().splitlines()
            for want in ('[Service]', 'User=' + user, 'Group=' + user, 'NoNewPrivileges=yes', 'ProtectSystem=strict', 'ProtectHome=yes', 'ReadWritePaths=%s/data' % app_dir,
                         'PrivateTmp=yes', 'PrivateDevices=yes', 'CapabilityBoundingSet=', 'MemoryMax=256M', 'TasksMax=64', 'CPUQuota=50%'):
                assert want in lines, (want, lines)
            assert not any(l.startswith(('BindReadOnlyPaths', 'BindPaths')) for l in lines)   # not under a home directory
            assert (units / 'legacy.service').read_text() == unit_text and stat.S_IMODE(dropin.stat().st_mode) == 0o644
            done = calls()[before:]
            flat = [' '.join(c) for c in done]
            add = next(i for i, c in enumerate(flat) if c.startswith('fake_useradd --system --user-group --no-create-home') and c.endswith(user))
            own = flat.index('fake_chown -R -h %s:%s -- %s/data' % (user, user, app_dir))
            assert add < own < flat.index('fake_systemctl.py daemon-reload') < flat.index('fake_systemctl.py restart --no-block -- legacy.service'), flat
            assert gw.act({'action': 'versions', 'id': app_id})['changes'][0]['kind'] == 'isolate'
            gw.act({'action': 'isolate', 'id': app_id}, 409)

            def guard(token):
                lines = dropin.read_text().splitlines()
                assert 'EnvironmentFile=' + str(cred) in lines
                pre = next(line.split('=', 1)[1] for line in lines if line.startswith('ExecStartPre='))
                args = [part.replace('$$', '$').replace('%%', '%') for part in shlex.split(pre)]
                return subprocess.run(args, env=dict(os.environ, GW_TOKEN=token), capture_output=True).returncode

            assert guard(new_token) == 0 and guard(TOKEN) != 0 and guard('') != 0
            gw.act({'action': 'rollback', 'id': app_id, 'seq': legacy_version}, 403)
            assert TOKEN not in (app_dir / 'server.py').read_text()
            previous_token = new_token
            gw.act({'action': 'credential', 'id': app_id})
            new_token = next(line.split('=', 1)[1] for line in cred.read_text().splitlines() if line.startswith('GW_TOKEN='))
            assert new_token != previous_token and guard(new_token) == 0 and guard(previous_token) != 0
            assert gw.request('/api/settings', token=new_token)[0] == 403
            print('PASS isolated service guard accepts the current app credential and rejects the admin credential, including after rotation and rollback', flush=True)
            # Codex is told when it changes the app.
            gw.request('/api/threads/fixture/turns', {'text': 'quiet', 'resources': [{'kind': 'app', 'id': app_id}]})
            sent = json.loads(Path(str(fixture_state) + '.apps-input.json').read_text())
            block = next(x['text'] for x in sent if x['text'].startswith('[GW-AGENT gateway apps v1]'))
            assert json.loads(block.split('\n', 1)[1])['apps'][0]['isolatedAs'] == user and '50-gw-app-isolation.conf' in block
            until = time.monotonic() + 15
            while json.loads((home / 'apps.json').read_text())['apps'][0]['pending']:
                assert time.monotonic() < until; time.sleep(.2)
            # A changed data list rewrites the drop-in; the old shape goes back to root first.
            before = len(calls())
            out = gw.act({'action': 'update', 'id': app_id, 'source': 'page', 'data': ['data', 'logs/app']})
            lines = dropin.read_text().splitlines()
            assert 'ReadWritePaths=%s/data' % app_dir in lines and 'ReadWritePaths=%s/logs/app' % app_dir in lines and (app_dir / 'logs/app').is_dir()
            flat = [' '.join(c) for c in calls()[before:]]
            assert flat.index('fake_chown -R -h 0:0 -- %s/data' % app_dir) < flat.index('fake_chown -R -h %s:%s -- %s/logs/app' % (user, user, app_dir)), flat
            assert out['app']['isolation']['on']
            plan = gw.act({'action': 'delete-preview', 'id': app_id})
            assert plan['user'] == user and {'path': str(units / 'legacy.service.d'), 'kind': 'unit-dropins'} in plan['paths'], plan
            # Switching it off puts everything back.
            before = len(calls())
            out = gw.act({'action': 'unisolate', 'id': app_id})
            flat = [' '.join(c) for c in calls()[before:]]
            assert not dropin.exists() and not dropin.parent.exists() and out['app']['isolation'] == {'on': False, 'at': out['app']['isolation']['at']}
            assert 'fake_chown -R -h 0:0 -- %s/data' % app_dir in flat and flat.index('fake_systemctl.py restart --no-block -- legacy.service') < flat.index('fake_userdel ' + user), flat
            assert gw.act({'action': 'versions', 'id': app_id})['changes'][0]['kind'] == 'unisolate'
            gw.act({'action': 'unisolate', 'id': app_id}, 409)
            gw.act({'action': 'isolation-limits', 'id': app_id, 'limits': {'memoryMB': 512, 'tasks': 128, 'cpuPercent': 75}})
            gw.act({'action': 'stop', 'id': app_id})
            isolated_view = gw.act({'action': 'isolate', 'id': app_id})['app']
            assert isolated_view['isolation']['untested'] and 'MemoryMax=512M' in dropin.read_text()
            gw.act({'action': 'isolation-limits', 'id': app_id, 'limits': {'memoryMB': 256, 'tasks': 64, 'cpuPercent': 50}}, 409)
            dropin.unlink()
            drift = gw.act({'action': 'detail', 'id': app_id})['isolation']
            assert not drift['on'] and drift['drift'] and drift['error']
            gw.act({'action': 'unisolate', 'id': app_id})
            gw.act({'action': 'start', 'id': app_id})
            st = json.loads(sysstate.read_text()); st['crash_loop'] = True; sysstate.write_text(json.dumps(st))
            import concurrent.futures
            with concurrent.futures.ThreadPoolExecutor() as pool:
                pending = pool.submit(gw.request, '/api/apps', {'action': 'isolate', 'id': app_id})
                time.sleep(.5)
                started = time.monotonic()
                gw.request('/api/history/status')
                assert time.monotonic() - started < 2 and not pending.done(), 'isolation blocked history reads'
                code, data = pending.result(30)
            assert code == 502 and '恢复原样时也出了错' in data['error'], (code, data)
            st = json.loads(sysstate.read_text()); st['crash_loop'] = False; sysstate.write_text(json.dumps(st))
            gw.act({'action': 'unisolate', 'id': app_id})
            # A service that does not come back isolated: everything is put back and the reason is kept.
            st = json.loads(sysstate.read_text()); st['restart_breaks'] = True; sysstate.write_text(json.dumps(st))
            code, data = gw.request('/api/apps', {'action': 'isolate', 'id': app_id})
            assert code == 502 and '已恢复原样' in data['error'], (code, data)
            iso = gw.act({'action': 'detail', 'id': app_id})['isolation']
            assert not iso['on'] and iso['error'] == '隔离后服务没有正常运行' and 'started on 8090' in iso['detail'] and TOKEN not in iso['detail'], iso
            assert not dropin.exists() and (units / 'legacy.service').read_text() == unit_text
            record = gw.act({'action': 'versions', 'id': app_id})['changes'][0]
            assert record['kind'] == 'isolate' and record['error'] and record['restored'] is True, record
            st = json.loads(sysstate.read_text()); st['restart_breaks'] = False; st['units']['legacy.service']['active'] = 'active'; sysstate.write_text(json.dumps(st))
            gw.act({'action': 'start', 'id': app_id})
            # Paths systemd would misread are refused before anything changes.
            (app_dir / 'my data').mkdir()
            gw.act({'action': 'update', 'id': app_id, 'source': 'page', 'data': ['my data']})
            before = len(calls())
            code, data = gw.request('/api/apps', {'action': 'isolate', 'id': app_id})
            assert code == 409 and '特殊字符' in data['error'] and not dropin.exists() and not any(c[0].startswith(('fake_useradd', 'fake_chown')) for c in calls()[before:]), (code, data)
            # A data subdirectory that is a link would hand the service a writable path elsewhere.
            os.symlink(tmp / 'etc', app_dir / 'linked')
            gw.act({'action': 'update', 'id': app_id, 'source': 'page', 'data': ['linked']})
            code, data = gw.request('/api/apps', {'action': 'isolate', 'id': app_id})
            assert code == 409 and '属主' in data['error'] and not dropin.exists(), (code, data)
            os.unlink(app_dir / 'linked')
            gw.act({'action': 'update', 'id': app_id, 'source': 'page', 'data': ['data']})
            # Codex changes registration entries in a turn: a card listing which, once that turn has ended.
            cli_env = dict(env, GW_AGENT_URL='http://127.0.0.1:%d' % gw.port)
            gw.request('/api/threads/fixture/turns', {'text': 'delay 1.5 turn-b'})
            r = subprocess.run([str(ROOT / 'gw-agent'), '--app', 'update', app_id, '--description', 'Eight channels, live', '--thread', 'fixture'],
                               env=cli_env, capture_output=True, text=True, timeout=30)
            assert r.returncode == 0, r.stderr
            assert gw.act({'action': 'versions', 'id': app_id})['changes'][0]['kind'] == 'update' and 'turnId' not in gw.act({'action': 'versions', 'id': app_id})['changes'][0]
            until = time.monotonic() + 15
            while len(gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards']) < 2:
                assert time.monotonic() < until, 'no update card'; time.sleep(.2)
            c = gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards'][1]
            assert (c['kind'], c['turnId'], c['fields']) == ('update', 'turn-b', ['description']), c
            # An old registry may already contain a protected file. All operations still enforce the guard.
            registry_path = home / 'apps.json'
            gw.stop()
            registry = json.loads(registry_path.read_text())
            legacy_files = registry['apps'][0]['extraFiles'][:]
            registry['apps'][0]['extraFiles'].append(str(auth_file))
            registry_path.write_text(json.dumps(registry))
            gw.start()
            assert gw.act({'action': 'delete-preview', 'id': app_id})['blocked']
            gw.act({'action': 'delete', 'id': app_id, 'confirm': True}, 409)
            gw.act({'action': 'use-credential', 'id': app_id}, 409)
            gw.act({'action': 'rollback', 'id': app_id, 'seq': 1}, 409)
            assert gw.request('/api/apps/%s/package' % app_id)[0] == 409 and auth_file.read_text() == auth_contents
            gw.act({'action': 'update', 'id': app_id, 'extraFiles': legacy_files})
            print('PASS protected gateway credential survives legacy registration, migration, deletion and rollback', flush=True)
            # Registry, credential and ignore list survive a restart.
            gw.stop(); gw.start()
            assert [a['id'] for a in gw.act({'action': 'list'})['apps']] == [app_id]
            assert gw.request('/api/history/status', token=new_token)[0] not in (401, 403)
            # Delete: preview, a stale confirmation is refused, then everything listed goes.
            with (proc / 'net/tcp').open('a') as fp: fp.write(tcp_line(9, 8090, 1002))
            # Another (unregistered) service reads the same environment file: deleting this app keeps it.
            (units / 'other.service').write_text('[Service]\nEnvironmentFile=-%s\nExecStart=/bin/true\n' % env_file)
            plan = gw.act({'action': 'delete-preview', 'id': app_id})
            kinds = {p['path']: p['kind'] for p in plan['paths']}
            assert kinds == {str(units / 'legacy.service'): 'unit', str(app_dir): 'dir'}, kinds
            assert plan['kept'] == [{'path': str(env_file), 'usedBy': ['other.service']}], plan['kept']
            assert plan['credential'] == str(cred) and plan['units'] == [{'name': 'legacy.service'}] and len(plan['fingerprint']) == 32
            gw.act({'action': 'delete', 'id': app_id, 'confirm': True, 'fingerprint': '0' * 32}, 409)
            gw.act({'action': 'delete', 'id': app_id, 'fingerprint': plan['fingerprint']})   # no confirm: preview only
            assert app_dir.exists()
            for verb in ('stop', 'disable'):
                refuse(verb)
                gw.act({'action': 'delete', 'id': app_id, 'confirm': True, 'fingerprint': plan['fingerprint']}, 502)
                assert app_dir.exists() and cred.exists() and (units / 'legacy.service').exists()
                assert gw.act({'action': 'detail', 'id': app_id})['id'] == app_id
                refuse()
            before = len(calls())
            done = gw.act({'action': 'delete', 'id': app_id, 'confirm': True, 'fingerprint': plan['fingerprint']})
            assert sorted(done['removed']) == sorted(kinds) and done['failed'] == [] and done['portReleased'], done
            assert plan['versions'] >= 1 and not (home / app_id).exists()   # versions and records went with the app
            assert not app_dir.exists() and env_file.exists() and not (units / 'legacy.service').exists() and not cred.exists() and not cred.parent.exists()
            assert Path('/etc/hostname').exists() and (roots / 'alias').is_symlink()   # the link target was never followed
            verbs = [c[1] for c in calls()[before:]]
            assert verbs.index('stop') < verbs.index('disable') < verbs.index('daemon-reload') < verbs.index('reset-failed'), verbs
            assert gw.request('/api/history/status', token=new_token)[0] == 401
            assert gw.act({'action': 'list'})['apps'] == [] and json.loads((home / 'apps.json').read_text())['apps'] == []
            gw.act({'action': 'detail', 'id': app_id}, 404)
            # Its cards stay in the conversation and say the app was deleted.
            cards = gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards']
            assert [(c['turnId'], c['deleted'], c['canUndo'], c['name']) for c in cards] == [('turn-a', True, False, 'Legacy dashboard'), ('turn-b', True, False, 'Legacy dashboard')], cards
            assert 'state' not in cards[0] and json.loads((home / 'apps.json').read_text())['removed'][0]['id'] == app_id
            # What Codex deploys is isolated at once, and says so; deleting it removes the drop-in and the user.
            cli_dir = roots / 'cli-app'; (cli_dir / 'data').mkdir(parents=True); (cli_dir / 'run.py').write_text('print(1)\n')
            (units / 'cli.service').write_text('[Service]\nWorkingDirectory=%s\nExecStart=/usr/bin/python3 %s/run.py\n' % (cli_dir, cli_dir))
            st = json.loads(sysstate.read_text()); st['units']['cli.service'] = {'active': 'active', 'file': 'enabled'}; sysstate.write_text(json.dumps(st))
            cli_env = dict(env, GW_AGENT_URL='http://127.0.0.1:%d' % gw.port)
            r = subprocess.run([str(ROOT / 'gw-agent'), '--app', 'register', '--name', 'Cli job', '--dir', str(cli_dir), '--service', 'cli.service', '--data', 'data', '--thread', 'fixture'],
                               env=cli_env, capture_output=True, text=True, timeout=60)
            assert r.returncode == 0, r.stderr
            reg = json.loads(r.stdout); cli_id = reg['app']['id']; cli_user = 'gwa-' + cli_id[:8]
            assert reg['isolation'].startswith('on') and reg['app']['isolation']['on'] and reg['app']['isolation']['user'] == cli_user, reg
            cli_dropin = units / 'cli.service.d/50-gw-app-isolation.conf'
            assert 'User=' + cli_user in cli_dropin.read_text() and [c['kind'] for c in gw.act({'action': 'versions', 'id': cli_id})['changes']] == ['isolate', 'register']
            until = time.monotonic() + 15
            gw.request('/api/threads/fixture/turns', {'text': 'delay 0.3 turn-c'})
            while not any(c['turnId'] == 'turn-c' for c in gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards']):
                assert time.monotonic() < until, 'no deploy card'; time.sleep(.2)
            card = next(c for c in gw.act({'action': 'turn-cards', 'thread': 'fixture'})['cards'] if c['turnId'] == 'turn-c')
            assert card['kind'] == 'register' and card['isolated'] is True and 'isolationError' not in card, card
            plan = gw.act({'action': 'delete-preview', 'id': cli_id})
            assert plan['user'] == cli_user, plan
            before = len(calls())
            gw.act({'action': 'delete', 'id': cli_id, 'confirm': True, 'fingerprint': plan['fingerprint']})
            assert not cli_dropin.parent.exists() and not cli_dir.exists() and ['fake_userdel', cli_user] in calls()[before:]
            # Directories that would reach outside: a mount inside cannot be simulated here; hidden ones are refused.
            hidden = roots / '.secret'; hidden.mkdir()
            (units / 'hidden.service').write_text('[Service]\nExecStart=/bin/true\n')
            gw.act({'action': 'register', 'name': 'h', 'dir': str(hidden), 'units': ['hidden.service']}, 400)
        finally:
            gw.stop()
    print('PASS gateway apps: discovery, registration, read-only credential, control, logs, preview, export, rotation, versions, change records, conversation cards, rollback, credential switch, isolation, delete')

if __name__ == '__main__':
    run()
