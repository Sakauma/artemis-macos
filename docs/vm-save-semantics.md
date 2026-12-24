# 存档读写

Mac 版写出的槽位文件以 `BOWS` 开头。文件里有剧情变量、文字、图层和脚本位置；其中编号 200 的字段还保存了一份 ARCV v2 检查点。这两部分在同一个文件里。

读自己写的档时，运行时优先用 ARCV 检查点。原版存档没有这个字段，就按 BOWS 里的原生字段恢复；早期 Mac 版写的 ARCV 文件也仍然能读。如需把 Mac 版存档转回 Windows 原版读取，可用 `tools/artemis_save_converter.py mac2win` 剥离字段 200 并重建 BOWS 子对象目录。

## 为什么读档后还要再点一句

只恢复画面，能得到一张看起来正确的截图，但剧情可能停在错误的等待状态。加载时要先恢复脚本光标和调用栈，然后才调用游戏的 `onLoad`，让脚本自己重新建立点击和计时等待。直接沿用保存时的等待状态，曾经导致读档后文字出现了，人物表情却不再更新。

这部分代码在 [LuaEngine::SaveSnapshot / LoadSnapshot](../src/script/lua_engine.cpp)、[ASB runner](../src/script/asb_parser.cpp) 和 [native_save.cpp](../src/save/native_save.cpp)。改动后用同一场景存档、退出、重开，既对比画面，也检查下一句能否正常推进。

[2026-12-03 读回测试](henpri-status.md) · [原始排查记录和字段说明](notes/vm-save-semantics.md)
