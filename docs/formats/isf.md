# Intermediate Spatial Format 矩阵渲染

OAMD 的 ISF 槽位保留格式号、M/U/L/Z 环以及环内序号。六种源拓扑来自 TS 103 420 Table 11b，对应 TS 103 190-2 Table 83。`OamdRenderer` 接受带有这些源身份及目标身份的有符号矩阵，与同一场景的声道床、动态对象分别混合。

## 数据和接口

[TS 103 190-2 V1.2.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf) §5.10.3、Annex A.2.1 和伴随 C 文件提供六种输入格式乘十种输出布局的 60 张矩阵。系数按输入行、输出列排列，LFE 单独路由。矩阵保留负权重和超单位幅度。例如 SR3.1.0.0 的 M2 到立体声约为 `[+1.3069385, -0.1746927]`。

`OamdIsfMatrixView` 提供输入 `OamdIsfSlot`、输出 `IsfOutputSpeaker` 和行优先系数三个只读 span。调用方需保持 `OamdRenderConfig::isf_matrices` 在 `create()` 调用期间有效。创建过程按扬声器身份筛选候选，验证输入槽身份、尺寸、重复匹配和数值，再复制所选数据。调用返回后即可释放或修改视图缓冲。`reset()` 保留已复制的矩阵。

S420/S448 v2（ID 1）和 OOA room v1（ID 2）按实际目标布局选表。OOA ISF reference v1（ID 3）同时选取实际目标和固定 5.1.4 参考布局的矩阵，按输入格式配对。当实际目标为 5.1.4 时，同一张表同时用作目标矩阵和参考矩阵。参考矩阵的全频发送参与角向控制的残差计算。原生渲染器的 14 个预设中，七种有匹配的标准矩阵，ID 4 和 5 在这七种目标上沿用 ID 3。详见 [ISF reference v1](../rendering-isf-reference.md)。

ISF 矩阵的输出身份独立于 S420 床标签。附件的两高度 Tl/Tr 对应此原生 profile 的顶侧 U±090。9.x 的 Lscr/Rscr 是屏幕对。附件的 9.0.2 列序为七个主层、屏幕对、顶部对；9.0.4 为七个主层、四顶部、屏幕对。提取器依据各表实际顺序标记身份，消费方再按目标扬声器顺序映射。

| 实际目标 | 随附矩阵与可用算法 |
| --- | --- |
| 2.0、5.1、7.1、5.1.2 顶侧、5.1.4、7.1.2 顶侧、7.1.4 | ID 1–5 均按左列目标顺序使用 `2`、`5`、`7`、`502`、`504`、`702`、`704` |
| 5.1.6 | [ID 5](../rendering-isf-reference.md#有符号重叠算法-id-5) 从 `504` 分配顶侧发送 |
| 9.1、9.1.2 | ID 5 分别从 `7`、`702` 分配前宽发送，9.1.2 保留原顶侧对 |
| 7.1.6、9.1.4、9.1.6 | ID 5 从 `704` 分配顶侧、前宽或两者。9.1.6 另可选择 [ID 4](../rendering-isf-reference.md#916-近似算法-id-4) 投影 `704` 的 11 个全频列 |
| 5.1.2 顶前 | 缺少匹配 Tfl/Tfr 的 5.1.2 表。ID 1–5 对通过控制检查的活动 ISF 返回 `missing_isf_matrix` |

上述六个扩展目标的控制参考均为 `504`。另一个独立算法 [ID 6](../rendering-oamd.md) 将受控的 7.1.4 虚拟发送投影到物理方向，适用于包括 5.1.2 顶前在内的极坐标目标。

`create()` 遇到无效候选矩阵时返回 `invalid_isf_matrix`。渲染活动 ISF 槽位时，缺少该格式所需的任一矩阵返回 `missing_isf_matrix`。超出所选算法范围的控制组合返回相应诊断。详见 [OAMD 原生房间渲染](../rendering-oamd.md)和[支持范围](../SUPPORT.md#原生渲染算法)。

## 本地提取与构建

附件与生成系数留在 Git 之外。`third_party/etsi/isf-pinned.json` 固定官方归档、C 文件、来源和权利说明。提取器生成 `ooa_etsi_isf_tables.hpp` 与 `provenance.json`；CMake 核对来源及生成头文件摘要。

```sh
python3 tools/extract_etsi_isf_tables.py /path/to/ts_103190_tables.zip /path/to/isf-tables
cmake -S . -B build -DOOA_ETSI_ISF_TABLES_DIR=/path/to/isf-tables
```

使用方把生成头中的 `ooa::etsi_ts103190::isf_matrices` 传给 setup。渲染核心的运行时接口与表来源分离。启用测试时可另设 `OOA_ETSI_ISF_ARCHIVE`，用原 C 编译结果、独立十进制解析及生成视图进行数据核对。标准数据权利与项目原创适配代码分别保留来源说明；正式分发另行核对。[ETSI 数据说明](../../third_party/etsi/README.md)

## 验证范围

60 张矩阵的 6,723 个系数经三种路径逐值核对。逐分量冲激和随机带符号 PCM 验证权重、列顺序及实际物理身份；六种源格式的 46 个 M 行和 26 个 U 行另作 9/9.0.2/9.0.4 跨表物理响应对照。

标准矩阵路径覆盖五种可由当前 JOC 工作器交付的 ISF 格式与七种目标，包含 C/LFE 床、ISF 和动态对象混合、负权重、对象增益、inactive、排列置换、ramp 内切片、EOF 与 reset。浮点输出与独立 double 点积的最大绝对误差为 2.76×10⁻⁷。[9.1.6 近似路径](../VALIDATION.md#916-isf-近似算法-id-4) 另以分层 balance 验证前宽、顶侧的 PCM 和 LFE 隔离。第六种 SR15.9.5.1 需要 30 路输入，当前 JOC 最多交付 16 行，因此该格式的验证范围为元数据与矩阵系数。

### TrueHD 角向控制与时序

[第四呈现测试](../../tests/truehd_render_isf.py)在自写 FBA 码流中编码三次 OAMD 更新。第二次打断第一次增益渐变，第三次在重启前发送、在编码列重排后生效。每个访问单元的源列有独立电平和符号，渐变结束后逐列单独激励。控制位按 [TS 103 420 §5.5.12、§5.6.5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=33) 写入。

| 源格式 | PCM 采样率 | Evolution 偏移单位 | 三次激活的 PCM 样本序号 | 每次渐变的样本数 D+1 |
| --- | --- | --- | --- | --- |
| SR7.3.0.0 | 48 kHz | PCM | 23、61、331 | 65 |
| SR9.5.0.0 | 96 kHz | 48 kHz 元数据 | 46、122、662 | 129 |
| SR7.5.3.0 | 96 kHz | PCM | 39、117、663 | 129 |

参考计算从矩阵十进制系数、ROOM 坐标和编码前整数出发，分别计算各端点的输出，再按有效渐变进度叠加。ID 3、4、5 覆盖分层 balance、warp、非恒定 surround/height trim、立体声 centre trim、槽位豁免及活动状态变化。每组逐样本比较完整 PCM，并从第一次渐变中途截取跨重启区间，与连续输出逐字节核对。另以随时间改变的整环 height trim 验证 ID 1 保留中性行，ID 2 与 ID 3 在该范围内输出相同。

SR7.3.0.0 和 SR9.5.0.0 的测试流分别包含 12 和 16 个源列，其中前两列为 TrueHD 明示的 LFE 和 LFE2，分别乘各自的源增益后送入单个物理 LFE。立体声舍弃两列。该证据只覆盖 [TrueHD 第四呈现](truehd.md)。[JOC 绑定](joc-scene-binding.md)仍要求唯一的低频旁路。角向控制的数值对照验证 OOA 的工程公式，商业渲染器兼容性仍需同源配对参考。
