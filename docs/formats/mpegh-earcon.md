# MPEG-H MHAS 提示音 PCM 提取

[MHAS](mpegh.md) 可以在主节目之外携带提示音（earcon），例如电视的界面音效。以下命令从裸 MHAS、普通或分片 MP4 的 `mhm1` 轨道提取标签 2049 的 48 kHz、16 位 PCM，保留混音前的样本。MPEG-H 主节目压缩音频解码、对象重构和最终混音属于其他处理阶段。

```sh
ooa streams inspect mpegh-earcon INPUT.mhas
ooa streams extract mpegh-earcon INPUT.mhas NEW.s16le
ooa streams inspect mpegh-earcon movie.mp4 --coded-stream 1
ooa streams extract mpegh-earcon movie.mp4 movie.s16le --coded-stream 1
```

轨道编号按文件内所有轨道从 0 起算。`--coded-stream 1` 选择第二轨。`mhm1` 按编码顺序提取，包偏移指向原始 MP4 文件。[主节目解码](mpegh-main.md#原生读取器)使用同一组包校验规则，保持主帧的 PCM、对象更新和采样时钟。提示音的播出位置、主节目衰减与合成由后续处理决定。

## 输出与时间

`inspect` 为每个 PCM 数据包输出一行 JSON。

| 字段 | 含义 |
| --- | --- |
| `info_offset`、`config_offset`、`data_offset` | 提示音描述、PCM 配置和 PCM 数据包的包头在输入中的绝对字节偏移，从 0 开始 |
| `last` | 当前包是否结束本段提示音序列 |
| `sample_rate`、`frames`、`channels` | 采样率（Hz）、当前包每声道样本数、声道数 |
| `signal_ids`、`speakers` | 按样本交错顺序列出的信号 ID 和 CICP 扬声器编号。单声道为中置 `[2]`，立体声为左、右 `[0,1]` |
| `loudness_code`、`attenuation_code` | 提示音响度码和可选的主节目衰减码。提取时保留原始幅度 |

`extract` 新建无文件头的有符号小端 PCM 文件，每个时间点按上述声道顺序写入。各段序列首尾相接，省去节目中的间隔。成功时输出 JSON 汇总，包含 `format`（`s16le`）、`sample_rate`、`channels`、`frames`（累计每声道样本数）和 `sequences`（提示音序列数）。同一文件要求所有序列采用相同声道布局。已有文件保持原状。提取失败会清理本次新建的输出，输入缺少提示音时也会报告错误。

在导出的文件中，将此前各包的 `frames` 相加，再除以 48,000，即可得到当前包的起始时间（秒）。每个包占 `frames × channels × 2` 字节。例如 1,024 帧立体声后接 4 帧的短尾包，后者的字节偏移为 4,096，文件共 4,112 字节。

在节目时间轴上，[ATSC A/342-3:2026-04 附录 A.6 表 A.6.1](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=21) 将提示音帧长与伴随主帧经重采样、裁剪后的输出长度关联，允许最后一帧较短。提取器直接采用包内声明的实际长度，保留短尾。节目中的绝对播放时间及主帧时长校验需要结合主流解码和容器时间轴。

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

[离线测试](../../tests/mpegh_earcon_tests.cpp) 使用自写单声道和立体声向量，逐个核对正负极值、左右顺序、衰减码、包偏移和错误恢复。
