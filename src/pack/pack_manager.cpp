#include "pack/pack_manager.h"
#include "util/byteutil.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <utility>
#include <unistd.h>

namespace artc {
namespace {
std::filesystem::path LoosePath(const std::string& base, const std::string& raw_name) {
    const std::string name = NormalizePackName(raw_name);
    const auto relative=std::filesystem::path(name).lexically_normal();
    if(base.empty() || relative.empty() || relative.is_absolute()) return {};
    for(const auto& part:relative) if(part=="..") return {};
    return std::filesystem::path(base).parent_path()/relative;
}

std::string AsciiLower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Match `<base_filename>.DDD` where DDD is 000..999 (HENPRI.exe scans 0..999
// inclusive, e.g. `.000, .010..014, .020, .060, .061`).
bool ParsePatchSuffix(const std::string &candidate_name,
                      const std::string &base_name_lower,
                      uint32_t *index_out) {
    if (candidate_name.size() != base_name_lower.size() + 4) return false;
    if (candidate_name[base_name_lower.size()] != '.') return false;
    if (AsciiLower(candidate_name.substr(0, base_name_lower.size())) != base_name_lower)
        return false;
    const char *d = candidate_name.c_str() + base_name_lower.size() + 1;
    if (!std::isdigit(static_cast<unsigned char>(d[0])) ||
        !std::isdigit(static_cast<unsigned char>(d[1])) ||
        !std::isdigit(static_cast<unsigned char>(d[2])))
        return false;
    *index_out = static_cast<uint32_t>((d[0] - '0') * 100 + (d[1] - '0') * 10 + (d[2] - '0'));
    return true;
}

bool ReadLooseFile(const std::filesystem::path &path, std::vector<uint8_t> &out) {
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec)) return false;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return false;
    const auto size = input.tellg();
    if (size < 0 || static_cast<uint64_t>(size) > 0x7fffffff) return false;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    input.seekg(0);
    if (size && !input.read(reinterpret_cast<char *>(bytes.data()), size)) return false;
    out = std::move(bytes);
    return true;
}
}

bool PackManager::OpenChain(const std::string &base_path,
                            const std::vector<uint8_t> &key) {
    return OpenChain(base_path, key, {});
}

bool PackManager::OpenChain(const std::string &base_path,
                            const std::vector<uint8_t> &key,
                            const FileProvider &provider) {
    packs_.clear();
    base_path_ = base_path;
    provider_ = provider;
    auto base = std::make_unique<Pf8Reader>();
    const int base_fd = provider_.openRead ? provider_.openRead(base_path) : -1;
    const bool opened = base_fd >= 0 ? base->OpenFd(base_path, base_fd, key)
                                     : (!provider_.openRead && base->Open(base_path, key));
    if (!opened) return false;
    packs_.push_back(std::move(base));

    // Patch volumes are `<base>.000` .. `.999` (HENPRI.exe CPackFile scans
    // 0..999 / 0x3e8, allowing non-contiguous gaps such as Win HENPRI's
    // `.000, .010..014, .020, .060, .061`). Mount existing volumes in ascending
    // numeric suffix order so "later pack wins" holds without renaming.
    auto try_open_patch = [&](const std::string &patch_path) {
        auto patch = std::make_unique<Pf8Reader>();
        const int patch_fd = provider_.openRead ? provider_.openRead(patch_path) : -1;
        const bool ok = patch_fd >= 0 ? patch->OpenFd(patch_path, patch_fd, key)
                                      : (!provider_.openRead && patch->Open(patch_path, key));
        if (ok) packs_.push_back(std::move(patch));
    };

    const std::filesystem::path base_fs(base_path);
    const std::string base_name_lower = AsciiLower(base_fs.filename().string());
    std::vector<std::pair<uint32_t, std::string>> patches;

    if (provider_.list) {
        const std::string parent = base_fs.parent_path().string();
        std::vector<std::string> names;
        if (provider_.list(parent, names)) {
            for (const auto &name : names) {
                uint32_t idx = 0;
                if (ParsePatchSuffix(name, base_name_lower, &idx)) {
                    const std::string full = parent.empty() ? name : (parent + "/" + name);
                    patches.emplace_back(idx, full);
                }
            }
        }
        std::sort(patches.begin(), patches.end());
        for (const auto &p : patches) try_open_patch(p.second);
    } else if (provider_.openRead) {
        for (uint32_t idx = 0; idx < 1000; ++idx) {
            char suffix[16];
            std::snprintf(suffix, sizeof(suffix), ".%03u", idx);
            try_open_patch(base_path + suffix);
        }
    } else {
        std::error_code ec;
        const std::filesystem::path dir =
            base_fs.parent_path().empty() ? std::filesystem::path(".") : base_fs.parent_path();
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            std::error_code file_ec;
            if (!entry.is_regular_file(file_ec)) continue;
            uint32_t idx = 0;
            if (ParsePatchSuffix(entry.path().filename().string(), base_name_lower, &idx))
                patches.emplace_back(idx, entry.path().string());
        }
        std::sort(patches.begin(), patches.end());
        for (const auto &p : patches) try_open_patch(p.second);
    }
    return true;
}

bool PackManager::OpenLooseDir(const std::string &dir) {
    return OpenLooseDir(dir, {});
}

bool PackManager::OpenLooseDir(const std::string &dir,
                               const FileProvider &provider) {
    packs_.clear();
    base_path_.clear();
    provider_ = {};
    if (dir.empty()) return false;

    std::string trimmed = dir;
    while (trimmed.size() > 1 && (trimmed.back() == '/' || trimmed.back() == '\\'))
        trimmed.pop_back();

    if (!provider.list && !provider.read && !provider.openRead) {
        std::error_code ec;
        if (!std::filesystem::is_directory(trimmed, ec)) return false;
    }

    provider_ = provider;
    base_path_ = (trimmed == "/") ? "/system.ini" : (trimmed + "/system.ini");

    bool has_ini = false;
    if (provider_.read) {
        std::vector<uint8_t> probe;
        has_ini = Read("system.ini", probe);
    } else {
        has_ini = Exists("system.ini");
    }
    if (!has_ini) {
        base_path_.clear();
        provider_ = {};
        return false;
    }
    return true;
}

bool PackManager::Read(const std::string &name, std::vector<uint8_t> &out) const {
    // On the local filesystem, HENPRI.exe checks loose files on disk BEFORE
    // `.pfs` archives (CPackFile::Open 0x14017ceff). When a FileProvider is
    // installed (Android SAF), packed entries stay pack-first so the provider's
    // sidecar callback is never invoked for packed assets.
    const auto path = LoosePath(base_path_, name);
    if (!provider_.read && !provider_.openRead && ReadLooseFile(path, out))
        return true;

    // later-pack-wins: walk the chain backwards
    for (auto it = packs_.rbegin(); it != packs_.rend(); ++it) {
        if ((*it)->Read(name, out)) return true;
    }
    // Sidecar fallback for FileProvider hosts (e.g. movies beside the PFS).
    if (path.empty()) return false;
    if (provider_.read) return provider_.read(path, out);
    return ReadLooseFile(path, out);
}

bool PackManager::Exists(const std::string &name) const {
    const auto path = LoosePath(base_path_, name);
    std::error_code error;
    if (!provider_.read && !provider_.openRead && !path.empty() &&
        std::filesystem::is_regular_file(path, error))
        return true;

    Pf8Entry e;
    for (auto it = packs_.rbegin(); it != packs_.rend(); ++it) {
        if ((*it)->Find(name, e)) return true;
    }
    if (provider_.openRead) {
        if (path.empty()) return false;
        const int fd = provider_.openRead(path);
        if (fd < 0) return false;
        ::close(fd);
        return true;
    }
    return !path.empty() && std::filesystem::is_regular_file(path, error);
}

std::string PackManager::FindFont() const {
    std::string fallback;
    for (auto it = packs_.rbegin(); it != packs_.rend(); ++it) {
        for (const Pf8Entry &e : (*it)->Entries()) {
            const size_t dot = e.name.rfind('.');
            if (dot == std::string::npos) continue;
            const std::string ext = e.name.substr(dot);
            if (ext != ".ttf" && ext != ".otf") continue;
            if (e.name.find("font/") != std::string::npos ||
                e.name.find("font\\") != std::string::npos) {
                return e.name; // preferred: pack font directory
            }
            if (fallback.empty()) fallback = e.name;
        }
    }
    if (fallback.empty() && packs_.empty() && !base_path_.empty() &&
        !provider_.read && !provider_.openRead) {
        const auto root = std::filesystem::path(base_path_).parent_path();
        auto scan_dir = [](const std::filesystem::path &dir,
                           const std::string &prefix) -> std::string {
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec)) return {};
            std::vector<std::string> found;
            for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
                std::error_code fec;
                if (!entry.is_regular_file(fec)) continue;
                const std::string fname = entry.path().filename().string();
                const size_t dot = fname.rfind('.');
                if (dot == std::string::npos) continue;
                const std::string ext = AsciiLower(fname.substr(dot));
                if (ext == ".ttf" || ext == ".otf") found.push_back(prefix + fname);
            }
            std::sort(found.begin(), found.end());
            return found.empty() ? std::string{} : found.front();
        };
        if (std::string in_font = scan_dir(root / "font", "font/"); !in_font.empty())
            return in_font;
        return scan_dir(root, "");
    }
    return fallback;
}

} // namespace artc
