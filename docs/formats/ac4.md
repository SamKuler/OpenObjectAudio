# AC-4 同步帧、呈现与子流目录

| 命令 | 每帧检查范围 |
| --- | --- |
| `ooa streams inspect ac4 INPUT` | 同步帧、CRC、TOC（目录）前缀中的版本、序号、基础采样率、帧率和呈现数量 |
| `ooa streams inspect ac4-toc INPUT` | 继续解析呈现、子流组、声道或对象配置、子流索引表及音频数据范围，重组本地音频子流的高帧率分片 |

基本流输入从同步字开始，格式为 [ETSI TS 103 190-1 V1.4.1 附录 G](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=315) 定义的连续 `ac4_syncframe`。[MP4 与分片 MP4](ac4-mp4.md) 的 `raw_ac4_frame` 由样本表定界。追加 `--coded-stream N` 选择轨道，索引从 0 开始。

## 分块读取

库内的 [`probe_ac4_frame` 和 `inspect_ac4_frame`](../../include/ooa/ac4_probe.hpp) 每次处理输入开头的一帧。前者读取前缀，后者在工作线程上分配并返回目录。调用方保留尚未消费的字节。目录持有解析结果，诊断文本具有静态生存期。

| 状态 | 调用方操作 |
| --- | --- |
| `need_input` | 保留前缀，追加到总计 `required_bytes` 字节后重新提交。读取长度字段期间可能需要再次补充。 |
| `frame_ready` | 读取 `frame`，按 `consumed_bytes` 前移一帧，继续提交剩余字节。 |
| `end` | 已设置 `at_end=true` 且剩余字节为空。 |
| `error` | 检查当前帧起点和 `error`。最终输入中的残缺帧也会返回此状态。 |

只有 `frame_ready` 消费输入。读取最后一块后，持续设置 `at_end=true` 直至返回 `end` 或 `error`。[实现](../../src/ac4/probe.cpp)按长度前移，帧内出现的同步字节属于该帧。

## 长度与 CRC

`raw_frame_bytes` 取同步字之后的 16 位大端长度。读到 `FFFF` 时，改用紧随其后的 24 位大端长度。`byte_count` 还计入 4 或 7 字节帧头以及可选的 2 字节 CRC，最大为 16,777,224 字节。

- `AC40` 的 `crc_present` 为假。
- `AC41` 的 `crc_present` 为真。按附录 G.4.2，从长度字段首字节到 CRC 末字节计算余数，包括扩展长度的 `FFFF`。生成多项式为 `0x18005`，寄存器初值和最终异或值均为零，按最高位优先处理，余数为零时通过。

## 时间与呈现

TOC 前缀止于 `payload_base`，语法见 [TS 103 190-1 §4.2.3.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=28) 和 [TS 103 190-2 V1.3.1 §6.2.1.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=112)。版本 0、1、2 共用这段语法。遇到版本扩展标志时，版本至少为 3，检查器报告版本超出范围。

| 字段 | 含义 |
| --- | --- |
| `sequence_counter` | 当前帧序号，范围 0–1020。0 可标记拼接点，常规序列从 1020 回到 1。跨帧连续性由调用方判断。 |
| `sample_rate` | 基础采样率 44,100 或 48,000 Hz。子流的采样率倍数另行解析。 |
| `frame_rate_num / frame_rate_den` | 每秒同步帧数。48 kHz 的索引 3 为 30000/1001。索引 13 在 48 kHz 和 44.1 kHz 下分别为 375/16 和 11025/512。44.1 kHz 只能用索引 13。详见[表 82–84](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=73)。 |
| `iframe_global`、`presentations` | 全局 I 帧标志和本帧声明的呈现数量，数量允许为零。 |
| `payload_base` | 从字节对齐的完整 TOC 末尾到首个子流的字节距离。 |

前缀检查核对剩余空间能否容纳呈现声明、子流索引表的最短语法及 `payload_base`。需要按呈现提取子流时使用 `inspect_ac4_frame`。

### 每帧的基础采样点数

[帧时钟](../../src/ac4/frame_clock.hpp)按 [TS 103 190-2 §5.11 表 47](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=110)给出 `resampler_phase` 和 `base_samples`。非零序号取模 5。序号 0 在首帧使用相位 0，在后续帧延续上一帧相位并循环递增。对分数帧率，取相邻两个有理边界分别向下取整后的差。例如 48 kHz、30000/1001 fps 的五相位依次占 1,601、1,602、1,601、1,602、1,602 点。

`base_samples` 是按帧头预测的基础采样率长度。子流倍频、实际解码和播放编辑另行处理。MP4 的 `duration` 则使用轨道 `timescale`，两者单位可能不同。

## 从呈现定位音频

目录按 [Part 2 表 4–5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=37) 区分码流版本与呈现版本。数组下标均从 0 开始。可选字段在 C++ 中用 `std::optional` 表示，JSON 省略缺失项。

1. 从 `programs` 读呈现。每项的 `version`、`id`、`config`、`md_compat` 分别表示呈现版本、标识、配置和解码器兼容级别。`enabled` 表示呈现是否启用，`pre_virtualized` 表示已预先虚拟化，`multi_pid` 表示跨多个 PID，`alternative` 表示可选呈现。`presentation_substream` 与 `emdf_substreams` 直接索引子流表。配置 6 只携带附加 EMDF 信息。
2. 按呈现内 `groups` 的角色顺序查顶层 `groups`。呈现版本 0 的每个音频描述对应一个独立组。码流版本 1 的配置 7 在限长区内携带呈现版本 1 和内联组。码流版本 2 的呈现版本 1、2 按显式组号共享组。组内 `content_classifier` 表示内容类别，`oamd_substream` 指向独立对象元数据子流。
3. 查组内 `audio`。每项的 `substream_index` 是首个音频子流，`hsf_substream` 指向高频扩展，`sample_rate` 已计入采样率倍数。外部组可仅有描述而缺少本流索引。`rate_factor` 指定从首个索引起连续读取的子流数，`independent_mask` 的第 i 位表示第 i 个子流能否独立于先前帧解码。
4. 从顶层 `substreams` 取字节区间。所有 `byte_offset` 和 `audio_offset` 都以本帧同步字为原点。首个子流位于帧头长度加 `toc_bytes` 加 `payload_base`，后续位置由[子流表](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=81)的长度累加得到。`size_present=false` 时，唯一子流的 `byte_count` 是到原始帧末尾的可用上限，可能包含尾部填充。

未分片音频的 `audio_offset`、`audio_bytes` 由子流内的 `audio_size` 定界，范围含音频对齐填充，随后是元数据。解码时，显式定长的音频和呈现子流在元数据之后只允许 0–7 位字节对齐。末个子流之后的帧级填充按 [Part 1 §4.3.1.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=71) 跳过。

Part 1 的呈现标识表示归属关系。[Part 2 §6.3.2.2.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157) 要求 `ac4_presentation_v1_info` 中显式提供的标识在当前目录内唯一。

## 内嵌呈现

ABI 1.89 的 `OOA_CAP_AC4_EMBEDDED` 覆盖[码流版本 1、配置 7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=37)内的版本 1 呈现。选择器使用限长区里的有效 ID、组和时钟。一个 TOC 可同时引用版本 0 的传统声道节目和内嵌节目。声道入口读取一个本地组的一条音频子流。主节目入口也可读取内嵌对象组中的[多条 A-JOC 子流](ac4-ajoc.md#同组中的两种下混)。

- 声道读取器启用 `OOA_AC4_GROUPED_CHANNELS`。直接对象与 A-JOC 沿用各自的模式和构建依赖。两片、四片输入还需 `OOA_AC4_HFR`。
- 音频子流的 `sus_ver` 决定音频元数据语法。版本 0 从内容分类推导关联音频和对白字段，版本 1 读显式对白标志。分片期间同一物理子流保持相同的字段布局。
- 呈现与音频分别按 `b_pres_ndot` 和 `b_audio_ndot` 更新 DRC 配置。输出的对话参考电平和 DRC 标记取呈现值，对白增强与 EMDF 取音频值。输入电平只用于报告，解码保持原始增益。
- [读取器测试](../../tests/ac4_embedded.py)覆盖节目切换、版本切换、两路配置独立更新、内层长度越界以及分片续接。容器中的 [DSI v1](ac4-mp4.md#输入范围) 按有效 ID 比较分片时钟。

## 选择呈现

同一条 AC-4 音轨可以同时携带多个版本的节目，例如不同语言的对白。目录能列出这些呈现，解码器每次读取其中一个。命令行先检查目录，再按标识或序号提取音频。

```sh
ooa streams inspect ac4-toc track.ac4
ooa streams decode ac4-asf track.ac4 main.f32le --presentation-id 7
ooa streams decode ac4-objects objects.ac4 pair.f32le --presentation 0
```

`--presentation-id` 按显式 ID 逐帧查找同一呈现，允许目录换序。Part 1 的归属 ID 可能重复，按 ID 查询要求唯一匹配。`--presentation` 从 0 开始，裸流取 TOC 位置，[MP4](ac4-mp4.md#从容器选择呈现) 有 DSI v1 时取容器位置。单呈现输入可省略选择参数。解码摘要中的 `presentation_index`、`presentation_count` 和 `presentation_id` 描述首个编码帧的 TOC，预卷保留该起点。缺少标识时 ID 为 `null`。

[Part 2 §4.8.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=40)允许目录顺序和数量变化。libooa 只解码选中的已启用呈现，所需音频范围和模式由相应的解码命令决定。单组声道解码和静态 A-JOC Core 使用一个本地音频子流。[直接对象](#多子流直接对象)和 [A-JOC 对象输出](ac4-ajoc.md#多条-a-joc-子流)可由同组多条子流组成。[`ac4-main`](ac4-ajoc.md#多组主节目) 同步主节目的对象组与可选声道组，同一对象组可组合[直接编码与 A-JOC](ac4-ajoc.md#同组直接编码与-a-joc)，也可同时采用[两种下混](ac4-ajoc.md#同组中的两种下混)。`ac4-mix` 读取两个声道组，支持[主节目与解说混合](#主节目与解说混合)。替代呈现仍待实现。[跨 PID 组装](#跨-pid-组装)只交付子流，尚未接入解码。

- 显式选择时，其他呈现可以处于相依帧或分片中段。所选音频、呈现元数据和解码所需的 OAMD 必须能独立起播。输出块的 `independent` 保留全局标志。
- 显式选择时锁定所选 ID。按位置选择后 ID 改变、匹配项缺失或禁用时停止解码。省略选择器时，唯一呈现可在独立帧建立新身份。两种入口都按音频、呈现和 OAMD 的实际来源管理历史。相依载荷更换来源返回 `OOA_UNSUPPORTED`。独立帧允许重排物理槽位。序号 0 开始新的拼接段，清空旧对象位置。
- 先检查完整目录和未分片音频的长度。多个呈现可共享同一子流，引用它们的描述须有一致的编码语法、分片时钟和依赖标志。分片音频只重组目标子流，其他节目的分片完成时间独立。检查命令仍重组全目录并校验所有组的结束位置。

见 [C11](../HOST_API.md#ac-4-呈现选择)、[Python](../PYTHON.md#ac-4-呈现选择)和[混合帧率回归](../../tests/ac4_presentation_hfr.py)。

## 跨 PID 组装

[Part 2 §5.1.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=54) 允许一个呈现分布在多条 AC-4 基本流中，`b_multi_pid` 为真时本流 TOC 只给出自己携带的子流位置。该节规定需要的 PID 由传输层的服务信息指明，匹配方式由实现决定。源码树内的 [`Ac4EsmAssembler`](../../include/ooa/ac4_esm.hpp) 在工作线程上离线组装同一节目的多条基本流，按选中呈现交付子流。它不解复用传输流，不进入 C ABI，也不解码。

宿主先用 `add_stream` 登记 PID。第一条音频 PID 为主流，提供时间轴、帧头和呈现子流。其余音频 PID 提供本流 `b_substreams_present` 为真的组。EMDF PID 携带[配置 6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=115) 的纯 EMDF 呈现。之后每次 `push(pid, pts, pes)` 提交一个 PES 载荷。按[附录 D.2.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=220)，载荷以同步帧开头，可含多个完整帧。`pts` 是 33 位 PES 时间，同一载荷中后续帧的时间按帧率推算。流结束时调用 `finish` 交付剩余时刻。

### 匹配规则

以下均为 libooa 的约定。

- 各流的呈现按 `presentation_id` 匹配。`md_compat`、配置、组数、帧率倍数和 `b_multi_pid` 须一致，见 §5.1.2 注 2。主流呈现未设 `b_multi_pid` 时，只使用主流的组。
- 带 [`short_program_id`](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=156) 的流须相同，否则丢弃该帧。所有流的采样率、帧率索引和码流版本须相同。
- 每个角色位置的组只能由一条 PID 携带。不同呈现可以共享物理音频子流，单个呈现中每个物理音频子流只取一次，重复引用时报告空缺。各流对同一组的描述须相同，包括内容类别、编码方式、声道模式或对象数和采样率，物理索引与依赖标志除外。违反时该时刻作为空缺报告。
- 非主流帧与主流帧的时间差不超过半帧时属于同一时刻。主流建立时钟和段起点，提前到达的其他 PID 在各自的窗口中等待匹配。匹配时检查节目 ID、时钟及独立 EMDF 的配置 6 归属。

### 重排、重复与缺片

`window_frames` 默认 8，可设 1–64。主流时刻按时间排序。一个时刻收齐所有登记 PID 且紧接上一个已交付时刻时立即交付。待交付时刻超过窗口、出现跳变或调用 `finish` 时，最早的时刻强制交付或报告空缺。新段起点没有前驱，等窗口填满再交付，以容纳段首的乱序。

| 事件 | 条件 | 处理 |
| --- | --- | --- |
| `duplicate` | 与待交付或已交付时刻的同一 PID 字节相同 | 忽略 |
| `late` | 时刻已交付，字节不同 | 丢弃 |
| `conflict` | 同一待交付时刻、同一 PID 的字节不同 | 该时刻作为空缺 |
| `stale` | 非主流帧在窗口内没有对应主流帧 | 丢弃 |
| `gap` | 主流缺帧、序号跳号、组缺失或描述不符 | 不交付，所有组须重新起播 |
| `restart` | 空缺、辅助流序号中断或物理来源变化后仍依赖历史 | 不交付，继续等待 |
| `missing_emdf` | 登记的 EMDF PID 在该时刻缺帧 | 照常交付，`missing` 列出该 PID |
| `discontinuity` | 新的时间段 | 先清空旧段 |

重新起播要求组内所有音频子流的 `b_audio_ndot` 和 OAMD 的 `b_oamd_ndot` 为真，呈现子流要求 `b_pres_ndot` 为真。按交付顺序分别核对各路序号及音频、HSF、OAMD、呈现子流的物理来源。缺失的 PID 恢复后，期间的依赖帧逐个报告 `restart`，直到独立帧到达。

### 时钟跳变与旧元数据

主流收到传输层的 discontinuity 标志、序号 0，或其相邻两次到达的时间差超过一个窗口加半帧容差时，开始新的时间段。辅助 PID 先于主流进入新段时，宿主须在该 PID 的首个新 PES 上标记 discontinuity。切段时保留这些提前标记的新段帧，丢弃旧段中尚未配对的帧。`segment` 加 1，旧段的待交付时刻先交付或报告，旧段的迟到帧报告为 `late` 或 `stale`，不会进入新段。PTS 在 2<sup>33</sup> 处回绕时按最近值展开，不算跳变。

每个单元只含本时刻各 PID 的 EMDF 子流，来源包括所选呈现在各流的 `emdf_substreams` 和 EMDF PID 的配置 6 呈现。某个 PID 缺帧或 EMDF 无法解析时，单元不含该部分，不沿用前一时刻的数据。所有组、OAMD 和呈现子流同样只取自本时刻。

### 交付内容

`Ac4EsmUnit` 包含主流帧头、展开后的 90 kHz 时间、时间段、节目 ID、主流的呈现描述和呈现子流、按角色排序的组及其音频、HSF 与 OAMD 子流字节，以及 EMDF。各部分记录来源 PID 和该流内的子流索引，音频子流另记 `audio_size` 定界的区间。`independent` 表示整个单元可独立起播。

EMDF 子流按 [Part 1 表 18](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=34) 和[表 79](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=70) 解析为 `Ac4EmdfPayload`，`parse_ac4_emdf_payloads` 也可单独调用。载荷字节不要求字节对齐，结构体保存起始位位置和字节副本。

### 范围

- `rate_fraction` 大于 1 的跨 PID 呈现返回空缺，诊断为 `unsupported fragmented AC-4 presentation across PIDs`。替代呈现的 OAMD 选择不在范围内。
- ASF 解码器仍拒绝 `multi_pid` 呈现，组装结果尚未写回自包含码流或接入解码。
- 传输流解复用由宿主完成。

[测试](../../tests/ac4_esm_tests.cpp)使用自写 TOC：主流携带两个呈现，其中呈现 2 的法语对白组在辅助 PID 上，另有一条纯 EMDF 的 PID。覆盖顺序到达、TOC 换序、单个 PES 含两帧、三条 PID 各自提前或推迟、相邻主流帧互换、重复与冲突、各 PID 缺帧、依赖帧等待、前后跳变、旧段迟到帧、PTS 回绕、传输标志与序号 0、节目 ID 与组描述不符、同一组由两条 PID 携带及截断的 PES。每个交付单元的音频和 EMDF 标记字节都与其时刻一致。尚无第三方多 PID 码流的对照。

## 播放中切换节目

[多节目会话](../HOST_API.md#ac-4-多节目切换)在同一传输帧上解析一次目录，按 ID 跟踪全部预先登记的呈现。各路持续推进重叠窗、重采样、QMF 和对象历史。输出在共同的编码帧边界对齐，切换时继续使用目标节目的解码状态。区别于序号 0 指示的源拼接，切换本身保留各路历史。源拼接规则见 [TS 103 190-1 §6.2.19](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=272)。

例如一路每个传输 AU 交付一帧，另一路每四个 AU 交付一帧。首个公共区间含前一路的四块和后一路的一块。如果后一路还需一个完整编码帧预读，收到第八个传输 AU 后才可交付首个区间。每个节目的帧起点、目录位置和更新按原时钟保留。[Python 扬声器回放](../PYTHON.md#ac-4-多节目切换)在各自的渲染器上推进每个节目，只交付所选节目。声道和对象输出的响度匹配与交叉淡化由宿主控制。

## 高帧率音频分片

[Part 2 §5.1.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=56) 允许一个编码帧分布在 `rate_fraction` 为 2 或 4 的连续传输帧中。传输帧序号对该值取余，余数为 0 时开始重组，最后一片的余数为 `rate_fraction - 1`。同一目录可以同时包含两种分频。按 [§6.3.2.1.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=156)，只要有呈现处在续片位置，全局 I 帧标志就必须为 0。

`inspect_ac4_frame` 可以单独检查任一传输帧，`substreams` 中的区间只覆盖当前片段。跨帧处理时，每条基本流使用一个 `Ac4Assembler`。依次调用 `push(inspection, bytes, frame_offset)`，传入完整目录、对应的同步帧字节和帧起点。组装器按物理子流索引收集本地音频片段，共享子流只存一份。空片保留定位信息，长度头可以横跨多个片段。最后一片到达后，`completed` 返回组装后的子流字节及音频区间。

`ac4-toc` 在完成重组的帧上输出 `assembled` 数组。每项包含 `substream_index`、`rate_fraction`、`byte_count` 和相对组装后子流起点的 `audio_offset`、`audio_bytes`。`fragments` 按顺序记录各片的 `sequence`、`frame_offset`、`byte_offset` 和 `byte_count`。裸流中片段起点为 `frame_offset + byte_offset`。MP4 中先用 `frame_offset` 匹配输出行的 `offset`，再按 `mp4_offset + byte_offset - (bytes - mp4_bytes)` 换算文件位置。

序号 1020 的下一帧为 1。序号 0 开始新单元，随后任意非零序号仍须匹配片段顺序。当前单元内的漏片、错位、拼接中断、子流数量变化及音频配置冲突都会返回错误并清空缓存。主动跳转调用 `reset()`，流结束调用 `finish()` 检查未收齐的单元。目录检查的 `assembled` 只列出本流中的音频子流。解码器另行收集绑定所需的组元数据。

### 分片对象解码

版本 2 码流和[内嵌呈现](#内嵌呈现)可将一个编码帧拆成 2 或 4 个传输帧。每次解码一个已启用的版本 1 呈现，可选择单个本地组或[多组主节目](ac4-ajoc.md#多组主节目)。组内各音频子流采用 SIMPLE/ASF。多子流组可选[直接对象](#多子流直接对象)或 [A-JOC](ac4-ajoc.md#多条-a-joc-子流)。直接编码可带[独立 LFE](#直接对象的独立-lfe) 或[同床两路低频](#直接声床中的双低频)。`rate_factor` 固定为 1。支持[声道组](#part-2-声道组)、[直接对象](#直接编码的动态对象)、[静态与自适应 A-JOC](ac4-ajoc.md) 及各自的对象更新。多 PID、独立 EMDF 子流和高频扩展仍待支持。

| 每个编码帧的传输帧数 | 传输索引 `frame_rate_index` | 对应的编码索引 `audio_frame_rate_index` |
| ---: | --- | --- |
| 2 | 5、6、7、8、9、10、11、12 | 0、1、2、3、4、7、8、9 |
| 4 | 10、11、12 | 2、3、4 |

[解码器](../../src/ac4/asf_decoder.cpp)沿用目录的物理子流索引。音频和组 OAMD 按各自的分片位置拼接，允许空片。呈现子流须在首片完整给出，续片的呈现长度为零。首片的依赖标志决定本编码帧的解析方式。libooa 用首片传输序号初始化频谱噪声填充。对象更新偏移从整个编码帧的首个输出样本起算。

变换及 QMF 采用编码索引。[重采样器](../../src/ac4/resampler.cpp)在片间保留左右滤波历史，按每个传输帧的五相时钟计算采样位置和输出长度。序号 0 继承前一片的时钟相位，下一片可以恢复到不同相位。例如传输索引 11 的两片序号为 0、7，从相位 0 起算得到 400 + 401 = 801 点。整组只初始化一次信号解码状态。

`ooa streams decode` 的对象与 A-JOC 命令按 TOC 自动选择。分片输入的摘要中，`transmission_frames` 为全部物理帧数，`rate_fraction` 为每组片数。`access_units` 和 `--preroll` 以完整编码帧计。详见[容器时钟](ac4-mp4.md#按电影时间轴导出)、[C 读取器](../HOST_API.md#ac-4-的-c-接口)及 [Python](../PYTHON.md#ac-4-asf-解码)。

[直接对象](../../tests/ac4_hfr.py)与 [A-JOC](../../tests/ac4_hfr_ajoc.py)测试覆盖表中的 11 种组合、1020 回绕、序号 0 的拼接、跨片更新、缺片和末尾排空。测试采用自写码流。[ICL Forge 对照](../../tools/ac4_interop/README.md#高帧率分片)验证了连续流的帧长和对象属性。75 组切源中，[28 组拼接帧](../../tools/ac4_interop/README.md#拼接时钟的差异)相差一个样本，前后两帧的长度各自一致。第三方分片编码器的信号电平、时间起点及噪声种子仍待对照。

## 声道与对象声明

- 声道子流的 `channel_mode` 是 [Part 1 表 88](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=77) 或 [Part 2 表 56](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=160) 的 `ch_mode`。`channel_count` 为编码宽度，`original_channel_count` 按后环绕、中置和顶部存在标志折算原始宽度。例如 7.1.4 编码中的后环绕和两路顶部若标记为静音，原始宽度为 8。
- 对象子流的 `object_count` 按 [Part 2 §6.3.2.8–10](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=161) 读取。直接编码按表 60 计入全频信号和可选的单个 LFE，码字 5–7 保留。动态子流的 `lfe` 取自 `b_lfe`。床起始子流的 `lfe` 取自[声床声明](#直接声床中的单个-lfe)，含[同床双低频](#直接声床中的双低频)时，续接子流的对象数还计入 LFE2。A-JOC 的 `object_count` 对应完整模式，`ajoc_downmix_count` 对应核心下混，两者均计入显式 `b_lfe`。床或 ISF 的分配描述可以跨子流，单个描述的扬声器数与当前子流的信号数有别。
- 直接编码子流的 `dynamic_objects` 表示 `b_dynamic_objects`。C++ 目录的 [`Ac4Audio::direct_assignment`](../../include/ooa/ac4_probe.hpp) 保留床掩码、ISF 配置或续接类型。用 [`--assignment declared` 或 `--assignment distributed`](#直接编码的床与-isf) 查看解码后各路信号的身份。呈现的 `independent` 和组的 `oamd_independent` 分别记录呈现与 OAMD 子流的独立解码标志。

目录检查限制每帧最多 65,536 项描述与索引引用，拒绝越界索引、矛盾的共享组帧率、互相冲突的子流类型及超出子流的音频长度。版本 2 要求每个组都能从引用它的呈现确定帧率。语言标签、OAMD 扩展和保留数据按语法定界。

[离线测试](../../tests/ac4_probe_tests.cpp)使用自写单声道同步帧和目录向量，CRC 期望值由多项式长除法独立计算。目录向量以标记字节核对子流位置，覆盖共享组、内联组、分片、倍帧率、扩展长度和截断边界。该模块仅使用 OOA 的 `BitReader` 和 C++20 标准库。

## A-JOC 下混与对象重构

同一个静态 A-JOC 音频子流可分别导出下混声道或重构对象。自适应下混可交付[下混对象](ac4-ajoc.md#自适应-core)或[重构对象](ac4-ajoc.md#自适应下混)。单组入口使用已启用的版本 1 呈现、一个本地组和 SIMPLE/ASF 编码，可选[分片传输](#分片对象解码)。静态 Core 使用一条音频子流，三种 Full 及自适应 Core 支持[同组多条 A-JOC 子流](ac4-ajoc.md#多条-a-joc-子流)。

| 命令 | 交付内容 |
| --- | --- |
| `ooa streams decode ac4-main input.ac4 signals.f32le` | [多组主节目](ac4-ajoc.md#多组主节目)的直接对象、A-JOC Full 及可选声道组，按槽位报告编码来源 |
| `ooa streams decode ac4-ajoc-main input.ac4 signals.f32le` | [多组主节目](ac4-ajoc.md#多组主节目)的 A-JOC Full 和可选的直接对象组，按共同的 QMF 时钟同步，含组增益与信号身份 |
| `ooa streams decode ac4-ajoc-core input.ac4 bed.f32le` | 静态 5.0 或 5.1 下混，顺序为 L、R、C、Ls、Rs 和可选 LFE，采用下文的 IMDCT 输出时钟 |
| `ooa streams decode ac4-ajoc-objects input.ac4 signals.f32le` | 由静态 5.0 默认重构 1–17 路动态对象，使用干声矩阵和段内或[组时序](ac4-oamd.md#a-joc-组时序)。支持帧率索引 0–13 |
| `ooa streams decode ac4-ajoc-wet input.ac4 signals.f32le` | 同一帧率和时序，支持静态 5.0 或 5.1、0–7 个去相关器。带 LFE 时先交付该路，再交付全频对象，默认上限为 17 路 |
| `ooa streams decode ac4-ajoc-adaptive input.ac4 signals.f32le` | 以 1–16 路自适应下混和可选 LFE 重构动态对象。两段均可使用组时序，上混还可继承本帧的下混时序 |

兼容级别 7 的 Full 可用 `--assignment declared` 或 `--assignment distributed` 选择[最多 30 路全频信号](ac4-oamd.md#全频信号上限)。自适应 Core 和 Full 的[信号身份](ac4-ajoc.md#信号身份)可包含声床、ISF 和动态点。自适应 Core 使用 `ooa streams decode ac4-ajoc-adaptive-core`，单条子流含四路及以上全频下混时选用 `ac4-ajoc-adaptive-core-qin`。两个 Core 模式均按 `audio_size` 跳过上混载荷。对象解码逐行读取矩阵，按时隙和子带重构，再合成为 PCM。宿主使用 `OOA_AC4_AJOC_OBJECTS`、`OOA_AC4_AJOC_WET` 或 `OOA_AC4_AJOC_ADAPTIVE` 时随每块 PCM 获取对象更新。这三种单组 Full 在索引 0–12 还须启用 `OOA_AC4_AJOC_RATES`，逐块排空至 `OOA_END`。详见 [A-JOC 适用范围、QMF 时钟和验证向量](ac4-ajoc.md)。

## 直接编码的动态对象

```sh
ooa streams decode ac4-objects objects.ac4 objects.f32le
ooa streams decode ac4-objects movie.mp4 objects.f32le --coded-stream 1 --timeline movie
```

文件工具的 `ac4_direct_objects_asf` 输出按采样点交错的 float32 小端对象信号。`channels` 和 `objects` 都表示每个采样点的信号数。第 `t` 个采样点的第 `i` 个对象位于 `pcm[t * objects + i]`，序号从 0 起算。文件只含增益和空间处理前的 PCM，时间轴、预卷和 `stage` 与下文的声道解码相同。

默认的 `ac4-objects` 与 `ac4-objects-qmf` 直接导出动态对象信号，跳过 OAMD 绑定。`--assignment declared` 和 `--assignment distributed` 还会校验对象元数据。要取得特定播放布局的逐对象增益，可用 [C 或 Python 读取器的 `trim_layout`](ac4-oamd.md#按扬声器布局选择-trim)。屏幕锚定点还可通过 [`trim_screen`](ac4-oamd.md#按播放屏幕计算-trim) 指定播放屏幕。

[解码器](../../src/ac4/asf_decoder.cpp)接收版本 2 码流或[内嵌呈现](#内嵌呈现)中的一个已启用版本 1 呈现，要求一个本地组，组内一条音频子流或多条[直接对象子流](#多子流直接对象)，`md_compat` 为 1、2、3 或 7，`b_alternative=0`、`b_ajoc=0`。默认模式 `--assignment dynamic` 要求每条子流的 `b_dynamic_objects=1`。`b_lfe=1` 的子流见[直接对象的独立 LFE](#直接对象的独立-lfe)。每条流固定采样率、帧率和对象数，起始帧与序号 0 的拼接帧须能独立解码。

按 [Part 2 §6.2.3.2–3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=126)，1、2、3、5 个对象分别采用单路、双路、3.0、5.0 元素的编码语法。SIMPLE/ASF 频谱经矩阵还原后按元素输出顺序合成，每个对象独立保留重叠历史。扬声器角色与 ISF 位置取自所选呈现的分配信息。

按 [§4.8.5.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=51) 和 [§6.2.2.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=123)，`input_dialnorm_dbfs` 和 DRC 来自呈现子流。对白增强与内嵌 EMDF 计数来自音频子流。这两处工具配置分别按 `b_pres_ndot` 和 `b_audio_ndot` 延续。DRC 支持压缩曲线和单增益，按声道分组的增益和指定扬声器的对白增强超出对象解码范围。

### 直接编码的床与 ISF

```sh
ooa streams decode ac4-objects input.ac4 signals.f32le --assignment declared
ooa streams decode ac4-objects-qmf movie.mp4 signals-qmf.f32le --coded-stream 1 --timeline movie --assignment distributed
```

`declared` 和 `distributed` 都要求同组的独立 OAMD 子流。一个组可同时包含床、ISF 和动态对象，各子流按 TOC 声明次序连接。`substream_index` 只定位物理载荷。例如组内依次声明一个动态对象、立体声床和一个带独立 LFE 的动态对象，物理索引依次为 4、2、3。输出次序为 LFE、动态 0、L、R、动态 1。

[Part 2 §§6.3.2.10.6–8](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=163) 用 `b_bed_start` 和 `b_isf_start` 区分起始与续接。OOA 的[绑定器](../../src/ac4/direct_slots.hpp)将起始子流的声明展开为完整列表。从该子流开始，每条子流按自己的宽度取用连续条目，余下条目须由紧随其后的同类子流接齐。缺少起始声明、续接类型不同或总数不符时返回 `unsupported`。

- 床按[表 62](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=164)与[表 64、65](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=165)读取预设码、17 位逐扬声器掩码或 10 位组掩码，按表中声道次序展开。每次新建床时分配独立的 `instance`，从 0 起算。低频按[单路](#直接声床中的单个-lfe)或[同床双路](#直接声床中的双低频)规则绑定。
- ISF 按表 61 的 M、U、L、Z 环顺序展开，环内从 1 编号。配置 0–4 分别有 4、8、10、14、15 路。配置 5 对应 [SR15.9.5.1 的 30 路全频信号](ac4-oamd.md#全频信号上限)，可由六条各含 5 路的直接子流承载。各配置仍受 [`md_compat` 限制](#多子流直接对象)。
- 组内有声床且组 OAMD 的 `b_bed_object_chan_distribute=1` 时，选用 `--assignment distributed` 接收[分布床](ac4-oamd.md#分布床)。此规则也适用于仅含 LFE 的声床与全频动态子流同组的情况。`declared` 遇到分布床返回 `unsupported`。

两个命令都导出增益前的 PCM。JSON 摘要中的 [`slot_ranges`](ac4-mp4.md#按电影时间轴导出) 按实际写出的区间列出各路身份。`distributed` 还为每段写入布尔值 `distribute_bed_channels`，标志变化时另起区间。普通声床和没有床的组均报告 `false`。需要逐时刻的位置和增益时使用[宿主绑定接口](ac4-oamd.md#直接编码的信号身份)。

#### 直接声床中的单个 LFE

[Part 2 §6.3.2.10.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=162) 允许用 `bed_chan_assign_code` 或两种声床掩码声明 LFE。文件工具选择 `--assignment declared` 或 `--assignment distributed`。[C 和 Python 读取器](ac4-oamd.md#直接编码的信号身份)同时启用直接对象、OAMD 绑定、信号身份和 LFE。

按 [§6.3.2.10.6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=163)，单个 LFE 由该床在 TOC 中的起始子流承载。其他声床或动态子流可以排在它之前，物理载荷位置由 `substream_index` 指定。起始子流的信号数须覆盖从床首到 LFE 的全部条目，余下的全频信号可由后续子流接齐。例如 5.1 床可在首条子流传输 3 路全频和 LFE，在第二条子流传输其余 2 路全频。若首条只有 2 路全频加 LFE，第四项 LFE 就落在续接段，读取器返回 `unsupported`。

5.1 床可以用预设码 2、逐扬声器掩码 `0x3f` 或组掩码 `0x0f` 表示。单条子流承载整床时，三个顺序如下。

| 层次 | 顺序 |
| --- | --- |
| [音频载荷 §6.2.3.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=126) | 先读 LFE 的 `mono_data(1)`，再读 `n_objects_code=4` 对应的 5 路全频元素 |
| [组 OAMD §6.3.9.5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188) | 按声床表序读取 L、R、C、LFE、Ls、Rs 的属性 |
| PCM、`slots` 和同一时刻的更新 | LFE、L、R、C、Ls、Rs。原第四项增益对应输出信号 0 |

[宿主测试](../../tests/ac4_objects_host.py)用相同的音频载荷对照声床声明与动态对象的 `b_lfe`，核对直接解码和 QMF 输出的逐路 PCM。[多节目测试](../../tests/ac4_playback.py)验证共用音频时，两份独立 OAMD 各自保留 LFE 增益。

#### 直接声床中的双低频

[ETSI TS 103 190-2 §6.3.2.10.6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=163) 将同一床的 LFE 放在起始子流，LFE2 放在下一条续接子流。声床须同时声明两路低频，LFE2 对应逐扬声器掩码的 `0x10000` 位或组掩码的 `0x200` 位。两条子流各自的信号范围须覆盖按表 64、65 展开的低频位置。

例如 `0x20f` 声床的声明顺序为 `L R C LFE` 和 `Ls Rs LFE2`。读取器按各子流的首个低频元素分别解码，按声明次序绑定 OAMD，最后将 PCM、槽位和更新一起重排成 `LFE LFE2 L R C Ls Rs`。物理载荷顺序由 `substream_index` 决定。见[分路参考](../../tests/ac4_objects_host.py)和[节目切换](../../tests/ac4_direct_substreams.py)。

`ooa streams decode ac4-objects` 和 `ac4-objects-qmf` 在 `--assignment declared` 或 `--assignment distributed` 下识别双低频，摘要给出 `lfe_signal_index=0` 和 `lfe2_signal_index=1`。C 和 Python 另需显式启用[双低频绑定](../HOST_API.md#ac-4-的-c-接口)。搭配 A-JOC 或声道组时，使用[主节目的双低频入口](ac4-ajoc.md#主节目的双低频)。单独声明 LFE2、两个独立床各带 LFE、多条动态子流各带 `b_lfe` 和仅含低频的组返回 `unsupported`。

### 多子流直接对象

[Part 2 §6.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=112) 的 `ac4_substream_group_info` 可以用 `n_lf_substreams` 在一个组内声明多条音频子流。每条子流有各自的 `ac4_substream_info_obj`、`b_audio_ndot` 和物理索引。[§6.3.9.5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188) 规定组内对象按码流中的出现次序排列。组 OAMD 的 `oamd_dyndata_multi` 按声明次序绑定，与物理索引的排列无关。输出保留全频信号的相对次序，有 LFE 时将它移到第 0 路。

- 组内每条音频子流使用独立的物理槽位，单独解码频谱并保留工具配置。同一组内重复引用一个槽位返回 `unsupported`。[不同呈现可共享音频子流](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=33)。普通直接编码共享同一段频谱时，音频宽度、独立性、时钟和 LFE 编码语法需一致。各组可用独立 OAMD 将相同信号分别绑定为床或动态对象。多个组共用同一 OAMD 时，即使各组音频独立编码，按信号顺序展开的静态或动态属性也须逐路一致。内嵌替代呈现元数据沿用同类限制。对象的重叠窗、重采样和 QMF 历史按声明位置延续。独立帧可以重排物理槽位。相依子流须留在原槽位并保持语法，否则返回 `unsupported AC-4 dependent substream change`。
- 对白增强和 EMDF 计数取各子流之和或并集。对话参考电平和 DRC 仍来自呈现子流。
- 起始帧要求所有子流独立。所有子流和呈现、OAMD 都独立时须设置全局 I 帧标志。
- 每个连续段固定子流数和每条子流的对象数，可在[独立拼接](#对象信号的独立拼接)时重新编组。按[表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157)，兼容级别 1、2、3 分别允许 6、8、10 路全频对象。级别 7 在表中不限轨数，libooa 默认接收 1–17 路全频对象，绑定身份时可[显式扩展至 30 路](ac4-oamd.md#全频信号上限)，可另带 1 路 LFE 或同床的 LFE 与 LFE2。
- 分片传输时每条子流按自己的物理位置单独重组，各子流的片边界可以不同，允许空片。同组子流共享呈现的分片数，同一传输帧内收齐后一次解码。单元内子流换槽、漏片或错位返回错误，诊断位置为该编码帧首片的起点。
- 动态对象、床和 ISF 共用全频路数上限，`rate_fraction` 为 1、2、4。单路低频可由[动态子流](#直接对象的独立-lfe)或[声床](#直接声床中的单个-lfe)声明，双路低频须由[同一声床](#直接声床中的双低频)声明。[同组直接编码与 A-JOC](ac4-ajoc.md#同组直接编码与-a-joc)须选择 `ac4-ajoc-main` 或 `ac4-main`。[全组 A-JOC](ac4-ajoc.md#多条-a-joc-子流)使用独立的对象输出模式。
- ABI 1.103 起，宿主查询 `OOA_CAP_AC4_DIRECT_SUBSTREAMS`（Python 为 `ac4_direct_substreams`），按[三档能力](../HOST_API.md#ac-4-的-c-接口)区分未构建、单子流和同组多子流的库。该能力不增加创建标志，也不放开 LFE。同为 ABI 1.100，`b60ecd5` 之前构建的库拒绝多子流组，之后构建的库能解码，因此支持直接对象的旧库按单子流对待。

[30 路向量](../../tests/ac4_objects_host.py)将六个独立的 5.0 元素接成 SR15.9.5.1。在独立帧交换物理槽位，逐信号核对余弦合成结果。另以同床双低频和五条动态子流组成 32 路，核对分布标志、低频信号和四片传输下的重采样、预卷及排空。[容器测试](../../tests/ac4_direct_substreams_mp4.py)将六条 ISF 子流的同一段编码音频分别放入普通和分片 MP4，逐字节与整帧 QMF 输出比较。

[测试](../../tests/ac4_direct_substreams.py)用自写的两条单对象子流核对组合输出。每路 PCM 和更新与同一对象单独编码的流逐值相同，与独立余弦和的误差小于 2×10⁻⁸。覆盖子流物理换位、1+2、2+1 和 1+1+1 的对象次序、29.97 fps 重采样、第二路损坏后的定位与恢复、重置、短缓冲重试和节目切换。A-JOC 构建另以 `ooa.ac4_direct_substreams_qmf` 核对[QMF 时钟](#直接对象的-qmf-时钟)下的逐路输出。[分片与容器测试](../../tests/ac4_direct_substreams_mp4.py)沿用同一组信号和位置，覆盖表 18 的 11 种分片组合、普通 MP4、单段和两段分片 MP4、电影时间轴裁剪、拼接、单元内重置与缺片恢复，两路输出与整帧及单对象流逐值相同。[ICL Forge](../../tools/ac4_interop/README.md) 对同一组输入输出的对象次序和属性与 libooa 一致，两路 PCM 与其单流解码逐值相同。

### 对象信号的独立拼接

[Part 1 §4.3.3.2.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=72) 将 1020 → 1 和序号 0 后的第一个非零值列为正常计数。[§6.2.19](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=272) 给出受控拼接方法，在新源的独立帧上将 `sequence_counter` 置 0。解码该帧时须隔离旧源历史。libooa 仅在这个边界接受对象重新编组。普通 I 帧和计数回绕延续重叠窗及滤波历史。

- 新段默认要求全局 I 帧。显式选择呈现时，按 [Part 2 §4.5.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=35) 分别检查所选音频、呈现和所需的 OAMD 子流能否独立解码。[分片](#分片对象解码)时拼接标记位于首片。每个编码帧的全部分片共用一套编组。
- 同一读取器保持采样率、传输帧率、分片数、输出路数和低频路数。直接对象可重新分配全频对象、改变子流数量、移动承载 LFE 的子流并重新声明信号身份。[自适应 A-JOC Full](ac4-ajoc.md#自适应下混路数变化) 可在上混行数固定时改变下混路数。MP4 逐样本核对 [DSI v1](ac4-mp4.md#从容器选择呈现)。
- 旧段待交付的 PCM、信号身份和属性更新仍归原编码帧。QMF 输出先用旧段的变换和滤波器补齐剩余区间，再按新段配置重建。采样时钟按[表 47](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=110)延续，序号 0 取上一传输帧的下一相位，流首取 0。

[直接对象测试](../../tests/ac4_objects_host.py)将五路全频信号依次编为 2+3、5、1+3+1 三种组合，另带 LFE。三段先后声明双路床与动态点、5.1 床、动态点与 ISF。逐块核对 LFE 槽位与增益、全频身份和更新顺序。整帧及四片传输的 IMDCT、QMF 采样值分别与单子流编码逐值相同。

### 直接对象的独立 LFE

[Part 2 §6.2.1.11](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=120)、[§6.2.3.2–3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=126) 和[表 60](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=162) 对 `b_lfe=1` 的计数写法不一致。语法的循环按 `[0, 1, 2, 3, 5, 7][n_objects_code]` 列出对象，LFE 占第 0 项。表 60 记为 `[0, 1, 2, 3, 5][n_objects_code] + b_lfe`，码字 5–7 保留。`audio_data_objs()` 先以 `mono_data(1)` 读取 LFE，再按 `objs_to_channel_mode(n_objects)` 选择单路、双路、3.0 或 5.0 元素。

| 读法 | 元素对象数 | 码字 2 加 LFE 的信号 | 码字 4 加 LFE |
| --- | --- | --- | --- |
| B：表 60（采用） | `[0, 1, 2, 3, 5][code]`，LFE 另计 | LFE、双路元素两路，OAMD 三个对象 | LFE 加 5.0 元素 |
| A：语法循环计数 | 循环总数减去 LFE | LFE、单路元素一路，OAMD 两个对象 | 元素需四个对象，无对应元素 |
| C：表 60 总数直接选元素 | 计入 LFE 的总数 | LFE、3.0 元素三路，OAMD 四个对象 | 六个对象，无对应元素 |

libooa 采用 B。LFE 在元素前单独读取，固定整帧变换，不参与元素的矩阵。每条子流的信号依次为 LFE 和元素输出（L、R、C、Ls、Rs 顺序）。动态子流的 `oamd_dyndata_multi` 把 LFE 列为该子流的第 0 个对象，按非动态对象读取活动状态、增益和优先级，不读位置。按表 55 的注，LFE 不计入轨道上限，例如 `md_compat=1` 可容纳六路全频对象加 LFE。

- 组内仅一条子流带 LFE 时输出模式为 `OOA_AC4_OBJECT_SIGNALS_LFE_FIRST`，第 0 路为 LFE，全频对象按编码次序排在其后。仅含 LFE 的组返回 `unsupported AC-4 direct object group without full-band objects`。
- [§6.3.9.5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188) 规定 `oamd_dyndata_multi` 按各子流信号的出现次序排列，带 `b_lfe` 的动态子流中，LFE 位于组内序号 p（前面各子流的对象数之和）。解码器在该位置按非动态对象读取，不读位置。表 101 的增益码 11 复制同一块内前一对象的增益。libooa 与全频多子流组一样按组列表取前一对象，因此先按编码次序解析，再把编码序号 p 映射为第 0 路，序号小于 p 的信号各加一，其余不变。PCM、变换历史、重采样和 QMF 都按输出序号保存，LFE 与全频对象经过相同的滤波器组，换位不改变延迟、预读和帧数。
- 同一连续段内 LFE 所在的音频子流固定。物理载荷可在独立帧换位，承载 LFE 的子流可在[独立拼接](#对象信号的独立拼接)时更换。
- `b_lfe` 声明动态子流的 LFE。[声床中的 LFE](#直接声床中的单个-lfe)使用床的表序绑定。组内多条动态子流带 LFE 时返回 `unsupported AC-4 direct object group with several LFE signals`。
- 文件工具 `ac4-objects` 与 `ac4-objects-qmf` 接受独立 LFE，摘要追加 `"lfe_signal_index":0`。QMF 输出中 LFE 与全频对象一样单独经过分析和合成滤波器组。
- C 读取器先查询 `OOA_CAP_AC4_DIRECT_LFE`，再在 `OOA_AC4_DIRECT_OBJECTS` 上追加 `OOA_AC4_DIRECT_LFE`。ABI 1.102 只保证首条子流的 LFE。ABI 1.103 起，另有 `OOA_CAP_AC4_DIRECT_SUBSTREAMS` 时，组内任一条动态子流可带单个 LFE。Python 使用 `direct_lfe=True`，块的 `lfe_first` 为真。选项可与 OAMD 绑定、QMF 时钟、HFR 和呈现选择器组合，`reset` 保留选项。不带 LFE 的组仍交付 `OOA_AC4_OBJECT_SIGNALS`。
- 未追加该选项的读取器保持原有全频布局。遇到 `b_lfe=1` 时返回 `OOA_UNSUPPORTED`，诊断位于基础解码阶段，调用 `reset` 后可从独立帧重新解码全频对象。旧库将能力 65 报为 `OOA_UNSUPPORTED`，创建时也拒绝新标志。

[测试](../../tests/ac4_direct_lfe.py)使用自写码流。LFE 与余弦和的最大误差为 4.7×10⁻¹⁰，与 Part 1 5.1 元素中同一组 `mono_data(1)` 位的 LFE 逐值相同。同一频谱分别作为 LFE 和全频对象编码时，IMDCT 与 QMF 输出逐值相同，增益和延迟一致。码字 1–4 的全频对象与不带 LFE 的同一元素逐值相同。按 A、C 读法写出的载荷在 B 下分别报告 `truncated AC-4 ASF field` 和 `unsupported AC-4 stereo A-SPX`。测试另覆盖物理换位、两子流组合、默认的 17 路全频上限、2 片和 4 片分片及普通 MP4。LFE 在第二条子流时，IMDCT、29.97 fps 重采样、QMF、分片、MP4、绑定 OAMD 和相依帧更新均与 LFE 在首条子流的同一组信号逐值相同。LFE 在中间子流且与双路元素同组、或以码字 0 单独位于末条子流时，各路分别与余弦和一致。增益码 11 按编码次序在全频对象、LFE、全频对象之间传递。ICL Forge 只在同一子流内取前一对象，子流首个对象取 0 dB，因此跨子流复制增益时两者不同，与有无 LFE 无关，仍需外部编码器裁定。[C 宿主](../../tests/ac4_host.c)与 [Python](../../tests/ac4_direct_lfe.py) 经公开接口核对 LFE 与余弦和、全频信号与不带 LFE 的码流逐值相同、绑定增益与位置、QMF、短输出结构的重试、重置后的首帧、损坏 AU 的诊断及恢复。[Python 场景测试](ac4-scene.md#使用)另核对 LFE 增益渐变、左右声像、扬声器顺序和节目切换。[内部解码器回归](../../tests/ac4_oamd_tests.cpp)将同组两条子流与 OAMD 绑定，检查 LFE 增益、全频位置、相依帧预测及两种输出时钟下的信号次序。

[ICL Forge](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4/ERRATA.md#L622-L641) 采用同一读法。其解码器对上述 A、C 载荷同样拒绝。其编码器输出的“3.0 加 LFE、单路”两子流流和“5.0 加 LFE”单子流流，在 libooa QMF 输出中与其解码 PCM 相差 2,337 点，起始 352 点之后的每路相对误差不超过 1.2×10⁻⁷，LFE 标记、增益、优先级和全频位置一致。对 LFE 位于第二条子流、以及位于中间子流并与双路元素同组的自写码流，ICL Forge 把 LFE 列在编码序号 1。按上述映射后，其 PCM 与 libooa QMF 输出相差 2,337 点，起始 352 点之后的每路相对误差不超过 1.2×10⁻⁷（ICL Forge 输出按 1/32768 标度），LFE 标记、增益和全频位置一致。ICL Forge 拒绝码字 0 单独承载 LFE 的子流，与其位置无关。ICL Forge 与 libooa 依据同一份规范文本，不能替代商业编码器或解码器的对照。

### 直接对象的 QMF 时钟

`ooa streams decode ac4-objects-qmf objects.ac4 objects.f32le` 选择 `ac4_direct_objects_qmf`。该选项需要 `--with-ac4-ajoc`，沿用直接对象的轨序与输入范围。索引 13 的 `stage` 为 `direct_qmf`，其余索引为 `resampled_direct_qmf`。默认 `ac4-objects` 保持原有 IMDCT 输出。

依据 [Part 2 §4.8.3.9](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=45) 和 [§4.8.7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=53)，每路信号单独分析和合成，旁通上混矩阵。libooa 与[自适应 Core](ac4-ajoc.md#自适应-core)共用滤波历史规则、重采样相位和交付起点。内部 IMDCT 序列从半帧处开始取样，滤波器预读 1–3 个编码帧。输出仍从采样点 0 计时。[属性偏移](ac4-oamd.md)随所属 AU 交付，宿主按原始时间戳裁剪。

半帧起点是 libooa 的提取约定。第三方裸流的绝对起点和满刻度仍需对照。导出保留浮点幅值，容器的延迟补偿由[编辑列表](ac4-mp4.md#按电影时间轴导出)单独处理。

### 对象与 OAMD 绑定

[C 接口](../HOST_API.md#ac-4-的-c-接口)通过 `OOA_AC4_DIRECT_OBJECTS` 选择对象信号。全频组交付 `OOA_AC4_OBJECT_SIGNALS`，单路低频组交付 `OOA_AC4_OBJECT_SIGNALS_LFE_FIRST`，双路低频组交付 `OOA_AC4_OBJECT_SIGNALS_DUAL_LFE_FIRST`。叠加 `OOA_AC4_BIND_OAMD` 时，读取器要求独立的 OAMD 子流。[Python](../PYTHON.md#ac-4-asf-解码) 使用 `ac4_reader(direct_objects=True, bind_oamd=True)`。可另加 `OOA_AC4_DIRECT_QMF` 或 `direct_qmf=True`。在 OAMD 绑定上追加 `OOA_AC4_DIRECT_BIND_SLOTS` 或 `bind_slots=True` 可绑定[床、ISF 和动态对象](ac4-oamd.md#直接编码的信号身份)。[分布床](ac4-oamd.md#分布床)另需 ABI 1.112 的显式选项。

[OAMD 读取器](ac4-oamd.md)按 [§6.3.9.5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188) 将 `oamd_dyndata_multi` 逐对象对应到信号序号。宿主收到的 `object_updates` 按采样时刻、信号序号依次排列。`signal_index` 索引本块交错 PCM。`sample_offset` 从本块首个输出采样点算起，`ramp_samples` 以输出采样点计。重采样的前瞻同时延后交付 PCM 与对应的属性。某帧没有对象更新时，逐对象属性沿用前值，声床分布标志取本帧的公共数据。

- 每个更新给出活动状态、线性增益和归一化优先级。动态对象另有房间坐标。X 从左到右、Y 从前到后，范围均为 0 到 1。Z 从下到上，范围为 −1 到 1，屏幕中心高度为 0。
- 支持显式时序、标准及[扩展精度](ac4-oamd.md#扩展精度位置)的绝对和差分位置、属性复用及可选的[扬声器分区](ac4-oamd.md#扬声器分区)。首帧和拼接要求 `b_oamd_ndot=1`。[点对象渲染](ac4-scene.md)由 Python 调用库内扬声器渲染器完成。其他附加渲染参数和替代呈现另行处理。

[文件测试](../../tests/ac4_objects_cli.py)用自写码流、手算频谱矩阵、余弦和与直接卷积核对各对象的 PCM，并验证普通及分片 MP4 的裁剪。[宿主测试](../../tests/ac4_objects_host.py)覆盖输出身份、分块、前瞻与重置。

## SIMPLE/ASF 解码

`ooa streams decode ac4-asf` 解码 Part 1 内联声道或 [Part 2 单组声道](#part-2-声道组)的一个 SIMPLE/ASF 音频子流。参见[本地码表构建说明](../../third_party/etsi/README.md#ts-103-190-1-的-ac-4-asf-码表)。[C 接口](../HOST_API.md#ac-4-的-c-接口)、[Python](../PYTHON.md) 和码流工具共用同一解码器。

```sh
ooa streams decode ac4-asf track.ac4 output.f32le
ooa streams decode ac4-asf movie.mp4 output.f32le --coded-stream 1 --timeline movie
```

输出文件须为新路径，内容是无文件头的小端 float32。每帧按下表顺序逐采样交错。JSON 汇总给出 `profile`、`sample_rate`、`frame_rate_index`、`channels` 及声道身份。`frames` 按每声道的采样点数计，`access_units` 按参与输出的源访问单元数计。按[电影时间轴](ac4-mp4.md#按电影时间轴导出)导出时，重复引用只计一次。

| `channel_mode` | 布局 | PCM 顺序 | 文件工具的 `profile` |
| --- | --- | --- | --- |
| 0 | 单声道 | C | `ac4_mono_asf` |
| 1 | 立体声 | L、R | `ac4_stereo_asf` |
| 3 | 5.0 | L、R、C、Ls、Rs | `ac4_surround_asf` |
| 4 | 5.1 | L、R、C、Ls、Rs、LFE | `ac4_surround_asf` |
| 5、6 | 7.0、7.1 后环绕（3/4/0） | L、R、C、Ls、Rs、Lb、Rb，模式 6 追加 LFE | `ac4_surround_asf` |
| 7、8 | 7.0、7.1 前宽（5/2/0） | L、R、C、Ls、Rs、Lw、Rw，模式 8 追加 LFE | `ac4_surround_asf` |
| 9、10 | 7.0、7.1 前上方（3/2/2） | L、R、C、Ls、Rs、Tfl、Tfr，模式 10 追加 LFE | `ac4_surround_asf` |

文件工具按源布局导出。默认读取器接受单声道和立体声。ABI 1.62 的 `OOA_AC4_ASF_MULTICHANNEL` 和 Python 的 `ac4_reader(multichannel=True)` 将范围扩展至 5.1。

ABI 1.63 增加 `OOA_CAP_AC4_ASF_SEVEN_CHANNELS`。查询能力时将标志置零，创建时设置 `OOA_AC4_ASF_SEVEN_CHANNELS` 即可接受上表全部布局。传入的 `ooa_ac4_block` 须包含 `channel_mode` 字段。Python 使用 `ac4_reader(seven_channels=True)`，通过 `block.speakers` 读取声道顺序。切换布局时须重置读取器，即使前后声道数相同。

### Part 2 声道组

ABI 1.88 起，`OOA_CAP_AC4_GROUPED_CHANNELS` 表示读取器可以接收码流版本 2 中的版本 1 呈现。ABI 1.89 增加码流版本 1 的[内嵌呈现](#内嵌呈现)。所选呈现须启用，含一个本地声道组和一个音频子流，`b_alternative=0`、`rate_factor=1`。声道元素沿用[表 56](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=159)的模式 0、1 和 3–10。按[表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157)，兼容级别 0 至多两轨，1 至多六轨，2、3 和 7 可接收上述全部模式。

在声道宽度标志上加 `OOA_AC4_GROUPED_CHANNELS`，可选 `OOA_AC4_HFR` 接受两片或四片。Python 示例从带多个节目的流中读取 ID 33，`pcm` 按 `speakers` 顺序交错。

```python
with library.ac4_reader(grouped_channels=True, seven_channels=True,
                        hfr=True, presentation_id=33) as reader:
    for block in reader.decode(chunks):
        consume(block.start_sample, block.speakers, block.pcm)
```

[呈现子流](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=124)提供对话参考电平和 DRC，音频子流提供对白增强与内嵌 EMDF。分别依据 `b_pres_ndot` 和 `b_audio_ndot` 更新工具历史。跨分片的 DRC 子帧按完整编码帧长度解析。输出 PCM 保留输入电平，元数据报告工具是否存在。增益、对白增强和下混处理留给后续阶段。

[分组测试](../../tests/ac4_grouped_channels.py)用手算频谱和余弦和核对各声道，另与同系数 Part 1 输出比较。覆盖不同分片率的声道与对象节目切换、相依帧换源、物理槽位重排、拼接与重置。[电影测试](../../tests/ac4_mp4.py)核对扩展 ID、[扬声器身份](ac4-mp4.md#从容器选择呈现)、重复编辑和静音间隔。

### 声道与频谱

选中的版本 0 呈现须绑定一个全速本地音频子流。[频谱解码器](../../src/ac4/asf.cpp)按 [TS 103 190-1 §5.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=139) 读取区间、码书、符号、扩展幅值和差分比例因子。

立体声可独立声明两个声道的窗长、分组和频带数，或采用共享分组和以下变换。频谱先分别反量化并缩放，再按各频带的矩阵合成左右声道。

| `sap_mode` | 处理方式 |
| --- | --- |
| 0 | 保留 L、R |
| 1 | 按掩码选择 M/S 频带，其他频带保留 L、R |
| 2 | 全部频带做 M/S，左声道取和、右声道取差 |
| 3 | 每两个频带共享 SAP 系数。对启用的频带，记两路频谱为 M、D，增益为 g，左声道为 (1+g)M+D，右声道为 (1−g)M−D |

稀疏 SAP 在跳过频带对后，将下一频带对的预测起点置零。[V1.2.1 §5.3.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.02.01_60/ts_10319001v010201p.pdf#page=167)明确给出此赋值。[V1.4.1 §5.3.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=174)的伪码省略了这一步。

### 5.0 与 5.1

[`5_X_channel_element`](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=38) 的 SIMPLE 模式按 [§5.3.3–5.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=175) 恢复实际声道。5.1 的 LFE 最先编码，独立采用整帧变换，在 PCM 中排列于最后一路。其余五路按下表处理。

| 编码配置 | 频谱轨重构 |
| --- | --- |
| 0 | 前后各一对或左右各一对，另加中置。每对可独立分窗或共享频带 |
| 1 | 三路前方联合矩阵和一对环绕 |
| 2 | 四路前后联合矩阵和独立中置 |
| 3 | 五路联合矩阵 |

三路前方矩阵有 12 种选择。解码先恢复量化谱线，再按发送次序逐级应用 M/S 或 SAP。各声道独立保留重叠历史，按同一采样时钟交付。[表 86 和表 88](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=76)将 `md_compat=0` 限于两声道。3.0 频谱仅用于对白增强或音乐和效果配对白，独立主节目入口会拒绝 3.0。

### 7.0 与 7.1

按[表 86](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=76)，7.X 主节目要求 `md_compat` 为 4 或 7。[表 33](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=41) 的 SIMPLE 模式用两位表示编解码模式。7.1 先发送 LFE。其余七路沿用上表四种编码配置，并增加一对独立编码或联合编码的频谱轨。配置 0 和 2 的中置在附加声道之后发送。

解码按[表 182–183](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=181)分两步恢复声道。先处理各元素内部的 M/S 或 SAP，再将附加声道与同侧的基础声道配对。后环绕分别配 Ls、Rs，前宽和前上方分别配 L、R。`add_ch_base` 用于 A-CPL，SIMPLE 的配对由声道模式确定。

`b_use_sap_add_ch=0` 时直接输出第一步的结果，附加声道可以独立分窗。置 1 时，每侧单独读取一组 `chparam_info`，按上文的 `sap_mode` 矩阵变换同侧的两路频谱。根据 [§5.3.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=173) 对时频布局的要求，当前实现限定同侧两路的窗长、分组和各组频带数一致。左右两侧可以采用不同的窗序列。

[频谱测试](../../tests/ac4_asf_tests.cpp)核对矩阵、跨组预测和截断边界。[端到端测试](../../tests/ac4_surround_cli.py)给每条轨分配独立谱线，用手算矩阵结果和余弦和逐点核对 5.X、7.X PCM，另以直接卷积抽查重采样。[C 宿主测试](../../tests/ac4_host.c)检查输出结构长度和声道模式，[Python 测试](../../tests/ac4_surround_host.py)核对分块、逐 AU 输入与重置后的声道身份。

### 频谱噪声填充

[TS 103 190-1 §5.1.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=143)用已编码频带的平均功率作为噪声电平参考。按同组全部窗计算频带功率，首个非零频带也为其前面的空带提供参考。空带用 A.13 差分码字调整电平，转义值保留空带，并保持预测值和随机序列的位置。填充在左右声道矩阵运算前完成。

OOA 按表 42 和 §4.3.6.6.1 将存在位置 1 解释为启用。每条频谱轨依据本帧序号重新初始化随机序列。[伪代码 57](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=172)的两处自增按照伪代码 24 的每 255 次取值跳转关系执行。[噪声填充测试](../../tests/ac4_snf_cli.py)直接从固定附件中的 C.10 表读取随机数，用独立索引和余弦和核对 PCM。商业码流的双轨噪声相关性待独立解码器核验。

合成、重采样及主辅混音保留超过单位幅值的信号。实际输出超出 float32 可表示范围时中止解码，按发生溢出的音频区间报告源位置。由后续输入或排空触发的滤波错误归属于前一帧。

### 长短窗切换

按[表 99–103](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=84)，每帧分成 1 至 16 个变换块。1,536、1,920 和 2,048 点帧允许前后半帧使用不同窗长。等长的相邻窗可合为一组，窗长改变时自动起新组。例如 1,920 点帧可由一组两个 480 点窗加一个 960 点窗组成。

每个声道按组、频带、窗、谱线的次序读取频谱。组内各窗的同一频带共用比例因子，差分从上一非静音频带延续到下一组。启用 SAP 时间预测时，若相邻组的频带数相同，则从前一组同一带对预测；首组和频带数改变的组从本组低频向高频预测。

重叠相加时，在整帧缓冲区中央对齐相邻两块，按两者中较短的窗长交叉渐变。每次输出当前块长度的采样点，剩余部分和当前块未经加窗的右半段供下一块使用。各声道合成完整帧后统一重采样。[切换测试](../../tests/ac4_switch_cli.py)在一条绝对时间轴上逐样本核对长短窗和独立声道。

### 输出时钟

[时域合成](../../src/ac4/synthesis.cpp)以双精度 KISS FFT 执行 IMDCT，按 [§5.5 表 186](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=188) 选择 KBD 窗。左右声道各自保留重叠缓冲区，普通 I 帧延续历史。起始帧和序号为 0 的拼接帧须可独立解码。拼接隔离两侧的合成和滤波历史，序号 1,020 回绕至 1 时保持连续。

| 帧率索引 | 内部点数，按索引顺序 | 重采样比 | 每声道输出点数 |
| --- | --- | --- | --- |
| 0、3、5、8、11 | 1,920、1,536、960、768、384 | 1,001/960 | 2,002、1,601 或 1,602、1,001、800 或 801、400 或 401 |
| 1、4、6、9、12 | 1,920、1,536、960、768、384 | 25/24 | 2,000、1,600、1,000、800、400 |
| 2、7、10 | 2,048、1,024、512 | 15/16 | 1,920、960、480 |
| 13 | 2,048 | 1 | 2,048 |

索引 13 原样输出 44.1 或 48 kHz 的 IMDCT 重叠相加结果，标记为 `stage=imdct`。其余索引输出 48 kHz，标记为 `stage=resampled_imdct`。[表 83、84](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=74)规定变比。OOA 选用 [128 抽头四项 Nuttall 窗多相 sinc](../../src/ac4/resampler.cpp)，各相位按直流增益归一化，截止频率取 20 kHz 和较低奈奎斯特频率的中点。

中心滤波需要 64 个输入点前瞻。解码器收到下一帧后才交付前一帧，输出时刻仍由源采样点和五相时钟决定。流外信号按静默处理，结束时排空最后一个区间。`--preroll N` 对前 N 个区间完成解码和滤波，仅写出后续样本。输出时长按 TOC 计算，容器偏差见 [`clock_delta_ticks`](ac4-mp4.md)。

### 主节目与解说混合

[文件 ABI 1.2](../FILE_IO.md#文件混音与分支播放) 的 `ac4_mix` 和 [Python](../PYTHON.md#文件混音与分支播放) 与 CLI 共用 ASF 混音器。宿主按块接收 PCM，电影时间轴限顺序、无重叠编辑。

```sh
ooa streams decode ac4-mix input.ac4 mix.f32le --associated-gain -6
ooa streams decode ac4-mix input.ac4 mix.f32le --mix main --mix-switch 120:combined,480:associated
```

`ac4-mix` 解码一个版本 1 呈现中的主节目组和附属音频组，例如导演解说。按 [Part 2 表 53–54](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=156)，`presentation_config=2` 的第一组为主节目、第二组为附属音频。`presentation_config=5` 限两个组，按 `content_classifier` 区分：0、1、6、7 为主节目，2、3、5 为附属音频。缺少分类、两组同类或含对白组（4）时拒绝。

- 每组一个本地声道子流，`rate_factor=1`。两组共用基础采样率和呈现时钟，支持整帧及[两片、四片传输](#高帧率音频分片)。目录与音频的其余限制同 [Part 2 声道组](#part-2-声道组)。
- [表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157) 的 `md_compat` 按两组全频轨道之和计算，单独编码的 LFE 除外。0、1、2、3 级上限分别为 2、6、9、11，7 级允许更多轨道。即使仅导出主节目，两组也共同计入上限。
- 输出采用 [§6.3.3.1.27 伪代码 25](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=171) 的 `pres_ch_mode`。混音器按两组扬声器的并集选择覆盖全部声道的最小布局，单声道配立体声时取立体声。呈现级 DRC、下混参数和 LFE 标志均按此布局读取。
- 两组逐帧解码，各自保留重叠窗、重采样和工具历史。`--mix main|associated|combined` 选择纯主声、纯解说或组合。`--mix-switch AU:MODE,...` 与文件接口的 `switches` 从指定传输帧的首个采样点起直接切换，帧号从 0 计。

按 [§5.10.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=101)，两组在施加各自的增益后按扬声器身份混合。三种混音模式保持相同的输出顺序。单独播放一组时，仅由另一组提供的声道静音。后环绕、前宽和前上方三种附加声道对一次可保留一种。两组分别携带不同的附加对时，所需布局超过当前 8 路范围，返回 `OOA_UNSUPPORTED`。

| 主节目 | 附属音频 | 呈现及信号路由 |
| --- | --- | --- |
| 单声道 | 立体声 | 立体声。主节目先应用中置增益，再按 [Part 1 §6.2.17.6](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=272) 各以 0.707 送入 L、R |
| 立体声 | 单声道 | 立体声。附属音频按 `pan_associated` 定位，缺省为 0° |
| 立体声 | 5.1 | 5.1。L、R 混合两组信号，C、Ls、Rs、LFE 来自附属音频 |
| 5.1 | 7.0，含后环绕 | 7.1。输出依次为 L、R、C、Ls、Rs、Lb、Rb、LFE。主节目的 LFE 从第 6 路移至第 8 路 |

按 [Part 2 §5.1.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=56)，分片输入的呈现子流随首片完整给出。主辅角色与组增益的对应关系取自首片目录。两个音频子流分别组装，允许切分位置不同和空片。每收齐一个编码帧，两组各解码一次，呈现元数据也只统计一次。

[混音器](../../src/ac4/associated_mix.cpp)按传输帧的五相时钟记录切换点。编码帧经过重采样预读和末尾排空，仍保留各段的模式和增益。例如传输索引 11、四片一组、序号从 0 开始时，前四片依次覆盖 400、400、401、400 个采样点。`--mix main --mix-switch 2:associated` 让首块的前 800 点播放主声，后 801 点播放解说。

`frame_rate_index` 为传输索引。`--preroll`、文件接口的 `preroll` 与摘要的 `access_units` 按完整编码帧计。预卷保留传输帧的原始切换序号。[电影时间轴](ac4-mp4.md#按电影时间轴导出)在混音后裁剪。文件结束时缺少续片，文件接口返回 `OOA_TRUNCATED` 并指向首片。组装错误、解码错误和混音溢出同样定位到所属编码帧的首片。

增益按以下顺序相乘：

| 来源 | 作用范围 | 组合 | 纯主声 | 纯解说 |
| --- | --- | :---: | :---: | :---: |
| [§4.8.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=51) 的 `sg_gain`（表 70，每步 -0.25 dB，63 为静音） | 所属组的全部声道 | 是 | 主组 | 附属组 |
| [§4.8.3.17](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=49) 的 `scale_main`、`scale_main_centre`、`scale_main_front`（[Part 1 §4.3.12.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=119)，每步 -0.3 dB，255 为静音） | 主节目全部声道、C、L 与 R | 是 | 否 | 否 |
| 用户增益 `g_assoc`（`--associated-gain`，不高于 0 dB） | 附属音频 | 是 | 否 | 是 |
| [§5.10.2.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=102) 的声像增益 | 单声道附属音频 | 是 | 否 | 是 |

`b_keep` 沿用同一呈现上一帧的组增益。初始帧、序号 0 的拼接帧和切换呈现 ID 后，首次显式给出前为 0 dB。规范未说明本帧不携带组增益时的取值，libooa 取 0 dB。`b_associated=0` 的帧不缩放主节目，单声道附属音频取 0°。`pan_associated` 的 `0xf0`–`0xff` 返回错误，`b_associated=1` 时 `b_associate_is_mono` 与附属子流的声道模式冲突会返回 `conflicting AC-4 associated mono flag`。

声像先按立体声映射规则折算角度，再在水平面相邻两只扬声器之间取 `cos(r × 90°)` 与 `sin(r × 90°)`。角度沿 [Part 1 §4.3.12.4.9](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=119) 的顺时针方向，L、R 取 330° 和 30°，与立体声映射一致。表 33 未给出各扬声器角度，其余取信息性的表 A.30：C 为 0°，Ls/Rs 在有后环绕时为 270°/90°，否则为 250°/110°，Lb/Rb 为 225°/135°，Lw/Rw 为 300°/60°。两组均为单声道时直接相加。

摘要中的 `main_group`、`associated_group`（呈现内位置）、`associated_channels` 和 `associated_classifier` 描述首帧。`mix` 记录初始模式，`mix_switches` 统计流内已执行的切换指令，`associated_metadata_frames` 统计携带 `b_associated` 的帧数。`associated_gain_db` 以数字报告用户增益，`--associated-gain -inf` 将附属音频静音并报告字符串 `"-inf"`。双组声道混音使用文件接口 `ac4_mix`。核心 `ac4_reader` 的多组模式交付[主节目对象信号](ac4-ajoc.md#多组主节目)。

主节目和附属音频的增益乘积分别舍入到双精度后相加。等增益的反相信号精确抵消。零增益路由跳过取样，混音结果转换到 float32 后，零值统一写为正零。

[混音测试](../../tests/ac4_associated_mix.py)将两个编码元素分别解码，再按扬声器名称和增益独立计算各输出采样值，允许绝对误差小于 1×10⁻⁸。覆盖单声道与立体声、立体声与 5.1、5.1 与三种 7.0 的双向组合，核对呈现级 LFE 参数、文件回调顺序和模式切换。整帧测试覆盖组增益、`b_keep`、缩放、静音、声像和拼接增益隔离。分片测试在表 18 的 11 种时钟组合上逐样本核对编码帧内切换、角色顺序与物理槽位变化。另测预卷后的 5.1 回调、拼接跳相、末块排空、跨切换点的电影剪辑、缺片和浮点溢出定位。商业编码器和解码器对照待验证。

### 输入元数据

`input_dialnorm_dbfs` 给出所有输入帧对话参考电平的最小值和最大值。下列 `input_metadata` 统计也包含预卷帧，计数与重采样器的输出时刻无关。

| 字段 | 含义 |
| --- | --- |
| `drc_frames` | 携带动态范围控制数据的输入帧数 |
| `dialogue_frames` | 携带对白增强数据的输入帧数，含复用参数的帧 |
| `emdf_payloads` | 当前音频子流内嵌的 EMDF 载荷总数，终止标记单独处理 |

[元数据读取器](../../src/ac4/asf_metadata.cpp)按[表 66–79](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=61)分别限定工具区和每个增益集的长度。按表 74 的剩余位数公式，增益集长度包括两位版本号。读取器按模式和帧长核对增益码字，按声道配置和处理方式检查对白增强码字。独立帧建立新配置，后续依赖帧可沿用先前的配置。内嵌 EMDF 按[表 18](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=34)读取标识、配置、字节长度和终止标记。

5.X 和 7.X 均读取下混参数、活动声道和对白配置，依赖帧沿用已声明的工具配置。[表 168](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=131)和 [§5.7.9.3.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=257)给出三组增益。第一组为 L、R 和可选 LFE，其余两组为 C 与 Ls、Rs。7.X 的附加声道共用第一组或第三组。读取器依此核对单频带、双频带和四频带增益集的长度，输出保持增益处理前的数值。

### 处理边界

- 支持 AC40、带 CRC 的 AC41 同步帧及[普通和分片 MP4](ac4-mp4.md)。容器模式要求所选片段解码时间连续。默认导出全部编码样本，`--timeline movie` 应用编辑列表。单个输出文件保持采样率、帧率索引和声道布局固定。
- 工具数据用于检查结构和统计输入。输出保持 IMDCT 级的数值尺度，播放前应核对电平。响度增益、动态范围处理、对白增强、控制延迟补偿及 EMDF 载荷语义另行验收。
- SSF、A-SPX、A-CPL 和高采样率扩展另行处理。双组混音见[主节目与解说混合](#主节目与解说混合)，对象组与声道组同步交付见[多组主节目](ac4-ajoc.md#多组主节目)。QMF 与对象矩阵由 [A-JOC 对象入口](ac4-ajoc.md)处理，扬声器输出见[点对象渲染](ac4-scene.md)。

[单声道](../../tests/ac4_mono_cli.py)和[立体声](../../tests/ac4_stereo_cli.py)以自写正负谱线和独立余弦和逐点核对合成结果。[时钟测试](../../tests/ac4_rate_cli.py)另用全流直接卷积在各区间边界和内部取样，覆盖普通和分片 MP4、回绕、拼接和预卷。[滤波器测试](../../tests/ac4_resampler_tests.cpp)核对通带、混叠、冲激位置与声道隔离。商业节目和独立成品解码器对照待补。
