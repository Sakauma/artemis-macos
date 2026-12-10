#!/usr/bin/env python3
"""Pure-Python Windows PE (.exe/.dll) & .ico icon extractor to RGBA PNG / macOS .icns.

Zero external Python dependencies (stdlib only). Supports:
  - PE32 (0x10B) and PE32+ (0x20B) executables/DLLs (.rsrc tree traversal)
  - RT_GROUP_ICON (type 14) + RT_ICON (type 3) resolution
  - Standalone .ico files (ICONDIR / ICONDIRENTRY)
  - Vista+ PNG-compressed icon entries
  - Classic BMP/DIB icon entries:
      * 32-bit BGRA (embedded alpha channel OR XOR+AND mask fallback)
      * 24-bit BGR + AND mask
      * 16-bit RGB555 / BI_BITFIELDS + AND mask
      * 8-bit, 4-bit, and 1-bit paletted DIBs + AND mask
  - macOS .iconset population (via sips + iconutil -c icns on macOS, with a
    pure-Python PNG-chunk .icns fallback when iconutil is unavailable)
"""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
from typing import Dict, List, Optional, Sequence, Tuple
import zlib


PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
RT_ICON = 3
RT_GROUP_ICON = 14

IGNORED_EXE_PREFIXES = (
    "uninstall",
    "unins",
    "setup",
    "config",
)

# Standard macOS .iconset slots consumed by `iconutil -c icns`.
ICONSET_SLOTS: Tuple[Tuple[str, int], ...] = (
    ("icon_16x16.png", 16),
    ("icon_16x16@2x.png", 32),
    ("icon_32x32.png", 32),
    ("icon_32x32@2x.png", 64),
    ("icon_128x128.png", 128),
    ("icon_128x128@2x.png", 256),
    ("icon_256x256.png", 256),
    ("icon_256x256@2x.png", 512),
    ("icon_512x512.png", 512),
)

# PNG-capable Apple ICNS chunk types by square pixel dimension.
ICNS_PNG_TYPES: Dict[int, bytes] = {
    16: b"icp4",
    32: b"icp5",
    64: b"icp6",
    128: b"ic07",
    256: b"ic08",
    512: b"ic09",
    1024: b"ic10",
}


class IconExtractionError(ValueError):
    """Raised when icon data cannot be parsed or converted."""


@dataclass(frozen=True)
class IconImage:
    width: int
    height: int
    bit_count: int
    png_bytes: bytes
    source_format: str  # "png" or "dib"


def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(tag)
    crc = zlib.crc32(payload, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def encode_rgba_png(width: int, height: int, rgba: bytes | bytearray) -> bytes:
    """Encode top-down 8-bit RGBA pixels into a valid PNG image."""
    if width <= 0 or height <= 0:
        raise IconExtractionError(f"invalid PNG dimensions: {width}x{height}")
    expected = width * height * 4
    if len(rgba) != expected:
        raise IconExtractionError(
            f"RGBA buffer size mismatch: got {len(rgba)}, expected {expected}"
        )
    stride = width * 4
    raw = bytearray((stride + 1) * height)
    mv = memoryview(rgba)
    for y in range(height):
        dst_off = y * (stride + 1)
        raw[dst_off] = 0  # Filter type 0 (None)
        raw[dst_off + 1 : dst_off + 1 + stride] = mv[y * stride : (y + 1) * stride]

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    return (
        PNG_SIGNATURE
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", idat)
        + _png_chunk(b"IEND", b"")
    )


def parse_png_dimensions(data: bytes) -> Tuple[int, int]:
    """Validate basic PNG header and return (width, height)."""
    if len(data) < 24 or data[:8] != PNG_SIGNATURE:
        raise IconExtractionError("not a PNG image")
    ihdr_len, ihdr_tag = struct.unpack_from(">I4s", data, 8)
    if ihdr_tag != b"IHDR" or ihdr_len != 13 or len(data) < 29:
        raise IconExtractionError("malformed PNG IHDR chunk")
    width, height = struct.unpack_from(">II", data, 16)
    if width <= 0 or height <= 0:
        raise IconExtractionError(f"invalid PNG dimensions: {width}x{height}")
    return width, height


def _mask_shift_and_bits(mask: int) -> Tuple[int, int]:
    if mask == 0:
        return 0, 0
    shift = (mask & -mask).bit_length() - 1
    shifted = mask >> shift
    bits = shifted.bit_length()
    return shift, bits


def _extract_masked_channel(value: int, mask: int, shift: int, bits: int) -> int:
    if mask == 0 or bits <= 0:
        return 0
    raw = (value & mask) >> shift
    max_val = (1 << bits) - 1
    if max_val == 255:
        return raw
    return (raw * 255 + (max_val // 2)) // max_val


def decode_dib_to_rgba_png(
    blob: bytes,
    fallback_width: int = 0,
    fallback_height: int = 0,
) -> IconImage:
    """Decode a Windows ICO/RT_ICON BMP/DIB blob into an 8-bit RGBA PNG."""
    if len(blob) < 40:
        raise IconExtractionError("DIB header too small")

    (
        header_size,
        bi_width,
        bi_height,
        _bi_planes,
        bi_bit_count,
        bi_compression,
        _bi_size_image,
        _xppm,
        _yppm,
        bi_clr_used,
        _bi_clr_important,
    ) = struct.unpack_from("<IiiHHIIiiII", blob, 0)

    if header_size < 40 or header_size > len(blob):
        raise IconExtractionError(f"invalid DIB header size: {header_size}")

    width = bi_width if bi_width > 0 else fallback_width
    top_down = bi_height < 0
    abs_h = abs(bi_height)
    if fallback_height > 0 and abs_h == fallback_height * 2:
        height = fallback_height
    elif fallback_height > 0 and abs_h == fallback_height:
        # Rare non-doubled DIB without AND mask.
        xor_stride_probe = ((width * bi_bit_count + 31) // 32) * 4
        if header_size + xor_stride_probe * abs_h <= len(blob):
            height = abs_h
        else:
            height = abs_h // 2
    else:
        height = abs_h // 2 if abs_h >= 2 else (abs_h or fallback_height)

    if width <= 0 or height <= 0 or width > 4096 or height > 4096:
        raise IconExtractionError(f"invalid DIB dimensions: {width}x{height}")
    if bi_bit_count not in (1, 4, 8, 16, 24, 32):
        raise IconExtractionError(f"unsupported DIB bit depth: {bi_bit_count}")
    if bi_compression not in (0, 3):  # BI_RGB, BI_BITFIELDS
        raise IconExtractionError(f"unsupported DIB compression: {bi_compression}")

    # Default masks for BI_BITFIELDS if requested.
    r_mask = g_mask = b_mask = a_mask = 0
    pixel_offset = header_size

    if bi_compression == 3:
        if header_size >= 56:
            r_mask, g_mask, b_mask, a_mask = struct.unpack_from("<IIII", blob, 40)
        elif header_size >= 52:
            r_mask, g_mask, b_mask = struct.unpack_from("<III", blob, 40)
        elif header_size == 40 and len(blob) >= 52:
            r_mask, g_mask, b_mask = struct.unpack_from("<III", blob, 40)
            pixel_offset += 12
        else:
            raise IconExtractionError("truncated BI_BITFIELDS masks")

    palette: List[Tuple[int, int, int]] = []
    if bi_bit_count <= 8:
        palette_count = bi_clr_used if bi_clr_used > 0 else (1 << bi_bit_count)
        pal_end = pixel_offset + palette_count * 4
        if pal_end > len(blob):
            raise IconExtractionError("truncated DIB color palette")
        for i in range(palette_count):
            b, g, r, _ = struct.unpack_from("<BBBB", blob, pixel_offset + i * 4)
            palette.append((r, g, b))
        pixel_offset = pal_end
    elif bi_clr_used > 0:
        # Some DIB headers include an optional color table even at >8bpp.
        cand = pixel_offset + bi_clr_used * 4
        xor_stride_check = ((width * bi_bit_count + 31) // 32) * 4
        if cand + xor_stride_check * height <= len(blob):
            pixel_offset = cand

    xor_stride = ((width * bi_bit_count + 31) // 32) * 4
    xor_size = xor_stride * height
    if pixel_offset + xor_size > len(blob):
        raise IconExtractionError("truncated DIB XOR pixel data")

    and_stride = ((width + 31) // 32) * 4
    and_offset = pixel_offset + xor_size
    has_and_mask = (and_offset + and_stride * height) <= len(blob)

    def and_is_transparent(src_y: int, x: int) -> bool:
        if not has_and_mask:
            return False
        byte_val = blob[and_offset + src_y * and_stride + (x >> 3)]
        return ((byte_val >> (7 - (x & 7))) & 1) != 0

    rgba = bytearray(width * height * 4)

    if bi_bit_count == 32:
        if bi_compression == 3:
            r_s, r_b = _mask_shift_and_bits(r_mask)
            g_s, g_b = _mask_shift_and_bits(g_mask)
            b_s, b_b = _mask_shift_and_bits(b_mask)
            a_s, a_b = _mask_shift_and_bits(a_mask)
            has_nonzero_alpha = False
            for dst_y in range(height):
                src_y = dst_y if top_down else (height - 1 - dst_y)
                row_off = pixel_offset + src_y * xor_stride
                out_row = dst_y * width * 4
                for x in range(width):
                    v = struct.unpack_from("<I", blob, row_off + x * 4)[0]
                    r = _extract_masked_channel(v, r_mask, r_s, r_b)
                    g = _extract_masked_channel(v, g_mask, g_s, g_b)
                    b = _extract_masked_channel(v, b_mask, b_s, b_b)
                    a = _extract_masked_channel(v, a_mask, a_s, a_b) if a_mask else 0
                    if a:
                        has_nonzero_alpha = True
                    o = out_row + x * 4
                    rgba[o] = r
                    rgba[o + 1] = g
                    rgba[o + 2] = b
                    rgba[o + 3] = a
            if not has_nonzero_alpha:
                for dst_y in range(height):
                    src_y = dst_y if top_down else (height - 1 - dst_y)
                    out_row = dst_y * width * 4
                    for x in range(width):
                        rgba[out_row + x * 4 + 3] = 0 if and_is_transparent(src_y, x) else 255
        else:
            has_nonzero_alpha = False
            for dst_y in range(height):
                src_y = dst_y if top_down else (height - 1 - dst_y)
                row_off = pixel_offset + src_y * xor_stride
                out_row = dst_y * width * 4
                for x in range(width):
                    p = row_off + x * 4
                    b = blob[p]
                    g = blob[p + 1]
                    r = blob[p + 2]
                    a = blob[p + 3]
                    if a:
                        has_nonzero_alpha = True
                    o = out_row + x * 4
                    rgba[o] = r
                    rgba[o + 1] = g
                    rgba[o + 2] = b
                    rgba[o + 3] = a
            if not has_nonzero_alpha:
                for dst_y in range(height):
                    src_y = dst_y if top_down else (height - 1 - dst_y)
                    out_row = dst_y * width * 4
                    for x in range(width):
                        rgba[out_row + x * 4 + 3] = 0 if and_is_transparent(src_y, x) else 255

    elif bi_bit_count == 24:
        for dst_y in range(height):
            src_y = dst_y if top_down else (height - 1 - dst_y)
            row_off = pixel_offset + src_y * xor_stride
            out_row = dst_y * width * 4
            for x in range(width):
                p = row_off + x * 3
                o = out_row + x * 4
                rgba[o] = blob[p + 2]
                rgba[o + 1] = blob[p + 1]
                rgba[o + 2] = blob[p]
                rgba[o + 3] = 0 if and_is_transparent(src_y, x) else 255

    elif bi_bit_count == 16:
        if bi_compression == 3:
            r_s, r_b = _mask_shift_and_bits(r_mask)
            g_s, g_b = _mask_shift_and_bits(g_mask)
            b_s, b_b = _mask_shift_and_bits(b_mask)
        else:
            r_mask, g_mask, b_mask = 0x7C00, 0x03E0, 0x001F
            r_s, r_b = 10, 5
            g_s, g_b = 5, 5
            b_s, b_b = 0, 5
        for dst_y in range(height):
            src_y = dst_y if top_down else (height - 1 - dst_y)
            row_off = pixel_offset + src_y * xor_stride
            out_row = dst_y * width * 4
            for x in range(width):
                v = struct.unpack_from("<H", blob, row_off + x * 2)[0]
                o = out_row + x * 4
                rgba[o] = _extract_masked_channel(v, r_mask, r_s, r_b)
                rgba[o + 1] = _extract_masked_channel(v, g_mask, g_s, g_b)
                rgba[o + 2] = _extract_masked_channel(v, b_mask, b_s, b_b)
                rgba[o + 3] = 0 if and_is_transparent(src_y, x) else 255

    elif bi_bit_count == 8:
        pal_len = len(palette)
        for dst_y in range(height):
            src_y = dst_y if top_down else (height - 1 - dst_y)
            row_off = pixel_offset + src_y * xor_stride
            out_row = dst_y * width * 4
            for x in range(width):
                idx = blob[row_off + x]
                r, g, b = palette[idx] if idx < pal_len else (0, 0, 0)
                o = out_row + x * 4
                rgba[o] = r
                rgba[o + 1] = g
                rgba[o + 2] = b
                rgba[o + 3] = 0 if and_is_transparent(src_y, x) else 255

    elif bi_bit_count == 4:
        pal_len = len(palette)
        for dst_y in range(height):
            src_y = dst_y if top_down else (height - 1 - dst_y)
            row_off = pixel_offset + src_y * xor_stride
            out_row = dst_y * width * 4
            for x in range(width):
                byte_val = blob[row_off + (x >> 1)]
                idx = (byte_val >> 4) & 0x0F if (x & 1) == 0 else (byte_val & 0x0F)
                r, g, b = palette[idx] if idx < pal_len else (0, 0, 0)
                o = out_row + x * 4
                rgba[o] = r
                rgba[o + 1] = g
                rgba[o + 2] = b
                rgba[o + 3] = 0 if and_is_transparent(src_y, x) else 255

    elif bi_bit_count == 1:
        pal_len = len(palette)
        for dst_y in range(height):
            src_y = dst_y if top_down else (height - 1 - dst_y)
            row_off = pixel_offset + src_y * xor_stride
            out_row = dst_y * width * 4
            for x in range(width):
                byte_val = blob[row_off + (x >> 3)]
                idx = (byte_val >> (7 - (x & 7))) & 1
                r, g, b = palette[idx] if idx < pal_len else (0, 0, 0)
                o = out_row + x * 4
                rgba[o] = r
                rgba[o + 1] = g
                rgba[o + 2] = b
                rgba[o + 3] = 0 if and_is_transparent(src_y, x) else 255

    return IconImage(
        width=width,
        height=height,
        bit_count=bi_bit_count,
        png_bytes=encode_rgba_png(width, height, rgba),
        source_format="dib",
    )


def decode_icon_blob(
    blob: bytes,
    fallback_width: int = 0,
    fallback_height: int = 0,
    hint_bit_count: int = 32,
) -> IconImage:
    """Decode a single icon entry blob (either PNG or BMP/DIB) into IconImage."""
    if blob.startswith(PNG_SIGNATURE):
        w, h = parse_png_dimensions(blob)
        return IconImage(
            width=w,
            height=h,
            bit_count=max(hint_bit_count, 32),
            png_bytes=bytes(blob),
            source_format="png",
        )
    return decode_dib_to_rgba_png(
        blob,
        fallback_width=fallback_width,
        fallback_height=fallback_height,
    )


def extract_icons_from_ico(source: Path | bytes) -> List[IconImage]:
    """Extract all icon images from a Windows .ico file or raw bytes."""
    data = source.read_bytes() if isinstance(source, Path) else bytes(source)
    if len(data) < 6:
        raise IconExtractionError("ICO file too small")
    reserved, res_type, count = struct.unpack_from("<HHH", data, 0)
    if reserved != 0 or res_type != 1 or count == 0:
        raise IconExtractionError("invalid ICO header")
    if 6 + count * 16 > len(data):
        raise IconExtractionError("truncated ICO directory")

    icons: List[IconImage] = []
    for i in range(count):
        w_b, h_b, _colors, _res, _planes, bpp, size, offset = struct.unpack_from(
            "<BBBBHHII", data, 6 + i * 16
        )
        if offset + size > len(data) or size == 0:
            continue
        w = 256 if w_b == 0 else w_b
        h = 256 if h_b == 0 else h_b
        try:
            icons.append(
                decode_icon_blob(
                    data[offset : offset + size],
                    fallback_width=w,
                    fallback_height=h,
                    hint_bit_count=bpp or 32,
                )
            )
        except IconExtractionError:
            continue

    if not icons:
        raise IconExtractionError("no decodable icons found in ICO")
    return _sort_icons(icons)


def _sort_icons(icons: Sequence[IconImage]) -> List[IconImage]:
    return sorted(
        icons,
        key=lambda ic: (
            max(ic.width, ic.height),
            1 if ic.source_format == "png" else 0,
            ic.bit_count,
        ),
        reverse=True,
    )


def extract_icons_from_pe(source: Path | bytes) -> List[IconImage]:
    """Extract icon images from a PE32 or PE32+ executable/DLL (.rsrc)."""
    data = source.read_bytes() if isinstance(source, Path) else bytes(source)
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise IconExtractionError("not a PE file (missing MZ header)")

    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew + 24 > len(data) or data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise IconExtractionError("not a PE file (missing PE signature)")

    _machine, num_sections, _, _, _, opt_header_size, _ = struct.unpack_from(
        "<HHIIIHH", data, e_lfanew + 4
    )
    opt_off = e_lfanew + 24
    if opt_off + opt_header_size > len(data) or opt_header_size < 96:
        raise IconExtractionError("invalid PE optional header")

    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic == 0x10B:  # PE32
        num_rva_off = opt_off + 92
        dd_off = opt_off + 96
    elif magic == 0x20B:  # PE32+
        num_rva_off = opt_off + 108
        dd_off = opt_off + 112
    else:
        raise IconExtractionError(f"unknown PE optional header magic: 0x{magic:x}")

    if num_rva_off + 4 > opt_off + opt_header_size:
        raise IconExtractionError("truncated PE data directories")
    num_rva_and_sizes = struct.unpack_from("<I", data, num_rva_off)[0]
    if num_rva_and_sizes <= 2 or dd_off + 3 * 8 > opt_off + opt_header_size:
        raise IconExtractionError("PE has no resource directory entry")

    rsrc_rva, rsrc_size = struct.unpack_from("<II", data, dd_off + 2 * 8)
    if rsrc_rva == 0 or rsrc_size == 0:
        raise IconExtractionError("PE resource table is empty")

    sec_off = opt_off + opt_header_size
    if sec_off + num_sections * 40 > len(data):
        raise IconExtractionError("truncated PE section headers")

    sections: List[Tuple[int, int, int, int]] = []
    for i in range(num_sections):
        sh_off = sec_off + i * 40
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, sh_off + 8)
        sections.append((vaddr, vsize, raw_ptr, raw_size))

    def rva_to_offset(rva: int) -> Optional[int]:
        for vaddr, vsize, raw_ptr, raw_size in sections:
            span = max(vsize, raw_size)
            if vaddr <= rva < vaddr + span:
                delta = rva - vaddr
                if delta < raw_size:
                    off = raw_ptr + delta
                    if 0 <= off < len(data):
                        return off
        return None

    rsrc_base = rva_to_offset(rsrc_rva)
    if rsrc_base is None:
        raise IconExtractionError("cannot map PE .rsrc RVA to file offset")

    def read_dir_entries(rel_offset: int) -> List[Tuple[int | str, bool, int]]:
        off = rsrc_base + rel_offset
        if off + 16 > len(data):
            return []
        _, _, _, _, num_named, num_id = struct.unpack_from("<IIHHHH", data, off)
        total = num_named + num_id
        entries: List[Tuple[int | str, bool, int]] = []
        pos = off + 16
        for _ in range(total):
            if pos + 8 > len(data):
                break
            name_or_id, offset_to_data = struct.unpack_from("<II", data, pos)
            pos += 8
            if name_or_id & 0x80000000:
                str_off = rsrc_base + (name_or_id & 0x7FFFFFFF)
                if str_off + 2 <= len(data):
                    str_len = struct.unpack_from("<H", data, str_off)[0]
                    raw_s = data[str_off + 2 : str_off + 2 + str_len * 2]
                    key: int | str = raw_s.decode("utf-16-le", errors="replace")
                else:
                    key = ""
            else:
                key = name_or_id
            is_dir = bool(offset_to_data & 0x80000000)
            target = offset_to_data & 0x7FFFFFFF
            entries.append((key, is_dir, target))
        return entries

    def read_data_entry(rel_offset: int) -> Optional[bytes]:
        off = rsrc_base + rel_offset
        if off + 16 > len(data):
            return None
        data_rva, size, _codepage, _reserved = struct.unpack_from("<IIII", data, off)
        if size == 0:
            return b""
        file_off = rva_to_offset(data_rva)
        if file_off is None or file_off + size > len(data):
            return None
        return data[file_off : file_off + size]

    # Collect RT_GROUP_ICON (preserving directory order) and RT_ICON leaves.
    group_icons: List[Tuple[int | str, int | str, bytes]] = []
    icon_by_id_lang: Dict[Tuple[int, int | str], bytes] = {}
    icon_by_id_first: Dict[int, bytes] = {}

    for res_type, is_dir, type_off in read_dir_entries(0):
        if not is_dir or res_type not in (RT_ICON, RT_GROUP_ICON):
            continue
        for res_name, name_is_dir, name_off in read_dir_entries(type_off):
            if not name_is_dir:
                continue
            for lang_id, lang_is_dir, leaf_off in read_dir_entries(name_off):
                if lang_is_dir:
                    continue
                payload = read_data_entry(leaf_off)
                if payload is None:
                    continue
                if res_type == RT_GROUP_ICON:
                    group_icons.append((res_name, lang_id, payload))
                elif res_type == RT_ICON and isinstance(res_name, int):
                    icon_by_id_lang[(res_name, lang_id)] = payload
                    if res_name not in icon_by_id_first:
                        icon_by_id_first[res_name] = payload

    icons: List[IconImage] = []
    if group_icons:
        # Windows Explorer selects the first RT_GROUP_ICON resource.
        _grp_name, grp_lang, grp_data = group_icons[0]
        if len(grp_data) >= 6:
            reserved, res_type, count = struct.unpack_from("<HHH", grp_data, 0)
            if reserved == 0 and res_type == 1:
                for i in range(count):
                    entry_off = 6 + i * 14
                    if entry_off + 14 > len(grp_data):
                        break
                    w_b, h_b, _colors, _res, _planes, bpp, _size, icon_id = (
                        struct.unpack_from("<BBBBHHIH", grp_data, entry_off)
                    )
                    blob = icon_by_id_lang.get(
                        (icon_id, grp_lang), icon_by_id_first.get(icon_id)
                    )
                    if not blob:
                        continue
                    w = 256 if w_b == 0 else w_b
                    h = 256 if h_b == 0 else h_b
                    try:
                        icons.append(
                            decode_icon_blob(
                                blob,
                                fallback_width=w,
                                fallback_height=h,
                                hint_bit_count=bpp or 32,
                            )
                        )
                    except IconExtractionError:
                        continue

    # Fallback if PE lacked RT_GROUP_ICON or group entries failed to resolve.
    if not icons and icon_by_id_first:
        for icon_id in sorted(icon_by_id_first):
            try:
                icons.append(decode_icon_blob(icon_by_id_first[icon_id]))
            except IconExtractionError:
                continue

    if not icons:
        raise IconExtractionError("no decodable icons found in PE resources")
    return _sort_icons(icons)


def find_main_exe(
    game_dir: Path,
    preferred_stems: Sequence[str] = (),
) -> Optional[Path]:
    """Locate the primary Windows game .exe in game_dir."""
    if not game_dir.is_dir():
        return None
    exes = [
        p
        for p in game_dir.iterdir()
        if p.is_file() and p.suffix.lower() == ".exe"
    ]
    if not exes:
        return None

    preferred_lower = {s.lower() for s in preferred_stems if s}

    def is_ignored(p: Path) -> bool:
        stem = p.stem.lower()
        return any(stem.startswith(prefix) for prefix in IGNORED_EXE_PREFIXES)

    candidates = [p for p in exes if not is_ignored(p)]
    if not candidates:
        candidates = exes

    def sort_key(p: Path) -> Tuple[int, int, str]:
        stem_match = 1 if p.stem.lower() in preferred_lower else 0
        try:
            size = p.stat().st_size
        except OSError:
            size = 0
        # Higher stem_match first, then larger file size, then alphabetical.
        return (-stem_match, -size, p.name.lower())

    candidates.sort(key=sort_key)
    return candidates[0]


def _pick_best_icon_for_size(icons: Sequence[IconImage], target_px: int) -> IconImage:
    # 1. Exact square match with highest quality.
    exact = [ic for ic in icons if ic.width == target_px and ic.height == target_px]
    if exact:
        return _sort_icons(exact)[0]
    # 2. Smallest icon >= target_px (prefer downscaling cleanly over upscaling).
    larger = [ic for ic in icons if max(ic.width, ic.height) >= target_px]
    if larger:
        larger.sort(
            key=lambda ic: (
                max(ic.width, ic.height),
                0 if ic.source_format == "png" else 1,
                -ic.bit_count,
            )
        )
        return larger[0]
    # 3. Otherwise largest available icon.
    return _sort_icons(icons)[0]


def _write_pure_python_icns(icons: Sequence[IconImage], output_icns: Path) -> Path:
    """Fallback pure-Python ICNS writer using PNG-capable OSTypes (for non-macOS CI)."""
    chunks: List[bytes] = []
    used_types: set[bytes] = set()
    for size in sorted(ICNS_PNG_TYPES):
        exact = [ic for ic in icons if ic.width == size and ic.height == size]
        if exact:
            best = _sort_icons(exact)[0]
            ostype = ICNS_PNG_TYPES[size]
            chunks.append(ostype + struct.pack(">I", len(best.png_bytes) + 8) + best.png_bytes)
            used_types.add(ostype)
    if not chunks:
        # Map the best available icon to the closest standard PNG OSType.
        best = _sort_icons(icons)[0]
        nearest = min(ICNS_PNG_TYPES, key=lambda s: abs(s - max(best.width, best.height)))
        ostype = ICNS_PNG_TYPES[nearest]
        chunks.append(ostype + struct.pack(">I", len(best.png_bytes) + 8) + best.png_bytes)

    body = b"".join(chunks)
    payload = b"icns" + struct.pack(">I", len(body) + 8) + body
    output_icns.parent.mkdir(parents=True, exist_ok=True)
    output_icns.write_bytes(payload)
    return output_icns


def build_icns_from_icons(icons: Sequence[IconImage], output_icns: Path) -> Path:
    """Create a macOS .icns file from extracted IconImage objects."""
    if not icons:
        raise IconExtractionError("no icons provided to build .icns")

    iconutil = shutil.which("iconutil")
    sips = shutil.which("sips")
    if not iconutil:
        return _write_pure_python_icns(icons, output_icns)

    slots = list(ICONSET_SLOTS)
    max_src = max(max(ic.width, ic.height) for ic in icons)
    if max_src >= 1024:
        slots.append(("icon_512x512@2x.png", 1024))

    with tempfile.TemporaryDirectory(prefix="artemis-iconset-") as tmp:
        tmp_path = Path(tmp)
        iconset_dir = tmp_path / "AppIcon.iconset"
        iconset_dir.mkdir()

        # Render each unique pixel dimension once, then copy to matching slots.
        rendered_by_px: Dict[int, Path] = {}
        unique_sizes = sorted({px for _, px in slots})
        for px in unique_sizes:
            best = _pick_best_icon_for_size(icons, px)
            out_png = tmp_path / f"size_{px}.png"
            if best.width == px and best.height == px:
                out_png.write_bytes(best.png_bytes)
                rendered_by_px[px] = out_png
            elif sips:
                src_png = tmp_path / f"src_{px}.png"
                src_png.write_bytes(best.png_bytes)
                res = subprocess.run(
                    [sips, "-s", "format", "png", "-z", str(px), str(px), str(src_png), "--out", str(out_png)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                if res.returncode == 0 and out_png.is_file():
                    rendered_by_px[px] = out_png
                else:
                    raise IconExtractionError(
                        f"sips failed resizing icon to {px}x{px}: {res.stderr.strip()}"
                    )

        populated = 0
        for filename, px in slots:
            src = rendered_by_px.get(px)
            if src is not None:
                shutil.copyfile(src, iconset_dir / filename)
                populated += 1
        if populated == 0:
            raise IconExtractionError("failed to populate any .iconset PNG slots")

        output_icns.parent.mkdir(parents=True, exist_ok=True)
        res = subprocess.run(
            [iconutil, "-c", "icns", str(iconset_dir), "-o", str(output_icns)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if res.returncode != 0 or not output_icns.is_file():
            raise IconExtractionError(
                f"iconutil failed: {(res.stderr or res.stdout).strip()}"
            )
        if output_icns.read_bytes()[:4] != b"icns":
            raise IconExtractionError("iconutil produced invalid .icns header")
    return output_icns


def build_icns_from_source(source_path: Path, output_icns: Path) -> Tuple[Path, List[IconImage]]:
    """Build output_icns from a .icns, .png, .ico, or Windows .exe/.dll source."""
    if not source_path.is_file():
        raise IconExtractionError(f"icon source does not exist: {source_path}")
    suffix = source_path.suffix.lower()
    if suffix == ".icns":
        raw = source_path.read_bytes()
        if raw[:4] != b"icns":
            raise IconExtractionError(f"not a valid .icns file: {source_path}")
        output_icns.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source_path, output_icns)
        return output_icns, []
    if suffix == ".png":
        raw = source_path.read_bytes()
        w, h = parse_png_dimensions(raw)
        icons = [IconImage(width=w, height=h, bit_count=32, png_bytes=raw, source_format="png")]
        return build_icns_from_icons(icons, output_icns), icons
    if suffix == ".ico":
        icons = extract_icons_from_ico(source_path)
        return build_icns_from_icons(icons, output_icns), icons
    if suffix in (".exe", ".dll"):
        icons = extract_icons_from_pe(source_path)
        return build_icns_from_icons(icons, output_icns), icons

    # Fallback sniff by magic bytes.
    raw = source_path.read_bytes()
    if raw[:4] == b"icns":
        output_icns.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source_path, output_icns)
        return output_icns, []
    if raw.startswith(PNG_SIGNATURE):
        w, h = parse_png_dimensions(raw)
        icons = [IconImage(width=w, height=h, bit_count=32, png_bytes=raw, source_format="png")]
        return build_icns_from_icons(icons, output_icns), icons
    if raw[:2] == b"MZ":
        icons = extract_icons_from_pe(raw)
        return build_icns_from_icons(icons, output_icns), icons
    if len(raw) >= 6 and raw[:4] == b"\x00\x00\x01\x00":
        icons = extract_icons_from_ico(raw)
        return build_icns_from_icons(icons, output_icns), icons

    raise IconExtractionError(f"unsupported icon source format: {source_path}")
