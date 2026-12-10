# Artemis Engine Bidirectional Windows ↔ macOS Save Converter

`tools/artemis_save_converter.py` converts complete Artemis Engine (`BOW*` v1003)
`savedata/` directories losslessly between the Windows Artemis Engine and the
native macOS runtime (`artemis-mac`).

> **Backward compatibility**: `tools/henpri_save_converter.py` remains available
> as a thin wrapper that delegates all CLI commands, flags, and Python API
> symbols directly to `tools/artemis_save_converter.py`.

Pure Python 3 standard library — no external packages required.

## Quick Usage

```bash
# 1. Windows -> macOS
python3 tools/artemis_save_converter.py win2mac /path/to/win/savedata /path/to/mac/savedata

# 2. macOS -> Windows
python3 tools/artemis_save_converter.py mac2win /path/to/mac/savedata /path/to/win/savedata

# Optional: include Windows-runtime identity keys from an existing Windows system.dat
python3 tools/artemis_save_converter.py mac2win \
    /path/to/mac/savedata /path/to/win/savedata \
    --win-template-system /path/to/existing/win/system.dat

# Optional: games using custom save filenames
python3 tools/artemis_save_converter.py mac2win \
    /path/to/mac/saves /path/to/win/saves \
    --system-file sys_cfg.dat --global-file glob.dat --slot-pattern "slot_*.dat"

# 3. Inspect a directory or single save file
python3 tools/artemis_save_converter.py inspect /path/to/savedata

# 4. Verify integrity (add --win to require strict Windows BOWS FIFO compliance)
python3 tools/artemis_save_converter.py verify --win /path/to/win/savedata
```

### Common Options

- `--force`: allow writing into a non-empty destination (or in-place).
- `--system-file <name>`: system settings bank filename (default: `system.dat`).
- `--global-file <name>`: global variables / read-line bank filename (default: `saveg.dat`).
- `--slot-pattern <glob>`: filename pattern for slot save files (default: `save*.dat`).
- `--mac-system-format <compat|native>` (`win2mac`): macOS system bank encoding (default: `compat` merged `VariableBank` + preserved `BOWG` globals).
- `--win-template-system <path>` (`mac2win`): optional Windows `BOWX` `system.dat` providing Windows-specific identity keys without overriding user settings.
- `--win` (`verify`): require strict Windows Artemis `BOWS` FIFO directory compliance and RGB PNG thumbnails.
- `--json`: emit machine-readable JSON output.

Safety rules:
- Source directories are strictly **read-only**.
- Refuses to overwrite in-place or write into a non-empty destination unless `--force` is passed.
- Writes output files atomically (temp file + `fsync` + `os.replace`).

## What Gets Converted

| Data | Windows (Artemis Engine) | macOS (`artemis-mac`) | Bidirectional Handling |
|---|---|---|---|
| System settings (`s.*`) | `system.dat` (`BOWX` v1003, root field 1) | `system.dat` (raw `VariableBank`) | `win2mac` strips Windows-only DX11/runtime keys (`s.windowsfeaturelevel`, `s.datapath`, `s.savepath`, etc.); `mac2win` rebuilds clean `BOWX` with portable `s.*` only (dropping leaked slot variables like `btn`/`log`/`scr`). |
| Globals (`g.script`, `g.system`, `g.config`) & read-line flags | `saveg.dat` (`BOWG` v1003, field 1 `read_lines`, field 2 `g.*`) | Merged inside `system.dat` (leaving `saveg.dat` stale) | `win2mac` merges `g.*` into `system.dat` and preserves `saveg.dat` for `read_lines`; `mac2win` promotes the live `g.*` from macOS `system.dat` into `BOWG` `saveg.dat`, preserving `read_lines`, CG/BGM/scene unlocks, and per-line `aread` flags. |
| Save slots (`save*.dat`, e.g. `save0001..0100.dat`, auto/quick/suspend, or custom `--slot-pattern`) | `BOWS` v1003 with full FIFO sub-object directory | `BOWS` v1003 + field 200 (`ARCV` v2 sidecar), standalone `ARCV` v2, or legacy `ARCV` v1 | `win2mac` validates and keeps native `BOWS` fields intact; `mac2win` strips macOS field 200, filters out leaked `g.*`/`s.*`/`t.*` keys from slot banks, preserves BGM/SE/text/layers/VM carets, and rebuilds exact Windows Artemis FIFO sub-object directories (passing unmodified native Windows `BOWS` slots through bit-identically). |
| Pluto 2.x payloads | 64-bit LE binary Pluto (`size_t` = 8B) | 64-bit binary (or early legacy `pluto.lua` text) | Pure-data parser (zero `eval`/`exec`) validates all Pluto graphs and auto-upgrades 32-bit or legacy text Pluto to 64-bit binary. |
| Thumbnails (`*.png`) | 8-bit RGB PNG (`color_type=2`) | 8-bit RGBA PNG (`color_type=6`) | Validates PNG chunks/CRC32; `mac2win` converts RGBA (`color_type=6`) to RGB (`color_type=2`) while passing RGB PNGs through byte-for-byte. |

## Self-Test

```bash
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_save_converter.py
```
