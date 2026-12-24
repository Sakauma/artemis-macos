# 参与维护

遇到 Bug、文档疏漏，或是想适配其他 Artemis Engine 游戏，欢迎提 Issue 或 PR。

测试与排查统一使用构造数据，不要在 Issue、PR 或提交记录中附带游戏本体文件、脚本或个人存档；贴运行日志前请删去个人路径与台词正文。

## 反馈问题

提 Issue 时建议附上：

- Mac 型号、macOS 版本与当前仓库 commit；
- 游戏名称、补丁版本，以及 `python3 tools/artemis_doctor.py <game-dir>` 的输出摘要；
- 复现步骤、预期结果与实际现象，以及终端报错或日志片段。

常见构建和运行问题可以先查 [macOS 使用说明](docs/macos.md) 与 [其他作品移植指南](docs/porting-guide.md)。

## 运行测试

所有自动化测试都不依赖商业游戏文件。准备 CMake 3.16+、C++17 编译器和 zlib 开发头文件，在仓库根目录运行：

```sh
cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Release -DARTC_BUILD_TESTS=ON -DARTC_BUILD_MAC_HOST=OFF
cmake --build build-test --parallel 4
ctest --test-dir build-test --output-on-failure
```

在有图形会话的 Mac 上，可以一并打开 Apple CoreAudio、FFmpeg 与离屏 CGL 合成器测试：

```sh
cmake -S . -B build-macos-test -DCMAKE_BUILD_TYPE=Release \
  -DARTC_BUILD_TESTS=ON -DARTC_AUDIO_BACKEND=APPLE -DARTC_TEST_CGL=ON
cmake --build build-macos-test --parallel 4
ctest --test-dir build-macos-test --output-on-failure
```

Python 工具测试会在 CTest 中自动运行，也可以单独执行（加 `PYTHONDONTWRITEBYTECODE=1` 避免在目录里留下 `__pycache__`）：

```sh
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_artemis_doctor.py
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_artemis_packager.py
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_save_converter.py
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_emote_validation.py -v
```

构建 Mac 播放器：

```sh
bash tools/build-macos.sh
```

## 提交修改

一个 PR 尽量只处理一件事，写清楚原因和验证方式。修 Bug 或加功能时补上对应的回归测试；改动涉及画面、声音、输入或存档时，最好也在本地进游戏实际点一遍。

代码结构见 [源码导览](docs/engine-reference.md)，内部约定见 [引擎维护笔记](docs/engine-maintenance.md)，测试资源生成方式见 [tests/data/README.md](tests/data/README.md)。如果改了命令行参数或行为，顺手同步文档；引入第三方代码时在 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 记下来源与许可证。
