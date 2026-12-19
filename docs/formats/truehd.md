# TrueHD 解码与对象渲染

构建目录提供四个离线工具。`ooa_truehd_probe` 检查 FBA 访问单元（AU）和 OAMD v0，`ooa_truehd_decode` 导出兼容呈现或第四呈现的源列，`ooa_truehd_render` 按内嵌元数据生成 PCM，`ooa_truehd_seek` 用一次连续解码建立索引，按指定顺序读取多个区间。基础解码只需 C++20 和 OOA 核心，扬声器渲染另需固定版本 libear。安装包和 C ABI 的范围见[支持矩阵](../SUPPORT.md)。

## 使用

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_truehd_decode ooa_truehd_probe --config Release
build/ooa_truehd_decode input.thd output.s24le
build/ooa_truehd_decode --presentation 2 objects.thd compatibility.s24le
build/ooa_truehd_decode --presentation 3 objects.thd signals.s24le
build/ooa_truehd_probe --embedded-oamd objects.thd
build/ooa_truehd_probe input.thd
build/ooa_truehd_probe --units --require-dynamic objects.thd
build/ooa_truehd_probe --oamd program.bin objects.thd
build/ooa_truehd_probe --oamd program.bin --anchor-au 1 --sample-offset 7 objects.thd
```

## 文件工具与容器

带文件 I/O 的 [FFmpeg 前缀](../../third_party/ffmpeg/README.md)启用本地容器输入。FFmpeg 负责解封装，PCM 和对象信号由 OOA 还原。安装的 `ooa` 通过 [C ABI 1.7](../HOST_API.md#truehd-的-c-接口) 读取同一音轨。解码可用 `read` 或 `full` SDK，渲染需要相应后端。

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

四个独立工具也接受 MKV 和 MP4，读取裸流时省略 `--stream`。检查器的字节位置和标称样本数针对完整编码音轨。解码和渲染工具的 `--start-sample`、`--frames` 针对容器裁剪后的连续有效帧。每个包需含完整 AU。解码器处理所有 AU，包括编辑范围以外的音频，保留预测器、对象控制和双耳滤波历史。导出端先补偿处理延迟，再取编码器有效范围与容器区间的交集，最后按用户范围截取。

| 封装 | 验证范围 |
| --- | --- |
| MKV | `A_TRUEHD`，支持单包多 AU，以及 Xiph、固定长度和 EBML lacing。每个 Block 的正负 `DiscardPadding` 按整个块分配一次。`CodecDelay` 与块首裁剪重叠时取交集。检查有时间戳的块首相对编码时钟的偏差，允许一个刻度的量化误差。 |
| MP4 | `mlpa`，按轨道 ID 关联样本。支持无编辑或 v0/v1 编辑列表。媒体段时长为正、起点非负、速率 1×，可以重复同一区间，也可以早于前一段，见下文的编辑重放。列表首项可以是 `media_time = -1`、时长为正的 1× 空编辑，其后至少一个媒体段。媒体起点使用轨道时基，段时长使用电影时基。按半开区间的两个绝对端点确定采样边界。 |
| 本地分片 MP4 | 初始化段含 `moov/mvex`，后接连续的 `moof/mdat`。支持多轨、交错 `trun`、片前或全局 `sidx`、可选 `mfra`。编辑可省略、沿用普通 MP4 的多段编辑条件或采用零起点、零时长、1× 占位项。开头空编辑之后，最后一个媒体段可以时长为零，表示播放到轨道末尾，与 FFmpeg 分片封装写出的形式一致。 |

每个分片的 `mfhd` 序号从 1 连续递增。每轨在片内最多一个 `traf`。同轨的多个 `trun` 按物理位置递增，后续 run 提供显式 `data_offset`。所有轨的区间精确覆盖该片的 `mdat`，允许音频和视频交错。选中轨时基为源采样率的倒数，`tfdt` 从 0 连续递增，每个样本为一个标称 40、80 或 160 帧的 AU，PTS 等于 DTS。解码器按最后一个 AU 的有效帧数裁剪。

选中轨的 `sidx` v0/v1 每项直接引用一个 `moof/mdat`，核对字节范围、标称时间与时长。伴随轨的导航偏移只描述自身序列，读取音轨时由共享数据区的实际边界确定分片位置。尾部若有 `mfra`，要求 `mfro` 完整，选中轨每片有一项 v0/v1 `tfra`，校验时钟和 `moof` 位置。三个序号各可占 1–4 字节，定位片内首 run 首样本。`traf` 号接受实际序号和 FFmpeg 在共享片中写入的 1。

每个 MP4 媒体段保留区间为 `[ceil(t × R), ceil((t + d) × R))`，`t`、`d` 是按各自时基换算后的精确秒数，`R` 是音轨采样率。两段在同一 AU 内也能分别截取。编码时钟和滤波器历史贯穿被剪掉的样本，导出和定位使用拼接后的可听帧序号。TrueHD 按取整后的采样序号判断两段是否共用采样，只共用轨道时基上的刻度而没有共同采样时连续播放。DTS 的重叠检查仍使用原始有理时间，早于采样取整。读取到轨道末尾时校验编辑范围，允许时长向上取整产生的小于一个电影刻度的误差。

开头有空编辑时，输出按电影时钟排布。空编辑时长 `e` 输出 `ceil(e × R)` 帧明确的静音。其后第 k 个媒体段占输出帧 `[ceil(T_k × R), ceil(T_{k+1} × R))`，`T_k` 是电影时间轴上累计的精确起点，各段长度不单独取整，整条输出与电影时长相差不到一帧。每段从媒体起点之后的首个采样连续取帧。原始 AU、预测历史和对象元数据仍来自实际媒体，静音不送入解码器或渲染器。若电影取整让某段比其媒体跨度多出一帧并与下一段重叠，该采样按编辑重放再解一次。没有空编辑的列表保持上段的媒体时钟语义。`--start-sample` 和 `--frames` 按含静音的输出帧计数，`ooa` 的 JSONL `segment` 行以 `leading_silence` 报告静音帧数。

编辑重放只用于 TrueHD 的 MP4 编辑列表。编辑按列表顺序输出，切成若干轮，每轮内的采样区间严格递增。下一段起点早于前一段终点时开始新一轮，例如 A、B、A 分为 [A, B] 和 [A] 两轮，B、A 和倒序排列的 C、B、A 每段各成一轮。倒序排列编辑段指列表顺序倒置，段内仍按 1× 正向播放，现已支持。反向播放段指速率为负、段内采样倒着播放，与零速率停留和其他变速一样仍被拒绝。DTS 容器路径仍要求媒体段升序且互不重叠。

顺序解复用时，工作线程送入包含某轮首个采样的包之前先保存一份状态，同一个包只存一份。前一轮的最后一个可听采样交付后，最远的工作线程暂停保存，改由已保存的状态从该包的逻辑字节处重读整 AU，在新的工作线程中重新解码到下一轮结束，必要时继续向后读新包。最后一轮结束后恢复最远的工作线程，把剩余的包解完。整条轨道因此仍至少完整解码和校验一次，重放的 AU 再解一次。每次恢复多出的预滚不足一个包，另加渲染器或双耳滤波器的延迟，这些帧按隐藏样本处理。解码器、扬声器渲染和双耳滤波器都按相同的复制合同恢复：ooa 命令行使用 `truehd_clone`，双耳输出在创建时打开 `OOA_TRUEHD_CLONEABLE`，独立渲染工具让双耳滤波器保留声床历史。每轮结束时，双耳输出照常补出滤波器尾部。

重放读取需要从容器字节直接寻址，与乱序读取共用[容器字节映射](../../src/cli/packet_seek_source.hpp)，有编辑重放时才建立。内存包括映射表、每个不同重放起点一份工作线程副本和一份暂停的最远状态。在自写的测试流上，第四呈现解码器的一份副本约 30 KB，5.1 或 7.1.4 扬声器渲染器的副本约 31 KB，双耳滤波器的副本（含保留的声床历史）约 22 KB。解码时间随重放跨度增长：每轮要从保存点重新解码到前一轮结束的包。工具在一行 `replay:` 中报告保存的状态数、从最远包回退到保存点的最大帧数（最远重放距离）和最大预滚帧数，`ooa` 在 JSONL 的 `end` 行写 `replay_states`、`replay_distance` 和 `replay_preroll`，此时 `end.frames` 也计入重复解码的 AU。`inspect`、`tracks`、`programmes` 和检查器只按编码顺序读取一次，不做重放。

| 两小时 48 kHz 轨道的映射表（每 AU 1,520 字节） | 内存 |
| --- | ---: |
| 一个连续的 `mdat` | 0.1 KiB |
| 每秒一个音频块，其间 4 MB 视频 | 226 KiB |
| 每 0.5 秒一个音频块，其间 2 MB 视频 | 450 KiB |
| 每个 AU 单独交错，其间 16 KB | 66 MiB |

表中数字用模拟的包位置调用映射表统计堆内存得到，与实际文件的块布局有关。最远重放距离取决于编辑列表：最后一段回到轨道开头时，接近整条轨道的长度。本机 Release 构建解码 0.12 秒的自写对象流约为 77 倍实时，可据此粗估重放耗时。

MKV 默认要求全轨时间连续。遇到独立编码节目拼接，可显式使用 `--segment N` 按从零起算的段号分别读取。段内使用 FBA 编码时间，容器按相邻 Block 检查跳变。后续段要求正向时间间隙与完整 major sync 同时出现，所有子流重启时钟和前序校验值均为零。可能由整 AU 丢失与 16 位时钟回绕共同解释的边界会被拒绝。选段后，裸流字节和用户帧范围从本段起算。`segment_pts` 和 `time_base` 记录解封装器给出的首个包时间戳与时基，供宿主定位到原文件。段间空隙由宿主管理。`CodecDelay` 相对整个轨道生效。

文件工具处理本地文件。中间或末尾的 MP4 空编辑、连续多个空编辑、反向播放或变速编辑、跨包拆分 AU 与网络分段尚待支持。空编辑只用于 TrueHD，DTS 容器路径仍拒绝。缺少尾索引及外部长度时，完整片边界上的提前结束与正常 EOF 无法区分。选中轨的索引指向错误片段时会拒绝读取。

## 乱序读取

```sh
cmake --build build --target ooa_truehd_seek --config Release
printf '48000 512\n120 240\n48000 512\n' > ranges.tsv
build/ooa_truehd_seek --presentation 3 --ranges ranges.tsv objects.thd signals.f32le
build/ooa_truehd_seek --target binaural --filters oar-direct --ranges ranges.tsv movie.mkv ears.f32le
build/ooa_truehd_seek --target 7.1.4 --stream 1 --interval 24000 --max-checkpoints 128 \
  --ranges ranges.tsv movie.mkv room.f32le
```

[读取工具](../../tools/truehd_seek.cpp)按行接收从 0 起算的开始帧和正帧数，以空格或制表符分隔。每行对应容器裁剪后可听时间线上的半开区间。MP4 编辑重放时，后续轮次的输出帧映射回较早的编码帧，读取器按一般跳转从最近的检查点恢复。允许倒序、重叠与重复。输出按请求顺序拼接为交织 f32le，只创建新文件。任何区间越界或源流未通过完整校验都会使整批失败。`--presentation 0…3` 保持 C 接口原始列序，整数按 2²³ 归一化。7.1 的侧环绕在后环绕之前，与 s24le 文件工具的顺序不同。`--target` 选择扬声器或 `binaural`，支持与渲染工具相同的 `--profile` 和 `--assume-au-offset`。双耳可用 `--filters` 选择固定滤波器。

`--interval` 默认 24,000 帧，检查点落在达到间隔后的首个 AU 边界。`--max-checkpoints` 默认 128，包含流首。达到预算时保留流首与其后每隔一个的检查点，实际间隔加倍。设为 1 时每次从头重放。JSON 的 `frames` 为可听总帧数，`indexing_ms` 与 `ranges_ms` 分别记录初始化和批量读取时间，`preroll_frames` 为各次恢复到目标帧的预滚总量，`bytes_read` 仅统计查询阶段提交给缓存的 FBA 字节（含预取）。

[容器字节映射](../../src/cli/packet_seek_source.hpp)合并物理连续的包，按文件位置变化记录区间。MKV 逐包核对原文件和解封装字节，Header Stripping 等需要重建数据的轨道可用顺序工具。相邻裁剪段连续解码。计入双耳前瞻后，裁剪区内的快照可跳过至少一个完整 AU 时，读取器直接恢复后段的解码与对象状态。索引占用包括受限的工作线程副本，以及随文件中物理断点和可听区间增长的映射表。索引只在本次打开期间有效。宿主边播放边建索引见 [C++20 读取接口](../HOST_API.md#truehd-随机读取)。

双耳快照保留当前未满的输入块、待交付的两路输出和最近 `ceil(L/256)` 个完整输入块，其中 L 是所选滤波器长度。恢复时按时间顺序重建卷积历史。以 48 kHz、固定头位和同一滤波器读取，补偿 255 帧延迟，最后一个区间可取排空块的有效前缀。双耳快照较大，长文件可用 `--max-checkpoints` 限制内存占用，例如从 32 个开始。滤波器历史的恢复在宿主工作线程运行。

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

## 第四呈现渲染

按[构建说明](../../README.md)准备 libear 和可选的 [ISF 矩阵](isf.md)。扬声器渲染独立于 FFmpeg、KISS FFT 和 JOC。裸流输入从字节 0 的 48 kHz FBA major sync 开始。示例导出整段 7.1.4 和从第 2 秒起的一秒 5.1。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DOOA_LIBEAR_PREFIX="$LIBEAR" -DOOA_ETSI_ISF_TABLES_DIR="$ISF_TABLES"
cmake --build build --target ooa_truehd_render --config Release
build/ooa_truehd_render --target 7.1.4 objects.thd room.f32le
build/ooa_truehd_render --target 5.1 --start-sample 96000 --frames 48000 objects.thd excerpt.f32le
```

输出为无文件头的小端交织 float32。每列源整数乘以 `2⁻²³` 后混音，保留叠加产生的峰值，电平可超出 ±1。仅创建新文件。切片按有效 PCM 帧从零计数，起点包含在内，省略帧数时取至流尾。命令行从流首重放并检查完整输入，越界、解码或写入失败时删除本次部分输出。

| `--target` | PCM 列顺序 |
| --- | --- |
| `2.0` | L R |
| `5.1` | L R C LFE Ls Rs |
| `7.1` | L R C LFE Ls Rs Lb Rb |
| `5.1.2` | L R C LFE Ls Rs Tsl Tsr |
| `5.1.4` | L R C LFE Ls Rs Tfl Tfr Tbl Tbr |
| `7.1.2` | L R C LFE Ls Rs Lb Rb Tsl Tsr |
| `7.1.4` | L R C LFE Ls Rs Lb Rb Tfl Tfr Tbl Tbr |
| `9.1.6` | L R C LFE Ls Rs Lb Rb Lw Rw Tfl Tfr Tsl Tsr Tbl Tbr |

`--profile` 默认采用 [`native-room-s420-s448-v2`](../rendering-oamd.md)。可选 [`ooa-room-v1`](../rendering-ooa-room.md) 和 [`ooa-isf-reference-v1`](../rendering-isf-reference.md)。活动的 ISF 槽位需要相应矩阵。9.1.6 上只有显式选择 `ooa-isf-916-approx-v1` 才会从 7.1.4 近似计算 ISF，其余模式遇到该组合返回 `missing_isf_matrix`。床和动态对象可直接渲染至 9.1.6。TrueHD 明确提供 LFE 和 LFE2 两列时，各自按对象增益送入同一 LFE，立体声目标丢弃两者。JOC 的低频绑定条件单独定义。

### 耳机输出

在上述扬声器构建中配置 [liboar](../../third_party/oar/README.md) 和 [libiamf](../../third_party/iamf/README.md) 的固定前缀后，`ooa_truehd_render` 可输出 L、R 两列双耳 PCM。先按上述 profile 渲染至 7.1.4，再把各列按扬声器身份送入 liboar 的虚拟扬声器。此路径使用声道床的空间信息，未应用每个对象独立的耳机混音指令。启用 AAC 的 libiamf 要求匹配其构建收据的 FFmpeg 前缀。

```sh
cmake -S . -B build -DOOA_OAR_PREFIX="$OAR" -DOOA_IAMF_PREFIX="$IAMF" \
  -DOOA_FFMPEG_PREFIX="$FFMPEG"
cmake --build build --target ooa_truehd_render --config Release
build/ooa_truehd_render --target binaural --filters oar-direct objects.thd headphones.f32le
```

`--filters` 可选 `oar-ambient`（默认）、`oar-direct` 或 `oar-reverberant`。文件工具保留滤波历史，补偿 256 帧处理块产生的 255 采样延迟，末尾排空滤波器并裁至源音频的有效长度。截取范围使用补偿后的时钟。C++ 的 `TruehdRenderer` 交付扬声器 PCM，双耳处理由文件工具调用现有场景后端完成。

### 事件与状态

每个载荷使用唯一的默认对象元素和同载荷的控制参数。默认要求显式外层偏移、稳定槽位、严格递增的事件起点。外层持续时间、对象备选元素、多个候选对象元素和起点冲突会返回错误。扩展区须与 Evolution 声明相符。内层长度之后至奇偶校验字节之前仅接受零填充。

已知编码器将零外偏写成字段缺省时，可显式传 `--assume-au-offset`，对应 C 配置 `assume_au_offset=1` 和 C++ `TruehdRenderer::create(config, true)`。该约定以承载 AU 首样本为外层锚点，保留内层偏移和块因子。显式 `frame_aligned=false` 的无偏移载荷仍拒绝。原始输出和检查器始终保留缺省状态。此选择已用下文独立编码器验证，其他编码器需要各自核对。

1. 按 `AU.output_sample + Evolution.sample_offset + update.start_sample` 定位事件。`update.start_sample` 已包含内层偏移和块因子。外层相加采用下文的实现对照规则。进入播放队列的只有未来的增益矩阵，两个偏移相加最多提前 4094 个采样。
2. 首事件前保持静音。零时长立即切换。时长 D 的事件在起点推进首个 `1/(D+1)` 步，在起点加 D 处到达端点。新事件从上一采样实际应用的增益继续。无新载荷的重启点保留渐变、待生效更新和对象历史。
3. 解码器按终止字段裁剪尾部。事件可在最后一个有效采样开始，未结束的渐变止于音频末尾。整条流缺少事件或仍有尚未开始的事件时，`finish()` 分别返回 `missing_embedded_oamd` 或 `oamd_update_out_of_range`。

[`TruehdRenderer`](../../include/ooa/truehd_renderer.hpp) 在宿主工作线程运行。给 `create` 提供采样率 48000 的 `OamdRenderConfig`。C++ 宿主可传目标屏幕、置换扬声器顺序，或用 `first_target` 在首次激活时直接应用目标。每次 `push` 后按 `consumed_bytes` 继续送入剩余字节。每个 `unit_ready` 结果拥有至多 40 帧平面 PCM，携带 `epoch`、AU 字节位置和展开后的输出时钟。错误后用 `reset(new_epoch)` 从流首重新开始。

宿主需要重复跳转时，可保存 `clone(new_epoch)` 和下一个未消费字节的位置。副本独立拥有预测器、部分 AU、元数据前驱、待生效事件和渐变进度，仅读取共享的目标配置。恢复时从保存的字节位置继续送入同一流，丢弃目标前的输出。宿主控制保留副本的数量。文件工具按顺序处理，未生成持久化索引。

## 原生 PCM 解码

[`TruehdDecoder`](../../include/ooa/truehd_decoder.hpp) 接受从 major sync 开始且采样率恒定的裸流。调用方在工作线程串行调用 `push`，每次按 `consumed_bytes` 重新提交余下输入。返回 `unit_ready` 时可读取本次结果拥有的 `frames × channels` 个有符号整数。文件尾调用 `finish`，截断和解码失败保留出错 AU 的起点。新节目或跳至独立重启点时先 `reset`。

### 选择兼容呈现

| FBA 源采样率 | 每 AU 标称帧数 | 0x31EB 噪声池长度 |
| --- | ---: | ---: |
| 44.1、48 kHz | 40 | 64 |
| 88.2、96 kHz | 80 | 128 |
| 176.4、192 kHz | 160 | 256 |

解码器按原采样率输出，`TruehdPcmResult::sample_rate` 给出 Hz。兼容呈现可通过 `ooa decode --base` 写入同采样率 WAVE。C 宿主使用 [`OOA_TRUEHD_NATIVE_RATES`](../HOST_API.md#truehd-的-c-接口) 启用扩展，第四呈现及其渲染仍限 48 kHz。

`--presentation 0`、`1`、`2` 分别请求标称 2、6、8 路呈现。C++ 构造参数对应 `TruehdPresentation::two_channel`、`six_channel`、`eight_channel`。`reset` 保留选择。呈现可以复用低阶音频，例如标称 8 路呈现复制 5.1 时实际交付 6 路。返回结果中的 `presentation` 是请求或自动选中的索引，`substream_mask` 是实际使用的物理子流，`speakers` 按 PCM 列给出静态存储的扬声器身份。

默认模式对一、二、三条物理子流分别选择索引 0、1、2，要求该呈现引用末条子流。**四子流文件需显式选择呈现**。工具检查所有子流的外层结构，只解码所选掩码对应的音频块。请求索引 3 时，文件必须声明第四呈现。

| 实际布局 | 物理子流掩码 | C++ 输出顺序 | s24le 文件顺序 |
| --- | --- | --- | --- |
| 单声道 | 1 | C | FC |
| 立体声 | 1 | L R | FL FR |
| 5.1(side) | 2、3 | L R C LFE Ls Rs | FL FR FC LFE SL SR |
| 7.1 | 4、5、6、7 | L R C LFE Ls Rs Lb Rb | FL FR FC LFE BL BR SL SR |
| 5.1.2 顶前 | 4、5、6、7 | L R C LFE Ls Rs Tfl Tfr | FL FR FC LFE SL SR TFL TFR |
| 5.1.2 顶侧 | 4、5、6、7 | L R C LFE Ls Rs Tsl Tsr | FL FR FC LFE SL SR TSL TSR |

掩码从低位起对应子流 0、1、2。掩码 4 只使用子流 2，掩码 5 使用 0 和 2，掩码 6 使用 1 和 2，掩码 7 使用全部三条。按表 10–11，8 路声道掩码 `0x4f` 配合标志位 11 为零表示 7.1，`0x1f` 按该位区分顶前和顶侧。**7.1 的 C++ 结果沿用 OOA 的侧环绕在前顺序，裸文件按常用的后环绕在前顺序交织**。文件工具打印实际列名。

[`ooa_truehd_decode`](../../tools/truehd_decode.cpp) 只创建新文件，输出无文件头的 24 位小端交织 PCM。每个样本占三个字节，保持编码整数电平，跳过 DRC 和响度归一化。输入须在字节 0 对齐首个 AU，各重启点须保持选中呈现的列身份。解码出错时移除本次创建的部分输出。

### 第四呈现的源信号

`--presentation 3` 和 `TruehdPresentation::fourth` 启用实验性 48 kHz 路径。掩码 8、12、14、15 分别引用子流 3、2+3、1+2+3 和 0+1+2+3。解码器按各段重启头的范围拼接连续源列，应用第四段的矩阵、输出移位与 `ch_assign`。使用低阶的原始预测结果，低阶呈现自身的矩阵仅影响显式选择该呈现的解码。

`fourth_slots` 的每个元素对应一列输出整数，`speakers` 留空。文件工具按此顺序输出并打印列名。动态专用节目的可选 LFE 排在最前。混合节目先输出床，再输出按环与序号排列的 ISF，最后输出动态信号。列名代表编码后的信号身份，`Obj1` 表示本节目的第一个动态信号。上游空间聚类可能已合并制作工程中的对象。扬声器输出由第四呈现渲染器计算。

`0x31EC` 的两个块均可更新矩阵。基准行描述、增量格式和增量值按行号独立继承。基准行描述提供目标列、精度、移位、旁路位数、噪声字段和源列掩码，随后按行读取系数。掩码最低位对应源列 0。每行最多 3 个旁路位和一个 4 位噪声量级。重设基准行可沿用增量。关闭插值清空活动行的增量值并保留格式。

插值使用当前 AU 的采样序号 `i`，第二块继续计数。设 `a` 为基准行与当前信号的点积，`d` 为增量行点积，均已应用系数精度及移位。噪声值为 `n` 时，量化和加旁路位之前的值为 `floor(a + floor(d) × 819 × i / 32768 + n)`。末块的基准行加完整增量得到下一 AU 的起点。系数、增量及端点使用 32 位有符号 Q18，范围为 [−8192, 8192)。编码增量的分数位数减去系数移位再加增量精度至多 18。

### 块解码与校验

- [原生块解码器](../../src/truehd_decoder.cpp)按重启字区分语法。`0x31EA` 每个子流段 1–4 块，`0x31EB` 与 `0x31EC` 为 1–2 块，每块至少 8 帧，合计为该采样率的标称 AU 帧数。按存在掩码更新块长、矩阵、移位、量化和各路编码参数。重启点清空预测历史，普通块继承未更新的参数。
- [残差](../../src/truehd_residual.hpp)采用定长或三套 Huffman 前缀码。FIR 最多 8 阶、IIR 最多 4 阶，总阶数至多 8，联合启用时共用预测移位。系数宽度加缩放位数最多 16 位。支持显式 IIR 初态。两个点积相加并移位得到预测值，按量化步长向下取整后加残差。FIR 保存矩阵处理前的样本，IIR 保存该样本与量化前预测值的差。
- 所需子流按源列连续拼接。低阶矩阵的系数和旁路位照常消耗，只有最高参与子流的矩阵作用于输出。每行先累加再量化，随后加旁路位，依次原位运算。兼容呈现每块最多 8 行，分数精度至多 14 位。第四呈现最多 16 行。每列的输出移位为 4 位有符号数，范围 −8 到 +7。负值执行算术右移，向负无穷取整，非负值执行左移。移位在最后一行矩阵计算后、输出列重排前执行。`0x31EA` 追加两列噪声输入，`0x31EB` 和 `0x31EC` 使用各行噪声量级。
- [矩阵噪声](../../src/truehd_dither.hpp)由重启头的 23 位种子推进。按多项式 x²³ + x⁵ + 1，每次取高 16 位并前进 16 步。`0x31EA` 每帧将高、低两个有符号字节乘以 2 的 `dither_shift` 次方。`0x31EB/EC` 每 AU 用 N/2 对字节查表生成 N 项，N 为覆盖标称帧数的最小二次幂。自末行起从 1 计数为 r，AU 内采样从 0 计数为 i，索引为 `(r + (2r+1) × i) mod N`。量级 0 关闭噪声，其他量级将表值乘以 `2^(scale−7)`。
- `lossless_check` 按移位后的矩阵列累计，随后按 `ch_assign` 重排。进入下一个重启点时核对上个区间的 PCM 校验字节。单独起读时跳过首个前驱校验，末段没有后继重启头。仅在完整块结束并对齐后识别终止字段，所选各子流须声明相同的流尾裁剪量。需要整文件成功的调用方应等待 `finish`。
- 预测还原、矩阵更新和最终移位的结果须落在有符号 24 位内。显式 FIR 初态和额外块保护返回错误。

[Dolby 高层码流说明](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=18)给出块边界、重启头和终止字段。`block_header()` 与 `block_data()` 的内部规则依据自写码流、已知整数信号及外部编解码器的黑箱对照验证，证据范围限于已测编码工具组合。

## 内嵌 OAMD

`ooa_truehd_probe --embedded-oamd` 以单一稳定节目为单位检查全部 AU，要求至少一个匹配的 OAMD。第四呈现的 PCM 解码也使用同一[读取路径](../../src/truehd_probe.cpp)，允许仅含音频的段。需要保留元数据时读取 C++ 结果的 `oamd` 字段，包含本 AU 新增的原始载荷字节、解析后的元素、外层配置和保护码。没有新载荷时该字段为空。调用方可在下一次 `push`、`reset` 或销毁解码器后继续读取之前的结果。

- 以 major sync 标志 `0x1000` 和已校验的 EXTRA_DATA 为入口。按扩展区内的 12 位字节数限定 Evolution v0，复用 EMDF 载荷语法，读取 ID 11。该标志在 2018 年高层说明中属于保留位，具体用法来自独立实现对照。普通 EMDF 的同步字和保护要求保持不变。Evolution 接受字节对齐的零填充。若声明长度为奇数字节，允许计入奇偶校验前的整字对齐填充，至多 15 个零位。外偏限单组 11 位，续位为 1 时拒绝。
- 每 AU 接受一个可唯一识别的 OAMD。检查床实例和扬声器、ISF 格式与环内序号、动态对象序号。重复 ID、截断、未知列顺序或槽位不符会失败。选择兼容呈现时对第四呈现的载荷内容保持独立。
- `embedded_oamd` 记录 AU、样本位置、载荷大小、密钥编号及保护码。保护字段的存在与认证结果分别报告，当前 `protection_verified` 为假。分组、去重和密钥验证仍待实现。
- 有显式外层偏移且默认对象元素唯一时输出 `embedded_oamd_update`，起点按本 AU 输出时钟、外层偏移、OAMD 偏移和块因子计算。偏移缺失时报告 `null` 并保留载荷。检查器按标称帧数在 EOF 核对更新范围，消费流式记录时须确认最终 `summary` 和退出状态。完整的渐变历史与实际流尾裁剪需在场景层处理。

## 头部与外部元数据检查

输出为 JSON Lines，默认每个 major sync 一条记录。文件开头如有 16 字节 SMPTE 头，先输出原始十六进制，后续偏移从文件首字节计。成功读到文件尾时输出 `summary`，其中 `scope` 为 `headers`。结构或对照失败时报告首个出错 AU 的字节位置并返回 1，参数、文件访问或外部载荷错误返回 2。

| 选项 | 检查范围 |
| --- | --- |
| `--units` | 同时列出 minor sync。每条记录包含文件偏移、AU 字节数、FIFO 时间、输出起点、各子流去掉校验尾部的字节数，以及非填充扩展区的总字节数。 |
| `--require-fourth` | 每个 major sync 都须声明第四呈现。允许纯声道床。 |
| `--require-dynamic` | 每个 major sync 的第四呈现都须包含动态对象。缺第四呈现和缺动态对象分别报告。 |
| `--oamd program.bin` | 用 OOA 的 OAMD 解析器读取一份独立 v0 载荷（最多 1 MiB）。每个 major sync 逐列对照床实例与扬声器、ISF 格式与环内序号、动态对象序号。仅核对声明，外部载荷的来源需另验。 |
| `--anchor-au N --sample-offset S` | 与 `--oamd` 一起给出。48 kHz 下用第 N 个 AU 的起点加上非负的外层偏移 S（采样数）作为锚点。N 从 0 起算，包含 minor sync。要求唯一的默认对象元素。 |

每条 `external_oamd_update` 的 `begin_sample` 等于锚点加 OAMD 样本偏移和 `32 × block_offset_factor`。`end_sample` 为标称渐变终点，`target_au` 为事件起点所在的 AU，`active_columns` 使用从 0 起算的输出列号。事件起点须落在标称流范围内，渐变终点可以越过流尾。例如 AU 1 的首样本为 3040，外层偏移 7，OAMD 偏移 16，块偏移因子 1，事件起点为 3095，64 个采样的渐变结束于 3159。该检查使用显式提供的时间和载荷。

`presentation_masks` 按 2、6、8、16 声道呈现排列，位 0 代表子流 0，零代表缺席。`fourth_slots` 展开第四呈现的输出顺序。例如表 19 后的 14 路示例给出 `C LFE M1 M2 M3 M4 M5 M6 M7 U1 U2 U3 Obj1 Obj2`，其中动态对象只有两路。

[原生解析器](../../src/truehd_probe.cpp)以已知 AU 边界开始，按需接收字节，最多暂存一个 8190 字节 AU。首个 AU 须含 major sync，文件检查器 `ooa_truehd_probe` 另按 §5 检查后续间距。解码与渲染工具接受连续裸流，校验重启时钟和源列身份。采样率在整条流内固定，44.1/48、88.2/96、176.4/192 kHz 每 AU 分别推进 40、80、160 个采样。`output_sample` 从首个重启头的 16 位时间开始累计，后续各子流重启时间按模 65536 验证。呈现配置仅在完整 AU 验证通过后更新。

覆盖范围包括 major sync CRC、目录校验半字节、重启同步字与 CRC、带保护的子流奇偶校验与 CRC、非填充 EXTRA_DATA 长度与奇偶校验。检查器保留扩展区与压缩块的原始字节。`nominal_samples` 包括流尾填充，实际导出以解码器处理终止字段后的帧数为准。

## 可重复验证

[独立编码器对照](../../tests/truehd_harlettizer.py)使用 [harlettizer 的固定版本](https://github.com/harletty/harlettizer/tree/b623e525b3c46d26386f00531bae0a17b3a6e842)在独立测试进程中编码自写 PCM。测试读取已有的本地源码，使用 Rust 2024 工具链，OOA 与 SDK 均不链接该编码器。测试包含阶跃、分列正弦、错位冲激和确定性噪声，交叉 9、12、14、16 列与三种外层偏移。48 条码流各 8,017 帧，共核对 4,906,404 个源整数和 2,308,896 个 5.1 输出样本。可选 `--remux` 用 FFmpeg 分别封装 MKV 与 MP4，经独立工具检查源整数，再对照主 CLI 的 WAVE 负载。该组验证独立编码器的压缩码流互操作。发行曲另见下文。

```sh
python3 -B tests/truehd_harlettizer.py build /path/to/harlettizer --remux
python3 -B tests/truehd_dither.py build/ooa_truehd_decode --ffmpeg
```

[噪声向量](../../tests/truehd_dither.py)按独立的多项式长除法核对种子推进。增加 `--reference PATH --measure` 可用外部解码器重测全部 256 个量级表项。参考程序接收裸流路径和呈现编号，在标准输出写入交织 s24le。用单行静音矩阵、量级 7 和种子 `i × 128`，首帧目标列给出第 i 项。0x31EB 在同一 AU 内改变行数、噪声量级或系数时，OOA 按块应用，FFmpeg 9.1 将末块配置用于整个 AU。行数变化的向量已与 truehd 0.9.0 核对。此组合仍需外部参考确认。

[容器测试](../../tests/truehd_containers.py)和[分片测试](../../tests/truehd_fragmented.py)覆盖轨道选择、时基量化、跨块裁剪、短编辑、开头空编辑、断片与损坏尾部。[主 CLI 测试](../../tests/truehd_cli.py)经 C 函数表导出 WAVE 和 JSONL，校验双耳时钟和失败时原文件的保留。

[对象渲染](../../tests/truehd_render.py)逐个激励八种布局的扬声器，核对重排、跨载荷 divergence、渐变中断、流尾和截取范围。[时钟测试](../../tests/truehd_render_clock.py)的 5,184 个 AU 跨过四次回绕和 168 处 major sync，按独立公式核对 207,360 帧 5.1 PCM。[工作线程测试](../../tests/truehd_renderer_tests.cpp)从不完整 AU、待激活和渐变中点恢复，并在重置或销毁原实例后核对时间和全部输出样本。

[ISF 测试](../../tests/truehd_render_isf.py)按独立列序读取固定系数，验证三种环格式与七个标准目标、显式 9.1.6 近似、16 路床、双低频和混合节目。可选 `--ffmpeg` 对照使用 FFmpeg 编码部分信号块，自写第四呈现和 OAMD，按编码前整数与目标角色验证 7.1.4 和 9.1.6 的输出。这些向量检验 OOA 公开的增益与时序规则，商业编码器的活动 ISF 样本与逐扬声器渲染对照仍需配对素材。

[双耳测试](../../tests/truehd_render_binaural.py)对 7.1.4 的 12 路分别激励，再同时送入带符号信号。三组滤波器逐样本对照场景 C 接口的一次性声道床输入，并核对左右侧冲激的能量分布、短于处理块的音频与跨重启截取。两条路径共用 liboar，对照范围为路由、分块和时间对齐。

[第四呈现向量](../../tests/truehd_fourth.py)覆盖 3、12、14、16 列，验证四种子流组合、非自逆重排、两块插值、显式增量变化、旁路位、列 15 的负样本校验、内嵌 OAMD 和错误隔离。可选 `--ffmpeg` 在临时目录生成 9 路和 10 路组合码流。两组各 1,920 帧，共 36,480 个声道样本。10 路向量的第三子流在 7.1 矩阵处理前后具有不同数值，可检出将低阶混音当作第四呈现输入的错误。

`--sweep` 以有理数计算插值预期值，覆盖 110 组系数与增量、32 组移位与旁路、12 组列置换，共 50,160 个声道样本。`--reference PATH` 可再调用外部对照工具。该工具读取唯一的裸流路径参数，显式解码索引 3，在标准输出写入按槽位交织的 s24le。实测对照使用下文固定的 truehd 0.9.0，要求返回数组中存在第四项。对照程序独立构建，仅用于测试。这些组合向量的覆盖范围与发行曲分开记录。

[预测与生命周期](../../tests/truehd_decoder_tests.cpp)使用自写的单声道递增序列检查跨块预测、分块、选择性参数、重启、校验和尾部裁剪。[残差向量](../../tests/truehd_residual_tests.cpp)覆盖三套前缀码的全部 49 个有效符号。[矩阵向量](../../tests/truehd_matrix.py)以两条自写 5.1 码流验证跨子流依赖、分数系数、旁路位与非自逆声道置换。常规测试均可离线运行。

[八路测试](../../tests/truehd_eight.py)覆盖四种子流掩码、两块结构、跨列矩阵、非自逆置换、噪声依赖、检查字节、重启和等宽布局变化。手写四子流样本的第四段仅用于验证边界和显式选择。顶前与顶侧身份按格式标志及 C++ 角色核对。

独立移位对照在 `0x31EA`、`0x31EB`、`0x31EC` 上覆盖全部 16 个移位值。负向移位用整数向下取整公式与 truehd 0.9.0 核对。FFmpeg 9.1 对这些负值报告尚未实现，相关 PCM 只用于记录差异。

可选八路对照使用 FFmpeg 9.1 分别编码 5.1 和立体声，再把立体声压缩块移到第 6、7 列，沿用原有 FIR 参数和残差，重写第三子流的重启头、矩阵寻址和校验字段。噪声、定频、扫频三组各 1,920 帧。OOA 和 FFmpeg 分别读取组合后的 7.1 码流，46,080 个声道样本与原始信号一致。显式选择 0 和 1 另外核对前两路和前六路。商业编码器的兼容呈现另见下文合成场景。

可选[逐样本对照](../../tests/truehd_pcm.py)先用 FFmpeg 编码和回读，确认编码往返保留原始信号，再让 OOA 解码相同文件并逐字节比较。使用 FFmpeg 9.1 在六档采样率与三种布局下各测 6 条流，覆盖静音、满幅脉冲、分声道正弦、相关 16 位信号、末 AU 仅 1 帧有效、长流时钟回绕。另从每条长流的第 61,440 帧重新起读。108 条完整流加 18 条重启片段共 4,767,642 个声道样本（包含重复检查的尾段），全部一致。此结果仅适用于上述向量和兼容呈现。

[增量测试](../../tests/truehd_stream_tests.cpp)覆盖任意字节拆分、截断、EOF 与重置。[文件测试](../../tests/truehd_probe.py)用整数多项式长除法生成带校验的自写头部，覆盖四种子流组合、纯床、动态对象、混合场景、三种 ISF、槽位冲突、配置切换与时钟回绕。合成向量中的音频块仅用于定界。

另测 1,280 帧的立体声整数斜坡（从 n = 0 起，左路 n，右路 n − 2）时，FFmpeg 9.1 编码往返在第 2 帧左路即发生偏差。OOA 与 FFmpeg 解码同一文件的输出逐字节相同。该向量单列为编码往返差异，未计入上面的无损样本数。

可选对照命令在临时目录生成多音信号，调用本机 `ffmpeg` 编码并用 `ffprobe` 读取包表。两者只用于测试。FFmpeg 9.1 在六档采样率下生成的九份立体声或 5.1 文件共 4,539 个 AU，逐包字节偏移、长度、起始采样和总标称时长一致。这组文件仅覆盖兼容呈现。

```sh
python3 -B tests/truehd_probe.py build/ooa_truehd_probe --ffmpeg
python3 -B tests/truehd_pcm.py build/ooa_truehd_decode --channels 1 2 6
python3 -B tests/truehd_eight.py build/ooa_truehd_decode --ffmpeg
python3 -B tests/truehd_fourth.py build/ooa_truehd_decode build/ooa_truehd_probe --ffmpeg --sweep
python3 -B tests/truehd_render.py build/ooa_truehd_render --ffmpeg
```

## 载体和呈现

[Dolby TrueHD 高层码流说明](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf)（2018-02-07，§§2–5）定义 FBA 的访问单元（AU）、子流目录、呈现组合及输出顺序。[Dolby Atmos Renderer 指南](https://professional.dolby.com/siteassets/content-creation/dolby-atmos/dolby_atmos_renderer_guide.pdf#page=265)说明编码前的空间聚类。TrueHD 的无损范围是送入编码器的空间编码信号，制作工程中的对象可能已经合并。2、6、8 声道兼容呈现可单独播放，重构第四呈现后只消费该呈现的输出。

| 边界 | 识别与验证 |
| --- | --- |
| 裸流 | AU 长度为 12 位字数乘 2 字节。major sync 的 `format_sync` 位于 AU 偏移 4，FBA 为 `0xF8726FBA`，FBB 为另一种 MLP 语法。按 AU 边界、目录、校验和重启头确认同步。§5 的文件还允许开头有 16 字节 SMPTE 时间戳。 |
| Matroska | [`A_TRUEHD`](https://www.matroska.org/technical/codec_specs.html#a_truehd) 的每个 Matroska frame 对应一个 AU，初始化数据为空。分离 lacing 后恢复 frame 边界，保留 Block 时间与裁剪范围。 |
| ISO BMFF | [Dolby 封装说明 §§2.4–2.8](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolby-truehd-mlp-bitstreams-within-the-iso-base-media-file-format.pdf#page=8)规定 `mlpa`、`dmlp`，每个 track sample 一个 AU。忽略入口中的固定声道数和样本位数，按 32 位整数解释采样率。以 major sync 验证 `stss` 候选与分片首样本。 |

FBA 的 `substream_info` 最高位标记 16 声道呈现存在，实际路数为 `16ch_channel_count + 1`。按 §§4.2、4.4 表 13–19，用 `extended_substream_info` 选择参与重构的子流，同时核对表 16 对较低呈现的约束。第四呈现可能只含扬声器信号。单独取第 4 条子流、识别 Atmos 标记或观察到 16 列缓冲都无法确定对象内容。

## 外部对照与候选后端

以下接口评估独立于原生检查器。首组对照使用 [truehdd 0.8.0，提交 e004cb7](https://github.com/truehdd/truehdd/tree/e004cb7965c6d8ac79a3a59484650f8f789291d9) 中的 [Rust 库 truehd 0.9.0](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/Cargo.toml#L1-L30)。[工作区锁文件](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/Cargo.lock#L596-L604)选用 [oamd 0.1.3](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/Cargo.toml)。两库均为 Apache-2.0，保留各自 LICENSE、[truehd NOTICE](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/NOTICE) 和 [oamd NOTICE](https://github.com/truehdd/oamd/blob/91cd1d47db430c189ac9fa8575147ca7a7ef5406/NOTICE)。作者将其定位为[研究实现](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L4-L7)，[功能表](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/README.md#L71-L97)列出 DRC 只解析，seek、元数据插值及对象渲染由消费者负责。

| 候选 | 接口和取舍 |
| --- | --- |
| [FFmpeg n9.0.2](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/mlpdec.c#L408-L419) | 标记 `AV_PROFILE_TRUEHD_ATMOS` 后把解码子流上限设为索引 2。可另构建为基础 PCM 对照。[OOA 当前配方](../../tools/build_ffmpeg_backend.py)没有启用 TrueHD 解码。[许可](https://ffmpeg.org/legal.html)随构建选项核对，该文件为 LGPL-2.1-or-later。 |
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

48 kHz 的标称 AU 为 40 个采样。按 Dolby §§2.7、4.6、4.7，`input_timing` 用于 FIFO，restart 的 `output_timing` 是输出首样本编号模 65536。连续区间展开回绕，以输出位置推进 minor AU，按实际有效长度处理流尾。单独保留容器 PTS、裁剪与配置边界。上游的[累计样本计数](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/stream.rs#L488-L505)跳过重复 AU，亦未计入 [`gap_before`](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/truehd/src/process/decode.rs#L193-L216)。拼接处需利用外部时间依据另行判定。

48 kHz 更新时刻的候选公式为 `AU 输出首样本 + Evo.smploffst + OAMD.sample_offset + 32 × block_offset_factor`。其中后两项依据 [TS 103 420 V1.2.1 §5.3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=24)，TrueHD 的外层锚点取自 [truehdd 的 DAMF 导出实现](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L413-L441)。其[单块示例](https://github.com/truehdd/truehdd/blob/e004cb7965c6d8ac79a3a59484650f8f789291d9/src/damf.rs#L1056-L1071)把 3040、7、16、1 映射到 3095，事件落在下一 AU。自写载荷已覆盖非零外层偏移、多更新和跨 AU 的标称渐变终点。缺省偏移与实际轨迹仍需配对参考。按 40 样本递进 AU，按事件时间推进 OAMD。

[稀疏索引](../../include/ooa/truehd_seek.hpp)在 AU 边界保存下一个未消费字节和完整工作线程副本。副本包含预测历史、列重排、矩阵插值、展开后的输出时钟、渐变和待生效事件。恢复后从该字节重放到目标采样。无新元数据的 major sync 本身不足以重建渐变。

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
