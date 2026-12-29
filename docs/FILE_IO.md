# 本地文件读取与导出

`libooa_io` 提供文件接口 ABI 1.8。目录可列出容器里的其他音轨。裸 E-AC-3 从文件起点的同步字识别，支持逐帧 16 位字交换。目录的采样率与声道数来自首个同步帧，选中节目的实际布局以解码结果为准。PCM 读取和导出使用 [Full SDK](SDK_BUILD.md)。

| 输入 | 文件 | 渲染选择 |
| --- | --- | --- |
| E-AC-3/JOC | 裸流、MKV、MKA、MOV、普通及分片 MP4 | 可重建、绑定和渲染的节目，ID 0–7，默认 0 |
| TrueHD | FBA 裸流（可带 16 字节时间戳）、MKV、MKA、MOV、普通及分片 MP4 | 第四呈现接受 48 和 96 kHz 输入，扬声器按源采样率输出，双耳默认输出 48 kHz，外部滤波器可保持 96 kHz，布局见[支持矩阵](SUPPORT.md)。其他呈现的信号解码见[底层接口](formats/truehd.md) |

CLI 和 `libooa_io` 共用原生 Matroska 与 MP4 索引。目录保留全局流号，未识别的编码名称留空。

Matroska 的 `DiscardPadding` 按整个 Block 结算一次。带裁剪的 E-AC-3 Block 和 TrueHD Block 在还原帧头后最多 64 MiB。TrueHD 文件游标和 CLI 支持帧头剥离。每个 lace 先引用轨道中共用的帧头，再引用自己的载荷。跳转和索引重开沿用相同的字节映射。

## Python

将 SDK 下的 `share/OpenObjectAudio/python` 加入 Python 模块搜索路径。以下示例使用 [full SDK](SDK_BUILD.md) 和一条含 JOC 的音轨。

```python
import ooa

lib = ooa.Library.from_prefix("/opt/ooa")
for track in lib.probe("movie.mkv").streams:
    print(track.index, track.codec, track.language, track.sample_rate)

# 选中全局流号 2，列出其首个完整访问单元中的独立节目。
print(lib.probe("movie.mkv", stream=2).programmes)
with lib.open("movie.mkv", stream=2, programme=0, layout="7.1.4") as audio:
    print(audio.sample_rate, [s.name for s in audio.speakers])
    audio.seek(seconds=1.5)
    while (block := audio.read(1024)) is not None:
        print(block.start_sample, block.sample_count, block.planes[0][0])

result = lib.render_file("room.ec3", "mix.wav", layout="5.1")
print(result.path, result.frame_count)
```

- `stream` 与 CLI 的 `--stream` 相同，视频也占编号。只有一条可用的未加密音轨时可省略。多条候选时，错误中列出可选流号。TrueHD 省略 `programme`，读取器报告 `audio.programme == 3`。
- `probe(path)` 读取目录，未知值为 `None`。E-AC-3 指定 `stream` 或 `programme` 才探测首个完整访问单元。TrueHD 指定 `stream` 时 `programmes` 为空。目录采样率是容器声明值，输出以 `audio.sample_rate` 为准。后续帧仍需逐帧验证。
- `layout` 使用[原生 JOC 布局](SUPPORT.md#扬声器布局)或 `binaural`。双耳输出需要对应的 `oamd_binaural` 或 `truehd_binaural` 能力。
- `read(n)` 返回 1 到 n 帧，允许短读。每个声道是一份 Python 持有的 `array('f')`，关闭后仍可使用。正常排空时返回 `None`，此时 `audio.frame_count` 为最终长度。此前长度可为 `None`。

## 选择原生渲染算法

文件 ABI 1.8 的 `open` 与 `render_file` 接受 `native_profile`。JOC 和 TrueHD 第四呈现均支持此参数。具名布局默认使用核心的 S420/S448 v2，双耳在虚拟 7.1.4 上应用所选算法，再送入滤波器。自定义扬声器使用 ID 6。可用名称见 `lib.capability_report()` 中的 `native_render_profiles` 与 `truehd_render_profiles`。各算法的布局、矩阵和控制范围见[支持矩阵](SUPPORT.md#原生渲染算法)。

```python
options = dict(layout="9.1.6", native_profile="ooa-isf-overlap-v1")
with lib.open("scene.ec3", **options) as audio:
    audio.seek(sample=48000)
    block = audio.read(512)
lib.render_file("scene.ec3", "range.wav", start_sample=48000, frame_count=512, **options)
```

C 宿主先协商文件 ABI 1.8，再设 `ooa_io_config.native_profile_known = 1` 和 `native_profile = OOA_NATIVE_RENDER_OOA_ISF_OVERLAP_V1`。该例用 ID 5 的[有符号重叠近似](rendering-isf-reference.md#有符号重叠算法-id-5)处理 9.1.6 的 ISF。旧前缀及 `native_profile_known = 0` 保留原有选择。Python 向旧文件库显式指定算法时抛出 ABI 错误，当前文件库遇到核心未提供的算法时返回 `OOA_UNSUPPORTED`。缺少矩阵或对象绑定的诊断由解码与渲染阶段给出。

游标在拼接、重放、跨节目切换和跳转时沿用同一算法。TrueHD 磁盘索引只保存源时间与字节位置，可以跨算法复用。解码检查点、渲染增益和双耳滤波历史由各游标分别持有。

## 自定义输出

文件 ABI 1.3 为 `ooa_io_config` 追加 `speakers`。将 `layout` 设为 `OOA_LAYOUT_CUSTOM`，传入 1–64 路有序的 `ooa_speaker` 记录。JOC 需要核心支持 [ID 6](rendering-oamd.md#极坐标输出)，TrueHD 第四呈现还需要核心 ABI 1.107。具名目标和双耳以空数组调用。

`open` 在返回前复制布局，重放、跨编辑跳转及解码器重建沿用该副本。TrueHD 文件索引记录码流位置，同一文件可在不同输出布局间复用。文件导出的浮点 WAV 按数组顺序交织，通道详情由 `ooa_io_info.speakers` 给出。

`ooa_io_info` 保留原有字段偏移，尾部由 16 路扩至 64 路。调用方填写 `struct_size`，至少容纳 16 路或实际通道数中的较大值。容量不足时返回 `OOA_BUFFER_TOO_SMALL`。成功时 `written_size` 止于最后一个可写的完整字段，`required_size` 为当前结构的完整大小。1.2 至 1.8 的函数表大小相同，按库报告的次版本区分。

## JOC 电影时间线

MOV 和 MP4 的每个音频样本承载一个完整的六块访问单元。打开后，`frame_count` 给出编辑后的长度。普通与分片 MP4 使用同一套媒体时钟和电影时钟换算。分片轨允许非零起始时间，后续片必须连续。可按 `stream` 选音轨，再按 `programme` 选轨内节目。

CLI 的 `packet` 行保留容器时钟，单段编辑沿用剪辑起点偏移。`input.frame_origin_ticks` 给出解码帧时钟相对包时钟的起点，单位为 `input.time_base`。把该起点与 `configuration` 和 `frame` 中的时间相加即可还原包时间轴上的位置。这样即使首个 `tfdt` 接近 64 位上限，也能精确表示不足一个媒体刻度的滤波延迟。

多段编辑按电影顺序交付，空编辑输出等长静音。向后重复播放时，游标先尝试复用当前 PCM 块，超出范围则从首个访问单元重建 JOC 和双耳滤波历史。内存只保留当前渲染块及索引，靠近片尾的重复区间可能需要较长预卷。编辑过程中须保持同一音频配置。读到文件结束时还会校验未被编辑选中的尾段。

## TrueHD 时间线与索引

默认读取 48 kHz 的第四呈现。使用 96 kHz 音源时，扬声器和 48 kHz 双耳输出向 Python 的 `lib.open` 或 `lib.render_file` 传入 `native_rates=True`。96 kHz 双耳输出使用同采样率的外部滤波器。若 96 kHz 码流的外层元数据带非零外偏或显式覆盖时长，还需按制作时钟选择 `evolution_clock="pcm"` 或 `"metadata-48k"`。单位约定和诊断见[核心接口](HOST_API.md#truehd-扬声器时钟)。

| 输出 | 文件 ABI 最低版本 | 核心 ABI 最低版本 | `truehd_render_flags` 的采样率标志 |
| --- | --- | --- | --- |
| 扬声器，保持源采样率 | 1.4 | 1.111 | `OOA_TRUEHD_RENDER_96K` |
| 内置双耳滤波器，48 或 96 kHz 输入，48 kHz 输出 | 1.5 | 1.114 | `OOA_TRUEHD_BINAURAL_96K` |
| 外部双耳滤波器，输入和输出均与滤波器采样率一致 | 1.7 | 1.134 | `OOA_TRUEHD_EXTERNAL_FILTERS` |
| 48 kHz 外部双耳滤波器，48 或 96 kHz 输入，48 kHz 输出 | 1.7 | 1.134 | `OOA_TRUEHD_EXTERNAL_FILTERS` 与 `OOA_TRUEHD_BINAURAL_96K` |

文件游标在输出时钟上补偿双耳处理的 255 帧延迟。96 kHz 输入转 48 kHz 输出时，先对 7.1.4 声道床低通滤波并抽取，另补偿 40 帧前瞻。177 帧有效源信号在 96 kHz 输出时保留 177 帧，在 48 kHz 输出时对应 89 帧，末尾从排空块补齐。

```python
with lib.open("film.mkv", stream=2, layout="binaural", native_rates=True,
              index_path="film-2.idx") as audio:
    print(audio.frame_count, audio.stats.index_reused)
    audio.seek(sample=48000)
    block = audio.read(1024)
    print(audio.stats)

lib.render_file("film.mkv", "excerpt.wav", stream=2, layout="binaural",
                native_rates=True, start_sample=48000, frame_count=96000,
                index_path="film-2.idx")
```

### TrueHD 外部双耳滤波器

Python 的 `open` 和 `render_file` 接受 `layout="binaural"`、`external_filters=(left, right)` 和 `binaural_sample_rate=48000` 或 `96000`。每耳提供一组三阶 Ambisonics 滤波器，按 ACN 顺序连续排列 16 个 SN3D 分量的脉冲响应。每条响应含相同的 $L$ 个有限浮点数，$16 \le L \le 2048$，最早的抽头在前。96 kHz 滤波器要求 96 kHz 输入，保留 `native_rates=False`。48 kHz 滤波器默认要求 48 kHz 输入，加 `native_rates=True` 可同时接受 96 kHz。

C 宿主协商文件 ABI 1.7 和核心 ABI 1.134，使用 `OOA_BINAURAL` 和表中的标志。将两个数组填入 `ooa_io_config.binaural_left_acn`、`binaural_right_acn`，并设置 `binaural_values_per_ear=16*L` 和 `binaural_sample_rate`。游标在 `open` 返回前复制系数，跨节目重建时沿用该副本。磁盘索引使用源时间线，可在同一音轨的两种输出采样率之间复用。

### 双耳剪辑和导出

打开时可取得剪辑后的总帧数。`frame_count`、`start_sample`、跳转和导出范围均按 `audio.sample_rate` 计。同采样率输出按源帧保留媒体和静音区间。96 kHz 降至 48 kHz 时按以下规则投影。

- 媒体以第一个 AU 的首个样本为零点。先在源时钟上扣除终止填充、应用 Matroska 的 Block 裁剪或电影编辑，再将每段有效区间 $[a,b)$ 映射到 $[\lceil a/2\rceil,\lceil b/2\rceil)$。每次重复引用独立计算。区间 $[1,2)$ 在输出网格上为空。所有媒体和静音区间的投影均为空时，游标总长度为零，首次读取返回 `OOA_END`。
- 空编辑使用累计电影时间。电影时钟为 $R$ 时，空白 $[u,v)$ 贡献 $\lceil 48000v/R\rceil-\lceil 48000u/R\rceil$ 帧静音。例如 $R=96000$ 时，$[7,10)$ 贡献一帧，$[15,16)$ 贡献零帧。

### Matroska 中的独立节目

TrueHD 第四呈现的 MKV、MKA 文件可按[编码节目边界](formats/truehd.md#跨节目读取-mkv)读取。`open` 和 `render_file` 使用同一选择。C 宿主选段前须协商文件 ABI 1.6。

| Python `segment` | `ooa_io_config.truehd_segment_mode` | 时间线 |
| --- | --- | --- |
| `None` 或省略 | `OOA_IO_TRUEHD_CONTINUOUS` | 要求连续编码时钟，沿用版本 3 索引 |
| 从 0 起的整数 | `OOA_IO_TRUEHD_SEGMENT` | 读取 `truehd_segment` 指定的单段，首个可听帧编号为 0 |
| `"all"` | `OOA_IO_TRUEHD_ALL_SEGMENTS` | 按文件顺序连接可听区间，省略段间时间戳空隙 |

仅单段模式填写 `truehd_segment`，其余模式置零。`programme` 仍选呈现，第四呈现编号为 3。各段分别结算填充与裁剪，重置解码器、滤波历史和 96 kHz 到 48 kHz 的抽取相位。跳转、长度和导出范围按拼接后的输出帧计。导出从起点所在段准备渲染，恰好结束在接缝时会验证上一段的完整编码尾部。

显式选段和拼接使用版本 4 索引，模式和段号参与匹配。相同选择可在不同输出布局间复用，切换选择时重建。`scan_bytes` 按选中节目的压缩字节计。

### 索引复用与预卷

- 默认在内存建表。首次打开扫描完整压缩音轨，从最后一个主同步点解码到末尾以核对终止填充。只有一个主同步点时，这一步会解码全轨。渲染和对象绑定按读取进度验证。
- `index_path` 指向调用方管理的本地文件。索引保存字节位置、可听区间和媒体时钟。复用要求文件身份、大小、修改及变更时间、流号、呈现和版本一致。索引版本 3 还校验 MP4 的完整 `moov` 内容，覆盖编辑列表和采样表。分片 MP4 另校验选中轨的首个 `tfdt` 以及各片中的样本偏移、大小和时长。裸流和 Matroska 各取首尾最多 64 KiB。该校验用于发现时间戳粒度内的改写，覆盖范围外的原地修改仍依赖文件属性变化。校验失败时重建已识别的索引。其他文件受保护。磁盘索引上限 256 MiB，应放在应用可控目录。相邻的新索引与 WAV 同批发布。
- `audio.stats` 报告磁盘命中标志 `index_reused`、建表扫描的基本流字节数 `scan_bytes`、读取与预卷请求的基本流字节数 `read_bytes`、输出时钟上的累计预卷帧数 `preroll_frames` 和当前内存检查点数 `checkpoints`。这些指标单独计量建表扫描与播放，容器头、末段长度核对及物理存储读放大另计。
- 游标保留当前和上一次解码窗口。跳回窗口覆盖的编码区间时可复用 PCM，重复编辑也可命中。解码器、滤波器和运动历史只在当前游标内保存。检查点按需创建，初始间隔 24,000 帧，达到 128 个时保留起点并逐步加大间距。重开可以省去建表扫描，首次远距离跳转仍可能需要从头预卷。切换布局时可复用同一份磁盘索引。

## 文件混音与分支播放

文件 ABI 1.2 在函数表的 `stats` 之后追加三个同步函数。旧宿主可以继续传入 1.0 或 1.1 的完整表大小。调用方在工作线程上提供本地文件、配置和 `ooa_io_pcm_fn`，并在整个调用中保持文件、配置和数组有效。构建缺少相应后端时返回 `OOA_UNSUPPORTED`。

| 函数 | 配置与时钟 |
| --- | --- |
| [`ac4_mix`](formats/ac4.md#主节目与解说混合) | 启用 ASF。裸流用 `OOA_IO_AUTO_STREAM`，MP4 指定轨道索引。按呈现序号或 ID 选择，`switches` 按传输 AU 序号切换主节目、解说或混合。每 2 或 4 个传输 AU 组成一帧时，预卷按完整帧计，切换仍在指定传输 AU 起点生效。解说增益上限 0 dB。电影时间轴要求零预卷、前向无重叠编辑，可含静音段。 |
| [`dts_mix`](formats/dts.md#附加独立节目) | 主输入为裸流、`.dtshd` 或指定流号的容器音轨。容器按完整编码顺序读取，`preroll` 按主节目 AU 计。需要应用 MOV/MP4 编辑列表或 Matroska 裁剪时，使用 [`ooa render --dts-native-mix`](formats/dts.md#exss-0-多资产混音)。可用 `external_path` 附加一路裸流或 `.dtshd`。两路分别选择节目号，`drc_percent` 为 0–100。输出跟随主节目采样率、长度和声道顺序，支持同速及 44.1 ↔ 48 kHz。 |
| [`dts_branch`](formats/dts.md#分支播放) | 传入核心 `ooa_get_api`、`.dtshd` 文件和目标布局。配置的 `profile=0` 选用 `OOA_DTS_NATIVE_AUTO_V1`。区间端点是 `BRANCHPT` 表项序号或 `OOA_IO_BRANCH_START`、`OOA_IO_BRANCH_END`，左闭右开。按数组顺序拼接，允许重复与回跳。首块回调前会校验整条路径并建立全文件索引。 |

`ooa_io_pcm` 提供交错 float 样本和按输出顺序排列的扬声器标识。每块有 `frames × channels` 个样本，`start_sample` 从零起按已交付的帧数累计。采样率和声道身份在一次调用内固定。回调返回前复制需要保留的数据。返回 `OOA_OK` 继续，`OOA_IO_CANCELLED` 取消，其他负状态码传回调用方。取消从首块回调起可用。出错时已交付的块仍由宿主管理。

示例见 [C11 消费者](../tests/io_render_host.c) 和 [Python](PYTHON.md#文件混音与分支播放)。

## 时间与错误

所有位置以每声道输出采样帧计，从零开始。裸流保留 JOC 滤波器响应，Matroska 选取编码有效区间，按码流采样率换算 CodecDelay，每个 Block 的 DiscardPadding 只应用一次。双耳渲染补偿延迟。相同码流的裸流和封装文件可以具有不同的零点和总长度。

`seek(sample=N)` 和 `seek(seconds=T)` 二选一。秒数乘输出采样率后向下取整。返回值是下一帧的位置，可恰好定位到末尾。TrueHD 从目标之前的可用检查点恢复。JOC 当前块内的可听区间按内存索引定位，其他位置从首个访问单元重新解码和预卷。候选读取器准备成功后才替换旧状态。跳转失败或取消会保留原位置和未交付的 PCM。

`seek(sample=N, cancel=callback)` 在预卷过程中同步调用无参数回调。返回真会以 `OOA_IO_CANCELLED` 结束，Python 回调异常原样传回。阻塞的文件读取可能推迟下一次检查。每个游标在工作线程串行使用，多个游标可并行。输入文件在游标存续期间应保持不变，跳转时会复核文件身份。

`ooa.Error.diagnostic` 给出操作阶段、消息和可用的字节位置。解复用位置指向容器读取处。MP4 中的 JOC 探测与解码报告文件字节位置。Matroska 中的 JOC 按所选音轨重组后的基本流计算。核心给出诊断时还提供 `core_stage`、`detail` 和已知的 `bit`。消费过程中遇到错误，后续读取保留这次错误，成功跳转可重新读取。

`render_file` 独立打开输入。`start_sample` 默认为 0，`frame_count` 省略时导出到末尾。指定长度时必须完整读到该区间。目标为新建的浮点 WAVE，临时文件写完后在目标目录通过硬链接发布。目标已存在、文件系统缺少硬链接能力或输出范围越界时，调用失败并清理临时文件。

## C11 宿主

```cmake
find_package(OpenObjectAudio CONFIG REQUIRED COMPONENTS io)
target_link_libraries(player PRIVATE OOA::ooa OOA::ooa_io)
```

包含 [ooa/io.h](../include/ooa/io.h)。以 `ooa_io_get_api(1, 8, sizeof(io), &io)` 获取 `ooa_io_api_v1`。向 `probe`、`open` 和 `render_file` 传入已加载核心的 `ooa_get_api`，JOC 需要核心 ABI 1.6，TrueHD 基础读取需要核心 ABI 1.7 及相应渲染能力。文件 ABI 1.0 客户端仍可传入原函数表和配置大小。ABI 1.1 在 `ooa_io_config` 末尾增加 `index_path`，在函数表末尾增加 `stats`，后者仅适用于 TrueHD。

文件 ABI 1.4 在 `ooa_io_config` 末尾增加 `truehd_render_flags` 和 `truehd_assume_au_offset`。后者取 0 或 1，沿用核心的缺省外偏策略。其他编码保留两个零值。文件 ABI 1.5 复用这两个字段，保持结构大小和偏移。

启用 96 kHz 输入时，按[输出类型](#truehd-时间线与索引)请求对应最低 ABI 并组合采样率和滤波器标志。可以再加 `OOA_TRUEHD_EVOLUTION_PCM`、`OOA_TRUEHD_EVOLUTION_48K` 中的一个。双耳需指定 `layout = OOA_BINAURAL`。游标查询核心的 `OOA_CAP_TRUEHD_BINAURAL` 能力时，自动在这些标志上加 `OOA_TRUEHD_CLONEABLE`。文件库或核心版本过低返回 `OOA_ABI_MISMATCH`，缺少渲染能力返回 `OOA_UNSUPPORTED`，采样率标志与布局冲突返回 `OOA_INVALID_ARGUMENT`。

索引保存编码位置与媒体时钟，48 kHz 每 AU 标称 40 帧，96 kHz 为 80 帧。扬声器、双耳和不同外层时钟可共用同一个版本 3 索引。游标从电影编辑列表恢复静音段的相位，磁盘上的媒体区间始终采用源采样率。即使命中 96 kHz 索引，打开时仍需启用对应的渲染能力。独立索引可在首个 AU 的渲染验证前写入。两个库均应保留到所有游标关闭。

结构体清零后填入 `struct_size`。自动选轨使用 `OOA_IO_AUTO_STREAM`，导出到末尾使用 `OOA_IO_ALL_FRAMES`。目录回调的字符串仅在回调期间有效。宿主分配 `ooa_audio_buffer`，可用逐声道步长写入交错缓冲区。零容量返回 `OOA_BUFFER_TOO_SMALL` 并保留位置。完整调用见 [C11 消费示例](../tests/io_host.c)。
