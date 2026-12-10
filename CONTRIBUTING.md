# 贡献指南

遇到 Bug、发现文档错误、想适配新的 Artemis Engine 作品或改进工具链，都欢迎开 Issue 或提交 PR。

> **净室要求**：请勿在 Issue、PR、测试或提交记录中附上任何商业游戏文件、`.pfs` 封包、游戏脚本、游戏图标、受版权保护的文本或个人存档。所有自动化测试必须使用纯合成夹具。

## 报错

请说明触发步骤、预期行为和实际结果，并附上：

- Mac 型号、macOS 版本；
- 仓库提交号、游戏名称与补丁版本；
- `python3 tools/artemis_doctor.py <game-dir>` 摘要（可删去个人路径）；
- 启动命令或编译/运行日志片段。

常见问题可先查阅 [macOS 使用说明](docs/macos.md) 与 [通用移植指南](docs/porting-guide.md)。

## 修改代码与运行测试

一次 PR 尽量聚焦一个问题，说明根因与验证结果。修复 Bug 或新增特性时请补充对应的回归测试；涉及画面、音频、输入或存读档的改动请在本地实测确认。

### 1. 构建并运行 C++ 回归套件（跨平台，无需游戏数据）

准备 CMake 3.16+、C++17 编译器和 zlib 开发文件，在仓库根目录执行：

```sh
cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Release -DARTC_BUILD_TESTS=ON -DARTC_BUILD_MAC_HOST=OFF
cmake --build build-test --parallel 4
ctest --test-dir build-test --output-on-failure
```

在 macOS 上如需同时运行 Apple CoreAudio、FFmpeg 解码与离屏 CGL 合成器回归测试：

```sh
cmake -S . -B build-macos-test -DCMAKE_BUILD_TYPE=Release \
  -DARTC_BUILD_TESTS=ON -DARTC_AUDIO_BACKEND=APPLE -DARTC_TEST_CGL=ON
cmake --build build-macos-test --parallel 4
ctest --test-dir build-macos-test --output-on-failure
```

### 2. 运行 Python 工具链测试（100% 合成夹具）

CTest 在检测到 `python3` 时会自动执行主要工具测试，也可以单独运行（`PYTHONDONTWRITEBYTECODE=1` 避免产生 `__pycache__`）：

```sh
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_artemis_doctor.py
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_artemis_packager.py
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_save_converter.py
PYTHONDONTWRITEBYTECODE=1 python3 tools/test_emote_validation.py -v
```

### 3. 构建 macOS 播放器

```sh
bash tools/build-macos.sh
```

测试夹具说明见 [tests/data/README.md](tests/data/README.md)，代码入口见 [源码导览](docs/engine-reference.md)，维护约定见 [引擎维护手册](docs/engine-maintenance.md)。

修改命令、参数或行为时请同步更新对应文档；引入第三方代码时请在 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 中登记来源与许可证。
