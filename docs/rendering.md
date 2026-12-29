# 场景几何与渲染依赖

## 当前能力

`speaker_layout.hpp` 提供扬声器身份、物理坐标、布局验证与声道重排。`scene_frame.hpp` 提供拥有型 PCM、元素/信号身份及原始 ramp。`renderer.hpp` 的可选 `EarRenderer` 在工作线程将已绑定场景渲染为目标布局的真实 PCM。[ADM C++ 套件](../tests/installed_adm/README.md)提供这些接口，宿主随套件重新编译。

直接声路径支持物理点对象、ADM polar 与 Cartesian 对象（含 width/height/depth 尺寸）的扬声器增益 ramp，以及 DirectSpeakers 的身份路由。输出拥有独立存储，保留目标顺序、媒体区间和 codec-valid 信息。算法延迟与尾部为零；开启去相关以渲染 ADM diffuse 时，延迟为 255、尾部为 511 个样本，见[下文](#adm-diffuse)。场景帧中的 HOA 元素（`HoaScene`）按 BS.2127 的 AllRAD 设计解码到扬声器，见[下文](#hoa)。同时构建 libear 与 liboar 时，同样的场景帧可渲染为双耳输出，见[下文](#双耳输出)。OAMD 的原生位置、size、zone、snap 等工具由[原生房间 renderer](rendering-oamd.md)执行。

## 按布局替换混音

扬声器渲染按目标布局选择 `layout_mixes`，双耳渲染按滤波前的虚拟扬声器布局选择。声道床和 HOA 在常规适配前选择矩阵，物理点对象在计算声像时选择矩阵。三种元素均要求 IAMF 增益轨为空。读取及重建见[宿主接口](HOST_API.md#按布局替换混音)。

1. 候选按帧内半开区间 `[begin, end)` 分组，单位为样本。组内起止点相同，组间按时间排列、互不重叠，可留空隙。
2. 比较具名全频扬声器。默认精确匹配，`extend` 允许目标另有其他角色。前后高度的 60° 顶部位置与 30°、45° 高度层分别匹配。顶中对在目标缺少同名角色且矩阵未占用顶侧对时可匹配顶侧对。
3. OOA 先选普通候选，再选 `fallback`。同一优先级取匹配声道数最多的候选，数量相同时取声明在前者。
4. 在匹配区间逐样本累加各系数项，替换本元素的全频输出。原始信号可供其他元素继续使用。声道床的 LFE 沿独立路径送至可用的低频输出。未匹配时沿用元素原有渲染，最后统一应用场景输出增益。

### 物理点的矩阵与位置切换

物理点的运动段全部采用 `PhysicalRamp`，每个混音项引用该点自己的信号。匹配区间直接把矩阵中有符号的线性系数作为扬声器目标，省略的位置目标为零。系数包含对象增益。同一输出的多个项相加。位置轨道在此期间继续计时，退出矩阵时从当前运动段的对应采样点恢复。

普通位置目标与矩阵目标共用[物理点对象增益平滑](#物理点对象增益平滑)的历史。例如左声道增益为 1 时切换到 −0.5，λ 为 0.5，下一采样点的增益为 0.25。双耳渲染在虚拟扬声器上完成同样的计算，再送入耳机滤波器。

### 矩阵增益平滑

声道床和 HOA 元素可以通过 `ObjectSmoothing` 指定矩阵平滑系数 λ。每个元素、输入信号和实际输出声道的组合保存一个增益。对同一组合先合并各项目标系数得到 t，在第 n 个采样点按 `g[n] = (1 − λ) × t + λ × g[n − 1]` 计算增益，随后乘以输入波形。历史从零开始。λ 为零时立即应用 t，末值仍可供下一帧使用。

- 连续匹配时，缺项以零为目标，原始信号仍在时按 λ 衰减。矩阵行顺序变化沿用实际输出声道的历史。
- 声道床和 HOA 在未匹配的区间恢复常规渲染并中断矩阵历史。信号平面消失、元素缺席或主动重置也会丢弃相应历史。输入身份变化时可将元素 ID 加入 `GainHistoryResets`。
- 双耳输出在虚拟扬声器总线上平滑。被编解码器裁掉的样本仍推进系数，进入双耳滤波器的对应输入为静音。
- 渲染器克隆保留系数。重置会清空历史。路由或数值错误发生时，本帧的新系数随失败结果一起丢弃。

## 工作线程的块缓冲

通用场景渲染器对相同块长复用对象工作区。`renderer_process` 把输出复制到调用方后，可将内部平面交还渲染器。每组单精度平面的数据量为 `4 × 声道数 × 每块采样点数` 字节，16 路、262144 点时每组约 16 MiB。块长变化时替换工作区，成功排空、重置或需要重置的终止错误会释放缓存。克隆继承已提交的增益与滤波历史，工作区按需创建。重复渲染物理点对象时，每个活跃对象至多多留一行备用增益。新块按对象 ID 读取已提交的历史，工作行可换序复用。输出成功后才提交新历史。

块缓冲减少了重复分配。`renderer_process` 仍在工作线程运行，实时回调使用预先准备好的渲染计划。

## 物理点声像

默认使用 EAR。标准 5.1 支持预定义 `psr-5.1`，7.1、5.1.4、7.1.4 支持 [`psr-auto`](formats/dts-uhd-objects.md#选择-psr-auto)。PSR 只接管物理点的方向增益。ABI 1.56 支持[近场与扩散](formats/dts-uhd-objects.md#近场与扩散)，含两端半径、矩形、弧和球冠。屏幕映射与吸附在确定方向前执行，排除和功率重分配在计算方向增益后执行，距离衰减和逐样本平滑沿用场景规则。

## 物理点空间控制

物理点可以用 `PointControls` 指定整帧的吸附角、扩散模式和扬声器排除集合，以及分时生效的扩散参数。[DTS-UHD 增强点对象](formats/dts-uhd-objects.md#增强点对象控制)使用这一接口。以下为 OOA 的计算规则，厂商渲染器的输出仍需独立核对。

1. **选择扬声器。** 在目标布局中按角色匹配排除集合，前后高度对分开匹配 60° 层与常规高度层。中间高度对沿用布局混音的侧高别名。吸附只考虑剩余的全频扬声器。双耳输出在卷积前使用[虚拟扬声器](#双耳输出)的方向。
2. **吸附中心。** 吸附角 `a` 为球冠的全开角。零值关闭吸附。将实际扬声器方向与声源方向归一到单位球，选择弦长不超过 `2 sin(πa / 720)` 的最近扬声器。弦长差小于 `10⁻¹²` 时，按仰角绝对值、仰角、方位角绝对值、方位角和通道索引依次从小到大选择。区域内没有候选时保留原方向。
3. **扩散。** 区间参数 `w, h` 均以度为单位。PSR 按[角向功率模型](formats/dts-uhd-objects.md#近场与扩散)处理。默认 EAR 路径的普通模式以它们为 libear 极坐标声源的宽和高。弧形模式在中心仰角上将水平弧等分为 `N = max(1, ceil(w / 10))` 段。第 `i` 段从 0 编号，中点相对方位为 `w × ((i + 0.5) / N − 0.5)`。每个中点取宽、高均为 `h` 的极坐标声源。各路功率取所有中点的增益平方均值。
4. **排除与平滑。** 按 [ADM 区域排除](#adm-zoneexclusion)的优先组将被排除声道的功率均分给最先可用的一组，再对各路功率开方并乘对象增益。全频扬声器全部被排除时该对象静音。被排除声道的旧增益立即清零，其余声道沿用[增益平滑](#物理点对象增益平滑)。

命中布局矩阵时，排除集合直接移除相应输出项，其余项保留有符号系数。该段跳过吸附、扩散和功率重分配。矩阵结束时从当前采样点恢复位置与扩散计算。

## 物理点几何

`SceneElement::point_geometry` 为物理点指定参考屏幕和径向区间。方向由 `PhysicalRamp` 位置向量给出。原有位置向量的长度沿用方向渲染语义，径向距离独立记录。手工构造零半径的点时也需给出非零方向向量。[DTS-UHD 绑定器](formats/dts-uhd-objects.md#画面联动与径向扩散)直接提供单位向量。

**屏幕映射。** 参考屏幕的水平半角为 `w = width_azimuth / 2`，垂直半角为 `h = atan(tan(w) / aspect_ratio)`，水平半角为 90° 时垂直半角取 90°。当方位角和仰角同时落在闭区间 `[−w,w]` 和 `[−h,h]` 中，分别线性映射到[播放屏幕](#adm-屏幕)的右至左、下至上边界。吸附候选限于播放屏幕范围内的可用扬声器。屏外位置或关闭播放屏幕时，保留原方向与原吸附规则。角向扩散以映射和吸附后的中心计算。此规则只约束声源中心，扩散和幻像定位仍可用到屏外扬声器。

**归一化距离。** 默认 EAR 模式在每个角向采样方向上，对半径 `d` 以距离 `min(d, 1)` 送入 libear，线性幅度乘 `1 / max(1, d)`。单位球内按 libear 的距离规则展宽，原点也有有限输出。球外保持单位球上的角向分布，距离加倍时声压幅度减半。PSR 在单位球内按半径混合等功率分布与方向功率，球外使用相同的幅度衰减。

**径向区间。** 主半径和辅助半径在区间内保持各自的值。半径相等时计算一次。两端半径不同时，对各扬声器取两端增益平方的算术平均，角向样本按所选声像模式的积分权重合成。以 0.5 和 2 为端点、单位增益的点为例，归一化总功率为 `(1 + 0.25) / 2 = 0.625`。排除与平滑仍按[物理点空间控制](#物理点空间控制)处理。

角向扩散与径向区间各自计时。布局矩阵生效期间直接使用矩阵目标增益及输出排除，结束时恢复当期方向、屏幕与扩散参数。双耳在虚拟扬声器阶段应用相同规则。

## 物理点对象增益平滑

`SceneFrame::create(data, smoothing)` 接受按 `ElementId` 索引的 `ObjectSmoothing`。物理点对象按 ID 指定指数平滑系数，范围为 `0 < λ < 1`。省略对应于零。`gain_smoothing(id)` 可查询当前值。复制场景时用 `SceneFrame::create(frame.data(), frame.smoothing(), frame.output_gains(), frame.gain_history_resets())` 保留平滑系数、输出增益和逐元素重置标志。

声像器先根据当前位置和对象振幅得到每路扬声器的目标增益 `t[n]`。对每个元素和每路扬声器独立执行以下操作。

```text
g[n] = (1 - λ) × t[n] + λ × g[n - 1]
out[n] += waveform[n] × g[n]
```

新对象从零起步，静音样本照常推进状态。`gain_history_resets()` 中的元素即使复用了上一帧的 ID，也从本帧首样本起清空各路平滑历史。其他元素及双耳卷积尾音照常延续。λ 为零时，最后一个目标增益作为下一帧的初值。相邻帧按元素 ID 衔接，元素排序和输入平面号可变。渲染器接受整帧时才提交历史，失败重试沿用上一成功帧的末值。物理对象离开活动集、渲染器重置或切换到新布局时，相关历史清空。双耳滤波器切换沿用同一组虚拟扬声器的增益，各滤波器独立排空卷积尾音。

[渲染测试](../tests/renderer_tests.cpp)覆盖任意分块、静音、消失后重新出现和失败重试。[双耳测试](../tests/scene_binaural_tests.cpp)对照解析计算的扬声器信号，覆盖声源换位、裁剪、滤波器切换与尾音。

## 场景输出增益

场景帧可提供一组按全频声道数递增的线性增益。扬声器渲染先排除 LFE1、LFE2，选择首个不小于目标全频数的阈值。高于全部阈值时取末项。选中的乘数作用于所有输出平面，包括低频。双耳渲染使用两路输出对应的增益。空表按单位增益处理。

`EarRenderer` 在各元素合成后分别缩放直达声与扩散声，再推进直达声延迟、去相关及双耳滤波。对象平滑继续追踪原有的扬声器系数。上一帧已进入滤波器的信号沿用当时的电平。数值超出浮点范围时返回 `numeric_overflow`，渲染时钟与历史保持原位。

[DTS-UHD](formats/dts-uhd-objects.md#呈现增益) 使用这一接口传递四档输出增益。手动创建场景和跨语言重建的字段见[宿主接口](HOST_API.md#场景输出增益)。

## 坐标与身份

物理 Cartesian 坐标为 x 向右、y 向前、z 向上；极坐标使用角度制，方位角正值朝左，仰角正值朝上。`distance` 与 Cartesian 分量使用调用方统一指定的距离单位。参考方向、方位角和层级身份依据 [ITU-R BS.2051-3 §3 与表 1](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2051-3-202205-I!!PDF-E.pdf)。

物理球面转换为：

```text
x = -distance × cos(elevation) × sin(azimuth)
y =  distance × cos(elevation) × cos(azimuth)
z =  distance × sin(elevation)
```

`to_cartesian` 和 `to_polar` 实现该物理转换。ADM Cartesian 对象使用扬声器立方体。选择默认的极坐标转换时，应使用 [BS.2127 §10 对应的 libear conversion API](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/include/ear/conversion.hpp)，同时处理位置及 extent。

### ADM Cartesian 坐标

ADM Cartesian 位置为 X 向右、Y 向前、Z 向上，扬声器立方体在三轴上各占 −1…1，场景帧按原样保留。通用场景渲染器的默认模式用 [BS.2127 §10](https://www.itu.int/rec/R-REC-BS.2127/en) 的点转换（libear `pointCartToPolar`，对应 Python EAR `point_cart_to_polar`）求出方位、仰角和距离，交给 polar 点源面板器或 DirectSpeakers 面板器。转换后的距离等于 max(|X|, |Y|, |Z|)，渲染器直接按此计算以免舍入，立方体表面即单位距离，其他点按[距离规则](#adm-距离)处理。运动在两个端点的扬声器增益之间插值，分数端点的处理与 polar 相同。DirectSpeakers 先按标签与 common pack 路由，标签对应不到目标扬声器时才使用转换后的位置。Cartesian 范围和屏幕锁需要下面的原生选项。

默认的转换路径与 Python EAR 先 `to_polar` 再渲染的结果相同。对照参考为 Python EAR 5bb17b4：对象经 `to_polar` 后由 GainCalc 计算，7.1.4 与 5.1.4 各 14 个表面点（四个侧面、顶面、底面、棱与角）的增益与渲染器相差不超过 6e−8；7.1.4 床的 12 个标签带 Cartesian 位置时各自保留扬声器，与 Python EAR 的 Cartesian DirectSpeakers 结果相同；5.1.4 缺少的标签及无标签通道按转换后的位置分配，与 Python EAR 在该位置的结果一致。同一批点用 allocentric 计算时，落在扬声器方向上的位置两者相同，其他位置差异可达 0.78，例如 7.1.4 的后左角 (−1, −1, 0)：转换路径分配到侧环绕与后环绕，allocentric 只给后环绕。测试见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

`EarRendererOptions.adm_allocentric_direct` 启用 [Cartesian DirectSpeakers 路由](../src/renderers/allocentric_direct.hpp)。按 [BS.2127-1 §§6.3、8、11.3](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en) 先查 common pack 映射，再按 LFE 身份和标签匹配。仅指定低通频率时，LFE 判定上限为 120 Hz。目标没有 LFE 时该路静音。其余信号按 X、Y、Z 范围匹配唯一最近的扬声器，匹配为空或距离并列时使用立方体点声像器。X 上的左右锁和 Z 上的上下锁作用于标称点，显式范围保持原值。位置及范围见 [BS.2076-3 表 A1-14](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en)。

`EarRendererOptions.adm_allocentric` 为真时，[原生声像器](../src/renderers/allocentric.hpp)按 [BS.2127-1 §§7.3、11.2](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en) 计算 Cartesian Objects。点位置在 X 和 Y 轴上限制到 [−1,1]。现有布局的最低一层是水平面，Z 限制到 [0,1]。先在层之间、再在同层的行之间和行内扬声器之间分配增益。每轴用相邻位置间的正弦和余弦权重。LFE 独立于全频分配。

标准布局使用表 5–8 与表 13–14 的位置。顶侧 5.1.2、5.1.6、顶侧 7.1.2、7.1.6、9.1、9.1.2、9.1.4 和 9.1.6 是 OOA 组合布局，顶侧及前宽对使用表 12 中的 U±090 和 M±060。输出按扬声器身份映射到宿主声道。双耳模式先渲染到虚拟扬声器布局。

非零尺寸的计算沿三轴分解 40 × 40 × 20 网格，合成内部和六个边界面的贡献，再按有效尺寸与点源响应交叉淡化。边界权重及 Z 轴余弦按 [ITU 随附参考实现](https://www.itu.int/dms_pub/itu-r/oth/0a/07/R0A0700003E0001ZIPE.zip) 的数值约定。[BS.2076-3 表 A1-18](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=25) 将 X、Y、Z 尺寸分别定义为 `width`、`depth`、`height`。Python EAR 5bb17b4 的上层封装传递 Y 和 Z 的顺序不同。[对照测试](VALIDATION.md#abi-156-的对象声像和矩阵链)对非对称尺寸显式指定各轴。

### ADM 对象尺寸

在默认模式下，ADM 对象的 width、height、depth 交给 libear 的 polar extent 面板器（BS.2127 的扩展源处理，对应 Python EAR 的 `PolarExtentHandler`）：polar 的 width、height 以度计，depth 使源在距离 1 ± depth/2 两处计算后合成；Cartesian 尺寸先随位置按 §10 转换。扩展源的增益功率归一，全为零时与点源相同。块之间尺寸变化时，与位置一样在两个端点的增益向量之间插值。

对照参考为 Python EAR 5bb17b4 的 GainCalc：7.1.4 与 5.1.4 各 12 组 polar 尺寸（窄宽、高窄、顶部、底部、只有 depth、两向 360° 等）和 6 组 Cartesian 尺寸（经 `to_polar`），渲染器与之相差不超过 1e−6，每组增益的平方和为 1。全向的 polar 360°×360° 与 Cartesian 尺寸 1 在两边给出相同的增益。测试另核对尺寸沿运动变化时任意分块的输出逐样本相同，见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

### ADM 距离

ADM 对象的距离交给 libear 的 polar extent 面板器，与 Python EAR 的 `PolarExtentHandler` 一致：距离不改变增益，增益平方和始终为 1；距离 d 只通过 BS.2127 的 extent 修正改变 width、height，d < 1 时放大、d > 1 时缩小，修正量由 4·atan2(s, d) 与 4·atan2(s, 1) 的比较给出（s 为 width/height 在 0…360° 间映射到的 0.2…1）。距离小于 1 的点源随之展开，距离 0 时与 360°×360° 的源相同；距离大于 1 的点源保持为点源。depth 在 d ± depth/2 两处计算后合成。

对照参考为 Python EAR 5bb17b4 的 GainCalc：7.1.4 与 5.1.4 各 12 组 polar 距离（0、0.05…0.9、1.5…3，含尺寸与 depth）和 6 组 Cartesian 位置（立方体内部、中心与外部，经 `to_polar`），渲染器与之相差不超过 1e−6，每组增益平方和为 1。测试另核对：距离 4 的点源与距离 1 相同；原点与立方体中心都等于 360°×360° 的源；距离沿运动变化时任意分块输出逐样本相同，见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

### ADM channelLock

polar 对象的 channelLock 在扩展之前把位置移到最近的扬声器，与 Python EAR 的 `EgoChannelLockHandler` 一致：比较对象位置与各方向性扬声器实际位置（单位距离）之间的笛卡尔距离，`maxDistance` 之外的扬声器不参与，等距（相差 1e−5 以内）时依次取 |仰角|、仰角、|方位|、方位最小者，移到扬声器后距离为 1。对照参考为 Python EAR 5bb17b4 的 GainCalc：7.1.4 与 5.1.4 各 14 组（有无 maxDistance、两扬声器正中的平局、近距离、带尺寸与 depth、maxDistance 内没有扬声器而不锁定），渲染器与之相差不超过 1e−6，见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

### ADM objectDivergence

polar 对象的 objectDivergence 在 channelLock 之后、扩展之前把对象分成中心源与左右两个源，与 Python EAR 的 `diverge` 一致：权重为 (1 − v)/(v + 1) 与 v/(v + 1)，两侧源在对象自身坐标系中向左右各转 azimuthRange，三者分别经扩展面板器后按权重求功率和，总功率不变。对照参考为 Python EAR 5bb17b4 的 GainCalc：7.1.4 与 5.1.4 各 10 组（不同值与范围、仰角、近距离、带尺寸与 depth、范围 180°），渲染器与之相差不超过 1e−6，每组增益平方和为 1，见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

### ADM zoneExclusion

polar 对象的 zoneExclusion 在发散之后作用于增益，与 Python EAR 的 `ZoneExclusionHandler` 和 `ZoneExclusionDownmix` 一致：按标称位置判断哪些方向性扬声器落在区域内，被排除者的功率按各自的优先级组（同层优先、换层时先向上，不跨越前后，距离，前后距离）平分给组内未被排除的扬声器。对照参考为 Python EAR 5bb17b4 的 GainCalc：7.1.4 与 5.1.4 各 10 组区域（polar 与 Cartesian、跨越 180° 的方位范围、整层、两个区域、全部排除）及 2 组 channelLock、发散与区域同时出现的情形，渲染器与之相差不超过 1e−6，见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

### ADM 屏幕

渲染器创建时接收实际屏幕（`EarRendererOptions::screen`，C 接口为 `ooa_render_config` 的 `adm_screen_mode` 与 `adm_screen`），默认为 BS.2076 默认屏幕，与 Python EAR 的布局默认值相同；也可以给定 polar 或 Cartesian 屏幕，或不使用屏幕。边界无法确定的屏幕在创建时返回 `invalid_screen`。polar 对象的位置在 channelLock 之前先经屏幕缩放、再经屏幕边缘锁定，与 Python EAR 的 `ScreenScaleHandler` 和 `ScreenEdgeLockHandler` 一致：屏幕边界由中心与两个半宽向量求出；`screenRef` 的方位与仰角从参考屏幕的边界分段线性地映射到实际屏幕的边界，距离不变；`screenEdgeLock` 把方位或仰角设为实际屏幕相应边的值。ADM DirectSpeakers 在标签未决定路由时，把标称位置锁到屏幕边，bounds 不变。

对照参考为 Python EAR 5bb17b4 的 GainCalc 与 DirectSpeakersPanner，布局带有实际屏幕：7.1.4 与 5.1.4 各 14 组屏幕缩放（polar 与 Cartesian 的参考屏幕和实际屏幕、偏离中心与倾斜的屏幕、屏幕之外与身后的位置、`screenRef` 为 0、没有实际屏幕）、10 组边缘锁定、3 组缩放与锁定和 channelLock 同时出现，以及 7 组 DirectSpeakers 边缘锁定（含 bounds）；渲染器与之相差不超过 1e−6，见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

### ADM diffuse

ADM 对象的增益按 diffuse 拆成直达部分 √(1 − d) 与扩散部分 √d，两组增益在块之间分别线性插值，与 Python EAR 的 `direct_diffuse_split` 和 `InterpGains` 一致。扩散部分按输出声道求和，经 libear `designDecorrelators` 设计的 512 抽头随机相位全通滤波器（与 Python EAR 的 `design_decorrelators` 相同）；直达部分及 DirectSpeakers 和声道床延迟 `decorrelatorCompensationDelay()` = 255 个样本。滤波与延迟的历史跨帧保留，因此任意分帧的输出逐样本相同；`reset` 清空历史，`flush` 交付最后一帧之后的 511 个样本（C 接口为 `renderer_drain` 报告 `OOA_NEED_OUTPUT`、`renderer_drain_audio` 交付）。只有通过的帧才更新历史。去相关在创建时开启（`EarRendererOptions::decorrelate`，C 接口为 `ooa_render_config.decorrelation`），需要具名目标布局；未开启时带 diffuse 的对象返回 `diffuse_without_decorrelation`，其他输出不受影响。

对照参考为 Python EAR 5bb17b4 的完整 `Renderer`，输入为可在两边逐样本复现的伪随机信号：5.1 上半扩散的点源、7.1.4 上全扩散的扩展源、5.1 上由直达经块插值变为扩散再变回的三块对象，以及 7.1.4 上的纯直达源。EAR 把输出对齐到输入并在输入末端截断，本渲染器整体延迟 255 个样本，因此其第 i + 255 个样本对应 EAR 的第 i 个样本；24 个采样点与各声道能量相差不超过 1e−5。测试另核对：按不同帧长渲染与 reset 后重渲染的输出相同；不带 diffuse 的输出恰为不去相关的输出延迟 255 个样本；扩散脉冲的响应正好 512 个样本、能量为 1，见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

直达混音进入延迟线前检查样本的有限性。扩散混音由 FIR 的首抽头立即读取，处理帧与排出尾部均校验滤波叠加后的 PCM。溢出返回 `numeric_overflow`，保留 C++ 渲染器原有历史、样本位置和排空状态。C 接口返回 `OOA_DEPENDENCY_ERROR`，宿主可调用 `renderer_reset` 清空状态后重放。

命名角色与 custom ID 决定扬声器身份，位置决定实际几何。`top_front`、`top_side`、`top_middle` 是独立角色；宿主适配器依据真实端点语义建立映射。custom 角色使用正整数 ID，允许任意有效方向和正距离。LFE 的位置可省略，LFE 的信号路由由独立身份表达。

`validate_layout` 检查身份唯一、坐标有限、角度范围和位置完整性。其职责是验证几何描述；具体 renderer 的三角剖分、层数、共面位置及标准安装范围由 renderer 准入规则检查。

具名布局的 `EarRenderer` 在工作线程构造实际 panner，并检查方向性扬声器所在位置的单位点源响应。后端缺少方向覆盖或端点响应不符时，安装仍可用于已声明的声道床身份路由；对象处理返回对应能力错误。通过端点验证的安装在运行时继续检查实际请求方向的后端结果。连续空间的数值资格独立于端点检查。

### IAMF 位置与增益

IAMF 对象的位置（`IamfPositionRamp`）与增益（`IamfGainTrack`）保留 IAMF 7.5 节的语义：每段对应一个参数子块，带原始起止样本，STEP 保持，线性按样本比例移动，贝塞尔的采样时刻本身是经过起点、控制点与终点的二次贝塞尔，按样本解出参数再取值；极坐标的线性子块沿最短大圆弧移动方向、距离线性。`iamf_curve_value`、`iamf_position_at` 与 `iamf_gain_db_at` 给出任一样本的值。渲染器在运动中的子块内逐样本求位置并计算点源增益，与物理轨迹相同；保持的位置只计算一次。极坐标按 ADM polar 点源处理（距离同 ADM 距离），笛卡尔位置经 BS.2127 第 10 节换算（与 OAR 的换算相同）。各条增益轨在每个样本求 dB 值、相加后换成线性幅度，先作用于对象信号再摇移；声道床的增益轨作用于每个声道，声道按角色路由。OAR 以自己的摇移器渲染同一 IAMF 帧，两者只在扬声器方向上一致。

### HOA

HOA 元素按 BS.2127（Python EAR 的 HOA 解码器设计）解码：球面上一组求积点 p 处的点源增益 G(p)（具名布局使用 libear，[自定义阵列](#通用场景自定义阵列)使用 Shepard 权重）乘以各分量 N3D 实球谐函数 Y(p)（BS.2076-2 第 9.1 节，不含 Condon–Shortley 相位）并按求积权重求和，得到解码矩阵 D = Σ w_p G(p) Y(p)ᵀ（F. Zotter 与 M. Frank 的 AllRAD）；再整体缩放，使球面上的平均输出功率 Σ w_p |D Y(p)|² 为 1；最后每列从 N3D 换算到元素的归一化（SN3D 乘 √(2n+1)，FuMa 按 BS.2076-2 第 9.2 节，只到 3 阶）。各分量信号先乘以元素的 IAMF 增益轨（与对象相同），再按矩阵混入扬声器，LFE 不接收 HOA。按阶与度缓存各 N3D 列，利用正交性按当前分量集合的列平方和归一化。平面布局上的纯垂直偶极等零投影保持静音，点源增益在首次遇到 HOA 元素时计算一次。只有能摇移对象的目标（`supports_objects()`）解码 HOA，其余返回 `unsupported_hoa`。[近场补偿](#hoa-近场补偿)先于矩阵解码。

求积点与 EAR 不同。EAR 用 Gräf 与 Potts 计算的 5200 点近似球面 100-设计（libear 与 Python EAR 都附带该数据文件，只注明取自作者主页，原页面没有写明使用条款，本库的 libear 构建因此不含它与 libear 的 HOA 组件）。这里的求积点由代码算出：sin(仰角) 上 51 个 Gauss–Legendre 节点乘以 102 个等间隔方位，共 5202 点、各带权重，对 101 次以内的球谐函数精确，与 100-设计的精度相当；不引入数据文件。对照参考为 Python EAR 5bb17b4：用 EAR 自己的点源摇移器、球谐函数与 AllRAD 公式在同一组求积点上计算 2.0、5.1、5.1.4、7.1.4、9.1.6 的三阶 SN3D 解码矩阵，渲染器与之相差不超过 2.5×10⁻⁸；与 EAR 用 5200 点设计得到的矩阵相差不超过 3.5×10⁻⁴（2.0 为 1.2×10⁻⁴，5.1 为 3.5×10⁻⁴，其余约 2.5×10⁻⁴–2.9×10⁻⁴），即两种求积点之差。

### HOA 近场补偿

`nfcRefDist` 是制作时的参考扬声器距离，单位为米，见 [BS.2076-3 §11.3](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=68)。参考值为零或缺省时直接按原分量解码。正值需要宿主提供实际或虚拟等距扬声器半径。OOA 采用 [Daniel 2003](https://aes.org/publications/elibrary/elibrary-page/?id=12321) 的半径转换。此项扩展以独立滤波公式验证，EAR 对照覆盖其后的 AllRAD 解码。

对阶数 `n`、制作半径 `Rref`、播放半径 `Rplay`，采用声速 `c = 343 m/s` 和采样率 `fs`。按以下关系在各分量上实现级联滤波。

```text
F_n(r,s) = Σ[k=0..n] (n+k)! / ((n−k)! k!) · (c / (2 r s))^k
H_n(s)   = F_n(Rref,s) / F_n(Rplay,s)
s        = 2 fs (1 − z⁻¹) / (1 + z⁻¹)
```

两端半径取 0.1 至 100 米，转换覆盖 1 至 7 阶及 8 至 384 kHz。零阶和相同半径在该距离域内原样通过。**直流增益为 `(Rplay/Rref)^n`**。播放半径远大于制作半径时，低频增益可能很高。宿主需按实际距离和阶数留出电平余量。滤波结果超出有限 float 范围时返回错误。

处理顺序为分量增益、半径转换、AllRAD 扬声器混合。`codec_valid` 之外的输入以零推进滤波器。状态按元素、信号、阶、度、归一化和参考半径区分。连续分块保留历史，克隆复制历史，重置或元素离开后清除历史。转换与局部替换矩阵互斥。近场滤波本身没有额外的整样本延迟，随元素结束，不单独排空。双耳卷积和去相关器保留各自的延迟与尾部。

### 双耳输出

原生 OAMD 路径先以 7.1.4 生成 12 路信号，再按角色送入下述虚拟扬声器的对应输入。床、动态对象和 ISF 的增益由原生算法确定，双耳阶段复用滤波、姿态和排空逻辑。原生解码时间与基础 PCM 时间各自独立，双耳输入以重构帧的起点和有效区间为准。见[宿主接口](HOST_API.md#原生双耳输出)。

内部的 `SceneBinauralRenderer`（`src/renderers/scene_binaural.hpp`，C 接口为场景 profile 的 `OOA_BINAURAL` 布局）把任意场景帧渲染为左、右耳两路 PCM：场景先由 `EarRenderer` 渲染到一组虚拟扬声器，再由固定的 liboar 双耳渲染器（OBR）编码为三阶 Ambisonics 并与双耳滤波器卷积。上文对 ADM 尺寸、发散、区域排除、屏幕、diffuse 以及 HOA 与 IAMF 增益的处理因此全部适用，与扬声器目标相同。IAMF 帧仍可经 [OAR 渲染器](formats/iamf-oar.md#oar-渲染器)直接得到双耳输出。

- 虚拟扬声器：OBR 9.1.6 布局的 15 个方向，即中层 0°、±30°、±60°、±90°、±135° 与仰角 45° 的上层 ±45°、±90°、±135°。位于这些方向的声源与 OBR 直接渲染同方向对象的结果相同，其间的声源是相邻虚拟扬声器之间的幻像。
- LFE：OBR 的 9.1.6 布局把 LFE1 放在方位 45°、仰角 −30°，会偏向左耳；这里改为 OBR 其他布局使用的方位 0°、仰角 −30°，两耳相同。LFE2 并入 LFE。不施加 LFE 重放增益。
- 声道床：角色在虚拟布局中的声道送到对应的虚拟扬声器。其余声道作为点声源渲染在自带的位置，没有位置时取角色的 BS.2051 名义方向：环绕 ±110°、后中 180°、顶前中（0°，45°）、顶中 ±90°（仰角 45°）、正顶 90°。两者都没有的声道返回 `missing_speaker`。ADM DirectSpeakers 按 BS.2127 的规则匹配标签或回退到点声源。
- 场景滤波器采用 liboar 内置的三套 48 kHz 数据之一，缺省为 `oar-ambient`，来源、映射与摘要见[双耳数据](formats/iamf-oar.md#双耳数据)。内部渲染器也可选用配置中登记的[外部 HRTF](#外部-hrtf)。限幅器保持关闭，输出是线性渲染结果。
- 切换滤波器：`select_filters()` 从下一帧起生效。之后的声音从第一个样本起经过新的一套，之前的声音在原来的一套中自然衰减完，两者相加，等于两个渲染器各渲染自己那段信号的和；在帧边界没有截断或重复。切回仍在衰减的一套时继续使用它，仅使用内置响应时最多同时运行三个实例。选择在 `reset()` 之后保留。
- 块、延迟与尾部：OBR 按固定长度的块（32–16384，默认 256）卷积，而场景帧可以是任意长度（ADM 读取器在场景边界交付较短的帧）。渲染器攒满一块再卷积，输出因此固定晚 `block_samples − 1` 个样本，任意分帧的输出逐样本相同。`delay_samples()` 报告这一延迟（开启去相关时另加 255）；`tail_samples()` 为滤波器长度减一（8191，`oar-direct` 为 255）加上该延迟（去相关时另加 511），由 `flush()` 交付；切换后较长的一套尚未衰减完时，`pending_tail_samples()` 相应更大。滤波器自身的主峰约在输入样本之后 104 个样本（2.2 ms），不计入报告的延迟。块越短，计算量越大：本机（Windows 11 虚拟机，Release）渲染一个对象的用时为 32 样本块 0.49、64 为 0.23、128 为 0.12、256 为 0.07、512 及以上约 0.05 倍实时。
- codec-valid 区间之外的样本先置零，避免滤波器把编码填充扩散到有效样本。
- 头部姿态见[下节](#头部姿态)。
- 被拒绝的帧不改变渲染器。liboar 失败或滤波输出溢出之后，帧返回 `backend_failure`，直到 `reset()`；`reset()` 之后与新实例相同。

### 头部姿态

双耳渲染器接受宿主给出的头部姿态，使声源在头转动时停在场景中的原位。设备访问、传感器滤波与预测都在宿主一侧，库只消费带时间戳的姿态。场景双耳渲染器、IAMF 的 OAR 双耳渲染器与 [TrueHD 双耳读取器](HOST_API.md#truehd-预排头部运动)使用相同的约定（`HeadPose`，`ooa/head_pose.hpp`）。TrueHD 先渲染到 7.1.4 声床，再经场景双耳渲染器，姿态以声床时钟计：

- 坐标：单位四元数 (w, x, y, z)，表示从头部坐标轴到场景坐标轴的旋转，两者都是 x 向右、y 向前、z 向上。向左转 a 为 (cos(a/2), 0, 0, sin(a/2))，抬头 a 为 (cos(a/2), sin(a/2), 0, 0)，头向右肩倾斜 a 为 (cos(a/2), 0, sin(a/2), 0)。p·q 表示在姿态 p 的基础上绕头部自身的轴再转 q。长度与 1 相差超过 0.001 或含非有限值的四元数被拒绝，其余归一化。
- 时间：每个姿态对应帧时钟上的一个样本（与 `start_sample` 相同），作用于该样本的声音；去相关的 255 样本延迟已计入，输出延迟由宿主按 `delay_samples` 换算。姿态按时间顺序、在所涉及的帧之前给出，与最后一个同一样本的姿态取代它，更早的被拒绝。
- 插值：相邻两个姿态之间沿最短路径匀速转动（slerp）；第一个之前保持第一个，最后一个之后保持最后一个。没有给出姿态时头朝 +y。
- 更新粒度：liboar 在每块末尾取一次姿态，块内从上一块的姿态以 32 个样本为一步转到新姿态；场景渲染器的块从流起点起每 `block_samples` 个样本一块，OAR 渲染器的块即一帧，首块全程使用其末尾的姿态。liboar 累积不足 1° 的变化。通用场景在此基础上留出 0.0001° 的单精度换算余量，避免不同滤波器实例在门限处采用不同的姿态。迟到的姿态在一块之内转到位。
- 范围：场景渲染器的全部声源（含 LFE）随场景固定。IAMF 元素中 `headphones_rendering_mode` 为头部锁定的元素与按立体声渲染的声道元素随头转动。
- `reset()` 丢弃全部姿态；切换滤波器时新的一套从当时的姿态开始。

### 头姿与滤波历史

[场景双耳快照](HOST_API.md#双耳头姿快照)同时记录已渲染的转动与后续轨迹。后提交的姿态会改变插值区间，已经送入滤波器的样本则沿用当时的转动。各副本共享只读轨迹，分别维护插值位置。修改轨迹时只复制当前锚点与后续姿态。

长度为 L 的滤波器保存最近 `ceil(L / block_samples)` 个完整输入块，另存当前未满块。各滤波器共用一条按块记录的轨迹，最多保留最长活动历史所需的块数加一个起始姿态。静音块也推进转动。接近正前方时，还保留进入旋转阈值前的姿态，供新实例用静音重建起始方向。

副本首次收到整块输入或排空时，按每套滤波器的历史长度恢复卷积。先前未启用跟踪的块沿用原始方向，已跟踪的块逐块重放实际转动。等待交付的双耳 PCM 单独保存，恢复过程保持原延迟和尾音长度。

### 外部 HRTF

`SceneBinauralConfig::external_filters` 登记 liboar 之外的头相关响应，按名称选用、切换和复制。外部数据由库自带的球谐双耳引擎（`src/renderers/sh_binaural.hpp`）渲染，虚拟扬声器、LFE 方向、块长、延迟、尾部、头部姿态与快照规则与上文相同。通用场景的外部响应由内部 C++ 渲染器使用。宿主可分别向 [TrueHD](formats/truehd.md#外部双耳滤波器) 与 [IAMF/OAR](HOST_API.md#oar-外部双耳滤波器) 提交预计算的三阶 ACN/SN3D 响应。

**来源。** 验收采用 [SADIE II](https://www.york.ac.uk/sadie-project/database.html) 数据库中 D2（KEMAR 人工头）的两份实测响应，来自 [University of York 的 D2_HRIR_SOFA.zip](https://doi.org/10.5281/zenodo.12092466)。两份文件各含 8,802 个方向。数据版权归 University of York（2018），以 Apache License 2.0 发布，使用时须注明数据集并引用 [DOI 10.3390/app8112029](https://doi.org/10.3390/app8112029)。测试通过 CMake 变量 `OOA_TEST_SOFA` 指定其中一份本地文件。`provenance()` 记录文件摘要及标题、数据库、受试者、机构、许可与参考文献属性。

| 采样率 | 文件 | SHA-256 |
| --- | --- | --- |
| 48 kHz | `D2_48K_24bit_256tap_FIR_SOFA.sofa` | `bb4f3d4126e686f438c4dcd8c11541e62393c0d90db1da6f17d1dd13d01c8ef7` |
| 96 kHz | `D2_96K_24bit_512tap_FIR_SOFA.sofa` | `524bb44563c7d4c4ae3b5751c2a02be92aa004fadc8fa71d256bdd5b1d84e268` |

**格式。** 固定的 [libmysofa 读取器](../third_party/mysofa/README.md)从内存读取 AES69（SOFA）`SimpleFreeFieldHRIR` 文件，上限 256 MiB。数据类型为 FIR，`Data.IR` 的轴顺序为测量方向、接收点、抽头（M、R、N）。要求两个笛卡尔坐标接收点、单一采样率 48 或 96 kHz、全零 `Data.Delay`、16–2048 个抽头、16–16384 个测量方向。听者朝向为 SOFA 缺省的 x 向前、z 向上。拟合保留响应的原始采样率和长度，测量距离由数据提供方处理。

**坐标。** `SourcePosition` 可为球坐标（度）或笛卡尔坐标。方位角从正前方向左为正，仰角向上为正，与场景坐标一致。y 较大的接收点为左耳。

**采样率。** `Data.SamplingRate` 同时决定拟合的频率刻度与滤波器的采样率。场景帧、IAMF/OAR 和内置响应使用 48 kHz。[TrueHD 双耳输出](formats/truehd.md#外部双耳滤波器)可用 96 kHz 响应直接处理同速的 7.1.4 声床。选择 48 kHz 响应处理 96 kHz 节目时，低通和抽取作用于声床。每个渲染器只允许在相同采样率的响应之间切换。

**拟合。** 以三阶球谐（ACN、SN3D，与 liboar 的编码相同）表示每只耳朵。先把全部响应提前同一起点，即任一响应首次达到自身峰值十分之一（−20 dB）的最早样本。2 kHz 以下对复数响应做加权最小二乘拟合。2 kHz 及以上用 MagLS 只拟合幅度，各方向的相位取低一个频点的拟合结果（Schörkhuber、Zaunschirm、Höldrich，2018）。FFT 长度为 K 时，MagLS 从频点 `ceil(2000 × K / 采样率)` 开始，频点从零编号。权重为球面距离严格小于 10° 的测点数的倒数，含自身，用来抵消两极附近的密集采样。两条单位向量的点积须超过 `cos(10°) + 16ε`，ε 为双精度机器精度。边界附近约 1.2 × 10⁻¹² 度归入外侧，使正好相距 10° 的测点在融合乘加开关下得到一致的判定。拟合后再延迟回原起点，滤波器长度等于测量长度。最后整体缩放到单位扩散场能量。方向均匀随机、能量为 1 的声源在每只耳朵平均留下能量 1，取两耳平均。SADIE II D2 在 48 和 96 kHz 下的缩放分别约为 +4.98 和 +1.76 dB。liboar `oar-direct` 的扩散场能量按同一定义约为 0.49（−3.1 dB），两者切换时响度不同。以上起点、截止频率、权重和归一化均为 OOA 定义。

**延迟。** `delay_samples()` 报告分块延迟 `block_samples − 1`。滤波器内的时间位置另计。下表列出全部测量的共同起点 `onset()` 和正前方响应中绝对值最大的采样点，左右耳分别列出，均从零计数。

| 采样率 | 共同起点 | 原始测量主峰（左 / 右） | 三阶拟合主峰（左 / 右） |
| --- | ---: | ---: | ---: |
| 48 kHz | 52 | 107 / 110 | 53 / 53 |
| 96 kHz | 105 | 222 / 220 | 106 / 107 |

**精度。** 7.1.4 声床的 12 个虚拟方向在两份文件中都有实测响应，包含仰角 45° 的四个顶层方向和仰角 −30° 的 LFE。逐路输入单位脉冲，去除分块延迟后，左右耳输出与拟合的 16 个球谐分量直接求和的逐样本差均小于 10⁻⁵。

下表比较拟合后的输出和同方向的原始测量。耳间时差（ITD）按 1.5 kHz 以下的互谱估计，负值表示左耳先到。耳间声级差（ILD）取左右耳能量比的分贝值。幅度误差按拟合增益还原后，在 200 Hz 至 16 kHz 内对两耳各频点的分贝差取绝对值再平均。

| 采样率 | 方位 | ITD 样本（拟合 / 实测） | ILD dB（拟合 / 实测） | 平均幅度误差 |
| --- | --- | ---: | ---: | ---: |
| 48 kHz | 正前 | 1 / 1 | −0.6 / −1.0 | 1.28 dB |
| 48 kHz | 正左 | −34 / −34 | 14.9 / 17.1 | 3.35 dB |
| 48 kHz | 正右 | 35 / 34 | −15.6 / −18.1 | 4.04 dB |
| 96 kHz | 正前 | 1 / 2 | −0.6 / −0.9 | 1.28 dB |
| 96 kHz | 正左 | −69 / −68 | 15.1 / 17.1 | 3.35 dB |
| 96 kHz | 正右 | 69 / 68 | −15.9 / −18.4 | 4.04 dB |

两档采样率的侧向声级差均小于实测值。以上数值描述 D2 的三阶近似，个体听感和其他测量集需分别评估。

**头部转动与快照。** 球谐声场按头部姿态旋转，规则与 liboar 相同：跟踪开始后的第一块直接采用姿态，之后每 32 个样本从上一姿态插值，不足 1° 的转动累积，起止都在静止 1° 以内时不旋转。卷积为精确的均匀分段重叠相加，输出只取决于最近 `ceil(L / block_samples) + 1` 块的输入与姿态，因此沿用上节的历史保存与恢复。

**开销。** 文件载入、球谐拟合和卷积计划准备在宿主工作线程完成。渲染器复用 libear 的 KISS FFT 计划及预分配的工作缓冲区。

[等距环测试](../tests/external_hrtf_tests.cpp)在赤道每隔 10° 放置一个测点，左耳脉冲在单位幅度上叠加四阶方位谐波，右耳保持单位幅度。四阶项与全部三阶及以下分量正交，拟合结果只保留全向脉冲。分类偏差会把四阶能量泄漏到低阶分量。

[外部 HRTF 测试](../tests/external_hrtf_tests.cpp)以 64 个方向的合成响应核对 48 和 96 kHz 两种时钟。每行长 65 个样本，左耳脉冲在第 11 个采样点，右耳晚 5 个样本，从零计数。256 点 FFT 下，2 kHz 之前的最后一个频点分别为 10 和 5，均对应 1875 Hz。用直接逆离散傅里叶变换计算两耳参考值，逐样本核对拟合后的声床脉冲响应，容差为 10⁻⁶。

48 kHz 的测试还把 liboar 的 `oar-direct` 三阶数据交给这套引擎，与 liboar 本身对照。绕行声源加 LFE，姿态覆盖首块直接采用、亚度累积、回到静止附近和俯仰与侧倾，块长 256、100、32 时最大差 7.15 × 10⁻⁷–9.54 × 10⁻⁷，峰值约 1.8。中途在 liboar 与外部数据之间切换和快照恢复均通过。SADIE II 的两档测试均核对转头 90° 和抬头 30° 的等效声源方向，以及一秒内匀速转头时的声级差变化。48 kHz 另核对通用场景、IAMF/OAR 和切换滤波器时的快照恢复。96 kHz 使用已渲染声床，在半秒加 13 帧处复制含头姿的状态，比较恢复后的双耳输出与连续渲染结果。

## 布局预设

列表顺序就是对应 PCM 声道顺序。以下预设方向的距离均为 1，LFE 无默认方向。实际扬声器距离、延迟校准与 bass management 由后续宿主配置负责。

| 预设 | 通道 | 顺序与标称位置（方位角，仰角） | 标准关系 |
| --- | ---: | --- | --- |
| `stereo` | 2 | L(+30,0)、R(−30,0) | BS.2051 A / 0+2+0 |
| `surround_5_1` | 6 | L、R、C(0,0)、LFE、Ls(+110,0)、Rs(−110,0) | BS.2051 B / 0+5+0，含 LFE |
| `itu_2_5_0` | 8 | 5.1 后接 Ltf(+30,+30)、Rtf(−30,+30) | BS.2051 C / 2+5+0，含 LFE |
| `surround_5_1_2_top_side` | 8 | 5.1 后接 TSL(+90,+30)、TSR(−90,+30) | OOA 组合预设；高度位置取 U±090 |
| `surround_7_1_2_top_side` | 10 | L、R、C、LFE、SL(+90,0)、SR(−90,0)、RL(+135,0)、RR(−135,0)、TSL、TSR | OOA 组合预设；水平层取 BS.2051 I，高度取 U±090 |

### 7.1.4 及其扩展布局

C 接口的 `OOA_7_1_4`、`OOA_7_1_6`、`OOA_9_1_4`、`OOA_9_1_6` 与 CLI 的同名目标在通用场景渲染器中按扬声器身份对应 BS.2051 布局，各扬声器取实际位置。

| 目标 | 面板布局 | 身份对应 |
| --- | --- | --- |
| 7.1.4（12 路） | BS.2051 J / 4+7+0 | L、R、C、LFE → M±030、M+000、LFE1；侧 → M±090；后 → M±135；顶前 → U±045，位于 (±30, +30)；顶后 → U±135，位于 (±135, +30)。两个顶层位置都在 System J 的允许范围内 |
| 7.1.6（14 路） | 4+7+0 加 U±090 | 7.1.4 加顶侧（±90, +30），位于顶前与顶后之间 |
| 9.1.4（14 路） | 4+7+0 加 M±060 | 7.1.4 加前宽（±60, 0），位于后环绕之后、顶层之前 |
| 9.1.6（16 路） | 4+7+0 加 9+10+3 的 M±060 与 U±090 | 7.1.4 的对应关系，另有前宽 → M±060（±60, 0）、顶侧 → U±090（±90, +30） |

点对象在扬声器方向上只出现在该扬声器，其余方向按 BS.2127 点源面板器分配；DirectSpeakers 按标签和位置路由，目标缺少的通道（例如 9.1.6 床的前宽与顶侧在 7.1.4、5.1.4 上）按 BS.2127 的规则降混。对照参考为 Python EAR 5bb17b4（2.1.0）在相同通道顺序与位置下的结果：7.1.4 经完整对象路径，9.1.6 组合布局没有 allocentric 位置表，用点源面板器（点对象的直达增益即其输出），二者在 7.1.4 上的差异小于 4e−16。渲染器输出与参考的差异不超过 3e−8，测试见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

BS.2051 表 5 的 2+5+0 使用 U±030；表 10 的 U±090 表示侧上方。`5.1.2` 和 `7.1.2` 的数量表示必须附带角色、顺序和位置，才能确定 renderer 输出与设备端点的关系。

`make_channel_permutation(source, target)` 生成 `source_for_target`，语义为 `output[t] = input[source_for_target[t]]`。它要求布局通道数、身份和方向性扬声器的位置一致，位置比较采用相对 Cartesian 容差 1e−9。LFE 重排依据身份，实际低音扬声器位置由校准与 bass management 处理。改变方向或缺失角色时返回明确错误；升配、降混和几何变化交给 renderer。按向量顺序直接接入同数量声道，或把前上方音频仅换成侧上方标签，都无法通过该验证。

## 时间与对象信号引用

`ObjectScene.sample_rate` 定义每秒采样帧数，`ObjectSegment` 采用有符号 64 位采样帧时间。区间为 `[begin_frame, end_frame)`，负值支持 preroll；相邻区间共享边界由后一区间负责，时间空隙返回空状态。改变采样率或播放 epoch 时，调用方建立对应的新场景时间基准。

早期 `ObjectTrack.id` / `pcm_channel` 原型仍用于几何采样验证。当前 `SceneFrame` 通过 `ElementId` 和 `SignalId` 分别表达场景与信号身份，拥有每个 plane 的 PCM，按已声明绑定引用。对象身份与作者 stem 身份分别处理。

`sample_object` 在经过验证且保持只读的轨道上执行 O(log N) 查找，使用物理 Cartesian 位置线性插值与线性幅度增益。增益 0 为静音、1 为单位增益；距离仅描述位置。时间差通过整数计算保留大时间戳下的单帧精度。该函数无分配、无锁、无 I/O；构造、修改和验证场景在工作线程进行。

`EarRenderer` 对物理轨迹与运动中的 IAMF 位置逐采样求位置，再计算相应点源增益。ADM polar 与 Cartesian ramp 在两个端点的扬声器增益向量间插值，端点的距离与尺寸按上文的规则计算，默认模式先转换 Cartesian 位置。两条路径保留各自的时间语义。跨帧沿用原始 ramp 起止时间，不规则切分保持相同 PCM。相同 epoch 内的处理连续推进，reset 建立新的时间基准。

## 原生床与播放参考

`DirectSpeakers::surround_reference` 默认采用 `as_labelled`，具名与 custom 床按原身份路由。`side_pair` 明确将该床的原生 Ls/Rs 投向侧方端点，其他声道沿用其身份。源解码器根据原生呈现选择该参考，物理输出布局独立保存。手工构造的床若在投影后产生身份冲突，会在 SceneFrame 创建时被拒绝。

E-AC-3 的 Ls/Rs 统一存为 `surround_left/right`，后环绕及 surround-direct 各有独立身份。对于水平层恰由 L/R/C/Ls/Rs/后环绕对组成的源呈现，格式适配器声明 `side_pair`；LFE 和高度端点各自路由。该规则结合编码声道身份和 BS.2051 的参考安装位置，属于 OOA 的呈现策略。JOC 始终按原生 Ls/Rs 取矩阵列。

固定床直通要求目标提供所声明端点。前高源与侧高目标保持不同身份，同为八个输出的 7.1 与 5.1.2 使用不同的映射。

### 声道床适配

通过 [C 接口](HOST_API.md#声道床适配)或 C++ 的 `EarRendererOptions::adapt_bed` 显式开启。渲染器先解析播放参考，按目标的实际 PCM 顺序混音。下列规则适用于具名布局，[自定义阵列](#通用场景自定义阵列)使用相同的身份匹配和单独的方向分配公式。

- 同角色、同自定义 ID 的信号以单位增益送到目标。对象的增益、定位与平滑处理独立执行。
- 缺失的方向声道先取来源提供的方位与仰角，再查[预设方向](../src/nominal_speaker.hpp)。以单位距离传给 libear 的 DirectSpeakers 计算器，按 [ITU-R BS.2127-0 第 8 节](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2127-0-201906-S%21%21PDF-E.pdf#page=65) 的位置规则分配。具名床只提供声道身份和几何，计算时留空 ADM pack 与标签。缺少方向的源返回 `missing_speaker`。
- LFE 只送到低频输出。第二路 LFE 缺少独立目标时送入第一路。立体声省略 LFE。
- IAMF 的逐样本增益在分配之前应用一次。多路相加的峰值可能超过 1，宿主按需要预留余量。适配本身的算法延迟和尾长均为零。

[渲染测试](../tests/renderer_tests.cpp)用 9.1.6 的独立声道脉冲核对反向排列的 7.1.4 和 5.1.4 目标，参考增益来自 Python EAR。另测带显式位置的自定义源、侧方参考、第二路 LFE 和增益自动化。

## 通用场景自定义阵列

在 `OOA_SCENE_PROFILE` 下选择 `OOA_LAYOUT_CUSTOM` 和 `OOA_SCENE_ADAPT_BED`，按 PCM 平面顺序提供 1–64 个扬声器，含低频输出。至少一个扬声器须使用 `OOA_CUSTOM` 角色和唯一正整数 ID。C++ 入口为 `EarRenderer::create`，设置 `EarRendererOptions::adapt_bed`。关闭适配时，这类阵列只按身份直通声道床。全具名布局仍按原有规则选择 libear。

阵列使用 OOA 的等功率分配，与[原生极坐标输出](rendering-oamd.md#极坐标输出)共用 Shepard 权重。场景渲染器的 `native_profile_known` 保持为零。

- 设全频扬声器的单位方向为 `uᵢ`，声源方向向量为 `p`。计算 `dᵢ² = ‖uᵢ − p‖²`，取 `wᵢ = 1 / dᵢ²`，再用 `gᵢ = wᵢ / √Σwⱼ²` 得到各路增益。最小平方距离至多为 10⁻²⁴ 时，只有与最小值之差在 10⁻¹⁴ 内的端点均分功率。安装距离保留给宿主校准。
- 物理点逐样本定位。ADM 点按原始时间线插值端点增益，Cartesian 点先转换到极坐标。点源半径取 1 与声明距离中的较小值，零半径时所有全频端点均分功率。物理点另按[径向区间](#物理点几何)处理外侧距离衰减。HOA 的 AllRAD 求积沿用此阵列的单位点源增益。
- 声道床优先按角色及 ID 直通，缺失的方向声道采用显式或标称方向。ADM DirectSpeakers 按标签匹配具名端点，顶前与顶后角色分别采用 U±030、U±135。未匹配时在极坐标边界内选取唯一最近的全频扬声器，距离按单位球计算。并列或没有候选时按声道方向分配。自定义阵列使用上述规则处理 common pack。
- LFE 和 LFE2 优先各走独立端点。缺少第二路时归入第一路，缺少对应低频输出时省略。点源和 HOA 只使用全频扬声器。
- 该阵列支持直接声点源和零球冠孔径的水平弧。非零声源宽、高、深度、ADM diffuse、原生 Cartesian 声像、PSR 与去相关返回 `OOA_UNSUPPORTED`。双耳输出继续使用固定虚拟布局。

[渲染测试](../tests/renderer_tests.cpp)用余弦公式核对 1–64 路阵列的逐路 PCM，并验证重合端点、垂直偶极、快照和失败后的重试。[C 宿主](../tests/scene_c_api_tests.c)在 64 路交错缓冲区混合两个 ADM 声道与一个分数时刻移动的点源。[独立 C++ 消费者](../tests/installed_adm/consumer.cpp)将 BW64 的左右声道映射到逆序、含高度端点的三路阵列。[双耳测试](../tests/scene_binaural_tests.cpp)将自定义阵列输出按原方向作为新声道床送入耳机渲染，并在卷积块内恢复快照。

## 成熟 renderer 选择

**libear 是可选 C++ 直接声渲染依赖，Python EAR 是离线参考实现。** 两者的格式边界是 ADM / ITU ADM Renderer；JOC、OAMD、IAB 等输入各自建立元数据适配与语义证据。

本次审阅的固定版本：

| 项目 | 固定提交 | 许可与用途 |
| --- | --- | --- |
| [EBU libear](https://github.com/ebu/libear/tree/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15) | `2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15`，源码版本 0.9.0 | [Apache-2.0](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/LICENSE)，C++ 增益计算与 DSP 组件 |
| [EBU ADM Renderer](https://github.com/ebu/ebu_adm_renderer/tree/5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3) | `5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3` | [三条款 BSD 式许可，含明确专利权保留条款](https://github.com/ebu/ebu_adm_renderer/blob/5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3/LICENSE)；Python 参考 renderer，提供 ADM 时序、Cartesian、zone、channel lock 与 screen 行为的比对依据 |

### libear 可复用范围

| 属性/能力 | 固定版本实现证据 | 适配要求 |
| --- | --- | --- |
| 极坐标对象位置、gain | `GainCalculatorObjects` 根据元数据计算增益 | 动态元数据逐段计算并按照格式时序形成增益轨迹 |
| width / height / depth | `PolarExtentPanner` 参与对象增益计算 | 已接入：ADM 单位与范围原样保留，点源、扩展源与尺寸变化的对照见[上文](#adm-对象尺寸)，距离修正见[上文](#adm-距离) |
| diffuse | 返回 direct / diffuse 两组增益；提供 decorrelator 设计与补偿延迟 | 已接入：可选的去相关路径带 255 样本延迟与 511 样本尾部，对照见[上文](#adm-diffuse) |
| ADM Cartesian | `conversion` 可转换位置和 extent；对象与 DirectSpeakers 增益器对原生 Cartesian 返回 `not_implemented` | 点位置经 `pointCartToPolar` 转换后交给 polar 增益器，对照见[上文](#adm-cartesian-坐标)。OOA 为 Cartesian Objects 和 DirectSpeakers 分别提供原生选项 |
| screenRef / screenEdgeLock | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 对象的屏幕缩放与边缘锁定及 DirectSpeakers 的边缘锁定，对照见[上文](#adm-屏幕) |
| zoneExclusion | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 块的区域排除，对照见[上文](#adm-zoneexclusion) |
| objectDivergence | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 块的发散，对照见[上文](#adm-objectdivergence) |
| channelLock | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 块的锁定，对照见[上文](#adm-channellock) |
| HOA | `GainCalculatorHOA` 用 5200 点球面设计；本库的 libear 构建不含该组件与数据 | 渲染器自行实现同一 AllRAD 设计，点源增益取自对象增益器，求积点由代码计算，对照见[上文](#hoa) |
| 标准扬声器与 custom geometry | 支持 BS.2051 及受限的相似分层布局 | 记录 nominal 与 actual position；OOA top-side 组合与[自定义阵列](#通用场景自定义阵列)各有独立的增益规则与测试 |
| PCM 时序 | 提供 GainInterpolator、DelayBuffer、BlockConvolver 等组件 | 宿主组装完整 DSP 路径，明确延迟、尾部、分段与 reset |

实现证据：[对象增益源码](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/src/object_based/gain_calculator_objects.cpp)、[支持表](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/docs/index.rst)、[DSP 组成](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/docs/dsp.rst)、[布局要求](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/docs/loudspeaker_layouts.rst)。

`GainCalculatorObjects::calculate` 使用临时 Eigen 动态向量，初始化及异常也需要明确边界。生产接入时应在工作线程计算增益和准备状态，实时线程只执行经过内存与延迟验证的 DSP。任意 custom 布局的行为在 upstream 文档中被列为可能随版本变化，因此版本固定与实际几何测试必须同时保留。

libear 的构建依赖包含 Boost、Eigen、xsimd 与 KISS FFT。[固定构建工具与来源记录](../third_party/libear/README.md) 提供离线静态安装，并保存依赖许可、实际构建参数和文件摘要。球面点集保留其独立来源说明及再分发条件的核查状态。核心场景类型继续只依赖 C++20 标准库。

### 验收顺序

1. 将明确的角色和 nominal/actual geometry 转为 renderer 布局，逐个验证 2、6、8、10 声道及目标 custom 几何。
2. 用静止点源、越过前后/高低边界的连续运动、extent 和 gain 变化对比固定 Python EAR；记录完整增益向量与 PCM 误差。
3. 按源格式实现元数据时序，覆盖分段输入、跳转、间隙、reset、插值结束及延迟尾部。
4. 每种元数据属性均具备来源语义、能力判定及错误路径；zone/screen 等扩展通过对应参考样例后进入支持矩阵。
5. JOC、OAMD 或其他发行格式的映射验证独立进行，公开标准 renderer 的一致性与特定厂商 renderer 的等价性分别报告。

当前测试覆盖几何、身份映射、实际基础解码至床直通、对象逐路 PCM、分帧、reset 和时间边界。七种布局的直接声输出已与固定 Python EAR 参考进行数值对照。完整空间属性、硬件声场和特定厂商 renderer 等价性分别验收。

## 实时路径审计

下表列出每帧渲染调用中的动态分配、锁和 I/O。审计依据本仓库源码；libear、liboar 等第三方组件按调用点记录。

| 路径 | 每帧分配 | 锁 | I/O | 音频回调 |
| --- | --- | --- | --- | --- |
| OAMD 原生：`OamdRenderer::prepare` | 端点矩阵、斜坡端点和计划存储；重新准备复用计划容量 | 无 | 无 | 工作线程 |
| OAMD 原生：`OamdRenderPlan::execute` | 无，测试按次计数为零 | 无 | 无 | 可用，耗时待目标机器测量，见[准备与执行](rendering-oamd.md#准备与执行) |
| OAMD 原生：`OamdRenderer::process` | 上述准备，另加输出平面 | 无 | 无 | 工作线程 |
| 通用场景 `EarRenderer::process` | 输出平面、对象缓冲、libear 增益计算的 Eigen 临时向量、HOA 设计表、去相关历史，首次宽角并行计算分配 PSR 工作区 | [Apple PSR 批处理](formats/dts-uhd-objects.md#宽角运动的并行计算)同步等待 Dispatch 任务完成 | 无 | 工作线程 |
| 场景双耳（liboar） | 每帧重建 liboar 场景描述，滤波器组切换时构建实例 | 仅创建时一次 `call_once` | liboar 经 Abseil 向 stderr 写警告和错误 | 工作线程 |
| IAMF OAR（liboar） | 每帧的元数据与增益分段、liboar 内部缓冲 | 仅创建时一次 `call_once` | 同上 | 工作线程 |
| C 接口 `renderer_process` | 上述 C++ 渲染的输出，再复制到宿主缓冲 | 沿用所选渲染路径 | 沿用所选渲染路径 | 工作线程 |

`OOA_CAP_REALTIME` 保持 false。C ABI 1.6 的 `OOA_CAP_OAMD_PREPARE` 允许工作线程准备原生扬声器计划。只有 `render_plan_execute` 可在回调中执行。它使用上述矩阵核，交错输出另有一次向宿主缓冲的逐样本拷贝。
