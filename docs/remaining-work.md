# 已知局限与后续工作

## 已完成节点

- **2026-12 初**：修复读档时脚本光标与等待状态的恢复顺序，解决读档后立绘表情停滞的问题。
- **2026-12-10（`4f4bd60`）**：支持直接挂载未修改的《HENPRI》Windows v1.0.2 目录，补齐 Retina 超采样、嵌套模糊滤镜、规则转场、多字体与 `ruby` 排版、`*_m.ogv` 透明视频、CoreAudio 独立线程送流、`iarsys64.dll` 窗口接口及 Win ↔ macOS 存档转换。
- **2026-12-24（v3）**：补齐 GPU YUV420P 视频着色器、字形图集单页 LRU 回收、GPU 纹理共享去重、BC7/DXT 并行解码、游戏目录移动后位置记忆，以及锁定 `macOS 12.0` 的精简 LGPL FFmpeg 独立发行构建。

早期记录：[11 月检查清单](notes/remaining-work.md) · [读档修复经过](notes/vm-save-semantics.md) · [《HENPRI》实测记录](henpri-status.md)

## 待补充或需按作品适配的部分

将运行时用于其他未经实测的 Artemis 作品时，主要还有以下几类缺口：

1. **未覆盖的脚本标签与 Lua 接口**：引擎已实现 130 余个常用标签，但不同年份或分支版本的作品可能调用额外的 `e:tag` 动词或 `e:*` 方法。建议先跑 `python3 tools/artemis_doctor.py <game-dir>` 查看缺失列表。
2. **E-mote 高级通道**：内置 E-mote（`.psb`/`.mmo`）播放器支持常规立绘动画，但 `src/render/emote_features.h` 里列出的少数特性（`meshCombine.fallback`、`timeline.openEnded`、`setOuterForce` / `setOuterRot` 外力接口）尚未实现，遇到时会打印日志并降级跳过。
3. **DX11 着色器与 `.rft` 光栅字体**：`src/render/hlsl_glsl.cpp` 目前只翻译 D3D9 语法（`tex2D` 等）；如果游戏只提供 DX11 语法（`cbuffer`、`Texture2D.Sample`）或使用 `rft3` 位图外字，需要补充对应实现。
4. **第三方原生 `.dll` 与定制加密**：`[callnative]` 目前仅实现了 `iarsys64.dll` 的窗口尺寸查询与调整；接入了 Steamworks、定制加密壳或其他闭源 `.dll` 的作品无法直接运行。
5. **图形后端迁移**：macOS 端目前使用 Cocoa + OpenGL 2.1，在 Apple Silicon 上运行稳定且功耗很低；长期可考虑迁移到 Metal 或 ANGLE。
