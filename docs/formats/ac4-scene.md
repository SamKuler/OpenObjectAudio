# AC-4 声床、ISF 与动态对象的扬声器和双耳渲染

[`ooa.ac4_scene.render_objects`](../../python/ooa/ac4_scene.py) 将绑定了 OAMD 的直接编码信号或 A-JOC 信号混合到扬声器布局，也可显式选择[双耳输出](#双耳输出)。声床按角色路由，ISF 使用带符号的矩阵系数，动态点对象按房间坐标定位。Python 负责划分时间区间和衔接对象状态，C++ 负责声像计算、扬声器增益插值、PCM 混合与双耳卷积。此路径在宿主工作线程上分配内存，适用于离线处理和预渲染。

## 使用

渲染要求 `library.can_render_adm_allocentric()` 为真。根据对象来源，查询 `library.capabilities()` 中对应的能力并选择一种[绑定模式](ac4-oamd.md)。

| 输入 | 最低 ABI | 能力键 | 读取器 |
| --- | --- | --- | --- |
| 直接对象与 A-JOC 共用 QMF 时钟 | 1.75 | `ac4_direct_qmf` | `library.ac4_reader(direct_objects=True, direct_qmf=True, bind_oamd=True)` |
| 直接对象和独立 OAMD 子流 | 1.64 | `ac4_oamd` | `library.ac4_reader(direct_objects=True, bind_oamd=True)` |
| 直接对象、[单个独立 LFE](ac4.md#直接对象的独立-lfe) 和独立 OAMD 子流 | 1.102 | `ac4_direct_lfe` | `library.ac4_reader(direct_objects=True, bind_oamd=True, direct_lfe=True)` |
| A-JOC 干声重构和内嵌 OAMD | 1.65 | `ac4_ajoc_objects` | `library.ac4_reader(ajoc="objects")` |
| A-JOC 干湿声重构、内嵌 OAMD 和可选 LFE | 1.66 | `ac4_ajoc_wet` | `library.ac4_reader(ajoc="wet")` |
| [自适应 A-JOC](ac4-ajoc.md#自适应下混) 重构对象 | 1.72 | `ac4_ajoc_adaptive` | `library.ac4_reader(ajoc="adaptive")` |
| [自适应 Core](ac4-ajoc.md#自适应-core) 下混对象 | 1.73 | `ac4_ajoc_adaptive_core` | `library.ac4_reader(ajoc="adaptive_core", qin_order=True)` |
| [多组主节目](ac4-ajoc.md#多组主节目) | 1.132 | `ac4_ajoc_main` | `library.ac4_reader(ajoc="main", bind_slots=True)` |
| [含直接对象或声道组的主节目](ac4-ajoc.md#声道组与信号来源) | 1.133 | `ac4_main_groups` | `library.ac4_reader(ajoc="main", bind_slots=True, grouped_channels=True)` |

多组主节目的 PCM 已含各组 `sg_gain`。渲染器逐信号应用活动状态、对象增益与空间属性，再按目标扬声器相加。`channel_signal_mask` 标明的声道始终使用固定声床路由。每个声道组有自己的床实例，单声道绑定中置，目标为立体声时等幅送往左右扬声器。

ABI 1.131 的 `ac4_ajoc_substreams` 支持[同组多条 A-JOC 子流](ac4-ajoc.md#多条-a-joc-子流)的对象输出。各条子流可沿用组时序或分别给出更新时间。渲染器按输出信号编号延续各自的增益和位置过渡，独立 LFE 固定在第 0 路。

ABI 1.109 起，以下读取器可交付[信号槽位](../PYTHON.md#ac-4-信号槽位)。默认 `bind_slots=False` 沿用动态点对象和可选独立 LFE 的输出范围。

| 来源 | 附加能力 | 读取器 |
| --- | --- | --- |
| 直接编码，按子流声明顺序 | `ac4_direct_slots` | `library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True)`。床内或独立 LFE 均需 `direct_lfe=True` |
| 自适应 A-JOC Core，下混输入 | `ac4_ajoc_slots` | `library.ac4_reader(ajoc="adaptive_core", qin_order=True, bind_slots=True)`。四路及以上全频输入须显式选用 Qin 顺序 |
| A-JOC Full，上混重构行 | `ac4_ajoc_slots` | `library.ac4_reader(ajoc="wet", bind_slots=True)`。`ajoc` 也可选 `"objects"` 或 `"adaptive"` |

ABI 1.112 起，读取[分布床](ac4-oamd.md#分布床)还需 `ac4_distributed_beds` 能力。在上表的读取器或 `ac4_playback` 对应节目的配置中追加 `allow_distributed_beds=True`。

ABI 1.125 起，`library.can_decode_ac4_oamd_layout_trim()` 表示读取器支持[按扬声器布局选择 trim](ac4-oamd.md#按扬声器布局选择-trim)。下例按 5.1.4 的增益计算 A-JOC 同步帧文件中各路的峰值。

```python
import ooa
from ooa.ac4_scene import render_objects


def peaks(library, path):
    result = [0.0] * 10
    with library.ac4_reader(ajoc="objects", bind_slots=True, trim_layout="5.1.4") as reader:
        blocks = reader.decode(ooa.read_chunks(path))
        for audio in render_objects(library, blocks, layout="5.1.4"):
            for i, plane in enumerate(audio.planes):
                result[i] = max(result[i], max(map(abs, plane)))
    return result
```

每个输入编码帧对应一个 `RenderedBlock`，保留每路起点和样本数。输出为自有的 float32 平面。扬声器渲染延迟和尾长均为零。解码器本身的预读由[直接对象的重采样](ac4.md#输出时钟)或[共用的 QMF 处理](ac4-ajoc.md#qmf-时钟与边界)决定。提前停止迭代时，可调用生成器的 `close()` 释放渲染器。

动态点对象和声床可选 `2.0`、`5.1`、`5.1.2`、`5.1.2-top-front`、`5.1.4`、`5.1.6`、`7.1`、`7.1.2`、`7.1.4`、`7.1.6`、`9.1`、`9.1.2`、`9.1.4` 和 `9.1.6`。输出顺序沿用对应的[场景渲染器](../PYTHON.md)。例如 5.1.4 依次为左、右、中、LFE、左环绕、右环绕、左前上、右前上、左后上、右后上。动态点对象只送到全频扬声器。`block.lfe_first` 为真时，第 0 路随增益和活动状态更新，只送到 LFE 平面。立体声布局舍弃这一路。A-JOC 与[直接对象的独立 LFE](ac4.md#直接对象的独立-lfe)走同一条路径。

[直接对象测试](../../tests/ac4_direct_lfe.py)在 2.0、5.1 与 7.1.4 上逐样本核对一路 −6 dB 的 LFE 和分处前墙左右两角的两个对象。LFE 平面为第 0 路乘其增益，左右平面随对象互换，其余扬声器静音。全频平面与省去 LFE 的对照流逐值相同。5.1 的节目切换测试在播放另一节目期间将原节目 LFE 增益从 −6 dB 渐变到 0 dB。切回时已过 512 个采样点，`render_playback` 继续余下的渐变，输出与单独渲染该节目逐值相同。

## 双耳输出

Python SDK 的 `render_objects` 和 `render_playback` 接受 `layout="binaural"`。此选项使用 OOA 的 7.1.4 虚拟扬声器监听规则，要求 48 kHz 解码输出和 `scene_binaural` 能力。滤波器名称及长度可由 `library.binaural_filters()` 查询。

```python
from ooa.ac4_scene import render_objects

with library.ac4_reader(ajoc="adaptive", bind_slots=True, trim_layout="7.1.4") as reader:
    for block in render_objects(library, reader.decode(chunks), layout="binaural",
                                binaural_filters="oar-direct", binaural_block_samples=128):
        left, right = block.planes
        consume(block.start_sample, left, right)
```

对象更新在 7.1.4 上计算逐样本增益，声床与 ISF 沿用[该布局的静态路由](#声床与-isf-路由)。需要按布局应用 trim 和 balance 时，读取器选择 `trim_layout="7.1.4"`。每个角色对应一个虚拟扬声器，物理阵列参数 `bed_arrays` 仅用于扬声器输出。

各路按标签直接送入[场景双耳渲染器](../rendering.md#双耳输出)对应的虚拟方向，LFE 位于正前方、仰角 −30°。liboar 使用三阶 Ambisonics 和双耳响应卷积。默认滤波器为 `oar-ambient`，另有 `oar-direct` 和 `oar-reverberant`。听者面向正前方。[码流耳机参数](ac4-oamd.md#耳机参数)仅作语法解析，近场、远场、逐对象旁通和跟踪开关等指令的执行仍待实现。

### 双耳时钟与节目切换

设 `binaural_block_samples` 为 B（默认 256），收集卷积块产生 D = B − 1 个采样点的延迟。B 遵循场景渲染器的 32–16384 限制，D 还须小于或等于每个解码块的长度。120 fps 的 48 kHz 节目每帧 400 点，最大可选 B = 401。

对长度 N 的编码帧，取当前双耳输出的区间 `[D, N)`，再接上下一块的 `[0, D)`。段末和流尾从渲染器排空结果中补齐这 D 点，按节目时长截去其余响应。序号 0 的拼接清空上一段滤波历史，1020 回绕到 1 时保留历史。每块的 `delay_samples=0` 表示收集延迟已经补偿，`filter_tail=False`，滤波器响应自身的到达时间差保留在波形中。

双耳输出额外预读一个编码帧，多节目时额外预读一个公共区间。若还开启[对象更新提前](#对象更新对齐)，两项预读相加。每个节目独立保留滤波历史，选回时输出与连续渲染该节目的对应区间一致。

## 声床与 ISF 路由

`render_objects` 和 `render_playback` 按 `block.slots` 区分静态信号和动态点。渲染静态槽位（含槽位表中的独立 LFE）需要 `oamd_render`。原生入口 [`ac4_slot_gains`](../../src/api/native.cpp) 接收完整槽位表，返回指定静态信号在各扬声器上的单位增益向量。声床折叠只考虑同一 `bed_instance` 的角色。例如折叠到 5.1 时，同一声床的环绕与后环绕各乘 1/√2。若两对信号分属不同声床，则环绕保持单位增益，后环绕乘 1/√2。

具名预设为每个输出角色提供一路逻辑声道。`block.distribute_bed_channels` 为真时，声床沿用以 [TS 103 448 §5.2.5 表 6](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=30) 为基础的路由矩阵。例如立体声的左、右声道各接收 1/√2 的中置信号。5.1.4 的左前上、左后上声道各接收 1/√2 的 Tsl 信号（表中的 Tl）。同一角色接入多只物理扬声器时，可在[分布床阵列](#分布床阵列)中指定各成员增益。

ISF 另需 `isf` 能力，按格式、环和环内序号取 [TS 103 190-2 附录 A.2.1 矩阵](../../src/renderers/oamd_isf.cpp)的一行。与输出标签精确匹配的布局有 `2.0`、`5.1`、`5.1.2`、`5.1.4`、`7.1`、`7.1.2` 和 `7.1.4`。其中 `5.1.2` 和 `7.1.2` 的高度扬声器位于侧上方。矩阵的 LFE 输出为零。缺少匹配矩阵时（如 `5.1.2-top-front`、`9.1.6`），渲染器在输出该段首块前抛出 `ooa.Error`（`unsupported`），即使同块还含动态点。

静态信号的目标向量为 `T = gain × 单位增益向量`，停用时为零。`sample_offset`、`ramp_samples` 与动态点共用[逐样本过渡](#样本时钟与打断)。负系数使用反相的源 PCM 和正幅度包络，同一路的负系数共用一份反相样本，保留大于 1 的系数和相消关系。以下坐标、锚定、分区、吸附、发散和宽度只作用于动态点。

### 分布床阵列

[TS 103 190-2 §6.3.9.2.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=184) 用分布标志允许声床对象分配到多个声道。阵列成员和校准系数由宿主提供。Python 的 `render_objects` 与 `render_playback` 采用以下 OOA 分配规则，C 入口 `ac4_slot_gains` 仍返回预设的逻辑路由矩阵。

```python
from ooa.ac4_scene import render_objects

arrays = {"surround_right": (0.6, 0.8), "surround_left": (0.8, 0.6)}
with library.ac4_reader(ajoc="adaptive", bind_slots=True, allow_distributed_beds=True) as reader:
    for audio in render_objects(library, reader.decode(chunks), layout="5.1", bed_arrays=arrays):
        for (role, member), plane in zip(audio.members, audio.planes):
            consume(role, member, plane)
```

`bed_arrays` 的键使用预设中全频扬声器的 `Speaker.name`。每个值按成员编号给出至少两个非负线性幅度，向量的二范数须在 1 的相对误差 `1e-6` 内。零系数允许单独静音该成员的分布床信号。校准在迭代开始时确定，所有节目共用。省略该参数或传空映射时，渲染器沿用原有输出和单次混音。

提供非空映射时，返回的 `Ac4ArrayBlock` 继承 `RenderedBlock`。`members[i]` 是平面 `planes[i]` 的 `(角色名, 成员编号)`。先按预设顺序列出各角色的 0 号主扬声器，再按同一角色顺序附加各阵列的 1、2、… 号成员。上例的前六路沿用 5.1 的顺序，随后是 `("surround_left", 1)` 和 `("surround_right", 1)`。映射插入顺序、分布标志和节目切换均保持这份通道表。

对已配置的逻辑角色，令 `B` 为按原有折叠矩阵和逐样本增益求和后的声床贡献，`P` 为同一路上的动态对象和 ISF 贡献。当该块的 `distribute_bed_channels` 为真时，先分开混合两类信号，再用宿主增益 `gₖ` 分配声床。

```text
Y₀ = P + g₀ × B
Yₖ = gₖ × B      (k ≥ 1)
```

该约定保持单独声床信号的各路数字功率之和。听音位置的声压还取决于物理布置、相位和房间响应。未配置的角色、LFE 与 LFE2 沿用原路由。分布标志关闭时，主扬声器接收原混音，附加平面静音。标志与解码 PCM 块同步，`oamd_advance_samples` 只移动带时刻的对象更新。跨块斜坡继续按原时间线插值，分布许可的切换在块边界直接生效。

## 坐标与增益

[ETSI TS 103 190-2 V1.3.1 §6.3.9.8.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=191) 规定了房间坐标。OOA 将左右、前后两轴以房间中心为原点展开到 ADM 扬声器立方体，保留有符号的高度。

| AC-4 房间坐标 | ADM Cartesian |
| --- | --- |
| 左墙 0，右墙 1 | `X = 2x − 1` |
| 前墙 0，后墙 1 | `Y = 1 − 2y` |
| 地面 −1，主平面 0，天花板 1 | `Z = z` |

活动点的纵深由读取器依次处理 [warp](ac4-oamd.md#前后坐标变换) 和[分层前后平衡](ac4-oamd.md#分层前后平衡)。屏幕映射、吸附与扬声器声像直接使用 `object_updates[i].y`。公共或逐对象[耳机设置](ac4-oamd.md#耳机参数)只影响位流解析。

读取器将 trim 计入每次更新的 `gain`，随目标向量一起做[逐样本过渡](#样本时钟与打断)。指定 `trim_layout` 后，码流省略 trim 声明时使用该布局的默认衰减。省略选项时沿用[布局无关的自定义 trim](ac4-oamd.md#布局无关的自定义-trim)。`render_objects` 和 `render_playback` 要求每个指定了 `trim_layout` 的块与扬声器布局一致，双耳使用 7.1.4。布局冲突会在该块的更新参与混音前抛出 `ValueError`，包括提前生效和未选节目的更新。

目标向量为 `T = gain × P(X,Y,Z)`，其中 `gain` 是读取器给出的线性幅度，停用对象的目标向量为零。`P` 由 [libooa 的 allocentric 点声像算法](../rendering.md#adm-cartesian-坐标)计算，依据 [ITU-R BS.2127-1 §7.3.10、§11.2](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I)。现有布局的最低层为主平面，负高度落到该层。多个对象对同一扬声器的贡献按幅度相加，输出可超过满刻度。

## 屏幕锚定

ABI 1.91 用 `bind_anchors=True` 同时读取[屏幕与距离参数](ac4-oamd.md#屏幕锚定与距离)、宽度、发散和分区。播放屏幕用中心点和相对房间的宽高指定。屏幕须完全位于前墙内，宽高均为正。只需调整声像时，可直接向 `render_objects` 或 `render_playback` 传入 `screen`，默认值为 `Ac4Screen(0.5, 0, 1, 1)`。

ABI 1.129 起，`library.can_decode_ac4_oamd_screen_trim()` 表示读取器可[按播放屏幕计算 trim](ac4-oamd.md#按播放屏幕计算-trim)。同时指定 `bind_anchors=True`、`trim_layout` 和 `trim_screen`，读取器计算对象增益，渲染器沿用相同的屏幕计算声像。要明确选用整面前墙，传入 `trim_screen=Ac4Screen()`。

```python
from ooa.ac4_scene import Ac4Screen, render_objects

screen = Ac4Screen(origin_x=0.5, origin_z=0.25, width_ratio=0.75, height_ratio=0.5)
with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_anchors=True,
                        trim_layout="5.1.4", trim_screen=screen) as reader:
    for audio in render_objects(library, reader.decode(chunks), layout="5.1.4"):
        consume(audio.planes)
```

`Ac4Block.trim_screen` 保存该节目的配置。`render_playback` 为各节目沿用各自的屏幕。显式传给渲染器的 `screen` 须与每个已配置的 `trim_screen` 一致。冲突在更新参与混音前抛出 `ValueError`，包括预读区间和未选节目。更换屏幕需新建读取器并预卷。

令屏幕系数为 f、纵深指数为 a。f 为零时直接使用房间坐标和原吸附标志。f 为正时关闭吸附，按 [TS 103 448 §5.1.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=16) 在 AC-4 坐标中计算目标位置。

```text
t = f × (1 − yᵃ)
x′ = (1 − t) × x + t × ((x − 0.5) × width_ratio + origin_x)
z′ = (1 − t) × z + t × (z × height_ratio + origin_z)
```

纵深 y 保持原值。前墙处 t=f，后墙处 t=0。纯水平布局只映射 x。带高度声道的布局在屏幕映射后处理分区。若 `elevation=False`，按 [§5.1.3.2 及表 5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=18) 移除高度扬声器并将对象中心 Z 设为 0，再计算发散和宽度。该修正也适用于无屏幕锚定的旧宽度入口。1.90 仅移除扬声器，原高度仍能改变扩展源的水平权重。读取器交付屏幕映射前的坐标。距离系数保留在元数据中，距离引起的增益和延时由宿主另行决定。

[扬声器测试](../../tests/ac4_anchors.py)使用有声对象核对屏幕缩放、禁用高度、距离复用和分片节目切换。

## 扬声器分区与吸附

用 `library.ac4_reader(direct_objects=True, bind_oamd=True, bind_zones=True)` 或 `library.ac4_reader(ajoc="adaptive", bind_zones=True)` 保留[分区属性](ac4-oamd.md#扬声器分区)。C 宿主可用 `ac4_point_gains` 单独计算目标向量。该入口随 ASF 提供，支持上述十四种扬声器布局。Python 的整段 PCM 渲染还需要场景渲染器。

分区按 [TS 103 190-2 V1.3.1 附录 A.4](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=215)划分。立体声对所有区域码都保留 L、R。其余布局先按下表筛选，再由 `elevation=False` 排除全部高度扬声器。

| 区域码 | 可用扬声器 |
| --- | --- |
| 0 | 全部全频扬声器 |
| 1 | 排除后区。5.x 排除 ±110° 环绕，7.x 与 9.x 排除 ±135° 后环绕 |
| 2 | 排除侧区的 ±90° 平面扬声器，5.x 保留所有全频扬声器 |
| 3 | 中置和后区 |
| 4 | 屏幕区的左、右、中置 |
| 5 | 侧区与后区 |
| 6 | 镜框区（Proscenium）。屏幕区加上布局内的 U±045。带前宽声道的 9.1 系列布局还按系统 H 的约定纳入 M±060 |

7.1.4、7.1.6、9.1.4 和 9.1.6 的前上方使用 U±045 标签。5.1.4 和前上方 5.1.2 使用 U±030。排除侧区后，7.1 的中点由中置承担一半功率，左右后环绕各承担四分之一。计算时在可用扬声器上重新建立插值网格，避免声源恰好位于禁用声道时丢失能量。

`snap=True` 使用 OOA 的实际扬声器吸附规则。在上述 Cartesian 坐标中选欧氏距离最近的可用扬声器，目标增益全部交给该路。距离平方相差至多 32 倍双精度机器精度时按输出顺序选择。吸附后的目标仍遵循原过渡时长。[TS 103 448 的可选渲染器](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=16)使用虚拟吸附点，两种规则的声像可能不同。

指定 `trim_layout` 的读取器和扬声器增益入口共用[吸附选择器](../../src/ac4/snap.hpp)。[吸附目标的 trim](ac4-oamd.md#按吸附目标计算-trim) 已包含在更新的 `gain` 中。立体声的前墙中心点与左右扬声器等距，吸附到左扬声器后中置调节权重为零。屏幕锚定会取消吸附，仍依照[屏幕映射](#屏幕锚定)处理坐标。

## 水平发散

在对象读取器上指定 `bind_divergence=True`，同时保留[分区和发散属性](ac4-oamd.md#发散属性)。C 宿主调用 `ac4_divergence_gains`。在现有房间点声像算法上，按 [TS 103 448 §5.2.4 伪码 15](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=29)计算两个横向分开的点。

1. 在 AC-4 坐标上取间距 `d = min(divergence, 1 − 2|x − 0.5|)`，两点都在左右墙以内。
2. 在相同的可用扬声器网格上，分别计算 `x − d/2` 和 `x + d/2` 的增益，纵深与高度保持原值。
3. 两个向量逐通道相加，按二范数归一，再乘对象线性增益。已有的增益斜坡从前一个实际值过渡到这一目标。

例如 5.1 的前墙中心点从中置起步。发散为 1 时，左右各得 1/√2，中置静音。贴墙或发散为零时沿用单点路径。开启吸附时按[第 5.1.4.2 节](https://www.etsi.org/deliver/etsi_ts/103400_103499/103448/01.01.01_60/ts_103448v010101p.pdf#page=19)优先吸附，最近扬声器沿用 OOA 的距离规则。

## 对象宽度

ABI 1.90 的 `bind_width=True` 同时开启分区与发散。C 宿主调用 [`ac4_width_gains`](../HOST_API.md#ac-4-的对象信号和更新)。[原始宽度](ac4-oamd.md#对象宽度)按 X、Y、Z 顺序交付。OOA 将它们分别映射为 Cartesian 的 width、depth、height，取值直接使用 0 至 1 的比例。

1. 先筛选可用扬声器。启用吸附时由最近的扬声器承担全部增益。独立 LFE 沿用专用通路。
2. 其余对象用 [allocentric 扩展源](../rendering.md#adm-cartesian-坐标)计算增益。三轴为零时沿用点源路径。有水平发散时两个位置分别使用相同的三轴尺寸，合并后再归一化。
3. 分区后仅保留前墙的上下两排扬声器时，扬声器覆盖 X、Z 两轴。按 [ITU 参考实现](https://www.itu.int/dms_pub/itu-r/oth/0a/07/R0A0700003E0001ZIPE.zip)，有效尺寸计算保留高度项，边界衰减按两个变化轴选择二维公式。此时尺寸与衰减采用不同的维度判据。
4. 对每次更新先计算目标向量。过渡在扬声器增益域进行，后续 AU 可以继续上次的斜坡或在新更新处打断。

[位流与混音测试](../../tests/ac4_width.py)覆盖径向与分轴编码、分片节目切换、垂直平面、A-JOC 两段历史及有源波形。[C11 宿主](../../tests/ac4_host.c)核对短块重试、跨帧持有和独立网格积分。[数值范围](../VALIDATION.md#abi-190-的对象宽度与向量码本)按解码与空间处理分别记录。

## 样本时钟与打断

[§6.3.9.3](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=185) 给出更新时间和过渡长度。对每个 `signal_index`，取 `B = block.start_sample + sample_offset`、`D = ramp_samples`。OOA 采用以下逐扬声器插值约定，`A` 表示前一采样点 `B − 1` 的增益向量。

```text
n ≥ B
u(n) = min(1, (n − B + 1) / (D + 1))
G(n) = (1 − u(n)) A + u(n) T
```

零长更新在 B 生效。其余更新在 B 开始，在 B + D 到达目标。更新间隔跨越 AU 时继续原渐变，到达目标后保持。新更新提前到达时，先求出上一采样点已达到的扬声器增益向量，再从该向量向新目标过渡。

A-JOC Full 解码器已按[矩阵插值规则](ac4-ajoc.md#干声矩阵和内嵌-oamd)在 QMF 时隙内重构信号。此处的 `ramp_samples` 仅控制对象位置与增益在扬声器之间的过渡，单位是输出采样点。

动态点的渲染分两步。支持分区的库使用 `ac4_point_gains` 计算单点目标向量，有发散时使用 `ac4_divergence_gains`，有宽度时用 `ac4_width_gains`，有屏幕锚定时用 `ac4_anchor_gains`。旧库在独立时间线上以 `adm_cartesian="allocentric"` 渲染单位样本，取得无约束点的目标向量。随后，场景渲染器按扬声器标签路由，用 DirectSpeakers 增益渐变把 AC-4 对象 PCM 混入输出。每个对象的历史仅含两个增益向量及其起止时刻。连续打断保持同样的状态规模。

一次迭代使用采样时刻连续、epoch、采样率、信号数和 `channel_mode` 固定的已绑定块。纯信号块、时间线中断或连续片段内的节目 ID、槽位变化触发 `ValueError`。迭代开始和 `sequence_counter == 0` 的拼接点重新建立静态路由，从静音起步，首条更新前保留静音时长。普通独立帧以及序号 1020 回绕到 1 时延续历史。

### 对象更新对齐

`render_objects` 和 `render_playback` 的 `oamd_advance_samples` 以 PCM 输出采样点为单位，默认值 0 沿用上式。[Part 2 的更新时刻](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=98)由 `sample_offset` 与 `32 × block_offset_factor` 相加得到。读取器将总偏移计入每条更新的 `sample_offset`。若测得更新相对 PCM 晚 A 点，渲染器按 B − A 激活目标，保留过渡长度。输入的 `Ac4Block`、PCM 样本及时间戳均保持原值。

```python
with library.ac4_reader(ajoc="adaptive") as reader:
    blocks = reader.decode(ooa.read_chunks("adaptive.ac4"))
    for audio in render_objects(library, blocks, layout="5.1.4", oamd_advance_samples=1024):
        consume(audio.planes)
```

[独立对照](../../tools/ac4_interop/README.md#固定参考版本的结果)中，帧率索引 13 的参考解码器音频延后 2,337 点，对象更新延后 1,313 点。将两侧音频对齐后，提前 1,024 点可以复现该参考的相对时序。这个实测值只适用于该组配置，其他时钟需分别测量。

提前量须为非负整数，至多等于对应节目的最短音频块长度。`render_objects` 遇到正值时额外读取一个音频块。下一块偏移小于 A 的更新在本块末尾生效，恰好等于 A 的更新在下一块首点生效。流首和序号 0 的拼接边界保留已开始的过渡进度，更新只作用于本段。最后一块照常交付。

### 多节目的提前量与切换

`render_playback` 可为全部节目设置同一个整数，也可传入按呈现 ID 索引的映射。省略的 ID 取 0。键须为已登记的呈现 ID，目录中的位置可以逐帧变化。每路单独推进声像和增益，未选中的节目也保留过渡进度。以下预读示例使用扬声器输出，[双耳输出](#双耳时钟与节目切换)另加一个公共区间。下例的 `measured_samples` 来自宿主对两个节目的独立测量。

```python
from ooa.ac4_scene import render_playback

modes = {33: dict(ajoc="adaptive", hfr=True),
         1: dict(direct_objects=True, bind_oamd=True, hfr=True)}
with library.ac4_playback(modes) as playback:
    audio = render_playback(library, playback.decode(chunks), layout="5.1.4",
                            oamd_advance_samples={33: measured_samples[33], 1: measured_samples[1]})
    for block in audio:
        consume(block.start_sample, block.planes)
```

[多节目读取器](../HOST_API.md#ac-4-多节目切换)按公共区间交付完整编码帧。若各节目提前量都为零，渲染器逐区间读取。任一路取正值时，渲染器额外预读一个公共区间。该区间已包含每个节目的下一音频块。举例来说，在 [120000/1001 fps 连续传输](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=110)下，四片 A-JOC 一个编码帧占 1,601 或 1,602 点，同一时段内直接对象有四个各占 400 或 401 点的整帧。各自的提前量上限分别为 1,601 与 400 点。渲染预读独立于解码器的 `lookahead_access_units`。

`playback.select(id)` 作用于读取器下一次交付的区间。已预读区间保留原 `selected_id`。例如开启预读时，收到第一个区间的首块后再调用 `select`，最早从第三个区间输出新节目的 PCM。需要在指定区间切换时，宿主可在读取该区间前调用 `select`。输出沿用所选节目的音频块边界。双低频的两条增益更新随所属节目一起提前，[分布床阵列](#分布床阵列)的启用标志仍随原 PCM 块切换。

直接使用 `playback.decode(chunks)` 作为输入时，开启预读的渲染器在输出最后一个公共区间的首块前，已将读取器推进到 `ooa.END`。此时调用 `playback.select(id)` 会抛出 `ooa.Error`，其 `status_name` 为 `"invalid_state"`。捕获异常后继续迭代渲染输出，仍可按该区间原有的节目选择取完余下的 PCM。各路提前量均为零时，读取器在末区间首块输出后仍可接受选择请求，已交付区间的选择保持原值。

[逐样本测试](../../tests/ac4_scene.py)以两个独立的增益序列复算四片 A-JOC 和直接对象的输出。自写向量分别提前 1,024 与 97 点，覆盖公共区间前后各一采样点的边界、过渡打断、序号 0 拼接和节目切回。另以 5.1 声床核对两路低频各自的有效增益和分布许可切换时的阵列输出。

### 跳转与连续性

独立 AU 可重新启动信号解码。若要逐样本重现连续渲染，从节目起点或最近的序号 0 拼接点开始，使用 `preroll=0` 让渲染器消费全部预卷更新，再按目标时刻裁切扬声器输出。仅在能确认各对象的旧过渡均已收敛、解码与重采样历史也已恢复时，才可改用更晚的起点。

连续打断会把上一次的增益带进下一次过渡。例如每秒 120 帧、每次更新采用 2,048 点斜坡，反复激活同一目标后，早期状态的影响仍可能超过 3,200 点。单次过渡的最大时长无法确定整个节目的预卷长度。

## 证据与范围

[自写同步帧测试](../../tests/ac4_scene.py)从编码频谱和独立 OAMD 子流开始，在十四种布局上逐平面、逐样本核对角点定位、等功率分配和动态点电平。30000/1001 fps 的不等长 AU 覆盖跨帧渐变、连续打断、停用和中途开始时的静音前缀。120 fps 的 40 个 AU 连续切换 280 个位置，每次指定 2048 点渐变，使用独立的三轴等功率公式和逐点递推核对 5.1.4 的十路 PCM。

[A-JOC 宿主测试](../../tests/ac4_ajoc_host.py)在启用场景渲染的构建中将 17 个重构信号送入 5.1.4。第 0 个对象以 −6 dB 送至左前上，第 16 个以单位增益送至右环绕，中间 15 个对象停用。测试逐样本检查这两路的增益及其余八路的静音。

[自适应测试](../../tests/ac4_adaptive.py)从 16 路全频输入和 LFE 重构 18 个信号，分别检查 5.1.4 左前上方的干湿声、右后方的纯湿声和低频输出。首帧继承下混时序，后两帧沿用上混属性，逐点核对增益和其余端口的静音。

[发散测试](../../tests/ac4_divergence.py)覆盖居中、近墙限幅、吸附解除、分区、时间复用和上下混状态独立性。

[分层平衡测试](../../tests/ac4_anchors.py)以五个高度的直接对象核对方向和位移，另测屏幕投影、逐更新豁免、跨帧过渡和四分片 A-JOC。在 5.1.4 上，监听层向后、顶底层向前的满幅控制将自适应 Core 的点送至左环绕，Full 的两个点分别送至左前上和禁用高度后的右前。独立低频与对象 PCM 保持原值。[混合信号对照](../../tests/ac4_scene.py)在同帧的两个动态点之间插入 L/R 床与跨子流的 SR3100。启用 balance 和 trim 前后的差分只含两个点的位移与衰减。

[分区测试](../../tests/ac4_zones.py)覆盖十四种布局、屏幕与环绕分配、等距吸附、单路静音边界和跨 AU 打断。另以同一组自适应 A-JOC 输入区分下混和上混的区域码，核对直接 LFE 通路。

[混合场景测试](../../tests/ac4_scene.py)在 5.1 核对同床与跨床折叠，在 5.1.4 核对直接编码的点、床、LFE 交错排列和空更新帧，以及 A-JOC Full 的 17 路全频信号与独立 LFE。自适应 Core 另测等宽拼接时的路由重建和 QMF 预读。分布床向量在直接编码和自适应 Full 下交替切换标志，核对 2.0 与 5.1.4 的逐样本增益、跨帧渐变以及与标志清零时的 PCM 一致性。启用阵列后，另核对两成员与三成员的混音、ISF 反相系数的隔离，以及共用音频的两个 A-JOC Core 节目。两个节目在每帧的两片中交换目录顺序，切回时按 1,536 点过渡的当前进度输出。

[SR15.9.5.1 的 30 路输入](ac4-oamd.md#全频信号上限)按相同的环与环内序号投影。[场景测试](../../tests/ac4_scene.py)在 31 路 A-JOC Full 中只激活 Z1 和独立 LFE。5.1.4 的四只上层扬声器等量接收 Z1，低频扬声器只接收 LFE。512 点增益过渡跨越两个 400 点编码帧。

ISF 的逐样本对照还使用 SR3100 到立体声，覆盖跨子流直接编码和 A-JOC 的 `adaptive_core`、`wet`、`adaptive`。测试在自写码流的解码块中插入单位脉冲，核对左声道 M2 系数大于 1、M3 系数为负、`−2M1 + M2 + M3` 相消和 512 点过渡，绝对误差限为 `2e-7`。[C 宿主测试](../../tests/ac4_host.c)另查 SR3100 到 5.1 的指定矩阵系数和 LFE 零列。

[双耳测试](../../tests/ac4_scene.py)将自写点对象的跨帧移动按独立增益公式展开为声道床，按角色一次送入同一双耳后端，核对三套滤波器的左右耳 PCM。另以脉冲核对回绕和拼接，用 A-JOC 核对 ISF、低频和不同分片率的节目切换。此对照检验 OOA 路由和时钟，外部耳机渲染器与听感仍需独立验证。

`ajoc="core"` 返回静态下混声道 PCM。对象优先级仅供宿主读取。对白增强、响度归一化和 DRC 在此路径范围之外。房间映射与过渡曲线是 OOA 自有约定，商业渲染器等价性仍待独立参考验证。
