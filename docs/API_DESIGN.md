# libooa C API 与数据契约

文档版本：0.3 设计基线 · ABI 状态：0.3.0 开发预览，稳定契约待冻结

本文为公开接口的完整设计基线。当前实现和调用约定见 [HOST_API.md](HOST_API.md) 与 `include/ooa/ooa.h`；能力范围以实际构建及输入准入结果为准。函数表、字段和数值常量在第一版实现与宿主验证完成后冻结；当前 `include/ooa/*.hpp` 是内部 C++ 原型。总体职责见 [ARCHITECTURE.md](ARCHITECTURE.md)，验证条件见 [VALIDATION.md](VALIDATION.md)。

## 1. 分发和版本

开发预览提供 `libooa`、C 头文件 `ooa/ooa.h`、版本/能力清单和 `ooa` CLI。公开头文件兼容 C11，C++ 调用通过 `extern "C"`。公开接口使用固定宽度整数、浮点数、指针和 opaque handle；STL、C++ 异常、平台音频类型与后端结构留在库内。

唯一的 bootstrap 导出符号为 `ooa_get_api`，返回对应主版本的函数表。函数表大小与 ABI major/minor 分开协商。静态库使用同一入口；安装目标的 platform ABI 规定指针宽度和调用约定，跨进程传输另行序列化。

- **major**：已发布字段、函数、所有权、状态或语义发生不兼容变化时增加。
- **minor**：追加函数和可选字段，保留既有结构前缀和默认行为。
- **库版本**：实现和发行版本；与 ABI 版本分别查询。
- **格式能力**：codec/profile、输出语义、资源上限和 renderer 属性，使用独立能力查询。

所有可扩展结构以 `struct_size` 开头，调用者清零后设置实际分配容量。库读取可见前缀，省略字段使用该 ABI 的定义默认值；必要字段缺失返回版本/参数错误。已识别字段中的未知必需 flag 返回 unsupported。

可扩展输出结构的公共头为 `struct_size`、`written_size`、`required_size`：调用者的 `struct_size` 始终保持实际容量；库在 `written_size` 返回完整写入的前缀长度，在 `required_size` 返回库所知的完整结构长度。兼容的旧前缀可以成功返回，新增字段通过写入长度判断可用性。字符串/可变数据另有容量和所需长度，空间不足返回 BUFFER_TOO_SMALL。连续查询同一个旧尺寸对象保持安全。

可扩展结构数组使用“数据指针、元素数、字节 stride”。库按调用者 stride 定位每项，再按该项 struct_size 读取前缀；每项长度须落在该 stride 内。SignalId、sample 和数值坐标等固定值类型数组按固定元素尺寸读取。逐项 getter 返回的借用视图同样明确数量和步长。这些是 ABI 定型规则，具体描述字段随首个消费者实现收敛。

常量采用固定宽度整数字段和命名常量；C enum 只作为常量声明形式。结构使用平台自然对齐，头文件公开尺寸检查；`#pragma pack` 与编译器私有类型保持在边界之外。新版本保留旧函数表入口，使用真实旧版消费者测试二进制兼容。

## 2. 最小接口草案

下列声明表达入口及所有权。描述结构在后续各节定义字段语义；生产头文件须补全这些结构并固定值。下面省略了附加的原生来源、控制和增益视图，完整可链接声明见安装头文件。

```c
#include <stdint.h>

typedef int32_t ooa_status;
typedef struct ooa_decoder ooa_decoder;
typedef struct ooa_frame ooa_frame;
typedef struct ooa_renderer ooa_renderer;

typedef struct ooa_decoder_config ooa_decoder_config;
typedef struct ooa_input ooa_input;
typedef struct ooa_frame_info ooa_frame_info;
typedef struct ooa_stream_config ooa_stream_config;
typedef struct ooa_frame_desc ooa_frame_desc;
typedef struct ooa_signal_view ooa_signal_view;
typedef struct ooa_element_view ooa_element_view;
typedef struct ooa_update_view ooa_update_view;
typedef struct ooa_blob_view ooa_blob_view;
typedef struct ooa_render_config ooa_render_config;
typedef struct ooa_audio_buffer ooa_audio_buffer;
typedef struct ooa_render_result ooa_render_result;
typedef struct ooa_capability_query ooa_capability_query;
typedef struct ooa_capability_info ooa_capability_info;
typedef struct ooa_diagnostic ooa_diagnostic;

typedef struct ooa_rational {
    int64_t num;
    int64_t den;
} ooa_rational;

typedef struct ooa_time {
    int64_t ticks;
    ooa_rational time_base;
    uint32_t valid;
    uint32_t reserved;
} ooa_time;

typedef struct ooa_api_v1 {
    uint32_t struct_size;
    uint32_t written_size;
    uint32_t required_size;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint32_t reserved;

    ooa_status (*query_capability)(const ooa_capability_query *,
                                   ooa_capability_info *);
    ooa_status (*decoder_create)(const ooa_decoder_config *, ooa_decoder **);
    void       (*decoder_destroy)(ooa_decoder *);
    ooa_status (*decoder_push)(ooa_decoder *, const ooa_input *,
                               uint64_t *consumed_bytes);
    ooa_status (*decoder_receive)(ooa_decoder *, ooa_frame **);
    ooa_status (*decoder_finish)(ooa_decoder *);
    ooa_status (*decoder_reset)(ooa_decoder *, uint64_t new_epoch);
    ooa_status (*decoder_pending_config)(const ooa_decoder *, ooa_stream_config *);
    ooa_status (*decoder_accept_config)(ooa_decoder *, uint64_t config_id,
                                        uint64_t new_epoch);
    ooa_status (*decoder_diagnostic)(const ooa_decoder *, ooa_diagnostic *);

    ooa_status (*frame_create)(const ooa_frame_desc *, ooa_frame **);
    void       (*frame_retain)(const ooa_frame *);
    void       (*frame_release)(const ooa_frame *);
    ooa_status (*frame_info)(const ooa_frame *, ooa_frame_info *);
    ooa_status (*frame_signal)(const ooa_frame *, uint32_t, ooa_signal_view *);
    ooa_status (*frame_element)(const ooa_frame *, uint32_t, ooa_element_view *);
    ooa_status (*frame_update)(const ooa_frame *, uint32_t, ooa_update_view *);
    ooa_status (*frame_blob)(const ooa_frame *, uint32_t, ooa_blob_view *);

    ooa_status (*renderer_create)(const ooa_render_config *, ooa_renderer **);
    void       (*renderer_destroy)(ooa_renderer *);
    ooa_status (*renderer_process)(ooa_renderer *, const ooa_frame *,
                                   const ooa_audio_buffer *, ooa_render_result *);
    ooa_status (*renderer_drain)(ooa_renderer *, ooa_render_result *);
    ooa_status (*renderer_reset)(ooa_renderer *, uint64_t new_epoch);
    ooa_status (*renderer_diagnostic)(const ooa_renderer *, ooa_diagnostic *);
} ooa_api_v1;

/* out_table 指向调用者清零的表；失败时表内函数指针全部为空。 */
ooa_status ooa_get_api(uint32_t required_major, uint32_t minimum_minor,
                       uint32_t table_size, void *out_table);
```

bootstrap 检查主版本、最低次版本和表容量，返回实际 major/minor；table_size 是容量真源，返回的 struct_size 保持该值。兼容的旧表前缀可以成功返回。新增函数须同时满足其整个字段落在 table_size 与 written_size 内、指针非空、能力支持。首个 ABI 冻结前，为 Windows 导出和调用约定提供统一宏，并在 macOS、Linux、Windows 的目标架构上验证布局与调用。

`frame_create` 接收合成信号和宿主已有的 PCM，在工作线程验证并深拷贝描述和 PCM。ABI 1.4 的 ADM 读取器直接交付 `ooa_frame` 与独立持有的绑定元数据；ABI 1.5 起 `frame_create` 也能描述其中的 ADM DirectSpeakers 元素与分数运动端点，宿主可由读取器帧的视图重建同一场景。两种帧均可送入通用场景 renderer。[ADM/BW64 宿主接口](HOST_API.md#admbw64-的-c-接口)

`ooa_rational` 与 `ooa_time` 是尺寸固定的值类型，新增语义通过外层可扩展结构或新值类型表达。所有句柄、帧与借用视图归属创建它们的库实例/API 表；配对操作使用同一实例，卸载动态库前释放其全部对象。

create/receive 的输出 handle 指针必须有效，调用一开始将 `*out` 清空，只有 OK 才交付非空句柄。`destroy(NULL)`、`frame_retain(NULL)`、`frame_release(NULL)` 是空操作；其他空句柄作为参数错误处理。所有入口截获 C++ 异常；void 释放入口保持不抛异常。

## 3. 状态、诊断与能力

### 3.1 操作状态

| 名称 | 约定 |
| --- | --- |
| `OOA_OK` | 操作成功；具体接受/输出数量由对应结果给出 |
| `OOA_NEED_INPUT` | receive 当前无帧，decoder 需要后续输入 |
| `OOA_NEED_OUTPUT` | 输入队列受输出 backpressure 限制；本次输入消费为零 |
| `OOA_END` | 已到达读取终点，或 finish 后输出已排空 |
| `OOA_CONFIG_CHANGED` | receive到达配置边界；通过pending_config读取类型化配置并确认config_id |
| `OOA_BUFFER_TOO_SMALL` | 输出空间不足；返回需求，保持当前待处理数据和状态 |
| `OOA_INVALID_ARGUMENT` | 调用方的字段、容量或句柄契约错误 |
| `OOA_INVALID_STATE` | 当前生命周期不接受此操作 |
| `OOA_UNSUPPORTED` | 有效的格式、语义、策略或能力尚无实现 |
| `OOA_BINDING_UNRESOLVED` | 音频与场景语义的对应关系尚未建立 |
| `OOA_CORRUPT` | 完整的已定界输入违反语法或校验规则 |
| `OOA_TRUNCATED` | finish后receive确认输入残缺，所需数据已无法补齐 |
| `OOA_LIMIT_EXCEEDED` | 超过事先协商的实际资源上限 |
| `OOA_DEPENDENCY_ERROR` | 已配置后端无法完成操作 |
| `OOA_ABI_MISMATCH` | ABI 主/次版本或必需结构前缀不匹配 |
| `OOA_OUT_OF_MEMORY` | 工作线程分配失败 |
| `OOA_NOT_FOUND` | 输入中缺少显式选定的 programme 或 presentation |
| `OOA_IO_ERROR` | 读取可定位的输入源失败，包括回调短读 |

数值在头文件冻结时分配。正常流控制与错误使用不同数值区间。调用方按常量处理，通用错误文本只用于展示。

诊断结构包含 `struct_size`、稳定类别、阶段、feature ID、epoch、字节/bit/AU/sample 位置及其有效标志、后端错误域/码、消息长度与调用者消息缓冲。后端错误码作为附加信息保留。一次查询先取容量再复制文本；下一次可变调用可替换 session 的最新诊断，宿主及时复制需要保留的报告。

### 3.2 能力分三层查询

1. **构建能力**：所含格式适配器、后端版本、编译配置、可用策略、库/ABI 版本和许可证清单标识。
2. **流能力**：已识别 codec/version/profile、采样率、presentation、工具集、实际要求、每阶段状态与缺口。
3. **渲染组合能力**：输入元素/属性集合、输出实际布局、增益策略和执行模式共同准入。

`query_capability` 查询构建。节目和流参数由解码器报告，工作线程可借用已解码的不可变帧，调用 [`query_frame_render`](HOST_API.md#单帧渲染能力) 试算目标布局和算法。查询区分支持、拒绝、信息不足，并保留实际失败阶段及元素或槽位。

静态查询的 supported 表示该配置受实现接受；该文件的完整处理结果还需运行时阶段报告。每帧携带实际发生的 loss/concealment、未解释关键属性和绑定状态，宿主可据此维持严格要求。

## 4. Decoder 配置与输入

`ooa_decoder_config` 的最小字段：结构长度、codec/profile 或自动识别意图、输入模式、decode intent、presentation selector、语法/兼容策略、增益策略、资源限制和初始 epoch。默认采用严格语法；兼容规则使用命名策略和版本。默认的实际资源上限作为能力结果返回，输入可提出更小的上限。

presentation selector 在创建时指定 `default` 或 `source_id`。首个 E-AC-3 适配器以原生 independent substream ID 表达 source_id，default 选择 Programme 1（ID 0）；当前选择范围为 ID 0…7，输出包含该节目及按 ID 0…7 排列的至多八个 dependent，基础呈现的最终具名位置上限为 16。默认选择依据 [ETSI TS 102 366 E.2.8.3–E.2.8.4](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)。

适配器能力声明可选择的范围。超出选择范围时返回 UNSUPPORTED；已完成节目目录或完整 AU 分组确认所选节目不存在时，以同一状态及 `presentation_not_found` 原因拒绝。目录仍需数据时返回 NEED_INPUT，EOF 时作最终判定。公共 PresentationId 为原生选择值加一，两者同时出现在 pending 配置与帧描述中。切换选择在首版通过重建 decoder、新 epoch 和必要 preroll 完成。

输入模式在创建时固定：

| 模式 | 输入边界 | 接受规则 |
| --- | --- | --- |
| `access_unit` | 由宿主或容器适配器界定完整 AU；配置中固定具体载体含义 | 接受为零或全部；一次接受可产生零个或多个输出帧 |
| `byte_stream` | 由库内对应载体 framer 处理任意分块 | 接受连续前缀，准确返回 `consumed_bytes` |

AU 包装规则属于具体格式。例如 ISO BMFF E-AC-3 sample 的分组约束只在对应入口生效。通用 API 采用实际 AU 的 sample 数。

`ooa_input` 包含结构长度、只读 bytes 指针/长度、epoch、PTS/DTS、来源 byte offset 及有效标志。有效 time base 的 num/den 均为正整数，按最大公约数约分；ticks 可为负。整数缩放或区间求和溢出返回明确错误。byte stream 的 PTS/DTS 可锚定每个主时间组的同步字起点，同一 AU 内可携带多个独立时标。后续输出按实际采样率和样本差从最近的 PTS 外推。同步帧内部的续片沿用既有锚点。容器适配层将包的时间戳交给包内首个主时间组。

`decoder_push` 返回前库已经消费或拥有被接受的字节。调用者随后可复用输入缓冲。`OOA_OK` 表示至少接受一个字节；空输入通过参数规则处理，EOF 使用独立 finish。`OOA_NEED_OUTPUT` 总是消费零字节，调用者先 receive 再重试同一前缀。

语法或后端错误时仍返回准确消费量和失败偏移；session 进入 Error 状态，需要 reset 或销毁。调用方依照报告定位恢复点。错误前已经返回的帧仍有效；待输出数据的恢复通过新 epoch 明确重新开始。

### 4.1 Pending 配置与确认

首次配置识别和后续同格式配置变化均通过 `decoder_receive` 的 CONFIG_CHANGED 交付，此时 `*frame` 为空。decoder 先移交边界前所有输出，再报告配置事件；push 只报告字节接受结果。边界后的已接受字节继续由 decoder 持有。

`decoder_pending_config` 在 ConfigPending 中填充类型化的 `ooa_stream_config`，最小内容包括：

- 此 decoder 实例内唯一的 `config_id`，边界的 byte/AU/sample/媒体时间及有效标志；
- 实际 sample rate、所选 PresentationId 与原生 selector；
- 所选呈现的输入元素/信号形态、基础 channel layout、必要语义 profile 和属性集合；
- renderer 准备所需的 block、signal、element、update 容量上界及已知标志；
- 源 reference context、已知 codec 延迟/preroll 和缺失信息状态。

对于base_audio/complete_scene，首次配置需确定所选解码路径的采样率、准入profile与资源上界；这些信息支持宿主按实际用途准备renderer。inspect可以报告部分配置及unknown字段，并直接确认以继续检查，无需创建renderer。仍需输入的字段按decode intent判断是否可以继续；必需字段在EOF或资源界限内无法确定时返回具体失败。这里的输入布局描述源信号，目标SpeakerLayout由宿主选择；配置描述当前已解析配置与准入范围，后续新增必要配置通过新的边界报告。

查询输出的数组/上下文 view 借用 pending 配置，在成功accept、任一reset、destroy或session进入Error前有效；重复查询、receive 的重复 CONFIG_CHANGED 和 finish 保持这些 view 有效。宿主创建 renderer 时复制需要的数据，随后调用 `decoder_accept_config(decoder, config_id, new_epoch)`。匹配当前 config_id 才能确认；过期/错误 ID 返回 INVALID_ARGUMENT，保持 pending 状态。确认关联的 epoch 按第 8 节的唯一性规则使用。

初次确认使用创建时预留的epoch，reset后的首次确认使用该reset预留的epoch；连续流内后续配置边界使用新的epoch。成功确认重建对应解码/重构/绑定状态，保留的边界后输入生成新epoch输出；宿主重试尚未消费的后缀时同步更新epoch，并按已消费前缀推进来源offset与时间锚点。跨 codec 切换由宿主创建新 session。普通 reset 丢弃 pending 输入和配置，保留选择/策略，再从新位置重新识别配置。

### 4.2 输入关闭与状态推进

`input_closed` 表示宿主已成功 finish，是与 ConfigPending 独立的持久事实。accept_config 保留它；reset 将其清零。finish 只记录 EOF，剩余语法、配置与解码工作由 receive 推进。

| 当前条件 | push | receive | finish | accept_config |
| --- | --- | --- | --- | --- |
| 接受输入，input_closed=0 | 接受数据；队列满则 NEED_OUTPUT/0 字节 | 帧、CONFIG_CHANGED 或 NEED_INPUT | 设置 input_closed=1，OK | INVALID_STATE |
| 排空，input_closed=1 | INVALID_STATE/0 字节 | 帧、CONFIG_CHANGED、END 或具体错误 | 幂等 OK | INVALID_STATE |
| ConfigPending，input_closed=0 | NEED_OUTPUT/0 字节 | 重复 CONFIG_CHANGED | 设置 input_closed=1，OK，保留 pending | 匹配 ID 后继续接受输入 |
| ConfigPending，input_closed=1 | INVALID_STATE/0 字节 | 重复 CONFIG_CHANGED | 幂等 OK | 匹配 ID 后继续排空，保持 EOF |
| Ended | INVALID_STATE/0 字节 | END | 幂等 OK | INVALID_STATE |
| Error | INVALID_STATE/0 字节 | INVALID_STATE | INVALID_STATE | INVALID_STATE |

receive 只有 OK 时返回 frame。EOF 后，receive 在处理已接受的数据时可以依次报告多次 CONFIG_CHANGED；每次确认后继续排空，最终 END 或确定错误，期间保持 EOF。输出空间由内部有界队列与帧所有权控制。数据中合法的最大 AU 即使产生多帧，也可以随 receive 渐进处理。

同步 decoder 的 backpressure 协议保证每条允许的调用序列都有可执行的下一步；NEED_OUTPUT 后 receive 可交付帧或配置事件。reset 和 destroy 适用于全部已创建状态。reset 的配置恢复成功后返回接受输入状态，失败时保持 Error。

## 5. 不可变 SceneFrame

### 5.1 帧信息与所有权

`ooa_frame_info` 至少包含：

- epoch、presentation ID、连续 frame sequence；
- sample rate、`start_sample`、`sample_count`、sample-zero的rational媒体时间及其已知标志；inspect的纯metadata帧可有0路信号和未知sample clock；
- `codec_valid_offset/codec_valid_count`、codec 有效区间的已知程度与来源、内容长度状态、priming/padding/tail 标记；
- signal、element、update、blob 数量；
- carrier/base/reconstruction/binding 的状态，以及降级/损失诊断数量；
- codec/JOC 信号延迟与 availability lookahead 的已知状态和 sample 数。

PCM 首期为 float32 planar。一个 plane 是本帧内的存储视图，包含 SignalId、sample count、只读 float 指针和 stride；当前 stride 为一个 float。所有 PCM 与事件统一使用帧的 sample clock。浮点 PCM 保留有限的超单位幅度和处理余量；限幅是显式处理策略。输出 NaN/Inf 的检测位于实际产生它的数值边界，异常结果归类为数值/依赖失败。

`frame_retain/release` 管理库内所有权；最后一次 release 释放所有视图。decoder reset/destroy 保持已移交帧有效。只读 getter 可跨线程调用，调用期间宿主须持有引用。retain/release 可并发，首期在工作线程执行，最后一次释放同样交给工作线程。

宿主需要自己的队列时，可在工作线程复制所需 PCM 与描述。初始 decoder 接口通过拥有型 frame 简化 metadata 与 PCM 的共同生命周期；renderer 输出直接写入调用者缓冲。

### 5.2 有效区间与容器裁剪

第一版核心输入接收码流与时间，容器 trim/edit list 由宿主或 CLI 持有。`codec_valid_offset/count` 只描述库从 codec 证据确定的区间，附 source/known 标志；raw elementary stream 的真实内容终点未知时保持 `content_extent=unknown`。起点与终点各自携带known标志；未知边界作为未约束边界，与实际可取得的decoded extent一起参与宿主求交。解码样本数、PTS和文件结束只给出解码范围。

decoder 保留算法需要的 priming/preroll/padding PCM；renderer 消费维持其 DSP 历史所需的全部 slice，并返回输出时间到源 sample 的映射及映射后的 codec 有效区间。宿主在渲染之后将该区间与容器给出的内容区间、seek 目标区间求交，最终只消费交集。复杂 edit list 可得到多个交集片段，由宿主排序和调度。容器与 codec 描述相同裁剪来源时按同一源 sample 边界合并，最终消费阶段只应用一次。

因此，相同压缩输入与 PTS 产生相同核心 PCM；两个容器视图分别声明 48,000 和 49,152 个有效 sample 时，宿主导出长度分别遵从各自区间。原始长度未知的 CLI 导出保留可取得的 decoded extent，并在报告中标明 unknown。基础后端若自动丢弃样本，适配器须关闭该行为以提供所需历史，或证明其已处理区间及剩余历史满足所选 profile。

### 5.3 元素视图

`ooa_element_view` 的公共前缀包含 ElementId、kind、active 状态、所引用 SignalId 数组和绑定证据标识。kind-specific 数据通过带类型和长度的只读视图提供：

| kind | 必需描述 |
| --- | --- |
| direct speakers | 每路 speaker role/ID、原生 label、布局或位置、LFE 与路由属性 |
| object | ElementId 即 ObjectId；信号组、坐标类型、起点属性、原生语义 profile |
| HOA | order、ordering、normalization、各系数身份与坐标约定 |

ID 使用 epoch 内的 64 位非零值，0 表示无引用。数组下标是枚举位置。源 ID 字符串或更复杂的格式标识通过原生描述保留，并由适配器维护其到公共 ID 的映射。

ObjectId 与 PCM plane 序号可取不同数值。信号复用通过明确的 presentation/mix 规则表达；纯复制同一 PCM 以填充对象数量不构成绑定。

### 5.4 帧内更新

`ooa_update_view` 包含 ElementId、属性类型、有效区间/时间点、原始时间、插值语义、目标值和可选原生字段引用。事件按生效 sample、来源顺序稳定排列；同一时刻同一属性的组合规则由适配器解析后明确提供。

帧起点快照含所有当前有效属性。更新区间末端归下一帧；跨帧 ramp 保留原始端点和曲线。常见属性使用稳定有类型字段；格式专有扩展以命名空间 blob 保留并标记解释状态。

第一版合成 scene 语义支持物理位置线性插值和线性幅度增益。ADM gain-ramp、OAMD 原生时序等分别标识，实现各自语义后提升对应能力。renderer 根据语义 profile 准入，避免把同名坐标或插值参数自动视为等价。

### 5.5 原生字段与部分帧

`ooa_blob_view` 包含命名空间、原生版本、payload ID、作用域、来源AU/stream位置、精确source bit offset/bit length、适用sample区间、只读归一payload和是否影响必需语义。归一payload将首个有效bit放在首字节MSB，保留有效bit数，末字节未使用低bit置零；源bit范围可独立重提取比对。其有效期与frame相同。字节未对齐的EMDF采用该定位与表示。正常大端载体的范围直接指向原始syncframe；若适配器支持word-swapped输入，另记录byte order与原始16bit字交换映射，范围定义在声明的规范化载体视图中并保留原始byte offset。该输入形式按实际适配能力准入。

inspect/base_audio 意图可返回带部分语义的帧。complete_scene 意图仅在选定 profile 的必需字段、信号和绑定完整时返回场景帧；失败诊断可通过 session 查询。原生未知 optional 字段可以保留，未知 essential 字段触发完整性失败。缓存上限不足导致无法保留时，损失状态明确可见。

## 6. 增益记录

每个输出信号和 presentation 提供增益处理记录。字段包括增益类型、来源、作用域、时间、单位、策略、applied/pending/unsupported/unknown、处理阶段和后端参数摘要。

codec reconstruction gain、dialnorm、DRC、object gain、mix gain 与 host volume 各自拥有来源。公共幅度增益以线性值表达，原始 dB/code 值另行保留。JOC完整场景的非LFE信号来自对象重构，LFE按已确认bypass绑定；基础downmix保留为重构输入或显式基础呈现。renderer依据绑定的signal贡献计算输出。renderer 根据记录仅应用自己拥有的 pending 项；重复应用或未知基准在 strict 模式下报错。

reference 策略保留动态范围并执行必要的编码重构；playback 策略选择已支持的标准处理。初始选项及后端实验结果见 [DECODER_INTEGRATION.md](DECODER_INTEGRATION.md)。API 的默认行为以命名策略定义，后端默认选项在适配器初始化与 reset 中均显式覆盖。

## 7. Renderer 接口

ABI 1.1 通过配置和能力查询的尾部字段选择原生算法，并在结果中返回实际身份。1.0 的旧前缀继续采用原默认算法。精确字段、ID 和调用约束见 [宿主接口](HOST_API.md#原生-profile-选择)。

### 7.1 配置与输出

`ooa_render_config` 包含 sample rate、按 PCM 顺序排列的 SpeakerLayout、按所需语义提供的目标 room/screen context、renderer/profile、严格或显式损失策略、最大 block/element/update 容量、gain policy 与初始 epoch。创建时验证 renderer 对布局、上下文和语义的实际支持；配置在创建时深拷贝。

Speaker 描述包含稳定 role/实例 ID、nominal 与 actual position、距离单位、LFE 标志和可选原生 label。nominal position 可由具名标准、版本和 role 推导；actual position 独立描述安装几何，省略时明确采用 nominal。custom layout 提供自身的 nominal/actual 描述，并按 renderer 的实际范围准入。preset 先展开为该列表，设备通道数量需由宿主补齐身份和几何。

源 reference context 随 `ooa_frame_desc`/SceneFrame 起点状态保留，包括原生坐标种类、来源标准/profile 及所需 source screen/room 参数。目标 context 由宿主配置，包含其类型、单位和所需屏幕位置/尺寸、房间参考数据。转换按来源语义分别使用两者；缺失值仅在对应 profile 明确规定默认值时采用，并记录来源，否则在 renderer 预检阶段返回 UNSUPPORTED。物理点源 renderer 只要求自己消费的几何字段。

target context 或实际布局变化通过创建新 renderer 生效，decoder 的 epoch 与解码状态保持独立。宿主按新 renderer 的历史要求提供 preroll。libear 等后端同时需要 nominal/actual 和 reference screen 的情况，适配器将两者分别传入并核验其约束。[libear 布局契约](https://libear.readthedocs.io/en/latest/loudspeaker_layouts.html)

`ooa_audio_buffer` 包含 planar float32 指针数组、channel count、frame capacity 和每路 stride。输出 channel 顺序与创建时的 layout 完全一致。第一版输入输出采样率一致，重采样由宿主完成。

`renderer_process` 接受一个完整的不可变帧，输出与输入帧相同数量的 sample frames。宿主在渲染后按实际设备块大小切分 PCM。DSP 延迟、输出时间和 codec 有效区间由结果描述。当前直接声 renderer 的附加延迟为零；JOC 滤波尾部由 decoder_receive 作为帧交付，经相同 renderer 处理，renderer_drain 最后报告 END。空间不足时返回所需容量，输入消费与 renderer 状态均保持原样。

成功调用后 renderer 的消费位置推进整帧长度。相邻调用须在同一 epoch 连续，时序间隙由宿主提供明确的静音/失效区间或 reset。帧本身只在调用期间借用，renderer 的持续状态保存必要的 DSP 历史，不保存悬空视图。

`ooa_render_result` 包含已提交输入 frame count、实际输出 frame count、输出到源 sample 的时间映射、codec 有效区间与已知程度、信号延迟、尾部状态、已消费的语义和损失报告。最终容器/seek 裁剪由宿主按第 5.2 节求交。drain 结束后继续 process 需要 reset。renderer 重置恢复与新建同配置实例等价的状态。

### 7.2 执行资格

首版 decoder 和 renderer 全部在工作线程运行；同一 renderer 的 create/process/drain/reset/diagnostic/destroy 串行调度，可变调用期间保持实例存活。`renderer_process` 有同步、有界输入的调用形态，这一形态本身尚未赋予音频回调资格。

ABI 1.6 为 OAMD 扬声器增加 `renderer_prepare` 和 `render_plan_execute`。工作线程完成动态分配、空间计算与输入持有，回调执行预计算的增益计划。各计划独立，同一计划串行使用。见[计划的生命周期](HOST_API.md#工作线程准备与回调执行)。

实时资格在能力查询中逐实现/配置发布，并附容量与测试配置。帧引用释放、诊断字符串生成、配置变化及资源扩容始终在工作线程完成。

## 8. reset、seek、取消和错误恢复

decoder reset 保留创建时的策略与资源上限，重新应用后端配置，清空所有解码/重构/metadata 历史，并设置调用者提供的新 epoch。epoch 在同一宿主播放会话内唯一，旧值的复用需以所有旧输出均已回收为前提。renderer reset 独立清空自己的 DSP 状态。跨模块的 reset 顺序由宿主负责。

E-AC-3 随机访问由宿主管理。ABI 1.2 的 `access_unit_probe` 提供访问单元边界与节目。宿主从可恢复的 AU 开始，为解码器和渲染器设置同一个新 epoch，顺序重放并裁去目标样本之前的输出。重置后源样本时钟从零计数，宿主保留输入 PTS 与源样本的映射。

预滚动长度取决于解码滤波历史、JOC 矩阵插值、OAMD 属性复用和增益斜坡。原生 E-AC-3 还需恢复跨帧瞬态声明与合成所需的前段 PCM。原始 PCM 保留开头的 256 个重叠合成样本，瞬态相对声明所在同步帧的输出起点偏移 `256 + 4 × transprocloc` 个样本。帧更新视图可用于计算斜坡影响，精确定位还须覆盖其余历史。恢复点未知时可从流首重放。具体规则和对照数据见[宿主接口](HOST_API.md#访问单元seek-与目标切换)和[最小播放宿主](VALIDATION.md#播放宿主)。检查点查询属于后续接口。

ADM 的 `adm_reader_seek` 以目标样本在源 PCM 中定位并更新 epoch。读取器保留跨越目标的原始分数采样区间，宿主用同一 epoch 重置或重建通用场景 renderer。[ADM/BW64 宿主接口](HOST_API.md#admbw64-的-c-接口)

取消采用宿主 generation/epoch 和有界调用：停止提供新输入，当前调用完成后丢弃旧 epoch 结果，再 reset 或销毁。首期在持有同一 session 调用时从其他线程销毁属于调用契约错误；若实测单次调用无法满足响应预算，再引入具有明确内存序和后端边界的取消入口。

config change、损坏恢复和 seek 都通过新 epoch 阻断旧结果。旧帧的内存仍合法，是否播放由宿主的 epoch 判断。

### 8.1 失败的消费、输出与后续操作

所有返回计数在入口初始化为零；参数与状态预检在可变处理前完成，INVALID_ARGUMENT/INVALID_STATE保持原session状态。只有明确成功的输出可交付播放或导出。首版采取预检与终止恢复两类结果，保持恢复规则确定。

| 入口与结果 | 消费与输出 | 状态及下一合法操作 |
| --- | --- | --- |
| create / frame_create 失败 | `*out=NULL`，输入仍归调用者 | 无新对象；修改配置/资源后重试 |
| query / getter / pending_config 失败 | 不交付新句柄；已写的需求长度/诊断可读 | 原对象状态保持，修正查询后重试 |
| decoder_push：INVALID_ARGUMENT / INVALID_STATE / NEED_OUTPUT | 消费0字节 | 状态保持；修正参数或先receive |
| decoder_push：UNSUPPORTED / BINDING_UNRESOLVED / LIMIT_EXCEEDED / OUT_OF_MEMORY / CORRUPT / DEPENDENCY_ERROR | 报已接受前缀，AU模式仍为0或全长 | Error；丢弃内部待输出项，诊断后reset或destroy |
| decoder_receive：UNSUPPORTED / BINDING_UNRESOLVED / LIMIT_EXCEEDED / OUT_OF_MEMORY / CORRUPT / TRUNCATED / DEPENDENCY_ERROR | `*frame=NULL`；已移交帧继续有效 | Error；诊断后reset或destroy |
| accept_config：ID/epoch/状态不合法 | 消费0，pending view保留 | INVALID_ARGUMENT/INVALID_STATE；修正后确认 |
| accept_config / decoder或renderer reset：重建资源或后端失败 | 本次转换未提交，已移交帧继续有效 | Error；诊断后reset或destroy |
| renderer process/drain：INVALID_ARGUMENT / INVALID_STATE / BUFFER_TOO_SMALL / UNSUPPORTED / BINDING_UNRESOLVED / LIMIT_EXCEEDED | 输入提交0、输出0，输出缓冲保持原值 | 整帧预检在DSP前完成；保持renderer状态，修正输入/容量/配置后重试 |
| renderer process/drain：OUT_OF_MEMORY / DEPENDENCY_ERROR（含数值失败） | 输入提交0、可用输出0；输出缓冲内容未指定，本次全块弃用 | DSP可能已推进，renderer进入Error；诊断后reset或destroy |
| destroy / release | 配对回收，空句柄为空操作 | 释放完成后视图按引用规则失效 |

renderer 在执行阶段才发现的后端限制归为 DEPENDENCY_ERROR；公开 UNSUPPORTED 始终由完整预检产生。首版不交付失败调用的部分PCM，也不承诺回滚中间DSP状态。decoder的数据路径失败同样统一进入Error；准确的字节消费量用于定位恢复边界，继续解码通过reset完成。

finish在非Error状态只更新EOF事实，保持幂等；参数/状态错误保持原状态。只读诊断在Error中仍可查询。reset成功后恢复同配置新建实例的语义，失败则保留Error。实现验收在真实分配/后端执行边界注入失败，检查本表的计数、状态和输出资格。

## 9. 典型调用序列

```text
bootstrap / query capability
decoder_create(selector, intent, reserved_epoch)

repeat:
    if receive此前返回NEED_INPUT:
        若仍有输入或未消费后缀:
            decoder_push(input, &consumed)
            保留未消费后缀；NEED_OUTPUT或OK后转到receive
        否则:
            decoder_finish()  // 源结束且全部字节已被接受

    repeat:
        status = decoder_receive(decoder, &frame)
        switch status:
            OK:
                检查本帧阶段与语义状态
                若宿主请求render:
                    renderer_process(frame的连续slices)
                    用源sample映射求codec/container/seek区间交集
                    enqueue PCM with epoch
                否则:
                    检查或导出所选意图的数据
                frame_release(frame) on worker
                continue receive
            CONFIG_CHANGED:
                decoder_pending_config(&pending)
                若宿主请求render且该意图可渲染:
                    完成旧renderer的drain与回收（如有）
                    根据typed源配置和目标context准备renderer
                decoder_accept_config(pending.config_id, chosen_epoch)
                continue receive  // EOF事实保持
            NEED_INPUT:
                break to input step
            END:
                goto decoder_drained
            error:
                collect diagnostic; reset at known boundary or stop

decoder_drained:
    若有renderer: drain并按同一有效区间规则处理尾部
    destroy renderer / decoder
```

部分输出和基础回退必须由相应意图与策略显式选择。CLI 与宿主使用同一支持判定，报告包含实际输出布局和有效样本数量。

## 10. ABI 冻结前的验收

逐项证据与尚待验证的范围见 [ABI 验收](ABI_ACCEPTANCE.md)。

| 面向 | 必须证明 |
| --- | --- |
| C 与跨语言 | C11/C++20 编译链接；一个 Rust 或其他 FFI 消费者；异常与分配失败穿过边界时结果确定 |
| 版本 | 旧结构前缀、新表尾、显式数组stride、重复使用旧尺寸输出、未知必需flag、错误major/minor；旧消费者与新版库实际运行 |
| 输入 | AU 原子接受、byte stream 准确消费；一字节与随机分块和完整输入等价；backpressure 重试无丢失或重复 |
| 帧所有权 | decoder reset/destroy 后持有 frame 仍可读；跨线程只读；最后 release 在预期线程完成 |
| 时间 | 负preroll、跨帧ramp、单sample边界、大PTS、非整比timebase；同一码流两种容器裁剪视图、未知raw长度、尾部和一次应用 |
| 增益 | 配置在 reset 后保持；各阶段处理记录与实际幅度一致；多阶段组合只有预期贡献 |
| 布局 | 2/6/8/10 真实缓冲；side/rear/top-front/top-side 对应；不足容量保持状态 |
| 语义 | unknown/unsupported/corrupt 各自可触发；严格完整路径拒绝必需属性缺口；partial 路径保留可用信息 |
| 生命周期 | 首次/pending配置读取与ID确认；EOF叠加配置边界、backpressure、重复finish和连续两次变化；reset/seek、过期epoch与失败恢复 |
| presentation/context | 两个可辨识节目分别选择与不存在选择；source/target screen区别、nominal/actual几何、缺失必要上下文 |
| 故障注入 | decoder资源/绑定/后端失败与renderer处理中失败的计数、全块弃用及reset；已移交帧始终按引用存活 |

固定结构和值的时机是上述行为可由两个真实消费者验证后。0.x 设计调整保留迁移说明；ABI 1 的稳定承诺从正式冻结版本开始。
