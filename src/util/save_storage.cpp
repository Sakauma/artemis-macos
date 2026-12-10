#include "util/save_storage.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <zlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
namespace artc {
namespace {
constexpr size_t max_bytes=64*1024*1024;
constexpr int max_symlink_hops=16;

// Resolve all existing components AND any dangling symlinks (intermediate or
// leaf) so a symlink pointing outside `base` — even to a non-existent target —
// can never escape the save directory.
bool ResolveTargetPath(const std::filesystem::path& input,
                       std::filesystem::path& resolved) {
    namespace fs = std::filesystem;
    fs::path cur = input;
    for (int hop = 0; hop <= max_symlink_hops; ++hop) {
        std::error_code ec;
        cur = fs::weakly_canonical(cur, ec);
        if (ec) return false;

        bool followed = false;
        fs::path prefix;
        for (auto it = cur.begin(); it != cur.end(); ++it) {
            prefix /= *it;
            std::error_code st_ec;
            const auto st = fs::symlink_status(prefix, st_ec);
            if (st_ec) {
                if (st_ec == std::errc::no_such_file_or_directory ||
                    st_ec == std::errc::not_a_directory) {
                    break;
                }
                return false;
            }
            if (fs::is_symlink(st)) {
                if (hop == max_symlink_hops) return false;
                std::error_code lnk_ec;
                const fs::path link_target = fs::read_symlink(prefix, lnk_ec);
                if (lnk_ec) return false;
                fs::path next = link_target.is_absolute()
                                    ? link_target
                                    : prefix.parent_path() / link_target;
                for (auto tail = std::next(it); tail != cur.end(); ++tail) {
                    next /= *tail;
                }
                cur = std::move(next);
                followed = true;
                break;
            }
        }
        if (!followed) {
            resolved = std::move(cur);
            return true;
        }
    }
    return false;
}
}
std::string SavePath(const std::string& directory,const std::string& file) {
    if(directory.empty()||file.empty())return {};
    // Resolve symlinks in the base so a chain directory whose savedata/ is a
    // symlink still matches the absolute slot paths some titles hardcode.
    std::error_code canon;
    auto base=std::filesystem::weakly_canonical(std::filesystem::path(directory),canon);
    if(canon) base=std::filesystem::path(directory).lexically_normal();
    const std::filesystem::path given(file);
    const std::filesystem::path candidate = given.is_absolute() ? given : (base / given);
    std::filesystem::path target;
    if(!ResolveTargetPath(candidate,target)) return {};
    const auto relative=target.lexically_relative(base);
    if(relative.empty() || relative=="." || *relative.begin()=="..")return {};
    return target.string();
}
bool ReadSaveFile(const std::string& path,std::vector<uint8_t>& out) {
    std::ifstream in(path,std::ios::binary|std::ios::ate);
    if(!in)return false;
    const auto size=in.tellg();
    if(size<0 || static_cast<size_t>(size)>max_bytes)return false;
    std::vector<uint8_t> next(static_cast<size_t>(size));in.seekg(0);
    if(!next.empty() && !in.read(reinterpret_cast<char*>(next.data()),next.size()))return false;
    out=std::move(next);return true;
}
bool WriteSaveFile(const std::string& path,const std::vector<uint8_t>& bytes) {
    if(path.empty() || bytes.size()>max_bytes)return false;
    static std::atomic<uint64_t> serial{0};
    const auto tmp=path+".tmp."+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+
        "."+std::to_string(++serial);
    bool ok=false;
    const int fd=open(tmp.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
    if(fd<0)return false;
    size_t done=0;
    while(done<bytes.size()) {
        const auto n=write(fd,bytes.data()+done,bytes.size()-done);
        if(n<0 && errno==EINTR)continue;
        if(n<=0)break;done+=n;
    }
    ok=done==bytes.size() && fsync(fd)==0;
    if(close(fd)!=0)ok=false;
    if(ok)ok=std::rename(tmp.c_str(),path.c_str())==0;
    if(!ok)std::remove(tmp.c_str());
    return ok;
}
bool EncodeVariableBank(const VariableBank& vars,bool checkpoint,std::vector<uint8_t>& out) {
    if(vars.size()>65536)return false;
    std::vector<uint8_t> bytes;
    auto put=[&](uint32_t n){for(int i=0;i<4;++i)bytes.push_back(uint8_t(n>>(i*8)));};
    if(checkpoint){bytes={'A','R','C','V'};put(1);}
    put(vars.size());
    for(const auto& v:vars) {
        if(v.first.size()>1024*1024 || v.second.size()>16*1024*1024 ||
           bytes.size()+v.first.size()+v.second.size()+12>max_bytes)return false;
        put(v.first.size());bytes.insert(bytes.end(),v.first.begin(),v.first.end());
        put(v.second.size());bytes.insert(bytes.end(),v.second.begin(),v.second.end());
    }
    if(checkpoint)put(crc32(0,bytes.data(),bytes.size()));
    out=std::move(bytes);return true;
}
bool DecodeVariableBank(const std::vector<uint8_t>& bytes,bool checkpoint,VariableBank& out) {
    if(bytes.size()<4 || bytes.size()>max_bytes)return false;
    size_t pos=0,end=bytes.size();bool valid=true;
    auto get=[&]()->uint32_t {
        if(end-pos<4){valid=false;return 0;}
        uint32_t n=0;for(int i=0;i<4;++i)n|=uint32_t(bytes[pos++])<<(i*8);return n;
    };
    if(checkpoint) {
        if(bytes.size()<16 || std::string(bytes.begin(),bytes.begin()+4)!="ARCV")return false;
        pos=4;if(get()!=1)return false;
        pos=bytes.size()-4;const auto expected=get();
        if(crc32(0,bytes.data(),bytes.size()-4)!=expected)return false;
        pos=8;end=bytes.size()-4;
    }
    const auto count=get();if(count>65536)return false;VariableBank next;
    auto string=[&](size_t max)->std::string {
        const auto n=get();if(!valid||n>max||n>end-pos){valid=false;return {};}
        std::string s(reinterpret_cast<const char*>(bytes.data()+pos),n);pos+=n;return s;
    };
    for(uint32_t i=0;i<count;++i){auto k=string(1024*1024),v=string(16*1024*1024);
        if(!valid || !next.emplace(std::move(k),std::move(v)).second)return false;}
    if(!valid||pos!=end)return false;out=std::move(next);return true;
}
}
