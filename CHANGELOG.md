# 更新记录

## 未发布 — v4 OpenGL 4.1 Core 与 DX11 SM4/5 着色器管线

- macOS 图形后端升级至 OpenGL 4.1 Core（`NSOpenGLProfileVersion4_1Core` / `kCGLOGLPVersion_GL4_Core`）：新增 `GlCaps` 运行时能力查询与 `QuadVertexStream`（VAO + 动态 VBO，保留 Android GLES2 回退）；Core / GLES3 下 YUV420P 平面改用 `GL_R8`/`GL_RED`；`shader_compat.h` 重写为无 `std::regex` 的词法与作用域感知适配器（GLSL 100 → 410 core / 300 es）。
- 新增后端无关的着色器中间表示（`src/render/shader_ir.h`）、CP932 注释安全预处理器（`hlsl_preprocess.{h,cpp}`，支持 `#define` / `#if` / `#include`）及无 `std::regex` 的词法/AST/类型推断 HLSL 编译器（`hlsl_{lexer,parser,codegen,glsl}.cpp`），支持 D3D9 SM2/3 与 DX11 SM4/5 顶点/片段着色器（`Texture2D`、`SamplerState`、`.Sample*`/`.Load`/`.GetDimensions`、`cbuffer`/`packoffset` `std140`、`SV_Position`、`SV_Target0..3`、`technique11` 多 pass、类型感知 `mul`、`clip`/`ddx`/`ddy`/位运算，并对 `GS`/`CS`/`HS`/`DS`/UAV 返回结构化报错）。
- `LayerShaders` 接入 `EffectProgramIR`：支持 UBO（GL 4.1 Core / GLES 3.0）与 GLES2 展平 uniform 双通道、按 `SamplerDesc` 缓存的 `glGenSamplers` 对象池、`SV_Position` 高分屏逻辑坐标校准、多 pass 乒乓渲染、自定义 VS、最多 4 目标 MRT、辅助纹理懒加载，以及按 `uses_back` 懒分配 `textureBack` FBO（不读背景的效果跳过帧回读）。
- `Compositor::LoadShader` 支持 `ARTC_SHADER_OVERRIDE_DIR` 覆盖目录、`dx11/` 与 `.hlsl`/`.glsl` 智能探测、`PackManager` `#include` 解析及去重诊断提示；`src/host/mac_main.mm` 将宿主顶层全局状态收敛为 `MacHostState`；`cmake --install` 排除编译器内部头 `hlsl_ast.h`。
- `tools/artemis-pack-macos.py` 新增 `--transpile-dxbc`（依赖 `vkd3d-shader`，只读扫描 VFS 并将无源码回退的预编译 DXBC 离线转译至 `Contents/Resources/shaders/`，启动脚本自动导出 `ARTC_SHADER_OVERRIDE_DIR`，不改动原 `.pfs`）；`tools/artemis_doctor.py` 将支持的 DX11 SM4/5 源码升级为兼容并标记 `dx11-sm4/5`，区分 `DXBC`（提示 `--transpile-dxbc`）与旧版 D3D9 字节码，并保持 `GS`/`CS`/`HS`/`DS` 与 UAV 资源的不兼容告警。
- 补充 `hlsl_glsl_regressions`、`shader_backend_{desktop,gles}`、OpenGL 4.1 Core CGL 真机像素验证（`compositor_regressions`）及 `test_artemis_packager.py` / `test_artemis_doctor.py` 合成回归测试。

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
