import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('isolation_verify', Path(__file__).resolve().parents[1] / 'tools/verify_app_isolation.py')
verify = importlib.util.module_from_spec(spec)
spec.loader.exec_module(verify)


class Consistency(unittest.TestCase):
    def test_missing_and_orphan_units(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / 'apps.json').write_text(json.dumps({'apps': [{'units': ['a.service', 'a.timer'], 'isolation': {'on': True}}]}))
            self.assertEqual(verify.state(root, root), {'missing': ['a.service'], 'orphan': []})
            dropin = root / 'a.service.d/50-gw-app-isolation.conf'
            dropin.parent.mkdir(); dropin.write_text('[Service]\n')
            self.assertEqual(verify.state(root, root), {'missing': [], 'orphan': []})
            (root / 'apps.json').write_text('{"apps": []}')
            self.assertEqual(verify.state(root, root), {'missing': [], 'orphan': ['a.service']})


if __name__ == '__main__':
    unittest.main()
