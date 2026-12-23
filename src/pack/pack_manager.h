// pack_manager.h — multi-pack resolution over a base .pfs plus its patch chain.
//
// Behavior spec (from engine docs + samples):
//   * a game ships `xxx.pfs` and optional patch packs `xxx.pfs.000`, `.001`, ...
//   * lookup order is later-pack-wins: a name present in a patch pack resolves
//     there; names missing from patches fall through to the base pack
//   * every pack in the chain shares the same XOR key (title-dependent)
#pragma once
#include "pack/pf8_reader.h"

#include <memory>
#include <functional>
#include <string>
#include <vector>

namespace artc {

class PackManager {
public:
    struct FileProvider {
        // Return an owned, seekable read-only descriptor, or -1.
        std::function<int(const std::string &)> openRead;
        // Return direct child names for a logical directory.
        std::function<bool(const std::string &, std::vector<std::string> &)> list;
        // Read a loose sidecar file. Packed entries do not use this callback.
        std::function<bool(const std::string &, std::vector<uint8_t> &)> read;
    };
    // `base_path` is the main pack; patch packs `base_path.000` and upward are
    // opened while they exist. All packs share `key`.
    bool OpenChain(const std::string &base_path, const std::vector<uint8_t> &key);
    bool OpenChain(const std::string &base_path, const std::vector<uint8_t> &key,
                   const FileProvider &provider);

    // Mount a loose-files-only directory containing `system.ini` (no .pfs
    // archive). Preserves the same path-traversal checks as loose overrides.
    bool OpenLooseDir(const std::string &dir);
    bool OpenLooseDir(const std::string &dir, const FileProvider &provider);

    // Resolve a name across the chain (patch packs win). Returns the content.
    bool Read(const std::string &name, std::vector<uint8_t> &out) const;
    bool Exists(const std::string &name) const;

    // Self-contained, thread-safe positional range stream (owns its file
    // descriptor or memory fallback, so it remains valid even if PackManager
    // is destroyed or re-opened). Supports concurrent POSIX pread + PF8 XOR
    // phase decryption without whole-file buffering.
    class Stream {
    public:
        ~Stream();
        Stream(const Stream &) = delete;
        Stream &operator=(const Stream &) = delete;

        uint64_t Size() const { return size_; }
        // Positional read up to `len` bytes at `offset` into `dst`.
        // Thread-safe. Returns bytes read (0 on EOF or len==0), or -1 on error.
        int64_t ReadAt(uint64_t offset, uint8_t *dst, size_t len) const;
        bool ReadRange(uint64_t offset, size_t len, std::vector<uint8_t> &out) const;

    private:
        friend class PackManager;
        Stream() = default;

        std::shared_ptr<SharedFd> shared_fd_;
        uint64_t base_offset_ = 0;
        uint64_t size_ = 0;
        std::vector<uint8_t> key_;
        std::vector<uint8_t> memory_;
        bool use_memory_ = false;
    };

    // Thread-safe range streaming and size query with the exact same loose-file
    // and later-pack-wins priority as Read().
    std::shared_ptr<Stream> OpenStream(const std::string &name) const;
    bool FileSize(const std::string &name, uint64_t &size_out) const;
    bool ReadRange(const std::string &name, uint64_t offset, size_t len,
                   std::vector<uint8_t> &out) const;
    int64_t ReadRangeInto(const std::string &name, uint64_t offset,
                          uint8_t *dst, size_t len) const;

    // First TTF/OTF in the chain (prefers entries under font/); "" when none.
    std::string FindFont() const;

    const std::vector<std::unique_ptr<Pf8Reader>> &Packs() const { return packs_; }
    // Base pack path passed to OpenChain (the primary .pfs / chain base).
    const std::string &PackPath() const { return base_path_; }

private:
    std::vector<std::unique_ptr<Pf8Reader>> packs_;
    std::string base_path_;
    FileProvider provider_;
};

} // namespace artc
