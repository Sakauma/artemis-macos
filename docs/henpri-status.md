# 《HENPRI》实测记录与 Apple M4 功耗基准

《HENPRI》是本运行时当前完成 **100% 原生对齐实测** 的旗舰参考作品。其他 Artemis Engine 作品请先使用 `tools/artemis_doctor.py` 做移植前兼容性检测，详见[移植指南](porting-guide.md)。

- **测试设备**：Apple M4 MacBook（`Mac16,12`，6E + 4P 核心，16 GB RAM）
- **操作系统**：macOS `27.2.1`（`26B131`），内置 Liquid Retina 显示屏 `2560×1664`（`backingScaleFactor=2`）

---

## 2026-12-10（`4f4bd60` — 原版 Windows 100% 对齐与功耗优化）

本次升级以 `HENPRI.exe` 与 `iarsys64.dll` 逆向分析基线为对照，完成全部关键差异修复并实测通过：

- **未修改 Windows v1.0.2 原版直接启动**：直接挂载未修改的 Windows `pf6` 封包及非连续补丁链（`.000, .010..014, .020, .060, .061`），支持 `000..999` 补丁扫描与散文件优先覆盖；无需重命名补丁或修改 `system.ini` / `first.iet`，默认按 `[WINDOWS] 1600×900` 舞台启动。
- **Retina 超采样与图形渲染对齐**：
  - 默认开启 Retina 自动超采样（`1.60x–1.80x`，可通过 `ARTC_AUTO_SUPERSAMPLE=0` 关闭），修复转场截屏（`[trans]`/`[uitrans]`）与嵌套模糊/色调滤镜（`blur_h`+`blur_v`、`tone`+`blur`）的 1/4 缩放问题；
  - 对齐 Windows 图层 ID 排序（数字段低于字母前缀遮罩如 `zzamask`/`zzlogo`）、零时长转场即时提交与 `ResetScene` 读档防闪烁；
  - 完整支持多字体缓存、内联 `[font]`/`exfont` 富文本样式（字号/斜体/颜色）、默认文字阴影、负 `spacebottom` 行距、`rubyoutline`/`rubyface`、规则转场线性渐变及 HLSL 输出夹紧/防 NaN；
  - 完整支持 `*_m.ogv` 伴生透明遮罩特效影片。
- **音视频与输入对齐**：
  - 实时线程安全（RT-safe）无锁 Apple CoreAudio AudioUnit 渲染，修复全音频 `-3 dB` 居中声像衰减；
  - 1600×900 WMV3 + WMAv2/WMAPro 影片（含 OP `edBFnOj7ui.dat`）自动播放与追帧跳帧；
  - 补齐 AppKit 修饰键（Ctrl 快进、Shift、Alt+Enter）、滚轮键码 `136`/`137`（`HUP`/`HDW`）、F12 键透传，以及 `iarsys64.dll` 窗口尺寸预设桥接。
- **双向无损存档互通（Win ↔ macOS）**：
  - 原生读写 Windows `BOWX`（`system.dat`）、`BOWG`（`saveg.dat`）与 `BOWS`（槽位存档，匹配 Windows FIFO 子对象布局，清理非所属变量库污染）；
  - 通过 `tools/artemis_save_converter.py` 提供 `win2mac` / `mac2win` / `inspect` / `verify --win` 无损双向转换与校验。

### Apple M4 实测功耗（未修改 Windows v1.0.2 原版，默认 Retina `1.80x`）

使用 `powermetrics`（每场景 8 × 1s 采样中位数，`system_idle` 整机 SoC 基准为 **347 mW**），`ARTC_AUTO_SUPERSAMPLE` 与 `ARTC_TEXT_SHADOW` 均保持默认开启，舞台 `1600×900` 渲染至 `2876×1618` 物理帧缓冲（`1.80x` 超采样）：

| 场景（未修改 Windows 原版，默认 `1.80x` Retina） | 进程 CPU% | 进程 Energy Impact | SoC GPU | SoC 总功耗 | 相对待机增量 (ΔSoC) | 内存 RSS | 帧率 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 标题画面静止待机 | **1.6%** | **2.3** | 104 mW | **390 mW** | **+43 mW** | 386.8 MiB | 60.0 FPS |
| 对话阅读静止（多立绘） | **2.1%** | **3.3** | 130 mW | **377 mW** | **+30 mW** | 371.5 MiB | 59.8 FPS |
| 对话阅读静止（含 HLSL `blur_v` + 阴影） | **1.5%** | **2.4** | 143 mW | **414 mW** | **+67 mW** | 475.4 MiB | 60.0 FPS |
| 1600×900 WMV3 + WMAPro OP 自动播放 | **19.7%** | **209.2** | 241 mW | **843 mW** | **+496 mW** | 407.3 MiB | 59.4 FPS |

### 同口径优化对比（基线 `7941535` → 集成 `a0f9b07`，`1280×720` 点窗口）

- **静态阅读 / 标题 / 滤镜（90%+ 游玩时间）**：进程 CPU 占用下降 **19%–30%**（`2.0–2.6%` → **`1.4–2.1%`**），得益于脏版本重绘门控，Retina `1.80x` 连续阅读相对系统待机仅增加 **+30–67 mW**，M4 MacBook 电池续航可达 **12–15 小时以上**。
- **OP 1600×900 WMV3 影片播放**：进程 Energy Impact 下降 **-19.4%**（`257.7` → **`207.6`**），整机 SoC 约 `794–843 mW`。
- **高频快进转场（6 taps/s）**：1.0x Energy Impact 下降 **-33.7%**（`82.8` → **`54.9`**）；Retina 1.60x 在真正全屏着色 **2.56×** 像素的情况下，CPU 占用仍下降 **-20.3%**（`21.7%` → **`17.3%`**）。

---

## 2026-12-03（`19efc2b` — 历史读回验证基线）

- 标题、剧情和菜单的 8 个固定时钟采样帧，与留存画面的哈希全部一致。
- 8 个存档各比较 3 帧，读回后的最低 SSIM 均为 `1.000000`。
- 从槽 03 读档，存入槽 09，退出后重新读回：指定帧的 SHA-256 相同。
- 默认、HEADLESS/NULL、ASan 三组回归各通过 36 项；CGL 回归通过。

[存档测试的详细记录](notes/vm-save-semantics.md#4-验证2026-12-03) · [画面采样脚本](../tools/ab_check.sh) · [CI](https://github.com/Sakauma/artemis-macos/actions)
