# 剩余工作与兼容性边界

## 已完成的里程碑

- **2026-12 早期读档问题**：已修复读档后脚本位置与等待状态恢复顺序（原 11 月发现的表情停住问题）；8 组存档在固定时钟采样帧上的读回结果全部与参考画面一致（SSIM `1.000000`）。
- **2026-12-10 《HENPRI》100% 原生对齐（`4f4bd60`）**：完成对 `HENPRI.exe` 与 `iarsys64.dll` 全部关键差异的修复——直接启动未修改 Windows v1.0.2 原版、Retina 全屏超采样、嵌套模糊/规则转场、多字体与内联 `exfont`/阴影/ruby 排版、伴生 `*_m.ogv` 透明影片、RT-safe CoreAudio、修饰键/滚轮/F12、`iarsys64.dll` 窗口缩放、读档防闪烁，以及 Win ↔ macOS 双向 `BOWS`/`BOWG`/`BOWX` 存档互通。

历史记录：[11 月原始检查清单](notes/remaining-work.md) · [读档修复经过](notes/vm-save-semantics.md) · [《HENPRI》实测与功耗基准](henpri-status.md)

---

## 面向更多 Artemis 作品的剩余工作

将运行时扩展到更多未实测的 Artemis Engine 商业/同人作品时，已知边界与后续方向如下：

1. **更多作品实测与额外 `e:tag` 动词**：
   - 运行时目前已实现 130+ 核心 Artemis 标签与 Lua 桥接，但不同发行年份或引擎小版本的作品可能调用尚未实现的冷门标签或 `e:*` 方法。移植前请先运行 `python3 tools/artemis_doctor.py <game-dir>` 检查覆盖率。
2. **E-mote 高级特性（`src/render/emote_features.h`）**：
   - 内置 E-mote（`.psb`/`.mmo`）运行时已支持核心特性，但仍跟踪少数未实现的高级特性：`meshCombine.fallback`、`meshCombine.fallback.runtime`、`timeline.openEnded`，以及物理外力桩 `setOuterForce` / `setOuterRot`。遇到这些特性时引擎会记录日志并降级跳过，而非崩溃。
3. **DX11 HLSL（SM4/SM5）与 `.rft` 光栅字体**：
   - `src/render/hlsl_glsl.cpp` 目前翻译 D3D9 风格着色器（`pc/*.hlsl`，引擎通过 `s.windowsfeaturelevel="10.0"` 引导脚本选用该路径）；若某作品仅提供 DX11 语法（`cbuffer`、`Texture2D.Sample`）或依赖 `rft3` 光栅外字，仍需补充翻译器与字体加载器。
4. **第三方原生 DLL 与加密/DRM**：
   - `[callnative]` 目前仅桥接 `iarsys64.dll` 的桌面与窗口尺寸接口；依赖 Steamworks、自定义 DRM/非标封包加密或闭源第三方 DLL 的作品无法开箱即用。
5. **macOS 图形后端长期演进**：
   - macOS 宿主当前使用 Cocoa + Legacy OpenGL 2.1（在 Apple Silicon 与 macOS 27.x 上运行稳定且待机功耗极低）。由于苹果已标记 OpenGL 为废弃接口，长期演进目标为迁移至 Metal 或 ANGLE（OpenGL ES → Metal）。
