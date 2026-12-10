#!/usr/bin/env python3
"""Comprehensive automated test suite for tools/artemis_save_converter.py
and its backward-compatible wrapper tools/henpri_save_converter.py.

Tests all codecs and conversion paths using 100% synthetic generated fixtures:
  1. Pluto 2.x 64-bit, 32-bit, and legacy pure-data text parser (cycles, shared
     refs, binary strings with NULs, table keys, negative/scientific numbers,
     RCE/injection rejection).
  2. BOWS + ARCV v2 sidecar -> Windows BOWS (strips field 200, rebuilds exact
     Artemis CSerializer root field order & FIFO sub-object directory, preserves
     BGM/SE audio, text/layer journals, VM carets, filters leaked g./s./t. vars).
  3. Standalone ARCV v2 and ARCV v1 -> Windows BOWS conversion.
  4. PNG RGBA (color_type=6) -> Windows RGB (color_type=2) conversion across all
     5 PNG scanline filters (None, Sub, Up, Average, Paeth) + CRC validation.
  5. Full directory Win -> Mac -> Win and Mac -> Win -> Mac round-trips including
     system/global splitting/merging, leaked slot var removal, empty slot date
     recovery, and legacy pluto.lua text upgrading — tested through BOTH
     `artemis_save_converter` AND backward-compatible `henpri_save_converter`.
  6. Custom non-default Artemis save filenames/paths (`--system-file`,
     `--global-file`, `--slot-pattern`) and path-traversal rejection.
"""
from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
import artemis_save_converter as artemis_conv  # noqa: E402
import henpri_save_converter as henpri_conv  # noqa: E402


def make_rgba_png_all_filters(conv, width: int = 8, height: int = 5) -> bytes:
    """Create a valid 8-bit RGBA PNG using filter types 0,1,2,3,4 on rows 0..4."""
    pixels = []
    for y in range(height):
        row = bytearray()
        for x in range(width):
            r = (x * 31 + y * 17) & 0xFF
            g = (x * 13 + y * 43) & 0xFF
            b = (x * 7 + y * 29) & 0xFF
            a = 255 if (x + y) % 3 != 0 else 128
            row.extend([r, g, b, a])
        pixels.append(row)

    bpp = 4
    stride = width * bpp
    raw = bytearray()
    for y in range(height):
        ftype = y % 5
        cur = pixels[y]
        prev = pixels[y - 1] if y > 0 else bytearray(stride)
        raw.append(ftype)
        for i in range(stride):
            a = cur[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if ftype == 0:
                raw.append(cur[i])
            elif ftype == 1:
                raw.append((cur[i] - a) & 0xFF)
            elif ftype == 2:
                raw.append((cur[i] - b) & 0xFF)
            elif ftype == 3:
                raw.append((cur[i] - ((a + b) >> 1)) & 0xFF)
            else:
                raw.append((cur[i] - conv._paeth(a, b, c)) & 0xFF)

    def chunk(ct: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ct + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + ct + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return conv.PNG_SIG + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b"")


def encode_arcv_v2(conv, variables: dict[str, bytes], scene: list, audio: list) -> bytes:
    def put_sec(out, sec) -> None:
        out.u32(sec.size())
        out.raw(sec.to_bytes())

    v = conv.BinWriter()
    v.string_map([(k, variables[k]) for k in sorted(variables)])

    f = conv.BinWriter()
    f.utf8_str("system/save.asb")
    f.u64(3)
    f.u8(1); f.u8(0); f.u8(0)
    for _ in range(6):
        f.u8(0)
    f.utf8_str(""); f.utf8_str(""); f.u64(0); f.f64(-1.0)
    f.u32(0)  # global_labels
    f.u32(0)  # frames

    sc = conv.BinWriter()
    sc.u32(0)

    def write_cmds(cmds: list):
        cw = conv.BinWriter()
        cw.u32(len(cmds))
        for c in cmds:
            cw.utf8_str(c.name)
            cw.string_map([(k, c.attrs[k].encode("utf-8")) for k in sorted(c.attrs)])
        return cw

    bl = conv.BinWriter()
    bl.utf8_str("backlog")
    bl.u8(1); bl.u8(1); bl.u8(0); bl.u32(0)

    out = conv.BinWriter()
    out.raw(b"ARCV")
    out.u32(2)
    put_sec(out, v)
    put_sec(out, f)
    put_sec(out, sc)
    put_sec(out, write_cmds(scene))
    put_sec(out, write_cmds(audio))
    put_sec(out, bl)
    out.u32(zlib.crc32(out.buf) & 0xFFFFFFFF)
    return out.to_bytes()


def test_pluto_codecs(conv) -> None:
    # Build cyclic table with binary string, bool, float, table key, shared ref
    shared = conv.PlutoTable(entries=[(conv.PlutoString(b"k"), conv.PlutoBool(True))])
    root = conv.PlutoTable(entries=[
        (conv.PlutoString(b"bin"), conv.PlutoString(b"a\x00b\xff")),
        (conv.PlutoString(b"num"), conv.PlutoNumber.from_float(-3.25)),
        (conv.PlutoString(b"shared"), shared),
        (shared, conv.PlutoString(b"table_key_val")),
    ])
    root.entries.append((conv.PlutoString(b"self"), root))

    # 64-bit & 32-bit round-trip
    for word in (8, 4):
        enc = conv.encode_pluto_binary(root, word=word)
        kind, dec = conv.decode_pluto(enc)
        assert kind == (f"pluto{word * 8}"), kind
        assert isinstance(dec, conv.PlutoTable)
        assert dec.get_str("bin") == conv.PlutoString(b"a\x00b\xff")
        assert dec.get_str("num") == conv.PlutoNumber.from_float(-3.25)
        assert dec.get_str("self") is dec
        sh = dec.get_str("shared")
        assert isinstance(sh, conv.PlutoTable) and sh.get_str("k") == conv.PlutoBool(True)

    # Upgrade 32-bit -> 64-bit
    enc32 = conv.encode_pluto_binary(root, word=4)
    up64, tag = conv.normalize_pluto_bytes(enc32, target_word=8)
    assert tag == "pluto32->pluto64"
    k64, dec64 = conv.decode_pluto(up64)
    assert k64 == "pluto64" and dec64.get_str("self") is dec64

    # Legacy text pure-data parser (with cycles, %q multiline, decimal escapes)
    legacy = (
        b't1 = {}\n'
        b't2 = {}\n'
        b't2["msg"] = "line1\\\nline2\\000end"\n'
        b't1["sub"] = t2\n'
        b't1["self"] = t1\n'
        b't1["n"] = -42.5\n'
        b'return t1'
    )
    lk, lt = conv.decode_pluto(legacy)
    assert lk == "legacy_text" and isinstance(lt, conv.PlutoTable)
    assert lt.get_str("self") is lt
    assert lt.get_str("sub").get_str("msg") == conv.PlutoString(b"line1\nline2\x00end")
    assert lt.get_str("n") == conv.PlutoNumber.from_float(-42.5)

    # Reject malicious payloads in legacy text parser
    for hostile in (
        b't1 = io.open("/etc/passwd")\nreturn t1',
        b't1 = {}\nos.execute("id")\nreturn t1',
        b'\nreturn debug.getinfo(1)',
        b't1 = (function() while true do end end)()\nreturn t1',
        b'\x1bLuaQ',
    ):
        try:
            conv.decode_pluto(hostile)
            raise AssertionError(f"hostile payload was accepted: {hostile!r}")
        except conv.SaveFormatError:
            pass


def test_png_rgba_to_rgb(conv) -> None:
    rgba_png = make_rgba_png_all_filters(conv, 8, 5)
    info0 = conv.inspect_png(rgba_png)
    assert info0["color_type"] == 6 and info0["width"] == 8 and info0["height"] == 5

    rgb_png, converted = conv.convert_png_rgba_to_rgb(rgba_png)
    assert converted
    info1 = conv.inspect_png(rgb_png)
    assert info1["color_type"] == 2 and info1["width"] == 8 and info1["height"] == 5

    # Idempotent on already-RGB PNG
    rgb_png2, converted2 = conv.convert_png_rgba_to_rgb(rgb_png)
    assert not converted2 and rgb_png2 == rgb_png


def test_full_directory_conversions(conv) -> None:
    with tempfile.TemporaryDirectory(prefix="artemis_conv_test_") as tmp:
        root = Path(tmp)
        mac_dir = root / "mac_in"
        mac_dir.mkdir()

        # Build synthetic Mac directory with:
        #  - system.dat (raw VariableBank with legacy pluto text g.config, 32-bit g.script,
        #    64-bit g.system with empty slot date, s.* portable settings, Mac s.savepath,
        #    and leaked slot vars scr/log)
        #  - saveg.dat (BOWG with engine read_lines + stale g.script)
        #  - save0001.dat (Mac BOWS with field 200 ARCV v2 sidecar + audio + leaked g.* in f30)
        #  - save0001.png (macOS 8-bit RGBA PNG)
        #  - save0002.dat (standalone ARCV v2)
        #  - save0003.dat (legacy ARCV v1)
        g_script_new = conv.encode_pluto_binary(
            conv.PlutoTable(entries=[
                (conv.PlutoString(b"playtime"), conv.PlutoNumber.from_float(9999.0)),
                (conv.PlutoString(b"ev"), conv.PlutoTable(entries=[
                    (conv.PlutoString(b"cg01"), conv.PlutoBool(True)),
                ])),
            ]),
            word=4,  # 32-bit to test auto-upgrade!
        )
        g_script_stale = conv.encode_pluto_binary(
            conv.PlutoTable(entries=[(conv.PlutoString(b"playtime"), conv.PlutoNumber.from_float(100.0))]),
            word=8,
        )
        g_config_legacy = b't1 = {}\nt1["bgm"] = 80\nt1["lang"] = "ja"\nreturn t1'
        g_system = conv.encode_pluto_binary(
            conv.PlutoTable(entries=[
                (conv.PlutoString(b"saveslot"), conv.PlutoTable(entries=[
                    (conv.PlutoNumber.from_float(1.0), conv.PlutoTable(entries=[
                        (conv.PlutoString(b"file"), conv.PlutoString(b"save0001")),
                        (conv.PlutoString(b"date"), conv.PlutoTable()),  # empty -> must repair!
                    ])),
                    (conv.PlutoNumber.from_float(2.0), conv.PlutoTable(entries=[
                        (conv.PlutoString(b"file"), conv.PlutoString(b"save0002")),
                        (conv.PlutoString(b"date"), conv.PlutoTable(entries=[
                            (conv.PlutoNumber.from_float(1.0), conv.PlutoNumber.from_float(2026.0)),
                        ])),
                    ])),
                    (conv.PlutoNumber.from_float(3.0), conv.PlutoTable(entries=[
                        (conv.PlutoString(b"file"), conv.PlutoString(b"save0003")),
                    ])),
                ])),
            ]),
            word=8,
        )
        slot_scr = conv.encode_pluto_binary(
            conv.PlutoTable(entries=[(conv.PlutoString(b"chapter"), conv.PlutoString(b"ch01_scene01"))]),
            word=8,
        )

        # Write Mac system.dat (raw VariableBank) + stale saveg.dat
        mac_sys = {
            "g.script": g_script_new,
            "g.config": g_config_legacy,
            "g.system": g_system,
            "s.bgmvol": b"85",
            "s.sevol": b"400",
            "s.savepath": b"/Users/test/SyntheticGame/savedata",
            "scr": slot_scr,  # leaked slot var!
            "log": b"0",      # leaked slot var!
        }
        (mac_dir / "system.dat").write_bytes(conv.encode_variable_bank(mac_sys))
        (mac_dir / "saveg.dat").write_bytes(conv.encode_bowg_globals(
            {"system/first.iet": [8, 7, 6], "scenario/ch1.iet": [10, 20]},
            {"g.script": g_script_stale},
        ))

        # Write save0001.dat as Mac BOWS + field 200 ARCV v2 sidecar (with out-of-order old layout)
        scene1 = [
            conv.SavedCommand("lyc", {"id": "bg", "file": ":bg/black"}),
            conv.SavedCommand("print", {"id": "1.80.mw.adv_adv", "data": "hello"}),
            conv.SavedCommand("video", {"id": "mv", "file": "op.mp4"}),  # mac-only scene cmd
        ]
        audio1 = [
            conv.SavedCommand("splay", {"file": ":bgm/theme_01.ogg", "loop": "1", "gain": "900"}),
            conv.SavedCommand("span", {"pan": "15"}),
            conv.SavedCommand("seplay", {"id": "3", "file": ":se/door.ogg"}),
        ]
        sidecar1 = encode_arcv_v2(
            conv, {"scr": slot_scr, "log": b't1 = {}\nt1["c"] = 3\nreturn t1'}, scene1, audio1
        )
        # Construct an old-style Mac BOWS (only 2 directory objects + field 200 + leaked g.config in f30)
        bw = conv.BinWriter()
        f24 = bw.size(); bw.u32(1); bw.utf8_str("1.80.mw.adv_adv"); bw.u32(1)
        bw.u32(0); bw.utf8_str("print"); bw.string_map([("data", b"hello"), ("id", b"1.80.mw.adv_adv")])
        f26 = bw.size(); bw.u32(1); bw.utf8_str("bg"); bw.u32(1)
        bw.u32(0); bw.utf8_str("lyc"); bw.string_map([("file", b":bg/black"), ("id", b"bg")])
        f30 = bw.size(); bw.string_map([("g.config", g_config_legacy), ("scr", slot_scr)])
        f200 = bw.size(); bw.raw(sidecar1)
        mac_bows = conv.wrap_bows("BOWS", bw.to_bytes(), [
            (0, [(24, f24), (26, f26), (30, f30), (200, f200)]),
            (f30, [(2, f30)]),
        ])
        (mac_dir / "save0001.dat").write_bytes(mac_bows)
        (mac_dir / "save0001.png").write_bytes(make_rgba_png_all_filters(conv, 16, 10))

        # Write save0002.dat (standalone ARCV v2) and save0003.dat (legacy ARCV v1)
        (mac_dir / "save0002.dat").write_bytes(encode_arcv_v2(conv, {"scr": slot_scr}, scene1, []))
        (mac_dir / "save0003.dat").write_bytes(conv.encode_variable_bank({"scr": slot_scr}, checkpoint=True))

        # --- Mac -> Win ---
        win_dir = root / "win_out"
        res_m2w = conv.convert_mac_to_win(mac_dir, win_dir)
        assert res_m2w["system"]["output_format"] == "BOWX"
        assert set(res_m2w["system"]["dropped_leaked_slot_keys"]) == {"log", "scr"}
        assert res_m2w["globals"]["repaired_empty_dates"] == 2  # slots 1 and 3

        # Verify strict Windows compliance
        out_buf = io.StringIO()
        with contextlib.redirect_stdout(out_buf):
            rc = conv.main(["verify", "--win", str(win_dir)])
        assert rc == 0, f"mac2win output failed verify --win: {out_buf.getvalue()}"

        # Check system.dat has NO macOS path and NO leaked keys
        win_sys = conv.decode_bowx_system((win_dir / "system.dat").read_bytes())
        assert "s.savepath" not in win_sys and "scr" not in win_sys and win_sys["s.bgmvol"] == b"85"

        # Check saveg.dat preserved read_lines + upgraded newer g.script & legacy g.config -> pluto64!
        win_rl, win_g = conv.decode_bowg_globals((win_dir / "saveg.dat").read_bytes())
        assert win_rl == {"system/first.iet": [8, 7, 6], "scenario/ch1.iet": [10, 20]}
        k_scr, ast_scr = conv.decode_pluto(win_g["g.script"])
        assert k_scr == "pluto64" and ast_scr.get_str("playtime") == conv.PlutoNumber.from_float(9999.0)
        k_cfg, ast_cfg = conv.decode_pluto(win_g["g.config"])
        assert k_cfg == "pluto64" and ast_cfg.get_str("lang") == conv.PlutoString(b"ja")
        slots_meta = conv._extract_saveslot_files(win_g["g.system"])
        assert slots_meta[0]["date"] and len(slots_meta[0]["date"]) == 6

        # Check save0001.dat stripped field 200, preserved BGM+pan & SE, upgraded log -> pluto64, no leaked g.config
        arc1 = conv.parse_bows((win_dir / "save0001.dat").read_bytes(), ("BOWS",))
        assert not arc1.has_root_field(200)
        assert arc1.has_root_field(28) and arc1.field_bytes(0, 28) == b"\x01"
        bgm_cmd = conv._decode_command(conv.BinReader(arc1.field_bytes(0, 29)))
        assert bgm_cmd.name == "splay" and bgm_cmd.attrs["pan"] == "15"
        se_map = conv._decode_command_map(arc1.field_bytes(0, 53))
        assert "3" in se_map and se_map["3"].attrs["file"] == ":se/door.ogg"
        b30_s, b30_e = arc1.field_span(0, 30)
        v1 = dict(conv.BinReader(arc1.field_bytes(b30_s, 2, b30_e)).string_map())
        assert "g.config" not in v1 and v1["bselstack"] == b"0" and v1["varistack"] == b"0"
        assert conv.decode_pluto(v1["log"])[0] == "pluto64"

        # Check PNG converted RGBA -> RGB
        assert conv.inspect_png((win_dir / "save0001.png").read_bytes())["color_type"] == 2

        # --- Win -> Mac -> Win round-trip ---
        mac_rt = root / "mac_rt"
        win_rt = root / "win_rt"
        conv.convert_win_to_mac(win_dir, mac_rt)
        conv.convert_mac_to_win(mac_rt, win_rt)
        with contextlib.redirect_stdout(io.StringIO()):
            assert conv.main(["verify", "--win", str(win_rt)]) == 0
        for name in ("save0001.dat", "save0002.dat", "save0003.dat", "save0001.png"):
            assert (win_dir / name).read_bytes() == (win_rt / name).read_bytes(), f"mismatch on {name}"
        assert conv.decode_bowg_globals((win_dir / "saveg.dat").read_bytes()) == \
               conv.decode_bowg_globals((win_rt / "saveg.dat").read_bytes())
        assert conv.decode_bowx_system((win_dir / "system.dat").read_bytes()) == \
               conv.decode_bowx_system((win_rt / "system.dat").read_bytes())


def test_custom_filenames_and_cli_flags(conv) -> None:
    """Verify non-default Artemis save filenames/paths via --system-file,
    --global-file, and --slot-pattern in both CLI and Python API.
    """
    with tempfile.TemporaryDirectory(prefix="artemis_custom_names_") as tmp:
        root = Path(tmp)
        mac_custom = root / "custom_game_saves" / "profile_a"
        mac_custom.mkdir(parents=True)

        g_script = conv.encode_pluto_binary(
            conv.PlutoTable(entries=[(conv.PlutoString(b"flag"), conv.PlutoBool(True))]),
            word=8,
        )
        g_sys = conv.encode_pluto_binary(
            conv.PlutoTable(entries=[
                (conv.PlutoString(b"saveslot"), conv.PlutoTable(entries=[
                    (conv.PlutoNumber.from_float(1.0), conv.PlutoTable(entries=[
                        (conv.PlutoString(b"file"), conv.PlutoString(b"slot_001")),
                    ])),
                ])),
            ]),
            word=8,
        )
        slot_scr = conv.encode_pluto_binary(
            conv.PlutoTable(entries=[(conv.PlutoString(b"scene"), conv.PlutoString(b"intro"))]),
            word=8,
        )

        # Custom filenames: sys_cfg.dat, glob_bank.dat, slot_001.dat, slot_001.png
        (mac_custom / "sys_cfg.dat").write_bytes(conv.encode_variable_bank({
            "g.script": g_script,
            "g.system": g_sys,
            "s.bgmvol": b"70",
            "s.savepath": b"/Users/test/CustomTitle/profile_a",
        }))
        (mac_custom / "glob_bank.dat").write_bytes(conv.encode_bowg_globals(
            {"script/intro.iet": [1, 2, 3]},
            {"g.script": g_script},
        ))
        (mac_custom / "slot_001.dat").write_bytes(encode_arcv_v2(
            conv, {"scr": slot_scr},
            [conv.SavedCommand("lyc", {"id": "bg", "file": ":bg/sky"})],
            [],
        ))
        (mac_custom / "slot_001.png").write_bytes(make_rgba_png_all_filters(conv, 12, 8))
        # Unrelated .dat file that does NOT match --slot-pattern "slot_*.dat"
        (mac_custom / "unrelated.dat").write_bytes(b"NOT_A_SAVE_FILE")

        win_out = root / "win_custom"
        mac_rt = root / "mac_custom_rt"
        flags = [
            "--system-file", "sys_cfg.dat",
            "--global-file", "glob_bank.dat",
            "--slot-pattern", "slot_*.dat",
        ]

        # CLI mac2win
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = conv.main(["mac2win", str(mac_custom), str(win_out), *flags, "--json"])
        assert rc == 0
        m2w_json = json.loads(buf.getvalue())
        assert m2w_json["system"]["file"] == "sys_cfg.dat"
        assert m2w_json["globals"]["file"] == "glob_bank.dat"
        assert list(m2w_json["slots"].keys()) == ["slot_001.dat"]
        assert not (win_out / "unrelated.dat").exists()

        # CLI verify --win with custom flags
        with contextlib.redirect_stdout(io.StringIO()):
            assert conv.main(["verify", "--win", str(win_out), *flags]) == 0

        # CLI inspect --json with custom flags
        ibuf = io.StringIO()
        with contextlib.redirect_stdout(ibuf):
            assert conv.main(["inspect", str(win_out), *flags, "--json"]) == 0
        insp = json.loads(ibuf.getvalue())
        names = {f["file"] for f in insp["files"]}
        assert names == {"sys_cfg.dat", "glob_bank.dat", "slot_001.dat", "slot_001.png"}, names

        # CLI win2mac round-trip with custom flags
        with contextlib.redirect_stdout(io.StringIO()):
            assert conv.main(["win2mac", str(win_out), str(mac_rt), *flags]) == 0
        assert (mac_rt / "sys_cfg.dat").is_file()
        assert (mac_rt / "glob_bank.dat").is_file()
        assert (mac_rt / "slot_001.dat").is_file()
        assert (mac_rt / "slot_001.png").is_file()

        # Reject path traversal in --system-file
        err_buf = io.StringIO()
        with contextlib.redirect_stderr(err_buf):
            bad_rc = conv.main([
                "win2mac", str(win_out), str(root / "bad_out"),
                "--system-file", "../escape.dat",
            ])
        assert bad_rc == 2


def test_wrapper_symbol_compatibility() -> None:
    """Confirm henpri_save_converter re-exports all API symbols cleanly."""
    for sym in (
        "BOW_VERSION",
        "ARTEMIS_ROOT_FIELD_ORDER",
        "HENPRI_ROOT_FIELD_ORDER",
        "ARTEMIS_ROOT_RANK",
        "HENPRI_ROOT_RANK",
        "SaveFormatError",
        "PlutoTable",
        "decode_pluto",
        "encode_pluto_binary",
        "parse_bows",
        "verify_bows_win_fifo",
        "convert_win_to_mac",
        "convert_mac_to_win",
        "inspect_target",
        "main",
    ):
        assert hasattr(artemis_conv, sym), f"artemis_save_converter missing {sym}"
        assert hasattr(henpri_conv, sym), f"henpri_save_converter missing {sym}"


def main() -> int:
    test_wrapper_symbol_compatibility()
    for mod in (artemis_conv, henpri_conv):
        test_pluto_codecs(mod)
        test_png_rgba_to_rgb(mod)
        test_full_directory_conversions(mod)
        test_custom_filenames_and_cli_flags(mod)
    print("test_save_converter: all tests passed (artemis_save_converter + henpri_save_converter)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
