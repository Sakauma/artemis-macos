# Artemis Engine for macOS

面向 Apple Silicon Mac 的 Artemis Engine 原生运行时（`artemis-mac`）、可嵌入核心库（`artemis::core`）及移植辅助脚本。仓库只包含引擎代码与工具，不含游戏文件；准备好 Windows 版游戏目录后，可以直接运行或打包成 macOS `.app`。

目前《HENPRI》（Windows v1.0.2 原版目录）已在 M4 MacBook 上完整测试通过，剧情推进、立绘与滤镜、语音、WMV3 / 透明遮罩影片以及存读档均与原版一致。其他同引擎作品可先用自带的检查脚本扫描兼容性。

[macOS 使用说明](docs/macos.md) · [其他作品移植指南](docs/porting-guide.md) · [《HENPRI》实测与功耗记录](docs/henpri-status.md) · [开发文档](docs/README.md)

## 快速开始

需要 Apple Silicon Mac、Xcode 命令行工具（`xcode-select --install`）和 [Homebrew](https://brew.sh/)。

### 1. 编译运行时

```sh
git clone https://github.com/Sakauma/artemis-macos.git
cd artemis-macos
brew install cmake pkgconf ffmpeg
bash tools/build-macos.sh
```

编译产物为 `build-macos/artemis-mac`。

### 2. 检查游戏目录并打包 `.app`

保持原版 Windows 游戏目录结构不变（保留 `.pfs`、`.000` 等补丁包及 `movie/` 目录）：

```sh
# 静态检查封包、脚本标签、着色器与音视频格式
python3 tools/artemis_doctor.py "/path/to/GameDir"

# 生成原生 .app（默认复用本机 Homebrew FFmpeg，自动从主 .exe 提取图标）
python3 tools/artemis-pack-macos.py "/path/to/GameDir"

# 如需内嵌动态库以便拷到未装 Homebrew 的 Mac，加上 --bundle-libs
python3 tools/artemis-pack-macos.py "/path/to/GameDir" --bundle-libs --install-applications

# 若游戏包含无源码的预编译 DXBC (.cso) 着色器，可附加 --transpile-dxbc（需本机安装 vkd3d-shader）
python3 tools/artemis-pack-macos.py "/path/to/GameDir" --transpile-dxbc --bundle-libs
```

也可以不打包，直接从命令行启动并把存档放到独立目录：

```sh
./build-macos/artemis-mac "/path/to/GameDir" --save-dir "$HOME/Library/Application Support/Artemis/MyGame"
```

### 3. Windows 与 macOS 存档互转（可选）

```sh
# Windows 存档 -> macOS
python3 tools/artemis_save_converter.py win2mac "/path/to/win/savedata" "/path/to/mac/savedata"

# macOS 存档 -> Windows
python3 tools/artemis_save_converter.py mac2win "/path/to/mac/savedata" "/path/to/win/savedata"
```

转换工具只读源目录，不会改动原档。详细参数见[存档转换器说明](tools/README-save-converter.md)。

## 支持范围与当前局限

已实现的部分：

- **资源包**：`pf6`（明文）与 `pf8`（SHA-1 XOR）封包，`.000–.999` 非连续补丁链，散文件覆盖与纯散文件目录。
- **脚本与配置**：`.asb` / `.iet` / Lua 5.1.5 及 130 余个常用标签；支持 UTF-8 与 Shift-JIS（CP932）配置与脚本。
- **画面与文字**：OpenGL 4.1 Core 渲染、Retina 自动超采样、规则渐变转场、D3D9 SM2/3 与 DX11 SM4/5 HLSL 转 GLSL（支持 `cbuffer`、`Texture2D`、`SamplerState`、多 pass `technique11`、最多 4 目标 MRT，以及 `--transpile-dxbc` 离线转译预编译 DXBC）、多字体混排、内联 `[font]`/`exfont`、注音 `ruby`、描边与阴影，以及基础 E-mote（`.psb`/`.mmo`）立绘播放。
- **音频与视频**：CoreAudio AudioUnit 输出（Ogg Vorbis 及 `_a`/`_b` 前奏循环）；FFmpeg 流式解码 WMV3/WMAv2/WMAPro/Theora/MP4 与 `*_m.ogv` 透明通道视频，GPU 端完成 YUV420P 与遮罩合成。
- **Mac 宿主与存档**：60Hz / ProMotion 120Hz 下的 60fps 帧同步、Finder 选包弹窗、游戏目录移动后重定位记忆、`GameController` 手柄支持、`iarsys64.dll` 窗口尺寸调用桥接，以及 `BOWS`/`BOWG`/`BOWX` 存档读写。

尚未覆盖或需按作品适配的部分：

- 仅《HENPRI》做过完整流程实测；不同时期的 Artemis 作品可能用到未实现的标签或 Lua 接口，建议先跑 `tools/artemis_doctor.py` 查看缺口。
- `[callnative]` 仅内置了 `iarsys64.dll` 的窗口接口；依赖 Steamworks、自定义加密壳或其他第三方 `.dll` 的作品无法直接运行。
- 着色器编译器暂不支持几何/计算/曲面细分着色器（`GS`/`CS`/`HS`/`DS`）及 UAV / `StructuredBuffer` / 非 2D 纹理；尚未支持 `rft3` 光栅外字；E-mote 的少数高级特性（见 [`src/render/emote_features.h`](src/render/emote_features.h)）会记录日志并跳过。

在 M4 MacBook 上以 `1.80x` Retina 超采样运行《HENPRI》时，日常对话阅读整机 SoC 功耗约 `0.38–0.41 W`（较系统待机增加 `30–67 mW`），播放 `1600×900` WMV3 OP 影片时约 `0.79–0.84 W`。完整测试数据见[实测记录](docs/henpri-status.md)。

## English Summary

**Artemis Engine for macOS** is a native Apple Silicon runtime (`artemis-mac`), embeddable C++17 core library (`artemis::core` and Android JNI `libartemis.so`), and porting toolkit for Artemis Engine visual novels. The repository contains engine code and scripts only — supply your own Windows game files.

《HENPRI》 (unmodified Windows v1.0.2 directory) is fully verified on Apple Silicon using the OpenGL 4.1 Core backend with built-in D3D9 SM2/3 & DX11 SM4/5 HLSL-to-GLSL compilation (plus optional `--transpile-dxbc` offline DXBC transpilation via `vkd3d-shader`). Other Artemis titles can be checked ahead of time with `tools/artemis_doctor.py`; games relying on custom archive encryption, non-`iarsys` native DLLs, geometry/compute/tessellation shaders, or unimplemented script tags may require additional engine work.

```sh
# Build native arm64 runtime
brew install cmake pkgconf ffmpeg
bash tools/build-macos.sh

# Check compatibility and build a macOS .app (--bundle-libs embeds FFmpeg dylibs)
python3 tools/artemis_doctor.py "/path/to/GameDir"
python3 tools/artemis-pack-macos.py "/path/to/GameDir" --bundle-libs --install-applications

# Optional Windows <-> macOS save conversion
python3 tools/artemis_save_converter.py win2mac "/path/to/win/savedata" "/path/to/mac/savedata"
python3 tools/artemis_save_converter.py mac2win "/path/to/mac/savedata" "/path/to/win/savedata"
```

## 来源与许可

非商业开源项目。运行时基于 `artemis-compat`，部分修复参考了 [NextScene](https://github.com/reAAAq/KrKr2-Next)。

[GPL v3](LICENSE) · [第三方组件声明](THIRD_PARTY_NOTICES.md) · [更新记录](CHANGELOG.md)
