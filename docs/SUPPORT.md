# OpenObjectAudio 支持范围

库版本 0.2.0，C ABI 1.5，开发预览。范围按输入解码、对象绑定、渲染算法与构建能力分别说明；首个稳定版依照[路线图 M6](ROADMAP.md)验收，候选范围与逐项证据见[首个稳定 profile](PROFILE.md)。

## 载体与节目

| 层次 | 当前范围 | 准入边界 |
| --- | --- | --- |
| 载体解析 | AC-3/E-AC-3 连续与分块输入、两种字节序、完整 AU 分组 | 帧头成功仅确认前缀；所选节目的完整音频语法和 CRC 由解码后端检查 |
| 基础音频解码 | 独立节目 ID 0…7，所选节目可含 dependent ID 0…7，最多 16 个具名基础 PCM 声道；AC-3 core 配对、声道 add/replace 和 channel map | 所选节目缺席、dependent 之间位置相争、多 dependent 的双单声道、最终超过 16 个位置或 converted-from-AC-3 类型时返回不支持；历史低采样率的识别与后端解码能力分别报告 |
| JOC 重构 | 配置 0/1/2 未移相路径；配置 3/4 的具名 48 kHz 相位模型；每组 1536 样本、最多 16 条重构行 | 移相路径的其他采样率、缺少矩阵行或基础声道身份不匹配各有诊断 |
| 对象属性 | OAMD v0；床、ISF 与动态对象槽位，位置、增益、尺寸、区域、屏幕、snap、divergence、trim 及来源 | 未知必需属性、保留语义与前驱歧义按实际消费阶段诊断 |
| 原生绑定 | 同一来源与容器内的唯一 JOC/OAMD 配对；默认数据集、信号身份、精确样本时间、唯一 LFE 旁路 | LFE2、多 LFE 返回不支持的赋值诊断；缺失、多余或行数不匹配分别返回绑定诊断 |
| 文件工具 | AC-3/E-AC-3 裸流及已启用的 MOV/MP4、Matroska、WAVE 解复用；`tracks` 列出容器流，`programmes` 列出所选音轨首个完整 AU 中的独立节目及其 dependent 数，`--stream` 选择实际索引，`--programme 0…7` 选择轨内节目 | 文件 CLI 依赖带文件 I/O 的构建；单候选自动选择，多候选需显式选择。Matroska 支持三种 lacing 的块级首尾裁剪及 CodecDelay 交集，见[验证记录](VALIDATION.md#matroska-block-级裁剪)。编码类型与完整对象渲染资格分别检查 |

完整 AU 的帧边界与分组结构统一验证。未选节目跳过音频解码和元数据处理，其合法 dependent 数量与编码配置变化保持在所选解码状态之外。节目选择入口和时间语义见[宿主接口](HOST_API.md#状态推进)。多 dependent 的基础 PCM 支持适用于一般元素流；CMAF 对象 profile 保持其 I0 与可选 D0 的载体约束，JOC 及原生渲染仍按各自的输入条件验收。

分帧、基础 PCM、对象重构、场景绑定和目标渲染分别构成成功条件。完整场景输出含真实信号与元数据；目标布局的呈现还需满足所选 renderer 的工具合同。

对应实现与行为验证：[载体](formats/eac3-joc.md)、[绑定](formats/joc-scene-binding.md)、[子流测试](../tests/ffmpeg_dependent_tests.cpp)、[解码会话测试](../tests/decoder_session_tests.cpp)、[JOC 信号测试](../tests/joc_signal_decoder_tests.cpp)。

## IAMF 与 OAR

IAMF v2.0.0 与 OAR v1.0.0 已完成[格式范围与依赖评估](formats/iamf-oar.md)：渲染前元素信号取自 libiamf 2.0.1 的 presentation 接点，liboar（`a7a5cc8`，含双耳渲染器）与解码 LPCM、Opus（固定的 libopus 1.5.2）、FLAC（固定的 libFLAC 1.5.0）和 AAC-LC（SDK 固定的 FFmpeg 9.0.2 中 FFmpeg 自己的 AAC 解码器，不用 fdk-aac）的 libiamf 有离线固定配方，可由 `tools/build_sdk.py` 构建。实验性 C++ 组件 `ooa_iamf_adapter` 读取原始 IAMF OBU 序列与 MP4 中 IAMF 轨（普通与分片，`stsz` 或 `stz2` 样本大小，多个样本项时每段样本在其样本项的描述符之后读取，`read_iamf_mp4`）里的 LPCM（16、32、44.1、48、96 kHz）、Opus、FLAC（8–192 kHz 的常用采样率）与含 FFmpeg 的配置中的 AAC-LC（7.35–96 kHz），时间与参数按元素采样率计（[采样率](formats/iamf-oar.md#采样率)）：FLAC 无损，解码逐样本等于源信号（[FLAC](formats/iamf-oar.md#flac)）；Opus 的 pre-skip 与末尾裁剪逐样本等于 libopus 解码同一数据后去掉相同样本，按 `audio_roll_distance` 预滚动的随机 seek 等于 libopus 从同一帧开始解码，与 FFmpeg 自身的 Opus 解码器对照通过 Opus 一致性测试的 `opus_compare` 判据（[Opus](formats/iamf-oar.md#opus)）；AAC-LC 的编码器延迟由起始裁剪去掉，输出与源信号在零偏移处对齐，预滚动一帧的 seek 自目标帧起与从头解码相同（[AAC](formats/iamf-oar.md#aac)）；交付所选 mix presentation 各元素的渲染前 PCM、元素与信号身份、按子块精确时间的位置与增益参数，并把对象（极坐标与笛卡尔，含大圆弧运动、贝塞尔路径与 dB 增益曲线）与布局代码 0–8 的单层声道元素（mono 至 7.1.4、3.1.2 的具名声道床，含增益）绑定为场景帧，见[适配器](formats/iamf-oar.md#适配器)。实验性 `ooa_oar_renderer` 把这些帧经 liboar 渲染到 stereo、5.1、7.1、5.1.4、7.1.4、9.1.6（2、6、8、10、12、16 路）与双耳，声明延迟与尾部；增益与笛卡尔位置的贝塞尔动画按 IAMF 7.5.3 节求值，跨帧子块在帧内裁切后保持同一曲线；扬声器目标逐样本更新位置，双耳目标只接受 48 kHz、32–16384 样本的块，且每块更新一次位置，见 [OAR 渲染器](formats/iamf-oar.md#oar-渲染器)。可伸缩多层声道元素按回放布局交付所选的层，不设时交付最高层，demixing、output gain 与 recon gain 按规范应用（[可伸缩声道元素](formats/iamf-oar.md#可伸缩声道元素)）。两者打包为可迁移的 `OpenObjectAudioIamf` C++ SDK。完整配置的 CLI 读取原始 IAMF 文件与 MP4 中的 IAMF 轨：列出 mix presentation、元素与编码，按 `--presentation ID` 选择并渲染到上述扬声器布局或双耳，见[宿主接口](HOST_API.md#iamf-原始文件)。libiamf 一致性素材 `test_000409`、`test_000818` 经安装后的 CLI 渲染，与 iamf-tools 的参考渲染相差不超过两个 16 位量化步长；六份 Opus 素材与九项 AAC-LC 渲染（含普通与分片 MP4、可伸缩 5.1 与 Ambisonics 元素）按 libiamf 对有损编码的判据（平均声道 PSNR 高于 30 dB）通过。场景元素绑定为场景模型的 HOA 元素（各路的阶、度与 SN3D 归一化），通用场景渲染器按 BS.2127 的 AllRAD 设计把 HOA 解码到扬声器（求积点由代码计算，与 Python EAR 自带设计相差不超过 3.5×10⁻⁴，见[渲染](rendering.md#hoa)）；其他容器（Matroska 等）尚未提供。C ABI 1.3 的可选 IAMF/OAR 接口接收原始描述符与时间单元，通过同一 `libooa` 导出原生元素、参数、渲染结果与双耳尾部。C ABI 1.5 另提供解码前的描述符目录（编码、元素、sub-mix、布局、标签与各 presentation 能否解码）和 MP4 中 IAMF 轨的样本表、描述符与预滚动定位，宿主据此把样本送入同一读取器，普通与分片 MP4 均适用。详见[宿主调用约定](HOST_API.md#iamfoar-的-c-接口)。

## ADM/BW64 与通用场景

`adm_direct_polar_v1` 提供 BW64/RF64/RIFF 的 8/16/24/32 位整数 PCM（有效位可少于字宽）与 32/64 位 IEEE float PCM、AXML/CHNA、programme 选择、实际轨道关联、唯一 pack 分配、分数时间线及随机 seek。输出为带来源谱系的拥有型场景帧，支持任意距离的 polar 对象与 Cartesian 对象（按 BS.2127 §10 转换），二者可带 width/height/depth 尺寸，距离按 BS.2127 修正扩展而不改变增益，polar 对象支持 channelLock、objectDivergence、zoneExclusion、screenRef 与 screenEdgeLock（实际屏幕由渲染器配置），diffuse 由开启去相关的渲染器处理，以及 polar 或 Cartesian ADM DirectSpeakers（增益块内固定，或按 BS.2076-3 的 jumpPosition 渐变）。完整字段、版本、增益和错误边界见 [ADM/BW64 合同](formats/adm-bw64.md)。

C ABI 1.4 通过 `OOA_CAP_ADM_READ` 提供可选读取器。C11 宿主使用同步 `read_at` 输入，取得独立持有的帧与元数据，检查原始 AXML、节目、源身份和分数时序。渲染使用单独查询的 `OOA_CAP_SCENE_RENDER` 能力。见[宿主调用约定](HOST_API.md#admbw64-的-c-接口)和[独立 C 工程](../tests/installed_adm_c/README.md)。CLI 经同一接口列出 ADM 文件的节目与物理轨（TrackUID、CHNA 行、对象路径），检查源长度、绑定与场景，并把所选节目渲染为 WAVE；普通 WAVE 不进入该路径。见[文件工具](HOST_API.md#admbw64-文件)。

C++ 宿主也可链接实验性 `OpenObjectAudioAdm::adm`，使用匹配的编译器/标准库 ABI 并随套件重新编译。[C++ 安装与独立消费](../tests/installed_adm/README.md)包含迁移后的读取、seek、渲染和与原版 libadm、旧 C SDK 同进程使用的验证。

Cartesian 的 allocentric 面板器、Matrix、HOA、双耳及 S-ADM 等仍需独立实现。源字段保留、选中处理和最终 PCM 各自构成验收范围。

## 原生渲染算法

| 算法 | 执行规则 | 准入与数值边界 |
| --- | --- | --- |
| `native_room_s420_s448_v2`，ID 1，默认 | ROOM/SCREEN、三轴尺寸、divergence、zone/snap、动态点 trim 与适用的 5.1.X warp；床固定路由、ISF 中性有符号矩阵 | 适用 balance 与非动态 warp 组合按准入诊断；床和 ISF 的源 trim 保留，发送系数遵循该算法的中性规则 |
| `ooa_room_v1`，ID 2，显式选择 | 床和动态点的 warp、两层 balance、封顶 trim；ISF 整环恒定增益 | 活动 ISF 槽位遇到生效的角向 warp、balance、非恒定 trim 或立体声中环非零 centre trim 时返回对应诊断 |
| `ooa_isf_reference_v1`，ID 3，C/C++ 与 CLI 显式选择 | 以实际目标矩阵和固定 5.1.4 参考矩阵实现 ISF warp、分层 balance、非恒定 trim 与立体声 centre trim。床和动态点沿用 room v1 | Warp 适用于 5.1.X。工程近似允许系数极性翻转和能量随衰减量非单调变化 |

各算法均保留源字段、来源与实际执行的 profile。公式和数值合同见 [v2](rendering-oamd.md)、[room v1](rendering-ooa-room.md) 与 [ISF reference v1](rendering-isf-reference.md)。商业 renderer 的数值等价需要另外的参考验证。

原生 C/C++ 目标布局为 stereo、5.1、7.1、5.1.2 顶侧、5.1.4、7.1.2 顶侧、7.1.4、9.1.6，分别产生 2、6、8、8、10、10、12、16 个独立 PCM 平面，支持同一布局的通道顺序置换。7.1.4 使用侧环绕、后环绕、顶前和顶后各一对，具体顺序与几何见[原生渲染合同](rendering-oamd.md#714-目标)。9.1.6 在 7.1.4 之外增加前宽与顶侧两对，扬声器与声像器坐标取自 S448 的 22.2 配置（表 A.9），床、动态点与 LFE 可渲染，ISF 因没有对应矩阵返回 `missing_isf_matrix`，见 [9.1.6 目标](rendering-oamd.md#916-目标)。CLI 提供同样的 8 个目标，见[文件工具](HOST_API.md#cli)。

自定义扬声器阵列需要独立的几何和分配规则。通用场景 renderer 的具名床可按身份直送到上述 12 路与 16 路目标。点对象与 ADM DirectSpeakers 在 7.1.4 上按 BS.2051 System J（4+7+0）渲染，顶前、顶后取 U±045、U±135 并用实际的 ±30°、±135° 位置；9.1.6 在此之上加入 22.2（9+10+3）的 M±060 与 U±090。两者的点对象增益与 DirectSpeakers 降混同 Python EAR 一致，见[通用渲染合同](rendering.md#714-与-916-目标)。

## 构建与宿主

`query_capability` 报告当前二进制中的模块和算法可用性。具体输入的节目、属性组合与目标布局由相应处理入口验证。

| 构建或接口 | 当前合同 |
| --- | --- |
| 默认无后端构建 | 合成帧创建、持有及查询可用；未编入的解码与渲染入口返回 `OOA_UNSUPPORTED` |
| 仅读取构建 | `tools/build_sdk.py build --config read`：E-AC-3/JOC 解码与 ADM/BW64 读取，不含任何渲染器；场景与原生渲染、IAMF/OAR 入口返回 `OOA_UNSUPPORTED`，能力查询只报告 `decode`、`joc`、`adm_read` |
| 完整构建 | 使用固定的解码、渲染、ADM、IAMF/OAR 和 CLI 依赖，具体组件见 [SDK 构建入口](SDK_BUILD.md) |
| C ABI | C11 头文件、版本化函数表、旧结构前缀及不可变帧。ABI 1.2 新增 `access_unit_probe`，ABI 1.3 追加 IAMF/OAR，ABI 1.4 追加 ADM 读取及视图，ABI 1.5 追加 IAMF 描述符目录与 MP4 中 IAMF 轨的样本表。按 ABI 1.1 至 1.4 头文件编译的宿主沿用原表前缀；当前为预发布兼容验证阶段 |
| Python 封装 | 安装在 `share/OpenObjectAudio/python` 的 ctypes 封装，提供 E-AC-3 基础与完整场景解码、ADM/BW64 读取（节目、TrackUID 与 CHNA 等元数据、场景帧、seek）、IAMF 解码（描述符目录、presentation 选择、原生参数）、场景检查（对象、床、运动与 OAMD 来源），以及通用场景、原生 OAMD 与 OAR 扬声器／双耳渲染、reset 与排空；数据缺省复制为 Python 对象，渲染所需的库内帧以显式持有的引用交付，并报告所加载库的 ABI、版本、全部能力（含 ADM、IAMF、OAR）与原生渲染算法；播放与设备输出不在范围内，见 [PYTHON.md](PYTHON.md) |
| 构建与校验工具 | [`tools/build_sdk.py`](SDK_BUILD.md) 从本地固定材料构建默认核心、仅读取或完整 SDK 并验证安装；[`tools/verify_audio.py`](VERIFY_AUDIO.md) 按清单比较 CLI 输出与参考 |
| 线程 | 解码会话、读取器与 renderer 在宿主工作线程串行调用；`OOA_CAP_REALTIME` 为 false。音频设备回调消费宿主准备的 PCM |
| 平台证据 | ABI 1.4 的完整 SDK（E-AC-3/JOC、ADM/BW64、libear、IAMF/OAR 与 CLI 同时启用）已通过 Linux、macOS、Windows 的 Release 工作流，以及 Linux ASan/UBSan 工作流。各完整任务均通过迁移安装后的通用 C/Python、ADM C++、ADM C11、IAMF C++ 与 IAMF C11 消费测试；Windows 另通过只含 IAMF/OAR 的配置。默认核心另覆盖 Linux arm64 与 Python 3.9。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)；ABI 1.3 的记录见[三平台验证](VALIDATION.md#abi-13-三平台验证)。MSVC 的默认 Debug 调试迭代器（`_ITERATOR_DEBUG_LEVEL=2`）仍超出支持范围，见[历史验证](VALIDATION.md#windows-默认核心) |

库独立于 JUCE、播放器界面和系统输出设备。Moonwake 是集成客户端，其设备协商、效果链和物理扬声器验收归宿主管理。C 接口的调用步骤与示例见[宿主接口](HOST_API.md)；只用 `ooa/ooa.h` 的[最小播放宿主](../tests/player_host.c)完成打开、选节目、读取、seek、切换目标与排空，见[验证记录](VALIDATION.md#播放宿主)。

## 稳定版验收与后续格式

现有验证包括定向边界/状态测试、ASan/UBSan、独立公式与向量，以及五份真实 JOC 素材的完整解码和布局/分块对照。[持续流测试](../tests/STREAM_LIFETIME.md)另验证自写 cfg0 双床场景的序号回绕、完整排空后 reset、保留帧寿命及 2/6/8/10 路输出，并在 Linux、macOS 与 Windows 的 Release 工作流记录进程内存。首个稳定 profile 仍需完成覆盖引导解析测试、更多工具组合与状态序列的资源验证、稳定版支持平台清单和公开 ABI 冻结。有限次测试的成功范围随对应版本和配置记录。

ISF 角向控制的兼容性研究仍需确定连续编码系数、控制施加位置，并取得同一信号的受控多声道参考。JOC 的 LFE2 来源绑定及更广的编码工具组合各有独立的准入条件。ADM/BW64 按上述 profile 交付；IAMF/OAR、耳机、HOA、S-ADM 及更多编码载体按[优先级](ECOSYSTEM.md)推进。规范向量、真实节目兼容、厂商参考输出和物理声场的证据要求见[验证规范](VALIDATION.md)。
