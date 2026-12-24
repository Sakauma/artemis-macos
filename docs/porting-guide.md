# 其他 Artemis 作品移植指南

除了已完整验证的《HENPRI》，本仓库的工具也支持检查和打包其他 Windows 版 Artemis Engine 游戏。建议按“静态扫描 → 命令行试跑 → 打包 `.app`”的顺序操作。

## 1. 运行兼容性扫描（`artemis_doctor.py`）

无需编译引擎即可先对游戏目录做一次只读扫描（仅依赖 Python 3 标准库）：

```sh
python3 tools/artemis_doctor.py "/path/to/GameDir"

# 如需导出报告文件
python3 tools/artemis_doctor.py "/path/to/GameDir" --markdown report.md
python3 tools/artemis_doctor.py "/path/to/GameDir" --json report.json
```

脚本会检查 7 个方面：

1. **封包链**：识别 `pf6`（明文）、`pf8`（SHA-1 XOR）或纯散文件目录，以及 `.000–.999` 补丁卷。如果遇到非标准魔数或定制加密壳，引擎无法直接读取。
2. **`system.ini`**：解析 `[WINDOWS]` / `[ANDROID]` 分辨率、启动脚本 `BOOT`、`SAVEPATH`、`TITLE` 和宽高比设置（自动兼容 UTF-8 与 CP932）。
3. **脚本与标签覆盖率**：扫描 `.lua`、`.iet` 和 `.asb` 中用到的 `e:tag` 标签，对照当前仓库已实现的标签表列出缺口及所在脚本。如果缺失的只是自动更新器、主机奖杯等外围标签，通常不影响主线游玩；如果缺失核心演出标签，则需要在 `src/script/lua_tags_*.cpp` 中补齐。
4. **着色器**：D3D9 风格的 `.hlsl` 会由内置翻译器转为 GLSL；如果游戏只有 DX11 着色器（`cbuffer`、`Texture2D.Sample`），需要检查封包里是否同时带有 `pc/*.hlsl` 或移动版 `.glsl`。
5. **E-mote 模型**：统计 `.psb` / `.mmo` 数量与压缩容器（`PSB` / `mdf` / `lzfs`）。若模型触发了 `src/render/emote_features.h` 中未实现的高级通道，运行时会打印日志并跳过对应效果。
6. **音频与视频**：统计 `.ogg`、`.sli` 循环信息、影片容器与编码（WMV3、Theora、H.264 等）以及 `*_m.ogv` 透明通道遮罩影片，同时检查本机 FFmpeg 是否就绪。
7. **原生 `.dll` 调用**：扫描 `[callnative]`。目前引擎内置了 `iarsys64.dll` 窗口接口，遇到 Steamworks、Live2D 或第三方加密 DLL 时会标记出来。

扫描末尾会给出汇总结论：`READY`（可直接打包试玩）、`LIKELY_COMPATIBLE`（有少量非阻塞缺口，建议试跑确认）或 `NEEDS_WORK`（存在封包格式、关键 DLL 或核心标签阻塞）。

## 2. 命令行试跑与排错

先在终端启动游戏并指定临时存档目录，方便直接观察日志：

```sh
bash tools/build-macos.sh
./build-macos/artemis-mac "/path/to/GameDir" --save-dir /tmp/test-saves 2>&1 | tee /tmp/artemis-boot.log
```

排查常用手段：

- **黑屏或卡住**：查看日志里的 `unhandled tag` 或 `lua error`，对照 `artemis_doctor.py` 的报告判断是哪条脚本指令未处理。
- **渲染或掉帧问题**：设置 `ARTC_LAYER_TRACE=1`（打印图层增删改）、`ARTC_FRAME_TRACE=1`（记录慢帧与解码耗时）或 `ARTC_LOG_RENDER_STATE=1`。排查高分屏滤镜问题时可临时设 `ARTC_AUTO_SUPERSAMPLE=0`。
- **多封包目录选错主包**：当目录里有多个 `.pfs` 且命名不固定时，可以直接把目标 `.pfs` 路径作为第一个参数传入：
  ```sh
  ./build-macos/artemis-mac "/path/to/GameDir/main.pfs"
  ```

## 3. 打包成 `.app`（`artemis-pack-macos.py`）

确认运行正常后，用打包脚本生成双击可运行的 `.app`：

```sh
python3 tools/artemis-pack-macos.py "/path/to/GameDir" \
  --name "Game Title" \
  --bundle-libs \
  --install-applications
```

主要选项：

- `--bundle-libs`：把 FFmpeg 等非系统 `.dylib` 一并拷入 `Contents/Frameworks/`，改写为 `@loader_path` / `@executable_path` 相对路径并重签名。不加此项则为轻量模式，仅适合在当前装有 Homebrew FFmpeg 的机器上使用。（注：如果传入的 `artemis-mac` 来自预编译独立发行包、自身已绑定相对路径动态库，打包器会自动启用内置打包，防止生成缺少库的 `.app`。）
- `--install-applications`：打包后额外复制一份到 `~/Applications/`。
- `--output <path>`：指定输出 `.app` 路径或父目录（默认生成在游戏目录下）。
- `--name <name>`、`--bundle-id <id>`、`--version <ver>`：自定义应用名、Bundle ID 与版本号。
- `--icon <path>`：手动指定 `.icns` / `.png` / `.ico` / `.exe` 图标（默认自动从游戏目录的主 `.exe` 提取）。
- `--binary <path>` / `--build-dir <dir>`：指定现成的 `artemis-mac` 二进制或构建目录。
- `--save-dir <path>`：在启动脚本中固定存档路径（默认跟随游戏 `system.ini` 或游戏目录内 `savedata/`）。
- `--os <windows|android>`：指定配置节，默认 `windows`。
- `--dry-run`：只打印解析出的元数据与打包计划，不写文件。

## 4. 自定义存档文件名的转换

大多数 Artemis 作品使用 `system.dat`、`saveg.dat` 和 `save*.dat`。如果某部作品使用了不同的文件名，可以通过参数指定：

```sh
python3 tools/artemis_save_converter.py win2mac "/path/to/win/saves" "/path/to/mac/saves" \
  --system-file sys.dat --global-file global.dat --slot-pattern "slot*.dat"

python3 tools/artemis_save_converter.py inspect "/path/to/saves"
```

需要覆盖非空输出目录时加 `--force`；转回 Windows 存档时如希望保留某份原版 `system.dat` 里的引擎身份字段，可传 `--win-template-system <path>`。详见 [tools/README-save-converter.md](../tools/README-save-converter.md)。
