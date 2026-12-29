# DTS-UHD 声道混合与 ACE

[ETSI TS 103 491 V1.2.1 附录 F.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=269) 的 Profile 2 使用一个完整声道混合，最多九路全频和一路 LFE。声道位置由掩码声明。附录 F.2.2 明确排除声场，因此 [§7.8.11.19.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=109) 的水平和三维 B 格式均在 Profile 2 范围外。通用混合中的点对象与声场见 [DTS-UHD XLL](dts-uhd-objects.md)。

## 码流工具

`ooa streams inspect dts-uhd INPUT` 检查帧目录（FTOC）和时钟，按声明长度跳过元数据及音频。此命令可在默认构建中使用。实验性 [IEC 61937 多突发封装](../TRANSPORT_API.md#dts-uhd-多突发)也可直接读取完整混音及 MP4 的 `dtsx`、`dtsy` 轨。

[SDK 配方](../SDK_BUILD.md#dts-uhd-ace)的 `--config core --with-dts-ace` 启用实验性 ACE 解码。也可通过 CMake 单独构建，提供[第 10 章数值表](../../third_party/etsi/README.md#ts-103-491-的-ace-解码表)和双精度 KISS FFT。独立解码只依赖这两项和 OOA 自身模块。[C ABI 1.23](../HOST_API.md#dts-uhd-ace-声道混合) 和 [Python](../PYTHON.md#dts-uhd-ace-声道混音) 使用相同的原生解码器，容器选轨由宿主负责。

```sh
ooa streams inspect dts-ace input.dtsx
ooa streams decode dts-ace input.dtsx audio.f32le
ooa streams decode dts-ace input.dtsx tail.f32le --preroll 93
ooa streams inspect dts-ace input.mp4 --coded-stream 1
ooa streams decode dts-ace input.mp4 track.f32le --coded-stream 1
ooa streams inspect dts-ace input.mkv --coded-stream 1
ooa streams inspect dts-ace input.mkv --coded-stream 1 --timeline movie
```

`inspect dts-ace` 在 FTOC 之后继续核对元数据、流组成、带宽、各段长度和填充。同步帧列出布局。非同步帧沿用最近的布局，[流集切换](#流集切换)时读取新组成和带宽。频谱、低频和时域信号由 `decode` 检查和恢复。输入须从同步帧开始。解码错误会报告当前 AU 的字节偏移，撤销本次创建的 PCM 文件，保留已写入的[逐流诊断](#向量分区与顶端频带)。

`decode dts-ace --ace-trace-failure FILE` 只记录全频流内的读码错误，适用于[配置校准](#联合校准解码配置与声道顺序)。它和 `--ace-trace FILE` 二选一，均要求新文件。全频流解码失败时写一行 JSON，包含 AU 序号、裸流字节偏移、同步标志、流序号、流内位位置和错误码。解码成功时文件为空。容器、分帧、低频及文件读写错误沿用命令退出码与标准错误输出。

普通 MP4 和分片 MP4 用 `--coded-stream N` 选择从零开始的文件轨道序号，计入视频及其他音轨。[原生索引](../../src/dts/uhd_mp4.cpp)核对样本条目、`udts`、本地媒体范围与连续解码时间。接受单呈现主流、表示类型 0、一个类型 1 的 ACE 音频块和每样本 1,024 个采样点。Profile 2 的 `dtsx` 限 48 kHz，Profile 3 的 `dtsy` 支持 44.1 和 48 kHz。呈现数按附录 B 的编码值加一解释。每个 MP4 样本应恰好包含一个 AU，样本表或分片标志应与同步字一致。每个同步帧的声道掩码按角色和仰角核对。检查结果中 `offset` 按选定轨道的裸流字节计，`source_byte` 为文件内的样本起点。同步帧与解码摘要均用 `udts_channel_mask` 记录轨道掩码。MP4 的帧目录、掩码和音频载荷错误按发生错误的样本在文件内的起点报告。输出保留全部编码样本，含编辑列表以外的预卷。

Matroska 的 `A_DTS` 轨也用 `--coded-stream N` 选择。码流命令按编码顺序读取全部 AU，包含 `CodecDelay` 和 `DiscardPadding` 隐藏的样本。`inspect` 首行给出 `track_sample_rate` 和 `timestamp_scale_ns`。每个 AU 的 `source_ranges` 依次列出文件内的 `source_byte` 和 `bytes`，覆盖跨包的 AU、一个包内的多个 AU 以及头压缩引用的共享前缀。每个 Block 的首个音频区间还给出扣除 `CodecDelay` 的 `block_pts_ns`。时间戳连续性由[分段校准](#按同步流集分段校准)检查。

`inspect dts-ace --coded-stream N --timeline movie` 按编码顺序输出每个 AU，再追加一行[影片时间轴](#影片剪辑与分段校准)。`movie_frames` 为剪辑后的采样帧数，`movie_cuts` 按播放顺序列出 `[影片起点, 编码起点, 采样帧数]`。固定声道顺序的 `decode dts-ace --timeline movie` 只处理 MP4 编辑。分段校准和 `AceRangeReader` 还支持 Matroska 裁剪。

从有轨道声明的来源抽取裸流时，`inspect` 和 `decode` 可用 `--ace-channel-mask N` 传入[表 B-5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=253)的十进制掩码。同步帧按该掩码检查角色和仰角。直接读取容器时，显式掩码须与 MP4 的 `udts` 一致，在 Matroska 中须符合轨道声道数。编码槽位与扬声器的对应关系仍按[声道顺序](#声道顺序)求解。

`decode` 生成小端交织 float32 PCM，摘要标记为 `native_ace_experimental`。每 AU 交付每声道 1,024 个样本。同一流集的下一帧为前一帧提供窗重叠与低频插值所需的样本，首帧只建立历史，末帧按相同窗长零延拓后交付一次。`--preroll N` 解码并丢弃前 N 个 AU 的输出，保留滤波和预测历史。时间按编码流计，容器裁剪与编辑另行处理。全频输出按 2⁻¹⁵ 换算，低频按其量化步长还原。样本保留浮点峰值，绝对电平仍待独立参考验证。

| 摘要字段 | 含义 |
|---|---|
| `declared_speakers`、`declared_positions` | 按掩码从低位到高位列出角色、方位角和仰角，左正右负，LFE 位置为空 |
| `speakers` | PCM 交织顺序对应的完整角色列表。存在未绑定的流时为 `null` |
| `binding`、`coded_speakers` | `unique` 为结构唯一，`partial` 为部分已知，`external` 为外部指定，`calibration` 为[校准用的未绑定槽位](#跨流集校准)。列表按原始编码顺序记录角色，待确认的位置为 `null` |
| `stream_order` | `partial` 时按低频、各单声道、各双声道流的先后顺序交付。每对内部保留编码索引 0、1。多对信号与具体扬声器对的绑定待独立测量 |
| `allocation_prediction` | 预测帧中位分配曲线参数的读取规则，整条流使用同一规则 |
| `lts_flag` | [长时预测标志](#长时预测标志)中值 1 的含义。`reuse` 复用滤波器，`change` 读取新索引 |
| `first_refinement` | [首轮精化](#首轮精化)的增量单位与未编码频带配额。默认 `per-band`，实验选项为 `per-bin`、`per-bin-tail` |
| `masking` | [掩蔽估算](#掩蔽估算)使用局部峰值 `peak`（默认）或逐带包络 `envelope`（实验） |
| `allocation_models` | 六种位分配模型在含编码频带的全频流中的出现次数，含预卷。下标对应表 10-14 的模型编号 |
| `estimated_masking_streams` | 直接使用掩蔽估算的流数（模型 0、2、3）。后续预测流也可能受其影响 |
| `streams_with_spare_bytes`、`max_spare_bits` | 末轮精化后剩余至少一整字节的流数和最大剩余位数。其中尾部含非零位的流数另记为 `nonzero_spare_streams` |
| `over_budget_streams`、`max_deficit_bits` | 首轮精化后，频带配额之和超出可用位数的流数与最大差额。后续逐带结算会重新分摊差额 |

## 裸流同步定位

`ooa streams inspect dts-uhd-sync INPUT` 从原始 DTS-UHD 字节流中查找完整声道混合或通用混合的同步 AU。每个同步点输出一行 JSON。`offset` 从文件起点计，`skipped_bytes` 只计首次锁定前或失步后跳过的字节。扫描器保留一个物理 AU，检查下一帧或读到 EOF 后再报告当前同步点。空输入及找不到完整同步点时均输出零行。

正常锁定时按物理帧长前进。后继帧解析失败时，先尝试在预计位置接入新流，以适应采样率或混合类型切换。如果上一包的尾部丢了字节，后继同步字可能已经落在上一包的声明范围内。扫描器会回查上一包的载荷，只接受起点在载荷内、终点跨过原边界的完整同步 AU。此时上一包作为损坏数据计入 `skipped_bytes`。完整落在载荷内部的标记或帧按原载荷处理。

搜索在所有字节偏移检查同步字 `0x40411bf2`，适用于首字节相位未知的片段。[ETSI TS 103 491 第 6.4.18 节](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=67) 的 CRC 覆盖同步字和帧目录。错误候选从同步字之后继续搜索。通用混合还会检查携带的元数据 CRC 及峰值码率缓冲的物理长度。候选尚未收齐时，[增量接口](../HOST_API.md#dts-uhd-裸流同步定位)优先等待早先的候选。确认 EOF 后跳过截断候选，继续检查余下字节。

同步定位只验证帧结构。完整声道混合的预测帧没有帧目录 CRC。如果损坏的长度字段和后继帧都能通过检查，扫描器会沿用声明长度。首次接入前的载荷边界未知，载荷中嵌套的完整合法帧也可能匹配。需要精确时间线时使用容器样本表或已知索引。`inspect dts-uhd` 和 `decode dts-ace` 仍按连续帧读取并报告首个错误。

## 文件检查和渲染

启用 ACE 的完整 CLI 支持 44.1、48 kHz 裸流。普通和分片 MP4 的完整混音解码要求 ABI 1.81。按 [TS 103 491 §6.4.6.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=54)，`dtsy` 的声道声明相同时，索引读取首个同步 FTOC 并核对 CRC，用混音标志区分完整混音和 XLL 通用混合。后续解码继续验证音频块类型。用 `ooa capabilities` 核对 `dts_native_ace` 和 `dts_native_ace_channel_mask`。渲染还需 `scene_render`。

```sh
ooa tracks movie.mp4
ooa inspect movie.mp4 --stream 1 --dts-native-ace
ooa render movie.mp4 --stream 1 --target 2.0 --output stereo.wav
ooa render mix.dtsx --target 2.0 --ranges cuts.tsv --output cuts.wav
```

`--stream` 按文件中的轨道次序从零计数，包含其他类型的轨道。混合文件可用 `--dts-native-ace` 指定 ACE，或用 `--dts-uhd` 指定 XLL。目标响度和动态范围选项由两条路径共用。`tracks` 只试解首个 AU，`codec_supported` 报告解码结果，`scene_bound` 报告声道绑定。用 `inspect` 核对后续 AU 的采样率、角色、增益和偏移。空轨保留在目录中，选轨时跳过。若多个候选轨的目录和 FTOC 均有效，须指定 `--stream`，即使某一轨的音频载荷随后试解失败。

每帧的 `ace_binding`、`ace_coded_roles` 与 `ace_declared_speakers` 分别表示绑定状态、编码顺序和掩码声明。状态为 `partial` 时只能检查。可以用 `--dts-ace-order` 提交完整顺序或[部分声道提示](#部分声道提示)。例如下列 5.1 输入先编码低频与中置，再编码环绕对和前置对。

```sh
ooa render mix.dtsx --target 5.1 --output surround.wav \
  --dts-ace-order lfe,centre,surround_left,surround_right,front_left,front_right
```

`--dts-bed-order mask` 只在已知 [REM 行序](#渲染例外矩阵)时使用。`--dts-ace-prediction` 可选 `uniform11`（默认）或 `unary21`，见[位分配预测](#位分配预测)。

[电影剪辑](dts-uhd-objects.md#电影剪辑与空段)支持重复、重排、交叠与空段。将 5.1.4 轨渲染到 2.0、5.1 或 7.1 等缺少原始扬声器的目标时需显式指定 `--adapt-bed`。

`--ranges` 每行填写起始样本和样本数，以制表符分隔。时间轴按编辑后顺序计，允许重复和乱序，详见[区间读取](#按区间读取)。`ace_lookahead_samples` 报告合成所需的 1,024 点前瞻。包括最后一次排空在内，`source_byte` 与 `start_sample` 始终指向实际交付的 AU。渲染器延迟由输出段单独报告。

## 宿主频谱配置

ABI 1.98 起，[C 宿主](../HOST_API.md#dts-uhd-ace-声道混合)、[Python](../PYTHON.md#dts-uhd-ace-声道混音)和 `ooa inspect`、`ooa render` 可选择同一组解码规则。`ooa capabilities` 的 `dts_native_ace_envelope_v1` 表示实验配置可用。文件报告在 `ace_prediction` 旁给出 `ace_spectral_profile`。

| `--dts-ace-spectral-profile` | [掩蔽](#掩蔽估算) | [首轮精化](#首轮精化) | [向量分区](#向量分区与中侧预算) |
| --- | --- | --- | --- |
| `default`（省略时） | `peak` | `per-band` | `joint` |
| `envelope_v1`（实验） | `envelope` | `per-bin-tail` | `centered` |

```sh
ooa inspect mix.dtsx --dts-ace-spectral-profile envelope_v1 --dts-ace-prediction unary21
ooa render mix.dtsx --dts-ace-spectral-profile envelope_v1 --dts-ace-prediction unary21 \
  --target 5.1 --output mix.wav
```

两种配置均沿用 `reuse` 的长时预测标志。分配曲线预测码另选 `uniform11` 或 `unary21`，默认 `uniform11`。从首帧起固定组合，包括预卷、半包快照、末帧排空和跳转。渲染仍需完整声道绑定。配置改变读码位置，无法解码的组合会在出错的 AU 停止。

`envelope_v1` 在 AndroidX 样本上验证了整条流的解码和重放。启用 `unary21` 时，1,170 条全频流中首轮预算为负的有 141 条，最大差额 978 位。AU 185 双声道同时编码时，第 17 带仍有[待解释的边界偏差](#两个高频带的配额约束)。该配置用于比较与验证，尚无独立母带或厂商解码 PCM 证明还原精度。

## 内联响度与动态范围参数

[ETSI TS 103 491 表 7-7 至 7-9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=74) 规定完整声道混合直接在同步帧中传输一组完整节目的响度测量和三档 DRC 参数。读取到最后一档参数后紧接对象表示和声道掩码，按位衔接。字段换算与 [XLL 呈现参数](dts-uhd-objects.md#呈现响度与动态范围参数)共用。预测帧继承当前设置，下一同步帧可更新或清空。默认 PCM 保留原始电平。声道绑定完整时，[宿主渲染器](../HOST_API.md#dts-uhd-播放电平)可按[播放电平策略](dts-uhd-objects.md#播放电平)应用目标响度和显式压缩曲线。`ooa streams decode dts-ace` 仍交付解码电平。

`ooa streams inspect dts-ace`、[C 接口](../HOST_API.md#dts-uhd-呈现响度与动态范围参数)及 [Python](../PYTHON.md#dts-uhd-呈现响度与动态范围参数)以 `uhd_static_metadata` 输出 0 或 1 条记录。内联数据以 `packet_bytes=0` 标记，`packet_count` 和 `packets_received` 均为 1。C 读取器在预读和末尾排空时，按实际交付 PCM 的访问单元返回对应参数。

§7.5.2.1 规定完整声道混合省略四个呈现增益标志。读取器也兼容表 7-5 的四个零标志前缀。若同一组位可以解作带显式掩码的短头，亦可解作含内联响度的长头，先按各自的必需字段和声道组成核对两种解释。两者均成立时，使用 MP4 的 `udts` 掩码、显式掩码或已知编码位置筛选，只有唯一匹配的布局可以继续。证据不足或冲突时返回 `unsupported_ace_metadata_prefix`。例如 `01 07 20 00 00` 的两种解释分别指向后上中置和前中置。

[自写码流](../../tests/dts_ace.py)覆盖两种前缀、预测继承和新同步帧清空参数，使用相同音频载荷对比携带与省略参数时的解码结果。下文 AndroidX 样本的静态参数为空，适用于既有路径回归。

左右声道分别编码后，部分短头同时满足长头的声道数约束。例如 `01 07 80 01 c0 c8 a0` 在五条单声道流和两条立体声流下，既可声明五个独立位置和两对扬声器，也可声明一个独立位置和四对扬声器。后者将其中两对拆成四条单声道流。此时短头对应 `udts` 掩码 `0x0f884041`，长头为 `0x00061999`。先选头，再核对表示类型和增益码。[表 7-26](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=102)规定双耳表示隐含立体声布局。当前播放路径只接收普通声道表示。

## 完整混音对象增益

[§7.8.11.22](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=114) 规定对象 256 的增益作用于完整混音的全部波形，含 LFE。同步帧首个元数据采样点按[表 5-3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=40)读取更新标志，省略增益或更新标志为零时取单位值。预测帧继承到下一个同步帧。六位索引按[§5.2.2.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=37)换算成 Q15 线性乘数。码 0 为静音，54 为 23170/32768，60 为单位增益。码 61 至 63 返回 `invalid_ace_object_gain`。

`ooa streams inspect dts-ace` 的 `object_gain` 逐 AU 给出线性乘数。`decode dts-ace` 与 `frame_signal` 交付增益前的 PCM。ABI 1.66 起，非单位值通过[场景输出增益](../HOST_API.md#场景输出增益)交付，唯一表项的 `full_band_channels` 为 `UINT32_MAX`。声道绑定完整时，渲染器在混音后、响度调整和动态范围压缩前应用一次。增益随所交付的 PCM 对齐，跨同步帧的前瞻保留前一帧的值。

两条独立单声道流的元数据 `01 07 40 00 3f 00` 可作两种解释。[普通和分片 MP4 测试](../../tests/dts_ace_mp4.py)用 `udts` 掩码 `0x01800000` 选出后上左右声道和单位增益，用 `0x00000006` 选出前方左右声道和增益 26029/32768。两种解释的原始波形相同。

候选头含[表 7-36](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=120)的渲染例外矩阵（REM）时，[读取器](../../src/dts/uhd_rem.hpp)还核对目标掩码、各全频输入的系数行和随后平滑字段的长度。头部消歧先于[矩阵绑定](#渲染例外矩阵)。例如 `01 05 c2 00 16 f0` 的两种解释都指向前方三声道，一种含带符号的 REM，另一种含响度和增益码 48。即使提供完整来源顺序，仍返回 `unsupported_ace_metadata_prefix`。

## 渲染例外矩阵

ABI 1.67 在完整混音对象 256 上支持 1–4 组候选矩阵。每个矩阵指定目标扬声器和每条全频波形到这些扬声器的有符号或无符号系数。检查工具 `ooa streams inspect dts-ace` 对含矩阵的 AU 报告 `rem_matrix_count` 和 `smoothing_code`。文件解码工具始终输出原始波形。

[表 7-36 和 §7.8.11.30.9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=120)规定按全频波形读取输入行，输出列从目标掩码的低位起展开，同一对左先右后。宿主分别声明来源信号的编码顺序和矩阵行序。

| 顺序 | C 宿主 | Python | 含义 |
| --- | --- | --- | --- |
| 来源信号 | `ace.source_roles` 和 `ace.source_count` | `ace_source_order` | 实际编码顺序，声音身份由码流唯一确定时可省略 |
| 矩阵行 | `OOA_DTS_UHD_BED_MASK_ORDER` | `uhd_bed_order="mask"` | 按表 7-28 从源掩码低位起展开，左右成对，跳过 LFE |

例如 5.1 的编码顺序可以是 LFE、R、C、L、Ls、Rs。选择上述行序时，矩阵五行依次引用 C、L、R、Ls、Rs 的信号 ID。缺少分辨编码顺序的依据时，仍只交付部分绑定的原始波形。

省略矩阵行序时，[绑定器](../../src/api/dts_ace.cpp)在每个同步帧逐一检查候选矩阵。每个矩阵的输入行都相同时，任意重排行序都保持各输入到各输出的系数。省略的系数和显式零等价，非零系数连同符号精确比较。只有一条全频波形的混音自然满足这一条件。仅含 LFE 的混音按表 7-36 省略共享标志和所有输入行。

任一候选矩阵有两行不同，就需要制作记录确认行序。此时省略行序会在绑定阶段返回 `unsupported_ace_rem_row_order`，即使另一组候选可直接使用。LFE 与 LFE2 始终沿独立路径传递。

[§7.8.11.22.2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=114)将完整混音的更新限定在对象起始帧的第一个元数据采样点。每个 AU 的候选覆盖整段 1,024 点。预测帧继承，后续同步帧可重新声明或移除矩阵。

有全频输入时，矩阵需要显式平滑码 0–31。[§7.8.11.23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=114)的缺省系数值待确认，省略平滑参数或选择预设值时返回 `unsupported_ace_rendering_exception`。仅含 LFE 或 LFE2 的混音在[表 7-36](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=120)中有零行全频输入，无系数需要平滑。这两种缺省写法都可解码，检查工具将 `smoothing_code` 报告为 `null`，显式码 0 仍报告为 `0`。

[场景混音](../rendering.md#按布局替换混音)优先匹配目标布局，允许扩展的矩阵还可用于包含全部指定方向的布局。失配时保留声道床。同一声道床连续选中矩阵时，OOA 按信号和目标扬声器保留平滑历史。[同步换布局](#同步换布局)时新床从零起算。每点用 `g = λ × g_prev + (1 − λ) × target` 更新系数，码 0 即时切换。新路径从零开始，旧路径的目标缺省为零。LFE 沿用独立路由。全混音增益在平滑和混音完成后统一施加一次，静音期间仍更新矩阵历史。这是 OOA 的时序约定，商业渲染器的更新行为待独立比对。

[自写信号](../../tests/fixtures/dts_ace_rem.py)覆盖一条全频波形加 LFE 的单行矩阵，以及两种单声道拆分顺序的 5.1 混音。[逐样本测试](../../tests/python_wrapper_tests.py)核对同一列的正负系数跨同步帧平滑切换、显式零与省略零、独立低频路由及候选之间的行序要求。[C 宿主](../../tests/dts_ace_host_tests.c)另检查半包快照、预卷、重置、前瞻期更换候选和取帧后的数据所有权。

## 声道顺序

[表 7-28 和 7-29](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=102)用掩码声明扬声器位置，一个掩码位可代表左右两个扬声器。[表 9-17 和 9-23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=146)规定低频、单声道与立体声流的数量和解码顺序。组成码 10 可显式列出三类流的数量。[§7.8.11.30.9](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=122)的低位优先顺序适用于渲染例外矩阵的混音总线。

OOA 核对低频数与全频波形总数，每条立体声流须能分配到一对完整的左右扬声器。其余位置由独立单声道流承载，可包括同一对的两个成员。默认按编码顺序交付 PCM。低频角色由掩码确定。仅有一条单声道流时可确定其角色。立体声流与掩码中的左右对都只有一组时，可确定这对角色。其余位置在 `coded_speakers` 中为 `null`。

| 声道声明 | 编码组成 | 默认可确定的角色 | 自写码流的编码顺序示例 |
|---|---|---|---|
| 2.0 | 两条单声道 | 无 | `FR,FL` |
| 5.1 | 低频、三条单声道、一条立体声 | LFE | `LFE,Rs,FC,Ls,FL,FR` |
| 5.1.4 | 低频、一条单声道、四条立体声 | LFE、FC | `LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR` |
| 5.1.4 | 低频、三条单声道、三条立体声 | LFE | `LFE,TBR,FC,TBL,Ls,Rs,TFL,TFR,FL,FR` |

`ooa streams inspect dts-ace` 和 `ooa streams decode dts-ace` 接受 `--ace-source-order`。用逗号分隔各编码位置，依次列出低频、独立单声道、每条立体声流的左、右成员。独立单声道按实际顺序列出。确定全部角色后，显式指定顺序的 PCM 按 `declared_speakers` 输出。

[C 接口](../HOST_API.md#dts-uhd-ace-声道混合)使用 `ace.source_roles` 提交同一顺序。缺少完整绑定时，`OOA_DTS_ACE_PARTIAL` 只交付编码平面，`coded_known_mask` 标识已知角色，`scene_bound` 为零。在同一掩码下[换流集并改变分组](#流集切换)要求两种分组都能独立确定同一编码顺序。`dts_reset` 保留现有外部顺序，更新顺序需新建读取器。

后中置高度 `TBC` 位于方位 180°、仰角 45°。下层前方 `BFC`、`BFL`、`BFR` 的方位依次为 0°、+45°、−45°，仰角均为 −30°。这四个角色按[表 B-5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=253)映射到 MP4 中各自的扬声器位。声明层可识别 10.1 和 22.2 预设。上述两种样本条目的 ACE 波形解码均限于最多 9 条全频和 1 条低频。

下例的 5.1 测试流先编码环绕对，后编码前置对。输出顺序为 `FC,FL,FR,Ls,Rs,LFE`。

```sh
ooa streams decode dts-ace surround.dtsx mapped.f32le --ace-source-order LFE,FC,Ls,Rs,FL,FR
```

### 仅含 LFE 的流集

[§9.6.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=148)要求流集至少包含一条波形。组成码 10 可声明一条单通道 LFE 流、零条单声道流和零条立体声流。按表 9-21，同步帧仍携带带宽选择位。值为 0 时，单声道和立体声的带宽各占两位。值为 1 时，带宽按全频流逐条编码，此处直接读 LFE 载荷长度。`inspect` 的 `streams` 为空数组，`lfe_bytes` 给出低频载荷长度。

| 编码角色 | [表 7-28 活动掩码](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=102) | [表 B-5 MP4 掩码](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=253) |
| --- | --- | --- |
| `LFE` | `0x00000008` | `0x00000020` |
| `LFE2` | `0x00001000` | `0x00010000` |

两种声明都交付一个具名 PCM 平面，前瞻为 1,024 个样本。相同流集 ID 连续解码时，新同步帧的低速样本参与前一帧的插值。切换低频身份可在[新流集的同步帧](#同步换布局)重新声明。标准 5.1 目标可直通 `LFE`，`LFE2` 通过 [`--adapt-bed`](../rendering.md#声道床适配) 路由到该目标的唯一低频输出。

### 部分声道提示

从 ABI 1.95 起，编码记录只确认部分位置时，仍给每条信号保留一个位置。命令行把未知位置写成 `_`，C 用 `OOA_DTS_ACE_UNKNOWN_ROLE`，Python 用 `None`。解码器先确定低频，按提示分配独立单声道和立体声流。立体声流中已知一侧就能确定另一侧。独立单声道占用一个成员后，这一对无法再承载立体声流。

在前述 5.1 示例中，第 4 条信号为 `Rs`，可确定第 3 条为 `Ls`。剩下的一对只能是前置左右。两种工具使用各自 `inspect` 输出的角色名。

```sh
ooa streams inspect dts-ace surround.dtsx --ace-source-order _,_,_,Rs,_,_
ooa render surround.dtsx --target 5.1 --output surround.wav \
  --dts-ace-order _,_,_,surround_right,_,_
```

5.1.4 若由一路低频、一条单声道和四条立体声流组成，只需确认三条立体声流各自的一侧。例如 `_,_,TBL,_,_,TFR,Ls,_,_,_` 可以确定 `LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR`。如果只确认前两对，另外两对仍可互换，结果为 `partial`。所有 PCM 平面保留编码顺序，已确定的位置照常写入 `coded_speakers`，剩余位置为 `null`。相互冲突的提示会报错。

### 用参考波形校准声道顺序

已有增益处理前的具名参考 WAVE 时，[离线工具](../../tools/dts_ace_order.py)可以核对未知的编码顺序。参考可只含部分声道，采样率须与解码结果一致。默认要求参考覆盖整段解码输出。以下命令使用三条已知信号校准 5.1.4 测试流。

```sh
python3 tools/dts_ace_order.py ooa input.dtsx reference.wav --reference-order FL,TFR,TBL --atol 1e-6
```

只有片段时，用 `--reference-start` 给出第一份 WAVE 在解码输出中的起始采样。可以重复 `--reference-window 起始采样 顺序 文件` 增加参考，顺序填逗号分隔的角色短名，或填 `mask` 使用 WAVE 自带的声道掩码。起点均从零开始，按所选时间轴的采样帧计数，已扣除指定的预卷。每个片段须非空并完整落在输出内。

```sh
python3 tools/dts_ace_order.py ooa input.dtsx first.wav --reference-start 0 \
    --reference-window 1536 FL,TFL,TBL last.wav --atol 1e-6
```

在[自写的 5.1.4 样例](../../tests/dts_ace.py)中，`first.wav` 用掩码标出 FL、TFL、TBL。两个片段各有 512 帧，分别覆盖 0–511 和 1,536–2,047。每段中有两组相同的立体声信号，单独比较均留下四种合法顺序，只能确认 LFE 和中置。两段中信号相同的组别不同，联合后只剩下 `LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR`。

工具逐样本比较所有参考。同一角色在多份片段中出现时，候选位置须满足每一份参考的误差限。结合流分组和已知角色后，工具把所有候选共有的位置回传解码器，复核整段输出各个 PCM 平面的重排。片段模式下 `reference_windows` 逐项记录 `start_sample`、`frames` 与 `reference_order`。顶层 `frames` 为完整解码长度，`max_abs` 为各角色在所给片段上的最大绝对误差。校准假设这段码流中的编码角色顺序固定，参考证据仅覆盖提供的采样区间。

| 结果 | 退出码 | 可用信息 |
| --- | ---: | --- |
| `verified` | 0 | `ace_source_order` 是唯一顺序，可用于同一段码流 |
| `ambiguous` | 1 | `ace_source_hints` 仅保留所有候选共同的位置，待定位置为 `_`。相同信号、静音和过宽的容差都可能产生多解 |
| `unmatched` | 1 | 当前参考与声道约束没有共同的解 |
| 输入错误 | 2 | 检查声道名、采样率、对齐和输入格式 |

校准时可以用 `--ace-source-order` 传入已有提示。跨次传递的提示仅保留已知槽位。需要联合检查多路约束时，在同一次调用中提供全部参考。解码工具返回角色编号时，报告的 `ace_source_roles` 可直接用于 Python 的 `ace_source_order`。C 宿主将其中的 `null` 换成 `OOA_DTS_ACE_UNKNOWN_ROLE`，保留数组长度。部分绑定可读取编码顺序的 PCM，渲染需要完整绑定。

参考取自剪辑后的 MP4 时，给校准工具和 `ooa streams decode dts-ace` 传入 `--timeline movie`。两者按影片时间轴处理重排、重复和空编辑。默认的 `coded` 按码流顺序读取。非零 `--preroll` 只用于编码时间轴。文件命令的 `--dts-ace-order` 和码流命令的 `--ace-source-order` 都接受长名与短名。

工具读取 RIFF/RF64 的浮点 32 位或整数 16/24/32 位 PCM。WAVE 的侧、后声道分别对应 Lss/Rss、Lsr/Rsr。含 ±110° Ls/Rs 的参考可使用无掩码 WAVE 并显式指定顺序。固定顺序校准的两次解码使用相同的编码参数、`--coded-stream` 与 `--preroll` 设置。

### 联合校准解码配置与声道顺序

当频谱读法和多对扬声器的编码顺序都待确认时，可让[校准工具](../../tools/dts_ace_order.py)用同一份具名参考比较[宿主频谱配置](#宿主频谱配置)。下例选择 MP4 的第二轨。参考 WAVE 包含 FL、FC、TFR、TBL，带有相应的声道掩码。

```sh
python3 tools/dts_ace_order.py ooa programme.mp4 anchors.wav \
  --coded-stream 1 --select-profile --atol 1e-6 > profile.json
```

`--select-profile` 将 `default`、`envelope_v1` 分别与 `uniform11`、`unary21` 组合。已知预测规则时可用 `--ace-prediction` 固定，候选减为两组。各组合的掩蔽、精化、向量分区及长时预测标志由宿主配置确定。逐项指定实验规则时使用普通校准模式。

每个候选从头独立解码，执行相同的声道分组检查和参考片段比对。报告中的 `profile_trials` 列出各组合的结果。频谱载荷解码失败记为 `decode_failed`，附上失败位置和错误码。分段时 `start_sample` 是该段的编码起点，AU 和字节偏移从段首算起。容器或输入错误会终止校准。

| 比对结果 | 顶层 `status` | 退出码 |
|---|---|---|
| 唯一组合满足所有参考，各段声道排列也唯一 | `verified` | 0 |
| 多个组合可行，或某段有多种声道排列 | `ambiguous` | 1 |
| 至少一组解码完成，各组合均无法满足全部约束 | `unmatched` | 1 |
| 每组都在频谱载荷内失败 | `decode_failed` | 2 |

若只有同步 AU，预测规则可能产生相同的波形。两组都符合容差时保留歧义。加一段能区分候选的参考，或依据制作记录指定预测规则。分段校准时，整轨共享预测与频谱配置，各段的源顺序分别求解。

裸流和 MP4 的固定顺序校准得到唯一解时，`file_options` 可直接传给 `ooa inspect` 或 `ooa render`，包含所选轨道、预测、频谱配置与完整源顺序。文件命令按自身的剪辑时间轴渲染。Matroska、依赖外部掩码的裸流及分段校准使用宿主读取器。下文的 `AceRangeReader` 接收 `--per-streamset` 报告。

```python
import json
import subprocess
from pathlib import Path

profile = json.loads(Path("profile.json").read_text())
if "file_options" in profile:
    subprocess.run(["ooa", "render", "programme.mp4", *profile["file_options"],
                    "--target", "5.1.4", "--output", "programme.wav"], check=True)
```

[自写 5.1.4 测试流](../../tests/dts_ace.py)的四个 AU 分别覆盖模型 0 的上升包络、分配曲线预测、模型 4 的配额保持和长窗中心分区。首帧中置的三带配额为 9、15、17 位，末帧的三个中心分区恢复四条等幅谱线。四种配置均能解码，只有 `envelope_v1` 和 `unary21` 的组合符合按加窗余弦和独立计算的参考。[文件测试](../../tests/dts_ace_file_cli.py)用四路参考确定全部四对扬声器，再对照九路全频输出与区间回读。[宿主测试](../../tests/dts_ace_host.py)在第二段更换四对槽位，核对跨段读取。校准结论限于给定候选、参考覆盖及误差限。多对编码顺序仍需外部依据，厂商掩蔽函数与分区规则待独立测量。

### 跨流集校准

[流集切换](#流集切换)时，编码器可以把一对立体声拆成两条独立单声道。制作记录确认每个编码槽位始终对应同一声道时，可用 `--fixed-slots` 联合校准各组。下例按剪辑后的影片时间轴比较前左、前上右和后上左三条参考。

```sh
python3 tools/dts_ace_order.py ooa input.mp4 reference.wav --fixed-slots \
  --coded-stream 1 --timeline movie --reference-order FL,TFR,TBL --atol 1e-6
```

[表 9-23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=149)将立体声流排在所有单声道流之后。若一帧有 $p$ 条立体声流，末尾 $2p$ 个槽位就依次成对。槽位顺序固定时，最大 $p$ 的配对要求包含其余各组的约束。例如 5.1.4 在三对、四对、三对之间切换，四对所在帧要求末八路成对。其余两组的最后六路对应其中后三对。参考波形与来源提示决定各对扬声器的身份。

第一遍调用 `ooa streams decode dts-ace --ace-calibration`，逐槽交付原始 PCM。`binding=calibration`、`speakers=null`，即使给出完整提示也保持编码顺序。`coded_speakers` 只列低频及外部提示。`stereo_stream_counts` 列出整条编码流中出现过的立体声流数，含预卷和影片剪辑区间外的 AU。声道布局、分组与提示仍须相容。

得到唯一解后，工具按该顺序进行常规解码，逐位核对整段 PCM 的重排。多解时返回共同提示供下一轮校准使用，参考互相冲突时返回 `unmatched`。普通解码与宿主仍要求每次换组都能独立确定同一完整排列。

校准结论以固定槽位为前提。立体声流数量与声道掩码只约束分组，参考只验证所覆盖的时间和声道。各段顺序变化时可按下节分别求解。

### 按同步流集分段校准

裸流、Matroska 或 MP4 轨的编码顺序随流集改变时，用 `--per-streamset` 分段校准。下例的 `front.wav` 包含整条流的前左参考。`high.wav` 从第 0 个样本开始，包含前三段的中置、前上右和后上左，结束于高度声道消失的边界。

```sh
python3 tools/dts_ace_order.py ooa programme.dtsx front.wav --reference-order FL \
  --per-streamset --reference-window 0 FC,TFR,TBL high.wav --atol 1e-6 > orders.json
```

工具先用 `ooa streams inspect dts-ace --ace-calibration` 读取每个 AU 的 `streamset_id`。此检查允许不同流集各自声明分组，逐帧检查组成、布局和已知提示的相容性。相邻 ID 不同时新段须从同步 AU 起读。同一 ID 内的同步帧延续窗重叠和低频插值。一个 ID 隔段再现时，按新段独立求解。紧凑头沿用隐含 ID 0。全程使用同一采样率，首个 AU 的编码采样位置为零。手动指定非零预卷和非同步改组使用前述固定顺序模式。

容器输入另加 `--coded-stream N`，普通和分片 MP4 均可使用。以下命令的参考 WAVE 对应第二轨的完整编码时间轴。

```sh
python3 tools/dts_ace_order.py ooa programme.mkv anchors.wav --coded-stream 1 \
  --per-streamset --reference-order FL,FC,TFR,TBL --atol 1e-6 > orders.json
```

- MP4 按样本表或分片的连续解码时间校验每个 AU。各段的首次解码、声道重排复核与宿主回放都保留同步帧的 `udts_channel_mask`，包括能区分两种元数据前缀的轨道声明。
- Matroska 以 AU 首字节所在的 Block 计时。以跨包 AU 的续段开头时，时间戳对应续段之后的下一个 AU 起点。只有续段的 Block 也按这个位置校验。设采样率为 $f$，Block 时间戳为 $t$ 纳秒，编码采样位置为 $s$。各 Block 的 $tf - 10^9s$ 最大值和最小值之差须在一个时间戳刻度乘以 $f$ 以内。轨道采样率冲突或时间戳超差时，分段校准报错。小于时间戳分辨率的缺口仍需外部包序验证。

校准报告用 `coded_stream` 记录所选轨道，`timeline` 默认为 `coded`。各段的 `source_byte_offset` 和 `source_bytes` 按所选轨道的裸流计。每段另存合并物理相邻字节后的 `source_ranges`，每一项为 `[文件字节起点, 字节数]`。按顺序读取这些区间即得到本段的完整载荷。共享前缀可以在不同位置重复引用。

每段至少需要一份有重叠的参考。窗口按整条流的采样位置给出，跨段部分分别比较，所列角色须在重叠的各段均有声明。`--ace-source-order` 的提示适用于所有段。各段编码顺序在段内固定，参考只证明覆盖区间的波形。每段求解后用常规解码器复核 PCM 排列。顶层 `status` 仅在各段均有唯一解时为 `verified`。任一段无法匹配时为 `unmatched`，其余有多解的情况为 `ambiguous`。各段的结论和参考覆盖范围保存在 `segments` 中。

下表为[宿主测试](../../tests/dts_ace_host.py)的四段信号。第二段把一个立体声对拆成两条单声道，第三段恢复四对立体声并更换前方对的编码位置。第四段输出六路源信号。

| `streamset_id` | `source_byte_offset` | `source_bytes` | `start_sample` | `frames` | `ace_source_order` |
| ---: | ---: | ---: | ---: | ---: | --- |
| 0 | 0 | 318 | 0 | 4096 | `LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR` |
| 1 | 318 | 166 | 4096 | 2048 | `LFE,TBR,FC,TBL,Ls,Rs,TFL,TFR,FL,FR` |
| 0 | 484 | 159 | 6144 | 2048 | `LFE,FC,FL,FR,Ls,Rs,TBL,TBR,TFL,TFR` |
| 65576 | 643 | 124 | 8192 | 2048 | `LFE,FC,Ls,Rs,FL,FR` |

宿主按顺序为每段创建读取器，传入该段的 `ace_source_roles`、起始字节与起始采样。下例使用同一份裸流和固定 5.1.4 目标。`lib` 为 [Python Library](../PYTHON.md) 实例。将源码树的 `tools` 目录加入 `PYTHONPATH` 后即可导入[分段渲染函数](../../tools/dts_ace_order.py)。它沿用校准时的分配预测规则和[宿主频谱配置](#宿主频谱配置)，超出宿主配置的实验组合会报错。

```python
import json
from pathlib import Path
from dts_ace_order import render_segments

def render_programme(lib):
    report = json.loads(Path("orders.json").read_text())
    with open("programme.dtsx", "rb") as raw, lib.renderer("5.1.4", sample_rate=report["sample_rate"]) as output:
        yield from render_segments(lib, output, raw, report)
```

每段单独排空最后一个 AU。`access_unit` 从零开始，`start_sample` 和 `source_byte_offset` 保留全局坐标。渲染器在连续采样时钟上处理所有帧。各段的首个交付帧按掩码顺序提供实际角色和坐标。角色或坐标变化且该帧带有[例外矩阵](#渲染例外矩阵)平滑时，函数为该帧的声道床设置 `reset_gain_history`，后续帧从新系数继续。仅编码槽位或流集 ID 改变时，保留原有平滑历史。已确认矩阵行序与活动掩码一致时，可传入 `uhd_bed_order="mask"`。

### 影片剪辑与分段校准

`--per-streamset --timeline movie` 按剪辑后的采样位置接收具名参考，仍按编码先后为每个流集分别求解。两个时间轴都从零开始。参考在渲染增益、声床适配与双耳滤波之前取得。下例中首个 WAVE 覆盖完整影片，第二个 WAVE 为影片中被整段剪去的流集提供编码位置 4,160 起的参考。

```sh
python3 tools/dts_ace_order.py ooa programme.mp4 movie.wav --coded-stream 1 \
  --per-streamset --timeline movie --reference-order FL,FC,TFR,TBL \
  --coded-reference-window 4160 mask middle.wav --atol 1e-6 > movie.json
```

- 普通及分片 MP4 沿用[原生 PCM 编辑表](../../src/container/pcm_edits.hpp)，可重复、交叠、重排和插入空段。每次引用同一段编码采样时，共用该段的角色顺序，所有参考都参与比对。参考覆盖空段时，`gap_max_abs` 记录对应样本的最大绝对值，超过 `--atol` 时整份报告为 `unmatched`。空段只检验静音。
- Matroska 的 `CodecDelay` 从编码起点裁去。`DiscardPadding` 为正时裁 Block 尾部，为负时裁头部。两项分别按采样率换算到最近的整数样本，半点向远离零的方向取整，重叠部分只裁一次。每个 Block 以其中起始的全部 AU 计算采样数，含所有 lace。仅含续段的 Block 带有非零裁剪量、裁剪超过 Block 长度或整轨裁空时，影片时间轴报错。
- `--reference-start` 和 `--reference-window` 均按影片时钟计。`--coded-reference-window` 可重复填写，按编码时钟补充独立片段。每个流集都需要参考，包括可能影响滤波历史的隐藏段。报告的 `frames` 为影片长度，`coded_frames` 为完整编码长度，`movie_cuts` 沿用检查命令的区间表。`segments` 和 `reference_windows` 内的 `start_sample` 始终为编码位置，影片参考另记 `movie_start`。

已有同轨的 `coded` 分段校准报告时，`movie_report` 可重新读取容器索引，复用各段的具名顺序。宿主负责确认编码载荷与校准时一致。函数核对流集、布局、掩码、采样和物理字节范围，允许在原位更新编辑表。重封装改变物理范围后须重新校准。已有 `movie.json` 时可直接交给 `AceRangeReader`。

```python
import json
from pathlib import Path
from dts_ace_order import AceRangeReader, movie_report

def render_movie(lib):
    source = Path("programme.mp4")
    coded = json.loads(Path("coded.json").read_text())
    movie = movie_report("ooa", source, coded)
    with source.open("rb") as raw, AceRangeReader(lib, "5.1.4", raw, movie) as audio:
        yield from audio.read(0, audio.frames)
```

### 从校准结果读取区间

同一工具中的 `AceRangeReader` 按需读取已校准的裸流或容器轨道。它和 `render_segments` 都接收校准时使用的原始文件，容器输入直接打开 MP4 或 Matroska 文件。宿主保管校准报告及其对应的原始文件，读取期间保持两者内容固定。报告和各段都须为 `verified`，每个槽位都有具名角色。下例先读节目的最后 137 个采样，再读跨越首个切点的 200 个采样，最后返回开头。

```python
import json
from pathlib import Path
from dts_ace_order import AceRangeReader

def extract(lib):
    report = json.loads(Path("orders.json").read_text())
    with open("programme.dtsx", "rb") as raw, AceRangeReader(lib, "5.1.4", raw, report) as audio:
        cut = report["segments"][1]["start_sample"]
        for start, count in ((audio.frames - 137, 137), (cut - 73, 200), (0, 512)):
            yield from audio.read(start, count)
```

`read(start, count)` 使用报告选定的时间轴，区间为 `[start, start + count)`，须非空且落在节目内。`render_segments` 用于完整编码时间轴。读取影片区间时，读取器先按编码时钟建立合成和滤波历史，补偿延迟后再裁取并重排。空段按需输出静音。每次读完或关闭迭代器后再提交下一个区间。返回的 `RenderedBlock` 已裁到所需长度，`start_sample` 保留所选时间轴的坐标，`planes` 按 `audio.speakers` 排列。扬声器目标可传 `adapt_bed=True`，已确认的矩阵行序可用 `uhd_bed_order="mask"`。48 kHz 的 `"binaural"` 目标按左耳、右耳交付，末段从排空输出中取足请求的样本。

扬声器渲染可从目标段的同步 AU 直接进入。若上段末帧含候选矩阵、本段首帧启用矩阵平滑且声道声明相同，校准工具记录 `rem_continuation=true`。读取器沿这些相邻段回溯到可独立进入的位置，再逐 AU 解码并渲染预卷。具体矩阵由目标布局决定。同一 ID 内的同步帧保留合成历史。双耳滤波可跨越换床，因此双耳目标及缺少该字段的旧报告从节目起点建立历史。

读取器沿实际访问路径等距保存解码器和渲染器的快照，默认最多 32 份，`max_checkpoints=0` 时每次从上述起点重新预卷。快照保留待交付 AU、未消费的字节、矩阵系数和滤波历史。再次读取时可从区间起点之前或恰好位于起点的最近快照继续。首个请求落在长段尾部时，预卷可覆盖整个段。输入以至多 64 KiB 分块读取，每块限于所在段的单个物理区间。快照按裸流偏移恢复，再映射到文件位置。索引和快照的生命周期由 `with` 管理。此接口适用于宿主工作线程，固定顺序的 C++ 宿主见[按区间读取](#按区间读取)。

## 长时预测标志

`ooa streams decode dts-ace` 的 `--ace-lts-flag` 单独选择长时预测系数的标志读法。它作用于当前帧和前一帧均启用了长时预测的预测流。绝对延迟、差分延迟、位分配参数和解码器的预卷行为均沿用原有规则。

| 选项 | 标志为 0 | 标志为 1 |
| --- | --- | --- |
| `reuse`（默认） | 读取滤波器索引 | 复用上次系数 |
| `change`（[表 9-41](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=162)） | 复用上次系数 | 读取滤波器索引 |

选项在同一解码任务内固定。C 宿主和文件渲染器使用 `reuse`。在 AndroidX 样本上，`uniform11` 配合两种读法均读完 234 个 AU。改用 `change` 后，剩余非零整字节的流从 21 条增至 155 条，首轮超支从 208 条增至 232 条。`unary21` 配合 `change` 在 AU 156 的差分码处报错。

长时预测字段位于每条流载荷的开头，延迟差分在标志之前读出，因此两种读法得到相同的延迟序列，只有滤波器行号和之后的读指针不同。AndroidX 样本的 1,170 条全频流中，295 条读到该标志，其中 255 条为 1。按 `reuse`，标志为 0 的 40 次都读出与上一帧不同的行号。按 `change`，标志为 1 的 255 次中有 96 次读出与上一帧相同的行号，等于多花 4–5 位重发原值。`change` 下的 PCM 峰值达到 10¹² 量级，`reuse` 下各平面不超过 1.33。

启用长时预测时，相同流集 ID 的同步帧读取绝对延迟并保留合成历史。[表 9-38](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=160) 对前一帧无条件调用长时合成，[表 9-122](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=212) 用前一帧的延迟和系数做 102 点交叉淡化，并从此前 1,024 个已重建样本预测。[自写码流](../../tests/dts_ace.py)在同步帧前后各放一段只有预测的帧：连续解码时同步帧输出前一帧信号的回声，从同步帧单独解码则为零，两者从预测完全淡出后的那一帧起逐样本相同。在 AndroidX 样本上从 AU 93 单独解码，第二个输出帧起与整轨相同。AU 186 启用了延迟 17 的预测，从 AU 187 单独解码时前三个输出帧与整轨相差，最大差值依次约为峰值的 1.6×10⁻⁴、2.6×10⁻⁷ 和 8×10⁻¹²。需要逐样本一致时，应从更早的同步帧预卷。

## 位分配预测

`decode dts-ace` 默认按 [表 9-56](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=170)读取 11 个符号的均匀码（`uniform11`）。`--ace-prediction unary21` 仅改变预测帧的曲线参数。它将截断一元码解出的差值围绕上帧参数作中心映射，覆盖表 9-62 的 21 档斜率。第 21 个符号由连续 20 个零组成。同步帧仍按表 9-56 读取，两种模式都由调用方选择，解码过程中保持固定。

`unary21` 是从外部测试流推导的实验规则。按 AU 从 0 计数，在 AU 138 与 185，两个相邻立体声流的分配模型不同，曲线参数位置均有连续 20 个零。按此规则定位后，两组事件中各自的前 16 个显式调整步数逐一相同。该样本覆盖模型 0、1、2 和 4。模型 3、5 的跨帧验证来自自写码流，外部互通仍待验证。

按[表 9-52 至 9-69](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=166)，模型 3 用本帧的初始频带能量构造参考曲线，再解码带符号的步数。模型 4 从上帧首轮精化前的预算恢复差分，并将下次预测的斜率索引重置为 10。模型 5 支持直接从零编码，以及在基础曲线上作模加法。三带[位串测试](../../tests/dts_ace_allocation_tests.cpp)覆盖 3→5→4→3 的切换、量化回绕及上下界的中心映射。

## 首轮精化

`ooa streams decode dts-ace` 可用 `--ace-refinement` 比较三种位宽计算规则。此选项与 `--ace-prediction` 独立，整条流使用固定组合。C 接口、Python 和文件渲染默认使用 `per-band`，[`envelope_v1`](#宿主频谱配置) 使用 `per-bin-tail`。

```sh
ooa streams decode dts-ace input.dtsx audio.f32le --ace-refinement per-bin-tail
```

对一个已编码频带，令 `q` 为精化前配额，`N` 为每声道频点数乘流内声道数，`v = q/N + delta`。`delta` 和 `boost` 分别来自[表 10-4、10-5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=221)和[表 10-11](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=225)。按下表给 `v` 加上增量，取最近整数，半位向上，再限制到 0 至 `min(8, floor(q/流内声道数))`。每个有效声道各读一次该位宽的精化码。

| 规则 | v < 2 | 2 ≤ v < 3 | v ≥ 3 | 末尾未编码频带每有效声道的首轮位数 |
|---|---|---|---|---|
| `per-band` | 4 × boost / N | boost / N | 0 | 0 |
| `per-bin` | 2 × boost | boost | 0 | 0 |
| `per-bin-tail` | 2 × boost | boost | 0 | 1 |

[表 9-70 至 9-72](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=178)的伪代码在整带预算上应用增量，低档连续乘两次 2。`per-bin` 按每频点应用一次乘数。[表 9-38](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=159)提到每个有效频带的保证配额，[表 9-62、9-68](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=174)只给编码频带赋值。`per-bin-tail` 将保证配额扩展到未编码尾带，搜索基础曲线前先扣除这部分预算。整条流的编码频带数为零时，三种读法都按表 9-52 处理，余量足够时每个有效频带每有效声道读一位。

**单侧编码。** [表 9-70](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=179)用流内声道数计算编码带的精化上限。[表 9-52](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=168)和表 9-72 按有效声道数扣位和读取。仅编码左路或右路的立体声流，第 17 带每路 80 个频点，`N=160`，`delta=0.5`。若 `q=1`，三种规则的上限均为 0，这一位留给频谱结算。若 `q=2`，首轮只读有效侧的一位。表 9-38 提到的保证配额在编码带仍受表 9-70 的上限约束。未编码尾带的分配规则见上表。

两种实验规则的[分段证据](#用左右精化码定位频谱起点)来自 48 kHz 立体声流。AndroidX 整文件使用 `unary21` 搭配任一实验规则时，`peak` 在 AU 166 停止，`envelope` 可读完全部 234 个 AU。

## 掩蔽估算

[表 9-63](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=175)给出了从突出量到预算增量的换算与限幅，原文中 `compute_unmasked_levels` 的具体算法待确认。`ooa streams decode dts-ace` 用 `--ace-masking` 比较两种 OOA 估算。选项对整条流固定，直接作用于模型 0、2 和 3，后续差分预测沿用相应配额。C、Python 和 `ooa` 文件渲染默认使用 `peak`，也可选择[实验配置 `envelope_v1`](#宿主频谱配置)。

```sh
ooa streams decode dts-ace input.dtsx audio.f32le --ace-masking envelope \
  --ace-prediction unary21 --ace-refinement per-bin-tail --ace-partition centered
```

每个有效声道独立计算。设第 i 带每声道有 Nᵢ 个频点，对数均方根 Rᵢ 等于首轮精化前的 lognorm 减去 `round(16 × log₂ Nᵢ) / 32`。

| 估算 | 参考电平 | 突出量 |
|---|---|---|
| `peak` | 左右邻带中较高的 R，端点取唯一邻带 | Rᵢ 高出参考的部分 |
| `envelope` | 令 Lᵢ = max(0, Rᵢ)，E₀ = L₀。按升频顺序取 Eᵢ = Lᵢ + (Eᵢ₋₁ − Lᵢ) × (5/8)^(Nᵢ/8) | max(0, Lᵢ − Eᵢ) |

包络每个 AU 从首带重新起算，每八个频点更新一次，允许连续上升的相邻频带同时增加预算。5/8 选自同一 AndroidX 样本上的衰减系数对照。该样本用于验证读码和复现，跨编码器精度仍需独立样本。

[分配器](../../src/dts/ace_allocation.cpp)取各有效声道的最大突出量，乘以 Nᵢ 和流内声道总数，逐带取整并限制到各自的配额上限。若总增量超过 `max(0, floor((载荷位数 − 60) / 2))`，按比例缩减后逐带向下取整。模型 2 再扣除适用的量化步长。掩蔽估算采用各带的实际宽度，向量分区沿用[表 10-4 和 10-5](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=221)的原始对数值。

### 16 频点的向量分区

44.1 kHz 第 6–10 带各有 16 个频点。表 10-5 中的 `log_band_size` 依次为 3、4、4、5、5，其中三项与 $\log_2 16 = 4$ 有差异。48 kHz 第 8–10 带同宽，表 10-4 三项均为 4。[自写码流](../../tests/dts_ace.py)用模型 5 直接指定配额，按默认 `joint` 规则检查[表 9-95](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=195)的量化级数及其对 PCM 的影响。

| `log_band_size` | 12 位中侧分区的量化级数 | 码字 `011111100101` 消耗的频谱位数 | 45 位单声道带内分区的量化级数 |
| --- | --- | --- | --- |
| 3 | 2 | 11 | 12 |
| 4 | 4 | 12 | 16 |
| 5 | 6 | 8 | 22 |

单声道使用各自的中点码。三组均消耗 37 位，两个半带在相对频点 0 和 8 上各恢复一条等幅反极性谱线。测试按完整加窗余弦和逐样本核对输出。仅凭耗位相同无法判定谱线是否正确。发行码流中编码器采用的对数值仍待独立参考核对。

## 实验性解码规则

- [流头与布局](../../src/dts/ace.cpp)支持每帧单个流集、[流集切换](#流集切换)、[同步换布局](#同步换布局)及[完整混音对象增益](#完整混音对象增益)。每条流在自己的字节范围内解析。
- [频谱头和精化](../../src/dts/ace_stream.cpp)按 17、19、21 或 22 个频带处理。表 9-41 的直接延迟采用 1,020 个符号加 3，预测位 1 复用系数。表 9-46 的频率预测项跨带累积。流间噪声使用不同的确定性种子。
- [频带分配](../../src/dts/ace_allocation.cpp)使用[掩蔽估算](#掩蔽估算)与码流给出的调整量。表 9-57 的步数上限用每带最大预算除以量化步长向上取整。预算偏差会改变向量边界和音色。
- [首轮精化](../../src/dts/ace_stream.cpp)按表 9-70 用流内全部声道的总频点数计算每频点预算，按表 9-52 和 9-72 仅为实际编码的声道扣除并读取精化位。仅左或仅右的立体声首带按 16 个频点计算，每次读取一个精化索引。
- [立体声与量化](../../src/dts/ace_bands.cpp)使用左右分离或中侧编码。中侧单分量带数允许 0 至有效频带数，全部为单分量时省略其余频带的选择位。单分量采用一位选择侧或中。双分量按和差变换逐路归一。[向量解码器](../../src/dts/ace_vq.cpp)使用递归分区和无符号金字塔索引，镜像表 10-19 的半表，按有效符号数量读取正负号。
- **中侧相消。** 两个分量的增益和谱线均为 float32。解码器用 float64 精确表示两个乘积，求和与差后再转回 float32。这样在相同或反相的等能向量相消时，逐路归一会保留零向量。若只对其中一项做融合乘加，另一项的舍入误差可能被放大至整带电平。
- **单侧空分区。** 对于带内递归分区，两个子向量都分到非零增益时，较小的一侧可能在位数结算后仍无可用脉冲。关闭频谱补洞且仅一侧有谱形时，OOA 在本层用父增益归一该侧，保持上层各分区的能量比。两侧均空时保留零向量。两侧均有谱形时保留分配的增益。[表 9-92](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=192)和表 9-110 对零范数下的处理缺少明确规则，此处采用 OOA 的局部能量恢复约定。
- [时域合成](../../src/dts/ace_synthesis.cpp)以 KISS FFT 计算 DCT-IV。表 9-114 的反序作用在时域输出。反转输入会把低频搬到高频。用独立的 2,048 点加窗 MDCT 分析 500 Hz 和 1,250 Hz 叠加信号，时间反序的往返信噪比超过 120 dB。这一对照只衡量变换本身。
- [低频合成](../../src/dts/ace_lfe.cpp)对每帧 16 个低速样本解码，用表 10-20 的半核镜像成 1,024 抽头并作 64 倍插值。表 9-31 缺少预测量化系数值。实验模型将非零有符号码的幅度加 0.5、除以 32，取双曲正切并舍入至 Q16，恢复符号后递推二阶预测系数。

## 同步头与去加重

[ETSI TS 103 491 §9.4.3.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=142) 的正文在同步标志后写有一位保留零，表 9-8 则直接进入去加重字段。读取器先核对表 9-8 的前缀。该前缀不成立时，显式单流集还可采用带保留零的写法。紧凑 TS 仍用原有双标记。

带保留零的同步头在启用和关闭去加重时分别以 `1001R0`、`10101R0` 开始，`R` 为采样率位。按表 9-8 读取前者会遇到保留帧长，后者会得到缺少末标记的紧凑头。两种解释可在频谱载荷前区分。采样率须符合 FTOC，预测帧沿用当前配置。[波形测试](../../tests/dts_ace.py)核对两种时钟下的预测延续和填充，[区间测试](../../tests/dts_ace_file_cli.py)覆盖跨同步帧的去加重切换。带保留零的输入由合成信号验证。

## 流集切换

[表 4-2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=32)和 [§7.8.11.7](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=97)规定完整混音对象 256 选择索引 0 的流集。索引表示帧内位置，`streamset_id` 标识跨帧关联。[表 9-15](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=145)和[表 9-23](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=149)规定非同步帧只在紧邻的前一帧中查找相同 ID。单流集数量码为 0，填充标志后的 `streamset_id` 按[表 8-16](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=130)读取，范围为 0–65,576。

| 与上一 AU 的关系 | 组成、带宽及频谱 | 呈现元数据 | 波形合成 |
| --- | --- | --- | --- |
| 同 ID，非同步帧 | 继承组成与带宽，按预测语法解码 | 继承 | 连续 |
| 同 ID，同步帧 | 读取组成与带宽，按独立语法解码 | 重新读取 | 连续 |
| 换 ID，非同步帧 | 读取组成与带宽，按独立语法解码 | 继承 | 分段 |
| 换 ID，同步帧 | 读取组成与带宽，按独立语法解码 | 重新读取 | 分段 |

OOA 在显式 ID 改变时将两组波形独立合成后顺序交付。旧集按[末帧](#码流工具)规则完成全频窗重叠和低频插值，新集从初始状态建立长时预测、去加重和低频历史。早先的 ID 间隔若干帧后再次出现时也按新集处理。每个 AU 仍交付 1,024 个样本，前瞻保持一个 AU。声道布局保持一致时，[例外矩阵](#渲染例外矩阵)的平滑跟随呈现时钟。分段处的波形衔接是 OOA 的实验约定，厂商输出待比对。

裸流若整帧丢失，后续非同步帧可能仍能独立解出新流集，呈现元数据却来自错误的前驱。缺少外部时序时，这段字节也可能是合法的连续输入。宿主检测到包序或时间戳中断时，应重置读取器，从下一同步帧恢复。

[§3.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=25) 将流组成固定在单个流集内。OOA 在采样率、声道布局和编码顺序固定时，允许显式 ID 切换伴随独立单声道与立体声重新编组。同步帧读取新的活动掩码，非同步帧沿用最近的掩码。解码器用同一组[来源提示](#部分声道提示)分别求解前后两种分组。两边的完整排列都唯一且相同，才能继续交付。相邻帧同 ID 改组、换组后身份有歧义或排列改变均返回 `unsupported_ace_format_change`。

例如 5.1 的编码顺序为 `LFE,FC,Ls,Rs,FL,FR`。首个流集含一条全频单声道和两条立体声流。提示 `_,_,Ls,_,_,_` 确定环绕对，其余位置可推得。下个流集将环绕对拆成独立单声道后，`FC` 和 `Rs` 仍可互换。补充为 `_,FC,Ls,_,_,_` 后可唯一确定两种分组的全部位置。

实测 TS 另有两个一位标记均为 1 的紧凑形式，OOA 将其视为 ID 0，填充长度存于尾段首部且计入尾段总长。两种头部形式只能在同步帧切换，涉及显式非零 ID 时返回 `unsupported_ace_streamset_change`。多流集同帧合并待验证。

### 同步换布局

[§6.4.6.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=54)将完整混音的元数据放在同步帧。[表 7-26 至 7-28](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=100)给出该帧的声道活动掩码。裸流在同一同步点显式更换 `streamset_id` 和活动掩码时，OOA 将新流集作为独立声道床接入连续时间线。新旧流集可有不同的全频声道数、分组和低频身份。采样率保持固定。

- C 与 Python 读取器按交付的 AU 提供声道数、声明布局、编码角色、PCM 和矩阵。收到新同步帧时先交付旧床的尾窗及旧元数据。下一次输出或末帧排空才交付新床。新床首帧选用非零矩阵平滑码时，`reset_gain_history` 为 1。场景重建时须[保留该字段](../HOST_API.md#按布局替换混音)。
- 各床分别按同一组来源提示求解。只有完整绑定的帧可以渲染。仍有歧义时，`partial` 只提供该帧的编码平面与已知角色。提示数组的长度须与每一床的信号总数相符。声道数会改变的流使用 `source_count=0`，由每一床自身的声明和流组成确定身份。
- `ooa render` 保持目标布局固定，区间读取恢复对应的源床。`ooa streams inspect dts-ace` 按同步帧列出源布局。`ooa streams decode dts-ace` 导出固定布局的交织 PCM，遇到布局变化返回 `unsupported_ace_format_change`。同一 ID 的布局变化在包检查阶段返回 `unsupported_ace_format_change`，包括角色名称相同、仰角从 45° 变为 60° 的情况。需要锁定输入时，设置 `OOA_DTS_ACE_CHANNEL_MASK` 或 Python 的 `ace_channel_mask`。MP4 读取器按 `udts` 锁定每个同步帧的身份与高度。

例如，三个流集的活动掩码依次为 `0x000f`、`0x002b`、`0x800b`，每组均含 LFE、中置和两对立体声。制作记录确认第一对是前方左右声道后，第二对依次只能是环绕、前上和后上。可将三段渲染到同一组 5.1.4 扬声器。

```sh
ooa render programme.dtsx --dts-native-ace --dts-ace-order _,_,front_left,_,_,_ \
  --target 5.1.4 --output programme.wav
```

[文件测试](../../tests/dts_ace_file_cli.py)逐样本核对上述三段全频输出、静音位置及换床时的立体声矩阵平滑，并倒序读取跨界区间。[宿主测试](../../tests/dts_ace_host.py)覆盖立体声、单路 LFE、中置和立体声之间的切换，包括预卷、半包快照和末帧排空。分段和增益历史规则属于 OOA 的实验约定，厂商输出待独立比对。

## 帧边界与时间

`ooa streams inspect dts-uhd`、`dts-ace` 与 `dts-uhd-sync` 在 FTOC 明确传送时间码时输出 `time_code`，保留 36 位整数值，包括零。预测帧沿用音频时钟，省略此字段。[ETSI TS 103 491 §6.4.6.7](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=55) 将时间码关联到编码帧首比特送入解码器的时刻。应用可按来源的时基和回绕规则核对同步点。PCM 的 `start_sample` 仍按已解码的帧推进。

[宿主帧时钟](../HOST_API.md#dts-uhd-帧时钟)同时提供定位点和解码后 AU 的时序。ACE 预读和 XLL 峰值缓冲期间，时间码随物理 AU 交付。

[TS 103 491 `3.4、`4.3.3.2、`6.3.7](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf)允许按块边界跳过字节对齐和元数据保留位。OOA 跳过 ACE 长度字段与第一个按字节提取的载荷之间的对齐位。各流长度、显式填充长度与块大小仍须一致。元数据在声明完整后按 FTOC 进入下一块，保留位可为非零值。

四个零标志的兼容前缀可能与短头重合。矩阵与普通声道两种表示同时成立时，读取器要求唯一解释。无内联响度的单声道零前缀沿用长头优先规则。显式增益与高位布局索引重合时，预设 8–13 要求多声道，索引 14、15 则分别要求 16、32 位掩码。能容纳完整掩码时按掩码解析并验证，防止把单个后上或下层扬声器误作前中置。截断的必需字段仍报错。

[实现](../../src/dts/uhd.cpp)按 [§6.4 表 6-11、6-12 和 6-20](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=52) 读取当前位置的帧目录。帧长等于三段长度之和，载荷内的同步字节按原段计数。

| 字段 | 同步帧 | 预测帧 |
| --- | --- | --- |
| 同步字 | `40411BF2` | `71C442E8` |
| FTOC 长度 | 包含同步字和末尾 CRC-16 | 包含同步字，省略 CRC |
| 元数据 | 1 块，长度由目录给出 | 0 块 |
| 音频 | 读块类型和长度 | 继承类型，重新读长度 |
| 时钟 | 读采样率、帧周期和可选的 36 位时间码 | 沿用同步帧的时钟 |

同步帧从同步字到 FTOC 末尾按最高位优先计算 CRC-16，多项式为 `0x1021`，初值为 `0xffff`，含校验字的余数应为零。导航字段的读取范围止于 CRC 之前。表 6-11 将峰值码率平滑参数列为 XLL 参数。对单 ACE 块，若长度字段正好抵达 CRC，检查器在此结束导航。若仍有位可读且平滑标志为 1，返回 `unsupported_dts_uhd_pbr`。其余保留位与对齐位计入 CRC。

长度采用 [§5.2.3.1 的分段变长码](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=39)。FTOC、单个元数据块、单个音频块的语法上限分别为 5,408、32,767、65,535 字节，单帧最多请求 103,710 字节。按 [§9.4.1 的 ACE 时钟约束](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=141)，本模块接受 44,100 或 48,000 Hz，同一流采样率恒定，每帧 1,024 个标称样本。附录 F.2.3 对 MP4 样本条目另有 48,000 Hz 和 `MaxPayloadCode=0` 等约束。

## 增量读取

库内调用方为每条流创建一个 [`DtsUhdProbe`](../../include/ooa/dts_uhd_probe.hpp)，从已知帧边界调用 `probe_frame(bytes, at_end)`。单独检查一个同步帧可用 `probe_dts_uhd_frame`。

- `need_more` 保留前缀，补足至 `required_bytes` 后重试。跨帧状态保持原值。
- `frame_ready` 交付一帧，按 `consumed_bytes` 前移。只有这个状态消费输入。
- 最终输入设置 `at_end=true`。空输入返回 `end`，残缺帧返回 `error`。流结束、解析错误或主动 `reset()` 后需从同步帧开始。

## 按区间读取

启用 ACE 解码和场景渲染后，C++20 宿主可为完整绑定的混音建立[随机访问索引](../HOST_API.md#dts-uhd-随机访问)。1.80 的索引头文件使用 ABI 1.23 起的读取器快照和可复制的渲染器，按[声道顺序](#声道顺序)设置来源。完整混音对象增益要求 ABI 1.66，REM 要求 ABI 1.67，候选矩阵有不同输入行时需指定[矩阵行序](#渲染例外矩阵)。

```cpp
ooa_dts_config reader{};
reader.struct_size = sizeof(reader);
reader.presentation = OOA_DTS_NATIVE_ACE_V1;
reader.input_mode = OOA_ACCESS_UNIT;
ooa::DtsUhdSeekIndex index(render_config, reader, 24000, 128);
for (const auto& au : track) index.append(au.file_offset, au.bytes);
index.finish();
index.read(start, count, epoch, read_at, visit);
```

[窗重叠](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=205)与[低频插值](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=219)需要下一帧。首个正式 AU 的 `append` 返回零计数，后续每次交付前一个 AU 的 1,024 个样本。可读前缀按实际交付量计算。最后一个 AU 在 `finish` 交付。容器校验回调应同时传给 `append` 和 `finish`，按 `frame.access_unit` 查找对应包。`last_uhd_info()` 保留最近交付的元数据。

检查点记录输出位置。除原点外，快照已包含该位置待交付的 AU，`read_at` 从后继包复读。宿主按回调收到的文件偏移提供完整包。`preroll` 只预热解码器，正式区间从第一包的 PCM 起点计数。[C++ 宿主测试](../../tests/dts_uhd_seek_host.cpp)核对跨同步帧的静音与恢复、末帧响度更新、单包排空和校验失败后的可读前缀。48 kHz 双耳索引可在首次 `append` 前[提交头姿轨迹](../HOST_API.md#双耳头姿快照)。轨迹对应解码样本时钟，预卷与 ACE 前瞻均保持该起点。

## 离线验证

[`ooa.dts_uhd`](../../tests/dts_uhd_tests.cpp) 使用自写 FTOC 和占位载荷，覆盖四档变长码、时间码、逐字节截断、CRC 损坏、嵌入同步字、跨帧继承与重置。

外部对照使用 AndroidX Media 的 [TS 样本](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/media/ts/sample_dts_uhd.ts) 和[逐帧记录](https://github.com/androidx/media/blob/8c6678b657ede1e7883fc164ef73ed483c7796c3/libraries/test_data/src/test/assets/extractordumps/ts/sample_dts_uhd.ts.0.dump)。提取出的 179,682 字节裸流共 234 帧，3 个同步帧的 11 字节 FTOC 均在音频块长度字段后直接进入 CRC。231 个预测帧中，27 个 FTOC 长 6 字节，204 个长 7 字节。逐帧长度、同步标志与 Java `Arrays.hashCode(byte[])` 均吻合。按 48,000 Hz 累计的帧起点向下取整到微秒后与参考逐帧相同。此对照验证分帧与标称时间，PCM 和声道身份需单独验证。

[自写音频测试](../../tests/dts_ace.py)使用单带及多带脉冲、独立左右向量和低频直流，按完整 2N 窗余弦和计算参考 PCM。覆盖 44.1/48 kHz、1/2/6/8/9/10 路、预卷、尾窗、两种填充、几何变化与错误回滚。单独的[合成测试](../../tests/dts_ace_synthesis_tests.cpp)覆盖长短窗切换和长时预测。

- [单路低频测试](../../tests/dts_ace_lfe_tests.cpp)将低速信号插零后与完整滤波器卷积，逐点核对二阶预测、跨同步帧插值和末帧排空。[宿主测试](../../tests/dts_ace_host.py)在第二个同步字前丢弃一字节，定位并重置后比对后续 2,048 点。[分片 MP4 测试](../../tests/dts_ace_file_cli.py)核对两种低频身份在 5.1 目标上的独立路由、零行 REM 和跨帧区间读取。
- 立体声信号分别使用流集 ID 1、10、65,536 和 65,576，核对两组同步帧与预测帧的逐样本输出及三个预卷位置。C 宿主还将 ID 65,576 的 5.1 信号与 ID 0 的同载荷输出逐样本比较，覆盖半包快照、声道绑定和末帧排空。
- [流集切换](#流集切换)在 44.1 和 48 kHz 下均用五段双声道信号对照独立加窗余弦和。另以单声道预测回声和[低频卷积](../../tests/dts_ace_lfe_tests.cpp)核对两侧历史隔离。[分片 MP4 测试](../../tests/dts_ace_file_cli.py)在非同步帧更换 5.1 流集，按连续四帧的平滑公式核对立体声混音及跨边界区间读取。
- 2.0、5.1、7.1 和 5.1.4 的自写流在 ID 0→1→0 之间把一条立体声流拆为两条独立单声道再合回。按每段的完整 2N 窗余弦和逐路核对全频 PCM、同步与非同步切换、五处预卷。[宿主测试](../../tests/dts_ace_host.py)另用各段单独解码的六路 PCM 核对低频尾段、克隆与重置。[分片 MP4 测试](../../tests/dts_ace_file_cli.py)覆盖倒序跨界、重复读取和提示不足时的索引失败。
- 44.1 kHz 模型 3 信号在第 48 位开始传送频谱，11 个频带的初始预算为 `7,6,5,5,4,3,6,5,6,1,1`，逐带结算后使用 47 位编码 8 条谱线，最后一位精化首带。此向量验证 OOA 的掩蔽公式。
- 19 带立体声按仅左、仅右交替，每侧各用一个同步 AU 和一个预测 AU。模型 5 在第 16、17、18 带分别设置边界配额，核对首带脉冲的频点、极性和跨帧电平。另取第 17、18 带配额 1、4 位，其余各带为零。同步帧的频谱从流内第 80 位开始（从零计），余额为 4 位，第 17 带分得其中 2 位。单脉冲索引 79 和符号用满最后 8 位。44.1 和 48 kHz 的脉冲分别位于频点 447 和 415，逐点核对完整 PCM 和三个预卷位置。
- 8.1 信号含一路低频、两条单声道和三对立体声。后中置按模型 5→3→4→5 切换，四个 AU 的脉冲分别从流内第 52、36、36、44 位开始（从零起算），频点为 1、3、5、7。默认仅低频已绑定。指定制作顺序后逐声道核对排列，C11 宿主按交付的 AU 核对模型和预算差额。
- 自写 5.1.4 的四对立体声各编码两个频带。同步 AU 分别使用模型 1、0、2、3，随后三个 AU 交错使用模型 4 和 5。首带预算在 14 与 20 位之间切换，次带固定 12 位。逐路累加两条谱线的加窗余弦，核对 8 路共 32,768 个样本及三处预卷。同步调整编码顺序和外部来源记录后，四对声道的 24 种排列都还原出相同的十路 PCM。该对照验证 OOA 的掩蔽估算、逐流预测和显式绑定。发行流的实际编码顺序仍需独立参照。
- 另一组 48 kHz 5.1.4 的四对立体声使用模型 5，直接给第 17 带 33 位。首轮精化占两位，中侧分区的等能索引占三位，两个 80 维向量各分到 14 位。前两对各有一路完全相消。后两对把侧分量的第二条谱线从频点 337 移到 338，左右各保留两条或三条谱线。[波形测试](../../tests/dts_ace.py)按加窗余弦和核对全部八路，覆盖同相和反相。
- 2.0、5.1 和 5.1.4 的显式组成使用两条独立单声道传送同一对左右信号。右、左两路脉冲在同步 AU 分别位于频点 7、1，下一 AU 移至 2、6 并反转极性。逐路核对全频 PCM、外部映射、预卷和末尾排空。5.1 的同一组位串可按两种外部记录把立体声流指派给前置或环绕，默认只绑定低频。

```sh
ffmpeg -i sample_dts_uhd.ts -map 0:0 -c copy -f data input.dtsx
python3 -B tests/dts_ace.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace_mp4.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace_file_cli.py build/ooa --androidx input.dtsx sample_dts_uhd.ts.0.dump build/ooa_streams
python3 -B tests/dts_ace_host.py build/ooa_dts_ace_host_tests build/ooa_streams --androidx input.dtsx
# ABI 1.97，需编入场景双耳后端
python3 -B tests/dts_ace_host.py build/ooa_dts_ace_host_tests build/ooa_streams --androidx input.dtsx --seek-host build/ooa_dts_uhd_seek_host
PYTHONPATH=python python3 -B tests/dts_ace_host.py build/ooa_dts_ace_host_tests build/ooa_streams --androidx input.dtsx --library build/libooa.dylib --androidx-dump sample_dts_uhd.ts.0.dump
```

[C11 宿主](../../tests/dts_ace_host_tests.c)用同一组信号核对整包与字节流输出、前瞻、末尾排空、读到半包时克隆、预卷及错误诊断。具有扬声器渲染能力的构建还核对立体声从静音到衰减再到单位增益的逐样本输出，以及按外部顺序绑定的 5.1 全部六路增益。未确认的声道对仅交付 PCM 和元数据。

[容器测试](../../tests/dts_ace_mp4.py)将自写信号和可选的 AndroidX 裸流分别封入普通与分片 MP4，比对完整解码及预卷后的 PCM 字节。覆盖多轨交织、错误同级轨、单字节样本边界偏移、错误同步标志、解码时间跳变与仰角冲突。

[宿主测试](../../tests/dts_ace_host.py)将三段编码顺序不同的 5.1.4 自写信号封入交织 MP4、分片 MP4 和 Matroska。以独立计算的四路加窗余弦和校准声道顺序，按文件区间还原编码字节，逐样本比较连续输出与逆向跨段读取。覆盖三种 lacing、跨 Block 续段、共享前缀、时间戳缺口与重叠。另以 44.1 kHz 的 `dtsy` 与 Matroska 轨对照完整加窗余弦和。

AndroidX 裸流中 3 个同步帧均声明 5.1.4，与 TS 描述符中的掩码一致。解码交付 239,616 帧 48 kHz PCM，10 条信号均非静音。从流首预卷到 AU 1、93、187、233 再输出，与顺序解码逐字节相同。若丢包后只能从 AU 93 或 187 冷启动，这份样本分别需要[预卷 1 或 3 个 AU](../VALIDATION.md#ace-失步后的-pcm)才能从完整帧边界取得与连续解码相同的 PCM。0.2 至 1.7 秒内的 LFE 以 30 Hz 为主，投影峰值约 0.0993。

[文件测试](../../tests/dts_ace_file_cli.py)按 Media3 的 234 条记录检查各 AU 的长度、内容摘要、同步标志和时刻。仅低频和中置可确定。测试注入固定的 5.1.4 排列以比较两种预测模式，分别渲染到 5.1.4、2.0、5.1、7.1 和双耳。普通 MP4 的 239,616 帧及分片 MP4 四段剪辑的 6,018 帧都与裸流相应区间逐字节相同。该排列用于验证路由、检查点和时间轴，四对立体声的实际制作顺序仍需外部记录。

`--seek-host` 使用同一测试排列，按 120 Hz 预排头姿，分别检查三套滤波器和两种预测模式下的[双耳动态快照](../VALIDATION.md#双耳动态快照)。ABI 1.98 另对照[两种频谱配置](../VALIDATION.md#ace-频谱配置与时间轴)。另以[合成信号](../../tests/python_wrapper_tests.py)验证渲染例外矩阵的目标选择。立体声按解析频谱和带符号矩阵计算，双耳参考用独立生成的中置与另一路无矩阵码流的低频构造虚拟扬声器输入。低频解码与双耳滤波仍共用库内实现。

AndroidX 样本的 1,170 条全频流中，模型 0 至 5 分别出现 481、17、2、0、670、0 次，483 条直接使用掩蔽估算。以下预测与预算对照使用 `per-band`。

| 预测读法 | 余量 ≥ 8 位 | 其中含非零位 | 最大余量 | 首轮超预算流数 | 最大差额 |
|---|---:|---:|---:|---:|---:|
| `uniform11` | 29 | 21 | 131 位 | 208 | 1,913 位 |
| `unary21` | 20 | 14 | 156 位 | 143 | 1,904 位 |

### 模型 4 的参考来源

给[宿主测试](../../tests/dts_ace_host.py)加 `--library` 并指定本机构建的 libooa 可逐流追踪。测试将 AndroidX 的五条全频流分别重新封装，每条流保留各 AU 的原始载荷、同步点和 21 带配置。每个 AU 核对五条流合计的模型次数、超支流数以及最大差额与原混音一致。连续使用模型 4 时，按同一条流最近一次使用的其他模型分组。同步帧直接使用模型 4 时从零参考开始。

| 模型 4 的起始参考 | 流数 | `uniform11` 超支流数 / 累计差额（位） | `unary21` 超支流数 / 累计差额（位） |
|---|---:|---:|---:|
| 同步帧零参考 | 450 | 0 / 0 | 0 / 0 |
| 模型 0 | 168 | 159 / 83,691 | 141 / 66,390 |
| 模型 1 | 50 | 47 / 19,321 | 0 / 0 |
| 模型 2 | 2 | 2 / 238 | 2 / 4 |

以 ABI 1.98 的 `envelope_v1` 重放相同访问单元，模型分组和总数相同。下表列出与默认配置对照的超支流数与累计差额。

| 模型 4 的起始参考 | `uniform11` 超支流数 / 位 | `unary21` 超支流数 / 位 |
|---|---:|---:|
| 同步帧零参考 | 0 / 0 | 0 / 0 |
| 模型 0 | 160 / 81,748 | 139 / 54,634 |
| 模型 1 | 47 / 19,727 | 0 / 0 |
| 模型 2 | 2 / 308 | 2 / 80 |

`unary21` 下的差额集中于从模型 0 继承的预算。逐带包络在这组流上减少了 11,756 位累计差额，但从模型 2 继承的两条流合计新增 76 位差额。重封装沿用同一解码器，只对照频带预算。拆分流会改变噪声种子，单流头的声道位置只用于独立解码。

余量和差额用于定位频带边界，均无法直接衡量波形误差。该样本可验证时序、读数和重复性。缺少原始母带及独立解码 PCM，主声道保真度、多个立体声对的实际分配和完整 Profile 2 互通仍待验证。

### 从模型 4 约束上帧配额

[`dts_ace_budget.py`](../../tools/dts_ace_budget.py) 检查上述 AndroidX 裸流的第一条立体声流。AU 和频带均从 0 计数。工具用 `ooa_streams inspect` 定位载荷，从同步 AU 93 起独立读取流头、`unary21` 曲线参数及差分码。

```sh
python3 -B tools/dts_ace_budget.py build/ooa_streams --androidx input.dtsx
```

这里以**首轮精化后余额非负**筛选候选配额。余额等于读完分配字段后的剩余位数减去各带精化前配额之和。该条件用于比较掩蔽估算。[表 9-80](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=184)允许逐带结算时出现负余额，码流有效性仍按解码语法判断。

AU 138 和 164 均用模型 0 编码 20 个带。工具逐带枚举 2 位至各带上限，两个起点各有 9,884 个单带候选值。按[表 9-65 至 9-68](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=176)沿用上帧精化前配额，分别重读至 AU 160、184。两段中，改变任一带的初始配额都保持每个后继差分码的结束位置。因此可以独立求各带在选定区间的最小开销，以其总和作为下界。

- AU 140–155 共剩 19,676 位，各带最小配额之和为 17,770 位。第 17 带的累计配额上限为 3,173 位，对应 AU 138 的初始配额至多 362 位。当前局部峰值估算给该带分配 456 位，推得 AU 140–155 首轮配额共 9,380 位。
- AU 182 剩 973 位，各带最小开销之和为 962 位。每个带至多比自身最小值多用 11 位。回推至 AU 164，该帧没有显式调整，斜率索引为 6，预算为 2,229 位。[表 9-61 至 9-63](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=173)给出调整总上限 1,166 位，Q10 截距范围为 2,728–3,614。下表列出各带独立的必要条件。

| AU 164 频带 | 基础曲线（位） | 满足 AU 182 下界约束的配额（位） | 至少需调整（位） |
|---|---:|---|---:|
| 5 | 32–46 | 69–71、78–80、84–85 | 23 |
| 6 | 30–44 | 66–68、72–77、81–83 | 22 |
| 7 | 28–42 | 81–83、87–89、93–95 | 39 |

按 OOA 对[表 9-46](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=163)的解释累加频率预测项，允许上帧两轮精化的合计修正落在 −½ 至 +½。逐帧传播该区间后，AU 164 左右声道从第 4 到第 8 带的对数均方根均严格递增。四次增量的保守下界依次为 1,592、334、103、584 个 Q10 单位。仅给局部峰值加位会漏掉第 5–7 带。即使遍历全部 21 档斜率，第 5、6 带的基础曲线上限也只有 63、59 位。

**相同的余额可以对应不同的波形。** 工具还复算两组候选调整。AU 164 前九带分别取 `25,0,0,7,0,26,25,43,84` 和 `24,0,0,8,0,26,25,43,84`，其余带均为 0。两组均用满预算，Q10 截距同为 3,457。AU 165 前四带配额分别为 `7,3,2,6` 和 `6,3,2,7`，随后整段 AU 165–184 的逐帧余额完全相同。

另一次离线波形对照只在 AU 164 替换上述调整，保持原流的噪声种子、预测历史和后续解码规则。AU 164–184 的末轮余量均为 0 或 1 位，长度和值逐帧一致。计入一帧窗重叠，交付的 AU 163–183 两路共 43,008 个 PCM 值，其中 27,366 个不同，最大绝对差约 0.725。脚本复算到逐带配额，波形对照使用单独的合成探针。两组调整仅用于说明预算的辨识范围，实际掩蔽函数仍需独立参考。

### 用左右精化码定位频谱起点

[`dts_ace_refinement.py`](../../tools/dts_ace_refinement.py) 只从 `inspect` 取得各流的字节边界，独立读取四对立体声的主残差、`unary21` 参数、显式调整与差分配额。选取三段可避开掩蔽估算的区间。AU 93–137 和 187–231 均从同步帧的零参考开始，连续使用模型 4。AU 161、162、232 直接用模型 1。AU 233 用模型 4 继承 AU 232。

```sh
python3 -B tools/dts_ace_refinement.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace.py build/ooa_streams --androidx input.dtsx
```

AU 187–233 的 188 条立体声流和 AU 161–162 的 8 条流中，左右 21 个主残差逐带相同。以左右精化码也相同作为待检验假设，比较每带正位宽的两组码。另按[表 9-89、9-94 和 9-95](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=190)计算首带中侧分区码长，检查是否读到仅有中分量的末端索引。这两个观测分别检验逐带码宽和整个首轮精化的结束位置。

| AU | 规则 | 左右编码带精化码不同的对数 | 左右尾带码不同的对数 | 首带仅有中分量的流数 |
|---|---|---:|---:|---:|
| 187–233 | `per-band` | 866 / 2,569 | — | 1 / 188 |
| 187–233 | `per-bin` | 0 / 2,875 | — | 22 / 188 |
| 187–233 | `per-bin-tail` | 0 / 2,875 | 0 / 1,058 | 188 / 188 |
| 187–233 | 每频点增量，尾带每声道 2 位 | 0 / 2,875 | 319 / 1,058 | 4 / 188 |
| 161–162 | `per-band` | 104 / 160 | — | 4 / 8 |
| 161–162 | `per-bin-tail` | 0 / 160 | 0 / 8 | 8 / 8 |
| 93–137 | `per-bin-tail` | 1,782 / 2,449 | 666 / 1,325 | 0 / 180 |

最后一行是对照组，180 条流的左右主残差序列均有差异。左右相同只用于定位上述区间的候选码宽。解码器始终分别读取两个声道的精化码。

在 196 条左右主残差相同的流上，固定每尾带每声道一位，比较按频带或频点增加预算、低档乘数 0 至 4 和中档乘数 0 至 1 的 20 种整数组合。只有按频点、乘数分别为 2 和 1 的组合使 9,580 对编码带精化位全同。取整后存在等价区间，低档乘数落在 `[2, 284/141)`、中档落在 `[1, 7/6)` 时，所有观测码宽保持相同。

[PCM 对照](../../tests/dts_ace.py)从同步点单独解码各段，使用 `unary21`，按四对编码顺序分别求左右差的二范数与左声道二范数之比。AU 187–233 的 `per-band` 为 1.523–1.719，`per-bin` 为 1.274–1.323，`per-bin-tail` 为 0.000669–0.002603。AU 93–137 的 `per-bin-tail` 为 1.060–1.672。该比值反映声道相似性，原始电平、波形保真度和扬声器身份仍需独立参考。

**局部峰值基线。** 使用 `uniform11` 时三种规则均能交付全部 234 个 AU。`unary21` 搭配 `per-bin` 或 `per-bin-tail` 时，单声道流在 AU 166（字节 128,005）返回 `invalid_ace_golomb_code`。这条流继承了 AU 164 的模型 0，前一帧的精化会通过能量预测影响掩蔽估算。解码失败时工具撤销输出。

### 结合精化码与跨帧配额

对 AU 164 的第一对立体声，改用 `per-bin-tail` 后，保留尾带两位，20 个编码频带共可用 2,227 位。沿用[上帧配额分析](#从模型-4-约束上帧配额)的非负余额假设，逐帧扣除 AU 165–184 的尾带开销，再独立求各带最低成本。要求 AU 164 的左右首轮精化码逐带相同，可得到四组码宽序列。再要求最低配额总和不超过预算、首带中侧码能到达纯中端点，剩余一组候选。每声道逐带码宽为 `4,3,2,3,3,3,4,4,3,3,2,3,3,3,3,3,3,3,3,4`，频谱从流内第 289 位开始（从零计）。

在这些假设下，第 2 带配额须为 50 位，第 5、6、7 带分别须落在 69–71、75–77、81–83 或 87–89 位。各带独立下界只给出必要条件。码宽相同还可对应不同的频谱预算，掩蔽函数仍有待验证。

例如 AU 164 前九带调整分别取 `25,0,0,6,0,25,33,42,50` 和 `24,0,0,7,0,25,33,42,50`，其余带取零。两组都得到上述码宽，AU 164–184 的逐带首轮位宽与逐帧余额也完全相同，各帧首带都能读到纯中端点。到 AU 165，前四带配额分别为 `7,4,2,6` 和 `6,4,2,7`，第一个中侧分区码分别消耗 3 位和 2 位。若能取得独立解码器的该处读指针，就可区分这两个候选。

### 单声道差分码的边界

[`dts_ace_refinement.py`](../../tools/dts_ace_refinement.py) 的最后一组结果检查同一样本的单声道流。按 `unary21` 读取，AU 164 的模型 0 编码 21 带，斜率索引 14，无显式调整。预算为 1,740 位，调整总上限为 902 位。首次试算每频点 4 位，即 Q10 截距 4,096，基础曲线逐带取向量量化下限后共 838 位。即使用满调整额也符合预算，第 10 带的基础配额至少为 33 位。

模型 4 引用上帧首轮精化前配额。AU 165 第 10 带从单声道载荷第 175 位读到 `0001`，差分为零，配额仍为 AU 164 的值 `q`。AU 166 该带从第 157 位开始，字母表大小为 `1 + ceil((q−1)/6) + ceil((136−q)/6)`。按[表 8-12](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=128)，`k=3` 时，`q=51` 对应 25 个符号，`111000` 解出 31，超出[表 8-22](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=132)的映射范围。`q=52` 对应 24 个符号，只消耗 `11100`，解出 23。

工具按四帧中各差分码的结束位置分组。AU 165–168 的分配字段分别止于流内偏移 179、167、170、166 位。AU 168 还剩 242 位，两个分支的逐带配额下界之和分别为 225 和 237 位。仅要求该帧初始余额非负，先按尾带零开销估算，第 10 带在 AU 164 的配额仍有 24 个候选，分布在 34–37、40–43、46–49、52–55、58–61 和 64–67 位。预留 8 位尾带会进一步压缩可用预算。

同一条件要求 AU 164 第 7 带至少分到 50 位。零调整曲线给该带的上限为 31 位，至少需增加 19 位。按前述主残差区间逐帧传播，第 8 带对数均方根比第 7 带至少高 798 个 Q10 单位，局部峰值公式给第 7 带的增量恒为零。这个矛盾指向模型 0 的掩蔽估算。初始余额非负是筛选假设，差分码本身只约束符号范围和读码位置。

### 单声道第 20 带对差分码的影响

[`dts_ace_mono.py`](../../tools/dts_ace_mono.py) 从同步 AU 93 起重读单声道载荷。它采用 `unary21`、`per-bin-tail`、OOA 的局部峰值估算和低分辨率向量量化规则，允许模型 4 出现负余额。独立的 Python 位计数器按分区索引、无符号金字塔序号和非零坐标数确定频谱结束位置。系数取自[固定版本的原始 PDF](../../third_party/etsi/README.md#ts-103-491-的-ace-解码表)。

```sh
python3 -B tools/dts_ace_mono.py build/ooa_streams --androidx input.dtsx --pdf ts_103491v010201p.pdf
```

AU 161 使用模型 1，配额可直接算出。频谱后余 8 位用于末轮精化。AU 162 保留每带可能的首轮码宽、读码起点和全部末轮修正范围。将区间传到 AU 163，排除相邻两带同时为局部峰值的组合，再合并分配结果相同的候选，剩 143 组配额。逐组读取频谱后，末轮余 0、2、4、7、8 位的候选分别有 56、25、25、27、10 组。每组的末轮精化都止于第 19、20 带之前。

AU 164 第 9、10 带都没有局部峰值调整，共用 Q10 截距。区间传播给出的截距范围为 5,143–5,324，两带配额只可能是 `(53,50)`、`(54,50)`、`(54,51)`、`(55,51)`、`(55,52)`。逐组重读 AU 165、166 的差分码，只有最后一组满足两带的字母表约束。第 10 带从 5,268 起达到 52 位。5,268 和 5,269 的全部基础配额相同，搜索取可支付的最大截距。排除这些平台上的非末点后，留下 30 个候选截距，最小 5,269，最大 5,324。给其他各带保留各自的最低开销后，第 20 带最多可增加 50 位。这些是上述规则下的必要条件，区间内的各带极值可能来自不同历史。

实际重放时，AU 164 第 19、20 带的对数均方根分别为 −8,649 和 −8,276 个 Q10 单位。第 20 带有 176 个频点，局部峰值增量为 `floor(373 × 176 / 1024) = 64` 位。第 0、3、8 带另增加 26、2、38 位。得到的截距为 5,235，第 9、10 带分到 54、51 位，最终在 AU 166 第 157 位遇到越界码。若固定其余带的实际调整，在截距 5,269 处只余 34 位可用于第 20 带的增量。该差额衡量末带对整条分配曲线的影响。真实掩蔽函数和各带正确配额仍需独立参考。

### 向量分区与顶端频带

给 `ooa streams decode dts-ace` 加上 `--ace-trace FILE`，工具会新建 JSON Lines 文件，每条全频流写一行，包括预卷。路径已存在时命令报错。以下位置均从零计。

| 字段 | 含义 |
|---|---|
| `au`、`offset`、`sync` | 当前输入 AU、裸流字节偏移、同步标志。合成前瞻和丢弃预卷都保留原始计数 |
| `stream`、`channels`、`coding_mode` | 全频流序号、声道数和编码模式 |
| `lts_lag`、`lts_filter`、`lts_flag`、`lts_marks` | [长时预测](#长时预测标志)的延迟（0 为关闭）、表 10-6 的滤波器行号、差分延迟后的原始系数标志和表 9-41 字段的起止位。复用时沿用上一帧行号，关闭时行号为 `null`，未读标志时标志为 `null` |
| `payload_bits` | 该流载荷的总位数。模式 1 的记录到此结束 |
| `active`、`coded_bands`、`model` | 有效声道数、编码频带数和位分配模型。仅有编码带时提供模型 |
| `intercept`、`parameter` | 选定曲线的 Q10 截距和斜率索引。跳过曲线搜索时截距为 −1，省略斜率 |
| `masking`、`peak` | 当前掩蔽规则及其给各编码带估算的增量，单位为位。在模型 2 扣减步长及显式调整前记录 |
| `lognorm_0`、`lognorm_1` | 各有效声道在首轮精化前的编码带对数范数 |
| `alloc`、`refinement`、`unallocated` | 编码带的首轮精化后配额、每个有效声道的首轮码宽和全流余额。精化前逐带配额为 `alloc + refinement × active` |
| `marks` | 流内位偏移，依次为分配字段起点、分配字段结束、首轮精化结束、频谱结束和末轮精化结束 |
| `spare_nonzero` | 末轮精化结束后剩余的位中有无 1，包括不足一字节的尾部。汇总统计 `nonzero_spare_streams` 只计有编码带且剩余至少 8 位的流 |

全频载荷读码出错时，最后一行附上 `failed_stream`、`failed_bit` 和 `error`。位偏移指向报错时的读指针，标准错误输出也会报告流号和读指针。帧目录和低频载荷错误沿用 AU 级报告。

```sh
ooa streams decode dts-ace input.dtsx out.f32le --ace-prediction unary21 \
  --ace-refinement per-bin-tail --ace-partition centered --ace-trace trace.jsonl
python3 -B tools/dts_ace_mono.py build/ooa_streams --androidx input.dtsx --pdf ts_103491v010201p.pdf --partition centered
```

在 AndroidX 样本上，使用 `peak`、`unary21` 和 `per-bin-tail` 时，`joint`、`component` 和 `centered` 都在 AU 166 字节 128,005 停止。单声道流第 10 带从第 157 位起读到 `111000`，报错时读指针在第 163 位。从同步 AU 93 起读，错误在片段 AU 73，换算回整文件仍是字节 128,005。

三种分区下，AU 162 和 164 的单声道逐带配额相同。AU 163 有两带相差 1 位，截距在 `joint` 下为 5,457，另两种为 5,459。AU 164 第 9、10 带的精化前配额均为 `(54,51)`，截距为 5,235，第 20 带掩蔽估算为 64 位。

`dts_ace_mono.py --partition` 选择局部峰值重放的分区，默认 `joint`。独立的包络对照固定使用 `centered`。在 `centered` 下重放局部峰值时，AU 161 末轮余 6 位，AU 163 剩 132 组配额。AU 164 的截距区间、第 9、10 带候选、必要条件 `(55,52)` 和第 20 带至多 50 位的上界与 `joint` 相同。三种分区下第 20 带的实际估算均超过该上界。这个矛盾约束了局部峰值估算，正确掩蔽公式仍需独立参考。

### 跟踪对照

[`dts_ace_trace_diff.py`](../../tools/dts_ace_trace_diff.py) 比较两份 `--ace-trace` 输出，只用 Python 标准库。行按 AU 和全频流对齐，各频带列表逐项比较，报告首个不同的频带。

| 项目 | 内容 |
|---|---|
| 运行设置 | 全文件固定的 `masking` 和可选的 `partition`，各报告一次 |
| 解码起点 | 两份跟踪的首个 AU 及其同步标志，即预卷起点。起点不同时，较早一份在另一份起点前的行归为“起点之前” |
| 首差 | 最早一处不同的 AU 和流，列出该行全部不同字段。流头标量在前，其后按首个不同频带排序，`lts_marks` 和 `marks` 注明所在阶段 |
| 逐字段 | 每个字段第一次不同的 AU、流和频带，以及不同的行数和最后一次出现的 AU |
| 缺流 | 只在一份中出现的流，按流号合并 AU 区间，并区分重叠区间内的缺失、失败之后和另一份结束之后 |
| 失败位点 | 两份的失败 AU、同步标志、偏移、流号、读指针和错误码。另一份读过同一流时，按 `lts_marks` 和 `marks` 定位失败阶段 |

两份跟踪以首个共同 AU 为字节偏移原点，失败行也沿用该原点。`--shift N` 把第二份的 AU k 对到第一份的 AU k+N。`--shift auto` 取第二份中含所选流的首个同步 AU，要求这些流在第一份中恰好匹配一个同步 AU。

`--streams 0,2` 对齐和比较流 0、2，保留整份跟踪的起止 AU 和运行设置。其他流的失败只用于解释后续缺行。`--ignore FIELD` 跳过指定字段，可重复使用。`--tolerance` 为浮点值设置绝对容差，包括写成整数的对数范数，默认精确比较。

`--json` 输出机器可读的报告。退出码 0 表示相同，1 表示有差异，2 表示参数或输入错误。空跟踪、两份跟踪均缺少所选流、同一文件内运行设置冲突都属于输入错误。行格式错误会标明文件名和行号。

```sh
ooa_streams decode dts-ace input.dtsx peak.f32le --ace-prediction unary21 \
  --ace-refinement per-bin-tail --ace-partition centered --ace-trace peak.jsonl
ooa_streams decode dts-ace input.dtsx envelope.f32le --ace-prediction unary21 \
  --ace-refinement per-bin-tail --ace-partition centered --ace-masking envelope --ace-trace envelope.jsonl
python3 -B tools/dts_ace_trace_diff.py peak.jsonl envelope.jsonl
python3 -B tools/dts_ace_trace_diff.py peak.jsonl cut93.jsonl --shift auto
```

在 AndroidX 样本上，以上组合的结果如下：

- 从同步 AU 93 截出的裸流自动对到 AU 93。两份重叠的 365 行逐字段相同，失败位点都在 AU 166（片段 AU 73）流 0 第 163 位。整文件的 AU 0–92 归为截取起点之前。
- `peak` 与 `envelope` 的首差在 AU 0 流 0：截距 2,121 对 2,215，第 0 带估算 10 对 0 位。`envelope` 读完 234 个 AU，`peak` 的失败位在 `envelope` 跟踪中落在分配字段内（114–167 位）。
- `joint` 与 `centered` 在 AU 0 流 0 先在频谱结束位置分歧（674 对 677），估算和配额从 AU 1 起不同，失败位点相同。跟踪行不记录分区，所以分区不会出现在运行设置里。

[工具测试](../../tests/dts_ace_trace_diff_tests.py)用自写行覆盖设置差异、频带数变化、缺流、失败前后、预卷起点、截取片段的自动对齐和输入错误。[ACE 测试](../../tests/dts_ace.py)另用 `ooa_streams` 生成的两种掩蔽跟踪和截断码流的失败跟踪检查同一工具。

### 逐带包络复算

[单声道差分工具](../../tools/dts_ace_refinement.py)把 AU 164 的 Q10 截距归并成 144 组不同的前 11 带配额，保留两条合法的差分读码路径。对每个前缀，按最后一带有没有增加配额分别保留 AU 172 的最低开销。AU 172 的 6 个未编码尾带各预留 1 位后，两条路径都剩 447 位。回到 AU 164 检查总增量、逐带上限和实际可选的最大截距，再重读整条差分链，得到以下可达边界。

| 允许的估算增量 | AU 172 已编码带最少位数 | 首轮余额上界 |
|---|---:|---:|
| 相邻带互斥 | 471 | −24 |
| 相邻带可同时增加 | 442 | +5 |

互斥条件覆盖严格的局部峰值，也允许任意符合条件的增量。负余额可由逐带结算分摊。该上界只描述配额空间，具体估算函数能否生成这些配额、各码字是否合法均需单独检查。

[单声道重放](../../tools/dts_ace_mono.py)用有理数计算包络，从 AU 93 开始按 `unary21`、`per-bin-tail` 和 `centered` 逐帧读码。AU 164 的第 3–8 带分别增加 4、2、15、20、20、30 位，截距为 5,277。第 9、10 带分到 55、52 位，AU 166 的第 10 带消耗 5 位。AU 165–184 首轮余额为 2–61 位，其中 AU 172 余 2 位。

[整轨测试](../../tests/dts_ace.py)用同一组合解出 234 个 AU。1,170 条全频流中 141 条首轮超支，最大差额 978 位。末轮精化后 12 条流剩余至少 8 位，最长 528 位，这 12 条流的剩余位均为零。拆出五条全频流后，AU 165–184 的单声道与原混音对应平面逐样本相同，四对立体声各有 20 帧首轮超支。

[首带约束](../../tools/dts_ace_masking.py)说明了包络的局限。在 AU 164–166 前九带左右首轮精化同码的假设下，四对立体声在 AU 164 的第 0 带都需要 78–89 位。该带的基础配额最多 56 位，至少需加 22 位。以首带自身初始化的包络给出零增量，单独调整衰减系数无法满足这个条件。

### 允许负余额时的跨帧下界

[`dts_ace_model2.py`](../../tools/dts_ace_model2.py) 在 AndroidX 样本上分离各立体声流，检查 `unary21`、`per-bin-tail` 和局部峰值估算。该组合用于整段解码时，单声道流在 AU 166 已失败。频带宽度、预测系数和偏移量取自[固定版本的 ETSI 表](../../third_party/etsi/README.md#ts-103-491-的-ace-解码表)。先允许任意初始余额，左右精化码彼此独立。工具报告配额总和减去可用位数的下界，正值表示首轮至少超支这么多位。逐带结算仍可分摊差额。

```sh
python3 -B tools/dts_ace_model2.py build/ooa_streams --androidx input.dtsx --pdf ts_103491v010201p.pdf
```

**模型 0。** AU 164 的四对立体声从第 4 带到第 8 带的对数均方根均严格递增。局部峰值估算在第 4–7 带给出的调整全为零，四带共享一个截距，每对只剩 57 组四带配额。对每组配额一起重读后续差分码，其余带分别取可达到的最低开销。第 5 带在 AU 164 的 32–46 位经差分传播至 AU 182 时均落在 126–131 位。计入所有频带，AU 171–184 的四对信号逐帧都有超支下界。AU 182 按编码顺序分别至少超支 182、235、179、235 位。

**邻带参考电平。** [DTS 的分配估算流程](https://patents.google.com/patent/US10699721B2/en#description)图 9、10 从量化范数估算调整量，再叠加差分和斜率。[表 9-63](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=175)给出从未掩蔽电平到位数的换算及限幅。估算器内部公式仍待确认。可把局部峰值假设放宽到邻带电平之间的任意参考值，包括两者的最小值、均值和最大值。

令 `Rᵢ` 为第 i 带的 Q10 对数均方根，`M` 为第 6、8 带之间的参考电平。第 7 带每声道有 8 个频点。按单位增益估算，两声道合计最多增加 `floor(16 × max(0, max R₇ − min(R₆, R₈)) / 1024)` 位，其中极值跨两个声道选取。AU 161 和 162 的模型 1 确定首轮精化码宽，按实际码字保留全部可能的末轮修正。其余帧包括 AU 163 的精化修正放宽到 ±½。由此得到的上界同时适用于改变向量分区维数或低分辨率阈值、但保留首轮精化与配额差分的实现。

| 编码顺序 | AU 164 第 7 带与参考电平之差上界（Q10） | AU 182 初始超支下界（位） | 仅要求 AU 165–169 左右首轮精化同码时，AU 164 第 7 带候选配额（位） |
| --- | ---: | ---: | --- |
| 第一、第三对 | 2,298、2,299 | 7、4 | 82–83、88–89 |
| 第二、第四对 | 2,275、2,275 | 3、3 | 82–83 |

四对信号的调整上限均为 35 位，基础曲线上限 42 位，合计至多 77 位。若要求 AU 182 初始余额非负，重读差分码后四对均需至少 81 位。表中末列独立检验另一项假设，允许负余额。AU 165–169 的五帧主残差左右相等。假设每带的首轮精化索引也左右相等，则可逐带枚举配额，沿五帧传播各自码宽，只合并五处读码位置都相同的路径。即使允许 AU 164 各带在全部语法范围内独立取值，剩余候选也都高于 77 位。两项假设各自限制这一类估算器，均非码流合法性条件。

**模型 2。** 样本仅在 AU 185 的第二、第四对使用模型 2。此处允许 AU 164 的每带配额在语法范围内独立变化，单独检查 AU 185 的掩蔽估算。每个初值决定了该带在 AU 182–184 的三个首轮码宽。逐带累加这三个宽度，保留三帧间的对应关系。第 12 带及以上在 AU 165 已失去上帧参考，因此每对只需检查 510 种第 11 带起点与后续码宽组合。按各组合读取高频精化码，传播到 AU 185。第 10–19 带合计最多增加 172、163 位。

对于 AU 185 的每个候选截距，AU 186 的开销有两个下界。其一是按差分码直接求出前 10 带各自的最小配额再求和。其二是把截距增加一个 Q10 单位，此时总开销须超过 AU 185 的预算。扣除高频带的最大开销、前 10 带的基础曲线增量以及差分能带来的最大降幅，即可得到 AU 186 的另一条下界。每个截距取两者较大值，再对全部截距取最小值。

| AU 186 初始超支下界 | 第二对 | 第四对 |
|---|---:|---:|
| 左右精化码彼此独立 | 3 位 | 6 位 |
| 另要求 AU 185 和 186 的第 0 带左右首轮精化码相同 | 42 位 | 33 位 |

这两行都允许 AU 184 和 186 出现负余额。首带同码假设能提高下界。超支量可用于比较掩蔽函数，码流合法性仍由实际码字和可读位数决定。

### 模型 2 的跨帧约束

进一步要求 AU 184 和 186 的初始余额非负，并保留首带同码假设。工具在同一段码流上重新求界。

第一、第三对提供同一时段的对照。两对从 AU 185 的模型 1 过渡到 AU 186 的模型 4，首带配额可以直接重建，均从 53 位变到 89 位。AU 185 的首带精化码分别为 `101/101`、`100/100`，AU 186 均为 `0110/0110`。第二、第四对的同码条件仍是假设。

第二、第四对在 AU 165 只编码前 12 带，后续第 12–19 带从零参考恢复。重读至 AU 184，这八带的配额为 `10,26,58,182,566,502,122,2`。扣除它们和尾带后，前 12 带最多可用 45 位。第 11 带每声道首轮精化恰好一位，起点可在 213、215、217、219 或 221 位。对每种起点，分别读取左右精化码，用首轮索引限定末轮修正范围。其余未知修正保留完整的 ±½ 区间。

将这些区间传播到 AU 185，按各带对数均方根上界与相邻较强带的下界计算局部峰值上限。[表 9-52](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=167)对超过一个步长的估计值减去一个步长，故上限须同时考虑恰好一个步长和最大估计值。五种起点下，第 10–19 带合计最多增加 169 位。

AU 186 的差分码止于流内第 262 位。两帧首带左右精化码相同的条件将 AU 185 首带配额限定在 46–49、52–53 位，对应 Q10 截距至多 2,687。按局部峰值上限和 AU 186 差分码反推 AU 185 前 10 带的总开销。在曲线搜索所选截距上再加一个 Q10 单位时，开销必须超过预算。此时前 10 带至多多用 1 位，第 10–19 带的基础配额和显式调整合计至多 1,585 位。

| 立体声流 | AU 185 可用位数 | 第 0–9 带上限 | 第 10–19 带所需掩蔽增量下限 | 局部峰值增量上限 |
|---|---:|---:|---:|---:|
| 第二对 | 2,277 | 478 | 214 | 169 |
| 第四对 | 2,253 | 472 | 196 | 169 |

两对信号都与局部峰值估算存在矛盾。结论依赖上述余额和同码假设，实际跨带掩蔽函数仍待独立验证。

### 双向掩蔽扩散与固定阈值

[`dts_ace_masking.py`](../../tools/dts_ace_masking.py) 检验两类由主能量估算配额的公式。两者取每带左右声道较大的 Q10 对数均方根 `Rᵢ`，按[表 9-63](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=175)换算位数并同比例限幅。读码沿用 `unary21` 和 `per-bin-tail`。以下“前九带”覆盖八个 8 频点带和第一个 16 频点带。左右首轮精化同码是样本假设。所有推导允许模型 4 的初始余额为负，末轮精化保留完整区间，因此也适用于改变长窗带内索引的实验。

```sh
python3 -B tools/dts_ace_masking.py build/ooa_streams --androidx input.dtsx --pdf ts_103491v010201p.pdf
```

**双向扩散。** 设第 i 带的掩蔽电平是以下三项的最大值。两侧的衰减曲线可独立选择，取值非负，各自随间隔带数单调不减。

```text
Mᵢ = max(T, max_{j<i}(Rⱼ − a(i−j)), max_{j>i}(Rⱼ − b(j−i)))
Uᵢ = g × max(0, Rᵢ − Mᵢ) / 1024
```

同一帧各带共用阈值 T 和非负增益 g。假设 AU 163–166 的前九带同码。AU 161、162 的模型 1 确定精化起点和宽度。AU 163 的前九带有 28 组可行码宽，逐组推到 AU 164，第 7 带均高于其左侧各带，第 8 带为全局峰值。若 `M₈` 来自左侧，则 `M₈ = R₇ − a(1)` 且 `M₇ ≥ R₆ − a(1)`。若来自右侧或全局阈值，则 `M₇ ≥ M₈`。因此 `U₇ ≤ r × U₈`，其中 `r = max(1, (R₇ − R₆)/(R₈ − R₇))`。

沿 AU 165、166 的差分同时追踪三帧读码位置，四对立体声各剩两组前九带码宽序列。AU 164 第 7 带配额为 82–83 或 88–89 位。设第 7、8 带的掩蔽增量分别为 A₇、A₈。两带分别有 16、32 个频点，每频点上限相同。乘频点数取整、再同比例限幅取整，故 `2 × A₇ < r × (A₈ + 2)`。从配额扣除同一截距的基础曲线，遍历可行截距得到下表。

| 编码顺序 | 第 8 带配额（位） | 能量给出的 r 上限 | 配额要求的 r 严格下界 |
|---|---:|---:|---:|
| 第一对 | 114–128 | 2282/1889 | 106/77 |
| 第二对 | 123–131 | 753/628 | 53/40 |
| 第三对 | 114–128 | 761/628 | 106/77 |
| 第四对 | 123–131 | 2259/1880 | 53/40 |

四对各自的上限都低于下界。该约束针对按带号距离衰减、取最强掩蔽源的公式。按实际频率计算距离、合并多个掩蔽源或按带宽改变增益的公式仍可单独检验。

**跨帧固定阈值。** 另取 `Uᵢ = max(0, Rᵢ − T) / 1024`，所有帧和流共用整数阈值 T。AU 138 第一、第三对用模型 0。沿 AU 93–137 的模型 4 读取首轮精化，传播到 AU 138，每带的跨声道最大值上下界重合。枚举 T 从 −4,111 至 13,429，区间两端分别覆盖全部饱和和全部零增量。每次重读 AU 139 的完整差分字段，再比较前九带精化码。第二、第四对从模型 1 出发可直接验证这九带左右同码。要求第一、第三对也同码，两个候选集的交集是 12,321–12,411。用这 91 个阈值检验另外两段。

- 单声道 AU 164 的上帧精化在各带放宽到 ±½。只有第 8 带可能超过阈值，上界为 12,577，至多增加 4 位。逐一计算 0–4 位的曲线，第 9 带配额始终为 56 位。AU 165 该带从流内第 170 位读到 `011000`，`k=3` 解出 27，超出 25 个符号的字母表。此处仅用差分码即可排除全部候选。
- 第二、第四对从 AU 164 的逐带全部配额出发。要求 AU 184 第 11–20 带左右首轮同码，则各自 510 种 AU 182–184 高频精化读法只剩一种。传到 AU 185，只有第 16、17 带超过阈值。按模型 2 扣减步长后，两带合计增加 302–370 位。在 0–370 位内逐一检查，AU 185、186 的前九带都同码只允许第二对增加 219–280 位，第四对增加 195–256 位。

这些区间检验了同一文件中的不同编码流。掩蔽函数的实际定义仍需独立参考。

### 用纯中分区约束模型 0 的截距

[`dts_ace_intercept.py`](../../tools/dts_ace_intercept.py) 结合 `unary21`、`per-bin-tail` 和[长窗带内中心映射](#长窗的带内索引)检验 AU 164–184。第二、第四对分别求解，第一、第三对留作迁移对照。求解时假设第 0–19 带左右首轮精化同码，所有显式中侧分区都到达纯中端点。初始余额可以为负。

```sh
python3 -B tools/dts_ace_intercept.py build/ooa_streams --androidx input.dtsx --pdf ts_103491v010201p.pdf
```

AU 164 的每个单带配额决定后续 20 帧在该带的配额。逐带比较 21 帧的左右首轮精化码，每对只剩一组联合码宽，因而每帧的频谱起点确定。随后对 AU 165–184 各帧独立传播两个量，即当前读码位置 p 与剩余各带的频谱配额之和 S。余额等于流长减 p 再减 S，给定本带配额即可按[表 9-80、9-81](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=184)计算可用位数。读到纯中端点时读取中分量码字，更新 p 和 S。相同状态的后续读法相同，可以合并。把每帧读到末带的候选回推至 AU 164，重复到候选集合稳定。

AU 165 只继承前 12 带。第二、第四对在这 12 带上各剩 12 种组合。对全部 20 个编码频带从高到低搜索截距，要求当前配额总和落在预算内，保持调整量再提高一个 Q10 单位就超支。截距 3,465 各有一组候选，均在 AU 164 读到非纯中索引。截距 3,464 各有 53 组候选，其中各一组满足全部分区条件。两对得到的调整量一致，前九带为 `26,0,0,7,0,27,33,44,52`，其余带为零。AU 164 余 1 位。

将截距降至 3,463，同时给第 4、12 带各增加 1 位，可在第二、第四对恢复完全相同的配额。把两组调整量分别用于第一、第三对，按各自预算重算截距并重读之后的全部差分码。下表为纯中端点数与显式中侧分区数。

| 编码顺序 | 上界调整量，`centered` | 上界调整量，`component` | 相邻截距调整量，`centered` |
|---|---:|---:|---:|
| 第一对（迁移） | 343/343 | 287/343 | 232/341 |
| 第二对（求解） | 343/343 | 283/343 | 343/343 |
| 第三对（迁移） | 345/345 | 287/345 | 212/340 |
| 第四对（求解） | 342/342 | 282/342 | 342/342 |

3,464 是这些读码条件下的可达上界，唯一性仅限于该截距。迁移对照可区分两组调整量。通用的主能量到调整量公式和原始波形仍需独立验证。

### 两个高频带的配额约束

AU 138 和 185 各有两对立体声使用模型 1，同帧其余两对的前 16 带显式调整与它们一致。[分区工具](../../tools/dts_ace_partition.py)保留全部显式调整，假设只有第 16、17 带有额外估算增量。对每组净增量计算最大可支付截距，计入单带上限和模型 2 扣除量化步长前的预算。按 `unary21`、`per-bin-tail`、`centered` 重读后续差分，筛选所有显式分区都处于纯中端点的候选。

| 区间 | 起始模型与立体声对 | 两对各自剩余的组合数 | 两对共有的净增量（位） |
|---|---|---|---|
| AU 138–160 | 模型 0，第一、第三对 | 1、1 | (83, 87) |
| AU 185–186 | 模型 2，第二、第四对 | 24、48 | (0, 242) 或 (17, 225) |

AU 138 单帧在两对各留下 188 组，到 AU 144 各剩一组，整段分别核对 405 和 398 个分区。AU 185 的两组公共解在扣除步长前分别对应 (0, 262) 和 (29, 245)，每对都通过 30 个分区。推导仅限双带与纯中假设，解码器按输入信号自行估算。

**同帧方向对照。** 分区工具沿用位计数器，在第 16、17 带恢复带符号脉冲向量。按分裂索引恢复左右子向量的相对幅度并逐层归一化。在重调、补洞和重排之前，分别求各个候选与同帧两条模型 1 对照流之间的余弦。下表取两对候选信号与两对照的全部组合。

| AU | 频带 | 两条对照之间 | 共同候选与对照之间 |
| --- | --- | ---: | ---: |
| 138 | 16 | 1.000000 | 0.995607 至 1.000000 |
| 138 | 17 | 1.000000 | 1.000000 |
| 185 | 16 | 0.999983 | −0.062500 至 0.020504 |
| 185 | 17 | 0.936057 | −0.184793 至 0.197151 |

若各对在同一带编码相近信号，AU 185 的两个共同候选都无法解释第 16 带。允许各对分别选择增量，取每个候选与两对照中较小的余弦，第二对的 24 个候选中最高为 0.714288，第四对的 48 个候选中最高为 0.548899。第 17 带的最优点还可能落在另一组增量上。该结果只用于检验双带和同源假设，生产解码器仍按码流独立求值。

**第 17 带末端。** 在 AU 185，第三对按模型 1 读出的第 18、19 带占载荷的 `[1888, 2278)` 位区间。[分区工具](../../tools/dts_ace_partition.py)以这 390 位为模板，在四条立体声载荷的全部等长窗口计算汉明距离。位置从零计。

| 立体声对 | 最接近的起点 | 相异位数 | 次近窗口的相异位数 |
| --- | ---: | ---: | ---: |
| 1 | 1881 | 2 | 164 |
| 2 | 1874 | 3 | 161 |
| 3 | 1888 | 0 | 159 |
| 4 | 1861 | 0 | 167 |

以这些位置作为第 18 带的起点，可再检验模型 2 的两个共同候选。按 `centered`，第二、第四对的 Q10 截距分别为 2,671、2,652。第 16、17 带首轮每声道各精化 3 位。每带的配额扣除 6 位，加上[表 9-81](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=186)分摊的余额，再扣除一位纯中选择码，得到向量预算。用[分区工具](../../tools/dts_ace_partition.py)的 `partitions` 记录向量起止位置，可将第 17 带终点与模板直接比较。

| 立体声对 | 两带净增量 | 第 17 带向量起点 | 向量预算 / 实耗（位） | 终点 | 距模板起点还差（位） |
|---|---|---:|---:|---:|---:|
| 2 | (0, 242) | 1403 | 478 / 425 | 1828 | 46 |
| 2 | (17, 225) | 1421 | 460 / 303 | 1724 | 150 |
| 4 | (0, 242) | 1389 | 476 / 372 | 1761 | 100 |
| 4 | (17, 225) | 1411 | 457 / 432 | 1843 | 18 |

四个终点都早于模板。因此在 `centered` 的纯中分区假设下，若两对共享尾部码型，仅为第 16、17 带指定同一组估算增量仍会错过尾部起点。各对独立估算和 `slot` 读法仍待核对。

若四对共享此尾部码型，第一对的第 17 带需读到第 1881 位。固定当前纯中分区码及位于 1558 的矢量起点，将预算从 0 遍历至剩余载荷长度 914，`centered` 的矢量读法最远到 1834。第三对从 1564 开始，预算 329–332 均可到达 1888。该假设下单独修改第一对第 17 带的预算仍差至少 47 位。

尾部本身与第一对的配额一致。把第一对的第 17 带终点设为 1881 后，按它自己的余额读取，第 18、19 带占 `[1881, 2059)`、`[2059, 2271)`，恰为第三对 `[1888, 2066)`、`[2066, 2278)` 前移 7 位。第一对 `[1893, 2271)` 与第三对 `[1900, 2278)` 的 378 位逐位相同，相同区间正好止于第三对的频谱终点。第一对其余 201 位、第三对其余 210 位均在多轮末轮精化的容量内。

`centered` 下两对第 17 带的码流前 90 位相同。第一对在载荷第 1646 位读第 17 带第一半的第二个 20 维子向量（两个短块）的分区码，7 位全零，为端点 0，只读后一个 10 维子向量。第三对同一位置的码为 `0010000`，索引 16，两个 10 维子向量都有码。全零码在任何量化级下都是端点，所以改预算无法补回这个子向量。若把该节点当作非端点，第一对的整棵树与第三对逐节点对应，止于 1878，末端 10 维叶子还差 3 位。

第 16 带的分区顺序可以解释这处差异。该带宽 48，在 AU 185 有 4 个短块，12 维节点各含一个短块。`--ace-partition slot` 在普通精度下按递归节点的时间槽数选择顺序。单槽节点使用中心映射，多槽节点、中侧分区和高精度向量使用直接索引。长窗和短窗均可包含多块频带。以双块频带为例，根节点用直接索引，两个子节点各覆盖一个块，继续分裂时改用中心映射。两对第 16 带的 12 维节点码 194/198 改读为 2，第 17 带起点后移 2 位，第一对止于 1881、频谱止于 2271，第三对仍止于 1888、2278。

用 `unary21`、`per-bin-tail` 重读 246 个已知配额的立体声流，`slot` 只移动 AU 185 第一、第三对的频带起点，其余流各带起点与 `centered` 相同，全部显式中侧分区仍为纯中端点。AU 138 第二、第四对，AU 162 与 232 的四对使用短窗模型 1，配额远超矢量树可读的位数。两种规则下，频谱终点加上各带补满 8 位的末轮精化，都落在载荷最后一个 1 之后 0–5 位，其后全为 0。深度上限 4 或以上、端点不计深度、`joint` 分裂阈值、取消 3 位扣减、端点索引 0 转交余额等读法，都会让这十条流中的多数读入 300 位以上的填充。

[表 9-92](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=192)把时间槽数传入下一层，[表 9-94](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=194)的分区索引直接取自均匀码，缺少按槽数选择中心映射的条件。两条对照流均同时编码左右声道，流内声道数和有效声道数都为 2，因而[首轮精化上限](#首轮精化)一致。区分 `slot` 与 `centered` 的尾部证据只来自 AU 185 一帧。多块长窗频带（如 AU 163）的多槽节点在 `slot` 下改用直接索引，样本无法核对。使用 `peak` 时，AU 166 的单声道非法码仍在第 163 位。

**固定掩蔽函数的限制。** [掩蔽工具](../../tools/dts_ace_masking.py)沿用上述双带及同组两对共用增量的假设。两带都未触及配额上限。若总预算限幅生效，两带向下取整之和至少为总上限减一，AU 138 和 185 分别至少为 1,233 和 1,201 位。实际合计只有 170 或 262、274 位，可排除比例缩放。

AU 138 的第 15、16 带宽度均为 48。设逐带上升时 Eᵢ = a Eᵢ₋₁ + (1 − a) Rᵢ，其中 0 ≤ a ≤ 1。两带采用相同的 a 和非负增益 g，计算取整前增量 yᵢ = 96g(Rᵢ − Eᵢ)。截至第 14 带，包络至多等于此前的最大 R。第 15 带至少高出该最大值 515 个 Q10 单位，第 16 带最多再升高 3,513。于是 y₁₆ ≤ (1 + 3513/515)y₁₅。第 15 带估算增量为 0，故 y₁₅ < 1，第 16 带取整后至多 7 位，低于所需的 83 位。

比较 AU 138 与 AU 185，分别枚举第二、第四对各 510 条 AU 182–184 的精化宽度路径。每条路径上，第 16 带的电平上升量 d 都大于其他各带。按左、右、逐带取较大值三种读法，第二对的领先量至少为 113、371、213 个 Q10 单位，第四对至少为 96、429、197。设 M 为第 16 带的掩蔽电平，随每个输入单调不减，且把所有带同时抬高 d 时满足 M(R+d) ≤ M(R)+d。则该带高出掩蔽电平的部分只能保持或增加，固定增益下与观察到的 83 位降至至多 29 位相冲突。分块数、模型或时间历史参与估算时，仍需分别检验。

### 向量分区与中侧预算

`ooa streams decode dts-ace` 的 `--ace-partition` 选择频谱向量的分区预算与索引顺序，JSON 字段为 `vector_partition`。默认 `joint` 沿用合并向量的长度和[表 10-16](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=227)的分裂阈值。C 与 Python 宿主默认使用 `joint`，[`envelope_v1`](#宿主频谱配置) 使用 `centered`。实验值 `component`、[`centered`](#长窗的带内索引) 和 [`slot`](#两个高频带的配额约束) 共用以下两项规则。

- [表 9-89](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=190)的调用列出两个分量长度及合并长度的对数。[表 9-94、9-95](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=194)只接收一个长度。设合并长度为 n，定义 d 为两个子向量中较短者的长度。量化级数按 n 计算。两条 d 维单位向量各有 d−1 个自由度，故以 `round(−(d−1) × β)` 估计两侧的位数差，β 取镜像后的 Q11 对数比。该方法同时用于中侧分区和频带内递归分区。奇数长度取较短者属于工程约定。
- 普通精度下，[表 9-107](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=202)限制单个金字塔的预算。将该限制用于分裂判断，4、5、6 维分别在超过 23、29、35 位时分裂。原有深度上限和高精度阈值保持不变。

[分区测试](../../tests/dts_ace_vq_tests.cpp)核对相同角度码对应的增益和预算。[中侧测试](../../tests/dts_ace_bands_tests.cpp)给两条八维向量分配 24 位。量化级数为 6，索引 2 占 3 位，β 为 −1659/2048。分量预算为 8 和 13 位，余下 3 位用于末轮精化。[单声道测试](../../tests/dts_ace.py)用四条带符号谱线和完整加窗余弦和核对 44.1、48 kHz 的 PCM。

```sh
python3 -B tools/dts_ace_partition.py build/ooa_streams --androidx input.dtsx --pdf ts_103491v010201p.pdf
python3 -B tests/dts_ace.py build/ooa_streams --androidx input.dtsx
python3 -B tests/dts_ace_mp4.py build/ooa_streams --androidx input.dtsx
```

[独立读码](../../tools/dts_ace_partition.py)从流工具取得字节边界，按 `unary21` 与 `per-bin-tail` 计算四对立体声的精化宽度、逐带余额、中侧分区与金字塔的实际占用。下列区间的左右主残差相同，模型 4 从同步帧零配额或模型 1 开始，避开掩蔽估算。纯中端点指显式分区索引等于最大值，零预算带另计。

| 区间 | 规则 | 纯中端点 / 显式分区 | 全部显式分区为纯中的流数 |
| --- | --- | ---: | ---: |
| AU 187–233 | joint | 1,840 / 2,890 | 7 / 188 |
| AU 187–233 | component | 2,877 / 2,889 | 186 / 188 |
| AU 161–162 | joint | 49 / 160 | 0 / 8 |
| AU 161–162 | component | 96 / 160 | 4 / 8 |

AU 187–233 的 `component` 有一个零预算带。AU 233 第三、第四对均在第 3 带、流内第 501 位首次读到非纯中索引 9/10。AU 161 四对均在第 1 带首次出现差异。用 C++ 读取器记录各分区的起点和纯中判定，两种规则的 3,050 和 3,049 处记录分别与 Python 一致。

单独解码 AU 187–233 时，四对信号的左右差二范数与左声道二范数之比从 `joint` 的 0.000669–0.002603 降到 `component` 的 0.00000694–0.00001335。主残差不同的 AU 93–137 对照段为 1.059–1.673。普通与分片 MP4 重封装末段，预卷三个 AU 后与相应裸流 PCM 逐字节相同。左右相似度衡量该样本中的编码特征，实际原始波形和其他精度的分区规则仍需独立参考。整文件以 `unary21`、`per-bin-tail`、`component` 解码时，AU 166 的单声道配额仍会触发非法码诊断。

### 长窗的带内索引

`--ace-partition centered` 在 `component` 基础上，仅对普通精度长窗的带内递归分区采用中心映射。设量化级数为 Q，先按[表 9-94](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=194)读取均匀码 r，再按[表 8-22](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=132)计算 `DecodeCenterMap(Q+1, Q/2, r)`。码 0 表示两半等能，随后交替选择中心右侧和左侧的索引。增益与预算使用同一个映射结果。中侧分区、短窗和高精度向量仍使用直接索引。表 9-94 直接使用 r，按窗型引入中心映射是 OOA 的实验假设。

AU 161 第一对的首带中分量有 48 位。带内分区 Q=160，码 11 映射到 86，两个四维子向量分到 21、20 位，第 1 带从第 365 位开始。其余三对分别从第 375、374、374 位开始。AU 233 第三、第四对在第 2 带的中分量有 55 位。带内分区 Q=256，码 141 映射到 199，子向量预算从 24、23 位变为 26、21 位。第 3 带从第 500 位读到纯中端点 10/10。

[独立读码工具](../../tools/dts_ace_partition.py)还从 AU 138 和 185 的模型 1 开始重建另外两段配额，保留其中四条左右主残差有差异的流。表中记录纯中端点数与显式中侧分区数。最后一列把中心映射扩展到短窗作为对照。

| AU | 编码顺序 | 长窗流数 / 总流数 | `component` | `centered` | 两种窗均重排 |
| --- | --- | ---: | ---: | ---: | ---: |
| 138–160 | 第二、第四对 | 44 / 46 | 658 / 794 | 794 / 794 | 780 / 794 |
| 161–162 | 全部四对 | 4 / 8 | 96 / 160 | 160 / 160 | 140 / 160 |
| 185–186 | 第一、第三对 | 0 / 4 | 60 / 60 | 60 / 60 | 37 / 60 |
| 187–233 | 全部四对 | 4 / 188 | 2,877 / 2,889 | 2,889 / 2,889 | 1,994 / 2,890 |

分离四条立体声流后，C++ 与 Python 对 `component`、`centered` 各 3,903 处分区的频带号、起点和纯中判定逐项相同。长窗的 874 处均为单块频带，短窗的 3,029 处均有两块或更多。该样本无法区分按帧窗型和按频带块数触发的规则。只在长窗 Q=256 的分区重排会留下 185 处非纯中索引，只在长窗 Q<256 时重排会留下 64 处。

[波形测试](../../tests/dts_ace.py)从同步 AU 93 解码到 AU 161，取 AU 139–160 的 PCM。第二、第四对的左右差二范数与左声道二范数之比从 `component` 的 1.290、1.395 降到 `centered` 的 9.36×10⁻⁷、8.41×10⁻⁷。另从 AU 93 解码到 137，两种规则的 PCM 逐字节相同。自写 44.1 和 48 kHz 单声道码流用不同顺序编码三处分区，均恢复相同的四条带符号谱线。原始波形、其他编码器的索引顺序仍需独立参考。使用 `peak` 时，`unary21`、`per-bin-tail`、`centered` 组合在 AU 166 返回 `invalid_ace_golomb_code`。整轨对照见[逐带包络复算](#逐带包络复算)。
