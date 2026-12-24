# 引擎维护笔记

这里记录修改核心代码时容易遗漏的约定。构建和测试命令从仓库根目录运行。

## 1. 修改依据

游戏行为以 HENPRI 的实际运行情况为准。修改解释器或渲染结果时，先保留一个能重现问题的场景，再补回归测试。实现依据是文件格式、接口和可观察的行为，引用外部代码时保留来源和许可。

## 2. 模块分层与依赖方向

```text
host / jni / cli
  └─ core：EngineContext
      ├─ script → render
      ├─ audio / pack / config
      └─ util / input / save
```

`EngineContext` 负责创建各模块。引擎模块不引用 `core/`；`render/` 不引用 `script/`；脚本的头文件用前置声明，渲染实现的 include 放进 `.cpp`。公共类型放在 `util/`、`input/` 或 `save/`。

## 3. 标签分发

入口在 [lua_tag_dispatch.cpp](../src/script/lua_tag_dispatch.cpp)。`RawTagTable` 先处理需要直接读 Lua 表的标签，再通过 `TagTable` 分发解析后的属性。`seton* / delon*` 由 `TagGenericSetOn` 接续处理。

新增 handler 放到对应的 `lua_tags_*.cpp`，声明放进 `lua_engine.h`：

```cpp
bool TagXxx(const std::string& tag, TagAttrs& attrs);
```

返回 `false` 表示当前 handler 未处理。依赖合成器的标签先检查 `compositor_`。`font` 的 raw handler 记下高度后还会进入公共处理，这个返回值有意保留。

点击等待标签是 `@ / p / clickwait`；`rp` 是翻页。未注册标签保持 no-op，并在首次遇到时输出 `tag[trace]`。

## 4. GL 与文字资源

`ARTC_HAS_GLES` 选择真实图形实现。合成器同时有无 GL 的实现，修改公开接口时两处一起更新。

`STB_TRUETYPE_IMPLEMENTATION` 只在 `glyph_atlas.cpp` 定义；`STB_IMAGE_IMPLEMENTATION` 只在 `compositor.cpp` 中定义（ARM64/NEON 目标在未定义 `STBI_NO_SIMD` 时自动开启 `STBI_NEON`）。`stb_image.h` 与 `stb_truetype.h` 位于 `third_party/stb/`，不在 `cmake --install` 中导出到 `include/artemis-runtime`（`src/host/` 私有头亦不导出）。

字形图集（`GlyphAtlas`）按 glyph、字号、描边和颜色缓存，采用零临时堆分配草稿缓冲与逐比特精确的快速圆盘描边（`ComputeDiskBorder`，基于精确整数半弦与 1D 水平最大值链式滑窗）。图集默认懒分配最多 `kMaxPages = 16` 页（可配置上限 `kMaxSupportedPages = 64`），维护单调 `Page::last_used` 与 `generation`：`Compositor::SetText` 通过 `Lookup(..., pinned_pages_mask)` 与 `PageBit(page)` 固定所有活跃图层及当前排版已放置的页面，容量满时优先回收最冷的未固定页（仅清除该页缓存项、原地清零像素、整页标脏并递增 `generation`，触发单页 `glTexSubImage2D` 上传而不置位 `WasReset()`）；仅当全部页面均被固定时才回退到全量 `Invalidate()` + `WasReset()`。换字体与 `ReleaseGl` 都会清理缓存。文字层使用共享图集，判断是否有内容时同时检查纹理和 glyph 列表。

GL 模式下 `Compositor::image_cache_` 改为缓存引用计数 GPU 纹理句柄（`shared_tex_refs_`）、尺寸与 32×32 `AlphaGrid`（约 1 KB/图），上传后立即释放未压缩 CPU RGBA 数据。修改图层纹理的入口（`LoadImage*`、`SetPixels`、`SetYuvPixels`、`SetText`、`DeleteLayer*`、`ResetScene`、`ReleaseGl`）统一走 `ReleaseLayerTexture`，`SetPixels` 在原地 `glTexSubImage2D` 前必须检查 `!IsSharedTexture(l.texture)` 以避免篡改共享缓存纹理；`ResetScene` 保留 `image_cache_`，`ReleaseGl` 清理全部缓存与共享纹理。

视频渲染优先走 GPU YUV420P 着色器快路径：`VideoDecoder::ExportStagedYuv420p` 零拷贝导出 planar `Y/U/V`（及伴生 `*_m.ogv` 的 `mask_y` 亮度遮罩）与 BT.601/BT.709、Limited/Full 元数据；`Compositor::SupportsYuvUpload()` / `SetYuvPixels()` 按 `GL_LUMINANCE` 平面上传（Desktop GL 使用 `GL_UNPACK_ROW_LENGTH`，GLES2 使用复用的紧凑行缓冲）并由兼容 `shader_compat.h` 的 `kYuvFs` 完成矩阵变换与遮罩合成。无 GL stub 返回 `false`，`VideoPlayer` 自动回退至 `ConvertStaged() + SetPixels()`。

## 5. 资源包

`Pf8Reader::Open` 建立归一化索引，同名记录取首条。UTF-8 路径未命中时再尝试 CP932。包之间则由补丁链决定覆盖顺序。

Reader 持有文件描述符，按偏移使用 `pread`，不复制 Reader 对象。XOR 相位从每个文件数据的起点计算，分段读取（`Pf8Reader::ReadRange` / `ReadRangeInto`）也沿用该相位。

`PackManager` 提供与 `Read()` 优先级完全一致（本地散文件 > 高编号补丁包 > 基础包 > `FileProvider` sidecar）的线程安全范围流式读取：`OpenStream` / `FileSize` / `ReadRange` / `ReadRangeInto`。`PackManager::Stream` 通过引用计数的 `SharedFd` 共享封包描述符（零额外 fd 复制）或持有独立散文件 fd，即使宿主析构或重开 `PackManager` 也不会悬空。`VideoDecoder` / `VideoPlayer` 支持通过 `OpenPackVideoSource` + 自定义 FFmpeg `AVIOContext` 流式播放正片与 `*_m.ogv` 透明遮罩影片，同时保留原有的 `Open(Bytes, Bytes)` 内存重载；在具备 GL 支持的 YUV420P 路径上优先走零拷贝 `ExportStagedYuv420p` + `Compositor::SetYuvPixels` GPU 着色器合成，非 YUV420P 或无 GL 宿主自动回退至 `ConvertStaged`（遮罩合成在连续跨度下走 ARM64 NEON 16 像素向量化 + 标量回退，像素结果与标量逐字节拷贝完全一致）。

## 6. 存档

文件经 `save_storage.cpp` 写入：排他创建临时文件、完整写入、`fsync`，最后 rename。失败时保留旧文件。

新档是 BOWS，根字段 200 内嵌 ARCV v2 检查点。读档时先恢复执行位置和调用栈，清除瞬时 wait，再运行游戏的 `onLoad`；它负责重新建立等待与演出流程。恢复脚本文件时不重跑加载期的 Lua 块。相关实现和排查过程见[存档语义](vm-save-semantics.md)。

## 7. 日志

Lua 宿主调用使用 `PCallTraceback`，错误附带 Lua 栈。引擎日志经过 `OutputLog`，Mac 输出到 stderr，宿主也可安装 log sink。

帧循环与逐字渲染中的诊断要限频，避免每帧分配日志字符串。现有 `tag[trace]` 和脚本加载日志可用于检查执行顺序。

## 8. 测试规范

测试位于 `tests/*_regressions.cpp`，注册在 `tests/CMakeLists.txt`。资源夹具见 [tests/data](../tests/data/README.md)，脚本与包可在测试中生成。

| 修改部分 | 主要测试 |
|---|---|
| 剧情与调用栈 | `asb_runner_regressions`、`iet_regressions` |
| 写盘与恢复 | `save_regressions`、`checkpoint_regressions`、`runtime_regressions` |
| 封包流式 I/O 与视频解码 | `pf8_regressions`、`video_decoder_regressions` |
| 块纹理并行解码与 E-mote 网格 | `block_decode_regressions`、`emote_mesh_regressions` |
| 字形和图层索引 | `glyph_atlas_regressions`、`compositor_index_regressions`、`compositor_regressions` |
| `[callnative]` 与宿主桥接 | `host_bridge_regressions`、`mac_host_logic_regressions` |
| 流式音频与对象寿命 | `audio_stream_regressions`、`audio_ownership_regressions`、`apple_audio_regressions` |
| JNI 与窗口状态 | `android_jni_util_regressions`、`android_renderer_lifecycle_regressions` |

<a id="9-提交前验证清单全部通过才可交付"></a>

## 9. 本地验证

常规[回归命令](../CONTRIBUTING.md)不需要游戏数据。修改 GL 路径时，在有图形会话的 Mac 上运行 CGL 测试：

```sh
cmake -S . -B build-cgl -DARTC_BUILD_TESTS=ON -DARTC_TEST_CGL=ON -DARTC_BUILD_MAC_HOST=OFF
cmake --build build-cgl --target compositor_regressions --parallel 4
./build-cgl/tests/compositor_regressions
```

接着用 [Mac 播放器](macos.md)操作修改涉及的界面。剧情相关改动检查连续推进与读档后下一句；渲染检查对话、补间、转场、视频和 E-mote。

## 10. 对象与输入

E-mote 的 Lua 代理通过 userdata 与 live registry 跟踪对象，保留 `__gc` 和失效检查。块压缩纹理（BC7 / DXT1 / DXT3 / DXT5）在 `src/render/block_decode.{h,cpp}` 中对大纹理（`bw * bh >= 256 && bh >= 2`）按互不重叠块行并行解码：Apple 平台使用 libSystem GCD `dispatch_apply_f`，非 Apple 平台使用受控 `std::thread` 工作池（`artemis_deps` 与 `artemis_runtimeConfig.cmake.in` 统一导出 `Threads::Threads`）；工作线程不向外抛出未捕获异常，由调用线程按扫描线序确定性重抛或报告首个损坏 BC7 块，并保留 `*Serial` 参考入口与原有 4 参 ABI。E-mote 网格变形（`src/render/emote_mesh.{h,cpp}`、`emote_scene.{h,cpp}`）提供 `EmoteMeshScratch`、线程安全 `std::call_once` 拓扑索引/UV 缓存与 1D 可分离三次 Bernstein 基；`EmoteScene::Render` 跨帧复用草稿与图层向量容量，而 `const Evaluate` 仅使用栈局部草稿保持线程安全。表达式求值保留短路顺序与递归深度限制。Pluto 编解码器使用 longjmp，跨调用的 C++ 对象寿命需要特别留意。

`InputState` 的确认动作在鼠标释放沿、键盘按下沿触发。`EndFrame` 清除输入边沿，每个逻辑帧只执行一次。

## 11. 旧版设计记录

[第一轮优化](notes/optimization-tier1.md)记录标签分发、资源索引和字形缓存；[第二轮](notes/optimization-tier2.md)记录对象装配、音频供给和重绘；[第三轮](notes/optimization-tier3.md)记录测试与打包。旧测试数字和待办保留在各篇的日期记录中。

## 12. 引擎装配

`EngineContext` 持有 `PackManager / Audio / AudioChannels / Compositor / LuaEngine / AsbRunner`。宿主使用访问器，不再创建另一套模块对象。

- `Open`：读包和配置，创建音频与舞台对象。可在创建窗口前调用。
- `Start(true)`：在当前 GL 上下文中初始化图形和 Lua；无窗口程序用 `Start(false)`。
- `BootFramework(false)`：运行启动框架。CLI 的立即排空启动队列模式使用 `true`。
- `ResetSession`：删除 Lua 和 runner；要重新开始，再执行 `Start / BootFramework`。
- `Shutdown`：释放全部资源，之后可打开另一份数据。已开始图形会话时，在销毁 GL 上下文前调用。

`LuaEngine` 使用音频的非拥有指针。`[alldelete]` 停止声音并清逻辑声道，保留音频对象。

## 13. 音频线程

OpenSL 后端由 feed 线程解码，回调从 `PcmRing` 取数据并入队。ring 是单生产者、单消费者结构；预填在 voice 发布前完成。voice 用共享引用保证 feed 快照和回调期间对象存活，最后销毁 OpenSL 对象时等待回调退出。

源已结束且 ring 为空时停止入队；暂时缺数据时填静音并累计 underrun。

Apple 后端（[audio_apple.mm](../src/platform/apple/audio_apple.mm)）已采用与 OpenSL 对齐的 **RT-safe 无锁预解码架构**：

- 独立后台解码线程 `artc-audio-feed` 将 Vorbis 与 FFmpeg 影片音轨解码写入每声道私有的无锁 SPSC `PcmFeedBuffer`；空闲或暂停时在条件变量上无限期休眠（零空转唤醒）。
- CoreAudio 实时渲染回调 `OnRender` 仅从 `PcmFeedBuffer` 拉取已解码立体声 PCM、在 EOF/欠载时补静音、应用等功率声像与线性音量并推进单调展示时钟，严禁加锁、堆分配、系统调用或接触 `PcmStream`。
- 独立回收线程 `artc-audio-retire` 在持有 `voices` 互斥锁之外异步调用 `AudioOutputUnitStop` / `Dispose`，并等待 `in_render == 0` 后释放 `Voice`。
- macOS 使用 `kAudioUnitSubType_DefaultOutput` 自动跟随耳机/蓝牙设备切换；iOS 使用 `kAudioUnitSubType_RemoteIO`。

修改任一后端前先核对对应的回调、解码与销毁线程边界。

<a id="14-渲染热路径与重绘门控t2-2-落地模式"></a>

## 14. 渲染热路径与重绘门控

合成器复用 `draw_sorted_ / draw_textures_ / draw_glyph_runs_ / draw_mesh_vertices_` 等缓冲。索引和变换缓存减少同一帧内的重复查找：

- 图层插入、删除、清空或改名后调用 `InvalidateLayerIndex()`。
- 修改 `effect.emote_owner` 后调用 `InvalidateEmoteOwners()`。
- `TransformCache` 只在图层和属性不变的遍历范围内使用。
- 文字等待查询先跳过没有文字的层，再计算有效矩形。

改变画面的入口增加 `revision_`。宿主在 revision 改变或仍有动画、转场、逐字文字时绘制。新增画面来源也要接入 revision；视频已通过 `SetPixels / SetProps` 更新它。

静止帧跳过的是绘制和交换缓冲，逻辑帧里的 `Update / EndFrame` 仍执行。解码任务的上传也在重绘判断前处理。窗口恢复和会话重启后强制画一帧。

## 15. 帧节奏

Android 绘制帧用 `eglSwapInterval(1)` 限速。没有交换缓冲或 swap 未限速时保留空闲等待，避免静止场景忙循环。`Renderer::ApplySwapInterval` 在 surface 初建和重新附着时设置 interval。

macOS 宿主（`src/host/`，`*.mm` 启用 `-fobjc-arc` 编译并保留 MRC 兼容宏）拆分为职责清晰的模块：`mac_main.mm`（窗口/渲染循环/菜单栏/Finder 选择器）、`mac_dev_script.{h,cpp}`（CLI 参数与 `-psn_*` 过滤、重定位游戏目录持久化状态机、脚本自动化回放、60fps `VSyncFramePacer`、手柄键位状态归约与毫秒级截图落盘）、`mac_host_bridge.{h,mm}`（HTTP/IME/Dialog/窗口属性与 `iarsys64.dll` 桥接）和 `mac_gamepad.{h,mm}`（`GameController.framework` 热插拔）。交互模式下优先使用 `CADisplayLink`（`@available(macOS 14.0, *)`，旧系统回退 `CVDisplayLink` / `NSTimer`）并按 `VSyncFramePacer` 稳定步进 60fps，同时保留 `revision_` 静止帧跳过 `flushBuffer` 门控；当开启 `--frames` / `--exit-at-frame` / `ARTC_FIXED_CLOCK=1` / `ARTC_NO_PRESENT=1` 等自动化验收参数时，固定使用确定性 `NSTimer` 与既有退出契约。

当 `.app` 启动器因原游戏目录移动而传入 `--missing-game-dir` 时，`ResolveAndOpenGamePath` 先读取 `~/Library/Application Support/<SanitizedAppName>/game_dir.txt`（可通过 `ARTC_GAME_DIR_PREF_PATH` 覆盖，按 `--app-name` > `ARTC_APP_NAME` > `"Artemis"` 确定应用名）；若记录路径存在且 `Engine::Open` 成功则静默启动，否则弹出提示与 `NSOpenPanel`，并在成功打开新目录后通过 `WritePersistedGameDirAtomic`（`O_CREAT|O_EXCL` 临时文件 + `fsync` + `rename`，权限 `0600`）原子更新记录。

暂停时停止游戏时钟并丢弃物理输入；macOS 窗口失焦（`windowDidResignKey`）会同时释放键盘修饰键与手柄按键/快进状态。恢复后先处理已请求的 reset，否则取消暂停前的拖拽，再接收新输入。

<a id="16-嵌入宿主与官方-android-产物"></a>

## 16. 嵌入宿主与 Android

构建选项、生命周期和例子见[嵌入指南](embedding.md)。核心库的依赖通过 CMake target 传给宿主，桌面 OpenGL 与 GLES 使用各自的头和 shader 适配。

Android 保留 `libartemis.so`、NativeActivity 入口、JNI 方法以及 C/C++ 音频钩子。下游加载器可把文件命名为 `libartemis-clean.so`，引擎目标仍保持原名。

窗口替换复用 EGL context，暂时绑定 parking pbuffer，保留会话。真正的 context loss 会暂停渲染；显式 reset 则重新启动会话。接口签名、导出和设备操作分别检查。

## 17. `[callnative]` 模块化注册表与部署目标

`LuaEngine` 提供大小写不敏感、路径剥离与 `.dll` 后缀归一化的 `[callnative]` 注册表：`RegisterNativeModule(dll_name, handler)` / `UnregisterNativeModule` / `HasNativeModule`（同时保留旧版 `SetNativeCallHandler` 作为兜底）。内置 `iarsys64.dll`（及 `iarsys32.dll` / `iarsys.dll`）窗口工具包适配器位于 `src/script/native_modules.{h,cpp}`，由桌面宿主通过 `RegisterBuiltinIarsysModule` 安装；未注册的未知 DLL 返回 `""` 并按归一化模块名记录一次 `WARN` 诊断告警。

顶层 `CMakeLists.txt`（独立 Darwin 构建且调用方未显式设置时）和 `tools/build-macos.sh --deployment-target` 默认锁定 `CMAKE_OSX_DEPLOYMENT_TARGET=12.0`；`tools/artemis-pack-macos.py` 提供两类重定位能力：

- `--bundle-standalone <stage-dir>`（由 `.github/workflows/release.yml` 配合 `tools/build-minimal-ffmpeg-macos.sh` 与 `tools/build-macos.sh --ffmpeg-prefix` 调用）：发行流水线先从官方源码校验编译仅含 Artemis 视听解码器且锁定 `-mmacosx-version-min=12.0` 的纯 LGPLv2.1+ FFmpeg（5 个 `.dylib`，零外部 Homebrew 依赖），再递归收集 `$STAGE/bin/*` 的传递非系统 `.dylib` 至 `$STAGE/lib/`，将 `lib/*.dylib` 的 `LC_ID_DYLIB` 与互依赖重写为 `@loader_path/<name>`、`bin/*` 依赖重写为 `@executable_path/../lib/<dep>`、删除所有 `/opt/homebrew` / `/usr/local` 及失效 `LC_RPATH`，经 `otool -L` 与 `otool -l` 全量断言零残留及 `minos <= deployment_target`，并对 `lib/*.dylib` 和 `bin/*` 执行由内而外的 `codesign --force --sign -` 与 `codesign --verify --strict`。
- `.app` 打包在解析 `artemis-mac` 及全部 `Contents/Frameworks/*.dylib` 的 `otool -l`（`LC_BUILD_VERSION` `minos` / `LC_VERSION_MIN_MACOSX` `version`）自动写入 `Info.plist` `LSMinimumSystemVersion`（不低于 `11.0`）的基础上，增加了轻量模式防悬空保护（`binary_has_relative_dylib_deps`）：若输入二进制已引用 `@executable_path/...`、`@loader_path/...` 或带相对 `LC_RPATH` 的 `@rpath/...` 非系统库（如解压后的独立发行归档 `bin/artemis-mac`），即使未传 `--bundle-libs` 也会自动启用 `Contents/Frameworks/` 打包与重定位。
