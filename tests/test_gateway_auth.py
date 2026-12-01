"""Pure migration parser tests; never read live credentials."""
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('auth_migration', Path(__file__).resolve().parents[1] / 'tools/migrate_gateway_auth.py')
auth = importlib.util.module_from_spec(spec)
spec.loader.exec_module(auth)


class Migration(unittest.TestCase):
    def test_removes_only_token(self):
        text = '[Service]\nEnvironment="GW_TOKEN=dummy password" OTHER=value\nEnvironment=CODEX_HOME=/root/.codex\n'
        clean = auth.strip_token(text)
        self.assertNotIn('GW_TOKEN', clean)
        self.assertIn('OTHER=value', clean)
        self.assertIn('CODEX_HOME=/root/.codex', clean)
        self.assertNotIn('Environment=\n', clean)

    def test_does_not_reset_other_environment(self):
        self.assertEqual(auth.strip_token('[Service]\nEnvironment=GW_TOKEN=dummy\n'), '[Service]\n')

    def test_refuses_ambiguous_input(self):
        for text in ['Environment=GW_TOKEN=bad\\\nnext\n', 'ExecStart=program GW_TOKEN=dummy\n', 'Environment="GW_TOKEN=dummy\n']:
            with self.assertRaises(ValueError):
                auth.strip_token(text)

    def test_secret_file_quote(self):
        self.assertEqual(auth.quote('dummy $ % " \\'), '"dummy $ % \\" \\\\"')
        with self.assertRaises(ValueError):
            auth.quote('dummy\nnext')

    def test_private_file_supports_rotated_and_plain_tokens(self):
        token = 'fixture-"new\\#token'
        self.assertEqual(auth.read_private_token('# comment\nGW_TOKEN=' + auth.quote(token) + '\nOTHER=retained\n'), token)
        self.assertEqual(auth.read_private_token('GW_TOKEN=plain-example\n'), 'plain-example')
        with self.assertRaises(ValueError):
            auth.read_private_token('GW_TOKEN=first\nGW_TOKEN=second\n')


if __name__ == '__main__':
    unittest.main()
