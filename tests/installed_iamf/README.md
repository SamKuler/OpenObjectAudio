# IAMF/OAR C++ SDK 安装验证

实验性 IAMF/OAR 套件通过 `OpenObjectAudioIamf::iamf` 提供 [IAMF 适配器](../../docs/formats/iamf-oar.md#适配器)（`IamfReader`）、[OAR 渲染器](../../docs/formats/iamf-oar.md#oar-渲染器)（`OarRenderer`）、[播放游标](../../docs/formats/iamf-oar.md#播放游标)（`IamfPlaybackCursor`）及其使用的场景类型。libiamf、liboar 及其双耳渲染器、Abseil 是共享库内部的静态后端，不导出符号。宿主使用与共享库匹配的目标架构、C++ 编译器、标准库和 ABI 选项。

套件在配置 `OOA_OAR_PREFIX` 与 `OOA_IAMF_PREFIX` 时构建，两个前缀分别来自 [OAR](../../third_party/oar/README.md) 与 [libiamf](../../third_party/iamf/README.md) 的固定配方。`OpenObjectAudioIamf_NOTICES_DIR` 指向依赖来源、补丁、收据与许可。

```cmake
find_package(OpenObjectAudioIamf 0.3.0 EXACT CONFIG REQUIRED)
target_link_libraries(my_iamf_client PRIVATE OpenObjectAudioIamf::iamf)
```

本工程在迁移后的安装目录中运行 `ooa.installed_iamf`：用仓库的[码流写出器](../fixtures/iamf_stream.hpp)生成 LPCM IAMF 流，经安装的 `IamfReader` 解出元素 PCM 与场景帧，再由安装的 `OarRenderer` 渲染到 5.1 与双耳，核对信号身份、+110° 声源落在左环绕、左耳更响、输出有限，以及双耳尾部的长度。Windows 上测试把安装目录的 `bin` 加到 `PATH` 前端（需要 CMake 3.22）。

游标测试使用[可伸缩声床](../fixtures/iamf_scalable.hpp)。侧方和后方信号在立体声层相消，切换到 7.1.4 时，从第 173 个样本位置起逐路核对源信号。再跳转到第二帧的耳机输出，核对立体声层、读取位置和排空状态。

单向读取分别验证 7.1 到 7.1.4 的换层和两个立体声呈现间的切换。后者每次最多读 97 字节，在样本位置 113 和 967 切换呈现，按每组呈现的原始 16 位信号核对双声道输出。切换期间输入的字节偏移保持不变。

多路读取使用三个独立的立体声呈现，每次最多读 59 字节。三个时间单元轮换子流写入顺序。游标按 102、100、101 的请求顺序同时输出三组 PCM，首裁 17、末裁 23 后每声道有 1400 个样本。在第 127 个样本位置切换单路选择，继续逐样本核对三组输出的顺序、信号与读头位置。

[外部双耳滤波器](../../docs/formats/iamf-oar.md#外部双耳滤波器)用独立的合成 FIR 验收。左耳直通 ACN 0，右耳延迟 15 个样本并乘以 −0.5。创建后释放系数，再执行 `reset()`，逐样本核对解码出的对象信号与两耳 PCM，包含跨帧历史和尾部。

```sh
cmake -S tests/installed_iamf -B /tmp/iamf-consumer -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="/path/to/relocated SDK"
cmake --build /tmp/iamf-consumer
ctest --test-dir /tmp/iamf-consumer --output-on-failure
```

[`tools/build_sdk.py`](../../docs/SDK_BUILD.md) 在完整配置中迁移安装目录后自动运行本工程。
