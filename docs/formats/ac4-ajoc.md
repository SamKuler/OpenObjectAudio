# AC-4 A-JOC 下混与对象重构

`ooa streams` 可导出静态下混或重构后的对象信号。核心下混保留 5.0 或 5.1 的扬声器身份。对象解码按信号序号交付 PCM 和对应的对象属性。文件输出为对象增益、响度和对白增强处理前的交错 float32 小端 PCM。

```sh
ooa streams decode ac4-ajoc-core input.ac4 bed.f32le
ooa streams decode ac4-ajoc-objects input.ac4 objects.f32le
ooa streams decode ac4-ajoc-wet input.ac4 objects.f32le
ooa streams decode ac4-ajoc-adaptive adaptive.ac4 dynamic.f32le
ooa streams decode ac4-ajoc-adaptive-core downmix.ac4 core.f32le
ooa streams decode ac4-ajoc-adaptive-core-qin wide.ac4 core-qin.f32le
ooa streams decode ac4-ajoc-wet input.mp4 objects.f32le --coded-stream 1 --timeline movie
```

[多组主节目](#多组主节目)按同一时钟交付 A-JOC Full、直接对象和声道信号。以下三种单组入口接收静态下混。[自适应下混](#自适应下混)通过独立选项启用。

| 项目 | 核心下混 | 纯干声重构 | 干湿声重构 |
| --- | --- | --- | --- |
| 文件工具 `profile` | `ac4_ajoc_core_asf` | `ac4_ajoc_dry_objects` | `ac4_ajoc_wet_objects` |
| 文件工具 `stage`（索引 13） | `imdct` | `ajoc_dry_qmf` | `ajoc_wet_qmf` |
| `stage`（索引 0–12） | `resampled_imdct` | `resampled_ajoc_dry_qmf` | `resampled_ajoc_wet_qmf` |
| [C 接口](../HOST_API.md)能力查询 | `OOA_CAP_AC4_AJOC_CORE` | `OOA_CAP_AC4_AJOC_OBJECTS` | `OOA_CAP_AC4_AJOC_WET` |
| `required_flags`，选择一种输出 | `OOA_AC4_AJOC_CORE` | `OOA_AC4_AJOC_OBJECTS` | `OOA_AC4_AJOC_WET` |
| [Python 读取器](../PYTHON.md) | `ac4_reader(ajoc="core")` | `ac4_reader(ajoc="objects")` | `ac4_reader(ajoc="wet")` |
| 静态 SIMPLE/ASF 输入 | 5.0、5.1 | 5.0 | 5.0、5.1 |
| 去相关器数量 | 跳过上混数据 | 0 | 0–7 |
| 输出顺序 | L、R、C、Ls、Rs，5.1 追加 LFE | [全频重构行](#信号身份) | 可选 LFE 在前，随后为全频重构行 |

静态核心下混在帧率索引 0–12 时以 48 kHz 输出，预读 1 个访问单元。索引 13 支持 44.1 或 48 kHz，核心下混直接交付。三种单组 Full 对象入口覆盖相同的帧率。单组 Full 的 C 宿主默认保留索引 13，在 ABI 1.68 上查询 `OOA_CAP_AC4_AJOC_RATES` 后，可在任一单组 Full 输出标志上按位或入 `OOA_AC4_AJOC_RATES` 扩展到索引 0–12。Python 读取器在库支持时自动启用该位。文件工具根据流头选择时钟。

[构建静态核心下混](../SDK_BUILD.md)需要 AC-4 ASF 码表和 KISS FFT。对象入口另需同一份 A-JOC 表，包含 QMF 窗、去相关滤波器系数和干湿声 Huffman 码表。

## 码流选择与身份

单组模式的[目录](ac4.md#声道与对象声明)支持码流版本 2 和版本 1 的[内嵌呈现](ac4.md#内嵌呈现)。[所选呈现](ac4.md#选择呈现)为已启用的版本 1，含一个本地组，组内[一条或多条音频子流](#多条-a-joc-子流)采用[整帧或分片传输](ac4.md#分片对象解码)，`b_alternative=0`、`b_ajoc=1`。静态下混的 `b_static_dmx=1`，自适应下混取 0。根据 [Part 2 §6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127)，静态下混使用 `audio_data_chan`。自适应下混使用 `var_channel_element`，即使同样包含 5 路全频信号也属于另一种编码。§5.7.2.1 的输入轮换适用于后者。

文件摘要中的 `ajoc_downmix_count` 和 `object_count` 分别是末段的核心下混数和全流固定的完整对象数，都计入显式 LFE。若[各段下混数不同](#自适应下混路数变化)，另报 `min_ajoc_downmix_count` 和 `max_ajoc_downmix_count`。统计范围覆盖所有解码完成的编码帧，含预卷和电影时间轴裁去的帧。实际导出的信号数以 `channels` 为准。只有对象导出提供 `objects`。例如 5.1 下混重构出 3 路动态对象和 1 路 LFE，核心和对象命令均报告 `ajoc_downmix_count=6`、`object_count=4`，分别导出 6 路和 4 路。宿主端静态核心下混的 `channel_mode` 为 3 或 4，对象数为零。

`ac4-ajoc-objects` 只接收纯干声 5.0 码流。`ac4-ajoc-wet` 支持干湿声重构，也可读取纯干声码流。对应的 C 接口从 ABI 1.66 起提供。`profile` 和 `stage` 表示所选解码路径。干湿声入口另报 `max_decorrelators`，表示所有输入帧声明的最大去相关器数量。该值为 0 表示纯干声，非零时湿声的实际贡献取决于启用标志、矩阵增益和输入信号。

[Part 2 表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157) 的兼容级别 1、2 允许最多 15 个全频重构对象，级别 3 允许 17 个，级别 7 解除级别限制。Full 默认接收 1–17 个全频对象。级别 7 绑定身份时可[显式选择 30 路上限](ac4-oamd.md#全频信号上限)，干湿声入口可另带 1 路 LFE。一条流的采样率、帧率、分片数、输出路数、独立 LFE 和完整对象数固定。第一帧和序号为 0 的拼接帧默认要求全局独立。显式选择呈现时只要求本路径读取的音频、呈现及对象元数据可独立解码。

[§6.2.1.9](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=119) 的上混全频数量字段取四位值加一，结果为 16 时继续加上 `variable_bits(3)`。例如 SR15.9.5.1 使用 16 + 14，扩展部分占两个 4 位组。直接编码和 Full 共用 30 路全频上限，Full 各子流的矩阵行按上混声明次序交付。

## 多条 A-JOC 子流

[Part 2 §6.2.1.6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=117) 逐条发送 `b_ajoc` 与对应的上下混声明。ABI 1.131 的 `OOA_CAP_AC4_AJOC_SUBSTREAMS` 接受零标志查询。Python 通过 `library.feature_support('ac4_ajoc_substreams')` 查询。该能力随 A-JOC 重构表提供。选择相应的对象输出模式后，读取器自动按目录组合音频。

| 模式 | 组内输入 | 每个采样点的交付顺序 |
| --- | --- | --- |
| 自适应 Core | 全部为自适应下混，每条分别判断是否需要显式 Qin 顺序 | 独立 LFE 在前，各子流按自身的 Qin 顺序排列全频对象 |
| 自适应 Full | 全部为自适应下混 | 独立 LFE 在前，依次交付各子流的重构行 |
| 静态干湿声 Full | 各条为 5.0 或 5.1 下混 | 独立 LFE 在前，依次交付各子流的重构行 |
| 静态干声 Full | 全部为 5.0 下混且每条都只含干声矩阵 | 依次交付各子流的重构行 |

子流次序取组内声明顺序。物理载荷索引可在独立音频帧重排。静态 Core 仍只输出一条子流的 5.0 或 5.1。混合直接编码与 A-JOC、混合两种下混方式，以及多路独立 LFE 返回 `unsupported`。[§6.3.2.8.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=161) 和[§6.3.2.10.8.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=163) 要求忽略 A-JOC 声床声明中的 LFE 与 LFE2。`b_lfe` 只标识一路独立低频。[直接编码的同床双低频](ac4.md#直接声床中的双低频)另有明确定义的续接语法。

表 55 的轨道和重构对象限制按组内全频合计计算。OOA 将每组下混分析范围限定为 16 路全频信号，即使兼容级别为 7 也沿用该上限。Full 的 17 路默认或 30 路显式上限同样按组内合计计算。文件摘要的 `ajoc_downmix_count` 和 `object_count` 分别合计下混和重构路数，两者都计入独立 LFE。`max_decorrelators` 取所有帧、所有子流中单个矩阵的最大声明数。

[表 7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=44) 的独立 OAMD 子流可提供全组时序。各条音频子流也可使用自己的时序和渐变。每条子流独立保存 OAMD 预测、对白配置、干湿声矩阵、去相关器、QMF 和重采样历史。更新按采样偏移、输出信号编号排序。同一时刻只有部分信号更新时，其余信号继续原有过渡。槽位中的声床实例和动态对象序号各自从零开始，跨子流连续编号。按[§6.3.9.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=184)，`oamd_common_data` 对整组生效。读取器在解码各条子流的更新前合并所有显式声明。任一音频描述符都可为整组提供 [trim 和前后坐标变换](ac4-oamd.md#前后坐标变换)。例如一条子流仅含动态点，另一条子流含声床，前者声明的[分布许可](ac4-oamd.md#分布床)同样适用于后者的声床。

序号 0 拼接时，解码器先排空各子流的滤波器，再按新组的声明分配输入和重构行。保持相同的总输出宽度、LFE 模式及 Full 总路数时，可在拼接处更换子流数量和各自的宽度。连续段内每条子流的下混宽度与 Full 输出矩阵行数固定。

[自写向量](../../tests/ac4_adaptive.py)将两路下混和带 LFE 的五路下混放入同组，并交换物理载荷顺序。索引 11 和 13 的 Core、Full 共 132,210 个样值与独立余弦和、QMF、湿声卷积和重采样参考的最大绝对差小于 3.69×10⁻⁹。另以 5.1.4 核对两个时刻分别启动的干声、纯湿声和独立低频，覆盖 −6 dB 跨帧过渡与 −3 dB 低频。静态 Full 与分开解码的 PCM 逐值相同。三条自适应子流的 MP4 向量核对各自的 DSI 配置和跨帧裁剪。商业编码器对照待补。

## 多组主节目

同一呈现可以同时包含声道音频子流（CAS）和对象音频子流（OAS）。主节目读取器把各组放在共同的 [QMF 时钟](#qmf-时钟与边界)上。每个对象组可以使用直接编码、静态下混 A-JOC 或自适应下混 A-JOC，所有 A-JOC 组都交付 Full 重构结果。

| 输入范围 | 文件工具 | 最低 ABI 与能力查询 | Python 读取器 |
| --- | --- | --- | --- |
| 全部为对象组，至少一个 A-JOC 组 | `ac4-ajoc-main` | 1.132 · `OOA_CAP_AC4_AJOC_MAIN` | `library.ac4_reader(ajoc="main", bind_slots=True)` |
| 至少一个对象组，允许全部直接编码，也可搭配声道组 | `ac4-main` | 1.133 · `OOA_CAP_AC4_MAIN_GROUPS` | `library.ac4_reader(ajoc="main", bind_slots=True, grouped_channels=True)` |

```sh
ooa streams decode ac4-main programme.ac4 signals.f32le
ooa streams decode ac4-main programme.mp4 signals.f32le --coded-stream 1 --presentation-id 7 --timeline movie
```

C 以零标志查询相应能力，创建时设置 `OOA_AC4_AJOC_MAIN | OOA_AC4_AJOC_BIND_SLOTS`。第一种入口需要输出块至少覆盖 `slots`。第二种追加 `OOA_AC4_GROUPED_CHANNELS`，输出块须覆盖 `channel_signal_mask`。Python 用 `library.feature_support("ac4_ajoc_main")` 或 `library.feature_support("ac4_main_groups")` 查询。两种入口都接受帧率索引 0–13。分片输入再加 `OOA_AC4_HFR` 或 `hfr=True`，结束时排空至 `OOA_END`。

### 声道组与信号来源

声道组含一个本地 SIMPLE/ASF 子流。声道身份按 [Part 2 表 56](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=160) 和[解码平面顺序](ac4.md#part-2-声道组)绑定。模式 0、1、3–10 分别覆盖单声道、立体声、5.X 及三种 7.X。按 [Part 1 §4.3.3.7.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=77)，模式 2 的 3.0 在这里限于对白组。各组从原始频谱恢复声道，按 [Part 2 §4.8.3.9](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=45) 经过 QMF 分析与合成，再按所属编码帧重采样，保留最后一帧的右半窗。

每个 CAS 组占一个独立的固定声床实例。每个声道在每块偏移 0 收到一条路由状态，`active=1`、`gain=1`、`ramp_samples=0`。这些值由 libooa 提供，组增益已计入 PCM。对象组仍按码流中的 OAMD 时序、活动状态和增益交付。[OOA 扬声器渲染](ac4-scene.md)将 CAS 声道按固定声床路由。完整的 [Part 2 §5.10.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=101) 声道渲染、码流下混系数和相位处理、响度及对白增强留给后续处理。

`channel_signal_mask` 的第 i 位对应交错 PCM 的第 i 路和 `slots[i]`。置位表示来源是声道子流，其余信号来自对象子流，包括 OAMD 声床、ISF、动态点和对象组低频。若一个 5.1 声道组接在三路 A-JOC 信号之后，最后还有一个直接对象，则输出顺序为 LFE、三路重构信号、L、R、C、Ls、Rs、直接对象，掩码为 `0x1f1`。独立对象 LFE 保持对象来源。

- 文件工具默认 `--assignment declared`，可选 `distributed`。`ac4-main` 报告 `profile=ac4_main_groups`、`stage=main_qmf`。`ac4-ajoc-main` 报告 `profile=ac4_ajoc_main_objects`、`stage=ajoc_main_qmf`。重采样时为 `stage` 添加 `resampled_` 前缀。
- `channels`、`objects` 和 `object_count` 表示交付的总信号数，含 LFE。`ac4-main` 的 `channel_signal_count` 和 `object_signal_count` 分别为 CAS 和 OAS 输出路数，二者之和等于 `channels`。Python 块提供同名来源掩码、两类计数和总数 `object_count`。
- `main_groups` 为组数，`direct_object_count` 为直接编码信号数。LFE 计入所属来源。`ajoc_downmix_count` 统计最后一个已解码帧的 A-JOC 下混输入数，最小值和最大值覆盖全部解码帧。
- 组数、直接编码信号数和 CAS 掩码取自实际导出的 PCM。来源一致时，摘要在顶层报告这些字段和 CAS、OAS 路数。任一项变化时，摘要改在各条 [`slot_ranges`](ac4-mp4.md#按电影时间轴导出) 中逐段报告。两个 L/R 床在拼接处互换 CAS 与 OAS 来源时，槽位名称和实例号相同，掩码不同，输出分为两段。

### 角色与时钟

[Part 2 表 53–54](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=156)规定各组的角色。版本 1 常规呈现选用以下配置，所有组来自同一本地基本流，`rate_factor=1`。

| `presentation_config` | 组的选择 |
| --- | --- |
| 0 | 第一组为音乐和音效，第二组为对白 |
| 5 | 逐组按 `content_classifier` 确认角色。0、1、6、7 表示主节目或音乐和音效，4 表示对白。至少一组为主节目或音乐和音效 |

各对象组内部使用同一种编码和下混方式，允许多条音频子流及各自的分片边界。每个连续段内，组数、各位置的编码方式、输出宽度和低频模式保持固定。物理子流位置可在独立帧重排。每条音频只计入一次。附属音频、独立对白增强组、纯声道节目、跨 PID 组合及多路低频超出主节目模式范围。[主节目与解说的声道混音](ac4.md#主节目与解说混合)另有入口。

按 [Part 1 §6.2.19](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=272)，序号 0 的[独立拼接](ac4.md#对象信号的独立拼接)可重建主节目的组及各组的编码方式。拼接前后保持采样率、传输帧率、分片数、全频总路数和 LFE 路数。显式选择的呈现保持相同 ID。各段分别满足所选入口的编码范围，MP4 各样本还需匹配同一份 [DSI](ac4-mp4.md#从容器选择呈现)。

旧段先按原组宽、组增益和低频位置完成 QMF 尾部合成。新段从独立的重叠窗、矩阵、滤波器和对象预测状态起步，沿用上一传输帧的下一时钟相位。宿主逐块读取 `channel_signal_mask`、槽位和更新。预读和末尾排空时，这些信息仍对应所交付的 PCM。[播放中切换节目](ac4.md#播放中切换节目)保留各自的历史，只有码流中的拼接才重建各组。

[伪代码 25–26](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=171)给出呈现布局。对象呈现的 `pres_ch_mode=-1`。对象组全部为静态 A-JOC 时，核心布局由 A-JOC 下混决定，任一下混含 LFE 即为 5.1，否则为 5.0。模式 0–10 的声道组按表 71 保留该核心布局，包括声道组带有 LFE 的情况。含直接编码或自适应下混时，`pres_ch_mode_core=-1`。呈现级响度、DRC 和组增益只解析一次。各音频子流独立处理对白与 EMDF。

[表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157)的轨道上限按全呈现的声道、A-JOC 下混和直接编码全频信号合计，重构上限按 A-JOC 全频矩阵行合计。libooa 限定 A-JOC 全频输入共 16 路，最终全频输出共 17 路，级别 7 可用 [`OOA_AC4_WIDE_OBJECTS`](ac4-oamd.md#全频信号上限) 扩展到 30 路。可另带一路低频。

### 信号顺序和增益

输出按呈现引用顺序、组内声明顺序排列。各组沿用自身的绑定规则，动态序号和声床实例跨组连续编号。LFE 在第 0 路。声道组和直接编码声床中的 LFE 保留所属实例。各对象组分别解析 OAMD，可使用独立时序和公共控制，也可按 [§6.3.3.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=173) 引用同一条语法相容的 OAMD 子流。更新按块内时刻、输出编号排序。当前块只有一个分布标志，多个含床的组须采用相同分布许可。声道组采用固定路由，与启用分布的对象声床组合时返回 `unsupported`。

[§4.8.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=51)在各组渲染后应用组增益并合成。对 libooa 的线性扬声器渲染，组内各信号乘相同标量后再渲染与上述顺序等价。主节目模式在 QMF 和重采样输出端按所属编码帧的 [`sg_gain`](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=170) 缩放 PCM，报告 `group_gains_applied=true`。码值 0–62 对应 −0.25 dB 步进，63 静音。缺省为 0 dB，`b_keep` 沿用同一呈现的上帧值，拼接后从 0 dB 开始。对白用户增益取默认 0 dB。OAMD 活动状态和对象增益由宿主按属性时序应用一次。

[自写测试](../../tests/ac4_adaptive.py)以独立 IMDCT、QMF、湿声卷积和重采样公式核对 44,070 个样值，最大绝对差小于 3.60×10⁻⁹。另用四分片输入检查跨子流 5.1 床、独立时序、共享 OAMD、分布许可和 5.1.4 渲染。普通与分片 MP4 覆盖组序和物理位置重排、跨编码帧剪辑及 DSI 冲突。另用模式 0–10 的声道组与直接对象核对 QMF、LFE 和组增益，用两个呈现中的同名声床和不同组序核对来源掩码。商业编码器和解码器对照待补。

## 核心下混

[频谱解码](../../src/ac4/asf.cpp)按 5.X 声道元素处理 LFE、编组、M/S、SAP 和各轨变换，逐轨完成重叠相加。核心入口检查 A-JOC 控制头和必需字段的最短长度，按 `audio_size` 定位随后的音频元数据。上混数据的 Huffman 码字、差分预测与内嵌 OAMD 由对象入口检验。核心解码成功只证明下混路径。

[呈现元数据](../../src/ac4/asf_metadata.cpp)按 [Part 2 §§6.2.9、6.3.3.1.28](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=150) 使用 `pres_ch_mode=-1`，`pres_ch_mode_core=3` 或 `4`。解析时分别读取可选的立体声混合系数、对象响度校正和核心校正。对白响度和 DRC 来自呈现子流，`dialogue_present` 对应音频子流的 `b_de_data_present`。文件和宿主均保留处理前的电平。

## 自适应下混

ABI 1.72 的 Full 解码只交付重构对象。以零标志查询 `OOA_CAP_AC4_AJOC_ADAPTIVE`，创建时选择 `OOA_AC4_AJOC_ADAPTIVE`。Python 设置 `ajoc="adaptive"`。文件工具 `ac4-ajoc-adaptive` 报告 `profile=ac4_ajoc_adaptive_objects`，沿用干湿声模式的 `stage` 和 `max_decorrelators`。静态入口与自适应入口分别校验下混类型，包括输入数相同的情况。

[信号解析](../../src/ac4/asf.cpp)接收 1–16 路 SIMPLE/ASF 全频输入，可另带一路 LFE。兼容级别 1、2、3 分别限制为 6、8、10 路全频输入，级别 7 可用到 16 路。奇数轨末组可使用双轨加单轨或三轨。静音标志对应传输轨号，静音轨保留原位。每个主对白对象按实际全频下混数读取对白系数。输出保持在对白增强和响度处理之前。

Full 的下混输入支持纯动态对象、声道床或 ISF，也支持床或 ISF 后接动态对象。[Part 2 §6.3.2.8.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=161) 规定静态对象排在动态对象之前。[目录读取器](../../src/ac4/probe.cpp)按[§6.2.1.10](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=119)从床配置码、声道掩码、逐路分配或 ISF 配置取得静态对象数。纯动态模式取 0，声明床或 ISF 时须在 1 到全频输入数之间。按[§6.3.2.10.8.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=163)，床掩码内的两种 LFE 位均从计数中排除，低频信号由 `b_lfe` 单独声明。

按照[§6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127)和[§6.2.8.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=141)，第一段 OAMD 依次读取可选 LFE、静态对象和剩余的动态对象。每路都读取活动状态、增益和优先级，只有动态全频对象还带位置等渲染属性。例如五路全频输入采用四路 ISF 并另带 LFE 时，第一段有六路属性，只有第六路带位置。静态对象数变化须在可独立解码的音频帧生效，分片内保持一致。

按 [Part 2 伪码 14a、15](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=80) 构造矩阵输入。全频输入数 m 至多为 3 时保持原序。m 更大时将末尾 `2 + (m mod 2)` 路移到最前。例如五路编码轨 1、2、3、4、5 依次成为 3、4、5、1、2。LFE 绕过矩阵。干声和去相关输入矩阵各有 m 列。交付时全频对象按重构矩阵行序排列，独立 LFE 在第 0 路。

[两段 OAMD](../../src/ac4/oamd.cpp)分别预测下混和重构对象的位置、增益与活动状态。下混和上混段均可显式声明时序，或采用本帧独立 OAMD 子流中的[组时序](ac4-oamd.md#a-joc-组时序)。上混段还可按 [§6.3.4.7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=174) 在 `b_umx_timing=0` 且 `b_derive_timing_from_dmx=1` 时复用本帧下混段的时刻和渐变长度。上混的属性仍从第二段读取。跨帧预测、重置和序号为零的拼接分别作用于两套状态。

[公共前后坐标变换](ac4-oamd.md#前后坐标变换)只作用于交付给渲染器的动态点。自适应 Core 变换下混点，Full 变换重构点。例如 TOC 中启用两倍深度时，若下混点的 Y 为 32/62，上混点的 Y 为 9/62，Core 因结果超过后墙返回 `unsupported`，Full 仍用原始下混信号计算矩阵，并交付 Y 为 18/62 的点。

ABI 1.125 支持[按播放布局选择 trim](ac4-oamd.md#按扬声器布局选择-trim)，ABI 1.129 可同时[指定播放屏幕](ac4-oamd.md#按播放屏幕计算-trim)。自适应 Core 对下混段的动态点更新应用 trim，Full 只对重构后的动态点更新应用 trim。干湿声矩阵、独立 LFE 以及交付给宿主的对象 PCM 均保持原值。

### 自适应下混路数变化

自适应 Full 在[独立拼接](ac4.md#对象信号的独立拼接)时允许重新声明下混的全频路数 m。每段仍按本段的兼容级别限制 m。解码器先用旧段的全部输入补齐 IMDCT 右半窗，按旧矩阵排空 QMF。新段根据 m 重建变换、QMF 和下混 OAMD 历史，重新计算 Qin 顺序和矩阵列数。上混行数与独立 LFE 保持固定，输出块的属性与身份随原 PCM 一起交付。自适应 Core 直接交付下混，路数变化返回 `OOA_UNSUPPORTED`。静态入口仍使用固定的 5.0 或 5.1 下混。

[测试](../../tests/ac4_adaptive.py)在 120000/1001 fps 下依次发送 4、1、3 路全频输入，三段都含独立 LFE，重构五路全频对象。序号 0、0、0、1、2 对应相位 0、1、2、1、2，输出 2,002 帧、六路共 12,012 个采样值，与独立余弦和、QMF 及重采样卷积的绝对差小于 2×10⁻⁸。文件摘要中的最小、最大及末段下混数依次为 2、5、4。[MP4 的 DSI v1](ac4-mp4.md#从容器选择呈现) 另按样本核对上下混数量，拼接后与声明冲突仍会报错。

### 下混对象的声床信息

[Part 2 §§6.2.3.4、6.2.3.6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127) 允许在下混对象属性和上混矩阵之间携带 `ajoc_bed_info`。当 `b_oamd_extension_present=1` 时，`variable_bits(3) + 1` 给出扩展字节数。计数从长度码之后的第一位起算。一位存在标志和可选的三位计数都在这段长度内，剩余的 `skip_data` 按位跨过。Core 在下一位检查矩阵头，Full 从该位开始重构。

[§6.3.6.7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=178) 的计数表明有多少个对象带有声床渲染信息。两段的扬声器身份仍分别来自 TOC 的下混和上混分配。`ajoc_bed_info` 本身没有扬声器标签、混音系数或[分布许可](ac4-oamd.md#分布床)。libooa 在扩展越过音频载荷或显式计数超过下混对象总数时报告 `OOA_STAGE_OAMD` 损坏。[分片测试](../../tests/ac4_adaptive.py)核对 5.0 声床、独立 LFE 与可选动态点的两段 PCM、槽位和时序。

## 自适应 Core

自适应 Core 从 ABI 1.73 起读取第一段 OAMD 的下混时间表和属性，交付 1–16 路全频动态对象与可选 LFE。参见 [Part 2 表 7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=44) 和 [§6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127)。Core 校验上混控制头后按音频载荷边界跳过上混数据。上混的矩阵、去相关器和第二段属性由 Full 验证。默认接收动态全频对象与可选 LFE。含床或 ISF 的下混需显式请求[信号身份](#信号身份)。旧入口 `ac4-ajoc-core` 继续接收静态 5.0 和 5.1。

| 每条子流的全频下混 | 文件工具 | C 创建标志 | Python |
| --- | --- | --- | --- |
| 1–3 路 | `ac4-ajoc-adaptive-core` | `OOA_AC4_AJOC_ADAPTIVE_CORE` | `ajoc="adaptive_core"` |
| 1–16 路，显式选 Qin | `ac4-ajoc-adaptive-core-qin` | 上述标志按位或 `OOA_AC4_AJOC_QIN_ORDER` | `ajoc="adaptive_core", qin_order=True` |

在单条子流内部，四路起两种轨序出现差别。OOA 的 Qin 约定采用 [§5.8.2.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=96) 中 Core 对白处理的输入索引，按轮换后的顺序配对第一段 OAMD。LFE 单列在前。任一条子流有四路及以上全频输入时须显式选择此约定。[独立解码器对照](../../tools/ac4_interop/README.md)覆盖两种奇数编组和十六路下混。厂商编码的独立定位参考仍待核对。

Core 和 Full 从同一帧时刻开始，按 [§4.8.3.9](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=45) 与 [§§4.8.7–8](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=53) 经过 QMF 分析、合成及采样率转换。Core 将全频轨直接送到合成滤波器，旁通混合矩阵与去相关器。帧率索引 0–13 直接可用，和 Full 一样预读 1–3 个 AU，段尾反复排空至 `OOA_END`。文件摘要的 `profile` 为 `ac4_ajoc_adaptive_core`，`stage` 为 `ajoc_core_qmf` 或 `resampled_ajoc_core_qmf`，`downmix_order` 为 `qin`。`objects` 和 `channels` 是实际交付数，`object_count` 仍指目录声明的 Full 信号数。

## 信号身份

ABI 1.109 可按每个输出块的 `slots` 区分声床、ISF、动态对象和独立 LFE。查询 `OOA_CAP_AC4_AJOC_SLOTS` 后向[宿主读取器](../HOST_API.md#ac-4-的对象信号和更新)传入 `OOA_AC4_AJOC_BIND_SLOTS`，或在 Python 中选择 `bind_slots=True`。

| 读取方式 | 身份与时序来源 | 全频信号顺序 |
| --- | --- | --- |
| 自适应 Core | 下混分配、第一段 OAMD | 下混轨序，四路起显式选 Qin |
| 干声、干湿声或自适应 Full | 上混分配、第二段 OAMD | 重构矩阵的行顺序 |

每条子流可在下混和上混段分别声明一组声床或 ISF，后接零个或多个动态对象。两段的分配相互独立。读取器按所选输出的声明判断是否含[分布床](ac4-oamd.md#分布床)。例如下混是立体声床，上混重构三个动态点，公共分布标志为 1 时只有自适应 Core 需要显式允许分布床。`b_lfe` 单独声明的 LFE 不计作声床。[表 66](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=166) 的逐路分配在绑定时要求角色序号严格递增。

```sh
ooa streams decode ac4-ajoc-adaptive-core-qin input.ac4 downmix.f32le --assignment distributed
ooa streams decode ac4-ajoc-adaptive input.ac4 full.f32le --assignment declared
```

默认 `--assignment dynamic` 交付动态点和可选独立 LFE。`declared` 可绑定声床与 ISF，`distributed` 还接受分布床。静态 Core 输出 5.0 或 5.1 声道 PCM，`--assignment` 仅用于对象入口。

文件保留对象增益处理前的交错 PCM。`declared` 和 `distributed` 在 JSON 中按导出时间写入 `slot_ranges`。每段用 `first_frame` 和 `frames` 表示起点和长度，按实际 PCM 次序列出 `slots`。床用 `speaker` 和从零开始的 `instance`（零省略），ISF 用 `format`、`ring` 和从一开始的 `number`，动态对象用从零开始的 `ordinal`。`distributed` 另在每个区间写入布尔值 `distribute_bed_channels`。[电影时间轴](ac4-mp4.md#按电影时间轴导出)上，相邻区间的身份和分布标志均相同才合并，空白编辑保留间隔。

## 干声矩阵和内嵌 OAMD

[矩阵解码](../../src/ac4/ajoc_matrix.cpp)对每个 QMF 时隙、每个子带计算各路全频复数输入与当前干声矩阵行的乘积之和。对象行按码流顺序保留，非活动行的目标系数为零。稀疏模式中省略的输入列也以零为目标。

- [Part 2 §§5.7.3.1–3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=81) 将 64 个子带映射至 1、3、5、7、9、12、15 或 23 个参数带。干声粗、细量化分别有 51 和 101 级，湿声分别有 21 和 41 级。频率差分按相应级数取模。时间差分使用[上一参数点的量化索引](#跨帧时间差分)。独立音频子流重置预测状态。
- 依据 Part 2 §6.2.5.3 的 `b_dfonly` 条件，`ajoc_b_nodt` 仅在第一个参数点省略 `diff_type`。存在第二点时仍须读取该位。干声与湿声各自保存差分历史。
- 每帧可传 0、1 或 2 个参数点。起始时隙必须落在当前帧内，两个点按起始时隙严格递增。渐变长度 1–64 个时隙，可以跨越多个访问单元。零点帧沿用上次曲线及对应的对象活动状态。OOA 按 [§6.3.6.4.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=176) 文字定义，将 `start_pos` 计为第一步。长度为 `L` 时，第 `k` 个参与时隙的进度为 `k/L`，其中 `k=1…L`。新的参数点从前一槽实际值重新起算。该约定明确了伪码 17 中先输出再修改增量所产生的首槽歧义。
- [解码器](../../src/ac4/asf_decoder.cpp)继续读取 `ajoc_dmx_de_data`，按表 82 定界对白系数，再解析显式或继承的时序与 `oamd_dyndata_single`。支持 `b_dyn_objects_only=1` 的动态点对象，位置、增益、优先级、差分和复用沿用 [AC-4 OAMD](ac4-oamd.md) 的逐对象规则。属性独立性取自音频子流的 `b_audio_ndot`。每次更新的 `sample_offset` 等于起始偏移加 32 倍的 `block_offset_factor`。

宿主按 `object_updates` 获取活动状态、增益和位置等属性，文件导出只写 PCM。动态对象可使用[逐对象位置精化](ac4-oamd.md#扩展精度位置)和[分区控制](ac4-oamd.md#扬声器分区)。独立 OAMD 子流提供组时序，动态属性由音频子流交付。Full 只将下混的床和 ISF 信号用于矩阵重构，第一段对象增益留给 Core。MP4 的[表 E.15](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=238)按上混类型校验。床与 ISF 可按[扬声器布局](ac4-scene.md)渲染。A-SPX、响度与对白增益处理、商业编码器对照另行验证。

### 跨帧时间差分

[§5.7.3.2 伪码 16](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=82) 以对象行、输入列和参数带序号 `b` 定位上一次的量化索引。`DIFF_TIME` 按[当前精度的 DT 码本](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=133)解出有符号差分，再按当前级数 `N` 和步长 `s` 还原目标增益。

```text
q[b] = q_prev[b] + delta[b]       0 ≤ q[b] < N
gain[b] = (q[b] − floor(N/2)) × s
```

粗量化步长为 205/1024，细量化为 205/2048。例如干声由粗量化索引 30 切到细量化，差分为 +1 时，新的索引为 31，目标增益为 −19 × 205/2048。上一点的渐变尚未结束时，预测值仍取上一目标索引。时隙插值另从前一槽的实际增益开始。

参数带由多变少时，当前各带取上一点相同序号的索引，再按当前带表展开至 QMF 子带。改回较多参数带时，超出上一点带数的部分缺少预测量。此时发送 F0 和频率差分可建立新的完整向量，直接使用时间差分则返回 `unsupported`。差分结果越出当前量化表时返回 `corrupt`。

## 湿声矩阵与去相关

[Part 2 §§5.7.3.5–6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=88) 中，设全频输入向量为 `x`，干声矩阵为 `A`，湿声矩阵为 `W`。OOA 采用伪码 18 的顺序，先计算每个参数点的目标矩阵，再从前一时隙的实际值向目标插值。

1. 在每个参数点按各对象自己的分带展开到 64 个 QMF 子带。逐子带计算去相关输入矩阵 `D = |W|ᵀ A`，其中 `|W|` 为各元素的绝对值。
2. 分别插值 `A`、`W` 和 `D`。每个编号的去相关器逐时隙处理 `D x` 的对应一路，产生经瞬态衰减后的湿声信号 `y`。
3. 每个对象的合成输入取 `A x + W y` 的对应行。湿声系数在输出求和时保留符号。

[去相关器](../../src/ac4/ajoc_decorr.cpp)按去相关器在码流中的索引循环选择 D0、D2、D1，分别保留滤波和能量历史。[Part 1 表 197–201 和伪码 111–114](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=233) 将 0–6、7–22、23–63 号子带分别延迟 7、10、12 个时隙，再通过 7、4、2 阶全通滤波器。每个时隙按固定的 15 个参数带统计去相关器输入能量，用衰减峰值与平滑能量计算增益，作用于滤波器输出。伪码 112 中的 `prev` 取前一个 QMF 时隙的状态，跨访问单元连续传递。这些延迟只作用于湿声分量，交付时钟沿用同一套 QMF 裁剪规则。

### 逐帧改变去相关器数量

静态干湿声和自适应 Full 可在同一节目段内逐编码帧改变 `ajoc_num_decorr`（0–7）。[Part 2 §6.2.5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=131) 在每帧发送数量和启用掩码。[伪码 18](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=89) 用本帧的数量确定湿声矩阵的列数和去相关输入矩阵的行数。数量变化在该帧的第一个 QMF 时隙生效，输出对象数、顺序、LFE 和预读深度保持原值。

OOA 按以下约定管理跨帧状态。规范给出每帧的重构范围，移除后重新出现的编号如何初始化仍需外部编码器对照。

- 两帧共有的编号延续滤波、瞬态衰减和矩阵渐变。相依帧可按编号使用[时间差分](#跨帧时间差分)。独立音频帧重建量化预测。
- 数量减少时移除末尾编号，保留其余编号的当前增益和渐变目标。零参数点帧也可缩减。数量为零时只计算干声，合成滤波器继续输出已有的重叠部分。
- 新增编号从零增益和新的滤波器状态起步，包括移除后重新出现的编号。首个参数点用 F0 和频率差分或稀疏省略建立目标，同帧第二点即可使用时间差分。扩展时若整帧缺少参数点，或新增列直接引用旧预测，读取器返回 `unsupported`。

### 去相关器启用掩码

从 ABI 1.113 起，静态干湿声和自适应 Full 都支持逐编码帧改变 `ajoc_decorr_enable`。稀疏模式只为启用的编号传输列掩码。按[§6.3.6.2.7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=176)，每个参数点省略的湿声列以零为目标，后续时间差分也从该目标起算。稠密模式传输全部列。OOA 要求停用列的目标增益为零，检查范围包括稠密模式的每个参数点和零参数点帧继承的目标。

停用时，湿声矩阵对应列和去相关输入矩阵对应行按指定时隙渐变到零。零参数点帧延续已有曲线。输入降至零后，滤波器与瞬态衰减器仍按时隙推进。重新启用时，原编号沿用各自的延迟线、全通滤波与能量历史。

## LFE 信号顺序

仅含全频对象时，`channel_mode` 为 `OOA_AC4_OBJECT_SIGNALS`。带 LFE 的对象输出使用 `OOA_AC4_OBJECT_SIGNALS_LFE_FIRST`，文件摘要提供 `lfe_signal_index=0`。依据 [Part 2 §5.7.2 和伪码 15](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=80)，LFE 经过同样的 QMF 分析与合成，以单位增益旁通矩阵和去相关器。伪码 15 按上混分配中的 L、R、C 床声道数量确定 LFE 序号。导出时按 §6.2.3.4 的 OAMD 顺序将独立 LFE 统一置于第 0 路，PCM、身份和更新采用同一编号。

[Part 2 §6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127) 的上混矩阵和对白增强参数只计全频信号。内嵌 OAMD 则包含 LFE 的活动状态、增益与优先级。宿主按时间应用该路的活动状态和增益并送往 LFE 输出，坐标只用于动态对象。

## QMF 时钟与边界

令 F 为每个访问单元在重采样前的采样点数。每个 QMF 时隙占 64 点。[Part 1 表 188 和 §§5.7.1–4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=192)给出 PCM 延迟 D、控制延迟 C 和 SIMPLE 的六个历史时隙。[重构器](../../src/ac4/ajoc_qmf.cpp)在下混 IMDCT 序列的 P = C × F − D − 384 处使用首个矩阵参数，之前的输入用于预热分析滤波器。

OOA 把每个重构块的时钟原点放在对应 IMDCT 帧的半帧位置。恒定全带矩阵下，分析和合成滤波器组的冲激峰值延后 577 点，合成后裁剪 T = F / 2 + 577 − P 点。静态 Core 沿用 IMDCT 时钟，自适应 Core 与 Full 共享 QMF 时钟。下表各点数均为重采样前的值，预读深度按连续输入的 AU 数计。

| 帧率索引 | F | 每帧时隙 | P | T | 预读 AU |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0、1 | 1,920 | 30 | 1,248 | 289 | 1 |
| 2、13 | 2,048 | 32 | 1,312 | 289 | 1 |
| 3、4 | 1,536 | 24 | 1,056 | 289 | 1 |
| 5、6 | 960 | 15 | 576 | 481 | 2 |
| 7 | 1,024 | 16 | 608 | 481 | 2 |
| 8、9 | 768 | 12 | 480 | 481 | 2 |
| 10 | 512 | 8 | 352 | 481 | 2 |
| 11、12 | 384 | 6 | 288 | 481 | 3 |

索引 13 在 QMF 合成时多计算 5 槽，保留跨块的 31 点。索引 0–12 还需为[重采样器](../../src/ac4/resampler.cpp)提供右侧 64 点，合计多计算 6 或 9 槽，保留 95 点。重采样发生在矩阵、去相关与合成之后，包含独立 LFE。每个区间使用原始帧的相位，按[输出时钟](ac4.md#输出时钟)换算为 48 kHz。[OAMD](ac4-oamd.md)的偏移和过渡长度已经使用输出采样单位。

段末以一个全长零频谱变换完成 IMDCT 右半窗。随后继续以静音驱动滤波器，直至最后一帧的原有区间完整输出。重采样器在区间外使用静音。序号 0 的拼接先排空旧段，再重建控制和滤波状态。普通独立帧保留连续音频的重叠和滤波器历史。每个输入编码帧对应一个输出块，包括流尾仍待交付的 1–3 块。每次调用 `ac4_finish` 最多返回一块，直至 `OOA_END`。

## 可重复验证

[自适应向量](../../tests/fixtures/ac4_adaptive.py)分别为 16 路全频输入编码独立频谱。运行 `ooa.ac4_adaptive_cli` 和 `ooa.ac4_adaptive_python`，检查奇偶轨编组、静音掩码、矩阵差分、预读、LFE、继承时序和[电影时间轴](ac4-mp4.md#按电影时间轴导出)。[宿主测试](../../tests/ac4_adaptive.py)另以两段不同的属性历史检查继承前后的多次位置更新。逐路数值对照的范围见[验证记录](../VALIDATION.md#abi-172-的自适应-a-joc)。

[下混分配测试](../../tests/ac4_adaptive.py)在第一段 OAMD 中将首个床或 ISF 对象设为静音，Full 仍使用原始信号计算矩阵各行。七组自写向量覆盖五种分配语法、独立 LFE、干湿重构与重采样。248,390 个输出样值与直接公式的最大绝对差小于 3.69×10⁻⁹。四片传输的属性更新和 PCM 与整帧结果逐值相同。另测同轨 MP4 的动态对象声明、相依帧与分片内静态数量改变，以及重置后重新解码。

[核心向量](../../tests/ac4_ajoc_cli.py)用手算频谱、直接余弦和及卷积核对真实 5.0 和 5.1 采样值。[矩阵测试](../../tests/ac4_matrix_tests.cpp)覆盖码字、参数预测、跨帧插值和 64 个冲激相位。[干声向量](../../tests/ac4_ajoc_objects_cli.py)在独立 IMDCT 结果上计算恒定全频增益下的调制矩阵乘积及十个合成支路，核对连续五帧、六个信号的全部 61,440 个样本，并测试 64 槽增益变化、拼接、预卷和 MP4 裁剪。[宿主测试](../../tests/ac4_ajoc_host.py)核对分块、时间偏移、末块排空与错误后的重置。以上向量均由测试程序自行生成。

[量化切换向量](../../tests/fixtures/ac4_adaptive.py)让静态与自适应 Full 同时改变干声和湿声的量化精度，从 3 个参数带收缩至 1 个，并在 64 槽渐变期间切换目标。[逐样本测试](../../tests/ac4_ajoc_wet_cli.py)用直接 QMF 求和及去相关器冲激响应卷积，核对独立 LFE、干湿混合对象和纯湿声对象。时间差分与单独编码相同目标的频率差分产生相同 PCM。[分片测试](../../tests/ac4_hfr_ajoc.py)另核对两片和四片传输的对象更新与排空输出。

[30 行干声矩阵](../../tests/ac4_ajoc_objects_cli.py)以五条输入的独立余弦和及 QMF 参考计算六组不同增益，逐样本核对全部重构行。[干湿声测试](../../tests/ac4_ajoc_wet_cli.py)将 M1 输入去相关器，给 Z1 只送湿声，另核对旁通的 LFE。[宿主测试](../../tests/ac4_ajoc_host.py)在干声、干湿声和自适应 Full 中分别比较整帧与四片传输，覆盖两帧无新增控制点的相依帧。

[干湿声向量](../../tests/ac4_ajoc_wet_cli.py)在索引 13 上使用[自写的 5.0 和 5.1 码流](../../tests/fixtures/ac4_wet.py)，各含五帧。测试直接求和计算 IMDCT 和 QMF，用全通传递函数的冲激响应做卷积，再按 15 带计算瞬态衰减。两路干湿混合对象和一路纯湿声对象共核对 30,720 个采样。纯湿声行的首个非零样本索引为 `7 × 64 − 289 + 1 = 160`，其中首个合成窗系数为零。5.1 另核对 10,240 个 LFE 采样，并逐字节比较加入 LFE 前后的三路全频对象。测试还覆盖跨帧时间差分、44.1 kHz、7 个去相关器中的稀疏启用、默认上限下的 17 个全频对象加 LFE和 MP4 裁剪。

多帧率对照对每个索引逐点计算三路对象和独立 LFE，覆盖 340,276 个样值。索引 11 和 13 的 17+1 路另测 220,356 个样值。索引 3、8、11 的变相位拼接另测 78,480 个样值。总计 639,112 个样值，与直接公式的最大绝对差小于 9.58×10⁻⁹。干声测试另把 64 槽渐变放在当前 AU 的最后一个时隙，逐个核对后续 13 个 AU 的边界。测试同时覆盖 [MP4 编辑](ac4-mp4.md#按电影时间轴导出)、预卷、绑定更新及流尾排空。

[启停向量](../../tests/fixtures/ac4_adaptive.py)在五个编码帧依次使用 `100 → 001 → 000 → 001 → 100`，左端为编号 0。静态 5.1 与自适应单路全频加 LFE 各在索引 3、8、11、13 上重构一路干湿混合、一路纯湿声和独立 LFE。共 145,524 个样值与全程启用且显式编码零增益的稠密码流逐字节相同，与[直接公式](../../tests/ac4_ajoc_wet_cli.py)的最大绝对差小于 3.73×10⁻⁹。[宿主向量](../../tests/ac4_ajoc_host.py)检查每帧六槽时的三帧预读、预卷与排空。[分片向量](../../tests/ac4_hfr_ajoc.py)将每个编码帧拆成两片或四片，逐路比较重组前后的 PCM。

[数量变化向量](../../tests/fixtures/ac4_adaptive.py)在五帧依次声明 `1 → 3 → 1 → 0 → 3` 个去相关器。第二帧用时间差分改变编号 0 的目标，同时为编号 2 发送绝对值。接着两帧在 64 槽渐变期间逐次缩减，最后一帧重新启用湿声。[逐样本参考](../../tests/ac4_ajoc_wet_cli.py)为每个编号在连续存在的时段内单独做冲激响应卷积，核对静态 5.1 和自适应 Full 的 LFE、干湿混合及纯湿声输出。[分片测试](../../tests/ac4_hfr_ajoc.py)覆盖两片和四片传输。
