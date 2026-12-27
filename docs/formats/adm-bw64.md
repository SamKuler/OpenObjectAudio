# ADM/BW64 读取、写出与渲染

`adm_direct_polar_v1` 将多轨 PCM、ADM 场景和轨道关联编译为拥有型场景帧。C11 宿主可通过 `libooa` 的 [C ABI 1.4](../HOST_API.md#admbw64-的-c-接口)读取，C++20 宿主可使用独立实验性 SDK 中的 [adm_reader.hpp](../../include/ooa/adm_reader.hpp)。两个接口使用同一读取器和场景时间线。同一 SDK 的 [adm_writer.hpp](../../include/ooa/adm_writer.hpp) 写出一个明确子集，见[写出](#写出)。[adm_serial.hpp](../../include/ooa/adm_serial.hpp) 逐帧读取 S-ADM 元数据，PCM 由宿主另行交付，见[S-ADM 帧序列](#s-adm-帧序列)。

## 输入 profile

| 内容 | 已实现范围 |
| --- | --- |
| 容器 | BW64、RF64、RIFF/WAVE；声明范围、ds64 替代尺寸、奇数补齐、尾置元数据及 64 位定位 |
| PCM | 小端有符号 16、24、32 位整数与无符号 8 位整数，WAVEFORMATEXTENSIBLE 中有效位可少于字宽；IEEE float 32、64 位（WAVE_FORMAT_IEEE_FLOAT 或 EXTENSIBLE 浮点子格式，有效位等于字宽）；完整 KSDATAFORMAT GUID 与合法扩展尾 |
| 元数据 | 静态 AXML 或 BXML 搭配 CHNA，连续 SXML，以及单独由 CHNA 和固定 common definitions 唯一建立的场景 |
| XML | 明确的 EBUCore、ituADM 与裸 audioFormatExtended 入口；命名空间与有效字段按所在路径解释，原始 AXML 字节完整保留 |
| 轨道关联 | UID → AC，以及 UID → AT → AS → AC；实际 PCM 轨号来自 CHNA 或 S-ADM 的 transportTrackFormat；允许跨 UID 复用物理轨 |
| 呈现 | 显式 programme 或默认最小数值 ID；无 programme 时选择根对象；complementary 组默认选择组根，宿主可选择其他成员；programme／content 激活的 alternativeValueSet |
| 点对象 | polar 或 Cartesian 位置、[对象初始偏移](#对象初始位置偏移)与 width/height/depth 尺寸，距离可大于 1。polar 块支持 channelLock、objectDivergence、zoneExclusion、screenRef 与 screenEdgeLock。两种坐标均支持 diffuse（渲染器去相关）、对象/块增益、静音、分数时间、普通运动及 jump 插值 |
| [Direct Matrix](#direct-matrix) | DirectSpeakers 输入和输出，逐输入延迟、定时增益或预混 PCM |
| [编码与解码矩阵链](#编码与解码矩阵链) | 编码和解码可各自分段，按轨道引用选择执行级数 |
| [HOA](#静态-hoa-声场) | 按 pack 实例绑定静态分量，支持 SN3D、N3D、FuMa 和[各分量独立定时的增益](#hoa-分段增益)，可从多份同步 PCM 组合声场 |
| DirectSpeakers | polar 或 [Cartesian 位置](#cartesian-坐标)，支持各轴范围与 screenEdgeLock；原序标签、最近 common pack、LFE 频率信息；块内固定路由，增益块内固定或按 BS.2076-3 的 jumpPosition 渐变 |

AXML 按声明的 BS.2076 版本解释已实现字段，省略版本按第 0 版读取。第 0、1 版支持经典 PCM 轨道关联及 Objects 块的线性增益。第 2 版增加对象 gain、mute、positionOffset、AVS、headLocked、块级 headphoneVirtualise、DirectSpeakers 块的 gain 与 importance，以及增益单位和长格式分数时间。直接 UID → AC 关联从第 2 版开始。第 3 版支持分数形式的短 interpolationLength，以及 DirectSpeakers 的显式 cartesian 标志和 jumpPosition。Objects 与 DirectSpeakers 的位置可用 X/Y/Z 描述，坐标本身决定坐标系，显式 cartesian 标志须与之一致。[BS.2076 各版本](https://www.itu.int/rec/R-REC-BS.2076/en)

打开文件时按字段的所有者、所在位置和声明版本检查 AXML。出现在较早版本的上述字段，即使取中性值，也会产生带来源位置的 XML 错误。对版本合法的处理字段，按所选节目判断能否渲染。CHNA 补入的直接 AC 关联在选中轨道时检查 AXML 版本；只有 CHNA 的输入按容器规则分配。[BS.2088-2](https://www.itu.int/rec/R-REC-BS.2088-2-202511-I/en)

PCM 转换采用二次幂归一化。8/16/24 位整数可以精确表示为 float，32 位整数的低位按 float 精度舍入。8 位字为以 128 为零点的偏移二进制。有效位少于字宽时，样本在字内高位对齐，低位填充位不携带信号，读取时清零后按字宽换算，因此 20 位样本以 2^−19 为步长。IEEE float 样本保持原值，可以超出满幅；64 位样本舍入为 float。含无穷大或 NaN 的样本在读取时返回 `corrupt`，逻辑位置不变。元数据给出容器字宽、`sample_format`（整数或浮点）与有效位；`audioTrackUID` 的 `bitDepth` 可以等于字宽或有效位。字宽 20 位、压缩 PCM 载体及浮点的非满字有效位仍返回 `unsupported`。

输入需要可定位的流。普通 WAV 缺少所需 ADM 关联时返回 `unsupported`。显式空 AXML 返回 XML `invalid_data`。

## BXML 与 SXML

[BS.2088-2 附件 1 第 6、7、9 节](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2088-2-202511-I%21%21PDF-E.pdf#page=15)定义静态 BXML、串行 SXML 与文件内多种 XML 的共存规则。一个文件可以同时包含相互独立的静态 ADM 和 S-ADM 描述。读取器默认依次选择 AXML、BXML、SXML，最后尝试单独的 CHNA。通过 `--adm-xml`、[C 配置](../HOST_API.md#文件-xml-载体与快照)、[Python 参数](../PYTHON.md#bxml-与-sxml-文件)或 C++ 的 `AdmReaderOptions::xml_carrier` 可指定要读的描述。请求的区块缺席时返回 `unsupported`。所选描述损坏时直接报告该项错误。

BXML 与 SXML 的 `fmtType` 为 0 时读取 XML 原文，为 1 时用[固定的 zlib](../SDK_BUILD.md#bw64-压缩-xml)解开 gzip。BXML 对应一份静态文档，SXML 逐个子块解压。每份编码文档和解码结果都受 `max_axml_bytes` 限制，默认各为 16 MiB。连续的 gzip 成员按解压后的总长度计量。缺少解压能力或压缩方式未知时返回 `unsupported`。

SXML 使用文件的 PCM 字宽、有效位和采样率。每帧的 UID 须在当前场景中有定义。轨号由 transportTrackFormat 或 CHNA 给出，两者同时存在时须一致。文件模式按[传输 ID](#选择传输映射)选择一套映射。目录读取以首个完整快照列出节目，再由各节目的打开结果确定可读性。

- 文件索引核对 64 位子表长度、子文档字节数和逐声道样本总数。可选对齐点给出从 `fmtType` 到子块头的字节偏移，以及从音频起点累计的样本数。子文档表和对齐点表分别受 `max_container_chunks` 限制。
- 打开所选节目时扫描全部文档，确认首帧在节目样本 0 开始，后续区间连续，时间与每块的样本数相符。静态分段计零个样本，最后一段交付该帧时长。文件中的失步和缺段报告错误。[逐帧接口](#s-adm-帧序列)单独提供断流重同步。
- 位置、增益和分段元数据可以更新。所选节目、声明时长、信号绑定和互补组选择在文件内保持一致。打开时汇总整段的 diffuse 需求，使渲染器从第一个样本起采用统一延迟。
- 跳转先查找经过预检的重放起点，只读取恢复目标场景所需的元数据，再定位 PCM。独立完整帧可直接进入。跨帧斜坡需要前一端点时，若上一完整帧已足以重建状态，则从该帧预读。初始化块、增量更新或分段继承可能要求追溯到更早的帧。文件对齐点仅用于核对索引。可读终点保留最后可读帧的快照。

文件读取范围涵盖上述连续节目。写出范围见[写出](#写出)。ST 2110-41 网络收发和解包由宿主负责。

### 选择传输映射

[S-ADM 的 transportTrackFormat](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2125-1-202205-I%21%21PDF-E.pdf#page=21) 把一个接口中的物理轨号关联到一个或多个 TrackUID。多个接口可以各自使用同一轨号。节目 ID 选择场景，传输 ID 选择当前文件的 PCM 如何对应场景中的信号。

```sh
ooa transports recording.wav
ooa programmes recording.wav --adm-transport TP_0002
ooa tracks recording.wav --adm-transport TP_0002
ooa render recording.wav --adm-transport TP_0002 --programme APR_1001 --target 5.1 -o mix.wav
```

- `transports` 核对 SXML 子表并读取首帧，按声明顺序列出 ID、可选名称、实际的 audioTrack 数和 UID 引用数。目录只描述首帧。轨道格式、绑定和后续帧的连续性在打开节目时核对。
- 单文件有多套映射时须选择接口。选择 ID 隐含 SXML，也可同时传 `--adm-xml sxml`。匹配时忽略 ID 的 ASCII 大小写和首尾空白，快照保留声明的大小写。单套映射可自动选择。仅 CHNA 提供轨道关系时，SXML 传输目录为空。
- 分段帧使用截至末段最近一次声明的映射集合。该帧未声明新映射时，沿用既有分段映射。由非分段帧临时继承的映射仅在静态段尚未到齐时有效。更新、随机跳转和预读沿用同一个选择。
- 选择的接口缺席时返回 `not_found`。多接口中，所选节目依赖的 UID 在当前映射上没有轨道时返回 `binding_unresolved`。CHNA 与所选接口的物理轨号冲突时返回 `corrupt`。节目跨接口时，可一并提供各路 PCM。

### 多接口同步输入

ABI 1.53 支持从同一个 SXML 场景和多份 PCM 读取节目。首个文件携带 SXML。用 `--adm-transport` 指明它的接口，每个附加文件传一个 `--adm-input ID=文件`。`programmes`、`tracks`、`inspect` 和 `render` 共用这些参数。

```sh
ooa tracks stage.wav --adm-transport TP_0001 --adm-input TP_0002=audience.wav
ooa render stage.wav --adm-transport TP_0001 --adm-input TP_0002=audience.wav --target 5.1 -o hall.wav
```

文件须具有相同采样率、样本数和 PCM 表示（含有效位数）。宿主负责保证样本 0 对齐。每个文件可有不同的声道数，各自的 CHNA 按文件内轨号核对。总轨数上限为 65,535，读取器按所有输入合计容器、CHNA 和 PCM 预算。各文件按同一个样本位置读取和跳转。

例如第一份文件有两轨，第二份有一轨。两个接口的本地轨号 1 分别对应全局轨号 1 和 3。绑定给出 `transport_id`、`transport_track`、`physical_track` 和来源文件内的 `chna_row`。多路使用大写接口 ID，缺少实际 CHNA 行时保留空值。多路共享场景内的 UID 必须能唯一定位。一次有效的映射声明须涵盖配置的全部接口，分段帧按末段之前或末段本身最近的一组声明解析。局部时钟换算和分段重同步沿用[帧序列](#s-adm-帧序列)规则。

逐帧输入由宿主按同一采样时钟提交各路 PCM。只有所有接口都覆盖下一样本时，读取位置才会前进。每路提交的缓冲区可以不同长。详见 [C 接口](../HOST_API.md#多接口同步输入)和 [Python 示例](../PYTHON.md#多接口同步输入)。

## Direct Matrix

ABI 1.54 按 [BS.2127-1 §5.2.6、§6.6](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2127-1-202311-I%21%21PDF-E.pdf) 解析静态直接矩阵。根 Matrix pack 的 `inputPackFormatIDRef` 和 `outputPackFormatIDRef` 分别指向输入和输出 DirectSpeakers pack。每个矩阵声道的输出保持固定，按 `outputChannelFormatIDRef` 或旧名 `outputChannelIDRef` 与输出槽一一对应。播放顺序由输出 pack 决定。

| TrackUID 引用 | PCM 处理 | 绑定信息 |
| --- | --- | --- |
| Matrix pack 与输入 AC | 各行按系数顺序用双精度累加，乘入矩阵块增益，输出 float 平面 | `matrix_channel_id` 标记矩阵 AC，`matrix_terms` 保留每项的源轨与增益 |
| Matrix pack 与矩阵 AC | 已混合的 PCM 直接交给对应输出声道 | 绑定自身标记轨号与 UID，系数列表为空 |

每个实例须有实体 UID 可以判断处理方式。支持显式静音输入、负线性系数和 dB 增益。按 [BS.2076-3 §12](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=71)，`-inf` dB 对应静音。预混轨已包含声明的延迟，可直接读取。默认配置遇到显式相位或变量引用时返回 `unsupported`。输入和输出的轨数可以不同。预算按实际样本字宽、交错输入和可能交付的平面数计算。

ABI 1.55 支持原始输入的非负延迟和分段矩阵。以采样点 `n` 为例，一行输出为 `g(n) × Σ cᵢ(n) xᵢ(n − dᵢ)`。每项的延迟在块内保持恒定。按 [BS.2127-1 §6.6.4](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2127-1-202311-I%21%21PDF-E.pdf#page=35) 以十进制毫秒计算 `dᵢ = ceil(采样率 × delay / 1000 − 0.5)`。恰好半个采样点时向零取整。延迟只改变该路输入，输出时钟和节目长度保持原值。

OOA 依据 [BS.2076-3 §9.3](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=63) 扩展为多块处理。每块给出相对起点和时长，区间左闭右开，间隙输出静音。首块或间隙后的块直接采用目标增益。相邻块按输入声道 ID 配对，分别对系数 `cᵢ` 和行增益 `g` 做线性插值，默认占满后一个块。`jumpPosition=1` 时按 `interpolationLength` 插值，缺省立即切换。插值要求各输入一一对应。延迟随块切换。

- 文件内的 SXML 快照保持输入身份和绑定稳定，允许调整增益、延迟和时间块。定位时读取足够的前置 PCM，返回从目标样本开始的结果。
- 连续逐帧输入按 UID 和输入声道 ID 保留历史。同一输入可以移至另一物理轨。首次同步或重同步前的波形按静音处理。新快照实际需要已经丢弃的输入时，`push` 返回 `unsupported`。若所需输入都来自新帧，可直接启用延迟。

`ooa tracks` 列出物理输入参与的输出，`ooa inspect` 和 `ooa render` 的 `binding` 记录按输出列出输入项。见 [C 宿主接口](../HOST_API.md#矩阵来源与近场参数)与[自写素材](../../tests/fixtures/adm_matrix.py)。

## 矩阵变量和极性

[BS.2076-3 表 A1-16](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=22) 描述了系数属性及其单位。[BS.2127-1 §6.6.4](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2127-1-202311-I%21%21PDF-E.pdf#page=35) 的参考渲染范围排除显式 `phase` 和变量。ABI 1.58 提供显式开启的 OOA 扩展。直接矩阵、编码行与解码行共用下列规则。

| 常量 | 变量 | 处理 |
| --- | --- | --- |
| `gain` | `gainVar` | 变量给出有符号线性增益，负值翻转极性。`gainUnit` 仅用于常量 |
| `phase` | `phaseVar` | 单位为度。180° 的偶数倍保持极性，奇数倍翻转极性。其他角度可用[文件矩阵相移](#文件矩阵相移)或[直播矩阵相移](#直播矩阵相移) |
| `delay` | `delayVar` | 非负毫秒数，沿用[逐级延迟取整](#direct-matrix) |

每个参数的常量和变量只能选其一。宿主在创建读取器时提供一组名称与十进制值，同一组绑定适用于所有快照和跳转。名称区分大小写，首尾不能有空白，首字符不能是正负号。XML 引用 `-g` 表示取变量 `g` 的相反数。缺少绑定返回 `unsupported`。读取器检查选中矩阵链的所有系数，按轨道形态仅执行需要的处理级。

[块插值](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=63)先对解析后的系数增益和行增益分别插值。新块的相位与延迟从块首生效。若系数从 1 渐变到 0.5，且相位从 0° 切到 180°，四个采样点的有效系数为 −1、−0.875、−0.75、−0.625。元数据中的系数两端均已计入该块极性。

`programmes`、`tracks`、`inspect` 和 `render` 支持 `--adm-matrix-controls`。`--adm-matrix-var` 每次绑定一个变量，并自动开启扩展。最后一个等号分隔名称与值。

```sh
ooa inspect input.wav --adm-matrix-controls
ooa render input.wav --target 7.1.4 --adm-matrix-var g=0.5 --adm-matrix-var ph=180 --adm-matrix-var lag=0.03125 -o mix.wav
```

## 文件矩阵相移

ABI 1.59 的 `--adm-matrix-fir` 为可定位文件开启任意角度的相移近似，同时启用[矩阵变量和极性](#矩阵变量和极性)。适用于 AXML、BXML 及单文件和多文件 SXML。同步逐帧接口支持整半周极性处理，缓冲逐帧接口另有[独立的 FIR 选项](#直播矩阵相移)。默认设置保持原有支持范围。

```sh
ooa inspect scene.wav --adm-matrix-fir
ooa render scene.wav --adm-matrix-fir --adm-matrix-var ph=37.25 --target 7.1.4 -o mix.wav
```

这是 OOA 的文件处理规则。角度单位来自 [BS.2076-3 表 A1-16](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=23)。采用[解析信号](https://docs.scipy.org/doc/scipy/reference/generated/scipy.signal.hilbert.html)的正频率约定，正角度把 `cos(ωt)` 移到 `cos(ωt + φ)`。按精确十进制数对整周取余，将极性并入本块的两个系数端点。例如 135° 表示负增益和 −45° 余角。`phase_degrees` 报告余角，CLI 在余角为零时省略该字段。

对采样率 `Fs`，取偶数半径 `R = 2 ceil(3 Fs / 80)`。对每个正奇数 `k < R` 取对称 [Blackman 窗](https://docs.scipy.org/doc/scipy/reference/generated/scipy.signal.windows.blackman.html)。令 `d` 为该项的整数延迟，`m = n − d`，计算下式时角度换算成弧度。

```text
w[k] = 0.42 + 0.5 cos(πk/R) + 0.08 cos(2πk/R)
q[m] = Σ 2 w[k] (x[m−k] − x[m+k]) / (πk)
y[n] = c[n] (x[m] cos(φ) − q[m] sin(φ))
```

`m < 0` 时该项为零。每级输入在可读节目区间外按零延拓。每行累加各项后再施加行增益。相位与延迟在块首切换，增益按既有时间线插值。±90° 的同相分量精确为零。滤波接近直流与奈奎斯特频率时会衰减，节目边界会有瞬态，峰值可能高于输入。

原始轨经过两级矩阵时保留独立的双精度中间总线，包括静态编码器。先按编码时刻计算总线，再按解码时刻对总线延迟和移相。已编码和已预混的轨道分别跳过已完成的处理级。快照切换时，预读使用未来样本所属的原始 XML，宿主仍取得当前输出的快照。

48 kHz 时每级最多向前读 3,599 点。两级零延迟的首个输出样本最多需要 7,199 点输入。读取器在跳转后重建左右窗口，按节目时钟交付原长度，时间戳保持不变。`max_matrix_delay_bytes` 包含滤波系数、物理轨和中间总线的滚动窗口，预算不足时先缩短单次输出，连一个采样点都无法交付时返回 `limit_exceeded`。性能与误差见[验证记录](../VALIDATION.md#abi-159-的相移和外部制作验证)。

## 编码与解码矩阵链

ABI 1.56 按 [BS.2127-1 §5.2.6](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en) 选择输入路径。解码 pack 声明输出 DirectSpeakers pack，编码 pack 声明输入 DirectSpeakers pack。两者可通过 `encodePackFormatIDRef`、`decodePackFormatIDRef` 或相互引用关联。输出声道身份由解码行指定，排列遵循输出 pack。

| 轨道引用的 pack | 轨道引用的声道 | 读取器执行的处理 |
| --- | --- | --- |
| 编码 | 原始输入 | 编码，再解码 |
| 解码 | 编码后中间声道 | 仅解码 |
| 解码 | 解码后的矩阵行 | 读取已预混的 PCM |

`audioObject` 显式选取解码 pack。缺少显式选择时，读取器可从 CHNA 和关联关系推断唯一解码器。候选多于一个时返回 `binding_unresolved`。每个解码器限一个编码器，两个 Matrix pack 均为平铺结构。仅在一端写出 pack 引用也能解析。

在普通矩阵模式下，静态编码器的原始输入按解码项顺序展开为实际源轨。每级单独把延迟换算成采样点，再相加。比如 48 kHz 下，两级各 0.03125 ms 时，每级 1.5 点取 1，合计 2 点。各级线性增益相乘，同一源轨经不同中间声道到达同一输出时保留每条路径。解码行和系数可分段插值，预混轨保持原值。[来源视图](../HOST_API.md#矩阵来源与近场参数)给出逐级参数和等效系数。

ABI 1.57 将分段编码作为 OOA 扩展。输入选择沿用 [BS.2127-1 §5.2.6](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en)，各级分别应用 [BS.2076-3 §9.3](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en) 的系数与块增益。每个中间声道是一条总线，有自己的块边界、延迟和插值。若解码项延迟为 `d`，输出采样 `n` 使用 `n` 时刻的解码增益乘以 `n-d` 时刻的总线值。该值采用 `n-d` 时刻的编码增益，读取再早一个编码延迟的输入。两级之间保留双精度；已经编码的输入直接进入解码级。

连续 S-ADM 的原始输入要求编码 pack、编码声道集合及其源 UID 保持一致。解码器可以调整系数、改变顺序或只使用部分中间声道。直播中 UID 可以移至另一物理轨，文件则保持固定轨序。跨帧延迟按源轨和编码总线分别保留历史。未被当前解码行引用的总线仍会更新已保留的历史。文件跳转按两级最大延迟之和预读，依次应用原快照。同步逐帧模式增大延迟后，若非零输出依赖已丢弃的样本，读取器返回 `unsupported`。重同步从新时间原点开始，原点前视为静音。测试见[静态矩阵链](../../tests/adm_matrix_chain.py)和[双级时序](../../tests/adm_matrix_dynamic.py)。

## 静态 HOA 声场

按 [ITU-R BS.2127-1 §5.2.7.3](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2127-1-202311-I%21%21PDF-E.pdf#page=21)，一次根 pack 分配产生一个 HOA 元素。每个分量保留自己的信号、物理轨和 pack 路径。元数据按绑定槽计数，场景按元素计数。多个对象复用同一批信号时，各自保留场景元素与归一化。

- 支持 common definitions 与自定义 pack。分量由 `order` 和 `degree` 定位，ACN 为 `n(n+1)+m`。物理轨号、CHNA 行序与分量顺序相互独立。
- 每个有效快照中，每个 HOA 声道的阶与度保持固定，组内各分量的阶与度组合唯一。组内和各时间块使用相同的归一化与参考半径。按实际 pack 路径读取继承参数，显式声明须相容。SN3D 为默认值，SN3D 与 N3D 最高 31 阶，FuMa 最高 3 阶。
- `screenRef` 须为 0。`nfcRefDist` 可在 pack 或块上声明。非零值要求渲染时提供[播放半径](../rendering.md#hoa-近场补偿)。方程、频率处理和同一快照内的基函数变化返回 `unsupported`。
- `OOA_HOA` 元素沿用通用场景 API。`max_frame_metadata_bytes` 计入每帧展开的 HOA 分量。`inspect` 输出 `hoa_normalization` 和 `hoa_components`。任一分量增益偏离 1 时，该元素的每个分量均附带 `gain`。具有 `OOA_CAP_SCENE_RENDER` 的构建可按[场景渲染合同](../rendering.md)生成扬声器 PCM。

`ooa inspect` 报告 `nfc_ref_dist`。渲染时用 `--hoa-playback-distance` 指定实际或虚拟扬声器的半径，单位为米。`ooa capabilities` 中的 `adm_matrix`、`adm_matrix_timing`、`hoa_nfc`、`hoa_nfc_binaural` 分别对应矩阵读取、矩阵时序、扬声器及双耳近场转换。

```sh
ooa inspect field.wav
ooa render field.wav --target 5.1.4 --hoa-playback-distance 2 -o stage.wav
```

### HOA 分段增益

[BS.2127-1 §5.2.7.3、表 1](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2127-1-202311-I%21%21PDF-E.pdf#page=21) 的参考渲染器要求每个 HOA 声道只有一个块，整组共用起点和时长。OOA 在固定谐波基上扩展了分量增益。每个声道按自己的块时钟切换，场景帧在最早的切换点结束。分量顺序、ACN、信号身份和 AllRAD 归一化保持不变。

- 按 [BS.2076-3 §5.4](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=15)，`rtime` 相对所属对象起点。可给出一个省略起点和时长的块，或按顺序给出带起点和时长的块。共享轨道的对象各自计算起点。每个绑定槽从第二块起逐块计入 `max_endpoint_checks`。
- 每个分量先核对对象及祖先的显式时限。然后在可读节目与对象的交集内合并首尾相接的区间，S-ADM 仅比较当前帧覆盖的部分。各分量合并后的区间须精确相同。公共间隙内整个元素退出场景。单个分量的缺口即使短于一个样本也返回 `unsupported`。同一声道内重叠的块返回 `corrupt`。
- [BS.2076-3 表 A1-11 与 §9.3](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=17) 定义了增益插值，`jumpPosition` 的标准默认值为 0。OOA 的 HOA 多块扩展沿用块内固定增益规则，省略该字段时在块首切换。显式即时切换取 `jumpPosition=1`，省略 `interpolationLength` 或设为零。显式 `jumpPosition=0` 或正插值时长返回 `unsupported`。
- 按 [BS.2076-3 §12](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=71)，分量增益等于[对象路径](#对象交互)有效增益乘以当前块增益。静音将分量输入置零，原始 PCM 保留源幅度。连续块和快照只改变增益时，先调节输入，再用延续的滤波器状态做近场补偿。

S-ADM 完整帧接管当前时段和后续预告。增量帧可只更新一个分量。[BS.2125-1 表 14、§A1.4.9](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2125-1-202205-I%21%21PDF-E.pdf#page=21) 中，追加增益块使用 `changed`，仅延长原块时使用 `extended`。读取器按通道和块 ID 合并，逐帧核对有效区间。一个分量已声明下一帧的块时，其余分量可在下一帧补齐。

文件跳转恢复目标样本的增益和源 PCM。近场滤波历史由渲染器持有。跳转后以新的 epoch 重置渲染器，滤波器从零状态开始。需要与连续播放相同的近场响应时，从本段声场起点重放，或从宿主保存的渲染器快照继续处理到目标样本。

[逐样本测试](../../tests/adm_hoa.py)在样本 13 处应用新的对象增益，并单独追加 Y 分量的增益块。分界点为 17.5 个样本，样本 18 首次使用新块。同步与缓冲读取的 5.1.4 输出分别用四个脉冲的近场响应核对。文件测试在 44.1、48、96、192 kHz 下组合未定时的 X 分量和三个独立定时的分量，核对分数边界、跳转和扬声器输出。

## 源身份与呈现选择

每个输出元素保存 programme/content 上下文、完整对象路径、相同引用的出现序号、pack 实例和槽、channel ID、UID、CHNA 原始行与物理轨号。一个对象可以同时拥有自己的音轨和子对象；每条被选择的路径分别建立元素。共享定义保持一次存储，元素与 PCM 轨的数量独立。

绑定按 pack 槽、channel 与 UID 的 pack 祖先关系求解。经典 PCM 路径要求 `AT_yyyyxxxx_01` 与实际引用的 `AS_yyyyxxxx` 具有相同的类型和编号；每个 PCM stream 关联一个 track format。同一 track format 可由多个 UID 使用。完整实例交换属于同一分配，改变立体声实例内的左右轨分组可能产生多个解。无解、歧义和搜索工作量超限分别提供诊断。

`AT_00000000_00` 标记尚未分配的物理轨。其原始 CHNA 行、UID 与轨号保留，自动分配跳过这条记录；节目显式选择该 UID 时返回带行号的绑定错误。只有未分配记录的 CHNA 产生按源时长读取的空场景。对象中的 `ATU_00000000` 则占用一个明确的静音槽。全零 CHNA 存储槽属于预留容量。[BS.2076-3 §6](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en)

列出 `audioComplementaryObjectIDRef` 的对象是一组互斥对象的默认成员（BS.2076-3 §5.6.3），组内其他成员按原序排在其后。不作选择时呈现默认成员；打开时可为每组选择另一个成员（C 接口为 `ooa_adm_config.complementary_objects`，C++ 为 `AdmReaderOptions::complementary_objects`），组内其余成员连同其下的对象与音轨都不进入呈现。选择不在任何组内的对象、在同一组内选择两次、选中的成员不在所选呈现之内，以及一个对象属于两个组，打开时分别返回参数错误或 `invalid`。元数据列出呈现到达的每个组：成员（默认在前）与实际呈现的成员（C 接口为 `adm_complementary_group`）。

programme 或 content 以 `alternativeValueSetIDRef` 激活对象的 `alternativeValueSet`（BS.2076-3 §5.6.5，第 2 版起）。激活只作用于该 programme，或该 content 之下的路径。同一对象在一个呈现中被激活多于一组、引用不在所列对象之内的组，返回 `invalid`。被互补选择剪去的对象上的组保持未激活。每条路径先用激活组中写明的值替换对象值，再检查该路径是否可渲染。省略的参数沿用对象值。支持 `gain`（线性或 dB）、`mute`、`positionOffset` 和 `audioObjectInteraction`。初始增益按生效的 `gainInteractionRange` 限定。对象缺少 `interact=1` 时，第 3 版将显式交互元素判为 `invalid`，早期版本忽略该元素。`audioObjectLabel` 只作描述。生效的 `headLocked` 须为零。例如，AVS 中的 `headLocked=0` 可以覆盖对象的 `headLocked=1`。同一对象在其他 content 路径上仍可继承原值并返回 `unsupported`。元素的对象路径上记录各对象在该路径生效的组（C 接口为 `ooa_adm_path_view.alternative_value_set`）。

多个元素可引用同一信号，每帧按信号 ID 交付一份 PCM 平面。逐帧输入中的非零参考半径声场按节目、内容、对象路径与 pack 实例保留元素身份，按 UID 标记信号，换轨时沿用该信号的滤波历史。物理轨号由绑定提供。静音槽可以共用零平面，各自保留槽位身份。`ElementId`、`SignalId` 和来源谱系在分块读取与 seek 中保持稳定。元数据采用规范化十六进制 ID；原始大小写仍可从 AXML 字节查阅。

## 对象初始位置偏移

Objects 按 [BS.2076-3 §5.6.5](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=38) 和 [§13](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=71) 计算播放初值。极坐标使用 `azimuth`、`elevation`（度）和 `distance`，Cartesian 使用 `X`、`Y`、`Z`。

1. 每轴取激活的 AVS 中的 `positionOffset`，省略时取对象的同轴值，两处都省略时取 0。AVS 中的 `audioObjectInteraction` 整体替换对象的交互设置。
2. 当对象 `interact="1"`、生效的交互设置 `positionInteract="1"` 且该轴的 `positionInteractionRange` 同时给出 min 和 max 时，将初值限制在这两个界限之间。其他轴沿用各自初值。
3. OOA 对嵌套对象按所选路径逐级累加偏移，再加到块位置上。距离下限为 0，方位角按整周折回 −180°…180°。有效偏移非零时，路径下的每个块都须为同一坐标系的 Objects。跨坐标系、DirectSpeakers、Matrix、HOA 和偏移后仰角超出 ±90° 时返回 `unsupported`。

场景帧交付偏移后的运动端点，原始块位置保留在 XML 中。S-ADM 按当前快照给渐变两端施加一次偏移，包括从上一帧继承的前驱。

[BW64 用例](../../tests/adm_reader_tests.cpp)中，同一物理轨经两条 content 路径呈现。原方位为 10°，偏移范围为 −40°…20°。对象的 −60° 经限制后指向右前方 −30°，另一条路径的 AVS 给出 50°，经限制后指向左前方 30°。5.1 输出分别为原幅度和半幅度。[SXML 用例](../../tests/adm_sxml_file.py)对同一轨道在完整帧、增量帧和下一完整帧之间跳转，核对 2、6、8、10 路扬声器上的 PCM。

## 对象交互

宿主按 `audioObjectID` 和参数给出目标值。读取器先选择节目、互补对象和 `alternativeValueSet`，再按路径解析创作者的交互权限和范围。参数含义见 [ITU-R BS.2076-3 表 A1-30、条款 12–13](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=70)。

```cpp
ooa::AdmReaderOptions options;
options.object_controls["AO_1003"] = {
    {ooa::AdmParameter::gain, 0.75},
    {ooa::AdmParameter::azimuth, 15.0}
};
```

| 参数 | 宿主值 | 生效条件 |
| --- | --- | --- |
| `gain` | 非负线性倍率，替换该级初始增益 | 允许增益交互，按可用上下限裁剪 |
| `mute` | 1 静音，0 解除该级静音 | `onOffInteract=1` |
| `azimuth`、`elevation`、`distance` 或 `x`、`y`、`z` | 相对块位置的偏移，角度用度，其他用归一化坐标 | 允许位置交互，非零偏移与 Objects 块坐标系一致 |

`interact=1` 开启交互。省略 `audioObjectInteraction` 时，OOA 允许增益和位置调节。存在该元素时，按其开关授权。只要给出了任意位置范围，就只开放同时声明上下限的轴。AVS 的交互元素整组替换对象的权限与范围，初始偏移则逐轴覆盖。

同一对象出现在两条路径时，输入值共用，各自按有效范围裁剪。例如请求 15°，两条路径上限分别是 10° 和 20°，最终偏移为 10° 和 15°。沿路径逐级相乘增益、累加偏移。`interactions` 保存各级合成前的值，以生效的 AVS ID 或对象 ID 为键。

文件打开时检查所选呈现。SXML 的每项设置须在至少一个快照中获准，后续跳转复用该快照的范围。实时 S-ADM 通过 `set_object_controls` 替换整组设置，下一次接收元数据时按当前权限应用。已接收的帧保留原设置。详见 [C 接口](../HOST_API.md#adm-对象交互)。

## 时间与增益

[BS.2076-2 §5.11](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-2-201910-S%21%21PDF-E.pdf#page=49) 的长式时间允许可变位数。`00:00:00.1` 与 `00:00:00.4800S48000` 都是 1/10 秒，读取器保留原文。[BS.2076-3 §5.13](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2076-3-202502-I%21%21PDF-E.pdf#page=55) 的十进制秒至少五位小数，长式采样时间的分子、分母等宽。短式 `interpolationLength` 单独按文档版本解析。

文件样本 0 对应所选节目的起点。`audioProgramme.start` 是对外时间码。存在 `end` 时，声明时长为 `end − start`，声明帧数向上取整，实际可读帧数为声明帧数与源 PCM 帧数的较小值。缺少 `end` 时读取到源末尾。元数据分别交付源长度、声明长度与实际长度。

对象 start 位于同一节目时间轴，子对象起点沿该轴解释。明确的对象和祖先时限先验证，之后才按可读长度裁剪。省略子对象 duration 时保留缺省语义；有限祖先下无法按本 profile 确认隐式包含关系的组合返回 `unsupported`，附带父子来源。

源时间使用精确有理数。活动区间在采样时刻取 `[ceil(start), ceil(end))`，运动仍使用原来的分数端点。首块或间隙后的块立即采用其目标；连续 Objects 块在前后扬声器增益向量之间线性插值，jump 可设置较短插值时长。零时长和没有覆盖整数采样的块仍参与下一段的前态计算。[BS.2127-1 §§6–7](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en)

块增益和所属对象的有效增益各应用一次，原始 PCM 平面保持源幅度。对象的有效增益是选中路径上各级对象增益的乘积（每级先按已启用的初始增益范围限定），路径上任一对象静音即为 0；同一子对象经不同父对象出现时，各路径分别计算，每级增益只应用一次。Python EAR 拒绝有子对象的对象带增益或静音，因此这一处理没有现成的参考渲染，测试以闭式结果核对。激活的 alternativeValueSet 先按上节取代对象的增益与静音，再参与路径上的乘积。实际超出 profile 的空间或交互处理会在选中呈现中给出诊断。

DirectSpeakers 块默认采用 BS.2127 的块内固定增益合同，相邻块在边界切换，与 Python EAR 一致。块中写明 `jumpPosition`（BS.2076-3 起 DirectSpeakers 才有这一元素）时按 [BS.2076-3](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en) 表 A1-11 与 §9.3 处理：与前一块首尾相接时，取值 0 使增益在整个块内从前一块的增益线性变到本块的增益，取值 1 带 `interpolationLength` 时在该时长内变化后保持，取值 1 不带时长（或时长为 0）时在块首切换；没有相接的前一块时，块的增益覆盖整个块。只有增益渐变，路由（位置、范围、标签、频率）在渐变的两块之间须相同，否则返回 `unsupported`；时长超出块返回 `invalid`。渐变保留原始的分数端点，场景帧中为 `AdmDirectSpeaker::gain_ramp`，C 接口为 `ooa_adm_direct_speaker_view` 的 `gain_ramp` 等字段；渲染逐样本计算增益，任意分块与跳转后的输出相同。BS.2076-3 表 A1-11 把省略的 jumpPosition 视为 0，这里省略时仍按 BS.2127 切换，以保持与现有渲染的一致。

## Cartesian 坐标

X 向右、Y 向前、Z 向上，扬声器立方体在三轴上各占 −1…1。场景帧按原样保留 X/Y/Z：对象运动为 `AdmCartesianRamp`（C 接口 `OOA_ADM_CARTESIAN`，端点的 `position` 即 X/Y/Z），DirectSpeakers 元素带 `cartesian` 位置，此时不使用其 polar 字段。profile 标识保持 `adm_direct_polar_v1`。

默认 `polar` 模式按 [BS.2127 §10](https://www.itu.int/rec/R-REC-BS.2127/en) 的点转换求方向和距离，再交给与 polar 相同的点源面板器或 DirectSpeakers 面板器；运动仍在两个端点的扬声器增益之间插值。转换后的距离等于 max(|X|, |Y|, |Z|)：立方体表面为 1，内部小于 1，外部大于 1，按下文的距离规则处理。连续 Objects 块存在正时长插值时，前后块须使用同一坐标系。零时长 jump 在边界直接采用新块的坐标和增益。DirectSpeakers 仍先按标签与 common pack 路由，标签对应不到目标扬声器时才使用转换后的位置。Cartesian 范围与屏幕锁需要原生 DirectSpeakers 路由。

`--adm-cartesian` 为扬声器和双耳虚拟布局选择路由。`polar` 为默认值。`allocentric` 自 ABI 1.56 起对 Objects 使用扬声器立方体。ABI 1.57 增加 `direct`，只对 Cartesian DirectSpeakers 启用原生路由。`all` 同时启用两项。极坐标输入沿用原路由。位置、尺寸与参考结果见[渲染合同](../rendering.md#adm-cartesian-坐标)。

```sh
ooa render scene.wav --adm-cartesian all --target 7.1.4 -o room.wav
```

## 对象尺寸

Objects 块的 width、height、depth 按原值进入场景帧（`AdmExtent`，C 接口为 `ooa_motion` 与 `ooa_update_view` 的 `first_extent`／`last_extent`）。polar 块的 width、height 以度计，范围 0…360，depth 以距离计；Cartesian 块的 width、depth、height 分别沿 X、Y、Z，取 0…1。超出这些范围或为负的值返回 `invalid`；Cartesian 尺寸大于 1 时 BS.2127 的转换没有定义，返回 `unsupported`。全为零即点源。

渲染按 [BS.2127](https://www.itu.int/rec/R-REC-BS.2127/en) 的 polar extent 面板器（libear `PolarExtentPanner`）把增益分布到尺寸覆盖的方向上，功率归一；depth 在距离 1 ± depth/2 两处计算后合成。默认模式下 Cartesian 块的尺寸随位置一起按 §10 转换为 polar 尺寸。`allocentric` 模式沿三个坐标轴计算尺寸。块之间的尺寸变化与位置一样，在两个端点的扬声器增益之间插值。参考对照见[渲染合同](../rendering.md#adm-对象尺寸)。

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

宿主通过 `find_package(OpenObjectAudio CONFIG REQUIRED)` 链接 `OOA::ooa`。读取器从宿主提供的固定长度 `read_at` 数据源同步读取，打开时选择节目并验证绑定和时间线。每次读取交付拥有型 `ooa_frame`；独立元数据句柄提供节目清单、静态 XML 或累积快照、TrackUID、物理轨号、CHNA 行及对象和 pack 路径。读取器销毁后，已持有的帧和元数据仍可独立访问。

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

`AdmSerialReader` 按 [BS.2125-1](https://www.itu.int/rec/R-REC-BS.2125/en) 逐帧读取串行 ADM。元数据帧与 PCM 分开到达：宿主每次 `push()` 一个帧文档，同步模式再以 `read()` 或 `read_multi()` 交付该帧时段的交错 float PCM，读取器返回与 `AdmReader` 相同格式的场景帧（profile `adm_direct_polar_v1`）。实验性 C++ SDK、[C ABI 1.50](../HOST_API.md#s-adm-的-c-接口) 与 [Python](../PYTHON.md#s-adm-帧读取) 共用同一读取器。通过逐帧接口时，宿主负责传输、解包及配对。带 SXML 的文件可直接用[文件读取器](#bxml-与-sxml)打开。

### 同步合同

[BS.2125-1 表 9](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2125-1-202205-I%21%21PDF-E.pdf#page=18) 允许帧起点和时长使用短式采样计数，如 `0S48000` 或 `500000S48000`。省略时、分的十进制秒只适用于帧时长。帧头及局部时间的十进制秒须至少五位小数，长式采样计数须等宽。

| 项目 | 规则 |
| --- | --- |
| 时钟 | 样本 0 为所选 `audioProgramme` 的 `start`（未选择时取 ID 最小的 programme，尚无 programme 时为时间 0）。帧 `start` 与 `audioProgramme.start` 使用同一时间基准，帧的首样本为 `(start − programme start) × fs`。帧起点相对节目起点的偏移与 `duration` 须落在整样本上，帧起点早于节目起点返回 `invalid` |
| 覆盖范围 | 一帧描述 `[start, start + duration)` 的 PCM。`push()` 之后须向读取器交齐该帧的 `sample_count` 个样本，才能推入下一帧；提前推入返回 `invalid_argument`，状态与未读 PCM 保持不变 |
| PCM 轨 | 宿主交付 `channels` 路交错 float32。选中 UID 声明的 `sampleRate` 和 `bitDepth` 须分别匹配采样率和 32 位字宽。`trackID` n 对应该接口的第 n 路（从 1 起），超出接口宽度返回 `invalid` |
| 选轨 | 同一帧的 `transportID` 须唯一。用 `transport_id` 或[接口列表](#多接口同步输入)选择映射，分别检查各接口的 PCM 格式和轨号。等待帧执行相同的选择规则。所选映射以外的轨数可超过宿主输入宽度 |
| 连续 | 同一 `flowID`、`frameFormatID` 的计数加 1，且 `start` 等于上一帧的终点 |
| 节目末尾 | 超出 programme `end` 的 PCM 仍须读完，得到不含元素的场景帧 |
| 局部时间 | `frameFormat` 的 `timeReference` 缺省为 `total`，块使用 `rtime` 与 `duration`。为 `local` 时块改用 `lstart` 与 `lduration`，从帧 `start` 起计（BS.2125-1 表 9、A1.4.9），五种类型的帧均可使用。`timeReference` 在一个 flow 内固定，新 flow 或 `reset()` 之后可以改变 |

[BS.2125-1 表 9](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2125-1-202205-I%21%21PDF-E.pdf#page=18) 用 UUID 标识一条 flow。SXML 文件、逐帧读取器和离线接收器按 [RFC 4122 第 3 节](https://www.rfc-editor.org/rfc/rfc4122.html#section-3) 比较 UUID 的值。标准连字符格式中的十六进制字母可用大写、小写或混合写法。同一 UUID 改变大小写时，接收器沿用帧时钟偏移、重发判定和受损帧记录，读取器保留分段状态与节目时间线。两帧均省略 `flowID` 时视为同一 flow。其他格式的标签按去除首尾空白后的原文比较。

帧头字段按原样交付：ID、计数、类型、flowID、countToFull、`timeReference`、时间字符串、changedIDs、该帧是否携带所选 transport，以及分段帧的段号、`numMetadataChunks`、`countToSameChunk` 与 `chunkAdmElement`。每帧的元数据（`metadata()`）是累积状态写回的 AXML 与 CHNA 行，经与文件读取相同的解析、绑定和时间线编译；元数据随帧更新，宿主以当前帧的 `metadata()` 对照场景元素的来源。

### 直播矩阵相移

ABI 1.60 的缓冲模式采用与[文件相移](#文件矩阵相移)相同的双侧滤波和两级时间线。适用于允许预读的宿主工作线程。输入按 XML 时钟推进，宿主另外提取输出帧和该帧所属的元数据快照。同步模式继续使用原来的读取接口。调用顺序见 [C 接口](../HOST_API.md#直播缓冲模式)和 [Python 示例](../PYTHON.md#s-adm-矩阵相移与缓冲读取)。

设 `W = 2 ceil(3 Fs / 80) − 1`。每段从首个有效样本开始为将来的系数变化保留窗口。原始输入含编码总线时，先由物理轨生成总线，再由总线生成输出，各需 `W` 个后续采样点。其余已同步输入统一等待 `W` 点，包括直接轨和预混轨。48 kHz 下首点需收到 3,600 或 7,199 个输入点。等待同步的空场景可以直接交付。输出时间戳和节目长度保持原值。

- 轨道历史跟随 `audioTrackUID`。同一连续段可以更换物理轨序、跨接口移动 UID、改变各级系数及延迟。映射的 UID 集合、节目声明时长和编码器绑定保持稳定。变更这些身份前应结束并重置读取器。
- 每级延迟上限 `D` 由 `matrix_max_delay_samples` 给出，零值采用 `floor(Fs / 4)`。每个 UID 和每条编码总线分别保留 `D + W` 个历史点。原始轨额外预留总前瞻，总线预留一级前瞻。滤波系数和滚动窗口共用 `max_matrix_delay_bytes`。可接收但尚未交付的 PCM 上限为总前瞻加一个块，块长最高 4,096，受内存预算约束。
- 每段排队的快照合计受 `max_axml_bytes`、`max_compiled_items` 和 `max_binding_work` 限制。超限时提交返回 `limit_exceeded`。分段帧的静态段只更新组装状态。
- 时钟不连续、失去同步或文档处理失败时，读取器按旧段的末尾零延拓，先交付旧段的剩余样本。新段从自己的起点建立历史。`finish()` 封闭最后一段，排空后总交付长度等于已接收长度。`reset()` 直接丢弃全部未交付数据。
- 同一完整帧连续到达两次时，读取器在第一次交付的区间末尾封闭旧段。重复帧开启新段和新 epoch，宿主在两个 epoch 中各收到一次该区间。旧段末尾按零延拓，右侧滤波窗口覆盖段末的输出可能随之改变。宿主可在推入前丢弃重复帧。
- 等待中的帧按原长交付不含元素的场景，其 PCM 不进入任何一段的历史。随后由完整帧恢复时，若该帧与等待帧属于同一 flow，且计数和时间连续，epoch 不变，新段仍从该帧起点建立历史。等待期间没有编码系数，编码总线在此前没有定义。
- 段起点可以晚于节目起点，例如中途加入时的首帧。输出时间戳沿用节目时钟，起点之前视为静音。`timeReference="local"`、`lstart` 为 0 的帧与内容相同的 `total` 帧输出逐位相同。

### 局部时间的换算

局部帧中的块记录帧 `start + lstart`，即节目时钟上的绝对时间。每次编译时，读取器从该时间减去节目起点和当前帧绑定到该通道的对象 `start`，得到写回的 `rtime`。`lduration` 写回为 `duration`。块的绝对时间在随后的 `intermediate` 帧、继承前驱和裁剪历史中保持不变，`rtime` 每次从它重算，因此偏移只施加一次。`metadata()` 的 AXML 中只出现 `rtime` 与 `duration`，属性顺序沿用帧中书写的顺序。换算保留精确时间，等值的十进制和分数写法可能不同。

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

随机接入时，读取器从中途加入、间隙、新 flow、`reset()` 或失败之后开始收集，直到 1 至 `numMetadataChunks − 1` 号段各收到一次。此前的末段返回 `waiting`，与等待中的 `intermediate` 帧相同。紧接在连续的 `full`、`header`、`all` 或 `intermediate` 帧之后，尚未收到的静态段由进入分段序列前的元数据补足。元素一经分段提供，此后只使用分段中的定义，同号段撤回元素时立即生效。通道格式始终只来自分段。全部静态段到齐后只用分段内容。

| 条件 | 结果 |
| --- | --- |
| 同一帧的各段 | 计数、flowID、`start`、`duration`、`timeReference` 与 `numMetadataChunks` 须相同，段号严格递增。重复、乱序、在末段之后再出现同帧的段、在同一帧内改用其他帧类型都返回 `invalid` |
| `frameFormatID` | `divided` 帧缺少段号、段号为 00 或大于 `numMetadataChunks`、其他类型的帧带段号均返回 `invalid` |
| `numMetadataChunks` | `divided` 帧必需，取值 2–255；连续的两帧之间改变返回 `invalid`（规范写作 should），不连续时重新收集 |
| 帧属性 | `countToFull` 出现在 `divided` 帧上、`numMetadataChunks` 或 `countToSameChunk` 出现在其他类型的帧上、`countToSameChunk="0"` 均返回 `invalid`；`chunkAdmElement` 须为 ADM 元素类型名，只在 `divided` 帧上接受 |
| 合成 | 同一 ID 出现在两段中返回 `invalid`。逐帧读取时首次收齐静态段需要 transport，缺失时返回 `invalid`。到期缺段后的映射恢复见下节 |
| 局部时间 | 静态段中带 `lstart` 或 `lduration` 的块返回 `unsupported`，这类时间只对所在帧有效，不能留给后续帧 |
| 资源 | 保留的静态段文档总字节计入 `max_axml_bytes`，超出返回 `resource_limit` |

#### 静态段丢失与恢复

按 [BS.2125-1 A1.4.7、表 11](https://www.itu.int/dms_pubrec/itu-r/rec/bs/R-REC-BS.2125-1-202205-I%21%21PDF-E.pdf#page=19)，第 `k` 帧的静态段声明 `countToSameChunk=N` 时，同号段应在第 `k+N` 帧再次出现。各段分别计时。新到的同号段替换原有内容和预告。省略该属性表示下次出现时间未知，读取器会沿用当前段，直至它被替换或序列中断。末段上的该属性只随帧头报告。

在连续的分段帧中，收到的段号越过到期段号时，OOA 按以下规则处理。

- 逐帧读取器移除到期缺失的段，保留其他已收到的静态段。任一段都可能更新轨道映射，因此恢复还需缺口之后的 `transportTrackFormat`。它可以出现在同帧的后续段中。
- 当前帧的末段返回 `waiting`，epoch 加 1。宿主仍按原节目时钟交付 PCM，此时场景为空。静态段和轨道映射齐备后，末段返回 `resynchronised`。独立的完整快照也可恢复播放。
- SXML 文件要求连续的场景，打开节目时发现到期缺段即返回 `corrupt`（timeline）。

丢失末段与丢失整帧一样，下一帧重新收集全部静态段。静态段上的 `changedIDs` 只随帧头报告，合成快照中元素的撤回由所在段的替换体现。

### 重同步与 epoch

| `AdmSerialStatus` | 条件 | PCM |
| --- | --- | --- |
| `presented` | 帧延续上一帧，或是第一帧 | 按累积元数据呈现 |
| `resynchronised` | 等待、间隙、计数跳跃、新 flow、`reset()` 或失败的 `push()` 之后，由 `header`、`full`、`all` 帧或静态段已齐的分段帧末段重建 | 按新元数据呈现 |
| `waiting` | 缺少前序状态的 `intermediate` 帧，或仍需收集静态段或恢复轨道映射的分段帧末段 | 读完 PCM，场景帧不含元素 |
| `partial` | 分段帧的静态段 | 无 PCM，继续推入同帧的下一段 |

同一 flow 丢帧后，等待帧沿用已知节目起点。首次加入、新 flow、`reset()` 或帧处理失败后，等待帧从时间 0 计时。帧间中断或节目起点改变时，`epoch` 加 1，宿主据此重置渲染器。帧处理失败会丢弃连续状态和保留的静态段，随后收到的 `intermediate` 帧或分段帧末段进入 `waiting`，直到下一个完整帧或静态段收齐的分段帧。提前调用 `push()` 属于调用顺序错误，原帧继续可读。

### 离线接收

BS.2125-1 不规定 S-ADM 的传输、分包及元数据与音频的配对方式（A1.1）。实验性 C++ SDK 的 `AdmSerialReceiver` 按本库的分片约定回放录下的传输，把可用的帧文档按序交给 `AdmSerialReader`。C ABI 与 Python 暂不提供。

| 字段 | 约定 |
| --- | --- |
| `sequence` | 传输序号，按 `sequence_bits`（8–64，默认 16）回绕。一个帧文档或分段帧的一段拆成序号连续的一个或多个分片 |
| `first`、`last` | 分别标记文档的首片与末片。单片文档两者都置位 |
| `timestamp` | 帧首个 PCM 样本的媒体时间戳，默认以 PCM 样本计，也可指定独立时基。按 `timestamp_bits`（16–64，默认 32）回绕。同一帧的全部分片，包括分段帧的各段，取同一值 |
| `arrival` | 接收时刻，按 `sample_rate` 以 PCM 样本计，保持单调不减。超时只由它计算，同一份录制回放结果相同 |

接收器按序号排序，分片与预期序号的距离须小于半个回绕周期。缺口之后最多保留 `max_reorder` 个分片（默认 64）。等待分片与已组装的部分文档合计超过 `max_pending_bytes`（零值取 `max_axml_bytes`）时结束等待，单个文档的上限始终为 `max_axml_bytes`。

缺口后的首个分片到达满 `timeout` 个样本（零值取 0.2 秒）、保留数或字节数超限、或调用 `finish()` 时，接收器放弃缺口并报告 `lost`。到达时刻恰好等于截止时刻的补片计为 `late`。`advance()` 可在没有分片时推进接收时刻。开头按相同规则等待，首批分片可以乱序到达。重复分片报告 `duplicate`，已放弃的序号报告 `late`。接收器保留最近 `max(1024, 4 × max_reorder)` 个序号的记录，更早的分片统一报告 `late`。

`AdmSerialReceiver::create(options)` 按 PCM 样本解释媒体时间，初值取首个交付文档的原始时间戳，64 位按有符号整数解释。宿主可用 `AdmSerialReceiver::create_with_clock(options, clock)` 指定同一时刻的两个时钟读数。以下配置将 90 kHz 媒体时间戳 90000 对应到 48 kHz 录音的样本 7。

```cpp
ooa::AdmSerialReceiverOptions options;
options.sample_rate = 48'000;
auto receiver = ooa::AdmSerialReceiver::create_with_clock(options, ooa::AdmSerialMediaClock{
    .ticks_per_second = 90'000, .timestamp = 90'000, .pcm_sample = 7});
```

设媒体时钟频率为 $F_t > 0$，PCM 采样率为 $F_s$，对应点为展开回绕后的时间戳 $t_0$ 和样本号 $s_0$。每个文档的 `timestamp` 返回展开后的媒体时钟值 $t$。默认将 `pcm_start` 取为最接近该时刻的样本

$$
s_0 + \left\lfloor (t - t_0) \frac{F_s}{F_t} + \frac{1}{2} \right\rfloor .
$$

换算使用精确整数比，恰好半个样本时取较晚的样本。示例中的时间戳 90004 对应样本 9。`pcm_count` 沿用帧头时长对应的整数样本数。

独立振荡器之间存在固定频差时，宿主可提供两次同步观测。`AdmSerialReceiver::create_with_clock_span(options, first, last)` 取两个 `AdmSerialClockPoint` 的读数 $(t_0, s_0)$、$(t_1, s_1)$。时间戳须先展开回绕，两个时钟的读数均须严格递增，否则创建时抛出带 `invalid_argument` 诊断的 `AdmReaderError`。录音位置可为负值。接收器将上式中的 $F_s/F_t$ 换成 $(s_1-s_0)/(t_1-t_0)$，在观测区间内外都按这个固定比率从首个对应点换算。该比率也用于反算媒体时间和选择回绕周期。

例如标称 90 kHz 的媒体时钟在 48 kHz 录音的 60 秒内走过 5,399,730 个刻度，实测频率为 89,995.5 Hz。以下配置将时间戳 5,489,730 对应到样本 2,880,007。沿用标称频率会提前 144 个样本。

```cpp
auto measured = ooa::AdmSerialReceiver::create_with_clock_span(
    options, {.timestamp = 90'000, .pcm_sample = 7},
             {.timestamp = 5'489'730, .pcm_sample = 2'880'007});
```

若频差随时间变化，宿主可向 `AdmSerialReceiver::create_with_clock_points(options, points)` 传入整份录制的同步观测。至少提供两点，时间戳和 PCM 样本号都按展开后的读数严格递增。接收器在创建时保存各段的换算参数，随后宿主即可释放原始数组。只有两点时与 `create_with_clock_span` 等价。

对 $t_i \le t < t_{i+1}$，接收器采用该段实测比率计算录音位置

$$
s_i + \left\lfloor (t-t_i) \frac{s_{i+1}-s_i}{t_{i+1}-t_i} + \frac{1}{2} \right\rfloor .
$$

观测范围之前沿用首段比率，之后沿用末段比率。反算时按 PCM 样本号选择区间，并交换公式中的 $s$ 与 $t$。例如一个长帧中途跨过观测点，下一帧选择回绕周期时使用前帧结束样本所在区间的比率。

以下录制的媒体时钟在第一分钟慢 50 ppm，第二分钟快 50 ppm。90 秒处的时间戳 8,189,865 对应样本 4,320,007。仅用首尾两点取整段平均频率会提前 72 个样本。

```cpp
const ooa::AdmSerialClockPoint points[]{
    {90'000, 7}, {5'489'730, 2'880'007}, {10'890'000, 5'760'007}};
auto calibrated = ooa::AdmSerialReceiver::create_with_clock_points(options, points);
```

当媒体时钟较粗时，多个样本可能落在同一刻度。首个文档或切换 flow 后默认按上述公式取最近样本。同一 flow 内，接收器可根据前一交付文档的 `pcm_start − frame_start` 推算当前帧的起点。仅当推算起点位于已交付 PCM 之后或恰在其终点，且按候选样本所在区间反算到最近的媒体刻度正好等于 $t$ 时，采用该起点。宿主提供的[同步标记](#从录制中途接入)优先于连续性推算。即使同一刻度覆盖观测点两侧的样本，或中间丢失文档，也能保留实际样本间隔。反算遇到半刻度时同样取较晚者。

例如 192 kHz PCM 配 90 kHz 媒体时钟，两者从 0 开始，帧率为 24000/1001。第 2 帧的起点是样本 8008，时间戳为 3754。样本 8008 和 8009 都对应这个刻度，接收器用首帧建立的偏移选取 8008。若时间戳变为 3755，接收器改用最近样本 8011，并报告 `realigned` 和 `pcm_skip=3`。

当一个时间戳刻度覆盖多个 PCM 样本时，首帧按最近样本定位可能与真实采集位置相差一到数个样本。若后续帧的连续位置反算到相邻刻度，重算的位置可能落在已交付区间内，该帧按重叠处理。较细的时间戳或与首帧同步的观测可减少此类歧义。校准只换算录音位置，各段保留 `sample_rate` 下的帧长度、到达时刻与超时。宿主负责提供同步观测和按需重采样 PCM。多份录制可各自校准媒体时钟，再按各自的 `pcm_start` 取样。`read_multi` 和 `write_multi` 的各路输入仍须共用节目采样率、节目样本位置与 epoch。

默认情况下，指定媒体时钟对应点时，首个时间戳取最接近 $t_0$ 的回绕周期。后续帧将上一段 PCM 的结束样本按同一规则换回媒体时钟，再选最近的回绕周期。首帧仍在接收静态段时沿用该帧的时间戳。时间戳与选择周期所用的基准之差须小于半个媒体时钟回绕周期，帧本身可更长。恰好相差半周期时有两个等距候选，接收器报告 `dropped` 和 `timestamp`，保留原对齐点。对非分段帧，宿主可提供[同步标记](#从录制中途接入)后用新序号重送文档。展开的时间戳、PCM 起点、结束样本和 `pcm_skip` 均需落在 `int64_t` 范围内。

#### 异步采集的时钟读数

媒体计数器和录音样本号可以分别采集。宿主为每次读数记录同一个单调时钟上的采集时刻，将两组 `AdmSerialClockObservation{capture_time, position}` 交给 `create_with_clock_traces`。`capture_time` 的原点和单位须一致，`position` 分别为已展开的媒体刻度和录音样本号。每组至少两点，组内两列分别严格递增，否则创建时报告 `invalid_argument`。接收器在创建时复制校准数据。

以下两组读数的采集时刻以毫秒计。时间戳 90,030 对应 $1/3$ ms，此时录音位置为样本 2,880,007。若先将采集时刻舍入至整毫秒，会提前 16 个样本。

```cpp
const ooa::AdmSerialClockObservation media[]{{0, 90'000}, {100, 99'000}};
const ooa::AdmSerialClockObservation pcm[]{{-1, 2'879'943}, {50, 2'882'391}};
auto receiver = ooa::AdmSerialReceiver::create_with_clock_traces(
    {.sample_rate = 48'000, .timestamp_bits = 16}, media, pcm);
```

以采集时刻为自变量，对媒体刻度和录音位置分别作分段线性插值，得到 $T$ 和 $S$。两组各自按首末区间外推。时间戳 $t$ 对应 $S(T^{-1}(t))$，反算录音样本 $s$ 的媒体刻度用 $T(S^{-1}(s))$。区间选择和换算保留精确分数，仅在最终计数器上舍入，恰好一半取较晚者。首个媒体观测确定默认的回绕基准。粗刻度下的样本选择、帧时钟同步标记和[分段录制](#分段录制)沿用上述规则。

采集时刻应对应计数器的实际读数。分片的到达时间只用于超时。采集延迟、读数抖动和外推期间的频差都会影响定位。接收器按原帧长度交付，PCM 重采样由宿主处理。

#### 采集回绕时钟的校准点

录制端在同一时刻读取媒体计数器和录音样本号。首个对应点给出标称频率、已展开的时间戳和录音样本号。后续每个 `AdmSerialClockReading` 保存原始时间戳的低 `timestamp_bits` 位和录音样本号，按录制顺序排列。分片到达时刻含传输抖动，只用于超时。

以上述两分钟录制为例，16 位计数器在第一分钟回绕 82 次，第二分钟又回绕 83 次。两段都与标称的 5,400,000 个刻度相差 270 个刻度。以下配置得到与上述三个展开点相同的分段校准。

```cpp
const ooa::AdmSerialClockReading readings[]{{50'242, 2'880'007}, {11'024, 5'760'007}};
auto logged = ooa::AdmSerialReceiver::create_with_clock_readings(
    {.sample_rate = 48'000, .timestamp_bits = 16}, {90'000, 90'000, 7}, readings, 270);
```

对相邻样本号 $s_{i-1}$ 和 $s_i$，接收器以**上一观测值**为起点，按标称频率预测 $p_i = t_{i-1} + \lfloor (s_i - s_{i-1})F_t/F_s + 1/2 \rfloor$。设位宽 `timestamp_bits` 为 $b$，回绕周期 $M = 2^b$，容差 $E$ 为 `max_tick_error`。在闭区间 $[p_i-E,p_i+E]$ 中选取与原始读数模 $M$ 同余的时间戳 $t_i$。$E < M/2$ 保证至多一个候选。每段以实际的 $t_i-t_{i-1}$ 换算录音位置。文档帧的对齐容差由 `set_frame_clock_tolerance` 单独配置。

至少提供首点和一次后续观测。两轴须严格向前，展开后的时间戳须在 `int64_t` 范围内。容差越界、无解或读数无效时创建失败，诊断为 `invalid_argument`。录制端应按最大累计频差和量化误差确定观测间距。例如 90 kHz 时钟偏差为 50 ppm，每小时累积 16,200 个刻度。在 16 位计数器上每小时一次观测可区分周期，六小时一次可能误选相邻周期。

整周期偏差在原始读数中不可见。录制端应单独标记计数器或录音重启。接收器的 `finish()` 保留传输序号和录音位置。计数器重启后为新段创建接收器，连续节目的交接见[分段录制](#分段录制)。

#### 分段录制

当媒体时钟、分片序号或到达时刻重新起算，节目仍在继续时，将各段的录音位置换算到同一条 PCM 样本轴。先处理旧接收器 `finish()` 返回的全部文档及其 PCM，再用新段的观测点创建接收器，调用 `resume_recording` 并沿用原来的 `AdmSerialReader`。例如上一段已交付至样本 48,000（右端点），新段的 90 kHz 时间戳 0 对应样本 48,480。

```cpp
auto next = ooa::AdmSerialReceiver::create_with_clock(
    {.sample_rate = 48'000, .timestamp_bits = 16}, {90'000, 0, 48'480});
next->resume_recording(*receiver);
receiver = std::move(next);
```

- 新接收器复制旧段最后交付的帧身份、录音偏移和已交付 PCM 终点。例中首个完整帧的时间戳若为 0，`pcm_start` 为 48,480，`pcm_skip` 为 480。帧时钟与录音的偏移改变时，新帧首份文档置 `realigned`。录音位置重叠报告 `overlap`。即使序号从零开始，重发同一 flow 中已交付的帧或段仍报告 `repeated`。
- 新段按自己的序号和到达时刻重排，跨段缺少的分片数未知。校准点、帧时钟容差和同步标记由新段单独设置。首份交付文档按新时钟定位，粗刻度默认取最近样本。已知准确的起点时，在接收前设置[同步标记](#从录制中途接入)。同段后续文档再按该段的偏移推算。
- 切点可能截掉静态段中的换轨声明。旧段未完成的分段帧的后续段报告 `damaged_frame`。在新段首次交付前，分段帧须从第 1 段进入。只有末段时跳过该帧的 PCM，下一份完整快照可重新同步。帧计数和起点连续的增量更新仍可沿用原快照。读取器按[重同步规则](#重同步与-epoch)推进 epoch。
- 两段采样率不同、旧段仍有分片等待排序或文档等待组装、新接收器已经收过分片或已有交付历史时，`resume_recording` 抛出带 `invalid_argument` 诊断的 `AdmReaderError`，保留两个接收器的状态。若录音样本号独立或节目计数从头开始，使用独立的新接收器并调用 `AdmSerialReader::reset()`。

#### 长间隔后的时间戳恢复

若同一 flow 的 S-ADM 帧时钟在丢包期间继续运行，宿主可按帧起点选择时间戳的回绕周期。例如，48 kHz 录音与 16 位 90 kHz 媒体时钟从零开始。首帧时长 20 ms，一秒处收到的时间戳为 24,464。按上一帧 PCM 终点选择最近周期，得到录音样本 13,047。若帧头起点也前进了一秒，以下配置取展开后的 90,000 刻度，对应样本 48,000。

```cpp
auto capture = ooa::AdmSerialReceiver::create_with_clock(
    {.sample_rate = 48'000, .timestamp_bits = 16}, {90'000, 0, 0});
capture->set_frame_clock_tolerance(2);  // 允许相差两个媒体刻度
```

- 同一 flow 的帧计数前进时，取新帧的 `frame_start` 加上上一份已交付文档的 `pcm_start − frame_start`，按对应区间的校准比率换算成预测媒体刻度。接收器在预测值两侧的容差范围内寻找与分片时间戳同余的刻度。容差单位为媒体刻度，包含端点，0 要求精确相等。首帧和切换 flow 后的第一帧沿用默认基准，或使用[录制时的同步标记](#从录制中途接入)。
- 容差须严格小于半个时间戳周期，使范围内至多存在一个解。非法配置抛出带 `invalid_argument` 诊断的 `AdmReaderError`，保留原设置。范围内无解时报告 `dropped` 和 `timestamp`，保留原对齐点。相差整周期的时间戳共享同一传输值。宿主应确认真实误差受此容差约束，或在恢复处提供新的同步标记。分片序号的半周期限制仍然适用。
- 定位后按实际展开的时间戳取样，沿用粗刻度下的连续样本规则。`set_frame_clock_tolerance(std::nullopt)` 恢复默认选择。配置在文档组装完成时生效，保留已交付文档的对齐点。分段帧的首个已交付段确定该帧的周期，后续各段须保持相同时间戳。

#### 从录制中途接入

首次接入或切换 flow 时，若录制日志同时记下某个同步标记在 S-ADM 帧时钟和录音中的位置，可调用 `set_frame_clock_anchor(frame_sample, pcm_sample, max_tick_error)`。前两个参数 $(f_0, s_0)$ 都按 `sample_rate` 计数。`frame_sample` 对应 XML 的绝对 `frameFormat.start` 时基，`pcm_sample` 是同一标记在录音中的样本号。媒体时钟校准沿用接收器创建时的设置。分片到达时刻只用于超时。

例如在 192 kHz 录音中，媒体时间戳 0 对应样本 7，S-ADM 的 10:00:00 对应样本 8。前六小时的媒体时钟比 90 kHz 慢 50 ppm，后六小时快 50 ppm。第一份可用文档从 S-ADM 的 19:00:00 开始。

```cpp
constexpr auto hour = 3600LL * 192'000;
const ooa::AdmSerialClockPoint readings[]{
    {0, 7}, {1'943'902'800, 6 * hour + 7}, {3'888'000'000, 12 * hour + 7}};
auto receiver = ooa::AdmSerialReceiver::create_with_clock_points(
    {.sample_rate = 192'000, .timestamp_bits = 16}, readings);
receiver->set_frame_clock_anchor(10 * hour, 8, 0);
```

设新帧起点为 $f$，接收器用 $s = s_0 + (f - f_0)$ 预测录音位置，按 $s$ 所在的校准区间反算媒体刻度，沿用[长间隔恢复](#长间隔后的时间戳恢复)的容差和回绕规则。例中展开的时间戳为 2,915,951,400。这个刻度同时覆盖样本 6,220,800,007 和 6,220,800,008，后者与同步标记吻合。容差内若实际刻度与预测刻度不同，仍按实际刻度取最近样本。整周期的误差无法从传输值区分，宿主应以录制观测确认时钟关系和容差。

若标记推得的样本与实际刻度吻合，接收器按该样本检查重叠。例如 192 kHz 录音与 90 kHz 媒体时钟同时从零开始，上一帧覆盖 $[0,3840)$。样本 3839、3840、3841 都映射到刻度 1800。显式标记指向 3839 时，接收器报告 `dropped` 和 `overlap`，保留该标记与已交付区间。指向 3840 时两帧相接，指向 3841 时跳过一个样本。只有从上一帧推算的候选位置才可在重叠时退回同一刻度的最近样本。

新对应点在文档组装完成时生效，适用于按传输顺序到来的下一帧。重复或丢弃的文档、已开始交付的分段帧的后续各段都保留该对应点。成功交付新帧的首份文档后，接收器改用实际交付的偏移量，继续沿用 `max_tick_error`。再次设置可替换待用对应点，`set_frame_clock_tolerance(std::nullopt)` 可将其撤销。

#### 文档交付与诊断

返回的 `document` 按传输顺序排列。宿主先 `push()` 该文档，再从媒体录制中自 `pcm_start` 起取 `pcm_count` 个样本交给读取器。分段帧的静态段 `pcm_count` 为 0。`pcm_skip` 是上一帧 PCM 结束到本帧开始之间不属于任何已交付帧的样本数，丢弃即可。`pcm_start − frame_start` 改变时置 `realigned`，表示媒体时钟相对帧时间发生跳变。元数据是否连续仍由读取器按帧计数和起点判断。

| 情况 | 结果 |
| --- | --- |
| 可能包含丢失分片、缺少首片或末片的文档 | `dropped`，`incomplete`。缺口之后、下一个首片之前的分片一并丢弃 |
| 同一文档的分片或同一分段帧的各段时间戳不同，或时间戳超出帧时钟容差 | `dropped`，`timestamp` |
| 同一分段帧的 `start`、`duration`、`numMetadataChunks` 或 `timeReference` 发生变化 | 冲突段报告 `dropped`、`invalid`。起点和时长按样本数比较。接收器保留上一帧已交付 PCM 的终点 |
| 文档超过 `max_axml_bytes`，或帧头无法读取、帧时间不落在采样点上、PCM 区间超出范围 | `dropped`，`oversized` 或 `invalid`，后者用 `message` 给出原因 |
| 用新传输序号重发同一 flow 中已交付的帧、段或更早的文档 | 帧头可读时按帧计数和段号判定 `dropped`、`repeated`，优先于时间戳冲突。保留待判定的序号缺口、当前帧的损坏记录与录音位置 |
| PCM 起点早于上一帧 PCM 的终点 | `dropped`，`overlap` |
| 缺口后从第 2 段或更晚的段继续，或帧头已确认同帧内有段损坏 | 同帧剩余各段 `dropped`，`damaged_frame` |

接收器根据分片序号缺口和媒体时间标记受损分段帧，适用于省略 `countToSameChunk` 的传输。序号缺口后若连续收到已交付文档的重发，缺口归属由重发之后的首份新文档确定。帧头无法读取时保留待判定的缺口。多份身份未知的文档时间戳互相冲突时，同样按缺口处理。同一帧内的段号递增，因此缺口后完整收到第 1 段时，缺口属于先前的帧。帧头已经明确损坏段的 flow 和帧计数时，即使时间戳有误，也会丢弃同帧的后续各段。读取器看到帧计数跳跃，丢弃保留的静态段，直到静态段重新收齐。非分段帧只丢弃不完整的那份文档。随后的 `intermediate` 帧在读取器中进入 `waiting`，下一个 `header`、`full`、`all` 帧或静态段收齐的分段帧末段恢复为 `resynchronised`。

### 未支持

非 PCM 的 `audioTrack`、同一帧中多个 `transportTrackFormat` 且未指定接口、帧头元素上未定义的属性均返回 `unsupported`，带帧内行列位置。局部帧的块所在通道若被起点不同的多个对象使用，`rtime` 无法唯一确定，返回 `unsupported`（timeline）。`profileList` 不参与处理。帧文档与累积 AXML 分别受 `AdmReaderLimits` 的 XML 预算约束，单帧或累积 AXML 超出字节预算时返回 `resource_limit`。

### 验证范围

`ooa.adm_serial` 构造两个单声道对象、6 个 20 ms 帧的流，对象 PCM 在 transport 中交换轨号，块在帧间交替 jump 与渐变。完整帧流、完整帧加 `intermediate` 帧流、带命名空间并经 `coreMetadata` 承载的混合流，以 397 与 1000 样本的不规则分块读出，渲染为 5.1 后与同一内容的整文件 BW64 经 `AdmReader` 渲染的结果逐样本比较（差小于 10⁻⁵）。另外覆盖中途加入时的 `waiting` 与首个完整帧的重同步、丢帧、计数跳跃、新 flow 的 epoch、初始化块、`changedIDs` 的增删与过期、各类非法和未支持帧、调用顺序误用、单帧与累积 AXML 预算、两个 transport 的选择及 `reset()`。测试还核对完整帧撤回预告、40 ms 渐变跨帧、错时共享通道的有效 PCM 平面、四块预算下的历史裁剪与异宽 transport 的选轨。安装消费测试经共享库推入一个等待帧和一个完整帧并渲染立体声输出。

分段帧以同一内容的整帧流和分段流并行推入两个读取器，按 A2.3 的分法把每帧拆为四段（节目、内容与对象；pack 与 stream 格式；track 格式与 UID；通道格式与块），首帧携带全部段，此后每帧轮换一个静态段，逐帧比较状态、epoch、帧头起点与样本数、累积 AXML 及 5.1 PCM 平面，并与整文件参考比较。另覆盖只有两段且静态段只发一次的流、`full` 或 `intermediate` 帧之后接分段帧、中途加入后第三帧收齐静态段的重同步、丢失整帧或只丢末段后由带初始化块的分段帧恢复、加入期间丢失静态段时持续等待、`timeReference="local"` 的分段流，以及在第 4 帧随静态段删除对象 o2 的生效时刻。错误路径覆盖段重复、乱序、末段之后的同帧段、段号越界或为 00、缺少段号、整帧带段号、`numMetadataChunks` 缺失或取 1 或出现在整帧上或在同帧与连续帧间改变、`countToFull`、`countToSameChunk="0"`、同帧段的起点或时间基准不一致、跨段重复 ID、错误的 `chunkAdmElement`、缺少 transport、静态段带局部时间块和静态段超出字节预算，每次失败后下一帧分段末段进入 `waiting`，收齐全部段的帧恢复为 `resynchronised`。安装消费测试在完整帧之后推入两段的分段帧并读出其 PCM。

[直播分段测试](../../tests/adm_serial_live_matrix.py)用两级矩阵链切换三组相位、延迟与增益。宿主在同一线程串行写入、取帧，两种操作分别轮换请求长度。每次取帧均核对请求上限、输出起点、快照归属及帧边界。另一份纯 Python 时域模型按段计算参考，段外按零计，以 float32 舍入后逐点比较，失败时报告首个不同的节目样本。覆盖 330 帧的长流（每帧 31 点，逐帧核对 7,198 点前瞻）、从第 51 帧的节目样本 1,561 加入及 `local` 帧、每四帧一个完整帧的 `intermediate` 更新（与全完整帧流逐位相同）、丢失完整帧、丢失 `intermediate` 帧后等待到下一个完整帧、重复一帧，以及宿主跳过 480 个媒体样本后按连续帧时钟写入的 PCM。

离线接收测试把帧文档按 150 至 400 字节拆片，序号从 65530 起跨过 16 位回绕，媒体时间戳在第 1、2 帧之间跨过 32 位回绕。测试覆盖倒序、重复、缺片、整帧丢失、超时前后及截止时刻的补片、保留数与字节数上限、录制结束、首片标志缺失、媒体时钟跳变 480 个样本、PCM 重叠、时间戳冲突和帧头错误。分段帧另测整段丢失、段重复、静态段首片时间戳错误和段间时间戳不一致。重发测试在已交付段的副本中加入相互冲突的时间戳，分别核对正常帧的完整交付和受损帧的跳过与恢复。换轨测试在两路 PCM 交换物理轨号时丢弃携带新映射的静态段，随后插入两份旧文档。接收器跳过受损的 960 个样本，下一帧从新映射恢复，5.1 输出与整文件参考逐点比较。重排与丢失恢复用例将交付文档推入读取器，核对状态、epoch、取样位置和场景帧，与直接推入同一组文档的场景帧逐样本比较。

[分段帧头冲突测试](../../tests/adm_serial_tests.cpp)用 24 kHz 媒体时钟对齐 48 kHz 录音，覆盖同一刻度内相差一个样本的起点、末段把 20 ms 改为一小时、静态段改变总段数或时间基准。下一帧用十进制和采样计数表示相同的起点与时长，恢复后只跳过受损帧的 960 个样本。对象 PCM 与直接送入有效帧的结果逐点一致，5.1 渲染与整文件对照。

[分段录制测试](../../tests/adm_serial_tests.cpp)在换轨时把媒体时钟从 90 kHz 切换到 96 kHz，复用旧序号并重发旧段。分别核对收到与丢失换轨声明时的 PCM、5.1 渲染和 epoch。另覆盖连续损坏的帧头、切点落在分段帧内部、新录制段首帧仅收到静态段、相隔一秒的 16 位媒体时钟校准和录音重叠一个样本。安装消费测试在新段交付前销毁旧接收器，再核对双段帧的起点、零间隔和轨道 PCM。

计数器边界测试单独检查交付记录，覆盖跨回绕的多处缺口、63 和 64 位序号的顺序与倒序到达、16 位媒体时钟上的一秒帧、64 位媒体时间过零和 PCM 区间越界。

[独立时基测试](../../tests/adm_serial_tests.cpp)把 90 kHz 的分片时间戳映射到 48 kHz 录音，覆盖乱序、分段、跨回绕与跳过 481 个录音样本。所得场景帧与直接读取同一批文档的结果逐样本一致，5.1 渲染输出与整文件参考比较。另以 44.1 kHz、每帧 1024 样本的 100 帧核对分数时基下的连续性，并检查对应点两侧的半样本舍入。24000/1001 帧率的场景在 48、96 和 192 kHz 下交叉验证序号与时间戳回绕、缺片后的分段恢复、首样本脉冲和移动对象的方位端点。[安装消费测试](../../tests/installed_adm/consumer.cpp)经迁移后的共享库将倒序的两片组装为完整帧，再按独立时基接收下一帧的静态段和末段，核对 PCM 和渲染结果。

双锚点测试用两秒的观测值分别校准慢、快 50 ppm 的两路媒体时钟，在首个对应点六小时后加入同一节目。录音起点分别为样本 −117 和 207，第二路在第 9 帧之前另有 40 ms 空隙。44.1 和 192 kHz 两组测试跨过序号与时间戳回绕，核对丢帧后的重同步、录音位置和 `read_multi` 输出的逐路 PCM。另覆盖接近整个 `int64_t` 范围的观测间隔、半样本边界与安装后的跨小时换算。

分段校准测试在模拟录制的第 0、6、12、18 小时设置观测点，三段频差依次为 −50、+50、−50 ppm。用覆盖 24 小时的 6 个帧头核对 16 位时间戳的多次回绕、分段边界和末段外推。实际 PCM 读取采用 24000/1001 帧率、48、96 和 192 kHz 的短序列，核对丢片后完整分段帧的恢复、双轨逐样本值和对象方位。

[异步采集测试](../../tests/adm_serial_tests.cpp)让两套计数器分别在 45 ms 和 57 ms 改变速率，首个时间戳落在 $1/3$ ms。用分段帧在丢帧后恢复，核对录音中的三样本间隔、双轨 PCM 和恢复后的 5.1 输出。[安装消费测试](../../tests/installed_adm/consumer.cpp)用错时读数定位第二轨上的脉冲。

[长间隔恢复测试](../../tests/adm_serial_tests.cpp)用两份稀疏合成录音保留起始 20 ms 和第九小时起的三帧。32 位媒体时钟使用已展开的观测点，16 位媒体时钟按小时记录原始计数器和录音位置。第六小时两路频差反向变化，第二路在恢复前多出 40 ms。恢复帧的首段换用同一 UUID 的混合大小写写法。在 44.1 和 192 kHz 下以倒序分片恢复局部时间的分段快照，按 137 点和整帧交付，核对重置前后的节目样本、epoch、接口、UID 和两路 PCM。另覆盖半周期歧义、超出容差后重试、切换 flow 及分段期间更改配置。

[SXML 文件测试](../../tests/adm_sxml_file.py)分别更改首个完整帧或静态段的 UUID 大小写，核对后续场景与 PCM，再改动 UUID 的一个十六进制数位，核对换流诊断。

中途接入测试从第九小时开始，在 192 kHz 下以首样本脉冲和逐样本递增的双轨 PCM 核对粗刻度定位、倒序分片、缺帧后的重同步和轨道绑定。另测分段帧末段到达前设置下一 flow 的对应点、撤销待用对应点和有符号样本下界。[安装消费测试](../../tests/installed_adm/consumer.cpp)分别用已展开观测点和原始 16 位读数从首帧及一分钟处接入，比较同一帧的展开时间戳和录音位置，并核对重置后的节目时钟、epoch 和第二轨首样本脉冲。

局部时间以同一场景的 `total` 流和 `local` 流并行推入两个读取器，以 397 与 1000 样本分块读出，逐帧比较状态、epoch、帧头起点与样本数、累积 AXML（不含 `lstart`、`lduration`）、epoch 变化时的渲染器重置及 5.1 PCM 平面。`lstart` 轮换三种写法并含负值，`lduration` 交替使用两种写法。覆盖首帧起点为 10:00:00 的完整帧流、完整帧加 `intermediate` 帧、空帧与提前声明、负 `lstart` 重复前一块、中途从 `intermediate` 加入后由完整帧重同步、丢帧后的重同步、`coreMetadata` 承载的初始化块，以及对象 `start` 为 40 ms 时跨帧渐变的方位角与写回的 `rtime`（核对未重复减去偏移）。另覆盖新 flow 改为 `total`、`reset()` 后改回 `local`、同一 flow 内改变 `timeReference`、非法取值、两类属性混用、错误的时间格式、初始化块的 `lduration`、早于对象起点的块及起点不同的共享通道，每次失败后由完整帧恢复。

`countToSameChunk` 的回归在 6 帧中模拟第 3 帧缺少预告的静态段、第 4 帧补齐该段、第 5 帧恢复轨道映射。5.1 输出与第 3、4 帧静音的整文件参考逐样本比较。双接口用例在缺段帧的末段更新右侧接口轨号，下一帧补齐静态段后，按新轨号核对 48 个样本。SXML 文件另核对预告段按时到达与缺失时的打开结果。

读取器在工作线程解析并绑定元数据。继承前驱或裁剪历史改变文档时，读取器会再次解析并绑定最终快照。每帧耗时取决于对象数量、共享通道和更新方式，宿主应在目标硬件上测量。

## 资源与验证边界

所有解析、编译、读取和当前 renderer 都在工作线程运行。限制按真实成本分别计量：XML 字节/节点/展开名称、图深度和路径、绑定搜索、共享块、端点预检、每帧可变元数据和 PCM 请求负载。默认 PCM 请求预算为 1 MiB，当前计划的可变元数据预算为 8 MiB；这些计数独立于分配器开销和进程 RSS。创建 `SceneFrame` 时，输入计划与返回帧可能同时持有一份元数据。

自动验证使用原创多轨信号、真实 BW64 区块和独立参考。测试分别核对源 PCM、身份、精确时间和目标输出，并覆盖分块、seek、失败恢复及持有对象的寿命。参考分为完整 Python EAR 文件渲染、自定义顶侧布局的 polar 组件和闭式数值向量；各自的证明范围独立记录。具体平台、次数和差值见[验证记录](../VALIDATION.md)。

其他 S-ADM 运输方式及更广制作 profile 均按后续范围推进。ADM 点对象与 DirectSpeakers 使用通用直接声渲染的 2、6、8、10、12、14、16 路目标。7.1.4 及扩展布局的几何、标签与参考对照见[渲染合同](../rendering.md#714-及其扩展布局)。同时构建 liboar 时，同样的帧可渲染为[双耳输出](../rendering.md#双耳输出)。
