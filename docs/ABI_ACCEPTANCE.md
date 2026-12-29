# libooa C ABI 验收

0.3.0 的 ABI 1.135 处于开发预览。下表按 [API 设计第 10 节](API_DESIGN.md#10-abi-冻结前的验收)核对可执行测试，范围以[公开头文件](../include/ooa/ooa.h)和[宿主契约](HOST_API.md)为准。表中“已覆盖”指所列实现有对应行为测试。正式冻结还需要在[支持平台](PROFILE.md#支持平台)上以同一候选版本验收，并由两个实际消费者验证待冻结的接口与行为。

## 逐项核对

| 项目 | 证据 | 判定与缺口 |
| --- | --- | --- |
| C 与跨语言 | [C11 安装宿主](../tests/installed/README.md)、[C++20 调用 C 表](../tests/abi/1.5/stream.cpp)、[独立 ctypes](../tests/c_api_ffi.py) 和 [Python 封装](../tests/python_wrapper_tests.py)实际调用共享库。[C 边界](../tests/c_api_allocation_tests.cpp)与 [ADM 读取](../tests/adm_c_api_allocation_tests.cpp)通过静态链接注入真实的分配异常，核对状态、句柄、位置和恢复。 | [OAMD 计划](../tests/oamd_plan_c_api_tests.cpp)在创建、首次准备和从立体声扩展到 9.1.6 时注入分配失败。替换失败后旧尾帧失效，重置并复用同一槽的 16 路 PCM 与串行渲染逐位相同。其他后端异常跨 C 边界的映射仍需验证。 |
| 版本 | [C 前缀测试](../tests/c_api_tests.c)核对错误主次版本、未知必需标志及重复写入短输出。[ABI 1.5 宿主](../tests/abi/1.5/host.c)核对表尾前后一字节、两个不同大小的描述共用加宽步长和采样步长默认值。构建树和安装目录均运行 1.1 至 1.8 头文件编译的 C 宿主。 | 已覆盖这些前缀与协商规则。另有 [1.4 二进制](../tests/abi/1.4/clients/README.md#旧二进制)、下文的 1.5 双向换库和[稳定版验收矩阵](#稳定版验收矩阵)。正式候选仍需三平台的矩阵报告。 |
| 输入 | [旧表流测试](../tests/abi/1.5/stream.cpp)用同一码流分别输入完整 AU、整段字节、单字节和固定种子的随机分块。AU 整包接受，字节流按消费数推进，遇到 `OOA_NEED_OUTPUT` 确认零消费，先取输出再原样重试。两路重构 PCM 覆盖预滚动和滤波尾部，按样本比较。[播放宿主](../tests/player_host.c)另对照 1、7、4096 字节分块和连续播放。 | 已覆盖三 AU 合成流和播放宿主用例。 |
| 帧所有权 | [持续流测试](../tests/stream_lifetime_tests.cpp)在 decoder reset 和销毁后重读保留帧的 PCM、元数据和来源。[跨线程测试](../tests/abi/1.5/frame_threads.cpp)让两个线程分别持有引用并读取同一场景帧，最后由工作线程释放，通过该线程的 `operator delete` 观察句柄回收。 | 已覆盖。线程测试使用静态链接的 C 接口，回收观测限于帧句柄。 |
| 时间 | [旧表流测试](../tests/abi/1.5/stream.cpp)从 90 kHz 时钟的 `2^53 + 1` tick 起步，以 720 kHz 整数时钟核对 48 kHz 帧时间。[原生时序](../tests/c_api_metadata_tests.cpp)核对 JOC 配置 0…4 的负起点、尾长与有效区间。[渲染测试](../tests/oamd_renderer_tests.cpp)覆盖跨帧斜坡，[场景 C 测试](../tests/scene_c_api_tests.c)覆盖时钟极值附近的单样本变化。[CLI](../tests/cli_tests.py)将同一 3072 样本输入的两种 MP4 编辑分别与原始 PCM 切片比较，并测 Matroska 整块裁剪和 raw 内容长度未知。 | 已覆盖所列时基和裁剪场景。容器裁剪归宿主，解码器交付 codec 有效区间。 |
| 增益 | [旧表流测试](../tests/abi/1.5/stream.cpp)为同一 JOC 数据设置 `x=5, y=0`。两种策略分别给出 2 和 1，核对 `frame_gain`、reset 后的记录、两路 PCM 的 2 倍幅度关系及各自折叠到立体声的 0.5 系数。尾帧只带后端记录。[重构向量](../tests/joc_signal_decoder_tests.cpp)另测增益变化与 LFE。 | 已覆盖该组合。后端 DRC、target level 和 heavy compression 的公开记录对应关闭状态。可变增益斜坡与 LFE 的独立数值对照位于重构组件层。 |
| 布局 | [C11 宿主](../tests/c_api_tests.c)核对 2、6、8、10 等实际缓冲、短容量零提交和原帧重试。[扬声器几何](../tests/renderer_tests.cpp)和 [CLI](../tests/cli_tests.py)区分侧、后、顶前、顶侧方向。[计划执行](../tests/oamd_plan_c_api_tests.cpp)对照 14 种具名布局与 64 路自定义阵列的平面及交错输出。 | 已覆盖离线 PCM。物理设备与接线由宿主验收。 |
| 语义 | [元数据与诊断](../tests/c_api_metadata_tests.cpp)分别触发未知 OAMD 元素、未支持版本、损坏 AU、截断输入和绑定缺口。检查模式保留可解析的独立载荷及原始位位置，严格模式拒绝缺少必要语义的场景。[解码会话](../tests/decoder_session_tests.cpp)核对部分可解析的输入。 | 部分覆盖。未知元素以 `OOA_UNSUPPORTED` 和 `OOA_ISSUE_UNKNOWN_ELEMENT` 表示。[构建能力查询](HOST_API.md#构建能力查询)按返回状态和 `supported` 区分可用、关闭和运行库无法识别。[单帧试算](HOST_API.md#单帧渲染能力)按实际目标和帧报告三态，跨帧行为由会话测试覆盖。表列[排除项](PROFILE.md#排除项与诊断)已用合成输入经 C 接口验证，其他编码链的组合输入与诊断优先级仍需外部语料。 |
| 生命周期 | [解码会话](../tests/decoder_session_tests.cpp)、[C11 宿主](../tests/c_api_tests.c)、[播放宿主](../tests/player_host.c)和 [Python](../tests/python_wrapper_tests.py)覆盖首次配置、错误 ID、重复 finish、EOF 与待确认配置并存、连续两次配置变化、过期 epoch、seek 和重置。取消及故障恢复见[持续流测试](../tests/STREAM_LIFETIME.md)。 | 已覆盖这些状态序列。新计划的失效、生产端销毁后重放和容量重试见[计划测试](../tests/oamd_plan_c_api_tests.cpp)。 |
| 节目与空间上下文 | [C11 宿主](../tests/c_api_tests.c)选择两个可辨识节目，[Python](../tests/python_wrapper_tests.py)对照 PCM 并请求缺席节目。[场景 C 测试](../tests/scene_c_api_tests.c)区分参考屏幕和重放屏幕，[几何测试](../tests/renderer_tests.cpp)对照名义与实装方向，[OAMD 坐标测试](../tests/oamd_coordinates_tests.cpp)覆盖缺失必要屏幕。 | [C 表回放](../tests/c_api_metadata_tests.cpp)验证 OAMD 缺少屏幕时零提交、保留缓冲、重置诊断，拒绝实装方位偏差。补齐屏幕后以反序 5.1.2 重放原帧，逐样本核对八路增益与首段斜坡。覆盖所列离线上下文。 |
| 故障注入 | [旧表流测试](../tests/abi/1.5/stream.cpp)在交付首帧后，分别注入超长 AU、CRC 错误与 OAMD 保留字段。核对输入、基础解码与绑定阶段的消费计数、诊断位置、错误后拒绝、reset 后完整重放及销毁后首帧的借用 PCM。[分配失败](../tests/c_api_allocation_tests.cpp)核对消费和提交计数。[场景 C 测试](../tests/scene_c_api_tests.c)注入处理和尾部数值溢出，检查整块弃用与重置。 | 已覆盖这些故障及恢复路径。 |

## 核心 ABI 1.135

`query_frame_render` 追加在 `oar_set_speaker_target` 后。[原生渲染](../tests/c_api_tests.c)对同一 ISF 帧试算五种 9.1.6 算法，核对实际输出与拒绝槽位。[场景测试](../tests/scene_c_api_tests.c)覆盖关闭后端、epoch、计划模式和短结构；[IAMF](../tests/iamf_c_api_tests.c)核对输出声道与滤波延迟；[ACE](../tests/dts_ace_host_tests.c)验证未绑定输入返回信息不足。

[分配失败测试](../tests/c_api_allocation_tests.cpp)覆盖 AC-4 重置和 JOC 预读、帧交付及排空，核对失败所在的输入区间。头姿更新在双耳排空或失败后返回 `OOA_INVALID_STATE`；重置后进入新时段。

文件 ABI 1.8 在 `ooa_io_config` 末尾追加[原生算法选择器](FILE_IO.md#选择原生渲染算法)。[文件宿主](../tests/io_host.c)覆盖旧前缀、显式选择和不完整的选择器。文件函数表和传输 ABI 1.10 保持原布局。

## 核心 ABI 1.134 与文件 ABI 1.7

`ooa_truehd_config` 和 `ooa_io_config` 在末尾追加每耳 ACN 响应、值数和采样率。两张函数表与传输 ABI 1.10 保持原有布局。使用 `OOA_TRUEHD_EXTERNAL_FILTERS` 需要完整的新配置。旧前缀继续使用内置响应。

- [C11 宿主](../tests/truehd_c_api_tests.c)核对创建后释放系数、输入和输出时钟、半速与同速、重置和排空。[独立卷积](../tests/truehd_c_api.py)核对左右耳响应。
- [检查点](../tests/truehd_seek_host.cpp)和 [Python 读取器](../tests/truehd_feed.py)核对滤波历史与预排头姿。[文件接口](../tests/truehd_file_io.py)覆盖跨段、裁剪、跳转及导出。

## 核心 ABI 1.133

函数表、文件 ABI 1.6 和传输 ABI 1.10 沿用原有布局。

| 入口 | 请求 | 行为验证 |
| --- | --- | --- |
| `OOA_CAP_AC4_MAIN_GROUPS` | 零标志 | [混合主节目](../tests/ac4_adaptive.py)对齐声道与对象组。`ooa_ac4_block` 尾部追加 `uint64_t channel_signal_mask`，新模式要求完整字段。[C11 宿主](../tests/ac4_host.c)覆盖旧前缀、短块重试和多呈现数组的步长 |
| `OOA_CAP_MPEGH_FD_HOA` | `OOA_MPEGH_FD_MAE` | [交互测试](../tests/mpegh_mae.py)核对纯声场与混合场景的成员编号、切换和增益，逐路检查整场 ACN 输出 |

## 核心 ABI 1.132 与传输 ABI 1.10

核心沿用 1.131 的结构和函数表。传输表在 `peek_output_info` 后追加接收入口，传入 1.9 的容量时仍只写 1.9 前缀。

| 入口 | 请求 | 行为验证 |
| --- | --- | --- |
| `OOA_CAP_MPEGH_FD_HOA` | `OOA_MPEGH_FD_OBJECTS` | [MPEG-H LC](../tests/mpegh_hoa.py) 对照声床、干声、OAM 更新和 ACN 分量，含分片和预卷 |
| `OOA_CAP_AC4_AJOC_MAIN` | 零标志 | [A-JOC 主节目](../tests/ac4_adaptive.py) 对照组增益、LFE 排序、分片时钟与主节目 PCM |
| `ooa_transport_get_api` | 最低版本 1.10 | [C11 宿主](../tests/transport_host_tests.c)验证表容量与时钟，[接收测试](../tests/transport_unpack.py)验证跨周期拼接、STOP、采集中断和失锁后恢复 |

## 核心 ABI 1.131 与文件 ABI 1.6

两张函数表保留原有布局。`ooa_oar_config` 与 `ooa_io_config` 仅在尾部追加字段。宿主传入旧长度时沿用命名双耳滤波器和连续编码时钟。

| 入口 | 请求 | 行为验证 |
| --- | --- | --- |
| `OOA_CAP_OAR_RENDER` | `OOA_OAR_EXTERNAL_FILTERS` | [C 宿主](../tests/iamf_c_api_tests.c)在创建后改写两耳响应，核对输出增益、尾部、重置和短缓冲重试 |
| `OOA_CAP_MPEGH_FD_HOA` | `OOA_MPEGH_FD_BED` | [混合声场](../tests/mpegh_hoa.py)逐路核对声床顺序、ACN 分量与传输槽数不同的情况 |
| `OOA_CAP_AC4_AJOC_SUBSTREAMS` | 零标志 | [同组子流](../tests/ac4_adaptive.py)分别核对矩阵、信号编号、时钟和对象更新 |
| `ooa_io_get_api` | 最低版本 1.6 | [Matroska 文件](../tests/truehd_file_io.py)核对分段索引、跨接缝跳转与导出、全裁空和双耳抽取相位 |

## 核心 ABI 1.130

C 函数表、配置结构与能力编号沿用 1.129。以下组合通过 `query_capability` 的 `required_flags` 协商。旧库遇到未知组合返回 `OOA_UNSUPPORTED`。

| 能力 | 标志 | 宿主验证 |
| --- | --- | --- |
| `OOA_CAP_IAMF_DECODE` | `OOA_IAMF_HEADPHONE_LAYERS` | [选择和重置](../tests/iamf_host_c_api_tests.c)覆盖按元素选层、参数冲突后保留待取帧以及双耳排空 |
| `OOA_CAP_MPEGH_FD_BED_DOWNMIX` | `OOA_MPEGH_FD_MAE` | [交互视图](../tests/mpegh_host.c)覆盖自动选择矩阵 ID、容量不足及重试 |
| `OOA_CAP_AC4_OAMD` | `OOA_AC4_OAMD_BALANCE` | 仅用于查询。[动态点测试](../tests/ac4_anchors.py)覆盖前后平衡与布局衰减 |

直接使用 [AC-4 C++ 探测结构](../include/ooa/ac4_probe.hpp) 的程序需重新编译，`Ac4Trim` 增加了两层前后平衡值。

## 核心 ABI 1.129

函数表与能力 ID 沿用 1.128。两项扩展均由[换库宿主](../tests/abi/acceptance/host.c)按运行库版本和能力协商。

- `ooa_ac4_config` 在 `trim_layout` 之后追加 `trim_screen`。只有 `OOA_AC4_OAMD_SCREEN_TRIM` 置位才读取。[多节目测试](../tests/ac4_host.c)核对固定步长数组中的新旧记录前缀、复位和节目选择。
- `ooa_mpegh_block` 在 `uniform_spread_mask` 之后追加 `bed_group_start_mask`。部分 64 位 ABI 复用原尾部填充。宿主应先查询 `OOA_MPEGH_FD_BED_GROUPS`，再用该标志创建读取器。[输出容量测试](../tests/mpegh_host.c)检查短块拒绝和重读，[场景测试](../tests/mpegh_oam_render.py)核对重复扬声器及跨组环绕映射。

## 核心 ABI 1.128

函数表、结构布局和能力 ID 沿用 1.127。[换库宿主](../tests/abi/acceptance/host.c)在新旧库上分别检查以下两项。

- [DTS Express](HOST_API.md#原生-dts-express)独立声道床可在 `ooa_dts_config.required_flags` 选择 `OOA_DTS_EXPRESS_LFE16` 或 `OOA_DTS_EXPRESS_LFE24`。旧库拒绝这两个标志。默认仍读取节目声明。
- [可变 HOA](formats/mpegh-main.md#可变声场的末片时钟)用 `OOA_MPEGH_FD_METADATA_AT_END` 查询 `OOA_CAP_MPEGH_FD_HOA_VARIABLE`。旧库返回 `OOA_UNSUPPORTED`。新库关闭解码模块时，查询成功且 `supported` 为零。

## 核心 ABI 1.127

[C 宿主](../tests/abi/acceptance/host.c)分别查询多组声床下混和吸附位置的布局 trim。函数表、结构大小和能力 ID 沿用 1.126。新宿主连接旧库时，新增的查询返回 `OOA_UNSUPPORTED`。新库在关闭对应模块时返回 `OOA_OK` 并将 `supported` 置零。

- [MPEG-H](../tests/mpegh_host.py)用多个声道组验证增益、跨帧状态、裁剪和重置。`OOA_MPEGH_FD_GROUP_DOWNMIX` 仅用于查询。
- [AC-4](../tests/ac4_host.c)用上层与中层等距、跨越等距点及高度禁用的实际坐标检查吸附增益。联合查询使用原有布局和分区标志。

## 核心 ABI 1.126

`OOA_CAP_MPEGH_FD` 新增独立查询标志 `OOA_MPEGH_FD_BASELINE`。结构、函数表和能力 ID 保持原有布局。[旧宿主换库测试](../tests/abi/acceptance/host.c)按头文件版本选择查询。[C 宿主](../tests/mpegh_host.c)与 [Python](../tests/python_wrapper_tests.py)核对能力，含[声床](../tests/mpegh_bed.py)与[对象](../tests/mpegh_oam_render.py)的输入分别校验 PCM 和适用级别。

## 核心 ABI 1.125

函数表沿用 1.124。`ooa_ac4_config` 在 `presentation` 后追加 `uint32_t trim_layout`。只有设置 `OOA_AC4_OAMD_LAYOUT_TRIM` 才读取这一字段。旧结构在部分平台的尾部填充与新字段重合，`struct_size` 相同的宿主也需按标志区分。

- [换库宿主](../tests/abi/acceptance/host.c)用两份带非零尾部字节的旧配置注册节目并选择第二项，再单独为第二项请求布局衰减。旧库拒绝未知标志。
- [JOC](../tests/c_api_metadata_tests.cpp)逐档检查配置 0–4 的有效区间、延迟与尾长。`OOA_JOC_PHASE_HALF_RATES` 单独报告三档半采样率。
- [MPEG-H](../tests/mpegh_host.c)以 `OOA_MPEGH_FD_OAM_PREROLL` 查询独立帧的预卷轨迹复用。相依帧仍使用 `OOA_MPEGH_FD_OAM_REUSE`。

## 核心 ABI 1.124

函数表和公开结构保持 1.123 布局。[C 宿主](../tests/abi/acceptance/host.c)分别查询 MPEG-H 主动下混与 AC-4 自定义衰减。旧库遇到新标志时返回 `OOA_UNSUPPORTED`。

- [MPEG-H](../tests/mpegh_host.c) 用显式选项开启主动矩阵。输入均衡另行选择。检查首块预读、裁剪、排空、重置和被动输入的即时交付。
- [AC-4](../tests/ac4_anchors.py) 对照原始增益、对象豁免与应用衰减后的扬声器信号。
- [DTS](formats/dts.md#分段切换混音资产) 沿用现有异频开关。主轨切换后保持首个 AU 的输出时钟。

## 核心 ABI 1.123

沿用 1.122 的结构与函数表。`OOA_MPEGH_FD_METADATA_AT_END` 可查询并用于创建读取器。`OOA_AC4_OAMD_WARP` 只用于查询。[能力协商](../tests/abi/acceptance/host.c)分别核对对象、HOA 与 AC-4 的支持范围。旧库拒绝未知标志，默认读取策略保持原样。

[MPEG-H 宿主](../tests/mpegh_host.py)和[文件导出](../tests/mpegh_oam.py)核对分段时钟、裁剪、重置与未完数据。[AC-4](formats/ac4-oamd.md#前后坐标变换)验证原始坐标的跨帧预测、变换后的声像与房间边界。

## 核心 ABI 1.122

`ooa_dts_uhd_sync` 与 `ooa_dts_info` 在尾部各追加一组 24 字节的 [DTS-UHD 时钟](HOST_API.md#dts-uhd-帧时钟)。[C11 宿主](../tests/dts_uhd_host_tests.c)逐字节收缩输出容量，核对整组交付和缓冲区边界；[Python 宿主](../tests/python_wrapper_tests.py)覆盖时间码零值与最大值、ACE 克隆预读与排空、XLL 高采样率与静音预取。

`OOA_CAP_MPEGH_FD_SPREAD` 增加 `OOA_MPEGH_FD_FIXED_SPREAD_REFRESH` 单标志查询。[协商测试](../tests/abi/acceptance/host.c)与[固定扩散回归](../tests/mpegh_spread.py)分别检查旧库行为和对象状态。函数表及创建参数保持原布局。

## 核心 ABI 1.121

`OOA_CAP_MPEGH_FD_SPREAD` 增加 `OOA_MPEGH_FD_OAM_PRIORITY` 单标志查询，函数表、结构及读取器创建参数沿用 1.120。[旧库协商](../tests/abi/acceptance/host.c)与[逐对象端点核对](../tests/mpegh_spread.py)分别覆盖查询和解码。

## 核心 ABI 1.120

[被动下混均衡](formats/mpegh-main.md#输入均衡器)采用 `OOA_CAP_MPEGH_FD_BED_DOWNMIX` 的子查询与创建标志。函数表和结构布局保持 1.119 的大小与偏移。仅启用 `OOA_MPEGH_FD_DOWNMIX_EQ` 且矩阵带有非平坦响应时，`mpegh_finish` 会先交付待取帧。

[C 宿主](../tests/mpegh_host.c)验证配置和分包输入、尾帧短结构重试、复位及错误归属。[Python 宿主](../tests/mpegh_host.py)逐帧核对剪辑、首尾全裁、内嵌预卷和源字节范围。旧库与新宿主的[能力协商](../tests/abi/acceptance/host.c)覆盖扩展位不可用的情形。

## 核心 ABI 1.119

- 函数表末尾追加 `oar_set_speaker_target`。[C 宿主](../tests/iamf_c_api_tests.c)检查帧间切换和读取器代际，[分层宿主](../tests/iamf_host_c_api_tests.c)核对扩展布局的路由，[渲染器测试](../tests/oar_renderer_tests.cpp)核对输出身份、历史与连续渲染。短表仍可使用原有 OAR 入口。
- `OOA_OAR_EXTENDED_TARGETS` 和 `OOA_AC4_WIDE_OBJECTS` 分别用原有能力项的子查询协商。前者用于查询新增的九种扬声器布局，后者还须在创建时显式启用。[直接对象](../tests/ac4_direct_substreams.py)和 [A-JOC](../tests/ac4_ajoc_objects_cli.py)均保留原来的默认路数限制。

[传输 ABI 1.9](TRANSPORT_API.md) 单独追加 `peek_output_info`。旧表用 `peek_output` 继续读取载波。[传输宿主](../tests/transport_host_tests.c)与 [WASAPI 内存端点](../tests/wasapi_tests.cpp)覆盖周期边界和格式重试，设备互通另行验收。

## 核心 ABI 1.118

[按组扩散](HOST_API.md#按组读取对象扩散)在 `ooa_mpegh_block` 末尾增加一个 `uint32_t`。macOS arm64 上原块 168 字节，新字段结束于 172 字节，含尾部对齐共 176 字节。原有字段和函数表偏移保持不变。[C 主机](../tests/mpegh_host.c)以显式选项读取混合组，核对短输出返回 `OOA_ABI_MISMATCH`、零消耗、原包重试、信号编号和端点。旧选项可继续用短视图读取同质组。

## 核心 ABI 1.117

[双向换库](../tests/abi/acceptance/host.c)分别以 `OOA_CAP_ADM_READ` 和 `OOA_CAP_MPEGH_FD_OBJECTS` 查询 `OOA_ADM_OBJECT_CONTROLS` 和 `OOA_MPEGH_FD_OAM_GROUPS`。后者只用于能力查询。文件与串行 ADM 输入通过附加数组传递[对象参数](HOST_API.md#adm-对象交互)，函数表在末尾追加 `adm_serial_set_object_controls`。

| C 类型 | macOS arm64 上 1.116 → 1.117 的大小（字节） | 兼容约定 |
| --- | --- | --- |
| `ooa_api_v1` | 1,320 → 1,328 | 旧表前缀与已有函数偏移保持不变 |
| `ooa_adm_config`、`ooa_adm_serial_config` | 72 → 88、80 → 96 | 传递对象参数需完整的指针和计数字段 |
| `ooa_adm_path_view` | 40 → 296 | 八个参数作为一个完整字段交付 |
| `ooa_element_desc`、`ooa_element_view` | 176 → 184、192 → 200 | 追加可选的分量增益指针。非单位增益需要完整视图 |
| `ooa_hoa_component` | 16 → 16 | 保留原数组步长，增益与信号顺序对应 |

[ADM 宿主测试](../tests/adm_c_api_tests.c)核对短结构、参数授权、扬声器 PCM 和串行替换。[场景帧测试](../tests/scene_c_api_tests.c)核对增益数组的所有权、视图容量以及与 IAMF 增益的组合。使用 C++ 场景或读取器类型的消费者需重新编译。

## 核心 ABI 1.116

`OOA_CAP_JOC` 的 `OOA_JOC_PHASE_RATES` 子查询和 `OOA_SIGNAL_PHASE_HZ_V1` 只增加枚举值，函数表和结构大小不变。旧库在已启用 JOC 时继续报告 48 kHz 的移相输入能力。精简 CLI 的解码和扬声器输出按 ABI 1.1 的函数表前缀协商，双耳输出使用 ABI 1.6 的排空接口。[C 会话](../tests/c_api_metadata_tests.cpp)覆盖全部五种下混配置与三档 E-AC-3 采样率，逐块核对时钟、相位模型、可听长度及滤波排空。[换库检查](../tools/abi_acceptance.py)对照 C 与 Python 的采样率查询。

## 核心 ABI 1.115

[双向换库](../tests/abi/acceptance/host.c)用 `OOA_CAP_AC4_DIRECT_LFE` 和 `OOA_CAP_MPEGH_FD_OBJECTS` 分别查询 `OOA_AC4_DIRECT_DUAL_LFE` 与 `OOA_MPEGH_FD_OAM_PRIORITY`。旧库返回 `OOA_UNSUPPORTED`。新库认识标志，关闭相应解码后端时报告 `supported=0`。函数表与块结构保持原大小。

[直接声床](formats/ac4.md#直接声床中的双低频)要求创建时显式启用。双低频模式以 `OOA_AC4_OBJECT_SIGNALS_DUAL_LFE_FIRST` 区分。[节目切换](../tests/ac4_direct_substreams.py)检查两种注册顺序、交错 PCM 与各自更新。[MPEG-H 优先级](formats/mpegh-main.md#低延迟对象元数据)使用既有对象模式，查询标志不参与创建。

## 核心 ABI 1.114 与文件 ABI 1.5

`ooa_truehd_block` 在末尾追加三个[源时钟字段](HOST_API.md#truehd-双耳时钟)。核心和文件函数表均保留原长度。[C 宿主](../tests/truehd_c_api_tests.c)核对旧容量、96 kHz 输入的 48 kHz 输出、排空块与状态复制。[换库检查](../tools/abi_acceptance.py)对比 `OOA_TRUEHD_BINAURAL_96K` 查询和 Python 报告的输入采样率。旧核心无法识别该标志时，宿主仍可按原约定读取 48 kHz 音频。

文件 ABI 1.5 复用 `ooa_io_config.truehd_render_flags`。[文件读取测试](../tests/truehd_file_io.py)交替打开扬声器和双耳游标，对比同一源索引在不同输出时钟下的样本位置与长度。

## 核心 ABI 1.113

[宿主换库](../tests/abi/acceptance/host.c)分别查询显式 22.2 声床和携带提示音的主节目。旧库返回 `OOA_UNSUPPORTED`，关闭 FD 的新库返回 `OOA_OK` 和 `supported=0`。两项查询均独立于创建标志。[C 和 Python 对照](../tools/abi_acceptance.py)在 `flag_queries` 中保留未知、关闭和启用三种结果。[信号测试](../tests/mpegh_host.py)核对镜像声道、低频身份、主流裁剪、物理字节位置和复位后的状态。

## 核心 ABI 1.112

[分布床](formats/ac4-oamd.md#分布床)在 `ooa_ac4_block.slots` 后追加一个 `uint32_t`，函数表不变。[C11 宿主](../tests/ac4_host.c)在旧容量下读取常规声床，显式请求分布床后核对短结构拒绝、同一输入重试、分布标志和重置。多节目调用按 `blocks.stride` 读取各块。[跨节目测试](../tests/ac4_playback.py)对照声床和 ISF 轨道切换时的状态与 PCM。

[OAM 复用](formats/mpegh-main.md#相依帧复用)通过 `OOA_CAP_MPEGH_FD_OBJECTS` 的 `OOA_MPEGH_FD_OAM_REUSE` 子查询报告。创建选项和对象更新数组沿用原格式。[相依帧测试](../tests/mpegh_host.py)比较逐路干声、目标、起始时刻和立体声输出。

## 核心 ABI 1.111 与文件 ABI 1.4

核心 ABI 1.111 沿用 1.109 的结构和函数表。MPEG-H 声床通过 `OOA_MPEGH_FD_BED_22_2` 选择 24 路输出，[C11 宿主](../tests/mpegh_host.c)按 CICP 索引、声道角色和独立 PCM 逐路核对。[扬声器时钟](HOST_API.md#truehd-扬声器时钟)在 `OOA_CAP_TRUEHD_RENDER` 上协商，默认保持 48 kHz。文件接口在 `ooa_io_config` 尾部增加两个可选的 `uint32_t`，函数表与 1.3 等长。[文件宿主](../tests/io_host.c)用 1.3 配置长度核对新增字段的读取边界。

[TrueHD 宿主](../tests/truehd_c_api_tests.c)逐路比对两种外偏单位、覆盖交接、时钟回绕、短尾、克隆与重置。[文件回归](../tests/truehd_file_io.py)核对裸流、MKV、普通与分片 MP4 的剪辑、缓存、定位及导出。96 kHz 输出的独立证据和时间解释见 [TrueHD](formats/truehd.md#内嵌-oamd)。

## ABI 1.110 的 TrueHD 第四呈现

[信号读取器](HOST_API.md#truehd-的-c-接口)增加 `OOA_TRUEHD_FOURTH_96K` 标志。能力编号、创建结构和函数表长度均沿用 1.109。宿主先向 `OOA_CAP_TRUEHD_DECODE` 查询同一标志。默认读取器仍只交付每个 AU 至多 40 帧，明确请求扩展的第四呈现信号读取器在 96 kHz 下至多交付 80 帧。`ooa capabilities` 的 `truehd_fourth_rates` 与兼容声道列表分别报告。

[C 宿主](../tests/truehd_c_api_tests.c)核对部分输入、克隆、重置、短尾和原始 OAMD 偏移。[区间读取](../tests/truehd_seek_host.cpp)核对源列顺序及重复读取。原始元数据字段按码流值交付。

## ABI 1.109 的 AC-4 信号身份

在 `ooa_ac4_block` 尾部追加 `slots`，在函数表尾部追加 `ac4_slot_gains`。macOS arm64 下块大小从 200 增至 208 字节，函数表从 1,312 增至 1,320 字节。调用方以自身头文件的结构大小协商，读取多节目区间时采用库报告的 `blocks.stride`。

[C 宿主](../tests/ac4_host.c)验证旧容量、短块重试、默认空指针、直接对象的跨子流分配及 A-JOC 两级身份。[函数表测试](../tests/c_api_tests.c)核对旧版可写范围和新增函数指针。macOS arm64 的 1.108 和 1.109 头文件与动态库双向交叉验证覆盖独立 ASF 和含 A-JOC 的构建。旧库对能力 70、71 均返回 `OOA_UNSUPPORTED`。新版仅启用 ASF 时两个能力分别报告 0、1，启用 A-JOC 时均报告 1。

## ABI 1.108 的 MPEG-H 声床矩阵

函数表和块输出结构沿用 1.107 的大小。`ooa_mpegh_config` 在既有下混 ID 和对齐保留字之后追加 `downmix_layout`。仅在启用 `OOA_MPEGH_FD_BED_DOWNMIX` 时读取目标布局。[C 宿主](../tests/mpegh_host.c)用环绕输入单独送往左右声道的矩阵检查输出顺序、样本、重置和前缀长度。[Python 宿主](../tests/mpegh_host.py)覆盖 MHAS、裸访问单元和降级。

## ABI 1.107 的扬声器数组

`ooa_api_v1` 沿用 1.106 的大小。`ooa_truehd_config` 在末尾追加 `speakers`。[C 宿主](../tests/truehd_c_api_tests.c)在第四呈现中使用自定义几何，[索引宿主](../tests/truehd_seek_host.cpp)在调用方清空数组后核对跳转输出。macOS arm64 上，1.106 和 1.107 的 C 与 Python 交叉验收矩阵通过 464 项检查。

文件接口 1.3 在 `ooa_io_config` 末尾追加 `speakers`，将 `ooa_io_info` 的末尾数组从 16 项扩至 64 项。[文件宿主](../tests/io_host.c)对照 JOC 的直接渲染、顺序读取和跳转，并在短缓冲区末尾核对写入边界。另用 1.2 头文件编译宿主，在 1.3 库上读取和导出 JOC 与 TrueHD 的 9.1.6 PCM，旧结构后的保护字节保持原值。

## ABI 1.106 的 TrueHD 头部运动

Windows x64（MSVC）上，`ooa_api_v1` 从 1.104（`dbdcdd4`）的 1,304 字节扩至 1,312 字节，在 `truehd_feed_info` 后追加 `truehd_add_head_pose`。1.105 未改动函数表。`ooa_truehd_config` 和 `ooa_truehd_block` 的布局不变，`OOA_TRUEHD_CLONE_HEAD_POSES` 沿用 `required_flags`。[前缀测试](../tests/c_api_tests.c)核对跨越新表项时的每一种容量。较早的库对新标志返回 `OOA_UNSUPPORTED`，零标志的双耳读取器保持原先的复制语义，提交姿态后只有新标志允许复制。

用 1.104 和 1.106 的头文件分别构建 [C11 TrueHD 宿主](../tests/truehd_c_api_tests.c)和 [C++20 索引宿主](../tests/truehd_seek_host.cpp)，在 Windows x64 上与两版动态库交叉运行。1.104 的两个宿主在 1.106 库上通过。1.106 的索引宿主在 1.104 库上按 `abi_minor` 跳过头部运动并通过。1.106 的 C11 宿主与原有版本一样，要求库的函数表至少同样完整，因此不接受 1.104 库。变基前的同一实现在 Linux x86_64（GCC 13.3）上与 1.101 库（`b17c6c1`）作过同样的交叉运行，结果一致。CLI 的 `truehd_binaural_head_poses` 在旧库上为 `false`。

## ABI 1.104 的 TrueHD 分段供给

[公开函数表](../include/ooa/ooa.h)在 `dts_uhd_recover_sync` 后追加 12 个入口。[C11 宿主](../tests/truehd_feed_host.c)以单段窗口重组跨段 AU，校验压缩字节、首字节位置、10 kHz 轨道时钟及第四呈现的三个独立信号。短输出重试须得到原请求或原 AU。[Python 对照](../tests/truehd_feed.py)覆盖乱序、断点、票据失效、前缀截断、耗尽重试、撤回与去重。两个宿主都在构建树和安装树上运行。验证使用自写分片，未覆盖外部流媒体服务。

## ABI 1.103 的多子流直接对象能力

函数表与结构体保持 1.102 的大小。新增能力 66（`OOA_CAP_AC4_DIRECT_SUBSTREAMS`），只接受零标志查询，不增加创建标志。ASF 构建报告 `supported=1`，关闭 ASF 的构建报告 0，旧库返回 `OOA_UNSUPPORTED`。宿主据此与 `OOA_CAP_AC4_DIRECT_OBJECTS` 合并为未构建、单子流、同组多子流三档，见[宿主接口](HOST_API.md#ac-4-的-c-接口)。

[AC-4 C 宿主](../tests/ac4_host.c)用两条单对象子流的组、两条子流各自单独编码的流，以及 LFE 分别位于首条和第二条子流的组，核对三档判定和逐值输出。1.103 宿主在 Linux x86_64 上分别加载 `b60ecd5` 之前的 1.100 库（`74e4860`）、之后的 1.100 库（`cbbb946`）、1.101 库、1.102 库和 1.103 库。前四者都判为单子流档，第一个库拒绝多子流组，其余库能解码。所有库在未追加 `OOA_AC4_DIRECT_LFE` 时均拒绝两种 LFE 组，1.102 之前的库在创建时拒绝该标志。该轮 1.102 库和早期 1.103 库（`741a234`）在追加后仍拒绝首条以外子流的 LFE。上述四版宿主加载该库时结果不变。[Python 测试](../tests/ac4_direct_substreams.py)另以模拟旧 ABI 核对三档结果和 `direct_lfe=True` 的能力错误。

macOS arm64 上，两份 1.100、1.101、1.102、1.103 共五套 C 宿主和 Python 包分别加载上述五份启用 ASF 的库及一份关闭 ASF 的 1.103 库，30 种组合均通过能力和创建检查。`ooa_api_v1`、`ooa_ac4_config`、`ooa_ac4_block` 各版分别为 1,208、32、200 字节。1.103 的文件 CLI 和精简 CLI 加载这六份库，均将关闭 ASF 的库判为未构建，启用 ASF 的旧库判为单子流，启用 ASF 的 1.103 库判为同组多子流。两份 1.100 库对实际多子流输入的结果与 Linux 一致。

1.103 起的宿主契约要求能力 65、66 同时可用时支持组内任一条子流的单个 LFE。macOS arm64 的 C 宿主分别在纯 PCM 和绑定 OAMD 两种模式下确认，第二条子流带 LFE 与首条带 LFE 的向量产生相同的 PCM 和更新。该宿主与 [Python 用例](../tests/ac4_direct_lfe.py)加载 1.102 库时按单子流档核对首条 LFE，后续子流的 LFE 超出该档保证范围。

## ABI 1.102 的直接对象 LFE

Linux x86_64 上 1.101 与 1.102 的 `ooa_api_v1`、`ooa_ac4_config` 和 `ooa_ac4_block` 分别为 1,208、32 和 200 字节，未增加表项或字段。新增能力 65（`OOA_CAP_AC4_DIRECT_LFE`）和创建标志 `OOA_AC4_DIRECT_LFE`（`0x200000`）。该标志须与 `OOA_AC4_DIRECT_OBJECTS` 同用，单独使用或与声道、A-JOC 模式组合时返回 `OOA_INVALID_ARGUMENT`。

[AC-4 C 宿主](../tests/ac4_host.c)与 [Python 测试](../tests/ac4_direct_lfe.py)分别用两版头文件和包交叉加载两版库。1.101 库将能力 65 报为 `OOA_UNSUPPORTED`，拒绝含新标志的创建，新版 Python 报告缺少 `ac4_direct_lfe`。1.101 宿主在 1.102 库上仍对带 LFE 的直接对象收到 `OOA_UNSUPPORTED`，其余结果不变。

## ABI 1.100 的预计边界回查

macOS arm64 上，`ooa_api_v1` 从 1.99（`9e1e14a`）的 1,200 字节扩至 1,208 字节。新表项 `dts_uhd_recover_sync` 与 `dts_uhd_find_sync` 共用能力 64 和 40 字节输出结构。表容量为 1,200 至 1,207 字节时只写入旧前缀，容量达到 1,208 字节时才写入新指针。禁用流模块时两个入口均返回 `OOA_UNSUPPORTED`。

用 1.99 和 1.100 的 C11 头文件分别构建[通用混合宿主](../tests/dts_uhd_host_tests.c)及 [ACE 能力测试](../tests/dts_ace_host_tests.c)，双向换库运行。两版 Python 包也交叉加载两版库。19 组合成输入覆盖 597 个窗口前缀、367 次续读和 72 种输出容量组合，新入口在完整结构下的 1,583 次结果与 1.99 的 Python 回查逐字段一致。跨包恢复的时钟与 PCM 对照见[验证记录](VALIDATION.md#dts-uhd-裸流同步定位)。

## ABI 1.99 的 DTS-UHD 同步定位

macOS arm64 上，`ooa_api_v1` 从 1.98（`dea7961`）的 1,192 字节扩展到 1,200 字节，新增末尾函数 `dts_uhd_find_sync` 和能力 64。`ooa_dts_uhd_sync` 为 40 字节，可用 20 字节前缀取得丢弃量与续读需求。[前缀测试](../tests/c_api_tests.c)核对跨越新表项时的每一种容量。

[通用混合](../tests/dts_uhd_host_tests.c)和 [ACE](../tests/dts_ace_host_tests.c) 两个 C11 宿主分别用两版头文件编译并交叉加载动态库。旧库将能力 64 报为 `OOA_UNSUPPORTED`，新版 Python 返回 `None`。在关闭 `OOA_BUILD_STREAMS` 的 1.99 构建中查询成功，`supported=0`，调用返回 `OOA_UNSUPPORTED`。

## ABI 1.98 的 ACE 频谱配置

[`OOA_DTS_ACE_ENVELOPE_V1`](HOST_API.md#dts-uhd-ace-声道混合)占用 DTS 解码查询与 ACE 读取器配置中的 `0x1000`。相同数值在扬声器场景下仍表示 `OOA_SCENE_ADAPT_BED`。macOS arm64 上两版客户端的结构大小如下，单位为字节。

| 结构 | 1.97（`1c41c6a`） | 1.98 |
| --- | ---: | ---: |
| `ooa_api_v1` | 1,192 | 1,192 |
| `ooa_dts_config` | 168 | 168 |
| `ooa_dts_ace_info` | 520 | 528 |

[C11 宿主](../tests/dts_ace_host_tests.c)和文件 CLI 分别用两版头编译，交叉加载两版动态库。旧宿主取得完整的原视图。新宿主在 1.97 上查询和创建新配置时均收到 `OOA_UNSUPPORTED`。1.98 未启用 ACE 时组合查询返回 `OOA_OK` 且 `supported=0`。新宿主传入 520–523 字节的视图时，统计字段完整，后面的字节保持原值。新 Python 包按 ABI 与 `written_size` 读取频谱配置，分别核对两版库的默认输出。

[合成和外部音频](VALIDATION.md#ace-频谱配置与时间轴)覆盖 44.1/48 kHz、分块与整包、预卷、半包克隆、重置、延迟帧及排空。测试组合包括显式平滑矩阵、容器掩码和部分声道提示。

## ABI 1.97 的场景双耳头姿快照

`OOA_RENDER_CLONE_HEAD_POSES` 在 `OOA_CAP_SCENE_BINAURAL` 和场景双耳 `renderer_create` 中生效。函数表、结构大小、`renderer_clone` 签名及固定头位标志的含义保持不变。传入旧库时，能力查询和创建均返回 `OOA_UNSUPPORTED`。1.97 库未编入双耳后端时，查询返回 `OOA_OK` 且 `supported=0`。

macOS arm64 上，以 `61afe50` 的 1.96 和 1.97 分别构建 [C11 场景宿主](../tests/scene_c_api_tests.c)、[C++20 DTS 索引宿主](../tests/dts_uhd_seek_host.cpp)和 CLI。两套客户端分别加载两套动态库，四种组合均通过。1.97 CLI 对旧库报告 `scene_binaural_pose_clone=false`，对启用该后端的 1.97 库报告 `true`。另用关闭双耳后端的库验证 C 和 Python 的能力查询及拒绝路径。

[Python 宿主](../tests/python_wrapper_tests.py)在未满滤波块时复制渲染器，再修改和销毁原实例。副本保留原有轨迹，后续音频和尾音与连续渲染逐样本相同。长轨迹与真实访问单元的对照见[双耳动态快照](VALIDATION.md#双耳动态快照)。

## ABI 1.96 的 DTS 倍频参考查询

在 macOS arm64 上用 `021f1d0` 的 1.95 头文件和 1.96 头文件分别构建 C11 宿主与 CLI。两套可执行文件各自交叉加载两版动态库，均使用带 D.9、未装 VQ 表的配置。[原生 DTS 宿主](../tests/dts_native_host_tests.c)按 ABI 1.8 请求函数表，四组均通过。新宿主在 1.95 上直接查询新标志得到 `OOA_UNSUPPORTED`，CLI 与 Python 对旧库报告 `false`。在 1.96 上两者均报告倍频参考可用、有损 X96 关闭。

| 结构 | 1.95 与 1.96 字节数 |
| --- | ---: |
| `ooa_api_v1` | 1192 |
| `ooa_capability_query` | 20 |
| `ooa_capability_info` | 32 |
| `ooa_dts_config` | 168 |
| `ooa_dts_info` | 384 |

[分离验证](formats/dts.md#倍频参考能力)另用 192 kHz 三帧信号核对能力与实际解码。构建缺少 D.9 时，独立 XLL 首帧照常交付，第二帧需要差分参考，诊断指向该帧的字节和采样位置。

## ABI 1.95 的 ACE 部分声道提示

`OOA_DTS_ACE_UNKNOWN_ROLE` 占用 `ace.source_roles` 中一个原有位置。用 ABI 1.94（`4143d51`）与 1.95 的头文件分别编译 [C11 宿主](../tests/dts_ace_host_tests.c)，在 macOS arm64 交叉加载两版共享库，四种组合均通过。[Python 与 C 对照](../tests/dts_ace_host.py)逐平面检查编码顺序、已知角色、独立单声道拆分和冲突诊断。旧版库仍接受完整角色表，Python 在调用旧库前拦截含未知位置的提示。

| 结构 | 1.94 与 1.95 字节数 |
| --- | ---: |
| `ooa_api_v1` | 1,192 |
| `ooa_dts_config` | 168 |
| `ooa_dts_ace_options` | 48 |
| `ooa_dts_ace_info` | 520 |

## ABI 1.94 的 ExSS 混音

扩展沿用 `OOA_DTS_EXSS_MIX_RESAMPLE` 和 `exss_mix_lookahead_samples`。在 macOS arm64 上以 1.93、1.94 头文件分别编译 C11 宿主，交叉加载两版库。四种组合的函数表均为 1,192 字节，`ooa_dts_info` 均为 384 字节。向 1.93 库请求 1.94 返回 `OOA_ABI_MISMATCH`，随后请求 1.93 可正常查询原生 Core。用 1.93 构建的 [C 读取器](../examples/c_dts.c)仅替换动态库，即可按主时钟解码九种三路节目。旧组合的 PCM 对照和新组合的验证范围见[验证记录](VALIDATION.md#exss-异频混音)。

## ABI 1.93 的原生 ISF 算法

`OOA_NATIVE_RENDER_OOA_ISF_OVERLAP_V1` 在原生算法枚举末尾取值 5。在 macOS arm64 上分别用 1.92、1.93 头文件编译 C11 宿主并交叉加载两版库。四种组合的函数表均为 1,192 字节。向 1.92 请求 1.93 返回 `OOA_ABI_MISMATCH`，改请求 1.92 后可继续查询。旧库对 ID 5 报告 `supported=0`，创建实例返回 `OOA_UNSUPPORTED`。两版均可选择 ID 1 至 4，均拒绝未知 ID 6。Clang 23.1.7 以 C11 freestanding 模式分别面向 Windows MSVC、Linux GNU 和 macOS 的 x86_64 与 ARM64 目标编译两版头文件。六个目标各自的记录布局完全一致，涵盖字段顺序、类型、偏移、尺寸和对齐。Windows 与 Linux 的检查范围限于编译器布局。新版 CLI 与 Python 对两版库的能力查询比较范围见[验证记录](VALIDATION.md#abi-193-的-isf-扩展布局)。

## ABI 1.92 的 14 路扬声器目标

`OOA_7_1_6` 和 `OOA_9_1_4` 在布局枚举末尾取值 11、12。`OOA_BINAURAL` 仍为 10。macOS arm64 的 1.91 和 1.92 函数表均为 1,192 字节。用两份头文件分别加载两份库，1.92 对旧库的精确版本请求返回 `OOA_ABI_MISMATCH`。请求兼容版本时可使用旧表，旧库创建新增布局会返回 `OOA_UNSUPPORTED`。

[C 宿主](../tests/c_api_tests.c)按扬声器身份交付正负脉冲。[元数据测试](../tests/c_api_metadata_tests.cpp)核对活动 ISF 缺失目标矩阵的诊断及零提交。原生场景保留 warp 保留码 2 和 3 的位偏移，按[兼容规则](rendering-oamd.md#呈现规则)关闭该变换，其他保留字段继续独立检查。

## ABI 1.91 的屏幕锚定与全带空间预测

能力 62（`OOA_CAP_AC4_OAMD_ANCHORS`）与 63（`OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION`）分别查询。新增 `ac4_anchor_gains` 与 AC-4 块尾指针 `object_anchors`。多节目宿主按交付步长读取。旧宿主仍可使用宽度入口，禁用高度时采用[修正后的水平投影](formats/ac4-scene.md#屏幕锚定)。MPEG-H 沿用方向标志和 ACN 输出。

macOS arm64 的函数表长 1,192 字节。1.60 至 1.91 共 32 份 C 头文件与 32 份库交叉加载 1,024 组，覆盖完整容量、少一字节、尾部保护与超出运行库次版本的请求。以 1.91 为一端，AC-4 与 MPEG-H 各通过 51 组 C11 宿主及 33、41 组 Python 宿主。[C11 对象读取测试](../tests/ac4_host.c)覆盖未启用能力、依赖选项、短块重试和元数据借用。Windows x64 交叉编译了默认核心 DLL、两个读取宿主和 C API 测试程序。运行验证限 macOS。

## ABI 1.90 的对象宽度与向量码本

新增能力 60（`OOA_CAP_AC4_OAMD_WIDTH`）与 61（`OOA_CAP_MPEGH_FD_HOA_CODEBOOK`）。函数表末尾追加 `ac4_width_gains`，`ooa_ac4_block` 末尾追加 `object_widths`。旧程序按 `blocks.stride` 遍历多节目区间。请求宽度时，短块在读取输入前返回 `OOA_ABI_MISMATCH`，可补足后重试。[C11 宿主](../tests/ac4_host.c)核对分块、重置、更新和增益。

macOS arm64 交叉加载 1.60–1.90 的 31 份头文件和 31 份动态库，共 961 组。1.90 的表长 1,184 字节。以 1.90 为一端，AC-4 与 MPEG-H 各验证 49 组 C11 读取器，Python 分别验证 31 与 39 组。三种构建各检查 0–200 字节的 AC-4 块容量。开启宽度后最短为 192 字节，未开启时原有选项所需长度保持不变。另用 1.89 Python 封装的 184 字节结构读取步长 192 的多节目区间。

## ABI 1.89 的内嵌呈现与声场向量

新增能力 58（`OOA_CAP_AC4_EMBEDDED`）和 59（`OOA_CAP_MPEGH_FD_HOA_HUFFMAN`），沿用 ABI 1.88 的 C 函数表、标志及块结构。后者需要本地码表，常规 SDK 能识别该查询并报告关闭。实验性 C++ 的 `Ac4Substream::Source` 增加了音频元数据角色，直接使用 [C++ 目录](../include/ooa/ac4_probe.hpp)的客户端需重编译。

macOS arm64 交叉加载 1.60–1.89 的 30 份头文件与 30 份动态库，共 900 组。核对新旧能力、请求版本、部分函数指针与缓冲边界。1.89 的表长为 1,176 字节。以 1.89 为一端，AC-4 和 MPEG-H 各验证 47 组 C11 宿主，Python 分别验证 29 组和 37 组。[AC-4 C11 宿主](../tests/ac4_host.c)还对照同一 TOC 中的传统和内嵌节目，验证不同 ID、对话电平与相同的非静音波形。

## ABI 1.88 的 AC-4 声道组

新增能力编号 57（`OOA_CAP_AC4_GROUPED_CHANNELS`）和声道输入标志 `OOA_AC4_GROUPED_CHANNELS`。沿用 ABI 1.87 的函数表和块布局。[C11 宿主](../tests/ac4_host.c)验证跨版本查询、旧库拒绝新标志、短输出结构零消费、拆分同步帧、声道顺序及 M/S 逆变换后的非静音 PCM。

macOS arm64 交叉加载 1.60–1.88 的 29 份头文件和 29 份动态库，共 841 组。以 1.88 为一端，AC-4 和 MPEG-H 各验证 45 组 C11 读取器，Python 分别验证 27 组和 35 组。

## ABI 1.87 的 MPEG-H 向量

函数表与结构体沿用 1.86 布局，增加零标志能力查询 `OOA_CAP_MPEGH_FD_HOA_VECTORS` 和创建标志 `OOA_MPEGH_FD_HOA_VECTORS`。[C11 宿主](../tests/mpegh_host.c)测试未选新模式的拒绝行为、两个传输槽还原九路 ACN、短输出结构重试、相依帧头复用及线性插值中点。无固定槽输入和方向槽的组合见[宿主接口](HOST_API.md#mpeg-h-的-c-接口)。

macOS arm64 交叉加载 1.60–1.87 的 28 份头文件和 28 份动态库，共 784 组。以 1.87 为一端，AC-4 和 MPEG-H 各验证 43 组 C11 读取器，Python 分别验证 25 组和 33 组。测试使用本地构建和本机进程。

## ABI 1.86 的多节目回放

原 1.85 函数表末尾追加七个 [AC-4 多节目函数](HOST_API.md#ac-4-多节目切换)。`OOA_CAP_AC4_PLAYBACK` 与 `OOA_CAP_MPEGH_FD_HOA_VARIABLE` 均以零标志查询。后者沿用原有高阶声场的输入标志和输出步长。[表边界测试](../tests/c_api_tests.c)逐字节核对新增函数指针的写入前缀。[C11 调用](../tests/ac4_host.c)验证加宽配置步长、不同前缀、ID 冲突、短缓冲零消费和重试、选台后当前借用仍有效、排空及重置。

macOS arm64 上交叉加载 1.60–1.86 的 27 份头文件与 27 份动态库，共 729 组，包含旧版本请求、当前版本、超出运行库的请求、完整和少一字节的表。以 1.86 为一端双向换库，AC-4 和 MPEG-H 各运行 41 组 C11 客户端，Python 分别运行 23 和 31 组。跨平台与实际宿主验收仍按[稳定版门槛](PROFILE.md#m6-核对表)执行。

## ABI 1.85 的 AC-4 呈现选择

函数表大小与 1.84 相同。[呈现选择](HOST_API.md#ac-4-呈现选择)在 `ooa_ac4_config` 末尾追加 `presentation`，在 `ooa_ac4_block` 末尾追加呈现序号、数量、ID 和 ID 有效标志。[C11 宿主](../tests/ac4_host.c)核对旧结构前缀、互斥选择器、容量不足时的消费数、原样重试和写入边界。选择器按读取器配置，重置后保留。

macOS arm64 交叉加载 1.60–1.85 的 26 份头文件与 26 份动态库，共 676 组。逐组核对完整表、少一字节的容量、版本请求、写入边界与新能力查询。另以 1.85 为一端双向换库，AC-4 和 MPEG-H 各覆盖 39 组 C11 宿主（1.66 起），Python 分别覆盖 21 组（1.75 起）与 29 组（1.71 起）。跨平台换库和两个实际消费者的同版验收仍待完成。

## ABI 1.84 的 AC-4 分片

函数表和配置结构保持原布局。[AC-4 输出块](HOST_API.md#ac-4-的传输帧与编码帧)末尾新增 `rate_fraction`、`audio_frame_rate_index` 两个独立的 32 位字段。`OOA_CAP_AC4_HFR` 接受零标志查询。仅在设置 `OOA_AC4_HFR` 时要求输出容量覆盖第二个新字段。[C11 测试](../tests/ac4_host.c)在组首、续片与末尾排空检查短结构、重试、写入边界及源位置。普通读取器保留原容量规则和时钟。

macOS arm64 交叉加载 1.60–1.84 的 25 份头文件与 25 份动态库，共 625 组。逐组核对完整表和少一字节时的写入长度、旧版本请求、当前头文件版本请求及超出运行库版本的请求。另以 1.84 为一端双向换库，[AC-4](../tests/ac4_host.c) 和 [MPEG-H](../tests/mpegh_host.c) 各验证 37 组 C11 宿主，Python 分别验证 19 组与 27 组。范围限本机与所列功能。

## ABI 1.83 的码流工具和方向表

新增三个零标志能力查询。预测立体声和 A-JOC 组时序由码流触发。方向型 HOA 还要求宿主在支持该能力的库上显式请求扩展。函数表、配置与输出块大小均与 1.82 相同。

[AC-4](../tests/ac4_host.c) 和 [MPEG-H](../tests/mpegh_host.c) 的 C11 宿主分别用 1.82、1.83 的头文件编译，再加载 1.82、常规 1.83 和带本地方向表的 1.83。固定声场仍可通过原有标志读取。另将 ABI 1.60 至 1.83 的 24 份头文件与 24 份动态库交叉加载。576 组均按完整容量和少一字节的容量核对函数表边界、版本协商和能力查询。新宿主验证传输槽少于输出分量的写入步长、组时序对应的对象属性，以及共窗预测的非静音 PCM。

## ABI 1.82 的声场阶次和对象发散

`OOA_CAP_MPEGH_FD_HOA_HIGHER` 与 `OOA_CAP_AC4_OAMD_DIVERGENCE` 分别随频域解码和 ASF 提供。前者复用 `ooa_mpegh_block` 的阶次字段，旧选项仍限四个分量。后者只追加一个借用数组和一个函数指针。macOS arm64 上，`ooa_ac4_block` 从 152 增至 160 字节，`ooa_api_v1` 从 1,112 增至 1,120 字节。

[前缀测试](../tests/c_api_tests.c)逐字节检查末尾函数指针的写入界限。[AC-4 宿主](../tests/ac4_host.c)核对分区与发散数组的容量、未消费重试、跨帧复用、墙面限幅及吸附优先级。[MPEG-H 宿主](../tests/mpegh_host.c)检查一阶旧入口及二、三阶独立帧和相依帧。两组宿主分别用 1.66–1.82 的头文件与 1.82 动态库配对，再用 1.82 头文件加载各版库，各 33 组。Python 另核对 AC-4 1.75–1.82 和 MPEG-H 1.71–1.82 的双向加载。

macOS arm64 上将 1.60–1.82 的 23 份头文件与对应的 23 份动态库交叉加载，共 529 组。每组分别提供完整函数表和少一字节的容量，检查旧版请求、头文件版本请求和高于运行库的请求。核对项包括完整指针边界、缓冲区哨兵、版本与容量回报以及解码能力查询。该对照只覆盖函数表协商，音频行为由各格式宿主单独验证。

## ABI 1.81 的 ACE 轨道声明

[ACE 读取器](HOST_API.md#dts-uhd-ace-声道混合)在 `ooa_dts_config` 尾部追加 32 位 `ace_channel_mask`。macOS arm64 上配置从 160 字节增至 168 字节，函数表布局沿用 1.80。[C11 宿主](../tests/dts_ace_host_tests.c)验证旧前缀、短配置、掩码消歧、同步帧冲突、预卷、克隆和重置。旧配置或省略启用标志时，解码器沿用原有的声明选择规则。

1.80、1.81 的 [Python 封装](../tests/python_wrapper_tests.py)和动态库交叉加载，四种组合在原有读取方式下各核对八组输入的 110,592 个 PCM 值与逐帧元数据。带掩码的读取需两端均支持 1.81。旧库仍能用文件工具读取裸流，`dtsx` 音轨的掩码核对需要 1.81。

## ABI 1.80 的 AC-4 扬声器分区

函数表末尾追加 `ac4_point_gains`。能力 46 以零标志查询。显式启用 `OOA_AC4_BIND_ZONES` 后，输出块末尾的 `object_zones` 与原更新数组逐项配对。`ooa_ac4_object_update` 的步长保持原值。[C 宿主](../tests/ac4_host.c)覆盖按旧前缀读取、短块重试、四种 A-JOC 对象输出和九种目标布局。

macOS arm64 上，1.80 的头文件及动态库与 1.66–1.80 双向配对，AC-4 和 MPEG-H 各 29 组。AC-4 Python 封装及动态库与 1.75–1.80 双向配对共 11 组。旧库收到分区请求时返回不支持。使用 1.80 SDK 编译的 [DTS-UHD 索引宿主](../tests/dts_uhd_seek_host.cpp)分别加载 1.66–1.80 的动态库，15 组通过。

## ABI 1.79 的 AC-4 位置精度

能力 45 以零标志查询，函数表和视图大小保持原样。[C 宿主](../tests/ac4_host.c)核对精化坐标及其时刻。macOS arm64 的 C 头文件和动态库以 1.79 分别与 1.66–1.79 双向配对，共 27 组。Python 封装和动态库以 1.79 分别与 1.75–1.79 配对，共 9 组。旧库报告该能力不可用。

## ABI 1.78 的 MPEG-H 对象位置与下混条件

[读取器](../tests/mpegh_host.c)验证能力 43、44，创建选项 64、128。功能通过原有函数表协商。位置和下混选项需要各自的最短容量。组与控制元素的步长沿用 ABI 1.77。短视图、缺失偏移数组、越界倍率和失败重试均核对前一选择及后续对象端点。macOS arm64 以 1.78 分别与 1.66–1.78 的 C 头及动态库、1.71–1.78 的 Python 封装及动态库双向配对，共 25 组和 15 组。

## ABI 1.77 的 MPEG-H 场景交互

[函数表测试](../tests/c_api_tests.c)核对 `mpegh_interaction` 和 `mpegh_select` 两个新指针的字段边界。新增能力 42，创建标志 16。原有输入配置和 PCM 块保持原布局。[C11 宿主](../tests/mpegh_host.c)检查输出容量、无当前场景、失败后的状态保留和重置。macOS arm64 双向换库覆盖 1.66–1.77 的 C 宿主与 1.71–1.77 的 Python 封装，分别与 1.77 配对，共 23 组与 13 组。

## ABI 1.76 的 MPEG-H 声场

[读取器](../tests/mpegh_host.c)检查新能力 40、41 及声场接收选项 32。声场块在原有扩散字段之后添加两个 32 位字段，旧宿主可继续用 1.74 的容量读取扩散。声场读取器在消耗输入前检查 `hoa_normalization` 是否完整可写。两个访问单元分别核对四路分量和起始、帧中、末尾三个时刻的值。

在 macOS arm64 上，将 1.76 与 1.66–1.76 各版 C 头和动态库交叉配对，共 21 组。Python 以 1.71–1.76 做同样的双向检查，共 11 组。范围为 MPEG-H 读取、能力协商与旧字段兼容。

## ABI 1.75 的 AC-4 直接对象 QMF 输出

[宿主测试](../tests/ac4_host.c)在启用 A-JOC、仅启用 ASF 和关闭两者时分别核对能力 39 与创建标志 4096。1.74 库对新能力及新选项均返回 `OOA_UNSUPPORTED`。旧宿主继续读取原有信号。绑定和未绑定分别检查最短块、短一字节时的输入保留、预读、排空和重置。三个帧率索引覆盖 1、2、3 个 AU 的前瞻。

## ABI 1.74 的 MPEG-H 扩散

macOS arm64 上 `ooa_mpegh_block` 由 144 字节增至 160 字节，追加均匀标志、保留字段和扩散指针。每项 `ooa_mpegh_object_spread` 占 48 字节。原有点对象更新保持 80 字节的数组步长。启用扩散时，输出容量须覆盖扩散指针。旧模式的最小容量沿用各自的 ABI。

[C11 宿主](../tests/mpegh_host.c)以 1.66、1.69 至 1.74 的七套头文件交叉加载两种 1.73 和三种 1.74 库，共 35 种组合。逐字节改变 144 至 168 字节的容量，旧库最多写入 144 字节，新库只写入能完整容纳的字段。1.71–1.74 的 [Python 封装](../tests/mpegh_host.py)与对应四种动态库交叉加载，16 种组合均通过。

## ABI 1.73 的下混对象

`OOA_CAP_AC4_AJOC_ADAPTIVE_CORE` 随 A-JOC 后端提供，查询标志为零。创建选项 `OOA_AC4_AJOC_ADAPTIVE_CORE` 可与 `OOA_AC4_AJOC_QIN_ORDER` 组合，沿用对象更新与输出块的结构。输出容量不足时保留输入，补足 `object_updates` 指针即可重试。

macOS arm64 上用 1.66–1.73 的头文件编译 [C11 宿主](../tests/ac4_host.c)。每个宿主加载关闭解码、仅启用 ASF、启用 A-JOC 以及带 ASan/UBSan 的完整 A-JOC 四种 1.73 构建。另以七套旧头和 1.73 头逐一核对对应旧库，共 46 组。新能力在旧库上返回 `OOA_UNSUPPORTED`，缺少 A-JOC 的新库返回 `supported=0`。

## ABI 1.72 的自适应 A-JOC

新增零标志能力查询 `OOA_CAP_AC4_AJOC_ADAPTIVE` 和选项 `OOA_AC4_AJOC_ADAPTIVE`，沿用已有的更新视图。macOS arm64 上函数表、配置、输出块、更新记录的字节数依次为 1,088、24、144、56。以 1.71 和 1.72 两套头文件编译 [C11 宿主](../tests/ac4_host.c)，分别加载 1.71 与 1.72。旧库拒绝未识别的模式，新库分别检查关闭 ASF、仅开启 ASF 和开启完整 A-JOC 时的能力与创建结果。仅开启 ASF 的构建保留静态 Core。

额外的 C11 对照使用 59 条自写码流，覆盖同步帧分块、裸 AU、前缀、帧率选择、重置和排空。每种完整构建和宿主组合完成 210 次解码、1,324 次预期拒绝。11,352,192 个样值与同源原型逐位相同。独立公式对照另见[数值验证](VALIDATION.md#abi-172-的自适应-a-joc)。

## ABI 1.71 的 MPEG-H 对象接收

[对象模式](HOST_API.md#mpeg-h-的-c-接口)沿用原函数表，在 `ooa_mpegh_block` 尾部追加对象数、更新数和更新数组指针。macOS arm64 上偏移依次为 128、132、136，结构总长由 128 增至 144 字节。端点长 32 字节，一项更新长 80 字节。原有默认和声道组模式保留各自的最小容量。新模式需要完整的更新指针。

以 1.66–1.71 六版头文件编译[同一 C11 宿主](../tests/mpegh_host.c)，交叉加载 1.66–1.70 五种库及启用和关闭后端的两种 1.71 库，42 种组合均通过。另以 1.63–1.70 各版的原始宿主分别加载对应库与两种 1.71 库，24 种组合通过。对 0–160 字节的输出容量逐字节检查四种读取配置的 644 次调用，其中 488 次容量不足，均可扩容后重试，输入未被消耗。Release 和 ASan/UBSan 的保护字节一致。

## ABI 1.70 的 MPEG-H 声道组

`OOA_CAP_MPEGH_FD_BED` 表示可显式接收单个扬声器组。macOS arm64 上 `ooa_api_v1` 仍为 1,088 字节。`ooa_mpegh_block` 由 104 增至 128 字节，`cicp_layout`、`cicp_speakers`、`speaker_roles` 的偏移分别为 104、112、120。默认读取器保持立体声短视图。声道组读取器要求完整的扬声器数组指针。容量少一字节时，[C11 宿主](../tests/mpegh_host.c)核对零消费、补足容量后重试以及 5.1 全部 6,144 个输出值。

以 1.66–1.70 五版头文件编译该宿主，交叉加载 1.66–1.69 及 1.70 启用和关闭后端的六种库，30 种组合均通过。另在 1.70 对默认模式和声道组模式逐字节改变输出容量，284 种取值均保持最后一个完整字段之后的哨兵字节。[Python](../tests/mpegh_host.py)以 1.63–1.69 各版和 1.70 的库与封装双向换用。每版四种组合，按各版共有的频域工具对照裸 AU 和 MHAS，共 416 个立体声基准块的 PCM 与元数据一致。新声道组、显式顺序和渲染见[验证记录](VALIDATION.md#abi-170-的多声道解码与交付)。

## ABI 1.69 的 MPEG-H 独立选窗

[左右声道独立选窗](formats/mpegh-main.md#左右声道独立选窗)通过 `OOA_CAP_MPEGH_FD_SEPARATE` 查询，沿用原有读取器与块格式。macOS arm64 的函数表仍为 1,088 字节。用 `da5ba80` 头文件各编译一次通用、AC-4、MPEG-H 和传输 C 宿主，分别加载 1.68、1.69 安装库，四个程序均通过。两版 Python 封装与两版库的四种组合均通过原有十项 MPEG-H 测试。新封装另检查旧库报告不支持，以及新库在整帧裁剪和带预卷跳转后的两路输出。

用两版文件工具解码原有的相依长窗、长短窗切换和 KBD 与 TNS 三组序列，共 37 个 AU、75,776 个浮点样值，输出逐位一致。

### 1.60 至 1.69 交叉加载

在 macOS arm64 上，十版 C11 头文件各编译一个宿主，分别加载十版动态库。100 种组合均核对了实际加载路径。每组给出整表和少一字节的容量，再分别请求最低版本 1.60、编译时版本和高于运行库一个次版本的接口。600 次调用均符合预期。成功时检查完整指针写入、表尾保护字节及解码能力查询。版本不匹配时核对 `OOA_ABI_MISMATCH` 和容量内清零。1.60 的表长为 992 字节，1.61、1.62 为 1,040 字节，1.63 至 1.69 为 1,088 字节。各版构建启用的解码模块不同，能力位按实际构建核对。

另用 `841a48e` 的源码与头文件编译 9 个 C11 宿主和 2 个 C++20 跳转宿主，每个程序分别加载 1.60 和 1.69（`80d0f24`）。通用 C 接口、JOC 播放、DTS、独立 XLL、原生 Core 与扩展、Express、UHD、ACE、TrueHD 和两种跳转均通过。[JOC 播放宿主](../tests/player_host.c)在 48 个 AU 上的分块、跳转、换布局和重置报告一致。[TrueHD 宿主](../tests/truehd_c_api_tests.c)导出的 5.1 与 7.1.4 合计 2,598 个浮点样值逐位一致。1.69 这次安装未启用 OAR、IAMF 和 ADM，跨版本 PCM 对照限于共同启用的功能。

## ABI 1.68 的 A-JOC 多帧率交付

在原有函数表上增加 `OOA_CAP_AC4_AJOC_RATES` 查询和 `OOA_AC4_AJOC_RATES` 创建标志。原有对象入口只接收索引 13。选择新增帧率后，按[宿主约定](HOST_API.md#a-joc-下混和对象)反复排空至 `OOA_END`。在 120000/1001 fps 的三帧输入中，[C11 测试](../tests/ac4_host.c)逐次取回 400、400、401 点，检查每个块首样本、信号更新、源字节、容量不足后重试、排空中重投输入和终止状态。

macOS arm64 上的函数表仍为 1,088 字节，AC-4 块为 144 字节。用 `fd5d88f` 头文件编译的 AC-4、MPEG-H、通用和传输 C 宿主分别加载 1.67 和 1.68 的安装库。Python 封装与库的四种组合均通过 18 个原有 AC-4 测试。新包和新库另验证 5 个跨帧场景，包括半包和拼接期间的来源定位。索引 13 对照 12 组、120 个 AU 的 2,211,840 个采样和全部块字段，逐项一致。

## ABI 1.67 的 ACE 矩阵绑定

[ACE 渲染例外](formats/dts-uhd.md#渲染例外矩阵)复用已有的 `ooa_dts_config.required_flags`、`layout_mixes`、`gain_smoothing` 和 `output_gains`。函数表与结构布局沿用 1.66。宿主通过 `OOA_DTS_NATIVE_ACE | OOA_DTS_UHD_REM` 查询解码能力，创建时用 `OOA_DTS_UHD_BED_MASK_ORDER` 单独指定矩阵输入行序。

用 `2ea942d` 的头文件编译 C11 通用、AC-4、MPEG-H、ACE 和传输宿主，同一可执行文件分别加载 1.66、1.67 的 macOS arm64 安装库。1.66 和 1.67 的 Python 包与动态库四种组合均通过六项原有 ACE 测试。两端均为 1.67 时另运行三项矩阵测试。旧库和默认行序仍拒绝含矩阵的呈现。

## ABI 1.66 的能力协商

1.66 增加 [A-JOC 干湿声及独立 LFE](formats/ac4-ajoc.md)、[MPEG-H KBD 窗与 TNS](formats/mpegh-main.md#kbd-窗与-tns) 三个能力查询。干湿声使用独立创建标志，原有干声模式保持 5.0 输入限制。新增的 `OOA_AC4_OBJECT_SIGNALS_LFE_FIRST` 值仅在选择干湿声且带 LFE 时出现。[ACE 完整混音对象增益](formats/dts-uhd.md#完整混音对象增益)复用已有的场景输出增益表。

macOS arm64 上，1.65 与 1.66 的函数表均为 1,088 字节，`ooa_ac4_block` 均为 144 字节，`channel_mode`、`object_update_count` 和 `object_updates` 的偏移分别为 120、128、136。使用 `4d1ddc8` 头文件编译通用 C11、AC-4、MPEG-H 及独立传输宿主，逐个用同一可执行文件加载两套安装库验证。传输 ABI 保持 1.5。

1.65 Python 封装在新库上通过 28 项 AC-4 与 MPEG-H 测试。1.66 封装在旧库上通过 30 项，按能力跳过 3 项干湿声测试。[安装消费测试](../tests/installed/README.md)另核对新库对新功能的查询、实际 PCM 输出和错误恢复。这里的结果限于所测平台与构建配置。

## ABI 1.65 的能力协商

macOS arm64 上，`ooa_api_v1` 为 1,088 字节，`ooa_ac4_block` 为 144 字节，和 1.64 的大小及尾部字段偏移一致。1.65 追加三个[能力查询](HOST_API.md)和两个互斥的 AC-4 选项。默认配置、直接对象模式和原来的多声道标志均保持原义。启用 ASF 时可取 A-JOC 核心下混。另提供 Part 1 和 Part 2 的矩阵表及滤波器窗后，才能选择对象重构。

使用 `2bd0474` 的头文件编译 AC-4、MPEG-H 及通用 C11 宿主，在同一可执行文件中分别加载 1.64、1.65 动态库。用 1.64 的 Python 读取器接收 10 帧 MPEG-H、5 帧带 OAMD 的 AC-4 直接对象和 3 帧七主声道输入，两版库的 PCM、时钟和属性均一致。新读取器的[短窗](../tests/mpegh_host.c)和[A-JOC](../tests/ac4_ajoc_host.py)另按新能力验证。

独立的[传输 ABI](TRANSPORT_API.md)从 1.4 增至 1.5，在原函数表后追加 `create_dts_uhd_fefe` 和 `peek_output`。同一份 1.4 C 宿主可分别加载两版传输库。队列在读取前后均可无损查询首周期，已验证部分读取、跨周期、结束与重置。平台适配器和驱动的实际运行另行验收。

## ABI 1.64 的动态对象与相依帧

macOS arm64 上 `ooa_api_v1` 保持 1,088 字节。`ooa_ac4_block` 从 128 增至 144 字节。更新计数与指针位于旧结构尾部填充之后，旧调用按 128 字节容量写回。对象绑定须提供完整的 `object_updates` 指针字段。原始信号模式至少提供 `channel_mode`。两种模式均由宿主显式选择。[C11 测试](../tests/ac4_host.c)覆盖容量不足、创建标志冲突、部分写回和借用数据。

用 `a886917` 的 C 头文件与宿主验证启用和关闭的 AC-4 读取器。1.63、1.64 两版 Python 封装各自交叉加载两版库，比较 8 种 AC-4 布局、两种帧率的 80 个 AU 与 MPEG-H 4 个独立 AU。同一组 1,030,080 个浮点值及对应块元数据保持一致。相依帧另用 [C11](../tests/mpegh_host.c) 和 [Python](../tests/mpegh_host.py) 对照整帧裁剪、单字节分块、重置和样本时钟。

## ABI 1.63 的压缩音频读取器

在 macOS arm64 上，`ooa_api_v1` 由 1,040 增至 1,088 字节。六个 [MPEG-H 入口](HOST_API.md#mpeg-h-的-c-接口)位于表尾。`ooa_mpegh_config` 和 `ooa_mpegh_block` 分别为 40、104 字节。[C11](../tests/mpegh_host.c) 与 [Python](../tests/mpegh_host.py) 分别验证分块、预卷、诊断与重置。缺少后端时能力查询返回关闭，创建返回 `OOA_UNSUPPORTED`。

`ooa_ac4_block` 从 120 增至 128 字节。对 1.62 宿主，库写入 120 字节并报告 `required_size=128`。1.62 自带的 AC-4 测试将完整尺寸限定为 120，两处判断改成允许大于等于调用方容量后，旧头文件下的 PCM 和诊断验证通过。宿主应按 `written_size` 判断字段可用性。新标志 `OOA_AC4_ASF_SEVEN_CHANNELS` 要求接收块覆盖 `channel_mode`，旧标志仍至多接收 5.1。

## AC-4 ASF 读取器

ABI 1.61 在 `ooa_api_v1` 末尾追加六个函数指针。[C11 读取器测试](../tests/ac4_host.c)覆盖同步帧分块、MP4 样本、短输入和输出结构、首尾帧、CRC、跨帧采样时钟和错误归属。[Python 测试](../tests/ac4_host.py)另核对暂停后续读、调用方覆盖输入、预卷、释放和重置。能力关闭时查询返回支持位 0，创建返回 `OOA_UNSUPPORTED`。

在 macOS arm64 上，用 1.60 和 1.61 头文件分别交叉加载两个版本的库，以 1.60 为最低次版本调用。四组均检查了表尾保护字节及现有解码能力。该平台的 `ooa_ac4_config` 为 24 字节，`ooa_ac4_block` 为 120 字节。要求 1.61 的调用方加载 1.60 库得到 `OOA_ABI_MISMATCH`。

| 头文件 | 动态库 | 写入字节 | 完整表字节 |
| --- | --- | ---: | ---: |
| 1.60 | 1.60 | 992 | 992 |
| 1.60 | 1.61 | 992 | 1,040 |
| 1.61 | 1.60 | 992 | 992 |
| 1.61 | 1.61 | 1,040 | 1,040 |

ABI 1.62 为 AC-4 增加[多声道查询和显式创建标志](HOST_API.md#ac-4-的-c-接口)。在 macOS arm64 上，1.61 与 1.62 的 C 头文件、Python 包分别交叉加载两版库。C 的四组调用均写入 1,040 字节，配置与返回块仍为 24、120 字节。旧库对新查询和标志均返回 `OOA_UNSUPPORTED`，要求 1.62 的宿主加载旧库返回 `OOA_ABI_MISMATCH`。默认读取器保持两声道上限。

## 直播矩阵 FIR

ABI 1.60 在 `ooa_api_v1` 末尾追加四个函数指针。macOS arm64 的表长从 960 增至 992 字节。`ooa_adm_serial_config` 仍为 80 字节，新字段 `matrix_max_delay_samples` 位于原尾部填充区的偏移 76。仅显式设置位值 256 的 `OOA_ADM_SERIAL_FIR` 时才读取此字段。

[C11 宿主](../tests/adm_multi_host.c)交叉使用 1.59 和 1.60 的头文件与动态库，覆盖旧调用方写入非零填充、新旧模式协商、双接口时钟、断流和结束后的快照查询。[分配失败测试](../tests/adm_c_api_allocation_tests.cpp)在输出帧及快照构造期间逐点注入失败，改用一个采样点重试并验证双侧滤波贡献。实验性 C++ SDK 需配套头文件重新编译。

## 文件矩阵 FIR

ABI 1.59 沿用 1.58 的函数表和配置布局。macOS arm64 下 `ooa_adm_matrix_term_view` 从 176 字节增至 184 字节，末尾为 `double phase_degrees`。文件标志 `OOA_ADM_MATRIX_FIR` 使用位值 128。非零余角遇到旧的短视图返回 `OOA_ABI_MISMATCH`。

[C11 双文件宿主](../tests/adm_multi_host.c)交叉加载 1.58 与 1.59，覆盖 135° 的极性拆分、双文件变量、短结构、预算不足、直播拒绝与持有快照。旧库收到新文件标志返回 `OOA_UNSUPPORTED`。实验性 C++ 消费者按新头文件重新编译。

## 矩阵变量和极性

ABI 1.58 保留 960 字节的 macOS arm64 函数表。`ooa_adm_config` 从 56 增至 72 字节，`ooa_adm_serial_config` 从 64 增至 80 字节。标志位 64 在这两种配置中启用 `OOA_ADM_MATRIX_CONTROLS`。变量表指针与计数按完整的一组读取，避免把部分 32 位 ABI 的旧结构尾部填充当成指针。带标志的短配置返回 `OOA_ABI_MISMATCH`。

[C11 宿主](../tests/adm_multi_host.c)在 macOS arm64 上交叉加载 1.57 和 1.58，检查旧库拒绝新增标志，以及清空宿主变量内存后的 SXML 跳转与直播多接口输入。32 位 Windows 和 ARM 只做编译器布局核对，并在 64 位宿主模拟非零尾部填充。

## 分段编码与 Cartesian DirectSpeakers

ABI 1.57 在表尾追加 `adm_matrix_bus`、`adm_matrix_bus_term`、`adm_matrix_bus_block`。macOS arm64 的函数表从 936 增至 960 字节，`ooa_adm_binding_view` 从 160 增至 168 字节，`ooa_adm_matrix_term_view` 从 160 增至 176 字节。DirectSpeakers 描述符从 296 增至 392 字节，视图从 312 增至 408 字节。渲染器与帧分别用选项位 128 请求原生路由和声明轴向控制。

[场景宿主](../tests/scene_c_api_tests.c)与[多接口宿主](../tests/adm_multi_host.c)在 macOS arm64 上覆盖 1.56 头文件加载 1.57 库、1.57 头文件加载 1.56 库和 1.57 同版本加载。旧库按标志拒绝未知语义，新库对缺少必要字段的短视图返回 `OOA_ABI_MISMATCH`。

## 矩阵链与 Cartesian 对象声像

ABI 1.56 沿用 1.55 的函数表，macOS arm64 下为 936 字节。`ooa_adm_binding_view` 从 152 增至 160 字节，`ooa_adm_matrix_term_view` 从 96 增至 160 字节。新增的 `encoding` 按 64 字节整体写入。旧视图保留展开后的线性增益、延迟和来源身份。`OOA_RENDER_ADM_ALLOCENTRIC` 占用渲染器选项位 64。PSR 近场及扩散沿用已有的几何与角度参数。macOS arm64 的 1.55、1.56 C11 宿主已交叉加载两版动态库，覆盖场景和多接口 ADM。见[短视图与能力测试](../tests/python_wrapper_tests.py)、[矩阵链](../tests/adm_matrix_chain.py)及[对象声像](../tests/adm_allocentric.py)。

## 定时矩阵与 PSR 自动布局

ABI 1.55 追加 `adm_matrix_block`。macOS arm64 的函数表从 928 增至 936 字节，`ooa_adm_limits` 从 128 增至 136 字节，`ooa_adm_binding_view` 从 144 增至 152 字节，`ooa_adm_matrix_term_view` 从 72 增至 96 字节。`OOA_RENDER_PSR_AUTO` 使用现有配置的标志位。[C 宿主](../tests/adm_multi_host.c)覆盖 1.54 容量读取静态行、短视图请求定时行与正延迟项、延迟预算边界和时间分数。[交付失败测试](../tests/adm_c_api_allocation_tests.cpp)在提交场景失败后改变读取长度，再核对跨帧历史与 PCM。

## Direct Matrix 与 HOA 近场参数

ABI 1.54 追加 `adm_matrix_term`。macOS arm64 的函数表从 920 增至 928 字节。`ooa_adm_binding_view` 从 128 增至 144 字节，`ooa_element_desc` 从 168 增至 176 字节，`ooa_element_view` 从 184 增至 192 字节，`ooa_render_config` 从 168 增至 176 字节。旧容量查询普通绑定和零半径元素时保留原语义。对需要新字段才能准确描述的矩阵绑定或非零半径元素，短视图返回 `OOA_ABI_MISMATCH`。见[矩阵来源与快照持有期](../tests/adm_multi_host.c)和[近场参数及原生渲染](../tests/scene_c_api_tests.c)。

## 多接口 PCM

ABI 1.53 追加 `adm_reader_open_multi` 和 `adm_serial_read_multi`。macOS arm64 的 `ooa_api_v1` 从 904 增至 920 字节，`ooa_adm_serial_config` 从 48 增至 64 字节，`ooa_adm_binding_view` 从 112 增至 128 字节。[多路 C11 宿主](../tests/adm_multi_host.c)覆盖短结构、回调来源、时钟分歧、帧与快照持有期。[分配失败测试](../tests/adm_c_api_allocation_tests.cpp)在多路交付失败后缩短请求并重试。使用 1.52 与 1.53 头文件分别编译的 [ADM 文件客户端](../tests/adm_c_api_tests.c)在对方版本的库上通过原有用例。

## SXML 传输映射

ABI 1.52 只在原有结构末尾追加字段。macOS arm64 上，`ooa_api_v1` 从 896 增至 904 字节，`ooa_adm_config` 从 48 增至 56 字节，`ooa_adm_metadata_view` 从 160 增至 168 字节。[C11 宿主](../tests/adm_transports_host.c)验证旧容量、显式选择、回调提前中止、XML 限额、跳转后的逐样本 PCM 和持有期。以 1.51 和 1.52 头文件分别编译的 [ADM 客户端](../tests/adm_c_api_tests.c)在另一版本库上通过原有文件读取测试。

[Python](../tests/adm_sxml_file.py)和 [CLI](../tests/cli_tests.py)还验证分段继承、声明顺序、两种映射与双载体选择。旧库可以继续默认读取，新增的选择请求在打开前被拒绝。

## BW64 文件中的 XML 载体

ABI 1.51 在 `ooa_adm_metadata_view` 尾部增加两个 32 位字段和两个 64 位字段。macOS arm64 的视图从 136 增至 160 字节，函数表仍为 896 字节。[C11 文件宿主](../tests/adm_c_api_tests.c)分别用 1.50 和 1.51 的头文件编译，与另一版本的动态库配对运行。旧 Python 客户端通过 1.51 动态库读取三段 SXML，信号随第 2 轨从左前方移到右前方和中置。

[分配失败测试](../tests/adm_c_api_allocation_tests.cpp)在交付第二份 SXML 文档的最后一次视图分配时注入失败，验证位置和第一份快照保持原值，再缩短请求并检查第二份快照、方向和 PCM。[文件读取测试](../tests/adm_sxml_file.py)另覆盖回调中断、非默认节目、压缩开关和原生帧寿命。

## S-ADM 串行读取

ABI 1.50 在 `dts_ace_frame_info` 后追加九个入口。macOS arm64 上函数表从 824 字节增至 896 字节。以 1.49 头文件编译的 C 宿主在新库上仍可读取 ADM 文件。区间 824 至 896 字节的每种表容量都经过验证，完整表可用时 Python 才启用串行入口。

[C11 宿主](../tests/adm_serial_host_tests.c)核对分段合并、跨帧元数据、指定音轨的样本与对象位置、失步和重同步。持有的帧和元数据在读取器销毁后仍可用。[Python 渲染测试](../tests/python_wrapper_tests.py)选取第二条输入轨，在 5.1 输出上核对左前方信号、等待同步时的全路静音以及重同步后的中置信号。[分配失败测试](../tests/adm_c_api_allocation_tests.cpp)在同一帧的各次分配处引入失败，随后以更短缓冲重试并核对首样本与剩余帧数。测试范围为进程内的元数据文档和 PCM。

## DTS-HD 异频混音

ABI 1.49 新增读取器标志 `OOA_DTS_EXSS_MIX_RESAMPLE` 和 `ooa_dts_info.exss_mix_lookahead_samples`。macOS arm64 上函数表仍为 824 字节，帧信息仍为 384 字节，新字段位于偏移 380。宿主应同时核对次版本与写入长度。分别用 ABI 1.48、1.49 头文件编译 [Core](../tests/dts_native_host_tests.c)、[Express](../tests/dts_express_host_tests.c) 和 [UHD](../tests/dts_uhd_host_tests.c) 的 C11 宿主，交换动态库，六组测试通过。

[Python 宿主](../tests/python_wrapper_tests.py)覆盖两种转换方向、分片与预卷、字节流与整包、复制、排空及时间轴边界。[逐样本对照](../tests/dts_exss_mix.py)采用独立的离线卷积，验证范围为合成节目与 OOA 的转换规则。

## DTS-HD 空间呈现与多子流

ABI 1.48 沿用 1.47 的 C 函数表和结构布局。macOS arm64 上，分别按两个版本的头文件编译 Core、Express 和 UHD 宿主，六组双向换库测试通过。C++ 实验接口的 `DtsPoint` 新增时序更新，`DtsHdFrame` 和 `DtsXllFrame` 增加时间码和替换信息，直接使用这些类型的 C++ 客户端需重新编译。[宿主测试](../tests/python_wrapper_tests.py)逐段核对原生对象位置、预卷后的采样起点、半包快照和固定高度平面。[跨子流输入](../tests/dts_exss_chain.py)核对目录选择、状态位集、分块、截断和随机读取。数值证据来自合成输入和逐资产对照。

## DTS-HD 跨 AU 时间对齐

ABI 1.47 沿用 1.46 的函数表、配置和帧视图布局。在 macOS arm64 上，用两个版本的头文件分别编译 Core、Express 和 UHD 的 C 宿主，双向交换动态库后六项运行均通过。[Python 宿主](../tests/python_wrapper_tests.py)核对组内预卷、跨片快照、字节与样本起点、回退标志和截断诊断。[分片对照](../tests/dts_core_alignment.py)以同一批子帧组成长短两种 Core，逐样本比较 XLL、XXCH 和多资产混音。

## DTS-HD 兼容 Core 分片

ABI 1.46 沿用 1.45 的函数表和配置。macOS arm64 上，`ooa_dts_info` 从 376 增至 384 字节，`exss_core_aus` 位于偏移 376，占 4 字节。读取新字段前核对库版本和 `written_size`。

[Core](../tests/dts_native_host_tests.c)、[Express](../tests/dts_express_host_tests.c) 和 [UHD](../tests/dts_uhd_host_tests.c) 的 1.45 与 1.46 C 宿主已在 macOS arm64 上双向换库验证。对同一份 24 个物理 AU 的分片流，旧版和新版 [C 示例](../examples/c_dts.c)加载 1.46 库都收到 3 帧、每声道 12,288 个采样点。1.45 示例按交付次数统计 AU，1.46 示例另用 `exss_core_aus` 区分物理 AU 数。[Python 测试](../tests/python_wrapper_tests.py)覆盖跨片快照、预卷、短视图和时间轴。

## DTS-HD 混音资产的 XLL 状态

ABI 1.45 沿用 1.44 的函数表和读取器配置。在 macOS arm64 上，`ooa_dts_info` 由 360 增至 376 字节。[容量测试](../tests/dts_uhd_host_tests.c)逐字节改变视图大小，确认 `exss_xll` 的 16 字节整体写入，旧前缀与视图外的字节保持原有约定。

[Core](../tests/dts_native_host_tests.c)、[Express](../tests/dts_express_host_tests.c) 和 [UHD](../tests/dts_uhd_host_tests.c) 的 1.44 和 1.45 宿主在 macOS arm64 上已双向换库验证。旧 C 示例加载新库可读取含兼容 Core 等待帧的节目。新示例加载旧库可读取原有的多资产混音及压缩比例。[Python 测试](../tests/python_wrapper_tests.py)另覆盖半包快照、预卷、切流、部分静音和未完成的 XLL 资产。

## DTS-HD 混音前压缩

ABI 1.44 沿用 1.43 的函数表。macOS arm64 上，`ooa_dts_config` 仍为 160 字节，`exss_mix_drc_percent` 位于原尾部填充的偏移 156。只有 `OOA_DTS_EXSS_MIX_DRC_PERCENT` 置位时才读取该字段。`ooa_dts_info` 由 344 增至 360 字节，`exss_drc` 作为 16 字节整体写入。

[Core](../tests/dts_native_host_tests.c)、[Express](../tests/dts_express_host_tests.c) 和 [UHD](../tests/dts_uhd_host_tests.c) 的 1.43 与 1.44 宿主在 macOS arm64 上通过双向换库验证。[C 示例](../examples/c_dts.c)在旧库上可读取普通混音，显式请求压缩比例时提示所需 ABI 版本。新库已核对默认值、0% 和 35% 的实际混音读取。

## DTS-HD 多资产混音

ABI 1.43 增加 `OOA_DTS_NATIVE_EXSS_MIX_V1` 和 `OOA_DTS_EXSS_MIX`，沿用 1.42 的读取器配置与函数表。macOS arm64 的 `ooa_dts_info` 仍为 344 字节，新字段 `exss_asset_mask` 占用偏移 340 处的 4 字节尾部填充。读取时同时核对库版本、输出类型和 `written_size`。

在 macOS arm64 上，[Core](../tests/dts_native_host_tests.c)、[Express](../tests/dts_express_host_tests.c) 和 [UHD](../tests/dts_uhd_host_tests.c) 的 1.42 与 1.43 宿主已双向换库验证。[Python 测试](../tests/python_wrapper_tests.py)核对稀疏资产掩码、短视图、半包克隆和预卷后的实际输出。[多资产测试](../tests/dts_exss_mix.py)覆盖增益过渡和重复区间的 PCM。

## DTS-HD 多节目选择

ABI 1.42 沿用 1.41 的函数表。`ooa_dts_config` 追加 `exss_presentation`，`ooa_dts_info` 追加完整写入的 `exss` 记录。macOS arm64 的配置由 152 增至 160 字节，帧信息由 328 增至 344 字节。旧帧信息末尾的 4 字节填充保留在原前缀中。

在 macOS arm64 上，[Core](../tests/dts_native_host_tests.c)、[Express](../tests/dts_express_host_tests.c) 和 [UHD](../tests/dts_uhd_host_tests.c) 的 1.41 与 1.42 宿主已双向换库验证。测试覆盖短配置、跨字段容量、旧选择入口、资产换序、预卷与克隆。[文件测试](../tests/dts_exss_presentations.py)另对照节目 PCM、时钟、裁剪及错误归属。

## DTS Core 双单声道和终止帧

ABI 1.41 增加 A、B 两种呈现，`ooa_dts_info` 末尾追加 `core_padding_samples`。函数表与创建参数沿用 1.40 的布局。[C11 测试](../tests/dts_native_host_tests.c)核对旧前缀、单字节分块、相邻终止帧、信号身份与源偏移。macOS arm64 上，1.40 头文件编译的原生 DTS 宿主已用 1.41 库运行，1.41 宿主已用 1.40 库回归原有呈现。

## DTS Express 内嵌立体声

ABI 1.40 在原呈现枚举中增加 [`OOA_DTS_NATIVE_EXPRESS_STEREO_V1`](HOST_API.md#原生-dts-express)，沿用 1.39 的函数表与结构布局。[C11 宿主](../tests/dts_express_host_tests.c)以独立双声道作为参考，核对节目换序、预卷、克隆和分块解码后的左右声道样本。macOS arm64 上，按 1.39 头文件编译的宿主已用 1.40 库通过原有多节目测试。

## DTS-UHD XLL 峰值码率缓冲

ABI 1.39 在 `ooa_dts_info` 尾部追加 32 字节的 [`uhd_pbr`](HOST_API.md#dts-uhd-xll-峰值码率缓冲)，macOS arm64 的结构大小由 288 增至 320 字节。函数表和创建参数保持原布局。[C11 读取器](../tests/dts_uhd_host_tests.c)验证 1.38 前缀、物理 AU 与单字节输入、静音区间、克隆、重置和截断位置。[C++ 索引](../tests/dts_uhd_seek_host.cpp)从只含四字节音频的末包恢复。macOS arm64 上已用 1.38 头文件构建的消费者读取 1.39 的 PBR 码流，并用新宿主加载旧库回归既有输入。

[读取器预卷](HOST_API.md#dts-uhd-对象预卷)复用 `dts_preroll`。C11 测试在 48 和 192 kHz 下预卷七包、克隆并重置原读取器。副本解码最后一包，首帧从 AU 0 开始，样本与字节区间的右端点分别为 `INT64_MAX` 和 `UINT64_MAX`。另核对预卷时的元数据错误。[Python 测试](../tests/python_wrapper_tests.py)逐包覆写已提交的输入缓冲，从不同预取位置继续，比较连续解码的波形和场景。

## DTS-UHD 播放电平

ABI 1.38 保留函数表，在渲染配置与结果末尾分别追加[电平策略和逐帧报告](HOST_API.md#dts-uhd-播放电平)。macOS arm64 上 `ooa_render_config` 从 152 增至 168 字节，`ooa_render_result` 从 72 增至 136 字节。[独立 ctypes 消费者](../tests/c_api_ffi.py)检查旧前缀与截在新字段内部的容量，核对剩余字节及实际 PCM。[XLL](../tests/dts_uhd_host_tests.c) 与 [ACE](../tests/dts_ace_host_tests.c) 测试覆盖按呈现选择、重试、克隆、重置、预读和排空。macOS arm64 已用 1.37 与 1.38 的头文件及动态库双向核对，旧库拒绝新策略。默认配置的 54 份合成输入共 215,040 帧 5.1 WAVE 逐字节一致。

## 原生 DTS 状态复制

ABI 1.37 保持函数表和输入配置布局，在 `ooa_dts_info` 尾部追加[呈现级静态参数数组](HOST_API.md#dts-uhd-呈现响度与动态范围参数)。macOS arm64 上该结构从 272 增至 288 字节。每条 `ooa_dts_uhd_static_metadata` 占 872 字节，包含 16 项测量和三档 DRC 的内联空间。[XLL 宿主](../tests/dts_uhd_host_tests.c)、[ACE 宿主](../tests/dts_ace_host_tests.c)和[索引测试](../tests/dts_uhd_seek_host.cpp)覆盖数组边界、帧所有权、分包、继承、预读、排空及随机读取。已在 macOS arm64 上以 1.36 和 1.37 的头文件及动态库双向核对既有输入。

ABI 1.36 保持函数表布局，在 `ooa_dts_config` 和 `ooa_dts_info` 末尾分别增加[对象调节和属性数组](HOST_API.md#dts-uhd-对象属性与调节)。在 macOS arm64 上，两者从 136 和 256 字节增至 152 和 272 字节。新调节项为 32 字节，属性项为 72 字节。[C11 宿主](../tests/dts_uhd_host_tests.c)交叉加载 1.35 与 1.36，核对短前缀、数组步长、帧持有、重置、克隆、越界诊断、原始波形及 5.1 输出。[索引测试](../tests/dts_uhd_seek_host.cpp)核对末帧释放、区间读取与追加失败后保留的对象属性。

ABI 1.35 在元素末尾追加[物理点几何](HOST_API.md#物理点几何)。macOS arm64 的 `ooa_element_view` 由 176 增至 184 字节，`ooa_element_desc` 由 160 增至 168 字节。[C11 场景测试](../tests/scene_c_api_tests.c)核对旧容量、指针生命周期、数组步长、数值范围和复制后的实际增益。[读取器测试](../tests/dts_uhd_host_tests.c)覆盖屏幕、距离及无几何元素。1.34 和 1.35 的两版头文件与动态库已在 macOS arm64 上交叉运行这两组宿主。

32 位平台在 `point_controls` 后保留一个字，避开 1.34 在 8 字节对齐下的尾部填充。i686 Windows 与 armv7 Linux 的视图和描述符中，`point_geometry` 偏移分别为 152 和 120 字节。上述 32 位结果为交叉编译的布局核对，运行时验证仍待补充。

ABI 1.34 沿用函数表，扩展[物理点空间控制](HOST_API.md#物理点空间控制)。macOS arm64 上 `ooa_element_view` 从 168 字节增至 176 字节，`ooa_element_desc` 从 152 字节增至 160 字节。以 1.33、1.34 两版头文件与动态库交叉运行 [DTS-UHD](../tests/dts_uhd_host_tests.c) 与[场景](../tests/scene_c_api_tests.c) C 宿主。普通元素兼容旧视图。新库交付带控制参数的元素时，旧视图收到 `OOA_ABI_MISMATCH`。新视图另核对排除集合、扩散区间及释放原帧后的重建结果。

ABI 1.33 增加查询位 `OOA_POINT_LAYOUT_MIXES`。macOS arm64 上以 1.32 和 1.33 两版头文件、两版动态库交叉运行 [DTS-UHD](../tests/dts_uhd_host_tests.c) 与[场景](../tests/scene_c_api_tests.c) C 宿主。新库验证逐波形的矩阵项、共享信号的空行和矩阵与位置渲染之间的平滑。旧库拒绝新查询位。C 结构和函数表大小保持不变。

ABI 1.32 增加能力查询位 `OOA_LAYOUT_MIX_SMOOTHING`，沿用 1.31 结构和函数表。macOS arm64 上用 1.31 和 1.32 两版头文件与动态库交叉运行 [DTS-UHD](../tests/dts_uhd_host_tests.c) 和[场景](../tests/scene_c_api_tests.c) C 宿主。旧库拒绝新查询位。新库另验证非零矩阵的平滑参数、视图复制、跨帧增益和重置。

ABI 1.31 保留函数表。新增的 `uhd_default_channel_mask` 在 macOS arm64 上占用 `ooa_dts_info` 尾部原有的 4 字节填充，结构大小仍为 256 字节。宿主同时核对次版本与写入长度。[DTS-UHD 宿主](../tests/dts_uhd_host_tests.c)与[场景宿主](../tests/scene_c_api_tests.c)覆盖 1.30 和 1.31 的视图前缀、矩阵数组及复制。矩阵非空时旧视图容量不足会返回 `OOA_ABI_MISMATCH`。另用 1.30 头文件重建六个 DTS 宿主和场景宿主，加载 1.31 动态库通过原有用例。

ABI 1.30 沿用函数表，追加 DTS-UHD 类型 4 能力位和 `ooa_dts_info.uhd_default_representation`。[C11 宿主](../tests/dts_uhd_host_tests.c)在 macOS arm64 上用 1.29 和 1.30 两版头文件及库交叉核对能力查询、旧视图前缀、克隆、重置和持帧读取。逐样本测试区分原始波形和按 ACN 排列的分量，覆盖点对象与声场共用信号。

ABI 1.29 保留函数表，在 `ooa_dts_info` 末尾追加录音棚参数，在元素视图和描述符末尾追加 `reset_gain_history`。[DTS-UHD 宿主](../tests/dts_uhd_host_tests.c)核对两种新点登记规则、克隆及数组的短前缀。[场景宿主](../tests/scene_c_api_tests.c)核对重置标志、缺字段拒绝与旧描述符步长。macOS arm64 上，1.28 的六个 DTS 宿主均可读取 1.29 库。旧场景测试将 `required_size` 固定为 144 字节，1.29 按约定报告 152 字节。两版头文件和库的交叉测试以 `written_size` 核对完整字段边界，用同一库的长、短视图核对 `required_size`。

ABI 1.28 在 `ooa_dts_config` 末尾加入[节目选择](HOST_API.md#dts-uhd-节目选择)，在 `ooa_dts_info` 末尾加入呈现目录和波形总数，沿用 1.27 的函数表。[C11 宿主](../tests/dts_uhd_host_tests.c)覆盖选择标志、短前缀、共享波形、跨呈现对象、增益和克隆。macOS arm64 上用 1.27 与 1.28 两版宿主和库交叉加载，旧版视图可读取单呈现。多呈现要求完整目录字段，旧视图返回 `OOA_ABI_MISMATCH`。

ABI 1.27 沿用 1.26 的函数表，在两个帧结构和一个 DTS 视图尾部增加[呈现增益与重建字段](HOST_API.md#dts-uhd-呈现增益)。[C11 宿主](../tests/dts_uhd_host_tests.c)覆盖两种映射、16 种掩码、对象筛选、预测继承、重置和视图截断。[通用帧](../tests/scene_c_api_tests.c)验证跨步长复制、生命周期和旧前缀。macOS arm64 上交叉加载 1.26 和 1.27 库，旧宿主持有原有严格行为，旧库对显式映射返回不支持。

ABI 1.26 沿用 1.25 的函数表和结构布局。两个互斥标志选择 DTS-UHD 多点对象的[索引位宽](HOST_API.md#dts-uhd-点索引位宽)。[C11 宿主](../tests/dts_uhd_host_tests.c)在同一份双解码流上验证两种空间位置、共享波形、点停用、选择和克隆。macOS arm64 上，用 1.25 头文件编译的六个 DTS 宿主通过 1.26 库验证。新版 CLI 搭配 1.25 库保留自动读取，显式位宽请求返回不支持。

ABI 1.25 沿用 1.24 的函数表与结构布局。独立 XLL 使用新的查询标志和呈现值，通过既有 `hd_au_flags` 区分等待静音与换流淡入。[C11 宿主](../tests/dts_standalone_xll_host_tests.c)覆盖整包及分块、预卷和切流、半包克隆、重置、帧所有权和截断诊断。macOS arm64 上，1.24 头文件编译的五个 DTS 宿主通过 1.25 基础库测试，1.25 C 示例加载 1.24 库可读 Express，显式请求独立 XLL 时报告所需版本。

ABI 1.24 沿用 1.23 的函数表。`ooa_dts_config.express_presentation` 位于 `ace` 之后，只有设置 `OOA_DTS_SELECT_EXPRESS_PRESENTATION` 才读取。[C11 宿主](../tests/dts_express_host_tests.c)覆盖字段长度、默认与显式选择、资产换序、预卷、克隆和错误定位。macOS arm64 上，1.23 与 1.24 的配置结构均为 128 字节，新字段占用旧结构末尾 4 字节填充。用 1.23 头文件编译的宿主在两版库上解码单节目立体声与 5.1，PCM 逐字节相同。旧宿主在四种填充值下均拒绝多节目输入。1.24 示例加载 1.23 库可读取默认单节目，显式选择时报告所需 ABI 版本。

ABI 1.23 在 `ooa_dts_config` 末尾增加完整的 ACE 选项组，在函数表末尾增加 `dts_ace_frame_info`。[C11 宿主](../tests/dts_ace_host_tests.c)覆盖旧配置尾部填充、短输出、部分声道绑定、前瞻时间轴、半包克隆和末尾排空。macOS arm64 交叉加载 1.22 和 1.23 的原生及完整动态库，1.8 至 1.23 头文件编译的 HD 与 UHD 宿主各通过 64 组，1.17 至 1.23 的原生宿主通过 28 组。测试范围为这两版库的 DTS 接口。

ABI 1.18 保持 1.17 的结构布局和函数表。新增 `OOA_DTS_NATIVE_VQ` 查询标志，`OOA_DTS_NATIVE_CORE | OOA_SCENE_CLONEABLE` 协商原生读取器快照。[C11 宿主](../tests/dts_native_host_tests.c)验证半包、预卷、预测历史、重置、独立销毁与 epoch。[分段渲染测试](../tests/dts_cli.py)在带 Core 残差的 D4 流上比较完整输出与重复区间，检查实际读量。原生快照把检查点之前的解码预卷降到零，渲染器仍处理从检查点到目标样本的间隔和双耳延迟。

ABI 1.22 以 `OOA_SCENE_ADAPT_BED` 扩展扬声器场景的能力查询和配置，保留原有 C 结构和函数表。macOS arm64 上用 1.8、1.12 至 1.22 头文件交叉加载 1.21 和 1.22 动态库，HD 与 UHD 共 48 组通过。1.17 至 1.22 的原生宿主在两版独立和完整构建通过 24 组，1.21 的 C 场景宿主通过四组。旧库保持严格路由，拒绝新的适配标志。实验性 C++ 接口的 `EarRendererOptions` 增加成员，C++ 消费者需与套件一同重编译。

ABI 1.21 保留 1.20 的结构和函数表，增加 Express 查询与呈现。C11 与 Python 验证 4,096 样本帧的起点、声道顺序、分块输入、预卷和半包快照。macOS arm64 上，1.8 和 1.12 至 1.21 的头文件交叉加载 1.20、1.21 动态库，HD 与 UHD 通过 44 组，1.17 至 1.21 原生宿主在两版独立及完整构建通过 20 组。旧表构建继续报告原有能力。

ABI 1.20 保留 1.19 的布局，增加 `OOA_DTS_NATIVE_HRA_V1` 和 `OOA_DTS_NATIVE_HRA`。C11 与 Python 核对独立编解码器配置、XBR PCM、按块读取、快照及未启用扩展时的诊断。macOS arm64 上，1.8 和 1.12 至 1.20 的头文件交叉加载 1.19、1.20 动态库，HD 与 UHD 共 40 组通过。1.17 至 1.20 的原生宿主交叉加载两版独立及完整构建，16 组通过。

ABI 1.19 保留 1.18 的布局，增加 ES / 96/24 呈现和 XCh / X96 能力标志。C 和 Python 宿主覆盖兼容 Core、独立后中置和双倍时钟、半包克隆与重置。macOS arm64 上，1.8 和 1.12 至 1.19 的头文件交叉加载 1.18、1.19 动态库，HD 与 UHD 共 36 组通过。另有 1.17 至 1.19 原生宿主交叉加载两版独立及完整构建，12 组通过。

macOS arm64 上，以 1.8、1.12、1.13、1.14、1.15、1.16、1.17、1.18 头文件分别编译 HD 与 UHD 宿主，交叉加载 1.17、1.18 动态库，32 组组合通过。另以 1.17、1.18 原生宿主交叉加载两版独立及完整构建，8 组组合通过。

对八个 AU 的 D4 合成轨，以 512 样本为检查点间隔，乱序读取五段。使用相同 CLI 分别加载 1.17 和 1.18 原生库。7.1.4 总读取量从 374,444 降至 187,220 字节，双耳从 416,044 降至 228,820 字节，两种目标的解码预卷从 4,608 降至 0 帧。每个目标的 WAV 分别逐字节相同。首次建索引仍需扫描全轨。

## DTS-HD 对象随机访问

ABI 1.16 保留 1.12 的函数表。在 macOS arm64 上，`ooa_dts_info` 从 104 字节扩至 108 字节，追加 `hd_au_flags`。分别用 ABI 1.8、1.12、1.13、1.14、1.15、1.16 头文件编译 [HD](../tests/dts_host_tests.c) 和 [UHD](../tests/dts_uhd_host_tests.c) 两个 C11 宿主，交叉加载 1.15、1.16 动态库，24 组组合通过。短视图只写入完整字段。

ABI 1.17 在既有字段中增加一项查询标志和四种原生 DTS 呈现，保持 1.16 的函数表和结构布局。macOS arm64 上用上述六版和 1.17 的头文件分别编译两个 C11 宿主，交叉加载 1.16、1.17 动态库，28 组组合通过。[原生 DTS 宿主](../tests/dts_native_host_tests.c)另验独立能力查询、错配拒绝、分块、预卷、重置、对象身份和 PCM。

[C++20 宿主](../tests/dts_uhd_seek_host.cpp)用自写 D4 信号覆盖静态字段继承、Core 残差、负样本起点、64 位离散字节位置和双耳尾音。帧时钟与逐样本 PCM 均以连续渲染为基准。[Matroska](../tests/dts_hd_container_cli.py) 与 [MP4](../tests/dts_hd_mp4_cli.py) 另查轨道、包偏移、编辑、错误后保留已有文件和跨段读取。此项验证工作线程上的跳转等价性。商业音轨、实时性能和跨平台二进制兼容性各自验收。

## DTS-HD 扩展对象源

ABI 1.15 通过 `OOA_DTS_HD_EXPANDED_SOURCES` 查询和启用扩展，函数表和读取配置保持原有布局。macOS arm64 的 `ooa_dts_info` 从 96 字节扩到 104 字节，尾部依次写入声明数和按位置估算的点位集。[DTS-HD](../tests/dts_host_tests.c) 和 [DTS-UHD](../tests/dts_uhd_host_tests.c) 两套 C 宿主使用 ABI 1.8、1.12、1.13、1.14、1.15 头文件分别连接 1.14 与 1.15 的完整 Release 库，20 种组合均通过。验证范围包括短视图、新标志协商、旧配置拒绝新增载体和新配置的波形、位置、渲染与预卷。

## DTS-HD 混合场景

ABI 1.14 保留 1.13 的函数表，`ooa_dts_info` 尾部增加 `hd_fold`。macOS arm64 上视图从 92 字节增至 96 字节。短视图按完整字段写入。两个 DTS 宿主以 1.8、1.12、1.13、1.14 头文件分别连接四版库，覆盖 32 种组合。旧库使用对应版本的 API 与 DTS 源码隔离重建，渲染验证限 1.14 完整构建。新用例检查独立能力查询、旧模式拒绝新增载体、5.1 角色、Mode 0 增益、输入分块与重置。

ABI 1.13 保留 1.12 的函数表与结构布局，增加呈现值和能力查询标志。[DTS 宿主](../tests/dts_host_tests.c)分别使用 ABI 1.8、1.12、1.13 的 C 头文件构建，在 macOS arm64 加载 1.12 和 1.13 的库。六种组合均按能力校验声道输出与预卷。1.13 宿主还检查旧库拒绝新增查询、新库按构建配置报告支持，并在启用 DCA 时检查场景身份、字节流与整包一致性和渲染输出。

## DTS 预卷

ABI 1.12 在函数表末尾增加 `dts_preroll`。macOS arm64 上表长从 808 字节增至 816 字节，读取配置和帧视图仍为 80、92 字节。[C 宿主](../tests/dts_host_tests.c)用 1.8、1.11、1.12 头文件构建，分别加载 1.11 与 1.12 的库，按两端能力验证声道解码与预卷。带预卷的恢复结果与顺序解码的 12 路 PCM 逐样本比较。另覆盖字节流残留前缀、重复预卷、损坏输入、重置及非零起点。

## DTS-UHD 对象选择

ABI 1.11 保留 1.10 的函数表，扩展 DTS 读取配置与帧视图的尾部。[宿主测试](../tests/dts_uhd_host_tests.c)覆盖能力协商、选择标志、配置截断、重复 ID、旧版帧视图与两个 ID 数组的部分容量、读取器销毁后查询保留帧。macOS arm64 上函数表仍为 808 字节，`ooa_dts_config` 从 40 字节增至 80 字节，`ooa_dts_info` 从 28 字节增至 92 字节。分别用 1.8、1.10、1.11 头文件编译同一 C 宿主，加载 1.10 和 1.11 动态库的六种组合均通过对应的点对象测试。用 `25a2b1c` 的 ABI 1.10 与 1.11 交叉加载 CLI 和动态库，四种组合从对象组、增益平滑和多点活动三种自写码流导出的 5.1 和双耳 WAVE 逐字节相同。旧库拒绝显式选择。

## 场景和 DTS-UHD 检查点

ABI 1.10 在原表末尾增加两个函数指针，macOS arm64 的函数表从 792 字节增至 808 字节。[C 前缀测试](../tests/c_api_tests.c)逐字节改变容量，检查只写入完整函数指针。用 `76c892f` 的 ABI 1.9 和 ABI 1.10 分别交换 CLI 与动态库，四种组合顺序渲染同一组带平滑的 DTS-UHD 信号，双耳 WAVE 逐字节一致。两版 Python 封装与库的四种组合也得到相同的 5.1 PCM。旧库保留 792 字节的函数表前缀。

[独立 C++20 宿主](../tests/dts_uhd_seek_host.cpp)通过安装的头文件和动态库检查超过 4 GiB 的包地址、建表中的跳转、读取中断后重试、epoch 隔离、去相关延迟和双耳尾音。[场景测试](../tests/scene_binaural_tests.cpp)与 [TrueHD 宿主](../tests/truehd_c_api_tests.c)验证从副本继续渲染后再次复制、排空得到相同的 PCM。动态头姿和 DTS Core/HD 的读取器复制留待单独验收。

## 物理点对象增益平滑

[ABI 1.8 头](../tests/abi/1.8/ooa/ooa.h)取自 `8c7d51e`。ABI 1.9 保留函数表并在元素描述、元素视图尾部追加系数。非零输入通过 `OOA_FRAME_GAIN_SMOOTHING` 协商，读取时要求对应视图容量。[C11 场景测试](../tests/scene_c_api_tests.c)核对短前缀、无效字段、跨帧滤波、短缓冲区重试与重置。[Python 测试](../tests/python_wrapper_tests.py)比较原帧与复制后重建的场景输出。

macOS arm64 实测两版函数表均为 792 字节。元素描述从 120 增至 128 字节，视图从 136 增至 144 字节。以 1.8 头编译的宿主可在 1.9 库内直接渲染含平滑的帧；旧视图读取该元素时返回 `OOA_ABI_MISMATCH`。以 1.9 头编译的宿主请求最低 1.8 时可加载两版库，1.8 对平滑能力标志返回 `OOA_UNSUPPORTED`。同一进程内的不同库实例独立管理原生帧。

## DTS 读取器

[ABI 1.7 冻结头](../tests/abi/1.7/ooa/ooa.h)取自 `43a39c8`。1.8 在原函数表末端追加七个 DTS 函数。macOS arm64 旧表 736 字节，新表 792 字节。[旧宿主](../tests/dts_abi_compat.c)以 735、736、743 字节容量验证表尾写入边界，并复验 TrueHD 诊断、克隆和恢复。以 1.7 编译的同一可执行文件换用 1.8 库仍能解码。1.8 宿主加载 1.7 库、最低要求设为 1.7 时得到 736 字节前缀，显式要求 1.8 时返回 `OOA_ABI_MISMATCH`。

[声道床测试](../tests/dts_host_tests.c)和[点对象测试](../tests/dts_uhd_host_tests.c)检查按包与逐字节消费、负起点、64 位字节位置、错误重置和跨读取器生命周期的帧持有。DTS-UHD 的独立信号、对象反向绑定、增益和轨迹以自写向量验证。各平台的 ABI 稳定性仍按独立门槛验收。

## TrueHD 工作线程

[ABI 1.6 头](../tests/abi/1.6/ooa/ooa.h)取自 `ca20491`。1.7 在 `render_plan_execute` 之后追加七个入口。macOS arm64 下以两个版本的头分别编译 C11 宿主并交叉加载两版库。旧表为 680 字节，新表为 736 字节。两个旧表组合及新宿主请求 1.6 时均得到完整旧前缀，新宿主向旧库要求 1.7 时回报 `OOA_ABI_MISMATCH`。新表在新库上成功创建和销毁 TrueHD 渲染器。

[独立 C11 测试](../tests/truehd_c_api_tests.c)核对槽位与时间、输出容量、错误后重置、克隆、尾帧和缺少后端时的返回值。[文件消费者测试](../tests/truehd_cli.py)核对实际 WAV、裁剪及失败时的输出保留。C 入口运行在工作线程。

原生采样率和双耳状态恢复复用 `required_flags`，函数表、输入与输出结构的布局保持不变。以 `08d2e35` 的 1.7 头编译的旧宿主按原合同接收 48 kHz、至多 40 帧的 AU，其他采样率返回 `OOA_UNSUPPORTED`。零标志的双耳读取器也保留原先的复制拒绝语义。新宿主分别用 `OOA_TRUEHD_NATIVE_RATES` 和 `OOA_TRUEHD_CLONEABLE` 协商扩展。

## 双向换库

[ABI 1.5 头](../tests/abi/1.5/ooa/ooa.h)取自 `3eaf467d0dcb4973ce4f14b6a2ae5cd2031513cb`。该快照的函数表以 `renderer_add_head_pose` 结尾。1.6 在其后追加 `render_plan_create`、`render_plan_destroy`、`renderer_prepare` 和 `render_plan_execute`。较早的 1.5 开发版本也有更短的表，调用可选函数前应确认整个指针落在 `written_size` 内，指针有效且对应能力可用。

[交叉验证脚本](../tests/abi/1.5/cross.py)以两个独立的 CMake 包分别编译并链接同一份 C11 宿主，每个二进制各运行两次。脚本用函数表中的 `query_capability` 定位实际加载的模块，和各自安装包导入的共享库按文件身份核对。已有当前版本安装目录时，在仓库根目录运行以下命令。旧提交须在本地可用。

```sh
work=$(mktemp -d)
mkdir "$work/source"
git archive 3eaf467d0dcb4973ce4f14b6a2ae5cd2031513cb | tar -x -C "$work/source"
cmake -S "$work/source" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build "$work/build" --config Release --parallel 2
cmake --install "$work/build" --config Release --prefix "$work/old SDK"
python3 tests/abi/1.5/cross.py --old-sdk "$work/old SDK" --sdk /path/to/current-sdk --work "$work/clients"
```

2026-12-14，macOS arm64、Apple Clang 21，旧版使用默认核心，新版使用完整 Release SDK。两版函数表分别为 648 和 680 字节，最后一个 1.5 函数的偏移均为 640。四次运行均通过。表中尺寸适用于本次平台，宿主使用 `sizeof` 和 `offsetof` 计算容量。

| 链接时的 SDK | 运行时的库 | 实际行为 |
| --- | --- | --- |
| 1.5 | 1.5 | 读取 648 字节，创建双声道帧并逐样本核对，核心报告场景渲染不可用。 |
| 1.5 | 1.6 | 写入 648 字节，报告完整表更大。调用旧表最后一项，立体声渲染器拒绝头部姿态，后续 PCM 正确。 |
| 1.6 | 1.5 | 要求 1.6 返回 `OOA_ABI_MISMATCH` 并清空表。改用最低版本 1.5 后得到 648 字节，新表尾保持空指针，新能力查询返回 `OOA_UNSUPPORTED`，旧帧接口正常工作。 |
| 1.6 | 1.6 | 协商完整表，四个新增入口可见，旧帧接口和立体声 PCM 正确。 |

[Core 工作流](../.github/workflows/core.yml)在默认核心配置上构建固定的 1.5 实现与当前实现，并运行同一组换库测试。默认核心只验证协商、实际加载路径、帧数据与可选模块缺席时的行为。渲染输出另由完整配置覆盖。

## 稳定版验收矩阵

[`tools/abi_acceptance.py`](../tools/abi_acceptance.py) 以同一候选版本对照一个基线 ABI。`run` 在本机取两个已安装的 SDK，`merge` 合并多个平台的报告。[验收宿主](../tests/abi/acceptance/host.c)只依赖 ABI 1.8 起已有的入口，分别用两份安装头文件编译，四种组合各运行一次。基线须为 ABI 1.8 或更新的提交。

| 阶段 | 检查 |
| --- | --- |
| 安装迁移 | 将两个 SDK 分别复制到含空格的新路径，检查安装文本中的原前缀、CMake 链接目标、实际加载路径及两版的加载名（SONAME、install name 或 DLL 名）。另以固定路径构建宿主，用另一版 SDK 整体替换该目录，宿主经 RPATH 或 `PATH` 加载新库，结果须与换库运行一致。升级、降级各一次。 |
| 版本与函数表 | 请求头文件版本、回退到 1.1、请求更高次版本和其他主版本。逐项核对 19、20、表头前后、首个指针前后、两端表长前后的写入长度和哨兵字节，以及写入范围内无空指针。 |
| 能力语义 | 零标志查询 0–255 号功能，只允许 `OOA_OK` 或 `OOA_UNSUPPORTED`。同一库对两个宿主的回答必须相同，可识别编号必须从 0 连续，数量等于该库自己头文件的 `OOA_CAP_*` 数。候选只能在末尾追加能力名。另测未知编号、未知标志、空指针和短结构。 |
| 后端错误 | 空配置、零采样率、越界信号、空帧、关闭的解码与渲染后端。TrueHD 截断、损坏和不支持的呈现逐项核对错误状态、epoch 与出错 AU 的字节位置。 |
| 实际调用 | 宿主创建帧并读回。核心必须解码 TrueHD，三种兼容呈现及第四呈现均按合成素材检查声道或槽位身份、长度与 PCM 样本。第四呈现整包和 7 字节分块的摘要须一致。可选后端启用时逐样本核对立体声渲染、检查单声道 AC-3 的采样率、帧长、正负样本及损坏输入的错误码。两版 Python 封装各加载两版库，核对版本、能力顺序和 C 查询结果。旧版 `capabilities()` 将未知能力归为关闭，支持 `feature_support()` 的版本须区分未知与关闭。 |

失败项逐条给出平台、组合、检查名、位置（`host.c` 行号、安装文件行号或工具步骤）和数值。同一宿主在两版库上读数不同但均符合合同的项列为“待评审”，不判失败，例如可用能力或 PCM 摘要的变化。报告只记录证据，冻结仍按下文另行评审。

```sh
python3 tools/abi_acceptance.py run --baseline /path/to/baseline-sdk --candidate /path/to/candidate-sdk \
  --work "$(mktemp -d)" --report abi-linux.json \
  --baseline-commit "$(git -C /path/to/baseline-source rev-parse HEAD)" \
  --candidate-commit "$(git -C /path/to/candidate-source rev-parse HEAD)"
python3 tools/abi_acceptance.py merge abi-linux.json abi-macos.json abi-windows.json
```

`run` 从本机读取系统和架构。提交号由调用方提供，应对应实际构建 SDK 的源码。合并时须提供两个不同的完整提交号，每个平台的六次 C 运行与四次 Python 加载均须成功。每版 SDK 的提交号、头文件 SHA-256（统一 LF 换行）、ABI、库版本和已启用能力须跨平台一致。动态库 SHA-256 按平台分别记录。`merge` 默认要求 `linux-x86_64,macos-arm64,windows-x86_64`，本机复核可用 `--require macos-arm64` 等完整平台名缩小范围。

[ABI 验收工作流](../.github/workflows/abi-acceptance.yml)分别在三平台从源码构建默认核心，以 ABI 1.99 的 `9e1e14a` 为默认基线。手动运行可指定默认分支上早于候选的完整提交号。默认核心包含 TrueHD 解码，AC-3 与场景渲染仅覆盖关闭时的行为。启用可选后端的 SDK 可用同一组命令另行验收。

macOS arm64 上以 `8c7d51e`（1.8）和 `9e1e14a`（1.99）分别对照 `b17c6c1`（1.101）默认核心，两组各通过六次 C 运行与四次 Python 加载。以同一 1.99 核心对照启用原生 AC-3 和 libear 的 1.101 构建，另验证了解码和立体声渲染。三平台冻结验收仍需同一对版本的完整矩阵。

## 冻结前的决策

1. 以最终头文件和库确定结构布局、常量、能力查询与错误语义。对照上述部分覆盖项补齐故障和上下文验证，列明与设计草案的差异。
2. 每项公开操作需要两个实际消费者的行为证据。1.6 的扬声器计划由[跨线程测试](../tests/oamd_plan_c_api_tests.cpp)和 [C11 播放宿主](../tests/player_host.c)验证。后者在 1、7、4096 字节分块、5.1.4 转 9.1.6 以及 200 轮跳转中对照同步 PCM。新旧宿主的独立集成仍需按产品负载验收。
3. 在 Linux x64、macOS arm64 和 Windows x64 上，以同一候选提交复核安装、换库和实际调用，记录按[稳定版验收矩阵](#稳定版验收矩阵)合并。将选定版本的头与消费者保留为后续兼容基线。首个稳定 profile 的语料、参考对照及发布条件另见 [M6 核对表](PROFILE.md#m6-核对表)。实时能力另按[测量要求](../tests/REALTIME.md)判定。
