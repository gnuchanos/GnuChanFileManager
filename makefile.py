#!/usr/bin/env python3
"""Root shim for GnuChanFileManager - delegates to src/makefile.py."""
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SCRIPT = ROOT / "src" / "makefile.py"
os.execv(sys.executable, [sys.executable, str(SCRIPT), *sys.argv[1:]])
