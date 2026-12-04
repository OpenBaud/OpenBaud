"""Exercise the four M150UB points through the API using isolated GPIO files."""
import os
import tempfile
from pathlib import Path
from unittest.mock import patch

from test_plugin_creation import Api, ROOT, check_local_io
from test_plugin_lifecycle import create_registry_cli


def main():
    with tempfile.TemporaryDirectory(prefix="gw-local-io-") as tmp:
        home = Path(tmp)
        with patch.dict(os.environ, GW_CODEX_BIN=create_registry_cli(home)):
            api = Api(ROOT, home, {})
            try:
                check_local_io(api, home)
            finally:
                api.close()


if __name__ == "__main__":
    main()
