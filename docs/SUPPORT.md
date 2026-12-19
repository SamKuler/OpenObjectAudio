# OpenObjectAudio 支持范围

库版本 0.2.0，C ABI 1.48，开发预览。范围按输入解码、对象绑定、渲染算法与构建能力分别说明；首个稳定版依照[路线图 M6](ROADMAP.md)验收，候选范围与逐项证据见[首个稳定 profile](PROFILE.md)。

## 载体与节目

| 层次 | 当前范围 | 准入边界 |
| --- | --- | --- |
| 载体解析 | AC-3/E-AC-3 连续与分块输入、两种字节序、完整 AU 分组 | 帧头成功仅确认前缀；所选节目的完整音频语法和 CRC 由解码后端检查 |
| 基础音频解码 | 独立节目 ID 0…7，所选节目可含 dependent ID 0…7，最多 16 个具名基础 PCM 声道；AC-3 core 配对、声道 add/replace 和 channel map | 所选节目缺席、dependent 之间位置相争、多 dependent 的双单声道、最终超过 16 个位置或 converted-from-AC-3 类型时返回不支持；历史低采样率的识别与后端解码能力分别报告 |
| JOC 重构 | 配置 0/1/2 未移相路径；配置 3/4 的具名 48 kHz 相位模型；每组 1536 样本、最多 16 条重构行 | 移相路径的其他采样率、缺少矩阵行或基础声道身份不匹配各有诊断 |
| 对象属性 | OAMD v0；床、ISF 与动态对象槽位，位置、增益、尺寸、区域、屏幕、snap、divergence、trim 及来源 | 未知必需属性、保留语义与前驱歧义按实际消费阶段诊断 |
| 原生绑定 | 同一来源与容器内的唯一 JOC/OAMD 配对；默认数据集、信号身份、精确样本时间、唯一 LFE 旁路 | 基础声道含 LFE2 时，重构输入检查返回 `OOA_UNSUPPORTED`。基础布局合格且槽位顺序明确时，OAMD 声明 LFE2 或多个 LFE 在绑定阶段返回 `OOA_BINDING_UNRESOLVED`。详见[排除项与诊断](PROFILE.md#排除项与诊断) |
| [TrueHD 兼容呈现](formats/truehd.md) | 构建目录的 `ooa_truehd_decode` 从 major sync 读取连续 FBA，采样率为 44.1、48、88.2、96、176.4 或 192 kHz。0x31EA 和 0x31EB 支持单声道、立体声、5.1(side)、7.1、顶前或顶侧 5.1.2 的限定组合。按呈现掩码选择参与解码的物理子流，输出交织 s24le | 已核对自写三子流、组合编码和 DEE 5.2.1、6.5.4 合成场景。四子流文件须显式选择呈现。C ABI 1.7 用 `OOA_TRUEHD_NATIVE_RATES` 启用扩展采样率。支持 −8 到 +7 的输出移位，显式 FIR 初态仍待支持 |
| [TrueHD 第四呈现](formats/truehd.md) | 实验性 `--presentation 3` 在 48 kHz 下还原 0x31EC 源信号，最多 16 列，支持四种子流组合、稀疏矩阵、限定插值与列重排 | 支持 AU 内第二块更新、基准与增量独立继承、矩阵噪声及净精度至 18 位的插值。两份 DEE 合成场景及两首发行曲的三条音轨已与独立解码器核对完整源列 PCM |
| [TrueHD 声明与时间](formats/truehd.md) | `--embedded-oamd` 读取标记的 Evolution v0 载荷，按床、ISF 和动态对象核对列身份。显式偏移和唯一默认对象元素可得到更新起点、渐变终点及活动列。保留独立外部载荷对照 | 单一稳定节目，每 AU 最多一个 OAMD。保护字段未经认证。默认渲染要求显式偏移，可对已知编码器选择缺省取零。分组与重复载荷的完整语义仍待验证 |
| [TrueHD 对象渲染](formats/truehd.md#第四呈现渲染) | C ABI 1.7、实验性 C++ 工作线程与文件工具，48 kHz、单一默认对象元素。八种扬声器布局，支持床、动态对象、独立低频列、ISF、跨 AU 渐变、流尾裁剪和状态复制。离线工具可经 7.1.4 输出双耳 PCM | 需 libear，ISF 另需固定表，双耳选项需 OAR 和 IAMF 后端。9.1.6 的 ISF 限显式 ID 4 近似。两份 DEE 合成场景按缺省外偏取零核对声像与脉冲。显式外层持续时间与商业渲染参考待补充 |
| [TrueHD 文件](formats/truehd.md#文件工具与容器) | `ooa` 和独立工具可读取裸流、MKV 的 A_TRUEHD、MP4 的 mlpa 和本地多轨连续分片。支持选轨、lacing、CodecDelay、DiscardPadding、MKV 显式分段、MP4 顺序多段编辑、交错 trun 和可选 sidx、mfra | 容器需要带文件 I/O 的 FFmpeg。选中轨的导航索引须与相应片段一致。空编辑、重复和逆序区间、跨包拆分 AU 和在线分片超出范围 |
| [TrueHD 随机读取](formats/truehd.md#乱序读取) | C++20 宿主可在顺序输出时保存有上限的快照，回读已解出的 PCM。构建工具 `ooa_truehd_seek` 可对裸流、MKV 与 MP4 批量截取 | 单一配置的源列、扬声器或固定头位双耳。容器字节需能从文件直接寻址。C 宿主通过 `OOA_TRUEHD_CLONEABLE` 启用双耳快照 |
| 文件工具 | AC-3/E-AC-3 裸流及已启用的 MOV/MP4、Matroska、WAVE 解复用；`tracks` 列出容器流，`programmes` 列出所选音轨首个完整 AU 中的独立节目及其 dependent 数，`--stream` 选择实际索引，`--programme 0…7` 选择轨内节目 | 文件 CLI 依赖带文件 I/O 的构建；单候选自动选择，多候选需显式选择。Matroska 支持三种 lacing 的块级首尾裁剪及 CodecDelay 交集，见[验证记录](VALIDATION.md#matroska-block-级裁剪)。编码类型与完整对象渲染资格分别检查 |

完整 AU 的帧边界与分组结构统一验证。未选节目跳过音频解码和元数据处理，其合法 dependent 数量与编码配置变化保持在所选解码状态之外。节目选择入口和时间语义见[宿主接口](HOST_API.md#状态推进)。多 dependent 的基础 PCM 支持适用于一般元素流；CMAF 对象 profile 保持其 I0 与可选 D0 的载体约束，JOC 及原生渲染仍按各自的输入条件验收。

分帧、基础 PCM、对象重构、场景绑定和目标渲染分别构成成功条件。完整场景输出含真实信号与元数据；目标布局的呈现还需满足所选 renderer 的工具合同。

对应实现与行为验证：[载体](formats/eac3-joc.md)、[绑定](formats/joc-scene-binding.md)、[子流测试](../tests/ffmpeg_dependent_tests.cpp)、[解码会话测试](../tests/decoder_session_tests.cpp)、[JOC 信号测试](../tests/joc_signal_decoder_tests.cpp)。

## 独立码流模块

`OOA_BUILD_STREAMS` 默认启用。`libooa` 通过 [DTS C 接口](HOST_API.md#dts-的-c-接口)分别报告通用 DCA 解码、固定高度、UHD 点对象与原生 Core。应用也可单独使用 `ooa_streams` 和传输库。

| 输入 | 可用接口与证据 | 边界 |
| --- | --- | --- |
| [DTS Core 与 DTS-HD](formats/dts.md) | 分帧、ExSS、XLL 导航。固定 FFmpeg 9.0.2 前缀启用 DCA 后，验证 Core、ES、96/24、HRA、MA、Express 的声道 PCM。文件配置可选取 MKV、MP4、MOV 编码流，支持[逐 AU 预卷](formats/dts.md#声道流预卷) | 有损分支与独立 WAV 的 LFE 和环绕差异见格式说明。IMAX 待独立验证。编码流模式保留所有编码样本 |
| [DTS 原生 Core](formats/dts.md#原生-core-与-xll-残差) | ABI 1.17、Python、`ooa_streams decode dts-core`。可单独构建，支持常规帧、32 子带合成、LFE 64/128 倍插值。32、44.1、48 kHz 全频样本与定点参考对照 | 通过 ABI 1.18 单独查询 ADPCM 和高频 VQ。`dts-core` 保留兼容布局与采样率。ABI 1.41 支持[双单声道和终止帧](formats/dts.md#双单声道和终止帧)，[文件工具](formats/dts.md#core-文件选轨和跳转)支持裸流、MKV 和普通或分片 MP4 的选轨与区间导出，变长终止帧已验证裸流与 MKV |
| [ExSS 0 节目选择](formats/dts.md#exss-0-节目选择) | ABI 1.42、Python、两套 CLI。按节目选择独立的 Core、HD、XLL 或 Express 资产。支持资产换序、逐节目试解、预卷和跳转 | 节目编号 0 至 7。单资产呈现沿用各自的解码器。混音节目另选下列入口 |
| [ExSS 0 多资产混音](formats/dts.md#exss-0-多资产混音) | ABI 1.43、Python、`dts-mix` 和 `--dts-native-mix`。前置或内嵌 Core、HRA、MA 主床、独立 XLL、Express。按声道或矩阵混音，支持跨帧增益、预卷和快照。ABI 1.44 增加[混音前压缩](formats/dts.md#混音前动态范围压缩)和系数来源掩码，ABI 1.45 支持[逐资产 XLL 缓冲、兼容播放与切流](formats/dts.md#混音中的-xll-延迟) | 同一输出采样率和时长，布局匹配主声道床。Core 与完整床的时钟或布局冲突时需预卷。ABI 1.48 支持[多子流节目](formats/dts.md#跨子流节目)和不同压缩曲线。限四个连续子流、八份资产描述符、相同参考时钟和时长。异频资产与外部混音待支持 |
| [ExSS 内嵌 Core](formats/dts.md#exss-内嵌-core) | 原生解码覆盖构造 19 的 Core、20 的 XXCH 和 21 的 XLL，含 Core 残差、固定高度与对象。支持裸流、MKV、普通和分片 MP4 的选轨、编辑与跳转 | ABI 1.46 可对单个活动资产的[兼容 Core 分片](formats/dts.md#内嵌-core-分片)按 1、2、4、8 个 AU 重组，支持双单声道。ABI 1.47 对齐 XXCH、XLL 残差和多资产 PCM 混音。XXCH 按完整 Core 子帧分区，混音各路须在 8 个 AU 内到达共同边界。ABI 1.48 支持分片的 7.1.4 和 HD 对象，每 512 样本保留一次位置。组内声道及对象身份须一致。分片商业发行流待验证 |
| [DTS-ES 和 96/24](formats/dts.md#原生-core-与-xll-残差) | ABI 1.19，`dts-es` 解出 XCh 后中置，`dts-96-24` 解出内嵌 X96 或外置 X96 配合 XCh 的 88.2 或 96 kHz PCM | XCh 要求 AMODE 9。X96 要求 44.1 或 48 kHz Core、D.9 和 VQ。零分配子带采用可复现的均匀噪声。128 倍低频插值已对照浮点参考 |
| [原生 DTS Express](formats/dts.md#原生-dts-express) | ABI 1.21、Python、`ooa_streams decode dts-express` 与 `ooa render --dts-native-express`。LBR v8，8 至 48 kHz，含 5.1、带宽缩减、嵌入立体声的成组残差还原、预卷与快照。ABI 1.24、Python 和两种 CLI 均可[选择独立节目](formats/dts.md#express-节目选择)。ABI 1.40 可直接解码所选资产的[内嵌立体声](formats/dts.md#express-内嵌立体声)。支持裸流、MKV、普通和分片 MP4 的多采样率节目及区间导出 | 需第 9 章标准表。1/8 带宽含 TS1/TS2，Grid2 限中性值，44.1/48 kHz 独立立体声对支持可唯一解析的空间增益。每个所选节目限一个独立 LBR 资产。ECS 和延长帧已验证自写向量。多声道下混系数和跨组空间参数待支持。多路 LBR 可选择 ExSS 混音。发行流仍需非静音对照 |
| [原生 DTS-HD HRA](formats/dts.md#原生-dts-hd-hra) | ABI 1.20、Python、`ooa_streams decode dts-hra` 和 `ooa render --dts-native-hra`。44.1 或 48 kHz Core 配 XBR、内嵌或外置 XXCH、X96。覆盖 5.1、6.1、7.0、7.1，后环绕可合组或分组。支持 44.1/48/88.2/96 kHz 扬声器和 48 kHz 双耳区间导出 | 独立 HRA 选择单个资产，多资产节目使用混音入口。XXCH 限侧环绕加后环绕。[联合编码](formats/dts.md#后环绕联合编码)可显式对照组内和 DCA 编号。低带第二组跨组引用、XBR 与 X96 同时使用待验证。有损低频与独立 WAV 存在差异 |
| [原生 XLL 残差与 HD 对象](formats/dts.md#原生-core-与-xll-残差) | `dts-xll-core` 和 [`--dts-native-xll-core`](formats/dts.md#带-core-的无损声道床与固定高度) 解出含全频 Core 差值的主床，支持 MKV、普通和分片 MP4 选轨与区间导出。C 和 Python 还可选择 HD 对象，完整 CLI 用 `--dts-native-objects`。支持[跨包缓冲与同速 Core 过渡](formats/dts.md#xll-跨包缓冲)、[首个无损帧起播](formats/dts.md#从首个无损帧起播)和预卷后的区间读取 | 单、双频带直接映射的 XLL 主床支持跨 AU 的 Core 参考。低带可用同速或 48 → 96 kHz Core 参考。32 → 64 和 44.1 → 88.2 kHz 的倍频参考为实验性扩展，已核对分步重构。测量表支持 64 倍 LFE 残差。128 倍 LFE 须独立编码。对象沿用 HD Objects v1 的折叠规则与证据范围 |
| [DTS-HD 原生 XLL 主床](formats/dts.md#原生-xll-主声道床) | ABI 1.25、Python、`ooa_streams decode dts-xll` 与 `ooa render --dts-native-xll`。无 Core 时支持跨包重组、等待静音、切流淡入及检查点。裸流、MKV 和普通或分片 MP4。单、双频带至 192 kHz，至多四个主集合和两个补充集合，共至多八路。[16 个声道组与 25 个位置](formats/dts.md#声道组与位置)支持前高 5.1.2 等直接映射。主集合中任一组可携带覆盖全部主声道的降维矩阵 | 限独立编码及直接映射。ABI 1.48 支持[替换声道集](formats/dts.md#xll-替换声道集)，限同速、同角色且无下混矩阵。[混合精度与并行逆下混](formats/dts.md#分层与并行逆下混)已用合成信号验证。交付等待静音需要明确的 ExSS 声道掩码。双耳限 48 kHz。带 Core 差值时用 `dts-xll-core` |
| [DTS:X 固定高度](formats/dts.md#固定-714-的数值规则) | DCA 自动呈现、原生 `dts-fixed-heights` 或 [`--dts-native-fixed-heights`](formats/dts.md#带-core-的无损声道床与固定高度)。支持扬声器与双耳区间导出。特定 48 kHz、24 位、每 AU 512 样本的 7.1.4 呈现。独立解码四路高度、移除兼容床中的折叠信号。原生固定高度要求每个正式输出 AU 都有四路高度。起始等待可[预卷](formats/dts.md#从首个无损帧起播)。兼容床呈现可单独交付 7.1 | 合成母带逐样本对照。DCA 冷启动残差需要预卷。通用对象定位、动态轨迹与商业发行覆盖待验 |
| [DTS-HD Objects v1](formats/dts.md#dts-hd-objects-v1) | 在双层 Mode 1 基础上增加单层 D0 的 5.1 床加一点，以及 D1 Mode 0 的 7.1.4 床加两点。逐帧报告折叠方式 | 单层 D0 使用显式行。D1 Mode 0 按位置估算，连续帧与预卷传递增益。商业发行流及极区动态轨迹待验 |
| [DTS-HD 扩展源](formats/dts.md#lcr-分量与五点混合场景) | 7.1.4 床加 D0 的 C、L、R 三条分量或 D4 的五个点。区分声明数和波形数，报告位置估算项 | 自写码流和独立解码器对照。D4 按索引保留位置目标。真实发行流的混合模式与连续运动仍待核对 |
| [DTS-HD Mode 1 v1](formats/dts.md#dts-hd-mode-1-v1) | 显式选择的双组扩展。48 kHz、512 样本，7.1.4 床加 1、2 或 4 个点对象。各波形层独立支持[低位拆分与 CRC](formats/dts.md#xll-采样精度)。支持 C、Python 与完整 CLI | 合成信号对照和母带往返。帧内保持与舍入采用 OOA 实验规则。其他私有变体、商业轨及渲染一致性待验 |
| [声道床适配](rendering.md#声道床适配) | ABI 1.22 的场景扬声器渲染、Python 和 DTS-HD 对象 CLI。保留同名声道，按方向分配缺失声道，支持 2 至 16 路的九种目标和区间导出 | 需 libear 和受支持的几何。立体声省略 LFE。默认严格匹配。对象渲染、双耳和原生 OAMD 维持各自规则 |
| [DTS-HD 对象随机访问](formats/dts.md#dts-hd-选轨和区间导出) | DCA 和原生 HD 对象呈现均支持裸流、MKV、MOV 和普通或分片 MP4，C++20 索引、扬声器与固定头位双耳区间导出 | 48 kHz、完整 AU、连续时钟。ABI 1.18 原生读取器可从快照恢复。DCA 与旧库可能从流首预卷。MKV 直接跳转要求包数据可按文件偏移复读 |
| [DTS-UHD XLL 声道床](formats/dts-uhd-objects.md#声道床与波形顺序) | 类型 0 绑定原始波形和带增益的具名声道。单声道可自动绑定，多声道须显式选择掩码顺序。已核对 1.0、2.0、5.1、7.1 与混合场景 | 输入顺序须由编码侧确认。支持下层前方和后中置高度。源布局中同名的两层高度对及厂商互通待验证 |
| [DTS-UHD 渲染例外矩阵](formats/dts-uhd-objects.md#渲染例外矩阵) | 类型 0、4、6、7 支持继承、精确和超集匹配及逐样本平滑。声道床可共享系数，点声源可在位置与矩阵间切换。支持扬声器与双耳虚拟总线 | 限明确平滑码和具名全频输出。缺省系数及厂商输出待验证 |
| [DTS-UHD 呈现响度与动态范围参数](formats/dts-uhd-objects.md#呈现响度与动态范围参数) | XLL 可按呈现分包、继承和更新。ACE 支持[内联参数](formats/dts-uhd.md#内联响度与动态范围参数)及预读时序。ABI 1.37、检查工具和 Python 交付测量、显式曲线及平滑参数 | 参数读取保留原始 PCM |
| [DTS-UHD 播放电平](formats/dts-uhd-objects.md#播放电平) | ABI 1.38 和 Python 支持 XLL 完整呈现、已绑定的 ACE 全混音。CLI 支持 XLL。可选目标响度及显式曲线 15，逐帧报告增益。支持扬声器与双耳 | 默认关闭。预设与缺省曲线旁路。厂商参考 PCM 待验证 |
| [DTS-UHD 对象响度与交互控制](formats/dts-uhd-objects.md#对象响度与交互控制) | 类型 0、4、6、7 可读取响度、匹配标志和调节范围。按对象调整电平，类型 6、7 可旋转点群。C、C++、CLI 与 Python 均支持 | 读取器创建时设定。响度匹配由宿主处理。点群旋转按 OOA 规则，厂商参考 PCM 待验证 |
| [DTS-UHD 增强点对象](formats/dts-uhd-objects.md#增强点对象控制) | 类型 6、7 支持吸附、20 位排除掩码、宽高与弧形扩散，排除同时作用于矩阵路由。扬声器与双耳虚拟总线采用 [OOA 空间控制规则](rendering.md#物理点空间控制) | [画面联动与径向扩散](formats/dts-uhd-objects.md#画面联动与径向扩散)已按 OOA 规则验证，厂商参考输出待核对 |
| [DTS-UHD XLL 点对象](formats/dts-uhd-objects.md) | 独立于 FFmpeg。32、44.1、48、64、88.2、96、128、176.4、192 kHz，单流 [1–32 个呈现及依赖选择](formats/dts-uhd-objects.md#选择节目)，[单频带和双频带 XLL](formats/dts-uhd-objects.md#双频带波形重构)（16–24 个有效位），描述符 17 的直接声、类型 6 点声源、[类型 7 的索引判定和点停用与恢复](formats/dts-uhd-objects.md#单声道多点对象)和[嵌套对象组](formats/dts-uhd-objects.md#对象组)。[按 ID 选择](formats/dts-uhd-objects.md#选择对象和组)支持 1–32 项，活动对象可共用波形。逻辑块与波形绑定、跨帧继承、位置与增益更新、扬声器输出或 48 kHz 双耳输出 | 支持[同一 AP 分块](formats/dts-uhd-objects.md#同一呈现的多个元数据块)和预测帧首次选中对象。组引用限同块，重复的增益表须一致。保留单位方向与归一化距离，支持 32 个显式平滑码。ABI 1.26 支持按完整元数据块判断位宽，双解时可显式指定。支持[录音棚参考信息](formats/dts-uhd-objects.md#录音棚参考信息)。[中途新增点](formats/dts-uhd-objects.md#新点的首次登记)需显式指定参数读法，默认严格拒绝。反射声待验证。[显式呈现增益](formats/dts-uhd-objects.md#呈现增益)支持按布局应用，默认严格模式拒绝有表输入。缺省增益推导待验证。限自写码流验证。商业编码器互通、完整 Profile 3、DTS-HD 私有动态对象仍待验证 |
| [DTS-UHD XLL 声场](formats/dts-uhd-objects.md#ambisonics-声场) | 通用混合呈现的类型 4，适配器 0 至 6。ACN/SN3D 分量支持跨帧对象增益和与点对象共享 XLL 波形。用通用 HOA 渲染器输出扬声器或双耳 PCM | B 格式 W 增益采用 TS 103 491 表 5-1，与常规 √2 约定有差异。厂商互通待验证 |
| [DTS-UHD MP4](formats/dts-uhd-objects.md#mp4-和分片-mp4) | 完整 CLI 读取普通或分片 MP4 的多呈现 `dtsy` 声道床、声场、点对象和混合轨，支持 44.1、48、88.2、96、176.4、192 kHz、交织选轨和多段编辑 | 自包含文件、连续媒体时钟、单一配置。`dtsx` 仅报告配置。C 读取器接收解封装后的访问单元 |
| [DTS-UHD XLL 峰值码率缓冲](formats/dts-uhd-objects.md#峰值码率缓冲) | ABI 1.39、Python 和文件工具支持首标记定位、延迟静音、跨包重组、状态复制和按物理 AU 计时。C 和 Python 读取器支持[逐包预卷](HOST_API.md#dts-uhd-对象预卷) | 128 KiB，单流通用混合。48 和 192 kHz 自写信号验证，厂商码流待验 |
| [DTS-UHD 随机访问](formats/dts-uhd-objects.md#按区间导出) | ABI 1.10 工作线程副本、C++20 宿主索引和 CLI 范围导出。裸流、普通和分片 MP4，与顺序输出逐样本对照 | 已建索引的 XLL 声道床、点对象与声场，双耳限 48 kHz 固定头位。动态头姿待验证。原生 Core/HD 快照见上行 |
| [DTS-UHD 声道混合](formats/dts-uhd.md) | 默认检查 FTOC。可选 ABI 1.23、Python 和 `ooa_streams` 实验性 ACE 解码，单流集、44.1/48 kHz、自写 1/2/6/8/10 路波形和 234 AU 外部测试 | 宿主接收裸流或完整 AU，码流工具也支持 48 kHz 普通及分片 MP4。默认保留编码顺序。声道绑定完整时可渲染。掩蔽估算和多对立体声的自动绑定待独立参考 |
| [AC-4](formats/ac4.md)、[MPEG-H](formats/mpegh.md) | 分别检查公共 TOC 前缀、MHAS 包头与载荷边界 | 音频解码与对象重构待实现 |
| [IEC 61937](TRANSPORT_API.md) | 独立 C ABI 1.4，AC-3、E-AC-3/JOC、[DTS 兼容 Core](TRANSPORT_API.md#提取兼容-core)、[DTS-HD 八通道与双通道](TRANSPORT_API.md#dts-hd-type-iv)、TrueHD MAT 封装、排空、按帧交付与离线检查 | 原始编码内容随载波保留。独立 XLL/LBR 及 [DTS-UHD 多突发](TRANSPORT_API.md#dts-uhd-多突发)限实验性封装。实时 MAT 2.0 编码待实现，HDMI 直通待实测 |
| macOS HDMI / DisplayPort | [`ooa_hdmi --check`](formats/hdmi.md) 核对载波、物理和虚拟格式，区分当前及可用路线 | 候选描述符用于诊断，接收端解码另验 |
| Windows WASAPI | [跨平台生成 IEC 描述符](formats/hdmi.md)，Windows 端查询独占格式支持 | 已验证描述符字节与 Windows x64 交叉链接。实际驱动、时钟和接收端待验 |

## IAMF 与 OAR

IAMF v2.0.0 与 OAR v1.0.0 已完成[格式范围与依赖评估](formats/iamf-oar.md)：渲染前元素信号取自 libiamf 2.0.1 的 presentation 接点，liboar（`a7a5cc8`，含双耳渲染器）与解码 LPCM、Opus（固定的 libopus 1.5.2）、FLAC（固定的 libFLAC 1.5.0）和 AAC-LC（SDK 固定的 FFmpeg 9.0.2 中 FFmpeg 自己的 AAC 解码器，不用 fdk-aac）的 libiamf 有离线固定配方，可由 `tools/build_sdk.py` 构建。实验性 C++ 组件 `ooa_iamf_adapter` 读取原始 IAMF OBU 序列与 MP4 中 IAMF 轨（普通与分片，`stsz` 或 `stz2` 样本大小，多个样本项时每段样本在其样本项的描述符之后读取，`read_iamf_mp4`）里的 LPCM（16、32、44.1、48、96 kHz）、Opus、FLAC（8–192 kHz 的常用采样率）与含 FFmpeg 的配置中的 AAC-LC（7.35–96 kHz），时间与参数按元素采样率计（[采样率](formats/iamf-oar.md#采样率)）：FLAC 无损，解码逐样本等于源信号（[FLAC](formats/iamf-oar.md#flac)）；Opus 的 pre-skip 与末尾裁剪逐样本等于 libopus 解码同一数据后去掉相同样本，按 `audio_roll_distance` 预滚动的随机 seek 等于 libopus 从同一帧开始解码，与 FFmpeg 自身的 Opus 解码器对照通过 Opus 一致性测试的 `opus_compare` 判据（[Opus](formats/iamf-oar.md#opus)）；AAC-LC 的编码器延迟由起始裁剪去掉，输出与源信号在零偏移处对齐，未使用 PNS 时预滚动一帧的 seek 自目标帧起与从头解码相同（[AAC](formats/iamf-oar.md#aac)）；交付所选 mix presentation 各元素的渲染前 PCM、元素与信号身份、按子块精确时间的位置与增益参数，并把对象（极坐标与笛卡尔，含大圆弧运动、贝塞尔路径与 dB 增益曲线）与布局代码 0–8 的单层声道元素（mono 至 7.1.4、3.1.2 的具名声道床，含增益）及扩展布局中的 9.1.6 单层元素（扩展码 8，16 路具名床，其他扩展码只交付 PCM，见[扩展扬声器布局](formats/iamf-oar.md#扩展扬声器布局)）绑定为场景帧，见[适配器](formats/iamf-oar.md#适配器)。实验性 `ooa_oar_renderer` 把这些帧经 liboar 渲染到 stereo、5.1、7.1、5.1.4、7.1.4、9.1.6（2、6、8、10、12、16 路）与双耳，声明延迟与尾部；增益与笛卡尔位置的贝塞尔动画按 IAMF 7.5.3 节求值，跨帧子块在帧内裁切后保持同一曲线；扬声器目标逐样本更新位置，双耳目标只接受 48 kHz、32–16384 样本的块，且每块更新一次位置，见 [OAR 渲染器](formats/iamf-oar.md#oar-渲染器)。可伸缩多层声道元素按回放布局交付所选的层，不设时交付最高层，demixing、output gain 与 recon gain 按规范应用（[可伸缩声道元素](formats/iamf-oar.md#可伸缩声道元素)）。两者打包为可迁移的 `OpenObjectAudioIamf` C++ SDK。完整配置的 CLI 读取原始 IAMF 文件与 MP4 中的 IAMF 轨：列出 mix presentation、元素与编码，按 `--presentation ID` 选择并渲染到上述扬声器布局或双耳，见[宿主接口](HOST_API.md#iamf-原始文件)。libiamf 一致性素材 `test_000409`、`test_000818` 经安装后的 CLI 渲染，与 iamf-tools 的参考渲染相差不超过两个 16 位量化步长；六份 Opus 素材与九项 AAC-LC 渲染（含普通与分片 MP4、可伸缩 5.1 与 Ambisonics 元素）按 libiamf 对有损编码的判据（平均声道 PSNR 高于 30 dB）通过。场景元素绑定为场景模型的 HOA 元素（各路的阶、度与 SN3D 归一化），通用场景渲染器按 BS.2127 的 AllRAD 设计把 HOA 解码到扬声器（求积点由代码计算，与 Python EAR 自带设计相差不超过 3.5×10⁻⁴，见[渲染](rendering.md#hoa)）；其他容器（Matroska 等）尚未提供。C ABI 1.3 的可选 IAMF/OAR 接口接收原始描述符与时间单元，通过同一 `libooa` 导出原生元素、参数、渲染结果与双耳尾部。C ABI 1.5 另提供解码前的描述符目录（编码、元素、sub-mix、布局、标签与各 presentation 能否解码）和 MP4 中 IAMF 轨的样本表、描述符与预滚动定位，宿主据此把样本送入同一读取器，普通与分片 MP4 均适用。详见[宿主调用约定](HOST_API.md#iamfoar-的-c-接口)。

## ADM/BW64 与通用场景

`adm_direct_polar_v1` 提供 BW64/RF64/RIFF 的 8/16/24/32 位整数 PCM（有效位可少于字宽）与 32/64 位 IEEE float PCM、AXML/CHNA、programme 选择、实际轨道关联、唯一 pack 分配、分数时间线及随机 seek。输出为带来源谱系的拥有型场景帧，支持任意距离的 polar 对象与 Cartesian 对象（按 BS.2127 §10 转换），二者可带 width/height/depth 尺寸，距离按 BS.2127 修正扩展而不改变增益，polar 对象支持 channelLock、objectDivergence、zoneExclusion、screenRef 与 screenEdgeLock（实际屏幕由渲染器配置），diffuse 由开启去相关的渲染器处理，以及 polar 或 Cartesian ADM DirectSpeakers（增益块内固定，或按 BS.2076-3 的 jumpPosition 渐变）。完整字段、版本、增益和错误边界见 [ADM/BW64 合同](formats/adm-bw64.md)。

C ABI 1.4 通过 `OOA_CAP_ADM_READ` 提供可选读取器。C11 宿主使用同步 `read_at` 输入，取得独立持有的帧与元数据，检查原始 AXML、节目、源身份和分数时序。渲染使用单独查询的 `OOA_CAP_SCENE_RENDER` 能力。见[宿主调用约定](HOST_API.md#admbw64-的-c-接口)和[独立 C 工程](../tests/installed_adm_c/README.md)。CLI 经同一接口列出 ADM 文件的节目与物理轨（TrackUID、CHNA 行、对象路径），检查源长度、绑定与场景，并把所选节目渲染为 WAVE；普通 WAVE 不进入该路径。见[文件工具](HOST_API.md#admbw64-文件)。

C++ 宿主也可链接实验性 `OpenObjectAudioAdm::adm`，使用匹配的编译器/标准库 ABI 并随套件重新编译。该套件的 [AdmWriter](formats/adm-bw64.md#写出) 写出 16/24/32 位整数 PCM、极坐标点对象、11 种 common definitions 床及多节目选择。[C++ 安装与独立消费](../tests/installed_adm/README.md)包含迁移后的读取、seek、渲染和与原版 libadm、旧 C SDK 同进程使用的验证。

通用场景（ADM、绑定为场景帧的 IAMF 与宿主创建的帧）可经 libear 与 liboar 渲染为 48 kHz 双耳输出，C 接口为场景 profile 的 `OOA_BINAURAL` 布局（`OOA_CAP_SCENE_BINAURAL`），CLI 对 ADM 文件接受 `--target binaural`，方法、延迟与尾部见[双耳输出](rendering.md#双耳输出)。双耳滤波器有三套命名数据可选，来源与摘要见[双耳数据](formats/iamf-oar.md#双耳数据)；外部 HRTF/BRIR 文件（如 SOFA）尚不支持。场景与 IAMF 的双耳渲染器都接受宿主给出的带时间戳的[头部姿态](rendering.md#头部姿态)；读取传感器属于宿主。E-AC-3 完整场景属于原生 OAMD profile，不经这条路径。

Cartesian 的 allocentric 面板器、Matrix、ADM HOA 及 S-ADM 的运输方式等仍需独立实现；S-ADM 帧序列的读取原型见 [ADM/BW64](formats/adm-bw64.md#s-adm-帧序列)。源字段保留、选中处理和最终 PCM 各自构成验收范围。

## 原生渲染算法

JOC 的 [48 kHz 双耳输出](HOST_API.md#原生双耳输出)由原生 7.1.4 渲染与 liboar 组成，C、CLI 和 Python 可用。可选三套滤波器，支持按时间戳提交头部姿态。该路径独立于 9.1.6 的近似 ISF 算法。

| 算法 | 执行规则 | 准入与数值边界 |
| --- | --- | --- |
| `native_room_s420_s448_v2`，ID 1，默认 | ROOM/SCREEN、三轴尺寸、divergence、zone/snap、动态点 trim 与适用的 5.1.X warp；床固定路由、ISF 中性有符号矩阵 | 适用 balance 与非动态 warp 组合按准入诊断；床和 ISF 的源 trim 保留，发送系数遵循该算法的中性规则 |
| `ooa_room_v1`，ID 2，显式选择 | 床和动态点的 warp、两层 balance、封顶 trim；ISF 整环恒定增益 | 活动 ISF 槽位遇到生效的角向 warp、balance、非恒定 trim 或立体声中环非零 centre trim 时返回对应诊断 |
| `ooa_isf_reference_v1`，ID 3，C/C++ 与 CLI 显式选择 | 以实际目标矩阵和固定 5.1.4 参考矩阵实现 ISF warp、分层 balance、非恒定 trim 与立体声 centre trim。床和动态点沿用 room v1 | Warp 适用于 5.1.X。工程近似允许系数极性翻转和能量随衰减量非单调变化 |
| `ooa_isf_916_approx_v1`，ID 4，显式选择 | 在 9.1.6 上以 `704` 投影和 `504` 参考发送近似渲染 ISF，其他目标与 ID 3 相同 | 中性时前宽和顶侧的 ISF 分量为零，分层 balance 可驱动这四路。需同时具备两张矩阵 |

各算法均保留源字段、来源与实际执行的 profile。公式和数值合同见 [v2](rendering-oamd.md)、[room v1](rendering-ooa-room.md) 与 [ISF reference v1](rendering-isf-reference.md)（含 ID 4 的 9.1.6 近似）。商业 renderer 的数值等价需要另外的参考验证。

原生 C/C++ 目标布局为 stereo、5.1、7.1、5.1.2 顶侧、5.1.4、7.1.2 顶侧、7.1.4、9.1.6，分别产生 2、6、8、8、10、10、12、16 个独立 PCM 平面，支持同一布局的通道顺序置换。7.1.4 使用侧环绕、后环绕、顶前和顶后各一对，具体顺序与几何见[原生渲染合同](rendering-oamd.md#714-目标)。9.1.6 在 7.1.4 之外增加前宽与顶侧两对，扬声器与声像器坐标取自 S448 的 22.2 配置（表 A.9），床、动态点与 LFE 可渲染，标准没有 9.1.6 的 ISF 矩阵。ID 1 至 3 对通过控制检查的活动 ISF 槽位返回 `missing_isf_matrix`。ID 1、2 可先因 balance 返回 `unsupported_balance`。ID 4 的几何与算法见 [9.1.6 目标](rendering-oamd.md#916-目标)与 [9.1.6 近似](rendering-isf-reference.md#916-近似算法-id-4)。CLI 提供同样的 8 个目标，见[文件工具](HOST_API.md#cli)。

自定义扬声器阵列需要独立的几何和分配规则。通用场景 renderer 的具名床可按身份直送到上述 12 路与 16 路目标。点对象与 ADM DirectSpeakers 在 7.1.4 上按 BS.2051 System J（4+7+0）渲染，顶前、顶后取 U±045、U±135 并用实际的 ±30°、±135° 位置；9.1.6 在此之上加入 22.2（9+10+3）的 M±060 与 U±090。两者的点对象增益与 DirectSpeakers 降混同 Python EAR 一致，见[通用渲染合同](rendering.md#714-与-916-目标)。

## 构建与宿主

`query_capability` 报告当前二进制中的模块和算法可用性。具体输入的节目、属性组合与目标布局由相应处理入口验证。

| 构建或接口 | 当前合同 |
| --- | --- |
| 默认核心 `core` | 提供帧创建、持有和查询，以及 TrueHD 裸流与 DTS-UHD XLL 声道床、点对象与声场解码。能力为 `truehd_decode`、`dts_uhd_objects`。直接配置 CMake 时可用 `OOA_BUILD_STREAMS=OFF` 关闭 DTS 模块 |
| 仅读取构建 | `adm-read` 在核心上增加 `adm_read`。`read` 进一步增加 `decode`、`joc`、`dts_decode` 和 `dts_fixed_heights`。两者的渲染入口都返回 `OOA_UNSUPPORTED` |
| 完整构建 | 使用固定的解码、渲染、ADM、IAMF/OAR 和 CLI 依赖，具体组件见 [SDK 构建入口](SDK_BUILD.md) |
| C ABI | C11 头文件、版本化函数表、旧结构前缀及不可变帧。ABI 1.2 新增 `access_unit_probe`，ABI 1.3 追加 IAMF/OAR，ABI 1.4 追加 ADM 读取及视图，ABI 1.5 追加 IAMF 描述符目录与 MP4 中 IAMF 轨的样本表。ABI 1.6 增加原生双耳与扬声器渲染计划，ABI 1.7 增加 TrueHD 读取器，ABI 1.8 增加 DTS 读取器，ABI 1.9 为物理对象增加增益平滑，ABI 1.10 加入读取器和场景渲染器的状态复制。ABI 1.11 为 DTS 增加对象与组选择、可选与生效 ID 位集。ABI 1.12 增加 DTS 声道预卷。ABI 1.13 增加 DTS-HD Mode 1 呈现和查询，1.14 增加 HD Objects v1 和逐帧折叠方式，1.15 增加扩展源及逐点折叠信息，1.16 增加 HD 对象预卷标志，1.17 增加原生 Core 系列查询和呈现，1.18 增加 VQ 查询和原生 DTS 快照，1.19 至 1.21 依次增加 ES 与 96/24、HRA、Express。ABI 1.22 新增场景扬声器的声道床适配标志。ABI 1.23 增加 ACE 配置组与帧视图。ABI 1.24 增加 Express 节目选择，ABI 1.25 增加独立 XLL 呈现与帧标志，ABI 1.26 增加点索引位宽标志，ABI 1.27 增加 DTS-UHD 呈现增益与通用场景输出增益，ABI 1.28 增加 DTS-UHD 节目选择、参与掩码及波形总数，ABI 1.29 增加新点登记、录音棚参考信息和逐元素的平滑重置，ABI 1.30 增加 DTS-UHD Ambisonics 和默认节目的帧类型，ABI 1.31 增加声道床顺序、默认扬声器掩码与布局混音，ABI 1.32 增加矩阵平滑能力查询，ABI 1.33 支持物理点矩阵，ABI 1.34 增加空间控制与四个扬声器角色，ABI 1.35 增加物理点几何。1.36 增加对象属性与调节。1.37 增加 DTS-UHD 呈现响度与动态范围参数。1.38 支持播放电平。1.39 提供 DTS-UHD XLL 峰值码率缓冲状态。1.40 增加 Express 内嵌立体声呈现。1.41 提供 Core 双单声道选择与终止帧对齐样本数。1.42 增加 ExSS 节目选择和资产编号。1.43 增加 ExSS 多资产混音和活动资产掩码。1.44 增加 ExSS 混音前压缩比例和逐帧来源报告。1.45 增加混音节目各资产的 XLL 交付状态。1.46 增加内嵌 Core 跨 AU 交付和物理 AU 计数。1.47 对齐 XLL 残差、XXCH 和混音。1.48 扩展空间呈现、多子流和替换组。按 ABI 1.1 至 1.47 头文件编译的宿主沿用原表前缀。ABI 1.4 发布时的 C 宿主保存在 [`tests/abi/1.4/clients`](../tests/abi/1.4/clients/README.md)，源码与已编译二进制都在当前库上验证；当前为预发布兼容验证阶段 |
| Python 封装 | 安装在 `share/OpenObjectAudio/python` 的 ctypes 封装，提供 E-AC-3 基础与完整场景解码、DTS 具名声道与 DTS-UHD 点对象及声场、ADM/BW64 读取（节目、TrackUID 与 CHNA 等元数据、场景帧、seek）、IAMF 解码（描述符目录、presentation 选择、原生参数）、场景检查（对象、床、运动与 OAMD 来源），以及通用场景（扬声器与双耳）、原生 OAMD 与 OAR 扬声器／双耳渲染、reset 与排空；数据缺省复制为 Python 对象，渲染所需的库内帧以显式持有的引用交付，并报告所加载库的 ABI、版本、全部能力（含 ADM、IAMF、OAR）与原生渲染算法；播放与设备输出不在范围内，见 [PYTHON.md](PYTHON.md) |
| 构建与校验工具 | [`tools/build_sdk.py`](SDK_BUILD.md) 从本地固定材料构建核心、仅读取、核心加 ADM 读取或完整 SDK 并验证安装；[`tools/verify_audio.py`](VERIFY_AUDIO.md) 按清单比较 CLI 输出与参考 |
| 线程 | 解码会话、读取器与 renderer 在宿主工作线程串行调用；`OOA_CAP_REALTIME` 为 false。回调消费准备好的 PCM 或执行 `OOA_CAP_OAMD_PREPARE` 的[扬声器计划](HOST_API.md#工作线程准备与回调执行) |
| 平台证据 | ABI 1.4 的完整 SDK（E-AC-3/JOC、ADM/BW64、libear、IAMF/OAR 与 CLI 同时启用）已通过 Linux、macOS、Windows 的 Release 工作流，以及 Linux ASan/UBSan 工作流。各完整任务均通过迁移安装后的通用 C/Python、ADM C++、ADM C11、IAMF C++ 与 IAMF C11 消费测试；Windows 另通过只含 IAMF/OAR 的配置。默认核心另覆盖 Linux arm64 与 Python 3.9。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)；ABI 1.3 的记录见[三平台验证](VALIDATION.md#abi-13-三平台验证)。MSVC 的默认 Debug 调试迭代器（`_ITERATOR_DEBUG_LEVEL=2`）仍超出支持范围，见[历史验证](VALIDATION.md#windows-默认核心)。首个稳定 profile 的平台清单见[支持平台](PROFILE.md#支持平台) |

库独立于 JUCE、播放器界面和系统输出设备。Moonwake 是集成客户端，其设备协商、效果链和物理扬声器验收归宿主管理。C 接口的调用步骤与示例见[宿主接口](HOST_API.md)；只用 `ooa/ooa.h` 的[最小播放宿主](../tests/player_host.c)完成打开、选节目、读取、seek、切换目标与排空，见[验证记录](VALIDATION.md#播放宿主)。

## 稳定版验收与后续格式

现有验证包括定向边界/状态测试、ASan/UBSan、独立公式与向量，以及五份真实 JOC 素材的完整解码和布局/分块对照。[持续流测试](../tests/STREAM_LIFETIME.md)另验证自写 cfg0 双床场景的序号回绕、完整排空后 reset、保留帧寿命及 2/6/8/10 路输出，并在 Linux、macOS 与 Windows 的 Release 工作流记录进程内存。覆盖引导的解析 fuzz 已对 E-AC-3、EMDF、OAMD、JOC、IAMF 与 ADM/BW64 的解析入口运行，见[解析 fuzz](VALIDATION.md#解析-fuzz)。首个稳定 profile 的范围、排除项的返回结果、支持平台与兼容政策见[首个稳定 profile](PROFILE.md)；它仍需更多工具组合与状态序列的资源验证和公开 ABI 冻结。有限次测试的成功范围随对应版本和配置记录。

ISF 角向控制的兼容性研究仍需确定连续编码系数、控制施加位置，并取得同一信号的受控多声道参考。JOC 的 LFE2 来源绑定及更广的编码工具组合各有独立的准入条件。ADM/BW64 按上述 profile 交付；IAMF/OAR、耳机、HOA、S-ADM 及更多编码载体按[优先级](ECOSYSTEM.md)推进。规范向量、真实节目兼容、厂商参考输出和物理声场的证据要求见[验证规范](VALIDATION.md)。
