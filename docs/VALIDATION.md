# OpenObjectAudio 验证与语料规范

本文定义格式能力的证明条件。验收记录应标明库版本、依赖版本、语料哈希、配置、参考实现、比较方法和未覆盖范围。表中的门槛是验收要求；实现状态由对应测试记录确认。

## ADM/BW64 场景读取与独立 SDK

2026-11-29 的 `adm_direct_polar_v1` 验收覆盖原创 BW64 → 元数据来源 → 轨道绑定 → 精确时间线 → 逐源 PCM → 扬声器输出。库接口和输入范围见 [ADM/BW64](formats/adm-bw64.md)，安装消费见 [ADM C++ SDK](../tests/installed_adm/README.md)。

8 份原创文件使用可辨识的多轨 16/24/32 位整数 PCM、乱序 CHNA、直接 AC/经典 AT 关联、两个 programme、外部节目时码、同定义多源、父自身源与子对象、显式静音、零时长及分数事件。65 组参考由以下三类组成：

- 50 组固定 Python EAR 的完整文件渲染，目标为 0+2+0、0+5+0、0+7+0、2+5+0、4+5+0。
- 8 组自定义 5.1.2/7.1.2 顶侧布局的 polar 组件参考。完整 EAR 对这些自定义布局的其他初始化步骤有限制，组件级结果单独记录。
- 7 组闭式立体声向量。其中一组使用短分数插值时长 `5S88200`，对应 BS.2076-3。原始第 2 版文件用于验证 XML 诊断；正向对照仅将 AXML 和 BW64 内的版本号从 2 改为 3，使用相同的 PCM 和闭式时序参考。

参考固定在 [EBU EAR 提交 5bb17b4](https://github.com/ebu/ebu_adm_renderer/tree/5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3)。脉冲确认完整 EAR 输出的样本对齐和 767 帧尾部补偿；比较按源音频归一化和已声明的呈现长度执行。每组分别运行整块、不规则分块及 seek 后缀，合计 195 次对照、87,866 个 PCM 比较。

| 配置 | ADM 参考对照 | 独立参考最大绝对差 | 其他实际验证 |
| --- | ---: | ---: | --- |
| macOS arm64 / AppleClang 21 / Release | 192 次原件＋3 次第 3 版短分数 | 5.95 × 10⁻⁹ | 完整后端 CTest 38/38，含 Reader 稀疏测试 |
| macOS arm64 / ASan + UBSan | 192 次原件＋3 次第 3 版短分数 | 5.95 × 10⁻⁹ | 完整后端 CTest 38/38 |
| Ubuntu 24.04 arm64 / GCC 13.3 / Release | 192 次原件＋3 次第 3 版短分数 | 5.95 × 10⁻⁹ | 完整后端 CTest 38/38；只读源、无网络运行 |

整块、不规则分块和 seek 后缀的对应 float32 PCM 逐位一致。打开文件后核对原始 AXML、UID、物理轨、CHNA 行、pack 和对象路径；逐帧核对元素与信号的关联和实际源平面 PCM。三个构建配置均验证了 64 组原始合法参考，以及第 3 版短分数文件的 3 种读取方式；相应的第 2 版原件在打开时报告第 56 行的插值时长。最终 macOS 与 Linux Release 的 195 份正向输出逐字节一致。

两个平台的安装套件均整体移动后，由独立 C++ 工程仅使用安装头文件、CMake 包和共享库完成读取、seek、双声道输出及 Reader 销毁后的帧/元数据访问。共存测试在同一进程中调用原版 libadm 0.14.0 与旧 C ABI 1.1，在 ADM 操作和异常前后核对原库解析及 C 帧行为。动态装载记录指向迁移后的 ADM 库和冻结的旧 C 库。独立 C++ 消费为 1/1，共存配置为 2/2，迁移后的 C11/ctypes 消费为 2/2。

资源和恢复验证包含：

- 16,000 个时序块及 128 条共享对象路径全程遍历，每帧 128 个元素共用 1 份源 PCM。macOS 单进程峰值 RSS 为 Release 64.16 MiB、ASan/UBSan 434.83 MiB。计量包含构造与解析输入，调用方只保留当前所需帧。
- 4,294,967,303 帧的真实稀疏 BW64，在超过 32 位的位置取得有区别的尾部样本、正确 `FrameInfo.start_sample`、epoch 和 EOF。macOS 进程峰值为 6.61/32.12 MiB，Linux 也实际完成该读取路径。
- 原创 XML 检查 namespace 隔离、源块身份、重复引用、精确时间、类型化未消费属性、标准描述标签，以及图展开/搜索配额。解算结果区分矛盾、歧义与资源上限。
- 实际 PCM scratch、宿主 streambuf 的 read/seek，以及 PCM 已返回后的构帧分配均进行单次失败注入。真实 `std::bad_alloc` 保持类型；错误保持逻辑位置和 epoch，按对应路径由显式 seek 或自动重定位恢复准确 PCM。
- DirectSpeakers 标签复制在分配前按实际活动项计费，测试恰足与少一字节的预算、重叠/错峰活动和帧独立寿命。

完整 ADM 构建的旧 JOC 回归将五份既有真实素材按 `ooa_room_v1` 渲染到 5.1.4，输出 WAV 与此前冻结基线逐字节相同。C ABI 保持原有单一入口和函数表合同。Windows、Linux x64、完整 ADM 制作 profile、商业 renderer 等价及实时设备输出仍需各自的验证。

## 证据分层

| 层级 | 验证对象 | 可接受证据 | 能力声明范围 |
| --- | --- | --- | --- |
| V1 载体解析 | E-AC-3 AU、子流、长度、时间；EMDF/JOC/OAMD字段 | 公开规范对应条款、自写已知位序列、独立解析结果；截断和损坏输入 | 已覆盖语法及工具组合 |
| V2 基础解码 | 兼容层PCM、声道身份、采样数、增益、延迟 | 已知声道信号、固定基础解码器、独立解码器对照 | 已覆盖E-AC-3声道音频 |
| V3 对象重构 | JOC变换、重构系数、历史状态、对象PCM | 独立公式/向量、已知编码素材、重构分支消融、参考重构数据 | 已验证的JOC重构profile |
| V4 语义绑定 | 重构行、OAMD对象、bed/LFE身份、时间区间 | 规范合同推导与独立可辨识参数/位流向量；真实编码记录或独立逐对象输出作为额外对照；身份/时间故障注入 | 明确规范profile内的绑定，真实兼容和外部等价分别记录 |
| V5 空间渲染 | 位置、运动、增益及已支持空间属性 | 可计算合成场景、独立renderer、约定布局的逐声道参考PCM | 已验证属性与扬声器几何 |
| V6 宿主生命周期 | chunk、drain、reset、seek、取消、格式切换、实际缓冲 | 同一流不同切分/调用序列的一致性、时序与内存检查 | 经过验证的宿主协议 |

每个层级独立报告 `passed / failed / pending / not_applicable`，并附证据标识和证明范围（独立规范向量、真实profile回归或外部等价对照）。JOC标记、对象数量、动态坐标和高度声道能量分别证明其直接观察项。V4通过需要能够区分对象身份；V5通过需要能够区分位置和时间。JOC有损重构的比较对象采用解码语义允许的信号与误差范围，原始stems仅作为已知编码输入。

## 语料与使用条件

语料分为自写合成素材、授权公开素材和受本地许可约束的外部素材。仓库保存生成器、小型自写向量、许可明确的元数据及manifest；外部电影、音乐、完整媒体、下载缓存与参考PCM保存在独立语料目录。

截至2026-11-28，优先来源如下。

| 来源 | 当前可核验事实 | 适合用途 | 使用与证明边界 |
| --- | --- | --- | --- |
| 自写PCM/场景与位流向量 | 输入波形、对象身份和每个事件由测试作者确定 | 路由、增益、插值、边界解析、流式一致性 | 编码器生成的普通E-AC-3覆盖V2；有效JOC需相应编码链 |
| [Netflix Open Content](https://opencontent.netflix.com/) | 官方声明CC BY 4.0；Sol Levante提供ADM/DAMF，Nocturne提供ADM WAV，Meridian提供Atmos BWAV ADM | 场景读取、对象运动和渲染的真实节目覆盖 | 保存具体资产许可与署名；配对JOC需保存编码器版本、选项、输入/输出哈希 |
| [Apple HLS Examples](https://developer.apple.com/streaming/examples/) | Advanced stream公开列出Atmos | 真实HLS、容器、E-AC-3 JOC兼容性；回归已知限制 | 页面可访问性与媒体再分发权分别记录；当前保留外部本地语料，redistribution=unknown |
| [Dolby Online Delivery Kit](https://ott.dolby.com/OnDelKits/DDP/Dolby_Digital_Plus_Online_Delivery_Kit_v1.4.1/Start_Here.html) | 官方提供本地下载/在线测试信号和测试说明 | 声道识别、复用与基础解码；逐文件确认JOC内容 | 先保存该版本实际使用条款；将确认后的文件登记为本地外部语料 |
| [EBU ADM Renderer测试素材入口](https://github.com/ebu/ebu_adm_renderer/blob/master/README.md#test-files) | 作者列出EBU与S3A素材入口 | ADM场景与renderer比较 | 每项资产单独核验许可；软件许可证与音视频资产许可分别记录 |

当前公开检索提供了许可清楚的ADM主素材入口。规范语义验证可先依据公开对象essence/metadata合同建立独立向量，并覆盖共享对象索引的推导、LFE bypass/插入、bed位序和定时更新。精确配对的开放JOC码流、编码记录和独立对象输出可进一步扩充真实profile与跨实现证据。可用公开/授权编码链或已有合法参考输出与自写定位场景、获授权ADM共同登记来源。商业参考作为可选对照，其访问与输出证据尚未具备时保持该对照项pending。

已有Apple样本快照的拼接MP4 SHA-256为 `4dd4ea2a3611ce543f59829c96a8bdefa740164bb66903f859c5f7826f57bf9a`。外部OpenJOC `26bc4ea8db0360b715ea7c70027024c30acdefe8` 在该样本上产生8/10声道PCM和非零高度贡献，同时严格ADM导出仍因verified binding unresolved失败。该记录可复用为外部实现的回归输入和限制案例；其该样本verified binding状态保持pending。OOA按自身规范向量与实际profile结果判断V4，外部项目policy与标准合同分别登记。

## 独立参考与比较

| 参考 | 适合验证 | 独立性要求 |
| --- | --- | --- |
| 公开标准公式与自写解析向量 | 字段、量化、时间、增益、几何不变量 | 期望值由规范或单独计算得出 |
| FFmpeg和可用的系统E-AC-3解码器 | V2兼容层的PCM和布局 | 若FFmpeg是被测依赖，其CLI只提供接入一致性；增加另一实现作独立对照 |
| [EBU ADM Renderer](https://github.com/ebu/ebu_adm_renderer) / [ITU-R BS.2127](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I) | 约定ADM语义的V5参考 | 固定版本、布局和共同支持的属性；OAMD到ADM转换另行验证 |
| OpenJOC等公开作者实现 | JOC/OAMD差分诊断与覆盖线索 | 记录其绑定状态、profile和已知限制；沿用其算法时视作同源验证 |
| [ETSI TS 103 491](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=74) | DTS-UHD 语法、节目测量及显式压缩曲线 | 独立构造码字与期望波形。[OOA 电平策略](formats/dts-uhd-objects.md#联动增益算法)另列算法约定 |
| [DTS:X Encoder Suite 与 MediaPlayer](https://dts.com/insights/new-dtsx-tools-for-content-professionals/) | 厂商编码与播放质检候选 | 逐版本确认输入 profile、布局、呈现和 DRC 设置。逐样本验证需要可复现的离线 PCM 或厂商测试向量，记录声道顺序、延迟、处理开关和文件摘要。DTS-UHD 显式曲线的厂商对照待验证 |
| [Dolby Reference Player](https://professionalsupport.dolby.com/s/dolby-reference-player?language=en_US) 或合法参考SDK | 载体与目标speaker render的外部对照 | 记录受支持的版本、配置、输出路径及许可；官方页面确认CLI和指定布局渲染，PCM离线导出命令需实际安装文档确认 |

EAR的[软件许可证](https://github.com/ebu/ebu_adm_renderer/blob/master/LICENSE)为BSD-3-Clause-Clear；它提供ADM renderer参考。Dolby renderer语义、JOC对象映射与EAR之间的对应关系属于额外证明任务。

比较时先固定采样率、声道身份/几何、dialnorm/DRC、重采样、trim和延迟。记录全局延迟与增益，随后比较逐声道峰值误差、RMS误差、相关性、输出长度和对象事件偏移。采用一个已知或独立测得的对齐值；保留未经对齐的原始指标，防止逐窗口重新对齐掩盖时间错误。跨实现误差门槛需按所用编码工具与参考重复性校准，再固定到测试配置。未校准门槛的结果归为测量记录。

## 最小可辨识语料矩阵

- 基础音频：静音、脉冲、各声道独立音调、不同频段与电平；立体声和5.1；已支持采样率、AU block count、两个可辨识独立节目选择与dependent substream；dialnorm、DRC与声道映射变化。
- 重构：按已支持profile覆盖重构工具、频带边界、参数复用、首帧、连续帧和尾部；使用能够隔离一个工具影响的输入，并增加真实编码组合。
- 绑定：独立规范向量至少含两个不同频率或时段标记的对象，分别位于相反方向；交换对象ID、交换PCM行、偏移metadata事件均触发失败。JOC/OAMD索引合同、bed位序、LFE插入、ISF/动态类别与时间分别验证，推导假设随向量保存；额外叠加基础downmix、按同名speaker label误取基础PCM作bed的故障注入同样触发失败。
- 运动：前后/左右/上下轨迹、跨AU更新、子帧更新、静止后启动；比较预期更新时间、轨迹方向、过渡连续性。对size、spread、zone、snap等属性逐项声明能力。
- 空间上下文：保持PCM和原生坐标一致，变更已支持的目标screen context得到预期结果；source reference与target context、nominal与actual几何分别核验，必要上下文缺失时拒绝。
- 错误输入：关键字段截断、长度越界、子流缺失、不支持profile、CRC损坏和EOF残片；每种输入对应稳定类别与恢复策略。
- EMDF出口：覆盖auxdata及audblk skipfld的实际支持范围，源bit定位与归一payload独立重提取一致，hook前后基础PCM保持一致。

合成场景和真实编码各承担一部分覆盖。一个节目可覆盖多个工具，却很难单独证明行与对象的对应；对象数量相等只构成结构条件。

## 真实2/6/8/10声道验收

布局以有序speaker ID和几何定义。2对应stereo，6对应5.1，8对应5.1.2，10对应7.1.2；具体侧/后/高度位置由布局定义确定。主声道LFE归属、height位置与实际缓冲顺序一起进入报告。

1. 输出缓冲容量和stride按真实声道数计算，逐声道写入独立标记；检查每一路、边界guard及输出有效样本数。
2. 对每个speaker位置送入已知单对象，比较该布局的预期分配；5.1.2和7.1.2分别覆盖左右高度与侧/后方辨别。
3. 记录完整声道脉冲响应、增益和能量流向。缺少源贡献时，静音可以是正确结果；存在定位贡献时，目标方向必须能由信号区分。
4. 对2→6/8/10、6→2和多对象→2/6/8/10运行升配/降混测试；固定中心、环绕与LFE策略及总电平边界。
5. 交换左右、交换侧/后、把所有height置零、把同一PCM复制到height的故障注入应触发对应断言。此类验收检查真实信号逻辑。

上述步骤为离线PCM验收。物理设备通道协商、驱动、扬声器接线和听音验收由宿主单独记录。

## 流式与宿主验收

同一输入以完整AU、单字节、跨同步字/长度字段/metadata边界、固定随机种子分块送入。相同初始状态、配置与结束策略下，PCM、metadata事件和诊断应一致。对backpressure检查已消费字节数，保证重试既无丢失也无重复。

EOF执行drain并分别报告codec已知区间、内容长度已知程度、codec尾部和渲染尾部；缺失末尾字段归类为truncated。同一压缩输入与PTS采用两个容器裁剪视图时，核心PCM一致，宿主经源sample映射求交后分别得到预期长度。preroll/padding仍进入DSP历史，raw内容终点缺少证据时保持unknown。

首次与后续配置均测试receive→CONFIG_CHANGED→pending_config→按类型化信息创建renderer→accept_config(config_id,epoch)→新帧。组合EOF先到、队列背压、重复finish、连续两次配置变化，确认input_closed保留直至END；错误config_id保持pending数据与view有效。

reset后同一流须与新建session结果一致，同时验证全部解码选项。seek从合法恢复点预解码，校验metadata和滤波历史；取消后旧epoch的播放资格失效，已移交frame在最后release前仍可读。配置切换在边界报告采样率、呈现、必要语义及容量。

失败注入在实际分配/后端边界执行：decoder数据路径失败进入Error；renderer完整预检失败保持状态，执行中失败的本次全块PCM弃用并进入Error；reset后再处理与新建实例一致。旧尺寸输出对象连续查询、可扩展数组stride、跨decoder销毁的frame生命周期进入ABI验收。

内存安全测试覆盖有界输入与真实长度字段，使用ASan/UBSan。性能报告同时列出离线吞吐、每AU分位耗时、峰值内存、队列上限和取消响应；平均吞吐与实时回调资格分别验收。OAMD 原生渲染的回调测量、各项字段和复测命令见[准备与执行测试](../tests/REALTIME.md)，其中 CI 的数字只作参考。

## 解析 fuzz

[`tests/fuzz`](../tests/fuzz/README.md)为每个处理不可信字节的解析入口建立一个独立目标：E-AC-3 AU 组帧（严格读取与增量组帧逐帧对照）、EMDF 容器链、OAMD、JOC（解码后接重构）、IAMF OBU 与描述符、MP4 中的 IAMF、BW64/RF64 容器，以及 ADM 元数据与 CHNA 的绑定。目标除捕获内存错误外，还检查解析合同：失败不消费输入、返回的区间落在给定位范围内、成功结果满足各自的结构上限、前缀与完整输入的结论一致、读取请求不越过文件末尾。ADM 两个目标只接受 `AdmReaderError` 作为拒绝。

每个测试构建都以重放入口编译这些目标，CTest 用 `ooa.fuzz.seeds` 从仓库自带样本和测试夹具生成种子，再把种子与 `tests/fuzz/regressions/` 中保存的最小复现各运行一次，因而现有各平台工作流和 sanitizer 构建都会重放它们。覆盖引导的运行使用 Clang、libFuzzer 与 ASan/UBSan，由[手动触发的工作流](../.github/workflows/fuzz.yml)在 GitHub 托管的一次性 runner 上按每个目标的限定时间执行；语料保存在 Actions 缓存中，崩溃输入经最小化后以 base64 写入日志，修复时连同修复一起加入回归目录。

2026-12-13 在 fork 上运行（[49125592246](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49125592246)，Ubuntu 24.04 x64，目标代码与 `tests/fuzz` 当前内容相同），8 个目标各 300 秒，没有失败，CTest 重放 10/10。各目标的执行次数：`access_unit` 3,064,862，`emdf` 7,259,734，`oamd` 1,555,970，`joc` 750,227，`iamf_obu` 6,802,750，`iamf_mp4` 101,264，`adm_bw64` 1,830,119，`adm_axml` 1,682,596。此前的第一次运行在 `access_unit` 目标中找到一个由块数不同的同步帧组构成的访问单元：解析器按设计接受它，是目标的检查写错，检查改为各组块数之和为 6，输入保存为 `tests/fuzz/regressions/access_unit/mixed-block-groups.bin`。这次运行没有发现解析器缺陷。运行是手动触发的限时运行，没有持续调度。

## 持续流与安装平台记录

[`ooa.stream_lifetime`](../tests/STREAM_LIFETIME.md)以自写 48 kHz、cfg0、双顶后床素材验证连续 JOC 序号回绕、四种真实输出布局、完整排空后的 decoder/renderer reset，以及会话销毁后仍由宿主持有的帧。默认 CTest 每周期 32 个 AU；显式参数可扩展同一流程。[`ooa.adm_lifetime`](../tests/STREAM_LIFETIME.md#admbw64)以内存中生成的 BW64 验证 ADM 读取器与场景渲染器的反复 seek、读取失败后的恢复、节目切换和持有帧；[`ooa.iamf_lifetime`](../tests/STREAM_LIFETIME.md#iamf)以生成的 LPCM 码流验证 IAMF 读取器与 OAR 渲染器的 reset、损坏 OBU 后的恢复、呈现切换和持有帧。两项均逐样本对照重读结果，显式参数可扩展为长测。

2026-11-28 在 macOS arm64、AppleClang 21 上，两次 Release 运行各完成 32,768 AU × 4 个周期，五个场景/PCM 摘要一致。每周期对应 1,048.576 秒源音频，跨越 33 次序号回绕；单次运行的实际耗时约 32 秒。各周期第 1,000、8,192、16,384、24,576、32,768 AU 的 RSS 与物理内存测点分别保持水平。首个 reset 前后的阶跃为 96 或 112 KiB，第二次 reset 后的稳态与前轮一致。进程快照包含分配器缓存与宿主缓冲，帧释放后的对象回收归因仍需独立测量。ASan/UBSan 另完成 2,048 AU × 4 个周期。

| 平台与构建 | 实际验证范围 |
| --- | --- |
| macOS arm64，完整后端 | Release 和 ASan/UBSan 均通过 30 项 CTest；上述持续流与独立安装 SDK 消费 |
| Linux arm64，Ubuntu 24.04 容器，GCC 13.3 | 完整 Release 构建通过 30 项 CTest，包含固定 FFmpeg、KISS FFT、libear、JOC/ISF 标准表及 CLI；最小构建通过 14 项 CTest。完整/最小 SDK 分别通过迁移后的 2 项 C11／ctypes 安装测试 |

Linux 验证在禁止联网的运行容器内完成，源目录只读；依赖由相同固定归档和现有构建工具生成。完整安装 SDK 另挂载到含空格的新路径，容器未挂载生产构建和依赖前缀。CLI 和 C11 示例运行成功，动态加载记录指向新 SDK 目录。安装测试明确使用 C11 标准，ctypes 加载导入目标的实际共享库；macOS 的完整与最小安装前缀也通过相同两项测试。

五份已有外部 JOC 素材在 Linux CLI 中使用 `ooa-room-v1` 渲染到 5.1.4，每路样本数与使用相同源码及依赖版本的最终 macOS SDK 当次输出相同。逐样本比较保持原始对齐、增益和通道顺序，结果如下；RMS 列为各通道 RMS 误差的最大值。

| 素材 | 每路样本数 | 最大绝对差 | 最大通道 RMS 差 |
| --- | ---: | ---: | ---: |
| Apple 完整 E-AC-3 样本 | 4,725,888 | 8.941e−8 | 2.629e−9 |
| ICL DEE 514 | 99,200 | 1.490e−7 | 1.150e−8 |
| ICL DEE 714 | 60,800 | 1.192e−7 | 5.955e−9 |
| ICL DEE 916 | 79,232 | 1.490e−7 | 5.796e−9 |
| cfg4 512 样本 | 39,296 | 2.235e−8 | 3.894e−9 |

每份输出具有 10 个独立 PCM 平面。该对照测量同一实现跨平台/编译器的数值差异；跨实现误差预算与商业 renderer 等价性继续按独立参考验收。

[安装消费工程](../tests/installed/README.md)复用现有 C 与 ctypes 行为测试。[基础工作流](../.github/workflows/core.yml)在 Ubuntu x64、Ubuntu arm64 和 macOS 标签上构建默认核心、执行测试、迁移安装目录后运行 SDK 消费测试。工作流中的命令已在本地 macOS arm64 和 Linux arm64 实际通过；[GitHub Actions 的 45d541a 运行](https://github.com/SamKuler/OpenObjectAudio/actions/runs/46157846440)已在 Ubuntu x64、Ubuntu arm64 与 macOS 三个任务中通过默认核心和迁移安装消费测试。Linux x64 完整后端的 Release 与 ASan/UBSan 结果见 [SDK 构建入口](#linux-x64-完整后端)。Linux arm64 sanitizer、其他架构、Windows 和跨平台内存趋势继续独立验证。

## ABI 1.6 原生耳机与扬声器计划

2026-12-14，macOS arm64、Apple Clang 21。输入为仓库自写的 `tests/c_api_room.ec3`，完整重构包含顶后声道床。以两种方式生成耳机 PCM，第一种在原生 renderer 内以 7.1.4 馈入双耳滤波器，第二种按扬声器角色从 7.1.4 PCM 重建具名床后使用场景双耳接口。两者共用 liboar，覆盖信号来源、路由和时间对齐。商业渲染等价性需要独立参考。

| 验证 | 结果 |
| --- | --- |
| [Python 双耳](../tests/python_wrapper_tests.py) | 四个原生算法、三套滤波器、32/256/1024/16384 样本块长的 48 组对照含尾音逐字节相同 |
| [CLI](../tests/cli_tests.py) | 单 AU、连续双 AU 在三套滤波器下均与独立写入 ADM 轨的相同信号逐样本一致。默认滤波块延迟 255 样本，单 AU 裸流按解码范围导出 2688 样本，连续双 AU 为 4224 样本。容器另按编辑区间裁剪 |
| [虚拟扬声器](../tests/scene_binaural_tests.cpp) | 分别激励 12 个角色，对照逆序输入、负时钟、有效区间、头部姿态、切换滤波器与排空 |
| [C 计划执行](../tests/oamd_plan_c_api_tests.cpp) | 六种布局、普通帧和尾帧、平面和交错共 24 个输出逐位等于同步渲染，短缓冲与错误步长保持输出。执行线程的普通 C++ 分配与释放计数均为零 |

旧宿主的函数表协商、换库、帧释放和失败恢复见 [ABI 验收](ABI_ACCEPTANCE.md)。资源观测见[长流测试](../tests/STREAM_LIFETIME.md)，回调周期实测见[执行测试](../tests/REALTIME.md)。

## 播放宿主

[`tests/player_host.c`](../tests/player_host.c) 只用 `ooa/ooa.h` 完成播放器的操作：以 `access_unit_probe` 建立访问单元索引并列出节目，把节目 0 播放到 5.1.4，seek（0–4 个单元的预滚动），切换到 9.1.6（新渲染器先渲染 0–4 个保留帧并丢弃其输出），最后排空。每项结果都与整段连续播放逐样本比较。构建树中的 `ooa.player_host` 与迁移后安装目录中的 `ooa.installed_player` 运行自写流：`c_api_room.ec3` 的单个访问单元重复 48 次，JOC 序号连续；`ooa.player_host_configurations` 让序号在第 16、32 份重新开始，共三个配置。两个完整 SDK 工作流另在 Dolby Encoding Engine 编码的 `dee_joc_916.ec3`（50 个单元）上运行宿主。

重启后的差异分三部分：解码信号、渲染器的 OAMD 增益斜坡，以及更新沿用的前驱属性（[规则](HOST_API.md#访问单元seek-与目标切换)）。两份素材每个单元都重新编码所用属性，每次 seek 后缺少前驱的帧都是 0，所以下面只涉及前两部分。下表中的“保留比例”由宿主从所渲染帧的更新视图算出，即冷启动增益差异的剩余比例：每个在上一斜坡（D + 1 个样本）走过 k 个样本时开始的更新乘以 1 − k/(D + 1)，所问样本所在的斜坡再按其进度（含该样本）计入；斜坡在最后一个样本处到达目标，此后为零。两份素材的更新如下：

| 素材 | 更新数 | 斜坡长度（样本） | 更新间隔（样本） | 在上一斜坡到达目标前开始的更新 |
| --- | ---: | ---: | ---: | ---: |
| 自写流 | 48 | 0 | 1536 | 0 |
| DEE 9.1.6 | 50 | 1536 | 1536 | 49 |

宿主只导出各帧的 codec 有效样本，比较前要求两份输出在约定区间内每个样本恰好写入一次，且各自的区间外没有写入。在 DEE 素材上，丢头、丢尾、中间空洞、重复写入与区间外写入五个负对照分别在第 0、76,799、38,400、25,600 与 −1 个样本处被拒绝。

两份素材以 1、7、4096 字节分块送入时，输出都与一次送入整个文件逐样本相同，覆盖全部 76,800 个（DEE）有效样本。

seek 的目标为第 1、2、3 个单元、全长的 1/3 与 1/2 处，以及倒数第 5 个单元（DEE 素材为第 16、25、45 个，自写流为第 16、24、43 个）。“相同于”一列从重启点起算，即预滚动的第一个单元起点。重启点恰为文件开头的情形与连续播放相同，下表不计入。DEE 9.1.6 的结果如下：

| 预滚动单元 | 目标之后的最大差异 | 解码信号相同于 | 保留比例 | 输出相同于 |
| ---: | --- | --- | ---: | --- |
| 0 | 0.181–0.581 | 831–1470 | 0.999 | 4485–4592 |
| 1 | 1.18e-4–3.17e-4 | 831–1463 | 6.50e-4 | 4485–4592 |
| 2 | 1.19e-7–2.09e-7 | 831–1471 | 4.23e-7 | 4485–4592 |
| 3 | 0 | 1337–1471 | 2.75e-10 | 4592 |
| 4 | 0 | 859–1471 | 1.79e-13 | 4592 |

自写流没有斜坡，保留比例为零：不预滚动时目标之后的最大差异为 0.147–0.151，解码信号与输出都在重启后 1471 个样本处与连续播放相同；预滚动 1 个单元起逐样本相同。两份素材的解码信号都在重启后至多 1471 个样本内相同，不到一个单元（1536 个样本）。宿主要求这一点，并要求输出在解码信号相同、且斜坡完成之后与连续播放相同。DEE 素材的每个更新恰在上一斜坡到达目标的样本开始，差异每次只乘以 1/1537，输出在重启后约三个更新处才相同，所以需要 3 个单元的预滚动。

在第 38,719 个样本切换目标（DEE 9.1.6）：

| 先渲染的保留帧 | 切换后的最大差异 | 保留比例 | 切换后输出相同于（样本） |
| ---: | --- | ---: | ---: |
| 0 | 0.256 | 0.792 | 4166 |
| 1 | 1.67e-4 | 5.15e-4 | 2630 |
| 2 | 1.19e-7 | 3.35e-7 | 1094 |
| 3 | 0 | 2.18e-10 | 0 |
| 4 | 0 | 1.42e-13 | 0 |

切换点位于一个斜坡中途，该斜坡余下的部分计入后保留比例为 0.792；每多保留 1 帧，比例乘以 1/1537 ≈ 6.51e-4。保留 1 帧时，差异 0.256 × 6.51e-4 = 1.666e-4，实测为 1.665e-4。保留 2 帧时预测为 1.08e-7，实测 1.19e-7，即 1.0 附近 float32 的一个最小单位。保留 3 帧后的差异低于 float32 的分辨率，输出逐样本相同。自写流在第 37,823 个样本切换，不送入旧帧即逐样本相同。

宿主据此按素材检查：自写流（CTest）要求预滚动 1 个单元、不送入旧帧即相同（`--seek-exact 1 --switch-exact 0`），DEE 素材要求 3 个单元与 3 个保留帧（`--seek-exact 3 --switch-exact 3`）。同一 decoder 与 renderer 上的 200 次 seek 与 reset 循环（预滚动 2 个单元）每次输出都相同。这一结果与连续播放的差异，自写流为 0（959 个样本），DEE 素材为 7.45e-8（319 个样本）。比较窗口由输入确定，不取自循环本身的输出：各轮送入第 k − 2 至 k + 1 个单元且不调用 finish，第 k + 1 个单元的首个同步帧使第 k 个单元完整，窗口止于连续播放中第 k 个单元各帧的末尾；各轮都只剩一个样本的负对照在第二个样本处被拒绝，而从首轮输出反推的窗口会接受它。

自写流的 JOC 序号在第 16、32 份重新开始时（`ooa.player_host_configurations`），宿主确认三个配置，后两个分别用 epoch 2、3，按当前 epoch 确认被拒绝；渲染器随之以新 epoch reset。连续播放的有效输出覆盖全部 73,728 个样本，各帧只写一次：旧配置尾部的有效部分止于重启点，新配置从重启点开始。seek（目标含第 16 个单元，即第一次重启处）在预滚动 1 个单元起与连续播放逐样本相同，每次 seek 后缺少前驱的帧都是 0。在第一次重启后一个单元处（第 27,071 个样本）切换目标时，宿主只保留新配置的 2 帧：要求 3、4 帧时实际送入 2 帧，输出与连续渲染逐样本相同。

按 ABI 1.1 头文件（[`tests/abi/1.1`](../tests/abi/1.1/ooa/ooa.h)）编译的 C API 测试在当前库上运行，覆盖构建树中的 `ooa.c_api_abi_1_1` 与安装目录中的 `ooa.installed_c_api_abi_1_1`。

| 平台与配置 | 结果 | 运行 |
| --- | --- | --- |
| Linux x64 完整 SDK，release（Unix Makefiles、Ninja Multi-Config）与 sanitize（ASan/UBSan） | 50/50 CTest（含 `ooa.player_host`、`ooa.player_host_configurations`、`ooa.c_api_abi_1_1`），安装消费 5/5（含 `ooa.installed_player`、`ooa.installed_c_api_abi_1_1`）；三个任务都在 DEE 素材上运行宿主，表格相同 | fork [47363646844](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/47363646844) |
| Windows x64 完整 SDK，MSVC，Visual Studio 生成器 | 48/48 CTest，安装消费 5/5；两份素材与两次重启的宿主表格与 Linux 逐行相同 | fork [47363656329](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/47363656329) |

## 独立节目选择验证

E-AC-3 后端的自写八节目 AU 使用可辨识的直写 mantissa 信号。默认 ID 0 与显式 ID 0、1、7 的 PCM 分别同对应单节目信号逐样本一致；私有 FFmpeg 观察器另覆盖 ID 1…7 连续三组的音频与原始身份。所选 dependent 的声道替换、增益和连续 overlap，与独立节目对照验证。未选节目改变声道配置、增加合法 dependent 或出现坏 CRC 时，所选结果保持一致；结构错误与所选音频错误分别触发相应诊断。

会话测试覆盖分块及混合字节序、负 PTS/DTS 和组间时标跳变、配置确认、EOF、reset，以及所选 JOC/OAMD/type-A 元数据与滤波尾部的归属。固定后端的 dither 以原始编码字节初始化；跨节目隔离测试保持所选 ID 和字节不变，替换未选节目后比较 PCM 与元数据。安装后的 C11 消费者验证非零节目解码和旧配置前缀默认选择 ID 0。

2026-11-28，macOS arm64 Release、ASan/UBSan 与 Linux arm64 Release 的完整构建各通过 30 项 CTest，各安装 SDK 通过 2 项 C11／ctypes 消费测试。上述五份真实素材在新 macOS SDK 中以默认 ID 0、`ooa-room-v1`、5.1.4 渲染，WAVE 文件与节目选择改动前的冻结 SDK 输出逐字节相同。多节目功能的输入来自自写合成素材，真实多节目编码兼容仍需扩展语料。

## 文件工具的节目选择

`inspect`、`decode` 和 `render` 的 `--programme` 使用自写八节目短时间组验证：默认与显式 ID 0 一致，ID 1 和 7 的完整 PCM 对应预定幅度，源字节位置与各节目同步帧一致。双轨 MP4 的实际 `dec3` 描述与两个节目匹配，选轨和节目 ID 独立组合；96 kHz 容器时间基下，裁剪后的 PCM 与所选裸流的预期切片逐字节一致。Matroska 的独立、未使用 lacing 的块验证短组 PTS 跳变与首尾裁剪。所选原生 JOC 场景同时验证对象 PCM 和 5.1 渲染，并替换未选节目的音频及元数据，确认所选结果保持一致。

无效参数在媒体 I/O 前失败；节目在后续 AU 缺席时保留此前发布的输出文件，暂存文件被回收。stdout 检查输出保留错误发生前已经交付的记录。节目选择加入六项行为测试，与下述块级裁剪用例一起执行。

### Matroska Block 级裁剪

固定 FFmpeg 的私有 opt-in 解复用选项通过 packet 字典保留原始有符号 `DiscardPadding` 纳秒值。默认 FFmpeg 路径保持原行为。OOA 按选定轨的 Block 位置收齐全部 lace，再用实际主同步帧的样本数和采样率分配裁剪。通用 CodecDelay 与块级裁剪分别推进，输出取各自可见区间的交集。

自写样本覆盖 fixed-size、Xiph、EBML 三种 lacing。一个 Block 包含两个各为 1536 样本的 AU，48 kHz 下正负 1 ms 裁剪均导出 3024 个样本；跨越一个 lace 的裁剪、整块裁空、相邻 Block 的相同裁剪值，以及 CodecDelay 与正负裁剪组合均与裸流预期 PCM 切片逐字节比较。非首节目另核对独立源身份、各包 PTS 和字节坐标。超过 Block 的裁剪及会在旧 32 位字段回卷的大纳秒值返回错误，失败时保留已有输出文件。

块级裁剪阶段的 CLI 套件包含 31 项行为测试，另保留独立生成的 23 份合法样本 PCM 对照与 4 份超界样本的诊断。完整 Block 与完整同步帧分别约束队列释放和 EOF；WAVE 跨包同步帧、其他容器编辑区间及节目选择的既有回归继续执行。

## 多 dependent 基础 PCM

自写信号以 I5.1、D0 后置一对和 D1 中置替换验证连续重叠、异步短窗、各源 dialnorm，以及最后 dependent 的轻/重动态增益。末端动态范围词的逐块更新与沿用按独立声源的同一选项比较。分别改变 D0 与 D1 的噪声输入后，其他来源的原字节及 PCM 保持一致。

最大组合为 I + D0…D7。紧凑帧和每帧填充到 4096 字节的组合均形成 16 个真实、非零、具名位置；按原生传输映射进行新增或替换，并逐平面对照独立编码源。末端 CRC、元数据或回调失败验证整个时间组及所在 AU 的输出原子性。两个 dependent 争用位置、多 dependent 双单声道、超过 16 个最终位置及不合规的增益标记分别验证诊断。

宿主测试覆盖最终声道集合相同而来源映射变化的配置确认、末 dependent 的真实 JOC/OAMD 载荷归属、EOF 和 reset。第 32 项 CLI 测试使用所选 I1+D0…D7，导出 16 × 3072 个 float32 样本，共 196,608 字节，与九路独立声源的参考逐字节相等；双轨 Matroska 的第二轨与同一裸流输出一致。新增多 dependent 的依据来自自写合成素材。五份既有真实 JOC 素材用于默认节目、旧布局与原生渲染回归，分别记录其实际覆盖范围。

跨源隐含语法状态另有独立反例：LFE 长窗与无 dither、mono 的无耦合状态、LFE delta 位分配，以及非立体声耦合的相位使用。延后首次启用 CPL/SPX 的隐式标准频带与显式同表输出逐样本一致；块内显式更新的非默认频带在后续省略字段时继续保留。私有 FFmpeg 上下文 flush 保留配置选项并清空音频历史。耦合 AC-3 双正弦素材及精确生成配方随测试源码保存。

2026-11-28 的修订构建在 macOS arm64 Release、ASan/UBSan 和 Linux arm64 Release 各通过 30 项核心 CTest及 2 项独立安装 C11／ctypes 消费测试，CLI 套件为 32 项。五份既有 JOC 素材使用修订 macOS SDK、`ooa-room-v1`、5.1.4 完整渲染，WAVE 与之前冻结 SDK 的输出逐字节相同。上述证据分别覆盖合成多 dependent 信号和已知真实素材回归。

## ISF reference v1 的工程合同验证

算法 ID 3 的固定 5.1.4 参考残差定义见[profile 文档](rendering-isf-reference.md)。六种输入格式与六种目标的 486 个独立矩阵行对照，最大绝对误差为 `2.77556e−16`。五种 JOC 可绑定格式经过 QMF/JOC、绑定及 renderer 的 30 组 PCM 对照，最大绝对误差为 `8.48931e−8`；30 槽格式保持矩阵层范围。

自写 OAMD 字节与解析后配置的控制向量覆盖 stereo centre、非恒定 trim、分层 balance、适用的 warp、正 centre gain、逐槽豁免与源 gain。强衰减的极性翻转峰值为 `0.0388791`；跨环相消中，两个槽位对输出的单项贡献峰值约为 `0.0604118`，相加后峰值为 `8.36863e−9`。组合控制的测量 PCM 能量与对应恒定 height 对照之比为 `0.00876107…1.28466`，与算法公开的非单调边界一致。

默认、禁用和整环恒定增益对照旧 profile，目标及输入表排列、D+1 ramp 过零、负前卷、257/1536 切片与 reset 分别检验。独立审查另随机排列目标表与参考表，在创建后覆写并释放其来源缓冲，验证 18,711 条 stereo 行，最大误差 `2.498e−16`。

C11 消费者通过真实合成 E-AC-3/JOC ISF 帧选择 ID 3，逐样本验证 centre −6 dB 控制，最大绝对误差为 `9.72e−9`。同一帧在默认 v2 使用中性矩阵，在 room-v1 返回对应控制诊断。旧头编译的消费者加载新库继续通过，C ABI 结构与函数表保持 1.1 布局。

macOS arm64 Release、ASan/UBSan 与 Linux arm64 Release 均通过完整 30 项 CTest及独立安装 C11／ctypes 消费。五份既有真实 JOC 素材通过新 SDK 的 room-v1/5.1.4 路径渲染，WAVE 与冻结基线逐字节一致。新角向控制的执行证据来自自写信号与公开公式，标准或商业控制兼容仍需独立受控参考。

## 9.1.6 ISF 近似（算法 ID 4）

[ID 4](rendering-isf-reference.md#916-近似算法-id-4) 的验收依据为 OOA 自定义投影和残差公式，商业 renderer 等价性需独立验证。以下合成信号和矩阵结果来自 2026-12-14 macOS arm64 Release，使用固定的 ETSI 表。

- **中性行**。六种格式共 81 个输入槽，在标准、反序和轮换三种输出顺序下分别使用默认与禁用 trim，共检查 486 行。与 `704` 共享的扬声器逐值相同，非零系数共核对 2,916 次，Lw、Rw、Tsl、Tsr 和 LFE 均为零。
- **其他目标**。三组 trim 下，三个 5.1.X 目标各测 warp 开、关，其余四个目标各测一次，合计 `81 × 3 × (3 × 2 + 4) = 2,430` 个不同组合。控制行与 ID 3 完全相同。
- **受控行**。六组 trim 覆盖分层 balance 的 −1、+1 和中间值、surround −36 dB 与 height −12 dB。三种排列共 1,458 行，与独立闭式投影及残差公式的最大绝对误差为 `2.22045e−16`。前宽和顶侧的最大绝对系数分别为 0.639343、0.149625。
- **分层 balance 的 PCM**。`ooa.oamd_isf_controls` 分别激励 SR3.1.0.0 的 M2 和 U1，源增益 −6 dB，仅在 trim 配置 8 写入 listener −0.5、top +0.5。M2 的前宽系数为 `504` 的同侧环绕列乘 `sin(π/2 × 0.25/0.2929)`，U1 的顶侧系数为同侧顶前列乘 `√0.5`，两个顶前声道归零以确认位移方向。由 JOC 重构行、上述系数和样本 32 开始的 D=7 斜坡逐样本计算，最大绝对误差 `4.2214e−9`。Lw、Rw、Tsl、Tsr 峰值依次为 0.0821625、0.0134721、0.0253367、0.0253367，LFE 逐样本为零。整帧 1,536 样本与 612/3/921 切片的 16 路 PCM 逐位相同。
- **恒定增益与中性控制**。五种可绑定格式经 QMF/JOC 和绑定后，以 612/3/921 样本切片渲染。共检查 240 个切片平面，11 个共享全频扬声器与 ID 3 的 7.1.4 输出逐位相同，其余为零。C 接口渲染合成 E-AC-3/JOC 的 M2（centre −6 dB）至 9.1.6，与 `704` 的最大样本误差 `5.92e−9`。CLI 的中性 ISF 在共享扬声器上与 ID 3 的 7.1.4 输出相同。
- **诊断**。缺少 `704` 或 `504` 任一矩阵时，ID 4 返回 `missing_isf_matrix`。C 接口下 ID 1 至 3 拒绝上述 M2，报告 `OOA_UNSUPPORTED`、`OOA_STAGE_OAMD_RENDER` 和槽位 1。CLI 的中性输入均报告 `missing_isf_matrix`，listener +1 时 ID 1、2 先报告 `unsupported_balance`，ID 3 报告 `missing_isf_matrix`。

2026-12-13 的 Linux、Windows、macOS 完整 SDK 工作流另验证了非 ISF 输入。DEE 9.1.6 床在 ID 4 下的 15 个有声片段同样落在同身份输出，领先次响输出 74.4–122.5 dB，与其他三个 profile 相同。

## 原生 7.1.4 十二通道目标

7.1.4 的 C/C++ 接口按 S448 表 6 配置列 3、表 A.5 和 ISF `704` 列身份验证。14 个独立床激励分别经过三个 profile，逐样本检查 12 个置换输出，覆盖侧/后身份、顶前/顶后直送、顶侧等功率双发送及 LFE 旁路。动态点素材为 trim 配置 7 和 8 写入不同值，用独立三角函数和增益公式验证实际选择、默认 0 dB trim、warp 旁路以及中断坡道的分块/reset 行为。

六种 ISF 格式与七种实际目标共检查 567 个参考控制矩阵行，最大绝对系数误差为 `2.77556e−16`。五种可绑定格式的 35 组受控 PCM 对照最大误差为 `8.48931e−8`。`704` 与同为 11 列的 `902` 用角色身份区分；ID 3 的参考表仍为 `504`。严格 C11 消费者将合成 E-AC-3/JOC M2 信号与独立 `704` 系数向量比较，最大误差为 `5.917063e−9`，同时验证 12 路几何、stride、容量重试和实际 profile。

2026-11-29，五份既有真实素材通过安装 SDK 的 C API 渲染为 7.1.4。每份素材分别选择三个 profile，并使用固定 65,536 字节块与不规则 `1/17/4093/8191/2/123/32749` 字节块，共 30 次运行。两种分块的完整 PCM、源身份、时间、codec-valid 和尾部记录均逐字节相同。此批素材在 7.1.4 上的三个 profile 输出也逐字节相同；受控算法之间的差异由上述合成素材单独验证。

| 语料 | 每路完整样本数 | 有非零响应的输出路数 |
| --- | ---: | ---: |
| Apple JOC | 4,725,888 | 12 |
| ICL DEE 514 | 99,200 | 12 |
| ICL DEE 714 | 60,800 | 12 |
| ICL DEE 916 | 79,232 | 12 |
| 配置 4 素材 | 39,296 | 8 |

样本数包含裸流的滤波前后缀。输出保留真实信号的路由，未驱动的平面为零。旧头编译的 C11 调用方对四种算法选择和六个既有目标的 176 个 PCM 平面进行对照，1,081,344 字节 float32 数据与 `e83ed41` 基线一致；五份真实素材的旧 room-v1/5.1.4 WAVE 也逐字节一致。

macOS arm64 Release、Debug ASan/UBSan 和 Linux arm64 Release 各通过完整 30 项 CTest与安装后的 2 项 C11／ctypes 消费测试。无可选后端的 macOS Release 构建通过 14 项核心测试，新目标按既有模块能力返回 `OOA_UNSUPPORTED`。这批验证覆盖原生渲染和宿主接口；通用场景的具名床可直通 12 路，ADM 点对象保留其原有布局准入范围。
### CLI 入口

`ooa render --target 7.1.4` 与 `--native-profile ooa-isf-reference-v1` 由 `ooa.cli` 验证。7.1.4 用例把自写 `c_api_room.ec3` 的 OAMD 标准床掩码依次改为侧环绕、后环绕、顶前和顶后各一对（重算 E-AC-3 CRC），先由 `decode --scene` 核对两路 JOC 信号绑定到对应床角色，再渲染为 12 路：sidecar 的扬声器顺序为 L、R、C、LFE、侧对、后对、顶前对、顶后对，未驱动的 10 路逐样本为零；被驱动的每路以单位增益拟合自身床信号，残余能量低于其能量的 10⁻⁶，另一路床信号则不能以单位增益拟合。`ooa.verify_audio_cli` 用解码出的床信号组装 12 路独立参考，按 `max_abs_error=1e−4`、`rms_error=1e−5` 判定通过（实测分别约为 1.0×10⁻⁵ 与 5.5×10⁻⁷，未驱动的 10 路误差为零），左右交换或移到侧对的参考均被检出。

ISF 用例由测试夹具把同一素材改写为 SR3.1.0.0 ISF：两路原 JOC 行作为 M1、M2，另两行为零矩阵的 M3、U1，trim 为默认或九组配置均为 +1 的监听层 balance；夹具用库自带的 EMDF、OAMD 与 JOC 解析器复核改写结果。中性控制下四个 profile 渲染到 5.1.4 的 PCM 逐字节相同；+1 balance 时 v2 与 room v1 均以 `unsupported_balance` 拒绝且不发布输出，ISF reference v1 把 M 环参考发送全部移到后墙，L/R/C 的最大幅度低于 10⁻⁶，Ls/Rs 能量高于中性控制。`capabilities` 的 `native_render_profiles` 与测试夹具直接经 C 接口查询 ID 0…255 的结果一致。

2026-11-30 Linux x64 完整 SDK 的 Release（Unix Makefiles、Ninja Multi-Config）与 ASan/UBSan 构建均通过上述用例及全部 41 项 CTest。

## 原生 9.1.6 十六通道目标

`OamdLayout::surround_9_1_6` 与 `OOA_9_1_6` 的规则取自 S448 22.2 配置的对应条目，见[原生渲染合同](rendering-oamd.md#916-目标)。`ooa.oamd_renderer` 的 `surround_9_1_6()` 分项验证：

- **身份与几何**：16 路角色与名义位置逐项核对；布局资格给出 `num_mid = num_top = 6`。
- **床**：16 槽位床（Lw/Rw 位于最后两槽）的每个槽位单独以有符号脉冲对激励，在三个 profile 下只落在同身份的输出，增益为 1，其余 15 路逐样本为零；比较前把输出顺序反转，按角色而非下标核对。
- **动态点**：八个位置的声像增益与手算值（两目标中点各为 cos(π/4)，目标点为 1）比较，覆盖 L 与 Lw、Rw 与 Rss、Lss 与 Lb、顶前与顶侧、顶侧与顶后以及中层与上层之间。
- **区域**：排除侧区域时 Lw/Rw 与侧对一起排除，排除后区域时保留，仅环绕、仅屏幕与中置加后方各自给出 S420 表 A.7 的扬声器；排除侧区域后 Lw 位置的点在 L 与 Lb 之间声像。
- **Trim**：默认上限为 0 dB；自定义 trim 选配置 8（配置 7 写入不同值），左墙 Y=15/62 的点按 L、Lw 之间的声像与 −6 dB 环绕 trim 得到预期 PCM，warp 位开关结果相同。
- **ISF**：ID 1 至 3 对该素材的活动 ISF 槽位返回 `missing_isf_matrix`，诊断给出槽位 0。ID 4 的证据见[近似渲染](#916-isf-近似算法-id-4)。

C 接口测试核对 `OOA_9_1_6 == 9`、`OOA_7_1_4 == 8`，四个 profile 下 16 路角色与位置，越界序号返回 `OOA_INVALID_ARGUMENT`；通用场景 renderer 的 16 路具名床按身份直送。CLI 测试把 `c_api_room.ec3` 的标准床掩码依次改为侧、后、顶前、顶侧、顶后与前宽各一对，`--target 9.1.6` 的 16 路输出中只有对应两路分别以单位增益承载各自的 JOC 行。

本机 Windows 11、MSVC 19.52（libear、KISS FFT 以本机配方构建）通过包括上述测试在内的 24 项 CTest（`ooa.isf_tables` 的 C 编译步骤在 MSVC 上不可运行，未计入）。逐项变异后测试均失败：Lw/Rw 床折入前方、Lw 的声像 Y 改为 0.25、Lw/Rw 不属侧区域、顶侧床拆为顶前与顶后、trim 索引恢复为 `mid/2 + 3·(top/2)` 或把 `num_mid = 6` 归入第二行、默认上限去掉两个 `min`、交换 Lw/Rw 的输出顺序、ISF 准备遇到前宽时抛出。

实际 9.1.6 输入是 [iclforge](https://github.com/iainchesworthlabs/iclforge/tree/5b4d9cd23663458b4d3b84d1666383eca310c957/testdata/object-fixture) 的 `dee_joc_916.ec3`：生成脚本让 L、R、C、LFE、Ls、Rs、Lrs、Rrs、Lw、Rw、Ltf、Rtf、Ltm、Rtm、Ltr、Rtr 各自在第 k 个 0.1 s 片段单独发声，Dolby Encoding Engine 编码为 E-AC-3 JOC。来源、许可与 SHA-256 见[语料清单](../tests/corpus/eac3-joc-9-1-6.json)。`tests/eac3_916_identity.py` 用安装后的 CLI 以三个 profile 渲染到 9.1.6，取每个片段中段的能量。2026-12-01 [完整 SDK 工作流](../.github/workflows/full-linux.yml)的三个任务结果相同：

| 片段声道 | 最响输出 | 领先次响输出（dB） |
| --- | --- | ---: |
| L、R、C | front_left、front_right、centre | 122.5、82.3、79.8 |
| LFE | 全部静音 | — |
| Ls、Rs | side_left、side_right | 74.4、75.5 |
| Lrs、Rrs | rear_left、rear_right | 88.3、84.2 |
| Lw、Rw | wide_left、wide_right | 82.3、85.4 |
| Ltf、Rtf | top_front_left、top_front_right | 89.7、89.6 |
| Ltm、Rtm | top_side_left、top_side_right | 86.4、84.4 |
| Ltr、Rtr | top_rear_left、top_rear_right | 95.6、91.9 |

15 个有声片段的能量全部落在同身份输出（占片段能量的比例四舍五入为 1.0000）。LFE 片段的测试音为 332 Hz，高于编码器的 LFE 低通，编码流中没有该声道的信号，所有输出在该片段静音。素材只有床，动态点的 9.1.6 声像由上面的手算值验证；与商业渲染器的逐样本一致性尚无参考。

## SDK 构建入口

[`tools/build_sdk.py`](SDK_BUILD.md) 用仓库已有的固定依赖脚本与第三方 CMake 配方构建依赖，再构建、测试、安装 libooa，并在迁移后的安装目录运行 C11、ctypes、Python 封装与 ADM C++ SDK 消费测试。缓存身份、复用、构建树重新配置与失败处理由 `ooa.build_sdk` 的脚本化组件测试覆盖。

### Linux x64 完整后端

2026-11-30 在 GitHub Actions `ubuntu-24.04` x86_64 runner 上运行 [完整 SDK 工作流](../.github/workflows/full-linux.yml)：Ubuntu 24.04.5 LTS、Linux 7.0.0、GCC 13.3.0、CMake 3.31.6、Python 3.12.3。依赖为 FFmpeg 9.0.2（文件 I/O 配置）、KISS FFT 131.2.0、libear 0.9.0（Eigen 3.4.0、xsimd 12.1.1、Boost 1.92.0 头文件）、CLI 用 Boost 1.92.0、libadm 0.14.0 与 Expat 2.11.0、libbw64 0.10.0，以及 TS 103 420 V1.2.1 与 TS 103 190-2 V1.2.1 表；归档从各固定来源取得并核对 SHA-256。

| 构建 | 结果 |
| --- | --- |
| 完整 Release，Unix Makefiles | 构建树 41 项 CTest 通过，含 `ooa.cli`、`ooa.verify_audio_cli`、ADM/BW64 与固定标准表测试；安装目录迁移到含空格的新路径后，`ooa.installed_c_api`、`ooa.installed_c_api_ffi`、`ooa.installed_python` 与 `ooa.installed_adm` 通过；重跑时 8 个依赖组件全部复用 |
| 完整 Release，Ninja Multi-Config | 同上：41 项 CTest、4 项迁移后的安装消费测试，重跑时 8 个依赖组件全部复用 |
| 完整 ASan/UBSan（Debug，依赖同样插桩），Unix Makefiles | 同上：41 项 CTest、4 项迁移后的安装消费测试，重跑时 8 个依赖组件全部复用 |

同日加入 IAMF/OAR 工作线的 [liboar](../third_party/oar/README.md) 与 [libiamf](../third_party/iamf/README.md) 组件后，三个任务再次通过 41 项 CTest 与 4 项迁移后的安装消费测试，重跑时 10 个依赖组件全部复用。首次构建 liboar（含 Abseil 与双耳渲染器）用时 71–92 秒，libiamf 2–4 秒。runner 上由固定提交生成的 PFFFT 与 libiamf `git archive` 与本机生成的固定摘要一致。sanitize 任务中 Abseil 与双耳渲染器的 C++ 代码只用 ASan，原因见 [SDK 构建入口](SDK_BUILD.md)。两份配方另在本机 Windows MSVC 19.52（Ninja）上构建；消费程序链接 liboar 与 libiamf 后，把方位 +90° 的对象渲染为双耳（左右峰值 0.97 / 0.07）与 5.1.4（侧环绕 0.93），libiamf 报告解码能力 `iamf.005.005.ipcm`。使用这两个前缀构建的适配器与渲染器见 [IAMF 适配器与 OAR 渲染](#iamf-适配器与-oar-渲染)。

完整 SDK 工作流在推送到 `main`、改动文档以外内容的 PR 以及手动触发时运行；同一 PR 或分支的新推送会取消尚未完成的旧运行，`main` 上的运行逐个保留。默认核心由[基础工作流](../.github/workflows/core.yml)在 Ubuntu x64、Ubuntu arm64 与 macOS 上构建，安装消费测试包括 `ooa.installed_python`，并在缺少解码后端时验证能力错误。不同 runner 之间恢复的依赖缓存按内容身份校验后复用。由 ETSI 附件生成的表不写入 Actions 缓存，每次运行重新提取。上述结果为同一实现在 Linux x64 上的构建与行为证据；跨实现误差预算与商业 renderer 等价性仍按独立参考验收。

### 原生 DTS 可选配置

[`tools/dts_native_check.py`](SDK_BUILD.md#原生-dts-可选配置的回归) 的分类逻辑由 `ooa.dts_native_check` 以脚本化的测试清单、CTest 日志和 `build_sdk` 报告验证：三套配置各自的完整清单无问题，缺测试、多测试、宿主参数属于其他配置、清单缺失、缺材料、摘要不符和测试失败分别得到不同状态；材料目录位于源码树内时拒绝。`ooa.build_sdk` 另验证使用固定下载名但内容不同的 PDF 使构建以退出码 4 停止，`materials --check` 给出该文件的路径和摘要。

2026-12-18 在 Ubuntu 24.04.5 LTS 容器（x86_64、4 核、GCC 13.3.0、CMake 3.28.3、Python 3.13）上的本机结果：

| 检查 | 结果 |
| --- | --- |
| 默认 `core` 构建，整个过程在新的网络命名空间中运行 | 61.6 秒；构建树 92 项 CTest 通过，迁移后的 `tests/installed` 23 项和 ABI 1.4 客户端 3 项通过，`ooa.installed_python` 以 `--expect-dts-native none` 通过 |
| 用上述构建的真实测试清单核对 | 默认配置无问题；按 `dts-core`、`dts-vq`、`dts-ace` 核对分别报告 22、33、14 个未注册或参数不符的测试 |
| `run --profile dts-core`，材料目录为空 | 退出码 3，`missing_materials`，指出 `etsi-dts` |
| 同上，目录中放入同名但内容随机的 `ts_102114v010601p.pdf` | 退出码 4，`digest_mismatch`，给出该文件的实际摘要 |
| `prepare --ffmpeg ffmpeg`（FFmpeg 6.1.1） | 约 10 秒生成 `core-vq.bin`，摘要与固定值一致；两份 ETSI PDF 和 KISS FFT 源码包列为缺少 |

这一环境无法访问 etsi.org，三套原生配置尚未在本机实际构建，[`dts-native.yml`](../.github/workflows/dts-native.yml) 也未运行。

## SDK 候选包

[`build_sdk.py package` 与 `verify-package`](SDK_BUILD.md#候选包) 在完整 SDK 工作流的每个 Release 任务中运行：`build` 发布 SDK 后打包两次并核对两个归档的 SHA-256 相同，再把包解到新目录，以去掉查找变量、`PATH` 中不含源码树/缓存/构建/安装/材料目录的环境构建包内示例，确认 CMake 只找到包内的 `OpenObjectAudio`，并由 C 示例、Python 封装与 CLI 核对 ABI 1.5、库版本 0.2.0 与配置的可用模块。消费在同一 runner 的新目录中进行。基础工作流的 Ubuntu x64 任务另行构建、打包并验证 `core`，其中只有 C 示例和 Python 封装。归档留在 runner 本机。

2026-12-13 在 fork 上运行（源码提交 `3cef967`；Linux [49123597987](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49123597987)、macOS [49123600107](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49123600107)、Windows [49123602075](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49123602075)）：

| 任务 | 包 | 大小 | 当时索引的主库及 CLI 许可与来源文件 | 新目录消费 |
| --- | --- | --- | --- | --- |
| Linux 完整 Release，Unix Makefiles | `full-linux-x86_64.tar.gz` | 20.8 MB | 53 | 通过，10 个模块中除 `realtime` 外全部可用 |
| Linux 完整 Release，Ninja Multi-Config | `full-linux-x86_64.tar.gz` | 20.8 MB | 53 | 通过 |
| Linux 仅读取 | `read-linux-x86_64.tar.gz` | 8.0 MB | 17 | 通过，`decode`、`joc`、`adm_read` |
| Linux 仅 ADM 读取 | `adm-read-linux-x86_64.tar.gz` | 1.1 MB | 12 | 通过，`adm_read` |
| macOS arm64 完整 Release | `full-macos-arm64.tar.gz` | 13.0 MB | 53 | 通过 |
| Windows x64 完整 Release（Visual Studio） | `full-windows-x86_64.zip` | 11.2 MB | 53 | 通过，示例工程把 `ooa.dll` 复制到程序旁 |

上表中的 53 份仅覆盖主库和 CLI。当前包清单还索引 `OpenObjectAudioAdm/licenses` 与 `OpenObjectAudioIamf/licenses`。对 macOS 完整 SDK 安装树按路径逐项清点，主库 51 份、CLI 2 份、ADM 30 份、IAMF/OAR 25 份，合计 108 份。不同组件各自附带的同名文件分别计数。历史工作流核对了配置和能力，当前验包还核验动态库加载路径及安装摘要。

每个任务两次打包的摘要相同。两个 Linux 完整任务的包同名但字节不同（生成器不同，二进制不同），`package.json` 记录各自的生成器。该次运行的 CMake 配置、脚本与文本文件均通过路径检查。各平台的 `libooa`、ADM 和 IAMF 库中检出了依赖缓存目录，CLI 还含有源码树目录。当时的流程将命中项记入 `build_paths_in_binaries`，迁移后的消费测试通过。当前 [Release 验收](SDK_BUILD.md#构建路径) 要求打包与验包两次检查的命中数均为零。

同次运行的构建树 CTest 全部通过：Linux 完整 68 项（两个 Release 任务与 ASan/UBSan 任务）、仅读取 41 项、仅 ADM 读取 30 项，macOS 68 项，Windows 66 项；安装消费、ABI 1.4 宿主与其余步骤也全部通过。

## Windows 默认核心

内部静态核心以 `ooa_core` 为文件名，公开共享库独占 `ooa.dll` 及其导入库 `ooa.lib`，CMake 目标名与 `OOA::ooa` 保持不变。安装消费工程在 Windows 上把迁移后的 `bin` 加到各测试的 `PATH` 前端。补丁文件在各平台按原字节检出，其固定哈希不受换行转换影响。

2026-11-30 的[基础工作流](../.github/workflows/core.yml)在 GitHub Actions `windows-latest` 上使用 Visual Studio 18 2026 生成器、MSVC 19.52.37029 与 Python 3.15.2：默认核心 Release 通过 16 项 CTest；安装目录迁移到含空格的新路径后，`ooa.installed_c_api`、`ooa.installed_c_api_ffi`、`ooa.installed_python` 通过。Ubuntu x64 与 Ubuntu arm64 同一工作流继续通过。macOS 任务当日在 fork 上多次重试都未取得 GitHub 托管的 macOS arm64 runner（排队 15 分钟后取消），这些改动尚未在 macOS 上运行。

本机 Windows 11 x64、Visual Studio 2026 Build Tools（MSVC 19.52）、CMake 4.4 另验证 Ninja、Ninja Multi-Config 与 Visual Studio 18 2026 三种生成器：Release 均通过 16 项 CTest，迁移后的消费工程在 Ninja 与 Visual Studio 生成器下通过 3 项测试（多配置消费端的 Release 与 Debug 配置均通过）。`tools/build_sdk.py build --config core` 在 Visual Studio 生成器下完成构建、测试、安装迁移与消费。

MSVC Debug 配置（`_ITERATOR_DEBUG_LEVEL=2`）中 16 项里的 `ooa.c_api_allocation` 终止：调试迭代器在 `noexcept` 移动操作中分配代理对象，测试注入的 `bad_alloc` 因而触发 `std::terminate`。以 `_ITERATOR_DEBUG_LEVEL=0` 构建的 Debug 配置中该测试通过，其余 15 项在默认 Debug 配置中通过。完整后端、CLI 与 ADM SDK 的 Windows 记录见下一节。

## Windows x64 完整后端

[Windows 完整 SDK 工作流](../.github/workflows/full-windows.yml)在 GitHub Actions `windows-latest` 上运行 `tools/build_sdk.py build --config full --variant release`：Visual Studio 18 2026 生成器、MSVC 19.52.37029（`vcvars64` 环境）、CMake 4.5.0、Python 3.12.10，FFmpeg 的 configure 与 Makefile 用 MSYS2 的 GNU Make 4.4.1。前提条件与各配方在 MSVC 上的做法见 [SDK 构建入口](SDK_BUILD.md#windows-完整配置)。2026-12-02 的运行结果：

| 项目 | 结果 |
| --- | --- |
| 依赖 | KISS FFT、带文件 I/O 的 FFmpeg 9.0.2、CLI 用 Boost、libear、libadm/Expat、libbw64、两组 ETSI 表、liboar、libiamf 全部以 MSVC 构建；重跑时 10 个组件全部复用 |
| 构建树 CTest | 42 项全部通过，含 `ooa.cli`、`ooa.verify_audio_cli`、`ooa.oamd_renderer`、`ooa.oamd_isf_controls`、`ooa.isf_tables`（含 libear PCM 部分）、ADM/BW64 与 IAMF/OAR 测试 |
| 迁移后的安装目录（路径含空格） | `ooa.installed_c_api`、`ooa.installed_c_api_ffi`、`ooa.installed_python`、`ooa.installed_adm`、`ooa.installed_iamf` 通过 |
| 安装目录中的 CLI | `capabilities` 报告 ABI 1.1、库 0.2.0、`decode`/`joc`/`scene_render`/`oamd_render`/`isf` 可用及三个原生 profile；libiamf 一致性素材 6 例与 Linux 结果相同（最大绝对误差 3.05×10⁻⁵，`test_000809` 的 9.1.6 为 3.08×10⁻⁵ 并限制 8890 个样本）；DEE 9.1.6 床在三个 profile 下 15 个有声片段都落在同身份输出，领先次响输出 74.4–122.5 dB，与 Linux 相同 |

自动验证不打开音频设备；经声卡的多声道回放需要人工验证。Windows 上的 sanitizer 变体与 Debug 配置不在完整配置的支持范围内，`build_sdk.py` 对 Windows 完整配置的 `--variant sanitize` 直接报错。完整配置只用 Visual Studio 生成器验证过。

本机 Windows 11、MSVC 19.52 上以同样的 libear、KISS FFT 配方和 ETSI 表构建原生渲染器配置，25 项 CTest 通过（含 `ooa.isf_tables`、`ooa.oamd_renderer` 与 `ooa.oamd_isf_controls`）；CLI 用 Boost 的 Windows 配方本机构建出 `libboost_program_options.lib`、`libboost_json.lib` 与 `libboost_container.lib`。本机没有 MSYS2，FFmpeg 只在 CI 上构建。

## IAMF 适配器与 OAR 渲染

[格式范围](formats/iamf-oar.md)中的 IAMF 适配器、OAR 渲染器与 `OpenObjectAudioIamf` 套件以自写 IAMF 流（48 kHz LPCM 为主，另有其他采样率）和直接构造的帧验证，素材生成见 [`iamf_stream.hpp`](../tests/fixtures/iamf_stream.hpp)。

| 项目 | 内容 |
| --- | --- |
| `ooa.iamf_reader` | 两个对象与立体声床逐样本等于写入值；信号身份与子流顺序；元素 ID 0、位置参数 ID 0 的 PCM、位置与绑定，身份与元素 1 不重合；STEP 与 INTER_LINEAR 子块的样本区间、块内刻度与数值；运动位置绑定为保留原子块时刻的大圆弧路径，STEP 位置绑定到换算后的样本（移动子块边界随之移动）；32 kHz 位置时钟的刻度 1、3 落在样本 1、4，与分块无关；恒定与线性动画增益各成为一条 dB 增益轨；布局代码 0–8 的声道元素按 IAMF 子流顺序写入，每个平面等于对应扬声器的音调并绑定到其角色，双耳元素不绑定；1、7 字节与随机分块及 `reset()` 重放与整块一致；带扩展头的序列头与编码配置解码不变、越界扩展头被拒绝；末尾 OBU 截断与缺少最后必需子流都报告截断，此前单元仍可取出；双层声道元素默认交付 5.1 PCM，选择立体声回放时交付立体声 PCM；12 类拒绝的阶段与状态，包括不支持的编码（`zzzz`）、IAMF LPCM 采样率 22.05 kHz 和无效回放 sound_system |
| `ooa.oar_renderer` | 2/6/8/10 路的角色与顺序；各扬声器方向的脉冲无延迟、主要落在该扬声器，LFE 为零；运动声源单调、无帧边界台阶，且每个样本携带一个样本之前位置的增益（单元为一整块时晚一块）；+170°→−170° 与 +30°→−30° 跨帧运动的中点在正后方与中置，三条路径逐样本等于按 IAMF 7.5.2 节独立计算的大圆弧位置的静态增益；增益只应用一次，与 mix gain 同 ID 的 gain offset 另取 ID；两个 sub-mix 中只有第二组按 −24 dB 衰减；被拒绝的帧之后与干净实例逐样本相同；reset 与 drain；双耳声级差 > 6 dB、250/500 Hz 远侧耳相位滞后 20–60 个样本、耳间差随频率变化、Direct／Ambient／Reverberant 的响应在声明尾部内结束、运动声源无台阶、reset 与新实例一致；双耳块长 16、31、16385、20000 与 96 kHz 在创建时被拒绝，32 与 16384 可渲染；双耳位置逐块生效：块内左→右→左与整块保持左侧输出相同；拒绝的配置 |
| `ooa.iamf_oar_pipeline` | 自写流经适配器交给渲染器，输出 5.1 与双耳；元素 ID 0 与位置参数 ID 0 的对象渲染到其方向；32 kHz 位置时钟在刻度 1 的 STEP 于样本 1 生效（渲染输出晚一样本）；跨越多个时间单元的贝塞尔 mix gain（32 kHz 参数时钟，控制点在样本 487，其后 INTER_BEZIER 的相对时间为 0、按线性）与笛卡尔贝塞尔路径（各坐标控制点在样本 900、1238、305），读取器按 IAMF 7.5.3 节放置控制点，OAR 输出的增益与按二分法独立反解曲线参数的结果相差不超过 2×10⁻⁶，位置更新单元为 1、32、480 个样本时路径与在各单元起点取独立曲线值的逐样本 STEP 路径输出相差不超过 10⁻⁶；构建了 libear 时以同一场景对照 OAR 与 libear（下表），并把同样的流绑定为场景帧：+110°→−110° 并升到 20° 的大圆弧路径（经正后方）与笛卡尔贝塞尔路径各在贝塞尔 mix gain 下经 libear 渲染，与每个样本把 ADM 位置和线性增益跳到测试中独立计算值（大圆弧用绕平面法向的旋转计算）的参考场景相差不超过 10⁻⁶；5.1 与 5.1.2 的声道床经 libear 把每个声道送到其角色的扬声器，等于输入乘以 −6 dB 的元素 mix gain 与每单元从 0 线性降到 −12 dB 的输出 mix gain，相差不超过 10⁻⁶ |
| `ooa.installed_iamf` | 迁移到含空格路径后的安装目录中解码、渲染 5.1 与双耳 |

2026-11-30 的[完整 SDK 工作流](../.github/workflows/full-linux.yml)（runner 与工具链同上）在三个任务中构建 liboar、libiamf 与上述组件：Release（Unix Makefiles 与 Ninja Multi-Config）及 ASan/UBSan 均通过 44 项 CTest；安装目录迁移到含空格的新路径后，`ooa.installed_c_api`、`ooa.installed_c_api_ffi`、`ooa.installed_python`、`ooa.installed_adm` 与 `ooa.installed_iamf` 通过；重跑时 10 个依赖组件全部复用。sanitize 任务中 libiamf 与 liboar 的 C 代码同时启用 ASan 与 UBSan，Abseil 与双耳渲染器的 C++ 代码只用 ASan；UBSan 报告的 liboar `vector_reset()` 对空指针调用 `memset` 由[固定补丁](../third_party/oar/README.md)修正。

OAR 与本库 libear 渲染器对同一 IAMF 场景（单对象、仰角 0、单位距离，每个时间单元一个方位，跳过单元开头 100 个样本）在 5.1 上的能量分配。两者在 8 个方位上三位小数相同，下表只列一次；这说明两条路径的坐标、方位符号、声道顺序与声像分配一致，不替代跨实现误差预算。

| 方位 | L | R | C | LFE | Ls | Rs |
| --- | --- | --- | --- | --- | --- | --- |
| 0° | 0 | 0 | 1.000 | 0 | 0 | 0 |
| +30° | 1.000 | 0 | 0 | 0 | 0 | 0 |
| −30° | 0 | 1.000 | 0 | 0 | 0 | 0 |
| +110° | 0 | 0 | 0 | 0 | 1.000 | 0 |
| −110° | 0 | 0 | 0 | 0 | 0 | 1.000 |
| +60° | 0.701 | 0 | 0 | 0 | 0.299 | 0 |
| −60° | 0 | 0.701 | 0 | 0 | 0 | 0.299 |
| 180° | 0 | 0 | 0 | 0 | 0.500 | 0.500 |

[IAMF/OAR Windows 工作流](../.github/workflows/iamf-windows.yml)在 GitHub Actions `windows-latest` 上以 Visual Studio 18 2026 生成器与 MSVC 19.52.37029 构建 liboar、libiamf 与带适配器和渲染器的 OOA（Release）：19 项 CTest 通过（默认核心 16 项与上表前三项；未构建 libear，没有对照表）；安装目录迁移到含空格的新路径后，`tests/installed` 的三项与 `ooa.installed_iamf` 通过。liboar 首次构建约 2.5 分钟。本机 Windows 11、MSVC 19.52、Ninja 下结果相同。

### IAMF 文件与 CLI

`describe_iamf()` 与 presentation 选择由 `ooa.iamf_reader` 验证：自写流的序列头 profile、LPCM 编码配置、两个元素（类型、子流、声道数、层数与布局代码）与两个 mix presentation（两种语言的标注、各元素标注、mix gain 定义与布局）逐项与写入值相同；停在描述符中途的前缀在流未结束时需要更多输入、在流结束时为无效数据；Opus、44.1 kHz 与多层声道元素照样被描述，并给出各自的阶段与原因；presentation 100 与 200 分别解码各自的元素，ID 7 返回 `not_found`。CLI 的 IAMF 路径由 `ooa.cli` 的 `IamfFileTests` 验证，内容见[格式说明](formats/iamf-oar.md#命令行)。

外部素材是 libiamf v2.0.1 一致性素材中的 `test_000409`、`test_000818`、`test_000809` 与 `test_000822`（iamf-tools 编码，附 iamf-tools 的参考渲染），来源、许可与 SHA-256 见[语料清单](../tests/corpus/iamf-conformance.json)。2026-12-01 [完整 SDK 工作流](../.github/workflows/full-linux.yml)的 Ninja Multi-Config 与 ASan/UBSan 任务在建好的 SDK 迁移安装后，以安装目录中的 `bin/ooa` 渲染它们，再用 `tools/verify_audio.py` 与参考比较：

| 用例 | 最大绝对误差 | RMS 误差 |
| --- | --- | --- |
| `test_000409` presentation 42 → 2.0 | 3.05×10⁻⁵ | 1.76×10⁻⁵ |
| `test_000409` presentation 43 → 2.0 | 3.05×10⁻⁵ | 1.76×10⁻⁵ |
| `test_000818` presentation 42 → 2.0 | 3.05×10⁻⁵ | 1.76×10⁻⁵ |
| `test_000818` presentation 42 → 5.1.4 | 3.05×10⁻⁵ | 1.76×10⁻⁵ |
| `test_000809` presentation 42 → 9.1.6 | 3.08×10⁻⁵ | 1.76×10⁻⁵ |
| `test_000822` presentation 42 → 9.1.6 | 3.05×10⁻⁵ | 1.76×10⁻⁵ |

误差即 16 位参考的一个量化步长；样本数（裁去末尾 640 个样本后的 240000）、声道顺序与 sidecar 中的 presentation 都相符。把 `test_000409` 两个 presentation 的参考互换后，两例都在最大绝对误差与 RMS 上失败。`test_000809` 的 16 位参考在满幅处削波，按 `reference_saturates` 比较：渲染输出在 8890 个样本上超出满幅（各中层声道 905 至 1584 个，上层没有），这些样本限制到参考格式的范围后比较；本机以 IAMF C++ SDK 渲染同一素材，各声道输出超出满幅的样本数与参考处于满幅的样本数相同，其余样本误差不超过一个量化步长。两份 9.1.6 素材的对象都在缺省位置，参考中可区分的输出是中置、M+030 与 M−030、U+045 与 U−045，其余中层与上层声道的身份由 `ooa.oar_renderer` 按扬声器方向验证。本机 Windows 11、MSVC 19.52 上以安装的 IAMF C++ SDK 解码、渲染这两份素材，结果相同（无时间偏移，各声道误差不超过一个量化步长）。iamf-tools 与 liboar 都出自 AOM，渲染算法可能同源；这一对照证明解码、presentation 选择、裁剪、增益、声道身份与顺序，不作为独立渲染算法的证据。

从新安装的 SDK 直接运行，选择不同 presentation 得到不同输出：

```sh
curl -LO https://raw.githubusercontent.com/AOMediaCodec/libiamf/63cafdd9b2d7bdba08cfeec2f008718198d7362e/tests/test_000409.iamf
SDK/bin/ooa programmes test_000409.iamf
SDK/bin/ooa render test_000409.iamf --presentation 42 --target 2.0 --output p42.wav
SDK/bin/ooa render test_000409.iamf --presentation 43 --target 2.0 --output p43.wav
python3 tools/verify_audio.py tests/corpus/iamf-conformance-verify.json --cli SDK/bin/ooa \
  --corpus-root /path/to/corpus --work /tmp/iamf-verify --report /tmp/iamf-verify.json
```

### MP4 中的 IAMF

`ooa.cli` 用普通和分片 MP4 验证首个实际样本关联的描述符。未使用的表首项声明 44.1 kHz 与 presentation 9，实际首项声明 48 kHz 与 presentation 1、2。两种文件的目录和解码使用实际首项，默认和显式选择 presentation 1 的 5.1.4 PCM 与原始 IAMF 逐字节一致。样本项按 1、2、1 切换时，三个段保留连续样本时钟，5.1 床增益依次为 0、−6、0 dB。诊断映射到实际项的描述符或首个样本的文件偏移，`container.descriptor_offset` 记录表首项偏移。空轨使用表首项列目录，`inspect` 和 `render` 退出且不发布文件。

`read_iamf_mp4()` 由 `ooa.iamf_mp4` 以自写文件验证，内容见[格式说明](formats/iamf-oar.md#mp4-中的-iamf)，其中 `stz2` 的 4、8、16 位字段读出的样本与 `stsz` 相同，三个样本项四段的轨每段在其描述符之后解码等于该段单独解码，预滚动不越过段首。`ooa.iamf_host_c_api` 读取两个样本项的轨：每个样本视图给出样本项与其描述符（与文件中的字节相同），第二段在自己的描述符之后从其解码时间起读出与第一段相同的元素 PCM，定位到第二段第二个样本时预滚动起点为该段首个样本。CLI 测试以 `stz2` 的 MP4 渲染出与原始文件相同的 WAVE；第二个样本项只把床改为 −6 dB 时 `inspect` 给出两行 `configuration` 与各单元的样本项、一条时钟上的单元起点，`render` 写出一个文件，第二段的床低 6 dB；第二个样本项只有床时 `render` 以元素改变退出、不发布文件，`inspect` 读完 7 个单元。CLI 的 MP4 路径由 `ooa.cli` 验证。外部素材另取同一批一致性素材中 `test_000409` 的普通与分片 MP4（`_s.mp4`、`_f.mp4`）和 `test_000818` 的普通 MP4，与原始 `.iamf` 出自同一次 iamf-tools 编码，见[语料清单](../tests/corpus/iamf-conformance.json)。2026-12-02 的完整 SDK 工作流（Linux 三个任务与 Windows）以安装目录中的 CLI 处理它们：

- 五个 MP4 用例按上表规则与 iamf-tools 参考比较，最大绝对误差 3.05×10⁻⁵、RMS 误差 1.76×10⁻⁵，与原始文件相同，`input` 行的格式为 `iamf-mp4`。
- [`tests/iamf_mp4_equivalence.py`](../tests/iamf_mp4_equivalence.py) 分别渲染原始文件与 MP4，两者的 WAVE 逐字节相同，各单元的时间、裁剪与写出区间相同；MP4 样本的解码时间与时长和解码出的单元全部一致（235 个 1024 样本的单元，最后一个裁去 640 个样本）。

| 原始文件 | MP4 | presentation → 目标 | 单元 | WAVE 相同 | 时间线相同 | 容器时间不一致的单元 |
| --- | --- | --- | --- | --- | --- | --- |
| `test_000409.iamf` | `test_000409_s.mp4` | 42 → 2.0 | 235 | 是 | 是 | 0 |
| `test_000409.iamf` | `test_000409_s.mp4` | 43 → 2.0 | 235 | 是 | 是 | 0 |
| `test_000409.iamf` | `test_000409_f.mp4`（分片） | 42 → 2.0 | 235 | 是 | 是 | 0 |
| `test_000409.iamf` | `test_000409_f.mp4`（分片） | 43 → 2.0 | 235 | 是 | 是 | 0 |
| `test_000818.iamf` | `test_000818_s.mp4` | 42 → 5.1.4 | 235 | 是 | 是 | 0 |

### IAMF 场景元素与 HOA 元素

`ooa.iamf_reader` 写出 mono 模式的场景元素（16 位 LPCM）：一阶的四路各取自己的子流，三阶的十六路取自九个子流且顺序打乱、五路为静音（`channel_mapping` 255）。每一路的 PCM 逐样本等于其映射子流的源信号或零，绑定为一个 HOA 元素，分量 k 的阶与度等于 ACN k 的 n 与 m、信号为该路、归一化为 SN3D，−6 dB 的元素 mix gain 成为增益轨。`ooa.scene_frame` 核对 ACN 换算（0、1、3、15、224）与校验：空元素、|m| 大于 n、阶大于 31、同一阶与度重复、FuMa 的 4 阶、未知归一化、未知信号与不覆盖整帧的增益轨被拒绝，31 阶与 3 阶的分量可以共存。`ooa.scene_c_api` 经 `frame_create` 建立 W、Y、X 三路 SN3D 分量与 −6 dB 增益的元素，`frame_element` 读回相同的信号、分量、归一化与增益，由视图重建的帧相同；较短的视图与描述返回 `OOA_ABI_MISMATCH`，分量数与信号数不符、保留字段非零、未知归一化、非法的度、重复的分量、FuMa 的 4 阶与对象带 HOA 字段时返回 `OOA_INVALID_ARGUMENT`。安装后的 Python 测试让同一类元素经 `frame_create` 往返，分量、ACN、归一化与增益不变，非法的度被拒绝。

### 场景 HOA 渲染

`ooa.renderer` 以 Python EAR 5bb17b4 为参考：在 2.0、5.1、5.1.4、7.1.4、9.1.6 上逐个激励三阶 SN3D 的 16 个分量，渲染出的解码矩阵与 EAR 的 AllRAD 公式、点源摇移器和球谐函数在同一组 Gauss–Legendre 求积点上的结果相差不超过 2.5×10⁻⁸（2.0 为 2.5×10⁻⁸，5.1 为 1.3×10⁻⁸，5.1.4 为 1.5×10⁻⁸，7.1.4 为 1.5×10⁻⁸，9.1.6 为 8.7×10⁻⁹），与 EAR 在其 5200 点设计上的矩阵相差 1.2×10⁻⁴、3.5×10⁻⁴、2.5×10⁻⁴、2.8×10⁻⁴、2.6×10⁻⁴，LFE 全为零。测试另以闭式的 AmbiX SN3D 球谐函数（与渲染器的实现无关）核对：一阶 W 在每个扬声器同相，Y 左正右负，X 前正后负，Z 在有顶层的目标上顶层为正、耳平面为负；来自每个扬声器方向的三阶平面波都在该扬声器上最响，左右镜像的平面波在镜像扬声器上得到相同增益；同一声场以 N3D 或 FuMa（一阶）信号表示时输出相同，−6 dB 的 IAMF 增益使输出按比例减小，分量顺序不影响输出；没有对象摇移器的自定义目标返回 `unsupported_hoa`。`ooa.scene_c_api` 把经 `frame_create` 建立的 W、Y、X 元素渲染到立体声，左右声道之差与 Y 信号成正比且系数为正。

### 场景双耳输出

`ooa.scene_binaural` 以块长 32–16384 渲染自写场景帧。下列数值为本机 Windows 11／MSVC 19.52 的结果。

- 与现有路径对照：9.1.6 虚拟布局的 15 个方向各用一个声道床和一个对象，LFE 用声道床，送入 1920 个噪声样本；块长同为 480 时，输出与 `OarRenderer` 以双耳目标渲染同方向 IAMF 对象（LFE 为方位 0°、仰角 −30°）的结果逐样本相同，声道顺序、方向与电平因此一致。
- 没有虚拟扬声器的床声道：环绕、后中、顶前中、顶中与正顶各等于其名义方向的对象，自带位置的声道等于该位置的对象，LFE2 等于 LFE，`side_pair` 的环绕等于侧扬声器；带 −6 dB 增益轨的 5.1 床等于各声道单独渲染之和；没有方向的声道以 `missing_speaker` 与元素 ID 拒绝。
- 两耳差异（噪声；时间差取 1 kHz 以下互相关最大处，正值为右耳滞后）：

| 方位／仰角 | 左耳减右耳（dB） | 右耳滞后（样本） |
| --- | --- | --- |
| +90°／0°，−90°／0° | 13.8，−13.8 | 38，−37 |
| +45°／0°，−45°／0° | 13.9，−13.9 | 27，−27 |
| +20°／0°，−20°／0° | 7.7，−7.7 | 8，−8 |
| +120°／20°，−120°／20° | 10.7，−10.8 | 27，−26 |
| 0°／0°，180°／0°，0°／45° | 0.0 | 0 |

- 延迟与尾部：扣除 `delay_samples()` 后，块长 32、441、2048 的脉冲响应相差不超过峰值的 10⁻⁶，脉冲之前只有 FFT 卷积的舍入误差（低于峰值 120 dB）；`flush()` 交付的尾部与继续送入静音的输出逐样本相同，声明的尾部之内仍有响应（末 256 个样本的峰值为 2.7×10⁻⁴–3.8×10⁻⁴），之后低于 3×10⁻¹¹。
- 分帧：带 diffuse 的对象在开启去相关时，以整段、256、1024、1 个样本以及 1000、37、1、255、257、700 交替的帧长渲染，输出逐样本相同。
- 生命周期：块内 `reset()` 之后从另一位置继续，与新实例逐样本相同；epoch、采样率或起点不符的帧与未开启去相关时的 diffuse 对象被拒绝，之后的输出与没有送入这些帧时相同；滤波输出溢出后到 `reset()` 之前一直报错；codec-valid 区间之外的样本等于置零。
- 滤波器切换：以 700、37、1000 样本的帧播放 24000 个样本，`oar-ambient` 在第 1000 个样本换到 `oar-direct`，再于第 2000 个（前一套仍在衰减）或第 20000 个样本换回；另一例依次使用三套，最后一帧之后仍在衰减。输出与三个固定配置的渲染器各渲染自己那段信号再相加的结果相差不超过峰值的 10⁻⁶，尾部覆盖最晚结束的一套；选择在 reset 之后保留，未知名称不改变渲染器。
- 静止的头部：转头、抬头与倾斜之后，虚拟扬声器的输出等于头朝前时位于其头部相对方向的扬声器（例如左转 90° 时中置等于右侧扬声器，左转 45° 再抬头 45° 时左顶前等于中置，右倾 45° 时左顶侧等于左侧），相差不超过峰值的 2×10⁻⁶。
- 转动的头部：1024 个样本内左转 90°，再于 1024 个样本内抬头 40°，输出等于把信号按 32 个样本切开、每段以该段末尾的姿态静止渲染再相加的结果，最大差为峰值的 1.1×10⁻⁶；任意分帧与整体平移时间轴后逐样本相同，开启去相关时姿态随 255 样本的延迟对齐，途中切换滤波器时新的一套从当时的姿态开始。
- 连续性：500 Hz 纯音在 3 kHz 以上的最强成分，头部静止时低于纯音 142 dB，以每秒 180° 转动时低 63 dB，迟到的姿态在一块（256 个样本）内转动 60° 时低 53 dB。
- 重置与错误：`reset()` 之后与没有姿态的新实例相同；非单位、非有限的四元数与早于上一个的时间被拒绝，同一时间的姿态取代前者。
- HOA 与 diffuse：一阶平面波来自 ±90° 时两耳相差 10.4、−10.5 dB，来自正前方时为 0.0 dB；方位 15° 的全 diffuse 对象的两耳最大相干为 0.56，正前方直达声为 0.99。

`ooa.scene_c_api` 经 C 接口渲染左侧对象：700 与 300 样本的两帧、`renderer_drain` 报告的 8446 样本尾部、reset 后重放、缺省块长与较短的配置结构、两耳的 `renderer_speaker`，以及采样率、块长、保留字段与其他布局的拒绝；还核对按名称创建、两帧之间切换滤波器后的尾部长度、转向声源后两耳能量相等与错误返回。`ooa.oar_renderer` 核对世界锁定的对象随头部姿态移动、头部锁定的对象不动、块末姿态的生效时刻与 reset，`ooa.iamf_c_api` 与 Python IAMF 测试核对面向后方时左右互换。`ooa.binaural_filters` 把三套数据与链接的 liboar 逐文件核对，并以脉冲响应验证映射，见[双耳数据](formats/iamf-oar.md#双耳数据)。`ooa.iamf_c_api` 以每套滤波器创建 OAR 双耳渲染器并核对尾部。Python 测试核对分帧无关、块长 32 与 256 对齐后的差小于 10⁻⁵、滤波器选择与切换以及参数检查；CLI 测试把两个 ADM 文件渲染为双耳 WAVE，核对长度、左侧对象的两耳能量、声道名称、延迟与尾部行，并以 `--binaural-filters` 渲染 ADM 与 IAMF 文件。

### IAMF 中的 FLAC

`ooa.iamf_flac` 用固定的 libFLAC 1.5.0 自写码流（每个子流单独编码，耦合对为立体声 FLAC），FLAC 无损，以源信号为参考：mono 16 位 960 样本帧、立体声 16 位 480 样本帧（开头裁 100、末尾裁 77 个样本）、5.1 24 位 1024 样本帧、7.1.4 24 位 480 样本帧，每个样本都等于源样本除以 2^(位深 − 1)，各声道在 liboar 顺序的平面上；逐字节与随机分块、`reset()` 后重放、从第三个时间单元开始解码与整块解码逐样本相同；描述符目录读出采样率与位深。另以 mono 8 kHz、立体声 44.1 kHz（开头裁 41、末尾裁 100 个样本）、5.1 96 kHz 与立体声 192 kHz 的码流逐样本无损解码；STREAMINFO 为 12 kHz（不属 RFC 9639 的常用采样率）时被拒绝。24 位立体声白噪声的 4096 样本帧（每帧约 24 KB，超过 libFLAC 每次读取的 8 KB）逐样本无损；未打 `flac-bounds.patch` 时，本机 MSVC 构建运行这一用例以堆损坏终止，Linux ASan 对 9239 字节的 FLAC 帧报告 `flac_stream_read` 中的堆缓冲区溢出。960 样本的帧配 480 样本的编码配置、立体声 STREAMINFO 下的单声道帧在完成首个单元的那次输入时报告未解码的单元及其起点偏移，三个单元中截短第二个时报告该单元及其起点、只交付第一个单元，耦合子流声明 8 声道的 STREAMINFO 使 libiamf 不配置该 presentation。

### IAMF 可伸缩声道元素

`ooa.iamf_scalable` 以 7.1.4 源按 IAMF 附录 A2 的下混规则逐单元写出立体声、3.1.2、5.1.2、7.1.4 四层的 24 位 LPCM 流，六个单元依次用 dmixp_mode 4、5、6、4、0、1，L2/R2 与 Ltf3/Rtf3 分别带 +3 dB 与 +2 dB 的 output gain。回放布局立体声、3.1.2、5.1.2、7.1.4 各得本层，5.1 得 5.1.2，不设得 7.1.4；每层与按 7.2.2 节本地计算的去混结果相差小于 10⁻⁵，绑定为该布局的具名床，7.1.4 还原源信号（差小于 10⁻⁵）。7.1.4 层的 recon gain 使 Lrs、Rrs、Ltb、Rtb 等于去混结果乘以按 7.2.3 节平滑的增益（差小于 10⁻⁵），5.1.2 层不受影响；mono 基础层下的立体声层由 R2 = 2·Mono − L2 还原。libiamf 2.0.1 的源码对每层都加 output gain、对没有 recon gain 的层也做单位增益平滑，`scalable-layers.patch` 修正这两处；只修正前者时，3.1.2 层的 L3/R3 在每帧开头与去混结果相差 0.0103。`ooa.iamf_host_c_api` 经 `ooa_iamf_config` 的回放布局读出 2、6、8、12 路的层（立体声、3.1.2、5.1 取 5.1.2、7.1.4，不设为 7.1.4），越界的设置值被拒绝。混合 presentation 的素材中，立体声层下加 5.1 层的元素在 `programmes` 中可渲染，CLI 渲染到 2.0 时取立体声层、到 5.1 时取 5.1 层，各声道等于所传声道。

`ooa.iamf_scalable` 另外解码两种三层 LPCM 流。2.0 → 5.1.4 → 7.1.4 的侧、后信号在 5.1.4 抵消，回放 7.1 选择 7.1.4，恢复两组独立信号。2.0 → 7.1 → 7.1.4 的四路顶部信号只在最高层传输，回放 3.1.2 选择 7.1.4，交付全部四路。两例均对照三个单元的逐样本 PCM、扬声器角色和信号 ID。测试也覆盖精确匹配和目标分量无覆盖时的最高层回退。这些素材为每层写入对应的响度布局，响度和峰值字段采用测试占位值。验证范围为层链、布局元数据与 PCM。

### IAMF 采样率

`ooa.iamf_reader` 以 16 kHz（16 位）、32 kHz（24 位）、44.1 kHz（16 位）与 96 kHz（32 位）的 LPCM 流验证，每个单元 10 ms：对象与立体声床的 PCM 逐样本等于源信号，帧的起始样本与样本数以该采样率计；位置与输出 mix gain 在 1 kHz 参数时钟上第 3 个刻度处由 STEP 转为线性，边界落在 `floor(3 × 采样率 ÷ 1000)`（48、96、132、288 个样本），位置与增益据此绑定为场景帧；22.05 kHz 的 LPCM 以 `codec` 阶段的 `unsupported` 拒绝。`ooa.iamf_oar_pipeline` 在 16、44.1 与 96 kHz 下把立体声床经 liboar 渲染到立体声，每个样本等于输入乘以 −6 dB 的 mix gain 与该时钟上的输出 mix gain，差值小于 2×10⁻⁶，双耳目标拒绝这些采样率；对象与床的绑定场景经 libear 以同一采样率渲染，与本地逐样本计算的 ADM 位置与增益渲染结果相差小于 10⁻⁶。CLI 测试渲染 44.1 kHz 的立体声床：`tracks` 与 sidecar 报告 44100，WAVE 头为 44.1 kHz，单元起点为 0、441、882。

### IAMF 中的 Opus

`ooa.iamf_opus` 用固定的 libopus 1.5.2 自写 8 个码流（编码模式由每个包的 TOC 核对），`ooa.iamf_opus_reference` 用 FFmpeg 9.0.2 自己的 Opus 解码器解码同一批包，二者的规则见[格式说明](formats/iamf-oar.md#opus)。2026-12-02 完整 SDK 工作流（Linux 三个任务与 Windows）与本机 Windows 11／MSVC 19.52 的结果逐项相同，下列数值取自 Linux Ninja Multi-Config 任务。

裁剪：每个码流的有效样本与 libopus 直接解码同一批包、去掉相同样本的结果逐位相同。

| 码流 | pre-skip | 帧数 | 整帧裁去的开头帧 | 末尾裁剪 | 与源信号的 SNR（偏移 −24／−1／0／+1／+24 个样本，dB） |
| --- | --- | --- | --- | --- | --- |
| CELT 20 ms 立体声 | 312 | 26 | 0 | 648 | −2.6／23.2／39.7／25.1／−2.6 |
| CELT 2.5 ms 单声道 | 312 | 203 | 2 | 48 | −2.2／22.6／32.7／26.3／−2.1 |
| CELT 5 ms 立体声，受限低延迟 | 120 | 101 | 0 | 120 | −2.6／23.2／36.9／24.9／−2.6 |
| CELT 60 ms 立体声 | 312 | 9 | 0 | 1608 | −2.6／23.3／37.8／24.9／−2.5 |
| SILK 20 ms 单声道 | 312 | 26 | 0 | 648 | −1.5／5.0／5.5／6.0／4.6 |
| SILK 40 ms 立体声 | 312 | 13 | 0 | 648 | −1.9／5.6／6.3／7.0／3.2 |
| hybrid 10 ms 单声道 | 312 | 51 | 0 | 168 | −1.5／4.6／5.1／5.5／4.6 |
| hybrid 20 ms 立体声 | 312 | 26 | 0 | 648 | −1.9／5.4／6.1／6.7／3.2 |

CELT 在零偏移处与源信号最接近；SILK 与 hybrid 的波形与源信号只在 5–7 dB 一致，偏移几个样本时相近，对齐由与 libopus 的逐位一致证明。

seek：每个码流在 7 个位置 seek，输出都与 libopus 从同一预滚动帧解码逐位相同。与从头解码比较（目标帧及其后三帧的 SNR、目标后 200 ms 的 `opus_compare` 质量，括号内为不预滚动的结果）：

| 码流 | 预滚动（帧） | 目标帧起的 SNR（dB） | 200 ms 质量 | 逐样本相同所需帧数 |
| --- | --- | --- | --- | --- |
| CELT 20 ms | 4 | 20.3–20.5、25.2–26.0、31.2–31.7、37.2–37.8（1.8–2.0 起） | 80.8–81.4（−229 至 −136） | 12–20 |
| CELT 2.5 ms | 32 | 除一处外逐样本相同（2.2–9.1 起） | 99.9–100（−352 至 0.1） | 0–2 |
| CELT 5 ms | 16 | 逐样本相同（4.5–29.0 起） | 100（−261 至 35.6） | 0 |
| CELT 60 ms | 2 | 35.5–44.2 起（4.4–9.8 起） | 95.0–98.8（−249 至 41.9） | 6–7 |
| SILK 20 ms | 4 | 2.4–14.7 起（0.5–2.8 起） | −64 至 33（−107 至 −84） | 3–8 |
| SILK 40 ms | 2 | 52.7–57.0 起或逐样本相同（3.6–28.2 起） | 97.4–100（−80 至 96） | 0–9 |
| hybrid 10 ms | 8 | 13.4–29.0 起（0.9–2.9 起） | 42.4–93.0（−123 至 −20.5） | 17–21 |
| hybrid 20 ms | 4 | 35.5–49.0 起（7.4–18.7 起） | 77.7–85.7（−73 至 −29） | 16–18 |

CELT 的误差每 20 ms 约减 6 dB，与其频带能量的帧间预测系数一致；SILK 的长时预测让收敛取决于信号，个别位置不预滚动反而略好，因此只对 CELT 断言（预滚动至少把 200 ms 的误差能量减半，且该段 `opus_compare` 质量不低于 0）。

独立参考：与 FFmpeg 原生解码器比较（从头解码）：

| 码流 | `opus_compare` 质量 | 零偏移 SNR（dB） | 最佳偏移（样本） | 该处 SNR（dB） |
| --- | --- | --- | --- | --- |
| CELT 20 ms 立体声 | 96.8 | 88.5 | 0 | 88.5 |
| CELT 2.5 ms 单声道 | 99.9 | 90.3 | 0 | 90.3 |
| CELT 5 ms 立体声，受限低延迟 | 99.8 | 89.1 | 0 | 89.1 |
| CELT 60 ms 立体声 | 93.6 | 87.5 | 0 | 87.5 |
| SILK 20 ms 单声道 | 37.6 | 21.5 | +2 | 35.9 |
| SILK 40 ms 立体声 | 39.8 | 25.1 | −1 | 36.1 |
| hybrid 10 ms 单声道 | 35.5 | 21.5 | +3 | 23.9 |
| hybrid 20 ms 立体声 | 40.5 | 25.2 | 0 | 25.2 |

seek 的 40 段中，长于 480 个样本的各段质量为 18.1–99.9；CELT 段的 SNR 为 84.1–90.3 dB 且最佳偏移为 0，SILK 与 hybrid 段的最佳偏移在 −1 至 +3 之间、该处 SNR 23.4–36.1 dB；只剩最后一个样本的段只核对长度。SILK 的输出经过重采样，RFC 6716 未规定其实现（libopus 自带重采样器，FFmpeg 使用 libswresample），两者相差几个样本和一段滤波响应。

一致性素材：六份 Opus 素材经安装后的 CLI 渲染，按 libiamf 对有损编码的规则与 iamf-tools 参考比较（参考来自编码器输入）：

| 输入 | 参考 | 声道 × 样本 | 平均声道 PSNR（dB） | 偏移 −1／+1 |
| --- | --- | --- | --- | --- |
| `test_000020.iamf` | `test_000020_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24000 | 72.1 | 48.1 / 47.4 |
| `test_000023.iamf` | `test_000023_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24000 | 66.7 | 47.9 / 47.6 |
| `test_000024.iamf` | `test_000024_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24000 | 39.5 | 34.0 / 33.9 |
| `test_000035.iamf` | `test_000035_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24000 | 39.6 | 33.9 / 33.9 |
| `test_000212.iamf` | `test_000212_rendered_id_42_sub_mix_0_layout_1.wav` | 2 x 240000 | 48.1 | 46.6 / 44.9 |
| `test_000216.iamf` | `test_000216_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 240000 | 40.5 | 36.2 / 35.9 |

MP4：`test_000020_s.mp4`、`test_000023_f.mp4`（分片）与 `test_000212_s.mp4` 与各自原始序列渲染出相同的 WAVE 与单元时间线，样本时长全部一致。`test_000023_f.mp4` 的首个 `tfdt` 为 312（即 pre-skip），每个 MP4 样本的解码时间比对应单元的起点晚 312 个样本，其余文件为 0。三个文件都只写了一个版本 1 的 `roll` 组描述（`stbl` 中 −4，分片文件的 `traf` 中 −16），没有 `sbgp`；读取器把它推定为全部样本的归属（`roll_implied`），26／26、102／102、251／251 个样本，距离等于各自编码配置的 `audio_roll_distance`。这一素材还暴露了读取器的一个问题：首帧被 pre-skip 整帧裁去时，下一单元报告了被裁帧的首字节；修正后 `ooa.iamf_opus` 逐帧核对单元首字节。

### IAMF 中的 AAC

`ooa.iamf_aac` 用参考前缀中 FFmpeg 9.0.2 的 AAC 编码器自写码流（每个子流单独编码，耦合对为立体声，每声道最高 96 kbit/s，不用 PNS，另以单声道遍历全部 13 档采样率），规则见[格式说明](formats/iamf-oar.md#aac)。2026-12-12 完整 SDK 工作流的 Linux 三个任务与 Windows 都运行这一测试，下列数值取自 Linux Ninja Multi-Config 任务。

读取器的每个平面（含被裁剪的样本）与参考前缀的 AAC 解码器解码同一批包的结果之差为 0。每个声道是自己的线性扫频（声道 k 从 200 + 150k Hz 到 3000 + 400k Hz），裁剪后的输出在 ±1200 个样本内与源信号最吻合的偏移：

| 码流 | 单元 | 各声道最佳偏移 | 该处 SNR（dB） |
| --- | --- | --- | --- |
| 立体声 48 kHz | 22 | 0、0 | 29.0、27.0 |
| 5.1 48 kHz（两个耦合、两个单声道子流） | 14 | 全为 0 | 27.1、15.8、27.8、27.0、32.0、31.2 |
| 单声道 44.1 kHz | 17 | 0 | 31.9 |

Windows 的结果相同，只有 5.1 的第 6 声道为 31.0 dB，读取器与参考解码器之差同样为 0。从第三个单元与最后一个单元开始、预滚动一帧时，目标单元起与从头解码逐样本相同，预滚动的那一帧与从头解码的最大差超过 10⁻³。每个码流第三个单元的第一个包截去三分之二时，读取器以 `element` 阶段的无效数据报告“libiamf decoded no frame from temporal unit 2”。11 种不符 3.13.2 节的解码器配置（objectTypeIndication 0x67、upstream、错误的描述符标签、audioObjectType 5、显式采样率、声道配置 1、frameLengthFlag、dependsOnCoreCoder、extensionFlag、DecoderSpecificInfo 越出描述符、短于 AudioSpecificConfig）、960 样本的帧与 `audio_roll_distance` 0 都由描述符目录照常列出（前 11 种不给采样率），并在解码前以 `codec` 阶段的 `unsupported` 拒绝，原因与 `iamf_presentation_support()` 给出的相同。

一致性素材：九项 AAC 渲染经安装后的 CLI，按 libiamf 对有损编码的规则与 iamf-tools 参考比较（参考来自编码器输入），Linux 三个任务与 Windows 的结果相同：

| 输入 | 参考 | 声道 × 样本 | 平均声道 PSNR（dB） | 偏移 −1／+1 |
| --- | --- | --- | --- | --- |
| `test_000076.iamf` | `test_000076_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24576 | 84.5 | 47.8 / 47.8 |
| `test_000076_s.mp4` | `test_000076_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24576 | 84.5 | 47.8 / 47.8 |
| `test_000076_f.mp4` | `test_000076_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24576 | 84.5 | 47.8 / 47.8 |
| `test_000090.iamf` | `test_000090_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24000 | 83.1 | 47.8 / 47.8 |
| `test_000092.iamf` | `test_000092_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 240000 | 48.8 | 39.7 / 39.8 |
| `test_000092.iamf` | `test_000092_rendered_id_42_sub_mix_0_layout_1.wav` | 6 x 240000 | 57.2 | 51.4 / 51.5 |
| `test_000093.iamf` | `test_000093_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24000 | 54.3 | 47.2 / 47.1 |
| `test_000094.iamf` | `test_000094_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 24000 | 57.4 | 50.2 / 50.2 |
| `test_000848.iamf` | `test_000848_rendered_id_42_sub_mix_0_layout_0.wav` | 2 x 240000 | 65.5 | 39.6 / 39.6 |

`test_000091.iamf` 以退出码 1 拒绝，原因为“mp4a needs audio_roll_distance -1, the codec config gives 0”，不写出文件。

## ABI 1.3 三平台验证

2026-12-05 的 GitHub Actions 验证对应提交 `3f436184ce2adc1d4f79b8fff5a20cc700065b8a`。完整 SDK 栏列出各任务的 CTest 结果。

| 工作流 | 配置与结果 |
| --- | --- |
| [Linux 完整 SDK](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47492081375) | `ubuntu-24.04`：Release（Unix Makefiles）、Release（Ninja Multi-Config）、ASan/UBSan（Unix Makefiles），各 54/54 |
| [Windows 完整 SDK](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47492085752) | `windows-latest`：Release（Visual Studio），52/52 |
| [macOS 完整 SDK](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47492055015) | `macos-26`：Release（Unix Makefiles），54/54 |
| [默认核心](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47492054924) | 5 个任务均通过，覆盖 Linux x64、Linux arm64、macOS、Windows 与 Python 3.9 |

完整 SDK 的每个任务均通过迁移安装后的通用消费 5 项、ADM C++ 1 项、IAMF C++ 1 项和 [IAMF C11 2 项](../tests/installed_iamf_c/README.md)。正常 IAMF 码流的 C 接口测试覆盖输入背压、原生 PCM 与参数视图、reset、裁剪、双耳渲染与实际滤波尾部排空。另有阶段诊断和按 ABI 1.2 头文件编译的宿主兼容性测试。

三平台各在一个 Release 任务执行长流观测，Linux 使用 Unix Makefiles 配置。每次运行使用自写 JOC 双床素材，包含 4 个周期，每周期 8,192 个访问单元，同一会话执行两次 reset，最后一周期用新会话重放。各次运行内部的场景和 2/6/8/10 路 PCM 摘要在四周期内一致，三平台之间的摘要各不相同。每个平台记录 30 个进程内存检查点。Linux 记录 RSS，macOS 记录 RSS 与 physical footprint，Windows 记录工作集与私有提交量。通用内存上限、实时资格和商业渲染等价性仍需各自的证据。采样指标和时点见[持续流测试](../tests/STREAM_LIFETIME.md)。

## ABI 1.4 ADM C 接口验证

2026-12-05 的本地验证使用 `df78db26648fff7f9e0c48326d1e3ecc00b2de34` 的生产源码，库版本为 `0.2.0`。分配故障测试由 `7660167ede996103115c61eabe9403191560136b` 修订，并在两平台定向复验及 Linux sanitizer 全套中通过。固定版本的 ADM、Expat、libbw64 和 libear 按仓库配方构建。新增 ADM 行为测试使用自写 BW64 素材，既有回归使用仓库测试素材。运行过程无音频设备、无窗口；Linux 在禁用网络的容器中验证。

| 平台与配置 | CTest 结果 | 安装后消费 |
| --- | --- | --- |
| macOS arm64，AppleClang 21，Release，默认核心 | 20/20，包含无 ADM 能力的入口 | — |
| macOS arm64，Release，ADM/BW64 读取器，未启用渲染后端 | 28/28 | 6 项通过；两个播放示例按能力跳过 |
| macOS arm64，Release，ADM/BW64、libear、E-AC-3/JOC、CLI | 51/51 | 9/9 |
| Ubuntu 24.04 arm64，GCC 13.3，Release，相同原生组件 | 51/51 | 9/9 |
| Ubuntu 24.04 arm64，GCC 13.3，ASan/UBSan，核心与 ADM/BW64、libear | 32/32 | ADM C11 2/2 |

Linux sanitizer 构建采用 `-O1 -g1`，libadm、Expat 和 libear 同样启用 ASan/UBSan；保留泄漏和分配/释放配对检查。该构建未启用 E-AC-3/JOC 后端或 IAMF/OAR。

纯 C 消费者覆盖按偏移读取回调、短读和 I/O 错误、原始错误偏移、节目选择、精确 seek、EOF、epoch、AXML 与 CHNA 身份、重复对象路径、显式静音槽，以及销毁读取器后继续使用帧和元数据。极坐标斜坡使用分数采样端点和独立的立体声增益期望值。ADM DirectSpeakers 在 stereo、5.1、5.1.2 顶前/顶侧和 7.1.2 顶侧目标按扬声器身份逐样本比较；另有十路各不相同的有符号 PCM，验证 7.1.2 的全部输出。ADM DirectSpeakers 在 7.1.4 和 9.1.6 上的渲染拒绝路径单独检查，通用具名床的布局能力保持独立。

分配失败回归在预热 PCM 缓冲后，遍历一次实际读取中的 37 个分配点，并检查一次元数据句柄分配失败。失败后以较小容量重读仍得到原位置、epoch 和 PCM。临时对照构建移除 C 帧交付回滚时，第 29 个分配点触发游标错误。macOS Release 与启用第一方桥接/读取器 ASan/UBSan 的定向构建均通过该回归。Linux Release 和上述完整依赖 sanitizer 配置也通过相同的 37 处读取和一次元数据分配失败检查。

迁移安装验证在新目录加载 SDK；纯 C 工程只消费 `ooa.h` 与 `OOA::ooa`。macOS 纯 C 消费测试显式把 `CXX` 指向不存在的文件；Linux 独立消费容器只挂载迁移 SDK、消费者源码与素材，以及独立输出目录。动态加载记录确认使用迁移后的库，动态导出保持唯一 `ooa_get_api`。冻结 ABI 1.1、1.2、1.3 头文件的宿主在构建树中通过；安装消费者另覆盖 1.1 和 1.3。SDK 编排器的 34 项测试包含安装消费失败后保留旧 SDK 的回归。一次实际的 `--skip-tests` 安装仍运行迁移后的三组消费测试，共 9 项通过。

以上本地 ABI 1.4 配置未启用 IAMF/OAR。Windows 与联合配置的后续 CI 结果见下一节；ABI 1.3 的三平台记录对应前节的独立提交。ADM 属性和布局支持范围见[ADM/BW64 合同](formats/adm-bw64.md)。

## ABI 1.4 ADM/IAMF/OAR 联合 CI

2026-12-05 的 GitHub Actions 验证对应提交 `d681b2a2efb6de9cf5a40b147ccb23ebec61d39f`。完整 SDK 同时启用 E-AC-3/JOC、ADM/BW64、libear、IAMF/OAR 与 CLI，两个格式的 C 接口在同一 `libooa` 中运行。

| 工作流 | 配置与 CTest 结果 |
| --- | --- |
| [Windows 完整 SDK](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47496615441) | `windows-latest`，Release（Visual Studio），57/57 |
| [Linux 完整 SDK](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47496620360) | `ubuntu-24.04`，Release（Unix Makefiles）、Release（Ninja Multi-Config）、ASan/UBSan（Unix Makefiles），各 59/59 |
| [macOS 完整 SDK](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47496594638) | `macos-26`，Release（Unix Makefiles），59/59 |
| [Windows IAMF/OAR 独立配置](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47496625475) | Release，27/27；ADM 不可用入口按能力返回 |
| [默认核心](https://github.com/SamKuler/OpenObjectAudio/actions/runs/47496594717) | 5 个任务通过，覆盖 Windows、macOS、Linux x64/arm64 与 Python 3.9 |

完整配置的每个任务均通过迁移安装后的 12 项消费测试：通用 C/Python 6 项、ADM C++ 1 项、ADM C11 2 项、IAMF C++ 1 项、IAMF C11 2 项。构建树同时验证冻结的 ABI 1.1、1.2、1.3 头文件宿主；安装消费者覆盖 1.1 和 1.3。Windows IAMF/OAR 独立配置另通过通用消费 6 项和 IAMF C++ 消费 1 项。

Linux 与 Windows 完整配置继续运行安装后的 IAMF 参考音频、MP4 等价、Opus 和 E-AC-3/JOC 9.1.6 声道身份检查。三平台 Release 任务均完成长流资源观测，完整 SDK 的再次构建确认全部依赖得到复用。格式、profile 与渲染目标的支持边界仍以[支持矩阵](SUPPORT.md)为准。

## ABI 1.4 宿主与最小依赖组合

2026-12-13 的 GitHub Actions 验证对应提交 `2398afe8f387eeebf512bffc226418c1d9f42930`，库版本 `0.2.0`，当前 ABI 1.5。[ABI 1.4 宿主](../tests/abi/1.4/clients/README.md)是 ABI 1.4 发布提交 `e8e099fc1ec2f41954a8ba3aa0047194edfc6534` 的六个 C 宿主与两个素材写入程序，用该提交的 `ooa.h` 编译。

| 运行 | 结果 |
| --- | --- |
| [Linux 完整 SDK](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49061265058) | 完整配置 Release（Unix Makefiles、Ninja Multi-Config）与 ASan/UBSan：CTest 各 68/68，ABI 1.4 宿主 8/8；仅读取配置：CTest 41/41，ABI 1.4 宿主 4 项（ADM 播放示例因无渲染器跳过）；仅 ADM 读取配置：CTest 30/30，ABI 1.4 宿主 5 项（两个播放宿主按能力跳过） |
| 同上，旧二进制 | 三个 Release 配置各从发布提交构建 ABI 1.4 核心 SDK，宿主链接它后删除该 SDK；`ldd` 确认每个宿主所需的 `libooa.so.0` 都解析到所测 SDK 的 `libooa.so.0.2.0`，随后完整配置 8/8、仅读取 4/4、仅 ADM 读取 5/5 通过（跳过项同上） |
| [macOS 完整 SDK](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49061266810) | CTest 68/68，ABI 1.4 宿主 8/8 |
| [Windows 完整 SDK](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49061268523) | CTest 66/66，ABI 1.4 宿主 8/8 |
| [Windows IAMF/OAR 独立配置](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49061307076) | CTest 34/34，ABI 1.4 宿主 6 项：IAMF 宿主与示例通过，ADM 入口按能力返回 `OOA_UNSUPPORTED`，播放宿主因不解码 JOC 跳过 |
| [默认核心](https://github.com/JillKihn-assist/OpenObjectAudio/actions/runs/49061245341) | Windows、macOS、Linux x64/arm64 与 Python 3.9 全部通过；ABI 1.4 宿主 3 项（通用 C API 通过、ADM 入口按能力返回、播放宿主跳过） |

完整配置的 8 项依次为通用 C API、播放宿主（逐样本对照连续播放的 seek 与目标切换）、ADM 素材写入、ADM C API、ADM 播放示例、IAMF 素材写入、IAMF C API 与 IAMF 播放示例。宿主源码除五处断言外与发布提交逐字节相同：四处是 ABI 1.4 不支持而现在支持的功能（通用点对象与 ADM 场景渲染到 7.1.4/9.1.6、IAMF 动画对象逐单元绑定、贝塞尔元素增益），一处是 ABI 1.5 扩展了更新视图后 `required_size` 报告新的完整大小。首轮运行中这处断言在 Linux 与 macOS 失败，由此确认 ABI 1.4 宿主只依赖 `required_size` 不小于其结构大小。

上述记录对应当时的八项测试。当前套件另按能力运行 ABI 1.4 的 `c_decode.c` 与 `c_render.c`，完整配置共八个 C 宿主与两个素材写入程序。Linux 的二进制测试先核对每个宿主从旧 SDK 加载库，再切换到待测 SDK 核对同一批可执行文件。

仅 ADM 读取配置（`--config adm-read`）只链接 libadm、Expat 与 libbw64，不含 FFmpeg、KISS FFT、渲染器与 CLI，能力查询只报告 `adm_read`；它复用完整配置 Release 任务的依赖缓存。

## 离线manifest工具

`tools/corpus_manifest.py`仅读取本地文件，使用Python标准库逐块计算SHA-256。`record`生成单资产manifest，多个记录可合并到同一`assets`数组；`verify`核对必需追溯字段、实际长度与哈希。许可文本和授权判断由登记者提供；`matched`仅表示文件身份一致。

```sh
python3 tools/corpus_manifest.py record /tmp/ooa-corpus/tone.eac3 \
  --root /tmp/ooa-corpus --id tone-eac3-v1 \
  --source urn:openobjectaudio:synthetic:tone-v1 \
  --license CC0-1.0 --terms https://creativecommons.org/publicdomain/zero/1.0/ \
  --redistribution permitted --purpose base-decode \
  --derivation 'self-authored PCM; record encoder version, options and parent hash' \
  > /tmp/ooa-corpus/manifest.json
python3 tools/corpus_manifest.py verify /tmp/ooa-corpus/manifest.json \
  --root /tmp/ooa-corpus
PYTHONDONTWRITEBYTECODE=1 python3 tests/corpus_manifest_tests.py -v
```

格式版本为1。每项包含`id`、相对`path`、`source`、`license`、`terms`、`redistribution`、`size_bytes`、`sha256`和`purposes`；派生素材附`derivation`。外部授权不明时填写`license=unknown`、具体条款/来源入口及`redistribution=unknown`。资产条目还可保留取得日期、署名文本、条款快照哈希、编码profile和参考结果标识。绝对路径、目录越界及重复ID会被拒绝。

工具退出码：0为登记成功或全部匹配，1为文件缺失/读取失败/内容不符，2为输入manifest或命令错误。输出逐文件状态，内容不符同时给出预期和实测字段。manifest工具只验证追溯与文件身份，格式能力由前述测试决定。
