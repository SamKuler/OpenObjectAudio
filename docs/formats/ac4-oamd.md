# AC-4 动态点对象与采样时序

[C 宿主](../HOST_API.md#ac-4-的-c-接口)根据编码方式选择读取器。绑定入口的输出块至少须覆盖 `object_updates`，请求信号身份时须覆盖 `slots`，允许[分布床](#分布床)时须覆盖 `distribute_bed_channels`。每个块同时交付对象增益处理前的 PCM 和本块发生的属性更新。宿主负责应用增益、平滑和空间渲染。

| 输入 | 最低 ABI | 能力查询 | 创建读取器时的 `required_flags` |
| --- | --- | --- | --- |
| [直接编码动态对象](ac4.md#直接编码的动态对象) | 1.64 | `OOA_CAP_AC4_OAMD` | `OOA_AC4_DIRECT_OBJECTS \| OOA_AC4_BIND_OAMD` |
| [直接对象 QMF](ac4.md#直接对象的-qmf-时钟) | 1.75 | `OOA_CAP_AC4_DIRECT_QMF` | `OOA_AC4_DIRECT_OBJECTS \| OOA_AC4_DIRECT_QMF \| OOA_AC4_BIND_OAMD` |
| [直接编码的床、ISF 与动态对象](ac4.md#直接编码的床与-isf) | 1.109 | `OOA_CAP_AC4_DIRECT_SLOTS` | `OOA_AC4_DIRECT_OBJECTS \| OOA_AC4_BIND_OAMD \| OOA_AC4_DIRECT_BIND_SLOTS` |
| [直接声床的双低频](ac4.md#直接声床中的双低频) | 1.115 | `OOA_CAP_AC4_DIRECT_LFE` 加 `OOA_AC4_DIRECT_DUAL_LFE` | 在直接声床的标志上追加 `OOA_AC4_DIRECT_LFE \| OOA_AC4_DIRECT_DUAL_LFE` |
| [静态 5.0 下混的 A-JOC 干声重构](ac4-ajoc.md) | 1.65 | `OOA_CAP_AC4_AJOC_OBJECTS` | `OOA_AC4_AJOC_OBJECTS` |
| [静态 5.0 或 5.1 的 A-JOC 干湿声重构](ac4-ajoc.md) | 1.66 | `OOA_CAP_AC4_AJOC_WET` | `OOA_AC4_AJOC_WET` |
| [自适应下混重构](ac4-ajoc.md#自适应下混) | 1.72 | `OOA_CAP_AC4_AJOC_ADAPTIVE` | `OOA_AC4_AJOC_ADAPTIVE` |
| [自适应 Core](ac4-ajoc.md#自适应-core) | 1.73 | `OOA_CAP_AC4_AJOC_ADAPTIVE_CORE` | `OOA_AC4_AJOC_ADAPTIVE_CORE`，任一子流含四路及以上全频输入时另加 `OOA_AC4_AJOC_QIN_ORDER` |
| [A-JOC 主节目](ac4-ajoc.md#多组主节目) | 1.132 | `OOA_CAP_AC4_AJOC_MAIN` | `OOA_AC4_AJOC_MAIN \| OOA_AC4_AJOC_BIND_SLOTS`，PCM 已含组增益 |
| [含直接对象或声道组的主节目](ac4-ajoc.md#声道组与信号来源) | 1.133 | `OOA_CAP_AC4_MAIN_GROUPS` | 在主节目标志上追加 `OOA_AC4_GROUPED_CHANNELS`，块须覆盖 `channel_signal_mask` |

## 信号与时刻

按 [ETSI TS 103 190-2 V1.3.1 表 7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=44)，单组对象的属性有两种来源。

- 直接编码从同组的 `oamd_substream` 取得时序和 `oamd_dyndata_multi`。每条全频音频子流有 1、2、3 或 5 个对象，[多条子流](ac4.md#多子流直接对象)按声明次序连续编号。动态子流的 LFE 在本子流的属性中排第一，[声床中的 LFE](ac4.md#直接声床中的单个-lfe)按声道表序排列。两者均按非动态对象读取。独立性由 `b_oamd_ndot` 指定。
- A-JOC 从音频子流的 `oamd_dyndata_single` 取得属性。自适应 Core 绑定下混信号，Full 绑定上混重构的全频对象，默认最多 17 路，[显式选择](#全频信号上限)时可到 30 路，另可带一路 LFE，数量受[兼容级别](ac4-ajoc.md#码流选择与身份)限制。两段的独立性都由 `b_audio_ndot` 指定。位置、增益和活动状态各自预测，音频和更新按 [QMF 时钟](ac4-ajoc.md#qmf-时钟与边界)一同交付。

按 [§§6.3.9.4–5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188)，属性按码流的对象顺序传输。直接编码的全频信号采用[立体声与多声道处理后的输出次序](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf#page=173)，A-JOC Full 全频对象采用重构矩阵行序。输出含 LFE 时，`channel_mode=OOA_AC4_OBJECT_SIGNALS_LFE_FIRST`，第 0 路为 LFE，全频对象从第 1 路开始。LFE 参与活动状态、增益、优先级和时序更新，位置仅适用于动态点对象。`signal_index` 从 0 开始，指向 `pcm[t * channels + signal_index]`，其中 `t` 是块内采样点序号。对象编号只在当前流中标识信号，扬声器布局由渲染端选择。

码流依次存储每个对象的全部更新。[解析器](../../src/ac4/oamd.cpp)按更新时刻排序，同一时刻按 `signal_index` 递增。同组的直接信号使用统一时序。组内有 `d` 路直接信号和 `n` 个组更新时刻时，直接信号贡献 `n × d` 条更新。[同组的 A-JOC 子流](ac4-ajoc.md#同组直接编码与-a-joc)各自按本地时序追加更新，条数为该子流更新时刻数与输出路数的乘积。宿主按 `signal_index` 逐条应用更新，继续沿用其他信号的状态。

按 [§5.9 图 10](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=98) 和 [§6.3.9.3 表 92–95](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=185) 换算时序。

- `sample_offset` 是共同偏移加 `32 × block_offset_factor`，绝对时刻为 `start_sample + sample_offset`。块内时刻严格递增且小于 `frames`。重采样使用[输出采样点数](ac4.md#每帧的基础采样点数)。例如 29.97 fps 时，偏移 1601 只落在长 1602 点的帧内。
- `ramp_samples` 给出过渡长度，可跨帧。例如，共同偏移为 24，偏移因子依次为 0 和 3，两次更新分别始于第 24 和 120 点。第一次更新携带的 512 点过渡仍按原值交付。
- 每条更新从标定时刻起生效。全局 I 帧要求至少一次更新。其他帧可以显式给出零次更新，此时宿主收到空数组并继续保存前值。对应子流的独立标志控制首个更新块能否引用前一个块的属性。

[分片传输](ac4.md#分片对象解码)时，组 OAMD 和音频数据按各自的子流边界重组。更新以完整编码帧的首个输出样本为原点，可以落在后续传输片内。连续解码时，帧首到本帧第一次更新之前沿用上次状态。起播、重置和序号 0 的拼接点默认要求全局 I 帧和独立的 OAMD。[显式选择呈现](ac4.md#选择呈现)时，所选音频、呈现元数据和所需的 OAMD 分别满足独立条件即可。若第一条更新晚于该段起点，之前的动态对象 PCM 缺少已知位置。需要从任意采样点恢复属性时，应从同一段更早的独立帧预卷，保留更新历史，只丢弃预卷 PCM。

## 全频信号上限

[Part 2 表 55](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=157) 将声床、ISF 和动态对象合计为全频路数，单独编码的低频另计。级别 1、2、3 的直接对象上限分别为 6、8、10 路，A-JOC 重构上限分别为 15、15、17 路。级别 7 解除表中的数量限制。libooa 默认接收至多 17 路全频信号。ABI 1.119 允许绑定信号身份的宿主在级别 7 选择 30 路上限，以容纳[表 61](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=163)中最大的完整 ISF。

C 宿主按下表选择查询项，将 `required_flags` 单独设为 `OOA_AC4_WIDE_OBJECTS`。创建读取器时，把同一标志加入原有的绑定选项。Python 使用 `bind_slots=True, wide_objects=True`，也适用于 `ac4_playback` 的逐节目配置。

| 路径 | C 能力查询项 | 创建所需的绑定选项 | Python 能力报告键 |
| --- | --- | --- | --- |
| 直接编码 | `OOA_CAP_AC4_DIRECT_SLOTS` | `DIRECT_OBJECTS`、`BIND_OAMD`、`DIRECT_BIND_SLOTS` | `ac4_direct_wide_objects` |
| A-JOC Full | `OOA_CAP_AC4_AJOC_SLOTS` | 一种 Full 模式和 `AJOC_BIND_SLOTS` | `ac4_ajoc_wide_objects` |

```python
with library.ac4_reader(ajoc="wet", bind_slots=True, wide_objects=True) as reader:
    for block in reader.decode(chunks):
        consume(block.start_sample, block.frames, block.channels, block.slots, block.pcm)
```

上表的创建选项均带 `OOA_AC4_` 前缀。直接编码沿用 `DIRECT_LFE` 与 `DIRECT_DUAL_LFE` 的要求，最多交付 32 路。纯 A-JOC Full 含独立 LFE 时最多交付 31 路。[主节目](ac4-ajoc.md#主节目的双低频)启用直接声床双低频后最多交付 32 路。自适应 Core 仍受 4 位下混数量字段限制，最多 16 路全频信号。按实际 `channels` 读取每个采样点，按 `object_update_count` 读取更新。最多 7 个更新时刻的 32 路编码帧可交付 224 条更新。超过 30 路全频的级别 7 输入返回 `unsupported`，超出较低兼容级别声明的码流返回 `corrupt`。

文件工具用 `--assignment declared` 或 `--assignment distributed` 选择该范围。实际交付超过 17 路全频信号时，摘要附加 `wide_objects=true`。SR15.9.5.1 的 30 个槽位按 M1–M15、U1–U9、L1–L5、Z1 排列，若有独立低频，则从低频之后开始编号。扬声器混音另需[对应的 ISF 矩阵](ac4-scene.md#声床与-isf-路由)。

## 直接编码的信号身份

ABI 1.109 的 C 宿主先查询 `OOA_CAP_AC4_DIRECT_SLOTS`。Python 查询 `ac4_direct_slots`，再使用 `library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True)`。无论 LFE 来自动态子流还是声床，均须另查 `OOA_CAP_AC4_DIRECT_LFE`（Python 为 `ac4_direct_lfe`）并追加 `OOA_AC4_DIRECT_LFE` 或 `direct_lfe=True`。QMF 输出另加 `OOA_AC4_DIRECT_QMF`，分片输入另加 `OOA_AC4_HFR`。A-JOC 使用[独立的分配标志](ac4-ajoc.md#信号身份)。

`ooa_ac4_block.slots` 与 PCM 的有效期相同，包含 `channels` 个 `ooa_slot`。区间读取按 `blocks.stride` 定位各块。Python 在 `Ac4Block.slots` 中保留这些身份。每条更新的 `signal_index` 同时索引本块的信号和身份。

| `kind` | 身份字段 | 编号规则 |
| --- | --- | --- |
| `OOA_OAMD_BED` | `bed_instance`、`bed_role` | 床实例从 0 开始，续接沿用同一实例。LFE 使用 `OOA_BED_LFE`，床内 LFE 保留所属床的实例号 |
| `OOA_OAMD_ISF` | `isf_format`、`isf_ring`、`isf_number` | 环内编号从 1 开始。例如配置 0 的两条双路子流依次为 M1、M2 和 M3、U1 |
| `OOA_OAMD_DYNAMIC` | `dynamic_ordinal` | 只给动态点连续编号，从 0 开始 |

[组 OAMD 解析器](../../src/ac4/oamd.cpp)在各信号的声明位置读取活动状态、增益、优先级和时序，仅为动态点读取空间属性。增益码 `11` 引用同一时刻声明次序中的前一路。例如 5.1 床的 LFE 可以引用 C 的增益。解析完成后，解码器将 LFE 移至第 0 路，[同床的 LFE2](ac4.md#直接声床中的双低频) 移至第 1 路，同步调整 PCM、身份和更新索引。即使本块更新次数为零，身份仍随对应的 PCM 交付，预读和排空时也保持对应关系。

[解码器](../../src/ac4/asf_decoder.cpp)在移动 LFE 前比较所选组的完整身份序列。即使路数相同，组装一个编码帧期间更换身份也会返回 `OOA_CORRUPT`，连续编码帧间更换身份返回 `OOA_UNSUPPORTED`。序号 0 的[独立拼接帧](ac4.md#对象信号的独立拼接)可在全频和低频路数各自固定时重新编组、声明身份并重建 OAMD 历史。宿主按返回块的 `slots` 解释 PCM，拼接前尚待交付的块保留原段的身份和更新。例见[分片与拼接测试](../../tests/ac4_objects_host.py)。

## 分布床

[Part 2 §6.3.9.2.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=184) 的 `b_bed_object_chan_distribute=1` 允许将一个床对象分配到多个声道。读取器保留原有信号数、输出次序和逐路身份。具名布局先做[逻辑角色路由](ac4-scene.md#声床与-isf-路由)，Python 宿主还可给同一角色配置[多只扬声器的校准增益](ac4-scene.md#分布床阵列)。

ABI 1.112 起，C 宿主用零标志查询 `OOA_CAP_AC4_DISTRIBUTED_BEDS`，并确认所选入口的槽位能力。在 `OOA_AC4_DIRECT_BIND_SLOTS` 或 `OOA_AC4_AJOC_BIND_SLOTS` 上追加 `OOA_AC4_ALLOW_DISTRIBUTED_BEDS`。Python 查询 `ac4_distributed_beds`，在 `bind_slots=True` 上追加 `allow_distributed_beds=True`。仅请求槽位时，选中的分布床仍返回 `OOA_UNSUPPORTED`。

按[表 7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=44)，公共数据有以下来源。

- 直接编码从组 `oamd_substream` 读取。床内 LFE 适用该标志，动态子流单独声明的 LFE 不构成声床。
- A-JOC 从组 `oamd_substream` 或 TOC 的 `ac4_substream_info_ajoc` 读取。自适应 Core 依据下混分配，Full 依据上混分配。

[§6.3.9.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=184) 将公共属性的作用范围定义为整个子流组。所选输出含床时，读取器合并各条 A-JOC 音频描述符及同一[分片编码帧](ac4.md#分片对象解码)各片 TOC 显式声明的分布标志。仅含动态点的子流也可为其他子流的声床提供许可。省略公共数据时沿用同帧其他来源的声明，显式 0 表示关闭分布。各片 TOC 显式值不同返回 `OOA_CORRUPT`。同一 TOC 的不同子流之间、组 OAMD 与合并后的 TOC 之间[显式值冲突](../../tests/ac4_group_timing.py)时返回 `OOA_UNSUPPORTED`。两类诊断均位于 `OOA_STAGE_OAMD`。

`block.distribute_bed_channels` 表示当前编码帧所选输出的有效标志。缺少公共数据或输出中没有声床时取 0。连续编码帧间可单独切换该标志，槽位身份和增益历史保持连续。即使本帧没有对象更新，标志也随对应 PCM 块一起交付，包括预读与排空。

## 公共附加表

独立 OAMD 子流和 A-JOC 的 TOC 都可在分布标志之后发送 [`oamd_common_data` 附加表](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=141)。长度码为 0 时表长一个字节，为 1 时表长为 `2 + variable_bits(2)` 字节。[读取器](../../src/ac4/fields.hpp)从长度码的下一位起读取 trim，剩余位依次用于床渲染信息和耳机设置。若 `b_bed_render_info=1`，[床渲染信息](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=145)中的立体声与沉浸式混音存在位均须为 0。单字节空表 `00` 和带空床渲染头的 `40`（十六进制）与省略表的输出相同。分布标志独立生效。

[自适应 A-JOC 下混后的声床信息](ac4-ajoc.md#下混对象的声床信息)位于音频载荷内，使用独立的长度码和对象计数。

### 前后坐标变换

ABI 1.123 起，C 宿主以 `OOA_AC4_OAMD_WARP` 单独查询 `OOA_CAP_AC4_OAMD`。Python 使用 `library.can_decode_ac4_oamd_warp()`。另查所选直接对象或 A-JOC 解码能力，创建读取器时沿用对应的绑定标志。

按 [Part 2 表 113–114](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=200)，当 `b_trim_present=1` 且两位保留位为 0 时，读取器按当前帧的 `warp_mode` 计算下表的纵深 $y_w$。$y$ 是叠加差分及[扩展精度](#扩展精度位置)后的房间坐标。表中示例使用 `global_trim_mode=01`，所有目标布局关闭 trim 和 balance。[自定义 trim](#布局无关的自定义-trim) 可在此基础上施加[分层前后平衡](#分层前后平衡)。

| `warp_mode` | 活动动态点的 $y_w$ | 单字节表（十六进制） |
| --- | --- | --- |
| `00` | $y$ | `82` |
| `01` | $2y$，适用 $0\le y\le 0.5$ | `A2` |

[TS 103 448 表 2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=12)要求进入渲染器的 Y 在 [0, 1] 内。加倍后超过后墙时，读取器在 `OOA_STAGE_OAMD` 返回 `OOA_UNSUPPORTED`。位置复用与差分预测始终使用变换前的值。宿主将交付的坐标直接用于[屏幕映射、分区与吸附](ac4-scene.md#屏幕锚定)。例如，左墙中点 (0, 0.5, 0) 在模式 `01` 下移至左后角，5.1.4 目标只由左环绕接收该点。该示例中活动状态、对象增益和对象 PCM 保持原值。

变换作用于本编码帧中所选输出的活动点。直接对象按声明次序区分动态点和静态信号。自适应 Core 使用下混段，Full 使用上混段。声床、ISF 和 LFE 仍按身份路由。空更新帧沿用此前的扬声器目标。下一帧省略 trim 时，该帧的更新直接使用 $y$。

在同一[分片编码帧](../../tests/ac4_group_timing.py)中，各条子流共用一份合并后的 trim 声明。仅含耳机参数的表沿用该帧其他来源的声明。读取器先比较 `warp_mode` 与全部九组 trim 和 balance，再选取播放配置。冲突处理沿用[分布标志](#分布床)的规则。独立 OAMD 子流可提供全组时序，音频载荷中的 `b_dmx_timing` 和 `b_umx_timing` 仍按[各自的时序标志](#a-joc-组时序)解析。

### 分层前后平衡

ABI 1.130 起，C 宿主以 `OOA_AC4_OAMD_BALANCE` 单独查询 `OOA_CAP_AC4_OAMD`，Python 使用 `library.can_decode_ac4_oamd_balance()`。创建读取器时沿用原有绑定标志。读取器在[直接对象或 A-JOC 的绑定模式](#ac-4-动态点对象与采样时序)下自动处理 balance，`object_updates[i].y` 交付处理后的纵深。各布局的控制值有差异时须指定 [`trim_layout`](#按扬声器布局选择-trim)。

按 [Part 2 §6.2.8.9](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=147) 和[表 115、119–120](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=202)，自定义配置的 `trim_balance_presence[]` 中，`10000` 仅含监听层，`01000` 仅含顶底层。两项均存在时，在中置、环绕和高度码之后先传顶底层，再传监听层。每项由一位方向 $s$ 和四位幅度码 $k$ 给出，取值 $(2s-1)(k+1)/16$。$s=0$ 朝前，$s=1$ 朝后。省略的项取零，默认或关闭 trim 时两项均为零。

层间插值和位移采用 [OOA room v1](../rendering-ooa-room.md#标签床与动态点) 的工程规则。令 $b_l$、$b_t$ 分别为监听层和顶底层的值，$z$ 为屏幕映射和分区处理前的编码高度。对活动动态点，在检查 $y_w$ 合法后计算

$$
b=(1-|z|)b_l+|z|b_t,\qquad y'=(1-|b|)y_w+\max(b,0).
$$

例如 $y_w=0.5$、$b_l=1$、$b_t=-1$ 时，监听层移到后墙，顶底层移到前墙，$z=\pm1/3$ 的点移到 $y'=2/3$。当前更新的 `b_obj_trim_disable=1` 将 $b$ 设为零，保留全局 warp。声床、ISF 与 LFE 沿用原路由。AC-4 复用上述位移公式，warp 范围、屏幕与吸附顺序、增益计算按本页规则执行。

### 布局无关的自定义 trim

ABI 1.124 的布局无关绑定对未传送控制的节目保留中性增益。显式默认 trim、逐布局变化的系数与中置调节需要[指定播放布局](#按扬声器布局选择-trim)。

以 `OOA_AC4_OAMD_TRIM` 单独查询 `OOA_CAP_AC4_OAMD`，另查所选解码入口。创建选项与普通对象绑定相同。读取器交付的 `object_updates[i].gain` 已包含本次更新的衰减。对象 PCM 保持增益处理前的值。

当 `global_trim_mode=10` 时，[Part 2 §§6.2.8.9、6.3.9.10](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=146) 给出九组配置。读取器在选择扬声器布局之前工作，要求九组配置的环绕、高度衰减和两层 balance 各自相同。[§3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=28) 规定数组先发下标 0。[表 115–118](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=201) 中，`trim_balance_presence[]` 的 `00010` 仅传环绕，`00100` 仅传高度，`00110` 先传环绕再传高度。两项的码值 4–15 依次为 −0.75、−1.5、−3、−4.5、−6、−7.5、−9、−10.5、−12、−13.5、−15、−36 dB。libooa 将省略的分量按 0 dB 处理，`b_disable_trim=1` 时两项均为 0 dB。

设 $S,H$ 分别为环绕和高度的分贝值，$y'$ 为 warp 与[分层前后平衡](#分层前后平衡)后的纵深，$z$ 为高度，$g$ 为码流中的线性增益。按 [TS 103 448 §§5.3–5.4](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=31) 的自定义 trim 和增益混合公式，活动动态点的输出增益为

$$
g_{\mathrm{out}}=g\,10^{(S\min(2y',1)+H|z|)/20}.
$$

伪码 17 的循环上界省略了最后一次更新。libooa 依照紧接的伪码 18、19 为每次更新计算目标，包括单次更新和末次更新。[逐对象标志](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=203) `b_obj_trim_disable=1` 将当前更新的调节量设为 0 dB，两层 balance 归零，warp 仍生效。下次更新即使复用属性，也重新读取豁免标志。跨对象增益引用和跨帧预测都使用 $g$。声床、ISF 与 LFE 沿用各自的信号增益。

布局无关模式遇到依赖播放几何的调节会返回 `OOA_UNSUPPORTED`。例如吸附会改变坐标，屏幕缩放或关闭高度输出可能改变高度衰减所用的 Z。只传环绕衰减时，屏幕锚定取消吸附并保持纵深，可直接计算。需要[按吸附目标计算 trim](#按吸附目标计算-trim) 时，可指定播放布局。详见[扬声器增益对照](../../tests/ac4_anchors.py)及[分片测试](../../tests/ac4_group_timing.py)。

[ICL Forge 的数组读取约定](https://github.com/iainchesworthlabs/iclforge/blob/ab43041f4aff21daaeb1b44b99961d639a3be79a/libs/ac4/ERRATA.md#arrays-read-as-one-field)对这五位采用下标 4 先发。两种位序对仅含高度的 `00100` 给出相同结果，对 `00010` 和 `00110` 的解释有差异。libooa 遵循 Part 2 V1.3.1 §3.4。带环绕衰减的输入以[自写位流](../../tests/fixtures/ac4_adaptive.py)和逐样本公式核对，厂商编码器互操作另行验证。

### 按扬声器布局选择 trim

ABI 1.125 增加显式选项。C 宿主以 `OOA_AC4_OAMD_LAYOUT_TRIM` 单独查询 `OOA_CAP_AC4_OAMD`。确认所选直接对象或 A-JOC 入口支持对象绑定后，在 `ooa_ac4_config.required_flags` 中追加同一标志，并将 `trim_layout` 设为具名扬声器布局。Python 使用 `library.can_decode_ac4_oamd_layout_trim()` 查询，在读取器或每个节目的配置中传入 `trim_layout="5.1.4"` 等布局名。重置保留布局。更换布局需新建读取器并预卷。

**宿主输入。** C 和 Python 读取器都接受任意分块的 AC40、AC41 同步流（`OOA_BYTE_STREAM`、`input_mode="byte_stream"`）。对于[普通或分片 MP4](ac4-mp4.md#样本位置与时间)，宿主先选轨并解封装，再按编码顺序每次提交一个完整的 `raw_ac4_frame`（`OOA_ACCESS_UNIT`、`input_mode="access_unit"`）。两种输入都将所选布局的 trim 计入动态对象更新的 `gain`，供[同布局扬声器渲染](ac4-scene.md#坐标与增益)使用。

**文件工具。** `ooa streams decode` 的对象模式导出增益处理前的 PCM。`--assignment declared` 和 `--assignment distributed` 指定信号身份的绑定方式。直接对象在这两种模式下绑定 OAMD，A-JOC 对象解码始终绑定所选段的 OAMD。文件工具采用[布局无关的绑定规则](#布局无关的自定义-trim)，遇到显式默认 trim、中置参数或逐布局变化的系数时会报告需要输出布局。此类输入可通过上述宿主接口指定 `trim_layout`。

读取器按[表 A.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=34)取输出布局的环绕层路数 $M$ 和上层路数 $T$，再依[表 7](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=31)选择配置。中层只计环绕、后环绕和前宽声道。对象分区、低频和分布床的阵列成员保持配置索引不变。OOA 的前上方 5.1.2、六只上层扬声器及带前宽声道的扩展布局按同一计数规则选取。

| 目标 | $M$ | $T$ | trim 配置下标 | 默认最大衰减（dB） |
| --- | --- | --- | --- | --- |
| 2.0 | 0 | 0 | 0 | −4.5 |
| 5.1 | 2 | 0 | 1 | −3 |
| 7.1、9.1 | 4、6 | 0 | 2 | −1.5 |
| 5.1.2、5.1.2-top-front | 2 | 2 | 4 | −2.25 |
| 7.1.2、9.1.2 | 4、6 | 2 | 5 | −0.75 |
| 5.1.4、5.1.6 | 2 | 4、6 | 7 | −1.5 |
| 7.1.4、7.1.6、9.1.4、9.1.6 | 4、6 | 4、6 | 8 | 0 |

[Part 2 表 114](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=200) 的全局模式 `00` 选择默认衰减，`01` 关闭 trim，`10` 逐配置选择。每个配置先读 `b_default_trim`。该位为 0 时读取 `b_disable_trim`，两位均为 0 时使用自定义参数。选择了播放布局且本帧省略 trim 声明时，libooa 按 [TS 103 448 §5.3.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=30) 对本帧的动态点更新采用默认衰减。

令 $q(t)=\min(1,\max(0,t))$。按[伪码 16](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=31)，默认调节量为

$$
L=\min(0,-4.5+3q(M/4)+1.5q(T/4)),\qquad
D=L\,q\left(q(y'/0.6)+q\left((|z|-0.2)/0.8\right)\right).
$$

自定义模式使用上节的 $S,H$。仅立体声采用中置项 $C$。存在位 `00001` 表示只传中置，`00111` 依次传中置、环绕和高度。[表 116](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=201) 的中置码 0–3 分别为 +6、+3、+1.5、+0.75 dB，4–15 与环绕相同。省略中置或使用多声道目标时 $C=0$。按伪码 17，

$$
D=S\min(2y',1)+H|z|+
C\left[1-q\left(\frac{\max(|x-0.5|,y',|z|)-0.05}{0.1}\right)\right].
$$

输出线性增益为 $g\,10^{D/20}$，关闭 trim 或当前更新豁免时 $D=0$。对象 PCM 保持原值。C 宿主将每条更新原样传给同布局的扬声器增益函数，Python 的[场景渲染器](ac4-scene.md#坐标与增益)校验布局并执行增益过渡。

按 [§5.1.3 表 5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=18)，带上层的布局遇到 `elevation=False` 时以 $z=0$ 计算，纯水平布局在吸附前仍使用编码高度。更新交付的坐标保留原值。声床、ISF、低频和 Full 模式仅供矩阵使用的下混信号保持原增益。

### 按播放屏幕计算 trim

ABI 1.129 起，C 宿主以 `OOA_AC4_OAMD_SCREEN_TRIM` 单独查询 `OOA_CAP_AC4_OAMD`。创建读取器时，在[锚定绑定](#屏幕锚定与距离)和[布局调节](#按扬声器布局选择-trim)的标志上追加 `OOA_AC4_OAMD_SCREEN_TRIM`，将 `ooa_ac4_config.trim_screen` 设为播放屏幕。`struct_size` 须覆盖该字段。每个节目各自配置，重置保留屏幕。Python 使用 `library.can_decode_ac4_oamd_screen_trim()` 查询，[调用示例](ac4-scene.md#屏幕锚定)使用 `trim_screen`。

按 [TS 103 448 §§5.1.1–3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=15) 和[伪码 16–17](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=31)，屏幕系数为正时取消吸附，以上述 $y'$ 计算[屏幕映射](ac4-scene.md#屏幕锚定)。映射后的 X 和经分区处理的 Z 代入 trim 公式。纯水平布局只映射 X。屏幕系数为零时沿用[分区与吸附规则](#按吸附目标计算-trim)。

`gain` 包含本次 trim，坐标保留 warp 与 balance 后、屏幕映射前的值。C 宿主将更新原样交给 `ac4_anchor_gains`，并传入相同的布局和屏幕。该入口仅计算声像并应用已交付的增益。下一次位置差分和增益复用仍从编码值计算。

例如立体声的前墙中心点以最大系数锚定在 $x=0.6$ 的屏幕中心，+6 dB 中置调节的权重为 0.5，输出增益提高 3 dB。5.1.4 的同一点若映射到 $z=0.625$，默认衰减为 $1.5(0.625-0.2)/0.8=0.796875$ dB。[逐样本测试](../../tests/ac4_anchors.py)覆盖跨块提前量、四片 A-JOC 和各自使用不同屏幕的两个节目。

省略 `trim_screen` 时，依赖播放屏幕决定 X、Z 的调节仍返回 `OOA_UNSUPPORTED`。例如 5.1.4 的默认衰减在 $y'<0.6$ 且允许高度时可能依赖屏幕。$y'\ge0.6$ 已达到衰减上限，可直接使用 $L$。

### 按吸附目标计算 trim

以 `OOA_AC4_OAMD_LAYOUT_TRIM | OOA_AC4_BIND_ZONES` 联合查询 `OOA_CAP_AC4_OAMD`。创建已绑定的对象读取器时追加同一对标志并指定 `trim_layout`。Python 以 `library.can_decode_ac4_oamd_snap_trim()` 查询，在读取器上使用 `bind_zones=True, trim_layout="5.1.4"`。启用宽度、发散或锚定时也会绑定分区。

[TS 103 448 表 1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=11) 将位置预处理置于 trim 之前。[§5.1.4](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=18) 使用虚拟吸附点。OOA 采用[具名布局中的实际扬声器](ac4-scene.md#扬声器分区与吸附)。当 `snap=True` 且屏幕系数为零时，读取器依次应用 warp 与 balance，再按分区与高度限制选择最近的扬声器。将其 ADM 坐标 $(X,Y,Z)$ 换回房间坐标 $((X+1)/2,(1-Y)/2,Z)$，代入上节的默认或自定义公式。各层路数仍按完整布局统计。

交付的坐标为吸附前、warp 与 balance 后的值，保留吸附与分区标志。`gain` 已计入调节。宿主将这些字段交给同布局的 `ac4_point_gains` 或其扩展入口，按返回的目标向量混音。下一次差分和增益复用仍以编码值为基准。当前更新的 trim 豁免同时取消 balance 与增益调节。

例如 5.1.4 布局中，左墙上的点 $y=21/62,z=8/15$ 开启双倍纵深后吸附到左后上方。环绕和高度分别为 −6、−15 dB 时，该点共衰减 21 dB。关闭高度输出后改送左环绕，衰减 6 dB。[逐样本测试](../../tests/ac4_anchors.py)还覆盖立体声中置、前宽声道、跨帧位置差分和四片 A-JOC 的下混及上混目标。

### 耳机参数

按 [Part 2 §§6.2.8.9a–10](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=147)和[表 120a–121](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=203)，公共表的 `b_headphone=1` 后跟三位操作模式。模式 0–3 依次为立体声、默认近场、默认远场和手动。模式 1、2 另有一位全局头部跟踪开关。例如空床渲染头后接近场模式时，开关位落在第二个字节。逐对象附加表使用独立的 `b_headphone`，置位后跟两位渲染模式（旁通、近场、远场、中距）和一位头部跟踪开关。

这些参数只描述耳机虚拟化。libooa 按表界读取，扬声器路径保留原有位置、增益和声像。Python 可显式选择 [OOA 双耳监听](ac4-scene.md#双耳输出)，使用固定头位和宿主选定的滤波器。码流耳机参数的透传、按模式切换虚拟化及头部跟踪仍待实现。

## A-JOC 组时序

ABI 1.83 提供 `OOA_CAP_AC4_AJOC_GROUP_TIMING`。A-JOC 对象入口自动读取同组的独立 OAMD 子流，创建标志沿用原值。静态 Core 仅解码 5.0 或 5.1 声道。自适应 Core 读取下混段，Full 还会读取上混段。

按 [§6.2.2.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=125) 和 [§6.2.8.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=142)，仅含 A-JOC 的组在 `oamd_dyndata_multi` 中跳过全部信号。独立子流只携带可选的公共数据与组时序，随后对齐至字节边界。全局 I 帧要求该子流的 `b_oamd_ndot=1`。其余帧中此位可以与音频独立标志不同。

组时序由 `b_oamd_timing_present=1` 标记，作用于当前帧。OOA 根据 [§6.2.3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=127) 的标志和 [§6.3.9.3.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=184) 的作用范围，按下表确定每段的更新次数、时刻和渐变长度。

| 段 | 音频子流中的标志 | 时序来源 |
| --- | --- | --- |
| 自适应下混 | `b_dmx_timing=1` | 下混段显式时序 |
| 自适应下混 | `b_dmx_timing=0` | 组时序 |
| 上混 | `b_umx_timing=1` | 上混段显式时序 |
| 上混 | `b_umx_timing=0`，`b_derive_timing_from_dmx=1` | 自适应下混采用的时序，含取自组的时序 |
| 上混 | `b_umx_timing=0`，`b_derive_timing_from_dmx=0` | 组时序 |

例如组时序在第 9 和 105 点更新，下混段显式指定第 49 点。上混段发送 `00` 时，每个重构对象有两次更新。发送 `01` 时，每个重构对象仅在第 49 点更新。两种情况下，下混对象都在第 49 点更新。两段各自传输属性。

组时序即使被段内时序覆盖，也须满足本帧的采样边界和全局 I 帧更新要求。非 I 帧显式传送零次更新时，对应段保留此前属性。需要组时序却缺少本帧时间表时，读取器返回 `OOA_UNSUPPORTED`。静态下混缺少可供继承的对象时间表，上混引用它时返回 `OOA_CORRUPT`。两者均定位至 `OOA_STAGE_OAMD`。

## 增益与坐标

| 属性 | 换算和方向 |
| --- | --- |
| `active` | 来自对象活动标志。非活动时增益和优先级为 0，位置为 (0.5, 0.5, 0)。活动对象也能显式给出静音增益。 |
| `gain` | 原始线性幅度默认 1，静音为 0。显式六位码值 `v` 的分贝值为 `15 − v`（0–14）或 `14 − v`（15–63），幅度为 `10^(dB/20)`。输出含[布局无关的调节](#布局无关的自定义-trim)或[所选布局的 trim](#按扬声器布局选择-trim)。 |
| `priority` | 默认 1，显式五位码值除以 31。 |
| `x`、`y` | 左壁到右壁、前壁到后壁，范围均为 [0, 1]。六位码值封顶到 62 后除以 62。 |
| `z` | 地板 −1，屏幕中心高度 0，天花板 1。符号位 1 为正、0 为负，幅度为四位码值除以 15。 |

按 [§6.3.9.6–8](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=188)，基础属性和空间属性可分别复用同一对象的上次状态。增益码 `11` 则引用同一时刻前一个对象的增益，首对象缺少引用来源时报告错误。位置差分使用三位补码，范围为 −4 到 3。每轴在上一标准精度格点上加差分并按该轴范围限幅。屏幕中心对应 (0.5, 0, 0)。

## 扩展精度位置

ABI 1.79 的 `OOA_CAP_AC4_OAMD_PRECISION` 表示直接对象和已启用的 A-JOC 绑定入口支持逐对象位置精化。宿主读取 `object_updates` 时直接使用坐标。对象顺序、增益、活动状态和时间戳沿用原来的约定。

按 [ETSI TS 103 190-2 V1.3.1 §6.2.8.5](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=143)，每次对象更新都读取 `b_add_table_data`，包括停用和属性复用。值为 1 时，四位 `add_table_data_size_minus1` 加 1 给出表长（1–16 字节），表可从字节中间开始。该节调用 `add_per_object_md` 时的参数次序与 [§6.2.8.10 的声明](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=147)相反，[解析器](../../src/ac4/oamd.cpp)按字段名解释。

| 对象状态 | 表内字段顺序 | 单字节全零表 |
| --- | --- | --- |
| 活动动态点，包括位置复用 | `b_obj_trim_disable`、`b_ext_prec_pos` 及可选位置修正、`b_headphone` | 3 个零标志，尾部 5 位零 |
| 床、ISF、LFE 或任一停用对象 | `b_obj_trim_disable`、`b_headphone` | 2 个零标志，尾部 6 位零 |

单字节全零表与省略附加表等效。复用位置时保留上次精化后的坐标，允许显式空掩码 `000`，非空掩码返回 `OOA_UNSUPPORTED`。

`b_ext_prec_pos=1` 时，按 [§6.2.8.11](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=147)、[§3.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=28)和[表 122–125](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=204)，三个存在位从下标 0 开始，依次标记 Z、Y、X。随后按 X、Y、Z 读取标记的轴。两位码 00、01、10、11 分别加 1、2、−1、−2 个五分格。未标记的轴修正量为零。

[绝对与差分坐标](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=192)使用同样的单位。水平轴的标准格为 1/62，垂直轴为 1/15。绝对水平码 63 先按 62 处理，Z 先应用符号。差分使用上次的标准格点。叠加差分和五分格修正后才对最终坐标限幅。修正幅度小于半格，因此将上一坐标换算为格数并取最近整数即可还原预测值。

例如格点 (10, 14, 6) 带修正 (+2, −1, +1)，交付 (52/310, 69/310, 31/75)。下一次差分仍以 (10, 14, 6) 为基准。[精度回归](../../tests/ac4_precision.py)逐点核对 5.1.4 输出，并比较带与不带修正时的干声、跨帧更新和排空。

## 扬声器分区

ABI 1.80 提供 `OOA_CAP_AC4_OAMD_ZONES`。在表内任一对象绑定模式上追加 `OOA_AC4_BIND_ZONES`，输出须覆盖 `ooa_ac4_block.object_zones`。每个下标与 `object_updates` 一一对应。分区、吸附和高度设置随所属 AU 交付，首个 AU 预读、拼接和排空沿用对象信号的时钟。独立 LFE 只使用活动状态与增益。

完整或部分复用可单独更新位置、分区或其他属性。新的分区组从全区域、允许高度、关闭吸附开始。组复用沿用上次的三个值。[表 99](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=189)的非活动默认值关闭高度输出，重新激活时可继承该设置。未启用分区的旧读取器要求活动点使用全区域、允许高度且关闭吸附，重新激活时需恢复这些值。

[V1.3.1 表 103](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=193)的 `group_zone_flag[]` 按发送顺序从 0 编号。三位依次表示吸附、关闭高度、附带区域码，与 [V1.2.1 表 137](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf#page=185)的整数掩码一致。`001` 后跟区域码 `000` 表示显式给出全区域。

[表 104](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=193)定义的区域码 0–6、允许高度输出与吸附由[点对象渲染器](ac4-scene.md#扬声器分区与吸附)消费。保留码 7 返回 `OOA_UNSUPPORTED`。

## 发散属性

ABI 1.82 提供 `OOA_CAP_AC4_OAMD_DIVERGENCE`。在已有分区绑定上增加 `OOA_AC4_BIND_DIVERGENCE`，以 `object_divergence[i]` 读取第 i 条更新的发散量。它表示左右两个声源在房间宽度上的间距比例，范围为 0 到 1。吸附与墙面限幅在[计算目标增益时](ac4-scene.md#水平发散)应用，原始属性仍可供下一次更新复用。

按 [TS 103 190-2 表 105、109–111](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=194)，其他属性组的 `1000` 选择发散。模式 `00` 的四个短码依次等于六位码 26、29、32、63。模式 `01` 复用本对象上一更新的值，`10` 直接查六位码 1–63。独立首更新引用缺失历史时报损坏。保留模式 `11` 和长码零返回 `OOA_UNSUPPORTED`。

新属性组省略发散时取零。只更新位置或分区时沿用原值，停用对象清零。自适应 A-JOC 的下混和上混各自保存历史。独立 LFE 只使用增益和活动状态。

## 对象宽度

ABI 1.90 提供 `OOA_CAP_AC4_OAMD_WIDTH`。宿主在分区和发散绑定上追加 `OOA_AC4_BIND_WIDTH`，以 `object_widths[i]` 取得第 i 条更新的三轴宽度。Python 读取器的 `bind_width=True` 同时启用这三项。宽度与位置使用相同的轴序，X 为左右，Y 为前后，Z 为垂直。每轴均为 [0, 1] 的比例。宽度描述声像范围，交付时保留原始对象增益。

按 [§6.2.8.7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=145) 及[表 105–106](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=194)，其他属性组掩码 `0001` 表示宽度，`1001` 先传宽度再传发散。`object_width_mode=0` 时，单个五位码值除以 31 后用于全部三轴。模式 1 按 X、Y、Z 分别传送五位码值，每轴各除以 31。例如 `1 00000 00110 11111` 对应 (0, 6/31, 1)。

复用整个渲染块或只更新位置、分区时保留上次宽度。新传的其他属性组省略宽度、恢复组默认值或对象停用时，三轴均清零。自适应 A-JOC 下混与上混各自保留宽度，独立 LFE 的三轴始终为零。[位流测试](../../tests/ac4_oamd_tests.cpp)核对跨帧复用、两段属性、失活后重启，以及截断和发散码错误后的状态。

## 屏幕锚定与距离

ABI 1.91 提供 `OOA_CAP_AC4_OAMD_ANCHORS`。在分区、发散和宽度绑定上追加 `OOA_AC4_BIND_ANCHORS`，输出块须覆盖 `ooa_ac4_block.object_anchors`。Python 读取器的 `bind_anchors=True` 同时启用这四项。每条 `object_anchors[i]` 对应同下标的 `object_updates[i]`。映射前的位置仍由 `object_updates[i]` 交付。

按 [§6.2.8.7](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=145) 和[表 105–108](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=194)，其他属性组的掩码 `1111` 依次传送宽度、屏幕参数、距离和发散。屏幕与距离可以分别传送。

| 掩码位 | 输出字段 | 换算 |
| --- | --- | --- |
| `0010` | `screen_factor` | 三位码值加 1 后除以 8，最小值为 1/8。该位为 0 时，屏幕系数和深度指数均为 0。 |
| `0010` | `depth_exponent` | [附录 F.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=242) 的 Y 轴指数。两位码 00、01、10、11 依次对应 0.25、0.5、1、2。 |
| `0100` | `distance_factor` | 该位为 0 时取 0，表示未指定距离。该位为 1 时先读 `b_obj_at_infinity`，为 1 时返回正无穷，为 0 时按四位码查表 108，范围为 1.1 至 50.1。 |

例如掩码 `0110` 后的 `010 10 0 1011` 给出屏幕系数 3/8、深度指数 1 和距离系数 12.6。复用整个渲染块或只更新位置、分区时保留这三项。下一次传送其他属性组时按新掩码取值，组默认值、对象停用和独立 LFE 均对应三个零。自适应 A-JOC 下混与上混各自保存历史。

[渲染端](ac4-scene.md)依据播放环境的屏幕位置与尺寸调整 X 和 Z。按 [TS 103 448 §5.1.5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=19) 忽略母带的 `master_screen_size_ratio`。距离系数仅作为元数据交付，原始增益、延时和声像保持原值。

## 支持边界与验证

公共和逐对象附加表末尾均仅接受 0–7 位零填充。所选绑定路径遇到额外字节、非零尾位、保留的 warp、trim 模式或耳机操作模式、保留的衰减码、非零 trim 保留位及床混音参数时返回 `OOA_UNSUPPORTED`。九组配置均须符合这些约束。表长超过剩余输入或已支持的字段越过表界时返回 `OOA_CORRUPT`。TOC 中的表越界定位到 `OOA_STAGE_FRAMING`，独立 OAMD 子流或音频子流中的对象表越界定位到 `OOA_STAGE_OAMD`。

绑定读取器遇到屏幕或距离字段且未启用 `OOA_AC4_BIND_ANCHORS` 时返回 `OOA_UNSUPPORTED`。属性截断、时刻冲突和缺少预测值由 `OOA_STAGE_OAMD` 报告损坏。独立 OAMD 子流末尾仅允许字节对齐，内嵌 OAMD 之后允许音频元素填充。单独选择 `OOA_AC4_DIRECT_OBJECTS` 只读取动态子流的全频信号。

[位流向量](../../tests/ac4_oamd_tests.cpp)覆盖跨对象增益、时间复用、三轴差分、边界时刻和截断。[直接对象](../../tests/ac4_objects_host.py)与 [A-JOC 宿主测试](../../tests/ac4_ajoc_host.py)用自写 AC-4 帧核对 PCM、更新次序、预读和排空。[组时序测试](../../tests/ac4_group_timing.py)比较内嵌与独立时序的对象 PCM 和属性，并核对 5.1.4 的逐样本增益。[扬声器渲染](ac4-scene.md)按动态点位置和静态身份计算输出，ISF 需有对应布局的矩阵。[场景测试](../../tests/ac4_scene.py)覆盖同床和分床的后环绕折叠、带符号的 ISF 系数及缺少矩阵时的拒绝。商业编码器参考另行验证。
