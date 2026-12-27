# DTS Type IV 软件接收时钟

[离线测试](../../tools/dts_transport/receiver_clock.py)分别核对载波和压缩节目两条时间线。载波时间包含中途停送的间隔，节目时间从零开始按 AU 时长连续累加。两者均以样本计数换算为有理数秒。

## 载波时钟

[Rust 适配器](../../tools/dts_transport/receiver_clock.rs)只把载波通道数、采样率和实际字节交给 [bitstream-decoders 0.2.2](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L227-L345)。首读两个字节，后续每次至多 509 个 16 位字。接收器自行寻找 Pa、识别 DTS、按 Pd 提取负载，并用相邻 Pa 的最短距离估算突发周期。

每种配置先连续接收一次，再从同一载波中模拟两次停送。第二个 AU 后插入一个全零载波帧，第四个 AU 后插入两个完整突发周期再加一帧。测试按实际消耗的载波帧数记录接收器的三个事件。

| 事件 | 发生位置 |
| --- | --- |
| `Late` | 预期下一个 Pa 到达时，读完首个全零载波帧 |
| `Overdue` | 超过预期时间一个突发周期后，再读完一个全零载波帧 |
| `Data` | 恢复后读完包含 Pd 的载波帧。双通道需要两帧，八通道需要一帧 |

40 种配置共 80 轮。连续接收时全部保持原时钟。停送时报告 80 次 `Late`、40 次 `Overdue` 和 80 次 `Data`，事件位置与 `take_pause_frames()` 累计的停送帧数均吻合。测试按实测停送帧数校正每个 Pa 的时间，以 FFprobe 9.1 读取的 MP4 包长划分压缩字节，逐包核对起止时间和 SHA-256。

| 输入 | 配置 | 两轮突发合计 | 两轮按 MP4 核对的 AU | FFprobe 裸流分帧与时钟吻合的 AU |
| --- | ---: | ---: | ---: | ---: |
| Profile 2 完整声道混音 | 8 | 16,896 | 3,072 | 1,536 |
| Profile 3 通用混合，常规 XLL | 14 | 960 | 224 | 112 |
| Profile 3 通用混合，预取 XLL | 8 | 576 | 128 | 0 |
| 独立 ExSS LBR，含 6,144 样本帧 | 10 | 120 | 120 | 另见 [LBR 接收测试](../TRANSPORT_API.md#独立-exss-软件接收) |

## 节目时钟

对 DTS-UHD 停送恢复轮次，测试从接收器交付的每段载荷中跳过 `raw` 的 1 字节或 `fefe` 的 12 字节。另一个 FFprobe 进程仅接收连续压缩字节，使用 [DTS-UHD 裸流解析器](https://github.com/wingedonezero/FFmpeg/blob/2e8002aedeaea6de83487deecce2a689a8291654/libavcodec/dtsuhd_parser.c#L127-L170)独立划分 AU 并生成时间戳。

常规流共 1,648 个 AU，其中 808 个预测帧。采样率、同步标志、包长、摘要、PTS 和时长均与 MP4 一致。Profile 2 每组覆盖 192 个交替的同步帧和预测帧，持续 4.096 秒。Profile 3 覆盖 44.1、48、88.2、176.4 和 192 kHz。内容 Profile 取自 MP4 样本条目。

**预取帧的边界仍有差异。** [合成输入](../../tests/fixtures/dts_uhd_pbr.hpp)在首个 AU 即将丢弃的 XLL 尾部放入两种 FTOC 同步字。八组共 64 个物理 AU，裸流解析器只报告 24 个块。该版本[累加逻辑块长度并跳过 PBR 字段](https://github.com/wingedonezero/FFmpeg/blob/2e8002aedeaea6de83487deecce2a689a8291654/libavcodec/dtsuhd_common.c#L961-L975)。例如 192 kHz 首块长 6,670 字节，物理 AU 只有 56 字节。测试在 `unmatched_pbr_runs` 单列这些结果，独立分帧计数仅包含全流匹配的配置。[按预取字段还原物理 AU](../TRANSPORT_API.md#预取流连续分帧与冷启动)另有项目自写的对照程序。

### 独立 ExSS LBR 续帧时钟

[接收测试](../../tests/transport_uhd_receiver.py)使用 bitstream-decoders 的 [DTS 解包器和 IEC 扫描器](../../tests/transport_uhd_receiver.rs)分别取得原始 AU 和 Pa 位置。10 条 [LBR 流](../../tests/dts_express_container.py)每条有 6 个 AU，只有首个 AU 带 ExSS 静态字段与 LBR 初始化头。其余 5 个 AU 保留 ExSS 同步字，LBR 组件交替带有或省略同步字。60 个 AU 的载波起止时间和 SHA-256 均与 FFprobe 9.1 读取的分片 MP4 包一致。

**仅在开头授时。** [Media3 适配器](../../tools/dts_transport/Media3Receiver.java)先送入 3 字节，再按每次最多 1,024 字节连续读取，跨过 AU 边界并拆开 ExSS 同步字。末尾重送首个 AU，用其时间戳核对最后一个续帧的结束时刻。AndroidX Media3 1.11.1 的 [DtsReader](https://github.com/androidx/media/blob/1.11.1/libraries/extractor/src/main/java/androidx/media3/extractor/ts/DtsReader.java#L404-L416)在当前帧省略时钟时保留上次的帧长，按[整数微秒逐帧累加](https://github.com/androidx/media/blob/1.11.1/libraries/extractor/src/main/java/androidx/media3/extractor/ts/DtsReader.java#L241-L259)。60 个 AU 的提交位置、长度、摘要、MIME 类型、采样率和声道数均吻合。50 个续帧的实测间隔均等于 MP4 包时长向下取整后的微秒数。

| 节目采样率及帧长 | AU | 每帧微秒数 | 相对 MP4 绝对起点提前的 AU | 最大提前量 |
| --- | ---: | ---: | ---: | ---: |
| 8、16、32 kHz 常规帧 | 18 | 128,000 | 0 | 0 |
| 22.05、44.1 kHz 常规帧 | 12 | 92,879 | 8 | 4 µs |
| 12、24、48 kHz 常规帧 | 18 | 85,333 | 9 | 1 µs |
| 48 kHz 延长帧，立体声及 5.1，每帧 6,144 个样本 | 12 | 128,000 | 0 | 0 |

**逐包授时。** 用各 Pa 的绝对字节位置除以载波字节率，将结果转换成整数微秒后传给 `packetStarted`。60 个回调起点均等于对应 MP4 包的绝对 PTS 向下取整值。上表只统计开头授时的原始 AU，排除末尾重复帧。

**从续帧恢复。** 每条流另取后 5 个 AU 连续送入，只给出零时刻。已读过初始化头的实例在 [`seek()`](https://github.com/androidx/media/blob/1.11.1/libraries/extractor/src/main/java/androidx/media3/extractor/ts/DtsReader.java#L125-L140) 后仍沿用原格式与帧长，50 个续帧均按原间隔推进。新实例也交付了全部 50 个续帧，均标为关键帧，但没有发出格式回调，所有 PTS 均为零。选择可解码起点仍需核对静态字段和初始化头。这里验证 ExSS 分帧与计时，LBR 的 PCM 对照范围见[独立 ExSS 软件接收](../TRANSPORT_API.md#独立-exss-软件接收)。

复现时按[软件接收测试](../TRANSPORT_API.md#复现软件接收)准备三个接收器源文件、Media3 1.11.1、Guava 和 Android SDK Platform 36，运行带 `--android-jar` 与 `--ffprobe` 的命令。报告中 `dtse` 下的 `media3_inherited_intervals`、`media3_resumed_aus` 和 `media3_cold_unconfigured_aus` 分别对应续帧间隔、跳转恢复和冷启动时缺少格式的 AU。

### 独立 LBR 的节目切换

[TS 102 114 §9.3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=157)将 LBR 采样率变化视为新流。双通道 128 kHz 载波的一个 16,384 帧周期恰好是 128 ms。32 kHz 常规帧和 48 kHz 延长帧都能占用这一周期，接收端须从解码初始化头识别节目时钟。

[搜索与定时接收](../TRANSPORT_API.md#从任意字节恢复)按节目编号核对单资产绑定，按逻辑资产 ID 保存采样率、扬声器掩码和表 9-5 的有效压缩标志。已有节目更换绑定或解码配置时，接收器从带显式静态目录、所有资产都带初始化头的首个 AU 开启新段。重复初始化、单独更新码率、改变资产存储顺序或新增独立节目时，原节目的合成历史保持连续。

这项分段适用于所有资产均为独立 LBR 且目录未声明混音的 ExSS 0。部分资产仍需沿用旧初始化时，接收器继续交付物理 AU，等到全部资产都能重新初始化再报告公共段首。期间宿主按所选节目的依赖安排预卷。含 Core、XLL 或混音配置的流沿用各自的时钟和预取规则。

[定时测试](../../tests/transport_timed.py)在每个 AU 交换两个资产的物理顺序。两个节目在 AU 4 同时更换采样率。前面有三个载波帧的普通暂停，首个提示为 37。AU 4 的 Pa 相对采集起点为第 65,539 帧，段内帧号为零，缺帧数和丢弃字节数均为零。启用 Express 解码时，按段选择每个节目，逐样本对照各自的独立裸流。

| AU | 节目 0 采样率与每 AU 样本数 | 节目 1 采样率与每 AU 样本数 | 段号 |
| --- | --- | --- | ---: |
| 0–3 | 32 kHz，4,096 | 48 kHz，6,144 | 0 |
| 4–7 | 48 kHz，6,144 | 32 kHz，4,096 | 1 |

[搜索测试](../../tests/transport_resync.py)另覆盖节目加入、单声道与立体声切换、部分初始化后的共同起播和严格接收的字节连续性。

### VLC 的独立 LBR 分包时钟

另用[自写双声道信号](../../tests/dts_express.py)逐帧改变幅度，每组 8 个 AU。常规帧覆盖 8 至 48 kHz 的八种采样率。延长帧覆盖带宽码 `0x04` 的 12、24、48 kHz 和 `0x0c` 的 24、48 kHz。每种配置分别逐帧初始化，或在 AU 0、4 初始化，LBR 同步字间隔取 1、2、4 帧。bitstream-decoders 的 DTS 解包器从连续载波还原全部 416 个 AU。另在 AU 4 前插入 3 个载波帧的暂停，通用 IEC 扫描器测得的停送时间和 Pa 位置经换算后，逐包起止时间和压缩字节摘要均与 FFprobe 9.1 读取的分片 MP4 一致。

将连续载波还原的 AU 拼接，仅给首块零时刻。分别按 517 和 65,536 字节分块，调用固定版本的 [VLC DTS 分包器](https://github.com/videolan/vlc/blob/50b3cea25a87a0bace392dca832a262862324463/modules/packetizer/dts.c#L228-L265)和[时钟累加器](https://github.com/videolan/vlc/blob/50b3cea25a87a0bace392dca832a262862324463/src/misc/mtime.c#L88-L108)。两次结果逐包相同，表中只计一轮。起点按 MP4 绝对 PTS 向下取整至微秒，时长按返回的样本数除以采样率核对。

| 输入 | 组数 | 输入 AU | VLC 交付 | 起点吻合 | 时长吻合 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 常规帧，逐帧初始化 | 8 | 64 | 64 | 64 | 64 |
| 常规帧，含续帧 | 24 | 192 | 48 | 24 | 48 |
| 延长帧，逐帧初始化 | 5 | 40 | 40 | 5 | 0 |
| 延长帧，含续帧 | 15 | 120 | 30 | 15 | 0 |

该版本的 [LBR 头解析](https://github.com/videolan/vlc/blob/50b3cea25a87a0bace392dca832a262862324463/modules/packetizer/dts_header.c#L307-L344)要求格式码 2，按采样率选择 1,024、2,048 或 4,096 个样本。含续帧时只交付 AU 0、4，后者的时间戳只前进一个常规帧。48 kHz 延长帧每帧实际占 6,144 个节目样本。VLC 这一项核对的是解包后裸流的分帧与时钟，PCM、DTS-UHD 多突发控制字和设备接收另测。

## 独立 ExSS 的 Karbon 解码对照

复用[软件接收测试](../../tests/transport_receiver.py)的自写信号与 `transmit`、`receive`，先核对 Type IV profile 0 的 Pa 时间和恢复的 AU 字节。将每条流的 AU 顺序拼接，由 [Karbon Audio 0.3.9 的 ExssParser](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_exss.rs#L79-L159) 重新分帧，按资产偏移调用 [LBR](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_lbr.rs#L319-L340) 或 [XLL](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_xll.rs#L94-L131) 的 `parse` 和 `filter`。每条流保留解码历史，按扬声器编号对齐原始 PCM。拒绝和等待均单列，跳过播放器的错误掩蔽。范围限于软件解码组件，DTS-UHD 多突发控制字和设备时序另测。

**LBR。** 24 条流共 144 个 AU，双通道载波合计 9,437,184 字节。9 条逐帧带 LBR 同步字的常规流全部解出，覆盖八种采样率的立体声和逐帧改变幅度的 48 kHz 5.1。另 9 条常规流各有两个续帧省略 LBR 同步字，这 18 个 AU 均被拒绝，其余 36 个返回 PCM。6 条延长流的首帧均因[带宽码](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_lbr.rs#L488-L493) `0x04` 或 `0x0c` 被拒绝，36 个 AU 均无输出。

信噪比只统计连续解出的 9 条流，共 54 个 AU、393,216 个声道样本。从样本 0 起按原增益和时间逐 AU、逐声道计算，OOA 相对 Karbon 的 132 组结果为 30.07 至 57.51 dB。全频声道使用[直接余弦逆变换与重叠相加](../../tests/fixtures/dts_lbr_tonal_reference.py)，输入为[各声道独有的音调](../../tests/dts_express.py#L60-L75)。下表给出全频声道相对 Karbon 的最低值，单位为 dB。后三列在直接计算中分别代入 Karbon 的参数。

| 每帧样本数 | AU × 声道 | OOA 对 Karbon | 只换幅度表 | 只换合成窗 | 两者都换 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1,024 | 24 | 30.07 | 30.27 | 59.40 | 106.64 |
| 2,048 | 36 | 36.40 | 36.81 | 59.40 | 106.08 |
| 4,096 | 66 | 42.82 | 43.61 | 56.86 | 106.69 |

主要差异来自合成窗。OOA 采用 [TS 102 114 V1.6.1 表 9-41、9-51](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=191) 的幅度和长窗，短窗按库的半样本约定计算，直接复算最低约 145 dB。设 `N` 为每帧样本数除以 32，`L` 为表 9-41 的级别（[测试幅度码](../../tests/transport_receiver.py#L217-L231)加 2）。对这些全带宽音调，换用 [Karbon 的窗和尺度](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_lbr.rs#L537-L544)时取 `LONG_WINDOW[128*j/N]`，换算到同一逆变换的[幅度](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_lbr_tonal.rs#L68-L76)为 `256*sqrt(128/N)*QUANT_AMP[L+log2(N/32)-2]`。Karbon 与 FFmpeg 9.1 的全频声道最低 135.65 dB。Karbon 的[幅度表和窗表来自 FFmpeg](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/crates/karbon-audio-lgpl/src/dts/lbr_tables.rs#L468-L540)，这项吻合只能交叉核对实现。

**低频。** 上面 393,216 个样本中，24,576 个来自 48 kHz 5.1 的 LFE。按相同 ADPCM 码字做 64 倍插值，用 SciPy [复算 OOA 的椭圆滤波器](../../src/dts/lbr_lfe.cpp#L8-L12)，逐 AU 最低 152.62 dB。相对 Karbon，六帧总信噪比为 57.34 dB。在双精度模型中，只换[增益](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_lbr.rs#L563)为 59.18 dB，只换[五节滤波系数](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/crates/karbon-audio-lgpl/src/dts/lbr_tables.rs#L936-L943)为 63.71 dB，两者都换为 72.58 dB。再按 [Karbon 的单精度运算顺序](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_lbr_lfe.rs#L47-L96)递推，逐点相同。

**XLL。** [起播等待、流 ID 切换和并行矩阵](../../tests/transport_receiver.py#L137-L156)按载波配置累计 17 个 AU。按 `filter(None, false, …)` 读取[源声道](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_xll_filter.rs#L77-L104)，其中 4 个 AU 与 OOA 和母带逐点相同，共 15,360 个声道样本。切换流的 AU 1、2（从零计）另有 8,192 个样本与静音、淡入前的原始斜坡相同。其余 11 个中，6 个[非分层矩阵](https://github.com/larevuegeek/karbon-audio/blob/dece580dd630d4b7361f06721e5993a12086b84f/src/decoder/dts/dts_xll_chset.rs#L212-L218)和长度分别为 8、4 字节的两个 XLL 片段被拒绝，3 个报告等待。完整的起播、切换和并行矩阵输出仍需外部对照。

## 预取流的物理边界

48 和 192 kHz 两条合成流各含 8 个 AU，每条分别跑四种载波配置。停送恢复后，MediaInfoLib 26.12 的同步步骤累计识别出 **64 个物理 AU**，含 32 个预测帧。同一库的完整裸流解析器报告 24 个块。两项结果来自同一批压缩字节，分别记为 `sync_aus` 和 `mediainfo_blocks`。

| 采样率 | 载波通道 | 每 AU 突发数 | raw 与 FEFE 配置合计 | 同步步骤划出的 AU | 完整解析器报告的块 |
| --- | ---: | --- | ---: | ---: | ---: |
| 48 kHz | 2 | 2、4 | 4 | 32 | 12 |
| 192 kHz | 8 | 4、8 | 4 | 32 | 12 |

[C++ 适配器](../../tools/dts_transport/mediainfo_sync.cpp)只接收去掉传输头的连续字节，直接调用发行库的两个内部方法。两条读取路径均将输入重复一次用于前瞻，只统计第一遍。末帧长 28 字节，前瞻提供下一帧的同步字，也满足目录解析器对逻辑音频长度的缓冲要求。

1. [`FrameSynchPoint_Test`](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1574-L1612)寻找下一处通过[目录 CRC 检查](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1368-L1395)的帧头。适配器记录该方法返回的帧长，按这个长度前进。两种插入的同步图案都被跳过。校验规则见 [TS 103 491 §6.4.18](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=67)。
2. [`FTOC`](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1012-L1068)读取同步标志、采样率、帧时长、参考时钟和预取标志。测试程序从零累加每帧的 512 个 48 kHz 时钟刻度，逐帧核对 MP4 的 PTS、时长和载波校正后的起止时间。按同步步骤返回的边界提取的字节长度、SHA-256 和同步标志均与 MP4 包吻合。

完整解析器在 [`Header_Parse`](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1511-L1539) 中将帧长更新为目录、元数据和逻辑音频块的长度之和。24 个 MediaTrace 块的大小都等于对应起点的 `FTOC` 结果。48 和 192 kHz 的首块分别为 2,121 和 6,670 字节，物理长度均为 56 字节。

同步步骤的证据限于这些能凭相邻目录 CRC 定位的测试流。节目时间由测试程序根据目录时钟换算。按 PBR 平滑载荷字段直接分帧仍需第三方验证。

## 暂停突发与 MBControl 名义延迟

[离线探针](../../tools/dts_transport/mbcontrol_clock.py)在首个 AU 后插入由 [Kodi 21.3 PackPause](https://github.com/xbmc/xbmc/blob/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils/AEPackIEC61937.cpp#L209-L234) 生成的暂停突发。[适配器](../../tools/dts_transport/kodi_pause.cpp)按 Kodi 的 [DTS 调用方式](https://github.com/xbmc/xbmc/blob/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils/AEBitstreamPacker.cpp#L90-L98)指定每三帧载波重复一次，请求暂停 23 ms。Kodi 按整周期取整，单次最多输出 61,440 字节。八通道 192 kHz 只能写入 3,840 帧，即 20 ms。八通道的三个载波帧对应十二个 IEC 60958 帧，此处验证 Kodi 的实际输出。

[bitstream-decoders 接收器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L334-L378)共报告 170 次 `Pause` 和 170 次 `Data`。两种事件的位置、累计停送帧数与实际写入量吻合。双通道 128、176.4、192 kHz 分别停送 2,943、4,056、4,416 帧，八通道 176.4 与 192 kHz 均为 3,840 帧。扣除接收器实测间隔后，1,372 个 AU 的起止时间、长度及压缩字节摘要与 FFprobe 的 MP4 包全部吻合。表中载波字节数只计节目段。

| 输入 | 配置 | AU | 突发 | 载波字节 |
| --- | ---: | ---: | ---: | ---: |
| Profile 2，raw 和 FEFE 合计 | 64 | 1,024 | 3,840 | 41,943,040 |
| Profile 3，raw 和 FEFE 合计，含预取和长帧 | 96 | 288 | 1,728 | 15,728,640 |
| 独立 ExSS LBR，Type IV profile 0 | 10 | 60 | 60 | 3,932,160 |

独立 LBR 在插入暂停前另比对 [FFmpeg 提案 24424 的固定载波摘要](../TRANSPORT_API.md#独立-exss-与-dts-uhd-的外部对照)。DTS-UHD 两种映射各覆盖全部 60 种有效 MBControl。对同一输入、映射、载波通道数和突发数，切换四种延迟因子时，除 MBControl 外的载波字节全部相同。

探针从 IEC 61937-5:2006/AMD1:2019 [表 6](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=6)和[表 7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8)直接提取周期、字段位置与码值。设校正后当前 Pa 的时间为 `t`，突发周期为 `P` 秒，MBControl 给出的突发数、序号、延迟因子分别为 `N`、`i`、`F`。按 [§5.3.5.2](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=9)，该 AU 的名义输出时刻为 `t + (N − i) × P + N × P / F`。5,568 个突发逐一换算的结果都等于 MP4 包终点加上包时长除以指定延迟因子。例如 Profile 2 的帧长为 1,024 个 48 kHz 采样，延迟因子 1 与 8 对应的名义总延迟分别为 42⅔ ms 和 24 ms。

Kodi 负责暂停突发，第三方接收器负责定位和计时。MBControl 查表、AU 核对与名义延迟计算由项目探针完成。第三方原生多突发封装、接收端直接解释 MBControl、设备锁定与实际播放时延仍待验证。

[分块接收](../../tests/transport_unpack.py)与[采集时钟](../../tests/transport_timed.py)另覆盖为精确填补间隙而调整暂停间距的情况。八通道的一条暂停可以跨越载波帧。第二条及以后的暂停前导按立体声对齐，后续音频 AU 仍须对齐到载波帧。连续暂停只取首条的 `gap-length` 提示，累计时间按实收帧计算。间距组合由测试程序构造，详见[接收规则](../TRANSPORT_API.md)。

### 暂停声明与实收间隔

[IEC 61937-5 §5.3.4 注](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=5)将 `gap-length` 定义为缺失的解码 PCM 样本数提示。[Kodi 21.3](https://github.com/xbmc/xbmc/blob/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils/AEPackIEC61937.cpp#L211-L234)按请求毫秒数与节目采样率算出整数样本数，写入第一个暂停突发的首个载荷字。实际发送的暂停周期数受缓冲容量和整周期取整影响。探针按首个暂停 Pa 到后续首个数据 Pa 的载波帧数换算节目样本数，保留分数。报告的 `gap_samples` 按载波通道数、载波频率和节目采样率分组。

| 八通道载波 / 节目采样率 | 23 ms 请求的声明样本数 | 实收间隔折合样本数 | 声明多出的样本数 | 等长对照请求 / 声明样本数 |
| --- | ---: | ---: | ---: | ---: |
| 192 / 48 kHz | 1,104 | 960 | 144 | 20 ms / 960 |
| 192 / 192 kHz | 4,416 | 3,840 | 576 | 20 ms / 3,840 |
| 176.4 / 176.4 kHz | 4,057 | 3,840 | 217 | 22 ms / 3,880 |

每组八通道对照由 Kodi 生成两段各 61,440 字节的暂停序列，只有首个 `gap-length` 字不同。96 组对照中，[接收器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L330-L378)均按实际到达的 3,840 个载波帧计时。`Pause` 和 `Data` 的位置、扣除停送后的各突发起点及压缩字节均与 23 ms 组一致。报告将对照事件单列在 `paired_events`，1,372 个 AU 只统计 23 ms 组。

双通道 128 kHz 载波按三个载波帧取整后比 23 ms 短一帧。8、16、32、48 kHz 的 LBR 节目声明值分别多出 1/16、1/8、1/4、3/8 个样本。双通道 176.4 和 192 kHz 的受测节目声明值均与换算值一致。

### 普通暂停后的格式切换

搜索接收器遇到新格式时，会清空旧解码历史，从同一 Pa 再尝试独立同步。若该处可以锁定，前一段的暂停仍按原通道数和频率计时。新段的 `first_carrier_frame` 为零。`discarded_bytes` 只统计实际跳过的字节。例如双通道切至八通道前的 24 字节暂停为六帧，反向切换前的 32 字节暂停为两帧。

[搜索测试](../../tests/transport_resync.py)在普通暂停后依次改变 raw / FEFE 映射、192 / 176.4 kHz 载波频率以及双通道和八通道排列。[定时接收](../TRANSPORT_API.md#用采集时钟检测整帧丢失)要求整段采集保持固定频率和通道数，可在同一载波上改变映射或节目采样率。

[预取测试](../../tests/transport_timed.py)使用八通道 192 kHz 载波。AU 3 送来下一个 XLL 头的前 12 字节，随后 4 个普通暂停突发占 3 帧。AU 4 将 FTOC 的头 7 字节分给前三个突发，其余字节由第四个突发传输。切到 FEFE 或把 48 kHz 节目换成 192 kHz 节目时，接收器在采集起点后第 8,195 帧重新锁定。首条提示为 73，暂停为 3 帧，丢弃字节为零。若省去 AU 4，AU 5 的预测或预取依赖无法满足，接收器跳过暂停和 AU 5 共 32,816 字节，从 AU 6 恢复。

## 切换发送端的突发周期

[切换测试](../../tools/dts_transport/switch_clock.py)将同一节目按同步 AU 分为四段，每段用独立句柄封装，保持载波通道数、采样率、映射和延迟因子 2，只改变每个 AU 的突发数。接收端连续读取拼接的四段字节。每种组合跑两轮，一轮连续发送，另一轮在第二段的第二个 AU 后插入 37 个全零载波帧。单个发送句柄仍遵循[固定配置合同](../TRANSPORT_API.md#选择载荷)。

输入包括 48 kHz 的 Profile 2、44.1 kHz 的常规 Profile 3 和 192 kHz 的预取 Profile 3。前两条各 16 个 AU，分别使用双通道和八通道载波。预取流共 32 个 AU，按完整的八帧预取组切换，使用八通道载波。三条流均测试 raw 和 FEFE。

**连续记录的时钟会受先前最短周期影响。** bitstream-decoders 0.2.2 [取相邻 Pa 距离的最小值](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L363-L366)，用它[推算下一次到达时刻](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L313-L328)。例如 48 kHz 的 Profile 2 从八突发改为单突发后，每个周期从 512 帧增加到 4,096 帧。接收器继续按 512 帧计时，每个新周期多计 3,584 帧停送。下表每行累计 20 轮，误计量单列为每轮值，已扣除实际停送。

| 每个 AU 的突发数 | 连续接收每轮误计的停送帧 | 周期变化次数 | 重建时钟后累计停送帧 | 核对的 AU |
| --- | ---: | ---: | ---: | ---: |
| 1 → 2 → 4 → 8 | 0 | 60 | 370 | 384 |
| 8 → 1 → 4 → 2 | 34,816 | 60 | 370 | 384 |

**按实收 Pc 重建时钟。** [Omniphony 0.1.1](https://github.com/mgth/Omniphony/blob/55af2c57d6092f72478c4a8f36350bb71703185e/omniphony-renderer/spdif/src/parser.rs#L85-L158)独立扫描整条载波，首块 3 字节，后续每块至多 1,021 字节。探针仅根据它给出的 Pa 位置和表 6 中的 Pc 周期划分接收区间，每次周期改变时启动新的 Sniffer，保留绝对位置和已测停送时长。120 个切换位置与 FFprobe 从整条分片 MP4 读取的分段首包时间吻合。重建后只收到 20 次 `Late` 和 20 次 `Data`，每次间隔 37 帧。全部 768 个 AU 的起止时间和压缩字节 SHA-256 都与 MP4 包吻合。

**奇数载荷需要完整的末字。** 两个接收器对 2,880 个突发给出的 Pa 和 Pd 一致。Omniphony 按原始字序取出 Pd 个字节。按 [IEC 61937-1 §6.1.2](https://cdn.standards.iteh.ai/samples/101993/f9c9621694de4bdcbc934f16d281bf1d/IEC-61937-1-2021.pdf#page=12)，有效尾字节位于末字的高位。小端载波中低位填充先到，按 Pd 个字节截取会漏掉高位。1,440 个奇数载荷中有 1,276 个被遗漏的高位字节非零。探针用 Omniphony 定位，用 Sniffer 取得完整载波字，恢复字序后再按 Pd 截取。

本测试验证离线切换与时钟恢复。重建接收区间由测试程序执行，每个区间均有足够的连续突发供接收器学习周期。硬件切换及锁定时间另测。

### 预取组内逐帧切换

[预取时钟测试](../../tools/dts_transport/pbr_clock.py)使用两条[自写 XLL 信号](../../tests/fixtures/dts_uhd_pbr.hpp)，分别为 48 和 192 kHz。每条含 8 个物理 AU，覆盖冷启动、两帧等待、跨包公共头和完整帧预取。发送器独立生成固定配置的 192 kHz 八通道载波。测试在完整 AU 边界取出对应周期，依次使用 8、1、4、2、8、2、1、4 个突发。延迟因子按 2、4、1、8 循环，轮换四种起点。每种信号和映射组合覆盖 [IEC 61937-5 表 7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8) 的 60 个有效 MBControl 值。

| 读取路径 | 输入 | 实测结果 |
| --- | --- | --- |
| `extraction`，[bitstream-decoders 0.2.2 通用 IEC 扫描器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L94-L113) | 16 组逐帧切换的 raw 和 FEFE 载波 | 取得 480 个突发的 Pa 位置和完整载荷字 |
| `extraction`，[Amlogic X88 扫描器](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L501-L539) | 其中 8 组 FEFE | 240 个音频分片的位置和压缩字节与上行结果一致 |
| `ooa_mbcontrol`，[项目重组程序](../../tests/transport_uhd_receiver.py)和 `ooa unpack dts-iv --clock` | 通用扫描器取出的数据及原始载波分别交给两个入口 | 112 个切换点，128 个物理 AU，载波共 4,194,304 字节，保持连续同步 |

以各 AU 首个 Pa 的绝对位置除以载波字节率，逐包比较起点、时长、长度和 SHA-256。参考为 FFprobe 9.1 读取的 96 kHz 时基分片 MP4。采集时钟从第 71 个载波帧开始，每个 AU 占 2,048 帧。以上 128 个 AU 的起止时间及压缩数据全部吻合，`nominal_delay_frames` 等于 2,048 加上 2,048 除以本 AU 延迟因子。MBControl 解释与名义时延计算由项目代码完成。

**专用解包器直接接收。** `direct_fixed` 另取延迟因子 1 的 16 组固定配置。三帧 DTS Core 对照流在两个读取器中均逐包还原。[Rust DTS 解包器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/dts/iec61937.rs#L66-L85)将 profile 位计入周期码，480 个传输 profile 1 突发全部记为 `oversize`。[FFprobe 9.1 的 spdif 解复用器](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavformat/spdifdec.c)在 16 组输入中均未返回包。脚本记录实际交付数及与源 AU 完整匹配的轮次。

**发送端源码核对。** [Chromium 的 WrapDTSWithIEC61937](https://github.com/chromium/chromium/blob/dc791973685a749e7e03372949dee528d6cc7851/media/formats/dts/dts_util.cc#L199-L246)能封装 DTS Core。该版本的 DTS:X P2 分支直接返回零。独立多突发封装、第三方直接解释 MBControl 及硬件接收时序仍待验证。

## 整周期停送与单个突发丢失

[丢失测试](../../tools/dts_transport/loss_clock.py)使用上文载波时钟的 40 种配置。设每个突发占 `P` 个载波帧。从零计数，在 AU 2 中分别插入 `P − 1`、`P` 和 `P + 1` 帧全零载波，后续突发整体顺延。另两轮保持总时长，将一个突发的整个周期清零，或只将 [IEC 61937-1 表 5](https://cdn.standards.iteh.ai/samples/101993/f9c9621694de4bdcbc934f16d281bf1d/IEC-61937-1-2021.pdf#page=14)规定的 Pc 位 7 置一。后两轮分别测试首段、中段和末段，重合位置只测一次。

**恢复事件可能与超时同帧。** [bitstream-decoders 0.2.2](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L227-L298)每个载波帧只保留一个事件。超过预期到达时间一个周期时，它先记录 `Overdue`。若在这一帧读完 Pd，[恢复处理](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L346-L375)保留先到的事件。双通道停送 `P − 1` 帧、八通道停送 `P` 帧均触发这一情况，120 次停送中共 40 次。[计时探针](../../tools/dts_transport/receiver_clock.py)按前导所占帧数从事件位置回推 Pa，只有与接收器交付的实际突发起点吻合时才更新累计停送帧数。

**多突发的分片序号可区分这两种间隔。** 对每 AU 含 2、4 或 8 个突发的固定配置，探针按[表 7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8)读取 BurstIndex。序号连续时扣除实测停送时间。单个突发丢失会打断序号，此时保留原始时间，丢弃不完整的 AU。Pc 标为无效的突发也使其所属 AU 作废。表中分别统计与 FFprobe 分片 MP4 的起点、时长、长度和 SHA-256 相符的 AU。

| 输入 | 配置 | 插入停送次数 / 核对 AU | 清零次数 | Pc 无效次数 | 后两轮核对的完整 AU |
| --- | ---: | ---: | ---: | ---: | ---: |
| Profile 2 | 8 | 24 / 4,608 | 22 | 22 | 8,404 |
| Profile 3，含预取 | 22 | 66 / 528 | 62 | 62 | 868 |
| 独立 ExSS LBR | 10 | 30 / 180 | 10 | 10 | 100 |

**独立 LBR 需要外部时钟信息。** 每个突发承载一个 AU，载荷中没有 BurstIndex。另取相同输入，删去 AU 2 后重新封装，在原位置插入一个周期的停送。10 组重封载波分别与原载波清零一个周期的结果逐字节相同。扣除停送时长后，接收时钟与五包 MP4 吻合。按实收 Pa 原始位置计时，则与六包 MP4 中其余五包吻合。两种解释相差一个 AU。完整多突发序列整体丢失时，单凭分片序号也无法判断。

**预取解码恢复。** 两条预取流在 AU 2 缺失后，各次均跳过预测帧 AU 3，从同步帧 AU 4 重启 [OOA 原生解码](../../tests/transport_pbr_receiver.py)，AU 5 起恢复有效波形。48 和 192 kHz 共 44 次重启，核对 237,568 帧 5.1 PCM，其中 59,392 帧等待静音。六路样本与自写信号在原始时间位置的预期值相差不超过 `1e-6`。丢失判别、整帧取舍和解码器重启均由离线测试程序执行，范围限于每次单处中断。

### 采集边界的续片

[采集时钟测试](../../tests/transport_timed.py)把[预取流](../../tests/fixtures/dts_uhd_pbr.hpp)的 XLL 公共头分在两个物理 AU 中。第二个 AU 由两个各占 8,192 载波帧的突发组成。在距每片 Pa 512 字节的载荷位置各放入一组完整的四突发同步序列，含 2,120 个压缩字节。测试只检查改写后的传输边界。raw 和 FEFE 两种映射的连续输入都还原两个原始物理 AU。

分别略去首片和尾片，保留原始采集时钟。实收的 32,768 字节计入丢弃量，缺失时长为 8,192 载波帧。普通暂停和 STOP 共占 6 帧，下一同步 AU 位于采集起点后第 32,774 帧，段号为 1，段内帧号为 0。

[MBControl 的分片序号](../TRANSPORT_API.md#块头与周期容量)同时约束首片的最早位置。把前一 AU 与续片之间的缺口缩到 8,191 帧，按序号推算的首片就会覆盖前一 AU 的最后一帧。此时接收器从偏移 512 字节处恢复。冷启动遇到续片截断或尾部填充错误时也从该处恢复。

## 标记无效的突发

[IEC 61937-1 表 5](https://cdn.standards.iteh.ai/samples/101993/f9c9621694de4bdcbc934f16d281bf1d/IEC-61937-1-2021.pdf#page=13)区分前导和载荷。对已识别的 Type IV 突发，Pc 位 7 为 1 时，载荷中即使出现完整的另一组突发也要跳过。按 [§6.1.2](https://cdn.standards.iteh.ai/samples/101993/f9c9621694de4bdcbc934f16d281bf1d/IEC-61937-1-2021.pdf#page=12)计算，从 Pa 起覆盖的字节数为 `8 + Pd + (Pd & 1)`。带采集时钟时对齐到下一个完整载波帧。后续周期独立定位，因为无效的 MBControl 无法给出可信的突发数和序号。

[搜索测试](../../tests/transport_resync.py)把 51,184 字节的通用混合 AU 分两次传输，分别在首个和第二个突发设置错误位，在其载荷内放入完整的八突发同步帧。raw 与 FEFE 均跳过受影响的 AU 和其后的孤立预测帧，从下一同步帧恢复。[采集测试](../../tests/transport_timed.py)另将双通道同步帧放在标错的八通道载荷内，采集缺口始于载荷中途。接收器丢弃 16,512 个实收字节，报告缺失 3,064 个载波帧，从采集起点后的第 6,144 帧恢复。[C 宿主](../../tests/transport_host_tests.c)核对完整前导与跨读取的载荷，并验证缓存中紧随无效载荷的有效突发仍可交付。

**独立软件对照。** 38 组自写载波含 632 个突发，双通道用 1、2、4 个突发，八通道用 4、8 个突发。两种映射下分别在每个位置注入一次错误。bitstream-decoders 0.2.2 的[通用 IEC 扫描器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L227-L297)交付的全部 Pa 和载荷终点与原始边界一致，[错误标记](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L76-L110)命中 38 处。OOA 搜索和采集模式共 76 轮，恢复后各从双突发同步帧进入四突发预测帧。连同标错前的完整帧，共核对 228 个 AU 的字节、段内起点和名义延迟。各轮从恢复点重新渲染同一对 192 kHz AU，共 311,296 帧 5.1 PCM。与[原始斜坡及前后定位](../../tools/dts_transport/xll_clock.py#L76-L94)逐样本比较，最大绝对误差约为 7.45 × 10⁻⁹。MBControl 由测试程序按 IEC 表 7 编写，第三方原生多突发重组仍待验证。

Type IV profile 0 另用[专用 DTS 解包器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/dts/iec61937.rs#L196-L252)接收 13 条独立 LBR 流，每条 4 个 AU。第二个 AU 标为无效，内部放入完整的独立 XLL 周期。两端均还原其余 39 个 AU，字节逐一相同。OOA 从恢复点开始解码得到 80,896 帧双声道 PCM，各组样本数与载波时长相符。

### 关联前导与主服务恢复

[IEC 61937-5 表 7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8)给出单个突发的控制字取值范围。接收器按[主服务选择规则](../TRANSPORT_API.md#交织载波中的主服务)核对每个关联突发自身的传输边界。关联服务的分片顺序、预测历史与节目时钟由上游管理。

[C 宿主](../../tests/transport_host_tests.c)在主服务前放入 20 字节的关联前导和部分载荷。Pd 声明 65,520 字节，分别设置保留位、在两突发序列中填写序号 2，或给出与 Pd 冲突的首片 FEFE 长度。三组均在主周期最后一个字节到达时交付完整 AU。带时钟接收时，起点为双通道载波第 71 帧，主服务从第 76 帧恢复。

[搜索测试](../../tests/transport_resync.py)从一个两突发序列的第二片开始。该片以 `01` 开头，包含一整个主服务同步帧。末字补位正确时接收器跳过该片。补位损坏时，搜索从载荷内第一个有效 Pa 恢复。将 Pc 位 7 置 1 后，接收器仍跳过整片。[八通道采集测试](../../tests/transport_timed.py)在跨两个 AU 的首个 XLL 头前插入一帧伪关联前导，核对主服务三个 AU 的时间戳和六声道 PCM。前 512 帧为预取静音，后 1,024 帧与自写斜坡逐样本一致。

## 管道中的重同步

[C11 宿主测试](../../tests/transport_host_tests.c)在一个 16,384 字节的完整周期之前插入 20 字节的残片，残片的 Pc 声明 65,536 字节。四组输入分别包含失序的 MBControl、长度冲突的 FEFE 块头、与 Pd 对齐长度冲突的 DTS-HD 包装头，以及在零填充区出现的下一处 Pa。严格模式对前三组在 20 字节内拒绝。第四组在 12 字节的前导与载荷后恰好留有四个零子帧，字节 20 开始的 Pa、Pb 可能属于[关联服务](../TRANSPORT_API.md#交织载波中的主服务)。收到第 26 字节时，Pc 确认这是过早到达的第二个主服务突发，接收器立即拒绝。按字节搜索时，宿主逐字节提交残片，再把有效周期的最后一字节单独提交。四组均在最后一字节到达时交付原始 AU。带时钟接收时，双通道载波起点为第 71 帧，四组均跳过 20 字节，在第 76 帧恢复。

[POSIX 管道测试](../../tests/transport_resync.py)让 `ooa unpack dts-iv` 连续接收四突发 raw 和八突发 FEFE。中间一个 AU 的第二个突发突然改变周期，随后还有一个依赖旧历史的预测帧。`--resync` 与 `--clock` 都在输入管道保持打开时跳过 20,492 字节，从字节位置 36,876 交付下一同步 AU。段内时钟从零开始，名义延迟为 5,120 帧。`--clock` 的采集帧号为 9,290，缺帧数为零。测试核对了压缩字节与软件时钟，接收机锁定时间另测。

**跨片的载波对齐。** [主服务](../TRANSPORT_API.md#交织载波中的主服务)的 Pc 和 MBControl 给出整个 AU 的载波字数，FTOC 给出时长，两者共同确定每帧的通道数。关联 Pa 在周期内偏移 132 字节时只符合双通道对齐。[C 宿主测试](../../tests/transport_host_tests.c)将 11 字节的 FTOC 分为 4、4、3 字节。首个周期含该 Pa 时，严格接收器在第三个周期收齐 FTOC 末字、确定八通道时拒绝整个 AU。该 Pa 出现在第四个周期时，首个非零字节就能确定冲突。

[管道测试](../../tests/transport_resync.py)将 18 字节的 FTOC 均分在两个 65,536 字节周期中。关联 Pa 位于首个周期的字节 128 时，四突发序列完整交付。移到字节 132 后，测试只发送第一个周期和第二个周期的前 256 字节，随即发送新的同步 AU。raw 和 FEFE 在搜索和带时钟接收时均跳过 65,792 字节，在管道保持打开时从字节 82,176 交付同步 AU，随后交付预测 AU。双通道采集起点为第 71 帧，恢复点为第 20,615 帧。

**ExSS 目录与 LBR 时长。** 双通道周期为 65,536 字节。将 48 kHz LBR 初始化头从 4,096 样本改为 6,144 样本，保留原目录、长度和 CRC。三个资产按 ID 1、0、2 排列时，第二个资产的初始化头在字节 384 结束。单个资产继承目录时，该位置为字节 72。管道分别只送到这两个位置，另测 STOP 后仅有同步字的 128 字节前缀，以及周期与目录冲突的 56 字节前缀。两种模式均在管道仍打开时交付后续八突发同步帧和双突发预测帧，段内起点依次为 0 和 4,096。相同续帧在保留初始化历史时可直接交付。

同一测试另取双通道的两个 32,768 字节周期作为首个 AU。后续 AU 缺少应由前一包预取的 8 字节时，只提交 64 字节载波前缀。XLL 公共头声明的帧长比目录多 4 字节、CRC 正确时，只提交 96 字节。两组随后都交付完整的八突发同步帧和双突发预测帧。raw 和 FEFE 在两种接收模式下均在管道关闭前恢复，跳过字节数恰好为 64 或 96。补齐最初的 8 字节预取后，严格模式可以直接交付原始两帧。

**字节数相同的时钟冲突。** 两个 192 kHz 物理 AU 各带半个 XLL 公共头，中间插入 6 帧实收暂停。第二个 AU 改用一个 65,536 字节周期。测试将 XLL 段数由 16 改为 32 并重算 CRC，音频总长保持原值。严格接收在该 AU 的首个 Pa 报告 `invalid_dts_uhd_xll_duration`。只送入此周期的 96 字节前缀，随后发送完整的八突发同步帧和双突发预测帧。两种接收模式均跳过 120 字节（含暂停），在字节 65,656 恢复。带时钟模式的采集帧号为 16,485，段内起点为零。

另一个[带时钟测试](../../tests/transport_timed.py)在 AU 1 和 2 预取完整公共头，AU 3 才到期。四条紧排的暂停跨越三个八通道载波帧。接收器交付前三个物理 AU，在 AU 3 检出总时长冲突或单段样本数超限，跳过 32,816 字节，从同步 AU 4 重建预取队列。[目录测试](../../tests/dts_uhd_directory_tests.cpp)还覆盖了公共头边界和声道组数冲突，以及提前传送的下一帧使用不同长度与时长的情况。

## 常规 XLL 时钟与恢复

[逐帧对照](../../tools/dts_transport/xll_clock.py)使用[自写波形](../../tests/fixtures/dts_uhd_pbr.hpp)的无预取版本，每条 8 个 AU。同步帧将两路斜坡放在前方，预测帧将它们移至环绕。测试只修改 AU 2 的段参数并重算公共头 CRC，在 AU 6 前插入 3 帧载波的 STOP。按 [TS 102 114 表 8-1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=122)读取各段样本数，与 FFprobe 9.1 从分片 MP4 读取的包时长对照。

| 节目与载波通道数 | 正常每带样本数 | AU 2 每带样本数 | 拒绝原因 | raw 与 FEFE 合计 |
| --- | ---: | ---: | --- | ---: |
| 48 kHz，双通道 | 2 × 256 | 1 × 512 | 总时长吻合，单段超过 256 个样本 | 6 轮 |
| 192 kHz，八通道 | 2 × 512 | 1 × 512 | 两带合计时长减半 | 8 轮 |

Python 封装器逐 AU 轮换延迟因子。bitstream-decoders 0.2.2 的通用 IEC 扫描器给出 352 个突发的位置、载荷和停送时长。项目程序根据表 6 和表 7 重组全部 112 个物理 AU，逐包校对 SHA-256、起止时间和逐突发名义输出时刻。两种映射各覆盖全部 60 个有效控制码。这里的 MBControl 解释来自项目程序。

`ooa unpack dts-iv --clock` 按 257 帧分块接收。每轮跳过损坏的 AU 2 和依赖它的预测 AU 3，在 AU 4 和 STOP 后的 AU 6 分别重建段内时钟。共交付 84 个 AU。按段启动 OOA 解码器得到 116,736 帧 5.1 PCM，逐声道对照编码前的斜坡，最大绝对误差约为 1.49 × 10⁻⁸。

[分片测试](../../tests/transport_resync.py)另将常规 XLL 预测帧的同步字与 CRC 分别切在两个突发边界，核对严格接收和重新同步。[封装测试](../../tests/transport_cli.py)覆盖裸流及 MP4 的坏公共头和声道组时钟冲突。校验范围见[接收规则](../TRANSPORT_API.md#接收-dts-type-iv)。

## 混合资产中的 LBR 时钟

[传输测试](../../tests/transport_cli.py)用同一份 48 kHz Core 构造两种模式 0 目录。按 [TS 102 114 表 7-15 和 §7.5.3.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=113)，`0x101` 的 Core 在 ExSS 之前，`0x110` 的 Core 在资产内部。LBR 组件位置由目录给出。两种情况下，4,096 个 Core 样本都对应双通道 192 kHz 载波的 16,384 帧。

初始化帧保留逻辑资产 ID 的时长。只带同步字的续帧和直接从音频块开始的续帧均继承该值。重置后需要新的初始化头。将 48 kHz LBR 单独改为 6,144 个样本时，封装器报告实际 LBR 组件的字节位置。接收器也拒绝包含该冲突的载波。若目录声明没有同步字，组件却以 LBR 同步字开头，解析器在读出时长之前就报告目录冲突。

这些组合用于核对 Type IV 包装、组件导航与周期，并未确定一个资产内多种有损分量的播放绑定。

## 声道组采样率与预取

段长相同的 XLL 帧可以采用不同采样率。[时钟测试](../../tools/dts_transport/xll_clock.py)将 48 和 192 kHz 两路测试流的 [`sFreqIndex`](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=128) 分别改为 44.1 和 176.4 kHz，并重新计算声道组头 CRC。FTOC、XLL 公共头、声道组边界和音频段均保持原值。每组 14 轮，raw 和 FEFE 各覆盖全部 60 种 MBControl 码值。

| `--fault` | 声道组头到达 / 到期 AU | 接收结果 | 恢复 AU / 物理 AU | 5.1 PCM 帧 | 其中等待静音 |
| --- | --- | --- | ---: | ---: | ---: |
| `rate` | 2 / 2 | 跳过 AU 2、3，在 AU 4 和 STOP 后的 AU 6 重新同步 | 84 / 112 | 116,736 | 0 |
| `prefetch` | 4 / 5 | 交付 AU 4，三帧普通暂停后丢弃到期的 AU 5，从 AU 6 恢复 | 98 / 112 | 136,192 | 58,368 |

预取流的 AU 4 末尾已带有下一帧的前 1,024 字节。按 [TS 103 491 §6.4.16](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=66)还原队列后，接收器在 AU 5 的目录到达时就能确定冲突。暂停和 AU 5 合计 2,051 个实收载波帧计入丢弃字节，采集时钟缺口为零。两组共 704 个突发，由 bitstream-decoders 定位，FFprobe 核对 MP4 包时间和摘要。MBControl 和 XLL 队列由项目测试程序解读。按段重新解码的 252,928 帧 PCM 逐声道对照原始斜坡和等待区间，最大绝对误差约为 1.49 × 10⁻⁸。

[管道测试](../../tests/transport_resync.py)在常规、预取及跨包公共头三种输入中各保留错误周期的前 112 字节。新序列完整到达时，raw 和 FEFE 在搜索与带时钟两种模式下均可在管道关闭前重锁。另测[跨包声道组头](../../tests/dts_uhd_directory_tests.cpp)及 [`0x42` 块第二组的独立采样率](../../tests/dts_uhd_xll_tests.cpp)。

## 外部时间戳与重同步

[互通工具](../../tools/verify_transport_interop.py)读取 [AndroidX 的 TS 样本](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/media/ts/sample_dts_uhd.ts)与 [Media3 记录](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/extractordumps/ts/sample_dts_uhd.ts.0.dump)。FFprobe 9.1 将私有 PES 识别为数据。以 90 kHz 时基减去首包 PTS 2,711,440，逐包核对时间、大小和 SHA-256。Media3 另提供微秒起点、同步标记和 Java 字节数组校验值。前 233 个间隔来自相邻 PTS，末包时长采用标称的 1,024/48,000 秒。

双通道和八通道分别交叉使用 1、2、4、8 个突发与四档延迟因子。丢弃首个 Pa 的第一个字节后开始接收，并把 AU 94 第一个突发的 Pc 错误位设为 1。接收器在 AU 93 锁定，丢失后于 AU 187 重新锁定并交付至 AU 233。逐段核对载荷、丢弃字节数、起始位置和相对载波时钟。

| 映射 | 配置 | 完整接收 AU | 突发 | 载波字节 | 恢复后交付 AU |
| --- | ---: | ---: | ---: | ---: | ---: |
| raw | 32 | 7,488 | 28,080 | 306,708,480 | 1,536 |
| FEFE | 32 | 7,488 | 28,080 | 306,708,480 | 1,536 |

Profile 3 的双分片 MP4 使用 96 kHz 容器时基，覆盖三呈现的 512 刻度、双呈现的 1,024 刻度和单呈现的 2,048 刻度。12 种配置共 88 个 AU、528 个突发、3,932,160 个载波字节。错位重锁和保留丢失间隔的 NUT 时间戳测试各核对 176 个 AU。

载波逐字节参考来自项目的 [Python 封装器](../../tests/transport_uhd_receiver.py)。第三方证据覆盖原节目分帧与时钟。原生多突发封装、独立解析 MBControl 和 HDMI 接收机时延仍需分别实测。恢复压缩 AU 后，解码波形还取决于此前的重叠窗和预测历史。

```sh
python3 -B tools/verify_transport_interop.py build/ooa_streams build/ooa_dts_host_fixture \
  --ffmpeg ffmpeg --ffprobe ffprobe --receiver-clocks \
  --androidx-ts sample_dts_uhd.ts sample_dts_uhd.ts.0.dump
```

## 复现

准备 `ooa streams`、`ooa_dts_host_fixture`、Python 3.10 或更新版本、Rust 1.89 或更新版本和读取 MP4 的 FFprobe 9.1。以下命令从仓库根目录执行。Rust 模块采用 LGPL-3.0-or-later，脚本在编译前核对 SHA-256。

```sh
rx=$(mktemp -d)
rev=3c562ba23def223131a43e10cbcb7c4a4f504b22
curl -fsSL "https://raw.githubusercontent.com/allolive/bitstream-decoders/$rev/src/iec.rs" -o "$rx/iec.rs"
```

### 暂停突发与控制字

另备小端平台、C++20 编译器、[Poppler](https://poppler.freedesktop.org/) 的 `pdftotext`（实测 26.12.0）与下列参考文件。探针校验公开预览 PDF 和 Kodi 21.3（GPL-2.0-or-later）源码的 SHA-256。测试在临时目录编译和运行参考程序。

```sh
base=https://raw.githubusercontent.com/xbmc/xbmc/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils
for f in AEPackIEC61937.cpp AEPackIEC61937.h
do
  curl -fsSL "$base/$f" -o "$rx/$f"
done
base=https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14
curl -fsSL "$base/IEC-61937-5-2006-AMD1-2019.pdf" -o "$rx/spec.pdf"
python3 -B tools/dts_transport/mbcontrol_clock.py build/ooa_streams build/ooa_dts_host_fixture \
  --iec "$rx/iec.rs" --kodi "$rx" --pdf "$rx/spec.pdf" --ffprobe ffprobe
```

### 丢失与恢复测试

沿用 `$rx/iec.rs`、`$rx/spec.pdf` 和 `pdftotext`。提供支持 DTS-UHD XLL 渲染的 `--cli` 可同时核对冷启动后的 5.1 PCM。

```sh
python3 -B tools/dts_transport/loss_clock.py build/ooa_streams build/ooa_dts_host_fixture \
  --iec "$rx/iec.rs" --pdf "$rx/spec.pdf" --ffprobe ffprobe --cli build/ooa
for fault in segment rate prefetch; do
  python3 -B tools/dts_transport/xll_clock.py build/ooa_streams build/ooa_dts_host_fixture \
    --iec "$rx/iec.rs" --pdf "$rx/spec.pdf" --ffprobe ffprobe --cli build/ooa --fault "$fault"
done
```

### 周期切换

沿用 `$rx/iec.rs`、`$rx/spec.pdf` 和 `pdftotext`。另取[独立 ExSS 接收测试](../TRANSPORT_API.md#独立-exss-软件接收)使用的 Omniphony、harletty-bridge 与 log 源文件。切换测试通过[接收适配器](../../tests/transport_receiver.rs)的 `--wire-payload` 选项读取 Omniphony 原始结果，跳过 ExSS 解包。编译前校验文件摘要。

```sh
base=https://raw.githubusercontent.com
rev=55af2c57d6092f72478c4a8f36350bb71703185e
for file in parser.rs burst.rs
do
  curl -fsSL "$base/mgth/Omniphony/$rev/omniphony-renderer/spdif/src/$file" -o "$rx/$file"
done
curl -fsSL "$base/harletty/harletty-bridge/v0.9.0/bridge-family-dts/src/dts_spdif.rs" -o "$rx/dts_spdif.rs"
curl -fsSL https://static.crates.io/crates/log/log-0.4.34.crate -o "$rx/log.crate"
python3 -B tools/dts_transport/switch_clock.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$rx" --pdf "$rx/spec.pdf" --ffprobe ffprobe
```

### 预取组内切换测试

沿用 `$rx/iec.rs`，另备 C11 编译器和带有 MOV、SPDIF 解复用器的 FFprobe 9.1。脚本与[软件接收测试](../TRANSPORT_API.md#复现软件接收)共用三个源文件的 SHA-256 校验。Amlogic 扫描器采用 Apache-2.0。

```sh
base=https://raw.githubusercontent.com/allolive/bitstream-decoders/3c562ba23def223131a43e10cbcb7c4a4f504b22/src
curl -fsSL "$base/dts/iec61937.rs" -o "$rx/iec61937.rs"
base=https://raw.githubusercontent.com/BrianCliton/hardware_amlogic_x88pro/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder
curl -fsSL "$base/aml_dtsx_dec_api.c" -o "$rx/aml_dtsx_dec_api.c"
python3 -B tools/dts_transport/pbr_clock.py --tool build/ooa_streams --fixture build/ooa_dts_host_fixture \
  --refs "$rx" --ffprobe ffprobe
```

### 预取流同步步骤

使用 C++20 编译器、[MediaArea 官方 macOS 通用动态库](https://mediaarea.net/en/MediaInfo/Download/Mac_OS)、MediaInfoLib 26.12（BSD-2-Clause）和 ZenLib 0.4.42（zlib）头文件。适配器使用内部 C++ 类型，绑定该版本的头文件和二进制。脚本另行核对动态库的 SHA-256。参考库只在测试期间加载。

```sh
(
  set -e
  cd "$rx"
  base=https://mediaarea.net/download
  curl -fsSL "$base/source/libmediainfo/26.12/libmediainfo_26.12.tar.xz" -o libmi.tar.xz
  curl -fsSL "$base/source/libzen/0.4.42/libzen_0.4.42.tar.bz2" -o libzen.tar.bz2
  curl -fsSL "$base/binary/libmediainfo0/26.12/MediaInfo_DLL_26.12_Mac_x86_64+arm64.tar.bz2" -o mi-26.12.tar.bz2
  echo '9d240c8b55fa5581eab8ef7422dfa60d380c55f2503c793fb453bb6b2a88413a  libmi.tar.xz' | shasum -a 256 -c -
  echo 'caff4795598ee84004909ffbb4cf8870c9d0858ce8d94400917447ae865442d1  libzen.tar.bz2' | shasum -a 256 -c -
  echo '9fc43b0d9faa2556ecd67d2ec75fca67c29e884da82ea2a697974a9f17b078b1  mi-26.12.tar.bz2' | shasum -a 256 -c -
  tar -xf libmi.tar.xz MediaInfoLib/Source
  tar -xf libzen.tar.bz2 ZenLib/Source
  tar -xf mi-26.12.tar.bz2 MediaInfoLib/libmediainfo.0.dylib
)
python3 -B tools/dts_transport/receiver_clock.py build/ooa_streams build/ooa_dts_host_fixture \
  --iec "$rx/iec.rs" --pbr-sync "$rx" --ffprobe ffprobe
```

### FFprobe 裸流分帧

另备 C 编译器。裸流 FFprobe 使用 FFmpeg 9.1 与[固定提交](https://github.com/wingedonezero/FFmpeg/commit/2e8002aedeaea6de83487deecce2a689a8291654)中的解析器和解复用器，均采用 LGPL-2.1-or-later。补丁只取裸流相关文件，保留原版 MOV 实现。

```sh
(
  set -e
  cd "$rx"
  curl -fsSL https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz -o ffmpeg-9.1.tar.xz
  echo '1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433  ffmpeg-9.1.tar.xz' | shasum -a 256 -c -
  rev=2e8002aedeaea6de83487deecce2a689a8291654
  curl -fsSL "https://github.com/wingedonezero/FFmpeg/commit/$rev.patch" -o probe.patch
  awk '/^diff --git a\/configure / {keep=1} /^diff --git a\/libavformat\/isom_tags.c / {exit} keep' probe.patch > demux.patch
  echo '1c05ca80499c7bf6557355e6e2bdd981b931c57511a9600f28fa0d9f560bd507  demux.patch' | shasum -a 256 -c -
  tar -xf ffmpeg-9.1.tar.xz
  cd ffmpeg-9.1
  patch -p1 < ../demux.patch
  ./configure --disable-everything --disable-autodetect --disable-doc --disable-debug \
    --disable-ffmpeg --disable-ffplay --disable-network --disable-avdevice --disable-avfilter \
    --disable-swscale --disable-swresample --enable-protocol=file --enable-demuxer=dtsuhd \
    --extra-version=raw-2e8002ae
  make -j2 ffprobe
)
python3 -B tools/dts_transport/receiver_clock.py build/ooa_streams build/ooa_dts_host_fixture \
  --iec "$rx/iec.rs" --raw-probe "$rx/ffmpeg-9.1/ffprobe" --ffprobe ffprobe
```
