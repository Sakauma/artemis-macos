# macOS 使用说明

本页说明如何在 Apple Silicon Mac 上编译 `artemis-mac`、生成 `.app` 应用包、从命令行启动游戏、互转 Windows 存档，以及排查常见问题。如果要尝试《HENPRI》以外的 Artemis 作品，可配合[其他作品移植指南](porting-guide.md)一起看。

## 1. 编译运行时

先安装 Xcode 命令行工具和编译依赖：

```sh
xcode-select --install
brew install cmake pkgconf ffmpeg
```

克隆仓库并构建 Apple Silicon（arm64）播放器：

```sh
git clone https://github.com/Sakauma/artemis-macos.git
cd artemis-macos
bash tools/build-macos.sh
```

- 默认输出 `build-macos/artemis-mac`，最低系统目标为 `macOS 12.0`（可用 `--deployment-target` 调整）。
- 加 `--with-cli` 会一并编译命令行调试工具 `build-macos/artc`。
- 若希望静态绑定自编译的精简 LGPL FFmpeg（不依赖 Homebrew 动态库），可先运行 `bash tools/build-minimal-ffmpeg-macos.sh`，再传 `--ffmpeg-prefix build-ffmpeg-macos`。
- 旧脚本 `tools/build-henpri-macos.sh` 仍保留，输出到 `build-henpri/artemis-mac`。

## 2. 准备游戏目录

把 Windows 版游戏目录拷到 Mac（例如 `~/Games/HENPRI`），保留原有的目录结构与文件名，不需要重命名补丁或修改 `system.ini`：

```text
MyArtemisGame/
├── MyGame.exe            # 打包时用于提取图标，不会执行
├── MyGame.pfs            # 或 root.pfs（支持 pf6 / pf8，也支持纯散文件目录）
├── MyGame.pfs.000        # 补丁按编号自动挂载（.000 ~ .999，高编号优先）
├── MyGame.pfs.060
├── movie/                # 散装影片目录
└── savedata/             # 原版存档（可选）
```

启动时会依次查找 `root.pfs`、与目录同名的 `.pfs`、包含 `system.ini` 的 `.pfs`，最后尝试散文件目录；同名散文件优先于封包内文件，与 Windows 原版一致。

## 3. 启动游戏

### 打包成 `.app`

```sh
# 轻量打包（依赖本机已安装的 Homebrew FFmpeg）
python3 tools/artemis-pack-macos.py "$HOME/Games/HENPRI"

# 独立打包（把 FFmpeg 等非系统动态库收进 Contents/Frameworks/ 并重签名，同时拷入 ~/Applications）
python3 tools/artemis-pack-macos.py "$HOME/Games/HENPRI" --bundle-libs --install-applications

# 若作品包含无源码回退的预编译 DXBC (.cso) 着色器，可附加离线转译（需本机安装 vkd3d-shader）
python3 tools/artemis-pack-macos.py "$HOME/Games/MyGame" --transpile-dxbc --bundle-libs
```

打包脚本会从主 `.exe` 提取图标生成 `AppIcon.icns`，根据二进制与动态库的 Mach-O 头自动填写 `Info.plist` 的 `LSMinimumSystemVersion`，并完成本地 ad-hoc 签名。启用 `--transpile-dxbc` 时，转译后的 GLSL 会写入 `.app` 内的 `Contents/Resources/shaders/`（不修改原 `.pfs` 封包），启动脚本会自动通过 `ARTC_SHADER_OVERRIDE_DIR` 挂载该目录（可用 `--vkd3d-shader <路径>` 或 `ARTC_VKD3D_SHADER` 指定转译器路径）。

如果日后移动了游戏文件夹，双击 `.app` 时会弹窗提示重新选择目录，并将新位置记在 `~/Library/Application Support/<AppName>/game_dir.txt`，后续启动无需重复选择。直接在 Finder 中双击无参的 `artemis-mac` 也会打开文件选择面板。

### 命令行直接运行

建议用 `--save-dir` 指定单独的存档目录，避免直接改动游戏目录下的原版 `savedata/`：

```sh
GAME_DIR="$HOME/Games/HENPRI"
SAVE_DIR="$HOME/Library/Application Support/Artemis/HENPRI"
mkdir -p "$SAVE_DIR"
./build-macos/artemis-mac "$GAME_DIR" --save-dir "$SAVE_DIR"
```

常用参数与环境变量：

- `--save-dir <路径>`：指定存档读写目录；省略时使用 `system.ini` 的 `SAVEPATH` 或游戏目录下的 `savedata/`。
- `--window <WxH>`：初始窗口尺寸（点数，如 `1280x720`）；手动调整大小后会记住尺寸。
- `--app-name <名称>`：覆盖窗口与菜单栏标题（默认读 `system.ini` 的 `TITLE`）。
- `--os <windows|android>`：读取 `system.ini` 对应配置节，默认 `windows`。
- `ARTC_AUTO_SUPERSAMPLE=0`：关闭 Retina 自动超采样（默认开启，最高超采样至 `2.5x`）。
- `ARTC_TEXT_SHADOW=0`：关闭默认文字阴影。
- `ARTC_SCREENSHOT_DIR=<目录>`：修改 `⌘⇧S` 截图保存位置（默认在 `~/Library/Application Support/<AppName>/Screenshots/`）。
- `ARTC_SHADER_OVERRIDE_DIR=<目录>`：指定自定义或离线转译的 GLSL 着色器覆盖目录（优先于封包内着色器加载；使用 `--transpile-dxbc` 打包的 `.app` 会自动指向 `Contents/Resources/shaders/`）。
- `ARTC_F12_SNAPSHOT=1`：把 `F12` 改为截屏键（默认透传给游戏脚本，例如《HENPRI》用作老板键最小化）。

## 4. 存档互转

`tools/artemis_save_converter.py` 支持在 Windows 原版存档和 `artemis-mac` 存档之间双向转换，源目录保持只读：

```sh
# 导入 Windows 存档到 Mac
python3 tools/artemis_save_converter.py win2mac \
  "$HOME/Games/HENPRI/savedata" \
  "$HOME/Library/Application Support/Artemis/HENPRI"

# 将 Mac 存档转回 Windows 格式并校验
python3 tools/artemis_save_converter.py mac2win \
  "$HOME/Library/Application Support/Artemis/HENPRI" \
  "$HOME/Desktop/HENPRI-win-savedata"
python3 tools/artemis_save_converter.py verify --win "$HOME/Desktop/HENPRI-win-savedata"
```

更多参数见 [tools/README-save-converter.md](../tools/README-save-converter.md)。

## 5. 操作与手柄

### 键盘与鼠标

- **左键**：确认、推进对话、拖动滑块
- **右键**：返回 / 隐藏文本框
- **滚轮 / 触控板双指滚动**：打开或翻阅回想记录
- **按住 `Control`**：快进跳过
- **`Option + Return` / `Control + Command + F` / `F11`**：切换全屏
- **`Command + Shift + S`**：保存当前画面截图与图层信息
- **`Window` 菜单**：可直接打开当前存档目录或截图目录

### 手柄（`GameController`）

支持 Xbox、DualShock 4、DualSense、Switch Pro 等常见手柄即插即用，窗口失焦时会自动松开快进与按键状态：

- **A / Cross（南键）**：确认 / 推进对话
- **B / Circle（东键）**：返回 / 隐藏文本框
- **R2 / RB（按住）**：快进跳过
- **L1 / L2**：上翻 / 下翻回想记录
- **X（西键）**：自动阅读（`A` 键）；**Y（北键）**：空格；**Menu / Start**：`Esc`
- **十字键 / 左摇杆**：方向键移动焦点

## 6. 常见问题

| 现象 | 排查方法 |
| --- | --- |
| 编译提示不是 arm64 | 检查终端是否勾选了“使用 Rosetta 打开”，关闭后重开终端再编译。 |
| 配置阶段找不到 FFmpeg | 运行 `pkg-config --modversion libavformat libavcodec libavutil libswresample libswscale` 确认能输出版本号；注意不要混用 `/usr/local`（Intel）和 `/opt/homebrew`（arm64）。 |
| 找不到封包或无法进标题 | 确认传入的是包含 `.pfs`（或散装 `system.ini`）的游戏目录，且补丁未改名；多封包目录也可直接把主 `.pfs` 文件路径传给 `artemis-mac`。 |
| 有画面但没声音或影片黑屏 | 确认运行的是 `build-macos.sh` 产出的 `artemis-mac`，检查系统输出设备，并确认 `movie/` 目录留在 `.pfs` 同级。 |
| 看不到之前的存档 | 检查 `--save-dir` 是否与上次一致；打包的 `.app` 默认读写游戏目录内的 `savedata/`（除非打包时指定了 `--save-dir`）。 |

如果仍无法解决，可以把终端日志重定向保存下来，去掉个人路径后按[参与维护说明](../CONTRIBUTING.md)提 Issue：

```sh
./build-macos/artemis-mac "$GAME_DIR" --save-dir "$SAVE_DIR" > "$SAVE_DIR/runtime.log" 2>&1
```
