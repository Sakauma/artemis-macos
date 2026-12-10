#!/usr/bin/env python3
"""artemis_save_converter.py — Lossless Bidirectional Windows <-> macOS Save Converter for Artemis Engine.

Converts complete Artemis Engine (BOW* v1003) `savedata/` directories in both
directions without losing progress, settings, CG/BGM/scene unlocks, read-text
flags, thumbnails, or script VM state:

  Windows (Artemis Engine BOW* v1003)  <--->  macOS (artemis-mac)

Formats handled:
  - System / Global banks (customizable via --system-file / --global-file):
      * Windows `system.dat` (BOWX v1003, root field 1: `s.*` variables)
      * Windows `saveg.dat`  (BOWG v1003, root field 1: read_lines, field 2: `g.*` Pluto blobs)
      * macOS `system.dat`   (raw VariableBank merging `g.*` + `s.*`, sanitizing leaked slot vars)
  - Slot saves (customizable via --slot-pattern, default `save*.dat`):
      * Windows native `BOWS` v1003 (full sub-object directory in Artemis CSerializer FIFO order)
      * macOS `BOWS` v1003 + field 200 `ARCV` v2 sidecar (stripped & rebuilt for Windows)
      * macOS standalone `ARCV` v2 and legacy `ARCV` v1 checkpoints
  - Pluto 2.x payloads:
      * 64-bit little-endian binary Pluto (Windows x86-64 & macOS ARM64)
      * 32-bit little-endian binary Pluto (auto-upgraded to 64-bit)
      * Legacy `pluto.lua` text format (pure-data parser, ZERO eval/exec; upgraded to 64-bit binary)
  - Thumbnails (`*.png`):
      * Validates PNG chunks/CRC/dimensions; normalizes macOS 8-bit RGBA (color_type=6)
        to Windows 8-bit RGB (color_type=2) when exporting to Windows.

Usage:
  python3 tools/artemis_save_converter.py win2mac <win_savedata_dir> <mac_out_dir>
  python3 tools/artemis_save_converter.py mac2win <mac_savedata_dir> <win_out_dir>
  python3 tools/artemis_save_converter.py inspect <savedata_dir_or_file>
  python3 tools/artemis_save_converter.py verify  <savedata_dir_or_file>

Never modifies source directories; refuses to write in-place unless `--force` is given.
Pure Python 3 standard library (no third-party dependencies).
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import datetime
import fnmatch
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import struct
import sys
from typing import Any
import zlib

# =============================================================================
# Constants & Engine Definitions
# =============================================================================

BOW_VERSION = 1003
DEFAULT_SYSTEM_FILE = "system.dat"
DEFAULT_GLOBAL_FILE = "saveg.dat"
DEFAULT_SLOT_PATTERN = "save*.dat"
MAX_EXPANDED_BYTES = 64 * 1024 * 1024
MAX_PLUTO_BYTES = 16 * 1024 * 1024
MAX_PLUTO_OBJECTS = 262144
MAX_PLUTO_DEPTH = 128
NATIVE_SIDECAR_FIELD = 200

# Windows-runtime identity keys stored in Windows `system.dat` (BOWX).
# Must be stripped when converting Win -> Mac because e.g. s.windowsfeaturelevel=45056
# activates DX11/NIS shaders incompatible with macOS GL.
WIN_IDENTITY_KEYS = frozenset({
    "s.windowsversion",
    "s.windowsfeaturelevel",
    "s.builddate",
    "s.copyright",
    "s.llp64",
    "s.engineversion",
    "s.minimumsupportversion",
    "s.savepath",
    "s.datapath",
    "s.windowstouch",
    "s.overflowed",
})

# Default Artemis read-line entry written by Windows Artemis Engine in saveg.dat field 1.
DEFAULT_READ_LINES: dict[str, list[int]] = {
    "system/first.iet": [8, 7, 6, 5, 4, 3, 2, 1, 0],
}

# Exact root field deserialization order in Windows Artemis Engine CSerializer (BOWS v1003).
# Each tuple: (field_id, kind) where kind describes how CSerializer's FIFO
# sub-object queue is consumed:
#   "leaf"          : no sub-object popped
#   "self_obj"      : BeginReadField(fid, 1) pops 1 object (plus nested if noted)
#   "caret"         : field 3 — CCaret self_obj + recursive children + Command sub-obj
#   "caret_stack"   : field 4 — u32 count + count * CCaret sub-objs
#   "cmd_map_vec"   : field 24/26 — map<str, vec<Command>> (each Command is a sub-obj)
#   "cmd_map"       : field 53/66/67/75/76 — map<str, Command> (each Command is a sub-obj)
#   "cmd_vec_u32"   : field 56/78/83 — u32 count + count * (u32, Command sub-obj)
#   "map_str_obj"   : field 19/20 — map<str, obj>
#   "vec_obj"       : field 13/14/59/60/18/25 — container with sub-objects
#   "bgm_flag"      : field 28 — u8; field 29 is ONLY read if field 28 != 0!
#   "bgm_cmd"       : field 29 — Command self_obj (only read when field 28 != 0)
#   "var_bank"      : field 30 — Bank self_obj {1,2,3} + scope sub-objects in field 3
ARTEMIS_ROOT_FIELD_ORDER: list[tuple[int, str]] = [
    (1, "leaf"),
    (72, "leaf"),
    (19, "map_str_obj"),
    (2, "leaf"),
    (73, "leaf"),
    (74, "leaf"),
    (36, "leaf"),
    (71, "leaf"),
    (3, "caret"),
    (4, "caret_stack"),
    (6, "leaf"),
    (51, "leaf"),
    (7, "leaf"),
    (8, "leaf"),
    (5, "leaf"),
    (9, "leaf"),
    (39, "leaf"),
    (57, "leaf"),
    (58, "leaf"),
    (35, "leaf"),
    (68, "leaf"),
    (81, "leaf"),
    (82, "leaf"),
    (11, "leaf"),
    (12, "leaf"),
    (63, "self_obj"),
    (13, "vec_obj"),
    (14, "vec_obj"),
    (59, "vec_obj"),
    (60, "vec_obj"),
    (15, "leaf"),
    (16, "leaf"),
    (62, "leaf"),
    (52, "leaf"),
    (61, "leaf"),
    (17, "leaf"),
    (37, "leaf"),
    (20, "map_str_obj"),
    (18, "vec_obj"),
    (79, "leaf"),
    (56, "cmd_vec_u32"),
    (78, "cmd_vec_u32"),
    (40, "self_obj"),
    (41, "self_obj"),
    (42, "self_obj"),
    (43, "self_obj"),
    (44, "self_obj"),
    (45, "self_obj"),
    (46, "self_obj"),
    (47, "self_obj"),
    (48, "self_obj"),
    (49, "self_obj"),
    (83, "cmd_vec_u32"),
    (77, "self_obj"),
    (33, "self_obj"),
    (34, "leaf"),
    (38, "leaf"),
    (50, "leaf"),
    (69, "leaf"),
    (70, "leaf"),
    (84, "leaf"),
    (80, "leaf"),
    (24, "cmd_map_vec"),
    (25, "vec_obj"),
    (66, "cmd_map"),
    (67, "cmd_map"),
    (75, "cmd_map"),
    (76, "cmd_map"),
    (26, "cmd_map_vec"),
    (53, "cmd_map"),
    (28, "bgm_flag"),
    (29, "bgm_cmd"),
    (65, "self_obj"),
    (30, "var_bank"),
    (64, "leaf"),
    (31, "self_obj"),
]
ARTEMIS_ROOT_RANK = {fid: idx for idx, (fid, _) in enumerate(ARTEMIS_ROOT_FIELD_ORDER)}
# Backward-compatible aliases
HENPRI_ROOT_FIELD_ORDER = ARTEMIS_ROOT_FIELD_ORDER
HENPRI_ROOT_RANK = ARTEMIS_ROOT_RANK


class SaveFormatError(Exception):
    """Raised on malformed, truncated, or unsupported save payloads."""


# =============================================================================
# Lossless Pluto 2.x AST & Codec (Binary 64/32-bit + Legacy Pure-Data Text)
# =============================================================================

@dataclass(frozen=True)
class PlutoNil:
    pass


@dataclass(frozen=True)
class PlutoBool:
    value: bool


@dataclass(frozen=True)
class PlutoNumber:
    bits: int  # Exact IEEE-754 little-endian uint64 bit pattern

    @property
    def float_value(self) -> float:
        return struct.unpack("<d", struct.pack("<Q", self.bits))[0]

    @classmethod
    def from_float(cls, v: float) -> "PlutoNumber":
        return cls(struct.unpack("<Q", struct.pack("<d", v))[0])


@dataclass(frozen=True)
class PlutoString:
    raw: bytes

    @property
    def text(self) -> str:
        return self.raw.decode("utf-8", "replace")

    @classmethod
    def from_str(cls, s: str) -> "PlutoString":
        return cls(s.encode("utf-8"))


class PlutoTable:
    """Mutable reference-identity table preserving cycles and exact key order."""

    __slots__ = ("metatable", "entries")

    def __init__(self, metatable: Any = None, entries: list[tuple[Any, Any]] | None = None):
        self.metatable = PlutoNil() if metatable is None else metatable
        self.entries: list[tuple[Any, Any]] = [] if entries is None else entries

    def get_str(self, key: str) -> Any:
        kb = key.encode("utf-8")
        for k, v in self.entries:
            if isinstance(k, PlutoString) and k.raw == kb:
                return v
        return None

    def set_str(self, key: str, value: Any) -> None:
        kb = key.encode("utf-8")
        for i, (k, _) in enumerate(self.entries):
            if isinstance(k, PlutoString) and k.raw == kb:
                self.entries[i] = (k, value)
                return
        self.entries.append((PlutoString(kb), value))

    def to_py(self, seen: set[int] | None = None) -> Any:
        if seen is None:
            seen = set()
        if id(self) in seen:
            return "<cycle>"
        seen.add(id(self))
        out: dict[Any, Any] = {}
        for k, v in self.entries:
            pk = pluto_to_py(k, seen)
            if not isinstance(pk, (str, int, float, bool, bytes)):
                pk = repr(pk)
            out[pk] = pluto_to_py(v, seen)
        seen.remove(id(self))
        return out


@dataclass(frozen=True)
class PlutoPermanent:
    key: Any


def pluto_to_py(val: Any, seen: set[int] | None = None) -> Any:
    if isinstance(val, PlutoNil):
        return None
    if isinstance(val, PlutoBool):
        return val.value
    if isinstance(val, PlutoNumber):
        fv = val.float_value
        if math.isfinite(fv) and fv == int(fv) and abs(fv) < (1 << 53):
            return int(fv)
        return fv
    if isinstance(val, PlutoString):
        try:
            return val.raw.decode("utf-8")
        except UnicodeDecodeError:
            return val.raw
    if isinstance(val, PlutoTable):
        return val.to_py(seen)
    if isinstance(val, PlutoPermanent):
        return {"__permanent__": pluto_to_py(val.key, seen)}
    return val


def pluto_is_legacy_text(buf: bytes) -> bool:
    return len(buf) > 0 and buf[0] in (ord("t"), ord("\n"))


def decode_pluto_binary(buf: bytes, word: int) -> Any:
    if len(buf) > MAX_PLUTO_BYTES:
        raise SaveFormatError("Pluto payload exceeds max size")
    pos = 0
    calls = 0
    refs: dict[int, Any] = {}

    def get_int(n: int = 4) -> int:
        nonlocal pos
        if pos + n > len(buf):
            raise SaveFormatError("truncated Pluto binary stream")
        v = int.from_bytes(buf[pos:pos + n], "little")
        pos += n
        return v

    def read_val(depth: int = 0) -> Any:
        nonlocal pos, calls
        if depth > MAX_PLUTO_DEPTH:
            raise SaveFormatError("Pluto nesting too deep")
        calls += 1
        if calls > MAX_PLUTO_OBJECTS:
            raise SaveFormatError("Pluto object graph exceeds limits")
        first = get_int(4)
        ref = get_int(4)
        if first == 0:
            if ref == 0:
                return PlutoNil()
            if ref not in refs:
                raise SaveFormatError(f"invalid Pluto reference {ref}")
            return refs[ref]
        if first != 1 or ref == 0 or ref > MAX_PLUTO_OBJECTS or ref in refs:
            raise SaveFormatError(f"invalid Pluto header first={first} ref={ref}")
        vtype = get_int(4)
        if vtype == 1:  # LUA_TBOOLEAN
            b = get_int(4)
            if b > 1:
                raise SaveFormatError(f"invalid Pluto boolean {b}")
            val: Any = PlutoBool(b != 0)
            refs[ref] = val
            return val
        if vtype == 3:  # LUA_TNUMBER
            bits = get_int(8)
            val = PlutoNumber(bits)
            refs[ref] = val
            return val
        if vtype == 4:  # LUA_TSTRING
            slen = get_int(word)
            if slen > len(buf) - pos:
                raise SaveFormatError("invalid Pluto string length")
            raw = buf[pos:pos + slen]
            pos += slen
            val = PlutoString(raw)
            refs[ref] = val
            return val
        if vtype == 5:  # LUA_TTABLE
            special = get_int(4)
            if special != 0:
                raise SaveFormatError("Pluto special persistence closure unsupported")
            tbl = PlutoTable()
            refs[ref] = tbl
            mt = read_val(depth + 1)
            if not isinstance(mt, (PlutoNil, PlutoTable)):
                raise SaveFormatError("invalid Pluto metatable")
            tbl.metatable = mt
            while True:
                k = read_val(depth + 1)
                if isinstance(k, PlutoNil):
                    break
                if isinstance(k, PlutoNumber) and math.isnan(k.float_value):
                    raise SaveFormatError("NaN Pluto table key")
                v = read_val(depth + 1)
                tbl.entries.append((k, v))
            return tbl
        if vtype == 101:  # Permanent
            pkey = read_val(depth + 1)
            val = PlutoPermanent(pkey)
            refs[ref] = val
            return val
        raise SaveFormatError(f"unsupported Pluto type {vtype}")

    root = read_val()
    if pos != len(buf):
        raise SaveFormatError(f"trailing Pluto bytes: {len(buf) - pos}")
    return root


def decode_pluto_legacy_text(buf: bytes) -> Any:
    """Pure-data parser for legacy `pluto.lua` text format (zero code execution)."""
    if len(buf) > MAX_PLUTO_BYTES:
        raise SaveFormatError("legacy Pluto payload too large")
    s = buf.decode("latin1")
    n = len(s)
    pos = 0
    ops = 0
    tables: dict[int, PlutoTable] = {}

    def guard() -> None:
        nonlocal ops
        ops += 1
        if ops > MAX_PLUTO_OBJECTS:
            raise SaveFormatError("legacy Pluto graph exceeds limits")

    def skip_hs() -> None:
        nonlocal pos
        while pos < n and s[pos] in (" ", "\t"):
            pos += 1

    def skip_blanks() -> None:
        nonlocal pos
        while pos < n:
            skip_hs()
            if pos < n and s[pos] in ("\n", "\r"):
                pos += 1
            else:
                break

    def expect_eol() -> None:
        nonlocal pos
        skip_hs()
        if pos == n:
            return
        if s[pos] == "\r":
            pos += 1
        if pos < n and s[pos] == "\n":
            pos += 1
            return
        raise SaveFormatError(f"unexpected trailing tokens in legacy Pluto at {pos}")

    def consume(ch: str) -> bool:
        nonlocal pos
        skip_hs()
        if pos < n and s[pos] == ch:
            pos += 1
            return True
        return False

    def match_word(w: str) -> bool:
        nonlocal pos
        skip_hs()
        wl = len(w)
        if s[pos:pos + wl] != w:
            return False
        if pos + wl < n and (s[pos + wl].isalnum() or s[pos + wl] == "_"):
            return False
        pos += wl
        return True

    def parse_tid() -> int | None:
        nonlocal pos
        skip_hs()
        if pos + 1 >= n or s[pos] != "t" or not s[pos + 1].isdigit():
            return None
        p = pos + 1
        while p < n and s[p].isdigit():
            p += 1
        if p < n and (s[p].isalpha() or s[p] == "_"):
            return None
        tid = int(s[pos + 1:p])
        if tid <= 0:
            raise SaveFormatError("invalid legacy Pluto table id")
        pos = p
        return tid

    def parse_string() -> PlutoString:
        nonlocal pos
        pos += 1  # skip opening '"'
        out = bytearray()
        esc_map = {
            "a": 7, "b": 8, "f": 12, "n": 10, "r": 13, "t": 9, "v": 11,
            "\\": 92, '"': 34, "'": 39, "\n": 10,
        }
        while pos < n:
            ch = s[pos]
            pos += 1
            if ch == '"':
                return PlutoString(bytes(out))
            if ch in ("\n", "\r"):
                raise SaveFormatError("unterminated legacy Pluto string")
            if ch != "\\":
                out.append(ord(ch))
                continue
            if pos >= n:
                raise SaveFormatError("truncated escape in legacy Pluto string")
            esc = s[pos]
            pos += 1
            if esc in esc_map:
                out.append(esc_map[esc])
            elif esc == "\r":
                if pos < n and s[pos] == "\n":
                    pos += 1
                out.append(10)
            elif esc.isdigit():
                digits = esc
                for _ in range(2):
                    if pos < n and s[pos].isdigit():
                        digits += s[pos]
                        pos += 1
                    else:
                        break
                code = int(digits)
                if code > 255:
                    raise SaveFormatError("invalid numeric escape in legacy Pluto string")
                out.append(code)
            else:
                raise SaveFormatError(f"unsupported escape \\{esc} in legacy Pluto string")
        raise SaveFormatError("unterminated legacy Pluto string")

    def parse_number() -> PlutoNumber:
        nonlocal pos
        start = pos
        if pos < n and s[pos] in ("-", "+"):
            pos += 1
        has_digits = False
        while pos < n and s[pos].isdigit():
            has_digits = True
            pos += 1
        if pos < n and s[pos] == ".":
            pos += 1
            while pos < n and s[pos].isdigit():
                has_digits = True
                pos += 1
        if not has_digits:
            raise SaveFormatError("invalid legacy Pluto number")
        if pos < n and s[pos] in ("e", "E"):
            pos += 1
            if pos < n and s[pos] in ("-", "+"):
                pos += 1
            exp_digits = False
            while pos < n and s[pos].isdigit():
                exp_digits = True
                pos += 1
            if not exp_digits:
                raise SaveFormatError("invalid legacy Pluto exponent")
        if pos < n and (s[pos].isalnum() or s[pos] in ("_", ".")):
            raise SaveFormatError("invalid legacy Pluto number suffix")
        fv = float(s[start:pos])
        if not math.isfinite(fv):
            raise SaveFormatError("non-finite legacy Pluto number")
        return PlutoNumber.from_float(fv)

    def parse_value() -> Any:
        guard()
        skip_hs()
        if pos >= n:
            raise SaveFormatError("unexpected EOF in legacy Pluto value")
        if s[pos] == '"':
            return parse_string()
        if match_word("nil"):
            return PlutoNil()
        if match_word("true"):
            return PlutoBool(True)
        if match_word("false"):
            return PlutoBool(False)
        tid = parse_tid()
        if tid is not None:
            if tid not in tables:
                raise SaveFormatError(f"undeclared legacy Pluto table t{tid}")
            return tables[tid]
        if s[pos].isdigit() or s[pos] in ("-", "+", "."):
            return parse_number()
        raise SaveFormatError(f"unsupported expression in legacy Pluto at {pos}")

    while True:
        skip_blanks()
        if pos >= n:
            break
        guard()
        if match_word("return"):
            result = parse_value()
            expect_eol()
            skip_blanks()
            if pos != n:
                raise SaveFormatError("trailing data after legacy Pluto return")
            return result
        tid = parse_tid()
        if tid is None:
            raise SaveFormatError(f"invalid statement in legacy Pluto at {pos}")
        if consume("="):
            if not (consume("{") and consume("}")):
                raise SaveFormatError("legacy Pluto table init must be {}")
            expect_eol()
            if tid in tables:
                raise SaveFormatError(f"duplicate legacy Pluto table t{tid}")
            tables[tid] = PlutoTable()
            continue
        if consume("["):
            if tid not in tables:
                raise SaveFormatError(f"assignment to undeclared legacy Pluto table t{tid}")
            key = parse_value()
            if isinstance(key, PlutoNil):
                raise SaveFormatError("nil key in legacy Pluto table")
            if not (consume("]") and consume("=")):
                raise SaveFormatError("malformed legacy Pluto field assignment")
            val = parse_value()
            expect_eol()
            tables[tid].entries.append((key, val))
            continue
        raise SaveFormatError(f"unsupported legacy Pluto statement at {pos}")
    raise SaveFormatError("legacy Pluto data missing return statement")


def decode_pluto(buf: bytes) -> tuple[str, Any]:
    """Decode any Pluto value (64-bit binary, 32-bit binary, or legacy text).
    Returns (kind, ast_value) where kind in {'empty', 'pluto64', 'pluto32', 'legacy_text'}.
    """
    if not buf:
        return ("empty", PlutoNil())
    if pluto_is_legacy_text(buf):
        return ("legacy_text", decode_pluto_legacy_text(buf))
    last_err: Exception | None = None
    for word, tag in ((8, "pluto64"), (4, "pluto32")):
        try:
            return (tag, decode_pluto_binary(buf, word))
        except SaveFormatError as exc:
            last_err = exc
    raise SaveFormatError(f"invalid Pluto payload: {last_err}")


def encode_pluto_binary(root: Any, word: int = 8) -> bytes:
    """Encode Pluto AST into exact Pluto 2.x binary format (default 64-bit)."""
    out = bytearray()
    calls = 0
    # Match Lua value-equality deduplication for primitives (bool, number, string)
    # and object-identity deduplication for tables (PlutoTable).
    prim_refs: dict[Any, int] = {}
    tbl_refs: dict[int, int] = {}

    def put_int(v: int, n: int = 4) -> None:
        if len(out) + n > MAX_PLUTO_BYTES:
            raise SaveFormatError("encoded Pluto exceeds max size")
        out.extend(v.to_bytes(n, "little"))

    def write_val(val: Any, depth: int = 0) -> None:
        nonlocal calls
        if depth > MAX_PLUTO_DEPTH:
            raise SaveFormatError("Pluto encode nesting too deep")
        calls += 1
        if calls > MAX_PLUTO_OBJECTS:
            raise SaveFormatError("Pluto encode object limit exceeded")
        if isinstance(val, PlutoNil) or val is None:
            put_int(0, 4)
            put_int(0, 4)
            return

        if isinstance(val, PlutoTable):
            existing = tbl_refs.get(id(val))
            if existing is not None:
                put_int(0, 4)
                put_int(existing, 4)
                return
            ref = calls
            tbl_refs[id(val)] = ref
        elif isinstance(val, PlutoNumber) and math.isnan(val.float_value):
            ref = calls  # NaN cannot be used as reference key
        elif isinstance(val, (PlutoBool, PlutoNumber, PlutoString, PlutoPermanent)):
            existing = prim_refs.get(val)
            if existing is not None:
                put_int(0, 4)
                put_int(existing, 4)
                return
            ref = calls
            prim_refs[val] = ref
        else:
            raise SaveFormatError(f"cannot encode Pluto node {type(val).__name__}")

        put_int(1, 4)
        put_int(ref, 4)

        if isinstance(val, PlutoPermanent):
            put_int(101, 4)
            write_val(val.key, depth + 1)
        elif isinstance(val, PlutoBool):
            put_int(1, 4)
            put_int(1 if val.value else 0, 4)
        elif isinstance(val, PlutoNumber):
            put_int(3, 4)
            put_int(val.bits, 8)
        elif isinstance(val, PlutoString):
            put_int(4, 4)
            put_int(len(val.raw), word)
            if len(out) + len(val.raw) > MAX_PLUTO_BYTES:
                raise SaveFormatError("encoded Pluto exceeds max size")
            out.extend(val.raw)
        elif isinstance(val, PlutoTable):
            put_int(5, 4)
            put_int(0, 4)  # no special persistence
            write_val(val.metatable, depth + 1)
            for k, v in val.entries:
                write_val(k, depth + 1)
                write_val(v, depth + 1)
            put_int(0, 4)
            put_int(0, 4)

    write_val(root)
    return bytes(out)


def normalize_pluto_bytes(buf: bytes, target_word: int = 8) -> tuple[bytes, str]:
    """Validate a Pluto blob and convert 32-bit or legacy text to target binary width.
    If already valid binary at `target_word`, preserves exact original bytes.
    """
    kind, ast = decode_pluto(buf)
    if kind == "empty":
        return buf, kind
    expected_tag = "pluto64" if target_word == 8 else "pluto32"
    if kind == expected_tag:
        return buf, kind
    return encode_pluto_binary(ast, word=target_word), f"{kind}->{expected_tag}"


def maybe_normalize_var_value(key: str, val: bytes, target_word: int = 8) -> tuple[bytes, str]:
    """If variable holds a Pluto payload (g.*, scr, log, btn, or binary Pluto header),
    validate and upgrade to target_word binary Pluto; plain strings pass through untouched.
    """
    is_known_pluto = (
        key in ("g.script", "g.system", "g.config", "scr", "log", "btn")
        or key.startswith("g.savedata.")
    )
    if not val:
        return val, "empty"
    if is_known_pluto:
        if val == b"0":
            return val, "plain"
        return normalize_pluto_bytes(val, target_word=target_word)
    # Opportunistic check: legacy text Pluto or binary Pluto header on other keys
    if pluto_is_legacy_text(val) and (b"return " in val):
        try:
            return normalize_pluto_bytes(val, target_word=target_word)
        except SaveFormatError:
            return val, "plain"
    return val, "plain"


# =============================================================================
# Low-level Binary Reader / Writer & VariableBank / ARCV v1 / ARCV v2 Codecs
# =============================================================================

class BinReader:
    __slots__ = ("buf", "pos", "end")

    def __init__(self, buf: bytes, pos: int = 0, end: int | None = None):
        self.buf = buf
        self.pos = pos
        self.end = len(buf) if end is None else end

    def left(self) -> int:
        return self.end - self.pos

    def take(self, n: int) -> bytes:
        if n < 0 or n > self.left():
            raise SaveFormatError(f"truncated read ({n} > {self.left()})")
        out = self.buf[self.pos:self.pos + n]
        self.pos += n
        return out

    def u8(self) -> int:
        if self.pos >= self.end:
            raise SaveFormatError("truncated u8")
        v = self.buf[self.pos]
        self.pos += 1
        return v

    def u32(self) -> int:
        raw = self.take(4)
        return struct.unpack("<I", raw)[0]

    def u64(self) -> int:
        raw = self.take(8)
        return struct.unpack("<Q", raw)[0]

    def f64(self) -> float:
        raw = self.take(8)
        v = struct.unpack("<d", raw)[0]
        if not math.isfinite(v):
            raise SaveFormatError("non-finite double")
        return v

    def boolean(self) -> bool:
        b = self.u8()
        if b > 1:
            raise SaveFormatError(f"invalid boolean {b}")
        return b != 0

    def bytes_str(self) -> bytes:
        n = self.u32()
        return self.take(n)

    def utf8_str(self) -> str:
        return self.bytes_str().decode("utf-8", "replace")

    def string_map(self) -> list[tuple[str, bytes]]:
        cnt = self.u32()
        if cnt > self.left() // 8:
            raise SaveFormatError("truncated string map")
        out: list[tuple[str, bytes]] = []
        seen: set[str] = set()
        for _ in range(cnt):
            k = self.utf8_str()
            v = self.bytes_str()
            if k in seen:
                raise SaveFormatError(f"duplicate key {k!r}")
            seen.add(k)
            out.append((k, v))
        return out

    def check_end(self) -> None:
        if self.pos != self.end:
            raise SaveFormatError(f"trailing bytes ({self.end - self.pos})")


class BinWriter:
    __slots__ = ("buf",)

    def __init__(self) -> None:
        self.buf = bytearray()

    def size(self) -> int:
        return len(self.buf)

    def u8(self, v: int) -> None:
        self.buf.append(v & 0xFF)

    def u32(self, v: int) -> None:
        self.buf.extend(struct.pack("<I", v & 0xFFFFFFFF))

    def u64(self, v: int) -> None:
        self.buf.extend(struct.pack("<Q", v & 0xFFFFFFFFFFFFFFFF))

    def f64(self, v: float) -> None:
        self.buf.extend(struct.pack("<d", v))

    def raw(self, data: bytes) -> None:
        self.buf.extend(data)

    def bytes_str(self, data: bytes) -> None:
        self.u32(len(data))
        self.buf.extend(data)

    def utf8_str(self, s: str) -> None:
        self.bytes_str(s.encode("utf-8"))

    def string_map(self, items: dict[str, bytes] | list[tuple[str, bytes]]) -> None:
        pairs = list(items.items()) if isinstance(items, dict) else list(items)
        self.u32(len(pairs))
        for k, v in pairs:
            self.utf8_str(k)
            self.bytes_str(v)

    def to_bytes(self) -> bytes:
        return bytes(self.buf)


def decode_variable_bank(data: bytes, checkpoint: bool = False) -> dict[str, bytes]:
    if len(data) < 4 or len(data) > MAX_EXPANDED_BYTES:
        raise SaveFormatError("invalid VariableBank size")
    if checkpoint:
        if len(data) < 16 or data[:4] != b"ARCV":
            raise SaveFormatError("invalid ARCV v1 magic")
        ver = struct.unpack_from("<I", data, 4)[0]
        if ver != 1:
            raise SaveFormatError(f"unsupported ARCV v1 version {ver}")
        expected = zlib.crc32(data[:-4]) & 0xFFFFFFFF
        actual = struct.unpack_from("<I", data, len(data) - 4)[0]
        if actual != expected:
            raise SaveFormatError("ARCV v1 CRC32 mismatch")
        r = BinReader(data, 8, len(data) - 4)
    else:
        r = BinReader(data, 0, len(data))
    pairs = r.string_map()
    r.check_end()
    return dict(pairs)


def encode_variable_bank(vars_map: dict[str, bytes], checkpoint: bool = False) -> bytes:
    w = BinWriter()
    if checkpoint:
        w.raw(b"ARCV")
        w.u32(1)
    # Deterministic sorted key order matching std::map<std::string, std::string>
    w.string_map([(k, vars_map[k]) for k in sorted(vars_map)])
    if checkpoint:
        crc = zlib.crc32(w.buf) & 0xFFFFFFFF
        w.u32(crc)
    return w.to_bytes()


@dataclass
class SavedCommand:
    name: str
    attrs: dict[str, str]
    line: int = 0xFFFFFFFF


@dataclass
class NativeCaret:
    state: int = 0
    prev_state: int = 0
    file: str = ""
    line: int = 0
    children: list["NativeCaret"] = field(default_factory=list)
    command: SavedCommand = field(default_factory=lambda: SavedCommand("", {}, 0))


@dataclass
class CheckpointV2:
    variables: dict[str, bytes] = field(default_factory=dict)
    flow_file: str = ""
    flow_pc: int = 0
    flow_frames: list[tuple[str, int]] = field(default_factory=list)
    scene: list[SavedCommand] = field(default_factory=list)
    audio: list[SavedCommand] = field(default_factory=list)


def decode_checkpoint_v2(data: bytes) -> CheckpointV2:
    if len(data) < 12 or len(data) > MAX_EXPANDED_BYTES or data[:4] != b"ARCV":
        raise SaveFormatError("invalid ARCV v2 header")
    ver = struct.unpack_from("<I", data, 4)[0]
    if ver != 2:
        raise SaveFormatError(f"unsupported ARCV version {ver}")
    expected = zlib.crc32(data[:-4]) & 0xFFFFFFFF
    actual = struct.unpack_from("<I", data, len(data) - 4)[0]
    if actual != expected:
        raise SaveFormatError("ARCV v2 CRC32 mismatch")
    r = BinReader(data, 8, len(data) - 4)

    def read_sec() -> BinReader:
        sz = r.u32()
        b = r.pos
        r.take(sz)
        return BinReader(data, b, b + sz)

    sec_vars = read_sec()
    sec_flow = read_sec()
    sec_scopes = read_sec()
    sec_scene = read_sec()
    sec_audio = read_sec() if r.left() > 0 else None
    sec_backlog = read_sec() if r.left() > 0 else None
    r.check_end()

    cp = CheckpointV2()
    cp.variables = dict(sec_vars.string_map())
    sec_vars.check_end()

    # Flow
    cp.flow_file = sec_flow.utf8_str()
    cp.flow_pc = sec_flow.u64()
    for _ in range(3):
        sec_flow.boolean()  # loaded, halted, pc_pending

    def skip_wait(fr: BinReader) -> None:
        for _ in range(6):
            fr.boolean()
        fr.bytes_str()
        fr.bytes_str()
        fr.u64()
        fr.f64()

    skip_wait(sec_flow)
    gcnt = sec_flow.u32()
    for _ in range(gcnt):
        sec_flow.bytes_str()
        sec_flow.bytes_str()
    fcnt = sec_flow.u32()
    for _ in range(fcnt):
        ffile = sec_flow.utf8_str()
        fpc = sec_flow.u64()
        sec_flow.boolean()
        sec_flow.boolean()
        skip_wait(sec_flow)
        cp.flow_frames.append((ffile, fpc))
    sec_flow.check_end()

    # Validate scopes section
    scnt = sec_scopes.u32()
    for _ in range(scnt):
        ecnt = sec_scopes.u32()
        for _ in range(ecnt):
            sec_scopes.bytes_str()
            sec_scopes.boolean()
            sec_scopes.bytes_str()
    sec_scopes.check_end()

    def parse_cmds(sr: BinReader) -> list[SavedCommand]:
        cnt = sr.u32()
        cmds: list[SavedCommand] = []
        for _ in range(cnt):
            cname = sr.utf8_str()
            acnt = sr.u32()
            attrs: dict[str, str] = {}
            for _ in range(acnt):
                ak = sr.utf8_str()
                av = sr.utf8_str()
                attrs[ak] = av
            cmds.append(SavedCommand(cname, attrs, 0xFFFFFFFF))
        sr.check_end()
        return cmds

    cp.scene = parse_cmds(sec_scene)
    if sec_audio is not None:
        cp.audio = parse_cmds(sec_audio)
    if sec_backlog is not None:
        # Validate backlog section structurally
        sec_backlog.bytes_str()
        for _ in range(3):
            sec_backlog.boolean()
        pcnt = sec_backlog.u32()
        for _ in range(pcnt):
            for _ in range(4):
                sec_backlog.f64()
            sec_backlog.bytes_str()
            sec_backlog.bytes_str()
            sec_backlog.f64()
            acnt = sec_backlog.u32()
            for _ in range(acnt):
                sec_backlog.bytes_str()
                sec_backlog.bytes_str()
        sec_backlog.check_end()

    return cp


# =============================================================================
# BOWS / BOWG / BOWX v1003 Container Parser, Writer & Windows FIFO Verifier
# =============================================================================

@dataclass
class BowsArchive:
    magic: str
    version: int
    raw: bytes
    dir_offset: int
    objects: dict[int, dict[int, int]]  # start -> {field_id: field_offset}

    def field_span(self, obj_start: int, fid: int, limit: int | None = None) -> tuple[int, int]:
        if obj_start not in self.objects or fid not in self.objects[obj_start]:
            raise SaveFormatError(f"missing BOWS field obj={obj_start} fid={fid}")
        fields = self.objects[obj_start]
        begin = fields[fid]
        end = self.dir_offset if limit is None else limit
        for off in fields.values():
            if begin < off < end:
                end = off
        if begin > end:
            raise SaveFormatError(f"invalid BOWS field bounds obj={obj_start} fid={fid}")
        return begin, end

    def field_bytes(self, obj_start: int, fid: int, limit: int | None = None) -> bytes:
        b, e = self.field_span(obj_start, fid, limit)
        return self.raw[b:e]

    def has_root_field(self, fid: int) -> bool:
        return fid in self.objects.get(0, {})


def parse_bows(blob: bytes, expected_magic: tuple[str, ...] = ("BOWS", "BOWG", "BOWX")) -> BowsArchive:
    if len(blob) < 16 or len(blob) > MAX_EXPANDED_BYTES:
        raise SaveFormatError("invalid BOW* file size")
    magic = blob[:4].decode("ascii", "replace")
    if magic not in expected_magic:
        raise SaveFormatError(f"unexpected BOW* magic {magic!r}")
    ver, expanded = struct.unpack_from("<II", blob, 4)
    if ver != BOW_VERSION:
        raise SaveFormatError(f"unsupported BOW* version {ver}")
    if expanded < 8 or expanded > MAX_EXPANDED_BYTES:
        raise SaveFormatError(f"invalid BOW* expanded size {expanded}")
    try:
        dobj = zlib.decompressobj()
        raw = dobj.decompress(blob[12:], expanded + 1)
        raw += dobj.flush()
        if not dobj.eof or dobj.unused_data:
            raise SaveFormatError("invalid/trailing BOW* zlib stream")
    except zlib.error as exc:
        raise SaveFormatError(f"BOW* zlib inflate error: {exc}") from exc
    if len(raw) != expanded:
        raise SaveFormatError(f"BOW* expanded size mismatch ({len(raw)} != {expanded})")

    dir_offset = struct.unpack_from("<I", raw, len(raw) - 4)[0]
    if dir_offset > len(raw) - 8:
        raise SaveFormatError("invalid BOW* directory offset")

    r = BinReader(raw, dir_offset, len(raw) - 4)
    obj_count = r.u32()
    if obj_count == 0 or obj_count > r.left() // 8:
        raise SaveFormatError("invalid BOW* directory object count")
    objects: dict[int, dict[int, int]] = {}
    for _ in range(obj_count):
        start = r.u32()
        nfields = r.u32()
        if start > dir_offset or start in objects or nfields > r.left() // 8:
            raise SaveFormatError(f"invalid BOW* object entry start={start}")
        fields: dict[int, int] = {}
        for _ in range(nfields):
            fid = r.u32()
            off = r.u32()
            if off < start or off > dir_offset or fid in fields:
                raise SaveFormatError(f"invalid BOW* field entry obj={start} fid={fid}")
            fields[fid] = off
        objects[start] = fields
    r.check_end()
    if 0 not in objects:
        raise SaveFormatError("BOW* root object (0) missing")
    return BowsArchive(magic=magic, version=ver, raw=raw, dir_offset=dir_offset, objects=objects)


def wrap_bows(magic: str, body: bytes, objects: list[tuple[int, list[tuple[int, int]]]], level: int = 9) -> bytes:
    w = BinWriter()
    w.raw(body)
    dir_offset = w.size()
    w.u32(len(objects))
    for start, fields in objects:
        w.u32(start)
        w.u32(len(fields))
        for fid, off in fields:
            w.u32(fid)
            w.u32(off)
    w.u32(dir_offset)
    expanded = w.to_bytes()
    compressed = zlib.compress(expanded, level)
    hdr = magic.encode("ascii") + struct.pack("<II", BOW_VERSION, len(expanded))
    return hdr + compressed


def decode_bowx_system(blob: bytes) -> dict[str, bytes]:
    arc = parse_bows(blob, expected_magic=("BOWX", "BOWS"))
    f1 = arc.field_bytes(0, 1)
    r = BinReader(f1)
    pairs = r.string_map()
    r.check_end()
    return dict(pairs)


def encode_bowx_system(vars_map: dict[str, bytes], bowx: bool = True) -> bytes:
    w = BinWriter()
    w.string_map([(k, vars_map[k]) for k in sorted(vars_map)])
    return wrap_bows("BOWX" if bowx else "BOWS", w.to_bytes(), [(0, [(1, 0)])])


def decode_bowg_globals(blob: bytes) -> tuple[dict[str, list[int]], dict[str, bytes]]:
    arc = parse_bows(blob, expected_magic=("BOWG",))
    # Field 1: read-line sets
    r1 = BinReader(arc.field_bytes(0, 1))
    scnt = r1.u32()
    read_lines: dict[str, list[int]] = {}
    for _ in range(scnt):
        sname = r1.utf8_str()
        lcnt = r1.u32()
        if lcnt > r1.left() // 4:
            raise SaveFormatError("truncated BOWG read-line set")
        read_lines[sname] = [r1.u32() for _ in range(lcnt)]
    r1.check_end()
    # Field 2: g.* variables
    r2 = BinReader(arc.field_bytes(0, 2))
    gvars = dict(r2.string_map())
    r2.check_end()
    return read_lines, gvars


def encode_bowg_globals(read_lines: dict[str, list[int]], gvars: dict[str, bytes]) -> bytes:
    w = BinWriter()
    f1_off = w.size()
    w.u32(len(read_lines))
    for sname in sorted(read_lines):
        w.utf8_str(sname)
        lines = read_lines[sname]
        w.u32(len(lines))
        for ln in lines:
            w.u32(ln)
    f2_off = w.size()
    w.string_map([(k, gvars[k]) for k in sorted(gvars)])
    return wrap_bows("BOWG", w.to_bytes(), [(0, [(1, f1_off), (2, f2_off)])])


# --- BOWS slot field decoders/encoders ---

def _decode_command(r: BinReader) -> SavedCommand:
    line = r.u32()
    name = r.utf8_str()
    pairs = r.string_map()
    attrs = {k: v.decode("utf-8", "replace") for k, v in pairs}
    return SavedCommand(name=name, attrs=attrs, line=line)


def _decode_caret(r: BinReader, depth: int = 0) -> NativeCaret:
    if depth > 16:
        raise SaveFormatError("CCaret nesting too deep")
    state = r.u32()
    prev_state = r.u32()
    file = r.utf8_str()
    line = r.u32()
    nc = r.u32()
    if nc > r.left() // 32:
        raise SaveFormatError("truncated CCaret children")
    children = [_decode_caret(r, depth + 1) for _ in range(nc)]
    cmd = _decode_command(r)
    return NativeCaret(state=state, prev_state=prev_state, file=file, line=line,
                       children=children, command=cmd)


def _decode_command_sets(raw: bytes) -> dict[str, list[SavedCommand]]:
    r = BinReader(raw)
    n = r.u32()
    out: dict[str, list[SavedCommand]] = {}
    for _ in range(n):
        lid = r.utf8_str()
        cnt = r.u32()
        cmds = [_decode_command(r) for _ in range(cnt)]
        out[lid] = cmds
    r.check_end()
    return out


def _decode_command_map(raw: bytes) -> dict[str, SavedCommand]:
    r = BinReader(raw)
    n = r.u32()
    out: dict[str, SavedCommand] = {}
    for _ in range(n):
        cid = r.utf8_str()
        out[cid] = _decode_command(r)
    r.check_end()
    return out


def _encode_command(w: BinWriter, cmd: SavedCommand, objs: list[tuple[int, list[tuple[int, int]]]]) -> None:
    start = w.size()
    f2 = start
    w.u32(cmd.line)
    f3 = w.size()
    w.utf8_str(cmd.name)
    f4 = w.size()
    w.string_map([(k, cmd.attrs[k].encode("utf-8")) for k in sorted(cmd.attrs)])
    objs.append((start, [(2, f2), (3, f3), (4, f4)]))


def _encode_caret(w: BinWriter, caret: NativeCaret, objs: list[tuple[int, list[tuple[int, int]]]]) -> None:
    start = w.size()
    idx = len(objs)
    objs.append((start, []))
    f1 = w.size()
    w.u32(caret.state)
    f2 = w.size()
    w.u32(caret.prev_state)
    f3 = w.size()
    w.utf8_str(caret.file)
    f4 = w.size()
    w.u32(caret.line)
    f6 = w.size()
    w.u32(len(caret.children))
    for child in caret.children:
        _encode_caret(w, child, objs)
    f8 = w.size()
    _encode_command(w, caret.command, objs)
    objs[idx] = (start, [(1, f1), (2, f2), (3, f3), (4, f4), (6, f6), (8, f8)])


def _encode_command_sets(w: BinWriter, sets: dict[str, list[SavedCommand]],
                         objs: list[tuple[int, list[tuple[int, int]]]]) -> None:
    w.u32(len(sets))
    for lid in sorted(sets):
        w.utf8_str(lid)
        cmds = sets[lid]
        w.u32(len(cmds))
        for c in cmds:
            _encode_command(w, c, objs)


def _encode_command_map(w: BinWriter, cmap: dict[str, SavedCommand],
                        objs: list[tuple[int, list[tuple[int, int]]]]) -> None:
    w.u32(len(cmap))
    for cid in sorted(cmap):
        w.utf8_str(cid)
        _encode_command(w, cmap[cid], objs)


def verify_bows_win_fifo(arc: BowsArchive) -> tuple[bool, str]:
    """Verify that a BOWS slot archive satisfies Windows Artemis Engine's
    CSerializer FIFO sub-object directory invariant (BOWS v1003).
    """
    if arc.magic != "BOWS":
        return False, f"expected BOWS magic, got {arc.magic}"
    root = arc.objects[0]
    # Check unknown root fields (like macOS field 200)
    unknown = [fid for fid in root if fid not in ARTEMIS_ROOT_RANK]
    if unknown:
        return False, f"contains non-Windows root fields: {unknown}"

    # Check root fields are in ascending offset order matching Artemis CSerializer order
    ordered_present = [fid for fid, _ in ARTEMIS_ROOT_FIELD_ORDER if fid in root]
    offsets = [root[fid] for fid in ordered_present]
    if offsets != sorted(offsets):
        return False, "root fields are not ordered in Windows Artemis Engine deserialization order"

    # Build the exact FIFO deque Windows Artemis constructs (sorted ascending by start offset)
    sorted_starts = sorted(arc.objects.keys())
    if not sorted_starts or sorted_starts[0] != 0:
        return False, "root object 0 is not first in directory"
    fifo = sorted_starts[1:]
    qpos = 0

    def pop_obj(expected_start: int, required_fids: tuple[int, ...], label: str) -> dict[int, int]:
        nonlocal qpos
        if qpos >= len(fifo):
            raise SaveFormatError(f"FIFO underflow at {label} (expected start={expected_start})")
        actual_start = fifo[qpos]
        qpos += 1
        if actual_start != expected_start:
            raise SaveFormatError(
                f"FIFO mismatch at {label}: popped start={actual_start}, expected {expected_start}"
            )
        fmap = arc.objects[actual_start]
        for rf in required_fids:
            if rf not in fmap:
                raise SaveFormatError(f"sub-object {label}@{actual_start} missing field {rf}")
        return fmap

    def walk_command(r: BinReader, label: str) -> None:
        pop_obj(r.pos, (2, 3, 4), label)
        _decode_command(r)

    def walk_caret(r: BinReader, label: str, depth: int = 0) -> None:
        if depth > 16:
            raise SaveFormatError("caret nesting too deep")
        pop_obj(r.pos, (1, 2, 3, 4, 6, 8), label)
        r.u32()  # state
        r.u32()  # prev_state
        r.bytes_str()  # file
        r.u32()  # line
        nc = r.u32()
        for ci in range(nc):
            walk_caret(r, f"{label}.child[{ci}]", depth + 1)
        walk_command(r, f"{label}.cmd")

    # Note: full 76-field Windows saves also have internal sub-objects in fields like
    # 19/63/13/59/60/20/18/56/40..49/83/77/33/25/66/67/75/76/65/31.
    # For EVERY present field we know exact sub-object count or span-bounded sub-objects.
    bgm_active = False
    try:
        for fid, kind in ARTEMIS_ROOT_FIELD_ORDER:
            if fid not in root:
                continue
            b, e = arc.field_span(0, fid)
            if kind == "leaf":
                # Must not contain any directory sub-objects
                if qpos < len(fifo) and b <= fifo[qpos] < e:
                    raise SaveFormatError(f"unexpected sub-object inside leaf field {fid}")
            elif kind == "bgm_flag":
                bgm_active = arc.raw[b] != 0
            elif kind == "bgm_cmd":
                if not bgm_active:
                    raise SaveFormatError("field 29 present while field 28 == 0")
                r = BinReader(arc.raw, b, e)
                walk_command(r, "f29(bgm)")
                r.check_end()
            elif kind == "caret":
                r = BinReader(arc.raw, b, e)
                walk_caret(r, "f3(current_caret)")
                r.check_end()
            elif kind == "caret_stack":
                r = BinReader(arc.raw, b, e)
                cnt = r.u32()
                for fi in range(cnt):
                    walk_caret(r, f"f4[{fi}]")
                r.check_end()
            elif kind == "cmd_map_vec":
                r = BinReader(arc.raw, b, e)
                nsets = r.u32()
                for si in range(nsets):
                    lid = r.utf8_str()
                    ncmds = r.u32()
                    for ci in range(ncmds):
                        walk_command(r, f"f{fid}[{lid}][{ci}]")
                r.check_end()
            elif kind == "cmd_map":
                r = BinReader(arc.raw, b, e)
                nitems = r.u32()
                for _ in range(nitems):
                    cid = r.utf8_str()
                    walk_command(r, f"f{fid}[{cid}]")
                r.check_end()
            elif kind == "var_bank":
                bf = pop_obj(b, (2,), "f30(var_bank)")
                # Validate field 2 string map
                v_b, v_e = arc.field_span(b, 2, e)
                vr = BinReader(arc.raw, v_b, v_e)
                vr.string_map()
                vr.check_end()
                # Validate optional field 3 scope sub-objects
                if 3 in bf:
                    s_b, s_e = arc.field_span(b, 3, e)
                    sr = BinReader(arc.raw, s_b, s_e)
                    scnt = sr.u32()
                    for si in range(scnt):
                        pop_obj(sr.pos, (1, 2, 3), f"f30.scope[{si}]")
                        sr.u32(); sr.u32(); sr.u32()
                    sr.check_end()
            else:
                # Original Win-only rich fields (19, 63, 13, 14, 59, 60, 20, 18,
                # 56, 78, 40..49, 83, 77, 33, 25, 65, 31): consume all directory
                # objects strictly inside [b, e).
                if kind == "self_obj":
                    if qpos >= len(fifo) or fifo[qpos] != b:
                        raise SaveFormatError(f"missing self-object for field {fid}@{b}")
                while qpos < len(fifo) and b <= fifo[qpos] < e:
                    qpos += 1
        if qpos != len(fifo):
            return False, f"{len(fifo) - qpos} unconsumed sub-object(s) remaining in FIFO queue"
    except SaveFormatError as exc:
        return False, str(exc)
    return True, "ok"


@dataclass
class WinBowsSlotModel:
    """Intermediate representation for synthesizing a Windows-valid Artemis BOWS v1003 slot."""
    variables: dict[str, bytes]
    text: dict[str, list[SavedCommand]]
    layer_sets: dict[str, list[SavedCommand]]
    bgm: SavedCommand | None = None
    se: dict[str, SavedCommand] = field(default_factory=dict)
    current_caret: NativeCaret | None = None
    caret_stack: list[NativeCaret] = field(default_factory=list)
    macros: list[str] = field(default_factory=lambda: ["macro.iet"])
    rclick_script: str = "rclick.iet"
    layer_set_name: str = "1.80.mw.adv_adv"
    layer_set_stack: list[str] = field(default_factory=lambda: ["", "1.80.mw.adv_adv", "1.80.mw.adv_adv"])
    automode: int = 0
    skip: int = 0
    rclick_allow: int = 0
    autosave_mode: int = 1


def encode_win_bows_slot(model: WinBowsSlotModel) -> bytes:
    """Emit a pure Windows Artemis-conformant BOWS v1003 slot archive with
    exact root field order and complete FIFO sub-object directory.
    """
    w = BinWriter()
    objects: list[tuple[int, list[tuple[int, int]]]] = [(0, [])]
    root_fields: list[tuple[int, int]] = []

    # 1, 72, 2, 73, 74, 36, 71
    root_fields.append((1, w.size())); w.u8(model.automode)
    root_fields.append((72, w.size())); w.u8(0)
    root_fields.append((2, w.size())); w.u8(model.skip)
    root_fields.append((73, w.size())); w.u8(0)
    root_fields.append((74, w.size())); w.u8(0)
    root_fields.append((36, w.size()))
    w.u32(len(model.macros))
    for m in model.macros:
        w.utf8_str(m)
    root_fields.append((71, w.size())); w.u8(0)

    # 3: current CCaret (default: system/save.asb:3 as written by Windows Artemis Engine)
    cur = model.current_caret
    if cur is None:
        cur = NativeCaret(state=0, prev_state=4, file="system/save.asb", line=3,
                          children=[], command=SavedCommand("", {}, 0))
    root_fields.append((3, w.size()))
    _encode_caret(w, cur, objects)

    # 4: CCaret stack (default: system/script.asb:40 calllua clickEnd)
    stack = model.caret_stack
    if not stack:
        stack = [NativeCaret(
            state=1, prev_state=0, file="system/script.asb", line=40, children=[],
            command=SavedCommand("calllua", {"function": "clickEnd"}, 71),
        )]
    root_fields.append((4, w.size()))
    w.u32(len(stack))
    for fr in stack:
        _encode_caret(w, fr, objects)

    # 6, 51, 7, 8, 5, 11, 12
    root_fields.append((6, w.size())); w.u8(model.rclick_allow)
    root_fields.append((51, w.size())); w.utf8_str(model.rclick_script)
    root_fields.append((7, w.size())); w.u8(0)
    root_fields.append((8, w.size())); w.u32(0)
    root_fields.append((5, w.size())); w.u32(model.autosave_mode)
    root_fields.append((11, w.size())); w.utf8_str(model.layer_set_name)
    root_fields.append((12, w.size()))
    w.u32(len(model.layer_set_stack))
    for ls in model.layer_set_stack:
        w.utf8_str(ls)

    # 24: text command sets
    root_fields.append((24, w.size()))
    _encode_command_sets(w, model.text, objects)

    # 26: layer command sets
    root_fields.append((26, w.size()))
    _encode_command_sets(w, model.layer_sets, objects)

    # 53: SE commands map
    if model.se:
        root_fields.append((53, w.size()))
        _encode_command_map(w, model.se, objects)

    # 28 & 29: BGM flag + splay command (field 29 ONLY emitted when field 28 == 1)
    root_fields.append((28, w.size()))
    if model.bgm is not None:
        w.u8(1)
        root_fields.append((29, w.size()))
        _encode_command(w, model.bgm, objects)
    else:
        w.u8(0)

    # 30: Variable bank sub-object {1: prefix flags, 2: vars, 3: scopes}
    bank_off = w.size()
    root_fields.append((30, bank_off))
    f1_off = w.size()
    w.u32(1)
    w.u8(0x27)
    f2_off = w.size()
    w.string_map([(k, model.variables[k]) for k in sorted(model.variables)])
    f3_off = w.size()
    w.u32(1)
    scope_off = w.size()
    w.u32(0); w.u32(0); w.u32(0)
    objects.append((bank_off, [(1, f1_off), (2, f2_off), (3, f3_off)]))
    objects.append((scope_off, [(1, scope_off), (2, scope_off + 4), (3, scope_off + 8)]))

    objects[0] = (0, root_fields)
    blob = wrap_bows("BOWS", w.to_bytes(), objects, level=9)
    # Self-verify FIFO invariant on every emitted slot!
    ok, msg = verify_bows_win_fifo(parse_bows(blob, ("BOWS",)))
    if not ok:
        raise SaveFormatError(f"internal error: generated BOWS failed FIFO verification: {msg}")
    return blob


# =============================================================================
# PNG Thumbnail Validator & RGBA -> RGB Normalizer (Pure Stdlib)
# =============================================================================

PNG_SIG = b"\x89PNG\r\n\x1a\n"


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def inspect_png(data: bytes) -> dict[str, Any]:
    if len(data) < 33 or data[:8] != PNG_SIG:
        raise SaveFormatError("invalid PNG signature")
    pos = 8
    ihdr = None
    idat = bytearray()
    saw_iend = False
    while pos + 12 <= len(data):
        ln = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4:pos + 8]
        if pos + 12 + ln > len(data):
            raise SaveFormatError("truncated PNG chunk")
        payload = data[pos + 8:pos + 8 + ln]
        crc_actual = struct.unpack_from(">I", data, pos + 8 + ln)[0]
        crc_expect = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        if crc_actual != crc_expect:
            raise SaveFormatError(f"PNG CRC mismatch in chunk {ctype!r}")
        if ctype == b"IHDR":
            if ln != 13:
                raise SaveFormatError("invalid PNG IHDR length")
            w, h, bd, ct, comp, filt, inter = struct.unpack(">IIBBBBB", payload)
            ihdr = {
                "width": w, "height": h, "bit_depth": bd,
                "color_type": ct, "interlace": inter,
            }
        elif ctype == b"IDAT":
            idat.extend(payload)
        elif ctype == b"IEND":
            saw_iend = True
            pos += 12 + ln
            break
        pos += 12 + ln
    if ihdr is None or not saw_iend:
        raise SaveFormatError("PNG missing IHDR or IEND")
    # Verify IDAT decompresses cleanly
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as exc:
        raise SaveFormatError(f"corrupt PNG IDAT stream: {exc}") from exc
    ihdr["raw_len"] = len(raw)
    ihdr["file_size"] = len(data)
    return ihdr


def convert_png_rgba_to_rgb(data: bytes) -> tuple[bytes, bool]:
    """Validate a PNG thumbnail. If it is 8-bit non-interlaced RGBA (color_type=6,
    as written by macOS SnapshotImage::EncodePng), convert to 8-bit RGB
    (color_type=2, exact Windows Artemis format). Otherwise return untouched.
    """
    info = inspect_png(data)
    if not (info["bit_depth"] == 8 and info["color_type"] == 6 and info["interlace"] == 0):
        return data, False

    w, h = info["width"], info["height"]
    pos = 8
    idat = bytearray()
    while pos + 12 <= len(data):
        ln = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4:pos + 8]
        if ctype == b"IDAT":
            idat.extend(data[pos + 8:pos + 8 + ln])
        elif ctype == b"IEND":
            break
        pos += 12 + ln
    raw = zlib.decompress(bytes(idat))
    bpp = 4
    in_stride = w * bpp
    if len(raw) != h * (1 + in_stride):
        raise SaveFormatError("unexpected PNG RGBA decoded scanline size")

    # Reconstruct unfiltered RGBA scanlines
    prev = bytearray(in_stride)
    out_raw = bytearray()
    src_off = 0
    for _ in range(h):
        ftype = raw[src_off]
        src_off += 1
        row = bytearray(raw[src_off:src_off + in_stride])
        src_off += in_stride
        if ftype == 1:  # Sub
            for i in range(bpp, in_stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:  # Up
            for i in range(in_stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:  # Average
            for i in range(in_stride):
                a = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:  # Paeth
            for i in range(in_stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth(a, b, c)) & 0xFF
        elif ftype != 0:
            raise SaveFormatError(f"unknown PNG filter type {ftype}")
        prev = row

        # Emit RGB scanline (filter=0, alpha composited onto black)
        out_raw.append(0)
        for x in range(0, in_stride, 4):
            a = row[x + 3]
            if a == 255:
                out_raw.extend(row[x:x + 3])
            elif a == 0:
                out_raw.extend(b"\x00\x00\x00")
            else:
                out_raw.append((row[x] * a + 127) // 255)
                out_raw.append((row[x + 1] * a + 127) // 255)
                out_raw.append((row[x + 2] * a + 127) // 255)

    def make_chunk(ctype: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", crc)

    ihdr_payload = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    comp = zlib.compress(bytes(out_raw), 6)
    out_png = PNG_SIG + make_chunk(b"IHDR", ihdr_payload) + make_chunk(b"IDAT", comp) + make_chunk(b"IEND", b"")
    return out_png, True


# =============================================================================
# Slot Save Conversion (All Formats -> Windows BOWS / macOS BOWS)
# =============================================================================

def _extract_audio_from_cmds(audio_cmds: list[SavedCommand]) -> tuple[SavedCommand | None, dict[str, SavedCommand]]:
    bgm: SavedCommand | None = None
    bgm_pan: str | None = None
    se: dict[str, SavedCommand] = {}
    se_pans: dict[str, str] = {}
    for cmd in audio_cmds:
        if cmd.name == "splay":
            attrs = dict(cmd.attrs)
            attrs.setdefault("gain", "1000")
            attrs.setdefault("loop", "1")
            attrs.setdefault("pan", "0")
            attrs.setdefault("time", "0")
            bgm = SavedCommand("splay", attrs, 0xFFFFFFFF)
        elif cmd.name == "span" and "pan" in cmd.attrs:
            bgm_pan = cmd.attrs["pan"]
        elif cmd.name == "seplay":
            cid = cmd.attrs.get("id", "0")
            attrs = dict(cmd.attrs)
            attrs.setdefault("time", "0")
            se[cid] = SavedCommand("seplay", attrs, 0xFFFFFFFF)
        elif cmd.name == "sepan" and "pan" in cmd.attrs:
            se_pans[cmd.attrs.get("id", "0")] = cmd.attrs["pan"]
    if bgm is not None and bgm_pan is not None:
        bgm.attrs["pan"] = bgm_pan
    for cid, pan in se_pans.items():
        if cid in se:
            se[cid].attrs["pan"] = pan
    return bgm, se


def _filter_slot_variables(vars_map: dict[str, bytes]) -> tuple[dict[str, bytes], list[str]]:
    """Keep only per-slot variables (no g.*/s.*/t.* leakage), normalize Pluto to 64-bit,
    and ensure baseline Artemis slot keys (bselstack, varistack) exist.
    """
    out: dict[str, bytes] = {}
    notes: list[str] = []
    for k, v in vars_map.items():
        if k.startswith(("g.", "s.", "t.")):
            continue
        nv, tag = maybe_normalize_var_value(k, v, target_word=8)
        if "->" in tag:
            notes.append(f"{k}:{tag}")
        out[k] = nv
    out.setdefault("bselstack", b"0")
    out.setdefault("varistack", b"0")
    return out, notes


def convert_slot_to_win(blob: bytes) -> tuple[bytes, dict[str, Any]]:
    """Convert any slot format (Win BOWS, Mac BOWS+ARCV2, ARCV v2, ARCV v1) to a
    Windows Artemis-valid BOWS v1003 archive (zero field 200, valid FIFO directory).
    """
    magic = blob[:4]

    # Case 1: Native BOWS / BOWX container
    if magic in (b"BOWS", b"BOWX"):
        arc = parse_bows(blob, ("BOWS", "BOWX"))
        has_sidecar = arc.has_root_field(NATIVE_SIDECAR_FIELD)

        # Decode variable bank (field 30 -> sub-field 2)
        b30_start, b30_end = arc.field_span(0, 30)
        f2_raw = arc.field_bytes(b30_start, 2, b30_end)
        r2 = BinReader(f2_raw)
        native_vars = dict(r2.string_map())
        r2.check_end()

        # Fast-path: already a pure Windows-native BOWS save!
        # Check: no sidecar, valid FIFO directory, no g./s./t. leaked into field 30,
        # and all Pluto blobs already valid 64-bit binary.
        if not has_sidecar and arc.magic == "BOWS":
            fifo_ok, _ = verify_bows_win_fifo(arc)
            leaked = any(k.startswith(("g.", "s.", "t.")) for k in native_vars)
            if fifo_ok and not leaked:
                needs_upgrade = False
                for k, v in native_vars.items():
                    nv, _ = maybe_normalize_var_value(k, v, target_word=8)
                    if nv != v:
                        needs_upgrade = True
                        break
                if not needs_upgrade:
                    return blob, {
                        "action": "passthrough_win_bows",
                        "objects": len(arc.objects),
                        "root_fields": len(arc.objects[0]),
                        "vars": sorted(native_vars.keys()),
                    }

        # Rebuild cleanly into Windows Artemis-conformant BOWS!
        cp: CheckpointV2 | None = None
        if has_sidecar:
            cp = decode_checkpoint_v2(arc.field_bytes(0, NATIVE_SIDECAR_FIELD))

        raw_vars = cp.variables if (cp is not None and cp.variables) else native_vars
        clean_vars, pluto_notes = _filter_slot_variables(raw_vars)

        text_sets = _decode_command_sets(arc.field_bytes(0, 24))
        layer_sets = _decode_command_sets(arc.field_bytes(0, 26))
        # Filter out non-Windows 'video' layer commands if any came from ARCV scene
        filtered_layers: dict[str, list[SavedCommand]] = {}
        for lid, cmds in layer_sets.items():
            kept = [c for c in cmds if c.name in ("lyc", "lyprop", "lyevent", "lytween", "anime")]
            if kept:
                filtered_layers[lid] = kept

        bgm: SavedCommand | None = None
        se: dict[str, SavedCommand] = {}
        if cp is not None and cp.audio:
            bgm, se = _extract_audio_from_cmds(cp.audio)
        else:
            if arc.has_root_field(28) and arc.field_bytes(0, 28) == b"\x01" and arc.has_root_field(29):
                r29 = BinReader(arc.field_bytes(0, 29))
                bgm = _decode_command(r29)
                r29.check_end()
            if arc.has_root_field(53):
                se = _decode_command_map(arc.field_bytes(0, 53))

        cur_caret: NativeCaret | None = None
        caret_stack: list[NativeCaret] = []
        macros = ["macro.iet"]
        rclick_script = "rclick.iet"
        automode = 0
        skip = 0
        rclick_allow = 0
        autosave_mode = 1
        layer_set_name = "1.80.mw.adv_adv"
        layer_set_stack = ["", "1.80.mw.adv_adv", "1.80.mw.adv_adv"]

        if arc.has_root_field(3):
            r3 = BinReader(arc.field_bytes(0, 3))
            cur_caret = _decode_caret(r3)
            r3.check_end()
        if arc.has_root_field(4):
            r4 = BinReader(arc.field_bytes(0, 4))
            scnt = r4.u32()
            caret_stack = [_decode_caret(r4) for _ in range(scnt)]
            r4.check_end()
        if arc.has_root_field(36):
            r36 = BinReader(arc.field_bytes(0, 36))
            macros = [r36.utf8_str() for _ in range(r36.u32())]
            r36.check_end()
        if arc.has_root_field(51):
            r51 = BinReader(arc.field_bytes(0, 51))
            rclick_script = r51.utf8_str()
            r51.check_end()
        if arc.has_root_field(1):
            automode = arc.field_bytes(0, 1)[0]
        if arc.has_root_field(2):
            skip = arc.field_bytes(0, 2)[0]
        if arc.has_root_field(6):
            rclick_allow = arc.field_bytes(0, 6)[0]
        if arc.has_root_field(5):
            autosave_mode = struct.unpack("<I", arc.field_bytes(0, 5))[0]
        if arc.has_root_field(11):
            r11 = BinReader(arc.field_bytes(0, 11))
            layer_set_name = r11.utf8_str()
            r11.check_end()
        if arc.has_root_field(12):
            r12 = BinReader(arc.field_bytes(0, 12))
            layer_set_stack = [r12.utf8_str() for _ in range(r12.u32())]
            r12.check_end()

        model = WinBowsSlotModel(
            variables=clean_vars,
            text=text_sets,
            layer_sets=filtered_layers,
            bgm=bgm,
            se=se,
            current_caret=cur_caret,
            caret_stack=caret_stack,
            macros=macros,
            rclick_script=rclick_script,
            layer_set_name=layer_set_name,
            layer_set_stack=layer_set_stack,
            automode=automode,
            skip=skip,
            rclick_allow=rclick_allow,
            autosave_mode=autosave_mode,
        )
        out_blob = encode_win_bows_slot(model)
        return out_blob, {
            "action": "rebuilt_from_mac_bows" + ("_with_sidecar" if has_sidecar else ""),
            "stripped_sidecar_200": has_sidecar,
            "pluto_upgrades": pluto_notes,
            "vars": sorted(clean_vars.keys()),
            "has_bgm": bgm is not None,
            "se_channels": len(se),
        }

    # Case 2: Standalone ARCV v1 or ARCV v2 checkpoint
    if magic == b"ARCV" and len(blob) >= 8:
        ver = struct.unpack_from("<I", blob, 4)[0]
        if ver == 2:
            cp = decode_checkpoint_v2(blob)
            clean_vars, pluto_notes = _filter_slot_variables(cp.variables)
            text_sets: dict[str, list[SavedCommand]] = {}
            layer_sets: dict[str, list[SavedCommand]] = {}
            for cmd in cp.scene:
                lid = cmd.attrs.get("id", "")
                if not lid:
                    continue
                if cmd.name in ("font", "print"):
                    text_sets.setdefault(lid, []).append(cmd)
                elif cmd.name in ("lyc", "lyprop", "lyevent", "lytween", "anime"):
                    layer_sets.setdefault(lid, []).append(cmd)
            bgm, se = _extract_audio_from_cmds(cp.audio)
            model = WinBowsSlotModel(
                variables=clean_vars,
                text=text_sets,
                layer_sets=layer_sets,
                bgm=bgm,
                se=se,
            )
            out_blob = encode_win_bows_slot(model)
            return out_blob, {
                "action": "converted_from_arcv_v2",
                "pluto_upgrades": pluto_notes,
                "vars": sorted(clean_vars.keys()),
                "has_bgm": bgm is not None,
                "se_channels": len(se),
            }
        if ver == 1:
            raw_vars = decode_variable_bank(blob, checkpoint=True)
            clean_vars, pluto_notes = _filter_slot_variables(raw_vars)
            model = WinBowsSlotModel(variables=clean_vars, text={}, layer_sets={})
            out_blob = encode_win_bows_slot(model)
            return out_blob, {
                "action": "converted_from_arcv_v1",
                "pluto_upgrades": pluto_notes,
                "vars": sorted(clean_vars.keys()),
            }
        raise SaveFormatError(f"unsupported ARCV version {ver}")

    raise SaveFormatError(f"unrecognized slot file magic {magic!r}")


def convert_slot_to_mac(blob: bytes) -> tuple[bytes, dict[str, Any]]:
    """Validate and prepare a Windows BOWS slot for macOS artemis-mac.
    Preserves all native BOWS fields losslessly (so future mac2win stays bit-identical!),
    upgrading any 32-bit Pluto payloads to 64-bit if encountered.
    """
    arc = parse_bows(blob, ("BOWS", "BOWX"))
    b30_start, b30_end = arc.field_span(0, 30)
    f2_raw = arc.field_bytes(b30_start, 2, b30_end)
    r2 = BinReader(f2_raw)
    slot_vars = dict(r2.string_map())
    r2.check_end()

    # Validate text (f24) & layers (f26)
    _decode_command_sets(arc.field_bytes(0, 24))
    _decode_command_sets(arc.field_bytes(0, 26))

    # Validate all Pluto blobs inside slot variables
    pluto_info: dict[str, str] = {}
    needs_rewrite = False
    upgraded_vars: dict[str, bytes] = {}
    for k, v in slot_vars.items():
        nv, tag = maybe_normalize_var_value(k, v, target_word=8)
        pluto_info[k] = tag
        upgraded_vars[k] = nv
        if nv != v:
            needs_rewrite = True

    if not needs_rewrite:
        return blob, {
            "action": "validated_passthrough",
            "objects": len(arc.objects),
            "root_fields": len(arc.objects[0]),
            "vars": pluto_info,
        }

    # Rare case: 32-bit Pluto inside a Windows slot -> rebuild cleanly as 64-bit BOWS
    out_blob, info = convert_slot_to_win(blob)
    info["action"] = "upgraded_pluto32_to_64"
    return out_blob, info


# =============================================================================
# System / Global Bank Conversion (system.dat + saveg.dat)
# =============================================================================

def _read_any_system_dat(path: Path) -> tuple[str, dict[str, bytes]]:
    blob = path.read_bytes()
    if blob[:4] in (b"BOWX", b"BOWS"):
        return blob[:4].decode("ascii"), decode_bowx_system(blob)
    return "VariableBank", decode_variable_bank(blob, checkpoint=False)


def _repair_empty_slot_dates(g_system_bytes: bytes, slot_dir: Path) -> tuple[bytes, int]:
    """If any entry in g.system.saveslot has a missing/empty date, recover it from
    the slot file's mtime (matching RepairCompatibilitySaveDates).
    """
    _, ast = decode_pluto(g_system_bytes)
    if not isinstance(ast, PlutoTable):
        return g_system_bytes, 0
    saveslot = ast.get_str("saveslot")
    if not isinstance(saveslot, PlutoTable):
        return g_system_bytes, 0
    repaired = 0
    for _, slot_val in saveslot.entries:
        if not isinstance(slot_val, PlutoTable):
            continue
        date_val = slot_val.get_str("date")
        empty_date = (
            date_val is None
            or isinstance(date_val, PlutoNil)
            or (isinstance(date_val, PlutoTable) and len(date_val.entries) == 0)
        )
        if not empty_date:
            continue
        file_val = slot_val.get_str("file")
        if not isinstance(file_val, PlutoString):
            continue
        slot_path = slot_dir / (file_val.text + ".dat")
        if not slot_path.is_file():
            continue
        mtime = slot_path.stat().st_mtime
        dt = datetime.datetime.fromtimestamp(mtime)
        dt_tbl = PlutoTable(entries=[
            (PlutoNumber.from_float(1.0), PlutoNumber.from_float(float(dt.year))),
            (PlutoNumber.from_float(2.0), PlutoNumber.from_float(float(dt.month))),
            (PlutoNumber.from_float(3.0), PlutoNumber.from_float(float(dt.day))),
            (PlutoNumber.from_float(4.0), PlutoNumber.from_float(float(dt.hour))),
            (PlutoNumber.from_float(5.0), PlutoNumber.from_float(float(dt.minute))),
            (PlutoNumber.from_float(6.0), PlutoNumber.from_float(float(dt.second))),
        ])
        slot_val.set_str("date", dt_tbl)
        repaired += 1
    if repaired == 0:
        return g_system_bytes, 0
    return encode_pluto_binary(ast, word=8), repaired


def _extract_saveslot_files(g_system_bytes: bytes) -> list[dict[str, Any]]:
    _, ast = decode_pluto(g_system_bytes)
    if not isinstance(ast, PlutoTable):
        return []
    saveslot = ast.get_str("saveslot")
    if not isinstance(saveslot, PlutoTable):
        return []
    slots: list[dict[str, Any]] = []
    for k, v in saveslot.entries:
        if isinstance(k, PlutoNumber) and isinstance(v, PlutoTable):
            fval = v.get_str("file")
            dval = v.get_str("date")
            tval = v.get_str("title")
            slots.append({
                "slot": int(k.float_value),
                "file": fval.text if isinstance(fval, PlutoString) else None,
                "date": pluto_to_py(dval) if dval is not None else None,
                "title": pluto_to_py(tval) if tval is not None else None,
            })
    slots.sort(key=lambda x: x["slot"])
    return slots


def _prepare_dst(src_dir: Path, dst_dir: Path, force: bool) -> None:
    if not src_dir.is_dir():
        raise SaveFormatError(f"source directory does not exist: {src_dir}")
    if src_dir.resolve() == dst_dir.resolve() and not force:
        raise SaveFormatError("refusing in-place conversion without --force")
    if dst_dir.exists() and any(dst_dir.iterdir()) and not force:
        raise SaveFormatError(f"destination directory is non-empty (use --force to overwrite): {dst_dir}")
    dst_dir.mkdir(parents=True, exist_ok=True)


def _atomic_write(path: Path, data: bytes) -> None:
    tmp = path.with_name(path.name + f".tmp.{os.getpid()}")
    with open(tmp, "wb") as fh:
        fh.write(data)
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(tmp, path)


def _validate_filename(name: str, label: str) -> str:
    if not name or "/" in name or "\\" in name or name in (".", ".."):
        raise SaveFormatError(f"invalid {label} filename: {name!r}")
    return name


def _is_slot_filename(name: str, system_file: str, global_file: str, slot_pattern: str) -> bool:
    nl = name.lower()
    if nl == system_file.lower() or nl == global_file.lower():
        return False
    return fnmatch.fnmatchcase(nl, slot_pattern.lower())


def convert_win_to_mac(src_dir: Path, dst_dir: Path, *, force: bool = False,
                       mac_system_format: str = "compat",
                       system_file: str = DEFAULT_SYSTEM_FILE,
                       global_file: str = DEFAULT_GLOBAL_FILE,
                       slot_pattern: str = DEFAULT_SLOT_PATTERN) -> dict[str, Any]:
    _validate_filename(system_file, "system-file")
    _validate_filename(global_file, "global-file")
    _prepare_dst(src_dir, dst_dir, force)
    report: dict[str, Any] = {
        "direction": "win2mac",
        "source": str(src_dir),
        "destination": str(dst_dir),
        "mac_system_format": mac_system_format,
        "files_config": {
            "system_file": system_file,
            "global_file": global_file,
            "slot_pattern": slot_pattern,
        },
        "system": {},
        "globals": {},
        "slots": {},
        "thumbnails": {},
        "warnings": [],
    }

    # 1. Read system file (BOWX/BOWS) and global file (BOWG)
    sys_vars: dict[str, bytes] = {}
    src_sys_path = src_dir / system_file
    if src_sys_path.is_file():
        fmt, raw_sys = _read_any_system_dat(src_sys_path)
        stripped = []
        for k, v in raw_sys.items():
            if k in WIN_IDENTITY_KEYS:
                stripped.append(k)
            elif k.startswith("s."):
                sys_vars[k] = v
        report["system"] = {
            "file": system_file,
            "source_format": fmt,
            "kept_s_keys": len(sys_vars),
            "stripped_win_identity_keys": sorted(stripped),
        }

    read_lines: dict[str, list[int]] = dict(DEFAULT_READ_LINES)
    g_vars: dict[str, bytes] = {}
    src_glob_path = src_dir / global_file
    if src_glob_path.is_file():
        read_lines, raw_g = decode_bowg_globals(src_glob_path.read_bytes())
        g_upgrades: list[str] = []
        for k, v in raw_g.items():
            nv, tag = maybe_normalize_var_value(k, v, target_word=8)
            if "->" in tag:
                g_upgrades.append(f"{k}:{tag}")
            g_vars[k] = nv
        report["globals"] = {
            "file": global_file,
            "source_format": "BOWG",
            "read_line_scripts": len(read_lines),
            "g_keys": sorted(g_vars.keys()),
            "pluto_upgrades": g_upgrades,
        }

    # 2. Emit macOS system file & preserved global file
    if mac_system_format == "compat":
        merged_bank: dict[str, bytes] = {}
        merged_bank.update(sys_vars)
        merged_bank.update(g_vars)
        if merged_bank:
            _atomic_write(dst_dir / system_file, encode_variable_bank(merged_bank, checkpoint=False))
        # Preserve BOWG global file alongside so engine read_lines survive mac2win round-trip
        if g_vars or src_glob_path.is_file():
            _atomic_write(dst_dir / global_file, encode_bowg_globals(read_lines, g_vars))
    elif mac_system_format == "native":
        if sys_vars:
            _atomic_write(dst_dir / system_file, encode_bowx_system(sys_vars, bowx=True))
        if g_vars or src_glob_path.is_file():
            _atomic_write(dst_dir / global_file, encode_bowg_globals(read_lines, g_vars))
    else:
        raise SaveFormatError(f"unknown mac_system_format {mac_system_format!r}")

    # 3. Convert & validate every matching slot file and thumbnail .png
    for entry in sorted(src_dir.iterdir()):
        if not entry.is_file():
            continue
        name = entry.name
        if _is_slot_filename(name, system_file, global_file, slot_pattern):
            out_blob, info = convert_slot_to_mac(entry.read_bytes())
            _atomic_write(dst_dir / name, out_blob)
            report["slots"][name] = info
        elif name.lower().endswith(".png"):
            raw_png = entry.read_bytes()
            pinfo = inspect_png(raw_png)
            _atomic_write(dst_dir / name, raw_png)
            report["thumbnails"][name] = {
                "action": "validated_passthrough",
                "width": pinfo["width"],
                "height": pinfo["height"],
                "color_type": pinfo["color_type"],
            }

    # 4. Cross-check saveslot index against converted files
    if "g.system" in g_vars:
        for slot in _extract_saveslot_files(g_vars["g.system"]):
            fname = slot["file"]
            if fname and not (dst_dir / f"{fname}.dat").is_file():
                report["warnings"].append(f"slot {slot['slot']} references missing {fname}.dat")

    return report


def convert_mac_to_win(src_dir: Path, dst_dir: Path, *, force: bool = False,
                       win_template_system: Path | None = None,
                       system_file: str = DEFAULT_SYSTEM_FILE,
                       global_file: str = DEFAULT_GLOBAL_FILE,
                       slot_pattern: str = DEFAULT_SLOT_PATTERN) -> dict[str, Any]:
    _validate_filename(system_file, "system-file")
    _validate_filename(global_file, "global-file")
    _prepare_dst(src_dir, dst_dir, force)
    report: dict[str, Any] = {
        "direction": "mac2win",
        "source": str(src_dir),
        "destination": str(dst_dir),
        "files_config": {
            "system_file": system_file,
            "global_file": global_file,
            "slot_pattern": slot_pattern,
        },
        "system": {},
        "globals": {},
        "slots": {},
        "thumbnails": {},
        "warnings": [],
    }

    # 1. Read macOS system file (raw VariableBank, BOWX, or BOWS) AND optional global file (BOWG)
    read_lines: dict[str, list[int]] = dict(DEFAULT_READ_LINES)
    g_vars: dict[str, bytes] = {}
    s_vars: dict[str, bytes] = {}
    dropped_leaked: list[str] = []

    src_glob_path = src_dir / global_file
    if src_glob_path.is_file():
        read_lines, bowg_g = decode_bowg_globals(src_glob_path.read_bytes())
        g_vars.update(bowg_g)

    sys_src_fmt = "none"
    src_sys_path = src_dir / system_file
    if src_sys_path.is_file():
        sys_src_fmt, raw_sys = _read_any_system_dat(src_sys_path)
        for k, v in raw_sys.items():
            if k.startswith("g."):
                # macOS SaveSystemData updates g.* inside system file (more recent than stale global file!)
                g_vars[k] = v
            elif k.startswith("s."):
                if k in ("s.savepath", "s.datapath"):
                    continue  # Never leak macOS filesystem paths into Windows system bank
                s_vars[k] = v
            else:
                dropped_leaked.append(k)

    # Optional Windows template system.dat (supplies Windows identity keys without overriding user settings)
    template_added: list[str] = []
    if win_template_system is not None:
        _, tmpl_vars = _read_any_system_dat(win_template_system)
        for k, v in tmpl_vars.items():
            if k.startswith("s.") and k not in s_vars:
                s_vars[k] = v
                template_added.append(k)

    s_vars.setdefault("s.savedataversion", b"1003")

    # Normalize all g.* Pluto blobs to 64-bit binary (converting any legacy pluto.lua text!)
    g_upgrades: list[str] = []
    for k in list(g_vars.keys()):
        nv, tag = maybe_normalize_var_value(k, g_vars[k], target_word=8)
        if "->" in tag:
            g_upgrades.append(f"{k}:{tag}")
        g_vars[k] = nv

    # Repair any empty slot dates left by early macOS compatibility saves
    repaired_dates = 0
    if "g.system" in g_vars:
        g_vars["g.system"], repaired_dates = _repair_empty_slot_dates(g_vars["g.system"], src_dir)

    # 2. Emit Windows BOWX system file and BOWG global file
    _atomic_write(dst_dir / system_file, encode_bowx_system(s_vars, bowx=True))
    report["system"] = {
        "file": system_file,
        "source_format": sys_src_fmt,
        "output_format": "BOWX",
        "s_keys": len(s_vars),
        "dropped_leaked_slot_keys": sorted(dropped_leaked),
        "template_keys_added": sorted(template_added),
    }

    if g_vars or src_glob_path.is_file():
        _atomic_write(dst_dir / global_file, encode_bowg_globals(read_lines, g_vars))
        report["globals"] = {
            "file": global_file,
            "output_format": "BOWG",
            "read_line_scripts": len(read_lines),
            "g_keys": sorted(g_vars.keys()),
            "pluto_upgrades": g_upgrades,
            "repaired_empty_dates": repaired_dates,
        }

    # 3. Convert every matching slot file (stripping field 200 & ensuring Windows FIFO validity)
    #    and normalize RGBA PNG thumbnails -> Windows RGB PNG.
    for entry in sorted(src_dir.iterdir()):
        if not entry.is_file():
            continue
        name = entry.name
        if _is_slot_filename(name, system_file, global_file, slot_pattern):
            out_blob, info = convert_slot_to_win(entry.read_bytes())
            _atomic_write(dst_dir / name, out_blob)
            report["slots"][name] = info
        elif name.lower().endswith(".png"):
            out_png, converted = convert_png_rgba_to_rgb(entry.read_bytes())
            pinfo = inspect_png(out_png)
            _atomic_write(dst_dir / name, out_png)
            report["thumbnails"][name] = {
                "action": "rgba_to_rgb_png" if converted else "validated_passthrough",
                "width": pinfo["width"],
                "height": pinfo["height"],
                "color_type": pinfo["color_type"],
            }

    # 4. Cross-check saveslot index against converted files
    if "g.system" in g_vars:
        for slot in _extract_saveslot_files(g_vars["g.system"]):
            fname = slot["file"]
            if fname and not (dst_dir / f"{fname}.dat").is_file():
                report["warnings"].append(f"slot {slot['slot']} references missing {fname}.dat")
            if fname and not (dst_dir / f"{fname}.png").is_file():
                report["warnings"].append(f"slot {slot['slot']} has no thumbnail {fname}.png")

    return report


# =============================================================================
# Inspect & Verify Commands
# =============================================================================

def inspect_single_file(path: Path) -> dict[str, Any]:
    blob = path.read_bytes()
    sha = hashlib.sha256(blob).hexdigest()[:16]
    info: dict[str, Any] = {"file": path.name, "size": len(blob), "sha256": sha}
    if blob[:8] == PNG_SIG:
        info["format"] = "PNG"
        info.update(inspect_png(blob))
        return info
    if blob[:4] == b"BOWX":
        vars_map = decode_bowx_system(blob)
        info["format"] = "BOWX"
        info["keys"] = len(vars_map)
        info["has_win_identity"] = any(k in WIN_IDENTITY_KEYS for k in vars_map)
        return info
    if blob[:4] == b"BOWG":
        rl, gv = decode_bowg_globals(blob)
        info["format"] = "BOWG"
        info["read_line_scripts"] = {k: len(v) for k, v in rl.items()}
        g_summary: dict[str, Any] = {}
        for k, v in gv.items():
            kind, ast = decode_pluto(v)
            entry_info: dict[str, Any] = {"bytes": len(v), "pluto": kind}
            if k == "g.system":
                entry_info["slots"] = len(_extract_saveslot_files(v))
            elif k == "g.script" and isinstance(ast, PlutoTable):
                aread = ast.get_str("aread")
                if isinstance(aread, PlutoTable):
                    entry_info["aread_scenarios"] = len(aread.entries)
                ev = ast.get_str("ev")
                if isinstance(ev, PlutoTable):
                    entry_info["ev_flags"] = len(ev.entries)
            g_summary[k] = entry_info
        info["globals"] = g_summary
        return info
    if blob[:4] == b"BOWS":
        arc = parse_bows(blob, ("BOWS",))
        fifo_ok, fifo_msg = verify_bows_win_fifo(arc)
        b30_s, b30_e = arc.field_span(0, 30)
        r2 = BinReader(arc.field_bytes(b30_s, 2, b30_e))
        svars = dict(r2.string_map())
        r2.check_end()
        info["format"] = "BOWS"
        info["expanded"] = len(arc.raw)
        info["objects"] = len(arc.objects)
        info["root_fields"] = len(arc.objects[0])
        info["has_sidecar_200"] = arc.has_root_field(NATIVE_SIDECAR_FIELD)
        info["win_fifo_valid"] = fifo_ok
        if not fifo_ok:
            info["win_fifo_note"] = fifo_msg
        info["vars"] = {k: len(v) for k, v in svars.items()}
        if arc.has_root_field(3):
            r3 = BinReader(arc.field_bytes(0, 3))
            c3 = _decode_caret(r3)
            info["current_caret"] = f"{c3.file}:{c3.line}"
        if arc.has_root_field(4):
            r4 = BinReader(arc.field_bytes(0, 4))
            cnt = r4.u32()
            frames = [_decode_caret(r4) for _ in range(cnt)]
            info["caret_stack"] = [f"{fr.file}:{fr.line}({fr.command.name})" for fr in frames]
        return info
    if blob[:4] == b"ARCV" and len(blob) >= 8:
        ver = struct.unpack_from("<I", blob, 4)[0]
        if ver == 2:
            cp = decode_checkpoint_v2(blob)
            info["format"] = "ARCV_v2"
            info["vars"] = sorted(cp.variables.keys())
            info["scene_cmds"] = len(cp.scene)
            info["audio_cmds"] = len(cp.audio)
            return info
        if ver == 1:
            vb = decode_variable_bank(blob, checkpoint=True)
            info["format"] = "ARCV_v1"
            info["vars"] = sorted(vb.keys())
            return info
    # Try raw VariableBank (macOS system.dat)
    vb = decode_variable_bank(blob, checkpoint=False)
    info["format"] = "VariableBank"
    info["keys"] = len(vb)
    info["g_keys"] = sorted(k for k in vb if k.startswith("g."))
    info["s_keys_count"] = sum(1 for k in vb if k.startswith("s."))
    info["other_keys"] = sorted(k for k in vb if not k.startswith(("g.", "s.")))
    return info


def inspect_target(path: Path, *,
                   system_file: str = DEFAULT_SYSTEM_FILE,
                   global_file: str = DEFAULT_GLOBAL_FILE,
                   slot_pattern: str = DEFAULT_SLOT_PATTERN) -> dict[str, Any]:
    if path.is_file():
        return inspect_single_file(path)
    if not path.is_dir():
        raise SaveFormatError(f"path not found: {path}")
    _validate_filename(system_file, "system-file")
    _validate_filename(global_file, "global-file")
    files: list[dict[str, Any]] = []
    errors: list[dict[str, str]] = []
    sys_l = system_file.lower()
    glob_l = global_file.lower()
    for entry in sorted(path.iterdir()):
        if not entry.is_file():
            continue
        nl = entry.name.lower()
        is_target = (
            nl == sys_l
            or nl == glob_l
            or fnmatch.fnmatchcase(nl, slot_pattern.lower())
            or nl.endswith(".png")
        )
        if not is_target:
            continue
        try:
            files.append(inspect_single_file(entry))
        except Exception as exc:
            errors.append({"file": entry.name, "error": str(exc)})
    return {"directory": str(path), "files": files, "errors": errors}


# =============================================================================
# CLI Entrypoint
# =============================================================================

def _add_filename_flags(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--system-file",
        default=DEFAULT_SYSTEM_FILE,
        help=f"System bank filename (default: {DEFAULT_SYSTEM_FILE})",
    )
    parser.add_argument(
        "--global-file",
        default=DEFAULT_GLOBAL_FILE,
        help=f"Global/read-line bank filename (default: {DEFAULT_GLOBAL_FILE})",
    )
    parser.add_argument(
        "--slot-pattern",
        default=DEFAULT_SLOT_PATTERN,
        help=f"Glob pattern for slot save files (default: {DEFAULT_SLOT_PATTERN})",
    )


def main(argv: list[str] | None = None, *, prog: str = "artemis_save_converter.py") -> int:
    ap = argparse.ArgumentParser(
        prog=prog,
        description="Lossless bidirectional Windows <-> macOS save converter for Artemis Engine.",
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_w2m = sub.add_parser("win2mac", help="Convert Windows savedata/ -> macOS savedata/")
    p_w2m.add_argument("src", type=Path, help="Source Windows savedata directory (read-only)")
    p_w2m.add_argument("dst", type=Path, help="Destination macOS savedata directory")
    p_w2m.add_argument("--force", action="store_true", help="Allow writing into non-empty destination")
    p_w2m.add_argument("--mac-system-format", choices=("compat", "native"), default="compat",
                       help="macOS system bank encoding (default: compat VariableBank + BOWG globals)")
    _add_filename_flags(p_w2m)
    p_w2m.add_argument("--json", action="store_true", help="Output JSON report")

    p_m2w = sub.add_parser("mac2win", help="Convert macOS savedata/ -> Windows savedata/")
    p_m2w.add_argument("src", type=Path, help="Source macOS savedata directory (read-only)")
    p_m2w.add_argument("dst", type=Path, help="Destination Windows savedata directory")
    p_m2w.add_argument("--force", action="store_true", help="Allow writing into non-empty destination")
    p_m2w.add_argument("--win-template-system", type=Path, default=None,
                       help="Optional Windows system bank (BOWX) for default Windows identity keys")
    _add_filename_flags(p_m2w)
    p_m2w.add_argument("--json", action="store_true", help="Output JSON report")

    p_ins = sub.add_parser("inspect", help="Inspect a save directory or single save file")
    p_ins.add_argument("target", type=Path)
    _add_filename_flags(p_ins)
    p_ins.add_argument("--json", action="store_true")

    p_ver = sub.add_parser("verify", help="Verify save integrity (and Windows FIFO compliance if --win)")
    p_ver.add_argument("target", type=Path)
    p_ver.add_argument("--win", action="store_true", help="Require strict Windows Artemis Engine FIFO compliance")
    _add_filename_flags(p_ver)
    p_ver.add_argument("--json", action="store_true")

    args = ap.parse_args(argv)
    try:
        if args.cmd == "win2mac":
            res = convert_win_to_mac(
                args.src,
                args.dst,
                force=args.force,
                mac_system_format=args.mac_system_format,
                system_file=args.system_file,
                global_file=args.global_file,
                slot_pattern=args.slot_pattern,
            )
        elif args.cmd == "mac2win":
            res = convert_mac_to_win(
                args.src,
                args.dst,
                force=args.force,
                win_template_system=args.win_template_system,
                system_file=args.system_file,
                global_file=args.global_file,
                slot_pattern=args.slot_pattern,
            )
        elif args.cmd == "inspect":
            res = inspect_target(
                args.target,
                system_file=args.system_file,
                global_file=args.global_file,
                slot_pattern=args.slot_pattern,
            )
        elif args.cmd == "verify":
            res = inspect_target(
                args.target,
                system_file=args.system_file,
                global_file=args.global_file,
                slot_pattern=args.slot_pattern,
            )
            failed = list(res.get("errors", []))
            entries = res["files"] if "files" in res else [res]
            if args.win:
                for item in entries:
                    if item.get("format") == "BOWS" and not item.get("win_fifo_valid", False):
                        failed.append({"file": item["file"], "error": item.get("win_fifo_note", "FIFO invalid")})
                    if item.get("format") == "VariableBank":
                        failed.append({"file": item["file"], "error": "macOS VariableBank not readable by Windows Artemis Engine"})
                    if item.get("format") in ("ARCV_v1", "ARCV_v2"):
                        failed.append({"file": item["file"], "error": "ARCV checkpoint not readable by Windows Artemis Engine"})
                    if item.get("format") == "PNG" and item.get("color_type") == 6:
                        failed.append({"file": item["file"], "error": "RGBA PNG (color_type=6) not normalized to RGB"})
            res["verified"] = len(failed) == 0
            res["failures"] = failed
            if args.json:
                print(json.dumps(res, ensure_ascii=False, indent=2))
            else:
                print(f"Verified {len(entries)} file(s): {'PASS' if res['verified'] else 'FAIL'}")
                for f in failed:
                    print(f"  FAIL {f['file']}: {f['error']}")
            return 0 if res["verified"] else 1
        else:
            ap.error("unknown command")
    except (SaveFormatError, OSError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    if getattr(args, "json", False):
        print(json.dumps(res, ensure_ascii=False, indent=2))
    else:
        if args.cmd in ("win2mac", "mac2win"):
            print(f"[{res['direction']}] {res['source']} -> {res['destination']}")
            print(f"  system : {res['system']}")
            print(f"  globals: {res['globals']}")
            print(f"  slots  : {len(res['slots'])} converted")
            print(f"  thumbs : {len(res['thumbnails'])} processed")
            for w in res.get("warnings", []):
                print(f"  WARN   : {w}")
        else:
            print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
