# 场景几何与渲染依赖

## 当前能力

`speaker_layout.hpp` 提供扬声器身份、物理坐标、布局验证与声道重排。`scene_frame.hpp` 提供拥有型 PCM、元素/信号身份及原始 ramp。`renderer.hpp` 的可选 `EarRenderer` 在工作线程将已绑定场景渲染为目标布局的真实 PCM。接口属于内部 C++20 原型。

直接声路径支持物理点对象、ADM polar 与 Cartesian 对象（含 width/height/depth 尺寸）的扬声器增益 ramp，以及 DirectSpeakers 的身份路由。输出拥有独立存储，保留目标顺序、媒体区间和 codec-valid 信息。算法延迟与尾部为零；开启去相关以渲染 ADM diffuse 时，延迟为 255、尾部为 511 个样本，见[下文](#adm-diffuse)。场景帧中的 HOA 元素（`HoaScene`）按 BS.2127 的 AllRAD 设计解码到扬声器，见[下文](#hoa)。OAMD 的原生位置、size、zone、snap 等工具由[原生房间 renderer](rendering-oamd.md)执行。

## 坐标与身份

物理 Cartesian 坐标为 x 向右、y 向前、z 向上；极坐标使用角度制，方位角正值朝左，仰角正值朝上。`distance` 与 Cartesian 分量使用调用方统一指定的距离单位。参考方向、方位角和层级身份依据 [ITU-R BS.2051-3 §3 与表 1](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2051-3-202205-I!!PDF-E.pdf)。

物理球面转换为：

```text
x = -distance × cos(elevation) × sin(azimuth)
y =  distance × cos(elevation) × cos(azimuth)
z =  distance × sin(elevation)
```

`to_cartesian` 和 `to_polar` 实现该物理转换。ADM 的 Cartesian 对象元数据使用专门的感知空间转换；适配 ADM 时应采用 [BS.2127 §10 对应的 libear conversion API](https://github.com/ebu/libear/blob/2db69f8fcea0bc5db8a78e14a9c2ae6ed4283c15/include/ear/conversion.hpp)，同时处理位置及 extent。

### ADM Cartesian 坐标

ADM Cartesian 位置为 X 向右、Y 向前、Z 向上，扬声器立方体在三轴上各占 −1…1，场景帧按原样保留。通用场景渲染器用 [BS.2127 §10](https://www.itu.int/rec/R-REC-BS.2127/en) 的点转换（libear `pointCartToPolar`，对应 Python EAR `point_cart_to_polar`）求出方位、仰角和距离，交给 polar 点源面板器或 DirectSpeakers 面板器。转换后的距离等于 max(|X|, |Y|, |Z|)，渲染器直接按此计算以免舍入，立方体表面即单位距离，其他点按[距离规则](#adm-距离)处理。运动在两个端点的扬声器增益之间插值，分数端点的处理与 polar 相同。DirectSpeakers 先按标签与 common pack 路由，标签对应不到目标扬声器时才使用转换后的位置；不接受 Cartesian bounds。

BS.2127 为 Cartesian 元数据规定 allocentric 面板器，libear 未实现。这里的转换路径与 Python EAR 先 `to_polar` 再渲染的结果相同。对照参考为 Python EAR 5bb17b4：对象经 `to_polar` 后由 GainCalc 计算，7.1.4 与 5.1.4 各 14 个表面点（四个侧面、顶面、底面、棱与角）的增益与渲染器相差不超过 6e−8；7.1.4 床的 12 个标签带 Cartesian 位置时各自保留扬声器，与 Python EAR 的 Cartesian DirectSpeakers 结果相同；5.1.4 缺少的标签及无标签通道按转换后的位置分配，与 Python EAR 在该位置的结果一致。同一批点经 allocentric 面板器（BS.2051 标准布局）的增益仅作比较：转换后正好落在扬声器方向上的位置两者相同，其他位置差异可达 0.78，例如 7.1.4 的后左角 (−1, −1, 0)：转换路径分配到侧环绕与后环绕，allocentric 只给后环绕。测试见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

### ADM 对象尺寸

ADM 对象的 width、height、depth 交给 libear 的 polar extent 面板器（BS.2127 的扩展源处理，对应 Python EAR 的 `PolarExtentHandler`）：polar 的 width、height 以度计，depth 使源在距离 1 ± depth/2 两处计算后合成；Cartesian 尺寸先随位置按 §10 转换。扩展源的增益功率归一，全为零时与点源相同。块之间尺寸变化时，与位置一样在两个端点的增益向量之间插值。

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

`EarRenderer` 在工作线程构造实际 panner，并检查方向性扬声器所在位置的单位点源响应。后端缺少方向覆盖或端点响应不符时，安装仍可用于已声明的声道床身份路由；对象处理返回对应能力错误。通过端点验证的安装在运行时继续检查实际请求方向的后端结果。连续空间的数值资格独立于端点检查。

### IAMF 位置与增益

IAMF 对象的位置（`IamfPositionRamp`）与增益（`IamfGainTrack`）保留 IAMF 7.5 节的语义：每段对应一个参数子块，带原始起止样本，STEP 保持，线性按样本比例移动，贝塞尔的采样时刻本身是经过起点、控制点与终点的二次贝塞尔，按样本解出参数再取值；极坐标的线性子块沿最短大圆弧移动方向、距离线性。`iamf_curve_value`、`iamf_position_at` 与 `iamf_gain_db_at` 给出任一样本的值。渲染器在运动中的子块内逐样本求位置并计算点源增益，与物理轨迹相同；保持的位置只计算一次。极坐标按 ADM polar 点源处理（距离同 ADM 距离），笛卡尔位置经 BS.2127 第 10 节换算（与 OAR 的换算相同）。各条增益轨在每个样本求 dB 值、相加后换成线性幅度，先作用于对象信号再摇移；声道床的增益轨作用于每个声道，声道按角色路由。OAR 以自己的摇移器渲染同一 IAMF 帧，两者只在扬声器方向上一致。

### HOA

HOA 元素按 BS.2127（Python EAR 的 HOA 解码器设计）解码：球面上一组求积点 p 处的点源增益 G(p)（与对象使用同一点源摇移器，取 libear 对 p 处点对象给出的增益）乘以各分量 N3D 实球谐函数 Y(p)（BS.2076-2 第 9.1 节，不含 Condon–Shortley 相位）并按求积权重求和，得到解码矩阵 D = Σ w_p G(p) Y(p)ᵀ（F. Zotter 与 M. Frank 的 AllRAD）；再整体缩放，使球面上的平均输出功率 Σ w_p |D Y(p)|² 为 1；最后每列从 N3D 换算到元素的归一化（SN3D 乘 √(2n+1)，FuMa 按 BS.2076-2 第 9.2 节，只到 3 阶）。各分量信号先乘以元素的 IAMF 增益轨（与对象相同），再按矩阵混入扬声器，LFE 不接收 HOA。矩阵按元素的分量集合与归一化缓存，点源增益在首次遇到 HOA 元素时计算一次。只有能摇移对象的目标（`supports_objects()`）解码 HOA，其余返回 `unsupported_hoa`；`nfcRefDist` 与 screenRef 不在 HoaScene 中，不影响解码。

求积点与 EAR 不同。EAR 用 Gräf 与 Potts 计算的 5200 点近似球面 100-设计（libear 与 Python EAR 都附带该数据文件，只注明取自作者主页，原页面没有写明使用条款，本库的 libear 构建因此不含它与 libear 的 HOA 组件）。这里的求积点由代码算出：sin(仰角) 上 51 个 Gauss–Legendre 节点乘以 102 个等间隔方位，共 5202 点、各带权重，对 101 次以内的球谐函数精确，与 100-设计的精度相当；不引入数据文件。对照参考为 Python EAR 5bb17b4：用 EAR 自己的点源摇移器、球谐函数与 AllRAD 公式在同一组求积点上计算 2.0、5.1、5.1.4、7.1.4、9.1.6 的三阶 SN3D 解码矩阵，渲染器与之相差不超过 2.5×10⁻⁸；与 EAR 用 5200 点设计得到的矩阵相差不超过 3.5×10⁻⁴（2.0 为 1.2×10⁻⁴，5.1 为 3.5×10⁻⁴，其余约 2.5×10⁻⁴–2.9×10⁻⁴），即两种求积点之差。

## 布局预设

列表顺序就是对应 PCM 声道顺序。以下预设方向的距离均为 1，LFE 无默认方向。实际扬声器距离、延迟校准与 bass management 由后续宿主配置负责。

| 预设 | 通道 | 顺序与标称位置（方位角，仰角） | 标准关系 |
| --- | ---: | --- | --- |
| `stereo` | 2 | L(+30,0)、R(−30,0) | BS.2051 A / 0+2+0 |
| `surround_5_1` | 6 | L、R、C(0,0)、LFE、Ls(+110,0)、Rs(−110,0) | BS.2051 B / 0+5+0，含 LFE |
| `itu_2_5_0` | 8 | 5.1 后接 Ltf(+30,+30)、Rtf(−30,+30) | BS.2051 C / 2+5+0，含 LFE |
| `surround_5_1_2_top_side` | 8 | 5.1 后接 TSL(+90,+30)、TSR(−90,+30) | OOA 组合预设；高度位置取 U±090 |
| `surround_7_1_2_top_side` | 10 | L、R、C、LFE、SL(+90,0)、SR(−90,0)、RL(+135,0)、RR(−135,0)、TSL、TSR | OOA 组合预设；水平层取 BS.2051 I，高度取 U±090 |

### 7.1.4 与 9.1.6 目标

C 接口的 `OOA_7_1_4`、`OOA_9_1_6` 与 CLI 的同名目标在通用场景渲染器中按扬声器身份对应 BS.2051 布局，各扬声器取实际位置。

| 目标 | 面板布局 | 身份对应 |
| --- | --- | --- |
| 7.1.4（12 路） | BS.2051 J / 4+7+0 | L、R、C、LFE → M±030、M+000、LFE1；侧 → M±090；后 → M±135；顶前 → U±045，位于 (±30, +30)；顶后 → U±135，位于 (±135, +30)。两个顶层位置都在 System J 的允许范围内 |
| 9.1.6（16 路） | 4+7+0 加 9+10+3 的 M±060 与 U±090 | 7.1.4 的对应关系，另有前宽 → M±060（±60, 0）、顶侧 → U±090（±90, +30） |

点对象在扬声器方向上只出现在该扬声器，其余方向按 BS.2127 点源面板器分配；DirectSpeakers 按标签和位置路由，目标缺少的通道（例如 9.1.6 床的前宽与顶侧在 7.1.4、5.1.4 上）按 BS.2127 的规则降混。对照参考为 Python EAR 5bb17b4（2.1.0）在相同通道顺序与位置下的结果：7.1.4 经完整对象路径，9.1.6 组合布局没有 allocentric 位置表，用点源面板器（点对象的直达增益即其输出），二者在 7.1.4 上的差异小于 4e−16。渲染器输出与参考的差异不超过 3e−8，测试见 [`renderer_tests.cpp`](../tests/renderer_tests.cpp)。

BS.2051 表 5 的 2+5+0 使用 U±030；表 10 的 U±090 表示侧上方。`5.1.2` 和 `7.1.2` 的数量表示必须附带角色、顺序和位置，才能确定 renderer 输出与设备端点的关系。

`make_channel_permutation(source, target)` 生成 `source_for_target`，语义为 `output[t] = input[source_for_target[t]]`。它要求布局通道数、身份和方向性扬声器的位置一致，位置比较采用相对 Cartesian 容差 1e−9。LFE 重排依据身份，实际低音扬声器位置由校准与 bass management 处理。改变方向或缺失角色时返回明确错误；升配、降混和几何变化交给 renderer。按向量顺序直接接入同数量声道，或把前上方音频仅换成侧上方标签，都无法通过该验证。

## 时间与对象信号引用

`ObjectScene.sample_rate` 定义每秒采样帧数，`ObjectSegment` 采用有符号 64 位采样帧时间。区间为 `[begin_frame, end_frame)`，负值支持 preroll；相邻区间共享边界由后一区间负责，时间空隙返回空状态。改变采样率或播放 epoch 时，调用方建立对应的新场景时间基准。

早期 `ObjectTrack.id` / `pcm_channel` 原型仍用于几何采样验证。当前 `SceneFrame` 通过 `ElementId` 和 `SignalId` 分别表达场景与信号身份，拥有每个 plane 的 PCM，按已声明绑定引用。对象身份与作者 stem 身份分别处理。

`sample_object` 在经过验证且保持只读的轨道上执行 O(log N) 查找，使用物理 Cartesian 位置线性插值与线性幅度增益。增益 0 为静音、1 为单位增益；距离仅描述位置。时间差通过整数计算保留大时间戳下的单帧精度。该函数无分配、无锁、无 I/O；构造、修改和验证场景在工作线程进行。

`EarRenderer` 对物理轨迹与运动中的 IAMF 位置逐采样求位置，再计算相应点源增益。ADM polar 与 Cartesian ramp 在两个端点的扬声器增益向量间插值，端点的距离与尺寸按上文的规则计算，Cartesian 位置先转换。两条路径保留各自的时间语义。跨帧沿用原始 ramp 起止时间，不规则切分保持相同 PCM。相同 epoch 内的处理连续推进，reset 建立新的时间基准。

## 原生床与播放参考

`DirectSpeakers::surround_reference` 默认采用 `as_labelled`，具名与 custom 床按原身份路由。`side_pair` 明确将该床的原生 Ls/Rs 投向侧方端点，其他声道沿用其身份。源解码器根据原生呈现选择该参考，物理输出布局独立保存。手工构造的床若在投影后产生身份冲突，会在 SceneFrame 创建时被拒绝。

E-AC-3 的 Ls/Rs 统一存为 `surround_left/right`，后环绕及 surround-direct 各有独立身份。对于水平层恰由 L/R/C/Ls/Rs/后环绕对组成的源呈现，格式适配器声明 `side_pair`；LFE 和高度端点各自路由。该规则结合编码声道身份和 BS.2051 的参考安装位置，属于 OOA 的呈现策略。JOC 始终按原生 Ls/Rs 取矩阵列。

固定床直通要求目标提供所声明端点。跨布局分配、兼容声道呈现选择与降混有独立策略；例如前高源与侧高目标保持不同身份。同为八个输出的 7.1 与 5.1.2 需要不同映射。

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
| ADM Cartesian | `conversion` 可转换位置和 extent；对象与 DirectSpeakers 增益器对原生 Cartesian 返回 `not_implemented` | 点位置经 `pointCartToPolar` 转换后交给 polar 增益器，对照见[上文](#adm-cartesian-坐标)；allocentric 面板器另行评估 |
| screenRef / screenEdgeLock | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 对象的屏幕缩放与边缘锁定及 DirectSpeakers 的边缘锁定，对照见[上文](#adm-屏幕) |
| zoneExclusion | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 块的区域排除，对照见[上文](#adm-zoneexclusion) |
| objectDivergence | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 块的发散，对照见[上文](#adm-objectdivergence) |
| channelLock | 官方支持表与实现标明未实现 | 渲染器按 BS.2127 自行实现 polar 块的锁定，对照见[上文](#adm-channellock) |
| HOA | `GainCalculatorHOA` 用 5200 点球面设计；本库的 libear 构建不含该组件与数据 | 渲染器自行实现同一 AllRAD 设计，点源增益取自对象增益器，求积点由代码计算，对照见[上文](#hoa) |
| 标准扬声器与 custom geometry | 支持 BS.2051 及受限的相似分层布局 | 记录 nominal 与 actual position；OOA top-side 组合与任意 custom 布局需要独立资格测试 |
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
