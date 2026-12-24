# 发布

## 准备版本

更新 [CHANGELOG.md](../CHANGELOG.md)，提交要发布的代码，跑完[回归测试](../CONTRIBUTING.md)（包含 C++ CTest、CGL 合成测试与 Python 工具测试）。在 Mac 上用该提交重新构建，试一次打包 `.app`、存档、退出和读档。

版本号在顶层 `CMakeLists.txt` 的 `project(... VERSION ...)` 中。发布说明写明提交号、Mac 配置和 FFmpeg 版本。

> **分发原则**：任何源码包、二进制包或 `.app` 发行物中都**严禁**包含商业游戏资源、封包、脚本、图标或个人存档。

## 打源码包

在仓库根目录运行：

```sh
REV="$(git rev-parse --short HEAD)"
PACKAGE="../artemis-macos-$REV.zip"
git archive --format=zip --prefix=artemis-macos/ --output="$PACKAGE" HEAD
unzip -l "$PACKAGE"
shasum -a 256 "$PACKAGE"
```

`git archive` 只打包已提交的文件。检查清单里有构建与移植脚本、`LICENSE` 和 `THIRD_PARTY_NOTICES.md`，再把包解到新目录，按 [macOS 使用说明](macos.md) 编译并跑一遍测试。

## 提供编译好的程序

默认播放器产物在 `build-macos/artemis-mac`（由 `bash tools/build-macos.sh` 生成；旧脚本 `tools/build-henpri-macos.sh` 保留向后兼容，输出到 `build-henpri/artemis-mac`）。先检查架构和动态库：

```sh
file build-macos/artemis-mac
otool -L build-macos/artemis-mac
```

若需要面向本机其他目录或未安装 Homebrew FFmpeg 的 Mac 制作独立运行环境，可结合 `tools/artemis-pack-macos.py --bundle-libs`（用户自行对合法拥有的游戏目录本地打包；切勿分发包含商业游戏数据的 `.app`）。构建跨系统分发的预编译工具包归档时（参见 `.github/workflows/release.yml`），建议先运行 `bash tools/build-minimal-ffmpeg-macos.sh --prefix build-ffmpeg-macos --deployment-target 12.0` 编译精简 LGPL FFmpeg，再通过 `bash tools/build-macos.sh --with-cli --deployment-target 12.0 --ffmpeg-prefix build-ffmpeg-macos` 与 `python3 tools/artemis-pack-macos.py --bundle-standalone <stage-dir>` 收敛签名，确保归档内全部 Mach-O 的最低系统版本锁定在 `12.0` 且不含多余第三方库。分发独立运行时二进制时，请在另一台 Mac 上验证，写明依赖版本，并随包保留 [LICENSE](../LICENSE) 和 [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)。
