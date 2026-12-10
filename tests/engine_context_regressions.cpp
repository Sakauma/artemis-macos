#include "core/engine_context.h"
#include "render/compositor.h"
#include "script/lua_engine.h"
#include "pack/pack_manager.h"
#include "pack/sha1.h"
#include "audio/audio.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>
namespace fs = std::filesystem;
namespace {
int failures = 0;
int gc_completed = 0;
int RecordGc(lua_State *) { ++gc_completed; return 0; }
void Check(bool ok, const char *what) {
    if (!ok) { ++failures; std::cerr << "FAIL: " << what << "\n"; }
}
void Put32(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(v & 0xFF);
    out.push_back((v >> 8) & 0xFF);
    out.push_back((v >> 16) & 0xFF);
    out.push_back((v >> 24) & 0xFF);
}

struct FileSpec { std::string name; std::string data; };
std::vector<uint8_t> BuildPack(const std::vector<FileSpec> &files) {
    std::vector<uint8_t> records;
    for (const auto &f : files) {
        Put32(records, (uint32_t)f.name.size());
        records.insert(records.end(), f.name.begin(), f.name.end());
        Put32(records, 0);
        Put32(records, 0);
        Put32(records, (uint32_t)f.data.size());
    }
    const uint32_t index_size = (uint32_t)records.size() + 4;
    const uint32_t data_start = 7 + index_size;
    std::vector<uint8_t> data;
    size_t record_pos = 0;
    for (const auto &f : files) {
        const uint32_t off = data_start + (uint32_t)data.size();
        const size_t field = record_pos + 4 + f.name.size() + 4;
        records[field + 0] = off & 0xFF;
        records[field + 1] = (off >> 8) & 0xFF;
        records[field + 2] = (off >> 16) & 0xFF;
        records[field + 3] = (off >> 24) & 0xFF;
        data.insert(data.end(), f.data.begin(), f.data.end());
        record_pos += 4 + f.name.size() + 12;
    }
    std::vector<uint8_t> hashed;
    Put32(hashed, (uint32_t)files.size());
    hashed.insert(hashed.end(), records.begin(), records.end());
    std::vector<uint8_t> key(20);
    artc::Sha1(hashed.data(), hashed.size(), key.data());
    size_t offset = 0;
    for (const auto &f : files) {
        for (size_t i = 0; i < f.data.size(); ++i)
            data[offset + i] ^= key[i % key.size()];
        offset += f.data.size();
    }
    std::vector<uint8_t> out;
    out.push_back('p'); out.push_back('f'); out.push_back('8');
    Put32(out, index_size);
    Put32(out, (uint32_t)files.size());
    out.insert(out.end(), records.begin(), records.end());
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

}
int main() {
    const auto root = fs::temp_directory_path() / ("artc_context_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto a = root / "a", b = root / "b", saves = root / "private-saves";
    for (const auto &dir : {a, b, saves}) fs::create_directories(dir);
    auto write = [](const fs::path &dir, std::vector<FileSpec> files) {
        const auto bytes = BuildPack(files);
        std::ofstream out(dir / "root.pfs", std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    };
    write(a, {{"system.ini", "[ANDROID]\nWIDTH=640\nHEIGHT=480\n"},
              {"system/first.iet", "[lua]\ncontext_marker=17\n[/lua]\n"}});
    write(b, {{"system/first.iet", "[lua]\ncontext_marker=23\n[/lua]\n"}});
    artc::EngineContext ctx;
    Check(!ctx.Start(false), "start before open is rejected");
    Check(!ctx.BootFramework(), "boot before start is rejected");
    Check(!ctx.Open((root / "missing.pfs").string(), "android"), "failed pack open");
    Check(!ctx.Opened(), "failed open leaves no pack");
    Check(ctx.Open(a.string(), "android"), "open default layout");
    Check(ctx.saveDir() == a.string(), "default saves next to pack");
    Check(ctx.stageW() == 640 && ctx.stageH() == 480, "read initial stage");
    // Android frame-loop regression: a surface change before the first
    // Start() releases stale compositor GL state. The compositor must exist
    // as soon as the pack chain is open and releasing it before Start() must
    // be a safe no-op (it owns no GL objects yet).
    Check(ctx.Opened() && !ctx.Started(), "open keeps the session unstarted");
    ctx.compositor().ReleaseGl();
    ctx.compositor().ReleaseGl();
    Check(ctx.Start(false) && ctx.BootFramework(), "boot initial session");
    Check(ctx.lua().SaveDir() == a.string(), "Lua receives default save directory");
    auto *audio = &ctx.audio();
    ctx.ResetSession();
    Check(ctx.Opened() && !ctx.Started(), "reset keeps packs and drops session");
    Check(ctx.Start(false) && ctx.BootFramework(), "boot reset session");
    Check(&ctx.audio() == audio, "audio remains owned by context across reset");
    artc::EngineContext::SetCurrent(&ctx);
    ctx.Shutdown();
    ctx.Shutdown();
    Check(!ctx.Opened() && !ctx.Started(), "shutdown is idempotent");
    Check(artc::EngineContext::Current() == nullptr, "shutdown removes registry entry");
    Check(ctx.Open(b.string(), "ios", {}, saves.string()), "reopen another game");
    Check(ctx.stageW() == 1280 && ctx.stageH() == 720, "new game does not inherit old ini");
    Check(ctx.Start(false) && ctx.BootFramework(), "boot with explicit save directory");
    Check(ctx.lua().SaveDir() == saves.string(), "Lua receives explicit save directory");
    Check(ctx.lua().SaveSystemData(), "write system data in selected directory");
    Check(fs::exists(saves / "system.dat"), "system data written outside game directory");
    Check(!fs::exists(b / "system.dat"), "explicit save path leaves game directory untouched");
    ctx.Shutdown();
    // Dual-section system.ini (e.g. unmodified Windows HENPRI): WINDOWS wins
    // when os=="windows", ANDROID wins otherwise.
    const auto dual = root / "dual-ini";
    fs::create_directories(dual);
    write(dual, {{"system.ini", "[WINDOWS]\nWIDTH=1600\nHEIGHT=900\n[ANDROID]\nWIDTH=1280\nHEIGHT=720\n"},
                 {"system/first.iet", "*top\n[stop]\n"}});
    Check(ctx.Open(dual.string(), "windows"), "open dual-section ini as windows");
    Check(ctx.stageW() == 1600 && ctx.stageH() == 900,
          "windows os selects [WINDOWS] 1600x900 over [ANDROID] 1280x720");
    ctx.Shutdown();
    Check(ctx.Open(dual.string(), "android"), "open dual-section ini as android");
    Check(ctx.stageW() == 1280 && ctx.stageH() == 720,
          "android os selects [ANDROID] 1280x720");
    ctx.Shutdown();
    // system.ini BOOT and SAVEPATH (G26): custom boot script + relative
    // SAVEPATH when host save_dir is empty; explicit save_dir wins; traversal rejected.
    const auto custom = root / "custom-boot-save";
    fs::create_directories(custom);
    write(custom, {{"system.ini", "[WINDOWS]\nBOOT=script\\start.iet\nSAVEPATH=savedata\n"},
                   {"script/start.iet", "[lua]\ncustom_boot_ran=77\n[/lua]\n"}});
    Check(ctx.Open(custom.string(), "windows") && ctx.Start(false) && ctx.BootFramework(),
          "boot using system.ini BOOT and SAVEPATH");
    Check(ctx.saveDir() == (custom / "savedata").lexically_normal().string(),
          "empty host save_dir resolves system.ini relative SAVEPATH");
    Check(ctx.lua().DoString("assert(custom_boot_ran==77)", "custom-boot"),
          "BootFramework executes system.ini BOOT script");
    ctx.Shutdown();
    Check(ctx.Open(custom.string(), "windows", {}, saves.string()),
          "explicit save_dir overrides system.ini SAVEPATH");
    Check(ctx.saveDir() == saves.string(), "explicit save_dir preserved over SAVEPATH");
    ctx.Shutdown();
    const auto bad_sp = root / "bad-savepath";
    fs::create_directories(bad_sp);
    write(bad_sp, {{"system.ini", "[WINDOWS]\nSAVEPATH=../escaped\n"},
                   {"system/first.iet", "*top\n[stop]\n"}});
    Check(ctx.Open(bad_sp.string(), "windows"), "open pack with traversal SAVEPATH");
    Check(ctx.saveDir() == bad_sp.string(), "traversal SAVEPATH is rejected");
    ctx.Shutdown();
    // An unguarded framework callback may abort that function, but must not
    // corrupt the VM stack or prevent later boot instructions from running.
    // This verifies the existing protected boundary; it does not invent a
    // catalog schema or claim incomplete game initialization is repaired.
    const auto faulty = root / "faulty-catalog";
    fs::create_directories(faulty);
    write(faulty, {{"system/first.iet", R"([lua]
        function boot_sysvo(e,p)
            assert(e:file('absent.csv'), 'synthetic missing system-voice catalog')
        end
    [/lua]
    [calllua function=boot_sysvo]
    [lua]
        after_sysvo_error=29
        assert(user_func_sysvo==nil and type(conf)=='table')
    [/lua]
    )"}});
    Check(ctx.Open(faulty.string(), "android") && ctx.Start(false), "initialize catalog error boot");
    Check(ctx.BootFramework(), "protected callback failure does not abort the boot interpreter");
    Check(ctx.lua().DoString("assert(after_sysvo_error==29)", "boot callback boundary"),
          "boot instructions after a callback failure still execute");
    ctx.Shutdown();
    // ResetSession retires the runner before lua_close executes __gc.
    // Finalizers may query the bridge but must not invoke retired flow hooks.
    const auto finalizer = root / "retired-runner-finalizer";
    fs::create_directories(finalizer);
    write(finalizer, {{"system/first.iet", "*top\n[stop]\n"},
                      {"story.iet", "*story\n[clickwait]\n[stop]\n"},
                      {"settings.iet", "*settings\n[stop]\n"}});
    const bool ready = ctx.Open(finalizer.string(), "android") &&
                       ctx.Start(false) && ctx.BootFramework();
    Check(ready, "boot synthetic finalizer session");
    if (ready) {
        int retired_hook_calls = 0;
        ctx.lua().SetJumpHandler([&](const std::string &, const std::string &) { ++retired_hook_calls; });
        ctx.lua().SetCallHandler([&](const std::string &, const std::string &) { ++retired_hook_calls; });
        ctx.lua().SetStopHandler([&](const std::string &) { ++retired_hook_calls; });
        lua_pushcfunction(ctx.lua().state(), RecordGc);
        lua_setglobal(ctx.lua().state(), "record_gc");
        Check(ctx.lua().DoString(R"(
            assert(#e:getScriptStack() > 0)
            session_gc=newproxy(true)
            getmetatable(session_gc).__gc=function()
                e:getScriptWaitReason()
                assert(#e:getScriptStack() == 0)
                e:tag{'jump',file='story.iet',label='story'}
                e:tag{'call',file='settings.iet',label='settings'}
                e:tag{'stop'}
                record_gc()
            end
        )", "session finalizer"), "retain finalizer until reset");
        ctx.ResetSession();
        Check(gc_completed == 1 && retired_hook_calls == 0 && !ctx.Started(),
              "Lua finalizer cannot invoke a retired runner's hooks");
        Check(ctx.Start(false) && ctx.BootFramework(), "session reboots after finalizer teardown");
    }
    // Host-supplied audio: platforms without a built-in backend (Linux/desktop)
    // install their own sink through the factory, and Open() must use it.
    {
        struct CountingAudio : artc::Audio {
            int plays = 0;
            bool Play(const std::string &, const std::string &, bool, int) override {
                ++plays;
                return true;
            }
        };
        artc::EngineContext injected;
        int calls = 0;
        CountingAudio *last = nullptr;
        injected.SetAudioFactory([&] {
            ++calls;
            auto made = std::make_unique<CountingAudio>();
            last = made.get();
            return made;
        });
        Check(injected.Open(a.string(), "android"), "open with an injected audio backend");
        Check(calls == 1 && last != nullptr, "the audio factory runs once on open");
        Check(&injected.audio() == last, "the injected backend is the live one");
        injected.Shutdown();
    }

    ctx.Shutdown();

    // Multi-.pfs pack resolution priority:
    //   1) root.pfs
    //   2) <dirname>.pfs (case-insensitive, even with trailing slash)
    //   3) .pfs containing system.ini
    //   4) loose-files-only directory with system.ini (no .pfs)
    auto write_named = [](const fs::path &dir, const std::string &name,
                          const std::vector<FileSpec> &files) {
        const auto bytes = BuildPack(files);
        std::ofstream out(dir / name, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    };
    {
        const auto dir_match = root / "MyGame";
        fs::create_directories(dir_match);
        write_named(dir_match, "a_voice.pfs", {{"voice/v1.ogg", "dummy"}});
        write_named(dir_match, "b_other.pfs",
                    {{"system.ini", "[WINDOWS]\nWIDTH=800\nHEIGHT=600\n"},
                     {"system/first.iet", "*top\n[stop]\n"}});
        write_named(dir_match, "mygame.pfs",
                    {{"system.ini", "[WINDOWS]\nWIDTH=1280\nHEIGHT=800\nTITLE=DirMatch\n"},
                     {"system/first.iet", "*top\n[stop]\n"}});
        // Trailing slash must still extract basename "MyGame" -> mygame.pfs.
        Check(ctx.Open(dir_match.string() + "/", "windows"),
              "open multi-pfs directory with <dirname>.pfs");
        Check(ctx.stageW() == 1280 && ctx.stageH() == 800,
              "<dirname>.pfs beats alphabetically earlier packs");
        Check(ctx.title() == "DirMatch", "read ASCII TITLE from system.ini");
        ctx.Shutdown();
        Check(ctx.title().empty(), "shutdown clears cached title");

        // Adding root.pfs overrides <dirname>.pfs.
        write_named(dir_match, "root.pfs",
                    {{"system.ini", "[WINDOWS]\nWIDTH=1024\nHEIGHT=768\n"},
                     {"system/first.iet", "*top\n[stop]\n"}});
        Check(ctx.Open(dir_match.string(), "windows"), "open dir with both root.pfs and <dirname>.pfs");
        Check(ctx.stageW() == 1024 && ctx.stageH() == 768, "root.pfs beats <dirname>.pfs");
        ctx.Shutdown();
    }
    {
        const auto ini_pick = root / "ReleaseBundle";
        fs::create_directories(ini_pick);
        write_named(ini_pick, "a_audio.pfs", {{"bgm/track.ogg", "dummy"}});
        write_named(ini_pick, "z_main.pfs",
                    {{"system.ini", "[WINDOWS]\nWIDTH=1440\nHEIGHT=810\n"},
                     {"system/first.iet", "*top\n[stop]\n"}});
        Check(ctx.Open(ini_pick.string(), "windows"),
              "open multi-pfs directory without root.pfs or <dirname>.pfs");
        Check(ctx.stageW() == 1440 && ctx.stageH() == 810,
              "pack containing system.ini beats earlier asset-only pack");
        ctx.Shutdown();
    }
    {
        // Loose-files-only directory (no .pfs): mounts cleanly when system.ini exists.
        const auto loose = root / "loose-game";
        fs::create_directories(loose / "system");
        {
            std::ofstream secret(root / "outside.txt", std::ios::binary);
            secret << "nope";
        }
        {
            std::ofstream ini_out(loose / "system.ini", std::ios::binary);
            // UTF-8 BOM + UTF-8 Japanese title.
            ini_out << "\xEF\xBB\xBF[WINDOWS]\nWIDTH=960\nHEIGHT=540\n"
                    << "SAVEPATH=savedata\nTITLE=\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE4\xBD\x9C\xE5\x93\x81\n";
        }
        {
            std::ofstream iet_out(loose / "system" / "first.iet", std::ios::binary);
            iet_out << "[lua]\nloose_boot_marker=91\n[/lua]\n";
        }
        Check(ctx.Open(loose.string() + "/", "windows"),
              "open loose-files-only directory with system.ini");
        Check(ctx.packs().Packs().empty(), "loose directory mounts zero .pfs packs");
        Check(ctx.stageW() == 960 && ctx.stageH() == 540, "loose directory reads system.ini dimensions");
        Check(ctx.title() == "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88\xE4\xBD\x9C\xE5\x93\x81",
              "UTF-8 BOM system.ini TITLE parsed as UTF-8");
        Check(ctx.saveDir() == (loose / "savedata").lexically_normal().string(),
              "loose directory resolves relative SAVEPATH");
        std::vector<uint8_t> escaped;
        Check(!ctx.packs().Read("../outside.txt", escaped),
              "loose directory rejects parent path traversal");
        Check(ctx.Start(false) && ctx.BootFramework(), "boot loose-files-only directory");
        Check(ctx.lua().DoString("assert(loose_boot_marker==91)", "loose-boot"),
              "loose directory executes system/first.iet");
        ctx.Shutdown();

        // Empty directory with neither .pfs nor system.ini is rejected.
        const auto empty_dir = root / "empty-dir";
        fs::create_directories(empty_dir);
        Check(!ctx.Open(empty_dir.string(), "windows"),
              "empty directory without .pfs or system.ini fails to open");
        Check(!ctx.Opened(), "failed loose open leaves context closed");
    }
    {
        // Shift-JIS / CP932 system.ini TITLE conversion (both auto-detected and explicit CHARSET).
        const auto sjis_auto = root / "sjis-title-auto";
        fs::create_directories(sjis_auto);
        // CP932 bytes for "テスト": 83 65 83 58 83 67
        write(sjis_auto, {{"system.ini", "[WINDOWS]\nTITLE=\x83\x65\x83\x58\x83\x67\n"},
                          {"system/first.iet", "*top\n[stop]\n"}});
        Check(ctx.Open(sjis_auto.string(), "windows"), "open pack with CP932 TITLE (no CHARSET)");
        Check(ctx.title() == "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88",
              "CP932 TITLE converts to UTF-8 automatically");
        ctx.Shutdown();

        const auto sjis_explicit = root / "sjis-title-explicit";
        fs::create_directories(sjis_explicit);
        write(sjis_explicit,
              {{"system.ini", "[WINDOWS]\nCHARSET=Shift_JIS\nTITLE=\x83\x65\x83\x58\x83\x67\n"},
               {"system/first.iet", "*top\n[stop]\n"}});
        Check(ctx.Open(sjis_explicit.string(), "windows"),
              "open pack with explicit Shift_JIS CHARSET");
        Check(ctx.title() == "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88",
              "explicit Shift_JIS TITLE converts to UTF-8");
        ctx.Shutdown();
    }

    ctx.Shutdown();
    fs::remove_all(root);
    return failures ? 1 : 0;
}
