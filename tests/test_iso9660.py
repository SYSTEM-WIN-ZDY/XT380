# SPDX-License-Identifier: Apache-2.0
"""Run the common driver's portable tests from the product checkout."""
import importlib.util
from pathlib import Path

_path = Path(__file__).resolve().parents[1] / "OpenXJ380/tests/test_iso9660.py"
_spec = importlib.util.spec_from_file_location("openxj380_iso9660_tests", _path)
_module = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_module)
Iso9660Tests = _module.Iso9660Tests
