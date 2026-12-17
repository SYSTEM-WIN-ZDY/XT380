"""Exercise network interface classification and shortcut bar icon mapping."""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class DockNetworkTests(unittest.TestCase):
    def test_status_interface_selects_connected_icon(self):
        with tempfile.TemporaryDirectory(prefix='xj380-dock-network-') as directory:
            binary = Path(directory) / 'dock-network'
            subprocess.run([
                'clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', str(ROOT / 'tests/dock_network_harness.cpp'),
                '-o', str(binary),
            ], check=True)
            result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
