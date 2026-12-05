# IAMF v2 与 OAR：格式范围与依赖评估

核对日期：2026-11-30。本文是 [路线图 §10](../ROADMAP.md#10-新格式准入与实施优先级) 要求的格式范围记录，确定 IAMF 适配器与 OAR 渲染模块的首个交付子集、提取接点、固定依赖及其许可。实际能力以[支持矩阵](../SUPPORT.md)为准；本文所列的适配器与渲染器在相应模块合入并通过验证后才进入支持矩阵。

## 标准版本

| 规范 | 版本 | 本文使用的要点 |
| --- | --- | --- |
| [IAMF](https://aomediacodec.github.io/iamf/v2.0.0.html) | v2.0.0（AOMedia Final Deliverable，2026-08-10） | 音频元素类型为声道（0）、场景（1）、对象（2）；对象元素含 1 或 2 个对象；位置参数为极坐标（方位 9 位有符号、限幅 ±180°，仰角 8 位、±90°，距离 7 位、除以 127）或 8/16 位笛卡尔坐标；极坐标动画为 STEP 或 INTER_LINEAR；编码为 Opus、AAC-LC（`mp4a`）、FLAC、LPCM（`ipcm`，16/24/32 位，16/32/44.1/48/96 kHz，交错） |
| [OAR](https://aomedia.org/specifications/oar/1.0.0/) | v1.0.0（AOMedia Final Deliverable，2026-05-27） | 渲染声道、场景（AmbiX，即 ACN 顺序与 SN3D 归一化）与对象元素；对象使用极坐标，笛卡尔输入按 BS.2127 换算；距离 0.1…1.0 按 1.0 处理，小于 0.1 时衰减高阶球谐；双耳使用 Direct、Ambient（默认）、Reverberant 三种滤波器配置 |

IAMF 规定，具体渲染算法由 OAR 规范定义。两项规范中的方位角均以正前方为 0、向左为正。

## 解码器评估：渲染前元素信号的接点

| 项目 | libiamf v2.0.1（`63cafdd`） | iamf-tools v4.0.0（`28e5b07`） |
| --- | --- | --- |
| 语言与构建 | C11，CMake | C++，Bazel 为主；CMake 需预装 Abseil 与 Protocol Buffers |
| 公开解码接口 | [`IAMF_decoder.h`](https://github.com/AOMediaCodec/libiamf/blob/v2.0.1/code/include/IAMF_decoder.h) 交付所选 mix presentation 渲染到目标布局后的 PCM | [`iamf_decoder_interface.h`](https://github.com/AOMediaCodec/iamf-tools/blob/v4.0.0/iamf/include/iamf_tools/iamf_decoder_interface.h) 同样交付目标布局 PCM |
| 渲染器 | 内置 OAR（子模块 `a7a5cc8`） | 自带渲染实现 |
| 编码依赖 | 构建时经 ExternalProject 下载 Opus 1.4、fdk-aac 2.0.3、FLAC 1.4.2；可关闭，此时只解 LPCM | 预装的 Opus、FLAC、fdk-aac 等 |
| 许可 | BSD-3-Clause-Clear 与 AOM 专利许可 1.0；内含 Speex 重采样器（BSD）与 wav 写出器（独立许可文件） | BSD-3-Clause-Clear 与 AOM 专利许可 1.0 |
| 源码体量 | 标签完整树约 5 GB（一致性测试素材）；解码器源码 `code/` 约 1 MB | 约 170 MB |

两者的公开接口都只交付渲染后的目标布局 PCM，不能直接用作元素信号。用目标布局下混冒充元素信号、补零或简单上混伪造对象都不符合本库的准入规则。

libiamf 的 `iamf_presentation.c` 是可维护的接点。每个时间单元中，所选 mix presentation 的每个元素先完成 OBU 解析、基础解码、可伸缩声道层的重建与同步，再依次进入：

1. `iamf_presentation_priv_update_element_downmix_info`、`..._gain_offset`、`..._mix_gain` 与 `..._positions`：从参数数据库取出覆盖本帧的子块（以 `parameter_rate` 计的整数时长、动画类型、起止与控制值），转换后交给渲染器；
2. `iamf_renderer_add_element_audio_data(element->block)`：元素的 planar float PCM，附带本帧的 skip、padding 与二次 skip/padding。

这些调用之后才进入 OAR 渲染。因此适配器通过固定补丁 [`observer.patch`](../../third_party/iamf/observer.patch) 在此处登记观察回调（新增公开头 `IAMF_observer.h` 与 `IAMF_decoder_set_observer`）：激活 presentation 时报告元素表（ID、类型、声道数、采样率、帧长、输入布局、所属 sub-mix、增益与位置参数 ID），每个时间单元报告元素的渲染前 PCM、本帧交给渲染器的原始参数子块，以及 presentation 的输出 mix gain。参数数据库的查询没有副作用，补丁不改动解码、重建与渲染过程。导出以 `parameter_rate` 计的整数子块时长，而不是 libiamf 换算后的浮点时长，适配器据此计算精确的子块边界；libiamf 已把 INTER_LINEAR 子块的起点填为前一子块的终点。

iamf-tools 的内部处理链同样能够提供渲染前帧，但其构建需要 Protocol Buffers 与较大的 C++ 依赖闭包，公开解码接口也不交付元素信号；首个适配器采用 libiamf。iamf-tools 的编码器接口可作为后续生成对照素材的候选。

## 渲染器：OAR 的版本与接入

OAR 的 C 接口（[`oar.h`](https://github.com/AOMediaCodec/oar/blob/v1.0.0/include/oar.h)）直接接收元素 PCM、元素配置与元数据，渲染到扬声器布局或双耳：

- 创建参数为目标布局、每块样本数与采样率；元素按组加入（最多 2 组），声道元素给出布局，场景元素给出阶数（0…4），对象元素给出对象数（1 或 2）；
- 元数据为增益（dB；常数、逐样本或动画）、IAMF 下混模式、对象位置（极坐标或笛卡尔，常数或 STEP/LINEAR 动画）与头部朝向四元数（仅双耳）；
- 目标布局包括 stereo、5.1、5.1.2、5.1.4、7.1、7.1.2、7.1.4、3.1.2、9.1.6、10.2.9.3、7.1.5.4 及 BS.2051 系统 E/F/G，另有双耳；
- 输出端可启用响度处理与峰值限幅（规范给出 −1 dBTP 上限）。

**版本选择需要维护者确认。** OAR 标签 v1.0.0 指向 `1efd01d`；libiamf v2.0.1 的 OAR 子模块为 `a7a5cc8`，比该标签多 77 个提交，`oar.h` 新增 `oar_flush`、`oar_set_limiter_threshold` 与 `oar_get_limiter_delay`，libiamf 的后处理还使用此后才加入的 `audio_effect_peak_limiter`。因此 libiamf v2.0.1 不能编译在 OAR v1.0.0 标签上。两份 OAR 链接进同一进程时，`oar_*` 接口与 `cvector`、`chashmap` 等内部函数同名冲突。本工作线固定 `a7a5cc8` 一份 OAR，供 libiamf 与 OOA 渲染模块共用；该提交的 CMake 项目版本仍为 1.0.0，实现的规范版本为 OAR v1.0.0。另一方案是渲染模块使用标签 v1.0.0、libiamf 的 OAR 隐藏在独立共享模块内部，代价是同一进程中存在两套渲染实现。

### 坐标、增益、延迟与尾部

| 项目 | 规范或实现所述 | OOA 的处理 |
| --- | --- | --- |
| 坐标 | 方位 0° 为正前、向左为正，仰角向上为正，距离归一化到 0…1；笛卡尔按 BS.2127 换算为极坐标 | 适配器保留 IAMF 原始坐标与参数来源；渲染模块按 OAR 约定传入，不改变方位符号 |
| 增益 | 元素与组增益以 dB 给出；IAMF mix gain 与 element gain offset 为 Q7.8 dB | 原始值与实际应用的阶段分别记录，每项只应用一次 |
| 延迟 | 规范未给出数值；双耳渲染器使用分段 FFT 卷积，实现提供 `oar_get_limiter_delay` | 关闭限幅；以脉冲实测，扬声器与双耳的 `delay_samples` 均为 0，见 [OAR 渲染器](#oar-渲染器) |
| 尾部 | 规范未给出数值；双耳滤波器长度为 Direct 256、Ambient 8192、Reverberant 8192 样本（48 kHz，见 OBR 文档） | `tail_samples` 为滤波器长度减一并经实测核对；`oar_flush` 只排空限幅器，EOF 后由 `drain()` 送入静音块排空滤波器 |
| 限幅 | 可经接口关闭 | 测量与对照时关闭，并在结果中记录状态 |

### 双耳数据

OAR 的双耳渲染器（OBR）把通道和对象元素编码为三阶 Ambisonics，再与按球谐系数分解的 HRIR/BRIR 卷积。三种配置的滤波器以 WAV 字节数组形式嵌在 liboar 源码中（`binaural_filters_*.cc`，48 kHz），文件头声明 BSD-3-Clause-Clear 与 AOM 专利许可 1.0。OAR 规范 §4.2.5 只说明系数随 liboar 提供，规范与仓库都没有写明这些响应的测量来源数据集。因此本库按仓库许可使用与分发这些系数，并在文档和安装包中如实说明来源数据集未公开；耳机 profile 的验证以真实两耳响应的行为（时间差、声级差与频谱差异）为准。

## 固定依赖

| 组件 | 版本 | 来源与摘要 | 许可 |
| --- | --- | --- | --- |
| liboar | `a7a5cc8` | [third_party/oar](../../third_party/oar/README.md) | BSD-3-Clause-Clear、AOM 专利许可 1.0 |
| Abseil | 20250512.1 | 同上（OBR 依赖） | Apache-2.0 |
| PFFFT | `0aec032` | 同上（固定提交的 `git archive`） | FFTPACKv5 BSD 式许可 |
| Eigen | `3147391`，仅 MPL-2.0 部分 | 沿用 libear 的固定归档 | MPL-2.0 |
| GoogleTest | 1.17.0 | 同上，仅满足 OBR 构建声明，不进入产物 | BSD-3-Clause |
| libiamf | 2.0.1 | [third_party/iamf](../../third_party/iamf/README.md)（`code/` 目录的 `git archive`） | BSD-3-Clause-Clear、AOM 专利许可 1.0；Speex 重采样器与 wav 写出器的随附许可 |
| libopus | 1.5.2 | 同上（官方发布包，关闭 SIMD 内建函数） | BSD-3-Clause |
| FFmpeg 的 Opus 解码器 | 9.0.2 | [third_party/ffmpeg](../../third_party/ffmpeg/README.md#opus-参考解码器)，只作测试的独立参考，不进入产物 | LGPL-2.1-or-later |

libiamf 解 LPCM 与 Opus，不获取 FLAC 与 fdk-aac。fdk-aac 的许可另附专利与使用条件，接入 AAC 前需要单独的许可审查；FLAC 可按同样方式固定后加入。

## 首个交付子集

| 范围 | 首个子集 | 明确不支持（返回确定的 unsupported 诊断） |
| --- | --- | --- |
| Profile | IA 序列头的 primary/additional profile 在 libiamf 2.0.1 支持范围内（启用 Opus 后其能力串为 `iamf.005.005.ipcm;iamf.005.005.Opus`，即至 Advanced-2） | 更高或保留的 profile 值 |
| 载体 | 原始 IAMF OBU 序列，任意分块输入；ISO 基础媒体文件中的 IAMF 轨（普通与分片，见 [MP4 中的 IAMF](#mp4-中的-iamf)） | 一条轨中的多个样本项、`stz2` 样本大小、速率不为 1 的 edit、其他容器（Matroska 等） |
| 编码 | LPCM（`ipcm`）与 Opus（见 [Opus](#opus)），48 kHz | AAC-LC、FLAC 及其他采样率 |
| 元素 | 对象元素（1 或 2 个对象）与单层声道元素；场景元素按 ACN 身份交付 PCM | 可伸缩多层声道元素（声明多层即拒绝）、场景元素到场景模型的绑定 |
| 参数 | 对象位置（极坐标、笛卡尔）、mix gain、element gain offset，子块边界按 IAMF 7.5 节换算到样本 | demixing 与 recon gain 参数的应用、贝塞尔动画的渲染 |
| 呈现 | 按 ID 选择 mix presentation；缺省时取第一个；OAR 渲染至多两个 sub-mix，各用自己的输出 mix gain | 交互选择以外的偏好规则、两个以上的 sub-mix |

适配器分别报告四个阶段：容器与 OBU 解析、基础解码、元素信号提取、参数与对象绑定。截断 OBU、非法大小与引用、超过上限的元素或声道数、缺失或冲突的 mix presentation、不支持的编码或 profile 都有确定的错误码与诊断，不越界、不静默降级。

## 适配器

实验性 C++ 组件 `ooa_iamf_adapter`（[`iamf_reader.hpp`](../../include/ooa/iamf_reader.hpp)）在配置 `OOA_IAMF_PREFIX` 与 `OOA_OAR_PREFIX` 时构建。CMake 核对两个前缀的固定记录、产物散列，以及 libiamf 前缀所用的 liboar 收据。同一配置启用 `libooa` 的 [IAMF/OAR C ABI 1.3 接口](../HOST_API.md#iamfoar-的-c-接口)，接收原始描述符和时间单元；ABI 1.5 加入描述符目录与 MP4 中 IAMF 轨的样本表（[说明](../HOST_API.md#描述符目录与-mp4-中的-iamf-轨abi-15)）。默认核心可独立构建，旧 ABI 1.1 与 1.2 的函数表前缀和既有 E-AC-3/JOC、ADM/BW64 行为保持兼容。

`describe_iamf()` 不解码，只读开头的描述符 OBU：IA 序列头的 profile、编码配置（四字符编码、帧长、LPCM 的采样率与位深、Opus 的 48 kHz、FLAC STREAMINFO 的采样率与位深）、音频元素（类型、编码配置、子流、声道数、可伸缩层数与最高层布局代码）与 mix presentation（按语言的标注、各 sub-mix 的元素及其标注、渲染配置、mix gain 定义与布局）。本库不解码的编码与布局同样列出。`iamf_presentation_support(bytes, config)` 给出按 `config` 构造的 `IamfReader` 对码流描述符 OBU 的结果：能配置所选 presentation 时为空，否则为该读取器报告的诊断（阶段、状态、消息与元素相同）；它只读描述符 OBU，之后的数据 OBU 仍可能无效。读取器先按描述符判断所选 presentation 能否解码与渲染（未知 ID 为 `not_found`；本构建不解码的编码（解码 LPCM 与 Opus）、非 48 kHz、多层声道元素、超过两个 sub-mix、引用缺失，以及 libiamf 按 IA profile（IAMF 6.2 节，Base-Advanced 及以上）舍弃的编码配置与 presentation：至多两个编码配置，第二个须与 LPCM 配置并存，帧长与采样率相同；有两个编码配置时只有一个 sub-mix 的 presentation，以及首个 sub-mix 用到两个编码配置的 presentation），只判断所选 presentation：其他 presentation 使用的编码、采样率或多层元素不妨碍所选 presentation 解码。随后由 libiamf 配置所选 presentation，它因其他检查仍不配置时（例如 Base-Advanced 中排在其他 presentation 之后的对象 presentation），按不支持报告，不改用其他 presentation；元素数与声道数上限同样按 `config` 判断。冗余副本按 `obu_redundant_copy` 跳过，同一 ID 的非冗余重复报无效数据。

`IamfReader` 按 `mix_presentation_id` 选择 presentation，未指定时为码流中第一个 mix presentation；两种情况都把所选 ID 交给 libiamf（libiamf 自行选择时优先立体声 presentation）。码流中没有该 ID 时返回 `not_found`，不改选其他 presentation。`IamfReader` 在工作线程串行使用：`push()` 缓存字节并解码每个完整时间单元，`pop()` 依次交付 `IamfFrame`，`finish()` 结束输入，`reset()` 丢弃全部状态（之后须从描述符 OBU 重新开始）。每帧包含：

- 时间单元序号、该单元第一个 OBU 的字节偏移，以及以元素采样率计的起始样本与样本数；
- 各元素的渲染前 PCM，每个声道或对象一个平面；场景模型中的信号与元素 ID 为 `2^40 | 元素 ID << 8 | 序号`，标记位使元素 0 的第 0 路不与空身份 0 重合，IAMF 原始元素 ID 保留在 `IamfElementFrame::element_id`；对象序号沿用元素声明的子流顺序；
- 元素 mix gain 与对象位置参数：覆盖本帧的全部子块。每个子块给出所在参数块的起始样本、块内以 `parameter_rate` 计的起点与时长，以及按 IAMF 7.5 节换算的样本区间：参数块起点加 `floor(tick × 采样率 ÷ parameter_rate)`，与输入分块无关。值为解码后的 IAMF 量（dB、度与归一化距离、单位立方体坐标）；无参数块时标记为默认值。是否有位置参数取自描述符的存在标记，参数 ID 0 照常交付；
- presentation 的输出 mix gain；
- 场景帧绑定，或说明不能绑定的原因。

绑定规则：对象元素的极坐标位置成为 `MonoObject` 的零时长 `AdmPolarRamp`，在子块换算后的起始样本生效（STEP，以及起止相同的线性子块）；本帧内恒定的元素 mix gain 与 element gain offset 合成对象的线性增益，只应用一次；单层 mono/stereo 声道元素成为具名 `DirectSpeakers`。IAMF 的线性极坐标运动沿最短大圆弧匀速移动（7.5.2 节），而场景模型的 ADM 坡道在起止位置的扬声器增益之间插值，两者轨迹不同，因此运动中的位置不绑定。以下情况交付完整的元素 PCM 与参数，但不生成场景帧，并给出原因：运动中的极坐标位置、动画化的 mix gain、非 0 dB 的输出 mix gain 或声道元素增益、笛卡尔或贝塞尔位置、mono/stereo 以外的声道布局、场景元素。

OBU 头按 IAMF 3.2 节完整解析：音频帧的裁剪计数与扩展头（`extension_header_size` 及其字节）都在 `obu_size` 之内，描述符检查从其后的载荷开始，交给 libiamf 的 OBU 保持原样；扩展头或裁剪计数越过 `obu_size` 时报告无效数据。声道元素在描述符阶段即核对 `num_layers`：libiamf 只解码与其输出布局匹配的那一层，可伸缩多层元素会被当成该层的完整元素交付，因此声明多层时返回 `unsupported`。

流结束时，若 libiamf 已收到当前时间单元中所选 presentation 的部分音频帧而单元未完成（例如缺少最后一个必需子流），`finish()` 报告截断并列出缺少的子流；libiamf 自身会静默丢弃这样的单元。此前已完整解码的单元仍可 `pop()`。

诊断按阶段区分：`obu`（OBU 帧结构、超过 8 字节的 leb128 长度、越过 `obu_size` 的扩展头或裁剪计数、超过 2 MB 的 OBU、IA 序列头、元素引用未知编码配置、mix presentation 引用未知元素、截断的末尾 OBU 或时间单元）、`codec`（所选 presentation 中本构建不解码的编码、48 kHz 以外的采样率、超出 profile 限制的编码配置）、`element`（元素数或声道总数超过上限，默认 28/28；单个元素超过 255 路；所选 presentation 的可伸缩多层声道元素；libiamf 拒绝的单元数据）、`binding`（见上）。失败后读取器保持失败状态，直至 `reset()`。

`ooa.iamf_reader` 使用 [自写 LPCM 码流](../../tests/fixtures/iamf_stream.hpp)：两个对象（不同频率与极性的音调）与一个立体声床，对象位置每帧先 STEP 再 INTER_LINEAR。测试验证四路信号逐样本等于写入值、元素与信号身份、交换子流顺序即交换对象身份；元素 ID 0 与位置参数 ID 0 的 PCM、位置、绑定，以及与元素 1 同场时身份互不重合；子块的样本区间与块内刻度；运动位置不绑定并说明原因，STEP 位置绑定到换算后的样本（移动子块边界随之移动）；32 kHz 位置时钟上刻度 1 的边界落在样本 1，刻度 3 落在样本 4，1、7 字节及随机分块结果相同；恒定增益只应用一次、动画增益不绑定；整块与分块输入、`reset()` 后重放一致；序列头与 LPCM 编码配置带零长度或非零长度扩展头时与无扩展的解码结果相同，越界的扩展头被拒绝；完整结束、末尾 OBU 截断、最后一个必需子流缺失三种结尾，后两种报告截断且前三个单元仍可取出；立体声基础层加 5.1 增强层的元素被拒绝；截断 OBU、超长 leb128、超限 OBU、Opus、44.1 kHz、未知 profile、未知编码配置与元素引用、缺少 mix presentation、元素数与声道数超限各返回确定的阶段与状态。

## OAR 渲染器

实验性 C++ 组件 `ooa_oar_renderer`（[`oar_renderer.hpp`](../../include/ooa/oar_renderer.hpp)）与适配器同时构建，消费 `IamfFrame` 中的元素 PCM、位置与增益，由 liboar 渲染。它在工作线程串行使用，不声明实时资格；liboar 的限幅与响度处理保持关闭，输出为线性渲染结果。

| 目标 | 输出顺序（名称 / 角色 / 名义方位与仰角） |
| --- | --- |
| stereo（2） | M+030 L 30°，M−030 R −30° |
| 5.1（6） | L、R、M+000 C 0°、LFE1、M+110 Ls 110°、M−110 Rs −110° |
| 7.1（8） | L、R、C、LFE1、M+090 侧左 90°、M−090 侧右、M+135 后左 135°、M−135 后右 |
| 5.1.4（10） | 5.1 之后 U+030 顶前左 30°/30°、U−030、U+110 顶后左 110°/30°、U−110 |
| 7.1.4（12） | 7.1 之后 U+045 顶前左 45°/30°、U−045、U+135 顶后左 135°/30°、U−135 |
| 9.1.6（16） | M+060 前宽左 60°、M−060 前宽右、M+000 C、LFE1、M+135 后左 135°、M−135 后右、M+030 L 30°、M−030 R、M+090 侧左 90°、M−090 侧右、U+045 顶前左 45°/30°、U−045、U+135 顶后左 135°/30°、U−135、U+090 顶侧左 90°/30°、U−090 |
| 双耳（2） | left_ear、right_ear |

顺序与 liboar 的 `doc/loudspeaker_layout_channel_order.md` 一致，名义方位取 BS.2051 对应系统的标称值，LFE 不带位置。9.1.6 取 liboar 的 `ck_oar_layout_916`（BS.2051 系统 H 的子集），方向与 liboar 对象渲染器 `layout.c` 中这些声道的位置相同，上层仰角 30°。liboar 与 BS.2051 把 ±60° 一对称为前左／前右、±30° 一对称为前中左／前中右；本库按方向给角色：±60° 为 `wide_left`／`wide_right`，±30° 为 `front_left`／`front_right`，与 E-AC-3 的 Lw/Rw 和 L/R 含义一致。输出名称保留 liboar 的通道标签（`M+060` 等），WAVE 声道掩码不能表达这一顺序，身份记在 sidecar。

- 对象元素按 OAR 对象输入（每元素 1 或 2 个对象）渲染。位置子块按适配器换算的样本区间裁到本帧，参数时钟可以与采样率不同；STEP 保持起值，线性动画在裁切点按原子块求值：极坐标方向沿最短大圆弧（与 liboar 在一段内的球面插值一致），距离与其他量线性。贝塞尔动画或子块未覆盖整帧时返回 `unsupported`。
- 单层声道元素按 IAMF 布局代码 0–8 映射到 OAR 输入布局；场景元素按声道数映射到 0–4 阶。
- 元素 mix gain（按子块，dB）与 element gain offset 各作为一项元素增益交给 liboar，各应用一次；gain offset 使用 presentation 中未被任何 mix gain 或位置参数占用的最高 ID。第 i 个 sub-mix 的输出 mix gain（`output_mix_gains[i]`）作用于该 sub-mix 的组；没有元素的 sub-mix 的增益被拒绝。liboar 至多接受两个 sub-mix。
- 一帧先完成全部校验（元素、平面长度、增益与位置子块覆盖、对象数），再交给 liboar；被拒绝的帧不改变渲染器状态。liboar 在接收部分数据后出错时，渲染器拒绝后续调用直至 `reset()`。
- liboar 按“位置更新单元”取对象位置，并在单元内把增益从上一单元线性过渡到新值。扬声器目标默认单元为 1 个样本（`position_unit_samples` 为 0），位置变化晚 1 个样本生效；设为一整块时晚一块生效。双耳渲染器每块只取一次位置（块起点），块内运动不体现：`position_update_samples()` 报告一整块，要求更细粒度的配置在创建时以 `unsupported` 拒绝。
- 双耳渲染器只接受 32–16384 样本的块（超出时 liboar 会终止进程，因此在创建时拒绝），滤波器为 48 kHz，因此双耳目标只接受 48 kHz；扬声器目标不受这两项限制。
- 扬声器输出无延迟、无尾部。双耳输出的 `delay_samples` 为 0（响应从输入样本处开始，HRIR 主峰约在其后 102 个样本），`tail_samples` 为滤波器长度减一：Direct 255，Ambient 与 Reverberant 8191；实测超过 10⁻⁴ 的响应分别在第 252、8173、8174 个样本内结束。`drain()` 送入静音块，交付最后一帧之后的 `tail_samples` 个样本。
- 双耳配置取元素的 `binaural_filter_profile`。`headphones_rendering_mode` 为 0 的声道元素按 IAMF 规定渲染为立体声，不经双耳滤波器，也不计入尾部。

`ooa.oar_renderer` 直接构造帧来验证渲染器，含 9.1.6 的 16 路名称、角色与顺序，各扬声器方向的脉冲以单位增益、正极性只落在对应输出，镜像方向逐路镜像，水平声源只在中层、仰角 30° 以上的声源只在上层，声像保持功率，+170°→−170° 经正后方、+30°→−30° 经中置、带仰角路径与独立计算的大圆弧参考逐样本对照，两个 sub-mix 只衰减第二组，被拒绝的帧之后与干净实例逐样本相同，与 mix gain 同 ID 的 gain offset 各应用一次，双耳块长与采样率限制，块内左→右→左与整块保持左侧的双耳输出相同；`ooa.iamf_oar_pipeline` 把自写 IAMF 流经适配器交给渲染器，并在构建了 libear 渲染器时与之对照；`ooa.installed_iamf` 在迁移后的安装目录中运行。结果见[验证记录](../VALIDATION.md#iamf-适配器与-oar-渲染)。

## MP4 中的 IAMF

`read_iamf_mp4()`（`ooa/iamf_mp4.hpp`）按 IAMF 第 6 节读取 ISO 基础媒体文件：找到以 `iamf` 样本项描述的轨，取其 `iacb` 盒中的描述符（configurationVersion 必须为 1），以及每个样本的文件偏移、大小、时长与解码时间——普通文件来自 `stts`、`stsz`、`stsc`、`stco`/`co64`，分片文件来自 `trex`、`tfhd`、`tfdt`、`trun`（含 default-base-is-moof 与旧式基址）。一个样本就是一个不带时间分隔符的时间单元，描述符之后接上连续样本的字节即为 `IamfReader` 可读的 IA 序列。edit 列表原样报告，`roll` 样本组按样本的实际归属报告（见下）。读取只把 `moov` 与各 `moof` 载入内存（各不超过 64 MiB），样本数受上限约束，每个盒的大小、条目数与样本数据范围都在文件内核对。每条轨都有摘要（`all_tracks`：在 `moov` 中的序号、轨 ID、handler 类型与样本项类型）；其他轨的样本表不解析，分片中其他轨的 `trun` 字段照常读过，以确定后续数据的位置。一条 IAMF 轨不可读（例如 `iacb` 版本 2、多个样本项、样本数超限）时，摘要给出状态、文件偏移与原因，其他 IAMF 轨照常读取；分片中该轨自己的样本超出上限、样本描述索引不为 1、带合成偏移或数据越过文件末尾时同样只使该轨不可读，其字段照常读过，后续轨的数据位置不受影响；没有可读的 IAMF 轨时，文件报告第一条 IAMF 轨的原因。

- 裁剪：音频帧 OBU 中的 `num_samples_to_trim_at_start/end` 是解码器必须执行的规则（IAMF 3.2 节），由 `IamfReader` 应用；MP4 样本时长不含末尾裁剪的样本（6.2.2 节），CLI 逐单元核对。6.2.2 节要求有裁剪时写 `elst`，规范没有给出两者冲突时的取舍，CLI 只报告二者是否一致。
- 时间：IAMF 轨的合成时间等于解码时间（6.2.2 节），IAMF 轨带非零合成偏移（`ctts` 或 `trun` 中的偏移）时文件被拒绝。这一限制只针对 IAMF 轨，同一文件中视频轨（含 B 帧）的正负合成偏移不受影响。
- `roll` 样本组：6.2.2 节要求 Opus 与 AAC 的每个样本都属于 `roll` 样本组，距离等于编码配置的 `audio_roll_distance`。归属按 ISO/IEC 14496-12 8.9 读取：`stbl` 或各 `traf` 中的 `sbgp` 把样本映射到 `stbl` 的组描述（索引 1…0x10000）或本 `traf` 的组描述（索引 0x10001 起），`sbgp` 未覆盖的样本取版本 2 `sgpd` 的默认项（`traf` 中有则用它，否则用 `stbl` 的）。`roll_distance` 为样本所属组的距离（同一轨出现不同距离按无效数据拒绝），`roll_samples` 为属于该组的样本数。整条轨没有任何 `sbgp` 与默认项、只写了组描述时（libiamf 一致性素材的 MP4 即如此：`stbl` 或 `traf` 中一个版本 1 的 `sgpd`），每个 `stbl` 或 `traf` 中唯一的描述视为其全部样本的归属，`roll_implied` 为真；描述不止一条时不推定。其他映射之外的样本不属于该组，例如只在 `stbl` 中映射的分片文件没有归属，`roll_distance` 为空。
- 随机访问：从样本 k 开始解码时，从 `iamf_mp4_preroll_start(k, audio_roll_distance)` 返回的样本送入，丢弃 k 之前的帧（3.5 节；LPCM 的距离为 0，Opus 为 −⌈3840／每帧样本数⌉）。组描述与映射写在 `stbl`、各 `traf` 或版本 2 默认项中的等价文件，以及只写组描述的文件，给出相同的 `roll_distance`，因而起点相同。6.2.2 节要求该距离等于编码配置的 `audio_roll_distance`，没有 `roll` 组时以后者为准。`IamfReaderConfig::start_sample` 设为第一个送入样本的解码时间，帧时间与从头解码一致。

`ooa.iamf_mp4` 用自写文件验证：同一份描述符与时间单元写成普通文件（`stco`、`co64`、每块两个样本、前面多一条非 IAMF 轨并用 64 位 `mdat` 大小）与分片文件（一个或两个 `moof`、default-base-is-moof 与旧式基址），也在 IAMF 轨之前或之后加一条视频轨，其样本带正（版本 0 的 `ctts`／`trun`）或负（版本 1）合成偏移，分片中 IAMF 轨的数据接在视频轨之后。读出的描述符与样本逐字节等于写入值，与单独封装的 IAMF 轨相同，解码结果（PCM、元素与信号身份、位置子块、时间与裁剪）与带时间分隔符的原始序列逐样本相同，样本时长与解码时间等于各帧的有效时长与起点；从每个样本开始解码的结果等于从头解码的对应帧；edit 照写报告；`roll` 组写在 `stbl`、各 `traf`（映射到 `stbl` 或本 `traf` 的描述）或版本 2 默认项中时距离相同、全部样本归属、预滚动起点相同，只写组描述（`stbl` 或各 `traf`）时同样如此并标为推定，只在 `stbl` 中映射的分片文件没有归属，部分映射只计入其样本；全部轨都有摘要，`iacb` 版本 2 的 IAMF 轨不可读时另外两条照常读取；6 个与 4 个样本的两条轨以每轨 4 个样本为上限读取时（普通与分片），4 个样本的一条照常读出，与不设上限时相同，另一条的摘要给出原因；非 MP4、没有 IAMF 轨、截断、样本数据越界、`stts` 与 `stsz` 不符、IAMF 轨的合成偏移（普通与分片，旁边有无视频轨）、`iacb` 版本 2、两个样本项、超出样本数或盒大小上限、读取失败分别返回对应状态，任意截断都不成功。

## Opus

libiamf 以固定的 libopus 解码 Opus 子流（IAMF 3.13.1 节）：每个子流是一路单声道或耦合立体声 Opus 流，解为 16 位后除以 32768。编码配置的 `pre_skip` 由音频帧 OBU 的起始裁剪表达，裁剪超过一帧时开头几帧整帧不交付；末尾的填充由最后一帧的末尾裁剪去掉。两者都按 3.2 节由 `IamfReader` 执行，帧的 `codec_valid` 给出有效样本区间。

随机访问按 3.5 节：要从第 k 帧（含 seek 目标样本的帧）输出，从 `iamf_mp4_preroll_start(k, audio_roll_distance)` 返回的帧开始送入，`audio_roll_distance` 为 −⌈3840／每帧样本数⌉，即 80 ms 的预滚动；`start_sample` 设为该帧的解码时间，丢弃第 k 帧之前的帧与目标样本之前的样本。预滚动到达流开头时，输出与从头解码相同；否则解码器状态在预滚动后收敛于从头解码的状态，但不保证逐样本相同（RFC 7845 4.6 节建议至少 80 ms 预滚动）。CELT 的频带能量按帧间预测，误差每 20 ms 约减 6 dB；SILK 的长时预测把误差带到后续帧，收敛快慢取决于信号。

`ooa.iamf_opus` 用固定的 libopus 自写码流验证，覆盖 CELT（2.5、5、20、60 ms 帧，单声道、立体声，受限低延迟应用的 pre-skip 为 120）、SILK（20、40 ms）与 hybrid（10、20 ms），每个包的 TOC 都核对编码模式：

- 裁剪：有效样本逐样本等于 libopus 解码同一批包后去掉 pre-skip 与末尾裁剪的结果；短于 pre-skip 的帧整帧不交付；CELT 输出与源信号在无偏移时误差最小（偏移 ±1、±24 个样本都更大）。
- seek：在流开头、预滚动刚好不到开头的第一帧、三个伪随机位置与最后一个样本处 seek，输出逐样本等于新建的 libopus 解码器从同一帧送入同一批包、丢弃同样样本的结果，长度与末尾裁剪不变。与从头解码比较：预滚动到达开头时相同；CELT 的预滚动至少把目标之后 200 ms 的误差能量减半，且这一段通过 Opus 一致性测试的 `opus_compare` 判据（质量不低于 0）；SILK 与 hybrid 只报告这一差别。
- MP4：同一码流写成普通与分片 MP4，`roll` 组写在 `stbl`、各 `traf` 或版本 2 默认项中，或像 libiamf 的一致性素材那样只写组描述（推定归属），读出的距离都等于编码配置的 `audio_roll_distance`、全部样本归属；解码结果与原始序列相同，按读出的距离预滚动后在开头附近、中间与最后一个样本处 seek，起始帧与原始序列的 seek 相同，输出逐样本相同。

`ooa.iamf_opus_reference` 以 FFmpeg 自己的 Opus 解码器（固定的 FFmpeg 9.0.2，不经 libopus）作为独立参考，解码同一批包：从头解码与上述 seek（同样的预滚动起点、裁剪与丢弃）各段都要通过 `opus_compare` 判据，即 RFC 6716 第 6 节判断解码器输出与参考解码器输出一致的规则（[移植](../../tests/fixtures/opus_compare.hpp)自 libopus 1.5.2 的 `opus_compare.c`，以 FFmpeg 的输出为参考），并且对齐：在 ±48 个样本内找出参考与输出最吻合的偏移，CELT 必须是 0 且该处信噪比不低于 80 dB；SILK 与 hybrid 的输出经过 RFC 6716 留给实现的重采样器（libopus 自带，FFmpeg 用 libswresample），两个解码器相差几个样本与一段滤波响应，因此最佳偏移在 ±3 个样本内、该处信噪比不低于 20 dB 即可。

## 命令行

完整配置的 CLI 读取原始 IAMF 文件与 MP4 中的 IAMF 轨：`programmes` 列出全部 mix presentation，`inspect` 输出描述符与所选 presentation 每个时间单元的参数，`render --presentation ID --target {2.0,5.1,7.1,5.1.4,7.1.4,9.1.6,binaural}` 经 OAR 渲染输出 WAVE 与 sidecar，命令与字段见[宿主接口](../HOST_API.md#iamf-原始文件)。导出每帧的有效样本，被裁剪的输入样本先置零再渲染，最后一个有效样本之后写出渲染器声明的尾部。MP4 输入按 `--stream` 选择轨，渲染结果与同一内容的原始序列相同，报告另含容器时间线的核对。

`ooa.cli` 以自写的两节目文件验证：两个 mix presentation 共用对象元素 10 与立体声元素 20，presentation 1 在第 3 个单元把对象从 +30° 移到 +110°（参数更新），presentation 2 只含对象、位置取定义的缺省值 −30°，最后一个单元裁去 80 个样本。测试核对目录与 inspect 各行、两个 presentation 的 5.1 输出逐样本等于各自预期（对象与床落在各自扬声器，参数更新后对象转到左环绕）、9.1.6 输出的 16 路身份（对象与床落在 ±30° 一对，+110° 的对象在侧左与后左之间保持功率，其余输出为零）、导出长度为有效样本数、双耳输出在裁剪后的终点之后带 8191 个样本的尾部，以及不存在的 presentation、对 IAMF 使用 `--programme`、`decode`、`--base`、`--native-profile`、非 OAR 目标或流 1，对 E-AC-3 使用 `--presentation` 或 `binaural` 时的退出码。同一文件写成普通 MP4、分片 MP4 与前面多一条非 IAMF 轨的 MP4 后，渲染出的 WAVE 与原始文件逐字节相同，各单元的时间、裁剪与写出区间相同，`unit` 行的容器样本序号、解码时间与时长一致，`source_byte_offset` 指向文件中该单元的第一个 OBU；`--stream` 指向非 IAMF 轨或不存在的轨时报参数错误。

## 一致性素材

libiamf v2.0.1（提交 `63cafdd`）的一致性素材由 iamf-tools 按 `.textproto` 编码，并附 iamf-tools 对各 presentation 与布局的参考渲染，许可为 BSD 3-Clause Clear 与 AOM 专利许可。[语料清单](../../tests/corpus/iamf-conformance.json)记录所用 28 个文件的来源、提交、许可、大小与 SHA-256，[校验清单](../../tests/corpus/iamf-conformance-verify.json)用 `tools/verify_audio.py` 把安装后的 CLI 输出与参考渲染比较：

- `test_000409`：两个立体声 LPCM 元素，mix presentation 42 与 43 的元素 mix gain 不同；分别渲染到立体声，与各自参考比较，交换参考时两例都超出容差，说明选择确实改变输出；
- `test_000818`：Base-Advanced profile 的单极坐标与双极坐标对象，presentation 42 渲染到立体声与 5.1.4（sound system D，顺序与 OAR 的 5.1.4 相同）；
- `test_000809` 与 `test_000822`：Base-Advanced profile 的九个双极坐标对象元素与 Cart8／双 Cart8 对象元素，presentation 42 渲染到 9.1.6（sound system 13，顺序与 OAR 的 9.1.6 相同）。`test_000809` 的参考在满幅处削波（各中层声道约 0.4%–0.7% 的样本），按 `reference_saturates` 比较。两份素材的对象都在缺省位置，参考中可区分的声道是中置、±30° 一对与上层 ±45° 一对（其中左右互换的差别在 10⁻² 量级）；±60°、±90°、±135° 与上层 ±90°、±135° 各声道在参考中信号相同，它们的身份由 `ooa.oar_renderer` 按扬声器方向逐一验证。

参考为 16 位 PCM，容差为两个量化步长（最大绝对误差 6.2×10⁻⁵，RMS 3×10⁻⁵）。iamf-tools 与 liboar 同属 AOM 的实现，渲染算法可能同源，因此这一对照证明的是解码、presentation 选择、末尾裁剪、增益、声道身份与顺序的一致，不作为独立渲染算法的证据。`test_000409` 的普通与分片 MP4 和 `test_000818` 的普通 MP4 按同样的容差与参考比较，并与各自的原始序列渲染出相同的文件。素材不入库，CI 按清单下载并核对摘要。

Opus 素材 `test_000020`、`test_000023`、`test_000024`、`test_000035`、`test_000212` 与 `test_000216`（20、5、60 ms 帧，受限低延迟应用，单声道元素与五个子流的 5.1.2 元素，后两者两端都有裁剪）的参考渲染来自编码器的输入信号，不是同一批包的解码结果。[`tests/iamf_opus_conformance.py`](../../tests/iamf_opus_conformance.py) 因此采用 libiamf 自己对有损编码的规则（其 `run_decode_and_psnr_test.py`）：输出写成 16 位后，各声道对参考的 PSNR（峰值 65535）平均高于 30 dB；输出的声道数与长度与参考相同，偏移一个样本时 PSNR 下降。解码本身由 [Opus](#opus) 一节的独立参考对照验证。`test_000020`、`test_000023`（分片）与 `test_000212` 的 MP4 与各自的原始序列渲染出相同的文件。

## 场景模型的缺口与消费者

对象元素映射到拥有型帧中的对象，位置与增益保留子块时间；单层 mono/stereo 声道元素映射到具名扬声器床。本库的场景模型尚无 HOA 元素类型，场景元素的 PCM 由适配器交付并可经 OAR 渲染，但不进入场景帧的空间绑定。OAR 渲染器直接消费适配器的帧；场景帧绑定可交给本库既有的 libear 渲染器，两条路径的对照见验证记录。

## 语料与可观测真值

测试使用自写 LPCM IAMF 码流：每个元素携带不同频率、极性或时段的可辨识信号，位置与增益参数块覆盖子块边界。真值来自写入的信号与参数本身：元素 PCM 与源信号逐样本相同，交换对象身份或偏移参数时间可被检出。外部素材取 libiamf 一致性素材中的 LPCM 用例（见上节），以清单记录来源与摘要，不进入仓库。
