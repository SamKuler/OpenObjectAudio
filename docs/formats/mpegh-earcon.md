# MPEG-H MHAS 提示音 PCM 提取

[MHAS](mpegh.md) 可以在主节目之外携带提示音（earcon），例如电视的界面音效。以下命令从裸 MHAS、普通或分片 MP4 的 `mhm1` 轨道提取标签 2049 的 48 kHz、16 位 PCM，保留混音前的样本。MPEG-H 主节目压缩音频解码、对象重构和最终混音属于其他处理阶段。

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

轨道编号按文件内所有轨道从 0 起算。`--coded-stream 1` 选择第二轨。包偏移指向原始 MP4 文件。默认按编码顺序紧凑提取。选择时间线可生成与[主节目](mpegh-main.md#原生读取器)等长的提示音旁轨。两条轨道保持各自的原始幅度，混音端可读取逐包衰减码。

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

## 节目时间线

`--timeline programme` 以主节目首个保留样本为零点。每个外层主帧按[帧内采样区间](mpegh.md#帧内采样区间)推进。整帧裁去时仍计一个访问单元（AU）。内嵌预卷要求主帧独立、关闭交叉淡化，预卷帧仅用于解码历史。输入需要可确定的 48 kHz 输出时钟，MP4 的解码时间须连续。计时依据主帧头、配置和裁剪指令，频谱能否解码由主节目入口验证。

[ATSC A/342-3:2026-04 表 A.6.1](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=21)要求提示音包长度等于伴随主帧重采样且裁剪后的长度，最后一个包可以更短。OOA 的定时模式采用**提示音包组在主帧前**的顺序。裸 MHAS 在下一主帧处结算该组，`mhm1` 还要求二者属于同一 MP4 样本。主帧后的独立提示音组和单独的提示音流可用默认模式提取。

该关联依据 [Fraunhofer 的 MHAS 帧边界](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_lib.cpp#L1020-L1073)和 [Ittiam 的读取顺序](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_mhas_parse.c#L1317-L1379)。提示音从主帧裁剪后的首点开始，左裁剪只应用一次。[短尾之后补静音](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder_lib.cpp#L575-L592)，直至当前主帧结束。[内嵌预卷与外层主帧](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder_lib.cpp#L1893-L1915)只消费一次提示音。设备端的流水线延迟、响度处理和衰减曲线由播放端决定。

两种定时模式的 `extract` 汇总另含 `timeline` 和 `earcon_frames`。后者只计写入的提示音样本，重放重复计数，间隙和短尾补齐部分除外。`inspect` 增加以下字段。

| 字段 | 含义 |
| --- | --- |
| `timeline`、`start_sample` | 输出时间线及本段首点，下一个区间边界为 `start_sample + frames` |
| `sequence`、`access_unit`、`main_offset` | 从零开始的源序列编号、主节目 AU 编号及主帧包头的绝对字节偏移 |
| `main_start_sample`、`main_frames` | 电影编辑前，主帧在节目时钟上的首点和保留长度 |
| `trim_start`、`trim_end`、`preroll_count` | 主帧的左右裁剪点数和内嵌预卷帧数 |
| `packet_sample_offset`、`packet_frames` | 本段在源提示音包内的首点和源包总长度 |

## 电影时间线

`--timeline movie` 与 `--coded-stream N` 合用。`mhm1` 按[主节目电影时间轴](mpegh-mp4.md#主节目电影时间轴)校验累计时长，并对旁轨应用相同的重排、重复与空编辑。`inspect` 按源包处理次序列出每个可见交集，按 `start_sample` 排序可得到播放次序。`last` 和 `attenuation_code` 始终描述源包。电影仅选中提示音间隙时，旁轨为等长静音。

## 输入子集

[ISO/IEC 23008-3:2019/Amd.1 表 220、223](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=12) 给出包类型与载荷结构的对应关系。此入口使用 [A.6 的包顺序和结束标记](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=22)，进一步限定为以下子集。

| 类型 | 读取范围 |
| --- | --- |
| 19 `PACTYP_EARCON` | 1 或 2 个独立、活动的 PCM 提示音，类型 5，位置类型 0，以 CICP 标记扬声器。增益和文字标签存在位均为 0 |
| 20 `PACTYP_PCMCONFIG` | `pcmAlignAudioFlag=0`，采样率索引 3，位深索引 0，帧长索引 6。衰减模式 0 省略衰减码，1 在本包携带，2 在数据包携带 |
| 17 `PACTYP_AUDIOTRUNCATION` | 仅在末帧的配置与数据之间出现，标记为激活、从尾部裁剪 0 个样本。主流标签上的裁剪独立处理 |
| 21 `PACTYP_PCMDATA` | 每声道样本数由 16 位 `pcmVarFrameSize` 给出，取正值。其后逐时间点交错读取 16 位二补码样本 |

19、20、21 的信号数量及 ID 顺序须一致，左右信号 ID 须互异。每帧重复 19、20，序列内保持描述与配置不变。两个主流音频帧包之间最多出现一帧提示音。其他标签的 PCM 边流超出此入口的范围。

载荷按最高位优先连续读取，在包尾按字节对齐。以省略衰减码的立体声为例，声道数字段、两个信号 ID 和帧长依次占 7、14、16 位，因此首个样本始于载荷第 37 位偏移。可对照 Fraunhofer 的[描述与配置读取](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asc.cpp#L1035-L1109)、[PCM 载荷读取](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder_lib.cpp#L481-L573)和 Ittiam 的[样本交错顺序](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_mhas_parse.c#L792-L804)。

## 工作线程接口

将 [`probe_mhas_packet`](../../include/ooa/mhas_probe.hpp) 返回的所有完整包按顺序交给 [`MpeghEarcons::push`](../../include/ooa/mpegh_earcon.hpp)，同时传入包头字节偏移。事件的 `pcm` 拥有交错样本。解析出错时保留上一成功包的状态。输入结束后调用 `finish()` 检查未收齐的包组和缺失的序列结束标记。

`inspect` 和 `extract` 共用内部的 [EarconClock](../../src/mpegh/earcon_clock.hpp)。每次推进传入一个外层主帧及可选的完整提示音组，返回该主帧的节目区间。电影编辑在这一步之后映射。

[离线测试](../../tests/mpegh_earcon_tests.cpp)使用自写单声道和立体声向量，逐个核对正负极值、左右顺序、衰减码、包偏移和错误恢复。[时间线测试](../../tests/mpegh_mp4.py)用逐点变化的立体声样本检查 1 kHz 媒体时钟下的重复取段、静音间隔、全帧裁剪、跨片段序列与短尾。
