# MP4 与分片 MP4 中的 MPEG-H 单流检查

```sh
ooa streams inspect mhas movie.mp4 --coded-stream 1
ooa streams inspect mpegh movie.mp4 --coded-stream 1
```

两条命令都按 `moov` 中所有轨道的顺序从 0 编号。示例读取第二轨。单流 `mhm1` 轨按编码顺序为每个 MHAS 包输出一行 JSON。`mhas` 显示包头和容器位置，`mpegh` 另列[配置、场景和裁剪信息](mpegh.md)。在 MP4 输入下两者均先检查整个样本及其帧内配置，样本结构通过后再逐包输出。

`inspect mpegh` 还接受 [`mha1` 裸帧轨](#mha1-独立配置和音频帧)，每个样本输出一行 JSON。两种轨道均可追加 [`--metadata hex`](mpegh.md#oam-与-hoa-原始载荷)，按编码顺序提取 OAM 与 HOA 的原始字节。分片 MP4 可跨 `moof` 追踪片段，单独从续片所在的同步样本开始读取会缺少首片。解码时可显式选择[末片时钟](mpegh-main.md#跨-au-元数据时钟)。同一块的所有片段须位于连续的相依 AU，因而须在下一同步样本之前收齐。

## mhm1 样本与时钟

| 字段 | 语义 |
| --- | --- |
| `mp4_offset`、`mp4_bytes` | 原文件中所属样本的起点与总字节数 |
| `packet_file_offset` | 当前包头在原文件中的绝对字节位置 |
| `offset`、`bytes` | 串联所选轨全部样本后，当前包头的字节位置及含包头的包长。`config_offset`、`scene_offset` 与 `offset` 共用原点 |
| `preroll` | [配置和前置访问单元](mpegh.md#预卷索引)在文件内的起始位为 `8 × (packet_file_offset + header_bytes)` 加各自的位偏移 |
| `mp4_sync` | 容器通过 `stss` 或分片样本标志声明的同步状态，作用于整个样本 |
| `decode_time`、`duration`、`timescale` | 所属样本的媒体解码起点、时长和每秒刻度数，同一样本中所有包共享这组值 |
| `mhac_profile_level`、`mhac_reference_layout` | 可选 `mhaC` 盒声明的级别与参考布局编号，帧内配置另见 `config` |

媒体时钟取自容器，保留 `tfdt` 的起点和样本表给出的时长。检查器逐包报告裁剪指令，保留编辑列表可能裁掉的编码样本。计算片段时长时，每个样本的 `duration` 只计一次。输出范围止于元数据，PCM 解码、裁剪后的样本数与空间渲染另行验证。

## 时钟对照

两种轨道在 `inspect mpegh` 可推导[帧内采样区间](mpegh.md#帧内采样区间)时，按音频帧报告 `clock_delta_ticks`。它等于容器累计时长减去保留样本总数换算的媒体刻度，后者在累计终点取最近整数。解码时间跳变、输出率改变或无法确定帧长时重新开始对照。

`mhm1` 的容器时长应已反映帧内裁剪。例如两个 1,024 点访问单元分别右裁 304 点、左裁 720 点，两段合计保留 1,024 点。媒体时钟与输出采样率相同时，样本表应依次记录 720 和 304，直接采用这两个时长即可。见 [Bleidt 等，第 VII 节图 32–36](https://www.iis.fraunhofer.de/content/dam/iis/en/doc/ame/Conference-Paper/BleidtR-IEEE-2017-Development-of-MPEG-H-TV-Audio-System-for-ATSC-3-0.pdf)。

## 主节目电影时间轴

[`ooa streams decode mpegh-fd`](mpegh-main.md#原生读取器)、[`mpegh-oam`](mpegh-main.md#低延迟对象元数据)、[`mpegh-oam-spread`](mpegh-main.md#对象扩散)、[`mpegh-hoa`](mpegh-main.md#固定环境声场)（含可选的[方向型重构](mpegh-main.md#方向与环境混合声场)）、[`mpegh-bed-hoa`](mpegh-main.md#声床与-hoa-联合输出)、[`mpegh-oam-hoa`](mpegh-main.md#对象与-hoa-联合输出)和[按 AU 选择场景](mpegh-main.md#文件工具按-au-选择)支持上述两种轨道。选择 `--timeline movie` 后，要求解码时间连续且每个 AU 的 `clock_delta_ticks` 为零。相邻 AU 的整数时长可以不同。例如 1 kHz 媒体时钟下，三个 48 kHz 帧中第一帧左裁 96 点，累计终点为 19、41、62 刻度，各帧时长依次为 19、22、21 刻度。

重复和乱序编辑需要先确定可用的 PCM 总长度。`mha1` 每个样本对应 1,024 点。`mhm1` 的媒体时钟达到 48 kHz 时，按累计时长换算点数。低于 48 kHz 时先读帧头和裁剪信息，再执行一次解码。

每个采样周期占用的媒体刻度为分数时，编辑范围按裁剪后的 PCM 总长度核对。以 90 kHz 媒体时钟和 1 MHz 电影时钟为例，左裁 3 点后保留的 1,021 点占 1,914.375 个媒体刻度，样本表记录 1,914。整段编辑最多可取 21,271 个电影刻度，即实际时长向上取整到微秒。

普通文件和分片文件共用[媒体区间映射](../../src/container/pcm_edits.hpp)。一倍速编辑支持空段、重复、重排和分数采样端点。含空段时，片段长度取相邻两个累计电影时刻分别向上取整后的样本序号之差。源起点也向上取整。前段受源长度限制留下的间隔保持静音。`empty_edit_frames` 只统计显式空编辑。分片文件中唯一的零时长、零起点媒体编辑保留全轨 PCM，包括裁剪后短于半个媒体刻度的尾帧。

## mhm1 支持范围

- 支持以 `ftyp` 开始、带 `moov` 的文件，分片需与初始化信息位于同一文件。所选音轨含单个 `mhm1` 样本项，媒体数据来自本地 `mdat`。每个样本最多 64 MiB 和 4,096 个包。独立媒体分片、外部数据引用、加密项、非零合成时间偏移及多样本项超出范围。
- [ISO/IEC 23008-3:2015/Amd.2:2016 §§20.4、20.6](https://standards.iteh.ai/catalog/standards/iso/60c796b0-6954-44cb-9faa-57a477614463/iso-iec-23008-3-2015-amd-2-2016) 定义 `mhm1` 的带内配置和可选 `mhaC`。检查器接受版本 1 的配置记录，核对声明长度，跳过盒内的配置体，以带内配置包建立关联。多流项 `mha2`、`mhm2` 另需多轨关联。
- 每个样本包含完整 MHAS 包和恰好一个音频帧包。主流的裁剪指令与音频帧之间只可交织独立的标签 2049 提示音组。填充包和缓冲信息可放在裁剪前。读取器拒绝局部 CRC16/CRC32 包。支持主流标签 1–16 和使用标签 0 的控制包。新配置重置当前流的场景关联。
- 类型 128–261、390–517 的应用包可使用独立标签。目录保留包的位置，解码时跳过载荷。配置与紧随其后的场景包之间须保持相邻。
- 另支持[提示音标签 2049](mpegh-earcon.md)。每组提示音包须在一个样本内收齐。紧凑导出支持主帧前后的提示音，按[电影时间线](mpegh-earcon.md#电影时间线)导出时要求提示音组位于同一样本的主帧之前。同一提示音序列可跨样本及 `moof`，相邻主帧之间至多一组。标签 2049 的类型 17 结束提示音序列，主标签的类型 17 负责主帧裁剪。
- 文件和每个分片的首样本均须为带配置的同步样本。独立的场景包紧随配置包。按 §20.6.1，后续只要再次传送配置，就须在每个同步样本中传送。全轨只有首样本携带配置时，后续带 AudioPreRoll 的独立同步帧可以沿用首个配置。`config_offset` 仍指向原配置，`packet_file_offset` 指向当前帧。
- 非同步样本沿用已有配置。`independent` 表示音频帧的首位，允许独立帧出现在非同步样本中。同步样本要求该位为 1。沿用配置时顺序解码保留前帧的重叠区，帧内预卷只在初次解码时参与合成。

[ATSC A/342-3 §5.2.2](https://www.atsc.org/wp-content/uploads/2026/04/A342-3-2026-04-MPEG-H-System.pdf#page=13) 还规定广播随机访问点的缓冲信息和配置切换等条件。检查器保留容器的同步声明，未验证完整 AudioPreRoll、即时播放能力或广播配置合规性。

## mha1 独立配置和音频帧

[ISO/IEC 23008-3:2015/Amd.2 §§20.2、20.4–5](https://cdn.standards.iteh.ai/samples/iso/iso-iec-23008-3-2015-amd-2-2016/52f6978bbdc84b58b682714b2deb74dd/iso-iec-23008-3-2015-amd-2-2016.pdf#page=6) 规定每个 `mha1` 样本承载一个裸音频帧，配置位于样本项的 `mhaC` 盒。读取时选择 `inspect mpegh`。`inspect mhas` 专用于带包头的轨道。

- 首行输出 `config` 和配置内嵌的场景。每行的 `config_file_offset` 是文件中配置体的绝对字节起点。`mp4_offset` 对应帧体的文件位置，`offset` 是串联帧体后的字节起点，`bytes` 等于 `mp4_bytes`。裸帧省略 MHAS 包类型、标签和包头位置。
- 预卷配置和前置访问单元的文件位偏移为 `8 × mp4_offset` 加相应的位偏移。索引可落在字节中间。
- `mha1` 和 `mhm1` 的独立帧均可[复用预卷中的对象轨迹](mpegh-main.md#预卷中的对象轨迹)。主节目解码器先恢复对象更新和合成历史，再执行电影编辑。原始载荷检查只列出实际传送的外层 OAM 字节。
- 支持单个样本项、`ChannelCount` 为零、配置版本为 1 且声明级别与配置体一致的轨道。文件及每个分片从同步样本开始。当前范围要求同步样本有独立标志及 AudioPreRoll 扩展。普通独立帧可位于非同步样本。检查器保留 `mp4_sync`，即时播放、`roll` 样本分组、外置 `maeI` 场景及实际解码仍需单独验证。

## 离线验证

[`tests/mpegh_mp4.py`](../../tests/mpegh_mp4.py) 使用自写配置、场景和帧头，逐包对照裸流目录。测试覆盖跨分片切换、媒体时间与文件位置、样本边界、同步声明、配置盒长度及多流拒绝。

另用 FFprobe 9.1 的 `-ignore_editlist 1 -show_packets -show_data_hash sha256` 核对了 4 份 `mhm1` 文件及 2 份 `mha1` 文件，共 12 个样本，覆盖普通和分片 MP4。另对照 `mha1` 的独立配置摘要及其源文件位置。容器时基、解码点、时长、偏移、长度和同步标志一致，按文件位置截取的样本摘要也逐项一致。该对照的单位是 MP4 样本，一个样本可含多个 MHAS 包。
