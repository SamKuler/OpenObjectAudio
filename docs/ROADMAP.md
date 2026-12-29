# OpenObjectAudio 交付路线图

文档版本 0.3 · 核对日期 2026-12-28

路线图以可测结果划分阶段。每个阶段交付代码、可复现测试、能力清单和公开文档；阶段通过仅覆盖其明确列出的 profile 与行为。架构及公共接口见 [ARCHITECTURE.md](ARCHITECTURE.md) 和 [API_DESIGN.md](API_DESIGN.md)，证据层级见 [VALIDATION.md](VALIDATION.md)。

[文件 ABI 1.2](FILE_IO.md#文件混音与分支播放) 和 Python 支持 AC-4 解说混音、DTS ExSS 外部节目和 DTS-HD 分支播放。可选表的[联合验证](../packaging/check_extended.sh)覆盖构建树与迁移安装。0.3.0 开发预览的[发行验证](DISTRIBUTION.md)和[待核对的分发条件](DISTRIBUTION_AUDIT.md)分别记录。

## 对象音频功能与验收缺口

[支持矩阵](SUPPORT.md)列出每条路径的入口、布局和限制。下表按输出结果分组。[首个稳定版本](PROFILE.md)另列资源、兼容性和分发条件。

| 优先级 | 功能 | 当前可用 | 下一步验收 |
| --- | --- | --- | --- |
| P0 | [DTS Core、ES、96/24 与 HRA](formats/dts.md) | 和差切换、低采样率 XXCH 和 XBR、XBR 与 X96 组合、[XXCH 联合编码与跨帧预测](formats/dts-independent.md#xxch-联合编码与跨帧预测)、[一至四组 XXCH](formats/dts-independent.md#一至四组-xxch-与多级逆下混)、[25 个外置 XXCH 扬声器位置](formats/dts-independent.md#外置-xxch-的-12-至-25-路声道床)与独立 X96 高带分组、[低频插值](formats/dts-independent.md#hra-低频插值对照)、[XXCH 双低频和量化残差](formats/dts-independent.md#量化残差和差顺序与双低频)、[独立编码的 AMODE 3 与非零扩展](formats/dts-independent.md#subwoofa-原生和差与有损扩展) | 核对编码器自主选择的 SUMF、SUMS、跨 XXCH 组的低带联合编码与商业原件 |
| P0 | [DTS-HD MA、DTS:X 与 Express](formats/dts.md) | [停用预卷与独立 XLL 到期帧](formats/dts.md#混音资产的停用预卷)、[16–24 位存储](formats/dts-independent.md#xll-存储位宽和跨包对照)、[Express 残差边界](formats/dts-express-residual.md)、[独立 XLL 跨段换号](formats/dts.md#独立-xll-跨段换号)、[主床与补充资产切换](formats/dts.md#分段切换混音资产)、[扩展声道和 MA 预取的停用预卷](formats/dts.md#混音资产的停用预卷)、XLL 跨帧残差、Core 和差立体声、XLL 替换组及物理宽度唯一的未选非零列、按层级成员逆下混和[全残差对照](formats/dts-independent.md#全残差与多采样率混音)、活动替换主集合的 Lo/Ro、[双节目重新同步](formats/dts-independent.md#双节目选轨与重新同步)、按活动顺序向外部矩阵提供最多 64 路独立 XLL 输入、切流时重设矩阵行、QuickTime 压缩包表与多段重放、四分之一时钟 Core 分段、LBR 编辑与定位、[128 ms 跨采样率混合](formats/dts-independent.md#express-的-128-ms-多资产节目)、宽声床内嵌立体声、ECS 替代噪声、原始码率切换和[显式编码槽顺序](formats/dts.md#express-编码槽与多声道混音)、[独立 XLL 双节目高度](formats/dts-independent.md#独立-xll-的双节目高度) | 扩展到独立制作的多资产目录、混音矩阵及对象顺序。已有[三档采样率切换](formats/dts-independent.md#变更主轨时的三档采样率)的逐样本对照 |
| P0 | [DTS-UHD Profile 2](formats/dts-uhd.md) | ACE、[流集切换与重分组](formats/dts-uhd.md#流集切换)、[同步换布局](formats/dts-uhd.md#同步换布局)、声床、点对象、按渲染器选取的对象版本、[输入行置换不影响输出的 REM](formats/dts-uhd.md#渲染例外矩阵)、[多段参考校准](formats/dts-uhd.md#用参考波形校准声道顺序)、[按同步流集分段校准](formats/dts-uhd.md#按同步流集分段校准)、[固定槽位跨流集校准](formats/dts-uhd.md#跨流集校准)、[按编码时钟跳读](formats/dts-uhd.md#从校准结果读取区间)和[按影片时间轴校准与跳读](formats/dts-uhd.md#影片剪辑与分段校准)、[参考波形联合校准](formats/dts-uhd.md#联合校准解码配置与声道顺序) | 核准未提示的多对声道顺序、掩蔽估算与厂商交互参数 |
| P0 | [PSR](formats/dts-uhd-objects.md#宽角运动的并行计算) | 宽角积分按方向、纬度和经线网格复用投影。Apple arm64 支持四路候选面初选、跨赤道预选和多轨批处理，可在逐帧大跳时分派独立方向。合成场景包含连续四轨、错时跨赤道与逐帧大跳、[未知长度流的欠载恢复](../examples/README.md#dts-uhd-对象播放队列) | 以 20.83 µs/点跟踪 48 kHz 单对象极端轨迹，另测四轨 64 帧 P99 和[连续交付](formats/dts-uhd-objects.md#按输出周期交付-pcm)的欠载、唤醒迟到与队列深度 |
| P0 | [IEC 61937](TRANSPORT_API.md) | AC-3、E-AC-3/JOC、DTS、DTS-HD/UHD 与 TrueHD MAT 1.0 的封装（含[交织输入](formats/truehd.md#交织的-ac-3-伴随帧)）、接收、暂停余量计时、Type IV 标错载荷的跳过与重获、[从交织载波提取主服务](TRANSPORT_API.md#交织载波中的主服务)、关联突发控制字校验及八通道错位的提前重获，跨突发核对当前到期 XLL 头长度、同步字位置和 PBR 容量，[到期时核对 XLL 声道组采样率](formats/dts-transport-reference.md#声道组采样率与预取)、[LBR 续帧及混合资产时钟](formats/dts-transport-reference.md#独立-exss-lbr-续帧时钟)、[接收 AC-3、E-AC-3 和 MAT 1.0](TRANSPORT_API.md#接收-ac-3e-ac-3-与-truehd)、[按采集时钟恢复 MAT](TRANSPORT_API.md#按周期恢复压缩音频)、[MAT 周期内重新同步](TRANSPORT_API.md#mat-周期内重新同步)和 [DTS-UHD 断点续片判定](formats/dts-transport-reference.md#采集边界的续片) | 核对独立 ExSS LBR 的实物接收端时序。比对第三方原生 DTS-UHD 多突发的 MBControl、预取、停送及接收时钟 |
| P1 | [E-AC-3/JOC](formats/eac3-joc.md)、[OAMD](formats/oamd.md) | 增强耦合、独立节目、[六档采样率移相](algorithms/joc-phase.md)、床与动态对象绑定 | 对照独立 JOC 编码器在其他五档时钟下的环绕预处理，确认第二路低频的来源 |
| P1 | [TrueHD](formats/truehd.md) 与 [ISF](formats/isf.md) | 兼容呈现、48/96 kHz 第四呈现源信号及扬声器渲染、显式外层时钟和覆盖区间、[同一锚点的重复声明](formats/truehd.md#同一锚点的重复声明)、[重复目标复用](formats/truehd.md#同一目标在新锚点再次生效)、[同速与 96→48 kHz 双耳输出](formats/truehd.md#外部双耳滤波器)、预排头姿和[跨块重启](formats/truehd.md#跨节目读取-mkv)、[文件级独立节目选择与连读](FILE_IO.md#matroska-中的独立节目) | 核实更多编码器的 96 kHz 外偏和时长单位、重复事件、双耳滤波，核对 ISF 角向控制和非恒定增益 |
| P1 | [MPEG-H](formats/mpegh-main.md) | MHAS、mhm1/mha1、LC 与 [Baseline 频域子集](formats/mpegh-main.md#baseline-profile)、[MAE 与编码矩阵联动](formats/mpegh-main.md#场景交互与编码矩阵)、[定长和变长提示音导出](formats/mpegh-earcon.md#帧长与尾部裁剪)、[可选声床混音](formats/mpegh-earcon.md#声床混音)及节目与电影时间对齐、主轨解码、HOA、灵活声床、22.2 预设与显式顺序输出、[保留各声床分组边界](formats/mpegh-main.md#保留各声床的分组边界)、[多组被动下混](formats/mpegh-main.md#多个声道组的下混)和[主动下混](formats/mpegh-main.md#主动下混)、[58 带均衡](formats/mpegh-main.md#输入均衡器)、多组 OAM 独立时钟与扩散模式、相依帧轨迹复用、含动态优先级的三轴绝对更新、[固定扩散更新](formats/mpegh-main.md#固定扩散的绝对更新)、跨帧提取 OAM 与 HOA 原始载荷、[按末片时钟解码](formats/mpegh-main.md#跨-au-元数据时钟)、[预卷对象轨迹复用](formats/mpegh-main.md#预卷中的对象轨迹)、[LC 声床、对象和 HOA 联合输出](formats/mpegh-main.md#对象与-hoa-联合输出)和[声场组交互](formats/mpegh-main.md#声场交互)、[MHAS 带内交互](formats/mpegh-main.md#带内用户交互)、[交互响度补偿](formats/mpegh-main.md#交互响度补偿)及可选[单双声道时域解码](formats/mpegh-td.md) | 核对第三方编码器的跨帧元数据生效点，时域多组和对象输入、纯声床位置控制和独立的全程主动下混参考 |
| P1 | [AC-4](formats/ac4.md) 与 [A-JOC](formats/ac4-ajoc.md) | ASF、[分层前后平衡](formats/ac4-oamd.md#分层前后平衡)、[吸附位置衰减](formats/ac4-oamd.md#按吸附目标计算-trim)、[屏幕锚定衰减](formats/ac4-oamd.md#按播放屏幕计算-trim)、多子流直接对象、[独立拼接时重组输入](formats/ac4.md#对象信号的独立拼接)、[耳机参数解析](formats/ac4-oamd.md#耳机参数)和[动态点前后坐标变换](formats/ac4-oamd.md#前后坐标变换)、[按布局应用默认及自定义衰减](formats/ac4-oamd.md#按扬声器布局选择-trim)、自适应下混床信息、A-JOC 下混与上混的床、ISF 和动态对象，分布床标志与[显式阵列](formats/ac4-scene.md#分布床阵列)、直接声床双低频与具名布局路由、级别 7 的 30 路全频信号、[跨量化网格预测](formats/ac4-ajoc.md#跨帧时间差分)，普通及分片 MP4、[同组直接编码与 A-JOC](formats/ac4-ajoc.md#同组直接编码与-a-joc)、[同组静态和自适应 A-JOC](formats/ac4-ajoc.md#同组中的两种下混)、[声道和对象混合主节目](formats/ac4-ajoc.md#声道组与信号来源)、[主节目双低频](formats/ac4-ajoc.md#主节目的双低频)与[双耳监听](formats/ac4-scene.md#双耳输出) | 验证单角色多成员阵列及同床双低频的外部码流和额外增强工具，对比独立编码器的对象属性和输出 |
| P1 | [ADM、S-ADM 与 Ambisonics](formats/adm-bw64.md) | BW64、场景、HOA、矩阵、[对象交互](formats/adm-bw64.md#对象交互)、[分量独立定时的 HOA 增益](formats/adm-bw64.md#hoa-分段增益)、分片重排、独立媒体时基、[异步时钟观测](formats/adm-bw64.md#异步采集的时钟读数)与多点分段校正、[首次接入同步标记](formats/adm-bw64.md#离线接收)与[长间隔后的周期恢复](formats/adm-bw64.md#长间隔后的时间戳恢复)、同一时钟刻度内的样本对齐、跨重发的分片丢失判定与流标识匹配、[录制端原始计数器展开](formats/adm-bw64.md#采集回绕时钟的校准点)与[跨录制接续](formats/adm-bw64.md#分段录制) | 实测异步流的漂移、校准点采集与长时恢复 |
| P1 | [IAMF 与 OAR](formats/iamf-oar.md) | LPCM、Opus、FLAC、AAC-LC、双耳直达、[按元素选择耳机层](formats/iamf-oar.md#可伸缩声道元素)、混合呈现、共享参数时钟、[裸流连续序列](formats/iamf-oar.md#原始文件中的连续-ia-序列)、同采样率多样本项衔接与电影时间轴、[15 种扬声器目标及帧间切换](formats/iamf-oar.md#扬声器目标切换)、[独立元素的双耳卷积后增益](formats/iamf-oar.md#双耳混音与尾部增益)、[外部双耳滤波器](HOST_API.md#oar-外部双耳滤波器)、[可回读序列的按样本换层与上一呈现状态复用](formats/iamf-oar.md#播放游标)、[单向流预选多组并同时输出](formats/iamf-oar.md#单向字节流换层) | 降低首次选层或选呈现的预卷成本，核对不同帧长和裁剪区间的对齐 |
| P1 | [空间渲染](rendering.md)与[文件读取](FILE_IO.md) | 按渲染器选择具名布局，JOC 与 TrueHD 支持 1–64 路自定义几何、[通用场景自定义阵列](rendering.md#通用场景自定义阵列)和[帧级渲染试算](HOST_API.md#单帧渲染能力) | 逐布局核对分块、双耳跟踪、切轨、非连续编辑与预卷 |
| P2 | [MAT 与 HDMI](formats/hdmi.md) | EDID、MAT 2.x 格式描述、[CoreAudio 路线预检](formats/hdmi.md#预检当前路线)与 [WASAPI 末包恢复](formats/wasapi.md#末包时钟和恢复)、[CoreAudio 逐节目交付](formats/hdmi.md#逐节目交付-e-ac-3)与 WASAPI 均可逐周期核对 DD+ 声道位置和 JOC 标志、节目边界端点查询与[首包缓冲调整和重试](formats/wasapi.md#首包重试)、[低精度设备时钟复读](formats/wasapi.md#设备位置与低精度读数)，CoreAudio 和 WASAPI 按设备时钟处理欠载停机，CoreAudio 停机等待已进入的回调完成校验 | 配对对象输入和实际载波，核实槽位、量化与校验后实现实时对象编码。独立验收端点协商、时钟恢复与接收机输出 |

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
| bit reader / E-AC-3 / EMDF | 内部实现与行为验证 | AC-3/E-AC-3 前缀、增量分帧、AU 分组和 EMDF 容器；原生解码器检查音频语法及 CRC |
| scene / speaker geometry | 内部实现与行为验证 | 拥有型 frame、原始 ramp、源身份/播放参考/目标几何；可选直接声 renderer |
| 语料登记与验证 | 离线工具 | 本地文件来源、许可声明、大小和哈希；格式正确性单独验证 |
| 基础解码 | 原生 AC-3 / E-AC-3，采用[外部命令行对照](formats/eac3-joc.md#原生-pcm-验证) | 最多八个 dependent、16 个具名位置、末端 DRC 与逐源历史已接入。更多真实编码组合继续验收 |
| [文件与容器](SDK_BUILD.md#原生文件读取) | CLI 与文件库共用原生 MOV、MP4 和 Matroska 读取器 | 提取保留原始压缩流。解码和渲染按各格式的[时间与选轨规则](SUPPORT.md#载体与节目)交付 |
| JOC 参数与信号 | 内部实现与行为验证 | 参数、QMF、配置 0/1/2、16 至 48 kHz 六档具名相位模型、clip gain 恢复、LFE 对齐与排空。缺失矩阵行仍拒绝 |
| OAMD | 原生解析与行为验证 | 节目、槽位、属性来源、时间及原始元素；语法歧义具有显式诊断 |
| 原生房间 renderer | 默认 S420/S448 v2，可选 OOA room v1、OOA ISF reference v1、9.1.6 投影和有符号重叠 | 共享空间端点和增益过渡。room v1 提供床、动态点的 warp、balance、封顶 trim 与 ISF 整环恒定 trim。ISF reference v1 以固定 5.1.4 参考矩阵实现 ISF 角向控制的工程近似。标准兼容、商业参考和自定义扬声器阵列各有独立验收范围。见[支持矩阵](SUPPORT.md#原生渲染算法) |
| semantic binding | 原生适配器已实现并验证 | 载体关联、slot/信号、时间和覆盖区间；时间前驱下的有效端点已实现；通用场景转换继续推进 |
| ADM/BW64 | 可选 C ABI 1.4 与实验性 C++ SDK | polar 与 Cartesian 点对象、块内固定或按 jumpPosition 渐变增益的 ADM DirectSpeakers、programme、互补对象选择、alternativeValueSet、CHNA/pack 关联、精确时间及 seek。C 读取器从宿主 `read_at` 回调取数据，可持有帧与来源元数据。点对象与 DirectSpeakers 可渲染到 2 至 16 路目标，7.1.4 与 9.1.6 的增益与 Python EAR 一致 |
| IAMF/OAR | 可选 C ABI 1.3/1.5/1.119、实验性 C++ SDK 与完整配置 CLI | C 接口接收原始描述符与时间单元，ABI 1.5 另提供描述符目录与普通和分片 MP4 中 IAMF 轨的样本表，C++ SDK 与 CLI 同样读取 MP4。支持 IAMF 允许采样率下的 LPCM、Opus、FLAC 与 AAC-LC（OOA 原生解码）、mix presentation 选择、渲染前元素 PCM、子块位置和增益（OAR 渲染 STEP、线性与贝塞尔动画）。OAR 提供六种扬声器布局（含 9.1.6）与双耳输出。对象元素的位置（极坐标大圆弧、笛卡尔与贝塞尔路径）与 dB 增益曲线按 IAMF 原语义绑定到通用场景，布局代码 0–8 与[单层扩展码 0–19](formats/iamf-oar.md#扩展扬声器布局)的声道元素绑定为声道床，底层后对有独立身份与方向，可伸缩声道元素按回放布局选层。场景元素可经 OAR 渲染，并绑定为通用场景的 HOA 元素（ACN/SN3D 分量） |
| C ABI / `ooa` CLI | 0.3.0 / ABI 1.135 开发预览 | 函数表、会话、原生视图及 CLI 的文件解复用与导出已实现。ABI 1.3 追加 IAMF/OAR，ABI 1.4 追加 ADM，ABI 1.5 追加 IAMF 描述符目录与 MP4，ABI 1.6 追加原生双耳与扬声器计划，ABI 1.7 追加 TrueHD 读取器，ABI 1.8 追加 DTS 读取器，ABI 1.9 增加物理点对象增益平滑，ABI 1.10 增加 DTS-UHD 读取器和场景渲染器的状态复制，ABI 1.11 增加对象与组选择，ABI 1.12 增加 DTS 声道预卷，ABI 1.13 增加 HD Mode 1 呈现和查询，1.14 扩展 HD 对象读取和折叠报告，1.15 增加多分量和逐点折叠，1.16 增加对象预卷标志，1.17 增加原生 Core、XLL 残差、固定高度和 HD 对象呈现，1.18 增加 VQ 查询和原生读取器复制，1.19 增加 XCh 和 X96 呈现，1.20 增加 HRA，1.21 增加 Express，1.22 增加声道床适配，1.23 增加 ACE 读取与逐帧视图，1.24 增加 Express 节目选择，1.25 增加独立 XLL 呈现与帧标志，1.26 增加 DTS-UHD 点索引位宽选择，1.27 增加呈现增益与场景输出增益，1.28 增加 DTS-UHD 节目选择，1.29 增加新点登记、录音棚参考信息与平滑重置，1.30 增加 DTS-UHD 声场和默认节目类型，1.31 增加声道床顺序、默认扬声器掩码与布局混音，1.32 增加矩阵平滑，1.33 支持物理点矩阵，1.34 增加空间控制，1.35 增加物理点几何，1.36 增加 DTS-UHD 对象属性与调节，1.37 增加呈现响度与动态范围参数，1.38 支持按呈现应用播放电平，1.39 增加 DTS-UHD XLL 预取状态和对象预卷，1.40 增加 Express 内嵌立体声，1.41 增加 Core 双单声道选择和终止帧对齐长度，1.42 增加 ExSS 0 节目选择与资产编号，1.43 增加 ExSS 多资产混音，1.44 增加混音前动态范围压缩，1.45 增加混音资产的 XLL 交付状态，1.46 增加兼容 Core 跨 AU 重组和分片计数，1.47 对齐 XLL、XXCH 及多资产混音，1.48 支持跨 AU 的空间呈现、多子流节目与 XLL 替换组，1.49 增加异频混音和滤波前瞻，1.50 追加 S-ADM 读取与 44.1/88.2 kHz 混音，1.51 增加 BW64 XML 载体信息与压缩能力查询，1.52 增加 SXML 传输映射枚举与选择，1.53 增加多接口文件和逐帧读取，1.54 增加 Direct Matrix 来源和 HOA 近场参数，1.55 增加矩阵时序、输入延迟和物理点 PSR 自动布局，1.56 增加矩阵链、Cartesian 对象声像与 PSR 扩散，1.57 增加时变编码矩阵查询与 Cartesian DirectSpeakers，1.58 增加矩阵变量表与极性控制，1.59 增加文件矩阵相移，1.60 增加直播矩阵相移和独立输入输出时钟，1.61 追加 [AC-4 ASF 读取器](HOST_API.md#ac-4-的-c-接口)，1.62 增加 5.0 和 5.1 的显式接收选项，1.63 追加 [MPEG-H FD](HOST_API.md#mpeg-h-的-c-接口) 与 AC-4 七主声道接收选项，1.64 增加 AC-4 动态对象、OAMD 时序更新与 MPEG-H 相依帧，1.65 增加 MPEG-H 短窗与 A-JOC 两种输出，1.66 增加 A-JOC 湿声与 LFE、MPEG-H KBD 和 TNS，1.67 增加 ACE 渲染例外矩阵。1.68 增加 A-JOC 对象帧率选择。1.69 增加 MPEG-H 独立选窗能力查询。1.70 增加 MPEG-H 声道组选择和逐路扬声器信息。1.71 增加 MPEG-H 点对象和低延迟 OAM 更新。1.72 增加自适应 A-JOC Full 输出。1.73 增加自适应 Core 输出和 Qin 顺序选择。1.74 增加 MPEG-H 扩散端点。1.75 增加 AC-4 直接对象 QMF 输出。1.76 增加 MPEG-H 一阶环境声场和声道元素位数。1.77 追加 MPEG-H 交互控制。1.78 增加 MAE 位置与下混条件选项。1.79 增加 AC-4 精细坐标查询。1.80 增加分区属性和扬声器目标增益。1.81 增加 ACE 轨道声道掩码。1.82 增加 MPEG-H 二、三阶声场和 AC-4 对象发散。1.83 增加预测立体声、方向型 HOA 和 A-JOC 组时序，沿用 1.82 函数表布局。1.84 在 AC-4 输出块末尾追加两项时钟字段。1.85 增加 AC-4 呈现选择和输出标识。1.86 增加 AC-4 多节目回放和 MPEG-H 可变环境分配。1.87 增加 MPEG-H 标量向量，沿用 1.86 的函数表布局。1.88 增加 AC-4 Part 2 声道组。1.89 新增 AC-4 内嵌呈现与可选 MPEG-H Huffman 标量向量两项能力，沿用 1.88 函数表。1.90 增加 AC-4 对象宽度与可选 MPEG-H 向量码本。1.91 增加 AC-4 屏幕锚定和可选 HOA 全带空间预测。1.92 追加两种 14 路布局。1.93 追加原生 ISF 算法 ID 5。1.94 扩展 ExSS 异频混音。1.95 支持 ACE 部分声道提示。1.96 分开查询 XLL 倍频参考和有损 X96。1.97 增加场景双耳头姿快照。1.98 增加 ACE 频谱配置。1.99 支持 [DTS-UHD 裸流同步定位](HOST_API.md#dts-uhd-裸流同步定位)。1.100 增加按预计边界回查的 C 入口。1.101 支持 DTS 原生声道自动选择。1.102 增加 AC-4 直接对象 LFE 选项。1.103 增加同组多子流直接对象的能力查询。1.104 增加 [TrueHD 宿主分段供给](HOST_API.md#truehd-宿主分段供给)。1.105 增加本地 MPEG-H 频域预测系数表的能力查询。1.106 增加 [TrueHD 预排头部运动](HOST_API.md#truehd-预排头部运动)。1.107 为 TrueHD 读取和索引增加任意 1–64 路物理输出。1.108 增加 MPEG-H 被动声床矩阵选择。1.109 增加 AC-4 直接对象与 A-JOC 信号身份和静态投影。1.110 增加 TrueHD 第四呈现 96 kHz 源信号，1.111 支持同采样率的[扬声器输出](HOST_API.md#truehd-扬声器时钟)和 MPEG-H CICP 13 直接输出。1.112 增加 AC-4 分布床标志和 OAM 复用查询。1.113 增加 MPEG-H 显式 22.2 和主节目携带提示音的查询。1.114 增加 TrueHD 96 kHz 双耳输入和源时钟，文件 ABI 1.5 提供对应的游标与导出。1.115 增加 AC-4 双低频和 MPEG-H 动态优先级子查询。1.116 增加 JOC 32、44.1 kHz 移相输入及能力查询。1.117 增加 ADM 对象控制、HOA 分量增益和 MPEG-H 多对象组查询。1.118 增加[按组扩散](formats/mpegh-main.md#按组扩散)。1.119 增加 [OAR 扬声器布局切换](formats/iamf-oar.md#扬声器目标切换)及 [AC-4 全频信号扩展](formats/ac4-oamd.md#全频信号上限)。1.120 为 MPEG-H 被动下混增加[频变均衡](formats/mpegh-main.md#输入均衡器)。1.121 增加三轴扩散与动态优先级组合查询。1.122 增加 [DTS-UHD 帧时钟](HOST_API.md#dts-uhd-帧时钟)与 [MPEG-H 固定扩散刷新查询](formats/mpegh-main.md#固定扩散的绝对更新)。1.123 增加 [MPEG-H 分段生效时钟](formats/mpegh-main.md#跨-au-元数据时钟)和 [AC-4 前后坐标变换查询](formats/ac4-oamd.md#前后坐标变换)。1.124 增加 MPEG-H 主动下混选项与 AC-4 自定义衰减查询。1.125 增加 AC-4 目标布局、MPEG-H 预卷对象轨迹与 JOC 半采样率移相查询。1.126 增加 [MPEG-H Baseline 频域子集查询](formats/mpegh-main.md#baseline-profile)。1.127 增加 MPEG-H 多组下混和 AC-4 吸附位置衰减查询。1.128 支持指定 DTS Express 低频预测位宽，以及查询可变 HOA 的末片时钟。1.129 增加 MPEG-H 声床分组与 AC-4 播放屏幕衰减。[1.130](ABI_ACCEPTANCE.md#核心-abi-1130) 增加 IAMF 耳机选层、MPEG-H 交互下混与 AC-4 分层前后平衡。文件 ABI 1.3 支持[相同阵列](FILE_IO.md#自定义输出)，1.4 增加 TrueHD 采样率与外层时钟选项，1.5 支持将 96 kHz TrueHD 渲染为 48 kHz 双耳，1.6 支持 TrueHD Matroska 选段和拼接。核心 1.134 与文件 1.7 支持 [TrueHD 外部双耳滤波器](FILE_IO.md#truehd-外部双耳滤波器)。核心 1.135 支持[预检](HOST_API.md#单帧渲染能力)，文件 1.8 支持[原生算法选择](FILE_IO.md#选择原生渲染算法) |

当前载体、节目、算法与布局边界集中记录在[支持矩阵](SUPPORT.md)。所有构建/测试结果以对应版本的命令输出为准；稳定发布按 M6 的各项门槛验收。

JOC 原生 C/C++ 和 CLI 支持 7.1.4 的 12 路、[7.1.6 和 9.1.4 的 14 路](rendering-oamd.md#716-和-914-目标)及 9.1.6 的 16 路具名输出。床、动态对象和 LFE 可用上述全部布局。7.1.4 的 ISF 采用 `704` 矩阵。其他三种布局可显式选择 ID 5 的[有符号重叠算法](rendering-isf-reference.md#有符号重叠算法-id-5)，9.1.6 还可选用 [ID 4](rendering-isf-reference.md#916-近似算法-id-4)。与外部参考的逐声道验证仍需相同输入及控制下的配对素材。布局几何与路由见[原生渲染合同](rendering-oamd.md#916-目标)。

## 3. M0：架构和证据基线

**产物**：模块职责、C ABI 草案、场景与时间模型、V1–V6 验证规范、来源/许可 manifest、内部原型。

**验收**：

- `ObjectId`、`SignalId`、PCM plane 与原作者 stem 的关系有独立定义。
- 格式前缀解析、基础 PCM、重构、绑定和渲染分别报告状态。
- C++ 原型与公开 ABI 承诺区分清楚，未知/不支持/损坏各有处理规则。
- 依赖和语料身份可追溯，测试在离线文件/内存中执行。

**当前证据**：已有独立规范语义向量，以及五份真实 JOC 素材的解码、绑定、布局和分块对照。后续扩展编码工具组合与配对参考输出；规范合同、真实兼容和跨实现等价分别记录。

## 4. M1：流式载体与基础 PCM

**产物**包括增量分帧、BSI 与 EMDF 定界、原生基础解码、声道布局、增益记录和样本时间线。

[解码器](DECODER_INTEGRATION.md)直接处理所选节目的原始同步帧。基础 PCM 用独立进程解码同一输入作对照，另记录抖动噪声的实现差异。

OOA 从 auxdata 与 audblk skipfld 解析有界 payload，保留非字节对齐的原始 bit 范围。后续验证重点为增强耦合最低频带、非零保留载荷、半采样率扩展工具与更多独立节目样本。当前解码支持选择独立节目 ID 0…7 及其至多八个 ID 0…7 dependent，包含 AC-3 core 配对、add/replace、channel map 与子流历史的行为验证。多个节目的实际 PCM、所选元数据、时标和配置边界由合成分组输入验证；多 dependent 的最终 DRC、逐源历史和 16 个具名位置具有合成信号对照。dependent 之间相争位置、双单声道及更广的真实编码组合继续单独验收。

**验收**：

| 任务 | 可观测门槛 |
| --- | --- |
| framing | 完整 AU、单字节、同步字拆分、固定种子随机分块产生同一 AU 序列；长度截断有确定位置 |
| 子流/呈现 | 两个独立节目用可辨识信号分别选择，默认值和不存在选择有确定结果；所选dependent substream完整交付 |
| EMDF | 按 auxdata / skipfld 的声明位置验证原始位范围、非字节对齐载荷及对应 PCM |
| 配置边界 | 类型化pending描述足够创建renderer；config_id确认；EOF叠加backpressure、连续两次配置变化与重复finish可完成排空 |
| PCM | 各路独立脉冲与音调的身份、数值、帧数与参考相符；源布局和后端输出排列有明确映射 |
| 增益 | dialnorm、DRC、noise generation 等实际使用选项逐项覆盖，原始元数据与已应用状态一致 |
| reset | 同配置新建实例与 reset 后重放一致；全部显式配置保持，压缩/滤波历史完全更新 |
| 时间 | PTS/timebase映射、负preroll、分块和drain等价；同一码流的不同容器裁剪视图保留相同核心PCM，宿主最终长度分别正确 |
| 后端边界 | 识别但不能解码的有效格式返回 unsupported，后端错误保留来源 |
| 分发 | 复核安装清单、链接依赖和可重复构建结果 |

E-AC-3 支持 [16、22.05、24 kHz 六块帧](formats/eac3-joc.md#半采样率互通)。JOC 3/4 的[移相模型](algorithms/joc-phase.md)覆盖 16、22.05、24、32、44.1 和 48 kHz。裸流的解码长度与有效内容长度分别记录。

**退出条件**：V1、V2、相关 V6 通过所声明矩阵。此时可交付基础声道工具，JOC 支持状态保持独立。

## 5. M2：流式场景与已知输入的 renderer

**产物**：不可变 SceneFrame、已验证信号绑定、起点状态及帧内更新、typed coordinates、显式 SpeakerLayout、工作线程 renderer、合成场景创建入口。

固定 libear 与通用 renderer 已验证 polar 对象（diffuse 经可选的 BS.2127 去相关），经 BS.2127 §10 转换的 Cartesian 对象，二者的 width/height/depth 尺寸与非单位距离，polar 对象的 channelLock、objectDivergence、zoneExclusion 与屏幕缩放、边缘锁定，以及 ADM 扬声器增益渐变与屏幕边缘锁定。分数采样端点保留源相位，`AdmDirectSpeaker` 消费标签、common pack、极坐标范围和频率元数据。通用 `DirectSpeakers` 床按身份直送，可用于 7.1.4、7.1.6、9.1.4 和 9.1.6。标准目标与自定义顶侧目标采用各自明确的参考路径，见[渲染合同](rendering.md)。ADM/BW64 读取链进一步验证真实文件、源身份、分块与 seek；更多属性和实时执行资格按独立范围推进。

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
| P0 | [DTS](formats/dts.md) | 已验证 Core、MA、固定四路高度的输出、降级与显式预卷。ABI 1.96 分别报告 [XLL 的 D.9 倍频参考](formats/dts.md#倍频参考能力)与有损 X96。[DTS-HD 文件](formats/dts.md#dtshd-文件)支持 1–8 个节目独立裁剪、跳转与兼容 Core 封装。`BRANCHPT` [分支点](formats/dts.md#创作标记)可按节目、样本位置和 `AUPRINFO` 名称查询，[分支播放](formats/dts.md#分支播放)已逐声道对照显式拼接。下一步核对外部制作的多节目文件与带分支表的原件。[ExSS 内嵌 Core](formats/dts.md#exss-内嵌-core)覆盖构造 19–21 的同步 AU，[多节目选择](formats/dts.md#exss-0-节目选择)支持独立资产和[多资产混音](formats/dts.md#exss-0-多资产混音)。[混音前动态范围压缩](formats/dts.md#混音前动态范围压缩)已核对逐帧与分段系数、码流上限和自定义增益。[混音中的 XLL 延迟](formats/dts.md#混音中的-xll-延迟)已验证逐轨兼容播放、切流、跨帧缓冲、预卷和快照回读。[内嵌 Core 分片](formats/dts.md#内嵌-core-分片)已验证同步距离 2、4、8、节目选择、双单声道、容器时间与随机访问。已用[合成向量](../tests/dts_core_alignment.py)逐样本核对跨 AU 的 Core 与 XXCH、XLL 残差及不同同步周期的混音，支持组内结束预卷。[空间呈现](formats/dts.md#内嵌-core-分片)已核对 7.1.4 及逐 AU 的点对象更新。[跨子流节目](formats/dts.md#跨子流节目)已覆盖四个 ExSS、八份资产、逐资产压缩和[替换组](formats/dts.md#xll-替换声道集)。连续读取可[继承静态字段](formats/dts.md#省略静态字段)。XLL 支持替换补充集合的并行下混矩阵。C、Python 和 CLI 可[在同一时钟族内混合多种采样率，最高 16 倍转换](formats/dts.md#异频资产)，包含跨 AU 的 Core 分组、末组排空和区间回读。后续验证发行流的分区与延迟，核对独立混音参考，扩展分层矩阵。[原生 Core](formats/dts.md#原生-core-与-xll-残差)支持常规帧、[双单声道和终止帧](formats/dts.md#双单声道和终止帧)、全频残差、固定高度与 HD 对象，独立于 DCA。已验证 ADPCM、高频 VQ、64 倍 LFE 残差、[混合精度的分层与并行逆下混](formats/dts.md#分层与并行逆下混)与原生读取器快照。[Core、ES 和 96/24](formats/dts.md#core-文件选轨和跳转)、[带 Core 的 MA 主床与固定 7.1.4](formats/dts.md#带-core-的无损声道床与固定高度)已支持选轨、分片 MP4 和跳转。已验证同一轨道上 48、96、192 kHz 三种呈现的时长和区间读取，以及[从首个无损帧起播](formats/dts.md#从首个无损帧起播)时的跨包历史与容器裁剪。96 kHz 参考合成与 192 kHz 双频带 XLL 已对照独立 WAV。32、44.1 kHz Core 的倍频残差已核对分步重构。[原生 HRA](formats/dts.md#原生-dts-hd-hra) 已用自写信号验证 XBR 与 X96 的组合、内嵌和外置 XXCH、两级后环绕下混还原、X96 零分配子带、128 倍低频插值及按 Core 原始采样率或 X96 倍频时钟区间渲染。[原生 Express](formats/dts.md#原生-dts-express) 支持独立 LBR 的音调、残差和低频合成，已验证四子带时域层、独立立体声与后续声道对的空间增益、成组量化的分段替换、共享主路与双路间的预测切换、重排后的中侧还原和交换、混合采样率下的容器跳转以及 C、Python 和 CLI 的独立节目与[内嵌立体声](formats/dts.md#express-内嵌立体声)选择。下一步验证有明确使用条件的非静音发行流，推进多资产混合、跨声道组的空间增益、多声道下混系数，以授权工具核对 [XXCH 和 X96 源编号](formats/dts.md#后环绕联合编码)及低带第二组绑定，用独立编码器核对 XLL 的跨位宽舍入及多主集合矩阵。已用合成信号验证主矩阵位于连续主组中的任意位置。[独立 XLL](formats/dts.md#原生-xll-主声道床) 已接入 C、Python 和文件 CLI，含初始静音、换流淡入与随机读取。已核对[16 个声道组](formats/dts.md#声道组与位置)、前高 5.1.2 的容器读取与布局冲突。后续用独立发行素材核对切流包序和增益曲线。[UHD XLL 点对象](formats/dts-uhd-objects.md)已有自写信号、逻辑索引、位置和渲染输出对照。已验证逐对象平滑、嵌套对象组、显式对象选择、多对象共用波形的叠加、类型 7 已登记点的停用、恢复和整块元数据位宽判断与手动选择、描述符 17 的直达声、普通及分片 MP4 的选轨、编辑与输出。已核对带检查点的扬声器与固定头位双耳随机访问。已按两种显式公式验证[呈现增益](formats/dts-uhd-objects.md#呈现增益)在扬声器和双耳渲染中的应用。[类型 7 新点登记](formats/dts-uhd-objects.md#新点的首次登记)支持两种显式读法。后续用独立编码器样本核对新点参数与缺省增益推导。[DTS-HD Mode 1 v1](formats/dts.md#dts-hd-mode-1-v1) 已验证双组波形与 7.1.4 床加点对象的混合场景。[HD Objects v1](formats/dts.md#dts-hd-objects-v1) 增加单层 5.1 D0 与双点 D1 Mode 0 的位置估算和跨帧增益。[D0 三分量与 D4 五点](formats/dts.md#lcr-分量与五点混合场景)已通过合成、独立解码与重排预卷测试。[HD 对象容器与随机访问](formats/dts.md#dts-hd-选轨和区间导出)覆盖 MKV、普通和分片 MP4、MOV。已验证[跨 AU 缓冲](formats/dts.md#xll-跨包缓冲)、同速 Core 过渡、对象与高度层的低位拆分、多段裁剪、跨段重复读取及残差预卷。十一种扬声器目标支持[声道床适配](formats/dts.md#适配扬声器布局)与顺序、区间渲染。[外部编码与母带对照](formats/dts-independent.md)覆盖跨包 XLL 的 7.1 和固定 7.1.4。后续用发行流核对各点混合模式、极区和连续轨迹，继续验证附加控制和跨帧缓冲。 |
| P0 | [DTS-UHD 声道床与声场](formats/dts-uhd-objects.md#声道床与波形顺序) | 已验证显式声道顺序、类型 4 适配矩阵、跨帧增益、REM 系数平滑与输入换绑、混合场景及区间输出。后续用厂商码流和独立 PCM 核对输入顺序、矩阵切换与 B 格式的 W 电平，核实缺省平滑参数。已验证[点声源 REM](formats/dts-uhd-objects.md#三维点对象的矩阵)与位置渲染之间的平滑切换，以及[吸附、排除与两种扩散模式](formats/dts-uhd-objects.md#增强点对象控制)。[径向扩散与画面联动](formats/dts-uhd-objects.md#画面联动与径向扩散)已核对扬声器、双耳与区间渲染。[PSR 自动布局](formats/dts-uhd-objects.md#选择-psr-auto)已核对 7.1、5.1.4、7.1.4。[近场与扩散](formats/dts-uhd-objects.md#近场与扩散)已用独立公式与实码流输入验证。[四种布局的性能对照](VALIDATION.md#psr-大角度扩散)覆盖静止和连续运动。[多对象 PSR](VALIDATION.md#psr-共享轨迹与独立轨迹)已覆盖混合次序、共享轨迹和失败重试。四种布局均已核对[短块与独立轨迹](VALIDATION.md#psr-短块与独立轨迹)的成对积分与分段计算。已为轨迹跳变索引候选射线并复用重启状态。后续降低多条独立轨迹同时运动时的短块耗时，测量设备持续负载。下一步用厂商输出核对声像、吸附边界、扩散增益、屏幕内外定位及距离响应 |
| P0 | [DTS-UHD 对象交互](formats/dts-uhd-objects.md#对象响度与交互控制) | 已验证逐对象响度、增益与角度范围、点群旋转、矩阵与共享波形隔离。下一步用可追溯的编码器和参考输出核对移动边界与混音优先级，验证替换及同类对象响度匹配 |
| P0 | [DTS-UHD 静态参数](formats/dts-uhd-objects.md#呈现响度与动态范围参数) | 已验证 XLL 分包、ACE 内联传输、三档压缩参数、跨同步帧复用和检查点恢复。[播放电平](formats/dts-uhd-objects.md#播放电平)已覆盖目标响度、显式曲线、联动检测、排空与区间读取。后续核对厂商编码器的扩展测量、预设曲线、检测时间常数和配对 PCM |
| P0 | [DTS-UHD XLL 节目选择](formats/dts-uhd-objects.md#选择节目) | 已用 48/192 kHz 合成流核对[失步后的 PBR 重启](VALIDATION.md#dts-uhd-裸流同步定位)。单流多呈现、同一 AP 分块、直接依赖、显式对象掩码、预测帧首次选中对象、录音棚参考信息、[播放中新增点](formats/dts-uhd-objects.md#新点的首次登记)、MP4 目录及随机访问已用合成信号验证。[四倍频双频带](formats/dts-uhd-objects.md#双频带波形重构)已验证裸流、MP4、区间读取和扬声器 PCM。[峰值码率缓冲](formats/dts-uhd-objects.md#峰值码率缓冲)已验证初始静音、预取与跨包恢复。下一步用外部编码器和独立输出核对调度、双频带、分块、依赖掩码、增益及重同步 |
| P0 | [IEC 61937 与设备适配](TRANSPORT_API.md) | 独立传输 ABI 1.10 已支持压缩流封装、按帧交付、离线校验与 [DTS Type IV 分块接收](TRANSPORT_API.md#接收-dts-type-iv)。接收器已验证跨 AU 改变突发数、三帧周期暂停及[任意字节切入与丢片恢复](TRANSPORT_API.md#从任意字节恢复)。已用[逐块时钟](VALIDATION.md#dts-type-iv-采集时钟)验证整帧丢失、重新锁定、预取和恢复后的 PCM。已对照 [AndroidX 的 234 个访问单元](formats/dts-transport-reference.md#外部时间戳与重同步)及多呈现分片 MP4。后续用设备采集的连续时钟与接收机输出核对恢复时刻。[兼容 Core 提取](TRANSPORT_API.md#提取兼容-core)已验证节目映射、资产换序、跨 AU 重组和同步字恢复。[Type IV 单突发](TRANSPORT_API.md#dts-hd-type-iv)已核对三种基础时钟、双通道与八通道载波。[DTS-UHD 多突发](TRANSPORT_API.md#dts-uhd-多突发)已核对跨周期重组、原始 AU 和普通及分片 MP4 的 Profile 3 完整声道混音。[FFmpeg 互通](TRANSPORT_API.md#离线封装与解包互通)已覆盖压缩帧往返、Type IV 变周期封装和 TrueHD MAT 1.0 时钟回绕。[独立 ExSS 与 DTS-UHD](TRANSPORT_API.md#独立-exss-与-dts-uhd-的外部对照)已核对样本边界、载荷往返及独立 XLL 和 LBR 的载波字节。[独立软件接收](TRANSPORT_API.md#独立-exss-软件接收)还原 184 个 AU，FFmpeg 直接解出 77 个 AU，预取 XLL 裸流有 6 个 PCM 起点提前，分片 MP4 时钟吻合。OOA 原生路径另核对 184 个 AU 和 254 次区间读取。DTS-UHD 多突发的六种周期及载波已与 FFmpeg 通用 IEC 写入器核对，[第三方 IEC 解析器](TRANSPORT_API.md#dts-uhd-的-iec-软件接收)提取 2,124 个突发，本地重组 546 个 AU。[连续 FEFE](TRANSPORT_API.md#连续-fefe-输入与时钟)经 Amlogic 提片、Media3 分帧核对 512 个 Profile 2 AU 及 24 次跳转。[MediaInfoLib](TRANSPORT_API.md#profile-3-逐片分帧)已从 108 个分片划分 18 个无预取 Profile 3 AU。[X88 裸流扫描](TRANSPORT_API.md#预取流连续分帧与冷启动)已划分 32 个预取 AU，按突发序号与 FTOC 同步恢复两组各 48 个 AU，OOA 5.1 输出已核对 163,840 帧。分块适配器在 320 个切入位置保留 8,896 个分片。项目的[预取字段分帧测试](TRANSPORT_API.md#预取流连续分帧与冷启动)另核对 raw 和 FEFE 的 64 个物理 AU 及 32 次同步帧起步。[MediaInfoLib 同步层](formats/dts-transport-reference.md#预取流的物理边界)从连续压缩字节划出相同的 64 个物理 AU，完整解析器报告 24 个块。仍需第三方原生多突发封装器和 MBControl 时钟对照。macOS 和 Windows 可查询候选格式及设备时序，已离线核对 MAT 1.0 的变长读取和整块交付。[macOS 适配器](formats/hdmi.md#macos-iec-输出适配器)已验证 AC-3、E-AC-3 和 TrueHD MAT 1.0 的模拟回调、时钟与中断。[Windows WASAPI](formats/wasapi.md)已通过五类载波的内存端点交付与交叉链接。[多突发与暂停时钟](formats/dts-transport-reference.md#暂停突发与-mbcontrol-名义延迟)已离线复算。[周期切换](formats/dts-transport-reference.md#切换发送端的突发周期)已用两个独立接收组件核对 120 次切换及 20 次停送。WASAPI 的[跨事件超时](formats/wasapi.md#末包时钟和恢复)已用模拟端点核对。已验证 DTS Type IV 错误周期提前恢复、WASAPI 队首格式探测、[丢失与恢复](formats/dts-transport-reference.md#丢失与恢复测试)和同载波内节目参数变化时的队列边界。后续核对第三方原生控制字、实测协商、时钟、解码与切换恢复 |
| P0 | ADM/BW64 | `adm_direct_polar_v1` 提供点对象和 ADM DirectSpeakers 的实际 TrackUID/PCM 绑定、programme、精确块时序、分块与 seek。通过 [C11 宿主接口](HOST_API.md#admbw64-的-c-接口)和实验性 C++ SDK 消费；以独立数值对照、安装迁移和各平台构建结果验收 |
| P0 | 既有格式和接口 | 新依赖组合下保留 JOC 原生 profile、旧 C ABI 和独立宿主行为 |
| P1.1 | IAMF 与 OAR | 已实现原始 IAMF 与 OAR 的 [C 宿主入口](HOST_API.md#iamfoar-的-c-接口)，Linux、macOS 与 Windows 的完整 SDK 均通过迁移后的[独立 C11 安装消费](../tests/installed_iamf_c/README.md)，见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)。ABI 1.5 加入描述符目录与 MP4 中 IAMF 轨的样本表 |
| P1.2 | 耳机渲染 | JOC 可经 7.1.4 虚拟声道床输出双耳。OAR 已提供 48 kHz 双耳输出，块长为 32–16384 样本，位置每块更新一次。通用场景（ADM、HOA、声道床等）经 libear 的虚拟扬声器接到同一双耳渲染器，帧长不限，C、Python 与 ADM 命令行可用，见[双耳输出](rendering.md#双耳输出)。三套嵌入滤波器按名称选择，记录来源、映射与摘要，场景渲染可在播放中切换；其测量来源数据集尚未公开。两条双耳路径接受宿主给出的头部姿态，相邻姿态间插值，每块更新。通用场景和 DTS 宿主索引支持[动态头姿快照](HOST_API.md#双耳头姿快照)。外部 HRTF/BRIR 数据另行验收 |
| P1.3 | 通用 HOA 场景绑定 | [ADM 静态 HOA](formats/adm-bw64.md#静态-hoa-声场)支持文件、逐帧输入及 1 至 7 阶[近场补偿](rendering.md#hoa-近场补偿)。IAMF 场景元素已有原生 OAR 路径，并绑定为通用场景的 HOA 元素（ACN/SN3D，C 与 Python 接口可读出与创建），通用场景渲染器按 BS.2127 的 AllRAD 设计解码到扬声器，双耳输出经虚拟扬声器得到 |
| P1 | S-ADM | [C ABI 1.50](HOST_API.md#s-adm-的-c-接口)、Python 与实验性 C++ SDK 读取[帧序列](formats/adm-bw64.md#s-adm-帧序列)，按独立 PCM 时钟处理局部时间、分段、增量更新、预告静态段丢失和重同步。ABI 1.51 增加[文件内的连续 S-ADM](formats/adm-bw64.md#bxml-与-sxml)。ABI 1.52 支持[按传输 ID 选轨](formats/adm-bw64.md#选择传输映射)。ABI 1.53 支持[同一采样时钟下的多接口](formats/adm-bw64.md#多接口同步输入)。ABI 1.55 支持[直接矩阵的时序与延迟](formats/adm-bw64.md#direct-matrix)。ABI 1.56 增加[矩阵链](formats/adm-bw64.md#编码与解码矩阵链)与 [Cartesian 对象声像](formats/adm-bw64.md#cartesian-坐标)。ABI 1.57 支持时变编码矩阵的双级时序与延迟历史。ABI 1.58 支持[变量绑定与整半周相移](formats/adm-bw64.md#矩阵变量和极性)。ABI 1.59 增加[离线 FIR 相移](formats/adm-bw64.md#文件矩阵相移)。ABI 1.60 的[直播矩阵相移](formats/adm-bw64.md#直播矩阵相移)已核对双级预读、排空、跨接口换轨及断流。C++ SDK 增加按本库分片约定的[离线接收](formats/adm-bw64.md#离线接收)，处理有界重排、丢失、重复与多点校准后的媒体时间对齐。ABI 1.117 可在新快照生效时更换[对象设置](HOST_API.md#adm-对象交互)。后续核对独立制作工具的矩阵插值、分段与对齐点、异步时钟和实际网络传输 |
| P1 | [TrueHD 对象音频](formats/truehd.md) | 六档兼容呈现采样率、48/96 kHz 第四呈现源信号、14 种扬声器预设及[自定义极坐标输出](rendering-oamd.md#极坐标输出)、48 和 96 kHz 输入的 48 kHz 双耳输出与快照、SMPTE 文件头、[AC-3 伴随帧](formats/truehd.md#交织的-ac-3-伴随帧)、MKV 显式分段与[跨节目跳转](formats/truehd.md#跨节目读取-mkv)、MP4 多段编辑、首尾与段间静音、交错分片、跨片时钟取整和本地 DASH 媒体段已验证。两首发行曲共三轨的源列 PCM 与独立参考一致。C、Python 和 C++ 宿主可逐块送入 DASH 媒体段，跨样本、分片和媒体段重组 AU，处理乱序、重试、取消、重复片和声明的断点。后续重点是活动 ISF 与混合床发行样本、独立商业渲染参考和真实服务分段 |
| P0 | [DTS-UHD ACE](formats/dts-uhd.md) | 实验性解码覆盖固定声道分组的[单流集及 ID 切换](formats/dts-uhd.md#流集切换)、44.1/48 kHz、长短窗、全频与低频合成。已核对自写信号和 AndroidX 的帧边界、预卷、十路输出以及普通和分片 MP4 的编码顺序。C 和 Python 支持预卷、快照、轨道掩码、[部分声道提示](formats/dts-uhd.md#部分声道提示)及渲染。已核对短窗单侧频谱能量和[长时预测的两种标志读法](formats/dts-uhd.md#长时预测标志)。[文件工具](formats/dts-uhd.md#文件检查和渲染)支持 `dtsx`、`dtsy` 完整混音选轨、多段编辑和区间导出。C++ 已按顺序输出核对[跨同步帧的区间读取](formats/dts-uhd.md#按区间读取)和末帧排空。完整混音增益已按 61 档码值验证。显式平滑码和按布局替换支持已知输入行序或行置换不变的矩阵。仅含低频通道时支持零行矩阵。未知且影响输出的行序与全频输入的缺省平滑参数待独立参考。拆分的左右单声道已验证 158 种合法排列，重叠的呈现头可由 `udts` 或完整来源记录消歧。[预算复算](formats/dts-uhd.md#从模型-4-约束上帧配额)给出两条模型 4 差分链的初始配额约束。[两种实验精化规则](formats/dts-uhd.md#首轮精化)已用独立读码和非同源对照测试。[模型 2 的跨帧约束](formats/dts-uhd.md#模型-2-的跨帧约束)显示局部峰值公式在给定条件下不足以解释高带配额。[首轮超支下界](formats/dts-uhd.md#允许负余额时的跨帧下界)已覆盖模型 0、2 到 4 的过渡。[单声道差分链](formats/dts-uhd.md#单声道第-20-带对差分码的影响)将 AU 166 的越界定位到 AU 164 的末带配额。[分量预算实验](formats/dts-uhd.md#向量分区与中侧预算)改善了 AU 187–233 的中侧关系。[长窗中心映射](formats/dts-uhd.md#长窗的带内索引)通过四段样本的分区对照，[同码与纯中约束](formats/dts-uhd.md#用纯中分区约束模型-0-的截距)得到 AU 164 两对流的截距上界。[逐带包络](formats/dts-uhd.md#逐带包络复算)可读完 AU 166。[高频双带约束](formats/dts-uhd.md#两个高频带的配额约束)在纯中和共同增量假设下排除同宽一阶包络及一类固定扩散。ABI 1.98 将[逐带包络配置](formats/dts-uhd.md#宿主频谱配置)接入宿主、文件渲染和区间读取。AU 185 第一对的第 17 带在共享尾码假设下仍差至少 47 位。下一步核对频谱分裂与码字边界，继续核对位分配切换、多对立体声的源顺序和独立参考 PCM |
| P1 | [MPEG-H](formats/mpegh.md)、[AC-4](formats/ac4.md) | 支持裸流及普通和分片 MP4 的目录检查。已核对 AC-4 [两片与四片对象解码](formats/ac4.md#分片对象解码)、[SIMPLE/ASF](formats/ac4.md#simpleasf-解码)的单声道、立体声、5.0、5.1、7.0、7.1、重采样、[电影时间轴裁剪](formats/ac4-mp4.md#按电影时间轴导出)及 C 和 Python 宿主读取。CLI、文件 C 接口与 Python 支持按呈现布局[混合主节目与解说](formats/ac4.md#主节目与解说混合)。已核对 MPEG-H 预卷及裁剪、裸流提示音 PCM 和[主节目频谱向量](formats/mpegh-reference.md)。[MPEG-H 主节目](formats/mpegh-main.md)支持长窗、分组短窗、左右独立选窗、相依帧、KBD、TNS、共窗 M/S、预卷及连续经过多个随机访问点。[声床矩阵](formats/mpegh-main.md#声床下混矩阵)可按 CICP 目标选择。主动模式需显式启用。[声道组](formats/mpegh-main.md#声道组和扬声器顺序)已验证 SCE、CPE、LFE 同帧交付，含移位声道对和显式 9.1.6 布局。AC-4 [直接对象](formats/ac4.md#直接编码的动态对象)已验证 1、2、3、5 路信号、[独立 OAMD 绑定](formats/ac4-oamd.md)及[点对象渲染](formats/ac4-scene.md)。[A-JOC](formats/ac4-ajoc.md)已核对帧率索引 0–13 的静态下混与[自适应下混](formats/ac4-ajoc.md#自适应下混)、干湿声重构、独立 LFE、内嵌 OAMD 与跨帧交付。[MPEG-H 点对象](formats/mpegh-main.md#低延迟对象元数据)已验证低延迟 OAM 的信号绑定、跨帧增益与扬声器混音。[自适应 Core 和 Full](../tools/ac4_interop/README.md)已核对第二套解码器的信号次序和属性。[对象扩散](formats/mpegh-main.md#对象扩散)支持带优先级的三轴绝对更新与逐样本渲染。[一至三阶固定 HOA](formats/mpegh-main.md#固定环境声场)已验证从频谱到 ACN/N3D 的还原及场景输出。[单流交互](formats/mpegh-main.md#场景交互)已验证按组调节增益、选择预设和切换成员。[对象位置和下混条件](formats/mpegh-main.md#对象位置和下混条件)已核对增益、极点与跨帧插值。AC-4 的[五分格坐标](formats/ac4-oamd.md#扩展精度位置)已验证直接对象和 A-JOC 的预测、时序及扬声器输出。[扬声器分区](formats/ac4-scene.md#扬声器分区与吸附)与[水平发散](formats/ac4-scene.md#水平发散)已覆盖九种布局、停用与复用、跨帧增益。已验证[组时序](formats/ac4-oamd.md#a-joc-组时序)、[预测立体声](formats/mpegh-main.md#预测立体声)以及本地节点表上的[方向型重构](formats/mpegh-main.md#方向与环境混合声场)。[AC-4 呈现选择](formats/ac4.md#选择呈现)覆盖声道、直接对象和 A-JOC，以及不同分片率的同轨节目。[多节目回放](HOST_API.md#ac-4-多节目切换)已核对混合分片率和排空期间切换。MPEG-H 已实现[可变环境分配](formats/mpegh-main.md#可变环境分配)。[标量向量](formats/mpegh-main.md#标量量化向量)已核对传输槽、插值与环境交接。[同槽方向与向量切换](formats/mpegh-main.md#同槽方向与向量切换)按编码端的合成窗验证，另列解码参考差异。AC-4 已核对 [Part 2 声道组](formats/ac4.md#part-2-声道组)与对象节目的混合分片时钟。已核对 AC-4 [内嵌呈现](formats/ac4.md#内嵌呈现)的分片、时钟和元数据，以及 MPEG-H [Huffman 标量向量](formats/mpegh-main.md#huffman-标量向量)的预测和插值。[向量码本](formats/mpegh-main.md#码本量化向量)已覆盖 0、1、2、3、7。[AC-4 对象宽度](formats/ac4-scene.md#对象宽度)已接入分区、发散和节目切换。已核对[屏幕锚定](formats/ac4-scene.md#屏幕锚定)与高度禁用的处理顺序。[HOA 全带预测](formats/mpegh-main.md#全带空间预测)已核对多目标预测、环境交接及跨帧编辑。源号空项和非连续传输槽已按传输槽身份解码，空项后的增益次序由 OOA 定义。增益码按补码读取，最高位为 1 的码为负增益，位表示由 OOA 定义。补码读法和转纯向量时的预测历史仍需独立解码器确认。下一步核对厂商角度零点、多槽索引与外部渲染器的扩散几何，依据 A-JOC 的[独立时差测量](../tools/ac4_interop/README.md#固定参考版本的结果)与[可选校正](formats/ac4-scene.md#对象更新对齐)继续验证 AC-4 电平、时间原点、外部分片流、吸附参考和主辅节目混合的外部对照 |
| P2 | 实时 MAT 2.0、空间处理 | [EDID 及 WASAPI 描述符](formats/hdmi.md)已具备离线对照。实时编码仍需可核对的 PCM 与对象输入、编码规则和硬件参考。大布局、上混、虚拟化和耳机渲染按各自算法验收 |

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
