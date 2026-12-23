# 第三方组件

| 组件 | 用途 | 作者和许可 |
|---|---|---|
| [Lua 5.1.5](third_party/lua-5.1.5/) | 运行游戏脚本 | Copyright © 1994–2012 Lua.org, PUC-Rio · [MIT](third_party/lua-5.1.5/COPYRIGHT) |
| [stb_vorbis](third_party/stb_vorbis/stb_vorbis.c) | Ogg Vorbis 音频解码 | Sean Barrett · Public domain 或 MIT，见源文件 |
| [stb_image](third_party/stb/stb_image.h) | PNG、JPEG、BMP 图像解码 | © 2017 Sean Barrett · Public domain 或 MIT，见源文件 |
| [stb_truetype](third_party/stb/stb_truetype.h) | 字体度量、字形栅格化 | Sean Barrett · Public domain 或 MIT，见源文件 |
| [bc7decomp](src/render/bc7decomp.cpp) | 解码 E-mote 图集里的 BC7/BPTC 纹理 | Richard Geldreich, Jr.（2020-03-31）· [bc7enc](https://github.com/richgel999/bc7enc)，MIT 或 Public domain，见源文件 |

Lua 的[本地改动](third_party/lua-5.1.5/src/loslib.c)仅在 iOS 上让 `system` 返回 −1，保留 `os.execute` 接口。构建时不编入独立的 `lua` 和 `luac` 命令行程序。

## 外部依赖

- [zlib](https://zlib.net/)：存档、PSB/MDF 和 PNG 截图使用；zlib 许可证。
- [FFmpeg](https://ffmpeg.org/legal.html)：影片播放使用 libavformat、libavcodec、libavutil、libswscale 和 libswresample。许可取决于所用 FFmpeg 的构建配置（LGPL 或 GPL）。Mac 玩家构建需要这些库，纯引擎构建可关闭影片解码。

项目自身的代码采用 [GPL v3](LICENSE)。上表组件随各自的许可分发。
