# macOS 安装与使用说明

本页介绍如何在 Apple Silicon Mac 上编译 `artemis-mac`、一键打包原生 `.app`、通过命令行直接运行、导入/回传 Windows 存档，以及排查常见问题。若要将《HENPRI》之外的其他 Artemis 作品移植到 macOS，请一并阅读[通用移植指南](porting-guide.md)。

---

## 1. 准备游戏文件

将您合法拥有的 Windows 正版游戏目录复制到 Mac（例如 `~/Games/HENPRI`），**保持原版目录结构与文件原样**，无需重命名补丁或修改 `system.ini`：

```text
MyArtemisGame/
├── MyGame.exe            # 仅用于提取 .app 图标，不执行
├── MyGame.pfs            # 或 root.pfs（支持 pf6/pf8，也支持纯散文件目录）
├── MyGame.pfs.000        # 补丁卷支持非连续编号 .000 ~ .999（高编号优先）
├── MyGame.pfs.060
├── movie/                # WMV3 / OGV / *_m.ogv 影片目录
└── savedata/             # 可选：原版 Windows 存档
```

引擎会自动按 `root.pfs` → `<目录名>.pfs` → 含 `system.ini` 的 `.pfs` → 散文件目录顺序加载，且散文件覆盖优先级高于封包（与原版 Windows 引擎一致）。

---

## 2. 编译运行时

首次编译请安装 Xcode 命令行工具和 Homebrew 依赖：

```sh
xcode-select --install
brew install cmake pkgconf ffmpeg
```

获取源码并编译 Apple Silicon（arm64）原生播放器：

```sh
git clone https://github.com/Sakauma/artemis-macos.git
cd artemis-macos
bash tools/build-macos.sh
```

- 默认产物位于 `build-macos/artemis-mac`（使用 Apple CoreAudio 与 FFmpeg 视频解码，默认锁定 `CMAKE_OSX_DEPLOYMENT_TARGET=12.0`，可用 `--deployment-target VER` 自定义）。
- 兼容旧版习惯：`bash tools/build-henpri-macos.sh` 仍保留并委托给 `build-macos.sh`，产物位于 `build-henpri/artemis-mac`。
- 如需额外编译命令行调试工具 `artc`，可加参数 `bash tools/build-macos.sh --with-cli`。

---

## 3. 运行方式

### 方式 A（推荐）：一键打包为原生 `.app`

先做一次兼容性预检，再打包为可直接双击启动的 macOS 应用：

```sh
python3 tools/artemis_doctor.py "$HOME/Games/HENPRI"

# 轻量模式（复用本机 Homebrew FFmpeg）
python3 tools/artemis-pack-macos.py "$HOME/Games/HENPRI"

# 或独立便携模式（内嵌全部非系统 dylib 并安装到 ~/Applications）
python3 tools/artemis-pack-macos.py "$HOME/Games/HENPRI" --bundle-libs --install-applications
```

打包器会自动从主 `.exe` 提取高清应用图标、依据主程序及内嵌 `Frameworks/*.dylib` 的 Mach-O `minos` 动态计算 `Info.plist` 的 `LSMinimumSystemVersion`（不低于 `11.0`）、设置 Retina 支持并完成 ad-hoc 签名；若游戏目录被移动或删除，双击 `.app` 也会弹出原生提示引导重新定位游戏目录。详细选项见[通用移植指南](porting-guide.md)。

交互模式下直接无参启动 `artemis-mac`（或在 Finder 中双击）会自动弹出原生 `NSOpenPanel`，支持选择游戏目录或 `.pfs` 封包。

### 方式 B：命令行直接运行

把 `GAME_DIR` 换成你的游戏目录。建议用 `--save-dir` 将 Mac 存档与原版存档隔离存放：

```sh
GAME_DIR="$HOME/Games/HENPRI"
SAVE_DIR="$HOME/Library/Application Support/Artemis_runtime/HENPRI"
mkdir -p "$SAVE_DIR"
./build-macos/artemis-mac "$GAME_DIR" --save-dir "$SAVE_DIR"
```

常用命令行参数与环境变量：
- `--app-name <名称>`：指定初始窗口与菜单标题（优先级：`--app-name` > `ARTC_APP_NAME` > `system.ini` `TITLE` > 目录名）。
- `--os <windows|android>`：目标平台配置，默认 `windows`。
- `--save-dir <路径>`：指定存档目录；省略时按 `system.ini` `SAVEPATH` 或游戏目录内 `savedata/` 读写。
- `--window <WxH>`：指定初始窗口大小（点数，如 `1280x720`）；拖动缩放后窗口尺寸会自动记忆。
- `ARTC_AUTO_SUPERSAMPLE=0`：关闭默认开启的 Retina 自动超采样（默认 `1`，按屏幕像素自动超采样至最高 `2.5x`）。
- `ARTC_TEXT_SHADOW=0`：关闭默认开启的文字阴影。
- `ARTC_SCREENSHOT_DIR=<目录>`：自定义 `⌘⇧S` 截图保存目录（默认保存到 `~/Library/Application Support/<AppName>/Screenshots/`）。
- `ARTC_F12_SNAPSHOT=1`：恢复旧版 F12 截屏热键（默认 F12 透传给游戏，例如《HENPRI》的老板键最小化；随时可用 `⌘⇧S` 截屏）。

---

## 4. Windows ↔ macOS 双向存档互通

游戏进度和设置保存在 `--save-dir`（或游戏目录的 `savedata/`）。使用自带转换器可在 Windows 与 macOS 间无损互转（源目录严格只读）：

```sh
# Windows -> macOS
python3 tools/artemis_save_converter.py win2mac \
  "$HOME/Games/HENPRI/savedata" \
  "$HOME/Library/Application Support/Artemis_runtime/HENPRI"

# macOS -> Windows（重建标准 Windows BOWX/BOWG/BOWS 并校验）
python3 tools/artemis_save_converter.py mac2win \
  "$HOME/Library/Application Support/Artemis_runtime/HENPRI" \
  "$HOME/Desktop/HENPRI-win-savedata"
python3 tools/artemis_save_converter.py verify --win "$HOME/Desktop/HENPRI-win-savedata"
```

更多选项见 [tools/README-save-converter.md](../tools/README-save-converter.md)。

---

## 5. 操作快捷键、菜单栏与手柄支持

### 键盘与鼠标
- **鼠标左键**：点击按钮、推进对话、拖动滑块。
- **鼠标右键**：返回 / 隐藏对话框（Artemis 键码 `2`）。
- **滚轮 / 触控板双指上下滚动**：打开/翻阅回想记录（`HUP`/`HDW` 键码 `136`/`137`）。
- **按住 `Control`**：快进跳过（Windows `VK_CONTROL`）。
- **`Option + Return` / `Control + Command + F` / `F11`**：切换全屏。
- **`F12`**：透传给游戏（《HENPRI》中为最小化老板键）。
- **`Command + Shift + S`**：保存当前画面与图层表（毫秒级时间戳 + 防冲突序号），默认输出到 `~/Library/Application Support/<AppName>/Screenshots/`（可用 `ARTC_SCREENSHOT_DIR` 覆盖）。
- **标准 macOS 菜单栏**：App 菜单支持 `Hide (⌘H)` / `Hide Others (⌥⌘H)` / `Show All` / `Quit (⌘Q)`；`Window` 菜单支持 `Minimize (⌘M)`、`Zoom`、“在 Finder 中打开存档目录”与“在 Finder 中打开截图目录”。

### 原生游戏手柄（`GameController.framework`）
支持 Xbox、DualShock 4、DualSense、Switch Pro、MFi 等主流手柄即插即用（热插拔，窗口失焦自动释放全部按键与快进状态）：
- **南键（A / Cross）**：确认 / 推进对话（`VK_RETURN` `13`）。
- **东键（B / Circle）**：右键返回 / 隐藏对话框（键码 `2`）。
- **R2 / RB（按住）**：快进跳过（`VK_CONTROL` `17`，松开即停）。
- **L1 / LB**：打开 / 上翻回想记录（滚轮上 `136`）；**L2**：下翻（滚轮下 `137`）。
- **北键（Y / Triangle）**：`VK_SPACE`（`32`）；**西键（X / Square）**：自动阅读快捷键（`VK_A` `65`）；**Menu / Start**：`ESC`（`27`）。
- **十字键 / 左摇杆（带死区滞回防抖）**：方向键 `37..40`。

---

## 6. 常见问题

**编译时提示不是 arm64**

检查终端是否开启了 Rosetta。关闭 Rosetta 后重开终端再执行 `bash tools/build-macos.sh`。

**找不到 FFmpeg**

执行以下命令确认开发库可用：

```sh
pkg-config --modversion libavformat libavcodec libavutil libswresample libswscale
```

应输出五个版本号。若未安装 `pkgconf`，`build-macos.sh` 也会尝试自动定位 `/opt/homebrew/opt/ffmpeg`。确保不要混用 Intel 版 `/usr/local` 与 Apple Silicon 版 `/opt/homebrew`。

**有画面但没有声音，或影片不播放**

确认使用的是 `build-macos/artemis-mac`（由 `build-macos.sh` 强制启用 Apple CoreAudio 与 FFmpeg 编译），检查游戏内音量、系统输出设备，并确认 `movie/` 目录位于封包同级。

**找不到存档**

确认 `--save-dir` 与之前一致；使用 `.app` 启动时默认读取游戏目录内的 `savedata/`（或打包时指定的 `--save-dir`）。

仍未解决时，可保存运行日志并按[贡献指南](../CONTRIBUTING.md#报错)提交 Issue：

```sh
./build-macos/artemis-mac "$GAME_DIR" --save-dir "$SAVE_DIR" > "$SAVE_DIR/runtime.log" 2>&1
```
