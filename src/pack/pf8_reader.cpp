#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include "pack/pf8_reader.h"
#include "pack/sha1.h"
#include "util/byteutil.h"
#include "util/encoding.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace artc {

SharedFd::~SharedFd() {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

Pf8Reader::~Pf8Reader() { Close(); }

void Pf8Reader::Close() {
    shared_fd_.reset();
    file_size_ = 0;
    entries_.clear();
    index_.clear();
}

// Positional read off the retained pack handle: one fd for the reader
// lifetime, pread with explicit offsets (safe for concurrent reads, no
// per-call fopen). All supported targets are POSIX.
bool Pf8Reader::ReadAt(uint64_t offset, void *buf, size_t len) const {
    if (len == 0) return true;
    if (!shared_fd_ || shared_fd_->fd < 0) return false;
    const uint64_t max_off = static_cast<uint64_t>(std::numeric_limits<off_t>::max());
    if (offset > max_off || static_cast<uint64_t>(len) > max_off - offset) return false;
    auto *p = static_cast<uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        const ssize_t n = ::pread(shared_fd_->fd, p + done, len - done,
                                  static_cast<off_t>(offset + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

bool Pf8Reader::Open(const std::string &path, const std::vector<uint8_t> &key) {
    int flags = O_RDONLY;
#if defined(O_CLOEXEC)
    flags |= O_CLOEXEC;
#endif
    const int fd = ::open(path.c_str(), flags);
    if (fd < 0) return false;
    return OpenFd(path, fd, key);
}

bool Pf8Reader::OpenFd(const std::string &path, int fd,
                       const std::vector<uint8_t> &key) {
    Close();
    path_ = path;
    key_ = key;
    encrypted_ = true;

    if (fd < 0) return false;
    shared_fd_ = std::make_shared<SharedFd>(fd);

    struct stat st{};
    if (::fstat(shared_fd_->fd, &st) != 0 || st.st_size < 11) {
        Close();
        return false;
    }
    file_size_ = static_cast<uint64_t>(st.st_size);

    uint8_t header[11];
    if (!ReadAt(0, header, sizeof(header)) ||
        std::memcmp(header, "pf", 2) != 0) {
        Close();
        return false;
    }
    // '8' is the encrypted generation; '2'/'6' are the PF6-era layout, which
    // stores data in the clear but keeps the same record table.
    const char version = static_cast<char>(header[2]);
    if (version != '8' && version != '2' && version != '6') {
        Close();
        return false;
    }
    encrypted_ = (version == '8');
    if (!encrypted_) key_.clear(); // never XOR a clear-text container
    auto rd32 = [&](const uint8_t *p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    };
    const uint32_t index_size = rd32(header + 3);
    const uint32_t file_count = rd32(header + 7);

    // Cap index_size against both the actual file size and a 256 MiB ceiling
    // so a malformed header cannot trigger multi-GB allocation.
    constexpr uint64_t kMaxIndexBytes = 256ull * 1024ull * 1024ull;
    if (index_size <= 4u ||
        static_cast<uint64_t>(index_size) > file_size_ - 7u ||
        static_cast<uint64_t>(index_size) > kMaxIndexBytes) {
        Close();
        return false;
    }

    // Auto key derivation: SHA1 over the hashed region [7, 7 + index_size).
    if (encrypted_ && key_.empty()) {
        std::vector<uint8_t> hashed(static_cast<size_t>(index_size));
        if (!ReadAt(7, hashed.data(), hashed.size())) {
            Close();
            return false;
        }
        key_.resize(20);
        Sha1(hashed.data(), hashed.size(), key_.data());
    }

    // Record table: [11, 7 + index_size). Each record is at least 16 bytes
    // (name_len + pad + offset + size), bounding real entry counts.
    const size_t table_bytes = static_cast<size_t>(index_size - 4u);
    std::vector<uint8_t> table(table_bytes);
    if (!ReadAt(11, table.data(), table.size())) {
        Close();
        return false;
    }

    const size_t max_entries = table_bytes / 16u;
    if (file_count > max_entries) {
        Close();
        return false;
    }
    entries_.reserve(file_count);
    index_.reserve(file_count);
    size_t pos = 0;
    for (uint32_t n = 0; n < file_count && pos + 4 <= table.size(); ++n) {
        const uint32_t name_len = static_cast<uint32_t>(table[pos]) |
                                 (static_cast<uint32_t>(table[pos + 1]) << 8) |
                                 (static_cast<uint32_t>(table[pos + 2]) << 16) |
                                 (static_cast<uint32_t>(table[pos + 3]) << 24);
        pos += 4;
        if (table.size() - pos < 12 || name_len > table.size() - pos - 12) break;
        Pf8Entry e;
        e.name.assign(reinterpret_cast<const char *>(table.data()) + pos, name_len);
        pos += name_len;
        auto rd = [&]() -> uint32_t {
            const uint32_t v = static_cast<uint32_t>(table[pos]) |
                              (static_cast<uint32_t>(table[pos + 1]) << 8) |
                              (static_cast<uint32_t>(table[pos + 2]) << 16) |
                              (static_cast<uint32_t>(table[pos + 3]) << 24);
            pos += 4;
            return v;
        };
        (void)rd(); // pad
        e.offset = rd();
        e.size = rd();
        // First record wins (original engine behavior): emplace does not
        // overwrite an existing key, keeping the earliest entry visible.
        index_.emplace(NormalizeLookupKey(e.name), entries_.size());
        entries_.push_back(std::move(e));
    }
    return !entries_.empty();
}

bool Pf8Reader::Find(const std::string &name, Pf8Entry &out) const {
    // Case-insensitive, first record wins (original engine behavior).
    const std::string want = NormalizeLookupKey(name);
    const auto it = index_.find(want);
    if (it != index_.end()) { out = entries_[it->second]; return true; }
    // Shift_JIS fallback: a UTF-8 query against a CP932-named container.
    std::string cp932;
    if (Utf8ToShiftJis(name, cp932)) {
        const std::string want2 = NormalizeLookupKeyCp932(cp932);
        if (want2 != want) {
            const auto it2 = index_.find(want2);
            if (it2 != index_.end()) { out = entries_[it2->second]; return true; }
        }
    }
    return false;
}

void Pf8Reader::DecryptRange(uint8_t *data, size_t len, uint64_t offset) const {
    if (key_.empty()) return; // passthrough when no key configured
    // Behavior note: the XOR phase restarts at each file's data start
    // (verified: files deep inside packs decrypt cleanly from phase 0).
    // A range read starts mid-stream, so begin at the matching phase.
    const size_t phase = static_cast<size_t>(offset % key_.size());
    for (size_t i = 0; i < len; ++i)
        data[i] ^= key_[(phase + i) % key_.size()];
}

bool Pf8Reader::Read(const Pf8Entry &e, std::vector<uint8_t> &out) const {
    if (e.offset == 0 || e.size == 0) { out.clear(); return true; } // empty entry
    if (e.offset > file_size_ || e.size > file_size_ - e.offset) {
        out.clear();
        return false;
    }
    out.resize(e.size);
    if (!ReadAt(e.offset, out.data(), out.size())) {
        out.clear();
        return false;
    }
    DecryptRange(out.data(), out.size(), 0);
    return true;
}

bool Pf8Reader::ReadRange(const Pf8Entry &e, uint64_t offset, size_t len,
                          std::vector<uint8_t> &out) const {
    out.clear();
    if (e.offset == 0 || e.size == 0 || len == 0) return true;
    if (offset >= e.size) return false;
    if (e.offset > file_size_ || e.size > file_size_ - e.offset) return false;
    const size_t avail = static_cast<size_t>(e.size - offset);
    const size_t want = len < avail ? len : avail;
    out.resize(want);
    if (!ReadAt(e.offset + offset, out.data(), want)) {
        out.clear();
        return false;
    }
    DecryptRange(out.data(), out.size(), offset);
    return true;
}

int64_t Pf8Reader::ReadRangeInto(const Pf8Entry &e, uint64_t offset,
                                 uint8_t *dst, size_t len) const {
    if (len == 0) return 0;
    if (!dst) return -1;
    if (e.offset == 0 || e.size == 0) return 0;
    if (e.offset > file_size_ || e.size > file_size_ - e.offset) return -1;
    if (offset >= e.size) return 0;
    const uint64_t avail = static_cast<uint64_t>(e.size) - offset;
    const size_t want = static_cast<size_t>(
        std::min<uint64_t>(static_cast<uint64_t>(len), avail));
    if (!ReadAt(e.offset + offset, dst, want)) return -1;
    DecryptRange(dst, want, offset);
    return static_cast<int64_t>(want);
}

int Pf8Reader::DuplicateFd() const {
    if (!shared_fd_ || shared_fd_->fd < 0) return -1;
    int dup_fd = -1;
#if defined(F_DUPFD_CLOEXEC)
    dup_fd = ::fcntl(shared_fd_->fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd >= 0) return dup_fd;
#endif
    dup_fd = ::dup(shared_fd_->fd);
    if (dup_fd >= 0) ::fcntl(dup_fd, F_SETFD, FD_CLOEXEC);
    return dup_fd;
}

bool Pf8Reader::Read(const std::string &name, std::vector<uint8_t> &out) const {
    Pf8Entry e;
    if (!Find(name, e)) return false;
    return Read(e, out);
}

} // namespace artc
