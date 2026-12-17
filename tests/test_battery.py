"""Execute the Dock's battery parsing, layout and painting with sanitizers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class BatteryTests(unittest.TestCase):
    def test_dock_protocol_color_fill_visibility_and_layout(self):
        source = (ROOT / 'user/dock/dock.cpp').read_text()
        with tempfile.TemporaryDirectory(prefix='xj380-dock-battery-') as directory:
            work = Path(directory)
            start = source.index('static const UINT32 DOCK_GLASS')
            settings = source[source.index('struct DockSettings'):source.index('static HDLE')]
            (work / 'constants.inc').write_text(settings + source[start:source.index('enum DockTopbarAction', start)])
            markers = ['static int topbar_x1()', 'static int topbar_x2()', 'static int clock_x1()',
                       'static int clock_x2()', 'static int system_stats_x2()', 'static int hardware_stats_width()',
                       'static int battery_x1()', 'static int system_stats_width()',
                       'static int system_stats_x1()', 'static void draw_battery(', 'static UINT32 shortcut_bar_color()',
                       'static void draw_topbar_status()']
            (work / 'painting.inc').write_text('\n'.join(function(source, marker) for marker in markers))
            sampling = function(source, 'static bool sample_battery_status()')
            for name in ('open', 'read', 'close'):
                sampling = sampling.replace(name + '(', 'test_' + name + '(')
            (work / 'sampling.inc').write_text(sampling)
            binary = work / 'battery'
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-function', '-Wno-unused-const-variable',
                            '-fsanitize=address,undefined', '-I', str(work),
                            str(ROOT / 'tests/dock_battery_harness.cpp'), '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=15,
                                    env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
                                             UBSAN_OPTIONS='halt_on_error=1'))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('Dock battery PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
