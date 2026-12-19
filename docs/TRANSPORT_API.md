# IEC 61937 封装与分帧交付

`ooa_transport_host` 将完整的压缩音频访问单元（AU）封装为 IEC 61937 数据突发（burst）。C11 宿主使用 `<ooa/transport.h>` 和独立的 ABI 1.4 函数表。宿主可按完整周期接收载波，也可按回调需要的帧数读取。共享库只有一个入口 `ooa_transport_get_api`，可独立于 `libooa` 安装和加载。

宿主负责解封装、划分 AU 和选择输出路径。封装器在工作线程上运行，允许分配内存。它只生成字节流，不打开音频设备。HDMI 接收端能力、实际直通和硬件时序需单独验证。接口范围限于已有编码流，不提供 PCM 解码、对象渲染或 PCM 转 MAT 2.0。

## 安装与链接

从源码根目录构建并显式安装 `transport` 组件。

```sh
cmake -S . -B build -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --target ooa_transport_host
cmake --install build --config Release --component transport --prefix /path/to/sdk
```

宿主配置时将安装前缀加入 `CMAKE_PREFIX_PATH`，在宿主的 CMake 工程中链接目标。

```cmake
find_package(OOATransport CONFIG REQUIRED)
target_link_libraries(player PRIVATE OOA::transport_host)
```

## 输入和载波

每个句柄在创建时选定一种格式。每次 `push` 或 `push_sequence` 提交一个非空、完整的 AU，数据在调用期间有效。

| 格式 | 一个 AU 的内容 | 成功时的载波 |
| --- | --- | --- |
| `OOA_TRANSPORT_AC3` | 单帧 AC-3，或每个子流各六个音频块的 E-AC-3。短帧组合要求主子流块数一致，并从同步边界开始。支持 32、44.1、48 kHz。 | 双通道。AC-3 为源采样率、1,536 帧，E-AC-3 为源采样率的 4 倍、6,144 帧。 |
| `OOA_TRANSPORT_DTS_CORE` | 一个正常 DTS core 帧，含 512、1,024 或 2,048 个采样。支持 14/16 位和两种字节序。 | 双通道，沿用源采样率和帧长。 |
| `create_dts_compatible` | ABI 1.4。每次提交一个完整 DTS AU，按节目编号选择兼容 Core。 | 双通道，每个完整 Core 帧对应一个周期。分片等待期间返回零个周期。 |
| `OOA_TRANSPORT_DTS_HD` | Core 与 ExSS 0、ExSS 内嵌 Core，或实验性的独立 XLL / LBR。512 或 1,024 个基础时钟刻度。 | 八通道，2,048 或 4,096 帧。 |
| `OOA_TRANSPORT_DTS_HD_2CH` | ABI 1.2。相同的 AU 格式，另支持 2,048 和 4,096 个刻度。 | 双通道，2,048 至 16,384 帧。 |
| `create_dts_uhd` | ABI 1.3。完整混音或通用混合的一个物理 AU，首帧须同步。 | 实验性 Type IV profile 1，双通道或八通道，每个 AU 传输 1、2、4 或 8 个周期。 |
| `OOA_TRANSPORT_TRUEHD_MAT` | 一个 TrueHD FBA AU。首个 AU 须含 major sync。保持采样率和流顺序，以首个 `input_timing` 为时钟起点。 | 八通道、3,840 帧。44.1 kHz 系列用 176.4 kHz，48 kHz 系列用 192 kHz。 |

同一条流的载波频率保持固定。E-AC-3 每个同步帧包含的音频块数在 AU 内及相邻 AU 之间保持一致。例如，前一个 AU 包含两个三块帧时，下一 AU 仍须由两个三块帧组成。改变频率或分组前先排空并重置句柄。TrueHD 时钟导致数据重叠或需要插入空周期时，封装器会拒绝该 AU。

封装器按格式检查帧边界和传输字段。JOC 等扩展随压缩负载传递。成功封装仅说明输入满足相应的封装条件。

`ooa_transport_burst.bytes` 含完整前导、负载和填充，按小端 16 位载波字交错排列。`byte_count = carrier_frames × carrier_channels × 2`，周期秒数为 `(double)carrier_frames / carrier_rate_hz`。载波通道数描述传输字排列，与节目声道布局无关。宿主须保持字节原样，避开音量、重采样和 PCM 混音路径。

`pc` 和 `pd` 分别是原始 burst-info 与 length-code。AC-3 和 DTS core 的 `pd` 按位计，E-AC-3 和 TrueHD MAT 按字节计。DTS-HD 的 `pd` 包含包装头及 16 字节对齐填充，排除八字节 IEC 前导。交付整个周期时始终使用 `byte_count`。

## 提取兼容 Core

宿主以最低次版本 4 协商函数表，调用 `create_dts_compatible(presentation, &handle)`。节目编号从零开始，范围为 0 至 7，创建后固定。每次 `push` 提交一个完整 DTS AU。独立 Core 使用节目 0。DTS-HD 按 [TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=101) 读取节目的兼容 Core 声明。节目表取自 AU 内编号最高的子流目录，与解码入口的[跨子流节目](formats/dts.md#跨子流节目)规则一致。兼容 Core 链接和活动掩码使用逻辑资产 ID，即子流编号乘 8 加本地 ID，Core 因此可以位于 ExSS 0 至 3 中的任一子流。子流之间允许 1 至 3 个对齐零字节。资产在相邻 AU 中交换物理顺序时，选择跟随节目。提取时校验各层目录与所选资产的组件头，其他资产的载荷损坏不影响提取。某层省略静态字段时，沿用同一句柄上该子流最近一次的声明，规则见[省略静态字段](formats/dts.md#省略静态字段)。reset 清除这些声明，之后须从各层都带静态目录的 AU 开始。

```sh
ooa_streams pack dts-compatible movie.mkv core.iec --coded-stream 1 --presentation 0
ooa_hdmi --inspect core.iec
```

`--coded-stream` 选容器轨道，`--presentation` 选轨道内的节目。`ooa_streams inspect dts` 在静态目录的 `presentations[].compatible_core` 中列出兼容 Core 的子流和资产编号。内嵌 Core 所在资产的 `core_sync_present` 和 `core_component_bytes` 给出同步状态与组件长度。首片的 `core_sync_distance` 为 1、2、4 或 8，续片为 0。

带独立 Core 子流的输入取原 Core 帧。ExSS 内嵌 Core 按 [TS 102 114 §7.5.3.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=114) 的同步距离和每个 AU 声明的组件长度重组。同一帧的各片必须指向同一逻辑资产。收到最后一片时，工作线程核对 Core 帧长和 ExSS 总时长，恢复副本的同步字 `0x7ffe8001`，按完整 Core 帧的样本数选择 IEC 类型 I、II 或 III。C++ 单次函数 `pack_iec61937_dts_compatible` 只接受一个 AU 内的完整 Core。

输出报告 `format=dts`、`core_presentation` 和实际载波时钟。`access_units` 统计输入的物理 AU，`bursts` 统计完整输出周期。例如，48 kHz 的 2,048 样本 Core 分布在四个各含 512 刻度的 48 kHz ExSS AU 中，前面三次 `push` 返回 `OOA_TRANSPORT_OK` 和 `burst_count=0`，第四次返回一个类型 III 周期。此时 `ooa_hdmi --inspect` 从载波中读到一个完整的 Core AU。

节目缺少兼容 Core、分片中断、长度或时钟冲突、周期超出支持范围时，返回 `OOA_TRANSPORT_REJECTED`。例如，4,096 样本 Core 超出类型 I 至 III 的周期范围。接收分片期间遇到流末尾时，`finish` 以输入总字节数报告截断位置。`reset` 丢弃已保存的分片，保留选择的节目编号。

[载波测试](../tests/transport_cli.py)把跨 AU 的 Core 与直接封装同一完整帧的结果逐字节对照，覆盖同步距离 2、4、8 和资产换序。跨子流用例由 ExSS 0 和 ExSS 1 组成，节目分别链接两层的 Core，也覆盖混合节目、同层资产换序、对齐填充、跨 AU 分片和 64 KiB 以上的分块读取。这些用例对照 `pack dts` 直接封装同一 Core 的结果。[C 宿主测试](../tests/transport_host_tests.c)按相同输入核对载波、拒绝位置和 `reset` 后的恢复。故障用例覆盖所选资产损坏、链接缺失或超出掩码、分片中途改换资产和缺少尾片。其中所选资产损坏只拒绝该节目，上层目录损坏使全部节目被拒。逐字节一致只说明封装正确，不说明 Core 能被解码。[外部对照程序](../tests/dts_core_reference.py)将 1,024 和 2,048 样本的自写 Core 各三帧拆为 6 和 12 个 AU，提取的 36,864 个载波字节与 FFmpeg 9.1 `spdif` 直接封装完整帧的结果一致。

[外部测试](../tests/dts_core_reference.py)将 30 条 FFmpeg 编码的 Core 流嵌入 ExSS，20 条在 512 样本周期内可容纳，提取后的 655,360 个 IEC 字节与 FFmpeg 9.1 直接封装原 Core 的结果相同。其余 10 条超出每周期 2,032 字节的载荷上限。

## DTS-HD Type IV

[IEC 61937-5 修订版表 6](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=6) 定义 Type IV 的周期和模式。DTS-HD 使用 profile 0，每个周期装入一个完整 AU。两种载波都使用基础时钟的四倍，即 128、176.4 或 192 kHz。双通道与八通道描述交错的传输字数，压缩节目的扬声器布局保持原样。

| 每 AU 基础刻度 | 每周期载波帧数 | 八通道 `pc` / 最大 AU 字节数 | 双通道 `pc` / 最大 AU 字节数 |
| ---: | ---: | ---: | ---: |
| 512 | 2,048 | `0x0411` / 32,732 | `0x0211` / 8,156 |
| 1,024 | 4,096 | `0x0511` / 65,500 | `0x0311` / 16,348 |
| 2,048 | 8,192 | — | `0x0411` / 32,732 |
| 4,096 | 16,384 | — | `0x0511` / 65,500 |

带独立 Core 子流的 AU 从正常的大端 16 位 Core 帧开始，按需填零到 32 位边界，随后是一个 ExSS 0。封装器按 Core 的基础采样率和样本数计算周期，并核对 ExSS 时长。Type IV 的[内嵌 Core](formats/dts.md#exss-内嵌-core)要求每个 AU 携带完整 Core 帧，整个 ExSS 作为载荷传输，保留原同步字。无 Core 的独立 ExSS 0 需要首包声明参考时钟和时长，各资产限独立 XLL 或 LBR。省略静态字段的包沿用最近一次有效声明。相关字段见 [ETSI TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)。

例如 48 kHz 的 Express 扩展帧用 32 kHz 参考时钟计时。4,096 个刻度对应 6,144 个节目样本，双通道载波以 128 kHz 交付 16,384 帧，三者都是 128 ms。超出所选载波容量时，整个 AU 返回 `OOA_TRANSPORT_REJECTED`。变更载波通道数需另建句柄。两种封装均保留跨包 XLL 的原始发送顺序。

仓库中的 `tests/dts_ma_reference.py` 使用 FFmpeg 9.1 的 `spdif` 复用器。带 Core 的 22 组自写输入覆盖三种基础时钟、四种帧长、完整与跨包 XLL，共 1,695,744 个载波字节一致。独立 ExSS 的验证覆盖原始 AU 还原、容器选轨、时长与队列交付。该路径仍需独立封装器或接收机参考。设备映射范围见 [HDMI 与 DisplayPort](formats/hdmi.md)。

## DTS-UHD 多突发

[IEC 61937-5 修订版 §5.3.5.2、表 7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8) 规定 Type IV profile 1 的周期和控制字节。一个序列正好承载一个音频帧。这里的 profile 1 表示传输模式，DTS-UHD 的 Profile 2 和 3 描述编码内容。

宿主以最低次版本 3 协商函数表，调用 `create_dts_uhd(channels, bursts_per_au, delay_factor, &handle)`。通道数为 2 或 8。每帧突发数和延迟因子分别可取 1、2、4 或 8。三个参数在句柄生命周期内固定。每次 `push_sequence` 返回一个 `ooa_transport_sequence`，其中包含整组周期。原有的 `push` 对该句柄返回 `OOA_TRANSPORT_INVALID_ARGUMENT`。结束时仍调用 `finish` 并传入 `ooa_transport_result`，空流或 XLL 仍在等待初始音频时返回错误。

OOA 采用实验性的原始帧映射。以下载荷约定已用自写码流离线验证，仍需与独立封装器、接收机比对。

- 帧目录（FTOC）确定物理 AU 边界。完整混音和通用混合分别从首帧识别，预测帧继承相应历史。跨帧预取的 XLL 字节保留发送顺序。
- 载波频率为基础时钟的 4 倍。每个突发的载波帧数为 `4 × 帧刻度 / 突发数`。再乘以 `通道数 / 2` 得到以 IEC 60958 帧计的周期，必须为 512 至 16,384 之间的二次幂。例如 48 kHz、512 刻度、八通道、四突发时，每个周期为 512 个载波帧、2,048 个 IEC 帧，Pc 为 `0x0a11`。
- AU 从 FTOC 首字节开始均分，余数从第一段起逐段多分一个字节。每段至少一个字节，前置一个 MBControl。Pd 计入该控制字节。每周期保留 8 字节前导和至少 8 字节零间隔。奇数长度末字节位于最后一个载波字的高位。
- MBControl 的最高位为零，位 6–5 记录突发数的二进制对数，位 4–2 记录从零开始的序号，位 1–0 按 8、4、2、1 的次序编码延迟因子。按规范计算的名义总延迟为 `帧时长 × (1 + 1 / 延迟因子)`。调用方显式选择因子，设备延迟需实测。

文件工具默认使用八通道、四突发，必须指定 `--delay-factor`。默认构建支持裸流及普通和分片 MP4 的 `dtsx`、`dtsy` 轨。`--coded-stream` 按从零开始的文件轨序号选轨，保留编辑区间外的压缩帧。MP4 样本边界、同步标记、时钟和帧长须与帧目录吻合。该路径仅检查封装所需的结构，音频解码和对象绑定另行验证。

```sh
build/ooa_streams pack dts-uhd input.dtsuhd output.iec --delay-factor 2 --bursts-per-au 4 --carrier-channels 8
build/ooa_streams pack dts-uhd movie.mp4 track.iec --coded-stream 1 --delay-factor 2 --chunk-frames 257
build/ooa_hdmi --inspect track.iec
```

## 调用和生命周期

1. 将主版本、最低次版本、函数表容量和地址传入 `ooa_transport_get_api`。库写入容量允许的最高完整版本，`abi_minor` 与 `written_size` 描述实际写入的表。原有 1.0 宿主仍收到截至 `destroy` 的 1.0 表。使用队列时最低次版本为 1，使用新增的 DTS-HD 时钟、独立 ExSS 或双通道载波时为 2。1.2 与 1.1 共用相同的函数表布局。1.3 在表尾追加 `create_dts_uhd` 和 `push_sequence`，1.4 追加 `create_dts_compatible`。协商失败时输出表保持原值。
2. 用对应的构造函数创建句柄。一个工作线程依次调用 `push` 和 `finish`。成功的 `push` 消费整个 AU。AC-3、E-AC-3、独立 DTS Core 和 DTS-HD Type IV 每次返回一个周期。提取兼容 Core 时每次返回零或一个周期，TrueHD MAT 每次返回零到两个周期。返回零个周期时继续提交下一个 AU。DTS-UHD 通过 `push_sequence` 提交，其他格式也可使用此函数。
3. 按顺序消费 `bursts[0 .. burst_count)`。宿主持有结果结构，`bytes` 和 `error` 指向库内存，借用至同一句柄下一次 `push`、`push_sequence`、`finish`、`reset` 或 `destroy`。跨调用保存或异步交付前复制所需内容。
4. 流结束时调用一次 `finish`。TrueHD MAT 会填充并返回尚未发出的最后一个周期，空的 TrueHD 流会被拒绝。成功后重复调用返回零个周期。此时继续 `push` 需要先 `reset`。
5. `reset` 保留格式和队列容量，丢弃待输出数据，重置时钟、ExSS 历史和输入字节位置。卸载库之前用创建句柄的函数表调用 `destroy`。

## 按帧读取载波

默认只交付完整周期。首次 `push` 前或 `reset` 后，调用 `prepare_output(handle, capacity_periods)` 启用队列。容量按周期计，零关闭队列。单个 TrueHD AU 最多同时结束两个 MAT 周期，每次提交前须有两个空位，排空尾部最多需要一个。DTS-UHD 每次需为整组突发预留空位。其余格式每次提交需要一个空位。一个周期读完后才释放其位置。

工作线程仍收到相同的借用视图。选择队列输出时，数据只从 `read_output` 交给下游，以免重复播放。一个消费线程可与工作线程并行。读取只复制已发布的完整载波帧，可跨多个周期。缓冲分配和回收由工作线程负责。调用 `prepare_output`、`reset` 或 `destroy` 前先停止两端。

`read_output(handle, dst, capacity_bytes, &delivery)` 按字节接收容量。有数据时至少应容纳一帧，多余的零散字节保留原值。成功时 `byte_count` 可能小于容量，尾部由宿主处理。每次只推进实际交付的 `carrier_frames`。本次首帧从建流或重置后的第零帧起算，时间为 `first_carrier_frame / (double)carrier_rate_hz`。该时钟包括前导与间隔，独立于解码后 PCM 的时钟。

`OOA_TRANSPORT_OK` 表示成功。失败时没有可消费的周期。

| 状态 | 宿主处理 |
| --- | --- |
| `OOA_TRANSPORT_OUTPUT_FULL` | 本次 `push`、`push_sequence` 或 `finish` 保持输入和时钟原样。消费端读出足够周期后，工作线程重试同一次调用。 |
| `OOA_TRANSPORT_NEED_INPUT` | 暂无可读帧，消费端稍后再读。 |
| `OOA_TRANSPORT_END` | `finish` 成功且队列已读完。 |
| `OOA_TRANSPORT_INVALID_ARGUMENT` | 检查格式、必需指针、输入长度和缓冲容量。修正参数后可重试。 |
| `OOA_TRANSPORT_ABI_MISMATCH` | 检查请求版本和表容量。 |
| `OOA_TRANSPORT_REJECTED` | `error` 是以 NUL 结尾的诊断文本。`error_offset` 从创建或重置后的首字节算起，指向出错帧或边界。恢复前先重置。 |
| `OOA_TRANSPORT_INVALID_STATE` | 队列未启用、配置时机错误、结束后继续提交或处理已失败。处理失败后停止读取，重置后从新流边界开始。 |
| `OOA_TRANSPORT_OUT_OF_MEMORY`、`OOA_TRANSPORT_INTERNAL_ERROR` | 创建失败时句柄为空。处理过程中失败时重置或销毁句柄。 |

## C11 示例

下例将已分帧的输入写入宿主打开的二进制文件。最后一次循环排空尾部周期。

```c
#include <ooa/transport.h>
#include <stdio.h>

typedef struct { const uint8_t* bytes; uint32_t size; } access_unit;

int write_stream(FILE* file, uint32_t format, const access_unit* units, size_t count) {
    ooa_transport_api_v1 api;
    ooa_transport* handle;
    if (ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, OOA_TRANSPORT_ABI_MINOR,
                              sizeof(api), &api) != OOA_TRANSPORT_OK)
        return -1;
    if (api.create(format, &handle) != OOA_TRANSPORT_OK) return -1;
    int rc = -1;
    for (size_t i = 0; ; ++i) {
        ooa_transport_result r;
        ooa_transport_status status = i == count
            ? api.finish(handle, &r)
            : api.push(handle, units[i].bytes, units[i].size, &r);
        if (status != OOA_TRANSPORT_OK) {
            if (r.error) fprintf(stderr, "%llu  %s\n", (unsigned long long)r.error_offset, r.error);
            goto done;
        }
        for (uint32_t j = 0; j < r.burst_count; ++j) {
            const ooa_transport_burst* b = &r.bursts[j];
            if (fwrite(b->bytes, 1, b->byte_count, file) != b->byte_count) goto done;
        }
        if (i == count) break;
    }
    rc = 0;
done:
    api.destroy(handle);
    return rc;
}
```

## 文件工具与物理格式

构建树和 `stream-tools` 安装组件的 `ooa_streams pack` 通过以上 C 函数表工作。格式参数为 `ac3`、`eac3`、`dts`、`dts-compatible`、`dts-hd`、`dts-hd-2ch`、`dts-uhd` 或 `truehd`，随后是输入路径和新的输出路径。文件配置可以在末尾指定 [`--coded-stream N`](formats/dts.md#读取容器中的原始轨道)。输出为包含前导、载荷和间隔的完整周期，JSON 报告单位数、周期数、载波率、通道数和文件长度。

```sh
build/ooa_streams pack eac3 tests/c_api_room.ec3 room.iec --chunk-frames 257
build/ooa_hdmi --inspect room.iec
build/ooa_streams pack truehd movie.thd movie.iec
build/ooa_streams pack dts-hd album.dtshd album.iec
build/ooa_streams pack dts-hd-2ch express.mp4 express.iec --coded-stream 1
```

`--chunk-frames N` 通过队列交付，每次最多读取 1 至 65,535 帧。报告增加 `chunk_frames`、成功读取次数 `output_reads` 和总帧数 `carrier_frames`。分块大小只影响读取次数，载波字节保持一致。

- AC-3 和 DTS Core 的 Pd 为有效位数，奇数长度末字节放在最后一个载波字的高位。E-AC-3 以字节计，保留主子流 bsmod 和原有 JOC 数据。短帧从 convsync 或 blkid 边界开始。非零 bsmod 与奇数 DTS 长度可能和 FFmpeg 9.1 的 spdif 封装不同。
- DTS Core 需要留出前导与四个零子帧。512 样本对应 2048 字节载波周期，已占满周期的原始 DTS 帧无法再放入前导。DTS-HD 的容量取决于[载波通道数和帧长](#dts-hd-type-iv)。[IEC 61937-5 修订说明](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=5)
- TrueHD 使用 [FBA 的 input_timing](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=20)，按 16 位模时钟定位 AU，允许跨过中间标记和周期边界。时间重叠或空周期返回错误。`finish` 排出最后一个周期。[IEC 61937-9](https://preview.sist.si/sist-preview/22795/80fd06255a29447e9a2d41989a9cfa47/IEC-61937-9-2017.pdf#page=9)

[`ooa_hdmi`](formats/hdmi.md) 提供跨平台的载波校验与 Windows 描述符生成。显式运行 `--check` 时，macOS 比对 Core Audio 的物理和虚拟格式，Windows 查询 WASAPI 独占格式支持。报告的 `passthrough` 始终为 `untested`。时钟和接收端解码由宿主在已确认的压缩路径上另行验收。
