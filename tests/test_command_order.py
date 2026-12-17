"""Differentially execute regrouped draws through the production CPU renderer."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CommandOrderTests(unittest.TestCase):
    def test_pixel_semantics_resource_aliases_and_bounded_grouping(self):
        with tempfile.TemporaryDirectory(prefix='xj380-command-order-') as folder:
            binary = Path(folder) / 'order'
            subprocess.run([
                'g++', '-std=c++17', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                '-idirafter', str(ROOT / 'include'), str(ROOT / 'tests/command_order_harness.cpp'),
                str(ROOT / 'kernel/graphics2d/cpu.cpp'), str(ROOT / 'kernel/graphics2d/surface.cpp'),
                '-o', str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=60, env={
                **os.environ, 'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})
