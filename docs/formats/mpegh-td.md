# MPEG-H LC 时域核心

`ooa_mpegh_td` 是可选的 C++20 源码构建目标。它用 [Ittiam libmpegh](https://github.com/ittiam-systems/libmpegh/tree/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8) 在同一解码上下文中处理 ACELP、TCX、频域帧及其切换。OpenObjectAudio 负责配置筛选、MHAS 分帧、时钟与裁剪、输出检查和 PCM 转换。该目标默认关闭，独立于[原生频域读取器](mpegh-main.md)、`OOA_CAP_MPEGH_FD`、安装版 C ABI 与 Python 包。

## 输入与输出

- 输入限 LC Level 1（`0x0b`），32 kHz 核心，帧长索引 1，一个继承参考布局的声道组。CICP 1 使用一个 SCE，CICP 2 使用一个 CPE。立体声可在同一帧分别使用 FD 与 TD。
- 核心配置允许 `fullBandLpd`，其余附加工具关闭。单个尾随 FILL 可选。接收端延迟补偿、元素位长、配置扩展、预卷、对象、HOA、独立场景及交互均在此目标范围外。[Baseline 的工具限制](https://cdn.standards.iteh.ai/samples/79147/1d6f42f4b1e445aca4417969eb5fa0dd/ISO-IEC-23008-3-2019-Amd-2-2020.pdf#page=10)要求 `core_mode=0`。
- 原始 MHAS 输入支持同步、同步间隙、填充、缓冲信息、主流配置、帧和音频裁剪包。包上限为 65,536 字节，单个 AU 还受后端输入缓冲区容量约束。首帧须独立。相同标签和相同配置的重发保留预测与滤波历史。
- 每声道样本数见下表。输出顺序为中置单声道，或左、右交错。后端交付 24 位有符号 PCM，按整数值除以 2²³ 转为浮点。输出保留滤波器延迟，结束时只交付输入 AU 对应的帧。

| 选项 | 采样率 | 完整 AU | 重采样群延迟 | MHAS 裁剪 |
| --- | ---: | ---: | ---: | --- |
| 默认 `Clock::core` | 32 kHz | 1,024 | 0 | 48 kHz 裁剪量须为 3 的倍数，每 3 点裁去 2 个核心样本 |
| `--output-48k` / `Clock::playback` | 48 kHz | 1,536 | 30 个输出样本 | 支持 0–1,536 中每个整数边界 |

[帧时钟](mpegh.md)使用 48 kHz。48 kHz 输出启用固定版的 [3∶2 重采样器](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_resampler.c#L93-L199)。群延迟仅度量这级转换。按编码顺序完整合成并完成重采样后，按 AU 头部或尾部裁剪。整帧裁掉仍推进解码器和滤波器。32 kHz 输出碰到非整数样本边界时返回错误，此时可选择 48 kHz 输出。

## 本地构建与调用

先核对[上游说明](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/README.md)、[LICENSE](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE)、[LICENSE2](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE2) 和原文件头。将固定提交的 `CMakeLists.txt`、`LICENSE`、`LICENSE2`、`README.md` 及 `decoder`、`test` 下的 C 源文件和头文件按原字节放在独立目录。构建全程使用本地文件。

```sh
cmake -S . -B build-td -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DOOA_BUILD_STREAMS=ON -DOOA_BUILD_IO=OFF -DOOA_MPEGH_TD_SOURCE=/path/to/libmpegh
cmake --build build-td --target ooa_mpegh_td_decode ooa_mpegh_td_tests
ctest --test-dir build-td -R '^ooa\.mpegh_td' --output-on-failure
build-td/ooa_mpegh_td_decode programme.mhas core.f32le
build-td/ooa_mpegh_td_decode programme.mhas playback.f32le --output-48k
```

输出路径须为新文件。JSON 中的 `frames` 为每路实际交付的样本数。`access_units` 包含整帧裁剪的 AU。`td_access_units` 统计至少一路使用 TD 的 AU，`td_channel_frames` 逐路累计使用 TD 的次数。

CMake 消费端在同一源码构建中链接 `ooa_mpegh_td`，包含 [`<ooa/mpegh_td.hpp>`](../../include/ooa/mpegh_td.hpp)。工作线程调用 `TdDecoder::configure` 传入裸配置，逐次调用 `decode` 传入完整裸 AU 和可选的 [`MpeghTruncation`](../../include/ooa/mpegh_stream.hpp)。`TdBlock::td_mask` 第 i 位对应输出声道 i。PCM 视图在下次解码、重配或销毁时失效。遇到错误或跳转后须重配并从独立帧进入。

### 后端来源及分发

[构建配方](../../cmake/MpegHTd.cmake)校验固定提交 `f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8` 的 263 个文件。私有副本在构建目录内保留原署名和许可。配方将指针结构按 8 字节对齐，使用无符号移位组装 Huffman 读数，按需获取全带合成缓冲区和重采样历史指针。原始输入目录保持只读。

该后端仅链接到选择此目标的消费者。标准 SDK 和安装版命令行排除此目标与第三方文件。自行分发链接后的程序时须根据上游许可保留版权、许可条件和免责声明，核对名称使用限制及单独的专利授权条件。

## 验证范围

[合成测试](../../tests/mpegh_td.py)逐样本检查 ACELP 均值能量升一级的 12 dB 变化和 TCX 增益升 28 级的 20 dB 变化。另以单路解码和直接余弦合成核对双路身份、左右互换的 FD/TD 组合、跨帧切换、重采样延迟与裁剪。[C++ 测试](../../tests/mpegh_td_tests.cpp)检查错误后历史失效及重配。

在 macOS arm64 上，[libmpeghe 603275b](https://github.com/ittiam-systems/libmpeghe/tree/603275bb7647cdf8db86dbdf2291495d8fdcfa7f) 将 431 Hz 和 1,751 Hz 技术信号编码为 8 份各 32 AU 的 MHAS。单、双声道分别组合 TD 固定模式或 FD/TD 自动切换，以及 `fullBandLpd` 开关。每个切换序列有 10 个 TD 帧。逐份测试两种时钟的完整序列与头、尾、整帧裁剪序列。

32 组共 1,929,360 个采样值。对照使用同提交原版 `ia_mpeghd_testbench` 的 24 位原始输出，在外部按指定区间切片。Release 逐点相同，ASan/UBSan 构建最大差为 1 个 24 位量化单位。结果验证接入与样本时序。独立解码器对照、标准一致性认证及其他采样率仍待验证。
