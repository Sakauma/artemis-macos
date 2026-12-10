#!/usr/bin/env python3
"""henpri_save_converter.py — Backward-compatible wrapper around artemis_save_converter.py.

Retains 100% of the legacy CLI subcommands, flags, and Python API while
delegating all save conversion, inspection, and verification to the generalized
universal Artemis Engine converter (`tools/artemis_save_converter.py`).
"""
from __future__ import annotations

from pathlib import Path
import sys

_TOOLS_DIR = str(Path(__file__).resolve().parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

import artemis_save_converter as _impl  # noqa: E402

# Re-export all public and helper symbols so `import henpri_save_converter`
# remains 100% drop-in compatible with existing scripts and tests.
for _name, _obj in _impl.__dict__.items():
    if _name in (
        "__name__", "__doc__", "__package__", "__loader__", "__spec__",
        "__file__", "__cached__", "__builtins__", "main",
    ):
        continue
    globals()[_name] = _obj


def main(argv: list[str] | None = None) -> int:
    return _impl.main(argv, prog="henpri_save_converter.py")


if __name__ == "__main__":
    sys.exit(main())
