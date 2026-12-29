# JOC 原生场景绑定

`JocSceneBinding` 将重构行、低频旁路、节目槽位和原生 OAMD 更新交付为只读 `JocBoundFrame`。该接口位于格式适配器层，保留原始属性及载荷来源。通用场景转换和完整目标渲染继续消费这些信息。[架构](../ARCHITECTURE.md) · [OAMD 字段与解释](oamd.md)

## 载体归属

原生 E-AC-3 解码器在完整子流组中记录最后一个已选同步帧的位置，包括没有元数据的同步帧。`select_joc_payloads` 从该来源的已定界区域选择 OAMD ID 11 和 JOC ID 14，要求同一容器、相同显式组号及唯一的相应载荷。无关 payload 保留在所选容器中。错误分别说明来源、容器、组号或候选重复问题。

`JocPayloadPair` 持有源场景帧，使载荷与保护位视图在解码器重置、销毁后继续有效。来源包括原始同步帧字节位置、归一化区域内的比特范围、skip/aux 类型和音频块位置。源为换字节序时，原始字节序标记与归一化比特坐标共同保留。

`strict_wrapper()` 报告 TS 103 420 Table 56 的包装符合性。当前已测真实节目使用未设置 codec-data 标志的包装，关联和字段解释分别验证。`signal_timing()` 单独检查 JOC 参数与当前 1536 样本信号工作器的适用关系；OAMD 的偏移和持续时间独立保留。[TS 103 420 §8.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf) · [TS 102 366 Annex H](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)

## 信号与属性所有权

调用方为每个源 owner 提交原生 OAMD 帧，再按顺序绑定该 owner 的 JOC 音频切片。接纳 metadata 时进行一次深拷贝，随后各切片共享只读源记录。音频切片持有重构缓冲。已交付帧在调用方修改源数据、绑定器重置和销毁后保持有效。

`ElementId`、`SignalId`、原生 slot 与实际 PCM 存储顺序各自保留。遍历已确定的节目槽位时，唯一匹配的 LFE 消费对齐后的低频旁路，非 LFE 槽依次消费 JOC 行。bed instance、ISF 分量和 dynamic ordinal 保持各自类型；inactive 槽继续保有身份。源行与旁路均须被准确消费，原生节目次序有歧义时给出对应结果。

[TS 102 366 表 E.1.4](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=128) 的第 14、15 位分别标识依赖子流中的 LFE2 和 LFE。[基础 PCM 测试](../../tests/eac3_dependent_tests.cpp)用 `chanmap=0x0213` 将两路不同的编码信号送到这两个位置。[TS 103 420 表 47](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=57) 的 JOC 输入仅列出一条可选 LFE 旁路，表 12 中的 OAMD 床标签 RC_LFE2 仍缺少对应的 JOC 来源约定。[会话测试](../../tests/c_api_metadata_tests.cpp)分别核对基础布局含 LFE2 时的 `incompatible_base_layout`，以及基础布局合格但 OAMD 声明 LFE2 或重复 LFE 时的 `unsupported_lfe_assignment`。

在 [Core CMAF 对象音频 profile](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=82) 中，§E.3 还要求 `acmod` 和可选 `chanmap` 合成的下混符合表 47。[AC-4 同床双低频](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf#page=156) 由另一套子流规则指定两路的顺序，[TrueHD 第四呈现](isf.md#truehd-角向控制与时序)则有明确的源列。这两种绑定各自限于其载体。

`samples(SignalId)` 返回绑定后的实际 PCM。原生 object gain、位置、尺寸、zone、screen、snap、divergence、trim 和 priority 保存在 metadata 中，供各自的后续消费者执行。基础声道呈现仍有独立的消费路径。

## 两类时间记录

原生属性事件以承载同步帧首样本 `F` 为基准：

```text
start = F + EMDF sample_offset + OAMD start_sample
end   = start + ramp_duration
```

`OAMD start_sample` 已包含其 `sample_offset + 32×block_offset_factor`。JOC 切片已按其 `timing.delay_samples` 转为媒体坐标，属性事件直接采用上述时间。绑定器从首个成功切片取得 profile、延迟和尾长，持续使用同一时钟合同；配置变化由 reset 建立新序列。帧包含开始前的前两次信令引用，以及半开音频区间内的所有激活；原始起止点保持完整。

EMDF 的适用区间另外记录。显式长度产生 `[F+e,F+e+d)`。固定 profile 在没有长度且起点位于当前 owner 内时，以 owner 末尾作为推定终点，原始配置可区分该推定与显式长度。越过 owner 的起点保留未知终点。区间重叠时并列交付来源；空档保留空档，较早的未定终点由 `prior_unknown_coverage` 标明。carrier 区间结束不会自动截断已发出的原生 ramp。

默认对象元素可有零个或多个。仅有 trim 的帧保持已有原生事件历史；多个默认元素按绝对样本时间合并，保留原始元素和更新下标。每帧最多八次更新，同刻冲突有明确诊断。绑定器在事件交付时，以此前已确定的媒体时间端点求出依赖属性。源元素的块编号仍决定读取模式和位流形状，同块前一对象引用按槽位顺序计算。显式属性和调用方对类型化值的调整保持可用，当前块的细分每次单独施加。目录顺序与音频切片变化保持等价。

## 起始状态与渲染历史

`previous` 和 `current` 指已经传输的属性端点。首帧缺少前驱时保留未知，负时间的滤波预滚也保留其实际媒体坐标。真实样本的首个更新同样携带 1536 样本 ramp，载荷本身没有给出缺失前史。

`JocBoundUpdate::native()` 保留载荷独立解码的类型化更新；`effective()` 返回媒体时间前驱下的有效端点。需要覆盖时事件独立持有只读更新。原字节、类型化源字段和目录索引保持原值，事件数组及 previous/current 与 renderer 消费同一有效端点。

差分位置以时间前驱的标准精度为底数，当前细分单独施加。相邻且可唯一追溯的 divergence 模式 1 继承有效前驱；跨载荷交错的候选有分歧时，仅该属性标为 `ambiguous_predecessor`；来源中的 reserved、missing 和孤立扩展未知仍保留。所有新事件位于 owner F 的 [F,F+4094]，此前交付的排他终点至多为 F−D，因此按交付时间求值无需新增延迟。

连续 renderer 保存实际扬声器增益。多次中断的增益渐变可能依赖更早的渲染历史，两个信令端点无法独立恢复该状态。冷启动、seek、布局更换及 renderer checkpoint 由明确的渲染配置处理；这些选择独立于源元数据的事实。

`finish()` 允许交付同一序列的滤波尾部；`reset()` 清理未交付状态。epoch、节目拓扑及音频连续性边界需要与解码链协调。已发出的不可变帧保持原有 epoch 和数据。

## 验证与接口边界

行为验证使用可辨识的 QMF 行、55 Hz 旁路、行/metadata 置换、零更新及多元素位流、覆盖区间、时间重排、失败事务、切片和生命周期。实际文件路径另外验证同一容器到原生帧的来源链、逻辑身份、全部事件和逐样本音频摘要。

这些结果建立原生信号绑定与时间交付的证据。通用 `SceneFrame` 转换、完整空间属性渲染和版本化 C 接口继续按独立门槛验收。
