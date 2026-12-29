# 宿主示例

这些示例只使用安装后的 `ooa/ooa.h` 和 `OOA::ooa` 共享库目标。默认仅启用 C 编译器，程序通过标准输入输出文件接口读取数据、打印统计，全程无声执行。

## 构建

先按 [宿主接口](../docs/HOST_API.md) 构建并安装 OOA 0.3.0，再从源码仓库根目录执行：

```sh
cmake -S examples -B /tmp/ooa-examples \
  -DCMAKE_PREFIX_PATH=/path/to/ooa-install
cmake --build /tmp/ooa-examples
```

SDK 安装时把本目录的工程与源码一并装到 `share/OpenObjectAudio/examples`，可以直接以它为源码目录构建；也可复制本目录和上一级的 `VERSION` 文件并保留相对位置，给 `CMAKE_PREFIX_PATH` 指定 SDK 安装前缀即可。Windows 上（CMake 3.21 及以上）构建后把 `ooa.dll` 复制到程序旁。原生 AC-3 和 E-AC-3 解码需要 KISS FFT，完整 JOC 场景还需要 ETSI 表，合成场景渲染需要 libear。MOV、MP4 与 Matroska 的选轨和解封装见[原生文件读取](../docs/SDK_BUILD.md#原生文件读取)。缺失后端时示例报告 `OOA_UNSUPPORTED` 并以非零状态退出。

## 能力查询

```sh
/tmp/ooa-examples/ooa_c_capabilities
```

打印一行 JSON，列出编译时头文件的 ABI、实际加载库的路径、ABI 与版本，以及各模块是否可用。示例请求 ABI 1.1 的查询入口，旧库对未知能力返回 `OOA_UNSUPPORTED` 时，相应字段为 `false`。取接口表或查询失败时以非零状态退出。SDK 验包用它核对包内库与记录是否一致。

ABI 1.8 分别报告三项 DTS 能力。

- `dts_decode` 和 `dts_fixed_heights` 分别表示 [DTS 声道解码](../docs/formats/dts.md)和 48 kHz 固定四路高度的 7.1.4 解码。两项均由 `read` 和 `full` SDK 提供。要确认某一帧是否还原了四路高度，读取 `dts_frame_info` 返回的 `standard_heights`。
- `dts_uhd_objects` 表示 [DTS-UHD 的 XLL 点对象读取](../docs/formats/dts-uhd-objects.md)。四种 SDK 配置均提供这项能力，直接用 CMake 构建时由 `OOA_BUILD_STREAMS` 控制。创建读取器时显式选择 `OOA_DTS_UHD_OBJECTS`。

[`c_dts.c`](c_dts.c) 展示 4 KiB 分块读取、保留未消费后缀、排空和场景帧释放。参数 `bed` 选择兼容声道，`objects` 选择 DTS-UHD 的 XLL 点对象。

使用 `ooa_c_dts input.dts xll` 读取无 Core 的[独立 XLL](../docs/HOST_API.md#独立-xll-声道床)。示例查询 ABI 1.25 的能力并统计等待静音和换流淡入的访问单元。启用 `OOA_BUILD_STREAMS` 即可解码。

原生 Core 构建用 `ooa_c_dts input.dts core` 输出帧和样本统计。双单声道流在 ABI 1.41 起使用 `mono-a` 或 `mono-b` 选取节目。总样本数包含单独列出的片尾对齐样本。ABI 1.46 起，遇到[内嵌 Core 分片](../docs/formats/dts.md#内嵌-core-分片)时，示例会分别列出物理 AU 数和交付帧数。ABI 1.47 的混音示例按各路共同边界统计交付帧。

ABI 1.42 起，`core`、`mono-a`、`mono-b` 和 `xll` 后可追加 [ExSS 节目编号](../docs/HOST_API.md#exss-0-节目选择)。例如 `ooa_c_dts input.dts core 1` 解码第二个节目的兼容声道，首帧报告节目与资产编号。

ABI 1.43 起，`ooa_c_dts input.dts mix 0` 按第一个节目的[多资产混音规则](../docs/HOST_API.md#exss-0-多资产混音)解码。首帧报告主资产编号与活动资产掩码。需要原生 Core 和各路音频对应的解码器。ABI 1.44 起，可用 `ooa_c_dts input.dts mix 0 35` 请求 35% 的混音前压缩，示例打印首帧系数来源。ABI 1.45 起，含 XLL 的混音还会列出首帧使用兼容声道、等待静音及淡入的各资产掩码。ABI 1.49 起，示例在 `mix` 模式下启用 [异频混音，1.94 起支持同族内最高 16 倍转换](../docs/formats/dts.md#异频资产)，发生转换时打印以输出样本计的滤波前瞻。

包含 LBR 表的构建可用 `ooa_c_dts input.dts express` 读取单节目 [DTS Express](../docs/HOST_API.md#原生-dts-express) 裸流。ABI 1.24 起，在 `express` 后追加 0 至 7 的节目索引。例如 `ooa_c_dts input.dts express 0` 选择第一个节目。ABI 1.40 起，使用 `ooa_c_dts input.dts express-stereo 0` 读取该节目中单独编码的左右混音。

用 `--with-dts-ace` 构建时，`ace` 选择 ABI 1.23 的 [DTS-UHD 声道混合](../docs/HOST_API.md#dts-uhd-ace-声道混合)。示例打印前瞻样本数及角色已知的信号掩码。

读取 DTS-HD 混合场景时，`mode1` 选择 ABI 1.13 的 [Mode 1 v1](../docs/formats/dts.md#dts-hd-mode-1-v1)，`hd-objects` 选择 ABI 1.14 的 [HD Objects v1](../docs/HOST_API.md#dts-hd-objects-v1)。后者还可读取 5.1 单点和 7.1.4 Mode 0 双点。ABI 1.15 库报告支持[扩展对象源](../docs/HOST_API.md#dts-hd-扩展对象源)时，示例自动启用 D0 前方三分量和 D4 五点，打印首帧的声明数、交付点数与位置估算掩码。

示例按折叠方式统计 AU 数。位置估算与混合折叠使用近似增益。D0 三分量由一条声明交付中置、左、右三个独立点，宿主按位置识别各分量。

```sh
/tmp/ooa-examples/ooa_c_dts input.dts
/tmp/ooa-examples/ooa_c_dts input.dts bed
/tmp/ooa-examples/ooa_c_dts input.dts mode1
/tmp/ooa-examples/ooa_c_dts input.dts hd-objects
/tmp/ooa-examples/ooa_c_dts input.dtsuhd objects
/tmp/ooa-examples/ooa_c_dts input.dtsx ace
```

## DTS-UHD 对象播放队列

[无声播放示例](dts_playout.cpp)使用 Full SDK 的 C 接口。配置示例工程时加 `-DOOA_BUILD_PLAYOUT_EXAMPLE=ON`，启用 C++20 和线程库。

```sh
/tmp/ooa-examples/ooa_dts_psr_playout input.dtsuhd 7.1.4 2880000 64 2 --paced
cat input.dtsuhd | /tmp/ooa-examples/ooa_dts_psr_playout - 7.1.4 auto 64 2 --paced
/tmp/ooa-examples/ooa_dts_psr_playout input.dtsuhd 5.1 auto 127 3 --compare reference.f32
```

参数依次为 48 kHz DTS-UHD XLL 对象裸流、布局、总帧数、回调周期帧数与预存周期数。输入路径可用 `-` 读取标准输入。总帧数用 `auto` 表示读到流结束，填正整数时额外核对总长度。第一例核对 60 秒音频。省略 `--paced` 时按最快速度消费。此时可加 `--compare` 在每次回调后逐位核对交错 float32 数据，字节序与宿主一致。

工作线程分块读取、解码和渲染。[播放队列](pcm_periods.hpp)一次发布当前访问单元内所有完整周期。回调每次取一个周期，`Delivery.samples` 计有效的交错浮点值，结尾余位填静音。读空后保留进度，重新预存到门槛再继续。收到流结束信号后直接交付剩余音频。输入或比较失败时程序停止并回收工作线程。

`primed` 为启动门槛，`ready_at_start` 为开钟时已就绪的周期数。`underruns` 计读空，`buffering_periods` 计读空后已有完整周期、仍在预存时的静音，`missed_periods` 计回调跨期。分位数取最近 65,536 次观测，最大值和计数覆盖全程。独立构建的 `allocations_in_callback` 为 `null`。详见[计时与测试口径](../docs/formats/dts-uhd-objects.md#按输出周期交付-pcm)。

## TrueHD 兼容呈现与第四呈现

```sh
/tmp/ooa-examples/ooa_c_truehd music.thd base
/tmp/ooa-examples/ooa_c_truehd input.thd signals
/tmp/ooa-examples/ooa_c_truehd input.thd 7.1.4
/tmp/ooa-examples/ooa_c_truehd input.thd binaural
```

[`c_truehd.c`](c_truehd.c) 最低要求 ABI 1.7，按 4 KiB 读取连续 FBA 裸流，统计采样率、访问单元、有效帧、通道数和最大绝对值。

- `signals`（默认）读取第四呈现的原始信号。示例通过 `OOA_CAP_TRUEHD_DECODE` 查询 ABI 1.110 引入的 `OOA_TRUEHD_FOURTH_96K`。支持时可读取 48 和 96 kHz，旧库沿用 48 kHz。
- `base` 读取兼容呈现 2，允许复制低阶音频。示例独立查询 `OOA_TRUEHD_NATIVE_RATES`，支持时可读取 44.1 和 48 kHz 及各自的两倍、四倍采样率。
- `7.1.4` 将第四呈现渲染到 12 路扬声器。示例单独向 `OOA_CAP_TRUEHD_RENDER` 查询 `OOA_TRUEHD_RENDER_96K`（ABI 1.111）。支持时启用 48 和 96 kHz，旧库沿用 48 kHz。96 kHz 下，OAMD 内部偏移、块偏移和渐变按 48 kHz 时基换算。示例采用默认时序，要求 Evolution 外层偏移为零且省略覆盖时长。
- `binaural` 仅渲染 48 kHz 第四呈现。双耳统计补偿滤波延迟并截去节目结束后的余响。

对于已确认将零外层偏移省略的编码器，可在渲染选项后传入 `--assume-au-offset`。

MKV、MP4 选轨示例见 [TrueHD 文件工具](../docs/formats/truehd.md#文件工具与容器)。

## 裸流解码

```sh
/tmp/ooa-examples/ooa_c_decode tests/c_api_mono.ac3
/tmp/ooa-examples/ooa_c_decode tests/c_api_room.ec3
/tmp/ooa-examples/ooa_c_decode --scene --chunk-size 7 tests/c_api_room.ec3
```

输入为裸 AC-3/E-AC-3 同步帧流。默认 `base` 输出统计来自基础声道 PCM；`--scene` 请求 `OOA_COMPLETE_SCENE`，统计来自已重构并绑定的对象场景信号。信号数量由文件和处理意图决定，信号尚未渲染为目标扬声器输出。MP4、Matroska 等容器可使用库配套的 `ooa` CLI。

`--chunk-size N` 设置每次文件读取的字节数，默认 4096。示例保留未接受的输入，遇到 `OOA_NEED_OUTPUT` 时接收帧、处理配置事件，再重投剩余字节；读块边界无需对齐同步帧。首个配置沿用创建 epoch，后续配置使用新 epoch，并确认实际 `config_id`。文件结束后调用 `decoder_finish`，继续接收配置事件和滤波尾部，直到 `OOA_END`。每个交付帧在统计完成后释放。

输出包含：

- `config`：配置 ID、epoch、采样率、信号数量和元素数量。
- `signal`：当前配置下每路信号的 ID、样本总数和绝对峰值。
- `summary`：处理意图、接受字节数、配置与交付帧数量、PCM 时间帧总数、所有信号的标量样本总数，以及背压/部分接受次数。

`pcm_frames` 包括解码器交付的滤波前后缀；裸流缺少容器的有效内容裁剪信息，该数值描述实际交付的样本区间。多个采样率配置的时间帧数分别属于各自采样率，合计值用于交付计数。

例如，自制 `c_api_room.ec3` 在基础模式交付 5 路信号、1536 个时间帧；场景模式交付 2 路信号、2688 个时间帧，包含滤波尾部。截断输入、缺少完整场景、不可用后端和文件错误以非零状态结束，并将状态及可用的解码位置写入标准错误。

## 合成场景渲染

```sh
/tmp/ooa-examples/ooa_c_render
```

该程序创建一个左声道床和两个 PCM 样本，使用明确的立体声布局渲染，输出两行：

```text
0.5 0
-0.25 0
```

输入场景及输出缓冲均由宿主提供，设备输出与播放器状态由集成应用管理。

## IAMF 解码与渲染

```sh
/tmp/ooa-examples/ooa_c_iamf_player input.iamf 5.1
/tmp/ooa-examples/ooa_c_iamf_player input.iamf binaural 0
/tmp/ooa-examples/ooa_c_iamf_player input.iamf 5.1 0 rendered.f32
```

使用启用了 IAMF/OAR 的 SDK。输入为原始 IAMF OBU 序列，以描述符开头。第三个参数为可选的 mix presentation ID，省略时选择文件中第一项；给出 ID 后还可指定输出文件，依次写入每个渲染块的全部样本和排空的尾部，按声道交错的本机字节序 float32。文件读取按固定字节数分块，读满一帧即可渲染；文件结束后先取尽解码帧，再排空 OAR。整个过程在调用方工作线程上执行。

每路输出打印 OAR 声道名称和有效内容的峰值，汇总给出 presentation ID、采样率、完整 PCM 帧数、应用 codec 裁剪后的内容帧数、渲染延迟与排空帧数。排空帧数描述渲染器实际交付的完整尾部。宿主若要拼接可播放的文件，应从最后一个有效样本起保留渲染器声明的尾长，其中一部分可能已位于最后一个 PCM 块内。
