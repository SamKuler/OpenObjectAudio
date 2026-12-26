# ISF reference v1

`ooa_isf_reference_v1`（算法 ID 3）定义一套显式选择的 OOA 参考呈现残差规则。它为 ISF 提供 warp、分层 balance、非恒定 surround/height trim 和立体声 centre trim。床与动态点沿用 [OOA room v1](rendering-ooa-room.md) 的规则。默认算法仍为 S420/S448 v2，已有 room-v1 的语义保持。

此算法是工程近似，支持范围由下述公式定义。原始 ISF 编码场景的恢复与商业 renderer 等价性采用另外的参考验收。强非均匀控制可以改变系数极性，输出能量可以随衰减量非单调变化；有限浮点 PCM 保留这些实际结果。

## 选择和输入

C++ 使用 `OamdRenderProfile::ooa_isf_reference_v1`。C ABI 1.1 在 `ooa_render_config` 中设置 `native_profile_known=1`、`native_profile=OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1`。能力查询、创建实例及 `ooa_render_result` 使用相同算法 ID，函数表和结构布局保持不变。

ISF 输入需要实际目标和固定 5.1.4 参考目标的标准有符号矩阵。两者按格式、输入槽身份和扬声器身份读取并复制；缺少被渲染格式的参考行返回 `missing_isf_matrix`。固定参考全频列顺序为 L、R、C、Ls、Rs、Tfl、Tfr、Tbl、Tbr，LFE 沿既有旁路。旧算法使用原有表依赖。

CLI 以 `--native-profile ooa-isf-reference-v1` 选择本算法，sidecar 每帧的 `render.native_profile` 为 3。

## 参考残差公式

令 `d_t,i` 为输入槽 i 到实际目标的中性行，`d_ref,i` 为该槽到固定 5.1.4 的中性行。系数来自 TS 103 190-2 的标准矩阵。参考扬声器坐标 `q_k` 和点声像向量 `p_t(q)` 使用现有 S448 声像规则。

| 参考角色 | ROOM 坐标 |
| --- | --- |
| L、R、C | `(0,0,0)`、`(1,0,0)`、`(0.5,0,0)` |
| Ls、Rs | `(0,0.5,0)`、`(1,0.5,0)` |
| Tfl、Tfr | `(0.25,0.25,1)`、`(0.75,0.25,1)` |
| Tbl、Tbr | `(0.25,0.75,1)`、`(0.75,0.75,1)` |

M 环使用监听层 balance，U/L/Z 使用顶底层 balance。设其值为 b。目标中层环绕计数为 2 时启用 warp 控制，使用随附矩阵的目标包括 5.1、5.1.2 顶侧、5.1.4 和 ID 5 的 5.1.6。先计算 `yw=min(1,2y)`（warp 开）或 `yw=y`（warp 关），再计算变换后的位置。

```text
y′ = (1−|b|) yw + max(b,0)
T(q) = (q.x, y′, q.z)
```

源环高度 `zr` 在 M 为 0，在 U/L/Z 为 1。省略的 surround 和 height trim 取零，分别记为 s、h。对 custom trim：

```text
alpha = 1                       （M）
alpha = 10^(h/20)               （U/L/Z）
wcentre = 1 − clamp((max(|q.x−0.5|, y′, zr)−0.05)/0.1, 0, 1)
db_k = max(s min(2y′,1) + h zr, min(s,h))
db_k += wcentre × centre_db     （仅 stereo）
a_k = 10^(db_k/20)
```

默认、禁用及槽豁免采用 `alpha=a_k=1`、`b=0`；全局 warp 保持其独立语义。trim 使用源环高度，声像使用参考扬声器高度。

最终有符号增益行：

```text
g_t,i = alpha d_t,i
      + Σ_k d_ref,i[k] × (a_k p_t(T(q_k)) − alpha p_t(q_k))
```

九个参考发送按固定角色顺序进行 double 累加，端点最后转换为 float。源对象 gain 由公共端点路径单独应用一次。中性控制以及无方向位移的整环恒定 trim 直接复用或缩放实际目标行，保持已有 PCM 的精确结果。

## 数值与投影边界

公式中的中性残差 `d_t,i−Σ d_ref,i[k]p_t(q_k)` 可以为负。衰减参考发送后，该残差可能主导输出。算法保留有符号线性叠加；负系数截断、逐行能量归一化或平方能量混合会改变其数学定义。

SR3.1.0.0 输入到 stereo 的独立 double 算术向量如下，源 gain 为 0 dB：

| 控制与槽 | 左、右系数 |
| --- | --- |
| M2，centre −6 dB | `1.3268404975, −0.1547907666` |
| M2，surround −6 dB | `0.8644755975, −0.2472429390` |
| U1，surround −36 dB、height 0 | `−0.2983576690, −0.2983576690` |
| U1，height −12 dB，surround 0 或 −6 dB | `0.1538535410, 0.1538535410` |

第一项也说明 centre 衰减可能削弱一个负参考发送，使单个基分量的目标系数增大。强 surround 向量确认了实际极性翻转。它们描述有符号基分量的相干结果。

纯 Y 位移经过 stereo 点声像投影时可能保持同一增益；参考 C 与 surround 发送则使 centre 和非恒定 surround 控制可见。输出维度能表达的变化由明确的参考几何与目标声像共同决定。

每行在应用源 gain 前满足保守界：

```text
||g_i||₂ ≤ alpha ||d_t,i||₂ + Σ_k |d_ref,i[k]| (a_k + alpha)
```

合法 surround/height 给出 `alpha≤1`；centre 最大 +6 dB 时 `a_k≤1.995263`。六格式、六目标、每组 600 种控制组合的离线扫描覆盖 291,600 行，采样最大绝对系数为 2.266650434，最大行 L2 范数为 2.596183827，全部满足上述界。这些采样峰值仅描述所测网格。

## 时序与验证

槽豁免、活动状态、源身份和控制冲突沿用公共端点流程。相同有效端点允许来源控制共存；不同端点报告原来源与槽。D+1 ramp 在增益矩阵端点之间线性过渡，打断时从实际当前增益继续，保留 epoch、reset、负前卷及切片语义。

矩阵验证覆盖六种标准格式和七种实际目标，共 567 个独立系数行。五种当前 JOC 可绑定格式通过真实 QMF/JOC、原生绑定和 renderer 检查 35 组 PCM；30 轨格式保持矩阵层范围。7.1.4 的实际目标使用 `704`，控制参考继续使用 `504`。独立系数、符号相消、非恒定控制、正 centre gain、参考表排列、目标排列、旧 profile 对照及 C API 消费分别提供证据。

## 9.1.6 近似（算法 ID 4）

TS 103 190-2 Annex A.2.1 中 `902` 和 `904` 的额外主层输出为屏幕对 Lscr/Rscr，9.1.6 所需的前宽和六顶部组合缺少标准矩阵。ID 1 至 3 对通过控制检查的活动 ISF 槽位返回 `missing_isf_matrix`。ID 1、2 可先因 balance 返回 `unsupported_balance`。

`ooa_isf_916_approx_v1`（算法 ID 4）使用 OOA 自定义近似，数值合同由下式定义。C++ 使用 `OamdRenderProfile::ooa_isf_916_approx_v1`，C ABI 1.5 使用 `OOA_NATIVE_RENDER_OOA_ISF_916_APPROX_V1`，CLI 使用 `--native-profile ooa-isf-916-approx-v1`，sidecar 的 `render.native_profile` 为 4。

近似规则：把 7.1.4 矩阵（模式 `704`）的 11 个全频输出当作虚拟扬声器，放在 S448 Annex A 的 7.1.4 ROOM 坐标上，再用现有 S448 点声像规则投到实际 9.1.6 布局：

```text
d_916,i[j] = Σ_k d_704,i[k] × p_916(q_704,k)[j]
```

累加用 double，结果存为 float。7.1.4 的 11 个位置在 ROOM 坐标和 BS.2051 极坐标上都与 9.1.6 的同名扬声器重合，因此每个虚拟扬声器只落在自己的 9.1.6 扬声器上：中性控制下，L、R、C、Ls、Rs、Lb、Rb、Tfl、Tfr、Tbl、Tbr 的系数与 `704` 完全相同，Lw、Rw、Tsl、Tsr 为零，LFE 沿既有旁路。由此带来的已知局限：

- 7.1.4 矩阵在 L 与 Ls 之间做出的幻象声像不会改投到宽声道；顶层同理，Tfl 与 Tbl 之间的幻象不会改投到顶侧声道。
- 中性渲染不比 7.1.4 多出任何空间细节，只是把 7.1.4 的结果放进 16 声道输出。

非中性控制沿用上文的参考残差公式，`d_t,i` 换成 `d_916,i`，参考发送仍取 `504`，`p_t` 为 9.1.6 的 S448 点声像，trim 配置与 7.1.4 同为索引 8。balance 把参考发送沿 Y 移动后会经过 9.1.6 的宽声道和顶侧声道，所以受控输出可以在这四个扬声器上出现信号。

ID 4 在七种有标准矩阵的目标上与 ID 3 逐值相同。使用随附矩阵时，5.1.2 顶前、5.1.6、7.1.6、9.1、9.1.2 和 9.1.4 的活动 ISF 在 ID 4 下仍报告缺少矩阵。

[验证结果](VALIDATION.md#916-isf-近似算法-id-4)涵盖六种格式的中性与受控矩阵、七个标准目标与 ID 3 的比较、五种可绑定格式的分块 PCM，以及 SR3.1.0.0 在分层 balance 下的前宽、顶侧和 LFE 输出。

## 有符号重叠（算法 ID 5）

`ooa_isf_overlap_v1` 是 OOA 为含前宽或六个顶部扬声器的六种目标定义的工程近似。它逐行处理 [TS 103 190-2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.02.01_60/ts_10319002v010201p.pdf#page=103) 的有符号矩阵。9.1 以 7.1 为基础，9.1.2 使用 `702`，5.1.6 使用 `504`。7.1.6、9.1.4 和 9.1.6 使用 `704`。在相邻扬声器同向发送同一输入分量时，将一部分发送分配给中间的实体扬声器。每个输入分量的极性和分配量单独计算，随后才混合 PCM。

| 目标 | 每侧参与分配的三路，按 ROOM 的 Y 从小到大 | 中间位置比例 t |
| --- | --- | --- |
| 5.1.6、7.1.6 | 顶前、顶侧、顶后 | (0.5 − 0.25) / (0.75 − 0.25) = 0.5 |
| 9.1、9.1.2、9.1.4 | 前方、前宽、侧环绕 | 0.2929 / 0.5 = 0.5858 |
| 9.1.6 | 同时使用上述两组 | 每组取各自的 t |

设同一行的两端系数为 a、b。两端异号或任一为零时，两端保持原值，中间为零。同号时，中间系数的平方 E 取两端功率的加权调和平均值。

```text
E = 1 / ((1 − t) / a² + t / b²)
前端 = sign(a) × √(a² − (1 − t) E)
中间 = sign(a) × √E
后端 = sign(b) × √(b² − t E)
```

每组中性系数的平方和为 `a² + b²`，以两端为 0 和 1 的 Y 轴功率一阶矩为 `b²`。该性质限于单行中性发送。相关输入混合时存在交叉项，控制残差也会改变输出能量。此规则对原有系数做空间分配，原始编码场景和厂商渲染等价性仍需独立参考。

实现按扬声器身份选择列，在创建时用 double 计算等价的乘除式，避免两端系数差异大时相减损失精度。中置和后环绕保持原系数，LFE 走独立路径。将结果作为上文的 `d_t,i`，控制残差仍用同一输入格式的 `504` 参考行。活动槽位缺少任一所需行时返回 `missing_isf_matrix`。七种具备标准目标矩阵的布局沿用 ID 3 的完整计算。

C++ 选择 `OamdRenderProfile::ooa_isf_overlap_v1`，C ABI 1.93 选择 `OOA_NATIVE_RENDER_OOA_ISF_OVERLAP_V1`。文件 CLI 用 `--native-profile ooa-isf-overlap-v1`，专用 TrueHD 工具用 `--profile ooa-isf-overlap-v1`。[验证记录](VALIDATION.md#abi-193-的-isf-扩展布局)分别说明矩阵、解码、容器跳转与换库覆盖范围。

## 兼容性参考

TS 103 190-2 §5.10.3 给出中性 ISF 矩阵接口。[WO2015054033A2](https://patents.google.com/patent/WO2015054033A2/en) 描述环槽角度与有限 Fourier 形式；[EP3314916B1](https://data.epo.org/publication-server/rest/v1.2/publication-dates/20200729/patents/EP3314916NWB1/document.pdf) 描述 ROOM 与 ISF 的几何映射。这些材料补充了表示和几何依据。连续编码系数、控制消费位置以及同一 essence 的受控多声道参考仍需补齐，方可建立相应兼容性合同。
