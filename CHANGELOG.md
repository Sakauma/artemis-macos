# 更新记录

## 未发布 — macOS 运行时 v3 性能优化、独立便携发行包与重定位持久化

### 独立便携发行归档与 `.app` 打包防悬空保护
- 新增 `tools/build-minimal-ffmpeg-macos.sh`（并在 `CMakeLists.txt` 支持 `ARTC_FFMPEG_ROOT`、`tools/build-macos.sh` 支持 `--ffmpeg-prefix`）：源码校验构建仅含 Artemis 视听解码器的纯 LGPLv2.1+ Apple Silicon FFmpeg 7.1.1（仅 5 个动态库、零 Homebrew 传递第三方依赖，严格锁定 `-mmacosx-version-min=12.0`），在 `.github/workflows/release.yml` 中配合 `actions/cache@v5` 缓存并校验归档内全部 Mach-O 的 `minos <= deployment_target`；同时将 `.github/workflows/{ci,release}.yml` 全部升级至 Node 24 Action（`actions/checkout@v5`、`actions/upload-artifact@v6`）。
- `tools/artemis-pack-macos.py` 新增 `--bundle-standalone <stage-dir>` 子命令并接入 `.github/workflows/release.yml`：自动递归收集 `$STAGE/bin/artemis-mac` 与 `$STAGE/bin/artc` 的全部传递非系统 `.dylib`（FFmpeg 等）至 `$STAGE/lib/`，将 `lib/*.dylib` 的 `LC_ID_DYLIB` 与互依赖重写为 `@loader_path/<name>`、`bin/*` 依赖重写为 `@executable_path/../lib/<dep>`、清除所有 `/opt/homebrew` / `/usr/local` 及失效 `LC_RPATH`，通过 `otool -L` / `otool -l` 断言归档内全部 Mach-O 零残留，并由内而外执行 `codesign --force --sign -` 与 `codesign --verify --strict`。
- `tools/artemis-pack-macos.py` 新增轻量模式防悬空保护（`binary_has_relative_dylib_deps`）：当输入二进制（包括从解压后的独立发行归档自动发现的 `bin/artemis-mac`）已依赖 `@executable_path/...`、`@loader_path/...` 或带相对 `LC_RPATH` 的 `@rpath/...` 非系统 dylib 时，即使未传 `--bundle-libs` 也会自动启用 `Contents/Frameworks/` 打包重定位并同步刷新 `LSMinimumSystemVersion`，杜绝生成指向不存在 `Contents/lib/` 的损坏 `.app`；在 `tools/test_artemis_packager.py` 补齐合成 macOS 与跨平台单元测试。

### 重定位游戏目录持久化（`src/host/`）
- 在 `src/host/mac_dev_script.{h,cpp}` 与 `src/host/mac_main.mm` 中新增原子持久化记录 `~/Library/Application Support/<SanitizedAppName>/game_dir.txt`（支持 `ARTC_GAME_DIR_PREF_PATH` 环境变量覆盖，遵循 `save_storage.cpp` 的 `O_CREAT|O_EXCL` 临时文件 + `fsync` + `rename`、`0600` 原子写入规范）与共享状态机 `ResolveAndOpenGamePath`。
- 当 `.app` 启动器因原游戏目录移动而传入 `--missing-game-dir` 时，优先读取 `game_dir.txt` 并在路径存在且 `Engine::Open` 成功时静默启动（避免每次双击重复弹窗）；若记录不存在、路径失效或打开失败，则弹出原生提示与 `NSOpenPanel`，选择有效目录并成功打开后原子更新 `game_dir.txt`；在 `tests/mac_host_logic_regressions.cpp` 补齐完整状态机回归测试。
- 为 macOS 宿主（`src/host/*.mm`）启用 Objective-C++ ARC（`-fobjc-arc`），使用 `__weak` 消除 `CVDisplayLink` 回调循环引用并在退出前显式清理宿主输入面板。

### 渲染、字形图集、E-mote 与视频解码性能优化
- **ARM64 NEON 图像解码（`STBI_NEON`）**：在 `src/render/compositor.cpp` 两处 `#define STB_IMAGE_IMPLEMENTATION`（GL 与无 GL stub）前为 ARM64/NEON 目标自动启用 `STBI_NEON`（支持 `STBI_NO_SIMD` 显式关闭），启用 `stb_image` NEON SIMD IDCT / YCbCr / 重采样路径。
- **`GlyphAtlas` 逐比特精确快速描边与安全单页 LRU 淘汰**：用精确整数半弦与 1D 水平最大值链式滑窗实现的 `ComputeDiskBorder` 替代原嵌套圆盘描边循环（输出与原实现逐字节完全一致），并复用成员草稿缓冲消除未命中时的临时堆分配；图集扩展为最多 16 页懒分配池（支持 `Lookup(..., pinned_pages_mask)` / `PageBit` / `TouchPage`），`Compositor::SetText` 固定活跃图层与当前排版占用的页面，溢出时仅回收最冷未固定页并单页上传，全部固定时保留 `WasReset()` 全量重建兜底；新增合成 TrueType 字体全量 bit-exact 与 LRU 回归测试。
- **BC7/DXT 并行块解码与零堆分配 E-mote 网格变形**：`Decode{Bc7,Dxt5,Dxt3,Dxt1}Blocks` 在大纹理（`bw * bh >= 256 && bh >= 2`）下按互不重叠块行并行解码（Apple 平台采用 libSystem GCD `dispatch_apply_f`，非 Apple 平台采用受控 `std::thread` 工作池并在 `CMakeLists.txt` / `cmake/artemis_runtimeConfig.cmake.in` 导出 `Threads::Threads`），杜绝跨线程未捕获异常并保证扫描线序确定性报错与逐比特一致输出；`EmoteMesh` / `EmoteScene::Render` 新增 `EmoteMeshScratch`、线程安全 `std::call_once` 拓扑/UV 缓存、1D 可分离三次 Bernstein 基与帧间图层容量复用（`const Evaluate` 保持无共享可变状态），补齐并发与 TSan 回归测试。
- **`Compositor::image_cache_` 引用计数 GPU 纹理去重**：GL 模式下 `image_cache_` 改为持有引用计数 GL 纹理句柄（`shared_tex_refs_`）与 32×32 `AlphaGrid`（约 1 KB/图），上传 GPU 后立即释放未压缩 CPU RGBA 缓冲；全量审计 `glDeleteTextures` 与 `SetPixels` 写时隔离（不原地修改共享缓存纹理），`ResetScene` 保留缓存、`ReleaseGl` 统一释放，并补齐真实 CGL 与 ASan/UBSan 回归测试。
- **GPU YUV420P 与 `*_m.ogv` 透明遮罩视频着色器快路径**：`VideoDecoder::ExportStagedYuv420p` 零拷贝导出 planar `Y/U/V`（及伴生 `mask_y` 亮度遮罩）与 BT.601/BT.709、Limited/Full 色彩元数据；`Compositor::SetYuvPixels` 使用兼容 Desktop GL 1.20 与 GLES2 1.00（`shader_compat.h`）的 `kYuvFs` 片段着色器在 GPU 端直接完成颜色矩阵转换与遮罩合成（支持非对齐行跨度与奇数尺寸），并在自定义着色器（如 `textureUser`）跨层引用视频层时按需惰性解析为完整 RGBA 纹理（常规播放保持零额外 FBO 开销）；`VideoPlayer` 在非 YUV420P 或无 GL 环境下无缝回退 `ConvertStaged() + SetPixels()`；补齐真实 CGL 与解码器回归测试。

---

## 未发布 — macOS 运行时 v2 体验、流式视频 I/O、工程边界与 CI 升级

### 构建部署目标与 `.app` 打包校验
- 在顶层 `CMakeLists.txt`（独立 Darwin 构建且未显式指定时）与 `tools/build-macos.sh`（新增 `--deployment-target VER`，默认 `12.0`）中统一锁定 `CMAKE_OSX_DEPLOYMENT_TARGET`。
- `tools/artemis-pack-macos.py` 新增 Mach-O 版本解析（`otool -l` 的 `LC_BUILD_VERSION` `minos` / `LC_VERSION_MIN_MACOSX` `version`），自动将 `Info.plist` 的 `LSMinimumSystemVersion` 设为 `artemis-mac` 及全部内嵌 `Contents/Frameworks/*.dylib` 中的最高最低版本（不低于 `11.0`），并在计划与打包日志中输出；补齐合成单元测试。
- 更新 `.app` 生成的 `Contents/MacOS/run` 启动器：当游戏目录丢失时除输出 stderr 外，在非无头交互环境下自动交由 `artemis-mac --missing-game-dir` 弹出原生提示并引导重新定位（二进制缺失时回退 `osascript` 提示），避免 Finder 双击静默退出。

### macOS 宿主模块化、开箱交互、手柄与 VSync 帧调度（`src/host/`）
- 将近 2000 行的 `src/host/mac_main.mm` 拆分为 `mac_main.mm`、`mac_dev_script.{h,cpp}`、`mac_host_bridge.{h,mm}`、`mac_gamepad.{h,mm}` 四个清晰模块，新增跨平台纯合成测试 `mac_host_logic_regressions`。
- **Finder 无参启动与路径兜底**：交互模式下无参启动 `artemis-mac`（自动过滤 Finder `-psn_*`，不影响 `--help` 或非交互 CLI 错误码契约）弹出原生 `NSOpenPanel` 选择游戏目录或 `.pfs` 文件；打开失败时提供重新选择弹窗。
- **原生手柄热插拔（`GameController.framework`）**：支持 Xbox / PlayStation / Switch Pro / MFi 等主流手柄连接与断开事件，映射南键确认（`13`）、东键返回（`2`）、R2/RB 按住快进（`17`）、L1 回想（`136`）、L2（`137`）、北/西/Menu 快捷键以及带死区滞回的十字键/左摇杆方向键（`37..40`），窗口失焦自动释放全部按键与快进状态。
- **标准菜单栏与友好截图目录**：App 菜单补齐 `Hide (⌘H)` / `Hide Others (⌥⌘H)` / `Show All`；新增 `Window` 菜单（`Minimize ⌘M`、`Zoom`、“在 Finder 中打开存档目录”、“在 Finder 中打开截图目录”）；`⌘⇧S` 截图改用毫秒级时间戳 + `O_EXCL` 防冲突序号，默认保存至 `~/Library/Application Support/<AppName>/Screenshots/`（支持 `ARTC_SCREENSHOT_DIR` 覆盖）。
- **VSync 帧调度**：交互渲染模式优先启用 `CADisplayLink`（`@available(macOS 14.0, *)`，旧系统平滑回退 `CVDisplayLink` / `NSTimer`）并配合 `VSyncFramePacer` 在 60Hz / 120Hz ProMotion / 144Hz 屏幕下稳定按 60fps 步进，保持 `revision_` 静止帧跳过 `flushBuffer` 省电门控；自动化验收模式严格保持确定性 `NSTimer` 计时与退出行为。

### 封包流式视频 I/O 与遮罩合成热路径优化
- `Pf8Reader` 新增零分配 `ReadRangeInto`、`DuplicateFd` 与引用计数 `SharedFd`；`PackManager` 新增线程安全的 `OpenStream`、`FileSize`、`ReadRange`、`ReadRangeInto`（优先级与 `Read` 100% 对齐，流对象共享封包描述符或持有独立散文件描述符，支持并发 `pread` 与跨块 PF8 XOR 相位解密）。
- `VideoDecoder` / `VideoPlayer` 新增流式 `DataSource` 重载与 `OpenPackVideoSource`，通过 64 KiB FFmpeg `AVIOContext` 流式播放大体积正片与 `*_m.ogv` 透明遮罩影片（零整文件百兆缓冲分配），同时 100% 保留原有 `Open(Bytes, Bytes)` 内存重载；补齐散文件覆写、补丁覆写与 PF8 跨块 seek 合成回归测试。
- 优化 `ConvertFrame` 遮罩 alpha 合并热路径：缓存 `SwsContext` 规格、消除多余缓冲重分配，连续行跨度下走扁平路径（ARM64 NEON `vld4q_u8`/`vst4q_u8` 向量化 + 4 像素展开标量回退），与标量输出逐比特一致。

### 工程边界、`[callnative]` 注册表、CI 与文档
- 将 `src/render/stb_image.h` 与 `src/render/stb_truetype.h` 归位至 `third_party/stb/`，同步 `THIRD_PARTY_NOTICES.md`，并净化 `CMakeLists.txt` 的 `install()` 规则（不再导出 `stb_*.h` 或私有 `src/host/` 头文件）。
- 重构 `[callnative]` 为模块化处理器注册表（`LuaEngine::RegisterNativeModule` / `UnregisterNativeModule` / `HasNativeModule`，大小写不敏感归一化），提供内置 `iarsys64.dll` 窗口适配器（`RegisterBuiltinIarsysModule`），对未知 DLL 记录一次性 `WARN` 诊断告警并补充单元测试。
- `.github/workflows/ci.yml` 新增 `asan+ubsan (macos)` 任务（覆盖 `apple_audio_regressions`、`video_decoder_regressions` 等）与安装头文件净化检查；新增仅在 `v*` tag 或手动触发的 `.github/workflows/release.yml`（构建不含任何游戏资产的 arm64 工具包归档）。
- 同步更新 `docs/engine-maintenance.md`（修正 `audio_apple.mm` RT-safe 无锁预解码线程模型描述）、`docs/macos.md`、`README.md` 与 `CHANGELOG.md`。

---

## 2026-12-10 — 通用 Artemis Engine macOS 运行时与移植工具包升级

### 通用 macOS 移植工具链

- 新增 **`tools/build-macos.sh`** 作为通用 Apple Silicon 构建入口（默认输出 `build-macos/artemis-mac`，支持有/无 `pkg-config` 自动发现 Homebrew FFmpeg 及可选 `--with-cli`）；`tools/build-henpri-macos.sh` 重构为向后兼容包装脚本。
- 新增 **`tools/artemis_doctor.py`** 离线兼容性扫描器：纯 Python 3 扫描 PF6/PF8/散文件目录、`system.ini`、脚本 `e:tag` 覆盖率、HLSL 着色器、E-mote 资产、音视频与 `*_m.ogv` 伴生透明影片及第三方 `.dll`，输出可读摘要及 `--json` / `--markdown` 报告。
- 新增 **`tools/artemis-pack-macos.py`** 与 **`tools/pe_icon.py`** 一键 `.app` 打包器：自动解析封包与 `system.ini` 标题、纯 Python 从 Windows `.exe`/`.ico` 提取 `RT_GROUP_ICON` 生成高清 `AppIcon.icns`、生成 Retina `Info.plist` 与可迁移启动脚本，支持轻量模式、独立便携 `--bundle-libs`（递归打包并重写全部非系统 dylib 与重新签名）及 `--install-applications`。
- 通用化 **`tools/artemis_save_converter.py`**（保留 `tools/henpri_save_converter.py` 向后兼容包装）：支持任意 Artemis 作品的 Windows ↔ macOS `BOWX`/`BOWG`/`BOWS` 双向无损存档同步、Pluto 2.x 校验、PNG RGBA→RGB 缩略图转换及自定义存档命名参数。
- 新增纯合成 Python 回归测试（`test_artemis_doctor.py`、`test_artemis_packager.py`、`test_save_converter.py`）并接入 CTest 与跨平台 CI。

### 引擎通用性与原生 Windows 100% 对齐（《HENPRI》实测基线 `4f4bd60`）

- **封包与启动通用化**：
  - `PackManager` 扩展非连续补丁扫描至 `.000–.999`，对齐 Windows 散文件优先于封包的加载顺序，并新增 `OpenLooseDir` 支持纯散文件目录（无 `.pfs`、含 `system.ini`）。
  - `EngineContext::ResolvePack` 改进多 `.pfs` 优先级：`root.pfs` → `<目录名>.pfs`（不区分大小写）→ 含 `system.ini` 的 `.pfs` → 字母序。
  - 修复 `StageInt` 在 Windows 配置下优先读取 `[WINDOWS]`（直接以 `1600×900` 启动未修改 Windows v1.0.2 原版），支持 `system.ini` `BOOT`、`SAVEPATH`、`FIXED_ASPECT_RATIO` 与 UTF-8/CP932 `TITLE` 解析。
  - `artemis-mac` 新增 `--app-name` 参数，初始窗口标题按 `--app-name` → `ARTC_APP_NAME` → `system.ini TITLE` → 目录名回落。
- **渲染、Retina 超采样与文字排版**：
  - 默认开启 Retina 自动超采样（`1.60x–1.80x`），修复高分屏下 `[trans]`/`[uitrans]` 截屏与嵌套 `blur`/`tone` 滤镜 1/4 缩放缺陷。
  - 对齐 `HENPRI.exe` 图层 ID 排序（数字层低于字母前缀遮罩）、`[trans type=0]`/`time<=0` 即时提交、`Compositor::ResetScene` 读档防闪烁及同层并行解码重载。
  - 完整支持多字体缓存、内联 `[font]`/`exfont` 富文本样式（字号/斜体/颜色）、默认文字阴影、负 `spacebottom`、`rubyoutline`/`rubyface`、规则转场线性渐变与 HLSL 输出夹紧/NaN 防护。
  - 合成器热路径优化（O(1) 图层索引、绘制序缓存、FBO 池化），在 M4 上将静态阅读 CPU 占用降低 19%–30%（默认 `1.80x` Retina 阅读整机 SoC 仅约 `0.38–0.41 W`，+30–67 mW）。
- **音视频与实时安全**：
  - Apple CoreAudio AudioUnit 与 OpenSL ES 音频路径重构为实时线程安全（RT-safe）无锁渲染，修复 `-3 dB` 居中声像衰减并修复 `[allsoundstop]` 逻辑声道残留。
  - 视频解码新增伴生透明遮罩 `*_m.ogv` 合成与追帧跳帧优化（1600×900 WMV3+WMAPro OP 影片 Energy Impact 降低 `-19.4%`）。
- **脚本、输入与宿主桥接**：
  - 修复 `[skip allow=1]` 误开启跳过模式导致影片被静音跳过的问题，补齐 `get_message_layer_height`、`file_crc`、`get_exe_parameter`、`get_font`、`e:convertEncoding` 与 `getScriptStack().reservedCommands`。
  - AppKit 宿主补齐 `-flagsChanged:` 修饰键（Ctrl 快进、Shift、Alt+Enter）、滚轮键码 `136`/`137`（`HUP`/`HDW`）、F12 透传与 `iarsys64.dll` 窗口缩放 `callnative` 桥接。
- **存档与 Pluto 编解码加固**：
  - 对齐 Windows `BOWS` FIFO 子对象布局，隔离 `system.dat` 与槽位变量库防止跨库污染，加固畸形 Pluto/存档边界检查。

### 文档升级

- 重写双语（中/英）[README.md](README.md)，新增[通用 Artemis 移植指南](docs/porting-guide.md)，更新[macOS 使用说明](docs/macos.md)、[《HENPRI》实测与功耗基准](docs/henpri-status.md)、[剩余工作与兼容性边界](docs/remaining-work.md)、[贡献指南](CONTRIBUTING.md)与 [AGENTS.md](AGENTS.md)。

---

## 2026-12-03 阶段里程碑（原“未发布”）

- 新增 `tools/build-henpri-macos.sh`，统一使用 arm64、Apple 音频和 FFmpeg，并加固 Linux/macOS CI。
- 新存档写为 `BOWS` 并内嵌 `ARCV` v2 检查点；修复读档后脚本位置、调用栈、表情与按钮事件恢复问题（8 组存档 SSIM `1.000000`）。
- 修复脚本条件跳转、字体串色、裁切、透明度命中、动画补间、音量与影片回调；新增 8 帧固定时钟基线、存读档往返与输入巡检工具。

详细记录见[《HENPRI》实测记录](docs/henpri-status.md)与[旧版更新记录](https://github.com/Sakauma/artemis-macos/blob/22af589c544725bda4961e634b578c15ad369204/CHANGELOG.md)。

---

## 0.1.0 — 2026-11-28

- 整理为可安装的 `artemis::core` 静态库，提供 `find_package` 接口和[嵌入示例](examples/embed/)。
- 增加源码包与库/工具包的 CPack 配置。
- Mac 宿主的窗口和菜单名称跟随游戏目录或 `ARTC_APP_NAME`；支持脚本修改标题和鼠标显示。
- 加入 Linux、macOS、ASan/UBSan、安装和外部示例的 CI。
- 修复截断存档触发的空指针读取，加入畸形存档测试。
- 加快场景图片解码，修复缓存命中时仍显示旧立绘部件的问题。
- 修复部分场景文字过大和超出画面的问题，接通鼠标滚轮与触控板回想滚动。
