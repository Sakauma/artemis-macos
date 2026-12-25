#!/usr/bin/env python3
"""artemis_doctor.py — Offline Universal Artemis Engine Compatibility Scanner.

Scans any Windows Artemis Engine game directory (or standalone `.pfs` archive
and its `.000`–`.999` patch chain + loose-file overrides) in pure Python 3
stdlib to assess macOS portability with this native Artemis runtime.

Checks performed:
  1. Archive & Pack Chain   — PF6 / PF8 / loose-only discovery, patch chain,
                              unsupported archive magic detection, system.ini.
  2. system.ini & Stage     — [WINDOWS] & [ANDROID] WIDTH, HEIGHT, BOOT,
                              SAVEPATH, TITLE, FIXED_ASPECT_RATIO (UTF-8/CP932).
  3. Script & e:tag Coverage— Lua / IET / binary ASB scan across effective
                              winning pack chain vs live engine tag registry.
  4. HLSL Shaders           — .hlsl / .fx / .psh / .vsh / .cso feature & shader-model audit.
  5. E-mote (.psb / .mmo)   — PSB v2/v3/v4, mdf\\0, lzfs header inspection.
  6. Audio & Video          — movie/ + .ogv/.ogg/.sli container & codec probe,
                              paired *_m.ogv alpha VFX count, FFmpeg check.
  7. Native DLLs            — .dll files & callnative module/method audit.

Usage:
  python3 tools/artemis_doctor.py <game-dir|pack.pfs> [options]
    --json [path]              Output machine-readable JSON report (stdout or file)
    --markdown [path]          Output Markdown report (stdout or file)
    --engine-root <dir>        Engine repo root to scan live implemented tags
    --max-unknown <N>          Max unknown tags/details to list (default: 25)
"""
from __future__ import annotations

import argparse
import collections
from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import struct
import subprocess
import sys
from typing import Any
import zlib

# =============================================================================
# Constants & Embedded Engine Fallback Registry
# =============================================================================

MAX_PF_INDEX_BYTES = 256 * 1024 * 1024
MAX_SCRIPT_BYTES = 32 * 1024 * 1024
MAX_SHADER_BYTES = 4 * 1024 * 1024

# Fallback live engine tag set used only when --engine-root does not contain
# src/script/lua_tag_dispatch.cpp. Kept synchronized with the C++ engine.
EMBEDDED_ENGINE_TAGS: frozenset[str] = frozenset({
    # RawTagTable (lua_tag_dispatch.cpp)
    "var", "font", "prohibit", "wordparts", "indent", "lyrename",
    "allsoundstop", "debug",
    # TagTable (lua_tag_dispatch.cpp)
    "automode", "exec", "setonautomodein", "setonautomodeout",
    "delonautomodein", "delonautomodeout", "keyconfig",
    "@", "p", "clickwait", "calllua", "setonpush", "delonpush",
    "setonsoundfinish", "delonsoundfinish",
    "video", "wait", "stop", "return", "jump", "call", "reset", "exit",
    "save", "load", "takess", "savess", "wt",
    "splay", "sfadein", "sfadeout", "sefadein", "sefadeout", "sxfade",
    "sstop", "sfade", "span", "seplay", "voplay", "vbplay", "bplay",
    "s2play", "sestop", "sefade", "sepan",
    "lyshader", "lyevent", "lyc", "lyprop", "tweenset", "/tweenset",
    "lytween", "lytweendel", "lydel", "animedel", "flip", "trans",
    "lyedit", "anime", "uitrans", "lydrag", "hide",
    "scein", "sceout", "backlog", "alreadyread", "backloglayer",
    "writebacklog", "rclick", "sysshow", "syshide", "loadmask",
    "alldelete", "repeatedly", "autoskip_disable", "macroadd", "macrodel",
    "loading", "saving",
    "callnative", "openbrowser", "autosave", "tag",
    "debugprint", "debugreload", "httpget", "httppost",
    "lua", "/lua", "statusbar", "vibrate", "purchase", "trophy",
    "uidel", "slider", "ime", "avoid", "lysave", "/voice", "skip",
    "voice", "unison",
    "caption", "mouse", "fontdefault", "fontinit", "/font", "font_close",
    "glyph", "chgmsg", "scetween", "/chgmsg", "rp", "ruby", "/ruby",
    "print", "rt", "link", "/link", "linkdisable", "linkenable",
    "linkreset", "dialog",
    # ASB / IET control-flow & preprocessor directives
    "if", "elseif", "else", "/if", "loop", "/loop", "goto",
    "&autoinsert", "&linetag", "&scpsupport",
})

# Core engine verbs whose absence would break fundamental playback/rendering.
CRITICAL_ENGINE_TAGS: frozenset[str] = frozenset({
    "lyc", "lyprop", "lydel", "trans", "flip", "print", "font", "var",
    "splay", "seplay", "video", "save", "load", "jump", "call", "return",
    "wait", "calllua", "lyshader", "lytween", "lyevent", "callnative",
    "emote", "emotec", "emoteprop", "emotedel", "live2d", "movie",
})

SCRIPT_EXTS = frozenset({".lua", ".iet", ".asb"})
SHADER_EXTS = frozenset({".hlsl", ".fx", ".psh", ".vsh", ".cso"})
EMOTE_EXTS = frozenset({".psb", ".mmo"})
VIDEO_EXTS = frozenset({
    ".ogv", ".mp4", ".m4v", ".webm", ".mkv", ".wmv", ".asf",
    ".mpg", ".mpeg", ".avi", ".mov", ".mja",
})

# Standard Windows C/C++/DX/Ogg redistributable DLL prefixes that are replaced
# natively by macOS/engine runtimes rather than being third-party game plugins.
RUNTIME_REDIST_PREFIXES = (
    "vcruntime", "msvcp", "msvcr", "ucrtbase", "concrt", "vcomp",
    "api-ms-win-", "ext-ms-win-", "d3dx9_", "d3dx10_", "d3dx11_",
    "xinput", "xaudio", "openal", "libogg", "libvorbis", "libtheora",
    "zlib", "libpng", "freetype", "sdl2", "avcodec", "avformat",
    "avutil", "swscale", "swresample", "dbghelp", "dbgcore",
)

IGNORED_EXE_PREFIXES = (
    "unins", "uninstall", "setup", "install", "config", "updater",
    "patch", "vcredist", "dxsetup", "crash", "report",
)

BRIDGED_IARSYS_METHODS = frozenset({
    "GetDllVersion", "GetExecName", "GetDesktopSize",
    "GetWindowPosition", "SetWindowSize", "SetWindowPosition",
})


# =============================================================================
# Pure-Python PF6 / PF8 Archive Reader & Virtual Filesystem
# =============================================================================

@dataclass
class PfEntry:
    name: str
    norm_key: str
    offset: int
    size: int
    volume_name: str


@dataclass
class VolumeInfo:
    path: Path
    name: str
    magic: str
    format_kind: str  # "pf6", "pf8", "unsupported", "corrupt"
    file_count: int = 0
    size_bytes: int = 0
    error: str | None = None


def normalize_vfs_path(raw: str) -> str:
    s = raw.replace("\\", "/").strip()
    while s.startswith("./"):
        s = s[2:]
    s = s.lstrip("/")
    return s


def normalize_vfs_key(raw: str) -> str:
    return normalize_vfs_path(raw).lower()


def decode_text_auto(data: bytes) -> tuple[str, str]:
    """Decode bytes as UTF-8 (stripping BOM) or CP932/Shift-JIS."""
    if data.startswith(b"\xef\xbb\xbf"):
        try:
            return data[3:].decode("utf-8"), "utf-8-bom"
        except UnicodeDecodeError:
            pass
    try:
        return data.decode("utf-8"), "utf-8"
    except UnicodeDecodeError:
        try:
            return data.decode("cp932"), "cp932"
        except UnicodeDecodeError:
            return data.decode("cp932", errors="replace"), "cp932-lossy"


def xor_keystream(data: bytes, key: bytes, start_offset: int = 0) -> bytes:
    """Fast pure-Python XOR with repeating SHA-1 keystream."""
    n = len(data)
    if n == 0 or not key:
        return data
    klen = len(key)
    phase = start_offset % klen
    rotated = key[phase:] + key[:phase] if phase else key
    full_key = (rotated * (n // klen + 1))[:n]
    return (
        int.from_bytes(data, "little") ^ int.from_bytes(full_key, "little")
    ).to_bytes(n, "little")


class PfVolumeReader:
    """Pure-Python reader for Artemis PF6 (plaintext) and PF8 (SHA-1 XOR) archives."""

    def __init__(self, path: Path):
        self.path = path
        self.name = path.name
        self.size_bytes = path.stat().st_size if path.is_file() else 0
        self.magic = ""
        self.format_kind = "unsupported"
        self.key: bytes = b""
        self.entries: list[PfEntry] = []
        self.index: dict[str, PfEntry] = {}
        self.error: str | None = None
        self._parse()

    def _parse(self) -> None:
        if not self.path.is_file():
            self.format_kind = "corrupt"
            self.error = "file does not exist"
            return
        if self.size_bytes < 11:
            self.format_kind = "corrupt"
            self.error = f"archive too small ({self.size_bytes} bytes)"
            return

        with open(self.path, "rb") as fh:
            header = fh.read(11)
            magic_bytes = header[:3]
            self.magic = magic_bytes.decode("ascii", errors="replace")

            if magic_bytes == b"pf6":
                self.format_kind = "pf6"
            elif magic_bytes == b"pf8":
                self.format_kind = "pf8"
            else:
                self.format_kind = "unsupported"
                if magic_bytes[:2] == b"pf":
                    self.error = (
                        f"Unsupported Artemis pack version {self.magic!r} "
                        f"(only 'pf6' and 'pf8' are supported)"
                    )
                else:
                    hex_sig = header[:4].hex()
                    self.error = (
                        f"Unsupported archive magic 0x{hex_sig} ({self.magic!r}) — "
                        f"possible custom encryption or non-Artemis pack"
                    )
                return

            index_size, file_count = struct.unpack_from("<II", header, 3)
            if (
                index_size <= 4
                or index_size > self.size_bytes - 7
                or index_size > MAX_PF_INDEX_BYTES
            ):
                self.format_kind = "corrupt"
                self.error = (
                    f"invalid {self.format_kind} index_size={index_size} "
                    f"(file_size={self.size_bytes})"
                )
                return

            fh.seek(7)
            hashed_region = fh.read(index_size)
            if len(hashed_region) != index_size:
                self.format_kind = "corrupt"
                self.error = "truncated archive index table"
                return

            if self.format_kind == "pf8":
                self.key = hashlib.sha1(hashed_region).digest()

            table = hashed_region[4:]
            max_entries = len(table) // 16
            if file_count > max_entries:
                self.format_kind = "corrupt"
                self.error = (
                    f"invalid {self.format_kind} file_count={file_count} "
                    f"(max possible {max_entries})"
                )
                return

            pos = 0
            tlen = len(table)
            for _ in range(file_count):
                if pos + 4 > tlen:
                    break
                name_len = struct.unpack_from("<I", table, pos)[0]
                pos += 4
                if tlen - pos < 12 or name_len > tlen - pos - 12:
                    break
                raw_name = table[pos:pos + name_len]
                pos += name_len
                _pad, offset, size = struct.unpack_from("<III", table, pos)
                pos += 12
                decoded_name, _ = decode_text_auto(raw_name)
                norm_name = normalize_vfs_path(decoded_name)
                norm_key = norm_name.lower()
                entry = PfEntry(
                    name=norm_name,
                    norm_key=norm_key,
                    offset=offset,
                    size=size,
                    volume_name=self.name,
                )
                self.entries.append(entry)
                # First record wins within a volume (matches pf8_reader.cpp)
                if norm_key not in self.index:
                    self.index[norm_key] = entry

        if not self.entries and file_count > 0:
            self.format_kind = "corrupt"
            self.error = "failed to parse any entries from pack index"

    def read_entry(self, entry: PfEntry, max_bytes: int | None = None) -> bytes:
        if entry.offset == 0 or entry.size == 0:
            return b""
        if entry.offset > self.size_bytes or entry.size > self.size_bytes - entry.offset:
            raise ValueError(
                f"entry {entry.name!r} out of bounds in {self.name}"
            )
        want = entry.size if max_bytes is None else min(entry.size, max_bytes)
        if want <= 0:
            return b""
        with open(self.path, "rb") as fh:
            fh.seek(entry.offset)
            raw = fh.read(want)
        if self.key:
            return xor_keystream(raw, self.key, start_offset=0)
        return raw

    def info(self) -> VolumeInfo:
        return VolumeInfo(
            path=self.path,
            name=self.name,
            magic=self.magic,
            format_kind=self.format_kind,
            file_count=len(self.entries),
            size_bytes=self.size_bytes,
            error=self.error,
        )


@dataclass
class VfsFile:
    name: str
    norm_key: str
    size: int
    source: str  # "loose" or pack volume filename
    loose_path: Path | None = None
    pack_reader: PfVolumeReader | None = None
    pack_entry: PfEntry | None = None
    overrides_pack: bool = False

    def read_bytes(self, max_bytes: int | None = None) -> bytes:
        if self.loose_path is not None:
            with open(self.loose_path, "rb") as fh:
                return fh.read() if max_bytes is None else fh.read(max_bytes)
        if self.pack_reader is not None and self.pack_entry is not None:
            return self.pack_reader.read_entry(self.pack_entry, max_bytes=max_bytes)
        return b""


class ArtemisVfs:
    """Unified read-only virtual filesystem matching PackManager precedence:
    loose files on disk > patch .999 .. .000 > base .pfs.
    """

    def __init__(self, target: Path):
        self.target = target
        self.is_direct_pack = target.is_file()
        self.game_dir = target.parent if self.is_direct_pack else target
        self.base_pack: Path | None = None
        self.other_packs: list[str] = []
        self.volumes: list[PfVolumeReader] = []
        self.files: dict[str, VfsFile] = {}
        self.total_pack_entries: int = 0
        self.loose_file_count: int = 0
        self.loose_overrides: list[str] = []
        self._mount()

    @staticmethod
    def _parse_patch_suffix(filename: str, base_name_lower: str) -> int | None:
        if len(filename) != len(base_name_lower) + 4:
            return None
        if filename[len(base_name_lower)] != ".":
            return None
        if filename[:len(base_name_lower)].lower() != base_name_lower:
            return None
        digits = filename[len(base_name_lower) + 1:]
        if len(digits) == 3 and digits.isascii() and digits.isdigit():
            return int(digits)
        return None

    def _discover_base_pack(self) -> Path | None:
        if self.is_direct_pack:
            return self.target
        if not self.game_dir.is_dir():
            return None
        pfs_files = sorted(
            (
                p for p in self.game_dir.iterdir()
                if p.is_file() and p.name.lower().endswith(".pfs")
            ),
            key=lambda p: p.name.lower(),
        )
        if not pfs_files:
            return None

        # 1. root.pfs
        for p in pfs_files:
            if p.name.lower() == "root.pfs":
                self.other_packs = [q.name for q in pfs_files if q != p]
                return p

        # 2. <dirname>.pfs
        dir_stem = self.game_dir.name.lower()
        for p in pfs_files:
            if p.stem.lower() == dir_stem:
                self.other_packs = [q.name for q in pfs_files if q != p]
                return p

        # 3. <exe_stem>.pfs (preferring non-installer main game .exe)
        exe_stems: list[str] = []
        for item in sorted(self.game_dir.iterdir(), key=lambda x: x.name.lower()):
            if item.is_file() and item.suffix.lower() == ".exe":
                stem_l = item.stem.lower()
                if not any(stem_l.startswith(pfx) for pfx in IGNORED_EXE_PREFIXES):
                    exe_stems.append(stem_l)
        for stem in exe_stems:
            for p in pfs_files:
                if p.stem.lower() == stem:
                    self.other_packs = [q.name for q in pfs_files if q != p]
                    return p

        # 4. If multiple .pfs remain, prefer one containing system.ini
        if len(pfs_files) > 1:
            for p in pfs_files:
                probe = PfVolumeReader(p)
                if probe.format_kind in ("pf6", "pf8") and "system.ini" in probe.index:
                    self.other_packs = [q.name for q in pfs_files if q != p]
                    return p

        # 5. Alphabetically first *.pfs
        chosen = pfs_files[0]
        self.other_packs = [q.name for q in pfs_files if q != chosen]
        return chosen

    def _mount(self) -> None:
        self.base_pack = self._discover_base_pack()
        chain_paths: list[Path] = []
        if self.base_pack is not None:
            chain_paths.append(self.base_pack)
            base_lower = self.base_pack.name.lower()
            patches: list[tuple[int, Path]] = []
            if self.game_dir.is_dir():
                for item in self.game_dir.iterdir():
                    if not item.is_file():
                        continue
                    idx = self._parse_patch_suffix(item.name, base_lower)
                    if idx is not None:
                        patches.append((idx, item))
            patches.sort(key=lambda t: t[0])
            chain_paths.extend(p for _, p in patches)

        # Mount volumes in ascending order (later patch overwrites earlier pack)
        for vp in chain_paths:
            reader = PfVolumeReader(vp)
            self.volumes.append(reader)
            if reader.format_kind not in ("pf6", "pf8"):
                continue
            self.total_pack_entries += len(reader.entries)
            for norm_key, entry in reader.index.items():
                self.files[norm_key] = VfsFile(
                    name=entry.name,
                    norm_key=norm_key,
                    size=entry.size,
                    source=reader.name,
                    pack_reader=reader,
                    pack_entry=entry,
                )

        # Mount loose files on disk (highest priority on desktop)
        if self.game_dir.is_dir():
            self._mount_loose_files()

    def _should_skip_loose_dir(self, dir_name: str, rel_parts: tuple[str, ...]) -> bool:
        dl = dir_name.lower()
        if dl.startswith(".") or dl.endswith(".app"):
            return True
        if len(rel_parts) == 0 and dl in ("savedata", "save", "__pycache__", ".git"):
            return True
        return False

    def _should_skip_root_file(self, filename: str) -> bool:
        fl = filename.lower()
        if fl.startswith("."):
            return True
        if fl.endswith((".exe", ".dll", ".pfs", ".log", ".bak", ".dmp", ".zip", ".7z", ".rar")):
            return True
        # Skip patch volumes like foo.pfs.000
        if re.search(r"\.pfs\.\d{3}$", fl):
            return True
        return False

    def _mount_loose_files(self) -> None:
        base_resolved = self.game_dir.resolve()
        for dirpath, dirnames, filenames in os.walk(base_resolved):
            cur = Path(dirpath)
            rel_dir = cur.relative_to(base_resolved)
            rel_parts = rel_dir.parts
            dirnames[:] = sorted(
                d for d in dirnames
                if not self._should_skip_loose_dir(d, rel_parts)
            )
            for fn in sorted(filenames):
                if not rel_parts and self._should_skip_root_file(fn):
                    continue
                if fn.startswith("."):
                    continue
                full = cur / fn
                if not full.is_file():
                    continue
                rel_str = normalize_vfs_path(str((rel_dir / fn).as_posix()))
                norm_key = rel_str.lower()
                try:
                    sz = full.stat().st_size
                except OSError:
                    continue
                overrides = norm_key in self.files
                if overrides:
                    self.loose_overrides.append(rel_str)
                self.loose_file_count += 1
                self.files[norm_key] = VfsFile(
                    name=rel_str,
                    norm_key=norm_key,
                    size=sz,
                    source="loose",
                    loose_path=full,
                    overrides_pack=overrides,
                )

    def get(self, path_str: str) -> VfsFile | None:
        return self.files.get(normalize_vfs_key(path_str))

    def has(self, path_str: str) -> bool:
        return normalize_vfs_key(path_str) in self.files


# =============================================================================
# Live Engine Tag Registry Scanner
# =============================================================================

def load_engine_tag_registry(engine_root: Path | None) -> tuple[set[str], str]:
    """Scan live engine C++ sources for implemented tags, falling back to
    EMBEDDED_ENGINE_TAGS if run outside the engine repository.
    """
    if engine_root is None:
        return set(EMBEDDED_ENGINE_TAGS), "embedded"

    dispatch_cpp = engine_root / "src" / "script" / "lua_tag_dispatch.cpp"
    if not dispatch_cpp.is_file():
        return set(EMBEDDED_ENGINE_TAGS), "embedded"

    tags: set[str] = set()
    scanned_files = 0

    # 1. RawTagTable & TagTable in lua_tag_dispatch.cpp
    dispatch_text = dispatch_cpp.read_text(encoding="utf-8", errors="replace")
    scanned_files += 1
    for m in re.finditer(r'\{\s*"([^"]+)"\s*,\s*&LuaEngine::[A-Za-z0-9_]+\s*\}', dispatch_text):
        tags.add(m.group(1))

    # 2. lua_tags_*.cpp inline tag checks
    script_dir = engine_root / "src" / "script"
    for cpp in sorted(script_dir.glob("lua_tags_*.cpp")):
        text = cpp.read_text(encoding="utf-8", errors="replace")
        scanned_files += 1
        for m in re.finditer(r'\btag\s*==\s*"([^"]+)"', text):
            tags.add(m.group(1))

    # 3. asb_parser.cpp control flow / native commands
    asb_cpp = script_dir / "asb_parser.cpp"
    if asb_cpp.is_file():
        text = asb_cpp.read_text(encoding="utf-8", errors="replace")
        scanned_files += 1
        for m in re.finditer(r'\b(?:line|l)\.command\s*==\s*"([^"\\]+)"', text):
            tags.add(m.group(1))
        for m in re.finditer(r'line\s*==\s*"\[([a-zA-Z0-9_/]+)\]"', text):
            tags.add(m.group(1))

    # 4. iet_interpreter.cpp & preprocess.cpp
    for extra_name in ("iet_interpreter.cpp", "preprocess.cpp"):
        extra = script_dir / extra_name
        if extra.is_file():
            text = extra.read_text(encoding="utf-8", errors="replace")
            scanned_files += 1
            for m in re.finditer(r'\btag\s*==\s*"([^"]+)"', text):
                tags.add(m.group(1))

    # Always include /loop & /lua pairing if loop / lua exist
    if "loop" in tags:
        tags.add("/loop")
    if "lua" in tags:
        tags.add("/lua")

    if not tags:
        return set(EMBEDDED_ENGINE_TAGS), "embedded"
    return tags, f"live ({scanned_files} C++ files in {engine_root})"


def is_engine_tag_implemented(tag_name: str, engine_tags: set[str]) -> bool:
    if tag_name in engine_tags:
        return True
    # TagGenericSetOn (src/script/lua_tags_input.cpp) handles any seton*/delon*
    if (tag_name.startswith("seton") or tag_name.startswith("delon")) and len(tag_name) > 5:
        return True
    # Preprocessor directives starting with '&' (&autoinsert, &linetag, &scpsupport)
    if tag_name in ("&autoinsert", "&linetag", "&scpsupport"):
        return True
    return False


# =============================================================================
# Check 1 & 2: Archive Pack Chain + system.ini Parser
# =============================================================================

def parse_ini_text(text: str) -> dict[str, dict[str, str]]:
    sections: dict[str, dict[str, str]] = {}
    current: str | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith(";") or line.startswith("#"):
            continue
        if line.startswith("[") and "]" in line:
            sec = line[1:line.index("]")].strip()
            current = sec
            sections.setdefault(sec, {})
            continue
        if "=" in line and current is not None:
            k, v = line.split("=", 1)
            k = k.strip()
            v = v.strip()
            if k:
                sections[current][k] = v
    return sections


def _get_ini_section(sections: dict[str, dict[str, str]], name: str) -> dict[str, str]:
    target = name.lower()
    for sec, kv in sections.items():
        if sec.lower() == target:
            return {k.upper(): v for k, v in kv.items()}
    return {}


def run_check_archive(vfs: ArtemisVfs) -> dict[str, Any]:
    vol_infos = [v.info() for v in vfs.volumes]
    unsupported = [v for v in vol_infos if v.format_kind in ("unsupported", "corrupt")]
    good_formats = {v.format_kind for v in vol_infos if v.format_kind in ("pf6", "pf8")}

    if unsupported:
        mode = "unsupported"
    elif not vol_infos:
        mode = "loose-only" if vfs.loose_file_count > 0 else "none"
    elif len(good_formats) == 1:
        mode = next(iter(good_formats))
    else:
        mode = "mixed"

    sys_ini = vfs.get("system.ini")
    blockers: list[str] = []
    warnings: list[str] = []

    for v in unsupported:
        blockers.append(f"{v.name}: {v.error or 'unsupported archive format'}")
    if sys_ini is None:
        blockers.append("system.ini not found in pack chain or loose game directory")
    if vfs.other_packs:
        warnings.append(
            f"Additional unchained .pfs archive(s) present: {', '.join(vfs.other_packs)}"
        )

    status = "fail" if blockers else ("warn" if warnings else "pass")
    return {
        "status": status,
        "mode": mode,
        "base_pack": vfs.base_pack.name if vfs.base_pack else None,
        "volume_count": len(vol_infos),
        "volumes": [
            {
                "name": v.name,
                "magic": v.magic,
                "format": v.format_kind,
                "file_count": v.file_count,
                "size_bytes": v.size_bytes,
                **({"error": v.error} if v.error else {}),
            }
            for v in vol_infos
        ],
        "other_packs": vfs.other_packs,
        "total_pack_entries": vfs.total_pack_entries,
        "unique_files": len(vfs.files),
        "loose_files": vfs.loose_file_count,
        "loose_overrides": len(vfs.loose_overrides),
        "loose_override_samples": vfs.loose_overrides[:10],
        "has_system_ini": sys_ini is not None,
        "system_ini_source": sys_ini.source if sys_ini else None,
        "blockers": blockers,
        "warnings": warnings,
    }


def run_check_system_ini(vfs: ArtemisVfs) -> dict[str, Any]:
    sys_ini = vfs.get("system.ini")
    if sys_ini is None:
        return {
            "status": "fail",
            "found": False,
            "encoding": None,
            "profiles": {},
            "effective": {},
            "boot_exists": False,
            "blockers": ["Missing system.ini — cannot determine stage resolution or boot script"],
            "warnings": [],
        }

    raw = sys_ini.read_bytes()
    text, encoding = decode_text_auto(raw)
    sections = parse_ini_text(text)

    keys = ("WIDTH", "HEIGHT", "BOOT", "SAVEPATH", "TITLE", "FIXED_ASPECT_RATIO")
    profiles: dict[str, dict[str, str]] = {}
    for prof_name in ("WINDOWS", "ANDROID"):
        sec_map = _get_ini_section(sections, prof_name)
        if sec_map:
            profiles[prof_name] = {k: sec_map[k] for k in keys if k in sec_map}

    # Effective Windows-first profile (matching EngineContext::StageString/StageInt)
    win = profiles.get("WINDOWS", {})
    and_ = profiles.get("ANDROID", {})
    effective: dict[str, Any] = {}
    for k in keys:
        val = win.get(k) or and_.get(k)
        if val is not None:
            effective[k] = val

    blockers: list[str] = []
    warnings: list[str] = []

    if not profiles:
        warnings.append("system.ini has neither [WINDOWS] nor [ANDROID] section")

    # Validate stage dimensions
    for dim in ("WIDTH", "HEIGHT"):
        val = effective.get(dim)
        if val is not None:
            try:
                n = int(val)
                if n <= 0 or n > 16384:
                    warnings.append(f"system.ini {dim}={val!r} is out of normal range")
                else:
                    effective[dim] = n
            except ValueError:
                warnings.append(f"system.ini {dim}={val!r} is not an integer")

    # Check BOOT script presence
    boot = effective.get("BOOT", "")
    boot_exists = False
    if boot:
        boot_norm = normalize_vfs_path(boot)
        boot_exists = vfs.has(boot_norm)
        if not boot_exists:
            warnings.append(f"Configured BOOT script {boot!r} was not found in pack chain")
    else:
        # Engine falls back to system/first.iet or system/first.asb
        for cand in ("system/first.iet", "system/first.asb"):
            if vfs.has(cand):
                boot = cand
                boot_exists = True
                break
        if not boot_exists:
            warnings.append("No BOOT entry in system.ini and default system/first.{iet,asb} not found")

    # Check SAVEPATH safety
    savepath = effective.get("SAVEPATH", "")
    if savepath:
        sp_norm = savepath.replace("\\", "/")
        if sp_norm.startswith("/") or ":" in sp_norm or ".." in Path(sp_norm).parts:
            warnings.append(
                f"SAVEPATH={savepath!r} is non-relative (engine will fall back to game dir)"
            )

    status = "fail" if blockers else ("warn" if warnings else "pass")
    return {
        "status": status,
        "found": True,
        "source": sys_ini.source,
        "encoding": encoding,
        "sections": sorted(sections.keys()),
        "profiles": profiles,
        "effective": effective,
        "boot_script": boot or None,
        "boot_exists": boot_exists,
        "blockers": blockers,
        "warnings": warnings,
    }


# =============================================================================
# Check 3: Script & e:tag Coverage Scanner (Lua Lexer + IET + Binary ASB)
# =============================================================================

def _match_lua_long_bracket(src: str, pos: int) -> int:
    """If src[pos:] starts with `[=*[` return count of `=` (>=0), else -1."""
    n = len(src)
    if pos >= n or src[pos] != "[":
        return -1
    j = pos + 1
    while j < n and src[j] == "=":
        j += 1
    if j < n and src[j] == "[":
        return j - pos - 1
    return -1


def tokenize_lua(src: str) -> list[tuple[str, str]]:
    """Lightweight Lua 5.1 lexer stripping comments cleanly so comments and
    unrelated strings never produce false-positive tag hits.
    Returns list of (kind, value) where kind in {'IDENT', 'STRING', 'PUNCT'}.
    """
    tokens: list[tuple[str, str]] = []
    n = len(src)
    i = 0
    while i < n:
        c = src[i]
        # Whitespace
        if c in " \t\r\n\f\v":
            i += 1
            continue
        # Comments: --[[ ... ]] or -- ...
        if c == "-" and i + 1 < n and src[i + 1] == "-":
            i += 2
            eqs = _match_lua_long_bracket(src, i)
            if eqs >= 0:
                i += eqs + 2
                close = "]" + ("=" * eqs) + "]"
                end = src.find(close, i)
                i = n if end < 0 else end + len(close)
            else:
                end = src.find("\n", i)
                i = n if end < 0 else end + 1
            continue
        # Long string literal: [=[ ... ]=]
        if c == "[":
            eqs = _match_lua_long_bracket(src, i)
            if eqs >= 0:
                i += eqs + 2
                close = "]" + ("=" * eqs) + "]"
                end = src.find(close, i)
                if end < 0:
                    tokens.append(("STRING", src[i:]))
                    i = n
                else:
                    tokens.append(("STRING", src[i:end]))
                    i = end + len(close)
                continue
        # Quoted string literal
        if c in ('"', "'"):
            quote = c
            i += 1
            buf: list[str] = []
            while i < n:
                ch = src[i]
                i += 1
                if ch == quote:
                    break
                if ch == "\\" and i < n:
                    esc = src[i]
                    i += 1
                    buf.append(esc)
                elif ch == "\n":
                    break
                else:
                    buf.append(ch)
            tokens.append(("STRING", "".join(buf)))
            continue
        # Identifiers / keywords
        if c.isalpha() or c == "_":
            start = i
            i += 1
            while i < n and (src[i].isalnum() or src[i] == "_"):
                i += 1
            tokens.append(("IDENT", src[start:i]))
            continue
        # Numbers (skip cleanly so `0x1` doesn't produce an IDENT `x1`)
        if c.isdigit():
            i += 1
            while i < n and (src[i].isalnum() or src[i] in "._"):
                i += 1
            tokens.append(("NUMBER", ""))
            continue
        # Punctuation
        tokens.append(("PUNCT", c))
        i += 1
    return tokens


def _extract_lua_table_kv(tokens: list[tuple[str, str]], brace_idx: int) -> dict[str, tuple[str, str]]:
    """Inside `{ ... }` starting at brace_idx, extract top-level `key = value`
    pairs as `{key: (kind, val)}`, unwrapping single-level `key = (val)`.
    """
    n = len(tokens)
    if brace_idx >= n or tokens[brace_idx] != ("PUNCT", "{"):
        return {}
    depth = 0
    i = brace_idx
    kv: dict[str, tuple[str, str]] = {}
    while i < n:
        kind, val = tokens[i]
        if kind == "PUNCT" and val == "{":
            depth += 1
        elif kind == "PUNCT" and val == "}":
            depth -= 1
            if depth == 0:
                break
        elif depth == 1 and kind == "IDENT" and i + 2 < n and tokens[i + 1] == ("PUNCT", "="):
            v_idx = i + 2
            if tokens[v_idx] == ("PUNCT", "(") and v_idx + 1 < n:
                v_idx += 1
            vkind, vval = tokens[v_idx]
            if vkind in ("STRING", "IDENT"):
                kv[val] = (vkind, vval)
        i += 1
    return kv


def _lua_table_has_positional_second(tokens: list[tuple[str, str]], brace_idx: int) -> bool:
    """Return True if `{ "name", <positional_arg> }` has a non-keyword 2nd element."""
    n = len(tokens)
    if brace_idx + 3 >= n:
        return False
    # Expect: `{` STRING `,` <next>
    if tokens[brace_idx + 2] != ("PUNCT", ","):
        return False
    nxt = brace_idx + 3
    if tokens[nxt] == ("PUNCT", "}"):
        return False
    # Keyword entry is `IDENT = ...` or `[...] = ...`
    if tokens[nxt][0] == "IDENT" and nxt + 1 < n and tokens[nxt + 1] == ("PUNCT", "="):
        return False
    if tokens[nxt] == ("PUNCT", "["):
        return False
    return True


def scan_lua_tokens(
    tokens: list[tuple[str, str]],
    file_path: str,
    direct_calls: list[tuple[str, str]],
    wrapper_calls: list[tuple[str, str]],
    estag_calls: list[tuple[str, str, bool]],
    lua_tags_defs: set[str],
    lua_global_funcs: set[str],
    lua_table_funcs: set[str],
    callnative_sites: list[dict[str, str]],
    platform_only_hits: collections.Counter[str],
) -> None:
    """Extract Artemis tag calls, Lua-defined tag handlers, and callnative sites."""
    n = len(tokens)
    # Track simple string constants (`local foo = "bar.dll"` / `foo = "bar.dll"`)
    # within the same file so dynamic callnative{module=dllvar} resolves cleanly.
    str_vars: dict[str, str] = {}
    for i in range(n - 2):
        if (
            tokens[i][0] == "IDENT"
            and tokens[i + 1] == ("PUNCT", "=")
            and tokens[i + 2][0] == "STRING"
        ):
            str_vars[tokens[i][1]] = tokens[i + 2][1]
        elif (
            i + 4 < n
            and tokens[i][0] == "IDENT"
            and tokens[i + 1] == ("PUNCT", ".")
            and tokens[i + 2][0] == "IDENT"
            and tokens[i + 3] == ("PUNCT", "=")
            and tokens[i + 4][0] == "STRING"
        ):
            str_vars[f"{tokens[i][1]}.{tokens[i + 2][1]}"] = tokens[i + 4][1]

    # Track `tags = { name = function ... }` blocks and function definitions
    i = 0
    while i < n:
        kind, val = tokens[i]

        # 1. Detect Lua framework tag definitions & Lua functions:
        #    function tags.foo(...) / function tbl.foo(...) / function foo(...)
        if kind == "IDENT" and val == "function" and i + 1 < n:
            is_local = i > 0 and tokens[i - 1] == ("IDENT", "local")
            if (
                i + 3 < n
                and tokens[i + 1][0] == "IDENT"
                and tokens[i + 2] == ("PUNCT", ".")
                and tokens[i + 3][0] == "IDENT"
            ):
                if tokens[i + 1][1] == "tags":
                    lua_tags_defs.add(tokens[i + 3][1])
                else:
                    lua_table_funcs.add(tokens[i + 3][1])
            elif (
                not is_local
                and tokens[i + 1][0] == "IDENT"
                and (i + 2 >= n or tokens[i + 2] == ("PUNCT", "("))
            ):
                lua_global_funcs.add(tokens[i + 1][1])
        elif kind == "IDENT" and val == "tags":
            # tags.foo = ...
            if (
                i + 3 < n
                and tokens[i + 1] == ("PUNCT", ".")
                and tokens[i + 2][0] == "IDENT"
                and tokens[i + 3] == ("PUNCT", "=")
            ):
                lua_tags_defs.add(tokens[i + 2][1])
            # tags["foo"] = ...
            elif (
                i + 4 < n
                and tokens[i + 1] == ("PUNCT", "[")
                and tokens[i + 2][0] == "STRING"
                and tokens[i + 3] == ("PUNCT", "]")
                and tokens[i + 4] == ("PUNCT", "=")
            ):
                lua_tags_defs.add(tokens[i + 2][1])
            # tags = { foo = ..., ["bar"] = ... }
            elif (
                i + 2 < n
                and tokens[i + 1] == ("PUNCT", "=")
                and tokens[i + 2] == ("PUNCT", "{")
            ):
                depth = 0
                j = i + 2
                while j < n:
                    tk, tv = tokens[j]
                    if tk == "PUNCT" and tv == "{":
                        depth += 1
                    elif tk == "PUNCT" and tv == "}":
                        depth -= 1
                        if depth == 0:
                            break
                    elif depth == 1:
                        if tk == "IDENT" and j + 1 < n and tokens[j + 1] == ("PUNCT", "="):
                            lua_tags_defs.add(tv)
                        elif (
                            tk == "PUNCT" and tv == "["
                            and j + 3 < n
                            and tokens[j + 1][0] == "STRING"
                            and tokens[j + 2] == ("PUNCT", "]")
                            and tokens[j + 3] == ("PUNCT", "=")
                        ):
                            lua_tags_defs.add(tokens[j + 1][1])
                    j += 1
        elif (
            kind == "IDENT"
            and i + 2 < n
            and tokens[i + 1] == ("PUNCT", "=")
            and tokens[i + 2] == ("IDENT", "function")
        ):
            is_local = i > 0 and tokens[i - 1] == ("IDENT", "local")
            is_member = i > 0 and tokens[i - 1][0] == "PUNCT" and tokens[i - 1][1] in (".", ":")
            if is_member:
                lua_table_funcs.add(val)
            elif not is_local:
                lua_global_funcs.add(val)

        # 2. Detect Artemis tag calls:
        #    e:tag{"name", ...} / e:tag({"name", ...})
        #    tag{"name", ...} / estag{"name", ...} / eqtag{"name", ...}
        if kind == "IDENT" and val in ("tag", "estag", "eqtag"):
            prev_is_colon = i >= 2 and tokens[i - 1] == ("PUNCT", ":")
            prev_is_dot = i >= 1 and tokens[i - 1] == ("PUNCT", ".")
            # Skip method definitions like `function foo.tag(...)` or table keys `tag = ...`
            if prev_is_dot or (i > 0 and tokens[i - 1] == ("IDENT", "function")):
                i += 1
                continue
            # Only accept `e:tag` (or `<ident>:tag`) for colon calls, not `:estag`
            if prev_is_colon and val != "tag":
                i += 1
                continue
            brace_idx = -1
            if i + 2 < n and tokens[i + 1] == ("PUNCT", "{"):
                brace_idx = i + 1
            elif (
                i + 3 < n
                and tokens[i + 1] == ("PUNCT", "(")
                and tokens[i + 2] == ("PUNCT", "{")
            ):
                brace_idx = i + 2

            if brace_idx >= 0 and brace_idx + 1 < n:
                t_kind, t_val = tokens[brace_idx + 1]
                # Make sure first item is positional string (NOT `key = val`)
                is_kv = (
                    brace_idx + 2 < n and tokens[brace_idx + 2] == ("PUNCT", "=")
                )
                if t_kind == "STRING" and not is_kv:
                    tag_name = t_val.strip()
                    if _is_valid_tag_name(tag_name):
                        kv = _extract_lua_table_kv(tokens, brace_idx)
                        # Skip WebAssembly-only commands (never run on macOS/Windows)
                        cmd_kv = kv.get("command")
                        if (
                            cmd_kv
                            and cmd_kv[0] == "STRING"
                            and cmd_kv[1].lower().startswith("wasm_")
                        ):
                            platform_only_hits[tag_name] += 1
                            i += 1
                            continue
                        if prev_is_colon:
                            direct_calls.append((tag_name, file_path))
                        elif val == "estag":
                            has_pos2 = _lua_table_has_positional_second(tokens, brace_idx)
                            estag_calls.append((tag_name, file_path, has_pos2))
                        else:
                            wrapper_calls.append((tag_name, file_path))
                        if tag_name == "callnative":
                            mod_raw = kv.get("module")
                            meth_raw = kv.get("method")
                            mod_str = ""
                            if mod_raw:
                                if mod_raw[0] == "STRING":
                                    mod_str = mod_raw[1]
                                else:
                                    mod_str = str_vars.get(mod_raw[1], f"${mod_raw[1]}")
                            meth_str = (
                                meth_raw[1]
                                if (meth_raw and meth_raw[0] == "STRING")
                                else (f"${meth_raw[1]}" if meth_raw else "")
                            )
                            callnative_sites.append({
                                "file": file_path,
                                "module": mod_str,
                                "method": meth_str,
                            })
        i += 1


def _is_valid_tag_name(name: str) -> bool:
    if not name or len(name) > 64:
        return False
    # Ignore dynamic variable references (`$t.tag`) and control chars
    if name.startswith("$") or any(ord(ch) < 32 for ch in name):
        return False
    # Ignore whitespace or non-tag punctuation-only strings
    if any(ch.isspace() for ch in name):
        return False
    if name in ("@", "p"):
        return True
    # Valid Artemis tags: ASCII identifiers, optional leading `/` or `&`, or CJK macro names
    return bool(re.fullmatch(r"[/&]?[A-Za-z0-9_.\u3000-\u9fff\uff00-\uffef-]+", name))


def _parse_iet_instruction(body: str) -> tuple[str, dict[str, str]]:
    """Mirror src/script/iet_parser.cpp ParseIetInstruction."""
    i = 0
    n = len(body)
    pos_idx = 0
    attrs: dict[str, str] = {}

    def read_token() -> str | None:
        nonlocal i
        while i < n and body[i].isspace():
            i += 1
        start = i
        if i >= n:
            return None
        quoted = False
        if body[i] == '"':
            quoted = True
            i += 1
        out: list[str] = []
        while i < n:
            c = body[i]
            if quoted:
                if c == '"':
                    i += 1
                    break
                out.append(c)
                i += 1
            else:
                if c.isspace() or c == "=":
                    break
                out.append(c)
                i += 1
        return "".join(out) if i != start else None

    tag = read_token() or ""
    while i < n:
        key = read_token()
        if key is None:
            i += 1
            continue
        if i < n and body[i] == "=":
            i += 1
            quoted = False
            if i < n and body[i] == '"':
                quoted = True
                i += 1
            val_chars: list[str] = []
            while i < n:
                c = body[i]
                if quoted:
                    if c == '"':
                        i += 1
                        break
                    val_chars.append(c)
                    i += 1
                else:
                    if c.isspace():
                        break
                    val_chars.append(c)
                    i += 1
            attrs[key] = "".join(val_chars)
        else:
            attrs[str(pos_idx)] = key
            pos_idx += 1
    return tag, attrs


def scan_iet_text(
    text: str,
    file_path: str,
    direct_calls: list[tuple[str, str]],
    wrapper_calls: list[tuple[str, str]],
    estag_calls: list[tuple[str, str, bool]],
    lua_tags_defs: set[str],
    lua_global_funcs: set[str],
    lua_table_funcs: set[str],
    script_labels: set[str],
    callnative_sites: list[dict[str, str]],
    platform_only_hits: collections.Counter[str],
) -> None:
    """Parse .iet (or text .asb) scripts matching src/script/asb_parser.cpp."""
    in_lua = False
    in_block_comment = False
    lua_lines: list[str] = []

    for raw_line in text.splitlines():
        line = raw_line.rstrip(" \r")
        stripped = line.strip()

        if in_lua:
            if stripped == "[/lua]":
                tokens = tokenize_lua("\n".join(lua_lines))
                scan_lua_tokens(
                    tokens, file_path, direct_calls, wrapper_calls, estag_calls,
                    lua_tags_defs, lua_global_funcs, lua_table_funcs,
                    callnative_sites, platform_only_hits,
                )
                in_lua = False
                lua_lines = []
            else:
                lua_lines.append(raw_line)
            continue

        if in_block_comment:
            if "*/" in line:
                in_block_comment = False
            continue
        if stripped.startswith("/*"):
            if "*/" not in stripped:
                in_block_comment = True
            continue
        if not stripped or stripped.startswith("//"):
            continue
        if len(stripped) > 1 and stripped[0] == "*":
            lbl = stripped[1:].split("//", 1)[0].strip()
            if lbl:
                script_labels.add(lbl)
            continue
        if stripped == "[lua]":
            in_lua = True
            lua_lines = []
            continue

        if len(stripped) >= 2 and stripped[0] == "[":
            # Split balanced bracket groups (matching asb_parser.cpp lines 1160-1190)
            j = 0
            groups: list[str] = []
            balanced = True
            slen = len(stripped)
            while j < slen and stripped[j] == "[":
                depth = 0
                k = j
                in_quote = False
                while k < slen:
                    c = stripped[k]
                    if in_quote:
                        if c == '"':
                            in_quote = False
                        k += 1
                        continue
                    if c == '"':
                        in_quote = True
                        k += 1
                        continue
                    if c == "[":
                        depth += 1
                    elif c == "]":
                        depth -= 1
                        if depth == 0:
                            k += 1
                            break
                    k += 1
                if depth != 0:
                    balanced = False
                    break
                groups.append(stripped[j + 1:k - 1])
                j = k
                while j < slen and stripped[j] in " \t":
                    j += 1
            rest = stripped[j:].lstrip(" \t")
            if balanced and groups and (not rest or rest.startswith("//")):
                for g in groups:
                    tname, attrs = _parse_iet_instruction(g)
                    if _is_valid_tag_name(tname):
                        wrapper_calls.append((tname, file_path))
                        if tname == "callnative":
                            callnative_sites.append({
                                "file": file_path,
                                "module": attrs.get("module", ""),
                                "method": attrs.get("method", ""),
                            })


def scan_binary_asb(
    data: bytes,
    file_path: str,
    direct_calls: list[tuple[str, str]],
    wrapper_calls: list[tuple[str, str]],
    estag_calls: list[tuple[str, str, bool]],
    lua_tags_defs: set[str],
    lua_global_funcs: set[str],
    lua_table_funcs: set[str],
    script_labels: set[str],
    callnative_sites: list[dict[str, str]],
    platform_only_hits: collections.Counter[str],
) -> bool:
    """Parse binary ASB\\0 script (matching src/script/asb_parser.cpp ParseAsb)."""
    if len(data) < 13 or data[:4] != b"ASB\x00":
        return False
    pos = 5
    count = struct.unpack_from("<I", data, pos)[0]
    pos += 4
    dlen = len(data)

    def read_u32() -> int | None:
        nonlocal pos
        if pos + 4 > dlen:
            return None
        v = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        return v

    def read_str() -> str | None:
        nonlocal pos
        slen = read_u32()
        if slen is None or slen > 65536 or pos + slen + 1 > dlen or data[pos + slen] != 0:
            return None
        raw = data[pos:pos + slen]
        pos += slen + 1
        txt, _ = decode_text_auto(raw)
        return txt

    parsed_any = False
    for _ in range(count):
        rec_type = read_u32()
        if rec_type is None:
            break
        cmd = read_str()
        if cmd is None:
            break
        parsed_any = True
        if rec_type == 1:
            if cmd:
                script_labels.add(cmd)
        else:
            _lineno = read_u32()
            nattrs = read_u32()
            if _lineno is None or nattrs is None:
                break
            attrs: dict[str, str] = {}
            ok = True
            for _a in range(nattrs):
                k = read_str()
                v = read_str()
                if k is None or v is None:
                    ok = False
                    break
                attrs[k] = v
            if not ok:
                break
            if cmd == "\x02LUA":
                code = attrs.get("code", "")
                if code:
                    tokens = tokenize_lua(code)
                    scan_lua_tokens(
                        tokens, file_path, direct_calls, wrapper_calls, estag_calls,
                        lua_tags_defs, lua_global_funcs, lua_table_funcs,
                        callnative_sites, platform_only_hits,
                    )
            elif cmd.startswith("\x0b") or cmd.startswith("\x01"):
                continue
            elif _is_valid_tag_name(cmd):
                wrapper_calls.append((cmd, file_path))
                if cmd == "callnative":
                    callnative_sites.append({
                        "file": file_path,
                        "module": attrs.get("module", ""),
                        "method": attrs.get("method", ""),
                    })
    return parsed_any


def _is_engine_tag_shape(name: str) -> bool:
    """Artemis C++ engine tag names are lowercase ASCII (plus `/` or `&` or `@`).
    Mixed-case or uppercase names (e.g. `MV`, `debugToolConverter`) are Lua
    callbacks or script macros rather than C++ engine verbs.
    """
    return name == name.lower() and all(ord(c) < 128 for c in name)


def run_check_scripts(
    vfs: ArtemisVfs,
    engine_tags: set[str],
    registry_source: str,
    max_unknown: int,
) -> tuple[dict[str, Any], list[dict[str, str]]]:
    direct_calls: list[tuple[str, str]] = []
    wrapper_calls: list[tuple[str, str]] = []
    estag_calls: list[tuple[str, str, bool]] = []
    lua_tags_defs: set[str] = set()
    lua_global_funcs: set[str] = set()
    lua_table_funcs: set[str] = set()
    script_labels: set[str] = set()
    callnative_sites: list[dict[str, str]] = []
    platform_only_hits: collections.Counter[str] = collections.Counter()

    counts_by_ext: collections.Counter[str] = collections.Counter()
    binary_asb_count = 0
    text_asb_count = 0
    parse_errors: list[str] = []

    for norm_key in sorted(vfs.files):
        vf = vfs.files[norm_key]
        ext = Path(vf.name).suffix.lower()
        if ext not in SCRIPT_EXTS:
            continue
        if vf.size > MAX_SCRIPT_BYTES:
            parse_errors.append(f"{vf.name}: skipped (exceeds {MAX_SCRIPT_BYTES} bytes)")
            continue
        counts_by_ext[ext] += 1
        try:
            raw = vf.read_bytes()
        except Exception as exc:
            parse_errors.append(f"{vf.name}: read error ({exc})")
            continue

        if ext == ".lua":
            text, _ = decode_text_auto(raw)
            tokens = tokenize_lua(text)
            scan_lua_tokens(
                tokens, vf.name, direct_calls, wrapper_calls, estag_calls,
                lua_tags_defs, lua_global_funcs, lua_table_funcs,
                callnative_sites, platform_only_hits,
            )
        elif ext == ".asb":
            if raw[:4] == b"ASB\x00":
                binary_asb_count += 1
                ok = scan_binary_asb(
                    raw, vf.name, direct_calls, wrapper_calls, estag_calls,
                    lua_tags_defs, lua_global_funcs, lua_table_funcs,
                    script_labels, callnative_sites, platform_only_hits,
                )
                if not ok:
                    parse_errors.append(f"{vf.name}: malformed binary ASB header")
            else:
                text_asb_count += 1
                text, _ = decode_text_auto(raw)
                scan_iet_text(
                    text, vf.name, direct_calls, wrapper_calls, estag_calls,
                    lua_tags_defs, lua_global_funcs, lua_table_funcs,
                    script_labels, callnative_sites, platform_only_hits,
                )
        elif ext == ".iet":
            text, _ = decode_text_auto(raw)
            scan_iet_text(
                text, vf.name, direct_calls, wrapper_calls, estag_calls,
                lua_tags_defs, lua_global_funcs, lua_table_funcs,
                script_labels, callnative_sites, platform_only_hits,
            )

    # Classify every discovered tag call
    engine_hits: collections.Counter[str] = collections.Counter()
    script_defined_hits: collections.Counter[str] = collections.Counter()
    unknown_hits: collections.Counter[str] = collections.Counter()
    unknown_samples: dict[str, list[str]] = collections.defaultdict(list)
    unknown_direct: set[str] = set()

    def record_unknown(tag_name: str, fpath: str, is_direct: bool) -> None:
        unknown_hits[tag_name] += 1
        if is_direct:
            unknown_direct.add(tag_name)
        samples = unknown_samples[tag_name]
        if fpath not in samples and len(samples) < 5:
            samples.append(fpath)

    # Direct e:tag{"name"} calls go to Stage 1/2 engine built-ins or Stage 3 Lua globals.
    for tag_name, fpath in direct_calls:
        if is_engine_tag_implemented(tag_name, engine_tags):
            engine_hits[tag_name] += 1
        elif tag_name in lua_global_funcs or tag_name in lua_tags_defs:
            script_defined_hits[tag_name] += 1
        else:
            record_unknown(tag_name, fpath, is_direct=True)

    # estag{"name", ...} is the Artemis Lua step-queue dispatcher: it routes to
    # _G[name], tags[name], framework module tables (e.g. exf[name]), or e:tag.
    # Calls with a positional 2nd arg (e.g. `estag{"fn", {...}}`) or mixed-case
    # identifiers invoke Lua callbacks rather than C++ engine verbs.
    for tag_name, fpath, has_pos2 in estag_calls:
        if is_engine_tag_implemented(tag_name, engine_tags) and not has_pos2:
            engine_hits[tag_name] += 1
        elif (
            has_pos2
            or not _is_engine_tag_shape(tag_name)
            or tag_name in lua_tags_defs
            or tag_name in lua_global_funcs
            or tag_name in lua_table_funcs
            or tag_name in script_labels
        ):
            script_defined_hits[tag_name] += 1
        else:
            record_unknown(tag_name, fpath, is_direct=False)

    # Wrapper tag{} / eqtag{} / [iet] / binary ASB calls go through tags.* filter,
    # engine built-ins, Lua globals, or .iet/.asb *label macros.
    for tag_name, fpath in wrapper_calls:
        if is_engine_tag_implemented(tag_name, engine_tags):
            engine_hits[tag_name] += 1
        elif (
            not _is_engine_tag_shape(tag_name)
            or tag_name in lua_tags_defs
            or tag_name in lua_global_funcs
            or tag_name in script_labels
        ):
            script_defined_hits[tag_name] += 1
        else:
            record_unknown(tag_name, fpath, is_direct=False)

    matched_unique = len(engine_hits)
    unknown_unique = len(unknown_hits)
    denom = matched_unique + unknown_unique
    coverage_pct = round((matched_unique / denom) * 100.0, 2) if denom > 0 else 100.0

    total_call_sites = (
        sum(engine_hits.values())
        + sum(script_defined_hits.values())
        + sum(unknown_hits.values())
    )
    resolved_call_sites = sum(engine_hits.values()) + sum(script_defined_hits.values())
    call_site_coverage_pct = (
        round((resolved_call_sites / total_call_sites) * 100.0, 2)
        if total_call_sites > 0
        else 100.0
    )

    critical_unknown = sorted(
        t for t in unknown_hits if t.lower() in CRITICAL_ENGINE_TAGS
    )

    unknown_list = [
        {
            "tag": t,
            "hits": cnt,
            "direct_etag": t in unknown_direct,
            "critical": t.lower() in CRITICAL_ENGINE_TAGS,
            "sample_files": unknown_samples[t],
        }
        for t, cnt in unknown_hits.most_common(max_unknown)
    ]

    blockers: list[str] = []
    warnings: list[str] = []

    total_scripts = sum(counts_by_ext.values())
    max_unknown_hits = max(unknown_hits.values()) if unknown_hits else 0
    if total_scripts == 0:
        warnings.append("No .lua, .iet, or .asb scripts found in pack chain")
    if critical_unknown:
        blockers.append(
            f"Critical unimplemented tag(s): {', '.join(critical_unknown)}"
        )
    elif unknown_unique > 0:
        if coverage_pct < 80.0 and unknown_unique >= 5:
            blockers.append(
                f"Low tag coverage ({coverage_pct:.1f}%): {unknown_unique} unimplemented tags"
            )
        elif coverage_pct < 95.0 or unknown_unique > 5 or max_unknown_hits >= 10:
            sample_names = ", ".join(item["tag"] for item in unknown_list[:5])
            warnings.append(
                f"{unknown_unique} unimplemented/unrecognized tag(s) found "
                f"({sample_names}{'...' if unknown_unique > 5 else ''})"
            )
    if parse_errors:
        warnings.append(f"{len(parse_errors)} script parse warning(s)")

    status = "fail" if blockers else ("warn" if warnings else "pass")
    result = {
        "status": status,
        "registry_source": registry_source,
        "engine_tag_count": len(engine_tags),
        "scripts_scanned": total_scripts,
        "scripts_by_ext": dict(sorted(counts_by_ext.items())),
        "binary_asb_count": binary_asb_count,
        "text_asb_count": text_asb_count,
        "matched_engine_tags": matched_unique,
        "matched_engine_tag_hits": sum(engine_hits.values()),
        "matched_tag_names": sorted(engine_hits.keys()),
        "script_defined_tags": len(script_defined_hits),
        "script_defined_tag_hits": sum(script_defined_hits.values()),
        "platform_only_tags": dict(sorted(platform_only_hits.items())),
        "unknown_tag_count": unknown_unique,
        "unknown_tags": unknown_list,
        "unknown_truncated": max(0, unknown_unique - len(unknown_list)),
        "coverage_pct": coverage_pct,
        "call_site_coverage_pct": call_site_coverage_pct,
        "parse_errors": parse_errors[:10],
        "blockers": blockers,
        "warnings": warnings,
    }
    return result, callnative_sites


# =============================================================================
# Check 4: HLSL Shader Compatibility Audit
# =============================================================================

def _strip_c_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.DOTALL)
    src = re.sub(r"//[^\n]*", "", src)
    return src


def _inspect_shader(name: str, raw: bytes) -> dict[str, Any]:
    # Detect compiled DirectX shader bytecode (DXBC or legacy SM2/3 binary token)
    if raw.startswith(b"DXBC"):
        return {
            "file": name,
            "status": "incompatible",
            "language": "compiled-dxbc",
            "features": ["binary_bytecode", "dxbc"],
            "issues": [
                "Precompiled DXBC bytecode cannot be translated at runtime — "
                "offline-transpile with `artemis-pack-macos.py --transpile-dxbc` "
                "(requires `vkd3d-shader`) or provide HLSL/GLSL source"
            ],
            "warnings": [],
            "hint": (
                "Use `python3 tools/artemis-pack-macos.py <game-dir> --transpile-dxbc` "
                "(requires `vkd3d-shader`) to transpile DXBC into bundle GLSL overrides."
            ),
        }
    if len(raw) >= 4 and raw[2:4] == b"\xff\xff":
        return {
            "file": name,
            "status": "incompatible",
            "language": "compiled-d3d9-bytecode",
            "features": ["binary_bytecode", "d3d9-bytecode"],
            "issues": [
                "Precompiled D3D9 SM2/3 binary bytecode cannot be translated at runtime; "
                "provide HLSL or GLSL source"
            ],
            "warnings": [],
            "hint": (
                "Provide HLSL or GLSL source (legacy D3D9 SM2/3 bytecode is not DXBC "
                "and is not handled by --transpile-dxbc)."
            ),
        }

    text, _ = decode_text_auto(raw)
    clean = _strip_c_comments(text)

    is_glsl = bool(
        re.search(
            r"\bgl_FragColor\b|\btexture2D\s*\(|\b#version\b|\blayout\s*\(\s*(?:location|std140)\b",
            clean,
        )
    )
    is_hlsl = bool(
        re.search(
            r"\b(?:tex2D|sampler_state|technique|technique11|register|Texture2D|SamplerState|"
            r"cbuffer|tbuffer|CompileShader|SetPixelShader|SetVertexShader)\b|"
            r"\b(?:float[234]|void)\s+ps\s*\(",
            clean,
        )
        or re.search(
            r":\s*(?:TEXCOORD[0-9]|SV_Position|SV_Target[0-9]?|COLOR[0-9]?)\b",
            clean,
            flags=re.I,
        )
        or re.search(
            r"\.\s*(?:Sample|SampleLevel|SampleBias|SampleGrad|Load|GetDimensions)\s*\(",
            clean,
        )
    )

    features: list[str] = []
    issues: list[str] = []
    warnings: list[str] = []

    for feat, pat in (
        ("tex2D", r"\btex2D\s*\("),
        ("lerp", r"\blerp\s*\("),
        ("saturate", r"\bsaturate\s*\("),
        ("float4", r"\bfloat4\b"),
        ("half4", r"\bhalf4\b"),
        ("sampler_state", r"\bsampler_state\b"),
        ("technique", r"\btechnique\b"),
    ):
        if re.search(pat, clean):
            features.append(feat)

    # Detect helper functions (functions other than vs / ps / main)
    func_names = re.findall(
        r"\b(?:void|float[234]?|half[234]?|int|uint|bool|vec[234])\s+([A-Za-z_][A-Za-z0-9_]*)\s*\([^;]*\)\s*\{",
        clean,
    )
    helpers = [fn for fn in func_names if fn not in ("vs", "ps", "main")]
    if helpers:
        features.append(f"helpers({len(helpers)})")

    # Detect shader models declared in technique passes
    models = sorted(
        set(re.findall(r"\b(?:ps|vs|gs|cs|hs|ds)_[0-9]_[0-9a-z]\b", clean, flags=re.I))
    )

    # Detect supported DX11 SM4/5 VS/PS features (natively translated by hlsl_glsl)
    dx11_feature_hits: list[str] = []
    for feat, pat, flags in (
        ("Texture2D", r"\bTexture2D\b", 0),
        ("SamplerState", r"\bSamplerState\b", 0),
        ("Sample", r"\.\s*(?:Sample|SampleLevel|SampleBias|SampleGrad)\s*\(", 0),
        ("Load", r"\.\s*Load\s*\(", 0),
        ("GetDimensions", r"\.\s*GetDimensions\s*\(", 0),
        ("cbuffer", r"\b(?:cbuffer|tbuffer)\b", 0),
        ("SV_Position", r":\s*SV_Position\b", re.I),
        ("SV_Target", r":\s*SV_Target[0-9]?\b", re.I),
        ("technique11", r"\btechnique11\b", 0),
        ("CompileShader", r"\bCompileShader\s*\(", 0),
    ):
        if re.search(pat, clean, flags=flags):
            dx11_feature_hits.append(feat)

    has_dx11_profile = any(
        re.fullmatch(r"(?:ps|vs)_[45]_[01]", m, flags=re.I) for m in models
    )
    has_dx11_reg = bool(
        re.search(r":\s*register\s*\(\s*[bt][0-9]+\s*\)", clean, flags=re.I)
    )
    if dx11_feature_hits or has_dx11_profile or has_dx11_reg:
        features.append("dx11-sm4/5")
        for feat in dx11_feature_hits:
            if feat not in features:
                features.append(feat)

    if models:
        features.extend(models)

    if re.search(r":\s*(?:COLOR[1-3]|SV_Target[1-3])\b", clean, flags=re.I):
        features.append("mrt")

    # Unsupported shader stages (GS / CS / HS / DS).
    # Allow harmless `SetGeometryShader(NULL)` / `GeometryShader = NULL` boilerplate.
    if (
        re.search(r"\b(?:gs|cs|hs|ds)_[0-9]_[0-9a-z]\b", clean, flags=re.I)
        or re.search(
            r"\b(?:GeometryShader|ComputeShader|HullShader|DomainShader)\b"
            r"(?!\s*=\s*(?:NULL|0)\b)",
            clean,
            flags=re.I,
        )
        or re.search(
            r"\bSet(?:Geometry|Compute|Hull|Domain)Shader\s*\(\s*(?!(?:NULL|0)\s*\))",
            clean,
            flags=re.I,
        )
        or re.search(
            r"\b(?:TriangleStream|PointStream|LineStream|InputPatch|OutputPatch|"
            r"groupshared|GroupMemoryBarrierWithGroupSync|"
            r"AllMemoryBarrierWithGroupSync|DeviceMemoryBarrierWithGroupSync)\b|"
            r"\[\s*(?:maxvertexcount|numthreads|domain|partitioning|"
            r"outputtopology|outputcontrolpoints|patchconstantfunc)\s*\(",
            clean,
            flags=re.I,
        )
    ):
        issues.append("Geometry/compute/tessellation shader stage is not supported")

    # Unsupported DX11 buffer / non-2D texture / comparison sampler resources
    if re.search(
        r"\b(?:RWStructuredBuffer|RWTexture1D|RWTexture2D|RWTexture3D|"
        r"RWByteAddressBuffer|AppendStructuredBuffer|ConsumeStructuredBuffer|"
        r"StructuredBuffer|ByteAddressBuffer|"
        r"Texture1D|Texture1DArray|Texture2DArray|Texture2DMS|Texture2DMSArray|"
        r"Texture3D|TextureCube|TextureCubeArray|SamplerComparisonState)\b|"
        r"\bBuffer\s*<|"
        r"\.\s*(?:SampleCmp|SampleCmpLevelZero)\s*\(",
        clean,
    ):
        issues.append(
            "Unsupported DX11 resource type (UAV/StructuredBuffer/non-2D texture/"
            "comparison sampler is not supported)"
        )

    # MRT beyond 4 color attachments (COLOR4+ / SV_Target4+)
    if re.search(
        r":\s*(?:COLOR(?:[4-9]|[1-9][0-9]+)|SV_Target(?:[4-9]|[1-9][0-9]+))\b",
        clean,
        flags=re.I,
    ):
        issues.append(
            "Multiple Render Targets beyond 4 attachments (COLOR4+/SV_Target4+) "
            "are not supported"
        )

    # Non-blocking translator cautions
    if re.search(r"\btex2Dproj\s*\(", clean):
        warnings.append("Uses tex2Dproj() (verify projective UV compatibility)")

    language = "hlsl" if is_hlsl else ("glsl" if is_glsl else "unknown")
    status = "incompatible" if issues else ("warn" if warnings else "compatible")
    return {
        "file": name,
        "status": status,
        "language": language,
        "features": features,
        "issues": issues,
        "warnings": warnings,
    }


def _is_dx11_shader_path(name: str) -> bool:
    parts = [p.lower() for p in Path(name).parts[:-1]]
    return any(p in ("dx11", "d3d11") for p in parts)


def _norm_parent_dir(name: str) -> str:
    parent = Path(name).parent.as_posix().lower()
    return "" if parent == "." else parent


def run_check_shaders(vfs: ArtemisVfs) -> dict[str, Any]:
    shaders: list[dict[str, Any]] = []
    blockers: list[str] = []
    warnings: list[str] = []

    # Collect .glsl shader stems in VFS as valid OpenGL fallbacks.
    glsl_stems: set[str] = set()
    compat_source_dir_stems: set[tuple[str, str]] = set()
    for norm_key, vf in vfs.files.items():
        p = Path(vf.name)
        if p.suffix.lower() == ".glsl":
            stem_l = p.stem.lower()
            glsl_stems.add(stem_l)
            compat_source_dir_stems.add((_norm_parent_dir(vf.name), stem_l))

    for norm_key in sorted(vfs.files):
        vf = vfs.files[norm_key]
        ext = Path(vf.name).suffix.lower()
        if ext not in SHADER_EXTS:
            continue
        if vf.size > MAX_SHADER_BYTES:
            warnings.append(f"{vf.name}: skipped oversized shader ({vf.size} bytes)")
            continue
        try:
            raw = vf.read_bytes()
        except Exception as exc:
            warnings.append(f"{vf.name}: read error ({exc})")
            continue
        info = _inspect_shader(vf.name, raw)
        shaders.append(info)

    # Identify compatible source shader stems so incompatible DX11-only sidecar
    # variants (e.g. `.../dx11/foo.cso` or `.../dx11/foo.hlsl` with GS/CS) paired
    # with a compatible source/GLSL fallback are not falsely flagged as blockers.
    compat_non_dx11_stems: set[str] = set(glsl_stems)
    for info in shaders:
        if info["status"] in ("compatible", "warn"):
            stem_l = Path(info["file"]).stem.lower()
            compat_source_dir_stems.add((_norm_parent_dir(info["file"]), stem_l))
            if not _is_dx11_shader_path(info["file"]):
                compat_non_dx11_stems.add(stem_l)

    for info in shaders:
        if info["status"] == "incompatible":
            stem_l = Path(info["file"]).stem.lower()
            parent_l = _norm_parent_dir(info["file"])
            if _is_dx11_shader_path(info["file"]) and stem_l in compat_non_dx11_stems:
                info["status"] = "dx11_optional"
                info["note"] = (
                    "DX11-only variant skipped on macOS OpenGL "
                    "(compatible source or GLSL fallback present)"
                )
            elif info["language"] in ("compiled-dxbc", "compiled-d3d9-bytecode") and (
                (parent_l, stem_l) in compat_source_dir_stems or stem_l in glsl_stems
            ):
                info["status"] = "dx11_optional"
                info["note"] = (
                    "Precompiled shader bytecode skipped on macOS OpenGL "
                    "(compatible source or GLSL fallback present)"
                )
            else:
                blockers.append(f"{info['file']}: {'; '.join(info['issues'])}")
        elif info["status"] == "warn":
            warnings.append(f"{info['file']}: {'; '.join(info['warnings'])}")

    compat_count = sum(1 for s in shaders if s["status"] == "compatible")
    dx11_compat_count = sum(
        1
        for s in shaders
        if s["status"] in ("compatible", "warn") and "dx11-sm4/5" in s["features"]
    )
    dx11_opt_count = sum(1 for s in shaders if s["status"] == "dx11_optional")
    dxbc_incompat_count = sum(
        1
        for s in shaders
        if s["status"] == "incompatible" and s["language"] == "compiled-dxbc"
    )
    warn_count = sum(1 for s in shaders if s["status"] == "warn")
    incompat_count = sum(1 for s in shaders if s["status"] == "incompatible")
    status = "fail" if blockers else ("warn" if warnings else "pass")
    return {
        "status": status,
        "total": len(shaders),
        "compatible": compat_count,
        "dx11_compatible": dx11_compat_count,
        "dx11_optional": dx11_opt_count,
        "dxbc_incompatible": dxbc_incompat_count,
        "glsl_fallback_count": len(glsl_stems),
        "warnings_count": warn_count,
        "incompatible": incompat_count,
        "shaders": shaders,
        "blockers": blockers,
        "warnings": warnings,
    }


# =============================================================================
# Check 5: E-mote (.psb / .mmo) Detection
# =============================================================================

def _inspect_psb_header(raw: bytes) -> dict[str, Any]:
    if len(raw) < 8:
        return {"container": "truncated", "version": None, "encrypted": False, "supported": False}

    # LZ4 frame container ("lzfs")
    if raw[:4] == b"\x04\x22\x4d\x18":
        return {"container": "lzfs", "version": None, "encrypted": False, "supported": True}

    # MDF zlib-compressed PSB
    if raw[:3].lower() == b"mdf" and raw[3:4] == b"\x00":
        uncomp_size = struct.unpack_from("<I", raw, 4)[0]
        inner_ver = None
        inner_enc = False
        try:
            dobj = zlib.decompressobj()
            head = dobj.decompress(raw[8:], 16)
            if len(head) >= 8 and head[:4] == b"PSB\x00":
                inner_ver, enc_flags = struct.unpack_from("<HH", head, 4)
                inner_enc = bool(enc_flags & 1)
        except zlib.error:
            return {
                "container": "mdf\\0 (invalid zlib)",
                "version": None,
                "encrypted": False,
                "supported": False,
            }
        supported = inner_ver in (None, 2, 3, 4)
        return {
            "container": "mdf\\0",
            "version": inner_ver,
            "encrypted": inner_enc,
            "uncompressed_bytes": uncomp_size,
            "supported": supported,
        }

    # Raw PSB\0
    if raw[:4] == b"PSB\x00":
        ver, enc_flags = struct.unpack_from("<HH", raw, 4)
        return {
            "container": "PSB\\0",
            "version": ver,
            "encrypted": bool(enc_flags & 1),
            "supported": ver in (2, 3, 4),
        }

    return {
        "container": f"unknown(0x{raw[:4].hex()})",
        "version": None,
        "encrypted": False,
        "supported": False,
    }


def run_check_emote(vfs: ArtemisVfs) -> dict[str, Any]:
    emote_files: list[dict[str, Any]] = []
    formats: collections.Counter[str] = collections.Counter()
    unsupported_files: list[str] = []
    encrypted_count = 0

    for norm_key in sorted(vfs.files):
        vf = vfs.files[norm_key]
        ext = Path(vf.name).suffix.lower()
        if ext not in EMOTE_EXTS:
            continue
        try:
            head = vf.read_bytes(max_bytes=4096)
        except Exception as exc:
            unsupported_files.append(f"{vf.name} (read error: {exc})")
            continue
        info = _inspect_psb_header(head)
        label = info["container"]
        if info["version"] is not None:
            label += f" v{info['version']}"
        if info["encrypted"]:
            label += " (encrypted)"
            encrypted_count += 1
        formats[label] += 1
        if not info["supported"]:
            unsupported_files.append(f"{vf.name} ({label})")
        if len(emote_files) < 25:
            emote_files.append({"file": vf.name, **info})

    count = sum(formats.values())
    blockers: list[str] = []
    warnings: list[str] = []

    if count == 0:
        note = "Unused (0 .psb/.mmo files)"
        status = "pass"
    else:
        if unsupported_files:
            blockers.append(
                f"Unsupported E-mote/PSB header in {len(unsupported_files)} file(s): "
                f"{', '.join(unsupported_files[:3])}"
            )
        warnings.append(
            f"Active E-mote assets ({count} file(s)); runtime supports PSB v2-v4/mdf/lzfs "
            f"(advanced unsupported channels degrade gracefully — see docs/emote-driver-contract.md "
            f"& src/render/emote_features.h)"
        )
        note = (
            f"Active ({count} file(s)); see docs/emote-driver-contract.md and "
            f"src/render/emote_features.h for runtime feature status"
        )
        status = "fail" if blockers else "warn"

    return {
        "status": status,
        "active": count > 0,
        "count": count,
        "encrypted_count": encrypted_count,
        "formats": dict(sorted(formats.items())),
        "samples": emote_files,
        "note": note,
        "blockers": blockers,
        "warnings": warnings,
    }


# =============================================================================
# Check 6: Audio & Video Detection + Homebrew FFmpeg Check
# =============================================================================

ASF_MAGIC = b"\x30\x26\xb2\x75\x8e\x66\xcf\x11\xa6\xd9\x00\xaa\x00\x62\xce\x6c"


def _detect_video_magic(head: bytes) -> dict[str, str]:
    if len(head) < 4:
        return {"container": "unknown", "codec_hint": "too_short"}
    if head.startswith(ASF_MAGIC):
        codecs: list[str] = []
        for fourcc in (b"WMV3", b"WVC1", b"WMV2", b"WMV1", b"MP43"):
            if fourcc in head:
                codecs.append(fourcc.decode("ascii"))
                break
        if b"\x62\x01" in head:
            codecs.append("WMAPro")
        elif b"\x61\x01" in head:
            codecs.append("WMAv2")
        return {
            "container": "ASF/WMV",
            "codec_hint": "/".join(codecs) if codecs else "WMV/WMA",
        }
    if head.startswith(b"OggS"):
        codecs = []
        if b"\x80theora" in head:
            codecs.append("Theora")
        if b"\x01vorbis" in head:
            codecs.append("Vorbis")
        if b"OpusHead" in head:
            codecs.append("Opus")
        return {
            "container": "Ogg",
            "codec_hint": "/".join(codecs) if codecs else "Ogg",
        }
    if len(head) >= 12 and head[4:8] == b"ftyp":
        codecs = []
        if b"avc1" in head:
            codecs.append("H.264")
        elif b"hvc1" in head or b"hev1" in head:
            codecs.append("HEVC")
        elif b"mp4v" in head:
            codecs.append("MPEG-4")
        if b"mp4a" in head:
            codecs.append("AAC")
        return {
            "container": "MP4/MOV",
            "codec_hint": "/".join(codecs) if codecs else "MP4",
        }
    if head.startswith(b"\x1a\x45\xdf\xa3"):
        is_webm = b"webm" in head[:64].lower()
        return {
            "container": "WebM" if is_webm else "Matroska",
            "codec_hint": "VP8/VP9/AV1" if is_webm else "MKV",
        }
    if head.startswith((b"\x00\x00\x01\xba", b"\x00\x00\x01\xb3")):
        return {"container": "MPEG-PS", "codec_hint": "MPEG-1/2"}
    if head.startswith(b"RIFF") and len(head) >= 12 and head[8:12] == b"AVI ":
        return {"container": "AVI", "codec_hint": "AVI"}
    return {"container": f"unknown(0x{head[:4].hex()})", "codec_hint": "unknown"}


def _probe_with_ffprobe(ffprobe_bin: str, path: Path) -> dict[str, Any] | None:
    try:
        proc = subprocess.run(
            [
                ffprobe_bin, "-v", "error",
                "-show_entries", "format=format_name:stream=codec_type,codec_name,width,height",
                "-of", "json",
                str(path),
            ],
            capture_output=True,
            text=True,
            timeout=3,
            check=False,
        )
        if proc.returncode != 0 or not proc.stdout.strip():
            return None
        data = json.loads(proc.stdout)
        fmt = data.get("format", {}).get("format_name", "")
        streams = data.get("streams", [])
        vcodecs = [s.get("codec_name", "") for s in streams if s.get("codec_type") == "video"]
        acodecs = [s.get("codec_name", "") for s in streams if s.get("codec_type") == "audio"]
        dims = next(
            (f"{s['width']}x{s['height']}" for s in streams if s.get("width") and s.get("height")),
            None,
        )
        return {
            "format_name": fmt,
            "video_codecs": [c for c in vcodecs if c],
            "audio_codecs": [c for c in acodecs if c],
            "resolution": dims,
        }
    except Exception:
        return None


def _check_ffmpeg_host() -> dict[str, Any]:
    ffmpeg_bin = shutil.which("ffmpeg")
    ffprobe_bin = shutil.which("ffprobe")
    brew_prefix = None
    brew_ffmpeg = False
    is_macos = platform.system() == "Darwin"

    if is_macos:
        for prefix in ("/opt/homebrew", "/usr/local"):
            opt_ff = Path(prefix) / "opt" / "ffmpeg"
            if opt_ff.is_dir():
                brew_prefix = prefix
                brew_ffmpeg = True
                if not ffmpeg_bin and (opt_ff / "bin" / "ffmpeg").is_file():
                    ffmpeg_bin = str(opt_ff / "bin" / "ffmpeg")
                if not ffprobe_bin and (opt_ff / "bin" / "ffprobe").is_file():
                    ffprobe_bin = str(opt_ff / "bin" / "ffprobe")
                break
            lib_dir = Path(prefix) / "lib"
            if lib_dir.is_dir() and any(lib_dir.glob("libavcodec*.dylib")):
                brew_prefix = prefix
                brew_ffmpeg = True
                break

    return {
        "platform": platform.system(),
        "ffmpeg_available": bool(ffmpeg_bin or brew_ffmpeg),
        "ffmpeg_path": ffmpeg_bin,
        "ffprobe_path": ffprobe_bin,
        "homebrew_ffmpeg": brew_ffmpeg,
        "homebrew_prefix": brew_prefix,
    }


def run_check_media(vfs: ArtemisVfs) -> dict[str, Any]:
    ffmpeg_info = _check_ffmpeg_host()
    ffprobe_bin = ffmpeg_info.get("ffprobe_path")

    ogg_count = 0
    sli_count = 0
    video_files: list[VfsFile] = []
    ogv_keys: set[str] = set()

    for norm_key, vf in sorted(vfs.files.items()):
        ext = Path(vf.name).suffix.lower()
        if ext == ".ogg":
            ogg_count += 1
        elif ext == ".sli":
            sli_count += 1
        elif ext in VIDEO_EXTS or norm_key.startswith("movie/"):
            video_files.append(vf)
            if ext == ".ogv":
                ogv_keys.add(norm_key)

    # Detect paired *_m.ogv alpha VFX videos
    alpha_pairs: list[str] = []
    for key in sorted(ogv_keys):
        p = Path(key)
        stem = p.stem
        if stem.endswith("_m") and len(stem) > 2:
            base_key = str(p.with_name(stem[:-2] + p.suffix).as_posix())
            if base_key in ogv_keys:
                alpha_pairs.append(f"{base_key} + {key}")

    containers: collections.Counter[str] = collections.Counter()
    codecs: collections.Counter[str] = collections.Counter()
    video_samples: list[dict[str, Any]] = []
    probed_loose = 0

    for vf in video_files:
        try:
            head = vf.read_bytes(max_bytes=16384)
        except Exception:
            head = b""
        det = _detect_video_magic(head)
        probe = None
        if ffprobe_bin and vf.loose_path is not None and probed_loose < 20:
            probe = _probe_with_ffprobe(ffprobe_bin, vf.loose_path)
            probed_loose += 1

        if probe:
            vlist = probe["video_codecs"]
            alist = probe["audio_codecs"]
            codec_summary = "/".join(vlist + alist) or det["codec_hint"]
            container_label = det["container"] if not det["container"].startswith("unknown") else probe["format_name"]
        else:
            codec_summary = det["codec_hint"]
            container_label = det["container"]

        containers[container_label] += 1
        codecs[codec_summary] += 1
        if len(video_samples) < 15:
            item: dict[str, Any] = {
                "file": vf.name,
                "source": vf.source,
                "size_bytes": vf.size,
                "container": container_label,
                "codec": codec_summary,
            }
            if probe and probe.get("resolution"):
                item["resolution"] = probe["resolution"]
            video_samples.append(item)

    warnings: list[str] = []
    blockers: list[str] = []
    if video_files and ffmpeg_info["platform"] == "Darwin" and not ffmpeg_info["ffmpeg_available"]:
        warnings.append(
            "Video assets found but Homebrew FFmpeg was not detected on this Mac "
            "(install via `brew install ffmpeg` for movie/VFX playback)"
        )
    unknown_vids = [k for k in containers if k.startswith("unknown")]
    if unknown_vids:
        warnings.append(
            f"Unrecognized video container(s) in movie/video files: {', '.join(unknown_vids)}"
        )

    status = "fail" if blockers else ("warn" if warnings else "pass")
    return {
        "status": status,
        "ogg_audio_count": ogg_count,
        "sli_label_count": sli_count,
        "video_count": len(video_files),
        "ogv_count": len(ogv_keys),
        "alpha_vfx_pair_count": len(alpha_pairs),
        "alpha_vfx_pair_samples": alpha_pairs[:10],
        "containers": dict(sorted(containers.items())),
        "codecs": dict(sorted(codecs.items())),
        "video_samples": video_samples,
        "ffmpeg": ffmpeg_info,
        "blockers": blockers,
        "warnings": warnings,
    }


# =============================================================================
# Check 7: Native DLLs & callnative Audit
# =============================================================================

def _classify_dll_name(dll_name: str) -> tuple[str, str]:
    """Return (category, note) for a Windows DLL filename or module string."""
    base = Path(dll_name.replace("\\", "/")).name.lower()
    if base.endswith(".dll"):
        stem = base[:-4]
    else:
        stem = base
    if stem.startswith("iarsys"):
        return "supported", "Window/desktop helpers bridged natively in mac_main.mm"
    if stem.startswith("d3dcompiler"):
        return "supported", "Replaced by built-in HLSL->GLSL translator (hlsl_glsl.cpp)"
    if any(stem.startswith(pfx) for pfx in RUNTIME_REDIST_PREFIXES):
        return "runtime_redist", "Standard Windows/C++/DX/audio runtime DLL (not needed on macOS)"
    return "unknown", "Third-party Windows native DLL — not natively bridged on macOS"


def run_check_native_dlls(
    vfs: ArtemisVfs,
    callnative_sites: list[dict[str, str]],
) -> dict[str, Any]:
    dll_entries: list[dict[str, Any]] = []
    seen_dlls: set[str] = set()

    if vfs.game_dir.is_dir():
        for item in sorted(vfs.game_dir.iterdir(), key=lambda p: p.name.lower()):
            if item.is_file() and item.suffix.lower() == ".dll":
                cat, note = _classify_dll_name(item.name)
                seen_dlls.add(item.name.lower())
                dll_entries.append({
                    "name": item.name,
                    "category": cat,
                    "note": note,
                    "size_bytes": item.stat().st_size,
                })
        # Also scan one level of subdirectories (excluding .app / savedata) for plugin DLLs
        for sub in sorted(vfs.game_dir.iterdir(), key=lambda p: p.name.lower()):
            if not sub.is_dir():
                continue
            sl = sub.name.lower()
            if sl.startswith(".") or sl.endswith(".app") or sl in ("savedata", "save"):
                continue
            for item in sorted(sub.iterdir(), key=lambda p: p.name.lower()):
                if item.is_file() and item.suffix.lower() == ".dll":
                    rel = f"{sub.name}/{item.name}"
                    if rel.lower() in seen_dlls:
                        continue
                    seen_dlls.add(rel.lower())
                    cat, note = _classify_dll_name(item.name)
                    dll_entries.append({
                        "name": rel,
                        "category": cat,
                        "note": note,
                        "size_bytes": item.stat().st_size,
                    })

    # Inspect callnative modules & methods
    callnative_by_mod: dict[str, dict[str, Any]] = {}
    dynamic_callnative_count = 0
    dynamic_methods: set[str] = set()
    for site in callnative_sites:
        mod = site.get("module", "").strip()
        meth = site.get("method", "").strip()
        fpath = site.get("file", "")
        if not mod or mod.startswith("$"):
            dynamic_callnative_count += 1
            if meth and not meth.startswith("$"):
                dynamic_methods.add(meth)
            continue
        key = Path(mod.replace("\\", "/")).name.lower()
        cat, note = _classify_dll_name(mod)
        rec = callnative_by_mod.setdefault(
            key,
            {
                "module": mod,
                "category": cat,
                "note": note,
                "hits": 0,
                "methods": set(),
                "sample_files": [],
            },
        )
        rec["hits"] += 1
        if meth:
            rec["methods"].add(meth)
        if fpath and fpath not in rec["sample_files"] and len(rec["sample_files"]) < 5:
            rec["sample_files"].append(fpath)

    callnative_modules: list[dict[str, Any]] = []
    for key in sorted(callnative_by_mod):
        rec = callnative_by_mod[key]
        methods_sorted = sorted(rec["methods"])
        callnative_modules.append({
            "module": rec["module"],
            "category": rec["category"],
            "note": rec["note"],
            "hits": rec["hits"],
            "methods": methods_sorted,
            "sample_files": rec["sample_files"],
        })

    blockers: list[str] = []
    warnings: list[str] = []

    unknown_disk_dlls = [d["name"] for d in dll_entries if d["category"] == "unknown"]
    unknown_cn_mods = [m["module"] for m in callnative_modules if m["category"] == "unknown"]

    if unknown_disk_dlls:
        blockers.append(
            f"Unsupported third-party native DLL(s) on disk: {', '.join(unknown_disk_dlls)}"
        )
    if unknown_cn_mods:
        blockers.append(
            f"Unsupported callnative module(s) in scripts: {', '.join(unknown_cn_mods)}"
        )

    status = "fail" if blockers else ("warn" if warnings else "pass")
    return {
        "status": status,
        "dll_files": dll_entries,
        "unknown_dll_files": unknown_disk_dlls,
        "callnative_total_calls": len(callnative_sites),
        "callnative_dynamic_calls": dynamic_callnative_count,
        "callnative_dynamic_methods": sorted(dynamic_methods),
        "callnative_modules": callnative_modules,
        "unknown_callnative_modules": unknown_cn_mods,
        "blockers": blockers,
        "warnings": warnings,
    }


# =============================================================================
# Report Orchestrator & Formatters (Terminal / Markdown / JSON)
# =============================================================================

def detect_default_engine_root() -> Path | None:
    candidate = Path(__file__).resolve().parent.parent
    if (candidate / "src" / "script" / "lua_tag_dispatch.cpp").is_file():
        return candidate
    return None


def scan_game(
    target: Path,
    *,
    engine_root: Path | None = None,
    max_unknown: int = 25,
) -> dict[str, Any]:
    if not target.exists():
        raise FileNotFoundError(f"Target path does not exist: {target}")

    eff_engine_root = engine_root if engine_root is not None else detect_default_engine_root()
    engine_tags, registry_source = load_engine_tag_registry(eff_engine_root)

    vfs = ArtemisVfs(target)
    c1 = run_check_archive(vfs)
    c2 = run_check_system_ini(vfs)
    c3, callnative_sites = run_check_scripts(vfs, engine_tags, registry_source, max_unknown)
    c4 = run_check_shaders(vfs)
    c5 = run_check_emote(vfs)
    c6 = run_check_media(vfs)
    c7 = run_check_native_dlls(vfs, callnative_sites)

    checks = {
        "archive": c1,
        "system_ini": c2,
        "scripts": c3,
        "shaders": c4,
        "emote": c5,
        "media": c6,
        "native_dlls": c7,
    }

    all_blockers: list[str] = []
    all_warnings: list[str] = []
    for cname, cdata in checks.items():
        for b in cdata.get("blockers", []):
            all_blockers.append(f"[{cname}] {b}")
        for w in cdata.get("warnings", []):
            all_warnings.append(f"[{cname}] {w}")

    if all_blockers:
        verdict = "NEEDS_WORK"
        verdict_summary = (
            f"{len(all_blockers)} hard blocker(s) detected; manual engine/script "
            f"porting work is required before running cleanly on macOS."
        )
    elif all_warnings:
        verdict = "LIKELY_COMPATIBLE"
        verdict_summary = (
            f"No hard blockers, with {len(all_warnings)} minor warning(s) to review."
        )
    else:
        verdict = "READY"
        verdict_summary = "All 7 compatibility checks passed cleanly — ready to package for macOS!"

    # Build actionable next commands
    game_dir_str = str(vfs.game_dir)
    save_rel = c2.get("effective", {}).get("SAVEPATH") or "savedata"
    win_save_example = str((vfs.game_dir / save_rel.replace("\\", "/")))
    pack_cmd = (
        f"python3 tools/artemis-pack-macos.py {shlex.quote(game_dir_str)} "
        f"--install-applications"
    )
    if c4.get("dxbc_incompatible", 0) > 0:
        pack_cmd += " --transpile-dxbc"
    next_commands = [
        "bash tools/build-macos.sh",
        pack_cmd,
        f"python3 tools/artemis_save_converter.py win2mac {shlex.quote(win_save_example)} /path/to/mac/savedata",
    ]

    return {
        "tool": "artemis_doctor",
        "target": str(target),
        "game_dir": game_dir_str,
        "verdict": verdict,
        "verdict_summary": verdict_summary,
        "blockers": all_blockers,
        "warnings": all_warnings,
        "checks": checks,
        "next_commands": next_commands,
    }


def _status_badge(status: str, use_color: bool = False) -> str:
    labels = {"pass": "PASS", "warn": "WARN", "fail": "FAIL"}
    lbl = labels.get(status, status.upper())
    if not use_color:
        return f"[{lbl}]"
    colors = {"pass": "\033[32m", "warn": "\033[33m", "fail": "\033[31m"}
    return f"{colors.get(status, '')}[{lbl}]\033[0m"


def _verdict_banner(verdict: str, use_color: bool = False) -> str:
    if not use_color:
        return verdict
    colors = {
        "READY": "\033[1;32m",
        "LIKELY_COMPATIBLE": "\033[1;33m",
        "NEEDS_WORK": "\033[1;31m",
    }
    return f"{colors.get(verdict, '')}{verdict}\033[0m"


def format_terminal_report(report: dict[str, Any], use_color: bool = False) -> str:
    c = report["checks"]
    lines: list[str] = []
    lines.append("=" * 74)
    lines.append(f"Artemis Engine macOS Compatibility Doctor — {report['target']}")
    lines.append(f"Verdict: {_verdict_banner(report['verdict'], use_color)} — {report['verdict_summary']}")
    lines.append("=" * 74)

    # 1. Archive
    a = c["archive"]
    lines.append(
        f"1. Archive & Pack Chain   {_status_badge(a['status'], use_color)} "
        f"mode={a['mode']} volumes={a['volume_count']} unique_files={a['unique_files']} "
        f"loose_overrides={a['loose_overrides']} system.ini={'yes' if a['has_system_ini'] else 'NO'}"
    )
    if a["base_pack"]:
        lines.append(f"   Base pack: {a['base_pack']} (raw pack entries: {a['total_pack_entries']})")

    # 2. system.ini
    s = c["system_ini"]
    eff = s.get("effective", {})
    res_str = f"{eff.get('WIDTH', '?')}x{eff.get('HEIGHT', '?')}"
    lines.append(
        f"2. system.ini & Stage     {_status_badge(s['status'], use_color)} "
        f"stage={res_str} encoding={s.get('encoding') or 'n/a'} "
        f"boot={s.get('boot_script') or 'n/a'} ({'found' if s.get('boot_exists') else 'MISSING'})"
    )
    meta_parts: list[str] = []
    if eff.get("TITLE"):
        meta_parts.append(f"Title: {eff['TITLE']}")
    if eff.get("SAVEPATH"):
        meta_parts.append(f"SAVEPATH: {eff['SAVEPATH']}")
    if eff.get("FIXED_ASPECT_RATIO") is not None:
        meta_parts.append(f"FIXED_ASPECT_RATIO: {eff['FIXED_ASPECT_RATIO']}")
    if meta_parts:
        lines.append("   " + "  |  ".join(meta_parts))

    # 3. Scripts & e:tag
    sc = c["scripts"]
    ext_summary = ", ".join(f"{k}:{v}" for k, v in sc["scripts_by_ext"].items()) or "none"
    lines.append(
        f"3. Script & e:tag         {_status_badge(sc['status'], use_color)} "
        f"coverage={sc['coverage_pct']:.1f}% (call-sites={sc['call_site_coverage_pct']:.1f}%, "
        f"engine={sc['matched_engine_tags']}, script_defined={sc['script_defined_tags']}, "
        f"unknown={sc['unknown_tag_count']})"
    )
    lines.append(
        f"   Scripts: {sc['scripts_scanned']} ({ext_summary})  |  "
        f"Registry: {sc['engine_tag_count']} tags [{sc['registry_source']}]"
    )
    if sc["unknown_tags"]:
        hdr = "   Unimplemented / unknown tags:" if sc["status"] != "pass" else "   Minor unrecognized template/stray tags (non-blocking):"
        lines.append(hdr)
        for item in sc["unknown_tags"]:
            flag = " [CRITICAL]" if item["critical"] else (" [e:tag]" if item["direct_etag"] else "")
            samples = ", ".join(item["sample_files"][:2])
            lines.append(f"     - {item['tag']} ({item['hits']} hits){flag} — {samples}")
        if sc["unknown_truncated"]:
            lines.append(f"     ... and {sc['unknown_truncated']} more (increase --max-unknown)")

    # 4. Shaders
    sh = c["shaders"]
    dx11_sm_note = f" (dx11-sm4/5={sh['dx11_compatible']})" if sh.get("dx11_compatible") else ""
    dx11_note = f" dx11_optional={sh['dx11_optional']}" if sh.get("dx11_optional") else ""
    lines.append(
        f"4. HLSL Shaders           {_status_badge(sh['status'], use_color)} "
        f"total={sh['total']} compatible={sh['compatible']}{dx11_sm_note}{dx11_note} "
        f"warn={sh['warnings_count']} incompatible={sh['incompatible']}"
    )
    for sitem in sh["shaders"]:
        if sitem["status"] not in ("compatible", "dx11_optional"):
            reason = "; ".join(sitem["issues"] or sitem["warnings"])
            lines.append(f"     - {sitem['file']} [{sitem['status']}]: {reason}")

    # 5. E-mote
    em = c["emote"]
    lines.append(
        f"5. E-mote (.psb/.mmo)     {_status_badge(em['status'], use_color)} {em['note']}"
    )
    if em["formats"]:
        fmt_str = ", ".join(f"{k}: {v}" for k, v in em["formats"].items())
        lines.append(f"   Headers: {fmt_str}")

    # 6. Audio & Video
    md = c["media"]
    ff = md["ffmpeg"]
    ff_str = "Homebrew FFmpeg OK" if ff["homebrew_ffmpeg"] else ("FFmpeg OK" if ff["ffmpeg_available"] else "FFmpeg NOT found")
    lines.append(
        f"6. Audio & Video          {_status_badge(md['status'], use_color)} "
        f"videos={md['video_count']} (alpha *_m.ogv pairs={md['alpha_vfx_pair_count']}) "
        f"ogg={md['ogg_audio_count']} sli={md['sli_label_count']} | {ff_str}"
    )
    if md["containers"]:
        c_str = ", ".join(f"{k}:{v}" for k, v in md["containers"].items())
        k_str = ", ".join(f"{k}:{v}" for k, v in md["codecs"].items())
        lines.append(f"   Containers: {c_str}  |  Codecs: {k_str}")

    # 7. Native DLLs
    nd = c["native_dlls"]
    lines.append(
        f"7. Native DLLs            {_status_badge(nd['status'], use_color)} "
        f"disk_dlls={len(nd['dll_files'])} unknown_dlls={len(nd['unknown_dll_files'])} "
        f"callnative_calls={nd['callnative_total_calls']} "
        f"unknown_modules={len(nd['unknown_callnative_modules'])}"
    )
    for d in nd["dll_files"]:
        lines.append(f"   - {d['name']} [{d['category']}]: {d['note']}")
    for m in nd["callnative_modules"]:
        meths = ", ".join(m["methods"][:6]) + ("..." if len(m["methods"]) > 6 else "")
        lines.append(f"   - callnative {m['module']} ({m['hits']} hits) [{m['category']}]: {meths or '(dynamic method)'}")
    if nd.get("callnative_dynamic_methods"):
        dm = ", ".join(nd["callnative_dynamic_methods"][:8])
        if len(nd["callnative_dynamic_methods"]) > 8:
            dm += "..."
        lines.append(f"   - dynamic-module callnative methods ({nd['callnative_dynamic_calls']} calls): {dm}")

    if report["blockers"]:
        lines.append("")
        lines.append("Blockers:")
        for b in report["blockers"]:
            lines.append(f"  ! {b}")
    if report["warnings"]:
        lines.append("")
        lines.append("Warnings:")
        for w in report["warnings"]:
            lines.append(f"  * {w}")

    lines.append("")
    lines.append("Suggested Next Steps:")
    for cmd in report["next_commands"]:
        lines.append(f"  $ {cmd}")
    return "\n".join(lines)


def format_markdown_report(report: dict[str, Any]) -> str:
    c = report["checks"]
    a, s, sc, sh, em, md, nd = (
        c["archive"], c["system_ini"], c["scripts"],
        c["shaders"], c["emote"], c["media"], c["native_dlls"],
    )
    eff = s.get("effective", {})
    lines = [
        f"# Artemis Compatibility Report: `{Path(report['target']).name}`",
        "",
        f"- **Target**: `{report['target']}`",
        f"- **Verdict**: **{report['verdict']}** — {report['verdict_summary']}",
        "",
        "## Summary",
        "",
        "| # | Check | Status | Details |",
        "|---|---|---|---|",
        f"| 1 | Archive & Pack Chain | `{a['status'].upper()}` | mode=`{a['mode']}`, volumes={a['volume_count']}, unique_files={a['unique_files']}, loose_overrides={a['loose_overrides']}, system.ini={'yes' if a['has_system_ini'] else 'no'} |",
        f"| 2 | `system.ini` & Stage | `{s['status'].upper()}` | `{eff.get('WIDTH', '?')}x{eff.get('HEIGHT', '?')}`, encoding=`{s.get('encoding') or 'n/a'}`, boot=`{s.get('boot_script') or 'n/a'}` ({'found' if s.get('boot_exists') else 'missing'}) |",
        f"| 3 | Script & `e:tag` Coverage | `{sc['status'].upper()}` | **{sc['coverage_pct']:.1f}%** ({sc['matched_engine_tags']} engine, {sc['script_defined_tags']} script-defined, {sc['unknown_tag_count']} unknown across {sc['scripts_scanned']} scripts) |",
        f"| 4 | HLSL Shaders | `{sh['status'].upper()}` | total={sh['total']} (compatible={sh['compatible']}, dx11-sm4/5={sh.get('dx11_compatible', 0)}, dx11_optional={sh.get('dx11_optional', 0)}, warn={sh['warnings_count']}, incompatible={sh['incompatible']}) |",
        f"| 5 | E-mote (`.psb`/`.mmo`) | `{em['status'].upper()}` | {em['note']} |",
        f"| 6 | Audio & Video | `{md['status'].upper()}` | videos={md['video_count']} (`*_m.ogv` alpha pairs={md['alpha_vfx_pair_count']}), `.ogg`={md['ogg_audio_count']}, `.sli`={md['sli_label_count']} |",
        f"| 7 | Native DLLs | `{nd['status'].upper()}` | disk_dlls={len(nd['dll_files'])}, unknown_dlls={len(nd['unknown_dll_files'])}, `callnative`={nd['callnative_total_calls']} |",
    ]

    if report["blockers"]:
        lines.extend(["", "## Blockers", ""])
        for b in report["blockers"]:
            lines.append(f"- {b}")

    if report["warnings"]:
        lines.extend(["", "## Warnings", ""])
        for w in report["warnings"]:
            lines.append(f"- {w}")

    if sc["unknown_tags"]:
        lines.extend([
            "",
            "## Unimplemented / Unknown Tags",
            "",
            "| Tag | Hits | Direct `e:tag` | Critical | Sample Files |",
            "|---|---:|---|---|---|",
        ])
        for item in sc["unknown_tags"]:
            samples = ", ".join(f"`{f}`" for f in item["sample_files"][:3])
            lines.append(
                f"| `{item['tag']}` | {item['hits']} | "
                f"{'yes' if item['direct_etag'] else 'no'} | "
                f"{'yes' if item['critical'] else 'no'} | {samples} |"
            )

    lines.extend(["", "## Suggested Next Steps", "", "```bash"])
    lines.extend(report["next_commands"])
    lines.append("```")
    return "\n".join(lines) + "\n"


# =============================================================================
# CLI Entrypoint
# =============================================================================

def _write_output(path_or_dash: str, content: str) -> None:
    if path_or_dash == "-":
        sys.stdout.write(content)
        if not content.endswith("\n"):
            sys.stdout.write("\n")
    else:
        out_path = Path(path_or_dash)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(content, encoding="utf-8")


def build_arg_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="artemis_doctor.py",
        description="Offline Universal Artemis Engine macOS Compatibility Scanner.",
    )
    ap.add_argument(
        "target",
        nargs="?",
        help="Path to Windows Artemis game directory or standalone .pfs archive",
    )
    ap.add_argument(
        "--json",
        nargs="?",
        const="-",
        default=None,
        metavar="PATH",
        help="Output machine-readable JSON report (stdout if omitted or '-', else write file)",
    )
    ap.add_argument(
        "--markdown",
        nargs="?",
        const="-",
        default=None,
        metavar="PATH",
        help="Output Markdown report (stdout if omitted or '-', else write file)",
    )
    ap.add_argument(
        "--engine-root",
        type=Path,
        default=None,
        metavar="DIR",
        help="Engine repo root to scan live implemented tags (default: auto-detect parent of tools/)",
    )
    ap.add_argument(
        "--max-unknown",
        type=int,
        default=25,
        metavar="N",
        help="Max unknown tags/details to list (default: 25)",
    )
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_arg_parser()
    args = ap.parse_args(argv)

    # Handle `--json <target>` or `--markdown <target>` gracefully if user put
    # the optional-arg flag before the positional <game-dir|pack.pfs>.
    target_str = args.target
    if target_str is None:
        for flag_attr in ("json", "markdown"):
            val = getattr(args, flag_attr)
            if val is not None and val != "-":
                p = Path(val)
                if p.exists() and (p.is_dir() or p.suffix.lower() == ".pfs"):
                    target_str = val
                    setattr(args, flag_attr, "-")
                    break
    if not target_str:
        ap.error("the following arguments are required: target (<game-dir|pack.pfs>)")

    if args.max_unknown < 0:
        ap.error("--max-unknown must be >= 0")

    try:
        report = scan_game(
            Path(target_str),
            engine_root=args.engine_root,
            max_unknown=args.max_unknown,
        )
    except (FileNotFoundError, OSError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    stdout_used = False
    if args.json is not None:
        _write_output(args.json, json.dumps(report, ensure_ascii=False, indent=2))
        if args.json == "-":
            stdout_used = True
    if args.markdown is not None:
        _write_output(args.markdown, format_markdown_report(report))
        if args.markdown == "-":
            stdout_used = True
    if not stdout_used:
        use_color = sys.stdout.isatty() and os.environ.get("NO_COLOR") is None
        print(format_terminal_report(report, use_color=use_color))
    return 0


if __name__ == "__main__":
    sys.exit(main())
