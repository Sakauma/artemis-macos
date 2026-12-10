#include "script/pluto_codec.h"
extern "C" {
#include "lua.h"
#include "lauxlib.h"
}
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace artc {
namespace {
// Pluto 2.x: LE int32 first/ref/type, IEEE double, native-size string lengths.
// Reference: hoelzro/pluto pluto.c, cross-checked against Artemis ARM64 and
// original BOWS saves. No VM pointers/bytecode are imported by this value codec.
constexpr size_t kMaxBytes=16*1024*1024, kMaxObjects=262144, kMaxDepth=128;

// Pure-data parser for legacy pluto.lua text dumps ("t1 = {}\nt1[\"k\"] = v\nreturn t1"
// or "\nreturn <scalar>"). Never invokes Lua loadstring or executes arbitrary code.
struct LegacyTextParser {
    lua_State* L;
    const char* s;
    size_t len;
    size_t pos = 0;
    size_t ops = 0;
    int next_slot = 1;
    std::map<uint64_t, int> table_slots;

    void Guard() {
        if (++ops > kMaxObjects || !lua_checkstack(L, 8))
            throw std::runtime_error("legacy Pluto graph exceeds limits");
    }
    void SkipHorizSpace() {
        while (pos < len && (s[pos] == ' ' || s[pos] == '\t')) ++pos;
    }
    void SkipBlankLines() {
        while (pos < len) {
            SkipHorizSpace();
            if (pos < len && (s[pos] == '\n' || s[pos] == '\r')) {
                ++pos;
                continue;
            }
            break;
        }
    }
    void ExpectLineEnd() {
        SkipHorizSpace();
        if (pos == len) return;
        if (s[pos] == '\r') ++pos;
        if (pos < len && s[pos] == '\n') { ++pos; return; }
        throw std::runtime_error("unexpected trailing tokens in legacy Pluto data");
    }
    bool ConsumeChar(char c) {
        SkipHorizSpace();
        if (pos < len && s[pos] == c) { ++pos; return true; }
        return false;
    }
    bool MatchWord(const char* word) {
        SkipHorizSpace();
        const size_t wlen = std::strlen(word);
        if (len - pos < wlen || std::memcmp(s + pos, word, wlen) != 0) return false;
        if (pos + wlen < len) {
            const unsigned char next = static_cast<unsigned char>(s[pos + wlen]);
            if (std::isalnum(next) || next == '_') return false;
        }
        pos += wlen;
        return true;
    }
    bool ParseTableId(uint64_t& id) {
        SkipHorizSpace();
        if (pos + 1 >= len || s[pos] != 't' ||
            !std::isdigit(static_cast<unsigned char>(s[pos + 1]))) {
            return false;
        }
        size_t p = pos + 1;
        uint64_t val = 0;
        while (p < len && std::isdigit(static_cast<unsigned char>(s[p]))) {
            if (val > 1000000000ULL) throw std::runtime_error("legacy Pluto table id overflow");
            val = val * 10 + static_cast<uint64_t>(s[p] - '0');
            ++p;
        }
        if (p < len) {
            const unsigned char next = static_cast<unsigned char>(s[p]);
            if (std::isalpha(next) || next == '_') return false;
        }
        if (val == 0) throw std::runtime_error("invalid legacy Pluto table id");
        pos = p;
        id = val;
        return true;
    }
    void ParseString() {
        // Opening '"' already verified by caller.
        ++pos;
        std::string out;
        while (pos < len) {
            const char ch = s[pos++];
            if (ch == '"') {
                lua_pushlstring(L, out.data(), out.size());
                return;
            }
            if (ch == '\n' || ch == '\r') {
                throw std::runtime_error("unterminated legacy Pluto string");
            }
            if (ch != '\\') {
                out.push_back(ch);
                continue;
            }
            if (pos >= len) throw std::runtime_error("truncated escape in legacy Pluto string");
            const char esc = s[pos++];
            switch (esc) {
            case 'a': out.push_back('\a'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'v': out.push_back('\v'); break;
            case '\\': out.push_back('\\'); break;
            case '"': out.push_back('"'); break;
            case '\'': out.push_back('\''); break;
            case '\n': out.push_back('\n'); break;
            case '\r':
                if (pos < len && s[pos] == '\n') ++pos;
                out.push_back('\n');
                break;
            default:
                if (std::isdigit(static_cast<unsigned char>(esc))) {
                    int code = esc - '0';
                    for (int d = 0; d < 2 && pos < len &&
                                    std::isdigit(static_cast<unsigned char>(s[pos])); ++d) {
                        code = code * 10 + (s[pos++] - '0');
                    }
                    if (code > 255) throw std::runtime_error("invalid numeric escape in legacy Pluto string");
                    out.push_back(static_cast<char>(code));
                } else {
                    throw std::runtime_error("unsupported escape in legacy Pluto string");
                }
                break;
            }
        }
        throw std::runtime_error("unterminated legacy Pluto string");
    }
    void ParseNumber() {
        const size_t start = pos;
        if (pos < len && (s[pos] == '-' || s[pos] == '+')) ++pos;
        bool has_digits = false;
        while (pos < len && std::isdigit(static_cast<unsigned char>(s[pos]))) { has_digits = true; ++pos; }
        if (pos < len && s[pos] == '.') {
            ++pos;
            while (pos < len && std::isdigit(static_cast<unsigned char>(s[pos]))) { has_digits = true; ++pos; }
        }
        if (!has_digits) throw std::runtime_error("invalid legacy Pluto number");
        if (pos < len && (s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
            if (pos < len && (s[pos] == '-' || s[pos] == '+')) ++pos;
            bool exp_digits = false;
            while (pos < len && std::isdigit(static_cast<unsigned char>(s[pos]))) { exp_digits = true; ++pos; }
            if (!exp_digits) throw std::runtime_error("invalid legacy Pluto exponent");
        }
        if (pos < len) {
            const unsigned char next = static_cast<unsigned char>(s[pos]);
            if (std::isalnum(next) || next == '_' || next == '.')
                throw std::runtime_error("invalid legacy Pluto number suffix");
        }
        std::string token(s + start, pos - start);
        char* end = nullptr;
        const double val = std::strtod(token.c_str(), &end);
        if (end != token.c_str() + token.size() || !std::isfinite(val))
            throw std::runtime_error("non-finite legacy Pluto number");
        lua_pushnumber(L, val);
    }
    void ParseValue() {
        Guard();
        SkipHorizSpace();
        if (pos >= len) throw std::runtime_error("unexpected EOF in legacy Pluto value");
        if (s[pos] == '"') { ParseString(); return; }
        if (MatchWord("nil")) { lua_pushnil(L); return; }
        if (MatchWord("true")) { lua_pushboolean(L, 1); return; }
        if (MatchWord("false")) { lua_pushboolean(L, 0); return; }
        uint64_t tid = 0;
        if (ParseTableId(tid)) {
            auto it = table_slots.find(tid);
            if (it == table_slots.end())
                throw std::runtime_error("undeclared legacy Pluto table reference");
            lua_rawgeti(L, 3, it->second);
            return;
        }
        const unsigned char c = static_cast<unsigned char>(s[pos]);
        if (std::isdigit(c) || c == '-' || c == '+' || c == '.') {
            ParseNumber();
            return;
        }
        throw std::runtime_error("unsupported expression in legacy Pluto data");
    }
    void Parse() {
        bool saw_return = false;
        while (true) {
            SkipBlankLines();
            if (pos >= len) break;
            Guard();
            if (MatchWord("return")) {
                ParseValue();
                ExpectLineEnd();
                SkipBlankLines();
                if (pos != len) throw std::runtime_error("trailing data after legacy Pluto return");
                saw_return = true;
                break;
            }
            uint64_t tid = 0;
            if (!ParseTableId(tid))
                throw std::runtime_error("invalid statement in legacy Pluto data");
            if (ConsumeChar('=')) {
                if (!ConsumeChar('{') || !ConsumeChar('}'))
                    throw std::runtime_error("legacy Pluto table init must be {}");
                ExpectLineEnd();
                if (table_slots.count(tid))
                    throw std::runtime_error("duplicate legacy Pluto table declaration");
                lua_newtable(L);
                const int slot = next_slot++;
                lua_rawseti(L, 3, slot);
                table_slots.emplace(tid, slot);
                continue;
            }
            if (ConsumeChar('[')) {
                auto it = table_slots.find(tid);
                if (it == table_slots.end())
                    throw std::runtime_error("assignment to undeclared legacy Pluto table");
                lua_rawgeti(L, 3, it->second);
                const int tbl = lua_gettop(L);
                ParseValue();
                if (lua_isnil(L, -1))
                    throw std::runtime_error("nil key in legacy Pluto table");
                if (lua_type(L, -1) == LUA_TNUMBER && std::isnan(lua_tonumber(L, -1)))
                    throw std::runtime_error("NaN key in legacy Pluto table");
                if (!ConsumeChar(']') || !ConsumeChar('='))
                    throw std::runtime_error("malformed legacy Pluto field assignment");
                ParseValue();
                ExpectLineEnd();
                lua_rawset(L, tbl);
                lua_pop(L, 1);
                continue;
            }
            throw std::runtime_error("unsupported legacy Pluto statement");
        }
        if (!saw_return) throw std::runtime_error("legacy Pluto data missing return statement");
    }
};
struct Codec {
    lua_State* L;
    std::string bytes;
    size_t pos=0, calls=0;
    unsigned word=8;
    std::set<uint32_t> refs;
    void Guard(size_t depth) {
        if(depth>kMaxDepth || ++calls>kMaxObjects || !lua_checkstack(L,8))
            throw std::runtime_error("Pluto value graph exceeds limits");
    }
    void Put(uint64_t v,unsigned n=4) {
        if(bytes.size()+n>kMaxBytes) throw std::runtime_error("Pluto data too large");
        for(unsigned i=0;i<n;++i) {bytes.push_back(char(v));v>>=8;}
    }
    uint64_t Get(unsigned n=4) {
        if(n>bytes.size()-pos) throw std::runtime_error("truncated Pluto value");
        uint64_t v=0;for(unsigned i=0;i<n;++i)v|=uint64_t(uint8_t(bytes[pos++]))<<(8*i);
        return v;
    }
    void Read(size_t depth=0) {
        Guard(depth);
        auto first=Get(), ref=Get();
        if(first==0) {
            if(!ref) lua_pushnil(L);
            else {
                if(!refs.count(ref)) throw std::runtime_error("invalid Pluto reference");
                lua_rawgeti(L,3,int(ref));
            }
            return;
        }
        if(first!=1 || !ref || ref>kMaxObjects || !refs.insert(ref).second)
            throw std::runtime_error("invalid Pluto object header");
        const auto type=Get();
        switch(type) {
        case LUA_TBOOLEAN: {auto b=Get();if(b>1)throw std::runtime_error("invalid Pluto boolean");lua_pushboolean(L,b);break;}
        case LUA_TNUMBER: {uint64_t v=Get(8);double n;std::memcpy(&n,&v,8);lua_pushnumber(L,n);break;}
        case LUA_TSTRING: {
            auto n=Get(word);
            if(n>bytes.size()-pos)throw std::runtime_error("invalid Pluto string length");
            lua_pushlstring(L,bytes.data()+pos,n);pos+=n;break;
        }
        case LUA_TTABLE: {
            if(Get()!=0)throw std::runtime_error("Pluto special persistence requires a VM closure");
            lua_newtable(L);const int table=lua_gettop(L);
            lua_pushvalue(L,table);lua_rawseti(L,3,int(ref)); // before children: cycles
            Read(depth+1);
            if(!lua_isnil(L,-1) && !lua_istable(L,-1))throw std::runtime_error("invalid Pluto metatable");
            lua_setmetatable(L,table);
            while(true) {
                Read(depth+1);if(lua_isnil(L,-1)){lua_pop(L,1);break;}
                if(lua_type(L,-1)==LUA_TNUMBER && std::isnan(lua_tonumber(L,-1)))
                    throw std::runtime_error("NaN Pluto table key");
                Read(depth+1);lua_rawset(L,table);
            }
            break;
        }
        case 101: // permanent object; the supplied inverse table owns its lifetime
            Read(depth+1);lua_rawget(L,1);
            if(lua_isnil(L,-1))throw std::runtime_error("missing Pluto permanent object");
            break;
        default: throw std::runtime_error("unsupported Pluto VM type "+std::to_string(type));
        }
        lua_pushvalue(L,-1);lua_rawseti(L,3,int(ref));
    }
    void Write(int index,size_t depth=0) {
        Guard(depth);
        const int type=lua_type(L,index);
        if(type==LUA_TNIL) {Put(0);Put(0);return;}
        lua_pushvalue(L,index);lua_rawget(L,3);
        if(!lua_isnil(L,-1)){auto ref=lua_tointeger(L,-1);lua_pop(L,1);Put(0);Put(ref);return;}
        lua_pop(L,1);
        const auto ref=calls;
        // NaN is a value, but cannot be used as a reference-table key.
        if(type!=LUA_TNUMBER || !std::isnan(lua_tonumber(L,index))) {
            lua_pushvalue(L,index);lua_pushinteger(L,ref);lua_rawset(L,3);
        }
        Put(1);Put(ref);
        lua_pushvalue(L,index);lua_rawget(L,1);
        if(!lua_isnil(L,-1)){Put(101);Write(lua_gettop(L),depth+1);lua_pop(L,1);return;}
        lua_pop(L,1);Put(type);
        switch(type) {
        case LUA_TBOOLEAN: Put(lua_toboolean(L,index));break;
        case LUA_TNUMBER: {double n=lua_tonumber(L,index);uint64_t v;std::memcpy(&v,&n,8);Put(v,8);break;}
        case LUA_TSTRING: {
            size_t n;const auto* s=lua_tolstring(L,index,&n);Put(n,word);
            if(n>kMaxBytes-bytes.size())throw std::runtime_error("Pluto data too large");
            bytes.append(s,n);break;
        }
        case LUA_TTABLE: {
            Put(0);
            if(!lua_getmetatable(L,index))lua_pushnil(L);
            if(lua_istable(L,-1)) {
                lua_pushliteral(L,"__persist");lua_rawget(L,-2);
                const bool allowed=lua_isnil(L,-1) || (lua_isboolean(L,-1)&&lua_toboolean(L,-1));
                lua_pop(L,1);
                if(!allowed)throw std::runtime_error("unsupported Pluto special persistence");
            }
            Write(lua_gettop(L),depth+1);lua_pop(L,1);
            lua_pushnil(L);
            while(lua_next(L,index)) {
                Write(lua_gettop(L)-1,depth+1);Write(lua_gettop(L),depth+1);lua_pop(L,1);
            }
            Put(0);Put(0);break;
        }
        default: throw std::runtime_error("cannot persist Pluto VM type "+std::to_string(type));
        }
    }
};
int Persist(lua_State* L) {
    luaL_checktype(L,1,LUA_TTABLE);lua_settop(L,2);lua_newtable(L);
    try {Codec c{};c.L=L;c.Write(2);lua_pushlstring(L,c.bytes.data(),c.bytes.size());return 1;}
    catch(const std::exception& e){lua_pushstring(L,e.what());}
    return lua_error(L); // C++ temporaries have been destroyed before Lua longjmp
}
int Unpersist(lua_State* L) {
    luaL_checktype(L,1,LUA_TTABLE);size_t n;const char* s=luaL_checklstring(L,2,&n);
    if(!n){lua_pushnil(L);return 1;}
    if(n>kMaxBytes)return luaL_error(L,"Pluto data too large");
    if(n && (s[0]=='t' || s[0]=='\n')) {
        lua_settop(L,2);lua_newtable(L);
        try {
            LegacyTextParser p{};
            p.L=L;p.s=s;p.len=n;
            p.Parse();
            return 1;
        } catch(const std::exception& e) {
            lua_pushstring(L,e.what());
        }
        return lua_error(L); // C++ temporaries have been destroyed before Lua longjmp
    }
    for(unsigned word:{8u,4u}) {
        lua_settop(L,2);lua_newtable(L);
        try {
            Codec c{};c.L=L;c.bytes.assign(s,n);c.word=word;c.Read();
            if(c.pos!=n)throw std::runtime_error("trailing Pluto data");
            return 1;
        } catch(const std::exception& e) {if(word==4)lua_pushstring(L,e.what());}
    }
    return lua_error(L);
}
}
void RegisterPlutoCodec(lua_State* L) {
    lua_getglobal(L,"pluto");
    if(!lua_istable(L,-1)) {
        lua_pop(L,1);
        lua_newtable(L);
        lua_pushvalue(L,-1);
        lua_setglobal(L,"pluto");
    }
    lua_pushcfunction(L,Unpersist);lua_setfield(L,-2,"unpersist");
    lua_pushcfunction(L,Persist);lua_setfield(L,-2,"persist");lua_pop(L,1);
}
}
