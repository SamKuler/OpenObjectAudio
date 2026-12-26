# 首个稳定 profile：E-AC-3/JOC 原生渲染（候选）

本文定义第一个准备冻结的支持范围 `ooa-eac3-joc-1`，并按[路线图 M6](ROADMAP.md#9-m6c-abi-1-与首个稳定-profile) 的门槛逐项列出现有证据与缺口。范围取自已经验证的 JOC 路径；在缺口补齐、ABI 冻结之前，它是候选，接口仍是 0.x 开发预览。

范围、排除项的返回结果和受验证的平台先行冻结，规则见[兼容政策](#兼容政策)；稳定发布仍需补齐 [M6 核对表](#m6-核对表)中未满足的门槛。

该候选以 ABI 1.2 引入的 E-AC-3 宿主操作为基线。后续 ABI 1.3 加入 IAMF/OAR，ABI 1.4 加入 ADM/BW64；这两个格式各按自己的输入与渲染 profile 验收。[支持范围](SUPPORT.md)

## 范围

| 项目 | 纳入 | 边界 |
| --- | --- | --- |
| 载体 | AC-3/E-AC-3（ETSI TS 102 366）字节流或完整访问单元，48 kHz；宿主自行解复用 MOV/MP4、Matroska 或裸流 | 其他采样率的 JOC 移相路径；末尾不完整时按输入模式报告截断或损坏 |
| 节目 | 独立节目 ID 0…7，所选节目至多 8 个 dependent，合并后最多 16 个具名基础声道 | dependent 争用同一位置、双单声道主流带 dependent、多 dependent 组含双单声道、双单声道 dependent 缺少声道映射、converted-from-AC-3 |
| 重构 | JOC（ETSI TS 103 420）配置 0/1/2 的未移相路径，配置 3/4 的 48 kHz 具名相位模型，每组 1536 样本，至多 16 条重构行另加 1 条 LFE 旁路 | 缺少矩阵行、基础声道身份不符 |
| 对象属性与绑定 | OAMD v0 默认数据集，床、ISF 与动态对象槽位。JOC/OAMD 在所选节目的最后一个同步帧内唯一配对，位于同一容器且显式组号相同 | LFE2 与多 LFE 的来源绑定、未知必需属性与保留语义 |
| 渲染 | `OOA_OAMD_PROFILE` 缺省算法 `native_room_s420_s448_v2`（ID 1），目标为 2.0、5.1、5.1.2 顶侧、7.1、7.1.2 顶侧、5.1.4、7.1.4，以及无活动 ISF 槽位的 7.1.6、9.1.4、9.1.6 | 自定义阵列、活动 ISF 到这三个目标、下述超出默认算法范围的控制。显式算法 `ooa_room_v1`（ID 2）、`ooa_isf_reference_v1`（ID 3）、`ooa_isf_916_approx_v1`（ID 4）、`ooa_isf_overlap_v1`（ID 5）均在本 profile 之外 |
| 宿主协议 | C ABI 1.2：`access_unit_probe` 列出节目并定位访问单元；`OOA_COMPLETE_SCENE` 解码、配置确认、渲染；seek 为 reset 加预滚动；目标切换为在帧边界新建渲染器、先送入保留的帧；所需长度由解码器历史、OAMD 增益斜坡与沿用属性的恢复点决定；后续配置以新 epoch 确认并重启渲染器；`finish` 与 `renderer_drain` 排空 | 音频回调中调用（`OOA_CAP_REALTIME` 为 false）；基础声道回退须显式选择 `OOA_BASE_AUDIO` |

5.1.2 和 7.1.2 采用 `OOA_5_1_2_TOP_SIDE` 与 `OOA_7_1_2_TOP_SIDE`，顶侧左、右的方位角分别为 +90°、−90°，仰角均为 +30°。默认算法对动态点应用 trim，对床和 ISF 保留源增益及固定路由或标准矩阵，trim 数值不改变这些系数。活动槽位按目标配置和逐槽豁免选取控制，先检查 balance。warp 模式 1 只在 5.1、5.1.2、5.1.4 上生效，动态点按该变换定位，活动非 LFE 床和 ISF 在此组合下返回不支持。详见[原生渲染规则](rendering-oamd.md#呈现规则)。

| JOC 配置 | `signal_profile` | 延迟（样本） | 滤波尾部（样本） |
| --- | --- | ---: | ---: |
| 0、1、2 | `OOA_SIGNAL_UNSHIFTED` | 577 | 1152 |
| 3、4（48 kHz） | `OOA_SIGNAL_PHASE_48K_V1` | 1217 | 2432 |

每次配置确认前，宿主从 `decoder_pending_config` 读取 `signal_profile_known`、`signal_profile`、`delay_samples` 和 `tail_samples`。重构帧的起点已扣除延迟。`decoder_finish` 后继续调用 `decoder_receive` 到 `OOA_END`，尾部可能分成多帧，`filter_tail` 标识滤波输出。按 `codec_valid` 选取源样本，尾帧的有效区间可以为空。

## 排除项与诊断

下表适用于具备相应后端的 `OOA_COMPLETE_SCENE` 会话和默认算法 ID 1。每项以此前的检查通过为前提。输入有多个问题时，宿主收到第一个失败的状态和阶段。除表中注明的入口外，解码阶段的结果由 `decoder_receive` 返回，渲染阶段的结果由 `renderer_process` 返回。

1. 基础音频解码后，先检查载体配对和 JOC 时间，再按顺序解析 JOC 与 OAMD 语法。
2. 首包、基础格式变化、JOC 序列重启或中断、下混配置或行数改变、OAMD 槽位改变均触发配置边界。边界上先检查重构输入，再核对槽位、LFE 归属和行数。保留 ISF 格式会清空槽位，即使在正常包之后仍触发边界检查。
3. 随后检查默认数据集的元素和 OAMD 问题。连续包若保持同一组槽位，会直接走这一步。绑定时还要按媒体顺序解析沿用的属性，渲染器只接收已交付的帧。

表中“C 会话”指 [`ooa.c_api_metadata`](../tests/c_api_metadata_tests.cpp)，使用合成的 E-AC-3 访问单元，经 C 函数表创建解码器、送入数据、确认适用的配置并读取帧或诊断。自定义阵列在创建渲染器时验证。渲染阶段的测试使用解码器交付的帧。其余测试按文件列出，C++ 单元测试仅覆盖对应组件。

| 输入条件 | 返回 | 阶段 | 原因 | 证据 |
| --- | --- | --- | --- | --- |
| 节目 ID 超出 0…7 | `decoder_create` 返回 `OOA_UNSUPPORTED` | — | 创建失败，无会话 | C 会话（ID 8） |
| 所选节目缺席 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `presentation_not_found` | C 会话 |
| 两个以上 dependent 争用同一位置 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `conflicting_dependent_channels` | C 会话（两路争用左声道） |
| 双单声道主流带 dependent，或双单声道 dependent 缺少映射或属于多 dependent 组 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `dual_mono_with_dependent`、`dual_mono_with_multiple_dependents` 或 `dual_mono_dependent_without_channel_map` | C 会话（主流和 dependent 各两种组合） |
| 多 dependent 合并后超过 16 个位置 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `channel_union_exceeds_limit` | C 会话（第 17 个位置）、`eac3_decoder_tests.cpp`（16 个位置的基础 PCM） |
| 所选节目为 converted-from-AC-3 | `OOA_UNSUPPORTED` | `OOA_STAGE_BASE` | 后端 `converted_from_ac3` | C 会话 |
| converted-from-AC-3 后跟 dependent | `OOA_CORRUPT` | `OOA_STAGE_BASE` | 分组次序非法，后端 `invalid_access_unit` | C 会话 |
| 末尾缺少同步帧字节或不足六个音频块 | 字节流在 `decoder_finish` 后返回 `OOA_TRUNCATED`，完整访问单元模式返回 `OOA_CORRUPT` | 字节流为 `OOA_STAGE_FRAMING`，完整访问单元为 `OOA_STAGE_BASE` | 字节流为 `truncated_frame`、`truncated_header` 或 `invalid_block_count`，完整访问单元为后端 `invalid_access_unit` | C 会话（缺字节、缺音频块）、`decoder_session_tests.cpp` |
| 缺少 JOC/OAMD 配对 | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_CARRIER` | `detail` 为载体关联状态，例如 `OOA_CARRIER_MISSING_BOTH` | C 会话 |
| 已配对，时间组短于 1536 样本、JOC 有偏移或只覆盖部分样本 | `OOA_UNSUPPORTED` | `OOA_STAGE_CARRIER` | `OOA_CARRIER_SHORT_FRAME`、`OOA_CARRIER_SHIFTED_JOC` 或 `OOA_CARRIER_PARTIAL_JOC` | C 会话（每组 768 样本、偏移 1 样本、覆盖 64 样本） |
| OAMD 版本高于 v0 | `OOA_UNSUPPORTED` | `OOA_STAGE_OAMD` | `unsupported_version` | C 会话 |
| 配置 3/4 在 48 kHz 以外 | `OOA_UNSUPPORTED` | `OOA_STAGE_RECONSTRUCTION` | `unsupported_phase_shift` | C 会话（配置 3，44.1 kHz）、`joc_signal_decoder_tests.cpp` |
| 基础布局与 JOC 矩阵列不匹配，包括基础声道含 LFE2 | `OOA_UNSUPPORTED` | `OOA_STAGE_RECONSTRUCTION` | `incompatible_base_layout` | C 会话（dependent 映射 LFE2）、`decoder_session_tests.cpp` |
| 缺少重构矩阵行 | `OOA_UNSUPPORTED` | `OOA_STAGE_RECONSTRUCTION` | `missing_matrix` | C 会话、`joc_signal_decoder_tests.cpp` |
| 配置边界上槽位为空、非标准多标签次序待定或节目类别保留 | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_BINDING` | `unresolved_program`，包括保留 ISF 格式 | C 会话（首包、连续包改变槽位、序列重启） |
| 重构输入合格、槽位次序明确，OAMD 声明 LFE2 或多个 LFE | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_BINDING` | `unsupported_lfe_assignment` | C 会话、`joc_scene_binding_tests.cpp` |
| 非 LFE 槽位数与行数不符，或唯一 LFE 旁路与床不匹配 | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_BINDING` | `incompatible_rows`、`missing_lfe` 或 `unexpected_lfe` | C 会话（行数、缺少或多出一路 LFE） |
| 默认对象元素或 trim 元素的 reserved 字段非零 | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_BINDING` | `unresolved_program` | C 会话 |
| 默认数据集出现未知元素 | `OOA_UNSUPPORTED` | `OOA_STAGE_OAMD` | `OOA_ISSUE_UNKNOWN_ELEMENT` | C 会话 |
| 连续包槽位保持不变，改用非标准多标签次序或带保留类别 | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_OAMD` | `OOA_ISSUE_UNVERIFIED_NONSTANDARD_ORDER` 或 `OOA_ISSUE_RESERVED_PROGRAM_CATEGORY` | C 会话（连续 L/R） |
| `warp_mode` 为 2 或 3，其他必需字段有效 | `OOA_OK` | 帧元数据 | `frame_issue` 保留 `OOA_ISSUE_RESERVED_WARP` 和位偏移，`frame_control` 交付原码。保持原始 Y 坐标 | `c_api_metadata_tests.cpp`、`oamd_renderer_tests.cpp` |
| `global_trim_mode` 为 3 | `OOA_BINDING_UNRESOLVED` | `OOA_STAGE_OAMD` | `OOA_ISSUE_RESERVED_TRIM` | `c_api_metadata_tests.cpp` |
| 活动槽位选中有效的 listener 或 top/bottom balance | `OOA_UNSUPPORTED` | `OOA_STAGE_OAMD_RENDER` | `unsupported_balance`，先于 ISF 矩阵查询 | C 会话（9.1.6 配置 8） |
| 5.1.X 目标启用 warp，活动槽位为非 LFE 床或 ISF | `OOA_UNSUPPORTED` | `OOA_STAGE_OAMD_RENDER` | `unsupported_warp` | C 会话（5.1 ISF）、`oamd_renderer_tests.cpp` |
| 7.1.6、9.1.4、9.1.6 的活动 ISF 槽位通过控制检查 | `OOA_UNSUPPORTED` | `OOA_STAGE_OAMD_RENDER` | `missing_isf_matrix` | C 会话、`oamd_renderer_tests.cpp` |
| 自定义阵列本身合法，但与具名目标的身份或几何不匹配 | `renderer_create` 返回 `OOA_UNSUPPORTED` | — | 具名布局允许声道置换 | C 会话（R/L 顺序通过，单独改变角色或角度时拒绝） |
| 查询音频回调渲染能力 | `query_capability(OOA_CAP_REALTIME)` 返回 `OOA_OK`、`supported=0` | — | 仅工作线程处理 | `c_api_tests.c` |

`decoder_diagnostic` 和 `renderer_diagnostic` 的状态与阶段用于程序分支。读取可选字段前先核对 `written_size` 覆盖完整字段，再检查对应的 `*_known`。字节、比特、AU、样本位置分别由 `byte_known`、`bit_known`、`au_known`、`sample_known` 标识。后端提供诊断时 `backend_known` 标识 `backend_stage`、`backend_status` 与 `backend_detail`。渲染诊断中的元素、槽位、原生问题和属性来源各自使用 `element_known`、`slot_known`、`issue_known` 与 `origin_known`。例如缺少 ISF 矩阵时可定位槽位，`native_issue` 与 `property_origin` 均可缺省。

节目选择测试先交付节目 1 的首帧，再送入源字节位置超过 4 GiB 的第二个完整访问单元。节目缺席时诊断指向单元起点。声道争用和合并超限指向首次引发问题的 dependent。双单声道主流带一个 dependent 时定位到该 dependent，多 dependent 组则定位到双单声道同步帧。七组失败均核对 AU 序号 1、样本 1536 和后端原因。失败后再次送入数据返回 `OOA_INVALID_STATE`，消费 0 字节。

以新 epoch 重置并确认配置后，用两路单声道 dependent 分别传送 L、R，与一条显式映射到 L/R 的双单声道 dependent 对照。两种输入的 JOC/OAMD 均位于所选节目的最后一个同步帧。排空后两路重构信号各 1536 个有效样本逐一相同。仅交换两路单声道的映射时，两条重构信号随之互换。

`OOA_ISSUE_*` 和 `OOA_CARRIER_*` 是公开常量，须结合状态和阶段解释。表内其余原因名对应内部枚举，数值和消息仅供排查。会话跳过保留的 alternate 数据集，在按媒体顺序绑定时解析缺少前驱的属性。独立渲染器测试还能通过直接构造原生帧触发 `reserved_metadata`、`unsupported_element` 等结果，完整会话可能已经在解析或绑定时拒绝相同内容。

## 宿主操作与实际消费者

[`tests/player_host.c`](../tests/player_host.c) 是只用 `ooa/ooa.h` 的最小播放宿主，同时在构建树（`ooa.player_host`）与迁移后的安装目录（`ooa.installed_player`）中运行：

1. 打开：读入文件，逐个调用 `access_unit_probe` 建立访问单元索引（起始字节、每单元 1536 样本），首个单元给出节目列表。
2. 选节目、读取：`presentation_source_id` 选节目，字节流按任意分块送入，确认配置后渲染到 5.1.4；后续配置（JOC 序列重启）以新 epoch 确认，渲染器以新 epoch reset，保留帧作废。只导出各帧的 codec 有效样本。
3. seek：新 epoch 下 `decoder_reset` 与 `renderer_reset`，从目标单元前 p（0–4）个单元的起始字节送入，丢弃目标样本之前的输出。
4. 切换目标：在一帧的边界销毁原渲染器、为 9.1.6 新建渲染器，先送入保留的最近 w（0–4）帧并丢弃其输出，此后的帧交给新渲染器。
5. 排空：`decoder_finish`、读到 `OOA_END`，再 `renderer_drain` 到 `OOA_END`。

每项结果都与整段连续播放逐样本比较：比较前先要求双方在约定区间内每个样本恰好写入一次，区间外没有写入；丢头、丢尾、中间空洞、重复写入与区间外写入各有负对照。见[验证记录](VALIDATION.md#播放宿主)。这一消费者确定了 ABI 1.2 只需新增 `access_unit_probe`：没有它，宿主只能自行解析同步帧才能列出节目、找到 seek 位置（解码器的字节流输入必须从同步帧开始，不会自行重新同步）。

预滚动长度不需要新的查询接口。重启后的差异有三个来源（[规则](HOST_API.md#访问单元seek-与目标切换)）：解码信号，在两份素材上不到一个访问单元即与连续解码相同；渲染器的 OAMD 增益斜坡，每个在上一斜坡到达目标之前开始的更新保留 1 − k/(D + 1) 的差异，宿主从帧的更新视图即可算出；更新沿用的前驱属性，reset 后缺失，直到重新编码它们的更新（恢复点）出现，宿主从帧来源的 `OOA_ISSUE_MISSING_PREDECESSOR` 可以看出。访问单元边界本身不保证恢复。以下长度只适用于所测素材，它们每个单元都重新编码所用属性：没有斜坡的自写流预滚动 1 个单元、新渲染器不送入旧帧即逐样本相同；DEE 9.1.6 素材的 1536 样本斜坡首尾相接，每个更新只把差异乘以 1/1537，需要 3 个单元的预滚动或 3 个保留帧。

## M6 核对表

| 门槛 | 现有证据 | 状态 | 缺口 |
| --- | --- | --- | --- |
| 输入工具组合 | Dolby Encoding Engine 的 9.1.6 床（公开 `dee_joc_916.ec3`）与本地四份外部素材（Apple HLS 完整样本、ICL DEE 514／714／916、cfg4 512 样本）；自写 cfg0 双床场景 | 部分 | 只有 DEE 一种编码工具链的公开素材；其他编码器、广播与流媒体编码组合需要许可明确的素材 |
| 目标布局 | 2/6/8/10/12/14/16 路的身份、顺序与路由测试；DEE 9.1.6 床逐片段识别 | 满足 | — |
| 精确时间 | 持续流测试逐周期核对源时钟、PTS／DTS 与未移相路径。C 会话逐一验证配置 0…4 的配置报告、帧起点、尾长和实际有效区间，每个 1536 样本的访问单元排空后覆盖 1536 个有效样本。播放宿主核对 seek 后的位置 | 满足 | — |
| 状态转换 | 配置确认、EOF 与重复 `finish`、reset；两次 JOC 序列重启（三个配置，后两个以新 epoch 确认）；seek（0–4 单元预滚动）与目标切换（0–4 个保留帧，配置边界后只用新配置的帧）逐样本对照连续播放，差异与斜坡规则的预测相符；200 次 seek 与 reset 循环逐样本相同；沿用属性在 reset 后缺少前驱、重新编码后恢复（OAMD 解析测试） | 满足（自写与 DEE 素材） | 斜坡规则只在 DEE 一种编码链的素材上测量；其他编码器的更新间隔与斜坡长度，以及跨 seek 点沿用属性的素材（恢复点更远）需要相应素材 |
| 所有权 | 帧引用计数、reset 与会话销毁后仍可读的帧（持续流测试）；ASan/UBSan | 满足 | — |
| 旧宿主 | [构建树](../cmake/OOAHost.cmake)与[安装目录](../tests/installed/CMakeLists.txt)都运行以 ABI 1.1 至 1.8 头文件编译的 C 宿主。1.5 与 1.6 的双向换库见 [ABI 验收](ABI_ACCEPTANCE.md)。另有 1.0 结构前缀测试。ABI 1.4 发布时的全部 C 宿主（含 ADM、IAMF 宿主与示例）冻结保存，每次安装以所建配置的能力运行。Linux 上另把它们链接到从发布提交构建的 ABI 1.4 库，再换成当前库运行已编译的二进制，见 [ABI 1.4 宿主](../tests/abi/1.4/clients/README.md)与[验证记录](VALIDATION.md#abi-14-宿主与最小依赖组合)。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci) | 满足 | — |
| 长流内存 | ABI 1.4 联合 CI 的 Linux、macOS、Windows Release 任务各完成 8,192 AU × 4 周期、两次 reset 与 30 个进程内存检查点，运行内场景与 PCM 摘要一致。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)。[1.89 长测](VALIDATION.md#六种布局的连续播放与重置)在 macOS arm64 对照完整 AU、分块字节流和六种布局。[1.92 长测](VALIDATION.md#十种布局的播放与取消)扩展至十种布局、半帧取消与配置接受后排空前重置。[随机操作长测](../tests/STREAM_LIFETIME.md#反复预卷取消切换与重置)在 macOS arm64 以两个种子各跑 8,192 段，混合 0–4 AU 预卷、JOC 重启、取消、布局切换和排空。全部重启和排空尾部逐样本等于独立会话参考。初版测试在 Linux x64 逐块计数堆用量，254 个空闲点无增长，堆峰值比空闲点高约 1.2 MB | 部分 | 自写双床以外的输入。预分配宿主缓冲后的 Linux 和 Windows 长测待 CI 记录 |
| 独立数值对照 | 五份真实素材的跨平台输出一致；DEE 床的声道身份由编码器输入次序独立给出 | 部分 | 与商业参考渲染（如 Dolby Reference Player）在同一信号上的逐声道对照及误差预算 |
| 错误诊断 | C 接口验证合成输入的状态、阶段和故障位置，见[排除项与诊断](#排除项与诊断)。访问单元、EMDF、OAMD 与 JOC 四个解析入口在 Linux x64 上以 libFuzzer 与 ASan/UBSan 各运行 300 秒，无失败。各平台 CTest 重放种子与保存的回归输入，见[解析 fuzz](VALIDATION.md#解析-fuzz) | 满足 | fuzz 为手动触发的限时运行。组合错误的诊断顺序仍需更多编码链的语料 |
| 可复现安装包 | `tools/build_sdk.py` 从固定材料在 Linux、macOS 与 Windows 的完整 SDK 工作流中构建、测试并验证迁移后的安装消费，重跑时复用全部依赖；`package` 把发布的 SDK 打成带源码提交、ABI、依赖许可与逐文件摘要的归档，两次打包字节相同，`verify-package` 在新目录中消费通过。见[联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci) 与[SDK 候选包](VALIDATION.md#sdk-候选包) | 满足 | 包未发布；第三方组件与 ETSI 表的再分发条款尚未核对；Release 工作流要求[构建路径检查](SDK_BUILD.md#构建路径)通过 |
| 支持平台清单 | Linux x64、macOS arm64 与 Windows x64 的完整 SDK 工作流，Linux 另有 ASan/UBSan；清单与各平台的编译器见[支持平台](#支持平台) | 满足 | Linux arm64 只在默认核心中持续验证 |
| 稳定 C ABI | ABI 1.106 处于开发预览。旧宿主、输入边界、生命周期等 11 项已[逐项核对](ABI_ACCEPTANCE.md) | 未满足 | 流与渲染组合的语义查询定型、其他后端异常映射、同一候选版本的跨平台换库和实际宿主验证、正式冻结与稳定承诺 |

## 支持平台

本 profile 的平台清单只列出每次改动都运行完整 SDK 与安装消费的平台。所列编译器取自 GitHub 托管运行器 2026-12 的版本，运行器镜像更新后以工作流日志为准。

| 平台 | 编译器与生成器 | 持续验证 | 记录 |
| --- | --- | --- | --- |
| Linux x64（Ubuntu 24.04） | GCC 13.3；Unix Makefiles 与 Ninja Multi-Config | 完整 SDK Release 两种生成器、ASan/UBSan；仅读取与仅 ADM 读取配置；候选包的新目录消费 | [联合 CI](VALIDATION.md#abi-14-admiamfoar-联合-ci)、[最小依赖组合](VALIDATION.md#abi-14-宿主与最小依赖组合)、[SDK 候选包](VALIDATION.md#sdk-候选包) |
| macOS arm64（macOS 26） | Apple clang 21 | 完整 SDK Release；候选包的新目录消费 | 同上 |
| Windows x64 | MSVC 19.52；Visual Studio 生成器 | 完整 SDK Release；候选包的新目录消费 | 同上 |

以下不在清单中：Linux arm64 只在默认核心中持续验证（完整 SDK 有 2026-11 的单次记录），MSVC 默认 Debug 的调试迭代器（`_ITERATOR_DEBUG_LEVEL=2`，见[历史验证](VALIDATION.md#windows-默认核心)），32 位目标，以及其他操作系统与编译器。Python 封装另在默认核心中以 Python 3.9 验证。

ABI 1.6 的 JOC 双耳输出和扬声器计划处于开发预览，各自具有独立能力位。首个候选 profile 继续按上述默认扬声器算法与宿主范围验收。

## 兼容政策

在 ABI 冻结之前，`ooa-eac3-joc-1` 先冻结下列内容。改变其中任何一项需要新的 profile 名称，旧名称的行为保持不变：

1. **范围**：[范围](#范围)表中纳入的载体、节目、重构、对象属性、绑定、渲染与宿主协议。范围扩大另立 profile，不在原名称下增加。
2. **排除项的结果**：在[排除项与诊断](#排除项与诊断)列明的前置条件、配置边界和检查顺序下，冻结每项的状态及适用阶段。将排除项改为支持时，以新 profile 名称发布。
3. **默认算法**：`native_room_s420_s448_v2`（ID 1）的渲染规则与目标布局。改变输出数值的修正使用新的算法 ID，ID 1 继续按原规则执行。ID 2、ID 3 与 ID 4 不受本 profile 约束。
4. **平台**：[支持平台](#支持平台)中的平台在本 profile 下不移除。

C 接口按[版本规则](API_DESIGN.md#1-分发和版本)演进。minor 版本只追加函数和可选字段，保留既有结构前缀与缺省行为。构建测试运行以 ABI 1.1 至 1.8 头文件编译的宿主，Linux 另将按 ABI 1.4 发布提交构建、链接的 C 宿主二进制换用当前库运行，见[旧宿主](#m6-核对表)。ABI 1 冻结之后，这一检查扩展到冻结版本的宿主。`OOA_CAP_REALTIME` 的发布与本 profile 分开，见[路线图 M6](ROADMAP.md#9-m6c-abi-1-与首个稳定-profile)。

## 仍需的证据

- **LFE2 与多 LFE 的绑定**：需要真实的第二路 LFE 编码素材、各路可辨识的信号与独立逐声道参考，以确认信号来源及 OAMD 床槽位。现有合成输入验证了基础布局和对象槽位两处拒绝路径，来源映射仍待验证。
- **受控 ISF 的商业参考**：`ooa_isf_reference_v1` 以固定 5.1.4 参考矩阵近似 ISF 的角向控制。纳入稳定范围需要同一 ISF 信号在受控 trim、warp、balance 下的商业参考多声道输出，用来确定连续编码系数与控制施加位置并给出误差预算。
- **更多编码工具组合**：许可明确、非 DEE 编码链产生的 JOC 素材，覆盖不同对象数与 JOC 配置。
- **长流资源边界**。持续流和反复取消已在固定采样点检查活跃分配，见[资源验证](../tests/STREAM_LIFETIME.md)。macOS arm64 已记录[进程驻留集峰值](VALIDATION.md#持续播放与取消的进程峰值)。频繁切换与采样间的堆峰值已在 Linux 上以自写素材测量，见[随机操作长测](../tests/STREAM_LIFETIME.md#反复预卷取消切换与重置)。其他编码组合的素材仍需测量。
- **稳定 C ABI**：正式冻结的 ABI 版本，以及包的发布、第三方组件与 ETSI 表的再分发条款核对。
- **实时资格**（不属于稳定发布门槛）：OAMD 原生渲染器已拆分为工作线程准备与回调执行，执行零分配并与 `process` 逐位相同；声明 `OOA_CAP_REALTIME` 前需要在目标机器上以 Release 构建测量最坏耗时、分位数据与超时次数，见[准备与执行测试](../tests/REALTIME.md)。
