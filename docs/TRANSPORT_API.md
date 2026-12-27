# IEC 61937 封装与分帧交付

`ooa_transport_host` 将完整的压缩音频访问单元（AU）封装为 IEC 61937 数据突发（burst）。C11 宿主使用 `<ooa/transport.h>` 和独立的 ABI 1.10 函数表。宿主可按完整周期接收载波，也可按回调需要的帧数读取。共享库只有一个入口 `ooa_transport_get_api`，可独立于 `libooa` 安装和加载。

发送时，宿主从媒体容器提取完整 AU 并选择输出路径。接收时，C 宿主和命令行均可[还原 AC-3、E-AC-3 与 TrueHD](#接收-ac-3e-ac-3-与-truehd)。[DTS Type IV](#接收-dts-type-iv) 同时提供命令行和传输 C 接口。两端的压缩数据处理都在工作线程上运行，允许分配内存。HDMI 接收端能力、实际直通和硬件时序需单独验证。接口范围限于已有编码流，不提供 PCM 解码、对象渲染或 PCM 转 MAT 2.0。

## 安装与链接

从源码根目录构建并显式安装 `transport` 组件，取得 C 头文件、传输共享库和 CMake 导出目标。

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

`stream-tools` 组件提供统一入口 `ooa`、核心与传输运行库。

```sh
cmake --build build --config Release --target ooa_cli
cmake --install build --config Release --component stream-tools --prefix /path/to/tools
```

需要向设备交付载波的 C++20 宿主可另装 [Windows WASAPI 独占输出](formats/wasapi.md)或 [macOS IEC 输出](formats/hdmi.md#macos-iec-输出适配器)组件。两者都从传输队列读取数据，各自限定可用的格式。DTS-UHD 两种映射均提供软件封装、接收与离线检查。

## 输入和载波

每个句柄在创建时选定一种格式。每次 `push` 或 `push_sequence` 提交一个非空、完整的 AU，数据在调用期间有效。

| 格式 | 一个 AU 的内容 | 成功时的载波 |
| --- | --- | --- |
| `OOA_TRANSPORT_AC3` | 单帧 AC-3，或每个子流各六个音频块的 E-AC-3。短帧组合要求主子流块数一致，并从同步边界开始。支持 32、44.1、48 kHz。 | 双通道。AC-3 为源采样率、1,536 帧，E-AC-3 为源采样率的 4 倍、6,144 帧。 |
| `OOA_TRANSPORT_DTS_CORE` | 一个正常 DTS core 帧，含 512、1,024 或 2,048 个采样。支持 14/16 位和两种字节序。 | 双通道，沿用源采样率和帧长。 |
| `create_dts_compatible` | ABI 1.4。每次提交一个完整 DTS AU，按节目编号选择兼容 Core。 | 双通道，每个完整 Core 帧对应一个周期。分片等待期间返回零个周期。 |
| `OOA_TRANSPORT_DTS_HD` | Core 与 ExSS 0、ExSS 内嵌 Core，或实验性的独立 XLL / LBR。512 或 1,024 个基础时钟刻度。 | 八通道，2,048 或 4,096 帧。 |
| `OOA_TRANSPORT_DTS_HD_2CH` | ABI 1.2。相同的 AU 格式，另支持 2,048 和 4,096 个刻度。 | 双通道，2,048 至 16,384 帧。 |
| `create_dts_uhd`、`create_dts_uhd_fefe` | 完整混音或通用混合的一个物理 AU，首帧须同步。ABI 1.3 提供原始分片，1.5 增加 FEFE 块头选项。 | 实验性 [Type IV profile 1](#dts-uhd-多突发)，双通道或八通道，每个 AU 传输 1、2、4 或 8 个周期。 |
| `OOA_TRANSPORT_TRUEHD_MAT` | 一个 TrueHD FBA AU。首个 AU 须含 major sync。保持采样率和流顺序，以首个 `input_timing` 为时钟起点。 | 八通道、3,840 帧。44.1 kHz 系列用 176.4 kHz，48 kHz 系列用 192 kHz。 |

同一条流的载波频率保持固定。E-AC-3 每个同步帧包含的音频块数在 AU 内及相邻 AU 之间保持一致。例如，前一个 AU 包含两个三块帧时，下一 AU 仍须由两个三块帧组成。改变频率或分组前先排空并重置句柄。TrueHD 时钟导致数据重叠或需要插入空周期时，封装器会拒绝该 AU。

封装器按格式检查帧边界和传输字段。JOC 等扩展随压缩负载传递。成功封装仅说明输入满足相应的封装条件。

`ooa_transport_burst.bytes` 含完整前导、负载和填充，按小端 16 位载波字交错排列。`byte_count = carrier_frames × carrier_channels × 2`，周期秒数为 `(double)carrier_frames / carrier_rate_hz`。载波通道数描述传输字排列，与节目声道布局无关。宿主须保持字节原样，避开音量、重采样和 PCM 混音路径。

`pc` 和 `pd` 分别是原始 burst-info 与 length-code。AC-3 和 DTS Core 的 `pd` 按位计，其余格式按字节计。DTS-HD 的 `pd` 包含包装头及 16 字节对齐填充。DTS-UHD 的 `pd` 包含控制字节、可选块头和本段数据。八字节 IEC 前导始终排除在 `pd` 之外。交付整个周期时使用 `byte_count`。

## E-AC-3 节目声道数

`source_channels` 按单个节目的声道位置并集计数。附属子流替换同一位置，补充新的位置。多节目、附属子流之间争用位置、同一附属子流切换映射、双单声道组合有歧义或结果超过 16 路时，声道数为零，表示未知。[HDMI 格式检查](formats/hdmi.md)按已知字段核对设备描述符。声道数与 JOC 对象数分别计算。

封装器核对每帧 BSI 的边界、声道位图及转换帧的长度码。[通用附加信息](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=37)可占 1 至 64 字节，载波原样传递。[Type A 的复杂度字节](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=68)用于[队首声明](#e-ac-3-队首声明)。证据不足时仍可封装为普通 E-AC-3。

## 提取兼容 Core

宿主以最低次版本 4 协商函数表，调用 `create_dts_compatible(presentation, &handle)`。节目编号从零开始，范围为 0 至 7，创建后固定。每次 `push` 提交一个完整 DTS AU。独立 Core 使用节目 0。DTS-HD 按 [TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=101) 读取节目的兼容 Core 声明。节目表取自 AU 内编号最高的子流目录，与解码入口的[跨子流节目](formats/dts.md#跨子流节目)规则一致。兼容 Core 链接和活动掩码使用逻辑资产 ID，即子流编号乘 8 加本地 ID，Core 因此可以位于 ExSS 0 至 3 中的任一子流。子流之间允许 1 至 3 个对齐零字节。资产在相邻 AU 中交换物理顺序时，选择跟随节目。提取时校验各层目录与所选资产的组件头，其他资产的载荷损坏不影响提取。某层省略静态字段时，沿用同一句柄上该子流最近一次的声明，规则见[省略静态字段](formats/dts.md#省略静态字段)。reset 清除这些声明，之后须从各层都带静态目录的 AU 开始。

```sh
ooa pack dts-compatible movie.mkv core.iec --coded-stream 1 --presentation 0
ooa hdmi --inspect core.iec
```

`--coded-stream` 选容器轨道，`--presentation` 选轨道内的节目。`ooa streams inspect dts` 在静态目录的 `presentations[].compatible_core` 中列出兼容 Core 的子流和资产编号。内嵌 Core 所在资产的 `core_sync_present` 和 `core_component_bytes` 给出同步状态与组件长度。首片的 `core_sync_distance` 为 1、2、4 或 8，续片为 0。

带独立 Core 子流的输入取原 Core 帧。ExSS 内嵌 Core 按 [TS 102 114 §7.5.3.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=114) 的同步距离和每个 AU 声明的组件长度重组。同一帧的各片必须指向同一逻辑资产。收到最后一片时，工作线程核对 Core 帧长和 ExSS 总时长，恢复副本的同步字 `0x7ffe8001`，按完整 Core 帧的样本数选择 IEC 类型 I、II 或 III。C++ 单次函数 `pack_iec61937_dts_compatible` 只接受一个 AU 内的完整 Core。

输出报告 `format=dts`、`core_presentation` 和实际载波时钟。`access_units` 统计输入的物理 AU，`bursts` 统计完整输出周期。例如，48 kHz 的 2,048 样本 Core 分布在四个各含 512 刻度的 48 kHz ExSS AU 中，前面三次 `push` 返回 `OOA_TRANSPORT_OK` 和 `burst_count=0`，第四次返回一个类型 III 周期。此时 `ooa hdmi --inspect` 从载波中读到一个完整的 Core AU。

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

连续封装按[表 7-2 和表 7-5](formats/dts.md#省略静态字段)恢复上一份有效的混音布局、扬声器映射和嵌入下混标志，再读取当前的增益、矩阵和载荷位置。Core 提供主音频时，ExSS 0 中编号大于零的附加资产须先声明混音布局。重置会清除声明。

[每个 LBR 组件](formats/dts-transport-reference.md#混合资产中的-lbr-时钟)都按逻辑资产编号核对时长。编码模式 0 依照[表 7-15](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=113)中的组件次序定位 LBR，包含同一资产引用外部 Core 或携带内嵌 Core 的情况。按 §7.5.3.4，目录声明省略同步字时，组件从原始续帧开始，若带有同步字则判定为目录冲突。每份资产首次出现时须带[解码初始化头](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=156)。按[表 9-11](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=163)计算标称样本数，1/3 或 2/3 带宽再按[附录 E.2.2.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=283)增加 50%。仅带同步字或省略同步字的续帧沿用上一 AU 中同一资产的时长。资产中断或 `reset` 后需重新初始化。各资产可用不同采样率，每份时长都须等于 ExSS 周期。任一冲突使整个 AU 返回 `OOA_TRANSPORT_REJECTED`，`error_offset` 指向相关组件起点。

例如 48 kHz 的 Express 扩展帧用 32 kHz 参考时钟计时。4,096 个刻度对应 6,144 个节目样本，双通道载波以 128 kHz 交付 16,384 帧，三者都是 128 ms。超出所选载波容量时，整个 AU 返回 `OOA_TRANSPORT_REJECTED`。变更载波通道数需另建句柄。两种封装均保留跨包 XLL 的原始发送顺序。

仓库中的 `tests/dts_ma_reference.py` 使用 FFmpeg 9.1 的 `spdif` 复用器。带 Core 的 22 组自写输入覆盖三种基础时钟、四种帧长、完整与跨包 XLL，共 1,695,744 个载波字节一致。独立 ExSS 的[外部对照](#独立-exss-与-dts-uhd-的外部对照)使用 FFmpeg 社区提案中的封装器，逐字节核对 XLL 和 LBR 的完整周期。XLL 另与 Kodi 封装器比较。设备映射范围见 [HDMI 与 DisplayPort](formats/hdmi.md)。

## DTS-UHD 多突发

[软件接收时钟](formats/dts-transport-reference.md)覆盖独立 ExSS LBR 与 DTS-UHD 的突发间隔、停送与恢复，并用独立裸流解析器核对常规 DTS-UHD 帧的边界与时刻。

[IEC 61937-5 修订版 §5.3.5.2](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=7) 规定 Type IV profile 1 的一个序列承载一个音频帧。即使序列只有一个突发，载荷也以 MBControl 开头。Pc 的位 11–12 表示传输模式，取值 2、3 [留作后续定义](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=9)。DTS-UHD 的 Profile 2、3 描述编码内容，二者都可使用这里的传输模式。

### 选择载荷

OOA 提供两种实验性映射。设 `n` 为本段的压缩字节数，`P` 为每个突发周期的 IEC 60958 帧数。两种映射保留相同的 AU、分片顺序和载波时钟。

| CLI 选项 | C 函数表入口 | 最低 ABI | 每段 Pd | 每段最多容纳的压缩字节 |
| --- | --- | --- | --- | --- |
| `--uhd-payload raw`（默认） | `create_dts_uhd` | 1.3 | `1 + n` | `4 × P − 17` |
| `--uhd-payload fefe` | `create_dts_uhd_fefe` | 1.5 | `12 + n` | `4 × P − 28` |

两个入口参数均为 `(carrier_channels, bursts_per_au, delay_factor, &handle)`。通道数为 2 或 8。每帧突发数和延迟因子各自可取 1、2、4 或 8。映射和三个参数在句柄生命周期内固定，`reset` 保留这些选择。原有 `create_dts_uhd` 始终生成 `raw`。需要 FEFE 的宿主通过 `ooa_transport_get_api(1, 5, sizeof(api), &api)` 协商函数表，旧版库返回 `OOA_TRANSPORT_ABI_MISMATCH`。

每次 `push_sequence` 接收一个完整的物理 AU，成功时通过 `ooa_transport_sequence` 返回全部周期。启用队列时，容量至少为 `bursts_per_au`。空位不足会返回 `OOA_TRANSPORT_OUTPUT_FULL`，读出足够的周期后重试同一 AU。两种句柄调用 `push` 均返回 `OOA_TRANSPORT_INVALID_ARGUMENT`。结束时调用 `finish` 并传入 `ooa_transport_result`，空流或 XLL 仍在等待初始音频时返回错误。

### 块头与周期容量

帧目录（FTOC）确定物理 AU 边界。首帧须同步，预测帧继承完整混音或通用混合的历史。OOA 从 FTOC 首字节开始按字节均分 AU，余数从第一段起逐段多分一个字节。每段至少一个字节。跨帧预取的 XLL 字节保留原始发送顺序。

- 载波频率为基础时钟的 4 倍。每个突发的载波帧数为 `4 × 帧刻度 / 突发数`，再乘以 `通道数 / 2` 得到 `P`。按[表 6](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=6)，`P` 必须为 512 至 16,384 之间的二次幂。例如 48 kHz、512 刻度、八通道、四突发时，每个周期为 512 个载波帧、2,048 个 IEC 帧，Pc 为 `0x0a11`。
- [表 7](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8)规定 MBControl 的最高位为零，位 6–5 记录突发数的二进制对数，位 4–2 记录从零开始的序号，位 1–0 按 8、4、2、1 的次序编码延迟因子。名义总延迟为 `帧时长 × (1 + 1 / 延迟因子)`，设备延迟需实测。
- 每周期共 `4 × P` 字节，含 8 字节前导和至少 8 字节零间隔。[Pd](https://cdn.standards.iteh.ai/samples/101993/f9c9621694de4bdcbc934f16d281bf1d/IEC-61937-1-2021.pdf#page=13) 按载荷字节计。按 [IEC 61937-1 §6.1.2](https://cdn.standards.iteh.ai/samples/101993/f9c9621694de4bdcbc934f16d281bf1d/IEC-61937-1-2021.pdf#page=12)，奇数长度的末字节位于最后一个载波字的高位，低位补零，补字节排除在 Pd 之外。

`raw` 在 MBControl 后直接放置分片。`fefe` 在每个突发内增加 11 字节，字段位置取自 [Amlogic X88 Pro HAL 的 DTS-UHD 扫描分支](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L501-L539)。[IEC 图 9](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=8) 将 MBControl 后的内容统称为 DTS Type IV 数据。下表给出 OOA 的 FEFE 约定，以 MBControl 为逻辑字节 0。

| 逻辑字节 | 值 | 含义 |
| --- | --- | --- |
| 0 | MBControl | 每个突发独立的控制字节 |
| 1 | `01` | 第一块索引。受测的小端载波扫描分支接受 1 或 2，OOA 固定为 1 |
| 2–7 | 全零 | 第二块索引、两个保留字节、Aux1、Aux2 和状态。该分支跳过这些字段，零值由 OOA 选定 |
| 8–9 | `FE FE` | 音频块标识 |
| 10–11 | 大端 16 位的 `n` | 当前分片的压缩字节数 |
| 12 起 | `n` 个字节 | 当前分片 |

输出文件按小端 16 位字存放。以 Pa 为文件内相对偏移 0，FEFE 模式在偏移 8、9 依次写入 `01`、MBControl，偏移 16–17 为 `FE FE`，偏移 18–19 为小端的 `n`。从偏移 20 起，每对压缩字节按同样的字序存放。

一个物理 AU 的上限为突发数乘以[每段容量](#选择载荷)，须计入[提前发送的 XLL 数据](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=66)。例如[预取测试](../tests/transport_cli.py)中的 192 kHz 节目使用 48 kHz 基础时钟、512 刻度、双通道载波。四突发时 `raw` 和 `fefe` 的容量分别为 8,124 和 8,080 字节，第五个物理 AU 的 8,136 字节超出两者的上限。改用双突发，容量分别为 8,158 和 8,136 字节，该 AU 正好填满 FEFE 的两个分片。超出容量时 `push_sequence` 拒绝整个 AU。

### 文件输入与报告

`ooa pack dts-uhd` 默认使用 `raw`、八通道、四突发，须指定 `--delay-factor`。FEFE 输出的 JSON 报告增加 `"uhd_payload":"fefe"`，默认或显式 `raw` 沿用原有字段。默认构建支持裸流及普通和分片 MP4 的 `dtsx`、`dtsy` 轨。读取 MP4 时使用 `--coded-stream` 按从零开始的文件轨序号选轨，保留编辑区间外的压缩帧。MP4 样本边界、同步标记、时钟和帧长须与帧目录吻合。

按 [ETSI TS 103 491 附录 F.2、F.3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=269)，Profile 2（`dtsx`）要求完整声道混音，Profile 3（`dtsy`）可使用完整声道混音或通用混合。[FTOC 的完整混音标志](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=54)表示单个呈现。封装工具支持[表示类型 0](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=254) 的完整声道 ACE 混音，要求 MP4 声道掩码的置位数等于样本条目声明的波形数。这类混音每帧有 1,024 个采样，`dtsx` 使用 48 kHz，`dtsy` 使用 44.1 或 48 kHz。该路径仅检查封装所需的结构，具体扬声器身份、音频解码和对象绑定另行验证。

[DVB 的 DTS-UHD 输出模型](https://www.etsi.org/deliver/etsi_ts/103200_103299/103285/01.04.01_60/ts_103285v010401p.pdf#page=145)包含渲染后转码的路径。这里的多突发模式保留原始 AU。[软件接收测试](#dts-uhd-的-iec-软件接收)覆盖了两种映射的载波和重组结果，接收端解码和硬件时序仍需单独确认。

```sh
build/ooa pack dts-uhd input.dtsuhd output.iec --delay-factor 2 --bursts-per-au 4 --carrier-channels 8
build/ooa pack dts-uhd movie.mp4 track.iec --coded-stream 1 --delay-factor 2 --uhd-payload fefe --chunk-frames 257
build/ooa hdmi --inspect track.iec
```

## 接收 AC-3、E-AC-3 与 TrueHD

`ooa unpack` 从文件或标准输入（`-`）按周期读取小端 16 位交织载波，输出新建的压缩裸流文件。以下三个命令从完整的 Pa 前导开始，限定为单一格式、编号 0 的主服务。C 宿主使用传输 ABI 1.10，DTS Type IV 继续使用专用入口。

```sh
build/ooa unpack ac3 movie.iec movie.ac3
build/ooa unpack eac3 - room.ec3 < room.iec
build/ooa unpack truehd feature.iec feature.thd > periods.jsonl
build/ooa unpack truehd capture.iec joined.thd --resync
build/ooa unpack eac3 capture.iec timed.ec3 --clock frames.txt
```

- AC-3 每周期交付一个同步帧。E-AC-3 交付各子流都满六块的整个 AU，保留依赖子流和 JOC 数据。前导、字序、载荷及填充须满足[发送格式](#输入和载波)。校验范围限于封装所需的帧结构。
- TrueHD 读取固定 61,440 字节的 MAT 1.0 周期。每段从带 major sync 的 FBA 开始，按 `input_timing` 检查 AU 位置，越过中间标记和周期边界拼接。交织 AC-3 伴随帧和 SMPTE 文件头在发送端已分离，输出只包含 FBA。MAT 2.0/2.1 的 PCM 载荷另需对应的解析器。
- 每收到一个完整音频周期，先将本周期完成的 AU 写入文件，再向标准输出发一条 `type=period` 的 JSON 记录。跨周期 AU 计在收齐它的周期。只有 AU 前段的周期可报告零个 AU。输入截断、时钟冲突或封装错误会终止读取并移除本次输出文件。

| 字段 | 含义 |
| --- | --- |
| `period`、`byte_offset` | 从零计的音频周期编号，及其 Pa 相对于输入起点的字节位置。 |
| `first_au`、`access_units`、`byte_count` | 本次写入起始 AU 序号、完整 AU 数及压缩字节数。序号跨段累计。 |
| `carrier_rate_hz`、`carrier_channels`、`carrier_frames`、`source_rate_hz` | 当前载波率、交织通道数、本音频周期的载波帧数与源采样率。 |
| `segment_index`、`first_carrier_frame` | 从零计的段号及段内帧号。每段首个音频 Pa 对应第零帧。 |
| `capture_first_carrier_frame` | 从输入起点累计的实收帧号，包含起播前和各段间的暂停。采样率变化时按段换算时间。 |
| `pause_carrier_frames`、`first_gap_length`、`stop` | 本周期前实收的暂停帧数、首条暂停记录的原始 16 位长度提示、该组是否包含 STOP。流末暂停单列一条 `type=trailing_pause` 记录。 |

[IEC 61937-3 表 2](https://cdn.standards.iteh.ai/sist-preview/22796/288d720389c94a57b648d29b2e6965a7/IEC-61937-3-2017-ED3.pdf#page=12)与 [IEC 61937-9 表 3](https://cdn.standards.iteh.ai/samples/22795/80fd06255a29447e9a2d41989a9cfa47/IEC-61937-9-2017.pdf#page=9)建议 AC-3、E-AC-3 和 MAT 分别每 3、4、4 个 IEC 60958 帧发送一条暂停记录。这里一个 IEC 60958 帧占 4 字节，MAT 的八通道载波帧占 16 字节。OOA 接收 AC-3 每条 3 至 5 个 IEC 帧、其余两种每条 3 至 7 个 IEC 帧，12 字节记录后的扩展部分须为零，整组须占整数个载波帧。接收时按实收长度计时，`first_gap_length` 原样保留。

[普通暂停与 STOP](#载波与暂停时钟)均可位于音频周期之间或输入首尾。普通暂停保留 MAT 跨周期片段及 FIFO 时钟。STOP 要求此前的 AU 完整结束，下一音频周期开启新段，允许重新选择采样率和 E-AC-3 分组。宿主应按段初始化解码器。裸流只写压缩数据，播放时的暂停与重启位置取自 JSON 记录。

### 按周期恢复压缩音频

通过 `ooa_transport_get_api(1, 10, sizeof(api), &api)` 取得函数表，调用 `create_period_receiver(type, &receiver)` 创建接收器。`type` 是接收的数据类型码。所有输入均为小端交织的 16 位字。

| 数据类型 | 载波通道 | 载波采样率（kHz） | 每周期载波帧数 |
| --- | ---: | --- | ---: |
| `OOA_TRANSPORT_IEC_AC3` | 2 | 32、44.1、48 | 1536 |
| `OOA_TRANSPORT_IEC_EAC3` | 2 | 128、176.4、192 | 6144 |
| `OOA_TRANSPORT_IEC_TRUEHD` | 8 | 176.4、192 | 3840 |

接收器复用 `reset_receiver` 和 `destroy_receiver`。重置保留类型，清空输入和时间线。每次重置后选择一种调用方式。

- `receive_period` 从完整前导开始，允许在任意字节处分块。损坏或截断返回 `OOA_TRANSPORT_REJECTED`，由 `error` 和 `byte_offset` 定位。
- `receive_period_sync` 对应 `--resync`，从任意字节寻找可用周期。`discarded_bytes` 记录上一次交付后跳过的实收字节，完整暂停单独累计。任意字节切入的流仅报告段内时刻。
- `receive_period_timed` 对应 `--clock`。每个采集块提供起点、载波率、通道数、帧数和字节数。命令行的时钟文件每行按顺序写前四项十进制整数。起点可以非零，采集块须按顺序提供完整帧，载波格式保持固定。时钟间断后从新段恢复，`missing_carrier_frames` 统计未到达的帧，`capture_first_carrier_frame` 为 Pa 的绝对采集时刻。

每次成功交付一个 `ooa_transport_received_period`。按 `consumed_bytes` 推进实收字节，重送余量时同步调整采集块起点和长度。轮询使用非空数据指针和零长度，定时模式传空块指针。文件结束时将数据指针也置空，重复调用至 `END` 或错误。缓冲中的完整周期可在零消费时交付。`bytes` 指向该周期完成的所有 AU，长度 `byte_count`，有效至下次调用。`info` 给出本周期参数及 E-AC-3 信号证据。`reset_receiver` 后首个段号为 0。

#### MAT 周期内重新同步

MAT 严格接收从 FIFO 零相位开始，遇到首次错误即终止。搜索和定时接收先检查整个周期的前导、三个标记和尾部填充，再在前缀末端和 16 字节网格上寻找完整的 FBA major AU。候选 AU 的长度、校验或重启信息有误时，接收器继续搜索同一周期，允许下一个候选跨过中间标记。已通过结构校验的 AU 占用完整的声明范围。遇到 FIFO 时钟跳变时，可从发生跳变的完整 major AU 重新计时。

首个 AU 若紧贴前缀，其起始时钟可能落在上一周期的尾标记或本周期的前缀内。接收器按采样率保留所有合法时钟刻度，结合后续 AU 的物理位置和相邻 `input_timing` 差值逐次缩小范围。已锁定的流仍可跨周期拼接一个 AU。

每个周期只交付一段连续的压缩数据。重新同步时，本周期内重启点之前的 AU 一并跳过。`acquisition_skip` 记录从前缀末端到重启点的物理字节数，含填充和分隔符。缺少完整可用的 major AU 时，接收器从下一处 Pa 重新搜索，跳过的载波计入 `discarded_bytes`。停止、失锁或采集缺口前已经确认的暂停仍计入结果。此前跨周期的 FBA 片段若未能接续，`abandoned_bytes` 单独记录其压缩字节数。恢复后按新段创建解码器。

[分块测试](../tests/transport_unpack.py)在 192 kHz 信号中把 AU 12 的前四字节放在中间标记之前，AU 11 的损坏长度覆盖了这个重启点。恢复后交付 AU 12 至 23。另一组在时钟错位的 AU 的 `EXTRA_DATA` 中嵌入完整的 major AU。首次接收、连续接收和跨周期拼接时都跳过内层 AU，从外层 AU 的末尾继续搜索。

## 接收 DTS Type IV

DTS-UHD 的 [PBR 预取](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=66)可跨突发和物理 AU。冷启动从首个标记的位置开始缓存，按目录给出的初始延迟等待。连续接收沿用已有队列和倒计时。等待期间最多缓存 128 KiB，开始播放后按每个 AU 取走一帧 XLL，再对剩余数据检查同一上限。

收发端对照当前 FTOC 与受 CRC 保护的 XLL 公共头。常规流的校验范围是一个 `0x40` 开头、后接一个或多个 `0x41` 或 `0x42` 的完整 XLL 帧，允许 NULL 空块。接收器在[跨突发公共头](formats/dts-transport-reference.md#常规-xll-时钟与恢复)收齐时校验。PBR 流按 FTOC 核对可用字节数，音频到期时使用队首公共头，可全部来自前一包或跨包拼齐。

- 各逻辑音频块的长度合计须大于零，且等于 XLL 帧长。按[表 4-2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=32)，`0x40` 从首个逻辑音频字节开始，占用完整的公共头。`0x41` 和 `0x42` 分别计一组和两组声道，NULL 空块计零组。总组数须与公共头一致。
- [XLL 段数乘以每段单带样本数](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=122)须等于[目录样本数](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=56)除以频带数。采样率在 48 kHz 及以下时每段每带最多 256 个样本，更高时最多 512 个。每带的最高采样率为 96 kHz，传输校验按采样率使用一、二或四带。实际 PCM 解码范围见 [XLL 波形重构](formats/dts-uhd-objects.md#双频带波形重构)。
- 对上述完整 XLL 帧，收发端还逐组核对[声道组头的长度、CRC 和采样率](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=128)。每个头须落在所属块内，`0x42` 块的两个头各自校验。`sFreqIndex` 给出编码端插值后的采样率，应与 FTOC 的节目采样率一致。冲突时报告 `invalid_dts_uhd_xll_set_rate`。[预取的声道组头](formats/dts-transport-reference.md#声道组采样率与预取)在相应逻辑帧到期时校验。独立目录探测仍按块定位，波形解码另行检查精度、映射和残差。

后续预取帧按各自的帧长定位，接收器据此核对本包首个新同步字的位置。每帧的块划分与时长在该帧到期时校验。最后一个完整周期收齐后才更新队列、延迟计数并交付物理 AU。[组内切换测试](formats/dts-transport-reference.md#预取组内逐帧切换)核对了不同突发数和延迟因子下的压缩字节和软件时钟。

`ooa unpack dts-iv` 读取小端 16 位交织载波。输出文件保存按编码顺序排列的物理 AU，含 XLL 预取片段。标准输出逐行报告 JSON，`byte_offset` 为该 AU 第一个 Pa 相对输入起点的字节位置，`byte_count` 为还原出的压缩字节数。每条 AU 记录发出前写出相应压缩字节。输出须用新文件名。

```sh
build/ooa unpack dts-iv track.iec restored.dtsuhd > clock.jsonl
build/ooa unpack dts-iv - restored.dts < album.iec
```

- `hd` 对应 profile 0。每个周期交付一个 AU，读取器核对包装头、长度、ExSS 目录和时钟。独立 LBR 续帧沿用初始化时声明的时长。
- 独立 XLL 资产须在首帧建立同步。接收器按逻辑资产编号保存预取队列，交付时核对当前帧的残差绑定。独立 XLL 只能使用独立波形，其他节目的 Core 不能作为其参考。发送器逐 AU 校验可见的声道组头，跨包后才可见的依赖由接收器在帧到期时核对。严格接收允许带匹配 Core 的资产先按 Core 时钟传输，搜索模式要求从完整初始化信息重新锁定。
- `raw` 与 `fefe` 对应实验性 profile 1。按 [MBControl](#块头与周期容量) 的序号拼接非空分片，按 FTOC 核对物理 AU 长度及持续时间。同一 AU 内的周期、突发数和延迟因子须一致。下一个 AU 可改变突发数或延迟因子。分片可以不等长。`ooa hdmi --inspect` 另核对单个 OOA 封装器的固定配置及均分规则。
- 首个 AU 需有完整同步信息。一次连续接收使用固定的映射、载波频率及通道数。默认严格接收从已知边界开始，传输错误会终止读取。

### 交织载波中的主服务

[IEC 61937-1 §6.1.6、§6.1.8.6](https://standards.iteh.ai/catalog/standards/iec/ce10509c-b263-4899-8e4c-7d4af2ad9033/iec-61937-1-2021)用 Pc 位 13–15 区分时间复用的码流。单流接收器选择编号 0。一个周期从当前 Pa 延续到相同编号的下一个 Pa。OOA 接收编号 0 的 DTS Type IV 音频，并允许在主突发结束后的剩余空间内放置编号 1–7 的 Type IV 关联突发。

- 每个关联突发须从完整载波帧起点开始并落在同一主周期内。接收器检查前导、类型、周期码、Pd 与末字补位。相邻音频突发之间及主周期末尾至少保留四个全零子帧，即八字节。跨块读取和跨突发分片均保留检查位置。
- Pc 位 7 为 0 时，主流和关联流的 DTS-HD 共用 12 字节包装头检查。包装头给出的 AU 长度 `n` 须能容纳 4 字节同步字。Pd 须等于 `align16(8 + 12 + n) − 8`，其中 `align16` 向上对齐到 16 字节。接收器核对固定标记、AU 长度和对齐补零。突发间隔从 Pd 末尾起算。搜索遇到包装冲突时，会在已收到的字节中继续寻找主服务的 Pa。关联流的 Pc 位 7 为 1 时按[无效载荷规则](formats/dts-transport-reference.md#标记无效的突发)跳过对应的载荷。
- Pc 位 7 为 0 的 DTS-UHD 关联突发须有合法的 [MBControl](#块头与周期容量)。保留位为零，`BurstIndex < MaxBursts`。序号零且控制字节后为 `01` 时，接收器按 FEFE 映射核对块头和分片长度。接收可从任意关联续片开始，续片中的 `01` 也可能是 raw 数据。[关联前导与主服务恢复测试](formats/dts-transport-reference.md#关联前导与主服务恢复)覆盖载荷内的 Pa、错误标记与 XLL 预取。
- 关联服务可以使用自己的突发周期和分片数。接收器按 Pd 跳过其载荷。交付的 AU、预测与预取历史、暂停提示、MBControl 和名义延迟均来自主服务。周期内的关联突发与主服务共用实收时间，额外计时为零。搜索从关联突发起步时，其载荷计入丢弃字节。
- 验证范围限于关联突发的传输边界。关联服务的完整 AU、节目时钟、压缩数据和解码能力另验。严格模式从主服务的 Pa 开始。发送器和 `ooa hdmi --inspect` 仍按单一服务工作。

[分块接收测试](../tests/transport_unpack.py)在同一载波交织每帧 2、4、8 个突发的服务。[采集测试](../tests/transport_timed.py)在关联载荷中丢失一帧，按原始采集时钟从下一主同步帧恢复。另用 [bitstream-decoders 0.2.2 的 IEC 扫描器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L227-L345)定位 24 组输入中的 624 个主突发和 1,440 个关联突发。项目程序按编号分组并解释 MBControl，192 个主 AU 的时间、长度及摘要与 FFprobe 读取的分片 MP4 吻合。关联服务的原始 AU 逐字节核对了 352 次。此对照使用独立的突发定位，第三方原生 MBControl 重组仍待验证。

### 从任意字节恢复

```sh
build/ooa unpack dts-iv capture.iec recovered.dts --resync > segments.jsonl
```

传输 ABI 1.7 提供 `receive_dts_sync`。搜索模式逐字节定位 Pa、Pb，核对 Pc、Pd 和整个序列。每个候选最多八个周期，每周期最多 65,536 字节。

分块输入时，接收器按已到达的字节核对 MBControl、FEFE 块头、DTS-HD 包装头和零填充。DTS-HD 载荷为独立 ExSS 0，或由大端 16 位 Core、必要的 32 位边界零填充和 ExSS 0 组成。收到 Core 头后即可核对采样率、帧时长对应的载波周期和对齐后保留给 ExSS 的空间。ExSS 头的第三个 16 位字给出子流序号，第五个字到达时即可核对其声明的子流终点与包装内的 AU 终点。

收到完整 ExSS 目录后，接收器校验目录 CRC，按上一有效 AU 的声明恢复省略的静态字段。目录已确定时长时，接收器核对载波周期，并按组件偏移逐个核对 LBR 初始化头或续帧。续帧按逻辑资产 ID 查找上一有效 AU 的时长。目录、载波周期或 LBR 时长发生冲突时，接收器可在当前周期收齐前拒绝该候选。完整周期通过检查后才更新目录和时钟。

DTS-UHD 可在重组期间核对跨片 FTOC 的同步字、前驱要求及适用的 CRC。FTOC 收齐后，接收器按物理 AU 字节数核对当前片长和剩余突发容量。通用混合的同步帧和预测帧均按目录声明逐块校验元数据。对于带 CRC 的块，接收器在收到块末尾所在的完整 16 位载波字时核对 CRC，即使校验码跨越两个突发。严格模式在校验失败时返回 `REJECTED`，`byte_offset` 指向该 AU 首个 Pa。

搜索模式发现矛盾后立即在缓存中查找下一处前导，[管道仍打开时即可恢复](formats/dts-transport-reference.md#管道中的重同步)。候选仍符合传输规则时，载荷中的 Pa、Pb 按压缩数据保留，直至收齐周期、遇到采集时钟缺口或 EOF。整个序列通过校验后，接收器才提交预测与预取状态并交付 AU。

[IEC 61937-1 表 5](https://cdn.standards.iteh.ai/samples/101993/f9c9621694de4bdcbc934f16d281bf1d/IEC-61937-1-2021.pdf#page=13)规定 Pc 位 7 为 1 时，当前载荷无效。主服务出现该标记时，严格模式在前导收齐时返回 `REJECTED`，位置为该突发的 Pa。搜索和采集时钟模式丢弃尚未交付的 AU，清除预测与预取历史。对类型和周期受支持、Pd 在周期容量内的 Type IV 前导，接收器[跳过整个无效载荷](formats/dts-transport-reference.md#标记无效的突发)，包括 MBControl 和最后一个 16 位字的补位。其后从下一个可能的 Pa 重新搜索。若采集在载荷中途出现缺口，丢弃范围在缺口处截止。缺少外部时钟时，接收器信任范围内的 Pd，直到载荷结束或 EOF。Pd 越界时仍按损坏前导处理。

- DTS-HD 起点须带 ExSS 静态目录。LBR 需要初始化头，XLL 需要声明同步位置。DTS-UHD 从突发序号零开始重组，首个物理 AU 必须具备同步帧目录。残片和缺少历史的预测帧会被跳过。预取流从同步帧开始仍可能需要等待音频。
- `segment_index` 从 0 开始。失去同步或收到 [STOP](#载波与暂停时钟) 后，下一段须独立初始化。锁定时编号加一，`first_carrier_frame` 从零计时。映射、通道数或载波频率切换时，如果当前 Pa 本身就是新的同步起点，可以从该位置直接恢复。
- `unit.byte_offset` 始终相对输入起点。`discarded_bytes` 记录本次恢复前跳过的字节，包括首段之前的残片。若接收器在暂停后的第一个音频 Pa 重新锁定，[暂停按原载波计量](formats/dts-transport-reference.md#普通暂停后的格式切换)。若还要跳过坏数据或遇到采集缺口，尚未交付的暂停字节也计入丢弃长度。
- 命令行将各段的压缩 AU 依次写入同一文件。宿主按逐条 `byte_count` 划分输出，在段号变化时重置解码器。原始文件偏移、分段时钟与压缩文件偏移各自独立。若一个完整序列消失且剩余结构仍然连续，判断缺失时长需要外部时间戳。

**独立 LBR 的节目切换。** [TS 102 114 §9.3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=157)要求采样率变化时重新初始化 LBR 解码器。即使载波时钟保持固定，`receive_dts_sync` 和 `receive_dts_timed` 也会在[可独立起播的节目切换点](formats/dts-transport-reference.md#独立-lbr-的节目切换)增加段号。该 AU 的 `first_carrier_frame` 归零，前置暂停、实收字节位置和绝对采集时刻照常报告。严格接口 `receive_dts` 按载波连续交付，由宿主处理节目切换。

对于已交付有效 AU 的输入，首个 `END` 在 `discarded_bytes` 报告尾部无法恢复的字节，命令行单列 `trailing_discard`。整个输入缺少同步 AU、独立 XLL 仍在首次预取或 DTS-UHD 仍在等待初始 XLL 数据时返回 `REJECTED`。

### 用采集时钟检测整帧丢失

```sh
build/ooa unpack dts-iv capture.iec recovered.dts --clock capture.txt > segments.jsonl
```

`capture.iec` 按采集顺序保存交错的小端 16 位载波字，也可以用 `-` 从标准输入读取。`capture.txt` 每个非空行依次列出起始载波帧号、载波频率、通道数和实收帧数，字段为十进制无符号整数，以空白分隔。每行最多 255 字节，每块对应的字节数为帧数 × 通道数 × 2，范围为 1 到 `UINT32_MAX`。所有行合计应恰好覆盖输入。

```text
90000 192000 2 4096
98192 192000 2 4096
```

第一块覆盖帧号 90000 至 94095，第二块从 98192 开始。两块之间缺失 4,096 个载波帧。若两块各自包含一个完整同步 AU，第二个 AU 的 `byte_offset` 为 16,384，`capture_first_carrier_frame` 为 98,192，`missing_carrier_frames` 为 4,096，`discarded_bytes` 为 0。段号从 0 变为 1，段内 `first_carrier_frame` 回到 0。

- 采集端应提供跨缺口连续计时的帧号。只按实收字节数累计会抹去整个 AU 的缺口。缺帧数来自块之间的时间差，包含两次 AU 交付之间的全部缺口。首块之前与末块之后的时间未知。
- 音频突发和一段暂停的首个前导从载波帧的第一通道开始。段内的暂停记录按 IEC 60958 立体声对齐。时钟跳变时，接收器先交付此前已收齐的 AU，再清除解析历史。新段从下一个可独立初始化的 AU 开始。跳过的残片和续帧计入 `discarded_bytes`。
- 宿主根据 `segment_index` 重置解码器。`capture_first_carrier_frame` 定位该 AU 在录制中的起点，实际声音起点还取决于解码预取。接收器按原样交付压缩 AU，补偿缺失时长由宿主决定。首个 `END` 的剩余缺帧和丢弃字节由 `trailing_discard` 报告。

**中断的 DTS-UHD 序列。** 定时接收遇到分片中断时，已经逐片通过校验的完整周期计入丢弃字节，搜索从尚待确认的周期继续。若整个序列的目录或音频校验失败，接收器仍会回查缓存。

从采集开头或时钟缺口后读到[续片](formats/dts-transport-reference.md#采集边界的续片)时，接收器用当前 Pa 的帧号减去 `BurstIndex × 每周期载波帧数`，推算首片的位置。首片落在本次连续采集之前，且与此前交付的 AU 时间区间相容时，接收器等待这个续片的完整周期。周期、控制字和填充均通过检查后，整片计入 `discarded_bytes`，载荷中的 Pa、Pb 保持为压缩数据。周期截断或声明与时钟矛盾时，继续在实收字节中搜索。

### 载波与暂停时钟

`first_carrier_frame / carrier_rate_hz` 为起点秒数，`carrier_frames` 覆盖当前 AU 的全部突发。profile 1 的 `nominal_delay_frames` 为帧时长加上时长除以 `delay_factor` 的结果，单位为载波帧。profile 0 的两个延迟字段置零，表示该计算不适用。设备和扬声器的实际延迟另测。

[IEC 61937-1 §7.2 表 9](https://standards.iteh.ai/catalog/standards/iec/ce10509c-b263-4899-8e4c-7d4af2ad9033/iec-61937-1-2021)定义两种暂停。两者的 Pd 都为 32，载荷包含一个 16 位样本数提示和一个全零保留字。暂停按实收的交错载波帧计时，只能出现在完整 AU 之间或流的首尾。

- **普通暂停**（`Pc = 0x0003`）在同一段内保留预测与预取历史，暂停时长计入下一 AU 的 `first_carrier_frame`。若此处切换格式并从紧邻的同步 AU 开启新段，接收器保留 `pause_carrier_frames` 和 `first_gap_samples`，新段的 `first_carrier_frame` 从零开始。
- **STOP**（`Pc = 0x0103`）结束当前帧序列。严格模式允许尾部 STOP，之后再遇到音频会返回 `REJECTED`。接收多段时使用搜索或采集时钟模式。连续暂停中只要出现一次 STOP，下一 AU 就须从同步帧开始，宿主按段号重建解码器。此时暂停按前一段的通道数和频率计量，新段的首个音频 Pa 为零时刻。若 STOP 后只有暂停，首次 `END` 仍报告这些暂停。流末尾 XLL 初始预取尚未完成时返回 `REJECTED`。
- **起播前的暂停**可用于辅助同步。`receive_dts_timed` 从采集块得知载波格式，可将紧接首个同步 AU 之前的暂停计入 `pause_carrier_frames`。首个音频 Pa 的段内时刻仍为零，绝对帧号包含这段暂停。缺少采集时钟时，严格模式要求首个前导属于音频，搜索模式将起播前的字节计入 `discarded_bytes`。

接收器按每条记录的实际间距定位下一处前导。

- [IEC 61937-5 §5.3.4](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=5) 建议暂停前导间隔为三个 IEC 60958 帧，即 12 字节。为精确补足间隔，OOA 接收每条记录占 3、4 或 5 个 IEC 60958 帧的序列。记录的 12 字节之后可跟 0、4 或 8 字节零填充。整段暂停必须占用整数个载波帧。八通道每个载波帧有 16 字节，因此 32 字节空隙允许按 3+5、4+4 或 5+3 个 IEC 帧排列。最后一种排列的第二个前导位于字节 20。
- 八通道也支持 [Kodi DTS 暂停序列](formats/dts-transport-reference.md#暂停声明与实收间隔)的 48 字节间隔，每组一个暂停突发，其余 36 字节填零。Kodi 记录从载波帧的第一通道开始。接收器保留跨帧的字节位置，在下一前导、采集时钟断点或输入结束时核对末段长度。缺失完整前导、非零保留字或非零填充均按传输错误处理。

`pause_carrier_frames` 记录当前 AU 前实收的暂停帧数。`first_gap_samples` 是首个暂停负载字的节目样本数提示。以八通道、192 kHz 载波和 48 kHz 节目为例，提示 1,104 个样本对应 23 ms，实际写入 3,840 帧时仅经过 20 ms。结尾的暂停由命令行单列为 `trailing_pause`，压缩文件只写音频 AU。

#### STOP 与预取恢复对照

[逐帧测试](../tools/dts_transport/stop_clock.py)使用 48 和 192 kHz 的[自写预取流](../tests/fixtures/dts_uhd_pbr.hpp)。Python 参考封装器生成 raw 和 FEFE 周期，每个 AU 轮换延迟因子。测试在 AU 3 和 4 之间插入 Kodi 21.3 生成的普通暂停。实验组只把第二个暂停的 Pc 位 8 置为 1。两组的首个样本数提示、间隔和音频完全相同。

| 组别 | 配置 | 突发 | 物理 AU | 5.1 PCM 帧 | 其中等待静音帧 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 普通暂停 | 14 | 352 | 112 | 155,648 | 58,368 |
| STOP | 14 | 352 | 112 | 155,648 | 77,824 |

[bitstream-decoders](formats/dts-transport-reference.md#暂停突发与-mbcontrol-名义延迟)定位 Pa 并测量停送时长，FFprobe 9.1 读取 MP4 包的 PTS、时长和摘要。224 个 AU 的时间和压缩字节全部吻合。测试程序按 IEC 表 6、7 解读每种映射的 60 种 MBControl 码值，逐突发核对名义输出时刻。第三方扫描器将两种 Pc 都识别为暂停，STOP 语义及分段由 OOA 接收器处理。

测试宿主在段内帧号归零时启动新的 OOA 解码器。普通暂停保留了提前送达的 XLL 字节，AU 4 直接输出有效波形。STOP 后从同步 AU 4 冷启动，按[初始预取延迟](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=66)等待一帧，AU 5 恢复。六路样本逐点与预期波形比较，误差均在 `1e-6` 以内。

按[暂停突发与控制字](formats/dts-transport-reference.md#暂停突发与控制字)准备参考文件，再执行以下命令。

```sh
python3 -B tools/dts_transport/stop_clock.py build/ooa_streams build/ooa_dts_host_fixture \
  --cli build/ooa --iec "$rx/iec.rs" --kodi "$rx" --pdf "$rx/spec.pdf" --ffprobe ffprobe
```

### C11 接收流程

1. 用 `ooa_transport_get_api(1, 6, sizeof(api), &api)` 协商函数表，调用 `api.create_dts_receiver(&receiver)`。每个接收器只由一个工作线程使用。
2. 将任意非空输入块交给 `api.receive_dts(receiver, data, size, &unit)`。`OOA_TRANSPORT_OK` 交付一帧，使用 `unit.bytes` 和 `unit.byte_count` 后继续提交 `unit.consumed_bytes` 之后的余量。`OOA_TRANSPORT_NEED_INPUT` 表示整块已消费。跨调用保留数据或诊断需复制。
3. 用 `api.receive_dts(receiver, NULL, 0, &unit)` 表示 EOF。完整输入返回 `OOA_TRANSPORT_END`，第一次返回时附带尾部暂停信息。空输入、截断的周期或序列、尚在等待初始 XLL 的流返回 `OOA_TRANSPORT_REJECTED`。`unit.byte_offset` 定位到出错的载波周期、序列首部或 EOF。
4. 出错或切流后调用 `api.reset_receiver(receiver)` 清除时钟、半包和解码前的目录状态。使用完毕调用 `api.destroy_receiver(receiver)`。

使用搜索模式时，将最低次版本设为 7，以 `ooa_transport_sync_unit` 接收结果。`result.unit` 沿用严格模式的 AU 字段，同一接收器切换模式前需重置。

| `receive_dts_sync` 的输入 | 宿主处理 |
| --- | --- |
| 非空数据块 | 每次 `OK` 先消费 AU，再按 `result.unit.consumed_bytes` 推进输入。回读缓存时该值可能为零，余量原样重交 |
| 非空指针、长度 0 | 仅提取缓存中的 AU。在等待下一批管道数据前重复取帧，直到 `NEED_INPUT` |
| `NULL`、长度 0 | 标记 EOF。尚可从未完成的候选周期中找回完整 AU。每次 `OK` 后继续排空，直到 `END` 或 `REJECTED` |

带时钟的接收使用最低次版本 8。将 `read_output` 的 `ooa_transport_delivery` 或采集端的等价信息交给 `api.receive_dts_timed(receiver, data, &block, &result)`。`result.sync` 为 1.7 的接收结果。

- 首块确定频率（128,000、176,400 或 192,000 Hz）和通道数（2 或 8）。重叠、倒序、长度错误或格式变化的块返回 `INVALID_ARGUMENT`，可更正后重交。经解析的 AU 与声明格式冲突时返回 `REJECTED`，需重置。
- `OK` 后先处理 AU，再将数据指针推进 `result.sync.unit.consumed_bytes` 个字节。用该值除以 `2 * block.carrier_channels` 得到已消费帧数，据此增加 `first_carrier_frame`，扣减 `carrier_frames` 和对应的 `byte_count`。零消费表示从旧缓存交付，原块原样重交。`NEED_INPUT` 表示当前块已用完。
- `block` 传 `NULL` 且 `data` 非空时轮询缓存。两者都传 `NULL` 时排空至 `END` 或 `REJECTED`。所有接收模式均在工作线程运行。

## 调用和生命周期

1. 将主版本、最低次版本、函数表容量和地址传入 `ooa_transport_get_api`。库写入容量允许的最高完整版本，`abi_minor` 与 `written_size` 描述实际写入的表。原有 1.0 宿主仍收到截至 `destroy` 的 1.0 表。使用队列读取时最低次版本为 1，使用新增的 DTS-HD 时钟、独立 ExSS 或双通道载波时为 2。1.2 与 1.1 共用相同的函数表布局。1.3 在表尾追加 `create_dts_uhd` 和 `push_sequence`，1.4 追加 `create_dts_compatible`，1.5 依次追加 `create_dts_uhd_fefe` 和 `peek_output`，1.6 追加四个接收函数，1.7 追加 `receive_dts_sync`，1.8 追加 `receive_dts_timed`，1.9 追加 `peek_output_info`。协商失败时输出表保持原值。
2. 用对应的构造函数创建句柄。一个工作线程依次调用 `push` 和 `finish`。成功的 `push` 消费整个 AU。AC-3、E-AC-3、独立 DTS Core 和 DTS-HD Type IV 每次返回一个周期。提取兼容 Core 时每次返回零或一个周期，TrueHD MAT 每次返回零到两个周期。返回零个周期时继续提交下一个 AU。DTS-UHD 通过 `push_sequence` 提交，其他格式也可使用此函数。
3. 按顺序消费 `bursts[0 .. burst_count)`。宿主持有结果结构，`bytes` 和 `error` 指向库内存，借用至同一句柄下一次 `push`、`push_sequence`、`finish`、`reset` 或 `destroy`。跨调用保存或异步交付前复制所需内容。
4. 流结束时调用一次 `finish`。TrueHD MAT 会填充并返回尚未发出的最后一个周期，空的 TrueHD 流会被拒绝。成功后重复调用返回零个周期。此时继续 `push` 需要先 `reset`。
5. `reset` 保留格式和队列容量，丢弃待输出数据，重置时钟、ExSS 历史和输入字节位置。卸载库之前用创建句柄的函数表调用 `destroy`。

## 按帧读取载波

默认只交付完整周期。首次 `push` 前或 `reset` 后，调用 `prepare_output(handle, capacity_periods)` 启用队列。容量按周期计，零关闭队列。单个 TrueHD AU 最多同时结束两个 MAT 周期，每次提交前须有两个空位，排空尾部最多需要一个。DTS-UHD 每次需为整组突发预留空位。其余格式每次提交需要一个空位。一个周期读完后才释放其位置。

工作线程仍收到相同的借用视图。选择队列输出时，数据只从 `read_output` 交给下游，以免重复播放。单个消费线程可与工作线程并行。`peek_output`、`peek_output_info` 和 `read_output` 共用这个消费线程，三者均无分配、无锁。缓冲分配和回收由工作线程负责。调用 `prepare_output`、`reset` 或 `destroy` 前先停止两端。

ABI 1.5 提供可选的 `peek_output(handle, &period)`。[Windows WASAPI 适配器](formats/wasapi.md#启动和逐包交付)使用它在协商端点格式前取得队首周期的元数据。函数将快照复制到宿主持有的 `ooa_transport_period`，队列内容和读取位置保持原样。

| 快照字段 | 单位和范围 |
| --- | --- |
| `first_carrier_frame` | 下一个未读载波帧的序号，从零起算。部分读取同一周期后，该值随已交付帧数推进。 |
| `carrier_frames`、`carrier_rate_hz`、`carrier_channels` | 当前完整周期的帧数、载波频率和每帧的 16 位字数。部分读取后仍报告整个周期的长度。 |
| `pc`、`pd` | 当前周期前导中的原始值。 |
| `source_rate_hz`、`source_channels` | 当前周期可由封装器确认的节目采样率和声道数。各项独立取值，未知项为零。 |

例如从首个 1,536 帧的 AC-3 周期读出 257 帧，再调用 `peek_output` 时，`first_carrier_frame` 为 257，`carrier_frames` 仍为 1,536。队列为空时，生产端仍在接收输入则返回 `OOA_TRANSPORT_NEED_INPUT`，成功结束且队列已排空则返回 `OOA_TRANSPORT_END`。失败或空队列时，传入的快照结构清零。

`read_output(handle, dst, capacity_bytes, &delivery)` 按字节接收容量，只复制已发布的完整载波帧，可跨多个周期。有数据时至少应容纳一帧，多余的零散字节保留原值。成功时 `byte_count` 可能小于容量，尾部由宿主处理。每次只推进实际交付的 `carrier_frames`。本次首帧从建流或重置后的第零帧起算，时间为 `first_carrier_frame / (double)carrier_rate_hz`。该时钟包括前导与间隔，独立于解码后 PCM 的时钟。

### E-AC-3 队首声明

传输 ABI 1.9 的 `api.peek_output_info(handle, &info)` 返回宿主持有的 `ooa_transport_period_info`。`info.period` 与 `peek_output` 的结果相同。`info.flags`、`info.eac3_channel_map` 和周期数据由生产端一起发布，部分读取期间标志和位置表保持原值。失败或空队列时结构清零。需要按声明切换格式的宿主应在每个周期开始前重新查询，并把本次读取限制在本周期剩余帧数内。

`eac3_channel_map` 使用 TS 102 366 表 E.1.4 的 16 位声道位置。独立子流的默认位置与各依赖子流的有效位置取并集。同为七声道，`0xfa00` 表示带后环绕的 7.0，`0xf810` 表示带前高的 5.0.2。非 E-AC-3、双单声道主流或位置不确定的节目返回零。该表描述编码声床，Windows 扬声器掩码需按位置另行转换。

| `flags` 位 | 当前周期满足的条件 |
| --- | --- |
| `OOA_TRANSPORT_EAC3_TYPE_A`（1） | 一个独立 E-AC-3 节目，单个六块时间组，各同步帧 CRC 有效。仅末帧声明 Type A，`addbsi` 以 `0x01` 和 1 至 16 的复杂度字节开头。有依赖子流时由最后一个依赖子流承载。 |
| `OOA_TRANSPORT_EAC3_JOC_AUX`（2） | 同时满足上项。末帧 `auxdata` 恰好容纳一个 EMDF v0 容器，各有一份同组的 OAMD（11）与 JOC（14）。JOC 头为配置 0 至 4、扩展值 0，声道位置与下混配置相符。OAMD 解析所得槽数与复杂度一致，也等于 JOC 行数加旁路 LFE 数。LFE 数与声床一致，排除 LFE2。 |

以上是 OOA 交付路径的证据范围。标志为零表示当前周期缺少这组证据。工作线程从已声明的辅助区边界读取，`skipfld`、多个 EMDF 容器及多节目输入沿用普通载波。WASAPI 据此选择[播放描述符](formats/wasapi.md#选择-dd-播放描述符)，Core Audio 的[逐节目交付](formats/hdmi.md#逐节目交付-e-ac-3)入口同时核对声道位置与 JOC_AUX。JOC 熵码、音频块、EMDF 保护值、对象重构和接收端能力均需另验。

### 传输状态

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

下例适用于通过 `api.create` 创建的格式。宿主按顺序提交已分帧的输入，将载波写入打开的二进制文件。最后一次循环排空尾部周期。[DTS-UHD](#dts-uhd-多突发)使用专用构造函数和 `push_sequence`。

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

构建树和 `stream-tools` 安装组件的 `ooa pack` 通过以上 C 函数表工作。格式参数为 `ac3`、`eac3`、`dts`、`dts-compatible`、`dts-hd`、`dts-hd-2ch`、`dts-uhd` 或 `truehd`，随后是输入路径和新的输出路径。文件配置可以在末尾指定 [`--coded-stream N`](formats/dts.md#读取容器中的原始轨道)。输出为包含前导、载荷和间隔的完整周期，JSON 报告单位数、周期数、载波率、通道数和文件长度。

```sh
build/ooa pack eac3 tests/c_api_room.ec3 room.iec --chunk-frames 257
build/ooa hdmi --inspect room.iec
build/ooa pack truehd movie.thd movie.iec
build/ooa pack truehd feature.thd+ac3 feature.iec --chunk-frames 257
build/ooa hdmi --inspect feature.iec
build/ooa pack dts-hd album.dtshd album.iec
build/ooa pack dts-hd-2ch express.mp4 express.iec --coded-stream 1
```

`--chunk-frames N` 通过队列交付，每次最多读取 1 至 65,535 帧。报告增加 `chunk_frames`、成功读取次数 `output_reads` 和总帧数 `carrier_frames`。分块大小只影响读取次数，载波字节保持一致。

- AC-3 和 DTS Core 的 Pd 为有效位数，奇数长度末字节放在最后一个载波字的高位。E-AC-3 以字节计，保留主子流 bsmod 和原有 JOC 数据。短帧从 convsync 或 blkid 边界开始。非零 bsmod 与奇数 DTS 长度可能和 FFmpeg 9.1 的 spdif 封装不同。
- DTS Core 需要留出前导与四个零子帧。512 样本对应 2048 字节载波周期，已占满周期的原始 DTS 帧无法再放入前导。DTS-HD 的容量取决于[载波通道数和帧长](#dts-hd-type-iv)。[IEC 61937-5 修订说明](https://cdn.standards.iteh.ai/samples/100480/6bf3a531abd94bb8bfb2bc3218053c14/IEC-61937-5-2006-AMD1-2019.pdf#page=5)
- `pack truehd` 按内容识别纯 FBA、带 [16 字节 SMPTE 时间戳](formats/truehd.md#文件工具与容器)的 FBA 和[交织 AC-3 伴随帧](formats/truehd.md#交织的-ac-3-伴随帧)的文件。第三种输入逐帧校验交织位置、AC-3 帧头和两段 CRC，另报 `companion_frames` 与 `companion_bytes`。MAT 1.0 载荷只包含原始 FBA 音频和封装标记、填充。`access_units` 仅统计 FBA AU。裸文件错误偏移从文件起点计数，容器音轨和传输 API 从首个 AU 计数。
- TrueHD 使用 [FBA 的 input_timing](https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf#page=20)，按 16 位模时钟定位 AU，允许跨过中间标记和周期边界。时间重叠或空周期返回错误。`finish` 排出最后一个周期。[IEC 61937-9](https://preview.sist.si/sist-preview/22795/80fd06255a29447e9a2d41989a9cfa47/IEC-61937-9-2017.pdf#page=9)

[`ooa hdmi`](formats/hdmi.md) 提供跨平台的载波校验与 Windows 描述符生成。显式运行 `--check` 时，macOS 比对 Core Audio 的物理和虚拟格式，Windows 查询 WASAPI 独占格式支持。报告的 `passthrough` 始终为 `untested`。时钟和接收端解码由宿主在已确认的压缩路径上另行验收。

## 离线封装与解包互通

[`verify_transport_interop.py`](../tools/verify_transport_interop.py) 使用仓库自写合成信号和单独安装的 FFmpeg 9.1。FFmpeg 需提供 `lavfi` 输入、`ac3`、`eac3`、`dca`、`truehd` 编码器及 `spdif` 复用和解复用功能。脚本为 `ooa_streams pack` 指定 `--chunk-frames 257`，从队列分块读取载波。以下命令适用于单配置构建。

```sh
cmake -S . -B build -DBUILD_TESTING=ON -DOOA_BUILD_STREAMS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target ooa_streams ooa_dts_host_fixture
python3 -B tools/verify_transport_interop.py build/ooa_streams build/ooa_dts_host_fixture --ffmpeg ffmpeg
```

| 路径 | 验证内容 | FFmpeg 9.1 对照结果 |
| --- | --- | --- |
| AC-3、E-AC-3、DTS Core I 至 III | 覆盖 32、44.1、48 kHz，E-AC-3 短帧与 JOC。OOA 接收 DTS 的 14/16 位大小端变体及跨子流、分片输入。FFmpeg 封装预先选定的原始 Core 帧，并独立解包 OOA 输出。 | 26 组共 2,136,064 个载波字节逐字节相同。解包得到的 647,340 个压缩字节与原帧相同。 |
| 带独立 Core 的 DTS-HD Type IV | 同一条流内切换周期。八通道覆盖 512、1,024 刻度，双通道另覆盖 2,048、4,096 刻度。 | 两条流共 786,432 个载波字节相同。 |
| TrueHD MAT 1.0 | 六种源采样率及一条含 OAMD 的四子流输入，均跨越 16 位时钟回绕。末周期分别覆盖 1、12、13、23、24 个 AU。 | 分别对裸 AU 和带 SMPTE 头的文件运行。每组 7 条流共 464 个周期、28,508,160 个载波字节均与 FFmpeg 一致。 |
| TrueHD MAT 1.0，交织 AC-3 | 48、96、192 kHz 三条输入及一条含 OAMD 的四子流输入，各覆盖五种起始相位。FFmpeg 封装对应的纯 FBA。 | 20 组共 1,685 个周期、103,526,400 个载波字节与 FFmpeg 一致。 |

TrueHD 的 `finish` 排出最后一个周期。为使 FFmpeg 也交付该周期，脚本仅在参考输入末尾追加下一周期的首个 AU，保留它在合成流中的原始 `input_timing`。比较范围止于该 AU 所属周期之前，包含 OOA 末周期的全部标记和填充。

FFmpeg 9.1 的 `spdif` 解复用器用于表中第一行。反向接收测试使用 FFmpeg 生成音频周期，测试程序在首个周期后插入普通暂停，在全部周期后插入 STOP 并重发一遍。18 组输入覆盖 AC-3、E-AC-3 短帧和 JOC、六种 TrueHD 采样率及两条含 OAMD 的四子流输入。共核对 1,126 个音频周期、22,446 个 AU，恢复的 12,487,944 个压缩字节均与原流一致。暂停和 STOP 由[测试程序](../tools/verify_transport_interop.py)生成。

其中一条四子流输入的 AU 11 跨越 MAT 中间标记，AU 23 跨越周期尾和普通暂停。包含交织 AC-3 的文件经 OOA 封装后，三个周期共 184,320 字节与 FFmpeg 封装纯 FBA 的结果一致。接收端依次交付 23、25、24 个完整 AU。[管道测试](../tests/transport_unpack.py)另核对文件可读时刻、只有 AU 前段的周期、跨段变频和未完成 AU 遇到 STOP 的错误处理。

### dtshd 文件载波对照

`ooa pack` 可直接读取 [DTS-HD 文件](formats/dts.md#dtshd-文件)。`dts-compatible --presentation N` 沿节目声明的兼容链接选择 Core。封装器按 `STRMDATA` 中的完整 AU 顺序处理，保留预卷和节目尾帧，排除块对齐字节、元数据与创作标记。诊断使用文件绝对字节位置。

[八节目重封装对照](formats/dts-independent.md#dtshd-文件直接读取)逐帧轮换资产存储顺序。各节目提取的兼容 Core 共 48 个突发、98,304 字节，与 FFmpeg 直接对各自原始编码流执行 `dca_core` 和 `spdif` 的输出逐字节一致。

[互通工具](../tools/verify_transport_interop.py)使用 [dcadec 公开样本](https://github.com/foo86/dcadec-samples/tree/8665d5718888f2b9192516f86014cc3642ed653a)。FFprobe 9.1 对照 19 份原始文件、111 个 AU，共 538,996 个压缩字节。每包的文件位置、长度、SHA-256、PTS、持续时间和首包延迟均与文件目录及实际载荷一致。

| 封装路径 | 文件 | AU | 与外部封装器逐字节一致 | 对照来源 |
| --- | ---: | ---: | ---: | --- |
| `dts` | 4 | 24 | 49,152 | FFmpeg 9.1 |
| `dts-compatible --presentation 0` | 18 | 108 | 221,184 | FFmpeg 9.1 的 `dca_core` 与 `spdif` |
| `dts-hd`，带 Core 的八通道载波 | 14 | 84 | 2,752,512 | FFmpeg 9.1、Kodi 21.3 |
| `dts-hd-2ch`，带 Core 的双通道载波 | 10 | 60 | 491,520 | FFmpeg 9.1、Kodi 21.3 |
| `dts-hd`，独立 XLL 八通道载波 | 1 | 3 | 196,608 | [FFmpeg 社区提案 24424](https://code.ffmpeg.org/FFmpeg/FFmpeg/pulls/24424) 的固定提交 `75679cb5` |

各行可使用相同输入。双通道载波另有 5 个超容量样本，均在首个超限 AU 的 ExSS 位置拒绝，输出已清理。独立 XLL 的周期为 65,536 字节，超出该版本 Kodi 的 61,440 字节上限。该行只计提案版 FFmpeg 的结果。接收机的解码与扬声器时序需实机核对。

```sh
python3 -B tools/verify_transport_interop.py build/ooa_streams build/ooa_dts_host_fixture \
  --dtshd-corpus /path/to/dcadec-samples --receiver-clocks --ffmpeg ffmpeg --ffprobe ffprobe \
  --kodi-refs "$refs/kodi" --exss-ffmpeg "$refs/ref-build/ffmpeg"
```

`--androidx-ts TS DUMP` 使用 Media3 提取记录和 TS 包时间，验证 234 个 AU 的[外部时间戳与重同步](formats/dts-transport-reference.md#外部时间戳与重同步)。`--receiver-clocks` 另用 FFprobe 的 MP4 包时间和 SHA-256 校验[分块接收](#接收-dts-type-iv)，可单独运行。互通脚本还用 FFmpeg 将载波字按 256 帧分块写入 NUT，保留模拟丢失的时间间隔，使用 FFprobe 读回的 PTS 和时长生成 `--clock` 输入。`--kodi-refs` 增加暂停序列对照。`--kodi-refs` 和 `--exss-ffmpeg` 为可选参数。按下文配方准备对照版本，提案版需包含 `dtshd` 解复用器、DCA 解析器与解码器。

### 独立 ExSS 与 DTS-UHD 的外部对照

[`verify_dts_transport.py`](../tools/verify_dts_transport.py) 用自写素材生成普通和分片 MP4，轨道 0 为 PCM，轨道 1 为待测流。DTS-UHD 从 MP4 选轨，使用默认 `raw` 映射封装。独立 ExSS 从同一组裸 AU 封装。两者都从队列按 257 帧读取。FEFE 的逐字节对照见[软件接收测试](#dts-uhd-的-iec-软件接收)。

[FFprobe 9.1](https://ffmpeg.org/ffprobe.html) 逐包读取轨道 1 的 PTS、时长、长度和 SHA-256。脚本按 IEC 61937-5 修订版表 6、7 解析 OOA 输出，以前导位置和载波速率计算时间，按 Pd 取出载荷，在每个 AU 边界核对四项数据。分片长度取自载波，序号、突发数和延迟因子逐个核对。[Media3 DtsUtil](https://developer.android.com/reference/androidx/media3/extractor/DtsUtil) 接收连在一起的重组结果，自行分帧，核对帧长、采样率、微秒时长和 MIME 类型。省略时钟的帧沿用最近一次声明。

| 输入 | 配置 / AU / 突发 | 比对结果 |
| --- | ---: | --- |
| 独立 XLL，含 96 kHz、跨包预取和流 ID 切换 | 8 / 25 / 25 | FFprobe 与 Media3 均吻合。[Kodi 21.3 PackDTSHD](https://github.com/xbmc/xbmc/blob/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils/AEBitstreamPacker.cpp#L132) 和 FFmpeg 提案各生成 647,168 个载波字节，分别与 OOA 完全一致。 |
| 独立 LBR，8 至 48 kHz，含 6,144 样本帧 | 10 / 60 / 60 | FFprobe 与 Media3 均吻合。FFmpeg 提案生成的 3,932,160 个载波字节与 OOA 完全一致。每周期 65,536 字节，超过 [Kodi 21.3 缓冲容量](https://github.com/xbmc/xbmc/blob/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils/AEPackIEC61937.h#L14)。 |
| DTS-UHD Profile 2，双通道和八通道，所有突发数与延迟因子组合 | 32 / 512 / 1,920 | FFprobe、Media3 与 MediaInfo 均吻合。覆盖奇数字节载荷、非整除分片和预测帧。 |
| DTS-UHD Profile 3，双通道和八通道，含 44.1、88.2、176.4 和 192 kHz | 12 / 34 / 204 | FFprobe 逐包吻合。MediaInfo 核对其中 18 个无预取 AU。另 16 个 AU 含跨帧预取。 |

数量按配置累计。Kodi 对照程序接收原始 AU 和按 MP4 时长及指定载波算出的周期。[FFmpeg 社区提案 24424](https://code.ffmpeg.org/FFmpeg/FFmpeg/pulls/24424) 的对照构建取自作者的[固定提交](https://code.ffmpeg.org/piotrasd/FFmpeg/src/commit/75679cb578d5d3cf8cd282592cbb0af5cf2707b0/libavformat/spdifenc.c)，与正式版 FFmpeg 9.1 分开测试。9.1 的 `spdif` 复用器拒绝独立 ExSS。提案版本直接读取 MP4 轨道 1，以包时长、媒体时基和指定的 IEC 60958 帧率确定周期。例如六声道 LBR 在 90 kHz 媒体时钟下每包 11,520 刻度，对应 48 kHz 的 6,144 个节目样本。OOA 读取裸流中的 32 kHz 参考时钟和 4,096 个刻度。两端均交付 128 ms 的双通道周期，比较范围包括前导、包装头、压缩负载与全部填充。

[MediaInfo 26.12](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1511-L1612) 对重组后的 DTS-UHD 裸流独立分帧。脚本核对帧偏移、长度、同步标记以及同步帧的时长、参考时钟和采样率。该解析器需要前瞻下一个同步字，脚本只在它的输入末尾附加首个同步 AU，比对止于附加数据之前。MediaInfo [按逻辑块长度计算帧长](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1041-L1065)，跨帧预取时物理 AU 长度另由预取字段确定。内容 Profile 取自 MP4 声明，MediaInfo 的裸流标签只[依赖主版本号](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L218)。

DTS-UHD 另用 FFmpeg 9.1 的 [Type IV 周期编码](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavformat/spdifenc.c#L179-L192)与[通用 IEC 写入函数](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavformat/spdifenc.c#L836-L907)逐字节对照。FFmpeg 直接读取 MP4 的基础采样率、时基、包时长、PTS 和压缩载荷。[测试适配器](../tools/dts_transport/ffmpeg_uhd.c)按指定载波通道数与突发数换算周期，在每个 AU 起点用已写出的 IEC 帧数核对 PTS。44 组配置覆盖六种周期。Profile 2 的 20,971,520 字节与 Profile 3 的 1,441,792 字节均吻合，包括前导、末尾奇字节和全部填充。

适配器提供传输 profile 1 标志、原始帧均分、MBControl 和 Pd 的字节计数。[跨发送端周期切换](formats/dts-transport-reference.md#切换发送端的突发周期)覆盖 120 个切换点。探针按实收 Pc 划分计时区间，分别核对 Pa 定位、完整载荷字与停送帧数。上述规则仍待原生支持 DTS-UHD 的独立多突发封装器验证。所有路径的接收机解码与硬件时序另行验收。

#### 独立 ExSS 软件接收

[接收时钟对照](../tools/verify_transport_interop.py)可以单独使用外部封装器。以下命令的 `ffmpeg` 路径指向按下文配方构建的 ExSS 提案版。

```sh
python3 tools/verify_transport_interop.py build/ooa_streams build/ooa_dts_host_fixture --receiver-clocks --exss-ffmpeg /path/to/ffmpeg
```

对照覆盖 25 个 XLL 和 60 个 LBR 访问单元，使用 MP4 的包时间、长度与摘要核对载波恢复结果。DTS-UHD 的变突发数测试使用[独立编写的控制字和时钟向量](../tests/transport_timed.py)，第三方多突发封装器和实际接收设备仍待核对。

[接收测试](../tests/transport_receiver.py)把 Type IV profile 0 载波交给[独立进程](../tests/transport_receiver.rs)，首块 3 字节，后续每块最多 1,021 字节。[Omniphony spdif 0.1.1](https://github.com/mgth/Omniphony/blob/55af2c57d6092f72478c4a8f36350bb71703185e/omniphony-renderer/spdif/src/parser.rs) 搜索前导、报告 Pa 的绝对字节位置并按 Pd 提取载荷，[harletty-bridge 0.9.0](https://github.com/harletty/harletty-bridge/blob/v0.9.0/bridge-family-dts/src/dts_spdif.rs) 恢复字序并按包装头长度取出 AU。测试用 Pa 偏移和文件末尾位置除以预期载波字节率，核对各 AU 的起止时间。35 组配置的 184 个 AU 均与自写输入逐字节相同，起止时间吻合。下表按载波配置累计，解码列分别统计接收后的裸流。

| 输入 | 配置 / AU / 载波字节 | FFmpeg 9.1 直接解码的 AU / PCM 帧 | OOA 原生解码的 AU / PCM 帧 |
| --- | ---: | ---: | ---: |
| 独立 XLL，双通道及八通道载波 | 11 / 40 / 991,232 | 23 / 20,992 | 40 / 29,696 |
| 独立 LBR，双通道载波 | 24 / 144 / 9,437,184 | 54 / 147,456 | 144 / 451,584 |

**XLL 的样本与时钟。** FFmpeg 解出 48 和 96 kHz 立体声、48 kHz 5.1.2，逐 AU 的 float32 摘要均与编码前的斜坡信号一致。预取样本含两组三帧序列，第二组反向排列三段波形。每组的第二个 AU 分别提前携带下一帧的 4 或 1,536 字节，末 AU 只有续片。双通道和八通道载波均观察到以下结果。

- FFprobe 9.1 从裸流读出全部物理 AU 的正确边界。两组末 AU 均缺 PTS 和时长。FFmpeg `framehash` 给出每 AU 1,024 个样本，第二组的起点依次为 2,048、3,072、4,096，较载波各早 1,024 个样本。两种载波合计 4 个压缩包缺时钟、6 个 PCM 起点偏早。
- 将相同 AU 按每包 960 刻度写入 90 kHz 分片 MP4，FFprobe 读取的包摘要、PTS 和时长均与载波吻合。FFmpeg 解出的 12 个 AU 的 PCM 摘要与起止时间也吻合。
- 从第二组 Pa 之前 7 个字节重新启动软件接收器，按新起点计时。两次均重新找到前导，FFmpeg 从恢复的裸流解出共 6 个 AU、6,144 个 PCM 帧，时间与样本一致。

OOA 另用[自写波形](../tests/fixtures/dts_xll_standalone.hpp)核对全部 111,616 个 XLL 声道样本，包括起播等待、切换流 ID 的静音与淡入、并行矩阵。这三类输入的 17 个 AU 另有 [Karbon 逐帧对照](formats/dts-transport-reference.md#独立-exss-的-karbon-解码对照)，完整流的外部解码验证仍待补齐。

**LBR 的续帧与延长帧。** 常规时长覆盖八种采样率的立体声和逐帧改变增益的 48 kHz 5.1。FFmpeg 直接解码逐帧带同步字的一组，54 个 AU 的 PCM 起止时间均吻合。另一组交替使用仅带同步字和省略同步字的续帧。OOA 对两组的输出逐字节一致。与 FFmpeg 逐 AU、逐声道比较，132 组信噪比为 30.07 至 57.55 dB。

在 48 kHz 立体声裸流上，FFmpeg 9.1 直接读取省略同步字的续帧时报告 `Invalid LBR sync word`，读取逐帧带同步字的 6,144 样本延长帧时报告 `LBR decoder not initialized`。这两类输入仍需其他解码器直接对照。

36 个延长 AU 均为 128 ms，分别在 12、24、48 kHz 下输出 1,536、3,072、6,144 个样本。测试另编同频率音调的常规帧，交给 FFmpeg 按 8、16、32 kHz 解码。每帧从样本 0 开始取两侧时间相同的点，即 OOA 每 3 个样本与参考每 2 个样本比较一次。90 组主声道信噪比为 22.82 至 39.12 dB。5.1 的 LFE 单独检查每帧六个周期的已知音调。

[Media3 续帧测试](formats/dts-transport-reference.md#独立-exss-lbr-续帧时钟)另用 60 个 AU 核对分帧、逐包授时及跳转。已初始化的读取器可正确沿用前一帧时长。新实例从同一组续帧开始时缺少格式信息。该对照验证 ExSS 的组帧与计时，独立 PCM 参考仍限于上文所列输入。

**文件跳转。** 可选 `--cli` 让 OOA 原生读取器消费接收进程还原的 AU，逐包核对字节位置、长度、采样率和样本区间。由实测 Pa 时间选取末尾、逆序跨 AU、开头和重复读取区间。254 次读取共 9,564 个 PCM 帧，与顺序渲染的对应字节一致。此项验证文件读取器，设备锁定及实际输出时延另测。

复现需 Rust 1.89 或更高版本、FFmpeg 和 FFprobe 9.1，以及上文的两个构建目标。下列命令在临时目录准备两个项目的源文件（GPL-3.0-or-later）及 `log` 0.4.34（MIT 或 Apache-2.0）。脚本离线核对四份输入的 SHA-256 并在独立目录编译接收程序。核对 OOA 原生解码、信噪比和文件跳转时，在最后一条命令加上 `--cli build/ooa`，使用启用了原生 XLL、Express 和扬声器区间渲染的构建。

```sh
rx=$(mktemp -d)
base=https://raw.githubusercontent.com
rev=55af2c57d6092f72478c4a8f36350bb71703185e
for file in parser.rs burst.rs
do
  curl -fsSL "$base/mgth/Omniphony/$rev/omniphony-renderer/spdif/src/$file" -o "$rx/$file"
done
curl -fsSL "$base/harletty/harletty-bridge/v0.9.0/bridge-family-dts/src/dts_spdif.rs" -o "$rx/dts_spdif.rs"
curl -fsSL https://static.crates.io/crates/log/log-0.4.34.crate -o "$rx/log.crate"
python3 -B tests/transport_receiver.py build/ooa_streams build/ooa_dts_host_fixture --refs "$rx"
```

#### DTS-UHD 的 IEC 软件接收

[接收测试](../tests/transport_uhd_receiver.py)对同一批自写裸 AU 分别使用默认 `raw` 和显式 `--uhd-payload fefe`。两组各含 44 种配置，封装端每次从队列读取最多 257 个载波帧。Python 参考程序直接从原始 AU、时长和指定参数生成两种预期载波，分别与 CLI 输出逐字节比较。每种映射均有 22,413,312 个字节吻合，范围包括前导、控制字节、分片、可选块头和全部填充。

[Rust 接收进程](../tests/transport_uhd_receiver.rs)只获得实际载波字节、通道数和采样率，将相同输入交给 bitstream-decoders 0.2.2 的两个模块。首块只含 Pa，随后每块最多 509 个 16 位字。

- [通用 IEC 解析器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/iec.rs#L94-L113)按 Pa、Pb 和 Pd 定位载荷并取出完整的 16 位字。Python 测试程序读出 Pc 与 MBControl，按突发数、序号和实际长度重组 AU。FEFE 模式同时核对块长。两种映射各重组 546 个 AU，逐一核对 Pa 的位置、延迟因子、原始 AU 字节和起止时间。
- [DTS 专用解包器](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/dts/iec61937.rs#L66-L85)把 Pc 的位 8–12 一起作为周期码。profile 1 的码值因而超出 0–5，容量按零计算，两种映射各有 2,124 个突发[计入 `oversize`](https://github.com/allolive/bitstream-decoders/blob/3c562ba23def223131a43e10cbcb7c4a4f504b22/src/dts/iec61937.rs#L204-L212)。

[C 测试程序](../tests/transport_uhd_receiver.c)每次将 CLI 生成的一个完整周期原样送入 [Amlogic X88 Pro HAL 的扫描函数](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L397-L416)，沿用它的[奇数字节及字序处理](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L1418-L1438)。扫描器按 Pc 位 11–12 识别两种映射的全部突发。下表中的“非零尾”仅统计 Pd 为奇数且最后一个有效字节非零的突发。

| 映射 | 内容 Profile | 配置 | 通用 IEC 提取的突发 | Pd 奇数 / 非零尾 | 测试程序重组的 AU | X88 还原的分片 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `raw` | 2 | 32 | 1,920 | 1,008 / 704 | 512 | 0 |
| `raw` | 3 | 12 | 204 | 84 / 79 | 34 | 0 |
| `fefe` | 2 | 32 | 1,920 | 912 / 656 | 512 | 1,920 |
| `fefe` | 3 | 12 | 204 | 120 / 116 | 34 | 204 |

X88 还原的 2,124 个分片均与对应的原始字节相同，其中 128 个单突发序列各自携带完整 AU。该分支按[块标识与块长度](#块头与周期容量)提取单个音频块。表中由测试程序解析 MBControl 并跨突发重组，独立分帧见下文的 [Media3](#连续-fefe-输入与时钟) 和 [MediaInfoLib](#profile-3-逐片分帧)。作为对照，Rust 专用解包器与 X88 均直接还原了 18 组 Type IV profile 0 输入中的 25 个独立 XLL 和 60 个 LBR AU。

[X88 输入缓冲](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L1159-L1160)按[单块上限 32,768 字节](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L44)分配。表外另有一个 51,184 字节的 Profile 3 AU，以双通道、单突发 FEFE 封装。65,536 字节载波与参考程序一致，通用解析器和测试程序还原了整个 AU。Rust 专用解包器计入一次 `oversize`，测试程序跳过该块的 X88 扫描，在 `dtsy-fefe-large` 中单列 `amlogic_skipped_chunks=1`。

[C 宿主测试](../tests/transport_host_tests.c)另行检查 FEFE 的最小和最大周期。每段恰好容纳 2,020 或 65,508 个压缩字节时封装成功，AU 增加一个字节后被拒绝，相同输入仍可使用 `raw`。这些容量测试只验证封装器。

##### 连续 FEFE 输入与时钟

连续输入测试将首个 16 位字单独送给 X88 扫描器，随后每次最多送入 512 字节，保留扫描状态。扫描器自行寻找前导。[C 适配器](../tests/transport_uhd_receiver.c)用 64 KiB 滑动缓冲区代替 Android 环形缓冲区，从读指针、块长和载波字对齐还原音频块的字节位置。44 组 FEFE 载波的 2,124 个分片与原始字节和位置逐一吻合。测试程序从音频块起点回溯 20 字节得到 Pa，按每 AU 的突发数汇总分片，以相邻序列首个 Pa 或文件末尾划分时间。546 个 AU 的摘要、PTS 和时长与 FFprobe 9.1 读取的普通及分片 MP4 包一致。

**首块大小影响 X88 的提取结果。** 对照组把首块改为一个完整载波帧，后续仍按 512 字节交付。每个周期的字节数都是 512 的整数倍，每个突发都在同一相对位置被切开。双通道首块为 4 字节，1,008 个分片全部吻合。八通道首块为 16 字节，1,116 次读取都从 Pa 后 6 字节的 Pd 位置开始，读取长度为 Pd。该版本的[扫描器](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L397-L454)在可读字节数大于 8 时识别前导，大于 20 时才处理 FEFE 块头。脚本按起点和实际返回字节确认这一差异，单列为 `amlogic_frame_split_pd_reads`。下文的分帧和时钟测试使用首块 2 字节的输入。

**跨块前导。** [离线适配器](../tests/transport_uhd_receiver.c)另测一种交付方式。对齐到 16 位字的载波中，若从 Pa、Pb 标记到当前块末尾只有 10 至 20 字节，适配器先交付其中的前 8 字节，其余 2 至 12 字节留到下次一起送入 X88。暂存只看标记和剩余字节数，载荷长度由原扫描器读取。仍以一个完整载波帧起步，44 组输入中的 2,124 个分片均与原始位置和内容吻合，计入 `amlogic_deferred_chunks`。

文件结束时，适配器只向已识别块头、正在等候载荷的扫描器补交暂存字节。满载的 4,096 字节周期在音频末尾前 12 字节处含有与 Pa、Pb 相同的四个字节。首读 2、4、256、512 字节时均取回完整的 4,068 字节音频块。另一组输入仅含 20 字节前导和块头，四种首读均返回零个分片。

Profile 2 的 32 组还将 X88 取出的 1,920 个分片逐个交给 [Media3 DtsReader 1.11.1](https://github.com/androidx/media/blob/1.11.1/libraries/extractor/src/main/java/androidx/media3/extractor/ts/DtsReader.java#L161-L261)。[Java 适配器](../tools/dts_transport/Media3Receiver.java)只传分片和下表指定的时间戳。DtsReader 在每个 AU 的末片返回 `sampleMetadata`。两轮各 512 个 AU 的长度、SHA-256 和同步标记均与 FFprobe 一致，含 384 个跨突发 AU。PTS 由各自的有理数起点向下取整至微秒后比较。

| 传给 `packetStarted` 的时间 | DtsReader 报告的 PTS |
| --- | --- |
| 仅首个分片传入 0 | 256 个同步帧到下一预测帧的间隔均为 21,333 µs，与 MP4 包时长取整值一致。512 个起点中有 448 个与 MP4 不同。前四个起点为 0、21,333、21,333、42,666 µs，MP4 为 0、21,333、42,666、64,000 µs。 |
| 每当 MBControl 的序号为 0，传入该分片的 Pa 字节位置除以载波字节率 | 512 个全部吻合。MBControl 由测试程序读取，时间来自载波。 |

[DtsUtil](https://github.com/androidx/media/blob/1.11.1/libraries/extractor/src/main/java/androidx/media3/extractor/DtsUtil.java#L756-L828)从同步帧读取时长，预测帧返回 `TIME_UNSET`。[DtsReader](https://github.com/androidx/media/blob/1.11.1/libraries/extractor/src/main/java/androidx/media3/extractor/ts/DtsReader.java#L415-L426)将该值对应的时长设为零，下一帧沿用预测帧的起点。

24 组多突发输入另测一次中断。以 0 为首个 AU，测试在 AU 6 末片的音频块内只送入前两个字节，X88 保留未完成的分片。调用 DtsReader 的 `seek()` 并丢弃尚未提交的音频后，新的 X88 扫描从 AU 9 末片前 30 字节开始。DtsReader 收到这段预测帧尾部后自行找到同步帧 AU 10。按首片 Pa 授时，恢复的 144 个 AU 的提交位置、内容、同步标记和 PTS 均吻合。

##### Profile 3 逐片分帧

[MediaInfoLib 26.12 适配器](../tests/transport_mediainfo.py)将 X88 取出的 Profile 3 通用混合分片逐个传给 `Open_Buffer_Continue`。解析器只接收压缩字节，自行识别同步字和帧边界。为满足[下一同步字前瞻](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1574-L1612)，输入末尾额外送入首个分片，计时与摘要覆盖原始载波。

- **常规帧。** 10 组四突发和八突发输入覆盖 44.1、88.2、176.4 和 192 kHz，含 51,184 字节的长帧。解析器从 108 个分片划出 18 个 AU。测试程序按 MediaTrace 的帧偏移和长度取出相应分片，并用起止边界的 Pa 位置或文件末尾计算时间。帧长、同步标记、压缩字节 SHA-256、起点和时长均与 FFprobe 的 MP4 包吻合。同步帧报告的采样率与源信号一致，按参考时钟换算的时长也与载波一致。
- **重新同步。** 将同一载波重复一次，从首轮最后一个 Pa 前 30 字节启动新的 X88 扫描器。每组的第一个分片都是上轮末帧的尾部。MediaInfoLib 跳过该片后恢复同步，10 次共 18 个 AU 的内容和相对第二轮起点的时间全部吻合。
- **跨帧预取。** 两组 192 kHz 输入各含 8 个物理 AU，MediaInfoLib 各报告 3 个帧块。[该版本](https://github.com/MediaArea/MediaInfoLib/blob/v26.12/Source/MediaInfo/Audio/File_DtsUhd.cpp#L1041-L1065)按逻辑音频块长度之和计算帧长。首帧的目录和元数据共 42 字节，加上 6,628 字节逻辑音频得到 6,670 字节。[ETSI TS 103 491 §6.4.16](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=67)规定平滑载荷从下一个 32 位边界开始，实际从偏移 44 起传输 12 字节，物理 AU 共 56 字节。按 6 个帧块各自的目录字段换算，物理长度均与对应的 MP4 包吻合。测试单列 `mediainfo_pbr_blocks` 与 `mediainfo_pbr_packets`，这些帧块排除在独立分帧成功数之外。

##### 预取流连续分帧与冷启动

[预取接收测试](../tests/transport_pbr_receiver.py)使用两个独立的 X88 扫描器实例。第一个从 FEFE 载波中提取音频块。第二个逐块接收压缩字节，走[裸流分支](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L568-L626)，按相邻 FTOC 同步字的距离划分物理 AU。第二个实例只看到各块的压缩字节，末尾额外送入开头两个分片供前瞻。测试程序将返回的字节偏移映射到首片 Pa，以相邻 Pa 或载波末尾计算时间。32 个 AU 的长度、同步标记、SHA-256、PTS 和时长均与 FFprobe 9.1 读取的 96 kHz 时基 MP4 包一致。

| [测试信号](../tests/fixtures/dts_uhd_pbr.hpp) | 载波通道 / 每 AU 突发数 | 连续输入分片 / AU | 同步帧起步次数 / 恢复 AU | 预测帧起步次数 / 恢复 AU | 5.1 PCM 帧（含重启） |
| --- | --- | ---: | ---: | ---: | ---: |
| 48 kHz，普通 MP4 | 2 / 2、4 | 48 / 16 | 6 / 24 | 8 / 24 | 32,768 |
| 192 kHz，分片 MP4 | 8 / 4、8 | 96 / 16 | 6 / 24 | 8 / 24 | 131,072 |

**从载波中途切入。** 四组输入都在首个突发内按载波帧步进，遍历 512 字节的全部切入位置。双通道每组 128 个位置，八通道每组 32 个位置。每次从切入点先读 2 字节，随后每次最多读 512 字节。直接送入 X88 时，双通道的切入偏移 8、12、16 和八通道的偏移 16 共造成 232 次从 Pd 错读。暂存跨块前导后，320 次扫描从第二个突发起取出的 8,896 个分片，位置与内容均与从头扫描的对应区间一致。

另将第二个分片开头四字节换成与 Pa、Pb 相同的载波字，从该周期起点先读 32 字节。适配器保留真实块头及分片前八字节，X88 取回的分片仍与替换后的内容一致。这组对照只检查传输字节。

**从残片开始接收。** 每组分别从 AU 1、3、5 末片的 Pa 前 30 字节重启。将末片直接交给裸流分支，48 个 AU 的长度都正确，内容却全部错位。该分支用[本次调用的首个同步位置](https://github.com/BrianCliton/hardware_amlogic_x88pro/blob/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder/aml_dtsx_dec_api.c#L572-L622)跳过残片。两个同步字分次到达时，读指针仍从残片起点取数。测试宿主按 MBControl 的 BurstIndex 丢弃序号非零的开头分片，再启动裸流扫描。这三处的下一组都从同步 AU 开始，恢复的 48 个 AU 均与 MP4 的内容和绝对时间吻合。

**首个完整序列是预测帧。** 在 AU 0、2、4、6 的首片 Pa 后 16 字节切入，暂存跨块前导。宿主从第一个 BurstIndex 为零的分片开始向 X88 裸流扫描器送数。按 [TS 103 491 §6.4.4.1–2](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf#page=53)，宿主从扫描器返回的第一个同步 AU（`0x40411BF2`）启动解码。16 次扫描各跳过一个完整预测帧，其中 12 次恢复了 48 个 AU，另 4 次在同步前到达文件末尾，宿主保持无输出。预测帧与恢复帧均按原始 Pa 核对绝对时间和压缩字节摘要。

**解码时钟。** [OOA 原生解码与渲染](formats/dts-uhd-objects.md#峰值码率缓冲)从 AU 0、2、4、6 冷启动时，首个可播 AU 依次为 3、4、5、6。连续输入和同步帧起步共核对 102,400 帧 5.1 PCM，预测帧起步另核对 61,440 帧。合计 163,840 帧中有 46,080 帧等待静音。每次核对采样率、起始样本和等待状态，六路样本均与自写波形及前后方位的预期值相差不超过 `1e-6`。

X88 裸流扫描依赖下一个同步字。上述结果限于同步字可唯一定位的测试信号。

**按字段确定帧长。** [另一组接收测试](../tests/transport_pbr_receiver.py)在首包将要丢弃的 XLL 残片中放入同步字和预测帧标记。测试读取器按 [TS 103 491 表 6-11、6-12、6-20、6-26](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf)读取 FTOC，把目录和元数据的合计长度对齐到四字节，再加本帧传输的平滑载荷字节数。分帧只使用去掉传输头的连续压缩数据。测试另行核对 MBControl、FEFE 头和各组起点，按 Pa 位置换算时钟，与 FFprobe 的 MP4 样本时间、长度和 SHA-256 比较。

raw 和 FEFE 各四组，共 288 个分片、64 个物理 AU。32 次同步帧起步合计核对 204,800 帧 5.1 PCM，其中 61,440 帧为等待静音。这里的字段解析器由项目独立编写，覆盖上述单呈现 XLL 测试流。另用 [MediaInfoLib 26.12 的同步步骤](formats/dts-transport-reference.md#预取流的物理边界)按相邻 FTOC 的 CRC 定位，八组边界与时钟均吻合。该库完整解析仍报告 24 个块。第三方原生 MBControl 解析和多突发封装、厂商解码、设备直通与硬件时序仍待验证。

##### 复现软件接收

复现需要 Rust 1.89 或更高版本和 C11 编译器。脚本校验 bitstream-decoders 的两个源文件（LGPL-3.0-or-later）与 Amlogic 的一个源文件（Apache-2.0）的 SHA-256，在临时目录独立编译。SDK 的依赖保持原样。

```sh
rx=$(mktemp -d)
base=https://raw.githubusercontent.com/allolive/bitstream-decoders/3c562ba23def223131a43e10cbcb7c4a4f504b22/src
curl -fsSL "$base/iec.rs" -o "$rx/iec.rs"
curl -fsSL "$base/dts/iec61937.rs" -o "$rx/iec61937.rs"
base=https://raw.githubusercontent.com/BrianCliton/hardware_amlogic_x88pro/b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c/audio/decoder
curl -fsSL "$base/aml_dtsx_dec_api.c" -o "$rx/aml_dtsx_dec_api.c"
python3 -B tests/transport_uhd_receiver.py build/ooa_streams build/ooa_dts_host_fixture --refs "$rx"
```

预取流测试只需上述 `aml_dtsx_dec_api.c`、C11 编译器、FFprobe 和支持 DTS-UHD XLL 场景渲染的 `ooa`。

```sh
python3 -B tests/transport_pbr_receiver.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$rx" --ffprobe ffprobe --cli build/ooa
```

按 FTOC 和 PBR 字段分帧时直接使用 FFprobe 与本地构建工具。

```sh
for mode in raw fefe; do
  python3 -B tests/transport_pbr_receiver.py build/ooa_streams build/ooa_dts_host_fixture \
    --ftoc "$mode" --ffprobe ffprobe --cli build/ooa
done
```

为 `transport_uhd_receiver.py` 增加 `--ffprobe ffprobe` 可逐包核对连续输入的时间和摘要。Profile 3 分帧与重新同步测试另需启用 MediaTrace 的 [MediaInfoLib 26.12](https://github.com/MediaArea/MediaInfoLib/tree/v26.12)。`--mediainfo-lib` 接收动态库路径，例如使用 macOS 上的 Homebrew 安装时可执行以下命令。

```sh
python3 -B tests/transport_uhd_receiver.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$rx" --ffprobe ffprobe --mediainfo-lib "$(brew --prefix libmediainfo)/lib/libmediainfo.dylib"
```

运行 Media3 分帧与跳转测试时，按下节命令准备 `$refs/media3` 的三个 JAR，再执行以下命令。Java 程序使用无窗口桌面 JVM，Android SDK 仅提供类定义。

```sh
mkdir -p "$rx/media3"
cp "$refs"/media3/*.jar "$rx/media3/"
python3 -B tests/transport_uhd_receiver.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$rx" --ffprobe ffprobe --android-jar "$ANDROID_HOME/platforms/android-36/android.jar"
```

#### 复现

使用上文的构建目标、FFprobe 9.1、C++20 编译器、JDK 17 或更高版本和 Android SDK Platform 36。下面的命令在临时目录准备 Kodi 21.3 源文件（GPL-2.0-or-later）、AndroidX Media3 1.11.1 和 Guava 33.3.1-jre（Apache-2.0）。脚本离线校验各文件 SHA-256，编译并单独运行参考程序。Kodi 的声道映射和日志入口在测试中用桩函数隔离。参考依赖仅供测试。

```sh
refs=$(mktemp -d)
mkdir "$refs/kodi" "$refs/media3"
base=https://raw.githubusercontent.com/xbmc/xbmc/a3a448d26b8d560a65655dab2cd122994dc4e146/xbmc/cores/AudioEngine/Utils
for f in AEBitstreamPacker.cpp AEBitstreamPacker.h AEPackIEC61937.cpp AEPackIEC61937.h AEStreamInfo.h
do
  curl -fsSL "$base/$f" -o "$refs/kodi/$f"
done
base=https://dl.google.com/dl/android/maven2/androidx/media3
for f in media3-common media3-extractor
do
  curl -fsSL "$base/$f/1.11.1/$f-1.11.1.aar" -o "$refs/$f.aar"
  unzip -p "$refs/$f.aar" classes.jar > "$refs/media3/$f.jar"
done
jar=guava-33.3.1-jre.jar
curl -fsSL "https://repo.maven.apache.org/maven2/com/google/guava/guava/33.3.1-jre/$jar" -o "$refs/media3/$jar"
python3 -B tools/verify_dts_transport.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$refs" --android-jar "$ANDROID_HOME/platforms/android-36/android.jar"
```

默认运行会比对脚本中保存的 10 份 LBR 完整载波 SHA-256，计入 `pinned_lbr_bytes`。如需现场生成 XLL 和 LBR 参考载波，可单独编译提案版本（LGPL-2.1-or-later）。以下命令使用该提交的原始归档，只启用 MOV 解复用、SPDIF 复用及本地文件和管道协议。

```sh
(
  set -e
  cd "$refs"
  rev=75679cb578d5d3cf8cd282592cbb0af5cf2707b0
  curl -fsSL "https://code.ffmpeg.org/piotrasd/FFmpeg/archive/$rev.tar.gz" -o ff.tar.gz
  echo '69a0b1d3942fbb8bc2977d5223f89e83bda3307454ab9cec2ca77791a9c7b724  ff.tar.gz' | shasum -a 256 -c -
  tar -xzf ff.tar.gz
  mkdir ref-build
  cd ref-build
  ../ffmpeg/configure --disable-everything --disable-autodetect --disable-doc --disable-debug \
    --disable-ffplay --disable-ffprobe --disable-network --enable-protocol=file,pipe \
    --enable-demuxer=mov,dtshd,dts --enable-parser=dca --enable-decoder=dca \
    --enable-muxer=spdif --extra-version=exss-75679cb5
  make -j2 ffmpeg
)
```

用 [FFmpeg 9.1 正式版](https://ffmpeg.org/releases/)（LGPL-2.1-or-later）构建 DTS-UHD 测试适配器。适配器直接编入上游的 `spdifenc.c` 以调用内部函数。

```sh
(
  set -e
  adapter="$PWD/tools/dts_transport/ffmpeg_uhd.c"
  cd "$refs"
  curl -fsSL https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz -o ffmpeg-9.1.tar.xz
  echo '1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433  ffmpeg-9.1.tar.xz' | shasum -a 256 -c -
  tar -xf ffmpeg-9.1.tar.xz
  cd ffmpeg-9.1
  ./configure --disable-everything --disable-programs --disable-autodetect --disable-doc --disable-debug \
    --disable-avdevice --disable-avfilter --disable-swresample --disable-swscale --disable-network \
    --disable-optimizations --enable-protocol=file --enable-demuxer=mov --enable-muxer=spdif
  make -j1 libavformat/libavformat.a libavcodec/libavcodec.a libavutil/libavutil.a
  cc -std=c17 -DHAVE_AV_CONFIG_H -Wno-pointer-sign -I. "$adapter" libavformat/libavformat.a \
    libavcodec/libavcodec.a libavutil/libavutil.a -lm -lpthread -o "$refs/ffmpeg_uhd"
)
```

三个扩展选项可分别启用。`--exss-ffmpeg` 比对独立 ExSS 载波，计入 `ffmpeg_exss_bytes`。`--uhd-writer` 比对上述适配器生成的载波，计入 `ffmpeg_iec_writer_bytes`。`--mediainfo` 需要支持 XML 跟踪的 [MediaInfo CLI 26.12](https://mediaarea.net/en/MediaInfo/Download/Source)（BSD-2-Clause），计入 `mediainfo_aus`。从源码编译时为 MediaInfoLib 启用 `--enable-trace`。参考程序独立运行，SDK 保持原有依赖。

```sh
python3 -B tools/verify_dts_transport.py build/ooa_streams build/ooa_dts_host_fixture \
  --refs "$refs" --android-jar "$ANDROID_HOME/platforms/android-36/android.jar" \
  --exss-ffmpeg "$refs/ref-build/ffmpeg" --uhd-writer "$refs/ffmpeg_uhd" --mediainfo mediainfo
```
