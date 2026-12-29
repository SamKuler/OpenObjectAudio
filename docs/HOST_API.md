# 宿主接口与文件工具

库版本 0.3.0，开发函数表 ABI 1.135。接口处于预发布验证阶段，稳定兼容承诺按[路线图](ROADMAP.md)的发布门槛冻结。

[文件接口](FILE_IO.md)支持 E-AC-3/JOC 与 TrueHD 的裸流、Matroska、普通及分片 MP4。独立组件 `libooa_io` 提供音轨选择、PCM 读取、精确定位、TrueHD 索引复用和 WAV 导出。文件 ABI 1.2 增加 [AC-4、DTS ExSS 混音和 DTS-HD 分支播放](FILE_IO.md#文件混音与分支播放)。

## 构建和安装

`ooa_shared` 构建共享库 `libooa`，唯一公开入口为 `ooa_get_api`。C11 宿主使用 `ooa/ooa.h`，通过函数表管理读取器、解码会话、帧和 renderer。核心的静态 C++ 模块仍用于库内开发。

原生句柄属于创建它的库实例。读取、渲染、保留和释放同一帧时使用该实例的函数表。进程加载多份动态库时，跨库传递通用场景需复制信号、元素和运动数据，在目标库通过 `frame_create` 重建，并协商所需的处理参数。切换共享库版本前先释放原实例持有的全部句柄。

[SDK 构建入口](SDK_BUILD.md)默认选择 `full`。使用 `--config core` 或直接配置无依赖前缀的 CMake 工程，可创建、持有和检查合成场景帧，并原生解码 TrueHD 和 DTS-UHD XLL 声道床、点对象及声场。AC-3 / E-AC-3 的[原生 PCM 解码](formats/eac3-joc.md#原生-pcm-后端)与 JOC 信号处理使用 KISS FFT。完整 JOC 场景需要经校验的 ETSI 码表与 QMF 窗。扬声器渲染需要固定 libear，ISF 另需标准矩阵。

文件 CLI 与 `libooa_io` 共用[原生容器读取器](../src/container/reader.cpp)，通过核心 C 函数表解码和渲染。[`tools/build_cli_boost.py`](../tools/build_cli_boost.py) 从固定的 Boost 1.92.0 源码包构建 Boost.Program_options 与 Boost.JSON。下例使用已有前缀启用 E-AC-3/JOC、原生扬声器渲染、文件库和 CLI。AHT 矢量码本的可选参数见[原生解码配置](SDK_BUILD.md#原生-ac-3--e-ac-3)。

```sh
cmake -S . -B /tmp/ooa-build -DCMAKE_BUILD_TYPE=Release \
  -DOOA_EAC3_NATIVE=ON -DOOA_BUILD_IO=ON \
  -DOOA_KISSFFT_PREFIX=/path/to/kissfft-prefix \
  -DOOA_LIBEAR_PREFIX=/path/to/libear-prefix \
  -DOOA_ETSI_TABLES_DIR=/path/to/etsi-tables \
  -DOOA_ETSI_ISF_TABLES_DIR=/path/to/isf-tables \
  -DOOA_CLI_BOOST_PREFIX=/path/to/cli-boost-prefix
cmake --build /tmp/ooa-build --parallel
ctest --test-dir /tmp/ooa-build --output-on-failure
cmake --install /tmp/ooa-build --prefix /tmp/ooa-install
```

安装提供共享库、C 头文件、CMake 包及启用时的 `ooa` 命令。安装目录相对于前缀时，可整体迁移安装目录。宿主以 `find_package(OpenObjectAudio 0.3.0 EXACT CONFIG REQUIRED)` 查找，再链接 `OOA::ooa`。发布打包还需收集对应构建的依赖许可、notice 与源码材料。各版本的构建、安装迁移与平台结果见[验证记录](VALIDATION.md)。

安装后可通过[独立 SDK 消费测试](../tests/installed/README.md)验证导出的 CMake 包、C11 接口、ctypes 加载及已启用的解码/渲染行为。测试工程直接链接指定安装前缀，也适用于无后端的最小构建。[`tools/build_sdk.py`](SDK_BUILD.md) 把依赖构建、库构建、测试、安装和迁移后的消费测试串成一条可重跑的流程。安装目录另含 [Python 基础解码封装](PYTHON.md)，CMake 包以 `OpenObjectAudio_PYTHON_DIR` 给出其位置。

## 构建能力查询

查询单项构建能力时，把 `ooa_capability_query` 清零后设置 `struct_size` 和 `feature`，将 `ooa_capability_info.struct_size` 设为实际容量。先检查返回状态，再读取 `supported`。

| C 调用结果 | 含义 | Python `feature_support(name)` |
| --- | --- | --- |
| `OOA_OK`，`supported=1` | 当前构建可用 | `True` |
| `OOA_OK`，`supported=0` | 库认识该能力，当前构建未启用 | `False` |
| `OOA_UNSUPPORTED` | 库无法识别该能力编号 | `None` |

该表针对无标志、未指定算法的构建查询。加入 `required_flags` 后，`OOA_UNSUPPORTED` 也可表示标志组合超出范围。结构容量、版本和参数错误按原状态处理。具体码流、对象属性和目标布局由解码与渲染入口按实际输入判断。

`ooa capabilities` 和 Python 的 `capability_report()` 保留 `features` 布尔表，另以 `unrecognized_features` 按编号顺序列出运行库无法识别的查询。这些项在布尔表中仍为 `false`。例如旧库尚未定义某项编码工具时，宿主可提示升级库。已识别但关闭的工具可提示检查构建选项。

## 单帧渲染能力

ABI 1.135 在函数表末尾追加 `query_frame_render`。选择节目后，从解码器取得待播放的帧。将它和实际输出配置交给工作线程，比较不同目标的准入结果。调用方持有帧引用直至返回，各线程独立提供配置和结果缓冲。

```c
ooa_frame_render_query q = {sizeof(q), OOA_TRY_PROCESS, &config, NULL};
ooa_frame_render_info info = {.struct_size = sizeof(info)};
ooa_status status = api.query_frame_render(frame, &q, &info);
```

场景和原生 OAMD 使用与 `renderer_create` 相同的 `ooa_render_config`，包括帧的采样率、epoch、布局和算法。IAMF 使用 `q.oar` 传入 `ooa_oar_config`，`q.render` 留空。`OOA_TRY_PROCESS` 新建独立渲染器，运行一帧并丢弃 PCM。`OOA_TRY_PREPARE` 仅检查原生 OAMD 扬声器的计划准备，保留执行阶段的独立错误处理。

| `status == OOA_OK` 时的 `info.support` | 宿主使用方式 |
| --- | --- |
| `OOA_SUPPORT_YES` | 读取输出路数、延迟和有效的原生算法 ID |
| `OOA_SUPPORT_NO` | 根据 `info.status`、`stage`、`detail` 和有效的元素、槽位、问题编号定位拒绝原因 |
| `OOA_SUPPORT_UNKNOWN` | 未绑定声源或状态不足，恢复后用新帧重新判断 |

严格解码在交付前检查必要属性。例如首个动态对象沿用缺失的前驱发散度时，`decoder_receive` 返回 `OOA_BINDING_UNRESOLVED`，宿主先恢复解码上下文。

函数直接返回的错误包括查询参数、结构前缀、分配和后端故障。短输出先按 `written_size` 核对字段。查询可能与实际渲染同样耗时，适合打开文件或改变布局时执行。结论只覆盖给定帧的冷启动条件。连续播放还要处理跨帧历史、配置变化和排空；启动或切换时需要预滚动的算法见[播放约束](PROFILE.md#宿主操作与实际消费者)。

## JOC 环绕相位

用 `OOA_CAP_JOC` 查询重构支持。对于配置 3、4，解码器按源时钟选择[相位模型](algorithms/joc-phase.md)。宿主可对同一能力分别查询两组标志。

- `OOA_JOC_PHASE_RATES`（ABI 1.116）覆盖 32、44.1 和 48 kHz。
- `OOA_JOC_PHASE_HALF_RATES`（ABI 1.125）覆盖 16、22.05 和 24 kHz。每个访问单元仍含 1,536 个源样本。

| 输入 | `signal_profile` | 延迟与尾长，单位为源样本 |
| --- | --- | --- |
| 配置 0、1、2 | `OOA_SIGNAL_UNSHIFTED` | 577、1152 |
| 配置 3、4，48 kHz | `OOA_SIGNAL_PHASE_48K_V1` | 1217、2432 |
| 配置 3、4，16、22.05、24、32 或 44.1 kHz | `OOA_SIGNAL_PHASE_HZ_V1` | 1217、2432 |

读取 `decoder_pending_config` 的配置并确认后，使用 `frame_info` 返回的 `sample_rate`、`start_sample` 和 `codec_valid` 对齐媒体时间线。起点已经补偿延迟。`ooa capabilities` 与 Python 的 `capability_report()` 在 `joc_phase_rates` 中列出实际可选的输入采样率。双耳输出仍要求 48 kHz。

## AC-4 的 C 接口

读取器在宿主工作线程解码 [Part 1 SIMPLE/ASF](formats/ac4.md#simpleasf-解码)、[Part 2 声道组](formats/ac4.md#part-2-声道组)、[Part 2 直接动态对象](formats/ac4.md#直接编码的动态对象)或 [A-JOC](formats/ac4-ajoc.md)。[SDK 构建选项](SDK_BUILD.md#ac-4-asf)为 `--with-ac4-asf`。ABI 1.63 在 `ooa_ac4_block` 末尾追加 `channel_mode`，区分声道数相同、扬声器位置不同的布局。

表长须覆盖 `ac4_diagnostic`。查询时将 `ooa_capability_query.required_flags` 置零。创建读取器前按所需声道设置 `ooa_ac4_config.required_flags`。

| 最低 ABI | 查询的 `feature` | 创建时的 `required_flags` | 可接收的布局 |
| --- | --- | --- | --- |
| 1.61 | `OOA_CAP_AC4_ASF` | 0 | 单声道、立体声 |
| 1.62 | `OOA_CAP_AC4_ASF_MULTICHANNEL` | `OOA_AC4_ASF_MULTICHANNEL` | 单声道、立体声、5.0、5.1 |
| 1.63 | `OOA_CAP_AC4_ASF_SEVEN_CHANNELS` | `OOA_AC4_ASF_SEVEN_CHANNELS` | 上述布局及模式 5 至 10 的 7.0、7.1 |
| 1.64 | `OOA_CAP_AC4_DIRECT_OBJECTS` | `OOA_AC4_DIRECT_OBJECTS` | [直接对象](formats/ac4.md#多子流直接对象)按同组子流的声明顺序输出。每条子流 1、2、3 或 5 路，默认合计最多 17 路全频信号 |
| 1.64 | `OOA_CAP_AC4_OAMD` | `OOA_AC4_DIRECT_OBJECTS` 与 `OOA_AC4_BIND_OAMD` 按位或 | 同序信号及独立 OAMD 子流的更新 |
| 1.65 | `OOA_CAP_AC4_AJOC_CORE` | `OOA_AC4_AJOC_CORE` | 静态下混声道，模式 3 或 4 |
| 1.65 | `OOA_CAP_AC4_AJOC_OBJECTS` | `OOA_AC4_AJOC_OBJECTS` | 干声矩阵重构的对象信号和内嵌 OAMD 更新 |
| 1.66 | `OOA_CAP_AC4_AJOC_WET` | `OOA_AC4_AJOC_WET` | 干湿声重构、内嵌 OAMD 更新和可选的独立 LFE |
| 1.68 | `OOA_CAP_AC4_AJOC_RATES` | `OOA_AC4_AJOC_RATES` 组合任一 A-JOC Full 模式 | 额外接收帧率索引 0–12 |
| 1.72 | `OOA_CAP_AC4_AJOC_ADAPTIVE` | `OOA_AC4_AJOC_ADAPTIVE` | 自适应下混重构的对象和内嵌 OAMD 更新，可选独立 LFE |
| 1.73 | `OOA_CAP_AC4_AJOC_ADAPTIVE_CORE` | `OOA_AC4_AJOC_ADAPTIVE_CORE`，可加 `OOA_AC4_AJOC_QIN_ORDER` | 自适应下混对象、第一段 OAMD 及可选 LFE，帧率索引 0–13 |
| 1.75 | `OOA_CAP_AC4_DIRECT_QMF` | `OOA_AC4_DIRECT_OBJECTS` 与 `OOA_AC4_DIRECT_QMF` 按位或，可加 `OOA_AC4_BIND_OAMD` | [直接对象 QMF 输出](formats/ac4.md#直接对象的-qmf-时钟)，帧率索引 0–13 |
| 1.80 | `OOA_CAP_AC4_OAMD_ZONES` | 在绑定直接对象或 A-JOC 对象的选项上追加 `OOA_AC4_BIND_ZONES` | [分区、允许高度输出、吸附](formats/ac4-oamd.md#扬声器分区)和各路目标增益 |
| 1.82 | `OOA_CAP_AC4_OAMD_DIVERGENCE` | 在分区选项上追加 `OOA_AC4_BIND_DIVERGENCE` | [对象发散量](formats/ac4-oamd.md#发散属性)和双点增益计算 |
| 1.83 | `OOA_CAP_AC4_AJOC_GROUP_TIMING` | 沿用 A-JOC 对象选项 | [组时序](formats/ac4-oamd.md#a-joc-组时序)与段内属性绑定 |
| 1.84 | `OOA_CAP_AC4_HFR` | 在直接对象或 A-JOC 模式上追加 `OOA_AC4_HFR` | [两片或四片的编码帧](formats/ac4.md#分片对象解码)，兼容普通帧 |
| 1.85 | `OOA_CAP_AC4_PRESENTATION` | 追加 `OOA_AC4_PRESENTATION_INDEX` 或 `OOA_AC4_PRESENTATION_ID` | 选择一个声道节目、直接对象或 A-JOC 呈现 |
| 1.88 | `OOA_CAP_AC4_GROUPED_CHANNELS` | 在声道模式上追加 `OOA_AC4_GROUPED_CHANNELS` | 同时接受版本 2 码流中的单组声道呈现。可与 `OOA_AC4_HFR` 和呈现选择器组合 |
| 1.89 | `OOA_CAP_AC4_EMBEDDED` | 沿用所选声道、直接对象或 A-JOC 模式 | 接受码流版本 1 配置 7 的[内嵌呈现](formats/ac4.md#内嵌呈现)。内嵌声道仍需 `OOA_AC4_GROUPED_CHANNELS` |
| 1.90 | `OOA_CAP_AC4_OAMD_WIDTH` | 在发散与分区上追加 `OOA_AC4_BIND_WIDTH` | [统一或分轴宽度](formats/ac4-oamd.md#对象宽度)和扬声器增益 |
| 1.91 | `OOA_CAP_AC4_OAMD_ANCHORS` | 在宽度选项上追加 `OOA_AC4_BIND_ANCHORS` | [屏幕与距离系数](formats/ac4-oamd.md#屏幕锚定与距离)和播放屏幕上的增益 |
| 1.102 | `OOA_CAP_AC4_DIRECT_LFE` | 在直接对象选项上追加 `OOA_AC4_DIRECT_LFE` | 首条直接对象子流的[独立 LFE](formats/ac4.md#直接对象的独立-lfe)，第 0 路为 LFE |
| 1.103 | `OOA_CAP_AC4_DIRECT_SUBSTREAMS` | 无新标志，沿用 `OOA_AC4_DIRECT_OBJECTS` 及其选项 | 一组可含[多条直接对象子流](formats/ac4.md#多子流直接对象)，全频信号按声明次序排列。与能力 65 合用时，任一条子流可带单个 LFE |
| 1.109 | `OOA_CAP_AC4_AJOC_SLOTS` | `OOA_AC4_AJOC_BIND_SLOTS` | 自适应 Core 下混或 Full 上混的[信号身份](formats/ac4-ajoc.md#信号身份) |
| 1.109 | `OOA_CAP_AC4_DIRECT_SLOTS` | `OOA_AC4_DIRECT_BIND_SLOTS` | 配合 `OOA_AC4_DIRECT_OBJECTS` 和 `OOA_AC4_BIND_OAMD` 读取信号身份，含 LFE 时追加 `OOA_AC4_DIRECT_LFE` |
| 1.112 | `OOA_CAP_AC4_DISTRIBUTED_BEDS` | 在直接对象或 A-JOC 槽位选项上追加 `OOA_AC4_ALLOW_DISTRIBUTED_BEDS` | [分布床](formats/ac4-oamd.md#分布床)的生效标志与具名布局路由 |
| 1.131 | `OOA_CAP_AC4_AJOC_SUBSTREAMS` | 零标志查询。另查所选的 Full 或自适应 Core 模式 | [同组多条 A-JOC 子流](formats/ac4-ajoc.md#多条-a-joc-子流)共享时钟。全组最多 16 路全频下混和一个 LFE。静态 Core 限单条 |
| 1.132 | `OOA_CAP_AC4_AJOC_MAIN` | `OOA_AC4_AJOC_MAIN` 加 `OOA_AC4_AJOC_BIND_SLOTS` | [主节目对象组](formats/ac4-ajoc.md#多组主节目)按呈现引用顺序输出，至少一条 A-JOC Full 子流，[同组可含直接编码子流](formats/ac4-ajoc.md#同组直接编码与-a-joc)。对齐直接对象与重构信号，组增益已应用于 PCM，对象增益在更新中交付 |
| 1.133 | `OOA_CAP_AC4_MAIN_GROUPS` | `OOA_AC4_AJOC_MAIN` 加 `OOA_AC4_AJOC_BIND_SLOTS` 和 `OOA_AC4_GROUPED_CHANNELS` | [直接对象与混合主节目](formats/ac4-ajoc.md#声道组与信号来源)可带 SIMPLE/ASF 声道组。读 `channel_signal_mask` 区分编码来源 |
| 1.135 | `OOA_CAP_AC4_AJOC_MAIN` 加 `OOA_AC4_DIRECT_DUAL_LFE` | 在 1.132 或 1.133 的创建组合上仅增加 `OOA_AC4_DIRECT_DUAL_LFE` | [主节目中同一直接声床的双低频](formats/ac4-ajoc.md#主节目的双低频)。`DIRECT_LFE` 和 `DIRECT_BIND_SLOTS` 仅用于直接入口 |
| 1.115 | `OOA_CAP_AC4_DIRECT_LFE` 加 `OOA_AC4_DIRECT_DUAL_LFE` | 在已启用直接声床与 LFE 的选项上追加 `OOA_AC4_DIRECT_DUAL_LFE` | [同一床的 LFE 与 LFE2](formats/ac4.md#直接声床中的双低频)，前两路独立交付 |

关闭 ASF 的构建报告 `supported=0`。旧库遇到新增的能力查询或创建标志时返回 `OOA_UNSUPPORTED`。读取器遇到选项范围外的有效布局时，`ac4_push` 也返回 `OOA_UNSUPPORTED`。`OOA_AC4_ASF_SEVEN_CHANNELS` 包含 `OOA_AC4_ASF_MULTICHANNEL` 的全部布局。同一 epoch 内布局固定，`ac4_reset` 保留输入模式和创建选项。直接对象与声道布局标志互斥。单独设置 `OOA_AC4_BIND_OAMD`、`OOA_AC4_DIRECT_QMF` 或 `OOA_AC4_DIRECT_LFE` 返回 `OOA_INVALID_ARGUMENT`。

直接对象的子流范围分三档，宿主只凭查询结果判断：

| 查询结果 | 档位 | 宿主可依赖的范围 |
| --- | --- | --- |
| `OOA_CAP_AC4_DIRECT_OBJECTS` 为 `supported=0`，或 ABI 低于 1.64 | 未构建 | 不创建直接对象读取器 |
| `OOA_CAP_AC4_DIRECT_OBJECTS` 为 1，能力 66 返回 `OOA_UNSUPPORTED` 或库的 ABI 低于 1.103 | 单子流 | 每组一条直接对象子流 |
| 两项均为 `supported=1` | 同组多子流 | 每组一条或多条子流，全频对象按子流声明次序连续编号 |

能力 66 只接受零标志查询，携带任何 `required_flags` 均返回 `OOA_UNSUPPORTED`。ABI 1.64 至 1.102 中支持直接对象的库归入单子流档。其中部分版本实际能解码多子流组，另一部分在 `ac4_push` 返回 `OOA_UNSUPPORTED`（`unsupported AC-4 group (requires one local audio substream)`），宿主无法从 ABI 号区分。

LFE 需单独查询能力 65，并在创建时追加 `OOA_AC4_DIRECT_LFE`。ABI 1.102 只保证首条子流的 LFE。ABI 1.103 起，能力 65、66 同为 `supported=1` 时，组内任一条动态子流可承载唯一的 LFE。解码器将它移到第 0 路，全频信号从第 1 路起按声明次序排列。同一床的两路低频需要 ABI 1.115 的扩展选项。多条动态子流各带 LFE，或未启用低频标志时遇到 LFE，读取器返回 `OOA_UNSUPPORTED`。

1. 清零 `ooa_ac4_config`，设定 `struct_size`、`epoch`、`input_mode` 和上表中的 `required_flags`。用 `ac4_create` 创建读取器。选择 `OOA_BYTE_STREAM` 时输入任意大小的 AC40/AC41 分块，选择 `OOA_ACCESS_UNIT` 时每次提交一个完整的 MP4 音频样本，从 TOC 首字节开始。
2. 为 `ooa_ac4_block` 设置 `struct_size`，混合主节目选项要求覆盖 `channel_signal_mask`，允许分布床时须覆盖 `distribute_bed_channels`，启用信号身份时须覆盖 `slots`，启用锚定时须覆盖 `object_anchors`，启用宽度时须覆盖 `object_widths`，指定呈现时须覆盖 `presentation_id_present`，启用 HFR 时须覆盖 `audio_frame_rate_index`，启用发散时至少覆盖 `object_divergence`，启用分区时至少覆盖 `object_zones`，其余绑定至少覆盖 `object_updates`。直接信号、静态 A-JOC 下混和七主声道模式至少覆盖 `channel_mode`，其余选项至少覆盖 `pcm`。每次 `ac4_push` 最多接收一个访问单元，按 `consumed` 前移。即使返回 `OOA_NEED_INPUT`，也要保留当前分块中尚未提交的后缀。只有 `OOA_OK` 交付 PCM。
3. `pcm` 含 `frames * channels` 个交错的 float 样本。声道模式按下表中的 `channel_mode` 识别每路扬声器。输出保留响度和动态处理之前的电平。指针有效至下次推入、排空、重置或销毁。跨线程交付前复制数据。
4. `access_unit`、`start_sample` 和 `source_byte_offset` 从零起算。裸流的字节数包括同步头、长度和可选 CRC，MP4 模式仅计入提交的音频样本。容器文件偏移、PTS 和编辑裁剪由宿主按访问单元索引关联。直接对象 QMF、自适应 Core 和 A-JOC Full 按帧长预读 1–3 个编码帧。其他模式在重采样时预读 1 个编码帧，索引 13 即时交付。序号、对话参考电平、工具标志和 EMDF 计数均归属所交付的 PCM。预卷时按完整编码帧丢弃前缀。
5. 流结束后反复调用 `ac4_finish`，每次 `OOA_OK` 交付一个完整区间，直至 `OOA_END`。开始排空后再提交输入返回 `OOA_INVALID_STATE`。截断的同步帧返回 `OOA_TRUNCATED`。流错误经 `ac4_diagnostic` 提供阶段、源字节和访问单元。调用 `ac4_reset` 设置新 epoch、清空历史，再从独立帧开始。最后用 `ac4_destroy` 释放读取器。

### AC-4 呈现选择

以零标志查询 `OOA_CAP_AC4_PRESENTATION`。选择器与输出模式可以组合。下例选择 ID 为 7 的直接对象及其 OAMD。

```c
ooa_ac4_config config = {
    .struct_size = sizeof(config),
    .input_mode = OOA_BYTE_STREAM,
    .required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_PRESENTATION_ID,
    .presentation = 7
};
```

- `OOA_AC4_PRESENTATION_INDEX` 选择当前传输帧的 TOC 序号，`OOA_AC4_PRESENTATION_ID` 按 ID 逐帧跟踪。二者均接受 0，同时设置返回 `OOA_INVALID_ARGUMENT`。输入为拆出的 MP4 样本时，宿主负责从 DSI 解析有效 ID。直接读取 MP4 文件可用[码流工具](formats/ac4-mp4.md#从容器选择呈现)。
- 指定选择器时配置须覆盖 `presentation`，输出须覆盖 `presentation_id_present`。容量不足返回 `OOA_ABI_MISMATCH`，可以补足后原样重试。输出块的 `presentation_index`、`presentation_count` 描述首片 TOC。仅当 `presentation_id_present` 非零时读取 `presentation_id`。
- [呈现](formats/ac4.md#选择呈现)缺失、禁用、ID 歧义或所选槽位改变 ID 时返回 `OOA_UNSUPPORTED`。重置清空已绑定的历史并保留选择器。切换到另一种选择需要新建读取器。

### AC-4 多节目切换

ABI 1.86 的 `OOA_CAP_AC4_PLAYBACK` 以零标志查询。播放会话接受同一条裸流或同一音轨按顺序解出的 MP4 样本。每个节目有独立的解码、滤波和对象预测状态。所有登记节目均持续解码，CPU 和缓冲需求随节目数增加。只需一个节目时用 `ac4_create`。

```c
const ooa_ac4_config programs[] = {
    {.struct_size = sizeof(ooa_ac4_config), .required_flags = OOA_AC4_PRESENTATION_ID,
     .input_mode = OOA_BYTE_STREAM, .presentation = 0},
    {.struct_size = sizeof(ooa_ac4_config), .required_flags = OOA_AC4_PRESENTATION_ID,
     .input_mode = OOA_BYTE_STREAM, .presentation = 7}
};
ooa_ac4_playback* playback = NULL;
ooa_array configs = {programs, 2, sizeof(programs[0])};
ooa_status status = api.ac4_playback_create(configs, &playback);
```

- 每项配置须以 ID 选定一个节目。ID 唯一，输入模式和 epoch 一致。输出模式可以不同。首项为初始节目。`ac4_playback_select(playback, 7)` 改变下一个尚未交付区间的选择，包含尾部排空时的区间。未登记 ID 返回 `OOA_NOT_FOUND`，原选择保持有效。
- 令 `ooa_ac4_interval.struct_size` 覆盖 `blocks`。按 `ac4_push` 的消费规则调用 `ac4_playback_push`。每次最多消费一个传输 AU。各节目分片数取 1、2 或 4，最大分片数决定一次交付覆盖的传输 AU 数。全部节目就绪时返回 `OOA_OK`，此前返回 `OOA_NEED_INPUT`。输入结束后反复调用 `ac4_playback_finish` 直至 `OOA_END`。
- `interval.blocks` 是 `ooa_ac4_block` 数组，按配置顺序、节目内时间顺序排列。以 `stride` 字节步长遍历。每个节目的块从 `start_sample` 起连续覆盖 `frames` 个采样点，所有块的 `access_unit + lookahead_access_units` 最大值给出稳态所需的最后一个传输 AU。单块的预读量只描述自身解码器。
- 保留每个节目的渲染历史，按各自更新推进对象，再路由 `presentation_id == interval.selected_id` 的输出。PCM 与元数据借用至下次推入、排空、重置或销毁。`select` 保留当前借用。重置保留选择，并清空全部节目的历史与缓冲。宿主负责淡化和输出布局切换。
- 任一登记节目缺失或解码失败会中止该组。用 `ac4_playback_diagnostic` 取回源位置。能定位到某个节目时，`element_index` 为配置数组下标。共享帧头或 CRC 错误作用于整组。错误后可用 `ac4_playback_reset` 重新起播。结束时调用 `ac4_playback_destroy`。

见 [C11 回放](../tests/ac4_host.c)、[混合分片率与切换时钟](../tests/ac4_playback.py)和 [Python 多路渲染](PYTHON.md#ac-4-多节目切换)。

### AC-4 的传输帧与编码帧

`OOA_AC4_HFR` 适用于单个本地对象组和 1.132 的多组主节目，ABI 1.88 起也可与 `OOA_AC4_GROUPED_CHANNELS` 合用。单组 A-JOC Full 同时需要 `OOA_AC4_AJOC_RATES`，`OOA_AC4_AJOC_MAIN` 直接接受帧率索引 0–13。每次 `ac4_push` 仍至多接受一个传输帧，收齐一组后解码一次。一个 epoch 保持传输索引和分片数固定，切换时用 `ac4_reset`。主动跳转须从独立组的首片开始。

ABI 1.133 的 `channel_signal_mask` 按最终 PCM 顺序编号，和 `slots`、更新索引相同。启用 `OOA_CAP_AC4_MAIN_GROUPS` 对应的三个创建标志后，置位表示该路来自声道编码组，其他信号来自对象组。一条前移至首路的 LFE 仍保留所属组的来源。声道组使用固定扬声器槽，路由增益为 1。其他读取模式的掩码为零。区间交付时用 `blocks.stride` 取得下一块。

- `rate_fraction` 为每个编码帧的传输帧数 F，取 1、2 或 4。`frame_rate_index` 为传输索引，`audio_frame_rate_index` 决定变换与 QMF 帧长。
- `access_unit`、`source_byte_offset`、`sequence_counter` 和 `independent` 指向组首，`source_bytes` 覆盖整组。若第一个输出块因预读而延后，仍按第 0 个传输帧定位。
- `lookahead_access_units` 给出从首片开始的稳态额外传输帧上限。编码预读 L 帧时，该值为 `F − 1 + F × L`。例如索引 11 的四片 QMF 输出使用编码索引 3，L 为 1，最多再等 7 个传输帧。拼接或排空可以提前交付。
- 缺少续片时，`ac4_finish` 返回 `OOA_TRUNCATED` 并指向组首。单个同步帧的截断或 CRC 错误指向该传输帧。组装、解码和对象更新错误指向所属组首。

### AC-4 声道顺序

| `channel_mode` | 源声道顺序 |
| --- | --- |
| 0 | C |
| 1 | L、R |
| 3 / 4 | L、R、C、Ls、Rs |
| 5 / 6 | L、R、C、Ls、Rs、Lb、Rb |
| 7 / 8 | L、R、C、Ls、Rs、Lw、Rw |
| 9 / 10 | L、R、C、Ls、Rs、Tfl、Tfr |

每对模式中的偶数模式在末尾追加 LFE。ABI 1.61 与 1.62 宿主仍可按声道数识别其支持的模式 0、1、3、4。宿主按 `OOA_5_1` 的扬声器顺序交付模式 4 时，每个采样点依次读取源索引 `0, 1, 2, 5, 3, 4`，得到 L、R、C、LFE、Ls、Rs。

[C11 宿主](../tests/ac4_host.c)展示两种输入、多声道配置、预读、排空及错误恢复，另见 [Python 示例](PYTHON.md#ac-4-asf-解码)。

### AC-4 的对象信号和更新

全频直接对象组输出 `channel_mode=OOA_AC4_OBJECT_SIGNALS`，带单个 LFE 时输出 `OOA_AC4_OBJECT_SIGNALS_LFE_FIRST`，同床带两路低频时输出 `OOA_AC4_OBJECT_SIGNALS_DUAL_LFE_FIRST`。`channels` 是每个采样点的信号数，同宽的声道床需要单独选择。绑定时，`object_updates[0..object_update_count)` 按采样时刻和信号次序排列，与 PCM 同期借用。每条 `ooa_ac4_object_update` 描述一个对象的状态变化。

从 ABI 1.109 起，可以按读取方式请求 `OOA_AC4_DIRECT_BIND_SLOTS` 或 `OOA_AC4_AJOC_BIND_SLOTS`。输出结构须覆盖 `ooa_ac4_block.slots`。空间不足时返回 `OOA_ABI_MISMATCH`，可扩大结构后用原输入重试。未请求时该字段为 NULL。多节目读取按 `blocks.stride` 逐块寻址。

读取[分布床](formats/ac4-oamd.md#分布床)时，先以零标志查询 `OOA_CAP_AC4_DISTRIBUTED_BEDS` 和所选槽位能力。追加 `OOA_AC4_ALLOW_DISTRIBUTED_BEDS` 后，`ooa_ac4_block` 须覆盖 `distribute_bed_channels`。该字段与当前输出 PCM 同步，分别反映直接对象、Core 下混或 Full 上混中的声床。各逻辑角色对应单只扬声器时，沿用 `ac4_slot_gains` 的矩阵。多成员阵列的分配由宿主处理。

启用后，`slots[0..channels)` 和 PCM 同期借用。`object_updates[i].signal_index` 指向该块中的交错信号。逐路保留活动状态和定时增益。仅动态对象使用坐标。声床按 `bed_instance` 与 `bed_role` 区分，ISF 按格式、环和环内编号区分。

[直接声床中的单个 LFE](formats/ac4.md#直接声床中的单个-lfe)要求能力 `OOA_CAP_AC4_DIRECT_SLOTS` 和 `OOA_CAP_AC4_DIRECT_LFE`。创建标志为 `OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_DIRECT_BIND_SLOTS | OOA_AC4_DIRECT_LFE`。宿主从 `slots[0]` 取得 `OOA_BED_LFE` 和所属床实例，按 `signal_index=0` 应用已重排的更新。

核心 ABI 1.115 支持[同床双低频](formats/ac4.md#直接声床中的双低频)。向 `OOA_CAP_AC4_DIRECT_LFE` 单独查询 `OOA_AC4_DIRECT_DUAL_LFE`，创建时把该标志追加到上述四个标志。读取 `slots[0]` 和 `slots[1]` 的 `bed_role` 取得 `OOA_BED_LFE` 和 `OOA_BED_LFE2`。两路使用同一 `bed_instance`，分别应用自己的增益。`channels` 包含两路低频和全频信号，默认合计最多 19 路，开启级别 7 的全频扩展后至多 32 路。单低频目标的 `ac4_slot_gains` 为这两行分别返回单位增益。宿主可自行路由或混合，叠加时需考虑峰值余量。

在工作线程为床或 ISF 计算每路的有符号幅度系数，可用

```c
ooa_status status = api.ac4_slot_gains(layout, block.slots, block.channels,
                                       signal_index, gains, output_channels);
```

传入完整身份表和与布局匹配的输出声道数，返回的矩阵行尚未乘以定时增益。保留负系数的相位。床需要 `OOA_CAP_OAMD_RENDER`，ISF 还需要 `OOA_CAP_ISF` 和对应目标的矩阵。动态对象使用下文的点声像函数。

- `signal_index` 从 0 起，输入样本为 `pcm[t * channels + signal_index]`。位置由左到右、从前到后为 X、Y（0–1），向上为 Z（−1 至 1）。
- 更新始于 `start_sample + sample_offset`，`ramp_samples` 按输出采样率计。`active` 表示活动状态，`gain` 为线性幅度，`priority` 为归一化优先级。PCM 保留增益前的值。
- 空更新块延续上次状态。换流、跳转或序号 0 拼接时清除旧状态。新序列首条更新之前的位置未知，宿主可保持静音。解码器预读时仍将更新随所属 PCM 块一起交付，包括排空时的最后一块。

从 ABI 1.79 起，零标志查询 `OOA_CAP_AC4_OAMD_PRECISION` 可确认[位置扩展](formats/ac4-oamd.md#扩展精度位置)支持。该能力随 ASF 提供。直接对象绑定和可用的 A-JOC 对象读取器自动返回已精化的 X、Y、Z，仍使用同一坐标范围与输出块。无需额外创建标志。

ABI 1.125 支持[按扬声器布局选择 trim](formats/ac4-oamd.md#按扬声器布局选择-trim)。向 `OOA_CAP_AC4_OAMD` 单独查询 `OOA_AC4_OAMD_LAYOUT_TRIM`。创建已绑定的直接对象或 A-JOC 读取器时，在 `required_flags` 中加入该标志，`trim_layout` 填写目标布局，例如 `OOA_7_1_4`。解码器对动态对象采用该布局的默认或码流指定衰减。`object_updates[].gain` 已含衰减，宿主按同一布局渲染原始 PCM 并应用一次增益。`ac4_reset` 保留选择。多节目数组中的每个配置单独声明目标布局。

ABI 1.127 起，以 `OOA_AC4_OAMD_LAYOUT_TRIM | OOA_AC4_BIND_ZONES` 联合查询 `OOA_CAP_AC4_OAMD`，检查[按吸附目标计算 trim](formats/ac4-oamd.md#按吸附目标计算-trim)的支持情况。读取器仍用上述布局选项并启用分区绑定。原始坐标和吸附标志保留在对象更新中，增益按吸附后的扬声器位置计算。

ABI 1.129 起，用 `OOA_AC4_OAMD_SCREEN_TRIM` 单独查询 `OOA_CAP_AC4_OAMD`。为直接对象或 A-JOC 指定[播放屏幕](formats/ac4-oamd.md#按播放屏幕计算-trim)时，在布局衰减、锚定及其前置标志上加此位，填写 `ooa_ac4_config.trim_screen`。`ac4_anchor_gains` 使用相同的屏幕参数和布局。对象更新交付衰减后的增益，声像从深度变换后的房间坐标和锚定参数计算。

ABI 1.130 起，用 `OOA_AC4_OAMD_BALANCE` 单独查询 `OOA_CAP_AC4_OAMD`。该标志仅用于查询。绑定读取器按 [OOA room v1](formats/ac4-oamd.md#分层前后平衡) 在纵深变换后、屏幕映射及吸附前应用分层前后平衡，更新后的 Y 坐标可直接交付声像计算。

ABI 1.124 支持[布局无关的自定义衰减](formats/ac4-oamd.md#布局无关的自定义-trim)。单独用 `OOA_AC4_OAMD_TRIM` 查询 `OOA_CAP_AC4_OAMD`。九个配置的环绕和高度项一致、可直接由房间坐标计算时，绑定结果 `object_updates[].gain` 已包含对应衰减，逐对象豁免仍有效。宿主使用增益前的 PCM 与这份有效增益。

ABI 1.123 可用 `OOA_AC4_OAMD_WARP` 单独查询 `OOA_CAP_AC4_OAMD`。直接对象和 A-JOC 仍须分别确认解码、绑定能力。读取器在保留原始预测坐标后应用[前后坐标变换](formats/ac4-oamd.md#前后坐标变换)，无需额外创建标志。ABI 1.123 要求关闭 trim。耳机参数可按语法读取，扬声器渲染保留原有输出规则。

ABI 1.80 起，`OOA_CAP_AC4_OAMD_ZONES` 随 ASF 提供。读取器启用分区后，`object_zones[i]` 与 `object_updates[i]` 共享下标和借用期。无更新或未启用分区时，指针为 NULL。输出块过短时，`ac4_push` 和 `ac4_finish` 返回 `OOA_ABI_MISMATCH`，可扩容后原样重试。

工作线程可直接调用 `ac4_point_gains(layout, &update, &zone, gains, channels)`。传入 14 种[具名扬声器布局](formats/ac4-scene.md#使用)之一和对应的准确声道数。成功时按总线顺序写入 `channels` 个 double，已计入对象增益与活动标志。独立 LFE 由宿主单独处理。该函数仅计算[单个全频点的目标向量](formats/ac4-scene.md#扬声器分区与吸附)，无跨帧状态。扬声器插值与场景混音另需相应的渲染模块。

ABI 1.82 的 `OOA_AC4_BIND_DIVERGENCE` 要求同时指定 `OOA_AC4_BIND_ZONES`。输出须覆盖 `object_divergence`，短块返回 `OOA_ABI_MISMATCH` 且保留输入。同一条更新使用三个同序数组，均在下一次推进、重置或销毁时失效。未启用或没有更新时，发散指针为 NULL。对每个活动全频对象，工作线程可按下面的方式计算[目标增益](formats/ac4-scene.md#水平发散)。`gains` 的长度为目标布局的声道数。

```c
ooa_status status = api.ac4_divergence_gains(
    layout, &block.object_updates[i], &block.object_zones[i],
    block.object_divergence[i], gains, channels);
```

ABI 1.90 的 `OOA_AC4_BIND_WIDTH` 要求同时指定 `OOA_AC4_BIND_DIVERGENCE` 和 `OOA_AC4_BIND_ZONES`。每次更新通过 `object_widths[i]` 借用三个归一化宽度，借用期与 `object_updates` 相同。无更新或关闭宽度时指针为 NULL。多节目区间按 `blocks.stride` 取下一块。对有宽度的全频对象，工作线程可调用以下[增益计算](formats/ac4-scene.md#对象宽度)。

```c
ooa_status status = api.ac4_width_gains(
    layout, &block.object_updates[i], &block.object_zones[i],
    block.object_divergence[i], &block.object_widths[i], gains, channels);
```

三个宽度均须为 [0, 1] 内的有限值。三轴均为零时等效于 `ac4_divergence_gains`。发散参数须在 [0, 1] 内。设为零时结果与 `ac4_point_gains` 一致。宿主从输出目标继续执行时间插值，独立 LFE 仍只走低频通路。

ABI 1.91 用零标志查询 `OOA_CAP_AC4_OAMD_ANCHORS`。绑定对象时同时启用 `OOA_AC4_BIND_ANCHORS`、宽度、发散和分区。`object_anchors[i]` 与第 i 条更新同步借用。未请求锚定或没有更新时指针为 NULL。以下示例设定播放屏幕并计算全频对象增益。

```c
const ooa_ac4_screen screen = {0.5, 0.25, 0.75, 0.5};
ooa_status status = api.ac4_anchor_gains(
    layout, &block.object_updates[i], &block.object_zones[i],
    block.object_divergence[i], &block.object_widths[i],
    &block.object_anchors[i], &screen, gains, channels);
```

传入 NULL 屏幕等效于全宽、全高的正面墙。锚定系数为正时关闭吸附。距离系数仅供读取。1.91 统一了[高度禁用规则](formats/ac4-scene.md#屏幕锚定)，带高度声道的布局通过旧 `ac4_width_gains` 也会得到修正后的水平增益。

[绑定规则](formats/ac4-oamd.md)和[宿主向量](../tests/ac4_objects_host.py)覆盖独立与相依子流、差分、复用、预读与重置。

### A-JOC 下混和对象

五种 [A-JOC 选项](formats/ac4-ajoc.md)互斥。静态下混按 `channel_mode` 解释为 5.0 或 5.1。干声对象入口接收 5.0 下混，干湿声入口接收 5.0 或 5.1 下混，支持[逐帧改变去相关器数量](formats/ac4-ajoc.md#逐帧改变去相关器数量)（0–7）。[自适应入口](formats/ac4-ajoc.md#自适应下混)接收 1–16 路全频下混及可选的 LFE，可重构干声或干湿声。三种 Full 模式和自适应 Core 均从音频子流读取对象属性。ABI 1.83 支持由同组独立 OAMD 子流提供更新时刻和渐变长度。这些对象模式的输出块须覆盖 `object_updates`。宿主跨块保留上一帧的对象状态。

[自适应 Core](formats/ac4-ajoc.md#自适应-core) 在 1–3 路全频下混时保持轨序。四路以上需加 `OOA_AC4_AJOC_QIN_ORDER`，按矩阵输入顺序绑定属性。LFE 另计。该选项只适用于自适应 Core，其他组合返回 `OOA_INVALID_ARGUMENT`。与 Full 的预读和排空规则一致。

Full 模式默认只接收索引 13，预读一帧。ABI 1.68 起，核对所选模式和 `OOA_CAP_AC4_AJOC_RATES` 两项能力后，在 `required_flags` 中按位或入 `OOA_AC4_AJOC_RATES`。此时还可输入索引 0–12，输出为 48 kHz。单独设置该位或配合核心下混均返回 `OOA_INVALID_ARGUMENT`。索引 0–4、5–10、11–12 的 `lookahead_access_units` 分别为 1、2、3。该值给出连续播放的预读深度，拼接时旧段可提前排空。

ABI 1.119 起，级别 7 的直接对象或 Full A-JOC 可将全频上限由 17 提至 30。分别用 `OOA_CAP_AC4_DIRECT_SLOTS` 或 `OOA_CAP_AC4_AJOC_SLOTS` 查询，`required_flags` 仅填 `OOA_AC4_WIDE_OBJECTS`。创建时在原有的 `OOA_AC4_DIRECT_BIND_SLOTS` 或 `OOA_AC4_AJOC_BIND_SLOTS` 配置上追加同一标志。缓冲区按实际 `channels` 分配，直接对象含双低频至多 32 路，Full A-JOC 含单低频至多 31 路。各级别的计数和适用模式见[全频信号上限](formats/ac4-oamd.md#全频信号上限)。

`OOA_AC4_OBJECT_SIGNALS` 默认对应 1–17 路全频信号。`OOA_AC4_OBJECT_SIGNALS_LFE_FIRST` 表示第 0 路是 LFE，之后才是全频对象。此时 `ooa_ac4_block.channels` 计入 LFE。其更新包含活动状态、增益和优先级，宿主按增益送到 LFE 平面，跳过点声像计算。直接对象只在创建时追加 ABI 1.102 的 `OOA_AC4_DIRECT_LFE` 后才交付该模式。未追加时，带 LFE 的直接对象组返回 `OOA_UNSUPPORTED`，原有宿主只收到 `OOA_AC4_OBJECT_SIGNALS`。追加后，不带 LFE 的组仍按 `OOA_AC4_OBJECT_SIGNALS` 交付，宿主按每块的 `channel_mode` 区分。每块的实际长度取 `frames`。`start_sample` 从零起算，按[重构时钟](formats/ac4-ajoc.md#qmf-时钟与边界)累加。增益和扬声器映射由[场景渲染](formats/ac4-scene.md)处理。

## MPEG-H 的 C 接口

ABI 1.63 在函数表末尾追加六个工作线程入口。检查表长覆盖 `mpegh_diagnostic`，以零标志查询 `OOA_CAP_MPEGH_FD`。关闭该模块的库报告 `supported=0`，创建时返回 `OOA_UNSUPPORTED`。此能力覆盖 [MPEG-H LC Level 1–4 的立体声主节目](formats/mpegh-main.md)，限 48 kHz、CICP 2、频域长正弦窗和单个声道对。ABI 1.64 起另查 `OOA_CAP_MPEGH_FD_DEPENDENT`，有历史时自动接收相依帧。ABI 1.65 起查询 `OOA_CAP_MPEGH_FD_SHORT` 确认长短过渡和共用正弦短窗，八个 128 点变换共用一个 1,024 点 AU 时钟。ABI 1.66 起分别查询 `OOA_CAP_MPEGH_FD_KBD` 和 `OOA_CAP_MPEGH_FD_TNS` 确认 [KBD 窗与时域噪声整形](formats/mpegh-main.md#kbd-窗与-tns)。两项均由码流选择。ABI 1.69 起，`OOA_CAP_MPEGH_FD_SEPARATE` 表示左右声道可[分别选窗](formats/mpegh-main.md#左右声道独立选窗)。查询和创建仍使用零标志。单侧使用短变换时，两个声道仍在同一 PCM 块交付。HOA、交互与提示音混合另行处理。

ABI 1.126 起，向 `OOA_CAP_MPEGH_FD` 单独查询 `OOA_MPEGH_FD_BASELINE`，确认[Baseline Level 1–4 的频域子集](formats/mpegh-main.md#baseline-profile)。范围为 48 kHz、每 AU 1,024 个采样点的声床和低延迟点对象。主标记和兼容声明共同决定可用工具与路数上限。此标志仅用于查询，创建时仍按内容选择声床、对象或交互选项。HOA 由 LC 路径提供。

ABI 1.70 增加[声道组解码](formats/mpegh-main.md#声道组和扬声器顺序)。以零标志查询 `OOA_CAP_MPEGH_FD_BED`，创建时设置 `required_flags = OOA_MPEGH_FD_BED`。该模式接收单路、成对及低频元素组成的一个声道组。保留默认零标志时仍只接受单个立体声对。

ABI 1.129 起，以 `OOA_MPEGH_FD_BED_GROUPS` 单独查询 `OOA_CAP_MPEGH_FD_BED` 或 `OOA_CAP_MPEGH_FD_OBJECTS`。角色互异的声道组可[按码流顺序连续输出](formats/mpegh-main.md#多组声道的原样输出)。如需[保留组边界](formats/mpegh-main.md#保留各声床的分组边界)，创建时加入 `OOA_MPEGH_FD_BED_GROUPS` 并提供至 `ooa_mpegh_block.bed_group_start_mask` 的容量。位 i 为 1 表示 PCM 中第 i 路是某组的首路。各组可复用相同扬声器，组内角色保持唯一。对象信号排在全部声床之后。矩阵下混采用单独的创建选项。

ABI 1.111 的单组声床读取器可按[CICP 13 顺序](formats/mpegh-main.md#声道组和扬声器顺序)交付 24 路 PCM。用 `OOA_CAP_MPEGH_FD_BED` 单独查询 `OOA_MPEGH_FD_BED_22_2`。创建时组合 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_22_2`，原先较小的声床仍可读取。该选项限单组声床，旧宿主可以继续使用原标志。`ooa capabilities` 的 `mpegh_fd_bed_22_2` 独立报告这项扩展。

ABI 1.113 增加两项独立的 `required_flags` 查询。两项都沿用原有创建选项。

| 查询目标 | 单独传入的标志 | 读取结果 |
| --- | --- | --- |
| `OOA_CAP_MPEGH_FD_BED` | `OOA_MPEGH_FD_BED_22_2_INDEXED` | [完整 22.2 索引列表](formats/mpegh-main.md#声道组和扬声器顺序)按展开顺序交付。`cicp_speakers` 区分同方向的全频和低频信号 |
| `OOA_CAP_MPEGH_FD` | `OOA_MPEGH_FD_EARCON` | 裸 MHAS 主节目允许携带[标签 2049 提示音](formats/mpegh-earcon.md)。读取器校验包组，输出始终为主节目 PCM |

ABI 1.108 支持[码流内的被动下混矩阵](formats/mpegh-main.md#声床下混矩阵)。用零标志查询 `OOA_CAP_MPEGH_FD_BED_DOWNMIX`。创建时组合 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX`，向 `downmix_layout` 传入目标 CICP 布局。MHAS 在收到配置时选择矩阵，裸访问单元模式在创建时选择。`channels`、`cicp_layout`、`cicp_speakers` 和 `speaker_roles` 对应下混后的交错 PCM。重置保留目标。省略该标志时交付原声床。

目标编号取值为 1–63。前缀未覆盖目标字段时返回 `OOA_ABI_MISMATCH`，编号越界时返回 `OOA_INVALID_ARGUMENT`。布局未实现、选不到唯一矩阵或组合对象、HOA 时返回 `OOA_UNSUPPORTED`。

ABI 1.130 起，用 `OOA_MPEGH_FD_MAE` 单独查询 `OOA_CAP_MPEGH_FD_BED_DOWNMIX`。在声床下混选项中加 `OOA_MPEGH_FD_MAE`，读取器先按源组处理开关、增益和预设，再执行[编码矩阵](formats/mpegh-main.md#场景交互与编码矩阵)。`signal_mask` 的位号对应下混前的信号。目标布局有多份矩阵时，加 `OOA_MPEGH_FD_MAE_DOWNMIX` 并填写 `downmix_id` 选定其中一份。

ABI 1.71 的[低延迟对象](formats/mpegh-main.md#低延迟对象元数据)读取器以零标志查询 `OOA_CAP_MPEGH_FD_OBJECTS`，单独设置 `required_flags = OOA_MPEGH_FD_OBJECTS` 创建。默认能力覆盖单个对象组，组前可带声床。返回的 `channels` 是全部干声信号数。前 `channels - object_count` 路为声床，两个扬声器数组只覆盖这些位置。纯对象节目返回 `cicp_layout=0` 和两个空指针。

ABI 1.117 支持[连续的多对象组](formats/mpegh-main.md#多对象组)。向 `OOA_CAP_MPEGH_FD_OBJECTS` 单独查询 `OOA_MPEGH_FD_OAM_GROUPS`，创建沿用 `OOA_MPEGH_FD_OBJECTS`。每组分别维护更新时间与历史。跨组更新按 `begin_sample` 和全局 `signal_index` 排列，组前的声床占用最前面的信号编号。

ABI 1.115 起可向 `OOA_CAP_MPEGH_FD_OBJECTS` 单独查询 `OOA_MPEGH_FD_OAM_PRIORITY`。对象模式接收带动态优先级的元数据，保留全部信号，按原有增益渲染。该标志只用于查询，详见[字段组合](formats/mpegh-main.md#低延迟对象元数据)。

ABI 1.125 支持独立 AU [继承同配置预卷内的对象轨迹](formats/mpegh-main.md#预卷中的对象轨迹)。向 `OOA_CAP_MPEGH_FD_OBJECTS` 单独查询 `OOA_MPEGH_FD_OAM_PREROLL`，创建继续使用 `OOA_MPEGH_FD_OBJECTS`。连续输入时，复用组必须与历史中的轨迹和更新时间一致。

ABI 1.112 支持相依 AU [复用已解出的 OAM 子帧目标](formats/mpegh-main.md#相依帧复用)。向 `OOA_CAP_MPEGH_FD_OBJECTS` 单独查询 `OOA_MPEGH_FD_OAM_REUSE`。该标志仅用于查询，创建选项沿用原对象模式。

ABI 1.123 允许已知生效时间的码流显式选择 [OOA 末片时钟](formats/mpegh-main.md#跨-au-元数据时钟)。用 `OOA_MPEGH_FD_METADATA_AT_END` 单独查询 `OOA_CAP_MPEGH_FD_OBJECTS` 或 `OOA_CAP_MPEGH_FD_HOA`，创建时将此位加入相应模式。默认要求每次更新完整交付。

该模式只允许连续相依片，收到末片后在本 AU 应用完整更新。此前的 AU 复用 OAM 轨迹或保持 HOA 的增益端点。时钟以裁剪前的音频为准。宿主须保证 AU 连续，分段头只给出起止标志。

ABI 1.76 可用零标志查询 `OOA_CAP_MPEGH_FD_ELEMENT_LENGTHS`。各模式按配置自动读取[逐元素位数](formats/mpegh-main.md#声道元素位数)。[一阶环境声场](formats/mpegh-main.md#固定环境声场)另以零标志查询 `OOA_CAP_MPEGH_FD_HOA`。单独用 `required_flags = OOA_MPEGH_FD_HOA` 创建。返回 `hoa_order=1`、`hoa_normalization=OOA_HOA_N3D` 和四路 ACN 顺序的 PCM。纯声场的 `cicp_layout`、对象数和更新数均为零，扬声器和对象数组为空。没有声场时 `hoa_order` 为零。

ABI 1.82 起，以零标志查询 `OOA_CAP_MPEGH_FD_HOA_HIGHER`。成功后用 `OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER` 创建，可读一至三阶固定环境声场，分别有 4、9、16 个分量。纯声场逐块取 `channels` 作为 PCM 步长，`pcm[i * channels + k]` 是采样点 i 的第 k 个 ACN 分量。两种模式都要求输出覆盖 `hoa_normalization`。单独传入 `OOA_MPEGH_FD_HOA_HIGHER` 返回 `OOA_INVALID_ARGUMENT`。

ABI 1.131 起，用 `OOA_MPEGH_FD_BED` 单独查询 `OOA_CAP_MPEGH_FD_HOA`。使用 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_HOA` 创建[联合读取器](formats/mpegh-main.md#声床与-hoa-联合输出)。令 `H = (hoa_order + 1)²`，每帧的前 `channels - H` 路为扬声器，最后 `H` 路为 ACN/N3D 分量。扬声器数组仅覆盖前缀。分组掩码和高阶选项各自查询。

ABI 1.132 起，用 `OOA_MPEGH_FD_OBJECTS` 单独查询 `OOA_CAP_MPEGH_FD_HOA`。以 `OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_HOA` 创建[对象与声场联合读取器](formats/mpegh-main.md#对象与-hoa-联合输出)。可选声床占前 `channels - object_count - H` 路，其后依次为对象干声和 H 路 ACN。对象更新的 `signal_index` 是交织 PCM 帧中的通道序号，`uniform_spread_mask` 的第 0 位始终对应第一个对象。

ABI 1.133 起，以 `OOA_MPEGH_FD_MAE` 单独查询 `OOA_CAP_MPEGH_FD_HOA`。支持时可在纯 HOA、声床加 HOA、对象加 HOA 选项上叠加 `OOA_MPEGH_FD_MAE`。[场景交互](formats/mpegh-main.md#声场交互)以整个声场为单位执行开关、增益和切换组选择。混合组的位置调整只作用于其中的对象。类型 9 的[交互响度补偿](formats/mpegh-main.md#交互响度补偿)作用于交付 PCM，组增益字段保留各组原值。

ABI 1.83 新增两个零标志查询。支持 `OOA_CAP_MPEGH_FD_PREDICTION` 时，声道对根据码流自动选择[预测立体声](formats/mpegh-main.md#预测立体声)。支持 `OOA_CAP_MPEGH_FD_HOA_DIRECTIONS` 时，可在上述两位上追加 `OOA_MPEGH_FD_HOA_DIRECTIONS`，读取[方向与环境混合声场](formats/mpegh-main.md#方向与环境混合声场)。`channels` 始终为输出分量数。例如二阶声场即使只用两个传输槽，也应按九路分配输出。常规 SDK 关闭方向表，原有固定环境模式仍可用。

ABI 1.105 起，以零标志查询 `OOA_CAP_MPEGH_FD_FDP`。可用时库已编入本地[频域预测](formats/mpegh-main.md#频域预测)系数表，各模式的相依长窗按码流应用预测，无需创建标志。不可用时，普通声道置位 `fdp_data_present` 的 AU 返回 `OOA_UNSUPPORTED`，诊断消息为 `unsupported MPEG-H FDP`。ABI 1.104 及更早的库对该查询返回 `OOA_UNSUPPORTED`。此时 Python 的 `feature_support("mpegh_fd_fdp")` 返回 `None`，`capabilities()["mpegh_fd_fdp"]` 返回 `False`，系数表的实际状态取决于旧库构建选项。常规 SDK 不含此能力。

ABI 1.86 的 `OOA_CAP_MPEGH_FD_HOA_VARIABLE` 表示在 `OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER` 下支持[额外环境分量的逐帧分配](formats/mpegh-main.md#可变环境分配)。仅含环境和空槽时可直接使用常规 SDK。方向型槽还需指定 `OOA_MPEGH_FD_HOA_DIRECTIONS` 和包含方向节点的构建。

ABI 1.128 起，使用 `OOA_MPEGH_FD_METADATA_AT_END` 单独查询 `OOA_CAP_MPEGH_FD_HOA_VARIABLE`，确认[可变声场的末片时钟](formats/mpegh-main.md#可变声场的末片时钟)。已确认发送端在末片所在 AU 应用更新时，将该标志加入 HOA 配置。未收齐时，传输声道照常解码，槽分配和空间增益从上一帧的端点延续。方向和向量模式还需各自的能力与创建标志。

ABI 1.91 起，以零标志查询 `OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION`。启用[全带空间预测](formats/mpegh-main.md#全带空间预测)沿用 `OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER | OOA_MPEGH_FD_HOA_DIRECTIONS`。M=−1 或含向量槽时还需 `OOA_MPEGH_FD_HOA_VECTORS`。预测结果随 ACN/N3D 输出交付。

ABI 1.90 起，零标志查询 `OOA_CAP_MPEGH_FD_HOA_CODEBOOK` 可确定[向量码本](formats/mpegh-main.md#码本量化向量)是否可用。沿用向量标志。码本 0 还需 `OOA_CAP_MPEGH_FD_HOA_DIRECTIONS` 与对应的创建标志。

ABI 1.89 起，以零标志查询 `OOA_CAP_MPEGH_FD_HOA_HUFFMAN`。读取 [Huffman 标量向量](formats/mpegh-main.md#huffman-标量向量)时沿用下列向量模式，启用本地码表后自动按传输槽选择量化方式。

ABI 1.87 起，以零标志查询 `OOA_CAP_MPEGH_FD_HOA_VECTORS`。用 `OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER | OOA_MPEGH_FD_HOA_VECTORS` 接收 [8 位标量向量](formats/mpegh-main.md#标量量化向量)。最低环境阶 M=−1 的配置也需要这组选项，包括当前各帧均为方向或额外环境槽的情况。含方向槽时再追加 `OOA_MPEGH_FD_HOA_DIRECTIONS`。ABI 1.88 在同时启用这两个选项时支持[同槽换型](formats/mpegh-main.md#同槽方向与向量切换)。向量头和插值历史在预卷及裁剪前按传输槽推进，重置时清空。输出的 `channels` 仍由声场阶次决定。参见 [C11 样例及单块重试](../tests/mpegh_host.c)。

### 按组读取对象扩散

ABI 1.74 的[对象扩散](formats/mpegh-main.md#对象扩散)以零标志查询 `OOA_CAP_MPEGH_FD_SPREAD`，再以 `OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_SPREAD` 创建。单独指定扩散返回 `OOA_INVALID_ARGUMENT`。原有点对象模式仍要求均匀、零扩散。

`object_spreads[i]` 与 `object_updates[i]` 共用信号索引、时钟与借用期限。两个扩散端点 `first`、`last` 分别给出以度表示的开角半宽、半高和线性深度。`uniform_spread=1` 时只使用宽度，另外两项为零。关闭扩散时指针为空。

ABI 1.121 可向 `OOA_CAP_MPEGH_FD_SPREAD` 单独查询 `OOA_MPEGH_FD_OAM_PRIORITY`，对应 `mpegh_fd_spread_priority`。支持带动态优先级的三轴绝对更新时，按宽、高、深、优先级顺序读取 7、5、4、3 位。优先级标志只用于查询，仍以 `OBJECTS | SPREAD` 创建读取器。具体组合见[对象扩散](formats/mpegh-main.md#对象扩散)。

ABI 1.122 增加同一能力的 `OOA_MPEGH_FD_FIXED_SPREAD_REFRESH` 单标志查询，对应 `mpegh_fd_fixed_spread_refresh`。遇到[固定扩散的绝对更新](formats/mpegh-main.md#固定扩散的绝对更新)时，选中对象的宽度归零，高度和深度保留历史值。创建参数沿用 `OBJECTS | SPREAD`。

ABI 1.118 可向 `OOA_CAP_MPEGH_FD_SPREAD` 单独查询 `OOA_MPEGH_FD_GROUP_SPREAD`。创建时在 `OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_SPREAD` 上追加该标志，输出须覆盖 `uniform_spread_mask`。第 i 位对应第 i 路对象，置位代表均匀扩散。按每个更新的信号索引取位，同一对象的所有更新共用一位。

```c
const uint32_t bed = block.channels - block.object_count;
const uint32_t i = block.object_updates[j].signal_index - bed;
const uint32_t uniform = (block.uniform_spread_mask >> i) & 1u;
```

全体对象均匀扩散时 `uniform_spread` 为 1。沿用 1.74 创建选项时，各组须使用同一模式，掩码为零，使用原有 `uniform_spread`。见[编码示例和对照范围](formats/mpegh-main.md#按组扩散)。

`object_updates` 含 `object_update_count` 项，按起始采样点再按信号编号排序。每路的更新连续覆盖原始 AU，包括裁去的区间。对保留块内的第 `j` 点，先取 `k = trim_start + j`，选取 `begin_sample <= k < end_sample` 的更新。信号值在 `pcm[j * channels + signal_index]`。先将 `first`、`last` 两个端点分别换算成扬声器增益，再按 `(k - begin_sample + 1) / (end_sample - begin_sample)` 插值。端点携带角度、线性半径和线性增益。更新数组和 PCM 具有相同的借用期限。

清零 `ooa_mpegh_config`，填写 `struct_size`、`epoch`、`input_mode` 和所选标志，按下表准备配置，调用 `mpegh_create`。一个 epoch 使用同一主流标签和配置。MP4 解封装、时间戳与编辑列表归宿主管理。

| 输入模式 | 配置与数据 | 每次 `mpegh_push` 的消费范围 |
| --- | --- | --- |
| `OOA_BYTE_STREAM` | 任意分块的 [MHAS](formats/mpegh.md)，含配置包。`mhm1` 样本保留 MHAS 包头。设置 `raw_config=NULL`、`raw_config_bytes=0` | 最多一个包。分包缓冲只保留当前包已到达的字节 |
| `OOA_ACCESS_UNIT` | 从 [`mha1` 的 `mhaC` 记录](formats/mpegh-mp4.md)取出配置载荷，去除盒头、版本、级别、布局及长度字段。传入 `raw_config` 和 `raw_config_bytes`（1 至 65,535 字节），创建时复制 | 一个完整裸帧，最大 64 MiB |

1. 设置 `ooa_mpegh_block.struct_size`。默认模式至少覆盖 `pcm`，声道组模式需覆盖 `speaker_roles`，点对象模式需覆盖 `object_updates`，开启扩散时需覆盖 `object_spreads`，声场模式需覆盖 `hoa_normalization`。这一要求同时适用于 `push` 和 `finish`。容量不足时返回 `OOA_ABI_MISMATCH`，扩容后可重试同一输入。返回 `OOA_OK` 或 `OOA_NEED_INPUT` 时按 `consumed` 前移，继续提交剩余字节。配置、控制包和未收齐的包返回 `OOA_NEED_INPUT`。错误时 `consumed=0`。
2. 每个 `OOA_OK` 交付一个外层 AU。`pcm` 为交错 float，含 `frames * channels` 个数值。`cicp_layout` 为布局编号，显式列表、灵活声床或纯对象时为 0。`cicp_speakers[i]` 与 `speaker_roles[i]` 分别给出第 `i` 路的CICP 扬声器编号和 OOA 角色。类型 2 的编号按角度和镜像展开后精确匹配。PCM 与两个数组均借用至下一次推入、结束、重置或销毁。`trim_start + frames + trim_end = 1024`，各项按每声道计数。整帧裁掉时仍交付 AU，`frames=0`、`pcm=NULL`，重叠合成历史照常更新。
3. `access_unit` 和 `start_sample` 从零起算，后者只累计已保留的样本。`independent` 报告外层帧的独立位，`preroll_count` 记录内嵌前置帧数。冷启动使用前置帧恢复重叠，连续播放通过同配置的后续随机访问点时保留当前合成历史。裸帧的 `label=0`，`source_byte_offset` 与 `source_bytes` 按提交的裸帧计数。MHAS 的字节时钟包含所有包，当前 AU 的源范围从音频帧包头到其载荷末尾。
4. 输入结束后调用 `mpegh_finish`。先处理频变均衡可能交付的最后一个 `OOA_OK`，完整排空返回 `OOA_END`。末尾残包、待配对的裁剪包或缺末片的元数据返回 `OOA_TRUNCATED`。完整包或裸帧中的损坏语法返回 `OOA_CORRUPT`，超出解码范围的工具返回 `OOA_UNSUPPORTED`。`mpegh_diagnostic` 提供阶段、epoch、源字节、AU 序号和采样点。流错误持续到重置。
5. 换流或跳转时调用 `mpegh_reset`，传入新 epoch。读取器清空计数、分包、带内配置和合成历史，保留输入模式与裸帧配置。MHAS 从配置包重新开始。用 `mpegh_destroy` 释放读取器。

独立帧重置每路算术上下文，合成窗仍会跨帧重叠。跳转时从带预卷的独立入口或更早的独立帧开始解码，丢弃目标之前的输出。相依帧的算术历史可能跨越多个 AU，途中所有帧都要提交，包括整帧裁掉的 AU。重置后直接送入相依帧会返回 `OOA_UNSUPPORTED`。

[C11 宿主](../tests/mpegh_host.c)覆盖分包、裁剪、预卷、结构前缀和重置。另见 [Python 接口](PYTHON.md#mpeg-h-lc-主节目)。

### MPEG-H 被动下混均衡

ABI 1.120 用 `OOA_CAP_MPEGH_FD_BED_DOWNMIX` 单独查询 `required_flags = OOA_MPEGH_FD_DOWNMIX_EQ`。支持时在创建选项 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX` 上追加该标志，`downmix_layout` 指定目标布局。省略均衡标志只接收平坦矩阵。能力键为 `mpegh_fd_downmix_eq`。

ABI 1.124 用 `OOA_MPEGH_FD_ACTIVE_DOWNMIX` 单独查询同一能力。创建时给 `BED | BED_DOWNMIX` 追加这个标志，允许按所选矩阵的信令执行[主动下混](formats/mpegh-main.md#主动下混)。输入另有频变均衡时还需追加 `OOA_MPEGH_FD_DOWNMIX_EQ`。两个选项可同时启用，共用一次预读。被动输入继续按原有方式处理。

ABI 1.127 起，可向 `OOA_CAP_MPEGH_FD_BED_DOWNMIX` 单独查询 `OOA_MPEGH_FD_GROUP_DOWNMIX`。解码[多组输入](formats/mpegh-main.md#多个声道组的下混)时显式指定共同的 `downmix_layout`，每个声道组须有适用的编码矩阵。创建选项沿用单组接口，按码流另选主动下混和均衡。

- 主动矩阵或[频变响应](formats/mpegh-main.md#输入均衡器)需要预读。首个完整 AU 返回 `OOA_NEED_INPUT`。下一个音频 AU 使上一块可交付，`consumed` 计当前输入，块内的物理偏移、字节数、标签、时间戳、裁剪与预卷数描述输出所属的 AU。控制包保持待交付状态。
- 输入结束后循环调用 `mpegh_finish`，处理每次 `OOA_OK` 交付的块，直到 `OOA_END`。即使末帧全被裁掉，也会交付一次 `frames=0` 的块。`mpegh_reset` 丢弃未取块及滤波历史。平坦被动矩阵即时交付。

### MPEG-H 场景交互

使用 ABI 1.77 的函数表，检查 `written_size` 覆盖 `mpegh_select`，并以零标志查询 `OOA_CAP_MPEGH_FD_MAE`。在声床或对象选项上叠加 `OOA_MPEGH_FD_MAE`。对象模式可同时启用扩散。场景来源、预设和组权限见[场景交互](formats/mpegh-main.md#场景交互)。

1. 以完整的 `ooa_mpegh_interaction` 调用 `mpegh_interaction`。没有当前场景时，查询和选择均返回 `OOA_NEED_INPUT`。读取器未启用交互时返回 `OOA_INVALID_STATE`。场景、预设或切换组 ID 缺省时为 `OOA_MPEGH_NONE`。组和预设数组按声明顺序借用至下一次读取器操作。
2. 组的 `signal_mask` 第 i 位对应下混前第 i 个元数据元素。扬声器和对象各占一位，末尾的 HOA 声场整体占下一位，覆盖全部 ACN 分量。独立组的 `selected` 恒为真，切换组只有一个成员被选中。用 `on` 识别当前开启的成员。`allow_on_off`、`allow_member` 和 `allow_gain` 表示当前选择允许的操作。增益单位为 dB，下限可以为负无穷。
3. 将完整的 `ooa_mpegh_selection` 传给 `mpegh_select`，`required_flags` 设为 0。每次从指定预设开始，`preset_id=OOA_MPEGH_NONE` 从目录默认值开始。每个目标最多一条 `ooa_mpegh_control`，通过 `fields` 指明 `OOA_MPEGH_SET_ON`、`OOA_MPEGH_SET_GAIN`、`OOA_MPEGH_SET_MEMBER` 的组合。控制切换成员时，`switch_group=1`，`id` 为切换组 ID，`member` 为目标成员组 ID。
4. 无效 ID、重复目标、权限冲突或增益越界返回 `OOA_INVALID_ARGUMENT`。超出支持范围的预设返回 `OOA_UNSUPPORTED`。选择失败保留当前状态。成功时下一完整 AU 的 PCM 已包含组增益，OAM 端点增益仍在渲染时施加。
5. 裸 AU 重置保留配置与选择。MHAS 重置清空场景。重复同一外置场景的配置包后，须先重收同一场景再继续读取音频。输入结束后仍可查询，切换需先重置。

ABI 1.78 为 [MAE 位置和下混条件](formats/mpegh-main.md#对象位置和下混条件)分别提供能力查询，查询时 `required_flags=0`。原有函数表及组和控制数组的元素大小保持不变。

| 能力 | 创建选项与读取容量 |
| --- | --- |
| `OOA_CAP_MPEGH_FD_MAE_POSITION` | 在 `OOA_MPEGH_FD_OBJECTS` 与 `OOA_MPEGH_FD_MAE` 上加 `OOA_MPEGH_FD_MAE_POSITION`。交互视图至少覆盖 `positions`。 |
| `OOA_CAP_MPEGH_FD_MAE_DOWNMIX` | 在任一 MAE 模式上加 `OOA_MPEGH_FD_MAE_DOWNMIX`。配置和交互视图至少覆盖各自的 `downmix_id`，取值为 0–127。 |

`ooa_mpegh_interaction.positions[i]` 与 `groups[i]` 对应。读取 `allow_position` 后，按 `minimum`、`maximum` 给定的范围提交方位偏移、仰角偏移和半径倍率。关闭位置选项时指针为空。显式选择下混 ID 或启用编码矩阵时，交互视图至少覆盖 `downmix_id`。矩阵模式返回选中的 ID，包括按布局自动选中的矩阵。两项均省略时返回 `OOA_MPEGH_NONE`。

用户选择中只要有一条 `controls[i].fields` 含 `OOA_MPEGH_SET_POSITION`，就需提交覆盖 `positions` 的 `ooa_mpegh_selection`，并按控制数组的原始顺序提供同样数量的 `ooa_mpegh_offset`。只读取带标志的项。对象信号不随位置改变。宿主直接使用更新中的有效端点，避免再次叠加偏移。

## DTS 的 C 接口

从 ABI 1.8 起，宿主可用 `dts_create` 创建工作线程读取器。[C11 示例](../examples/c_dts.c)演示分块、排空与逐帧统计，[Python 接口](PYTHON.md)提供相同的生命周期。

`OOA_DTS_AUTO`、`OOA_DTS_COMPATIBILITY_BED`、`OOA_DTS_HD_MODE1_V1` 和 `OOA_DTS_HD_OBJECTS_V1` 均由原生解码器提供，需要含 VQ 和 HRA 的 [DTS 表](SDK_BUILD.md#原生-dts-core)。`full` 和 `read` 默认启用 `--with-dts-vq`。仅有 Core 表时，可查询 `OOA_DTS_NATIVE_AUTO` 并选用 `OOA_DTS_NATIVE_AUTO_V1`。具体能力以加载的库为准。

| `ooa_dts_config.presentation` | 能力查询 | 交付内容 |
| --- | --- | --- |
| `OOA_DTS_AUTO` | `OOA_CAP_DTS_DECODE`，四路高度另查 `OOA_CAP_DTS_FIXED_HEIGHTS` | 自动选择具名声道，逐帧验证并展开固定 7.1.4 |
| `OOA_DTS_NATIVE_AUTO_V1` | ABI 1.101，`OOA_CAP_DTS_DECODE` 加 `OOA_DTS_NATIVE_AUTO`，快照另加 `OOA_SCENE_CLONEABLE` | [原生声道自动选择](formats/dts.md#原生声道自动选择)，含固定 7.1.4。可用 `OOA_DTS_SELECT_EXSS_PRESENTATION` 指定 ExSS 节目 |
| `OOA_DTS_COMPATIBILITY_BED` | `OOA_CAP_DTS_DECODE` | 保留原有高度折叠的兼容声道床 |
| `OOA_DTS_UHD_OBJECTS` | `OOA_CAP_DTS_UHD_OBJECTS` | [多呈现 XLL 声道床、点对象与声场](formats/dts-uhd-objects.md)及其逻辑块绑定 |
| `OOA_DTS_HD_MODE1_V1` | `OOA_CAP_DTS_DECODE`，查询标志 `OOA_DTS_MODE1_SCENE` | OOA 实验性 XLLX Mode 1 模型，交付 7.1.4 声道床和独立点对象 |
| `OOA_DTS_HD_OBJECTS_V1` | `OOA_CAP_DTS_DECODE`，查询标志 `OOA_DTS_HD_OBJECT_SCENE` | [HD Objects v1](#dts-hd-objects-v1)，包含 Mode 1 v1、5.1 单点和按位置估算折叠增益的 7.1.4 双点 |
| `OOA_DTS_HD_OBJECTS_V1`，配置标志 `OOA_DTS_HD_EXPANDED_SOURCES` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_HD_EXPANDED_SOURCES` | [扩展对象源](#dts-hd-扩展对象源)，在 HD Objects v1 上增加 D0 前方三分量和 D4 五点 |
| `OOA_DTS_NATIVE_XLL_V1` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_NATIVE_XLL` | [独立 XLL](#独立-xll-声道床)，`profile` 为 `OOA_DTS_HD_MA` |
| `OOA_DTS_NATIVE_CORE_V1` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_NATIVE_CORE` | 原生 Core 具名声道，交付 `OOA_BASE_AUDIO` |
| `OOA_DTS_NATIVE_MONO_A_V1`、`OOA_DTS_NATIVE_MONO_B_V1` | ABI 1.41 且 `OOA_DTS_NATIVE_CORE` 可用 | AMODE 1 的 A 或 B 节目，交付中置和可选的独立 LFE |
| `OOA_DTS_NATIVE_XLL_CORE_V1` | ABI 1.17，`OOA_CAP_DTS_DECODE` 查询 `OOA_DTS_NATIVE_CORE` | 原生 XLL 主床，支持按声道身份合成 Core 差值，交付 `OOA_BASE_AUDIO` |
| `OOA_DTS_NATIVE_FIXED_HEIGHTS_V1` | 同上 | 原生固定 7.1.4，交付 `OOA_BASE_AUDIO`。要求逐帧还原四路高度 |
| `OOA_DTS_NATIVE_HD_OBJECTS_V1` | 同上 | 从原生 XLL 主床分离 HD 点对象，包含扩展对象源，交付 `OOA_COMPLETE_SCENE` |
| `OOA_DTS_NATIVE_ES_V1` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_NATIVE_XCH` | XCh 独立后中置，`profile` 为 `OOA_DTS_ES` |
| `OOA_DTS_NATIVE_96_24_V1` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_NATIVE_X96` | 88.2 或 96 kHz X96，`profile` 为 `OOA_DTS_96_24` |
| `OOA_DTS_NATIVE_HRA_V1` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_NATIVE_HRA` | [HRA](formats/dts.md#原生-dts-hd-hra) 具名声道床，`profile` 为 `OOA_DTS_HD_HRA` |
| `OOA_DTS_NATIVE_EXPRESS_V1` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_NATIVE_EXPRESS` | 独立 LBR 声道床，`profile` 为 `OOA_DTS_EXPRESS` |
| `OOA_DTS_NATIVE_EXPRESS_STEREO_V1` | ABI 1.40 且 `OOA_DTS_NATIVE_EXPRESS` 可用 | 所选资产的内嵌 FL、FR，`profile` 为 `OOA_DTS_EXPRESS` |
| `OOA_DTS_NATIVE_EXSS_MIX_V1` | ABI 1.43 且 `OOA_DTS_NATIVE_CORE` 可用 | [多资产混音](#exss-0-多资产混音)，按主声道床交付 `OOA_BASE_AUDIO` |
| `OOA_DTS_NATIVE_ACE_V1` | `OOA_CAP_DTS_DECODE`，单独查询 `OOA_DTS_NATIVE_ACE` | [DTS-UHD ACE 声道混合](#dts-uhd-ace-声道混合)，`profile` 为 `OOA_DTS_UHD_ACE` |

两种自动呈现按首个完整 AU（含预卷）选定解码器。固定高度流在 `OOA_DTS_AUTO` 和 `OOA_DTS_COMPATIBILITY_BED` 下均可报告 `OOA_DTS_HD_MA_X`，只有前者展开四路高度。`OOA_DTS_NATIVE_AUTO_V1` 的完整 XLL 帧报告 `OOA_DTS_HD_MA`。宿主按 `standard_heights` 和逐帧扬声器身份确认 7.1.4。HD 点对象须显式选择对象呈现。

使用快照前，核对 ABI 1.10 的 `dts_clone` 入口可用，并查询 `OOA_CAP_DTS_DECODE`。在 `required_flags` 中设置 `OOA_SCENE_CLONEABLE`。`OOA_DTS_AUTO` 和 `OOA_DTS_COMPATIBILITY_BED` 只传这一位。Mode 1、HD Objects 及其扩展源分别组合 `OOA_DTS_MODE1_SCENE`、`OOA_DTS_HD_OBJECT_SCENE` 或 `OOA_DTS_HD_EXPANDED_SOURCES`。创建读取器时省略 `OOA_SCENE_CLONEABLE`。

读取器借用本次调用的输入字节。每次成功返回的 `ooa_frame*` 拥有独立 PCM 和空间状态，跨读取、重置和读取器销毁保持有效，用 `frame_release` 释放。调用过程如下。

1. 对输入结构清零并设置 `struct_size`。`epoch` 标识时间轴，`start_sample` 为首个编码样本的有符号位置，`source_byte_offset` 为首个输入字节的位置。默认都为零。读取器以解码样本为时钟，容器的时间戳、编辑列表、预卷选择和裁剪由宿主管理。
2. `OOA_ACCESS_UNIT` 每次传一个完整 AU。`OOA_BYTE_STREAM` 从同步边界起接受任意非空分块。每次 `dts_push` 最多交付一帧。按 `consumed_bytes` 推进，重投未消费后缀。Core/HD 判断扩展归属可能读取下一帧的少量前缀。该前缀已计入消费量，首个源字节位置和 AU 实际长度分别从 `frame_info` 与 `dts_frame_info` 读取。
3. `OOA_NEED_INPUT` 表示本次字节都已接收。文件结束后循环调用 `dts_finish`，直至 `OOA_END`。两种调用只有 `OOA_OK` 交付非空帧。流错误后先读 `dts_diagnostic`，再调用 `dts_reset` 指定新时间轴及起点。预测帧依赖同步帧，使用 Core 残差的 XLL 需预卷才能恢复完整音频历史。
4. `frame_info` 报告零起始 AU 序号、编码字节偏移、采样率、起点与长度。同一时间轴保持采样率稳定。带 Core 的原生 XLL 等待帧按当帧兼容床报告扬声器身份，恢复时可能切换到更宽的声道床。声道绑定完整时，元素为 `OOA_DIRECT_SPEAKERS`，按元素的 signal ID 与扬声器顺序关联平面。`standard_heights` 确认本帧实际还原四条高度信号。`compatibility_fallback` 标识等待 XLL 或切流时交付的兼容信号。其他来源的帧调用 `dts_frame_info` 返回 `OOA_NOT_FOUND`。
5. UHD 对象模式用 `OOA_OBJECT` 和 `OOA_PHYSICAL_LINEAR` 表达阶跃。每 512 个基准时钟周期对应 512、1,024 或 2,048 个 PCM 样本。四倍频 [XLL 双频带](formats/dts-uhd-objects.md#双频带波形重构) 的单帧每路可达 16,384 个样本，宿主按 `ooa_frame_info.sample_count` 准备渲染缓冲。返回的时间均以 PCM 样本计。源信号保留原始幅度，增益存于对象状态，渲染时应用一次。用 `frame_signal`、`frame_element` 和 `frame_update` 查询，身份按逻辑索引保持，允许传输次序改变。类型 7 的多个元素可指向同一个信号，须按元素 ID 跟踪位置和平滑状态。对象组切换时，活动元素集合可能改变，原始信号继续保留。活动对象中临时停用的点保留元素 ID，目标增益变为零。激活源与波形的对应关系详见[对象绑定规则](formats/dts-uhd-objects.md#从码流到场景)。
6. 渲染时选用 `OOA_SCENE_PROFILE` 并核对 `OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。默认按声道床的角色匹配目标扬声器。目标布局不同时可选择[声道床适配](#声道床适配)。对象则按目标布局定位。双耳输出限 48 kHz，需处理滤波延迟与尾音。

文件 CLI 使用 `ooa inspect input.dtsuhd` 或 `ooa render input.dtsuhd --target 7.1.4 --output room.wav`，也可用 `--dts-uhd` 显式选择读取器。[普通和分片 MP4](formats/dts-uhd-objects.md#mp4-和分片-mp4) 通过 `ooa tracks film.mp4` 列目录，再用 `--stream N` 选轨。CLI 按 `OOA_ACCESS_UNIT` 送入解封装后的样本并将帧与诊断映射回文件偏移。C 读取器沿用连续的基本流字节位置。Core/HD 的压缩轨检查和未裁剪 PCM 导出见 [码流工具](formats/dts.md)。[独立传输库](TRANSPORT_API.md)另行提供压缩码流封装。

### ExSS 0 节目选择

ABI 1.42 起，`presentation` 决定解码方式，`exss_presentation` 选择[码流中的节目](formats/dts.md#exss-0-节目选择)。先核对 `api.abi_minor >= 42`，再按上表查询对应的原生解码器。`OOA_DTS_SELECT_EXSS_PRESENTATION` 仅用于读取器配置。自动选取声道时搭配 `OOA_DTS_NATIVE_AUTO_V1`，读取点对象时搭配 `OOA_DTS_NATIVE_HD_OBJECTS_V1`。以下配置读取第二个节目的原生 Core 声道。

```c
ooa_dts_config cfg = {
    .struct_size = sizeof(ooa_dts_config),
    .required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION,
    .presentation = OOA_DTS_NATIVE_CORE_V1,
    .exss_presentation = 1
};
```

- 节目编号为 0 至 7。多节目或多资产输入需显式选择，首个节目也要设置标志。选择适用于原生 Core 系列、独立 XLL 和 Express，`object_count` 保持为零。Express 同时保留 [ABI 1.24 入口](#原生-dts-express)，两种标志互斥。
- `dts_preroll` 与 `dts_push` 使用同一节目。`dts_clone` 保留逻辑资产及解码历史，`dts_reset` 保留节目编号并重新绑定资产。单资产节目可在时钟和扬声器位置相同的[独立 XLL 解码起点换号](formats/dts.md#独立-xll-跨段换号)。其他资产切换、节目缺失或同时启用多个资产时返回 `OOA_UNSUPPORTED`。
- `dts_frame_info` 的 `written_size` 覆盖整个 `exss` 后，若 `exss.present` 为 1，`exss.presentation` 和 `exss.asset` 分别为所选节目与逻辑资产 ID。默认读取时 `present` 为零。帧的字节区间覆盖整个 AU，时间轴采用所选输出的 PCM 采样率。

### ExSS 0 多资产混音

选择 `OOA_DTS_NATIVE_EXSS_MIX_V1`，将 `required_flags` 设为 `OOA_DTS_SELECT_EXSS_PRESENTATION`，并填写 `exss_presentation`（0 至 7）。单独查询 `OOA_CAP_DTS_DECODE` 的 `OOA_DTS_NATIVE_CORE` 标志并核对 `api.abi_minor >= 43`。此外每路输入都需要可用的原生解码器和[可执行的混音规则](formats/dts.md#exss-0-多资产混音)。

`dts_frame_info` 返回 `profile = OOA_DTS_EXSS_MIX`。在 ABI 1.43 及以上且 `written_size` 覆盖整个 `exss_asset_mask` 时，该字段给出活动资产集合。`exss.asset` 为最低活动 ID，例如掩码 `0x0a` 表示在资产 1 上混合资产 3。输出元素的扬声器身份决定平面次序。

ABI 1.48 起，原生读取器可在[多个 ExSS 子流](formats/dts.md#跨子流节目)中按最高层目录选择节目。`exss_presentation` 仍取 0 至 7。一个物理 AU 包含所有子流，整包模式每次提交整个 AU。跨子流时，逻辑资产 ID 为 `8 * 子流编号 + 子流内资产编号`。例如掩码 `0x101` 选择 ExSS 0 和 1 各自的资产 0。`exss_asset_mask`、`exss_drc` 和 `exss_xll` 使用同一编号。单独读取一个活动资产时，按其编码选择对应的原生读取器。

ABI 1.123 起，混音节目可在各层完整声明目录的共同边界[切换主床和补充资产](formats/dts.md#分段切换混音资产)。输出时钟和扬声器顺序保持一致。连续资产按逻辑 ID 延续解码历史，主副角色互换时须显式指定新的缩放或混音矩阵。独立 XLL 优先从本地完整帧起解，也可接续停用期连续预取的到期帧。中途首次出现并直接加入的内嵌 Core 需要独立预测和完整帧。`exss.asset`、`exss_asset_mask`、`exss_drc` 与 `exss_xll` 跟随实际交付组。

混音读取器支持持续传输的 Core、ES、96/24、HRA、MA、独立 XLL 和独立 LBR 资产在[停用期间预卷](formats/dts.md#混音资产的停用预卷)。切回时沿用该 ID 自身的解码历史，复用原有的呈现选项与帧信息。

ABI 1.49 起，核对 `api.abi_minor >= 49` 和 `OOA_DTS_NATIVE_CORE` 后，可在节目选择标志上追加 `OOA_DTS_EXSS_MIX_RESAMPLE`，也可同时启用下文的压缩比例。省略转换标志时仍要求各资产采样率相同。CLI 能力名为 `dts_exss_mix_resample`，`--dts-native-mix --presentation N` 在支持时自动启用。

- [异频节目](formats/dts.md#异频资产)按首个物理 AU 中最低活动资产 ID 的采样率输出。ABI 1.124 支持在启用 `OOA_DTS_EXSS_MIX_RESAMPLE` 时切换到异频主轨。预卷可确定初始时钟，重置后由新序列首个 AU 重新确定。检查 ABI 次版本及 `written_size` 后读取 `exss_mix_lookahead_samples`。该字段占用部分平台旧结构的尾部填充，仅按结构大小判断会误读旧库。ABI 1.49 支持 48/96 kHz，1.50 追加 44.1/88.2 kHz。`api.abi_minor >= 94` 时，同一开关接受 32、44.1、48 kHz 三个时钟族内的[多路组合](formats/dts.md#异频资产)，需要各路对应的解码器。外置 Core 可提供 11.025 kHz 主时钟。
- `exss_mix_lookahead_samples` 是所有转换器换算成输出样本后的最大前瞻，同频为 0。例如 192 kHz 主资产与 12、96 kHz 两路混音，分别需要 640、80 个输出样本，报告 640。PCM 时间轴已补偿，宿主按实际交付样本数推进。
- 异频时 `dts_push` 收齐首组返回 `OOA_NEED_INPUT`，收齐后续组后交付前一组。无分片时每组一个 AU。分片时沿用下文的共同边界，组长可以变化。帧的源位置、字节数、采样范围和 DRC/XLL 掩码均对应实际交付的组，排除预卷。
- `dts_clone` 保留滤波历史、待交付组和部分输入。`dts_finish` 排出末组，继续调用至 `OOA_END`。活动资产缺少 Core 分片时报告 `OOA_TRUNCATED`。持续同频的节目在本组收齐时交付。首次异频转换后保留一组输入直至排空。恢复同频时，本组 FIR 前瞻 `exss_mix_lookahead_samples` 归零。

ABI 1.44 起，可在 `required_flags` 中同时设置 `OOA_DTS_SELECT_EXSS_PRESENTATION | OOA_DTS_EXSS_MIX_DRC_PERCENT`，并将 `exss_mix_drc_percent` 设为 0 至 100 的整数。此设置只适用于 `OOA_DTS_NATIVE_EXSS_MIX_V1`。省略比例标志时，库按 100% 请求[混音前压缩](formats/dts.md#混音前动态范围压缩)。显式设置 0 时保留混音矩阵、声道缩放和后级增益。能力查询使用 `api.abi_minor >= 44` 和 `OOA_DTS_NATIVE_CORE`。比例标志仅供读取器配置使用。

当 `written_size` 覆盖整个 `exss_drc` 时，宿主可读取该 AU 的请求比例 `requested_percent` 和三个按逻辑资产 ID 编号的掩码。`asset_mask` 标记提供自身压缩系数的资产，`rev2_mask` 是其中使用 Rev2 的子集，`custom_mask` 标记提供共用系数的混音阶段。0% 时三个掩码均为零，参与混音的资产仍由 `exss_asset_mask` 给出。

ABI 1.45 起，混音节目按逻辑资产 ID 独立维护 [XLL 缓冲和切流状态](formats/dts.md#混音中的-xll-延迟)。检查 `api.abi_minor >= 45` 且 `written_size` 覆盖整个 `exss_xll` 后，按下表读取当帧位集。位号与 `exss_asset_mask` 一致。

| `ooa_dts_exss_xll` 字段 | 置位的资产 |
| --- | --- |
| `asset_mask` | 当前节目中承载 XLL 的资产 |
| `core_mask` | 本帧通过兼容 Core 或 ES 交付的资产 |
| `muted_mask` | 本帧处于等待或切流静音的独立 XLL 资产 |
| `fade_in_mask` | 本帧从切流静音恢复并逐样本淡入的独立 XLL 资产 |

任一资产使用兼容信号时，`compatibility_fallback` 为 1。只有全部活动资产同时静音或同时淡入，`hd_au_flags` 才设置对应的 `OOA_DTS_HD_XLL_MUTED` 或 `OOA_DTS_HD_XLL_FADE_IN`。局部静音时仍交付其余资产的解码结果，`base_decoded` 为 1。若某条 XLL 资产在正式输出中始终处于等待状态，`dts_finish` 报告截断。

`dts_preroll` 推进每路解码状态及混音增益历史。`dts_clone` 保留这些历史，`dts_reset` 则保留节目编号并重新读取初始配置。缺少可执行的混音规则时返回 `OOA_UNSUPPORTED`。见 [C11 示例](../examples/c_dts.c)和 [Python 示例](PYTHON.md#exss-0-多资产混音)。

### DTS Core 节目和对齐

先确认 `api.abi_minor >= 41` 并单独查询 `OOA_CAP_DTS_DECODE` 的 `OOA_DTS_NATIVE_CORE`。对于 [AMODE 1](formats/dts.md#双单声道和终止帧)，在 `ooa_dts_config.presentation` 明确选 A 或 B。独立 Core 流的 `required_flags` 与 `object_count` 均为零。选择由读取器保留，预卷、克隆和重置继续使用同一节目。普通 Core 与双单声道选择不匹配时，读取返回 `OOA_UNSUPPORTED`。

终止帧通过 `dts_frame_info` 报告 `core_padding_samples`，单位为每声道的输出样本。读取前核对 `written_size` 已覆盖该字段。片尾对齐属于时间轴的一部分，按完整的 `frame_info.sample_count` 推进。末尾可能有连续两个终止帧，继续读取直至 `OOA_END`。例见 [C11 宿主](../examples/c_dts.c)。

### 声道床适配

ABI 1.135 起，通用场景可以同时使用 `OOA_SCENE_ADAPT_BED` 和 `OOA_LAYOUT_CUSTOM`。按输出顺序提交 1–64 路，至少一只全频扬声器使用 `OOA_CUSTOM` 和唯一正整数 ID。床、零尺寸点源和 HOA 的分配规则见[通用场景自定义阵列](rendering.md#通用场景自定义阵列)。使用 `query_frame_render` 可以提前检查具体帧和目标。

ABI 1.22 支持在 `OOA_SCENE_PROFILE` 扬声器渲染器上选择[跨布局路由](rendering.md#声道床适配)。读取器仍交付原始声道床和独立对象。例如将 7.1.4 床和五个点对象输出到 5.1 时，宿主为渲染器准备六路 PCM，源帧保留十七条信号。

1. 查询 `OOA_CAP_SCENE_RENDER`，在 `ooa_capability_query.required_flags` 中设置 `OOA_SCENE_ADAPT_BED`。只有返回 `OOA_OK` 且 `supported == 1` 时才可使用。需要快照时可同时查询 `OOA_SCENE_CLONEABLE`。旧库对新标志返回 `OOA_UNSUPPORTED`。
2. 创建渲染器时将 `ooa_render_config.required_flags` 加上 `OOA_SCENE_ADAPT_BED`。目标须有受支持的扬声器几何。双耳和原生 OAMD 使用各自的布局规则，传入此标志返回 `OOA_UNSUPPORTED`。
3. `renderer_clone`、`renderer_reset` 和 `DtsHdSeekIndex` 保留所选规则。默认严格匹配仍会在目标缺少所需扬声器时返回 `OOA_UNSUPPORTED`。

### 独立 XLL 声道床

ABI 1.25 支持[无 Core 的 DTS-HD MA 声道床](formats/dts.md#原生-xll-主声道床)。启用 `OOA_BUILD_STREAMS` 即可使用，解码独立于 Core 表。对 `OOA_CAP_DTS_DECODE` 单独查询 `OOA_DTS_NATIVE_XLL`，需要复制读取器时再组合 `OOA_SCENE_CLONEABLE`。配置使用 `presentation = OOA_DTS_NATIVE_XLL_V1`，单节目默认配置的 `required_flags` 和 `object_count` 均为零。带 Core 的主床选择 `OOA_DTS_NATIVE_XLL_CORE_V1`。

每个 AU 交付一个 `OOA_BASE_AUDIO` 帧，扬声器顺序由 `OOA_DIRECT_SPEAKERS` 给出。原生解码可从 [25 个具名位置](formats/dts.md#声道组与位置)读取至多八路。按角色关联信号，例如前高 5.1.2 与 7.1 都有八路，最后两路分别为前高和后环绕。查询 `dts_frame_info`，在 `written_size` 覆盖 `hd_au_flags` 后读取两个互斥标志。

| 帧标志 | PCM 和时间轴 |
| --- | --- |
| `OOA_DTS_HD_XLL_MUTED` | 初始等待或切流静音，`base_decoded=0`，已绑定的各平面为零，时间按 `sample_count` 推进 |
| `OOA_DTS_HD_XLL_FADE_IN` | 换流后首个有效 AU 已执行线性淡入，`base_decoded=1`，可直接播放 |
| 两位均为零 | 正常解码，`base_decoded=1`，包括信号本身为零的帧 |

`dts_preroll` 推进缓冲和切流状态，预卷帧不占用正式输出时间。`dts_clone` 复制当前待用数据和剩余延迟，`dts_reset` 清空这些状态。如果当前资产段的正式输出只有等待或切换静音，改选另一份资产的 `dts_push` 或结束读取的 `dts_finish` 返回 `OOA_TRUNCATED`。到期帧缺少后续字节时同样返回 `OOA_TRUNCATED`，诊断指向当前物理 AU。详见 [C11 示例](../examples/c_dts.c) 和[宿主测试](../tests/dts_standalone_xll_host_tests.c)。

### 原生 DTS Express

ABI 1.21 增加独立 [LBR 解码](formats/dts.md#原生-dts-express)。设 `ooa_dts_config.presentation = OOA_DTS_NATIVE_EXPRESS_V1`，`object_count = 0`。默认 `required_flags = 0` 接收单节目单资产。

ABI 1.24 支持[按节目选择](formats/dts.md#express-节目选择)。先对 `OOA_CAP_DTS_DECODE` 单独查询 `OOA_DTS_SELECT_EXPRESS_PRESENTATION`。确认支持后，将同一标志写入配置的 `required_flags`，并填写 `express_presentation`（0 至 7）。显式选择首个节目也需设置标志。每个节目须指向一个独立 LBR 资产。选择随读取器保留，重置与克隆均沿用原节目。切换节目时用新配置创建读取器。示例见 [C11 宿主](../examples/c_dts.c) 和 [Python](PYTHON.md#dts-express-节目选择)。

ABI 1.128 起，`OOA_DTS_NATIVE_EXPRESS_V1` 可[指定 LFE 的 ADPCM 预测位宽](formats/dts-express-residual.md#指定-lfe-预测位宽)。默认按 LBR 初始化头解码。已从编码端确认位宽时，先核对 `api.abi_minor >= 128` 并以 `OOA_DTS_NATIVE_EXPRESS` 单独查询 `OOA_CAP_DTS_DECODE`。确认支持后，将 `OOA_DTS_EXPRESS_LFE16` 或 `OOA_DTS_EXPRESS_LFE24` 之一加入 `ooa_dts_config.required_flags`。可同时指定 `OOA_DTS_SELECT_EXPRESS_PRESENTATION` 或 `OOA_DTS_SELECT_EXSS_PRESENTATION` 中的一项。重置与克隆保留所选位宽。

两个位宽标志并用或用于其他呈现时，`dts_create` 返回 `OOA_UNSUPPORTED`。所选节目缺少 LFE 或所选位宽超过 ExSS 精度上限时，读取返回 `OOA_UNSUPPORTED`。LFE 块长与所选位宽、帧长和插值倍率冲突时，读取返回 `OOA_CORRUPT`。详见 [C11 宿主测试](../tests/dts_express_host_tests.c)。

读取[内嵌立体声](formats/dts.md#express-内嵌立体声)时，先确认 `api.abi_minor >= 40` 并查询 `OOA_CAP_DTS_DECODE` 的 `OOA_DTS_NATIVE_EXPRESS` 标志。将 `presentation` 设为 `OOA_DTS_NATIVE_EXPRESS_STEREO_V1`，可沿用上述节目选择。若所选资产缺少内嵌混音，读取返回 `OOA_UNSUPPORTED`。普通双声道资产使用 `OOA_DTS_NATIVE_EXPRESS_V1`。

首个 AU 需带 ExSS 静态字段及 LBR 解码器初始化。随后可沿用上一帧的配置。每个 AU 通常输出 1,024、2,048 或 4,096 个样本。2/3、1/3 带宽的帧长增加 50%，最大为 6,144 个样本。宿主按 `frame_info` 的 `sample_rate` 与 `sample_count` 分配输出，按返回的扬声器身份取样。呈现交付 `OOA_BASE_AUDIO`。两种自动模式均选择原声道床。

支持 `dts_preroll`、`dts_clone` 和 `dts_reset`。跳转时从初始化帧顺序预卷，或从已建立历史的快照继续。读取器报错后需重置并重新初始化。工作线程使用该路径，音频回调只消费准备好的 PCM。

### DTS-UHD 裸流同步定位

ABI 1.99 起，检查 `abi_minor`、`written_size` 覆盖 `dts_uhd_find_sync`，并以零标志查询 `OOA_CAP_DTS_UHD_SYNC`。`core` 已包含该能力。工作线程从任意字节接入或失步后调用 `dts_uhd_find_sync(data, byte_count, at_end, &out)`。函数只借用当前窗口。`ooa_dts_uhd_sync.struct_size` 至少覆盖 `required_bytes`，读取后续字段前检查 `written_size`。

| 结果 | 宿主操作 |
| --- | --- |
| `OOA_NEED_INPUT` | 丢弃前 `offset` 字节，保留余下内容，从候选起点补到总共 `required_bytes` 字节再提交。读到末尾时用 `at_end=1` 提交剩余内容 |
| `OOA_OK` | `offset` 是首个完整同步 AU 在本窗口内的字节偏移。`frame_bytes` 是物理长度，含 `ftoc_bytes` 字节的帧目录。`sample_count` 与 `sample_rate` 给出当前 AU 的时长 |
| `OOA_END` | 最后一个窗口已查完，`offset == byte_count` |

`full_channel` 为 1 表示完整声道混合，为 0 表示通用混合。按实际混合类型和解码能力选择读取器。重新接入时由宿主给出新的 epoch、起始采样点和绝对字节偏移，调用 `dts_reset` 或新建读取器，再从候选起点提交数据。跳过的压缩字节数无法推算丢失时长。XLL 可能仍在等待[预取数据](#dts-uhd-xll-峰值码率缓冲)，ACE 的连续输出依赖[预卷](#dts-声道预卷)。完整扫描示例见[码流工具](formats/dts-uhd.md#裸流同步定位)。

**失步后的输入窗口。** `dts_push` 的消耗量用于推进输入。截短的包可能吞入下一帧的开头，`diagnostic.source_byte_offset` 指向检测到错误时的位置，可能晚于真实同步字。支持恢复的宿主可回读文件，或保留上一物理 AU、失败输入及尚未提交的后缀。若新读取器也拒绝同一同步点的音频载荷，从该同步字之后继续查找，避免反复选中同一帧。

**按预计边界回查。** ABI 1.100 追加 `dts_uhd_recover_sync(data, byte_count, expected_offset, at_end, &out)`。它沿用 `OOA_CAP_DTS_UHD_SYNC` 和 `ooa_dts_uhd_sync`，需确认 `abi_minor >= 100`、`written_size` 覆盖该入口且指针有效。旧表仍可使用 `dts_uhd_find_sync`。

当 `diagnostic.byte_known` 有效且错误位置位于保留窗口内时，令 `expected_offset` 为 `diagnostic.source_byte_offset` 减去窗口首字节的绝对位置。取值范围为 0 到 `byte_count`，含两端。入口优先选择从预计位置开始的完整同步 AU，其次选择横跨该位置的首个完整同步 AU，最后才选择后续同步 AU。偏移为 0 时等同于普通查找。

`OOA_NEED_INPUT` 时，丢弃 `out.offset` 字节，并将 `expected_offset` 减去相同的数量，最小为 0。若预计位置的候选尚未收齐，函数保留整个窗口，`out.required_bytes` 从窗口开头计算。需保留的窗口超过 `UINT32_MAX` 时返回 `OOA_LIMIT_EXCEEDED`。[C11 示例测试](../tests/dts_uhd_host_tests.c)使用实际帧位置与错误诊断恢复跨包预取。

### DTS-UHD 帧时钟

ABI 1.122 在 `ooa_dts_uhd_sync` 和 `ooa_dts_info` 末尾追加 `ooa_dts_uhd_clock uhd_clock`。确认返回 `OOA_OK`、`written_size` 覆盖整个字段且 `rate_hz` 非零后读取。定位结果对应找到的同步帧，`dts_frame_info` 对应实际交付的物理 AU，包括 XLL 预取期间的静音帧和 ACE 排空时的最后一帧。

- `duration_ticks / rate_hz` 是帧长（秒）。例如 48 kHz 时钟的 512 个周期对应 192 kHz PCM 的 2048 个采样点。`start_sample`、预卷与容器裁剪使用 PCM 采样点。
- `sync_frame` 指示同步帧。仅 `time_code_present` 为真时，`((uint64_t)time_code_hi << 32) | time_code_lo` 表示显式传送的 [36 位时间码](formats/dts-uhd.md#裸流同步定位)。零值有效。缺省时由应用根据流的时基、回绕和连续性处理。

`ooa inspect` 在交付的帧中输出 `uhd_clock`。对象包含 `rate_hz`、`duration_ticks` 和 `sync_frame`，显式时间码另列为 `time_code`。

### DTS-UHD ACE 声道混合

在 ABI 1.23 及以上，用 [`--with-dts-ace`](SDK_BUILD.md#dts-uhd-ace) 构建的库提供实验性 [ACE 完整混音解码](formats/dts-uhd.md)。查询 `OOA_CAP_DTS_DECODE` 并指定 `OOA_DTS_NATIVE_ACE`。需要快照时再组合 `OOA_SCENE_CLONEABLE`。创建时 `presentation` 选择 `OOA_DTS_NATIVE_ACE_V1`，`object_count` 为零，默认 `required_flags=0`。完整调用见 [C11 示例](../examples/c_dts.c)。

每个 AU 产生 1,024 个样本，解码器需要一个 AU 的前瞻。第一次按整包调用 `dts_push` 返回 `OOA_NEED_INPUT`。下一包成功后交付前一包的 PCM、采样起点、字节位置和统计。字节流调用可一次读入多个包，仍按 `consumed_bytes` 推进。连续调用 `dts_finish` 排出最后一帧并取得 `OOA_END`。前瞻增加等待时间，保持音频时钟与长度，`delay_samples` 为零。损坏或截断的后继 AU 按其自身位置报告。

`dts_preroll` 只建立历史。首个正式 AU 仍从配置指定的起点开始。`dts_clone` 保留解码历史、半包、待交付的 PCM 及对应元数据。`dts_reset` 清除这些状态，保留预测选择及外部映射。两种输入模式均须从同步 AU 开始。

失步回查时，应保留最后一次交付的 AU 之后已读的全部字节，其中可能包含仍在等待前瞻的完整包。`diagnostic.source_byte_offset` 已计入待交付包的长度。重启后，前瞻决定何时交付 PCM，预卷决定能恢复多少重叠窗与预测历史。[实测结果](VALIDATION.md#ace-失步后的-pcm)随接入点和频谱配置变化。精确跳转可从已验证的更早位置预卷，或恢复解码器快照。

`ooa_dts_config.ace` 按完整字段组读取，旧结构的尾部填充保持忽略。默认的 `OOA_DTS_ACE_UNIFORM11` 采用表 9-56 的预测码。`OOA_DTS_ACE_UNARY21` 选择[实验规则](formats/dts-uhd.md#位分配预测)。若制作记录给出全部声道的编码顺序，填写 `source_count` 和 `source_roles`，按低频、单声道、立体声对排列。双声道流按左、右排列，分别编码的单声道按实际信号顺序排列。ABI 1.65 起，完整角色集合还能区分两种可能的[呈现头](formats/dts-uhd.md#声道顺序)。若两种解释同时成立且无法选出唯一声明，载体阶段返回 `OOA_UNSUPPORTED`。声明已确定、编码顺序与掩码或流分组冲突时，绑定阶段返回 `OOA_BINDING_UNRESOLVED`。

**频谱配置。** ABI 1.98 加入实验配置 [`envelope_v1`](formats/dts-uhd.md#宿主频谱配置)。查询 `OOA_CAP_DTS_DECODE` 时组合 `OOA_DTS_NATIVE_ACE | OOA_DTS_ACE_ENVELOPE_V1`，按需再加 `OOA_SCENE_CLONEABLE` 或 `OOA_DTS_UHD_REM`。确认支持后，在读取器的 `required_flags` 中仅加入配置位。`ace.prediction` 独立选择。

```c
ooa_dts_config config = {0};
config.struct_size = sizeof(config);
config.presentation = OOA_DTS_NATIVE_ACE_V1;
config.input_mode = OOA_ACCESS_UNIT;
config.required_flags = OOA_DTS_ACE_ENVELOPE_V1;
config.ace.prediction = OOA_DTS_ACE_UNARY21;
```

`dts_clone`、`dts_reset`、预卷及 `DtsUhdSeekIndex` 保留所选配置。`ooa_dts_ace_info.spectral_profile` 为 0 或 `OOA_DTS_ACE_ENVELOPE_V1`。读取新字段要求 `abi_minor >= 98` 且 `written_size >= offsetof(ooa_dts_ace_info, spectral_profile) + sizeof(uint32_t)`。1.97 及更早的读取器使用默认配置，收到新标志时返回 `OOA_UNSUPPORTED`。

**部分声道提示。** 确认 `api.abi_minor >= 95` 且原生 ACE 可用后，`source_count` 填编码信号总数。对未确认的位置填 `OOA_DTS_ACE_UNKNOWN_ROLE`。每个已知位置都参与[角色推导](formats/dts-uhd.md#部分声道提示)，包括有两种合法解释的呈现头。`source_count=0` 继续选择默认编码顺序。

```c
config.ace.source_count = 6;
for (unsigned i = 0; i < config.ace.source_count; ++i)
    config.ace.source_roles[i] = OOA_DTS_ACE_UNKNOWN_ROLE;
config.ace.source_roles[3] = OOA_SURROUND_RIGHT;
```

**由容器提供声道掩码。** ABI 1.81 起，先检查 `api.abi_minor >= 81` 和上述原生 ACE 能力。把 `OOA_DTS_ACE_CHANNEL_MASK` 加入读取器的 `required_flags`，将 MP4 的 `udts` 声道位图原样写入 `ace_channel_mask`。该标志只用于创建读取器。掩码按[表 B-5](formats/dts-uhd.md#声道顺序)表示扬声器集合，至少一位，至多九路全频和一路 LFE。结构未覆盖该字段时返回 `OOA_ABI_MISMATCH`，非法位图返回 `OOA_INVALID_ARGUMENT`。

每个同步 AU（含预卷）都按角色和高度核对声明。唯一解释与位图冲突时返回 `OOA_CORRUPT`，诊断指向冲突 AU。若位图仍允许多种解释，返回 `OOA_UNSUPPORTED`。编码顺序仍由码流或 `ace.source_roles` 确定。可另叠加 `OOA_DTS_UHD_BED_MASK_ORDER` 指定 REM 行序。克隆和重置均保留掩码。

ABI 1.66 起，[ACE 完整混音对象增益](formats/dts-uhd.md#完整混音对象增益)随实际交付的 PCM 更新。`frame_signal` 保留增益前样本。非单位增益写入 `output_gains` 的一个表项，`full_band_channels=UINT32_MAX` 适用于所有输出布局。绑定完成后，渲染器对含 LFE 的整组输出应用一次增益，再处理响度和 DRC。`ooa streams inspect dts-ace` 逐 AU 报告 `object_gain`。

ABI 1.67 起，向 `OOA_CAP_DTS_DECODE` 查询 `OOA_DTS_NATIVE_ACE | OOA_DTS_UHD_REM`，可另加 `OOA_SCENE_CLONEABLE`。确认 [REM 行序](formats/dts-uhd.md#渲染例外矩阵)后，创建读取器时在 `required_flags` 中加入 `OOA_DTS_UHD_BED_MASK_ORDER`。单行矩阵或各输入行完全相同的矩阵可省略行序。任一候选需要区分输入行且缺少该标志时，读取器在 `OOA_STAGE_BINDING` 返回 `OOA_UNSUPPORTED`。有全频输入行时，缺少显式平滑码会在载体阶段返回 `OOA_UNSUPPORTED`。仅含 LFE 或 LFE2 的混音没有矩阵输入行，可省略行序和显式平滑码。

绑定完整时，`frame_element` 在声道床的 `layout_mixes` 交付矩阵，`gain_smoothing` 取传输码对应系数。宿主自行复制时需保留混音、平滑参数和帧级 `output_gains`。裸流在[同步换布局](formats/dts-uhd.md#同步换布局)后还需保留 `reset_gain_history`，使新布局从自身的矩阵系数开始平滑。扬声器渲染能力另向 `OOA_CAP_SCENE_RENDER` 查询 `OOA_FRAME_LAYOUT_MIXES | OOA_LAYOUT_MIX_SMOOTHING | OOA_FRAME_OUTPUT_GAINS`。

通过 `dts_ace_frame_info` 读取 `ooa_dts_ace_info`。调用前核对函数表的 `written_size` 覆盖此入口。其他帧返回 `OOA_NOT_FOUND`。`declared` 按掩码顺序列出布局。读 `coded_roles[i]` 前先检查 `coded_known_mask` 的第 i 位。逐帧位预算统计属于当前交付帧，与码流工具的全程累计分开。

| `binding` | PCM 与渲染 |
|---|---|
| `OOA_DTS_ACE_UNIQUE` | 每组的角色唯一，按编码顺序交付 PCM 和具名声道床 |
| `OOA_DTS_ACE_EXTERNAL` | 外部提示确定了完整顺序，按 `declared` 重排 PCM 和具名声道床 |
| `OOA_DTS_ACE_PARTIAL` | 以编码顺序交付 PCM，信号 ID 从 1 开始。`scene_bound=0`，元素数为零。渲染返回 `OOA_BINDING_UNRESOLVED`，保留渲染器当前时钟 |

### 原生 DTS Core 系列

宿主可直接提交含 [ExSS 内嵌 Core](formats/dts.md#exss-内嵌-core) 的完整 AU。构造 19 用 `OOA_DTS_NATIVE_CORE_V1`，20 用 `OOA_DTS_NATIVE_HRA_V1`，21 按所需输出选择原生 XLL 主床、固定高度或 HD 对象。解码器按目录读取内嵌同步字。压缩输出另见[传输 ABI 1.4](TRANSPORT_API.md#提取兼容-core)。

ABI 1.46 支持[跨 AU 的兼容 Core](formats/dts.md#内嵌-core-分片)。核对 `api.abi_minor >= 46` 和 `OOA_DTS_NATIVE_CORE`，选择 `OOA_DTS_NATIVE_CORE_V1` 或双单声道 A/B。文件工具的能力名为 `dts_exss_core_span`。

- 整包模式下每次向 `dts_push` 提交一个物理 ExSS AU。未收齐时返回 `OOA_NEED_INPUT`。字节流模式可在任意字节处分块，包括一个分片中间。
- 每次交付一个完整 Core 帧。`frame_info.sequence` 逐帧递增，`access_unit` 和 `source_byte_offset` 指向本组首个 AU。`dts_frame_info.access_unit_bytes` 统计整组编码字节，包括 ExSS 头和同包的其他资产。容器宿主须分别保留各片的文件位置。
- 当 `written_size` 覆盖 `exss_core_aus` 时，该字段给出内嵌 Core 的物理 AU 数 1、2、4 或 8，其他输入为 0。旧宿主按帧处理 PCM 时可沿用原有前缀。需要计数物理 AU 时请读取该字段。
- `dts_preroll` 也逐个接收物理 AU。完成整组后再转入正式播放。对未收齐的组调用 `dts_finish` 返回 `OOA_TRUNCATED`。预卷错误保留在预卷阶段，诊断中的 AU、字节和采样位置均为未知。
- `dts_clone` 保留未完成的组及滤波器历史，`dts_reset` 清空两者。使用 `DtsHdSeekIndex` 时逐个调用 `append`，等待期间返回零计数，交付完整帧后进入渲染。

ABI 1.47 将分片支持扩展到 `OOA_DTS_NATIVE_XLL_CORE_V1`、`OOA_DTS_NATIVE_HRA_V1` 的 XXCH 和 `OOA_DTS_NATIVE_EXSS_MIX_V1`。核对 `api.abi_minor >= 47` 和 `OOA_DTS_NATIVE_CORE`，XXCH 还需 `OOA_DTS_NATIVE_HRA`。文件工具的能力名为 `dts_exss_core_alignment`。

- 各资产独立拼接 Core，在共同边界交付一个 PCM 帧。混音组最多缓存 8 个物理 AU。每路保持自己的滤波历史和 XLL 到期时间，混音矩阵按每个 AU 的时长更新。
- 这三种呈现允许在组内结束预卷。`exss_core_aus` 统计交付帧覆盖的正式 AU，取值 1 至 8。未分组的混音保持 0。`access_unit`、字节和采样位置均以首个正式 AU 为起点，`access_unit_bytes` 排除预卷字节。
- `exss_drc` 和 `exss_xll` 的资产位集分别合并本组正式 AU 的记录。任一时段使用兼容信号即置 `compatibility_fallback`。整帧静音或淡入标志要求所有正式时段都符合条件。分片收集期间的错误定位到当前 AU，整组解码失败定位到本组正式输入起点。

ABI 1.48 将相同的分组和预卷约定用于 `OOA_DTS_NATIVE_FIXED_HEIGHTS_V1` 和 `OOA_DTS_NATIVE_HD_OBJECTS_V1`。核对 `api.abi_minor >= 48` 和 `OOA_DTS_NATIVE_CORE`。CLI 能力名为 `dts_exss_core_spatial`。每个点对象的首段位置由初值给出，后续位置作为零时长的 `OOA_PHYSICAL` 更新，生效时间为对应 AU 的绝对起始样本。静态映射标志来自首个正式 AU，Core 残差标志和位置掩码覆盖整组。折叠方式变化时报告 `OOA_DTS_FOLD_MIXED`。

ABI 1.17 增加四种显式呈现，ABI 1.19 增加 DTS-ES 和 96/24，ABI 1.20 增加 HRA。构建时启用 `OOA_BUILD_STREAMS`，用 `OOA_DTS_CORE_TABLES_DIR` 指定通过校验的 DTS Core 表目录。宿主按上表分别查询所需的能力标志。

```c
#include <ooa/ooa.h>
#include <stddef.h>

ooa_status open_native_hd(const ooa_api_v1 *api, ooa_dts_reader **reader) {
    *reader = NULL;
    ooa_capability_query q = {
        .struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
        .required_flags = OOA_DTS_NATIVE_CORE
    };
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    ooa_status status = api->query_capability(&q, &cap);
    if (status != OOA_OK) return status;
    if (!cap.supported) return OOA_UNSUPPORTED;
    ooa_dts_config cfg = {
        .struct_size = sizeof(cfg), .input_mode = OOA_ACCESS_UNIT,
        .presentation = OOA_DTS_NATIVE_HD_OBJECTS_V1
    };
    return api->dts_create(&cfg, reader);
}
```

- `OOA_DTS_NATIVE_CORE` 仅用于能力查询。`ooa_dts_config.required_flags` 默认为零，可用于[选择 ExSS 节目](#exss-0-节目选择)。`object_count` 为零。原生 HD 对象直接包含 ABI 1.15 的扩展源，沿用点索引、波形、位置及逐帧折叠报告。含位置估算的声道床仍为近似值。
- 缺少 Core 表时，`OOA_DTS_NATIVE_CORE` 查询返回 `OOA_OK` 和 `supported == 0`，创建对应读取器返回 `OOA_UNSUPPORTED`。`OOA_CAP_DTS_DECODE` 的无标志查询与 `OOA_CAP_DTS_FIXED_HEIGHTS` 对应 `OOA_DTS_AUTO`，显式原生呈现按各自的能力标志查询。
- ABI 1.48 起，固定高度和 HD 对象支持跨 AU 的内嵌 Core。原生 XLL、固定高度和 HD 对象按 AU 时钟取得完整的 XLL 主床，支持[跨包重组](formats/dts.md#xll-跨包缓冲)。固定高度另需符合[四路高度绑定](formats/dts.md#固定-714-的数值规则)，HD 对象另需符合[对象扩展](formats/dts.md#dts-hd-objects-v1)的映射和波形。读取器按所选呈现交付，遇到超出范围的输入时通过 `dts_diagnostic` 报告失败阶段。
- `dts_frame_info.profile` 在原生 Core 呈现中为 `OOA_DTS_CORE`，在成功恢复的原生 XLL、固定高度和 HD 对象帧中为 `OOA_DTS_HD_MA`。宿主通过 `frame_info.intent`、`frame_element` 和 `hd_fold` 确认点对象及折叠方式。
- `OOA_DTS_NATIVE_XLL_CORE_V1` 和 `OOA_DTS_NATIVE_HD_OBJECTS_V1` 等待同步、缓冲或切流时，同速兼容帧报告 `OOA_BASE_AUDIO`、`compatibility_fallback=1` 及 `OOA_DTS_CORE` 或 `OOA_DTS_ES`。固定高度和跨采样率切入须先通过 `dts_preroll` 建立历史。若正式输出只有等待帧，`dts_finish` 返回 `OOA_TRUNCATED`。时间和字节偏移归属交付当帧，重组对象层的错误定位到交付 AU 起点。
- 支持整包、字节流、[预卷](#dts-声道预卷)和重置。每个完整 Core 帧都推进滤波历史，包括主床各声道独立编码的 AU。原生 XLL 快照保存同步状态、剩余延迟和待用字节。仅靠 ExSS 静态映射无法恢复已提前发送的 XLL 前缀。切换采样率、Core 声道配置或 LFE 模式时先重置，再按解码顺序预卷。ABI 1.18 起可复制原生读取器，ABI 1.19 的 XCh 和 X96 保留各自的预测及合成历史。X96 还保留零分配子带的伪随机生成器状态。

`OOA_CAP_DTS_DECODE` 的 `required_flags` 按下表查询。表中仅 Express 节目选择标志同时用于创建读取器。

| 查询标志 | 能力 | CLI 字段 |
| --- | --- | --- |
| `OOA_DTS_NATIVE_VQ` | [可选测量表](SDK_BUILD.md#原生-dts-core)，包括四阶 ADPCM、高频 VQ 及 64 倍 XLL 低频参考 | `dts_native_vq` |
| `OOA_SCENE_CLONEABLE` | `OOA_DTS_AUTO`、`OOA_DTS_COMPATIBILITY_BED` 和两种 HD 兼容入口的工作线程快照 | `dts_clone` |
| `OOA_DTS_NATIVE_AUTO \| OOA_SCENE_CLONEABLE` | `OOA_DTS_NATIVE_AUTO_V1` 的工作线程快照 | `dts_native_auto_clone` |
| `OOA_DTS_NATIVE_CORE \| OOA_SCENE_CLONEABLE` | 显式 Core 系列的工作线程快照，支持整包与字节流 | `dts_native_clone` |
| `OOA_DTS_NATIVE_XCH` | ABI 1.19，内嵌后中置扩展 | `dts_native_xch` |
| `OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE` | ABI 1.96，XLL 低带的 [D.9 倍频参考](formats/dts.md#倍频参考能力)，只用于能力查询 | `dts_native_xll_core_double_rate` |
| `OOA_DTS_NATIVE_X96` | ABI 1.19，D.9 与 VQ 表均可用 | `dts_native_x96` |
| `OOA_DTS_NATIVE_HRA` | ABI 1.20，含 D.2.2 的标准表和 VQ 表，支持 HRA 快照 | `dts_native_hra` |
| `OOA_DTS_NATIVE_EXPRESS` | ABI 1.21，LBR 第 9 章表和独立原生读取器 | `dts_native_express` |
| `OOA_DTS_SELECT_EXPRESS_PRESENTATION` | ABI 1.24，按 ExSS 0 节目索引选取一个独立 LBR 资产 | `dts_express_presentation_selection` |

`start_sample` 和 `sample_count` 按输出时钟计。48 kHz Core 的 512 个样本对应 X96 的 1,024 个样本，或双频带 192 kHz XLL 的 2,048 个样本。HRA 的不同输出时钟使用相同的标识，宿主按实际 `sample_rate` 及逐帧扬声器视图配置输出。带 Core 的高采样率 XLL 仍选择 `OOA_DTS_NATIVE_XLL_CORE_V1`。`OOA_DTS_NATIVE_CORE_V1` 保留原始 Core 布局和时钟。

`dts_clone(reader, new_epoch, &copy)` 保留半包、预卷阶段、原始样本时钟、字节偏移、声道映射、预测及滤波状态和对象增益历史。副本与源分别拥有状态，可独立重置或销毁。排空或错误状态返回 `OOA_INVALID_STATE`。旧库可能对新增查询组合返回 `OOA_UNSUPPORTED`。缺少快照能力时，宿主可从流首预卷。

### DTS-HD Mode 1 混合场景

ABI 1.13 增加 [Mode 1 v1](formats/dts.md#dts-hd-mode-1-v1) 的显式呈现 `OOA_DTS_HD_MODE1_V1`。能力查询的 `required_flags` 仅设置 `OOA_DTS_MODE1_SCENE`，返回 `OOA_OK` 且 `supported == 1` 时可创建读取器。旧库对这个查询返回 `OOA_UNSUPPORTED`。创建时填写 `presentation`，将配置的 `required_flags` 和 `object_count` 保持为零。默认的 `OOA_DTS_AUTO` 仍只交付声道。

- 读取器支持整包、字节流和[预卷](#dts-声道预卷)。同一 epoch 内采样率与床的扬声器身份固定，点对象数量和位置可逐 AU 改变。`dts_clone` 保留 XLL 缓冲和对象历史。对象选择标志 `OOA_DTS_SELECT_OBJECTS` 返回 `OOA_UNSUPPORTED`。
- 每个成功交付的 `OOA_COMPLETE_SCENE` 包含一个 ID 为 1 的 `OOA_DIRECT_SPEAKERS` 床及若干 `OOA_OBJECT`。对象索引 `n` 取值 0 至 3，对应的元素 ID 与信号 ID 均为 `0x100 + n`。每个对象在 AU 首样本有一个 `OOA_PHYSICAL_LINEAR` 初值，整帧保持该位置。坐标轴依次向右、向前、向上。
- `dts_frame_info.profile` 按 XLL 尾部标记报告 `OOA_DTS_HD_MA` 或 `OOA_DTS_HD_MA_X_IMAX`，`standard_heights` 标识四条已重构的高度信号。`available_ids` 与 `active_ids` 均按当前对象索引置位，例如对象 0 和 1 对应首个 32 位字的值 `3`。宿主按元素的信号 ID 关联 PCM。
- `OOA_COMPLETE_SCENE` 的范围限于此实验模型。缺少所需的 Mode 1 扩展时读取器返回 `OOA_UNSUPPORTED`，仅需兼容床时可另建 `OOA_DTS_COMPATIBILITY_BED` 读取器。默认配置要求目标包含床的全部角色，7.1.4 可直接接收。立体声输出需启用 `OOA_SCENE_ADAPT_BED`。

### DTS-HD Objects v1

ABI 1.14 增加 [HD Objects v1](formats/dts.md#dts-hd-objects-v1) 实验性呈现 `OOA_DTS_HD_OBJECTS_V1`。查询 `OOA_CAP_DTS_DECODE` 时，将 `ooa_capability_query.required_flags` 单独设为 `OOA_DTS_HD_OBJECT_SCENE`。查询返回 `OOA_OK` 且 `supported == 1` 后，将呈现值写入 `ooa_dts_config.presentation`。配置的 `required_flags` 和 `object_count` 均为零时，读取范围如下表。两种 HD 呈现共用上述对象 ID、逐 AU 初始位置、预卷、快照和时间轴规则，均交付整组对象。

| 码流子集 | 床和点对象 | `standard_heights` | `hd_fold` |
|---|---|---|---|
| Mode 1 v1 | 7.1.4 床及 D0、D1、D3 的 1、2、4 个点 | 1 | `OOA_DTS_FOLD_EXPLICIT` |
| 单层 D0 | 5.1 床及 1 个点 | 0 | `OOA_DTS_FOLD_EXPLICIT` |
| Mode 0 D1 | 7.1.4 床及 2 个点 | 1 | `OOA_DTS_FOLD_POSITION` |

读取 `ooa_dts_info.hd_fold` 前检查 `written_size >= offsetof(ooa_dts_info, hd_fold) + sizeof(uint32_t)`。该字段逐 AU 报告解码器如何从兼容混音中扣除对象贡献。`EXPLICIT` 使用码流中的折叠系数行，含原有的 `OOA_DTS_HD_MODE1_V1` 呈现。`POSITION` 按点的位置用 VBAP 估算折叠增益，得到的床是近似值。连续位置帧在 512 个采样内插值折叠增益，预卷建立相同的增益历史。D1 切换到显式行或重置后清空这段历史。`OOA_COMPLETE_SCENE` 表示该模型的声道和对象均已交付。声道呈现和 DTS-UHD 返回 `OOA_DTS_FOLD_NONE`。旧库返回较短的结构，宿主应将折叠方式视为未知。

5.1 床依次交付前左、前右、中置、LFE、左环绕和右环绕。后两路使用 `OOA_SURROUND_LEFT` 和 `OOA_SURROUND_RIGHT`，可直接选择 `OOA_5_1` 渲染。7.1.4 床可选择 `OOA_7_1_4`。床的扬声器身份改变时需要重置读取器并建立新时间轴。原有的 `OOA_DTS_HD_MODE1_V1` 仅接受表中第一行，后两行返回 `OOA_UNSUPPORTED`。

### DTS-HD 扩展对象源

ABI 1.15 为 `OOA_DTS_HD_OBJECTS_V1` 增加可选的 `OOA_DTS_HD_EXPANDED_SOURCES`。查询 `OOA_CAP_DTS_DECODE` 时将 `required_flags` 单独设为该标志。返回 `OOA_OK` 且 `supported == 1` 后，将同一标志写入 `ooa_dts_config.required_flags`，`object_count` 保持为零。旧配置读取以下两种扩展会返回 `OOA_UNSUPPORTED`，当次调用无场景帧。

| 码流子集 | 7.1.4 床之外交付的信号 | `hd_declarations` | `hd_fold` |
|---|---|---|---|
| D0 前方三分量 | C、L、R 三个独立单声道点，方位分别为 0°、−30°、+30°，仰角为 0°，增益为 1。宿主按 `frame_update` 的位置识别分量 | 1 | `OOA_DTS_FOLD_COMPONENTS` |
| D4 五点 | 每个点独立选择显式折叠或位置估算 | 5 | 全部显式为 `OOA_DTS_FOLD_EXPLICIT`，全部估算为 `OOA_DTS_FOLD_POSITION`，两者并存为 `OOA_DTS_FOLD_MIXED` |

所有 DTS-HD 对象呈现都在 `ooa_dts_info` 中报告以下两个字段。读取每个字段前，核对 `written_size` 覆盖其偏移加 `sizeof(uint32_t)`。

- `hd_declarations` 是本帧码流声明数。`available_ids` 和 `active_ids` 按交付的点索引置位。D0 三分量的两个位集首字均为 `0x07`，对应元素与信号 ID `0x100` 至 `0x102`。D4 首字为 `0x1f`，对应 ID `0x100` 至 `0x104`。
- `hd_position_mask` 的第 `i` 位为 1，表示解码器按点 `i` 的位置估算其在兼容混音中的贡献。含估算项的声道床为近似值。Mode 0 D1 的掩码为 `0x03`。D4 中若点 1 和 4 使用估算增益，掩码为 `0x12`。显式行与前方三分量的掩码为零。

连续 D4 以点索引保存各自的上一次位置目标。切换到显式行时保留该点的位置历史，后续回到位置估算时恢复插值。声明顺序改变不影响历史。退出 D4 或重置读取器时清空。精确跳转需要预卷至每个估算点都能取得上一个目标。详见[分量与混合场景](formats/dts.md#lcr-分量与五点混合场景)。

声道呈现和 DTS-UHD 的这两个字段均为零。旧库通过 `written_size` 标明可读范围。

### DTS 声道预卷

ABI 1.12 的 `dts_preroll(reader, bytes, byte_count)` 为 `OOA_DTS_AUTO` 和 `OOA_DTS_COMPATIBILITY_BED` 建立连续解码历史。DTS-HD 对象呈现与原生 Core 系列及 ACE 也沿用此接口。调用前核对相应的解码能力，并确认函数表的写入范围覆盖 `dts_preroll`。

1. 创建或重置读取器，指定正式输入的首样本位置与字节偏移。
2. 按顺序逐个提交同一条流中的前置 AU。即使读取器采用字节流模式，每次预卷也须传入一个完整 AU。成功返回 `OOA_OK`，解码器保留历史，调用方可以复用输入缓冲区。
3. 从目标 AU 调用 `dts_push`，首个输出的 AU 序号和帧序号均从 0 开始。首次 `dts_push` 或 `dts_finish` 结束预卷阶段。已经提交部分前缀时再预卷会返回 `OOA_INVALID_STATE`，原输入仍可继续。

流首可用零历史直接解出含 Core 残差的完整 XLL 帧。初始缓冲期间，两种自动呈现与 `OOA_DTS_COMPATIBILITY_BED` 可交付同采样率的 Core 或 ES，标记 `compatibility_fallback=1`。跨采样率起播及 `OOA_DTS_HD_MODE1_V1`、`OOA_DTS_HD_OBJECTS_V1` 的初始等待须预卷至首个完整 XLL 帧。自动高度或这两种对象呈现建立绑定后，切换 XLL 流 ID 需重置读取器。`OOA_DTS_NATIVE_HD_OBJECTS_V1` 仍可在同速等待和切流时交付兼容声道。

损坏的预卷数据通过 `dts_diagnostic` 报告阶段和 epoch。前置 AU 位于正式时间轴之前，诊断中的字节、AU 和样本位置均标为未知。读取器需重置才能接收后续输入。

### DTS-UHD 对象预卷

ABI 1.39 起，`OOA_CAP_DTS_UHD_OBJECTS` 支持 `dts_preroll`。从同步 AU 开始，按发送顺序逐包提交到目标 AU 之前。预卷建立目录、对象预测、分包静态元数据和 XLL 预取状态。启用 [PBR](#dts-uhd-xll-峰值码率缓冲) 时，同步目录与音频标记可以分属不同 AU。目标仍在等待区间时，首个正式输出的 `uhd_pbr.muted` 为 1。

预卷只推进读取器。需要复现连续渲染的平滑增益、动态范围包络或双耳滤波历史时，使用[读取器和渲染器的配对检查点](#dts-uhd-随机访问)。ABI 1.12 至 1.38 的 UHD 预卷返回 `OOA_UNSUPPORTED`。

### DTS-HD 对象的预卷起点

ABI 1.16 在 `ooa_dts_info.hd_au_flags` 中逐帧报告两项信息。宿主在连续解码时记录各 AU 的位置和标志。读取前确认 `written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(uint32_t)`。两位可以同时置位，仅用于这个输出字段。独立 XLL 使用位 2 和 3 描述[等待与切流](#独立-xll-声道床)。其他声道呈现和 DTS-UHD 将该字段置零。

| 标志 | 当前 AU 的含义 | 对预卷的影响 |
|---|---|---|
| `OOA_DTS_HD_STATIC_FIELDS`（位 0） | 扩展子流 ExSS 携带静态映射 | 可从此处读取映射。缺少该位的 AU 继承前面的映射 |
| `OOA_DTS_HD_CORE_RESIDUAL`（位 1） | 主 XLL 至少有一路相对 Core 编码差值 | 还原连续 PCM 可能依赖此前全部 AU 的 Core 解码历史 |

没有解码快照时，从能恢复静态映射和各对象折叠增益历史的 AU 开始预卷。静态映射只给出声道配置。目标区间涉及 Core 差值、历史覆盖范围尚未验证或旧库缺少该字段时，从流首按解码顺序预卷。到达目标 AU 后改用 `dts_push`，再按样本范围裁剪。

### DTS-HD 的 C++20 索引

安装的 [`ooa/dts_seek.hpp`](../include/ooa/dts_seek.hpp) 提供 `ooa::DtsHdSeekIndex`。自动声道索引使用 ABI 1.101 的 `OOA_DTS_NATIVE_AUTO_V1`。`OOA_DTS_HD_MODE1_V1` 和 `OOA_DTS_HD_OBJECTS_V1` 的索引使用 ABI 1.16，`OOA_DTS_NATIVE_HD_OBJECTS_V1` 使用 ABI 1.17。原生 Core、[带 Core 的 XLL 主床和固定 7.1.4](formats/dts.md#带-core-的无损声道床与固定高度)索引使用 ABI 1.18，要求读取器支持 `OOA_DTS_NATIVE_CORE | OOA_SCENE_CLONEABLE`。ES 与 96/24 使用 ABI 1.19，双单声道与终止帧使用 ABI 1.41。原生 HRA 使用 ABI 1.20，Express 默认使用 ABI 1.21，显式指定节目使用 ABI 1.24，内嵌立体声使用 ABI 1.40，独立 XLL 使用 ABI 1.25。在工作线程通过 `OOA_CAP_DTS_DECODE` 确认所选呈现。另用 `OOA_SCENE_CLONEABLE` 查询目标的 `OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。构造函数接收场景渲染配置、HD 读取配置、检查点间隔和数量上限。读取配置使用 `OOA_ACCESS_UNIT`，epoch 由渲染配置指定。HD 对象为 48 kHz。HRA 用 `OOA_DTS_NATIVE_HRA_V1`，按解码时钟设置渲染采样率，XBR 或 XXCH 采用 Core 时钟，带 X96 的声道床为 88.2 或 96 kHz。采样率与组合限制见[原生 HRA](formats/dts.md#原生-dts-hd-hra)。Express 用 `OOA_DTS_NATIVE_EXPRESS_V1`，按所选节目的采样率创建索引，检查点保留音调尾部、预测、重叠和低频历史。双耳目标限 48 kHz。HRA 的检查点保存读取器与渲染器快照，包含后环绕预测、合成滤波及低频历史。按解码顺序调用 `append(offset, au)`，结束时调用 `finish()`。

异频混音的最后一个解码帧由 `finish` 交付，随后排出双耳渲染尾部。使用回调时向 `append(offset, au, visit, check)` 和 `finish(visit, check)` 传入同一组回调。可选的 `check` 在渲染前接收交付帧的 `ooa_frame_info` 与 `ooa_dts_info`，容器宿主可据此核对源区间。滤波前瞻与渲染器的 `delay_samples` 分开报告。

`read(start, count, epoch, read_at, visit)` 使用相对首个 `append` 的样本序号。容器编辑由宿主处理。传给 `read_at` 的偏移沿用 `append` 的值，允许离散的文件位置。它与读取配置的连续字节起点分开。回调恰好填写一个完整 AU。输出回调与下文的 UHD 索引一致。

使用可复制的原生读取器时，可在首次 `append` 前按顺序调用 `index.preroll(offset, au)`。每次提交一个完整 AU，`offset` 用于定位预卷错误。`ooa_dts_config.start_sample` 和 `source_byte_offset` 指向首个正式 AU。预卷只推进解码器，首个检查点保留预取的字节、Core 合成滤波与对象历史。区间回读从检查点恢复，宿主只需为正式 AU 提供 `read_at` 数据。旧库仅支持重放的对象读取器需要从流首建表。预卷解码出错后重新建表。

返回值中的 `preroll_frames` 从渲染检查点计到目标样本。`decoder_preroll_frames` 只统计检查点前为恢复解码状态提交的 PCM 帧数，包含冷启动逆折叠超出范围后从头重放的开销。`bytes_read` 统计全部已读编码字节。索引按呈现查询快照能力。可用时，检查点同时保留读取器和渲染器，`decoder_preroll_frames` 为 0。旧库缺少对象读取器快照时按 AU 重放，遇到 Core 差值时可能需要回到流首。

### DTS-UHD 节目选择

ABI 1.28 用 `OOA_CAP_DTS_UHD_OBJECTS` 查询 `OOA_DTS_SELECT_UHD_PRESENTATION`。以下配置选择第二个可选节目。省略标志时，第一个可选节目为默认值。该标志与 `OOA_DTS_SELECT_OBJECTS` 互斥，两者均可与点索引和增益规则组合。

```c
ooa_dts_config cfg = {
    .struct_size = sizeof(cfg),
    .required_flags = OOA_DTS_SELECT_UHD_PRESENTATION,
    .input_mode = OOA_ACCESS_UNIT,
    .presentation = OOA_DTS_UHD_OBJECTS,
    .uhd_presentation = 1
};
```

- `uhd_presentation` 的取值为 0 至 31，计数跳过仅提供依赖素材的 AP。单一 AP 的序号恒为 0。输入字段过短返回 `OOA_ABI_MISMATCH`，越界返回 `OOA_INVALID_ARGUMENT`，当前同步目录缺少所选节目时返回 `OOA_UNSUPPORTED`。重置和克隆均保留序号。
- 多 AP 帧调用 `dts_frame_info` 需要覆盖到 `ooa_dts_info.uhd_waveform_count`。单 AP 沿用旧结构前缀。读取新字段前核对 `written_size`。`uhd_presentation_count` 和 `uhd_waveform_count` 对应全流，`ooa_frame_info.signal_count` 对应该帧交付的平面数。
- `uhd_selectable_mask` 保留原始可选位。`uhd_presentation_index` 和 `uhd_presentation_mask` 按[码流原始索引](formats/dts-uhd-objects.md#选择节目)报告所选 AP 和含依赖项的集合。按 ID 选择时，索引为 `UINT32_MAX`，掩码仅标出含所选 ID 的 AP。
- C++ 的 `dts_uhd_config` 第四个参数及 `DtsUhdSeekIndex` 第七个参数为可选序号。`last_uhd_info()` 返回最近一次交付的 AU 信息，区间读取保持该值。

### DTS-UHD 声道床

ABI 1.31 的 `OOA_DTS_UHD_OBJECTS` 读取器可交付[类型 0 声道床](formats/dts-uhd-objects.md#声道床与波形顺序)。默认接受单声道床。已确认多声道 XLL 波形按掩码位升序、左先右后排列时，先向 `OOA_CAP_DTS_UHD_OBJECTS` 查询 `OOA_DTS_UHD_BED_MASK_ORDER`，再将该位写入 `ooa_dts_config.required_flags`。C++ 的 `dts_uhd_config` 第六个参数和 `DtsUhdSeekIndex` 第九个参数传入同一标志。

- 每个活动床对应一个 `OOA_DIRECT_SPEAKERS` 元素，ID 为 `1 + 256 × object_id`。第 i 路派生信号 ID 为 `65537 + 256 × object_id + i`，i 从零开始。按平行的扬声器与信号数组取样，派生平面已含对象增益。计数 `uhd_waveform_count` 只包括原始波形。
- 读取 `ooa_dts_info.uhd_default_channel_mask` 必须同时检查 `api.abi_minor >= 31` 和 `written_size` 覆盖完整字段。该字段在部分平台占用旧结构体尾部的填充字节。默认 AP 的活动内容全为声道床时，`uhd_default_representation=0` 且掩码为表 B-5 的非零扬声器并集。两项同时为零表示本帧缺少默认节目类型信息。

### 按布局替换混音

通过 `OOA_CAP_DTS_UHD_OBJECTS` 查询 `OOA_DTS_UHD_REM`，读取器自动交付[类型 0 和 4 的矩阵](formats/dts-uhd-objects.md#渲染例外矩阵)。渲染时向 `OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL` 查询 `OOA_FRAME_LAYOUT_MIXES`。ABI 1.32 起，非零平滑需在解码和渲染的能力查询中再加 `OOA_LAYOUT_MIX_SMOOTHING`。CLI 以 `dts_uhd_rem_smoothing` 报告解码能力。创建读取器或渲染器时均省略这些查询位。

ABI 1.33 起，[类型 6 和 7 的点对象](formats/dts-uhd-objects.md#三维点对象的矩阵)也可带矩阵。分别向 `OOA_CAP_DTS_UHD_OBJECTS` 和目标场景渲染能力查询 `OOA_POINT_LAYOUT_MIXES`。CLI 以 `dts_uhd_point_rem` 报告解码能力。这个标志只用于查询，创建帧时仍使用下方的既有标志。

`OOA_OBJECT` 携带矩阵时，全部运动段须为 `OOA_PHYSICAL_LINEAR`，IAMF 增益轨为空。系数项只能引用本元素的唯一信号。匹配时矩阵系数替代位置和运动增益计算出的目标值。未匹配时恢复当前运动段的声像。两条路径沿用同一套扬声器增益历史。类型 7 共享波形的多个点中，只有源索引 0 携带贡献项，复制时也要保留其余点的空行。

`ooa_element_view.layout_mixes` 借用帧内的 `ooa_layout_mix` 数组。每项的 `speakers` 描述全频输出，`terms` 中每个 `ooa_mix_term` 将帧内 `signal_id` 乘以有符号线性 `gain`，累加到从零开始的 `output`。空系数表将全频贡献的目标增益设为零。候选优先级和区间规则见[渲染文档](rendering.md#按布局替换混音)。

重建帧时保留原始输入平面，填充 `ooa_element_desc.layout_mixes` 及各层数组的数量、步长和结构大小。数组非空时设置 `ooa_frame_desc.required_flags` 中的 `OOA_FRAME_LAYOUT_MIXES`。若 `gain_smoothing` 非零，再设置 `OOA_FRAME_GAIN_SMOOTHING`。若 `reset_gain_history` 非零，还需 `OOA_FRAME_RESET_GAIN_HISTORY`。`OOA_LAYOUT_MIX_SMOOTHING` 只用于能力查询。旧版短视图读取带矩阵的元素会收到 `OOA_ABI_MISMATCH`。矩阵为空时继续支持旧视图。

### 物理点空间控制

ABI 1.34 在元素末尾追加可选的 `point_controls` 指针。先确认函数表的 `abi_minor >= 34`，再按用途查询 `OOA_CAP_DTS_UHD_OBJECTS`、`OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。CLI 报告键为 `dts_uhd_point_controls`。独立的[矩阵能力](#按布局替换混音)仍按原方式查询。

- `ooa_element_view.point_controls` 指向帧持有的 `ooa_point_controls`。指针及其数组随帧释放。旧视图能读取普通元素，遇到带空间控制的元素且容量不足时返回 `OOA_ABI_MISMATCH`。
- `snap_angle` 为全开角。模式 `arc_cap=0` 使用宽度和高度，`1` 使用水平弧长角和球冠开角。`spreads` 为按时间排列、互不重叠的 `ooa_point_spread` 数组。每项的 `begin` 和 `end` 表示相对帧首的半开采样区间，空隙恢复点声源。所有角度均为 0 至 360 度。
- `excluded` 包含角色唯一的具名全频 `ooa_speaker`。前、后高度对按位置区分 60° 层与常规高度层。省略位置时排除该角色的任意高度。枚举末尾追加 `OOA_TOP_REAR_CENTRE`、`OOA_BOTTOM_FRONT_CENTRE`、`OOA_BOTTOM_FRONT_LEFT`、`OOA_BOTTOM_FRONT_RIGHT`，值为 31 至 34。
- 重建时仅对运动段均为 `OOA_PHYSICAL_LINEAR`、IAMF 增益轨为空的 `OOA_OBJECT` 设置 `ooa_element_desc.point_controls`。非空指针要求在 `ooa_frame_desc.required_flags` 中加入 `OOA_FRAME_POINT_CONTROLS`，该位仅用于 `frame_create`。填写结构大小、数组长度和步长，输入只在调用期间借用。

[绑定范围](formats/dts-uhd-objects.md#增强点对象控制)与[计算公式](rendering.md#物理点空间控制)分别说明码流参数与渲染行为。

### 物理点几何

ABI 1.35 在 `ooa_element_view` 与 `ooa_element_desc` 末尾增加可选指针 `point_geometry`。先检查 `api.abi_minor >= 35`，再按用途查询 `OOA_CAP_DTS_UHD_OBJECTS`、`OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。CLI 以 `dts_uhd_point_geometry` 报告解码支持。

- `ooa_point_geometry.screen_linked` 为 1 时，`width_azimuth` 是制作参考屏的水平全开角，单位为度，范围为 `(0,180]`。`aspect_ratio` 是有限正宽高比。关闭联动时三个字段均置零。
- `radii` 是按起点排序的 `ooa_point_radius` 数组。每个 `[begin,end)` 为帧内半开采样区间，区间互不重叠。两个归一化半径 `radius`、`radius_aux` 有限且非负，区间之间的空隙均按半径 1 渲染。点声源方向来自运动向量，零半径也要提供有效方向。
- `point_geometry` 可独立使用或与 `point_controls` 同时使用。两者都要求元素为 `OOA_OBJECT`，运动段全为 `OOA_PHYSICAL_LINEAR` 且 IAMF 增益轨为空。布局矩阵优先级与计算公式见[物理点几何](rendering.md#物理点几何)。
- 宿主重建帧时，为非空指针在 `ooa_frame_desc.required_flags` 中加入 `OOA_FRAME_POINT_GEOMETRY`。此标志仅用于 `frame_create`，相同数值在 DTS 读取器中用于选择对象。输入在调用期间借用，读取视图与其嵌套数组由帧持有。旧视图容量不足且元素含几何参数时返回 `OOA_ABI_MISMATCH`。
- 播放屏幕沿用场景渲染配置的 `adm_screen_mode`。默认取 58° 和 1.78。`OOA_ADM_SCREEN_GIVEN` 使用 `adm_screen` 指定的极坐标或 Cartesian 屏幕，`OOA_ADM_SCREEN_NONE` 关闭映射。扬声器、双耳和随机读取共用这套设置。

### DTS-UHD Ambisonics 声场

ABI 1.30 通过 `OOA_CAP_DTS_UHD_OBJECTS` 查询 `OOA_DTS_UHD_HOA`。该标志只用于能力查询。现有 `OOA_DTS_UHD_OBJECTS` 读取器按码流自动区分[声场](formats/dts-uhd-objects.md#ambisonics-声场)与点对象。完整 CLI 在 `ooa capabilities` 中报告 `dts_uhd_hoa`。

- 每个活动声场对应一个 `OOA_HOA` 元素，ID 为 `1 + 256 × object_id`。`hoa_normalization` 为 `OOA_HOA_SN3D`，每个 `signal_ids[i]` 和 `hoa_components` 中同一序号的阶、度对应。按 ACN = 阶 × (阶 + 1) + 度取得分量编号。
- 派生信号 ID 为 `65537 + 256 × object_id + ACN`。各分量已包含矩阵和对象增益。原始 XLL 波形仍可独立读取，`uhd_waveform_count` 只统计原始波形。`signal_count` 还包含本帧实际交付的派生平面。按场景元素混音可避免重复叠加。
- `ooa_dts_info.written_size` 覆盖 `uhd_default_representation` 时，4、6、7 分别表示默认节目当前帧为纯声场、纯点对象或混合内容。值为 0 时按上文的声道掩码判断。

### DTS-UHD 对象选择

ABI 1.11 通过 `OOA_CAP_DTS_UHD_OBJECTS` 协商 `OOA_DTS_SELECT_OBJECTS`，查询时可同时要求 `OOA_FRAME_GAIN_SMOOTHING` 和 `OOA_SCENE_CLONEABLE`。创建读取器时设置选择标志，组与对象均使用码流中的原始 ID。

```c
ooa_dts_config cfg = {
    .struct_size = sizeof(cfg),
    .required_flags = OOA_DTS_SELECT_OBJECTS,
    .input_mode = OOA_BYTE_STREAM,
    .presentation = OOA_DTS_UHD_OBJECTS,
    .object_count = 2,
    .object_ids = {7, 11}
};
ooa_dts_reader *reader = NULL;
ooa_status status = api.dts_create(&cfg, &reader);
```

- 显式列表包含 1 至 32 个不同的 ID，0–223 为对象，224–255 为组。默认选择省略 `OOA_DTS_SELECT_OBJECTS`，计数为零。显式选择须提供完整的 `object_ids` 数组字段。旧库遇到选择标志返回 `OOA_UNSUPPORTED`。
- `dts_frame_info` 在 `available_ids` 和 `active_ids` 中分别报告本帧可选与生效的 ID，含组及已解码 AP 的继承项。按 ID 选择时，首次参与前的 AP 和跳过的块仅列出当前打包的 ID。可在[预测帧中首次匹配](formats/dts-uhd-objects.md#在预测帧中首次匹配)，并继承此前的组成员与同步增益。对 ID `n`，用 `(words[n / 32] >> (n % 32)) & 1u` 读位。读取前核对 `written_size` 覆盖相应的整个数组。`OOA_DTS_AUTO` 和 `OOA_DTS_COMPATIBILITY_BED` 的两个位集均为零。
- 读取器复制选择列表，`dts_reset` 和 `dts_clone` 保留选择。使用另一组 ID 时从同步帧建立新读取器与渲染历史。`DtsUhdSeekIndex` 的第四个参数为 ID 序列，索引和所有检查点共用该选择。详见[组展开顺序与输出规则](formats/dts-uhd-objects.md#选择对象和组)。

### DTS-UHD 呈现响度与动态范围参数

ABI 1.37 在 `ooa_dts_info` 尾部追加 `uhd_static_metadata`。XLL 通用混合查询 `OOA_CAP_DTS_UHD_OBJECTS`，ACE 完整声道混合查询 `OOA_CAP_DTS_DECODE` 并设置 `OOA_DTS_NATIVE_ACE`。两者都需检查 `api.abi_minor >= 37`。读取前确认 `written_size` 覆盖完整数组描述符，按 `stride` 字节步长访问帧持有的 `ooa_dts_uhd_static_metadata`。

- `presentation_index` 是码流中的呈现索引。`packet_count`、`packet_bytes`、`packets_received` 分别表示总包数、每包字节数和已接收包数。[ACE 内联参数](formats/dts-uhd.md#内联响度与动态范围参数)的 `packet_bytes` 为零。
- `measurement_count` 是声明的总数。只读取 `measurements` 的前 `available_measurements` 项。每项含响度原码、素材类型、测量类型和综合响度。`offline_present` 为真时 `offline` 指示离线测量。
- `complete` 为真时，三条 `profiles` 按低、中、高档有效。`curve_present` 与 `smoothing_present` 独立生效。显式曲线参数只在索引 15 时有值。[分包和换算规则](formats/dts-uhd-objects.md#呈现响度与动态范围参数)说明 `reused`、曲线参数和阈值顺序。读取器只交付参数。
- `DtsUhdSeekIndex::last_uhd_info()` 独立持有最近交付帧的对象及呈现属性，直到下一帧交付或销毁索引。ACE 的末帧在 `finish()` 更新。

### DTS-UHD XLL 峰值码率缓冲

ABI 1.39 的 `OOA_CAP_DTS_UHD_OBJECTS` 包含 [PBR 重组](formats/dts-uhd-objects.md#峰值码率缓冲)。`OOA_ACCESS_UNIT` 每次传入一个物理 AU，字节流模式可任意分块。使用 `dts_frame_info` 读取 `ooa_dts_info.uhd_pbr`，先确认 `written_size` 覆盖整个字段。

| 字段 | 含义 |
| --- | --- |
| `enabled` | 当前为带 PBR 的 DTS-UHD XLL 帧。其他帧整组置零 |
| `sync_present` | 本包有标记时，`sync_offset_bytes` 是相对对齐后音频载荷起点的字节偏移，`initial_delay_frames` 是从该处新建同步时需等待的 AU 数 |
| `buffer_bytes` | 已知容量为 131,072 字节。首标记前为零 |
| `payload_bytes` / `buffered_bytes` | 本包实际发送的音频字节数 / 当前 AU 处理后仍保留的预取字节数 |
| `muted` | 初始等待。帧保留时间、节目和对象声明，`base_decoded`、`scene_bound`、`uhd_waveform_count`、信号及场景元素数均为零 |

等待期间也要把帧送入渲染器以维持时间连续性。`active_ids` 反映元数据活动，实际音频以 `base_decoded` 和 `scene_bound` 为准。读取器克隆会复制部分输入、已预取的音频以及还需等待的帧数。文件只包含等待期时，`dts_finish` 返回 `OOA_TRUNCATED`。可播片段的结束位置以最后一个完整物理 AU 为准。

### DTS-UHD 播放电平

ABI 1.38 增加 [`ooa_dts_uhd_v1`](formats/dts-uhd-objects.md#播放电平)。先确认 `api.abi_minor >= 38` 和对应的 XLL 或 ACE 解码能力，再查询 `OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。将 `OOA_RENDER_DTS_UHD_V1` 仅用于渲染配置的 `required_flags`。以下配置适用于时间线 1 的 48 kHz 输入。

```c
const ooa_render_config config = {
    .struct_size = sizeof(ooa_render_config),
    .required_flags = OOA_RENDER_DTS_UHD_V1,
    .profile = OOA_SCENE_PROFILE, .sample_rate = 48000, .epoch = 1, .layout = OOA_5_1,
    .dts_playback = {
        .target_known = 1, .drc = OOA_DTS_DRC_LOW, .target_loudness = -27
    }
};
```

`target_known=1` 启用有限的 −40 至 0 dB 目标，关闭时目标字段留零。压缩可选 `OOA_DTS_DRC_LOW`、`MEDIUM`、`HIGH`，零值关闭。设置标志时至少开启一项，配置须包含完整的 `dts_playback`。默认将整组及标志置零。旧库按未知标志拒绝新策略。

将原始解码帧传给 `renderer_process`。支持 XLL 的完整呈现和绑定完整的 ACE 混音。按对象 ID 选取的子集、重建的通用场景与其他编码返回 `OOA_UNSUPPORTED`，绑定缺失的 ACE 返回 `OOA_BINDING_UNRESOLVED`。输出容量不足时可用同一帧重试，检测历史随成功渲染提交。

成功后先检查 `ooa_render_result.written_size` 覆盖整个 `dts_playback`。其中 `active=1` 表示本帧启用了策略。报告对应进入延迟与滤波器前的输入，排空时 `active=0`。XLL 的 `presentation_index` 是码流索引，ACE 取零。仅在 `loudness_known` 时读取 `measured_loudness`。`normalization_db` 是实际施加的响度增益，`drc_min_db` 和 `drc_max_db` 单独记录压缩增益范围。旁路增益为 0 dB。

| `drc_status`（前缀 `OOA_DTS_DRC_`） | 处理 |
| --- | --- |
| `DISABLED` / `MISSING` | 压缩已关闭 / 缺少完整节目测量 |
| `PENDING` / `DEFAULT` | 参数仍在组装或等待 PBR 音频 / 码流请求解码器缺省曲线，压缩旁路 |
| `NONE` / `PRESET` | `curve_index` 为 0 / 1 至 14，压缩旁路 |
| `APPLIED` | 已应用曲线 15，`custom_smoothing` 标明使用码流平滑参数 |

### DTS-UHD 对象属性与调节

确认 `api.abi_minor >= 36` 且 `OOA_CAP_DTS_UHD_OBJECTS` 可用。以空标志查询该能力。`OOA_DTS_UHD_ADJUSTMENTS` 只用于创建读取器。

`dts_frame_info` 输出的 `uhd_objects` 由帧持有。先确认 `written_size` 覆盖完整数组描述符，按字节步长 `stride` 读取 `ooa_dts_uhd_object`。以 `object_id` 关联 `active_ids`。每个已解码对象只有一项，包含停用对象、继承的静态定义和多点对象。组编号、只读取目录的块另见 `available_ids`。属性中的 `presentation_index` 是呈现的码流索引。`object_type` 表示内容类别，例如 6 表示对白。

- `loudness_present` 为真时，读取 `loudness_code`、`integrated_loudness`、`match_replaced` 和 `match_similar`。匹配请求交由宿主处理。
- `interactive` 为真时，四个上限包含码流实际生效的默认值或显式值。根据 `limits_present` 区分来源。范围与处理顺序见[对象响度与交互控制](formats/dts-uhd-objects.md#对象响度与交互控制)。

下例假设对象 7 允许衰减 3 dB、向左移动 15°。每个读取器接受 1 至 224 个互异对象 ID，取值 0 至 223。

```c
const ooa_dts_uhd_adjustment changes[] = {
    { .struct_size = sizeof(ooa_dts_uhd_adjustment), .object_id = 7,
      .gain_db = -3, .azimuth_delta = 15 }
};
const ooa_dts_config input = {
    .struct_size = sizeof(ooa_dts_config),
    .presentation = OOA_DTS_UHD_OBJECTS, .input_mode = OOA_ACCESS_UNIT,
    .required_flags = OOA_DTS_UHD_ADJUSTMENTS,
    .uhd_adjustments = { changes, 1, sizeof(changes[0]) }
};
ooa_dts_reader *reader = NULL;
ooa_status status = api.dts_create(&input, &reader);
```

`dts_create` 在返回前复制调节值。克隆和重置保留设置。读取器在对象实际参与时核对权限。禁止交互或超出范围会让 `dts_push` 返回 `OOA_INVALID_ARGUMENT`，`dts_diagnostic` 分别报告 `dts_uhd_adjustment_not_interactive` 和 `dts_uhd_adjustment_out_of_range`，并标出对应 AU。更改调节时用新配置创建读取器。

C++ 的 `dts_uhd_config` 与 `DtsUhdSeekIndex` 在末尾接收可选的 `std::span<const ooa_dts_uhd_adjustment>`。配置借用数组至创建完成。索引独立保存最近交付的对象属性，`last_uhd_info()` 的数组可用至下一次交付或索引销毁。区间读取和追加失败均保留这份数据。

### DTS-UHD 点索引位宽

ABI 1.26 支持[类型 7 多点对象](formats/dts-uhd-objects.md#单声道多点对象)的两种索引编码。默认自动判断。已知约定时，用 `OOA_CAP_DTS_UHD_OBJECTS` 查询一个索引标志，创建 `OOA_DTS_UHD_OBJECTS` 读取器时将同一标志放入 `required_flags`。

| 标志 | 本次更新列出 n 个点时的索引位数 |
| --- | --- |
| `OOA_DTS_UHD_INDEX_LAST` | `bit_width(n - 1)` |
| `OOA_DTS_UHD_INDEX_COUNT` | `bit_width(n)` |

两个标志互斥，均可与 `OOA_DTS_SELECT_OBJECTS` 或 `OOA_DTS_SELECT_UHD_PRESENTATION` 组合。冲突标志、用于其他解码模式或旧库请求返回 `OOA_UNSUPPORTED`。显式规则用于读取器的所有同步区间，重置与克隆保留规则。自动模式在新同步帧重新判断，克隆时复制已有结论。C++ 的 `ooa::dts_uhd_config` 第二个参数与 `ooa::DtsUhdSeekIndex` 第五个参数均接受同一标志，默认值为零。

### DTS-UHD 新点登记与录音棚参考信息

ABI 1.29 的 `OOA_CAP_DTS_UHD_OBJECTS` 接受两种互斥的[新点登记规则](formats/dts-uhd-objects.md#新点的首次登记)。在 `ooa_dts_config.required_flags` 中设置 `OOA_DTS_UHD_NEW_POINT_DEFAULTS`（新索引使用缺省位置）或 `OOA_DTS_UHD_NEW_POINT_START`（逐个读取初始位置）。省略时严格要求所有点在对象首个采样点登记。显式规则可与节目或对象选择、索引位宽及呈现增益组合，重置、克隆及区间读取均保留规则。C++ 的 `ooa::dts_uhd_config` 第五个参数与 `ooa::DtsUhdSeekIndex` 第八个参数均接受该标志。

`ooa_dts_info.written_size` 覆盖整个 `uhd_studios` 数组时，可按呈现的码流编号查询[参考监听环境](formats/dts-uhd-objects.md#录音棚参考信息)。`radius_m` 为零表示当前帧没有该项显式声明。有效项同时给出 `horizontal_angle_deg` 和 `aspect_ratio`。旧宿主仍可读取完整的 1.28 前缀。

### DTS-UHD 呈现增益

ABI 1.27 为 `OOA_DTS_UHD_OBJECTS` 增加[显式增益规则](formats/dts-uhd-objects.md#呈现增益)。通过 `OOA_CAP_DTS_UHD_OBJECTS` 查询所需标志，在 `ooa_dts_config.required_flags` 里启用同一标志。可同时选对象和一种点索引位宽。

| 读取器标志 | `ooa render --dts-scale` | 行为 |
| --- | --- | --- |
| 两者都省略 | `strict` | 有显式表时返回 `OOA_UNSUPPORTED` |
| `OOA_DTS_UHD_SCALE_TABLE_25` | `table-25` | 码值减 25 dB |
| `OOA_DTS_UHD_SCALE_TEXT_19` | `text-19` | 码值减 19 dB |

两种标志互斥。查询和创建时同时指定均返回 `OOA_UNSUPPORTED`。读取器重置时清除上个区间的表，保留选定规则。克隆保留规则与当前表。C++ 的 `ooa::dts_uhd_config` 第三个参数和 `ooa::DtsUhdSeekIndex` 第六个参数接受同一标志，默认值为零。

有表的帧在 `ooa_dts_info.uhd_scale_mode` 中返回所选标志。位掩码 `uhd_scale_mask` 的位 0 到 3 依次对应 2、5、7、11 路全频，置位时 `uhd_scale_codes[i]` 为五位原码。所有原码字段均为零时仍须查掩码。每帧在 `ooa_frame_info.output_gains` 中提供补齐的四档线性乘数。无表时三个 DTS 字段清零，输出增益列表为空。

### 场景输出增益

`ooa_frame_info.output_gains` 借用帧持有的 `ooa_output_gain` 数组。按 `stride` 字节访问各项，复制时保留 `full_band_channels` 与 `gain`。目标全频数对应的选档、应用顺序和超范围行为见[渲染规则](rendering.md#场景输出增益)。解码信号和对象参数保持缩放前的值，直接渲染该帧时库自动应用一次增益。

在 `OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL` 中查询 `OOA_FRAME_OUTPUT_GAINS`。用 `frame_create` 重建时，非空表须在 `ooa_frame_desc.required_flags` 中设置该标志。每项的 `struct_size` 覆盖 `gain`，阈值为严格递增的正整数，增益为有限非负数。创建时复制表项。空表省略此标志。使用平滑时另加 `OOA_FRAME_GAIN_SMOOTHING`。

有输出增益的帧需要 `ooa_frame_info` 覆盖整个 `output_gains`，有显式 DTS 表的帧还需要 `ooa_dts_info` 覆盖 `uhd_scale_codes`。视图过短时，相应查询返回 `OOA_ABI_MISMATCH`。旧宿主按默认规则读取的帧仍可使用原有视图。

### 物理点对象增益平滑

ABI 1.9 为 `ooa_element_view` 和 `ooa_element_desc` 追加 `double gain_smoothing`。系数 λ 表示逐样本保留的前一次扬声器增益比例，范围为 `0 ≤ λ < 1`。省略或为零时，当前增益立即生效。点对象的非零值适用于所有运动均为 `OOA_PHYSICAL_LINEAR` 的 `OOA_OBJECT`。声道床及 HOA 的用法见[布局混音](#按布局替换混音)。对象的原始增益和位置仍可在 `frame_update` 中逐项读取。

- 查询能力时，将 `ooa_capability_query.required_flags` 设置为 `OOA_FRAME_GAIN_SMOOTHING`，分别查询 `OOA_CAP_DTS_UHD_OBJECTS`、`OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。旧库对该标志返回 `OOA_UNSUPPORTED`。
- 从视图重建场景时，完整复制每个元素的系数。对非零系数，调用方须设置 `ooa_frame_desc.required_flags` 中的同一位。短描述符默认 λ 为零。旧版视图容量不足时，读取含非零系数的元素返回 `OOA_ABI_MISMATCH`。
- ABI 1.29 的 `reset_gain_history` 为 1 时，渲染器只清空该元素的平滑历史。重建时复制此字段，保留正系数，并在 `ooa_frame_desc.required_flags` 同时设置 `OOA_FRAME_GAIN_SMOOTHING` 与 `OOA_FRAME_RESET_GAIN_HISTORY`。两位均可用于上述三项能力查询。重置为 1 且视图过短时，`frame_element` 返回 `OOA_ABI_MISMATCH`。
- 连续帧交给同一个渲染器。重置、停用后再引入或重建渲染器时，相关历史从零开始。切换双耳滤波器保留虚拟扬声器级历史。详细算法见[场景增益平滑](rendering.md#物理点对象增益平滑)。

### 双耳头姿快照

ABI 1.97 起，在 `OOA_CAP_SCENE_BINAURAL` 查询中指定 `OOA_RENDER_CLONE_HEAD_POSES`。确认 `OOA_OK`、`supported == 1` 和 `renderer_clone` 入口后，将同一标志写入 `ooa_render_config.required_flags`，选用 `OOA_SCENE_PROFILE`、`OOA_BINAURAL` 和 48 kHz。`ooa capabilities` 的 `scene_binaural_pose_clone` 报告该能力。

- 该标志包含 `OOA_SCENE_CLONEABLE` 的滤波历史。仅指定旧标志时，从首次提交姿态到下一次重置，`renderer_clone` 返回 `OOA_UNSUPPORTED`。
- 在宿主工作线程串行操作同一个渲染器，包括复制。副本使用新 epoch，从原样本时钟继续，保留[当前插值区间、待生效姿态和滤波器历史](rendering.md#头姿与滤波历史)。副本和原实例可以独立追加姿态、替换最后一个时间点、切换滤波器、重置和销毁。
- `ooa::DtsUhdSeekIndex` 与 `ooa::DtsHdSeekIndex` 接受同一渲染标志。在首次 `append` 前按解码帧的 `start_sample` 时钟调用 `index.add_head_pose(pose)`，提交完整轨迹。首个 AU 即使只触发前瞻，也会固定轨迹。索引开始后再提交会抛出 `std::logic_error`，已建立的区间保持可读。命令行区间导出使用固定头位。
- TrueHD 双耳读取器与 `ooa::TruehdSeekIndex` 见 [TrueHD 预排头部运动](#truehd-预排头部运动)，插值、块粒度和快照语义与本节相同。

```cpp
config.layout = OOA_BINAURAL;
config.required_flags |= OOA_RENDER_CLONE_HEAD_POSES;
ooa::DtsUhdSeekIndex index(config, reader);
for (const ooa_head_pose& pose : trajectory) index.add_head_pose(pose);
for (const auto& au : track) index.append(au.file_offset, au.bytes);
index.finish();
index.read(start, count, epoch, read_at, visit);
```

### DTS-UHD 随机访问

ABI 1.10 允许宿主在工作线程上为同一播放位置复制读取器和渲染器。用 `OOA_SCENE_CLONEABLE` 查询 `OOA_CAP_DTS_UHD_OBJECTS` 以及目标的 `OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。查询时可同时指定 `OOA_FRAME_GAIN_SMOOTHING`。

| 入口 | 条件 | 副本保留的状态 |
| --- | --- | --- |
| `dts_clone(reader, epoch, &copy)` | `OOA_DTS_UHD_OBJECTS`，允许字节流和整包模式 | 未完成的帧前缀、逻辑块目录、对象预测、AU 序号、字节与样本时钟 |
| `dts_clone(reader, epoch, &copy)` | ABI 1.23 的 `OOA_DTS_NATIVE_ACE_V1`，查询 `OOA_CAP_DTS_DECODE` 的 `OOA_DTS_NATIVE_ACE \| OOA_SCENE_CLONEABLE` | [ACE 前瞻和待交付音频](formats/dts-uhd.md#按区间读取)、对应的元数据、预测和合成历史 |
| `renderer_clone(renderer, epoch, &copy)` | 扬声器 `OOA_SCENE_PROFILE` | 扬声器顺序、对象平滑、去相关滤波和延迟 |
| 同上，目标为 `OOA_BINAURAL` | 创建时在 `ooa_render_config.required_flags` 指定 `OOA_SCENE_CLONEABLE`，自上次 reset 以来未提交姿态 | 虚拟扬声器历史、各滤波器的输入与待输出样本、未满的滤波块 |
| 同上，带[头姿快照](#双耳头姿快照) | ABI 1.97，创建双耳场景时指定 `OOA_RENDER_CLONE_HEAD_POSES` | 上述状态、各块的有效转动以及后续姿态 |

在一个 AU 解码并渲染完成后，用同一个新 epoch 复制两端。宿主记录尚未送入的首字节或下一包序号。两份副本可在原实例销毁后继续使用，分别由 `dts_destroy` 与 `renderer_destroy` 释放。仅复制活动状态。已排空或错误终止的实例返回 `OOA_INVALID_STATE`，其他读取模式或渲染类型返回 `OOA_UNSUPPORTED`。失败时输出句柄置空。

安装的 [`ooa/dts_uhd_seek.hpp`](../include/ooa/dts_uhd_seek.hpp) 在宿主侧通过 C 函数表实现 `ooa::DtsUhdSeekIndex`。输入按解码顺序排列的完整访问单元，每个单元可来自文件中的独立位置。调用方保持源内容稳定。默认选择 XLL 对象读取器。传入 `DtsUhdSeekIndex(config, reader, interval, max_checkpoints)` 可显式选择 `OOA_DTS_UHD_OBJECTS` 或 [`OOA_DTS_NATIVE_ACE_V1`](formats/dts-uhd.md#按区间读取)。`reader` 为整包模式的 `ooa_dts_config`，指定样本和字节起点。epoch 取自渲染配置。

```cpp
ooa_render_config config{};
config.struct_size = sizeof(config);
config.profile = OOA_SCENE_PROFILE;
config.layout = OOA_5_1;
config.sample_rate = 48000;
ooa::DtsUhdSeekIndex index(config, 24000, 128);
for (const auto &au : track) index.append(au.file_offset, au.bytes);
index.finish();
const auto cost = index.read(start, count, epoch, read_at,
    [&](const ooa_render_result &, std::span<const float> pcm, uint32_t first, uint32_t take) {
        const auto channels = index.channels();
        write_interleaved(pcm.subspan(size_t(first) * channels, size_t(take) * channels));
    });
```

- ABI 1.39 起，`DtsUhdSeekIndex::preroll(offset, au)` 可在首次 `append` 前建立[对象预测与 XLL 预取状态](#dts-uhd-对象预卷)。首个正式 AU 对应样本 0。预卷期间的渲染器保持初始状态。[宿主测试](../tests/dts_uhd_seek_host.cpp)以 48 和 192 kHz 检查等待期结束及末帧跨包两种起点。
- `read_at(uint64_t offset, std::span<uint8_t> bytes)` 应填满整个区间，读取失败时抛出异常。请求的起点与长度以编辑前的 PCM 帧计。返回的 `preroll_frames` 为检查点到起点的距离，`bytes_read` 为重放实际读取的压缩字节数。
- `append` 与 `finish` 可接收同样的回调，同步交付含延迟和完整尾音的顺序输出。回调中的 PCM 只在本次调用内有效。每次调用串行执行。
- `decoded_frames()` 返回已解码的长度。构建期间，`frames()` 是已扣除待输出延迟的可读前缀。调用 `finish()` 后可读至原始 PCM 末尾。`read` 会补偿延迟并从排空块取回末端样本。
- 索引保留每个访问单元的位置和长度，以及数量受限的状态副本。默认间隔 24,000 帧，上限 128 个，包含原点。达到上限时保留原点和每隔一个的检查点，增大间隔继续建表。内存与 AU 数量、检查点上限和活动滤波历史相关。只读跳转使用临时副本，读失败后可再次请求。

## TrueHD 的 C 接口

ABI 1.7 在 `render_plan_execute` 后追加七个 `truehd_*` 入口。[C11 示例](../examples/c_truehd.c)演示流式读取与有效 PCM 统计。[宿主测试](../tests/truehd_c_api_tests.c)覆盖逐字节输入、状态复制和双耳排空。[文件工具](../src/cli/truehd.cpp)在同一接口外处理容器和 WAVE。C API 接受以 major sync 起始的连续 FBA 字节流，调用方负责解封装。

| 能力查询 | 可用条件和选择 |
| --- | --- |
| `OOA_CAP_TRUEHD_DECODE` | 核心内置。选择 `OOA_TRUEHD_TWO`、`OOA_TRUEHD_SIX`、`OOA_TRUEHD_EIGHT` 或 `OOA_TRUEHD_FOURTH`。四子流节目须明确选择呈现，其他流也可用 `OOA_TRUEHD_AUTO`。 |
| `OOA_CAP_TRUEHD_RENDER` | 配置 libear。查询可带 `native_profile_known` 和 `native_profile`，目标为[14 种扬声器布局](formats/truehd.md#第四呈现渲染)。 |
| `OOA_CAP_TRUEHD_ISF` | 配置 libear 与固定 ISF 表。[扩展目标](rendering-isf-reference.md#有符号重叠算法-id-5)可显式选择 ID 5，9.1.6 还可选 ID 4。 |
| `OOA_CAP_TRUEHD_BINAURAL` | 配置 libear 和 IAMF/OAR。先渲染至 7.1.4，再按虚拟扬声器身份滤波。 |

ABI 1.7 通过 `required_flags` 协商可选行为，保持原有结构大小和函数表布局。先把所需标志写入 `ooa_capability_query`，查询对应能力。确认返回 `OOA_OK` 且 `supported=1` 后，用相同标志创建读取器。较早的库遇到未知标志返回 `OOA_UNSUPPORTED`。

| 查询 | 标志 | 主机须知 |
| --- | --- | --- |
| `OOA_CAP_TRUEHD_DECODE` | `OOA_TRUEHD_NATIVE_RATES` | 兼容呈现 0、1、2 及其自动选择可输出 44.1、48、88.2、96、176.4、192 kHz。每个 AU 最多 `OOA_TRUEHD_MAX_AU_FRAMES`（160）帧。默认零标志只接受 48 kHz，每个 AU 至多 40 帧。 |
| `OOA_CAP_TRUEHD_DECODE` | `OOA_TRUEHD_FOURTH_96K`（ABI 1.110） | 仅用于 `OOA_TRUEHD_FOURTH` 和 `OOA_TRUEHD_SIGNALS`，每个 AU 在 48 kHz 下至多 40 帧，在 96 kHz 下至多 80 帧。与上一行的兼容声道标志互斥。 |
| `OOA_CAP_TRUEHD_RENDER` | `OOA_TRUEHD_RENDER_96K`（ABI 1.111） | 第四呈现扬声器输出，含自定义极坐标阵列。最高 96 kHz，每个 AU 至多 80 帧。外层时钟选项见[扬声器时钟](#truehd-扬声器时钟)。 |
| `OOA_CAP_TRUEHD_BINAURAL` | `OOA_TRUEHD_BINAURAL_96K`（ABI 1.114） | 第四呈现 48 或 96 kHz 输入，固定 48 kHz 双耳输出。见[双耳时钟](#truehd-双耳时钟)。 |
| `OOA_CAP_TRUEHD_BINAURAL` | `OOA_TRUEHD_EXTERNAL_FILTERS`（ABI 1.134） | [外部 ACN/SN3D 响应](formats/truehd.md#外部双耳滤波器)，保留 48 或 96 kHz 输入时钟。48 kHz 滤波器可另选 96→48 kHz。 |
| `OOA_CAP_TRUEHD_BINAURAL` | `OOA_TRUEHD_CLONEABLE` | 为双耳读取器保存分块相位、滤波历史与待输出样本，允许 `truehd_clone`。默认双耳读取器节省这部分内存，复制请求返回 `OOA_UNSUPPORTED`。源列与扬声器可直接复制。 |
| `OOA_CAP_TRUEHD_BINAURAL` | `OOA_TRUEHD_CLONE_HEAD_POSES`（ABI 1.106） | 含上一行的历史，另外保存各块的有效转动和待生效姿态，带姿态的读取器也能复制。见 [TrueHD 预排头部运动](#truehd-预排头部运动)。 |

`ooa capabilities` 的 `truehd_fourth_rates` 和 `truehd_speaker_rates` 分别列出第四呈现源信号与扬声器输出的采样率，`truehd_binaural_input_rates` 列出双耳输入采样率，`truehd_binaural_head_poses` 表示是否支持双耳头姿快照。完整文件 CLI 还用 `truehd_compatibility_rates` 和 `truehd_binaural_seek` 报告兼容呈现采样率和双耳回读能力。

1. 将 `ooa_truehd_config` 清零，按上表选择标志，设置 `struct_size`、`presentation`、`layout` 和 `epoch`。原始输出选 `OOA_TRUEHD_SIGNALS`。扬声器和双耳要求 `OOA_TRUEHD_FOURTH`。屏幕、冷启动、原生算法和滤波器采用现有 OAMD 约定。`assume_au_offset=1` 仅用于已知编码器省略零外偏的情况。用 `truehd_create` 创建工作线程读取器。
2. 每次调用 `truehd_push` 传入字节、长度、消费计数指针和已设置容量的 `ooa_truehd_block`。输出容量至少覆盖 `planes`。按 `consumed_bytes` 前移并重新提交剩余部分。`OOA_NEED_INPUT` 时补数据，`OOA_OK` 时取得一个块。所有指针借用至下一次 push、finish、reset 或 destroy。跨线程交付前复制所需数据。
3. `planes[ch][i]` 是归一化浮点采样，按 `block.sample_rate` 和当前 `block.frames` 读取。排空块的帧数可以超过 AU 上限。兼容呈现及扬声器输出的列名见 `speaker_roles`。`OOA_TRUEHD_SIGNALS` 模式下，列样本乘以 2²³ 可恢复有符号 24 位整数。其中第四呈现按 `slots` 标注床、环或动态对象。`oamd_bytes` 非零时，该 AU 携带新的原始 OAMD，`offset_known` 区分外偏零和缺省。双耳顺序为左、右。
4. `source_byte_offset` 从裸流首字节计算。`output_sample` 是以输出采样率计的展开重启时钟。媒体起点为有符号的 `output_sample - delay_samples`。源时钟从零开始时，双耳首块从 −255 或 −295 帧开始。EOF 后重复调用 `truehd_finish` 直至 `OOA_END`，以便发现截断、缺元数据或越尾事件。双耳会先交付一个 `filter_tail=1` 的块，其开头 `delay_samples` 帧补齐延迟，剩余帧是滤波器余响。等长导出取补偿后与源音频相交的部分。
5. 码流错误由 `truehd_diagnostic` 给出阶段、原因及已知的 AU 字节位置。失败后可用 `truehd_reset` 清空时间线并给定新 epoch。源列和扬声器模式的活动读取器可用 `truehd_clone` 保存任意分块处的状态，恢复时从下一个未消费字节继续。启用历史的双耳读取器也能复制，首次处理到完整滤波块时恢复历史。每个句柄由创建它的库调用 `truehd_destroy` 释放。

### TrueHD 扬声器时钟

核心 ABI 1.111 支持 48 和 96 kHz 的第四呈现扬声器输出。把 `OOA_TRUEHD_RENDER_96K` 填入 `OOA_CAP_TRUEHD_RENDER` 查询的 `required_flags`。查询通过后，用相同标志、算法和 `OOA_TRUEHD_FOURTH` 创建读取器。输出的 `sample_rate`、`output_sample` 和 `frames` 均按源 PCM 计。未指定速率标志时，渲染输入限 48 kHz。

96 kHz 下，每个内部 OAMD 时间单位对应两个 PCM 样本，包含更新偏移、块间隔和渐变长度。AU 的起点已经在源时钟上。根据编码来源选择 Evolution 外层时钟，查询和创建时使用相同组合。

| 追加标志 | 外偏和显式时长的单位 |
| --- | --- |
| 无 | 96 kHz 只接收外偏零且未声明时长的载荷。省略偏移须满足 `assume_au_offset` 约定。 |
| `OOA_TRUEHD_EVOLUTION_PCM` | 按源采样点计数。 |
| `OOA_TRUEHD_EVOLUTION_48K` | 按 48 kHz 计数，96 kHz 输出时乘二。 |

两种追加标志互斥。在 96 kHz 下，若外偏为 7、内偏为 16、块因子为 1，则两种时钟的激活点相对 AU 首样本分别为 103 和 110。外层时钟未指定时，该载荷返回 `OOA_UNSUPPORTED`，诊断阶段为 `OOA_STAGE_CARRIER`，原因为 `unsupported_oamd_clock`。编码器及独立渲染器的时间解释见 [TrueHD 内嵌元数据](formats/truehd.md#内嵌-oamd)。采样率能力查询只确认库的处理能力，无法判定码流采用哪种外层单位。

若编码器[省略零外偏](formats/truehd.md#显式时长与省略的零外偏)，`assume_au_offset=1` 对带显式时长的载荷和接续该时段的载荷均适用。缺省外偏以承载 AU 的首样本为锚点，`frame_aligned=false` 时仍要求显式偏移。96 kHz 下的显式时长仍须选择外层时钟。后继的首个实际更新须与前段截止点对齐，详见[覆盖区间](formats/truehd.md#显式覆盖区间)。

[同一锚点的重复声明](formats/truehd.md#同一锚点的重复声明)在源信号模式下分别保留各 AU 的 `oamd` 和外偏。扬声器和双耳模式只调度一次，流尾覆盖错误指向首次声明的 `source_byte_offset`。

### TrueHD 双耳时钟

核心 ABI 1.114 在 `ooa_truehd_block` 尾部追加 `source_sample_rate`、`source_frames` 和 `source_sample`，分别给出原始 AU 的采样率、有效帧数和展开后的起点。排空块的这三个字段均为零。读取 `planes` 时始终使用 `frames` 和 `sample_rate`。

目标输出为 48 kHz 且需要接收 96 kHz 时，对 `OOA_CAP_TRUEHD_BINAURAL` 查询和 `truehd_create` 使用相同的 `OOA_TRUEHD_BINAURAL_96K` 标志。按需追加[外层时钟](#truehd-扬声器时钟)和快照标志。96 kHz 输入先按源时钟渲染至 7.1.4，再低通抽取至 48 kHz。首个 `output_sample` 等于首个 `source_sample` 除以二再向下取整。后续按交付的输出帧数递增。

48 kHz 输出的延迟在 48 kHz 输入下为 255 帧，在 96 kHz 输入下另含 40 帧抽取前瞻，共 295 帧。姿态和随机读取均以 48 kHz 计。文件游标已补偿延迟，位置从编辑后的可听时间线起点算起，详见[文件时钟与索引](FILE_IO.md#truehd-时间线与索引)。

核心 ABI 1.134 起，查询 `OOA_TRUEHD_EXTERNAL_FILTERS` 后，将同一标志写入 `required_flags`。双耳配置中 `binaural_filters` 留空，`binaural_left_acn` 和 `binaural_right_acn` 各给出 16 个按 ACN 排列的 SN3D 响应，最早抽头在前。每个响应含 L 个有限浮点数，16 ≤ L ≤ 2048。`binaural_values_per_ear` 设为 16L。`truehd_create` 复制输入。

`binaural_sample_rate` 设为 48000 或 96000，默认要求输入与滤波器同速，延迟 255 帧，排空共 255 + L − 1 帧。96000 保留原重启时钟、姿态、PCM 和跳转位置。只有 48000 可与 `OOA_TRUEHD_BINAURAL_96K` 组合进行上述抽取。两条接收 96 kHz 的路径均可指定一种外层时钟。文件入口见[文件 ABI 1.7](FILE_IO.md#truehd-外部双耳滤波器)。

### TrueHD 自定义输出

核心 ABI 1.107 的 `truehd_create` 和 `TruehdSeekIndex` 可接收有序的 `ooa_speaker` 数组。先确认 `api.abi_minor >= 107`，再以 `OOA_CAP_TRUEHD_RENDER` 查询算法 ID 6。仅支持具名目标的旧库也可能提供算法 6。

```c
ooa_speaker ports[] = {
    {sizeof(ooa_speaker), OOA_CUSTOM, 1, 1,  30, 0, 1},
    {sizeof(ooa_speaker), OOA_CUSTOM, 2, 1, -30, 0, 1}
};
ooa_truehd_config cfg = {
    .struct_size = sizeof(cfg), .presentation = OOA_TRUEHD_FOURTH,
    .layout = OOA_TRUEHD_CUSTOM, .native_profile_known = 1,
    .native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1,
    .speakers = {ports, 2, sizeof(ports[0])}
};
```

创建时复制阵列。第 i 个输出平面与第 i 条记录对应，`speaker_roles` 给出角色。宿主保留自己的 ID 和坐标用于端口命名。检查点、重置和克隆保留列序。该入口的 0 表示 `OOA_TRUEHD_SIGNALS`，自定义阵列使用 `OOA_TRUEHD_CUSTOM`（16）。[文件接口](FILE_IO.md#自定义输出)和通用渲染器使用 `OOA_LAYOUT_CUSTOM`（0）。头部运动只适用于双耳目标。

### TrueHD 宿主分段供给

ABI 1.104 的 `OOA_CAP_TRUEHD_SEGMENTS`（67，查询标志为零）在 Core 即可用。宿主解析清单并下载分片，工作线程串行调用同一个 feed。可以同时下载多个媒体段。每个 ticket 内的字节按序提交。输入限制见[分片格式](formats/truehd.md#宿主分段供给)，完整流程见 [C11 消费者](../tests/truehd_feed_host.c)。

1. `truehd_feed_create` 接受空配置。各字段为零时使用默认值，窗口 4 段，每段最多尝试 3 次，每个初始化段或媒体段上限 16 MiB。`truehd_feed_initialize` 接收完整初始化段，轨道 ID 0 选取唯一的 `mlpa` 轨道。重新解析时作废旧票据。初始化、请求和 AU 输出须提供完整记录，容量不足返回 `OOA_ABI_MISMATCH`，状态保持。
2. 用 `truehd_feed_schedule` 按播放顺序追加段号。已知列表末尾后调用 `truehd_feed_finish`，继续提取请求并排空。宿主为每个尚未交付完的段指定唯一 uint64 键。断点段设置 `discontinuity=1`，该段应从主同步开始。
3. `truehd_feed_next_request` 返回段号、本次请求的票据和从 1 起算的尝试序号。`truehd_feed_deliver` 复制字节。整段用 `OOA_TRUEHD_WHOLE_SEGMENT`，多块用 `OOA_TRUEHD_MORE_CHUNKS` 并以 `OOA_TRUEHD_LAST_CHUNK` 结束。容器校验发生在末块到达后。
4. 反复调用 `truehd_feed_next_unit`，让已读段退出窗口。输出 `bytes` 在下次修改 feed 前有效，`segment` 和 `segment_offset` 标记 AU 首字节，`decode_time` 和 `duration` 的单位是初始化结果中 `timescale` 的倒数秒。按 `stretch_start` 创建或重置解码器，分配新的 epoch，再用 `truehd_push` 消费 AU。取请求或 AU 返回 `OOA_NEED_INPUT` 时，尝试另一条队列或等待下载。以取 AU 返回 `OOA_END` 为正常结束。
5. `truehd_feed_fail` 记录一次失败，`truehd_feed_cancel` 只撤销本次请求。两者都丢弃该票据的已收字节。调用 `truehd_feed_drop_from` 可从指定段起撤回尚未交付的后缀并重新安排。退出时调用 `truehd_feed_destroy`。

`truehd_feed_info` 返回上一次操作的状态、段号、段内偏移、剩余尝试数、消息及累计重复片数。查询本身保持 AU 和消息有效。相同整段重投和过期票据都返回 `OOA_OK`，可通过 `disposition` 区分 `OOA_TRUEHD_FEED_DUPLICATE` 与 `OOA_TRUEHD_FEED_STALE`。数据错误返回 `OOA_CORRUPT`，超出格式范围或段大小上限返回 `OOA_UNSUPPORTED`。拒收后若 `attempts_left` 为正，可重新取票从段首交付。用尽尝试返回 `OOA_IO_ERROR`。时钟冲突、末尾半帧等按播放顺序发现的错误可撤回受影响的未交付段或重新初始化。

### TrueHD 随机读取

SDK 安装的 [`ooa/truehd_seek.hpp`](../include/ooa/truehd_seek.hpp) 提供 C++20 的 `ooa::TruehdSeekIndex`。它在宿主侧调用 ABI 1.7 的函数表，适用于原始信号、扬声器及双耳输出。双耳索引自动设置 `OOA_TRUEHD_CLONEABLE`。兼容呈现的原生采样率仍由配置选择。每条索引对应固定的呈现、渲染配置和一份保持不变的裸流。容器宿主提供选中轨解封装后的连续字节坐标，单独处理可听时间线与编码时间线的映射。

```cpp
ooa_truehd_config cfg{};
cfg.struct_size = sizeof(cfg);
cfg.presentation = OOA_TRUEHD_FOURTH;
cfg.layout = OOA_7_1_4;
cfg.epoch = 1;
ooa::TruehdSeekIndex index(cfg, 24000, 128);
for (auto chunk : chunks)
    index.append(chunk, deliver_block);
index.finish();

// 读取第 48000 帧起的 512 帧，用新的 epoch 标记回读结果。
auto cost = index.read(48000, 512, 2, read_at, deliver_slice);
```

- `append` 可接收任意分块，第二个参数可省略。`deliver_block(const ooa_truehd_block&)` 在顺序读取时收到完整块。交付首个完整 AU 前，采样率和声道数均为零。此后 `sample_rate()` 给出输出采样率，`decoded_frames()` 是按输出采样率计的已解码帧数，`frames()` 是补偿延迟后可回读的前缀长度。双耳模式的可读长度起始为零，解码的输出帧数超过 `delay_samples` 后才增长。
- 在流尾调用 `finish()` 核验最终状态，此后全部有效帧可回读。若还需顺序交付完整滤波余响，使用 `finish(deliver_block)` 接收排空块。
- `read_at(uint64_t offset, std::span<uint8_t> dst)` 负责填满缓冲区，读取失败时抛出异常。`deliver_slice(const ooa_truehd_block& block, uint32_t first, uint32_t count)` 消费每路 `[first, first+count)`。切片首样本时钟为 `block.output_sample + first - block.delay_samples`。双耳回读可跨进 `filter_tail` 块，其有效前缀补齐最后的延迟帧。指针仅供回调内使用。
- `read` 从前一个快照复制工作线程，保持顺序解码位置。`checkpoint_frame(frame)` 给出目标使用的恢复点，可用来跨越容器裁掉的长区间。两次调用之间索引可能因新的 `append` 而稀疏化。区间长度须为正，越界抛出 `std::out_of_range`。回读失败后可以重试。顺序输入或流尾校验失败时舍弃索引。
- 同一实例在工作线程上串行使用。初始化、快照、回调和回读允许分配与 I/O。C 宿主可直接组合 `truehd_clone` 和自己的字节索引。[安装消费测试](../tests/truehd_seek_host.cpp)演示逐字节输入、跨回绕的读取和回调中止后的恢复。

### TrueHD 预排头部运动

ABI 1.106 在函数表尾追加 `truehd_add_head_pose(reader, &pose)`。宿主核对 `abi_minor >= 106`、`written_size` 覆盖该入口，再用 `OOA_TRUEHD_CLONE_HEAD_POSES` 查询 `OOA_CAP_TRUEHD_BINAURAL`。姿态的坐标、插值、块粒度和 1° 门限与[场景双耳渲染器](rendering.md#头部姿态)相同，作用于 7.1.4 声床的全部虚拟扬声器。

- C 读取器的 `pose.sample` 采用双耳输出时钟，即块的 `output_sample - delay_samples` 加块内偏移。96 kHz 输入沿用[双耳时钟](#truehd-双耳时钟)。姿态按时间顺序、在所涉及的音频之前给出。同一样本的姿态取代前一个，更早的返回 `OOA_INVALID_ARGUMENT`，轨迹保持不变。
- 范围：只有 `OOA_BINAURAL` 读取器接受姿态，原始信号和扬声器读取器返回 `OOA_UNSUPPORTED`。`truehd_finish` 之后返回 `OOA_INVALID_STATE`，码流错误后返回该错误，直到 `truehd_reset`。`truehd_reset` 丢弃全部姿态。
- 快照：`OOA_TRUEHD_CLONE_HEAD_POSES` 包含 `OOA_TRUEHD_CLONEABLE`。只用旧标志时，从首次提交姿态到下一次重置，`truehd_clone` 返回 `OOA_UNSUPPORTED`。副本保留当前插值区间、待生效姿态和滤波历史，可独立追加姿态。
- 不提交姿态时，双耳输出与固定头位逐样本相同。所有关键帧均为恒等旋转 `(1, 0, 0, 0)` 的轨迹也得到相同输出。

`ooa::TruehdSeekIndex` 在构造配置中接受同一标志，并要求 ABI 1.106。在首次 `append` 或 `read_next` 前调用 `index.add_head_pose(pose)` 提交完整轨迹。索引的 `pose.sample` 按索引帧计，与 `read(start, ...)` 的 `start` 同一坐标，起点为首个 AU 的第一帧，不含容器编辑。原因是重启时钟由编码器决定，在首个 AU 解码之前未知。索引先解出首个块取得时钟，再把整条轨迹换算到重启时钟。全部姿态换算成功后才更新原点检查点。`append` 仅暂存跨输入块的首个 AU 前缀，顺序读取器与检查点共享轨迹。`read_next` 从源读取首个 AU，取消后可用新游标重试同一轨迹。之后的检查点复制同一轨迹，跳转回读与顺序输出逐样本相同。非法姿态在提交时抛出 `std::invalid_argument`，开始建表后再提交或未设置标志时抛出 `std::logic_error`。这一索引时钟是 OOA 的约定。

```cpp
cfg.layout = OOA_BINAURAL;
cfg.required_flags |= OOA_TRUEHD_CLONE_HEAD_POSES;
ooa::TruehdSeekIndex index(cfg, 24000, 128);
for (const ooa_head_pose& pose : trajectory) index.add_head_pose(pose); // 索引帧
for (auto chunk : chunks) index.append(chunk, deliver_block);
index.finish();
index.read(start, count, epoch, read_at, deliver_slice);
```

`ooa truehd seek --target binaural --head-poses FILE` 读取每行 `帧 w x y z` 的轨迹，帧按编辑前的 48 kHz 索引帧计。`ooa render` 和 `ooa truehd render` 同样支持 `--target binaural --head-poses FILE`。96 kHz 输入在 `ooa truehd seek` 和 `ooa truehd render` 下另加 `--binaural-96k`，`ooa render` 自动选择输入时钟。坐标、重复编辑与输出记录见[耳机输出](formats/truehd.md#耳机输出)。[C11 宿主](../tests/truehd_c_api_tests.c)、[C++ 索引宿主](../tests/truehd_seek_host.cpp)和[区间对照](../tests/truehd_seek_binaural.py)的覆盖范围见[验证记录](VALIDATION.md#truehd-预排头部运动)。

## ADM/BW64 的 C 接口

ABI 1.4 将 `adm_direct_polar_v1` 读取器接入 `libooa`。构建时提供 `OOA_ADM_PREFIX` 和 `OOA_BW64_PREFIX`，宿主通过 `query_capability` 查询 `OOA_CAP_ADM_READ`。`core` 配置返回 `supported=0`，读取器打开入口返回 `OOA_UNSUPPORTED`。渲染另外查询 `OOA_CAP_SCENE_RENDER`，该能力由配置的 libear 后端提供。两项能力各自可用，具体输入和目标布局按[格式 profile](formats/adm-bw64.md)准入。

用 `ooa_get_api(OOA_ABI_MAJOR, 4, sizeof(api), &api)` 获取包含 ADM 入口的函数表，检查返回状态、`written_size` 和对应函数指针。以下视图均由宿主清零并设置结构体容量。

1. **打开输入**。清零 `ooa_adm_input` 并设置 `struct_size`，填写固定的 `byte_count`、`context` 和带 `OOA_CALL` 的 `read_at` 回调。长度至多为 `INT64_MAX`。回调同步读取库请求的非空、界内字节范围，填满 `dst` 后返回 `OOA_OK`。短读或读取错误应返回错误，库以 `OOA_IO_ERROR` 报告失败范围的起始偏移。回调目标缓冲区的借用限于当次回调。输入描述符和配置只在 `adm_reader_open` 期间借用。打开成功后，宿主保持数据源、上下文及回调有效，直至 `adm_reader_destroy` 返回。打开失败即结束借用。
2. **选择节目**。向 `adm_reader_open` 传入 NULL 配置可采用默认节目选择、epoch 0 和默认资源预算。使用 `ooa_adm_config` 时，`programme_id` 为可选的 NUL 结尾字符串，借用期为打开调用；`epoch` 标识首段时间轴。可用 `ooa_adm_limits` 逐项覆盖预算，NULL、零值与超出结构体长度的字段都采用原默认值。ABI 1.5 的 `complementary_objects`／`complementary_object_count` 为每个互补对象组至多选择一个 audioObject ID，代替组的默认成员，借用期为打开调用。发送非空选择前，宿主须确认函数表的 `written_size` 覆盖 `adm_complementary_group` 且该入口非空。旧 SDK 会忽略配置尾部的选择并使用默认成员。支持选择的 SDK 在 ID 不在组内、同一组选择两次或所选对象不在呈现之内时返回 `OOA_INVALID_ARGUMENT`。C 接口在成功打开呈现后提供节目清单。CLI 与实验性 C++ SDK 提供独立的文件目录读取，即使默认呈现超出读取 profile 也可以列出节目。
3. **获取元数据**。`adm_reader_metadata` 每次交付一个独立持有的句柄，使用 `adm_metadata_release` 释放。`adm_metadata_info` 提供源 PCM 格式（ABI 1.5 起含 `sample_format` 与有效位，`bits_per_sample` 为容器字宽）、所选节目是否含 diffuse（ABI 1.5 的 `diffuse`，为真时以去相关创建渲染器）、源长度、实际可读长度、可选的节目声明长度、profile、所选节目和下文定义的 XML 字节。`adm_programme` 按索引返回 programme 的 ID、名称和原始时间字符串。`adm_binding` 交付元素与信号 ID，以及 content、channel、TrackUID、物理轨号与 CHNA 行；使用 `adm_binding_path` 查询对象路径及 pack 路径；ABI 1.5 起对象路径的 `alternative_value_set` 给出该对象在这条路径上生效的 alternativeValueSet，没有时为 NULL。元数据视图的 `complementary_group_count` 与 `adm_complementary_group` 列出呈现到达的互补对象组：成员（默认在前）与实际呈现的成员，指针在元数据句柄释放前有效。物理轨号从 1 开始，查询索引、CHNA 行、pack 实例和槽及路径出现序号从 0 开始。可选字段以标志或 NULL 表示，仅有 CHNA 时 XML 为 NULL 和零长度。
4. **读取帧**。`adm_reader_read(reader, max_frames, &frame, diagnostic)` 要求正帧数。返回 `OOA_OK` 时交付一个 `ooa_frame` 引用，可在场景或资源边界处少于请求帧数。读到实际可读长度后返回 `OOA_END`，帧指针为 NULL。失败时帧指针为 NULL，逻辑位置和 epoch 保持原值。`adm_reader_position` 给出下一未交付样本的位置。`frame_info` 报告 `OOA_SCENE_PROFILE`。`frame_signal` 提供渲染前 PCM，`frame_element` 提供与绑定视图一致的元素和信号身份。
5. **读取原生场景视图**。`frame_update` 的 `OOA_ADM_POLAR` 与 ABI 1.5 的 `OOA_ADM_CARTESIAN` 更新以整数采样时刻减去相应的 `begin_fraction` 或 `end_fraction` 表达每个绝对端点，分数为 `numerator / denominator`，分母至少为 1。其他更新类型的这两个字段为零。ADM 扬声器的 `kind` 为 `OOA_ADM_DIRECT_SPEAKER`，关联一个信号，输出路由由其原生元数据决定。`adm_direct_speaker` 按帧内元素索引提供位置、线性幅度增益、可选位置范围、频率字段、common pack ID 和原序扬声器标签。ADM 更新另以 `first_extent`／`last_extent` 给出端点尺寸，视图止于这两个字段之前而尺寸非零时返回 `OOA_ABI_MISMATCH`；`first_params`／`last_params` 同理给出处理参数，在帧释放前有效，没有时为 NULL。Cartesian 更新的端点 `position` 为 ADM 的 X/Y/Z；Cartesian 扬声器的 `cartesian` 为 1，`cartesian_position` 给出 X/Y/Z，polar 字段不使用，视图结构止于这些字段之前时返回 `OOA_ABI_MISMATCH`。带 BS.2076-3 增益渐变的扬声器 `gain_ramp` 为 1，`ramp_begin_sample`／`ramp_end_sample`（减去各自分数）与 `ramp_first_gain` 给出渐变，视图止于这些字段之前时同样返回 `OOA_ABI_MISMATCH`；`frame_create` 的描述可以给出同样的字段。坐标与渲染语义见 [ADM/BW64 合同](formats/adm-bw64.md#cartesian-坐标)。
6. **渲染与跳转**。按元数据采样率和当前 epoch 以 `OOA_SCENE_PROFILE` 调用 `renderer_create`，用 `renderer_speaker` 查询目标顺序，再用 `renderer_process` 写入宿主提供的浮点 PCM 平面。跳转调用 `adm_reader_seek(reader, sample, new_epoch, diagnostic)`，成功后以目标 epoch 重置或重建 renderer。跳转可到达精确 EOF，超出可读长度时保持位置与 epoch。遇到 I/O 错误时，下一次成功 seek 可恢复读取。跨越目标样本的 polar 运动保留原始端点。

同一读取器的操作和回调在宿主工作线程串行执行。已交付帧与元数据句柄在读取器销毁后保持有效。使用 `frame_retain` 和 `frame_release` 管理帧引用。帧内借用指针（含扬声器标签）有效至最后一个帧引用释放，元数据内字符串与 AXML 有效至对应元数据句柄释放。卸载共享库前释放其创建的所有句柄。[独立 C11 宿主示例](../examples/c_adm_player.c)

打开、读取和跳转可接收由宿主初始化并设置 `struct_size` 的 `ooa_adm_diagnostic`，也可传 NULL。诊断报告状态、容器/XML/绑定/时间线/读取阶段和已知位置。字节偏移相对于出错的容器或 AXML，XML 行号从 1 开始，列与 CHNA 行从 0 开始。`message` 提供最多 255 字节的消息前缀，以 NUL 结尾。`message_bytes` 报告完整 UTF-8 消息的字节数（不含 NUL）。`OOA_OK` 与 `OOA_END` 清空位置和消息。诊断结构至少容纳输出头，过小时返回 `OOA_ABI_MISMATCH` 并保持读取状态。节目缺席、绑定歧义、损坏数据与资源超限分别报告 `OOA_NOT_FOUND`、`OOA_BINDING_UNRESOLVED`、`OOA_CORRUPT` 和 `OOA_LIMIT_EXCEEDED`。

### 文件 XML 载体与快照

ABI 1.51 的 `OOA_CAP_ADM_READ` 包含未压缩的 [BXML 与 SXML](formats/adm-bw64.md#bxml-与-sxml)。读取 gzip 前，再用同一 feature 和 `required_flags=OOA_ADM_XML_GZIP` 查询。该标志只用于能力查询。旧库按其原有输入范围调用。

`ooa_adm_config.required_flags` 为 0 时依次选择 AXML、BXML、SXML，最后尝试仅 CHNA。指定 `OOA_ADM_SELECT_AXML`、`OOA_ADM_SELECT_BXML` 或 `OOA_ADM_SELECT_SXML` 可在同一 PCM 文件中选择独立的场景描述。一次只能选一种。载体缺席时返回 `OOA_UNSUPPORTED`，同一请求选择多种时返回 `OOA_INVALID_ARGUMENT`。

读取 `ooa_adm_metadata_view` 尾部前检查 `written_size`。字段 `xml_carrier` 取 `OOA_ADM_XML_NONE`、`OOA_ADM_XML_AXML`、`OOA_ADM_XML_BXML`、`OOA_ADM_XML_SXML` 或 `OOA_ADM_XML_SERIAL`，依次表示仅 CHNA、原始静态 XML、带格式标志的静态 XML、文件内串行 XML 和逐帧输入。后三种情形的 `axml` 分别保存解码的静态 XML、当前累积快照和逐帧接口的累积快照。`xml_compressed` 表示文件采用 gzip。

SXML 的 `serial_documents` 为子文档总数，`serial_document` 从 1 开始，包含分段帧的静态段。打开后返回首个完整帧的快照。成功读取后返回刚交付的帧，成功跳转后返回目标帧，在可读 EOF 返回最后可读帧。失败保留原位置及快照。其他载体的两个计数为 0。

### PSR 5.1 物理点声像

在 ABI 1.54 及以上，先查询 `OOA_CAP_SCENE_RENDER`。对 `OOA_SCENE_PROFILE` 与 `OOA_5_1`，在 `ooa_render_config.required_flags` 中设置 `OOA_RENDER_PSR_5_1`，即可选用[PSR 方向增益](formats/dts-uhd-objects.md#选择-psr-51)。该标志仅用于创建渲染器。缺省使用 EAR。其他目标、双耳与 OAMD profile 请求这一标志时返回 `OOA_UNSUPPORTED`。

### PSR 自动布局

ABI 1.55 的 `OOA_RENDER_PSR_AUTO` 适用于 `OOA_SCENE_PROFILE` 的 `OOA_7_1`、`OOA_5_1_4` 和 `OOA_7_1_4`。检查 ABI 次版本与 `OOA_CAP_SCENE_RENDER` 后，在 `renderer_create` 的 `required_flags` 中选择相应标志。`OOA_RENDER_PSR_5_1` 和 `OOA_RENDER_PSR_AUTO` 互斥。1.54 和 1.55 的 PSR 限半径至少为 1 且无扩散的单一半径物理点。1.56 增加[近场与扩散](formats/dts-uhd-objects.md#近场与扩散)，沿用现有 `PointSpread`、`PointRadius` 对应的场景控制。参见[方向增益与几何](formats/dts-uhd-objects.md#选择-psr-auto)。

### Cartesian 对象声像

ABI 1.56 的 `OOA_RENDER_ADM_ALLOCENTRIC` 适用于 `OOA_SCENE_PROFILE`，在创建渲染器时加入 `ooa_render_config.required_flags`。扬声器使用 `OOA_CAP_SCENE_RENDER`，双耳使用 `OOA_CAP_SCENE_BINAURAL`，两者均先检查 ABI 次版本。该标志仅影响 [ADM Cartesian Objects](rendering.md#adm-cartesian-坐标)。缺省采用极坐标转换。CLI 使用 `ooa render scene.wav --target 7.1.4 --adm-cartesian allocentric -o room.wav`，输出记录在 `segment.adm_cartesian`。

ABI 1.57 为 Cartesian DirectSpeakers 单独提供 `OOA_RENDER_ADM_ALLOCENTRIC_DIRECT`，可与对象标志按位或。CLI 分别用 `--adm-cartesian direct` 和 `--adm-cartesian all`。帧与渲染器分开配置。自行创建带轴向范围或屏幕锁的 Cartesian DirectSpeakers 时，在 `ooa_frame_desc.required_flags` 中设置 `OOA_FRAME_ADM_CARTESIAN_DIRECT`。`ooa_adm_direct_speaker_desc` 和 `ooa_adm_direct_speaker_view` 在末尾提供 `x_min`、`x_max`、`y_min`、`y_max`、`z_min`、`z_max` 六个独立可选值。视图容量不足以表达这些控制时返回 `OOA_ABI_MISMATCH`。

### 读取 HOA 分量

ABI 1.53 的 ADM 读取器通过通用 `OOA_HOA` 元素交付[静态声场](formats/adm-bw64.md#静态-hoa-声场)。元数据的 `element_count` 计绑定槽，`frame_info.element_count` 计活动的场景元素。同一根 pack 分配的多个槽共享一个 `element_id`。在 `frame_element` 的结果中，用 `hoa_components` 的步长逐项读取阶和度，按同序的 `signal_ids` 查找平面，并使用 `hoa_normalization` 指示的归一化。

### 矩阵来源与近场参数

ABI 1.54 的 `adm_binding` 按输出槽返回 `matrix_channel_id` 及 `matrix_term_count`。对计算输出，依次以 `adm_matrix_term(metadata, binding_index, term_index, &term)` 读取输入 AC、UID、物理轨、CHNA 行、传输接口和有符号线性增益。下标从 0 开始，字符串由快照持有。预混输出直接关联物理轨，系数条数为 0。静音输入项的 `physical_track_known` 为 0。矩阵行需要完整的 1.54 绑定视图，旧容量返回 `OOA_ABI_MISMATCH`。

ABI 1.55 追加 `adm_matrix_block`。读取[矩阵时序](formats/adm-bw64.md#direct-matrix)前确认 `OOA_CAP_ADM_READ`、函数表长度与入口。`matrix_block_count` 为 0 时，静态计算行使用整组输入项，预混行直接读取源轨。定时行按以下方式索引。

1. 用 `adm_matrix_block(metadata, binding_index, block_index, &block)` 读取从 0 开始的块。`first_term` 和 `term_count` 指向当前行的连续系数范围。
2. 起点、插值终点、块结束均为绝对采样位置。实际时刻用相应 `*_sample` 减去 `*_fraction`。结束时刻属于后续区间。
3. 每个输入先应用 `delay_samples` 个采样点的延迟。系数从 `start_coefficient_gain` 插值到 `coefficient_gain`，行增益从 `start_gain` 插值到 `gain`。输入项的 `gain` 已包含行增益，表示最终合成目标。读取器交付混合后的 PCM，宿主可直接渲染。

`ooa_adm_limits.max_matrix_delay_bytes` 限制矩阵历史及 FIR 工作窗口，C 传 0 采用默认 16 MiB。源轨每点 4 字节，编码总线每点 8 字节，逐帧读取另保留一份用于交付失败后的重试。定时行的绑定视图以及正延迟的系数视图需要相应的 1.55 字段，容量不足返回 `OOA_ABI_MISMATCH`。`ooa inspect` 和 `ooa render` 通过 `matrix_blocks` 和 `matrix_terms` 报告时序，SXML 的后续变更随对应帧的 `matrix_bindings` 给出。

ABI 1.56 的[矩阵链](formats/adm-bw64.md#编码与解码矩阵链)沿用 `adm_binding`、`adm_matrix_block` 和 `adm_matrix_term`。`matrix_encode_pack_id` 标识关联的编码 pack。两级展开时，输入项的 `encoding.channel_id` 标识中间声道，`encoding.decode_term_index` 是解码块内展开前的零基序号。`encoding` 中的 `coefficient_gain`、`block_gain`、`delay_samples` 属于编码级。`decode_coefficient_gain`、`start_decode_coefficient_gain` 和 `decode_delay_samples` 属于解码级。解码行增益仍由块视图提供。

读取已展开的静态编码时，宿主先检查 `written_size`。`encoding` 按整个字段写入，单级输入的 `encoding.channel_id` 为空指针。1.55 视图仍可取得展开后的原始输入、等效增益和延迟总和。所有字符串由元数据快照持有。

ABI 1.57 的时变编码级保留两套块时钟。先检查 `OOA_CAP_ADM_READ`、`abi_minor >= 57` 和函数表 `written_size` 是否覆盖 `adm_matrix_bus_block`。

1. 通过 `adm_binding` 读取 `matrix_bus_count`。用 `adm_matrix_term` 和 `adm_matrix_block` 读取解码行。当 `bus_index_known` 为真时，`bus_index` 是该行内的零基中间声道索引，项上的延迟和增益属于解码级。
2. 用 `adm_matrix_bus(metadata, binding_index, bus_index, &bus)` 取得编码声道 ID、输入项数与块数。`adm_matrix_bus_term` 和 `adm_matrix_bus_block` 分别以总线内的索引读取原始来源与时序。块的 `first_term` 从这条总线的第一个输入项算起。
3. 按当前快照的索引访问。连续 S-ADM 可以改变解码项顺序，同一实例下暂未引用的总线会列在首个输出行中，以便保留延迟历史。确认当前输入要沿 `bus_index` 查找。旧视图无法容纳总线关联时返回 `OOA_ABI_MISMATCH`。

ABI 1.117 可为[静态 HOA 声场](formats/adm-bw64.md#静态-hoa-声场)指定分量幅值。宿主先确认 `abi_minor >= 117`。创建帧时给 `required_flags` 加 `OOA_FRAME_HOA_COMPONENT_GAIN`，所有 HOA 元素的 `ooa_element_desc` 都须覆盖 `hoa_component_gains`。非空指针指向 `signal_count` 个有限非负 `double`，顺序与 `signal_ids` 相同。输入只在 `frame_create` 期间借用。空指针表示全部为 1。非单位分量增益与该元素的 `layout_mixes` 互斥。

`ooa_element_view.hoa_component_gains` 按相同顺序交付，随帧存活。`ooa_hoa_component` 的步长保持原值。需要交付非单位增益且视图过短时，`frame_element` 返回 `OOA_ABI_MISMATCH`。C++ 宿主使用新增的 `HoaComponent::gain` 时须重新编译。

读取 `ooa_element_view.hoa_nfc_ref_dist` 可取得制作参考半径，单位为米。非零值需要 1.54 视图。宿主自行创建含该值的场景帧时，设置 `ooa_frame_desc.required_flags` 中的 `OOA_FRAME_HOA_NFC`，并填写 `ooa_element_desc.hoa_nfc_ref_dist`。创建场景渲染器时，设置 `OOA_RENDER_HOA_NFC` 及 `hoa_playback_distance_m`。两个标志仅用于各自的创建调用。先检查 `abi_minor >= 54`，再按目标查询 `OOA_CAP_SCENE_RENDER` 或 `OOA_CAP_SCENE_BINAURAL`。距离域和滤波历史见[近场补偿](rendering.md#hoa-近场补偿)。

### Matrix 变量绑定

ABI 1.58 在 `ooa_adm_config` 和 `ooa_adm_serial_config` 的末尾增加 `matrix_variables` 与 `matrix_variable_count`。先检查 `abi_minor >= 58` 和 `OOA_CAP_ADM_READ`，在 `required_flags` 加入 `OOA_ADM_MATRIX_CONTROLS`。只用常量相位时传空表。下例绑定了线性增益、角度和毫秒延迟，变量名须与系数中的引用一致。

```c
const ooa_adm_matrix_variable vars[] = {
    {"g", "0.5"}, {"ph", "180"}, {"lag", "0.03125"}
};
ooa_adm_config config = {
    .struct_size = sizeof(config),
    .required_flags = OOA_ADM_MATRIX_CONTROLS,
    .matrix_variables = vars,
    .matrix_variable_count = sizeof(vars) / sizeof(vars[0])
};
```

数组与字符串只需在 `adm_reader_open`、`adm_reader_open_multi` 或 `adm_serial_create` 调用期间有效。读取器复制绑定，跳转和重同步共用。名称按字节区分大小写，重复名称、非法名字或非有限十进制值返回 `OOA_INVALID_ARGUMENT`。同时使用传输选择或多接口时合并所需标志。`adm_matrix_term` 与 `adm_matrix_bus_term` 返回已计入极性的系数，宿主按[矩阵变量和极性](formats/adm-bw64.md#矩阵变量和极性)解释。

### 文件矩阵 FIR

检查 `OOA_CAP_ADM_READ` 和 `abi_minor >= 59` 后，在 `ooa_adm_config.required_flags` 中设置 `OOA_ADM_MATRIX_FIR`。该位隐含矩阵控制，可单独使用，也可与变量表、XML 载体和传输选择组合。`adm_serial_create` 收到此位返回 `OOA_UNSUPPORTED`。实验性 C++ 文件读取器使用 `AdmReaderOptions::matrix_fir`。

`adm_matrix_term` 与 `adm_matrix_bus_term` 在 `ooa_adm_matrix_term_view.phase_degrees` 中返回 [−90°, 90°] 的余角。读取前检查 `written_size`。非零余角要求视图能完整容纳该字段，容量不足返回 `OOA_ABI_MISMATCH`。原始双级链按总线分开查询，包括静态编码级。相位处理已计入读取器交付的 PCM，见[增益和时间约定](formats/adm-bw64.md#文件矩阵相移)。

### 文件传输映射

ABI 1.52 在 `adm_serial_chunk_element` 之后追加 `adm_file_transports`。先检查 `OOA_CAP_ADM_READ`、函数表的 `written_size` 和入口指针。工作线程调用 `adm_file_transports(&input, limits, visit, context, &diagnostic)`，在首帧读取成功后同步调用 `visit(context, id, name, track_count, uid_count)`。字符串在回调期间有效，名称可为 NULL。回调返回 `OOA_OK` 继续，其他状态立即返回给调用方。目录查询使用 XML 和容器预算，跳过音频数据。

选择时在 `ooa_adm_config.required_flags` 中置 `OOA_ADM_SELECT_TRANSPORT`，同时填写尾部的 `transport_id`。该字符串在打开期间借用。此标志隐含 SXML，可与 `OOA_ADM_SELECT_SXML` 组合。旧版库会拒绝它。调用方应按需先复制枚举结果，再从回调外打开所需的节目。

`ooa_adm_metadata_view.transport_id` 指向当前快照采用的映射 ID，适用于文件和逐帧输入。没有传输映射时为 NULL。先检查 `written_size` 覆盖完整指针，持有期与元数据句柄相同。详见[选择规则](formats/adm-bw64.md#选择传输映射)与 [C11 消费示例](../tests/adm_transports_host.c)。

### 多接口同步输入

ABI 1.53 在 `adm_file_transports` 之后追加两个函数。宿主检查 `OOA_CAP_ADM_READ`、函数表 `written_size` 和所用入口的指针。各接口的 ID 在去除首尾空白并折叠 ASCII 大小写后须唯一。

- 文件调用 `adm_reader_open_multi(inputs, count, &config, &reader, &diagnostic)`。按全局轨道顺序提供至少两个 `ooa_adm_file_transport`。首个文件携带 SXML。载体标志取 0 或 `OOA_ADM_SELECT_SXML`，`config.transport_id` 留空。`config.required_flags` 还可组合 `OOA_ADM_MATRIX_CONTROLS` 与 `OOA_ADM_MATRIX_FIR`。每个 `read_at` 及其上下文保持有效至销毁读取器。读取、跳转和快照沿用文件 API。
- 逐帧创建时在 `required_flags` 中设置 `OOA_ADM_MULTI_TRANSPORT`，可同时设置 `OOA_ADM_MATRIX_CONTROLS`。填入 `transports` 与 `transport_count`，`transport_id` 留空。`channels` 可填总数或 0。每次推送 XML 后，用 `adm_serial_read_multi(reader, inputs, count, max_frames, &frame, &diagnostic)` 提交各接口从同一样本开始的交错 float PCM。每块提供接口 ID、采样率、声道数、帧数、下一样本位置和当前 epoch。块的排列顺序任意。
- 成功后各路按返回的 `sample_count` 同步推进，保留长块的剩余样本。读完当前区间后返回 `OOA_END`。块缺失、重复、宽度或时钟不符时返回 `OOA_INVALID_ARGUMENT`，可以从原位置重试。

单接口把映射 ID 放在元数据快照。多接口的快照级 `transport_id` 为 NULL，各绑定的 `transport_id` 与 `transport_track` 给出大写 ID 和从 1 开始的本地轨号。`physical_track` 是所有接口按配置顺序拼接的全局轨号。显式静音槽的本地轨号为 0。读取尾部字段前检查 `written_size`。见 [C11 调用示例](../tests/adm_multi_host.c)和[文件对齐约定](formats/adm-bw64.md#多接口同步输入)。

### ADM 对象交互

ABI 1.117 的 `OOA_CAP_ADM_READ` 接受 `OOA_ADM_OBJECT_CONTROLS` 子查询。支持时，向 `ooa_adm_config` 或 `ooa_adm_serial_config` 传入[对象参数](formats/adm-bw64.md#对象交互)。数组和 ID 只在打开或创建期间借用。

```c
const ooa_adm_object_control edits[] = {
    {"AO_1003", OOA_ADM_GAIN, 0.75},
    {"AO_1003", OOA_ADM_AZIMUTH, 15.0}
};
ooa_adm_config config = {0};
config.struct_size = sizeof(config);
config.required_flags = OOA_ADM_OBJECT_CONTROLS;
config.object_controls = edits;
config.object_control_count = 2;
```

对每个 `OOA_ADM_OBJECT_PATH` 调用 `adm_binding_path`。当 `written_size` 覆盖整个 `parameters` 数组时，按 `OOA_ADM_GAIN`、`OOA_ADM_MUTE`、`OOA_ADM_AZIMUTH`、`OOA_ADM_ELEVATION`、`OOA_ADM_DISTANCE`、`OOA_ADM_X`、`OOA_ADM_Y`、`OOA_ADM_Z` 取值。`enabled` 表示当前路径授权。`value` 为该级对象的有效值，`minimum`、`maximum` 中的无穷端点表示该侧开放。应用位置偏移还需检查块坐标系。对象 ID 规范化后同一参数只能指定一次，所有值都须有限。

串行宿主检查函数表长度和指针后，可调用 `api.adm_serial_set_object_controls(reader, edits, 2, diagnostic)` 替换后续快照的全部设置。数组和 ID 在调用结束时释放借用。传 `NULL, 0` 清空设置。校验失败保留原设置，已排队及等待 FIR 输出的帧也沿用各自接收时的值。直播中尚未出现或暂未授权的参数在获准的快照上生效。

## S-ADM 的 C 接口

ABI 1.50 提供进程内的[串行 ADM 帧读取](formats/adm-bw64.md#s-adm-帧序列)。调用 `ooa_get_api(1, 50, sizeof(api), &api)`，检查 `written_size` 已覆盖 `adm_serial_chunk_element`，确认各入口有效且 `OOA_CAP_ADM_READ` 可用。CLI 的 `ooa capabilities` 和 Python 的 `capability_report()` 均以 `adm_serial_read` 报告这项能力。

1. 调用 `adm_serial_create`。配置 `sample_rate` 和交错轨数 `channels`，按需指定 `programme_id`、`transport_id`、初始 `epoch` 与 `ooa_adm_limits`。采样格式为本机 float32，轨号从 1 开始。配置至少覆盖到 `channels`。
2. 将 `ooa_adm_serial_view` 清零并填写 `struct_size`，至少覆盖到 `sample_count`。每次 `adm_serial_push` 提交一个完整 XML 文档，分段帧按段号分别提交。按 `written_size` 读取帧头。使用 `adm_serial_change` 和 `adm_serial_chunk_element` 按原始顺序查询变更和分段元素，索引从 0 开始。复制需要保留的字符串，下一次提交、重置或销毁会结束借用期。
3. 按 `status` 处理下表所列的时间区间。以 `adm_serial_remaining` 查询未读长度，向 `adm_serial_read` 传入最多 `max_frames` 个完整采样时刻。每次成功后按 `frame_info.sample_count × channels` 推进浮点指针，剩余部分继续提交。场景边界和资源预算都可能缩短本次读取。`OOA_END` 表示当前区间已读完，可以提交下一份文档。
4. 通过 `adm_serial_metadata` 获取当前累积元数据快照，等待同步时返回 `OOA_NOT_FOUND`。沿用 ADM 文件的查询入口、`adm_metadata_release` 和 `frame_release`。已交付的帧和快照可在 `adm_serial_reset` 或 `adm_serial_destroy` 后继续使用。

| 状态 | PCM 与时间 |
| --- | --- |
| `OOA_ADM_SERIAL_PRESENTED` | 按所选节目的时钟交付场景。 |
| `OOA_ADM_SERIAL_RESYNCHRONISED` | 读取器已恢复完整元数据。按返回的 `epoch` 和 `start_sample` 对齐渲染器。 |
| `OOA_ADM_SERIAL_WAITING` | 按时长消费 PCM，交付无元素、无信号且 `scene_bound=0` 的场景。 |
| `OOA_ADM_SERIAL_PARTIAL` | 静态分段，保留先前的元数据和时钟。该段无需 PCM。 |

尚有未读 PCM 时再次提交会返回 `OOA_INVALID_ARGUMENT`，剩余 PCM 可继续读取。XML 处理失败会清除连续状态，下一次完整文档或静态段齐备的末段可恢复同步。`adm_serial_reset` 同时丢弃未读 PCM。读取失败后可在原位置重试。完整用例见 [C11 宿主](../tests/adm_serial_host_tests.c)与 [Python 示例](PYTHON.md#s-adm-帧读取)。

### 直播缓冲模式

ABI 1.60 支持[直播矩阵相移](formats/adm-bw64.md#直播矩阵相移)。检查 `OOA_CAP_ADM_READ` 及覆盖 `adm_serial_finish` 的完整函数表。`ooa capabilities` 与 Python 的 `capability_report()` 报告 `adm_serial_fir`。创建时将 `OOA_ADM_SERIAL_FIR` 加入 `ooa_adm_serial_config.required_flags`，`struct_size` 覆盖 `matrix_max_delay_samples`。该标志隐含矩阵变量控制，可与 `OOA_ADM_MULTI_TRANSPORT` 合用。`OOA_ADM_MATRIX_FIR` 专用于文件。

1. 按原有顺序调用 `adm_serial_push`，用 `adm_serial_remaining` 确定当前输入区间还需多少 PCM。
2. 用 `adm_serial_write` 或 `adm_serial_write_multi` 写入。`OOA_OK` 时所有接口前移 `consumed` 个采样点。`OOA_NEED_OUTPUT` 时先取帧，再重试相同输入。`OOA_END` 表示本输入区间已提交完毕。
3. 调用 `adm_serial_pull`，每次 `OOA_OK` 都取得一个 `ooa_frame`，还可要求同一输出时间的 `ooa_adm_metadata`。等待同步时该指针为空。两个句柄分别用 `frame_release` 和 `adm_metadata_release` 释放。`adm_serial_metadata` 仍报告输入快照。`OOA_NEED_INPUT` 表示下一步需要 PCM、下一份 XML 或收尾。
4. 最后一帧及所有分段提交后调用 `adm_serial_finish`，再调用 `adm_serial_pull` 直至 `OOA_END`。`finish` 可以重复调用。`adm_serial_reset` 丢弃待交付的样本、快照和历史，允许接收新流。

C 视图构造失败时，可用相同或更短的长度重试取帧。实验性 C++ 调用 `pull()` 取得预览，保留所需句柄后用 `commit_pull()` 前移。`finished()` 表示输入已结束，尾部仍可取帧。参见 [C11 示例与重试测试](../tests/adm_multi_host.c)和 [Python 读写循环](PYTHON.md#s-adm-矩阵相移与缓冲读取)。

## IAMF/OAR 的 C 接口

启用 `OOA_IAMF_PREFIX` 和配套的 `OOA_OAR_PREFIX` 后，安装包的 `OOA::ooa` 可在宿主工作线程读取原始 IAMF 描述符与时间单元，并调用 OAR。通过 `query_capability` 分别查询 `OOA_CAP_IAMF_DECODE` 与 `OOA_CAP_OAR_RENDER`。`core` 配置下两项均回报 `supported=0`，创建入口回报 `OOA_UNSUPPORTED`。ABI 1.5 另提供描述符目录和 MP4 中 IAMF 轨的样本表，见[下文](#描述符目录与-mp4-中的-iamf-轨abi-15)。

1. 对以描述符开头的连续字节调用 `iamf_presentations`。数据 OBU 紧跟描述符时可列出 ID，只有完整描述符前缀时设置 `at_end`。零容量查询返回 `OOA_BUFFER_TOO_SMALL` 和所需数量；再次调用按文件顺序写入 ID。这是码流提供的 presentation 清单，能否解码取决于所选 presentation 的编码、布局及后端。
2. 填写 `ooa_iamf_config` 并调用 `iamf_reader_create`。缺省选第一个 presentation；显式 ID 设置 `presentation_id_known=1`，允许 ID 为零。所选 ID 缺席时读取器回报 `OOA_NOT_FOUND`。`epoch` 标记时间轴；`start_sample` 是第一个输入时间单元的有符号样本位置。ABI 1.5 追加 `playback_sound_system_known` 与 `playback_sound_system`：回放布局的 IAMF sound_system，为可伸缩声道元素选层（不设时取最高层，见[格式说明](formats/iamf-oar.md#可伸缩声道元素)）。
   双耳播放时，以 `OOA_IAMF_HEADPHONE_LAYERS` 查询 `OOA_CAP_IAMF_DECODE`（ABI 1.130）。在创建或重置时设置同名 `required_flags` 位，令 `playback_sound_system_known=0`。耳机模式 0 优先立体声层，1 和 2 使用最高层。每个元素单独选层，读取器输出各元素的 PCM。用 `OOA_BINAURAL` 创建 OAR 渲染器。
3. 调用 `iamf_reader_push(reader, bytes, size, &consumed)`，按实际接受量移动输入指针。产生一帧并留有输入时回报 `OOA_NEED_OUTPUT`，先 `iamf_reader_receive` 再投剩余字节。已有待取帧时接受量为零。全部接受时，`OOA_OK` 表示有帧，`OOA_NEED_INPUT` 表示等待后续字节。输入投完后 `iamf_reader_finish`，继续接收至 `OOA_END`。读取错误后 `iamf_reader_diagnostic` 提供阶段、字节位置、原生元素 ID（`element_known` 时的 `element_index`）与 libiamf 返回码。
4. `frame_info` 报告 `OOA_IAMF_PROFILE`、原生 presentation ID、时间单元序号（`access_unit`）、起始字节偏移、epoch 和样本区间。偏移从本轮输入的描述符开头计数，指向该时间单元的首个 OBU；省略 temporal delimiter 的序列按所有音频子流的物理单元边界定位。`frame_signal` 提供元素顺序内的原始 PCM，每个信号 ID 由标记位、原生元素 ID 与平面序号组成。`iamf_frame` 给出原生元素与 sub-mix 的个数，以及通用场景绑定结果。`iamf_element.first_signal` 是该元素第一平面在 `frame_signal` 中的索引。通用绑定成功后可通过 `frame_element`、`frame_update` 查看转换结果：对象的每个位置子块是一个 `OOA_IAMF_MOTION` 更新（`iamf_position` 指向其曲线，`first`／`last` 为起止值），对象、声道床与 HOA 的元素视图以 `iamf_gains` 给出元素 mix gain、element gain offset 与输出 mix gain 的增益轨，布局代码 0–8 的声道元素是具名床，视图止于这些字段之前时返回 `OOA_ABI_MISMATCH`。绑定帧的 profile 仍是 IAMF，场景渲染器通过 `frame_create` 重建的帧渲染；`frame_info.element_count` 只计通用元素。原生元素与参数在绑定失败的帧上同样可读。
5. `iamf_parameter` 和 `iamf_subblock` 的 scope 选 `OOA_IAMF_ELEMENT_GAIN` 或 `OOA_IAMF_POSITION` 时按帧内元素索引取值；选 `OOA_IAMF_OUTPUT_GAIN` 时按 sub-mix 索引取值。参数保留 ID、时钟速率、默认值标志及覆盖本帧的所有子块。样本区间为半开区间，`begin_tick` 和 `duration_ticks` 属于参数时钟。`values[对象][分量]` 提供起点、终点、控制点及其相对时间，`control_samples[对象][分量]`（ABI 1.5）给出贝塞尔子块各值控制点所在的 epoch 样本（IAMF 7.5.3 节，与子块边界同样换算），其他子块为 `begin_sample`；增益用 dB，极坐标用左正方位角、上正仰角（度）及归一化距离。笛卡尔位置沿用 IAMF 单位立方体坐标。可读取的动画类型与 OAR 实际支持的类型见[格式范围](formats/iamf-oar.md)。
6. 调用 `oar_create`，传入持有的 IAMF 帧、扬声器布局或 `OOA_BINAURAL` 和所需位置更新粒度。诊断输出可为 NULL；创建失败时消息使用静态字符串。用 `oar_info` 读取实际通道数、时延、滤波尾长和位置更新粒度。按索引调用 `oar_channel` 得到 PCM 顺序、声道名称及扬声器身份；双耳名称为 `left_ear`、`right_ear`，`speaker_known=0`。
7. 逐帧调用 `renderer_process`。首帧可从该代的任意已解码帧开始，后续样本须连续。`frame_signal` 保留完整原始块。OAR 在滤波前将 codec 有效区外的输入置零，返回完整输出块与原 `codec_valid`。两个端点均未知时取整块；存在 codec trim 时两个端点均已知。`OOA_BUFFER_TOO_SMALL` 返回所需帧数，可使用同一输入重试。
8. `renderer_drain_audio` 首次交付完整的待排滤波输出，起点为最后原始块的结束样本；之后返回 `OOA_END`。无尾部或尚未交付输入时直接结束。若末帧从样本 S 开始、有效结束偏移为 E，则相应响应的结束位置为 S + E + tail_samples；其中一部分可能落在最后的 process 块中。宿主按该时间窗截取最后一块和 drain 输出。旧 `renderer_drain` 遇到实际待排尾部时回报 `OOA_NEED_OUTPUT`，此时仍可用 `renderer_drain_audio` 取出全部样本。
9. `renderer_reset(renderer, epoch)` 以相同 epoch 清空滤波历史，供同一代帧重放。`iamf_reader_reset(reader, &config)` 开始新一代，可换 presentation、epoch 和媒体起点。准确 seek 由宿主选择编解码器预滚动位置，重新输入描述符与该位置起的时间单元，并用新一代的首帧创建 OAR。销毁读取器或 renderer 后，持有的帧与其借用视图继续有效，直至 `frame_release`。

### OAR 外部双耳滤波器

ABI 1.131 起，用 `OOA_OAR_EXTERNAL_FILTERS` 单独查询 `OOA_CAP_OAR_RENDER`。创建时将该位写入 `ooa_oar_config.required_flags`，目标为 `OOA_BINAURAL`，`binaural_filters` 留空。`binaural_left_acn` 与 `binaural_right_acn` 各指向 16 条按 ACN 顺序连续排列的 48 kHz 单精度响应，归一化为 SN3D。每条长度相同，为 16 至 2048 个抽头。`binaural_values_per_ear` 填写单耳总值数，即 16 倍响应长度。

`oar_create` 在创建时复制响应。重置会清空历史并保留该副本。对象与声道床按三阶卷积，一至三阶场景取相应的 ACN 前缀。直达信号沿用自身路由，四阶场景返回 `OOA_UNSUPPORTED`。尾部样本数以 `oar_info` 为准。见[双耳数据](formats/iamf-oar.md#双耳数据)。

### OAR 扬声器布局扩展（ABI 1.119）

用 `OOA_CAP_OAR_RENDER` 单独查询 `required_flags = OOA_OAR_EXTENDED_TARGETS`。成功后可传 `OOA_OAR_MONO`、`OOA_OAR_3_1_2`、`OOA_5_1_2_TOP_FRONT`、`OOA_OAR_7_1_2`、`OOA_OAR_7_1_5_4`、`OOA_OAR_10_2_9_3` 或 `OOA_OAR_SYSTEM_E`、`OOA_OAR_SYSTEM_F`、`OOA_OAR_SYSTEM_G`。创建时标志保持 0。`OOA_OAR_*` 目标专用于 OAR，输出身份见[布局表](formats/iamf-oar.md#oar-渲染器)。

切换前检查 `written_size` 覆盖 `oar_set_speaker_target` 且该函数指针有效。工作线程按下列顺序操作。

1. 保留最近一次 `renderer_process` 成功的 IAMF 帧，在下一次处理前调用 `oar_set_speaker_target(renderer, target, previous)`。该帧须来自同一读取器、同一代和同一时间轴。
2. 成功后重新读取 `oar_info` 和所有 `oar_channel`，原来的名称视图失效。按新布局准备缓冲区，继续提交下一帧。渲染器在内部[预送上一帧](formats/iamf-oar.md#扬声器目标切换)，宿主播放游标保持原位。
3. 切换失败保留原目标。刚创建或重置、尚无上一帧、已经排空或进入失败状态时返回 `OOA_INVALID_STATE`。跨读取器或上一帧时间不符时返回 `OOA_INVALID_ARGUMENT`。双耳目标仅通过创建实例选择。

### 描述符目录与 MP4 中的 IAMF 轨（ABI 1.5）

ABI 1.5 让 C 宿主在解码前检查 IAMF 码流，并自行读取 MP4 中的 IAMF 轨。用 `ooa_get_api(OOA_ABI_MAJOR, 5, …)` 取得函数表。

- **目录**：`iamf_catalogue_create` 接收以描述符开头的字节（`ooa_probe_input`，与 `iamf_presentations` 相同），字节停在描述符内部且未设 `at_end` 时返回 `OOA_NEED_INPUT`。成功时交付独立持有的目录句柄，由 `iamf_catalogue_release` 释放；视图中的字符串与数组属于目录，与输入字节无关。`iamf_catalogue_info` 给出 IA 序列头的两个 profile、编码配置/音频元素/mix presentation 的个数与描述符字节数（首个数据 OBU 的位置）。`iamf_codec` 给出编码配置 ID、四字符 `codec_id`、每帧样本数、`audio_roll_distance`、本库能否解码（`decoded`）及 LPCM 的采样率与位深；`iamf_audio_element` 给出元素 ID、类型、所用编码配置、子流 ID、声道数、可伸缩层数与最高层的 `loudspeaker_layout`（扩展布局为 15，扩展码 0–19 的单层元素可从场景帧读取扬声器角色，底层后对按 `custom_id` 和极坐标区分，见[扩展扬声器布局](formats/iamf-oar.md#扩展扬声器布局)）。`iamf_presentation` 给出 ID、按语言的标签（`ooa_iamf_label` 数组）与 sub-mix 个数，并给出为该 presentation 创建的读取器对这些描述符的结论：`support` 为 `OOA_OK` 时读取器可完成配置，场景绑定与 OAR 输入支持分别由 `iamf_frame` 和 `oar_create` 报告。配置失败时给出读取器报告的状态、阶段（`OOA_STAGE_IAMF_*`）、元素与消息，例如编码、采样率、层数或 libiamf 的 IA profile 规则。`iamf_sub_mix`、`iamf_mix_element`（元素 ID、各标签语言的注释、耳机渲染模式、双耳滤波 profile、mix gain 参数 ID 与缺省值）与 `iamf_mix_layout`（布局类型与 `sound_system`）按 presentation、sub-mix 与序号逐层读取。描述符有误时创建返回 `OOA_CORRUPT` 等状态，可选的诊断给出 `OOA_STAGE_IAMF_OBU`、字节偏移与消息。
- **MP4**：`iamf_mp4_open` 通过与 ADM 输入相同的 `read_at` 回调读取盒结构与样本表，不读样本数据；`max_box_bytes`、`max_samples`、`max_depth` 为零时取缺省上限。打开后句柄保存所需的全部内容，不再调用回调。含 IAMF 轨的文件在完成目录解析后返回 `OOA_OK` 和句柄，可读 IAMF 轨数可以为零。无 IAMF 轨时返回 `OOA_NOT_FOUND`。文件格式、盒结构或读取失败时按原因返回 `OOA_UNSUPPORTED`、`OOA_CORRUPT` 或 `OOA_IO_ERROR`。打开失败时句柄为空，诊断给出文件偏移与原因。`iamf_mp4_info` 给出 movie 时间刻度、全部轨数和可读 IAMF 轨数（`iamf_track_count`）；`iamf_mp4_track` 按 `moov` 中的序号描述每条轨（track ID、handler、样本项类型），IAMF 轨不可读时给出状态、文件偏移与原因；可读的 IAMF 轨另给出时间刻度、是否分片、样本数、edit 数、`roll` 样本组的距离、成员数与是否推定，以及 `iacb` 中的描述符字节和它们在文件中的偏移。`iamf_mp4_sample` 给出样本的文件偏移、大小、时长（不含末尾裁剪的样本）、解码时间、所属样本项（`entry`，从 0 起）及该样本项的描述符与其文件偏移，`iamf_mp4_edit` 照写给出 edit。轨视图的 `sample_entry_count` 为样本项数，其描述符为第一个样本项的。
- **读取与 seek**：宿主把样本所属样本项的描述符送入 `iamf_reader_push`，再依次送入从文件读出的样本字节，二者连起来就是 IA 序列（MP4 样本不含时间分隔符）。样本的 `entry` 改变处开始一个新的 IA 序列：宿主为它新建读取器，送入新样本项的描述符，`start_sample` 取该样本的解码时间。`iamf_mp4_locate(track, decode_time)` 给出含该时刻的样本、按 `roll` 距离提前（但不越过同一样本项连续样本段的第一个样本）的预滚动起点样本及其解码时间；从预滚动起点读取时，把 `ooa_iamf_config.start_sample` 设为该解码时间（时间刻度等于采样率时直接相同），丢弃目标样本之前的帧。定位区间为 `[decode_time, decode_time + duration)`。首样本之前、分片时间空档、最后一个样本结束处及之后均返回 `OOA_NOT_FOUND`。首个 `tfdt` 可为非零，解码区间重叠的轨道报告 `OOA_CORRUPT`。样本项须引用文件内的媒体数据，每个非空样本应完整位于一个 `mdat` 载荷内。

创建与打开先清零输出句柄。失败时诊断中的消息在同一线程下一次创建目录或打开 MP4 之前有效。目录与 MP4 句柄可在任意时刻释放，读取器与已交付帧不受影响。[验证](../tests/iamf_host_c_api_tests.c)

## 状态推进

`ooa_decoder_config.presentation_source_id` 接受原生独立节目 ID `0…7`，默认选择 `0`。每个 session 解码一个节目及其按顺序排列的至多八个 dependent（ID 0…7），交付最多 16 个具名基础 PCM 声道。pending 配置和帧中的 `presentation_source_id` 保留原生 ID，`presentation_id` 为 `presentation_source_id + 1`。reset 保留选择；切换节目通过新 session 和 epoch 完成。

超出 `0…7` 的选择在创建时返回 `OOA_UNSUPPORTED`。完整 AU 确认所选节目缺席时，诊断位于 `OOA_STAGE_BASE`，后端原因是 `presentation_not_found`。多个 dependent 分别补充独立位置或替换 independent 的对应位置。两个 dependent 争用同一位置、多 dependent 中出现双单声道、最终位置超过 16 个按实际拓扑报告不支持。converted-from-AC-3（Type 2）可作为独立节目解码，后跟 dependent 则报告分组错误。整个 AU 先验证帧边界与分组结构。音频语法、CRC、JOC 和 OAMD 仅处理所选节目，未选节目的合法额外 dependent 保留为跳过内容。OOA 解析原始帧并校验 CRC，每个编码源维护独立的合成、噪声与增益历史。[原生 PCM 后端](formats/eac3-joc.md#原生-pcm-后端)列出可用的音频工具。[抖动噪声种子](formats/eac3-joc.md#解码边界)取自恢复标准字节序的原始同步帧。完整范围见[支持矩阵](SUPPORT.md)。

1. 以 `ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api)` 获取表。检查返回状态、字段完整写入长度和所需函数指针。
2. 清零配置并填写 `struct_size`，选择 `OOA_INSPECT`、`OOA_BASE_AUDIO` 或 `OOA_COMPLETE_SCENE`，设置初始 epoch。意图区分结构检查、基础声道 PCM 和完整原生场景。
3. `decoder_push` 接受 AU 或任意字节分块，返回实际接受数。`OOA_NEED_OUTPUT` 时先调用 receive，再重投尚未接受的字节。
4. `decoder_receive` 返回帧、`OOA_NEED_INPUT`、`OOA_CONFIG_CHANGED` 或错误。配置变化时读取 `decoder_pending_config`，按其采样率和语义准备消费路径，再确认相同 config ID。
5. 首次确认使用创建时的 epoch；后续配置边界使用新 epoch。旧配置的滤波尾部先交付，再出现新配置。宿主持有的旧帧继续有效，其播放资格由宿主 epoch 判断。
6. 输入结束后调用 `decoder_finish`，继续 receive 并处理期间的配置确认，直至 `OOA_END`。错误通过 diagnostic 定位阶段、AU、字节/位或样本；数据路径失败后用新 epoch reset 或销毁。

`finish` 可在等待配置确认时发生，EOF 状态保留。错误 ID、重复当前 epoch、非法时间基等调用错误保持既有待处理状态。reset 清空解码、滤波、元数据历史并把源样本时钟置零。精确随机访问由宿主预滚动，所需长度见[访问单元、seek 与目标切换](#访问单元seek-与目标切换)；接口提供从已知起点重放所需的样本与 PTS 映射。

场景渲染失败时，若错误来自单个元素，ABI 1.90 的 `renderer_diagnostic` 将 `element_known` 置为 1，`element_index` 保存该场景元素的 64 位 ID，`sample` 仍是块的起点。多个元素错误按场景顺序报告。成功重试清除上次失败的元素标记。

## 帧、时间和输出

帧拥有 PCM 与元数据。receive 返回一个引用，`frame_retain` / `frame_release` 管理生命周期。getter 中的指针在该帧至少保留一个引用期间有效，decoder reset 或销毁保持已交付帧的内容。单个 decoder 或 renderer 的可变操作在工作线程串行执行。默认回调消费提前准备的 PCM。OAMD 扬声器还可执行[预先准备的计划](#工作线程准备与回调执行)。

源样本索引、媒体 PTS/DTS 和字节位置分开表示。PTS 使用整数 tick 与有理时间基，滤波输出的媒体起点按精确采样偏移换算。`source_pts` 与 `dts` 保留所属 AU 内最近一次显式提供的原始时标。字节流模式可在同一 AU 内的各主时间组更新时标。每组时标锚定独立 ID 0 的起点，组内所选节目的字节位置保留为来源位置；选择非零节目时沿用该时间组的 PTS/DTS。后续组的媒体 PTS 按样本数外推。`codec_valid` 分别标识两端是否已知，`filter_tail`、delay 和 tail 长度保留算法贡献。宿主应先渲染所有维持历史所需的帧，再将 codec、容器及 seek 范围求交。

宿主用 `frame_create` 创建的帧可表达读取器交付的同类元素：`OOA_DIRECT_SPEAKERS` 床、物理或 ADM polar 运动的点对象，以及 ABI 1.5 起的 `OOA_ADM_DIRECT_SPEAKER` 元素、`OOA_ADM_CARTESIAN` 运动、分数端点和 IAMF 位置与增益。`OOA_IAMF_MOTION` 运动的 `iamf_position` 指向 `ooa_iamf_position`：`coordinates` 为 `OOA_IAMF_POLAR` 或 `OOA_IAMF_CARTESIAN`，三个 `ooa_iamf_curve` 各给出形状（`OOA_IAMF_STEP`、`OOA_IAMF_LINEAR`、`OOA_IAMF_BEZIER`）、起值、终值，贝塞尔另有控制值与控制点样本，时段为运动的 `begin_sample`／`end_sample`；这一类运动不读 `first`／`last`，也不接受分数、尺寸、处理参数与 diffuse。极坐标三值形状相同且不能是贝塞尔，笛卡尔三值同为 STEP 或都不是，取值须在 IAMF 的范围内，控制点样本须在时段内。对象与 `OOA_DIRECT_SPEAKERS` 床的 `ooa_element_desc.iamf_gains` 是 `ooa_iamf_gain_track` 数组，每条轨的 `subblocks` 是首尾相接的 `ooa_iamf_gain_subblock`（起止样本与 dB 曲线），覆盖整帧；各轨的 dB 值相加后作用于元素的每个信号。ADM DirectSpeakers 元素带增益轨返回 `OOA_INVALID_ARGUMENT`。语义见[渲染](rendering.md#iamf-位置与增益)。ABI 1.5 的 `OOA_HOA` 元素是高阶 Ambisonics 分量：`ooa_element_desc` 末尾的 `hoa_components` 为每个信号给出一个 `ooa_hoa_component`（阶 `order` 与度 `degree`，|度| 不大于阶，阶至多 31，同一阶与度不重复），顺序与 `signal_ids` 相同，`hoa_normalization` 为 `OOA_HOA_N3D`、`OOA_HOA_SN3D` 或 `OOA_HOA_FUMA`（只到 3 阶），不带扬声器与运动，可带与对象相同的 IAMF 增益轨；`frame_element` 的视图在同名字段中给出这些值，视图结构在其之前结束时返回 `OOA_ABI_MISMATCH`，描述结构在其之前结束时不能给出 HOA 元素，其他种类的元素带 HOA 字段返回 `OOA_INVALID_ARGUMENT`。IAMF 读取器把场景元素交付为这种元素，见 [IAMF 适配器](formats/iamf-oar.md#适配器)。`ooa_motion` 末尾的 `begin_fraction`／`end_fraction` 与 `ooa_update_view` 同义，ADM polar 与 Cartesian 端点等于整数样本减去该分数；其后的 `first_extent`／`last_extent` 给出端点的 ADM 尺寸（width、height、depth，含义见 [ADM/BW64 合同](formats/adm-bw64.md#对象尺寸)），较短的结构与全零表示点源，物理运动不接受尺寸；其后的 `first_params`／`last_params` 指向 ADM polar 端点的处理参数 `ooa_adm_object_params`（channelLock 与 maxDistance、divergence 与 azimuth_range、zoneExclusion 的 `ooa_adm_zone` 数组，`screen_ref` 与参考屏幕 `ooa_adm_screen`，NULL 表示默认屏幕，以及 `screen_edge_horizontal`／`screen_edge_vertical` 给出的 screenEdgeLock），NULL 或较短的结构表示没有，创建时只借用，Cartesian 运动带参数返回 `OOA_UNSUPPORTED`（分子小于分母，零表示整数端点），物理运动不接受分数；最后的 `first_diffuse`／`last_diffuse` 给出 ADM 端点的 diffuse（0…1），物理运动不接受。ADM DirectSpeakers 元素只关联一个信号，`ooa_element_desc.adm_direct_speaker` 指向 `ooa_adm_direct_speaker_desc`：polar 位置、线性幅度增益、可选的位置范围与频率、common pack ID 与原序扬声器标签，或以 `cartesian`／`cartesian_position` 给出不带范围的 Cartesian 位置，以及 polar 位置的 screenEdgeLock，字符串在创建时复制；查询与读取器的帧相同，通过 `frame_element` 与 `adm_direct_speaker`，后者不再依赖 ADM 读取模块。按 ABI 1.5 之前的头文件编译的宿主传入较短的 `ooa_motion`（整数端点）与 `ooa_element_desc`，照常创建；较短的元素描述不能给出 ADM DirectSpeakers，返回 `OOA_ABI_MISMATCH`。由 ADM 读取器各帧的视图重建的帧、由 IAMF 位置与增益的视图重建的帧经场景渲染器输出与原帧逐样本相同。[验证](../tests/scene_c_api_tests.c)

`renderer_process` 每次消费一个完整不可变帧，把平面 float32 写入调用方的声道指针与 stride。容量不足时返回所需帧数并保持 renderer 状态。输出顺序通过 `renderer_speaker` 查询，与创建配置一致。输出布局按扬声器身份和几何匹配；8 路与 10 路分别可能代表不同空间布局。

ABI 1.92 追加 `OOA_7_1_6`（11）与 `OOA_9_1_4`（12）。两种[14 路布局](rendering-oamd.md#716-和-914-目标)共享前八路，后六路通过 `renderer_speaker` 区分顶侧与前宽。按 `abi_minor >= 92` 和实际渲染能力选择。旧库遇到新目标返回 `OOA_UNSUPPORTED`。`OOA_BINAURAL` 保留数值 10。OAR 专用入口沿用原目标集。

`OOA_9_1`、`OOA_9_1_2_TOP_SIDE`、`OOA_5_1_6` 的值分别为 13、14、15，旧库可能返回 `OOA_UNSUPPORTED`。JOC 自定义输出先用 `OOA_CAP_OAMD_RENDER` 查询 `native_profile_known=1` 和 `native_profile=OOA_NATIVE_RENDER_OOA_POLAR_V1`。创建时填入相同的算法选择，并设置 `profile=OOA_OAMD_PROFILE`、`layout=OOA_LAYOUT_CUSTOM` 和有序的 `speakers` 数组。主机可逐路调用 `renderer_speaker` 确认[极坐标输出](rendering-oamd.md#极坐标输出)。TrueHD 专用 C 读取器的布局值 0 表示交付解码信号。

C ABI 的 `OOA_9_1_6`（值 9）提供 16 路目标，顺序为 L、R、C、LFE、侧左、侧右、后左、后右、前宽左、前宽右、顶前左、顶前右、顶侧左、顶侧右、顶后左、顶后右，几何与各类元素的规则见 [9.1.6 目标](rendering-oamd.md#916-目标)；ID 1 至 3 对活动 ISF 槽位返回 `OOA_UNSUPPORTED`。通过控制检查后诊断为 `missing_isf_matrix`，ID 1、2 可先因 balance 报告 `unsupported_balance`。ID 4 使用 `704` 和 `504` 做 [9.1.6 投影](rendering-isf-reference.md#916-近似算法-id-4)。

ABI 1.93 新增 `OOA_NATIVE_RENDER_OOA_ISF_OVERLAP_V1`（ID 5）。它为 5.1.6、7.1.6、9.1、9.1.2、9.1.4、9.1.6 的活动 ISF 提供[近似矩阵](rendering-isf-reference.md#有符号重叠算法-id-5)。在能力查询和创建配置中设置 `native_profile_known=1`、`native_profile=5`。JOC 路径用 `OOA_CAP_OAMD_RENDER` 查询算法，单独用 `OOA_CAP_ISF` 查询表。TrueHD 路径的两项查询分别为 `OOA_CAP_TRUEHD_RENDER` 和 `OOA_CAP_TRUEHD_ISF`。查询表时保持 `native_profile_known=0`。算法可用且表缺失时仍可渲染床和动态对象。

C ABI 的 `OOA_7_1_4`（值 8）提供 12 路目标，适用于全部原生算法。PCM 顺序为 L、R、C、LFE、侧左、侧右、后左、后右、顶前左、顶前右、顶后左、顶后右。调用方为 `ooa_audio_buffer` 提供 12 路存储；`OOA_LAYOUT_CUSTOM` 可表达同一几何的其他顺序。C++ 对应 `OamdLayout::surround_7_1_4`。此布局追加值沿用 ABI 1.1 的结构和函数表；实际可用性通过创建实例检查，几何及控制合同见[7.1.4 目标](rendering-oamd.md#714-目标)。

JOC 尾部由 decoder_receive 交付并经过 renderer；当前直接声 renderer 的 drain 结束处理并返回 END。布局变更创建新 renderer，增益历史由宿主送入保留的帧重建，见[访问单元、seek 与目标切换](#访问单元seek-与目标切换)。基础音频回退必须通过显式意图选择。

## 访问单元、seek 与目标切换

ABI 1.2 新增 `access_unit_probe`，供播放宿主列出节目、定位访问单元。`ooa_probe_input.bytes` 必须从独立子流 0 的同步帧开始；函数按字节流解码器的分组方式读到下一个独立子流 0 的同步帧之前，或在 `at_end` 为真时读到末尾，再按 ETSI TS 102 366 附录 F.2 检查这一访问单元。`ooa_access_unit_info` 返回其字节数、采样率、每节目样本数、同步帧数、时间组数，以及各独立节目的类型（`OOA_PROGRAMME_*`）与 dependent 数；节目 i 即 `ooa_decoder_config.presentation_source_id` 的 i。`at_end` 为假时，单元要等下一单元首个同步帧的帧头到达才算完整，此前返回 `OOA_NEED_INPUT`。截断、损坏和不支持的同步帧分别返回 `OOA_TRUNCATED`、`OOA_CORRUPT`、`OOA_UNSUPPORTED`，`error_byte_offset` 给出其位置。函数不解码、不保留状态。宿主用第一个单元列出节目，逐单元调用得到各单元的起始字节；解码器的字节流输入必须从同步帧开始，不会自行重新同步。

定位到第 k 个访问单元时，宿主为 `decoder_reset` 和 `renderer_reset` 设置同一个新 epoch。从第 k − p 个单元开始顺序提交并渲染，丢弃目标样本之前的输出。重置后的源样本时钟以预滚动起点为零。选择起点时要同时考虑解码器、渲染器和元数据的历史。

- **解码器**按编码源重建 IMDCT 重叠、QMF 分析与合成的滤波历史，以及 JOC 矩阵的帧间插值。启用 `cons_noisegen` 时，各源同步帧决定抖动噪声。原生 E-AC-3 解码还保留各全频声道的瞬态前噪声抑制状态。按 [TS 102 366 §E.1.3.2.22 和 §E.2.7](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)，`transprocloc` 以 4 个样本为单位，最大偏移为 4,092 个样本，可指向后续同步帧。原生后端交付的 PCM 保留开头 256 个重叠合成样本。以承载声明的同步帧在这条 PCM 时间线上的起点为 S，瞬态位置为 `S + 256 + 4 × transprocloc`，最远可达 `S + 4,348`。预滚动起点须覆盖影响目标区间的瞬态声明和合成所需的前段 PCM。若起点处缺少所需 PCM，解码器可能返回 `OOA_UNSUPPORTED`。若直接跳过声明，后续单元仍可正常解码，但输出可能与连续播放不同。
- **渲染器**：OAMD 增益斜坡。重新开始的渲染器从静音开始（`cold_start_first_target` 为零时；为一时直接取第一个更新的目标），增益与连续渲染的不同。一个更新在上一斜坡（D + 1 个样本）已经走过 k 个样本时开始，差异保留 1 − k/(D + 1)；上一斜坡已到达目标，或 D 为零时，差异消失。宿主从所渲染帧的 `frame_update` 读出 `activation` 为 `OOA_INITIAL`（渲染器的第一帧）与 `OOA_UPDATE` 的 `begin_sample`、`end_sample`，即可算出保留的比例。
- **OAMD 元数据**：更新可以沿用前一更新的属性（增益、优先级、zone、size、screen、snap、位置与 divergence 等，原生视图中的来源为 `OOA_PREVIOUS_UPDATE`）。reset 与配置边界都清空元数据历史，此后沿用的属性没有前驱：帧来源带 `OOA_ISSUE_MISSING_PREDECESSOR`，属性来源为 `OOA_MISSING_PREDECESSOR`，渲染器用到这样的属性时以 `OOA_UNSUPPORTED` 拒绝该帧，诊断的 `property_origin` 指出缺少前驱。这一状态不随滤波收敛或斜坡完成而恢复，斜坡为零的更新、访问单元边界都不能使其恢复；只有重新编码这些属性的更新才是恢复点，此后沿用的属性取新值。

要使目标区间与连续播放逐样本一致，解码信号须已恢复，增益斜坡造成的差异须已消失，目标之后沿用的每个属性也须在预滚动期间重新编码。若目标帧之前仍出现 `OOA_ISSUE_MISSING_PREDECESSOR`，应从更早的元数据恢复点重放。这个标志只反映元数据前驱，无法判断是否跳过了瞬态声明。难以确定恢复点时，可从流首重放。

[原生瞬态回归](../tests/eac3_transient_tests.cpp)使用 4 个 AU，每个 AU 包含 6 个单块同步帧。第 0 个 AU 的最后一个同步帧从样本 1,280 开始，声明 `transprocloc = 1023`、`transproclen = 240`。瞬态位于样本 5,628，落在第 3 个 AU 内。定位至这个 AU 时，预滚动 2 个 AU 的 PCM 与省略声明的对照一致，包含第 0 个 AU 的重放才与连续解码逐样本一致。

[播放宿主实测](VALIDATION.md#播放宿主)中的两份素材在每个 AU 重新编码所用属性，解码信号在重启后至多 1,471 个样本内与连续解码相同。无斜坡的自写流预滚动 1 个 AU 即逐样本一致。Dolby Encoding Engine 编码的 9.1.6 素材每个 AU 有一段 1,536 样本的斜坡，下一次更新恰在斜坡到达目标时开始，每次将差异缩小到原来的 1/1537。预滚动 1、2 个 AU 后最大差异约为 3e-4 与 2e-7，3 个 AU 后逐样本相同。各组预滚动长度仅适用于所测素材。

切换目标布局时，宿主在帧边界销毁原渲染器，为新布局新建渲染器。宿主可以保留最近几帧（`frame_retain`），先依次送入新渲染器并丢弃其输出，再送入切换帧。差异规则同上：在上述 9.1.6 素材上，不送入旧帧时最大差异约为 0.26，送入 1、2 帧后约为 1.7e-4、1.2e-7，送入 3 帧后逐样本相同。

配置边界（例如 JOC 序列重启）同样清空滤波与元数据历史。旧配置的滤波尾部先以旧 epoch 交付，宿主照常渲染；随后以新 epoch 确认新配置（重复当前 epoch 返回 `OOA_INVALID_ARGUMENT`，配置保持待确认），新配置的帧带新 epoch，渲染器须以新 epoch `renderer_reset` 或新建，否则按 epoch 不符拒绝。保留帧属于旧配置，不能送入新渲染器，边界之后切换目标时只能送入新配置的帧。宿主只导出每帧的 codec 有效区间：旧配置尾部的有效部分止于边界，新配置的有效样本从边界开始，二者不重叠。测量与最小宿主见[验证记录](VALIDATION.md#播放宿主)。

ABI 1.3 在原函数表末尾追加 IAMF/OAR 入口，ABI 1.4 继续追加 ADM 入口，并在 `ooa_update_view` 末尾追加分数采样端点，ABI 1.5 追加 IAMF 描述符目录与 MP4 入口，ABI 1.6 在 `renderer_add_head_pose` 后追加四个渲染计划函数，ABI 1.7 追加 TrueHD 工作线程入口，ABI 1.8 在 `truehd_diagnostic` 之后追加 DTS 读取器，ABI 1.9 在元素描述和视图尾部追加增益平滑系数。ABI 1.10 在 `dts_frame_info` 后追加 `dts_clone` 和 `renderer_clone`。ABI 1.11 在 `ooa_dts_config` 与 `ooa_dts_info` 末尾追加选择和活动信息，沿用 1.10 函数表。ABI 1.12 在 `renderer_clone` 后追加 `dts_preroll`。ABI 1.13 增加 DTS-HD Mode 1 呈现值和查询标志，沿用 1.12 的函数表与结构布局。ABI 1.14 增加 DTS-HD Objects v1 呈现值和查询标志，在 `ooa_dts_info` 尾部追加 `hd_fold`，继续沿用 1.12 函数表。ABI 1.15 增加 DTS-HD 扩展对象源的查询与配置标志，在 `ooa_dts_info` 尾部追加 `hd_declarations` 和 `hd_position_mask`。ABI 1.16 在 `ooa_dts_info` 尾部追加 `hd_au_flags`，沿用 1.12 函数表。ABI 1.17 增加原生 DTS Core 系列的独立查询标志和四个呈现值，沿用 1.16 的结构布局。ABI 1.18 增加原生 DTS 矢量表查询和读取器快照。ABI 1.19 增加 XCh、X96 独立查询和呈现值，沿用 1.18 的布局。ABI 1.20 增加 HRA 查询和呈现，沿用 1.19 的布局。ABI 1.21 增加原生 Express 查询和呈现值，沿用 1.20 的布局。ABI 1.22 增加声道床适配标志，结构和函数表布局保持不变。ABI 1.23 在 `dts_preroll` 后追加 `dts_ace_frame_info`，在 `ooa_dts_config` 末尾追加 `ace`。ABI 1.24 在 `ace` 之后增加由标志启用的 `express_presentation`，沿用 1.23 的函数表。ABI 1.25 在原有呈现、查询和帧标志中增加独立 XLL，沿用函数表和结构布局。ABI 1.26 增加多点对象索引标志，沿用 1.25 的布局。ABI 1.27 在 `ooa_frame_info`、`ooa_frame_desc` 和 `ooa_dts_info` 尾部追加输出增益与 DTS-UHD 原码字段，函数表保持不变。ABI 1.28 追加 DTS-UHD 节目序号和帧目录，沿用原函数表。ABI 1.29 添加新点登记选项、录音棚参考信息和逐元素的平滑重置字段，函数表保持不变。ABI 1.30 追加声场能力查询与 `ooa_dts_info.uhd_default_representation`，复用已有 HOA 元素。ABI 1.31 在 DTS 帧信息中增加默认声道掩码，在元素描述和视图中追加布局混音。ABI 1.32 增加矩阵平滑能力查询，ABI 1.33 支持物理点对象矩阵，两版沿用 1.31 的结构和函数表。ABI 1.34 在元素描述和视图末尾追加空间控制，ABI 1.35 继续追加物理点几何，ABI 1.36 在 DTS 配置及信息末尾追加数组，ABI 1.37 在 DTS 帧信息中增加静态响度和动态范围参数，ABI 1.38 在渲染配置与结果末尾追加电平策略和报告，ABI 1.39 扩展 DTS 帧信息中的 XLL 缓冲状态。ABI 1.40 增加 Express 内嵌立体声呈现值。ABI 1.41 为 Core 增加两种呈现值，并在 DTS 帧信息末尾追加对齐样本数。ABI 1.42 追加 ExSS 节目选择和逐帧资产编号。ABI 1.43 引入 ExSS 多资产呈现和参与混音的资产掩码。ABI 1.44 增加 ExSS 混音前压缩配置和系数来源。ABI 1.45 追加 ExSS 混音的逐资产 XLL 状态。ABI 1.46 增加内嵌 Core 分片计数。ABI 1.47 支持跨 AU 的 XLL 残差、XXCH 和混音。ABI 1.48 支持分片空间呈现和跨子流节目。ABI 1.49 增加异频混音配置标志及滤波前瞻字段。ABI 1.50 在 `dts_ace_frame_info` 后追加九个 S-ADM 入口。ABI 1.51 扩展 ADM 文件元数据视图。ABI 1.52 追加文件传输映射枚举、选择和快照字段。ABI 1.53 追加多接口文件和逐帧读取，并在逐帧配置与绑定视图尾部增加接口字段。ABI 1.54 追加矩阵系数查询以及 HOA 帧和渲染器距离。ABI 1.55 追加矩阵块查询和时序、延迟字段。ABI 1.56 扩展矩阵来源视图和声像选项，沿用原函数表。ABI 1.57 在表尾追加编码总线、总线输入和总线块三个查询。ABI 1.58 扩展读取配置，沿用原表。ABI 1.59 在矩阵项视图尾部追加余角。ABI 1.60 在表尾追加四个直播缓冲入口。ABI 1.61 在表尾追加六个 AC-4 读取入口。ABI 1.62 增加 AC-4 多声道能力查询和创建标志，沿用 1.61 的结构与函数表。ABI 1.63 追加六个 MPEG-H 读取入口、AC-4 模式 5 至 10 的能力查询与创建标志，并在 AC-4 输出块尾部增加声道模式。ABI 1.64 在 AC-4 块尾部追加绑定更新，增加直接对象、OAMD 和 MPEG-H 相依帧能力查询。ABI 1.65 追加 MPEG-H 短窗、A-JOC 下混与对象能力查询及两个互斥的创建标志。ABI 1.66 增加 A-JOC 干湿声、MPEG-H KBD 与 TNS 查询、干湿声创建标志和 LFE 在前的模式值，沿用 1.65 的结构与函数表。ABI 1.67 为 ACE 增加矩阵查询与输入行序选项，结构布局保持不变。ABI 1.68 追加 A-JOC 多帧率查询和创建标志。ABI 1.69 增加 MPEG-H 独立选窗能力查询。ABI 1.70 在 `ooa_mpegh_block` 尾部追加布局、扬声器索引和角色。ABI 1.71 继续追加对象数、更新数和更新指针。ABI 1.72 增加自适应 A-JOC 能力查询和创建标志，沿用现有结构。ABI 1.73 增加自适应 Core 能力与轨序选项。ABI 1.74 追加对象扩散能力和块尾的扩散视图。ABI 1.75 增加直接对象 QMF 能力和创建标志。ABI 1.76 追加一阶声场与声道元素长度查询，在 MPEG-H 输出块尾部增加阶数和归一化。ABI 1.77 在函数表尾部追加交互查询与选择。ABI 1.78 扩展配置、交互视图和选择结构。ABI 1.79 增加 AC-4 扩展精度查询。ABI 1.80 追加分区数组与目标增益计算入口。ABI 1.81 在 DTS 配置末尾追加 ACE 声道掩码。ABI 1.82 增加 MPEG-H 高阶声场选项、AC-4 发散数组和增益入口。ABI 1.83 增加三项码流工具能力，沿用 1.82 的函数表及结构体。ABI 1.84 至 1.86 增加 AC-4 分片时钟、节目选择和多节目回放。ABI 1.87 至 1.89 沿用回放函数表，1.90 追加 `ac4_width_gains` 与 AC-4 输出块的 `object_widths`，1.91 追加 `ac4_anchor_gains` 和 `object_anchors`。1.92 追加具名目标，1.93 追加原生 ISF 算法 ID 5，1.94 扩展 ExSS 异频混音，1.95 允许部分 ACE 声道提示，1.96 增加 XLL 的倍频参考查询，1.97 增加场景双耳头姿快照，1.98 在 ACE 输出视图末尾追加频谱配置。1.99 在函数表尾追加 `dts_uhd_find_sync`，1.100 追加 `dts_uhd_recover_sync`。1.101 增加 DTS 原生自动呈现和能力查询，结构体与函数表布局保持不变。1.102 增加 AC-4 直接对象 LFE 的能力与创建标志，同样沿用 1.101 的函数表及结构体。1.103 增加同组多子流直接对象的能力查询，函数表和结构体不变。1.104 在表末追加 TrueHD 分段供给。1.105 增加本地 MPEG-H 频域预测系数表的能力查询，函数表和结构体不变。1.106 在函数表尾追加 `truehd_add_head_pose`。1.107 在 `ooa_truehd_config` 尾部追加 `speakers`，函数表大小沿用 1.106。ABI 1.108 为 `ooa_mpegh_config` 追加声床下混目标。ABI 1.109 为 `ooa_ac4_block` 追加 `slots`，为函数表追加 `ac4_slot_gains`。ABI 1.110 增加源信号标志 `OOA_TRUEHD_FOURTH_96K`，1.111 增加 TrueHD 扬声器速率与外层时钟标志，以及 MPEG-H 22.2 声床选项，结构和函数表大小沿用 1.109。ABI 1.112 在 `ooa_ac4_block` 末尾追加分布床标志，增加 MPEG-H OAM 复用子查询，保持原函数表。ABI 1.113 的两项 MPEG-H 查询沿用原结构。ABI 1.114 为 `ooa_truehd_block` 追加源时钟字段，沿用原函数表。ABI 1.115 增加 AC-4 直接声床双低频与 MPEG-H 动态优先级子查询，结构和函数表保持原大小。ABI 1.116 增加 JOC 移相输入采样率查询和相位模型枚举值。ABI 1.117 追加 S-ADM 交互设置入口、对象参数视图、HOA 分量增益及 MPEG-H 多对象组查询。ABI 1.118 在 MPEG-H 输出块上追加逐对象扩散掩码。ABI 1.119 追加 OAR 扬声器目标切换入口。ABI 1.120 追加 MPEG-H 被动下混均衡标志。ABI 1.121 增加带优先级的三轴扩散查询。ABI 1.122 在 DTS 帧和定位结果末尾追加帧时钟，并增加 MPEG-H 固定扩散刷新查询。ABI 1.123 增加 MPEG-H 分段时间选项与 AC-4 前后坐标变换查询。ABI 1.124 增加 MPEG-H 主动下混与 AC-4 对象衰减查询。ABI 1.125 扩展 AC-4 配置，增加 MPEG-H 预卷对象和 JOC 半采样率移相查询。ABI 1.126 增加 MPEG-H Baseline 频域子集查询。ABI 1.127 增加多组下混和吸附位置衰减查询。ABI 1.128 增加 DTS Express 低频位宽标志和 MPEG-H 可变 HOA 末片时钟查询。ABI 1.129 在 AC-4 配置尾部增加播放屏幕，在 MPEG-H 块尾部增加声床分组掩码。ABI 1.130 在现有标志字段中增加 IAMF 耳机选层、AC-4 分层前后平衡和 MPEG-H 交互下混。ABI 1.1 至 1.129 的宿主继续以自身表和视图容量协商，库只写入完整字段，并报告当前次版本与完整结构大小。

## 原生信息和能力

接口逐项提供信号、元素、定时更新、原始 payload、来源、控制、问题及增益记录。原生属性与有效端点同时可读，包括属性来源、粗位置、差分操作数、精细调整、zone、screen、size、snap、divergence 与其候选时间前驱。检查意图可返回尚未完成信号绑定的原生信息，字段中的 known / origin 描述其可用程度。

检查意图成功解析 JOC 时，`frame_gain` 提供一条 `OOA_GAIN_CLIP` 记录，包含原始 `raw_x/raw_y` 和所选 `policy`，独立 JOC 载荷也可查询。检查记录的 `applied` 与 `ramp_known` 均为零。重构记录通过这两个标志标明实际应用的目标增益和斜坡。

原生渲染能力查询报告当前构建是否提供所选 profile。`OOA_COMPLETE_SCENE` 成功表示该帧所需的信号与绑定完整。`renderer_process` 成功表示该帧已按所选 profile 的规则渲染到目标布局，结果中带有实际执行的算法标识。超出该算法准入范围的输入或控制组合由 renderer 诊断。默认的 `native_room_s420_s448_v2` 采用固定床路由和中性 ISF 矩阵，床与 ISF 的原始 trim 可读，发送系数按 v2 的兼容规则保持原值。宿主可显式选择 `ooa_room_v1` 以执行其支持的床和 ISF 控制。[原生渲染规则](rendering-oamd.md)

`ooa_frame_info.eac3_extension_type_a` 描述所属音频组中已选 E-AC-3 同步帧的 type-A 标记。读取前，宿主同时核对 `source_known` 与 `written_size` 是否覆盖该成员；旧结构前缀及合成帧的此项信息为未知。已知字段为零表示该组未声明标记，为一表示至少一个已选同步帧声明标记；滤波尾部沿用所属源组的值。JOC 解析、对象绑定和完整渲染能力仍由各自结果确定。

## 原生双耳输出

48 kHz 的 JOC 节目可在工作线程渲染成两路耳机 PCM。先查询 `OOA_CAP_OAMD_BINAURAL` 和 `OOA_CAP_JOC`，用 `OOA_COMPLETE_SCENE` 取得已绑定的帧。创建时设置 `ooa_render_config.profile = OOA_OAMD_PROFILE`、`layout = OOA_BINAURAL`，保留帧的采样率和 epoch。原生算法、目标屏幕和冷启动策略适用于内部 7.1.4 布局，ADM 屏幕与去相关字段保持零值。

原生渲染器执行床路由、运动轨迹和 ISF 发送。选择 7.1.4 可使用标准 `704` 矩阵，ISF 仍需相应矩阵数据及算法支持。12 路 PCM 按扬声器身份送到 liboar 对应的虚拟位置，LFE 走独立输入，输出顺序为左耳、右耳。`renderer_speaker` 对两个耳机通道返回 `OOA_UNSUPPORTED`。渲染结果保留实际的原生算法 ID。

双耳滤波采用与场景路径相同的块长、姿态和滤波器接口。先完整提交解码器的有效帧与尾帧，再排空双耳滤波器。输入的 `codec_valid` 外侧在滤波前静音。第 i 个输出样本映射到 `start_sample + i - delay_samples`，其中延迟为块长减一，默认 255。JOC 解码延迟已计入输入时钟。导出时按映射后的时间与所需源区间求交，保留下一块或排空时才到达的样本。渲染示例见 [CLI](#cli)。

## 工作线程准备与回调执行

`OOA_CAP_OAMD_PREPARE` 表示原生扬声器支持以下分工。该能力与 `OOA_CAP_REALTIME` 分开，后者保持 false。场景、IAMF/OAR 和耳机渲染走同步工作线程路径。

1. 工作线程用 `render_plan_create` 为每个在途帧建立一个可复用的计划槽。调用 `renderer_prepare` 时传入 renderer、完整绑定帧和空闲槽。成功后渲染器时钟推进一帧。结果含源时钟、有效区间、epoch、原生算法和所需样本数，已写入样本数为零。
2. 计划独立持有所需输入，宿主可释放源帧。工作线程可继续准备其他槽。重置或销毁渲染器后原计划仍然有效，宿主按 epoch 丢弃过期计划。重新准备会替换旧输入，失败后该槽为空。
3. 消费线程调用 `render_plan_execute` 输出整帧平面或交错 PCM。只有这一步适用于回调。执行可重复，短缓冲返回 `OOA_BUFFER_TOO_SMALL` 和所需长度，重试时直接执行同一计划。数值溢出后丢弃整块。输出缓冲和每个计划的使用由宿主串行调度。设备周期与帧长不同时由宿主预留跨周期的输出缓冲。
4. 工作线程接回空闲槽，重新准备或调用 `render_plan_destroy`。计划的释放、诊断和队列管理留在回调之外。参见 [C11 播放宿主](../tests/player_host.c)和[跨线程测试](../tests/oamd_plan_c_api_tests.cpp)。

## 原生 profile 选择

ABI 1.5 在 `ooa_render_config` 末尾为场景 profile 追加去相关与实际屏幕。`decorrelation` 为 1 时按 BS.2127 去相关 ADM diffuse：`ooa_render_result.delay_samples` 为 255，所有输出随之延迟；处理过帧之后 `renderer_drain` 返回 `OOA_NEED_OUTPUT` 并给出 511 的 `required_frames`，`renderer_drain_audio` 交付这段尾部（`filter_tail` 为 1，起点为最后一帧的结束样本），之后返回 `OOA_END`。未开启时带 diffuse 的对象返回 `OOA_UNSUPPORTED`；去相关需要具名目标布局。实际屏幕：`adm_screen_mode` 为 `OOA_ADM_SCREEN_DEFAULT`（BS.2076 默认屏幕，也是较短结构的含义）、`OOA_ADM_SCREEN_GIVEN`（使用 `adm_screen` 指向的 `ooa_adm_screen`）或 `OOA_ADM_SCREEN_NONE`（screenRef 与 screenEdgeLock 不改变位置），边界无法确定的屏幕返回 `OOA_INVALID_ARGUMENT`。处理规则见 [ADM/BW64 合同](formats/adm-bw64.md#屏幕)。

双耳输出沿用源帧的 `codec_valid`。无效输入在进入滤波器前静音；输出端需拼接各完整块和尾音，再按延迟与目标时段裁剪。去相关时的 255 个样本是直达声补偿，扩散声可提前响应。

场景 profile 的 `layout` 为 `OOA_BINAURAL` 时输出左、右耳两路（ABI 1.5，先查询 `OOA_CAP_SCENE_BINAURAL`；同时编入 libear 与 liboar 的库支持）。`sample_rate` 须为 48000，其他采样率返回 `OOA_UNSUPPORTED`。`binaural_block_samples` 是双耳滤波的块长，32–16384，0 与较短的结构取 256，其他值以及用于其他布局时返回 `OOA_INVALID_ARGUMENT`。帧长不受块长限制；输出固定晚块长减一个样本，计入 `delay_samples`。处理过帧之后 `renderer_drain` 返回 `OOA_NEED_OUTPUT` 与尾部长度（滤波器长度减一，缺省为 8191，加上块长减一，去相关时再加 511），由 `renderer_drain_audio` 交付。屏幕与去相关的设置同样有效。`renderer_speaker` 对两耳返回 `OOA_UNSUPPORTED`。渲染方法见[双耳输出](rendering.md#双耳输出)。IAMF profile 的帧使用 `oar_create`。

双耳滤波器按名称选择（ABI 1.5）。`binaural_filters(index, &view)` 从 0 起列出库中的各套数据：名称、说明、来源提交、SHA-256、采样率、长度、最高阶与对应的 IAMF 代码，`count` 为总数；没有 liboar 的库返回 `OOA_UNSUPPORTED`。`ooa_render_config.binaural_filters` 为 NULL 时场景和原生双耳渲染器使用 `oar-ambient`，`ooa_oar_config.binaural_filters` 为 NULL 时每个 IAMF 元素使用码流给出的配置，给出名称时全部改用该套。未知名称或用于扬声器目标时返回 `OOA_INVALID_ARGUMENT`。场景和原生双耳渲染器可在两帧之间调用 `renderer_set_binaural_filters` 换用另一套：之后的帧经过新的一套，之前的声音在原来的一套中衰减完，`renderer_drain` 报告的尾部包含两者；选择在 reset 之后保留。数据的来源与映射见[双耳数据](formats/iamf-oar.md#双耳数据)。

头部姿态（ABI 1.5）：`renderer_add_head_pose(renderer, &pose)` 向双耳渲染器（场景、原生 OAMD 或 `oar_create` 创建的）加入一个 `ooa_head_pose`：`sample` 为帧时钟上的样本，`w`、`x`、`y`、`z` 为头部坐标到场景坐标的单位四元数。宿主读取传感器，按时间顺序在送入相应的帧之前给出姿态：实时宿主可在每帧之前以该帧末尾的样本给出预测姿态，离线渲染可一次给出整条轨迹。相邻姿态之间匀速转动，最后一个之后保持。四元数长度不为 1、时间早于上一个姿态或保留字段非零时返回 `OOA_INVALID_ARGUMENT`，扬声器渲染器返回 `OOA_UNSUPPORTED`，`renderer_reset` 丢弃全部姿态。坐标、插值与更新粒度见[头部姿态](rendering.md#头部姿态)。

`ooa_render_config` 尾部的 `native_profile_known` 和 `native_profile` 选择原生算法。known 为零或使用 1.0 的结构前缀时采用 S420/S448 v2（ID 1）；显式 ID 2 选择 OOA room v1，ID 3 选择 [OOA ISF reference v1](rendering-isf-reference.md)，ID 4（ABI 1.5）选择其 [9.1.6 近似](rendering-isf-reference.md#916-近似算法-id-4)：9.1.6 的 ISF 矩阵由 7.1.4 矩阵近似得到，其他目标与 ID 3 相同。ID 5（ABI 1.93）选择[有符号重叠算法](rendering-isf-reference.md#有符号重叠算法-id-5)。`ooa_render_result` 的对应字段报告实际实例。scene renderer 接收通用场景参数，原生选择用于 OAMD renderer。

能力查询以 `OOA_CAP_OAMD_RENDER` 和相同选择字段核对支持。known 为真时，返回的 supported 描述请求的 ID；历史 ID 0 及未知 ID 返回不支持。算法支持、输入语义准入和具体目标渲染分别检查。1.0 的函数表及输出结构前缀继续工作；需要显式选择的宿主请求 ABI 1.1。LP64 的旧配置尾部填充保留为兼容空间。

## CLI

```sh
ooa capabilities
ooa tracks input.mkv
ooa programmes input.mkv --stream 2
ooa inspect input.ec3 --output report.jsonl
ooa decode input.ec3 --base --output base.wav
ooa decode input.ec3 --scene --output signals.wav
ooa render input.ec3 --target 5.1.4 --native-profile ooa-room-v1 --output rendered.wav
ooa render input.mkv --stream 2 --programme 1 --target 5.1.4 --native-profile ooa-room-v1 --output selected.wav
ooa render input.ec3 --target 7.1.4 --native-profile ooa-isf-reference-v1 --output isf.wav
ooa render input.ec3 --target binaural --native-profile ooa-room-v1 --binaural-filters oar-direct --output ears.wav
```

`ooa capabilities --library-path` 额外输出 `library_path`，记录能力查询函数所在动态库的加载路径。默认报告保持原字段。

CLI 的原生扬声器预设为 `2.0`、`5.1`、`5.1.2`、`5.1.2-top-front`、`5.1.4`、`5.1.6`、`7.1`、`7.1.2`、`7.1.4`、`7.1.6`、`9.1`、`9.1.2`、`9.1.4` 和 `9.1.6`。双顶布局默认采用顶侧对，`5.1.2-top-front` 采用顶前对。`7.1.4` 输出 12 路，顺序为 L、R、C、LFE、侧环绕对、后环绕对、顶前对、顶后对，侧对排在后对之前。`9.1.6` 输出 16 路，顺序同 `OOA_9_1_6`。以上 12、14 和 16 路布局的 `wave_mask` 为 0。查看 JSONL 的 `segment` 记录确认顺序。JOC、ADM 和 DTS 使用 `speakers`，TrueHD 使用 `channel_order`。自定义布局见[极坐标输出](rendering-oamd.md#极坐标输出)。`render --base` 显式请求基础声道呈现。完整 CLI 原生读取 AC-3/E-AC-3 裸流、MOV/MP4、Matroska 和 WAVE。各格式的输入范围见[支持矩阵](SUPPORT.md#载体与节目)。

`--native-profile` 接受 `s420-s448-v2`（ID 1，默认）、`ooa-room-v1`（ID 2）、`ooa-isf-reference-v1`（ID 3）、`ooa-isf-916-approx-v1`（ID 4）、`ooa-isf-overlap-v1`（ID 5）和 `ooa-polar-v1`（ID 6）。`capabilities` 的 `native_render_profiles` 逐个查询这些 ID，只列出 C 接口报告支持的项。

`ooa capabilities` 输出一行 JSON。所加载库的版本由 `abi_major`、`abi_minor` 与 `library_version` 给出。`features` 按[公开头文件](../include/ooa/ooa.h)的能力枚举顺序报告各模块是否可用。ABI 1.99 新增的 `dts_uhd_sync` 与 ACE 解码能力可分别查询。CLI 请求的最低 ABI 为 1.5，旧库对未知特性返回 `OOA_UNSUPPORTED` 时该项记为 `false`。`native_render_profile` 为缺省原生算法，`iamf` 说明 CLI 读取 IAMF 文件的编码、采样率与目标（CLI 未编入 IAMF 时为 `null`），`binaural_filters` 列出各套命名双耳滤波器的来源、摘要、采样率、长度与阶（库中没有 liboar 时为 `null`）。

48 kHz E-AC-3/JOC 的 `--target binaural` 需要 `joc` 和 `oamd_binaural`。所选 `--native-profile` 先把完整场景渲染到 7.1.4，再按声道身份送入 liboar 双耳滤波器。`--binaural-filters NAME` 选择滤波器，缺省为 `oar-ambient`。`segment` 记录 `render_profile=oamd`、`virtual_layout=7.1.4`、`binaural_filters` 和 `wave_mask=0`。两路输出依次为 `left_ear`、`right_ear`，两者的 `role` 均为 `null`。

双耳渲染按 256 样本分块。CLI 补偿 255 个样本的渲染延迟（`segment.delay_samples` 和 `delay_compensated=true`），WAVE 与同一输入的原生扬声器输出等长。裸流保留解码器的前导和尾部时长，容器取 `codec_valid` 与包裁剪区间的交集。`frame.render` 保留 C 接口返回的帧时钟与有效区间。每块 PCM 的首样本对应源时钟上的 `start_sample - delay_samples`，所以 `written` 可包含上一帧的样本。每次配置结束时，`tail.samples` 记录渲染器实际排空的长度，`tail.written` 只列出补齐导出范围所需的切片。

Full 和 Read 的 `ooa tracks INPUT` 按容器轨道顺序输出 JSONL 目录。Core 的[精简命令](SDK_BUILD.md#原生文件读取)仅列音轨，使用独立的字段集合。下列字段针对完整文件 CLI。

每行的 `stream` 是容器中从零开始的实际流索引，其他字段包括 `media_type`、`codec`、`codec_supported`、`sample_rate`、`channels`、`title`、`language` 和 `default`。原生目录中的 `codec_supported` 与 `default` 为布尔值。MOV/MP4 的 `default` 取自轨道启用标志。Matroska 缺省 `FlagDefault` 时取 `true`，语言优先取 `LanguageBCP47`，其次取 `Language`，两者缺省时为 `eng`。未确定的语言 `und`、无效文本或其他缺失属性为 `null`。采样率和声道数仅用于音频流。AC-3/E-AC-3 的 `codec_supported` 表示编码种类受支持，完整 JOC 场景和目标渲染能力由后续处理判断。DTS-UHD 和 DTS-HD 轨试解首个访问单元时报告 `probe=first_access_unit`。[ACE 音轨](formats/dts-uhd.md#文件检查和渲染)在这次试解中排空首包，`scene_bound` 另行标明声道绑定结果。原生 HD 对象、带 Core 的 MA 主床或独立 XLL 有起始等待时试解到首个实际 XLL 输出帧并报告 `probe=first_lossless_access_unit`。DTS-HD 的 `dts_profile_option` 给出可传给 `inspect` 或 `render` 的读取选项。`channels` 对 MA 主床、固定高度、独立 XLL、HRA 与 Express 表示解码声道数，对 HD 对象表示兼容声道床的声道数。MOV 和 MP4 的 DTS 轨缺少可核对的资产声明和解码结果时，`channels` 为 `null`。

带 Core 的 MA、固定高度轨或 ExSS 混音节目若返回 `dts_start_option`，从首个无损帧导出时须一并提供此选项。等待段已由容器剪辑完全裁去时自动预卷。实际预卷的 AU 数与样本数见 [XLL 起播规则](formats/dts.md#从首个无损帧起播)。

[Core 轨道](formats/dts.md#core-文件选轨和跳转)按实际码流区分普通声道、内嵌 XCh 与 X96。双单声道的 `dts_mono_options` 列出两个独立选项，`channels` 表示每个选项的输出声道数。解码终止帧时，`inspect` 报告 `core_padding_samples`。

DTS-HD 和 Express 多节目或多资产轨报告 `dts_presentation_required=true`，轨道的 `sample_rate` 保留容器值，`channels` 为 `null`。`dts_presentations` 按节目索引给出试解结果，成功时列出逻辑资产 ID、采样率与声道数，失败时给出诊断。延迟 XLL 会探测到首个无损帧。至少一个节目试解成功时，该轨的 `codec_supported` 为 `true`。从节目条目读取 `dts_profile_option` 或 `dts_mono_options`，配合 `--stream N --presentation P` 指定轨道和节目。

Express 的轨道或节目条目在首个 AU 可独立解出内嵌混音时给出 `dts_embedded_stereo_option`。同一资产两种输出都可用时，`dts_profile_option` 优先推荐原声道床。仅混音可用时，该条目推荐 `--dts-native-express-stereo` 并报告两个声道。

`inspect`、`decode`、`render` 使用 `--stream N` 选择上述索引。只有一条受支持音频流时可省略，多条候选时需明确指定。显式选择不存在的流、非音频流或不支持的编码会报错。语言、标题和 default 标记供选择参考，未指定时沿用唯一候选规则。

### MOV 和 MP4 时间处理

AC-3 / E-AC-3 的输入记录以 PCM 样本数报告 `initial_padding`，优先取 `iTunSMPB` 换算值。该值为零且只有一段媒体编辑时，使用实际前导裁剪量。`initial_padding` 供诊断使用，导出时由[编辑列表和媒体时钟](../src/cli/eac3_timeline.hpp)确定可听范围。

单段媒体编辑将包的 PTS 和 DTS 减去媒体起点。连续裁剪时，`skip_samples` 和 `discard_padding` 报告每个包的首尾裁剪样本数。多段重放或空编辑按[输出时间线](../src/container/pcm_edits.hpp)放置 PCM，保留多段编辑的原始编码时间。每个实际写出的切片由 `written` 记录源位置、输出位置和样本数，`segment_end.silence_samples` 汇总空白。此类输出要求解码配置保持一致，采样率须与音轨声明相符。

### Matroska 时间处理

[原生 Matroska 读取器](../src/container/matroska_audio.cpp)解析轨道与 Block，为每个 lace 记录文件范围，保留轨道的 `CodecDelay` 和每个 Block 的有符号 `DiscardPadding` 纳秒值。支持未知长度的 Segment 和 Cluster，以及固定长度、Xiph、EBML 三种 lacing。读取器拒绝重复的轨道编号、单值轨道字段、`TimestampScale`、Cluster 的 `Timestamp` 及同一 BlockGroup 中重复的 `Block`、`BlockDuration` 或 `DiscardPadding`。

AC-3 / E-AC-3 的[包时间报告](../src/cli/matroska_timing.hpp)沿用 Segment 时基。首包 PTS 扣除换算到最近时钟刻度的 `CodecDelay`。有 `BlockDuration` 时按整块时长计算各 lace 的累计边界，否则按 `DefaultDuration` 乘 lace 数后向下取整到时钟刻度。缺少可用时长时，仅首个 lace 带 PTS。Matroska 包的 `dts` 为 `null`。

输入记录的 `initial_padding` 用轨道声明采样率换算 `CodecDelay`。实际裁剪按主同步帧的采样率换算到最近的 PCM 样本。负 `DiscardPadding` 裁去块首，正值裁去块尾。裁剪可跨多个 lace 或覆盖整块。携带非零裁剪的 Block 需收齐所有 lace，每个 lace 恢复剥离的前缀后，合计上限为 64 MiB。裁剪超过整块样本数、没有主帧或跨越采样率变化时返回错误。

`CodecDelay` 与 Block 裁剪各自沿源样本时钟推进，输出取两者可见区间的交集。两项同属首部时取较晚的起点。包记录中的 `skip_samples`、`discard_padding` 按包报告实际裁剪量。所有压缩数据仍送入解码器，以保留滤波历史。

### E-AC-3 节目和访问单元

`inspect`、`decode`、`check`、`render` 使用 `--programme N` 选择音轨内的 E-AC-3 独立节目，范围为 `0…7`，默认 `0`。`--stream` 选择容器音轨。两项可同时指定，例如 `--stream 2 --programme 1` 表示第三条容器流中的独立节目 ID 1。`tracks` 目录列出容器流，`programmes` 列出一条音轨首个完整 AU 中的节目，解码时由每个完整 AU 确认所选节目的存在性。

`ooa programmes INPUT [--stream N]` 读取所选音轨的首个完整 AU，每个观察到的独立节目输出一行 JSONL：`stream` 为容器流索引；`programme` 为原生独立节目 ID，可直接传给 `--programme`；`stream_type` 为 `independent`、`ac3_core` 或 `converted_from_ac3`；`dependents` 为该节目在此 AU 中的 dependent 子流数；`sample_rate` 为同步帧声明的采样率；`observation` 固定为 `first_access_unit`；`time_groups` 与 `syncframes` 给出该 AU 的主时间组数与同步帧数。流选择、容器范围和错误语义与 `inspect` 相同。裸流、Matroska 与 WAVE 按解码会话的字节流规则组装首个 AU，MOV/MP4 以首个 sample 为 AU；随后按载体解析检查子流顺序、各时间组的配置一致性与六块时长。

目录只描述首个完整 AU，后续 AU 的节目集合可能不同。它不解码音频，节目的基础解码、JOC、绑定与渲染资格由对应命令判断。基础声道数和最终合并布局取决于 dependent 的 channel map 与解码合并，目录不报告。首个 AU 不完整、子流顺序错误或配置不一致时，stderr 输出一行 `{"type":"diagnostic","operation":"programmes","stage":"framing","error":…,"elementary_offset":…}`，退出码为 1。

输入 JSONL 的 `programme` 记录请求的原生 ID，配置和帧记录保留实际节目身份。所选节目缺席时返回解码诊断；文件输出沿用事务暂存，失败时保留既有目标文件。C API 宿主使用对应的 `presentation_source_id`。

音频输出配有 `FILE.wav.jsonl`，记录输入包、原生与有效属性、信号和扬声器身份、配置、源时间与实际导出切片。配置记录在确认成功后写入，epoch 与该配置的帧一致。允许配置变化时，下一配置产生带 config ID 的后续 WAVE。标准 WAVE mask 无法完整表达的输出通过 sidecar 保留身份与顺序。

MOV/MP4 以完整六块 AU 交付。Matroska、WAVE 适配器复用核心同步帧读取器，把主同步字所在的包映射到源样本区间，再通过 C 接口的字节流模式组装和解码。一个包可覆盖多个 AU，也可只包含一个短时间组或同步帧的续片。包记录保留 ES 起点、样本范围和文件位置；WAVE 的文件位置指向负载首字节，Matroska 的文件位置指向所在 Block 的轨道号首字节。包的时间戳用于包内首个主时间组，独立标时的短组保留原时标和跳变。

裸流导出保留实际解码范围及滤波前后缀，作者内容终点标为未知。容器导出按可见的包时间、skip/discard 与有效范围求交，报告实际写出的源样本区间。输出先暂存，成功排空并完成文件后再写入最终路径；已有目标需显式 `--overwrite`。

### E-AC-3/JOC 逐帧渲染预检

完整文件 CLI 的 `check` 使用 ABI 1.135 的 [`query_frame_render`](#单帧渲染能力)。选择 `--target` 或 `--layout-file`，算法与双耳滤波器沿用 `render` 的选项和默认值。命令仅向标准输出写入 JSONL 报告。

```sh
ooa check input.mkv --stream 2 --programme 1 --target 5.1.4 --native-profile ooa-isf-reference-v1
ooa check input.ec3 --target 7.1.4 --prepare
ooa check input.ec3 --layout-file speakers.json
ooa check input.ec3 --target binaural --binaural-filters oar-direct
```

解码器以 `OOA_COMPLETE_SCENE` 连续处理所选节目，保留重构与绑定历史。每个解码帧（含解码器滤波尾部）都用新建的渲染器独立试算。`input.scope` 为 `cold_per_frame`。默认 `render_mode=process` 执行单帧渲染，`--prepare` 只准备扬声器计划，双耳目标在此模式下得到 `no`。预检可能与渲染同样耗时。连续渲染的跨帧状态、渲染器排空和容器裁剪后的输出需用 `render` 验证。实时播放还需宿主测量。

每条 `check` 记录以 `config`、`au` 和 `start_sample` 定位帧。`support=yes` 给出实际 `native_profile`、输出路数 `channels` 和渲染延迟 `delay_samples`。解码延迟另见 `configuration`。`no` 表示该帧与目标组合被拒绝，`unknown` 表示缺少判定所需的信息。检查 `status`、`stage`、`detail`、`element`、`slot` 与 `native_issue` 定位原因。例如 OAMD 渲染阶段的 [`detail`](../include/ooa/oamd_renderer.hpp) 为 15 表示缺少 ISF 矩阵，16 表示算法无法应用 balance。可对照[原生渲染算法](SUPPORT.md#原生渲染算法)另选目标或算法重试。

完整扫描后，`end` 汇总 `frames` 及 `yes`、`no`、`unknown` 三项计数。全部为 `yes` 时退出码为 0，其余完整扫描为 3。参数错误返回 2。输入、严格解码或查询调用失败时返回 1，诊断写入标准错误，已输出的帧仅覆盖中断前的范围。

### IAMF 原始文件

使用 `OOA_OAR_PREFIX`、`OOA_IAMF_PREFIX` 和 `OOA_KISSFFT_PREFIX` 构建的文件 CLI 支持原始 IAMF OBU 序列和 MP4 中的 IAMF 轨。原始文件以 IA 序列头 OBU 开头，识别与 `IamfReader` 共用有界分帧，最多读取首个 OBU 的 2 MB。文件在可识别的序列头内部结束时报告截断。MP4 读取 `iamf` 样本项及其 `iacb` 盒，见 [IAMF 轨道目录](#iamfoar-的-c-接口)。

`capabilities` 的 `iamf` 字段列出支持的编码（`ipcm`、`Opus`、`fLaC`、`mp4a`）、各编码采样率（`sample_rates`）与目标。未启用时该字段为 `null`，IAMF 输入报错退出。`programmes` 会列出无法解码的 presentation 及其原因，例如 AAC-LC 的 `audio_roll_distance` 不为 −1。选择这类呈现时 `render` 报告不支持。

```sh
ooa programmes input.iamf
ooa inspect input.iamf --presentation 43 --output report.jsonl
ooa render input.iamf --presentation 43 --target 7.1.4 --output rendered.wav
ooa render input.iamf --presentation 43 --target binaural --output ears.wav
```

选择语义与 E-AC-3 分开：`--stream` 是容器流（原始 IAMF 只有流 0；MP4 中是轨在 `moov` 中的序号，缺省取第一条可读的 IAMF 轨，指向非 IAMF 轨时报参数错误，指向不可读的 IAMF 轨时报告其原因），`--presentation ID` 是 IAMF 的 `mix_presentation_id`（缺省为码流中第一个 mix presentation），`--programme` 只用于 E-AC-3 独立节目，对 IAMF 输入报参数错误；`--presentation` 用于 E-AC-3 输入同样报参数错误。`decode`、`--base` 与 `--native-profile` 只适用于 E-AC-3。

- MP4 输入：`input` 行的 `format` 为 `iamf-mp4`，随后的 `container` 行记录轨 ID、时间刻度、样本数、是否分片、edit 列表、样本所属 `roll` 样本组的距离、成员样本数与归属是否为推定（`roll_distance`、`roll_samples`、`roll_implied`）、样本项数（`sample_entries`）以及 `stsd` 表首项的描述符文件偏移（`descriptor_offset`）；[每个 MP4 样本](https://aomediacodec.github.io/iamf/v2.0.0.html#iasampleformat)须交付一个完整的时间单元。保留 OBU 可以出现在首尾，音频 OBU 须有一致的裁剪信息。每个 `unit` 行的 `container` 给出对应 MP4 样本的序号、所属样本项、解码时间与时长，`consistent` 表示二者与解码出的单元一致（解码时间等于单元起点，时长等于到末尾裁剪为止的样本数，IAMF 6.2.2 节）；`inspect` 和默认 `render` 的 `end.container.timeline_mismatches` 统计绝对解码时间与相对 PCM 时钟的差异。电影模式按首个 `tfdt` 归零，逐个核对相邻解码时间和累计端点。`end.container.edit_consistent` 按首个解码时间、媒体和电影时基核对单个媒体编辑是否恰好覆盖全部连续的有效样本。分片间的时间缺口和中段预跳过均会使结果为 `false`。分片末段零长度编辑延至媒体终点。无编辑、多编辑、空编辑或缺电影时基时返回 `null`。默认输出按音频帧 OBU 裁剪，`--timeline movie` 另应用编辑列表。`source_byte_offset` 与诊断的字节偏移（包括描述符阶段的诊断与 presentation 不能渲染的原因）都换算为文件偏移。样本项改变处开始新的 IA 序列（[IAMF 6.2.2 节](https://aomediacodec.github.io/iamf/v2.0.0.html#isobmff-singletrack-basicencapsulationscheme)），CLI 为每段新建读取器，送入该样本项的描述符，样本时钟接着上一段，每段输出一行带 `sample_entry` 的 `configuration`；`programmes`、`tracks` 和所选 presentation 的检查读取首个实际样本关联的描述符，空轨读取 `stsd` 表首项。`render` 在各段沿用同一呈现 ID、采样率和输出目标。[样本项切换](formats/iamf-oar.md#样本项切换)允许元素、布局和帧长变化。前段的滤波余响叠加至后段的有效 PCM。`unit.render.overlap_samples` 记录编辑前重叠的样本数，`segment_end.exported_tail_samples` 记录最终追加的样本数。
- MP4 的 `tracks` 按 `moov` 顺序列出每条轨，`stream` 为轨的序号，另有 `track_id` 与 `diagnostic`。IAMF 轨的 `codec` 为 `iamf`，有可渲染的 mix presentation 时 `codec_supported` 为 `true`，否则 `diagnostic` 给出第一个 presentation 不能渲染的原因；不可读的 IAMF 轨（例如 `iacb` 版本 2）由 `diagnostic` 给出 MP4 层的状态、文件偏移与原因；其他轨的 `media_type` 取自 handler 类型，`codec` 为样本项类型，IAMF 路径不读取它们。`default` 标出不指定 `--stream` 时选中的轨。原始 IAMF 文件只有流 0，其行同样带 `diagnostic`。
- `programmes` 与 `tracks` 只读描述符，不解码：`programmes` 每个 mix presentation 一行（`presentation`、按语言的 `annotations`、各 sub-mix 的元素与布局、`renderable` 及不能渲染的原因），编码或布局超出本库范围的 presentation 也会列出。`renderable` 同时检查 `iamf_presentation_support()` 的读取器配置结果与 OAR 的声道输入布局。`render` 以相同原因报告失败。仅支持解码的布局仍可用 `inspect` 读取各单元的参数与绑定诊断。
- `inspect` 先输出 `input`、`sequence`（profile 与描述符字节数）、`codec_config`、`audio_element`（类型、编码、子流、声道数、可伸缩层数、每层的布局代码 `layer_layouts`、最高层布局代码与扩展布局的 `expanded_loudspeaker_layout`）、`presentation` 各行，再解码所选 presentation，输出 `configuration`（各元素的 IamfElementInfo）与每个时间单元一行 `unit`：字节偏移、起始样本、有效范围、各元素的信号 ID、mix gain 与位置子块（样本区间、块内刻度、动画与数值）、输出 mix gain 以及场景绑定结果。
- `render` 的目标为[布局表](formats/iamf-oar.md#oar-渲染器)中的 15 种扬声器布局或 `binaural`，立体声写作 `2.0`，经 [OAR 渲染器](formats/iamf-oar.md#oar-渲染器)输出 float32 WAVE。`binaural` 时 `--binaural-filters NAME` 让所有元素改用指定的一套滤波器，缺省按各元素自己的配置。可伸缩声道元素按目标的 sound_system 选层，双耳目标按各元素的耳机模式选层，见[可伸缩声道元素](formats/iamf-oar.md#可伸缩声道元素)。sidecar 的 `segment` 记录扬声器身份（耳机为 `left_ear`／`right_ear`）、`delay_samples`、`tail_samples` 与位置更新粒度，`unit` 行另含 `render` 与实际写出的切片。只导出每帧的有效区间，区间之外的输入在渲染前置零。默认导出在最后一个有效样本后保留未消耗的余响。扬声器目标的尾长为 0，单段双耳输出的尾长为滤波器长度减一。电影时间轴以编辑范围为准。
- 所选 presentation 不存在时 stderr 输出 `{"type":"diagnostic","status":"not_found",…}` 并列出码流中的 ID，编码、采样率、层数或 sub-mix 数超出范围时给出对应阶段与原因，退出码为 1；输出文件不发布。

### ADM/BW64 文件

`ooa capabilities` 以 `adm_sxml` 和 `adm_xml_gzip` 分别报告文件内串行 XML 和 gzip 支持。`inspect` 与 `render` 的 input 记录包含 `xml_carrier`、`xml_compressed` 和 `serial_documents`。SXML 的 `axml_bytes` 对应打开时的首个完整快照。四条命令均接受 `--adm-xml axml|bxml|sxml`。`adm_transports` 表示可执行 [`ooa transports FILE`](formats/adm-bw64.md#选择传输映射) 并在这四条命令中用 `--adm-transport TP_ID` 选择 SXML 映射。

带 ADM 元数据的 WAVE、RF64 与 BW64 文件（含 `axml`、`bxml`、`sxml` 或 `chna` 区块，识别只沿区块头走一遍，按 `ds64` 取 64 位长度）由 ADM 模块读取目录，再通过 [ADM C 接口](#admbw64-的-c-接口)打开具体呈现。[原生 WAVE 读取器](../src/cli/wave_input.cpp)处理普通 WAVE。`tracks` 可列出 PCM 流，`programmes` 用于 AC-3 或 E-AC-3 压缩流。ADM 输入需要 `OOA_CAP_ADM_READ`，`render` 另需 `OOA_CAP_SCENE_RENDER`，目标为 `binaural` 时另需 `OOA_CAP_SCENE_BINAURAL`。

```sh
ooa programmes input.wav
ooa tracks input.wav
ooa inspect dual.wav --adm-xml sxml
ooa inspect input.wav --programme APR_1001 --output report.jsonl
ooa render input.wav --programme APR_1001 --target 5.1 --output rendered.wav
ooa inspect input.wav --programme APR_1001 --adm-control AO_1001:gain=0.5
ooa render input.wav --programme APR_1001 --adm-control AO_1001:gain=0.5 \
    --adm-control AO_1001:azimuth=-15 --target 5.1 --output adjusted.wav
```

`--programme` 对 ADM 输入是 `audioProgrammeID`，缺省时读取器选择数值最小的节目，没有节目时读取根对象。`--stream`、`--presentation`、`decode`、`--base` 与 `--native-profile` 只适用于其他格式，对 ADM 输入报参数错误。

ABI 1.117 起，`ooa capabilities` 的 `adm_object_controls` 为 `true` 时，`inspect` 和 `render` 接受 `--adm-control audioObjectID:字段=数值`。先用 `inspect` 查看所选节目和互补对象中的 `binding.object_path`。按路径节点的 `id` 指定对象，每个对象的每个字段可设置一次。上例将对象的线性增益设为 0.5，渲染时还将方位角偏移设为 −15°。

- `gain` 为非负线性增益，`mute` 取 0 或 1。位置偏移采用对象的坐标系，极坐标使用以度为单位的 `azimuth`、`elevation` 和归一化的 `distance`，笛卡尔坐标使用 `X`、`Y`、`Z`。
- 路径节点的 `parameters` 按当前交互权限列出字段。每项包含替换对象初值并按范围裁剪后的 `value`、下限 `minimum` 和上限 `maximum`，无界端为 `null`。位置偏移仍须匹配对象块的坐标系。没有可调字段的节点省略 `parameters`。
- 静态 ADM 的每项请求须由所选呈现授权。SXML 文件的每项请求须至少在一个快照中获准，并且仅在获准的快照中生效。绑定变化时，`frame` 行用 `serial_document` 标识当前文档，并在 `object_bindings` 或矩阵的 `matrix_bindings` 中列出变更的绑定。权限不足或库版本过旧时，显式控制请求会报错退出。

容器与 ADM 文档解析成功后即可列出目录。所有呈现均不可读时，`programmes` 仍报告各呈现的诊断，`tracks` 仍列出物理 PCM 轨，绑定数组为空。容器或文档解析失败时，目录命令报错退出。

- `programmes` 每个 `audioProgramme` 一行：`id`、`name`、原始 `start`／`end`、`default`（不指定 `--programme` 时选中），以及按 `render` 与 `inspect` 的方式打开该节目的结果：`readable`、元素数、可读帧数、声明帧数，不可读时 `diagnostic` 给出阶段、状态与位置。没有节目的文件输出一行 `id` 为 `null` 的根对象呈现。
- `tracks` 每条物理 PCM 轨一行（`track` 与 CHNA 相同，从 1 开始；位深、采样率、源帧数），`bindings` 列出各可读节目绑定到该轨的元素：节目、元素与信号 ID、TrackUID、channel、content、CHNA 行（从 0 开始）、pack 实例与槽、对象路径（含同一引用的出现序号）与 pack 路径。打不开的节目各有一行 `programme_unreadable`。静音槽不占物理轨，不出现在轨的绑定中。
- `inspect` 与 `render` 可多次使用 `--complementary AO_ID`，在各自的互补对象组中选择要呈现的对象。`inspect` 输出 `input`（profile、所选节目、采样率、声道数、位深、AXML 版本、源帧数、节目声明帧数、实际可读帧数、AXML 字节数，以及 `complementary_groups`：各组成员与实际呈现的成员）、各 `programme` 行（`selected` 标出所选节目）、所选节目每个元素的 `binding` 行（字段同上，静音槽的 TrackUID、物理轨与 CHNA 行为 `null`），再逐块输出 `frame`：信号、元素与其扬声器、`OOA_ADM_POLAR` 更新的端点与精确分数时刻（`begin_fraction`／`end_fraction` 为 `[分子, 分母]`，整数样本时刻减去该分数即原端点）、DirectSpeakers 的位置、范围、增益、频率、common pack 与原序标签。`end` 行汇总帧数与样本数。
- `render` 以 `OOA_SCENE_PROFILE` 的场景渲染器输出 float32 WAVE，样本数恰为实际可读帧数（节目声明长度短于源 PCM 时按声明长度）。含 diffuse 的节目以去相关渲染：WAVE 为可读帧的输出（整体延迟 255 个样本）加上 511 个样本的尾部，`input` 行的 `export_extent` 为 `readable_frames_then_renderer_tail`，`segment` 记录 `decorrelation`，尾部单独记为 `tail` 行。sidecar 的 `segment` 记录渲染器给出的扬声器顺序与身份、`render_profile`（`scene`）、`input_profile`（`adm_direct_polar_v1`）与所选节目，`frame` 行另含 `render` 与实际写出的切片。支持上述通用场景扬声器目标与 `binaural`。`binaural` 输出 48 kHz 节目的左、右耳两路（其他采样率报错退出），`speakers` 的名称为 `left_ear`、`right_ear`，`--binaural-filters NAME` 选择滤波器（缺省 `oar-ambient`，记录在 `segment` 的 `binaural_filters`）：WAVE 为可读帧的输出（整体延迟 255 个样本，含 diffuse 时 510）加上渲染器尾部（缺省滤波器为 8446，含 diffuse 时 8957 个样本），`export_extent` 与 `tail` 行同去相关渲染。
- 打开、读取或渲染失败时，stderr 输出 `{"type":"diagnostic","format":"adm",…}`：`stage`（`container`、`xml`、`binding`、`timeline`、`reader`）、`status_name`、字节偏移、XML 行列、CHNA 行与消息，退出码为 1，输出文件不发布。

[独立 C11 示例](../examples/README.md)通过安装后的 `OOA::ooa` 目标构建。流式解码示例读取裸流，演示部分输入接受、背压、配置确认和 EOF 排空，打印实际 PCM 统计；渲染示例创建合成场景并输出两个样本。测试中的 C11 与独立 ctypes 消费者验证函数表、实际 PCM、容量、所有权和状态转换；自动测试保持无声、无原生窗口。
