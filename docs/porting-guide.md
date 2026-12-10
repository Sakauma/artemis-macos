# 通用 Artemis Engine 作品 macOS 移植指南

本指南说明如何使用本仓库自带的工具链，将**任意您合法拥有的 Windows Artemis Engine 视觉小说**检测、打包并移植到 Apple Silicon macOS 原生运行，并与 Windows 版双向同步存档。

> **版权声明**：本工具链仅在您本地读取您自有游戏文件并生成 `.app`；请勿公开分发包含受版权保护游戏资产的 `.app` 或资源包。

---

## 1. 准备工作与编译运行时

确保已安装 Xcode 命令行工具与 Homebrew 依赖：

```sh
xcode-select --install
brew install cmake pkgconf ffmpeg
```

编译 Apple Silicon 原生运行时：

```sh
bash tools/build-macos.sh
```

- 默认产物：`build-macos/artemis-mac`（arm64、Apple CoreAudio、FFmpeg 硬要求）。
- 可选参数：`--build-dir <DIR>`、`--jobs <N>`、`--with-cli`（额外编译 `artc` 调试工具）。
- 将完整的 Windows 游戏文件夹复制到 Mac（保留所有 `*.pfs`、`*.pfs.000–.999` 补丁包、`movie/`、散文件及主 `.exe`——主 `.exe` 用于提取高清应用图标，不会作为 Windows 程序执行）。

---

## 2. 第一步：运行兼容性预检（`artemis_doctor.py`）

打包前，先对游戏目录运行离线兼容性扫描（纯 Python 3 标准库，只读不修改游戏目录）：

```sh
python3 tools/artemis_doctor.py "/path/to/WindowsGame"

# 输出 JSON 或 Markdown 报告（省略路径则打印到标准输出）
python3 tools/artemis_doctor.py "/path/to/WindowsGame" --markdown report.md
python3 tools/artemis_doctor.py "/path/to/WindowsGame" --json report.json

# 可选参数：指定引擎源码根目录 / 调整未实现标签展示上限（默认 25）
python3 tools/artemis_doctor.py "/path/to/WindowsGame" --engine-root . --max-unknown 50
```

### 如何解读 7 项检测结果

1. **封包与目录结构（Archive & Pack Chain）**：
   - 检查封包格式（`pf6` 明文 / `pf8` SHA-1 XOR / 纯散文件目录）、补丁卷数量（`.000–.999`）、散文件覆盖与 `system.ini`。
   - 若报告未知魔数或自定义加密壳，属于硬阻塞（`NEEDS_WORK`），运行时无法直接解密。
2. **`system.ini` 与舞台配置**：
   - 解析 `[WINDOWS]` / `[ANDROID]` 下的 `WIDTH`、`HEIGHT`、`BOOT`、`SAVEPATH`、`TITLE`、`FIXED_ASPECT_RATIO`（自动处理 UTF-8 与 Shift-JIS/CP932）。
   - 引擎启动时按 `root.pfs` → `<目录名>.pfs` → 含 `system.ini` 的 `.pfs` → 纯散文件目录的顺序自动挂载。
3. **脚本与 `e:tag` 标签覆盖率**：
   - 扫描生效封包链中的 `.lua`、`.iet` 与 `.asb`，对照当前仓库实现的标签集统计覆盖率，并列出未实现标签及其出现次数和文件位置。
   - 若仅有少量平台专用或调试标签（如游戏机奖杯、Windows 自动更新器）未实现，通常不影响主线通关（`LIKELY_COMPATIBLE`）；若大量核心剧情/渲染标签缺失，则需要先补齐引擎实现。
4. **HLSL 着色器**：
   - 检测封包内 `.hlsl` / `.fx` / `.psh`；D3D9 语法（`tex2D`、`lerp`、`saturate`）可由 `hlsl_glsl.cpp` 自动翻译为 GLSL；若仅提供 DX11 语法（`cbuffer`、`Texture2D.Sample`），需排查是否同时存在 `pc/*.hlsl` 或移动版 `.glsl`。
5. **E-mote（`.psb` / `.mmo`）**：
   - 统计 E-mote 模型数量及容器版本（`PSB` / `mdf` / `lzfs`）。若为 `0`（纯 PNG/IPT 立绘，如《HENPRI》），无 E-mote 风险；若启用 E-mote，可结合运行日志查看是否触发 `src/render/emote_features.h` 中的未实现高级特性。
6. **音视频资产（`movie/`、`.ogg`、`.ogv`、`.sli`）**：
   - 检测影片容器/编解码（WMV3/WMAv2/WMAPro、Ogg Theora、MP4/H.264、WebM 等）、伴生透明遮罩影片 `*_m.ogv` 数量，以及本机 FFmpeg 可用状态。
7. **原生 DLL（`callnative` 与 `.dll`）**：
   - 区分已桥接的 `iarsys*` / `d3dcompiler*` 与第三方原生 DLL（如 Steamworks、Live2D、加密校验 DLL）。未知业务 DLL 可能需要额外适配。

综合结论：
- **`READY`**：无已知阻塞项，可直接打包运行。
- **`LIKELY_COMPATIBLE`**：存在次要警告（例如非关键标签或未验证的 E-mote 特性），建议打包后实测确认。
- **`NEEDS_WORK`**：存在硬阻塞项（不支持的封包加密、缺少 `system.ini`、不支持的关键原生 DLL 或大量缺失核心标签）。

---

## 3. 第二步：一键打包为 macOS `.app`（`artemis-pack-macos.py`）

`artemis-pack-macos.py` 会自动识别主封包与 `system.ini` 标题，**纯 Python 从 Windows 主 `.exe` 提取 `RT_GROUP_ICON` 高清图标并生成 `AppIcon.icns`**，生成带高分屏标记（`NSHighResolutionCapable`）的 `Info.plist` 和可迁移启动脚本 `Contents/MacOS/run`，并执行 ad-hoc 签名。

### 轻量模式 vs 独立便携模式（`--bundle-libs`）

| 模式 | 命令 | 适用场景 |
| --- | --- | --- |
| **轻量模式（默认）** | `python3 tools/artemis-pack-macos.py "/path/to/WindowsGame"` | 在当前已安装 Homebrew FFmpeg 的 Mac 上自用；体积小、生成快 |
| **独立便携模式** | `python3 tools/artemis-pack-macos.py "/path/to/WindowsGame" --bundle-libs` | 递归拷贝 FFmpeg 及全部非系统动态库至 `Contents/Frameworks/`，重写 `LC_ID_DYLIB`/`LC_LOAD_DYLIB` 为 `@loader_path` / `@executable_path/../Frameworks/`，校验零 `/opt/homebrew` 或 `/usr/local` 残留并逐一重新签名；可迁移至未装 Homebrew 的 Apple Silicon Mac |

### 常用打包参数

```sh
python3 tools/artemis-pack-macos.py "/path/to/WindowsGame" \
  --name "My Visual Novel" \
  --bundle-libs \
  --install-applications
```

常用选项一览：
- `--output <path>`：输出 `.app` 路径或父目录（默认 `<game-dir>/<AppName>.app`）。
- `--name <AppName>`：应用显示名称（默认依次取 `system.ini` `TITLE` → 主 `.exe` 名称 → 目录名），并会写入 `Info.plist` 及启动脚本的 `ARTC_APP_NAME` 传给 `artemis-mac`。
- `--bundle-id <id>` / `--version <ver>`：自定义 `CFBundleIdentifier` 与版本号。
- `--binary <path>` / `--build-dir <dir>`：指定已编译好的 `artemis-mac` 或自动编译目录。
- `--icon <path>`：自定义 `.icns` / `.png` / `.ico` / `.exe` 图标来源（默认自动从主 `.exe` 提取）。
- `--os <windows|android>`：目标系统配置（默认 `windows`）。
- `--save-dir <path>`：固定存档目录（默认由引擎遵循 `system.ini` `SAVEPATH` 或游戏目录内 `savedata/`）。
- `--bundle-libs`：打包全部非系统动态库生成独立 `.app`。
- `--install-applications`：同时安装到 `~/Applications/<AppName>.app`（启动器会优先检查 `.app` 同级目录，未找到时自动回落至记录的游戏目录）。
- `--dry-run`：仅校验与预览计划元数据，不写入文件。

---

## 4. 第三步：Windows ↔ macOS 双向存档同步（`artemis_save_converter.py`）

本工具支持标准 Artemis Engine `BOWX`（`system.dat`）、`BOWG`（`saveg.dat`）、`BOWS`（槽位存档）及缩略图 PNG 的双向无损转换（原 `tools/henpri_save_converter.py` 作为向后兼容包装保留）：

```sh
# Windows -> macOS（剔除 DX11/Windows 路径等平台键，保留全部进度与已读标记）
python3 tools/artemis_save_converter.py win2mac "/path/to/win/savedata" "/path/to/mac/savedata"

# macOS -> Windows（重建标准 Windows BOWS FIFO 结构，升级缩略图为 RGB PNG，提升最新全局进度至 saveg.dat）
python3 tools/artemis_save_converter.py mac2win "/path/to/mac/savedata" "/path/to/win/savedata"

# 可选：若目标作品使用非默认存档文件名
python3 tools/artemis_save_converter.py win2mac "/path/to/win/savedata" "/path/to/mac/savedata" \
  --system-file system.dat --global-file saveg.dat --slot-pattern "save*.dat"

# 检查或严格校验目标存档目录（所有子命令均支持 --json 与自定义文件名参数）
python3 tools/artemis_save_converter.py inspect "/path/to/savedata"
python3 tools/artemis_save_converter.py verify --win "/path/to/win/savedata"
```

补充常用选项：`--force`（允许覆盖非空目标目录）、`--mac-system-format <compat|native>`（`win2mac` 系统档格式）、`--win-template-system <path>`（`mac2win` 继承原版 Windows 身份键）。更多字段与格式细节见 [tools/README-save-converter.md](../tools/README-save-converter.md)。

---

## 5. 移植排查指南

### 启动黑屏、报错或缺少标签

先通过终端直接运行以查看完整引擎日志：

```sh
./build-macos/artemis-mac "/path/to/WindowsGame" --save-dir /tmp/test-saves 2>&1 | tee /tmp/artemis-boot.log
```

- 检查日志中的 `unhandled tag` / `lua error`；结合 `artemis_doctor.py` 输出确认缺失标签是可选功能（如统计/更新检查）还是核心演出标签。
- 诊断渲染层级与慢帧时可开启环境变量：`ARTC_LAYER_TRACE=1`、`ARTC_FRAME_TRACE=1`、`ARTC_LOG_RENDER_STATE=1`。
- 如遇特定着色器在 OpenGL 2.1 上编译失败，检查日志中 `hlsl_glsl` 翻译报错以及封包内是否存在其他着色器目录（如 `system/shader/pc/` vs `system/shader/mobile/`）。

### 画面模糊或窗口比例异常

- Retina 自动超采样默认开启；如需排查高分屏着色器问题，可临时测试 `ARTC_AUTO_SUPERSAMPLE=0`。
- 若游戏 `system.ini` 同时包含 `[WINDOWS]` 与 `[ANDROID]` 分辨率，默认 `--os windows` 会优先读取 `[WINDOWS]`。

### 多 `.pfs` 文件或散文件游戏未选对主封包

- 引擎按 `root.pfs` → `<目录名>.pfs` → 含 `system.ini` 的 `.pfs` → 纯散文件目录自动选择；如需强制指定某一封包，可直接把 `.pfs` 文件路径作为第一个参数传给 `artemis-mac`：

```sh
./build-macos/artemis-mac "/path/to/WindowsGame/CustomMain.pfs"
```
