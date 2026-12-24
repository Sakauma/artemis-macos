# 发布流程

## 发版前检查

1. 确认顶层 `CMakeLists.txt` 的 `project(... VERSION ...)` 与 [CHANGELOG.md](../CHANGELOG.md) 已更新。
2. 按[参与维护说明](../CONTRIBUTING.md)跑完 C++ 回归测试、macOS 离屏 CGL 测试与 Python 工具测试。
3. 在 Mac 上重新构建一次播放器，实测打包 `.app`、播放视频、保存进度并重启读档。
4. 检查打包目录，确保没有混入本地测试用的游戏文件或存档。

## 打包源码归档

`git archive` 只会收入已提交的版本库文件：

```sh
REV="$(git rev-parse --short HEAD)"
PACKAGE="../artemis-macos-$REV.zip"
git archive --format=zip --prefix=artemis-macos/ --output="$PACKAGE" HEAD
unzip -l "$PACKAGE"
shasum -a 256 "$PACKAGE"
```

把压缩包解压到空白目录，按 [macOS 使用说明](macos.md) 编译并跑一遍测试确认无遗漏文件。

## 构建独立预编译工具包

日常本机编译直接运行 `bash tools/build-macos.sh` 即可（产物在 `build-macos/artemis-mac`）。可以用 `file` 和 `otool -L` 检查架构与动态库链接情况：

```sh
file build-macos/artemis-mac
otool -L build-macos/artemis-mac
```

如果要制作发给其他 Mac 使用的预编译工具包（对应 `.github/workflows/release.yml`），建议不要直接打包本机 Homebrew 的 FFmpeg（传递依赖多，且动态库 `minos` 会跟随编译机系统版本抬高），而是先从源码构建锁定 `macOS 12.0` 的精简 LGPL FFmpeg，再做动态库收敛与重签名：

```sh
# 1. 编译仅含 Artemis 所需解码器的 LGPL FFmpeg 7.1.1（5 个 dylib，macOS >= 12.0）
bash tools/build-minimal-ffmpeg-macos.sh --prefix build-ffmpeg-macos --deployment-target 12.0

# 2. 绑定该 FFmpeg 前缀编译 artemis-mac 与 artc
bash tools/build-macos.sh --with-cli --deployment-target 12.0 --ffmpeg-prefix build-ffmpeg-macos

# 3. 组装归档目录并重定位 lib/*.dylib、清除本机路径、完成 ad-hoc 签名校验
STAGE="dist/artemis-macos"
mkdir -p "$STAGE/bin"
cp build-macos/artemis-mac build-macos/artc "$STAGE/bin/"
python3 tools/artemis-pack-macos.py --bundle-standalone "$STAGE"
```

发布二进制归档时，随包附上 [LICENSE](../LICENSE) 和 [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)，并在另一台未装 Homebrew 的 Mac 上验证启动。
