# MPEG-H 3D Audio 的 MHAS 分包与场景检查

两种命令默认从裸 MHAS 流的第一个包头开始，每包输出一行 JSON。追加 [`--coded-stream N`](mpegh-mp4.md) 可检查单流 `mhm1` MP4 的样本边界。`inspect mpegh` 还可检查将配置与帧分开存放的 `mha1` 轨。MPEG-2 TS 和 IEC 61937 突发数据需先提取其中的 MHAS 字节。

| 命令 | 适用输入 | 检查内容 |
| --- | --- | --- |
| `ooa streams inspect mhas INPUT` | 从已知包边界开始的任意片段 | 包头、声明长度、标签取值和部分控制字段 |
| `ooa streams inspect mpegh INPUT` | 各音频流带初始配置的连续序列 | 分包检查、解码器配置目录、场景信息、帧与配置及裁剪的关联、预卷索引。可加 [`--metadata hex`](#oam-与-hoa-原始载荷) 提取扩展载荷 |

包数按传输包统计。配置包、音频帧包与场景信息包分别对应类型 1、2、3。一个访问单元可以同时带主流和多个子流的音频帧包，包数无法直接换算为 PCM 样本数或播放时长。同步包为可选项，包内的同步字节属于当前载荷。[ATSC A/342-3:2026-04 §5.2](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=12) 与 [Fraunhofer IIS 的 IEC 61937-13 说明](https://github.com/Fraunhofer-IIS/iec61937-13/wiki/Readers-guide-to-IEC61937%E2%80%9313) 分别说明了流封装与访问单元的组成。

[提示音 PCM 提取](mpegh-earcon.md)单独处理裸流及 `mhm1` 轨道的标签 2049。该标签的类型 17 包可标记提示音序列结束，独立于主节目裁剪。

## 包头与标签

[分包器](../../src/mpegh/mhas.cpp)按 ISO/IEC 23008-3 第 14 节的字段顺序，从最高位开始读取。每个字段采用 `escapedValue` 编码。当前段全为 1 时继续读下一段，最多三段，各段的无符号值相加。位宽见[公开包头示例表 3](https://data.epo.org/publication-server/rest/v1.2/publication-dates/2025-10-22/patents/EP4430601NWB1/document.pdf#page=60)，求值规则见 [ETSI ES 201 980 V4.3.0 表 8C](https://www.etsi.org/deliver/etsi_es/201900_201999/201980/04.03.00_50/es_201980v040300m.pdf#page=32)。

| 字段 | 各段位宽 | 编码上限 |
| --- | --- | --- |
| `MHASPacketType` | 3、8、8 | 517 |
| `MHASPacketLabel` | 2、8、32 | 4,294,967,553 |
| `MHASPacketLength` | 11、24、24 | 33,556,477 字节，仅计载荷 |

包头长 2–15 字节，载荷从下一字节开始。载荷字段和类型编号见 [ISO/IEC 23008-3:2019/Amd.1 表 220、223](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=11)，标签约束见 [ISO/IEC 23008-3:2026/FDAM 1 表 229](https://standards.iteh.ai/catalog/standards/iso/18520d32-7c8b-4c00-a56c-4203e4477872/iso-iec-23008-3-2026-amd-1)。

| 类型 | 标签范围 | `inspect mhas` 的载荷检查 |
| --- | --- | --- |
| 6 同步 | 0 | 恰好一个字节 `A5`，完整包为 `C0 01 A5` |
| 1 配置、2 音频帧、3 场景信息 | 主流 1–16，子流 17 起 | 至少一个字节 |
| 7 同步间隔 | 0 | `escapedValue(16,24,24)` 占 2、5 或 8 字节 |
| 9/10 CRC16、CRC32 | 保留原值，关联到后续包 | 分别为 2、4 字节 |
| 14 缓冲区信息 | 保留原值 | 仅含存在位和对齐位时为 1 字节，附带 `escapedValue(15,24,32)` 时共 2、5 或 9 字节 |
| 15/16 全局 CRC16、CRC32 | 0 | 保护范围头占 1 字节，总长分别为 3、5 字节 |
| 0 填充、11 描述符 | 0 | 按声明长度定界 |
| 12 用户交互、13 响度与动态范围控制 | 1–16 | 按声明长度定界。主节目解码时可启用[带内用户交互](mpegh-main.md#带内用户交互) |
| 17 音频裁剪、22 响度 | 1 起 | 按声明长度定界 |
| 20/21 PCM 配置与数据 | 2049 起 | 按声明长度定界 |
| 其他类型 | 保留原值 | 按声明长度定界 |

## 配置与信号组

`inspect mpegh` 在配置包的 `config` 字段中给出以下信息。

- `profile_level` 保留主配置的 8 位原值。11–15 对应 LC 第 1–5 级，16–20 对应 [Baseline 第 1–5 级](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=68)。[原生解码器](mpegh-main.md#baseline-profile)按第 1–4 级的资源和工具限制处理声床与对象。
- `config_extensions` 中的 [类型 7](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libSYS/include/FDK_audio.h#L443)表示 [`CompatibleProfileLevelSet()`](https://cdn.standards.iteh.ai/samples/79147/1d6f42f4b1e445aca4417969eb5fa0dd/ISO-IEC-23008-3-2019-Amd-2-2020.pdf#page=11)。首字节的高四位为项目数减一，低四位[保留为零](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=50)。随后每项占一个字节，共 1–16 项。解析器核对总长度并为频域解码保留最低的 Baseline 兼容级别。主配置字段和 MP4 的 `mhaC` 仍按原值核对。
- `sample_rate` 为 USAC 配置采样率，单位 Hz。支持表索引和索引 31 后的 24 位显式值。`frame_length_index` 是 `coreSbrFrameLengthIndex`，`receiver_delay_compensation` 是接收端延迟补偿标志。解码输出还受重采样、预卷和裁剪影响。
- `reference_layout` 为参考扬声器布局。`groups` 按码流顺序排列，数组下标为信号组 ID。组内的 `signals` 对类型 0、1、2、3 分别表示声道数、对象信号数、SAOC 传输声道数、HOA 传输声道数。声道组省略 `layout` 时沿用参考布局，SAOC 组的 `layout` 表示显式下混布局。[ISO/IEC 23008-3:2019/Amd.1 表 14](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=5)
- `elements` 包含单声道元素、声道对、LFE 与扩展元素。检查器按 1、2、1、0 累加编码信号数，与各组信号数之和核对。`element_extensions` 和 `config_extensions` 按出现顺序列出扩展类型，载荷以各自字节长度为界。检查器列出对象元数据和 HOA 的声明。解码时可在[同一节目](mpegh-main.md#对象与-hoa-联合输出)中读取[低延迟对象](mpegh-main.md#低延迟对象元数据)与[声场](mpegh-main.md#固定环境声场)。非零 `qceIndex` 的四声道元素超出当前范围。[扩展语法与类型表 23、75](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=6)

布局的 `speaker_count` 包含低频声道和镜像声道。参考布局与源信号数量可以不同，例如 7.1.4 参考布局可配有一个显式双声道组和一个对象组。声道组的信号数须与该组实际使用的布局一致。声道对第二路启用移位时，在首路占位后跳过 `shiftChannel1 + 1` 个空位，目标仍须落在本信号组内。[ISO/IEC 23008-9:2023 §5.3.3](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=17)

| 布局 `type` | 字段与范围 |
| --- | --- |
| 0 | `cicp` 为布局编号，当前识别 1–7、9–20 |
| 1 | `speakers` 按码流顺序列出 CICP 扬声器编号，当前识别 0–10、13–42 |
| 2 | `positions` 每项含 CICP 扬声器编号，或以度为单位的 `azimuth`、`elevation` 和低频标志 `lfe`。正角朝左、朝上。`symmetric` 为真时另含方位角相反的镜像扬声器。[主节目解码](mpegh-main.md#灵活声床)接收可精确映射至受支持 CICP 扬声器的布局 |
| 3 | 供稿模式，仅有数量。用作参考布局时限单个继承此布局的声道组 |

布局字段依据 [ISO/IEC 23008-9 §5.2](https://cdn.standards.iteh.ai/samples/81584/e2422559713e4808b1cfd32c478a612c/ISO-IEC-23008-9-2022.pdf#page=15) 和 [ISO/IEC 23091-3](https://cdn.standards.iteh.ai/samples/73413/31689288a99444fd9faff17a2d49bb6f/ISO-IEC-23091-3-2018.pdf#page=8) 的编号体系。字段边界可对照 [MediaInfoLib 的 MPEG-H 解析器](https://github.com/MediaArea/MediaInfoLib/blob/master/Source/MediaInfo/Audio/File_Mpegh3da.cpp)。

## 场景与帧

独立场景包和配置扩展 3 都可提供 `scene`。主流的 MAE 目录包含场景 ID（可选）、组、切换组、预设和数据集类型。组的 `members` 为元数据元素 ID，连续范围展开为逐项 ID。切换组列出成员组 ID 和默认组。子流给出首个元数据元素的偏移与最大可用 ID。信号组和 MAE 组分别编号。[ATSC A/342-3 §4.2](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=8)

同一切换组的成员须允许开关，并使用一致的增益和位置交互范围。检查器在主流配置可确定的元数据 ID 范围内核对成员是否覆盖完整信号组，跨流和 SAOC 映射待核对。场景内的数据集类型须唯一。检查器分别核对基础预设与下混条件的引用、互斥关系和控制权限。[ISO/IEC 23008-9:2023 §5.31](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=44)

检查器按码流顺序列出 MAE 声明。以下位宽按高位到低位排列，数值保留无符号原码。

- 组的 `allow_gain`、`allow_position` 为真时分别输出 `gain_limits`、`position_limits`。增益范围占 6+5 位。位置范围依次为方位 7+7 位、仰角 5+5 位、距离因数 4+4 位，每对先下限再上限。
- 预设的 `conditions` 为基础条件。数据集 8 声明特定下混时，`downmixes` 中每项含下混 `id` 和对应的整套 `conditions`。条件的 `reference_id` 默认指向组，带 `switch_group: true` 时指向切换组。
- 条件的 `on` 为真时，`disable_gain`、`disable_position` 分别标明是否禁用用户的增益与位置调整。作者可独立给出初值 `gain`（8 位）和 `position`（方位 8 位、仰角 6 位、距离因数 4 位）。原码 0 会保留，缺省的初值省略对应键。检查结果只描述控制声明，实际下混选择和 PCM 处理由消费端决定。

每组连续 16 个标签对应一路流。主流使用 1–16，第一子流使用 17–32，依次类推。检查器最多跟踪 128 路。每个配置包替换本路的配置和场景关联。同一路中，场景、裁剪和音频帧须使用当前配置的完整标签。各路可交错出现。[SBTVD TV 3.0 音频指南表 A.2](https://forumsbtvd.org.br/wp-content/uploads/2026/08/SBTVD-TV3.0-OG-04-Audio-Coding.pdf#page=15)

- 帧的 `config_offset` 和可选 `scene_offset` 为 MHAS 字节流内的包头偏移。MP4 输入按选定轨道的样本编码顺序串接计数。内嵌场景指向配置包。帧首位 `independent` 表示 USAC 独立性。
- 类型 17 包的载荷长度固定为 2 字节，分包器从包头即可拒绝错误长度。标签 1–2048 的类型 17 包中，`truncation` 同时出现在本包和下一同标签帧中。`active` 为真时，`samples` 表示裁去的样本数，`from_begin` 为真表示裁去开头，否则裁去结尾。等待该帧时再次配置本路或重复裁剪会报错。[Bleidt 等，MPEG-H 传输与裁剪，图 29–33](https://www.iis.fraunhofer.de/content/dam/iis/en/doc/ame/Conference-Paper/BleidtR-IEEE-2017-Development-of-MPEG-H-TV-Audio-System-for-ATSC-3-0.pdf#page=20)
- 类型 9、10 的 CRC 标签必须与紧邻的下一包一致。CRC 数值和全局保护范围待验证。

## 帧内采样区间

当帧长索引为 1 且 LC 或 Baseline 级别与采样率能唯一确定输出时，帧事件的 `timing` 报告重采样后的 `sample_rate`、完整帧长 `frame_samples` 和裁剪后保留的区间 `[first_sample, first_sample + samples)`。该区间来自码流声明，独立于解码器延迟和容器编辑。预卷访问单元用于恢复历史，帧时长只计算当前帧。

[ISO/IEC 23008-3:2015/Amd.3 表 P6](https://cdn.standards.iteh.ai/samples/69561/9e4bc9ef062c4c428c390fac68e2fcc2/ISO-IEC-23008-3-2015-Amd-3-2017.pdf#page=15)规定了各级别的采样率与重采样比。LC 和 Baseline 第 1–4 级在 48、32、24、16 kHz 下，每帧分别对应 48 kHz 输出的 1,024、1,536、2,048、3,072 点。第 5 级的部分频率有两种合法输出率，此时省略 `timing`。可推导帧长时，生效的裁剪量超出完整帧长会报错。

在 48 kHz LC 或 Baseline 主节目中，[长窗、过渡窗和八短窗](mpegh-main.md#长短窗切换)的 `frame_samples` 均为 1,024。检查器从配置和裁剪包计算区间。解码器在合成时核对窗序列，再取出区间内的 PCM。整帧裁剪后 `samples` 为零，解码器仍保留末窗算术上下文和重叠样本。

## 预卷索引

首个解码元素声明扩展 3（AudioPreRoll）时，检查器从第一帧起检查其存在位。声明使用空配置、逐帧显式长度、单段载荷。帧携带该扩展时输出 `preroll`，按 [ISO/IEC 23003-3:2020 表 71](https://previewnorm.com/iec/ISO%20IEC%2023003-3-2020%20PDF.pdf#page=61) 读取以下内容。

| 字段 | 含义 |
| --- | --- |
| `config_bit_offset`、`config_bytes` | 预卷内嵌配置的起始位和字节数。长度为零时省略配置，偏移记为零。内嵌配置单独检查，外层帧仍关联当前 MHAS 配置包 |
| `apply_crossfade` | 码流指定的交叉淡化标志 |
| `frames` | 按解码顺序列出每个前置访问单元的 `bit_offset`、`bytes` 与 `independent` |

两类位偏移都相对于**当前音频帧包的载荷首位**，可从非字节边界开始。读取时先限制整个扩展的长度，再分别限制配置和前置访问单元。首个前置访问单元须独立，内层禁止递归预卷。LC 及其 Baseline 子集最多带一个前置访问单元。[ISO/IEC 23008-9:2023 §5.3.6、5.4.5、5.10 和 5.34.2.9](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=18)

例如，测试向量中内嵌配置从第 15 位开始，长 9 字节，首个前置访问单元从第 107 位开始，长 2 字节。索引可用于截取前置码流。解码器启动延迟、交叉淡化和可听首样本仍需 PCM 验证。

## OAM 与 HOA 原始载荷

```sh
ooa streams inspect mpegh program.mhas --metadata hex
ooa streams inspect mpegh movie.mp4 --coded-stream 1 --metadata hex
```

`--metadata hex` 按编码顺序提取对象元数据（OAM，扩展类型 5）和高阶 Ambisonics 数据（HOA，类型 7）。支持裸 MHAS、[普通和分片 MP4](mpegh-mp4.md) 的单流 `mha1`、`mhm1` 轨。仅启用该选项时，音频帧的 JSON 行增加以下字段。

| 字段 | 含义 |
| --- | --- |
| `metadata_au` | 每路流从 0 连续编号的外层 AU，按裁剪和电影编辑前的顺序计数。跳过 AudioPreRoll 内嵌帧 |
| `metadata_fragments` | 当前 AU 的非空片段。每项含 `type`、`index`、载荷首位 `bit_offset`、字节数 `bytes` 及起止标志 `start`、`end` |
| `metadata_payloads` | 当前 AU 收齐的数据块。每项含 `type`、`index`、首末帧号 `first_au`、`last_au`、非空片段数 `segments` 及拼接后的十六进制原始字节 `hex`。本帧无完成项时为空数组 |

`index` 按当前配置中同类型扩展的声明顺序从 0 编号。每路流中的各元素分别拼接。同一路重发配置时，标签和配置字节都相同才能延续未收齐的块。分段标志 `10`、`00`、`01` 分别表示首片、中间片、末片，`11` 或未启用分段表示单片完整块。元素缺席或显式长度为零时，码流[省略起止位](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L2453-L2478)，保留待续片段。

**从文件回读。** 从 `8 × B + bit_offset` 起按高位在前读取 `8 × bytes` 位，可跨字节边界。帧体字节起点 `B` 在裸 MHAS 为 `offset + header_bytes`，在 `mhm1` 为 `packet_file_offset + header_bytes`，在 `mha1` 为 `mp4_offset`。片段只含载荷，排除长度和起止位。见[原文件逐位对照](../../tests/mpegh_mp4.py)。

**前置声道。** [提取器](../../src/mpegh/stream.cpp)按配置顺序读至最后一个 OAM 或 HOA，按字节数跳过 FILL。声道元素带 16 位长度时，按声明的位数跳过。省略长度时，只有目标扩展之前的声道需要[频域解码模块](../SDK_BUILD.md#mpeg-h-fd)。

- [频谱解析器](../../src/mpegh/cpe.cpp)按传输顺序读取 SCE、CPE 和 LFE，保留算术编码、窗序列与预测历史。范围为 LC 与 [Baseline](mpegh-main.md#baseline-profile) 第 1–4 级、48 kHz、每帧 1,024 点。各级前置核心信号上限依次为 5、9、16、28。Baseline 第 3 级另有 24 路的纯 SCE 对象模式。实际工具须在[频域读取器](mpegh-main.md#原生读取器)的支持范围内。这里的频谱只用于定位扩展。
- 解析无长度的前置声道时，每路从独立帧开始。更换标签或配置后重新建立历史，同标签且配置字节相同的重发沿用已有历史。AudioPreRoll 内嵌配置须与外层相同。冷启动时如有前置帧，先读取其中的前置声道。连续读取时沿用实际前驱。内嵌帧的载荷独立于外层拼接。

**失败处理。** 当前构建无法解析前置声道、遇到未知前置扩展、数据截断或分段顺序错误时，命令退出码为 1。未完成的块遇到标签或配置切换、输入结束仍缺末片时也返回 1。保留此前输出的行，省略出错帧的整行。只有收齐的数据块才输出 `hex`。各路的配置、定位记录、前置声道状态与待交付载荷合计上限为 64 MiB。

**时序。** [ISO/IEC 23003-3:2020 §6.2.4](https://www.iso.org/standard/76385.html) 要求独立帧中的扩展可独立解码。检查器保留 `independent` 和容器的 `mp4_sync`，即使续片位于下一个 `moof` 的同步样本，也按输入顺序提取。收齐字节仅表示片段边界可追踪。载荷语法、随机接入能力和[对象或声场作用的 PCM 区间](mpegh-main.md#原生读取器)须另行验证。

**跨 AU 的渲染边界。** 原生解码器默认在[首个非完整片段](../../src/mpegh/cpe.cpp)返回 `unsupported`。按末片时刻编排的音源可显式选择 [OOA 末片时钟](mpegh-main.md#跨-au-元数据时钟)，要求相邻的相依 AU 连续给出非空片段。[可变声场](mpegh-main.md#可变声场的末片时钟)在拼接期间保持上次更新的空间参数终态，末片所在 AU 使用新参数。

30 组自写码流将一个[带优先级的三轴绝对更新](mpegh-main.md#带优先级的三轴绝对更新)分到相邻两个相依 AU。检查器重组的 543 字节与原始载荷逐字节相同。[Fraunhofer 解码器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L2465-L2526)在全部 30 组的两个 AU 都标记错误掩盖。将完整更新提前或推迟一个 AU，7.1.4 输出的最大绝对差介于 0.00631 和 0.01486 之间。两种时刻可区分，拆分输出仍缺少可信的生效样本。另在五个 AU 的三段拆分试验中，[Ittiam 解码器](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_process.c#L308-L344)对 OAM 和 HOA 均报字节不足。

## 分块与证据范围

库内的 [`probe_mhas_packet`](../../include/ooa/mhas_probe.hpp) 复用 OOA 的 `BitReader`，借用调用方字节。每次 `packet_ready` 交付一个包，按 `consumed_bytes` 前移。其余状态消费零字节。遇到 `need_input` 时保留当前包的全部前缀，追加数据后重新提交。最终调用设置 `at_end=true`，空输入返回 `end`，残缺包返回 `error`。错误停在当前包起点。

检查连续流时，在工作线程把每个已完成的包及其起始字节偏移交给 [`MpeghStream::push`](../../include/ooa/mpegh_stream.hpp)。返回的事件拥有自己的目录数据。解析出错时保留上一个成功包的状态。输入结束时调用 `finish()` 检查仍在等待后续包的 CRC 和裁剪。跳转后从新的配置序列开始，重新创建检查器。

[离线测试](../../tests/mhas_probe_tests.cpp)使用自写字节序列，覆盖分块截断、布局与信号数量、嵌套扩展边界、配置切换、交错子流和预卷访问单元的逐位读取。[命令行测试](../../tests/streams_cli.py)覆盖外置场景、预设与单帧裁剪。将自写配置封装为 `mhm1` 样本，用 MediaInfoLib 24.12 独立核对了立体声、混合声道与对象、SAOC 与 HOA 传输组的目录信息。[非零频谱与 USAC 对照](mpegh-reference.md)另核对三种载体的样本时间与范围。PCM 对照使用投影后的 USAC 音频帧，完整 MPEG-H 解码仍需独立验证。

[库内读取器](mpegh-main.md#原生读取器)解码 48 kHz LC 或 Baseline 的[一个或多个声道组](mpegh-main.md#多组声道的原样输出)，支持单路、低频及成对元素。纯声道节目还可按目标布局执行[多个声道组的下混](mpegh-main.md#多个声道组的下混)。声道对支持共用和[左右独立选窗](mpegh-main.md#左右声道独立选窗)、KBD、TNS、共窗时逐组逐带 M/S、[相依帧、随机进入与预卷](mpegh-main.md#相依帧与随机进入)。ABI 1.65 的 `OOA_CAP_MPEGH_FD_SHORT` 标识长短窗切换能力。按[原生解码复现](mpegh-main.md#原生解码复现)生成测试流后，可用以下命令核对 13 个音频帧包的时钟。偏移 49 和 97 的两个包各自包含八个短窗，均报告 `frame_samples=1024`。窗序列和频谱由解码器读取，检查结果只给出帧级时序。

```sh
build/ooa streams inspect mpegh build/mpegh-windows/windows.mhas
```

[独立的 Python 验证器](mpegh-main.md#独立验证器)在本地读取频带与算术表，限独立频域长窗的单个声道对。原生声道组、[低延迟点对象](mpegh-main.md#低延迟对象元数据)、[扩散端点](mpegh-main.md#对象扩散)、[声床与 HOA 联合输出](mpegh-main.md#声床与-hoa-联合输出)及[带对象的混合节目](mpegh-main.md#对象与-hoa-联合输出)可经 Python 交付通用场景渲染器。`mpegh-hoa` 可还原一至三阶固定环境声场。另可选用[本地节点构建](mpegh-main.md#方向与环境混合声场)处理方向信号。各输出模式可按码流解码[预测立体声](mpegh-main.md#预测立体声)。[场景交互](mpegh-main.md#场景交互)可执行基础预设和组控制。[位置和下混条件](mpegh-main.md#对象位置和下混条件)由宿主显式启用。[可变环境分配](mpegh-main.md#可变环境分配)支持额外环境分量和空槽，四阶及以上仍待实现。可供评估的后端包括 [Fraunhofer mpeghdec](https://github.com/Fraunhofer-IIS/mpeghdec) 与 [Ittiam libmpegh](https://github.com/ittiam-systems/libmpegh)。[Fraunhofer 许可第 2、3 节](https://github.com/Fraunhofer-IIS/mpeghdec/blob/main/LICENSE.txt)和 Ittiam 的 [LICENSE](https://github.com/ittiam-systems/libmpegh/blob/main/LICENSE)、[LICENSE2](https://github.com/ittiam-systems/libmpegh/blob/main/LICENSE2) 分别列明分发与专利条件。接入前需核对实际用途对应的专利许可。
