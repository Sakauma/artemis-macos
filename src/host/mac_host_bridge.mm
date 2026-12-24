// mac_host_bridge.mm — see mac_host_bridge.h.
#import <Cocoa/Cocoa.h>

#include "host/mac_host_bridge.h"
#include "log/logger.h"
#include "script/dialog_request.h"
#include "script/lua_engine.h"
#include "script/native_modules.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

// ---- HTTP transport: shared session + redirect policy ------------------
@interface ArctHttpRedirect : NSObject <NSURLSessionTaskDelegate>
@end

static NSURLSession *g_http_session = nil;
static ArctHttpRedirect *g_http_redirect = nil;
static NSMutableDictionary *g_http_hops = nil;

static NSURLSession *HttpSession(void) {
    if (!g_http_session) {
        g_http_hops = [[NSMutableDictionary alloc] init];
        g_http_redirect = [[ArctHttpRedirect alloc] init];
        NSURLSessionConfiguration *cfg =
            [NSURLSessionConfiguration defaultSessionConfiguration];
        // The original has no timeout (sock+0x34 is only cleared); the host
        // keeps an effectively infinite one.
        cfg.timeoutIntervalForRequest = 86400.0 * 7.0;
        cfg.timeoutIntervalForResource = 86400.0 * 7.0;
        g_http_session = [NSURLSession sessionWithConfiguration:cfg
                                                       delegate:g_http_redirect
                                                  delegateQueue:nil];
    }
    return g_http_session;
}

static void HttpForgetTask(NSURLSessionTask *task) {
    if (!task || !g_http_hops) return;
    @synchronized(g_http_hops) {
        [g_http_hops removeObjectForKey:@(task.taskIdentifier)];
    }
}

@implementation ArctHttpRedirect
- (void)URLSession:(NSURLSession *)session
                          task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response
                    newRequest:(NSURLRequest *)request
             completionHandler:(void (^)(NSURLRequest *_Nullable))completionHandler {
    (void)session;
    (void)response;
    NSString *method = task.originalRequest.HTTPMethod ?: @"GET";
    BOOL follow = NO;
    @synchronized(g_http_hops) {
        NSNumber *hops = g_http_hops[@(task.taskIdentifier)];
        const NSInteger count = hops ? [hops integerValue] : 0;
        // GET: gate +0x110 = 1, never follow (0x140171177). POST: follows one
        // hop and re-issues it as GET (0x140170d4a / 0x1401716ee-0x140171c30).
        // Never follow redirects to non-http(s) schemes (e.g. file://).
        NSString *scheme = [[request.URL scheme] lowercaseString];
        const BOOL allowed_scheme = request.URL.host.length > 0 &&
            ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]);
        if (allowed_scheme && [method isEqualToString:@"POST"] && count < 1) {
            g_http_hops[@(task.taskIdentifier)] = @(count + 1);
            follow = YES;
        }
    }
    completionHandler(follow ? request : nil);
}
@end

// ---- [ime] host text input backend -------------------------------------
@interface ArctTextInputWindow : NSPanel
@end
@implementation ArctTextInputWindow
- (BOOL)canBecomeKeyWindow { return YES; }
@end

namespace {
class MacTextInputBackend;
} // namespace

@interface ArctTextInputTarget : NSObject <NSTextFieldDelegate>
- (void)commitAction:(id)sender;
@end

static MacTextInputBackend *g_text_input_backend = nullptr;

namespace {

class MacTextInputBackend final : public artc::LuaEngine::TextInputBackend {
public:
    void SetCallbacks(std::shared_ptr<artc::host::MacHostBridgeCallbacks> cbs) {
        callbacks_ = std::move(cbs);
    }

    void Open(const artc::LuaEngine::TextInputRequest &request) override {
        @autoreleasepool {
            EnsureWindow();
            committed_ = false;
            closed_ = false;
            [field_ setStringValue:Ns(request.initial)];
            NSWindow *main_win = MainWindow();
            if (main_win) [main_win makeKeyAndOrderFront:nil];
            [window_ makeKeyAndOrderFront:nil];
            [window_ makeFirstResponder:field_];
            [field_ selectText:nil];
            SetRect(request);
        }
    }

    void SetRect(const artc::LuaEngine::TextInputRequest &request) override {
        if (!window_) return;
        @autoreleasepool {
            NSRect r = ScreenRect(request);
            [window_ setFrame:r display:YES];
            [field_ setFrame:NSInsetRect([[window_ contentView] bounds], 3, 3)];
        }
    }

    artc::LuaEngine::TextInputState Poll() override {
        artc::LuaEngine::TextInputState state;
        if (!field_) {
            state.closed = true;
            return state;
        }
        @autoreleasepool {
            NSString *text = [field_ stringValue];
            state.text = text ? [text UTF8String] : std::string();
            state.committed = committed_;
            state.closed = closed_;
            committed_ = false;
        }
        return state;
    }

    void Close() override {
        @autoreleasepool {
            if (window_) [window_ orderOut:nil];
            NSWindow *main_win = MainWindow();
            if (main_win) {
                NSView *view = [main_win contentView];
                [main_win makeKeyAndOrderFront:nil];
                if (view) [main_win makeFirstResponder:view];
            }
            committed_ = false;
        }
    }

    void MarkCommitted() { committed_ = true; }

    void Teardown() {
        @autoreleasepool {
            if (g_text_input_backend == this) g_text_input_backend = nullptr;
            if (field_) {
                [field_ setDelegate:nil];
                [field_ setTarget:nil];
            }
            if (window_) {
                [window_ orderOut:nil];
                [window_ close];
            }
            field_ = nil;
            target_ = nil;
            window_ = nil;
            callbacks_.reset();
            committed_ = false;
            closed_ = true;
        }
    }

    ~MacTextInputBackend() override { Teardown(); }

private:
    NSWindow *MainWindow() const {
        return (callbacks_ && callbacks_->get_main_window)
                   ? callbacks_->get_main_window()
                   : nil;
    }

    static NSString *Ns(const std::string &text) {
        NSString *s = [NSString stringWithUTF8String:text.c_str()];
        return s ?: @"";
    }

    NSRect ScreenRect(const artc::LuaEngine::TextInputRequest &request) const {
        artc::host::StageViewMetrics m;
        if (callbacks_ && callbacks_->get_metrics) m = callbacks_->get_metrics();
        const float stage_w = m.stage_w > 0 ? m.stage_w : 1280.0f;
        const float stage_h = m.stage_h > 0 ? m.stage_h : 720.0f;
        const float pt_w = m.pt_w > 0 ? m.pt_w : stage_w;
        const float pt_h = m.pt_h > 0 ? m.pt_h : stage_h;
        const float scale = std::min(pt_w / stage_w, pt_h / stage_h);
        const float vw = stage_w * scale, vh = stage_h * scale;
        const float ox = (pt_w - vw) * 0.5f, oy = (pt_h - vh) * 0.5f;
        float w = std::max(60.0f, request.width * scale);
        float h = std::max(26.0f, request.height * scale);
        float x = ox + request.left * scale;
        float y = oy + request.top * scale;
        if (pt_w > 0) {
            if (x + w > pt_w) x = std::max(0.0f, pt_w - w);
            if (x < 0) { x = 0; w = std::min(w, pt_w); }
        }
        if (pt_h > 0) {
            if (y + h > pt_h) y = std::max(0.0f, pt_h - h);
            if (y < 0) { y = 0; h = std::min(h, pt_h); }
        }
        NSRect view_rect = NSMakeRect(x, y, w, h);
        NSWindow *window = MainWindow();
        NSView *view = window ? [window contentView] : nil;
        if (!window || !view) return view_rect;
        NSRect window_rect = [view convertRect:view_rect toView:nil];
        return [window convertRectToScreen:window_rect];
    }

    void EnsureWindow() {
        if (window_) return;
        @autoreleasepool {
            window_ = [[ArctTextInputWindow alloc]
                initWithContentRect:NSMakeRect(0, 0, 240, 26)
                          styleMask:NSWindowStyleMaskBorderless
                            backing:NSBackingStoreBuffered
                              defer:NO];
            [window_ setLevel:NSFloatingWindowLevel];
            [window_ setReleasedWhenClosed:NO];
            [window_ setOpaque:YES];
            [window_ setBackgroundColor:[NSColor colorWithCalibratedWhite:0.1 alpha:0.96]];
            [window_ setHasShadow:YES];
            field_ = [[NSTextField alloc]
                initWithFrame:NSInsetRect([[window_ contentView] bounds], 3, 3)];
            [field_ setFont:[NSFont systemFontOfSize:16]];
            [field_ setBezeled:YES];
            [field_ setDrawsBackground:YES];
            [field_ setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
            target_ = [[ArctTextInputTarget alloc] init];
            [field_ setDelegate:target_];
            [field_ setTarget:target_];
            [field_ setAction:@selector(commitAction:)];
            [[window_ contentView] addSubview:field_];
            g_text_input_backend = this;
        }
    }

    std::shared_ptr<artc::host::MacHostBridgeCallbacks> callbacks_;
    ArctTextInputWindow *window_ = nil;
    NSTextField *field_ = nil;
    ArctTextInputTarget *target_ = nil;
    bool committed_ = false;
    bool closed_ = false;
};

} // namespace

@implementation ArctTextInputTarget
- (void)commitAction:(id)sender {
    (void)sender;
    if (g_text_input_backend) g_text_input_backend->MarkCommitted();
}
- (BOOL)control:(NSControl *)control textView:(NSTextView *)textView
    doCommandBySelector:(SEL)selector {
    (void)control;
    (void)textView;
    if (selector == @selector(insertNewline:) ||
        selector == @selector(insertNewlineIgnoringFieldEditor:)) {
        if (g_text_input_backend) g_text_input_backend->MarkCommitted();
        return YES;
    }
    // The original has no cancel path: Escape must not end the session.
    if (selector == @selector(cancelOperation:)) return YES;
    return NO;
}
@end

namespace artc {
namespace host {

void InstallMacHostBridge(LuaEngine &lua, MacHostBridgeCallbacks callbacks) {
    auto cbs = std::make_shared<MacHostBridgeCallbacks>(std::move(callbacks));

    auto app_name_ns = [cbs]() -> NSString * {
        const std::string name =
            (cbs->get_app_name) ? cbs->get_app_name() : std::string("Artemis");
        return [NSString stringWithUTF8String:name.c_str()] ?: @"Artemis";
    };

    lua.SetCaptionHandler([cbs, app_name_ns](const std::string &text) {
        NSWindow *win = cbs->get_main_window ? cbs->get_main_window() : nil;
        artc::Log(artc::kLogInfo, std::string("mac host: caption -> ") + text +
                                      (win ? " (window ok)" : " (no window!)"));
        @autoreleasepool {
            if (!win) return;
            NSString *title = [NSString stringWithUTF8String:text.c_str()];
            [win setTitle:title ?: app_name_ns()];
        }
    });

    lua.SetWindowStateHandler([cbs](const std::string &what) -> std::string {
        NSWindow *win = cbs->get_main_window ? cbs->get_main_window() : nil;
        if (!win) return "0";
        bool on = false;
        if (what == "fullscreen")
            on = ([win styleMask] & NSWindowStyleMaskFullScreen) != 0;
        else if (what == "minimize")
            on = [win isMiniaturized];
        return on ? "1" : "0";
    });

    static bool g_cursor_hidden = false;
    lua.SetCursorHandler([](bool hidden) {
        if (hidden == g_cursor_hidden) return;
        g_cursor_hidden = hidden;
        if (hidden) [NSCursor hide];
        else [NSCursor unhide];
    });

    static NSMutableDictionary *g_http_tasks = nil;
    if (!g_http_tasks) g_http_tasks = [[NSMutableDictionary alloc] init];
    lua.SetHttpHandler([](uint64_t id, const artc::LuaEngine::HttpRequest &req,
                          std::function<void(artc::LuaEngine::HttpResult)> done) {
        @autoreleasepool {
            NSString *url_text = [NSString stringWithUTF8String:req.url.c_str()];
            NSURL *url = url_text ? [NSURL URLWithString:url_text] : nil;
            auto fail = [&done](int code, const std::string &message) {
                artc::LuaEngine::HttpResult r;
                r.code = code;
                r.data = message;
                done(r);
            };
            NSString *scheme = [[url scheme] lowercaseString];
            if (!url || !url.host.length ||
                !([scheme isEqualToString:@"http"] ||
                  [scheme isEqualToString:@"https"])) {
                artc::Log(artc::kLogWarn, "mac host: http refused non-http(s) url");
                fail(-1, "ドメインが見つからないか、不正なURLです (0,0)");
                return;
            }
            NSMutableURLRequest *rq = [NSMutableURLRequest requestWithURL:url];
            rq.HTTPMethod = req.post ? @"POST" : @"GET";
            rq.timeoutInterval = 86400.0 * 7.0;
            for (const auto &h : req.headers) {
                NSString *hk = [NSString stringWithUTF8String:h.first.c_str()];
                NSString *hv = [NSString stringWithUTF8String:h.second.c_str()];
                if (hk && hv) [rq setValue:hv forHTTPHeaderField:hk];
            }
            if (req.post) {
                NSMutableData *body = [NSMutableData data];
                if (req.files.empty()) {
                    for (const auto &f : req.fields) {
                        if (body.length)
                            [body appendData:[@"&" dataUsingEncoding:NSUTF8StringEncoding]];
                        [body appendData:[NSData dataWithBytes:f.first.data()
                                                         length:f.first.size()]];
                        [body appendData:[@"=" dataUsingEncoding:NSUTF8StringEncoding]];
                        [body appendData:[NSData dataWithBytes:f.second.data()
                                                         length:f.second.size()]];
                    }
                    rq.HTTPBody = body;
                    [rq setValue:@"application/x-www-form-urlencoded"
                        forHTTPHeaderField:@"Content-Type"];
                } else {
                    NSString *boundary = [NSString stringWithFormat:@"--%u", arc4random()];
                    for (const auto &f : req.files) {
                        NSString *path = [NSString stringWithUTF8String:f.second.c_str()];
                        NSData *file = path ? [NSData dataWithContentsOfFile:path] : nil;
                        if (!file) {
                            artc::Log(artc::kLogError,
                                      "mac host: http file not found: " + f.second);
                            continue;
                        }
                        NSString *name = [path lastPathComponent];
                        [body appendData:[[NSString stringWithFormat:
                            @"--%@\r\nContent-Disposition: form-data; name=\"%@\"; filename=\"%@\"\r\n"
                             "Content-Type: application/octet-stream\r\n\r\n",
                            boundary, [NSString stringWithUTF8String:f.first.c_str()], name]
                            dataUsingEncoding:NSUTF8StringEncoding]];
                        [body appendData:file];
                        [body appendData:[@"\r\n" dataUsingEncoding:NSUTF8StringEncoding]];
                    }
                    [body appendData:[[NSString stringWithFormat:@"--%@--\r\n", boundary]
                        dataUsingEncoding:NSUTF8StringEncoding]];
                    rq.HTTPBody = body;
                    [rq setValue:[NSString stringWithFormat:
                                      @"multipart/form-data; boundary=%@", boundary]
                        forHTTPHeaderField:@"Content-Type"];
                }
            }
            __block NSURLSessionDataTask *task_ref = nil;
            NSURLSessionDataTask *task = [HttpSession()
                dataTaskWithRequest:rq
                  completionHandler:^(NSData *data, NSURLResponse *resp, NSError *error) {
                      artc::LuaEngine::HttpResult out;
                      HttpForgetTask(task_ref);
                      @synchronized(g_http_tasks) {
                          [g_http_tasks removeObjectForKey:@(id)];
                      }
                      if (error || !resp) {
                          const bool lookup =
                              error && [error.domain isEqualToString:NSURLErrorDomain] &&
                              (error.code == NSURLErrorCannotFindHost ||
                               error.code == NSURLErrorDNSLookupFailed ||
                               error.code == NSURLErrorBadURL ||
                               error.code == NSURLErrorUnsupportedURL);
                          out.code = lookup ? -1 : -2;
                          out.data = lookup
                              ? "ドメインが見つからないか、不正なURLです (0,0)"
                              : "サーバとの通信に失敗しました (0,0)";
                      } else if (![resp isKindOfClass:[NSHTTPURLResponse class]]) {
                          out.code = -3;
                          out.data = "サーバとの通信に失敗しました (0,0)";
                      } else {
                          out.code = (int)[(NSHTTPURLResponse *)resp statusCode];
                          if (data && data.length)
                              out.data.assign((const char *)data.bytes, (size_t)data.length);
                      }
                      done(out);
                  }];
            task_ref = task;
            @synchronized(g_http_tasks) { g_http_tasks[@(id)] = task; }
            [task resume];
        }
    });

    lua.SetHttpCancelHandler([](uint64_t id) {
        NSURLSessionDataTask *task = nil;
        @synchronized(g_http_tasks) {
            task = [g_http_tasks objectForKey:@(id)];
#if !__has_feature(objc_arc)
            [task retain];
#endif
            [g_http_tasks removeObjectForKey:@(id)];
        }
        if (task) {
            HttpForgetTask(task);
            [task cancel];
#if !__has_feature(objc_arc)
            [task release];
#endif
        }
    });

    // Built-in [callnative] module: iarsys64.dll (plus iarsys32.dll / iarsys.dll).
    // Registered via the modular registry so unknown DLLs automatically log a
    // clear one-time diagnostic warning instead of being silently swallowed.
    auto visible_frame = [cbs]() -> NSRect {
        NSWindow *win = cbs->get_main_window ? cbs->get_main_window() : nil;
        NSScreen *screen = (win && win.screen) ? win.screen : [NSScreen mainScreen];
        return screen ? [screen visibleFrame] : NSMakeRect(0, 0, 1280, 720);
    };
    auto primary_height = []() -> CGFloat {
        NSArray<NSScreen *> *screens = [NSScreen screens];
        if (screens && [screens count] > 0) return [screens objectAtIndex:0].frame.size.height;
        NSScreen *main = [NSScreen mainScreen];
        return main ? main.frame.size.height : 720.0;
    };
    auto apply_window_rect = [cbs, visible_frame, primary_height](
                                 bool has_pos, int x, int y, int w, int h) -> bool {
        NSWindow *win = cbs->get_main_window ? cbs->get_main_window() : nil;
        const bool fixed = cbs->is_fixed_window ? cbs->is_fixed_window() : false;
        if (!win || fixed) return true;
        if (([win styleMask] & NSWindowStyleMaskFullScreen) != 0) return true;
        const NSRect vis = visible_frame();
        const int max_w = std::max(320, (int)std::lround(vis.size.width));
        const int max_h = std::max(180, (int)std::lround(vis.size.height));
        w = std::clamp(w, 320, max_w);
        h = std::clamp(h, 180, max_h);
        const NSRect cur_frame = [win frame];
        const NSRect cur_content = [win contentRectForFrameRect:cur_frame];
        NSRect target_content;
        if (has_pos) {
            const CGFloat sh = primary_height();
            target_content = NSMakeRect(x, sh - (y + h), w, h);
        } else {
            const CGFloat top_edge = cur_content.origin.y + cur_content.size.height;
            target_content = NSMakeRect(cur_content.origin.x, top_edge - h, w, h);
        }
        NSRect frame = [win frameRectForContentRect:target_content];
        if (frame.origin.x < vis.origin.x) frame.origin.x = vis.origin.x;
        if (frame.origin.x + frame.size.width > vis.origin.x + vis.size.width)
            frame.origin.x = std::max(vis.origin.x,
                                      vis.origin.x + vis.size.width - frame.size.width);
        if (frame.origin.y < vis.origin.y) frame.origin.y = vis.origin.y;
        if (frame.origin.y + frame.size.height > vis.origin.y + vis.size.height)
            frame.origin.y = std::max(vis.origin.y,
                                      vis.origin.y + vis.size.height - frame.size.height);
        [win setFrame:frame display:YES];
        return true;
    };

    IarsysWindowHooks iarsys_hooks;
    iarsys_hooks.get_exec_name = []() { return std::string(); };
    iarsys_hooks.get_desktop_size = [visible_frame](int &w, int &h) {
        const NSRect vis = visible_frame();
        w = (int)std::lround(vis.size.width);
        h = (int)std::lround(vis.size.height);
        return true;
    };
    iarsys_hooks.get_window_position = [cbs, primary_height](IarsysWindowHooks::Rect &r) {
        NSWindow *win = cbs->get_main_window ? cbs->get_main_window() : nil;
        if (!win) return false;
        const NSRect c = [win contentRectForFrameRect:[win frame]];
        const CGFloat sh = primary_height();
        r.left = (int)std::lround(c.origin.x);
        r.top = (int)std::lround(sh - (c.origin.y + c.size.height));
        r.width = (int)std::lround(c.size.width);
        r.height = (int)std::lround(c.size.height);
        return true;
    };
    iarsys_hooks.set_window_size = [apply_window_rect](int w, int h) {
        return apply_window_rect(false, 0, 0, w, h);
    };
    iarsys_hooks.set_window_position = [apply_window_rect](int x, int y, int w, int h) {
        return apply_window_rect(true, x, y, w, h);
    };
    artc::RegisterBuiltinIarsysModule(lua, std::move(iarsys_hooks));

    lua.SetWindowCommandHandler([cbs](const std::string &cmd) {
        artc::Log(artc::kLogInfo, std::string("mac host: window command -> ") + cmd);
        dispatch_async(dispatch_get_main_queue(), ^{
            NSWindow *win = cbs->get_main_window ? cbs->get_main_window() : nil;
            if (!win) return;
            if (cmd == "fullscreen") {
                [win toggleFullScreen:nil];
            } else if (cmd == "minimize") {
                if ([win isMiniaturized]) [win deminiaturize:nil];
                else [win miniaturize:nil];
            }
        });
    });

    lua.SetBrowserHandler([](const std::string &url) {
        artc::Log(artc::kLogInfo, std::string("mac host: openbrowser -> ") + url);
        @autoreleasepool {
            NSString *s = [NSString stringWithUTF8String:url.c_str()];
            NSURL *u = s ? [NSURL URLWithString:s] : nil;
            NSString *scheme = [[u scheme] lowercaseString];
            if (!u || !([scheme isEqualToString:@"http"] ||
                        [scheme isEqualToString:@"https"])) {
                artc::Log(artc::kLogWarn,
                          "mac host: openbrowser refused non-http(s) url");
                return;
            }
            [[NSWorkspace sharedWorkspace] openURL:u];
        }
    });

    lua.SetDialogHandler([cbs](artc::DialogRequest &req) -> bool {
        if (cbs->set_dialog_open) cbs->set_dialog_open(true);
        bool accepted = false;
        @autoreleasepool {
            NSAlert *alert = [[NSAlert alloc] init];
#if !__has_feature(objc_arc)
            [alert autorelease];
#endif
            NSString *title = [NSString
                stringWithUTF8String:req.title.empty() ? "Notice" : req.title.c_str()];
            alert.messageText = title ?: @"Notice";
            if (!req.message.empty()) {
                NSString *info = [NSString stringWithUTF8String:req.message.c_str()];
                alert.informativeText = info ?: @"";
            }
            if (req.has_input) {
                [alert addButtonWithTitle:@"OK"];
                [alert addButtonWithTitle:@"Cancel"];
                NSTextField *field = [[NSTextField alloc]
                    initWithFrame:NSMakeRect(0, 0, 280, 24)];
#if !__has_feature(objc_arc)
                [field autorelease];
#endif
                [alert setAccessoryView:field];
                [alert.window setInitialFirstResponder:field];
                const NSModalResponse r = [alert runModal];
                if (r == NSAlertFirstButtonReturn) {
                    accepted = true;
                    std::string s = field.stringValue ? [field.stringValue UTF8String] : "";
                    if (req.textfieldsize > 0 && s.size() > (size_t)req.textfieldsize)
                        s.resize(req.textfieldsize);
                    req.text = s;
                }
            } else if (req.has_result) {
                [alert addButtonWithTitle:@"OK"];
                [alert addButtonWithTitle:@"Cancel"];
                accepted = ([alert runModal] == NSAlertFirstButtonReturn);
            } else {
                [alert addButtonWithTitle:@"OK"];
                [alert runModal];
                accepted = true;
            }
        }
        req.accepted = accepted;
        if (cbs->set_dialog_open) cbs->set_dialog_open(false);
        return accepted;
    });

    static MacTextInputBackend backend;
    backend.Close();
    backend.SetCallbacks(cbs);
    lua.SetTextInputBackend(&backend);
}

void ShutdownMacHostBridge() {
    @autoreleasepool {
        if (g_text_input_backend) {
            g_text_input_backend->Teardown();
        }
    }
}

} // namespace host
} // namespace artc
