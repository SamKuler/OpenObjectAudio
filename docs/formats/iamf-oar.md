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

**固定版本**　libiamf v2.0.1 与 OOA 共用其子模块指定的 OAR `a7a5cc8`。该提交实现 OAR v1.0.0，包含 libiamf 使用的 `oar_flush` 和限幅器接口。

### 坐标、增益、延迟与尾部

| 项目 | 规范或实现所述 | OOA 的处理 |
| --- | --- | --- |
| 坐标 | 方位 0° 为正前、向左为正，仰角向上为正，距离归一化到 0…1；笛卡尔按 BS.2127 换算为极坐标 | 适配器保留 IAMF 原始坐标与参数来源；渲染模块按 OAR 约定传入，不改变方位符号 |
| 增益 | 元素与组增益以 dB 给出；IAMF mix gain 与 element gain offset 为 Q7.8 dB | 原始值与实际应用的阶段分别记录，每项只应用一次 |
| 延迟 | 规范未给出数值；双耳渲染器使用分段 FFT 卷积，实现提供 `oar_get_limiter_delay` | 关闭限幅；以脉冲实测，扬声器与双耳的 `delay_samples` 均为 0，见 [OAR 渲染器](#oar-渲染器) |
| 尾部 | 规范未给出数值；双耳滤波器长度为 Direct 256、Ambient 8192、Reverberant 8192 样本（48 kHz，见 OBR 文档） | `tail_samples` 取实际参与卷积的最长滤波器长度减一，全为直达信号时取 0；`oar_flush` 只排空限幅器，EOF 后由 `drain()` 送入静音块排空滤波器 |
| 限幅 | 可经接口关闭 | 测量与对照时关闭，并在结果中记录状态 |

### 双耳数据

OAR 的双耳渲染器（OBR）把通道和对象元素编码为三阶 Ambisonics，再与按球谐系数分解的 HRIR/BRIR 卷积。三种配置的滤波器以 WAV 字节数组形式嵌在 liboar 源码中（`binaural_filters_*.cc`，48 kHz），文件头声明 BSD-3-Clause-Clear 与 AOM 专利许可 1.0。OAR 规范 §4.2.5 只说明系数随 liboar 提供，规范与仓库都没有写明这些响应的测量来源数据集。因此本库按仓库许可使用与分发这些系数，并在文档和安装包中如实说明来源数据集未公开；耳机 profile 的验证以真实两耳响应的行为（时间差、声级差与频谱差异）为准。

三种配置各有名称，供 C++、C、Python 接口与 CLI 选择：

| 名称 | IAMF `binaural_filter_profile` | 内容 | 长度（48 kHz 样本） | SHA-256 |
| --- | --- | --- | --- | --- |
| `oar-ambient` | 0（缺省） | 带中等房间反射的响应 | 8192 | `19fb87fd…5316c` |
| `oar-direct` | 1 | 消声的头部相关响应 | 256 | `6bf2271c…5e23d` |
| `oar-reverberant` | 2 | 带较强房间反射的响应 | 8192 | `4251f100…1c679` |

[清单](../../third_party/oar/binaural-filters.json)记录来源提交、许可、每个文件的阶、耳、声道数与摘要，随 SDK 安装。每套含 1–4 阶、左右耳共 8 份 16 位 WAV，摘要按此顺序覆盖全部 8 份。映射：第 k 个声道是该耳对 AmbiX（ACN 顺序、SN3D）第 k 个分量的响应，样本除以 32767 为滤波系数；声道和对象元素编码为三阶，场景元素使用自身的阶。声源的响应等于各声道按其方向的实球谐函数值加权求和。

`OarRenderer::add_head_pose()` 接受头部姿态，约定见[头部姿态](../rendering.md#头部姿态)。`binaural_filter_sets()`（`ooa/binaural_filters.hpp`）列出这些配置。`OarRenderer::create` 的第四个参数 `binaural_filters` 省略或为空时，每个元素使用自己的 `binaural_filter_profile`；给出名称时，所有经过双耳滤波器的元素都改用该配置，尾部随之改变。名称未知或用于扬声器目标时在创建时拒绝。通用场景的双耳渲染器另可在播放中切换，见[双耳输出](../rendering.md#双耳输出)。

`ooa.binaural_filters` 直接读取链接进来的 liboar 数据：24 份文件的格式、摘要与清单一致，各套的摘要与接口报告的一致；经 `OarRenderer` 渲染 1–4 阶每个分量的脉冲，输出等于对应文件的声道，四个方向的对象脉冲等于三阶声道的球谐加权和，最大误差为 1.4×10⁻⁷。测试同时让元素自带另一个配置，以确认名称优先。

### 外部双耳滤波器

安装后的 C++ SDK 可直接使用宿主预先求出的两耳脉冲响应。每只耳朵给出 16 个球谐分量的 FIR，按 ACN 顺序排列，采用 SN3D 归一化。每个分量有相同的 L 个 48 kHz 抽头，16 ≤ L ≤ 2048。分量 k 的第 t 个样本位于 `k * L + t`。宿主负责测量数据的坐标转换、拟合与电平校准。[通用场景的外部 HRTF](../rendering.md#外部-hrtf) 中 `ExternalBinauralFilters::bank()` 的 `left` 和 `right` 数组可直接用于此接口。

```cpp
ooa::OarDiagnostic diagnostic;
auto ears = ooa::OarRenderer::create(
    {ooa::OarTarget::binaural, 48000, block_samples}, elements, diagnostic,
    left_acn, right_acn);
```

创建时复制系数，`reset()` 保留系数并清空历史。该组滤波器覆盖所有参与卷积的元素。对象和声道床使用三阶编码，一至三阶场景分别使用前 4、9、16 个分量。四阶场景需要 25 个分量，创建时返回 `unsupported` 并标明元素 ID。扬声器目标、两耳长度不一致、分量不完整、长度越界或非有限值返回 `invalid_argument`。位置和头姿的更新时刻沿用内置滤波器的规则。

滤波器按提交的电平与时间原点参与卷积。算法延迟为 0，滤波响应自身的起始延时保留在 PCM 中。只含[直达信号](#双耳直达信号)时尾长为 0，含卷积时为 L − 1 个样本。此接口接收系数数组，SOFA 文件读取与拟合仍由独立的内部组件提供。

[双耳测试](../../tests/binaural_filters_tests.cpp)使用 16、1031、2048 抽头的合成滤波器，分别给出相对头部旋转的对象、头锁立体声床、三种场景阶数的最高 ACN 分量和零阶直达脉冲。左右耳与球谐加权、逐样本增益和时域卷积的参考值对照，覆盖末样本输入与完整尾部。[外部 HRTF 测试](../../tests/external_hrtf_tests.cpp)将 600 个方向的合成响应用 MagLS 拟合后送入该接口，核对正左方脉冲的左右耳相加、抵消和起始时刻。[安装测试](../../tests/installed_iamf/consumer.cpp)在释放系数并重置后渲染自写 IAMF 流，逐样本核对两耳的极性、延时和增益。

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
| libFLAC | 1.5.0 | 同上（官方发布包，C 静态库，不带 Ogg，不用汇编例程） | BSD-3-Clause |
| [AAC-LC 码表](../../third_party/aac-lc/README.md)与[比例因子表](../../third_party/mpegh-aac/README.md) | libxaac `797de4d` | OOA 原生解码，与 MPEG-H 共用 KISS FFT 131.2.0 | Apache-2.0，KISS FFT 为 BSD-3-Clause |
| FFmpeg 的 Opus 解码器与 AAC 编解码器 | 9.0.2 | [third_party/ffmpeg](../../third_party/ffmpeg/README.md#参考编解码器)，只作测试的参考，不进入产物 | LGPL-2.1-or-later |

libiamf 处理 LPCM、Opus、FLAC 和 AAC-LC。AAC-LC 使用[原生多流适配器](../../src/aac/iamf.cpp)。Full 与 `--with-iamf` 使用同一配方。算术精度和时间对照见 [AAC 验证](../VALIDATION.md#iamf-中的-aac)。

## 首个交付子集

| 范围 | 首个子集 | 明确不支持（返回确定的 unsupported 诊断） |
| --- | --- | --- |
| Profile | IA 序列头的 primary/additional profile 在 libiamf 2.0.1 支持范围内（启用 Opus 后其能力串为 `iamf.005.005.ipcm;iamf.005.005.Opus`，即至 Advanced-2） | 更高或保留的 profile 值 |
| 载体 | 原始 IAMF OBU 序列，任意分块输入，CLI 可读取[连续 IA 序列](#原始文件中的连续-ia-序列)；ISO 基础媒体文件中的 IAMF 轨（普通与分片，多个样本项，`stsz` 或 `stz2` 样本大小，见 [MP4 中的 IAMF](#mp4-中的-iamf)） | 一条轨中 `iamf` 以外的样本项、速率不为 1 的 edit、其他容器（Matroska 等） |
| 编码 | LPCM（`ipcm`）、Opus（见 [Opus](#opus)）、FLAC（见 [FLAC](#flac)）与原生 AAC-LC（见 [AAC](#aac)），各取 IAMF 允许的采样率（见[采样率](#采样率)） | IAMF 未定义的编码；IAMF 不允许该编码的采样率或 AAC-LC 解码器配置 |
| 元素 | 对象元素（1 或 2 个对象）；[预制双耳信号](#双耳直达信号)；单层与可伸缩多层声道元素（按回放布局选层，见[可伸缩声道元素](#可伸缩声道元素)）；场景元素按 ACN 身份交付 PCM，并绑定为场景模型的 HOA 元素 | 双耳声道元素的扬声器输出及场景绑定；可伸缩元素中的扩展布局；IAMF v2.0.0 保留的扩展码（见[扩展扬声器布局](#扩展扬声器布局)） |
| 参数 | 对象位置（极坐标、笛卡尔）、mix gain、element gain offset，子块边界与贝塞尔控制点按 IAMF 7.5 节换算到样本；OAR 渲染 STEP、线性与贝塞尔动画；可伸缩声道元素的 demixing、output gain 与 recon gain 由 libiamf 在重建中应用 | demixing 与 recon gain 参数不随帧导出 |
| 呈现 | 按 ID 选择 mix presentation；缺省时取第一个；OAR 渲染至多两个 sub-mix，各用自己的输出 mix gain | 交互选择以外的偏好规则、两个以上的 sub-mix |

适配器分别报告四个阶段：容器与 OBU 解析、基础解码、元素信号提取、参数与对象绑定。截断 OBU、非法大小与引用、超过上限的元素或声道数、缺失或冲突的 mix presentation、不支持的编码或 profile 都有确定的错误码与诊断，不越界、不静默降级。

## 适配器

实验性 C++ 组件 `ooa_iamf_adapter`（[`iamf_reader.hpp`](../../include/ooa/iamf_reader.hpp)）使用 `OOA_IAMF_PREFIX` 与 `OOA_OAR_PREFIX` 构建，原生 AAC-LC 另需 `OOA_KISSFFT_PREFIX`。CMake 核对 IAMF 与 OAR 两个前缀的固定记录、产物散列，以及 libiamf 前缀所用的 liboar 收据。同一配置启用 `libooa` 的 [IAMF/OAR C ABI 1.3 接口](../HOST_API.md#iamfoar-的-c-接口)，接收原始描述符和时间单元；ABI 1.5 加入描述符目录与 MP4 中 IAMF 轨的样本表（[说明](../HOST_API.md#描述符目录与-mp4-中的-iamf-轨abi-15)）。默认核心可独立构建，旧 ABI 1.1 与 1.2 的函数表前缀和既有 E-AC-3/JOC、ADM/BW64 行为保持兼容。

`describe_iamf()` 不解码，只读开头的描述符 OBU：IA 序列头的 profile、编码配置（四字符编码、帧长、LPCM 的采样率与位深、Opus 的 48 kHz、FLAC STREAMINFO 的采样率与位深、AAC-LC 的采样率）、音频元素（类型、编码配置、子流、声道数、可伸缩层数与最高层布局代码）与 mix presentation（按语言的标注、各 sub-mix 的元素及其标注、渲染配置、mix gain 定义与布局）。本库不解码的编码与布局同样列出。`iamf_presentation_support(bytes, config)` 给出按 `config` 构造的 `IamfReader` 对码流描述符 OBU 的结果：能配置所选 presentation 时为空，否则为该读取器报告的诊断（阶段、状态、消息与元素相同）；它只读描述符 OBU，之后的数据 OBU 仍可能无效。读取器先按描述符判断所选 presentation 能否配置解码（未知 ID 为 `not_found`；本构建不解码的编码（支持 LPCM、Opus、FLAC 和原生 AAC-LC）、IAMF 不允许该编码的采样率、超过两个 sub-mix、引用缺失，以及 libiamf 按 IA profile（IAMF 6.2 节，Base-Advanced 及以上）舍弃的编码配置与 presentation：至多两个编码配置，第二个须与 LPCM 配置并存，帧长与采样率相同；有两个编码配置时只有一个 sub-mix 的 presentation，以及首个 sub-mix 用到两个编码配置的 presentation），只判断所选 presentation：其他 presentation 使用的编码或采样率不妨碍所选 presentation 解码。随后由 libiamf 配置所选 presentation，它因其他检查仍不配置时（例如 Base-Advanced 中排在其他 presentation 之后的对象 presentation），按不支持报告，不改用其他 presentation；元素数与声道数上限同样按 `config` 判断。冗余副本按 `obu_redundant_copy` 跳过，同一 ID 的非冗余重复报无效数据。

`IamfReader` 按 `mix_presentation_id` 选择 presentation，未指定时为码流中第一个 mix presentation；两种情况都把所选 ID 交给 libiamf（libiamf 自行选择时优先立体声 presentation）。码流中没有该 ID 时返回 `not_found`，不改选其他 presentation。`IamfReader` 在工作线程串行使用：`push()` 缓存字节并解码每个完整时间单元，`pop()` 依次交付 `IamfFrame`，`finish()` 结束输入，`reset()` 丢弃全部状态（之后须从描述符 OBU 重新开始）。每帧包含：

- 时间单元序号、该单元第一个 OBU 的字节偏移，以及以元素采样率计的起始样本与样本数；
- 各元素的渲染前 PCM，每个声道或对象一个平面；场景模型中的信号与元素 ID 为 `2^40 | 元素 ID << 8 | 序号`，标记位使元素 0 的第 0 路不与空身份 0 重合，IAMF 原始元素 ID 保留在 `IamfElementFrame::element_id`；对象序号沿用元素声明的子流顺序；
- 元素 mix gain 与对象位置参数：覆盖本帧的全部子块。每个子块给出所在参数块的起始样本、块内以 `parameter_rate` 计的起点与时长，以及按 IAMF 7.5 节换算的样本区间：参数块起点加 `floor(tick × 采样率 ÷ parameter_rate)`，与输入分块无关。值为解码后的 IAMF 量（dB、度与归一化距离、单位立方体坐标）；无参数块时标记为默认值。是否有位置参数取自描述符的存在标记，参数 ID 0 照常交付；
- presentation 的输出 mix gain；
- 场景帧绑定，或说明不能绑定的原因。

目录解析和增量读取共用一张序列内的参数表。[IAMF §3.8](https://aomediacodec.github.io/iamf/v2.0.0.html#parameter_id) 的同一编号对应一条参数子流。读取器核对去混、重建增益、混音增益、位置和瞬时响度的参数类型、速率与计时模式。冲突时在后一个定义所在的 OBU 报告 `invalid_data`。新序列重新建立参数表。[分块接入与重置测试](../../tests/iamf_reader_tests.cpp)覆盖跨呈现冲突、零号参数和出错后的正常读取。

**共享参数时钟**　[IAMF §3.8](https://aomediacodec.github.io/iamf/v2.0.0.html#parameter-definition) 用 `parameter_id` 标识一条参数子流。多个元素或 sub-mix 使用相同定义引用同一 ID 时，读取器每个时间单元只记录一次新参数块。各引用取得与当前帧重叠的子块，跨帧动画保留原始起点和终点。前一块结束后省略下一块时，按 [§5.1.2](https://aomediacodec.github.io/iamf/v2.0.0.html#standalone-iadata-obus) 恢复默认值。

共享参数时钟仍保留[各混音阶段](https://aomediacodec.github.io/iamf/v2.0.0.html#processing-mixpresentation)的增益。若元素与其所在组的输出引用同一条 −3 dB 增益，元素经两级后共衰减 6 dB。[管线测试](../../tests/iamf_oar_pipeline_tests.cpp)用两种呈现核对 5.1 声床、两个共享位置的对象，以及 32 kHz 增益在 48 kHz PCM 上的跨帧曲线、下一块与默认值。

绑定规则：对象元素的位置参数每个子块成为 `MonoObject` 的一段 `IamfPositionRamp`，保留子块自身的起止样本（可以在本帧之外，分帧不改变轨迹），在其起始样本生效：极坐标的 STEP 保持，线性子块沿最短大圆弧匀速移动、距离线性（7.5.2 节）；笛卡尔的 x、y、z 各按自己的曲线（STEP、线性或 7.5.3 节的贝塞尔），控制点相对时间为 0 的贝塞尔按 3.9.1 节记为线性。元素 mix gain、element gain offset 与元素所在 sub-mix 的输出 mix gain 各成为对象的一条 `IamfGainTrack`（dB，子块原样保留，同样可为贝塞尔），各应用一次，按 IAMF 7.4 节与 A6.1 节，输出 mix gain 作用于混合后的信号，渲染是线性的，因此等于作用于每个元素；全程 0 dB 的增益省略。参数窗口短于帧时（裁剪的帧），窗口之外保持最近的值。布局代码 0–8 的单层声道元素成为具名 `DirectSpeakers`，增益轨与对象相同；声道按 libiamf 交付的顺序（即 liboar 的输入声道顺序：L、R、C、LFE、环绕，再是顶层）取 IAMF 3.6.1 节扬声器的角色：5.1 的 Ls/Rs 为 `surround_left`／`surround_right`（BS.2051 系统 B 的 ±110°），7.1 的 Lss/Rss 与 Lrs/Rrs 为侧对与后对，Ltf/Rtf 为 `top_front_left`／`top_front_right`，5.1.4 的 Ltr/Rtr 与 7.1.4 的 Ltb/Rtb 为 `top_rear_left`／`top_rear_right`。床按角色路由，同一角色在不同布局中的标称方位（例如 5.1.2 的 U±030 与 7.1.2 的 U±045）不区分，与其他格式的具名床相同。场景模型只表达这些量，摇移由渲染器决定：通用场景渲染器按 BS.2127 摇移每个样本的位置（极坐标距离与 ADM 距离同义，笛卡尔位置经 BS.2127 第 10 节换算，与 OAR 的换算相同），见[渲染](../rendering.md#iamf-位置与增益)。场景元素（Ambisonics，3.6.3 节）成为一个 `HoaScene`：libiamf 按 `channel_mapping`（mono 模式）或 `demixing_matrix`（projection 模式）重建的第 k 路即 ACN k，记下其阶 n 与度 m（k = n² + n + m），归一化为 IAMF 规定的 SN3D，增益轨与对象相同；`channel_mapping` 为 255 的路是静音信号，照样作为该分量保留。[扩展布局](#扩展扬声器布局)（代码 15）的扩展码 0–19 均可绑定为声道床，底层后对使用自定义身份和显式位置。双耳输入（普通代码 9）交付元素 PCM、参数和场景绑定诊断。

OBU 头按 IAMF 3.2 节完整解析：音频帧的裁剪计数与扩展头（`extension_header_size` 及其字节）都在 `obu_size` 之内，描述符检查从其后的载荷开始，交给 libiamf 的 OBU 保持原样；扩展头或裁剪计数越过 `obu_size` 时报告无效数据。可伸缩声道元素交付 libiamf 重建的那一层，见[可伸缩声道元素](#可伸缩声道元素)。

**首个时间单元的定位**　[IAMF v1.1 §4](https://aomediacodec.github.io/iamf/v1.1.0.html#profiles) 和 [v2 §4](https://aomediacodec.github.io/iamf/v2.0.0.html#profiles) 都规定最后一个 mix presentation 结束描述符。目录的 `descriptor_bytes` 到此为止。读取器将这段完整前缀单独交给 libiamf。在省略时间分隔符的序列中，`source_byte_offset` 指向单元首个已识别的数据 OBU，跳过前导保留 OBU。

[IAMF v2 §5.1.1–2](https://aomediacodec.github.io/iamf/v2.0.0.html#standalone-descriptor-obus) 按位置区分两类 Metadata OBU。首个 mix presentation 之前的元数据计入描述符。在 Base-Advanced 及更高 profile 中，最后一个 mix presentation 后紧随的 Metadata OBU 可以开启首个时间单元。此时 `descriptor_bytes` 和首帧的 `source_byte_offset` 都指向该 OBU。IAMF v1.1 将类型 24 列为保留值。

每个交付帧的所有平面共用一个 `codec_valid` 区间。读取器在解码前逐个检查所选 presentation 的音频子流：起止裁剪之和至多为一帧，省略裁剪等同于两端为零，同一时间单元内各子流的起止值须分别一致。冲突时返回 `invalid_data`，定位到冲突 OBU 的字节偏移、元素及子流。已完成的帧仍可取出。其他 presentation 独占的子流不参与比较。

[IAMF 第 3.2 节](https://aomediacodec.github.io/iamf/v2.0.0.html)限定同一编码配置内的裁剪顺序。首裁可以跨越多帧，每个带首裁的帧之前都须整帧首裁。末裁只能出现在最后一帧。首尾裁剪可同时作用在一个帧上，裁剪之和等于帧长时交付空的有效区间。读取器按 IA 序列记录这一状态，`reset()` 或新建读取器时重新开始。

Ambisonics 描述符的诊断同时用于目录查询和解码。声道映射引用越界时给出 ACN 与子流索引；映射或投影矩阵的字节不足时指出具体截断字段。

流结束时，若 libiamf 已收到当前时间单元中所选 presentation 的部分音频帧而单元未完成（例如缺少最后一个必需子流），`finish()` 报告截断并列出缺少的子流；libiamf 自身会静默丢弃这样的单元。此前已完整解码的单元仍可 `pop()`。

诊断按阶段区分：`obu`（OBU 帧结构、超过 8 字节的 leb128 长度、越过 `obu_size` 的扩展头或裁剪计数、超过 2 MB 的 OBU、IA 序列头、元素引用未知编码配置、mix presentation 引用未知元素、截断的末尾 OBU 或时间单元）、`codec`（所选 presentation 中本构建不解码的编码、IAMF 不允许该编码的采样率、超出 profile 限制的编码配置）、`element`（元素数或声道总数超过上限，默认 28/28；单个元素超过 255 路；libiamf 重建的层不是所求的层；libiamf 拒绝的单元数据）、`binding`（见上）。失败后读取器保持失败状态，直至 `reset()`。

`ooa.iamf_reader` 使用 [自写 LPCM 码流](../../tests/fixtures/iamf_stream.hpp)：两个对象（不同频率与极性的音调）与一个立体声床，对象位置每帧先 STEP 再 INTER_LINEAR。测试验证四路信号逐样本等于写入值、元素与信号身份、交换子流顺序即交换对象身份；元素 ID 0 与位置参数 ID 0 的 PCM、位置、绑定，以及与元素 1 同场时身份互不重合；子块的样本区间与块内刻度；运动位置绑定为保留原子块时刻的大圆弧路径（半程的仰角高于两端仰角的线性插值，距离线性），STEP 位置绑定到换算后的样本（移动子块边界随之移动）；32 kHz 位置时钟上刻度 1 的边界落在样本 1，刻度 3 落在样本 4，1、7 字节及随机分块结果相同；恒定增益与线性动画增益各成为一条 dB 增益轨；布局代码 0–8 的声道元素按 IAMF 的子流顺序（耦合对在前，再是 C 与 LFE）写入、每个声道一个音调，各平面等于对应扬声器的音调并绑定到该角色，元素 mix gain 成为增益轨，双耳元素不绑定；整块与分块输入、`reset()` 后重放一致；序列头与 LPCM 编码配置带零长度或非零长度扩展头时与无扩展的解码结果相同，越界的扩展头被拒绝；完整结束、末尾 OBU 截断、最后一个必需子流缺失三种结尾，后两种报告截断且前三个单元仍可取出；立体声基础层加 5.1 增强层的元素默认交付 5.1 PCM，选择立体声回放时交付立体声 PCM；截断 OBU、超长 leb128、超限 OBU、无效的 mp4a 配置、IAMF LPCM 采样率 22.05 kHz、未知 profile、未知编码配置与元素引用、缺少 mix presentation、元素数与声道数超限、无效回放 sound_system 各返回确定的阶段与状态。

## 可伸缩声道元素

可伸缩声道元素由 1 至 6 层组成。第一层是下混后的基础声道组，后续每层增加一组声道。描述符目录的 `layer_layouts` 按码流顺序记录可选布局。读取器交付所选层的完整声道组，`IamfElementInfo::loudspeaker_layout` 标识实际交付的布局，PCM 顺序与同布局的单层元素一致。

[IAMF 7.2 节](https://aomediacodec.github.io/iamf/v2.0.0.html)优先选择与回放布局匹配的层，其次选择首个覆盖回放布局的层。覆盖要求水平、LFE、高度三个声道数分别达到目标，OOA 还检查底层声道数。所有层均缺少目标声道时，读取器选最高有效层。

**扬声器**　`IamfReader(config)` 与 `IamfReader(config, IamfPlayback::speakers)` 使用 `config.playback_sound_system`。IAMF 的编号 0–9 对应 BS.2051 系统 A–J，10–14 依次为 7.1.2、3.1.2、mono、9.1.6、7.1.5.4。含可伸缩元素的呈现遇到其他编号返回 `unsupported`。省略编号时，读取器以 9.1.6 选择最高层并校验实际布局。CLI 的 `inspect` 取最高层，`render` 根据输出布局选层。C 接口通过 `ooa_iamf_config` 的 `playback_sound_system_known` 与 `playback_sound_system` 提供相同的扬声器选层方式（ABI 1.5）。

**耳机**　`IamfReader(config, IamfPlayback::headphones)` 和 CLI 的 `render --target binaural` 按所选呈现内每个可伸缩声床的 [`headphones_rendering_mode`](https://aomediacodec.github.io/iamf/v2.0.0.html#headphones_rendering_mode) 选层。`iamf_presentation_support(bytes, config, IamfPlayback::headphones)` 使用相同规则检查描述符。

| 模式 | 解码层 | 耳机输出 |
| --- | --- | --- |
| 0 | 优先取码流里的立体声层，缺少时按立体声目标查找覆盖层 | OAR 输出立体声，跳过双耳滤波 |
| 1 | 最高层 | 声像固定在场景中 |
| 2 | 最高层 | 声像跟随头部转动 |

多种模式可以出现在同一呈现中。模式 0 和模式 1 或 2 各自用于不同可伸缩声床时，libiamf 的耳机布局分别选择各声床的层。此时 libiamf 内部也会创建双耳渲染器，读取器在配置前检查 48 kHz、每块 32 至 16384 样本的限制。交付给调用方的仍是渲染前的元素 PCM。ABI 1.130 起，C 读取器可在创建和重置时设置 `OOA_IAMF_HEADPHONE_LAYERS`，与 `playback_sound_system_known=1` 互斥。Python 传 `target="binaural"`。CLI 导出双耳时自动按元素选层。

[管线测试](../../tests/iamf_oar_pipeline_tests.cpp)让两组立体声和 5.1 分层信号组成四个呈现，以 337 字节分块重读。立体声输出按编码样本及 −6 dB 增益核对，5.1 的环绕声道按输出增益和去混公式核对。混合呈现另以独立播放的头锁声床加上立体声样本为参考，比较两耳输出和 Direct 的 255 个尾部样本。该对照中的头锁声床由同一 OAR 实现渲染。

固定补丁 [`scalable-layers.patch`](../../third_party/iamf/scalable-layers.patch) 修正 libiamf 2.0.1 的选层与重建：

- 选层：未精确匹配时，按水平、LFE、高度、底层的声道数逐项比较。
- output gain：7.2 节规定输出第 i 层时只对第 j 层（j < i）的混合声道乘以该层的 output gain，单独输出基础层时不加；libiamf 对每一层的 output gain 都加，与输出哪一层无关，单独输出基础层时也会放大。补丁只取所输出层之下各层的 output gain。
- recon gain：只有 `recon_gain_is_present_flag` 为 1 的层带 recon gain（3.6.1 节）。libiamf 对没有 recon gain 的层也以单位增益走平滑：7.2.3 节的交叉淡化把前后两帧的增益分别乘以 2·olen 点 Hanning 窗的后半与前半，而该窗的分母为 2·olen − 1，两半之和不为 1，每帧开头 olen 个样本的去混声道因此被缩小（frame/16 = 30 个样本内最多约 2.7%），无损编码的重建不再无损。补丁使没有 recon gain 的层不做这一平滑；带 recon gain 的层照 7.2.3 节计算。

`ooa.iamf_scalable` 以 7.1.4 源按附录 A2 的下混规则逐单元写出立体声、3.1.2、5.1.2、7.1.4 四层（24 位 LPCM，七个子流，各声道组内耦合对在前、环绕在顶层之前），六个单元的 dmixp_mode 依次为 4、5、6、4、0、1（w_idx 1、2、3、4、3、2），L2/R2 带 +3 dB、Ltf3/Rtf3 带 +2 dB 的 output gain（编码端相应衰减）。立体声、3.1.2、5.1.2、7.1.4 的回放布局各得到本层，5.1 得到 5.1.2，不设回放布局得到 7.1.4；每层与本地按 7.2.2 节由所传声道计算的去混结果相差小于 10⁻⁵，绑定为该布局的具名床，7.1.4 还原源信号（差小于 10⁻⁵）。7.1.4 层带 recon gain 时，Lrs、Rrs、Ltb、Rtb 逐样本等于去混结果乘以按 7.2.3 节平滑的增益（N = 7，olen = frame/16），其他声道不变，5.1.2 层的输出不受影响。mono 基础层加立体声层时，mono 回放得到 mono（中置床），其余得到 L2 与 R2 = 2·Mono − L2。只修正 output gain、未修正 recon gain 时，3.1.2 层的 L3/R3 在每帧开头与去混结果相差 0.0103。规范把 recon gain 留给有损编码，而 libiamf 无论编码都会应用，这里用 LPCM 隔离其计算。

## 扩展扬声器布局

[IAMF v2.0.0](https://aomediacodec.github.io/iamf/v2.0.0.html) 第 3.6.1 节用 `loudspeaker_layout` 15 表示扩展布局。一字节字段 `expanded_loudspeaker_layout` 给出 0–19 的扩展码（LFE、立体声各对、3.0、9.1.6、10.2.9.3、7.1.5.4 等布局或其子集），20–255 保留。扩展布局元素只有一层，扩展码位于该层的子流计数及可选输出增益之后。读取器将它记在 `IamfElementDescriptor::expanded_loudspeaker_layout` 与 `IamfElementInfo::expanded_loudspeaker_layout`，CLI 的 `audio_element` 与 `configuration` 行输出同名字段。

| 情况 | 结果 |
| --- | --- |
| 扩展码 0–15、18、19 | 按实际源平面绑定为具名声道床。OAR 直接接收对应布局 |
| 扩展码 16、17 | 底层后对 BtBL/BtBR 按位置和自定义身份绑定，其余声道使用具名角色。OAR 直接接收对应布局 |
| 单层扩展布局的子流数、耦合对数与布局或子流 ID 列表长度冲突 | 描述符阶段 `obu`／`invalid_data`，指出扩展码、预期和实际的子流数、耦合对数与 ID 列表长度 |
| 保留扩展码（20–255） | 所选 presentation 用到时 `element`／`unsupported`（libiamf 会静默丢弃该 presentation）；目录照常列出 |
| 多层元素含代码 15 | `element`／`unsupported`；目录照常列出层数与 `layer_layouts`，扩展码只在第一层为 15 时给出 |

[OAR v1.0.0](https://aomedia.org/specifications/oar/1.0.0/) 第 3.1.1.2 节规定各输入布局的声道顺序。下表列出 17 个辅助布局按 libiamf 交付的源平面及其在对应完整布局中的位置，索引从 0 起。10.2.9.3 和 7.1.5.4 同时可作[扬声器输出目标](#oar-渲染器)。

| 扩展码 | 布局 | 源平面 | 完整布局 | 完整布局内索引 |
| --- | --- | --- | --- | --- |
| 0 | LFE | LFE | 7.1.4 | 3 |
| 1 | Stereo-S | Ls、Rs | 5.1.4 | 4、5 |
| 2 | Stereo-SS | Lss、Rss | 7.1.4 | 4、5 |
| 3 | Stereo-RS | Lrs、Rrs | 7.1.4 | 6、7 |
| 4 | Stereo-TF | Ltf、Rtf | 7.1.4 | 8、9 |
| 5 | Stereo-TB | Ltb、Rtb | 7.1.4 | 10、11 |
| 6 | Top-4ch | Ltf、Rtf、Ltb、Rtb | 7.1.4 | 8、9、10、11 |
| 7 | 3.0ch | L、R、C | 7.1.4 | 0、1、2 |
| 9 | Stereo-F | FL、FR | 9.1.6 | 0、1 |
| 10 | Stereo-Si | SiL、SiR | 9.1.6 | 8、9 |
| 11 | Stereo-TpSi | TpSiL、TpSiR | 9.1.6 | 14、15 |
| 12 | Top-6ch | TpFL、TpFR、TpBL、TpBR、TpSiL、TpSiR | 9.1.6 | 10、11、12、13、14、15 |
| 14 | LFE-Pair | LFE1、LFE2 | 10.2.9.3 | 3、9 |
| 15 | Bottom-3ch | BtFC、BtFL、BtFR | 10.2.9.3 | 21、22、23 |
| 17 | Bottom-4ch | BtFL、BtFR、BtBL、BtBR | 7.1.5.4 | 13、14、15、16 |
| 18 | Top-1ch | TpC | 7.1.5.4 | 10 |
| 19 | Top-5ch | Ltf、Rtf、TpC、Ltb、Rtb | 7.1.5.4 | 8、9、10、11、12 |

[布局映射](../../src/iamf/channel_layout.hpp)同时用于场景绑定、OAR 输入和 CLI 呈现查询。Stereo-S 的环绕对位于 ±110°，Stereo-SS 的侧对位于 ±90°。Stereo-F 取前宽对 ±60°，普通立体声取前对 ±30°。C++ 宿主直接向 `OarRenderer::create` 提供声道元素时，`channels` 须与实际源平面数相等，例如 Top-4ch 填 4。数量冲突会返回 `invalid_argument` 和对应的元素 ID。

### 底层后方声道

[OAR 第 3.1.1.2、4.1.1.1 节](https://aomedia.org/specifications/oar/1.0.0/)给出 7.1.5.4 和 Bottom-4ch 的声道顺序及 B±135 的下混规则。坐标取自[固定版 liboar 的 7.1.5.4 表](https://github.com/AOMediaCodec/oar/blob/a7a5cc890ee088e71ff6dc13628e6e7fe74a1481/doc/loudspeaker_layout_channel_order.md#7154)。OOA 将声道名的四个 ASCII 字节按大端解释为 `custom_id`，两个布局使用相同的扬声器身份。信号 ID 仍取决于元素 ID 和该元素内的平面索引。

| 声道 | 7.1.5.4 平面 | Bottom-4ch 平面 | 角色 | `custom_id` | 方位、仰角、距离 |
| --- | --- | --- | --- | --- | --- |
| BtBL | 15 | 2 | `OOA_CUSTOM` | `0x4274424C` | +135°、−30°、1 |
| BtBR | 16 | 3 | `OOA_CUSTOM` | `0x42744252` | −135°、−30°、1 |

C++ 可将 `IamfFrame::scene` 交给 `EarRenderer`。目标中具有相同自定义身份的扬声器按身份直达。目标缺少对应声道时，严格模式报告 `missing_speaker`，开启 `adapt_bed` 后按位置分配。实测在 7.1.4 目标上，BtBL、BtBR 分别以单位权重到达同侧后方，元素增益另行应用。

C 宿主在目录与帧视图中看到的 `loudspeaker_layout` 为 15。`frame_element` 提供扬声器数组和信号 ID，底层后对的 `position_known` 为 1。直接渲染 IAMF 帧时调用 `oar_create`。通用场景路径通过 `frame_create` 复制平面、扬声器、信号和增益轨，再向 `OOA_SCENE_PROFILE` 渲染器提交新帧。扬声器适配需要 `OOA_SCENE_ADAPT_BED`。CLI 的 `programmes` 按 OAR 能力报告 `renderable`，`inspect` 的 `binding` 单独报告场景绑定结果。

### 完整布局与下混

IAMF 第 3.6.2.3 节规定耦合声道对在前，独立中置与 LFE 紧随其后。以下数字是 libiamf 交付的各平面在原始编码声道中的索引。固定的 [liboar `a7a5cc8`](https://github.com/AOMediaCodec/oar/blob/a7a5cc890ee088e71ff6dc13628e6e7fe74a1481/doc/loudspeaker_layout_channel_order.md) 直接消费此顺序。

| 扩展码 | 输入 | 子流数 / 耦合对数 | 交付平面的编码声道索引 |
| --- | --- | --- | --- |
| 8 | 9.1.6 | 9 / 7 | 2、3、14、15、6、7、0、1、4、5、8、9、12、13、10、11 |
| 13 | 10.2.9.3（系统 H，22.2） | 16 / 8 | 2、3、16、22、6、7、0、1、17、23、4、5、8、9、18、19、12、13、10、11、20、21、14、15 |
| 16 | 7.1.5.4 | 10 / 7 | 0、1、14、16、2、3、4、5、6、7、15、8、9、10、11、12、13 |

下混沿用固定版本的[声道矩阵](https://github.com/AOMediaCodec/oar/blob/a7a5cc890ee088e71ff6dc13628e6e7fe74a1481/src/renderer/ear/m2m_rdr.c)。下列权重均在元素与组增益之外。

- 9.1.6 到 9.1.6 逐路恒等。到 7.1.4 时，前宽对各以 √0.5 并入同侧前方与侧方，顶侧对各以 √0.5 并入同侧顶前与顶后。
- 10.2.9.3 到 9.1.6 时，BC、TpFC、TpBC 分别以 √0.5 送到后对、顶前对、顶后对，TpC 以 0.5 送到顶前和顶后四路，底层前三路并入对应的前方三路。LFE 输出为 LFE1 + √0.5 × LFE2。
- 7.1.5.4 到 7.1.4 时，底层前后对分别并入同侧前方与后方，TpC 以 0.5 送到顶前和顶后四路。
- 立体声与耳机模式 0 只使用全频声道。单独渲染 LFE 或 LFE-Pair 时两路输出均为静音。耳机模式 1 通过双耳滤波器处理低频输入。

**规范与实现的差异**　IAMF 第 7.2 节和 OAR 第 4.1.1 节对扩展码 8–12、14、15 描述了装入 22.2 并将 LFE1 复制到 LFE2 的过程。OOA 直接传递所声明的布局，9–12 按 liboar 的 9.1.6 子集处理。LFE-Pair 的两个独立单声道子流分别作为 LFE1 与 LFE2 交付和渲染。OAR 第 8.2 节的 22.2 到 9.1.6 矩阵将 TpFC 送到 FLc/FRc，两路 LFE 的系数均为 0.707。固定版本的实测矩阵将 TpFC 送到顶前对，LFE1 系数为 1。

### 扩展布局验证

[自写 LPCM 码流](../../tests/fixtures/iamf_stream.hpp)的 `expanded_layout_stream` 在每个编码声道 c、每个单元 u 的第 3 + 7c + u 个样本写入脉冲，幅度为 (4096 + 1024c)/32768，奇数声道取负。两单元均使用 −6 dB 元素增益。

- [读取器](../../tests/iamf_reader_tests.cpp)核对扩展码 0–19 在整块和随机分块下的每个平面、信号 ID 和绑定结果。20 种布局均核对扬声器身份和增益轨，扩展码 16、17 另核对底层后对的坐标和自定义 ID。24 路输入使用 Advanced-2。子流数、耦合关系或列表长度冲突，保留码 20 与 255，以及[多层组合](../../tests/iamf_scalable_tests.cpp)各有独立拒绝用例。
- [OAR 管线](../../tests/iamf_oar_pipeline_tests.cpp)核对 17 种辅助布局的六种扬声器目标与双耳输出。完整布局本身可作目标时，参考值按脉冲位置与增益独立计算，另与通用场景的 libear 具名声道床对照。其余目标用同一 liboar 渲染完整布局，只在对应位置送入脉冲。两类逐样本绝对差均小于 10⁻⁶。双耳对照使用耳机模式 1 与 `oar-direct`，每块 64 个样本，包含 255 个尾部样本。
- 三个完整布局分别核对上述下混路径的逐样本输出。10.2.9.3 与 7.1.5.4 的 41 路源信号分别检查六种扬声器目标的脉冲到达情况，并逐路单独渲染到双耳。LFE 和 LFE-Pair 另验证立体声与耳机模式 0 的静音。
- 混音用例将立体声主床与 3.0 辅助床叠加。辅助床取 −6 dB，输出增益在 480 个样本内由 0 线性降到 −12 dB。首尾分别裁去 7、13 个样本，逐样本核对左右合成、中置独立信号及其余声道的静音，绝对差小于 2×10⁻⁶。
- [C 宿主](../../tests/iamf_host_c_api_tests.c)核对 9.1.6、Top-4ch、Top-6ch、7.1.5.4 与 Bottom-4ch 的目录、帧视图、绑定状态、信号与 OAR 渲染结果。启用 libear 时，7.1.5.4 和 Bottom-4ch 的底层后对同时验证 C 视图重建后的扬声器适配。C++ 还验证自定义扬声器左右反序后的信号路由。[CLI](../../tests/cli_tests.py)核对 9.1.6、Stereo-S、Stereo-F、Top-6ch 和 Bottom-4ch 的 WAVE 逐路样本，以及保留扩展码的目录与渲染诊断。

## 采样率

IAMF 按编码规定采样率（3.13 节）：LPCM 为 16、32、44.1、48、96 kHz；FLAC 的 STREAMINFO 取 RFC 9639 第 9.1.2 节的常用采样率（8、16、22.05、24、32、44.1、48、88.2、96、176.4、192 kHz）；AAC-LC 取 AudioSpecificConfig 中 samplingFrequencyIndex 0–12 的采样率（7.35、8、11.025、12、16、22.05、24、32、44.1、48、64、88.2、96 kHz）；Opus 以 48 kHz 计时。读取器解码这些采样率，其他采样率在描述符阶段以 `codec` 阶段的 `unsupported` 拒绝，消息写明采样率与编码；`iamf_decoded_sample_rates(codec)` 列出各编码可解码的采样率。按 IA profile 的限制，同一 presentation 的元素共用一个采样率（两个编码配置须帧长与采样率相同）。

时间全部以元素采样率计：帧的起始样本与样本数、裁剪、参数子块的样本区间（参数块起点加 `floor(tick × 采样率 ÷ parameter_rate)`，参数时钟可与采样率不同）与贝塞尔控制点。libiamf 自身的渲染输出设为同一采样率，因此不经其重采样器；读取器交付的是重采样之前的元素 PCM。OAR 扬声器目标与通用场景渲染器按帧的采样率创建，双耳目标仍只接受 48 kHz。MP4 中 IAMF 轨的样本时长以 `mdhd` 时间刻度计，CLI 按帧的采样率换算后核对。

`ooa.iamf_reader` 以 16 kHz（16 位）、32 kHz（24 位）、44.1 kHz（16 位）与 96 kHz（32 位）的 LPCM 流验证：10 ms 单元，对象与立体声床的 PCM 逐样本等于源信号，1 kHz 参数时钟上第 3 个刻度的边界落在 `floor(3 × 采样率 ÷ 1000)`（44.1 kHz 时为 132.3 取 132），位置与增益据此绑定为场景帧；22.05 kHz 的 LPCM 被拒绝。`ooa.iamf_flac` 另以 8、44.1、96 与 192 kHz 的 FLAC 流验证无损解码，12 kHz 的 STREAMINFO 被拒绝。`ooa.iamf_oar_pipeline` 在 16、44.1 与 96 kHz 下把立体声床经 liboar 渲染到立体声，每个样本等于输入乘以 −6 dB 的 mix gain 与该时钟上的输出 mix gain（差值小于 2×10⁻⁶），双耳目标拒绝这些采样率；构建了 libear 渲染器时，对象的绑定场景与本地按同一时钟逐样本计算的 ADM 位置与增益渲染结果相差小于 10⁻⁶。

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
| 1.0（1） | M+000 C |
| 3.1.2（6） | L、R、C、LFE1、U±045 |
| 5.1.2（8） | 5.1 之后 U±030 |
| 7.1.2（10） | 7.1 之后 U±045 |
| 7.1.5.4（17） | 7.1 之后 U±045、T+000、U±135、B±045、B±135 |
| 10.2.9.3（24，系统 H） | M±060、C、LFE1、M±135、M±030、M+180、LFE2、M±090、U±045、U+000、T+000、U±135、U±090、U+180、B+000、B±045 |
| system-e（11） | 5.1.4 之后 B+000 |
| system-f（12） | C、M±030、U±045、M±090、M±135、U+180（仰角 45°）、LFE1、LFE2 |
| system-g（14） | 7.1.4 之后 M±025 |
| 双耳（2） | left_ear、right_ear |

顺序和方向取自 [liboar 布局表](https://github.com/AOMediaCodec/oar/blob/a7a5cc890ee088e71ff6dc13628e6e7fe74a1481/src/renderer/olr/object_audio_renderer/layout.c#L66-L154)。± 先正后负，方位角向左为正。M 为水平层，U 默认仰角 30°，B 为 −30°，T 为 90°。LFE 不带位置。9.1.6 取 liboar 的 `ck_oar_layout_916`（BS.2051 系统 H 的子集），方向与 liboar 对象渲染器 `layout.c` 中这些声道的位置相同，上层仰角 30°。liboar 与 BS.2051 把 ±60° 一对称为前左／前右、±30° 一对称为前中左／前中右；本库按方向给角色：±60° 为 `wide_left`／`wide_right`，±30° 为 `front_left`／`front_right`，与 E-AC-3 的 Lw/Rw 和 L/R 含义一致。输出名称保留 liboar 的通道标签（`M+060` 等），WAVE 声道掩码不能表达这一顺序，身份记在 sidecar。

- 对象元素按 OAR 对象输入（每元素 1 或 2 个对象）渲染。位置子块按适配器换算的样本区间裁到本帧，参数时钟可以与采样率不同；STEP 保持起值，线性动画在裁切点按原子块求值：极坐标方向沿最短大圆弧（与 liboar 在一段内的球面插值一致），距离与其他量线性。贝塞尔动画（增益与笛卡尔位置；极坐标位置按 3.9.5 节只有 STEP 与线性）按 7.5.3 节由本库求值：采样时刻本身是经过起点、控制点与终点的二次贝塞尔，按样本求出参数后取值，控制点相对时间为 0 时按 3.9.1 节为线性、忽略控制值。liboar 只能从子块起点接受贝塞尔，且以自己的取整放置控制点，被帧边界截断的子块无法原样交给它，因此增益逐样本以 dB 数组交给 liboar，笛卡尔位置在 liboar 每个位置更新单元的起点（即它取位置的样本）求值，作为该单元的 STEP。子块未覆盖整帧时返回 `unsupported`。
- 单层声道元素按 IAMF 布局代码 0–8 及[扩展码 0–19](#扩展扬声器布局)映射到 OAR 输入布局；场景元素按声道数映射到 0–4 阶。
- 每个元素各应用一次 mix gain（按子块，dB）与固定 gain offset。offset 使用 presentation 中未被元素 mix gain 或位置参数占用的最高 ID。第 i 个 sub-mix 的输出 mix gain（`output_mix_gains[i]`）仅作用于该组。liboar 至多接受两个 sub-mix，没有元素的组收到增益时返回 `invalid_argument`。
- 一帧先完成全部校验（元素、平面长度、增益与位置子块覆盖、对象数），再交给 liboar；被拒绝的帧不改变渲染器状态。liboar 在接收部分数据后出错时，渲染器拒绝后续调用直至 `reset()`。
- liboar 按“位置更新单元”取对象位置，并在单元内把增益从上一单元线性过渡到新值。扬声器目标默认单元为 1 个样本（`position_unit_samples` 为 0），位置变化晚 1 个样本生效；设为一整块时晚一块生效。双耳渲染器每块只取一次位置（块起点），块内运动不体现：`position_update_samples()` 报告一整块，要求更细粒度的配置在创建时以 `unsupported` 拒绝。
- 双耳渲染器只接受 32–16384 样本的块（超出时 liboar 会终止进程，因此在创建时拒绝），滤波器为 48 kHz，因此双耳目标只接受 48 kHz；扬声器目标不受这两项限制。
- 扬声器输出无延迟、无尾部。双耳输出的 `delay_samples` 为 0（响应从输入样本处开始，HRIR 主峰约在其后 102 个样本），`tail_samples` 取参与卷积的各元素尾长的最大值。Direct 为 255，Ambient 与 Reverberant 为 8191。实测超过 10⁻⁴ 的响应分别在第 252、8173、8174 个样本内结束。`drain()` 送入静音块，交付最后一帧之后的 `tail_samples` 个样本。
- 绑定为场景帧的 IAMF 内容（`IamfFrame::scene`）也可经通用场景渲染器得到[双耳输出](../rendering.md#双耳输出)，缺省使用 `oar-ambient` 滤波器，对象在 OBR 的虚拟扬声器之间摇移。
- 双耳配置取元素的 `binaural_filter_profile`。`headphones_rendering_mode` 为 0 的声道元素按 IAMF 规定渲染为立体声，不经双耳滤波器，也不计入尾部。

宿主构造的 `IamfFrame` 使用有符号 64 位样本时钟。位置与增益的线性和贝塞尔求值先计算整数样本间距，短区间的时间分辨率与其绝对时刻无关。位置更新单元在帧末按剩余样本截断。

`ooa.oar_renderer` 直接构造帧来验证渲染器，含 9.1.6 的 16 路名称、角色与顺序，各扬声器方向的脉冲以单位增益、正极性只落在对应输出，镜像方向逐路镜像，水平声源只在中层、仰角 30° 以上的声源只在上层，声像保持功率，+170°→−170° 经正后方、+30°→−30° 经中置、带仰角路径与独立计算的大圆弧参考逐样本对照，两个 sub-mix 只衰减第二组，被拒绝的帧之后与干净实例逐样本相同，与 mix gain 同 ID 的 gain offset 各应用一次，双耳块长与采样率限制，块内左→右→左与整块保持左侧的双耳输出相同；`ooa.iamf_oar_pipeline` 把自写 IAMF 流经适配器交给渲染器，并在构建了 libear 渲染器时与之对照；`ooa.installed_iamf` 在迁移后的安装目录中运行。结果见[验证记录](../VALIDATION.md#iamf-适配器与-oar-渲染)。

### 双耳混音与尾部增益

[IAMF 7.4.3 节](https://aomediacodec.github.io/iamf/v2.0.0.html#processing-mixpresentation-mixing)引用的 [OAR 第 5 节](https://aomedia.org/specifications/oar/1.0.0/#mixing_audio_elements)规定，元素渲染到目标布局后应用各自的增益和偏移，组内求和后再应用输出增益。令 $z_{i,e}[n]$ 表示元素 $i$ 在耳 $e$ 的单位增益渲染结果，$g_i[n]$、$d_i$ 和 $G[n]$ 依次为元素增益、固定偏移和子混音输出增益，单位为 dB。该子混音在样本 $n$ 的输出为

$$
y_e[n] = \sum_i z_{i,e}[n] \, 10^{(g_i[n]+d_i+G[n])/20}.
$$

[固定版本 liboar](https://github.com/AOMediaCodec/oar/blob/a7a5cc890ee088e71ff6dc13628e6e7fe74a1481/src/oar.c#L580-L624)的双耳路径在合并输入、卷积之前处理元素增益。`OarRenderer` 对含卷积的子混音按元素的 `mix_gain_parameter_id` 保留独立的输出增益。固定偏移与线性卷积可交换顺序，在输入端应用。元素和组输出引用同一参数时，两级增益各应用一次。宿主手工构造的帧若为同组内同一元素增益 ID 提供互相矛盾的值，返回 `invalid_argument`。

- 全组使用同一 ID 和内置滤波器时，liboar 完成双耳渲染，公共增益与组输出增益在卷积后一起生效。
- 多个 ID 共存或使用外部滤波器时，[混音器](../../src/iamf/binaural_mix.cpp)复用固定版 OBR 的布局、对象编码、头部旋转与 FFT。滤波系数取自 OBR 内置响应或宿主提交的数组。每个 ID 从首块起独立累积两耳的未来输出频谱，即使各条曲线暂时重合也保留各自的历史。相同阶数和滤波配置共用滤波器频谱。每个 ID 的当期频谱经逆变换，与前块的重叠部分相加后，才应用当前样本的元素和组输出增益。直达信号继续由 liboar 混音。
- 对单路输入，OBR 用两点单位信号给出每个球谐分量的起始系数，再从稳定状态读取目标系数。混音器按块内采样位置线性插值，运动阈值、初始方向和近场衰减沿用 OBR。按分区合并卷积计算时，每个增益 ID 的尾部、重叠区和生效时钟保持独立。

位置和头姿在输入时刻生效。滤波后的两级增益在有效区间内逐样本更新。有效区间为 `[begin, end)` 时，尾部沿用 `end - 1` 处的值，整帧裁剪、下一帧的前置裁剪与 `drain()` 均保持最近的有效电平。首个有效样本之前按 0 dB 处理。`reset()` 清空卷积历史、保持电平与头姿轨迹。

[滤波器测试](../../tests/binaural_filters_tests.cpp)用四个 ACN 0 脉冲和嵌入的响应系数核对三种滤波器、两个子混音的左右耳输出，覆盖共享和独立的线性、二次贝塞尔增益、固定偏移、末帧裁剪与完整尾部。[管线测试](../../tests/iamf_oar_pipeline_tests.cpp)将自写 IAMF 流与逐元素单位增益渲染后按公式求和的结果对照。21 个 480 样本块覆盖 32 kHz 参数时钟、双对象近场运动、头锁笛卡尔对象、声道床、两种滤波配置、头姿变化、增益分离与重合、重置和拒绝后的重试。

### 扬声器目标切换

工作线程可在相邻两帧之间调用 `OarRenderer::set_speaker_target(target, previous)`。保留最近一次成功渲染的整帧，含首尾裁剪。目标布局先用这一帧恢复末端的位置插值增益，再接收下一帧。预送的输出丢弃，播放时间和已交付的样本数保持不变。切换失败时原渲染器仍可继续使用。

切换后重新查询输出顺序并调整缓冲区。相同路数也可能表示不同的声道，例如 5.1 与 3.1.2。`set_speaker_target` 保持原有的解码层。需要更换解码层或呈现时，可使用[播放游标](#播放游标)。

单独驱动固定版本 liboar，逐平面比对声道、对象及 0–4 阶 HOA 输入，可检查封装的路由和增益。输入类型会影响实际出声的位置。该版本的 HOA 路径在 7.1.5.4 的 B±135 输出静音，声道路径在 system-g 的 M±025 输出静音。定向对象可以驱动这些位置。系统 F 的低频对位于第 11、12 路，系统 H 位于第 4、10 路。

### 播放游标

实验性 C++ SDK 的 [`IamfPlaybackCursor`](../../include/ooa/iamf_playback.hpp) 在工作线程串行读取一段 IA 序列。输入从序列头开始，包含完整描述符与本序列的时间单元。`open` 接受可回读的输入，`open_stream` 接受[单向字节流](#单向字节流换层)。游标接管读取函数，函数引用的文件或内存在游标存活期间须保持可用。MP4 宿主可按[样本项](#mp4-中的-iamf)组织连续的描述符与样本字节，另行处理编辑表。

| 操作 | 样本与状态 |
| --- | --- |
| `info()` | 返回呈现 ID、目标、各元素实际解码层、输出声道顺序、采样率、延迟及尾长。切换或跳转成功后重新获取。 |
| `read(limit, output)` | 按声道输出平面 PCM，每次交付一个时间单元中的有效片段，每声道最多 `limit` 个样本。整帧裁剪仍参与解码和渲染。`position()` 从首个有效样本的 0 开始，指向下一待交付样本。 |
| `select({target, id})` | 在当前位置切换呈现、目标及各元素的解码层。单向流限于打开时预选的配置。省略 ID 时沿用当前呈现，首次打开时选首个呈现。耳机按元素执行[耳机模式](#可伸缩声道元素)，使用各自的滤波配置和默认头姿。 |
| `seek(sample, selection)` | 可回读输入按目标呈现去除首尾裁剪后的样本序号定位。可省略选择参数以保持现有呈现和目标。恰好位于相邻两帧的边界时，目标样本属于后一帧。允许定位到有效区间的末端，超过末端返回 `not_found`。 |
| `drain(output)` | 读取返回 `end_of_stream` 后，一次交付从末个有效样本之后开始的完整余响，包括末帧裁剪区内的响应。余响单独计量，整段全裁、零尾长或已排空时返回 `end_of_stream`。 |
| `outputs()` | 依照打开时的顺序列出每组输出的 `IamfPlaybackInfo`。可回读输入只列出当前配置。 |
| `read_all(limit, outputs)` | 交付所有配置在同一有效区间的 PCM，按 `[配置][声道][样本]` 排列。与 `read` 共用读头，每次只推进一次。 |
| `drain_all(outputs)` | 到达末端后，按原顺序交付各组余响。各组按自己的尾长输出，零尾长组保留空项。所有组均无余响时返回 `end_of_stream`。 |

新旧呈现须保持采样率一致。切换后交付从序列头一直按新配置播放至此的结果，旧目标的余响和淡化由宿主另行安排。MP4 的 `roll_distance` 只覆盖编解码器预卷。游标还要保留去混权重、重建增益、参数时钟及双耳卷积历史。

#### 可回读输入

`open(size, read_at, selection, result)` 传入序列的字节数。`read_at(offset, buffer)` 按字节偏移填满缓冲区，失败时返回 `false`。重复读取同一区间须返回相同内容。

| 定位条件 | 使用的状态与成本 |
| --- | --- |
| 同一呈现和目标，位置在当前帧内 | 直接读取已渲染的 PCM。 |
| 当前帧内或其末端切到扬声器，呈现和各元素的实际解码层都相同 | 沿用活动解码器和读头。目标布局从检查点取得，或从序列头解出首帧核对。以前一帧恢复位置插值，再按新目标渲染当前帧。 |
| 目标和呈现 ID 均与检查点匹配，位置在保存帧起点或之后 | 保存帧内可向前或向后定位。跨帧时从下一单元解码和渲染到目标帧，预卷量取决于这段间隔。例如从呈现 A 切到 B 并保存 A，播放两秒后切回 A，只需补算这两秒涉及的后续帧。 |
| 其余定位，包括首次换层、首次换呈现和早于保存帧的跳转 | 从序列头预卷到目标帧，成本随目标位置增长。 |

游标最多保留一个检查点。成功更换解码器时，若原解码器已推进到第二个或更晚的时间单元且新旧两套状态均可播放，游标将原解码器连同渲染器保存。每套状态有独立的 64 KiB 输入缓冲、字节偏移、最近两个解码帧和当前输出。两者共用同一 `read_at`，相邻调用的偏移可向前或向后跳变。顺序读取只推进活动状态。检查点也占用对应解码器、渲染器及双耳滤波器的内存。准备另一个配置前先取用或释放检查点，最多同时驻留两套状态。准备失败时丢弃候选，原读头和未交付 PCM 继续有效。游标确认到达序列末端或 `read` 因读取、解码或渲染失败而终止时释放检查点。C、Python 和 CLI 沿用各自原有的入口。

[管线测试](../../tests/iamf_oar_pipeline_tests.cpp)以固定呈现和目标从头单独运行读取器及 OAR，逐样本对照帧内和帧间切换。覆盖带逐帧去混权重和重建增益的 24 位四层声床、四个呈现的耳机选层、整帧及部分首裁、末裁、8191 个双耳尾部样本和运动对象。检查点用例在两个呈现都读到序列中部后禁止回读前段，核对跨帧切回、保存帧内回退，以及目标子流缺失或后续读取失败时原呈现的继续播放。该对照验证选层、状态与时序，两条路径共用解码和渲染后端。[安装消费](../../tests/installed_iamf/consumer.cpp)另用侧方和后方两对信号在低层相消的素材，按原始信号核对 7.1.4 的十二路 PCM。

#### 单向字节流换层

`open_stream(read_next, selections, result)` 接受一组或多组互异的 `(目标, 呈现 ID)`。首项决定初始选择，省略 ID 时取码流首个呈现。后续项省略 ID 时沿用初始呈现。空列表和重复组合返回 `invalid_argument`。原有的双组重载 `open_stream(read_next, selection, alternate, result)` 也可使用，`alternate` 可只传目标。

以下示例同时读取呈现 42 的立体声与双耳输出，以及呈现 43 的立体声输出。随后将单路读取切至呈现 43。

```cpp
using ooa::OarTarget;
using Cursor = ooa::IamfPlaybackCursor;
const std::array<ooa::IamfPlaybackSelection, 3> choices{{
    {OarTarget::stereo, 42}, {OarTarget::binaural}, {OarTarget::stereo, 43}}};
ooa::IamfPlaybackResult result;
auto cursor = Cursor::open_stream(read_next, choices, result);
if (cursor) {
    std::vector<Cursor::Planes> outputs;
    result = cursor->read_all(128, outputs);
    if (result.status == ooa::IamfPlaybackStatus::ok)
        result = cursor->select(choices[2]);
}
```

`read_next(buffer)` 在工作线程顺序填入字节，返回实际写入的长度，允许短读和跨 OBU 分块。返回 0 表示序列结束，返回 `std::nullopt` 或超过缓冲区的长度会得到 `read_error`。只有 `open_stream`、`read` 和 `read_all` 调用读取函数。

各组共用一个 64 KiB 输入缓冲区。游标等所有组收齐当前[时间单元](https://aomediacodec.github.io/iamf/v2.0.0.html#profiles)所需的子流再交付 PCM。各组须有相同的采样率、帧长和逐单元首尾裁剪区间。发生冲突时，该单元返回 `unsupported`，读头停在上一单元的末端。任一路读取、解码或渲染失败都会终止整个游标的播放。

每组从首帧开始持续解码和渲染，包括全裁的预跳帧。即使多个配置共享子流，宿主也要为每组预留独立的解码器、渲染器、参数时钟、滤波历史和帧缓冲。`select` 只改变 `read` 与 `drain` 的输出选择，保留当前样本位置和 `outputs()` 顺序。选择列表外的组合或调用 `seek` 返回 `unsupported`，保留原选择。确认到达序列末端后，`select` 返回 `invalid_state`。此时可通过 `drain` 取最终所选组的余响，或通过 `drain_all` 取全部余响。两者共用一次成功排空的机会。

[管线测试](../../tests/iamf_oar_pipeline_tests.cpp)将四个呈现的五组输出与各自从头连续解码和渲染的结果逐样本对照。覆盖短读、帧内切换、混合耳机模式、整帧和部分预跳，以及末裁 301 个样本时的 0、255 和 8191 样本余响。另用 32 kHz 增益时钟核对交替单路和多路读取，检查采样率、帧长或裁剪冲突、缺少子流、输入中断与截断。该对照共用解码和渲染后端。[安装消费](../../tests/installed_iamf/consumer.cpp)每个时间单元改变三个独立立体声子流的到达顺序，按原始信号核对三组呈现的六路 PCM。另以 24 位 LPCM 码流核对从 7.1 切到 7.1.4 后的十二路输出。

### 双耳直达信号

[IAMF 3.6.1 节](https://aomediacodec.github.io/iamf/v2.0.0.html#loudspeaker_layout)的普通布局码 9 表示预制的左右耳信号，要求单层、单个耦合子流。读取器按 L、R 顺序交付两个平面，[声道重建补丁](../../third_party/iamf/scalable-layers.patch)为这对信号设置独立的输出索引。扩展码 9 属于普通布局码 15，表示 Stereo-F 扬声器对。

| 输入 | 双耳输出 | 场景绑定 |
| --- | --- | --- |
| 普通布局码 9 | 左右耳逐路直达 | 保留原生元素和信号，通用场景绑定报告 `unsupported` |
| 零阶场景元素（ACN 0） | 同一信号等幅送到两耳，见 [OAR 4.2.2 节](https://aomedia.org/specifications/oar/1.0.0/#rendering_audio_element_to_headphones_scene) | 零阶 HOA |

两种信号均保留元素与组增益，跳过头部旋转与滤波。纯直达节目延迟和尾长均为 0。混合节目由其余元素决定滤波尾长。[管线测试](../../tests/iamf_oar_pipeline_tests.cpp)用分耳脉冲核对增益、裁剪和头姿变化下的逐样本输出。[混合测试](../../tests/oar_renderer_tests.cpp)调换元素顺序，核对两种直达信号与对象的叠加及对象完整的 Direct 响应。

布局码 9 的渲染目标限于双耳。C 接口使用 `oar_create` 和 `OOA_BINAURAL`，CLI 使用 `--target binaural`。采样率与块长沿用双耳目标的限制。`programmes` 的 `renderable` 表示存在可用的 OAR 输出，`inspect` 的 `binding` 报告通用场景绑定。扬声器目标遇到该布局会返回 `unsupported` 和元素 ID。

## MP4 中的 IAMF

`read_iamf_mp4()`（`ooa/iamf_mp4.hpp`）按 IAMF 第 6 节读取 ISO 基础媒体文件：找到以 `iamf` 样本项描述的轨，取其每个样本项 `iacb` 盒中的描述符（configurationVersion 必须为 1），以及每个样本的文件偏移、大小、时长、解码时间与所属样本项——普通文件来自 `stts`、`stsz` 或 `stz2`（4、8、16 位字段，ISO/IEC 14496-12 8.7.3.3，4 位字段两个一字节、奇数个时末尾补半字节）、`stsc`（含样本描述索引）、`stco`/`co64`，分片文件来自 `trex`、`tfhd`（含样本描述索引）、`tfdt`、`trun`（含 default-base-is-moof 与旧式基址）。一个样本就是一个不带时间分隔符的时间单元，样本项的描述符之后接上该样本项连续样本的字节即为 `IamfReader` 可读的 IA 序列。6.2.2 节规定一个样本只关联一个样本项，所需描述符不同时须另立样本项，例如把不同配置的 IA 序列首尾相接；因此样本项改变处开始一个新的 IA 序列：`IamfMp4Sample::entry` 给出样本所属的样本项，`IamfMp4Track::entries` 依 `stsd` 顺序给出各样本项的描述符与文件偏移（`descriptors` 为第一个样本项的），`iamf_mp4_run_start()` 给出样本所在的同一样本项连续样本段的第一个样本。同一样本项在不连续的几段中出现时，每段都从它的描述符重新开始。edit 列表原样报告，`roll` 样本组按样本的实际归属报告（见下）。读取只把 `moov` 与各 `moof` 载入内存（各不超过 64 MiB），样本数受上限约束，每个盒的大小、条目数与样本数据范围都在文件内核对。每条轨都有摘要（`all_tracks`：在 `moov` 中的序号、轨 ID、handler 类型与样本项类型）；其他轨的样本表不解析，分片中其他轨的 `trun` 字段照常读过，以确定后续数据的位置。一条 IAMF 轨不可读（例如 `iacb` 版本 2、`iamf` 以外的样本项、样本描述索引没有对应样本项、`stsz` 与 `stz2` 并存或 `stz2` 字段宽度不是 4、8、16、样本数超限）时，摘要给出状态、文件偏移与原因，其他 IAMF 轨照常读取；分片中该轨自己的样本超出上限、样本描述索引没有对应样本项、带合成偏移或数据越过文件末尾时同样只使该轨不可读，其字段照常读过，后续轨的数据位置不受影响；没有可读的 IAMF 轨时，文件报告第一条 IAMF 轨的原因。

- 裁剪：音频帧 OBU 中的 `num_samples_to_trim_at_start/end` 是解码器必须执行的规则（IAMF 3.2 节），由 `IamfReader` 应用；MP4 样本时长不含末尾裁剪的样本（6.2.2 节），CLI 逐单元核对。有裁剪时须写 `elst`。默认导出按 OBU 裁剪，另可选择[电影时间轴](#电影时间轴)应用编辑列表。
- **媒体位置**　每个 `iamf` 样本项的 `data_reference_index` 从 1 起，须指向该轨 `dref` 中标为本文件的 `url ` 项。引用外部媒体时该轨报告 `unsupported`，引用越界时报告 `invalid_data`。普通与分片 MP4 的每个样本都须有数据，且全部字节落在同一 `mdat` 的载荷内。索引只读取盒结构和样本表。
- **时间**　IAMF 轨的合成时间等于解码时间（6.2.2 节）。轨内出现非零合成偏移（`ctts` 或 `trun`）或分片样本时间重叠时，该轨报告 `invalid_data`。视频轨可带正负合成偏移。首个 `tfdt` 可以大于零，后续分片可留出时间空档。C 接口 `iamf_mp4_locate` 按轨道时钟查询半开区间 `[decode_time, decode_time + duration)`，首样本之前、空档内及末样本结束起返回 `OOA_NOT_FOUND`。
- `roll` 样本组：6.2.2 节要求 Opus 与 AAC 的每个样本都属于 `roll` 样本组，距离等于编码配置的 `audio_roll_distance`。归属按 ISO/IEC 14496-12 8.9 读取：`stbl` 或各 `traf` 中的 `sbgp` 把样本映射到 `stbl` 的组描述（索引 1…0x10000）或本 `traf` 的组描述（索引 0x10001 起），`sbgp` 未覆盖的样本取版本 2 `sgpd` 的默认项（`traf` 中有则用它，否则用 `stbl` 的）。`roll_distance` 为样本所属组的距离（同一轨出现不同距离按无效数据拒绝），`roll_samples` 为属于该组的样本数。整条轨没有任何 `sbgp` 与默认项、只写了组描述时（libiamf 一致性素材的 MP4 即如此：`stbl` 或 `traf` 中一个版本 1 的 `sgpd`），每个 `stbl` 或 `traf` 中唯一的描述视为其全部样本的归属，`roll_implied` 为真；描述不止一条时不推定。其他映射之外的样本不属于该组，例如只在 `stbl` 中映射的分片文件没有归属，`roll_distance` 为空。
- **随机访问**　以样本 k 为目标时，从 `iamf_mp4_preroll_start(k, audio_roll_distance)` 返回的样本开始解码，丢弃 k 之前的帧（3.5 节）。LPCM 的距离为 0，Opus 为 −⌈3840／每帧样本数⌉。6.2.2 节要求组距离等于编码配置的 `audio_roll_distance`，缺少 `roll` 组时以编码配置为准。按轨道组距离定位的 `iamf_mp4_preroll_start(track, k)` 只在预滚动窗口中回溯，遇到样本项切换时以当前 IA 序列的段首为界。这是本库在样本项切换处的规则。

`IamfReaderConfig::start_sample` 按元素采样率给出。轨道时钟与采样率相同时可直接使用首个送入样本的解码时间。读取器按连续 PCM 样本计时，容器时间空档由宿主根据各样本的解码时间安排。CLI 默认按 OBU 的有效样本导出并报告时钟差异。

**分片验证**　[C 宿主](../../tests/iamf_host_c_api_tests.c)读取两条 IAMF 轨，第一条的分片时间重叠，第二条覆盖 `[312, 1272)` 和 `[1536, 2416)`。测试核对各边界与空档，从第二段预滚动一帧后核对末帧裁剪及三个信号的有效 PCM。[C++ 测试](../../tests/iamf_mp4_tests.cpp)另覆盖外部引用、跨盒样本和两种 `roll` 距离冲突（显式映射及推定归属）。冲突轨保留错误摘要，另一轨的元素、位置和 PCM 与原始序列一致。

`ooa.iamf_mp4` 用自写文件验证：同一份描述符与时间单元写成普通文件（`stco`、`co64`、每块两个样本、前面多一条非 IAMF 轨并用 64 位 `mdat` 大小）与分片文件（一个或两个 `moof`、default-base-is-moof 与旧式基址），也在 IAMF 轨之前或之后加一条视频轨，其样本带正（版本 0 的 `ctts`／`trun`）或负（版本 1）合成偏移，分片中 IAMF 轨的数据接在视频轨之后。读出的描述符与样本逐字节等于写入值，与单独封装的 IAMF 轨相同，解码结果（PCM、元素与信号身份、位置子块、时间与裁剪）与带时间分隔符的原始序列逐样本相同，样本时长与解码时间等于各帧的有效时长与起点；从每个样本开始解码的结果等于从头解码的对应帧；edit 照写报告；`roll` 组写在 `stbl`、各 `traf`（映射到 `stbl` 或本 `traf` 的描述）或版本 2 默认项中时距离相同、全部样本归属、预滚动起点相同，只写组描述（`stbl` 或各 `traf`）时同样如此并标为推定，只在 `stbl` 中映射的分片文件没有归属，部分映射只计入其样本；全部轨都有摘要，`iacb` 版本 2 的 IAMF 轨不可读时另外两条照常读取；6 个与 4 个样本的两条轨以每轨 4 个样本为上限读取时（普通与分片），4 个样本的一条照常读出，与不设上限时相同，另一条的摘要给出原因；`stz2` 的 4、8、16 位字段（五个 6 字节样本、五个 66 字节样本与上述样本）读出的样本与 `stsz` 相同，解码与原始序列相同；一条轨依次写入 presentations、同一组元素而床为 −6 dB 的描述符、只有床的描述符、再回到第一个样本项，共四段三个样本项（普通文件与每段一个 `moof` 的分片文件），每个样本的样本项与解码时间正确，每段在其样本项的描述符之后解码，结果等于该段 IA 序列单独从该段解码时间起解码，两个样本的预滚动不越过段首；多出一个无样本使用的样本项照常读取；非 MP4、没有 IAMF 轨、截断、样本数据越界、`stts` 与 `stsz` 不符、IAMF 轨的合成偏移（普通与分片，旁边有无视频轨）、`iacb` 版本 2、`mp4a` 样本项、没有对应样本项的样本描述索引（普通与分片）、`stz2` 字段宽度 12、`stsz` 与 `stz2` 并存、超出样本数或盒大小上限、读取失败分别返回对应状态，任意截断都不成功。

## Opus

libiamf 以固定的 libopus 解码 Opus 子流（IAMF 3.13.1 节）：每个子流是一路单声道或耦合立体声 Opus 流，解为 16 位后除以 32768。编码配置的 `pre_skip` 由音频帧 OBU 的起始裁剪表达，裁剪超过一帧时开头几帧整帧不交付；末尾的填充由最后一帧的末尾裁剪去掉。两者都按 3.2 节由 `IamfReader` 执行，帧的 `codec_valid` 给出有效样本区间。

随机访问按 3.5 节：要从第 k 帧（含 seek 目标样本的帧）输出，从 `iamf_mp4_preroll_start(k, audio_roll_distance)` 返回的帧开始送入，`audio_roll_distance` 为 −⌈3840／每帧样本数⌉，即 80 ms 的预滚动；`start_sample` 设为该帧的解码时间，丢弃第 k 帧之前的帧与目标样本之前的样本。预滚动到达流开头时，输出与从头解码相同；否则解码器状态在预滚动后收敛于从头解码的状态，但不保证逐样本相同（RFC 7845 4.6 节建议至少 80 ms 预滚动）。CELT 的频带能量按帧间预测，误差每 20 ms 约减 6 dB；SILK 的长时预测把误差带到后续帧，收敛快慢取决于信号。

`ooa.iamf_opus` 用固定的 libopus 自写码流验证，覆盖 CELT（2.5、5、20、60 ms 帧，单声道、立体声，受限低延迟应用的 pre-skip 为 120）、SILK（20、40 ms）与 hybrid（10、20 ms），每个包的 TOC 都核对编码模式：

- 裁剪：有效样本逐样本等于 libopus 解码同一批包后去掉 pre-skip 与末尾裁剪的结果；短于 pre-skip 的帧整帧不交付；CELT 输出与源信号在无偏移时误差最小（偏移 ±1、±24 个样本都更大）。
- seek：在流开头、预滚动刚好不到开头的第一帧、三个伪随机位置与最后一个样本处 seek，输出逐样本等于新建的 libopus 解码器从同一帧送入同一批包、丢弃同样样本的结果，长度与末尾裁剪不变。与从头解码比较：预滚动到达开头时相同；CELT 的预滚动至少把目标之后 200 ms 的误差能量减半，且这一段通过 Opus 一致性测试的 `opus_compare` 判据（质量不低于 0）；SILK 与 hybrid 只报告这一差别。
- MP4：同一码流写成普通与分片 MP4，`roll` 组写在 `stbl`、各 `traf` 或版本 2 默认项中，或像 libiamf 的一致性素材那样只写组描述（推定归属），读出的距离都等于编码配置的 `audio_roll_distance`、全部样本归属；解码结果与原始序列相同，按读出的距离预滚动后在开头附近、中间与最后一个样本处 seek，起始帧与原始序列的 seek 相同，输出逐样本相同。

[`ooa.iamf_opus_reference`](../../tests/iamf_opus_reference_tests.cpp) 使用 [`--with-codec-reference` 启用的 FFmpeg 9.0.2 测试前缀](../../third_party/ffmpeg/README.md#参考编解码器)，以 FFmpeg 自带的 Opus 解码器独立解码同一批包。测试按 IAMF OpusSpecific 请求两个输出平面，保证 HYBRID 的两路 CELT 延迟缓冲区均有存储。对单声道编码包，逐帧核对两路样本逐位相同后取一路。

从头解码与上述 seek 使用相同的预卷起点和裁剪范围。每段至少 480 个样本的输出须通过 RFC 6716 第 6 节的 `opus_compare` 判据（[移植](../../tests/fixtures/opus_compare.hpp)自 libopus 1.5.2，以 FFmpeg 输出为参考）。在 ±48 个样本内搜索最佳偏移。CELT 要求零偏移且信噪比至少 80 dB。SILK 和 hybrid 使用各自的重采样器，libopus 内置实现，FFmpeg 使用 libswresample。两者允许 ±3 个样本的偏移，在最佳位置要求信噪比至少 20 dB。

## FLAC

libiamf 以固定的 libFLAC 解码 FLAC 子流（IAMF 3.11.4 节）：编码配置的 `decoder_config` 是 FLAC 的 METADATA_BLOCK（首个为 STREAMINFO），每个子流是一路单声道或耦合立体声 FLAC 流，音频帧 OBU 携带一个 FLAC 帧。libiamf 为每个子流建一个 libFLAC 解码器，耦合子流使用 STREAMINFO 原样、单声道子流把其中的声道数改为 1；样本按 STREAMINFO 的位深除以 2^(位深 − 1) 换成浮点。FLAC 帧各自独立、没有预滚动，因此从任一时间单元开始解码与从头解码的样本相同。裁剪与其他编码一样由音频帧 OBU 的裁剪字段表达。

libiamf 2.0.1 的 FLAC 封装把整个音频帧复制进 libFLAC 每次请求的读取缓冲（8192 字节），不顾其大小，也不核对帧的声道数与样本数，超过 8 KB 的帧（例如 24 位立体声噪声）即写出堆缓冲区。固定补丁 [`flac-bounds.patch`](../../third_party/iamf/flac-bounds.patch) 让读取回调每次至多复制 libFLAC 请求的字节数，其余在后续读取中交付；声道数与所属子流的 STREAMINFO 不同或块长超过其缓冲的帧被拒绝，样本数多于编码配置帧长或与同一单元其他子流不同的帧被拒绝，耦合子流的 STREAMINFO 须为立体声、其余为单声道。libiamf 解码一个单元失败时只记日志并丢弃该单元、继续解析，后续单元会因此提前；读取器在一个单元的所需子流全部交给 libiamf 而未得到帧时，以 `element` 阶段的无效数据报告，字节偏移为该单元的起点。libiamf 交付一个单元后即返回，因此一次调用的字节中若在完整的单元之后还有下一个单元，前一个单元就是被丢弃的，即使 libiamf 在同一次调用中接着交付了下一个单元；这时下一个单元的帧不交付，诊断给出被丢弃单元的序号。

`ooa.iamf_flac` 用固定的 libFLAC 自写码流验证：每个子流单独编码，耦合对编为立体声 FLAC、其余编为单声道，共用首个子流的 STREAMINFO。FLAC 无损，独立的参考就是源信号本身：mono（16 位，960 样本帧）、立体声（16 位，480 样本帧，开头裁 100、末尾裁 77 个样本）、5.1（24 位，1024 样本帧）与 7.1.4（24 位，480 样本帧）的每个样本都等于源样本除以 2^(位深 − 1)，每个声道在 liboar 顺序中的平面上，源信号含音调、噪声段与正负满幅值；逐字节与随机分块输入、`reset()` 后重放、从第三个时间单元开始解码的结果与整块解码逐样本相同；描述符目录从 STREAMINFO 读出采样率与位深，presentation 可解码，绑定为具名声道床，其他采样率见[采样率](#采样率)。24 位立体声白噪声的 4096 样本帧（每帧约 24 KB）同样逐样本无损；960 样本的帧配 480 样本的编码配置、立体声 STREAMINFO 下的单声道帧都在完成首个单元的那次输入时以“libiamf 未从时间单元 0 解码出帧”报告，偏移为该单元起点；耦合子流的 STREAMINFO 声明 8 声道时 libiamf 不配置该 presentation。

## AAC

[原生解码器](../../src/aac/channels.cpp)按 [IAMF 2.0 §3.13.2](https://aomediacodec.github.io/iamf/v2.0.0.html#aac-lc-specific) 读取 `mp4a` 子流。每个音频帧提供一个 `raw_data_block`。耦合子流用 CPE 交付两路 PCM，其他子流用 SCE 交付一路，每路 1024 个浮点样本。通道身份来自 Audio Element OBU。首元素 PCE 中的布局字段只作解析。

[描述符](../../src/iamf/descriptors.cpp)要求 `objectTypeIndication=0x40`、`streamType=5`、`upstream=0`。AudioSpecificConfig 中对象类型为 2，采样率索引为 0–12（7350 至 96000 Hz），声道配置为 2，GASpecificConfig 的三个标志均为 0。帧长为 1024，`audio_roll_distance=-1`。选中超出范围的配置时返回 `unsupported`。

[频谱解码](../../src/aac/spectral.cpp)覆盖 11 个频谱码本、转义、脉冲和短窗分组重排。合成支持正弦与 KBD 长短窗、TNS、M/S、强度立体声和感知噪声替代（PNS）。每个子流维护独立的重叠和噪声序列。双侧 PNS 配合 M/S 时共享归一化噪声向量。强度立体声只根据显式的 `ms_used` 位反相。这两类输入与 FFmpeg 9.1 的输出存在差异，验证按[合成公式和声道相关性](../../tests/aac_lc_vectors.cpp)执行。

带内 DRC 信息只解析并跳过。SBR、PS、通道耦合元素 CCE、独立 LFE 元素和一个包内的多帧超出本实现范围。子流解码失败时，读取器拒绝当前时间单元，重置后重新接收输入。

**时间与裁剪**　原生合成每包交付一帧，向 libiamf 报告的附加延迟为 0。编码器的起始延迟和末尾填充由 IAMF 音频帧的 trim 表达，`codec_valid` 给出有效区间。按 §3.5 随机访问时，从目标前一帧开始送入，丢弃这一帧的输出以恢复 IMDCT 重叠。含 PNS 的频带随噪声序列的起点变化。

**验收**　[原生 AAC-LC 的 C 宿主](../../tests/iamf_native_aac_host.c)核对单声道、立体声、5.1、两种 MP4、预卷、错误恢复和独立子流的 PNS。在 Full 或显式指定 `--with-iamf` 的配置上启用 [`--with-codec-reference`](../SDK_BUILD.md#可选的-iamf-对照测试) 后，[AAC 参考测试](../../tests/iamf_aac_tests.cpp)用独立 FFmpeg 前缀产生和解码自写扫频包，分平面对比包含裁剪区的样本并检查有效输出与源信号的最佳偏移。

## 命令行

完整配置的 CLI 读取原始 IAMF 文件与 MP4 中的 IAMF 轨：`programmes` 列出全部 mix presentation，`inspect` 输出描述符与所选 presentation 每个时间单元的参数，`render --presentation ID --target LAYOUT` 经 OAR 渲染输出 WAVE 与 sidecar，命令与字段见[宿主接口](../HOST_API.md#iamf-原始文件)。被裁剪的输入样本先置零再渲染。默认导出每帧的有效样本和轨道结束后剩余的滤波响应。MP4 输入按 `--stream` 选择轨，报告另含容器时间线的核对。

`ooa.cli` 以自写的两节目文件验证：两个 mix presentation 共用对象元素 10 与立体声元素 20，presentation 1 在第 3 个单元把对象从 +30° 移到 +110°（参数更新），presentation 2 只含对象、位置取定义的缺省值 −30°，最后一个单元裁去 80 个样本。测试核对目录与 inspect 各行、两个 presentation 的 5.1 输出逐样本等于各自预期（对象与床落在各自扬声器，参数更新后对象转到左环绕）、9.1.6 输出的 16 路身份（对象与床落在 ±30° 一对，+110° 的对象在侧左与后左之间保持功率，其余输出为零）、导出长度为有效样本数、双耳输出在裁剪后的终点之后带 8191 个样本的尾部，以及不存在的 presentation、对 IAMF 使用 `--programme`、`decode`、`--base`、`--native-profile`、非 OAR 目标或流 1，对 E-AC-3 使用 `--presentation` 或 `binaural` 时的退出码。同一文件写成普通 MP4、分片 MP4 与前面多一条非 IAMF 轨的 MP4 后，渲染出的 WAVE 与原始文件逐字节相同，各单元的时间、裁剪与写出区间相同，`unit` 行的容器样本序号、解码时间与时长一致，`source_byte_offset` 指向文件中该单元的第一个 OBU；`--stream` 指向非 IAMF 轨或不存在的轨时报参数错误。

### 原始文件中的连续 IA 序列

按 [IAMF §3.4](https://aomediacodec.github.io/iamf/v2.0.0.html#obu-iasequenceheader) 和 [§5.2](https://aomediacodec.github.io/iamf/v2.0.0.html#standalone-iamf-configuration-changes)，后续非冗余序列头开启新序列，首套描述符须完整并标为非冗余。原序列的[冗余描述符](https://aomediacodec.github.io/iamf/v2.0.0.html#standalone-ia-sequence)保持已有状态。CLI 按 OBU 长度定位边界，跳过载荷内与序列头相同的字节。C 和 C++ 读取器每次处理一个序列，宿主在下一序列开始时重置或新建读取器。

`programmes` 和 `tracks` 读取首段目录。`inspect` 和 `render` 在首段选定呈现 ID，缺省取首个呈现，后续按该 ID 读取。各段可重排呈现、改变元素、编码配置和帧长，保持选中呈现的采样率一致。每段重新按输出布局选择声道层。`inspect` 取最高层。缺少选定 ID、采样率改变或所选呈现的时间单元残缺时报告文件字节位置，撤销暂存文件。

按 [IAMF §4](https://aomediacodec.github.io/iamf/v2.0.0.html#profiles) 与 [§5.1.2](https://aomediacodec.github.io/iamf/v2.0.0.html#standalone-iadata-obus)，同一序列中使用时间分隔符时，每个时间单元都以分隔符开头。读取器逐单元核对。省略分隔符时，音频帧之后出现的新参数、元数据或再次出现的音频子流 ID 标示下一单元的起点。保留 OBU 和冗余描述符沿用当前状态。

读取器按所选呈现检查音频子流的完整性和一致的首尾裁剪。只有参数或只有其他呈现音频的末单元会触发缺帧诊断。所选呈现音频完整时，末单元缺少未选子流或未选子流裁剪量不同，仍可交付所选 PCM。此结果只验证所选呈现。

- 每段输出一组 `sequence`、编码、元素、呈现和 `configuration` 行。`sequence.descriptor_offset` 和 `unit.source_byte_offset` 以文件开头为原点。`unit.unit` 在各段从 0 开始，`end.units` 是整份文件的时间单元数。
- OOA 沿用[样本项切换](#样本项切换)的媒体时钟。下一段的 `start_sample` 接在前段末帧的 `start_sample + codec_valid.end`，其中 `end` 为空时取帧长。首裁占用媒体时间，末裁从时长扣除。WAVE 只连接有效区间，`written` 分别给出媒体与输出样本位置。
- 每段独立初始化解码器、参数时钟和 OAR，元素 ID、参数 ID 相同也从本段的初始值开始。扬声器 PCM 依次拼接，双耳余响从下一段首个有效样本开始叠加，文件末尾写出剩余响应。

[CLI 测试](../../tests/cli_tests.py)将对象和立体声床、首尾各裁 8 个样本的 5.1 声床、原对象序列依次拼接。两种呈现均交付 12 个时间单元、3920 个有效样本，分别与独立分段的 5.1 输出和双耳响应叠加结果逐样本比较。另以 [24 位四层声床](../../tests/fixtures/iamf_scalable.hpp)验证 2.0、3.1.2、5.1.2、7.1.4 和耳机模式 0 的选层。2.0 和耳机输出逐样本等于码流中立体声子流的 24 位样本，7.1.4 十二路按源信号公式核对。

### 样本项切换

普通与分片 MP4 均可在同一轨中串接多个 IA 序列。[IAMF 6.2.2 节](https://aomediacodec.github.io/iamf/v2.0.0.html#isobmff-singletrack-basicencapsulationscheme)要求在描述符配置变化时使用新的样本项。`ooa render` 在首个实际样本项选定 presentation ID，各段沿用该 ID，允许呈现顺序、元素、输入布局和帧长变化。每段都须能渲染到指定目标，采样率须与首段一致。某段缺少选定 ID、切换采样率或目标与输入布局不兼容时，命令报告失败并撤销暂存输出。

`inspect` 和 `render` 按 [IAMF 6.2.5 节](https://aomediacodec.github.io/iamf/v2.0.0.html#iasampleformat)逐个提交 MP4 样本。样本内的 OBU 须完整，音频帧的首尾裁剪量须一致，时间分隔 OBU 仅用于原始序列。每个样本须交付所选呈现的一个时间单元。保留 OBU 可在音频帧之前或之后出现。读取器以已识别的时间单元数据定位，因此 `source_byte_offset` 可能晚于容器样本的起点。

OOA 按以下方式连接各段的有效 PCM。

- 元素配置相同且滤波时钟连续时沿用渲染器。元素配置或帧长改变时重建 OAR。双耳卷积要求前段最后一个样本与新段第一个样本均有效，否则重建 OAR。这样，全裁段的增益参数也与前段余响隔离。
- 旧渲染器从末帧有效区间的终点开始交付余响，先取帧内响应，再取排空响应。余响从下一段首个有效样本开始逐声道相加，段间时长只计有效样本。多段余响重叠时保留一份累计结果。整段都被裁掉时只保留此前的余响。上述衔接是 OOA 的导出策略。
- `configuration` 先于本段首个 `unit`，报告样本项、呈现和元素。渲染时另给出本段的 `tail_samples` 与 `position_update_samples`。`segment` 对应整份 WAVE，滤波参数取自首段。`unit.render.overlap_samples` 计入本单元有效区间与此前余响相交的样本数，按编辑前的 PCM 计算。`segment_end.exported_tail_samples` 是最后一个有效样本之后实际写出的余响长度。

[CLI 行为测试](../../tests/cli_tests.py)把带对象的两种呈现接到 5.1 声床，再复用首个样本项。中段颠倒呈现顺序，帧长从 480 改为 64，两端各裁 8 个样本。六路声床以独立生成的信号及各呈现增益逐样本核对。双耳以每段单独渲染后按有效长度叠加的 PCM 为参考，覆盖 Direct 与 Ambient、前段余响长于后段、末段全裁、非零分片起点和跨切换点的重复选段。该对照验证段间时序与信号叠加，双耳滤波算法由同一 OAR 实现提供。

### 电影时间轴

```sh
ooa render movie.mp4 --stream 1 --presentation 27 --target binaural --timeline movie -o movie.wav
```

显式 `--timeline movie` 用于普通或分片 MP4 中的 IAMF 轨，输出止于电影时间轴的终点。没有编辑表时输出各时间单元的有效 PCM。

- [IAMF 6.2.2 节](https://aomediacodec.github.io/iamf/v2.0.0.html#isobmff-singletrack-basicencapsulationscheme)规定，轨道时长包括帧首待裁样本，帧尾待裁样本在时长之外。每个样本项连续段按[第 6.2.5 节](https://aomediacodec.github.io/iamf/v2.0.0.html#iasampleformat)读取最后一个时间单元的音频帧，使用共同的末裁长度确定媒体终点。显式编辑选中已裁掉的帧首样本时，渲染报告冲突。
- 轨道采用连续解码时间。以首个解码时间为原点，将累计 PCM 终点换算到轨道时钟，接受向上或向下取整的刻度。每个样本项使用所选 presentation 的帧长，媒体时长按各连续段分别计数后累加。容器时间空档需要宿主调度。
- [公共 MP4 编辑实现](../../src/container/pcm_edits.hpp)按原速媒体区间处理重复、重叠和倒序选段。媒体起点用轨道时钟，段长用电影时钟。半开区间的两个端点都向上取整到 PCM 样本，起点的小数部分参与终点计算。含空编辑时，按累计电影时钟确定各段输出长度，空编辑写入静音。分片文件最后一个媒体段的时长为 0 时，播放至媒体终点。编辑表须选中至少一个媒体样本。
- OAR 按媒体顺序连续渲染一次。编辑作用于渲染后的 PCM，片段开头保留此前信号产生的滤波响应。重复选取同一段会写出相同的样本。双耳滤波器的固有尾长仍由 `tail_samples` 报告。
- 电影模式的 JSONL 以 `export_extent=movie_edits` 标识。每个 `unit.written` 列出它对输出的全部贡献，`source_sample` 是相对于轨道起点的媒体样本，`output_sample` 是电影输出中的位置。空档样本数见 `segment_end.silence_samples`。
- `end.container.edit_consistent` 核对单个媒体编辑。按首个解码时间、轨道与电影时基换算出的区间须恰好覆盖全部有效样本。片间时间空档或跨样本项的中间首裁会把有效区间分开，即使选段长度恰好等于有效样本总数，该项仍为 `false`。分片的开放编辑延续到媒体终点。无编辑、多项编辑、空编辑及缺少电影时基时为 `null`。
- `inspect` 和默认导出只报告编辑与有效样本的差异。逐单元的 `container.consistent` 仍按绝对解码时间与相对 PCM 起点核对，因此非零首个 `tfdt` 可使单元计入 `timeline_mismatches`，同时编辑覆盖全部有效样本。电影导出在执行编辑时校验时序与预跳过区间。

[CLI 行为测试](../../tests/cli_tests.py)使用两个样本项的布局 9 文件，逐样本核对三种时基下的空编辑、重叠和倒序选段，另验证首个分片时间非零的开放编辑、跨剪辑点的对象双耳响应、预跳过冲突和时钟漂移。

## 一致性素材

libiamf v2.0.1（提交 `63cafdd`）的一致性素材由 iamf-tools 按 `.textproto` 编码，并附 iamf-tools 对各 presentation 与布局的参考渲染，许可为 BSD 3-Clause Clear 与 AOM 专利许可。[语料清单](../../tests/corpus/iamf-conformance.json)记录 77 个文件（24 个原始序列、22 个 MP4、31 个参考 WAVE）的来源、提交、许可、大小与 SHA-256，[校验清单](../../tests/corpus/iamf-conformance-verify.json)用 `tools/verify_audio.py` 把安装后的 CLI 输出与参考渲染比较：

- `test_000409`：两个立体声 LPCM 元素，mix presentation 42 与 43 的元素 mix gain 不同；分别渲染到立体声，与各自参考比较，交换参考时两例都超出容差，说明选择确实改变输出；
- `test_000818`：Base-Advanced profile 的单极坐标与双极坐标对象，presentation 42 渲染到立体声与 5.1.4（sound system D，顺序与 OAR 的 5.1.4 相同）；
- `test_000809` 与 `test_000822`：Base-Advanced profile 的九个双极坐标对象元素与 Cart8／双 Cart8 对象元素，presentation 42 渲染到 9.1.6（sound system 13，顺序与 OAR 的 9.1.6 相同）。`test_000809` 的参考在满幅处削波（各中层声道约 0.4%–0.7% 的样本），按 `reference_saturates` 比较。两份素材的对象都在缺省位置，参考中可区分的声道是中置、±30° 一对与上层 ±45° 一对（其中左右互换的差别在 10⁻² 量级）；±60°、±90°、±135° 与上层 ±90°、±135° 各声道在参考中信号相同，它们的身份由 `ooa.oar_renderer` 按扬声器方向逐一验证。

参考为 16 位 PCM，容差为两个量化步长（最大绝对误差 6.2×10⁻⁵，RMS 3×10⁻⁵）。iamf-tools 与 liboar 同属 AOM 的实现，渲染算法可能同源，因此这一对照证明的是解码、presentation 选择、末尾裁剪、增益、声道身份与顺序的一致，不作为独立渲染算法的证据。`test_000409` 的普通与分片 MP4 和 `test_000818` 的普通 MP4 按同样的容差与参考比较，并与各自的原始序列渲染出相同的文件。素材不入库，CI 按清单下载并核对摘要。

Opus 素材 `test_000020`、`test_000023`、`test_000024`、`test_000035`、`test_000212` 与 `test_000216`（20、5、60 ms 帧，受限低延迟应用，单声道元素与五个子流的 5.1.2 元素，后两者两端都有裁剪）的参考渲染来自编码器的输入信号，不是同一批包的解码结果。[`tests/iamf_opus_conformance.py`](../../tests/iamf_opus_conformance.py) 因此采用 libiamf 自己对有损编码的规则（其 `run_decode_and_psnr_test.py`）：输出写成 16 位后，各声道对参考的 PSNR（峰值 65535）平均高于 30 dB；输出的声道数与长度与参考相同，偏移一个样本时 PSNR 下降。解码本身由 [Opus](#opus) 一节的独立参考对照验证。`test_000020`、`test_000023`（分片）与 `test_000212` 的 MP4 与各自的原始序列渲染出相同的文件。

AAC-LC 素材由 iamf-tools 以 fdk-aac 编码（起始裁剪 2048 个样本），参考渲染同样来自编码器的输入。[`tests/iamf_aac_conformance.py`](../../tests/iamf_aac_conformance.py) 按同一规则比较：立体声元素 `test_000076`（原始序列、普通与分片 MP4）与末尾另裁 576 个样本的 `test_000090`，立体声层下加 5.1 层的可伸缩元素 `test_000092`（分别渲染到 2.0 与 5.1），一阶与三阶 Ambisonics 场景元素 `test_000093`、`test_000094`（mono 模式，渲染到 2.0），以及 Base-Advanced profile 下 AAC-LC 立体声元素与 LPCM 5.1.2 元素各占一个 sub-mix 的 `test_000848`。libiamf 标为无效的 `test_000091`（`audio_roll_distance` 为 0）以该原因被拒绝，不写出文件。这些素材的编码器与 `ooa.iamf_aac` 所用的不同，因此也核对了另一种编码器延迟下的裁剪。

### 可伸缩声道与混合元素的剪辑边界

以下七个序列均选择 presentation 42，采样率为 48 kHz，每声道有效样本数为 240000。帧长、首尾裁剪量和预滚动距离取自对应的 [iamf-tools 编码配置](https://github.com/AOMediaCodec/libiamf/tree/63cafdd9b2d7bdba08cfeec2f008718198d7362e/tests)。

| 素材 | 编码与帧长 | 元素 | 首尾裁剪（样本） | 参考 PCM 对照目标 | 官方 MP4 对照目标 |
| --- | --- | --- | --- | --- | --- |
| `test_000036` | LPCM，512 | 立体声、5.1 两层 | 0 / 128 | 2.0、5.1 | 5.1 |
| `test_000226` | LPCM，1024 | 5.1.2、7.1.4 两层，默认去混参数与输出增益 | 0 / 640 | 7.1.4 | 7.1.4 |
| `test_000049` | Opus，2880 | 立体声、5.1 两层 | 312 / 1608 | 2.0、5.1 | 5.1 |
| `test_000086` | LPCM，64 | 一阶 Ambisonics 与可伸缩 3.1.2/5.1.2 | 0 / 0 | 2.0 | 2.0 |
| `test_000402` | LPCM，1024 | 5.1 与立体声 | 0 / 640 | 2.0、5.1 | 5.1 |
| `test_000087` | Opus，960 | 可伸缩立体声/5.1 与立体声 | 312 / 648 | 2.0、5.1 | 5.1 |
| `test_000123` | Opus，960 | 7.1.4 与三阶 Ambisonics | 312 / 648 | 2.0、7.1.4 | 7.1.4、双耳 |

**参考 PCM**　LPCM 的 2.0 和 7.1.4 由校验清单按上文容差比较。[`test_000226` 的两层](https://github.com/AOMediaCodec/libiamf/blob/63cafdd9b2d7bdba08cfeec2f008718198d7362e/tests/test_000226.textproto)均设 `recon_gain_is_present_flag=0`。重建增益与目标布局缺少匹配层时的选层规则由 [`ooa.iamf_scalable`](#可伸缩声道元素) 单独验证。Opus 的六项对照使用上文的 PSNR 与单样本偏移判据。

iamf-tools 的 5.1 WAVE 掩码 0x3F 将最后两路标为后置扬声器，CLI 按 BS.2051 系统 B 将 ±110° 两路标为 `surround_left` 和 `surround_right`。[`iamf_clip_boundaries.py`](../../tests/iamf_clip_boundaries.py) 单独核对 `test_000036` 与 `test_000402` 的原始序列、普通和分片 MP4，检查六路身份、采样率、帧数、最大绝对误差和每声道 RMS。每路输出须与同序号参考声道最吻合，整体 RMS 在向前或向后移动一个样本时须增大。

**官方 MP4**　[`iamf_mp4_equivalence.py`](../../tests/iamf_mp4_equivalence.py) 对每个序列的普通和分片 MP4 分别比较 WAVE 字节、单元时间线、样本时长、解码时间、edit 和预滚动组。七个序列共 16 组对照。`test_000123` 的双耳输出含 8191 个滤波尾部样本，双耳的对照范围为封装间一致性。

这三组 Opus 的分片 MP4 在首个 `tfdt` 中写入 312，唯一 edit 的 `segment_duration` 为 0。CLI 按音频帧 OBU 裁剪，渲染结果与普通 MP4 相同。脚本核对每个单元的 312 样本偏移，以及 `end` 行中对应的时间线差异数和 `edit_consistent=false`。

**跨分片边界**　这七个官方分片文件各含一个 `moof`。脚本按普通 MP4 的 `stsz` 划分原始序列，核对 `mdat` 内容及 CLI 报告的单元字节位置。每个序列自封装为一个普通文件和四个分片文件，分别按每单元、每七单元、末单元独立、循环 1 至 5 单元分片。共 35 组，`test_000123` 使用双耳目标，其余目标与官方 MP4 对照相同。

每个 MP4 样本对应一个时间单元，时长扣除末尾裁剪。普通文件的 `mdhd` 时长计入起始裁剪，`mvhd` 和 `tkhd` 时长均为有效样本数。edit 从起始裁剪处开始，长度为 240000。版本 2 的 `roll` 组描述显式覆盖全部样本。每份文件均须与原始序列渲染出逐字节相同的 WAVE，单元与写出区间相同，容器时间线差异为 0，edit 一致。

## 场景模型的缺口与消费者

对象元素映射到拥有型帧中的对象，位置与增益保留子块时间；布局代码 0–8 和扩展码 0–19 的声道元素映射到扬声器床；场景元素映射到 HOA 元素（ACN 分量与 SN3D 归一化）。OAR 渲染器直接消费适配器的帧；场景帧绑定可交给本库既有的 libear 渲染器，HOA 元素在其中按 BS.2127 的 AllRAD 设计解码（见[渲染](../rendering.md#hoa)），两条路径的对照见验证记录。

## 语料与可观测真值

测试使用自写 LPCM IAMF 码流：每个元素携带不同频率、极性或时段的可辨识信号，位置与增益参数块覆盖子块边界。真值来自写入的信号与参数本身：元素 PCM 与源信号逐样本相同，交换对象身份或偏移参数时间可被检出。外部素材取 libiamf 一致性素材中的 LPCM 用例（见上节），以清单记录来源与摘要，不进入仓库。
