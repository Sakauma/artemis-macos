# 更新记录

## 未发布 — v3 渲染优化与独立发行构建

- 新增 `tools/build-minimal-ffmpeg-macos.sh` 与 `--ffmpeg-prefix` / `ARTC_FFMPEG_ROOT`：从源码构建仅含 Artemis 所需解码器的 LGPL FFmpeg 7.1.1（5 个动态库，锁定 `macOS 12.0`），接入 `release.yml` 缓存构建；CI 与 Release 工作流升级至 Node 24 版 Actions。
- `tools/artemis-pack-macos.py` 新增 `--bundle-standalone` 用于收敛独立发行归档的动态库与签名；当输入二进制已引用相对路径动态库时，默认打包也会自动补齐 `Contents/Frameworks/`，避免生成缺库的 `.app`。
- `.app` 启动的游戏目录被移动后，重新选择的路径会记录到 `~/Library/Application Support/<AppName>/game_dir.txt`，下次双击直接启动。
- macOS 宿主（`src/host/*.mm`）切换至 Objective-C++ ARC，修复 `CVDisplayLink` 弱引用与退出时的输入面板清理。
- 视频渲染改走 GPU YUV420P 片段着色器（含 `*_m.ogv` 亮度遮罩合成），并在自定义着色器跨层采样视频层时按需生成 RGBA 纹理。
- `Compositor::image_cache_` 改为引用计数共享 GPU 纹理，上传后释放 CPU 端 RGBA 像素缓冲。
- `GlyphAtlas` 优化圆盘描边计算，并扩展为最多 16 页的单页 LRU 回收，减少字库满页时的整表重建。
- 大尺寸 BC7 / DXT 压缩纹理支持多线程按行解码；E-mote 网格变形跨帧复用工作缓冲，并统一 `EvalBezierBasis` 保持跨编译器浮点结果一致；ARM64 默认开启 `STBI_NEON`。

## 未发布 — v2 Mac 宿主体验、流式视频与工程整理

- 拆分 `src/host/mac_main.mm` 为窗口主循环、自动化脚本、宿主桥接与手柄四个模块；支持 Finder 无参双击选包、标准 `Window` 菜单与时间戳截图目录。
- 接入 `GameController.framework` 原生手柄热插拔，以及基于 `CADisplayLink` 的 60Hz / 120Hz ProMotion 60fps 帧同步。
- `PackManager` 与 `VideoDecoder` 支持基于 `pread` 和 `AVIOContext` 的范围流式读取，播放大体积视频时不再整文件读入内存；`ConvertFrame` 遮罩合并增加 ARM64 NEON 路径。
- `[callnative]` 改为按模块名注册的分发表，内置 `iarsys64.dll` 窗口接口。
- 统一锁定 macOS 部署目标（默认 `12.0`），打包 `.app` 时从 Mach-O 头自动提取 `LSMinimumSystemVersion`。
- 将 `stb_*.h` 移至 `third_party/stb/`，清理 `cmake --install` 导出的私有头文件，并在 CI 中新增 macOS ASan/UBSan 任务与 `release.yml` 工作流。

## 2026-12-10 — 移植工具链与《HENPRI》原版对齐

- 新增通用构建脚本 `tools/build-macos.sh`、兼容性检查脚本 `tools/artemis_doctor.py`、`.app` 打包脚本 `tools/artemis-pack-macos.py`（支持从 `.exe` 提取图标与 `--bundle-libs`）及 `tools/artemis_save_converter.py`。
- 支持直接挂载未修改的《HENPRI》Windows v1.0.2 目录（`.000–.999` 非连续补丁链、散文件覆盖、纯散文件目录、`[WINDOWS]` 舞台配置与 CP932/UTF-8 `system.ini`）。
- 默认开启 Retina 自动超采样，修复高分屏转场截屏、嵌套模糊滤镜缩放、图层排序、多字体与内联 `[font]`/`exfont`/`ruby` 排版及读档闪烁问题。
- Apple CoreAudio 与 OpenSL 音频后端改为独立预解码线程 + 无锁缓冲结构，修正居中声像 `-3 dB` 衰减；支持 `*_m.ogv` 伴生透明视频与追帧跳帧。
- 补齐 `Ctrl` 快进、滚轮回想、`F12` 透传、`iarsys64.dll` 窗口缩放以及 Windows `BOWS` 存档字段兼容。

## 2026-12-03

- 新增 `tools/build-henpri-macos.sh`，统一使用 arm64、Apple 音频和 FFmpeg，并加固 Linux/macOS CI。
- 新存档写为 `BOWS` 并内嵌 `ARCV` v2 检查点；修复读档后脚本位置、调用栈、表情与按钮事件恢复问题（8 组存档 SSIM `1.000000`）。
- 修复脚本条件跳转、字体串色、裁切、透明度命中、动画补间、音量与影片回调；新增 8 帧固定时钟基线、存读档往返与输入巡检工具。

详细记录见[《HENPRI》实测记录](docs/henpri-status.md)。

## 0.1.0 — 2026-11-28

- 整理为可安装的 `artemis::core` 静态库，提供 `find_package` 接口和[嵌入示例](examples/embed/)。
- 增加源码包与库/工具包的 CPack 配置。
- Mac 宿主的窗口和菜单名称跟随游戏目录或 `ARTC_APP_NAME`；支持脚本修改标题和鼠标显示。
- 加入 Linux、macOS、ASan/UBSan、安装和外部示例的 CI。
- 修复截断存档触发的空指针读取，加入畸形存档测试。
- 加快场景图片解码，修复缓存命中时仍显示旧立绘部件的问题。
- 修复部分场景文字过大和超出画面的问题，接通鼠标滚轮与触控板回想滚动。
