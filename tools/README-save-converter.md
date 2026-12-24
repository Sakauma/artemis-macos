# Artemis Save Converter (Windows ↔ macOS)

`tools/artemis_save_converter.py` converts Artemis Engine (`BOW*` v1003) `savedata/` directories between Windows and `artemis-mac` using only the Python 3 standard library.

`tools/henpri_save_converter.py` is kept as a compatibility wrapper around the same CLI and module interface.

## Usage

```bash
# Windows -> macOS
python3 tools/artemis_save_converter.py win2mac /path/to/win/savedata /path/to/mac/savedata

# macOS -> Windows
python3 tools/artemis_save_converter.py mac2win /path/to/mac/savedata /path/to/win/savedata

# Inspect a save directory or a single .dat/.png file
python3 tools/artemis_save_converter.py inspect /path/to/savedata

# Verify structure (pass --win to enforce Windows BOWS FIFO layout and RGB thumbnails)
python3 tools/artemis_save_converter.py verify --win /path/to/win/savedata
```

### Options

- `--force`: allow writing into a non-empty directory or converting in place.
- `--system-file <name>`: system bank filename (default: `system.dat`).
- `--global-file <name>`: global / read-line bank filename (default: `saveg.dat`).
- `--slot-pattern <glob>`: slot save glob (default: `save*.dat`).
- `--mac-system-format <compat|native>`: `win2mac` system bank format (default: `compat`).
- `--win-template-system <path>`: copy Windows runtime identity keys from an existing Windows `system.dat` during `mac2win` without overriding user settings.
- `--win`: check strict Windows `BOWS` FIFO layout and RGB PNG thumbnails in `verify`.
- `--json`: print JSON output.

Source directories are read-only; output files are written via a temporary file + `fsync` + `os.replace`.

## Format Differences Handled

| File / Payload | Windows Engine | `artemis-mac` | Conversion Behavior |
| --- | --- | --- | --- |
| `system.dat` (`s.*`) | `BOWX` v1003 (field 1) | `VariableBank` | `win2mac` drops Windows-only runtime/path keys (`s.windowsfeaturelevel`, `s.datapath`, `s.savepath`, etc.); `mac2win` writes a clean `BOWX` containing portable `s.*` keys. |
| `saveg.dat` (`g.*` & read lines) | `BOWG` v1003 (field 1 `read_lines`, field 2 `g.*`) | `g.*` stored inside `system.dat` | `win2mac` merges `g.*` into `system.dat` and keeps `saveg.dat` for `read_lines`; `mac2win` writes updated `g.*` back into `BOWG` `saveg.dat` alongside `read_lines`. |
| `save*.dat` slots | `BOWS` v1003 with FIFO sub-object table | `BOWS` v1003 + field 200 (`ARCV` v2 checkpoint), or standalone `ARCV` | `win2mac` keeps valid `BOWS` slots intact; `mac2win` removes field 200, drops non-slot keys, and rebuilds the Windows `BOWS` FIFO directory. |
| Pluto 2.x tables | 64-bit little-endian binary Pluto | 64-bit binary (or legacy text) | Parses Pluto data graphs directly (no code execution) and upgrades 32-bit or legacy text payloads to 64-bit binary. |
| `*.png` thumbnails | 8-bit RGB (`color_type=2`) | 8-bit RGBA (`color_type=6`) or RGB | Validates PNG chunks/CRC32; `mac2win` converts RGBA thumbnails to RGB and leaves existing RGB files untouched. |

## Tests

```bash
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_save_converter.py
```
