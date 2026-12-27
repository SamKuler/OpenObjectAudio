# TrueHD 解码与对象渲染

`ooa` 提供四个 TrueHD 离线子命令。`ooa probe` 检查 FBA 访问单元（AU）和 OAMD v0，`ooa truehd decode` 导出兼容呈现或第四呈现的源列，`ooa truehd render` 按内嵌元数据生成 PCM，`ooa truehd seek` 用一次连续解码建立索引，按指定顺序读取多个区间。基础解码只需 C++20 和 OOA 核心，扬声器渲染另需固定版本 libear。安装包和 C ABI 的范围见[支持矩阵](../SUPPORT.md)。

## 使用

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_cli --config Release
build/ooa truehd decode input.thd output.s24le
build/ooa truehd decode --presentation 2 objects.thd compatibility.s24le
build/ooa truehd decode --presentation 3 objects.thd signals.s24le
build/ooa probe --embedded-oamd objects.thd
build/ooa probe input.thd
build/ooa probe --units --require-dynamic objects.thd
build/ooa probe --oamd program.bin objects.thd
build/ooa probe --oamd program.bin --anchor-au 1 --sample-offset 7 objects.thd
```

## 文件工具与容器

`ooa`、`ooa probe`、`ooa truehd decode`、`ooa truehd render`、`ooa truehd seek` 和 `ooa pack truehd` 接受带 [SMPTE 时间戳的 TrueHD 文件](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=35)。先检查字节 4 的 FBA major sync，避免把长度字为 `0x0110` 的 272 字 AU 误认作前缀。确认有前缀时，从文件字节 16 开始处理音频。SMPTE 字段保留给检查器，播放位置仍按音频时钟计算。

普通 FBA 文件的独立检查、解码、渲染与 MAT 封装工具使用文件绝对字节位置。`ooa` 的 `byte_coordinates=elementary`、[跳转索引](../../include/ooa/truehd_seek.hpp)和宿主 API 从首个 AU 计数。随机读取原文件时由工具加回前缀长度。MKV 和 MP4 轨道以及 C 接口只接收编码音频。

Core 和完整 CLI 共用[原生容器读取器](../../src/container/reader.hpp)。读取器为本地 MKV、MP4 和 MOV 建立包索引，[播放时间线](../../src/cli/timed_audio.cpp)按编码 AU 核对时间戳，在解码后应用裁剪和编辑。以下文件命令通过 [C ABI 1.7](../HOST_API.md#truehd-的-c-接口) 还原 PCM 和对象信号。解码可用 `read` 或 `full` SDK，渲染需要相应后端。

```sh
ooa tracks movie.mkv
ooa programmes movie.mkv --stream 1
ooa inspect movie.mkv --stream 1 --output stream.jsonl
ooa decode movie.mkv --stream 1 --base --output compatible.wav
ooa decode movie.mkv --stream 1 --scene --output columns.wav
ooa render movie.mkv --stream 1 --target 7.1.4 --output room.wav
ooa render movie.mp4 --target binaural --binaural-filters oar-direct --output ears.wav
ooa inspect joined.mkv --stream 1 --segment 1
```

`--stream` 是容器中从零起算的全局流索引。有多个可选音轨时用 `tracks` 查看后指定。裸流只有流 0。`programmes` 列出首个 major sync 的呈现和物理子流掩码。`inspect` 按 AU 报告裸流字节坐标、展开的重启时钟和有效帧数，优先检查第四呈现。`decode --base` 读取呈现 2（允许复制低阶兼容音频），`decode --scene` 输出呈现 3 的槽位信号。`render` 要求带对象控制的第四呈现。WAVE 采用浮点 PCM，列顺序沿用 OOA，配套的 `.jsonl` 记录所选轨号、列身份、延迟和渲染设置。WAVE 掩码无法表达该列序时使用零掩码。

四个独立工具也接受 MKV 和 MP4，读取裸流时可省略 `--stream` 或指定流 0。检查器的字节位置和标称样本数针对完整编码音轨。解码和渲染工具的 `--start-sample`、`--frames` 针对容器裁剪后的连续有效帧。AU 可以跨包拆分，规则见表后。解码器处理所有 AU，包括编辑范围以外的音频，保留预测器、对象控制和双耳滤波历史。导出端先补偿处理延迟，再取编码器有效范围与容器区间的交集，最后按用户范围截取。

| 封装 | 验证范围 |
| --- | --- |
| MKV | `A_TRUEHD`，支持单包多 AU、跨 Block 或 lace 拆分的 AU，以及 Xiph、固定长度和 EBML lacing。恢复包头后的每个 Block 上限 64 MiB。正负 `DiscardPadding` 按整个块分配一次，只作用于首字节在本块内的 AU。`CodecDelay` 与块首裁剪重叠时取交集。检查有时间戳的块首相对编码时钟的偏差，允许一个刻度的量化误差。 |
| MP4 | `mlpa`，按轨道 ID 关联样本。兼容单个样本打包多个完整 AU，也接受跨样本拆分的 AU。支持无编辑或 v0/v1 编辑列表。各段时长为正，速率 1×。媒体段起点非负，可以重复同一区间，也可以早于前一段。空编辑（`media_time = -1`）可在开头、中间或末尾，也可连续出现。列表须至少选中一个媒体采样位置。媒体起点使用轨道时基，段时长使用电影时基。 |
| 本地分片 MP4 | 同轨 AU 可跨样本、`trun` 和 `moof` 重组。初始化段含 `moov/mvex`，后接连续的 `moof/mdat`。可将初始化段与按顺序排列的本地 DASH 媒体段拼成一个文件，每段允许在 `sidx` 和 `moof` 前带 `styp`。支持多轨、交错 `trun`、片前或全局 `sidx`、可选 `mfra`。编辑可省略、沿用普通 MP4 的多段编辑条件或采用零起点、零时长、1× 占位项。含空编辑时，列表末项还可以是零时长媒体段，表示从该媒体起点播放到轨道末尾。 |

Matroska 和 Dolby 的 ISO BMFF 说明都要求每个 frame 或 sample 恰为一个 AU。OOA 另兼容把 AU 拆分到多个包的重封装文件。每个 AU 的标称帧数计入其首字节所在的包。含 AU 起点的 Block 或 sample 按其中首个新 AU 的时间戳计时。只含续片的 Matroska Block 按下一 AU 的起点计时，且须无裁剪。

普通和分片 MP4 的样本时长均须为正。[时钟校验](../../src/truehd_sample_clock.hpp)把含 AU 起点的样本和紧随其后的纯续片样本作为一组。分摊时长时，每个 AU 至少占一个刻度。组内首个样本须在最后一个 AU 内结束，给这个 AU 至少留一个刻度，且时长严格短于本组标称时长的向下取整值。组时长和组末累计时钟与标称值之差均须小于一个刻度。一旦时长满足要求，后续字节可在含新 AU 的样本开头补齐。此时继续追加有时长的纯续片会报错，防止把同一终点的两种取整误当作相邻的时间区间。

例如在 48 kHz 轨道时钟下，连续两个 40 帧 AU 分成三个样本。前两个样本分别装入第一个 AU 的首字节和随后的七个字节，第三个样本装入余下字节和第二个 AU。时长 10、30、40 合法，首个 AU 从刻度 0 开始，第二个从 40 开始。时长 10、20、50 会让第二个 AU 提前到刻度 30，读取器拒绝该时间轴。若首个 AU 占满三个样本，第二个 AU 独占第四个样本，时长可以是 10、20、10、40。

普通 MP4 在没有纯续片时沿用累计时钟，末样本可按媒体时长缩短。以 10 kHz 时钟、48 kHz 音频为例，首个 AU 占 9 个刻度，第二个 AU 的前缀占 7 个刻度。若下一样本只装第二个 AU 的余下字节，须再占 1 个刻度，使第二组达到 8 个刻度。若下一样本还含第三个 AU 的起点，普通 MP4 可以沿用刻度 16 作为该起点。分片 MP4 和宿主分段供给还校验每组时长，第二组单独占 7 个刻度时会报错。

读取器跨包核对 major sync 采样率，向解码器交付完整 AU。随机读取和编辑重放的保存点均落在 AU 边界。轨道或节目结束时仍有残缺 AU 会触发错误。用 `--segment` 分段时，新节目的首个 AU 从 Block 的音频载荷开头起算，可跨多个 lace 和后续 Block。读取器先核对续片时钟，取得完整的首个 AU 并校验所有子流的重启信息后确认边界。

分段读取时，最近一个含 AU 起点的 Block 提供计时基准。只含续片的 Block 共用该块所有 AU 的标称终点。每个时间戳相对该终点和相邻 Block 都须满足一个刻度的量化容差。例如采样率为 48 kHz、每刻度 10 微秒时，首个 AU 的 40 个样本占 83⅓ 个刻度。续片时间戳相对块首可在 83 和 84 之间交替，推进到 85 则超出容差。一个 Block 在补齐前一 AU 后又开始新的 AU 时，从该块的时间戳和新起点数重新计时。

`ooa inspect` 读取 MKV 或 MP4 时，`input.time_base` 给出每刻度的秒数（分子、分母）。每个 `frame` 行记录 AU 首字节所在的包。`packet` 是从零起算的音轨包号，选择节目后仍沿用全轨编号。`packet_position` 是包在文件中的位置（MKV 为 Block 位置），`packet_offset` 是 AU 在解封装包内的字节偏移，`packet_pts` 是按上述时基表示的包时间戳。同一 Block 的各 lace 共用 Block 位置。缺少时长信息时，后续 lace 的时间戳为 `null`。

工具只读取完整本地文件。DASH 用例覆盖 [ISO BMFF 媒体段](https://www.w3.org/TR/mse-byte-stream-format-isobmff/#media-segments)的分段头、片内索引和数据位置。播放清单解析、联网获取和码率切换由宿主负责。

每个分片的 `mfhd` 序号从 1 连续递增。每轨在片内最多一个 `traf`。同轨的多个 `trun` 按物理位置递增，后续 run 提供显式 `data_offset`。所有轨的区间精确覆盖该片的 `mdat`，允许音频和视频交错。每轨首个 `tfdt` 定义媒体起点，同轨后续片的 `tfdt` 必须衔接上片终点，PTS 等于 DTS。编辑的媒体起点和导航索引使用绝对刻度，PCM 和跳转位置从首个可听采样点计数。每组时长按本组开始的 AU 数乘以单个 AU 的标称帧数（40、80 或 160）换算。末组仍按标称长度计时，解码器按最后一个 AU 的有效帧数裁剪。

[Dolby 的封装规则 §2.1](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolby-truehd-mlp-bitstreams-within-the-iso-base-media-file-format.pdf#page=6)要求纯音频文件的媒体时钟等于编码采样率。读取器还兼容使用其他轨道时钟的分片。每个 AU 至少占一个刻度，每组的时长和从轨首累计的时间与精确值之差均须小于一个刻度。按轨道时钟核对 `tfdt`、`trun`、`sidx` 和 `tfra`，解码和编辑按原始 PCM 帧计数。例如 48 kHz 的 40 帧在 90 kHz 时钟下占 75 个刻度，在 10 kHz 时钟下可按 8、8、9 个刻度循环。余量跨 run 和分片连续累计。若前两个包各含两个 AU 起点，它们在 10 kHz 时钟下可分别占 16、17 个刻度。16、18 的累计终点也在允许范围内，但第二包的时长误差达到 1⅓ 个刻度，读取器会报错。

选中轨的 `sidx` v0/v1 使用轨道时基，每项直接引用一个 `moof/mdat`，核对字节范围、标称时间与时长。伴随轨的导航偏移只描述自身序列，读取音轨时由共享数据区的实际边界确定分片位置。尾部若有 `mfra`，要求 `mfro` 完整，选中轨每片有一项 v0/v1 `tfra`，校验时钟和 `moof` 位置。三个序号各可占 1–4 字节，定位片内首 run 首样本。该样本可从前一片 AU 的续字节开始，随机读取使用完整 AU 边界上的解码状态。`traf` 号接受实际序号和 FFmpeg 在共享片中写入的 1。

只有媒体段的 MP4 编辑列表按媒体时钟裁剪。每段保留区间为 `[ceil(t × R), ceil((t + d) × R))`，`t`、`d` 是按各自时基换算后的精确秒数，`R` 是音轨采样率。两段在同一 AU 内也能分别截取。编码时钟和滤波器历史贯穿被剪掉的样本，导出和定位使用拼接后的可听帧序号。TrueHD 按取整后的采样序号判断两段是否共用采样，只共用轨道时基上的刻度而没有共同采样时连续播放。读取到轨道末尾时校验编辑范围，允许时长向上取整产生的小于一个电影刻度的误差。

含空编辑时，所有定长段从列表首项起按电影时钟排布。设 `T_k` 为第 k 段在电影时间轴上的累计起点（秒），该段的标称区间为 `[ceil(T_k × R), ceil(T_{k+1} × R))`。相邻段共用同一取整边界。媒体段从 `ceil(t × R)` 起连续取帧。若取整让两个媒体段共用一个采样，该采样按编辑重放再解一次。

轨尾校验使用媒体起点和段时长的精确和 `t + d`，沿用小于一个电影刻度的容差。以 48 kHz 的 320 帧音轨为例，媒体和电影时基均为 90 kHz 时，媒体区间 `[582, 600)` 对应采样位置 `[310.4, 320)`。即使电影时钟分配 10 帧，实际也只取第 311 到 319 帧。`[585, 602)` 超出轨尾两个刻度，读取失败。编码器填充同样在输出前裁掉，紧随其后的空编辑保留原定长度。

空编辑直接输出静音。解码、预测、对象控制和双耳滤波只处理原始媒体。尾部静音接在最后一个延迟补偿后的有效样本之后。`--start-sample` 和 `--frames` 按含静音的实际输出帧计数。导出前先检查所选范围内仅空编辑就必需的最小字节数，逐段写入时再检查实际累计长度。工具先对 64 位静音区间取交集，再以每块至多 65,536 帧写出。

`ooa` 的 JSONL 分开报告编辑表和实际输出。下表的单位均为采样帧。统计只计入空编辑生成的静音，媒体中的零值样本仍计作媒体帧。

| 字段 | 含义 |
| --- | --- |
| `segment.leading_silence` | 编辑表中首个占用采样位置的媒体段之前，空编辑的标称帧数。首个 AU 解码后即可报告。 |
| `end.exported_samples` | 实际导出的媒体与编辑静音总帧数。 |
| `end.exported_leading_silence` | 实际写出的首个媒体帧之前的编辑静音帧数。若媒体全被裁掉，则等于全部导出帧数。 |
| `end.exported_edit_silence` | 实际写出的所有编辑静音帧数，含开头、中间和末尾。 |

例如开头 2 帧空编辑、完全落在编码器填充内的媒体段、3 帧空编辑、6 帧有效媒体和 5 帧尾部空编辑依次排列时，标称开头为 2 帧，实际开头为 5 帧，编辑静音合计 10 帧，共导出 16 帧。`inspect` 只检查编码轨道，保留标称值，三个导出计数均为零。

TrueHD 按 MP4 编辑列表的顺序输出，将媒体段切成若干轮，每轮内的采样区间严格递增。下一段起点早于前一段终点时开始新一轮，例如 A、B、A 分为 [A, B] 和 [A] 两轮，B、A 和倒序排列的 C、B、A 每段各成一轮。倒序排列编辑段指列表顺序倒置，段内仍按 1× 正向播放，现已支持。反向播放段指速率为负、段内采样倒着播放，与零速率停留和其他变速一样仍被拒绝。[DTS 的重复区间](dts-independent.md#quicktime-选轨与剪辑)采用一次解码、多次定位写入。

顺序解复用时，工具按媒体帧序号排列各轮重放起点并去重。最多选取 128 个起点，超过预算时从最早的起点开始，按排序后的位置等距取样。工具在送入起点所在的包前保存状态，同一包只保存一次。每轮从起点或其之前最近的保存点恢复，重读整 AU，隐藏起点前的预滚以及渲染器或双耳滤波器的延迟。采用稀疏保存点时，预滚可能跨越多个包。

新一轮开始时，工具暂存已读到最远位置的状态。重放追到该位置后可以继续向后读新包。最后一轮结束后，工具解完剩余的包，保证整轨至少完整解码和校验一次。主命令行通过 `truehd_clone` 复制解码和渲染状态，双耳输出在创建时启用 `OOA_TRUEHD_CLONEABLE`。独立渲染工具为双耳滤波器保留声床历史。需要读到轨道末尾的轮次会补出滤波器尾部。

重放与乱序读取共用[容器字节映射](../../src/cli/packet_seek_source.hpp)，要求容器字节可直接寻址。顺序解码仅在发生编辑重放时建立映射。内存包括映射表、编辑列表、最多 128 份工作线程副本和一份暂停的最远状态。在自写的测试流上，第四呈现解码器的一份副本约 30 KB，5.1 或 7.1.4 扬声器渲染器的副本约 31 KB，含声床历史的双耳滤波器副本约 22 KB。

工具在 `replay:` 行报告保存的状态数、从最远包回退到保存点的最大帧数以及从保存点到目标采样的最大预滚帧数。`ooa` 将三者写入 JSONL 的 `end` 行，字段依次为 `replay_states`、`replay_distance` 和 `replay_preroll`，`end.frames` 也计入重复解码的 AU。`inspect`、`tracks`、`programmes` 和检查器只按编码顺序读取。

| 两小时 48 kHz 轨道的映射表（每 AU 1,520 字节） | 内存 |
| --- | ---: |
| 一个连续的 `mdat` | 0.1 KiB |
| 每秒一个音频块，其间 4 MB 视频 | 226 KiB |
| 每 0.5 秒一个音频块，其间 2 MB 视频 | 450 KiB |
| 每个 AU 单独交错，其间 16 KB | 66 MiB |

表中数字用模拟的包位置调用映射表统计堆内存得到，与实际文件的块布局有关。最远重放距离取决于编辑列表：最后一段回到轨道开头时，接近整条轨道的长度。本机 Release 构建解码 0.12 秒的自写对象流约为 77 倍实时，可据此粗估重放耗时。

MKV 默认要求全轨时间连续。遇到独立编码节目拼接，可显式使用 `--segment N` 按从零起算的段号分别读取。段内使用 FBA 编码时间，容器按相邻 Block 检查跳变。后续段要求正向时间间隙与完整 major sync 同时出现，所有子流重启时钟和前序校验值均为零。若最近含 AU 起点的 Block 或紧邻的纯续片 Block 的时钟允许用整 AU 丢失与 16 位时钟回绕解释间隙，读取器拒绝该边界。选段后，裸流字节和用户帧范围从本段起算。`segment_pts` 和 `time_base` 记录解封装器给出的首个包时间戳与时基，供宿主定位到原文件。段间空隙由宿主管理。`CodecDelay` 相对整个轨道生效。批量定位时可用 [`--segment all`](#跨节目读取-mkv) 连接各段的可听帧。

文件工具处理本地文件。仅含空编辑的列表、反向播放或变速编辑与网络分段尚待支持。跨包拆分 AU 的读取只用自写码流验证，尚无实际发行文件对照。空编辑只用于 TrueHD，DTS 容器路径仍拒绝。缺少尾索引及外部长度时，完整片边界上的提前结束与正常 EOF 无法区分。选中轨的索引指向错误片段时会拒绝读取。

### 交织的 AC-3 伴随帧

[文件读取器](../../src/cli/truehd_raw.hpp)接受以 48 kHz 大端 AC-3 同步帧开头、紧跟 FBA major sync 的 `.thd+ac3` 文件。按内容识别，流 0 交付 TrueHD。`decode --base` 仍选择 TrueHD 兼容呈现，源列、对象控制和渲染时钟均来自 FBA。`ooa probe`、`ooa truehd decode|render|seek`、`ooa inspect|decode|render`、`ooa pack truehd` 和 `libooa_io` 共用此规则。核心 `truehd_push` 接收连续的 FBA 字节，传输 API 每次接收一个完整 FBA AU。

交织位置按 [Interleave-AC3-TrueHD-Streams 1f29cf9](https://github.com/digitalaudionerd/Interleave-AC3-TrueHD-Streams/blob/1f29cf9b4174e4d8bf26fc6f9da43aa9a1954dbc/interleaveDolbyStreams.py#L92-L148) 的文件排列验证。以 48 kHz 为时基，每个 AC-3 帧占 1536 个刻度，48、96、192 kHz TrueHD 的每个 AU 均占 40 个刻度。完整文件中，第 $j$ 个伴随帧放在第 $\lceil 1536j/40 \rceil$ 个 AU 前，编号从零起算，前六处为 0、39、77、116、154、192。最后一组至少含一个 AU。

切片可从任一伴随帧开始，紧随其后的 AU 须含 major sync。令 $p$ 为切片首个 FBA 时刻相对首个伴随帧的滞后量。由于 $\gcd(1536,40)=8$，可取 $0,8,16,24,32$ 个刻度。片内第 $j$ 个伴随帧应在第 $\lceil (1536j-p)/40 \rceil$ 个 AU 前。读取器按实际间隔收窄候选范围，整条序列至少与一个相位吻合。短片可能符合多个相位，其已裁去的部分无法由当前字节确定。

交织边界可能同时允许下一帧是 AC-3 或 FBA。此时读取器依据[子流目录与同步字](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=15)区分。以帧首为字节 0，FBA 的字节 4 在 major sync 为 `0xf8`，在 minor sync 的次高位为 `restart_nonexistent[0]=1`。48 kHz AC-3 对应的 `fscod=00`。因此即使 FBA 长度字恰为 `0x0b77`，两种帧仍可区分。后续各帧继续按原格式校验。

伴随帧使用相同的比特流 ID、声道模式与 LFE 标志。读取器逐帧检查 AC-3 帧头、长度及 [ETSI TS 102 366 §6.10.1](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=87) 的两段 CRC。伴随帧缺失、重复、尾部孤帧、校验错误或配置变化会中止导出。该范围限于已解复用的本地文件，光盘、M2TS 输入及其他交织规则待验证。

- `ooa probe --units` 的 `offset` 和汇总 `bytes` 使用文件坐标，`elementary_bytes` 为 FBA 总长，`companion_frames` 为 AC-3 帧数。
- `ooa inspect` 的 `interleaved_ac3=true` 标记交织输入。逐 AU 的 `file_position` 使用文件坐标，`source_byte_offset` 使用连续 FBA 坐标。`end` 行给出 `companion_frames` 和 `companion_bytes`。交织层错误指向文件字节，FBA 解码与对象渲染错误指向 FBA 字节。
- [`ooa pack truehd`](../TRANSPORT_API.md#文件工具与物理格式) 检查伴随帧后只将 FBA 送入 MAT 1.0 封装器。`access_units` 统计 FBA AU，`companion_frames` 和 `companion_bytes` 分别统计分离出的 AC-3 帧数与字节数。伴随帧、FBA 和 MAT 时钟错误均定位到原文件中的帧首，尾部缺少 AU 时指向文件末尾。
- [区间读取](../../tools/truehd_seek.cpp)与[文件游标](../../src/io/truehd_map.hpp)在每处伴随帧之后登记新的文件区间。跳转时恢复同一 FBA 预测器、待激活的对象事件和滤波历史。

[回归测试](../../tests/truehd_containers.py)覆盖两段 CRC、96 kHz 外偏和时长、末 AU 裁剪以及物理字节定位。独立交织工具使用 FFmpeg 9.1 编码的自写脉冲，48、96、192 kHz 三组共 1,155 个 AU，215,046 个声道样本与编码前整数一致。另用两组自写 96 kHz 第四呈现，每组 391 个 AU、31,217 个有效源样本。分别按 `pcm` 和 `metadata-48k` 约定提前一个 AU 写入十次换位，跨过伴随帧与重启点后生效。5.1 输出与 129 步渐变公式的最大绝对误差低于 $2.1 \times 10^{-8}$，双耳输出与同一 FBA 裸流的连续渲染逐字节一致。

三档兼容输入的五种起始相位共 15 个切片，437,965 帧均与编码前整数相同。两种外层时钟的 96 kHz 第四呈现按五种相位分别切片，5.1 与双耳渲染的 220 个区间与相应构建中从同一重启点起读的裸流一致。

## 乱序读取

```sh
cmake --build build --target ooa_cli --config Release
printf '48000 512\n120 240\n48000 512\n' > ranges.tsv
build/ooa truehd seek --presentation 3 --ranges ranges.tsv objects.thd signals.f32le
build/ooa truehd seek --target binaural --filters oar-direct --ranges ranges.tsv movie.mkv ears.f32le
build/ooa truehd seek --target 7.1.4 --stream 1 --interval 24000 --max-checkpoints 128 \
  --ranges ranges.tsv movie.mkv room.f32le
```

[读取工具](../../tools/truehd_seek.cpp)按行接收从 0 起算的开始帧和正帧数，以空格或制表符分隔。每行对应容器裁剪后可听时间线上的半开区间。MP4 编辑重放时，后续轮次的输出帧映射回较早的编码帧，读取器按一般跳转从最近的检查点恢复。允许倒序、重叠与重复。输出按请求顺序拼接为交织 f32le，只创建新文件。区间越界或解码失败时删除整批输出。默认和 `--segment N` 模式完整解码所选音频。`--presentation 0…3` 保持 C 接口原始列序，整数按 2²³ 归一化。7.1 的侧环绕在后环绕之前，与 s24le 文件工具的顺序不同。`--target` 选择扬声器或 `binaural`，支持与渲染工具相同的 `--profile` 和 `--assume-au-offset`。扬声器输出沿用[渲染时基](#事件与状态)，可指定 `--evolution-clock`。双耳可用 `--filters` 选择固定滤波器。

`--interval` 默认 24,000 帧，检查点落在达到间隔后的首个 AU 边界。`--max-checkpoints` 默认 128，包含流首。达到预算时保留流首与其后每隔一个的检查点，实际间隔加倍。设为 1 时每次从头重放。JSON 的 `frames` 为可听总帧数，`indexing_ms` 与 `ranges_ms` 分别记录初始化和批量读取时间，`preroll_frames` 为各次恢复到目标帧的预滚总量，`bytes_read` 仅统计查询阶段提交给缓存的 FBA 字节（含预取）。空编辑在索引中只占一个输出区间。建表后仅读取空编辑时，`bytes_read` 为零。

[容器字节映射](../../src/cli/packet_seek_source.hpp)合并物理连续的包，按文件位置变化记录区间。MKV 的每个 lace 使用索引中的有效载荷偏移。采用 Header Stripping 的轨道把每个 lace 映射到两个文件区间，依次读取共享的 ContentCompSettings 帧头和该 lace 的有效载荷。顺序解码、索引跳转和缓存重开还原相同字节。相邻裁剪段连续解码。计入双耳前瞻后，裁剪区内的快照可跳过至少一个完整 AU 时，读取器直接恢复后段的解码与对象状态。索引占用包括受限的工作线程副本，以及随文件中物理断点和可听区间增长的映射表。索引只在本次打开期间有效。宿主边播放边建索引见 [C++20 读取接口](../HOST_API.md#truehd-随机读取)。

双耳快照保留当前未满的输入块、待交付的两路输出和最近 `ceil(L/256)` 个完整输入块，其中 L 是所选滤波器长度。96 kHz 转 48 kHz 时，快照另保留低通滤波历史和抽取相位。恢复时按时间顺序重建卷积历史，补偿 255 或 295 帧延迟，最后一个区间可取排空块的有效前缀。`ooa truehd seek --target binaural` 还可用 `--head-poses FILE` 预排头部轨迹。每行按 `frame w x y z` 给出编辑前的 48 kHz 帧号和单位四元数。重复编辑沿用原帧的姿态。双耳快照较大，长文件可用 `--max-checkpoints` 限制内存占用，例如从 32 个开始。滤波器历史的恢复在宿主工作线程运行。

运行[乱序对照](../../tests/truehd_seek.py)的 `--measure` 模式可复现 40.96 秒自写信号的 24 个区间。该用例跨越重启点、时钟回绕和已排队的对象更新。它将每批 PCM 与连续渲染切片逐字节比较，打印不同快照预算的建表、回读时间和读取量。性能随机器和文件缓存状态变化。

```sh
python3 -B tests/truehd_seek.py build/ooa_truehd_seek build/ooa_truehd_render --measure
```

一条 1,966,080 帧的 48 kHz 裸流占 39,015,032 字节。固定 24,000 帧初始间隔，上述 5.1 用例每轮输出 12,256 帧。下表只计查询阶段的逻辑读取量，三组另需相同的一次顺序建表。短文件只取一个靠前区间时，宿主可直接解到目标位置。

| 快照预算 | 实际保留 | 预滚帧数 | 查询读取字节 |
| ---: | ---: | ---: | ---: |
| 1 | 1 | 20,761,349 | 412,394,736 |
| 64 | 41 | 601,349 | 12,363,688 |
| 128 | 82 | 337,349 | 7,135,040 |

### 跨节目读取 MKV

`ooa truehd seek --segment all` 沿用单段读取的独立重启判定，按文件顺序连接各段的可听帧。若前两段分别有 257 和 416 帧，区间 `256 2` 返回前段最后一帧和后段第一帧。段间时间戳空隙占零帧。

```sh
printf '672 1\n256 2\n0 673\n256 2\n' > ranges.tsv
ooa truehd seek --stream 0 --segment all --target 5.1 --ranges ranges.tsv joined.mkv slices.f32le
```

[文件 ABI 1.6](../FILE_IO.md#truehd-时间线与索引) 的 `open` 和 `render_file` 共用这些节目边界。Python 的 `segment=0` 选择第一段，`segment="all"` 连接各段，省略时要求全轨时钟连续。段号标识独立编码的节目，`audio.programme` 仍为第四呈现的编号 3。跳转、读取和导出都使用选段后的输出帧序号。打开游标时，从首个含匹配 OAMD 的可听节目取得输出布局。若各段均被裁空，则从含匹配 OAMD 的节目取得布局，首次读取返回结束。指定导出起点时，读取器直接在起点所在的节目准备渲染。导出末端恰好落在接缝时，读取器先检查前段被裁掉的尾部，再发布文件。

每段各自应用 Block 裁剪与编码器尾部填充。全轨的 `CodecDelay` 只计一次。每次进入新段重新建立预测器、对象更新和双耳滤波历史，头姿文件的帧 0 对应各段的第一个编码采样点。96 kHz 转 48 kHz 的双耳输出按各段自己的偶数采样位置抽取，先将各段媒体区间的两端向上取整到 48 kHz，再累计输出帧数。裸信号输出要求所有读到的段具有相同顺序的扬声器或第四呈现槽位。若源列不同，可用固定的 `--target` 或 `--layout-file` 渲染。

建表时遍历一次容器，检查 AU 头、时钟和重启边界，解码各段最后一个重启区间的源信号以确定尾部有效长度。渲染目标另检查所读节目是否含绑定到源列的 OAMD。查询阶段仅对请求涉及的节目从段首或已有检查点解码，按需推进到目标及所需滤波前瞻。未读区间的其余音频与控制需要完整解码才能验收。每次切换节目释放上一段的检查点，`--max-checkpoints` 限制当前段的快照数。

索引按解码器实际消费的 FBA 字节判断节目结束，预取的字节只进入读取缓存。解出最后一个 AU 后，索引在交付该块的任何样本前使用解码器副本检查待生效更新和声明时长，原读取器继续交付剩余 PCM 和双耳滤波尾部。例如 40 帧的 AU 被容器裁掉末帧时，样本 39 上的更新仍有效，样本 40 上的更新已越界。编码器尾部填充则直接缩短更新可用的源区间。

JSON 的 `segments` 按段号列出起始输出帧 `first`、有效长度 `frames` 和原始起点 `segment_pts`。整段裁空时长度为零。各段共用 `time_base`。顶层 `frames` 为总有效长度，`checkpoints` 为单段快照峰值，`bytes_read` 只计查询阶段的读取量。`--binaural-96k` 另报告全轨有效源帧合计、源率和滤波延迟。

[跨段测试](../../tests/truehd_seek_container.py)覆盖六档兼容采样率、两种 96 kHz 外层时钟、跨 lace 的起始 AU、整段裁剪、同宽异序的槽位以及倒序和重复读取。三段 96 kHz 自写向量的扬声器输出分别有 300、0、312 帧，双耳输出分别有 150、0、156 帧。

[头姿测试](../../tests/truehd_seek_binaural.py)把两个 96 kHz 节目的首个 AU 分别拆到两个和三个 Block 中，首段的长度字段也跨越了 Block 边界。两段都逐路激励 7.1.4，首段保留源区间 `[3,1667)`，次段保留 `[7,1680)`，双耳输出分别为 832 和 836 帧。参考值从编码前的 12 列信号开始，用[离线卷积](../../tests/fixtures/mix_resample.py)取偶数采样点，给场景接口一次送入完整声道床和同一条头姿轨迹，再按节目裁剪。跨段、倒序与重复读取的 PCM 均与参考值逐字节一致。两条路径共用 liboar。

## 宿主分段供给

所有 SDK 配置均提供 [C ABI 1.104](../HOST_API.md#truehd-宿主分段供给) 和 [Python](../PYTHON.md#truehd-分段供给) 入口。构建树内的 C++20 接口为 [`ooa::TruehdSegmentFeed`](../../include/ooa/truehd_segments.hpp)，它属于核心库，不依赖 FFmpeg。宿主负责解析播放清单、联网取数和切换码率，把初始化段和各媒体段分别交给读取器。读取器决定下一段取哪段，核对每段内容，再按播放顺序交出完整 AU，供 `truehd_push` 或 `TruehdDecoder` 使用。Python 可通过 [`decode_feed`](../PYTHON.md#直接输出-pcm) 将就绪的 AU 连续解码为 PCM。以下步骤采用 C++ 方法名。

1. `initialize` 读取初始化段，要求含 `ftyp` 和带 `mvex` 的 `moov`。读取器选取唯一的 `mlpa` 轨，也可由宿主按轨道 ID 指定。采样率按 `mlpa` 的 32 位整数解释，并与 `dmlp` 的 format_info 核对。初始化段不能含样本。编辑列表只接受零起点、零时长、1× 的占位项，其他编辑返回 unsupported，由宿主在时间轴上处理。每次初始化都会清空队列并作废旧票据。初始化段和每个媒体段分别受 `max_segment_bytes` 限制，默认 16 MiB。
2. `schedule` 按播放顺序登记段号。段号由宿主定义，在尚未交完的段中保持唯一。段号索引覆盖整个待处理队列，单次登记的查重成本为 O(log N)，N 为队列长度。跨段 AU 的前缀和中间续片退出请求窗口后，段号保留到该 AU 拼接完成或相应段撤回。登记完全部段后调用 `end_of_stream`，已登记的请求仍可完成或重试。
3. `next_request` 在窗口内给出最早待取的段，并附一张票据，窗口默认 4 段。窗口只计在途、暂存和正在交付的段，宿主自行控制提前登记的段数。
4. `deliver(ticket, bytes)` 一次交付整段，或用 `deliver_chunk(ticket, bytes, final)` 按字节顺序追加。同一票据的块可切在任意字节处，不同票据可交错送入。末块标记 `final=true`，允许用空末块收尾。读取器在末块到达时校验整段，所有块合计受单段字节上限约束。
5. `next_unit` 按序返回完整 AU，附带首字节所在段号、段内偏移、解码时间、时长、连续区编号以及是否需要先重启解码器。视图在下一次修改读取器的调用前有效。读至空结果时检查 `error()` 和 `finished()`，两者均为空或假时等候后续数据。

| 情形 | 处理 |
| --- | --- |
| 乱序返回 | 后面的段先到时，读取器在窗口内暂存，等前面的段到齐再按顺序交出。窗口同时限制在途和暂存的段数。 |
| 取数失败与重试 | `fail`、累计字节超限或整段结构校验失败均清空已收字节，计一次尝试，再从段首重新请求。尝试用尽（默认 3 次）后报告 fetch_failed，停止请求和交付。多个请求耗尽尝试时，`error()` 保留播放顺序最早的失败。 |
| 取消与重排 | `cancel` 清空本次取数的所有块，下一次沿用当前尝试次数。取消或替换票据后的迟到数据返回 stale。`drop_from` 删除指定段及其后所有段，清除这些段引起的错误。仅含 AU 前缀或中间续片的段也可撤回，读取器恢复此前的字节、时钟和重复片记录。已经交出数据的段须先读完，即使它交出的首个 AU 起于上一段。 |
| 重复片 | 已完成票据的后续 `deliver_chunk` 返回 stale。用 `deliver` 重传同一票据的整段时，暂存段按字节比较，最近 `4 × window + 16` 个已交付段按长度和 64 位 FNV-1a 指纹比较，更早的票据返回 stale。匹配时返回 duplicate，内容冲突时返回 invalid_data 并保留先到的一份。片段按 `mfhd` 序号、`tfdt`、长度和指纹与当前连续区最近 64 个片段比对。匹配的片段跳过并计数，其余序号未递增的片段报错。指纹只用于识别重传，宿主负责内容认证。 |
| 时间轴断点 | 未声明断点时，`tfdt` 必须接续上一片的结束时间。向后跳报告 gap，向前退报告 overlap，并给出段号和片段偏移。`schedule(n, true)` 声明断点，从该段开始新的连续区，`tfdt` 和 `mfhd` 可以重新起算，首个 AU 必须是 major sync。 |

媒体段可带 `styp`、单级 `sidx`、`emsg`、`prft`、`free`、`skip` 和 `ssix`，其余为成对的 `moof/mdat`。`sidx` 的每个引用须覆盖整片，读取器核对引用大小、时长与 `tfdt`。片内轨号须在 `trex` 中声明。选中轨每片只有一个 `traf`，且必须带 `tfdt`。数据偏移相对 `moof` 或前一个 `traf` 的数据末尾，显式 `base_data_offset` 依赖整文件位置，返回 unsupported。各轨道的 run 须位于对应的 `mdat` 内，彼此分离。读取器检查 AU 长度、major sync 标记与采样率，解码器负责校验码流内容。

选中轨沿用[文件读取的 MP4 计时规则](#文件工具与容器)。样本可以只含一个 AU 的续字节，也可以接完上一 AU，再容纳多个 AU 和下一 AU 的前缀。跨 run、片或媒体段时只保留一个未完成的 AU，长度字段、major sync 和采样率字段均可拆开。段末的前缀释放请求窗口名额，窗口为 1 时也能取下一段。重复片在拼接前跳过。读取器在声明的断点前检查前缀，跨断点拼接会报错。

每个连续区的解码时间从首个 `tfdt` 起算。单个标称 AU 至少占一个媒体时钟刻度。读取器按 AU 起点数计算标称时长，分别检查每组样本和连续区累计时长，误差均须小于一个刻度。组内各 AU 的时长优先向下取整。若累计误差将达到一个刻度，或余下所有 AU 都须向上取整才能到达组末，则当前 AU 向上取整。等待续片时按允许的最晚组末时间分配先行 AU 的时长，最后一个 AU 的时长由续片实际补齐。小数余量跨片、跨段保留。

容器结构错误在整段交付时报告。AU 边界取决于前段的尾部，读取器在 `next_unit` 中按序核对 AU 头和时间轴。任一检查失败时保留此前各段的时钟和未完成 AU，可用 `drop_from` 删除出错段后重排。流尾仍有残片时，排空后 `error()` 报告首字节段号和偏移，`finished()` 为假。已交出部分数据的段若需从头重读，宿主须重新初始化。

[脚本工具](../../tools/truehd_segments.cpp)逐行重放宿主调用并输出 JSON。`chunk TICKET PATH [final]` 追加字节，`drain [COUNT]` 可限制本次读取的 AU 数。

```sh
cmake --build build --target ooa_truehd_segments --config Release
build/ooa_truehd_segments host.script out/
```

[分段供给测试](../../tests/truehd_segments.py)用自写的 186 个 AU 构造 6 个媒体段，覆盖 48 kHz、90 kHz 和 10 kHz 媒体时钟、段内多片与多 run、乱序返回与窗口、失败重试、取消后迟到、内容不合格、尝试用尽后删除重排、重复段与重复片、未声明的 gap 和 overlap、两种声明断点以及断点处缺少 major sync。跨段用例核对分块交错、跨多个纯续片的 AU、前缀与中间续片撤回、重复片、断点和流尾残片，以及每个 AU 首字节的物理位置与时间。输出 AU 与原裸流逐字节一致，各连续区单独解码后与对应裸流切片的 PCM 相同。加 `--ffmpeg` 时，再用 FFmpeg 的 DASH 封装器生成初始化段和媒体段，按每个请求窗口的倒序送入，输出 AU 和解码后的 PCM 均与原裸流一致。[fuzz 目标](../../tests/fuzz/README.md) `truehd_segments` 以任意顺序调用这些入口，核对交出的 AU 长度、连续区编号和解码时间。测试数据均为自写码流和本地生成的分段，尚未用 CDN 或直播服务的真实分段验证。

## 第四呈现渲染

按[构建说明](../../README.md)准备 libear 和可选的 [ISF 矩阵](isf.md)。扬声器渲染独立于 FFmpeg、KISS FFT 和 JOC。裸流须从首个 FBA major sync 开始，输出保留 48 或 96 kHz 的源采样率。两档共用床、动态对象和 ISF 的路由与增益计算。下例从 48 kHz 输入导出整段 7.1.4 和从第 2 秒起的一秒 5.1。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DOOA_LIBEAR_PREFIX="$LIBEAR" -DOOA_ETSI_ISF_TABLES_DIR="$ISF_TABLES"
cmake --build build --target ooa_cli --config Release
build/ooa truehd render --target 7.1.4 objects.thd room.f32le
build/ooa truehd render --target 5.1 --start-sample 96000 --frames 48000 objects.thd excerpt.f32le
```

若 96 kHz 输入的 Evolution 偏移和覆盖时长以源 PCM 样本为单位，可用 `ooa truehd render --target 5.1 --evolution-clock pcm input96.thd room96.f32le`。其他来源按[事件与状态](#事件与状态)选择时基。

输出为无文件头的小端交织 float32。每列源整数乘以 `2⁻²³` 后混音，保留叠加产生的峰值，电平可超出 ±1。仅创建新文件。切片按有效 PCM 帧从零计数，起点包含在内，省略帧数时取至流尾。命令行从流首重放并检查完整输入，越界、解码或写入失败时删除本次部分输出。

| `--target` | PCM 列顺序 |
| --- | --- |
| `2.0` | L R |
| `5.1` | L R C LFE Ls Rs |
| `7.1` | L R C LFE Ls Rs Lb Rb |
| `5.1.2` | L R C LFE Ls Rs Tsl Tsr |
| `5.1.2-top-front` | L R C LFE Ls Rs Tfl Tfr |
| `5.1.4` | L R C LFE Ls Rs Tfl Tfr Tbl Tbr |
| `5.1.6` | L R C LFE Ls Rs Tfl Tfr Tsl Tsr Tbl Tbr |
| `7.1.2` | L R C LFE Ls Rs Lb Rb Tsl Tsr |
| `7.1.4` | L R C LFE Ls Rs Lb Rb Tfl Tfr Tbl Tbr |
| `7.1.6` | L R C LFE Ls Rs Lb Rb Tfl Tfr Tsl Tsr Tbl Tbr |
| `9.1` | L R C LFE Ls Rs Lb Rb Lw Rw |
| `9.1.2` | L R C LFE Ls Rs Lb Rb Lw Rw Tsl Tsr |
| `9.1.4` | L R C LFE Ls Rs Lb Rb Lw Rw Tfl Tfr Tbl Tbr |
| `9.1.6` | L R C LFE Ls Rs Lb Rb Lw Rw Tfl Tfr Tsl Tsr Tbl Tbr |

Full 构建支持 `ooa truehd render --layout-file speakers.json input.thd output.f32le`。输出 1–64 路，按[极坐标布局文件](../rendering-oamd.md#极坐标输出)的数组顺序交织，使用 `ooa-polar-v1`。[TrueHD C 读取器](../HOST_API.md#truehd-自定义输出)和 C++ 索引从 ABI 1.107 起支持相同几何。Full 的 `ooa render` 可输出 WAV，`ooa truehd seek` 可按区间拼接小端 float32。

```sh
ooa render movie.mkv --layout-file examples/layouts/22.2.json -o room.wav
printf '96000 512\n24000 256\n' > ranges.tsv
ooa truehd seek --layout-file examples/layouts/22.2.json --ranges ranges.tsv movie.mkv clips.f32le
```

`--profile` 默认采用 [`native-room-s420-s448-v2`](../rendering-oamd.md)。可选 [`ooa-room-v1`](../rendering-ooa-room.md) 和 [`ooa-isf-reference-v1`](../rendering-isf-reference.md)。活动的 ISF 槽位需要相应矩阵。活动 ISF 可显式选择 [`ooa-isf-overlap-v1`](../rendering-isf-reference.md#有符号重叠算法-id-5) 近似计算六种扩展目标的发送。9.1.6 另可选择 `ooa-isf-916-approx-v1`。默认算法在这些布局遇到活动 ISF 时报告 `missing_isf_matrix`。在 ID 1–5 下，TrueHD 明确提供 LFE 和 LFE2 两列时，各自按对象增益送入同一 LFE，立体声目标丢弃两者。JOC 的低频绑定条件单独定义。

### 耳机输出

在上述扬声器构建中配置 [liboar](../../third_party/oar/README.md) 和 [libiamf](../../third_party/iamf/README.md) 的固定前缀后，第四呈现先按源采样率渲染至 7.1.4，再按扬声器身份送入双耳滤波器，输出顺序为 L、R。内置滤波器输出 48 kHz，[外部双耳滤波器](#外部双耳滤波器)另支持 96 kHz 原速输出。仅在 96 kHz 转 48 kHz 时，每列先经过 161 抽头的对称 Kaiser 窗低通滤波，再从首个 AU 的样本零开始保留偶数采样点。双耳处理使用声道床的空间信息，逐对象耳机混音指令仍待支持。启用原生 IAMF AAC-LC 解码时还需 KISS FFT。

```sh
cmake -S . -B build -DOOA_OAR_PREFIX="$OAR" -DOOA_IAMF_PREFIX="$IAMF" \
  -DOOA_KISSFFT_PREFIX="$KISSFFT"
cmake --build build --target ooa_cli --config Release
build/ooa truehd render --target binaural --filters oar-direct objects.thd headphones.f32le
```

使用内置滤波器时，主命令按音轨采样率选择处理路径。独立工具使用 `--binaural-96k` 接收 96 kHz 输入，支持裸流、Matroska、普通及分片 MP4。以下示例的区间长度为 10 毫秒。

```sh
ooa render objects96.thd --target binaural -o headphones.wav
ooa truehd render --target binaural --binaural-96k objects96.thd headphones96.f32le
printf '0 480\n' > ranges.tsv
ooa truehd seek --target binaural --binaural-96k --ranges ranges.tsv objects96.thd slices.f32le
```

原速输出保留源区间 $[a,b)$，96 kHz 转 48 kHz 时投影为 $[\lceil a/2\rceil,\lceil b/2\rceil)$。电影空编辑用累计时刻在输出率下分别向上取整，再取端点差。即使相邻媒体段只选中一个被抽去的样本，空编辑仍保留对应时长。主命令仅在 96 kHz 转 48 kHz 的双耳模式下报告 `end.source_frames`，其中包含解码重放，`end.exported_samples` 统计实际交付的输出帧，含静音。外层有非零偏移或显式时长时，按编码来源选择 `--evolution-clock pcm` 或 `--evolution-clock metadata-48k`。

`--filters` 可选 `oar-ambient`（默认）、`oar-direct` 或 `oar-reverberant`。文件工具补偿双耳卷积的 255 帧延迟，96 kHz 转 48 kHz 时再补偿低通的 40 帧前瞻。末尾排空滤波器。C++ 的 `TruehdRenderer` 交付扬声器 PCM，双耳处理由文件工具调用场景后端完成。

#### 外部双耳滤波器

核心 ABI 1.134 的 `truehd_create` 和 [C++20 索引](../../include/ooa/truehd_seek.hpp)接受宿主预先计算的三阶 ACN/SN3D 响应。先以 `OOA_CAP_TRUEHD_BINAURAL` 和下表中的 `required_flags` 查询能力。创建时沿用相同标志，选择 `OOA_TRUEHD_FOURTH`、`OOA_BINAURAL`，将 `binaural_filters` 留空。

| `required_flags` | `binaural_sample_rate` | 源 → 输出 | 延迟（输出帧） |
| --- | ---: | --- | ---: |
| `OOA_TRUEHD_EXTERNAL_FILTERS` | 96000 | 96 → 96 kHz | 255 |
| `OOA_TRUEHD_EXTERNAL_FILTERS` | 48000 | 48 → 48 kHz | 255 |
| `OOA_TRUEHD_EXTERNAL_FILTERS \| OOA_TRUEHD_BINAURAL_96K` | 48000 | 48 或 96 → 48 kHz | 255 或 295 |

`binaural_left_acn`、`binaural_right_acn` 各指向 16 行连续的有限 float32。每行有 L 个抽头，L 为 16–2048，两耳等长，`binaural_values_per_ear = 16 * L`。下标 `k * L + i` 表示 ACN 分量 k 延迟 i 帧的系数。创建时复制两组数据，保持原始增益与起点，重置和克隆沿用这份副本。测量数据需先由宿主转换为相应采样率的球谐响应。

7.1.4 声床按[虚拟扬声器方向](../rendering.md#双耳输出)编码，LFE 位于方位 0°、仰角 −30°。球谐声场随[头姿](../rendering.md#头部姿态)旋转，再按每耳 16 行响应分别卷积、求和。固定处理块为 256 帧。每个 AU 的第 i 个交付样本对应 `output_sample + i - delay_samples`。最后的 `truehd_finish` 交付一个 `filter_tail` 块，含延迟的节目末段及 L − 1 帧余响，长度为 `delay_samples + L - 1`，下一次调用返回 `OOA_END`。

原速输出完整保留首个重启时钟、每个 AU 的有效帧数和最后的奇数样本。首个重启值为 65521 时，96 kHz 原速输出从 65521 开始，转 48 kHz 时从 32760 开始。`truehd_add_head_pose` 使用对应的输出时钟，姿态按可听位置给出。索引中的姿态和跳转位置从输出帧 0 起算。快照需 `OOA_TRUEHD_CLONEABLE`，有头姿时用 `OOA_TRUEHD_CLONE_HEAD_POSES`。两种接受 96 kHz 输入的配置都可选择一种 [Evolution 时基](#事件与状态)，仅接受 48 kHz 的配置保留缺省时基。采样率与配置冲突的 AU 返回 `OOA_UNSUPPORTED`。

#### 从 SOFA 文件渲染

[启用 libmysofa 的构建](../../third_party/mysofa/README.md)可从 `SimpleFreeFieldHRIR` 文件[拟合三阶响应](../rendering.md#外部-hrtf)。`ooa capabilities` 的 `cli_truehd_sofa` 报告当前命令行和已加载库能否一起处理该输入。`truehd_external_filters` 单独表示宿主可以传入已拟合的系数。

```sh
ooa render objects96.thd --target binaural --binaural-sofa ears96.sofa -o headphones96.wav
ooa truehd render --target binaural --binaural-sofa ears96.sofa objects96.thd ears96.f32le
printf '0 960\n' > ranges.tsv
ooa truehd seek --target binaural --binaural-sofa ears96.sofa --ranges ranges.tsv objects96.thd slices96.f32le
```

96 kHz 的响应只接受 96 kHz 输入。48 kHz 响应接受同速输入，主命令还会自动把 96 kHz 声床降到 48 kHz。两条 `ooa truehd` 命令使用 48 kHz 响应并接收 96 kHz 输入时须加 `--binaural-96k`。外部文件与具名响应互斥。主命令按实际输入采样率检查 `--evolution-clock`，仅 96 kHz 输入可以指定。两个子命令在选择 96 kHz 响应或显式启用 `--binaural-96k` 后接受该选项。后者兼容 48 kHz 输入，此时两种时钟的倍率都是 1。WAVE 的 JSONL 和 `seek` 摘要标记 `binaural_filters=sofa`，并记录文件 SHA-256、滤波器采样率及每条响应的长度。处理延迟按输出帧补偿，实测的声学传播时间保留在响应内。

#### 预排头部轨迹

`ooa render`、`ooa truehd render` 和 `ooa truehd seek` 渲染 TrueHD 双耳时均接受 `--head-poses FILE`。省略时头朝正前方。例如让听者用一秒向左转 60°，虚拟扬声器保持在场景中的原位。

```sh
printf '0 1 0 0 0\n48000 0.866025403784 0 0 0.5\n' > poses.tsv
ooa render objects96.thd --target binaural --head-poses poses.tsv -o turning.wav
ooa truehd render --target binaural --binaural-96k --head-poses poses.tsv objects96.thd turning.f32le
```

轨迹每行以空白分隔 `frame w x y z`，空行跳过。显式指定轨迹文件时至少提供一个关键帧。`frame` 是有符号整数，按时间递增，同一帧号以最后一行为准。单位四元数的坐标、插值和 256 帧处理块的更新规则见[头部姿态](../rendering.md#头部姿态)。

第 0 帧对应所选音轨或分段的首个 AU 起点。轨迹按双耳输出采样率计，先作用于完整媒体，再做容器编辑和用户截取。被裁掉的音频仍参与滤波，重复片段恢复同一段转动，电影空编辑只交付静音。主命令将帧号加上[首个重启时钟](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=32)在输出时钟上的起点，交给 [C 读取器](../HOST_API.md#truehd-预排头部运动)。例如 96 kHz 输入的首个重启值为 65521 时，轨迹第 0 帧在同速模式对应 65521，降至 48 kHz 时对应 32760。WAVE 配套 JSONL 的 `input` 行记录该起点 `head_pose_origin`、时钟 `head_pose_rate` 及非空行数 `head_pose_rows`。

### 事件与状态

每个载荷使用唯一的默认对象元素和同载荷的控制参数。默认要求显式外层偏移和稳定槽位。渲染器合并[同一锚点的重复声明](#同一锚点的重复声明)后，事件起点须严格递增。带 `duration` 的载荷按[显式覆盖区间](#显式覆盖区间)校验。对象备选元素、多个候选对象元素和起点冲突会返回错误。扩展区须与 Evolution 声明相符。内层长度之后至奇偶校验字节之前仅接受零填充。

扬声器输出以源 PCM 样本为单位。令 `U = AU.output_sample`，`s = 采样率 / 48000`，`m = Evolution.sample_offset`。外层偏移和覆盖时长共用倍率 `k`。48 kHz 下所有模式均取 `k = s = 1`。96 kHz 下 `s = 2`，外层单位须根据[编码来源](#时基的独立对照)选择。`ooa render`、`ooa truehd render` 和 `ooa truehd seek` 的扬声器目标使用同一选项。

| 96 kHz 下的 `--evolution-clock` | C++ `TruehdEvolutionClock` | 外层偏移与覆盖时长 |
| --- | --- | --- |
| 省略 | `unambiguous` | 只接受零外偏且未声明 `duration`。非零外偏或任意显式时长返回 `unsupported_oamd_clock` |
| `pcm` | `pcm` | 源 PCM 样本，`k = 1`，保留奇数偏移 |
| `metadata-48k` | `metadata_48k` | 48 kHz 刻度，`k = 2` |

时基选择与缺省偏移分开处理。已知编码器会省略零外偏时，可传 `--assume-au-offset`，对应 C 配置 `assume_au_offset=1` 和 C++ 构造参数 `assume_au_offset=true`。此时缺省的 `m` 按 0 处理，锚点为承载 AU 的首样本。[显式时长与后继更新](#显式覆盖区间)沿用同一个锚点规则。若省略偏移的载荷明确给出 `frame_aligned=false`，渲染器返回 `missing_oamd_offset`。

1. 外层锚点为 `A = U + k × m`。内层偏移 `I = update.start_sample = OAMD.sample_offset + 32 × block_offset_factor` 和渐变时长 `d = update.ramp_samples` 始终使用 48 kHz 时基。事件在 `S = A + s × I` 生效，渐变时长为 `D = s × d`。96 kHz 默认模式也支持非零内层偏移和渐变。`U` 已在输出时钟上，直接参与相加。
2. 首事件前保持静音。新事件沿用[原生增益插值](../rendering-oamd.md#时序与生命周期)，从前一采样实际应用的增益矩阵向新目标线性渐变。在 `t ≥ S` 时，进度为 `min(1, (t − S + 1) / (D + 1))`。零时长立即切换。96 kHz 下，64 个内层刻度从 `S` 开始走 129 步，在 `S + 128` 到达目标。无新载荷的重启点保留渐变、待生效更新和对象历史。
3. 解码器按终止字段裁剪尾部。事件可在最后一个有效采样开始，未结束的渐变止于音频末尾。整条流缺少事件或仍有尚未开始的事件时，结束检查分别返回 `missing_embedded_oamd` 或 `oamd_update_out_of_range`。

[`TruehdRenderer`](../../include/ooa/truehd_renderer.hpp) 在宿主工作线程运行。`create(config, assume_au_offset)` 使用默认时基，`create_native(config, assume_au_offset, clock)` 指定时基。两者的 `OamdRenderConfig.sample_rate` 均设为 48000，用于配置目标几何与增益。实际输出采样率由输入决定。C++ 宿主可传目标屏幕、置换扬声器顺序，或用 `first_target` 在首次激活时直接应用目标。

- `push` 与 `finish` 保留 `TruehdRenderResult`，每列最多 40 帧。`push` 仅接受 48 kHz，遇到 96 kHz 返回 `requires_48khz`。
- `push_native` 与 `finish_native` 返回 `TruehdNativeRenderResult`，每列最多 80 帧。`unit_ready` 时按 `sample_rate` 和有效 `frames` 读取平面 PCM。两套入口共用状态和结束检查。

每次送入后按 `consumed_bytes` 继续提交剩余字节。结果拥有样本并携带 `epoch`、AU 字节位置和展开后的输出时钟。重复跳转时，保存 `clone(new_epoch)` 和下一个未消费字节的位置。副本独立拥有预测器、部分 AU、元数据前驱、待生效事件和渐变进度，共享只读目标配置。恢复时从保存的位置继续送入同一流，丢弃目标前的输出。错误后用 `reset(new_epoch)` 从流首重新开始。复制和重置均保留时基与缺省偏移策略。

## 原生 PCM 解码

[`TruehdDecoder`](../../include/ooa/truehd_decoder.hpp) 接受从 major sync 开始且采样率恒定的裸流。调用方在工作线程串行调用 `push`，每次按 `consumed_bytes` 重新提交余下输入。返回 `unit_ready` 时可读取本次结果拥有的 `frames × channels` 个有符号整数。文件尾调用 `finish`，截断和解码失败保留出错 AU 的起点。新节目或跳至独立重启点时先 `reset`。

### 选择兼容呈现

| FBA 源采样率 | 每 AU 标称帧数 | 0x31EB 噪声池长度 |
| --- | ---: | ---: |
| 44.1、48 kHz | 40 | 64 |
| 88.2、96 kHz | 80 | 128 |
| 176.4、192 kHz | 160 | 256 |

解码器按原采样率输出，`TruehdPcmResult::sample_rate` 给出 Hz。兼容呈现可通过 `ooa decode --base` 写入同采样率 WAVE。C 宿主使用 [`OOA_TRUEHD_NATIVE_RATES`](../HOST_API.md#truehd-的-c-接口) 启用兼容呈现的六档采样率。第四呈现的源信号用 `OOA_TRUEHD_FOURTH_96K`，扬声器输出从 ABI 1.111 起用 `OOA_TRUEHD_RENDER_96K`，均支持 48 和 96 kHz。双耳输入从 ABI 1.114 起用 `OOA_TRUEHD_BINAURAL_96K` 选择这两档采样率并输出 48 kHz。ABI 1.134 的[外部双耳滤波器](#外部双耳滤波器)另支持 96 kHz 原速输出。各类第四呈现读取器默认接受 48 kHz 输入。

`--presentation 0`、`1`、`2` 分别请求标称 2、6、8 路呈现。C++ 构造参数对应 `TruehdPresentation::two_channel`、`six_channel`、`eight_channel`。`reset` 保留选择。呈现可以复用低阶音频，例如标称 8 路呈现复制 5.1 时实际交付 6 路。返回结果中的 `presentation` 是请求或自动选中的索引，`substream_mask` 是实际使用的物理子流，`speakers` 按 PCM 列给出静态存储的扬声器身份。

默认模式对一、二、三条物理子流分别选择索引 0、1、2，要求该呈现引用末条子流。**四子流文件需显式选择呈现**。工具检查所有子流的外层结构，只解码所选掩码对应的音频块。请求索引 3 时，文件必须声明第四呈现。

物理子流掩码的低三位分别选择子流 0、1、2。掩码 1 读取单声道或立体声。掩码 2、3 读取标称 6 路呈现，掩码 4 至 7 读取标称 8 路呈现。两者均支持以 L/R 为首的标准扬声器布局。复制呈现须与来源声明相同的扬声器，重启头的列数须与声明相符。

按 [Dolby 说明表 7、10–12](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=22)，从低位到高位展开各声道组。下列位号指声道分配字段，标志位 11 位于另一个字段 `flags`。

| 呈现 | 声道分配字段的位序 | 路数限制 |
| --- | --- | --- |
| 表 7，标称 6 路 | 位 0–4 依次为 L/R、C、LFE、Ls/Rs、Tfl/Tfr | 至多 6 路 |
| 表 10，标称 8 路，标志位 11 为零 | 前五位同表 7，位 5–12 依次为 Lsc/Rsc、Lb/Rb、Cb、Tc、Lsd/Rsd、Lw/Rw、Tfc、LFE2 | 至多 8 路 |
| 表 11，标称 8 路，标志位 11 为一 | 位 0–3 同表 7，位 4 为 Tsl/Tsr，位 5–12 保留 | 7 或 8 路 |

[FFmpeg 编码器](https://github.com/FFmpeg/FFmpeg/blob/master/libavcodec/mlpenc.c#L535-L569)的 4.0 和 4.1 使用后中置 Cb。实测 FFmpeg 9.1 在两个物理子流中编码这两种布局，呈现 1 和 2 共用掩码 `0x03`。表 7 的五位字段记录 L/R、C 和可选的 LFE，表 10 的十三位字段还记录位 7 的 Cb。OOA 按完整声明交付这两种共享布局，要求两个字段的低五位一致、前方为 L/R 与 C、可选 LFE，且重启头的列数与包含 Cb 的布局相符。子流 0 提供 L/R 两列，子流 1 从第 2 列（从零起算）接续。若子流 0 为单声道，仍可单独读取呈现 0 的 C，呈现 1 和 2 返回 `inconsistent_layout`。这是针对该编码器输出的兼容规则。探测器仍保留原始声明。

C++、C ABI 和 WAVE 保留按位展开的列序。Ls/Rs 与 Lb/Rb 同时存在时对应 `side_left/right`，其余布局的 Ls/Rs 对应 `surround_left/right`。Lsc/Rsc 使用 `front_left_of_centre` 和 `front_right_of_centre`，Lw/Rw 使用 `wide_left/right`。以下为常用组合。

| 实际布局 | 声道组 | C++ 和 WAVE 列序 | s24le 文件列序 | `decode --base` 的 `wave_mask` |
| --- | --- | --- | --- | --- |
| 单声道 | — | C | FC | 0 或 `0x004` |
| 立体声 | — 或 `0x01` | L R | FL FR | 0 或 `0x003` |
| 3.0 | `0x03` | L R C | FL FR FC | `0x007` |
| 2.1 | `0x05` | L R LFE | FL FR LFE | `0x00b` |
| 3.1 | `0x07` | L R C LFE | FL FR FC LFE | `0x00f` |
| 4.0 后中置 | `0x83` | L R C Cb | FL FR FC BC | `0x107` |
| 4.1 后中置 | `0x87` | L R C LFE Cb | FL FR FC LFE BC | `0x10f` |
| quad(side) | `0x09` | L R Ls Rs | FL FR SL SR | `0x603` |
| 5.0(side) | `0x0b` | L R C Ls Rs | FL FR FC SL SR | `0x607` |
| quad(side) + LFE | `0x0d` | L R LFE Ls Rs | FL FR LFE SL SR | `0x60b` |
| 5.1(side) | `0x0f` | L R C LFE Ls Rs | FL FR FC LFE SL SR | `0x60f` |
| 3.1.2 顶前 | `0x17` | L R C LFE Tfl Tfr | FL FR FC LFE TFL TFR | `0x500f` |
| 4.0.2 顶前 | `0x19` | L R Ls Rs Tfl Tfr | FL FR SL SR TFL TFR | `0x5603` |
| 6.1 | `0x8f` | L R C LFE Ls Rs Cb | FL FR FC LFE BC SL SR | 0 |
| 7.0 | `0x4b` | L R C Ls Rs Lb Rb | FL FR FC BL BR SL SR | 0 |
| 7.1 | `0x4f` | L R C LFE Ls Rs Lb Rb | FL FR FC LFE BL BR SL SR | 0 |
| 7.1 屏幕内侧对 | `0x2f` | L R C LFE Ls Rs Lsc Rsc | FL FR FC LFE FLC FRC SL SR | 0 |
| 5.0.2 顶侧 | `0x1b` | L R C Ls Rs Tsl Tsr | FL FR FC SL SR TSL TSR | 0 |
| 5.1.2 顶前 | `0x1f` | L R C LFE Ls Rs Tfl Tfr | FL FR FC LFE SL SR TFL TFR | `0x560f` |
| 5.1.2 顶侧 | `0x1f` | L R C LFE Ls Rs Tsl Tsr | FL FR FC LFE SL SR TSL TSR | 0 |

表中“—”表示直接使用子流 0。单声道和立体声在 44.1、48 kHz 时记录零掩码，更高采样率使用表中的非零值。兼容呈现的 Ls/Rs 在 WAVE 中使用 SL/SR 位，JSONL 的 `channel_order` 保留 C ABI 角色。若某列超出 WAVE 的 32 位掩码、或各列对应的位号未严格递增，掩码为零，以 `channel_order` 为准。`ooa truehd decode` 的兼容呈现按 FFmpeg 原生顺序交织，依次取实际存在的 FL、FR、FC、LFE、BL、BR、FLC、FRC、BC、SL、SR、TC、TFL、TFC、TFR、WL、WR、SDL、SDR、LFE2、TSL、TSR。

[`ooa truehd decode`](../../tools/truehd_decode.cpp) 只创建新文件，输出无文件头的 24 位小端交织 PCM。每个样本占三个字节，保持编码整数电平，跳过 DRC 和响度归一化。输入须在字节 0 对齐首个 AU，各重启点须保持选中呈现的列身份。解码出错时移除本次创建的部分输出。

### 第四呈现的源信号

第四呈现的源信号解码处于实验阶段。`--presentation 3` 和 `TruehdPresentation::fourth` 按原采样率交付 [48 或 96 kHz](https://professional.dolby.com/siteassets/tv/home/dolby-atmos/dolby-atmos-for-home-theater.pdf#page=12) 源列，每 AU 分别为 [40 或 80 帧](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=9)。`output_sample` 按源采样率推进，`frames` 已扣除尾部填充。C 宿主从 ABI 1.110 起可对 `OOA_CAP_TRUEHD_DECODE` 查询 `OOA_TRUEHD_FOURTH_96K`，再用同一标志创建 `OOA_TRUEHD_FOURTH`、`OOA_TRUEHD_SIGNALS` 读取器。未设置该标志的第四呈现源列读取器仍限 48 kHz。

掩码 8、12、14、15 分别引用子流 3、2+3、1+2+3 和 0+1+2+3。解码器按各段重启头的范围拼接连续源列，应用第四段的矩阵、输出移位与 `ch_assign`。使用低阶的原始预测结果，低阶呈现自身的矩阵仅影响显式选择该呈现的解码。

`fourth_slots` 的每个元素对应一列输出整数，`speakers` 留空。文件工具按此顺序输出并打印列名。动态专用节目的可选 LFE 排在最前。混合节目先输出床，再输出按环与序号排列的 ISF，最后输出动态信号。列名代表编码后的信号身份，`Obj1` 表示本节目的第一个动态信号。上游空间聚类可能已合并制作工程中的对象。扬声器输出由第四呈现渲染器计算。

`0x31EC` 的两个块均可更新矩阵。基准行描述、增量格式和增量值按行号独立继承。基准行描述提供目标列、精度、移位、旁路位数、噪声字段和源列掩码，随后按行读取系数。掩码最低位对应源列 0。每行最多 3 个旁路位和一个 4 位噪声量级。重设基准行可沿用增量。关闭插值清空活动行的增量值并保留格式。

插值使用当前 AU 的采样序号 `i`，第二块继续计数。设 `a` 为基准行与当前信号的点积，`d` 为增量行点积，均已应用系数精度及移位，`n` 为噪声值。[时间步长](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L756-L825)取 `q = floor(65536 / 每 AU 标称帧数)`，48 kHz 为 1638，96 kHz 为 819。量化和加旁路位之前的值为 `floor(a + floor(d) × q × i / 65536 + n)`。短尾 AU 使用相同的标称步长。

末块的基准行加完整增量得到下一 AU 的起点。系数、增量及端点共用 19 个二进制小数位，取值范围为 [−8192, 8192)。行的净小数位数等于分数位数减去系数移位再加增量精度，最大值为 15 − (−1) + 3 = 19。实现用 64 位有符号整数保存定点值和计算点积，16 项累加的绝对值上界为 $16 \times 2^{23} \times 2^{32}=2^{59}$。第 19 位由[自写码流](../../tests/truehd_fourth.py)与有理数逐样本对照，另核对矩阵噪声及索引恢复。独立解码器 truehd 0.9.0 [采用 18 位小数](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L1214-L1237)。四个 48 kHz 边界向量需要第 19 位，独立解码器的结果超出有符号 24 位整数范围。这四例以有理数公式为准。

### 块解码与校验

- [原生块解码器](../../src/truehd_decoder.cpp)按重启字区分语法。`0x31EA` 每个子流段 1–4 块，`0x31EB` 与 `0x31EC` 为 1–2 块，每块至少 8 帧，合计为该采样率的标称 AU 帧数。按存在掩码更新块长、矩阵、移位、量化和各路编码参数。重启点清空预测历史，普通块继承未更新的参数。
- [残差](../../src/truehd_residual.hpp)采用定长或三套 Huffman 前缀码。FIR 最多 8 阶、IIR 最多 4 阶，总阶数至多 8，联合启用时共用预测移位。系数宽度加缩放位数最多 16 位。IIR 支持显式初态，先读最近一项。两个点积相加并移位得到预测值，按量化步长向下取整后加残差。FIR 保存矩阵处理前的样本，IIR 保存该样本与量化前预测值的差。
- 所需子流按源列连续拼接。低阶矩阵的系数和旁路位照常消耗，只有最高参与子流的矩阵作用于输出。每行先累加再量化，随后加旁路位，依次原位运算。兼容呈现每块最多 8 行，分数精度至多 14 位。第四呈现最多 16 行。每列的输出移位为 4 位有符号数，范围 −8 到 +7。负值执行算术右移，向负无穷取整，非负值执行左移。移位在最后一行矩阵计算后、输出列重排前执行。`0x31EA` 追加两列噪声输入，`0x31EB` 和 `0x31EC` 使用各行噪声量级。
- [矩阵噪声](../../src/truehd_dither.hpp)由重启头的 23 位种子推进。按多项式 x²³ + x⁵ + 1，每次取高 16 位并前进 16 步。`0x31EA` 每帧将高、低两个有符号字节乘以 2 的 `dither_shift` 次方。`0x31EB/EC` 每 AU 用 N/2 对字节查表生成 N 项，N 为覆盖标称帧数的最小二次幂。自末行起从 1 计数为 r，AU 内采样从 0 计数为 i，索引为 `(r + (2r+1) × i) mod N`。量级 0 关闭噪声，其他量级将表值乘以 `2^(scale−7)`。
- `lossless_check` 按移位后的矩阵列累计，随后按 `ch_assign` 重排。进入下一个重启点时核对上个区间的 PCM 校验字节。单独起读时跳过首个前驱校验，末段没有后继重启头。仅在完整块结束并对齐后识别终止字段，所选各子流须声明相同的流尾裁剪量。需要整文件成功的调用方应等待 `finish`。
- 预测还原、矩阵更新和最终移位的结果须落在有符号 24 位内。额外块保护返回错误。
- 默认构建遇到显式 FIR 初态返回 `unsupported_filter_state`。CMake 选项 `-DOOA_EXPERIMENTAL_TRUEHD_FIR_STATE=ON` 为整个构建启用实验性解读，适用于库和命令行工具。沿用 IIR 初态语法，先读 4 位宽度和 4 位缩放指数。每阶读取一个有符号值，乘以 2 的指数次方，从最近样本起写入 FIR 历史。位宽为零时各项取零。缩放后的值超出有符号 24 位范围时返回 `filter_state_out_of_range`。[FFmpeg n9.0.2](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/mlpdec.c#L679-L693) 和 [truehd 0.9.0](https://github.com/truehdd/truehdd/blob/c96106c5f4404f2db040f967e944549121bb1926/truehd/src/structs/filter.rs#L107-L112) 读到标志位即拒绝，后者称 FIR 不允许携带新初态。公开高层说明省略了块内滤波器语法。实验性解读的验证限于自写码流与预测公式，编码端样本和独立解码对照仍待补充。

[Dolby 高层码流说明](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=18)给出块边界、重启头和终止字段。`block_header()` 与 `block_data()` 的内部规则依据自写码流、已知整数信号及外部编解码器的黑箱对照验证，证据范围限于已测编码工具组合。

## 内嵌 OAMD

`ooa probe --embedded-oamd` 以单一稳定的 48 或 96 kHz 节目为单位检查全部 AU，要求至少一个匹配的 OAMD。第四呈现的 PCM 解码也使用同一[读取路径](../../src/truehd_probe.cpp)，允许仅含音频的段。需要保留元数据时读取 C++ 结果的 `oamd` 字段，包含本 AU 新增的原始载荷字节、解析后的元素、外层配置和保护码。没有新载荷时该字段为空。调用方可在下一次 `push`、`reset` 或销毁解码器后继续读取之前的结果。

48 和 96 kHz 源列解码均校验载荷与槽位身份，保留 Evolution 偏移与时长、OAMD 偏移与渐变字段的原有单位及缺省状态。扬声器渲染器在[安排事件](#事件与状态)时换算为源 PCM 样本。

- 以 major sync 标志 `0x1000` 和已校验的 EXTRA_DATA 为入口。按扩展区内的 12 位字节数限定 Evolution v0，复用 EMDF 载荷语法，读取 ID 11。该标志在 2018 年高层说明中属于保留位，具体用法来自独立实现对照。普通 EMDF 的同步字和保护要求保持不变。Evolution 接受字节对齐的零填充。若声明长度为奇数字节，允许计入奇偶校验前的整字对齐填充，至多 15 个零位。外偏限单组 11 位，续位为 1 时拒绝。
- 每 AU 接受一个可唯一识别的 OAMD。检查床实例和扬声器、ISF 格式与环内序号、动态对象序号。重复 ID、截断、未知列顺序或槽位不符会失败。选择兼容呈现时对第四呈现的载荷内容保持独立。
- `embedded_oamd` 记录 AU、样本位置、载荷大小、密钥编号及保护码。保护字段的存在与认证结果分别报告，当前 `protection_verified` 为假。外层载荷配置按原码报告 `duration`、`group_id`、`codec_data`、`discard_unknown`、`frame_aligned`、`create_duplicate`、`remove_duplicate`、`priority` 与 `proc_allowed`，未编码的可选字段为 `null`。仅当 `frame_aligned=true` 时，两个重复标志才有布尔值。外层偏移和时长都显式且时基明确时，`coverage_end_sample` 为声明时段后的第一个样本。按 [ETSI TS 103 190-1 V1.4.1 §4.3.15.2](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319001/01.04.01_60/ts_10319001v010401p.pdf) 的通用定义，时长是载荷适用的样本数，分组标记相关载荷，两个重复标志只约束转码。TrueHD 高层说明未定义 Evolution，这些字段都不改变更新起点和渐变终点。[重复声明](#同一锚点的重复声明)由渲染器根据实际时间和内容识别。密钥验证待实现。
- 96 kHz 下，`sample_offset` 和 `duration` 保留原码。`sample_offset_pcm` 和 `duration_pcm` 按 `--evolution-clock pcm` 或 `--evolution-clock metadata-48k` 换算成源样本。外层单位有歧义时，`evolution_clock` 为 `unresolved`，对应的 PCM 字段为 `null`，汇总字段 `unresolved_evolution_payloads` 计入该载荷。使用外部元数据时，命令行的 `--sample-offset` 已按源 PCM 计数。
- 有显式外层偏移、时基明确且默认对象元素唯一时输出 `embedded_oamd_update`，起点按本 AU 输出时钟、外层偏移、OAMD 偏移和块因子计算。96 kHz 下，`oamd_ramp_samples` 为原始 OAMD 时长，`begin_sample`、`end_sample` 和 `ramp_samples` 均按源 PCM 计。偏移缺失时报告 `null` 并保留载荷。检查器按标称帧数在 EOF 核对更新范围，消费流式记录时须确认最终 `summary` 和退出状态。完整的渐变历史与实际流尾裁剪需在场景层处理。
- 渲染器先检查外层时基，缺少可用偏移时返回 `missing_oamd_offset`。分组号单独存在时不影响渲染。同一 AU 出现两个 ID 11 载荷时，无论字节是否相同、分组是否不同，都返回 `ambiguous_oamd`。
- 目标相同的后续更新仍从当时实际增益开始新渐变。前一渐变未结束时，零时长更新立即到达目标，较长时长可推迟终点。前一渐变已结束时，输出不变。独立实现的重复事件处理见[时基的独立对照](#时基的独立对照)。

### 同一锚点的重复声明

同一组对象更新可以提前出现在多个 AU。OOA 按各自的 AU 时钟对齐 OAMD 声明。两份声明之间可以有其他更新预告、无 OAMD 的帧和重启点。扬声器和双耳渲染器在以下条件都满足时只调度一次。

- 两份声明的外层锚点 `A` 相同。外偏按各自的 AU 起点换算，省略零外偏时沿用 `assume_au_offset` 策略。
- 其余载荷配置（含时长和分组号）、密钥编号、两项保护长度码均相同。
- OAMD 原始字节相同，首块各槽位的发散值和来源也相同。
- 若中间还预告了其他更新，重发载荷末块各槽位的发散值和来源须与最近一次调度的末块一致。以 A、B、A、C 为例，C 按编码顺序继承第二份 A，按生效顺序继承 B。两者须给出同一前驱。

多次重发沿用首次声明的生效时间、覆盖截止点和诊断字节位置。快照保留可重发的声明，`reset` 清空记录。外偏非负，早于当前 AU 的锚点已过重发期限。源列解码和检查器逐 AU 交付每一份声明。

[96 kHz ISF 用例](../../tests/truehd_render_isf.py)在 AU 1、2 依次预告两组控制，在 AU 7、8 重发第一组，AU 15、16 重发第二组。两组控制分别在源样本 685、1319（`pcm`）或 686、1320（`metadata-48k`）生效。两组各含两个控制块，第二块在第一块渐变的第 64 步之后接管。四种扬声器布局的输出与[独立增益公式](isf.md#共享子流的列重排与控制)逐样本比较。[双耳跳转](../../tests/truehd_seek_binaural.py)用顺序预告的 7.1.4 输出计算参考，核对分片 MP4 的重排、静音和重复区间。

[96 kHz 分片用例](../../tests/truehd_fragmented.py)中，AU 1 和 AU 11（从 0 计）声明了同一次左右换位。以首个源样本为零，`pcm` 下两个锚点分别为 `80 + 813` 和 `880 + 13`，都在样本 893，覆盖时长为 1356 个源样本。换用另一条 `metadata-48k` 码流时，两处为 `80 + 2 × 413` 和 `880 + 2 × 13`，都在样本 906，覆盖时长为 678 个刻度。第二次换位从 AU 12 提前声明，在 AU 28 重发，期间经过两次重启。[随机读取](../../tests/truehd_seek_container.py)按两次换位的渐变公式核对 PCM。[文件游标](../../tests/truehd_file_io.py)将分片 MP4 与每个锚点只声明一次的连续渲染结果逐样本比对。

[多块用例](../../tests/truehd_render.py)另覆盖首块继承发散、末块关闭对象的情况。重发时首块从末块继承到不同的值，相同字节也会产生不同声像。此类声明沿用事件顺序及覆盖检查，起点冲突返回 `conflicting_oamd_time`，显式时段未衔接时返回 `unsupported_oamd_duration`。合并规则限于 OOA 第四呈现的渲染，通用 EMDF 的 [`create_duplicate` 与 `remove_duplicate`](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=208)描述转码行为。

### 同一目标在新锚点再次生效

合并重复声明后，连续两份 OAMD 各含一次更新、载荷字节相同，且各槽位的发散值与来源相同时，[渲染器](../../src/renderers/truehd_renderer.cpp)复用上次求得的目标增益矩阵。前一事件仍在等待时取队尾的矩阵，已经生效时取当前渐变的终点。新锚点仍须满足事件顺序和覆盖区间要求。到达激活采样时，从前一个采样实际应用的增益重新开始渐变。含多个更新的载荷逐块计算目标。

[96 kHz 用例](../../tests/truehd_render_clock.py)在 24 个 AU 内依次启用 7.1.4 路由、颠倒 11 个动态对象的去向、恢复原序。LFE 保持独立。每组的第二次更新在 257 步渐变中再次指定同一目标。内偏 16、块因子 1，两者合计 96 个源样本。下表以首个 AU 为原点，列出六次激活的源样本位置和第 2、4、6 次激活对应的外层时长原码。

| 外层时基 | 启用 | 逆序 | 恢复 | 时长原码 |
| --- | --- | --- | --- | --- |
| `pcm` | 103、187 | 669、745 | 1221、1379 | 578、572、637 |
| `metadata-48k` | 110、198 | 682、754 | 1226、1382 | 290、284、317 |

第 4 次更新由 AU 3 预告，AU 8 在同一锚点重发，两份声明合并为一次激活。末段截止于标称终点 1920，多声明一个外层刻度会触发 `unsupported_oamd_duration`。[双耳区间测试](../../tests/truehd_seek_binaural.py)将两段独立编码的节目接续，源区间 `[3,1903)` 和 `[7,1915)` 分别交付 950 和 954 帧。参考路径按上述激活时间计算 12 列增益，离线低通并抽取后，按节目送入共用的 liboar 场景接口，再按各自的裁剪区间拼接。

### 显式覆盖区间

[ETSI TS 102 366 V1.4.1 §H.2.2.3](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=207) 在通用 EMDF 语法中以 PCM 样本计偏移和时长，允许二者跨帧。TrueHD 高层说明未规定 Evolution 载荷到期时如何处理增益。OOA 第四呈现渲染器按[所选外层时基](#事件与状态)换算覆盖时长。

- 令 `E = A + k × duration`。载荷覆盖 `[A, E)`。每次更新及其渐变终点须在区间内，即 `S + D < E`。时长为零时无法覆盖任何更新。
- 后继载荷的首个实际更新须在 `E` 生效，计算时包含后继的内层偏移和块因子。启用 `--assume-au-offset` 时，当前载荷、后继载荷或两者都可以按[编码器约定](#显式时长与省略的零外偏)省略零外偏。超出覆盖、衔接处有空隙或重叠时返回 `unsupported_oamd_duration`。
- 连续区结束时，`E` 须落在最后一个有效样本之后，最晚到末 AU 的标称终点。48 kHz 末 AU 从第 320 帧开始、含 33 个有效样本时，允许 `353 ≤ E ≤ 360`。渲染器在交付每个 AU 时核对有效样本，在流尾核对最终截止点。分片间等待保留覆盖状态，快照复制该状态，`reset` 开始新的连续区。

[96 kHz 双 AU 用例](../../tests/truehd_renderer_tests.cpp)的外偏均为 7，首个更新的内偏为 8、渐变为 7。`pcm` 下首段声明时长 80，更新从 23 渐变到 37，后继在 87 接管。`metadata-48k` 下首段声明时长 40，更新从 30 渐变到 44，后继在 94 接管。末 AU 仅保留 17 帧，两例的覆盖均可到达标称终点 160，有效 PCM 均为 97 帧。

容器编辑和双耳延迟在源时钟校验之后处理。[逐样本测试](../../tests/truehd_render.py)核对两段连续覆盖的增益和渐变端点。[分段供给](../../tests/truehd_feed.py)、[双耳跳转](../../tests/truehd_seek_binaural.py)和[自定义阵列读取](../../tests/truehd_file_io.py)覆盖跨片重组、头姿、重复编辑、静音和流尾裁剪。验证采用自写信号，商业编码器和渲染器的对应输出待对照。

[96 kHz 分片测试](../../tests/truehd_fragmented.py)从 90 kHz 媒体刻度 $2^{54}+13$ 起算，首个 AU 的重启时钟为 65521。40 个 AU 含 3137 个有效源样本，三个显式时段覆盖到标称终点 3200。两组自写载荷分别按源 PCM 与 48 kHz 刻度编码时长，交换左右声道的更新在源样本 893 或 906 生效。[区间读取](../../tests/truehd_seek_container.py)按独立的 129 步渐变公式核对 5.1 输出，再按编辑顺序核对每处接缝。含三段静音的电影时间线交付 2387 帧扬声器 PCM 或 1194 帧双耳 PCM。[文件游标](../../tests/truehd_file_io.py)验证两种目标共用源索引、跳转预卷和相邻 WAV 片段连续拼接。末段多声明一个刻度时，完整导出在载荷所属的 AU 报错。

## 头部与外部元数据检查

输出为 JSON Lines，默认每个 major sync 一条记录。文件开头如有 16 字节 SMPTE 头，先输出原始十六进制，后续偏移从文件首字节计。成功读到文件尾时输出 `summary`，其中 `scope` 为 `headers`。结构或对照失败时报告首个出错 AU 的字节位置并返回 1，参数、文件访问或外部载荷错误返回 2。

| 选项 | 检查范围 |
| --- | --- |
| `--units` | 同时列出 minor sync。每条记录包含文件偏移、AU 字节数、FIFO 时间、输出起点、各子流去掉校验尾部的字节数，以及非填充扩展区的总字节数。 |
| `--require-fourth` | 每个 major sync 都须声明第四呈现。允许纯声道床。 |
| `--require-dynamic` | 每个 major sync 的第四呈现都须包含动态对象。缺第四呈现和缺动态对象分别报告。 |
| `--oamd program.bin` | 用 OOA 的 OAMD 解析器读取一份独立 v0 载荷（最多 1 MiB）。每个 major sync 逐列对照床实例与扬声器、ISF 格式与环内序号、动态对象序号。仅核对声明，外部载荷的来源需另验。 |
| `--anchor-au N --sample-offset S` | 与 `--oamd` 一起给出。48 或 96 kHz 下，锚点为第 N 个 AU 的起点加上非负偏移 S。S 直接按源 PCM 样本计数。N 从 0 起算，包含 minor sync。要求唯一的默认对象元素。 |

令 `s = sample_rate / 48000`。每条 `external_oamd_update` 的 `begin_sample` 等于锚点加 `s × (OAMD.sample_offset + 32 × block_offset_factor)`。`end_sample` 为起点加 `s × OAMD.ramp_samples`，`target_au` 为事件起点所在的 AU，`active_columns` 使用从 0 起算的输出列号。事件起点须落在标称流范围内，渐变终点可以越过流尾。例如 AU 1 的首样本为 3040，外部偏移 S 为 7，OAMD 偏移为 16，块偏移因子为 1，原始渐变时长为 64。48 kHz 时，更新从 3095 渐变到 3159。96 kHz 时，更新从 3143 渐变到 3271。

`presentation_masks` 按 2、6、8、16 声道呈现排列，位 0 代表子流 0，零代表缺席。`fourth_slots` 展开第四呈现的输出顺序。例如表 19 后的 14 路示例给出 `C LFE M1 M2 M3 M4 M5 M6 M7 U1 U2 U3 Obj1 Obj2`，其中动态对象只有两路。

[原生解析器](../../src/truehd_probe.cpp)以已知 AU 边界开始，按需接收字节，最多暂存一个 8190 字节 AU。首个 AU 须含 major sync，文件检查器 `ooa probe` 另按 §5 检查后续间距。解码与渲染工具接受连续裸流，校验重启时钟和源列身份。采样率在整条流内固定，44.1/48、88.2/96、176.4/192 kHz 每 AU 分别推进 40、80、160 个采样。`output_sample` 从首个重启头的 16 位时间开始累计，后续各子流重启时间按模 65536 验证。呈现配置仅在完整 AU 验证通过后更新。

覆盖范围包括 major sync CRC、目录校验半字节、重启同步字与 CRC、带保护的子流奇偶校验与 CRC、非填充 EXTRA_DATA 长度与奇偶校验。检查器保留扩展区与压缩块的原始字节。`nominal_samples` 包括流尾填充，实际导出以解码器处理终止字段后的帧数为准。

## 可重复验证

[独立编码器对照](../../tests/truehd_harlettizer.py)使用 [harlettizer 的固定版本](https://github.com/harletty/harlettizer/tree/b623e525b3c46d26386f00531bae0a17b3a6e842)在独立测试进程中编码自写 PCM。测试读取已有的本地源码，使用 Rust 2024 工具链，OOA 与 SDK 均不链接该编码器。测试包含阶跃、分列正弦、错位冲激和确定性噪声，覆盖 9、12、14、16 列。每条码流均为 8,017 帧，末 AU 保留 17 帧。`--reference PATH` 可调用独立解码程序，传入裸流路径，从标准输出读取呈现 3 的 s24le。以下两组的源整数、OOA 输出和 [truehd 0.9.0 的第四呈现输出](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L79-L121)逐字节一致。

| 采样率 | 制样条件 | 码流 | 每条 AU 数 | 核对的源整数 |
| --- | --- | ---: | ---: | ---: |
| 48 kHz | 24 位，外层偏移缺省、7 或 39 | 48 | 201 | 4,906,404 |
| 96 kHz | 16 位或 24 位，外层偏移 7 | 32 | 101 | 3,270,936 |

16 位输入左移 8 位后与解码的 24 位整数比较。48 kHz 组另核对 2,308,896 个 5.1 输出样本，可选 `--remux` 用 FFmpeg 分别封装 MKV 与 MP4，再检查源整数和主 CLI 的 WAVE 负载。表中 96 kHz 组验证源列与有效长度。

96 kHz 的[扬声器测试](../../tests/truehd_cli.py)逐样本核对 5.1、极坐标布局和三种时基选择下的渐变。[区间读取](../../tests/truehd_seek.py)与[容器编辑](../../tests/truehd_seek_container.py)覆盖待生效事件、重排及截取。外部实现的事件和 PCM 对照见[时基的独立对照](#时基的独立对照)。

```sh
python3 -B tests/truehd_harlettizer.py build /path/to/harlettizer --remux
python3 -B tests/truehd_dither.py build/ooa_truehd_decode --ffmpeg
```

[噪声向量](../../tests/truehd_dither.py)按独立的多项式长除法核对种子推进。增加 `--reference PATH --measure` 可用外部解码器重测全部 256 个量级表项。参考程序接收裸流路径和呈现编号，在标准输出写入交织 s24le。用单行静音矩阵、量级 7 和种子 `i × 128`，首帧目标列给出第 i 项。0x31EB 在同一 AU 内改变行数、噪声量级或系数时，OOA 按块应用，FFmpeg 9.1 将末块配置用于整个 AU。行数变化的向量已与 truehd 0.9.0 核对。此组合仍需外部参考确认。

[容器测试](../../tests/truehd_containers.py)和[分片测试](../../tests/truehd_fragmented.py)覆盖轨道选择、时基量化、跨块裁剪、短编辑、连续与分散的空编辑、断片与损坏尾部。跨包拆分的 AU 覆盖长度字段和 major sync 头被切开、单包含多个 AU 及首尾残片、拆开 AU 的 lace、只含 AU 中段的包、裁剪归属、包时间戳约定、轨末与节目边界的残包及 MP4 编辑重放。[索引测试](../../tests/truehd_seek_container.py)用连续渲染切片及自写信号核对跨静音、重放和编码器短尾的区间，另测时长为 2⁶¹ 帧的静音段两端。[主 CLI 测试](../../tests/truehd_cli.py)经 C 函数表导出 WAVE 和 JSONL，校验双耳时钟和失败时原文件的保留。

[对象渲染](../../tests/truehd_render.py)逐个激励 14 种布局的扬声器，核对重排、跨载荷 divergence、渐变中断、流尾和截取范围。[时钟测试](../../tests/truehd_render_clock.py)的 5,184 个 AU 跨过四次回绕和 168 处 major sync，按独立公式核对 207,360 帧 5.1 PCM。[工作线程测试](../../tests/truehd_renderer_tests.cpp)从不完整 AU、待激活和渐变中点恢复，并在重置或销毁原实例后核对时间和全部输出样本。

[分片 MP4 测试](../../tests/truehd_fragmented.py)用 90 kHz、44.1 kHz 和 10 kHz 媒体时钟核对同一组 48 kHz 编码列与扬声器输出，并在区间重放时检查[随机读取](../../tests/truehd_seek_container.py)。跨片重组用例包括单字节首包、多轨交错、长度字段拆分和重排编辑。[六档采样率测试](../../tests/truehd_containers.py)把 major sync 的采样率字段放在下一片首字节，逐样本核对 5.1 预测信号和仅保留一帧的末 AU。可选 `--ffmpeg` 覆盖六档采样率的立体声、4.0、4.1 和 5.1。192 kHz 三种多声道布局另在普通与分片 MP4 中核对跨重启点的乱序编辑读取。两条由 FFmpeg 9.1 生成的 DASH 文件各含一个初始化段和四个媒体段。带尾部填充的 9,593 帧立体声解码与编码前整数一致。9,600 帧对象输入的 7.1.4 输出与裸流相同。两条流各取六个乱序区间，合计 3,768 帧与对应连续输出逐字节一致。

[ISF 测试](../../tests/truehd_render_isf.py)按独立列序读取固定系数，验证三种环格式与七个标准目标、ID 4 的 9.1.6 投影、ID 5 的六种扩展布局、16 路床、双低频和混合节目。两种 96 kHz 外层时钟另覆盖[共享子流的列重排、交错槽位豁免与双耳跳转](isf.md#共享子流的列重排与控制)。ID 6 以恒定输入核对[重复预告、物理布局 trim 和过零时刻](isf.md#极坐标输出的重复预告与过零时刻)。这些向量检验 OOA 公开的增益与时序规则，商业编码器的活动 ISF 样本与逐扬声器渲染对照仍需配对素材。

[动态对象测试](../../tests/truehd_render.py)的可选 `--ffmpeg` 对照使用 FFmpeg 编码部分信号块，自写第四呈现和 OAMD，按编码前整数与目标角色验证 7.1.4、7.1.6、9.1.4 和 9.1.6 的输出。

[双耳测试](../../tests/truehd_render_binaural.py)对 7.1.4 的 12 路分别激励，再同时送入带符号信号。三组滤波器逐样本对照场景 C 接口的一次性声道床输入，并核对左右侧冲激的能量分布、短于处理块的音频与跨重启截取。两条路径共用 liboar，对照范围为路由、分块和时间对齐。[96 kHz 区间读取](../../tests/truehd_seek_binaural.py)和[文件游标](../../tests/truehd_file_io.py)以连续输出为参照，覆盖奇偶边界、空编辑、重复媒体段及滤波排空。

[外部滤波器测试](../../tests/truehd_c_api.py)以编码前的 12 路信号为起点，按笛卡尔球谐公式计算 90° 转头时的响应，在时域直接卷积每耳 16 行、每行 517 抽头的合成滤波器。对照包含两种 Evolution 时基、32 kHz 余弦、单样本输入及 96 kHz 转 48 kHz 的低通抽取，逐样本检查延迟和完整尾音，容差为 $10^{-6}$。[C++ 索引测试](../../tests/truehd_seek_host.cpp)对 17,679 帧的 96 kHz 节目和 773 抽头响应，按字节拆分首批 AU，核对带头姿快照、倒序、重复与流末读取。

[第四呈现向量](../../tests/truehd_fourth.py)覆盖 3、12、14、16 列，验证四种子流组合、非自逆重排、两块插值、显式增量变化、旁路位、列 15 的负样本校验、内嵌 OAMD 和错误隔离。可选 `--ffmpeg` 在临时目录生成 9 路和 10 路组合码流。两组各 1,920 帧，共 36,480 个声道样本。10 路向量的第三子流在 7.1 矩阵处理前后具有不同数值，可检出将低阶混音当作第四呈现输入的错误。

`--sweep` 以有理数计算插值预期值，覆盖 110 组系数与增量、32 组移位与旁路、12 组列置换，共 50,160 个声道样本。`--reference PATH` 可再调用外部对照工具。该工具读取唯一的裸流路径参数，显式解码索引 3，在标准输出写入按槽位交织的 s24le。实测对照使用下文固定的 truehd 0.9.0，要求返回数组中存在第四项。对照程序独立构建，仅用于测试。这些组合向量的覆盖范围与发行曲分开记录。

[预测与生命周期](../../tests/truehd_decoder_tests.cpp)使用自写的单声道递增序列检查跨块预测、分块、选择性参数、重启、校验和尾部裁剪。[残差向量](../../tests/truehd_residual_tests.cpp)覆盖三套前缀码的全部 49 个有效符号。[双子流向量](../../tests/truehd_matrix.py)核对八种水平声道组的列序与 PCM，另测跨子流依赖、分数系数、旁路位与非自逆置换。[乱序读取](../../tests/truehd_seek.py)对 5.0(side) 呈现及其副本跨时钟回绕取样。默认构建验证显式 FIR 初态的拒绝路径。实验构建用二阶外推 `x[n] = 2x[n−1] − x[n−2] + 1` 的闭式二次序列逐样本核对重启首帧、跨 AU 继承、次块改写、重启清空、尾部裁剪、检查点恢复和从第二个重启点起读。常规测试均可离线运行。

[八路测试](../../tests/truehd_eight.py)覆盖四种子流掩码、两块结构、跨列矩阵、非自逆置换、噪声依赖、检查字节、重启和等宽布局变化。手写四子流样本的第四段仅用于验证边界和显式选择。顶前与顶侧身份按格式标志及 C++ 角色核对。

预测器对照在第三子流的第 6 列（从零起算）写入单位系数、初态 3 和恒定残差 70。写入 IIR 时，OOA 和 FFmpeg 9.1 均在首帧还原 73，其余 39 帧还原 140。将同一组参数移到 FIR 时，OOA 默认构建和 FFmpeg 均报错并停止输出该 AU。OOA 实验构建把 3 作为前一样本，依次还原 73、143、213 等。

`--sweep --ffmpeg` 用每列取值不同的自写 40 帧信号检查以 L/R 为首的全部组合。表 7 的 13 组使用复制呈现，表 10 的 756 组和表 11 的 3 组使用独立第三子流。772 个向量共 215,360 个整数样本，OOA 与 FFmpeg 9.1 的 s24le 均与预期逐字节一致。FFmpeg 9.1 在表 11 的三组向量中把顶侧标为顶前，该组只用其 PCM 作数值对照，OOA 的声道身份按表 11 检查。以上覆盖声道分配和输出列序，发行码流的实测范围另见下文。

独立移位对照在 `0x31EA`、`0x31EB`、`0x31EC` 上覆盖全部 16 个移位值。负向移位用整数向下取整公式与 truehd 0.9.0 核对。FFmpeg 9.1 对这些负值报告尚未实现，相关 PCM 只用于记录差异。

可选八路对照使用 FFmpeg 9.1 分别编码 5.1 和立体声，再把立体声压缩块移到第 6、7 列，沿用原有 FIR 参数和残差，重写第三子流的重启头、矩阵寻址和校验字段。噪声、定频、扫频三组各 1,920 帧。OOA 和 FFmpeg 分别读取组合后的 7.1 码流，46,080 个声道样本与原始信号一致。显式选择 0 和 1 另外核对前两路和前六路。商业编码器的兼容呈现另见下文合成场景。

[兼容呈现矩阵测试](../../tests/truehd_subwoofa.py)用 [Subwoofa f87f512](https://github.com/callumcomplains/subwoofa/tree/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-truehd) 独立编码 24 位整数母带。六档采样率各测 5.1 和 7.1，分别直接编码、带可逆下混矩阵编码、带矩阵和低位旁路编码。直接编码跨两次重启。该版本的[区间校验](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-truehd/src/lib.rs#L175-L213)取母带前几列，低阶呈现经过下混后可与该校验值不同，因此两组下混各限一个重启区间。每条码流的末 AU 保留 17 帧。

| 母带 | 送入 OOA 的码流 | 码流数 | 每条的呈现宽度 | 每条验证路径的整数样本总数 |
| --- | --- | ---: | --- | ---: |
| 5.1 | 编码器原流 | 18 | 2、6、6 | 482,524 |
| 7.1 | 修正呈现掩码及 major sync CRC | 18 | 2、6、8 | 551,456 |

编码器的[三子流头](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-truehd/src/sync.rs#L71-L94)将 `substream_info` 写为 `0x3c`，声明呈现 2 复制呈现 1，与八路布局冲突。测试仅将该字节改为 `0x7c` 并更新头部 CRC，保留所有压缩音频与子流校验。FFmpeg 9.1 直接解码修正前的 36 条原流，最高阶呈现的 482,524 个整数样本与母带一致。

OOA 裸流工具和 C 接口分段读取器分别核对 108 个呈现，按各自的列序与母带及下混公式逐样本一致。分段路径使用 90 kHz 时钟，初始时间超过 2⁵⁴，乱序交付三段并核对每个 AU 的时间和时长。这些结果覆盖合成兼容呈现。测试从本地源码和已有 Cargo 缓存离线构建[独立编码进程](../../tests/truehd_subwoofa.rs)，GPL 编码器仅链接到该进程。

ABI 1.54 的离线复测使用 [oadec 9592dc1 测试素材](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/README.md)中的六份合成码流，以及 [Netflix Open Content](https://opencontent.netflix.com/) 的 *Sol Levante*（2020，Netflix / Production I.G，[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/)）。从 48 kHz、24 位 IMF 立体声和 5.1 音轨各取第 119 秒起的 96,017 帧，用 FFmpeg 9.1 编码，按 193 字节分块读入 libooa，覆盖时钟回绕及 17 帧短尾。两个片段共 768,136 个整数样本与源 PCM 逐字节相同。八条流的十二组兼容呈现按角色对齐后与 FFmpeg 逐字节相同。两个第四呈现另与已有独立解码器摘要比较。商用编码器合成向量与本地编码的节目片段分别验证码流语法和无损往返，原生发行版节目仍待核对。

可选[逐样本对照](../../tests/truehd_pcm.py)用 FFmpeg 9.1 编码自写 PCM，再用 FFmpeg 和 OOA 分别解码，与原始信号逐字节比较。六档采样率分别覆盖单声道、立体声、2.1、3.0、3.1、4.0、4.1、5.0(side)、5.1(side)。每种组合测试静音、满幅脉冲、分声道正弦、相关 16 位信号、末 AU 仅 1 帧有效、长流时钟回绕。另从每条长流的第 61,440 帧重新起读。324 条完整流与 54 条重启片段共 17,481,354 个声道样本（含重复检查的尾段），全部一致。

[增量测试](../../tests/truehd_stream_tests.cpp)覆盖任意字节拆分、截断、EOF 与重置。[文件测试](../../tests/truehd_probe.py)用整数多项式长除法生成带校验的自写头部，覆盖四种子流组合、纯床、动态对象、混合场景、三种 ISF、槽位冲突、配置切换与时钟回绕。合成向量中的音频块仅用于定界。

另测 1,280 帧的立体声整数斜坡（从 n = 0 起，左路 n，右路 n − 2）时，FFmpeg 9.1 编码往返在第 2 帧左路即发生偏差。OOA 与 FFmpeg 解码同一文件的输出逐字节相同。该向量单列为编码往返差异，未计入上面的无损样本数。

可选对照命令在临时目录生成多音信号，调用本机 `ffmpeg` 编码并用 `ffprobe` 读取包表。两者只用于测试。FFmpeg 9.1 在六档采样率下生成的九份立体声或 5.1 文件共 4,539 个 AU，逐包字节偏移、长度、起始采样和总标称时长一致。这组文件仅覆盖兼容呈现。

```sh
python3 -B tests/truehd_probe.py build/ooa_truehd_probe --ffmpeg
python3 -B tests/truehd_pcm.py build/ooa_truehd_decode --channels 1 2 3 4 5 6
python3 -B tests/truehd_eight.py build/ooa_truehd_decode --ffmpeg --sweep
python3 -B tests/truehd_subwoofa.py build/ooa_truehd_decode build/libooa.dylib /path/to/subwoofa --ffmpeg
python3 -B tests/truehd_fourth.py build/ooa_truehd_decode build/ooa_truehd_probe --ffmpeg --sweep
python3 -B tests/truehd_render.py build/ooa_truehd_render --ffmpeg
python3 -B tests/truehd_fragmented.py build/ooa_truehd_render build/ooa_truehd_decode --ffmpeg
python3 -B tests/truehd_seek_container.py build/ooa_truehd_seek build/ooa_truehd_render --ffmpeg
python3 -B tests/truehd_segments.py build/ooa_truehd_segments build/ooa_truehd_decode --ffmpeg
```

## 载体和呈现

[Dolby TrueHD 高层码流说明](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf)（2018-02-07，§§2–5）定义 FBA 的访问单元（AU）、子流目录、呈现组合及输出顺序。[Dolby Atmos Renderer 指南](https://professional.dolby.com/siteassets/content-creation/dolby-atmos/dolby_atmos_renderer_guide.pdf#page=265)说明编码前的空间聚类。TrueHD 的无损范围是送入编码器的空间编码信号，制作工程中的对象可能已经合并。2、6、8 声道兼容呈现可单独播放，重构第四呈现后只消费该呈现的输出。

| 边界 | 识别与验证 |
| --- | --- |
| 裸流 | AU 长度为 12 位字数乘 2 字节。major sync 的 `format_sync` 位于 AU 偏移 4，FBA 为 `0xF8726FBA`，FBB 为另一种 MLP 语法。按 AU 边界、目录、校验和重启头确认同步。§5 的文件还允许开头有 16 字节 SMPTE 时间戳。 |
| Matroska | [`A_TRUEHD`](https://www.matroska.org/technical/codec_specs.html#a_truehd) 的每个 Matroska frame 对应一个 AU，初始化数据为空。分离 lacing 后恢复 frame 边界，保留 Block 时间与裁剪范围。不符合这一要求的 frame 按上文重组 AU。 |
| ISO BMFF | [Dolby 封装说明 §§2.4–2.8](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolby-truehd-mlp-bitstreams-within-the-iso-base-media-file-format.pdf#page=8)规定 `mlpa`、`dmlp`，每个 track sample 一个 AU。普通和分片 MP4 另接受一个 sample 含多个 AU 起点以及跨 sample 拆分的 AU。忽略入口中的固定声道数和样本位数，按 32 位整数解释采样率。按重组后的 AU 验证 major sync 和采样率。 |

FBA 的 `substream_info` 最高位标记 16 声道呈现存在，实际路数为 `16ch_channel_count + 1`。按 §§4.2、4.4 表 13–19，用 `extended_substream_info` 选择参与重构的子流，同时核对表 16 对较低呈现的约束。第四呈现可能只含扬声器信号。单独取第 4 条子流、识别 Atmos 标记或观察到 16 列缓冲都无法确定对象内容。

## 外部对照与候选后端

以下接口评估独立于原生检查器。首组对照使用 [truehdd 0.8.0，提交 e004cb7](https://github.com/truehdd/truehdd/tree/e004cb7965c6d8ac79a3a59484650f8f789291d9) 中的 [Rust 库 truehd 0.9.0](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/Cargo.toml#L1-L30)。[工作区锁文件](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/Cargo.lock#L596-L604)选用 [oamd 0.1.3](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/Cargo.toml)。两库均为 Apache-2.0，保留各自 LICENSE、[truehd NOTICE](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/NOTICE) 和 [oamd NOTICE](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/NOTICE)。作者将其定位为[研究实现](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L4-L7)，[功能表](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L71-L97)列出 DRC 只解析，seek、元数据插值及对象渲染由消费者负责。

| 候选 | 接口和取舍 |
| --- | --- |
| [FFmpeg n9.0.2](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/mlpdec.c#L408-L419) | 标记 `AV_PROFILE_TRUEHD_ATMOS` 后把解码子流上限设为索引 2。该声道解码器可作外部 PCM 对照。OOA 原生处理容器、TrueHD 声道和第四呈现。[许可](https://ffmpeg.org/legal.html)随构建选项核对，该文件为 LGPL-2.1-or-later。 |
| [LibTrueHD 75d2090](https://github.com/superuser404notfound/LibTrueHD/blob/75d2090039f09a52ac7bcc81e78fb2dafb1371af/include/truehd_atmos.h#L1-L38) | C API v2 可交付平面 float、元素和更新，采用借用缓冲及自动跳过损坏数据的策略。[MIT 包装层的固定分支](https://github.com/superuser404notfound/LibTrueHD/blob/75d2090039f09a52ac7bcc81e78fb2dafb1371af/Cargo.toml#L1-L31)默认关闭矩阵插值，影响带插值的对象 PCM。可参考接口，和 truehd 共用解码来源。 |
| [SpatialAudioBridge fb8f48c](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/Rust/SpatialAudioCore/include/SpatialAudioCore/SpatialAudioCore.h#L17-L31) | C 回调交付目标 PCM，可参考[中途接入和恢复测试](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/docs/validation.md#L17-L26)。[核心清单](https://github.com/kristofferR/SpatialAudioBridge/blob/fb8f48ce4dcabfa288057f47a79f740cc6cac899/Rust/SpatialAudioCore/Cargo.toml)为 Apache-2.0，另依赖 truehd 分支和 dca。 |
| [oadec 9592dc1](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-truehd/src/lib.rs#L40-L57) | 另一套 Rust 解码器，导出 `Decoder`、`MultiDecoder`、呈现和 ISF 身份。工作区 [0.14.0，GPL-3.0-only](https://github.com/blast1see/oadec/blob/9592dc198e078647ff8e9ea0c5ed90c45185571d/Cargo.toml#L19-L25)，定位为外部差分工具，保留独立的原始信号参考。 |

## 无媒体接口实测

以 Rust 1.100.1 编译上述 truehd 库，依赖版本与工作区锁文件一致。下表仅调用公开的[呈现映射](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/mod.rs#L103-L136)和[选择逻辑](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/mod.rs#L209-L256)。对每对输入调用 `PresentationMap::with_substream_info`，将 `[false, false, false, true]` 交给 `effective_presentations` 与 `substream_mask_by_required_presentations`。掩码 bit 0 指子流 0。

| `substream_info` | `extended_substream_info` | 索引 3 的掩码 | 实际索引 | 所需子流掩码 |
| --- | --- | --- | --- | --- |
| 0xC8 | 0 | 0x8 | 3 | 0x8 |
| 0xC8 | 1 | 0xC | 3 | 0xC |
| 0xE8 | 2 | 0xE | 3 | 0xE |
| 0xFC | 3 | 0xF | 3 | 0xF |
| 0x7C | 0 | 0 | **2** | 0x7 |

最后一行展示了自动回退。严格对象模式应核对实际索引。为保留该信息，可用 [`Decoder::decode_presentations`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L79-L121) 读取按有效索引返回的数组。单结果接口会直接选取首个有效输出。

第二组探针以 FBA、`substream_info=0xC8` 为上下文，给 [`ChannelMeaning::read`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/channel.rs#L40-L116) 输入自写十六进制字段。各行均以 `0000000000000001` 开头，表内列出其后的字节。将解析结果放入声明四条子流的 `MajorSyncInfo`，比较 [`StreamDescription::from_access_unit`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/describe.rs#L259-L285) 和 [`AccessUnit::get_channel_labels(3)`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/access_unit.rs#L368-L376)。

| 后续字节 | 声明的组成 | 实测 |
| --- | --- | --- |
| `2f9ed3880c82` | C、LFE、10 路 ISF、2 个动态对象 | 两个接口的标签都只有 C、LFE，动态对象计数字段的原始值为 1 |
| `2f9ef08bfe00` | 16 路纯声道床 | [`has_object_presentation`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/describe.rs#L154-L163) 为真，`carries_objects()` 为假 |
| `1f9ea194` | 单 LFE 床与 10 路 ISF | 摘要标签为空，AU 标签为 LFE |
| `1f9e2c00` | 首路 LFE 与 2 个动态对象 | 两个接口都给出 LFE |

第三组只验证 OAMD v0 的节目字段。用 `ObjectAudioMetadataPayload::read` 读自写的零元素载荷 `17 80` 和 `12 24 00`，前者解析为 LFE 加 11 个动态对象，后者为 10 路 ISF。[oamd 0.1.3 的 `b_dyn_object_only_program()`](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/src/payload.rs#L139-L161) 分别返回假、真，和两组载荷内的标志恰好相反。应按原始载荷和 [OAMD 节目结构](oamd.md#2-位序与节目槽位)核对。另需注意，truehd 功能表中“跳过床对象元素”的描述与锁定依赖有差异，[oamd 已尝试解析该元素](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/src/payload.rs#L434-L445)，解析成功也只说明取得了字段。这些测试只覆盖字段与接口行为，未解码压缩音频。

## 第四呈现的外部对照路径

以下步骤用于审查外部参考值的来源和时间语义，原生解码器独立构建。

1. 用 `Extractor` 分帧，[Parser](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/parse.rs#L163-L225) 与 Decoder 使用相同的呈现请求。保留 major sync、restart header、AU 偏移、原始 Evolution 载荷及诊断，及时取走分支记录。直接使用 [StreamFrame](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/stream.rs#L198-L215) 会失去原始载荷和部分配置。
2. 解码器已执行[矩阵插值、移位及 `ch_assign` 重排](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L784-L861)。以[返回值](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L916-L939)的 `sample_length × channel_count` 读取 `pcm_data[样本][输出列]`，按有符号 24 位整数留存参考，转平面 float 时除以 `2²³`。按连续配置、实际呈现、输出列标识信号，保留到 AU 的追溯关系。
3. 动态专用模式的可选 LFE 占第 0 列。混合模式按表 18 的床位序、表 19 的 ISF 环序、动态对象序号展开。ISF 码 2、3、4 分别对应 7+3、9+5、7+5+3 路，按 M/U/L 依次展开。其他码在此载体保留。[OOA 的通用 ISF 表](../../src/oamd_isf_format.hpp)范围更宽。表 18 位 9 指定 LFE2，已用独立激励核对 TrueHD 的源列和渲染路由。
4. 上游用 [`flags & 0x1000`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/extra_data.rs#L124-L156) 识别 Evolution，用 [payload ID 11](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L470-L498) 读取 OAMD。2018 年说明将该标志位列为保留，§4.8 只规定 EXTRA_DATA 外层结构。将这条路径标为实现证据。保留[包装字段与载荷字节](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/structs/evolution.rs#L11-L106)，逐项核对槽位类型、顺序、总数、分组和覆盖区间。区分本 AU 无新更新、解析失败、前驱缺失和节目冲突。后端可对损坏 OAMD 只发警告并继续输出 PCM。

## 时间和随机访问

第四呈现的标称 AU 在 48 kHz 下为 40 帧，在 96 kHz 下为 80 帧。按 Dolby §§2.7、4.6、4.7，`input_timing` 用于 FIFO，restart 的 `output_timing` 是输出首样本编号模 65536。连续区间展开回绕，以输出位置推进 minor AU，按实际有效长度处理流尾。单独保留容器 PTS、裁剪与配置边界。上游的[累计样本计数](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/stream.rs#L488-L505)跳过重复 AU，亦未计入 [`gap_before`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L193-L216)。拼接处需利用外部时间依据另行判定。

[稀疏索引](../../include/ooa/truehd_seek.hpp)在 AU 边界保存下一个未消费字节和完整工作线程副本。副本包含预测历史、列重排、矩阵插值、展开后的输出时钟、渐变和待生效事件。恢复后从该字节重放到目标采样。无新元数据的 major sync 本身不足以重建渐变。

### 时基的独立对照

OAMD 内层偏移和块因子的含义取自 E-AC-3 的 [ETSI TS 103 420 V1.2.1 §5.3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=24)。48 kHz 下，[truehdd 的单块示例](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L1056-L1071)将 AU 起点 3040、外偏 7、内偏 16 和块因子 1 映射到采样位置 3095，落在下一 AU。

[EP 3 175 446 B1 表 2 和第 0059–0060 段](https://data.epo.org/publication-server/rest/v1.2/publication-dates/20190619/patents/EP3175446NWB1/document.pdf#page=12)的实施例以 48 kHz 为基准。96 kHz 音频中，Evolution 时间戳 1000 对应 2000 个 PCM 样本。OAMD 内偏、块偏移和渐变时长也乘 2，音频起点保持原值。该实施例对应 `metadata-48k` 的更新时刻。两段未规定外层 `duration` 的单位。OOA 约定它与外偏共用时基。

[harlettizer b623e52](https://github.com/harletty/harlettizer/blob/b623e525b3c46d26386f00531bae0a17b3a6e842/crates/hz-mlp/src/encoder.rs#L1056-L1078) 的 `set_evolution_at` 接受 AU 内的源采样位置。96 kHz 下实测外偏 1–79 均按原值写入，零值则[省略字段](https://github.com/harletty/harlettizer/blob/b623e525b3c46d26386f00531bae0a17b3a6e842/crates/hz-meta/src/emdf.rs#L207-L215)。用它编码 817 帧、12 列的 96 kHz 测试信号，在第 3 个 AU 写入一次更新。取 `U = 160`、`m = 7`、内偏 0、块因子 1、`d = 64`。LFE 源列恒定为 1/32，观察 5.1 输出的 LFE。下表的样本序号从零计。

| 路径 | 更新起点 S | 渐变时长 D | 首个非零样本 | 首次达到目标 |
| --- | ---: | ---: | ---: | ---: |
| OOA `pcm` | 231 | 128 | 231 | 359 |
| OOA `metadata-48k` | 238 | 128 | 238 | 366 |
| [oadec e99b482](https://github.com/blast1see/oadec/blob/e99b48296edc7129fe2e387522574b217942ebec/crates/oadec-spatial/src/program.rs#L681-L702) 的 DAMF 与 `--render-timing stream` | 230 | 128 | 231 | 358 |
| [truehdd e004cb7](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L413-L441) 的 DAMF | 199 | 64 | — | — |

oadec 在 96 kHz 下把外偏向下取整到偶数，再将内偏、[块偏移和渐变](https://github.com/blast1see/oadec/blob/e99b48296edc7129fe2e387522574b217942ebec/crates/oadec-spatial/src/program.rs#L784-L787)换算到 PCM 时钟。实测非零渐变在起点的进度为 0，随后按 `(t − S) / D` 推进。truehdd 导出单块事件时取 `U + m + I` 并保留 `d`，多块导出受限，此处只对照元数据。OOA 默认对该非零外偏报告 `unsupported_oamd_clock`。

相同目标的更新也可能改变输出。例如 96 kHz 下 LFE 从样本 0 开始渐变，`D = 128`，下一 AU 在样本 80 用零内偏、零块因子和零渐变重申同一目标。OOA 在 80 处达到目标，oadec 的默认导出省略第二次更新，流式渲染在该处仍为目标的 `80/128`。将第二次内偏改为 1，两者都在 82 处达到目标。

仅改变 96 kHz 载荷的外层 `duration`，分别取缺省、0、1、80、160、2047、2048 和 4,196,351，oadec 的流式 PCM 和两套 DAMF 的事件保持不变。这组结果无法判定覆盖时长的单位。

对照覆盖 48 和 96 kHz，共 196 条单更新码流和 24 条渐变中从左移至右的双更新码流。其中 harlettizer 编码 158 条，手写 62 条。每条分别用三种时基策略读取，660 组中 476 组输出 5.1 PCM，117 组因时基未确定、67 组因覆盖区间不合要求被拒绝。OOA 按配置累计输出 438,500 帧，与上述增益公式逐样本比较，最大绝对误差低于 `4.66 × 10⁻⁹`。oadec 的 PCM 单独按其时基和插值公式核对。以上结果适用于自写信号和指定实现，商业编码器的时基与商业渲染器的输出仍待配对验证。

#### 显式时长与省略的零外偏

[harlettizer 5b3c22e 的 Evolution 写入器](https://github.com/harletty/harlettizer/blob/5b3c22e25f66f057eec46632d207d3718f6a8967/crates/hz-meta/src/emdf.rs#L196-L241)在外偏为零时省略该字段，独立写入可选的 `duration`。[离线测试](../../tests/truehd_reference_clock.py)用它写入七次对象控制，由 [ICL Forge b2621749](https://github.com/iainchesworthlabs/iclforge/blob/b262174995ca3c0236a47945003f197ab141f1ca/libs/truehd/src/encoder/layout_oamd.cpp#L22-L50)独立计算每次控制所在的 AU 和帧内位置、[读回外偏和时长](https://github.com/iainchesworthlabs/iclforge/blob/b262174995ca3c0236a47945003f197ab141f1ca/libs/truehd/src/io/evolution.cpp#L76-L90)，再用 `kBedMatrices` 编码并回解 12 列源信号。两项依赖均为 GPL-3.0-or-later，仅链接独立制样工具。复验使用上述版本的本地源码、Rust 2024、C++23 和 FFmpeg 9.1。

```sh
python3 -B tests/truehd_reference_clock.py build /path/to/harlettizer /path/to/iclforge
```

测试信号含一路 LFE 和两个左右换位的点声源，均为 96 kHz 的整数斜坡。每个时段为 3072 个源采样或 1536 个 48 kHz 刻度。按源采样计，七个外偏为 0、32、64、16、48、0、32。第 0 和第 192 个 AU 省略零外偏，后者恰在第 15360 个源采样接续前一段。末段截止于 21504，位于有效帧数 21489 和标称终点 21520 之间。渲染两条码流时均须指定 `--assume-au-offset` 和对应的 `--evolution-clock`。两种时基均由制样程序指定，商业编码器采用的单位仍需独立确认。

两条码流共 515,736 个 24 位源样本与编码前一致。裸流、首包 PTS 为 137 ms 的 MKV、带 ±137 ms 时间偏移的两种 MP4 和分片 MP4 共交付 214,890 帧 5.1 PCM，逐样本与原始列的目标路由一致，另核对 84 个乱序区间。普通 MP4 的正偏移生成 13,152 帧开头静音，负偏移从媒体起点裁掉同样的帧数。MKV 的首包时间保留在容器坐标中。八个容器共 2,152 个包的 `packet_pts` 与 FFprobe 一致，MP4 使用 `-ignore_editlist 1` 读取编辑前的媒体时钟。

## 语料与最小验收

### 发行曲的本地验证

[可选测试](../../tests/truehd_releases.py)使用创作者提供的 MKV。按文件 SHA-256 确定版本。测试只读取已下载的本地文件，每次生成一段临时 PCM，建议预留 1 GiB。媒体与音频输出由运行者在本地管理。

| 发行曲与来源 | MKV 全局流 | 有效帧 | 时间线 |
| --- | ---: | ---: | --- |
| Anthepriz — “Afraid of Deers (2025 version)” · [作者下载页](https://www.anthepriz.com/resources.html) · [发行目录](https://music.apple.com/us/artist/anthepriz/886170112) | 1 | 15,014,094 | 连续流，最后一个 AU 保留 14 帧 |
| Refestramus — “Storms,” from Morri's Rock Boutique · [乐队演示文件和授权说明](https://refestramus.com/demo-license/) | 1 原曲、2 伴奏 | 每轨 13,088,200 | 两个独立时钟段，分别为 163,320 和 12,924,880 帧 |

```sh
python3 -B tests/truehd_releases.py build /path/to/anthepriz.mkv /path/to/storms.mkv --render
ooa inspect /path/to/storms.mkv --stream 1 --segment 1 --output song.jsonl
ooa render /path/to/storms.mkv --stream 2 --segment 1 --target binaural --assume-au-offset --output instrumental.wav
```

三轨均为 48 kHz。使用 FFmpeg 解封装并以独立的 truehd 0.9.0（提交 `e004cb7`）显式选择第四呈现，逐 AU 核对选择和帧数，再与 OOA 的完整 16 列 s24le 输出比较 SHA-256。三轨共 41,190,494 帧、659,047,904 个整数样本。每轨摘要一致。结论针对上表下载版本。流媒体版本、制作工程中的原始对象及商业渲染器输出需要单独的对照。

《Storms》两条音轨在第 4,083 个 AU（从 0 起算）处重启。首段编码长度为 3.4025 秒，第二段的首包 PTS 为 3.444 秒。测试分别选择两段，按编码顺序计算整轨摘要，段间的 41.5 毫秒未计入 PCM。默认连续读取会报告时间不连续。

`--render` 另用显式 `--assume-au-offset` 在每轨的音乐段比较最后 4,096 帧。7.1.4 和双耳的索引输出分别与 OOA 连续渲染的相同区间逐字节一致。这项检查覆盖状态恢复和滤波尾部。

### 商业编码器的合成场景

[本地差分测试](../../tests/truehd_dee.py)使用 oadec 固定版本的[手写场景](https://github.com/blast1see/oadec/tree/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures)和[带 trim 的编码](https://github.com/blast1see/oadec/tree/9592dc198e078647ff8e9ea0c5ed90c45185571d/crates/oadec-cli/tests/fixtures/trims)。素材由运行者在本地提供。场景含 5 个定频信号、3 次脉冲和静音 LFE，第四呈现为 LFE 加 11 列动态对象。两次编码均为 48 kHz，每条含 63 份 OAMD，外层偏移字段缺省。渲染显式指定 `--assume-au-offset`，检查器保留缺省状态。

| 编码器 | 有效帧 | 验证点 |
| --- | ---: | --- |
| DEE 5.2.1 | 96,000 | 2,400 个 AU，7.1.4 的首段渐变、声像运动、定频方向与脉冲时间，room-v1 立体声中心增益 0 dB |
| DEE 6.5.4 | 96,256 | 第 48,440 帧重设基准矩阵时继承增量格式，终止 AU 有效 16 帧。room-v1 立体声中心增益 −3 dB，默认 v2 的立体声路径在此文件报告 `unsupported_balance` |

```sh
python3 -B tests/truehd_dee.py build /path/to/authored-scene.mlp /path/to/authored-scene-trims.thd
```

按输入 SHA-256 识别两条码流，允许只给其中一条。四个呈现的 5,383,168 个整数样本已与固定 truehd 0.9.0 逐样本核对，前三个呈现另与 FFmpeg 9.1 核对。脚本包含按文件列序排列的参考 PCM 摘要，也可用 `--reference PATH` 指定接收裸流路径与呈现序号、向标准输出写交织 s24le 的独立解码程序。7.1.4 乱序片段与连续导出的相同区间逐字节核对。方向、时间及增益的验证限于该合成场景，商业渲染器的逐路对照仍待补充。

truehd 的[测试清单](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/Cargo.toml#L9-L12)说明部分测试依赖不可分发的码流与转储。其[纯床参考摘要](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/tests/decode_verify.rs#L574-L613)可供设计对照。OOA 仅登记有明确条件的本地语料或自写合成信号。代码许可、素材权利、专利、商标和产品认证分开审查。

| 验收阶段 | 最小证据 |
| --- | --- |
| V1–V2 载体和兼容呈现 | 完整 AU 与任意分块的目录、位置和选择一致。覆盖缺第四呈现、纯床、截断、CRC 错误与配置变化。按扬声器身份和统一位深、增益对比独立基础 PCM。 |
| V3 第四呈现 | 经授权的编码后逐列整数参考或第二套解码器差分，逐样本比对有效长度、插值块和通道重排，分别记录参考来源。另查重启校验、dialnorm、DRC 和已应用的增益。 |
| V4 绑定 | 已知两条运动轨迹及独立 LFE 激励，交换两列、交换元数据、移动一个采样均应检出。比较跨 AU 更新、回绕、短尾、reset 和 seek。来源声轨与空间聚类后的列分开记录。 |
| V5–V6 渲染与宿主 | 对 2/6/8/10 路逐扬声器核对时序、方向和增益。覆盖长流空间上限、返回帧生命周期、跨平台安装与旧 ABI 消费。混合床与 ISF 另需逐分量激励和独立矩阵对照。 |

原生路径复用 [OAMD 解析器](../../include/ooa/oamd.hpp)、[增益计算](../../src/renderers/oamd_gains.cpp)和[增益插值](../../src/renderers/oamd_mix.cpp)。TrueHD 以第四呈现的槽位和展开后的采样时钟驱动渲染。JOC 继续通过 [JocBoundFrame](../../include/ooa/joc_scene_binding.hpp) 提供信号行与旁路 LFE。两个入口各自维护时间线和信号来源。
