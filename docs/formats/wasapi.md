# Windows WASAPI 独占输出

`ooa::wasapi::Output` 在宿主工作线程上把 [IEC 61937 队列](../TRANSPORT_API.md#按帧读取载波)交给指定的 Windows 播放端点。它单独链接为 C++20 静态库，使用 `ooa_transport_get_api(1, 5, ...)` 协商传输接口。默认播放和端点查询要求传输 ABI 1.5，显式按 JOC 声明切换要求 1.9。设备查询、原码交付和 PCM 解码可分别部署。独占输出会占用端点，宿主负责取得用户选择、管理前后台切换并提供退出原码输出的方式。

## 构建与安装

在 Windows 桌面工程中使用同一套 C++ 工具链和运行库构建适配器与宿主。安装时一并提供传输共享库及其运行时依赖。

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target ooa_wasapi ooa_wasapi_example
cmake --install build --config Release --component transport --prefix C:/sdk
cmake --install build --config Release --component wasapi --prefix C:/sdk
```

宿主将安装前缀加入 `CMAKE_PREFIX_PATH`，包含 `<ooa/wasapi.hpp>`。目标传递 C++20、传输共享库和 `ole32` 依赖。

```cmake
find_package(OOAWASAPI CONFIG REQUIRED)
target_link_libraries(player PRIVATE OOA::wasapi)
```

[工作线程示例](../../examples/wasapi.cpp)提供 `send_iec61937` 函数。构建与安装仅准备文件。运行时，宿主显式传入 UTF-16 端点 ID、已预装的传输句柄、节目配置和取消标志。最后一个可选参数指定 WASAPI 子类型。

## 节目与载波

宿主用 `Output::Settings` 指明已选节目的采样率 `content_rate_hz`、[WAVE 扬声器掩码](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/channel-mask) `speaker_mask` 和可选的 `average_bytes_per_sec`。适配器根据首个 IEC 周期的元数据构造与[离线工具](hdmi.md)相同的 [52 字节格式](https://learn.microsoft.com/en-us/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions)。其中 `dwEncodedSamplesPerSec` 和 `dwEncodedChannelCount` 描述解码后的节目，`carrier_channels` 表示每帧载波字数。适配器在读取每个 IEC 周期前，用非零的 `source_rate_hz` 和 `source_channels` 分别核对节目采样率和掩码的置位数。值为零的字段由宿主按实际节目确定。具体扬声器身份和所选扩展由宿主核实，节目配置在播放期间须保持一致。

| 队列数据 | 允许的输出 | 节目采样率检查 |
| --- | --- | --- |
| AC-3 | 双路 | 等于载波时钟 |
| E-AC-3 | 双路，排除 128 kHz 载波 | 载波时钟的四分之一 |
| DTS Core，含提取的兼容 Core | 双路，类型 I、II、III 可变周期 | 普通 Core、XCH 和 XXCH 使用 Core 时钟。扩展采样率未确定时允许 Core 时钟或两倍 |
| DTS-HD | 八路 176.4 或 192 kHz，类型 IV 单突发 | DTS-HD 采样率表和首周期整数样本约束 |
| TrueHD | 八路 176.4 或 192 kHz，默认使用 MAT 1.0 描述符，可显式选择 2.0 或 2.1 | 使用封装器从 FBA 主同步头取得的采样率 |

双路 DTS-HD、DTS-UHD 多突发及 MAT 2.0/2.1 实时编码均在此路径之外。

## DD+ Atmos 与 MAT 子类型查询

`ooa hdmi --wasapi-format` 可离线生成同一份 E-AC-3 载波的两种候选描述符。下例的节目为 48 kHz、5.0，载波为 192 kHz、双路。

```sh
build/ooa hdmi --wasapi-format room.iec 48000 0x37
build/ooa hdmi --wasapi-format room.iec 48000 0x37 --eac3-atmos
```

默认的 `requested.eac3_subformat` 为 `ddplus`。在命令末尾加 `--eac3-atmos` 时，该字段为 `ddplus_atmos`，[子类型 GUID](https://github.com/microsoft/win32metadata/blob/f1ccbb0019072335b0142cc6d140127d203d034a/generation/WinSDK/RecompiledIdlHeaders/shared/ksmedia.h#L3516-L3524) 的首字段从 `0000000a` 变为 `0000010a`。两者共用节目参数和载波校验，`input.format` 均为 `eac3`。Windows 上将 `--wasapi-format` 换成 `--check` 可分别查询驱动。该选项仅选择查询格式，码流中的 JOC 和[接收端的 EDID 声明](hdmi.md#接收端-edid)需独立核对。`Output::start` 使用默认 DD+ 描述符。

TrueHD 输入可用 [`--mat-version`](hdmi.md#windows-描述符与端点查询) 分别查询 1.0、2.0 和 2.1。[微软的三个示例](https://learn.microsoft.com/en-us/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions#dolby-truehd-mat)都使用 TrueHD 节目。[实时 MAT 2.0](hdmi.md#mat-20-实时编码) 另需把对象 PCM 和元数据编码成包。[Microsoft Spatial Sound](https://learn.microsoft.com/en-us/windows/win32/coreaudio/spatial-sound) 允许应用向系统提交对象音频和位置，[GetBuffer](https://learn.microsoft.com/en-us/windows/win32/api/spatialaudioclient/nf-spatialaudioclient-ispatialaudioobjectbase-getbuffer) 提供写入缓冲，[GetService](https://learn.microsoft.com/en-us/windows/win32/api/spatialaudioclient/nf-spatialaudioclient-ispatialaudioobjectrenderstreambase-getservice) 提供播放时钟和音量服务。公开接口未列出向应用返回 MAT 码流的途径。

### 按队首周期查询端点

已初始化 COM 的宿主工作线程可直接用预装队列查询指定播放端点。[示例中的 `query_truehd_versions`](../../examples/wasapi.cpp)逐一查询三个 MAT 子类型。各版本的答复独立，宿主可以分别展示。

```cpp
using ooa::wasapi::Output;
Output output;
const auto playback = output.probe(endpoint_id, queue, settings);
const auto mat21 = output.probe(endpoint_id, queue, settings, Output::Subformat::mat_2_1);
```

`probe` 从队首快照构造描述符。它可查询新队列的第 0 帧，也可查询同一 `Output` 在[节目切换时保留的队首](#末包时钟和恢复)。若新节目在旧端点停止后才发布，宿主可等首个周期入队后逐个查询候选端点，再选定一个端点续播。

默认的 `Subformat::standard` 与 `start` 一致。对 E-AC-3 可分别查询 `ddplus` 和 `ddplus_atmos`，对 TrueHD 可显式查询 `mat_1_0`、`mat_2_0`、`mat_2_1`。查询在 [IsFormatSupported](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-isformatsupported) 和 [GetDevicePeriod](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-getdeviceperiod) 后释放客户端，队列读取位置、节目边界和当前播放状态保持原样。`requested_frames` 和 `total_frames` 仅在启动或续播时使用。

| `Output::Probe::Result` | 含义 |
| --- | --- |
| `supported` | 驱动接受描述符。`hresult == 0` 时，`minimum_period_100ns` 给出独占模式最短周期。读取周期失败时保留格式答复，`hresult` 给出该次错误，周期字段为零。 |
| `unsupported` | 驱动明确拒绝该描述符，`hresult` 为 `AUDCLNT_E_UNSUPPORTED_FORMAT`。 |
| `unavailable` | 端点 ID 为空、端点失效或系统查询失败，`hresult` 保留系统错误码。 |
| `invalid_source` | 队首缺少可用的第 0 帧或保留的节目边界，跳过端点查询。 |
| `invalid_request` | 所选节目、子类型及载波无法构成有效描述符，跳过端点查询。 |
| `busy` | 同一 `Output` 正在交付。 |

### 选择 DD+ 播放描述符

使用 `OOA_TRANSPORT_AC3` 队列预装完整 E-AC-3 AU。传输 ABI 1.9 的 [`peek_output_info`](../TRANSPORT_API.md#e-ac-3-队首声明) 区分 Type A 标记和同一辅助区内的 JOC/OAMD 证据。驱动查询独立于这两项。宿主选择 DD+ Atmos 时，需在接收端的[同一条 E-AC-3 SAD](hdmi.md#接收端-edid) 中核对节目采样率、声道上限和 JOC 位，并确认实际节目及所选声道配置。

| `Output::Subformat` | E-AC-3 请求 | 允许交付的周期 |
| --- | --- | --- |
| `standard`（默认） | 普通 DD+ | 全部，允许声明随周期改变。 |
| `ddplus` | 普通 DD+ | `OOA_TRANSPORT_EAC3_JOC_AUX` 位为零。 |
| `ddplus_atmos` | DD+ Atmos | `OOA_TRANSPORT_EAC3_JOC_AUX` 位为一。仅有 Type A 标记时仍需使用普通 DD+。 |

两种显式模式都用 `eac3_channel_map` 核对 WAVE 扬声器位置。存在独立后环绕对时，Ls/Rs 使用侧方位，Lrs/Rrs 使用后方位。仅有 Ls/Rs 时，可整对使用侧方位或传统后方位。首周期的已知位置与请求冲突时，`probe` 返回 `invalid_request`。启动和续播要求完整、可映射的位置表。传输 ABI 1.5 至 1.8、位置未知、缺少 WAVE 对应位（如 LFE2）或队首证据与请求冲突时返回 `unsupported_format`，保留队首。

| 节目 | E-AC-3 位置表 | 可选 WAVE 掩码 |
| --- | --- | --- |
| 5.0 | `0xf800` | `0x37`、`0x607` |
| 7.0 后环绕 | `0xfa00` | `0x637` |
| 5.0.2 前高 | `0xf810` | `0x5037`、`0x5607` |

有 LFE 时，表中 E-AC-3 位置加 `0x1`，WAVE 掩码加 `0x8`。显式播放逐个 IEC 周期检查位置表和 JOC 辅助区标志。即使节目采样率、声道数、Pc 和 Pd 全部相同，任一项改变时仍把下一周期留在队首，排空当前已提交缓冲，按[末包规则](#末包时钟和恢复)返回 `discontinuity`。旧的 `start` 和 `resume_programme` 均选用 `standard`，具体扬声器位置由宿主核对。

下面从一段 48 kHz、5.0 的 DD+ Atmos 请求开始，接续同规格的普通 DD+。示例假定两段都已由宿主核对，设备缓冲可整除各段时长。

```cpp
using ooa::wasapi::Output;
using enum Output::Subformat;
Output output;
const Output::Settings settings{48000, 0x37};
auto status = output.start_with_subformat(endpoint_id, queue, settings, ddplus_atmos);
while (status.state == Output::State::running) status = output.pump();
if (status.state == Output::State::discontinuity && !status.trailing_frames && !status.hresult) {
    status = output.resume_programme_with_subformat(endpoint_id, queue, settings, ddplus);
    while (status.state == Output::State::running) status = output.pump();
}
```

两种请求交付同一份压缩数据。JOC 熵码、对象重构与接收端实际发声需独立验证。仅在音频块 `skipfld` 中提供对象载荷的节目可继续使用 `standard`。

### 选择 TrueHD 播放描述符

[微软列出的三个 MAT 子类型](https://learn.microsoft.com/en-us/windows/win32/coreaudio/representing-formats-for-iec-61937-transmissions#dolby-truehd-mat)都允许 TrueHD，驱动对各版本的支持需分别确认。宿主需另行核对[接收端 EDID](hdmi.md#接收端-edid)。若 `sad_match` 为 `mat_pcm_only`，接收端仅声明 MAT PCM，宿主应排除这条 TrueHD 路线，即使 Windows 接受了所选描述符。

确认接收端支持所选 TrueHD 节目后，宿主可调用 `start_with_subformat` 指定驱动描述符。下例使用 96 kHz 7.1 节目，已将完整的 FBA 访问单元预装至 `OOA_TRANSPORT_TRUEHD_MAT` 队列。

```cpp
using ooa::wasapi::Output;
Output output;
const auto status = output.start_with_subformat(
    endpoint_id, queue, {96000, 0x63f}, Output::Subformat::mat_2_1);
```

每次启动单独协商该描述符。驱动拒绝时返回 `unsupported_format`，队列保留在第 0 帧，宿主可改选版本重试。`start(endpoint_id, queue, settings)` 沿用三参数签名，等同于指定 `Subformat::standard`，对 TrueHD 请求 MAT 1.0。三种选择都原样交付队列中的 TrueHD 载波。对象 PCM 编码及实际接收端验收另行验证。

其他载波请求 MAT 子类型时，启动在查询端点前返回 `unsupported_format`。

## 启动和逐包交付

1. 使用适配器链接的同一份传输库创建队列。生产线程调用 `prepare_output`，预装至少一个实际设备缓冲所需的完整 IEC 周期，随后持续 `push`，在末尾调用 `finish`。遇到 `OUTPUT_FULL` 时保留当前输入并重试。消费端只用 `read_output` 接收数据。
2. 在同一个已初始化 COM 的工作线程上创建、调用和销毁适配器。`start` 和 `start_with_subformat` 通过 `peek_output_info`（旧库为 `peek_output`）读取首周期描述，要求下一帧位置为零。格式协商、连接或首次 `GetBuffer` 失败时，宿主可复用原队列换端点重试。取得首个完整缓冲后才开始读取载波。读取后的失败可检查[首包重试](#首包重试)条件。适配器只获取指定的播放端点，要求 [IsFormatSupported](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-isformatsupported) 精确接受独占格式。选定端点失效时由宿主决定新的输出路线。
3. `requested_frames` 按载波帧计，零表示首个 IEC 周期。按 [Initialize 的独占事件约定](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-initialize)，缓冲时长和调度周期相等。Windows 将含小数帧的缓冲请求向上取整。适配器先将请求时长向下取整到 100 纳秒，再取该值与设备最短周期中的较大值。驱动要求对齐时读取建议帧数，释放原音频客户端，重新激活、核对格式，按微软指定的四舍五入公式重试一次。最终的 `buffer_frames` 来自成功初始化后的 [GetBufferSize](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-getbuffersize)。
4. 适配器注册[自动复位事件](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-seteventhandle)，在 `Start` 前写入第一个完整缓冲。返回 `running` 后持续调用 `pump()`。每次等待一个事件，再从队列备齐整包，随后才调用 `GetBuffer`、复制和 [ReleaseBuffer](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiorenderclient-releasebuffer)。一个缓冲可以跨 IEC 周期，逐字节保留载波内容。若 [GetBuffer](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiorenderclient-getbuffer) 返回 `AUDCLNT_E_BUFFER_ERROR`，保留当前包到下一次事件重试一次，连续失败则结束交付。宿主负责工作线程调度，避免在相邻两次 `pump` 之间执行耗时任务。
5. `stop()` 取消活动流并返回[停机时钟](#主动切换端点)。终态已释放端点、音频客户端、服务接口和事件，重复停止保留终态。再次启动活动对象会返回 `busy`，原交付继续。宿主在生产和消费都停止后才重置或销毁队列。

以 100 纳秒为单位，48 kHz 下 512 帧的时长为 $320000/3$。设备最短周期为 4 ms 时，传给 `Initialize` 的值为 106,666，向上取整到整帧后得到 512 帧。若传入 106,667，同样换算会得到 513 帧，1,536 帧的 AC-3 周期会留下 510 帧余量。

### 首包重试

[IAudioClient::Start](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-start) 启动端点的数据传输和时钟。首次 `ReleaseBuffer` 或 `Start` 失败时，队列读指针已前进，适配器保留已取出的载波。若预装时遇到队尾、暂时缺数据或下一节目，适配器保留本节目已读出的部分，`trailing_frames` 给出帧数。

启动或续播失败后，用同一个 `Output` 查询 `can_retry_start()`。返回真时，宿主可选择兼容端点、调整缓冲时长或等待生产端补齐数据，再显式重试。

`probe_retry_start(endpoint_id, queue)` 使用保留首包的节目参数、子类型和声明向候选端点查询格式与最短周期。即使队首已经进入下一节目、暂时缺数据或已排空，查询的都是原节目。该调用沿用 [`Probe` 的返回值](#按队首周期查询端点)，保留首包、上次启动状态及队列位置。常规 `probe` 仍只接受新队列或已排空的节目边界。

以下示例在首包跨越节目边界或文件尾部时，按保留的帧数再请求一次。实际缓冲以 [`GetBufferSize`](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-getbuffersize) 为准。宿主也可按设备最短周期和缓冲对齐要求，选择能整除节目总帧数的较短候选值。

```cpp
using ooa::wasapi::Output;
auto status = output.start(endpoint_id, queue, settings);
if (output.can_retry_start() && (status.state == Output::State::discontinuity ||
                                 status.state == Output::State::incomplete_packet)) {
    const auto candidate = output.probe_retry_start(endpoint_id, queue);
    if (candidate.result == Output::Probe::Result::supported && !candidate.hresult)
        status = output.retry_start_with_frames(endpoint_id, queue, status.trailing_frames);
}
```

`retry_start(endpoint_id, queue)` 复用原首包的声明、全部 `Settings` 和子类型。`retry_start_with_frames(endpoint_id, queue, requested_frames)` 仅替换本次请求的载波帧数。传零时请求原节目首个 IEC 周期的帧数。若这次重试也失败，普通 `retry_start` 仍使用最初的请求。两种重试均保持原节目长度 `total_frames`，重新协商端点、设备缓冲和时钟。

缓冲较小时按顺序拆分保留的载波，较大时从当前队首补齐。每次重试单独计数。首次释放缓冲成功后若 `Start` 失败，原状态的 `submitted_frames` 含这个整包，重试仍从首帧开始。再次失败可重新查询 `can_retry_start()`。若同一端点按原请求反复返回过大的缓冲，可缩短请求或选择其他端点。

重试期间须维持同一队列的独占读取权。传入其他队列或缺少保留数据时返回 `invalid_source`，活动流返回 `busy`。放弃重试时调用 `stop()` 释放保留数据，再停止生产、重置或销毁队列。进入 `running` 后的中断按播放时钟恢复。

## 末包、时钟和恢复

独占事件模式每次必须释放整包。文件输入可将当前节目的精确载波帧数填入 `total_frames`。若除以 `buffer_frames` 有余数，启动前返回 `incomplete_packet` 和 `trailing_frames`，提交数为零。

队列结束或检测到节目切换时，适配器用 `submitted_frames + trailing_frames` 核对非零的 `total_frames`。实际长度与声明不符时返回 `invalid_source`。若旧流已启动，按[停机时钟](#设备位置与低精度读数)保留已播放的位置。若下一节目已入队，其首周期仍在队首。此时 `probe` 和 `resume_programme` 均拒绝该非零起点，宿主需停止生产、重置队列并重新预装。

流式输入把 `total_frames` 留为零。收到 `END` 后，不足一包的余帧跳过提交，等待已提交数据排空后返回 `incomplete_packet`，`trailing_frames` 给出未提交帧数。此时最后一个 IEC 周期可能只交付了前缀。宿主可按可整除的设备缓冲长度重开，或选择另一条交付路径。节目长度未知或还有帧待提交时，队列暂时无法供齐整包会立即返回 `underrun`。

若非零的 `total_frames` 已全部提交且恰好读完一个 IEC 周期，生产端可能稍后才调用 `finish` 或发布下一节目。此时即使队列暂时为空，`pump()` 仍按本次调用的[时钟期限](#设备位置与低精度读数)等待已提交数据排空。时钟到达末帧终点后，适配器复核一次队首，随即停机并返回。

| 复核时的队首 | 返回状态 |
| --- | --- |
| 生产端已结束，队列已空 | `drained` |
| 新节目首周期 | `discontinuity`，停机成功后可重新协商 |
| 原节目的后续周期 | `invalid_source`，实际长度超出声明 |
| 生产端仍在工作，队列暂时为空 | `underrun`，停机成功后保留已确认的节目终点 |

若首周期的节目参数与请求冲突，启动入口返回 `unsupported_format`。若后续周期与已协商的节目参数冲突，适配器将该周期留在队首。通过长度核对后，适配器等待已提交的整包排空，返回 `discontinuity`。此时 `trailing_frames` 表示从旧节目读出、因不足整包而未提交的帧数。预装首包期间遇到这种切换时，端点尚未启动，`submitted_frames` 为零。

当 `pump()` 因节目采样率、声道数或显式 DD+ 模式的位置表、JOC 声明变化返回 `discontinuity`，适配器在旧节目已完整提交、播放时钟确认排空且停机成功后，保留下一节目的 IEC 起点。确认末帧可来自事件唤醒、低精度读数后的重读或排空轮询。即使首次有效读数已超过旧节目终点，下一节目仍从自身首帧起播。两次端点启动之间可能有时间间隔。

末次事件缺失、排空超时或队列欠载时，`pump()` 也可在[停机取时](#设备位置与低精度读数)后确认旧节目的终点。适配器保留原终态和首个错误码，例如事件等待超时仍返回 `timeout` 和对应的 `hresult`。旧节目若声明了 `total_frames`，提交量须与声明相等。

**时钟在末帧之后失效时，已确认的播放位置仍可用于切换节目。** [`GetPosition` 返回 `S_FALSE`](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclock-getposition#remarks) 时读数有效，重读仅用于提高精度。若重读或停机后的取时失败，适配器沿用最后一对有效的设备位置和性能计数器时间。续播要求旧端点 `Stop` 成功、两项读数均单调不减，且设备位置已覆盖全部提交帧。即使只差一个设备刻度，也须按原节目重新定位。

**下一节目可以在停机后发布。** 旧端点已排空并成功停机时，若队列复核结果为 `OOA_TRANSPORT_NEED_INPUT`，适配器记录原队列和旧节目的终点。此时 `probe` 和 `resume_programme` 返回 `invalid_source`，保留该位置。生产端在同一队列发布下一周期后，宿主可再次调用任一入口。适配器用旧节目参数核对以下两项，随后按该周期的快照协商新端点。

- 队首位置恰好等于旧节目起点加提交量。待重试的整包、尚未交付的预装数据和不足一包的余帧都会使读指针超前。
- 新周期的节目采样率、声道数或显式 DD+ 模式绑定的扬声器位置、JOC 声明发生变化。若队首仍是原节目，宿主按播放位置重新预装。

宿主可在 `discontinuity`、`timeout`、`underrun`、时钟失效导致的 `interrupted` 或事件等待失败后用 `probe` 确认是否可续播。设备时钟回退、队列更换或上述条件不符时，`probe` 对该非零起点返回 `invalid_source`。

宿主保持同一队列的独占读取权和当前读指针，可在同一 `Output` 上用新节目参数查询候选端点，再调用 `resume_programme(endpoint_id, queue, settings)`。这一入口重新协商选定端点的 `Subformat::standard` 描述符。需要指定子类型时调用 `resume_programme_with_subformat(endpoint_id, queue, settings, format)`。队列的载波位置保持连续，设备时钟、`submitted_frames` 和可选的 `total_frames` 从新节目起算。截至首次 `GetBuffer` 返回成功之前，失败均保留原队列的节目起点。取得缓冲后若启动失败，可检查[首包重试](#首包重试)条件。`stop()` 会清除保留的边界。

宿主需保留重新定位所需的 AU。若旧节目留有余帧、停机失败、时钟回退或最后有效位置尚未覆盖旧节目，应停下生产线程，重置队列并按目标节目重新预装和协商。计划内的切换可预先分段，分别选择整除各段长度的设备缓冲。同一队列从启动到重置保持固定的载波采样率。若节目从 44.1 kHz 的 DD+ 切到 48 kHz 的 DD+，载波从 176.4 kHz 改为 192 kHz，即使沿用同一端点 ID，也需重置队列或另建队列，再调用 `start` 或 `start_with_subformat`。

### 设备位置与低精度读数

`submitted_frames` 仅计成功释放的完整缓冲，包含启动前预装，可能领先于硬件进度。`clock_position / (double)clock_frequency` 是 [IAudioClock 报告的流内秒数](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclock-getposition)，`qpc_100ns` 是该次测量对应的性能计数器时间。设备位置可暂时保持不变。

适配器按设备刻度与已提交载波帧数比较两个有理时间。整秒相同时，余下的载波帧换算为整刻度和余数。若末帧结束于两个刻度之间，前一刻度仍有音频待播，后一刻度已经越过边界。预取、排空和停机共用这一判断。

[`GetPosition` 返回 `S_FALSE`](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclock-getposition#remarks) 表示测量耗时较长，读数仍有效。适配器先核对并保存这次的位置与计数器时间，再尝试重读一次以提高精度。重读失败时保留第一组读数并报告失败码。每次成功读数都与紧邻的上一次比较，包括同一事件内的两次测量和停机读数。正常交付或主动停止时，任一值倒退均返回 `discontinuity`，保留回退前的读数。

队列首帧跳变时也会返回 `discontinuity`。整包交付至 `END` 后，最后一次 `pump` 等待设备时钟追上已提交时长才返回 `drained`。该时刻只描述 Windows 端点，接收端缓存、解码延迟和扬声器实际发声时刻仍需独立测量。

若唤醒时播放时钟已经越过已提交区间，且当前节目仍有待送数据，`pump` 返回 `discontinuity`，队列停在唤醒前的位置。上次因 `GetBuffer` 暂时失败而保留的整包已经离开队列，仍计作待送数据。宿主按最后确认的播放位置重新预装。若当前节目已全部提交，迟到的唤醒也可确认排空。到达队尾时返回 `drained`，到达[节目切换点](#末包时钟和恢复)时返回 `discontinuity` 并保留下一节目。

`pump(timeout_ms)` 接受 1 至 4,294,967,294 毫秒，默认 2,000 毫秒。一次调用的事件等待与末包排空共用同一截止时间。设备时钟的停滞时间从启动或上次观测到位置前进时算起，包含两次调用之间的间隔。适配器按本次 `timeout_ms` 扣除已停滞时间，余量用尽时停止交付，返回 `timeout`。[WaitForSingleObject](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitforsingleobject) 接收向上取整的剩余毫秒数。事件唤醒和排空轮询均在取得位置后按原始精度核对两个期限。两者到期前观测到位置前进时，按本次观测时间重新计算停滞期限。`S_FALSE` 读数和随后的重读分别计时。若仅性能计数器时间前进，停滞期限保持原值。单次 `pump` 的截止时间始终由调用起点决定。线程调度和驱动调用可能延迟实际返回。

运行中的 `pump()` 提前结束时，已提交的数据可能仍在播放。若原端点和时钟仍有效，适配器在 [`Stop` 冻结设备位置](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-stop)后读取[播放时钟](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclock-getposition)。这适用于超时、队列欠载、节目长度错误和设备缓冲交付失败。例如 [`GetBuffer` 连续返回 `AUDCLNT_E_BUFFER_ERROR`](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiorenderclient-getbuffer#remarks)时，保留 `unavailable` 和原错误码，更新前面各包的播放位置。待重试的包仍在已提交区间之外。宿主按[已提交帧数](#主动切换端点)限制续播位置。

设备失效、时钟读取失败、位置或性能计数器倒退时，适配器保留最后一对有效读数，跳过后续取时。截止时刻遇到读数回退，终态仍为 `timeout`。截止时刻取得的连续读数可用于续播定位。已确认排空时沿用确认末帧的读数。停机或取时失败时，`hresult` 保留首个系统错误。

主线程可通过工作线程的取消标志在两次调用之间停止交付。系统错误保留在 `hresult`。设备或资源失效、音频服务停止返回 `interrupted`，事件停止到达可能先触发 `timeout`。适配器在返回时已释放原端点，宿主按[微软指定端点的恢复流程](https://learn.microsoft.com/en-us/windows/win32/coreaudio/recovering-from-an-invalid-device-error)选择原端点或替换端点，重新协商格式和设备时钟。若旧节目已确认排空，按[节目边界](#末包时钟和恢复)尝试续播下一节目。若要继续原节目，宿主停下生产线程，重置队列，从可独立起播的 AU 重新预装，再调用 `start` 或 `start_with_subformat`。

### 主动切换端点

工作线程在两次 `pump()` 之间调用 `stop()` 时，适配器先通过 [`IAudioClient::Stop`](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclient-stop) 冻结旧流的位置，再读取 `IAudioClock::GetPosition`，最后释放端点。返回值中的 `clock_position` 和 `qpc_100ns` 来自这次读取。停止或读取失败时，`hresult` 记录失败码。位置或性能计数器回退时返回 `discontinuity`。两种情况都保留上次有效读数。已由 `pump()` 结束的流保留原终态及其时钟。

设备位置的单位由 [`GetFrequency`](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudioclock-getfrequency) 决定。以设备位置 $p$、设备频率 $f$、载波采样率 $r$ 和已提交帧数 $N$ 计算，已过的完整载波帧数为 $\min(N, \lfloor p r / f \rfloor)$。主动停止时，若设备时钟超过已提交区间，返回 `discontinuity` 并保留设备原始读数。宿主以已提交量为上限，按完整 AU 重新预装。TrueHD 需回到可独立起播的 major sync。排队等候重试的包只推进队列读指针。

## 验证范围

```sh
cmake --build build --config Release --target ooa_wasapi_tests
ctest --test-dir build -C Release -R '^ooa\.wasapi$' --output-on-failure
```

[模拟端点测试](../../tests/wasapi_tests.cpp)把自写 AU 送入真实传输队列，以离线检查器核对描述符，逐字节比较五类载波。测试覆盖节目参数冲突、协商失败后复用队列、驱动对齐、预装、跨周期、短读、时钟回退、设备失效和重开。可控时钟核对事件等待与排空共用的 100 毫秒预算，并验证跨两次调用的 80 毫秒停滞上限。

五个同规格 48 kHz 5.0 周期按普通 DD+、三个 DD+ Atmos、普通 DD+ 顺序交付。前后两个周期分别缺少 Type A 和辅助载荷。模拟端点先拒绝格式，再于首次取缓冲时失效。第三次协商后一次预装中间 18,432 帧，在启动失败时换端点，以 4,608 帧的缓冲按原子类型重试。三段排空后拼接的 122,880 字节与原载波相同。44.1 kHz 下另测切换时的 2,048 帧未提交余量和首包重试。

44.1 kHz 的 5.0 DD+ Atmos 切换到普通 DD+ 时，首段 6,144 个载波帧在 176.4 kHz 下的终点落在 10 MHz 设备时钟的第 348,299 和 348,300 个刻度之间。模拟端点分别在排空轮询、事件唤醒和低精度重读时确认第 348,300 个刻度。三组均成功协商下一节目，两段拼接的 49,152 字节与原载波一致。另按向上取整模型分配缓冲，44.1 和 48 kHz 的 DTS Core 首周期均使用完整的 512 帧。48 kHz 的 AC-3 首包释放失败后，替换端点按 512 帧重试，三包完整交付。

同一组 44.1 kHz 节目另测事件等待超时、等待失败、排空轮询超时、到达截止时间后在停机期间发布普通 DD+，以及流式输入欠载停机后才发布普通 DD+。冻结位置为 348,299 个刻度时，队首留在第 6,144 帧，续播请求返回 `invalid_source`。冻结位置为 348,300 个刻度时，以相同端点 ID 重新协商普通 DD+，缓冲从 6,144 改为 2,048 帧，新时钟为每秒 529,200 个刻度。五组均逐字节还原 49,152 字节。低精度读数从 348,301 回退到 348,300 时，两次读数都已覆盖末帧，时钟连续性检查仍会拒绝续播。另测节目保持原样、声明长度过大、待重试整包和重试首包尚有余量四种情况，均保留原超时状态并拒绝续播。

同一组 44.1 kHz 节目在事件唤醒、排空轮询和停机读数返回 `S_FALSE` 后，均模拟重读时设备失效。另测事件读数准确、停机取时失效、下一节目延迟发布的情形。四组在第 348,299 个刻度均拒绝续播，在第 348,300 个刻度均可更换端点，按 2,048 帧缓冲交付普通 DD+。每组拼接的 49,152 字节与原载波一致。若重读和停机先后失败，保留重读错误码，续播入口返回 `invalid_source`。

两种显式模式分别交付连续的 7.0 和 5.0.2，两个周期各有 256 字节压缩数据。6,144 帧缓冲在首周期排空后保留前高节目的起点。12,288 帧首包跨过换位边界时，只预读前 6,144 帧，换用 3,072 帧缓冲仍按后环绕描述符重试。两种情况下续播前高节目后，拼接结果均与原载波逐字节相同。

同一条 TrueHD 队列上的三次查询分别模拟拒绝 MAT 1.0、接受 MAT 2.0 后读取周期失败、接受 MAT 2.1 并返回 4 ms。查询期间设备初始化和取缓冲次数均为零。换到接受 1.0 的模拟端点后，三个周期共 184,320 字节与原始载波逐字节相同。

[96 kHz 7.1 样本](../../tests/fixtures/hdmi_mat.hpp)共 72 个 AU，八路样本值依次为 1 至 8。解码后逐点核对 5,760 帧。独立对照使用 FFmpeg 9.1 解码同一组 AU，并用 `-c:a copy -f spdif` 封装。向 FFmpeg 追加下一个 AU 触发第三周期输出。两端的 24 位 PCM 和前三周期载波均逐字节一致。

只接受 2.1 的模拟端点拒绝默认请求，显式选择 2.1 后按 2,304 帧对齐，在提交 4,608 个载波帧后模拟掉线。宿主从主同步头重新预装，换至只接受 2.0 的端点，验证旧请求被拒后可用 2.0 启动。三种子类型与旧默认调用各完成一次交付，均与原始载波的 184,320 字节一致。另测与 TrueHD 共用八路 192 kHz 规格的 DTS-HD，以及双路 E-AC-3。两种输入申请 MAT 子类型时均在打开端点前被拒。

DTS Core 的 512 帧和 1,024 帧立体声周期连续交付，随后在同一 48 kHz 载波上切换到 5.1。设备缓冲分别为 768、1,024 和 2,048 帧时，已提交 1,536、1,024 和 0 帧，未提交的旧节目余量分别为 0、512 和 1,536 帧。三组均从队首读到第 1,536 帧对应的新节目描述，重开后按六声道描述符逐字节核对首个 5.1 周期。另用带 X96 标志的 Core 头验证节目采样率从未知变为已知时的处理。

另将 48 kHz 立体声 DTS Core 的节目长度声明为 512 帧。首包已全部提交，设备唤醒时队列暂时为空，播放位置为零。模拟端点在第 1,536 个设备刻度确认排空。排空期间分别发布队尾、5.1 周期和额外立体声周期，依次得到 `drained`、`discontinuity` 和 `invalid_source`。停机后才发布 5.1 时，候选端点在首次取缓冲时失效，宿主改选端点后成功续播。两种成功切换均逐字节还原 4,096 字节。主动取消和继续发布原节目时，续播入口保持关闭。

AC-3 使用 512 和 1,536 帧缓冲，分别在 IEC 周期中间和边界模拟唤醒。播放时钟超前一个刻度时，首个未送帧仍在队首。正好到达边界时继续交付，末包提交后的迟到唤醒返回 `drained`。另测等待重试的包在下一次唤醒时因时钟超前而停止交付。

MAT 1.0 使用五个 2,304 帧的设备缓冲交付三个周期。首次唤醒已停滞 79.5 毫秒，第二次等待只剩 0.5 毫秒。位置在 79.999 毫秒前进时，全部 11,520 帧逐字节吻合。位置在 80 毫秒才前进、等待超时或调用间隔耗尽余量时，已提交帧数和队列读指针均停在 4,608。停机读数失败时，前一种情况保留截止时刻确认的 2,304 帧，等待超时的情况保留等待错误码。另测连续低精度读数、重试时设备失效和位置回退。

另一组 TrueHD 用例使用 96 kHz 7.1 节目和 MAT 2.1 描述符。第二次 `pump(80)` 从 75 毫秒开始，79 毫秒收到 `S_FALSE` 并确认位置前进，81 毫秒重读成功。三个周期共 184,320 字节全部交付。若首次读数只有计数器时间前进，或重读在 155 毫秒才完成，交付停在第 4,608 个载波帧，下一帧仍在队首。

AC-3 用例在首个 AU 结束时读到 `S_FALSE`，随后位置或性能计数器回退一个刻度。事件唤醒与主动停止都保留首个 AU 的终点。两包已提交共 3,072 帧，第三个 AU 仍完整保留在队首。

掉线恢复用例把六个可区分的 AC-3 帧交给 512 和 1,152 帧的设备缓冲，在启动后第 0 次、第 1 次、中途和倒数第二次 `pump` 让等待、取时钟、`GetBuffer` 或 `ReleaseBuffer` 报告设备失效，或让事件停止到达。最后一次 `pump` 只等待排空，另测其中的等待失效、取时钟失效和事件停止。设备失效返回 `interrupted`，事件停止返回 `timeout`。首次取时钟前失效时，状态保留上一事件的读数。重读时设备失效则保留本次事件的 `S_FALSE` 读数。单独丢失事件时，停机位置仍可推进。`submitted_frames` 不计未释放的包。宿主停止后重置队列，按最后确认的播放位置取所在 AU 重新预装，在替换端点上启动。失败前收到的、该 AU 之前的载波，加上重开后收到的全部载波，与不中断的交付逐字节相同。从 AU 边界续播会改变流末尾相对设备缓冲的位置：1,152 帧缓冲能整除完整的六帧，从第三或第五帧续播时却余 384 或 768 帧，按[末包规则](#末包时钟和恢复)返回 `incomplete_packet`。用例随后以 512 帧缓冲重开，得到完整结果。

AC-3 端点切换测试分别模拟主动停止、事件超时、队列欠载、连续两次取缓冲失败和声明长度过短，每种情况都在首个 AU 结束前一个设备刻度、恰好结束及结束后一个刻度读取停机位置。旧端点已提交 2,304 帧，欠载时另有 768 帧待提交。连续取缓冲失败时队列读指针位于第 3,456 帧，声明长度过短时停在第 2,304 帧。宿主按停机时钟选择续播 AU，从 1,152 帧缓冲换到 512 帧缓冲后，15 组拼接的载波均与连续交付的 24,576 字节吻合。

另在末包排空和低精度重读时模拟 80 毫秒截止点的位置或性能计数器回退。首个 AU 的终点为第 4,608 个设备刻度，最后可信位置为 4,607。四组均返回 `timeout` 并保留 4,607。低精度重读的两组还有待交付的下一 AU，均留在队首。

96 kHz 7.1 TrueHD 使用 MAT 2.1 驱动描述符和 192 kHz 载波。模拟端点每包 2,304 帧，第三包暂时无法提交。末次事件测得 12 ms，此时队列读指针已到 36 ms，已提交 24 ms。主动停止时分别读取 20 ms、24 ms 和 24 ms 后一个设备刻度。前两次返回 `stopped`，最后一次返回 `discontinuity`。在相同的三个位置模拟等待超时，均返回 `timeout` 和相应的设备读数。六次均只提交前 73,728 字节。

同一队列连续交付单声道、立体声、单声道三段 E-AC-3。在第 6,144 和 12,288 帧各模拟一次候选端点拒绝格式，随后查询并切换到接受该节目的端点。三次分别请求 1,536、3,072 和 6,144 帧缓冲，模拟设备时钟依次按载波帧、100 纳秒和字节计数。每段末次唤醒都比末帧结束早一个设备刻度，下一次时钟读取确认排空。每段计时 32 ms，拼接后的 73,728 字节与原载波一致。DTS 用例覆盖声道数与采样率变化、换端点、协商失败后重试、队列归属和停止后重新预装。

同一段 6,144 帧的单声道 E-AC-3 分别在队尾结束和切换到立体声。长度未知或声明为 6,144 帧时正常排空。声明为 12,288 帧时，1,536、4,096 和 12,288 帧三种设备缓冲均返回 `invalid_source`，旧节目未提交的余量分别为 0、2,048 和 6,144 帧。

首包重试用例在两段单声道 E-AC-3 之间插入两个立体声周期。模拟 4,096 帧首包释放失败、1,536 或 12,288 帧缓冲启动失败及再次取缓冲失败，最终以 3,072 帧缓冲恢复。三段节目拼接的 98,304 字节与原载波一致。TrueHD 模拟 2,304 帧首包释放失败后，替换端点请求的缓冲超过已发布总量。分别在等待生产和队列已结束两种状态下改用 3,840 帧缓冲，验证 MAT 2.1 描述符保留与 184,320 字节载波完整交付。

另一组内存端点按 `Initialize` 的时长分配缓冲，最短周期为 4 ms。以下三例在首包过大时先查询原节目的候选端点，再尝试更大的缓冲和原始请求。两次均保留完整首包，最后缩短请求。三例恢复后的载波均与各自的原始字节流相同，模拟时钟均到达原节目的末帧。

| 首包终点 | 原请求帧数 | 保留帧数 | 最后请求帧数 | 实际缓冲帧数 |
| --- | ---: | ---: | ---: | ---: |
| DD+ Atmos 7.0 切换到 5.0.2 | 12,288 | 6,144 | 1 | 768 |
| DTS Core 立体声切换到 5.1 | 2,048 | 1,536 | 768 | 768 |
| TrueHD MAT 1.0 文件尾 | 15,360 | 11,520 | 0 | 3,840 |

[LLVM-MinGW 20260826](https://github.com/mstorsjo/llvm-mingw/releases/tag/20260826)（Clang 23.1.0）已交叉构建 Windows x64 适配器、示例和测试程序，覆盖末包排空、停机后发布和时钟失效恢复。分别安装 `transport` 与 `wasapi` 组件后，独立宿主通过 `find_package(OOAWASAPI CONFIG REQUIRED)` 链接队首探测、按子类型续播和首包重试入口。

早期版本另测 HDMI 工具、两个组件共用安装前缀、旧头文件三参数调用、`auto fn = &Output::start` 成员函数指针、指定子类型启动及主动停机。内存端点测试运行在 macOS arm64 上。Windows 原生运行、实际驱动协商、设备时钟、硬件切换与接收端解码待验证。
