# MPEG-H MHAS 提示音提取与声床混音

[MHAS](mpegh.md) 可以在主节目之外携带提示音（earcon），例如电视的界面音效。以下命令从裸 MHAS、普通或分片 MP4 的 `mhm1` 轨道提取标签 2049 的 48 kHz、16 位 PCM，保留混音前的样本。需要与主节目一起导出时，可选择[声床混音](#声床混音)。

```sh
ooa streams inspect mpegh-earcon INPUT.mhas
ooa streams extract mpegh-earcon INPUT.mhas NEW.s16le
ooa streams inspect mpegh-earcon movie.mp4 --coded-stream 1
ooa streams extract mpegh-earcon movie.mp4 movie.s16le --coded-stream 1
ooa streams inspect mpegh-earcon INPUT.mhas --timeline programme
ooa streams extract mpegh-earcon INPUT.mhas programme.s16le --timeline programme
ooa streams inspect mpegh-earcon movie.mp4 --coded-stream 1 --timeline movie
ooa streams extract mpegh-earcon movie.mp4 cues.s16le --coded-stream 1 --timeline movie
```

轨道编号按文件内所有轨道从 0 起算。`--coded-stream 1` 选择第二轨。包偏移指向原始 MP4 文件。读取器按配置识别[定长与变长提示音](#帧长与尾部裁剪)。默认按编码顺序紧凑提取。选择时间线可生成与[主节目](mpegh-main.md#原生读取器)等长的提示音旁轨。两条轨道保持各自的原始幅度，混音端可读取逐包衰减码。

## 输出与时间

默认模式和 `programme` 模式的 `inspect` 为每个 PCM 数据包输出一行 JSON。`movie` 按[编辑片段](#电影时间线)输出。

| 字段 | 含义 |
| --- | --- |
| `info_offset`、`config_offset`、`data_offset` | 提示音描述、PCM 配置和 PCM 数据包的包头在输入中的绝对字节偏移，从 0 开始 |
| `last` | 当前包是否结束本段提示音序列 |
| `sample_rate`、`frames`、`channels` | 采样率（Hz）、本行覆盖的每声道样本数、声道数 |
| `signal_ids`、`speakers` | 按样本交错顺序列出的信号 ID 和 CICP 扬声器编号。单声道为中置 `[2]`，立体声为左、右 `[0,1]` |
| `loudness_code`、`attenuation_code` | 提示音响度码和可选的主节目衰减码。提取时保留原始幅度 |

`extract` 新建无文件头的有符号小端 PCM 文件，每个时间点按上述声道顺序写入。成功时输出 JSON 汇总，包含 `format`（`s16le`）、`sample_rate`、`channels`、`frames`（输出文件每声道样本数）和 `sequences`（源提示音序列数）。同一文件要求所有序列采用相同声道布局。已有文件保持原状。提取失败会清理本次新建的输出，输入缺少提示音时也会报告错误。

默认导出把各段序列首尾相接，省去节目中的间隔。将此前各包的 `frames` 相加，再除以 48,000，即可得到当前包的起始时间（秒）。每个包占 `frames × channels × 2` 字节。例如 1,024 帧立体声后接 4 帧的短尾包，后者的字节偏移为 4,096，文件共 4,112 字节。

## 帧长与尾部裁剪

按 `PCMCONFIG` 的 `pcmFrameSizeIndex` 确定每声道样本数。版本对应 [ATSC A/342-3:2025-07 表 A.6.1](https://www.atsc.org/wp-content/uploads/2025/08/A342-3-2025-07-MPEG-System.pdf#page=21)与 [2025-10 起的变长格式](https://www.atsc.org/wp-content/uploads/2025/11/A342-3-2025-10-MPEG-H-System.pdf#page=21)。

| 索引 | 帧长来源 | 末包 |
| --- | --- | --- |
| 2、3 | 分别为 1,024、2,048 | 完整传输定长 PCM，裁去末尾 `nTruncSamples` 点 |
| 5 | 配置中 16 位 `pcmFixFrameSize` 指定其他正长度 | 同上 |
| 6 | 每个数据包中 16 位 `pcmVarFrameSize` 指定正长度 | 可直接给出短尾长度，`nTruncSamples` 为 0 |

末包用标签 2049、类型 17 的[结束标记](https://www.atsc.org/wp-content/uploads/2025/08/A342-3-2025-07-MPEG-System.pdf#page=22)，裁剪激活，方向为从尾部裁去。此入口要求每个提示音包至少保留一个样本。定长 1,024 点的末包若只播放 4 点，标记给出 1,020，载荷仍需包含 1,024 点。提取、混音及 `frames`、`packet_frames`、`earcon_source_frames` 均按裁剪后长度计数。

## 节目时间线

`--timeline programme` 以主节目首个保留样本为零点。每个外层主帧按[帧内采样区间](mpegh.md#帧内采样区间)推进。整帧裁去时仍计一个访问单元（AU）。内嵌预卷要求主帧独立、关闭交叉淡化，预卷帧仅用于解码历史。输入需要可确定的 48 kHz 输出时钟，MP4 的解码时间须连续。计时依据主帧头、配置和裁剪指令，频谱能否解码由主节目入口验证。

定长配置须匹配伴随主帧重采样后、裁剪前的长度。旁轨时间线可核对 1,024、1,536、2,048 和 3,072 点，FD 声床混音支持 1,024 点。提取紧凑旁轨和单独解码主节目时，只校验提示音自身的包组与长度。

OOA 将两种格式的提示音都放在[主节目保留区间](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=21)，保留长度须与主帧相同，末包可以更短。定时模式采用**提示音包组在主帧前**的顺序。裸 MHAS 在下一主帧处结算该组，`mhm1` 还要求二者属于同一 MP4 样本。主帧后的独立提示音组和单独的提示音流可用默认模式提取。

该关联依据 [Fraunhofer 的 MHAS 帧边界](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_lib.cpp#L1020-L1073)和 [Ittiam 的读取顺序](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_mhas_parse.c#L1317-L1379)。提示音从主帧裁剪后的首点开始，左裁剪只应用一次。[短尾之后补静音](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder_lib.cpp#L575-L592)，直至当前主帧结束。[内嵌预卷与外层主帧](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder_lib.cpp#L1893-L1915)只消费一次提示音。旁轨导出保留原始样本和衰减码。

两种定时模式的 `extract` 汇总另含 `timeline` 和 `earcon_frames`。后者只计写入的提示音样本，重放重复计数，间隙和短尾补齐部分除外。`inspect` 增加以下字段。

| 字段 | 含义 |
| --- | --- |
| `timeline`、`start_sample` | 输出时间线及本段首点，下一个区间边界为 `start_sample + frames` |
| `sequence`、`access_unit`、`main_offset` | 从零开始的源序列编号、主节目 AU 编号及主帧包头的绝对字节偏移 |
| `main_start_sample`、`main_frames` | 电影编辑前，主帧在节目时钟上的首点和保留长度 |
| `trim_start`、`trim_end`、`preroll_count` | 主帧的左右裁剪点数和内嵌预卷帧数 |
| `packet_sample_offset`、`packet_frames` | 本段在源提示音包内的首点和源包裁剪后的长度 |

## 电影时间线

`--timeline movie` 与 `--coded-stream N` 合用。`mhm1` 按[主节目电影时间轴](mpegh-mp4.md#主节目电影时间轴)校验累计时长，并对旁轨应用相同的重排、重复与空编辑。`inspect` 按源包处理次序列出每个可见交集，按 `start_sample` 排序可得到播放次序。`last` 和 `attenuation_code` 始终描述源包。电影仅选中提示音间隙时，旁轨为等长静音。

## 声床混音

启用 MPEG-H FD 后，`ooa streams decode` 可显式选择 `--earcon-mix ooa-v1`。默认解码和 C ABI 继续交付主节目干声。下列命令依次生成普通声床混音、应用电影编辑的混音、采用 MAE 初始选择的混音。

```sh
ooa streams decode mpegh-fd INPUT.mhas mixed.f32le --earcon-mix ooa-v1
ooa streams decode mpegh-fd movie.mp4 movie.f32le --coded-stream 1 --timeline movie --earcon-mix ooa-v1
ooa streams decode mpegh-mae INPUT.mhas scene.f32le --earcon-mix ooa-v1
```

`ooa-v1` 为 OOA 的离线混音策略，适用于[主节目解码器](mpegh-main.md)输出的 48 kHz 声床。输入为裸 MHAS 或 `mhm1`，提示音组与主帧的关系沿用[节目时间线](#节目时间线)。`mpegh-fd` 和 `mpegh-mae` 均可指定 `--downmix-layout`，启用 [MAE 选择](mpegh-main.md#文件工具按-au-选择)时还可用 `--downmix-id` [同时选择矩阵和预设条件](mpegh-main.md#场景交互与编码矩阵)。原始对象、HOA 和 `mha1` 位于该策略的范围之外。

[混音器](../../src/mpegh/earcon_mix.hpp)在主节目完成所选的 MAE、下混和帧内裁剪后加入提示音。提示音按有符号 16 位样本除以 $2^{15}$ 换算，保留原始幅度。以**输出**声床的 CICP 扬声器编号确定位置，因此显式排列或 22.2 布局中的前方左右声道可在交错帧的任意位置。不同序列可切换单声道和立体声。

| 提示音 | 首选位置 | 缺少首选位置时 |
| --- | --- | --- |
| 单声道 $m$ | 向中置 2 加入 $m$ | 向 0、1 各加入 $m/\sqrt{2}$ |
| 立体声 $l,r$ | 向左 0 和右 1 分别加入 $l,r$ | 左右对缺少任一侧时，向中置 2 加入 $(l+r)/2$ |

出现提示音时，输出布局须有中置或完整的前方左右对。其他声道保留衰减后的主节目。布局缺少上述位置且输入全程只有主节目时，输出与默认干声一致。

**衰减。** [ATSC A/342-3 表 A.6.1](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=21)给出提示音位置和帧长约束。主节目增益换算参考 Fraunhofer 的[衰减码和幅度插值](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L3201-L3264)，扬声器查找参考[前方声道选择](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFDK/src/FDK_cicp2geometry.cpp#L1502-L1563)。以下插值区间、恢复规则和替代位置系数由 OOA 定义。

设当前主帧保留 $N>0$ 个样本，$a$ 为配置或数据包携带的衰减码。省略该码或本帧没有提示音时取 $a=0$。初始增益 $g_0=1$，其后每帧的 $g_0$ 取前一非空主帧的目标增益。对保留区间中的每一点 $0\le n<N$ 和每个声道 $c$，输出为

$$
g_1 = \begin{cases}10^{-a/80},&a<255,\\0,&a=255,\end{cases}
\qquad
y_c[n] = \left(g_0 + (g_1-g_0)\frac{n}{N}\right)x_c[n] + p_c[n].
$$

$x$ 为主节目，$p$ 为按上表放置的提示音。每码衰减 0.25 dB，255 指向静音。主节目全部声道（含低频）共用同一增益。短尾包结束后 $p$ 为零，主帧内的增益渐变继续至帧界。后续无提示音的首个非空主帧将增益恢复到 1。整帧裁去的 AU 与内嵌预卷保持先前的增益状态。手动 `--preroll` 跳过输出的外层主帧仍推进状态。

**输出。** 主节目与提示音先按源顺序混合一次，再执行电影编辑。重放同一源区间时，两路信号及其衰减轨迹一起重放。空编辑保持静音。输出为交错小端 float32，直接相加，数值可超过 ±1。响度归一化、DRC 和限幅留给后续处理，`loudness_code` 可由单独的 `inspect mpegh-earcon` 读取。设备端的定点结果和响度处理仍待独立验证。

JSON 汇总保留主节目的布局、声道顺序和输出长度，另含 `earcon_mix="ooa-v1"`、`earcon_packets`、`earcon_sequences` 和 `earcon_source_frames`。后三项分别计源 PCM 包数、结束的序列数和提示音的每声道样本总数，统计范围为手动预卷与电影剪辑前的全部源包，短尾补零除外。

## 输入子集

[ISO/IEC 23008-3:2019/Amd.1 表 220、223](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=12) 给出包类型与载荷结构的对应关系。此入口使用 [A.6 的包顺序和结束标记](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=22)，进一步限定为以下子集。

| 类型 | 读取范围 |
| --- | --- |
| 19 `PACTYP_EARCON` | 1 或 2 个独立、活动的 PCM 提示音，类型 5，位置类型 0，以 CICP 标记扬声器。增益和文字标签存在位均为 0 |
| 20 `PACTYP_PCMCONFIG` | `pcmAlignAudioFlag=0`，采样率索引 3，位深索引 0，[帧长索引](#帧长与尾部裁剪) 2、3、5、6。衰减模式 0 省略衰减码，1 在本包携带，2 在数据包携带 |
| 17 `PACTYP_AUDIOTRUNCATION` | 仅在末帧的配置与数据之间出现，13 位尾部裁剪量按帧长格式处理。主流标签上的裁剪独立处理 |
| 21 `PACTYP_PCMDATA` | 信号 ID 和可选衰减码后，变长格式多读 16 位帧长。两种格式均逐时间点交错读取 16 位二补码样本 |

19、20、21 的信号数量及 ID 顺序须一致，左右信号 ID 须互异。每帧重复 19、20，序列内保持描述与配置不变。两个主流音频帧包之间最多出现一帧提示音。其他标签的 PCM 边流超出此入口的范围。

载荷按最高位优先连续读取，在包尾按字节对齐。以省略衰减码的立体声为例，声道数字段和两个信号 ID 共占 21 位。定长包的首个样本始于位偏移 21，变长包始于位偏移 37。可对照 Fraunhofer 的[描述与配置读取](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asc.cpp#L1035-L1109)和 Ittiam 的[样本交错顺序](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_mhas_parse.c#L792-L804)。

## 工作线程接口

将 [`probe_mhas_packet`](../../include/ooa/mhas_probe.hpp) 返回的所有完整包按顺序交给 [`MpeghEarcons::push`](../../include/ooa/mpegh_earcon.hpp)，同时传入包头字节偏移。事件的 `pcm` 拥有交错样本。`frames` 表示保留长度，`fixed_frames` 为定长配置的原始长度，变长时为 0。解析出错时保留上一成功包的状态。输入结束后调用 `finish()` 检查未收齐的包组和缺失的序列结束标记。

`inspect` 和 `extract` 共用内部的 [EarconClock](../../src/mpegh/earcon_clock.hpp)。每次推进传入一个外层主帧及可选的完整提示音组，返回该主帧的节目区间。电影编辑在这一步之后映射。

[离线测试](../../tests/mpegh_earcon_tests.cpp)使用自写单声道和立体声向量，逐个核对正负极值、左右顺序、衰减码、包偏移和错误恢复。[时间线测试](../../tests/mpegh_mp4.py)用逐点变化的立体声样本检查 1 kHz 媒体时钟下的重复取段、静音间隔、全帧裁剪、跨片段序列与短尾。

[混音时序测试](../../tests/mpegh_fd_cli.py)以独立余弦合成的主节目逐点核对衰减、静音恢复、首尾裁剪、内嵌与手动预卷、跨 `moof` 配置重发、重复编辑和空编辑。[声道测试](../../tests/mpegh_bed.py)覆盖中置、左右反序、显式 5.1、22.2、MAE 主节目增益和移除中置的被动下混。

## 独立对照

**定长载荷。** [Ittiam 写入器](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_mhas_write.c#L183-L278)生成四种定长的单声道描述和配置，以及 1,024 点数据载荷。外层按 A.6 加入标签 2049 和结束标记。[Ittiam 读取器](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_mhas_parse.c#L746-L804)对 1,024 点包读出的 18,432 个样本与自写单声道和立体声源逐值相同。其他帧长的数据载荷与尾部裁剪以自写向量核对。

**扬声器输出。** 90 组双帧技术信号覆盖 2、6、8、10、12 声道。定长包与等效变长包在 `ooa-v1` 下的 1,400,832 个混音值逐位相同，相对余弦合成和混音公式的最大绝对差小于 1.50×10⁻⁸。[Fraunhofer mpeghdec r4.0.1](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder_lib.cpp#L534-L592)仅在索引 6 读出提示音样本。其变长包结果在原位播放时与 OOA 的 1,363,968 个值最大绝对差小于 6.24×10⁻⁵，提示音响度码为 135，目标为 −24 LKFS。

**替代位置。** 参考解码器在[选择替代扬声器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFDK/src/FDK_cicp2geometry.cpp#L1536-L1563)后，对单声道与立体声互转[分别在公共步骤和分支内乘以 0.707](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L3429-L3488)。以相同配置的静音包作差，扣除响度增益后，每路系数约为 0.499849。`ooa-v1` 的对应系数为单转双 $1/\sqrt2$、双转单 $1/2$。
