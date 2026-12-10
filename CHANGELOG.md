# 更新记录

## 未发布 — 通用 Artemis Engine macOS 运行时与移植工具包升级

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
