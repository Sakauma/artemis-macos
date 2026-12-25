# 引擎维护笔记

这里记录修改核心代码时容易遗漏的约定。构建和测试命令从仓库根目录运行。

## 1. 修改依据

游戏行为以《HENPRI》的实际运行表现为准。修改解释器或渲染结果时，先保留一个能重现问题的场景，再补回归测试。实现依据是文件格式、接口和可观察的行为，引用外部代码时保留来源和许可。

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

`ARTC_HAS_GLES` 选择真实图形实现。合成器同时有无 GL 的 stub 实现，修改公开接口时两处一起更新。`GlCaps`（`src/render/gl_caps.{h,cpp}`）在 `Compositor::InitGl()` 中查询当前上下文能力：macOS 桌面端为 OpenGL 4.1 Core（GLSL 410 core），Android GLES3 为 GLSL 300 es，GLES2 回退 GLSL 100。`QuadVertexStream`（`src/render/quad_vertex_stream.{h,cpp}`）在 Core Profile 下统一提供 VAO + 动态流式 VBO，同时保留 GLES2 路径，供 `Compositor` 与 `LayerShaders` 复用。

`STB_TRUETYPE_IMPLEMENTATION` 只在 `glyph_atlas.cpp` 定义；`STB_IMAGE_IMPLEMENTATION` 只在 `compositor.cpp` 定义（ARM64 下默认打开 `STBI_NEON`）。`stb_*.h` 放在 `third_party/stb/`，连同 `src/host/` 和编译器内部头 `src/render/hlsl_ast.h` 都不在 `cmake --install` 时导出。

`GlyphAtlas` 按 glyph、字号、描边和颜色缓存，最多懒分配 16 页（`GL_RGBA`）。`Compositor::SetText` 会传入当前活跃文字层占用的页面掩码；页满时优先回收最久未用的非活跃页并单页重传，只有全部页面都被占用时才触发 `Invalidate()` 全量重建。换字体与 `ReleaseGl` 都会清空图集。文字层共享图集纹理，判断是否有内容时需同时检查纹理与 glyph 列表。

GL 模式下 `Compositor::image_cache_` 缓存引用计数的 GPU 纹理句柄（`shared_tex_refs_`）和 32×32 `AlphaGrid`，上传后释放 CPU 端像素缓冲。凡是替换或删除图层纹理的路径都必须走 `ReleaseLayerTexture`；`SetPixels` 原地更新纹理前要先检查 `!IsSharedTexture(l.texture)`，避免改动缓存里的共享纹理。`ResetScene` 保留 `image_cache_`，`ReleaseGl` 统一释放。

视频优先走 GPU YUV420P 路径：`VideoDecoder::ExportStagedYuv420p` 直接暴露解码帧的 `Y/U/V` 平面（及伴生 `*_m.ogv` 的亮度遮罩平面），由 `Compositor::SetYuvPixels` 上传至 `kYuvFs` 片段着色器完成色彩转换与遮罩合成。Core Profile / GLES3 下单通道平面使用 `GL_R8`/`GL_RED`（着色器按 `.r` 采样），GLES2 自动回退 `GL_LUMINANCE`。当其他图层的自定义着色器（如 `textureUser`）跨层采样某个 YUV 视频层时，合成器才按需将其渲染到辅助 FBO 生成 RGBA 纹理；常规播放不分配额外 FBO。非 YUV420P 格式或无 GL 环境自动回退到 `ConvertStaged() + SetPixels()`。

自定义图层着色器管线不使用 `std::regex`：

- `src/render/shader_compat.h` 用词法与块级作用域扫描按 `GlCaps` 将内置与游戏 GLSL 100 升级到 GLSL 410 core / GLSL 300 es（已有 `#version 410` / `#version 300 es` 的着色器直接透传）。
- `src/render/hlsl_preprocess.{h,cpp}` 负责 CP932 注释安全剥离、`#define`/`#if`/`#include` 预处理；`hlsl_{lexer,parser,codegen,glsl}.cpp` 将 D3D9 SM2/3 与 DX11 SM4/5 顶点/片段着色器编译为后端无关的 `EffectProgramIR`（`src/render/shader_ir.h`）。
- `LayerShaders` 在 `caps.has_ubo` 时用 `std140` UBO（`glBindBufferBase`）传参，GLES2 回退展平 uniform；按 `SamplerDesc` 缓存 `glGenSamplers` 采样器对象并在绘制后解绑；用 `artc_sv_pos_scale` 将 `SV_Position` 校准为左上角逻辑舞台坐标；按 `uses_back` 懒分配 `back`/`capture` FBO，不读 `textureBack` 的效果跳过帧回读；多 pass `technique11` 复用 `raw` ↔ `fore` 乒乓缓冲，MRT 最多支持 4 个目标。
- `Compositor::LoadShader` 先检查 `ARTC_SHADER_OVERRIDE_DIR`（如 `--transpile-dxbc` 写入的 `Contents/Resources/shaders/`），再经 `PackManager` 探测原路径、`dx11/` 变体和 `.hlsl`/`.glsl` 回退，并将 `PackManager` 接进 `#include` 解析。

## 5. 资源包与流式读取

`Pf8Reader::Open` 建立归一化索引，同名记录取首条；UTF-8 路径未命中时再尝试 CP932。包之间由补丁链决定覆盖顺序。Reader 持有文件描述符并按偏移调 `pread`，不复制对象；PF8 的 XOR 相位从单个文件数据的起始偏移起算，分段读取也沿用同一相位。

`PackManager` 的范围流接口（`OpenStream`、`FileSize`、`ReadRange`、`ReadRangeInto`）与 `Read()` 保持相同优先级：本地散文件 > 高编号补丁 > 基础包 > `FileProvider`。`PackManager::Stream` 通过引用计数的 `SharedFd` 共享封包描述符（散文件则持有独立 fd），在 `PackManager` 重开或析构后仍可安全读取。视频播放通过 `OpenPackVideoSource` 接进 FFmpeg `AVIOContext`，避免把上百兆的影片整包读进内存。

## 6. 存档

文件经 `save_storage.cpp` 写入：排他创建临时文件、完整写入、`fsync`，最后 rename。失败时保留旧文件。

新档是 BOWS，根字段 200 内嵌 ARCV v2 检查点。读档时先恢复执行位置和调用栈，清除瞬时 wait，再运行游戏的 `onLoad`；它负责重新建立等待与演出流程。恢复脚本文件时不重跑加载期的 Lua 块。相关实现和排查过程见[存档语义](vm-save-semantics.md)。

## 7. 日志

Lua 宿主调用使用 `PCallTraceback`，错误附带 Lua 栈。引擎日志经过 `OutputLog`，Mac 输出到 stderr，宿主也可安装 log sink。

帧循环与逐字渲染中的诊断要限频，避免每帧分配日志字符串。现有 `tag[trace]` 和脚本加载日志可用于检查执行顺序。

## 8. 测试规范

测试位于 `tests/*_regressions.cpp`，注册在 `tests/CMakeLists.txt`。资源夹具见 [tests/data](../tests/data/README.md)，脚本与包可在测试中生成。

| 修改部分 | 主要测试 |
| --- | --- |
| 剧情与调用栈 | `asb_runner_regressions`、`iet_regressions` |
| 写盘与恢复 | `save_regressions`、`checkpoint_regressions`、`runtime_regressions` |
| 封包流式 I/O 与视频解码 | `pf8_regressions`、`video_decoder_regressions` |
| 块纹理解码与 E-mote 网格 | `block_decode_regressions`、`emote_mesh_regressions` |
| 字形和图层合成 | `glyph_atlas_regressions`、`compositor_index_regressions`、`compositor_regressions` |
| 着色器编译与后端适配 | `hlsl_glsl_regressions`、`shader_backend_desktop`、`shader_backend_gles` |
| `[callnative]` 与宿主逻辑 | `host_bridge_regressions`、`mac_host_logic_regressions` |
| 音频流与对象寿命 | `audio_stream_regressions`、`audio_ownership_regressions`、`apple_audio_regressions` |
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

## 10. 对象、纹理解码与输入

E-mote 的 Lua 代理通过 userdata 与 live registry 跟踪对象，保留 `__gc` 和失效检查。大尺寸 BC7 / DXT1 / DXT3 / DXT5 纹理在 `block_decode.cpp` 中按块行并行解码（Apple 端用 GCD `dispatch_apply_f`，其他平台用 `std::thread`），工作线程内捕获错误并按扫描线顺序报告，保持输出确定性。E-mote 网格变形在 `EmoteScene::Render` 中跨帧复用 `EmoteMeshScratch` 缓冲，而 `const Evaluate` 使用栈上临时缓冲以保证并发安全。

表达式求值保留短路顺序与递归深度限制。Pluto 编解码器内部使用 `longjmp`，跨调用栈的 C++ 对象寿命需要留意。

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

OpenSL 与 Apple CoreAudio（[audio_apple.mm](../src/platform/apple/audio_apple.mm)）都采用后台解码线程 + 无锁环形缓冲的结构：

- 后台线程负责解码 Vorbis 与影片音轨并填入单生产者/单消费者缓冲，空闲时在条件变量上休眠。
- 实时音频回调只从缓冲读取已解码的 PCM、处理音量与声像并在欠载时补静音，不加锁、不分配内存，也不直接碰 `PcmStream`。
- Apple 后端由独立的回收线程在锁外停止并销毁 `AudioUnit`，等待正在执行的渲染回调退出后再释放 `Voice`。

修改任一后端前先核对回调线程、解码线程与销毁路径的边界。

<a id="14-渲染热路径与重绘门控t2-2-落地模式"></a>

## 14. 渲染热路径与重绘门控

合成器复用 `draw_sorted_ / draw_textures_ / draw_glyph_runs_ / draw_mesh_vertices_` 等缓冲。索引和变换缓存减少同一帧内的重复查找：

- 图层插入、删除、清空或改名后调用 `InvalidateLayerIndex()`。
- 修改 `effect.emote_owner` 后调用 `InvalidateEmoteOwners()`。
- `TransformCache` 只在图层和属性不变的遍历范围内使用。
- 文字等待查询先跳过没有文字的层，再计算有效矩形。

改变画面的入口增加 `revision_`。宿主在 revision 改变或仍有动画、转场、逐字文字时绘制。新增画面来源也要接入 revision；视频已通过 `SetPixels` / `SetYuvPixels` / `SetProps` 更新它。

静止帧跳过的是绘制和交换缓冲，逻辑帧里的 `Update / EndFrame` 仍执行。解码任务的上传也在重绘判断前处理。窗口恢复和会话重启后强制画一帧。

## 15. 帧节奏与 macOS 宿主

Android 绘制帧用 `eglSwapInterval(1)` 限速；没有交换缓冲或 swap 未限速时保留空闲等待，避免静止场景忙循环。

macOS 宿主位于 `src/host/`（`*.mm` 开启 `-fobjc-arc` 编译）：`mac_main.mm` 创建 OpenGL 4.1 Core 上下文（`NSOpenGLProfileVersion4_1Core`），用 `MacHostState` 集中管理窗口、主循环与引擎状态；`mac_dev_script.cpp` 处理命令行参数、自动化脚本回放与截图落盘，`mac_host_bridge.mm` 负责弹窗、输入法、HTTP 与 `iarsys64.dll` 窗口桥接，`mac_gamepad.mm` 接入 `GameController` 手柄。退出前由 `ShutdownMacHostBridge()` 在自动释放池内清理隐藏的输入法辅助窗口。

交互运行时优先使用 `CADisplayLink`（macOS 14 以下回退 `CVDisplayLink` / `NSTimer`），通过 `VSyncFramePacer` 在 60Hz 与 120Hz 屏幕上都稳定按 60fps 推进，并保留静止帧跳过 `flushBuffer`。开启 `--frames`、`ARTC_FIXED_CLOCK=1` 等自动化参数时固定走 `NSTimer`。

当 `.app` 启动器因原游戏目录移动而传入 `--missing-game-dir` 时，`ResolveAndOpenGamePath` 先查 `~/Library/Application Support/<AppName>/game_dir.txt`；记录有效就直接打开，否则弹窗让用户重选目录并原子更新该文件。

暂停时停止游戏时钟并丢弃输入；窗口失焦时一并释放修饰键与手柄快进状态。

<a id="16-嵌入宿主与官方-android-产物"></a>

## 16. 嵌入宿主与 Android

构建选项、生命周期和例子见[嵌入指南](embedding.md)。核心库的依赖通过 CMake target 传给宿主，桌面 OpenGL 与 GLES 使用各自的头和 shader 适配。

Android 保留 `libartemis.so`、NativeActivity 入口、JNI 方法以及 C/C++ 音频钩子。窗口替换复用 EGL context，暂时绑定 parking pbuffer 以保留会话；真正的 context loss 会暂停渲染，显式 reset 则重新启动会话。

## 17. `[callnative]` 注册表与打包重定位

`LuaEngine` 按不区分大小写、去掉路径和 `.dll` 后缀后的模块名管理 `[callnative]` 处理器（`RegisterNativeModule` / `UnregisterNativeModule`）。桌面宿主默认通过 `RegisterBuiltinIarsysModule` 注册 `iarsys64.dll` 窗口接口；遇到未注册的 DLL 时返回空串并打印一次 `WARN`。

Darwin 独立构建默认锁定 `CMAKE_OSX_DEPLOYMENT_TARGET=12.0`，可通过 `ARTC_FFMPEG_ROOT`（或 `build-macos.sh --ffmpeg-prefix`）指定由 `tools/build-minimal-ffmpeg-macos.sh` 编译的精简 LGPL FFmpeg 前缀。`tools/artemis-pack-macos.py` 支持两类动态库收敛：

- `--bundle-standalone <stage-dir>`：供发行流水线使用，把 `bin/*` 依赖的非系统 `.dylib` 收集到 `lib/`，重写为 `@loader_path` / `@executable_path/../lib/` 相对路径，清除本机 rpath 并重签名。
- `.app` 打包：自动根据二进制和 `Contents/Frameworks/*.dylib` 的 Mach-O 头计算 `LSMinimumSystemVersion`；若输入二进制本身已绑定相对路径动态库（如独立发行包中的 `bin/artemis-mac`），未传 `--bundle-libs` 时也会自动将动态库打入 `Contents/Frameworks/`。传入 `--transpile-dxbc` 时（依赖本机 `vkd3d-shader`），只读扫描封包链与散文件中的预编译 DXBC（跳过已有源码回退者），离线转译至 `Contents/Resources/shaders/`，并由启动脚本自动导出 `ARTC_SHADER_OVERRIDE_DIR`，不改动原 `.pfs`。
