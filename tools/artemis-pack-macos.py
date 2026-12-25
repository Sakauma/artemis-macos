#!/usr/bin/env python3
"""Universal One-Command Artemis Engine macOS .app Packager.

Packages any Windows/Android Artemis Engine title into a native macOS .app
bundle powered by `artemis-mac`:
  - Auto-discovers base .pfs pack (root.pfs, <dirname>.pfs, <exe>.pfs, first *.pfs)
    or loose system.ini layout, plus .000-.999 patch volumes.
  - Pure-Python PF6/PF8 reader extracts system.ini (UTF-8 / Shift-JIS CP932) for
    TITLE, WIDTH/HEIGHT, and SAVEPATH.
  - Pure-Python Windows PE (.exe) / .ico / .png / .icns icon extraction into a
    Retina-ready Contents/Resources/AppIcon.icns.
  - Generates NSHighResolutionCapable Info.plist and Bash 3.2-safe portable
    Contents/MacOS/run launcher (strips Finder -psn_*, checks adjacent/symlinked
    game data first, falls back to recorded <game-dir>).
  - Optional --bundle-libs recursively bundles FFmpeg & all transitive non-system
    dylibs into Contents/Frameworks/, rewrites LC_ID_DYLIB / LC_LOAD_DYLIB to
    @loader_path / @executable_path/../Frameworks/, strips non-system LC_RPATHs,
    verifies zero /opt/homebrew or /usr/local refs via otool -L / otool -l, and
    ad-hoc signs inside-out with codesign --verify --deep --strict. Automatically
    engaged if the input binary already links relative non-system dylibs (e.g.
    @executable_path/../lib/ from a standalone release archive).
  - Optional --transpile-dxbc scans the game's VFS (.pfs patch chain + loose
    files) for precompiled DXBC shaders without a usable source fallback,
    transpiles them offline to GLSL via `vkd3d-shader`, and embeds them under
    Contents/Resources/shaders/ (automatically exported via
    ARTC_SHADER_OVERRIDE_DIR by Contents/MacOS/run) with zero writes to .pfs.
  - --bundle-standalone <stage-dir> turns a staged release archive (<stage>/bin/*)
    into a self-contained relocatable tree by collecting transitive dylibs into
    <stage>/lib/, rewriting load commands, verifying zero Homebrew/usr/local refs,
    and ad-hoc signing inside-out.
"""
from __future__ import annotations

import argparse
from collections import deque
from dataclasses import dataclass, field
import glob
import hashlib
import os
from pathlib import Path
import plistlib
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Dict, List, Optional, Sequence, Tuple

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import pe_icon  # noqa: E402


MAX_PFS_INDEX_BYTES = 256 * 1024 * 1024
MAX_SHADER_BYTES = 4 * 1024 * 1024
DEFAULT_MIN_MACOS_VERSION = "11.0"
DXBC_MAGIC = b"DXBC"
SHADER_SCAN_EXTS = frozenset(
    (".cso", ".hlsl", ".fx", ".psh", ".vsh", ".fsh", ".dxbc", ".fxo", ".glsl")
)
USABLE_SOURCE_SHADER_EXTS = frozenset(
    (".glsl", ".hlsl", ".fx", ".psh", ".vsh", ".fsh")
)
BUNDLE_SHADER_OVERRIDE_RELDIR = Path("Contents") / "Resources" / "shaders"
MACHO_MAGICS = frozenset(
    (
        b"\xfe\xed\xfa\xce",  # MH_MAGIC
        b"\xce\xfa\xed\xfe",  # MH_CIGAM
        b"\xfe\xed\xfa\xcf",  # MH_MAGIC_64
        b"\xcf\xfa\xed\xfe",  # MH_CIGAM_64
        b"\xca\xfe\xba\xbe",  # FAT_MAGIC
        b"\xbe\xba\xfe\xca",  # FAT_CIGAM
        b"\xca\xfe\xba\xbf",  # FAT_MAGIC_64
        b"\xbf\xba\xfe\xca",  # FAT_CIGAM_64
    )
)
SYSTEM_LIB_PREFIXES = (
    "/System/Library/",
    "/usr/lib/",
    "/Library/Apple/",
)
ALLOWED_BUNDLED_PREFIXES = SYSTEM_LIB_PREFIXES + (
    "@loader_path/",
    "@executable_path/../Frameworks/",
)
FORBIDDEN_BUNDLED_SUBSTRINGS = (
    "/opt/homebrew",
    "/usr/local",
)


class PackagerError(RuntimeError):
    """Raised when discovery, packaging, relocation, or signing fails."""


def _normalize_pack_key(raw_name: str) -> str:
    s = raw_name.replace("\\", "/").lstrip("/")
    return "".join(ch.lower() if "A" <= ch <= "Z" else ch for ch in s)


class PfPackReader:
    """Minimal read-only pure-Python reader for Artemis PF2 / PF6 / PF8 packs."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self.version: str = ""
        self.encrypted: bool = False
        self._key: bytes = b""
        self._file_size: int = 0
        self._index: Dict[str, Tuple[int, int]] = {}
        self._open()

    def _open(self) -> None:
        self._file_size = self.path.stat().st_size
        if self._file_size < 11:
            raise PackagerError(f"pack too small: {self.path}")
        with self.path.open("rb") as fp:
            header = fp.read(11)
            if len(header) != 11 or header[:2] != b"pf":
                raise PackagerError(f"not a PF archive: {self.path}")
            version_ch = chr(header[2])
            if version_ch not in ("2", "6", "8"):
                raise PackagerError(f"unsupported PF version '{version_ch}': {self.path}")
            self.version = version_ch
            self.encrypted = version_ch == "8"
            index_size, file_count = struct.unpack_from("<II", header, 3)
            if (
                index_size <= 4
                or index_size > self._file_size - 7
                or index_size > MAX_PFS_INDEX_BYTES
            ):
                raise PackagerError(f"invalid PF index size ({index_size}): {self.path}")

            fp.seek(7)
            hashed_region = fp.read(index_size)
            if len(hashed_region) != index_size:
                raise PackagerError(f"truncated PF index table: {self.path}")

        if self.encrypted:
            self._key = hashlib.sha1(hashed_region).digest()
        else:
            self._key = b""

        table = hashed_region[4:]
        if file_count > len(table) // 16:
            raise PackagerError(f"corrupt PF file count ({file_count}): {self.path}")

        pos = 0
        tlen = len(table)
        for _ in range(file_count):
            if pos + 4 > tlen:
                break
            name_len = struct.unpack_from("<I", table, pos)[0]
            pos += 4
            if tlen - pos < 12 or name_len > tlen - pos - 12:
                break
            raw_name_bytes = table[pos : pos + name_len]
            pos += name_len
            _pad, offset, size = struct.unpack_from("<III", table, pos)
            pos += 12
            name_str = decode_artemis_text(raw_name_bytes)
            key = _normalize_pack_key(name_str)
            # First record wins (matches src/pack/pf8_reader.cpp).
            self._index.setdefault(key, (offset, size))

    def has(self, name: str) -> bool:
        return _normalize_pack_key(name) in self._index

    def keys(self) -> List[str]:
        return sorted(self._index.keys())

    def read(self, name: str) -> Optional[bytes]:
        entry = self._index.get(_normalize_pack_key(name))
        if entry is None:
            return None
        offset, size = entry
        if offset == 0 or size == 0:
            return b""
        if offset > self._file_size or size > self._file_size - offset:
            return None
        with self.path.open("rb") as fp:
            fp.seek(offset)
            data = fp.read(size)
        if len(data) != size:
            return None
        if self._key:
            key = self._key
            klen = len(key)
            data = bytes(b ^ key[i % klen] for i, b in enumerate(data))
        return data


def decode_artemis_text(raw: bytes) -> str:
    """Decode UTF-8 (with optional BOM) or Shift-JIS / CP932 Artemis text."""
    if raw.startswith(b"\xef\xbb\xbf"):
        return raw.decode("utf-8-sig", errors="replace")
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        pass
    try:
        return raw.decode("cp932")
    except UnicodeDecodeError:
        return raw.decode("cp932", errors="replace")


def parse_ini_text(text: str) -> Dict[str, Dict[str, str]]:
    """Parse Artemis system.ini matching src/config/ini.cpp semantics."""
    sections: Dict[str, Dict[str, str]] = {}
    current: Optional[str] = None
    for raw_line in text.splitlines():
        line = raw_line.strip(" \t\r")
        if not line or line.startswith(";") or line.startswith("#"):
            continue
        if line.startswith("["):
            close = line.find("]")
            if close != -1:
                current = line[1:close].strip(" \t\r").upper()
                sections.setdefault(current, {})
            continue
        if "=" not in line or current is None:
            continue
        key, val = line.split("=", 1)
        key = key.strip(" \t\r").upper()
        val = val.strip(" \t\r")
        if key:
            sections[current][key] = val
    return sections


def _find_loose_file(game_dir: Path, filename_lower: str) -> Optional[Path]:
    direct = game_dir / filename_lower
    if direct.is_file():
        return direct
    try:
        for entry in sorted(game_dir.iterdir(), key=lambda p: p.name.lower()):
            if entry.is_file() and entry.name.lower() == filename_lower:
                return entry
    except OSError:
        return None
    return None


def discover_patch_volumes(base_pack: Path) -> List[Path]:
    """Find `<base_pack.name>.000` .. `.999` patch volumes in ascending numeric order."""
    base_lower = base_pack.name.lower()
    prefix_len = len(base_lower)
    found: List[Tuple[int, Path]] = []
    try:
        entries = list(base_pack.parent.iterdir())
    except OSError:
        return []
    for entry in entries:
        if not entry.is_file():
            continue
        name = entry.name
        if len(name) != prefix_len + 4 or name[prefix_len] != ".":
            continue
        if name[:prefix_len].lower() != base_lower:
            continue
        suffix = name[prefix_len + 1 :]
        if len(suffix) == 3 and suffix.isascii() and suffix.isdigit():
            found.append((int(suffix), entry))
    found.sort(key=lambda item: item[0])
    return [p for _, p in found]


def _read_system_ini_bytes(
    game_dir: Path,
    base_pack: Optional[Path],
    patch_volumes: Sequence[Path],
) -> Tuple[Optional[bytes], str]:
    loose = _find_loose_file(game_dir, "system.ini")
    if loose is not None:
        return loose.read_bytes(), f"loose ({loose.name})"

    if base_pack is None:
        return None, ""

    # Later-pack-wins: check patch volumes from highest index down, then base pack.
    for pack_path in list(reversed(patch_volumes)) + [base_pack]:
        try:
            reader = PfPackReader(pack_path)
            raw = reader.read("system.ini")
            if raw is not None:
                return raw, pack_path.name
        except PackagerError:
            continue
    return None, ""


@dataclass
class GameDiscovery:
    game_dir: Path
    base_pack: Optional[Path]
    patch_volumes: List[Path] = field(default_factory=list)
    loose_only: bool = False
    main_exe: Optional[Path] = None
    ini_source: str = ""
    ini_title: str = ""
    width: int = 0
    height: int = 0
    savepath: str = ""
    pack_version: str = ""


def discover_game(game_input: Path, target_os: str = "windows") -> GameDiscovery:
    """Auto-discover an Artemis game directory (or direct .pfs pack)."""
    resolved = game_input.expanduser().resolve()
    if not resolved.exists():
        raise PackagerError(f"game path does not exist: {game_input}")

    explicit_pack: Optional[Path] = None
    if resolved.is_file():
        if resolved.suffix.lower() != ".pfs":
            raise PackagerError(
                f"expected a game directory or .pfs file, got: {game_input}"
            )
        explicit_pack = resolved
        game_dir = resolved.parent
    elif resolved.is_dir():
        game_dir = resolved
    else:
        raise PackagerError(f"unsupported game path: {game_input}")

    # Find candidate .pfs files first so we can hint preferred exe stems too.
    pfs_files = sorted(
        (
            p
            for p in game_dir.iterdir()
            if p.is_file() and p.suffix.lower() == ".pfs"
        ),
        key=lambda p: p.name.lower(),
    )

    preferred_exe_stems: List[str] = [game_dir.name]
    if explicit_pack is not None:
        preferred_exe_stems.insert(0, explicit_pack.stem)
    elif len(pfs_files) == 1:
        preferred_exe_stems.insert(0, pfs_files[0].stem)
    main_exe = pe_icon.find_main_exe(game_dir, preferred_stems=preferred_exe_stems)

    base_pack: Optional[Path] = explicit_pack
    if base_pack is None and pfs_files:
        by_lower = {p.name.lower(): p for p in pfs_files}
        dirname_pfs = f"{game_dir.name.lower()}.pfs"
        exe_pfs = f"{main_exe.stem.lower()}.pfs" if main_exe is not None else ""
        if "root.pfs" in by_lower:
            base_pack = by_lower["root.pfs"]
        elif dirname_pfs in by_lower:
            base_pack = by_lower[dirname_pfs]
        elif exe_pfs and exe_pfs in by_lower:
            base_pack = by_lower[exe_pfs]
        else:
            # Prefer a .pfs containing system.ini when multiple packs exist.
            for cand in pfs_files:
                try:
                    if PfPackReader(cand).has("system.ini"):
                        base_pack = cand
                        break
                except PackagerError:
                    continue
            if base_pack is None:
                base_pack = pfs_files[0]

    loose_ini = _find_loose_file(game_dir, "system.ini")
    loose_only = False
    if base_pack is None:
        if loose_ini is not None:
            loose_only = True
        else:
            raise PackagerError(
                f"no .pfs archive or loose system.ini found in {game_dir}"
            )

    patch_volumes: List[Path] = []
    pack_version = ""
    if base_pack is not None:
        try:
            pack_version = f"PF{PfPackReader(base_pack).version}"
        except PackagerError as exc:
            raise PackagerError(f"failed to open base pack {base_pack}: {exc}") from exc
        patch_volumes = discover_patch_volumes(base_pack)

    ini_raw, ini_source = _read_system_ini_bytes(game_dir, base_pack, patch_volumes)
    ini_title = ""
    width = 0
    height = 0
    savepath = ""
    if ini_raw is not None:
        sections = parse_ini_text(decode_artemis_text(ini_raw))
        primary = "WINDOWS" if target_os == "windows" else "ANDROID"
        secondary = "ANDROID" if target_os == "windows" else "WINDOWS"

        def get_ini(key: str, extra_sections: Sequence[str] = ()) -> str:
            for sec in (primary, secondary, *extra_sections):
                val = sections.get(sec, {}).get(key, "")
                if val:
                    return val
            return ""

        ini_title = get_ini("TITLE", extra_sections=("SYSTEM", "GAME"))
        savepath = get_ini("SAVEPATH")
        try:
            width = int(get_ini("WIDTH") or "0")
        except ValueError:
            width = 0
        try:
            height = int(get_ini("HEIGHT") or "0")
        except ValueError:
            height = 0

    return GameDiscovery(
        game_dir=game_dir,
        base_pack=base_pack,
        patch_volumes=patch_volumes,
        loose_only=loose_only,
        main_exe=main_exe,
        ini_source=ini_source,
        ini_title=ini_title,
        width=width,
        height=height,
        savepath=savepath,
        pack_version=pack_version,
    )


# ---------------------------------------------------------------------------
# Offline DXBC shader discovery & vkd3d-shader transpilation (--transpile-dxbc)
# ---------------------------------------------------------------------------


@dataclass
class DxbcShaderCandidate:
    vfs_path: str
    source: str
    output_rel_path: str
    size: int
    data: bytes


@dataclass
class DxbcDiscoveryResult:
    candidates: List[DxbcShaderCandidate] = field(default_factory=list)
    skipped_with_fallback: List[Tuple[str, str]] = field(default_factory=list)


def _safe_vfs_rel_path(raw_key: str) -> Optional[str]:
    norm = _normalize_pack_key(raw_key)
    if not norm or norm.startswith("/"):
        return None
    parts = [p for p in norm.split("/") if p and p != "."]
    if not parts or any(p == ".." for p in parts):
        return None
    return "/".join(parts)


def _split_vfs_dir_stem(vfs_path: str) -> Tuple[str, str, str]:
    p = Path(vfs_path)
    parent = p.parent.as_posix()
    if parent == ".":
        parent = ""
    return parent, p.stem.lower(), p.suffix.lower()


def _is_usable_source_shader(ext: str, raw: bytes) -> bool:
    if ext not in USABLE_SOURCE_SHADER_EXTS:
        return False
    if not raw or raw.startswith(DXBC_MAGIC):
        return False
    if len(raw) >= 4 and raw[2:4] == b"\xff\xff":
        return False
    if b"\x00" in raw[:256]:
        return False
    return bool(raw.strip())


def _should_skip_loose_shader_dir(dir_name: str, is_root: bool) -> bool:
    dl = dir_name.lower()
    if dl.startswith(".") or dl.endswith(".app"):
        return True
    if is_root and dl in ("savedata", "save", "__pycache__", ".git"):
        return True
    return False


def discover_dxbc_shaders(discovery: GameDiscovery) -> DxbcDiscoveryResult:
    """Scan game VFS (.pfs patch chain + loose overrides) read-only for DXBC shaders.

    Returns DXBC shaders that lack a usable source (.glsl/.hlsl/.fx/.psh/.vsh)
    fallback, plus the list of DXBC entries skipped because a fallback exists.
    Original .pfs archives and game directories are never modified.
    """
    # Map normalized VFS path -> (source_label, data_bytes) with PackManager precedence:
    # base .pfs < patch .000..999 < loose files on disk.
    effective_files: Dict[str, Tuple[str, bytes]] = {}

    pack_chain: List[Path] = []
    if discovery.base_pack is not None:
        pack_chain.append(discovery.base_pack)
        pack_chain.extend(discovery.patch_volumes)

    for pack_path in pack_chain:
        try:
            reader = PfPackReader(pack_path)
        except PackagerError:
            continue
        for key in reader.keys():
            safe_key = _safe_vfs_rel_path(key)
            if safe_key is None:
                continue
            ext = Path(safe_key).suffix.lower()
            if ext not in SHADER_SCAN_EXTS:
                continue
            entry = reader._index.get(key)
            if entry is None or entry[1] > MAX_SHADER_BYTES:
                continue
            raw = reader.read(key)
            if raw is None:
                continue
            effective_files[safe_key] = (pack_path.name, raw)

    # Loose files on disk override packed entries.
    if discovery.game_dir.is_dir():
        base_resolved = discovery.game_dir.resolve()
        for dirpath, dirnames, filenames in os.walk(base_resolved):
            cur = Path(dirpath)
            rel_dir = cur.relative_to(base_resolved)
            is_root = len(rel_dir.parts) == 0
            dirnames[:] = sorted(
                d for d in dirnames if not _should_skip_loose_shader_dir(d, is_root)
            )
            for fn in sorted(filenames):
                if fn.startswith("."):
                    continue
                ext = Path(fn).suffix.lower()
                if ext not in SHADER_SCAN_EXTS:
                    continue
                full = cur / fn
                if not full.is_file():
                    continue
                try:
                    if full.stat().st_size > MAX_SHADER_BYTES:
                        continue
                    raw = full.read_bytes()
                except OSError:
                    continue
                rel_posix = (rel_dir / fn).as_posix()
                safe_key = _safe_vfs_rel_path(rel_posix)
                if safe_key is None:
                    continue
                effective_files[safe_key] = ("loose", raw)

    # First pass: collect all usable source shader fallbacks keyed by (parent_dir, stem).
    usable_sources: Dict[Tuple[str, str], str] = {}
    dxbc_entries: List[Tuple[str, str, bytes]] = []
    for vfs_path in sorted(effective_files):
        source_label, raw = effective_files[vfs_path]
        parent_dir, stem, ext = _split_vfs_dir_stem(vfs_path)
        if raw.startswith(DXBC_MAGIC):
            dxbc_entries.append((vfs_path, source_label, raw))
        elif _is_usable_source_shader(ext, raw):
            key = (parent_dir, stem)
            # Prefer .glsl fallback if multiple source extensions exist.
            if key not in usable_sources or ext == ".glsl":
                usable_sources[key] = vfs_path

    # Second pass: filter out DXBC shaders that already have a usable source fallback.
    need_transpile: List[Tuple[str, str, bytes]] = []
    skipped: List[Tuple[str, str]] = []
    for vfs_path, source_label, raw in dxbc_entries:
        parent_dir, stem, _ext = _split_vfs_dir_stem(vfs_path)
        fallback = usable_sources.get((parent_dir, stem))
        if fallback is None and parent_dir:
            parts = parent_dir.split("/")
            if parts[-1] in ("dx11", "d3d11"):
                grandparent = "/".join(parts[:-1])
                fallback = usable_sources.get((grandparent, stem))
        if fallback is not None:
            skipped.append((vfs_path, fallback))
        else:
            need_transpile.append((vfs_path, source_label, raw))

    # Resolve sidecar output paths inside Contents/Resources/shaders/:
    # default `<dir>/<stem>.glsl`; if two DXBC files in the same dir collide on
    # stem, disambiguate with `<vfs_path>.glsl` (both probed by Compositor::LoadShader).
    stem_counts: Dict[Tuple[str, str], int] = {}
    for vfs_path, _src, _raw in need_transpile:
        parent_dir, stem, _ext = _split_vfs_dir_stem(vfs_path)
        stem_counts[(parent_dir, stem)] = stem_counts.get((parent_dir, stem), 0) + 1

    candidates: List[DxbcShaderCandidate] = []
    for vfs_path, source_label, raw in need_transpile:
        parent_dir, stem, _ext = _split_vfs_dir_stem(vfs_path)
        if stem_counts[(parent_dir, stem)] > 1:
            out_rel = f"{vfs_path}.glsl"
        else:
            out_rel = f"{parent_dir}/{stem}.glsl" if parent_dir else f"{stem}.glsl"
        candidates.append(
            DxbcShaderCandidate(
                vfs_path=vfs_path,
                source=source_label,
                output_rel_path=out_rel,
                size=len(raw),
                data=raw,
            )
        )

    return DxbcDiscoveryResult(candidates=candidates, skipped_with_fallback=skipped)


def resolve_vkd3d_shader(explicit_path: Optional[str] = None) -> Path:
    """Locate local `vkd3d-shader` (or `vkd3d-compiler`) executable, else fail with hint."""
    env_override = os.environ.get("ARTC_VKD3D_SHADER", "").strip()
    chosen = explicit_path or (env_override if env_override else None)
    if chosen:
        p = Path(chosen).expanduser().resolve()
        if not p.is_file() or not os.access(p, os.X_OK):
            raise PackagerError(
                f"vkd3d-shader binary is not executable or does not exist: {p}"
            )
        return p

    for exe_name in ("vkd3d-shader", "vkd3d-compiler"):
        found = shutil.which(exe_name)
        if found:
            return Path(found).resolve()

    raise PackagerError(
        "vkd3d-shader executable not found in PATH (required for --transpile-dxbc).\n"
        "Install WineHQ vkd3d to provide `vkd3d-shader` / `vkd3d-compiler`:\n"
        "  - macOS: build/install WineHQ vkd3d (https://gitlab.winehq.org/wine/vkd3d)\n"
        "  - Linux (Debian/Ubuntu): sudo apt install vkd3d-compiler\n"
        "Or pass --vkd3d-shader /path/to/vkd3d-shader (or set ARTC_VKD3D_SHADER)."
    )


def transpile_dxbc_shaders(
    candidates: Sequence[DxbcShaderCandidate],
    override_dir: Path,
    vkd3d_shader_bin: Path,
) -> List[Path]:
    """Offline-transpile DXBC blobs to GLSL under override_dir without touching .pfs."""
    if not candidates:
        return []

    override_dir.mkdir(parents=True, exist_ok=True)
    override_root = override_dir.resolve()
    written: List[Path] = []

    with tempfile.TemporaryDirectory(prefix="artemis-dxbc-") as tmp_dir:
        tmp_root = Path(tmp_dir)
        for idx, cand in enumerate(candidates):
            in_path = tmp_root / f"shader_{idx}.dxbc"
            in_path.write_bytes(cand.data)

            out_path = (override_dir / cand.output_rel_path).resolve()
            if override_root != out_path and override_root not in out_path.parents:
                raise PackagerError(
                    f"refusing to write transpiled shader outside override dir: {cand.output_rel_path}"
                )
            out_path.parent.mkdir(parents=True, exist_ok=True)

            cmd = [
                str(vkd3d_shader_bin),
                "--target",
                "glsl",
                "-o",
                str(out_path),
                str(in_path),
            ]
            res = subprocess.run(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            if res.returncode != 0:
                detail = (res.stderr or res.stdout).strip() or f"exit {res.returncode}"
                raise PackagerError(
                    f"vkd3d-shader failed for '{cand.vfs_path}' ({cand.source}): {detail}"
                )
            if not out_path.is_file() and res.stdout.strip():
                out_path.write_text(res.stdout, encoding="utf-8")
            if not out_path.is_file() or out_path.stat().st_size == 0:
                raise PackagerError(
                    f"vkd3d-shader produced empty output for '{cand.vfs_path}'"
                )
            written.append(out_path)

    return written


def sanitize_bundle_stem(name: str) -> str:
    """Make a safe macOS .app bundle directory stem from a display name."""
    cleaned = re.sub(r'[/\\:\x00-\x1f]+', "-", name).strip(" .")
    return cleaned or "ArtemisGame"


def make_bundle_id_slug(*candidates: str) -> str:
    """Create a valid Apple CFBundleIdentifier slug ([a-z0-9-]+)."""
    for cand in candidates:
        if not cand:
            continue
        ascii_only = cand.encode("ascii", errors="ignore").decode("ascii").lower()
        slug = re.sub(r"[^a-z0-9]+", "-", ascii_only).strip("-")
        if slug:
            return slug
    seed = "|".join(c for c in candidates if c) or "artemis"
    digest = hashlib.sha1(seed.encode("utf-8")).hexdigest()[:8]
    return f"game-{digest}"


def resolve_binary_path(
    explicit_binary: Optional[str],
    build_dir: Optional[str],
    dry_run: bool,
) -> Tuple[Optional[Path], Optional[Path]]:
    """Locate prebuilt artemis-mac binary or determine build dir for auto-build.

    Returns (binary_path_if_found, planned_build_dir_if_autobuild_needed).
    """
    if explicit_binary:
        p = Path(explicit_binary).expanduser().resolve()
        if not p.is_file():
            raise PackagerError(f"--binary does not exist: {p}")
        return p, None

    candidates: List[Path] = []
    resolved_build_dir: Path
    if build_dir:
        resolved_build_dir = Path(build_dir).expanduser().resolve()
        candidates.append(resolved_build_dir / "artemis-mac")
    else:
        resolved_build_dir = REPO_ROOT / "build-macos"
        candidates.append(REPO_ROOT / "build-macos" / "artemis-mac")
        candidates.append(REPO_ROOT / "build-henpri" / "artemis-mac")
        candidates.append(REPO_ROOT / "bin" / "artemis-mac")

    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand.resolve(), None

    build_script = TOOLS_DIR / "build-macos.sh"
    if not build_script.is_file() or not (REPO_ROOT / "CMakeLists.txt").is_file():
        raise PackagerError(
            "artemis-mac binary not found and source tree/build script is unavailable "
            "for auto-build; pass --binary"
        )

    if dry_run:
        return None, resolved_build_dir
    print(f"[build] artemis-mac not found; building via {build_script} -> {resolved_build_dir}")
    cmd = ["bash", str(build_script), "--build-dir", str(resolved_build_dir)]
    res = subprocess.run(cmd)
    if res.returncode != 0:
        raise PackagerError(f"auto-build via {build_script} failed (exit {res.returncode})")
    built = resolved_build_dir / "artemis-mac"
    if not built.is_file() or not os.access(built, os.X_OK):
        raise PackagerError(f"build finished without executable: {built}")
    return built.resolve(), None


def render_info_plist(
    app_name: str,
    bundle_id: str,
    version: str,
    has_icon: bool,
    min_system_version: str = DEFAULT_MIN_MACOS_VERSION,
) -> bytes:
    """Build valid XML Info.plist bytes using plistlib."""
    plist: Dict[str, object] = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleDisplayName": app_name,
        "CFBundleExecutable": "run",
        "CFBundleIdentifier": bundle_id,
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": app_name,
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": version,
        "LSMinimumSystemVersion": min_system_version,
        "NSHighResolutionCapable": True,
        "NSSupportsAutomaticGraphicsSwitching": True,
    }
    if has_icon:
        plist["CFBundleIconFile"] = "AppIcon"
    return plistlib.dumps(plist, fmt=plistlib.FMT_XML, sort_keys=True)


def render_launcher_script(
    app_name: str,
    game_dir: Path,
    target_os: str,
    save_dir: Optional[str],
) -> str:
    """Generate a Bash 3.2-safe, portable Contents/MacOS/run launcher script."""
    q_app = shlex.quote(app_name)
    q_game = shlex.quote(str(game_dir))
    q_os = shlex.quote(target_os)
    q_save = shlex.quote(save_dir) if save_dir else "''"

    return (
        "#!/usr/bin/env bash\n"
        "# Generated by tools/artemis-pack-macos.py — compatible with macOS Bash 3.2.\n"
        "set -eu\n\n"
        'export PATH="${PATH:-/usr/bin:/bin:/usr/sbin:/sbin}"\n'
        f"DEFAULT_APP_NAME={q_app}\n"
        'if [ -z "${ARTC_APP_NAME:-}" ]; then\n'
        '    export ARTC_APP_NAME="$DEFAULT_APP_NAME"\n'
        "fi\n\n"
        'MACOS_DIR=$(cd "$(dirname "$0")" && pwd)\n'
        'SHADER_OVERRIDE_DIR="$MACOS_DIR/../Resources/shaders"\n'
        'if [ -z "${ARTC_SHADER_OVERRIDE_DIR:-}" ] && [ -d "$SHADER_OVERRIDE_DIR" ]; then\n'
        '    export ARTC_SHADER_OVERRIDE_DIR="$SHADER_OVERRIDE_DIR"\n'
        "fi\n"
        'APP_DIR_LOGICAL=$(cd "$MACOS_DIR/../.." && pwd)\n'
        'APP_DIR_PHYSICAL=$(cd "$MACOS_DIR/../.." && pwd -P)\n'
        'APP_PARENT_LOGICAL=$(dirname "$APP_DIR_LOGICAL")\n'
        'APP_PARENT_PHYSICAL=$(dirname "$APP_DIR_PHYSICAL")\n\n'
        f"DEFAULT_GAME_DIR={q_game}\n"
        f"TARGET_OS={q_os}\n"
        f"DEFAULT_SAVE_DIR={q_save}\n\n"
        "has_game_data() {\n"
        '    local dir="$1"\n'
        '    [ -d "$dir" ] || return 1\n'
        '    if [ -f "$dir/system.ini" ] || [ -f "$dir/SYSTEM.INI" ] || [ -f "$dir/System.ini" ]; then\n'
        "        return 0\n"
        "    fi\n"
        "    local f\n"
        '    for f in "$dir"/*.pfs "$dir"/*.PFS; do\n'
        '        if [ -f "$f" ]; then\n'
        "            return 0\n"
        "        fi\n"
        "    done\n"
        "    return 1\n"
        "}\n\n"
        'GAME_DIR=""\n'
        'if has_game_data "$APP_PARENT_LOGICAL"; then\n'
        '    GAME_DIR="$APP_PARENT_LOGICAL"\n'
        'elif [ "$APP_PARENT_PHYSICAL" != "$APP_PARENT_LOGICAL" ] && has_game_data "$APP_PARENT_PHYSICAL"; then\n'
        '    GAME_DIR="$APP_PARENT_PHYSICAL"\n'
        "else\n"
        '    GAME_DIR="$DEFAULT_GAME_DIR"\n'
        "fi\n\n"
        "HAS_SAVE_DIR_ARG=0\n"
        "HAS_OS_ARG=0\n"
        "HAS_PSN_ARG=0\n"
        "HAS_HELP_ARG=0\n"
        "IS_HEADLESS=0\n"
        'if { [ -n "${ARTC_NONINTERACTIVE:-}" ] && [ "${ARTC_NONINTERACTIVE}" != "0" ]; } || '
        '[ "${ARTC_FIXED_CLOCK:-0}" = "1" ] || '
        '[ -n "${ARTC_NO_PRESENT:-}" ] || [ -n "${CI:-}" ]; then\n'
        "    IS_HEADLESS=1\n"
        "fi\n"
        'if [ "$#" -gt 0 ]; then\n'
        '    for arg in "$@"; do\n'
        '        case "$arg" in\n'
        "            -psn_*) HAS_PSN_ARG=1 ;;\n"
        "            -h|--help) HAS_HELP_ARG=1 ;;\n"
        "            --save-dir) HAS_SAVE_DIR_ARG=1 ;;\n"
        "            --os) HAS_OS_ARG=1 ;;\n"
        "            --frames|--exit-at-frame|--snapshot|--snap-window|--tap|--key|"
        "--hover|--flick|--calllua|--savetag|--load-slot|--movie|--dump-layers|--ui-dump)\n"
        "                IS_HEADLESS=1 ;;\n"
        "        esac\n"
        "    done\n"
        "fi\n\n"
        'if [ "$HAS_HELP_ARG" -eq 1 ]; then\n'
        '    exec "$MACOS_DIR/artemis-mac" --help\n'
        "fi\n\n"
        "IS_INTERACTIVE=0\n"
        'if [ "$IS_HEADLESS" -eq 0 ] && [ "$(uname -s)" = "Darwin" ]; then\n'
        '    if [ "$HAS_PSN_ARG" -eq 1 ]; then\n'
        "        IS_INTERACTIVE=1\n"
        "    else\n"
        '        case "${XPC_SERVICE_NAME:-}" in\n'
        "            application.*) IS_INTERACTIVE=1 ;;\n"
        "        esac\n"
        "    fi\n"
        '    if [ "$IS_INTERACTIVE" -eq 0 ] && [ -t 0 ] && [ -t 2 ] && '
        '[ -z "${SSH_CONNECTION:-}" ] && [ -z "${SSH_TTY:-}" ]; then\n'
        "        IS_INTERACTIVE=1\n"
        "    fi\n"
        "fi\n\n"
        'if [ "$HAS_PSN_ARG" -eq 1 ] && [ "$IS_INTERACTIVE" -eq 1 ]; then\n'
        "    export ARTC_LAUNCHED_FROM_FINDER=1\n"
        "fi\n\n"
        "ARGS=()\n"
        'if [ ! -e "$GAME_DIR" ]; then\n'
        "    printf 'Artemis launcher: game data directory not found: %s\\n' \"$GAME_DIR\" >&2\n"
        '    if [ "$IS_INTERACTIVE" -eq 0 ]; then\n'
        "        exit 1\n"
        "    fi\n"
        '    if [ -x "$MACOS_DIR/artemis-mac" ]; then\n'
        '        ARGS+=(--missing-game-dir "$GAME_DIR")\n'
        "    else\n"
        '        if command -v osascript >/dev/null 2>&1; then\n'
        '            osascript - "$DEFAULT_APP_NAME" "$GAME_DIR" <<\'APPLESCRIPT\' >/dev/null 2>&1 || true\n'
        "on run argv\n"
        "    set appTitle to item 1 of argv\n"
        "    set missingDir to item 2 of argv\n"
        '    display alert appTitle message ("Game data directory not found: " & missingDir) as critical buttons {"OK"} default button "OK"\n'
        "end run\n"
        "APPLESCRIPT\n"
        "        fi\n"
        "        exit 1\n"
        "    fi\n"
        "else\n"
        '    ARGS+=("$GAME_DIR")\n'
        "fi\n\n"
        'if [ "$HAS_OS_ARG" -eq 0 ]; then\n'
        '    ARGS+=(--os "$TARGET_OS")\n'
        "fi\n"
        'if [ -n "$DEFAULT_SAVE_DIR" ] && [ "$HAS_SAVE_DIR_ARG" -eq 0 ]; then\n'
        '    ARGS+=(--save-dir "$DEFAULT_SAVE_DIR")\n'
        "fi\n"
        'if [ "$#" -gt 0 ]; then\n'
        '    for arg in "$@"; do\n'
        '        case "$arg" in\n'
        "            -psn_*) continue ;;\n"
        "        esac\n"
        '        ARGS+=("$arg")\n'
        "    done\n"
        "fi\n\n"
        'exec "$MACOS_DIR/artemis-mac" "${ARGS[@]+"${ARGS[@]}"}"\n'
    )


# ---------------------------------------------------------------------------
# Mach-O dylib discovery, recursive bundling, relocation & codesign
# ---------------------------------------------------------------------------


@dataclass
class MachOInfo:
    install_id: Optional[str] = None
    deps: List[Tuple[str, bool]] = field(default_factory=list)  # (path, is_weak)
    rpaths: List[str] = field(default_factory=list)
    min_macos_version: Optional[str] = None


def parse_macos_version(ver: str) -> Optional[Tuple[int, int, int]]:
    """Parse a macOS version string like '12', '12.0', or '14.2.1' to (maj, min, patch)."""
    cleaned = ver.strip()
    if not cleaned:
        return None
    parts = cleaned.split(".")
    if not (1 <= len(parts) <= 3):
        return None
    nums: List[int] = []
    for p in parts:
        if not p.isascii() or not p.isdigit():
            return None
        nums.append(int(p))
    while len(nums) < 3:
        nums.append(0)
    return (nums[0], nums[1], nums[2])


def format_macos_version(parts: Tuple[int, int, int]) -> str:
    maj, minor, patch = parts
    return f"{maj}.{minor}.{patch}" if patch else f"{maj}.{minor}"


def is_macho_file(path: Path) -> bool:
    """Return True if path begins with a Mach-O or universal FAT magic header."""
    try:
        with path.open("rb") as fp:
            magic = fp.read(4)
        return magic in MACHO_MAGICS
    except OSError:
        return False


def _is_system_lib(ref: str) -> bool:
    return any(ref.startswith(prefix) for prefix in SYSTEM_LIB_PREFIXES)


def _run_checked(cmd: Sequence[str], label: str) -> subprocess.CompletedProcess[str]:
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        detail = (res.stderr or res.stdout).strip()
        raise PackagerError(f"{label} failed ({' '.join(cmd)}): {detail}")
    return res


def parse_macho_load_commands_text(text: str) -> MachOInfo:
    """Parse `otool -l` output for dylib refs, rpaths, and minimum macOS version."""
    info = MachOInfo()
    seen_deps: set[str] = set()
    seen_rpaths: set[str] = set()
    best_min_ver: Optional[Tuple[int, int, int]] = None

    current_cmd = ""
    current_platform = ""
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("cmd "):
            current_cmd = line.split(None, 1)[1].strip()
            current_platform = ""
        elif line.startswith("platform ") and current_cmd == "LC_BUILD_VERSION":
            current_platform = line.split(None, 1)[1].strip().lower()
        elif line.startswith("minos ") and current_cmd == "LC_BUILD_VERSION":
            # Only inspect macOS platform (1 / MACOS); ignore iOS/Catalyst if ever present.
            if current_platform in ("", "1", "macos"):
                ver_tok = line.split(None, 1)[1].strip().split()[0]
                parsed = parse_macos_version(ver_tok)
                if parsed is not None and (best_min_ver is None or parsed > best_min_ver):
                    best_min_ver = parsed
        elif line.startswith("version ") and current_cmd == "LC_VERSION_MIN_MACOSX":
            ver_tok = line.split(None, 1)[1].strip().split()[0]
            parsed = parse_macos_version(ver_tok)
            if parsed is not None and (best_min_ver is None or parsed > best_min_ver):
                best_min_ver = parsed
        elif line.startswith("name ") and current_cmd in (
            "LC_ID_DYLIB",
            "LC_LOAD_DYLIB",
            "LC_LOAD_WEAK_DYLIB",
            "LC_REEXPORT_DYLIB",
            "LC_LAZY_LOAD_DYLIB",
            "LC_LOAD_UPWARD_DYLIB",
        ):
            # Format: `name /path/to/lib.dylib (offset 24)`
            val = line[5:]
            idx = val.rfind(" (offset ")
            if idx != -1:
                val = val[:idx]
            val = val.strip()
            if current_cmd == "LC_ID_DYLIB":
                info.install_id = val
            elif val and val not in seen_deps:
                seen_deps.add(val)
                info.deps.append((val, current_cmd == "LC_LOAD_WEAK_DYLIB"))
        elif line.startswith("path ") and current_cmd == "LC_RPATH":
            val = line[5:]
            idx = val.rfind(" (offset ")
            if idx != -1:
                val = val[:idx]
            val = val.strip()
            if val and val not in seen_rpaths:
                seen_rpaths.add(val)
                info.rpaths.append(val)
    if best_min_ver is not None:
        info.min_macos_version = format_macos_version(best_min_ver)
    return info


def parse_macho_load_commands(path: Path) -> MachOInfo:
    """Parse LC_ID_DYLIB, LC_LOAD*_DYLIB, LC_RPATH, and min macOS version via `otool -l`."""
    res = _run_checked(["otool", "-l", str(path)], f"otool -l {path.name}")
    return parse_macho_load_commands_text(res.stdout)


def compute_min_macos_version(
    macho_paths: Sequence[Path],
    floor: str = DEFAULT_MIN_MACOS_VERSION,
) -> Tuple[str, Optional[Path]]:
    """Return the highest minimum macOS version required across Mach-O binaries (>= floor)."""
    floor_tuple = parse_macos_version(floor) or (11, 0, 0)
    best_ver = floor_tuple
    best_src: Optional[Path] = None
    if not shutil.which("otool"):
        return format_macos_version(best_ver), best_src
    for path in macho_paths:
        if not path.is_file() or not is_macho_file(path):
            continue
        info = parse_macho_load_commands(path)
        if not info.min_macos_version:
            continue
        parsed = parse_macos_version(info.min_macos_version)
        if parsed is not None and parsed > best_ver:
            best_ver = parsed
            best_src = path
    return format_macos_version(best_ver), best_src


def _discover_transitive_macho_paths(orig_exe_path: Path) -> List[Path]:
    """Read-only BFS over non-system transitive dylibs for planning min macOS version."""
    if not shutil.which("otool") or not is_macho_file(orig_exe_path):
        return []
    fallback_dirs = _homebrew_fallback_dirs()
    exe_info = parse_macho_load_commands(orig_exe_path)
    seen_real: set[Path] = {orig_exe_path.resolve()}
    result: List[Path] = [orig_exe_path]
    queue: deque[Tuple[Path, Path]] = deque()

    def enqueue(resolved: Path) -> None:
        real = resolved.resolve()
        if real in seen_real:
            return
        seen_real.add(real)
        result.append(real)
        queue.append((resolved, real))

    for dep_ref, _is_weak in exe_info.deps:
        if _is_system_lib(dep_ref):
            continue
        resolved = _resolve_dylib_ref(
            dep_ref, orig_exe_path, exe_info.rpaths, orig_exe_path, exe_info.rpaths, fallback_dirs
        )
        if resolved is not None:
            enqueue(resolved)

    while queue:
        src_ref, real_path = queue.popleft()
        info = parse_macho_load_commands(real_path)
        for dep_ref, _is_weak in info.deps:
            if _is_system_lib(dep_ref):
                continue
            if info.install_id and dep_ref == info.install_id:
                continue
            resolved = _resolve_dylib_ref(
                dep_ref, src_ref, info.rpaths, orig_exe_path, exe_info.rpaths, fallback_dirs
            )
            if resolved is not None:
                enqueue(resolved)
    return result


def _otool_linked_libs(path: Path) -> List[str]:
    """Return every dependency path reported by `otool -L` (excluding own header)."""
    res = _run_checked(["otool", "-L", str(path)], f"otool -L {path.name}")
    lines = res.stdout.splitlines()
    libs: List[str] = []
    for line in lines[1:]:
        stripped = line.strip()
        if not stripped:
            continue
        idx = stripped.rfind(" (compatibility version ")
        if idx != -1:
            stripped = stripped[:idx].strip()
        libs.append(stripped)
    return libs


def _homebrew_fallback_dirs() -> List[Path]:
    dirs: List[Path] = []
    for base in ("/opt/homebrew/lib", "/usr/local/lib"):
        p = Path(base)
        if p.is_dir():
            dirs.append(p)
    for pattern in ("/opt/homebrew/opt/*/lib", "/usr/local/opt/*/lib"):
        for match in sorted(glob.glob(pattern)):
            p = Path(match)
            if p.is_dir():
                dirs.append(p)
    return dirs


def _resolve_dylib_ref(
    ref: str,
    owner_src: Path,
    owner_rpaths: Sequence[str],
    exe_src: Path,
    exe_rpaths: Sequence[str],
    fallback_dirs: Sequence[Path],
) -> Optional[Path]:
    """Resolve a Mach-O dependency reference to an on-disk file path."""
    if ref.startswith("/"):
        cand = Path(ref)
        return cand if cand.exists() else None

    owner_dirs = [owner_src.parent]
    real_parent = owner_src.resolve().parent
    if real_parent != owner_src.parent:
        owner_dirs.append(real_parent)

    exe_dirs = [exe_src.parent]
    real_exe_parent = exe_src.resolve().parent
    if real_exe_parent != exe_src.parent:
        exe_dirs.append(real_exe_parent)

    if ref.startswith("@loader_path/"):
        rel = ref[len("@loader_path/") :]
        for d in owner_dirs:
            cand = d / rel
            if cand.exists():
                return cand
        for d in fallback_dirs:
            cand = d / Path(rel).name
            if cand.exists():
                return cand
        return None

    if ref.startswith("@executable_path/"):
        rel = ref[len("@executable_path/") :]
        for d in exe_dirs:
            cand = d / rel
            if cand.exists():
                return cand
        for d in fallback_dirs:
            cand = d / Path(rel).name
            if cand.exists():
                return cand
        return None

    if ref.startswith("@rpath/"):
        rel = ref[len("@rpath/") :]
        for rp in list(owner_rpaths) + list(exe_rpaths):
            expanded: List[Path] = []
            if rp.startswith("@loader_path"):
                tail = rp[len("@loader_path") :].lstrip("/")
                expanded.extend((d / tail) if tail else d for d in owner_dirs)
            elif rp.startswith("@executable_path"):
                tail = rp[len("@executable_path") :].lstrip("/")
                expanded.extend((d / tail) if tail else d for d in exe_dirs)
            else:
                expanded.append(Path(rp))
            for base in expanded:
                cand = base / rel
                if cand.exists():
                    return cand
        for d in owner_dirs + list(fallback_dirs):
            cand = d / rel
            if cand.exists():
                return cand
            cand2 = d / Path(rel).name
            if cand2.exists():
                return cand2
        return None

    # Bare relative name fallback
    for d in owner_dirs + list(fallback_dirs):
        cand = d / ref
        if cand.exists():
            return cand
    return None


def _remove_signature_if_present(macho: Path) -> None:
    if shutil.which("codesign"):
        subprocess.run(
            ["codesign", "--remove-signature", str(macho)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


def _is_stale_rpath(rp: str, *, allow_frameworks: bool = True) -> bool:
    if any(sub in rp for sub in FORBIDDEN_BUNDLED_SUBSTRINGS):
        return True
    if rp.startswith("/") and not _is_system_lib(rp):
        return True
    if (
        rp in ("@loader_path", "@executable_path")
        or rp.startswith("@loader_path/")
        or rp.startswith("@executable_path/")
    ):
        if not allow_frameworks or "Frameworks" not in rp:
            return True
    return False


def binary_has_relative_dylib_deps(binary_path: Path) -> List[str]:
    """Return non-system relative dylib refs on binary_path that would dangle if copied alone."""
    if not binary_path.is_file() or not is_macho_file(binary_path) or not shutil.which("otool"):
        return []
    info = parse_macho_load_commands(binary_path)
    has_relative_rpath = any(
        rp in ("@loader_path", "@executable_path")
        or rp.startswith("@loader_path/")
        or rp.startswith("@executable_path/")
        for rp in info.rpaths
    )
    relative_deps: List[str] = []
    for dep_ref, _is_weak in info.deps:
        if _is_system_lib(dep_ref):
            continue
        if dep_ref.startswith("@executable_path/") or dep_ref.startswith("@loader_path/"):
            relative_deps.append(dep_ref)
        elif dep_ref.startswith("@rpath/") and has_relative_rpath:
            relative_deps.append(dep_ref)
    return relative_deps


def _collect_and_relocate_machos(
    exe_pairs: Sequence[Tuple[Path, Path]],
    lib_dir: Path,
    exe_rel_prefix: str,
    *,
    allow_frameworks_rpath: bool = True,
) -> List[Path]:
    """Collect transitive non-system dylibs for exe_pairs into lib_dir and rewrite load paths."""
    for tool in ("otool", "install_name_tool"):
        if not shutil.which(tool):
            raise PackagerError(f"Mach-O dylib bundling requires macOS tool '{tool}'")

    fallback_dirs = _homebrew_fallback_dirs()

    # Map canonical real_path -> bundled filename inside lib_dir
    real_to_name: Dict[Path, str] = {}
    used_names: Dict[str, Path] = {}
    # Queue of (original_ref_path, canonical_real_path, origin_exe_src, origin_exe_rpaths) for BFS
    queue: deque[Tuple[Path, Path, Path, Sequence[str]]] = deque()
    # Map target Mach-O path -> (is_dylib, bundled_name, orig_id, [(old_ref, dep_name)], stale_rpaths)
    rewrite_plan: Dict[
        Path, Tuple[bool, str, Optional[str], List[Tuple[str, str]], List[str]]
    ] = {}

    def register_dylib(
        resolved_path: Path,
        origin_exe: Path,
        origin_rpaths: Sequence[str],
    ) -> str:
        real = resolved_path.resolve()
        existing = real_to_name.get(real)
        if existing is not None:
            return existing
        name = real.name
        if name in used_names and used_names[name] != real:
            stem = real.stem
            suffix = real.suffix
            tag = hashlib.sha1(str(real).encode("utf-8")).hexdigest()[:6]
            name = f"{stem}_{tag}{suffix}"
        real_to_name[real] = name
        used_names[name] = real
        lib_dir.mkdir(parents=True, exist_ok=True)
        dst = lib_dir / name
        if not (dst.exists() and dst.resolve() == real):
            shutil.copyfile(real, dst)
        os.chmod(dst, 0o755)
        queue.append((resolved_path, real, origin_exe, origin_rpaths))
        return name

    # 1. Process all root executable dependencies before modifying any Mach-O in place.
    for orig_exe_path, dst_exe_path in exe_pairs:
        exe_info = parse_macho_load_commands(orig_exe_path)
        exe_changes: List[Tuple[str, str]] = []
        for dep_ref, is_weak in exe_info.deps:
            if _is_system_lib(dep_ref):
                continue
            resolved = _resolve_dylib_ref(
                dep_ref,
                orig_exe_path,
                exe_info.rpaths,
                orig_exe_path,
                exe_info.rpaths,
                fallback_dirs,
            )
            if resolved is None:
                if is_weak:
                    continue
                raise PackagerError(
                    f"could not resolve dependency '{dep_ref}' of {orig_exe_path}"
                )
            dep_name = register_dylib(resolved, orig_exe_path, exe_info.rpaths)
            exe_changes.append((dep_ref, dep_name))

        rewrite_plan[dst_exe_path] = (
            False,
            dst_exe_path.name,
            exe_info.install_id,
            exe_changes,
            [
                rp
                for rp in exe_info.rpaths
                if _is_stale_rpath(rp, allow_frameworks=allow_frameworks_rpath)
            ],
        )

    # 2. BFS over all transitive dylib dependencies.
    while queue:
        src_ref_path, real_path, origin_exe, origin_rpaths = queue.popleft()
        bundled_name = real_to_name[real_path]
        dst_path = lib_dir / bundled_name
        info = parse_macho_load_commands(real_path)

        dep_changes: List[Tuple[str, str]] = []
        for dep_ref, is_weak in info.deps:
            if _is_system_lib(dep_ref):
                continue
            # Self-reference edge case
            if info.install_id and dep_ref == info.install_id:
                dep_changes.append((dep_ref, bundled_name))
                continue
            resolved = _resolve_dylib_ref(
                dep_ref,
                src_ref_path,
                info.rpaths,
                origin_exe,
                origin_rpaths,
                fallback_dirs,
            )
            if resolved is None:
                if is_weak:
                    continue
                raise PackagerError(
                    f"could not resolve transitive dependency '{dep_ref}' of {real_path}"
                )
            dep_name = register_dylib(resolved, origin_exe, origin_rpaths)
            dep_changes.append((dep_ref, dep_name))

        rewrite_plan[dst_path] = (
            True,
            bundled_name,
            info.install_id,
            dep_changes,
            [
                rp
                for rp in info.rpaths
                if _is_stale_rpath(rp, allow_frameworks=allow_frameworks_rpath)
            ],
        )

    # 3. Apply install_name_tool rewrites to every bundled dylib & executable.
    for target_path, (
        is_dylib,
        bundled_name,
        orig_install_id,
        changes,
        stale_rpaths,
    ) in rewrite_plan.items():
        cmd: List[str] = ["install_name_tool"]
        if is_dylib:
            target_id = f"@loader_path/{bundled_name}"
            if orig_install_id != target_id:
                cmd.extend(["-id", target_id])
        seen_old: set[str] = set()
        for old_ref, dep_name in changes:
            if old_ref in seen_old:
                continue
            seen_old.add(old_ref)
            new_ref = (
                f"@loader_path/{dep_name}"
                if is_dylib
                else f"{exe_rel_prefix}{dep_name}"
            )
            if old_ref != new_ref:
                cmd.extend(["-change", old_ref, new_ref])
        for rp in stale_rpaths:
            cmd.extend(["-delete_rpath", rp])
        if len(cmd) > 1:
            _remove_signature_if_present(target_path)
            cmd.append(str(target_path))
            _run_checked(cmd, f"install_name_tool {target_path.name}")

        # Strip any duplicate identical stale LC_RPATH entries cleanly.
        for _ in range(8):
            post_info = parse_macho_load_commands(target_path)
            remaining = [
                rp
                for rp in post_info.rpaths
                if _is_stale_rpath(rp, allow_frameworks=allow_frameworks_rpath)
            ]
            if not remaining:
                break
            _remove_signature_if_present(target_path)
            rp_cmd = ["install_name_tool"]
            for rp in remaining:
                rp_cmd.extend(["-delete_rpath", rp])
            rp_cmd.append(str(target_path))
            _run_checked(rp_cmd, f"install_name_tool delete_rpath {target_path.name}")

    if not lib_dir.is_dir():
        return []
    return sorted(
        p for p in lib_dir.iterdir() if p.is_file() and not p.is_symlink() and is_macho_file(p)
    )


def _verify_relocated_machos(
    exe_paths: Sequence[Path],
    lib_dir: Path,
    exe_rel_prefix: str,
    *,
    allow_frameworks_rpath: bool = True,
    extra_machos: Sequence[Path] = (),
) -> None:
    """Assert zero /opt/homebrew or /usr/local refs and valid relative deps across Mach-Os."""
    exe_set = {p.resolve() for p in exe_paths}
    dylib_paths = (
        sorted(
            p
            for p in lib_dir.iterdir()
            if p.is_file() and not p.is_symlink() and is_macho_file(p)
        )
        if lib_dir.is_dir()
        else []
    )
    dylib_set = {p.resolve() for p in dylib_paths}

    seen_machos: set[Path] = set()
    all_machos: List[Path] = []
    for p in list(exe_paths) + dylib_paths + list(extra_machos):
        rp = p.resolve()
        if rp not in seen_machos:
            seen_machos.add(rp)
            all_machos.append(p)

    violations: List[str] = []
    for macho in all_machos:
        resolved = macho.resolve()
        is_exe = resolved in exe_set
        is_dylib = resolved in dylib_set

        linked = _otool_linked_libs(macho)
        for lib in linked:
            if any(bad in lib for bad in FORBIDDEN_BUNDLED_SUBSTRINGS):
                violations.append(f"{macho.name}: forbidden otool -L ref '{lib}'")
                continue
            if is_exe:
                allowed = SYSTEM_LIB_PREFIXES + (exe_rel_prefix,)
                if not any(lib.startswith(ok) for ok in allowed):
                    violations.append(f"{macho.name}: unexpected non-bundled ref '{lib}'")
                    continue
                if lib.startswith(exe_rel_prefix):
                    rel_name = lib[len(exe_rel_prefix) :]
                    if not rel_name or "/" in rel_name or rel_name in (".", ".."):
                        violations.append(f"{macho.name}: invalid relative dylib ref '{lib}'")
                    elif not (lib_dir / rel_name).is_file():
                        violations.append(f"{macho.name}: missing bundled dylib '{lib}'")
            elif is_dylib:
                allowed = SYSTEM_LIB_PREFIXES + ("@loader_path/",)
                if not any(lib.startswith(ok) for ok in allowed):
                    violations.append(f"{macho.name}: unexpected non-bundled ref '{lib}'")
                    continue
                if lib.startswith("@loader_path/"):
                    rel_name = lib[len("@loader_path/") :]
                    if not rel_name or "/" in rel_name or rel_name in (".", ".."):
                        violations.append(f"{macho.name}: invalid relative dylib ref '{lib}'")
                    elif not (lib_dir / rel_name).is_file():
                        violations.append(f"{macho.name}: missing bundled dylib '{lib}'")

        info = parse_macho_load_commands(macho)
        if info.install_id:
            if any(bad in info.install_id for bad in FORBIDDEN_BUNDLED_SUBSTRINGS):
                violations.append(f"{macho.name}: forbidden LC_ID_DYLIB '{info.install_id}'")
            elif is_dylib and info.install_id != f"@loader_path/{macho.name}":
                violations.append(
                    f"{macho.name}: LC_ID_DYLIB '{info.install_id}' != '@loader_path/{macho.name}'"
                )
        for dep_ref, _is_weak in info.deps:
            if any(bad in dep_ref for bad in FORBIDDEN_BUNDLED_SUBSTRINGS):
                violations.append(f"{macho.name}: forbidden LC_LOAD_DYLIB '{dep_ref}'")
        for rp in info.rpaths:
            if any(bad in rp for bad in FORBIDDEN_BUNDLED_SUBSTRINGS):
                violations.append(f"{macho.name}: forbidden LC_RPATH '{rp}'")
            elif (is_exe or is_dylib) and _is_stale_rpath(
                rp, allow_frameworks=allow_frameworks_rpath
            ):
                violations.append(f"{macho.name}: stale LC_RPATH '{rp}'")

    if violations:
        raise PackagerError(
            "dylib relocation verification failed:\n  - " + "\n  - ".join(violations)
        )


def bundle_and_relocate_dylibs(
    orig_exe_path: Path,
    bundled_exe_path: Path,
    frameworks_dir: Path,
) -> List[Path]:
    """Recursively copy & relocate all non-system dylibs into Contents/Frameworks/."""
    frameworks_dir.mkdir(parents=True, exist_ok=True)
    bundled_dylibs = _collect_and_relocate_machos(
        exe_pairs=[(orig_exe_path, bundled_exe_path)],
        lib_dir=frameworks_dir,
        exe_rel_prefix="@executable_path/../Frameworks/",
        allow_frameworks_rpath=True,
    )
    verify_relocated_bundle(bundled_exe_path, frameworks_dir)
    return bundled_dylibs


def verify_relocated_bundle(bundled_exe_path: Path, frameworks_dir: Path) -> None:
    """Assert zero /opt/homebrew or /usr/local refs remain in any Mach-O."""
    _verify_relocated_machos(
        exe_paths=[bundled_exe_path],
        lib_dir=frameworks_dir,
        exe_rel_prefix="@executable_path/../Frameworks/",
        allow_frameworks_rpath=True,
    )


def verify_standalone_stage(stage_dir: Path) -> List[Path]:
    """Verify every Mach-O in a staged release archive via otool -L and otool -l."""
    stage_root = stage_dir.expanduser().resolve()
    bin_dir = stage_root / "bin"
    lib_dir = stage_root / "lib"
    bin_machos = (
        sorted(
            p
            for p in bin_dir.iterdir()
            if p.is_file() and not p.is_symlink() and is_macho_file(p)
        )
        if bin_dir.is_dir()
        else []
    )
    all_machos = sorted(
        p
        for p in stage_root.rglob("*")
        if p.is_file() and not p.is_symlink() and is_macho_file(p)
    )
    if not bin_machos:
        raise PackagerError(f"no Mach-O binaries found in {bin_dir}")
    _verify_relocated_machos(
        exe_paths=bin_machos,
        lib_dir=lib_dir,
        exe_rel_prefix="@executable_path/../lib/",
        allow_frameworks_rpath=False,
        extra_machos=all_machos,
    )
    return all_machos


def sign_standalone_stage(stage_dir: Path) -> Tuple[List[Path], List[Path]]:
    """Ad-hoc sign and strictly verify lib/*.dylib then bin/* inside-out."""
    if not shutil.which("codesign"):
        raise PackagerError("codesign not found (pass --no-sign on non-macOS hosts)")

    stage_root = stage_dir.expanduser().resolve()
    lib_dir = stage_root / "lib"
    bin_dir = stage_root / "bin"

    lib_machos = (
        sorted(
            p
            for p in lib_dir.iterdir()
            if p.is_file() and not p.is_symlink() and is_macho_file(p)
        )
        if lib_dir.is_dir()
        else []
    )
    bin_machos = (
        sorted(
            p
            for p in bin_dir.iterdir()
            if p.is_file() and not p.is_symlink() and is_macho_file(p)
        )
        if bin_dir.is_dir()
        else []
    )

    for dylib in lib_machos:
        _run_checked(
            ["codesign", "--force", "--sign", "-", str(dylib)],
            f"codesign {dylib.name}",
        )
        _run_checked(
            ["codesign", "--verify", "--strict", str(dylib)],
            f"codesign --verify {dylib.name}",
        )

    for binary in bin_machos:
        _run_checked(
            ["codesign", "--force", "--sign", "-", str(binary)],
            f"codesign {binary.name}",
        )
        _run_checked(
            ["codesign", "--verify", "--strict", str(binary)],
            f"codesign --verify {binary.name}",
        )

    return lib_machos, bin_machos


def bundle_standalone_stage(
    stage_dir: Path,
    *,
    sign: bool = True,
) -> Tuple[List[Path], List[Path]]:
    """Make a staged release directory self-contained by bundling transitive dylibs into lib/."""
    stage_root = stage_dir.expanduser().resolve()
    if not stage_root.is_dir():
        raise PackagerError(f"standalone stage directory does not exist: {stage_dir}")
    bin_dir = stage_root / "bin"
    if not bin_dir.is_dir():
        raise PackagerError(f"standalone stage is missing bin/ directory: {bin_dir}")

    bin_machos = sorted(
        p
        for p in bin_dir.iterdir()
        if p.is_file() and not p.is_symlink() and is_macho_file(p)
    )
    if not bin_machos:
        raise PackagerError(f"no Mach-O binaries found in {bin_dir}")

    lib_dir = stage_root / "lib"
    bundled_dylibs = _collect_and_relocate_machos(
        exe_pairs=[(b, b) for b in bin_machos],
        lib_dir=lib_dir,
        exe_rel_prefix="@executable_path/../lib/",
        allow_frameworks_rpath=False,
    )
    verify_standalone_stage(stage_root)
    if sign:
        sign_standalone_stage(stage_root)
    return bin_machos, bundled_dylibs


def sign_app_bundle(app_path: Path) -> None:
    """Ad-hoc sign Frameworks dylibs, artemis-mac, and outer .app inside-out, then verify."""
    if not shutil.which("codesign"):
        raise PackagerError("codesign not found (pass --no-sign on non-macOS hosts)")

    frameworks_dir = app_path / "Contents" / "Frameworks"
    if frameworks_dir.is_dir():
        for dylib in sorted(p for p in frameworks_dir.iterdir() if p.is_file()):
            _run_checked(
                ["codesign", "--force", "--sign", "-", str(dylib)],
                f"codesign {dylib.name}",
            )

    artemis_bin = app_path / "Contents" / "MacOS" / "artemis-mac"
    _run_checked(
        ["codesign", "--force", "--sign", "-", str(artemis_bin)],
        "codesign artemis-mac",
    )

    _run_checked(
        ["codesign", "--force", "--sign", "-", str(app_path)],
        f"codesign {app_path.name}",
    )

    _run_checked(
        ["codesign", "--verify", "--deep", "--strict", str(app_path)],
        f"codesign --verify {app_path.name}",
    )


# ---------------------------------------------------------------------------
# Main packaging orchestration
# ---------------------------------------------------------------------------


@dataclass
class PackPlan:
    discovery: GameDiscovery
    app_name: str
    bundle_stem: str
    bundle_id: str
    version: str
    output_app: Path
    binary_path: Optional[Path]
    autobuild_dir: Optional[Path]
    icon_source: Optional[Path]
    icon_explicit: bool
    target_os: str
    save_dir: Optional[str]
    bundle_libs: bool
    install_applications: bool
    no_sign: bool
    min_macos_version: str = DEFAULT_MIN_MACOS_VERSION
    min_macos_source: Optional[str] = None
    auto_bundled_reason: Optional[str] = None
    transpile_dxbc: bool = False
    vkd3d_shader_path: Optional[Path] = None
    dxbc_discovery: Optional[DxbcDiscoveryResult] = None


def build_pack_plan(args: argparse.Namespace) -> PackPlan:
    discovery = discover_game(Path(args.game_dir), target_os=args.os)

    # Display name fallback: --name -> system.ini TITLE -> main .exe stem -> game_dir basename
    if args.name:
        app_name = args.name
    elif discovery.ini_title:
        app_name = discovery.ini_title
    elif discovery.main_exe is not None:
        app_name = discovery.main_exe.stem
    else:
        app_name = discovery.game_dir.name

    bundle_stem = sanitize_bundle_stem(app_name)

    if args.bundle_id:
        bundle_id = args.bundle_id
    else:
        slug = make_bundle_id_slug(
            app_name,
            discovery.main_exe.stem if discovery.main_exe else "",
            discovery.base_pack.stem if discovery.base_pack else "",
            discovery.game_dir.name,
        )
        bundle_id = f"local.artemis.{slug}"

    if args.output:
        out_raw = Path(args.output).expanduser()
        if out_raw.suffix.lower() == ".app":
            output_app = out_raw.resolve()
        else:
            output_app = (out_raw / f"{bundle_stem}.app").resolve()
    else:
        output_app = (discovery.game_dir / f"{bundle_stem}.app").resolve()

    if output_app == discovery.game_dir:
        raise PackagerError(f"output .app path collides with game directory: {output_app}")

    icon_source: Optional[Path] = None
    icon_explicit = False
    if args.icon:
        icon_source = Path(args.icon).expanduser().resolve()
        icon_explicit = True
        if not icon_source.is_file():
            raise PackagerError(f"--icon source does not exist: {icon_source}")
    elif discovery.main_exe is not None:
        icon_source = discovery.main_exe

    save_dir: Optional[str] = None
    if args.save_dir:
        save_dir = str(Path(args.save_dir).expanduser().resolve())

    binary_path, autobuild_dir = resolve_binary_path(
        args.binary, args.build_dir, dry_run=args.dry_run
    )

    # Anti-dangling guard: if the input binary already links relative non-system
    # dylibs (e.g. @executable_path/../lib/ from a self-contained release archive
    # or @loader_path/), force Frameworks bundling so the resulting .app never
    # points to a nonexistent Contents/lib/.
    bundle_libs = bool(args.bundle_libs)
    auto_bundled_reason: Optional[str] = None
    if not bundle_libs and binary_path is not None:
        rel_deps = binary_has_relative_dylib_deps(binary_path)
        if rel_deps:
            bundle_libs = True
            auto_bundled_reason = (
                f"input binary references {len(rel_deps)} relative dylib(s) "
                f"(e.g. {rel_deps[0]})"
            )

    min_macos_version = DEFAULT_MIN_MACOS_VERSION
    min_macos_source: Optional[str] = None
    if binary_path is not None and is_macho_file(binary_path) and shutil.which("otool"):
        if bundle_libs:
            macho_inputs = _discover_transitive_macho_paths(binary_path)
        else:
            macho_inputs = [binary_path]
        min_macos_version, src_path = compute_min_macos_version(macho_inputs)
        if src_path is not None:
            min_macos_source = src_path.name

    transpile_dxbc = bool(getattr(args, "transpile_dxbc", False))
    vkd3d_shader_path: Optional[Path] = None
    dxbc_discovery: Optional[DxbcDiscoveryResult] = None
    if transpile_dxbc:
        vkd3d_shader_path = resolve_vkd3d_shader(getattr(args, "vkd3d_shader", None))
        dxbc_discovery = discover_dxbc_shaders(discovery)

    return PackPlan(
        discovery=discovery,
        app_name=app_name,
        bundle_stem=bundle_stem,
        bundle_id=bundle_id,
        version=args.version,
        output_app=output_app,
        binary_path=binary_path,
        autobuild_dir=autobuild_dir,
        icon_source=icon_source,
        icon_explicit=icon_explicit,
        target_os=args.os,
        save_dir=save_dir,
        bundle_libs=bundle_libs,
        install_applications=bool(args.install_applications),
        no_sign=bool(args.no_sign),
        min_macos_version=min_macos_version,
        min_macos_source=min_macos_source,
        auto_bundled_reason=auto_bundled_reason,
        transpile_dxbc=transpile_dxbc,
        vkd3d_shader_path=vkd3d_shader_path,
        dxbc_discovery=dxbc_discovery,
    )


def print_plan(plan: PackPlan, dry_run: bool) -> None:
    d = plan.discovery
    header = "Artemis macOS Packager (dry-run)" if dry_run else "Artemis macOS Packager"
    print(header)
    print(f"  Game dir:      {d.game_dir}")
    if d.base_pack is not None:
        print(
            f"  Base pack:     {d.base_pack.name} ({d.pack_version}, "
            f"{len(d.patch_volumes)} patch volume(s))"
        )
    else:
        print("  Base pack:     (loose-files-only directory)")
    if d.ini_source:
        dims = f"{d.width}x{d.height}" if d.width and d.height else "default"
        print(
            f"  system.ini:    {d.ini_source} "
            f"(TITLE={d.ini_title!r}, stage={dims}, SAVEPATH={d.savepath!r})"
        )
    else:
        print("  system.ini:    (not found)")
    print(f"  App name:      {plan.app_name}")
    print(f"  Bundle ID:     {plan.bundle_id}")
    print(f"  Version:       {plan.version}")
    print(f"  Target OS:     {plan.target_os}")
    print(f"  Save dir:      {plan.save_dir or '(engine default / system.ini SAVEPATH)'}")
    print(f"  Output .app:   {plan.output_app}")
    if plan.binary_path is not None:
        print(f"  Binary:        {plan.binary_path}")
    elif plan.autobuild_dir is not None:
        print(f"  Binary:        (will auto-build via tools/build-macos.sh -> {plan.autobuild_dir})")
    print(f"  Icon source:   {plan.icon_source or '(none)'}")
    if plan.bundle_libs:
        if plan.auto_bundled_reason:
            print(f"  Bundle libs:   yes (auto-enabled: {plan.auto_bundled_reason})")
        else:
            print("  Bundle libs:   yes (self-contained Frameworks)")
    else:
        print("  Bundle libs:   no (lightweight)")
    if plan.binary_path is None:
        print(f"  Min macOS:     >={DEFAULT_MIN_MACOS_VERSION} (computed from Mach-O after build)")
    elif plan.min_macos_source:
        print(f"  Min macOS:     {plan.min_macos_version} (from {plan.min_macos_source})")
    else:
        print(f"  Min macOS:     {plan.min_macos_version}")
    print(f"  Code sign:     {'skip (--no-sign)' if plan.no_sign else 'ad-hoc + verify'}")
    if plan.transpile_dxbc and plan.dxbc_discovery is not None:
        ncand = len(plan.dxbc_discovery.candidates)
        nskip = len(plan.dxbc_discovery.skipped_with_fallback)
        print(
            f"  DXBC shaders:  {ncand} to transpile -> {BUNDLE_SHADER_OVERRIDE_RELDIR} "
            f"(skipped {nskip} with source fallback; tool={plan.vkd3d_shader_path})"
        )
    if plan.install_applications:
        install_dst = Path.home() / "Applications" / f"{plan.bundle_stem}.app"
        print(f"  Install copy:  {install_dst}")


def execute_pack(plan: PackPlan) -> Path:
    assert plan.binary_path is not None
    app_path = plan.output_app
    contents = app_path / "Contents"
    macos_dir = contents / "MacOS"
    resources_dir = contents / "Resources"
    frameworks_dir = contents / "Frameworks"

    # 0. Pre-transpile DXBC shaders into a staging temp dir BEFORE touching any
    #    existing output .app so transpiler failures never clobber a prior bundle.
    staged_dxbc_tmp: Optional[tempfile.TemporaryDirectory] = None
    staged_dxbc_dir: Optional[Path] = None
    staged_dxbc_count = 0
    skipped_dxbc_count = 0
    if plan.transpile_dxbc and plan.dxbc_discovery is not None:
        assert plan.vkd3d_shader_path is not None
        skipped_dxbc_count = len(plan.dxbc_discovery.skipped_with_fallback)
        if plan.dxbc_discovery.candidates:
            staged_dxbc_tmp = tempfile.TemporaryDirectory(prefix="artemis-dxbc-stage-")
            staged_dxbc_dir = Path(staged_dxbc_tmp.name) / "shaders"
            try:
                written_glsl = transpile_dxbc_shaders(
                    plan.dxbc_discovery.candidates,
                    override_dir=staged_dxbc_dir,
                    vkd3d_shader_bin=plan.vkd3d_shader_path,
                )
                staged_dxbc_count = len(written_glsl)
            except Exception:
                staged_dxbc_tmp.cleanup()
                raise

    try:
        if app_path.exists():
            shutil.rmtree(app_path)
        macos_dir.mkdir(parents=True, exist_ok=True)
        resources_dir.mkdir(parents=True, exist_ok=True)

        # 1. Copy runtime binary.
        bundled_bin = macos_dir / "artemis-mac"
        shutil.copyfile(plan.binary_path, bundled_bin)
        os.chmod(bundled_bin, 0o755)

        # 2. Extract / build AppIcon.icns.
        has_icon = False
        if plan.icon_source is not None:
            icns_dst = resources_dir / "AppIcon.icns"
            try:
                _, extracted = pe_icon.build_icns_from_source(plan.icon_source, icns_dst)
                has_icon = True
                if extracted:
                    sizes = ", ".join(f"{ic.width}x{ic.height}" for ic in extracted)
                    print(
                        f"  [icon] extracted {len(extracted)} image(s) ({sizes}) -> "
                        f"AppIcon.icns ({icns_dst.stat().st_size} bytes)"
                    )
                else:
                    print(f"  [icon] copied {plan.icon_source.name} -> AppIcon.icns")
            except pe_icon.IconExtractionError as exc:
                # Explicit --icon must fail hard; auto-discovered .exe without icons warns cleanly.
                if plan.icon_explicit:
                    raise PackagerError(f"failed to process --icon {plan.icon_source}: {exc}") from exc
                print(
                    f"  [icon] warning: no icon extracted from {plan.icon_source.name}: {exc}",
                    file=sys.stderr,
                )

        # 2b. Copy staged offline-transpiled DXBC -> GLSL shaders into
        #     Contents/Resources/shaders/ (zero modifications to .pfs archives).
        if plan.transpile_dxbc and plan.dxbc_discovery is not None:
            if staged_dxbc_dir is not None and staged_dxbc_count > 0:
                shutil.copytree(staged_dxbc_dir, resources_dir / "shaders")
                print(
                    f"  [dxbc] transpiled {staged_dxbc_count} DXBC shader(s) -> "
                    f"{BUNDLE_SHADER_OVERRIDE_RELDIR}/ (skipped {skipped_dxbc_count} with source fallback)"
                )
            else:
                print(
                    f"  [dxbc] no standalone DXBC shaders found "
                    f"(skipped {skipped_dxbc_count} with source fallback)"
                )
    finally:
        if staged_dxbc_tmp is not None:
            staged_dxbc_tmp.cleanup()

    # 3. Optional recursive dylib bundling & relocation (runs before Info.plist
    #    so LSMinimumSystemVersion reflects every bundled Mach-O binary).
    bundled_dylibs: List[Path] = []
    if plan.bundle_libs:
        bundled_dylibs = bundle_and_relocate_dylibs(
            orig_exe_path=plan.binary_path,
            bundled_exe_path=bundled_bin,
            frameworks_dir=frameworks_dir,
        )
        print(
            f"  [libs] bundled & relocated {len(bundled_dylibs)} dylib(s) into "
            "Contents/Frameworks/ (0 /opt/homebrew or /usr/local refs)"
        )

    # 4. Compute LSMinimumSystemVersion from artemis-mac + bundled Frameworks,
    #    write Info.plist, and validate with plutil on macOS.
    min_macos_ver, min_macos_src = compute_min_macos_version([bundled_bin] + bundled_dylibs)
    if min_macos_src is not None:
        print(
            f"  [plist] LSMinimumSystemVersion={min_macos_ver} "
            f"(highest Mach-O minos from {min_macos_src.name})"
        )
    else:
        print(f"  [plist] LSMinimumSystemVersion={min_macos_ver}")
    plist_path = contents / "Info.plist"
    plist_bytes = render_info_plist(
        app_name=plan.app_name,
        bundle_id=plan.bundle_id,
        version=plan.version,
        has_icon=has_icon,
        min_system_version=min_macos_ver,
    )
    plist_path.write_bytes(plist_bytes)
    if shutil.which("plutil"):
        _run_checked(["plutil", "-lint", str(plist_path)], "plutil -lint Info.plist")

    # 5. Write Bash 3.2-safe Contents/MacOS/run launcher.
    run_path = macos_dir / "run"
    run_path.write_text(
        render_launcher_script(
            app_name=plan.app_name,
            game_dir=plan.discovery.game_dir,
            target_os=plan.target_os,
            save_dir=plan.save_dir,
        ),
        encoding="utf-8",
    )
    os.chmod(run_path, 0o755)

    # 6. Ad-hoc signing & verification.
    if not plan.no_sign:
        sign_app_bundle(app_path)
        print("  [sign] ad-hoc signed & verified (codesign --verify --deep --strict PASS)")

    # 7. Optional ~/Applications install.
    if plan.install_applications:
        apps_dir = Path.home() / "Applications"
        apps_dir.mkdir(parents=True, exist_ok=True)
        install_dst = apps_dir / f"{plan.bundle_stem}.app"
        if install_dst.resolve() != app_path.resolve():
            if install_dst.exists():
                shutil.rmtree(install_dst)
            shutil.copytree(app_path, install_dst, symlinks=True)
            if not plan.no_sign:
                _run_checked(
                    ["codesign", "--verify", "--deep", "--strict", str(install_dst)],
                    f"codesign --verify {install_dst}",
                )
        print(f"  [install] installed signed bundle to {install_dst}")

    print(f"Done: {app_path}")
    return app_path


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="artemis-pack-macos.py",
        description="Package any Artemis Engine game into a native macOS .app bundle.",
    )
    parser.add_argument(
        "game_dir",
        nargs="?",
        help="Path to the Artemis game directory (or base .pfs archive)",
    )
    parser.add_argument(
        "--bundle-standalone",
        metavar="STAGE_DIR",
        help="Collect & relocate transitive non-system dylibs for <STAGE_DIR>/bin/* into <STAGE_DIR>/lib/, verify zero /opt/homebrew or /usr/local refs, and ad-hoc sign inside-out",
    )
    parser.add_argument(
        "--output",
        help="Output .app path OR parent directory (default: <game-dir>/<AppName>.app)",
    )
    parser.add_argument(
        "--name",
        help="Display / bundle name (default: system.ini TITLE -> main .exe stem -> <game-dir> basename)",
    )
    parser.add_argument(
        "--bundle-id",
        help="CFBundleIdentifier (default: local.artemis.<slug>)",
    )
    parser.add_argument(
        "--version",
        default="1.0.0",
        help="CFBundleShortVersionString (default: 1.0.0)",
    )
    parser.add_argument(
        "--binary",
        help="Prebuilt artemis-mac binary (else auto-locates build-macos/artemis-mac, bin/artemis-mac, or builds via build-macos.sh)",
    )
    parser.add_argument(
        "--build-dir",
        help="Build directory used when auto-building artemis-mac",
    )
    parser.add_argument(
        "--icon",
        help="Custom .icns / .png / .ico / .exe icon source (default: auto-extract from main Windows .exe in <game-dir>)",
    )
    parser.add_argument(
        "--os",
        choices=("windows", "android"),
        default="windows",
        help="Target OS profile passed to artemis-mac (default: windows)",
    )
    parser.add_argument(
        "--save-dir",
        help="Optional explicit --save-dir override in launcher (default: let engine use system.ini SAVEPATH)",
    )
    parser.add_argument(
        "--bundle-libs",
        action="store_true",
        help="Bundle all non-system dylibs into Contents/Frameworks/ and relocate Mach-O load paths",
    )
    parser.add_argument(
        "--transpile-dxbc",
        action="store_true",
        help="Scan VFS (.pfs / loose files) for precompiled DXBC shaders without a source fallback, offline-transpile via vkd3d-shader into Contents/Resources/shaders/ without modifying .pfs",
    )
    parser.add_argument(
        "--vkd3d-shader",
        metavar="PATH",
        help="Optional explicit path to vkd3d-shader / vkd3d-compiler binary (default: search PATH or ARTC_VKD3D_SHADER)",
    )
    parser.add_argument(
        "--install-applications",
        action="store_true",
        help="Also copy the signed .app into ~/Applications/<AppName>.app",
    )
    parser.add_argument(
        "--no-sign",
        action="store_true",
        help="Skip ad-hoc codesign (mainly for dry-run / non-macOS unit tests)",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Validate inputs and print planned bundle metadata without writing",
    )
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    try:
        if args.bundle_standalone:
            if args.game_dir:
                raise PackagerError("--bundle-standalone cannot be combined with game_dir")
            if args.transpile_dxbc:
                raise PackagerError("--transpile-dxbc cannot be combined with --bundle-standalone")
            stage_path = Path(args.bundle_standalone).expanduser().resolve()
            bin_machos, bundled_dylibs = bundle_standalone_stage(
                stage_path, sign=not args.no_sign
            )
            bins_str = ", ".join(p.name for p in bin_machos)
            sign_note = "skipped (--no-sign)" if args.no_sign else "ad-hoc signed & verified"
            print(
                f"[standalone] stage={stage_path} binaries=[{bins_str}] "
                f"bundled_dylibs={len(bundled_dylibs)} (0 /opt/homebrew or /usr/local refs; {sign_note})"
            )
            return 0
        if not args.game_dir:
            parser.error("the following arguments are required: game_dir")
        plan = build_pack_plan(args)
        print_plan(plan, dry_run=args.dry_run)
        if args.dry_run:
            return 0
        execute_pack(plan)
        return 0
    except PackagerError as exc:
        print(f"artemis-pack-macos: error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
