# MPEG-H LC 与 Baseline 主节目

libooa 的 [C 接口](../HOST_API.md#mpeg-h-的-c-接口)与 [Python 读取器](../PYTHON.md#mpeg-h-lc-主节目)从裸 MHAS 包或外置配置加原始帧输出交错的浮点 PCM，支持声道床、对象及二者的组合。LC 还可解码[一至三阶固定环境声场](#固定环境声场)和[方向与环境混合声场](#方向与环境混合声场)，支持[声床与 HOA 联合输出](#声床与-hoa-联合输出)和[带对象的混合节目](#对象与-hoa-联合输出)。[文件工具](mpegh-mp4.md)另支持普通 MP4、分片 MP4 的单轨解封装与按电影时间轴导出。

## 原生读取器

在[启用 MPEG-H FD 的构建](../SDK_BUILD.md#mpeg-h-fd)中查询 `OOA_CAP_MPEGH_FD`。输出为 48 kHz、小端 32 位浮点交错数据。新文件路径须为空闲文件名。轨道编号从 0 起，按容器内全部轨道的顺序计数。

```sh
ooa streams decode mpegh-fd stereo.mhas stereo.f32le
ooa streams decode mpegh-oam objects.mhas signals.f32le
ooa streams decode mpegh-oam-spread spread.mhas wide.f32le
ooa streams decode mpegh-hoa field.mhas acn.f32le
ooa streams decode mpegh-bed-hoa programme.mhas bed-and-acn.f32le
ooa streams decode mpegh-oam-hoa programme.mhas bed-objects-acn.f32le
ooa streams decode mpegh-mae bed.mhas selected.f32le
ooa streams decode mpegh-oam-mae scene.mhas selected-objects.f32le
ooa streams decode mpegh-fd movie.mp4 original.f32le --coded-stream 1
ooa streams decode mpegh-fd movie.mp4 edited.f32le --coded-stream 1 --timeline movie
```

- [解码器](../../src/mpegh/fd.cpp)接收 LC Level 1–4 和 [Baseline Level 1–4](#baseline-profile) 的频域子集。`mpegh-fd` 按组顺序交付[一个或多个声道组](#多组声道的原样输出)。选择[编码下混矩阵](#多个声道组的下混)时还可合并多个声道组。`mpegh-oam` 读取[含点对象的节目](#低延迟对象元数据)，`mpegh-oam-spread` 还接收[对象扩散](#对象扩散)。使用 AudioPreRoll 时须将其声明为首个元素。主流可重复相同配置，当前序列须保持标签和配置不变。控制包包括同步、同步间隙、填充、缓冲信息和逐帧裁剪。按 [ISO/IEC 23008-3:2026/FDAM 1 表 226](https://standards.iteh.ai/catalog/standards/iso/18520d32-7c8b-4c00-a56c-4203e4477872/iso-iec-23008-3-2026-amd-1) 跳过应用自定义类型 128–261、390–517。裸 MHAS 与[单轨 `mhm1`](mpegh-mp4.md#mhm1-支持范围)可携带[标签 2049 的提示音](mpegh-earcon.md)。默认按提示音自己的配置校验，主节目保持原来的采样时钟和增益。文件工具的 `mpegh-fd` 和 `mpegh-mae` 可用 `--earcon-mix ooa-v1` 显式选择[声床混音](mpegh-earcon.md#声床混音)。
- **帧内填充**。`ID_EXT_ELE_FILL`（[类型 0](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=8)）可位于首个声道元素之前、声道元素之间或帧尾。[ISO/IEC 23008-9 表 3](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=18)要求 FILL 的配置长度与分片标志均为 0。主帧和内嵌预卷均按[配置顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asc.cpp#L613-L672)读取扩展，保留填充与 OAM、HOA 的先后次序。每个填充可省略载荷、显式给出字节数（含零）或使用该元素声明的缺省长度。声道元素的位长度和帧尾对齐位单独校验。测试覆盖[预卷后的立体声对](../../tests/mpegh_fd_cli.py)、[声床与对象](../../tests/mpegh_lengths.py)和 [HOA 传输](../../tests/mpegh_hoa.py)。
- **元数据分段标志**。默认按 AU 读取完整的[对象元数据或 HOA 数据块](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=8)。相依帧可[复用上一帧的对象轨迹](#相依帧复用)。启用分段且长度非零时，默认要求起止两位均为 1。按末片时刻编排的音源可选择[跨 AU 元数据时钟](#跨-au-元数据时钟)。检查工具另提供[原始字节提取](mpegh.md#oam-与-hoa-原始载荷)。
- [频域声道对](../../src/mpegh/cpe.cpp)可共用窗序列与窗形，也可[逐声道独立选窗](#左右声道独立选窗)。共窗时可应用全带和逐带 M/S。LC 还支持共窗时左右独立的频带数。基础能力覆盖独立长正弦窗帧。[相依帧](#相依帧与随机进入)、[长短窗切换](#长短窗切换)、[KBD 窗与 TNS](#kbd-窗与-tns)分别查询对应能力。ABI 1.83 起还支持[预测立体声](#预测立体声)。[频域预测](#频域预测)需要本地系数表。当前频域解码要求关闭 LTPF、混叠对称和 FAC。纯声道和纯声场模式要求关闭接收端延迟补偿。
- 合成后执行帧内裁剪。即使整帧裁掉，下一帧仍叠加其合成尾部。随机进入时从带预卷的独立帧或更早的独立帧开始。`--preroll N` 在编码时间轴丢弃前 N 个主访问单元（AU）的输出。内嵌预卷只计入 `embedded_preroll_units`。
- 默认 `coded` 按编码顺序输出。`--timeline movie` 校验每帧的累计时刻，按照编辑表播放，替代手动预卷。报告 `frames` 为每路输出长度，`access_units` 为贡献样本的主 AU 数。同一段重复使用只解码一次。

## Baseline Profile

ABI 1.126 起，用 `OOA_MPEGH_FD_BASELINE` 单独查询 `OOA_CAP_MPEGH_FD`。读取器从配置识别 profile，创建时沿用声床、对象和场景交互各自的标志。裸 MHAS、外置配置加 AU、`mhm1` 和 `mha1` 共用同一解码路径。输入限 48 kHz、帧长索引 1，每个 AU 对应 1,024 点。[采样率表 5](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=50)规定该频率写为索引 3。读取器按实际频率判断，兼容索引 31 后显式写入的 48,000 Hz。

| [主标记](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=68) | 级别 | 核心信号上限 | 参考布局声道上限 |
| --- | --- | ---: | ---: |
| `0x10` | 1 | 5 | 5 |
| `0x11` | 2 | 9 | 9 |
| `0x12` | 3 | 16 | 16 |
| `0x12` | 3，受限的纯对象节目 | 24 | 24 |
| `0x13` | 4 | 28 | 24 |

**信号和工具。** [ISO/IEC 23008-3:2019/Amd.2 表 AMD2.1、AMD2.2](https://cdn.standards.iteh.ai/samples/79147/1d6f42f4b1e445aca4417969eb5fa0dd/ISO-IEC-23008-3-2019-Amd-2-2020.pdf#page=9)限定声道和对象组。频域解码器支持一个声道组、连续的对象组，或两者依次出现。纯声道节目还可通过[编码矩阵](#多个声道组的下混)合并多个声道组。共窗时要求 `common_max_sfb=1`，声道对传送 TNS 时要求 `tns_on_lr=1`。下混配置的 `phaseAlignStrength` 须为 0。嵌入或独立传送的场景含切换组时，均须声明[声道元素位数](#声道元素位数)。libooa 先解码各路再应用组选择，静音成员也计入表中上限。

**第 3 级的纯对象节目。** 核心信号或参考布局超过 16 路时，各组须为对象，每路用一个 SCE。该模式关闭噪声填充、增强噪声填充、MCT、LTPF 和 FDP，启用本地 FDP 表的构建也执行这一限制。MAE 场景组数仍以 [16 组](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=53)为限。24 路扬声器声床需要第 4 级。

**兼容声明。** [配置扩展 7](mpegh.md#配置与信号组)可在 LC 主配置中声明 Baseline 兼容性。解码器使用主配置与最低已声明 Baseline 级别的共同子集，主配置的采样时钟和资源上限保持有效。例如 LC 4 声明兼容 Baseline 3 时可交付 24 路受限对象，LC 3 的上限仍为 16 路。主标记为第 5 级、时域核心、SAOC 以及 Baseline 中的 HOA 超出解码范围。该策略检验逐帧解码所需的工具和资源，完整 profile 一致性及广播封装验收另计。

**离线对照。** 自写的四组[声床](../../tests/mpegh_bed.py)采用 CICP 2、6、16、13，六组[对象](../../tests/fixtures/mpegh_oam.py)分别携带 5、9、16、17、24、28 路增益各异的单声道信号。每组使用直接 Baseline、LC 加兼容声明、LC 三种配置。对 17、24 路使用 LC 4 与 Baseline 3 的组合。各组均有一个独立 AU 和一个相依 AU。在 macOS arm64 Release 上，libooa 与 [Fraunhofer mpeghdec 4448b69](https://github.com/Fraunhofer-IIS/mpeghdec/tree/4448b69738da2fa5f2f2f2b0ce29eea32509e046) 各自的三种配置输出逐位一致。下表给出每种配置相对[直接余弦合成](../../tests/fixtures/mpegh_fd.py)与[逐样本移动增益](../../tests/mpegh_oam_render.py)的最大绝对差上界。参考解码器交付扬声器输出。

| 输出 | 每种配置的样本值数 | libooa | mpeghdec |
| --- | ---: | ---: | ---: |
| 原始声床 | 86,016 | 1.49×10⁻⁸ | 6.67×10⁻⁵ |
| 对象干声 | 202,752 | 1.83×10⁻⁹ | — |
| 对象渲染至立体声 | 24,576 | 1.58×10⁻⁸ | 4.93×10⁻⁵ |

另用两个分别按 256 和 1,024 点更新的对象组核对随机接入。组合四个级别、可选声床、可选元素位数、显式目标或预卷复用、立体声或 7.1.4 输出共 64 例。每个解码器内，随机进入后的两个 AU 与连续播放对应区间逐位一致。对象只在前方左右扬声器之间移动。[容器测试](../../tests/mpegh_oam.py)另覆盖普通与分片 MP4、跨帧剪辑、重复区间及空编辑。

## 跨 AU 元数据时钟

**适用条件。** 音源约定在末片所在的 AU 启用新元数据时，使用 `ooa-end`。这是 OOA 的显式时钟约定。[ISO/IEC 23008-9 表 3、4](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=18)允许 OAM 和 HOA 声明分段。[USAC §6.2.4](https://previewnorm.com/iso/ISO%20IEC%2023003-3-2012%20PDF.pdf#page=72)规定在收到末片后把完整载荷交给扩展解码器。该规则给出交付时刻，跨 AU 的 PCM 生效区间仍缺少[独立参考输出](mpegh.md#oam-与-hoa-原始载荷)。默认读取器遇到首个非完整片段返回 `OOA_UNSUPPORTED`。

```sh
ooa streams decode mpegh-oam objects.mhas signals.f32le --metadata-timing ooa-end
ooa streams decode mpegh-hoa field.mp4 acn.f32le --coded-stream 1 --metadata-timing ooa-end
```

文件工具在摘要中报告 `metadata_timing=ooa-end`，也可用于 `mpegh-oam-spread`、`mpegh-oam-mae`、`mpegh-bed-hoa` 和 `mpegh-oam-hoa`。ABI 1.123 起，用 `OOA_MPEGH_FD_METADATA_AT_END` 单独查询 `OOA_CAP_MPEGH_FD_OBJECTS` 或 `OOA_CAP_MPEGH_FD_HOA`，创建时把该位加到对应的读取器标志。Python 在 `objects=True` 或 `hoa=True` 时传入 `metadata_at_end=True`。

**生效样本。** 先用独立 AU 建立完整历史。每个扩展按声明顺序独立拼接。首片的起止位为 `10`，中间片为 `00`，末片为 `01`。每个相依 AU 为该扩展提供一个非空片段，首片后可直接接末片。单片完整块仍用 `11`。每个 AU 立即交付自己的音频，按 [LC 帧长规则](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=52)在未裁剪的 1,024 点上处理。

| 分段所在 AU | 低延迟 OAM | 一至三阶固定环境 HOA |
| --- | --- | --- |
| 首片、中间片 | [复用](#相依帧复用)该组上次解码的目标及相对时刻，按本 AU 的 MAE 设置调整 | 每槽保持上次的终值指数 $p$，全帧乘 $2^{-p}$，等价于显式发送零变化码 |
| 末片 | 对拼接后的完整块解码一次，首段从上帧终点接入，各目标按本帧步长生效 | 以保存的指数解差分，或读取绝对指数，应用本帧增益曲线后投影到 ACN/N3D |

各组元数据、声道和对齐位均通过校验后，[解码器](../../src/mpegh/cpe.cpp)才提交片段与预测历史。末片所在 AU 即使全部裁去，也会更新下一帧的起点。同标签、同配置的重发保留片段。重置丢弃片段和解码历史。分段须在下一个独立 AU 之前结束。独立 AU 的对象组可使用[预卷中的对象轨迹](#预卷中的对象轨迹)。含可重新分配传输槽的 HOA 按[可变声场的末片时钟](#可变声场的末片时钟)保持上一帧的终态。

缺首片、拼接期间遇到空载荷或另一个起点时返回 `OOA_CORRUPT`。输入结束仍缺末片时，`mpegh_finish` 返回 `OOA_TRUNCATED`。每个扩展最多暂存 898 字节，覆盖 28 个对象每帧四次全字段差分的上界。起止标志仅记录块边界，传输层仍需保证 AU 连续和完整。

**对照。** [自写码流](../../tests/fixtures/mpegh_segments.py)用相同频谱生成分段版和等价的逐帧版。[对象测试](../../tests/mpegh_host.py)逐帧检查干声、轨迹和裁剪，[双声道测试](../../tests/mpegh_oam_render.py)令两个对象在末片所在 AU 交换左右声道，按线性增益逐样本计算输出。[声场测试](../../tests/mpegh_hoa.py)逐分量对照直接余弦合成与四面体投影。[交互测试](../../tests/mpegh_mae_position.py)在传输三轴扩散时改变位置偏移，[多组测试](../../tests/mpegh_cpe_tests.cpp)覆盖两个组同时拼接及末组错误后的重试。

另将三种 OAM 步长的差分载荷、两种优先级的[三轴更新](../../tests/fixtures/mpegh_spread.py)及一至三阶固定 HOA 的增益载荷分别按所有字节边界拆成两片或三片。334 组 OAM 的 3,323,904 个干声样本值和 6,580 条更新、28 组 HOA 的 1,887,232 个 ACN 样本值都与等价逐帧编码完全一致。对照直接余弦合成，干声最大绝对差小于 $9.31\times10^{-10}$。加入增益和[独立球谐投影](../../tests/fixtures/mpegh_hoa_higher.py)后，ACN 最大绝对差小于 $5.13\times10^{-7}$。这些结果验证 OOA 末片时钟，其他发送端的时钟仍需单独确认。

### 可变声场的末片时钟

ABI 1.128 起，以 `OOA_CAP_MPEGH_FD_HOA_VARIABLE` 和单个标志 `OOA_MPEGH_FD_METADATA_AT_END` 查询能力。创建时将该标志加到已有的 HOA 读取器选项。Python 使用 `library.mpegh_reader(hoa=True, metadata_at_end=True)`，文件工具使用 `mpegh-hoa --metadata-timing ooa-end`。该约定适用于前述分段规则下的一至三阶单层声场。[方向节点](#方向与环境混合声场)、[Huffman 表](#huffman-标量向量)和[向量码本](#码本量化向量)仍按码流所需工具选择。单个拼接块的上限为 898 字节。

[解码器](../../src/mpegh/hoa.hpp)在首片和中间片所在的 AU 合成新的传输 PCM。每个槽保持前一个 AU 的终值增益指数。上一帧的插值在边界处结束，以下状态用于当前 1,024 点。收到末片后，从这些状态出发解码一次完整的 `HOAFrame()`，在末片所在的 AU 应用新的增益和空间参数。

| 前一帧传输槽 | 等待末片时的状态 |
| --- | --- |
| 额外环境分量 | 进入或延续的 ACN 转为延续。退出的槽转为空槽，后续重新分配须给出索引 |
| 向量 | 沿用量化头及已完成过渡的权重。长度模式 1 中，已交给环境槽的分量权重归零 |
| 方向 | 沿用当前方向和预测终值。方向编号 0 只将原方向延长一个 AU，随后直接方向贡献归零 |
| 空槽 | 保持空槽。传输信号的频谱历史和增益指数继续推进 |

例如[向量向环境槽交接 ACN 3](../../tests/fixtures/mpegh_segments.py)时，AU 1 将向量的该项淡出。AU 2 只收到下一次更新的首片，环境槽单独承担 ACN 3。AU 3 收齐更新，环境槽退出，向量的该项随插值恢复。此时序由音源约定。标准中的[环境状态和向量语法](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=36)用于解读完整载荷，其他发送端的分段生效时刻仍需独立核验。

**对照范围。** 19 组[自写信号](../../tests/fixtures/mpegh_hoa_dynamic.py)分别覆盖环境槽、直传向量及二者的交接。将目标更新按所有字节边界拆为两片或三片，得到 183 和 972 例，裸 AU 与分块 MHAS 的 96,061,440 个 ACN/N3D 样本值分别与显式逐帧传送的结果逐字节相同。19 组显式序列共 1,302,528 个值，与直接余弦合成和投影公式的最大绝对差小于 1.32×10⁻⁸，与[libmpegh f7ff0ac 空间层](../../tools/mpegh_hoa_spatial_reference.c)的最大绝对差小于 2.99×10⁻⁸。空间层接收逐帧完整元数据和独立合成的传输 PCM，分片拼接和时钟由 libooa 验证。

另用可选码本 1、2、3、7 作为 Huffman 预测的前态，12 组共 593,920 个值与逐帧版逐字节相同，和独立公式的最大绝对差小于 1.26×10⁻⁸。[方向测试](../../tests/mpegh_cpe_tests.cpp)使用前方和左方两个自写节点，逐点核对方向切换、正负预测、切至向量以及方向 0 的延续。[宿主测试](../../tests/mpegh_hoa.py)与[文件测试](../../tests/mpegh_oam.py)覆盖重置、整帧裁剪、预卷、未完成的更新、普通和分片 MP4 的跨帧剪辑。

## 场景交互

文件工具的 MPEG-H FD 各输出模式均可用 `--mae` 启用场景交互，包括带扩散的对象以及纯声场、声床加声场、对象加声场。`mpegh-mae` 和 `mpegh-oam-mae` 分别按声床和点对象模式自动跟随码流选择。交互保留各路 PCM 槽位，纯声床另可送入[编码下混矩阵](#场景交互与编码矩阵)。

- **场景来源**。在第一个 AU 前，从 MHAS 类型 3 包或配置扩展 3 取得[场景目录](mpegh.md#场景与帧)。裸 AU 必须带内嵌场景配置。重复相同的无场景配置后，独立场景须重新出现。等待期间暂停交互，收到同一场景后沿用原选择。切换到不同场景需重置读取器。
- **信号与组**。当前单流子集要求组覆盖全部元数据元素。ID 从 0 开始，依次列出声道、对象和可选的[声场](#声场交互)。移位声道对先恢复顺序，组内成员的列举顺序不改变 PCM。每个切换组接管成员的开关。开启时只播放当前成员，关闭时保留所选 ID。成员须覆盖完整信号组，且只属于一个切换组。参见 [ISO/IEC 23008-9 §5.31](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=44) 和 [ATSC A/342-3 §4.2](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=9)。
- **预设与覆盖**。预设条件仅指定所引用的目标，并固定其开关。直接开启某个成员时还会锁定该选择。用户只能修改仍开放的属性。每次选择都从所给预设或目录默认值出发，整组验证通过才生效。未通过的请求保留上次选择。
- **增益**。[初值原码](https://github.com/Fraunhofer-IIS/mmtmhasparserlib/blob/66fbb4019ceadf02ceaaf19ae18c135184ca8a21/include/mmtmhasparserlib/mhasasipacket.h#L117-L140) q 对应 (q−191)/2 dB。原码 0 对应 −95.5 dB。用户增益在组允许的范围内替换初值。开组按 10^(dB/20) 乘以各槽的合成值，关组交付静音。只对下一完整 AU 及后续 AU 生效。组增益保持到下一次选择。频谱重叠和对象更新持续推进，渲染时再施加 OAM 的独立增益。

上述时序为 [OOA 逐帧控制](../../src/mpegh/interaction.cpp)。范围限单一 LC 或 Baseline 主流，场景数据集接受类型 0、1、2、5、8、9。带位置初值或下混替代条件的预设需要对应选项。预设直接关闭单个切换成员、多流联动和切换淡变仍待验证。

### 交互响度补偿

启用 MAE 后，场景中的[数据集 9](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=47)为组开关、增益和成员切换提供公共增益补偿。交互视图和文件摘要中的 `gain_db` 保留各组的设定值。输出 PCM 已包含公共补偿，宿主直接使用。该处理独立于类型 13 包的节目响度归一化和动态范围控制。

1. 以当前预设为参照，先应用匹配的下混条件。省略预设时使用目录默认值。再应用宿主或带内选择，得到当前混音。两次计算都按[目录顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asi.cpp#L908-L965)取对应的组响度及参与掩码。各预设和目录默认值分别拥有一套补偿参数，缺省时计入所有组。
2. 对两次混音分别求 $P=\sum_i 10^{(L_i+G_i)/10}$。仅对掩码中开启的组求和，每组计一次。组响度 $L_i=0.25q_i-57.75$ dB，缺少组响度时各组等权。$G_i$ 为该次混音的组增益。OOA 保留预设的半分贝和宿主的浮点精度。
3. [补偿量](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L754-L821)为 $10\log_{10}(P_{\mathrm{ref}}/P_{\mathrm{current}})$ dB。任一功率为零时取 0 dB。下限码、上限码每步分别为 −3、+3 dB，下限码 15 表示衰减不限。缺省范围为负无穷至 +21 dB。限幅后的补偿量叠加到全部开启组，包括未参与求和的组，随后进行输入均衡与下混。

**逐样本对照。** macOS arm64 上用 Fraunhofer UI Manager `4448b69` 为 115 份[自写双 AU 节目](../../tests/fixtures/mpegh_mae.py)写入控制包。每份节目采用固定选择及整数 dB 增益。下表列出立体声、5.1、7.1、5.1.4、7.1.4 上每套解码器的输出值数量，以及相对直接余弦合成、组功率比和扬声器叠加的最大绝对差上界。

| 交互方式 | 扬声器样本值 | libooa | Fraunhofer 解码器 |
| --- | ---: | ---: | ---: |
| 55 份声床，含掩码、限幅、静音和预设 | 856,064 | 2.44×10⁻⁸ | 7.05×10⁻⁵ |
| 40 份声床与对象同组，两个对象分别偏移 ±15° 到前左、前右 | 622,592 | 4.66×10⁻⁸ | 7.05×10⁻⁵ |
| 20 份从响度相差 6 dB 的声床和双对象中选择一组 | 311,296 | 6.34×10⁻⁹ | 6.92×10⁻⁵ |

[跨帧测试](../../tests/mpegh_mae.py)另按 OOA 的逐帧时序核对移动、静音、对象和声场组合及下混条件。

**半分贝预设。** [Fraunhofer 解码器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L982-L997)计算当前功率时将未覆盖的预设增益换算为整数 dB。单组立体声锁定在 −3.5、+3.5 dB 时，按输入输出波形拟合得到约 −3.0002、+3.9998 dB。OOA 以相同精度计算参照和当前功率，沿用预设时补偿为 0 dB，实测保留 −3.5、+3.5 dB。

### 带内用户交互

[ATSC A/342-3 附录 A.4.3](https://www.atsc.org/wp-content/uploads/2025/08/A342-3-2025-07-MPEG-System.pdf#page=19)允许系统将用户选择写入 MHAS 类型 12 包。裸 MHAS 和 [`mhm1`](mpegh-mp4.md#mhm1-支持范围) 通过同一读取器接收。C 宿主启用 `OOA_MPEGH_FD_MAE`，Python 使用 `mae=True`。文件工具可直接跟随码流。

```sh
ooa streams decode mpegh-fd programme.mhas feeds.f32le --mae stream
ooa streams decode mpegh-oam-hoa scene.mp4 selected.f32le --mae stream --coded-stream 1 --timeline movie
```

**目录与时钟。** 交互包标签须与当前主配置一致，场景须已就绪。按 [ISO/IEC 23008-9 §6.3](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=55)，有预设时指定一个有效预设 ID。每组按 ID 传输一次完整状态，顺序可变。开启的组须填写目录允许的增益和位置字段。每个切换组至多开启一个成员。预设锁定的选择和属性优先。签名按长度跳过，WIRE 路由和局部缩放超出范围。

读取器在完整包通过校验后更新交互视图，下一主 AU 采用新值。选择持续到下一份状态或宿主调用 `mpegh_select`。同一 AU 前最后提交的选择生效。文件工具在接收包后应用该 AU 的显式命令。带内包本身占零个采样点，`mae_user_packets` 统计收到的类型 12 包。

**增益与位置。** [带内增益](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L233-L251)为 7 位绝对值，按 q−64 dB 替换预设增益并限于组范围。下限码和用户增益码均为 0 时，该组[静音](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L1322-L1335)，有效开关为关。位置采用[对象偏移](#对象位置和下混条件)的角度和距离换算并限于组范围。处理非中性对象偏移需要 C 的 `OOA_MPEGH_FD_MAE_POSITION` 或 Python 的 `positions=True`。文件工具交付干声，位置交互由宿主渲染。

**随附控制。** [Fraunhofer 的写入器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghUIMan/src/mpeghUIManager.cpp#L580-L645)会在配置处同时插入类型 13。当前 FD 配置限无编码 DRC 集的节目，允许保留默认行为或显式关闭处理。[空效果列表](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L530-L559)沿用解码器默认值。指定系统布局、开启响度归一化、请求具体 DRC 效果、调节处理参数或携带扩展时返回不支持。

**逐样本对照。** 用原版 Fraunhofer MPEG-H UI Manager `4448b69` 为 62 份自写双 AU 节目写入 86 个交互包和 62 个默认 DRC 包。[自写编码器](../../tests/fixtures/mpegh_mae.py)逐字段生成的交互载荷与其逐字节相同。macOS arm64 上 108 次文件导出的 1,832,248 个值与按 7 字节分块的读取器按对应区间取样的结果逐位一致。下表给出与直接余弦合成、组增益和球谐投影对照的最大绝对差上界。

| 输出 | 样本值数 | libooa | Fraunhofer 解码器 |
| --- | ---: | ---: | ---: |
| 36 份 2、6、8、10、12 路声床的增益与静音 | 565,248 | 2.14×10⁻⁸ | 7.34×10⁻⁵ |
| 两个对象经 ±15° 调整后分别到达前左、前右，渲染至五种布局 | 155,648 | 5.67×10⁻⁹ | 3.63×10⁻⁶ |
| 24 份声场切回双对象的混合节目，含可选声床和预卷 | 976,000 | 6.35×10⁻⁹ | — |

混合节目核对[逐 AU 选择](../../tests/mpegh_mae.py)后的声床、对象干声和全部 ACN 分量。另以相同 2、6、8、10、12 路声床分别传送 0° 和 15° 方位偏移。交互包变化后，Fraunhofer 解码器的 77,824 个声床样本值逐位相同。libooa 保留固定声床几何。目录开放位置交互的纯声床组收到非中性偏移时，读取器返回不支持。

### 文件工具按 AU 选择

用 `ooa streams inspect mpegh` 查看场景中的预设、组和切换组 ID。以下示例依次采用初始预设、调整声场组增益、在第二个 AU 从对象组切换到声场组。

```sh
ooa streams decode mpegh-hoa field.mhas acn.f32le --mae initial
ooa streams decode mpegh-bed-hoa concert.mhas stems.f32le --mae default --mae-group 12,on,gain=-2.5
ooa streams decode mpegh-oam-hoa scene.mp4 selected.f32le --coded-stream 1 --timeline movie \
  --mae default --mae-switch 7,member=48,gain=4 \
  --mae 1:default --mae-switch 7,member=77,gain=-3
```

| 选项 | 含义 |
| --- | --- |
| `--mae stream` | 采用初始选择，随后跟随[带内用户交互](#带内用户交互)。与手动选择分开使用 |
| `--mae [AU:]PRESET` | `initial` 使用 ID 最小的预设，缺省时采用组默认值。`default` 直接采用组默认值。数字 0–31 指定预设 ID |
| `--mae-group ID,字段` | 独立组 ID 为 0–127。字段可用 `on`、`off` 或 `gain=DB`。开关和增益可组合 |
| `--mae-switch ID,字段` | 切换组 ID 为 0–31。除开关和增益外，`member=N` 可选择成员组 ID 为 N 的信号 |

同一目标的多个字段用逗号分隔。每个目标在一次 `--mae` 后至多出现一次。下一次选择用新的预设与覆盖项替换原选择。读取器加载场景时先解析初始预设，其下混条件需要[目标 ID](#对象位置和下混条件)或相应的编码矩阵。

**时钟。** AU 从 0 开始，省略时取 0。多次手动选择按编码 AU 严格递增。首次手动选择之前沿用码流的有效状态。手动预卷和完全裁掉的主帧照常计数，内嵌 AudioPreRoll、配置包、场景包和提示音共用所属主帧的编号。[电影编辑](mpegh-mp4.md#主节目电影时间轴)在解码后取样，重复片段复用源 AU 的选择。超出最后一个 AU、组权限或增益范围的手动选择会使导出失败并清理本次新建的文件。

**摘要。** 使用手动选择时，`mae_selections` 记录第一个 AU 和后续每次手动选择的 `access_unit`、`preset_id` 及各组的 `id`、`selected`、`on`、`gain_db`，切换成员另列 `switch_id`。关闭切换组时仍可从 `selected` 读出选中的成员。`mae_preset_id` 给出最后一个输入 AU 的有效预设，组默认值对应 `null`。位置偏移和逐帧对象轨迹由 C 与 Python 接口交付。

[文件测试](../../tests/mpegh_mae.py)覆盖纯声场、声床与声场共享增益、对象与声场切换、跨 AU 元数据更新和下混预读。macOS arm64 上另对 24 份自写的双对象和二阶、三阶声场节目分别采用两组选择，组合裸 MHAS、手动预卷及普通与分片 MP4 剪辑。240 次导出的 4,147,000 个样本值与读取器按对应区间取样的结果逐位相同，与直接余弦合成、球谐投影及逐组增益的最大绝对差小于 5.90×10⁻⁹。

### 声场交互

ABI 1.133 起，C 宿主以单个标志 `OOA_MPEGH_FD_MAE` 查询 `OOA_CAP_MPEGH_FD_HOA`，创建时把该标志加入纯声场、[声床加声场](#声床与-hoa-联合输出)或[对象加声场](#对象与-hoa-联合输出)选项。Python 使用 `library.can_decode_mpegh_mae_hoa()` 查询。例如 `library.mpegh_reader(objects=True, hoa=True, mae=True, positions=True)` 可读取含声床、对象和声场的 LC 主节目，并允许宿主调整对象位置。

**成员编号。** [Fraunhofer 配置解析器](https://github.com/Fraunhofer-IIS/mmtaudioparser/blob/1529f8c50e79b2249c0fb70018ff1a96b2a86c16/src/mpeghparserpimpl.cpp#L246-L295)为每路声道、每个对象和每组 HOA 各分配一个元数据元素 ID。当前支持末尾单个 HOA 组。设声床共 B 路、对象共 O 个，C 的 `signal_mask` 第 B+O 位与 Python 的 `signal_indices` 中的 B+O 都代表整个声场。纯声场的 ID 为 0。M1 中 ID 8 控制全部 8 路传输重建的声场，二阶时包含 PCM 槽 8–16，三阶时包含槽 8–23。

**生效范围。** [切换组](../../src/mpegh/interaction.cpp)的成员须包含一个或多个完整信号组。组增益在声场重构后、裁剪前统一作用于全部 ACN/N3D 分量。静音期间继续更新频谱重叠、声场参数和对象轨迹。对象和声场同属一个 MAE 组时，位置偏移只作用于对象，声场方向保持原样。[交互测试](../../tests/mpegh_mae.py)还覆盖双对象与纯声场之间的切换。为纯声场组指定位置会使整次选择失败，并保留先前的选择。

**离线对照。** macOS arm64 上，Fraunhofer 解析器独立读取 131 种配置，404 个信号组的 1,096 个 ID 均与预期相同。133 份[自写节目](../../tests/fixtures/mpegh_mixed.py)包含 8 份 M1。按直接余弦合成、球谐投影和逐组增益核对 4,605,239 个样本值，最大绝对差小于 4.64×10⁻⁷。立体声、5.1、5.1.4、7.1.4 的 32 组输出按声床重排、移动对象和 AllRAD 矩阵复算，430,080 个值最大绝对差小于 3.11×10⁻⁸。这些 PCM 对照采用 OOA 的逐帧控制时序。

### 对象位置和下混条件

**位置。** [C](../HOST_API.md#mpeg-h-场景交互) 与 [Python](../PYTHON.md#mpeg-h-场景交互) 可在对象模式下选择位置交互。组内须含至少一个动态对象。按[元数据元素绑定](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L1350-L1386)，同组成员共用增益，只有对象更新位置。切换组按最终选中的成员判断权限。用户三元组替换预设偏移，接收组范围内的浮点角度及距离倍率。方位向左为正，仰角向上为正。组范围原码见[场景目录](mpegh.md#场景与帧)。

- 用户交互码的零点见 [ISO/IEC 23008-3 §17.7.5](https://www.normsplash.com/Samples/CSA/195772218/CSA-ISO-IEC-23008-3-20-en-3.pdf#page=6)。对作者预设，OOA 沿用 [Fraunhofer 播放解码器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L1288-L1386)的零点 128、32。方位为 1.5° × (A−128)，仰角为 3° × (E−32)，偏移分别限制在 ±180° 和 ±90°。[另一解析库](https://github.com/Fraunhofer-IIS/mmtmhasparserlib/blob/66fbb4019ceadf02ceaaf19ae18c135184ca8a21/src/mhasasipacket.cpp#L227-L243)采用 127、31，检查工具保留原码便于对照。距离倍率为 2^(D−12)，OOA 将预设和用户范围的下限统一为 0.00025。距离改变交付的半径，扬声器仍按单位距离投影。
- 在原始 OAM 目标上加角度偏移。超过极点时将仰角折回，方位再加 180°，最后归入 [−180°,180°]。位置变化沿用[增益插值时序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L1596-L1665)。起播以首个调整后的目标为起点，随后从上一次实际解码的目标过渡。预卷与完全裁掉的 AU 也会更新该起点。改选和失败重试均保留上一个目标。原始差分预测与组偏移分开保存。
- 例如第一帧的目标为 (15°, 0°, 1)，预设原码 (138, 30, 13) 使目标变为 (30°, −6°, 2)。切到 (−15°, +18°, 0.5) 后，下一目标 (7.5°, 9°, 1) 调整为 (−7.5°, 27°, 0.5)。上一端点保持 (30°, −6°, 2)。

**下混条件。** `ooa streams decode mpegh-oam-mae scene.mhas selected.f32le --downmix-id 2` 选择目标 ID 2 对应的条件。所有启用 MAE 的输出模式均可选择下混条件。单独指定 ID 时范围为 0–127，输出槽位和数量保持原样。命中时整套替换基础条件，未命中沿用基础条件。相同 ID 有多套条件时返回不支持。摘要中的 `mae_downmix_id` 给出所选 ID。

### 场景交互与编码矩阵

纯声床节目可在 MAE 选择后应用[编码矩阵](#声床下混矩阵)。按目标 CICP 布局选择矩阵，矩阵的 `downmixId` 同时选择预设条件。一个布局有多个 ID 时，用 `--downmix-id` 指定其中一个。布局与 ID 必须同时匹配。以下两条命令分别选择立体声和编号 9 的 5.1 下混。

```sh
ooa streams decode mpegh-mae bed.mhas stereo.f32le --downmix-layout 2
ooa streams decode mpegh-mae bed.mp4 surround.f32le --coded-stream 1 --downmix-layout 6 --downmix-id 9 --downmix-eq --active-downmix
```

ABI 1.130 起，使用 `OOA_CAP_MPEGH_FD_BED_DOWNMIX` 和单个查询标志 `OOA_MPEGH_FD_MAE` 检查能力。创建时组合 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_MAE | OOA_MPEGH_FD_BED_DOWNMIX`，设置 `downmix_layout`。指定 ID 时追加 `OOA_MPEGH_FD_MAE_DOWNMIX` 和 `downmix_id`。交互视图至少覆盖 `downmix_id`，返回实际选定的矩阵 ID。Python 使用 `library.mpegh_reader(bed=True, mae=True, downmix_layout=2)`。文件摘要中 `mae_downmix_id` 与 `downmix_id` 相同。

- **源信号。** C 的 `signal_mask` 和 Python 的 `signal_indices` 指向下混前的逻辑槽，包含所有声道组。按[预处理与格式转换的顺序](https://www.iis.fraunhofer.de/content/dam/iis/en/doc/ame/Conference-Paper/BleidtR-IEEE-2017-Development-of-MPEG-H-TV-Audio-System-for-ATSC-3-0.pdf#page=12)，每个源信号先应用组开关和增益，再做输入均衡与下混。文件摘要的 `downmix_matrix` 仅含编码增益和均衡器整体增益。输出 PCM、扬声器顺序与场景均描述目标声床。
- **交互时刻。** 选择在下一个完整输入 AU 生效。启用[主动下混](#主动下混)或频率相关均衡时，首个 AU 的选择也用于冷启动预卷。跨界分析窗分别使用相邻 AU 的输入增益，因此前一个输出 AU 的末段也可能受到下一段输入的影响。结束时用最后一个已接收 AU 的增益处理合成尾部。最后一次推送后再改选，已接收的信号保持原来的选择。
- **位置。** 声床采用矩阵的固定扬声器几何。[Fraunhofer](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/ui.cpp#L1350-L1386)和 [Ittiam](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_metadata_preprocessor.c#L1213-L1220)均将角度偏移施加到对象元数据。声床位置交互仍缺少可核验的转换规则。

[自写向量](../../tests/mpegh_mae.py)覆盖同布局按 ID 选矩阵、共享矩阵的两组立体声切换、三组声床的预卷与流尾增益、普通及分片 MP4 中的 `mha1` 和 `mhm1` 跨帧剪辑。主动模式下，两路同相信号使用相同的 200 Hz 均衡器，经过组增益及编码矩阵后分别为 0 dB 和 +2 dB。单声道输出逐样本对照直接余弦合成、时域卷积及功率增益 $\sqrt{1+10^{0.2}}$。

另对[三个声道组](../../tests/fixtures/mpegh_downmix.py)连续解码 6 个 AU。两组立体声共用一份矩阵，中间的 5.1 声床使用带均衡器的独立矩阵。逐 AU 改变三组增益与静音，组合 6 种控制起点、LC 与 Baseline、预卷开关及主动与被动下混，共 48 例。589,824 个输出值相对独立余弦合成与 FFT 计算的最大绝对差小于 5.62×10⁻⁸，重置后重播逐位相同。

## 声道元素位数

当 `elementLengthPresent=1` 时，每个 SCE、CPE 和 LFE 前有 16 位无符号长度，单位为位。长度从该字段之后算起，覆盖整个元素。算术解码器在边界处仅对预读补零，实际消费的位数必须吻合。整帧对齐位另算。AudioPreRoll、对象元数据和 HOA 扩展仍按字节计长。冷启动时内嵌预卷也遵循相同规则。

各 FD 模式自动按配置选择。C 宿主可查询 `OOA_CAP_MPEGH_FD_ELEMENT_LENGTHS`。参见 [ISO/IEC 23008-9 §5.4](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=19)、[公开的帧语法表 7](https://patents.google.com/patent/US20180027278A1/en)及[边界测试](../../tests/mpegh_lengths.py)。

## 声床与 HOA 联合输出

ABI 1.131 起，C 宿主以 `OOA_MPEGH_FD_BED` 单独查询 `OOA_CAP_MPEGH_FD_HOA`，创建时组合 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_HOA`。Python 使用 `library.can_decode_mpegh_bed_hoa()` 和 `library.mpegh_reader(bed=True, hoa=True)`。该模式要求 LC 节目以一个或多个声道组开始，最后一组是单层 HOA。单独使用 `hoa=True` 或文件工具的 `mpegh-hoa` 仍读取纯声场。

```sh
ooa streams decode mpegh-bed-hoa programme.mp4 bed-and-acn.f32le --coded-stream 1 --timeline movie
ooa streams decode mpegh-bed-hoa segmented.mhas field.f32le --metadata-timing ooa-end
```

文件工具的 `mpegh-bed-hoa` 在每个采样点先按组写入扬声器信号，再写入声场分量。JSON 摘要以 `profile=mpegh_bed_hoa_fd` 标识该文件布局。`channels` 是完整步长，`bed_channels` 是声床宽度，`speakers` 和 `cicp_speakers` 给出前缀顺序。`bed_group_starts` 保留各组从零计的起点，跨组的同名扬声器分别占用一个通道。末尾分量按 `hoa_channel_order=acn` 排列，阶次和归一化见 `hoa_order` 和 `hoa_normalization`。例如两个单声道中置组之间夹着立体声组，再接一阶声场，组起点为 `[0,1,3]`，每个采样点共八路，顺序为 `C,L,R,C,W,Y,Z,X`。

**帧布局。** [ISO/IEC 23008-9 表 16](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=58)给出了混合节目的信号组和核心元素次序，其中含对象组的 [M1 采用对象与 HOA 联合模式](#对象与-hoa-联合输出)。按配置顺序读取唯一的 HOA 扩展，它须先于首个 HOA 传输元素，也可像 [libmpeghe 的写入顺序](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_enc_main.c#L2493-L2564)一样位于声床之前。各声道对的两路须在同一组内。C 与 Python 读取器以及[文件工具](#文件工具按-au-选择)支持[声场交互](#声场交互)。22.2 扩展和编码下混另行验收。

**接收端时钟。** ABI 1.133 起，声床加声场的读取器接收 `receiverDelayCompensation` 的两种取值。[ISO/IEC 23008-9:2023 §5.2.1](https://cdn.standards.iteh.ai/samples/86274/55f423c78385443d90a8dc301a3b86c7/ISO-IEC-23008-9-2023.pdf#page=15)允许该字段取 0 或 1。[Fraunhofer](https://github.com/Fraunhofer-IIS/mmtaudioparser/blob/1529f8c50e79b2249c0fb70018ff1a96b2a86c16/include/mmtaudioparser/mpeghparser.h#L184-L185)将 1 定义为要求解码器保持恒定延迟。[Ittiam](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_init_config.c#L1486-L1493)要求异类信号组使用 1。OOA 交付接收端格式转换前的声道和 ACN 分量，均随当前核心 AU 输出。最终的接收端延迟由宿主播放链决定。

对 2、6、8、10、12 路声床搭配一至三阶声场，分别把 HOA 扩展放在声床前后。30 个配置另加 8 个逐路 SCE 版本。38 对仅改变延迟标志的自写输入，OOA 输出的 1,445,888 个样本值逐位一致。标志为 1 时，[Ittiam 外部接口](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_decode_main.c#L2074-L2096)提供了其中 30 例的 24 位传输 PCM。466,944 个声床值与 OOA 最大绝对差小于 2.20×10⁻⁷。用 [Ittiam 空间层](../../tools/mpegh_hoa_spatial_reference.c)重建 593,920 个 ACN 值，最大差小于 8.34×10⁻⁷。另 8 例超过 16 路核心信号且含声道对或专用低频元素，超出[该版本的配置限制](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_init_config.c#L1541-L1569)，在 OOA 内与逐路 SCE 版本逐位一致。

**通道计数。** 设声床共 B 路、HOA 传输槽 T 路、输出阶次 N。LC 级别限制核心信号数 B+T 和参考布局。每个采样点实际输出 `channels = B + (N+1)²` 路。例如一对立体声加一个三阶向量传输槽只需解码 3 路频谱，PCM 步长为 18。前 B 路与 `cicp_speakers`、`speaker_roles` 一一对应，后续为 ACN/N3D，分量 k 位于 `pcm[i * channels + B + k]`。频域合成、预卷、增益演变和裁剪共用一个 AU 时钟。声床保持原样，空间变换仅作用于 HOA 传输槽。

**宿主选项。** 默认读取一阶固定环境声场。高阶、方向、向量及[末片时钟](#跨-au-元数据时钟)沿用各自的能力查询与创建标志。输出结构至少覆盖 `hoa_normalization`。相同扬声器分属多个声床时，加 `OOA_MPEGH_FD_BED_GROUPS` 并提供至 `bed_group_start_mask` 的结构空间。Python 用 `separate_beds=True` 保留分组，`block.bed_channels` 给出 B。`block.scene()` 按 PCM 次序创建各个声床和一个 HOA 元素。扬声器与各 ACN 分量的信号 ID 互异，场内 ACN 从 0 起算。

**样本对照。** [自写信号](../../tests/mpegh_hoa.py)使用独立的余弦合成与球谐投影。14 个 CICP 声床分别组合一至三阶固定环境声场、有无预卷及一阶的两个扩展位置，共 112 例。另有两例以单个向量槽重构二、三阶声场，跨 AU 接收更新。macOS arm64 上，1,339,392 个声床样本值和 1,969,152 个 ACN 值相对公式的最大绝对差分别小于 3.73×10⁻⁹ 和 7.34×10⁻⁷。按 7 字节分块送入 MHAS，保留的 2,714,328 个值与原始 AU 的对应区间逐位一致。

立体声、5.1、5.1.4 和 7.1.4 以声床扬声器重排结果加上[独立 AllRAD 矩阵](../../tests/fixtures/ear_hoa_reference.hpp)与声场系数的乘积作为参考。413,088 个扬声器样本值的最大绝对差小于 1.30×10⁻⁷。7.1 另用相同渲染器单独解码声场再叠加声床，对照联合渲染的 106,880 个值，最大绝对差小于 4.74×10⁻⁸。

## 对象与 HOA 联合输出

ABI 1.132 起，以单个标志 `OOA_MPEGH_FD_OBJECTS` 查询 `OOA_CAP_MPEGH_FD_HOA`，创建读取器时组合 `OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_HOA`。Python 用 `library.can_decode_mpegh_object_hoa()` 查询，`library.mpegh_reader(objects=True, hoa=True)` 接收同一 LC 节目中的可选声床、一个或多个低延迟对象组和末尾一个单层 HOA 组。C 读取器默认接收点对象和一阶环境声场，扩散、高阶、方向与向量沿用各自的创建标志。

```sh
ooa streams decode mpegh-oam-hoa programme.mhas stems.f32le
ooa streams decode mpegh-oam-hoa movie.mp4 stems.f32le --coded-stream 1 --timeline movie
```

**信号顺序。** 设声床共 B 路，对象共 O 路，HOA 使用 T 路传输槽重构 N 阶声场。LC 级别限制的核心信号数为 B + O + T。每个采样点的输出步长为 `channels = B + O + (N+1)²`。文件摘要的 `profile` 为 `mpegh_oam_hoa_fd`，`bed_channels` 与 `object_count` 分别为 B 和 O。文件交付干声及声场系数，逐帧轨迹由 C 和 Python 接口交付。

| 从零计的 PCM 槽 | 信号身份 |
| --- | --- |
| 0 至 B−1 | 按组排列的扬声器，`cicp_speakers` 与 `speaker_roles` 仅覆盖这些槽。跨组复用同一位置时加 `OOA_MPEGH_FD_BED_GROUPS` 或 `separate_beds=True`。文件摘要以 `bed_group_starts` 列出起点 |
| B 至 B+O−1 | 对象干声。更新的 `signal_index` 为全局槽号。扩散掩码从第一个对象开始计位 |
| B+O 至 channels−1 | ACN 编号从 0 开始的 N3D 分量。第 k 个分量位于 `pcm[i * channels + B + O + k]` |

**时钟和边界。** [ISO/IEC 23008-9 表 3、4](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=18)分别给出扩展配置和帧语法的限制。此读取器要求每个对象组的 OAM 位于该组首个核心元素处。唯一的 HOA 扩展可以位于声床前、对象之间或 HOA 传输组开头。[解码器](../../src/mpegh/cpe.cpp)按配置顺序读取各自的载荷，在同一 1,024 点 AU 上先完成合成与空间重构，再执行裁剪。`receiverDelayCompensation` 两种取值均交付核心时钟上的干声和分量。C 与 Python 读取器以及[文件工具](#文件工具按-au-选择)支持[声场交互](#声场交互)。22.2、编码下混、SAOC 和多个 HOA 组另行验收。

采用[末片时钟](#跨-au-元数据时钟)时，各扩展可在不同 AU 收齐。只有 OAM 支持[省略载荷后复用](#相依帧复用)。HOA 等待续片时沿用上一帧的终态。每组的差分历史在全部载荷通过校验后更新。[多组测试](../../tests/mpegh_hoa.py)中，两组中置声床占用槽 0、1，两个对象组占用槽 2–3 和 4，四个声场分量从槽 5 开始。HOA 和双对象组分别在 AU 2、3 收齐更新。完整裁去 AU 2 后，下一帧仍按新声场增益交付。普通与分片 MP4 的 `mha1` 和 `mhm1` 均覆盖跨帧重播和空编辑。

**M1 对照。** [ISO/IEC 23008-9 表 16、17](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=58)的 M1 指定 CICP 6 声床、双对象和八路 HOA 传输。声床核心次序为 SCE、CPE、LFE、CPE，随后是两个对象 SCE 和八个声场 SCE。[自写频谱](../../tests/fixtures/mpegh_mixed.py)以四个标量向量和四个固定环境槽重构二阶或三阶声场。对象更新指向槽 6、7，声场从槽 8 开始。16 路核心信号分别得到 17 或 24 路 PCM。

在 macOS arm64 上，14 种声床和纯对象前缀分别组合两种阶次、有无预卷与三种扩展排列，另有四例多组固定声场，共 184 例。直接余弦合成与独立投影对照 7,483,392 个样本值，最大绝对差小于 1.32×10⁻⁸。移除 HOA 后，2,809,856 个声床及对象样本值和 800 条对象更新保持一致。立体声、5.1、5.1.4 与 7.1.4 的扬声器输出另按声床重排、对象移动增益与 [AllRAD 矩阵](../../tests/fixtures/ear_hoa_reference.hpp)逐点计算，215,040 个值最大绝对差小于 3.37×10⁻⁸。这些对照覆盖自写信号，官方一致性码流仍待验证。

**M1 核心时钟。** 将无 MAE 的四份双 AU 原流交给 [Ittiam libmpegh f7ff0ac](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_decode_main.c#L2074-L2103)。二阶与三阶各测 HOA 扩展在声床之前或对象之后。外部渲染接口输出交互前的 24 位传输 PCM，每路 2,048 点。声床及对象的 65,536 个值与 OOA 最大绝对差小于 2.20×10⁻⁷。其余八路连同自写的逐帧载荷经 [Ittiam 空间层](../../tools/mpegh_hoa_spatial_reference.c)重建后，102,400 个 ACN 值与 OOA 最大差小于 8.34×10⁻⁷。两级均从第一个采样点对齐。

**交互互通。** 为这四份原流各加入四种默认开关组合。Ittiam 仅将[声道组的路数](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_init_config.c#L1380-L1417)计入 [MAE 处理时的通道数](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_decode_main.c#L2098-L2107)。启用对象或声场的 12 例均因[成员 ID 达到或超过 6](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_decode_main.c#L1034-L1065)而报错。仅启用声床的 4 例各输出 1,552 帧，逐字节等于同一解码器未携带场景时的扬声器输出。整机交互渲染仍需独立验收。

## 固定环境声场

`mpegh-hoa` 接收一个类型 3 的信号组。传输槽由单路或成对的频域元素提供，接在包含完整 HOA 帧的扩展 7 之后。可在最前面带一个 AudioPreRoll。输出 `profile=mpegh_hoa_fd`，`hoa_order` 为实际阶次，`hoa_normalization=n3d`。第 n 阶含 (n+1)² 个 ACN 分量，按采样点交错存储，前四路为 W、Y、Z、X，扬声器列表为空。

| 阶次 | 固定传输槽与输出分量 | 最低 LC 级别 | 绝对增益指数下限 |
| --- | ---: | ---: | ---: |
| 1 | 4 | 1 | −3 |
| 2 | 9 | 2 | −4 |
| 3 | 16 | 3 | −5 |

级别同时限制[核心解码的信号数](https://cdn.standards.iteh.ai/samples/69561/ec70834608554951a3f0a93c53e419bb/ISO-IEC-23008-3-2015-Amd-3-2017.pdf#page=10)和参考布局。上表适用于固定环境分配。

纯固定模式的[解码器](../../src/mpegh/hoa.hpp)限定单层、`HoaOrder=MinAmbHoaOrder`，所有传输槽固定分配给环境分量。屏幕相对位置、近场补偿、相位去相关、子带预测和参数子带均关闭。独立 AU 传送绝对增益历史。相依 AU 可沿用历史或重新发送。配置见 [ISO/IEC 23008-3 修订表 188](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=9)，级别限制见 [ISO/IEC 23008-9 §5.34.2.14–16](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=52)。

1. 还原各槽增益。输出分量数为 L，偏置 B = ⌈log₂(1.5 L)⌉。最大指数取 E，绝对历史用 ⌈log₂(E+B+1)⌉ 位传送，减 B 得 p。一元码前导零数为 0、1、z≥2 时，变化量 d 分别为 0、−1、z−1。末态 p′=p−d。实现接收 p 和 p′ 在 [−B,E] 内、d 在 [−1,6] 内的组合。平滑帧的第 i 点乘以 2⁻ᵖ × (0.75+0.25 cos(πi/1023))⁻ᵈ。例外位为 1 时整帧乘以 2 的 −p′ 次方。参见[增益编码](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_spatial_encoder.c#L66-L105)和[逆增益](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_inverse_dyn_correction.c#L104-L132)。
2. 一阶将四个槽依次投影到正四面体的顶点。第一路在正上方，后三路的仰角正弦为 −1/3，方位为 0°、+120°、−120°，向左为正。每路单位方向 (x,y,z) 对应列向量 (1,√3y,√3z,√3x)，各路乘以对应列后相加。归一化见 [ETSI TS 103 589 表 4](https://www.etsi.org/deliver/etsi_ts/103500_103599/103589/01.01.01_60/ts_103589v010101p.pdf#page=11)，可与[编码端逆矩阵](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_rom.c#L1163-L1169)核对。
3. 二、三阶按传输顺序使用 9 或 16 个 [Fliege–Maier 球面节点](https://www.personal.soton.ac.uk/jf1w07/nodes/nodes.html)。方向从[参考编码变换](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_rom.c#L1170-L1284)的逆矩阵第一阶行求得，再与原始节点核对。每个方向计算 N3D 实球谐，按 ACN = ℓ(ℓ+1)+m 排列，负 m 取正弦，正 m 取余弦，省去 Condon–Shortley 相位。每个输出分量是该行与各槽信号的内积。[实球谐递推](../../src/hoa_basis.hpp)与 AllRAD 共用，球面积分权重只用于后续扬声器解码。
4. 在完整 1,024 点上处理增益和声场，再按原 AU 时钟裁剪。声场变换自身增加 0 个采样点延迟。Python 的 `block.scene()` 用全部分量创建一个 HOA 元素。扬声器渲染消费重构后的系数。整帧裁去时保留频谱和增益历史。

[自写信号测试](../../tests/mpegh_hoa.py)以各槽不同的频谱逐样本对照[独立递推](../../tests/fixtures/mpegh_hoa_higher.py)，覆盖单路和成对元素、元素数转义、逐元素长度、增益变化、预卷、整帧裁剪、电影编辑、扬声器及双耳输出。四阶及以上编码及完整第三方解码器互通仍待验证。

## 方向与环境混合声场

ABI 1.83 起可选用[本地 900 点方向表](../../third_party/mpegh-hoa/README.md)。开启后仍使用 `ooa streams decode mpegh-hoa`。输入为单层，输出阶次 N 取 1–3，最低环境阶次 M 取 0 至 N−1。[向量模式](#标量量化向量)还接受 M=−1，此时所有槽均可重新分配。输出有 L=(N+1)² 个分量。LC 1 最高二阶，LC 2–4 最高三阶，另按等级核对实际传输信号数和参考布局。支持下述[全带空间预测](#全带空间预测)，子带预测和参数子带须关闭。

固定环境槽数 A=(M+1)²，传输槽数 T 满足 A<T≤L。末 A 槽投影到最低 A 个 ACN 分量，M=0 时只加到 W。前 T−A 槽逐帧指定[类型](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_common_values.h#L60-L63)，所有槽按上节的 L 还原增益。频谱重叠与增益历史始终跟随传输槽。

| 类型 | 本帧对声场的贡献 |
| --- | --- |
| 0 方向 | 读取 10 位方向索引，以该方向的 N3D 实球谐值投影到全部 L 个分量。该槽还可作为空间预测的信号源 |
| 1 向量 | 按帧内插值后的[标量量化向量](#标量量化向量)加到各 ACN |
| 2 额外环境分量 | 将还原增益后的信号直接加到指定 ACN，详见[可变环境分配](#可变环境分配) |
| 3 空槽 | 继续解码频谱和增益，清除该槽的方向及分量绑定，本帧贡献为零 |

例如二阶、M=0、T=2 时，第一路可传方向或向量信号，第二路叠加到 W，每个输出采样点仍有九个分量。

索引 1–900 按文件顺序选择 XYZ 方向。同槽相邻两帧均为方向且索引均有效时，第 i 个样本取新列权重 sin²(πi/2048)，其余为旧列权重，两列都作用于本帧同一槽。仅一端为 0 时整帧沿用有效列，连续两帧为 0 时该槽的直接投影为零。由环境或空槽转为方向时，整帧使用新列。冷启动与重置清空历史，预卷和全部裁去的 AU 仍推进历史。独立 AU 刷新增益，保留连续播放的方向过渡。

### 全带空间预测

ABI 1.91 起，以零标志查询 `OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION`。创建读取器时沿用 `OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER | OOA_MPEGH_FD_HOA_DIRECTIONS`。存在向量槽或 M=−1 时另加 `OOA_MPEGH_FD_HOA_VECTORS`。方向槽同时提供直接投影和预测所用的干声。预测目标使用输出阶次 N 的[虚拟扬声器](#固定环境声场)，一至三阶依次为 4、9、16 个，与固定环境阶次 M 无关。

**位流。** [配置](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_config.c#L244-L273)中，每个目标的源数 K 和增益位宽 b 分别取 2 位、4 位码值加一。K 在 LC 1、2、3–4 的上限分别为 2、3、4，见 [ISO/IEC 23008-9:2023 表 11](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=53)。帧内有 S 个方向槽时，S>0 才在所有向量数据之后读一位 `PSPredictionActive`。值为 1 时按 [§5.19.7](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=37)列出的字段及[单层语法](https://patents.google.com/patent/US11373661B2/en)读出预测数据。

1. `KindOfCodedPredIds=0` 时按节点顺序读 L 位掩码。值为 1 时先读列表长度码，再逐个读从零起算的节点号，每个占 ⌈log₂ L⌉ 位。一至三阶长度码分别占 0、0、2 位，长度为码值加一。节点重复、越界或数据截断返回 `OOA_CORRUPT`。
2. 按目标节点号升序，每个目标读 K 个 `PredDirSigIds`，各占 ⌈log₂(S+1)⌉ 位。1 至 S 依次选择本帧按传输顺序排列的第几个方向槽，包括方向索引为 0 的槽，跳过向量、环境和空槽。0 为空项，可出现在 K 项中的任意位置。大于 S 返回 `OOA_CORRUPT`。序号在读取时换算为实际传输槽，同一传输槽在序号、项位置或目标列出顺序变化后仍是同一个源。
3. 所有源号读完后，按同序给每个非零源号读一个 b 位 `PredGains` 码 q，即第 g 个增益属于按目标升序、再按项序数到的第 g 个非零源号，增益个数等于非零项数。q 按 b 位二进制补码读取，1≤b≤16 时全部码值有效，−2^(b−1)≤q<2^(b−1)。线性增益为 (q+½)×2^(1−b)，以零为中心对称，最大为 1−2^(−b)，最小为 −(1−2^(−b))。例如 b=4 时码 0000 为 1/16，码 1111（q=−1）为 −1/16，码 1000（q=−8）为 −15/16。参见[方向槽映射](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L369-L430)及[反量化](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_dir_based_pre_dom_sound_syn.c#L387-L420)。

**证据边界。** [公开示例的式 22、23](https://patents.google.com/patent/US12277948B2/en)含负增益和夹在有效源之间的零项。固定版解码器按无符号码读取增益，它与[编码器](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_frame.c#L521-L542)都只在源号数组的前 G 项中处理非零项的增益，G 为整个数组的非零项数。增益码的符号和空项的读法见下面两段。

**预测增益码的符号。** [EP 3 648 102 B1](https://patentimages.storage.googleapis.com/c1/79/eb/6d003487875aac/EP3648102B1.pdf#page=7) 第 [0040]–[0047] 段以 B<sub>SC</sub>=8 为例，量化预测因子矩阵含 40、15 和 −13，按 p<sub>F</sub>=(p<sub>Q,F</sub>+½)×2^(1−B<sub>SC</sub>) 反量化为 0.3164、0.1211 和 −0.0977。第 [0052]–[0053] 段把 `PredDirSigIds` 称为无符号整数数组，把 `QuantPredGains` 称为整数数组，每项占 B<sub>SC</sub> 位。量化值因此带符号，B<sub>SC</sub> 位可表示 −2^(B<sub>SC</sub>−1) 至 2^(B<sub>SC</sub>−1)−1。

该文未写明位表示。OOA 按二进制补码读取，这一选择由 OOA 定义，ISO/IEC 23008-3 原文在这里无法核对。依据有两点。固定版 libmpeghe 把量化因子存为[有符号 32 位整数](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_struct.h#L137)，[按位宽写出低位](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_bitbuffer.c#L100-L130)，负值即成补码。符号加幅度会让 +0 与 −0 两个码都对应 +½ 级，补码则使 2^b 个码对应 2^b 个不同的对称量化级。固定版 libmpegh [按无符号数读取](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L420-L431)，最高位为 1 的码在那里得到 1+2^(−b) 至 2−2^(−b) 的增益，比补码读法大 2。两种读法对最高位为 0 的码一致，固定版 libmpeghe 也从未启用预测。

[自写素材](../../tests/fixtures/mpegh_spatial_prediction.py)有三组。`extremes` 为三阶、b=16、每目标 4 个源，AU 0 的节点 15 依次取 q=32767、−32768、−1、0，AU 1 的 16 个节点共 64 个码，前 63 个以 1040 为步长从 −32768 走到 31712，末项为 32767。AU 2 把 AU 0 的每个 q 换成 −q−1，与 AU 1 的全网格预测交叉淡化。`cancelled` 为一阶、无环境组、方向号为 0 的单槽、b=1、每目标 2 个源。同一源取码 0 和 1，即 +½ 和 −½，预测列逐项抵消，AU 0 和 AU 4 的输出为精确零。中间几帧让节点 0 取两次 q=−1、节点 3 取两次 q=0。`summed` 为二阶、b=5、每目标 3 个源、3 个方向槽加固定 W。节点 0 同时取最大码、最小码和 −1，节点 4 取正负混合的三项，节点 8 三项都取最小码。AU 1 全部反号，预测在 w=½ 处过零。AU 2 为独立帧并用列表方式换成节点 6，AU 3 回到 AU 0。

扬声器 PCM 有两条路径。原生测试把 OOA 的场景帧交给本库渲染器，二阶与三阶分别输出到 2.0、5.1、7.1.4 和 5.1.4、7.1.4，并与 EAR AllRAD 矩阵乘公式结果逐点比较，最大差小于 2×10⁻⁶。`cancelled` 的静音帧在 7.1.4 上各路全为零。对照脚本另用固定版 libmpegh 的 HOA 渲染器把各组 ACN 输出到 CICP 19。下表为 Linux x86-64 Release 的最大绝对差。

| 对照 | `extremes` ACN / CICP 19 | `cancelled` ACN / CICP 19 | `summed` ACN / CICP 19 |
| --- | ---: | ---: | ---: |
| OOA 与补码公式 | 2.78×10⁻⁷ / 5.22×10⁻⁸ | 3.18×10⁻⁹ / 3.73×10⁻⁹ | 2.69×10⁻⁷ / 7.08×10⁻⁸ |
| 固定版参考与无符号公式 | 6.28×10⁻⁷ / 1.79×10⁻⁷ | 6.18×10⁻⁸ / 2.98×10⁻⁸ | 2.81×10⁻⁷ / 7.45×10⁻⁸ |
| OOA 与固定版参考 | 1.569 / 0.457 | 0.311 / 0.0824 | 0.256 / 0.103 |
| OOA 与按补码读取的参考 | 2.98×10⁻⁷ / 5.96×10⁻⁸ | 1.12×10⁻⁸ / 5.59×10⁻⁹ | 5.22×10⁻⁸ / 2.24×10⁻⁸ |

各组分别有 49,152、20,480 和 36,864 个 ACN 值。最后一行的参考只在读取增益后做符号扩展，其余代码不变，该修改仅用于本地对照。它在 `multiple`、`handoff`、`maximum` 上与 OOA 的差值同固定版一致，`cancelled` 的两个静音帧在 OOA 和该参考中都为精确零。差异全部来自增益码的读法。补码读法仍需另一独立解码器或编码器输出确认。

**源号空项与传输槽身份。** 增益个数取全部非零项的个数，第 g 个增益给第 g 个非零项。这一读法由 OOA 定义：公开示例在有效源之间放有零项，ISO/IEC 23008-3 原文在这里无法核对。固定版 libmpegh 的读取与合成对此不一致。读取端只给前 G 项中的非零项读增益，并按项位置存放。合成端把第 g 个增益交给第 g 个非零项，且每个目标遇到第一个零项就停止求和。因此只要零项后面还有非零项，读取的增益位数就少于非零项数，后续位也随之错位。

[自写素材](../../tests/fixtures/mpegh_spatial_prediction.py)中的 `regrouped` 是三阶、每目标 3 个源、4 个可变槽加固定 W，共 5 个 AU。传输槽 1 先为空槽，夹在三个方向槽之间，所以序号会跳过它。AU 0 的目标 2 取 [0, 3, 0]，目标 11 取 [2, 0, 1]。AU 1 用列表方式倒序列出同样两个目标，项位置和增益次序随之改变，预测端点不变。AU 2 在槽 1 加入新方向，槽 2、3 的序号由 2、3 变为 3、4。AU 3 删去槽 0，序号回到 1 至 3。AU 4 的目标 2 仍在列表中，三项全为零，在本帧淡出。`reused` 先让作为源的槽 0 转为额外环境分量或空槽，三帧后再由新方向复用。环境或空槽使旧预测立即结束，新方向的预测从零淡入。

| 对照 | `regrouped`，81,920 值 | `reused` 环境/空槽，各 46,080 值 |
| --- | ---: | ---: |
| OOA 与独立公式 | 1.54×10⁻⁷ | 1.34×10⁻⁷ |
| OOA 与固定版参考 | 0.1233 | 0.0578 |
| OOA 与只修改上述两处的参考 | 8.94×10⁻⁸ | AU 0–3 为 2.24×10⁻⁸，AU 4 为 0.0536 |

修改后的参考按非零项逐个读增益，合成时跳过零项而不是停止，其余代码不变。它与 OOA 在原有三组无空项素材上的差值同固定版一致。`reused` 的 AU 4 差异不来自预测：曾承载方向的槽在环境或空槽之后重新成为方向时，参考把新方向的直接投影从零按 w 淡入，OOA 按[方向槽规则](#方向与环境混合声场)整帧使用新列。从参考输出中扣除这部分后，残差为 2.75×10⁻⁸。从未承载过方向的槽 1 在 `regrouped` 的 AU 2 进入时，两者一致。

**合成。** [解码器](../../src/mpegh/hoa.hpp)按实际传输槽保存预测列。每列是该槽各目标的 N3D 列乘相应增益再求和。令 w=sin²(πi/2048)，0≤i<1024。第 i 点的预测贡献为本帧还原增益后的槽信号乘以 (1−w)×旧列+w×新列，再对槽求和。缺少预测的帧使用零目标列。方向转向量时旧预测仍在该槽淡出，转环境或空槽时立即结束。独立 AU 保留旧列，重置后旧列为零。冷启动预卷和整帧裁剪都推进历史。

对[额外环境分量](#可变环境分配)，延续时该 ACN 的预测贡献为零。进入时若本帧有预测目标，预测贡献再乘 1−w。退出时若上帧有预测目标，预测贡献再乘 w。其余分量保持原值。最后把预测叠加到直接投影、环境和向量输出上。参见[槽重分配](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_ch_reassignment.c#L84-L104)和[预测合成](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_dir_based_pre_dom_sound_syn.c#L432-L600)。

**逐分量对照。** macOS arm64 Release 上，[对照脚本](../../tools/verify_mpegh_hoa_prediction.py)使用六组[自写素材](../../tests/fixtures/mpegh_spatial_prediction.py)。OOA 从 FD 码流解码，固定版 libmpegh 空间层读取同一组 HOAConfig、HOAFrame 位和由直接余弦合成的传输 PCM。独立公式按预先指定的槽、节点及增益合成各分量。23 个 AU 的 262,144 个 ACN/N3D 值中，OOA 与公式最大绝对差小于 1.88×10⁻⁷。多目标、环境交接、交接时暂停预测和 64 项满载四组合计 17 个 AU、206,848 个值，OOA 与原版参考最大差小于 8.95×10⁻⁸。

**方向转纯向量。** 余下两组各有三个 AU。AU 0 发送方向 1 和预测，AU 1 仅有向量和固定环境声，省略预测字段。AU 2 恢复方向 900，分别关闭预测（`switched`）或启用新目标（`resumed`）。OOA 按无方向槽即无新预测处理，旧目标在 AU 1 淡出，AU 2 的新目标从零淡入，见[原生 FD 测试](../../tests/mpegh_spatial_prediction.py)。

固定版 libmpegh [复用帧结构](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_decoder.c#L158-L192)，[仅在有方向槽时读取预测标志](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L370-L377)。AU 1 沿用 AU 0 的标志、节点 7、传输槽 1 和增益码 3。旧目标的淡出与同一目标的淡入叠加，向量信号在整帧保持 7/16 的预测增益。该目标在 AU 2 的方向信号上淡出。两组中，OOA 与原版参考最大差均约 0.024212。驱动仅在每帧读取前清零 `ps_prediction_active` 后，两组最大差分别为 1.86×10⁻⁸ 和 1.68×10⁻⁸。

下表列出 `switched` 的实测最大绝对差。每组 27,648 个 ACN/N3D 值均由同一 libmpegh HOA 渲染器输出到 CICP 19，共 36,864 个扬声器采样值。这项比较测量预测历史对下游 PCM 的影响，范围限于上述空间层输入。

| 对照 | ACN/N3D | 12 路扬声器 PCM |
| --- | ---: | ---: |
| OOA 与独立公式 | 7.16×10⁻⁸ | 1.77×10⁻⁸ |
| OOA 与原版参考 | 0.024212 | 0.008692 |
| OOA 与清零标志的参考 | 1.86×10⁻⁸ | 1.12×10⁻⁸ |
| 原版参考与沿用旧预测的公式 | 8.06×10⁻⁸ | 2.24×10⁻⁸ |

AU、帧内采样点和 ACN 均从零计。以 OOA 与清零标志参考之间最大差的两倍（3.73×10⁻⁸）为阈值，OOA 与原版参考首次超出阈值的位置是 AU 1 的采样点 1、ACN 4，绝对差 3.91×10⁻⁸。以测试容差 10⁻⁶ 计，首次超出在同一分量的采样点 5，最大差出现在 AU 2 的采样点 62。将两次参考输出之差与公式给出的旧目标额外贡献逐点比较，最大残差为 7.35×10⁻⁸。该结果解释了这组输入的差异。省略字段的标准语义仍需独立依据确认。

**复验。** 使用 Python 3.9 以上版本及 NumPy、CMake、Git、C/C++ 编译器和启用[方向节点](../../third_party/mpegh-hoa/README.md#方向节点)的 libooa。准备 [libmpegh 固定提交](https://github.com/ittiam-systems/libmpegh/tree/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8)的干净检出。脚本校验节点表和参考源码，在独立目录构建静态库及[对照驱动](../../tools/mpegh_hoa_spatial_reference.c)，比较超出预期时以非零状态退出。macOS 上将库路径替换为 `build/libooa.dylib`。

```sh
python3 -B tools/verify_mpegh_hoa_prediction.py --library build/libooa.so \
  --nodes /path/to/900.txt --libmpegh /path/to/libmpegh --build /tmp/ooa-hoa-reference \
  --json /tmp/ooa-hoa-reference/report.json
```

### 可变环境分配

ABI 1.86 的 `OOA_CAP_MPEGH_FD_HOA_VARIABLE` 允许常规 SDK 在 D>0 时解码固定环境、额外环境分量和空槽。C 宿主使用 `OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER`。遇到类型 0 方向槽时，需要提供本地节点表的构建和[方向模式的第三个标志](../HOST_API.md#mpeg-h-的-c-接口)，否则该 AU 返回 `OOA_UNSUPPORTED`。M<N 且 D=0 时须开启方向或向量模式。Python 的 `hoa=True` 和文件工具的 `mpegh-hoa` 按构建能力选择。

令 D=`DiffOrder`。[ISO/IEC 23008-9:2023 §5.18.9](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=35) 给出 D<N−M。D=0 时额外槽可传方向、向量或空槽。D=N−M 超出当前支持范围，超过此值则为配置错误。[配置计算](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_config.c#L199-L220)得到可分配数 K=(M+D+1)²−A。类型 2 的索引 q 占 ⌈log₂ K⌉ 位，满足 0≤q<K，目标 ACN=A+q。

| N | M | D | 额外 ACN | 索引位数 |
| ---: | ---: | ---: | --- | ---: |
| 1–3 | −1 | 1 | 0 | 0 |
| 2、3 | −1 | 2 | 0–3 | 2 |
| 3 | −1 | 3 | 0–8 | 4 |
| 2、3 | 0 | 1 | 1–3 | 2 |
| 3 | 0 | 2 | 1–8 | 3 |
| 3 | 1 | 1 | 4–8 | 3 |

- `hoaIndependencyFlag=1` 时先传两位状态，再传 q。0 表示延续，1 表示进入，2 表示退出。状态 3 与越界索引返回 `OOA_CORRUPT`。同一帧内多个环境槽指向同一 ACN 时返回 `OOA_UNSUPPORTED`。参见 [§5.19.4](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=36)。
- [相依分配](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L159-L206)传一位过渡标志。0 沿用上一帧同槽的 ACN，缺少该绑定时返回 `OOA_CORRUPT`。1 在前态为延续或进入时标记该 ACN 退出，在前态为退出、方向或空槽时读取新 q 并进入。绝对刷新可以和相依频谱同时出现。
- [环境合成](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_amb_syn.c#L98-L122)在进入、延续和退出帧均按原增益路由完整 1,024 点。[方向合成前](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L690-L716)先分离环境槽。该槽从方向改为环境时，旧方向的贡献随即结束。

[自写素材](../../tests/fixtures/mpegh_hoa_dynamic.py)用独立谱线区分各传输槽。[逐分量验证](../../tests/mpegh_directions.py)用直接余弦合成和逐帧指定的投影列对照二、三阶原始 AU，23 个主 AU 共 312,320 个浮点值，最大绝对差小于 1.32×10⁻⁸。另覆盖预卷、整帧裁剪、MHAS 导出及错误后的重置。

**独立参考的范围。** 将 HOA 配置、逐帧元数据和直接合成的传输 PCM 交给 [libmpegh 的空间解码层](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L663-L721)。四组阶次组合的保持、退出、重新分配及方向切换序列共 22 个 AU，303,104 个浮点值的最大绝对差小于 2.99×10⁻⁸。以下两种序列另计。

- 初始空槽首次以相依标志 1 接收环境分量时，OOA 依据[编码器的进入规则](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_amb_comp_mod.c#L224-L255)读取新索引。参考层以全零帧状态启动时将该标志读作退出，报告无效索引。
- 同一槽隔一帧重新成为方向时，OOA 依[编码端的同槽匹配](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_dir_based_pre_dom_sound_syn.c#L245-L317)整帧使用新方向。[参考解码层](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_dir_based_pre_dom_sound_syn.c#L238-L297)在部分序列对新方向施加额外的 sin² 窗，最大绝对差约 0.10029。单独计入该窗后差值小于 4×10⁻⁸。完整码流互通仍待验证。

### 标量量化向量

ABI 1.87 起，以零标志查询 `OOA_CAP_MPEGH_FD_HOA_VECTORS`。创建读取器时使用 `OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER | OOA_MPEGH_FD_HOA_VECTORS`。常规 SDK 可直接解码向量。含方向槽的节目另加 `OOA_MPEGH_FD_HOA_DIRECTIONS`。两个标志可独立选择。Python 的 `hoa=True` 和 `ooa streams decode mpegh-hoa` 自动启用可用模式。配置中最低阶码为 0 表示 [M=−1](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_encoder.c#L392-L410)，A=0，首个分量为 ACN 0。

**帧语法。** 类型 1 槽中，`NbitsQ=4` 选择[码本量化](#码本量化向量)，`NbitsQ=5`（四位 `0101`）选择直传权重，6–15 选择 [Huffman 标量向量](#huffman-标量向量)。相依 HOA 帧可用 `00` 复用前一帧同槽的向量头，当前帧仍需传对应分量的数据。绝对帧的高两位须有一位为 1。全部传输槽的增益字段结束后，按向量槽出现次序读取权重，再读方向预测标志（如有）。参见 [ISO/IEC 23008-9:2023 §5.19](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=36)和[编码端字段顺序](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_frame.c#L267-L325)。

直传时每个有效分量读取 8 位无符号码 q。权重为 (N+1)×(q−128)/128，按 ACN 递增排列。例如二阶声场的 0、128、192 对应 −3、0、1.5。对每个采样点，用各槽还原增益后的信号乘以该槽的插值权重，再将各项与环境和方向信号相加。见[公开的标量语法](https://data.epo.org/publication-server/rest/v1.2/publication-dates/2024-05-22/patents/EP3926626NWB1/document.pdf#page=24)、[编码端缩放](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_decomposition.c#L445-L459)和[解码端逆量化](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L503-L528)。

| `CodedVVecLength` | 传送范围 |
| ---: | --- |
| 0 | 全部 L 个分量 |
| 1 | 从 ACN A 开始。省略状态为延续的额外环境分量。新向量还省略正进入环境的分量。省略处向量权重为 0 |
| 2 | 从 ACN A 到 L−1，包含与额外环境槽重叠的分量 |

模式 1 的绝对帧在 `NbitsQ` 前用一位 `NewChannelTypeOne` 指示新向量。相依帧依据前一帧同槽类型判断。[环境接管分量](https://patentimages.storage.googleapis.com/1d/07/d1/04331044a65f89/US9959880.pdf#page=24)时，第 i 点将该分量的向量贡献乘以 cos²(πi/2048)，下帧从零开始。退出环境时乘以 sin²(πi/2048)。该窗只作用于对应分量的向量贡献，额外环境槽仍按原增益直接相加。见[参考合成](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_vector_based_predom_sound_syn.c#L175-L231)。

**向量插值。** 同槽连续两帧均为向量时，旧、新权重各乘以 1−w 和 w。配置的三位时长码依次对应 0、64、128、256、384、512、768、1,024 点。时长为 H，i 从 0 起。i≥H 时 w=1，i<H 时方法 0 取 i/(H−1)，方法 1 取 sin²(πi/(2H))。首次进入、由环境或空槽切入时直接使用新向量。绝对头刷新保留前一向量，预卷和整帧裁剪仍更新插值起点。参见[时长表](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_rom.c#L47-L51)和[插值公式](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_common_functions.c#L86-L125)。

**验证范围。** [自写码流](../../tests/fixtures/mpegh_hoa_vectors.py)覆盖三种向量长度、八种时长、两种曲线、绝对与复用帧头。[逐分量测试](../../tests/mpegh_vectors.py)另覆盖全部 256 个码值、16 路等步长写回、重置、裁剪、预卷和错误诊断。[混合测试](../../tests/mpegh_directions.py)将方向与向量放在不同槽。以直接余弦合成的传输 PCM、HOA 配置和逐帧元数据输入固定版本的 libmpegh 空间层，23 段共 89 个 AU、857,088 个值，OOA 与参考层最大绝对差小于 5.97×10⁻⁸。该比较限于空间层。

另测向量、环境、向量三个相邻槽同时进入的情况。OOA 按各槽的[新向量标志](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L219-L263)省略权重。[参考层](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L582-L598)按向量序号读取以槽号保存的标志，原次序下报告位数不足。同步交换参考输入的第二、三槽及其增益与 PCM 后，18,432 个 ACN 值的最大绝对差小于 5.59×10⁻⁹。原次序的独立公式误差小于 3.72×10⁻⁹。

方向槽之后的直传向量槽另有差异。固定版参考按向量序号[写入 8 位码](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L597)，空间层按槽号[读取](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L516)。另一次对照保持二阶 `HOA_FDP_DIRECTIONS` 的传输信号，交换 AU 3、4 的方向槽和向量槽。OOA 与[独立公式](../../tests/fixtures/mpegh_hoa_vectors.py)的 ACN 最大绝对差小于 2.87×10⁻⁸，与参考空间层相差约 0.55。将公式中次槽的码全部改为 0（权重 −3）后，公式与参考空间层的差小于 8.02×10⁻⁸。

### Huffman 标量向量

ABI 1.89 起，带[本地 Huffman 码表](../../third_party/mpegh-hoa/README.md#标量向量-huffman-码表)的构建以零标志查询 `OOA_CAP_MPEGH_FD_HOA_HUFFMAN`。创建时沿用向量模式的三个标志。Python 的 `hoa=True` 和 CLI 的 `mpegh-hoa` 按码流选取量化方式。码表默认关闭，此时遇到该量化方式返回 `OOA_UNSUPPORTED`。含方向信号的码流另需方向表。

令 b=`NbitsQ`，取值 6–15。绝对 HOA 帧在 b 后读取一位 `CbFlag`，`PFlag` 取 0。相依帧传新向量头时先读 `PFlag` 再读 `CbFlag`，各一位。复用头同时沿用 b 和两个标志。每种 b 对应[五张表](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_frame.c#L179-L199)。

| 条件 | 表号 |
| --- | --- |
| `CbFlag=1` | 按实际 ACN 0–3、4–8、9–15 分别取 1、2、3 |
| `CbFlag=0` 且 `PFlag=1` | 4 |
| `CbFlag=0` 且 `PFlag=0` | 5 |

[逐位解码](../../src/mpegh/hoa.hpp)得到幅度类别 c。c=0 时整数 r=0。其余类别先取一位符号（1 正、0 负），再取 c−1 位低位，绝对值为 2^(c−1) 加低位数。绝对权重为 (N+1)×r/2^(b−1)。开启预测时，将该值加到上一 AU 同槽、同 ACN 的向量目标上，上一槽类型为方向、空槽或环境时基值取零。直传权重与其他精度的 Huffman 权重都可作为预测基值。省略分量按零权重推进。向量插值和环境交接在预测重构后执行。参见[公开重构公式](https://patentimages.storage.googleapis.com/91/e3/54/c68890ad83b0d2/US10770087.pdf#page=46)、[参考帧语法](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L600-L655)和[逆量化](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L529-L562)。

[自写序列](../../tests/fixtures/mpegh_hoa_vectors.py)直接从原件读取符号与码字，覆盖 50 张表的 525 个码字。[测试](../../tests/mpegh_vectors.py)用四个向量槽改变位宽、切换绝对和差分编码并复用预测头。三阶声场共 60 个 AU、983,040 个值，逐 ACN 对照直接公式的最大绝对差小于 5.85×10⁻⁸，和固定版 libmpegh 空间层的差小于 1.20×10⁻⁷。两条路径使用相同码表。

另测两个向量槽之间插入一个空槽。OOA 按实际槽号保存符号与预测历史。固定版参考的[符号写入](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L628-L646)按向量序号，[重构读取](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L532-L560)按槽号。该序列 49,152 个值的最大差约 0.0036621。同步交换参考侧空槽与第二个向量的槽位、增益和干声后，最大差小于 2.99×10⁻⁸。原顺序对独立公式的最大差小于 1.22×10⁻⁸。

### 码本量化向量

ABI 1.90 起，以零标志查询 `OOA_CAP_MPEGH_FD_HOA_CODEBOOK`。此能力依赖[本地向量码本](../../third_party/mpegh-hoa/README.md#向量码本)。创建读取器时沿用[标量向量](#标量量化向量)的三个标志。码本 0 另需方向节点和 `OOA_MPEGH_FD_HOA_DIRECTIONS`。缺少需要的表时返回 `OOA_UNSUPPORTED`。

**向量头与载荷。** `NbitsQ=4` 后读 3 位 `CodebkIdx`，再以配置中 `NumVVecVqElementsBits` 指定的 0–7 位读取项数减一。位数为零时恰有一项。相依帧的 `00` 复用同槽的码本号和项数。各槽依次传输该帧的载荷。多项向量先读 8 位权重行号。每项依次读取从零起算的索引和 1 位符号，1 为正。见[一致性规则 §§5.18.9、5.19.3、5.19.6](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=36)、[编码端帧头](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_frame.c#L289-L326)及[载荷顺序](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_frame.c#L97-L156)。

| 码本 | 位宽 | 索引 i | 从索引生成向量的方法 |
| ---: | ---: | --- | --- |
| 0 | 10 | 0–899 | 选取[方向节点](#方向与环境混合声场)第 i+1 项，计算其 N3D 系数 |
| 1、2 | 6 | 0–33 | 取[扬声器方向](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_dec_init.c#L309-L342)，计算 N3D 系数 |
| 3 | 6 | 0–63 | [水平圆周](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_dec_init.c#L354-L388)上仰角 0°、方位角 (i+0.745)×360°/64 的 N3D 系数 |
| 7 | ceil(log₂ L) | 0–L−1 | 当前阶次的 L×L 虚拟扬声器矩阵第 i 行，L=(N+1)² |

**[重构](../../src/mpegh/hoa.hpp)。** 单项幅度为 1。多项依次取同一权重行的 8 个幅度，从第 9 项起重复该行的最后一对。先对每项施加符号和幅度，再求各 ACN 的和。多项码本 2 保留原幅度，其他多项向量按完整 L 维欧氏范数归一至 N+1，最后按 `CodedVVecLength` 清零省略的分量。保留码本号 4–6、越界索引或需要归一化却抵消至数值零的向量返回 `OOA_CORRUPT`。后续[插值](#标量量化向量)使用完整精度。下一帧用 Huffman 差分时，从此向量取分量 x，预测基值为 `s × floor(x/s + 0.5)`，其中 s=(N+1)/16384。参见[参考解码端的幅度合成与预测量化](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L371-L502)。

**逐项对照。** [自写流测试](../../tests/mpegh_codebook.py)的 `--sweep` 遍历一至三阶五种码本的全部单项索引，另在三阶逐码本遍历 256 个权重行和 2–128 项向量。4,405 个 AU 共 51,979,264 个 ACN 值与[直接余弦和及笛卡尔谐波公式](../../tests/fixtures/mpegh_hoa_codebook.py)最大绝对差小于 3.14×10⁻⁸。

**独立空间层。** 固定版 libmpegh 读取相同配置和元数据，输入逐槽直接余弦合成的干声。OOA 读取完整的原始 AU。遍历全部单项索引和码本 2 三阶的全部权重行，3,381 个 AU 共 35,202,048 个 ACN 值的最大绝对差小于 1.01×10⁻⁷。另测三种向量长度下的符号翻转、多项与向量头复用，450 个 AU 共 5,191,680 个值的最大差小于 5.97×10⁻⁸。两端使用同源权重表，比较限于空间层。

**多槽差异。** 二阶双向量使用码本 3，两个索引依次为 0、32。OOA 分槽读取，9,216 个值与公式的最大差小于 7.88×10⁻⁹。参考端为各槽[写入同一索引数组](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_frame.c#L503-L518)，随后[按项读取](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_spatial_decoder.c#L381-L435)。其输出与 OOA 最大差约 0.10433。只把首槽索引改为 32 后，参考端输出逐样本完全相同，两端最大差降至 1.02×10⁻⁸。

### 同槽方向与向量切换

ABI 1.88 起，同时启用 `OOA_MPEGH_FD_HOA_DIRECTIONS` 和 `OOA_MPEGH_FD_HOA_VECTORS` 时，相邻 AU 可在同一传输槽切换类型 0 和 1。两个端点都乘以当前帧该槽还原增益后的信号。旧列取上一 AU 的目标列，插值沿当前 AU 原始的 1,024 点时钟推进。

| 上帧 → 本帧 | 旧列系数 | 新列系数 |
| --- | --- | --- |
| 方向 → 向量 | 1−w | [向量插值权重](#标量量化向量) w |
| 向量 → 方向 | cos²(πi/2048) | sin²(πi/2048) |

例如向量窗为 256 点线性时，第 127 点从方向切入向量的新列系数约 0.49804，反向切换约 0.03748。方向索引 0 在跨类型切换中对应零列。向量长度码 1 的环境接管窗只乘向量部分，方向仍投影到全部 ACN。方向切入向量时须传完整量化头。切换前后的空槽、重置、内嵌预卷和整帧裁剪沿用各自的历史规则。

**合成依据。** [一致性规则 §5.19](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=36)给出槽类型和向量头约束。OOA 的跨类型窗依据固定编码器的[同槽判定](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_decomposition.c#L97-L121)、[方向合成](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_dir_based_pre_dom_sound_syn.c#L188-L280)和[向量合成](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_hoa_vector_based_predom_sound_syn.c#L89-L150)。[自写序列](../../tests/mpegh_directions.py)将方向 900、向量、方向 1、另一向量依次放入同一槽。八种时长和两种曲线共 64 个 AU，589,824 个 ACN 值与逐项公式最大绝对差小于 7.52×10⁻⁹。给编码端的两个合成函数提供同槽索引、独立方向列和直接余弦合成的干声，最大绝对差小于 9.84×10⁻⁹。

**参考差异。** 固定版 libmpegh 在方向数或向量数降到零后，仍可能命中[旧方向编号](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_dir_based_pre_dom_sound_syn.c#L179-L209)或[旧向量槽号](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_hoa_vector_based_predom_sound_syn.c#L97-L121)。上述序列中，参考空间层对旧列沿用旧类型的窗，最大绝对差约 0.078375。按两种窗的差值分解该项后，余差小于 2.24×10⁻⁸。两种窗同为 1,024 点余弦时，该序列直接对照也在此范围内。首帧为向量再转方向时，参考层还可能直接使用满幅新方向。跨类型切换的依据限于所列合成函数和可复算公式。

## 声道组和扬声器顺序

ABI 1.70 的 `OOA_CAP_MPEGH_FD_BED` 对应单个声道组。C 宿主以 `OOA_MPEGH_FD_BED` 创建，Python 使用 `bed=True`，文件工具按配置选择。默认 C 和 Python 读取器沿用 CICP 2 单个立体声对。声道组可由多个单声道元素（SCE）、声道对（CPE）和专用低频元素（LFE）构成。

| 布局 | 交付顺序 |
| --- | --- |
| CICP 1、2、3、4 | 依次为 C、L R、L R C、L R C BC |
| CICP 5、6、7 | L R C Ls Rs。6 在 C 后插入 LFE。7 在 6 的末尾附加 Lw Rw |
| CICP 9、10 | L R BC 或 L R Ls Rs |
| CICP 11、12 | 在 6 后分别附加 BC 或 Lb Rb |
| CICP 13（22.2） | Lw Rw C LFE2 Lb Rb L R BC LFE3 Lss Rss Tfl Tfr Tfc TC Tbl Tbr Tsl Tsr Tbc Bfc Bfl Bfr |
| CICP 14、16 | 在 6 后附加 Tfl Tfr。16 另附加 Tbl Tbr |
| CICP 17、18 | 在 6 后附加 Tfl Tfr Tfc Tbl Tbr TC。18 在 Ls Rs 后插入 Lb Rb |
| CICP 19 | L R C LFE Lb Rb Lss Rss Tfl Tfr Tbl Tbr |
| 显式列表（类型 1） | 逐路保留扬声器索引，`cicp_layout=0`。例如[自写 9.1.6](../../tests/fixtures/mpegh_explicit.py)的索引依次为 0、1、2、3、8、9、13、14、15、16、17、18、20、21、23、24 |
| [灵活布局（类型 2）](#灵活声床) | 原样输出时按展开顺序交付精确匹配的 CICP 扬声器索引。选取编码矩阵时按源角度展开，输出目标布局 |

LC 或 Baseline Level 4 的 CICP 13 可以交付 24 路原始声道，或按码流提供的[编码矩阵](#声床下混矩阵)输出较小布局。直接输出时，C 宿主先用 `OOA_CAP_MPEGH_FD_BED` 和 `OOA_MPEGH_FD_BED_22_2` 查询能力，再将该标志与 `OOA_MPEGH_FD_BED` 组合创建读取器。该组合适用于单个普通声道组。选择对象、MAE、HOA 或下混矩阵时使用各自的标志。工具和 Python 自动为普通声床启用已协商的 24 路输出。

CICP 13 的两路低频依次标为 LFE2、LFE3。其 CICP 索引 26、36 对应 `OOA_LFE` 和 `OOA_LFE2`。同方向的两个全频声道使用索引 27、28，分别是 Bfl、Bfr。Bfc 使用索引 29。通道排列取自 `cicp_speakers`，不能只依据角度合并。见 [C11 逐路 PCM 验证](../../tests/mpegh_host.c)。

ABI 1.113 起，`OOA_CAP_MPEGH_FD_BED` 的 `OOA_MPEGH_FD_BED_22_2_INDEXED` 子查询覆盖与 CICP 13 等价的完整索引集合。类型 1 可逐路排列这 24 个索引。类型 2 还可使用索引镜像，例如索引 36 带镜像展开为 36、26，索引 28 带镜像展开为 28、27。镜像保留频段。两类输入均按展开顺序交付，各索引恰好一次。`cicp_layout=0` 表示显式布局。纯角度无法标明这组索引。

布局顺序和方向依据 [CICP 布局与扬声器表](https://github.com/Fraunhofer-IIS/mpeghdec/wiki/MPEG-H-decoder-target-layouts)。其余显式列表支持索引 0–5、8–10、13–25、30、31、41、42，原样输出默认要求各路的 OOA 角色互异。例如 20 和 30 均表示左后上方，方位角分别为 135° 和 110°。使用 `cicp_speakers` 区分确切位置。LC 与 Baseline 声床在 Level 1–4 的参考布局上限按[表 1](https://www.set.org.br/ijbe/ed7/artigo3.pdf#page=3)分别取 5、9、16、24 路。

[配置解析](../../src/mpegh/stream.cpp)保留每个元素的类型和移位。按编码顺序从未占用位置中分配信号。声道对的第二路可跳过 `shiftChannel1 + 1` 个空位。每路独立维护频谱和重叠历史，全部元素和帧尾对齐位通过检查后一起合成。专用 LFE 仅用长窗，直接从全局增益开始，省略核心类型和 TNS 存在位。低频扬声器还可由 SCE 提供，见 [ISO/IEC 23008-9:2023](https://www.iso.org/standard/86274.html) 表 16、17 的 C6、C100 和[参考语法](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFDK/src/FDK_tools_rom.cpp#L1118-L1137)。当前要求专用 LFE 落在低频位置、CPE 的两路均为全频。其他编码工具和未列出的配置扩展需关闭。

文件工具保留 CICP 2 的 `mpegh_stereo_fd` 名称，其余声道组报告 `mpegh_bed_fd`。`speakers` 与 `cicp_speakers` 的顺序均与 PCM 一致。[Python 场景接口](../PYTHON.md#mpeg-h-lc-主节目)可按扬声器角色重排到输出布局。

### 多组声道的原样输出

ABI 1.129 起，用 `OOA_MPEGH_FD_BED_GROUPS` 单独查询 `OOA_CAP_MPEGH_FD_BED` 或 `OOA_CAP_MPEGH_FD_OBJECTS`。创建读取器时沿用声床或对象模式。按 [Signals3d() 表 14](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=5)，每个声道组可继承参考布局或声明自己的布局。[信号编号](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asc.cpp#L882-L946)依次覆盖每组展开后的扬声器，再接各对象组。多个声道组按显式序列交付，`cicp_layout=0`，用 `cicp_speakers` 和 `speaker_roles` 识别各路。声床路数为 `channels − object_count`。

原样输出默认要求同一节目中所有扬声器角色互异。[矩阵下混](#多个声道组的下混)按组寻址，允许不同组内的扬声器重合。声道对的两个槽必须在同一组，专用低频元素须落在低频位置。例如[自写的 5.1 声床](../../tests/fixtures/mpegh_oam.py)由 C/LFE、Rs/Ls、L/R 三组组成。前两组分别按索引和角度展开，末组继承立体声参考布局。两组点对象接在槽 6–7 和 8。MAE 可以在[前置对与双对象之间切换](../../tests/mpegh_mae.py)，各组即使静音也保留声道和对象历史。

**验证。** 对立体声、5.1、7.1、5.1.4、7.1.4 五种输出分别编排 2–6 个声道组及两组低延迟对象，变换分组次序、预卷及声道元素长度，共 68 例。裸 AU、每 5 字节分块的 MHAS 和文件工具逐字节相同。1,482,752 个干声样本值与独立余弦合成的最大绝对差小于 3.73×10⁻⁹。1,064,960 个扬声器样本值相对[对象插值公式](../../tests/mpegh_oam_render.py)的最大绝对差小于 1.27×10⁻⁸，相对 [Fraunhofer mpeghdec 4448b69](https://github.com/Fraunhofer-IIS/mpeghdec/tree/4448b69738da2fa5f2f2f2b0ce29eea32509e046) 的最大绝对差小于 6.24×10⁻⁵，参考解码器未报告错误掩盖。[文件测试](../../tests/mpegh_oam.py)另核对普通和分片 MP4 两种轨道的跨 AU 剪辑。

### 保留各声床的分组边界

若多个声道组含有相同扬声器，创建读取器时将 `OOA_MPEGH_FD_BED_GROUPS` 加到 `OOA_MPEGH_FD_BED` 或 `OOA_MPEGH_FD_OBJECTS`。Python 对应 `separate_beds=True`。每组内部的扬声器角色须互异。原有 MAE、对象扩散和 22.2 选项按各自的组合规则使用。[编码矩阵](#多个声道组的下混)输出一个目标声床，与保留原始分组选项互斥。

C 宿主需要提供覆盖 `ooa_mpegh_block.bed_group_start_mask` 的输出容量。启用分组时，位 i 为 1 表示声床槽 i 是对应组的首路。首组从槽 0 开始，最后一组在首个对象或 PCM 末尾之前结束。单组掩码为 1，纯对象或省略选项时为 0。旧版结构的尾部填充可能覆盖该字段，调用方须先查询能力并选择该模式。详见 [C 宿主测试](../../tests/mpegh_host.c)。

[ISO/IEC 23008-9:2023 表 16](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=58)中的 C102、C103 分别使用如下[自写频谱](../../tests/fixtures/mpegh_bed.py)。各组独立保留信号、合成尾部及 MAE 增益。

| 配置 | 第一组 | 第二组 | CICP 扬声器索引 | 起点掩码 |
| --- | --- | --- | --- | --- |
| C102 | 5.1，六个 SCE | 立体声 CPE | 0、1、2、3、4、5、0、1 | `0x41` |
| C103 | 立体声 CPE | 立体声 CPE | 0、1、0、1 | `0x05` |

**对照。** C102、C103 与包含多个对象组、分组扩散、场景切换或 28 组单声道的节目共 67 例，计入重置后重播的 1,785,856 个原始信号样本值与余弦合成及组增益公式的最大绝对差小于 5.96×10⁻⁹。参考解码器只交付混合后的扬声器输出。C102、C103 分别组合 LC 或 Baseline 以及预卷开关，按各自参考布局输出 65,536 个值。[Fraunhofer mpeghdec 4448b69](https://github.com/Fraunhofer-IIS/mpeghdec/tree/4448b69738da2fa5f2f2f2b0ce29eea32509e046)与同位置线性叠加的最大绝对差约 0.00861，与[主动功率修正](#主动下混)的独立计算相差小于 6.02×10⁻⁵。

要在 libooa 中执行这组主动下混，音源需另带编码矩阵。第一组用同布局单位矩阵，第二组只向同侧 L/R 各送 0 dB。对相同频谱显式选择目标 CICP 6 或 2，主动模式与独立 STFT 计算的最大绝对差小于 1.47×10⁻⁸，被动模式与直接逐样本相加的最大绝对差小于 1.38×10⁻⁸。

### 灵活声床

[类型 2 布局](mpegh.md#配置与信号组)可混用 CICP 扬声器索引和角度描述，见 [ISO/IEC 23008-9:2023 §5.2.4–6](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=16)。[FD 解码器](../../src/mpegh/fd.cpp)按下列规则展开声床。

- 索引沿用类型 1 的支持范围。角度按 1° 或 5° 精度解码，方位正值向左，仰角正值向上。镜像标志在当前声道之后添加方位相反、仰角相同、低频属性相同的一路。例如 (−110°, 35°) 加镜像按 31、30 展开。
- 原样交付默认要求各路 OOA 角色互异。启用[分组边界](#保留各声床的分组边界)时按组检查。全频声道的方位与仰角须同时匹配[扬声器表](https://github.com/Fraunhofer-IIS/mpeghdec/wiki/MPEG-H-decoder-target-layouts#loudspeaker-geometry-table)中的标称值。LFE1 使用显式索引 3。角度偏离标称值、以角度描述 LFE 或角色冲突时返回 `OOA_UNSUPPORTED`。屏幕专用索引保留在检查器。
- 选择[编码矩阵](#声床下混矩阵)时，矩阵按展开后的源顺序使用实际角度和低频属性，允许非标角度、以角度描述的 LFE 和同一角色下的不同方向。同一组内每个源扬声器只占一路。例如 20、30 可以各自用不同的增益送往同一目标。此时 `cicp_layout`、`cicp_speakers` 和 `block.scene()` 均描述目标声床。
- 仅含一个声道组的节目要求参考布局和独立组布局展开后位置及顺序相同。原样交付时按参考布局报告 `cicp_layout`。含对象且只有一个声道组的节目按声床自身布局报告，前 B 路为展开后的声床，对象从槽 B 开始。类型 2 原样交付的布局编号为 0。声床位置在配置时确定，[MAE 位置偏移](#对象位置和下混条件)仍限动态对象。

## 声床下混矩阵

配置扩展 1（`downmixConfig()`）按 CICP 目标布局携带矩阵。`mpegh-fd --downmix-layout` 选择码流中对应的 `downmixId`，输出按目标扬声器顺序交错的 PCM。省略选项时，读取器检查扩展结构并[原样交付声床](#多组声道的原样输出)。以下命令分别选择立体声和 5.1，输入须带对应目标。

```sh
ooa streams decode mpegh-fd bed.mhas stereo.f32le --downmix-layout 2 --downmix-eq --active-downmix
ooa streams decode mpegh-fd bed.mp4 surround.f32le --coded-stream 1 --downmix-layout 6 --timeline movie
```

- 输入为[单个声道组](#声道组和扬声器顺序)或[多个声道组](#多个声道组的下混)，各组可用预设、显式列表或灵活布局。LC 或 Baseline Level 4 的 CICP 13（22.2）及其完整显式索引排列可用作矩阵输入。紧凑模板要求声道组声明对应的 CICP 预设。目标支持 CICP 1–7、9–12、14、16–19，目标声道数须少于全部源声道数，均计入 LFE。输入与输出分别按各自的扬声器表展开。例如 CICP 19 到 12 的输入 Lb、Rb 在第 5、6 路，输出 Lb、Rb 在第 7、8 路。
- 默认接收被动矩阵（`downmixConfigType=2`、`passiveDownmixFlag=1`、`immersiveDownmixFlag=0`）和平坦的[输入均衡器](#输入均衡器)响应。`--active-downmix` 另允许[主动下混](#主动下混)。两种模式中，频率相关的输入峰段均须指定 `--downmix-eq`。
- 矩阵每行对应一路源 PCM，每列对应一路目标 PCM。以均衡后的输入为 $x_i$，被动输出为 $y_j[n]=\sum_i x_i[n] g_{ij}$，静音项的 $g_{ij}=0$，其余取 $10^{(d_{ij}+s_i)/20}$。$d_{ij}$ 为矩阵增益，$s_i$ 为输入均衡器的整体增益，两者均以 dB 为单位。未分配均衡器时 $s_i=0$。整体增益仅在矩阵中计入。
- [紧凑矩阵](../../src/mpegh/downmix.cpp)先把同一仰角、方位互为镜像的左右扬声器组成一项，正中和未配对的扬声器各占一项。镜像对以左侧为首，增益展开后恢复 PCM 槽序。`mixLFEOnlyToLFE=1` 时省略 LFE 与全频之间的路径，LFE 到 LFE 的存在位单独读取。

### 多个声道组的下混

ABI 1.127 起，使用 `OOA_CAP_MPEGH_FD_BED_DOWNMIX` 和单个查询标志 `OOA_MPEGH_FD_GROUP_DOWNMIX` 检查能力。创建读取器时沿用 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX` 及 `downmix_layout`。Python 使用 `library.mpegh_reader(bed=True, downmix_layout=2)`。文件工具使用 `mpegh-fd --downmix-layout 2`。[主动下混](#主动下混)与[频率相关均衡器](#输入均衡器)分别按原选项开启。

**组与矩阵。** 同一主流内各组均须为声道组。每组可沿用参考布局或单独指定布局。每个声道对的两个槽位须在同一组内。按 [DownmixMatrixSet 的信号组编号](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L841-L872)为所选目标的[每个声道组](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder_lib.cpp#L443-L471)确定唯一一份矩阵。组号从 0 开始，取自 `Signals3d()` 中的顺序。允许多个组共用一份矩阵。

**通道次序。** [各组用自己的扬声器位置解释矩阵及均衡器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L620-L704)。例如 CICP 12 与 14 两组共用一个到 5.1 的紧凑矩阵，按各自模板，前者的后方对进入环绕，后者的前上方对进入前置。不同组内相同方向的信号各占一行。文件摘要中的输入扬声器、矩阵行及均衡响应均按组号及组内逻辑声道顺序排列，矩阵声明顺序可变。各组共用同一组目标声道和能量历史。主动模式先累加所有输入路径的功率与复数频谱，再对每个目标的每个频带计算一次能量修正。

**完整解码链对照。** macOS arm64 Release 上，用[自写压缩信号](../../tests/fixtures/mpegh_downmix.py)分别驱动 libooa 与原版 [Fraunhofer mpeghdec 4448b69](https://github.com/Fraunhofer-IIS/mpeghdec/tree/4448b69738da2fa5f2f2f2b0ce29eea32509e046)。7.1.4 与立体声两组共同输出到 CICP 2、6、12、16，组合矩阵次序、均衡和预卷，共 64 例。另有四例在两个立体声组之间加入带均衡的 5.1 组，两例由 CICP 12、14 两组共用紧凑模板位串。参考解码器各帧均按时输出，无错误掩盖。libooa 的裸 AU、分块 MHAS 和文件工具输出逐字节相同。

| 模式 | 配置数 | 输出样本值数 | 相对直接余弦合成与独立 FFT 的最大绝对差 | 相对参考解码器的最大绝对差 |
| --- | ---: | ---: | ---: | ---: |
| 被动 | 35 | 872,448 | < 2.99×10⁻⁸ | < 6.88×10⁻⁵ |
| 主动 | 35 | 872,448 | < 1.84×10⁻⁸ | < 1.016×10⁻⁴ |

[文件测试](../../tests/mpegh_downmix.py)还核对 `mha1` 与 `mhm1` 的普通、分片 MP4 跨帧剪辑。[宿主测试](../../tests/mpegh_host.py)核对重置、裁剪、预卷和延迟交付。多组模式限完整编码矩阵，可叠加[MAE 选择](#场景交互与编码矩阵)。对象混合节目和规则下混另行验收。

### 输入均衡器

`equalizerPresent=1` 时，读取 [EqualizerConfig()](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=43) 中的峰值滤波器、整体增益和逐输入槽的选择。左右声道即使共用紧凑矩阵的一项，也能分别指定均衡器。多个输入可复用同一定义。按[编码端](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_dmx_matrix_enc.c#L521-L559)和[解码端](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L198-L285)的字段顺序，整体增益只施加一次。峰段精度级 $p=0,1,2,3$ 分别对应 1、0.5、0.25、0.1 dB。整体增益取 $p'=\min(p+1,3)$，码宽为 $b=4+\mathrm{eqExtendedRange}+p'$，码值 $k$ 表示 $(k-2^{b-1})$ 个步长。

按照 [libmpegh 的峰值响应](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_dmx_mtx.c#L454-L480)，在中心频率和 Q 相同的条件下，两个等幅反号的分贝增益在每个频率上的幅度响应互为倒数。OOA 对每个选中的定义跳过 0 dB 峰段，并按频率、Q 原码和有符号增益步数精确配对。全部抵消后仅保留整体增益。其余峰段由 `--downmix-eq` 启用[分带下混](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_formatConverter.cpp#L561-L616)。

给定频率 $f$、峰段中心 $f_c$、品质因数 $Q$ 和增益 $g$ dB，令 $A=(f^2-f_c^2)^2$，$B=f^2f_c^2/Q^2$。单段幅度为

$$
H(f)=\left(\frac{A+10^{|g|/10}B}{A+B}\right)^{\operatorname{sgn}(g)/2}.
$$

每路依次乘上选中各段的幅度。48 kHz 下将 257 个非负频率点分成 58 带。前 33 个点各占一带，末带包含奈奎斯特频点。区间 $[a,b)$ 的代表频率为 $24000(a+b-1)/(2\times257)$ Hz。带界由参考实现的窄峰脉冲响应独立测得。实际需要滤波时，CLI 另报告 `downmix_eq_bands`，每行对应一路源信号的 58 个线性幅度，平坦行均为 1。`downmix_matrix` 保留原来的输入行、输出列与整体增益。

**窗口与时钟**

- 每次前进 256 点，取相邻两段 PCM 作 512 点实数变换。分析和合成都乘 $w[n]=\sin(\pi(n+1/2)/512)$，逆变换缩放 $1/512$，被动下混在重叠相加后按矩阵混合，平坦行只延迟相同的步长。被动矩阵全部为平坦响应时直接混合并即时交付。
- 每个 AU 含 1,024 点。最后 256 点需要下一帧的首个窗口。读取器先预读一帧，再按原始 AU 交付，结束时用最后一帧的 IMDCT 重叠尾部补全末窗。冷入口的内嵌预卷也经过均衡器。连续播放遇到相同配置保留历史。跳转若要逐样本复现原输出，需从更早的入口恢复完整的前一窗口。
- 首尾裁剪在滤波之后执行。整帧裁掉仍推进历史。提示音跟随对应的主帧，电影剪辑和重复区间只引用已交付的有效样本。C 宿主在结束时[取出最后一帧](../HOST_API.md#mpeg-h-被动下混均衡)。

[端到端测试](../../tests/mpegh_downmix.py)用独立时域卷积核对长短窗、预卷、重复配置、末帧、MHAS 与普通和分片 MP4 的剪辑。将两条流的前两个 AU 固定、只修改第三个 AU，首次变化落在样本 1,792。常量响应的四种精度保持原来输出。

[回归](../../tests/mpegh_downmix.py)从六路不同的余弦中恢复各路有效增益。另以 libmpeghe `603275b` 的均衡配置写入函数生成四种精度的配置，给 5.1 到立体声的被动矩阵配置三个均衡器。每种精度分别测试六路同时输入和逐路激励，共 28 例，每例 6,144 帧。相对直接余弦合成与增益公式，OOA 的最大绝对差小于 2.74×10⁻⁸，mpeghdec `4448b69` 小于 6.51×10⁻⁵。该组整体增益为 −10.2 至 +2.2 dB。

**高增益边界**。OOA 沿用 [libmpegh 的浮点计算](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_dmx_mtx.c#L973-L1005)。单独测试扩展范围 +15.75 dB 时，线性增益约为 6.130558。mpeghdec 的[定点表示](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/include/FDK_formatConverter_intern.h#L124-L137)在接近 4 处[饱和](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_formatConverter.cpp#L599-L604)，此时两者输出不同。

### 主动下混

ABI 1.124 起，以 `OOA_CAP_MPEGH_FD_BED_DOWNMIX` 和单个标志 `OOA_MPEGH_FD_ACTIVE_DOWNMIX` 查询能力。创建读取器时使用 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX | OOA_MPEGH_FD_ACTIVE_DOWNMIX`，并填写目标布局。Python 对应 `library.can_decode_mpegh_active_downmix()` 和 `library.mpegh_reader(bed=True, downmix_layout=2, active_downmix=True)`。频率相关的输入均衡器还需 `OOA_MPEGH_FD_DOWNMIX_EQ` 或 `downmix_eq=True`。

- `downmixConfigType=1` 按 [Fraunhofer 的缺省值](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asc.cpp#L301-L321)采用主动下混。`downmixConfigType=2` 要求 `immersiveDownmixFlag=0`，以 `passiveDownmixFlag=0` 选择主动下混。LC 的 [phaseAlignStrength](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=54) 须为零。主动模式按[自适应均衡强度 7](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L799-L810)处理。
- 文件工具仅在实际执行主动矩阵时报告 `active_downmix=true`。`--active-downmix` 保留码流指定的被动模式。未启用主动模式却选中主动矩阵、非零相位对齐和沉浸式下混均返回不支持。

[频带能量控制](../../src/mpegh/downmix.cpp)与输入均衡共用 512 点正弦窗和 58 个频带。对每个目标声道 $j$，设第 $i$ 路的输入频谱为 $X_i[k]$，输入峰段幅度为 $H_i[k]$。每步先计算路径频谱 $P_{ij}[k]=g_{ij}H_i[k]X_i[k]$ 以及混合频谱 $Y_j[k]=\sum_i P_{ij}[k]$。对频带 $b$ 分别计算目标能量和实际能量。

$$
T_{jb}=\sum_{k\in b}\sum_i |P_{ij}[k]|^2,\qquad
R_{jb}=\sum_{k\in b}|Y_j[k]|^2.
$$

两者从零开始独立平滑，$\bar E_t=0.9565\bar E_{t-1}+0.0435E_t$。将该带内的 $Y_j[k]$ 乘以下列实数增益，再逆变换、加窗和重叠相加。

$$
a_{jb}=\operatorname{clip}\left(\sqrt{\frac{\bar T_{jb}}{10^{-35}+\bar R_{jb}}},10^{-10/20},10^{8/20}\right).
$$

计算次序及限幅取自 libmpegh 的[主动下混函数](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_process.c#L127-L258)和[常量](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_format_conv_defines.h#L38-L59)。例如两路相同信号等增益叠加时，能量比为 1/2，修正增益约 −3.01 dB。[逐样本测试](../../tests/mpegh_downmix.py)还核对部分反相抵消时的 +8 dB 上限和十二路同相时的 −10 dB 下限。

**时钟**。主动模式始终需要后续 256 点。读取器在下一个外层 AU 到来后交付前一个 AU，保持原始起点和帧数。结束时用核心合成的重叠尾部补全末窗，宿主调用 `mpegh_finish` 直至 `OOA_END`。冷启动时参与解码的内嵌预卷、整帧裁剪和连续播放中的独立 AU 均推进能量历史。重置会清空历史。跳转要逐样本复现连续输出，须从同一冷入口开始计算。输入均衡与主动下混只产生一次预读。

**独立对照**。55 组自写信号含 36 组 5.1 到立体声、22.2 到 16 个目标布局，以及三组带高频峰段的立体声到单声道长短窗切换。CLI 的 MHAS 与 C 接口的裸 AU 共 699,392 个输出值逐字节相同。直接余弦合成后用独立 FFT 按上式计算，最大绝对差小于 3.92×10⁻⁸。另把相同的合成输入和逐频点路径系数送入 [libmpegh 的格式转换器](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_process.c#L641-L761)，补偿 256 点后，最大绝对差小于 1.20×10⁻⁷。该项外部对照限于格式转换层。多组输入另有[完整解码链对照](#多个声道组的下混)。

### 紧凑模板

`useCompactTemplate=1` 时，稀疏游程码描述路径存在位与模板的异或值。模板只预测路径，实际增益仍逐项解码。信号组须[指定或继承 CICP 布局](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L664-L688)。显式列表和灵活布局即使具有同样的扬声器顺序，也只能使用无模板的矩阵。

CICP 7、12 和 14 到 6 的三种模板中，共有的前置对、中置、LFE 和环绕对各自对应同名输出。源布局末尾额外一对的预测路径见下表。开启 LFE 隔离时，LFE 到 LFE 的单独存在位直接生效。

| 源布局 | 额外一对 | 预测目标 |
| --- | --- | --- |
| CICP 7 | Lw、Rw | 前置对和环绕对 |
| CICP 12 | Lb、Rb | 环绕对 |
| CICP 14 | Tfl、Tfr | 前置对 |

CICP 13 的 [24 路输入顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFDK/src/FDK_cicp2geometry.cpp#L292-L295)压缩为 15 项。其中第 4、10 路（从 1 起算）为 LFE2 和 LFE3，索引 26、36。两路分别与最末的下层左右声道（索引 27、28）同向，方位为 ±45°，仰角为 −15°。低频与全频分别配对。码流可给两个低频输入设置不同增益，开启低频隔离时只允许它们通往目标 LFE。

| CICP 13 的模板目标 | 预测路径举例 |
| --- | --- |
| 2 | 每个紧凑输入均指向前置对。开启低频隔离时省略低频输入 |
| 6 | 宽侧对、侧方对均指向前置对和环绕对。下层中置指向中置，下层左右指向前置对 |
| 7 | 宽侧对指向目标宽侧对 |
| 12 | 后方对和后中置指向目标后方对 |
| 14 | 上层除后上中置外均指向前上对，后上中置指向环绕对 |

八种模板可与 [Fraunhofer 的模板](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L107-L154)及 [libmpegh 的布局数据](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_format_conv_rom.c#L331-L375)核对。[游程还原和异或顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L572-L623)沿用 Fraunhofer 的语法。其他模板返回不支持。

### 矩阵语法与输出

语法字段次序与两份开源解码器一致，参见 [libmpegh 的扩展解析](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_init_config.c#L717-L832)、[矩阵解码](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_dmx_mtx.c#L583-L1038)，以及 Fraunhofer 的 [downmixConfig()](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asc.cpp#L301-L326)、[DecodeDownmixMatrix()](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L479-L757)。游程码和增益的读法有两处差异。

- 稀疏矩阵的零游程码中，Fraunhofer 以 0 计头部、以 1 结束（[DecodeFlatCompactMatrix](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L351-L376)），与两者的增益码一致。libmpegh 在[此处](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_dmx_mtx.c#L292-L323)以 1 计头部。OOA 采用 Fraunhofer 的读法。
- 直接增益取 `maxGain − index / 2^precisionLevel` dB，低于最小值时静音。OOA 与 [libmpegh](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_dmx_mtx.c#L113-L147) 使用相同的计算方式。Fraunhofer 4448b69 的[直接码分支](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L378-L404)把整数 dB 写入带 23 位小数的字段，[线性换算](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_dmxMatrixParser.cpp#L734-L754)时衰减和显式静音都可能变成接近 0 dB 的增益。

执行矩阵时，按 [ISO/IEC 23008-9 §5.29.2](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=41) 检查集合内所有 `downmixId`，取值为 1–126 且互异。目标布局和[可选的 MAE 下混 ID](#场景交互与编码矩阵)须匹配唯一条目。缺少扩展、目标缺失或重复、规则下混（`downmixType=0`）、任一声道组缺少矩阵或被分配到多份矩阵时返回不支持。解析配置时检查信号组编号和声明的矩阵位范围。选择目标后再解码对应矩阵，实际用位数与 `DownmixMatrixLenBits` 不符时返回损坏。矩阵适用于纯声床节目。

文件工具的输出摘要中，`downmix_id` 标识所选目标，`downmix_source_speakers` 列出矩阵行对应的源扬声器索引。源角度没有对应索引时，该项为 `null`，摘要同时给出等长的 `downmix_source_positions`。其中角度项含 `azimuth`、`elevation`（度）和 `lfe`（布尔值），已有索引的项为 `null`。`cicp_speakers` 列出各列对应的目标扬声器索引，`downmix_matrix` 给出含输入均衡器整体增益的固定线性系数。`profile` 保持 `mpegh_bed_fd`，`channels`、`cicp_layout`、`speakers` 描述输出。

宿主可通过 [C ABI 1.108](../HOST_API.md) 的 `OOA_MPEGH_FD_BED_DOWNMIX` 或 Python 的 `library.mpegh_reader(bed=True, downmix_layout=2)` 选择目标。矩阵明细由文件工具报告。Python 的 `block.scene()` 将目标方向绑定为 `DirectSpeakers`。同名输出按角色直送，例如 CICP 19 的后方对在侧方对之前，7.1.4 渲染器按侧方、后方顺序交付。

### 矩阵与 PCM 对照

**直接码与交互增益。** 将 5.1 的 6 路信号送到立体声，每条路径依次使用 +2 至 −16 dB 的全部直接码及静音码，步长 1、0.5 和 0.25 dB。共 132 份矩阵。[libmpegh f7ff0ac](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_dmx_mtx.c#L583-L1038) 逐份消费准确位数，1,584 个线性增益相对指定值最大绝对差小于 4.71×10⁻⁸。第一帧由[预设 7](../../tests/fixtures/mpegh_mae.py)对中置、低频和环绕施加 −3.5 dB，第二帧由宿主静音前置对并将其余四路改为 +4 dB。以直接余弦合成和上述组增益乘以 libmpegh 解析的矩阵，540,672 个输出值与 libooa 的最大绝对差小于 4.58×10⁻⁸。相同增益改用 Rice 码后，libooa 的 PCM 逐位相同。此处外部解码器仅用于矩阵解析。

[单组回归](../../tests/mpegh_downmix.py)将 CICP 3 的中置送往立体声，左路固定 0 dB，右路独立编码。在 −6 至 0 dB、步长 1 dB 的配置中，右路直接码从 `110` 改为 `111`，增益从 0.501187 降到精确零。两种状态下 OOA 的直接码与 Rice 码输出各自逐样本相同。Fraunhofer 4448b69 对两种直接码均输出与左路相同的 PCM，Rice 码则分别得到 0.501177 和零。差异发生在已连接单元内的显式增益，未连接的单元仍保持静音。

[自动测试](../../tests/mpegh_downmix.py)使用[自写配置](../../tests/fixtures/mpegh_downmix.py)和余弦声床。5.1 到立体声覆盖 −3 dB 折叠、交叉馈送、+2 dB、四分之一 dB 步长和 LFE 路由。7.1.4 可在同一码流中选单声道或 7.1，后者从 PCM 反求的 12×8 项增益与目标逐项相差小于 10⁻⁴。普通及分片 MP4 的 `mhm1`、`mha1` 另覆盖 5.1 到立体声和 7.1 到 5.1 的逐帧裁剪、AudioPreRoll、跨帧剪辑、空编辑及片段重复。

灵活布局测试在 1°、5° 两种精度下分别核对先右后左的镜像对、方位相反而仰角不同的两路独立信号和角度 LFE。[宿主渲染回归](../../tests/mpegh_host.py)将 14 路声床混到 CICP 19。前置对从 ±31° 映射到 ±30°，后上方 ±110° 的信号衰减 6 dB 后与 ±135° 的信号相加。两帧共 24,576 个 7.1.4 输出值逐样本对照直接余弦合成与手算路由。

[22.2 下混测试](../../tests/mpegh_downmix.py)依次单独激励 24 路输入。每路发送一个非零频谱系数，下一帧用零频谱单独检查合成尾窗。五种模板逐样本核对全部输出，另用两帧相依信号检查低频隔离的开关。[宿主测试](../../tests/mpegh_host.py)分别给 LFE2、LFE3 施加 −3、−6 dB，同时将同方向的下层左右声道以单位增益送往前置对。

另独立调用 Fraunhofer 4448b69 的矩阵解码器复核 22.2 输入。五种模板各测两种低频隔离状态与三种稀疏度，共 30 份配置。关闭模板时，16 种目标分别开启和关闭隔离，另得 32 份配置。共 9,744 项定点增益相对指定值最大绝对差小于 3.06×10⁻⁵。OOA 的 831,488 个 PCM 样本值相对直接余弦合成后按指定增益混合的结果最大绝对差小于 1.47×10⁻⁷。

其余输入用两份参考实现的矩阵解码函数逐项核对。16 种预设中有 114 种源声道数大于目标声道数的有序组合，每种用两套编码各测一次。源和目标通道从零计，$(i+2j)\bmod 5=0$ 时静音，其余路径取 $-((7i+3j+2ij+5)\bmod 48)/4$ dB。增益范围 −12 到 0 dB，关闭对称、可分离和 LFE 隔离。稀疏编码的游程与增益参数分别取 1、3。另测[显式 9.1.6](../../tests/fixtures/mpegh_explicit.py)到 CICP 18，以及三种模板各自开启和关闭 LFE 隔离的情形。隔离时仅保留同为低频或同为全频的路径。

| 编码与矩阵参考 | 配置数 | 线性增益数 | 增益最大绝对差上界 |
| --- | ---: | ---: | ---: |
| 逐项存在位和直接增益，libmpegh f7ff0ac | 114 + 1 | 5,117 | 6.01×10⁻⁸ |
| 稀疏游程和 Rice 增益，Fraunhofer 4448b69 的 16 位定点输出 | 114 + 6 | 5,181 | 3.06×10⁻⁵ |

235 份配置均恰好消费声明的矩阵位数。每份解码两个 1,024 点 AU，共 2,097,152 个输出样本值，与直接余弦合成后按上式混合的最大绝对差小于 4.59×10⁻⁸。该组外部对照覆盖矩阵解析和增益。[主动下混](#主动下混)另有独立的 STFT 格式转换器对照。

## 低延迟对象元数据

ABI 1.71 提供 `OOA_CAP_MPEGH_FD_OBJECTS`。C 宿主单独选用 `OOA_MPEGH_FD_OBJECTS`，Python 使用 `objects=True`。文件工具的 `mpegh-oam` 模式输出干声，摘要中 `profile=mpegh_oam_fd`，`channels` 为 `bed_channels` 与 `object_count` 之和。动态位置和增益由 [C 接口](../HOST_API.md#mpeg-h-的-c-接口)或 [Python 场景](../PYTHON.md#mpeg-h-lc-主节目)读取。

接收一个或多个连续对象组，前面可有[一个或多个声道组](#多组声道的原样输出)。各声道组可指定自己的布局。LC Level 1–4 的总信号上限分别为 5、9、16、28，参考布局上限为 5、9、16、24。[Baseline](#baseline-profile) 在第 3 级另有纯对象的 24 路模式。可选的 AudioPreRoll 位于最前面，其后是声道组信号（如有）。每个对象组由自己的 ObjectMetadata 扩展引入。扩展编号见 [ISO/IEC 23008-3 修订表 75、76](https://cdn.standards.iteh.ai/samples/77254/6677dcacbdc04875bd016c01a1bb42cf/ISO-IEC-23008-3-2019-Amd-1-2019.pdf#page=8)。移位声道对的两路都须在所属组内。复原后，声床占前 B 路，编号从零开始的对象 j 绑定到第 B+j 路。

[低延迟 OAM 解析器](../../src/mpegh/oam.cpp)按 256、512 或 1,024 点读入子帧。每个非空 OAM 载荷至少传一个目标。独立 AU 的每个已传子帧均使用帧内编码，见 [ISO/IEC 23008-9 §5.14.7](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=29) 和 [§5.34.2.13](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=52)。独立 AU 可用完整载荷或[预卷中的对象轨迹](#预卷中的对象轨迹)建立历史。后续相依 AU 可逐对象绝对更新或带符号差分更新。固定标志保留到下一次帧内编码。

**固定字段的绝对更新**按对象生效。对显式更新的对象，固定方位、仰角、半径和增益的码值归零，分别对应 0°、0°、0.5 和 −16 dB。差分更新沿用固定值，未更新的对象保持原值。该规则取自 [Fraunhofer](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L320-L387) 与 [Ittiam](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_oam_dec_ld.c#L302-L455) 共用的解码行为。[对象回归](../../tests/mpegh_host.py)逐一核对两个对象的刷新、复用和后续差分。[固定扩散的绝对更新](#固定扩散的绝对更新)按 Fraunhofer 的规则分轴处理。

| 字段 | 码值 q | 输出 |
| --- | --- | --- |
| 方位角 | −120 至 120 | q × 1.5°，向左为正 |
| 仰角 | −30 至 30 | q × 3°，向上为正 |
| 半径 | 0 至 15 | 2^(q/3) / 2 |
| 线性增益 | −64 至 63 | 10^((q−32)/40)，限制在 0.004 至 5.957 |

字段换算参考 [Ittiam 的反量化](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_oam_dec_ld.c#L674-L713)及 [Fraunhofer 的增益表](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L133-L171)。基本对象模式接收均匀零扩散。跨帧拼接使用可选的[末片时钟](#跨-au-元数据时钟)。[对象与声场混合节目](#对象与-hoa-联合输出)使用 LC 联合读取器。屏幕相对位置另行验收。配置和帧载荷支持非字节对齐的起点，末尾只允许不足一字节的零填充。

冷启动时第一个目标从起点保持到所在子帧末。预卷和连续解码沿用前一个目标。相邻有效目标之间的空位跨段插值，末尾空位保持最后的目标。此处采用 [Fraunhofer 的时序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L1596-L1671)，[Ittiam 的缺帧保持](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_decode_main.c#L1389-L1410)在内部空位可能产生不同轨迹。每段在最后一个采样点到达目标。整帧裁剪仍推进位置和合成历史。对象干声路径对 `receiverDelayCompensation` 两个取值使用同一时钟，混合组送往 [Ittiam 接收端](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_init_config.c#L1486-L1493)时需设为 1。

带动态优先级的低延迟 OAM 支持固定、共享和逐对象三种编码。[字段定义](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=30)与[解码次序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L184-L386)中，帧内和绝对值使用 3 位，差分最多 4 位。读取器保留固定标志用于后续帧，完整交付对象与原始增益。优先级数值不单独导出。携带优先级的[三轴绝对更新](#带优先级的三轴绝对更新)可单独查询。

[自写码流](../../tests/fixtures/mpegh_oam.py)覆盖纯对象和混合组。[导出测试](../../tests/mpegh_oam.py)核对干声，[渲染测试](../../tests/mpegh_oam_render.py)按扬声器端点单独计算增益，核对 2、6、8、10、12 路 PCM。第三方编码器互通及商业渲染器输出仍待对照。

### 多对象组

ABI 1.117 起，使用 `OOA_CAP_MPEGH_FD_OBJECTS` 和查询标志 `OOA_MPEGH_FD_OAM_GROUPS` 确认能力，CLI 和 Python 报告 `mpegh_fd_oam_groups`。创建读取器时沿用原有对象选项。

- **信号编号**。每个类型 1 信号组对应一个 OAM 扩展，位置由该组首个声道元素确定。对象数取自[组配置](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_asc.cpp#L615-L635)，按[信号顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L2486-L2526)绑定。例如双声道床、双对象组、单对象组依次占用槽 0–1、2–3、4。`object_count` 为各组对象数之和。MAE 成员 ID 仍对应这些全局槽号。
- **更新时钟**。各组可独立选用 256、512 或 1,024 点步长、动态优先级和载荷缺省长度。每组分别保存固定字段、差分历史和上一次轨迹。[相依帧复用](#相依帧复用)与[预卷复用](#预卷中的对象轨迹)均按组判断。所有组均解码成功后提交本次历史，按起始样本、信号编号依次排列更新。每个信号的轨迹覆盖完整 1,024 点，随后执行裁剪。
- **扩散**。每个 OAM 配置独立给出 `hasUniformSpread`。ABI 1.118 的[按组扩散](#按组扩散)允许宽度编码和三轴编码出现在同一节目中。

[自写码流](../../tests/fixtures/mpegh_oam.py)的 `grouped()` 将 X、Y 编入一个声道对，在样本编号 255 和 767（从零起）给出目标，另一组 Z 使用整帧步长并携带优先级。[渲染测试](../../tests/mpegh_oam_render.py)按左右扬声器增益计算裁剪后的每个样本。[交互测试](../../tests/mpegh_mae_position.py)让首个 AU 全部裁去，再改变组开关和位置偏移。[文件测试](../../tests/mpegh_oam.py)覆盖普通与分片 MP4 中的 `mha1`、`mhm1` 及跨 AU 重播。另将声床、预卷、元素位长度、扩散模式、复用哪一组分别取两种状态，共 32 组。外置配置加裸 AU 与按 7 字节分块的 MHAS 得到相同的 PCM 和更新。262,144 个干声值与直接余弦计算的最大绝对差小于 3.73×10⁻⁹。

**双声道参考**。在 macOS arm64 上，取 `grouped()` 与 `grouped(bed=True)` 的两个 AU 各连续送入三次，以 MHAS 输入未改动的 mpeghdec `4448b69`，输出 CICP 2。每例均返回 6,144 帧，差错掩盖计数为零。OOA 的立体声输出与该参考的最大绝对差分别为 5.76×10⁻⁶ 和 5.98×10⁻⁵。

**仰角与立体声下混**。前方点对象的高度分配取决于渲染器。在方位角和仰角各为 +30° 时，OOA 的 5.1.4 场景把信号送到左上前方，立体声则折到同方位的左声道，增益为 `(1, 0)`。同版 mpeghdec 将天顶信号等量折入左右声道，归一化后约为 `(0.96045, 0.27844)`。

分别取 −30°、−15°、0°、15°、30° 的方位角和仰角，逐个激励单组、双组首路和双组次路。75 组共 460,800 帧，干声对独立余弦参考最大绝对误差 3.65×10⁻⁹。两种下混的 PCM 峰值差为 0.018798。切换分组、裸 AU 与 MHAS 或用 MAE 恢复同一目标位置，OOA 输出逐样本一致。[高度声道测试](../../tests/mpegh_oam_render.py)把第二组单独送到左右上前方，按干声与移动进度核对两路高度声道及折入立体声的分量。

同版参考使用 `setMhaConfig` 读裸 AU 时，单独声床为静音，混合节目只保留对象。[带外配置回调](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_lib.cpp#L249-L268)缺少 [MHAS 路径的末子流标志](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpegTPDec/src/tpdec_lib.cpp#L1306-L1313)。该标志控制[声床转换器初始化](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L884-L901)，未打开时[处理函数直接返回成功](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFormatConverter/src/FDK_formatConverterLib.cpp#L548-L562)。独立诊断构建仅在单流带外配置回调补上 `AC_CM_LAST_SUBSTREAM`，声床、纯对象、混合节目的裸 AU 输出均与原版 MHAS 逐样本相同。上述差异限于这套参考实现。

### 相依帧复用

该组没有待续分段时，若对象元数据元素缺席或显式长度为零，已有完整历史的相依 AU 复用上一帧**解码后的子帧目标和相对时刻**。首段从上一帧的末端接入。若前一帧有两个方向不同的目标，下一帧会再次经过这两个目标。连续省略沿用同一组结果，差分只在收到新码时计算。声道频谱与干声仍逐帧解码。

[对象测试](../../tests/mpegh_host.py)覆盖 256、512 和 1,024 点步长、稀疏目标和连续省略。[交互测试](../../tests/mpegh_mae_position.py)核对预卷、整帧裁剪及 MAE 偏移。轨迹在应用 MAE 前保存，宿主本帧的偏移只作用一次。重置后须从独立帧建立历史。选择[末片时钟](#跨-au-元数据时钟)时，等待完整 OAM 也沿用此规则。

多子帧差分以时间上最近的有效目标为基准。这与 [Fraunhofer 解码器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L522-L535)及 [Ittiam 写端](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_oam_enc_ld.c#L906-L948)一致。[Ittiam 读端](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_oam_dec_ld.c#L740-L748)按本帧有效目标的序号取上帧历史。在上一帧有两个不同目标、本帧仅有一次差分更新时，两种规则可得到不同坐标。

### 预卷中的对象轨迹

ABI 1.125 起，独立 AU 带一个同配置的 [AudioPreRoll 前置 AU](#相依帧与随机进入)时，主帧可按组省略 OAM 或显式传零长度。前置 AU 必须独立，提供各组完整的帧内目标。预卷计数为零时主帧仍须提供各组完整载荷。向 `OOA_CAP_MPEGH_FD_OBJECTS` 单独查询 `OOA_MPEGH_FD_OAM_PREROLL`，Python 调用 `library.can_reuse_mpegh_oam_preroll()`，能力报告键为 `mpegh_fd_oam_preroll`。读取器沿用对象模式的创建选项。

- **随机进入**。前置 AU 恢复合成重叠和对象历史。主帧从前置 AU 的末目标开始，在原来的子帧时刻依次到达各目标。例如 256 点步长的两个目标左、右在采样点 255、767 生效，主帧从右移到左，再移回右并保持到帧尾。只有主帧推进输出时钟。
- **连续播放**。[解码器](../../src/mpegh/cpe.cpp)保留在播音频历史。主帧复用某组时，单独解析前置 AU，逐组核对 MAE 调整前的信号编号、目标时刻、位置、增益、扩散与末次固定标志。差异会改变跳转后的轨迹或后续差分的位数，返回 `OOA_UNSUPPORTED`。主帧显式更新的组可直接采用新目标。[MAE 位置变化](#对象位置和下混条件)从上一次生效的端点接入。

这是 OOA 的接入规则。参考 [Fraunhofer 的预卷选择](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L382-L418)与[扩展读取条件](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L2453-L2529)。[文件测试](../../tests/mpegh_oam.py)覆盖普通及分片 MP4 的 `mhm1`、`mha1` 与跨帧剪辑。[混合扩散测试](../../tests/mpegh_spread.py)覆盖一组复用、另一组刷新。

96 组自写输入覆盖两个 SCE 或一个 CPE、三种步长、分段标志、内嵌配置、两种省略方式与冷启动或连续播放。原版 mpeghdec `4448b69` 在立体声与 7.1.4 上，省略和显式重发的 192 对输出逐样本相同，掩盖计数为零。前置音频与实际前驱一致时，两套渲染器各自的 96 对随机进入与连续播放输出也逐样本一致。[频谱不同的前驱](../../tests/mpegh_host.py)可得到相同的对象轨迹，音频重叠仍取决于实际解码的前驱。

OOA 的 393,216 个干声值与直接余弦合成的最大绝对差小于 $3.72\times10^{-9}$，2,752,512 个扬声器样值与[逐样本增益公式](../../tests/mpegh_oam_render.py)的最大绝对差小于 $9.73\times10^{-9}$。

## 对象扩散

ABI 1.74 以 `OOA_CAP_MPEGH_FD_SPREAD` 单独报告扩散。C 创建标志为 `OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_SPREAD`，Python 使用 `objects=True, spread=True`。文件工具选用 `mpegh-oam-spread`，仍写交错干声，摘要另报 `uniform_spread`。各时刻的尺寸由 C 和 Python 交付。

| 端点分量 | 绝对码位数 | 差分位数上限 | 接收码值 q | 换算 |
| --- | ---: | ---: | --- | --- |
| W，水平半开角 | 7 | 8 | 0–120 | 1.5° × q |
| H，垂直半开角 | 5 | 6 | 0–30 | 3° × q |
| D，深度 | 4 | 5 | 0–15 | (2^(q/3) − 1) / 2 |

均匀扩散只发送 W，端点中 H 和 D 为零。非均匀扩散逐对象发送 W、H、D。帧内编码中三项共享固定或公共属性标志。差分编码中三项分别选择是否改变，按有符号码更新。参考 [ISO/IEC 23008-9 §5.14](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=29)、[帧内字段](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L185-L289)与[反量化](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_oam_dec_ld.c#L685-L703)。重建码超出表内范围时返回 `unsupported`。

### 带优先级的三轴绝对更新

ABI 1.121 起，C 宿主向 `OOA_CAP_MPEGH_FD_SPREAD` 单独查询 `OOA_MPEGH_FD_OAM_PRIORITY`。Python 使用 `library.can_decode_mpegh_spread_priority()`，CLI 对应 `mpegh_fd_spread_priority`。创建读取器仍用对象和扩散两个标志。优先级字段只用于定位后续数据，读取器交付全部对象。

[低延迟动态元数据](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=30)逐对象更新。绝对刷新时，先读每个对象的可变位置和增益，再按下表读取扩散和优先级，随后进入下一对象的存在位。扩散的固定标志同时控制三轴。优先级在帧内设为共享时，后续仍可逐对象更新。

| 条件 | 字段顺序与位宽 |
| --- | --- |
| 可变非均匀扩散 | 宽 7、高 5、深 4 |
| 可变均匀扩散 | 宽 7 |
| 已启用且可变的动态优先级 | 优先级 3，紧随该对象的最后一个空间字段 |

位宽与顺序采用 [Fraunhofer 的定义](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/include/vbap_core.h#L113-L133)和[绝对更新读取顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L320-L345)。[Ittiam 读端](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_oam_dec_ld.c#L435-L455)的三轴位宽为 7、5、5，[写端](https://github.com/ittiam-systems/libmpeghe/blob/603275bb7647cdf8db86dbdf2291495d8fdcfa7f/encoder/impeghe_oam_enc_ld.c#L490-L516)以 7、7、7 位发送三轴，可变优先级位于宽度之后。末尾零填充可能掩盖位宽差异。OOA 始终按表中顺序解析。

[双对象向量](../../tests/fixtures/mpegh_spread.py)每 512 点更新一次，末次仅更新首个对象。[宿主测试](../../tests/mpegh_spread.py)分别检查固定和共享优先级，逐对象对照同目标的帧内编码。[截断测试](../../tests/mpegh_cpe_tests.cpp)在最后一个优先级少两位时拒绝整帧，重试后核对起始目标、末目标和干声重叠。

另用 30 组自写 MHAS 覆盖单、双对象，三种步长及不同更新对象。原版 mpeghdec `4448b69` 分别输出立体声与 7.1.4。各组的绝对更新与逐目标帧内重发、去掉优先级、反转优先级三种对照逐样本相同，均无错误掩盖。参考实现的普通 VBAP 下，单独清零深度对输出无影响。OOA 的极坐标投影使用深度。2.0、5.1.4、7.1.4 共 4,423,680 个样值与同轨迹、无优先级的对照码流逐点相同。这些比较均在同一种渲染模型内进行。

### 固定扩散的绝对更新

ABI 1.122 起，C 宿主向 `OOA_CAP_MPEGH_FD_SPREAD` 单独查询 `OOA_MPEGH_FD_FIXED_SPREAD_REFRESH`，Python 调用 `library.can_decode_mpegh_fixed_spread_refresh()`，CLI 报告 `mpegh_fd_fixed_spread_refresh`。该标志只用于查询。C 读取器仍使用 `OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_SPREAD`，混合扩散模式另加 [`OOA_MPEGH_FD_GROUP_SPREAD`](#按组扩散)。

同组有多个对象时，帧内更新可把扩散设为固定。后续动态更新对该组所有对象省略扩散码和扩散差分标志。启用可变优先级时，读完该对象的位置和增益字段后即进入优先级字段。OOA 采用 [Fraunhofer 的字段分类](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/include/vbap_core.h#L113-L133)与[更新顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libgVBAPRenderer/src/gVBAPRenderer.cpp#L320-L391)。

- 绝对刷新只将选中对象的固定宽度 W 归零。均匀扩散收为点源，非均匀扩散保留高度 H、深度 D。
- 差分更新和缺席对象保持各自的扩散值。下一次帧内编码重新指定固定标志和尺寸。共享初值的可变扩散仍按对象传送。
- 例如两对象共用固定码 (40, 20, 6)，初始尺寸均为 (60°, 60°, 1.5)。只刷新第一个对象后，其尺寸变为 (0°, 60°, 1.5)，第二个保持原值。[Ittiam 的固定扩散分支](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/impeghd_oam_dec_ld.c#L382-L440)在绝对和差分更新中都将选中对象的三轴清零。

[回归测试](../../tests/mpegh_spread.py)覆盖跨帧复用、独立组时钟和立体声逐点增益。另用 88 组自写 MHAS 对照原版 mpeghdec `4448b69`，在立体声和 7.1.4 上，绝对刷新与逐目标帧内重发的输出逐点相同。参考实现的普通 VBAP 对单独清零深度无响应，深度由解析后的整数码核对。OOA 的 7.1.4 投影在全部 48 组非零深度输入上均可区分保留与清零。含 16 组附加裁剪时，5.1.4 共 8,173,760 个样值与直接余弦合成、独立调用 libear 求端点增益再插值的最大绝对差小于 1.57×10⁻⁸。

### 按组扩散

[ISO/IEC 23008-9:2023 第 5.13 节](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=26)列出对象元数据的配置字段。[Fraunhofer 参考读取器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/aacdecoder.cpp#L2519-L2526)按组处理扩散模式。OOA 分别保存每组的编码方式及历史。均匀端点与只在水平展开的三轴端点都可能给出 `(W, 0, 0)`，渲染时须读取模式才能区分二者。

[宿主](../HOST_API.md#按组读取对象扩散)以对象在 PCM 中的顺序取模式，跳过声床。`mpegh-oam-spread` 遇到混合输入时输出 `"uniform_spread": null`，并给出 `object_uniform_spreads` 数组。三路对象中前两路采用均匀扩散，末路独立传递宽、高和深度时，数组为 `[true, true, false]`。同一模式的节目沿用原有布尔字段。

[测试](../../tests/mpegh_spread.py)覆盖两种排列、声床、裁剪与帧间复用。另用两个独立单对象组、256 与 1,024 点步长，自写六帧 MHAS。交换两组模式，以差分或绝对方式更新，分别输出到 CICP 2 和 19。mpeghdec `4448b69` 普通 VBAP 共交付 49,152 帧，掩盖计数为零。逐组核对 240 个目标的扩散参数。单独清零 H 时参考输出仅在 7.1.4 发生变化。单独清零 D 时参考的两种输出均保持原值。OOA 将 D 交给 ADM 尺寸模型，深度可改变扬声器增益。

### 扬声器投影

`block.scene()` 将扩散映射为 OOA 的 ADM 极坐标尺寸。均匀端点使用 `(2W, 2W, 0)`，非均匀端点使用 `(2W, 2H, D)`。对象中心沿用单位距离，编码半径另存。每个端点先按 [libear 的极坐标尺寸规则](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/src/object_based/polar_extent.cpp#L202-L213)计算各扬声器增益，再按原始 AU 的时间线插值。此投影使用 OOA 的渲染规则。MPEG-H 参考渲染器还需单独对照。

[自写码流](../../tests/fixtures/mpegh_spread.py)在一个声床和两个对象中交错更新三项尺寸，覆盖连续帧、空子帧和复位。[验证](../../tests/mpegh_spread.py)对照交错干声、5.1.4 动态增益以及五种布局的单轴响应和总功率。

## 长短窗切换

ABI 1.65 的 `OOA_CAP_MPEGH_FD_SHORT` 覆盖过渡窗和分组八短窗。共窗时左右使用相同序列码和分组。每个主 AU 裁剪前合成每路 1,024 点，宿主按一个块接收。长变换含 1,024 个频谱系数，短变换每窗 128 个。两类变换的每路 `max_sfb` 分别为 0–49 和 0–14。

| 序列码 | 合成窗 | 前沿 | 后沿 |
| --- | --- | --- | --- |
| 0 | `ONLY_LONG` | 长 | 长 |
| 1，前一帧为长后沿或尚无历史 | `LONG_START` | 长 | 短 |
| 1，前一帧为短后沿 | `STOP_START` | 短 | 短 |
| 2 | `EIGHT_SHORT` | 短 | 短 |
| 3 | `LONG_STOP` | 短 | 长 |

连续解码时，当前前沿长度须与上一帧后沿匹配，即使当前 AU 独立也要检查。长度失配时 C 接口返回 `OOA_CORRUPT`。过渡窗仍用长变换，短前沿依次为 448 点零、128 点上升沿、448 点单位增益，短后沿次序反转。八短窗各合成 256 点，从本帧第 448 点起每隔 128 点叠加一次，点号从 0 起算。

八短窗的 7 个分组位逐一指示相邻窗是否同组，形成 1–8 组。组内相同频带共用各声道的比例因子和该频带的 M/S 选择。量化系数、符号和算术上下文逐窗解码。解码器先按各路比例因子还原频谱，再对选中的频带计算 `L = M + S`、`R = M − S`。

## 左右声道独立选窗

ABI 1.69 的 `OOA_CAP_MPEGH_FD_SEPARATE` 支持 `common_window=0`。每路在全局增益后读取自己的窗序列码、窗形、频带上限和短窗分组。一路可做一次 1,024 点长变换，另一路同时做八次 128 点短变换。每个 AU 对应的时间长度保持一致。

两路各自保存前一帧尾沿、窗形、算术上下文和合成尾部。恢复共窗时，按 [ISO/IEC 23003-3:2020](https://www.iso.org/standard/76385.html) 表 93 和 138 分别衔接两路的前沿。例如左路刚结束长窗、右路仍处在短窗时，共用码 1 在左路得到 `LONG_START`，在右路得到 `STOP_START`。两路都使用长变换，右路还需把 64 对量化上下文映射为 512 对。未按表中条件衔接的过渡由读取器报告错误。

独立窗没有 M/S 和共用 TNS 滤波器，允许单侧或双侧分别传输 TNS。`tns_on_lr` 指定滤波与 M/S 的先后，LC 独立窗下两种取值均对传输滤波器的声道执行一次。Baseline 要求该位为 1。可对照 [MPEG-H 字段顺序](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFDK/src/FDK_tools_rom.cpp#L1139-L1152)和[逐路 TNS 处理](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_ext_ch_ele.c#L1752-L1918)。

## 预测立体声

ABI 1.83 的 `OOA_CAP_MPEGH_FD_PREDICTION` 覆盖共窗声道对的 `ms_mask_present=3`。每两个比例因子带共用一个选择位和一组系数，奇数尾带单独生效。全选或按窗组发掩码，未选带保留左右谱并清零该带预测系数。频向差分取同组上一对，时向差分取上一窗组，跨 AU 时取上一帧末组。长短变换切换时重置历史。实数模式将虚部清零。字段见 [MPEG-H 一致性表 22](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=64)。

按 [ISO/IEC 23003-3:2020 §7.7.2.3](https://www.iso.org/standard/76385.html)，下混实部 A、估算的虚部 I 和传输残差 B 还原为 S = B − 0.1 × (qᵣ A + qᵢ I)，输出 L = A + S、R = ±(A − S)，符号由预测方向决定。复数模式的七抽头 MDST 核由[窗函数积分](../../src/mpegh/cpe.cpp)生成。首窗可以使用前帧末窗，后续短窗使用本帧的前一短窗。各声道对独立保存系数与频谱。跨帧递推超出 float 频谱范围时返回不支持。

独立 AU 关闭跨帧下混和时间差分，首窗核仍受前沿窗形影响。冷启动假定首窗左右形状相同，连续播放使用前一帧的尾沿。若内嵌的单个预卷 AU 恰逢换窗，首次可听输出可能与连续播放不同。要求逐样本一致时从更早、具有相同前沿历史的独立点开始解码，再丢弃前置输出。[换窗回归](../../tests/mpegh_prediction.py)分别对照冷启动、连续播放和提前进入。

## 频域预测

频域预测（FDP）按谐波栅格，用同一声道前两帧的整数重构预测相依长窗的低频谱线。它是逐声道工具，作用在传输域，与[预测立体声](#预测立体声)和 HOA 的[全带空间预测](#全带空间预测)互不相关。

**构建。** 预测抽头 `fdp_s1`、`fdp_s2` 各 129 项，是标准数据表，保存在源码树外。确认使用条件后，按[系数表说明](../../third_party/mpegh-fdp/README.md)保存固定版 libmpegh 的 `ia_core_coder_rom.c`，直接配置 CMake 时指定 `-DOOA_MPEGH_FDP=/path/to/ia_core_coder_rom.c`。默认构建中，普通声道读到 `fdp_data_present=1` 即返回 `unsupported MPEG-H FDP`，包括窄带帧。ABI 1.105 起，以零标志查询 `OOA_CAP_MPEGH_FD_FDP` 确认系数表已编入，Python 与 `ooa capabilities` 对应 `mpegh_fd_fdp`。常规 `build_sdk.py` 清空此选项，打包工具拒绝报告该能力的库。

**位流。** 相依 AU 中，非八短窗的每个 FD 声道在 LTPF 位后读 `fdp_data_present`，为 1 时再读 8 位 `fdp_spacing_index`，随后才是混叠对称位。独立 AU 和八短窗不含这两个字段。专用 LFE 置位时返回 `OOA_CORRUPT`，与 [Fraunhofer 解码器](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/channel.cpp#L679-L691)一致。

**整数过程。** 48 kHz、1,024 点时预测带宽为 132 条谱线，即比例因子带 0–19。每路保存前两帧的 16 位整数重构 p₁、p₂。

1. 只有 `max_sfb` 的上界超过第 132 线时才预测。上界不超过 132 时，标志照常读取，本帧不预测，但仍更新历史。`max_sfb=0` 与八短窗清空历史。独立 AU 先清空历史再更新。
2. 间距 h = ⌊(894×512 + v) / (2v)⌋，v = 298 − `fdp_spacing_index`，单位为 1/256 谱线，取值 768–5322。谐波位置 P 从 −128 起，处理完第 1 + ⌊(P+128)/256⌋ 线后加 h。与当前 P 相距不到 1.5 线的谱线 i 取 r = s₁ p₁[i] + s₂ p₂[i]，估计值 e[i] = sign(r) × ⌊(|r| + 16384) / 32768⌋。s₁、s₂ 按 P 的小数部分折叠到 0–128 查表，P 的整数部分为偶数时 s₁ 取负。表中 |s₁| + |s₂| ≤ 67,584，|r| 不超过 2,147,481,600，加上舍入偏置前先扩展到 64 位整数。
3. 解码谱线加上 512 × e[i]，在 TNS、M/S 和预测立体声之前进行。新历史 p₂ ← p₁，p₁ ← clamp(x + e[i], ±31775)，其中 x = ±⌊(512 + E(min(|q|,181)) × G) / 1024⌋，E(q) = round(64 q^(4/3))，G 在比例因子 s 满足 j = s − 121 < 0 时为 0，j > 62 时为 65536，其余为 round(2^((j+1)/4))。x 约为反量化谱线的 2⁻⁹ 倍。未更新的谱线置零。

E、G 与间距由公式计算。[提取工具](../../tools/extract_mpegh_fdp.py)核对 ROM 中的三张对应表与公式逐项相同。[Fraunhofer](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/fdp.cpp#L155-L310) 与 [Ittiam](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_arith_dec.c#L811-L925) 的四张表（E、G、s₁、s₂）逐项一致。Fraunhofer 使用间距公式，Ittiam 的 256 项间距表与该公式逐项一致。[公开专利](https://patents.google.com/patent/US10600428)描述了 8 位间距与 1.5 线范围。每个 AU 在裁剪前更新历史，包括整帧裁去的 AU。随机进入时先解码内嵌预卷，随后主独立 AU 重建预测历史。`mpegh_reset` 清空历史。解码失败的 AU 不提交历史。

**验证与门槛。** [自写向量](../../tests/fixtures/mpegh_fdp_vectors.py)由[编码工具](../../tools/author_mpegh_fdp.py)用[固定的 USAC 频谱表](../../third_party/mpegh-aac/README.md)重编，七组 38 个访问单元与原始载荷逐字节一致。谐波音用参考预测器闭环量化，覆盖左右独立开关、间距码 0 与 255、正负谱线、上界恰为 132 线和更窄的频谱、`max_sfb=0`、长、起始、八短、终止窗的切换，以及 M/S、实数预测立体声与 TNS 的处理顺序、零增益、q>181 和 ±31775 饱和。[回归](../../tests/mpegh_fdp.py)用[整数参考](../../tests/fixtures/mpegh_fdp.py)按每个谐波的 1.5 线半径直接求覆盖区间，再以直接余弦合成逐样本对照，门槛为 3×10⁻⁸ + 1.2×10⁻⁷|x|，即绝对误差加一个 binary32 输出步长。六组 34 个 AU 共 69,632 个值，最大绝对差 3.0×10⁻⁸。另用四个 AU 验证 ±65,536 的预测值和下一帧的饱和历史。该组 8,192 个值仅与浮点参考对照，最大绝对差 3.0×10⁻⁸。测试还保持后续 AU 码流不变、只改前一帧，确认变化只出现在预测谱线。另覆盖整帧裁剪、分块输入、预卷、独立 AU 重入、重置、截断与填充错误，以及命令行与读取器逐位一致。

[离线对照工具](../../tools/verify_mpegh_fdp.py)将前六组码流交给两个完整的第三方解码器输出 CICP 2。libmpegh 输出 32 位整数，末个 AU 只给出前 528 个样本，六组可比样本的最大差为 8.9×10⁻⁷。mpeghdec 输出 24 位整数，常规 FDP 帧的最大差为 2.7×10⁻⁵，首个独立 AU 为 7.9×10⁻⁵，饱和组为 1.2×10⁻⁴。含 TNS 的声道对结果单列如下。谐波音组中预测贡献的 PCM 幅度约 0.13–0.19。闭环编码的谐波音在 FDP 生效后每 AU 约 60 字节，关闭 FDP 后约 116 字节。

**声道对的 TNS 顺序。** `ORDER` 的 AU 3 和 AU 4 写入 `tns_on_lr=0`。mpeghdec 4448b69 遇到 `tns_active=1` 且该位为 0 的声道对时[返回解析错误](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libMpeghDec/src/channel.cpp#L755-L767)。这两个 AU 的输出来自错误掩蔽，不能用来评价 FDP 或 TNS 的滤波精度。对照工具保留量化频谱，分别重编以下三种变体。表中列出离线实验中 mpeghdec 相对参考值的逐 AU 最大绝对差。前三行用整数预测与直接余弦合成作参考，最后一行用 OOA 作参考。工具统一输出各变体下第三方解码器与 OOA 的差值。

| 向量 | 变动 | AU 3 | AU 4 |
| --- | --- | ---: | ---: |
| `ORDER` | 原始载荷 | 0.5 | 0.29 |
| `ORDER_NO_FDP` | 关闭 FDP | 0.11 | 0.039 |
| `ORDER_NO_TNS` | 关闭 TNS | 2.4×10⁻⁵ | 2.8×10⁻⁵ |
| `ORDER_LR` | 仅将 `tns_on_lr` 改为 1 | 7.8×10⁻⁵ | 3.6×10⁻⁵ |

AU 4 还使用实数立体声预测。OOA 在 `ORDER` 与 `ORDER_LR` 的前四个 AU 中输出相同，AU 4 因滤波与立体声预测顺序改变，PCM 最大绝对差为 0.08147。libmpegh 拒绝下界为带 0 的 TNS 滤波器，向量中的滤波器从带 1 开始。

**单声道元素与对象信号。** 每个 SCE 各自保存预测历史，对象 SCE 与声床 SCE 相同。另有六组单声道元素向量：CICP 1 单个 SCE 分别用间距码 0（3.0 线）和 255（20.8 线），谐波同号或正负交替；同一谐波音先后用间距码 120、60、200、不带 FDP 再回到 120；以及全部系数取反的镜像组。对象组为三个对象 SCE（间距码 200、60、255，第三个对象反号、交替，且 AU 3 不带 FDP），以及 CICP 1 声床后接两个对象，OAM 位于其间。[频谱回编](../../tests/mpegh_aac.py)逐字节核对这六组载荷。启用 FDP 后，回归逐 AU 核对访问单元序号、起始样本、1,024 帧长、声道数、对象数、对象信号位置（声床之后依次编号）及 OAM 端点，再按上述门槛逐样本对照。33 个 AU 共 58,368 个值，最大绝对差 7.5×10⁻⁹。镜像组的预测值逐项取反，PCM 为浮点精确取反。重置后重解码与首次逐位相同，命令行与读取器逐位一致。单个预测值差 1 会使 PCM 改变约 1.5×10⁻⁵。

[对照工具](../../tools/verify_mpegh_fdp.py)同时将单声道组交给两个第三方解码器输出 CICP 1。libmpegh 最大差 2.7×10⁻⁷，mpeghdec 最大差 7.1×10⁻⁵，与立体声组同级。第三方命令行输出渲染后的扬声器信号，对象干声由本库回归对照整数参考与直接余弦合成。另一次离线实验在两个解码器的 FDP 函数中临时记录每次调用的 132 个整数预测值，逐谱线对照整数参考。单声道四组 21 个调用共 2,772 线、三对象组 18 个调用共 2,376 线全部一致；声床加对象组在 mpeghdec 上的 2,376 线一致。libmpegh 对该声床加对象配置的输出为零帧，关闭 FDP 后结果相同。第三方预测值的插桩与日志未随对照工具提供。

**HOA 传输通道。** 核心解码器按传输通道保存 FDP 历史。空间层读取传输 PCM 后还原增益，再按当前 ACN、方向或向量分配重构声场。[自写序列](../../tests/fixtures/mpegh_hoa_fdp_vectors.py)为每个传输通道编码一个 FD SCE，以不同的谐波间距区分通道。五组共 29 个 AU，主序列使用间距码 200、120、60、255。

- 二阶、W 固定，三个额外环境通道依次承载 ACN 3、1、2。AU 2 两个通道释放，AU 3 互换 ACN 3 与 ACN 1，相依帧改变各通道的增益指数。
- AU 3 为独立帧的两组序列。AU 0–2 的谐波音不同，AU 3–5 的载荷相同。
- 两个方向通道在 AU 2 由方向 1、450 换为 900、1，随后通道 0 改为两帧向量再回到方向 900。需方向表。
- 两个 FDP 方向通道作为[全带空间预测](#全带空间预测)的源。使用正增益和连续源项，需方向表。空项和负增益由单独的空间预测序列验证。

[频谱回编](../../tests/mpegh_aac.py)从量化频谱重编每个 SCE，逐字节核对带 HOA 扩展和纯声床两种载荷。[解码回归](../../tests/mpegh_hoa_fdp.py)另核对 HOA 帧头、时间和独立帧标志。传输 PCM 按上述 FDP 门槛对照整数参考，107,520 个值最大绝对差 7.5×10⁻⁹。ACN/N3D 对照现有 HOA 模型作用于参考传输 PCM 的结果，303,104 个值最大绝对差 1.5×10⁻⁷。环境通道互换序列的 ACN 4–8 全为零。两组独立帧序列从 AU 4 起逐位相同。从 AU 3 进入并预卷一帧，传输与声场两级输出均与完整解码的 AU 4–5 逐位相同。关闭 FDP 表时，首个带 FDP 标志的传输通道返回 `unsupported MPEG-H FDP`。

[离线对照](../../tools/verify_mpegh_hoa_fdp.py)使用 macOS arm64、原版 `900.txt`、libmpegh f7ff0ac 和 mpeghdec 4448b69。libmpegh 每组末个 AU 的传输输出为 528 个样本，完整 HOA 渲染输出为 784 个样本。各级只统计实际交付的样本。空间层使用载荷中的 HOA 元数据，方向与向量切换序列的向量位于首槽。

| 对照 | 可比值数 | 最大绝对差 |
| --- | ---: | ---: |
| 传输 PCM，mpeghdec 与整数预测及余弦合成参考 | 107,520 | 8.18×10⁻⁵ |
| 传输 PCM，libmpegh 与 OOA | 98,592 | 2.39×10⁻⁷ |
| ACN/N3D，libmpegh 的传输 PCM 经其空间层与 OOA | 277,312 | 5.07×10⁻⁷ |
| CICP 19，libmpegh 完整解码与 OOA 的 ACN 经同一渲染器输出 | 341,952 | 1.94×10⁻⁷ |

## KBD 窗与 TNS

ABI 1.66 起，`OOA_CAP_MPEGH_FD_KBD` 表示支持 Kaiser–Bessel 派生窗，`OOA_CAP_MPEGH_FD_TNS` 表示支持时域噪声整形。两项均由码流选择，输出块长度和采样率保持不变。窗形与频谱处理顺序见 [ISO/IEC 23003-3:2020 §7.8–7.9](https://www.iso.org/standard/76385.html)。

- `window_shape` 为 0 时使用正弦窗，为 1 时使用 KBD 窗。KBD 参数 α 按上升沿或下降沿长度选择，1,024 点为 4，128 点为 6。冷启动首帧两端采用当前窗形。连续播放时，首个变换的前沿沿用上一帧窗形，当前帧其余各沿使用本帧窗形。内嵌预卷会建立首个主 AU 的前沿和重叠历史。
- TNS 支持共用滤波器、各声道独立滤波器和单侧滤波器。LC 在 `tns_on_lr=0` 时先滤波再执行 M/S 或立体声预测，`tns_on_lr=1` 时先还原左右声道再滤波。libmpegh f7ff0ac 执行两种顺序。与 mpeghdec 4448b69 对照声道对的滤波结果时，使用 `tns_on_lr=1`。每个长变换最多 3 个滤波器、最高 15 阶，每个短变换最多 1 个滤波器、最高 7 阶。各短窗独立传输滤波器，即使属于同一比例因子组。每个滤波器独立初始化，支持双向扫描和 3 位、4 位系数分辨率，压缩时每个系数少传一位。
- 滤波区间从最高频带向下划分，零阶滤波器保留对应频带的原频谱。48 kHz 长、短变换的频带总数分别为 49、14，滤波上限分别为 40、14，再按该声道的 `max_sfb` 截取。长变换索引 672 及以上的系数保持原值。

## 相依帧与随机进入

ABI 1.64 起查询 `OOA_CAP_MPEGH_FD_DEPENDENT`。解码器按 [ISO/IEC 23003-3 勘误 §7.4.3](https://cdn.standards.iteh.ai/samples/61751/ab49709a17b047bd9dd6ee41f7e03d05/ISO-IEC-23003-3-2012-Cor-1-2012.pdf#page=8)记录每路上一窗的量化系数对上下文。频带上界之外和提前结束后的系数对按零系数处理。独立 AU 重置两路算术上下文，相依 AU 的 `arith_reset_flag` 按声道生效。八短窗中，重置只作用于第一窗，其余七窗各自承接前一窗。沿用历史且变换长度改变时，当前第 `i` 对使用上一窗第 `floor(i × 上一窗变换长度 / 当前窗变换长度)` 对的上下文，索引从 0 起算。

合成重叠和窗形跨独立 AU 保留。重复传输相同配置也保留窗序列、窗形、重叠样本和算术历史。调用 `mpegh_reset` 后这些历史一起清空，首帧须独立。跳转时可从目标前的独立 AU 开始连续解码，丢弃目标前的输出。例如从独立八短窗 AU 开始，解码完该 AU 后，下一帧即可使用其末窗算术上下文和合成尾部。

[即时播放帧](https://www.iis.fraunhofer.de/content/dam/iis/en/doc/ame/Conference-Paper/BleidtR-IEEE-2017-Development-of-MPEG-H-TV-Audio-System-for-ATSC-3-0.pdf#page=20)的 AudioPreRoll 可携带 [0 或 1 个前置 AU](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=51)。读取器要求外层 AU 独立、沿用当前配置或内嵌相同配置、关闭交叉淡化。冷启动时，计数为 0 就从空历史解码主帧，计数为 1 则先解码内嵌的独立帧，恢复合成重叠和元数据历史。连续播放经过同配置的随机访问点时沿用在播历史。只有外层 AU 推进输出时钟。

[ISO/IEC 23008-9 §5.34.2.8](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=51)要求每 0.5 秒音频内最多发送一次预卷扩展。读取器逐帧检查扩展结构，省略发送间隔检查。连续播放时，只有当前对象组需要复用预卷轨迹才会单独解码隐藏帧。核验随机进入时还需从该访问点冷启动，检查前置 AU 本身的频谱和元数据。

`mha1` 同步样本要求独立帧带 AudioPreRoll 扩展。`inspect` 中的 `preroll.frames=[]` 表示扩展存在且前置 AU 数为零。C 与 Python 的 `preroll_count` 和命令行的 `embedded_preroll_units` 均按实际前置 AU 数计数。[DASH-IF §9.2.5.4–5](https://dashif.org/docs/Audio%20Amendment%20to%20DASH%20IOP%204.3.pdf#page=26) 对配置位置另有要求，`mha1` 同步样本的预卷携带配置，`mhm1` 使用 MHAS 配置包并将预卷中的 `configLen` 设为 0。

## 原生解码复现

从源码树根目录运行以下命令。前两项分别使用[相依长窗](../../tests/fixtures/mpegh_history.py)和[长短窗切换](../../tests/fixtures/mpegh_windows.py)的自写频谱，要求启用 MPEG-H FD 的 `ooa_streams` 和带 USAC 解码器的 FFmpeg 9.1。可用 `--ffmpeg` 指定可执行文件。第二条命令在新目录中保留 MHAS 原流、USAC 投影和原生 PCM。第三项核对 MP4 编辑、内嵌预卷、频带越界、截断和填充错误。

```sh
python3 -B tools/verify_mpegh_history.py --streams build/ooa_streams
python3 -B tools/verify_mpegh_windows.py --streams build/ooa_streams --output build/mpegh-windows
python3 -B tests/mpegh_windows.py build/ooa_streams
```

[长短窗验证](../../tools/verify_mpegh_windows.py)逐点比较左右声道，验收上限为 `1e-6`。前两组序列各有 10 个相依 AU，包含连续 `STOP_START`、8 组各 14 个频带、左右频带数不同、逐组 M/S 和单路算术重置。

| 自写序列 | 主 AU | 每声道点数 | 原生与直接公式最大绝对差 | 原生与 FFmpeg USAC 最大绝对差 |
| --- | ---: | ---: | ---: | ---: |
| 正弦窗 | 13 | 13,312 | < 1.73×10⁻⁹ | < 7.46×10⁻⁹ |
| [正弦窗、KBD 与 TNS](../../tests/fixtures/mpegh_tns.py) | 14 | 14,336 | < 1.87×10⁻⁹ | < 7.46×10⁻⁹ |
| [左右独立选窗与共窗交替](../../tests/fixtures/mpegh_separate.py) | 13 | 13,312 | < 9.31×10⁻¹⁰ | < 5.59×10⁻⁹ |

第二组保留第一组的算术频谱，增加窗形切换、7 个带 TNS 的 AU 和一个含第 801 号系数的长窗。直接公式使用独立指定的频谱区间，将反射系数展开成线性预测多项式。KBD 窗通过数值积分求零阶修正贝塞尔函数，再按累计权重的平方根生成。原生解码器使用格型滤波和 KISS FFT。[文件测试](../../tests/mpegh_windows.py)还核对初始 KBD 长短窗、带 KBD 和 TNS 的预卷、普通与分片 MP4 的跨窗剪辑及截断的滤波器数据。

第三组有 7 个独立选窗 AU、8 个相依 AU，包含两种方向的重新共窗和右侧单独重置算术上下文。表内独立窗 TNS 使用 `tns_on_lr=1`。仅把第 1、3、8、9 号 AU 的该位改成 0，原生输出逐字节相同。[FFmpeg 的 USAC 路径](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/aac/aacdec_usac.c#L1521-L1569)在独立窗且该位为 0 时跳过 TNS。实测 9.1 的投影输出与原生最大相差 0.01262。该组合按独立滤波公式验证。

上表比较从序列起点开始的连续输出。单独从第二组的第 6、10、13 号 AU（从 0 起算）冷启动时，OOA 按当前 KBD 窗形生成首个前沿，FFmpeg 9.1 的 USAC 投影使用正弦前沿。三个起点的首帧最大绝对差分别约为 0.004145、0.000641、0.006096。存在后续帧时，后续最大差小于 7.46×10⁻⁹。要求与连续播放一致的跳转应先恢复前序窗形和重叠历史。初始窗形的处理可对照 [MPEG-H 参考实现的窗状态初始化](https://github.com/Fraunhofer-IIS/mpeghdec/blob/4448b69738da2fa5f2f2f2b0ce29eea32509e046/src/libFDK/src/mdct.cpp#L375-L386)。

原生解码器读取完整自写 MHAS 流。[投影脚本](../../tools/verify_mpegh_history.py)按已知字段位置剔除 MPEG-H 专有标志，保留窗形、TNS 和频谱数据。脚本以右路 FAC 标志的位置为算术段末端上界，仅为 FFmpeg 的 USAC 对照包补足[算术预读空间](#pcm-证据)。原生路径使用[从 libxaac 编码器提取的频谱表](../../third_party/mpegh-aac/README.md)，USAC 路径使用 FFmpeg 自带的解码表。完整 MPEG-H 原流的第三方解码仍待验证。

### 声道组逐路验证

```sh
python3 -B tests/mpegh_bed.py build/ooa_streams
python3 -B tests/mpegh_oam_render.py build/libooa.dylib python
python3 -B tools/verify_mpegh_bed.py --streams build/ooa_streams
```

[多声道测试](../../tests/mpegh_bed.py)用不同谱线和增益区分声道，核对 5.1 的两种低频编码、两对交错移位、末路错误，以及 5.1 和 7.1.4 的普通与分片 MP4 编辑、预卷和首尾裁剪。[频谱对照](../../tools/verify_mpegh_bed.py)另用 16 种预设和显式 9.1.6 的连续两帧核对 251,904 个浮点值。与直接余弦求和的最大绝对差小于 3.73×10⁻⁹。

[灵活声床](#灵活声床)的自写向量包含 14 路，首帧独立、次帧相依。两种角度精度分别用于参考布局和组内布局，4 个配置共 114,688 个浮点值，与直接余弦合成的最大绝对差小于 1.87×10⁻⁹。[混合节目测试](../../tests/mpegh_oam_render.py)在立体声参考布局下指定 12 路声床和两个交换左右方向的对象。按目标扬声器次序重排声床，再叠加按逐样本增益计算的对象信号后，7.1.4 输出的 24,576 个值与公式结果最大绝对差小于 9.00×10⁻⁹。以上为 macOS arm64 Release 实测，其他平台可将示例中的动态库路径替换为对应产物。

FFmpeg 9.1 接收重新封装的 USAC 元素，使用 `-channel_order coded` 保持次序。投影保留频谱和符号，移除 MPEG-H 专用位，并为 USAC 的单声道低频路径显式补入频域及关闭 TNS 的标志。CICP 18 的 41、42 超出 USAC 五位扬声器字段，故仅做直接公式对照。其余 16 种布局共 223,232 个值，原生与 USAC 最大绝对差小于 2.24×10⁻⁸。该对照限于共享的频域编码，完整 MPEG-H 码流的互通仍待实测。

## 独立验证器

[`verify_mpegh_main.py`](../../tools/verify_mpegh_main.py) 使用独立的 Python 算术解码与 NumPy 合成，对照裸流和普通 MP4 内的独立声道对。以下限制与导出命令适用于此脚本。

### 复现与导出

验证环境为 Python 3.12.16、[NumPy 2.3.5（BSD-3-Clause）](https://github.com/numpy/numpy/blob/v2.3.5/LICENSE.txt) 和带原生 USAC 解码器的 FFmpeg 9.1。Python 验证器与 C++ 解码器读取同一份[频带、比例因子和算术概率表](../../third_party/mpegh-aac/README.md)，分别实现算术解码和信号合成。FFmpeg 9.1 仅用于外部 USAC 对照。

以下命令从源码树根目录运行，`python` 指向已安装 NumPy 的环境。第一条命令运行自测。后两条分别导出裸流和 MP4 第二轨。输出路径须为空闲文件名，格式为 48 kHz、小端浮点 32 位、左右交错、无文件头。

```sh
python tools/verify_mpegh_main.py --streams build/ooa_streams
python tools/verify_mpegh_main.py --streams build/ooa_streams \
    --input stereo.mhas --output stereo.f32le
python tools/verify_mpegh_main.py --streams build/ooa_streams \
    --input movie.mp4 --coded-stream 1 --output movie.f32le
```

可通过 `--ffmpeg` 指定外部命令路径。脚本以短片段为单位运行，文件上限 16 MiB，最多 4,096 个主访问单元（AU），单个音频帧或配置最多 65,536 字节，MHAS 计入包头。

### 帧与时序

- 单个主流、一个配置，LC Level 1–4、48 kHz、1,024 点帧长、参考布局 CICP 2，单个继承布局的双声道组。元素为可选 AudioPreRoll 和一个声道对。MHAS 还允许同步、缓冲信息和裁剪包。
- 每帧独立，左右声道均为频域模式，共用长正弦窗。每路可单独指定 `max_sfb`，范围 0–49。支持比例因子差分、带转义的算术码、提前结束和正负系数，量化绝对值上限 8,191。要求工具配置、接收端延迟补偿、元素长度标志、TNS、中侧或预测立体声、LTPF、混叠对称位和 FAC 等均关闭。
- 首帧可含一次预卷，要求一个独立前置 AU、沿用主配置或携带相同配置、关闭交叉淡化。先解前置 AU，保留其后半窗参与第一帧的重叠相加。初始无预卷时重叠缓存为零。每帧合成后才取 `timing` 指定的样本区间。预卷和末帧的后半窗均单独留在主节目时长之外。
- MP4 采用普通 32 位显式盒长，媒体时钟 48,000 刻度/秒，解码时间从 0 连续累计，每个样本时长须等于帧内裁剪后的点数。支持无编辑列表或一段 1 倍速非空编辑。起点按媒体刻度，时长按电影时钟换算，要求精确落在样本边界且整段位于媒体区间内。

[ISO/IEC 23008-9:2023 §5.4.6–9、§5.4.18–22、§5.10](https://previewnorm.com/iso/ISO%20IEC%2023008-9-2023%20PDF.pdf#page=20) 给出频域字段、比例因子范围、算术频谱与预卷约束。算术数据沿用 [ISO/IEC 23003-3:2020](https://www.iso.org/standard/76385.html) §7.4。独立帧重置上帧的算术上下文。每对系数影响后续符号的概率模型，实际解码到频带末尾或 `ARITH_STOP` 后，再按非零系数读取符号位并定位下一声道。

### PCM 证据

设频谱索引为 `k`、带符号量化值为 `q`、本频带比例因子为 `s`。先计算 `X[k] = q × ∛|q| × 2^((s − 100) / 4)`，再用 2,048 点逆 FFT 及前后相位旋转完成 IMDCT，施加正弦窗并与上帧重叠。导出的 PCM 来自这条路径。

自测用两种方法核对。第一种从自写的系数清单直接求[余弦和与窗函数](mpegh-reference.md#位流与波形)，逐点比较编辑前后的媒体信号。第二种将已定位的共用语法交给 [FFmpeg 9.1 USAC 解码器](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/aac/aacdec_usac.c)，比较所有未经裁剪的 AU，包括预卷。任一路的绝对误差上限为 `1e-6`。导出外部片段时执行第二种核对。

| 自写素材 | 主 AU + 预卷 | 媒体点数 | 编辑起点 | 输出点数 | 直接公式最大误差 | USAC 最大误差 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| MHAS | 12 + 0 | 11,888 | 0 | 11,888 | 3.73×10⁻⁹ | 2.24×10⁻⁸ |
| mhm1 | 12 + 1 | 11,888 | 928 | 10,960 | 3.73×10⁻⁹ | 2.24×10⁻⁸ |
| mha1 | 12 + 1 | 12,288 | 1,024 | 11,264 | 3.73×10⁻⁹ | 2.24×10⁻⁸ |
| 变长频谱 MHAS | 2 + 0 | 2,048 | 0 | 2,048 | 1.85×10⁻⁹ | 5.59×10⁻⁹ |
| 重复短算术段 MHAS | 2 + 0 | 2,048 | 0 | 2,048 | 3.73×10⁻⁹ | 1.50×10⁻⁸ |
| 变长与短算术段交替 MHAS | 4 + 0 | 4,096 | 0 | 4,096 | 3.73×10⁻⁹ | 1.50×10⁻⁸ |

点数按每声道统计，误差上界覆盖左右两路。前三行沿用[双频主节目](mpegh-reference.md)，两条 MP4 轨的编辑均跳过首个主 AU。变长频谱的左右频带数依次为 3/18 和 49/2，包含非零比例因子差、双系数转义、频谱索引 801 和提前结束。另检查了非独立帧、TNS、共用 LTPF、非零混叠对称位和频谱截断的拒绝路径。

短算术段向量左右各有一个频带，左路第 0 个系数为 +1，比例因子为 188，右路频谱为零。其 USAC 投影共 48 位，右路算术段占 `[42, 45)`。[FFmpeg 9.1 算术解码](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/aac/aacdec_usac.c#L839-L928)预读 14 位后回退，[带边界检查的位读取器](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/get_bits.h#L204-L208)最多计到包尾后 8 位。此例需计到 59，停在 56 会把第 42 位误作 FAC 标志。脚本先完整检查原帧，仅当投影的算术段末端加 14 超过投影位数加 8 时，才为外部 USAC 对照包追加一个零字节。原始 MPEG-H 帧少一个字节或多一个零字节都会被拒绝。

这些结果覆盖自写声道对的频域解码与样本选择。FFmpeg 使用自身的概率表解码投影后的 USAC 帧。完整 MPEG-H 参考解码器对原流的接受程度、整机延迟、响度、交互、对象和 HOA 渲染仍待独立验证。
