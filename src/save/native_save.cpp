#include "save/native_save.h"
#include <zlib.h>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <utility>
namespace artc {
namespace {
constexpr size_t kMaxBytes=64*1024*1024,kMaxCount=262144;
struct Reader {
    const std::vector<uint8_t>& data;
    size_t pos,end;
    uint32_t U32() {
        if(end-pos<4)throw std::runtime_error("truncated native save");
        uint32_t n=0;for(unsigned i=0;i<4;++i)n|=uint32_t(data[pos++])<<(i*8);return n;
    }
    uint8_t U8() {
        if(end==pos)throw std::runtime_error("truncated native save");
        return data[pos++];
    }
    uint32_t Count() {auto n=U32();if(n>kMaxCount)throw std::runtime_error("native save count too large");return n;}
    void RequireItems(uint32_t count, size_t min_bytes, const char* msg) const {
        if (min_bytes > 0 && count > (end - pos) / min_bytes)
            throw std::runtime_error(msg);
    }
    std::string String() {
        const auto n=U32();if(n>end-pos)throw std::runtime_error("truncated native save string");
        std::string s(reinterpret_cast<const char*>(data.data()+pos),n);pos+=n;return s;
    }
    std::map<std::string,std::string> Strings() {
        std::map<std::string,std::string> r;const auto n=Count();
        RequireItems(n, 8, "truncated native save string map");
        for(uint32_t i=0;i<n;++i){auto key=String();auto value=String();
            if(!r.emplace(std::move(key),std::move(value)).second)throw std::runtime_error("duplicate native save key");}
        return r;
    }
    SavedCommand Command() {
        U32(); // source line; no terminating NULs in CSerializer strings
        SavedCommand c;c.name=String();c.attrs=Strings();return c;
    }
    void End() {if(pos!=end)throw std::runtime_error("native save field length mismatch");}
};
struct Archive {
    std::vector<uint8_t> data;
    std::map<uint32_t,std::map<uint32_t,uint32_t>> objects;
    uint32_t directory=0;
    explicit Archive(const std::vector<uint8_t>& file,const char* magic="BOWS") {
        // Artemis 2023 builds (e.g. HENPRI Rev.3139) write the same 1003
        // archive under "BOWX"; only the signature differs.
        // Length first: a truncated snapshot can be empty, and memcmp() on a
        // zero-length vector's data() dereferences a null pointer.
        if(file.size()<16 || file.size()>kMaxBytes)
            throw std::runtime_error("wrong native save signature");
        const bool bowx=std::strcmp(magic,"BOWS")==0 && !std::memcmp(file.data(),"BOWX",4);
        if(!bowx && std::memcmp(file.data(),magic,4))
            throw std::runtime_error("wrong native save signature");
        Reader h{file,4,file.size()};
        if(h.U32()!=1003)throw std::runtime_error("unsupported BOWS version");
        const auto n=h.U32();if(n<8 || n>kMaxBytes)throw std::runtime_error("invalid BOWS expanded size");
        data.resize(n);
        z_stream z{};z.next_in=const_cast<Bytef*>(file.data()+12);z.avail_in=file.size()-12;
        z.next_out=data.data();z.avail_out=data.size();
        if(inflateInit(&z)!=Z_OK)throw std::runtime_error("BOWS inflate initialization failed");
        const int result=inflate(&z,Z_FINISH);
        const bool valid=result==Z_STREAM_END && z.total_out==n && z.avail_in==0;
        inflateEnd(&z);
        if(!valid)throw std::runtime_error("invalid BOWS zlib stream");
        Reader tail{data,data.size()-4,data.size()};directory=tail.U32();
        if(directory>data.size()-8)throw std::runtime_error("invalid BOWS directory offset");
        Reader r{data,directory,data.size()-4};const auto count=r.Count();
        r.RequireItems(count,8,"truncated BOWS directory");
        for(uint32_t i=0;i<count;++i) {
            const auto start=r.U32(),nfields=r.Count();
            r.RequireItems(nfields,8,"truncated BOWS object directory");
            if(start>directory || objects.count(start))throw std::runtime_error("invalid BOWS object offset");
            auto& fields=objects[start];
            for(uint32_t j=0;j<nfields;++j) {
                const auto id=r.U32(),offset=r.U32();
                if(offset<start || offset>directory || !fields.emplace(id,offset).second)
                    throw std::runtime_error("invalid BOWS field offset");
            }
        }
        r.End();if(!objects.count(0))throw std::runtime_error("BOWS root missing");
    }
    Reader Field(uint32_t object,uint32_t id,size_t limit) const {
        auto obj=objects.find(object);
        if(obj==objects.end() || !obj->second.count(id))throw std::runtime_error("required BOWS field missing");
        const auto begin=obj->second.at(id);
        size_t end=limit;
        for(const auto& p:obj->second)if(p.second>begin && p.second<end)end=p.second;
        if(begin>end)throw std::runtime_error("BOWS field outside object");
        return {data,begin,end};
    }
    // Optional-field variant used by the VM fields: older or synthetic saves
    // may omit any of them without invalidating the rest of the snapshot.
    bool TryField(uint32_t object,uint32_t id,size_t limit,std::optional<Reader>& out) const {
        auto obj=objects.find(object);
        if(obj==objects.end() || !obj->second.count(id))return false;
        out.emplace(Field(object,id,limit));
        return true;
    }
    std::map<std::string,std::vector<SavedCommand>> Commands(uint32_t field) const {
        auto r=Field(0,field,directory);std::map<std::string,std::vector<SavedCommand>> result;
        const auto n=r.Count();size_t total=0;
        r.RequireItems(n,8,"truncated saved command sets");
        for(uint32_t i=0;i<n;++i) {
            auto id=r.String();if(result.count(id))throw std::runtime_error("duplicate saved layer");
            auto& commands=result[id];auto count=r.Count();total+=count;
            if(total>kMaxCount)throw std::runtime_error("too many saved commands");
            r.RequireItems(count,12,"truncated saved commands");
            commands.reserve(count);
            for(uint32_t j=0;j<count;++j)commands.push_back(r.Command());
        }
        r.End();return result;
    }
};

// CCaret / Command readers shared by root fields 3 (current caret) and 4
// (return stack). Layouts: notes/bows-vm-fields.md §6/§7/§8.
// Minimum wire size of one serialized NativeCaret:
//   state(4) + prev_state(4) + file_len(4) + line(4) + children_count(4) +
//   cmd.line(4) + cmd.name_len(4) + cmd.attrs_count(4) = 32 bytes.
constexpr size_t kMinCaretBytes = 32;

NativeCommand ReadNativeCommand(Reader& r) {
    NativeCommand command;
    command.line=r.U32();
    command.name=r.String();
    const auto n=r.Count();
    r.RequireItems(n,8,"truncated native command attributes");
    for(uint32_t i=0;i<n;++i) {
        auto key=r.String();
        auto value=r.String();
        if(!command.attrs.emplace(std::move(key),std::move(value)).second)
            throw std::runtime_error("duplicate native command attribute");
    }
    return command;
}

NativeCaret ReadNativeCaret(Reader& r,unsigned depth,size_t& total_carets) {
    if(depth>16)throw std::runtime_error("native caret nesting too deep");
    if(++total_carets>kMaxCount)throw std::runtime_error("too many native carets");
    NativeCaret caret;
    caret.state=r.U32();
    caret.prev_state=r.U32();
    caret.file=r.String();
    caret.line=r.U32();
    const auto children=r.Count();
    r.RequireItems(children,kMinCaretBytes,"truncated native caret children");
    caret.children.reserve(children);
    for(uint32_t i=0;i<children;++i)caret.children.push_back(ReadNativeCaret(r,depth+1,total_carets));
    caret.command=ReadNativeCommand(r);
    return caret;
}

void DecodeNativeVm(Archive& a,NativeVmState& out) {
    std::optional<Reader> field;
    size_t total_carets=0;
    if(a.TryField(0,3,a.directory,field)) {
        out.current=ReadNativeCaret(*field,0,total_carets);
        field->End();
        out.has_current=true;
    }
    if(a.TryField(0,4,a.directory,field)) {
        const auto n=field->Count();
        field->RequireItems(n,kMinCaretBytes,"truncated native caret stack");
        out.stack.reserve(n);
        for(uint32_t i=0;i<n;++i)out.stack.push_back(ReadNativeCaret(*field,0,total_carets));
        field->End();
        out.has_stack=true;
    }
    if(a.TryField(0,36,a.directory,field)) {
        const auto n=field->Count();
        field->RequireItems(n,4,"truncated native macro stack");
        out.macros.reserve(n);
        for(uint32_t i=0;i<n;++i)out.macros.push_back(field->String());
        field->End();
        out.has_macros=true;
    }
    if(a.TryField(0,51,a.directory,field)) {
        out.rclick_script=field->String();
        field->End();
        out.has_rclick=true;
    }
    if(a.TryField(0,1,a.directory,field)){out.automode=field->U8();field->End();}
    if(a.TryField(0,2,a.directory,field)){out.skip=field->U8();field->End();}
    if(a.TryField(0,6,a.directory,field)){out.rclick_allow=field->U8();field->End();}
    if(a.TryField(0,5,a.directory,field)){out.autosave_mode=field->U32();field->End();}
}
}
namespace {
// ---- native writer -------------------------------------------------------
using DirObject = std::pair<size_t, std::vector<std::pair<uint32_t, size_t>>>;
struct Writer {
    std::vector<uint8_t> data;
    void U32(uint32_t n) { for (int i = 0; i < 4; ++i) { data.push_back(uint8_t(n & 255)); n >>= 8; } }
    void Str(const std::string &s) {
        U32(uint32_t(s.size()));
        data.insert(data.end(), s.begin(), s.end());
    }
    void Strings(const std::map<std::string, std::string> &m) {
        U32(uint32_t(m.size()));
        for (const auto &kv : m) { Str(kv.first); Str(kv.second); }
    }
    size_t size() const { return data.size(); }
};

void PutSavedCommand(Writer &w, const SavedCommand &c, std::vector<DirObject> &objs) {
    const size_t start = w.size();
    const size_t f2 = start;
    w.U32(0xFFFFFFFFu); // source line (HENPRI.exe uses -1 for synthesized commands)
    const size_t f3 = w.size();
    w.Str(c.name);
    const size_t f4 = w.size();
    w.Strings(c.attrs);
    objs.push_back({start, {{2, f2}, {3, f3}, {4, f4}}});
}

void PutCommands(Writer &w, const std::map<std::string, std::vector<SavedCommand>> &sets,
                 std::vector<DirObject> &objs) {
    w.U32(uint32_t(sets.size()));
    for (const auto &kv : sets) {
        w.Str(kv.first);
        w.U32(uint32_t(kv.second.size()));
        for (const auto &c : kv.second) PutSavedCommand(w, c, objs);
    }
}

void PutNativeCommand(Writer &w, const NativeCommand &command, std::vector<DirObject> &objs) {
    const size_t start = w.size();
    const size_t f2 = start;
    w.U32(command.line);
    const size_t f3 = w.size();
    w.Str(command.name);
    const size_t f4 = w.size();
    w.U32(uint32_t(command.attrs.size()));
    for (const auto &kv : command.attrs) { w.Str(kv.first); w.Str(kv.second); }
    objs.push_back({start, {{2, f2}, {3, f3}, {4, f4}}});
}

void PutNativeCaret(Writer &w, const NativeCaret &caret, std::vector<DirObject> &objs) {
    const size_t start = w.size();
    const size_t obj_idx = objs.size();
    objs.push_back({start, {}});
    const size_t f1 = w.size();
    w.U32(caret.state);
    const size_t f2 = w.size();
    w.U32(caret.prev_state);
    const size_t f3 = w.size();
    w.Str(caret.file);
    const size_t f4 = w.size();
    w.U32(caret.line);
    const size_t f6 = w.size();
    w.U32(uint32_t(caret.children.size()));
    for (const auto &child : caret.children) PutNativeCaret(w, child, objs);
    const size_t f8 = w.size();
    PutNativeCommand(w, caret.command, objs);
    objs[obj_idx].second = {{1, f1}, {2, f2}, {3, f3}, {4, f4}, {6, f6}, {8, f8}};
}

void PutDirectory(Writer &w,
                  const std::vector<std::pair<size_t, std::vector<std::pair<uint32_t, size_t>>>> &objects) {
    w.U32(uint32_t(objects.size()));
    for (const auto &obj : objects) {
        w.U32(uint32_t(obj.first));
        w.U32(uint32_t(obj.second.size()));
        for (const auto &f : obj.second) { w.U32(f.first); w.U32(uint32_t(f.second)); }
    }
}

bool WrapNative(const char *magic, const Writer &body, std::vector<uint8_t> &out,
                std::string &error) {
    out.assign(magic, magic + 4);
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t((1003u >> (i * 8)) & 255));
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t((uint32_t(body.size()) >> (i * 8)) & 255));
    uLongf bound = compressBound(uLong(body.size()));
    std::vector<uint8_t> compressed(bound);
    if (compress2(compressed.data(), &bound, body.data.data(), uLong(body.size()), 6) != Z_OK) {
        error = "native zlib compression failed";
        return false;
    }
    out.insert(out.end(), compressed.begin(), compressed.begin() + bound);
    return true;
}
} // namespace

bool EncodeNativeSystemBank(const VariableBank &vars, bool bowx,
                            std::vector<uint8_t> &out, std::string &error) {
    error.clear();
    Writer body;
    body.Strings(vars);
    const size_t directory = body.size();
    std::vector<std::pair<size_t, std::vector<std::pair<uint32_t, size_t>>>> objects{
        {0, {{1, 0}}}};
    PutDirectory(body, objects);
    body.U32(uint32_t(directory));
    return WrapNative(bowx ? "BOWX" : "BOWS", body, out, error);
}

bool EncodeNativeSave(const NativeSave &save, std::vector<uint8_t> &out,
                      std::string &error) {
    error.clear();
    // Keep the native grouping; a caller that only filled the flat vector is
    // grouped by the command's own id attribute.
    std::map<std::string, std::vector<SavedCommand>> layer_sets = save.layer_sets;
    if (layer_sets.empty()) {
        for (const auto &c : save.layers) {
            const auto id = c.attrs.find("id");
            layer_sets[id == c.attrs.end() ? "0" : id->second].push_back(c);
        }
    }
    // Emit root fields and sub-object directory entries in HENPRI.exe
    // 0x1401403f0's exact ascending deserialization order so its FIFO
    // CSerializer sub-object deque matches every BeginReadField(..., 1) call:
    //   [1, 2, 36, 3, 4, 6, 51, 5], 24, 26, 30, [200]
    Writer body;
    std::vector<DirObject> objects;
    objects.push_back({0, {}});
    std::vector<std::pair<uint32_t, size_t>> root_fields;

    const NativeVmState &vm = save.vm;
    if (vm.has_current || vm.has_stack || vm.has_macros || vm.has_rclick) {
        root_fields.push_back({1, body.size()});
        body.data.push_back(vm.automode);
        root_fields.push_back({2, body.size()});
        body.data.push_back(vm.skip);
        if (vm.has_macros) {
            root_fields.push_back({36, body.size()});
            body.U32(uint32_t(vm.macros.size()));
            for (const auto &macro : vm.macros) body.Str(macro);
        }
        if (vm.has_current) {
            root_fields.push_back({3, body.size()});
            PutNativeCaret(body, vm.current, objects);
        }
        if (vm.has_stack) {
            root_fields.push_back({4, body.size()});
            body.U32(uint32_t(vm.stack.size()));
            for (const auto &caret : vm.stack) PutNativeCaret(body, caret, objects);
        }
        root_fields.push_back({6, body.size()});
        body.data.push_back(vm.rclick_allow);
        if (vm.has_rclick) {
            root_fields.push_back({51, body.size()});
            body.Str(vm.rclick_script);
        }
        root_fields.push_back({5, body.size()});
        body.U32(vm.autosave_mode);
    }

    root_fields.push_back({24, body.size()});
    PutCommands(body, save.text, objects);
    root_fields.push_back({26, body.size()});
    PutCommands(body, layer_sets, objects);

    // Variable bank (root field 30): sub-object {1: prefix flags, 2: vars, 3: scopes}.
    const size_t bank_off = body.size();
    root_fields.push_back({30, bank_off});
    const size_t bank_f1 = body.size();
    body.U32(1);
    body.data.push_back(0x27);
    const size_t bank_f2 = body.size();
    body.Strings(save.variables);
    const size_t bank_f3 = body.size();
    body.U32(1);
    const size_t scope_off = body.size();
    body.U32(0);
    body.U32(0);
    body.U32(0);
    objects.push_back({bank_off, {{1, bank_f1}, {2, bank_f2}, {3, bank_f3}}});
    objects.push_back({scope_off, {{1, scope_off}, {2, scope_off + 4}, {3, scope_off + 8}}});

    if (save.has_sidecar) {
        root_fields.push_back({kNativeSidecarField, body.size()});
        body.data.insert(body.data.end(), save.sidecar.begin(), save.sidecar.end());
    }

    objects[0].second = std::move(root_fields);
    const size_t directory = body.size();
    PutDirectory(body, objects);
    body.U32(uint32_t(directory));
    return WrapNative("BOWS", body, out, error);
}

bool EncodeNativeGlobals(const NativeGlobals &globals, std::vector<uint8_t> &out,
                         std::string &error) {
    error.clear();
    Writer lines, vars;
    lines.U32(uint32_t(globals.read_lines.size()));
    for (const auto &kv : globals.read_lines) {
        lines.Str(kv.first);
        lines.U32(uint32_t(kv.second.size()));
        for (uint32_t line : kv.second) lines.U32(line);
    }
    vars.Strings(globals.variables);
    const size_t lines_off = 0;
    const size_t vars_off = lines.size();
    Writer body;
    body.data.insert(body.data.end(), lines.data.begin(), lines.data.end());
    body.data.insert(body.data.end(), vars.data.begin(), vars.data.end());
    const size_t directory = body.size();
    std::vector<std::pair<size_t, std::vector<std::pair<uint32_t, size_t>>>> objects{
        {0, {{1, lines_off}, {2, vars_off}}}};
    PutDirectory(body, objects);
    body.U32(uint32_t(directory));
    return WrapNative("BOWG", body, out, error);
}

bool DecodeNativeSave(const std::vector<uint8_t>& file,NativeSave& out,std::string& error) {
    try {
        Archive a(file);NativeSave next;
        auto bank=a.Field(0,30,a.directory);
        auto vars=a.Field(bank.pos,2,bank.end);next.variables=vars.Strings();vars.End();
        next.layer_sets=a.Commands(26);
        for(auto& entry:next.layer_sets)
            for(auto& command:entry.second)next.layers.push_back(command);
        next.text=a.Commands(24);
        DecodeNativeVm(a,next.vm);
        std::optional<Reader> sidecar;
        if(a.TryField(0,kNativeSidecarField,a.directory,sidecar)) {
            next.sidecar.assign(sidecar->data.begin()+sidecar->pos,
                                sidecar->data.begin()+sidecar->end);
            next.has_sidecar=true;
        }
        out=std::move(next);error.clear();return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool DecodeNativeSystemBank(const std::vector<uint8_t>& file,VariableBank& out,std::string& error) {
    try {
        Archive a(file);                 // accepts the BOWS and BOWX signatures
        auto vars=a.Field(0,1,a.directory);
        VariableBank next=vars.Strings();
        vars.End();
        out=std::move(next);error.clear();return true;
    }catch(const std::exception& e){error=e.what();return false;}
}

bool DecodeNativeGlobals(const std::vector<uint8_t>& file,NativeGlobals& out,std::string& error) {
    try {
        Archive a(file,"BOWG");NativeGlobals next;
        auto vars=a.Field(0,2,a.directory);next.variables=vars.Strings();vars.End();
        for(const auto& v:next.variables)
            if(v.first.rfind("g.",0)!=0)throw std::runtime_error("non-global variable in BOWG bank");
        auto lines=a.Field(0,1,a.directory);const auto count=lines.Count();size_t total=0;
        lines.RequireItems(count,8,"truncated BOWG read-line index");
        for(uint32_t i=0;i<count;++i) {
            auto file=lines.String();const auto n=lines.Count();total+=n;
            if(total>kMaxCount || next.read_lines.count(file))throw std::runtime_error("invalid BOWG read-line set");
            lines.RequireItems(n,4,"truncated BOWG read-line set");
            auto& entries=next.read_lines[file];entries.reserve(n);
            for(uint32_t j=0;j<n;++j)entries.push_back(lines.U32());
        }
        lines.End();out=std::move(next);error.clear();return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
}
