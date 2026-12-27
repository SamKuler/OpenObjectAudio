# MP4 与分片 MP4 中的 AC-4 检查

```sh
ooa streams inspect ac4 movie.mp4 --coded-stream 1
ooa streams inspect ac4-toc movie.mp4 --coded-stream 1
```

`--coded-stream` 按 `moov` 中所有 `trak` 的顺序从 0 编号，示例选择第二条轨。第一条命令检查各帧的 TOC 前缀，第二条还解析呈现、组和子流目录。两者都按编码顺序逐样本输出 JSONL，保留播放编辑列表可能裁掉的样本。以上两条命令用于元数据检查。[SIMPLE/ASF 解码](ac4.md#simpleasf-解码)另有命令，采用相同的轨道选择和样本边界。

## 样本位置与时间

每个 MP4 样本承载一个 `raw_ac4_frame`。[读取器](../../src/ac4/mp4.cpp)为它构造 [AC40 同步帧](ac4.md)，以便和裸流使用同一套检查。原始长度小于 65,535 字节时头长 4 字节，从 65,535 字节起使用 7 字节头。合成帧的 `crc` 为假。

| JSONL 字段 | 单位与起点 |
| --- | --- |
| `mp4_offset`、`mp4_bytes` | 原文件中样本首字节的绝对偏移和样本字节数 |
| `mp4_sync` | 容器标记的同步样本，与当前帧的 `b_iframe_global` 一致 |
| `offset`、`bytes` | 串联所选轨的 AC40 帧后的字节偏移和帧字节数，计入合成头 |
| `substreams[].byte_offset`、`audio_offset` | 相对当前 AC40 帧首字节的偏移。换算文件位置时，加上 `mp4_offset`，减去 `bytes - mp4_bytes` |
| `assembled[].fragments` | 每个 `frame_offset` 对应一个样本行的 `offset`。片段在文件中的起点是该行的 `mp4_offset + byte_offset − (bytes − mp4_bytes)`，长度为片段的 `byte_count` |
| `decode_time`、`duration` | 媒体时间轴上的解码起点和时长，以 `timescale` 个刻度为一秒。分片保留 `tfdt` 的起点 |
| `base_samples` | 基础采样率下按帧率与重采样相位计算的样本数，详见 [TS 103 190-2 §5.11](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=110) |
| `clock_delta_ticks` | 当前连续时间段内，容器累计时长减去按 `base_samples` 累计的时长，单位为媒体刻度。解码时间跳变时从新段起点重新累计 |

例如 29.97 fps、48 kHz 时，序号 0 到 4 共计 8,008 个采样点。若 48,000 刻度的样本表连续五次填写 1,601，最后一帧会报告 −3。按 240,000 刻度表示时，固定时长 8,008 与逐帧整数采样数有周期性偏差，五帧后回到零。检查器只报告差额，保留容器时间与原始序号。

媒体时间尺度和单帧时长采用 [ETSI TS 103 190-1 V1.4.1 表 E.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=304)。以 48 kHz、30000/1001 fps 为例，240,000 刻度时每帧 8,008 个刻度，48,000 刻度时每帧取 1,601 或 1,602。读取器核对每个样本的时长，保留容器给出的整数序列。索引 8 和 11 使用 240,000 刻度，44.1 kHz 只适用索引 13。

## 从容器选择呈现

```sh
ooa streams inspect ac4-toc movie.mp4 --coded-stream 1
ooa streams decode ac4-ajoc-adaptive movie.mp4 audio.f32le --coded-stream 1 --presentation-id 33 --timeline movie
ooa streams decode ac4-objects movie.mp4 signals.f32le --coded-stream 1 --assignment declared --timeline movie
```

`--coded-stream` 选择 MP4 轨，`--presentation-id` 或 `--presentation` 再选择轨内节目。详细检查的第一行报告 `dsi_version`。DSI v0 使用帧内 TOC 序号。DSI v1 的 `dsi_presentations` 为声明总数，`dsi_programs` 按容器顺序列出已识别条目，保留跳过未知版本后的原始 `index`。有唯一且相符的映射时，`toc_index` 指向首个样本的 `programs`。该映射只表示目录一致，实际解码能力取决于所选模式和载荷。

[解码路径](../../src/ac4/mp4.cpp)依据 [Part 2 附录 E.6.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=226) 先在 DSI v1 中选择，再按有效 ID 逐帧匹配 TOC。9 位扩展 ID 覆盖 5 位短 ID。匿名项要求两边都只有一个匿名呈现。省略选择参数时仍检查非空的 DSI v1，空 DSI 目录沿用单呈现 TOC。单组解码检查兼容级别、时钟、音频子流数、声道或对象编码，以及 A-JOC 模式与全频上下混数量。位置重排不影响按 ID 跟踪。

[`ac4-main` 与 `ac4-ajoc-main`](ac4-ajoc.md#多组主节目) 按呈现引用顺序逐组核对编码和信号类别。声道子流还核对全频扬声器组掩码。配置 5 同时匹配每组的内容分类。[附录 E.10.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=233)要求 `b_multi_pid` 与 TOC 一致。多组对象呈现及单组 A-JOC 呈现须置 `b_presentation_core_differs`。对象组全部为静态下混时，核心布局按表 E.14 取 5.0 或 5.1，声道组的 LFE 计入该组的输出。例如 5.1 声道组配静态 5.0 A-JOC，核心仍为 5.0。含直接对象或自适应下混时，核心按对象编码声明。

同一对象组可按[各条子流的下混类型](ac4-ajoc.md#同组中的两种下混)重构。单组的 DSI v1 使用配置 31。按[表 E.15](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=238) 逐条对照静态标志、上混全频路数和自适应下混全频路数。即使首条为静态 5.1，只要后续有自适应下混，呈现核心仍按对象编码声明。[回归测试](../../tests/ac4_adaptive.py)覆盖版本 1 内嵌组与版本 2 目录、两种下混共同重构、分片预卷、跨拼接重复剪辑和物理载荷换序。

[`ac4-mix`](ac4.md#主节目与解说混合) 按[附录 E.10–11](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=230) 将 DSI v1 两组描述与 TOC 中呈现引用的组逐项匹配。校验呈现时钟、组数、每组的子流数、编码类型、采样率倍数、声道掩码及呈现总布局。`presentation_config=5` 另核对决定主辅角色的 `content_classifier`。立体声主节目与单声道解说的呈现模式为立体声。5.1 主节目与带后环绕的 7.0 解说合为 7.1，要求 `dsi_presentation_ch_mode=6`。全频组掩码 `0x0f` 同时适用于该 7.0 和 7.1，读取器用呈现模式区分 LFE。

高帧率主辅混音中，一个 MP4 样本对应一个传输 AU。两组共用一个分片数，按每 2 或 4 个样本组装一个编码帧。切换按传输 AU 定位，电影编辑从混音后的 PCM 取样。[混音回归](../../tests/ac4_associated_mix.py)在普通 MP4 和非零 `tfdt` 的分片 MP4 上核对四片输入的末帧剪辑，取出切换点前后各 10 个采样点，并检查 DSI 与 TOC 的分片数冲突。

版本 1 单组单子流的解码还会校验 [DSI 采样率倍频与声道组](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=236)。声道呈现的 `dsi_presentation_ch_mode` 须与 TOC 的声道模式一致。同为七个主声道的布局还要区分后方、前宽和顶部扬声器。模式 0–10 按表 A.27 和附录 E.10.3 对照呈现、子流的全频组掩码。E.10.3 的计算省略 LFE 组，含 LFE 的模式以声道模式确定低频通道。组内有多条子流时，`ac4_substream_group_dsi` 的每一项按声明次序与 TOC 中的同位子流对照采样率倍频和 `b_ajoc`。A-JOC 另核对下混与上混数量。按[§6.3.3.1.27 伪代码 25](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=171)和[附录 E.10.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=232)，含对象的呈现要求 `b_presentation_channel_coded=0`，与子流数无关。详见[目录回归](../../tests/ac4_mp4.py)、[时钟与裁剪回归](../../tests/ac4_hfr_movie.py)和[多子流直接对象回归](../../tests/ac4_direct_substreams_mp4.py)。

### 直接对象的子流声明

直接对象按本地组绑定，组内可有多条音频子流。DSI v1 的[表 E.15](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=238)按组内声明次序描述各条子流。直接编码要求 `b_ajoc=0`，动态标志与 TOC 的 `b_dynamic_objects` 相符。动态子流的床和 ISF 标志都须为 0。启用 [`--assignment declared`](ac4.md#直接编码的床与-isf) 或 [`--assignment distributed`](ac4-oamd.md#分布床) 时，解码器还逐项核对静态子流的类别，续接子流与起始子流使用相同的类别标志。

| TOC 中的子流 | `b_substream_contains_bed_objects` | `b_substream_contains_dynamic_objects` | `b_substream_contains_ISF_objects` |
| --- | ---: | ---: | ---: |
| 动态对象，含可选的独立 LFE | 0 | 1 | 0 |
| 床起始（可含单个 LFE）或续接 | 1 | 0 | 0 |
| ISF 起始或续接 | 0 | 0 | 1 |

具体信号数、床掩码和 ISF 配置来自样本 TOC。物理载荷可以换序，DSI 对照仍按声明位置进行。类别冲突返回 `AC-4 substream coding disagrees with dac4`。目录中的 `toc_index` 只报告呈现匹配。需要完整的静态分配校验时，使用 `decode` 并选择 `--assignment declared` 或 `--assignment distributed`。

例如，[直接编码的 5.1 床](ac4.md#直接声床中的单个-lfe)在 `dac4` 中只置床标志。[容器测试](../../tests/ac4_objects_cli.py)核对三种等价的 TOC 声床声明，均导出 LFE 在首位的六路 PCM。将 DSI 改为动态对象或同时置床和动态标志时，解码器拒绝该子流。

## 按电影时间轴导出

```sh
ooa streams decode ac4-asf movie.mp4 movie.f32le --coded-stream 1 --timeline movie
ooa streams decode ac4-asf movie.mp4 coded.f32le --coded-stream 1 --timeline coded --preroll 2
ooa streams decode ac4-ajoc-wet movie.mp4 objects.f32le --coded-stream 1 --timeline movie
```

默认的 `coded` 模式按编码顺序交付，`--preroll` 可省略指定数量的开头编码帧。`movie` 模式以编辑列表控制播放范围，要求选择 MP4 轨并将手动预卷保持为零。两种模式都按顺序合成和滤波，保留跨 AU 历史。C 读取器接收宿主提供的编码样本，文件级编辑由文件工具处理。

- 编辑列表 `elst` 的版本 0、1 均可用。媒体编辑按 1 倍速读取。起点使用媒体刻度，时长使用电影刻度。区间左闭右开，保留落在区间内的采样点。媒体时间从首个样本的解码时刻映射到 PCM 第 0 点。任意顺序、重叠和重复引用均可用。
- `media_time=-1` 表示空编辑。此时用电影时间轴的累计时刻向上取整得到各段输出边界，空段写作静音。媒体段的末尾最多容许封装器将时长向上舍入到下一个电影刻度。媒体内容只取实际可用的 PCM。含空编辑时，[后续段的起点](../../src/container/pcm_edits.hpp)仍按累计电影时间计算，媒体段舍入留下的间隔为静音。
- 分片文件的最后一个媒体编辑可用[零时长](https://www.w3.org/TR/mse-byte-stream-format-isobmff/#initialization-segments)表示延续到轨道结尾。唯一的 `(duration=0, media_time=0)` 保留整轨，包括首个 `tfdt` 非零的情况。其他媒体起点须在轨道时间范围内。
- [时间轴实现](../../src/ac4/movie.hpp)对帧率索引 3、8、11 先读每个 AU 的前三字节，按实际序号与拼接相位确定总点数。在每个传输帧末尾核对容器累计时长与实际点数，偏差超过一个采样周期时，`movie` 返回时钟错误。即使后续帧抵消了偏差，也保留首次超差的位置。其余索引用固定帧长。每个 AU 只解码一次，按时间表写入所选区间，不在内存中保留整轨 PCM。

以 48 kHz、每帧 8,008 个媒体刻度、媒体时钟 240 kHz 为例，从第 8,008 个刻度开始播放时，首个保留的 PCM 样本下标为 1,602。三个 AU 从序号 0 开始可交付 4,804 个样本。即使把最后四个刻度单列为一段，输出仍为 4,804 个样本。

`frames` 是每声道输出点数，含静音和重复段。`access_units` 统计有 PCM 入选的源编码帧数，每个编码帧只计一次。`movie` 另报告 `decoded_access_units` 总解码数和 `empty_edit_frames` 空编辑点数。[测试](../../tests/ac4_movie_cli.py)逐字节核对单声道、立体声、5.1 与 7.1 的电影输出。

`--assignment distributed` 沿用 `--assignment declared` 的身份校验，为每段追加 `distribute_bed_channels`。标志变化会切分区间，重复编辑按实际输出顺序保留该值。

两种模式均导出对象干声，`--timeline movie` 按编辑列表选取、重排、重复片段或插入静音。需要[按扬声器布局选择 trim](ac4-oamd.md#按扬声器布局选择-trim)时，使用 C 或 Python 对象读取器逐个提交解封装后的 MP4 样本。宿主按编码时钟渲染对象，再按电影时间轴取样。

这两种模式下，JSON 的 `slot_ranges` 按输出 PCM 帧编号列出 `first_frame`、`frames` 和交错顺序的 `slots`。各路以 `kind` 区分床（`speaker` 和缺省为 0 的 `instance`）、ISF（`format`、`ring`、`number`）和动态点（`ordinal`）。相邻且身份与来源完全相同的区间合并，床实例变化时另起区间。空编辑写入静音并留出身份区间的空隙。[直接对象测试](../../tests/ac4_objects_cli.py)逐字节核对跨帧选取、空编辑和重复片段，并检查同宽床更换实例后的区间边界。

[`ac4-main` 的来源字段](ac4-ajoc.md#声道组与信号来源)跟随输出片段。表 E.15 的直接动态子流声明描述对象类别，各组的实际路数由 TOC 给出。例如，两个对象组之间夹一个立体声组，两侧共有三个动态点和一路独立低频。序号 0 拼接时，前组从一个动态点变为两个，后组从两个变为一个，独立低频从前组移至后组。输出保持六路，低频仍排首位，立体声掩码由 `0x0c` 变为 `0x18`。跨拼接重复剪辑时，每个 `slot_ranges` 区间标明对应掩码。若后段剪辑的起止时刻向上取整后落在同一 PCM 边界，输出只含前段，顶层掩码为 `0x0c`。[普通和分片 MP4 回归](../../tests/ac4_adaptive.py)覆盖整帧、两片、四片传输和非零 `tfdt`。

[直接对象 QMF](ac4.md#直接对象的-qmf-时钟)、自适应 Core 和 Full 都在 QMF 处理和重采样后执行电影时间轴编辑。[Core 验证](../../tests/ac4_adaptive_core.py)按下混信号宽度检查跨帧片段、重复片段和静音。

[自适应 A-JOC 测试](../../tests/ac4_adaptive.py)按 [Part 2 附录 E.10–11](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=236) 写入下混和上混全频计数，单独编码的 LFE 另计。逐帧绑定依据音频帧的 TOC。测试在普通和分片 MP4 上对照索引 3、11、13，检查大于 32 位的分片起点、跨帧重复剪辑和空编辑。

[A-JOC](ac4-ajoc.md#qmf-时钟与边界)按原始输入顺序重构信号，在重采样后按电影时钟取样。一个编码帧对应一个交付块，包括末尾排空的所有区间。`--preroll` 按编码帧数量跳过输出，保留重叠、矩阵、去相关和滤波历史。[干湿声测试](../../tests/ac4_ajoc_wet_cli.py)覆盖索引 3、8、11 的非零分片起点、跨越末帧的区间、空编辑和重复选取。

## 输入范围

- [分片对象](ac4.md#分片对象解码)的每个 MP4 样本对应一个传输帧。索引 8 和 11 的媒体时钟为 240,000 Hz，单样本时长分别为 4,004 和 2,002 刻度。编码帧收齐后一次解码，再按电影时间轴取样。[回归测试](../../tests/ac4_hfr_movie.py)覆盖 11 种映射、非零 `tfdt`、空编辑、重复段和拼接跳相。240 kHz 时钟下，累计偏差 ±5 刻度时可以跨拼接边界重复裁切，偏差 −6 或 +7 刻度的用例只可按编码顺序导出。
- 文件从 `ftyp` 开始，含 `moov` 和同一文件内的媒体数据。分片文件包含初始化信息和相应的 `moof`、`mdat`。每个样本完整落在一个 `mdat` 负载内，大小范围为 1 至 16,777,215 字节，实际内容还须通过帧检查。
- 支持 `soun` 轨、单个 `ac-4` 样本项和一个 `dac4` 盒。基础采样率与呈现结构取自样本 TOC。读取器核对 DSI 与 TOC 的码流版本、基础采样率和帧率索引，并将 `stss` 或分片样本标志与 `b_iframe_global` 对照。每个分片的首样本必须为同步样本。
- [Part 1 附录 E](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=303) 的 DSI v0 按字段定位各呈现，并核对呈现数。[Part 2 V1.3.1 §E.6.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=226) 允许 DSI v1 与 TOC 的呈现数量和顺序有别。读取器在各自的 `pres_bytes` 范围内检查版本 0、1 呈现字段的长度，按声明长度跳过未知呈现版本。版本 1 音频呈现按表 E.12–13 检查倍率和分片组合。详细目录与解码路径均按有效呈现 ID 匹配两侧时钟，扩展 ID 优先。码流版本 1 的[内嵌呈现](ac4.md#内嵌呈现)与码流版本 2 的版本 1 呈现共用这一规则。两侧都只有一个匿名呈现时直接比较。目录中的 `programs` 取自帧内 TOC。标签解析及完整一致性认证超出当前范围。
- 外部媒体引用、加密样本项、独立媒体分片和非零合成时间偏移超出此入口的支持范围。

`tests/ac4_mp4.py` 用自写样本表和分片构造文件，按帧对照同步流目录。另用 FFprobe 9.1 的 `-ignore_editlist 1 -show_packets -show_data_hash sha256` 核对了 8 份普通和分片文件的 24 个样本。两条路径报告的时基、解码点、时长、偏移、长度与同步标志一致。按检查器给出的文件位置截取样本，摘要与 FFprobe 逐项一致。
