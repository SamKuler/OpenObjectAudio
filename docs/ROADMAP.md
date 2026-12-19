# OpenObjectAudio 交付路线图

文档版本：0.3 · 核对日期：2026-12-15

路线图以可测结果划分阶段。每个阶段交付代码、可复现测试、能力清单和公开文档；阶段通过仅覆盖其明确列出的 profile 与行为。架构及公共接口见 [ARCHITECTURE.md](ARCHITECTURE.md) 和 [API_DESIGN.md](API_DESIGN.md)，证据层级见 [VALIDATION.md](VALIDATION.md)。

## 1. 交付顺序与依赖

```mermaid
flowchart TD
    M0[M0 职责和验证基线] --> M1[M1 流式载体与基础 PCM]
    M0 --> M2[M2 SceneFrame 与已知场景渲染]
    M1 --> M3[M3 JOC 与 OAMD 工具实现]
    M3 --> M4[M4 绑定及语义完整性]
    M2 --> M4
    M4 --> M5[M5 libooa 与 CLI 的有限范围预览]
    M5 --> M6[M6 C ABI 1 与首个稳定 profile]
    M6 --> A[逐个新格式稳定交付]
```

M1 和 M2 可以独立推进。M3 的信号正确性需要 M1，M4 同时需要真实绑定证据和 M2 的 renderer。ADM/BW64 与 IAMF/OAR 提供可选 C 接口及独立的实验性 C++ SDK，各格式的稳定交付分别验收。

## 2. 当前基线

| 部分 | 当前状态 | 已界定边界 |
| --- | --- | --- |
| C++20 核心约束 | 已建立 | UI、设备、播放器与核心分离 |
| bit reader / E-AC-3 / EMDF | 内部实现与行为验证 | AC-3/E-AC-3 前缀、增量分帧、AU 分组和 EMDF 容器；固定后端负责所支持音频语法及 CRC |
| scene / speaker geometry | 内部实现与行为验证 | 拥有型 frame、原始 ramp、源身份/播放参考/目标几何；可选直接声 renderer |
| 语料登记与验证 | 离线工具 | 本地文件来源、许可声明、大小和哈希；格式正确性单独验证 |
| 基础解码后端 | 固定 FFmpeg worker 已接入 | 最多八个 dependent、16 个具名位置、末端 DRC 与逐源历史已接入；更多真实编码组合继续验收 |
| JOC 参数与信号 | 内部实现与行为验证 | 参数、QMF、配置 0/1/2、48 kHz 具名相位模型、clip gain 恢复、LFE 对齐与排空；其他移相采样率与缺行继续准入 |
| OAMD | 原生解析与行为验证 | 节目、槽位、属性来源、时间及原始元素；语法歧义具有显式诊断 |
| 原生房间 renderer | 默认 S420/S448 v2，可选 OOA room v1、OOA ISF reference v1 及其 9.1.6 近似 | 共享空间端点和增益过渡。room v1 提供床、动态点的 warp、balance、封顶 trim 与 ISF 整环恒定 trim。ISF reference v1 以固定 5.1.4 参考矩阵实现 ISF 角向控制的工程近似。标准兼容、商业参考和自定义扬声器阵列各有独立验收范围。见[支持矩阵](SUPPORT.md#原生渲染算法) |
| semantic binding | 原生适配器已实现并验证 | 载体关联、slot/信号、时间和覆盖区间；时间前驱下的有效端点已实现；通用场景转换继续推进 |
| ADM/BW64 | 可选 C ABI 1.4 与实验性 C++ SDK | polar 与 Cartesian 点对象、块内固定或按 jumpPosition 渐变增益的 ADM DirectSpeakers、programme、互补对象选择、alternativeValueSet、CHNA/pack 关联、精确时间及 seek。C 读取器从宿主 `read_at` 回调取数据，可持有帧与来源元数据。点对象与 DirectSpeakers 可渲染到 2 至 16 路目标，7.1.4 与 9.1.6 的增益与 Python EAR 一致 |
| IAMF/OAR | 可选 C ABI 1.3/1.5、实验性 C++ SDK 与完整配置 CLI | C 接口接收原始描述符与时间单元，ABI 1.5 另提供描述符目录与普通和分片 MP4 中 IAMF 轨的样本表，C++ SDK 与 CLI 同样读取 MP4。支持 IAMF 允许采样率下的 LPCM、Opus、FLAC 与 AAC-LC（FFmpeg 的 AAC 解码器）、mix presentation 选择、渲染前元素 PCM、子块位置和增益（OAR 渲染 STEP、线性与贝塞尔动画）。OAR 提供六种扬声器布局（含 9.1.6）与双耳输出。对象元素的位置（极坐标大圆弧、笛卡尔与贝塞尔路径）与 dB 增益曲线按 IAMF 原语义绑定到通用场景，布局代码 0–8 的声道元素绑定为具名声道床，可伸缩声道元素按回放布局选层。场景元素可经 OAR 渲染，并绑定为通用场景的 HOA 元素（ACN/SN3D 分量） |
| C ABI / `ooa` CLI | 0.2.0 / ABI 1.48 开发预览 | 函数表、会话、原生视图及 CLI 的文件解复用与导出已实现。ABI 1.3 追加 IAMF/OAR，ABI 1.4 追加 ADM，ABI 1.5 追加 IAMF 描述符目录与 MP4，ABI 1.6 追加原生双耳与扬声器计划，ABI 1.7 追加 TrueHD 读取器，ABI 1.8 追加 DTS 读取器，ABI 1.9 增加物理点对象增益平滑，ABI 1.10 增加 DTS-UHD 读取器和场景渲染器的状态复制，ABI 1.11 增加对象与组选择，ABI 1.12 增加 DTS 声道预卷，ABI 1.13 增加 HD Mode 1 呈现和查询，1.14 扩展 HD 对象读取和折叠报告，1.15 增加多分量和逐点折叠，1.16 增加对象预卷标志，1.17 增加原生 Core、XLL 残差、固定高度和 HD 对象呈现，1.18 增加 VQ 查询和原生读取器复制，1.19 增加 XCh 和 X96 呈现，1.20 增加 HRA，1.21 增加 Express，1.22 增加声道床适配，1.23 增加 ACE 读取与逐帧视图，1.24 增加 Express 节目选择，1.25 增加独立 XLL 呈现与帧标志，1.26 增加 DTS-UHD 点索引位宽选择，1.27 增加呈现增益与场景输出增益，1.28 增加 DTS-UHD 节目选择，1.29 增加新点登记、录音棚参考信息与平滑重置，1.30 增加 DTS-UHD 声场和默认节目类型，1.31 增加声道床顺序、默认扬声器掩码与布局混音，1.32 增加矩阵平滑，1.33 支持物理点矩阵，1.34 增加空间控制，1.35 增加物理点几何，1.36 增加 DTS-UHD 对象属性与调节，1.37 增加呈现响度与动态范围参数，1.38 支持按呈现应用播放电平，1.39 增加 DTS-UHD XLL 预取状态和对象预卷，1.40 增加 Express 内嵌立体声，1.41 增加 Core 双单声道选择和终止帧对齐长度，1.42 增加 ExSS 0 节目选择与资产编号，1.43 增加 ExSS 多资产混音，1.44 增加混音前动态范围压缩，1.45 增加混音资产的 XLL 交付状态，1.46 增加兼容 Core 跨 AU 重组和分片计数，1.47 对齐 XLL、XXCH 及多资产混音，1.48 支持跨 AU 的空间呈现、多子流节目与 XLL 替换组，保留 ABI 1.1 至 1.47 的函数表前缀 |

当前载体、节目、算法与布局边界集中记录在[支持矩阵](SUPPORT.md)。所有构建/测试结果以对应版本的命令输出为准；稳定发布按 M6 的各项门槛验收。

JOC 原生 C/C++ 和 CLI 支持 7.1.4 的 12 路及 9.1.6 的 16 路具名输出。7.1.4 的 ISF 使用 `704` 矩阵。9.1.6 支持床、动态对象及 LFE。ID 1 至 3 拒绝该目标的活动 ISF 槽位。显式选择 [ID 4](rendering-isf-reference.md#916-近似算法-id-4) 可用 `704` 和 `504` 近似渲染，balance 可将信号送至前宽和顶侧。布局几何与路由见[原生渲染合同](rendering-oamd.md#916-目标)。

## 3. M0：架构和证据基线

**产物**：模块职责、C ABI 草案、场景与时间模型、V1–V6 验证规范、来源/许可 manifest、内部原型。

**验收**：

- `ObjectId`、`SignalId`、PCM plane 与原作者 stem 的关系有独立定义。
- 格式前缀解析、基础 PCM、重构、绑定和渲染分别报告状态。
- C++ 原型与公开 ABI 承诺区分清楚，未知/不支持/损坏各有处理规则。
- 依赖和语料身份可追溯，测试在离线文件/内存中执行。

**当前证据**：已有独立规范语义向量，以及五份真实 JOC 素材的解码、绑定、布局和分块对照。后续扩展编码工具组合与配对参考输出；规范合同、真实兼容和跨实现等价分别记录。

## 4. M1：流式载体与基础 PCM

**产物**：任意分块 framer、完整支持范围内的 BSI/EMDF 定界、固定基础 decoder 适配、真实 channel layout、增益记录、时间/trim/drain/reset 结果。

首选评估 `libavcodec`，复用成熟基础解码。固定完整源码版本、构建选项和依赖闭包；参考实现和生产依赖分别登记。候选配置和已有问题见 [DECODER_INTEGRATION.md](DECODER_INTEGRATION.md)。

固定 FFmpeg 9.0.2 后端已在 auxdata 与 audblk skipfld 的语法入口导出有界 payload，保留非字节对齐的原始 bit 范围、归一 payload 及基础 PCM。当前解码支持选择独立节目 ID 0…7 及其至多八个 ID 0…7 dependent，包含 AC-3 core 配对、add/replace、channel map 与子流历史的行为验证。多个节目的实际 PCM、所选元数据、时标和配置边界由合成分组输入验证；多 dependent 的最终 DRC、逐源历史和 16 个具名位置具有合成信号对照。dependent 之间相争位置、双单声道及更广的真实编码组合继续单独验收。

**验收**：

| 任务 | 可观测门槛 |
| --- | --- |
| framing | 完整 AU、单字节、同步字拆分、固定种子随机分块产生同一 AU 序列；长度截断有确定位置 |
| 子流/呈现 | 两个独立节目用可辨识信号分别选择，默认值和不存在选择有确定结果；所选dependent substream完整交付 |
| EMDF | auxdata/skipfld按声明位置验证；非字节对齐源bit范围与归一payload一致；hook启用前后基础PCM一致 |
| 配置边界 | 类型化pending描述足够创建renderer；config_id确认；EOF叠加backpressure、连续两次配置变化与重复finish可完成排空 |
| PCM | 各路独立脉冲与音调的身份、数值、帧数与参考相符；源布局和后端输出排列有明确映射 |
| 增益 | dialnorm、DRC、noise generation 等实际使用选项逐项覆盖，原始元数据与已应用状态一致 |
| reset | 同配置新建实例与 reset 后重放一致；全部显式配置保持，压缩/滤波历史完全更新 |
| 时间 | PTS/timebase映射、负preroll、分块和drain等价；同一码流的不同容器裁剪视图保留相同核心PCM，宿主最终长度分别正确 |
| 后端边界 | 识别但不能解码的有效格式返回 unsupported，后端错误保留来源 |
| 分发 | 对最终 binary 查询 license/configuration 并审查依赖；可复现生产构建完成 |

已观察到的 reset 风险：候选 FFmpeg 的 flush 可将 `target_level` 和 `cons_noisegen` 重置。首期在工作线程重建 context，统一应用初始化配置；优化 flush 路径须有完整状态回归。现有普通 6 声道 probe 的通过范围限于该输入。

历史 reduced-rate E-AC-3 的头可以被 parser 识别，而选定 decoder 可能拒绝基础解码。此类输入同时进入正向语法和负向能力测试。raw elementary stream 输出长度也单独于有效内容长度记录。

**退出条件**：V1、V2、相关 V6 通过所声明矩阵。此时可交付基础声道工具，JOC 支持状态保持独立。

## 5. M2：流式场景与已知输入的 renderer

**产物**：不可变 SceneFrame、已验证信号绑定、起点状态及帧内更新、typed coordinates、显式 SpeakerLayout、工作线程 renderer、合成场景创建入口。

固定 libear 与通用 renderer 已验证 polar 对象（diffuse 经可选的 BS.2127 去相关），经 BS.2127 §10 转换的 Cartesian 对象，二者的 width/height/depth 尺寸与非单位距离，polar 对象的 channelLock、objectDivergence、zoneExclusion 与屏幕缩放、边缘锁定，以及 ADM 扬声器增益渐变与屏幕边缘锁定。分数采样端点保留源相位，`AdmDirectSpeaker` 消费标签、common pack、极坐标范围和频率元数据。通用 `DirectSpeakers` 床按身份直送，可用于 7.1.4 和 9.1.6。标准目标与自定义顶侧目标采用各自明确的参考路径，见[渲染合同](rendering.md)。ADM/BW64 读取链进一步验证真实文件、源身份、分块与 seek；更多属性和实时执行资格按独立范围推进。

**验收**：

- 合成对象使用不同频率/时段标记，交换 ElementId 或 signal binding 能被检测。
- bed、object 和 HOA 描述可独立保留；首个 renderer 明确列出可执行的类型及属性。
- SceneFrame 随机切分保持位置、幅度和最终 PCM 连续；跨帧 ramp、同 sample 事件、停用/移除和空隙可重复。
- OOA物理坐标、ADM cube/polar和OAMD anchoring分别测试；同一原生坐标与PCM在不同目标screen context下产生预期变化；source reference、nominal/actual几何分别入后端，缺失必要上下文有明确结果。
- 2、6、8、10 通道为真实缓冲，逐路脉冲检测 side/rear、top-front/top-side、LFE；2→多声道及多声道→2 使用已声明策略。
- renderer 能力检查真实属性组合；必需属性缺失导致 strict 失败，显式降级生成可核对的损失列表。
- 内存随活跃元素和队列容量有界；持续播放长度增长保持稳态内存，持有额外帧的宿主内存另行统计。

**退出条件**：已知场景的 V5 与 V6 通过；此阶段可发布明确子集的空间渲染能力，JOC 绑定尚待 M4。

## 6. M3：JOC 重构和 OAMD 解析

**产物**：按公开规范建立的JOC工具、QMF、OAMD原生模型、EMDF payload处理、incremental状态和诊断。实现保留条款到测试向量的映射。

首轮场景绑定基线采用 48 kHz、1536 样本 AU、单 programme、JOC idx0/extension0、OAMD v0、dynamic-only、单位 clip gain 和稳定拓扑。先验证无 LFE 的同序绑定，再验证单 LFE 的槽位及时间对齐。bed、ISF、七路输入及额外扩展各有独立的准入条件，矩阵下标与 bed 位序分别依据独立向量验证。

当前信号工作器支持未相移配置 0/1/2 的输入增益恢复。默认采用 `encoded_downmix`，可显式选择 ETSI 印刷公式 `etsi_103420`。合成向量覆盖非单位码字，真实单位增益流用于兼容性回归。本机仍待使用真实非单位增益码流及配对的厂商 RAW 对象 PCM 进行逐路验证。[增益合同](formats/eac3-joc.md#对象分支的-clip-gain)

**验收**：

| 领域 | 门槛 |
| --- | --- |
| 参数和工具 | 声明 profile 的频带、量化、稀疏/矩阵表示、参数复用与插值逐项通过独立向量 |
| 数值 | QMF 分析/合成与独立公式或向量相符；误差预算在测试前固定 |
| 原生 metadata | 语法、默认值、显式/继承属性、时间及未知元素边界正确，保留解释状态 |
| 信号域 | 基础PCM增益/排列与JOC预期一致；重构signal可追溯到AU/行，LFEbypass独立；额外叠加基础呈现及误用基础PCM作bed的注入被检测 |
| 时间 | 首帧、短块、跨 AU 参数、flush/drain、filter history 的位置与延迟明确 |
| 失败 | 关键字段截断、真实不支持工具、损坏数据与资源上限各有独立测试 |

可用原生信号和元数据分别导出诊断。工具功能与不同工具组合的覆盖分别报告。V3 通过保持在重构范围内。

**退出条件**：范围明确的 V1/V3 和相关 V6 通过。输出仍可处于 binding unresolved；strict complete_scene 按状态拒绝。

## 7. M4：身份绑定与完整语义

**产物**：目标 profile 的 SignalId/ElementId 绑定规则、presentation/bed/LFE 关系、时间与 gain 关系、完整语义准入矩阵、明确的剩余缺口。

**规范语义证据**：依据公开标准的对象essence/metadata合同、JOC重构索引、类别顺序、LFE bypass和时间规则建立逐条推导。用独立构造的可辨识参数/位流向量验证映射，显式覆盖LFE插入、bed位序及两对象交换；期望值由规范或独立计算产生。共享obj索引作为整体合同推导记录其依据与假设。

**真实profile证据**：使用可追溯的节目和工具组合，记录实际语法、兼容策略与端到端输出。可取得的已知编码输入/编码记录或独立逐对象参考进一步增强交叉验证。Netflix Open Content的ADM主素材可提供场景来源，具体JOC配对与再分发条款按资产另行登记。[Netflix Open Content](https://opencontent.netflix.com/)

**验收**：

1. 交换两个对象的 PCM 行、交换 metadata 身份、偏移 metadata 时间均会导致检测失败。
2. 对象数量、signal 数量和 bed/ISF/dynamic 分类由明确载体规则解释，每个输出信号具有来源和消费关系。
3. 同一源对象跨帧绑定稳定；重构行数、元数据对象数和源编码 stem 数分别报告。
4. size、zone、snap、screen、divergence、trim 等目标 profile 的必需属性全部消费，或作为 profile 限制明确排除并拒绝相应输入。
5. dialnorm/DRC/object/mix gain 在正确阶段各应用一次，原始编码选项与输出处理记录一致。
6. 分别记录独立规范向量、真实节目回归和可取得的外部参考比较；逐声道/运动误差阈值按相应信号和参考重复性预先校准。原作者stem恢复与厂商renderer等价属于另外的声明范围。

外部解码器的对象数、非零高度和分支消融是有用的差分证据。绑定状态未验证的外部输出只进入诊断对照。ADM renderer 的一致性覆盖共同 ADM 语义；特定厂商 renderer 等价性采用独立证据声明。

**退出条件**：complete_scene以目标规范profile的V4通过、对象PCM和必需metadata完整为门槛；complete_render另需目标renderer的V5通过。必需语义及映射边界均有独立向量覆盖。真实节目兼容与厂商renderer等价分别记录其证据状态；缺少外部参考时保留该项pending。M2的通用场景能力保持独立交付。

## 8. M5：有限范围的 libooa 与 CLI 预览

**产物**：0.x 库版本的 C ABI 预览、`ooa` CLI、安装/链接示例、能力与损失报告、至少两个消费者。建议消费者为离线 C 程序和独立 FFI 宿主；播放器接入随后验证其 transport。

CLI 子命令按实际实现逐项提供：

| 命令方向 | 输入/输出 | 发布条件 |
| --- | --- | --- |
| `capabilities` | 当前构建和后端能力，机器可读报告 | 能力查询与 API 一致 |
| `inspect` | 结构、时间、profile、阶段与原生 metadata 报告 | 允许部分结果，报告明确已知程度 |
| `decode --base` | 真实基础布局 PCM 和处理记录 | V2 通过 |
| `decode --scene` | 流式 PCM 与场景数据 | V3/V4 通过所选 profile |
| `render` | 带具体 speaker layout 的 PCM | 目标 renderer 语义与 V5 通过 |
| `verify` | 版本、语料和预期结果的可复现校验报告 | 明确 reference 与误差配置 |

命令的最终参数由实际数据格式和消费者验证后冻结。核心保留 I/O 中立性，容器读写优先采用成熟库。大型导出采用流式写入，格式选择与最小交换 schema 在实现前定稿。

**验收**：C11编译/链接、FFI调用、输入接受计数、backpressure、immutable frame生命周期、异常与失败恢复、旧/新接口前缀及数组stride、重复旧尺寸输出、pending config ID和EOF组合、宿主trim求交、drain/reset/seek、工作线程性能与内存上限。

首个播放器使用后台解码和后台渲染，音频回调只消费已准备 PCM。设备、插件效果链和实际扬声器测试作为宿主结果记录。OOA 的离线验证保持无声执行。

## 9. M6：C ABI 1 与首个稳定 profile

**产物**：稳定 C ABI、冻结的 supported profile 清单、可复现源码/二进制包、依赖许可与 notices、完整验证报告、迁移与支持政策。

候选的首个 profile 与按下列门槛逐项整理的证据和缺口见[首个稳定 profile](PROFILE.md)。其范围、排除项的返回结果与支持平台已先行冻结，规则见[兼容政策](PROFILE.md#兼容政策)。解析 fuzz、安装包、旧宿主与平台清单的门槛已有证据；尚未满足的是更多编码工具组合、更多状态序列下的资源上限、与商业参考的数值对照，以及稳定 C ABI 本身。

**稳定发布门槛**：

- 指定 profile 的 V1–V6 全部通过；每个排除项对应确定的 unsupported 路径。
- 所有公开方法的所有权、线程资格、状态推进和时间语义有实际消费者验证。
- ASan/UBSan、解析 fuzz 与真实状态序列测试覆盖新增代码；已知崩溃/越界问题完成修复。
- 长流、随机分块、频繁 reset/seek、真实多声道输出与资源上限测试通过。
- 对比报告采用固定的参考版本、对齐/gain 规则、误差阈值和语料哈希，未覆盖工具组合公开列出。
- 安装包中的库、头文件、ABI 和能力清单互相匹配，CI 能从公开源码与可用依赖重复构建。
- 完整支持声明写明标准/profile/工具/布局范围；更广的 Atmos 品牌或全载体兼容声明需相应独立证明。

实时 renderer 资格可以在稳定 ABI 之后单独发布。其门槛包含逐方法分配/锁/I/O 审计、固定最大容量、最坏观测耗时和分位数据、deadline miss/underrun 计数、目标 CPU/OS/编译配置。工作线程吞吐数据单独保留。

## 10. 新格式准入与实施优先级

每个新 adapter 在开始生产实现前提交一份简短的格式范围记录：具体标准版本与 profile、输入边界、参考依赖、许可/分发条件、可用语料、可观测真值、共享模型缺口及第一个消费者。依赖候选、标准分工与当前接入点见[格式生态](ECOSYSTEM.md)。

| 优先级 | 方向 | 首个交付与验收重点 |
| --- | --- | --- |
| P0 | [DTS](formats/dts.md) | 已验证 Core、MA、固定四路高度的输出、降级与显式预卷。[ExSS 内嵌 Core](formats/dts.md#exss-内嵌-core)覆盖构造 19–21 的同步 AU，[多节目选择](formats/dts.md#exss-0-节目选择)支持独立资产和[同频多资产混音](formats/dts.md#exss-0-多资产混音)。[混音前动态范围压缩](formats/dts.md#混音前动态范围压缩)已核对逐帧与分段系数、码流上限和自定义增益。[混音中的 XLL 延迟](formats/dts.md#混音中的-xll-延迟)已验证逐轨兼容播放、切流、跨帧缓冲、预卷和快照回读。[内嵌 Core 分片](formats/dts.md#内嵌-core-分片)已验证同步距离 2、4、8、节目选择、双单声道、容器时间与随机访问。已用[合成向量](../tests/dts_core_alignment.py)逐样本核对跨 AU 的 Core 与 XXCH、XLL 残差及不同同步周期的混音，支持组内结束预卷。[空间呈现](formats/dts.md#内嵌-core-分片)已核对 7.1.4 及逐 AU 的点对象更新。[跨子流节目](formats/dts.md#跨子流节目)已覆盖四个 ExSS、八份资产、逐资产压缩和[替换组](formats/dts.md#xll-替换声道集)。后续验证商业码流的分区、延迟和独立混音参考，研究异频资产与带下混矩阵的替换组。[原生 Core](formats/dts.md#原生-core-与-xll-残差)支持常规帧、[双单声道和终止帧](formats/dts.md#双单声道和终止帧)、全频残差、固定高度与 HD 对象，独立于 DCA。已验证 ADPCM、高频 VQ、64 倍 LFE 残差、[混合精度的分层与并行逆下混](formats/dts.md#分层与并行逆下混)与原生读取器快照。[Core、ES 和 96/24](formats/dts.md#core-文件选轨和跳转)、[带 Core 的 MA 主床与固定 7.1.4](formats/dts.md#带-core-的无损声道床与固定高度)已支持选轨、分片 MP4 和跳转。已验证同一轨道上 48、96、192 kHz 三种呈现的时长和区间读取，以及[从首个无损帧起播](formats/dts.md#从首个无损帧起播)时的跨包历史与容器裁剪。96 kHz 参考合成与 192 kHz 双频带 XLL 已对照独立 WAV。32、44.1 kHz Core 的倍频残差已核对分步重构。[原生 HRA](formats/dts.md#原生-dts-hd-hra) 已验证 XBR、内嵌和外置 XXCH、两级后环绕下混还原、X96 零分配子带、128 倍低频插值及 44.1/48/88.2/96 kHz 区间渲染。[原生 Express](formats/dts.md#原生-dts-express) 支持独立 LBR 的音调、残差和低频合成，已验证四子带时域层及独立立体声的空间增益、成组量化的分段替换、混合采样率下的容器跳转以及 C、Python 和 CLI 的独立节目与[内嵌立体声](formats/dts.md#express-内嵌立体声)选择。下一步验证有明确使用条件的非静音发行流，推进多资产混合、跨声道组的空间增益、多声道下混系数，以授权工具核对 [XXCH 和 X96 源编号](formats/dts.md#后环绕联合编码)及低带第二组绑定，用独立编码器核对 XLL 的跨位宽舍入及多主集合矩阵。已用合成信号验证主矩阵位于连续主组中的任意位置。[独立 XLL](formats/dts.md#原生-xll-主声道床) 已接入 C、Python 和文件 CLI，含初始静音、换流淡入与随机读取。已核对[16 个声道组](formats/dts.md#声道组与位置)、前高 5.1.2 的容器读取与布局冲突。后续用独立发行素材核对切流包序和增益曲线。[UHD XLL 点对象](formats/dts-uhd-objects.md)已有自写信号、逻辑索引、位置和渲染输出对照。已验证逐对象平滑、嵌套对象组、显式对象选择、多对象共用波形的叠加、类型 7 已登记点的停用、恢复和整块元数据位宽判断与手动选择、描述符 17 的直达声、普通及分片 MP4 的选轨、编辑与输出。已核对带检查点的扬声器与固定头位双耳随机访问。已按两种显式公式验证[呈现增益](formats/dts-uhd-objects.md#呈现增益)在扬声器和双耳渲染中的应用。后续补独立编码器样本、类型 7 新点登记、缺省增益推导。[DTS-HD Mode 1 v1](formats/dts.md#dts-hd-mode-1-v1) 已验证双组波形与 7.1.4 床加点对象的混合场景。[HD Objects v1](formats/dts.md#dts-hd-objects-v1) 增加单层 5.1 D0 与双点 D1 Mode 0 的位置估算和跨帧增益。[D0 三分量与 D4 五点](formats/dts.md#lcr-分量与五点混合场景)已通过合成、独立解码与重排预卷测试。[HD 对象容器与随机访问](formats/dts.md#dts-hd-选轨和区间导出)覆盖 MKV、普通和分片 MP4、MOV。已验证[跨 AU 缓冲](formats/dts.md#xll-跨包缓冲)、同速 Core 过渡、对象与高度层的低位拆分、多段裁剪、跨段重复读取及残差预卷。九种扬声器目标已核对[声道床适配](formats/dts.md#适配扬声器布局)与顺序、区间渲染。后续用发行流核对各点混合模式、极区和连续轨迹，继续验证附加控制和跨帧缓冲。 |
| P0 | [DTS-UHD 声道床与声场](formats/dts-uhd-objects.md#声道床与波形顺序) | 已验证显式声道顺序、类型 4 适配矩阵、跨帧增益、REM 系数平滑与输入换绑、混合场景及区间输出。后续用厂商码流和独立 PCM 核对输入顺序、矩阵切换与 B 格式的 W 电平，核实缺省平滑参数。已验证[点声源 REM](formats/dts-uhd-objects.md#三维点对象的矩阵)与位置渲染之间的平滑切换，以及[吸附、排除与两种扩散模式](formats/dts-uhd-objects.md#增强点对象控制)。[径向扩散与画面联动](formats/dts-uhd-objects.md#画面联动与径向扩散)已核对扬声器、双耳与区间渲染。下一步用厂商输出核对吸附边界、扩散增益、屏幕内外定位及距离响应 |
| P0 | [DTS-UHD 对象交互](formats/dts-uhd-objects.md#对象响度与交互控制) | 已验证逐对象响度、增益与角度范围、点群旋转、矩阵与共享波形隔离。下一步用可追溯的编码器和参考输出核对移动边界与混音优先级，验证替换及同类对象响度匹配 |
| P0 | [DTS-UHD 静态参数](formats/dts-uhd-objects.md#呈现响度与动态范围参数) | 已验证 XLL 分包、ACE 内联传输、三档压缩参数、跨同步帧复用和检查点恢复。[播放电平](formats/dts-uhd-objects.md#播放电平)已覆盖目标响度、显式曲线、联动检测、排空与区间读取。后续核对厂商编码器的扩展测量、预设曲线、检测时间常数和配对 PCM |
| P0 | [DTS-UHD XLL 节目选择](formats/dts-uhd-objects.md#选择节目) | 单流多呈现、同一 AP 分块、直接依赖、显式对象掩码、预测帧首次选中对象、录音棚参考信息、[播放中新增点](formats/dts-uhd-objects.md#新点的首次登记)、MP4 目录及随机访问已用合成信号验证。[四倍频双频带](formats/dts-uhd-objects.md#双频带波形重构)已验证裸流、MP4、区间读取和扬声器 PCM。[峰值码率缓冲](formats/dts-uhd-objects.md#峰值码率缓冲)已验证初始静音、预取与跨包恢复。下一步用外部编码器和独立输出核对调度、双频带、分块、依赖掩码、增益及重同步 |
| P0 | [IEC 61937 与设备适配](TRANSPORT_API.md) | 已有独立 C 接口、压缩流封装、按帧交付与离线校验。[兼容 Core 提取](TRANSPORT_API.md#提取兼容-core)已验证节目映射、资产换序、跨 AU 重组和同步字恢复。[Type IV 单突发](TRANSPORT_API.md#dts-hd-type-iv)已核对三种基础时钟、双通道与八通道载波。[DTS-UHD 多突发](TRANSPORT_API.md#dts-uhd-多突发)已核对跨周期重组和原始 AU。待对照独立封装器与接收端，确认独立 ExSS、DTS-UHD 载荷映射和延迟参数。macOS 和 Windows 可查询候选格式。后续实测宿主协商、时钟、接收端解码与切换恢复 |
| P0 | ADM/BW64 | `adm_direct_polar_v1` 提供点对象和 ADM DirectSpeakers 的实际 TrackUID/PCM 绑定、programme、精确块时序、分块与 seek。通过 [C11 宿主接口](HOST_API.md#admbw64-的-c-接口)和实验性 C++ SDK 消费；以独立数值对照、安装迁移和各平台构建结果验收 |
| P0 | 既有格式和接口 | 新依赖组合下保留 JOC 原生 profile、旧 C ABI 和独立宿主行为 |
| P1.1 | IAMF 与 OAR | 已实现原始 IAMF 与 OAR 的 [C 宿主入口](HOST_API.md#iamfoar-的-c-接口)，Linux、macOS 与 Windows 的完整 SDK 均通过迁移后的[独立 C11 安装消费](../tests/installed_iamf_c/README.md)，见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)。ABI 1.5 加入描述符目录与 MP4 中 IAMF 轨的样本表 |
| P1.2 | 耳机渲染 | JOC 可经 7.1.4 虚拟声道床输出双耳。OAR 已提供 48 kHz 双耳输出，块长为 32–16384 样本，位置每块更新一次。通用场景（ADM、HOA、声道床等）经 libear 的虚拟扬声器接到同一双耳渲染器，帧长不限，C、Python 与 ADM 命令行可用，见[双耳输出](rendering.md#双耳输出)。三套嵌入滤波器按名称选择，记录来源、映射与摘要，场景渲染可在播放中切换；其测量来源数据集尚未公开。两条双耳路径接受宿主给出的头部姿态，相邻姿态间插值，每块更新。外部 HRTF/BRIR 数据另行验收 |
| P1.3 | 通用 HOA 场景绑定 | IAMF 场景元素已有原生 OAR 路径，并绑定为通用场景的 HOA 元素（ACN/SN3D，C 与 Python 接口可读出与创建），通用场景渲染器按 BS.2127 的 AllRAD 设计解码到扬声器，双耳输出经虚拟扬声器得到 |
| P1 | S-ADM | 实验性 C++ SDK 已有进程内的帧读取原型，含独立 PCM 的同步合同、状态保持、增量更新和重同步，含局部时间基准与分段帧，见 [S-ADM 帧序列](formats/adm-bw64.md#s-adm-帧序列)；各运输方式逐项增加 |
| P1 | [TrueHD 对象音频](formats/truehd.md) | 六档兼容呈现采样率、48 kHz 第四呈现、八种扬声器目标、双耳与快照、MKV 显式分段、MP4 多段编辑和交错分片已验证。两首发行曲共三轨的源列 PCM 与独立参考一致。后续重点是活动 ISF 与混合床发行样本、独立商业渲染参考、空编辑与重排、在线分片 |
| P1 | [DTS-UHD ACE](formats/dts-uhd.md) | 实验性解码覆盖单流集、44.1/48 kHz、长短窗、全频与低频合成。已核对自写信号和 AndroidX 的帧边界、预卷、十路输出以及普通和分片 MP4 的编码顺序。C 和 Python 已支持预卷、快照、声道绑定及渲染。后续核对掩蔽函数、位分配切换、多对立体声的源顺序和独立参考 PCM |
| P1 | [MPEG-H](formats/mpegh.md)、[AC-4](formats/ac4.md) | 已有帧或包头诊断。接续验证音频载荷、呈现选择、关联元数据和交互 |
| P2 | 实时 MAT 2.0、空间处理 | 需要可核对的 PCM 与对象输入、编码规则和硬件参考。大布局、上混、虚拟化和耳机渲染按各自算法验收 |

P0 先闭合一个完整消费链路。后续方向以可验证的接口和素材推进，成熟 decoder 的目标 PCM 接口与对象信号输出分别验收。

共享模型发生必要变化时先扩展当前有消费者的类型和测试。第三方动态插件 ABI 在出现独立分发需求后再评估。新格式的调查成功、基础解码成功和完整空间呈现成功分别进入支持矩阵。

## 11. 全局验收矩阵

| 主题 | 原型阶段 | 稳定发布阶段 |
| --- | --- | --- |
| 格式识别 | 已知头/字段与反例 | 完整已声明语法、关键工具及真实组合 |
| 音频 | 合成基础/对象输入 | 独立参考、帧数/延迟/gain、真实节目与特征信号 |
| 身份 | 独立规范向量与单/双对象可辨识信号 | bed/object/HOA、LFE/位序与presentation规则，交换故障注入及真实profile回归 |
| 时间 | sample 边界、短轨迹 | rational 大时间轴、跨帧状态、seek/preroll/trim/tail |
| 布局 | 2/6/8/10 独立缓冲 | 每个发布布局的方向、角色、升配/降混与空间属性 |
| 流式 | 任意分块与有限队列 | 长流稳态内存、backpressure、失效 epoch、配置切换 |
| 错误 | 截断/损坏/unsupported | 稳定诊断、恢复边界、资源上限与 fuzz 结果 |
| ABI | 生命周期示例 | 两个消费者、旧二进制、各目标平台兼容 |
| 发布 | 本地可复现报告 | 公开来源、许可清单、构建CI、支持矩阵和迁移文档 |

## 12. 待关闭的设计问题

1. 首个JOC profile的准确工具组合、独立规范向量及真实节目矩阵：以M3/M4分别建立的证据确定。
2. 官方QWIN/Huffman附件已取得；归档其哈希、来源，以及[ETSI软件版权政策](https://www.etsi.org/resources/intellectual-property-rights/)对该附件和实现用途的适用条款与notice，第三方表格许可单独保留。
3. 公共流式场景交换格式：CLI 实际导出消费者形成后，选择成熟容器与最小 metadata schema；保留有损转换报告。
4. 完整 renderer 的共同语义范围：先核实 libear 实际能力，再决定补齐组件或引入其他实现。
5. 实时准备与执行的最终接口：以真实 renderer 的状态、分配和性能测试决定，初期使用工作线程。OAMD 原生渲染器已拆分并通过零分配与逐位等价测试，C 入口已在 ABI 1.6 提供，整体实时资格仍待目标机器的回调测量，见[准备与执行测试](../tests/REALTIME.md)。
6. 平台与 ABI 发布矩阵：macOS arm64 与 Ubuntu 24.04 arm64 的完整 Release SDK 已验证；ABI 1.4 的完整 SDK 在 Linux x64、macOS arm64 与 Windows x64 的 CI 中通过（Linux 另含 ASan/UBSan），默认核心另覆盖 Linux arm64 与 Python 3.9，见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)。Linux CI 另构建只含读取器的配置与只含 ADM 读取的配置，两者都运行 ABI 1.4 宿主的源码与已编译二进制，见[验证记录](VALIDATION.md#abi-14-宿主与最小依赖组合)。首个稳定 profile 的平台清单见[支持平台](PROFILE.md#支持平台)；其余最小依赖组合继续确定。

这些问题各自具有完成阶段和证据门槛。阶段推进以实际交付和测试结果更新，代码量与单个演示输出只作为进度信息。
