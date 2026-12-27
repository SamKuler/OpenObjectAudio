# AC-3 / E-AC-3 / JOC 载体边界

本模块提供 libooa 的首个格式专用载体实现。C++ 接口处于内部草案阶段；通用场景模型、时间线与宿主 ABI 单独定义。

## 标准依据

- [ETSI TS 102 366 V1.4.1（2017）](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf)：E.1.2 定义同步帧语法，E.1.3.1 定义字段语义，F.1/F.2 定义 ISO BMFF 中的字节序与 sample 组合。
- [ETSI TS 102 366 V1.2.1（2008）](https://www.etsi.org/deliver/etsi_TS/102300_102399/102366/01.02.01_60/ts_102366v010201p.pdf)：E.1.3.1.4、E.1.3.1.5 定义历史低采样率语法。
- [ATSC A/52:2018 附录 E，表 E2.2、E2.3](https://www.atsc.org/wp-content/uploads/2021/04/A52-2018.pdf#page=161) 也定义了 `fscod2` 及每帧六块的约束。
- [Dolby：Dolby Digital Plus in Transport Streams](https://dolby.my.site.com/professionalsupport/s/article/An-overview-of-Dolby-Digital-Plus-in-Transport-Streams)：说明同步字与 AC-3 / E-AC-3 的 `bsid` 区分。
- [FFmpeg 8.0 的官方解析器文档](https://www.ffmpeg.org/doxygen/8.0/ac3__parser_8c_source.html)：用作历史采样率字段的兼容性核对；实现来自上述公开规范。

## 已实现范围

| 层次 | 当前行为 |
| --- | --- |
| 位读取 | MSB-first，单次读取 0～64 bit，支持跳过与字节对齐；失败保留游标和输出值 |
| 固定帧头 | E-AC-3 读取 6 字节前缀；AC-3 读取到 `acmod` 及条件字段后的 `lfeon`，大端需 7 字节、换字序需 8 字节 |
| 帧长度 | E-AC-3 使用 `frmsiz`；AC-3 使用采样率和 `frmsizecod`，保留 44.1 kHz 的奇偶字长 |
| 类型 | E-AC-3 独立、依赖、转换类型，以及具有独立身份的 AC-3 core |
| 格式识别 | `bsid` 0～10 走 AC-3 语法，11～16 走 E-AC-3 语法；保留值返回格式支持错误 |
| 采样率 | 基准 48、44.1、32 kHz；AC-3 bsid 9/10 分别除以 2/4，E-AC-3 历史语法另定义 24、22.05、16 kHz |
| 块数量 | 全采样率支持 1、2、3、6 blocks；历史低采样率固定 6 blocks |
| 声道相关前缀 | 保留 `acmod` 与 `lfeon`；实际声道身份需要后续 BSI / channel map 解释 |
| 字节序 | 大端与逐 16 bit 字交换；帧视图保留输入字节序 |
| 连续分帧 | 从已知同步边界开始，严格按声明长度推进，返回借用的完整帧视图 |
| 完整 sample | 核验子流顺序、固定前缀配置和各子流累计六块的分组结构 |

2017 版将 `fscod = 3` 标为 reserved。库同时接受 2008 版明确规定的 `fscod2 = 0/1/2` 历史语法；`fscod2 = 3` 返回 `reserved_sample_rate`。采样率数值可以直接区分该历史分支。

`sample_count()` 表示当前同步帧每条编码声道的时间长度。每块对应 256 个样本。依赖子流与其独立子流共享时间区间，求和时应依据子流组织关系。

## 同步帧与访问单元

`Eac3SyncframeReader` 读取单个同步帧。`inspect_eac3_access_unit` 接受调用方界定的一个完整 ISO BMFF E-AC-3 sample；此层的访问单元按 ETSI Annex F.2 包含每条子流六块音频，时长为 1536 / sample_rate 秒。

检查器要求每个时间组从独立子流 0 开始，独立 ID 递增。AC-3 core 按 E.1.3.1.2 占独立 ID 0，其后的 E-AC-3 dependent 保留原生类型与声道替换映射。每个独立子流后面的依赖子流 ID 从 0 递增。检查器将类型 2 子流按单独的节目计数，其后接依赖子流时返回 `invalid_substream_order`。同一时间组的所有子流须有相同采样率和块数。时间组之间保留子流数量、顺序、类型、`bsid`、`acmod`、`lfeon` 与采样率。不同时间组允许采用不同块数和帧长，例如 1 + 2 + 3 块构成一个完整 sample。

检查器使用有界栈存储，覆盖最多 8 条独立子流、每条最多 8 条依赖子流。该格式的分组规则集中在 `eac3_access_unit` 模块，供上层将时间和流身份转换为通用表示。

## 独立节目解码

[OOA 适配器](../../src/backends/eac3_decoder.cpp)从每个已验证时间组选择原生独立节目 ID 0…7 之一，连同其至多八个依赖子流（ID 0…7）解码。独立 ID 0 的字节起点标记时间组，所选独立子流起点标记音频来源，所选最后一个同步帧的起点标记 EMDF 元数据来源。逐字交换的输入先恢复标准字节序。

[同步帧头解析器](../../src/backends/eac3_header.cpp)按原始同步帧读取 BSI、子流 ID、声道映射和 Type A 标记。AC-3 分两区校验 CRC，E-AC-3 校验同步字之后的整个帧。[音频语法解析器](../../src/backends/eac3_regions.cpp)按块读取控制字段，结合[比特分配](../../src/backends/eac3_allocation.cpp)确定尾数长度，记录 `skipfld` 与 `auxdata` 的位范围。任一已选 E-AC-3 子流声明 Type A 时，组内 `eac3_extension_type_a` 为真。JOC 重构和对象绑定各自检查实际载荷。

### 原生 PCM 后端

Full 和 Read 启用 [OOA 原生解码器](../../src/backends/native_eac3.cpp)。直接配置 CMake 时使用 `OOA_EAC3_NATIVE=ON`。解码器使用双精度 KISS FFT，在同一遍音频块解析中读取指数、位分配和尾数，保留原始子流的位坐标。[构建示例](../SDK_BUILD.md#原生-ac-3--e-ac-3)列出所需材料。

| 阶段 | 原生范围 |
| --- | --- |
| [频谱还原](../../src/backends/eac3_spectrum.cpp) | 分组与单独量化、普通耦合、立体声重矩阵和逐声道抖动。支持 AC-3 混合零 SNR 偏移及 E-AC-3 的 `snroffststr=0/1/2` |
| 增强耦合 | 按 TS 102 366 V1.4.1 §E.2.5 还原逐带幅度。支持 `ecplbegf=0…15` 的有效频带组合，最多 22 个独立幅度带。非零保留载荷返回不支持 |
| [AHT](../../src/backends/eac3_aht.cpp) | 六块逆变换、GAQ 和零比特。矢量码本依赖 `--with-eac3-aht` 生成的 956 个六维向量，缺表时在需要 VQ 的帧报告不支持 |
| [SPX](../../src/backends/eac3_spx.cpp) | 频谱复制、回绕、边界衰减、坐标更新和噪声混合 |
| [时域合成](../../src/backends/eac3_imdct.cpp) | 长短块 IMDCT、KBD 窗、按编码源保存重叠历史。双单声道节目选择和声道增益随后应用 |
| [瞬态预噪处理](../../src/backends/eac3_transient.cpp) | 每个全频声道保留 764 个原 PCM 样本。跨帧执行已有声明，历史不足、需要回写已交付音频或修正区间相互干扰时返回不支持 |

[TS 102 366 §E.2.7](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=167)定义瞬态位置。未裁剪的原始 PCM 包含起始重叠块，OOA 采用 `256 + 4 × transprocloc` 作为修正结束点。256 样本时基与本机编码脉冲的解码位置、[外部瞬态测量](https://github.com/blast1see/oadec/blob/main/docs/eac3.md#transient-pre-noise-processing)吻合。脉冲实验只验证时基。流结束时仅交付已收到的音频，定位时需考虑[跨帧历史](../HOST_API.md#状态推进)。

### 节目选择与增益

未选节目参与帧边界、顺序与组内一致性检查，其音频语法、CRC 和元数据保持跳过。后端仅维护所选节目的解码历史与配置；所选节目缺席返回 `presentation_not_found`，dependent 之间争用同一位置返回 `conflicting_dependent_channels`，多 dependent 的双单声道及超过 16 个最终位置各有拓扑诊断。节目选择及 PTS/DTS 映射见[宿主接口](../HOST_API.md#状态推进)。

每个编码源分别保留 dialnorm、噪声和窗重叠历史。多个依赖子流共用最后一个依赖子流的逐块 `dynrng` 和重压缩词 `compr`，较早的依赖子流需省略这两项。默认增益为 1。启用动态范围或响度调整后，OOA 按 KBD 窗将输出样本对分解为前一块的尾部和当前块的头部，分别施加增益并重新合成。最多九个同步帧的时间组可达 36,864 字节。一般元素流、CMAF 对象 profile 和 JOC 输入布局各自检查。

### 解码边界

E-AC-3 基础 PCM 支持 32、44.1 和 48 kHz，以及 `fscod2` 指示的 16、22.05 和 24 kHz。保留值 `snroffststr=3` 按损坏输入处理。

半采样率的每个同步帧含 1536 个样本，信息元数据省略 `sourcefscod`。OOA 的[位分配](../../src/backends/eac3_regions.cpp)按 `fscod2` 的 0、1、2 分别读取 48、44.1、32 kHz 的听阈列，保留原临界带索引和快慢衰减值。这条规则依据[独立编码器互通结果](#半采样率互通)选取。历史 AC-3 的 `bsid` 9、10 另有移位规则。

JOC 配置 0、1、2 按源时钟执行未移相重构。半采样率的独立 JOC 编码对照限配置 0。配置 3、4 的[相位模型](../algorithms/joc-phase.md)覆盖 16、22.05、24、32、44.1 和 48 kHz。首个稳定候选和 Core CMAF 范围仍为 48 kHz。

按 TS 102 366 §E.1.3.1.1–2，`converted_from_ac3`（Type 2）是曾以 AC-3 编码的独立 E-AC-3 节目，可选 ID 0…7，禁止附带依赖子流。音频块按 E-AC-3 语法直接解码为 PCM，`convexpstr` 与 `convsnroffst` 只在 Type 0 中读取。IEC 61937 封装另行检查首帧同步，CMAF 的 §J.1.5.2.1 排除 Type 2。

§E.1.2.2–4 和 §E.1.3.1.65 规定六块同步帧隐含 `blkid=1`，短帧显式标记原 AC-3 帧的起始块。`blkid=1` 时读取原帧的 `frmsizecod`，超出表 4.13 的 0…37 时返回损坏输入。当前 E-AC-3 同步帧的长度由 `frmsiz` 给出。

AC-3 的部分声道采用全零 SNR 偏移码时，OOA 按 §6.2.2.1 在整个块上判断零分配。只要该声道仍有非零位分配，解码器就恢复相应频带。FFmpeg 9.0.2 在这一条件下按声道清零。

默认启用 `cons_noisegen`。[噪声生成器](../../src/backends/native_eac3.cpp)从恢复标准字节序的原始同步帧播种，包含子流 ID 与 CRC。相同帧产生相同种子。改写子流 ID 并重算 CRC 会影响抖动噪声。

## 输入、所有权与错误

分帧接口接受 `std::span<const std::uint8_t>`，调用期间输入须有效。`BitReader`、`Eac3SyncframeReader` 和返回的帧视图借用输入，拥有者须保证其生命周期和内容稳定。分帧检查使用固定栈空间。音频解码与元数据复制在宿主工作线程执行。

`parse_eac3_syncframe_header` 只要求前缀可读。其成功结果可以用于提前获取帧长；完整载荷由 `Eac3SyncframeReader` 检查是否到齐。

| 结果 | 含义 |
| --- | --- |
| `end_of_input` | 帧读取器恰好到达输入末尾 |
| `truncated_header` | 输入不足对应语法及字节序所需的前缀 |
| `invalid_syncword` | 当前边界的同步字错误 |
| `unsupported_bitstream_id` | 固定位置上的 `bsid` 超出 0～16 |
| `reserved_stream_type` | 保留的类型 3 |
| `reserved_sample_rate` | 历史语法中的保留 `fscod2` 值 |
| `invalid_frame_size` | 声明长度容纳不了已解析前缀与尾部 CRC |
| `truncated_frame` | 完整前缀声明的帧长超过剩余输入 |
| `invalid_substream_order` | sample 子流起点、顺序或依赖关系错误 |
| `inconsistent_substream_configuration` | sample 各时间组的前缀配置或子流集合有差异 |
| `invalid_block_count` | 时间组块数有差异，或完整 sample 累计块数偏离六块 |

错误结果的 `byte_offset` 指向发生问题的帧起点；缺少后续子流或音频块时指向输入末尾。错误时 `header`、`frame`、`info` 供值初始化使用，业务读取以 `error == none` 为前提。

读取失败保留位置，调用方负责补齐数据或结束处理。宿主可以在已验证的同步边界构造新读取器完成 reset/seek。容器解复用、增量字节缓存和丢失同步后的恢复由各自上层负责。

## 验证证据

`tests/access_unit_tests.cpp` 包含纯内存行为测试：跨字节位读取、64 bit 值、读取失败的状态保留、前缀字段组合、历史采样率、所有 `bsid` 值、两种字节序、帧长上下界、每个前缀和帧截断点、载荷内同步字、混合帧长、子流分组及最大子流组合。

2026-11-28 使用 FFmpeg 9.0.2 生成 9 组自写正弦信号：48 / 44.1 / 32 kHz，各含 mono / stereo / 5.1，合计 162 个真实编码同步帧。解析出的偏移、长度、采样率、块时长和声道模式与 ffprobe 对齐；ffprobe 解码帧均为 1536 个样本，FFmpeg 离线解码完成。逐 16 bit 字交换后的同一批 162 帧取得一致结果。44.1 kHz 语料包含相邻不同帧长。

ffprobe 的裸流时长使用 `1/90000` 时间基。验证使用整数时间基和 `nb_samples`，保留量化差异。

历史低采样率的分帧探针覆盖头字段和帧边界。音频验证见[半采样率互通](#半采样率互通)。

复现基础测试：

```sh
c++ -std=c++20 -Wall -Wextra -Wpedantic -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -g \
  -Iinclude src/bit_reader.cpp src/eac3_access_unit.cpp \
  tests/access_unit_tests.cpp -o /tmp/ooa-carrier-tests
/tmp/ooa-carrier-tests
```

生成一条自有双声道素材并比较实际帧边界：

```sh
ffmpeg -hide_banner -v error -y -f lavfi \
  -i 'aevalsrc=0.125*sin(2*PI*317*t)|0.125*sin(2*PI*426*t):s=44100:d=0.65:c=stereo' \
  -c:a eac3 -b:a 192k -f eac3 /tmp/ooa-synthetic.eac3
/tmp/ooa-carrier-tests --inspect /tmp/ooa-synthetic.eac3
ffprobe -v error -f eac3 -show_packets -show_streams \
  -show_entries packet=pos,size,duration:stream=sample_rate,time_base \
  -of json /tmp/ooa-synthetic.eac3
ffprobe -v error -show_frames -show_entries frame=nb_samples \
  -of json /tmp/ooa-synthetic.eac3
ffmpeg -hide_banner -v error -i /tmp/ooa-synthetic.eac3 -f null -
```

`--inspect` 的 TSV 列依次为字节偏移、帧字节数、采样率、样本数、`acmod`、`lfeon`。生成和解码命令全程离线无声。测试语料为自写信号，下载的标准、外部音频与生成文件均留在仓库外。

### 原生 PCM 验证

[外部参考测试](../../tests/eac3_reference.py)用独立的 FFmpeg 命令生成与解码 32、44.1、48 kHz 自写信号。以下命令在启用原生后端和测试的构建中运行。

```sh
python3 -B tests/eac3_reference.py ../ooa-native-build/core-release/ooa_eac3_pcm_dump --report ../pcm-check.json
```

macOS arm64 与 FFmpeg 9.1 对照共 53 组、265 个访问单元。33 组逐样本比较的最大绝对差为 1.20 × 10⁻⁷ 以内。另 20 组启用耦合区零比特抖动。原生后端按 §6.3.4 在去耦后独立产生噪声，参考解码器的耦合区噪声在多个声道间相关。因此保留时域差异记录，并额外检查电平、噪声互相关和多次参考解码下的稳定频点。此组 PCM 峰值差为 0.04256，319,208 个稳定频点的最大绝对差小于 2.08 × 10⁻⁷。

按 [TS 102 366 §6.2.2.4 和 §E.2.5.2](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=58)，`ecplbegf=0` 时独立声道编码系数 0–12，耦合声道从系数 13 起按传输的快慢泄漏值计算激励。低频补偿仅用于从临界带 0 开始的声道。立体声按 §E.2.3.2 读取零个重矩阵标志，后续块仍读取策略位。

普通立体声耦合按 §6.4.1 执行右声道逐带极性反转。增强耦合采用 [V1.4.1 §E.1.2.4](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=121) 的幅度语法。首个参与声道之后，各参与声道的附加字段若有传输，占 $9(N-1)$ 个保留位，$N$ 为耦合带数。[V1.2.1 §E.1.2.4](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.02.01_60/ts_102366v010201p.pdf#page=121) 在相应位置使用 $9N$ 位编码角度与去相关参数。两版的 §E.1.3.1.6 均定义 `bsid=16`，仅凭这一字段无法选定语法。当前解码范围限于 V1.4.1 的零保留位输入。

[增强耦合测试](../../tests/eac3_ecpl_tests.cpp)将 32 个幅度码、不同分组及复用行为同直接编码的未耦合谱线对照。74 对自写访问单元的 227,328 个 PCM 值逐个相等，含耦合起始系数按 13、37、13 切换的三个连续块。中间块的普通耦合对右声道第一个和第三个频带反相，返回增强耦合后各带按本块幅度还原。

[声床测试](../../tests/c_api_metadata_tests.cpp)在六块 5.0 下混中激励系数 13 和 24。两条谱线分别按表 E.2.10 对编码声道 $c$ 施加 $2^{-c}$ 与 $2^{c-4}$ 的增益，$c=0,\ldots,4$。对照流将耦合起点移至 25，逐声道写入相同的目标系数。两条码流经 JOC 配置 0 重构、OAMD 绑定和 5.1 渲染后，1,536 帧的 9,216 个有效输出样值逐个相等。五路主声道均有信号，LFE 静音。

用 KBD 窗、余弦求和和稠密 QMF 矩阵独立计算该声床的 PCM，最大绝对误差为 $1.86 \times 10^{-9}$，舍入到 float32 后逐样本相同。再从五路主声道中选出两至五路共享这两条谱线，其余声道独立编码。26 种固定组合和 1 种逐块更换参与声道的组合共 248,832 个输出样值，均与上述对照流一致。商业节目与厂商解码参考仍待核对。

[Type 2 波形测试](../../tests/eac3_dependent_tests.cpp)以两条谱线直接计算长短窗、逐块增益与重叠相加，逐样本核对六个单块同步帧。[节目选择测试](../../tests/eac3_decoder_tests.cpp)连续送入六块和 1 + 2 + 3 块两种分组，比较 ID 1 转换节目与同频谱的 Type 0 立体声，核对换字序、元数据归属及 CRC 错误位置。[C 接口测试](../../tests/c_api_metadata_tests.cpp)分别验证节目探测、基础 PCM、缺少对象载荷、非法原帧长度码及违规依赖子流。

另用[自写同步帧](../../tests/fixtures/ffmpeg/dependent_frame.hpp)与 FFmpeg 9.1 离线对照。32、44.1、48 kHz 各测单声道、立体声、5.1，分别按每帧 1、2、3 块及混合 1 + 2 + 3 块分组。单声道和立体声另测每帧六块。42 组各含三个访问单元，共 396 帧、539,136 个 float32 值，最大绝对差约 5.96 × 10⁻⁸。该证据覆盖合成的 Type 2 解码输入，商业转码器输出仍待实测。

### 半采样率互通

[合成同步帧](../../tests/eac3_region_tests.hpp)将前四个系数的指数设为 15，SNR 偏移设为 96。24、22.05、16 kHz 的位分配指针依次为 `1 1 1 2`、`0 0 1 2`、`0 0 1 1`。三组仅在系数 2 编入相同非零值。[解码测试](../../tests/eac3_regions_tests.cpp)核对每块的 skip 位范围、跨帧窗口重叠和两种字节序下的 PCM。

在 macOS arm64 上用 [ICL Forge b2621749](https://github.com/iainchesworthlabs/iclforge/tree/b262174995ca3c0236a47945003f197ab141f1ca/libs/ac3) 独立编码自写信号，参考端以直接 IMDCT 解码。三档半采样率各含单声道、立体声和 5.1，另测信息元数据和普通耦合。18 组关闭抖动的输入共 288 个访问单元、1,400,832 个 float32 值，最大绝对差小于 $2.99 \times 10^{-8}$。另测三组 AHT 与三组 SPX，最大绝对差分别小于 $3.02 \times 10^{-6}$ 和 0.046。三组携带额外增强耦合数据的输入仍返回不支持。

#### SPX 随机噪声对照

[TS 102 366 §E.2.6.4.2.4](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=166)规定噪声为零均值、单位方差，具体序列由实现选择。关闭零比特尾数抖动后，SPX 仍会把噪声混入扩展频带。OOA [按同步帧内容播种](../../src/backends/native_eac3.cpp)，ICL Forge 每帧从相同初值生成 [SpxNoise](https://github.com/iainchesworthlabs/iclforge/blob/b262174995ca3c0236a47945003f197ab141f1ca/libs/ac3/include/iclforge/ac3/core/eac3_tools.hpp#L196-L230)。

复算使用该版本 ICL Forge 的 `eac3::AccessUnitEncoder`，立体声 96 kbit/s、六块一帧，设 `spx=true`、`dither=false`，其余编码参数取默认值。参考端 `Eac3Decoder` 设 `fast_imdct=false`。每路连续输入 $N=16\times1536$ 个 float32 样本。令 $c=0,1$，$n=0,\ldots,N-1$，$t=2\pi n/F_s$。

$$
x_c[n]=0.17\sin((211+131c)t)+0.083\sin((317+117c+0.18F_s n/N)t)
+0.36\,\mathbf{1}_{(n+47c)\bmod1579=37}.
$$

| 采样率 | 两端原始 PCM 峰差 | 两端 SPX 随机项置零 | OOA 使用参考端的随机序列 |
| --- | ---: | ---: | ---: |
| 24 kHz | 0.02427 | $5.96\times10^{-8}$ | $5.96\times10^{-8}$ |
| 22.05 kHz | 0.03257 | $2.98\times10^{-8}$ | $2.98\times10^{-8}$ |
| 16 kHz | 0.04599 | $2.98\times10^{-8}$ | $2.98\times10^{-8}$ |

三列解码同一批压缩字节。后两列仅在测量构建中改变噪声输入，保留原信号混合权重、频带边界衰减及坐标增益。同步序列时，按块、声道、频带和系数顺序记录参考端的单位方差噪声 $u$，在 [OOA 混合处](../../src/backends/eac3_spx.cpp)用 $-2^{31}u/\sqrt{3}$ 四舍五入到有符号 32 位范围，替换该次随机数。结果将上述差异定位到噪声序列。两套原始解码器的扩展频带保留各自的波形。

#### 未移相对象对照

同一编码器的 JOC 配置 0 覆盖 5.1 固定床与两个移动对象加 LFE。三档半采样率共 96 个访问单元。完整单元、173 字节分块及跨采样率连续输入在 2.0、5.1、5.1.2 顶侧、5.1.4、7.1.4 下的重构和渲染 PCM 与各段独立解码逐值一致，逐段核对 PTS、排空和有效区间。

该编码器写入的 clip gain 码字为 (0,0)。要匹配其解码电平，C 宿主将 `clip_policy` 设为 `OOA_CLIP_ETSI_103420`，得到增益 1。默认解释给出 1/16，见[对象分支的 clip gain](#对象分支的-clip-gain)。按两端声明的 QMF 延迟 577 与 576 样本对齐并扣除首个访问单元后，显式 ETSI 模式下各重构行的最低相关系数为 0.99956。两端的逐样本波形有差异。独立编码器互通、商业解码器对照和硬件符合性分别验收。

### 连续采样率切换

[C 接口时钟测试](../../tests/c_api_metadata_tests.cpp)只在首个访问单元设置 $-3023/90000$ 秒的 PTS，随后在六档采样率间切换，JOC 序号连续。参考端用 70,560,000 Hz 公共时钟累加各段有效时长，再按该段采样率计算预滚与排空帧的时间。六次配置确认及所有输出块的 PTS 精确吻合，9,216 个有效样本连续交付。[多节目 ISF 对照](isf.md#多节目-joc-的跨采样率对照)另以两个同时携带对象音频的节目核对声道替换、元数据来源和完整渲染波形。

### JOC 拼接与容器裁剪

[TS 103 420 §6.3.3.3](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=58)规定序号从 1023 回绕到 1，0 标识起始或拼接。解码会话先排空旧段，再交付新配置。旧段的滤波响应可越过拼接点，配置 0–2 多出 575 个样本，配置 3、4 多出 1,215 个样本。后者的最后一个排空块含 896 个样本，`codec_valid` 为空。

[文件游标](../../src/io/playback.hpp)按非空 `codec_valid` 的结束位置回收已处理的容器区间。这样，预读到的新段即使只保留开头几毫秒，也能在新配置生效后完整交付。裸流保留各段的预滚和滤波尾部。MP4 多段编辑仍要求音频配置固定，详见[电影时间线](../FILE_IO.md#joc-电影时间线)。

[文件接口测试](../../tests/file_io.py)在 48 kHz 下按 0、3、3、0 切换下混配置，中间两段由序号重启分开。Matroska 四个 Block 分别保留 32、8、22、4 ms，5.1 和双耳各交付 3,168 帧。普通与分片 MP4 的单段编辑使用 90 kHz 媒体时钟，保留拼接前 16 帧和拼接后 192 帧。顺序读取和跳转后的 PCM 均按原始渲染结果的对应区间逐样本核对。

六档采样率各测配置 0–4 和 2.0、5.1、5.1.2 顶侧、5.1.4、7.1.4，共 150 组。每组使用自写谱线，所选节目 I1、D0、D1 连续编码六个访问单元，JOC 序号为 1022、1023、1、0、1、2。参考端保留基础声道的窗重叠，在序号 0 处单独重启 JOC。按[余弦求和与 QMF 矩阵](../../tests/joc_isf_reference.py)复算十条重构行，另对齐 LFE。动态对象逐帧吸附到指定扬声器。基础 PCM 与 LFE 逐值相同，重构行峰差小于 $6 \times 10^{-14}$，扬声器输出峰差小于 $1.25 \times 10^{-7}$。该对照采用 [OOA 相位模型](../algorithms/joc-phase.md)。

Matroska 在序号 0 所在的 Block 只保留前 192 帧。每组交付 7,872 帧，合计 8,974,080 个扬声器样值。1,050 次跳转和 150 次跨拼接点区间导出的 PCM 均与核心直接渲染后按上述范围裁剪的结果逐值一致。

### 原版 FFmpeg 与旧后端的 PCM 对照

以下为旧版 FFmpeg 适配器的历史测量，比较原版 FFmpeg 9.0.2 与带私有补丁的同版源码。原版适配器在解码副本中改写非零 ID、重封装依赖帧并补入隐含字段，使用副本确定抖动种子。当前原生解码器的误差见[原生 PCM 验证](#原生-pcm-验证)。

测试平台为 macOS arm64。每种编码各生成 54 条 0.4 秒正弦、扫频与调幅组合信号，覆盖 32、44.1 和 48 kHz。单声道、立体声、3.0 各用 96、192、384 kbit/s，四声道、5.0、5.1 各用 192、384、640 kbit/s。下表样本数为各声道累计的 float32 数量。

| 输入 | 样本数 | 新旧 PCM 差异 |
| --- | ---: | --- |
| AC-3 和 E-AC-3 的 ID 0 主节目 | 6,580,224 | 逐位相同 |
| 上述 E-AC-3 的同步帧另复制为 ID 1，重算 CRC 后选取 ID 1 | 3,290,112 | 最大绝对差 0.010555074，均方根差 0.00020385124 |
| 自写 5.1 主节目与两个依赖子流，目标电平 −31，普通与重压缩分别取 DRC 缩放 0、0.75、1、1.5 | 589,824 | 普通压缩最大绝对差 4.77×10⁻⁷，重压缩 9.54×10⁻⁷ |

结果仅适用于这些编码参数与信号。抖动种子变化和窗重叠区的浮点舍入分别影响对应分支。

## 增量分帧与对象载荷

增量分帧由 `Eac3StreamFramer` 提供。一帧就绪即返回其借用视图与准确消费量，调用方继续投递未消费后缀；缓冲容量来自 `frmsiz` 的 4096 字节上限。`finish` 区分完整结束和截断，`reset` 重新建立输入起点。载荷与 AU 分组继续由相应层处理。

`parse_emdf` 按 Annex H.2 从已定界的 bit 范围读取一个容器，返回 payload 配置、数据位范围和精确消费长度，支持非字节对齐的起点。未知 payload 保留，保护数据单独标记为 `unverified`。承载区域由 OOA 的音频语法解析器定位。历史全片检查覆盖 3,076 个实际区域及 12,304 个 payload。

JOC 参数解码器已处理传输矩阵的 Huffman 和频率差分；缺少 side info 的槽位返回空矩阵视图。真实样本的 3076 个 payload、2,768,400 个量化系数已与独立位流计算逐项比对。该样本覆盖全部行显式传输、五路输入、dense、fine 和单数据点；其余工具组合保留各自的合成验证范围。

对象分支的增益恢复见下节。QMF 域内核完成反量化、频带展开、时间插值和对象信号计算。可选 FFT 后端实现分析与合成，依据 §7 正文矩阵；正文合成相位与伪代码 14 的差异在实现中有明确说明。[OAMD v0 原生解析](oamd.md) 已实现节目结构、属性与更新时间；[原生绑定](joc-scene-binding.md)交付逻辑信号和事件；[原生房间渲染](../rendering-oamd.md)消费相应属性。多子流组合与编码工具的真实输入覆盖范围见[验证记录](../VALIDATION.md)。

`ec-3` 容器标签、扩展字段存在或字段非零仅提供载体信息。JOC 能力报告需要 payload 识别、重构结果与元数据绑定的独立证据。当前执行能力由所选信号及渲染 profile 共同决定。

## 对象分支的 clip gain

`JocDecoder` 保留原始三位 x、五位 y，以及 TS 103 420 印刷公式 `S=1+(y/32)·2^(x−4)`。`JocSignalOptions::clip_gain_interpretation` 决定输入恢复算法：默认 `encoded_downmix` 使用 `D=(1+y/32)·2^(x−4)`，`etsi_103420` 使用 S。两者在码字 (5,6) 分别为 2.375 和 1.375。D 的表示范围为 [0.0625,15.75]；S 为 [1,8.75]。

默认解释和过渡位置依据公开的逐对象及 LFE 测量；本机合成测试独立验证运算和时序，真实单位增益流用于检查兼容性。[外部逐对象测量](https://github.com/blast1see/oadec/blob/e3ab44b8fd6221b6a256916813201eb085175e1c/docs/audit/evidence/engine-round-2026-11/50-the-clip-gain-in-the-downmix.json)

恢复只作用于对象呈现输入，位于 QMF 分析前；LFE 使用相同幅度后进入对齐延迟。基础声道呈现保留编码本来的 level。连续帧的输入样本 n 使用 `old+(new−old)·min(n,256)/256`，首帧或不连续边界直接使用已知目标值。矩阵核使用单位 clip gain，EOF 排空已恢复的历史。两个解释均保留原始 OAMD object gain，后者由 renderer 独立执行。

配置 0/1/2 采用未移相路径。配置 3/4 在六档采样率下使用[对应源时钟的 OOA 相位模型](../algorithms/joc-phase.md)，每个切片报告实际延迟与尾长。采样率切换时清空滤波历史并重新选择系数。

[非静音环绕与增益过渡对照](../algorithms/joc-phase.md#非静音环绕与增益过渡)在 32、44.1 kHz 使用独立编码的 5.0 E-AC-3 基底和自构配置 0、3 参数。测试覆盖六个环绕频点与三次增益过渡，配置 3 的输出按声明延迟与外部解码 PCM 的 Hilbert 变换对齐。
