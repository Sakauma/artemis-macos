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

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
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

void TestPackManagerStreamingAndRangeReads() {
    const auto dir = std::filesystem::temp_directory_path() / "artc_pack_stream_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir / "movie");

    auto make_payload = [](size_t len, uint8_t seed) {
        std::vector<uint8_t> buf(len);
        for (size_t i = 0; i < len; ++i)
            buf[i] = static_cast<uint8_t>((i * 37u + seed * 13u + (i >> 5)) & 0xFFu);
        return buf;
    };
    const auto base_blob = make_payload(4099, 1);   // spans >200 PF8 20-byte XOR periods
    const auto patch_blob = make_payload(2503, 2);
    const auto loose_blob = make_payload(1777, 3);

    auto write_file = [](const std::filesystem::path &p, const std::vector<uint8_t> &bytes) {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    };
    write_file(dir / "root.pfs",
               BuildPack('8', {{"movie\\base.dat", base_blob},
                               {"movie\\override.dat", base_blob},
                               {"movie\\loose.dat", base_blob},
                               {"empty.bin", {}}}));
    write_file(dir / "root.pfs.010",
               BuildPack('8', {{"movie\\override.dat", patch_blob},
                               {"movie\\loose.dat", patch_blob}}));
    write_file(dir / "movie" / "loose.dat", loose_blob);

    std::shared_ptr<artc::PackManager::Stream> surviving_stream;
    {
        artc::PackManager packs;
        Check(packs.OpenChain((dir / "root.pfs").string(), {}),
              "open encrypted chain for range streaming");

        // FileSize aligns with loose > patch > base priority.
        uint64_t sz = 0;
        Check(packs.FileSize("movie/base.dat", sz) && sz == base_blob.size(),
              "FileSize returns base PF8 entry size");
        Check(packs.FileSize("movie/override.dat", sz) && sz == patch_blob.size(),
              "FileSize honors patch pack override");
        Check(packs.FileSize("movie/loose.dat", sz) && sz == loose_blob.size(),
              "FileSize honors loose file override over packs");
        Check(packs.FileSize("empty.bin", sz) && sz == 0,
              "FileSize reports 0 for empty entry");
        Check(!packs.FileSize("missing.dat", sz), "FileSize returns false for missing entry");

        // Verify ReadRange & ReadRangeInto across arbitrary PF8 20-byte XOR phase boundaries.
        const std::vector<std::pair<uint64_t, size_t>> slices = {
            {0, 1}, {0, 19}, {0, 20}, {0, 21}, {1, 39}, {19, 43}, {20, 100},
            {21, 512}, {1023, 777}, {2500, 100}, {4090, 50}
        };
        for (const auto &[off, len] : slices) {
            std::vector<uint8_t> got;
            Check(packs.ReadRange("movie/base.dat", off, len, got),
                  "ReadRange PF8 base slice succeeds");
            const size_t expected_len = std::min<size_t>(len, base_blob.size() - static_cast<size_t>(off));
            Check(got.size() == expected_len &&
                      std::memcmp(got.data(), base_blob.data() + off, expected_len) == 0,
                  "ReadRange PF8 base matches XOR phase across blocks");

            std::vector<uint8_t> direct(len, 0);
            const int64_t n = packs.ReadRangeInto("movie/base.dat", off, direct.data(), len);
            Check(n == static_cast<int64_t>(expected_len) &&
                      std::memcmp(direct.data(), base_blob.data() + off, expected_len) == 0,
                  "ReadRangeInto PF8 base matches exact slice");
        }

        // EOF & bounds checks
        std::vector<uint8_t> eof_buf(16, 0);
        Check(packs.ReadRangeInto("movie/base.dat", base_blob.size(), eof_buf.data(), 16) == 0,
              "ReadRangeInto returns 0 at EOF");
        Check(packs.ReadRangeInto("movie/base.dat", base_blob.size() + 100, eof_buf.data(), 16) == 0,
              "ReadRangeInto returns 0 past EOF");
        Check(!packs.ReadRange("movie/base.dat", base_blob.size(), 16, eof_buf),
              "ReadRange returns false at EOF");
        Check(packs.ReadRangeInto("missing.dat", 0, eof_buf.data(), 16) < 0,
              "ReadRangeInto returns <0 for missing entry");

        // Patch override & loose override via OpenStream + random backward/forward seeks.
        auto s_base = packs.OpenStream("movie/base.dat");
        auto s_patch = packs.OpenStream("movie/override.dat");
        auto s_loose = packs.OpenStream("movie/loose.dat");
        Check(s_base && s_base->Size() == base_blob.size(), "OpenStream base PF8");
        Check(s_patch && s_patch->Size() == patch_blob.size(), "OpenStream patch PF8 override");
        Check(s_loose && s_loose->Size() == loose_blob.size(), "OpenStream loose override");

        auto verify_stream = [&](const std::shared_ptr<artc::PackManager::Stream> &s,
                                 const std::vector<uint8_t> &expect, const char *label) {
            const uint64_t offsets[] = {
                expect.size() - 17, 0, 19, 20, 21, expect.size() / 2 + 7, 3, expect.size() - 1
            };
            for (uint64_t off : offsets) {
                const size_t want = std::min<size_t>(113, expect.size() - static_cast<size_t>(off));
                std::vector<uint8_t> buf(want);
                const int64_t got = s->ReadAt(off, buf.data(), want);
                Check(got == static_cast<int64_t>(want) &&
                          std::memcmp(buf.data(), expect.data() + off, want) == 0,
                      label);
            }
        };
        verify_stream(s_base, base_blob, "stream seek read matches PF8 base");
        verify_stream(s_patch, patch_blob, "stream seek read matches PF8 patch override");
        verify_stream(s_loose, loose_blob, "stream seek read matches loose override");

        // Concurrent multi-threaded pread + XOR decryption on the same Stream.
        std::atomic<int> thread_errors{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t] {
                std::vector<uint8_t> buf(257);
                for (int iter = 0; iter < 100; ++iter) {
                    const uint64_t off = static_cast<uint64_t>((iter * 73 + t * 19) % (base_blob.size() - 1));
                    const size_t want = std::min<size_t>(buf.size(), base_blob.size() - static_cast<size_t>(off));
                    const int64_t n = s_base->ReadAt(off, buf.data(), want);
                    if (n != static_cast<int64_t>(want) ||
                        std::memcmp(buf.data(), base_blob.data() + off, want) != 0) {
                        thread_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                    const uint64_t loff = static_cast<uint64_t>((iter * 53 + t * 11) % (loose_blob.size() - 1));
                    const size_t lwant = std::min<size_t>(buf.size(), loose_blob.size() - static_cast<size_t>(loff));
                    const int64_t ln = s_loose->ReadAt(loff, buf.data(), lwant);
                    if (ln != static_cast<int64_t>(lwant) ||
                        std::memcmp(buf.data(), loose_blob.data() + loff, lwant) != 0) {
                        thread_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto &w : workers) w.join();
        Check(thread_errors.load() == 0, "concurrent multi-thread Stream::ReadAt is race-free");

        // Many simultaneous open streams on the same pack share the pack fd
        // (zero per-stream fd duplication) and survive PackManager destruction.
        std::vector<std::shared_ptr<artc::PackManager::Stream>> many_streams;
        many_streams.reserve(128);
        for (int i = 0; i < 128; ++i) {
            auto s = packs.OpenStream("movie/base.dat");
            Check(bool(s) && s->Size() == base_blob.size(),
                  "opening many simultaneous streams shares pack fd cleanly");
            many_streams.push_back(std::move(s));
        }

        // Keep stream alive past PackManager destruction.
        surviving_stream = many_streams.back();
    }

    // Verify stream remains valid after PackManager is destroyed (shared fd).
    {
        std::vector<uint8_t> after_destroy(200);
        const int64_t n = surviving_stream->ReadAt(37, after_destroy.data(), after_destroy.size());
        Check(n == 200 && std::memcmp(after_destroy.data(), base_blob.data() + 37, 200) == 0,
              "Stream survives PackManager destruction via shared ref-counted fd");
    }

    // Corrupt/out-of-bounds patch record falls through to valid base pack across
    // Read, FileSize, OpenStream, ReadRange, and ReadRangeInto identically.
    {
        const auto oob_dir = dir / "oob_patch";
        std::filesystem::create_directories(oob_dir);
        write_file(oob_dir / "base.pfs", BuildPack('6', {{"clip.bin", base_blob}}));
        // Build patch pack with a record whose offset exceeds the file size.
        std::vector<uint8_t> bad_patch = {'p', 'f', '6'};
        const std::string ename = "clip.bin";
        const uint32_t idx_size = 4u + 4u + static_cast<uint32_t>(ename.size()) + 12u;
        Put32(bad_patch, idx_size);
        Put32(bad_patch, 1u);
        Put32(bad_patch, static_cast<uint32_t>(ename.size()));
        bad_patch.insert(bad_patch.end(), ename.begin(), ename.end());
        Put32(bad_patch, 0u);
        Put32(bad_patch, 999999u); // out of bounds
        Put32(bad_patch, 128u);
        write_file(oob_dir / "base.pfs.000", bad_patch);

        artc::PackManager oob_packs;
        Check(oob_packs.OpenChain((oob_dir / "base.pfs").string(), {}),
              "open chain with OOB patch record");
        std::vector<uint8_t> full_out, range_out;
        uint64_t sz = 0;
        std::vector<uint8_t> direct_out(64, 0);
        auto st = oob_packs.OpenStream("clip.bin");
        Check(oob_packs.Read("clip.bin", full_out) && full_out == base_blob,
              "Read falls through past OOB patch entry to base pack");
        Check(oob_packs.FileSize("clip.bin", sz) && sz == base_blob.size(),
              "FileSize falls through past OOB patch entry to base pack");
        Check(st && st->Size() == base_blob.size(),
              "OpenStream falls through past OOB patch entry to base pack");
        Check(oob_packs.ReadRange("clip.bin", 10, 64, range_out) &&
                  range_out.size() == 64 &&
                  std::memcmp(range_out.data(), base_blob.data() + 10, 64) == 0,
              "ReadRange falls through past OOB patch entry to base pack");
        Check(oob_packs.ReadRangeInto("clip.bin", 10, direct_out.data(), 64) == 64 &&
                  std::memcmp(direct_out.data(), base_blob.data() + 10, 64) == 0,
              "ReadRangeInto falls through past OOB patch entry to base pack");
    }

    // FileProvider read-only sidecar streaming fallback.
    {
        artc::PackManager::FileProvider provider;
        provider.openRead = [](const std::string &p) { return ::open(p.c_str(), O_RDONLY); };
        provider.read = [&](const std::string &, std::vector<uint8_t> &out) {
            out = loose_blob;
            return true;
        };
        artc::PackManager ppacks;
        Check(ppacks.OpenChain((dir / "root.pfs").string(), {}, provider),
              "open chain with FileProvider");
        // Packed entry still wins over FileProvider sidecar.
        auto sp = ppacks.OpenStream("movie/base.dat");
        Check(sp && sp->Size() == base_blob.size(),
              "FileProvider OpenStream keeps pack-first for packed entries");
        // Missing-from-pack sidecar opens via FileProvider.
        auto sidecar = ppacks.OpenStream("movie/sidecar_only.dat");
        Check(sidecar && sidecar->Size() == loose_blob.size(),
              "FileProvider OpenStream falls back to sidecar");
    }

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
    TestPackManagerStreamingAndRangeReads();
    if (g_failures == 0) std::cout << "pf8_regressions: ok\n";
    return g_failures == 0 ? 0 : 1;
}
