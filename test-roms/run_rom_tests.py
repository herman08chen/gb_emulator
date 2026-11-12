#!/usr/bin/env python3
"""Compatibility wrapper: delegates to the unified project test runner.

The ROM test implementation lives in ``../run_all_tests.py``. This file is kept
so existing commands and the CMake ``test_roms`` target continue to work.
"""

from __future__ import annotations

import pathlib
import sys

_PROJECT_ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(_PROJECT_ROOT) not in sys.path:
    sys.path.insert(0, str(_PROJECT_ROOT))

from run_all_tests import rom_main  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(rom_main())
