# Artemis Engine for macOS 文档索引

## 用户与移植

- [macOS 安装与使用说明](macos.md)：编译、打包 `.app`、直接运行、操作快捷键与常见问题排查。
- [通用 Artemis 作品移植指南](porting-guide.md)：用兼容性预检、一键 `.app` 打包与双向存档同步将任意 Windows Artemis 作品移植到 macOS。
- [《HENPRI》实测与功耗基准](henpri-status.md)：旗舰验证作品的 100% 对齐实测与 Apple M4 功耗数据。
- [双向存档转换器说明](../tools/README-save-converter.md)：Windows ↔ macOS `BOWS`/`BOWG`/`BOWX` 存档转换与校验工具。
- [剩余工作与兼容性边界](remaining-work.md)：已完成里程碑与跨作品已知边界。

## 开发与维护

- [源码导览](engine-reference.md)：从 Mac 窗口入口跟到脚本、渲染、音频与存档。
- [编译和运行测试](../CONTRIBUTING.md) · [引擎维护手册](engine-maintenance.md)
- [存档读写语义](vm-save-semantics.md) · [E-mote 驱动契约](emote-driver-contract.md)
- [在其他宿主里嵌入运行时](embedding.md) · [嵌入示例](../examples/embed/)
- [发布与打包](releasing.md) · [更新记录](../CHANGELOG.md)

历次存档对比、文件格式调查和早期设计见[开发笔记](notes/README.md)。
