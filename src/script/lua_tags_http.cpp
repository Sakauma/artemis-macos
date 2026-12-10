// lua_tags_http.cpp — [httpget]/[httppost] (HENPRI.exe handler 0x1400ea700).
//
// The original handler only starts an asynchronous request: it parks the
// interpreter (wait state 8), clears s.http.cancel, hands the tag to the
// CHttpActor and returns (0x1400ea736-0x1400ea7b2). One request may be in
// flight at a time; a second one is dropped silently *after* the cancel flag
// was cleared. Results are written to the script variables named by
// varname_code / varname_data (never to fixed s.http.* variables). The cancel
// flag closes the request without writing a result; the next request clears
// it. Error codes: -1 = enqueue/DNS failure, -2 = in-flight pump failure,
// -3 = response parse failure (texts from 0x140370b98/b18/b50).
#include "script/lua_engine.h"
#include "log/logger.h"

#include <mutex>
#include <string>
#include <utility>

namespace artc {
namespace {
// PE string, CP932: 0x140370b98. (The -2/-3 texts are produced by the host,
// which owns the transport; the engine itself only synthesises -1.)
const char kHttpBadUrl[] = "ドメインが見つからないか、不正なURLです";
// 0x140370cc8 "%s (%d,%d)"; the two numbers are the socket's stage/wsaerr
// (0,0 for failures the engine synthesises itself).
std::string HttpErrorText(const char *what) {
    return std::string(what) + " (0,0)";
}
} // namespace

bool LuaEngine::TagHttp(const std::string &tag, TagAttrs &m) {
    const bool post = tag == "httppost";
    // Handler order: park the interpreter, clear s.http.cancel, then request.
    vars_["s.http.cancel"] = "0";
    sysvals_["http.cancel"] = "0";
    if (http_inflight_) {
        Log(kLogInfo, "http: request dropped, one is already in flight");
        return true;
    }
    HttpRequest req;
    req.post = post;
    req.url = m.count("url") ? m["url"] : std::string();
    // Headers are parsed for both methods: a missing header_key<N> ends the
    // loop, and a key without its header_value<N> ends it silently
    // (0x14010e6cb-0x14010e6f5).
    for (int i = 0;; ++i) {
        const std::string k = "header_key" + std::to_string(i);
        if (!m.count(k)) break;
        const std::string v = "header_value" + std::to_string(i);
        if (!m.count(v)) break;
        req.headers.emplace_back(m[k], m[v]);
    }
    // The body loop only exists in the POST branch (0x14010e960-0x14010f51e).
    // key<N> is the field name, value<N> the plain value or file<N> a local
    // path. A missing key ends the loop; a name with neither value nor file
    // is a script-level error, but the original keeps going and still sends
    // the request (0x14010f446 → 0x14010f4ae → inc r12d).
    if (post) {
        for (int i = 0;; ++i) {
            const std::string k = "key" + std::to_string(i);
            if (!m.count(k)) break;
            const std::string v = "value" + std::to_string(i);
            const std::string f = "file" + std::to_string(i);
            if (m.count(v)) {
                req.fields.emplace_back(m[k], m[v]);
            } else if (m.count(f)) {
                req.files.emplace_back(m[k], m[f]);
            } else {
                Log(kLogError, "http: " + k + " has neither value" +
                                   std::to_string(i) + " nor file" +
                                   std::to_string(i) + "; field skipped");
            }
        }
        // The multipart branch ignores the urlencoded table entirely
        // (0x14010f516 → 0x14010f698 never references [rbp+0x150]).
        if (!req.files.empty()) req.fields.clear();
    }
    req.code_var = m.count("varname_code") ? m["varname_code"] : std::string();
    req.data_var = m.count("varname_data") ? m["varname_data"] : std::string();
    http_code_var_ = req.code_var;
    http_data_var_ = req.data_var;
    const uint64_t id = ++http_serial_;
    http_inflight_ = id;
    wait_accept_input_ = false;
    SetWaiting(true);
    std::shared_ptr<HttpMailbox> mailbox = http_mailbox_;
    auto push_result = [mailbox, id](int code, const char *what) {
        HttpResult r;
        r.code = code;
        r.data = HttpErrorText(what);
        std::lock_guard<std::mutex> lock(mailbox->mutex);
        if (!mailbox->cancelled)
            mailbox->ready.push_back(HttpPending{id, std::move(r)});
    };
    if (req.url.empty()) {
        // Empty host fails in the first pump: code -1, same message.
        Log(kLogInfo, "http: empty url, reporting -1");
        push_result(-1, kHttpBadUrl);
        return true;
    }
    if (http_handler_) {
        http_handler_(id, req, [mailbox, id](HttpResult result) {
            std::lock_guard<std::mutex> lock(mailbox->mutex);
            if (!mailbox->cancelled)
                mailbox->ready.push_back(HttpPending{id, std::move(result)});
        });
    } else {
        // No host transport: DNS/connection fails exactly like a disconnected
        // machine, so the script's -1 branch runs instead of hanging.
        Log(kLogWarn, "http: no host network handler; reporting -1");
        push_result(-1, kHttpBadUrl);
    }
    return true;
}

void LuaEngine::DrainHttp() {
    if (!http_inflight_) return;
    // The original checks the cancel flag before polling, every frame
    // (0x1400c1f42/0x1400c1f84). Scripts write it as s.http.cancel; the
    // sysvals spelling is accepted for host-side callers.
    auto cancel_flag = [this]() -> std::string {
        const auto it = vars_.find("s.http.cancel");
        if (it != vars_.end()) return it->second;
        const auto sv = sysvals_.find("http.cancel");
        return sv == sysvals_.end() ? std::string() : sv->second;
    };
    if (cancel_flag() == "1") {
        const uint64_t id = http_inflight_;
        http_inflight_ = 0;
        if (http_mailbox_) {
            std::lock_guard<std::mutex> lock(http_mailbox_->mutex);
            http_mailbox_->ready.clear();
        }
        // Release the host socket; a cancelled request writes no result
        // (0x1400c1fc4).
        if (http_cancel_handler_) http_cancel_handler_(id);
        http_code_var_.clear();
        http_data_var_.clear();
        SetWaiting(false);
        return;
    }
    std::vector<HttpPending> ready;
    if (http_mailbox_) {
        std::lock_guard<std::mutex> lock(http_mailbox_->mutex);
        ready.swap(http_mailbox_->ready);
    }
    for (const auto &pending : ready) {
        if (pending.id != http_inflight_) continue;   // stale/cancelled
        http_inflight_ = 0;
        // varname_* name the destination variables; absent means "do not
        // write", not "write to s.http.*".
        if (!http_code_var_.empty())
            vars_[http_code_var_] = std::to_string(pending.result.code);
        if (!http_data_var_.empty()) vars_[http_data_var_] = pending.result.data;
        http_code_var_.clear();
        http_data_var_.clear();
        SetWaiting(false);
        return;
    }
}

} // namespace artc
