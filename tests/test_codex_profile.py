"""Run after make tests/event_fixture. Optional argument: real Codex executable.
Only synthetic credentials, temporary directories and a loopback provider are used.
"""
import fcntl
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from http.server import ThreadingHTTPServer

from test_codex_resume import Gateway, Provider, requests, ROOT

FLASH = 'deepseek-flash'
PREFIX = 'You are Codex on an OpenBaud industrial gateway.'
UNUSED = ('imagegen', 'openai-docs', 'skill-creator', 'skill-installer')


@contextmanager
def fixture(model=FLASH, config=None, catalog=None, native=False, real=None, port=1):
    with tempfile.TemporaryDirectory(prefix='gw-model-') as tmp:
        root = Path(tmp)
        work, home = root/'work', root/'codex home'
        work.mkdir()
        home.mkdir()
        settings = root/'settings.json'
        if not native:
            settings.write_text(json.dumps(dict(model=model, baseUrl='http://127.0.0.1:%d/v1' % port,
                                                apiKey='test-provider-key', revision=1)))
        if config is not None:
            (home/'config.toml').write_text(config)
        if catalog is not None:
            (home/'models.json').write_text(json.dumps(catalog))
        original = {f: f.read_bytes() for f in (settings, home/'config.toml', home/'models.json') if f.exists()}
        env = dict(PATH='/usr/local/bin:/usr/bin:/bin', LANG='C.UTF-8', HOME=tmp, CODEX_HOME=str(home),
                   NO_PROXY='127.0.0.1,localhost', GW_SETTINGS_PATH=str(settings),
                   GW_HISTORY_HOME=str(root/'history'), GW_PERMISSIONS_PATH=str(root/'permissions.json'),
                   GW_UPLOAD_DIR=str(root/'uploads'), FAKE_STATE=str(root/'boots'), OTEL_SDK_DISABLED='true')
        codex = real or str(ROOT/'tests/fake_codex.py')
        gw = Gateway(codex, work, env)
        try:
            yield gw, root
        finally:
            gw.close()
        for path, data in original.items():
            if path != settings:
                assert path.read_bytes() == data, path
        if config is None:
            assert not (home/'config.toml').exists()
        if catalog is None:
            assert not (home/'models.json').exists()


def overrides(root):
    proc = Path('/proc')/(root/'boots.pid').read_text()
    args = (proc/'cmdline').read_bytes().decode().strip('\0').split('\0')
    assert 'test-provider-key' not in '\n'.join(args)
    opts = dict(s.split('=', 1) for s in args if '=' in s)
    path = opts.get('model_catalog_json')
    if not path:
        return opts, None
    path = json.loads(path)
    assert path.startswith('/proc/self/fd/')
    with (proc/'fd'/Path(path).name).open() as f:
        assert fcntl.fcntl(f.fileno(), fcntl.F_GET_SEALS) & fcntl.F_SEAL_WRITE
        return opts, json.load(f)


def inspect_flash(catalog):
    models = [entry for entry in catalog['models'] if entry['slug'] == FLASH]
    assert len(models) == 1
    entry = models[0]
    assert entry['context_window'] * entry['effective_context_window_percent'] // 100 == 258400
    prompt = entry['model_messages']['instructions_template']
    assert prompt == entry['base_instructions'] and prompt.startswith(PREFIX) and len(prompt) < 4500
    assert 'explicit confirmation' in prompt
    return entry


def test_profile():
    with fixture() as (gw, root):
        opts, catalog = overrides(root)
        entry = inspect_flash(catalog)
        assert json.loads(opts['model']) == FLASH
        for skill in UNUSED:
            assert '/skills/.system/%s/SKILL.md' % skill in opts['skills.config']
        assert 'gateway-' not in opts['skills.config']
        gw.call('/api/settings/model', dict(model='other-model', revision=1, baseUrl='http://127.0.0.1:1/v1'))
        for _ in range(200):
            if int((root/'boots').read_text() or '0') >= 2:
                gw.wait_ready()
                opts, catalog = overrides(root)
                if opts.get('model') == '"other-model"':
                    break
            time.sleep(.05)
        else:
            raise AssertionError('model switch did not restart Codex')
        assert catalog is None and 'skills.config' not in opts
    old = dict(entry, slug='deepseek-v4-flash', display_name='Existing V4 profile')
    old['base_instructions'] = 'retain this profile'
    cfg = 'model="deepseek-v4-flash"\nmodel_catalog_json="models.json"\n'
    choices = '[[skills.config]]\nname="imagegen"\nenabled=true\n'
    with fixture(config=cfg+choices, catalog={'models':[old]}) as (gw, root):
        opts, catalog = overrides(root)
        assert catalog['models'][0] == old and len(catalog['models']) == 2
        inspect_flash(catalog)
        assert 'imagegen' not in opts['skills.config'] and 'openai-docs' in opts['skills.config']
    with fixture(config=cfg, catalog={'models':[dict(entry, description='User custom profile')]}) as (gw, root):
        assert overrides(root)[1] is None
    with fixture(native=True, config='model="deepseek-flash"\nmodel_catalog_json="~/codex home/models.json"\n',
                 catalog={'models':[old]}) as (gw, root):
        opts, catalog = overrides(root)
        assert 'model' not in opts and catalog['models'][0] == old
        inspect_flash(catalog)
    with fixture(config=cfg, catalog={'models':'malformed'}) as (gw, root):
        assert overrides(root)[1] is None
    print('PASS fresh install, upgrade, native catalog, custom overrides, malformed catalog and model switch')
    return old


def test_real(codex, old):
    provider = ThreadingHTTPServer(('127.0.0.1', 0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    try:
        for cfg, catalog in [(None, None), ('model_catalog_json="models.json"\n', {'models':[old]})]:
            with fixture(real=codex, port=provider.server_port, config=cfg, catalog=catalog) as (gw, root):
                tid = gw.call('/api/threads', {})['thread']['id']
                n = len(requests) + 1
                gw.turn(tid, 'profile check', 'fixture answer %d' % n)
                assert len(requests) == n and requests[-1]['model'] == FLASH
                payload = json.dumps(requests[-1])
                assert payload.count(PREFIX) == 1 and 'gateway.response-presentation' in payload
                assert not any('/%s/SKILL.md' % s in payload for s in UNUSED)
                assert requests[-1]['reasoning']['effort'] == 'max'
        print('PASS actual Codex: exact DeepSeek model, compact instructions, system skills filtered, gateway context retained')
    finally:
        provider.shutdown()
        provider.server_close()


if __name__ == '__main__':
    legacy = test_profile()
    if len(sys.argv) == 2:
        test_real(str(Path(sys.argv[1]).resolve()), legacy)
