# ADM/BW64 读取、写出与渲染

`adm_direct_polar_v1` 将多轨 PCM、ADM 场景和 CHNA 轨道关联编译为拥有型场景帧。C11 宿主可通过 `libooa` 的 [C ABI 1.4](../HOST_API.md#admbw64-的-c-接口)读取，C++20 宿主可使用独立实验性 SDK 中的 [adm_reader.hpp](../../include/ooa/adm_reader.hpp)。两个接口使用同一读取器和场景时间线。同一 SDK 的 [adm_writer.hpp](../../include/ooa/adm_writer.hpp) 写出一个明确子集，见[写出](#写出)。[adm_serial.hpp](../../include/ooa/adm_serial.hpp) 逐帧读取 S-ADM 元数据，PCM 由宿主另行交付，见[S-ADM 帧序列](#s-adm-帧序列)。

## 输入 profile

| 内容 | 已实现范围 |
| --- | --- |
| 容器 | BW64、RF64、RIFF/WAVE；声明范围、ds64 替代尺寸、奇数补齐、尾置元数据及 64 位定位 |
| PCM | 小端有符号 16、24、32 位整数与无符号 8 位整数，WAVEFORMATEXTENSIBLE 中有效位可少于字宽；IEEE float 32、64 位（WAVE_FORMAT_IEEE_FLOAT 或 EXTENSIBLE 浮点子格式，有效位等于字宽）；完整 KSDATAFORMAT GUID 与合法扩展尾 |
| 元数据 | AXML 与 CHNA；无 AXML 时可由 CHNA 和固定 common definitions 唯一建立的场景 |
| XML | 明确的 EBUCore、ituADM 与裸 audioFormatExtended 入口；命名空间与有效字段按所在路径解释，原始 AXML 字节完整保留 |
| 轨道关联 | UID → AC，以及 UID → AT → AS → AC；实际 PCM 轨号来自 CHNA；允许跨 UID 复用物理轨 |
| 呈现 | 显式 programme 或默认最小数值 ID；无 programme 时选择根对象；complementary 组默认选择组根，宿主可选择其他成员；programme／content 激活的 alternativeValueSet |
| 点对象 | polar 或 Cartesian 位置，距离不限于 1；width/height/depth 尺寸；polar 块的 channelLock、objectDivergence、zoneExclusion、screenRef 与 screenEdgeLock；diffuse（渲染器去相关）；对象/块增益、静音、分数时间、普通运动及 jump 插值 |
| DirectSpeakers | polar 位置与 bounds（含 screenEdgeLock），或不带 bounds 的 Cartesian 位置；原序标签、最近 common pack、LFE 频率信息；块内固定路由，增益块内固定或按 BS.2076-3 的 jumpPosition 渐变 |

AXML 按声明的 BS.2076 版本解释已实现字段，省略版本按第 0 版读取。第 0、1 版支持经典 PCM 轨道关联及 Objects 块的线性增益。第 2 版增加对象 gain、mute、positionOffset、AVS、headLocked、块级 headphoneVirtualise、DirectSpeakers 块的 gain 与 importance，以及增益单位和长格式分数时间。直接 UID → AC 关联从第 2 版开始。第 3 版支持分数形式的短 interpolationLength，以及 DirectSpeakers 的显式 cartesian 标志和 jumpPosition。Objects 与 DirectSpeakers 的位置可用 X/Y/Z 描述，坐标本身决定坐标系，显式 cartesian 标志须与之一致。[BS.2076 各版本](https://www.itu.int/rec/R-REC-BS.2076/en)

打开文件时按字段的所有者、所在位置和声明版本检查 AXML。出现在较早版本的上述字段，即使取中性值，也会产生带来源位置的 XML 错误。对版本合法的处理字段，按所选节目判断能否渲染。CHNA 补入的直接 AC 关联在选中轨道时检查 AXML 版本；只有 CHNA 的输入按容器规则分配。[BS.2088-2](https://www.itu.int/rec/R-REC-BS.2088-2-202511-I/en)

PCM 转换采用二次幂归一化。8/16/24 位整数可以精确表示为 float，32 位整数的低位按 float 精度舍入。8 位字为以 128 为零点的偏移二进制。有效位少于字宽时，样本在字内高位对齐，低位填充位不携带信号，读取时清零后按字宽换算，因此 20 位样本以 2^−19 为步长。IEEE float 样本保持原值，可以超出满幅；64 位样本舍入为 float。含无穷大或 NaN 的样本在读取时返回 `corrupt`，逻辑位置不变。元数据给出容器字宽、`sample_format`（整数或浮点）与有效位；`audioTrackUID` 的 `bitDepth` 可以等于字宽或有效位。字宽 20 位、压缩 PCM 载体及浮点的非满字有效位仍返回 `unsupported`。

输入需要可定位的流。普通合法 WAV 缺少所需 ADM 关联时返回 `unsupported`；显式空 AXML 返回 XML `invalid_data`。无 AXML 且存在尚未解释的 bxml/sxml 时，返回未支持的元数据载体。有效 AXML 可与独立的其他 XML 区块共存。

## 源身份与呈现选择

每个输出元素保存 programme/content 上下文、完整对象路径、相同引用的出现序号、pack 实例和槽、channel ID、UID、CHNA 原始行与物理轨号。一个对象可以同时拥有自己的音轨和子对象；每条被选择的路径分别建立元素。共享定义保持一次存储，元素与 PCM 轨的数量独立。

绑定按 pack 槽、channel 与 UID 的 pack 祖先关系求解。经典 PCM 路径要求 `AT_yyyyxxxx_01` 与实际引用的 `AS_yyyyxxxx` 具有相同的类型和编号；每个 PCM stream 关联一个 track format。同一 track format 可由多个 UID 使用。完整实例交换属于同一分配，改变立体声实例内的左右轨分组可能产生多个解。无解、歧义和搜索工作量超限分别提供诊断。

`AT_00000000_00` 标记尚未分配的物理轨。其原始 CHNA 行、UID 与轨号保留，自动分配跳过这条记录；节目显式选择该 UID 时返回带行号的绑定错误。只有未分配记录的 CHNA 产生按源时长读取的空场景。对象中的 `ATU_00000000` 则占用一个明确的静音槽。全零 CHNA 存储槽属于预留容量。[BS.2076-3 §6](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en)

列出 `audioComplementaryObjectIDRef` 的对象是一组互斥对象的默认成员（BS.2076-3 §5.6.3），组内其他成员按原序排在其后。不作选择时呈现默认成员；打开时可为每组选择另一个成员（C 接口为 `ooa_adm_config.complementary_objects`，C++ 为 `AdmReaderOptions::complementary_objects`），组内其余成员连同其下的对象与音轨都不进入呈现。选择不在任何组内的对象、在同一组内选择两次、选中的成员不在所选呈现之内，以及一个对象属于两个组，打开时分别返回参数错误或 `invalid`。元数据列出呈现到达的每个组：成员（默认在前）与实际呈现的成员（C 接口为 `adm_complementary_group`）。

programme 或 content 以 `alternativeValueSetIDRef` 激活对象的 `alternativeValueSet`（BS.2076-3 §5.6.5，第 2 版起）。激活只作用于该 programme，或该 content 之下的路径；同一对象在一个呈现中被激活多于一组、引用不在所列对象之内的组，返回 `invalid`；被互补选择剪去的对象上的组保持未激活。每条路径先用激活组中写明的值替换对象值，再检查该路径是否可渲染。省略的参数沿用对象值。支持 `gain`（线性或 dB）、`mute` 和 `audioObjectInteraction`。初始增益按生效的 `gainInteractionRange` 限定。对象缺少 `interact=1` 时，第 3 版将显式交互元素判为 `invalid`，早期版本忽略该元素。`audioObjectLabel` 只作描述。生效的 `headLocked` 与各坐标的 `positionOffset` 须为零，启用的位置交互范围须允许初始偏移为零。例如，AVS 中的 `headLocked=0` 可以覆盖对象的 `headLocked=1`；同一对象在其他 content 路径上仍可继承原值并返回 `unsupported`。元素的对象路径上记录各对象在该路径生效的组（C 接口为 `ooa_adm_path_view.alternative_value_set`）。

同一物理轨可供多个元素使用，单帧只交付一份相应 PCM 平面。静音槽可以共用零平面，但各自保留元素身份。`ElementId`、`SignalId` 和来源谱系在分块读取与 seek 中保持稳定。元数据采用规范化十六进制 ID；原始大小写仍可从 AXML 字节查阅。

## 时间与增益

文件样本 0 对应所选节目的起点。`audioProgramme.start` 是对外时间码。存在 `end` 时，声明时长为 `end − start`，声明帧数向上取整，实际可读帧数为声明帧数与源 PCM 帧数的较小值。缺少 `end` 时读取到源末尾。元数据分别交付源长度、声明长度与实际长度。

对象 start 位于同一节目时间轴，子对象起点沿该轴解释。明确的对象和祖先时限先验证，之后才按可读长度裁剪。省略子对象 duration 时保留缺省语义；有限祖先下无法按本 profile 确认隐式包含关系的组合返回 `unsupported`，附带父子来源。

源时间使用精确有理数。活动区间在采样时刻取 `[ceil(start), ceil(end))`，运动仍使用原来的分数端点。首块或间隙后的块立即采用其目标；连续 Objects 块在前后扬声器增益向量之间线性插值，jump 可设置较短插值时长。零时长和没有覆盖整数采样的块仍参与下一段的前态计算。[BS.2127-1 §§6–7](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en)

块增益和所属对象的有效增益各应用一次，原始 PCM 平面保持源幅度。对象的有效增益是选中路径上各级对象增益的乘积（每级先按已启用的初始增益范围限定），路径上任一对象静音即为 0；同一子对象经不同父对象出现时，各路径分别计算，每级增益只应用一次。Python EAR 拒绝有子对象的对象带增益或静音，因此这一处理没有现成的参考渲染，测试以闭式结果核对。激活的 alternativeValueSet 先按上节取代对象的增益与静音，再参与路径上的乘积。实际超出 profile 的空间或交互处理会在选中呈现中给出诊断。

DirectSpeakers 块默认采用 BS.2127 的块内固定增益合同，相邻块在边界切换，与 Python EAR 一致。块中写明 `jumpPosition`（BS.2076-3 起 DirectSpeakers 才有这一元素）时按 [BS.2076-3](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en) 表 A1-11 与 §9.3 处理：与前一块首尾相接时，取值 0 使增益在整个块内从前一块的增益线性变到本块的增益，取值 1 带 `interpolationLength` 时在该时长内变化后保持，取值 1 不带时长（或时长为 0）时在块首切换；没有相接的前一块时，块的增益覆盖整个块。只有增益渐变，路由（位置、范围、标签、频率）在渐变的两块之间须相同，否则返回 `unsupported`；时长超出块返回 `invalid`。渐变保留原始的分数端点，场景帧中为 `AdmDirectSpeaker::gain_ramp`，C 接口为 `ooa_adm_direct_speaker_view` 的 `gain_ramp` 等字段；渲染逐样本计算增益，任意分块与跳转后的输出相同。BS.2076-3 表 A1-11 把省略的 jumpPosition 视为 0，这里省略时仍按 BS.2127 切换，以保持与现有渲染的一致。

## Cartesian 坐标

X 向右、Y 向前、Z 向上，扬声器立方体在三轴上各占 −1…1。场景帧按原样保留 X/Y/Z：对象运动为 `AdmCartesianRamp`（C 接口 `OOA_ADM_CARTESIAN`，端点的 `position` 即 X/Y/Z），DirectSpeakers 元素带 `cartesian` 位置，此时不使用其 polar 字段。profile 标识保持 `adm_direct_polar_v1`。

渲染按 [BS.2127 §10](https://www.itu.int/rec/R-REC-BS.2127/en) 的点转换求方向和距离，再交给与 polar 相同的点源面板器或 DirectSpeakers 面板器；运动仍在两个端点的扬声器增益之间插值。转换后的距离等于 max(|X|, |Y|, |Z|)：立方体表面为 1，内部小于 1，外部大于 1，按下文的距离规则处理。连续 Objects 块存在正时长插值时，前后块须使用同一坐标系。零时长 jump 在边界直接采用新块的坐标和增益。DirectSpeakers 仍先按标签与 common pack 路由，标签对应不到目标扬声器时才使用转换后的位置；Cartesian bounds 返回 `unsupported`。

BS.2127 为 Cartesian 元数据规定的是 allocentric 面板器。本实现采用转换路径，与 Python EAR 先 `to_polar` 再渲染的结果一致；转换后正好落在扬声器方向上的位置两者相同，其他位置可能明显不同。参考对照与差异见[渲染合同](../rendering.md#adm-cartesian-坐标)。

## 对象尺寸

Objects 块的 width、height、depth 按原值进入场景帧（`AdmExtent`，C 接口为 `ooa_motion` 与 `ooa_update_view` 的 `first_extent`／`last_extent`）。polar 块的 width、height 以度计，范围 0…360，depth 以距离计；Cartesian 块的 width、depth、height 分别沿 X、Y、Z，取 0…1。超出这些范围或为负的值返回 `invalid`；Cartesian 尺寸大于 1 时 BS.2127 的转换没有定义，返回 `unsupported`。全为零即点源。

渲染按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 的 polar extent 面板器（libear `PolarExtentPanner`）把增益分布到尺寸覆盖的方向上，功率归一；depth 在距离 1 ± depth/2 两处计算后合成。Cartesian 块的尺寸随位置一起按 §10 转换为 polar 尺寸。块之间的尺寸变化与位置一样，在两个端点的扬声器增益之间插值。参考对照见[渲染合同](../rendering.md#adm-对象尺寸)。

## 距离

Objects 块的距离是相对于参考距离 1 的归一化值，polar 直接给出，Cartesian 由转换得到。距离不改变增益：BS.2127 的渲染器没有距离衰减，增益平方和始终为 1。距离只改变扩展：按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 的 extent 修正，尺寸 s 由 width/height 在 0…360° 间映射到 0.2…1，比较 4·atan2(s, 1) 与 4·atan2(s, d)，把 width、height 放大（d < 1）或缩小（d > 1）。因此距离小于 1 的点源也会展开，距离 0 时填满所有方向，与 360°×360° 的源相同；距离大于 1 的点源仍是点源，扩展源变窄。depth 在 d ± depth/2 两处（下限 0）各自按这一规则计算后合成。负的或非有限的距离返回 `invalid`（libadm 解析时已拒绝负值）；`audioPackFormat` 的 `absoluteDistance` 仍返回 `unsupported`。

## channelLock

polar 块的 `channelLock` 及其 `maxDistance` 进入场景帧（`AdmChannelLock`，C 接口为 `ooa_motion`／`ooa_update_view` 的 `first_params`／`last_params` 指向的 `ooa_adm_object_params`）。渲染按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 在扩展与发散之前移动位置：取对象位置（含距离）与各方向性扬声器实际位置（单位距离）之间的笛卡尔距离，有 `maxDistance` 时只考虑距离小于 maxDistance + 1e−5 的扬声器；距离相差在 1e−5 以内时依次取 |仰角|、仰角、|方位|、方位最小者。找到扬声器时，对象以该扬声器的位置、距离 1 继续渲染，尺寸照常；找不到时位置不变。`channelLock` 为 0 时 `maxDistance` 不起作用。BS.2127 在 allocentric 面板器中处理 Cartesian 块的 channelLock，带锁定的 Cartesian 块返回 `unsupported`。

## objectDivergence

polar 块的 `objectDivergence` 值（0…1）与 `azimuthRange`（0…180°）进入场景帧（`AdmDivergence`，C 接口为 `ooa_adm_object_params` 的 `divergence`、`azimuth_range`）。省略 `azimuthRange` 时按声明的 BS.2076 版本取缺省值：第 2 版起为 0°，之前为 45°（BS.2076-2 改变了这一缺省值）。渲染按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 在 channelLock 之后、扩展之前把对象分成三个源：原位置的中心源权重 (1 − v)/(v + 1)，两侧源各 v/(v + 1)，在对象自身的坐标系中（正前方指向对象、右方水平）向左右各转 azimuthRange，距离与尺寸不变；三者分别扩展后按权重求功率和。v = 1 时中心源消失，两侧各占一半功率。BS.2127 在 allocentric 面板器中按 positionRange 处理 Cartesian 块的发散，带发散的 Cartesian 块以及 `positionRange` 返回 `unsupported`。

## zoneExclusion

libadm 不解析 `zoneExclusion`，读取器从记录的 XML 属性中按原序取出 polar 块的每个 `zone`：四个 polar 界（minElevation、maxElevation、minAzimuth、maxAzimuth，度）或六个 Cartesian 界（minX…maxZ），二者必居其一，界须为有限数值，否则返回 `invalid`；zone 的文字标签不影响处理，zone 内的其他元素返回 `unsupported`。场景帧中为 `AdmZone`（`AdmPolarZone` 或 `AdmCartesianZone`），C 接口为 `ooa_adm_object_params` 的 `zones`（`ooa_adm_zone` 数组）。渲染按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 在发散之后排除扬声器：方向性扬声器的标称位置落在任一区域内（容差 1e−6；polar 的方位范围自 min 逆时针到 max，位于两极的扬声器匹配任何方位；Cartesian 区域比较标称方向在单位距离上的 x、y、z）即被排除，其功率按优先级分给同一组中未被排除的扬声器：先同层（换层时先向上），再不跨越前后，再距离近，再前后距离近，键相同的扬声器平分。没有或全部扬声器被排除时增益不变。BS.2127 在 allocentric 面板器中处理 Cartesian 块的区域，带区域的 Cartesian 块返回 `unsupported`。

polar 区域的方位边界按 360° 周期归一化。若两端归一化后同向，原始 `maxAzimuth` 大于 `minAzimuth` 表示整圈，其余情况表示单一方位。

## 屏幕

节目的 `audioProgrammeReferenceScreen` 给出参考屏幕：`aspectRatio`（宽比高），以及一个 `screenCentrePosition` 和一个 `screenWidth`，二者同为 polar（中心的 azimuth、elevation，distance 缺省为 1；宽度为 azimuth 张角）或同为 Cartesian（中心的 X、Y、Z；宽度沿 X）。libadm 不解析这些值，读取器从记录的 XML 属性中取出。缺少字段、坐标系混用、多余字段、超出 BS.2076 表 A1-43 至 A1-45 的取值（宽高比为正；polar 0 < distance ≤ 1、0 < 张角 ≤ 180°；Cartesian |X|、|Y|、|Z| ≤ 1、0 < 宽度 ≤ 2），以及屏幕跨到听者身后或越过天顶、天底而没有确定边界时，打开节目返回 `invalid`。

polar Objects 块的 `screenRef` 为 1 时，块的端点保存所选节目的参考屏幕（`AdmPolarState::screen_ref`，C 接口为 `ooa_adm_object_params` 的 `screen_ref` 与 `reference_screen`）；节目没有参考屏幕，或文件没有节目时，取 BS.2076 表 A1-68 的默认屏幕：宽高比 1.78，中心在正前方，张角 58°。polar Objects 块与 polar DirectSpeakers 块写在 azimuth、elevation 位置上的 `screenEdgeLock` 进入 `AdmScreenEdgeLock`（C 接口为 `screen_edge_horizontal`／`screen_edge_vertical`）；写在 distance 或 bound 位置上的返回 `invalid`。

渲染器的实际屏幕在创建时给出：默认为同一默认屏幕，也可以给定其他屏幕，或不使用屏幕。渲染按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 在 channelLock 之前处理位置。先求屏幕四边的方位与仰角：屏幕面为中心加上水平、竖直两个半宽向量，polar 屏幕的两轴随中心方向转动，Cartesian 屏幕沿 X 与 Z 轴。屏幕相关的位置把方位在 −180°、右边、左边、180° 之间，仰角在 −90°、下边、上边、90° 之间，由参考屏幕分段线性地映射到实际屏幕，距离不变；随后锁定的坐标取实际屏幕相应边的值。DirectSpeakers 在标签没有决定路由时才使用位置，锁定的是标称位置，bounds 不变。没有实际屏幕时两者都不改变位置。BS.2127 对 Cartesian 块的屏幕处理另含 allocentric 位置补偿，带 `screenRef` 或 `screenEdgeLock` 的 Cartesian 块返回 `unsupported`。参考对照见[渲染合同](../rendering.md#adm-屏幕)。

## diffuse

Objects 块的 `diffuse`（0…1，polar 与 Cartesian）进入两端的场景状态（`AdmPolarState::diffuse`、`AdmCartesianState::diffuse`，C 接口为 `ooa_motion`／`ooa_update_view` 的 `first_diffuse`／`last_diffuse`）。所选节目有非零 diffuse 时，元数据的 `diffuse` 为真（C 接口为 `ooa_adm_metadata_view.diffuse`）。渲染按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 把对象增益拆成直达部分（乘 √(1 − diffuse)）与扩散部分（乘 √diffuse），二者在块之间分别插值；各输出声道的扩散部分之和经该声道自己的 512 抽头随机相位全通滤波器（libear 设计，与 Python EAR 相同），其余声音延迟 (512 − 1)/2 = 255 个样本以保持对齐。这需要渲染器在创建时开启去相关：所有输出随之延迟 255 个样本，最后一帧之后另有 511 个样本的尾部；未开启时带 diffuse 的对象返回 `unsupported`，没有 diffuse 的节目照常以零延迟渲染。参考对照见[渲染合同](../rendering.md#adm-diffuse)。

## C11 消费

宿主通过 `find_package(OpenObjectAudio CONFIG REQUIRED)` 链接 `OOA::ooa`。读取器从宿主提供的固定长度 `read_at` 数据源同步读取，打开时选择节目并验证绑定和时间线。每次读取交付拥有型 `ooa_frame`；独立元数据句柄提供节目清单、原始 AXML、TrackUID、物理轨号、CHNA 行及对象和 pack 路径。读取器销毁后，已持有的帧和元数据仍可独立访问。

帧内的 `OOA_ADM_POLAR` 与 `OOA_ADM_CARTESIAN` 更新保留分数采样端点与端点尺寸，`OOA_ADM_DIRECT_SPEAKER` 元素保留原生 polar 或 Cartesian 位置、范围、扬声器标签、common pack ID、增益和频率字段。具备 `OOA_CAP_SCENE_RENDER` 的构建可用通用 `OOA_SCENE_PROFILE` 生成目标 PCM。调用步骤和错误语义见[宿主接口](../HOST_API.md#admbw64-的-c-接口)，独立 C 工程见[安装消费](../../tests/installed_adm_c/README.md)。

## 命令行

`ooa` CLI 从带 ADM 元数据的 WAVE、RF64 与 BW64 文件读取目录，并通过 C 接口打开具体呈现。`programmes` 列出节目及各自的可读状态，`tracks` 列出物理轨和已绑定的 TrackUID、CHNA 行与对象路径。默认呈现不可读时，目录仍包含其他节目的状态和绑定。`inspect` 报告所选呈现的源长度、声明长度、实际可读长度、绑定与逐块场景，`render` 经场景渲染器写出恰为可读长度的 WAVE，sidecar 记录扬声器身份与渲染 profile。见[文件工具](../HOST_API.md#admbw64-文件)。

## C++ 消费与所有权

使用[独立安装说明](../../tests/installed_adm/README.md)配置 `OpenObjectAudioAdm::adm`。`AdmReader::read_catalogue(path)` 返回源 PCM 格式、总帧数、按文档顺序排列的节目定义和默认节目 ID。容器与文档解析成功即可取得目录。节目的实际可读性、元素绑定及时间线由 `open` 确定。

一个 worker 串行使用一个 reader：

1. `AdmReader::open(path, options)` 或传入独占的 `std::istream`；打开阶段完成元数据、选择、绑定与时序验证。
2. 保存 `metadata()`，按其采样率和相同 epoch 创建 `EarRenderer`。
3. 循环调用 `read(max_frames)`，把每个拥有型帧交给 renderer。一次调用可以少于请求帧数；空指针表示精确 EOF。
4. 跳转时调用 `seek(sample, new_epoch)` 并对 renderer 执行 `reset(new_epoch)`。seek 后保留跨越目标样本的原始运动端点。

读取失败保持逻辑位置和 epoch。I/O 可通过下一次成功 seek 恢复；PCM 已读出、公共帧尚未交付时的分配失败也保留原逻辑位置。调用方分别处理 `AdmReaderError` 和实际 `std::bad_alloc`。诊断包含容器/XML/绑定/时间线/读取阶段，以及已知的字节位置、XML 行列、CHNA 行或来源路径。

帧和元数据可以在 reader 销毁后继续使用。原始 AXML 使用共享别名持有，其所有者同时保留不可变解析图。宿主持有多少个返回帧，由宿主决定。动态卸载前释放该共享库创建的全部对象和异常。实验性 C++ 套件要求匹配的编译器、标准库和 ABI，更新套件时重新构建客户端。

## 写出

`AdmWriter` 写出 BW64，CHNA 位于 PCM 之前，AXML 位于其后。文档由固定版本的 libadm 生成，容器由固定版本的 libbw64 写出，两者与读取器使用同一份配方。写出范围限于以下子集：

| 内容 | 写出范围 |
| --- | --- |
| PCM | 16、24、32 位有符号整数；样本乘以 2^(位数−1) 后取最近整数并按字宽截断，非有限样本拒绝写入 |
| 点对象 | 每个对象一条物理轨；polar 位置、距离 0–1、线性增益；块按样本给出起点与时长，写为精确分数时间，可留空隙；jumpPosition 的 interpolationLength 须为 10 µs 的整数倍 |
| 床 | 引用 BS.2094 common definitions 的 DirectSpeakers pack：0+1+0、0+2+0、0+5+0、2+5+0、4+5+0、4+5+1、3+7+0、4+9+0、9+10+3、0+7+0、4+7+0；每个扬声器一条物理轨，按 common definitions 的顺序 |
| 呈现 | 每个对象或床各占一个 audioContent；一个或多个 programme，从样本 0 开始，结束于写入的帧数 |

物理轨按条目顺序排列。`finish()` 返回每条轨的 UID、track format、pack 与 channel ID、programme 和 object ID 以及写入的 AXML，宿主可据此核对读回结果。AXML 声明 `version="ITU-R_BS.2076-2"`。数值、时间和插值长度采用固定小数点与无分组数字，分数时间的样本数与采样率位数相同（如 `00:00:00.04800S48000`）。位置按 libadm 写为单精度、六位小数；增益同样保留六位小数，按线性值与 dB 中读回更接近的一种写出，0.5 保持精确，1e-7 也不会变为 0。ADM 时钟只有两位小时，块与节目都须在 100 小时之前结束。

节目、床与对象名称须为非空 UTF-8 文本，字符范围遵循 XML 1.0。制表符、换行和回车以字符引用保存。名称按原文读回，包括形如时间码的名称。`4+9+0` 床的 M+SC、M-SC 分别保留 common definitions 的屏幕左、右边缘锁。

`create()` 要求目标路径非空且无内嵌 NUL，按创建时的工作目录确定绝对路径。写入器在宿主管理的目标目录中独占创建临时文件，提交和清理前核对文件身份。若临时路径已指向其他文件，写入器保留该文件，提交返回 `io`。`finish()` 成功后才移动到目标路径，并替换已有文件。块结束晚于已写帧数时 `finish()` 返回 `invalid_state` 且写出器仍可继续写入；I/O 失败（包括此前写入积累的错误）时目标路径保持原状，写出器此后只能销毁。销毁未完成的写出器会删除临时文件。对象在块之外不激活，读取器不呈现该时段的 PCM。

测试把写出的文件交给 `AdmReader` 读回，核对三种字宽的逐样本 PCM、全部 11 种床布局的轨道与边缘锁、每条轨的 UID、CHNA 行与对象路径、两个 programme 的选择、对象块的起止样本、jump、增益和距离，以及 seek 后的 PCM。安装消费测试经共享库写出并读回一个双声道床。多于 4 GB 的 ds64 输出、Cartesian 对象、对象之外的复杂结构和 IEEE float PCM 仍未写出。

## S-ADM 帧序列

`AdmSerialReader` 按 [BS.2125-1](https://www.itu.int/rec/R-REC-BS.2125/en) 逐帧读取串行 ADM。元数据帧与 PCM 分开到达：宿主每次 `push()` 一个帧文档，再以 `read()` 交付该帧时段的交错 float PCM，读取器返回与 `AdmReader` 相同格式的场景帧（profile `adm_direct_polar_v1`）。目前只有这一进程内接口，原型仅在实验性 C++ SDK 中提供，C ABI 暂不包含；ST 2110-41、BW64 内的 S-ADM 等运输方式在此之上逐个接入并各自验收。

### 同步合同

| 项目 | 规则 |
| --- | --- |
| 时钟 | 样本 0 为所选 `audioProgramme` 的 `start`（未选择时取 ID 最小的 programme，尚无 programme 时为时间 0）。帧 `start` 与 `audioProgramme.start` 使用同一时间基准，帧的首样本为 `(start − programme start) × fs`。帧起点相对节目起点的偏移与 `duration` 须落在整样本上，帧起点早于节目起点返回 `invalid` |
| 覆盖范围 | 一帧描述 `[start, start + duration)` 的 PCM。`push()` 之后须以一次或多次 `read()` 读完该帧的 `sample_count` 个样本，才能推入下一帧；提前推入返回 `invalid_argument`，状态与未读 PCM 保持不变 |
| PCM 轨 | 宿主交付 `channels` 路交错 float32。选中 UID 声明的 `sampleRate` 和 `bitDepth` 须分别匹配采样率和 32 位字宽。所选 `transportTrackFormat` 的 `trackID` n 对应第 n 路（从 1 起），超出 `channels` 返回 `invalid` |
| 选轨 | 同一帧的 `transportID` 须唯一。携带 transport 的帧按 `transport_id` 选择后，按所选映射检查 PCM 格式和轨号。等待帧执行相同的选择规则。所选映射以外的轨数可超过宿主输入宽度 |
| 连续 | 同一 `flowID`、`frameFormatID` 的计数加 1，且 `start` 等于上一帧的终点 |
| 节目末尾 | 超出 programme `end` 的 PCM 仍须读完，得到不含元素的场景帧 |
| 局部时间 | `frameFormat` 的 `timeReference` 缺省为 `total`，块使用 `rtime` 与 `duration`；为 `local` 时块改用 `lstart` 与 `lduration`，从帧 `start` 起计（BS.2125-1 表 9、A1.4.9），四种类型的帧均可使用。`timeReference` 在一个 flow 内固定，新 flow 或 `reset()` 之后可以改变 |

帧头字段按原样交付：ID、计数、类型、flowID、countToFull、`timeReference`、时间字符串、changedIDs、该帧是否携带所选 transport，以及分段帧的段号、`numMetadataChunks`、`countToSameChunk` 与 `chunkAdmElement`。每帧的元数据（`metadata()`）是累积状态写回的 AXML 与 CHNA 行，经与文件读取相同的解析、绑定和时间线编译；元数据随帧更新，宿主以当前帧的 `metadata()` 对照场景元素的来源。

### 局部时间的换算

局部帧中的块记录帧 `start + lstart`，即节目时钟上的绝对时间。每次编译时，读取器从该时间减去节目起点和绑定到该通道的对象 `start`，得到写回的 `rtime`；`lduration` 写回为 `duration`。块的绝对时间在随后的 `intermediate` 帧、继承前驱和裁剪历史中保持不变，`rtime` 每次从它重算，因此偏移只施加一次。`metadata()` 的 AXML 中只出现 `rtime` 与 `duration`，与同一场景的 `total` 流逐字相同，属性顺序沿用帧中书写的顺序。

`lstart` 与 `lduration` 接受 `hh:mm:ss.zzzzz`、`ss.zzzzz`、`zzzzzSfffff` 和 `hh:mm:ss.zzzzzSfffff`。BS.2125-1 允许 `lstart` 为负（块早于帧开始），但未规定负号写法；读取器接受前导 `-`。块可延伸到帧终点之后。`initializeBlock="1"` 的块不得带 `lduration`，其 `lstart` 被忽略。局部帧中出现 `rtime` 或 `duration`、`total` 帧中出现 `lstart` 或 `lduration` 均返回 `invalid`。换算后早于对象 `start` 的块返回 `invalid`（timeline）。对象的 `start` 仍以节目时钟计。

### 状态保持与增量更新

`header`、`full` 与 `all` 帧提供完整快照，须携带 `transportTrackFormat`。新快照接管全部元数据，包括提前声明的未来块。`intermediate` 帧按 ID 替换元素，按块 ID 合并 `audioBlockFormat`，其余元素与轨道映射沿用上一帧。同帧内元素 ID 和块 ID 各自唯一，块 ID 必须与所属通道匹配，`changedIDs` 的引用类型须匹配目标 ID。缺失或错误的 ID 返回 `invalid`。标记为 `expired` 的元素从状态移除，过期 UID 对应的轨道跳过 CHNA 绑定，直至 UID 重新定义或映射撤回。

连续完整帧的节目起点与通道使用者的对象起点一致时，首块可以继承上一块的终点值。该终点在新快照中占零个样本，多个对象共用通道时也只播放快照中声明的区间。已开始的跨帧渐变保持原始起点。缺少连续前驱时，首块采用新快照的 `initializeBlock="1"` 作为零时长前驱，适用于中途加入和只提前声明过的块。

读取器依据所选节目实际绑定到每个通道的对象起点分别裁剪历史，保留仍可使用的块、渐变前驱及未来块。块按 `rtime` 排序并在写回时重新编号。连续且省略元数据、transport 和 changedIDs 的 `intermediate` 帧复用已解析的文档。

### 分段帧

`divided` 帧把一帧的元数据分成若干段（BS.2125-1 A1.2.4、A1.3.3）。每段是一个独立的帧文档，`frameFormatID` 写作 `FF_xxxxxxxx_zz`，`zz` 为两位十六进制段号，从 1 起（A1.5.1）。段号等于 `numMetadataChunks` 的段为末段，携带随帧变化的动态元数据，其余为静态段。静态段在帧间轮换，可以在若干帧中省略。宿主按到达顺序逐段调用 `push()`：

| 段 | 返回 | PCM |
| --- | --- | --- |
| 静态段 | `partial`，`sample_count` 与 `remaining()` 为 0，`start_sample` 为 0，epoch 与 `metadata()` 不变 | 无，紧接着推入下一段 |
| 末段 | 与 `full` 帧相同的 `presented`、`resynchronised`，或 `waiting` | 读完该帧的样本 |

读取器为每个静态段号保留最近收到的内容，新到的同号段整体替换旧段，所以段中删去的元素随之消失；`transportTrackFormat` 可以出现在任一段中，保留最近一次。末段到达时，读取器把各静态段与末段的元素合成一份完整快照，按 `full` 帧处理：同步合同、连续性、块的继承与裁剪、局部时间和 epoch 规则都与内容相同的 `full` 帧一致，帧头仍报告 `divided` 与末段的段号。静态段的更新从携带它的那一帧起生效（A1.2.5）。

随机接入时，读取器从中途加入、间隙、新 flow、`reset()` 或失败之后开始收集，直到 1 至 `numMetadataChunks − 1` 号段各收到一次。此前的末段返回 `waiting`，与等待中的 `intermediate` 帧相同。紧接在连续的 `full`、`header`、`all` 或 `intermediate` 帧之后，尚未收到的静态段由上一帧的连续元数据补足；全部静态段到齐后只用分段内容。补足时不沿用上一帧的 `audioChannelFormat`，通道格式只来自分段。

| 条件 | 结果 |
| --- | --- |
| 同一帧的各段 | 计数、flowID、`start`、`duration`、`timeReference` 与 `numMetadataChunks` 须相同，段号严格递增；重复、乱序、在末段之后再出现同帧的段返回 `invalid` |
| `frameFormatID` | `divided` 帧缺少段号、段号为 00 或大于 `numMetadataChunks`、其他类型的帧带段号均返回 `invalid` |
| `numMetadataChunks` | `divided` 帧必需，取值 2–255；连续的两帧之间改变返回 `invalid`（规范写作 should），不连续时重新收集 |
| 帧属性 | `countToFull` 出现在 `divided` 帧上、`numMetadataChunks` 或 `countToSameChunk` 出现在其他类型的帧上、`countToSameChunk="0"` 均返回 `invalid`；`chunkAdmElement` 须为 ADM 元素类型名，只在 `divided` 帧上接受 |
| 合成 | 同一 ID 出现在两段中返回 `invalid`；全部静态段到齐仍未收到 transport 返回 `invalid` |
| 局部时间 | 静态段中带 `lstart` 或 `lduration` 的块返回 `unsupported`，这类时间只对所在帧有效，不能留给后续帧 |
| 资源 | 保留的静态段文档总字节计入 `max_axml_bytes`，超出返回 `resource_limit` |

丢失末段与丢失整帧一样，下一帧不连续，保留的静态段被丢弃。单个静态段丢失无法逐帧察觉：同号段到达前沿用旧内容，随机接入期间则一直等待到该段再次出现。`countToSameChunk` 只随帧头报告，不参与判断。静态段上的 `changedIDs` 只随帧头报告；合成帧是完整快照，过期元素由所在段的替换体现。

### 重同步与 epoch

| `AdmSerialStatus` | 条件 | PCM |
| --- | --- | --- |
| `presented` | 帧延续上一帧，或是第一帧 | 按累积元数据呈现 |
| `resynchronised` | 等待、间隙、计数跳跃、新 flow、`reset()` 或失败的 `push()` 之后，由 `header`、`full`、`all` 帧或静态段已齐的分段帧末段重建 | 按新元数据呈现 |
| `waiting` | 没有可延续状态的 `intermediate` 帧，或静态段尚未收齐的分段帧末段，例如中途加入或丢帧之后 | 读完 PCM，场景帧不含元素 |
| `partial` | 分段帧的静态段 | 无 PCM，继续推入同帧的下一段 |

同一 flow 丢帧后，等待帧沿用已知节目起点。首次加入、新 flow、`reset()` 或帧处理失败后，等待帧从时间 0 计时。帧间中断或节目起点改变时，`epoch` 加 1，宿主据此重置渲染器。帧处理失败会丢弃连续状态和保留的静态段，随后收到的 `intermediate` 帧或分段帧末段进入 `waiting`，直到下一个完整帧或静态段收齐的分段帧。提前调用 `push()` 属于调用顺序错误，原帧继续可读。

### 未支持

非 PCM 的 `audioTrack`、同一帧中多个 `transportTrackFormat` 且未以 `transport_id` 选择、帧头元素上未定义的属性均返回 `unsupported`，带帧内行列位置。局部帧的块所在通道若被起点不同的多个对象使用，`rtime` 无法唯一确定，返回 `unsupported`（timeline）。`profileList` 不参与处理。帧文档与累积 AXML 分别受 `AdmReaderLimits` 的 XML 预算约束，单帧或累积 AXML 超出字节预算时返回 `resource_limit`。

### 验证范围

`ooa.adm_serial` 构造两个单声道对象、6 个 20 ms 帧的流，对象 PCM 在 transport 中交换轨号，块在帧间交替 jump 与渐变。完整帧流、完整帧加 `intermediate` 帧流、带命名空间并经 `coreMetadata` 承载的混合流，以 397 与 1000 样本的不规则分块读出，渲染为 5.1 后与同一内容的整文件 BW64 经 `AdmReader` 渲染的结果逐样本比较（差小于 10⁻⁵）。另外覆盖中途加入时的 `waiting` 与首个完整帧的重同步、丢帧、计数跳跃、新 flow 的 epoch、初始化块、`changedIDs` 的增删与过期、各类非法和未支持帧、调用顺序误用、单帧与累积 AXML 预算、两个 transport 的选择及 `reset()`。测试还核对完整帧撤回预告、40 ms 渐变跨帧、错时共享通道的有效 PCM 平面、四块预算下的历史裁剪与异宽 transport 的选轨。安装消费测试经共享库推入一个等待帧和一个完整帧并渲染立体声输出。

分段帧以同一内容的整帧流和分段流并行推入两个读取器，按 A2.3 的分法把每帧拆为四段（节目、内容与对象；pack 与 stream 格式；track 格式与 UID；通道格式与块），首帧携带全部段，此后每帧轮换一个静态段，逐帧比较状态、epoch、帧头起点与样本数、累积 AXML 及 5.1 PCM 平面，并与整文件参考比较。另覆盖只有两段且静态段只发一次的流、`full` 或 `intermediate` 帧之后接分段帧、中途加入后第三帧收齐静态段的重同步、丢失整帧或只丢末段后由带初始化块的分段帧恢复、加入期间丢失静态段时持续等待、`timeReference="local"` 的分段流，以及在第 4 帧随静态段删除对象 o2 的生效时刻。错误路径覆盖段重复、乱序、末段之后的同帧段、段号越界或为 00、缺少段号、整帧带段号、`numMetadataChunks` 缺失或取 1 或出现在整帧上或在同帧与连续帧间改变、`countToFull`、`countToSameChunk="0"`、同帧段的起点或时间基准不一致、跨段重复 ID、错误的 `chunkAdmElement`、缺少 transport、静态段带局部时间块和静态段超出字节预算，每次失败后下一帧分段末段进入 `waiting`，收齐全部段的帧恢复为 `resynchronised`。安装消费测试在完整帧之后推入两段的分段帧并读出其 PCM。

局部时间以同一场景的 `total` 流和 `local` 流并行推入两个读取器，以 397 与 1000 样本分块读出，逐帧比较状态、epoch、帧头起点与样本数、累积 AXML（不含 `lstart`、`lduration`）、epoch 变化时的渲染器重置及 5.1 PCM 平面。`lstart` 轮换三种写法并含负值，`lduration` 交替使用两种写法。覆盖首帧起点为 10:00:00 的完整帧流、完整帧加 `intermediate` 帧、空帧与提前声明、负 `lstart` 重复前一块、中途从 `intermediate` 加入后由完整帧重同步、丢帧后的重同步、`coreMetadata` 承载的初始化块，以及对象 `start` 为 40 ms 时跨帧渐变的方位角与写回的 `rtime`（核对未重复减去偏移）。另覆盖新 flow 改为 `total`、`reset()` 后改回 `local`、同一 flow 内改变 `timeReference`、非法取值、两类属性混用、错误的时间格式、初始化块的 `lduration`、早于对象起点的块及起点不同的共享通道，每次失败后由完整帧恢复。

读取器在工作线程解析并绑定元数据。继承前驱或裁剪历史改变文档时，读取器会再次解析并绑定最终快照。每帧耗时取决于对象数量、共享通道和更新方式，宿主应在目标硬件上测量。

## 资源与验证边界

所有解析、编译、读取和当前 renderer 都在工作线程运行。限制按真实成本分别计量：XML 字节/节点/展开名称、图深度和路径、绑定搜索、共享块、端点预检、每帧可变元数据和 PCM 请求负载。默认 PCM 请求预算为 1 MiB，当前计划的可变元数据预算为 8 MiB；这些计数独立于分配器开销和进程 RSS。创建 `SceneFrame` 时，输入计划与返回帧可能同时持有一份元数据。

自动验证使用原创多轨信号、真实 BW64 区块和独立参考。测试分别核对源 PCM、身份、精确时间和目标输出，并覆盖分块、seek、失败恢复及持有对象的寿命。参考分为完整 Python EAR 文件渲染、自定义顶侧布局的 polar 组件和闭式数值向量；各自的证明范围独立记录。具体平台、次数和差值见[验证记录](../VALIDATION.md)。

allocentric 面板器、Matrix、HOA、S-ADM 的各运输方式、压缩 XML 及更广制作 profile 均按后续范围推进。ADM 点对象与 DirectSpeakers 使用通用直接声渲染的 2、6、8、10、12、16 路目标；7.1.4 与 9.1.6 的几何、标签与参考对照见[渲染合同](../rendering.md#714-与-916-目标)。同时构建 liboar 时，同样的帧可渲染为[双耳输出](../rendering.md#双耳输出)。
