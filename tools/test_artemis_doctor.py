#!/usr/bin/env python3
"""Comprehensive 100%-synthetic test suite for tools/artemis_doctor.py.

Covers all 7 compatibility checks, PF6/PF8/loose virtual filesystem behavior,
unsupported archive magics, CP932/UTF-8 system.ini, Lua/IET/binary-ASB tag
coverage & false-positive immunity, HLSL SM2/3 vs SM4/5/DX11-paired/MRT/GS
checks, E-mote PSB/mdf/lzfs headers, movie container/alpha *_m.ogv detection,
native DLL / callnative checks, and JSON/Markdown/CLI modes — using zero
commercial game assets and running cleanly on both macOS and Linux.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
import artemis_doctor as doc  # noqa: E402


# =============================================================================
# Synthetic Fixture Builders (PF6, PF8, Binary ASB, Shaders, PSB, Videos)
# =============================================================================

def build_pf_archive(entries: list[tuple[str, bytes]], *, version: str = "pf6") -> bytes:
    """Build a valid Artemis PF6 (plaintext) or PF8 (SHA-1 XOR) archive."""
    assert version in ("pf6", "pf8")
    enc_names = [name.encode("utf-8") for name, _ in entries]
    # Table layout: file_count(4) + N * (name_len(4) + name + pad(4) + offset(4) + size(4))
    table_body_size = sum(4 + len(nb) + 12 for nb in enc_names)
    index_size = 4 + table_body_size
    data_start = 7 + index_size

    offsets: list[int] = []
    cur = data_start
    for _, payload in entries:
        offsets.append(cur)
        cur += len(payload)

    hashed = bytearray()
    hashed.extend(struct.pack("<I", len(entries)))
    for nb, off, (_, payload) in zip(enc_names, offsets, entries):
        hashed.extend(struct.pack("<I", len(nb)))
        hashed.extend(nb)
        hashed.extend(struct.pack("<III", 0, off, len(payload)))
    assert len(hashed) == index_size

    key = hashlib.sha1(bytes(hashed)).digest() if version == "pf8" else b""

    out = bytearray()
    out.extend(version.encode("ascii"))
    out.extend(struct.pack("<I", index_size))
    out.extend(hashed)
    for _, payload in entries:
        if key:
            out.extend(doc.xor_keystream(payload, key, start_offset=0))
        else:
            out.extend(payload)
    return bytes(out)


def build_binary_asb(records: list[tuple[str, Any]]) -> bytes:
    """Build a valid binary ASB\\0 script.
    records: list of ("label", name) or ("tag", (cmd, lineno, [(k, v), ...])).
    """
    out = bytearray(b"ASB\x00\x00")
    out.extend(struct.pack("<I", len(records)))

    def put_str(s: str) -> None:
        b = s.encode("utf-8")
        out.extend(struct.pack("<I", len(b)))
        out.extend(b)
        out.append(0)

    for kind, body in records:
        if kind == "label":
            out.extend(struct.pack("<I", 1))
            put_str(body)
        else:
            cmd, lineno, attrs = body
            out.extend(struct.pack("<I", 0))
            put_str(cmd)
            out.extend(struct.pack("<II", lineno, len(attrs)))
            for k, v in attrs:
                put_str(k)
                put_str(v)
    return bytes(out)


COMPAT_HLSL = b"""
// Compatible SM2/SM3 Artemis HLSL shader
texture textureFore;
sampler samplerFore = sampler_state { Texture = <textureFore>; };
float amount;

float4 helperTint(float4 c, float a) {
    return lerp(c, saturate(c * 1.2), a);
}

float4 ps(float2 uv : TEXCOORD0) : COLOR0 {
    float4 c = tex2D(samplerFore, uv);
    return helperTint(c, amount);
}

technique T {
    pass P0 { PixelShader = compile ps_2_0 ps(); }
}
"""

COMPAT_DX11_SM5_HLSL = b"""
cbuffer Params : register(b0) { float amount; };
Texture2D tex0 : register(t0);
SamplerState sam0 : register(s0);

float4 ps(float2 uv : TEXCOORD0) : SV_Target0 {
    return tex0.Sample(sam0, uv) * amount;
}
"""

COMPAT_DX11_FULL_HLSL = b"""
cbuffer EffectParams : register(b0) {
    float4 tint : packoffset(c0);
    float amount : packoffset(c1.x);
};
Texture2D textureFore : register(t0);
SamplerState samplerFore : register(s0) {
    Filter = MIN_MAG_MIP_LINEAR;
    AddressU = Clamp;
    AddressV = Clamp;
};

struct VS_IN { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct PS_IN { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
struct PS_OUT { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };

PS_IN vs_main(VS_IN input) {
    PS_IN o;
    o.pos = float4(input.pos, 0.0, 1.0);
    o.uv = input.uv;
    return o;
}

PS_OUT ps_main(PS_IN input) {
    uint w, h;
    textureFore.GetDimensions(w, h);
    float4 c = textureFore.Sample(samplerFore, input.uv);
    float4 t = textureFore.Load(int3(int2(input.pos.xy), 0));
    float4 g = textureFore.SampleGrad(samplerFore, input.uv, ddx(input.uv), ddy(input.uv));
    clip(c.a - 0.01);
    PS_OUT o;
    o.c0 = lerp(c, t, amount) * tint;
    o.c1 = g;
    return o;
}

technique11 MainTech {
    pass P0 {
        SetVertexShader(CompileShader(vs_5_0, vs_main()));
        SetGeometryShader(NULL);
        SetPixelShader(CompileShader(ps_5_0, ps_main()));
    }
}
"""

INCOMPAT_GS_MRT_HLSL = b"""
[maxvertexcount(3)]
void gs_main(triangle float4 input[3] : SV_Position, inout TriangleStream<float4> stream) {}
void ps_mrt(float2 uv : TEXCOORD0, out float4 c0 : COLOR0, out float4 c1 : COLOR1) {
    c0 = float4(1, 0, 0, 1);
    c1 = float4(0, 1, 0, 1);
}
"""

INCOMPAT_CS_UAV_HLSL = b"""
RWStructuredBuffer<float4> outBuf : register(u0);
[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    outBuf[tid.x] = float4(1, 0, 0, 1);
}
"""


def make_clean_game_entries() -> list[tuple[str, bytes]]:
    ini = (
        "[WINDOWS]\r\n"
        "WIDTH=1920\r\n"
        "HEIGHT=1080\r\n"
        "TITLE=Synthetic Adventure\r\n"
        "BOOT=system/first.iet\r\n"
        "SAVEPATH=savedata\r\n"
        "FIXED_ASPECT_RATIO=1\r\n"
        "[ANDROID]\r\n"
        "WIDTH=1280\r\n"
        "HEIGHT=720\r\n"
    ).encode("utf-8")

    first_iet = (
        "// Boot script\n"
        "/* Block comment [fake_commented_tag] */\n"
        "*boot_start\n"
        "[lua]\n"
        "e:tag{\"var\", name=\"s.ready\", data=\"1\"}\n"
        "[/lua]\n"
        "[custom_macro arg=1]\n"
        "[jump file=\"system/main.asb\" label=\"entry\"]\n"
        "*custom_macro\n"
        "[return]\n"
    ).encode("utf-8")

    main_lua = (
        "-- e:tag{\"commented_out_tag\"}\n"
        "--[[ tag{\"block_comment_tag\"} ]]\n"
        "local decoy = {\"not_a_tag\", tag = \"not_a_tag_either\"}\n"
        "function tags.bg(e, p)\n"
        "    e:tag{\"lyc\", id=\"bg\", file=p.file}\n"
        "    e:tag{\"trans\", time=500}\n"
        "end\n"
        "function helper_callback(x)\n"
        "    tag{\"splay\", file=\"bgm/theme.ogg\", loop=\"1\"}\n"
        "    estag{\"wait\", time=\"100\"}\n"
        "    e:tag{\"setoncustomhook\", handler=\"helper_callback\"}\n"
        "    e:tag{\"callnative\", module=\"iarsys64.dll\", method=\"GetDesktopSize\", result=\"t.desk\"}\n"
        "end\n"
        "tag{\"bg\", file=\"bg/sky\"}\n"
        "estag{\"helper_callback\", { a = 1 }}\n"
    ).encode("utf-8")

    main_asb = build_binary_asb([
        ("label", "entry"),
        ("tag", ("lyc", 10, [("id", "fg"), ("file", "fg/hero")])),
        ("tag", ("bg", 11, [("file", "bg/room")])),
        ("tag", ("print", 12, [("data", "Hello synthetic world")])),
        ("tag", ("\x02LUA", 13, [("code", 'e:tag{"flip"}')])),
        ("tag", ("stop", 14, [])),
    ])

    ogv_head = b"OggS" + b"\x00" * 24 + b"\x80theora" + b"\x00" * 32
    ogg_head = b"OggS" + b"\x00" * 24 + b"\x01vorbis" + b"\x00" * 32

    return [
        ("system.ini", ini),
        ("system/first.iet", first_iet),
        ("system/main.lua", main_lua),
        ("system/main.asb", main_asb),
        ("system/shader/pc/tint.hlsl", COMPAT_HLSL),
        ("system/shader/pc/dx11/tint.hlsl", COMPAT_DX11_SM5_HLSL),
        ("system/shader/pc/dx11/tint.cso", b"DXBC" + b"\x00" * 32),
        ("vfx/snow.ogv", ogv_head),
        ("vfx/snow_m.ogv", ogv_head),
        ("bgm/theme.ogg", ogg_head),
        ("bgm/theme.ogg.sli", b"LoopStart=0;\n"),
    ]


# =============================================================================
# Test Cases
# =============================================================================

def test_pf6_and_pf8_ready_and_patch_override() -> None:
    for fmt in ("pf6", "pf8"):
        with tempfile.TemporaryDirectory(prefix=f"doctor_{fmt}_") as tmp:
            gdir = Path(tmp)
            entries = make_clean_game_entries()
            (gdir / "root.pfs").write_bytes(build_pf_archive(entries, version=fmt))

            # Patch .010 overrides system.ini with CP932-encoded TITLE + updated stage
            cp932_ini = (
                "[WINDOWS]\r\n"
                "WIDTH=1600\r\n"
                "HEIGHT=900\r\n"
                "TITLE=テストタイトル\r\n"
                "BOOT=system/first.iet\r\n"
                "SAVEPATH=savedata\r\n"
            ).encode("cp932")
            (gdir / "root.pfs.010").write_bytes(
                build_pf_archive([("system.ini", cp932_ini)], version=fmt)
            )

            # Loose override on disk overrides bgm/theme.ogg.sli
            (gdir / "bgm").mkdir()
            (gdir / "bgm" / "theme.ogg.sli").write_bytes(b"LoopStart=44100;\n")

            # Loose movie in movie/ (ASF/WMV3/WMAPro header)
            (gdir / "movie").mkdir()
            asf_blob = doc.ASF_MAGIC + b"\x00" * 64 + b"WMV3" + b"\x00" * 16 + b"\x62\x01" + b"\x00" * 32
            (gdir / "movie" / "op.dat").write_bytes(asf_blob)

            # Supported DLLs on disk
            (gdir / "iarsys64.dll").write_bytes(b"MZ" + b"\x00" * 64)
            (gdir / "d3dcompiler_47.dll").write_bytes(b"MZ" + b"\x00" * 64)
            (gdir / "vcruntime140.dll").write_bytes(b"MZ" + b"\x00" * 64)

            rep = doc.scan_game(gdir)
            c = rep["checks"]

            assert c["archive"]["mode"] == fmt, c["archive"]
            assert c["archive"]["volume_count"] == 2
            assert c["archive"]["loose_overrides"] == 1
            assert c["archive"]["has_system_ini"] is True

            assert c["system_ini"]["encoding"] == "cp932"
            assert c["system_ini"]["effective"]["TITLE"] == "テストタイトル"
            assert c["system_ini"]["effective"]["WIDTH"] == 1600
            assert c["system_ini"]["effective"]["HEIGHT"] == 900
            assert c["system_ini"]["boot_exists"] is True

            # Scripts: ZERO false positives from comments/strings/decoy tables/macros!
            sc = c["scripts"]
            assert sc["status"] == "pass", sc
            assert sc["unknown_tag_count"] == 0, sc["unknown_tags"]
            assert sc["coverage_pct"] == 100.0
            assert sc["binary_asb_count"] == 1
            assert "lyc" in sc["matched_tag_names"]
            assert "setoncustomhook" in sc["matched_tag_names"]
            assert "commented_out_tag" not in sc["matched_tag_names"]

            # Shaders: D3D9 + DX11 SM4/5 source both compatible, paired DXBC -> dx11_optional!
            sh = c["shaders"]
            assert sh["status"] == "pass", sh
            assert sh["compatible"] == 2
            assert sh["dx11_compatible"] == 1
            assert sh["dx11_optional"] == 1
            assert sh["incompatible"] == 0
            by_file = {s["file"]: s for s in sh["shaders"]}
            assert "dx11-sm4/5" not in by_file["system/shader/pc/tint.hlsl"]["features"]
            assert "dx11-sm4/5" in by_file["system/shader/pc/dx11/tint.hlsl"]["features"]
            assert by_file["system/shader/pc/dx11/tint.cso"]["status"] == "dx11_optional"

            # E-mote: unused
            assert c["emote"]["status"] == "pass"
            assert c["emote"]["active"] is False

            # Media: ASF/WMV + Ogg Theora + 1 *_m.ogv pair + .ogg + .sli
            md = c["media"]
            assert md["video_count"] == 3
            assert md["alpha_vfx_pair_count"] == 1
            assert md["ogg_audio_count"] == 1
            assert md["sli_label_count"] == 1
            assert "ASF/WMV" in md["containers"]
            assert "Ogg" in md["containers"]

            # Native DLLs: all supported / runtime_redist
            nd = c["native_dlls"]
            assert nd["status"] == "pass", nd
            assert nd["unknown_dll_files"] == []
            assert nd["unknown_callnative_modules"] == []
            assert nd["callnative_modules"][0]["module"] == "iarsys64.dll"

            # Overall verdict: READY (or LIKELY_COMPATIBLE only if macOS without Homebrew FFmpeg)
            if md["status"] == "pass":
                assert rep["verdict"] == "READY", rep
            else:
                assert rep["verdict"] == "LIKELY_COMPATIBLE", rep


def test_unsupported_archive_magic_and_missing_ini() -> None:
    with tempfile.TemporaryDirectory(prefix="doctor_badpack_") as tmp:
        gdir = Path(tmp)
        # Unsupported pf2 archive must NEVER crash — must report NEEDS_WORK blocker
        (gdir / "game.pfs").write_bytes(b"pf2" + struct.pack("<II", 20, 1) + b"\x00" * 32)
        rep = doc.scan_game(gdir)
        assert rep["verdict"] == "NEEDS_WORK"
        assert rep["checks"]["archive"]["status"] == "fail"
        assert rep["checks"]["archive"]["mode"] == "unsupported"
        assert any("pf2" in b for b in rep["checks"]["archive"]["blockers"])
        assert rep["checks"]["system_ini"]["status"] == "fail"


def test_pack_discovery_priority_and_loose_only() -> None:
    # 1. <dirname>.pfs preferred over alphabetical earlier voice.pfs
    with tempfile.TemporaryDirectory(prefix="doctor_prio_") as tmp:
        gdir = Path(tmp) / "Starlight"
        gdir.mkdir()
        (gdir / "alpha_voice.pfs").write_bytes(build_pf_archive([("voice/a.ogg", b"OggS")]))
        (gdir / "Starlight.pfs").write_bytes(build_pf_archive(make_clean_game_entries()))
        rep = doc.scan_game(gdir)
        assert rep["checks"]["archive"]["base_pack"] == "Starlight.pfs"
        assert rep["checks"]["archive"]["other_packs"] == ["alpha_voice.pfs"]

    # 2. <exe_stem>.pfs preferred over alphabetical earlier pack (ignoring UNINSTALL.exe)
    with tempfile.TemporaryDirectory(prefix="doctor_exe_") as tmp:
        gdir = Path(tmp) / "SomeFolder"
        gdir.mkdir()
        (gdir / "UNINSTALL.exe").write_bytes(b"MZ")
        (gdir / "MainGame.exe").write_bytes(b"MZ")
        (gdir / "aaa_extra.pfs").write_bytes(build_pf_archive([("x.txt", b"1")]))
        (gdir / "MainGame.pfs").write_bytes(build_pf_archive(make_clean_game_entries()))
        rep = doc.scan_game(gdir)
        assert rep["checks"]["archive"]["base_pack"] == "MainGame.pfs"

    # 3. Loose-only directory (no .pfs files at all)
    with tempfile.TemporaryDirectory(prefix="doctor_loose_") as tmp:
        gdir = Path(tmp)
        for rel, payload in make_clean_game_entries():
            p = gdir / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(payload)
        rep = doc.scan_game(gdir)
        assert rep["checks"]["archive"]["mode"] == "loose-only"
        assert rep["checks"]["archive"]["has_system_ini"] is True
        assert rep["checks"]["scripts"]["unknown_tag_count"] == 0


def test_unknown_tags_shaders_emote_and_dlls() -> None:
    with tempfile.TemporaryDirectory(prefix="doctor_issues_") as tmp:
        gdir = Path(tmp)
        entries = make_clean_game_entries()

        # Add unknown non-critical tags & a critical unknown tag
        extra_lua = (
            'e:tag{"nonexistent_verb_alpha", x=1}\n'
            'e:tag{"nonexistent_verb_alpha", x=2}\n'
            'tag{"nonexistent_verb_beta"}\n'
            'e:tag{"callnative", module=("custom_drm.dll"), method="VerifyTicket"}\n'
        ).encode("utf-8")
        entries.append(("system/extra_test.lua", extra_lua))

        # Add standalone DX11 SM5 (now compatible!) plus truly incompatible
        # GS, CS/RWStructuredBuffer, and binary DXBC shaders (no fallback)
        entries.append(("system/shader/pc/standalone_sm5.hlsl", COMPAT_DX11_SM5_HLSL))
        entries.append(("system/shader/pc/mrt_gs.fx", INCOMPAT_GS_MRT_HLSL))
        entries.append(("system/shader/pc/compute_uav.hlsl", INCOMPAT_CS_UAV_HLSL))
        entries.append(("system/shader/pc/compiled.psh", b"DXBC" + b"\x00" * 32))

        # Add E-mote PSB v3, mdf\0 wrapping PSB v4, and lzfs container
        psb_v3 = b"PSB\x00" + struct.pack("<HH", 3, 0) + b"\x00" * 36
        psb_v4 = b"PSB\x00" + struct.pack("<HH", 4, 1) + b"\x00" * 52
        mdf_v4 = b"mdf\x00" + struct.pack("<I", len(psb_v4)) + zlib.compress(psb_v4)
        lzfs_blob = b"\x04\x22\x4d\x18\x60\x40\x00\x00"
        entries.append(("chara/hero.psb", psb_v3))
        entries.append(("chara/heroine.mmo", mdf_v4))
        entries.append(("chara/mascot.psb", lzfs_blob))

        # Add MP4 & WebM videos
        mp4_head = struct.pack(">I", 20) + b"ftypisom" + b"\x00" * 8 + b"avc1mp4a"
        webm_head = b"\x1a\x45\xdf\xa3" + b"\x00" * 8 + b"webm" + b"\x00" * 16
        entries.append(("movie/ed.mp4", mp4_head))
        entries.append(("movie/pv.webm", webm_head))

        (gdir / "root.pfs").write_bytes(build_pf_archive(entries, version="pf8"))
        # Unknown third-party DLL on disk
        (gdir / "steam_api64.dll").write_bytes(b"MZ" + b"\x00" * 64)

        # Also test --max-unknown=1 truncation and embedded fallback engine_root
        non_repo = Path(tmp) / "not_a_repo"
        non_repo.mkdir()
        rep = doc.scan_game(gdir, engine_root=non_repo, max_unknown=1)
        c = rep["checks"]

        assert rep["verdict"] == "NEEDS_WORK"
        assert c["scripts"]["registry_source"] == "embedded"
        assert c["scripts"]["unknown_tag_count"] == 2
        assert len(c["scripts"]["unknown_tags"]) == 1
        assert c["scripts"]["unknown_truncated"] == 1
        assert c["scripts"]["unknown_tags"][0]["tag"] == "nonexistent_verb_alpha"
        assert c["scripts"]["unknown_tags"][0]["hits"] == 2

        assert c["shaders"]["status"] == "fail"
        assert c["shaders"]["incompatible"] == 3
        assert c["shaders"]["dxbc_incompatible"] == 1
        sh_by_file = {s["file"]: s for s in c["shaders"]["shaders"]}
        assert sh_by_file["system/shader/pc/standalone_sm5.hlsl"]["status"] == "compatible"
        assert "dx11-sm4/5" in sh_by_file["system/shader/pc/standalone_sm5.hlsl"]["features"]
        assert sh_by_file["system/shader/pc/mrt_gs.fx"]["status"] == "incompatible"
        assert sh_by_file["system/shader/pc/compute_uav.hlsl"]["status"] == "incompatible"
        assert sh_by_file["system/shader/pc/compiled.psh"]["status"] == "incompatible"
        assert "--transpile-dxbc" in sh_by_file["system/shader/pc/compiled.psh"]["issues"][0]
        assert "--transpile-dxbc" in sh_by_file["system/shader/pc/compiled.psh"]["hint"]
        assert any("--transpile-dxbc" in cmd for cmd in rep["next_commands"])

        assert c["emote"]["active"] is True
        assert c["emote"]["count"] == 3
        assert c["emote"]["status"] == "warn"
        assert "PSB\\0 v3" in c["emote"]["formats"]
        assert "mdf\\0 v4 (encrypted)" in c["emote"]["formats"]
        assert "lzfs" in c["emote"]["formats"]
        assert "emote-driver-contract.md" in c["emote"]["note"]
        assert "emote_features.h" in c["emote"]["note"]

        assert "MP4/MOV" in c["media"]["containers"]
        assert "WebM" in c["media"]["containers"]

        assert c["native_dlls"]["status"] == "fail"
        assert "steam_api64.dll" in c["native_dlls"]["unknown_dll_files"]
        assert "custom_drm.dll" in c["native_dlls"]["unknown_callnative_modules"]


def test_likely_compatible_with_minor_unknown_tag() -> None:
    with tempfile.TemporaryDirectory(prefix="doctor_likely_") as tmp:
        gdir = Path(tmp)
        ini = b"[WINDOWS]\nWIDTH=1280\nHEIGHT=720\nBOOT=system/first.iet\n"
        iet = b"[lyc id=bg file=a]\n[trans time=200]\n[print data=hi]\n[unknown_minor_verb x=1]\n"
        (gdir / "root.pfs").write_bytes(
            build_pf_archive([("system.ini", ini), ("system/first.iet", iet)], version="pf6")
        )
        rep = doc.scan_game(gdir)
        assert rep["checks"]["scripts"]["status"] == "warn"
        assert rep["checks"]["scripts"]["coverage_pct"] == 75.0
        assert rep["verdict"] == "LIKELY_COMPATIBLE"


def test_cli_json_and_markdown_outputs() -> None:
    with tempfile.TemporaryDirectory(prefix="doctor_cli_") as tmp:
        gdir = Path(tmp) / "game"
        gdir.mkdir()
        (gdir / "root.pfs").write_bytes(build_pf_archive(make_clean_game_entries(), version="pf6"))

        # 1. --json to stdout
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = doc.main([str(gdir), "--json"])
        assert rc == 0
        parsed = json.loads(buf.getvalue())
        assert parsed["tool"] == "artemis_doctor"
        assert parsed["checks"]["archive"]["mode"] == "pf6"

        # 2. --json <target> ordering (optional-arg flag before positional)
        buf2 = io.StringIO()
        with contextlib.redirect_stdout(buf2):
            rc2 = doc.main(["--json", str(gdir)])
        assert rc2 == 0
        assert json.loads(buf2.getvalue())["game_dir"] == str(gdir)

        # 3. --json <file> and --markdown <file>
        json_out = Path(tmp) / "report.json"
        md_out = Path(tmp) / "report.md"
        term_buf = io.StringIO()
        with contextlib.redirect_stdout(term_buf):
            rc3 = doc.main([str(gdir), "--json", str(json_out), "--markdown", str(md_out)])
        assert rc3 == 0
        assert json.loads(json_out.read_text(encoding="utf-8"))["verdict"] in ("READY", "LIKELY_COMPATIBLE")
        md_text = md_out.read_text(encoding="utf-8")
        assert "# Artemis Compatibility Report:" in md_text
        assert "## Suggested Next Steps" in md_text
        assert "artemis-pack-macos.py" in md_text
        assert "artemis_save_converter.py" in md_text
        assert "Artemis Engine macOS Compatibility Doctor" in term_buf.getvalue()

        # 4. --markdown to stdout
        md_buf = io.StringIO()
        with contextlib.redirect_stdout(md_buf):
            rc4 = doc.main([str(gdir), "--markdown"])
        assert rc4 == 0
        assert "## Summary" in md_buf.getvalue()

        # 5. Missing path -> exit code 2
        err_buf = io.StringIO()
        with contextlib.redirect_stderr(err_buf):
            rc5 = doc.main([str(Path(tmp) / "does_not_exist")])
        assert rc5 == 2

        # 6. Direct .pfs path works identically to directory
        rep_pfs = doc.scan_game(gdir / "root.pfs")
        assert rep_pfs["checks"]["archive"]["base_pack"] == "root.pfs"
        assert rep_pfs["checks"]["system_ini"]["found"] is True


def test_critical_tag_bad_psb_and_first_record_wins() -> None:
    with tempfile.TemporaryDirectory(prefix="doctor_edge_") as tmp:
        gdir = Path(tmp)
        ini_first = b"[WINDOWS]\nWIDTH=1280\nHEIGHT=720\nTITLE=FirstWins\nBOOT=system/first.iet\n"
        ini_second = b"[WINDOWS]\nWIDTH=640\nHEIGHT=480\nTITLE=SecondIgnored\nBOOT=system/first.iet\n"
        iet = b"[lyc id=bg file=a]\n[live2d model=x]\n"
        bad_psb = b"PSB\x00" + struct.pack("<HH", 99, 0) + b"\x00" * 36
        # Duplicate system.ini in same archive: first record must win (matches pf8_reader.cpp)
        (gdir / "root.pfs").write_bytes(build_pf_archive([
            ("system.ini", ini_first),
            ("system.ini", ini_second),
            ("system/first.iet", iet),
            ("chara/bad.psb", bad_psb),
        ], version="pf6"))
        rep = doc.scan_game(gdir)
        assert rep["checks"]["system_ini"]["effective"]["TITLE"] == "FirstWins"
        assert rep["checks"]["system_ini"]["effective"]["WIDTH"] == 1280
        assert rep["checks"]["scripts"]["status"] == "fail"
        assert any("live2d" in b for b in rep["checks"]["scripts"]["blockers"])
        assert rep["checks"]["emote"]["status"] == "fail"
        assert rep["verdict"] == "NEEDS_WORK"


def test_dx11_sm45_dxbc_and_incompatible_stages() -> None:
    # 1. Full DX11 SM4/5 VS+PS + technique11 + SetGeometryShader(NULL) -> compatible + dx11-sm4/5
    full_info = doc._inspect_shader("system/shader/pc/full_dx11.fx", COMPAT_DX11_FULL_HLSL)
    assert full_info["status"] == "compatible", full_info
    assert full_info["language"] == "hlsl"
    assert full_info["issues"] == []
    assert full_info["warnings"] == []
    for expected_feat in (
        "dx11-sm4/5",
        "Texture2D",
        "SamplerState",
        "Sample",
        "Load",
        "GetDimensions",
        "cbuffer",
        "SV_Position",
        "SV_Target",
        "technique11",
        "ps_5_0",
        "vs_5_0",
        "mrt",
    ):
        assert expected_feat in full_info["features"], (expected_feat, full_info["features"])

    # 2. D3D9 shader with register(s0) stays compatible and is NOT tagged dx11-sm4/5
    d3d9_reg_s0 = b"""
    sampler2D s0 : register(s0);
    float4 ps(float2 uv : TEXCOORD0) : COLOR0 { return tex2D(s0, uv); }
    technique T { pass P0 { PixelShader = compile ps_3_0 ps(); } }
    """
    d3d9_info = doc._inspect_shader("system/shader/pc/d3d9_s0.hlsl", d3d9_reg_s0)
    assert d3d9_info["status"] == "compatible", d3d9_info
    assert d3d9_info["language"] == "hlsl"
    assert "dx11-sm4/5" not in d3d9_info["features"]

    # 3. GLSL 100 and GLSL 410 core shaders remain compatible glsl without dx11-sm4/5
    glsl100 = b"precision highp float; varying vec2 v_uv; uniform sampler2D tex; void main(){ gl_FragColor = texture2D(tex, v_uv); }\n"
    glsl410 = b"#version 410 core\nlayout(location = 0) out vec4 fragColor;\nvoid main(){ fragColor = vec4(1.0); }\n"
    for gname, gsrc in (("a.psh", glsl100), ("b.psh", glsl410)):
        ginfo = doc._inspect_shader(gname, gsrc)
        assert ginfo["status"] == "compatible", ginfo
        assert ginfo["language"] == "glsl", ginfo
        assert "dx11-sm4/5" not in ginfo["features"]

    # 4. Precompiled DXBC (.cso) -> incompatible with --transpile-dxbc hint;
    #    legacy D3D9 SM2/3 binary bytecode -> distinct language, no --transpile-dxbc hint
    dxbc_info = doc._inspect_shader("system/shader/pc/blob.cso", b"DXBC" + b"\x01\x02\x03\x04" * 8)
    assert dxbc_info["status"] == "incompatible", dxbc_info
    assert dxbc_info["language"] == "compiled-dxbc"
    assert "dxbc" in dxbc_info["features"]
    assert "--transpile-dxbc" in dxbc_info["issues"][0]
    assert "--transpile-dxbc" in dxbc_info["hint"]

    d3d9_bc_info = doc._inspect_shader("system/shader/pc/legacy.psh", b"\x00\x02\xff\xff" + b"\x00" * 28)
    assert d3d9_bc_info["status"] == "incompatible", d3d9_bc_info
    assert d3d9_bc_info["language"] == "compiled-d3d9-bytecode"
    assert "d3d9-bytecode" in d3d9_bc_info["features"]
    assert "dxbc" not in d3d9_bc_info["features"]
    assert "--transpile-dxbc" not in d3d9_bc_info["issues"][0]

    # 5. Incompatible stages & DX11 resources remain accurately marked incompatible
    incompat_cases = [
        ("gs_profile.hlsl", b"technique11 T { pass P0 { SetGeometryShader(CompileShader(gs_4_0, gs())); } }"),
        ("gs_obj.hlsl", b"GeometryShader g_gs = CompileShader(gs_5_0, gs_main());"),
        ("cs_stage.hlsl", INCOMPAT_CS_UAV_HLSL),
        ("cs_obj.hlsl", b"ComputeShader c = CompileShader(cs_5_0, cs_main());"),
        ("hs_stage.hlsl", b"HullShader h = CompileShader(hs_5_0, hs_main());"),
        ("ds_stage.hlsl", b"DomainShader d = CompileShader(ds_5_0, ds_main());"),
        ("tess_patch.hlsl", b"[domain(\"tri\")] float4 ds_main(OutputPatch<float4, 3> p) : SV_Position { return p[0]; }"),
        ("rw_buf.hlsl", b"RWStructuredBuffer<float> data : register(u0); float4 ps() : SV_Target { return float4(data[0],0,0,1); }"),
        ("rw_tex.hlsl", b"RWTexture2D<float4> outTex : register(u0); float4 ps() : SV_Target { return outTex[int2(0,0)]; }"),
        ("tex3d.hlsl", b"Texture3D vol : register(t0); SamplerState s; float4 ps(float3 u : TEXCOORD0) : SV_Target { return vol.Sample(s, u); }"),
        ("mrt5.hlsl", b"void ps(out float4 a : SV_Target0, out float4 e : SV_Target4) { a = 1; e = 1; }"),
    ]
    for fname, blob in incompat_cases:
        info = doc._inspect_shader(fname, blob)
        assert info["status"] == "incompatible", (fname, info)
        assert info["issues"], (fname, info)

    # 6. End-to-end VFS scan: standalone .cso fails with --transpile-dxbc hint,
    #    while sibling .glsl fallback downgrades .cso to dx11_optional and passes.
    with tempfile.TemporaryDirectory(prefix="doctor_dxbc_") as tmp:
        gdir = Path(tmp)
        ini = b"[WINDOWS]\nWIDTH=1280\nHEIGHT=720\nBOOT=system/first.iet\n"
        iet = b"[lyc id=bg file=a]\n"
        (gdir / "root.pfs").write_bytes(
            build_pf_archive([
                ("system.ini", ini),
                ("system/first.iet", iet),
                ("system/shader/only_dxbc.cso", b"DXBC" + b"\x00" * 28),
                ("system/shader/with_fb.cso", b"DXBC" + b"\x00" * 28),
                ("system/shader/with_fb.glsl", glsl100),
                ("system/shader/dx11_only.hlsl", COMPAT_DX11_FULL_HLSL),
            ], version="pf8")
        )
        rep = doc.scan_game(gdir)
        sh = rep["checks"]["shaders"]
        assert sh["status"] == "fail"
        assert sh["compatible"] == 1
        assert sh["dx11_compatible"] == 1
        assert sh["dx11_optional"] == 1
        assert sh["incompatible"] == 1
        assert sh["dxbc_incompatible"] == 1
        assert any("--transpile-dxbc" in b for b in sh["blockers"])
        assert any("--transpile-dxbc" in cmd for cmd in rep["next_commands"])

    # 7. Legacy D3D9 SM2/3 binary bytecode alone must NOT increment dxbc_incompatible
    #    or suggest --transpile-dxbc in next_commands.
    with tempfile.TemporaryDirectory(prefix="doctor_d3d9bc_") as tmp:
        gdir = Path(tmp)
        ini = b"[WINDOWS]\nWIDTH=1280\nHEIGHT=720\nBOOT=system/first.iet\n"
        iet = b"[lyc id=bg file=a]\n"
        (gdir / "root.pfs").write_bytes(
            build_pf_archive([
                ("system.ini", ini),
                ("system/first.iet", iet),
                ("system/shader/legacy_sm2.psh", b"\x00\x02\xff\xff" + b"\x00" * 28),
            ], version="pf6")
        )
        rep = doc.scan_game(gdir)
        sh = rep["checks"]["shaders"]
        assert sh["status"] == "fail"
        assert sh["incompatible"] == 1
        assert sh["dxbc_incompatible"] == 0
        assert not any("--transpile-dxbc" in cmd for cmd in rep["next_commands"])


def main() -> int:
    test_pf6_and_pf8_ready_and_patch_override()
    test_unsupported_archive_magic_and_missing_ini()
    test_pack_discovery_priority_and_loose_only()
    test_unknown_tags_shaders_emote_and_dlls()
    test_likely_compatible_with_minor_unknown_tag()
    test_cli_json_and_markdown_outputs()
    test_critical_tag_bad_psb_and_first_record_wins()
    test_dx11_sm45_dxbc_and_incompatible_stages()
    print("test_artemis_doctor: all tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
