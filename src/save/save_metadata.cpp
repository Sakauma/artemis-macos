#include "save/save_metadata.h"
extern "C" {
#include "lua.h"
}
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <string>
#include <sys/stat.h>

namespace artc {
namespace {

struct FreeDeleter {
    void operator()(char* p) const noexcept { std::free(p); }
};

struct RepairCtx {
    const char* directory = nullptr;
    const char* input_data = nullptr;
    size_t input_size = 0;
    char* output_data = nullptr;
    size_t output_size = 0;
    bool changed = false;
};

// Pure C++ filesystem probe with zero Lua API calls so all std::string /
// std::ifstream destructors always run before returning to Lua-protected code,
// and no C++ exception can escape into C-mode Lua.
bool ProbeSlotDate(const char* directory, const char* name, size_t name_len,
                   int out_fields[6]) noexcept {
    if (!directory || !name || name_len == 0) return false;
    if (std::memchr(name, '\0', name_len) != nullptr) return false;
    try {
        const std::string path = SavePath(directory, std::string(name, name_len) + ".dat");
        if (path.empty()) return false;
        char magic[4]{};
        std::ifstream file(path, std::ios::binary);
        file.read(magic, 4);
        const bool our_slot = !std::memcmp(magic, "ARCV", 4) ||
                              !std::memcmp(magic, "BOWS", 4) ||
                              !std::memcmp(magic, "BOWX", 4);
        struct stat st{};
        std::tm date{};
        if (file.gcount() != 4 || !our_slot || stat(path.c_str(), &st) != 0) return false;
        if (localtime_r(&st.st_mtime, &date) == nullptr) return false;
        out_fields[0] = date.tm_year + 1900;
        out_fields[1] = date.tm_mon + 1;
        out_fields[2] = date.tm_mday;
        out_fields[3] = date.tm_hour;
        out_fields[4] = date.tm_min;
        out_fields[5] = date.tm_sec;
        return true;
    } catch (...) {
        return false;
    }
}

// Executed inside lua_cpcall: contains ONLY trivial POD locals across Lua API
// calls so any Lua error/OOM longjmp cannot bypass a C++ destructor.
int RepairProtected(lua_State* L) {
    auto* ctx = static_cast<RepairCtx*>(lua_touserdata(L, 1));
    if (!ctx || !lua_checkstack(L, 12)) return 0;

    lua_getglobal(L, "pluto");
    if (!lua_istable(L, -1)) return 0;
    const int pluto_idx = lua_gettop(L);

    lua_getfield(L, pluto_idx, "unpersist");
    if (!lua_isfunction(L, -1)) return 0;
    lua_newtable(L);
    lua_pushlstring(L, ctx->input_data, ctx->input_size);
    if (lua_pcall(L, 2, 1, 0) != 0 || !lua_istable(L, -1)) return 0;
    const int root = lua_gettop(L);

    lua_getfield(L, root, "saveslot");
    if (!lua_istable(L, -1)) return 0;
    const int slots = lua_gettop(L);

    bool changed = false;
    lua_pushnil(L);
    while (lua_next(L, slots)) {
        const int slot = lua_gettop(L);
        if (lua_istable(L, slot)) {
            lua_getfield(L, slot, "date");
            const bool empty = lua_isnil(L, -1) ||
                               (lua_istable(L, -1) && lua_objlen(L, -1) == 0);
            lua_pop(L, 1);
            if (empty) {
                lua_getfield(L, slot, "file");
                int fields[6]{};
                bool probed = false;
                if (lua_type(L, -1) == LUA_TSTRING) {
                    size_t name_len = 0;
                    const char* name = lua_tolstring(L, -1, &name_len);
                    probed = ProbeSlotDate(ctx->directory, name, name_len, fields);
                }
                lua_pop(L, 1);
                if (probed) {
                    lua_newtable(L);
                    for (int i = 0; i < 6; ++i) {
                        lua_pushinteger(L, fields[i]);
                        lua_rawseti(L, -2, i + 1);
                    }
                    lua_setfield(L, slot, "date");
                    changed = true;
                }
            }
        }
        lua_pop(L, 1);
    }

    if (changed) {
        lua_getfield(L, pluto_idx, "persist");
        if (!lua_isfunction(L, -1)) return 0;
        lua_newtable(L);
        lua_pushvalue(L, root);
        if (lua_pcall(L, 2, 1, 0) != 0 || lua_type(L, -1) != LUA_TSTRING) return 0;
        size_t out_size = 0;
        const char* out_ptr = lua_tolstring(L, -1, &out_size);
        if (!out_ptr) return 0;
        char* copy = static_cast<char*>(std::malloc(out_size > 0 ? out_size : 1));
        if (!copy) return 0;
        if (out_size > 0) std::memcpy(copy, out_ptr, out_size);
        ctx->output_data = copy;
        ctx->output_size = out_size;
        ctx->changed = true;
    }
    return 0;
}

}  // namespace

bool RepairCompatibilitySaveDates(lua_State* L, VariableBank& bank,
                                  const std::string& directory) {
    if (!L) return false;
    auto entry = bank.find("g.system");
    if (entry == bank.end()) return false;

    RepairCtx ctx;
    ctx.directory = directory.c_str();
    ctx.input_data = entry->second.data();
    ctx.input_size = entry->second.size();

    const int top = lua_gettop(L);
    const int status = lua_cpcall(L, RepairProtected, &ctx);
    lua_settop(L, top);

    std::unique_ptr<char, FreeDeleter> owned(ctx.output_data);
    if (status != 0 || !ctx.changed || !owned) return false;
    entry->second.assign(owned.get(), ctx.output_size);
    return true;
}

}  // namespace artc
