# Python 封装

`python/ooa` 通过版本化 C 函数表提供离线解码、场景检查与渲染，依赖 Python 3.9+ 标准库的 `ctypes`。SDK 将包安装在 `share/OpenObjectAudio/python/ooa`。CMake 变量 `OpenObjectAudio_PYTHON_DIR` 指向可加入 `sys.path` 的父目录。可用功能随 libooa 构建配置而定，涵盖 AC-3/E-AC-3 基础解码、E-AC-3 JOC 场景解码、AC-4 ASF 声道、直接对象与 A-JOC 解码、MPEG-H LC 和 Baseline 声床与对象、LC 一至三阶环境声场解码、DTS 声道、实验性 DTS-HD 对象场景、DTS-UHD 声道床、点对象、Ambisonics 声场与实验性 ACE 声道混音、ADM/BW64 文件和 S-ADM 帧读取、IAMF 解码以及通用场景、原生 OAMD 与 OAR 渲染。

```python
import sys
sys.path.insert(0, "/path/to/sdk/share/OpenObjectAudio/python")
import ooa

library = ooa.Library("/path/to/sdk/lib/libooa.so")   # 或 ooa.Library.from_prefix("/path/to/sdk")
library.require("decode")                              # 缺少解码后端时抛出 ooa.CapabilityError

with library.decoder(programme=1) as decoder:
    for event in decoder.decode(ooa.read_chunks("input.ec3")):
        if isinstance(event, ooa.StreamConfig):
            print(event.config_id, event.sample_rate, [s.name for s in event.speakers])
        else:                                          # ooa.Frame
            print(event.start_sample, event.sample_count, event.planes[0][:4])
```

示例程序 [`examples/python_decode.py`](../examples/python_decode.py) 把裸 AC-3/E-AC-3 文件的所选节目解码为 float32 WAVE：

```sh
PYTHONPATH=/path/to/sdk/share/OpenObjectAudio/python \
  python3 examples/python_decode.py --library /path/to/sdk/lib/libooa.so --programme 1 input.ec3 out.wav
```

## 本地文件

`library.capability_report()["joc_phase_rates"]` 列出[JOC 配置 3、4 的输入采样率](HOST_API.md#joc-环绕相位)，单位为 Hz。含 JOC 的 1.116 核心返回 `[32000, 44100, 48000]`，旧核心返回 `[48000]`。缺少重构后端时返回空列表。

使用 [`Library.probe`、`Library.open` 与 `Library.render_file`](FILE_IO.md) 读取 E-AC-3/JOC 与 TrueHD 文件。TrueHD 支持 `index_path` 及 `audio.stats`。首次访问文件功能或 `library.io_abi` 时，封装从核心库所在目录加载 `libooa_io`，缺少该组件时抛出 `FileNotFoundError`。

文件 ABI 1.4 起，`open()` 和 `render_file()` 可为 TrueHD 第四呈现指定 `native_rates`、`evolution_clock` 和 `assume_au_offset`，含义见 [TrueHD 解码与渲染](#truehd-解码与渲染)。默认沿用 48 kHz。96 kHz 扬声器输出还需核心 ABI 1.111 的 `truehd_speaker_rates` 包含 `96000`。文件中的采样位置和导出帧数按实际输出采样率计算。

```python
if library.io_abi >= (1, 4) and 96000 in library.capability_report()["truehd_speaker_rates"]:
    with library.open("scene.thd", layout="5.1", native_rates=True) as audio:
        print(audio.sample_rate, audio.frame_count)
    library.render_file("scene.thd", "scene.wav", layout="5.1", native_rates=True)
```

TrueHD MKV/MKA 的 `open` 与 `render_file` 可传 `segment=0` 读取首段或 `segment="all"` 连接所有独立节目（[文件 ABI 1.6](FILE_IO.md#matroska-中的独立节目)）。默认要求编码时钟连续。`programme=3` 指第四呈现，段号单独选择。

已知外层时基时，可在上述两个调用中同时指定 `evolution_clock="pcm"` 或 `"metadata-48k"`。文件 ABI 1.5 配合核心 ABI 1.114 时，两个入口均可用 `layout="binaural", native_rates=True` 读取 96 kHz 第四呈现。范围和位置按 48 kHz 输出帧计。若编码器省略零外层偏移，可为扬声器或双耳另选 `assume_au_offset=True`。其他格式保留这三个选项的默认值。使用旧文件库时，原有调用按对应 ABI 传递配置，启用新选项会抛出 `ooa.Error`（`abi_mismatch`）。

### 文件混音与分支播放

文件 ABI 1.2 增加三个同步入口。请在工作线程调用，调用期间保持源文件内容稳定。加载 1.0 或 1.1 时，原有文件功能按对应版本提供，新方法抛出 `ooa.Error`（`abi_mismatch`）。1.2 构建缺少相应后端时抛出 `ooa.Error`（`unsupported`）。

```python
mix = library.ac4_mix("commentary.ac4", presentation_id=7, associated_gain_db=-6,
                      mode="main", switches=[(120, "combined"), (480, "associated")])
print(mix.sample_rate, mix.frames, mix.roles)
first_channel = mix.pcm[::mix.channels]

def consume(block):
    print(block.start_sample, block.frames, block.pcm[:block.channels])

library.dts_mix("main.dts", external_path="extra.dtshd", external_presentation=1,
                drc_percent=75, on_block=consume)
library.dts_branch("collection.dtshd", layout="5.1", profile="native_core_v1",
                   branches=[("start", 1), (3, "end")], on_block=consume)
```

三个方法默认返回整段 `ooa.io.FilePcm`。长文件可传入 `on_block`，逐块接收同类型的 Python 自有副本，方法成功后返回 `None`。回调返回 `None` 或 `True` 继续，返回 `False` 取消并抛出 `ooa.Error`（`status_name == "cancelled"`）。回调抛出的异常在 C 调用结束后原样传回。取消或解码失败时，先前交付的块仍然有效。

`start_sample` 从裁剪、编辑或拼接后的输出零点计，`frames` 为每声道采样帧数，`sample_rate` 的单位为 Hz。`pcm` 是长度为 `frames * channels` 的交错 `array('f')`，`roles` 按交错顺序给出 C 接口的扬声器角色编号。双耳输出按左、右耳排列，角色为 `OOA_FRONT_LEFT`、`OOA_FRONT_RIGHT`。

#### AC-4 主节目与解说

`ac4_mix(path, *, stream=None, presentation_index=None, presentation_id=None, mode="combined", associated_gain_db=0.0, switches=(), preroll=0, movie_time=False, on_block=None)`

裸流省略 `stream`，MP4 指定轨道索引。选择呈现时可按序号或 ID 二选一。[混合模式](formats/ac4.md#主节目与解说混合)可取 `"main"`、`"associated"` 或 `"combined"`。`switches` 中的 `(au, mode)` 按传输 AU 序号严格递增，序号从零开始，切换从指定 AU 起生效。附属增益上限为 0 dB，`float("-inf")` 将附属音频静音。分片时按传输 AU 的起点切换，`preroll` 按组装后的完整编码帧计。`movie_time=True` 要求 MP4 轨道、零预卷和前向无重叠编辑。

#### DTS ExSS 混音

`dts_mix(path, *, stream=None, presentation=0, external_path=None, external_presentation=0, drc_percent=100, preroll=0, on_block=None)`

主输入为裸流或 `.dtshd` 时省略 `stream`，容器输入指定流号并读取完整编码序列。`external_path` 可[附加一路独立节目](formats/dts.md#附加独立节目)，接受裸流或 `.dtshd`。两路各选 0–7 的节目，均需满足多资产混音条件。`drc_percent` 为 0–100 的整数，对两路生效。预卷按主节目 AU 计，输出采样率、声道及长度取自主节目。

#### DTS-HD 分支播放

`dts_branch(path, *, branches, layout, presentation=0, profile="native_auto_v1", adapt_bed=False, start_at_xll=False, on_block=None)`

`branches` 为一组左闭右开区间，端点为 [`BRANCHPT` 表项](formats/dts.md#分支播放)序号或节目边界 `"start"`、`"end"`。区间可重复，按给定顺序拼接。`presentation` 为 0–7 的节目序号，`profile` 使用 `dts_reader` 的原生 Core、HD、XLL 或 Express 呈现名。`start_at_xll=True` 适用于自动选择、带 Core 的 XLL、HD 对象、固定高度及 ExSS 混音。`adapt_bed=True` 适用于扬声器布局，`layout="binaural"` 需要 48 kHz。

## TrueHD 解码与渲染

`Library.truehd_reader()` 接受裸 FBA 码流和[分段供给](#truehd-分段供给)。每个输出块的 `planes` 是 Python 持有的逐声道 float 数组，关闭或重置读取器后仍然有效。

| 参数 | 用法 |
| --- | --- |
| `presentation` | 兼容呈现用 `"two"`、`"six"`、`"eight"`。省略布局时默认 `"auto"`。四子流输入须明确选择呈现，原始第四呈现用 `"fourth"`。 |
| `native_rates` | 默认 `False`，双耳输入与滤波器同速，其他模式只接收 48 kHz。设为 `True` 时，兼容呈现接收 44.1、48、88.2、96、176.4、192 kHz。第四呈现的 96 kHz 输入按目标查询，源信号要求 ABI 1.110，扬声器要求 ABI 1.111，双耳要求 ABI 1.114。 |
| `evolution_clock` | 默认 `None`。扬声器或双耳输出启用 `native_rates=True` 或指定 96 kHz 外部响应后，可按已知来源选择 `"pcm"` 或 `"metadata-48k"` 解释外层偏移和覆盖时长。 |
| `layout` | 留空输出源信号。传入 `"5.1"`、`"7.1.4"` 等[原生布局](formats/truehd.md#第四呈现渲染)、自定义扬声器序列或 `"binaural"` 时默认选择第四呈现，需要对应的渲染后端。内置滤波器的双耳输出为 48 kHz 立体声。 |
| `native_profile` | 选择原生算法，例如 `"ooa-room-v1"`。省略时使用库默认值。`cold_start_first_target` 与 `assume_au_offset` 沿用 [C 读取器](HOST_API.md#truehd-的-c-接口)的约定。 |
| `binaural_filters`、`cloneable`、`clone_head_poses` | 双耳滤波器名称见 `library.binaural_filters()`。固定头位的快照用 `cloneable=True`。含头姿轨迹的快照用 `clone_head_poses=True`，已包含前者。 |
| `external_filters`、`binaural_sample_rate` | 指定一对外部滤波器和采样率，与具名滤波器互斥。原生 96 kHz 输出保持 `native_rates=False`。 |
| `epoch` | 初始时间线编号，默认 0。重置或进入下一个连续区间时递增。 |

```python
def read_fba(library, path, write_pcm, *, layout=None, native_rates=False):
    with open(path, "rb") as source, library.truehd_reader(
            presentation="fourth", layout=layout, native_rates=native_rates) as reader:
        for block in reader.decode(iter(lambda: source.read(65536), b"")):
            write_pcm(block.planes, block.sample_rate)
```

读取 96 kHz 第四呈现时，按输出方式检查 `report = library.capability_report()`。

- 源信号要求 `96000 in report["truehd_fourth_rates"]`，调用 `read_fba(library, path, write_pcm, native_rates=True)`。
- 扬声器输出要求 `96000 in report["truehd_speaker_rates"]`，调用 `read_fba(library, path, write_pcm, layout="7.1.4", native_rates=True)`。也可传入自定义扬声器序列。
- 双耳输入要求 `96000 in report["truehd_binaural_input_rates"]`，也可查询 `library.can_render_truehd_binaural_96k()`。调用 `read_fba(library, path, write_pcm, layout="binaural", native_rates=True)` 会连同起始延迟和滤波尾音一起写出。连续播放的延迟补偿见 [`play_feed`](#直接输出-pcm)。

源信号和扬声器输出均保持源采样率，每个 AU 在 48 kHz 下最多 40 帧，在 96 kHz 下最多 80 帧。请求库未提供的扩展采样率时，创建读取器会抛出 `ooa.CapabilityError`。双耳后端已启用且核心库早于 ABI 1.114 时，96 kHz 请求的 `feature` 为 `"truehd_binaural_96k"`，`recognized` 为 `False`。

96 kHz 扬声器渲染按 48 kHz 时基解释 OAMD 内部偏移、块偏移因子和渐变长度。设 AU 首个输出采样为 $U$，换算后的外层偏移为 $E$，内层偏移为 $s$，块偏移因子为 $b$，渐变长度为 $r$。更新在 $U + E + 2(s + 32b)$ 生效，渐变长度为 $D = 2r$ 个输出采样。从起点算起，第 $j$ 个采样的插值比例为 $(j+1)/(D+1)$，其中 $0 \le j \le D$。例如外层偏移为零、内层偏移 16、块因子 1、渐变长度 64 时，更新从 $U+96$ 开始，至 $U+224$ 到达目标。

96 kHz 默认要求 Evolution 外层偏移为零且省略覆盖时长。已知编码器采用的时基时，可用 `library.truehd_reader(layout="5.1", native_rates=True, evolution_clock="pcm")` 将外层偏移和覆盖时长直接按 PCM 采样数解释。指定 `"metadata-48k"` 会把这两个值乘以 2。比如外层偏移原码为 8，两种模式分别给出 $E=8$ 和 $E=16$。封装按所选组合查询能力。48 kHz 下两种时基相同。

对于已确认省略零外层偏移的编码器，可另行指定 `assume_au_offset=True`。显式覆盖区间的衔接和流尾检查见[第四呈现渲染](formats/truehd.md#显式覆盖区间)。

`decode(chunks)` 在输入迭代结束后排空。手动模式用 `push(data)` 取得已消费字节数与一个块或 `None`，按消费量继续提交余下字节。文件结束后反复调用 `finish()` 直到 `ooa.END`。`clone(epoch)` 复制当前解码历史和迭代器正在消费的块的余下输入，后续数据由宿主另行提供。`reset()` 清除旧时间线与错误。

兼容呈现的源信号和扬声器输出按 `roles` 辨识声道。读取第四呈现的源信号时，`slots` 标明声床、ISF 或动态对象身份，`oamd` 保存当前 AU 的元数据载荷，`sample_offset` 按码流原单位返回可选偏移。双耳输出顺序为左耳、右耳。`start_sample` 等于 `output_sample - delay_samples`，按 `block.sample_rate` 计帧，预卷时可为负值。`filter_tail=True` 表示没有源 AU 的滤波尾音。

### 源时钟与双耳输出

ABI 1.114 的 `TruehdBlock` 用 `source_sample_rate`、`source_frames` 和 `source_sample` 记录源 AU 的采样率、有效帧数和展开后的起始采样位置。三个字段在滤波尾音中均为 0，在旧库返回的块中均为 `None`。

启用 `native_rates=True` 后，双耳读取器将 96 kHz 的 7.1.4 声床低通并降至 48 kHz，再送入耳机滤波器。首块 `output_sample` 为首个 `source_sample // 2`，后续按实际交付的 `frames` 累加。例如，源起点为 65,520，三个 AU 分别有 80、80、17 帧，则输出起点依次为 32,760、32,800、32,840，帧数为 40、40、9。96 kHz 输入的 `delay_samples` 为 295，48 kHz 输入为 255，单位均为 48 kHz 输出帧。

原生 96 kHz 双耳输出可通过 `library.can_render_truehd_external_filters()` 查询。核心 ABI 1.134 起，`library.truehd_reader(layout="binaural", external_filters=(left, right), binaural_sample_rate=96000)` 保留 96 kHz 输入时钟，延迟 255 个输出帧。`left` 和 `right` 各为按 ACN 顺序展开的 16 条 SN3D 响应，每条长度相同，范围为 16–2048 个抽头。设为 48000 时，默认只接收 48 kHz，另选 `native_rates=True` 可接收 96 kHz 并降到 48 kHz。`open` 和 `render_file` 另需[文件 ABI 1.7](FILE_IO.md#truehd-外部双耳滤波器)。

[预排头姿](HOST_API.md#truehd-预排头部运动)使用 `reader.add_head_pose(sample, pose)`。在解码相应音频之前按时间顺序提交单位四元数 `(w, x, y, z)`。位置使用双耳输出时钟，即块的 `start_sample` 加块内偏移。从示例中的首个有效采样起算，10 毫秒后的位置在 48 kHz 下是 `32760 + 480`，在 96 kHz 下是 `65520 + 960`。调用 `reader.reset()` 会清空轨迹。`library.can_clone_truehd_head_poses()` 查询 ABI 1.106 起的轨迹快照能力。

## TrueHD 分段供给

`Library.truehd_feed(init, *, track_id=0, window=4, max_attempts=3, max_segment_bytes=16 << 20)` 在工作线程装入完整的 MP4 初始化段。宿主提供媒体段。下面按本地文件读取，`write_unit` 由调用方接收完整压缩 AU 与轨道时钟。

```python
def read_segments(library, init, media_paths, write_unit):
    with library.truehd_feed(init, window=1) as feed:
        for i, path in enumerate(media_paths):
            feed.schedule(i)
            ticket = feed.next_request().ticket
            with open(path, "rb") as stream:
                while chunk := stream.read(65536):
                    feed.deliver(ticket, chunk, final=False)
            feed.deliver(ticket, b"", final=True)
            while (unit := feed.next_unit()) is not None:
                write_unit(unit, feed.format.timescale)
        feed.finish()
        while (unit := feed.next_unit()) is not None:
            write_unit(unit, feed.format.timescale)
```

`unit.data` 是 Python 持有的字节串。每个 `stretch_start` 标记解码器的新起点。整段提交可直接调用 `deliver(ticket, data)`。返回值为 `"accepted"`、`"duplicate"` 或 `"stale"`。`next_unit()` 返回 `None` 时检查 `finished`，区分暂时无数据和已排空。已封口的列表仍需处理未完的请求。

并行下载时先按播放顺序 `schedule(segment, discontinuity=False)`，从 `next_request()` 取得 `segment`、`ticket` 和 `attempt`，按下载完成顺序串行交付。取不到请求时返回 `None`。`fail(ticket)` 消耗一次重试机会，`cancel(ticket)` 取消当前下载。`drop_from(segment)` 撤回后缀。`initialize(init, track_id=0)` 重置整个时间线。`ooa.Error.diagnostic` 提供 `segment`、`byte` 和 `attempts_left`。见[边界与生命周期](HOST_API.md#truehd-宿主分段供给)。

### 直接输出 PCM

连续播放可选 `play_feed`。它要求传入渲染布局，输出与文件游标相同的 `PcmBlock`，从零开始计帧。双耳模式会去掉起始延迟，并在每段连续时间线结束时补回尚未输出的正片样本。`block.delay_samples` 按输出帧计。48 kHz 输入的延迟为 255 帧，96 kHz 输入的延迟为 295 帧。音频短于延迟时，`play_feed` 会跳过排空块内剩余的启动填充。一个读取器固定使用 `play_feed` 或 `decode_feed`，切换前先 `reset()` 并从完整的主同步重新开始。

`decode_feed` 只读取当前可用的完整 AU。暂缺输入时保留解码历史，所有段结束后自动排空。声明时间线断点后，读取器先交付旧区间的滤波尾音，再从新 epoch 开始。每条独立时间线使用一个读取器。

```python
def play_segments(library, init, segments, write_pcm):
    with library.truehd_feed(init) as feed, library.truehd_reader(layout="7.1.4") as reader:
        for index, data in enumerate(segments):
            feed.schedule(index)
            feed.deliver(feed.next_request().ticket, data)
            for block in reader.play_feed(feed):
                write_pcm(block)
        feed.finish()
        for block in reader.play_feed(feed):
            write_pcm(block)
```

`play_feed` 输出块的 `start_sample` 与 `sample_count` 按输出采样率计帧。扬声器沿用源采样率，双耳固定为 48 kHz。`planes` 为逐声道数据。

需要保留源位置及完整滤波尾音时，改用 `decode_feed`。返回的 `TruehdBlock.origin` 记录 AU 首字节所在段和段内偏移、连续区间编号及 MP4 解码时钟。秒数为 `origin.decode_time / origin.timescale`。裸流和滤波尾音的 `origin` 为 `None`。分片时钟和解码器展开后的样本时钟可有不同起点。

## 加载与能力

`Library(path)` 只加载指定的共享库，以 ABI 1.1 为最低版本请求函数表。主版本、次版本、已写入长度或所需函数指针不满足要求时，抛出 `ooa.Error`（`abi_mismatch`）。`library.abi` 为库实际实现的 ABI（主、次版本），`library.version` 为库版本。

`library.capabilities()` 按 C 接口的顺序返回能力名与布尔值。早于下表所列版本的库对相应项返回 `False`。`library.require(name)` 在缺少能力时抛出 `ooa.CapabilityError`，其 `feature` 字段给出能力名，`recognized` 表示所加载的库能否识别该查询。

`library.feature_support(name)` 对已启用、已关闭、运行库无法识别的能力分别返回 `True`、`False`、`None`。名称需取自 `ooa.FEATURES`，拼写错误会引发 `ValueError`。`library.capability_report()["unrecognized_features"]` 列出运行库无法识别的全部能力名。详见[构建能力查询](HOST_API.md#构建能力查询)。

| ABI | 能力 |
| --- | --- |
| 1.1 | `decode`、`joc`、`scene_render`、`oamd_render`、`isf`、`realtime` |
| 1.3 | `iamf_decode`、`oar_render` |
| 1.4 | `adm_read` |
| 1.5 | `scene_binaural` |
| 1.6 | `oamd_binaural`、`oamd_prepare` |
| 1.7 | `truehd_decode`、`truehd_render`、`truehd_isf`、`truehd_binaural` |
| 1.8 | `dts_decode`、`dts_fixed_heights`、`dts_uhd_objects` |
| 1.61 | `ac4_asf` |
| 1.62 | `ac4_asf_multichannel` |
| 1.63 | `mpegh_fd`、`ac4_asf_seven_channels` |
| 1.64 | `mpegh_fd_dependent`、`ac4_direct_objects`、`ac4_oamd` |
| 1.65 | `mpegh_fd_short`、`ac4_ajoc_core`、`ac4_ajoc_objects` |
| 1.66 | `ac4_ajoc_wet`、`mpegh_fd_kbd`、`mpegh_fd_tns` |
| 1.68 | `ac4_ajoc_rates` |
| 1.69 | `mpegh_fd_separate` |
| 1.70 | `mpegh_fd_bed` |
| 1.71 | `mpegh_fd_objects` |
| 1.72 | `ac4_ajoc_adaptive` |
| 1.73 | `ac4_ajoc_adaptive_core` |
| 1.74 | `mpegh_fd_spread` |
| 1.75 | `ac4_direct_qmf` |
| 1.76 | `mpegh_fd_hoa`、`mpegh_fd_element_lengths` |
| 1.77 | `mpegh_fd_mae` |
| 1.78 | `mpegh_fd_mae_position`、`mpegh_fd_mae_downmix` |
| 1.79 | `ac4_oamd_precision` |
| 1.80 | `ac4_oamd_zones` |
| 1.82 | `mpegh_fd_hoa_higher`、`ac4_oamd_divergence` |
| 1.83 | `mpegh_fd_prediction`、`ac4_ajoc_group_timing`、`mpegh_fd_hoa_directions` |
| 1.84 | `ac4_hfr` |
| 1.85 | `ac4_presentation` |
| 1.86 | `ac4_playback`、`mpegh_fd_hoa_variable` |
| 1.87 | `mpegh_fd_hoa_vectors` |
| 1.88 | `ac4_grouped_channels` |
| 1.89 | `ac4_embedded`、`mpegh_fd_hoa_huffman` |
| 1.90 | `ac4_oamd_width`、`mpegh_fd_hoa_codebook` |
| 1.91 | `ac4_oamd_anchors`、`mpegh_fd_hoa_spatial_prediction` |
| 1.99 | `dts_uhd_sync` |
| 1.102 | `ac4_direct_lfe` |
| 1.103 | `ac4_direct_substreams` |
| 1.104 | [`truehd_segments`](#truehd-分段供给) |
| 1.105 | `mpegh_fd_fdp` |
| 1.108 | `mpegh_fd_bed_downmix` |
| 1.109 | [`ac4_ajoc_slots`、`ac4_direct_slots`](#ac-4-信号槽位) |
| 1.112 | [`ac4_distributed_beds`](formats/ac4-oamd.md#分布床) |

`library.capability_report()` 按目标列出[第四呈现](#truehd-解码与渲染)可接收的采样率，单位为 Hz。缺少对应后端时为 `[]`，仅提供基础能力时为 `[48000]`，扩展查询成功且可用时为 `[48000, 96000]`。

| 字段 | 输出 | 独立扩展查询 |
| --- | --- | --- |
| `truehd_fourth_rates` | 源信号 | ABI 1.110 起，`truehd_decode` 配合 `OOA_TRUEHD_FOURTH_96K` |
| `truehd_speaker_rates` | 扬声器 | ABI 1.111 起，`truehd_render` 配合 `OOA_TRUEHD_RENDER_96K` |
| `truehd_binaural_input_rates` | 48 kHz 双耳 | ABI 1.114 起，`truehd_binaural` 配合 `OOA_TRUEHD_BINAURAL_96K` |

`truehd_render_profile` 与 `truehd_render_profiles` 单独报告 TrueHD 算法。本地文件的跳转与索引见[文件游标](FILE_IO.md)。解码与渲染可使用 [C 接口](HOST_API.md#truehd-的-c-接口)或文件 CLI。

`library.capability_report()` 另给出 ABI、缺省原生渲染算法和逐个查询所得的原生算法名称与 ID，字段与 `ooa capabilities` 对应。`oamd_prepare` 仅表示 C 接口可分步准备和执行 OAMD 扬声器渲染。Python 的 `Renderer.process()` 在调用线程完成整帧渲染和 PCM 复制，适合离线处理。全局 `realtime` 仍为 `False`。

`library.can_clone(feature)` 查询快照能力，参数可取 `"dts_decode"`、`"dts_uhd_objects"`、`"scene_render"` 或 `"scene_binaural"`。封装核对 ABI 1.10 引入的克隆入口和 `OOA_SCENE_CLONEABLE` 能力标志。缺少入口或能力时返回 `False`。直接请求克隆时，缺少入口会抛出 `ooa.Error`（`abi_mismatch`），读取器缺少快照能力时为 `unsupported`。

### 渲染预检

ABI 1.135 起，`library.capability_report()["frame_render_query"]` 报告帧级查询入口。对[保留的帧](#数据与所有权)调用 `query_frame_render` 可以在创建播放实例前比较目标布局。

```python
for layout in ("5.1", "7.1.4", "9.1.6"):
    result = library.query_frame_render(frame, layout, profile="oamd",
                                        native_profile="ooa-isf-overlap-v1")
    print(layout, result.support, result.status_name, result.channel_count)
```

`profile="scene"` 和 `"oamd"` 的选项与 `library.renderer` 一致，采样率和 epoch 默认取自帧。`profile="oar"` 接受 IAMF 原生帧及 `OarRenderer` 的目标选项。`mode="process"` 执行一帧并丢弃输出，`mode="prepare"` 只准备原生 OAMD 扬声器计划。

结果为 `yes`、`no` 或 `unknown`。成功时读取 `channel_count`、`delay_samples` 和可用的 `native_profile`，拒绝时查看 `stage`、`detail`、`element_index` 和 `slot_index`。查询用独立渲染器，适合在工作线程运行。见[单帧渲染能力](HOST_API.md#单帧渲染能力)。

## 会话与状态

`library.decoder(programme=0, input_mode="byte_stream", epoch=1)` 以基础音频意图创建会话，`programme` 为原生独立节目 ID `0…7`；`8…2³²−1` 由库在创建时返回 `unsupported`。传给 C 接口的整数先按其 C 类型检查：`programme` 为 `uint32`，`epoch` 与 `source_byte_offset` 为 `uint64`；非整数（包括 `bool`）抛出 `TypeError`，超出范围抛出 `ValueError`，不会被截断。

`decode(chunks)` 驱动完整流程：任意分块输入、部分接受后的重投、`need_output` 背压时先取输出、配置变化时确认、输入结束后的 finish 与排空。它依次产出已确认的 `StreamConfig` 和属于该配置的 `Frame`，直到库返回 END。首个配置使用创建时（或 reset 时）的 epoch，之后的每个配置边界使用下一个 epoch，与 CLI 相同；`2⁶⁴−1` 的下一个 epoch 为 `0`，与 C 接口的 64 位 epoch 一致。

需要自行控制时可直接使用对应 C 调用的方法：

| 方法 | 行为 |
| --- | --- |
| `push(data)` | 返回实际接受的字节数。少于输入长度表示背压，先 `receive()` 至返回 `None`，再重投剩余部分 |
| `receive()` | 返回 `Frame`、待确认的 `StreamConfig`、`None`（需要输入）或 `ooa.END`；END 之后再次调用仍返回 END |
| `accept_config(config, epoch=None)` | 确认配置并返回带实际 epoch 的配置对象 |
| `finish()` | 标记输入结束，之后继续 `receive()` 直至 END |
| `reset(epoch)` | 清空解码历史，保留节目选择，进入新 epoch |
| `close()` | 销毁会话，可重复调用；关闭后其他方法抛出 `ooa.ClosedError` |

会话支持 `with` 语句，退出时（包括异常）关闭。库调用失败时抛出 `ooa.Error`：`operation` 为 C 函数名，`status` / `status_name` 为状态码，`diagnostic` 为会话诊断（阶段、细节码、字节/位/AU/样本位置、消息与后端字段）。所选节目缺席时，诊断阶段为 `base`，状态为 `unsupported`。

## 数据与所有权

`StreamConfig` 包含 config ID、确认的 epoch、采样率、原生节目 ID 与 `presentation_id`、扬声器身份（`Speaker` 的 role、名称、custom ID 与已知时的极坐标）、信号数、所在 AU 与字节位置、起始样本、延迟与尾长。

`Frame` 的 `planes` 是每个信号一个 `array('f')`，顺序与配置中的扬声器顺序一致；`signal_ids`、`start_sample`（源样本时钟）、`epoch`、`codec_valid`（帧内有效区间，未知端为 `None`）、`access_unit`、`source_byte_offset` 与 `filter_tail` 一并给出。库交付的帧在复制后立即释放，因此 Python 侧数据完全自有：关闭会话或丢弃库对象后仍然有效。会话只保留当前配置用于标注后续帧；确认新配置或 reset 后，旧配置只由已交付的帧继续持有，长时间反复 reset 不会累积。

## AC-4 ASF 解码

`library.ac4_reader(input_mode="byte_stream", epoch=0, multichannel=False, seven_channels=False, grouped_channels=False, direct_objects=False, bind_oamd=False, ajoc=None, qin_order=False, bind_slots=False, allow_distributed_beds=False, direct_qmf=False, direct_lfe=False, direct_dual_lfe=False, wide_objects=False, bind_zones=False, bind_divergence=False, bind_width=False, bind_anchors=False, hfr=False, trim_layout=None, trim_screen=None, presentation_index=None, presentation_id=None)` 创建 `ooa.ac4.Ac4Reader`，在宿主工作线程上解码所选呈现的 [SIMPLE/ASF 声道](formats/ac4.md#simpleasf-解码)、直接编码信号或 A-JOC 信号。所有参数均按关键字传入。用 `library.capabilities()` 查询解码能力，`library.capability_report()` 另含逐项扩展。

| 选项 | 最低 ABI | 能力键 | 接收的信号 |
| --- | --- | --- | --- |
| 默认 | 1.61 | `ac4_asf` | 单声道、立体声 |
| `multichannel=True` | 1.62 | `ac4_asf_multichannel` | 默认布局及 5.0、5.1 |
| `seven_channels=True` | 1.63 | `ac4_asf_seven_channels` | 上述布局及 7.0、7.1 |
| `grouped_channels=True` | 1.88 | `ac4_grouped_channels` | [Part 2 单组声道](formats/ac4.md#part-2-声道组)，可与以上声道宽度、`hfr=True`、呈现选择器合用 |
| 沿用声道组或对象选项 | 1.89 | `ac4_embedded` | 接收码流版本 1 的[内嵌呈现](formats/ac4.md#内嵌呈现)，声道输入仍需 `grouped_channels=True` |
| `direct_objects=True` | 1.64 | `ac4_direct_objects` | 同组[直接动态对象](formats/ac4.md#多子流直接对象)，每条子流 1、2、3 或 5 路。1.103 起 `ac4_direct_substreams` 表示一组可含多条子流 |
| `direct_objects=True, direct_lfe=True` | 1.102 | `ac4_direct_lfe` | 组内一条子流的[独立 LFE](formats/ac4.md#直接对象的独立-lfe)，可叠加 `bind_oamd=True`、`direct_qmf=True` |
| `direct_dual_lfe=True` | 1.115 | `ac4_direct_dual_lfe` | 追加到直接对象、`direct_lfe=True`、`bind_oamd=True` 和 `bind_slots=True`。读取同床两路低频 |
| `direct_objects=True, direct_qmf=True` | 1.75 | `ac4_direct_qmf` | [QMF 输出](formats/ac4.md#直接对象的-qmf-时钟)，可叠加 `bind_oamd=True` |
| `direct_objects=True, bind_oamd=True` | 1.64 | `ac4_oamd` | 上述对象信号及独立 OAMD 子流的更新 |
| `trim_layout="5.1.4"` 等具名布局 | 1.125 | `ac4_oamd_layout_trim` | 用 `library.can_decode_ac4_oamd_layout_trim()` 查询。直接对象绑定及 A-JOC 对象的增益含[所选布局的默认或自定义 trim](formats/ac4-oamd.md#按扬声器布局选择-trim) |
| `trim_layout="5.1.4", bind_anchors=True, trim_screen=screen` | 1.129 | `ac4_oamd_screen_trim` | `screen` 为 `ooa.ac4_scene.Ac4Screen`。[按播放屏幕计算衰减](formats/ac4-oamd.md#按播放屏幕计算-trim)。渲染默认沿用该屏幕，显式传入时两者须一致 |
| `trim_layout="5.1.4", bind_zones=True` | 1.127 | `ac4_oamd_snap_trim` | 用 `library.can_decode_ac4_oamd_snap_trim()` 查询。在所选布局中，吸附点使用[目标扬声器位置计算 trim](formats/ac4-oamd.md#按吸附目标计算-trim) |
| `library.can_decode_ac4_oamd_balance()` | 1.130 | `ac4_oamd_balance` | 绑定动态点时按 [OOA room v1](formats/ac4-oamd.md#分层前后平衡) 处理分层前后平衡 |
| `library.feature_support("ac4_ajoc_substreams")` | 1.131 | `ac4_ajoc_substreams` | [同组多条 A-JOC 子流](formats/ac4-ajoc.md#多条-a-joc-子流)，另查所用 Full 或自适应 Core 模式 |
| `library.feature_support("ac4_ajoc_main")` | 1.132 | `ac4_ajoc_main` | `library.ac4_reader(ajoc="main", bind_slots=True)` 同步[主节目中的多组对象](formats/ac4-ajoc.md#多组主节目)。`hfr=True` 启用分片重组 |
| `ajoc="main", bind_slots=True, grouped_channels=True` | 1.133 | `ac4_main_groups` | [声道组与对象组](formats/ac4-ajoc.md#声道组与信号来源)按同一时钟输出。支持纯直接对象组 |
| `library.can_decode_ac4_oamd_trim()` | 1.124 | `ac4_oamd_trim` | 绑定时对动态对象应用[九个配置共用的环绕与高度衰减](formats/ac4-oamd.md#布局无关的自定义-trim) |
| `library.can_decode_ac4_oamd_warp()` | 1.123 | `ac4_oamd_warp` | 关闭 trim 的动态对象[前后坐标变换](formats/ac4-oamd.md#前后坐标变换)。绑定选项保持不变 |
| `direct_objects=True, bind_oamd=True, bind_slots=True` | 1.109 | `ac4_direct_slots` | 直接编码的声床、ISF 和动态点，按子流声明绑定 |
| `allow_distributed_beds=True, bind_slots=True` | 1.112 | `ac4_distributed_beds` | 直接对象或 A-JOC 的[分布床](formats/ac4-oamd.md#分布床) |
| `bind_width=True` 配合绑定对象 | 1.90 | `ac4_oamd_width` | [对象宽度](formats/ac4-scene.md#对象宽度)，同时开启发散和分区 |
| `bind_anchors=True` 配合绑定对象 | 1.91 | `ac4_oamd_anchors` | [屏幕锚定](formats/ac4-scene.md#屏幕锚定)和距离系数，同时开启宽度、发散和分区 |
| `ajoc="core"` | 1.65 | `ac4_ajoc_core` | A-JOC 的 5.0 或 5.1 静态下混 |
| `ajoc="objects"` | 1.65 | `ac4_ajoc_objects` | 静态 5.0 下混的干声对象重构及内嵌 OAMD 更新 |
| `ajoc="wet"` | 1.66 | `ac4_ajoc_wet` | 静态 5.0 或 5.1 下混的干声与去相关湿声重构、独立 LFE 及内嵌 OAMD 更新 |
| `ajoc="adaptive"` | 1.72 | `ac4_ajoc_adaptive` | 1–16 路全频自适应下混、可选独立 LFE、干湿声重构与内嵌 OAMD |
| `ajoc="adaptive_core"` | 1.73 | `ac4_ajoc_adaptive_core` | 下混对象与第一段 OAMD。全频输入超过三路时需设 `qin_order=True` |
| `bind_slots=True` 配合自适应 Core 或 Full | 1.109 | `ac4_ajoc_slots` | 所选下混或重构信号的[槽位](#ac-4-信号槽位)，含声床、ISF、动态点及可选独立 LFE |

`Ac4Block.trim_layout` 记录读取器绑定的布局。传入 `trim_layout` 时，[扬声器渲染](formats/ac4-scene.md#坐标与增益)使用相同的布局名，码流省略 trim 声明时按布局应用默认衰减。默认的 `None` 保留布局无关绑定。两种方式均交付增益前的 PCM。

`library.ac4_direct_object_substreams()` 按 `ac4_direct_objects` 与 `ac4_direct_substreams` 返回 `"unavailable"`、`"single"` 或 `"multiple"`，同值见 `capability_report()["ac4_direct_object_substreams"]` 与 `ooa capabilities`。ABI 低于 1.64 或关闭 ASF 时返回 `"unavailable"`。支持直接对象的旧库（ABI 1.64–1.102）返回 `"single"`。其中部分版本可解码多子流组，宿主只能依赖单子流。LFE 需另查 `ac4_direct_lfe` 并启用 `direct_lfe=True`。ABI 1.102 只保证首条子流的 LFE。1.103 起，返回 `"multiple"` 且 `ac4_direct_lfe` 为真时，任一条动态子流可承载组内唯一的 LFE。声床内的 LFE 还需 [ABI 1.109 的槽位绑定](#ac-4-信号槽位)。

在混合主节目中，`block.object_count` 等于绑定信号总宽度。`block.channel_signal_count` 和 `block.object_signal_count` 分别统计声道组和对象组，低频计入各自来源。`block.channel_signal_mask & (1 << i)` 非零表示槽 i 来自声道组。两类来源都能产生固定声床，按 `block.slots` 路由。

单独指定 `seven_channels=True` 已包含 `multichannel=True` 的布局。`direct_objects=True` 与 `multichannel=True`、`seven_channels=True`、`grouped_channels=True` 互斥，`bind_oamd=True`、`direct_qmf=True` 和 `direct_lfe=True` 都要求同时启用 `direct_objects=True`。`ajoc="main"` 和 `bind_slots=True` 可叠加 `grouped_channels=True`。其余 A-JOC 组合要求声道和直接对象选项均为 `False`。`qin_order=True` 只适用于自适应 Core。选项冲突或 `ajoc` 字符串取值无效会抛出 `ValueError`，类型错误会抛出 `TypeError`。库缺少所选能力时，创建读取器会抛出 `ooa.CapabilityError`。输入信号超出所选范围时，解码抛出 `ooa.Error`（`unsupported`）。

```python
with library.ac4_reader(multichannel=True) as reader:
    for block in reader.decode(ooa.read_chunks("track.ac4")):
        print(block.start_sample, block.frames, block.speakers, block.pcm[:block.channels])
```

默认模式接受任意分块的 AC40、AC41 同步帧。读取 MP4 时，由宿主从选定轨道按编码顺序取出样本。使用 `input_mode="access_unit"`，每次传入一个完整的 `raw_ac4_frame`，省去同步头和 CRC。下面的函数从独立帧开始解码，预卷第一个 AU。

```python
def decode_samples(library, samples):
    with library.ac4_reader(input_mode="access_unit") as reader:
        yield from reader.decode(samples, preroll=1)
```

`decode(chunks, preroll=N)` 完成分块重投与末帧排空。前 N 个编码帧参加重叠相加和滤波，迭代器从第 N 个编码帧开始交付（从零计数），默认 N 为 0。预卷保留原始时钟，例如 48 kHz、帧率索引 3、序号从 0 开始的流，预卷一个 AU 后首个块的 `start_sample` 为 1,601。容器编辑和目标区间裁剪由宿主处理。

`ooa.ac4.Ac4Block` 的 `pcm` 是 Python 自有的 float32 `array('f')`，重置或关闭读取器后仍可使用。数组长度为 `frames * channels`。PCM 保持增益处理前的合成电平。动态范围控制、对白增强和对象渲染另行处理。

声道模式下，`block.object_count` 为 0，样本按 `block.speakers` 的顺序交错。`channel_mode` 标识源声道模式。ABI 1.61 和 1.62 中每种输出宽度只对应一个模式，由封装按声道数还原。ABI 1.63 直接提供模式，可区分同为 7.1 的三种扬声器排列。

| `channel_mode` | 声道顺序 |
| --- | --- |
| 0 | C |
| 1 | L, R |
| 3 / 4 | L, R, C, Ls, Rs |
| 5 / 6 | L, R, C, Ls, Rs, Lb, Rb |
| 7 / 8 | L, R, C, Ls, Rs, Lw, Rw |
| 9 / 10 | L, R, C, Ls, Rs, Tfl, Tfr |

成对列出的模式中，后一个模式在末尾追加 LFE。

直接对象模式接收 `presentation_version=1` 的呈现，来源为 `bitstream_version=2` 或版本 1 的内嵌呈现。每个所选呈现使用一个本地对象组。组内可有多条音频子流，默认按声明顺序交付共 1–17 路全频信号，实际数量还受 `md_compat` 限制。替代呈现超出当前读取器的范围。遇到 LFE 且未启用 `direct_lfe=True` 时返回 `unsupported`。

[A-JOC](formats/ac4-ajoc.md) 的五种模式分别协商。

- `ajoc="core"` 返回声道模式 3 或 4，`block.object_count == 0`。
- `ajoc="objects"` 要求静态 5.0 下混、去相关器数量为零。遇到湿声矩阵或 5.1 下混时返回 `unsupported`。
- `ajoc="wet"` 接受上述干声输入，也按码流中的矩阵重构去相关分量。静态 5.1 下混中的 LFE 独立输出。读取器交付每个对象合成后的波形。
- `ajoc="adaptive"` 使用[自适应重构](formats/ac4-ajoc.md#自适应下混)。更新按上混信号排列，时序可继承当前下混的时间表。`block.pcm` 交付对象增益处理前的重构信号。
- `ajoc="adaptive_core"` 交付[下混对象](formats/ac4-ajoc.md#自适应-core)。`qin_order=True` 按矩阵输入顺序绑定下混属性。可直接使用索引 0–13。`block.object_count` 是实际交付的下混信号数，包含独立 LFE。

三种 A-JOC Full 模式在索引 13 支持 44.1 或 48 kHz。ABI 1.68 起，封装查询 `ac4_ajoc_rates` 并在可用时自动接收索引 0–12，输出 48 kHz。可用 `library.require("ac4_ajoc_rates")` 在打开文件前确认支持。`md_compat` 等级 1、2 支持最多 15 路全频对象，等级 3、7 默认支持最多 17 路。ABI 1.119 起，级别 7 的直接对象和 Full A-JOC 可用 `bind_slots=True, wide_objects=True` 选择[30 路全频上限](formats/ac4-oamd.md#全频信号上限)。分别检查 `capability_report()` 的 `ac4_direct_wide_objects` 和 `ac4_ajoc_wide_objects`。预读时 `push()` 返回 `block=None`。流结束后反复调用 `finish()` 直至 `ooa.END`，每次最多交付一块。`decode()` 自动排空。

直接对象、自适应 Core 和 A-JOC Full 均返回 `block.speakers == ()`、`block.object_count == block.channels`。样本按从 0 开始的信号序号交错，保留应用对象增益前的电平。`block.lfe_count` 是对象块开头的低频信号数。`block.lfe_first` 在该数为 1 或 2 时为真。扬声器输出的 `lfe_count` 为 0。

| 对象块的 `channel_mode` | `lfe_first` | 信号顺序 |
| --- | --- | --- |
| `0xffffffff` | `False` | 从 0 开始依次为全频信号 |
| `0xfffffffe` | `True` | 0 为 LFE，1 起为全频信号。`object_count` 包含 LFE，最多 18 路 |
| `0xfffffffd` | `True` | 0 为 LFE，1 为 LFE2，2 起为全频信号。最多 19 路 |

### AC-4 信号槽位

默认 `bind_slots=False` 沿用旧版对象输出，`block.slots == ()`。此时所选输出的全频信号须全部为动态点，遇到声床或 ISF 时返回 `unsupported`。ABI 1.109 起，`bind_slots=True` 可绑定静态信号，也可给原有动态信号增加身份，PCM 和更新保持原值。

| 调用 | 全频信号顺序 |
| --- | --- |
| `library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True)` | 直接编码按组内子流声明排列。动态点可在声床或 ISF 前后，连续子流可分段承载同一声床或 ISF。含 LFE 时另加 `direct_lfe=True`，QMF 输出另加 `direct_qmf=True` |
| `library.ac4_reader(ajoc="adaptive_core", qin_order=True, bind_slots=True)` | 自适应 Core 取下混声明，按矩阵输入 Qin 排列。四路及以上全频输入要求 `qin_order=True` |
| `library.ac4_reader(ajoc="adaptive", bind_slots=True)` | Full 取上混声明，按重构行排列。`ajoc="objects"` 和 `ajoc="wet"` 也适用 |

A-JOC 的下混与上混分别声明身份。各自的全频信号先列声床或 ISF，再列动态点。静态下混 `ajoc="core"` 只交付声道 PCM。给它或未绑定 OAMD 的直接对象指定 `bind_slots=True` 会抛出 `ValueError`。

读取[直接声床中的单个 LFE](formats/ac4.md#直接声床中的单个-lfe)时，使用 `library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True, direct_lfe=True)`。例如 5.1 床中排在 C 之后的 LFE 更新对应 `signal_index=0`，样本取 `block.pcm[0::block.channels]`。

[同床两路低频](formats/ac4.md#直接声床中的双低频)使用同一组创建选项，再设 `direct_dual_lfe=True`。两个信号分别应用自己的活动状态和时变增益。

```python
if library.can_decode_ac4_direct_dual_lfe():
    with library.ac4_reader(direct_objects=True, bind_oamd=True, bind_slots=True,
                            direct_lfe=True, direct_dual_lfe=True) as reader:
        for block in reader.decode(chunks):
            if block.lfe_count == 2:
                lfe = block.pcm[0::block.channels]
                lfe2 = block.pcm[1::block.channels]
```

A-JOC 忽略声床掩码中的两个低频位，只按 `b_lfe` 绑定独立 LFE。A-JOC 声床列表的角色序号须严格递增。

含[分布床](formats/ac4-oamd.md#分布床)的输入可在上表对应的读取方式中追加 `allow_distributed_beds=True`。`block.distribute_bed_channels` 指示当前输出块选择的声床是否允许分配到多个声道。预设布局的每个角色只有一只扬声器，投影沿用该角色的增益。

启用 `bind_slots` 后，每块的 `block.slots` 都含 `block.channels` 个 [`ooa.scene.SignalSlot`](../python/ooa/scene.py)，即使本块没有更新也可读取。`block.slots[i]`、`block.pcm[i::block.channels]` 和 `update.signal_index == i` 指向同一路输出。用 `ooa.scene.ELEMENT_KINDS[slot.kind]` 识别类型。

| `kind` | 字段 |
| --- | --- |
| 2，`oamd_bed` | `bed_instance` 从 0 计，`bed_role` 指定扬声器角色。LFE 在第 0 路，角色为 3，床内 LFE 保留所属床的实例号 |
| 3，`oamd_isf` | `isf_format`、`isf_ring` 和从 1 计的环内序号 `isf_number` |
| 4，`oamd_dynamic` | `dynamic_ordinal` 仅在动态点中从 0 计，取 PCM 时用 `signal_index` |

### AC-4 对象更新

`direct_objects=True, bind_oamd=True` 从单独的 OAMD 子流提取更新。`ajoc="objects"`、`ajoc="wet"`、`ajoc="adaptive"` 和 `ajoc="adaptive_core"` 自动绑定音频子流内嵌的 OAMD。

下列空间属性仅适用于动态点。`library.capabilities()["ac4_oamd_precision"]` 为真时，坐标自动包含[五分格修正](formats/ac4-oamd.md#扩展精度位置)。启用 `bind_zones=True` 需要 `ac4_oamd_zones`。此时每次更新包含 `zone_mask`（0–6）、`elevation`（允许高度输出）和 `snap`（吸附）。[扬声器渲染](formats/ac4-scene.md#扬声器分区与吸附)自动应用这些值。

指定 `bind_divergence=True` 需要 `ac4_oamd_divergence`，会同时启用分区。更新中的 `divergence` 为 0 至 1，表示左右间距占房间宽度的比例。[渲染器](formats/ac4-scene.md#水平发散)先限制墙边间距，再将两点合并并归一。指定 `bind_width=True` 时，`update.width` 是按左右、前后、垂直顺序排列的三元组。每项在 [0, 1] 内。开启吸附时按单点处理。`bind_anchors=True` 在每次更新中提供 `screen_factor`、`depth_exponent` 和 `distance_factor`。锚定对象关闭吸附。`render_objects` 和 `render_playback` 接受 `screen=Ac4Screen(...)`。默认读取器仅接受全区域、允许高度且关闭吸附的活动点。

`block.object_updates` 是由 `ooa.ac4.Ac4ObjectUpdate` 构成的不可变元组，按采样点、信号序号排序，关闭读取器后仍有效。已绑定的块即使本帧没有更新也保留 `block.oamd_bound == True`。只读 PCM 时该标志为 `False`，更新元组为空。

```python
with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
    for block in reader.decode(ooa.read_chunks("objects.ac4")):
        for update in block.object_updates:
            at = block.start_sample + update.sample_offset
            print(at, update.signal_index, update.active, update.x, update.y, update.z)
```

每条更新的 `signal_index` 对应 `block.pcm[signal_index::block.channels]`。块内偏移 `sample_offset` 和过渡长度 `ramp_samples` 都按每路输出采样点计。`active` 为活动标志，`gain` 为线性增益，`priority` 为 0 到 1 的归一化优先级。点对象的 `x` 从左到右、`y` 从前到后均取 0 到 1，`z` 从下到上取 −1 到 1。声床、ISF 和独立 LFE 按固定路由应用 `active`、`gain` 和过渡时序，坐标仅用于动态点。

宿主从每路信号的首个更新时刻开始应用对象状态，保留到下一次更新，包括更新元组为空的区间。`preroll=N` 会跳过前 N 块及其更新。若要精确复现连续渲染，从节目起点或最近的序号 0 拼接点开始，以 `preroll=0` 处理更新，再按目标时刻裁切。中途的独立 AU 可以恢复信号解码，连续打断的增益过渡仍可能依赖更早的历史。

当 `library.can_render_adm_allocentric()` 为 `True` 时，启用 OAMD 绑定的读取器可将输出交给[扬声器渲染器](formats/ac4-scene.md)，逐 AU 返回 `RenderedBlock`。渲染静态槽位还需 `oamd_render`，ISF 另需 `isf` 和[匹配布局的带符号矩阵](formats/ac4-scene.md#声床与-isf-路由)。LFE 沿用相同的活动状态和增益过渡时钟，仅送至目标布局的 LFE 扬声器。立体声输出省略该信号。

48 kHz 且具有 `scene_binaural` 能力时，`render_objects` 和 `render_playback` 可选 [`layout="binaural"`](formats/ac4-scene.md#双耳输出)。这条监听路径将 7.1.4 虚拟扬声器送入固定头位滤波器。主节目双低频通过 `library.can_decode_ac4_main_dual_lfe()` 查询。启用 `ajoc="main", bind_slots=True, direct_dual_lfe=True`，声道组另加 `grouped_channels=True`。

```python
from ooa.ac4_scene import render_objects

with library.ac4_reader(ajoc="wet", bind_slots=True) as reader:
    blocks = reader.decode(ooa.read_chunks("ajoc.ac4"))
    for output in render_objects(library, blocks, layout="5.1.4"):
        print(output.start_sample, output.sample_count, len(output.planes))
```

可用 `render_objects(..., oamd_advance_samples=1024)` 将对象更新相对 PCM 提前 1,024 个输出采样点。适用于已测得这项时差的节目，默认提前量为零。正值额外预读一个音频块，具体时序见[对象更新对齐](formats/ac4-scene.md#对象更新对齐)。

### AC-4 呈现选择

`presentation_id` 按唯一 ID 跟踪[节目](formats/ac4.md#选择呈现)，`presentation_index` 按每个 TOC 中从零开始的位置选择。两者互斥，省略时要求帧内只有一个呈现。声道、直接对象和 A-JOC 都可指定选择器。

```python
with library.ac4_reader(ajoc="adaptive", presentation_id=33, hfr=True) as reader:
    for block in reader.decode(ooa.read_chunks("programmes.ac4")):
        print(block.presentation_id, block.presentation_index, block.start_sample)
```

`block.presentation_count` 和 `block.presentation_index` 取自编码帧首片。匿名呈现和旧版库返回 `presentation_id=None`。`block.independent` 仍是全局标志。按 ID 选择后，序号可以随目录排序变化。单节目读取器用 `reset()` 保留选择并清空历史。播放中需要切换节目时，使用下方的多节目会话。

### AC-4 多节目切换

ABI 1.86 的 `library.ac4_playback(configs, *, input_mode="byte_stream", epoch=0)` 创建 `ooa.ac4.Ac4Playback`。配置表至少登记一个节目，键是码流中的显式 ID（含 0），值是该节目的 `ac4_reader` 信号选项，可逐节目设置 `bind_slots=True`。输入模式与 epoch 由会话统一指定。所有登记节目都连续解码，首个键指定初始选择，TOC 排序变化时仍按 ID 跟踪。

```python
library.require("ac4_playback")
configs = {
    1: dict(direct_objects=True, bind_oamd=True, hfr=True),
    33: dict(ajoc="adaptive", hfr=True),
}
with library.ac4_playback(configs) as playback:
    for interval in playback.decode(ooa.read_chunks("programmes.ac4")):
        print(interval.selected_id, interval.start_sample, interval.frames)
        for block in interval.selected:
            for update in block.object_updates:
                print(block.start_sample + update.sample_offset, update.signal_index)
        if interval.start_sample == 0:
            playback.select(33)
```

`select(id)` 从下一个尚未交付的公共区间生效，排空期间也能切换。`reset()` 保留当前选择，清空所有节目的解码历史和缓冲。手动输入时，`push(data)` 返回已消费字节数和一个区间或 `None`，按已消费字节数重投剩余输入。结束时反复调用 `finish()`，每次取出一个区间直至 `ooa.END`。`decode(chunks)` 自动处理重投和排空。

`ooa.ac4.Ac4Interval` 的 `sample_rate`、`start_sample` 和 `frames` 定义全部节目共同覆盖的采样区间。每个 ID 对应 `interval.programs[id]` 中按时间排列的 `Ac4Block` 元组，`interval.selected` 取其中选中的一组。各节目可使用不同分片数，因此一个区间内每个节目有 1、2 或 4 个完整编码帧。对象更新偏移按所属块的起点计算。PCM、槽位和更新均由 Python 持有，切换、重置和关闭后仍然有效。

`interval.lookahead_access_units` 是从公共区间首个传输 AU 起算的稳态预读量，取所有块的 `access_unit + lookahead_access_units` 最大值减去公共首 AU 序号。单个块的预读量只描述本节目的解码需求。拼接或排空时可能提前交付。

`select()` 请求未登记的 ID 时抛出 `ooa.Error`（`not_found`），原选择保持有效。解码时任一登记节目缺失或禁用会使会话报 `unsupported`。可定位到单个节目的错误在 `diagnostic` 中附带配置顺序号 `element`（从零计）及 `presentation_id`。共享同步帧或 CRC 错误只报告整帧位置。

全部登记节目都绑定 OAMD 时，可用 `ooa.ac4_scene.render_playback` 将每个节目分别渲染到同一扬声器布局。它逐帧推进各自的对象增益和位置历史，按所选节目的编码帧边界输出 `RenderedBlock`。每次切换以公共区间为界，淡入淡出由宿主处理。跳转或重置后重新创建渲染迭代器。`render_objects` 适用于单一呈现，在序号 0 的拼接点清空历史并重新识别 ID，同一连续片段中混入不同 ID 的块会抛出 `ValueError`。

`render_playback` 的 `oamd_advance_samples` 可传所有节目共用的采样数，也可按呈现 ID 分别设置。任一路为正时，渲染器会[预读一个公共区间](formats/ac4-scene.md#多节目的提前量与切换)。`select()` 从下一个尚未读取的区间起生效。读取器到达 `END` 后，继续迭代渲染输出可取完已选节目的尾段。

```python
from ooa.ac4_scene import render_playback

with library.ac4_playback(configs) as playback:
    intervals = playback.decode(ooa.read_chunks("programmes.ac4"))
    for output in render_playback(library, intervals, layout="5.1.4"):
        print(output.start_sample, output.sample_count, len(output.planes))
        if output.start_sample == 0:
            playback.select(33)
```

### 高帧率分片

ABI 1.84 的 `ac4_hfr` 能力允许在直接对象或任一 A-JOC 模式中设置 `hfr=True`。ABI 1.88 起也支持 `library.ac4_reader(grouped_channels=True, seven_channels=True, hfr=True)`。默认关闭。下面的读取器接收[两片、四片或普通编码帧](formats/ac4.md#分片对象解码)。同一 epoch 内分片数固定。

```python
with library.ac4_reader(direct_objects=True, bind_oamd=True, hfr=True) as reader:
    for block in reader.decode(ooa.read_chunks("objects.ac4"), preroll=1):
        print(block.access_unit, block.rate_fraction, block.start_sample, block.frames)
```

预卷单位为完整编码帧。每帧四片时，上例的首个输出从第 4 个传输帧开始。输入模式为 `access_unit` 时，每次仍提交一个原始 MP4 样本。对象更新偏移相对输出块起点。

以下字段适用于所有 AC-4 输出模式。

| 字段 | 含义 |
| --- | --- |
| `epoch`、`access_unit`、`start_sample` | 当前时间线标识、从零开始的首片 AU 序号和每路起始采样点 |
| `source_byte_offset`、`source_bytes` | 该编码帧在输入字节序列里的起点和总长度。同步帧计入帧头与 CRC，MP4 模式只累计传入的样本字节 |
| `sample_rate`、`frames`、`channels` | 输出采样率、每路采样点数和信号路数 |
| `frame_rate_index`、`sequence_counter`、`independent` | 首片的传输帧率索引、传输序号和独立帧标志 |
| `rate_fraction`、`audio_frame_rate_index` | 传输帧数 F 和编码索引。旧库返回 1 和原传输索引 |
| `lookahead_access_units` | 稳态预读上限 `F − 1 + F × L`，单位为传输帧。直接对象 QMF、自适应 Core 和 A-JOC Full 在编码索引 0–4 和 13 时 L 为 1，5–10 时为 2，11–12 时为 3。其他模式在索引 13 时 L 为 0，其余为 1 |
| `input_dialnorm_dbfs`、`drc_present`、`dialogue_present`、`emdf_payloads` | 此编码帧的对白参考电平、动态范围与对白增强数据标志、内嵌 EMDF 载荷数。直接对象和 A-JOC 模式下，前两项来自呈现，后两项来自音频子流 |

手动输入时，`push(data)` 返回 `(consumed, block)`。按 `consumed` 前移并重投剩余字节。同步帧尚未收齐或解码器等待下一帧时，`block` 为 `None`。暂停 `decode()` 后改用手动输入，读取器会先处理当前分块的剩余字节。此时若 `push()` 交付缓冲中的块，`consumed` 为 0，再次提交同一份新输入即可。输入结束后反复调用 `finish()`，取出剩余块，直到返回 `ooa.END`。

同一 epoch 的采样率、帧率索引及声道布局或对象路数固定。码流错误会抛出 `ooa.Error`，`diagnostic` 记录阶段、字节位置与 AU 序号。出错、跳转或换流后，调用 `reset(epoch=…)` 清空缓冲和滤波历史，从独立帧重新开始。重置保留输入模式与信号选项。省略 epoch 时按 uint64 递增，AU、字节和采样时钟从零计数。

<a id="mpeg-h-lc-主节目"></a>

## MPEG-H LC 与 Baseline 主节目

`library.mpegh_reader(input_mode="byte_stream", epoch=0, raw_config=None, bed=False, objects=False, spread=False, hoa=False, mae=False, positions=False, downmix_id=None, downmix_layout=None, downmix_eq=False, active_downmix=False, metadata_at_end=False, separate_beds=False)` 创建 `ooa.mpegh.MpeghReader`。读取器支持 [LC](formats/mpegh-main.md) 和 [Baseline Level 1–4](formats/mpegh-main.md#baseline-profile) 的部分频域工具，采样率为 48 kHz，裁剪前每帧每路 1,024 点。两种配置均可交付声床和低延迟对象，LC 另支持一至三阶环境声场。提示音混合另行处理。

用 `library.can_decode_mpegh_fd_baseline()` 或 `library.capability_report()["mpegh_fd_baseline"]` 查询。ABI 1.125 及之前的库返回 `False`。读取器按码流主标记与兼容声明自动选择解码范围。

| 创建选项 | 所需能力 | 接收范围 |
| --- | --- | --- |
| `bed=False, objects=False`（默认） | `mpegh_fd`，ABI 1.63 | CICP 2 的单个立体声对（CPE），输出顺序为 `("L", "R")` |
| `bed=True` | `mpegh_fd_bed`，ABI 1.70 | 单个声道组或 ABI 1.129 起的[多组独立位置](formats/mpegh-main.md#多组声道的原样输出)，元素可含单声道（SCE）、声道对（CPE）和低频效果声道（LFE）。两个 SCE 编码的立体声也使用此选项 |
| `bed=True, separate_beds=True` | `can_decode_mpegh_bed_groups()`，ABI 1.129 | [按组保留声道](formats/mpegh-main.md#保留各声床的分组边界)，适用于多组共用 L/R 等位置的节目，与 `downmix_layout` 互斥 |
| `objects=True, separate_beds=True` | `can_decode_mpegh_object_bed_groups()`，ABI 1.129 | 先交付各声床，再按对象组顺序交付干声和更新 |
| `bed=True, downmix_layout=2` | `mpegh_fd_bed_downmix`，ABI 1.108 | 按码流中的[被动下混矩阵](formats/mpegh-main.md#声床下混矩阵)输出目标声床，例中为立体声 |
| `bed=True, mae=True, downmix_layout=2` | `can_decode_mpegh_mae_downmix_matrix()`，ABI 1.130 | [先控制源组再执行矩阵](formats/mpegh-main.md#场景交互与编码矩阵)，`interaction().downmix_id` 给出实际矩阵编号 |
| `bed=True, downmix_layout=2`，多个声道组 | `can_decode_mpegh_group_downmix()`，ABI 1.127 | [每个组按各自布局解析编码矩阵](formats/mpegh-main.md#多个声道组的下混)，显式选择共同目标 |
| `bed=True, downmix_layout=2, active_downmix=True` | `can_decode_mpegh_active_downmix()`，ABI 1.124 | 允许所选矩阵执行[主动下混](formats/mpegh-main.md#主动下混) |
| `bed=True, downmix_layout=2, downmix_eq=True` | `can_decode_mpegh_downmix_eq()`，ABI 1.120 | 为所选矩阵启用[逐输入声道的频变均衡](formats/mpegh-main.md#输入均衡器) |
| `objects=True` | `mpegh_fd_objects`，ABI 1.71 | [低延迟点对象](formats/mpegh-main.md#低延迟对象元数据)，可前置声床，ABI 1.129 起支持角色互异的多组声道 |
| `objects=True, spread=True` | `mpegh_fd_spread`，ABI 1.74 | [对象扩散](formats/mpegh-main.md#对象扩散)，包括均匀和三轴端点 |
| `mae=True` 配合 `bed=True` 或 `objects=True` | `mpegh_fd_mae`，ABI 1.77 | [场景交互](#mpeg-h-场景交互)，支持附带扩散的对象 |
| `hoa=True` | `mpegh_fd_hoa`，ABI 1.76 | [固定环境声场](formats/mpegh-main.md#固定环境声场)。支持 `mpegh_fd_hoa_higher` 的库自动启用二阶和三阶。提供 `mpegh_fd_hoa_variable` 时支持[额外环境分量重分配](formats/mpegh-main.md#可变环境分配)。提供 `mpegh_fd_hoa_directions` 时还接收方向型传输槽。`mpegh_fd_hoa_vectors` 允许[直传标量向量](formats/mpegh-main.md#标量量化向量)及无固定槽输入。`mpegh_fd_hoa_huffman` 另允许 [Huffman 标量向量](formats/mpegh-main.md#huffman-标量向量)，`mpegh_fd_hoa_codebook` 支持[码本量化向量](formats/mpegh-main.md#码本量化向量)。两项均需本地码表 |
| `bed=True, hoa=True` | `can_decode_mpegh_bed_hoa()`，ABI 1.131 | [声床与 HOA 联合输出](formats/mpegh-main.md#声床与-hoa-联合输出)。声床在前，重构的 ACN/N3D 分量在后 |
| `objects=True, hoa=True` | `can_decode_mpegh_object_hoa()`，ABI 1.132 | [对象与 HOA 联合输出](formats/mpegh-main.md#对象与-hoa-联合输出)。可选声床、对象干声、ACN/N3D 按序交付 |
| `hoa=True, mae=True` | `can_decode_mpegh_mae_hoa()`，ABI 1.133 | [声场交互](formats/mpegh-main.md#声场交互)覆盖纯 HOA，以及带声床或对象的 HOA 输出。开关与增益作用于整个声场 |

两种输入模式都可选择 `bed=True`、`objects=True`、`hoa=True`、`bed=True, hoa=True` 或 `objects=True, hoa=True`。支持 `mpegh_fd_element_lengths` 的读取器自动识别[声道元素位数](formats/mpegh-main.md#声道元素位数)。码流可通过布局索引（类型 0）指定 CICP 1–7、9–12、14 或 16–19，也可逐路给出 CICP 扬声器索引（类型 1）或采用[灵活声床](formats/mpegh-main.md#灵活声床)（类型 2）。类型 2 按精确角度展开镜像对，要求匹配具名扬声器。显式列表中每个索引须对应一个受支持且互异的扬声器角色。声道数受 LC 级别限制。创建时若缺少所需能力，读取器抛出 `ooa.CapabilityError`，`feature` 给出缺少的能力名。默认模式遇到超出单个立体声对的配置时抛出 `ooa.Error`（`unsupported`）。

ABI 1.121 的 `library.can_decode_mpegh_spread_priority()` 对应 `capability_report()["mpegh_fd_spread_priority"]`。使用 `objects=True, spread=True` 读取带动态优先级的三轴绝对更新。所有对象保留各自的轨迹、扩散与增益。

ABI 1.122 的 `library.can_decode_mpegh_fixed_spread_refresh()` 对应 `mpegh_fd_fixed_spread_refresh`。开启 `objects=True, spread=True` 后，[固定扩散的绝对更新](formats/mpegh-main.md#固定扩散的绝对更新)仅归零选中对象的宽度。

启用 `separate_beds` 后，`block.bed_group_starts` 给出各组在 PCM 中的首路序号。例如 5.1 后接立体声时为 `(0, 6)`。`block.scene()` 为每组建立独立声床，重复位置有各自的信号 ID。渲染时同一端口的直送信号线性相加。7.1 的 ±110° 环绕与后方声道分组时，整套节目只有一对环绕和一对后方声道即可确定侧环绕端口。多套环绕并存时按各组自己的布局处理，目标缺少对应角色时使用 `adapt_bed=True`。主动下混另需码流提供矩阵。

ABI 1.123 起，`library.can_decode_mpegh_oam_at_end()` 与 `library.can_decode_mpegh_hoa_at_end()` 分别报告[末片时钟](formats/mpegh-main.md#跨-au-元数据时钟)支持。对使用该时序的来源，可在 `library.mpegh_reader(objects=True, metadata_at_end=True)` 或 `library.mpegh_reader(hoa=True, metadata_at_end=True)` 中启用。未收齐分段时 `finish()` 报 `OOA_TRUNCATED`。固定环境 HOA 使用上述查询。分配可变传输槽的声场需另查 `library.can_decode_mpegh_variable_hoa_at_end()`（ABI 1.128，对应 `mpegh_fd_hoa_variable_at_end`）。[分段期间](formats/mpegh-main.md#可变声场的末片时钟)，每帧照常输出新的 ACN/N3D 音频。

ABI 1.118 的 `library.can_decode_mpegh_group_spread()` 对应 `library.capability_report()["mpegh_fd_group_spread"]`。具备这项能力时，`objects=True, spread=True` 自动接收同一场景内采用不同扩散模式的对象组。较早的扩散读取器要求各组使用同一模式。

ABI 1.117 的 `library.can_decode_mpegh_oam_groups()` 对应 `capability_report()["mpegh_fd_oam_groups"]`。`objects=True` 可接收[多组 OAM](formats/mpegh-main.md#多对象组)。各组按自己的周期更新，`signal_index` 与整帧 PCM 槽号一致。

ABI 1.115 的 `library.can_decode_mpegh_oam_priority()` 对应 `capability_report()["mpegh_fd_oam_priority"]`。`objects=True` 读取带[动态优先级](formats/mpegh-main.md#低延迟对象元数据)的信号，保留全部对象、轨迹和增益。

ABI 1.113 起可分别查询两种输入。`library.can_decode_mpegh_bed_22_2_indexed()` 对应 `capability_report()` 中的 `mpegh_fd_bed_22_2_indexed`。使用 `bed=True` 时，完整的 22.2 索引列表按信号顺序输出，索引 26、36 始终对应 `lfe`、`lfe2`，即使 36 排在前面。

`library.can_decode_mpegh_fd_with_earcons()` 对应 `mpegh_fd_earcon`。裸 MHAS 中的[提示音](formats/mpegh-earcon.md)独立于主节目。读取器检查提示音的包序列，`pcm`、`start_sample` 和 `trim_end` 均按主节目计算，`source_byte_offset` 仍计入完整输入的字节。

ABI 1.125 起，`library.can_reuse_mpegh_oam_preroll()` 与 `library.capability_report()["mpegh_fd_oam_preroll"]` 报告独立帧能否从同配置的[预卷中恢复对象轨迹](formats/mpegh-main.md#预卷中的对象轨迹)。启用 `objects=True` 后按帧自动选择。顺序播放时，复用的各组须与已有轨迹一致。

ABI 1.112 起，`library.can_reuse_mpegh_oam()` 和 `library.capability_report()["mpegh_fd_oam_reuse"]` 报告对象模式能否在相依帧中[复用前一帧轨迹](formats/mpegh-main.md#相依帧复用)。沿用 `objects=True` 即可。

ABI 1.111 起，`library.can_decode_mpegh_bed_22_2()` 和 `library.capability_report()["mpegh_fd_bed_22_2"]` 单独报告 LC Level 4 的 CICP 13（22.2）直出能力。Baseline Level 4 还需确认 `can_decode_mpegh_fd_baseline()`。支持时，`library.mpegh_reader(bed=True)` 自动接收该预设的全部 24 路。此扩展仅用于原始声床。MAE、对象、HOA 和指定目标的被动下混分别沿用各自的选项。以 CICP 13 作为被动矩阵的输入也要求 ABI 1.111，输出仍按目标布局排列。

ABI 1.63 接收独立帧。ABI 1.64 的 `library.capabilities()["mpegh_fd_dependent"]` 为 `True` 时，同一读取器还可以连续解码相依帧。每个 epoch 从独立帧开始，首帧为相依帧时抛出 `ooa.Error`（`unsupported`），即使各路算术编码均声明复位也需要前一帧的重叠样本。MHAS 整帧裁剪只移除输出，该帧仍更新算术上下文与重叠历史。

ABI 1.65 的 `library.capabilities()["mpegh_fd_short"]` 为 `True` 时，读取器自动处理[长短窗切换](formats/mpegh-main.md)。八个 128 点短窗合成一个 AU，裁剪前仍按每路 1,024 点交付一个块。`preroll` 和 `access_unit` 继续按外层 AU 计数。仅支持长窗的旧库遇到短窗时抛出 `ooa.Error`（`unsupported`）。

ABI 1.66 另提供 `mpegh_fd_kbd` 和 `mpegh_fd_tns` 两项能力。前者允许正弦窗与 Kaiser–Bessel 派生窗（KBD）切换，后者支持时域噪声整形（TNS）。两项工具均由码流自动选择，沿用同一个读取器和输出时钟。旧库遇到相应工具时抛出 `ooa.Error`（`unsupported`）。

ABI 1.69 起，用 `library.require("mpegh_fd_separate")` 确认[左右声道独立选窗](formats/mpegh-main.md#左右声道独立选窗)。同一声道对的两路可交错使用长短变换。读取器自动处理窗形、分组和共窗切换，按每个 AU 交付一块 PCM。

`input_mode="byte_stream"` 接收任意分块的 [MHAS](formats/mpegh.md) 字节，配置随码流提供。对于 [MP4 的单流轨道](formats/mpegh-mp4.md)，由宿主解封装并按编码顺序提交样本。`mhm1` 样本保留 MHAS 包头，沿用此模式。容器编辑与媒体时钟换算由宿主完成。

```python
with library.mpegh_reader(bed=True) as reader:
    for block in reader.decode(ooa.read_chunks("main.mhas")):
        print(block.start_sample, block.cicp_layout, block.cicp_speakers, block.speakers)
        for i, label in enumerate(block.speakers):
            if label.startswith("LFE"):
                print(label, "peak", max(map(abs, block.pcm[i::block.channels]), default=0.0))
```

`downmix_layout` 在两种输入模式下都要求 `bed=True`。与 `mae=True` 合用需要 ABI 1.130。单组输入省略目标布局时保留原声床。多组输入须显式指定共同目标，使用 `library.can_decode_mpegh_group_downmix()` 查询，能力键为 `mpegh_fd_group_downmix`。传入 1–63 的整数时，读取器按目标 CICP 布局选择矩阵。当前支持 CICP 1–7、9–12、14 和 16–19，目标声道数须少于源声道数，均计入 LFE。输出 PCM 和扬声器顺序对应目标布局，采样时钟沿用源声床。

`downmix_eq=True` 需要显式指定 `downmix_layout`。用 `library.can_decode_mpegh_downmix_eq()` 或 `library.capability_report()["mpegh_fd_downmix_eq"]` 查询支持情况。默认的 `downmix_eq=False` 接收平坦响应，所选矩阵需要频变均衡时返回 `unsupported`。

`active_downmix=True` 允许 `downmix_layout` 指定的矩阵按信令执行主动下混。可用 `library.can_decode_mpegh_active_downmix()` 或 `library.capability_report()["mpegh_fd_active_downmix"]` 查询。需要输入均衡时同时设置 `downmix_eq=True`。

实际启用主动下混或频变均衡时，读取器预读一个 AU。手动输入第一个完整 AU 后，`push()` 返回已消费的字节数和 `None`。此后每收到一个完整 AU 就交付上一块，`finish()` 交付最后一块，再次调用返回 `ooa.END`。`decode()` 自动排空。每块的 AU 编号、字节范围与裁剪信息属于该块对应的输入，`start_sample` 按裁剪后的样本数累加。`reset()` 丢弃待交付块和滤波历史。平坦被动矩阵沿用逐 AU 交付。

目标超出支持范围、矩阵缺失或匹配到多个矩阵时，读取器在处理配置时抛出 `ooa.Error`（`unsupported`）。在 MAE 模式中，`downmix_layout` 选中的矩阵 ID 也用于选择预设条件。可传 `downmix_id` 区分目标布局相同的矩阵。省略布局时该 ID 只选择预设条件。

`mha1` 采用 `input_mode="access_unit"`。将 `mhaC` 记录内的 MPEG-H 配置载荷传给 `raw_config`，去掉盒头及配置记录的版本、级别、布局和长度字段。每次输入一个完整裸帧。读取器在创建时复制配置。

```python
def decode_mha1(library, raw_config, samples, skip_aus=0, *, bed=False, objects=False, spread=False, hoa=False):
    with library.mpegh_reader(input_mode="access_unit", raw_config=raw_config,
                              bed=bed, objects=objects, spread=spread, hoa=hoa) as reader:
        yield from reader.decode(samples, preroll=skip_aus)
```

`ooa.mpegh.MpeghBlock` 对应一个外层 AU。`pcm` 是 Python 自有的 float32 `array('f')`，长度为 `frames * channels`。在声床和对象模式下，前 `bed_channels` 路声床的 `pcm[i::channels]` 对应 `cicp_speakers[i]` 和 `speakers[i]`。其余 `object_count` 路为对象干声。PCM、索引和名称在重置或关闭后仍可读取。ABI 1.63–1.69 的输出固定为 `cicp_layout=2`、`cicp_speakers=(0, 1)`、`speakers=("L", "R")`。

立体声预测和 [A-JOC 组时序](formats/ac4-oamd.md#a-joc-组时序)按码流启用，宿主可分别查询 `mpegh_fd_prediction` 和 `ac4_ajoc_group_timing`。

`hoa=True` 在支持 `mpegh_fd_hoa_spatial_prediction` 的库中自动读取[全带空间预测](formats/mpegh-main.md#全带空间预测)。源号中的空项按[增益次序规则](formats/mpegh-main.md#全带空间预测)读取。增益码按[补码](formats/mpegh-main.md#全带空间预测)读取，最高位为 1 的码为负增益。

单独读取 HOA 时，固定环境和[方向型声场](formats/mpegh-main.md#方向与环境混合声场)均返回 `hoa_order` 为 1、2 或 3，`hoa_normalization="n3d"`，`bed_channels` 与 `object_count` 均为零。`pcm[i::channels]` 对应从零开始的第 i 个 ACN 分量，前三阶分别含 4、9、16 路。`block.scene()` 将全部分量绑定为一个 HOA 元素。下方渲染示例将 `bed=True` 改为 `hoa=True` 即可用于声场节目。

按 `speakers` 区分声道数相同的布局。例如 CICP 12 和 14 都有八路，前者末两路是后方的 `Lb/Rb`，后者为前上方的 `Tfl/Tfr`。CICP 19 的顺序为 `L, R, C, LFE, Lb, Rb, Lss, Rss, Tfl, Tfr, Tbl, Tbr`。其中 `Lb/Rb` 的方位角为 ±135°，`Lss/Rss` 为 ±90°，其他布局中的 `Ls/Rs` 为 ±110°。

需要精确位置时读取 `cicp_speakers`。例如 CICP 16 和 19 的后上方声道都简称 `Tbl/Tbr`，对应的扬声器索引分别是 `(30, 31)` 和 `(20, 21)`。[9.1.6 示例](../tests/fixtures/mpegh_explicit.py)显式列出 16 个索引，`cicp_layout` 为 0，最后两路为侧上方的 `Tsl/Tsr`。

CICP 13 的 PCM 顺序为 `Lw Rw C LFE2 Lb Rb L R BC LFE3 Lss Rss Tfl Tfr Tfc TC Tbl Tbr Tsl Tsr Tbc Bfc Bfl Bfr`。从 1 开始计数，第 4、10 路的标签 `LFE2`、`LFE3` 对应 CICP 索引 26、36，转换为场景后依次使用 `lfe`、`lfe2` 角色。两路低频与底层的 `Bfl`、`Bfr` 同向（方位 ±45°、仰角 −15°），各自保留独立信号 ID。底层中置 `Bfc` 为 0°、−15°，前上方 `Tfl`、`Tfr` 为 ±45°、+35°。

需要将 22.2 场景送到较小的扬声器布局时，可用 `library.renderer("9.1.6", sample_rate=48000, adapt_bed=True)`。两路低频以单位增益相加，底层中置送往中置，底层左右分别送往同侧前置与前宽，每路增益为 $1/\sqrt{2}$。立体声目标省略低频。默认按身份直送，目标缺少所需声道时 `renderer.process()` 抛出 `ooa.Error`（`unsupported`）。[场景适配](rendering.md#声道床适配)与码流内的被动矩阵下混分开选择。

`block.scene()` 将已裁剪的声道信号复制为 `DirectSpeakers`，将每路对象干声与增益轨迹绑定为一个点源，保留采样时钟、epoch 和 CICP 方向。整帧裁掉时返回 `None`。同一布局中同时有左右环绕和后环绕、且没有单独侧环绕时，左右环绕送到侧方端口。渲染到相同角色的布局时，每路保持原有增益。下例将 CICP 19 的 7.1.4 码流送到 OOA 的 7.1.4 端口顺序。

```python
with library.mpegh_reader(bed=True) as reader, library.renderer("7.1.4", sample_rate=48000) as renderer:
    for block in reader.decode(ooa.read_chunks("main.mhas")):
        scene = block.scene()
        if scene is not None:
            audio = renderer.process(scene)
            print(audio.start_sample, len(audio.planes))
```

对象场景按单位距离的极坐标端点计算扬声器增益。每段在最后一个采样点到达目标。原始半径保存在 `object_updates`，可由宿主单独处理。开启 `spread=True` 后，端点的 `spread` 元组按水平半角、垂直半角和线性深度排列。

`block.object_uniform_spreads` 依照 PCM 中的对象顺序给出每个对象的扩散模式，跳过前置声床。对任意一条更新，用 `update.signal_index - block.bed_channels` 取下标。`True` 表示均匀扩散，`scene()` 把水平半角的两倍同时用作宽度和高度。`False` 表示三轴独立，两个半角分别加倍，深度沿用原值。

各对象模式相同时，`block.uniform_spread` 保留共同的布尔值。混合模式时该值为 `None`。关闭扩散时，`object_uniform_spreads` 为空元组，`uniform_spread` 为 `None`。旧库提供的共同标志会自动展开到各对象。下例读取位置和扩散并渲染到 7.1.4。

```python
with library.mpegh_reader(objects=True, spread=True) as reader, library.renderer("7.1.4", sample_rate=48000) as renderer:
    for block in reader.decode(ooa.read_chunks("objects.mhas")):
        for update in block.object_updates:
            uniform = block.object_uniform_spreads[update.signal_index - block.bed_channels]
            print(update.signal_index, update.end_sample, update.last.azimuth, uniform, update.last.spread)
        scene = block.scene()
        if scene is not None:
            audio = renderer.process(scene)
```

输出角色缺失时，可在具备 `library.can_adapt_scene_bed()` 的构建中设置 `adapt_bed=True` 使用通用声床适配。此路径在工作线程执行，处理范围为扬声器信号。

| 字段 | 含义 |
| --- | --- |
| `epoch`、`access_unit`、`independent` | 时间线标识、从零开始的外层 AU 序号和独立帧标志 |
| `source_byte_offset`、`source_bytes` | 输入字节序列中帧的起点和长度。MHAS 计入音频帧包头，裸帧模式只累计提交的 AU 字节 |
| `label` | MHAS 主流标签。裸帧为 0 |
| `bed_channels`、`object_count` | 两者之和等于 `channels`。对象从第 `bed_channels` 路开始，索引从零起算 |
| `object_updates` | 按起点和 `signal_index` 排序的元组。`[begin_sample, end_sample)` 位于裁剪前的 AU 内。`first` 和 `last` 各有角度 `azimuth`、`elevation`，线性 `radius` 和 `gain` |
| `cicp_layout` | 输出的 CICP 布局索引。执行下混时取目标布局。原样输出显式列表、灵活声床或纯对象时取 0 |
| `cicp_speakers`、`speakers` | 按 PCM 顺序排列的 CICP 扬声器索引元组和名称元组。三类声床都提供这两个字段，整帧裁去时仍保留全部声道身份 |
| `sample_rate`、`channels`、`start_sample`、`frames` | 采样率、声道数、裁剪后连续时间线的起始采样点和每声道保留点数 |
| `trim_start`、`trim_end` | 本帧头尾各已裁去的每声道采样点数。整帧裁去时仍交付空数组，下一帧沿用当前 `start_sample` |
| `preroll_count` | 首帧内嵌的 AudioPreRoll 前置 AU 数，取 0 或 1。前置 AU 参与重叠相加，输出时钟从首个外层 AU 开始 |

`decode(chunks, preroll=N)` 自动处理分块并读到结束。参数 `preroll` 按外层 AU 计数，保留 `access_unit >= N` 的块，维持原采样时钟。跳转时从目标之前的独立 AU 开始，连续提交到目标帧，用 `preroll` 跳过目标之前的全部 AU。例如，从独立帧开始，随后两帧相依，要从第二个相依帧交付 PCM 时设置 `preroll=2`。内嵌 AudioPreRoll 由解码器自动处理。

手动调用 `push(data)` 返回 `(consumed, block)`。一次最多消费一个 MHAS 包或裸帧。配置包、控制包和未收齐的包会返回 `block=None`，仍需按 `consumed` 前移并重投后缀。从暂停的 `decode()` 切换到手动输入时，读取器会先交付当前分块中的剩余块，此时 `consumed` 为 0。输入结束后调用 `finish()`，取完剩余块，直到返回 `ooa.END`。

遇到码流错误时，异常的 `diagnostic` 属性与 `reader.diagnostic()` 给出阶段、epoch、字节偏移、外层 AU 序号和采样点。出错或跳转后调用 `reset(epoch=…)`，清空缓冲、算术上下文和重叠历史，字节、AU 和采样时钟归零。省略 epoch 时按 uint64 递增。重置保留 `bed`、`downmix_layout` 和 `downmix_eq` 选项。MHAS 需重新输入配置包，裸帧模式沿用创建时的 `raw_config`。

### MPEG-H 场景交互

`reader.interaction()` 返回独立快照。外置场景尚未到达时为 `None`。可从快照读取 `scene_id`、`preset_id`、`preset_ids` 和 `groups`。每个组列出组 ID、零起点的 `signal_indices`、当前开关与增益、所属切换组和可用操作。

`signal_indices` 使用场景元数据编号。下混前每个扬声器和对象各占一个编号，末尾的 HOA 声场只占一个编号。选择声场组会同时控制其全部 ACN 分量。

下面的示例先以默认选择解码一帧，再把一个允许调节增益的独立组衰减 3 dB。若输入中还需保留其他自定义项，将它们放在同一次 `select` 中。

```python
from ooa.mpegh import MpeghControl

with library.mpegh_reader(bed=True, mae=True) as reader:
    blocks = reader.decode(ooa.read_chunks("programme.mhas"))
    first = next(blocks)
    state = reader.interaction()
    group = next((g for g in state.groups if g.switch_id is None and g.on
                  and g.allow_gain and g.min_gain_db <= g.gain_db - 3 <= g.max_gain_db), None)
    if group is not None:
        reader.select(preset_id=state.preset_id,
                      controls=[MpeghControl(group.id, gain_db=group.gain_db - 3)])
    for block in blocks:
        print(block.start_sample, block.frames)
```

调用 `reader.select()` 恢复目录默认值。成员切换采用 `MpeghControl(switch_id, switch_group=True, member=group_id)`。增益为绝对 dB 值。选择失败可继续播放，原先的预设和所有覆盖项仍有效。解码后的 PCM 已含组开关和增益，`block.scene()` 仍会绑定 OAM 运动与增益。详见[选择规则](formats/mpegh-main.md#场景交互)和[读取器生命周期](HOST_API.md#mpeg-h-场景交互)。

ABI 1.78 的 `positions=True` 适用于 `mae=True, objects=True`。组快照增加 `allow_position`、`position`、`min_position`、`max_position`。位置元组依次是方位偏移（度）、仰角偏移（度）与半径倍率。关闭位置选项时三个元组为 `None`。下面从声床与对象共存的示例流取出场景。假定组 77 允许编辑位置。

```python
from ooa.mpegh import MpeghControl

with library.mpegh_reader(mae=True, objects=True, positions=True) as reader:
    blocks = reader.decode(ooa.read_chunks("scene.mhas"))
    first = next(blocks)
    state = reader.interaction()
    move = MpeghControl(77, position=(-15, 18, 0.5))
    reader.select(preset_id=state.preset_id, controls=[move])
    for block in blocks:
        print(block.start_sample, block.object_updates)
```

[混合组与交互响度补偿](formats/mpegh-main.md#交互响度补偿)沿用各组的增益和开关，位置偏移只作用于对象。组增益字段保留原值，公共补偿应用于交付的 PCM。用户元组替换预设偏移。改变后的目标与上一帧实际位置衔接。半径保留在 `object_updates` 中，`scene()` 继续采用单位距离投影。任一 MAE 模式都可传 `downmix_id`，命中时替换整套条件，未命中时使用基础条件。该 ID 可从 `reader.interaction().downmix_id` 读取。组掩码始终对应源信号。启用矩阵后，输出信号按目标布局排列。详见[位置、时序与下混条件](formats/mpegh-main.md#对象位置和下混条件)。

## DTS 声道、DTS-HD 场景与 DTS-UHD

默认的 `"auto"`、`"compatibility_bed"`、`"hd_mode1_v1"` 和 `"hd_objects_v1"` 共用原生解码器，需要含 VQ 和 HRA 的 [DTS 表](SDK_BUILD.md#原生-dts-core)。`full` 和 `read` 默认启用 `--with-dts-vq`。仅有 Core 表或需要选择 ExSS 节目时，可用 `presentation="native_auto_v1"`。

`library.dts_reader()` 创建 `ooa.dts.DtsReader`。基础读取需要 ABI 1.8，按 ID 选择 UHD 对象需要 ABI 1.11，声道预卷需要 ABI 1.12。Python 默认按任意长度的非空分块读取裸流。使用 `input_mode="access_unit"` 时，每块须包含一个完整的访问单元（AU）。调用方负责容器解封装、选择预卷范围与裁剪时间线。

```python
with library.dts_reader(
    input_mode="byte_stream", presentation="auto", object_ids=None,
    epoch=0, start_sample=0, source_byte_offset=0,
    ace_prediction=None, ace_source_order=None, express_presentation=None, exss_presentation=None,
    exss_mix_drc_percent=None, exss_mix_resample=False,
    uhd_source_index="auto", uhd_scale="strict", uhd_presentation=None,
    uhd_new_points="strict", uhd_bed_order="strict",
) as reader:
    for frame in reader.decode(ooa.read_chunks("input.dts")):
        with frame:
            meta = frame.dts_info()
            print(meta.profile, meta.standard_heights, meta.compatibility_fallback)
```

| `presentation` | 所需能力 | 场景内容 |
| --- | --- | --- |
| `"auto"` | `dts_decode` | 具名 DirectSpeakers 声道床。具备 `dts_fixed_heights` 的构建可对符合条件的 DTS:X 输入展开[固定 7.1.4](formats/dts.md#固定-714-的数值规则) |
| `"native_auto_v1"` | `library.can_decode_dts_native_auto()` | ABI 1.101。按首个完整 AU（含预卷）选择[原生声道解码器](formats/dts.md#原生声道自动选择)，支持固定 7.1.4 和 `exss_presentation` |
| `"compatibility_bed"` | `dts_decode` | 编码中的兼容声道床，保留原有折叠 |
| `"hd_mode1_v1"` | `library.can_decode_dts_mode1()` | ABI 1.13。仅接收 7.1.4 床与 1、2 或 4 个带显式折叠系数的 Mode 1 点对象 |
| `"hd_objects_v1"` | `library.can_decode_dts_hd_objects()` | ABI 1.14。覆盖上一行，另支持 5.1 床与 1 个显式折叠的 D0 点，或 7.1.4 床与 2 个按位置估算折叠系数的 Mode 0 D1 点。ABI 1.15 可增加 [D0 前方三分量和 D4 混合折叠](#dts-hd-实验性对象场景) |
| `"native_core_v1"` | `library.can_decode_dts_native_core()` | ABI 1.17。原生解码 Core 声道。带 ExSS 的 AU 也只交付 Core 声道 |
| `"native_exss_mix_v1"` | `library.can_decode_dts_native_exss_mix()` | ABI 1.43。按 `exss_presentation` 指定的节目[混合多份资产](#exss-0-多资产混音)，交付具名声道床，`profile` 为 `"exss_mix"` |
| `"native_mono_a_v1"`、`"native_mono_b_v1"` | `library.can_decode_dts_native_dual_mono()` | ABI 1.41。分别选择 AMODE 1 的 A 或 B 节目，输出中置和可选的 LFE |
| `"native_xll_core_v1"` | `library.can_decode_dts_native_core()` | ABI 1.17。解码携带 Core 的主 XLL 声道床，按需将 Core 信号与 XLL 残差相加。保留对象折叠。ABI 1.19 支持高采样率 XLL |
| `"native_xll_v1"` | `library.can_decode_dts_native_xll()` | ABI 1.25。[独立 XLL 声道床](#独立-xll-声道床)，最多 8 声道，`profile` 为 `"hd_ma"` |
| `"native_96_24_v1"` | `library.can_decode_dts_native_x96()` | ABI 1.19。解码带 X96 扩展的 Core，按 88.2 或 96 kHz 交付从有符号 Q23 归一化的声道 PCM，`profile` 为 `"core_96_24"` |
| `"native_es_v1"` | `library.can_decode_dts_native_xch()` | ABI 1.19。解码带 XCh 扩展的 Core，交付独立后中置声道 `back_centre`，`profile` 为 `"es"` |
| `"native_hra_v1"` | `library.can_decode_dts_native_hra()` | ABI 1.20。原生解码 DTS-HD High Resolution Audio 的具名声道床，`profile` 为 `"hd_hra"` |
| `"native_express_v1"` | `library.can_decode_dts_native_express()` | ABI 1.21。原生解码 DTS Express（LBR）的具名声道床，`profile` 为 `"express"`。ABI 1.24 起可[按节目索引选择](#dts-express-节目选择) |
| `"native_express_stereo_v1"` | `library.can_decode_dts_native_express_stereo()` | ABI 1.40。读取所选资产的[内嵌立体声](formats/dts.md#express-内嵌立体声)，交付 FL 和 FR。缺少内嵌混音时，读取返回 `unsupported` |
| `"native_ace_v1"` | `library.can_decode_dts_native_ace()` | ABI 1.23。实验性 [DTS-UHD ACE 声道混音](#dts-uhd-ace-声道混音)，`profile` 为 `"uhd_ace"`。声道绑定完整时交付具名床 |
| `"native_fixed_heights_v1"` | `library.can_decode_dts_native_core()` | ABI 1.17。只交付还原四路高度的 7.1.4 主床，缺少固定高度扩展时返回错误 |
| `"native_hd_objects_v1"` | `library.can_decode_dts_native_core()` | ABI 1.17。在原生 Core 和 XLL 床上分离 DTS-HD 对象，覆盖 `"hd_objects_v1"` 的对象类型，含 D0 三分量和 D4 混合折叠 |
| `"uhd_objects"` | `dts_uhd_objects` | [DTS-UHD](formats/dts-uhd-objects.md) 单频带和双频带 XLL，最高 192 kHz。以同步帧开始，类型 6 和 7 的活动点源需显式给出平滑系数。支持[类型 4 Ambisonics 声场](#dts-uhd-类型-4-ambisonics-声场)（ABI 1.30）、[类型 0 声道床](#dts-uhd-类型-0-声道床)（1.31）、[参考屏幕和径向范围](#参考屏幕和径向范围)（1.35）、[对象调节](#dts-uhd-对象属性与交互范围)（1.36）及[呈现响度与动态范围参数](#dts-uhd-呈现响度与动态范围参数)（1.37）。该路径独立于 FFmpeg |

两种自动模式都在验证带 Core 的 XLL 或[独立 XLL](formats/dts.md#独立-xll-空间呈现) 固定高度扩展后交付 7.1.4。对同一固定高度流，`"auto"` 和 `"compatibility_bed"` 均报告 `profile="hd_ma_x"`，只有前者展开高度。`"native_auto_v1"` 的完整 XLL 帧报告 `profile="hd_ma"`。实际高度输出见 `standard_heights`。HD 点对象需显式选择对象呈现。

以下示例将 48 kHz 的连续码流渲染为 7.1.4。通用渲染需要 `scene_render`。声道床的输入扬声器顺序见 `frame.copy().elements[0].speakers`。

```python
with library.dts_reader() as reader, library.renderer("7.1.4", sample_rate=48000) as renderer:
    for frame in reader.decode(ooa.read_chunks("input.dts")):
        with frame:
            origin = frame.info()
            meta = frame.dts_info()
            print(origin.source_byte_offset, meta.profile, meta.standard_heights, meta.compatibility_fallback)
            block = renderer.process(frame)
```

每个 `DtsFrame` 持有一个原生场景帧引用。读取器重置或关闭后，已交付的帧仍然有效。`release()` 或退出帧的 `with` 块会释放引用。`copy()` 返回 Python 自有的 `SceneFrame`，含元素、运动、信号 ID 和 PCM。`info()` 给出通用帧头，含 AU 序号、字节偏移、起始样本和采样率。`dts_info()` 返回 Python 自有的 `DtsInfo`。

| 字段 | 含义 |
| --- | --- |
| `profile` | 解码标识，如 `core`、`hd_ma`、`hd_ma_x`、`uhd_xll`。同一标识下可以交付不同的声道呈现 |
| `standard_heights` | 本帧已还原固定 7.1.4 的四路高度信号 |
| `compatibility_fallback` | 等待 XLL 或切流时交付了兼容信号。精确跳转另需恢复滤波历史 |
| `access_unit_bytes` | 本帧对应的全部 AU 字节数，包含各自的帧头。分块读取时 `push()` 还可能接受下一 AU 的部分帧头 |
| `available_ids` | DTS-HD 的点对象索引，或 UHD 的可选对象和组 ID，包含默认关闭的成员 |
| `active_ids` | DTS-HD 的点对象索引，或 UHD 应用选择和组掩码后的活动 ID |
| `hd_fold` | DTS-HD 对象折叠方式。显式系数为 `"explicit"`，按位置估算为 `"position"`，前方三分量为 `"components"`，显式与位置估算并存为 `"mixed"`。纯声道床、UHD 和 ABI 1.14 之前的库返回 `None` |
| `hd_declarations` | 本 AU 的 DTS-HD 对象声明数，按码流头部计数。一个声明可以对应多个点 |
| `hd_position_ids` | 按位置估算折叠系数的点索引，按升序排列。空元组 `()` 表示本帧所有点均使用其他折叠方式 |
| `hd_static_fields` | `True` 表示本 AU 携带 ExSS 静态映射，`False` 表示沿用此前的映射 |
| `hd_core_residual` | `True` 表示主 XLL 至少一个声道编码了相对于 Core 的残差，`False` 表示所有主 XLL 声道均独立于 Core 编码 |
| `xll_muted` | 独立 XLL 正在等待数据或切换流。该 AU 按声明的时长输出静音，`frame.info().base_decoded` 为 0 |
| `xll_fade_in` | 独立 XLL 换流后首个可播放 AU 已应用线性淡入 |
| `uhd_scale_mode` | DTS-UHD 显式呈现缩放表使用的映射，值为 `"table_25"` 或 `"text_19"`。无表时为 `None` |
| `uhd_scale_mask` | 低四位依次表示 2、5、7、11 个全频声道档是否有原始码值。无表时为 0 |
| `uhd_scale_codes` | 按上述顺序排列的四个原始码值，缺项为 `None`。码值 0 有效 |
| `uhd_presentation_count` | 码流中音频呈现（AP）的总数，含只能作为依赖项的 AP |
| `uhd_selectable_indices` | 可直接选择的 AP 的原始编号，按升序排列 |
| `uhd_presentation_index` | 当前所选 AP 的原始编号。按对象 ID 选择时为 `None` |
| `uhd_presentation_indices` | 所选 AP 及其直接依赖项的原始编号。按对象选择时列出当前帧含所请求 ID 的 AP，全缺席时为 `()` |
| `uhd_waveform_count` | 当前 AU 解码的原始 XLL 波形总数，含未选 AP 的波形。PBR 起始等待时为 0。派生的声道床与 HOA 分量另计，`len(frame.copy().planes)` 统计实际交付的全部 PCM 平面 |
| `uhd_studios` | ABI 1.29 起，当前参与呈现的[录音棚参考参数](#dts-uhd-录音棚参考参数)，按 AP 原始编号升序排列。无显式参数或使用旧库时为 `()` |
| `uhd_default_representation` | ABI 1.30 起，`uhd_xll` 默认 AP 在当前 AU 的活动内容。4 为 Ambisonics 声场，6 为点对象，7 为混合。0 的含义取决于 `uhd_default_channel_mask`。旧库和其他 profile 返回 `None` |
| `uhd_default_channel_mask` | ABI 1.31 起，默认 AP 仅有声道床活动时的表 B-5 扬声器掩码。其他 `uhd_xll` 帧为 0。旧库和其他 profile 返回 `None` |
| `uhd_objects` | ABI 1.36 起，当前已解析的[对象属性与交互范围](#dts-uhd-对象属性与交互范围)。旧库和其他 profile 返回 `()` |
| `uhd_static_metadata` | ABI 1.37 起，`uhd_xll` 和 `uhd_ace` 按 AP 原始编号给出[呈现响度与动态范围参数](#dts-uhd-呈现响度与动态范围参数)。当前无记录、旧库和其他 profile 返回 `()` |
| `uhd_pbr` | ABI 1.39 起，使用[峰值码率缓冲](#dts-uhd-xll-峰值码率缓冲)的 XLL 帧返回 `DtsUhdPbr`。普通帧和旧库返回 `None` |
| `core_padding_samples` | ABI 1.41 起，返回原生 Core [终止帧](formats/dts.md#双单声道和终止帧)的对齐样本数，已计入 `sample_count`。普通帧与旧库返回 0 |
| `exss_presentation`、`exss_asset` | ABI 1.42 起，显式选择的 ExSS 节目索引及对应的逻辑资产 ID。多资产混音时 `exss_asset` 为最低活动 ID。默认选择或旧库返回 `None` |
| `exss_asset_mask` | ABI 1.43 起，`exss_mix` 帧中参与混音的逻辑资产掩码，位 0 对应 ID 0。其他呈现和旧库返回 `None` |
| `exss_drc` | ABI 1.44 起，`exss_mix` 帧返回 [DtsExssDrc](#exss-混音前动态范围压缩)，标明请求比例和本帧采用的压缩系数来源。其他呈现、旧库或短视图返回 `None` |
| `exss_xll` | ABI 1.45 起，`exss_mix` 帧返回 [DtsExssXll](#exss-混音中的-xll-延迟)，按逻辑资产 ID 标明本帧的 XLL 播放状态。其他呈现、旧库或短视图返回 `None` |
| `exss_core_aus` | ABI 1.46 起，每帧[内嵌 Core](#exss-内嵌-core-的跨包读取) 的同步距离为 1、2、4 或 8。ABI 1.47 的扩展和混音分组按实际交付的 1 至 8 个物理 AU 计数。其他呈现、旧库或短视图返回 0 |
| `exss_mix_lookahead_samples` | ABI 1.49 起，[异频混音](#exss-异频混音)中各路滤波器的最大前瞻，单位为输出样本。同频混音、其他呈现、旧库或短视图返回 0 |

`available_ids` 与 `active_ids` 均为升序整数元组，空元组表示集合为空。非 UHD 的声道呈现和 ABI 1.11 之前的库在这两个字段上均给出 `None`。UHD 类型 0 的声道床保留对象 ID。

DTS-HD 对象呈现从 ABI 1.15 起提供 `hd_declarations` 与 `hd_position_ids`，从 ABI 1.16 起提供 `hd_static_fields` 与 `hd_core_residual`。纯声道床、UHD 或旧版结构中缺失的字段返回 `None`。

`xll_muted` 与 `xll_fade_in` 为互斥的布尔标志，适用于独立 XLL 和 ExSS 混音。在混音中，只有所有活动资产都静音等待或都在淡入时，对应的整帧标志才为 `True`。单路状态见 `exss_xll`。

ABI 1.28 起，`uhd_xll` 帧提供从 `uhd_presentation_count` 到 `uhd_waveform_count` 的五个字段。其他呈现及旧库在这五项上均返回 `None`。

### 原生 Core、XLL、HRA 与 Express

遇到[分包的 XLL](formats/dts.md#xll-跨包缓冲)，两种自动模式、`"compatibility_bed"`、`"native_xll_core_v1"` 和 `"native_hd_objects_v1"` 在同速初始等待期间可返回 `compatibility_fallback=True` 的 Core 或 ES 声道床。先读取每帧的扬声器身份与实际对象集合，再处理各平面。存在初始等待时，`"native_fixed_heights_v1"`、`"hd_mode1_v1"`、`"hd_objects_v1"` 及跨采样率起播需[预卷](#dts-声道预卷)至首个完整 XLL 帧。

`library.can_decode_dts_native_core()` 单独查询 `OOA_CAP_DTS_DECODE` 的 `OOA_DTS_NATIVE_CORE` 标志。结果对应 `library.capability_report()["dts_native_core"]`，ABI 1.17 之前的库返回 `False`。`library.capabilities()["dts_decode"]` 单独报告 `"auto"` 和 `"compatibility_bed"` 的可用性。

Core、`"native_xll_core_v1"` 与 HRA 呈现要求受支持的 Core。常规声道床接受 AMODE 0、2 至 9。AMODE 1 须显式选择节目。`"native_core_v1"` 可提取带内嵌扩展的兼容 Core。选择 `"native_hra_v1"` 可解出内嵌或外置 XXCH 的后环绕，输出顺序按扬声器身份固定。`"native_96_24_v1"` 和 `"native_es_v1"` 分别要求 X96 和 XCh 扩展，输入普通 Core 时返回 `unsupported`。原生 XLL 主床支持[混合精度的分层及并行逆下混](formats/dts.md#分层与并行逆下混)，64 倍 LFE 残差另需 VQ 构建。详细格式边界见 [DTS](formats/dts.md)。

`"native_hra_v1"` 要求内嵌 XXCH 或匹配的 ExSS 扩展。XBR 修正子带信号，XXCH 扩展声道，两者保留 [Core 采样率](formats/dts.md#原生-dts-hd-hra)。X96 将 44.1 或 48 kHz Core 的输出采样率加倍到 88.2 或 96 kHz。以 `frame.info().sample_rate` 和 `frame.copy().elements[0].speakers` 读取实际时钟和声道顺序。缺少构建能力时，创建读取器抛出 `ooa.CapabilityError`，其 `feature` 为 `"native_hra_v1"`。具备该能力的读取器收到仅含 Core 的 AU 时，解码返回 `unsupported`。

请按解码后的采样率解释 `start_sample` 和 `sample_count`。对应 512 个 48 kHz Core 样本的 AU，96 kHz 输出为 1,024 个样本，192 kHz 输出为 2,048 个样本。带 Core 的高采样率 XLL 仍使用 `"native_xll_core_v1"`。合成倍频 Core 参考信号需要 D.9 合成表，解码 X96 扩展还需要 VQ 表。`frame.info().sample_rate` 给出实际输出采样率。

`"native_express_v1"` 接收独立的 ExSS 0 访问单元，使用 LBR 表即可。创建或重置读取器后，从含解码器初始化信息的 AU 开始读取。跳转时可从该 AU 开始[预卷](#dts-声道预卷)。场景交付原始声道床。每帧使用 `scene.sample_count` 推进时钟，2/3 和 1/3 带宽在 48 kHz 下每声道为 6,144 个样本。详见[时钟与嵌入立体声](formats/dts.md#原生-dts-express)。

[构建 SDK](SDK_BUILD.md#原生-dts-core) 时使用 `--with-dts-core` 或 `--with-dts-vq` 生成包含 LBR 的解码表。复用旧版表时，以 `library.can_decode_dts_native_express()` 为准。缺少该能力时，创建读取器抛出 `ooa.CapabilityError`，其 `feature` 为 `"native_express_v1"`。

以下查询在对应 ABI 之前的库上均返回 `False`。

| Python 查询 | `capability_report()` 顶层字段 | `OOA_CAP_DTS_DECODE` 查询标志 |
| --- | --- | --- |
| `library.can_clone("dts_decode")` | `dts_clone` | ABI 1.10 的 `dts_clone` 入口及 `OOA_SCENE_CLONEABLE`。适用于 `"auto"`、`"compatibility_bed"`、`"hd_mode1_v1"` 和 `"hd_objects_v1"` |
| `library.can_decode_dts_native_auto()` | `dts_native_auto` | ABI 1.101。单独查询 `OOA_DTS_NATIVE_AUTO` |
| `library.can_clone_dts_native_auto()` | `dts_native_auto_clone` | ABI 1.101。`OOA_DTS_NATIVE_AUTO` 与 `OOA_SCENE_CLONEABLE` 按位或，同时检查 `dts_clone` 入口 |
| `library.can_decode_dts_native_dual_mono()` | `dts_native_dual_mono` | ABI 1.41。查询 `OOA_DTS_NATIVE_CORE` 并核对库版本 |
| `library.can_decode_dts_native_core_termination()` | `dts_native_core_termination` | ABI 1.41。原生 Core 终止帧与最后一个部分子组 |
| `library.can_decode_dts_native_vq()` | `dts_native_vq` | ABI 1.18。`OOA_DTS_NATIVE_VQ`。支持 ADPCM 预测、高频矢量量化（VQ）和 XLL 低频定点参考 |
| `library.can_clone_dts_native_core()` | `dts_native_clone` | ABI 1.18。`OOA_DTS_NATIVE_CORE` 与 `OOA_SCENE_CLONEABLE` 按位或。适用于原生 Core、带 Core 的 XLL、HRA 与 Express 呈现，封装同时检查 `dts_clone` 入口 |
| `library.can_decode_dts_native_xll_core_double_rate()` | `dts_native_xll_core_double_rate` | ABI 1.96，XLL 差分解码可使用 [D.9 倍频 Core 参考](formats/dts.md#倍频参考能力)。旧库缺少这项查询，方法返回 `False` |
| `library.can_decode_dts_native_x96()` | `dts_native_x96` | ABI 1.19。单独查询 `OOA_DTS_NATIVE_X96`。需要 D.9 合成表与 VQ 表 |
| `library.can_decode_dts_native_xch()` | `dts_native_xch` | ABI 1.19。单独查询 `OOA_DTS_NATIVE_XCH`。基础原生 Core 构建即可解码 XCh，流中使用 ADPCM 或高频 VQ 时另需 VQ 表 |
| `library.can_decode_dts_native_hra()` | `dts_native_hra` | ABI 1.20。单独查询 `OOA_DTS_NATIVE_HRA` |
| `library.can_decode_dts_native_express()` | `dts_native_express` | ABI 1.21。单独查询 `OOA_DTS_NATIVE_EXPRESS`，对应独立的 LBR 声道解码能力 |
| `library.can_override_dts_express_lfe_bits()` | `dts_express_lfe_bits` | ABI 1.128。查询 `OOA_DTS_NATIVE_EXPRESS` 并核对库版本 |
| `library.can_decode_dts_native_express_stereo()` | `dts_native_express_stereo` | ABI 1.40。查询 `OOA_DTS_NATIVE_EXPRESS` 并核对库版本 |
| `library.can_decode_dts_native_ace()` | `dts_native_ace` | ABI 1.23。`OOA_DTS_NATIVE_ACE`，同时核对 `dts_ace_frame_info` 入口 |
| `library.can_decode_dts_native_ace_channel_mask()` | `dts_native_ace_channel_mask` | ABI 1.81 和原生 ACE。读取时可传入 MP4 的声道掩码 |
| `library.can_decode_dts_native_ace_envelope_v1()` | `dts_native_ace_envelope_v1` | ABI 1.98。可选择 ACE 的逐带包络、尾带精化和长窗中心映射 |
| `library.can_decode_dts_native_ace_partial_order()` | `dts_native_ace_partial_order` | ABI 1.95 和原生 ACE。允许角色列表中出现 `None` |
| `library.can_decode_dts_native_ace_rem()` | `dts_native_ace_rem` | ABI 1.67。查询 ACE 的显式平滑矩阵绑定能力 |
| `library.can_clone_dts_native_ace()` | `dts_native_ace_clone` | ABI 1.23。`OOA_DTS_NATIVE_ACE` 与 `OOA_SCENE_CLONEABLE` 按位或 |
| `library.can_select_dts_express_presentation()` | `dts_express_presentation_selection` | ABI 1.24。单独查询 `OOA_DTS_SELECT_EXPRESS_PRESENTATION`，用于选择 ExSS 0 中的独立节目 |
| `library.can_select_dts_exss_presentation()` | `dts_exss_presentation_selection` | ABI 1.42 且至少一个原生 ExSS 解码器可用。所选解码器的能力须另行查询 |
| `library.can_decode_dts_native_exss_mix()` | `dts_native_exss_mix` | ABI 1.43。查询 `OOA_DTS_NATIVE_CORE` 并核对库版本 |
| `library.can_set_dts_exss_mix_drc()` | `dts_exss_mix_drc` | ABI 1.44，支持设置 ExSS 多资产混音前的动态范围压缩比例 |
| `library.can_decode_dts_exss_mix_xll()` | `dts_exss_mix_xll` | ABI 1.45，支持 ExSS 混音中各路 XLL 的跨包缓冲 |
| `library.can_decode_dts_exss_core_span()` | `dts_exss_core_span` | ABI 1.46，原生 Core 和双单声道读取器可重组跨多个 ExSS AU 的 Core 帧 |
| `library.can_decode_dts_exss_core_alignment()` | `dts_exss_core_alignment` | ABI 1.47，将跨 AU 的 Core 对齐到 XLL、XXCH 和混音。XXCH 另查 `can_decode_dts_native_hra()` |
| `library.can_decode_dts_exss_core_spatial()` | `dts_exss_core_spatial` | ABI 1.48，原生 HD 对象和固定高度可使用跨 AU 的 Core 参考 |
| `library.can_decode_dts_exss_mix_resample()` | `dts_exss_mix_resample` | ABI 1.49 起支持 48 与 96 kHz 混音，ABI 1.50 追加 44.1 与 88.2 kHz，ABI 1.94 扩展至同一时钟族内的 2、4、8、16 倍转换。均需原生 Core |
| `library.can_decode_dts_native_xll()` | `dts_native_xll` | ABI 1.25。单独查询 `OOA_DTS_NATIVE_XLL`，对应独立 XLL 声道解码 |
| `library.can_clone_dts_native_xll()` | `dts_native_xll_clone` | ABI 1.25。`OOA_DTS_NATIVE_XLL` 与 `OOA_SCENE_CLONEABLE` 按位或，同时检查 `dts_clone` 入口 |

使用 ADPCM 时，`HFLAG` 为 1 的帧沿用前一帧的子带预测历史。要从这类帧继续解码，可按顺序[预卷](#dts-声道预卷)先前的 AU，或从保存了相应历史的读取器[克隆](#从同一帧继续解码与渲染)。

```python
if library.can_decode_dts_native_core():
    with library.dts_reader(presentation="native_xll_core_v1") as reader:
        for frame in reader.decode(ooa.read_chunks("input.dts")):
            with frame:
                scene = frame.copy()
            print(scene.start_sample, [s.name for s in scene.elements[0].speakers])
```

### ExSS 0 节目选择

ABI 1.42 起，`presentation` 指定原生解码方式，`exss_presentation` 指定码流节目表中从零开始的索引（0 至 7）。自动选取声道时使用 ABI 1.101 的 `"native_auto_v1"`，读取点对象时使用 `"native_hd_objects_v1"`。下面从第二个节目读取 Core 声道，并显示每帧实际使用的资产 ID。

```python
if library.can_select_dts_exss_presentation() and library.can_decode_dts_native_core():
    with library.dts_reader(presentation="native_core_v1", exss_presentation=1) as reader:
        for frame in reader.decode(ooa.read_chunks("programmes.dts")):
            with frame:
                meta, scene = frame.dts_info(), frame.copy()
            print(meta.exss_presentation, meta.exss_asset, scene.start_sample, scene.sample_count)
```

原生 Core、ES、96/24、HRA、带 Core 的 XLL、固定高度、HD 对象、独立 XLL 和 Express 呈现要求选定节目只启用一个独立资产。多份资产共同构成一个节目时，使用[多资产混音](#exss-0-多资产混音)。解码器按逻辑 ID 跟踪资产，允许它在相邻 AU 中改变存放顺序。预卷时提交整个复用 AU。`clone()` 和 `reset()` 保留节目索引，切换节目时另建读取器。DTS-UHD 使用[独立的节目选择参数](#dts-uhd-音频呈现选择)。

独立 XLL 单资产节目支持在[完整目录的独立起点换号](formats/dts.md#独立-xll-跨段换号)。同一段只有等待或切换静音时，在段末报告截断。纯预卷段可直接换出。

同时传入 `exss_presentation` 和 `express_presentation`、索引越界或呈现不匹配会抛出 `ValueError`。布尔值和非整数会触发 `TypeError`。解码器可用但库缺少通用选择能力时，显式选择会抛出 `ooa.CapabilityError`，其 `feature` 为 `"dts_exss_presentation_selection"`。Express 也可沿用 [ABI 1.24 的入口](#dts-express-节目选择)，在 ABI 1.42 起同样返回节目和资产编号。

### ExSS 内嵌 Core 的跨包读取

ABI 1.46 起，`"native_core_v1"`、`"native_mono_a_v1"` 和 `"native_mono_b_v1"` 可以从多个 ExSS 0 访问单元中重组一帧 Core。使用 `input_mode="access_unit"` 时，每次提交一个完整的物理 AU。收齐一组之前，`reader.push(au)` 返回 `(len(au), None)`。使用默认字节流模式时，`reader.decode()` 按输入顺序自动拼接分片并交付完整帧。

例如，在 48 kHz 码流中，每个 AU 对应 512 个采样点，四个 AU 拼出一帧。连续两帧的 `frame.info().sequence` 分别为 0、1，`access_unit` 分别为 0、4。每帧的 `source_byte_offset` 指向首个 AU，`sample_count` 为 2048，`frame.dts_info().exss_core_aus` 为 4。

`reader.preroll()` 同样逐个接收物理 AU，收齐最后一片后再开始正式读取。`clone(epoch)` 保留当前组的分片和滤波历史，`reset()` 清空二者。输入结束时若仍有未收齐的 Core 帧，排空会抛出 `ooa.Error`（`truncated`）。

ABI 1.47 起，`native_xll_core_v1`、`native_hra_v1` 的 XXCH 和 `native_exss_mix_v1` 可以在组内结束预卷。以上例为准，若首片经 `reader.preroll()` 输入，后三片经 `reader.push()` 输入，首帧包含 1,536 个样本，`exss_core_aus` 为 3。时间、字节和资产掩码只统计正式输入。混音按各路 Core 的共同边界交付，一组最多 8 个 AU。

ABI 1.48 起，`native_hd_objects_v1` 与 `native_fixed_heights_v1` 也能按组交付。点对象的后续位置保存在 `updates` 中，时间为绝对样本位置，每个物理 AU 更新一次。预卷期间只建立历史。

### ExSS 0 多资产混音

ABI 1.48 支持[跨子流节目](formats/dts.md#跨子流节目)。`exss_presentation` 选择最高层目录中的节目。每个资产的逻辑 ID 等于 `8 * substream + local_id`，可用 `divmod(id, 8)` 取回子流和局部编号。整包输入时，一个 AU 包含按序排列的全部子流。

若某个节目同时启用电影原声与评论音轨，显式选择 `"native_exss_mix_v1"` 并传入节目索引。读取器默认混合采样率相同的资产，按码流指定的声道路由与增益输出。`scene.elements[0].speakers` 给出混音后的扬声器顺序。资产在码流中的排列可以变化，掩码始终使用逻辑 ID。例如 `0b101` 表示 ID 0 和 2 参与了混音。

```python
if library.can_decode_dts_native_exss_mix():
    with library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0) as reader:
        for frame in reader.decode(ooa.read_chunks("commentary.dts")):
            with frame:
                meta, scene = frame.dts_info(), frame.copy()
            print(meta.exss_asset_mask, scene.start_sample, scene.sample_count)
```

首个节目也需要传入 `exss_presentation=0`。省略索引会抛出 `ValueError`。库缺少混音能力时，`ooa.CapabilityError.feature` 为 `"native_exss_mix_v1"`。混音能力查询只确认入口可用，参与混音的每份资产还需要相应的原生解码器。跳转时可预卷完整 AU 或克隆读取器，沿用各资产的合成历史和增益过渡状态。

#### ExSS 异频混音

ABI 1.49 起，`exss_mix_resample=True` 允许 48 和 96 kHz 的资产按[OOA 的重采样规则](formats/dts.md#异频资产)混音。ABI 1.50 通过同一开关增加 44.1 与 88.2 kHz 的组合。ABI 1.94 支持同一时钟族内多路同时转换，例如 12、48 和 192 kHz。下例检查支持扩展组合所需的版本与能力。各路 AU 时长须一致，输出采样率取首个物理 AU 中最低活动 ID 对应资产的采样率。ABI 1.124 开启异频转换后，主轨的采样率可以在分段处改变。预卷也参与确定初始时钟，输出时钟保持到重置。重采样先于动态范围压缩和声道路由。持续同频的节目即时交付。若[分段切换混音资产](formats/dts.md#分段切换混音资产)引入异频转换，读取器会保留一组输入到排空。恢复同频时，本组 FIR 前瞻归零。

```python
if library.abi >= (1, 94) and library.can_decode_dts_exss_mix_resample():
    with library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0,
                            exss_mix_resample=True, exss_mix_drc_percent=50) as reader:
        for frame in reader.decode(ooa.read_chunks("commentary.dts")):
            with frame:
                info, meta = frame.info(), frame.dts_info()
                print(info.sample_rate, info.start_sample, meta.exss_mix_lookahead_samples)
```

异频混音缓存一个完整组。普通节目每组一个 AU，分片 Core 按各路的共同边界分组。收齐下一组时，`push()` 交付上一组。手动读取时反复调用 `finish()` 至 `ooa.END`，取出最后一组。`decode()` 自动排空。滤波器的前瞻已在 PCM 时间线上补偿，按每帧的 `sample_count` 推进即可。

帧头、DRC 和 XLL 状态都对应当前交付的组。`source_byte_offset` 和 `access_unit` 指向组内首个正式 AU，`meta.exss_core_aus or 1` 给出该帧覆盖的正式 AU 数。预卷建立滤波历史，`clone(epoch)` 保留待交付的组和后续分片，`reset()` 清空缓冲与历史。

若最后一组 Core 缺片，排空会报告 `truncated`。例如每组 4 个 AU，预卷首包后再提交 6 个正式 AU，读取器持有首组的 3 个正式 AU 和下一组的 3 片。此时排空，诊断的 `access_unit` 为 6，`byte` 指向已提交数据末尾，`sample` 指向第二组起点。

默认值 `False` 沿用原有行为，遇到异频资产时报告 `unsupported`。显式启用时，其他采样率组合或中途改变资产采样率也会报告 `unsupported`。参数须为布尔值，其他类型触发 `TypeError`。在其他呈现上启用会触发 `ValueError`。库缺少该能力时，`ooa.CapabilityError.feature` 为 `"dts_exss_mix_resample"`。

独立 XLL 声床与类型 `000` 的矩阵输入可以在停用期间继续预取。选择这些资产时，读取器优先使用本地完整帧，跨包接续须满足[同一资产、时钟和声道配置](formats/dts.md#混音资产的停用预卷)。随机访问时，预卷应从覆盖所需前缀的 AU 开始。

#### ExSS 混音前动态范围压缩

ABI 1.44 起，`native_exss_mix_v1` 可用 `exss_mix_drc_percent` 指定 0 至 100 的整数百分比。`0` 关闭混音前压缩，保留声道路由和混音增益。`None` 使用库的默认值，1.44 默认为 100%。播放时按码流设定的上限缩放分贝值。例如请求 80%、码流上限为 60% 时，−6 dB 的系数按 −3.6 dB 应用。

```python
if library.can_set_dts_exss_mix_drc():
    with library.dts_reader(presentation="native_exss_mix_v1", exss_presentation=0,
                            exss_mix_drc_percent=35) as reader:
        for frame in reader.decode(ooa.read_chunks("commentary.dts")):
            with frame:
                drc = frame.dts_info().exss_drc
                print(drc.requested_percent, drc.asset_mask, drc.rev2_mask, drc.custom_mask)
```

`DtsExssDrc.requested_percent` 保留请求值。三个掩码的位号对应逻辑资产 ID。`asset_mask` 标出提供自身压缩系数的资产，`rev2_mask` 标出其中使用 Rev2 系数的资产，`custom_mask` 标出提供共用自定义系数的混音阶段。请求 0% 时三个掩码均为零。完整的参与混音资产集合见 `DtsInfo.exss_asset_mask`。

未指定比例时可继续使用 ABI 1.43 原有的多资产混音。显式指定比例且库缺少该能力时会抛出 `ooa.CapabilityError`，其 `feature` 为 `"dts_exss_mix_drc"`。布尔值和非整数会触发 `TypeError`，越界比例或与其他呈现搭配会触发 `ValueError`。

#### ExSS 混音中的 XLL 延迟

ABI 1.45 起，混音器按逻辑资产 ID 分别缓冲跨包的 XLL 帧。等待时，时钟与声道布局匹配的兼容 Core 可以继续播放，独立 XLL 保留该时段并静音。其余资产按原时钟参与混音。

若兼容 Core 与目标采样率或声道布局不同，直接播放等待区间会得到 `unsupported`。请在首次 `push()` 或 `decode()` 前按顺序向 `reader.preroll()` 传入这段区间内的完整 AU。预卷保留各路解码和混音历史，`start_sample` 与 `source_byte_offset` 指向预卷后的首个输出 AU。

`frame.dts_info().exss_xll` 返回四个整数掩码，每个掩码的第 `i` 位对应逻辑资产 `i`。

| 掩码 | 置位含义 |
| --- | --- |
| `asset_mask` | 参与本次混音且携带 XLL |
| `core_mask` | 等待 XLL 期间交付兼容 Core |
| `muted_mask` | 独立 XLL 等待数据或切流，当前贡献静音 |
| `fade_in_mask` | 独立 XLL 切流后首个可播放 AU 正在淡入 |

例如，资产 0 已经播放无损音频，资产 1 是仍在等待的独立 XLL，则 `asset_mask == 0b11`、`muted_mask == 0b10`，`frame.info().base_decoded` 仍为真。混音的 `compatibility_fallback` 只表示有资产正在播放兼容 Core。若某一路从起始等待直到结束都未交付完整 XLL 帧，读取器在排空时报告 `truncated`。

### 独立 XLL 声道床

`presentation="native_xll_v1"` 默认读取单节目、单资产 ExSS 0。含多个节目时用 [`exss_presentation`](#exss-0-节目选择) 选定一个独立 XLL 资产。按 `scene.elements[0].speakers` 和 `signal_ids` 的对应关系读取[各扬声器的信号](formats/dts.md#声道组与位置)。所有声道须独立于 Core 编码，并直接映射到扬声器。启用 `OOA_BUILD_STREAMS` 即可使用，独立于 Core 解码表。选定资产带有 Core 或依赖 Core 残差时，读取会抛出 `ooa.Error`（`unsupported`）。

```python
if library.can_decode_dts_native_xll():
    with library.dts_reader(presentation="native_xll_v1") as reader:
        for frame in reader.decode(ooa.read_chunks("standalone.dts")):
            with frame:
                meta, scene = frame.dts_info(), frame.copy()
            print(scene.start_sample, scene.sample_count, meta.xll_muted, meta.xll_fade_in)
```

按每帧的 `scene.sample_count` 推进时间线，包括等待和切换期间的静音。初始延迟结束后，首个完整帧按原增益交付。流 ID 改变时，切换当帧和后续等待帧静音。新流首个到期的可播放帧按 `i / (N - 1)` 淡入，`i` 从 0 到每声道样本数 `N` 减 1。交付的 PCM 已包含这个增益。

`preroll()` 推进缓冲和换流状态。`clone(epoch)` 保留已接收的片段和待执行的淡入。`reset()` 清空历史。若正式交付的帧全部为等待或切换产生的静音，`finish()` 或 `decode()` 排空时会抛出 `ooa.Error`（`truncated`）。预卷期间解出的音频只用于建立历史。

### DTS Express 低频精度

`"native_express_v1"` 默认按 LBR 初始化头解码低频。已从编码端确认 LFE 的 ADPCM 预测位宽时，可用 `express_lfe_bits=16` 或 `express_lfe_bits=24` [指定整段的位宽](formats/dts-express-residual.md#指定-lfe-预测位宽)。例如读取使用 16 位预测值的第二个节目，可调用 `library.dts_reader(presentation="native_express_v1", exss_presentation=1, express_lfe_bits=16)`。`reset()` 和 `clone()` 保留位宽与节目选择。

先用 `library.can_override_dts_express_lfe_bits()` 确认支持。旧库或缺少原生 Express 的构建会在显式选择时抛出 `ooa.CapabilityError`，其 `feature` 为 `"dts_express_lfe_bits"`。位宽仍受 ExSS 精度上限约束。选择内嵌立体声混音时省略这个参数。

### DTS Express 节目选择

默认读取单节目、单 LBR 资产的码流。选择多节目码流中的第一项时，显式传入 `express_presentation=0`。索引取自 ExSS 0 节目表，范围为 0 至 7。以下示例读取第二个节目。

```python
if library.can_select_dts_express_presentation():
    with library.dts_reader(presentation="native_express_v1", express_presentation=1) as reader:
        for frame in reader.decode(ooa.read_chunks("programmes.dts")):
            with frame:
                scene = frame.copy()
            print(scene.start_sample, scene.sample_rate, [s.name for s in scene.elements[0].speakers])
```

每个选中的节目须激活一个独立的 LBR 资产。解码器按资产 ID 跟踪节目，允许资产在各 AU 中的存放顺序变化。节目缺失、同时激活多个资产或连续解码中切换资产 ID 时，读取会抛出 `ooa.Error`（`unsupported`）。预卷时提交完整的复用 AU。`reset()` 和 `clone()` 保留节目索引，切换节目时创建新的读取器。

`express_presentation` 适用于 `"native_express_v1"` 和 `"native_express_stereo_v1"`。与其他呈现组合或索引越界会抛出 `ValueError`，传入布尔值或其他非整数会抛出 `TypeError`。仅支持单节目解码的库仍可使用默认参数，显式选择会抛出 `ooa.CapabilityError`，其 `feature` 为 `"dts_express_presentation_selection"`。

### DTS-HD 实验性对象场景

`"hd_mode1_v1"` 和 `"hd_objects_v1"` 分别查询 `OOA_DTS_MODE1_SCENE` 和 `OOA_DTS_HD_OBJECT_SCENE`，结果对应 `library.capability_report()` 顶层的 `dts_hd_mode1_v1` 和 `dts_hd_objects_v1`。`"native_hd_objects_v1"` 查询 `library.can_decode_dts_native_core()`。库缺少所选能力时，创建读取器会抛出 `ooa.CapabilityError`，`feature` 为所选呈现名。三种呈现均支持 `preroll()`，传入 `object_ids` 抛出 `ValueError`。

ABI 1.15 起，`library.can_decode_dts_hd_expanded_sources()` 以 `OOA_DTS_HD_EXPANDED_SOURCES` 单独查询 `dts_decode`。结果也见 `library.capability_report()["dts_hd_expanded_sources"]`。当库支持时，Python 在创建 `"hd_objects_v1"` 读取器时自动启用以下两类 7.1.4 场景。`"native_hd_objects_v1"` 直接支持这两类场景。

- D0 前方三分量使用一个声明，按波形顺序交付三个独立点。根据位置区分中、左、右，`active_ids == (0, 1, 2)`。各分量以单位增益从对应床声道分离，`hd_fold == "components"`，`hd_position_ids == ()`。
- D4 混合折叠使用五个声明，交付索引 0 至 4 的五个独立点。`hd_fold == "mixed"` 时，`hd_position_ids` 标出使用位置估算的点，其余点使用显式系数。同一 D4 序列为每个点保留最近的位置增益，插入显式行不会清除这个点的历史。

声道床的元素 ID 为 1。`available_ids` 与 `active_ids` 同时给出本帧实际绑定的点索引 `i`。遍历 `active_ids` 即可取得全部点。点的元素 ID 和信号 ID 均为 `256 + i`。每个点在 AU 起始样本更新位置，坐标轴依次向右、向前、向上。

`"hd_mode1_v1"` 和 `"hd_objects_v1"` 按完整 XLL 帧的尾部标记报告 `profile="hd_ma"` 或 `"hd_ma_x_imax"`。请逐帧读取 `hd_fold` 和 `standard_heights`。5.1 床的 D0 场景交付独立对象，`standard_heights` 为 `False`。对 `"position"` 和 `"mixed"` 帧，解码器从码流读取对象波形和位置，使用 VBAP 估算部分或全部点在兼容混音中的贡献。分离后的声道床属于[实验性近似](formats/dts.md)。

```python
with library.dts_reader(presentation="hd_objects_v1") as reader:
    for frame in reader.decode(ooa.read_chunks("objects.dts")):
        with frame:
            info, scene = frame.dts_info(), frame.copy()
        print(info.hd_fold, info.hd_declarations, info.hd_position_ids)
        for i in info.active_ids:
            print(i, scene.start_sample, scene.plane(256 + i)[:4])
```

### DTS-UHD 裸流同步定位

`library.dts_uhd_find_sync(data, *, at_end=False, expected_offset=0)` 接受 `bytes`、`bytearray` 或连续的 `memoryview`。返回的 `DtsUhdSync` 沿用 [C 接口](HOST_API.md#dts-uhd-裸流同步定位)的字段及状态。偏移和长度均按字节计。一次调用直接借用 `bytes`，对其他输入制作一份快照。

ABI 1.122 起，`DtsUhdSync.uhd_clock` 和 `frame.dts_info().uhd_clock` 返回 [`DtsUhdClock`](HOST_API.md#dts-uhd-帧时钟)。时长为 `duration_ticks / rate_hz` 秒。`sync_frame` 标明同步帧，`time_code` 只在本帧显式更新时有值，判断用 `is not None` 以保留零。旧库、其他格式和未找到同步点时，`uhd_clock` 为 `None`。

从裸流中途接入时默认查找第一个完整同步 AU。失步后，窗口可以从上一包开始。把预计的后继帧起点相对窗口首字节的偏移传给 `expected_offset`，取值范围为 0 到窗口字节数，含两端。封装依次选择正好从预计位置开始的同步帧、跨过该位置的同步帧、后续同步帧。非零偏移优先调用 ABI 1.100 的 `dts_uhd_recover_sync`。加载 1.99 库或较短函数表时，封装通过 `dts_uhd_find_sync` 执行同一选择规则。完全位于预计位置之前的帧会跳过。

下面的函数从当前文件位置开始，返回绝对偏移及帧信息。可选的 `boundary` 为错误诊断中的绝对字节位置，与文件位置使用同一原点。

```python
def first_sync(library, stream, *, boundary=None):
    base = stream.tell()
    expected = 0 if boundary is None else boundary - base
    window = bytearray()
    while True:
        block = stream.read(32768)
        window.extend(block)
        if block and len(window) < expected:
            continue
        found = library.dts_uhd_find_sync(window, expected_offset=expected, at_end=not block)
        base += found.offset
        if found.status == ooa.OK:
            return base, found
        if found.status == ooa.END:
            return None
        del window[:found.offset]
        expected = max(0, expected - found.offset)
```

`NEED_INPUT` 时，`required_bytes` 表示保留后缀所需的总字节数。预计位置处的候选尚未收全时，`offset` 可以为 0，以便在校验失败后回查旧包。只有向前读取能力的宿主可以使用[流式测试](../tests/python_wrapper_tests.py)中的方法，保留最后一次交付的 AU 和后续已读数据，将找到的后缀接回原输入迭代器。

找到候选后，用 `stream.seek(offset)` 回到返回的绝对偏移，再用 `reader.reset(start_sample=sample, source_byte_offset=offset)` 重建时钟。`sample` 由宿主确定。`decode()` 可能已取走整个输入块，`reset()` 会清空读取器内部的剩余字节。流式宿主应在外部[保留恢复窗口](HOST_API.md#dts-uhd-裸流同步定位)，覆盖可能被上一包占用的同步字。

`full_channel` 标识混合类型，具体解码能力由 `library.capabilities()` 和各解码器的配置查询给出。

### DTS-UHD ACE 声道混音

`presentation="native_ace_v1"` 读取以同步帧开始的 [DTS-UHD ACE 全混音](formats/dts-uhd.md)。ABI 1.23 起，解码和克隆分别查询 `can_decode_dts_native_ace()` 与 `can_clone_dts_native_ace()`。两项能力独立于 DTS Core。旧库对两项均返回 `False`，创建 ACE 读取器会抛出 `ooa.CapabilityError`。

`ace_spectral_profile` 省略或为 `"default"` 时保留原频谱规则。可显式选择 [`"envelope_v1"`](formats/dts-uhd.md#宿主频谱配置)，与 `ace_prediction` 独立。`frame.ace_info().spectral_profile` 报告当前帧使用的配置。旧库返回 `"default"`，显式请求新配置时抛出 `ooa.CapabilityError`。

```python
if library.can_decode_dts_native_ace_envelope_v1():
    with library.dts_reader(presentation="native_ace_v1", ace_prediction="unary21",
                            ace_spectral_profile="envelope_v1") as reader:
        for frame in reader.decode(ooa.read_chunks("mix.dtsx")):
            with frame:
                meta = frame.ace_info()
                print(meta.spectral_profile, meta.over_budget_streams, meta.max_deficit_bits)
```

ABI 1.81 起，`library.can_decode_dts_native_ace_channel_mask()` 为真时，可把解封装器读出的 `udts` 位图作为 `ace_channel_mask` 传给 `dts_reader`。例如前置左右两路为 `0x06`。位图参与每个同步帧的声明选择和校验。编码顺序由 `ace_source_order` 单独指定，矩阵行序由 `uhd_bed_order` 指定。省略位图时沿用裸流的解释规则。

每个 AU 对应每声道 1,024 个样本。合成需要前瞻一个 AU。首个 `push()` 可接收完整 AU 并返回 `(len(unit), None)`。下一个 AU 使前一帧可用，`finish()` 交付最后一帧，`decode()` 自动排空。输出的 AU 序号、字节偏移、起始样本和统计量均指向实际交付的帧。前瞻保持源时钟和总样本数。

ABI 1.37 起，可在 `frame.dts_info().uhd_static_metadata` 读取 ACE 同步帧内的[响度与动态范围参数](#dts-uhd-呈现响度与动态范围参数)。预测帧继承上一同步帧的参数，下一同步帧重新声明或清空。前瞻与排空时，参数跟随实际输出的 AU。

```python
with library.dts_reader(presentation="native_ace_v1") as reader:
    for frame in reader.decode(ooa.read_chunks("mix.dtsx")):
        with frame:
            meta, scene = frame.ace_info(), frame.copy()
        if scene.binding_unresolved:
            print(scene.start_sample, meta.coded_roles, len(scene.planes))
        else:
            print(scene.start_sample, [s.name for s in scene.elements[0].speakers])
```

ABI 1.66 起，`frame.copy().output_gains` 保留 [ACE 完整混音对象增益](formats/dts-uhd.md#完整混音对象增益)。非单位增益对应 `((0xffffffff, gain),)`。`planes` 保留原始电平，渲染器在混音后统一应用增益，包含 LFE。

`frame.ace_info()` 返回 Python 自有的 `ooa.dts.DtsAceInfo`。`declared` 按声道掩码顺序给出 `Speaker`，含角色和已知位置。`coded_roles` 按编码顺序给出整数角色码，`coded_known_mask` 第 `i` 位为零时第 `i` 项为 `None`。`channel_count` 是声道数。在 ABI 1.23 及以上的库上，对其他 DTS 呈现调用此方法会抛出 `ooa.Error`（`not_found`）。

| `binding` | PCM 顺序与场景 |
| --- | --- |
| `"unique"` | 角色可唯一确定。声道床与 PCM 均按编码顺序交付 |
| `"partial"` | 至少一个编码声道的角色待确定。PCM 保持编码顺序，信号 ID 为 1 至 `channel_count`。`frame.info().scene_bound` 为 0，副本的 `binding_unresolved` 为 `True`，`elements` 为空。渲染原帧或副本会报告 `binding_unresolved` |
| `"external"` | 借助 `ace_source_order` 确定完整顺序，声道床与 PCM 均重排为 `declared` 顺序 |

`ace_source_order` 接收来自编码器记录的完整角色码序列，最多 10 项。按低频、独立单声道、双声道流中的相邻左右对排列。ABI 1.65 起，独立单声道可分别对应左右成员，完整角色集合可用于区分存在歧义的声明。可用 `ooa.ROLES.index("lfe")` 等取得角色码。声道掩码只给出声明顺序，多组声道对的编码顺序需单独确认。默认 `None` 使用码流本身能确定的绑定。

ABI 1.95 起可把未知位置写成 `None`，列表长度仍为所有编码信号的总数。例如 5.1 的一条单声道和两条立体声流中，已知第四个信号是右环绕时，其余位置可[唯一确定](formats/dts-uhd.md#部分声道提示)。

```python
if library.can_decode_dts_native_ace_partial_order():
    hints = (None, None, None, ooa.ROLES.index("surround_right"), None, None)
    with library.dts_reader(presentation="native_ace_v1", ace_source_order=hints) as reader:
        reader.push(first_au)
```

从 ABI 1.67 起，使用 `library.can_decode_dts_native_ace_rem()` 确认可选的 [ACE 矩阵绑定](formats/dts-uhd.md#渲染例外矩阵)。已知矩阵各行按源掩码的全频声道排列时，传入 `uhd_bed_order="mask"`。这一选项与 `ace_source_order` 分别指定矩阵行序和编码顺序。默认 `"strict"` 接受零行、单行和所有输入行相同的矩阵，任一候选需要区分输入行时报告 `unsupported`。解码与渲染共用的场景副本含 `scene.elements[0].layout_mixes` 和 `gain_smoothing`，读取前先确认 `scene.binding_unresolved` 为假。

`ace_prediction` 默认为 `"uniform11"`，可显式选择实验性的 `"unary21"`。`meta.prediction` 和 `meta.lookahead_samples` 给出实际模式与前瞻长度。`sync_frame` 标记同步帧。`allocation_models` 按模型 0 至 5 统计本 AU 的全频编码流。`streams_with_spare_bytes`、`nonzero_spare_streams` 和 `max_spare_bits` 记录剩余整字节的流数、含非零余位的流数及最大剩余位数。`over_budget_streams` 和 `max_deficit_bits` 记录超预算流数及最大缺口位数。

两种输入模式均支持 `preroll()`。`clone(epoch)` 保留待交付的 AU 及合成历史。`reset()` 清空历史，保留预测模式和外部声道顺序。

### DTS-UHD 音频呈现选择

ABI 1.28 起，`presentation="uhd_objects"` 默认读取第一个可选 AP。传入 `uhd_presentation` 可在可选列表中按从 0 开始的序号选择。单 AP 码流即使可选标记为 0，也能用默认模式或序号 0 读取。此时 `uhd_selectable_indices` 按原始标记返回 `()`。

例如，码流含三个 AP，AP 0 只能作为依赖项，`uhd_selectable_indices` 为 `(1, 2)`。此时 `uhd_presentation=0` 选中 AP 1，若它依赖 AP 0，`uhd_presentation_indices` 为 `(0, 1)`。传入 `uhd_presentation=1` 则选中 AP 2。

```python
if library.can_select_dts_uhd_presentation():
    with library.dts_reader(presentation="uhd_objects", uhd_presentation=1) as reader:
        for frame in reader.decode(ooa.read_chunks("presentations.dtsuhd")):
            with frame:
                meta = frame.dts_info()
                print(meta.uhd_presentation_index, meta.uhd_presentation_indices, meta.active_ids)
```

按 AP 读取时，`available_ids` 包含所选 AP 及其依赖项中的对象和组，包括当前关闭的成员。场景仅交付这些 AP 引用的波形。显式指定 `object_ids` 时，`available_ids` 覆盖已解码 AP 的继承项和各 AP 当前打包的 ID，场景保留全部波形。首次匹配可发生在[预测帧](formats/dts-uhd-objects.md#在预测帧中首次匹配)。在此之前的 AP 和跳过的对象块仅报告当前打包的 ID。两种选择互斥，均可配合 `uhd_source_index` 和 `uhd_scale` 使用，`reset()` 与 `clone()` 均保留选择。

`library.can_select_dts_uhd_presentation()` 与 `library.capability_report()["dts_uhd_presentation_selection"]` 一致。旧版 DTS-UHD 库仍可读取单呈现码流，显式传入序号会抛出 `ooa.CapabilityError`。序号接受 0 至 31 的整数，类型错误（含 `bool`）抛出 `TypeError`，越界或与 `object_ids` 同时指定抛出 `ValueError`。若码流缺少对应的可选 AP，读取时抛出 `ooa.Error`（`unsupported`）。

读取默认 AP 或显式传入 `uhd_presentation=0` 时，`uhd_default_representation` 按 TS 103 491 表 B-8 报告本帧可确定的内容类型。ABI 1.31 起，类型为 0 且 `uhd_default_channel_mask` 非零表示纯声道床。两项均为 0 表示本帧无法确定默认 AP 的内容，例如没有活动元素、选择其他 AP 或按 ID 选择。检查一段码流时应逐帧读取。

#### DTS-UHD 录音棚参考参数

`frame.dts_info().uhd_studios` 中的每项都是 `ooa.dts.DtsUhdStudio`。同步帧显式声明的参考监听环境会在预测帧中沿用。按对象 ID 选择时，仅列出当前参与的 AP。参数用于检查制作时的监听条件，场景保留码流中的对象位置。

| 字段 | 含义 |
| --- | --- |
| `presentation_index` | AP 在码流中的原始编号 |
| `radius_m` | 参考球半径，即听音点到中置扬声器或屏幕的距离，3 至 18 米 |
| `horizontal_angle_deg` | 参考屏幕的水平视角，30° 至 180°，步长 10° |
| `aspect_ratio` | TS 103 491 表 7-17 的索引，0 为 Flat，1 为 Scope，2 为 HDTV，3 为 Full |

### DTS-UHD 对象属性与交互范围

`frame.dts_info().uhd_objects` 是 `ooa.dts.DtsUhdObject` 的元组，释放帧后仍可读取。一个多点对象只有一条记录，组 ID 只参与选择。预测帧沿用已解析的属性，其中可以包含当前停用的对象。用 `obj.object_id in meta.active_ids` 判断活动状态。

| 字段 | 含义 |
| --- | --- |
| `object_id`、`presentation_index` | 对象 ID 和所属 AP 的原始编号 |
| `object_type`、`importance` | TS 103 491 表 7-10 的内容类型描述符（0 表示未知）和重要性。点对象、声道床和声场的表示方式见场景元素 |
| `loudness_code`、`integrated_loudness` | 6 位响度码和按表换算的 BS.1770 综合响度。缺省时均为 `None`，码值 0 有效 |
| `match_replaced`、`match_similar` | 建议匹配被替换对象或同类对象的响度。缺省时均为 `None`。是否进行响度匹配由宿主决定 |
| `interactive`、`limits_present` | 是否允许调节、是否显式指定范围。可调对象省略范围时仅允许提升最多 6 dB |
| `max_boost_db`、`max_attenuation_db` | 最大提升和衰减量，均为非负数。衰减上限为 200 dB 时可静音 |
| `max_azimuth_delta`、`max_elevation_delta` | 方位角和仰角的单向偏移上限，单位为度 |

以下示例将可调对象 7 衰减 3 dB 并向左转 15°，适用于允许该范围的码流。

```python
from ooa.dts import UhdAdjustment

if library.can_adjust_dts_uhd_objects():
    changes = [UhdAdjustment(7, gain_db=-3, azimuth_delta=15)]
    with library.dts_reader(presentation="uhd_objects", uhd_adjustments=changes) as reader:
        for frame in reader.decode(ooa.read_chunks("input.dtsuhd")):
            with frame:
                meta = frame.dts_info()
                for obj in meta.uhd_objects:
                    if obj.object_id in meta.active_ids:
                        print(obj.object_id, obj.integrated_loudness, obj.interactive)
                for change in frame.copy().updates:
                    print(change.element_id, change.first.gain, change.first.position)
```

`uhd_adjustments` 默认值为 `None`，显式传入时接受 1 至 224 条 `UhdAdjustment`。对象 ID 在 0 至 223 之间且互异。`gain_db` 范围为 −200 至 +12 dB，−200 表示静音。`azimuth_delta` 和 `elevation_delta` 范围均为 ±180°，向左和向上为正。三个调节量默认均为零。类型错误抛出 `TypeError`，空列表、重复 ID、超出上述范围或呈现模式不匹配抛出 `ValueError`。

调节与 `object_ids` 或 `uhd_presentation` 选择独立，`reset()` 和 `clone()` 保留调节参数。对象缺席或停用时调节暂缓。活动对象禁止调节或超出码流限制时，读取抛出 `ooa.Error`（`invalid_argument`）。响度字段仅报告原始测量值和匹配请求。点对象调节作用于场景增益和方向，保留原始波形。点群旋转、极点和矩阵优先级见[对象响度与交互控制](formats/dts-uhd-objects.md#对象响度与交互控制)。

`library.can_decode_dts_uhd_object_metadata()` 和 `library.can_adjust_dts_uhd_objects()` 对应 `capability_report()` 的 `dts_uhd_object_metadata` 与 `dts_uhd_adjustments`，均要求 ABI 1.36 及 `dts_uhd_objects`。旧版 DTS-UHD 库上显式传入调节时抛出 `ooa.CapabilityError`（`feature="dts_uhd_adjustments"`）。

### DTS-UHD 呈现响度与动态范围参数

每帧的 `uhd_static_metadata` 是 `ooa.dts.DtsUhdStaticMetadata` 快照元组，释放帧后仍可读取。两条解码路径各自报告能力。

| 路径 | 能力条件 | 传送方式 |
| --- | --- | --- |
| XLL 通用混合 | `library.can_decode_dts_uhd_static_metadata()` 对应 `capability_report()["dts_uhd_static_metadata"]`，要求 ABI 1.37 及 `dts_uhd_objects` | 每个参与且可选的 AP 可以跨帧发送静态参数 |
| ACE 全混音 | `library.abi >= (1, 37) and library.can_decode_dts_native_ace()` | 同步帧可直接携带 AP 0 的完整参数。`packet_count` 和 `packets_received` 均为 1，`packet_bytes` 为 0，`nominal`、`update`、`complete` 均为 `True` |

```python
if library.can_decode_dts_uhd_static_metadata():
    with library.dts_reader(presentation="uhd_objects") as reader:
        for frame in reader.decode(ooa.read_chunks("input.dtsuhd")):
            with frame:
                for ap in frame.dts_info().uhd_static_metadata:
                    print(ap.presentation_index, len(ap.measurements), ap.measurement_count)
                    for m in ap.measurements:
                        print(m.asset_type, m.measurement_type, m.integrated_loudness)
                    if ap.complete:
                        print([profile.curve_index for profile in ap.profiles])
```

| 字段 | 含义 |
| --- | --- |
| `presentation_index` | 码流中的 AP 原始编号 |
| `packet_count`、`packet_bytes`、`packets_received` | 本轮总包数、每包字节数和已收到的包数 |
| `update`、`reused`、`complete` | 码流指示参数更新、沿用已知完整参数、当前参数已齐备。沿用时，收到首包即可有 `complete=True`。重置后若无历史参数，则重新组装 |
| `nominal`、`offline` | `nominal=True` 表示简式描述。完整扩展描述的 `offline` 表示离线多遍测量（`True`）或实时测量（`False`），其余情况为 `None` |
| `measurement_count`、`measurements` | 声明的测量项数与已可用的 `DtsUhdMeasurement` 元组。组装期间可读首项 |
| `profiles` | 完整时按低、中、高压缩顺序给出三个 `DtsUhdDrcProfile`，组装期间为 `()` |

每项测量含素材类型 `asset_type`、测量方法 `measurement_type`、6 位码 `loudness_code` 和综合响度 `integrated_loudness`。呈现响度和对象响度各有量化表，同一码值可对应不同响度。

`curve_index=None` 表示沿用默认曲线，0 表示显式关闭压缩。索引 15 才提供 15 位 `curve_code` 和七项 `curve_parameters`（TS 103 491 表 7-15），其余索引下这两项分别为 `None` 和 `()`。平滑参数独立于曲线。若有显式平滑，`smoothing_codes` 和 `smoothing_parameters` 依次给出快启动、慢启动、快释放、慢释放、启动阈值和释放阈值的原码和换算值，缺省时分别为 `None` 和 `()`。

读取和默认渲染保留原有增益。ABI 1.38 起，宿主可以用这些参数启用[播放电平处理](#dts-uhd-播放电平)。

### DTS-UHD 播放电平

`profile="scene"` 渲染器可以为完整的 DTS-UHD XLL 节目或声道绑定完整的 ACE 全混音启用 OOA 的 `ooa_dts_uhd_v1` 策略。两个选项默认均为 `None`，可单独使用或一起使用。

- `dts_target_loudness` 接受 −40 至 0 dB 的有限数值。增益为目标减去当前 AP 已公布的首项整节目测量值（`asset_type=1`）。例如测量 −24 dB、目标 −27 dB 时衰减 3 dB。增益随测量更新，正增益可使浮点输出超过满幅。
- `dts_drc` 接受 `"low"`、`"medium"` 或 `"high"`，选择相应的动态范围压缩档。仅当节目测量可用且该档提供显式曲线（索引 15）时应用压缩。有自定义平滑参数时使用对应的包络，其余情况即时响应。

```python
if library.can_render_dts_uhd_playback():
    with library.dts_reader(presentation="uhd_objects") as reader, library.renderer(
            "5.1", sample_rate=48000, dts_target_loudness=-27, dts_drc="low") as renderer:
        for frame in reader.decode(ooa.read_chunks("input.dtsuhd")):
            with frame:
                block = renderer.process(frame)
            report = block.dts_playback
            print(block.start_sample, report.measured_loudness, report.normalization_db, report.drc_status)
```

向 `process()` 传入读取器交付的原始 `DtsFrame`，保留节目身份和测量。XLL 可搭配 `uhd_presentation` 和 `uhd_adjustments`。用 `object_ids` 选择的子集、从 `frame.copy()` 重建的通用场景及其他格式会触发 `ooa.Error`（`unsupported`）。绑定待确定的 ACE 帧返回 `binding_unresolved`。

检测器在布局混音、对象和呈现增益之后，取每个样本跨声道的峰值功率，以节目测量为参考。所有声道共同应用压缩增益和目标响度偏移。目标偏移只影响输出。双耳路径先处理 9.1.6 虚拟扬声器信号，再进行耳机滤波。原始 PCM 保持不变。`clone()` 继承设置和包络历史，`reset()` 保留设置并清空历史。

`RenderedBlock.dts_playback` 为本次输入的 `ooa.render.DtsPlaybackInfo`。默认渲染和 `drain()` 排出的尾音上为 `None`。

| 字段 | 含义 |
| --- | --- |
| `presentation_index`、`measured_loudness` | 所选 AP 的原始编号和节目测量值。测量缺失时为 `None`，本帧保持原有电平 |
| `normalization_db` | 本帧实际响度偏移，单位 dB |
| `drc`、`drc_status` | 请求的档位（关闭时为 `"off"`）和实际处理状态 |
| `drc_min_db`、`drc_max_db` | 本帧压缩增益的最小值与最大值，单位 dB，旁路时均为 0 |
| `curve_index`、`custom_smoothing` | `none`、`preset` 和 `applied` 有曲线索引，仅 `applied` 有自定义平滑标志。其余值为 `None` |

`drc_status` 可取 `disabled`（关闭）、`missing`（缺少节目测量）、`pending`（正在组装参数或等待 PBR 音频）、`default`（未指定曲线）、`none`（曲线 0）、`preset`（预设 1 至 14）、`applied`（已应用曲线 15）。分包仍在组装时，目标响度可先使用首包中的整节目测量值。

扬声器和双耳分别用 `library.can_render_dts_uhd_playback()` 和 `library.can_render_dts_uhd_playback("scene_binaural")` 查询，对应 `capability_report()` 中的 `dts_uhd_playback` 和 `dts_uhd_playback_binaural`。两者均要求 ABI 1.38、`dts_uhd_objects` 和相应的场景渲染能力。ACE 输入还需 `library.can_decode_dts_native_ace()`。旧库上显式启用策略时抛出 `ooa.CapabilityError`。

### DTS-UHD 类型 0 声道床

ABI 1.31 起，`presentation="uhd_objects"` 可以读取声道床。默认的 `uhd_bed_order="strict"` 直接接受单声道，遇到顺序未确定的多声道床时抛出 `ooa.Error`（`unsupported`）。已知编码器采用 TS 103 491 表 7-28 的掩码顺序时，可指定 `uhd_bed_order="mask"`。该约定从最低有效位开始，每对声道左声道在前。以 5.1 为例，声道组掩码 `0x0f` 依次展开为 C、L、R、Ls、Rs、LFE1。表 B-5 为每个扬声器分配一个比特，同一组扬声器对应 `uhd_default_channel_mask=0x3f`。

```python
if library.can_select_dts_uhd_bed_mask_order():
    with library.dts_reader(presentation="uhd_objects", uhd_bed_order="mask") as reader:
        for frame in reader.decode(ooa.read_chunks("bed.dtsuhd")):
            with frame:
                scene = frame.copy()
            for bed in scene.elements:
                if bed.kind == "direct_speakers":
                    for speaker, signal_id in zip(bed.speakers, bed.signal_ids):
                        print(speaker.name, scene.plane(signal_id)[:4])
```

声道床的元素 ID 为 `1 + 256 * object_id`，第 `i` 路信号 ID 为 `65537 + 256 * object_id + i`，从 0 开始计数。各声道平面已应用对象线性增益，原始 XLL 波形仍可独立读取。应按 `bed.speakers` 与 `bed.signal_ids` 的对应关系取样。`reset()` 和 `clone()` 保留所选顺序。

`library.can_select_dts_uhd_bed_mask_order()` 对应 `capability_report()["dts_uhd_bed_mask_order"]`。旧库显式请求掩码顺序时抛出 `ooa.CapabilityError`。其他读取模式下指定 `"mask"` 或传入未知顺序时抛出 `ValueError`。

### DTS-UHD 类型 4 Ambisonics 声场

ABI 1.30 起，`presentation="uhd_objects"` 会自动将受支持的类型 4 声场交付为 `kind="hoa"` 的元素。`library.can_decode_dts_uhd_hoa()` 查询 `OOA_CAP_DTS_UHD_OBJECTS` 的 `OOA_DTS_UHD_HOA` 标志，结果与 `library.capability_report()["dts_uhd_hoa"]` 一致。旧库返回 `False`。

每个元素的 `hoa_components` 与 `signal_ids` 一一对应。`HoaComponent.acn` 由球谐函数的阶 `n` 和度 `m` 计算，公式为 `n * (n + 1) + m`。归一化方式为 `"sn3d"`。元素 ID 为 `1 + 256 * object_id`，对应 ACN 分量的信号 ID 为 `65537 + 256 * object_id + acn`。

支持 AmbiX、水平与完整 B 格式、显式适配矩阵及混合阶声场。B 格式的 W 分量按 TS 103 491 表 5-1 的常量乘以 `62725 / 32768`。输出保留完整阶数的所有 ACN 分量，适配矩阵中的空行对应全零平面。ABI 1.31 起，特定目标布局可使用[渲染例外矩阵](#按布局替换混音)。

原始 XLL 平面保留输入波形。HOA 元素绑定的 PCM 平面已应用适配矩阵和对象线性增益。导出 AmbiX 时，依次读取元素绑定的 ACN 分量即可。渲染到扬声器或双耳时，将整个场景交给[通用渲染器](rendering.md#hoa)，呈现缩放由渲染器处理。

```python
if library.can_decode_dts_uhd_hoa():
    with library.dts_reader(presentation="uhd_objects") as reader:
        for frame in reader.decode(ooa.read_chunks("hoa.dtsuhd")):
            with frame:
                scene = frame.copy()
            for element in scene.elements:
                if element.kind == "hoa":
                    for component, signal_id in zip(element.hoa_components, element.signal_ids):
                        print(component.acn, scene.plane(signal_id)[:4])
```

### DTS-UHD XLL 峰值码率缓冲

峰值码率平滑（PBR）允许一个物理访问单元（AU）提前传送后续帧的部分 XLL 音频。对象元数据仍对应当前帧。`presentation="uhd_objects"` 自动处理分包和预取，`input_mode="access_unit"` 每次接收一个完整的物理 AU。用 `library.can_decode_dts_uhd_pbr()` 或 `library.capability_report()["dts_uhd_pbr"]` 查询支持，要求 ABI 1.39 及 `dts_uhd_objects`。

```python
if library.can_decode_dts_uhd_pbr():
    with library.dts_reader(presentation="uhd_objects") as reader:
        for frame in reader.decode(ooa.read_chunks("input.dtsuhd")):
            with frame:
                info = frame.info()
                pbr = frame.dts_info().uhd_pbr
                if pbr is not None:
                    print(info.start_sample, info.sample_count, pbr.muted, pbr.buffered_bytes)
```

| `ooa.dts.DtsUhdPbr` 字段 | 含义 |
| --- | --- |
| `sync_present`、`sync_offset_bytes` | 本次传输是否标记 XLL 同步字及其相对音频负载起点的字节偏移。无标记时偏移为 `None`，0 表示在负载开头 |
| `initial_delay_frames` | 本次标记声明的起始等待帧数，缺少标记时为 `None`。连续播放中再次遇到标记时维持当前时钟 |
| `buffer_bytes` | 首个标记声明的缓冲容量，单位为字节。容量未知时为 `None` |
| `payload_bytes`、`buffered_bytes` | 当前 AU 实际传输的音频字节数和交付后留给后续帧的字节数。整个物理 AU 的大小见 `DtsInfo.access_unit_bytes` |
| `muted` | 等待首个可解码 XLL 帧时为 `True`。独立 XLL 呈现的起始静音另见 `DtsInfo.xll_muted` |

等待期间，每个物理 AU 仍交付一个占用完整时间区间的空场景。对象属性、活动 ID 和呈现信息保留，`base_decoded` 与 `scene_bound` 均为 0。此时 `frame.copy()` 的波形、元素、更新均为空。宿主应按 `info.sample_count` 推进时钟，连续渲染时也要提交这些帧。首个标记声明等待 N 帧时，从标记所在 AU 起计入 N 个静音区间，此前尚未收到标记的区间另计。

`reader.clone(epoch)` 复制待解码音频和初始等待进度，`reset()` 清空两者。等待结束前调用 `finish()` 或读到文件末尾会抛出 `ooa.Error`（`truncated`）。已开始播放时，末尾剩余的预取字节不会延长时间线。

### DTS-UHD 点对象与组选择

ABI 1.11 起，`uhd_xll` 帧返回两组 ID。可以先按默认选择读取 `available_ids`，再将所需 ID 传给新读取器的 `object_ids`。

DTS-UHD 的点对象以 `kind="object"` 出现在 `elements` 中，每个元素按 `signal_ids` 绑定波形。`updates` 给出绝对样本位置、笛卡尔坐标与线性增益。目标位置和增益在每个更新区间内保持恒定。PCM 保留解码波形，渲染器应用一次对象增益，并按 `Element.gain_smoothing` 逐样本平滑各扬声器增益。预测帧省略平滑参数时，沿用同一对象的上一值。

每个更新区间跨越帧目录时钟的 512 个周期。`start_sample`、`sample_count` 和位置更新都以实际输出 PCM 的采样率计数。

| `frame.info().sample_rate`（Hz） | XLL 频带数 | 每个更新区间的样本数 | 单帧最多样本数 |
| --- | --- | --- | --- |
| 32,000、44,100、48,000 | 1 | 512 | 4,096 |
| 64,000、88,200、96,000 | 1 | 1,024 | 8,192 |
| 128,000、176,400、192,000 | 2 | 2,048 | 16,384 |

`dts_uhd_objects` 表示已构建对象解码器，具体采样率和频带组合以实际解码结果为准。双频带 XLL 沿用 `presentation="uhd_objects"`，每条波形在 `frame.copy().plane(signal_id)` 中已经合成为全采样率 PCM。给扬声器渲染器传入 `sample_rate=frame.info().sample_rate`。[双耳输出](#双耳输出)要求 48 kHz，直接传入高采样率帧会返回 `invalid_argument`。

ABI 1.33 起，类型 6 和 7 的点对象可以携带[按布局生效的混音矩阵](#按布局替换混音)。`updates` 仍保留位置和增益，供其他布局使用。类型 6 的每个声源各自携带一行系数。类型 7 的多个点共用一条波形，首个槽位负责这条波形的整行系数，即使该槽位当前的空间增益为零。其他槽位保存同一组候选布局，`terms` 为空。复制场景时应保留这些空行，确保命中矩阵时共享波形只计入一次。

ABI 1.34 起，`Element.point_controls` 可携带[扬声器吸附、排除和声源扩散](#物理点空间控制)。ABI 1.35 起，`Element.point_geometry` 另行保存[参考屏幕和径向范围](#参考屏幕和径向范围)。读取器沿用 `presentation="uhd_objects"`。位置更新使用单位方向向量，即使声源半径为零，也可从该向量读取原始方向。

`object_ids=None` 沿用码流默认选择。使用 `presentation="uhd_objects"` 时，可传入 1 至 32 个互异的码流 ID，例如 `library.dts_reader(presentation="uhd_objects", object_ids=[7, 11])`。ID 为 0 至 255 的整数，224 至 255 表示[对象组](formats/dts-uhd-objects.md#对象组)。类型错误（含 `bool`）抛出 `TypeError`，空列表、重复 ID、越界或呈现模式不匹配抛出 `ValueError`。在支持 DTS-UHD 的 ABI 1.8 至 1.10 库上显式选择对象时，封装抛出 `ooa.Error`（`unsupported`）。

读取器在创建时复制选择，`reset()` 和 `clone()` 均保留它。每帧先仅启用所选 ID，再按码流规则展开活动组。组掩码的 0 位也会关闭直接选中的成员。当前帧缺席的 ID 对该帧没有贡献。多个活动对象可以共享同一 PCM 平面，各自使用独立的位置和增益。

类型 7 的各点拥有独立的 `Element.id` 和运动轨迹，共享同一个信号 ID。通过 `scene.plane(element.signal_ids[0])` 可取得共用的 PCM 平面。已登记的点暂时停用时保留元素，目标增益为零。恢复时按点索引继承位置及参数标志。对象开始后首次出现的索引由 [`uhd_new_points`](#类型-7-的新增点初始化) 控制。

```python
with library.dts_reader(presentation="uhd_objects") as reader:
    for frame in reader.decode(ooa.read_chunks("objects.dtsuhd")):
        with frame:
            info = frame.dts_info()
            print(info.available_ids, info.active_ids)
            scene = frame.copy()
        for element in scene.elements:
            print(element.id, element.signal_ids, element.gain_smoothing)
        for update in scene.updates:
            print(update.element_id, update.begin_sample, update.first.position, update.first.gain)
```

#### 类型 7 的点索引位宽

`uhd_source_index` 决定如何读取[多点对象](formats/dts-uhd-objects.md#单声道多点对象)的位置索引。`n` 是本次位置更新列出的点数。两种位宽只在 `n` 为 1、2、4、8、16、32 时有差别，例如两个点的索引可占 1 位或 2 位。

| `uhd_source_index` | 读取规则 |
| --- | --- |
| `"auto"`（默认） | 在每个同步区间内自动判定。两种解释都成立时抛出 `ooa.Error`（`unsupported`），诊断消息为 `unsupported_dts_uhd_source_index_width` |
| `"last_index"` | 按 `(n - 1).bit_length()` 读取。只有一个点时索引占 0 位 |
| `"count"` | 按 `n.bit_length()` 读取。只有一个点时索引占 1 位 |

已知编码器的位宽规则时，可在 `presentation="uhd_objects"` 下显式指定。两种规则都能读通的码流可能得到不同的空间位置。`reset()` 和 `clone()` 会保留显式规则与对象选择。

```python
if library.can_select_dts_uhd_source_index("last_index"):
    with library.dts_reader(presentation="uhd_objects", object_ids=[7],
                            uhd_source_index="last_index") as reader:
        for frame in reader.decode(ooa.read_chunks("objects.dtsuhd")):
            with frame:
                print([u.first.position for u in frame.copy().updates])
```

ABI 1.26 起，`library.can_select_dts_uhd_source_index("last_index")` 和 `library.can_select_dts_uhd_source_index("count")` 可分别查询两种规则。无参数调用与 `library.capability_report()["dts_uhd_source_index"]` 一致，两种均支持时返回 `True`。旧版 DTS-UHD 库仍可使用 `"auto"`，显式指定会抛出 `ooa.CapabilityError`（`feature="dts_uhd_source_index"`）。无效规则或在其他呈现中显式指定规则会抛出 `ValueError`。

#### 类型 7 的新增点初始化

`uhd_new_points` 决定类型 7 对象在首次位置更新后如何登记新索引。默认保留严格模式。ABI 1.29 起，已知编码器约定时可显式选择另两种读法。两者消耗的比特数不同，选错可能影响后续点的位置和元数据。

| `uhd_new_points` | 新索引的首次位置 |
| --- | --- |
| `"strict"`（默认） | 对象开始时登记全部点，后续新增索引会抛出 `ooa.Error`（`unsupported`） |
| `"object_defaults"` | 读取索引后直接采用单位半径、正前方 `(0, 1, 0)`，位置字段占 0 位。需要显式声源标签的复合对象无法使用此约定 |
| `"point_start"` | 每个新索引单独读取半径、方位角和仰角的存在标志及相应初值 |

若新点在 AU 中途出现，场景从该 AU 的起始样本就保留此元素。首次出现之前的位置取该点的首个已知方向，目标增益为零。启用增益平滑的新点还会设置 `Element.reset_gain_history`，防止复用同一元素 ID 时带入先前的增益。例如在 48 kHz 的 1,024 样本 AU 中，新点从第二次位置更新开始发声，前 512 个样本内该点保持静音。已登记的点暂时停用后再恢复，仍沿用其平滑历史。

```python
if library.can_select_dts_uhd_new_points("point_start"):
    with library.dts_reader(presentation="uhd_objects", uhd_new_points="point_start") as reader:
        for frame in reader.decode(ooa.read_chunks("new-points-start.dtsuhd")):
            with frame:
                scene = frame.copy()
            for u in scene.updates:
                print(u.element_id, u.begin_sample, u.first.position, u.first.gain)
```

`library.can_select_dts_uhd_new_points(mode)` 可分别查询 `"object_defaults"` 和 `"point_start"`。无参数调用与 `library.capability_report()["dts_uhd_new_points"]` 一致，两种约定都支持时返回 `True`。旧版 DTS-UHD 库保留 `"strict"`，请求新约定会抛出 `ooa.CapabilityError`（`feature="dts_uhd_new_points"`）。无效约定或在其他呈现中请求新约定会抛出 `ValueError`。

该选项可与索引位宽、呈现缩放、AP 或对象选择组合。`reset()` 保留约定并清空历史，`clone()` 同时保留约定和已登记点的历史。

#### DTS-UHD 呈现缩放

`uhd_scale` 控制 `presentation="uhd_objects"` 如何解释同步帧内的显式缩放表。预测帧继承该表，下一同步帧重新声明。默认的 `"strict"` 遇到显式表会抛出 `ooa.Error`（`unsupported`）。码流省略整张表时，三种模式均保留原有增益。

ABI 1.27 起可按编码器使用的[缩放规则](formats/dts-uhd-objects.md)选择映射。若传输码值为 `n`，`"table_25"` 对应 `n - 25` dB，`"text_19"` 对应 `n - 19` dB。相同码值的增益相差 6 dB。按对象跨 AP 选择时，在当前含所选 ID 且带显式缩放表的 AP 中，采用原始编号最高者的表。

```python
if library.can_select_dts_uhd_presentation_scale("table_25"):
    with library.dts_reader(presentation="uhd_objects", uhd_scale="table_25") as reader:
        for frame in reader.decode(ooa.read_chunks("objects.dtsuhd")):
            with frame:
                meta, scene = frame.dts_info(), frame.copy()
            print(meta.uhd_scale_codes, scene.output_gains)
```

`frame.dts_info()` 保留原始码值。`frame.copy().output_gains` 给出 2、5、7、11 个全频声道档对应的线性倍数，按 `10 ** (dB / 20)` 计算。缺项沿用最近的更大档位，更大档位都缺失时取 1。例如仅 5 声道档有码值 25，使用 `"text_19"` 时，2 和 5 声道档均为 +6 dB，7 和 11 声道档均为 0 dB。没有显式表时，`output_gains` 为空元组。

`library.can_select_dts_uhd_presentation_scale()` 与 `library.capability_report()["dts_uhd_presentation_scale"]` 在两种映射都可用时返回 `True`。传入 `"table_25"` 或 `"text_19"` 可单独查询。旧版 DTS-UHD 库接受默认模式，显式请求映射会抛出 `ooa.CapabilityError`（`feature="dts_uhd_presentation_scale"`）。

### DTS 分块读取与重置

`decode(chunks)` 自动重投剩余字节并排空到 `ooa.END`。手动调用 `push(data)` 时，返回值为 `(consumed, frame)`。需要更多输入时 `frame` 为 `None`，否则调用方接收一帧并继续提交自 `consumed` 起的剩余字节。输入结束后反复调用 `finish()`，逐帧取出剩余输出，直到返回 `ooa.END`。

码流错误会抛出 `ooa.Error`，其 `diagnostic` 给出阶段与可用的源位置。遇到错误或跳转后，调用 `reset(epoch=…, start_sample=…, source_byte_offset=…)` 清空历史，从可独立解码的位置重新输入。输入模式和呈现选择保持不变。缺省 epoch 按 uint64 递增，起始样本（int64）和字节偏移（uint64）缺省为 0。

### DTS 声道预卷

流首的完整 XLL 帧可直接从零历史合成 Core 残差。跳转或恢复跨包缓冲时，在创建读取器或 `reset()` 后按顺序调用 `reader.preroll(access_unit)`，逐个提交目标之前的 AU。自动模式建立高度绑定后，或 `"hd_mode1_v1"`、`"hd_objects_v1"` 建立对象绑定后，切换 XLL 流 ID 需重置读取器。

DTS-HD 对象帧的 `hd_static_fields` 只描述本 AU 是否提供静态映射。即使该字段为 `True`，解码仍可能依赖先前的 Core 采样和对象逆折叠增益。为复现连续解码的 PCM，含 Core 残差的序列可能需要从流起点预卷。

Core、DTS-HD、Express 与 ACE 呈现均可显式预卷。原生 Core 解码器在每个完整 Core 帧更新滤波器历史，包括主 XLL 全部声道独立编码的 AU。原生 Express 读取器通过预卷建立 LBR 合成历史。两种输入模式下，每次预卷都需要一个完整 AU，接受 `bytes`、`bytearray` 或连续的 `memoryview`。调用成功返回 `None`，随后可以复用输入缓冲区。首次常规输入从 AU 0 开始，使用创建或重置时指定的 `epoch`、`start_sample` 和 `source_byte_offset`。

```python
def decode_target(library, earlier_units, target, start_sample, byte_offset):
    with library.dts_reader(input_mode="access_unit", start_sample=start_sample,
                            source_byte_offset=byte_offset) as reader:
        for unit in earlier_units:
            reader.preroll(unit)
        frame, = reader.decode([target])
        with frame:
            return frame.copy()
```

首次 `push()` 接收字节后（包括部分 AU）或调用 `finish()` 后，再预卷会抛出 `ooa.Error`（`invalid_state`）。ABI 1.12 之前的库返回 `abi_mismatch`。遇到预卷码流错误时，先调用 `reset()` 再输入。异常的 `diagnostic` 保留阶段与 epoch，`byte`、`sample`、`access_unit` 均为 `None`。

### DTS-UHD 对象预卷

从 ABI 1.39 起，创建读取器时指定 `presentation="uhd_objects"` 即可沿用上述方法。预卷从同步 AU 开始，逐个提交目标之前的物理包，建立对象预测和 [XLL 预取](#dts-uhd-xll-峰值码率缓冲)。读取器可在预卷中途克隆。ABI 1.12 至 1.38 返回 `unsupported`。要保留动态范围、增益平滑和双耳滤波的历史，需[同时复制渲染器](#从同一帧继续解码与渲染)。

### 从同一帧继续解码与渲染

使用 `reader.clone(epoch)` 前，按呈现查询[快照能力](#原生-corexllhra-与-express)。`"auto"`、`"compatibility_bed"`、`"hd_mode1_v1"` 和 `"hd_objects_v1"` 使用 `library.can_clone("dts_decode")`，`"native_auto_v1"` 使用 `library.can_clone_dts_native_auto()`，`"uhd_objects"` 使用 `library.can_clone("dts_uhd_objects")`。

副本使用指定的 uint64 epoch，保留输入模式、预测历史、已接收的部分 AU、字节位置、AU 序号和样本时钟。原生 Core 读取器还保留滤波器、XLL 映射和对象逆折叠历史。预卷期间创建的副本可继续提交预卷 AU。配套的通用场景渲染器应在处理完同一帧后调用 `renderer.clone(epoch)`。两个副本各自拥有原生句柄，原实例随后可以独立推进、重置或关闭。克隆在工作线程串行执行，时机为开始排空之前、实例仍可正常接收输入时。

以下示例从 48 kHz 文件中读取一帧，在新的 epoch 继续渲染其余帧。两个读取器各自记录当前块的进度，后续文件分块交给副本读取。

```python
chunks = ooa.read_chunks("objects.dtsuhd")
with library.dts_reader(presentation="uhd_objects") as reader, library.renderer("5.1", sample_rate=48000) as renderer:
    frames = reader.decode(chunks)
    with next(frames) as first:
        renderer.process(first)
    with reader.clone(2) as branch, renderer.clone(2) as output:
        for frame in branch.decode(chunks):
            with frame:
                block = output.process(frame)
                print(block.start_sample, block.sample_count)
```

`decode(chunks)` 暂停时，副本保留当前块中尚未提交给库的字节。后续迭代器由调用方提供。若两个读取器都要继续，应分别提供从下一块开始的输入。每个读取器同时只允许一个活动的 `decode()` 迭代器。`reset()` 和 `close()` 会丢弃当前块并结束旧迭代器。

手动调用 `push(data)` 时，`data[consumed:]` 仍归调用方，克隆后应分别重投。若副本先从 `decode()` 保留的块尾交付了一帧，本次 `push(data)` 返回 `(0, frame)`，下一次应重新提交完整的 `data`。

## ADM/BW64 读取

`library.adm_reader(source, *, programme=None, epoch=0, complementary_objects=(), xml_carrier=None, transport_id=None, matrix_variables=None, matrix_fir=False, object_controls=None)` 经 libooa 的 ADM C 读取器（ABI 1.4，需要 `adm_read` 能力，缺少时抛出 `CapabilityError`）打开一个 ADM/BW64 来源，返回 `ooa.adm.AdmReader`。`source` 可以是路径、bytes 类对象或带 `seek()`／`read()` 的二进制文件；路径由读取器打开并在 `close()` 时关闭，传入的文件对象归调用方所有，读取器关闭后仍保持打开。`programme` 为 `audioProgrammeID` 字符串，缺省时由读取器选择数值最小的节目，没有节目时读取根对象。`complementary_objects` 为各互补对象组至多选择一个 `audioObjectID`，代替组的默认成员；成员选择需要 SDK 的函数表包含 `adm_complementary_group`。缺少此入口时，显式选择抛出 `ooa.Error`（`abi_mismatch`），默认选择仍可使用。成员不属于所选呈现的互补组时抛出 `ooa.Error`（`invalid_argument`）。

```python
with library.adm_reader("input.wav", programme="APR_1001") as reader:
    meta = reader.metadata                       # ooa.adm.AdmMetadata
    print(meta.readable_frames, [p.id for p in meta.programmes])
    for frame in reader:                         # ooa.scene.SceneFrame，读到可读长度为止
        print(frame.start_sample, frame.sample_count, frame.signal_ids)
    reader.seek(48000, epoch=2)                  # 新 epoch 下从该样本继续读取
```

`metadata` 在打开时复制：profile、采样率、声道数、位深（容器字宽）、`sample_format`（`integer` 或 `float`）与 `valid_bits_per_sample`、AXML 声明的版本、源帧数、节目声明的帧数、实际可读帧数、全部 `AdmProgramme`（ID、名称、原始起止时间）、所选节目、XML 字节，以及所选节目每个元素的 `AdmBinding`：元素与信号 ID、content、channel、TrackUID、对象路径（ID 与同一引用的出现序号）及各对象在该路径生效的 alternativeValueSet（`alternative_value_sets`，没有时为 None）、pack 路径、pack 实例与槽、物理轨号（与 CHNA 相同，从 1 开始）和 CHNA 行（从 0 开始），静音槽的 TrackUID、轨号与 CHNA 行为 `None`；`complementary_groups` 列出呈现到达的互补对象组（`AdmComplementaryGroup`：成员，默认在前，与实际呈现的成员）。

`read(max_frames=4096)` 返回下一个 `SceneFrame`，读到可读长度后返回 `None`；读取器也可直接迭代。帧在 Python 中拥有全部数据：`planes`（每个信号一个 `array('f')`，`plane(signal_id)` 按 ID 取用）、`signal_ids`、`start_sample`、`sample_count`（对象之间的间隙帧没有信号平面，仍有样本数）、`epoch` 与 `codec_valid`；`elements` 给出元素 ID、类型（`object`、`adm_direct_speaker` 等）、信号与扬声器，ADM DirectSpeakers 另有 `adm_direct_speaker`：位置、线性增益、位置范围、频率、common pack ID 与原序标签，Cartesian 块的 `cartesian` 为 (X, Y, Z)，增益渐变的 `gain_ramp` 为 `GainRamp`（起止样本、精确时刻与起始增益），`screen_edge_lock` 为（None、`"left"` 或 `"right"`，None、`"top"` 或 `"bottom"`），IAMF 对象与声道床另有 `iamf_gains`：每条增益轨一个 `IamfGainSubblock`（起止样本与 dB 曲线 `IamfCurve`）元组；`updates` 给出运动的类型（`adm_polar`、`adm_cartesian`、`iamf_motion` 等，`adm_cartesian` 端点为 X/Y/Z，`iamf_motion` 的 `iamf_position` 为 `IamfPosition`：坐标系与三条 `IamfCurve`，首末端点为其起止值）、激活方式、整数样本端点、首末端点（ADM 端点另有 `extent`：width、height、depth，polar 端点的 `channel_lock`：`ChannelLock(max_distance)` 或 None，`divergence`：值与 azimuth range，`zone_exclusion`：`PolarZone`／`CartesianZone` 元组，`screen_ref`：屏幕相关位置的参考屏幕 `PolarScreen`／`CartesianScreen` 或 None，与 DirectSpeakers 相同形式的 `screen_edge_lock`，以及 ADM 端点的 `diffuse`），以及 `begin_time`／`end_time`：整数端点减去 ADM 运动的分数后的精确时刻（`fractions.Fraction`）。`seek(sample, epoch=None)` 移到节目内的样本（可到可读终点），缺省 epoch 为当前加一；失败时位置与 epoch 不变。`position` 为下一个待交付的样本。

打开、读取与跳转失败抛出 `ooa.Error`，其 `diagnostic` 给出 `stage`（`container`、`xml`、`binding`、`timeline`、`reader`）、状态名、字节偏移、XML 行列、CHNA 行与消息；文件对象读取时抛出的异常作为 `__cause__` 保留，读取器报告 `io_error`。帧与元数据在读取器关闭、被回收或库对象释放后仍然有效；关闭后再读取抛出 `ClosedError`。

复制 ADM polar 端点参数时，以库交付的参数结构长度为准。较早的 ABI 1.5 库可交付仅带 `channel_lock` 的参数，保留其锁定及距离设置。缺省 `divergence` 为 `(0.0, 0.0)`，`zone_exclusion` 为空元组，`screen_ref` 为 `None`，两个屏幕边缘锁定各为 `None`。启用 `screen_ref` 时，缺省参考屏幕为 BS.2076 的默认 `PolarScreen()`。

### ADM 对象控制

`library.can_read_adm_object_controls()` 与 `library.capability_report()["adm_object_controls"]` 查询 ABI 1.117 的对象控制能力。`adm_reader`、`adm_multi_reader` 和 `adm_serial_reader` 都接受 `object_controls`。省略或传 `None` 使用作者设定。较早的库可照常读取，显式请求对象控制时抛出 `ooa.CapabilityError`。

每个 `audioObjectID` 对应一组参数。下面的示例假设所选节目允许调节 `AO_1001` 的增益、静音和方位角。

```python
controls = {"AO_1001": {"gain": 0.5, "mute": False, "azimuth": -15}}
with library.adm_reader("input.wav", object_controls=controls) as reader:
    for binding in reader.metadata.bindings:
        for obj, avs, ranges in zip(binding.object_path, binding.alternative_value_sets, binding.object_controls):
            for item in ranges:
                print(obj, avs, item.parameter, item.value, item.minimum, item.maximum)
```

| 参数 | 取值 |
|---|---|
| `gain` | 非负线性振幅，1 为单位增益 |
| `mute` | 布尔值，`True` 为静音 |
| `azimuth`、`elevation` | 极坐标方位角和仰角偏移，单位为度 |
| `distance` | 极坐标距离偏移，与块的距离使用同一单位 |
| `x`、`y`、`z` | 笛卡尔坐标偏移，与块的 X、Y、Z 使用同一单位 |

数值须为有限实数。每条对象路径先选用生效的 `alternativeValueSet`，再以宿主设置替换对应参数，按该路径允许的范围截取。路径上各级增益与块增益相乘，位置偏移相加。坐标系须与对象块一致。`frame.planes` 保留源信号，渲染器根据场景端点交付调整后的 PCM。

`binding.object_controls` 按 `object_path` 的顺序复制每一级的 `AdmControlRange` 元组，列出已开放的参数。`value` 表示当前对象经范围限制后的值，先于祖先和块的合成。无界端点以正负无穷表示。旧库缺少范围字段时，外层元组为空。静态 ADM 中，所选呈现没有可用对象或参数时抛出 `ooa.Error`（`invalid_argument`）。SXML 与 S-ADM 逐快照应用当时开放的控制。

### Direct Matrix 与 HOA 近场补偿

`library.can_read_adm_matrix()` 查询 ABI 1.54 的矩阵绑定能力。`binding.channel_id` 标识输出扬声器声道，`binding.matrix_channel_id` 标识矩阵行。计算输出可从 `binding.matrix_terms` 逐项读取 `channel_id`、`track_uid`、`physical_track`、`chna_row`、`transport_id`、`transport_track` 和 `gain`。已预混的输入直接保留源轨，系数元组为空。

`library.can_read_adm_matrix_chain()` 查询 ABI 1.56 的[矩阵链](formats/adm-bw64.md#编码与解码矩阵链)。`binding.matrix_encode_pack_id` 给出编码 pack。原始输入通过静态编码级时，`term.encoding` 提供中间声道、解码项下标、两级增益和各自延迟。`term.delay_samples` 已合计两级延迟。单级输入的 `term.encoding` 为 `None`。

`library.can_read_adm_matrix_controls()` 查询 ABI 1.58 的[矩阵变量和极性](formats/adm-bw64.md#矩阵变量和极性)。`adm_reader`、`adm_multi_reader` 和 `adm_serial_reader` 都接受 `matrix_variables`。默认 `None` 保持参考渲染范围。传 `{}` 允许显式的整数半周相移，传名称到实数或十进制字符串的映射可绑定系数。精确的毫秒延迟建议传十进制字符串。

```python
values = {"g": 0.5, "ph": 180, "lag": "0.03125"}
with library.adm_reader("input.wav", matrix_variables=values) as reader:
    frame = reader.read(1024)
```

`library.can_read_adm_matrix_fir()` 查询 ABI 1.59 的[文件矩阵相移](formats/adm-bw64.md#文件矩阵相移)。文件和多文件读取器可传 `matrix_fir=True`，常量相位可直接使用，`matrix_variables` 用于绑定变量。`term.phase_degrees` 返回已拆分极性后的余角，静态与时变双级链都通过 `binding.matrix_buses` 交付中间声道。

```python
with library.adm_reader("scene.wav", matrix_fir=True, matrix_variables={"ph": 37.25}) as reader:
    reader.seek(48000)
    frame = reader.read(1024)
```

`library.can_read_adm_matrix_dynamic()` 查询 ABI 1.57 的双级时序。若 `term.bus_index is not None`，用 `bus = binding.matrix_buses[term.bus_index]` 查找编码声道。`bus.channel_id` 给出身份，`bus.matrix_terms` 和 `bus.matrix_blocks` 给出编码输入与块时序。此时外层的 `term.delay_samples` 仅表示解码延迟。每份快照独立编号。

`library.can_render_adm_allocentric()` 和 `library.can_render_adm_allocentric("scene_binaural")` 分别查询扬声器和双耳可用性。创建时传 `library.renderer("7.1.4", sample_rate=48000, adm_cartesian="allocentric")` 为 Cartesian 对象选用扬声器立方体。默认 `adm_cartesian="polar"` 保持原有转换。ABI 1.57 可用 `library.can_render_adm_allocentric_direct()` 或 `library.can_render_adm_allocentric_direct("scene_binaural")` 查询原生 DirectSpeakers。`adm_cartesian="direct"` 仅对 DirectSpeakers 生效，`"all"` 同时启用两项。`x_min` 到 `z_max` 六个可选边界以 `None` 表示省略。

`library.can_read_adm_matrix_timing()` 查询 ABI 1.55 的矩阵时序。`binding.matrix_blocks` 为空时使用静态绑定。每个定时块的 `begin_sample - begin_fraction` 给出精确起点，插值终点与块结束采用同一表示。`binding.matrix_terms[block.first_term:block.first_term + block.term_count]` 选择块内输入。`delay_samples`、`start_coefficient_gain` 和 `coefficient_gain` 分别给出输入延迟及两端的系数，旧库未提供这些值时为 `None`。读取器已将[两级增益与延迟](formats/adm-bw64.md#direct-matrix)应用于 PCM。

`element.hoa_nfc_ref_dist` 给出 HOA 制作半径。`library.can_render_hoa_nfc()` 查询扬声器渲染支持，传 `"scene_binaural"` 查询双耳支持。下例使用等距 2 米的 5.1.4 扬声器。

```python
with library.adm_reader("field.wav") as reader, library.renderer(
        "5.1.4", sample_rate=reader.metadata.sample_rate, hoa_playback_distance_m=2.0) as renderer:
    for frame in reader:
        consume(renderer.process(frame))
```

参考半径为正时需要显式播放半径。两端的距离域、增益与分块历史见[近场补偿](rendering.md#hoa-近场补偿)。

### HOA 分量

每个 `kind == "hoa"` 的场景元素带有 `hoa_normalization`。用 `zip(element.signal_ids, element.hoa_components)` 逐项取得信号 ID 及分量的 `order`、`degree`、`acn` 和线性幅值 `gain`。`HoaComponent.gain` 默认为 1，0 表示分量输入静音。ABI 1.117 在近场滤波之前应用分量增益。向较早的核心传递非单位增益会抛出 `ooa.CapabilityError("hoa_component_gain")`。`reader.current_metadata.bindings` 按槽位保留来源，多个槽可以共享 `element_id`。见[静态 HOA 输入范围](formats/adm-bw64.md#静态-hoa-声场)。

### BXML 与 SXML 文件

`library.can_read_adm_sxml()` 查询 ABI 1.51 的文件读取能力，`library.can_read_adm_xml_gzip()` 查询 gzip。两者对应 `capability_report()` 的 `adm_sxml`、`adm_xml_gzip`。两类文件都使用 `library.adm_reader()`。默认按 AXML、BXML、SXML、单独 CHNA 的顺序选择。参数 `xml_carrier` 可以指定 `"axml"`、`"bxml"` 或 `"sxml"`，适用于同一文件携带多份独立描述的情况。

`reader.metadata` 保留打开时的快照。`reader.current_metadata` 取得最近一次成功读取或定位后的快照。SXML 的 `axml` 是累积场景，`serial_document` 是完成该帧的子文档序号，`serial_documents` 是文件内的子文档总数。BXML 的 `axml` 为解压后的 XML 字节。`xml_carrier` 可为 `"axml"`、`"bxml"`、`"sxml"` 或逐帧输入的 `"serial"`，只有 CHNA 或加载旧版库时为 `None`。`xml_compressed` 标记 gzip。

```python
with library.adm_reader("programme.wav", xml_carrier="sxml") as reader:
    for frame in reader:
        meta = reader.current_metadata
        print(frame.start_sample, meta.xml_carrier, meta.serial_document)
```

### 传输映射

对大型文件可以直接传路径或可定位的二进制流。不可变的 `bytes` 在读取期间由 Python 封装持有，`bytearray` 和 `memoryview` 在打开时复制为快照。关闭读取器会释放它持有的输入缓冲区。

`library.can_read_adm_transports()` 查询 ABI 1.52 文件映射能力，对应 `capability_report()["adm_transports"]`。`library.adm_transports(source)` 返回首个 SXML 帧声明的 `AdmTransport` 元组。每项提供 `id`、可选的 `name`、`track_count` 和 `uid_count`。如果同一文件也包含静态场景，传入 `transport_id` 会选用 SXML。

```python
for interface in library.adm_transports("recording.wav"):
    print(interface.id, interface.name, interface.track_count, interface.uid_count)

with library.adm_reader("recording.wav", transport_id="TP_0002", programme="APR_1001") as reader:
    print(reader.metadata.transport_id)
    for binding in reader.metadata.bindings:
        print(binding.track_uid, binding.physical_track)
```

`current_metadata.transport_id` 跟随实际读取或跳转后的快照。旧版库、静态 ADM 及仅由 CHNA 指定轨道的快照返回 `None`。在缺少该能力的库上尝试枚举或显式选择会抛出 `CapabilityError`。

### 多接口同步输入

`library.can_read_adm_multi_transport()` 对应 `capability_report()["adm_multi_transport"]`，要求 ABI 1.53 的两项读取入口。`adm_multi_reader` 按映射的迭代顺序分配全局轨号。第一个文件提供 SXML，所有文件的第一个样本须对齐。

```python
sources = {"TP_0001": "stage.wav", "TP_0002": "audience.wav"}
with library.adm_multi_reader(sources) as reader:
    for binding in reader.metadata.bindings:
        print(binding.transport_id, binding.transport_track, binding.physical_track)
    for frame in reader:
        consume(frame)
```

逐帧输入指定各接口的声道数。下例的 `left` 与 `right` 为同一起点的单声道 float32 缓冲区，各自覆盖完整区间。实际消费量由最短缓冲区、场景边界及读取上限共同决定。

```python
layout = {"TP_0001": 1, "TP_0002": 1}
with library.adm_serial_reader(sample_rate=48000, transports=layout) as reader:
    for xml, left, right in intervals:
        packet = reader.push(xml)
        offset = 0
        while reader.remaining:
            blocks = {"TP_0001": memoryview(left)[offset:], "TP_0002": memoryview(right)[offset:]}
            frame = reader.read_multi(blocks, epoch=packet.epoch,
                                      start_sample=packet.header.start_sample + offset, max_frames=512)
            consume(frame)
            offset += frame.sample_count
```

多声道接口按 `offset * channels` 切片。`read_multi_native` 返回须由调用方释放的原生帧。单接口使用快照的 `transport_id`。多接口按绑定读取大写接口 ID 与本地轨号，快照级 ID 为 `None`。

## S-ADM 帧读取

`library.adm_serial_reader(*, sample_rate, channels=None, programme=None, transport_id=None, epoch=0, transports=None, matrix_variables=None, matrix_fir=False, matrix_max_delay_samples=0, object_controls=None)` 创建 `ooa.adm.AdmSerialReader`。宿主按[帧序列的同步规则](formats/adm-bw64.md#s-adm-帧序列)提供 XML 文档和对应时段的交错 float32 PCM。每个读取器在同一工作线程上依次调用。容器解包和网络接收由宿主负责。

`library.can_read_adm_serial()` 和 `library.capability_report()["adm_serial_read"]` 要求 ABI 至少为 1.50，并具备 `adm_read` 能力和完整的串行读取函数表。缺少任一条件时，创建读取器抛出 `ooa.CapabilityError`，其 `feature` 为 `"adm_serial_read"`。文件读取器仍按 `adm_read` 查询。

`programme` 按 `audioProgrammeID` 选择节目，默认规则与文件读取器相同。单接口模式中，帧含多个传输映射时用 `transport_id` 选择 `transportTrackFormat`。所选映射中的 `trackID` 从 1 起，依次对应 `channels` 条输入轨。

```python
# intervals 逐项提供一份 XML 和该时段的交错 array('f')。静态段附空数组。
channels = 2
with library.adm_serial_reader(sample_rate=48000, channels=channels, transport_id="TP_0002") as reader:
    for xml, pcm in intervals:
        event = reader.push(xml)
        print(event.status, event.epoch, event.header.start_sample)
        samples = memoryview(pcm)
        offset = 0
        while reader.remaining:
            frame = reader.read(samples[offset:offset + 4096 * channels])
            print(frame.start_sample, frame.sample_count, frame.signal_ids)
            offset += frame.sample_count * channels
```

`push(xml)` 接收一个完整帧或分段的 XML 字符串（编码为 UTF-8）或字节缓冲区，返回 `AdmSerialFrame`。其 `epoch` 对应随后交付的场景帧。`header` 是 `AdmSerialFrameHeader`，保存帧 ID、计数、类型、流 ID、原始时间和时间基准 `time_reference`。节目时钟上的首样本与每轨样本数分别为 `start_sample` 和 `sample_count`。`transport_tracks` 表明本帧是否携带所选传输映射。帧头还提供 `count_to_full`、按原序排列的 `changes`、从 1 起的分段号 `chunk`、段数 `chunk_count`、`count_to_same_chunk` 和 `chunk_elements`。普通帧的 `chunk` 为 `None`。`AdmSerialChange.status` 的取值为 `added`（XML 中的 `new`）、`changed`、`extended`、`expired`。

| `event.status` | 读取方式 |
| --- | --- |
| `presented` | 按当前元数据读取该时段 |
| `resynchronised` | 已恢复完整元数据，按返回的 epoch 和首样本继续 |
| `waiting` | 仍需读完该时段的 PCM，场景帧保留时长，元素和信号平面均为空 |
| `partial` | 已保存静态段，`remaining` 为 0，保留原有元数据，直接提交下一段 |

`read(interleaved)` 接收一维连续的本机 float32 缓冲区，例如 `array('f')`、`ctypes.c_float` 数组或两者的 `memoryview`，长度须为轨数的整数倍。返回的 `SceneFrame` 可能在场景边界或时段末尾提前结束，每轨只消耗 `frame.sample_count` 个样本。可写且对齐的缓冲区在读取期间由库借用，调用方应在返回后再修改内容。只读或未对齐的输入按当前时段的剩余长度和单次 PCM 预算取较小值复制。双轨输入每次最多复制 43,690 个采样时刻的交错数据。`remaining` 是当前时段每轨待读样本数，读完后再次读取返回 `None`。`read_native(interleaved)` 交付可用于渲染的 `NativeFrame`，用 `with` 或 `release()` 释放。

`metadata` 每次访问时复制当前累积的 `AdmMetadata`，等待同步时为 `None`。局部时间块在累积 AXML 中已换算为 `rtime` 和 `duration`。已取得的帧头、元数据和场景副本在下次推帧、重置和关闭后仍然有效。

提前推帧会抛出 `ooa.Error`（`invalid_argument`），可继续读取当前 PCM。文档解析或绑定失败时，异常的 `diagnostic` 包含阶段、消息与可用的错误位置，读取器清空连续状态。`reset()` 还会丢弃未读 PCM 和已保存的分段。随后用完整帧或齐全的分段恢复同步。`close()` 可重复调用，关闭后再次操作读取器会抛出 `ooa.ClosedError`。

### 更新 S-ADM 对象控制

`reader.set_object_controls(object_controls)` 整体替换后续快照使用的[对象控制](#adm-对象控制)。在目标快照的 `push(xml)` 之前调用。已接受的场景和缓冲队列中的输出保留原值，更新失败时沿用上一组设置。传 `{}` 清除宿主设置。

```python
with library.adm_serial_reader(sample_rate=48000, channels=2) as reader:
    for xml, pcm, controls in intervals:
        reader.set_object_controls(controls)
        reader.push(xml)
        offset = 0
        while reader.remaining:
            frame = reader.read(memoryview(pcm)[offset:])
            offset += frame.sample_count * 2
```

### S-ADM 矩阵相移与缓冲读取

`library.can_read_adm_serial_fir()` 和 `library.capability_report()["adm_serial_fir"]` 查询 ABI 1.60 的缓冲读取能力。`matrix_fir=True` 启用矩阵变量和居中 Hilbert FIR 相移近似。滤波器可前瞻后续连续区间的 PCM，输出保留原始时间戳。48 kHz 时单级前瞻 3,599 个样本，编码和解码两级合计前瞻 7,198 个样本。

`matrix_max_delay_samples` 限制每一级矩阵的系数延迟，单位为样本，默认值 0 选用采样率的四分之一（48 kHz 时为 12,000）。非零上限仅用于缓冲模式。

缓冲模式将输入和输出分开。`write(interleaved)` 返回每轨实际接收的样本数。`remaining` 表示当前输入区间每轨还需提交的样本数，降至 0 即可推下一份 XML。若 `remaining` 仍为正且写入返回 0，先取出可用场景，再从相同位置继续写。下例的每份 PCM 覆盖对应的完整区间。

```python
def drain(reader):
    while (item := reader.pull(512)) is not None:
        frame, metadata = item
        consume(frame, metadata)

channels = 6
with library.adm_serial_reader(sample_rate=48000, channels=channels, matrix_fir=True) as reader:
    for xml, pcm in intervals:
        reader.push(xml)
        samples = memoryview(pcm)
        offset = 0
        while reader.remaining:
            count = reader.write(samples[offset:offset + 4096 * channels])
            offset += count * channels
            drain(reader)
    reader.finish()
    drain(reader)
```

多接口用 `write_multi(blocks, *, start_sample, epoch, max_frames=4096)`，输入格式和时钟与 [`read_multi`](#多接口同步输入) 相同。按返回的样本数推进所有接口及 `start_sample`。

`pull(max_frames=4096)` 返回 `(SceneFrame, AdmMetadata)`。第二项是输出所属区间的快照，等待同步的场景对应 `None`。`reader.metadata` 始终跟随输入。`pull_native()` 接受相同参数，第一项为需用 `with` 或 `release()` 释放的 `NativeFrame`，第二项仍为 Python 副本。原生交付成功后，若 Python 复制帧或快照时发生异常，封装会释放原生引用，下一次取帧从已交付区间的末尾继续。

`pull()` 返回 `None` 表示需要更多输入。最后一个区间写完后调用 `finish()`，继续取帧至 `None` 即排空。再次输入前调用 `reset()`，这也会丢弃尚未交付的输出和滤波历史。

## IAMF 与 OAR

`target` 与 `OarRenderer` 共用目标名称。扬声器目标按 IAMF sound_system 选层（ABI 1.5）。使用 `target="binaural"` 前，调用 `library.can_decode_iamf_headphone_layers()`（ABI 1.130）确认支持。耳机模式 0 优先选择立体声层，模式 1 和 2 选择最高层。`reset()` 开始新一代读取时需重新传入目标，省略时选择最高层。

`library.iamf_reader(presentation=None, epoch=0, start_sample=0, target=None)` 创建 `ooa.iamf.IamfReader`（ABI 1.3，需要 `iamf_decode` 能力）。`presentation` 为 `mix_presentation_id`，缺省选码流中的第一个；`start_sample` 是首个推入时间单元的媒体样本，含预滚动。`push(data)` 返回接受的字节数，少于输入长度表示已有一帧待取：先 `receive()`，再推入其余字节；`receive()` 返回 `IamfFrame`、需要更多输入时返回 `None`、`finish()` 之后取尽时返回 `ooa.END`；`decode(chunks)` 按这一规则推入全部分块并逐帧产出。`reset(presentation=…, epoch=…, start_sample=…)` 开始新一代描述符，缺省 epoch 为当前加一，之后须重新推入描述符 OBU。失败抛出 `ooa.Error`，`diagnostic` 给出阶段（`iamf_obu` 等）、字节偏移、元素与消息。

```python
with library.iamf_reader(presentation=43, target="5.1") as reader:
    frames = list(reader.decode(ooa.read_chunks("input.iamf")))
with ooa.iamf.OarRenderer(library, frames[0], "5.1") as renderer:
    for frame in frames:
        block = renderer.process(frame)      # RenderedBlock：整块输出与 codec_valid
        pcm = block.valid()                  # 截到有效区间
        frame.release()
    tail = renderer.drain()                  # 待排的滤波尾部，只交付一次，之后为 None
```

**所有权**：`IamfFrame`（`ooa.scene.NativeFrame`）持有一个原生帧引用，直到 `release()`、离开 `with` 或被回收；OAR 渲染器只接受这种原生帧。`copy()`／`scene()` 返回 Python 自有的 `SceneFrame`（渲染前 PCM 与通用场景绑定），`native()` 返回 Python 自有的 `IamfNative`：所选 presentation、通用绑定结果、各元素（IAMF ID、类型、sub-mix、信号范围、扬声器布局、耳机渲染方式、增益偏移）、每个元素的 mix gain 与位置参数、每个 sub-mix 的输出增益，参数含 ID、时钟、类型、是否取默认值及子块（epoch 样本区间、参数时钟刻度、动画类型与各分量的起点、终点、控制点）。这些副本在帧释放、读取器关闭或渲染器销毁后仍然有效；释放后的原生帧再用会抛出 `ClosedError`。读取器关闭后，已交付的帧保有各自的引用。

`OarRenderer(library, frame, target, position_unit_samples=0, binaural_filters=None, external_filters=None)` 从首帧取采样率、块长与 presentation，`channels` 给出输出顺序（名称与扬声器身份，双耳为 `left_ear`／`right_ear`，`binaural_filters` 可为双耳目标指定一套滤波器，代替各元素自己的配置；`add_head_pose` 与场景渲染器相同），另有 `delay_samples`、`tail_samples` 与 `position_update_samples`。`process(frame)` 返回 Python 自有的 `RenderedBlock`（起始样本、帧内 `codec_valid` 与每声道一个 `array('f')`），`drain()` 交付一次待排尾部后返回 `None`，`reset(epoch)` 以同一 epoch 清空滤波历史供同一代帧重放。OAR 不接受的块（例如增益子块未覆盖整帧）抛出 `ooa.Error`，渲染器状态不变。

用 `library.can_render_oar_external_filters()` 检查[外部双耳滤波器](HOST_API.md#oar-外部双耳滤波器)支持。`OarRenderer(library, frame, "binaural", external_filters=(left, right))` 在创建时复制两条等长序列。每耳按 ACN 顺序平铺 16 条 48 kHz、SN3D 响应，每条 16 至 2048 个抽头。外部响应和 `binaural_filters` 命名预设二选一。

`ooa.iamf.catalogue(library, data, at_end=True)`（ABI 1.5）在解码前列出描述符：两个 profile、描述符字节数、编码配置（`codec_id`、本库能否解码、LPCM 采样率与位深）、音频元素与各 mix presentation（标签、sub-mix 的元素与布局，以及该 presentation 的读取器能否配置：`supported` 与不能时的 `support` 诊断）。字节停在描述符内部且 `at_end` 为假时返回 `None`。

### OAR 输出目标

| 能力 | `OarRenderer` 的 `target` |
| --- | --- |
| `oar_render` | `2.0`、`5.1`、`7.1`、`5.1.4`、`7.1.4`、`9.1.6`、`binaural` |
| `oar_extended_targets`（ABI 1.119） | `1.0`、`3.1.2`、`5.1.2`、`7.1.2`、`7.1.5.4`、`10.2.9.3`、`system-e`、`system-f`、`system-g` |

用 `library.can_render_oar_extended_targets()` 或 `library.capability_report()["oar_extended_targets"]` 查询扩展目标。通用场景渲染与 OAR 分别协商 `5.1.2`。旧库或缺少所需能力的构建收到扩展目标时，`OarRenderer` 抛出 `ooa.CapabilityError`。

`renderer.channels[i]` 对应 `block.planes[i]`。扬声器输出的 `channel.name` 是 OAR 标签，`channel.speaker` 给出角色、位置与自定义 ID。

- `system-g` 的 `M+025`、`M-025` 对应 `front_left_of_centre`、`front_right_of_centre`。
- `7.1.5.4` 的 `B+135`、`B-135` 为 `custom`，`custom_id` 分别为 `0x4274424C`（BtBL）、`0x42744252`（BtBR）。
- `U+180` 在 `system-f` 中仰角为 45°，在 `10.2.9.3` 中为 30°。这两个布局的 `LFE1`、`LFE2` 分别对应 `lfe`、`lfe2`，`position` 均为 `None`。

### 逐帧切换 OAR 扬声器布局

ABI 1.119 的 `renderer.set_speaker_target(target, previous)` 在工作线程上切换扬声器布局。`previous` 是同一代读取器交付、该渲染器最近一次成功处理的原生帧。保留它到切换完成，渲染器会借用它在新布局中重建位置过渡。下一次 `process()` 继续接收原时间轴上的下一帧。

例如 `first` 和 `second` 是连续两帧，可以在它们之间切换布局。

```python
with first, second, ooa.iamf.OarRenderer(library, first, "5.1") as renderer:
    before = renderer.process(first)
    renderer.set_speaker_target("7.1.4", first)
    channels = renderer.channels
    after = renderer.process(second)
```

成功后 `target`、`channels`、延迟、尾长和位置更新步长随新布局刷新。即使声道数相同，也应重新读取 `channels`。先前取得的 Python 声道信息和 PCM 副本仍然有效。

切换仅适用于两端均为扬声器的布局。切换被拒绝时保留原目标，原生错误通过 `ooa.Error.diagnostic` 返回。调用发生在首帧之前或排空之后时返回 `invalid_state`，上一帧来自另一代读取器或时间不匹配时返回 `invalid_argument`。旧库或短函数表缺少切换入口时，已支持布局间的切换抛出 `ooa.Error`（`abi_mismatch`），原布局仍可继续使用。

## 场景与渲染

`library.can_render_psr_5_1()` 查询 5.1 物理点声像能力，能力报告对应 `psr_5_1`。`library.renderer("5.1", sample_rate=48000, point_panner="psr-5.1")` 使用[PSR 方向增益](formats/dts-uhd-objects.md#选择-psr-51)。ABI 1.55 的 `library.can_render_psr_auto()` 对应 `psr_auto`。例如 `library.renderer("7.1.4", sample_rate=48000, point_panner="psr-auto")` 可按实际布局构造[虚拟扬声器](formats/dts-uhd-objects.md#选择-psr-auto)，另支持 7.1 和 5.1.4。缺省 `point_panner="ear"`。`library.can_render_psr_extent()` 表示上述两种 PSR 模式能处理近场、区间半径和角向扩散。

`library.decoder(intent=…, native=False)` 的 `intent` 选择解码目标：`"base"`（缺省）交付基础声道的 `Frame`，`"scene"` 解码完整场景（JOC 对象及其 OAMD 元数据），`"inspect"` 只解析元数据；后两者交付 `ooa.scene.SceneFrame`。`StreamConfig.profile` 给出这些帧需要的渲染 profile（0 为通用场景，1 为原生 OAMD）。

`SceneFrame` 可直接检查：`elements` 列出床（每路扬声器身份、侧环绕对）、对象、ADM DirectSpeakers 与原生 OAMD 床／ISF／动态对象，后者带 `native_slot`（床实例与角色、ISF 格式、环与序号、动态序号、LFE 旁路与 JOC 行）；`updates` 列出运动：类型、激活方式、整数与精确端点、首末位置与增益，OAMD 更新另有来源序号与斜坡长度；`sources` 列出 OAMD 来源：所在访问单元、字节与位偏移、生效样本与覆盖终点、对象与动态对象数、LFE、ISF 格式、原始负载与按位置记录的问题。

`Element.gain_smoothing` 是上一采样点增益的权重 λ，取值范围为 `0 ≤ λ < 1`。默认值 0 使目标增益立即生效。运动全部为 `physical_linear` 的点对象可以设置非零值。ABI 1.32 起，带[替代混音](#按布局替换混音)的声道床和 HOA 元素也可以使用该字段。对每个对象、每个扬声器，目标增益 `t[n]` 已含对象线性增益。渲染器从零开始，按 `g[n] = (1 − λ) × t[n] + λ × g[n−1]` 更新，再将当前样本乘以 `g[n]`。连续帧共用同一渲染器，历史按元素 ID 保留，元素顺序可以变化。调用 `reset(epoch)` 会清空历史。48 kHz 双耳输出先在 9.1.6 虚拟扬声器上进行平滑。

ABI 1.29 起，`Element.reset_gain_history=True` 令该元素在当前帧开始时从零增益重新平滑。其他元素继续使用各自的历史。该选项要求 `gain_smoothing` 大于 0，默认值为 `False`。

复制旧库交付的短视图时，Python 按 `written_size` 判断字段是否完整。`gain_smoothing` 自 ABI 1.9 起可用，缺省为 0。`reset_gain_history` 缺省为 `False`。重建含非零平滑系数的 `SceneFrame` 时，Python 设置 `OOA_FRAME_GAIN_SMOOTHING`。含重置标记时会同时设置 `OOA_FRAME_RESET_GAIN_HISTORY`。旧库遇到未知标志时，`frame_create` 返回 `unsupported`，封装抛出 `ooa.Error`。

`SceneFrame.output_gains` 存放 `(全频声道数上限, 线性倍数)` 对。上限须为严格递增的正整数，倍数须有限且非负。通用场景渲染器按输出中的全频声道数选择第一个覆盖该数量的档位，超过最高档时沿用最后一档。LFE 不计入全频声道数，双耳输出按 2 声道选档。渲染器在对象平滑后、扬声器延迟或双耳滤波前对混音应用一次增益。源 PCM 和对象增益保持原值。

用 `library.can_render_output_gains()` 查询扬声器输出，用 `library.can_render_output_gains("scene_binaural")` 查询双耳输出。`frame.info().output_gains` 借用原生帧内存。若要在释放原生帧后继续使用，先取 `frame.copy().output_gains`。重建场景时会保留各档增益。用 ABI 1.27 以前的库重建带非空增益表的场景，会抛出 `ooa.CapabilityError`（`feature="frame_output_gains"`）。

### 按布局替换混音

ABI 1.31 起，`Element.layout_mixes` 保存元素的替代混音，默认值为 `()`。DTS-UHD 读取器自动将支持的渲染例外矩阵（REM）转换为这种形式。ABI 1.31 支持类型 0 和 4 的显式零平滑，ABI 1.32 增加显式非零平滑，ABI 1.33 增加类型 6 和 7 的物理点对象。

| 能力 | DTS-UHD 解码 | 场景渲染 |
| --- | --- | --- |
| 声道床和 HOA 布局混音 | `library.can_decode_dts_uhd_rem()` | `library.can_render_layout_mixes()` |
| 非零矩阵平滑 | `library.can_decode_dts_uhd_rem_smoothing()` | `library.can_render_layout_mix_smoothing()` |
| 物理点布局混音 | `library.can_decode_dts_uhd_point_rem()` | `library.can_render_point_layout_mixes()` |

场景渲染方法默认查询扬声器，传入 `"scene_binaural"` 查询双耳，例如 `library.can_render_point_layout_mixes("scene_binaural")`。三项解码能力在 `library.capability_report()` 中的键依次为 `dts_uhd_rem`、`dts_uhd_rem_smoothing` 和 `dts_uhd_point_rem`。

每个 `ooa.scene.LayoutMix` 覆盖相对本帧起点的样本区间 `[begin, end)`。在 `speakers` 中按总线顺序给出具名全频扬声器，低频声道保留原有路由。`terms` 的每一项 `MixTerm(signal_id, output, gain)` 将帧内指定信号乘以有符号线性增益并累加到 `speakers[output]`。REM 直接引用原始波形，目标系数已含对象增益。

候选混音按时间排列，同一段的候选须连续且起止相同。默认要求全频扬声器集合匹配。`extend=True` 也接受包含这些扬声器的更大布局。`fallback=True` 只在该段没有匹配的主候选时生效。没有匹配项的区间按元素原有路由渲染。双耳渲染按虚拟扬声器布局匹配。

每个采样点先按 `Element.gain_smoothing` 平滑系数，再乘以当前输入样本。矩阵中缺失的项以零为目标，空的 `terms` 让该元素的替代混音系数衰减至零。λ 为 0 时立即使用目标系数。

- 声道床和 HOA 连续命中时按元素 ID、原始信号 ID 和实际目标扬声器分别保存系数，扬声器在总线中的排列可以改变。区间中断、没有匹配项、信号或元素消失时清空对应历史。
- 物理点要求所有运动均为 `physical_linear`，`iamf_gains` 为空，每项只引用元素自身的唯一信号。命中时用矩阵系数作为目标增益，其余时间用空间位置和增益计算目标值。两种路由共享同一元素的扬声器增益历史，跨帧切换也连续平滑。

`reset_gain_history=True` 可以在帧首主动重置该元素。DTS-UHD 解码器在同一对象改绑输入波形时为平滑矩阵设置此标志。

`frame.copy()` 保留混音项、时间范围、平滑系数和重置标志。连续渲染的历史由渲染器持有，`renderer.clone(epoch)` 会复制历史。重建非空替代混音时，Python 设置 `OOA_FRAME_LAYOUT_MIXES`，非零平滑另加 `OOA_FRAME_GAIN_SMOOTHING`。重建带矩阵的物理点要求 ABI 1.33，旧库会触发 `ooa.CapabilityError`（`feature="point_layout_mixes"`）。声道床和 HOA 的非零平滑混音要求 ABI 1.32，旧库会触发 `ooa.CapabilityError`（`feature="layout_mix_smoothing"`）。声道床和 HOA 的零平滑混音传给低于 ABI 1.31 的库会触发 `ooa.Error`（`unsupported`）。

### 物理点空间控制

ABI 1.34 起，运动全部为 `physical_linear` 且 `iamf_gains` 为空的点对象可以设置 `Element.point_controls`。默认值为 `None`。下例将前 512 个采样点的声源宽度设为 18°、高度设为 24°，并在整帧排除中置扬声器。

```python
from dataclasses import replace
from ooa import Speaker
from ooa.scene import PointControls, PointSpread

controls = PointControls(
    snap_angle=72,
    excluded=(Speaker(2, "centre", 0, None),),
    spreads=(PointSpread(0, 512, 18, 24),),
)
point = replace(point, point_controls=controls)  # point 来自至少 512 个采样点的场景帧
```

- 所有角度都以度为单位，范围为 0 至 360。`snap_angle` 是吸附区域的全开角。渲染器从可用的扬声器中选出最近者，夹角小于等于 `snap_angle / 2` 时将声源中心吸附到该方向。上例的吸附半径为 36°。默认值 0 保持原方向。
- `excluded` 按具名全频扬声器的角色排除输出，并清空该路平滑历史。前后高度对分别匹配 60° 层与常规高度层，`position=None` 同时匹配两层。新增角色为 `top_rear_centre`、`bottom_front_centre`、`bottom_front_left` 和 `bottom_front_right`。命中[布局混音](#按布局替换混音)时只应用排除，其他矩阵系数保持原值。
- `spreads` 按时间排列。每个 `PointSpread(begin, end, first, second)` 覆盖相对于帧首的半开采样区间 `[begin, end)`。区间须在帧内且互不重叠，间隔中恢复点声源。扩散作用于吸附后的声源中心。
- 默认 `arc_cap=False`，`first` 和 `second` 分别作为 libear 极坐标声源的宽度和高度。`arc_cap=True` 时，OOA 将 `first` 度的恒纬弧等分为 `max(1, ceil(first / 10))` 段，在每段中点使用宽高同为 `second` 度的球冠，按扬声器等权平均各段的功率。

双耳渲染在 OAR 的虚拟 9.1.6 布局上计算吸附和扩散。该布局的顶部扬声器仰角为 45°，前高声道方位为 ±45°。扬声器目标 `"9.1.6"` 的对应角度为 30° 和 ±30°。

用 `library.can_decode_dts_uhd_point_controls()` 查询 DTS-UHD 解码能力，报告键为 `dts_uhd_point_controls`。扬声器和双耳渲染能力分别用 `library.can_render_point_controls()` 与 `library.can_render_point_controls("scene_binaural")` 查询。复制帧时，Python 一并复制扬声器和扩散区间。重建含控制参数的帧时，封装设置 `OOA_FRAME_POINT_CONTROLS`，旧库会触发 `ooa.CapabilityError`（`feature="point_controls"`）。

### 参考屏幕和径向范围

ABI 1.35 起，物理点对象可以单独设置 `Element.point_geometry`，也可与 `point_controls` 同时使用。两者均要求所有运动为 `physical_linear` 且 `iamf_gains` 为空。命中布局混音时，矩阵直接给出目标增益，扬声器排除仍然有效。

```python
from dataclasses import replace
from ooa.scene import PointGeometry, PointRadius, PointScreen, PolarScreen

geometry = PointGeometry(
    screen=PointScreen(width_azimuth=80, aspect_ratio=1.78),
    radii=(PointRadius(0, 512, 0.5, 2),),
)
point = replace(point, point_geometry=geometry)
playback_screen = PolarScreen(width_azimuth=120, aspect_ratio=2)
```

`PointScreen` 描述正前方的制作参考屏幕。水平全开角 `width_azimuth` 的单位为度，范围为 `(0, 180]`，`aspect_ratio` 是正的宽高比。将播放屏幕传给 `library.renderer(..., screen=playback_screen)`。OOA 在吸附和扩散前，把参考屏内的方位角、仰角分别线性映射到播放屏的角度区间。例如，两块屏幕都居中时，上例把水平 30° 映射到 45°。屏幕边缘参与映射，映射后的点只吸附到播放屏内的可用扬声器。屏外的点保留原方向。参考屏幕或播放屏幕为 `None` 时跳过映射。

`PointRadius(begin, end, radius, radius_aux)` 的两个半径是有限非负的归一化距离。每项在帧内样本区间 `[begin, end)` 保持两个端点值。区间按时间排列，彼此分离或相邻，空隙处两个半径均取 1。OOA 对每个距离 `d` 使用 libear 距离 `min(d, 1)` 和幅度倍数 `1 / max(d, 1)`，按扬声器对两端的功率取平均。两个半径都为 2 时，输出幅度减半。

用 `library.can_decode_dts_uhd_point_geometry()` 查询 DTS-UHD 解码能力，报告键为 `dts_uhd_point_geometry`。用 `library.can_render_point_geometry()` 查询扬声器渲染，传入 `"scene_binaural"` 查询双耳。旧库的帧复制后 `point_geometry` 默认为 `None`。重建几何参数时封装设置 `OOA_FRAME_POINT_GEOMETRY`，低于 ABI 1.35 的库会触发 `ooa.CapabilityError`（`feature="point_geometry"`）。

### 创建与使用渲染器

`library.renderer(layout, sample_rate=…, epoch=0, profile="scene", native_profile=None, cold_start_first_target=False, screen="default", decorrelate=False, binaural_block_samples=None, binaural_filters=None, cloneable=False, adapt_bed=False, dts_target_loudness=None, dts_drc=None)` 创建 `ooa.render.Renderer`。扬声器预设包括 `2.0`、`5.1`、`5.1.2`、`5.1.2-top-front`、`5.1.4`、`5.1.6`、`7.1`、`7.1.2`、`7.1.4`、`7.1.6`、`9.1`、`9.1.2`、`9.1.4` 和 `9.1.6`。两种 14 路目标要求 ABI 1.92，分别提供顶侧对和前宽对。`5.1.2-top-front` 采用顶前对。`speakers` 给出输出顺序。最后两个选项用于 [DTS-UHD 播放电平](#dts-uhd-播放电平)。

- `profile="scene"` 使用通用场景渲染器（`scene_render`）。`screen` 指定物理点映射、ADM screenRef 与 screenEdgeLock 使用的播放屏幕，可用 `"default"`（BS.2076 默认屏幕）、`ooa.scene.PolarScreen`、`CartesianScreen` 或 `None`（停用屏幕处理）。`decorrelate=True` 为 ADM diffuse 启用 BS.2127 去相关，增加 255 样本直达声延迟和 511 样本尾音。含 diffuse 的对象需要启用此项。
- `profile="oamd"` 使用原生 OAMD 渲染器（`oamd_render`），消费 `decoder(intent="scene", native=True)` 交付的原生帧。`native_profile` 可选 `s420-s448-v2`、`ooa-room-v1`、`ooa-isf-reference-v1`、`ooa-isf-916-approx-v1`、`ooa-isf-overlap-v1`（ABI 1.93）或 `ooa-polar-v1`（ID 6）。对带活动 ISF 的输入，检查 `library.capability_report()["native_render_profiles"]` 中的算法和 `library.capabilities()["isf"]`。各算法的适用范围见[原生渲染合同](rendering-oamd.md)。

`process(frame)` 返回 Python 自有的 `RenderedBlock`。`native_profile` 为实际执行的原生算法 ID，通用场景为 `None`。`delay_samples` 给出渲染器延迟，解码器延迟见 `StreamConfig.delay_samples`。`filter_tail` 沿用输入帧的滤波尾帧标记，渲染器 `drain()` 排出的尾音也带此标记。`drain()` 结束输入，交付剩余尾音，排空后返回 `None`。`reset(epoch)` 清空历史并接受该 epoch 的帧。

`renderer.clone(epoch)` 适用于 `profile="scene"`。副本从下一样本继续，保留布局、声道床适配设置、增益平滑和滤波历史。扬声器渲染器默认可克隆。

### 自定义扬声器输出

将有序的 `ooa.Speaker` 序列作为 `layout` 传给 `library.renderer`，并指定 `profile="oamd"`。序列布局自动选择 `ooa-polar-v1`，也可以显式指定同名算法。检查 `library.capability_report()["native_render_profiles"].get("ooa-polar-v1") == 6` 可确认当前库提供该算法。缺少相应能力时创建会抛出 `ooa.CapabilityError`。具名布局可显式选择该算法，省略时保留库的默认值。

每个输出用 `Speaker(role, name, custom_id, position)` 描述。共 1–64 路，至少有一路全频扬声器。

- 全频扬声器的 `position` 为 `(方位角, 仰角, 距离)`，方位角 −180° 至 180°，正前方为 0°、向左为正。仰角 −90° 至 90°，向上为正。距离取有限正数，声像按方向分配。
- 自定义角色为 19，`custom_id` 在同一布局内唯一，取 1 至 4294967295。具名角色的 `custom_id` 为 0。LFE（3）和 LFE2（30）的位置可为 `None`。
- `renderer.speakers` 按提交顺序给出实际输出，名称由数值角色确定。第 `i` 路对应 `block.planes[i]`。创建完成后可复用或修改原列表。

以下示例处理一个配置保持不变的 JOC 文件。

```python
import ooa

outputs = [
    ooa.Speaker(19, "custom", 101, (35, 0, 2.0)),
    ooa.Speaker(19, "custom", 102, (-35, 0, 2.0)),
    ooa.Speaker(19, "custom", 103, (135, 30, 1.5)),
    ooa.Speaker(19, "custom", 104, (-135, 30, 1.5)),
    ooa.Speaker(3, "lfe", 0, None),
]
with library.decoder(intent="scene", native=True) as decoder:
    events = decoder.decode(ooa.read_chunks("room.ec3"))
    config = next(events)
    with library.renderer(outputs, profile="oamd", sample_rate=config.sample_rate,
                          epoch=config.epoch) as renderer:
        for frame in events:
            with frame:
                block = renderer.process(frame)
            print(block.start_sample, block.native_profile, len(block.planes))
```

同一个 `outputs` 也可传给 `library.truehd_reader(layout=outputs)`、`library.open(path, layout=outputs)` 和 `library.render_file(path, dst, layout=outputs)`。自定义目标的 `layout` 返回不可变扬声器元组。TrueHD 需要核心 ABI 1.107 和 `truehd_render_profiles` 中的 `ooa-polar-v1`，文件操作另需文件 ABI 1.3。旧版库依然可以使用其支持的具名预设。

```python
with library.open("movie.mkv", layout=outputs) as audio:
    audio.seek(sample=48000)
    block = audio.read(512)
    if block is not None:
        print(block.start_sample, len(block.planes))
```

### 双耳快照

`library.can_clone_head_poses()` 与 `library.capability_report()["scene_binaural_pose_clone"]` 查询 ABI 1.97 的动态头姿快照。创建时设置 `clone_head_poses=True` 即可保留滤波历史和姿态，要求通用场景、双耳布局和 48 kHz。旧库或缺少双耳后端时抛出 `ooa.CapabilityError`。

```python
if library.can_clone_head_poses():
    with library.renderer("binaural", sample_rate=48000, clone_head_poses=True) as ears:
        ears.add_head_pose(0, (1, 0, 0, 0))
        ears.add_head_pose(48000, (0.8, 0, 0, 0.6))
        ears.process(frame)
        with ears.clone(epoch=2) as branch:
            branch.add_head_pose(96000, (1, 0, 0, 0))
            audio = branch.process(next_frame)
```

`next_frame` 从上一帧末尾继续，epoch 为 2。原实例仍保持原来的轨迹。仅设置 `cloneable=True` 时，双耳渲染器保留固定头位的滤波历史。调用 `add_head_pose()` 后，克隆会返回 `unsupported`，直到 `reset(epoch)` 清空姿态与历史。

### 声道床适配

`library.capability_report()["scene_custom_array"]` 为真时，`library.renderer(outputs, sample_rate=48000, adapt_bed=True)` 可以使用[自定义阵列](rendering.md#通用场景自定义阵列)。`outputs` 按实际 PCM 顺序排列 1–64 个 `Speaker`，至少一个为有显式位置和唯一正整数 ID 的自定义全频角色。

通用场景的扬声器输出默认要求声道床的每个角色都能匹配目标。ABI 1.22 起可用 `adapt_bed=True` 把 7.1.4 声道床和点对象一起渲染到 5.1 或立体声。匹配的声道直通，其余全频声道按显式位置或角色的标称方向分配给目标扬声器。LFE 只送至专用低频输出，立体声中省略。点对象继续按自身轨迹渲染。

`library.can_adapt_scene_bed()` 对应 `library.capability_report()["scene_adapt_bed"]`。旧库或缺少通用场景渲染器时返回 `False`，请求适配会抛出 `ooa.CapabilityError`，其 `feature` 为 `"scene_adapt_bed"`。双耳输出及 `profile="oamd"` 有独立的路由规则，传入 `adapt_bed=True` 会抛出 `ValueError`。

```python
if library.can_adapt_scene_bed() and library.can_decode_dts_native_core():
    with library.dts_reader(presentation="native_hd_objects_v1") as reader, \
            library.renderer("2.0", sample_rate=48000, adapt_bed=True) as renderer:
        for frame in reader.decode(ooa.read_chunks("objects.dts")):
            with frame:
                left, right = renderer.process(frame).planes
```

### 双耳输出

`layout="binaural"` 输入为 48 kHz，`planes` 按左耳、右耳排列，`speakers` 为空。`profile="scene"` 需要 `scene_binaural`。`profile="oamd"` 需要 `oamd_binaural`，按所选原生算法先渲染到 7.1.4，再按扬声器身份送入 liboar 的双耳滤波器。

以下示例读取单一配置的 JOC 裸流，列出各输出块和尾音在源时钟上的起始样本与长度。

```python
with library.decoder(intent="scene", native=True) as decoder:
    events = decoder.decode(ooa.read_chunks("input.ec3"))
    config = next(events)
    with library.renderer("binaural", profile="oamd", native_profile="ooa-room-v1",
                          sample_rate=config.sample_rate, epoch=config.epoch,
                          binaural_filters="oar-direct", binaural_block_samples=256) as renderer:
        for frame in events:
            with frame:
                block = renderer.process(frame)
                print(block.start_sample - block.delay_samples, block.sample_count, block.native_profile)
        tail = renderer.drain()
        if tail is not None:
            print(tail.start_sample - tail.delay_samples, tail.sample_count)
```

`binaural_block_samples` 是双耳滤波块长（32–16384，缺省 256），增加块长减一的延迟。`codec_valid` 仍描述输入帧的有效区间，区间外的输入在进入滤波器前静音。对齐时间时，每块首样本位于源时钟的 `start_sample - delay_samples`。拼接完整的 `planes` 和 `drain()` 返回的尾音后，再按所需时段裁剪。逐帧调用 `valid()` 会截掉延迟到后续块的声音。

`library.binaural_filters()` 列出命名滤波器的名称、说明、来源、SHA-256、采样率、长度和阶。`binaural_filters` 缺省为 `oar-ambient`。`select_filters(name)` 在两帧之间切换，旧滤波器继续输出其余响。`tail_samples` 按当前滤波器计算，旧滤波器仍有余响时 `drain()` 可能返回更长的尾音。`add_head_pose(sample, (w, x, y, z))` 在送入对应帧前按源样本时间顺序设置听者姿态，坐标与插值见[头部姿态](rendering.md#头部姿态)。`reset(epoch)` 丢弃姿态和滤波历史，保留滤波器选择。

### 复制与持有

- 复制（缺省）：解码会话、`AdmReader.read()`、`AdmSerialReader.read()` 与 `IamfFrame.copy()` 交付的 `Frame`、`SceneFrame`、`IamfNative` 以及渲染得到的 `RenderedBlock` 都是 Python 对象，与库、会话、读取器和渲染器的寿命无关。`Renderer.process()` 接受 `SceneFrame` 时先经 `frame_create` 在库内重建原生帧（床、物理与 ADM polar／Cartesian 对象、ADM DirectSpeakers；原生 OAMD 元素不能重建，需要原生帧），渲染后即释放。
- 持有：`native=True` 的解码会话、`AdmReader.read_native()`、`AdmSerialReader.read_native()`、`DtsReader` 与 `IamfReader` 交付 `ooa.scene.NativeFrame`，各持有一个库内帧引用，直到 `release()`、离开 `with` 或被回收。释放后再用会抛出 `ClosedError`，此前得到的副本仍然有效。

原生帧和渲染器须使用进程中同一份已加载的 libooa。多个 `Library` 实例可以共用同一份动态库。即使 ABI 版本相同，向另一份动态库的 `Renderer.process()`、`OarRenderer` 构造函数或 `OarRenderer.process()` 传入原生帧也会抛出 `ValueError`。要在另一份库中渲染可重建的通用场景，使用 `renderer.process(frame.copy())`。原生 OAMD 和 OAR 渲染需使用帧所属的库。

重建 `SceneFrame` 时，每个 `signal_ids` 条目对应同一索引的一个 float32 `array('f')`，帧取每个平面的前 `sample_count` 个样本。无活动信号的帧可用两组空序列表示，帧时长仍由 `sample_count` 给出。存储类型错误会抛出 `TypeError`，平面数量不符或样本不足会抛出 `ValueError`。

元素 ID、信号 ID 和 epoch 使用 uint64，扬声器角色、自定义 ID、采样率和帧内有效区间端点使用 uint32。起始样本、运动与增益的样本时刻使用 int64。Python 在写入 C 结构前检查整数范围，超出范围会抛出 `ValueError`。

## sanitizer 构建

加载 ASan 构建的 libooa 时，Python 进程需要在启动时载入 sanitizer 运行时。Linux 上用 `LD_PRELOAD` 依次载入 libooa 依赖的 `libasan` 与 `libstdc++`；后者让 ASan 能解析 C++ 异常拦截，libooa 在部分路径内部抛出并捕获异常。宿主解释器自身的分配不计入泄漏检测。安装测试中的 `preload_sanitizer` 演示了这一步。

## 测试

[AC-4 宿主测试](../tests/ac4_host.py)逐样本核对 44.1 kHz 单声道与直接余弦求和的结果，并用全流卷积抽查 48 kHz 立体声的重采样输出。测试覆盖 AC40/AC41 逐字节及整块输入、分片 MP4 样本、前瞻与预卷、末帧元数据、复制后的 PCM、CRC 和截断诊断、重置与关闭。使用 `--disabled` 检查旧库或关闭此项的构建。

[AC-4 多节目测试](../tests/ac4_playback.py)将公共区间内各节目的 PCM、更新和预读位置与单独连续解码逐帧对照，覆盖目录换序、分片率差异、排空切换和未选节目失效。

[AC-4 多声道测试](../tests/ac4_surround_host.py)核对各模式的声道顺序、PCM 和重采样尾帧，覆盖同为 8 声道时后方与宽声道布局的切换。

[AC-4 对象测试](../tests/ac4_objects_host.py)核对直接对象信号的排列、PCM、读取器选项与 OAMD 更新。[A-JOC 宿主测试](../tests/ac4_ajoc_host.py)核对静态下混。有对象重构能力的构建在两个宿主测试 `ac4_host.py` 和 `ac4_ajoc_host.py` 中使用 `--objects`，另核对干声兼容、湿声起点、独立 LFE 和绑定更新。有场景渲染能力时，测试还逐样本核对 17 路对象到 5.1.4 的路由、纯湿声对象在空更新帧的增益，以及立体声和多声道布局中 LFE 的去向与跨帧过渡。

[自适应 Core 测试](../tests/ac4_adaptive_core.py)核对八种标准床、掩码、角色列表和五种 ISF 格式的槽位顺序。[Full 测试](../tests/ac4_adaptive.py)分别核对下混与上混的身份。带符号矩阵和拼接后的逐样本结果见[AC-4 渲染验证](formats/ac4-scene.md#证据与范围)。

[MPEG-H 宿主测试](../tests/mpegh_host.py)用自写双频信号、[相依帧频谱](../tests/fixtures/mpegh_history.py)、[长短窗切换序列](../tests/fixtures/mpegh_windows.py)和 [KBD 与 TNS 序列](../tests/fixtures/mpegh_tns.py)逐点对照格型滤波、IMDCT 和重叠相加结果，覆盖逐字节 MHAS、整帧裁剪后的历史、裸帧、内嵌预卷、从独立长短窗跳转和异常恢复。[多声道向量](../tests/fixtures/mpegh_bed.py)为每路分配不同频率，逐样本核对交错顺序、相依帧与跳转后的 PCM。下混测试在同一份 5.1 输入中[编码两组矩阵](../tests/fixtures/mpegh_downmix.py)，核对原声床、去掉 LFE 的 5.0 和六路信号按不同增益混合的立体声。使用 `--disabled` 检查缺少 MPEG-H FD 的构建。

[安装消费工程](../tests/installed/README.md)中的 `ooa.installed_python` 使用安装后的库、包和 CLI 运行 `tests/python_wrapper_tests.py`：函数表与能力（核心 SDK 中验证 `CapabilityError`）；`from ooa import *` 导出文档中使用的名称；`c_api_mono.ac3`、`coupled_core.ac3` 的 PCM 与 CLI 逐位一致，1、7、4096 字节分块与整块相同；节目 0、1、7 的选择与 CLI 一致且互不相同；16 个具名信号的身份与顺序；缺席节目与超范围节目的错误；超出 C 类型的整数被拒绝；配置变化的 epoch 与各段 PCM，以及从 `2⁶⁴−1` 回绕到 `0`；200 次 decode/reset 后不残留旧配置；手动 push/receive、END 重复、reset 重放；重复 close、关闭后使用、异常退出、截断输入，以及示例程序的输出。完整 SDK 通过 `OOA_TEST_FIXTURE` 使用构建树的 `ooa_cli_fixture` 生成多节目输入。完整场景用 `c_api_room.ec3` 检验：`inspect` 意图的元素、更新与来源和 CLI `inspect` 逐帧相同，原生 OAMD 渲染（缺省与 `ooa-room-v1`）的 5.1.4 输出与 CLI `render` 写出的 WAVE 逐位相同。给出 `OOA_ADM_FIXTURE_DIR`（`ooa_adm_c_api_fixture` 写入的目录）时另测 ADM 读取：节目、长度、TrackUID、CHNA 行与对象路径；PCM 与 DirectSpeakers 字段；运动的精确分数时刻；seek、position、关闭后的帧与元数据；路径、bytes、memoryview 与文件对象读出相同的帧，文件对象不被关闭；节目缺席、XML 损坏与文件读取异常的诊断；同一 ADM 帧的 Python 副本（经 `frame_create` 重建）与原生帧渲染结果逐位相同，高度床各扬声器只在自己的输出声道出现，渲染器 epoch 不符时拒绝、reset 后恢复。

自定义布局测试用 `c_api_room.ec3` 的顶后双床验证方向与输出顺序。先用四只高位扬声器测得两路轴上信号，保持相同的高度 trim，再用仰角 15°、水平间隔 5.625° 的 64 路环形阵列渲染。按球面余弦公式独立计算平方弦长的倒数并作等功率归一化，逐路核对 PCM、非零输出及反序结果。另测单声道、LFE 与 LFE2、具名和数组形式的 7.1.4 等价性、65 路拒绝及缺少算法时的诊断。

ABI 1.6 的原生双耳测试以同一份 `c_api_room.ec3` 为输入，将 `ooa-room-v1` 的双耳 PCM 与先输出 7.1.4、再以具名声道床送入通用场景双耳渲染器的 PCM 逐样本对照，覆盖解码器尾帧、渲染尾音、算法 ID、延迟、有效区间、头部姿态、切换滤波器及重置重放。

使用 `--dts-fixture /path/to/ooa_dts_host_fixture` 时，安装消费测试按能力分别读取自写 DTS Core、DTS:X 与 DTS-UHD 样本。声道床测试核对分块与逐 AU 读取、逐帧来源、四路高度与兼容床的已知 PCM、兼容降级、帧所有权、截断诊断和重置。预卷测试逐样本比较连续解码与预卷后的 Core、固定高度和兼容床 PCM，并核对首帧时钟与错误位置。

Mode 1 测试使用自写的 D3、D1 和 D0 两帧码流，分别核对 4、2、1 个点对象的信号绑定、逐样本 PCM、首个对象的方向变化和场景重建。启用通用场景渲染时，另比较原生帧和 Python 副本的 7.1.4 输出。ABI 1.14 测试还核对 5.1 D0 和 7.1.4 Mode 0 D1 的声道床、逐帧折叠方式、对象波形和位置。ABI 1.15 测试核对 D0 三分量和 D4 五点的声明数、位置估算索引、逐点 PCM 与方向，并验证 ABI 1.13、1.14 的信息结构前缀和 1.14 的读取范围。

ABI 1.16 测试用八帧 D4 码流检查静态映射的继承和 Core 残差标志，比较连续读取与预卷前两帧后得到的六帧字节偏移、元数据、场景和各路 PCM，并检查 ABI 1.15 的信息结构前缀。

ABI 1.17 测试对同一段 D4 码流分别读取原生 5.1 Core、7.1 XLL 床和 7.1.4 床加五点对象，并逐项对照连续解码和预卷输出。第三帧的 XLL 中置信号按 Core 中置信号加已知残差逐样本核对。原生对象测试另核对 D0 三分量和 D4 五个点的信号绑定、波形与位置。

ABI 1.18 测试在四种原生 Core 呈现预卷并接收半个 AU 后克隆，关闭原实例，再逐帧核对副本与连续解码的 PCM、元数据和时钟。`adpcm.dts` 的三帧双声道信号覆盖跨帧预测、高频 VQ 与克隆后继续预卷。D4 对象测试还核对暂停迭代时副本保留的输入块和点对象位置。

ABI 1.19 测试使用单声道 `x96.dts` 和 6.1 声道 `xch.dts`，核对 96 kHz 与 48 kHz 的样本时钟、扬声器身份、分块输入与半包克隆后的 PCM，并验证普通 Core 在两种显式扩展呈现下均返回 `unsupported`。

ABI 1.20 测试使用双声道 `hra.dts`。三个 48 kHz 访问单元各含 512 个样本，左右声道分别携带不同子带的 XBR 修正。测试将分块解码的两路 PCM 在子帧内及 AU 边界处与 FFmpeg 9.1 `-flags +bitexact` 的 Q23 参考值比较，并逐样本核对预卷和半包克隆后的续读结果。

ABI 1.21 测试使用自写的 48 kHz 5.1 声道 `express.dts`，三个 AU 各含 4,096 个样本。测试用五个音调和一路 LFE 的频谱核对声道路由。将首个 AU 预卷后，分别按完整 AU 读取或在第二个 AU 的一半处克隆，核对后两帧的字节偏移、元数据、样本时钟及六路 PCM 与连续分块解码的结果。

ABI 1.22 测试用独立脉冲核对中置、LFE 和左前声道到立体声的路由，比较快照续读与连续渲染。D4 混合场景测试将 7.1.4 床和五个点对象渲染到 5.1.2，逐样本比较解码器原生帧与 Python 副本的输出。

ACE 测试使用[自写码流和独立余弦求和参考](../tests/dts_ace.py)核对双声道 PCM、前瞻与排空时钟，比较 10 路编码顺序和外部绑定后的逐声道 PCM，覆盖克隆、重置与预卷。静态参数测试核对预测继承、同步更新与清空，并逐样本比较同一信号携带和省略参数时的输出。

ABI 1.24 测试在八节目 ExSS 中分别选择节目 0 和 7，连续两个 AU 的资产存放顺序相反。以单独解码的 48 kHz 5.1 和 24 kHz 立体声为参考，逐样本核对连续解码和重置、预卷、半包克隆后的输出。

ABI 1.25 测试使用 48 kHz 立体声、5.1、7.1 和 96 kHz 立体声独立 XLL。测试核对各声道的有符号斜坡、等待静音和两次换流的淡入，并在预卷和接收半个 AU 后克隆，比较续读与连续解码的元数据和 PCM。

ABI 1.26 测试使用一段有两种合法解读的类型 7 位置数据。按 `"last_index"` 读取时，第二个点的仰角为 −78°。按 `"count"` 读取时，第一个点的方位角为 −27°。两种解读共享相同的 PCM。测试还核对点停用时的增益、对象 ID 筛选、重置和克隆。

ABI 1.27 测试覆盖两种呈现缩放映射、16 种档位组合和预测帧继承。测试核对原始码值、源 PCM 与场景增益表，并在渲染器可用时逐样本比较原生帧和 Python 副本的输出。

ABI 1.28 测试使用三个 AP 和两路波形，核对可选序号、依赖项的对象列表更新、跨 AP 选取、缩放表选择、波形绑定和逐样本 PCM，并比较重置与克隆后的预测帧。

ABI 1.29 测试分别按两种初始化约定将类型 7 的登记点数从 3 扩至 5、再扩至 7。核对每个时间点的方位、目标增益和波形绑定，以及部分点停用、恢复、左右互换、重置和分块克隆后的状态。另用三个 AP 验证录音棚参考参数在选择、预测帧继承和重置时的归属。

ABI 1.30 测试覆盖一阶和二阶 AmbiX、水平及完整 B 格式、码流自带矩阵与三种混合阶映射。用独立生成的波形和逐段增益核对原始及 ACN 平面。渲染测试对照仅含 ACN 分量的参考场景，检查 Python 副本与原生帧的 5.1.2 输出，双耳可用时另比较耳机输出及尾音。

ABI 1.31 测试覆盖单声道、立体声、5.1、7.1 和声道床与点对象共用波形的场景。分别核对声道床与 HOA 的立体声 REM、预测帧中的系数继承和增益变化，并比较原生帧与 Python 副本的输出。另有手工场景检查时间间隔、静音和候选优先级。

ABI 1.32 测试用阶跃响应的闭式解，逐样本核对声道床和 HOA 的矩阵平滑，包括左右交换、稀疏更新、跨帧继承和恢复零平滑。手工场景另核对总线重排、未命中、空隙、元素消失和显式重置。

ABI 1.33 测试逐样本核对类型 6 的双声源平滑混音与类型 7 的五点共享波形。立体声与 5.1 在不同区间命中矩阵，手工场景另核对矩阵与物理点声像切换时的增益连续性。

ABI 1.34 测试核对单点和多点的吸附、扬声器排除、混音矩阵和各路增益历史。宽高扩散和弧形扩散使用 ADM 极坐标声源做逐样本对照。

ABI 1.35 测试用 ADM 极坐标声源核对屏幕内外方向和不同半径的增益，覆盖零距离、双半径、时间间隔和预测帧继承。另用同一帧的多个区间核对屏幕映射、扬声器吸附和布局混音的处理顺序。

ABI 1.36 测试用同一段 3,072 样本的 XLL 波形比较两组对象响度和匹配请求，核对原始波形、前方声像、向左偏移 30° 后的半幅输出与静音。另用组选择测试对象从停用变为活动时的权限检查。

ABI 1.37 测试跟踪七帧中的静态参数，核对首包测量、跨帧组装、沿用、更新、克隆与重置，以及 7,168 个原始样本和 5.1 中置输出。

ABI 1.38 测试逐样本核对显式曲线和目标偏移，覆盖依赖 AP 选择、ACE 前瞻、节目身份、平滑历史的克隆与重置，以及双耳排空时的报告边界。另在节目测量值切换处对比启用与关闭去相关的 5.1 输出，验证增益应用在 255 样本延迟之前。

ABI 1.39 测试用 48 和 192 kHz 的八帧码流核对 PBR 缓冲量、起始空场景及物理字节位置。进入播放后，逐帧比较普通流与分包流的波形、对象位置和 5.1 输出。另验证初始等待及跨帧预取时的克隆、重置与文件末尾行为。

DTS-UHD 点对象测试核对两路独立波形的绑定、增益与帧内位置变化。启用场景渲染时另核对声道床的 7.1.4 和 7.1 输出，以及点对象在 5.1 中的逐样本路由。`smooth.dtsuhd` 将两个对象从前方移到环绕，并颠倒第二帧的元素顺序。测试用阶跃响应的闭式解核对两种平滑系数下的输出，同时比较原生帧和 Python 副本渲染出的 PCM。

四倍采样率测试覆盖 128、176.4 和 192 kHz 的同步帧和预测帧，以及 192 kHz、16,384 样本的单帧。释放原生帧后，测试逐样本核对 Python 副本的两条波形，检查 64 位样本时钟上的位置更新，并比较重建前后的 5.1 输出。
