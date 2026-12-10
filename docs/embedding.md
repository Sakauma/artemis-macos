# 嵌入运行时

`artemis::core` 是一个 C++17 静态库。宿主负责窗口、GL 上下文、输入和帧循环，`EngineContext` 管理游戏资源、Lua、脚本执行器、图层与音频。

<a id="cmake-consumer"></a>

## 接入 CMake 项目

直接把源码作为子目录加入：

```cmake
add_subdirectory(third_party/artemis-runtime)
target_link_libraries(my_host PRIVATE artemis::core)
```

子项目默认只生成库，CLI、Mac 播放器和 JNI 目标默认关闭。图形与音频后端可以在父项目中选择，见下表。

也可以安装库后使用 `find_package`：

```sh
cmake -S . -B build-lib -DARTC_BUILD_MAC_HOST=OFF -DARTC_ENABLE_FFMPEG=OFF
cmake --build build-lib --parallel 4
cmake --install build-lib --prefix "$PWD/build-lib/install"
cmake -S examples/embed -B build-example -DCMAKE_PREFIX_PATH="$PWD/build-lib/install"
cmake --build build-example --parallel 4
```

下面是无窗口宿主的启动代码。[完整示例](../examples/embed/)还会打印舞台尺寸。

```cpp
#include "core/engine_context.h"

int main(int argc, char** argv) {
    if (argc < 2) return 2;

    artc::EngineContext engine;
    if (!engine.Open(argv[1], "windows", {}, argc > 2 ? argv[2] : "")) return 1;
    if (!engine.Start(false)) return 1;
    return 0;
}
```

第一个参数是游戏目录或包文件。第二个参数可选，用来单独指定存档目录。`"windows"` 选择游戏配置节。

<a id="session-ownership"></a>

## 启动和关闭会话

交互宿主按以下顺序启动：

1. `Open(data_dir, os_id, key, save_dir)` 打开包链、配置和音频，准备图层对象。
2. 创建窗口并使 GL 上下文处于 current 状态。
3. `Start(true)` 初始化 GL 资源与 Lua，安装需要的宿主回调。
4. `BootFramework(false)` 运行游戏启动脚本并接好跳转、调用和返回。
5. 窗口销毁前调用 `Shutdown()`，此时 GL 上下文仍需有效。

`Open` 在已经打开时保留原有资源。要换游戏，先 `Shutdown`。`ResetSession` 只删除 Lua 和脚本执行器，保留包、音频和合成器；重新开始会话时再调用 `Start` 与 `BootFramework`。

所有引擎操作在宿主的同一线程或同一把锁下执行。`Current / SetCurrent` 是旧 JNI 接口使用的非拥有引用，不负责线程同步。

帧循环参考 [Mac 宿主](../src/host/mac_main.mm) 的 `Tick`、`DrainQueued` 和 `Step`：

- 送入鼠标、键盘事件，调用 `RunEnterFrame`。
- 排空标签队列，执行剧情，遇到等待态停下。`PopQueuedTag` 取出的标签已过滤过，重新派发时用 `DispatchTag(..., false)`。
- 调用合成器 `Update`，提交待上传的解码结果，再决定是否绘制。
- 完成绘制、交换缓冲，调用 `EndFrame` 清除本帧输入边沿。

对话框通过同步回调交给宿主；未设置回调时按取消处理。

<a id="backend-selection"></a>

## 选择图形和音频后端

| 选项 | 值 | 默认选择 |
|---|---|---|
| `ARTC_GRAPHICS_BACKEND` | `AUTO / HEADLESS / GLES / DESKTOP_GL` | Android、iOS 为 GLES；桌面核心为 HEADLESS |
| `ARTC_AUDIO_BACKEND` | `AUTO / OPENSL / APPLE / NULL` | Android 为 OPENSL，iOS 为 APPLE，桌面核心为 NULL |
| `ARTC_GLES_TARGET` | 已存在的 CMake target | 宿主提供的 EGL/GLES 头文件与库 |
| `ARTC_ENABLE_FFMPEG` | `ON / OFF` | ON，找到依赖后启用 |
| `ARTC_REQUIRE_FFMPEG` | `ON / OFF` | OFF；设为 ON 后缺依赖会终止配置 |

Mac 播放器单独编译桌面 OpenGL 路径，音频需显式选 `APPLE`。[Mac 构建脚本](../tools/build-henpri-macos.sh)已经设置这些选项。

提供 ANGLE 的宿主可以把 `ARTC_GLES_TARGET` 指向自己的接口 target，让上下文、头文件和链接库来自同一套实现。不指定时，Android 使用系统 EGL/GLES，其他 GLES 构建查找 `unofficial-angle`。

原生构建通过 pkg-config 查找 FFmpeg。交叉编译可传入 `FFMPEG_FOUND`、`FFMPEG_INCLUDE_DIRS` 和 `FFMPEG_LIBRARIES`；配置输出会显示解码器是否启用。

<a id="host-provided-audio"></a>

### 使用宿主的音频输出

在 `Open` 前通过 `SetAudioFactory` 提供 `Audio` 子类：

```cpp
engine.SetAudioFactory([] {
    return std::make_unique<MyAudio>();
});
```

子类实现 `Play / PlayStream / Stop / SetVolume / SetPan`，并根据播放状态回答 `IsPlaying / PlaybackMs / DurationMs`。`[wait se=]` 和声音结束回调使用这些查询。

<a id="android-host-contract"></a>

## Android 宿主接口

Android 目标保留 NativeActivity 与 JNI 入口，产物名称为 `libartemis.so`：

```sh
cmake -S . -B build-android \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-21 \
  -DARTC_BUILD_JNI=ON -DARTC_BUILD_CLI=OFF -DARTC_ENABLE_FFMPEG=OFF
cmake --build build-android --parallel 4
python3 tools/check_android_exports.py build-android/libartemis.so \
  --nm "$ANDROID_NDK/toolchains/llvm/prebuilt/$NDK_HOST_TAG/bin/llvm-nm"
```

`ANDROID_NDK` 指向 NDK 安装目录，`NDK_HOST_TAG` 取该目录下实际的宿主工具链名，例如 `darwin-x86_64` 或 `linux-x86_64`。

JNI 实现在 [jni_bridge.cpp](../src/jni/jni_bridge.cpp)。`OnReadyPlayAssetDelivery` 的 String 与三个 int 重载分别用 `RegisterNatives` 绑定；音频暂停同时保留旧 C 名称和 `artemis::CSoundDevice` 的 C++ 符号。

<a id="android-window-and-session-recovery"></a>

### 重建窗口

普通窗口替换只释放 EGL surface，现有 context 暂时绑定 parking pbuffer。Lua、剧情位置、图层和字形图集随会话保留。暂停时停止游戏时钟、清理输入；恢复时重新设置 swap interval 并强制重绘。真正的 `EGL_CONTEXT_LOST` 会暂停渲染，当前没有无损重建 GL 资源的路径。

<a id="verification-status"></a>

### 设备测试

Android 构建与导出检查通过，当前尚无设备游玩记录。`EmulateKeyEvent`、`OnFinishVideo` 仍是日志处理，`ExecuteTag` 使用 DebugBridge 会话。[原宿主接入记录](https://github.com/Sakauma/artemis-macos/blob/22af589/docs/embedding.md)保留了 Tyranor-Next 的加载路径、方法签名与音频桥细节。

<a id="reproducible-checks"></a>

## 测试嵌入项目

`tests/embedded_consumer` 用共享库消费核心，检查最终链接和子项目默认目标：

```sh
cmake -S tests/embedded_consumer -B build-consumer -DARTC_ENABLE_FFMPEG=OFF
cmake --build build-consumer --parallel 4
(cd build-consumer && ctest --output-on-failure)
```

完整核心测试见[贡献指南](../CONTRIBUTING.md)。Mac 离屏 GL 测试使用 `ARTC_TEST_CGL=ON`。
