// artc.cpp — host CLI test tool for the compat engine.
//
//   artc list   <pack> --key <hex>            list pf8 table entries
//   artc verify <pack> --key <hex>            decrypt-first-file magic sanity check
//   artc extract <pack> <name> [--key <hex>] [-o out]
//   artc extractall <pack> -o <dir> [--ext ast,lua]  bulk extract
//   artc ini     <pack> <name> [--key <hex>]  print an ini from the pack
//   artc runlua  <pack> <script> --key <hex> [--os <os>]  boot the Lua bridge
#include "config/ini.h"
#include "core/engine_context.h"
#include "log/logger.h"
#include "pack/pack_manager.h"
#include "pack/psb.h"
#include "render/emote_model.h"
#include "script/lua_engine.h"
#include "script/asb_parser.h"
#include "script/iet_interpreter.h"
#include "util/byteutil.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

using namespace artc;

namespace artc {
int RunDrive(const std::string &pack, const std::string &osName, int frames,
             const std::vector<std::string> &tapSpecs,
             const std::vector<std::string> &asserts);
} // namespace artc

namespace {

bool IsSafeRelativePath(const std::string &rel, std::filesystem::path *clean_out) {
    if (rel.empty() || rel.find('\0') != std::string::npos) return false;
    const std::filesystem::path raw(rel);
    if (raw.is_absolute() || raw.has_root_name() || raw.has_root_directory()) return false;
    const std::filesystem::path norm = raw.lexically_normal();
    if (norm.empty() || norm.is_absolute() || norm.has_root_name() || norm.has_root_directory())
        return false;
    bool has_component = false;
    for (const auto &part : norm) {
        if (part == ".." || part == "." || part.empty()) return false;
        has_component = true;
    }
    if (!has_component) return false;
    if (clean_out) *clean_out = norm;
    return true;
}

bool PathStaysWithinRoot(const std::filesystem::path &root_canon,
                         const std::filesystem::path &candidate) {
    std::error_code ec;
    const std::filesystem::path cand_canon = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) return false;
    const std::filesystem::path rel = cand_canon.lexically_relative(root_canon);
    if (rel.empty()) return true;
    for (const auto &part : rel) {
        if (part == "..") return false;
        break;
    }
    return !rel.is_absolute();
}

int Usage() {
    std::fprintf(stderr,
        "usage:\n"
        "  artc list    <pack> --key <hex>\n"
        "  artc verify  <pack> --key <hex>\n"
        "  artc extract <pack> <name> [--key <hex>] [-o <out>]\n"
        "  artc extractall <pack> -o <dir> [--ext ast,lua] [--key <hex>]\n"
        "                       bulk-extract entries (optionally by extension)\n"
        "  artc ini     <pack> <name> [--key <hex>]\n"
        "  artc runlua  <pack> <script> --key <hex> [--os windows]\n"
        "  artc runiet  <pack> <script> --os windows   (auto key)\n"
        "  artc asb     <pack> <name>                  decode a compiled .asb script\n"
        "  artc psb     <pack> <name>                  dump a PSB tree / E-mote info\n"
        "  artc drive   <pack> [--os android|windows] [--frames N]\n"
        "                       [--tap x,y@frame ...] [--journey title|prologue]\n"
        "                       [--assert SUBSTR ...]  host frame-loop harness\n");
    return 2;
}

} // namespace

int main(int argc, char **argv) {
#ifndef ARTC_VERSION
#define ARTC_VERSION "0.0.0"
#endif
    // `artc --version` / `artc -v`: report the packaged version (installed
    // builds and release tarballs get it from the project version).
    if (argc == 2 &&
        (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-v") == 0)) {
        std::printf("artemis-runtime %s\n", ARTC_VERSION);
        return 0;
    }
    if (argc < 3) return Usage();
    const std::string cmd = argv[1];
    const std::string pack = argv[2];

    std::string key_hex, name, out_path, os_name = "windows";
    std::string ext_filter;
    bool have_key = false;
    int frames = 3000;
    std::vector<std::string> taps;
    std::vector<std::string> asserts;
    std::string journey;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--key" && i + 1 < argc) { key_hex = argv[++i]; have_key = true; }
        else if (a == "-o" && i + 1 < argc) out_path = argv[++i];
        else if (a == "--ext" && i + 1 < argc) ext_filter = argv[++i];
        else if (a == "--os" && i + 1 < argc) os_name = argv[++i];
        else if (a == "--frames" && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (a == "--tap" && i + 1 < argc) { taps.emplace_back(argv[++i]); }
        else if (a == "--assert" && i + 1 < argc) { asserts.emplace_back(argv[++i]); }
        else if (a == "--journey" && i + 1 < argc) { journey = argv[++i]; }
        else name = a;
    }
    // Deterministic journey presets: advance the common flows with periodic
    // centre taps so a real pack can be regression-driven without a human.
    if (!journey.empty()) {
        int end = journey == "title" ? 700 : journey == "prologue" ? 2200 : 0;
        if (end == 0) { std::fprintf(stderr, "unknown journey: %s\n", journey.c_str()); return 2; }
        for (int f = 20; f <= end; f += 60) taps.push_back("640,400@" + std::to_string(f));
    }
    std::vector<uint8_t> key;
    if (have_key && !ParseHexKey(key_hex, key)) {
        std::fprintf(stderr, "bad key hex\n");
        return 2;
    }

    // Directory-capable commands use EngineContext::Open, which resolves both
    // game directories and direct `.pfs` files (plus patch chains). Run them
    // before opening a single Pf8Reader so passing a directory succeeds.
    if (cmd == "drive") {
        return RunDrive(pack, os_name, frames, taps, asserts);
    }

    if (cmd == "runlua" || cmd == "runiet") {
        if (name.empty()) return Usage();
        // Headless assembly (no GL): EngineContext owns the graph; audio tags
        // no-op on this path exactly as the old host stub did.
        auto ctx = std::make_unique<artc::EngineContext>();
        if (!ctx->Open(pack, os_name, key)) return 1;
        if (!ctx->Start(/*with_compositor=*/false)) return 1;
        std::printf("packs loaded: %zu\n", ctx->packs().Packs().size());
        std::string err;
        if (cmd == "runlua" && !ctx->lua().RunPackScript(name, &err)) {
            std::fprintf(stderr, "lua error: %s\n", err.c_str());
            return 1;
        }
        if (cmd == "runlua")
            std::printf("lua script finished: %s\n", name.c_str());
        if (cmd == "runiet") {
            artc::IetRunner iet(&ctx->packs(), &ctx->lua());
            if (!iet.Run(name)) return 1;
            std::printf("iet finished: %s (stopped=%d)\n", name.c_str(),
                        iet.Stopped() ? 1 : 0);
        }
        return 0;
    }

    Pf8Reader reader;
    if (!reader.Open(pack, key)) {
        std::fprintf(stderr, "not a parseable pf8 pack: %s\n", pack.c_str());
        return 1;
    }

    if (cmd == "list") {
        for (const Pf8Entry &e : reader.Entries())
            std::printf("%-64s off=0x%08llx size=%u\n", e.name.c_str(),
                        static_cast<unsigned long long>(e.offset), e.size);
        std::fprintf(stderr, "total: %u files\n", reader.FileCount());
        return 0;
    }

    if (cmd == "verify") {
        // sanity: decrypt the first entries and print their leading bytes
        int n = 0;
        for (const Pf8Entry &e : reader.Entries()) {
            if (n++ >= 4) break;
            std::vector<uint8_t> out;
            if (!reader.Read(e, out)) continue;
            std::printf("%-48s %s\n", e.name.c_str(), ToHex(out.data(), 8).c_str());
        }
        return 0;
    }

    if (cmd == "extractall") {
        // Bulk extraction for census/diff work: `--ext a,b` keeps entries whose
        // (lowercased) suffix matches. Names are normalised to forward slashes
        // and written under <dir>; directories are created as needed.
        if (out_path.empty()) {
            std::fprintf(stderr, "extractall needs -o <dir>\n");
            return Usage();
        }
        std::vector<std::string> exts;
        for (size_t start = 0; start < ext_filter.size();) {
            size_t end = ext_filter.find(',', start);
            if (end == std::string::npos) end = ext_filter.size();
            std::string ext = ext_filter.substr(start, end - start);
            for (char &c : ext) c = (char)std::tolower((unsigned char)c);
            if (!ext.empty()) exts.push_back(ext[0] == '.' ? ext : "." + ext);
            start = end + 1;
        }
        std::error_code root_ec;
        std::filesystem::create_directories(out_path, root_ec);
        const std::filesystem::path out_root =
            std::filesystem::weakly_canonical(std::filesystem::path(out_path), root_ec);
        if (root_ec) {
            std::fprintf(stderr, "extractall: invalid output directory: %s\n", out_path.c_str());
            return 1;
        }
        size_t written = 0;
        for (const Pf8Entry &e : reader.Entries()) {
            std::string rel = NormalizePackName(e.name);
            if (!exts.empty()) {
                std::string lower = rel;
                for (char &c : lower) c = (char)std::tolower((unsigned char)c);
                bool match = false;
                for (const std::string &ext : exts)
                    if (lower.size() >= ext.size() &&
                        lower.compare(lower.size() - ext.size(), ext.size(), ext) == 0) {
                        match = true;
                        break;
                    }
                if (!match) continue;
            }
            std::filesystem::path clean_rel;
            if (!IsSafeRelativePath(rel, &clean_rel)) {
                std::fprintf(stderr, "extractall: skipping unsafe path: %s\n", rel.c_str());
                continue;
            }
            const std::filesystem::path dest = (out_root / clean_rel).lexically_normal();
            if (!PathStaysWithinRoot(out_root, dest.parent_path())) {
                std::fprintf(stderr, "extractall: skipping path escaping output dir: %s\n",
                             rel.c_str());
                continue;
            }
            std::vector<uint8_t> out;
            if (!reader.Read(e, out)) continue;
            std::error_code ec;
            std::filesystem::create_directories(dest.parent_path(), ec);
            if (ec || !PathStaysWithinRoot(out_root, dest)) {
                std::fprintf(stderr, "extractall: skipping path escaping output dir: %s\n",
                             rel.c_str());
                continue;
            }
            FILE *fp = std::fopen(dest.string().c_str(), "wb");
            if (!fp) continue;
            std::fwrite(out.data(), 1, out.size(), fp);
            std::fclose(fp);
            ++written;
        }
        std::printf("extracted %zu files -> %s\n", written, out_path.c_str());
        return 0;
    }

    if (cmd == "extract") {
        if (name.empty()) return Usage();
        std::vector<uint8_t> out;
        if (!reader.Read(name, out)) {
            std::fprintf(stderr, "extract failed: %s\n", name.c_str());
            return 1;
        }
        std::string dest = out_path;
        if (dest.empty()) {
            const std::string normalized = NormalizePackName(name);
            std::filesystem::path clean_rel;
            if (!IsSafeRelativePath(normalized, &clean_rel)) {
                std::fprintf(stderr, "extract: unsafe default output path: %s (pass -o)\n",
                             normalized.c_str());
                return 1;
            }
            dest = clean_rel.string();
        }
        FILE *fp = std::fopen(dest.c_str(), "wb");
        if (!fp) return 1;
        std::fwrite(out.data(), 1, out.size(), fp);
        std::fclose(fp);
        std::printf("extracted %zu B -> %s\n", out.size(), dest.c_str());
        return 0;
    }

    if (cmd == "ini") {
        if (name.empty()) return Usage();
        std::vector<uint8_t> out;
        if (!reader.Read(name, out)) return 1;
        std::fwrite(out.data(), 1, out.size(), stdout);
        return 0;
    }

    if (cmd == "asb") {
        if (name.empty()) return Usage();
        Pf8Reader reader2;
        if (!reader2.Open(pack, key)) return 1;
        Pf8Entry e;
        if (!reader2.Find(name, e)) { std::fprintf(stderr, "not found: %s\n", name.c_str()); return 1; }
        std::vector<uint8_t> img;
        if (!reader2.Read(e, img)) return 1;
        AsbScript script;
        if (!ParseAsb(img, &script)) { std::fprintf(stderr, "asb parse failed\n"); return 1; }
        for (const AsbLine &ln : script.lines) {
            if (ln.is_label) { std::printf("*%s\n", ln.command.c_str()); continue; }
            std::printf("[%s", ln.command.c_str());
            for (const auto &kv : ln.attrs)
                std::printf(" %s=\"%s\"", kv.first.c_str(), kv.second.c_str());
            std::printf("]\n");
        }
        return 0;
    }

    if (cmd == "psb") {
        if (name.empty()) return Usage();
        Pf8Reader reader2;
        if (!reader2.Open(pack, key)) return 1;
        std::vector<uint8_t> img;
        if (!reader2.Read(name, img)) { std::fprintf(stderr, "not found: %s\n", name.c_str()); return 1; }
        PsbDocument doc;
        std::string error;
        if (!DecodePsb(img, doc, error)) { std::fprintf(stderr, "psb: %s\n", error.c_str()); return 1; }
        std::printf("PSB v%d root=%zu bytes\n", doc.version, doc.bytes.size());
        std::function<void(const PsbValue &, int)> dump = [&](const PsbValue &v, int depth) {
            if (depth > 8) return;
            std::string pad(static_cast<size_t>(depth) * 2, ' ');
            switch (v.type) {
            case PsbValue::Object:
                for (const auto &kv : v.object) {
                    std::printf("%s%s:\n", pad.c_str(), kv.first.c_str());
                    dump(kv.second, depth + 1);
                }
                break;
            case PsbValue::Array:
                std::printf("%s[%zu]\n", pad.c_str(), v.array.size());
                if (!v.array.empty() && depth < 3) dump(v.array.front(), depth + 1);
                break;
            case PsbValue::String: std::printf("%s\"%s\"\n", pad.c_str(), v.string.c_str()); break;
            case PsbValue::Number: std::printf("%s%g\n", pad.c_str(), v.number); break;
            case PsbValue::Boolean: std::printf("%s%s\n", pad.c_str(), v.number ? "true" : "false"); break;
            case PsbValue::Resource: std::printf("%s<resource %u%s>\n", pad.c_str(), v.resource, v.extra ? " extra" : ""); break;
            default: std::printf("%s(null)\n", pad.c_str()); break;
            }
        };
        dump(doc.root, 0);
        EmoteModel model;
        if (model.Load(doc, error)) {
            std::printf("E-mote: %zu timeline(s), %zu variable(s)\n",
                        model.Timelines().size(), model.Variables().size());
            for (const auto &kv : model.Timelines())
                std::printf("  timeline %s (last=%g loop=%g..%g)\n", kv.first.c_str(),
                            kv.second.last_time, kv.second.loop_begin, kv.second.loop_end);
        }
        return 0;
    }

    return Usage();
}
