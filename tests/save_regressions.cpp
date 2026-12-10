// save_regressions.cpp — atomic save pipeline + variable-bank codec.
//
// The save path is O_EXCL temp + fsync + rename; the rename is the only commit
// point. These cases prove that invariant under injected failures (crash
// litter, full disk via RLIMIT_FSIZE, read-only directory) without ever
// touching a real game save. All fixtures are generated in a temp dir.

#include "util/save_storage.h"
#include "save/native_save.h"
#include "save/save_metadata.h"
#include "script/pluto_codec.h"
#include "script/pluto_lua.h"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

#include <zlib.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
void Check(bool ok, const std::string &what) {
    if (!ok) {
        ++g_failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

std::string ReadAll(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void WriteRaw(const std::string &path, const std::string &bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), (std::streamsize)bytes.size());
}

} // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() /
                         ("artc_save_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string target = (dir / "system.dat").string();

    // 1) round trip + SavePath containment
    {
        std::vector<uint8_t> bytes{'A', 'R', 'C', 'V', 1, 2, 3};
        Check(artc::WriteSaveFile(target, bytes), "atomic write succeeds");
        std::vector<uint8_t> back;
        Check(artc::ReadSaveFile(target, back) && back == bytes, "read-back matches");
        // SavePath canonicalises the base (the chain directory's savedata/ is a
        // symlink, and on macOS /var resolves to /private/var), so the expected
        // value is the canonical form, not the literal temp path.
        std::error_code canon_ec;
        const std::string target_canon =
            fs::weakly_canonical(dir / "system.dat", canon_ec).string();
        Check(artc::SavePath(dir.string(), "system.dat") == target_canon,
              "SavePath joins the directory");
        Check(artc::SavePath(dir.string(), "../escape.dat").empty(),
              "SavePath rejects escapes");
    }

    // 2) crash litter is not a commit: a stale temp file must not affect reads
    {
        WriteRaw(target + ".tmp.999.999", "GARBAGE");
        std::vector<uint8_t> back;
        Check(artc::ReadSaveFile(target, back) && back.size() == 7 && back[0] == 'A',
              "stale temp file leaves the committed save intact");
    }

    // 3) crash mid-write (child killed by RLIMIT_FSIZE while writing): the old
    //    save survives because the rename never happens.
    {
        std::vector<uint8_t> old_bytes{'O', 'L', 'D'};
        Check(artc::WriteSaveFile(target, old_bytes), "seed old save");
        const pid_t pid = fork();
        Check(pid >= 0, "fork");
        if (pid == 0) {
            // Child: cap the file size below the payload, then attempt a big
            // atomic write. The write must fail; exit code carries the result.
            struct rlimit rl{};
            rl.rlim_cur = 4096;
            rl.rlim_max = 4096;
            setrlimit(RLIMIT_FSIZE, &rl);
            signal(SIGXFSZ, SIG_IGN);
            std::vector<uint8_t> big(256 * 1024, 'X');
            _exit(artc::WriteSaveFile(target, big) ? 0 : 3);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        Check(WIFEXITED(status) && WEXITSTATUS(status) == 3,
              "oversized write fails cleanly (no partial commit)");
        std::vector<uint8_t> back;
        Check(artc::ReadSaveFile(target, back) && back == old_bytes,
              "old save intact after failed write");
    }

    // 4) read-only directory: explicit failure, old save intact
    {
        if (::geteuid() != 0) {   // root bypasses the permission check
            std::vector<uint8_t> old_bytes{'O', 'L', 'D'};
            Check(artc::WriteSaveFile(target, old_bytes), "seed before chmod");
            fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
            std::vector<uint8_t> big{'N', 'E', 'W'};
            Check(!artc::WriteSaveFile(target, big), "write into read-only dir fails");
            fs::permissions(dir, fs::perms::owner_all);
            std::vector<uint8_t> back;
            Check(artc::ReadSaveFile(target, back) && back == old_bytes,
                  "old save intact after permission failure");
        }
    }

    // 5) variable bank codec (with and without the ARCV checkpoint header)
    {
        artc::VariableBank vars{{"f.x", "1"}, {"t.name", "ゆき"}, {"s.flag", "on"}};
        for (const bool checkpoint : {false, true}) {
            std::vector<uint8_t> bytes;
            Check(artc::EncodeVariableBank(vars, checkpoint, bytes), "encode bank");
            if (checkpoint)
                Check(bytes.size() > 4 && bytes[0] == 'A' && bytes[1] == 'R',
                      "ARCV checkpoint header present");
            artc::VariableBank back;
            Check(artc::DecodeVariableBank(bytes, checkpoint, back) && back == vars,
                  "bank round trip");
            // Corruption is rejected (checkpoint) rather than silently loaded.
            std::vector<uint8_t> corrupt = bytes;
            corrupt[corrupt.size() / 2] ^= 0xFF;
            artc::VariableBank ignored;
            const bool decoded = artc::DecodeVariableBank(corrupt, checkpoint, ignored);
            if (checkpoint) Check(!decoded, "corrupt checkpoint rejected");
        }
        std::vector<uint8_t> truncated{1, 2};
        artc::VariableBank ignored;
        Check(!artc::DecodeVariableBank(truncated, false, ignored),
              "truncated bank rejected");
    }

    // 6) SavePath symlink containment (relative, dangling, loop, and inside-dir)
    {
        const fs::path outside = fs::temp_directory_path() /
            ("artc_save_outside_" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::remove_all(outside);
        fs::create_directories(outside);
        WriteRaw((outside / "secret.dat").string(), "SECRET");

        std::error_code ec;
        fs::create_symlink(outside, dir / "escape_dir", ec);
        Check(!ec, "create symlink to outside dir");
        fs::create_symlink(outside / "secret.dat", dir / "escape_file.dat", ec);
        Check(!ec, "create symlink to outside file");
        fs::create_symlink(outside / "nonexistent.dat", dir / "escape_dangling.dat", ec);
        Check(!ec, "create dangling symlink to outside file");
        fs::create_symlink(dir / "loop_b.dat", dir / "loop_a.dat", ec);
        fs::create_symlink(dir / "loop_a.dat", dir / "loop_b.dat", ec);
        fs::create_symlink(dir / "real_inside.dat", dir / "inside_link.dat", ec);

        Check(artc::SavePath(dir.string(), "escape_dir/out.dat").empty(),
              "SavePath rejects relative symlink to outside dir");
        Check(artc::SavePath(dir.string(), "escape_file.dat").empty(),
              "SavePath rejects relative symlink to outside file");
        Check(artc::SavePath(dir.string(), "escape_dangling.dat").empty(),
              "SavePath rejects dangling symlink to outside file");
        Check(artc::SavePath(dir.string(), "loop_a.dat").empty(),
              "SavePath rejects symlink loop");
        Check(artc::SavePath(dir.string(), (dir / "escape_dir" / "out.dat").string()).empty(),
              "SavePath rejects absolute symlink to outside dir");
        Check(!artc::SavePath(dir.string(), "inside_link.dat").empty(),
              "SavePath allows symlink pointing inside save dir");

        fs::remove_all(outside);
    }

    // 7) Native BOWS/BOWG OOM guard: tiny payloads claiming huge reserve() counts
    //    must be rejected immediately before allocating hundreds of MiB.
    {
        auto wrap_bows = [](const char *magic, const std::vector<uint8_t> &body) {
            std::vector<uint8_t> out(magic, magic + 4);
            auto put32 = [&](uint32_t v) {
                for (int i = 0; i < 4; ++i) out.push_back(uint8_t((v >> (i * 8)) & 0xFF));
            };
            put32(1003u);
            put32(static_cast<uint32_t>(body.size()));
            uLongf bound = compressBound(static_cast<uLong>(body.size()));
            std::vector<uint8_t> comp(bound);
            compress2(comp.data(), &bound, body.data(), static_cast<uLong>(body.size()), 6);
            out.insert(out.end(), comp.begin(), comp.begin() + bound);
            return out;
        };
        auto u32 = [](std::vector<uint8_t> &v, uint32_t n) {
            for (int i = 0; i < 4; ++i) v.push_back(uint8_t((n >> (i * 8)) & 0xFF));
        };

        // 7a) BOWS with field 3 caret claiming 262144 children in a tiny payload
        {
            std::vector<uint8_t> body;
            const uint32_t f24 = 0; u32(body, 0);
            const uint32_t f26 = static_cast<uint32_t>(body.size()); u32(body, 0);
            const uint32_t f30 = static_cast<uint32_t>(body.size()); u32(body, 0);
            const uint32_t f3 = static_cast<uint32_t>(body.size());
            u32(body, 0); u32(body, 0); u32(body, 0); u32(body, 0); // state, prev, file="", line
            u32(body, 262144u); // huge children count with 0 bytes remaining!
            const uint32_t dir_off = static_cast<uint32_t>(body.size());
            u32(body, 2);
            u32(body, 0); u32(body, 4);
            u32(body, 24); u32(body, f24); u32(body, 26); u32(body, f26);
            u32(body, 30); u32(body, f30); u32(body, 3); u32(body, f3);
            u32(body, f30); u32(body, 1); u32(body, 2); u32(body, f30);
            u32(body, dir_off);
            artc::NativeSave sink; std::string err;
            Check(!artc::DecodeNativeSave(wrap_bows("BOWS", body), sink, err),
                  "reject BOWS field 3 huge children reserve OOM");
        }
        // 7b) BOWS with field 4 caret stack claiming 262144 frames in a tiny payload
        {
            std::vector<uint8_t> body;
            const uint32_t f24 = 0; u32(body, 0);
            const uint32_t f26 = static_cast<uint32_t>(body.size()); u32(body, 0);
            const uint32_t f30 = static_cast<uint32_t>(body.size()); u32(body, 0);
            const uint32_t f4 = static_cast<uint32_t>(body.size());
            u32(body, 262144u);
            const uint32_t dir_off = static_cast<uint32_t>(body.size());
            u32(body, 2);
            u32(body, 0); u32(body, 4);
            u32(body, 24); u32(body, f24); u32(body, 26); u32(body, f26);
            u32(body, 30); u32(body, f30); u32(body, 4); u32(body, f4);
            u32(body, f30); u32(body, 1); u32(body, 2); u32(body, f30);
            u32(body, dir_off);
            artc::NativeSave sink; std::string err;
            Check(!artc::DecodeNativeSave(wrap_bows("BOWS", body), sink, err),
                  "reject BOWS field 4 huge stack reserve OOM");
        }
        // 7c) BOWS with field 36 macros claiming 262144 strings in a tiny payload
        {
            std::vector<uint8_t> body;
            const uint32_t f24 = 0; u32(body, 0);
            const uint32_t f26 = static_cast<uint32_t>(body.size()); u32(body, 0);
            const uint32_t f30 = static_cast<uint32_t>(body.size()); u32(body, 0);
            const uint32_t f36 = static_cast<uint32_t>(body.size());
            u32(body, 262144u);
            const uint32_t dir_off = static_cast<uint32_t>(body.size());
            u32(body, 2);
            u32(body, 0); u32(body, 4);
            u32(body, 24); u32(body, f24); u32(body, 26); u32(body, f26);
            u32(body, 30); u32(body, f30); u32(body, 36); u32(body, f36);
            u32(body, f30); u32(body, 1); u32(body, 2); u32(body, f30);
            u32(body, dir_off);
            artc::NativeSave sink; std::string err;
            Check(!artc::DecodeNativeSave(wrap_bows("BOWS", body), sink, err),
                  "reject BOWS field 36 huge macro reserve OOM");
        }
        // 7d) BOWG with read-line entry claiming 262144 line numbers in a tiny payload
        {
            std::vector<uint8_t> body;
            const uint32_t f1 = 0;
            u32(body, 1); u32(body, 1); body.push_back('a'); u32(body, 262144u);
            const uint32_t f2 = static_cast<uint32_t>(body.size());
            u32(body, 0);
            const uint32_t dir_off = static_cast<uint32_t>(body.size());
            u32(body, 1); u32(body, 0); u32(body, 2);
            u32(body, 1); u32(body, f1); u32(body, 2); u32(body, f2);
            u32(body, dir_off);
            artc::NativeGlobals sink; std::string err;
            Check(!artc::DecodeNativeGlobals(wrap_bows("BOWG", body), sink, err),
                  "reject BOWG huge read_lines reserve OOM");
        }
    }

    // 8) EncodeNativeSave emits HENPRI.exe-conformant ascending FIFO sub-object directory
    {
        artc::NativeSave ns;
        ns.variables["scr"] = "payload";
        ns.text["1.80.mw.adv_adv"] = {{"print", {{"data", "hi"}}}};
        ns.layer_sets["bg"] = {{"lyc", {{"id", "bg"}, {"file", ":bg/black"}}}};
        ns.vm.has_current = true;
        ns.vm.current.file = "system/save.asb";
        ns.vm.current.line = 3;
        ns.vm.current.prev_state = 4;
        ns.vm.has_stack = true;
        artc::NativeCaret fr;
        fr.state = 1; fr.file = "system/script.asb"; fr.line = 40;
        fr.command.line = 71; fr.command.name = "calllua";
        fr.command.attrs["function"] = "clickEnd";
        ns.vm.stack.push_back(fr);
        ns.vm.has_macros = true; ns.vm.macros = {"macro.iet"};
        ns.vm.has_rclick = true; ns.vm.rclick_script = "rclick.iet";
        ns.has_sidecar = true;
        ns.sidecar = {'A', 'R', 'C', 'V', 2, 0, 0, 0};

        std::vector<uint8_t> encoded;
        std::string err;
        Check(artc::EncodeNativeSave(ns, encoded, err), "encode native save with full FIFO directory");
        artc::NativeSave decoded;
        Check(artc::DecodeNativeSave(encoded, decoded, err), "decode native save with full FIFO directory");
        Check(decoded.variables == ns.variables && decoded.text == ns.text &&
              decoded.layer_sets == ns.layer_sets && decoded.vm == ns.vm &&
              decoded.has_sidecar && decoded.sidecar == ns.sidecar,
              "full native save + sidecar round-trip");

        // Verify directory has all sub-objects in strictly ascending start order:
        // root(0), f3 caret, f3 cmd, f4[0] caret, f4[0] cmd, f24 cmd, f26 cmd, f30 bank, f30 scope = 9 objects.
        uint32_t exp_size = 0;
        for (int i = 0; i < 4; ++i) exp_size |= uint32_t(encoded[8 + i]) << (i * 8);
        std::vector<uint8_t> raw(exp_size);
        uLongf out_len = exp_size;
        Check(uncompress(raw.data(), &out_len, encoded.data() + 12,
                         static_cast<uLong>(encoded.size() - 12)) == Z_OK &&
                  out_len == exp_size,
              "uncompress encoded BOWS");
        auto rd32 = [&](size_t off) {
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i) v |= uint32_t(raw[off + i]) << (i * 8);
            return v;
        };
        const uint32_t dir_off = rd32(raw.size() - 4);
        const uint32_t obj_count = rd32(dir_off);
        Check(obj_count == 9, "encoded BOWS directory contains all 9 FIFO sub-objects");
        size_t p = dir_off + 4;
        uint32_t prev_start = 0;
        bool strictly_ascending = true;
        for (uint32_t i = 0; i < obj_count; ++i) {
            const uint32_t start = rd32(p); p += 4;
            const uint32_t nf = rd32(p); p += 4;
            if (i > 0 && start <= prev_start) strictly_ascending = false;
            prev_start = start;
            p += static_cast<size_t>(nf) * 8;
        }
        Check(strictly_ascending, "BOWS sub-object directory offsets are strictly ascending");
    }

    // 9) RepairCompatibilitySaveDates Lua longjmp & missing-pluto guards
    {
        lua_State *L = luaL_newstate();
        luaL_openlibs(L);
        artc::VariableBank bank{{"g.system", "placeholder"}};

        // 9a) Missing `pluto` global must return false without longjmp crash
        const int top0 = lua_gettop(L);
        Check(!artc::RepairCompatibilitySaveDates(L, bank, dir.string()),
              "missing pluto global handled cleanly");
        Check(lua_gettop(L) == top0, "Lua stack balanced after missing pluto");

        // 9b) Non-table `pluto` global (number) must return false cleanly
        lua_pushnumber(L, 123);
        lua_setglobal(L, "pluto");
        Check(!artc::RepairCompatibilitySaveDates(L, bank, dir.string()),
              "non-table pluto global handled cleanly");
        Check(lua_gettop(L) == top0, "Lua stack balanced after non-table pluto");

        // 9c) Hostile `pluto` table whose __index throws a Lua error (longjmp!)
        Check(luaL_dostring(L,
            "pluto = setmetatable({}, { __index = function() error('boom') end })") == 0,
            "install throwing pluto metatable");
        Check(!artc::RepairCompatibilitySaveDates(L, bank, dir.string()),
              "throwing pluto __index caught by lua_cpcall without UB");
        Check(lua_gettop(L) == top0, "Lua stack balanced after caught longjmp");

        // 9d) Valid pluto codec repairs empty date from real BOWS file mtime
        Check(luaL_dostring(L, PLUTO_LUA_SRC) == 0, "load PLUTO_LUA_SRC");
        lua_settop(L, top0); // PLUTO_LUA_SRC ends with `return pluto`
        artc::RegisterPlutoCodec(L);
        WriteRaw((dir / "save0001.dat").string(), "BOWS1234");
        Check(luaL_dostring(L,
            "sys_blob = pluto.persist({}, { saveslot = { [1] = { file = 'save0001', date = {} } } })") == 0,
            "persist test g.system");
        lua_getglobal(L, "sys_blob");
        size_t blen = 0;
        const char *bptr = lua_tolstring(L, -1, &blen);
        bank["g.system"] = std::string(bptr, blen);
        lua_pop(L, 1);

        Check(artc::RepairCompatibilitySaveDates(L, bank, dir.string()),
              "valid empty slot date repaired from BOWS file mtime");
        Check(lua_gettop(L) == top0, "Lua stack balanced after date repair");
        lua_getglobal(L, "pluto");
        lua_getfield(L, -1, "unpersist");
        lua_newtable(L);
        lua_pushlstring(L, bank["g.system"].data(), bank["g.system"].size());
        Check(lua_pcall(L, 2, 1, 0) == 0 && lua_istable(L, -1), "unpersist repaired g.system");
        lua_getfield(L, -1, "saveslot");
        lua_rawgeti(L, -1, 1);
        lua_getfield(L, -1, "date");
        Check(lua_istable(L, -1) && lua_objlen(L, -1) == 6, "repaired date has 6 fields");
        lua_settop(L, top0);

        // 10) Pluto legacy text parser security & compatibility
        //     Verify zero code execution on malicious payloads while preserving
        //     valid legacy pluto.lua text dumps (including cycles & %q escapes).
        Check(luaL_dostring(L, R"(
            -- Valid legacy text dumps (tables, cycles, shared refs, multiline %q, primitives)
            local t = pluto.unpersist({}, 't1 = {}\nt2 = {}\nt2["s"] = "a\\\nb\\000c"\nt1["sub"] = t2\nt1["self"] = t1\nt1["n"] = -12.5\nt1["ok"] = true\nreturn t1')
            assert(type(t) == 'table' and t.self == t and t.n == -12.5 and t.ok == true)
            assert(t.sub.s == 'a\nb\0c')
            assert(pluto.unpersist({}, '\nreturn 42') == 42)
            assert(pluto.unpersist({}, '\nreturn "hello"') == 'hello')
            assert(pluto.unpersist({}, '\nreturn nil') == nil)

            -- Malicious payloads MUST be rejected without executing anything
            _G.pwned = false
            local hostile = {
                't1 = {}\n_G.pwned = true\nreturn t1',
                't1 = io.open("/etc/passwd")\nreturn t1',
                't1 = {}\nos.execute("true")\nreturn t1',
                '\nreturn debug.getinfo(1)',
                't1 = (function() _G.pwned = true; return {} end)()\nreturn t1',
                't1 = {}\nwhile true do end\nreturn t1',
                't1 = {}; _G.pwned = true; return t1',
                '\27LuaQ\0\1\4\8\4\8\0',
                't1 = {}\nt1[nil] = 1\nreturn t1',
                't1 = {}\nt1["bad"] = t99\nreturn t1',
            }
            for _, payload in ipairs(hostile) do
                local ok = pcall(pluto.unpersist, {}, payload)
                assert(not ok, 'hostile payload unexpectedly accepted: ' .. payload)
            end
            assert(_G.pwned == false, 'hostile code executed!')
        )") == 0, "pluto_codec rejects hostile payloads and parses valid legacy text safely");

        // Also verify standalone PLUTO_LUA_SRC (pluto.lua) empty nested table order + sandbox
        lua_State *L2 = luaL_newstate();
        luaL_openlibs(L2);
        Check(luaL_dostring(L2, PLUTO_LUA_SRC) == 0, "load standalone PLUTO_LUA_SRC");
        Check(luaL_dostring(L2, R"(
            local src = pluto.persist({}, { keys = {}, x = 1 })
            local back = pluto.unpersist({}, src)
            assert(type(back) == 'table' and type(back.keys) == 'table' and back.x == 1)
            -- Sandbox: global io/os/debug unreachable even via standalone pluto.lua
            local ok = pcall(pluto.unpersist, {}, 'return io.open')
            assert(not ok, 'standalone pluto.lua must not expose io global')
            local v, err = pluto.unpersist({}, '\27LuaQ')
            assert(v == nil and err ~= nil, 'standalone pluto.lua rejects binary bytecode')
        )") == 0, "standalone pluto.lua preserves nested empty tables and sandboxes env");
        lua_close(L2);
        lua_close(L);
    }

    fs::remove_all(dir);
    if (g_failures) {
        std::cerr << g_failures << " save regression failure(s)\n";
        return 1;
    }
    std::cout << "save storage regressions passed\n";
    return 0;
}
