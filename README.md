# Artemis Engine for macOS — 原生运行时与移植工具包

> **免责声明 / Notice**：本项目为开源的 Artemis Engine 原生运行时与 macOS 移植工具包，**不包含任何商业游戏资源、脚本、封包、图标、可执行文件或个人存档**。请使用您合法拥有的正版 Windows 游戏文件。
>
> **This repository contains ZERO commercial game assets, scripts, executables, icons, or saves.** It is an open-source native runtime and macOS porting toolkit for Artemis Engine visual novels — bring your own legally owned Windows copy.

[English Overview & Quick Start](#english-overview--quick-start) · [通用移植指南](docs/porting-guide.md) · [macOS 使用说明](docs/macos.md) · [《HENPRI》实测与功耗基准](docs/henpri-status.md) · [开发文档](docs/README.md)

---

## 项目定位与兼容性一览

本项目面向 Apple Silicon（arm64）macOS 提供原生 Artemis Engine 运行时（`artemis-mac`）、可嵌入核心静态库（`artemis::core`）及 Android JNI 接口（`libartemis.so`），并附带一套通用 macOS 移植工具链（兼容性扫描、一键打包 `.app`、双向无损存档同步）。

当前旗舰验证作品为 **《HENPRI》**（未修改 Windows v1.0.2 原版直接启动，100% 原生行为对齐）；工具链与运行时同时面向其他 Artemis Engine 作品通用化设计。

### 已逆向并原生支持的能力

| 子系统 | 支持范围 |
| --- | --- |
| **封包与目录挂载** | `pf6`（明文）与 `pf8`（SHA-1 XOR）封包；非连续 `.000–.999` 补丁链；散文件优先覆盖与纯散文件目录；自动识别 `root.pfs` → `<目录名>.pfs` → 含 `system.ini` 的主封包 |
| **脚本与配置** | `.asb` / `.iet` / 内嵌 Lua 5.1.5 / 136+ Artemis 标签；`system.ini` `[WINDOWS]`/`[ANDROID]` 舞台尺寸、`BOOT`、`SAVEPATH`、`TITLE`、`FIXED_ASPECT_RATIO`；UTF-8 与 Shift-JIS/CP932 自动转码 |
| **图形渲染与排版** | Retina 自动超采样（默认 `1.60x–1.80x`）、Windows Z-order 图层排序、线性规则转场、D3D9 HLSL → GLSL 翻译；多字体缓存、内联 `[font]`/`exfont`、注音 `ruby`/`rubyface`/`rubyoutline`、文字阴影、负 `spacebottom`；内置 E-mote（`.psb`/`.mmo`）核心运行时 |
| **音频与视频** | RT-safe 无锁 Apple CoreAudio AudioUnit（`Ogg Vorbis` + `_a`/`_b` 无缝循环、DirectSound 居中直通声像）；基于 `PackManager` 范围流的 FFmpeg `AVIOContext` 流式解码 WMV3/WMAv2/WMAPro/Theora/MP4 与伴生透明遮罩 `*_m.ogv`（NEON 向量化 alpha 合并，零整文件大内存分配） |
| **宿主桥接与存档** | 原生 Cocoa 窗口（`CADisplayLink` 60Hz/120Hz ProMotion 60fps 稳态调度、Finder 选择器、标准 `Window` 菜单、`Screenshots/` 截图管理）、原生 `GameController` 手柄热插拔、模块化 `[callnative]` 注册表（默认内置 `iarsys64.dll`）、修饰键（`Ctrl` 快进 / `Shift` / `Alt+Enter`）、滚轮 `136`/`137`；原生 `BOWS`/`BOWG`/`BOWX` 读写及 Win ↔ macOS 双向无损存档转换 |

### 已知边界（面向未实测的 Artemis 作品）

- **单作全通关验证**：目前仅 **《HENPRI》** 完成 100% 通关级实测；其他作品在移植前请先运行 `tools/artemis_doctor.py` 检测覆盖率。
- **扩展标签与脚本接口**：不同年份/小版本作品可能调用尚未实现的冷门 `e:tag` 动词或 `e:*` 方法。
- **原生 DLL 与加密/DRM**：`callnative` 目前仅桥接 `iarsys64.dll` 窗口接口；依赖 Steamworks、自定义 DRM、非 PF6/PF8 封包加密或闭源第三方 DLL 的作品暂不支持。
- **E-mote 高级特性与 DX11 着色器**：`src/render/emote_features.h` 追踪的少数高级 E-mote 特性（`meshCombine.fallback`、`timeline.openEnded`、外力物理桩）会记录日志并降级；纯 DX11（`cbuffer`/`Texture2D.Sample`）着色器与 `rft3` 光栅字体尚未实现。

---

## 三步将任意 Windows Artemis 作品移植到 macOS

前置要求：Apple Silicon Mac、Xcode 命令行工具（`xcode-select --install`）与 [Homebrew](https://brew.sh/)。

### 第 1 步：编译原生运行时

```sh
git clone https://github.com/Sakauma/artemis-macos.git
cd artemis-macos
brew install cmake pkgconf ffmpeg
bash tools/build-macos.sh
```

编译产物位于 `build-macos/artemis-mac`（如需兼容旧脚本，也可继续使用 `bash tools/build-henpri-macos.sh`）。

### 第 2 步：移植前兼容性预检

将合法拥有的 Windows 游戏目录复制到 Mac（保持 `.pfs` 封包、补丁和 `movie/` 原样，无需解包或修改），先离线扫描兼容性：

```sh
python3 tools/artemis_doctor.py "/path/to/WindowsGame"
```

工具会自动检查封包格式、`system.ini`、脚本标签覆盖率、HLSL 着色器、E-mote 资产、音视频编解码及第三方 `.dll` 依赖，并给出 `READY` / `LIKELY_COMPATIBLE` / `NEEDS_WORK` 评估报告。

### 第 3 步：一键打包为原生 `.app`（及双向存档同步）

```sh
# 轻量模式（默认，复用本机 Homebrew FFmpeg，自动从主 .exe 提取高清应用图标）
python3 tools/artemis-pack-macos.py "/path/to/WindowsGame"

# 独立便携模式（自动内嵌 FFmpeg 及全部非系统动态库、重写 @loader_path 并重新签名，并安装到 ~/Applications）
python3 tools/artemis-pack-macos.py "/path/to/WindowsGame" --bundle-libs --install-applications
```

**Windows ↔ macOS 双向无损存档同步**（源目录严格只读，原子写盘）：

```sh
# Windows 存档 -> macOS
python3 tools/artemis_save_converter.py win2mac "/path/to/win/savedata" "/path/to/mac/savedata"

# macOS 存档 -> Windows（含严格 BOWS/BOWG/BOWX FIFO 校验）
python3 tools/artemis_save_converter.py mac2win "/path/to/mac/savedata" "/path/to/win/savedata"
python3 tools/artemis_save_converter.py verify --win "/path/to/win/savedata"
```

更多选项、手动启动与故障排查详见[通用移植指南](docs/porting-guide.md)与[macOS 使用说明](docs/macos.md)。

---

## Apple M4 实测功耗亮点（旗舰验证：《HENPRI》）

在 Apple M4 MacBook（16 GB RAM，macOS `27.2.1`）上直接运行未修改 Windows v1.0.2 原版（默认开启 **`1.80x` Retina 超采样** `2876×1618` 与默认文字阴影，`powermetrics` 8×1s 中位数）：

- **日常阅读 / 标题 / HLSL 模糊滤镜**：整机 SoC 总功耗仅 **~0.38–0.41 W**（相对 347 mW 系统待机仅增 **+30–67 mW**，进程 CPU `1.5%–2.1%`，60 FPS），电池连续阅读续航可达 **12–15 小时以上**。
- **1600×900 WMV3 + WMAPro OP 影片播放**：整机 SoC 总功耗 **~0.79–0.84 W**（相对待机 `+447–496 mW`，Energy Impact 较基线降低 `-19.4%`）。

完整对比表见[《HENPRI》实测与功耗基准](docs/henpri-status.md)。

---

## English Overview & Quick Start

**Artemis Engine for macOS** is an open-source native runtime (`artemis-mac`), embeddable C++17 core library (`artemis::core`, plus Android JNI `libartemis.so`), and macOS porting toolkit for Artemis Engine visual novels.

- **No game assets included**: Zero commercial game assets, scripts, `.pfs` packs, executables, icons, or saves are included in this repository. Users supply their own legally owned Windows copy.
- **Flagship reference title**: **《HENPRI》** is 100%-verified on Apple Silicon macOS directly from an unmodified Windows v1.0.2 installation (full Retina supersampling, `CADisplayLink` 60fps VSync pacing on 60Hz/120Hz ProMotion, native `GameController` gamepad hot-plug, streaming `PackManager` + FFmpeg `AVIOContext` WMV3/WMAPro & `*_m.ogv` alpha video, RT-safe CoreAudio, modular `[callnative]` `iarsys64.dll` bridge, and lossless bidirectional `BOWS`/`BOWG`/`BOWX` saves).
- **Apple M4 efficiency**: ~**0.38–0.41 W** total SoC power (**+30–67 mW** over idle, `1.5–2.1%` CPU) during `1.80x` Retina reading (**12–15+ hours** battery life); ~**0.79–0.84 W** during `1600×900` WMV3+WMAPro OP playback.
- **Honest scope for other titles**: Core PF6/PF8 + `.000–.999` packs, loose overrides/loose-only dirs, 136+ tags, D3D9 HLSL shaders, CoreAudio/FFmpeg, and built-in E-mote support are implemented generically; untested titles may rely on extra `e:tag` verbs, non-`iarsys` `callnative` DLLs, custom DRM/encryption, DX11-only HLSL, or advanced E-mote features tracked in [`src/render/emote_features.h`](src/render/emote_features.h).

### 3-Step Quick Start (Apple Silicon macOS)

```sh
# 1. Build the native Apple Silicon runtime (requires Xcode CLT + Homebrew)
git clone https://github.com/Sakauma/artemis-macos.git
cd artemis-macos
brew install cmake pkgconf ffmpeg
bash tools/build-macos.sh

# 2. Pre-port compatibility scan on your legally owned Windows game folder
python3 tools/artemis_doctor.py "/path/to/WindowsGame"

# 3. Package into a native signed macOS .app (auto-extracts PE .exe icon)
#    Default: lightweight (links local Homebrew FFmpeg)
#    Add --bundle-libs for a self-contained portable .app; --install-applications to copy to ~/Applications
python3 tools/artemis-pack-macos.py "/path/to/WindowsGame" --bundle-libs --install-applications

# Optional: lossless bidirectional Windows <-> macOS save sync
python3 tools/artemis_save_converter.py win2mac "/path/to/win/savedata" "/path/to/mac/savedata"
python3 tools/artemis_save_converter.py mac2win "/path/to/mac/savedata" "/path/to/win/savedata"
```

---

## 许可与致谢 / License & Acknowledgments

本项目为非商业开源项目。运行时核心基于 `artemis-compat`，部分修复借鉴了 [NextScene](https://github.com/reAAAq/KrKr2-Next)。

[GPL v3](LICENSE) · [第三方组件声明](THIRD_PARTY_NOTICES.md) · [更新记录](CHANGELOG.md)
