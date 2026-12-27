# HDMI 与 DisplayPort 载波检查

`ooa hdmi` 校验单个封装句柄生成的 [IEC 61937 文件](../TRANSPORT_API.md)。`--inspect`、`--edid` 与 `--wasapi-format` 在各平台均可离线运行，跳过设备查询。`--check` 先验文件，再按平台查询输出格式。探测工具只读，所有报告保留 `"passthrough":"untested"`。需要交付载波的宿主可另行链接 [Windows WASAPI 独占输出适配器](wasapi.md)或 [macOS IEC 输出适配器](#macos-iec-输出适配器)。

## 离线校验

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_cli
build/ooa pack eac3 tests/c_api_room.ec3 room.iec
build/ooa hdmi --inspect room.iec
build/ooa hdmi --wasapi-format room.iec 48000 0x37
```

`--inspect` 输出 `ooa.iec.v1`。工具从前导和长度还原 AU。单突发和 MAT 通过重新封装核对周期、包装头和填充。MAT 访问单元可跨越中间标记和周期边界，检查包括时钟与最终排空。音频有效性需另行解码检查。

`input.access_units` 是压缩访问单元数，`periods` 是载波周期数，`carrier_frames` 是所有周期的载波帧数之和。总时长为 `carrier_frames / carrier_rate_hz` 秒。DTS 的周期可变，`min_carrier_frames` 和 `max_carrier_frames` 给出范围。DTS-HD Type IV profile 0 用首个 AU 的时长与前导共同确定载波通道数。八通道报告 `dts-hd`，双通道报告 `dts-hd-2ch`，整条流沿用初始通道数与载波率。

[DTS-UHD 多突发](../TRANSPORT_API.md#dts-uhd-多突发)报告 `input.format="dts-uhd"`、每个 AU 的突发数 `bursts_per_au` 和延迟因子 `delay_factor`。检查器根据首个突发中紧接 MBControl 的字节识别映射。原始分片沿用既有报告，FEFE 块头映射增加 `input.uhd_payload="fefe"`。突发数为 1 时同样按 Type IV profile 1 检查。

```sh
build/ooa pack dts-uhd input.dtsuhd chunks.iec --delay-factor 2 --uhd-payload fefe
build/ooa hdmi --inspect chunks.iec
```

检查器逐段核对控制字节、分片顺序、长度与补零。FEFE 每段另验[块索引、六个零字节、块标识和分片长度](../TRANSPORT_API.md#块头与周期容量)，要求块长等于 Pd 减 12。重组后按帧目录核对 AU 边界、时钟和序列总时长。仅完整序列计入有效周期。两种映射均限离线检查，[软件接收测试](../TRANSPORT_API.md#dts-uhd-的-iec-软件接收)中的分片提取结果只适用于受测扫描器。WASAPI 和 Core Audio 的设备格式映射仍待验证。

`source_rate_hz` 和 `source_channels` 描述压缩节目的采样率与声道数。AC-3、[单节目且声道映射稳定的 E-AC-3](../TRANSPORT_API.md#e-ac-3-节目声道数) 及无扩展的常规 DTS Core 可核对两项。DTS Core 使用 [ETSI TS 102 114 表 5-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=26) 的 AMODE 和 LFF。DTS-UHD、TrueHD、多节目或声道映射有歧义的 E-AC-3 及 XCH、XXCH 只核对采样率。需要选择资产、解析扩展或全流数值不一致的字段为 `null`。

## 接收端 EDID

```sh
build/ooa hdmi --edid display.bin
build/ooa hdmi --edid display.bin room.iec
```

`display.bin` 是事先保存的二进制 E-EDID，包含 1.x 基块及全部扩展。工具校验扩展数量、每个 128 字节块的校验和以及 [CTA-861](https://shop.cta.tech/products/cta-861) 数据块边界。仅当 E-EDID 的第一扩展为顶层 CTA 时，工具才接受位于该扩展数据区起始处的 HDMI Forum 扩展数量覆盖块。

工具从两类位置读取音频声明。报告中 `edid.cta_blocks` 统计顶层 CTA 第 3 版扩展，`edid.basic_audio` 取自这些扩展的标志位。`edid.displayid_cta_blocks` 统计 DisplayID 1.3、2.0、2.1 扩展（`0x70`）内的 [CTA 数据块集合（`0x81`）](https://codebrowser.dev/linux/linux/drivers/gpu/drm/drm_edid.c.html#5102)。DisplayID 段另验[内部校验和、后续段数量和块边界](https://android.googlesource.com/platform/external/edid-decode/+/9e5323dfc606646b2c5a179562f587c1ac14761d/parse-displayid-block.cpp)。ARC 和 eARC 的能力交换另验。

`ooa.edid.v1` 的 `edid.descriptors` 按原顺序保留 LPCM、AC-3、DTS Core、E-AC-3、DTS-HD 与 MAT 短音频描述符（SAD）。每条记录给出所在扩展序号、最大声道数、节目采样率和第三字节原值。Dolby 字段按 [edid-decode 的 SAD 和厂商音频块解析](https://android.googlesource.com/platform/external/edid-decode/+/046bb92ce0ef1c797068d211dea38e1f92500068/parse-cta-block.cpp) 解释。

| 字段 | 含义 |
| --- | --- |
| `joc`、`joc_acmod28` | E-AC-3 SAD 第三字节的位 0 和位 1，分别表示 JOC 与带 ACMOD28 的 JOC。 |
| `object_and_channel_pcm` | MAT SAD 第三字节的位 0，表示接收对象和声道 PCM。 |
| `pcm_hash_required` | 声明 MAT PCM 后，第三字节的位 1 为 0 时需要哈希计算，为 1 时可省略。仅声明 TrueHD 时为 `null`。 |
| `edid.dolby_mat_pcm_48khz_only` | Dolby 厂商音频块（扩展标签 `0x11`，OUI `00-D0-46`）声明仅接收 48 kHz MAT PCM 时为 `true`，此时 MAT 的 `truehd` 为 `false`。缺少该块时限制字段为 `null`。 |

例如 `67 54 03` 表示一条最多八声道、48/96/192 kHz 的 MAT SAD，声明对象和声道 PCM，哈希可选。第三字节的两个标志与 Windows 的格式版本分开报告。厂商音频块对整个接收端生效。若顶层 CTA 给出这条 SAD，DisplayID 内另有限定 48 kHz MAT PCM 的 Dolby 厂商音频块，TrueHD 输入的 `sad_match` 为 `mat_pcm_only`。多处限制相互冲突时检查失败。

提供 `INPUT.iec` 时，`sad_match` 使用同一条 SAD 的节目采样率和声道上限。例如 48 kHz TrueHD 使用 192 kHz 八通道载波，检查的是 48 kHz。结果为 `format_rate_channels`、`format_rate` 或 `format_only`，依次表示可核对到声道、采样率或仅格式。节目采样率未知时才使用 `format_only`。例如 DTS Core 已确认是 16 kHz，接收端声明了 DTS，SAD 的七档采样率从 32 kHz 起，此时返回 `rate_mismatch`。其余结果包括 `not_declared`、`channels_mismatch`、`mat_pcm_only`。顶层 CTA 和内嵌 CTA 的计数均为零，或输入为实验性 DTS-UHD 时，返回 `unknown`。比对范围限于上述三个字段，码率、对象扩展、驱动及 HDMI 链路需独立确认。

对 DD+ Atmos，宿主还需逐条核对 JOC 声明。例如一条 SAD 为 `57 06 00`，另一条为 `51 06 01`。两者都含 44.1 和 48 kHz。前者支持最多八声道，后者声明 JOC 但仅支持两声道。5.0 节目的 `sad_match` 可以是 `format_rate_channels`，此时仍缺少满足相同条件的 JOC 声明。[WASAPI 子类型查询](wasapi.md#选择-dd-播放描述符)仅反映驱动侧的答复。

## Windows 描述符与端点查询

按[微软的 IEC 61937 格式定义](https://learn.microsoft.com/en-us/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions)，`--wasapi-format INPUT.iec CONTENT_HZ SPEAKER_MASK [CONTENT_BYTES_PER_SEC]` 在 `ooa.wasapi.v1` 的 `requested.wave_format_hex` 中给出 52 字节的小端 `WAVEFORMATEXTENSIBLE_IEC61937`。前三个数字参数依次表示节目采样率、[扬声器掩码](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/channel-mask)和可选的每秒平均字节数（默认 0）。示例的 5.0 节目使用 `0x37`，载波为 192 kHz、双通道。掩码的置位数须与已知节目声道数相符，具体扬声器身份由宿主确认。码流中未确认的项目按请求值填写。

格式子类型覆盖 AC-3、DTS Core、E-AC-3、DTS-HD 和 TrueHD。对象扩展随载波保留。32 kHz 的 E-AC-3 对应 128 kHz 载波，允许离线封装，生成 HDMI 描述符时拒绝。X96 可请求 Core 时钟或其两倍。DTS-HD 的 [HBR 描述符](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/subformat-guids-for-compressed-audio-formats)仅为八通道 176.4 或 192 kHz 载波生成。双通道 Type IV 和 128 kHz 载波限离线检查。节目采样率须使每个周期对应整数个样本，候选值限于 [ETSI TS 102 114 表 7-9](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=106)，实际呈现由宿主选择。

E-AC-3 输入可在 `--wasapi-format` 和 Windows `--check` 末尾加 `--eac3-atmos`，单独查询 DD+ Atmos 描述符。此选项只改变查询请求的子类型。WASAPI 输出适配器默认使用普通 DD+，也可根据传输 ABI 1.9 的队首声明[显式选择 DD+ Atmos 播放](wasapi.md#选择-dd-播放描述符)。

TrueHD 输入的 `--wasapi-format` 和 Windows `--check` 接受末尾参数 `--mat-version 1.0|2.0|2.1`。默认 1.0，节目掩码最多八个声道。按[微软的 TrueHD 示例](https://learn.microsoft.com/en-us/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions#dolby-truehd-mat)，三个独立的 WASAPI 子类型 GUID 的首字段分别为 `0000000c`、`0000010c` 和 `0000030c`。每个版本需单独查询。示例为 96 kHz 7.1 节目生成候选描述符。

```sh
build/ooa hdmi --wasapi-format truehd.iec 96000 0x63f --mat-version 2.0
```

`requested.mat_version` 只标记请求的驱动描述符。`input.format` 始终为 `truehd`，原始 IEC 文件保持原样。Windows C++ 宿主也可用 [`Output::probe`](wasapi.md#按队首周期查询端点) 直接从预装队列查询指定端点的独占格式和最短周期。

Windows 的 `ooa hdmi --check room.iec 48000 0x37` 使用同一描述符，逐个查询活动播放端点的 [WASAPI 独占格式支持](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-isformatsupported)。`endpoints` 记录端点 ID、名称、外形类别和 HRESULT。`is_format_supported` 为 `true` 或 `false` 时表示驱动给出确定答复。查询失败时该值为 `null`，`error_at` 标出步骤，进程返回 1。驱动接受描述符后，接收端对实际节目的解码能力仍须另验。

对于接受描述符的端点，`minimum_period_100ns` 来自 [GetDevicePeriod](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-getdeviceperiod) 的独占模式最短调度周期，以 100 纳秒为单位。跳过查询或查询失败时该值为 `null`。查询失败另记 `period_hresult`，保留格式查询结果，进程返回 1。

宿主使用[独占事件模式](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-initialize)时，给 `Initialize` 的缓冲时长和调度周期须相等且大于零。实际帧数取初始化后的 `GetBufferSize`，乘以描述符中的 `nBlockAlign` 得到每次提交的完整字节数。先在宿主缓冲中备齐数据，再调用 `GetBuffer` 和 [ReleaseBuffer](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiorenderclient-releasebuffer)。文件播放前可用载波总帧数核对末次提交能否填满，余帧需另选缓冲长度或交付方式。

[Windows WASAPI 输出适配器](wasapi.md)提供上述独占事件交付流程。Windows 宿主另装 `transport` 与 `wasapi` 组件，链接 `OOA::wasapi`。适配器通过[传输 ABI 1.9 的 `peek_output_info`](../TRANSPORT_API.md#e-ac-3-队首声明)读取队首周期的快照，ABI 1.5 至 1.8 使用 [`peek_output`](../TRANSPORT_API.md#按帧读取载波)。随后在指定端点协商格式，按整包提交载波。可交付 AC-3、E-AC-3、DTS Core、八通道 DTS-HD 和 TrueHD。对已封装的 TrueHD 载波，`Output::start` 默认申请 MAT 1.0。宿主可用 [`Output::start_with_subformat`](wasapi.md#选择-truehd-播放描述符) 指定 Windows 的 MAT 1.0、2.0 或 2.1 描述符。宿主选路时需排除[接收端 EDID](#接收端-edid) 仅声明 MAT PCM 的情况（`sad_match=mat_pcm_only`）。[主动切换端点](wasapi.md#主动切换端点)或运行中出现[超时、欠载](wasapi.md#末包时钟和恢复)时，适配器在旧端点冻结时钟后读取最终位置。设备时钟、切换恢复和接收端解码需在实际链路上验证。

## MAT 2.0 实时编码

[Dolby 的家庭影院说明](https://professional.dolby.com/siteassets/tv/home/dolby-atmos/dolby-atmos-for-home-theater.pdf#page=12)分别介绍了封装可变码率 TrueHD 和实时编码对象 PCM 两种路径。[声条技术说明](https://professional.dolby.com/siteassets/tv/home/dolby-atmos/dolby-atmos-for-sound-bar-applications.pdf#page=11)描述了接收端解出对象与元数据后再渲染的流程。OOA 目前封装已有的 TrueHD 访问单元。选择 MAT 2.0 或 2.1 的驱动描述符、[调整未播放首包的缓冲帧数](wasapi.md#首包重试)均保持这些载荷原样。

[IEC 61937-9:2017](https://webstore.iec.ch/en/publication/31749) [§5.3.1、表 4 和表 5](https://preview.sist.si/sist-preview/22795/80fd06255a29447e9a2d41989a9cfa47/IEC-61937-9-2017.pdf#page=9)规定每个 MAT 突发携带一个完整 MAT 帧。以 `Pc=0x0016`、48 kHz 节目为例，15,360 个 IEC 60958 帧在 768 kHz 下占 20 ms，共 61,440 字节。TrueHD 封装与下述对象 PCM 记录具有相同的前导类型和周期，区分载荷还需检查帧内结构。[微软 SysVAD 示例](https://github.com/microsoft/Windows-driver-samples/blob/2ee527bfeb0aeb6be11f0a8b6dce4011b358ce89/audio/sysvad/TabletAudioSample/hdmiwavtable.h#L376-L425)分别声明 MAT 2.0 和 2.1 的八路 192 kHz 格式，覆盖驱动端格式协商。

Windows 宿主可通过 [Microsoft Spatial Sound](https://learn.microsoft.com/en-us/windows/win32/coreaudio/spatial-sound) 提交静态声道与动态对象的 PCM 并更新位置。Dolby Atmos 家庭影院模式的上限为 7.1.4 的 12 个静态声道和 20 个动态对象。[`GetMaxDynamicObjectCount`](https://learn.microsoft.com/en-us/windows/win32/api/spatialaudioclient/nf-spatialaudioclient-ispatialaudioclient-getmaxdynamicobjectcount) 给出客户端的动态对象数上限。每次更新的可用数由 [`BeginUpdatingAudioObjects`](https://learn.microsoft.com/en-us/windows/win32/api/spatialaudioclient/nf-spatialaudioclient-ispatialaudioobjectrenderstreambase-beginupdatingaudioobjects) 返回。

用户选择空间音频格式，系统负责编码和输出。对象流的 [`GetService`](https://learn.microsoft.com/en-us/windows/win32/api/spatialaudioclient/nf-spatialaudioclient-ispatialaudioobjectrenderstreambase-getservice) 提供时钟与音量接口，读取原始 MAT 载荷和确认实际版本仍需独立途径。经电视回传到音响时，[Dolby 的端点测试指南](https://professionalsupport.dolby.com/s/article/Endpoint-Device-Testing-for-Streaming-Services)要求电视支持转码或经 eARC 直通 MAT。

[Android 的 `ENCODING_DOLBY_MAT`](https://developer.android.com/reference/android/media/AudioFormat#ENCODING_DOLBY_MAT) 将 TrueHD、声道 PCM 和带元数据的对象 PCM 归入同一传输类型。[Apple TV 4K 的连续音频连接](https://support.apple.com/zh-cn/guide/tv/atvba773c3c9/tvos)可在立体声、多声道和全景声节目之间保持 MAT 连接，部分旧接收器在播放立体声时也会显示全景声。验收时应分别记录传输类型、节目内容和接收端解码结果。

[Dolby 的许可流程](https://professional.dolby.com/licensing)将技术资料、实现和测试工具列为签约后的交付项。上述公开资料覆盖信号流程、传输和端点接口。OOA 仍缺少可核对的 MAT 2.0 对象载荷规范，也尚未找到有明确再分发许可的对象编码器。

### MAT 2.1 的独立观测

[Spatial Audio Lab 的虚拟端点记录](https://github.com/barralutz/spatial-audio-lab/blob/5c689815680f3ea5b09fb35ea4dbe63a3dc5bfb7/docs/TECHNICAL_NOTES.md#L352-L390)将一组 Windows 输出标为 MAT 2.1 Profile 3。该记录报告每个 20 ms 周期分成两个 10 ms 块，每块有 31 路 48 kHz PCM16 和一路 12 kHz LFE。按此计算，每周期音频占 `2 × (31 × 480 + 120) × 2 = 60,000` 字节。动态对象使用槽位 11 至 30，每块有 20 条 36 位记录。三项位置字段的顺序为 X、Z、Y，其余三项含义待确认。

这些观测仅适用于该虚拟端点配置。独立编码仍需核准帧头与块边界、槽位分配、位置量化、元数据更新时间和完整性字段。EDID 允许省略 PCM 哈希时，其他校验规则仍需逐项确认。验证需要同时提供已知对象输入和对应的原始载波，再由独立接收端核对声源身份、轨迹、延迟和连续播放时钟。OOA 对 MAT 2.x 的离线验证覆盖 WASAPI 描述符及模拟端点的 TrueHD 载波交付。

## macOS 输出流

无参数时输出 `ooa.hdmi.v1`，列出每条输出流的 `physical_formats`。其中 `experimental_candidate` 只标识与[公开设备记录](https://github.com/mpv-player/mpv/issues/18783)一致的描述符。

`ooa hdmi --check room.iec` 输出 `ooa.hdmi.v2`。每条流的 `available_route` 比较 [硬件侧可选格式](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/availablephysicalformats) `physical_formats` 与 [IOProc 侧可选格式](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/availablevirtualformats) `virtual_formats`。`current_route` 单独比较 `current_physical_format` 与 `current_virtual_format`。每个描述符的 `match` 只针对这一侧。两侧在同一流上以相同的格式 ID 同时匹配，才构成候选。

| 路线结果 | 含义 |
| --- | --- |
| `documented` | 两侧均符合 Apple 公开定义的 AC-3 传输格式与输入周期。 |
| `experimental` | 两侧均符合已观测的 E-AC-3 或 MAT 描述符与输入周期。格式 ID 的语义仍待验证。 |
| `pcm_only` | 两侧均仅列出线性 PCM。 |
| `no_match` | 已知的检查条件下，两侧缺少共同匹配项。例如，物理格式为压缩载波而应用侧为 PCM。 |
| `unknown` | 至少一侧缺少格式信息，或输入缺少可核实的 Core Audio 映射。 |

设备列表为空时，本次查询未发现可检查的输出流。属性查询失败时，`errors` 记录对象、属性和系统错误码，工具保留已读值并返回 1。文件打开或验证失败时，工具向标准错误报告问题并返回 1，跳过设备查询。参数错误返回 2。成功读取返回 0，匹配情况由每条流的结果给出。各属性按顺序读取，切换显示器或改变配置后应重新检查。

### 当前缓冲与延迟

`--check` 同时读取以下属性。帧数沿用 Core Audio 的单位。

| 位置 | 字段 | 含义 |
| --- | --- | --- |
| 设备 | `nominal_rate_hz`、`io_buffer_min_frames`、`io_buffer_max_frames` | 当前标称采样率和 [I/O 缓冲帧数](https://developer.apple.com/documentation/coreaudio/audiohardwaredevice/bufferframesize)。固定缓冲的两项相同。可变缓冲的上限取 `kAudioDevicePropertyUsesVariableBufferFrameSizes`。 |
| 流 | `io_enabled` | [该流是否已启用 I/O](https://developer.apple.com/documentation/coreaudio/audiohardwarestream)。当前格式匹配和流启用状态分别报告。 |
| 设备、流 | `output_latency_frames`、`stream_latency_frames`、`device_and_stream_latency_frames` | 设备输出延迟、流延迟及[两者之和](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/latency)。任一项读取失败时总和为 `null`。接收端解码延迟需另测。 |
| 流 | `max_queue_read_bytes` | 仅当流已启用、`current_route` 为 `documented` 或 `experimental` 且缓冲上限已知时给出。按虚拟格式将最大缓冲换算为字节，再向上取整到完整载波帧，供宿主预留单次读取空间。 |

`ooa hdmi` 的 `max_queue_read_bytes` 供自行实现回调的宿主按需取数。以双通道 768 kHz MAT 为例，257 帧需要 1,028 字节。传输队列每次交付整数个 16 字节的八通道帧，首次请求 1,040 字节。宿主保留多出的 12 字节，下一次交付 255 帧时只需再读 1,008 字节。两次共交付 512 个双通道帧，正好消耗 128 个八通道帧。

[CoreAudioOutput 适配器](#macos-iec-输出适配器)采用固定的 6,144 字节预取缓冲。上述两次回调共从缓冲复制 2,048 字节，保留 4,096 字节供后续回调使用。两种读取方式都将预取量计入队列时钟，设备交付时钟只计已提交的帧。

[模拟宿主](../../tests/hdmi_formats_tests.cpp)通过[传输队列](../TRANSPORT_API.md#按帧读取载波)逐字节核对三个合成 MAT 1.0 周期。测试覆盖上述变长回调、切换时停止两端并重置队列与宿主余量，以及 WASAPI 每次交付 2,304 帧时的短读与排空。两种设备缓冲均为模拟值。

### Core Audio 格式和证据范围

检查采用双通道交织小端 16 位载波，每帧 4 字节，标志固定为 `0x4c`。对于标准标志，这表示有符号整数、紧密排列和不可混音。固定采样率须与范围两端一致。可选格式中标为 `kAudioStreamAnyRate` 的范围须覆盖输入对应的确切频率。

| 输入 | Core Audio 格式 ID | 双通道采样率 | 每周期帧数 / 字节数 |
| --- | --- | --- | --- |
| AC-3 | [`cac3`](https://developer.apple.com/documentation/coreaudiotypes/kaudioformat60958ac3) | 与源一致，32、44.1 或 48 kHz | 1,536 / 6,144 |
| E-AC-3 | `cec3`、`cc+3`、`cd+3`，实验 | 192 kHz | 6,144 / 24,576 |
| TrueHD MAT 1.0 | `mtct`、`mtc+`，实验 | 768 kHz | 15,360 / 61,440 |
| DTS Core、DTS-HD、DTS-UHD | 待验证 | — | — |

`input.two_word_packet` 用双通道帧描述同一字节流。以 48 kHz 系列的 TrueHD MAT 为例，OOA 的 8 通道、192 kHz、3,840 帧与双通道、768 kHz、15,360 帧均为 61,440 字节、20 毫秒。换算保留每个字的顺序。44.1 kHz 系列换算为 705.6 kHz，超出上表的观测范围。DTS 的该字段为 `null`。

AC-3 和 E-AC-3 的原始编码 ID `ac-3`、`ec-3` 与 IEC 载波分开处理。实验格式逐项保留原 ID。工具只核对载波，JOC、对象呈现和接收端解码需要单独验证。Apple 对[特定应用的 HDMI 直通说明](https://support.apple.com/zh-sg/guide/mac-help/mchle3a1461c/27/mac/27)适用于其中列出的应用、硬件和编码组合。

宿主须在独立验收中确认格式协商、时钟和实际接收端行为。缺少已验收的压缩路径时，可选择已有解码器输出 PCM 或停止播放。禁止把压缩载波作为 PCM 交给混音、音量或输出链路。

<a id="macos-ac-3-输出适配器"></a>

## macOS IEC 输出适配器

macOS C++20 宿主可用 `<ooa/coreaudio.hpp>` 中的 `ooa::hdmi::CoreAudioOutput` 交付 AC-3，并显式选择实验性的 E-AC-3 与 TrueHD MAT 1.0 路线。适配器从[传输 C 接口](../TRANSPORT_API.md#按帧读取载波)消费 IEC 队列，向选定输出流的 [AudioDeviceIOBlock](https://developer.apple.com/documentation/coreaudio/audiodeviceioblock) 回调缓冲写入原始字节。`libooa`、`ooa_transport_host` 与探测命令均保持独立。

宿主向 `start` 传入已协商的 `AudioStreamBasicDescription.mFormatID`。适配器按[上表](#core-audio-格式和证据范围)核对选定 ID、两侧格式和周期。即使两个 ID 的比特率与包长相同，也须逐项匹配。实验 ID 来自[公开的物理格式记录](https://github.com/mpv-player/mpv/issues/18783)，其语义、虚拟格式可用性和接收端表现需在具体设备上另验。ID 本身无法确认 JOC、Atmos 或 MAT 版本。MAT 路径仅交付 TrueHD 访问单元封装的载波。

DTS Core 的 512、1,024、2,048 帧周期与 `cac3` 的 1,536 帧周期不同。八通道 DTS-HD 即使与 MAT 的载波字节率相同，也有各自的周期和数据类型。当前缺少可核对的 DTS 描述符，适配器拒绝 DTS Core、DTS-HD 和 DTS-UHD。

旧入口 `<ooa/coreaudio_ac3.hpp>` 中的 `ooa::hdmi::CoreAudioAc3::start(device_id, stream_id, handle)` 保留 AC-3 专用合同，固定选择 `cac3`。两种适配器的 `start` 和 `start_with_clock` 均使用传输 ABI 1.5，按载波交付。[逐节目交付 E-AC-3](#逐节目交付-e-ac-3) 另需 ABI 1.9。所有入口共用同一安装组件与静态库目标。

### 构建与接入

使用 AppleClang 在 macOS 上编译适配器和工作线程示例 `examples/coreaudio_ac3.cpp`。`send_iec` 接收封装类型与协商好的格式 ID，`send_ac3` 沿用旧入口。构建与安装仅准备文件。

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_coreaudio_ac3 ooa_coreaudio_ac3_example
cmake --install build --component transport --prefix /path/to/sdk
cmake --install build --component coreaudio-ac3 --prefix /path/to/sdk
```

`transport` 安装 C 接口与共享库，`coreaudio-ac3` 安装适配器和 `share/OOATransport/examples/coreaudio_ac3.cpp`。将两个组件的安装前缀加入 `CMAKE_PREFIX_PATH` 后，在宿主工程中链接适配器。目标传递 C++20、头文件路径、传输共享库和 CoreAudio.framework 依赖。

```cmake
find_package(OOACoreAudio CONFIG REQUIRED)
target_link_libraries(player PRIVATE OOA::coreaudio_ac3)
```

### 启动与交付

1. 宿主选择 HDMI 或 DisplayPort 设备，取得当前进程的[独占权](https://developer.apple.com/documentation/coreaudio/kaudiodevicepropertyhogmode)并完成格式协商。独占权按进程授予，宿主还须保证同一进程内仅此适配器向该流写入。此路径限定为无输入流、仅一条输出流的设备。输出流须已启用。当前物理和虚拟格式须具有相同的 ID，固定采样率和设备标称采样率均等于表中双通道采样率。宿主保持此配置直至停止并清理完成。
2. 通过与适配器链接的同一份传输库调用 `ooa_transport_get_api(1, 5, ...)`。AC-3 与 E-AC-3 使用 `OOA_TRANSPORT_AC3`，TrueHD 使用 `OOA_TRANSPORT_TRUEHD_MAT`。用 `prepare_output` 设置容量，按完整 AU 预装，直至队列至少有一个完整周期。MAT 的一个 AU 可产生零至两个周期，队列至少需两个槽位。示例容量为八个周期，在 48 kHz 节目下分别可容纳 256 ms 的 AC-3、E-AC-3 或 160 ms 的 MAT。
3. 在同一控制线程调用 `start(device_id, stream_id, handle, format_id)`、`status()`、`stop()` 并销毁适配器。启动时先用 `peek_output` 读取队首快照，核对起始时钟、IEC 数据类型与请求格式，再为指定对象[注册属性监听](https://developer.apple.com/documentation/coreaudio/audioobjectaddpropertylistenerblock(_:_:_:_:))、读取当前配置并[注册 I/O 回调](https://developer.apple.com/documentation/coreaudio/audiodevicecreateioprocidwithblock(_:_:_:_:))。校验通过后调用 `AudioDeviceStart`。默认输出、格式、缓冲大小和独占权由宿主管理。
4. `running` 期间保持单一生产线程，继续 `push` 并在末尾调用 `finish`。队列满时重试同一 AU 或末次 `finish`。回调独占读取端，每次从队列预取至多 6,144 字节，跨回调保存余量，按四字节的双通道帧复制。固定包长的回调缓冲保留 HAL 给出的 `mDataByteSize`，末次交付仅覆盖有效前缀。HAL 预清零的余区计入设备调度间隔，交付计数仅包含实际载波。
5. 轮询到终态或需要取消时，调用 `stop()` 停止消费并注销回调和监听。需要续播位置时用 `stop_with_clock()`，同时取得状态和时钟快照。检查状态中的 `state`、`os_status` 和 `cleanup_pending`。生产端也停止后，可重置或销毁传输句柄。清理完成后，宿主可释放独占权和恢复原配置。

`os_status` 保留建立、运行状态与时钟查询及首次清理中的首个 HAL 错误。重试清理时单独报告该次错误。即使启动失败，也需检查 `cleanup_pending`。该字段为真时，消费已停止，HAL 仍有待注销的回调或监听。保留适配器并在控制线程重试 `stop()`，每次只处理未完成的注册。完成前再次启动返回 `busy`。析构时会尝试停止，显式调用 `stop()` 可取得清理结果。若 HAL 持续拒绝注销，宿主须保持包含回调的模块加载，防止遗留回调调用已卸载的代码。

### 预检当前路线

宿主可在启动前用 `CoreAudioOutput::probe` 核对已协商的路线。前四个参数与 `start` 相同。按节目选路时，另传下一节目的声道位置和 JOC 辅助区标志。

```cpp
const auto check = output.probe(device, stream, queue, format_id,
                                ooa::hdmi::Eac3Programme{0xfa00, true});
```

| `check.result` | 含义 |
| --- | --- |
| `match_start` | 队首为第零帧。指定节目时调用 `start_programme`，按载波交付时调用 `start` 或 `start_with_clock`。 |
| `match_resume` | 已指定 E-AC-3 节目，队列和帧号符合本适配器上次确认的边界。可调用 `resume_programme`。 |
| `busy` | 当前运行尚未停止或清理待重试。 |
| `invalid_source` | 队首缺少完整周期，载波与指定格式 ID 不相容，节目或起点有误，或传输 ABI 缺少所需接口。 |
| `unavailable` | 路线与请求不符，例如当前虚拟格式使用另一个 ID。属性读取失败时，`check.os_status` 保留首个 HAL 错误码。 |

预检只读取队首与当前 HAL 属性，保留队列位置、续播边界和上次运行状态。[宿主示例](../../examples/coreaudio_ac3.cpp)的 `try_eac3_programme` 按宿主提供的顺序选择首个匹配项。仅选中的路线注册监听并在启动前复核配置。返回空值表示本次没有尝试启动。已尝试启动时，宿主先处理返回的状态、时钟和清理结果。查找可选格式可用 [`ooa hdmi --check`](#macos-输出流)，接收机支持的节目仍由宿主独立确认。

### 逐节目交付 E-AC-3

同一条 192 kHz 载波可以连续承载不同声道位置和 JOC 声明的节目。宿主需要在这些变化处重新选路时，使用 `CoreAudioOutput::start_programme`。例如，已协商的 `format_id` 可用于带后环绕和 JOC 辅助数据的 7.0 节目时，按以下方式启动。

```cpp
ooa::hdmi::CoreAudioOutput output;
const auto initial = output.start_programme(device, stream, queue, format_id, {0xfa00, true});
```

最后一个参数 `Eac3Programme{channel_map, joc_aux}` 对应传输 ABI 1.9 的[队首声明](../TRANSPORT_API.md#e-ac-3-队首声明)。`channel_map` 取非零的有效声道位置表。`joc_aux` 为真时要求当前周期具有 `OOA_TRANSPORT_EAC3_JOC_AUX` 标志，为假时要求该位为零。只有 Type A 声明的周期归入后一组。该位描述辅助区证据，实际 JOC 解码、接收机能力和各格式 ID 的语义另验。

首次启动要求队首在第零帧。适配器用 `peek_output_info` 核对请求和每个周期的声明。任一字段变化时，回调把旧节目的有效前缀写入当前缓冲，将新周期完整留在队首。旧节目的末帧在 HAL 时钟上结束时返回 `drained`。启动和续播都返回与 `start_with_clock` 相同的 `Result`，包括在启动期间已经结束的交付。

调用 `stop_with_clock()` 并完成清理后，宿主可用 `peek_output_info` 区分下一节目、等待输入与全流结束。若新节目改用前高声道，宿主重新确认独占权、物理格式和虚拟格式后，可在同一适配器上续播。

```cpp
const auto resumed = output.resume_programme(next_device, next_stream, queue, next_format_id,
                                             {0xf810, true});
```

续播要求上次时钟有效且已过全部提交帧，提交量为 6,144 帧的整数倍。保留同一个队列，期间只允许生产端继续发布和宿主查看队首。适配器核对队列身份和绝对帧号，再检查新请求和路线。每次启动的 `submitted_frames` 和 `elapsed_frames` 各自从零起算，队列的 `first_carrier_frame` 连续累计。节目声明或路线不符时，宿主可更正请求并重试。

欠载后，`stop_with_clock()` 保留 `underrun`。若满足上述时钟和周期条件，生产端可在停机期间或之后补入完整周期，宿主随后调用 `resume_programme`。末帧仍在等待输出、停在周期内部或原路线时钟失效时，宿主按[停机快照](#时钟与中断)重新预装。格式切换可能包含停机和重新协商的间隔。

### 时钟与中断

适配器状态采用 **HAL 双通道帧**。AC-3、E-AC-3 的 `carrier_rate_hz` 与传输队列相同。MAT 的队列时钟为 192 kHz，适配器时钟为 768 kHz，每个队列帧对应四个 HAL 帧。

`submitted_frames` 从零开始，排除预取余量。首帧交付后，`first_output_sample` 记录首个 `inOutputTime.mSampleTime`。载波时长为 `submitted_frames / carrier_rate_hz` 秒。排空时刻取最后一次写入载波的回调所报 `inOutputTime.mSampleTime` 加上该次写入的有效帧数。末块的静音余区和后续空回调都保留这个时刻。当最后一批数据恰好填满回调缓冲且预取余量耗尽时，回调用 `peek_output` 检查队尾。确认队尾后，回调的 `inNow.mSampleTime` 或控制线程取得的设备样本时间到达末帧终点即可报告 `drained`。此时钟描述 HAL 调度，外部功放的解码及可听延迟另测。

Apple 将 [`mSampleTime`](https://developer.apple.com/documentation/coreaudiotypes/audiotimestamp/msampletime) 定义为绝对样本帧时间。[回调的 `inNow`](https://developer.apple.com/documentation/coreaudio/audiodeviceioblock) 包含唤醒调度延迟，`inOutputTime` 给出本缓冲首帧交给硬件的时刻。适配器要求两个样本时间均有效，`inNow` 逐次前进且不晚于 `inOutputTime`，相邻唤醒间隔允许抖动。等待排空期间同样检查两个时钟。

设首个输出时刻为 $t_0$，当前输出时刻为 $t$，此前各次回调的缓冲区共调度了 $N$ 个 HAL 帧，含末块的静音余区。连续性要求 $t_0-0.5 < t-N < t_0+0.5$。适配器以整数累计 $N$，比较时保留浮点加减的舍入余量。排空仍按最后一次有效写入的实际时刻判断。

等待已提交的末帧排空时，`status()` 通过 [`AudioDeviceGetCurrentTime`](https://developer.apple.com/documentation/coreaudio/audiodevicegetcurrenttime%28_%3A_%3A%29) 查询当前设备样本时间。主动停止时，适配器先停止接纳新回调。控制线程等待已接纳的回调完成缓冲格式、时间戳有效性和调度时刻检查，以及交付或中断处理。关闭入口后到达的回调直接退出。随后在原设备仍运行时查询一次，再调用 `AudioDeviceStop`。若生产端在最后一次回调之后才发布队尾，首次停机在独占消费端后复核 `END` 和预取余量。仅队列暂时为空时仍按主动停止处理。

控制线程只采用 HAL 标为有效的样本时间。缺少有效标志时沿用先前的时钟证据。正常交付中查询失败，或查询期间收到停机通知并确认设备已停时，返回 `interrupted`。

同一次运行中，设备读数至少要达到上次有效查询的样本时间和**本次查询开始前**回调已确认的唤醒时刻。查询期间到达的回调可能晚于设备采样，此次唤醒时刻从下次查询起参与比较。读数回退或为非有限值时，正常交付返回 `discontinuity`，保留此前已确认的进度。

队列欠载后，适配器保留 `underrun` 终态并停止消费。已调度的帧仍可能在设备上继续播放。原路线的后续回调只核对唤醒时间与输出时刻，更新已提交帧的进度。新入队的周期留在队列中。首次调用 `stop_with_clock()` 时，若原路线和时钟仍有效，控制线程在停止设备前查询一次样本时间。回调时钟跳变、设备已停、路线在查询之前或期间改变、时钟查询失败时，续播进度沿用末次有效回调。清理重试复用首次停机的快照。

`CoreAudioOutput` 和 `CoreAudioAc3` 的 `stop_with_clock()` 在回调退出后返回 `{status, clock}`。若设备在 `AudioDeviceStart` 返回前已交付数据并进入终态，`start_with_clock(...)` 在启动调用内完成清理，直接返回这一快照。启动成功且仍在运行时只返回状态。[工作线程示例](../../examples/coreaudio_ac3.cpp)的 `send_iec_with_clock` 同时处理这两种情况。首次提交前、清理完成后再次停止时，`clock` 为空。清理待重试期间再次调用可取回相同的快照。宿主应保存首次停止的结果。

- `clock->wakeup_sample` 是本次运行最后一个通过时钟检查的 `inNow.mSampleTime`。时钟跳变时保留跳变前的位置。
- `clock->elapsed_frames` 取最后一次有效回调与有效设备读数中较晚的时刻，给出已过完整帧数的下界，最多为 `submitted_frames`。停机查询与实际停止之间可能仍有帧经过。

设某次写入前已提交 $s$ 帧，本次写入的首帧输出时刻为 $t$。该批数据中累计第 $k$ 帧的结束时刻为 $t+(k-s)$。适配器取历次 $t-s$ 的最大值估算已过的完整帧数，并保留已确认的进度。各次偏移之差严格小于一帧，因此只需复核紧接着的一帧。适配器按帧号查找当时的写入记录，用实际结束时刻确认该帧。一次写入可跨过多个 IEC 周期。

连续性条件给出 $|t-t_0-s|<0.5$，因此原始时刻 $t$ 唯一确定整数起点 $s=\lfloor t-(t_0-0.5)\rfloor$。查找从零计数的帧 $f$ 时，按 $t-f<t_0+0.5$ 选出起点在该帧或之前的最后一条记录。查找和还原起点时都保留舍入余量，确保跨过时间零点或接近半帧时仍能区分边界两侧。

每个 IEC 周期含 $P$ 个 HAL 帧。控制线程启动前一次分配两组各 $P+1$ 个双精度时刻，共 $16(P+1)$ 字节。回调分别更新两组记录。

- **写入时刻**覆盖末次写入及此前 $P$ 次写入，相邻写入的 $t-s$ 相同时共用一条记录。若此前每次至少写入 $B$ 帧，精确范围至少覆盖末次写入之前的 $P B$ 帧。以每次 128 帧为例，48 kHz AC-3 和 192 kHz E-AC-3 对应 4.096 秒，768 kHz MAT 对应 2.56 秒。
- **完成周期的写入时刻**用于复核周期末帧。一次写入跨过多个周期时，这些周期共用一条记录。即使每帧都改变偏移，也可精确确认最近 $P+1$ 个完整周期的终点。48 kHz AC-3、192 kHz E-AC-3 和 768 kHz MAT 分别覆盖 1,537、6,145 和 15,361 个周期。

当目标帧的时刻已从两组记录中移除时，适配器保留已确认的下界。此时可能少计一帧，按完整周期续播的宿主可能重播该周期。

设备验收时可逐次记录 `inOutputTime.mSampleTime - inNow.mSampleTime`，核对实际输出提前量。[I/O 缓冲帧数](#当前缓冲与延迟)、[安全偏移](https://developer.apple.com/documentation/coreaudio/audiohardwaredevice/outputsafetyoffset)和[流延迟](https://developer.apple.com/documentation/coreaudio/audiohardwarestream/latency)分别描述单次缓冲容量、相对硬件位置的安全写入距离和音频流的延迟。实际待播量还取决于已提交帧的输出时刻。

例如独立 AC-3 帧每个占 1,536 个 HAL 帧，本次运行可从索引 `elapsed_frames / 1536` 对应的 AU 恢复，索引已到末尾时结束。E-AC-3 需按完整突发的组成选择重启位置。MAT 还要回到可独立解码的 TrueHD major sync。外部功放是否已播放至该位置需另行测量。

设备启动和停机都可能触发 [`kAudioDevicePropertyDeviceIsRunning`](https://developer.apple.com/documentation/coreaudio/kaudiodevicepropertydeviceisrunning) 通知。[监听器可能在 I/O 线程执行](https://developer.apple.com/documentation/coreaudio/audioobjectaddpropertylistenerblock(_:_:_:_:))，因此只设置原子标志。控制线程在 `AudioDeviceStart` 成功后、每次 `status()` 时和主动停机前检查标志，查询设备时钟后再检查一次。收到变化才向 HAL 查询当前运行状态。设备仍在运行时继续交付。设备已停止或查询失败时报告 `interrupted`，即使此后再无 I/O 回调，轮询宿主也能进入清理流程。多次通知合并查询当前值，短暂停机后已恢复的流仍按样本时钟检查连续性。[`kAudioDevicePropertyIOStoppedAbnormally`](https://developer.apple.com/documentation/coreaudio/kaudiodevicepropertyiostoppedabnormally) 仍直接触发中断。

| 状态 | 含义与处理 |
| --- | --- |
| `running`、`drained`、`stopped` | 正在交付或等待末帧、载波排空、主动停止。 |
| `busy` | 已有一次启动尚未停止。保留原会话，先调用 `stop()`。 |
| `invalid_source` | 队列缺少完整周期、起始位置不符、输入与请求不匹配或传输读取失败。检查 ABI 版本、队列、采样率和格式 ID。逐节目交付时还需检查声道位置、JOC 辅助区标志和上次停机位置。 |
| `unavailable` | 路线不满足启动条件或 HAL 设置失败。检查所选 ID、当前格式和独占状态。 |
| `interrupted` | 设备 I/O 已停止或运行状态查询失败，设备时钟查询失败，收到路由、独占权、格式、服务重启或过载通知，或回调缓冲已不适用。 |
| `discontinuity` | 样本时钟无效、设备读数回退、回调开始时钟回退或停滞、错过调度时刻、输出时刻偏离预期至少半帧或队列位置跳变。 |
| `underrun` | 已用完已发布周期，生产端尚未完成。检查预装深度和生产速度。 |

启动检查保留队首位置，首次回调才消费队列。中断后停止交付新数据。恢复时停止两端，完成清理，重新确认设备、流 ID、格式 ID 及独占路线，重置队列，从完整 AU 重新预装并启动。TrueHD 从 major sync 重新建立时钟。宿主按媒体时钟选择恢复位置，已送入回调的帧数和接收端已播放的帧数须分别处理。

### 工作线程超时

HAL 回调和通知同时停顿时，[工作线程示例](../../examples/coreaudio_ac3.cpp)按 `std::chrono::steady_clock` 判断交付是否停滞。`send_iec` 与 `send_ac3` 的最后一个参数可传 `SendTimeouts`，省略时使用下表默认值。宿主可按设备的启动时延、最大回调间隔和输出提前量分别设置余量。

| 阶段 | 默认值 | 等待目标 |
| --- | ---: | --- |
| `startup_ms` | 5,000 ms | 从 `start` 返回起等待首批提交 |
| `progress_ms` | 2,000 ms | 后续 `submitted_frames` 增长 |
| `drain_ms` | 2,000 ms | 生产端 `finish` 成功且已提交全部载波帧，等待 HAL 时钟到达末帧并报告 `drained` |

工作线程每轮休眠 2 ms，轮询时优先处理终态、取消和已观察到的进度。生产端按每个已发布突发的字节数除以 4 累计 HAL 帧，包括 `finish` 生成的 MAT 尾部。只有交付计数推进才重新计时。等待达到上限时示例调用 `stop()`，将主动停止报告为 `interrupted`，并保留实际交付量、首帧时钟、HAL 错误和清理状态。停机前若回调已进入终态，则保留该终态。上限覆盖轮询等待，线程调度和 HAL 同步调用耗时另计。直接使用适配器的宿主自行管理超时。

系统对象的 [`kAudioHardwarePropertyServiceRestarted`](https://developer.apple.com/documentation/coreaudio/kaudiohardwarepropertyservicerestarted) 通知标识 HAL 服务重置。按 macOS SDK 的 `AudioHardware.h` 约定，宿主需重建设备缓存、独占权、流配置和属性监听。适配器先注册服务监听，最后注销它。[通知](https://developer.apple.com/documentation/coreaudio/audioobjectaddpropertylistenerblock(_:_:_:_:))可能在新注册完成后才抵达。`stop()` 等待在途读取结束，逐个注销 I/O 回调和属性监听。服务监听自身收到重启通知，且注销时系统对象已失效，才可结束该项清理。通知延迟期间可能已在新服务建立设备和流回调，需单独核对。

拔线、更换输出流或服务重启后，如果注销 I/O 回调或监听时 HAL 报告相应 ID 已失效，控制线程通过 [`AudioObjectGetPropertyData`](https://developer.apple.com/documentation/coreaudio/audioobjectgetpropertydata%28_%3A_%3A_%3A_%3A_%3A_%3A%29) 读取同一对象的 `kAudioObjectPropertyClass`。再次收到匹配的无效 ID 错误即可结束该对象的清理，首个错误仍保留在 `os_status`。同一个 ID 可能已被新设备或新流复用。属性可读或返回其他错误时保留 `cleanup_pending`，等待注销成功或确认对象已消失。若 ID 持续可读且注销持续失败，重启会一直返回 `busy`。

### 离线验证

[回调测试](../../tests/hdmi_ac3_tests.cpp)使用实际传输队列，逐字节核对四个 AC-3、两个 E-AC-3 和三个 MAT 1.0 周期，验证首帧、余量、排空、欠载、时钟跳变和中断。MAT 向量含跨分隔标记与周期边界的 AU，变长请求可停在一个八通道帧内部。另在 512 帧和 257 帧回调中模拟路由丢失与输出时刻跳过一帧，宿主按最后一次正常回调的当前样本时间续播。回调会预取超过 `submitted_frames` 的队列数据，恢复位置不依据队列读指针。续播结果与不中断交付的拼接逐字节相同。

单周期 MAT 测试先交付 15,359 帧，再单独请求最后一帧。首时刻为 $1024.5$ 或两侧相邻的浮点数，末帧时刻取 16,383 或 16,384。提前或延后 $0.5-2^{-42}$ 帧时，全部 61,440 字节与载波一致，末帧结束时可排空。偏差达到或超过半帧时，提交量保持在 15,359 帧。

[macOS 生命周期测试](../../tests/hdmi_coreaudio_tests.cpp)提供模拟 HAL，按表中六个 ID 逐一核对回调输出和排空时刻，覆盖末块恰好填满和仅写入有效前缀、末块时刻提前或延后四分之一帧，并验证格式错配、注册失败后的回收、拔线、输出流替换、ID 复用、旧回调失效与重新启动。服务重置覆盖注册期间、运行期间与清理重试期间，含延迟通知后仍需注销的 I/O 回调、设备、流和系统监听。注册期间收到路由变化后，适配器停止添加后续监听。格式复核期间收到变化时，适配器在创建 I/O 回调前退出。两种情况下均核对已注册资源的回收和重启后的首块字节。该测试只链接传输库和系统运行库。掉线恢复用例在第 1、6、11 个 512 帧回调后拔出设备，`stop_with_clock()` 完成清理，宿主按拔线前 HAL 已确认的完整帧数取所在 AU 重新预装，在重新接入、沿用原 ID 的设备上启动。拔线前收到的、该 AU 之前的字节，加上新一轮的全部字节，与不中断的交付逐字节相同。续播索引来自停止时的快照。另在六种格式的首个 IEC 周期结束前后偏移四分之一帧，核对已过帧数和清理重试。

六种格式另测末包交付后没有后续回调的情况。末块恰好填满时，输出时刻比标称值晚四分之一帧。末块留有 128 帧余量时，输出时刻提前四分之一帧。模拟设备的样本时间分别取末帧终点之前最接近的浮点数和终点本身，轮询依次得到 `running` 和 `drained`。

主动切换时，四次 AC-3 回调共提交 2,048 帧，队列已预取 3,072 帧，末次回调唤醒时已过 1,408 帧。停机查询时的实际样本时间落在第 1,536 帧边界前后四分之一帧和边界本身。宿主按已过的完整帧数选择重启 AU，切换后拼接的载波与连续交付逐字节相同。另测查询期间到达的新回调、停机通知、时钟回退、查询失败、缺少样本时间、队尾晚于末次回调发布和清理重试。

另一组切换将第二次回调推迟 0.25 帧。第三次回调完成首个 AU，调度偏移分别为 −0.25、0、+0.125 帧。停机时取该 AU 实际终点及两侧相邻的浮点数。终点前已过 1,535 帧，到达终点或其后已过 1,536 帧。九组续播按各自的 AU 起点重新预装，拼接后的 24,576 字节均与连续交付一致。

模拟 HAL 另将输出提前量增加两个 AC-3 周期。七次回调共提交 3,584 帧，前两个周期分别提前和推迟 0.25 帧结束。停机时钟取第一个周期的实际终点、前一个可表示时刻和终点后 0.25 帧。三次重开均按正确的 AU 起点续播。

模拟 HAL 分别排入 3 个和 129 个 AC-3 周期，前两个周期和末周期逐帧改变输出偏移。首周期提前 0.25 帧结束，逐次写入记录已被覆盖。主动停止取设备读数，拔线取末次有效回调的唤醒时刻。两种情况下，终点前一个可表示时刻均已过 1,535 帧，终点及其后一个可表示时刻均已过 1,536 帧。12 次重新预装后拼接的载波与连续交付一致。

交付器另测 1,538 个完整 AC-3 周期和一帧。首周期的时刻已被覆盖，进度按保守下界计算。第二周期仍按其实际终点确认。跨零用例让第二周期末帧从 ±0.5 向零相邻的浮点数开始，核对还原起点后对终点两侧的判断。

欠载测试在同一条 AC-3 路线上提交 1,536 帧。下一次回调确认已过 1,408 帧，队列暂时为空。原设备仍运行时，停机查询确认已过完整的 1,536 帧，清理重试保留该读数。设备已停、输出流提前替换、查询中替换或查询失败时，均保留 1,408 帧。另在欠载后补入第二个 AU 并继续回调。时钟连续且经过末帧后换流，确认 1,536 帧。输出时刻跳过一帧，进度保持在 1,408 帧。两种情况下第二个 AU 均留在队首。七组测试按各自确认的完整 AU 重开，拼接结果均与连续交付的 24,576 字节一致。

逐节目测试在三个 E-AC-3 格式 ID 上交付五段节目，共六个周期。单独改变 JOC 辅助区标志，以及保持七声道、相同 Pc/Pd 和 JOC 标志，仅把后环绕换成前高声道。回调分别恰好填满和留有 257 帧余量，末次写入偏移 ±0.25 帧。HAL 时钟在实际终点前一个可表示时刻仍为 `running`，到达终点时为 `drained`。清理与协商重试后，五段拼接与连续载波的 147,456 字节逐一相同。

路线预检覆盖六种格式 ID、独占权变化和物理格式读取失败。五段节目逐段先试错配 ID，再试当前 ID。每段只注册一组监听。预检通过后改变虚拟格式，启动仍会拒绝该路线。恢复格式后可从原队首继续交付。

另测主动停机时发布新节目、欠载后在停机查询中发布和清理后发布。三组均从原队列的第 6,144 帧续播，拼接结果与连续载波的 49,152 字节一致。时钟差一帧、预取余下 257 帧、欠载后设备停转、队首已移动或另一个队列恰好具有相同帧号时，续播均返回 `invalid_source`。

一次设备查询期间，下一次回调将已过帧数推进到 6,016。随后设备读数虽然比前次查询更晚，仍比该回调的唤醒时刻早一个可表示的时间步。适配器报告 `discontinuity`，保留 6,016 帧，第二个节目留在队首。读数与唤醒时刻相等时，设备时钟可继续确认余下 128 帧，续播后两个节目的 49,152 字节与连续载波一致。

并发停机测试在欠载后的回调开始校验时暂停该线程。控制线程关闭入口后，已有回调可确认末帧，也可报告时间戳失效。关闭前的回调重叠会使时钟失效，关闭后到达的额外回调保持快照和队首位置。

两条 MAT 路线各测试单独收到 I/O 停止通知及状态查询失败的情况。首个回调交付 257 个双通道帧，队列已预取 384 个八通道帧。此后暂停回调，控制线程从 `status()` 取得中断状态和实际交付的 257 帧。清理后从主同步头重新预装，重开时从新的样本时间起算，三个完整周期的 46,080 个双通道帧逐字节吻合。另测启动时的首次状态查询失败和注销失败同时发生，首个错误保留，清理可重试。

工作线程另用可控时钟测试六个格式 ID。启动、连续交付和排空上限分别设为 200、40 和 100 ms。覆盖首次回调缺失、交付 257 帧后停止回调和通知、注销失败后重试、到期时取消，以及最末回调只写部分缓冲。末帧等待在 99 ms 收到排空确认时正常结束，100 ms 仍无进度时中断。重开后逐字节核对载波，包括长于队列容量的 11 周期 AC-3 和含尾部的 3 周期 MAT。

```sh
cmake --build build --target ooa_hdmi_ac3_tests ooa_hdmi_coreaudio_tests
ctest --test-dir build -R '^ooa\.hdmi_(ac3|coreaudio)$' --output-on-failure
```

真实 CoreAudio.framework 路径仅做编译和链接验证。设备协商、通知时序、驱动实际交付、接收端解码和可听输出均待硬件验证。
