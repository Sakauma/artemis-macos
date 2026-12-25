#!/usr/bin/env python3
"""Pure-synthetic automated test suite for the Artemis macOS build & .app packager.

Zero commercial game assets are referenced or required. Every PE executable,
ICO/PNG image, PF6/PF8 archive, and mock runtime binary is synthesized in memory
or in temporary directories. Runs cleanly on both macOS and Linux CI:

    PYTHONDONTWRITEBYTECODE=1 python3 tools/test_artemis_packager.py
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import pe_icon  # noqa: E402


def _load_packager_module():
    mod_path = TOOLS_DIR / "artemis-pack-macos.py"
    spec = importlib.util.spec_from_file_location("artemis_pack_macos", mod_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules["artemis_pack_macos"] = mod
    spec.loader.exec_module(mod)
    return mod


packager = _load_packager_module()


# ---------------------------------------------------------------------------
# Synthetic fixture builders (100% clean-room)
# ---------------------------------------------------------------------------


def decode_rgba_png(png_bytes: bytes) -> tuple[int, int, bytes]:
    """Minimal pure-Python RGBA PNG decoder for verifying test outputs (filter 0)."""
    assert png_bytes[:8] == pe_icon.PNG_SIGNATURE
    pos = 8
    width = height = 0
    idat = bytearray()
    while pos < len(png_bytes):
        length, tag = struct.unpack_from(">I4s", png_bytes, pos)
        payload = png_bytes[pos + 8 : pos + 8 + length]
        crc_actual = struct.unpack_from(">I", png_bytes, pos + 8 + length)[0]
        crc_expect = zlib.crc32(payload, zlib.crc32(tag)) & 0xFFFFFFFF
        assert crc_actual == crc_expect, f"CRC mismatch in {tag!r}"
        if tag == b"IHDR":
            width, height, bit_depth, color_type, _, _, _ = struct.unpack(">IIBBBBB", payload)
            assert bit_depth == 8 and color_type == 6
        elif tag == b"IDAT":
            idat.extend(payload)
        elif tag == b"IEND":
            break
        pos += 12 + length

    raw = zlib.decompress(bytes(idat))
    stride = width * 4
    out = bytearray()
    for y in range(height):
        row_start = y * (stride + 1)
        assert raw[row_start] == 0
        out.extend(raw[row_start + 1 : row_start + 1 + stride])
    return width, height, bytes(out)


def make_solid_png(width: int, height: int, rgba: tuple[int, int, int, int]) -> bytes:
    buf = bytes(rgba) * (width * height)
    return pe_icon.encode_rgba_png(width, height, buf)


def make_dib_32bit(
    width: int,
    height: int,
    pixels_top_down: list[tuple[int, int, int, int]],
    and_transparent_coords: set[tuple[int, int]] | None = None,
) -> bytes:
    """Build a bottom-up 32-bit BGRA icon DIB (BITMAPINFOHEADER + XOR + AND)."""
    header = struct.pack(
        "<IiiHHIIiiII",
        40,
        width,
        height * 2,  # ICO DIBs double biHeight for XOR + AND
        1,
        32,
        0,  # BI_RGB
        0,
        0,
        0,
        0,
        0,
    )
    xor_buf = bytearray()
    for y in range(height - 1, -1, -1):
        for x in range(width):
            r, g, b, a = pixels_top_down[y * width + x]
            xor_buf.extend((b, g, r, a))

    and_stride = ((width + 31) // 32) * 4
    and_buf = bytearray(and_stride * height)
    if and_transparent_coords:
        for y in range(height):
            src_y = height - 1 - y
            for x in range(width):
                if (x, y) in and_transparent_coords:
                    and_buf[src_y * and_stride + (x >> 3)] |= 1 << (7 - (x & 7))
    return header + bytes(xor_buf) + bytes(and_buf)


def make_dib_24bit(
    width: int,
    height: int,
    rgb: tuple[int, int, int],
    transparent_coords: set[tuple[int, int]],
) -> bytes:
    header = struct.pack("<IiiHHIIiiII", 40, width, height * 2, 1, 24, 0, 0, 0, 0, 0, 0)
    xor_stride = ((width * 24 + 31) // 32) * 4
    xor_buf = bytearray(xor_stride * height)
    r, g, b = rgb
    for src_y in range(height):
        for x in range(width):
            off = src_y * xor_stride + x * 3
            xor_buf[off : off + 3] = bytes((b, g, r))

    and_stride = ((width + 31) // 32) * 4
    and_buf = bytearray(and_stride * height)
    for y in range(height):
        src_y = height - 1 - y
        for x in range(width):
            if (x, y) in transparent_coords:
                and_buf[src_y * and_stride + (x >> 3)] |= 1 << (7 - (x & 7))
    return header + bytes(xor_buf) + bytes(and_buf)


def make_dib_paletted(
    width: int,
    height: int,
    bpp: int,
    palette_rgb: list[tuple[int, int, int]],
    indices_top_down: list[int],
    transparent_coords: set[tuple[int, int]],
) -> bytes:
    assert bpp in (4, 8)
    header = struct.pack(
        "<IiiHHIIiiII", 40, width, height * 2, 1, bpp, 0, 0, 0, 0, len(palette_rgb), 0
    )
    pal = bytearray()
    for r, g, b in palette_rgb:
        pal.extend((b, g, r, 0))

    xor_stride = ((width * bpp + 31) // 32) * 4
    xor_buf = bytearray(xor_stride * height)
    for y in range(height):
        src_y = height - 1 - y
        row_off = src_y * xor_stride
        for x in range(width):
            idx = indices_top_down[y * width + x]
            if bpp == 8:
                xor_buf[row_off + x] = idx
            else:
                if (x & 1) == 0:
                    xor_buf[row_off + (x >> 1)] |= (idx & 0x0F) << 4
                else:
                    xor_buf[row_off + (x >> 1)] |= idx & 0x0F

    and_stride = ((width + 31) // 32) * 4
    and_buf = bytearray(and_stride * height)
    for y in range(height):
        src_y = height - 1 - y
        for x in range(width):
            if (x, y) in transparent_coords:
                and_buf[src_y * and_stride + (x >> 3)] |= 1 << (7 - (x & 7))
    return header + bytes(pal) + bytes(xor_buf) + bytes(and_buf)


def build_synthetic_pe(
    icon_entries: list[tuple[int, int, int, int, bytes]],
    *,
    pe32_plus: bool = True,
) -> bytes:
    """Build a minimal valid PE32 or PE32+ executable with RT_GROUP_ICON & RT_ICON.

    icon_entries: list of (icon_id, width, height, bpp, blob_bytes)
    """
    # Build RT_GROUP_ICON payload (GRPICONDIR + GRPICONDIRENTRY * N)
    grp = bytearray(struct.pack("<HHH", 0, 1, len(icon_entries)))
    for icon_id, w, h, bpp, blob in icon_entries:
        w_b = 0 if w >= 256 else w
        h_b = 0 if h >= 256 else h
        grp.extend(struct.pack("<BBBBHHIH", w_b, h_b, 0, 0, 1, bpp, len(blob), icon_id))
    grp_bytes = bytes(grp)

    # Assemble .rsrc section layout at RVA 0x2000, raw offset 0x400.
    rsrc_rva = 0x2000
    rsrc_raw = 0x400

    # Resource tree:
    #   Root dir (2 ID entries: RT_ICON=3, RT_GROUP_ICON=14)
    #   Type dir for RT_ICON (N ID entries: icon_id)
    #   Type dir for RT_GROUP_ICON (1 ID entry: id=101)
    #   Lang dir for each icon (1 ID entry: lang=0x0409)
    #   Lang dir for group (1 ID entry: lang=0x0409)
    #   Data entries (N + 1) * 16 bytes
    #   Raw payloads aligned to 4 bytes
    n_icons = len(icon_entries)

    def dir_size(count: int) -> int:
        return 16 + count * 8

    off_root = 0
    off_type_icon = off_root + dir_size(2)
    off_type_grp = off_type_icon + dir_size(n_icons)
    off_lang_icons = [off_type_grp + dir_size(1) + i * dir_size(1) for i in range(n_icons)]
    off_lang_grp = off_type_grp + dir_size(1) + n_icons * dir_size(1)
    off_data_entries = off_lang_grp + dir_size(1)
    off_payloads = off_data_entries + (n_icons + 1) * 16

    payloads_buf = bytearray()
    icon_payload_rvas: list[tuple[int, int]] = []
    for _id, _w, _h, _bpp, blob in icon_entries:
        while len(payloads_buf) % 4 != 0:
            payloads_buf.append(0)
        icon_payload_rvas.append((rsrc_rva + off_payloads + len(payloads_buf), len(blob)))
        payloads_buf.extend(blob)
    while len(payloads_buf) % 4 != 0:
        payloads_buf.append(0)
    grp_payload_rva = rsrc_rva + off_payloads + len(payloads_buf)
    payloads_buf.extend(grp_bytes)

    rsrc = bytearray()

    def emit_dir(entries: list[tuple[int, int, bool]]) -> None:
        rsrc.extend(struct.pack("<IIHHHH", 0, 0, 0, 0, 0, len(entries)))
        for res_id, target, is_subdir in entries:
            val = target | (0x80000000 if is_subdir else 0)
            rsrc.extend(struct.pack("<II", res_id, val))

    # Root dir
    emit_dir([(pe_icon.RT_ICON, off_type_icon, True), (pe_icon.RT_GROUP_ICON, off_type_grp, True)])
    # Type dir: RT_ICON
    emit_dir([(icon_entries[i][0], off_lang_icons[i], True) for i in range(n_icons)])
    # Type dir: RT_GROUP_ICON
    emit_dir([(101, off_lang_grp, True)])
    # Lang dirs for icons
    for i in range(n_icons):
        emit_dir([(0x0409, off_data_entries + i * 16, False)])
    # Lang dir for group
    emit_dir([(0x0409, off_data_entries + n_icons * 16, False)])
    # Data entries
    for data_rva, size in icon_payload_rvas:
        rsrc.extend(struct.pack("<IIII", data_rva, size, 0, 0))
    rsrc.extend(struct.pack("<IIII", grp_payload_rva, len(grp_bytes), 0, 0))
    assert len(rsrc) == off_payloads
    rsrc.extend(payloads_buf)

    rsrc_vsize = len(rsrc)
    rsrc_raw_size = ((rsrc_vsize + 0x1FF) // 0x200) * 0x200
    rsrc.extend(b"\x00" * (rsrc_raw_size - rsrc_vsize))

    # Build DOS + PE headers
    dos = bytearray(0x80)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x80)

    opt_size = 240 if pe32_plus else 224
    machine = 0x8664 if pe32_plus else 0x014C
    coff = struct.pack("<HHIIIHH", machine, 1, 0, 0, 0, opt_size, 0x0002)

    opt = bytearray(opt_size)
    if pe32_plus:
        struct.pack_into("<H", opt, 0, 0x20B)
        struct.pack_into("<I", opt, 108, 16)
        struct.pack_into("<II", opt, 112 + 2 * 8, rsrc_rva, rsrc_vsize)
    else:
        struct.pack_into("<H", opt, 0, 0x10B)
        struct.pack_into("<I", opt, 92, 16)
        struct.pack_into("<II", opt, 96 + 2 * 8, rsrc_rva, rsrc_vsize)

    section_hdr = struct.pack(
        "<8sIIIIIIHHI",
        b".rsrc\x00\x00\x00",
        rsrc_vsize,
        rsrc_rva,
        rsrc_raw_size,
        rsrc_raw,
        0,
        0,
        0,
        0,
        0x40000040,
    )

    headers = bytes(dos) + b"PE\x00\x00" + coff + bytes(opt) + section_hdr
    assert len(headers) <= rsrc_raw
    return headers + b"\x00" * (rsrc_raw - len(headers)) + bytes(rsrc)


def build_synthetic_ico(entries: list[tuple[int, int, int, bytes]]) -> bytes:
    """Build a valid Windows .ico file from (width, height, bpp, blob) entries."""
    out = bytearray(struct.pack("<HHH", 0, 1, len(entries)))
    offset = 6 + len(entries) * 16
    blobs = bytearray()
    for w, h, bpp, blob in entries:
        w_b = 0 if w >= 256 else w
        h_b = 0 if h >= 256 else h
        out.extend(struct.pack("<BBBBHHII", w_b, h_b, 0, 0, 1, bpp, len(blob), offset))
        offset += len(blob)
        blobs.extend(blob)
    return bytes(out) + bytes(blobs)


def build_synthetic_pf_pack(
    files: dict[str, bytes],
    *,
    version: str = "6",
    name_encoding: str = "utf-8",
) -> bytes:
    """Build a valid Artemis PF6 (clear) or PF8 (SHA-1 XOR) archive."""
    assert version in ("2", "6", "8")
    names_encoded = [(name.encode(name_encoding), data) for name, data in files.items()]

    # Calculate index_size: 4 (file_count) + sum(4 + len(name) + 12)
    table_len = sum(4 + len(nb) + 12 for nb, _ in names_encoded)
    index_size = 4 + table_len
    data_start = 7 + index_size

    # Build hashed region [7, 7 + index_size): file_count + records
    hashed = bytearray(struct.pack("<I", len(names_encoded)))
    cur_off = data_start
    for nb, data in names_encoded:
        hashed.extend(struct.pack("<I", len(nb)))
        hashed.extend(nb)
        hashed.extend(struct.pack("<III", 0, cur_off, len(data)))
        cur_off += len(data)
    assert len(hashed) == index_size

    key = hashlib.sha1(bytes(hashed)).digest() if version == "8" else b""
    out = bytearray(b"pf" + version.encode("ascii") + struct.pack("<I", index_size))
    out.extend(hashed)
    for _, data in names_encoded:
        if key:
            out.extend(bytes(b ^ key[i % 20] for i, b in enumerate(data)))
        else:
            out.extend(data)
    return bytes(out)


# ---------------------------------------------------------------------------
# Test cases
# ---------------------------------------------------------------------------


class TestPeIconExtractor(unittest.TestCase):
    def test_pe32_plus_dib_and_png_extraction(self) -> None:
        # 16x16 32-bit DIB with explicit alpha (top-left red semi-transparent, rest blue opaque)
        px16 = [(10, 20, 200, 255)] * (16 * 16)
        px16[0] = (250, 40, 60, 128)
        dib16 = make_dib_32bit(16, 16, px16)

        # 256x256 PNG-compressed Vista+ icon
        png256 = make_solid_png(256, 256, (30, 180, 90, 255))

        pe_bytes = build_synthetic_pe(
            [
                (1, 16, 16, 32, dib16),
                (2, 256, 256, 32, png256),
            ],
            pe32_plus=True,
        )

        icons = pe_icon.extract_icons_from_pe(pe_bytes)
        self.assertEqual(len(icons), 2)
        # Sorted largest first
        self.assertEqual((icons[0].width, icons[0].height, icons[0].source_format), (256, 256, "png"))
        self.assertEqual((icons[1].width, icons[1].height, icons[1].source_format), (16, 16, "dib"))

        w16, h16, rgba16 = decode_rgba_png(icons[1].png_bytes)
        self.assertEqual((w16, h16), (16, 16))
        self.assertEqual(tuple(rgba16[0:4]), (250, 40, 60, 128))
        self.assertEqual(tuple(rgba16[4:8]), (10, 20, 200, 255))

        w256, h256, rgba256 = decode_rgba_png(icons[0].png_bytes)
        self.assertEqual((w256, h256), (256, 256))
        self.assertEqual(tuple(rgba256[0:4]), (30, 180, 90, 255))

        with tempfile.TemporaryDirectory() as tmp:
            icns_path = Path(tmp) / "AppIcon.icns"
            pe_icon.build_icns_from_icons(icons, icns_path)
            self.assertTrue(icns_path.is_file())
            raw = icns_path.read_bytes()
            self.assertEqual(raw[:4], b"icns")
            self.assertEqual(struct.unpack_from(">I", raw, 4)[0], len(raw))

    def test_pe32_legacy_dib_formats_and_and_masks(self) -> None:
        # 32-bit DIB with all-zero alpha -> must fall back to AND mask
        px32_zero_a = [(100, 150, 200, 0)] * (4 * 4)
        dib32_mask = make_dib_32bit(4, 4, px32_zero_a, and_transparent_coords={(0, 0), (3, 3)})

        # 24-bit DIB + AND mask
        dib24 = make_dib_24bit(8, 8, (11, 22, 33), transparent_coords={(1, 0)})

        # 8-bit paletted DIB + AND mask
        pal8 = [(0, 0, 0), (255, 128, 0)]
        dib8 = make_dib_paletted(
            8, 8, 8, pal8, [1] * 64, transparent_coords={(0, 0)}
        )

        # 4-bit paletted DIB + AND mask
        pal4 = [(0, 0, 0), (0, 200, 100), (200, 0, 100)]
        idx4 = [1 if (i % 2 == 0) else 2 for i in range(16)]
        dib4 = make_dib_paletted(4, 4, 4, pal4, idx4, transparent_coords={(1, 0)})

        pe32 = build_synthetic_pe(
            [
                (10, 4, 4, 32, dib32_mask),
                (11, 8, 8, 24, dib24),
                (12, 8, 8, 8, dib8),
                (13, 4, 4, 4, dib4),
            ],
            pe32_plus=False,
        )
        icons = pe_icon.extract_icons_from_pe(pe32)
        self.assertEqual(len(icons), 4)
        by_bpp = {ic.bit_count: ic for ic in icons}

        _, _, rgba32 = decode_rgba_png(by_bpp[32].png_bytes)
        self.assertEqual(tuple(rgba32[0:4]), (100, 150, 200, 0))  # masked transparent
        self.assertEqual(tuple(rgba32[4:8]), (100, 150, 200, 255))  # opaque

        _, _, rgba24 = decode_rgba_png(by_bpp[24].png_bytes)
        self.assertEqual(tuple(rgba24[0:4]), (11, 22, 33, 255))
        self.assertEqual(tuple(rgba24[4:8]), (11, 22, 33, 0))

        _, _, rgba8 = decode_rgba_png(by_bpp[8].png_bytes)
        self.assertEqual(tuple(rgba8[0:4]), (255, 128, 0, 0))
        self.assertEqual(tuple(rgba8[4:8]), (255, 128, 0, 255))

        _, _, rgba4 = decode_rgba_png(by_bpp[4].png_bytes)
        self.assertEqual(tuple(rgba4[0:4]), (0, 200, 100, 255))
        self.assertEqual(tuple(rgba4[4:8]), (200, 0, 100, 0))

    def test_ico_and_main_exe_selection(self) -> None:
        png32 = make_solid_png(32, 32, (255, 0, 128, 255))
        ico_bytes = build_synthetic_ico([(32, 32, 32, png32)])
        icons = pe_icon.extract_icons_from_ico(ico_bytes)
        self.assertEqual(len(icons), 1)
        self.assertEqual((icons[0].width, icons[0].height), (32, 32))

        with tempfile.TemporaryDirectory() as tmp:
            gdir = Path(tmp) / "MyNovel"
            gdir.mkdir()
            (gdir / "UNINSTALL.exe").write_bytes(b"MZ" + b"\x00" * 5000)
            (gdir / "unins000.exe").write_bytes(b"MZ" + b"\x00" * 5000)
            (gdir / "setup_helper.exe").write_bytes(b"MZ" + b"\x00" * 5000)
            (gdir / "Config.exe").write_bytes(b"MZ" + b"\x00" * 5000)
            (gdir / "MyNovel.exe").write_bytes(b"MZ" + b"\x00" * 100)
            self.assertEqual(pe_icon.find_main_exe(gdir), gdir / "MyNovel.exe")

            # Test pure-Python ICNS fallback writer explicitly regardless of OS
            icns_fallback = Path(tmp) / "fallback.icns"
            pe_icon._write_pure_python_icns(icons, icns_fallback)
            raw = icns_fallback.read_bytes()
            self.assertEqual(raw[:4], b"icns")
            self.assertIn(b"icp5", raw)


class TestPackDiscoveryAndIni(unittest.TestCase):
    def test_pf6_shift_jis_and_patch_override(self) -> None:
        ini_base = (
            "[WINDOWS]\r\n"
            "TITLE=テスト作品\r\n"
            "WIDTH=1280\r\n"
            "HEIGHT=720\r\n"
            "SAVEPATH=savedata\r\n"
        ).encode("cp932")
        ini_patch = (
            "[WINDOWS]\r\n"
            "TITLE=テスト作品 Ver2\r\n"
            "WIDTH=1920\r\n"
            "HEIGHT=1080\r\n"
            "SAVEPATH=save_v2\r\n"
        ).encode("cp932")

        with tempfile.TemporaryDirectory() as tmp:
            gdir = Path(tmp) / "SampleTitle"
            gdir.mkdir()
            (gdir / "SampleTitle.pfs").write_bytes(
                build_synthetic_pf_pack({"system.ini": ini_base}, version="6")
            )
            (gdir / "SampleTitle.pfs.000").write_bytes(
                build_synthetic_pf_pack({"dummy.txt": b"ok"}, version="6")
            )
            (gdir / "SampleTitle.pfs.010").write_bytes(
                build_synthetic_pf_pack({"system.ini": ini_patch}, version="6")
            )
            # Decoy secondary pack should NOT beat <dirname>.pfs
            (gdir / "aaa_voice.pfs").write_bytes(
                build_synthetic_pf_pack({"voice.ogg": b"x"}, version="6")
            )

            disc = packager.discover_game(gdir, target_os="windows")
            self.assertEqual(disc.base_pack, (gdir / "SampleTitle.pfs").resolve())
            self.assertEqual(disc.pack_version, "PF6")
            self.assertEqual(len(disc.patch_volumes), 2)
            self.assertEqual(disc.ini_source, "SampleTitle.pfs.010")
            self.assertEqual(disc.ini_title, "テスト作品 Ver2")
            self.assertEqual((disc.width, disc.height), (1920, 1080))
            self.assertEqual(disc.savepath, "save_v2")

    def test_pf8_utf8_and_root_priority(self) -> None:
        ini_utf8 = (
            "\ufeff[WINDOWS]\n"
            "TITLE = Clean-Room <Demo> & \"Test\"\n"
            "WIDTH = 1600\n"
            "HEIGHT = 900\n"
            "SAVEPATH = user_saves\n"
        ).encode("utf-8")

        with tempfile.TemporaryDirectory() as tmp:
            gdir = Path(tmp) / "EncryptedGame"
            gdir.mkdir()
            (gdir / "root.pfs").write_bytes(
                build_synthetic_pf_pack({"system.ini": ini_utf8}, version="8")
            )
            (gdir / "EncryptedGame.pfs").write_bytes(
                build_synthetic_pf_pack({"other.txt": b"1"}, version="8")
            )

            disc = packager.discover_game(gdir)
            self.assertEqual(disc.base_pack, (gdir / "root.pfs").resolve())
            self.assertEqual(disc.pack_version, "PF8")
            self.assertEqual(disc.ini_title, 'Clean-Room <Demo> & "Test"')
            self.assertEqual((disc.width, disc.height), (1600, 900))
            self.assertEqual(disc.savepath, "user_saves")

    def test_loose_only_directory(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            gdir = Path(tmp) / "LooseGame"
            gdir.mkdir()
            (gdir / "system.ini").write_text(
                "[WINDOWS]\nTITLE=Loose Demo\nWIDTH=800\nHEIGHT=600\nSAVEPATH=saves\n",
                encoding="utf-8",
            )
            disc = packager.discover_game(gdir)
            self.assertTrue(disc.loose_only)
            self.assertIsNone(disc.base_pack)
            self.assertEqual(disc.ini_title, "Loose Demo")
            self.assertEqual((disc.width, disc.height), (800, 600))


class TestEndToEndAppAssembly(unittest.TestCase):
    def _make_mock_binary(self, path: Path) -> Path:
        """Executable mock artemis-mac that dumps env + argv as JSON."""
        path.write_text(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "print(json.dumps({\n"
            "    'argv': sys.argv[1:],\n"
            "    'app_name': os.environ.get('ARTC_APP_NAME', ''),\n"
            "    'launched_from_finder': os.environ.get('ARTC_LAUNCHED_FROM_FINDER', ''),\n"
            "    'shader_override_dir': os.environ.get('ARTC_SHADER_OVERRIDE_DIR', ''),\n"
            "}))\n",
            encoding="utf-8",
        )
        os.chmod(path, 0o755)
        return path

    def test_end_to_end_bundle_plist_launcher_and_relocation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            game_dir = tmp_path / "Game With Spaces"
            game_dir.mkdir()

            # Synthetic PF6 pack + synthetic PE32+ executable with icons
            ini_bytes = (
                "[WINDOWS]\n"
                'TITLE=Synth <Novel> & "Demo"\n'
                "WIDTH=1600\n"
                "HEIGHT=900\n"
                "SAVEPATH=savedata\n"
            ).encode("utf-8")
            (game_dir / "SynthNovel.pfs").write_bytes(
                build_synthetic_pf_pack({"system.ini": ini_bytes}, version="6")
            )
            png256 = make_solid_png(256, 256, (80, 120, 240, 255))
            dib32 = make_dib_32bit(32, 32, [(200, 50, 50, 255)] * (32 * 32))
            (game_dir / "SynthNovel.exe").write_bytes(
                build_synthetic_pe([(1, 32, 32, 32, dib32), (2, 256, 256, 32, png256)])
            )
            (game_dir / "UNINSTALL.exe").write_bytes(b"MZ" + b"\x00" * 1000)

            mock_bin = self._make_mock_binary(tmp_path / "mock-artemis-mac")

            # 1. Dry-run produces no output
            dry_out = tmp_path / "DryOnly.app"
            rc = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(dry_out),
                    "--no-sign",
                    "--dry-run",
                ]
            )
            self.assertEqual(rc, 0)
            self.assertFalse(dry_out.exists())

            # 2. Full synthetic .app assembly directly inside game_dir (default output)
            rc = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--version",
                    "2.3.4",
                    "--no-sign",
                ]
            )
            self.assertEqual(rc, 0)

            expected_app = game_dir / 'Synth <Novel> & "Demo".app'
            self.assertTrue(expected_app.is_dir())

            # Verify Info.plist via plistlib (everywhere) and plutil -lint (macOS)
            plist_path = expected_app / "Contents" / "Info.plist"
            plist_data = plistlib.loads(plist_path.read_bytes())
            self.assertEqual(plist_data["CFBundleExecutable"], "run")
            self.assertEqual(plist_data["CFBundleDisplayName"], 'Synth <Novel> & "Demo"')
            self.assertEqual(plist_data["CFBundleShortVersionString"], "2.3.4")
            self.assertEqual(plist_data["CFBundleIconFile"], "AppIcon")
            self.assertEqual(plist_data["LSMinimumSystemVersion"], "11.0")
            self.assertIs(plist_data["NSHighResolutionCapable"], True)
            self.assertEqual(plist_data["CFBundleIdentifier"], "local.artemis.synth-novel-demo")

            if shutil.which("plutil"):
                lint = subprocess.run(
                    ["plutil", "-lint", str(plist_path)],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(lint.returncode, 0, lint.stderr)

            # Verify AppIcon.icns generated
            icns_path = expected_app / "Contents" / "Resources" / "AppIcon.icns"
            self.assertTrue(icns_path.is_file())
            self.assertEqual(icns_path.read_bytes()[:4], b"icns")

            # Verify Contents/MacOS/run syntax under bash -n
            run_script = expected_app / "Contents" / "MacOS" / "run"
            self.assertTrue(os.access(run_script, os.X_OK))
            chk = subprocess.run(["bash", "-n", str(run_script)], capture_output=True, text=True)
            self.assertEqual(chk.returncode, 0, chk.stderr)

            # 3. Execute launcher IN-PLACE (strips -psn_*, passes --os windows & extra args)
            out1 = subprocess.run(
                [str(run_script), "-psn_0_123456", "--window", "1280x720"],
                capture_output=True,
                text=True,
                check=True,
            )
            payload1 = json.loads(out1.stdout)
            self.assertEqual(Path(payload1["argv"][0]).resolve(), game_dir.resolve())
            self.assertEqual(payload1["argv"][1:], ["--os", "windows", "--window", "1280x720"])
            self.assertEqual(payload1["app_name"], 'Synth <Novel> & "Demo"')

            # 4. Copy .app to a ~/Applications-like folder (no game data adjacent):
            #    must fall back to recorded game_dir!
            fake_apps = tmp_path / "FakeApplications"
            fake_apps.mkdir()
            copied_app = fake_apps / "CopiedGame.app"
            shutil.copytree(expected_app, copied_app, symlinks=True)
            out2 = subprocess.run(
                [str(copied_app / "Contents" / "MacOS" / "run"), "-psn_0_999"],
                capture_output=True,
                text=True,
                check=True,
            )
            payload2 = json.loads(out2.stdout)
            self.assertEqual(Path(payload2["argv"][0]).resolve(), game_dir.resolve())
            self.assertEqual(payload2["argv"][1:], ["--os", "windows"])

            # 5. Move the whole game folder + .app elsewhere, then symlink from FakeApplications:
            #    symlink physical parent has *.pfs and MUST take precedence over stale recorded path!
            moved_dir = tmp_path / "MovedGameDir"
            shutil.move(str(game_dir), str(moved_dir))
            moved_app = moved_dir / expected_app.name
            symlink_app = fake_apps / "SymlinkedGame.app"
            symlink_app.symlink_to(moved_app)
            out3 = subprocess.run(
                [str(symlink_app / "Contents" / "MacOS" / "run")],
                capture_output=True,
                text=True,
                check=True,
            )
            payload3 = json.loads(out3.stdout)
            self.assertEqual(Path(payload3["argv"][0]).resolve(), moved_dir.resolve())

            # 6. Test explicit --save-dir baked in + CLI --save-dir override (no duplicate flag)
            custom_save = tmp_path / "baked-save"
            custom_out = tmp_path / "WithSave.app"
            rc2 = packager.main(
                [
                    str(moved_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(custom_out),
                    "--save-dir",
                    str(custom_save),
                    "--os",
                    "android",
                    "--no-sign",
                ]
            )
            self.assertEqual(rc2, 0)
            out4 = subprocess.run(
                [str(custom_out / "Contents" / "MacOS" / "run")],
                capture_output=True,
                text=True,
                check=True,
            )
            payload4 = json.loads(out4.stdout)
            self.assertEqual(
                payload4["argv"][1:],
                ["--os", "android", "--save-dir", str(custom_save.resolve())],
            )
            # Passing --save-dir on CLI overrides baked-in default cleanly
            override_save = tmp_path / "cli-save"
            out5 = subprocess.run(
                [
                    str(custom_out / "Contents" / "MacOS" / "run"),
                    "--save-dir",
                    str(override_save),
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            payload5 = json.loads(out5.stdout)
            self.assertEqual(payload5["argv"].count("--save-dir"), 1)
            self.assertEqual(
                payload5["argv"][1:],
                ["--os", "android", "--save-dir", str(override_save)],
            )

            # 7. Missing game directory fallback:
            #    - --help still forwards to artemis-mac cleanly even when game dir is missing.
            #    - Non-interactive mode prints stderr and exits 1.
            #    - Interactive Finder (-psn_* / XPC_SERVICE_NAME=application.*) and local
            #      macOS Terminal (PTY with XPC_SERVICE_NAME=0) print stderr AND hand off
            #      to artemis-mac with --missing-game-dir so the GUI alert/picker opens.
            shutil.rmtree(moved_dir)
            help_when_missing = subprocess.run(
                [str(custom_out / "Contents" / "MacOS" / "run"), "--help"],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertEqual(json.loads(help_when_missing.stdout)["argv"], ["--help"])

            missing_noninteractive = subprocess.run(
                [str(custom_out / "Contents" / "MacOS" / "run")],
                capture_output=True,
                text=True,
            )
            self.assertEqual(missing_noninteractive.returncode, 1)
            self.assertIn("game data directory not found", missing_noninteractive.stderr)

            if sys.platform == "darwin":
                missing_finder = subprocess.run(
                    ["env", "-i", str(custom_out / "Contents" / "MacOS" / "run"), "-psn_0_54321"],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                self.assertIn("game data directory not found", missing_finder.stderr)
                payload_missing = json.loads(missing_finder.stdout)
                self.assertEqual(payload_missing["argv"][0], "--missing-game-dir")
                self.assertEqual(
                    Path(payload_missing["argv"][1]).resolve(),
                    moved_dir.resolve(),
                )
                self.assertIn("--os", payload_missing["argv"])
                self.assertFalse(any(a.startswith("-psn_") for a in payload_missing["argv"]))
                self.assertEqual(payload_missing["launched_from_finder"], "1")

                # Non-interactive / CI / automation flags must still exit 1 even with -psn_*.
                for override_cmd in (
                    ["env", "-i", "ARTC_NONINTERACTIVE=1", str(custom_out / "Contents" / "MacOS" / "run"), "-psn_0_54321"],
                    ["env", "-i", "CI=1", str(custom_out / "Contents" / "MacOS" / "run"), "-psn_0_54321"],
                    ["env", "-i", str(custom_out / "Contents" / "MacOS" / "run"), "-psn_0_54321", "--frames", "1"],
                ):
                    override_res = subprocess.run(
                        override_cmd,
                        capture_output=True,
                        text=True,
                    )
                    self.assertEqual(override_res.returncode, 1, override_cmd)
                    self.assertIn("game data directory not found", override_res.stderr)

                # Modern macOS LaunchServices sets XPC_SERVICE_NAME=application.* (no -psn_*).
                missing_xpc = subprocess.run(
                    [
                        "env",
                        "-i",
                        "XPC_SERVICE_NAME=application.local.artemis.demo.1234",
                        str(custom_out / "Contents" / "MacOS" / "run"),
                    ],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                payload_xpc = json.loads(missing_xpc.stdout)
                self.assertEqual(payload_xpc["argv"][0], "--missing-game-dir")
                self.assertEqual(payload_xpc["launched_from_finder"], "")

                # Local macOS Terminal has PTY stdin/stderr AND XPC_SERVICE_NAME=0.
                import pty
                import select

                master_fd, slave_fd = pty.openpty()
                try:
                    term_env = {"PATH": "/usr/bin:/bin", "XPC_SERVICE_NAME": "0"}
                    proc = subprocess.Popen(
                        [str(custom_out / "Contents" / "MacOS" / "run")],
                        stdin=slave_fd,
                        stdout=slave_fd,
                        stderr=slave_fd,
                        env=term_env,
                        close_fds=True,
                    )
                    os.close(slave_fd)
                    slave_fd = -1
                    buf = bytearray()
                    while True:
                        ready, _, _ = select.select([master_fd], [], [], 2.0)
                        if not ready:
                            break
                        try:
                            chunk = os.read(master_fd, 4096)
                            if not chunk:
                                break
                            buf.extend(chunk)
                        except OSError:
                            break
                    rc_term = proc.wait(timeout=2.0)
                finally:
                    if slave_fd >= 0:
                        os.close(slave_fd)
                    os.close(master_fd)
                term_text = buf.decode("utf-8", errors="replace")
                self.assertEqual(rc_term, 0, term_text)
                self.assertIn("--missing-game-dir", term_text)

    def test_release_archive_bin_binary_autodiscovery(self) -> None:
        """Extracted release archives keep artemis-mac under bin/ with no build-macos/ or src/."""
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            stage = tmp_path / "artemis-macos-v9.9.9-macos-arm64"
            (stage / "tools").mkdir(parents=True)
            (stage / "bin").mkdir(parents=True)
            shutil.copyfile(TOOLS_DIR / "artemis-pack-macos.py", stage / "tools" / "artemis-pack-macos.py")
            shutil.copyfile(TOOLS_DIR / "pe_icon.py", stage / "tools" / "pe_icon.py")
            stage_bin = self._make_mock_binary(stage / "bin" / "artemis-mac")

            game_dir = tmp_path / "ReleaseArchiveGame"
            game_dir.mkdir()
            (game_dir / "system.ini").write_text(
                "[WINDOWS]\nTITLE=ArchiveDemo\nWIDTH=1280\nHEIGHT=720\n",
                encoding="utf-8",
            )
            out_app = tmp_path / "ArchiveDemo.app"

            res = subprocess.run(
                [
                    sys.executable,
                    str(stage / "tools" / "artemis-pack-macos.py"),
                    str(game_dir),
                    "--output",
                    str(out_app),
                    "--no-sign",
                ],
                capture_output=True,
                text=True,
                env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
            )
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            self.assertIn(str(stage_bin.resolve()), res.stdout)
            bundled_bin = out_app / "Contents" / "MacOS" / "artemis-mac"
            self.assertTrue(bundled_bin.is_file())
            self.assertEqual(bundled_bin.read_bytes(), stage_bin.read_bytes())

            run_out = subprocess.run(
                [str(out_app / "Contents" / "MacOS" / "run")],
                capture_output=True,
                text=True,
                check=True,
            )
            payload = json.loads(run_out.stdout)
            self.assertEqual(Path(payload["argv"][0]).resolve(), game_dir.resolve())

            # build-macos/artemis-mac still takes precedence over bin/artemis-mac when both exist.
            orig_root = packager.REPO_ROOT
            orig_tools = packager.TOOLS_DIR
            try:
                packager.REPO_ROOT = stage
                packager.TOOLS_DIR = stage / "tools"

                found, autobuild = packager.resolve_binary_path(None, None, dry_run=False)
                self.assertEqual(found, stage_bin.resolve())
                self.assertIsNone(autobuild)

                (stage / "build-macos").mkdir()
                build_bin = self._make_mock_binary(stage / "build-macos" / "artemis-mac")
                found2, autobuild2 = packager.resolve_binary_path(None, None, dry_run=False)
                self.assertEqual(found2, build_bin.resolve())
                self.assertIsNone(autobuild2)

                # Removing both binaries in an extracted archive (no CMakeLists.txt) fails cleanly
                # for both real runs and --dry-run (never promising an impossible auto-build).
                build_bin.unlink()
                stage_bin.unlink()
                with self.assertRaises(packager.PackagerError):
                    packager.resolve_binary_path(None, None, dry_run=False)
                with self.assertRaises(packager.PackagerError):
                    packager.resolve_binary_path(None, None, dry_run=True)
            finally:
                packager.REPO_ROOT = orig_root
                packager.TOOLS_DIR = orig_tools

    def test_build_scripts_syntax_and_help(self) -> None:
        for script in ("build-macos.sh", "build-henpri-macos.sh"):
            path = TOOLS_DIR / script
            self.assertTrue(path.is_file())
            chk = subprocess.run(["bash", "-n", str(path)], capture_output=True, text=True)
            self.assertEqual(chk.returncode, 0, chk.stderr)
            hlp = subprocess.run(["bash", str(path), "--help"], capture_output=True, text=True)
            self.assertEqual(hlp.returncode, 0, hlp.stderr)
            self.assertIn("--build-dir", hlp.stdout)
            self.assertIn("--deployment-target", hlp.stdout)
            self.assertIn("--with-cli", hlp.stdout)

        # Validate --deployment-target argument rejection without building.
        for bad_ver in (
            "10.15",
            "012.0",
            "99999999999999999999999.0",
            "abc",
            "12..0",
            ".12",
            "12.0.0.1",
        ):
            res = subprocess.run(
                ["bash", str(TOOLS_DIR / "build-macos.sh"), "--deployment-target", bad_ver],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0, f"expected rejection for {bad_ver}")
            self.assertIn("--deployment-target", res.stderr)
            self.assertNotIn("integer expression expected", res.stderr)

    def test_cjk_only_title_generates_valid_ascii_bundle_id(self) -> None:
        slug = packager.make_bundle_id_slug("テスト作品", "", "", "日本語フォルダ")
        self.assertRegex(slug, r"^[a-z0-9-]+$")
        self.assertTrue(slug.startswith("game-"))

    def test_custom_icon_sources_and_parent_output_dir(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            game_dir = tmp_path / "IconTestGame"
            game_dir.mkdir()
            (game_dir / "system.ini").write_text(
                "[WINDOWS]\nTITLE=CustomIconApp\nWIDTH=1280\nHEIGHT=720\n",
                encoding="utf-8",
            )
            mock_bin = tmp_path / "mock-sh"
            mock_bin.write_text("#!/bin/sh\nprintf '%s\\n' \"$ARTC_APP_NAME|$*\"\n", encoding="utf-8")
            os.chmod(mock_bin, 0o755)

            # Custom .png icon + parent directory --output + explicit --bundle-id
            png_icon = tmp_path / "custom.png"
            png_icon.write_bytes(make_solid_png(128, 128, (20, 200, 140, 255)))
            out_parent = tmp_path / "out_parent"
            out_parent.mkdir()
            rc = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(out_parent),
                    "--bundle-id",
                    "com.example.custom",
                    "--icon",
                    str(png_icon),
                    "--no-sign",
                ]
            )
            self.assertEqual(rc, 0)
            app = out_parent / "CustomIconApp.app"
            self.assertTrue(app.is_dir())
            icns = app / "Contents" / "Resources" / "AppIcon.icns"
            self.assertTrue(icns.is_file())
            self.assertEqual(icns.read_bytes()[:4], b"icns")
            plist_data = plistlib.loads((app / "Contents" / "Info.plist").read_bytes())
            self.assertEqual(plist_data["CFBundleIdentifier"], "com.example.custom")

            # Launch under completely clean env -i (Finder simulation)
            env_res = subprocess.run(
                ["env", "-i", str(app / "Contents" / "MacOS" / "run"), "-psn_0_42"],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("CustomIconApp|", env_res.stdout)
            self.assertNotIn("-psn_", env_res.stdout)

            # Custom .ico and .icns icon sources
            ico_path = tmp_path / "custom.ico"
            ico_path.write_bytes(build_synthetic_ico([(32, 32, 32, make_solid_png(32, 32, (255, 10, 10, 255)))]))
            app_ico = tmp_path / "FromIco.app"
            self.assertEqual(
                packager.main(
                    [str(game_dir), "--binary", str(mock_bin), "--output", str(app_ico), "--icon", str(ico_path), "--no-sign"]
                ),
                0,
            )
            self.assertEqual((app_ico / "Contents" / "Resources" / "AppIcon.icns").read_bytes()[:4], b"icns")

            app_icns = tmp_path / "FromIcns.app"
            self.assertEqual(
                packager.main(
                    [str(game_dir), "--binary", str(mock_bin), "--output", str(app_icns), "--icon", str(icns), "--no-sign"]
                ),
                0,
            )
            self.assertEqual((app_icns / "Contents" / "Resources" / "AppIcon.icns").read_bytes(), icns.read_bytes())

    @unittest.skipUnless(
        sys.platform == "darwin"
        and shutil.which("clang")
        and shutil.which("otool")
        and shutil.which("install_name_tool")
        and shutil.which("codesign"),
        "macOS Mach-O relocation & codesign test",
    )
    def test_macho_bundle_libs_and_codesign_macos(self) -> None:
        """Synthesize a 2-level dylib chain, bundle with --bundle-libs, delete originals, and run."""
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            lib_dir = tmp_path / "external_libs"
            lib_dir.mkdir()
            game_dir = tmp_path / "SynthMachoGame"
            game_dir.mkdir()
            (game_dir / "system.ini").write_text(
                "[WINDOWS]\nTITLE=MachoRelocTest\nWIDTH=1280\nHEIGHT=720\n",
                encoding="utf-8",
            )

            # Build libleaf.dylib (13.5) -> libmid.dylib (12.3) -> fake_artemis (12.0)
            # to verify both dylib relocation AND dynamic LSMinimumSystemVersion = max(12.0, 12.3, 13.5) = 13.5.
            leaf_c = tmp_path / "leaf.c"
            leaf_c.write_text("int leaf_val(void) { return 40; }\n", encoding="utf-8")
            leaf_dylib = lib_dir / "libleaf.1.dylib"
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=13.5",
                    "-dynamiclib",
                    "-install_name",
                    "@rpath/libleaf.1.dylib",
                    str(leaf_c),
                    "-o",
                    str(leaf_dylib),
                ],
                check=True,
            )

            mid_c = tmp_path / "mid.c"
            mid_c.write_text(
                "extern int leaf_val(void);\nint mid_val(void) { return leaf_val() + 2; }\n",
                encoding="utf-8",
            )
            mid_dylib = lib_dir / "libmid.1.dylib"
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=12.3",
                    "-dynamiclib",
                    "-install_name",
                    str(mid_dylib),
                    f"-Wl,-rpath,{lib_dir}",
                    str(mid_c),
                    str(leaf_dylib),
                    "-o",
                    str(mid_dylib),
                ],
                check=True,
            )

            main_c = tmp_path / "main.c"
            main_c.write_text(
                "#include <stdio.h>\n"
                "extern int mid_val(void);\n"
                "int main(int argc, char **argv) {\n"
                '    printf("RELOC_OK=%d argc=%d\\n", mid_val(), argc);\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            fake_exe = tmp_path / "fake_artemis"
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=12.0",
                    str(main_c),
                    str(mid_dylib),
                    f"-Wl,-rpath,{lib_dir}",
                    "-o",
                    str(fake_exe),
                ],
                check=True,
            )

            # Lightweight plan (no --bundle-libs) sees only fake_exe (12.0).
            light_app = tmp_path / "MachoLight.app"
            rc_light = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(fake_exe),
                    "--output",
                    str(light_app),
                    "--no-sign",
                ]
            )
            self.assertEqual(rc_light, 0)
            light_plist = plistlib.loads((light_app / "Contents" / "Info.plist").read_bytes())
            self.assertEqual(light_plist["LSMinimumSystemVersion"], "12.0")

            # Bundled libs plan sees libleaf.1.dylib (13.5) and raises LSMinimumSystemVersion to 13.5.
            out_app = tmp_path / "MachoRelocTest.app"
            rc = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(fake_exe),
                    "--output",
                    str(out_app),
                    "--bundle-libs",
                ]
            )
            self.assertEqual(rc, 0)

            bundled_plist = plistlib.loads((out_app / "Contents" / "Info.plist").read_bytes())
            self.assertEqual(bundled_plist["LSMinimumSystemVersion"], "13.5")

            fw = out_app / "Contents" / "Frameworks"
            self.assertTrue((fw / "libmid.1.dylib").is_file())
            self.assertTrue((fw / "libleaf.1.dylib").is_file())

            # Delete original external_libs completely so runtime MUST use Contents/Frameworks/!
            shutil.rmtree(lib_dir)

            verify = subprocess.run(
                ["codesign", "--verify", "--deep", "--strict", str(out_app)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(verify.returncode, 0, verify.stderr)

            run_res = subprocess.run(
                ["env", "-i", str(out_app / "Contents" / "MacOS" / "run"), "-psn_0_777"],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("RELOC_OK=42", run_res.stdout)

    @unittest.skipUnless(
        sys.platform == "darwin"
        and shutil.which("clang")
        and shutil.which("otool")
        and shutil.which("install_name_tool")
        and shutil.which("codesign"),
        "macOS standalone archive & auto-bundle guard test",
    )
    def test_bundle_standalone_and_auto_bundle_guard_macos(self) -> None:
        """Test --bundle-standalone on a multi-binary stage and packager auto-bundle guard."""
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            ext_lib_dir = tmp_path / "external_deps"
            ext_lib_dir.mkdir()

            # Build 2-level dylib chain with deliberate /opt/homebrew and /usr/local
            # LC_RPATH entries (including a duplicate rpath) so we prove every
            # Homebrew/usr/local reference is stripped from both otool -L and otool -l.
            leaf_c = tmp_path / "leaf.c"
            leaf_c.write_text("int leaf_val(void) { return 40; }\n", encoding="utf-8")
            leaf_dylib = ext_lib_dir / "libleaf.1.dylib"
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=13.5",
                    "-dynamiclib",
                    "-install_name",
                    "@rpath/libleaf.1.dylib",
                    "-Wl,-rpath,/opt/homebrew/lib",
                    "-Wl,-rpath,/usr/local/lib",
                    str(leaf_c),
                    "-o",
                    str(leaf_dylib),
                ],
                check=True,
            )

            mid_c = tmp_path / "mid.c"
            mid_c.write_text(
                "extern int leaf_val(void);\nint mid_val(void) { return leaf_val() + 2; }\n",
                encoding="utf-8",
            )
            mid_dylib = ext_lib_dir / "libmid.1.dylib"
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=12.3",
                    "-dynamiclib",
                    "-install_name",
                    str(mid_dylib),
                    f"-Wl,-rpath,{ext_lib_dir}",
                    "-Wl,-rpath,/opt/homebrew/opt/ffmpeg/lib",
                    "-Wl,-rpath,/opt/homebrew/opt/ffmpeg/lib",
                    str(mid_c),
                    str(leaf_dylib),
                    "-o",
                    str(mid_dylib),
                ],
                check=True,
            )

            main_c = tmp_path / "main.c"
            main_c.write_text(
                "#include <stdio.h>\n"
                "extern int mid_val(void);\n"
                "int main(int argc, char **argv) {\n"
                '    printf("STANDALONE_OK=%d argc=%d\\n", mid_val(), argc);\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            cli_c = tmp_path / "cli.c"
            cli_c.write_text(
                "#include <stdio.h>\n"
                "extern int mid_val(void);\n"
                "int main(void) {\n"
                '    printf("ARTC_OK=%d\\n", mid_val());\n'
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )

            stage = tmp_path / "artemis-macos-v3.0.0-macos-arm64"
            (stage / "bin").mkdir(parents=True)
            (stage / "tools").mkdir(parents=True)
            shutil.copyfile(
                TOOLS_DIR / "artemis-pack-macos.py",
                stage / "tools" / "artemis-pack-macos.py",
            )
            shutil.copyfile(TOOLS_DIR / "pe_icon.py", stage / "tools" / "pe_icon.py")

            stage_artemis = stage / "bin" / "artemis-mac"
            stage_artc = stage / "bin" / "artc"
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=12.0",
                    str(main_c),
                    str(mid_dylib),
                    f"-Wl,-rpath,{ext_lib_dir}",
                    "-Wl,-rpath,/opt/homebrew/lib",
                    "-Wl,-rpath,/usr/local/lib",
                    "-o",
                    str(stage_artemis),
                ],
                check=True,
            )
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=12.0",
                    str(cli_c),
                    str(mid_dylib),
                    f"-Wl,-rpath,{ext_lib_dir}",
                    "-Wl,-rpath,/opt/homebrew/lib",
                    "-o",
                    str(stage_artc),
                ],
                check=True,
            )

            # Precondition: staged binary indeed contains Homebrew/usr/local LC_RPATHs.
            pre_otool = subprocess.run(
                ["otool", "-l", str(stage_artemis)],
                capture_output=True,
                text=True,
                check=True,
            ).stdout
            self.assertIn("/opt/homebrew/lib", pre_otool)
            self.assertIn("/usr/local/lib", pre_otool)

            # 1. Run --bundle-standalone on the stage directory.
            rc = packager.main(["--bundle-standalone", str(stage)])
            self.assertEqual(rc, 0)

            stage_lib = stage / "lib"
            self.assertTrue((stage_lib / "libmid.1.dylib").is_file())
            self.assertTrue((stage_lib / "libleaf.1.dylib").is_file())

            # Verify EVERY Mach-O in the staged archive has ZERO /opt/homebrew or
            # /usr/local references in both otool -L and otool -l, correct load
            # commands, and passes codesign --verify --strict.
            stage_machos = [
                stage_artemis,
                stage_artc,
                stage_lib / "libmid.1.dylib",
                stage_lib / "libleaf.1.dylib",
            ]
            for macho in stage_machos:
                otool_L = subprocess.run(
                    ["otool", "-L", str(macho)],
                    capture_output=True,
                    text=True,
                    check=True,
                ).stdout
                otool_l = subprocess.run(
                    ["otool", "-l", str(macho)],
                    capture_output=True,
                    text=True,
                    check=True,
                ).stdout
                for bad in ("/opt/homebrew", "/usr/local", str(ext_lib_dir)):
                    self.assertNotIn(bad, otool_L, f"{macho.name} otool -L leaked {bad}")
                    self.assertNotIn(bad, otool_l, f"{macho.name} otool -l leaked {bad}")

                cs = subprocess.run(
                    ["codesign", "--verify", "--strict", str(macho)],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(cs.returncode, 0, f"{macho.name}: {cs.stderr}")

            # Check exact rewritten load commands.
            self.assertIn(
                "@executable_path/../lib/libmid.1.dylib",
                packager._otool_linked_libs(stage_artemis),
            )
            self.assertIn(
                "@executable_path/../lib/libmid.1.dylib",
                packager._otool_linked_libs(stage_artc),
            )
            mid_info = packager.parse_macho_load_commands(stage_lib / "libmid.1.dylib")
            self.assertEqual(mid_info.install_id, "@loader_path/libmid.1.dylib")
            self.assertIn("@loader_path/libleaf.1.dylib", [d for d, _ in mid_info.deps])
            self.assertEqual(mid_info.rpaths, [])
            leaf_info = packager.parse_macho_load_commands(stage_lib / "libleaf.1.dylib")
            self.assertEqual(leaf_info.install_id, "@loader_path/libleaf.1.dylib")
            self.assertEqual(leaf_info.rpaths, [])

            # Delete original external_deps completely and verify staged binaries run!
            shutil.rmtree(ext_lib_dir)
            self.assertIn(
                "STANDALONE_OK=42",
                subprocess.run(
                    [str(stage_artemis)], capture_output=True, text=True, check=True
                ).stdout,
            )
            self.assertIn(
                "ARTC_OK=42",
                subprocess.run(
                    [str(stage_artc)], capture_output=True, text=True, check=True
                ).stdout,
            )

            # 2. Pass standalone bin/artemis-mac into packager WITHOUT --bundle-libs:
            #    anti-dangling guard MUST automatically trigger Contents/Frameworks/
            #    bundling, update LSMinimumSystemVersion from transitive dylibs,
            #    and pass codesign --verify --deep --strict.
            game_dir = tmp_path / "StandalonePackGame"
            game_dir.mkdir()
            (game_dir / "system.ini").write_text(
                "[WINDOWS]\nTITLE=AutoBundleGuard\nWIDTH=1280\nHEIGHT=720\n",
                encoding="utf-8",
            )
            out_app = tmp_path / "AutoBundleGuard.app"
            rc_pack = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(stage_artemis),
                    "--output",
                    str(out_app),
                ]
            )
            self.assertEqual(rc_pack, 0)

            fw = out_app / "Contents" / "Frameworks"
            self.assertTrue((fw / "libmid.1.dylib").is_file())
            self.assertTrue((fw / "libleaf.1.dylib").is_file())

            plist_data = plistlib.loads((out_app / "Contents" / "Info.plist").read_bytes())
            self.assertEqual(plist_data["LSMinimumSystemVersion"], "13.5")

            bundled_exe = out_app / "Contents" / "MacOS" / "artemis-mac"
            exe_libs = packager._otool_linked_libs(bundled_exe)
            self.assertIn("@executable_path/../Frameworks/libmid.1.dylib", exe_libs)
            self.assertFalse(any("../lib/" in lib for lib in exe_libs), exe_libs)

            verify_app = subprocess.run(
                ["codesign", "--verify", "--deep", "--strict", str(out_app)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(verify_app.returncode, 0, verify_app.stderr)

            # Also test auto-discovery from extracted standalone archive (NO --binary, NO --bundle-libs).
            out_app2 = tmp_path / "AutoDiscoverStandalone.app"
            sub_res = subprocess.run(
                [
                    sys.executable,
                    str(stage / "tools" / "artemis-pack-macos.py"),
                    str(game_dir),
                    "--output",
                    str(out_app2),
                ],
                capture_output=True,
                text=True,
                env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
            )
            self.assertEqual(sub_res.returncode, 0, sub_res.stderr + sub_res.stdout)
            self.assertIn("auto-enabled", sub_res.stdout)
            self.assertTrue((out_app2 / "Contents" / "Frameworks" / "libleaf.1.dylib").is_file())

            # Also test a binary with direct @loader_path/ dependency without --bundle-libs.
            loader_dir = tmp_path / "loader_rel"
            loader_dir.mkdir()
            shutil.copyfile(stage_lib / "libleaf.1.dylib", loader_dir / "libleaf.1.dylib")
            loader_c = tmp_path / "loader_main.c"
            loader_c.write_text(
                "#include <stdio.h>\n"
                "extern int leaf_val(void);\n"
                'int main(void) { printf("LOADER_OK=%d\\n", leaf_val()); return 0; }\n',
                encoding="utf-8",
            )
            loader_exe = loader_dir / "artemis-mac"
            subprocess.run(
                [
                    "clang",
                    "-mmacosx-version-min=12.0",
                    str(loader_c),
                    str(loader_dir / "libleaf.1.dylib"),
                    "-o",
                    str(loader_exe),
                ],
                check=True,
            )
            out_app3 = tmp_path / "LoaderRelGuard.app"
            self.assertEqual(
                packager.main(
                    [str(game_dir), "--binary", str(loader_exe), "--output", str(out_app3)]
                ),
                0,
            )
            self.assertTrue((out_app3 / "Contents" / "Frameworks" / "libleaf.1.dylib").is_file())

            # Delete the ENTIRE stage and loader_dir so bundled .apps MUST be 100% self-contained!
            shutil.rmtree(stage)
            shutil.rmtree(loader_dir)

            for app_bundle, expect_str in (
                (out_app, "STANDALONE_OK=42"),
                (out_app2, "STANDALONE_OK=42"),
                (out_app3, "LOADER_OK=40"),
            ):
                cs_app = subprocess.run(
                    ["codesign", "--verify", "--deep", "--strict", str(app_bundle)],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(cs_app.returncode, 0, cs_app.stderr)
                run_app = subprocess.run(
                    ["env", "-i", str(app_bundle / "Contents" / "MacOS" / "run"), "-psn_0_888"],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                self.assertIn(expect_str, run_app.stdout)


class TestRelativeDylibGuardCrossPlatform(unittest.TestCase):
    """Cross-platform unit tests for anti-dangling guard detection logic."""

    def test_relative_dylib_detection(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_macho = Path(tmp) / "artemis-mac"
            fake_macho.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 16)

            orig_parse = packager.parse_macho_load_commands
            orig_which = packager.shutil.which
            try:
                packager.shutil.which = (
                    lambda name: "/usr/bin/otool" if name == "otool" else orig_which(name)
                )

                # Absolute Homebrew dep -> lightweight mode stays disabled.
                packager.parse_macho_load_commands = lambda _p: packager.MachOInfo(
                    deps=[
                        ("/usr/lib/libSystem.B.dylib", False),
                        ("/opt/homebrew/opt/ffmpeg/lib/libavcodec.61.dylib", False),
                    ],
                    rpaths=["/opt/homebrew/lib"],
                )
                self.assertEqual(packager.binary_has_relative_dylib_deps(fake_macho), [])

                # @executable_path/../lib/ dep -> triggers auto-bundle guard.
                packager.parse_macho_load_commands = lambda _p: packager.MachOInfo(
                    deps=[
                        ("/usr/lib/libSystem.B.dylib", False),
                        ("@executable_path/../lib/libavcodec.61.dylib", False),
                    ],
                    rpaths=[],
                )
                self.assertEqual(
                    packager.binary_has_relative_dylib_deps(fake_macho),
                    ["@executable_path/../lib/libavcodec.61.dylib"],
                )

                # @loader_path/ dep -> triggers auto-bundle guard.
                packager.parse_macho_load_commands = lambda _p: packager.MachOInfo(
                    deps=[
                        ("/usr/lib/libSystem.B.dylib", False),
                        ("@loader_path/libfoo.dylib", False),
                    ],
                    rpaths=[],
                )
                self.assertEqual(
                    packager.binary_has_relative_dylib_deps(fake_macho),
                    ["@loader_path/libfoo.dylib"],
                )

                # @rpath/ with relative LC_RPATH -> triggers auto-bundle guard.
                packager.parse_macho_load_commands = lambda _p: packager.MachOInfo(
                    deps=[("@rpath/libfoo.dylib", False)],
                    rpaths=["@executable_path/../lib"],
                )
                self.assertEqual(
                    packager.binary_has_relative_dylib_deps(fake_macho),
                    ["@rpath/libfoo.dylib"],
                )
            finally:
                packager.parse_macho_load_commands = orig_parse
                packager.shutil.which = orig_which


class TestMachOMinVersionParsing(unittest.TestCase):
    def test_lc_build_version_ignores_tool_version(self) -> None:
        sample = """\
Load command 9
      cmd LC_BUILD_VERSION
  cmdsize 32
 platform 1
    minos 13.5
      sdk 15.2
   ntools 1
     tool 3
  version 27200.0
"""
        info = packager.parse_macho_load_commands_text(sample)
        self.assertEqual(info.min_macos_version, "13.5")

    def test_lc_version_min_macosx_and_non_macos_platform(self) -> None:
        legacy = """\
Load command 8
      cmd LC_VERSION_MIN_MACOSX
  cmdsize 16
  version 11.4
      sdk 12.1
"""
        self.assertEqual(
            packager.parse_macho_load_commands_text(legacy).min_macos_version,
            "11.4",
        )

        # Non-macOS platform (e.g. platform 2 = iOS) must not be parsed as macOS minos.
        ios_sample = """\
Load command 9
      cmd LC_BUILD_VERSION
  cmdsize 24
 platform 2
    minos 17.0
      sdk 17.0
"""
        self.assertIsNone(packager.parse_macho_load_commands_text(ios_sample).min_macos_version)

    def test_semantic_version_ordering_and_floor(self) -> None:
        self.assertGreater(
            packager.parse_macos_version("12.10"),
            packager.parse_macos_version("12.2"),
        )
        self.assertGreater(
            packager.parse_macos_version("14.0"),
            packager.parse_macos_version("9.0"),
        )
        self.assertEqual(packager.format_macos_version((12, 0, 0)), "12.0")
        self.assertEqual(packager.format_macos_version((13, 5, 1)), "13.5.1")

        # Synthetic multi-Mach-O aggregation using mocked otool parsing (runs on all OSes).
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)
            a = p / "a.bin"
            b = p / "b.dylib"
            c = p / "c.dylib"
            for f in (a, b, c):
                f.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 16)

            fake_versions = {
                a: packager.MachOInfo(min_macos_version="10.15"),
                b: packager.MachOInfo(min_macos_version="10.14"),
            }
            orig_parse = packager.parse_macho_load_commands
            orig_which = packager.shutil.which
            try:
                packager.shutil.which = lambda name: "/usr/bin/otool" if name == "otool" else orig_which(name)
                packager.parse_macho_load_commands = lambda path: fake_versions[path]
                ver, src = packager.compute_min_macos_version([a, b])
                self.assertEqual(ver, "11.0")
                self.assertIsNone(src)

                fake_versions[a] = packager.MachOInfo(min_macos_version="12.2")
                fake_versions[b] = packager.MachOInfo(min_macos_version="12.10")
                fake_versions[c] = packager.MachOInfo(min_macos_version="12.3.1")
                ver2, src2 = packager.compute_min_macos_version([a, b, c])
                self.assertEqual(ver2, "12.10")
                self.assertEqual(src2, b)
            finally:
                packager.parse_macho_load_commands = orig_parse
                packager.shutil.which = orig_which

    def test_minimal_ffmpeg_builder_cli_and_stamp_cache(self) -> None:
        script = TOOLS_DIR / "build-minimal-ffmpeg-macos.sh"
        self.assertTrue(script.is_file())
        hlp = subprocess.run(
            ["bash", str(script), "--help"],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn("--deployment-target", hlp.stdout)
        self.assertIn("--prefix", hlp.stdout)

        for bad_ver in ("10.15", "012.0", "abc", "12..0", "12.0.0.1"):
            bad = subprocess.run(
                ["bash", str(script), "--deployment-target", bad_ver],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(bad.returncode, 0, f"expected rejection for {bad_ver}")
            self.assertIn("--deployment-target", bad.stderr)

        # Verify build-macos.sh exposes --ffmpeg-prefix in --help and rejects missing prefixes.
        bm_help = subprocess.run(
            ["bash", str(TOOLS_DIR / "build-macos.sh"), "--help"],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn("--ffmpeg-prefix", bm_help.stdout)

        if sys.platform == "darwin" and os.uname().machine == "arm64":
            with tempfile.TemporaryDirectory() as tmp:
                p = Path(tmp)
                missing = subprocess.run(
                    ["bash", str(TOOLS_DIR / "build-macos.sh"), "--ffmpeg-prefix", str(p / "nope")],
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(missing.returncode, 0)
                self.assertIn("--ffmpeg-prefix", missing.stderr)

                # Valid stamp + synthetic headers/libs short-circuits cleanly without network access.
                prefix = p / "ff-cache"
                (prefix / "include" / "libavformat").mkdir(parents=True)
                (prefix / "lib").mkdir(parents=True)
                (prefix / "include" / "libavformat" / "avformat.h").write_text("/* stub */\n")
                for lib in ("avformat", "avcodec", "avutil", "swresample", "swscale"):
                    (prefix / "lib" / f"lib{lib}.dylib").write_bytes(b"\xcf\xfa\xed\xfe")
                (prefix / ".artemis-ffmpeg-stamp").write_text(
                    "ffmpeg=7.1.1;arch=arm64;deploy=12.0;profile=lgpl-artemis-v1\n"
                )
                cached = subprocess.run(
                    ["bash", str(script), "--prefix", str(prefix), "--deployment-target", "12.0"],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                self.assertIn("already up to date", cached.stdout)


class TestDxbcOfflineTranspilation(unittest.TestCase):
    """Cross-platform synthetic unit tests for --transpile-dxbc offline DXBC->GLSL."""

    @staticmethod
    def _make_dxbc_blob(tag: bytes) -> bytes:
        # Synthetic clean-room DXBC header (magic + dummy checksum + payload tag).
        return b"DXBC" + b"\x00" * 28 + tag

    @staticmethod
    def _make_mock_vkd3d_shader(path: Path, *, fail_on_tag: bytes | None = None) -> Path:
        fail_repr = repr(fail_on_tag)
        path.write_text(
            "#!/usr/bin/env python3\n"
            "import sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "target = None\n"
            "out_path = None\n"
            "in_path = None\n"
            "i = 0\n"
            "while i < len(args):\n"
            "    a = args[i]\n"
            "    if a in ('--target', '-b', '-t') and i + 1 < len(args):\n"
            "        target = args[i + 1]\n"
            "        i += 2\n"
            "    elif a.startswith('--target='):\n"
            "        target = a.split('=', 1)[1]\n"
            "        i += 1\n"
            "    elif a in ('-o', '--output') and i + 1 < len(args):\n"
            "        out_path = args[i + 1]\n"
            "        i += 2\n"
            "    elif a.startswith('--output='):\n"
            "        out_path = a.split('=', 1)[1]\n"
            "        i += 1\n"
            "    else:\n"
            "        in_path = a\n"
            "        i += 1\n"
            "if target != 'glsl' or not out_path or not in_path:\n"
            "    sys.stderr.write(f'bad args: {args!r}\\n')\n"
            "    sys.exit(2)\n"
            "raw = Path(in_path).read_bytes()\n"
            "if not raw.startswith(b'DXBC'):\n"
            "    sys.stderr.write('input is not DXBC\\n')\n"
            "    sys.exit(3)\n"
            f"fail_tag = {fail_repr}\n"
            "if fail_tag is not None and fail_tag in raw:\n"
            "    sys.stderr.write('mock vkd3d-shader simulated compile error\\n')\n"
            "    sys.exit(1)\n"
            "tag_txt = raw[32:].decode('ascii', errors='replace')\n"
            "glsl = (\n"
            "    '#version 410 core\\n'\n"
            "    f'// transpiled-tag: {tag_txt}\\n'\n"
            "    'layout(location = 0) out vec4 artc_frag_color;\\n'\n"
            "    'void main() { artc_frag_color = vec4(1.0); }\\n'\n"
            ")\n"
            "Path(out_path).write_text(glsl, encoding='utf-8')\n",
            encoding="utf-8",
        )
        os.chmod(path, 0o755)
        return path

    @staticmethod
    def _make_mock_runtime(path: Path) -> Path:
        path.write_text(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "print(json.dumps({\n"
            "    'argv': sys.argv[1:],\n"
            "    'shader_override_dir': os.environ.get('ARTC_SHADER_OVERRIDE_DIR', ''),\n"
            "}))\n",
            encoding="utf-8",
        )
        os.chmod(path, 0o755)
        return path

    def _build_synthetic_dxbc_game(self, game_dir: Path) -> tuple[Path, Path]:
        ini = b"[WINDOWS]\nTITLE=DxbcTestGame\nWIDTH=1280\nHEIGHT=720\n"
        hlsl_src = b"Texture2D t0; SamplerState s0; float4 ps(float2 uv : TEXCOORD0) : SV_Target { return t0.Sample(s0, uv); }\n"
        glsl_src = b"precision highp float; void main() { gl_FragColor = vec4(1.0); }\n"

        base_pfs = game_dir / "root.pfs"
        base_pfs.write_bytes(
            build_synthetic_pf_pack(
                {
                    "system.ini": ini,
                    # 1. Standalone DXBC in PF8 -> MUST be transpiled
                    "system/shader/pc/standalone.cso": self._make_dxbc_blob(b"STANDALONE_CSO"),
                    # 2. DXBC with same-dir .hlsl source fallback -> MUST be skipped
                    "system/shader/pc/with_hlsl.cso": self._make_dxbc_blob(b"SKIP_SAME_HLSL"),
                    "system/shader/pc/with_hlsl.hlsl": hlsl_src,
                    # 3. dx11/ DXBC with parent-dir .hlsl fallback -> MUST be skipped
                    "system/shader/pc/dx11/parent_fb.cso": self._make_dxbc_blob(b"SKIP_PARENT_HLSL"),
                    "system/shader/pc/parent_fb.hlsl": hlsl_src,
                    # 4. DXBC in PF8 overridden by loose .glsl fallback -> MUST be skipped
                    "system/shader/pc/loose_fb.cso": self._make_dxbc_blob(b"SKIP_LOOSE_GLSL"),
                    # 5. Same-dir stem collision between two standalone DXBC files -> disambiguated
                    "system/shader/pc/collide.cso": self._make_dxbc_blob(b"COLLIDE_CSO"),
                    "system/shader/pc/collide.psh": self._make_dxbc_blob(b"COLLIDE_PSH"),
                },
                version="8",
            )
        )
        patch_pfs = game_dir / "root.pfs.010"
        patch_pfs.write_bytes(
            build_synthetic_pf_pack(
                {
                    # 6. Standalone DXBC introduced in patch volume (non-.cso extension with DXBC magic)
                    "system/shader/pc/patched_fx.psh": self._make_dxbc_blob(b"PATCHED_PSH"),
                },
                version="6",
            )
        )

        # Loose .glsl fallback on disk for loose_fb.cso + loose standalone DXBC
        loose_dir = game_dir / "system" / "shader" / "pc"
        loose_dir.mkdir(parents=True)
        (loose_dir / "loose_fb.glsl").write_bytes(glsl_src)
        (loose_dir / "loose_only.cso").write_bytes(self._make_dxbc_blob(b"LOOSE_CSO"))
        return base_pfs, patch_pfs

    def test_dxbc_discovery_fallback_skip_and_collision(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pack_dxbc_disc_") as tmp:
            game_dir = Path(tmp) / "Game"
            game_dir.mkdir()
            self._build_synthetic_dxbc_game(game_dir)

            disc = packager.discover_game(game_dir)
            dxbc = packager.discover_dxbc_shaders(disc)

            by_vfs = {c.vfs_path: c for c in dxbc.candidates}
            self.assertEqual(
                set(by_vfs.keys()),
                {
                    "system/shader/pc/standalone.cso",
                    "system/shader/pc/patched_fx.psh",
                    "system/shader/pc/loose_only.cso",
                    "system/shader/pc/collide.cso",
                    "system/shader/pc/collide.psh",
                },
            )
            self.assertEqual(
                by_vfs["system/shader/pc/standalone.cso"].output_rel_path,
                "system/shader/pc/standalone.glsl",
            )
            self.assertEqual(
                by_vfs["system/shader/pc/patched_fx.psh"].output_rel_path,
                "system/shader/pc/patched_fx.glsl",
            )
            self.assertEqual(
                by_vfs["system/shader/pc/loose_only.cso"].output_rel_path,
                "system/shader/pc/loose_only.glsl",
            )
            # Same-dir stem collision disambiguates via `<vfs_path>.glsl`
            self.assertEqual(
                by_vfs["system/shader/pc/collide.cso"].output_rel_path,
                "system/shader/pc/collide.cso.glsl",
            )
            self.assertEqual(
                by_vfs["system/shader/pc/collide.psh"].output_rel_path,
                "system/shader/pc/collide.psh.glsl",
            )

            skipped_map = dict(dxbc.skipped_with_fallback)
            self.assertEqual(
                skipped_map,
                {
                    "system/shader/pc/with_hlsl.cso": "system/shader/pc/with_hlsl.hlsl",
                    "system/shader/pc/dx11/parent_fb.cso": "system/shader/pc/parent_fb.hlsl",
                    "system/shader/pc/loose_fb.cso": "system/shader/pc/loose_fb.glsl",
                },
            )

    def test_transpile_dxbc_end_to_end_and_pfs_untouched(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pack_dxbc_e2e_") as tmp:
            tmp_path = Path(tmp)
            game_dir = tmp_path / "Game"
            game_dir.mkdir()
            base_pfs, patch_pfs = self._build_synthetic_dxbc_game(game_dir)

            base_sha_before = hashlib.sha256(base_pfs.read_bytes()).hexdigest()
            patch_sha_before = hashlib.sha256(patch_pfs.read_bytes()).hexdigest()

            mock_bin = self._make_mock_runtime(tmp_path / "mock-artemis-mac")
            mock_tool_dir = tmp_path / "mock_tools"
            mock_tool_dir.mkdir()
            mock_vkd3d = self._make_mock_vkd3d_shader(mock_tool_dir / "vkd3d-shader")

            # 1. Dry-run finds tool on PATH and reports planned transpilation without writing .app.
            dry_app = tmp_path / "DryDxbc.app"
            dry_env = {
                **os.environ,
                "PATH": f"{mock_tool_dir}{os.pathsep}{os.environ.get('PATH', '')}",
                "PYTHONDONTWRITEBYTECODE": "1",
            }
            dry_env.pop("ARTC_VKD3D_SHADER", None)
            dry_res = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "artemis-pack-macos.py"),
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(dry_app),
                    "--transpile-dxbc",
                    "--no-sign",
                    "--dry-run",
                ],
                capture_output=True,
                text=True,
                env=dry_env,
            )
            self.assertEqual(dry_res.returncode, 0, dry_res.stderr + dry_res.stdout)
            self.assertIn("5 to transpile", dry_res.stdout)
            self.assertIn("skipped 3 with source fallback", dry_res.stdout)
            self.assertFalse(dry_app.exists())

            # 2. Full pack with --transpile-dxbc (using PATH discovery for vkd3d-shader).
            out_app = tmp_path / "Transpiled.app"
            pack_res = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "artemis-pack-macos.py"),
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(out_app),
                    "--transpile-dxbc",
                    "--no-sign",
                ],
                capture_output=True,
                text=True,
                env=dry_env,
            )
            self.assertEqual(pack_res.returncode, 0, pack_res.stderr + pack_res.stdout)
            self.assertIn("transpiled 5 DXBC shader(s)", pack_res.stdout)

            # Verify every expected transpiled GLSL exists in Contents/Resources/shaders/.
            shaders_root = out_app / "Contents" / "Resources" / "shaders"
            expected_outputs = {
                "system/shader/pc/standalone.glsl": "STANDALONE_CSO",
                "system/shader/pc/patched_fx.glsl": "PATCHED_PSH",
                "system/shader/pc/loose_only.glsl": "LOOSE_CSO",
                "system/shader/pc/collide.cso.glsl": "COLLIDE_CSO",
                "system/shader/pc/collide.psh.glsl": "COLLIDE_PSH",
            }
            for rel, tag in expected_outputs.items():
                out_file = shaders_root / rel
                self.assertTrue(out_file.is_file(), f"missing {out_file}")
                content = out_file.read_text(encoding="utf-8")
                self.assertIn("#version 410 core", content)
                self.assertIn(f"transpiled-tag: {tag}", content)

            # Verify shaders with source fallbacks were NOT transpiled.
            for skipped_rel in (
                "system/shader/pc/with_hlsl.glsl",
                "system/shader/pc/dx11/parent_fb.glsl",
                "system/shader/pc/loose_fb.glsl",
            ):
                self.assertFalse((shaders_root / skipped_rel).exists(), skipped_rel)

            # Verify original .pfs archives are bit-for-bit untouched!
            self.assertEqual(hashlib.sha256(base_pfs.read_bytes()).hexdigest(), base_sha_before)
            self.assertEqual(hashlib.sha256(patch_pfs.read_bytes()).hexdigest(), patch_sha_before)

            # Verify launcher exports ARTC_SHADER_OVERRIDE_DIR pointing to Contents/Resources/shaders
            # and respects an explicit caller ARTC_SHADER_OVERRIDE_DIR override.
            run_script = out_app / "Contents" / "MacOS" / "run"
            chk = subprocess.run(["bash", "-n", str(run_script)], capture_output=True, text=True)
            self.assertEqual(chk.returncode, 0, chk.stderr)

            run_out = subprocess.run(
                [str(run_script)],
                capture_output=True,
                text=True,
                check=True,
                env={k: v for k, v in os.environ.items() if k != "ARTC_SHADER_OVERRIDE_DIR"},
            )
            payload = json.loads(run_out.stdout)
            self.assertEqual(Path(payload["shader_override_dir"]).resolve(), shaders_root.resolve())

            custom_override = str(tmp_path / "custom-shaders")
            run_override = subprocess.run(
                [str(run_script)],
                capture_output=True,
                text=True,
                check=True,
                env={**os.environ, "ARTC_SHADER_OVERRIDE_DIR": custom_override},
            )
            self.assertEqual(json.loads(run_override.stdout)["shader_override_dir"], custom_override)

            # 3. Without --transpile-dxbc, Contents/Resources/shaders is absent and env var is unset.
            plain_app = tmp_path / "Plain.app"
            rc_plain = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(plain_app),
                    "--no-sign",
                ]
            )
            self.assertEqual(rc_plain, 0)
            self.assertFalse((plain_app / "Contents" / "Resources" / "shaders").exists())
            plain_out = subprocess.run(
                [str(plain_app / "Contents" / "MacOS" / "run")],
                capture_output=True,
                text=True,
                check=True,
                env={k: v for k, v in os.environ.items() if k != "ARTC_SHADER_OVERRIDE_DIR"},
            )
            self.assertEqual(json.loads(plain_out.stdout)["shader_override_dir"], "")

            # 4. Explicit --vkd3d-shader option works even without tool on PATH.
            explicit_app = tmp_path / "ExplicitTool.app"
            rc_explicit = packager.main(
                [
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(explicit_app),
                    "--transpile-dxbc",
                    "--vkd3d-shader",
                    str(mock_vkd3d),
                    "--no-sign",
                ]
            )
            self.assertEqual(rc_explicit, 0)
            self.assertTrue(
                (explicit_app / "Contents" / "Resources" / "shaders" / "system/shader/pc/standalone.glsl").is_file()
            )

    def test_transpile_dxbc_missing_vkd3d_shader_error_and_hint(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pack_dxbc_missing_") as tmp:
            tmp_path = Path(tmp)
            game_dir = tmp_path / "Game"
            game_dir.mkdir()
            self._build_synthetic_dxbc_game(game_dir)
            mock_bin = self._make_mock_runtime(tmp_path / "mock-artemis-mac")
            out_app = tmp_path / "ShouldNotExist.app"

            # Empty PATH + no ARTC_VKD3D_SHADER ensures vkd3d-shader cannot be found.
            empty_env = {"PATH": "", "PYTHONDONTWRITEBYTECODE": "1"}
            res = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "artemis-pack-macos.py"),
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(out_app),
                    "--transpile-dxbc",
                    "--no-sign",
                ],
                capture_output=True,
                text=True,
                env=empty_env,
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("vkd3d-shader", res.stderr)
            self.assertIn("vkd3d", res.stderr.lower())
            self.assertIn("--vkd3d-shader", res.stderr)
            self.assertFalse(out_app.exists())

    def test_transpile_dxbc_propagates_transpiler_failure(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pack_dxbc_fail_") as tmp:
            tmp_path = Path(tmp)
            game_dir = tmp_path / "Game"
            game_dir.mkdir()
            self._build_synthetic_dxbc_game(game_dir)
            mock_bin = self._make_mock_runtime(tmp_path / "mock-artemis-mac")
            failing_tool = self._make_mock_vkd3d_shader(
                tmp_path / "vkd3d-shader", fail_on_tag=b"STANDALONE_CSO"
            )
            out_app = tmp_path / "FailTranspile.app"
            res = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "artemis-pack-macos.py"),
                    str(game_dir),
                    "--binary",
                    str(mock_bin),
                    "--output",
                    str(out_app),
                    "--transpile-dxbc",
                    "--vkd3d-shader",
                    str(failing_tool),
                    "--no-sign",
                ],
                capture_output=True,
                text=True,
                env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
            )
            self.assertEqual(res.returncode, 1)
            self.assertIn("standalone.cso", res.stderr)
            self.assertIn("simulated compile error", res.stderr)
            self.assertFalse(out_app.exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
