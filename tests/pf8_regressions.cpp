// pf8_regressions.cpp — synthesized PFS container regressions.
//
// Builds tiny in-memory packs (encrypted pf8 and clear-text pf2), then checks
// entry parsing, case-insensitive lookup, full reads and ranged reads. No game
// assets are involved; all payloads are generated here.

#include "pack/pf8_reader.h"
#include "pack/pack_manager.h"
#include "pack/sha1.h"
#include "util/byteutil.h"
#include "util/encoding.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

namespace {

int g_failures = 0;

void Check(bool ok, const std::string &what) {
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void Put32(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
    out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 24) & 0xFF);
}

struct FileSpec {
    std::string name;
    std::vector<uint8_t> data;
};

// Serialize a pf8/pf2 container. Encrypted packs XOR the payload with
// SHA1(file_count || records) exactly as the reader derives it.
std::vector<uint8_t> BuildPack(char version, const std::vector<FileSpec> &files) {
    // Record table (records only; file_count lives at offset 7).
    std::vector<uint8_t> records;
    for (const auto &f : files) {
        Put32(records, static_cast<uint32_t>(f.name.size()));
        records.insert(records.end(), f.name.begin(), f.name.end());
        Put32(records, 0); // pad
        Put32(records, 0); // data offset placeholder
        Put32(records, static_cast<uint32_t>(f.data.size()));
    }
    const uint32_t index_size = static_cast<uint32_t>(records.size() + 4);
    const uint32_t data_start = 7 + index_size;

    // Lay out the payload and fix the record offsets first; the derived key is
    // SHA1 over the *final* record bytes, so it must be computed afterwards.
    std::vector<uint8_t> data;
    size_t record_pos = 0;
    for (const auto &f : files) {
        const uint32_t off = data_start + static_cast<uint32_t>(data.size());
        const size_t field = record_pos + 4 + f.name.size() + 4;
        records[field + 0] = off & 0xFF;
        records[field + 1] = (off >> 8) & 0xFF;
        records[field + 2] = (off >> 16) & 0xFF;
        records[field + 3] = (off >> 24) & 0xFF;
        data.insert(data.end(), f.data.begin(), f.data.end());
        record_pos += 4 + f.name.size() + 12;
    }

    std::vector<uint8_t> hashed;
    Put32(hashed, static_cast<uint32_t>(files.size()));
    hashed.insert(hashed.end(), records.begin(), records.end());

    std::vector<uint8_t> key;
    if (version == '8') {
        key.resize(20);
        artc::Sha1(hashed.data(), hashed.size(), key.data());
        size_t offset = 0;
        for (const auto &f : files) {
            for (size_t i = 0; i < f.data.size(); ++i)
                data[offset + i] ^= key[i % key.size()];
            offset += f.data.size();
        }
    }

    std::vector<uint8_t> out;
    out.push_back('p');
    out.push_back('f');
    out.push_back(static_cast<uint8_t>(version));
    Put32(out, index_size);
    // The hashed region starts at offset 7: file_count then records.
    Put32(out, static_cast<uint32_t>(files.size()));
    out.insert(out.end(), records.begin(), records.end());
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::string WriteTemp(const std::vector<uint8_t> &bytes, const std::string &name) {
    const auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    out.close();
    return path.string();
}

void TestEncryptedCaseAndRange() {
    std::vector<FileSpec> files = {
        {"Data\\Background.PNG", {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H'}},
        {"data/background.png", {'1', '2', '3', '4'}}, // duplicate key, later
        {"script/init.lua", {'x'}},
    };
    const std::string path = WriteTemp(BuildPack('8', files), "artc_pf8_test.pfs");
    artc::Pf8Reader reader;
    Check(reader.Open(path), "open encrypted pack");
    Check(reader.Encrypted(), "pf8 reports encrypted");
    Check(reader.FileCount() == 3, "three entries");

    artc::Pf8Entry e;
    Check(reader.Find("data/background.png", e), "case-insensitive find");
    // First occurrence wins (the upper-case name was inserted first).
    Check(e.name == "Data\\Background.PNG", "first match wins");

    std::vector<uint8_t> full;
    Check(reader.Read(e, full), "full read");
    Check(full == std::vector<uint8_t>({'A','B','C','D','E','F','G','H'}), "decrypted payload");

    // Ranged reads must equal slices of the full read.
    for (size_t off = 0; off < full.size(); ++off) {
        for (size_t len = 1; off + len <= full.size(); ++len) {
            std::vector<uint8_t> part;
            Check(reader.ReadRange(e, off, len, part), "range read");
            Check(part == std::vector<uint8_t>(full.begin() + off, full.begin() + off + len),
                  "range equals slice");
        }
    }
    std::filesystem::remove(path);
}

void TestClearTextPf2() {
    std::vector<FileSpec> files = {
        {"movie/logo.mp4", {'M', 'O', 'V', 'I', 'E'}},
    };
    const std::string path = WriteTemp(BuildPack('2', files), "artc_pf2_test.pfs");
    artc::Pf8Reader reader;
    Check(reader.Open(path), "open pf2 pack");
    Check(!reader.Encrypted(), "pf2 reports clear text");
    std::vector<uint8_t> got;
    Check(reader.Read("MOVIE/logo.mp4", got), "pf2 case-insensitive read");
    Check(got == std::vector<uint8_t>({'M','O','V','I','E'}), "pf2 payload in the clear");
    std::filesystem::remove(path);
}

void TestShiftJisLookup() {
    // A container stores CP932 raw bytes for a Japanese name; a UTF-8 script
    // path must still resolve through the encoding fallback.
    const std::string utf8 = "背景/タイトル.png";
    std::string cp932;
    Check(artc::Utf8ToShiftJis(utf8, cp932), "encode cp932");
    std::vector<FileSpec> files = {{cp932, {'J'}}};
    const std::string path = WriteTemp(BuildPack('2', files), "artc_sjis_test.pfs");
    artc::Pf8Reader reader;
    Check(reader.Open(path), "open cp932-named pack");
    artc::Pf8Entry e;
    Check(reader.Find(utf8, e), "utf8 query matches cp932 entry");
    std::vector<uint8_t> got;
    Check(reader.Read(utf8, got), "read via utf8 query");
    Check(got == std::vector<uint8_t>({'J'}), "cp932 entry payload");
    std::filesystem::remove(path);
}

void TestDecodeToUtf8() {
    const std::string utf8 = "背景/タイトル.png";
    std::string cp932;
    Check(artc::Utf8ToShiftJis(utf8, cp932), "encode cp932 for decode test");
    std::string back;
    Check(artc::DecodeToUtf8(cp932, "cp932", back) && back == utf8, "cp932 decode");
    Check(artc::DecodeToUtf8(cp932, "shift_jis", back) && back == utf8, "shift_jis decode");
    Check(artc::DecodeToUtf8(utf8, "utf-8", back) && back == utf8, "utf-8 passthrough");
    Check(artc::DecodeToUtf8(utf8, "", back) && back == utf8, "empty charset passthrough");
}

void TestPackChainGap() {
    // base + .000 + .002 (a ripper-missing .001): the chain must still load
    // .002 instead of stopping at the gap.
    const std::string base = WriteTemp(BuildPack('8', {{"a.txt", {'A'}}}), "artc_gap_root.pfs");
    WriteTemp(BuildPack('8', {{"b.txt", {'B'}}}), "artc_gap_root.pfs.000");
    const std::string vol2 =
        WriteTemp(BuildPack('8', {{"c.txt", {'C'}}}), "artc_gap_root.pfs.002");

    artc::PackManager packs;
    Check(packs.OpenChain(base, {}), "open chain with a missing volume");
    Check(packs.Packs().size() == 3, "chain loads volumes past the gap");
    std::vector<uint8_t> out;
    Check(packs.Read("c.txt", out) && out == std::vector<uint8_t>({'C'}),
          "read a file stored after the gap");
    Check(packs.Read("a.txt", out) && out == std::vector<uint8_t>({'A'}), "base file still reads");

    std::filesystem::remove(base);
    std::filesystem::remove(base + ".000");
    std::filesystem::remove(vol2);
}

void TestDescriptorProvider() {
    const std::string path = WriteTemp(BuildPack('8', {{"provider.txt", {'P'}}}),
                                       "artc_provider_root.pfs");
    artc::PackManager::FileProvider provider;
    provider.openRead = [](const std::string &name) {
        return ::open(name.c_str(), O_RDONLY);
    };
    artc::PackManager packs;
    Check(packs.OpenChain(path, {}, provider), "open pack through descriptor provider");
    std::vector<uint8_t> out;
    Check(packs.Read("provider.txt", out) && out == std::vector<uint8_t>({'P'}),
          "read packed entry through retained descriptor");
    std::filesystem::remove(path);
}

} // namespace

void TestCp932TrailBytesAndReverseTable() {
    // CP932 characters whose trail byte is 0x5C ('\\') or 0x41 ('A'):
    // ソ = 0x83 0x5C, 表 = 0x95 0x5C, ア = 0x83 0x41.
    const std::string cp932_path = std::string("BG\\") + "\x83\x5c" + "\\" + "\x95\x5c\x83\x41" + ".PNG";
    const std::string expected_norm = std::string("BG/") + "\x83\x5c" + "/" + "\x95\x5c\x83\x41" + ".PNG";
    const std::string expected_key = std::string("bg/") + "\x83\x5c" + "/" + "\x95\x5c\x83\x41" + ".png";
    Check(artc::NormalizePackName(cp932_path) == expected_norm,
          "NormalizePackName preserves CP932 0x5C trail bytes");
    Check(artc::NormalizeLookupKey(cp932_path) == expected_key,
          "NormalizeLookupKey preserves CP932 0x5C and 0x41..0x5A trail bytes");
    // UTF-8 path where the last byte of 'あ' (0xE3 0x81 0x82) is 0x82 (a CP932 lead byte)
    // followed by '\\' and 'B' must still normalize cleanly!
    Check(artc::NormalizeLookupKey("あ\\B") == "あ/b",
          "NormalizeLookupKey normalizes UTF-8 paths without misclassifying UTF-8 as CP932");

    // Pack lookup for CP932 filename containing ソ/表/ア via UTF-8 query.
    const std::string utf8_name = "BG/ソ/表ア.PNG";
    std::string encoded_cp932;
    Check(artc::Utf8ToShiftJis(utf8_name, encoded_cp932), "UTF-8 -> CP932 encode for ソ/表/ア");
    Check(encoded_cp932 == expected_norm, "CP932 bytes match ソ/表/ア");
    const std::string path = WriteTemp(BuildPack('2', {{cp932_path, {'S', 'J'}}}),
                                       "artc_cp932_trail_test.pfs");
    artc::Pf8Reader reader;
    Check(reader.Open(path), "open pack with CP932 0x5C trail-byte name");
    std::vector<uint8_t> got;
    Check(reader.Read("bg/ソ/表ア.png", got) && got == std::vector<uint8_t>({'S', 'J'}),
          "UTF-8 query resolves CP932 0x5C/0x41 trail-byte entry");
    std::filesystem::remove(path);

    // Reverse table must pick standard Windows CP932 over IBM extensions:
    // U+2160 ('Ⅰ') -> standard 0x87 0x54 (not IBM 0xFA 0x4A)
    // U+3231 ('㈱') -> standard 0x87 0x8A (not IBM)
    // U+2116 ('№') -> standard 0x87 0x82 (not IBM)
    std::string roman;
    Check(artc::Utf8ToShiftJis("\xE2\x85\xA0", roman) && roman.size() == 2 &&
              static_cast<unsigned char>(roman[0]) == 0x87 &&
              static_cast<unsigned char>(roman[1]) == 0x54,
          "Utf8ToShiftJis picks standard Windows CP932 0x8754 over IBM 0xFA4A for U+2160");
    std::string numero;
    Check(artc::Utf8ToShiftJis("\xE2\x84\x96", numero) && numero.size() == 2 &&
              static_cast<unsigned char>(numero[0]) == 0x87 &&
              static_cast<unsigned char>(numero[1]) == 0x82,
          "Utf8ToShiftJis picks standard Windows CP932 0x8782 for U+2116");
}

void TestPf8HardeningAndSha1Empty() {
    // Zero-length SHA-1 with nullptr input must not trigger UB memcpy(tail, nullptr, 0).
    uint8_t digest[20]{};
    artc::Sha1(nullptr, 0, digest);
    const std::string empty_hex = artc::Sha1Hex(nullptr, 0);
    Check(empty_hex == "da39a3ee5e6b4b0d3255bfef95601890afd80709",
          "Sha1(nullptr, 0) matches empty SHA-1 digest");

    // Malformed index_size exceeding actual file size must be rejected cleanly.
    {
        std::vector<uint8_t> bad = {'p', 'f', '8'};
        Put32(bad, 0x7FFFFFFFu); // huge index_size
        Put32(bad, 1u);
        const std::string p = WriteTemp(bad, "artc_bad_idx.pfs");
        artc::Pf8Reader r;
        Check(!r.Open(p), "reject pf8 with index_size > file size");
        std::filesystem::remove(p);
    }
    // Malformed file_count exceeding table_bytes / 16 must be rejected cleanly.
    {
        std::vector<uint8_t> bad = {'p', 'f', '2'};
        Put32(bad, 20u);         // index_size = 20 -> table_bytes = 16 (max 1 entry)
        Put32(bad, 0x10000000u); // bogus huge file_count
        bad.resize(7 + 20, 0);
        const std::string p = WriteTemp(bad, "artc_bad_count.pfs");
        artc::Pf8Reader r;
        Check(!r.Open(p), "reject pf8 with file_count > table_bytes/16");
        std::filesystem::remove(p);
    }
    // Malformed name_len = 0xFFFFFFF8 (pos + name_len + 12 wraparound on 32-bit).
    {
        std::vector<uint8_t> bad = {'p', 'f', '2'};
        Put32(bad, 20u); // table_bytes = 16
        Put32(bad, 1u);  // file_count = 1
        Put32(bad, 0xFFFFFFF8u); // wrap-around name_len
        Put32(bad, 0u);
        Put32(bad, 0u);
        Put32(bad, 0u);
        const std::string p = WriteTemp(bad, "artc_bad_namelen.pfs");
        artc::Pf8Reader r;
        Check(!r.Open(p), "reject pf8 with wrap-around name_len");
        std::filesystem::remove(p);
    }
}

void TestNonContiguousWindowsPatchesAndLooseOverride() {
    const auto dir = std::filesystem::temp_directory_path() / "artc_win_patches_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto write_pack = [&](const std::string &fname, const std::vector<FileSpec> &files) {
        const auto bytes = BuildPack('6', files);
        std::ofstream out(dir / fname, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    };
    write_pack("HENPRI.pfs", {{"v.txt", {'0'}}, {"base.txt", {'B'}}});
    write_pack("HENPRI.pfs.000", {{"v.txt", {'1'}}});
    write_pack("HENPRI.pfs.010", {{"v.txt", {'2'}}});
    write_pack("HENPRI.pfs.014", {{"v.txt", {'3'}}});
    write_pack("HENPRI.pfs.020", {{"v.txt", {'4'}}});
    write_pack("HENPRI.pfs.060", {{"v.txt", {'5'}}});
    write_pack("HENPRI.pfs.061", {{"v.txt", {'6'}}});
    write_pack("HENPRI.pfs.120", {{"v.txt", {'7'}}}); // > 63!

    artc::PackManager packs;
    Check(packs.OpenChain((dir / "HENPRI.pfs").string(), {}),
          "open non-contiguous Windows .000/.010..061/.120 patch chain");
    Check(packs.Packs().size() == 8, "all 8 non-contiguous volumes loaded in sorted order");
    std::vector<uint8_t> out;
    Check(packs.Read("v.txt", out) && out == std::vector<uint8_t>({'7'}),
          "highest patch suffix (.120) wins over earlier volumes");
    Check(packs.Read("base.txt", out) && out == std::vector<uint8_t>({'B'}),
          "base pack entry still visible through patch chain");

    // Loose file on disk takes precedence over packed entries (Windows CPackFile parity).
    {
        std::ofstream loose(dir / "v.txt", std::ios::binary | std::ios::trunc);
        loose << "L";
    }
    Check(packs.Read("v.txt", out) && out == std::vector<uint8_t>({'L'}),
          "loose file on disk overrides packed entry");

    std::filesystem::remove_all(dir);
}

int main() {
    TestEncryptedCaseAndRange();
    TestClearTextPf2();
    TestShiftJisLookup();
    TestDecodeToUtf8();
    TestPackChainGap();
    TestDescriptorProvider();
    TestCp932TrailBytesAndReverseTable();
    TestPf8HardeningAndSha1Empty();
    TestNonContiguousWindowsPatchesAndLooseOverride();
    if (g_failures == 0) std::cout << "pf8_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
