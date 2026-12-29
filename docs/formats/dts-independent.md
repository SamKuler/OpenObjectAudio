# DTS-HD 原生与 DCA 解码的独立母带对照

[验证工具](../../tools/verify_dts_pcm.py)将原生 `dts-xll-core` 和 `dts-fixed-heights` 的 PCM 直接与[制样程序](../../tests/fixtures/dts_reference.rs)保留的整数母带比较。码流由 [harlettizer 8315155](https://github.com/harletty/harlettizer/tree/831515549097b155e852a07a6b0d5645781f0484) 编码。该工程的 GPL-3.0-or-later 代码只链接离线制样程序。

## 覆盖范围

15 条码流共 232 个访问单元（AU），均为 48 kHz，每 AU 512 帧。两条 7.1.4 码流各验两种呈现，共 17 组。顺序解码、预卷和跳转分别统计，重复读取的样本计入对应操作。

| 操作 | 对照范围 | 逐位一致的 float32 声道样本 |
| --- | --- | ---: |
| 完整解码 | 17 组，兼容回退 0 AU | 1,327,104 |
| 预卷 | 每组预卷前一半 AU，交付后一半 | 663,552 |
| 裸流跳转 | 17 组各 4 个区间 | 538,704 |
| 分片 MP4 跳转 | 两条预取流的 3 种呈现各 4 个区间 | 87,696 |

- 5.1 和 7.1 各用 16、24 位母带。24 位固定 7.1.4 逐路激励后再同时激励。7.1 兼容床的参考按 Q15 系数 23170 将四路高度折叠至前左、前右、后左、后右。比较前按扬声器身份交换母带的后环绕和侧环绕两对声道。
- 另有 8 组固定高度信号，分段数从 2 到 256 逐次翻倍，交替开启和关闭最低有效位拆分。输入含单个最低有效位、极值、反相、脉冲及静音段。工具逐 AU 核对实际分段数和低位拆分标志，防止具有相同母带的编码变体相互替代。
- 7.1 与 7.1.4 另各编码一次，峰值上限分别为 5 和 7 Mb/s。组件内同步字给出的最大初始解码延迟分别为 4 和 6 AU，无同步字的续包分别为 5 和 6 个。流首已同步，后续预取维持母带的样本时钟。
- 文件工具以 512 帧间隔建立检查点，依次读结尾、中间、开头，再重复中间区间。分片 MP4 将两段编辑拼在一起，媒体时钟 90 kHz、影片时钟 48 kHz。中间区间跨过拼接点，期望值直接取自母带两段的相应位置。

[FFmpeg 9.0.2 的 MOV 解复用器](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavformat/mov.c#L1207-L1218)对大于 `0xff` 的 `ddts` 声道掩码发出警告。分片样例中 7.1 兼容床的掩码为 `0x084b`。原生解码按码流中的声道身份输出，测试另核对扬声器顺序、WAVE 声道数及采样率。此对照限于上述编码器和呈现。商业发行流、动态对象和设备输出须分别验证。

## 独立 XLL 的双节目高度

[制样程序](../../tests/fixtures/dts_reference.rs)调用同一版 harlettizer 的编码器和 ExSS 写入器，设置 `lossless.residual=false`，将两份带四路固定高度的独立 XLL 放入同一子流。节目 0 选择资产 1，节目 1 选择资产 0，描述符和载荷顺序按 AU 交替。资产 0 的 12 路同时激励，资产 1 只激励四路高度，逆折叠后其水平床应逐样本为零。两路的原始样本由制样程序在编码前保存。

资产 1 使用 2、4、8、16、32、64、128、256 段，共八条双节目码流，每条 8 AU。[逐样本对照](../../tests/dts_reference.py)用 `dts-fixed-heights --presentation N` 分别读取两个节目，核对逻辑 ID、12 路扬声器、帧数及 PCM。加 `--cli build/ooa` 另核对 7.1.4 WAV 输出。16 次选择的解码和渲染各有 786,432 个 float32 声道样本与母带逐位一致，计数包含不同分段下的重复母带。分段与节目编排由制样程序指定。该项验证[构造 17 的固定高度](dts.md#独立-xll-空间呈现)，动态对象的独立编码真值待补。

## Core 九档时钟与预测

[Core 独立对照](../../tests/dts_core_reference.py)的 `--all-clocks` 使用 FFmpeg 9.1 原版 DCA 编码器。输入为各路频率与相位不同的双音和间隔脉冲，连续 10 个 512 帧 AU。编码码率为采样率的 24 倍，单位 bit/s，每 AU 1,536 字节。取 8、11.025、12、16、22.05、24、32、44.1、48 kHz，分别编码单声道、立体声、四路侧环绕、5.0 和 5.1，逐一开关 `-dca_adpcm`。

| 测量 | 结果 |
| --- | --- |
| 90 条独立编码的 Core | 900 个 AU，原始 SUMF 和 SUMS 均为零 |
| 读取每个 AU 的 PMODE 和 PVQ | 开启组 45 条均命中，419 个 AU 共使用 14,251 次预测，913 个不同索引。关闭组无预测 |
| 逐声道 PCM | 1,566,720 个全频样值与 `-flags +bitexact` 输出相同。92,160 个 LFE 样值对 `-cpuflags 0` 浮点参考最大绝对差 1.125 Q23 |

另以预测开启的立体声和 5.1 直接生成 Matroska、MOV、MP4 及分片 MP4。72 份文件的完整渲染和 360 个乱序区间按同一口径通过。11.025 kHz 裸流先按 90 kHz 时钟取整再复制到 MP4 时，第七个 AU 的时长可能变为 511 帧。该文件与直接封装的 512 帧版本时序不同。

## Express 的 128 ms 多资产节目

[双子流对照](../../tests/dts_express_clock.py)组合 8、16、32 kHz 三档常规帧和 12、24、48 kHz 三档延长帧。延长帧分别取 1/3 和 2/3 带宽。每种组合先后用两档采样率作为输出时钟，共 36 条流。各层按 [TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)声明 32 kHz 时钟，每个 AU 占 4,096 刻度。每条流 8 个 AU，时间码在第 4 个 AU 跨过午夜。

按[跨子流逻辑编号](dts.md#跨子流节目)，ExSS 0 的资产 0 和 ExSS 1 的资产 9 使用输出采样率。ExSS 1 的资产 8 使用另一档采样率。每个 AU 对调上层两项资产的物理顺序。资产 8 两次接替主轨，中途停用两个 AU，再从无同步字的续帧加入。资产 9 的矩阵在左右直通和交叉之间过渡。

**独立参考。** 三路立体声在第 0、1 带写入正负残差脉冲，含帧首与帧尾位置。最后一个 AU 排出滤波尾音。由[短 MDCT 和长 IMDCT 直接求和](../../tests/dts_lbr_short_grid.py)得到每路连续波形。资产 8 在两个活动区间分别插零到公共时钟，用 NumPy 整段卷积、分相归一和抽取。矩阵按 C.7 在输出时钟上插值。信号、分段与[滤波参数](dts.md#异频资产)采用 OOA 约定，厂商节目及独立混音器输出待核对。

| 比较 | 结果 |
| --- | --- |
| 完整混音与独立参考 | 1,720,320 个声道样值，最低逐声道信噪比 140.09 dB，最大绝对差约 4.754 × 10⁻⁸ |
| 预卷五个 AU 后与连续解码比较 | 645,120 个声道样值逐位相同 |
| C 读取器与连续解码比较 | 先在等待前瞻时克隆，再在资产 8 恢复前克隆。72 次克隆，1,720,320 个声道样值逐位相同 |
| 文件检查点恢复与连续解码比较 | 180 个乱序及重复区间，38,232 个声道样值逐位相同 |

[滤波器对照](../../tests/dts_clock_resampler_tests.cpp)用满幅正弦核对 18 个方向。频率取低采样率的 5/12 时最大绝对误差 9.66 × 10⁻⁶。降采样时再取低采样率的 0.53 倍，混叠峰值 4.04 × 10⁻⁶。两项均排除首尾滤波窗口。[混音测试](../../tests/dts_exss_mix.py)另将 24 kHz 延长帧的左右声道分别送入 32 kHz 5.1 的中置和低频声道，核对六路 PCM。

使用带 DTS Express 和文件工具的构建以及 NumPy。可省略 `--library` 或 `--cli` 分别跳过宿主和文件验证。

```sh
python3 -B tests/dts_express_clock.py "$OOA_BUILD/ooa_streams" \
    --library "$OOA_BUILD/libooa.dylib" --cli "$OOA_BUILD/ooa"
```

## QuickTime 选轨与剪辑

[QuickTime 验证](../../tests/dts_reference_mov.py)将 4 条常规和预取码流封装为 12 份普通 MOV 与 12 份分片 MOV。每份在 PCM 轨后交错写入两条 DTS 音轨，交换轨道顺序。两轨的 [QuickTime v1 或 v2 压缩包表](dts.md#quicktime-的-dts-压缩包)均声明 8 路。固定高度轨分别输出 7.1.4 和折叠后的 7.1，另一条 MA 轨输出 7.1。三种呈现按扬声器身份与各自的编码前整数母带逐位比较。

媒体时钟为 90 kHz，每个 AU 占 960 刻度。每轨选取五段。16 份文件按媒体顺序播放，另 8 份从末包附近回跳，重复同一段，再选取与其尾部重叠的区间，最后回到首包。起点按媒体时钟、长度按 48 或 90 kHz 影片时钟换算，以有理数计算起止时刻，再分别向上取整到 48 kHz 的样本位置。完整输出核对物理包偏移、PTS 和每个输出样本对应的源样本位置。每种呈现再用 `--ranges` 读取 20 个区间，包括单个样本、跨接缝、逆序和重复读取。

| 呈现 | 完整输出声道样本 | 区间读取次数 | 区间输出声道样本 |
| --- | ---: | ---: | ---: |
| 固定 7.1.4 | 2,992,992 | 480 | 4,472,736 |
| 同轨折叠 7.1 | 1,995,328 | 480 | 2,981,824 |
| 独立 MA 7.1 | 1,876,960 | 480 | 2,863,456 |

样本数按每次读取累计。四份文件让两轨采用完全相同的时间表，每份的两种 7.1 参考仍有 21,767 个样本不同，可识别误选轨道。省略选轨或在普通 MA 轨请求四路高度时，工具拒绝导出并回滚临时文件。

## ExSS 多资产混音

[多资产验收](../../tests/dts_reference_mix.py)用上述制样程序的 7.1 整数母带、折叠后的 7.1.4 母带以及独立编码的压缩载荷，自行构造双资产和三资产的 ExSS 节目。16 位与 24 位的普通 7.1 母带采用同一组输入。参考值按播放声道顺序和表 D.11 的 Q15 增益逐点计算。

```sh
python3 -B tests/dts_reference_mix.py build/ooa_streams vectors --cli build/ooa
```

四个节目掩码分别选择全部资产或其中两项。测试覆盖六种物理排列、4 和 6 AU 的独立预取、冷启动及区间重读。完整命令核对 2,157,536 个声道样本值，另有 17 个预卷不足的输入在对应字节位置报错。外部编码器提供各资产及母带，跨资产的封装、节目选择与矩阵来自测试夹具。

## 全残差与多采样率混音

[独立制样器](../../tests/fixtures/dts_reference_clock.rs)使用 [harlettizer 14894ce](https://github.com/harletty/harlettizer/tree/14894ce38e7c2229b3f88ec92ef608c82f1ab942/crates/hz-dca/src)。12 和 24 kHz 立体声 Core 的参考为编码器定点重建。48 kHz 的 5.1 MA 和固定 7.1.4 逐路使用编码前整数母带。5.1 的 24 个 AU 和固定高度的后 23 个 AU 中，六个兼容声道均使用 Core 残差。7.1 折叠床的参考按 Q15 系数 23170 将高度信号加入相应角点。

[验证程序](../../tests/dts_reference_clock.py)对这五份外部编码器产物检查顺序输出和 20 次定位。普通和 11 Mb/s 限峰的 7.1.4 码流交付同一份 12 路 PCM。另用其中三种采样率的编码载荷在本地构造 ExSS 目录和矩阵，轮换物理资产顺序，检查预卷、跳转以及中途复位后更换采样率。该组验证以读取器重置为时钟分界。

在仓库根目录设置 `encoder` 为上述提交的源码路径、`work` 为独立构建目录。以下命令使用 Rust 2024，在启用 DTS Core、VQ、扬声器渲染和文件工具的构建上复算。

```sh
rustc --edition=2024 -O --crate-name hz_core --crate-type rlib "$encoder/crates/hz-core/src/lib.rs" --out-dir "$work"
rustc --edition=2024 -O --crate-name hz_dca --crate-type rlib "$encoder/crates/hz-dca/src/lib.rs" --extern hz_core="$work/libhz_core.rlib" --out-dir "$work"
rustc --edition=2024 -O tests/fixtures/dts_reference_clock.rs --extern hz_dca="$work/libhz_dca.rlib" -L dependency="$work" -o "$work/generate"
"$work/generate" "$work/clock"
python3 -B tests/dts_reference_clock.py build-full/ooa "$work/clock" --library build-full/libooa.dylib
python3 -B tests/dts_reference_programmes.py build-full/ooa "$work/clock" --ffmpeg ffmpeg
```

### 双节目选轨与重新同步

[制样程序](../../tests/fixtures/dts_reference_clock.rs)保留 [harlettizer 14894ce 的单资产编码器](https://github.com/harletty/harlettizer/blob/14894ce38e7c2229b3f88ec92ef608c82f1ab942/crates/hz-dca/src/master.rs#L627-L706)写出的两条 48 kHz 原始流，每条 24 个 AU。固定 7.1.4 启用 Core ADPCM、全残差和 11 Mb/s 限峰。5.1 选 `CoreResidual::Never`，六路 XLL 可独立解码。

双节目文件由制样程序指定节目关系并调用[同版本 ExSS 写入器](https://github.com/harletty/harlettizer/blob/14894ce38e7c2229b3f88ec92ef608c82f1ab942/crates/hz-dca/src/exss.rs#L415-L533)计算描述符长度、写头和 CRC。节目 0 选择资产 1 的独立 5.1 XLL，节目 1 选择资产 0 的固定 7.1.4。后者保留原始 Core，两路 XLL 载荷逐字节保留。每个 AU 交换两项资产的物理顺序。此项验证覆盖第三方编码组件与目录写入器，节目组合由测试指定。

[区间验证](../../tests/dts_reference_programmes.py)从每个 AU 边界分别起读。起点和首个可交付的 XLL 帧由编码器目录给出。按零起始编号，AU 11 只有固定高度节目的续包，AU 12 的同步信息指向 AU 14。仅保留最后的 AU 23 时，固定高度节目缺少后续同步，导出失败。同一 AU 的 5.1 节目仍完整交付。

XLL 重新同步后，Core 的跨帧 ADPCM 仍可能缺少预测历史。FFmpeg 9.1 用 `-flags +bitexact -core_only 1` 分别解码完整原件和每个起点后的原件。两次 Core 重构按下节的 Q16 逆增益分别舍入、限幅，将冷启动与连续解码之差加到母带的前六路。固定 7.1.4 的 23 个可用起点合计有 130,589 个非零差值，最长延续 11 个 AU。该长度取决于输入。精确还原连续母带时可从流首建立解码历史，或恢复先前保存的解码器快照。

| 对照 | 可用起点 | 整段逐位一致的声道样值 | 乱序及重复读取逐位一致的声道样值 |
| --- | ---: | ---: | ---: |
| 固定 7.1.4 原件与双节目中的对应资产 | 23 × 2 | 3,256,320 | 107,088 |
| 5.1 原件与双节目中的对应资产 | 24 × 2 | 1,843,200 | 55,872 |

每个起点均从首个可交付 AU 读到末尾，再用 512 帧的检查点间隔读四段，共 376 个区间。整段对照显式传入预卷长度，区间导出用 `--dts-start-at-xll` 恢复固定高度节目的起点。表中按读取次数累计。

### 三路 MA 的限峰预取与主副切换

[离线制样器](../../tests/fixtures/dts_ma_switch.rs)调用 [harlettizer 14894ce](https://github.com/harletty/harlettizer/tree/14894ce38e7c2229b3f88ec92ef608c82f1ab942/crates/hz-dca/src) 的 Master Audio 编码器。输入为三组 24 位、48 kHz 的三角波和错时宽带噪声，每组 60 个 AU，每个 AU 512 个样本。ID 0、1 各为 7.1，ID 2 为固定 7.1.4。混音使用后者已折入高度的 7.1 床。

**编码器的选择。** 启用 Core ADPCM，保留编码器[逐路比较独立编码与差分编码开销](https://github.com/harletty/harlettizer/blob/14894ce38e7c2229b3f88ec92ef608c82f1ab942/crates/hz-dca/src/lossless.rs#L1117-L1166)的默认设置。与 24.5 Mb/s 的逐帧版本相比，限峰版保留每个 Core 和顺序拼接的全部 XLL 字节。[逐声道对照](../../tests/dts_ma_switch.py)按两版的载荷长度独立推导每个 XLL 同步字的偏移和到期帧，逐项核对原件目录。三份限峰原件的 737,280 个声道样值与编码前母带或折叠床逐位一致。

| 资产 ID | 限峰 Mb/s | 首组使用 Core 残差的声道次数 / 总次数 | 残差掩码变化次数 | 最大预取 AU | 无同步字的续包 |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 7 | 279 / 360 | 13 | 2 | 9 |
| 1 | 7 | 314 / 360 | 13 | 3 | 9 |
| 2 | 11 | 290 / 360 | 13 | 2 | 6 |

**节目控制。** 测试指定逐段活动掩码、六种资产排列和增益矩阵，[外部 ExSS 写入器](https://github.com/harletty/harlettizer/blob/14894ce38e7c2229b3f88ec92ef608c82f1ab942/crates/hz-dca/src/exss.rs#L415-L533)生成各段目录、长度和 CRC。每段一个 AU，时间码在 AU 17（从零计数）跨过午夜。按 `03 07 06 05 06 03 05 07` 循环，两组分别从第一项、第二项开始。每组比较全部内嵌 Core 与 ID 0 逐 AU 交替使用前置和内嵌 Core。内嵌时替换四字节同步字，各资产的 XLL 载荷和预取声明沿用原件。

输出按表 7-10 换算声道顺序。主轨按 AU 和资产 ID 选择缩放，补充轨逐帧改变映射位置和增益。连续角色按 C.7 计算 Q15 过渡，加入或变更角色时从新系数起算。四条流共 176 次资产加入或切回，其中 66 次的到期帧首字节在该资产停用时收到。每次加入前克隆读取器，覆盖已交付包的输入缓冲并关闭旧读取器。逐 AU 核对样本、物理包位置、逻辑资产掩码和 XLL 状态。

**冷启动。** 每条流从全部 60 个边界分别起读。首个输出 AU 由当期活动资产共同就绪的时刻决定。各轨分别由 FFmpeg 9.1 定点解码完整原件和切点后的 Core。分别乘 Q16 逆增益 92682，舍入并限幅到 24 位。用冷启动减连续解码，只将差值加在当期采用 Core 残差的声道上。保留相同的初始增益和矩阵过渡，省略这项预测修正时，236 个中途起点中有 168 个产生差异，共 3,308,668 个输出值改变。

| 对照范围 | 逐位相同的声道样值 |
| --- | ---: |
| 四条流从头解码 | 983,040 |
| 四条流的 236 个中途起点 | 27,648,000 |
| 宿主连续交付，含 176 次克隆和每条流的首个 AU | 983,040 |
| 28 个起点各作四次乱序和重复区间读取 | 427,392 |

上述分段遵循[混音资产切换约定](dts.md#分段切换混音资产)。编码器的 Core 编码和定点重建与 FFmpeg 有共同来源。原件中 JOINX、SUMF、SUMS 均为零。厂商编码器自主选择这些控制的案例仍待核对。

使用上文固定版本的 [GPL-3.0-or-later](https://github.com/harletty/harlettizer/blob/14894ce38e7c2229b3f88ec92ef608c82f1ab942/Cargo.toml#L33) 外部库及 NumPy。解码验证只需 `ooa_streams` 和 FFmpeg。可选参数 `--library` 和 `--cli` 分别启用克隆与文件读取。

```sh
rustc --edition=2024 -O tests/fixtures/dts_ma_switch.rs \
    --extern hz_dca="$work/libhz_dca.rlib" --extern hz_core="$work/libhz_core.rlib" \
    -L dependency="$work" -o "$work/ma_switch"
python3 -B tests/dts_ma_switch.py "$OOA_BUILD/ooa_streams" "$work/ma_switch" \
    --library "$OOA_BUILD/libooa.dylib" --cli "$OOA_BUILD/ooa" --ffmpeg ffmpeg
```

### 变更主轨时的三档采样率

[逐样本对照](../../tests/dts_ma_clock_switch.py)用两套外部编码器验证[异频混音](dts.md#异频资产)。每条输入有 24 个 AU。Subwoofa 的输入为各路频率和初相位不同的正弦与错位脉冲。LFE 使用单独的低频信号，88.2 和 96 kHz 的全频声道另有 25.12–30.38 kHz 的探针。

**单资产原件。** [离线驱动](../../tests/fixtures/dts_subwoofa.rs)调用 [Subwoofa f87f512 的 MaCoreEncoder](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/lossless/ma_core/mod.rs)。5.1 与侧后环绕 7.1 分别用 16、20、24 位母带，在 44.1、48、88.2、96 kHz 下各自开关内嵌立体声。96 kHz 另开关 Core 中的 X96 扩展。验证程序逐 AU 从码流读取扩展标志、XLL 分组与残差掩码。普通组的六路都使用 Core 残差。加入立体声组后，头两路独立编码，第二组四路使用残差。7.1 的后环绕两路独立编码。60 条原件共 1,440 个 AU，8,257,536 个声道值与编码前整数母带逐值相等。

**三资产节目。** 三路均按 7.1 播放，输出时钟取首个输入 AU 的最低活动逻辑 ID。24 kHz 为 Subwoofa 的独立 XLL，精度 20 位。48 kHz 为上文 harlettizer 11 Mb/s 限峰的固定 7.1.4，参考取折叠床。96 kHz 用同一份 24 位信号分别编码为独立 XLL、两组 MA、含立体声的三组 MA，以及带 X96 的三组 MA。前三种各测六种逻辑排列。含 X96 的 Core 按[构造 16](dts.md#带-core-的无损声道床与固定高度)置于 ExSS 前，绑定 ID 0，另两路互换。共 20 条节目。

节目目录、逐 AU 物理顺序、矩阵与活动掩码由测试指定。24 和 96 kHz 的 XLL 交替提前传输下一帧的 4 或 13 字节。48 kHz 保留编码器的分包与预取，按上文 FFmpeg 定点参考校正冷启动的 Core 历史。其余两轨中途起读时至少预卷一个 AU。每路的连续活动区间单独做 [Kaiser 窗 FIR 卷积](../../tests/fixtures/mix_resample.py)，主副互换时保留历史，退出后再加入时重新起算。增益和矩阵按输出时钟插值，按扬声器身份核对 PCM。

| 对照 | 范围 | 逐值相等的声道样值 |
| --- | --- | ---: |
| 从头解码 | 20 条节目，142 次主轨切换 | 2,457,600 |
| 独立中途起读 | 440 个起点，预卷 1–3 个 AU | 24,002,560 |
| 宿主重置与快照 | 460 次在重采样器等待前瞻时克隆，交付至排空 | 26,460,160 |
| 文件定位 | 460 个起点各读末尾、中间、开头，再重复中间，共 1,840 次 | 956,800 |

有 136 个中途起点的首个交付 AU 与首个输入 AU 分属不同主轨，输出仍沿用首个输入 AU 的时钟。每个 AU 核对源字节位置、样本时钟、活动掩码和滤波前瞻。文件定位按一个 AU 的间隔建检查点，最后两个 AU 共用末个检查点。另有 20 个只剩末包续段的起点，均在写出文件前报告失败。各操作按实际读取量分别计数。此项验证覆盖所列编码器的 MA 重构及 OOA 的节目拼接与混音规则。厂商制作的多资产原件和独立混音器输出待核对。

复验时沿用上文 harlettizer 的 `$work/clock` 和下文 [Subwoofa 的构建步骤](#subwoofa-原生和差与有损扩展)。两套外部编码器均只用于离线制样。

```sh
RAYON_NUM_THREADS=1 python3 -B tests/dts_ma_clock_switch.py "$OOA_BUILD/ooa_streams" \
    "$work/clock" "$work/build/release/examples/dts_subwoofa" \
    --ffmpeg ffmpeg --library "$OOA_BUILD/libooa.dylib" --cli "$OOA_BUILD/ooa"
```

## 固定 7.1.4 的冷启动

[制样程序](../../tests/fixtures/dts_reference.rs)为无预取的 `x_714_24.dts` 另存 `x_714_24_delta.q23le`。该流每 AU 有 512 个采样帧。[编码器](https://github.com/harletty/harlettizer/blob/831515549097b155e852a07a6b0d5645781f0484/crates/hz-dca/src/master.rs#L10-L21)先用第一个输入块建立分析历史，AU $n$ 的 Core 来自输入块 $n+1$，最后用静音排空。Core 合成延迟已由此抵消，按相同的 AU 编号对齐 XLL 和母带。

制样时再次编码 Core，逐 AU 核对压缩字节。用 [harlettizer 的 CoreDecoder](https://github.com/harletty/harlettizer/blob/831515549097b155e852a07a6b0d5645781f0484/crates/hz-dca/src/core_decode.rs#L11-L36)分别连续解码和清空历史解码。按首个 XLL 声道集合的 `nResidualChEncode` 位，仅对差分通路计算冷启动修正。两次 Core 重构分别乘以 Q16 逆增益 92682、舍入并[限幅至有符号 24 位](https://github.com/harletty/harlettizer/blob/831515549097b155e852a07a6b0d5645781f0484/crates/hz-dca/src/lossless.rs#L1059-L1087)，再取冷启动减连续解码的差。文件以 32 位小端整数交织保存 FL、FR、FC、LFE、Lss、Rss 六路的 Q23 差值。独立编码的后环绕与高度声道沿用原值。

[解码对照](../../tests/dts_reference.py)依次从 AU 1 至 23 开始读到流尾。只在首个 AU 将差值分别加到编码前的 7.1.4 母带和折叠后的 7.1 母带。23 个首帧共有 34,821 个非零差值，其中 AU 12 占 2,786 个。从第二个 AU 起直接对照连续母带。包含重复读取，`dts` 的 1,695,744 个声道样本和 `dts-bed` 的 1,130,496 个声道样本均逐位一致。

另用 FFmpeg 9.1 `-flags +bitexact -core_only 1` 解码完整流及各切点后的裸流。连续解码的 73,728 个 Core 声道样本和 23 个冷启动首帧的 70,656 个样本均与制样器的 Core 重构相同。两者的定点合成有共同来源，这项复核验证码字解读、位置与时钟。

## DCA 自动高度与预卷

本节记录旧版 FFmpeg DCA 后端的测量结果。当前通用呈现使用[原生解码](dts.md#原生声道自动选择)。历史测量只适用于当时的后端。

[DCA 对照](../../tests/dts_reference.py)使用同一批 15 条码流、17 种呈现。全量 1,327,104 个声道样本与参考逐位一致。其中 `x_714_24_smooth.dts` 的 `dts` 自动高度输出 147,456 个样本，`dts-bed` 兼容床输出 98,304 个。普通 7.1 的 `ma_71_24_smooth.dts` 预卷 12 AU 后交付 49,152 个样本，与母带后半段逐位一致。

C 读取器经 Python 包装逐一选择预卷起点。从首个 XLL 同步位置加上声明延迟确定首个可检查的 AU。中途起读时还需至少一个 AU 建立 Core 历史。从该位置到流尾的每个 AU 都用作跳转目标，按逆序定位，每次从目标读到流尾。重复读取的样本按每次交付计数。

| 母带 | 跳转次数 | 交付 AU | 逐位一致的声道样本 |
| --- | ---: | ---: | ---: |
| 7.1 | 249 | 2,050 | 8,396,800 |
| 固定 7.1.4 | 230 | 1,809 | 11,114,496 |

逐 AU 核对采样点起止、源字节偏移、兼容回退与高度标志。普通 7.1 确认主床后释放用于识别扩展的临时缓冲，后续续包沿用 DCA 的声道路径。

旧版 DCA 适配器将原始 AU 交给 [FFmpeg 9.0.2](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/dca_xll.c#L1111-L1204) 解码声道床。[XLL 缓冲器](../../src/dts/xll_buffer.cpp)按同一物理 AU 时钟提取到期帧的扩展。预卷时可先接收上一帧的尾部，在下一个声明的同步位置开始缓冲。初始等待期间的 Core 只建立滤波历史。冷启动多集合差分编码须按[预卷规则](dts.md#声道流预卷)覆盖恢复帧。

首次同步时，若组件开头与非零声明偏移处同时出现 XLL 同步字，或 DCA 已交付无损床而声明的起始延迟仍在计时，空间呈现返回不支持。已绑定高度或对象的呈现切换 XLL 流 ID 时需重置空间读取器并重新预卷。[分包测试](../../tests/dts_decoder_tests.cpp)另以自写码流核对续包中的显式对象、Mode 1、位置历史、损坏的高度层及同步冲突。

## 解码规则

[XLL 分段](../../src/dts/xll.cpp)遵循 [TS 102 114 V1.6.1 §8.5.2.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=140) 的参数更新伪码。第 0 段以自适应预测阶数确定第一个熵编码分区的长度，共用参数时取组内最高阶数。后续段复用整套编码参数时保留此长度，重新传参时将长度置零。预测器只在帧首初始化。[双声道测试](../../tests/dts_xll_bed_tests.cpp)分别覆盖独立和共用参数、刷新后的复用及跨段预测。开启 DCA 后，同一输入另与外部实现对照。

[ExSS 资产描述符](../../src/dts/hd.cpp)在 [V1.3.1 §7.4.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=96) 中可紧随次解码器标志结束。[V1.6.1 表 7-7](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=104) 在此后增加 Rev2 动态范围控制标志。读取器在描述符剩余位数为零时保留已有的帧级控制。已声明 Rev2 时继续校验版本和对应系数。[边界测试](../../tests/dts_hd_tests.cpp)覆盖两种次解码器标志、缺失该标志、已声明 Rev2 却缺失版本。

[dcadec 公开测试集](https://github.com/foo86/dcadec-samples/blob/8665d5718888f2b9192516f86014cc3642ed653a/README)的 X96 + XXCH、XBR + XCh 和 XLL + XCh 三条流均在次解码器标志后结束描述符。19 条流的[复验](dts.md#其他参考信号)覆盖 18 条 Core、8 条有损扩展和 9 条 XLL，后者共 227,328 个有效声道样本与独立 WAV 一致。

### 5.1 限峰续包的描述符边界

用[制样程序](../../tests/fixtures/dts_reference.rs)的 `master(24, 6, 24, signal)`，将 `Config::reference(Layout::FivePointOne, 24)` 的 `peak.ceiling` 设为 `4_000_000`。[固定版本的编码器](https://github.com/harletty/harlettizer/blob/831515549097b155e852a07a6b0d5645781f0484/crates/hz-dca/src/master.rs#L1151-L1155)在无导航字时给出空尾部。[描述符写入器](https://github.com/harletty/harlettizer/blob/831515549097b155e852a07a6b0d5645781f0484/crates/hz-dca/src/exss.rs#L504-L509)把流 ID 结束位置加上尾部位数，再向上取整到整字节。若 ID 恰好在字节边界结束，描述符就缺失次解码器标志。

从零计数的 AU 10、15、19、23 均命中该条件。首处位于字节偏移 31,228 的 ExSS。描述符从该帧第 106 位起，占 80 位，后续第 186 位已属于外层 `bBcCorePresent`。严格读取返回 `short_dts_hd_header`。

对照组在制样器的 `header` 计算长度前，将空尾部设为两位零，显式写入次解码器和 Rev2 标志。两份码流长度均为 103,848 字节，相差 20 个头部字节。24 个 Core 与 XLL 载荷逐字节相同。修正声明后，12,288 帧、73,728 个声道样本与编码前的整数母带逐位一致，Core 回退次数为零。23 个预卷后缀和 6 个定位区间另核对 847,872 和 16,236 个声道样本，均与母带一致。上述对照用于定位描述符问题，原版编码器的互通通过数单列。

### 7.1 XXCH 与限峰 MA 的混音和起读

[逐声道对照](../../tests/dts_hra_ma_mix.py)组合三路独立编码的载荷。两个 7.1 资产取自 [dcadec-samples 8665d57](https://github.com/foo86/dcadec-samples/tree/8665d5718888f2b9192516f86014cc3642ed653a)。ID 0 采用 48 kHz 的 XBR 加 XXCH 或 96 kHz 的 XXCH 加 X96。ID 1 采用 48 kHz 的 XXCH。每份原件的六个 AU 连续重复四遍，保留开头的两个编码延迟 AU。ID 2 使用上节原版编码器的 5.1、24 位、4 Mb/s 限峰流。24 帧中有 69/144 个声道使用 Core 残差，逐帧掩码改变 13 次。

[测试程序](../../tests/fixtures/dts_mix.py)重建 ExSS 混音目录。ID 0 的 Core 保持前置。ID 1、2 的 Core 内嵌并替换四字节同步字。XLL 的载荷、分包和导航字段均保留。测试从连续 XLL 帧长独立计算同步偏移和起播时间，核对四个续包和最大 4 AU 的初始延迟。原始 5.1 文件的描述符限制仍见上节。

每种 ID 0 分别连续混合三路或分段切换主轨及补充轨，共四条流。每条流逐 AU 轮换六种物理排列。切换组在 AU 8–10 停用 MA，AU 11 重新混入。各路按自身时间线解码，取首个输入 AU 最低活动 ID 的采样率作为输出时钟。ID 1 的增益为 Q15 的 23170，ID 2 将六路信号按表 7-10 映射到八个输出，每个 AU 改变位置与增益。

- HRA 各声道和 MA 的 Core 预测值均由 FFmpeg 9.1 定点解码。仅对当前 XLL 帧使用残差的声道，将冷启动与连续 Core 解码的差值加到编码前母带上。连续混合组从 AU 1–8 直接起读时，省略此项修正会改变 6,963 个输出值。
- 等待 XLL 时，兼容 Core 的 LFE 由 [dcadec 0.2.0](../../tests/fixtures/dts_core_pairs.c) 取出每 AU 八个低频样本，按 D.8 直接卷积。异频资产按连续活动区间独立做 [FIR 卷积](../../tests/fixtures/mix_resample.py)。连续混合组从 AU 9–22 预卷至 XLL 就绪时，若把 MA 预卷期的兼容信号换成静音，96 kHz 下每次起播的前 80 个样本帧内合计有 8,271 个输出值改变。48 kHz 同频对照的交付值保持一致。

| 操作 | 范围 | 逐值相等的声道样值 |
| --- | --- | ---: |
| 完整解码 | 4 条流 | 589,824 |
| 中途起读 | 每条 22 个起点，共 130 个 AU 使用兼容 Core | 6,410,240 |
| 宿主快照 | 92 个起点，克隆 506 次，逐帧核对源位置、前瞻与实际回退资产 | 7,000,064 |
| 显式预卷 | 连续混合组 28 个延迟起点 | 1,044,480 |
| 文件区间 | 普通起读 92 组，另按 `--dts-start-at-xll` 起读 52 组，各读四段 | 405,504 |

每项按实际读取次数累计。只保留末个续包时，四条流的两种起读方式均拒绝导出。此项验证覆盖外部编码器生成的音频组件及 OOA 的混音约定。节目、拼接以及矩阵由测试指定，厂商多资产节目与独立混音器互通另行核对。

复验沿用 [harlettizer 8315155 的制样步骤](dts.md#复验)和下文[定点参考程序的编译命令](#十种-amode独立低频与物理帧长)。`$work/vectors` 中需要 `ma_51_24_smooth.dts` 和 `ma_51_24.s32le`。

```sh
python3 -B tests/dts_hra_ma_mix.py "$OOA_BUILD/ooa_streams" "$work/vectors" "$DCADEC_SAMPLES" \
    "$work/pairs" "$DTS_PDF" --ffmpeg ffmpeg --library "$OOA_BUILD/libooa.dylib" --cli "$OOA_BUILD/ooa"
```

## dtshd 文件直接读取

[公开样本集](https://github.com/foo86/dcadec-samples/tree/8665d5718888f2b9192516f86014cc3642ed653a)的 19 个原始文件含 111 个 AU。使用 [`dts_corpus.py`](../../tests/dts_corpus.py) 从文件目录独立读取偏移、时钟、延迟和原长，保留编码层与节目层两份对照。以下结果来自 macOS arm64 和原生 Core、VQ、HRA、XLL 配置。

| 路径 | 实测范围 |
| --- | --- |
| 原始文件与拆出的编码流 | `ooa streams` 的 617,472 个编码时域声道样本及解码报告一致。`ooa inspect` 对齐 111 个 AU 的绝对文件偏移、长度、样本位置与声道身份 |
| 裁剪与输出 | 15 份 5.1、7.1 文件的 339,968 个声道值与手工裁剪的原生解码相等。4 份 6.1 文件先经 `--adapt-bed` 渲染至 7.1，再与裸流相同适配路径的手工裁剪比较，81,920 个值相等 |
| 跳转 | 19 份文件各 4 次，20,636 个声道值与连续导出的对应区间逐字节一致 |
| 独立 WAV | 9 份 XLL 的 227,328 个声道样本逐位一致，其中 212,992 个经原布局导出，14,336 个取自 6.1 适配前的解码。有损输出按声道报告 RMS，[低频插值差异](dts.md#其他参考信号)保留 |
| 压缩载波 | [FFprobe、FFmpeg 和 Kodi](../TRANSPORT_API.md#dtshd-文件载波对照)另验压缩数据、包时钟和 IEC 字节 |

八节目对照另取其中两路 Core、一路 XXCH HRA 和五路带 Core 的 XLL，将编码组件放入自写 ExSS 目录。内嵌 Core 使用对应的同步字。六个 AU 逐帧轮换物理顺序，节目头按逆序分布在音频块两侧。对照保留各原件的 48、96 或 192 kHz 时钟及 5.1 或 7.1 声道排列。

- 逐节目解码的 301,056 个声道值与对应原件的完整解码逐字节一致。裁剪后的 200,704 个值与原件的有效区间相等，32 次乱序读取与连续渲染逐字节一致。
- 兼容 Core 的 98,304 个 IEC 字节与原件经 FFmpeg 9.1 提取、封装的结果一致。节目目录由测试生成，独立制作的多节目原件仍需验证。

这 19 份文件的编码延迟都落在 AU 边界，原始节目均延伸到末帧。另用[自写输入](../../tests/dts_hd_file.py)覆盖两端的帧内裁剪和 48 kHz 兼容床换算。五个动态点对象的输入在 7.1.4 和双耳目标上对照裸流与文件读取，分别核对完整 AU、跨包预取、位置继承和重复读取。

## HRA 低频插值对照

[dcadec-samples 8665d57](https://github.com/foo86/dcadec-samples/tree/8665d5718888f2b9192516f86014cc3642ed653a) 的六条 HRA 码流包含 XBR、XXCH、X96 与 XCh 的不同组合。[逐声道核对工具](../../tools/verify_dts_hra.py)按 `AUPR-HDR` 的延迟和原长裁剪，36 个编码 AU 中有 24 个完整 AU 进入比较。每路信噪比门槛均为 **80 dB**，包括 LFE。

| 逐路 WAV 参考 | 通过的码流 | OOA 与参考的 LFE 对照 |
| --- | ---: | --- |
| 测试集随附 WAV | 0/6 | 16.81–16.86 dB |
| dcadec 0.2.0 `-b`，定点 FIR | 6/6 | 16,384 个样本逐位一致 |
| dcadec 0.2.0 `-i`，浮点 IIR | 0/6 | 16.81–16.86 dB |
| dcadec 0.2.0 `-f`，浮点 FIR | 0/6 | 12.34–12.37 dB |

随附 WAV 的 38 路全频声道均通过，信噪比为 98.74–112.13 dB。差异集中在 LFE 插值。[dcadec 的命令行选项](https://github.com/foo86/dcadec/blob/v0.2.0/dcadec.c#L222-L245)中，`-b` 强制 Core 定点解码，这六条流的 `LFF=2` 选择[定点 FIR](https://github.com/foo86/dcadec/blob/v0.2.0/libdcadec/core_decoder.c#L1031-L1044)。在浮点模式切换 `-f` 与 `-i` 时，38 路全频 WAV 逐字节相同，仅 LFE 变化。`-i` 的 LFE 与随附 WAV 在四条 48 kHz 码流上逐位一致，两条 96 kHz 码流的最大绝对差分别为 1、2 个 Q23 单位。

OOA 与 `-b` 在 44 路、120,832 个样本上逐位一致。OOA 的[定点响应测量](../../third_party/etsi/README.md#dts-core-响应测量)也使用 dcadec，这项结果验证同一滤波选择下的解码一致性。原编码器和随附 WAV 的生成设置待确认。

复验时将 `DCADEC_SOURCE` 指向[固定版本源码](../../third_party/etsi/dts-pinned.json)的解压目录，`DCADEC_SAMPLES` 指向样本目录，`OOA_BUILD` 指向含 `ooa_streams` 和 `ooa_dts_hra_activity` 的 DTS VQ 测试构建。以下命令按原生声道分别导出 WAV。每份 JSON 的 `passed` 表示该条码流的核对结果。

```sh
work=$(mktemp -d)
echo "$work"
cmake -S third_party/dcadec -B "$work/decoder" -G Ninja -DCMAKE_BUILD_TYPE=Release -DDCADEC_SOURCE="$DCADEC_SOURCE"
cmake --build "$work/decoder" --target dcadec -j 2
for file in "$DCADEC_SAMPLES"/xbr_*.dtshd "$DCADEC_SAMPLES"/x96_x*.dtshd "$DCADEC_SAMPLES"/xxch_*.dtshd
do
    stem=$(basename "$file" .dtshd)
    set --
    case "$stem" in *xxch*) set -- xxch ;; esac
    case "$stem" in xbr_*) set -- "$@" xbr ;; x96_*) set -- "$@" x96 ;; esac
    for mode in original b i f
    do
        ref="$DCADEC_SAMPLES/reference/$stem"
        if [ "$mode" != original ]
        then
            ref="$work/$mode-$stem"
            "$work/decoder/dcadec" -q "-$mode" -m "$file" "${ref}_%s.wav"
        fi
        rc=0
        python3 -B tools/verify_dts_hra.py check "$OOA_BUILD/ooa_streams" "$file" "$ref" \
            --source "dcadec-samples 8665d57 / $mode" --reference-kind decoder \
            --require "$@" --min-snr-db 80 > "$work/$mode-$stem.json" || rc=$?
        printf '%s %s %s\n' "$stem" "$mode" "$rc"
    done
done
```

## HRA 节目与和差声道

`verify_dts_hra.py check` 用 `--presentation N` 选择节目，每个 AU 按逻辑资产 ID 定位，允许目录换序。`.dtshd` 使用该节目的 `AUPR-HDR`。MP4 和 Matroska 另加 `--coded-stream K` 选择编辑、裁剪前的编码轨。两个编号均从 0 开始。裸流和容器编码轨用 `--delay` 指定参考 WAV 起点，单位为每声道的输出样本。

[选轨测试](../../tests/dts_hra_reference.py)对同一份 48 kHz HRA 使用 `--presentation 0` 读取多节目文件，使用 `--coded-stream 1 --presentation 0 --delay 512` 读取 Matroska。节目 0 绑定资产 2，`--require xxch sums` 只命中 AU 1、2。外层 Core 的 SUMF 属于另一个节目。可运行 `ctest --test-dir "$OOA_BUILD" -R '^ooa\.dts_hra_reference$' --output-on-failure` 复验。

### 命中区间的逐声道核对

`channels` 统计参考 WAV 的整个时段，包括两端的部分 AU。`coverage.matching_aus` 只计完整落入该时段、同时满足所需标志和子带活动的 AU。对应的 `coverage.matching_ranges` 以参考 WAV 的首个样本为零点，按输出采样率记录左闭右开区间。`matching_channels` 在这些区间合计参考能量与误差能量，逐声道计算信噪比。验收须命中至少一个 AU，两个时段的每路信号均须达到 `--min-snr-db`，包括 LFE。参考和解码输出的各路在全时段须有信号。命中区间内单路参考为静音时，`reference_silent` 为真，该路仅在实测也为全零时通过。

[公开信号测试](../../tests/dts_hra_reference.py)从下述两份原件直接取出 `STRMDATA`，用 FFmpeg 9.1 的 `+bitexact` 解码。48 和 96 kHz 的参考区间分别为 `[1025, 2559)` 和 `[2049, 5119)`，仅完整包含 AU 3。按扬声器重排后，八路共 36,832 个样本与 OOA 逐位一致。只将参考 WAV 中 AU 3 的左前声道乘以 1.000125，全段信噪比分别为 82.78 和 82.59 dB，命中区间均为 78.06 dB。80 dB 门槛能检出这两处偏差。此对照验证区间选择与声道误差，原件的和差标志保持不变。

```sh
python3 -B tests/dts_hra_reference.py "$OOA_BUILD/ooa_streams" "$OOA_BUILD/ooa_dts_host_fixture" \
    --corpus "$DCADEC_SAMPLES" --ffmpeg ffmpeg
```

### 修正与和差的次序

上述测试集的 `xbr_xxch_71_24_48_3840.dtshd` 和 `x96_xxch_71_24_96_3840.dtshd` 各有 6 个 AU。用 dcadec 0.2.0 分别解出原件的 Core 子带 $B$ 和含修正的子带 $T$。X96 对照将 $B$ 的高 32 带置零。AU 1 至 5 的前置、环绕两对主声道均有非零修正 $T-B$。

外部实验在 [dcadec 定点合成器入口](https://github.com/foo86/dcadec/blob/v0.2.0/libdcadec/core_decoder.c#L1009-L1023)按 [ETSI TS 102 114 C.3.5](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=208) 独立施加 $A(M,S)=(M+S,M-S)$，保留预测历史。两份原件的 SUMF、SUMS 都为零。在送入 OOA 的副本中，将每个 Core 偏移 12 处的字节与掩码按位或（`20` 为 SUMF，`10` 为 SUMS）。每份分别测试恒定掩码 `00`、`20`、`10`、`30` 和逐 AU 切换 `00 30 20 10 30 00`（十六进制）。

以 $A(T)$ 合成参考 PCM，按扬声器重排后，10 组完整输出的 368,640 个 Q23 声道值逐位一致，其中改标志的 8 组占 294,912 个。反例先变换 Core 再加修正，即 $A(B)+(T-B)$，共 72,239 个值不同，差异只在启用和差的声道对上。

### 跨编码器预测与双单声道尾帧

同时指定 [`--libdcaenc` 和 `--all-clocks`](dts.md#双单声道和终止帧) 后，[Core 对照程序](../../tests/dts_core_reference.py)使用 9 种时钟和 2 种合成滤波器验证两类边界。

- **跨帧预测**。用 libdcaenc v3 将相同的两路码字分别标为直达和和差立体声，交替接入 FFmpeg 编码的预测帧。每条序列在第 4、8 个 AU 切回直达，保留原始 AU。首 480 帧包含不同的合成滤波历史，之后两种输出须与直达对照相同。另从切点冷启动解码，确认第二个窗口仍依赖切点前的预测值。18 条序列覆盖 36 个切点。
- **双单声道**。AMODE 1 各用 14 位、16 位的大端与小端封装，共 72 条。每条编码 10 个窗口后调用结束接口。分别选择 A、B，整段和预卷 10 个 AU 后的末段均与显式送入零窗口的定点参考一致，共核对 811,008 个整段样值，其中尾音占 73,728 个。

FFmpeg 9.1 的裸流解复用将上述最后两个 AU 合成一包，直接解码只交付前 10 个窗口。按原始包界逐 AU 送入 libavcodec 63.24.100 可得到全部 11 个窗口，输出与显式零窗口参考逐值相同。对照程序将原始 AU 分别放入 Matroska 块，用 FFmpeg 的 `-fflags +noparse+nofillin` 保持包界，再与零窗口参考比较。另检查真实尾帧为 `FTYPE=0, SHORT=31`，对照帧为 `FTYPE=1, SHORT=31`。

### 十种 AMODE、独立低频与物理帧长

[声道与时间验证](../../tests/dts_core_layouts.py)使用 [libdcaenc v3](https://gitlab.com/patrakov/dcaenc/-/tree/v3) 的原始输出。九种 Core 时钟各取 [表 5-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=26) 的 AMODE 0 至 9，均带独立 LFE。每条流输入八个 512 帧窗口，结束调用再输出一个完整窗口。各全频通道使用独立双音，LFE 用跨窗口变幅的低频正弦。AMODE 1 分别选择 A 与 B 并保留公共 LFE。AMODE 4 交付 Lt/Rt 两路。AMODE 5、6、7 分别含前中置、后中置或两者。

| 封装 | FILTS | 48 kHz 请求码率（bit/s） | 逻辑字节 / AU | 实际字节 / AU |
| --- | ---: | ---: | ---: | ---: |
| BE16 | 0 | 1,509,000 | 2,012 | 2,012 |
| LE14 | 0 | 1,056,000 | 1,232 | 1,408 |
| BE14 | 1 | 1,440,000 | 1,680 | 1,920 |
| LE16 | 1 | 754,500 | 1,008 | 1,008 |

其他时钟按采样率同比调节请求码率。另有 99 条序列逐 AU 从上述原件中选取相同位置的完整编码包，81 条切换封装、码率和滤波器，18 条在固定 FILTS 下切换 AMODE 2 与 3。全部原件和拼接序列的 SUMF、SUMS 均为 0。

| 输入 | 序列 | 呈现 | 全频逐位相同 | LFE 逐位相同 |
| --- | ---: | ---: | ---: | ---: |
| 连续原件 | 360 | 396 | 4,644,864 | 1,824,768 |
| 完整 AU 拼接 | 99 | 108 | 1,244,160 | 497,664 |

样值按各次呈现累计，含 912,384 个终止窗口样值。C 读取器经 Python 绑定按字节流接收原件，逐 AU 对照编码器返回的实际字节数、源偏移、样本时钟与扬声器身份。拼接组再从 AU 8、4、2、1 起读，各预卷前一个 AU。分别送入目标 AU 的前 9、5、3、2 个字节，复制状态并销毁原读取器。432 次后缀读取的 4,064,256 个声道值全部一致。该组编码关闭 ADPCM，单 AU 预卷覆盖 QMF 与 LFE 的滤波历史。

**全频参考。** 直接编码的声道用 FFmpeg 9.1 逐包定点输出。和差组另外运行[离线程序](../../tests/fixtures/dts_core_pairs.c)，在 [dcadec 0.2.0](https://github.com/foo86/dcadec/blob/v0.2.0/libdcadec/core_decoder.c#L1135-L1150) 的解析与合成之间按 C.3.5 还原 $L=M+S$、$R=M-S$。另一解码上下文保留原版合成后和差处理，其两路输出与 FFmpeg 定点结果逐位相同。下表记录两种顺序的差异。OOA 的两路全频样值均与合成前变换参考一致。

| 输入 | 比较声道值 | 两种次序有差异 | 最大绝对差（Q23） |
| --- | ---: | ---: | ---: |
| 36 条原始 AMODE 3 | 331,776 | 280,162 | 81 |
| 18 条 AMODE 3、2 切换序列 | 165,888 | 113,212 | 4,333,489 |

共 414 个 AMODE 3 窗口，每个窗口均有 M、S 同时非零的子带样点。切回直接编码的 36 处边界上，前一帧滤波尾音仍在延续。前 480 帧的 34,560 个声道值有 34,335 个随处理次序变化，最后 32 帧相同。组内对照使用 dcadec 的定点合成器，与 OOA 的[响应测量](../../third_party/etsi/README.md#dts-core-响应测量)有共同来源。

**低频参考。** 从[编码器写入的子帧](https://gitlab.com/patrakov/dcaenc/-/blob/v3/dcaenc.c#L861-905)读取八个有符号码值和尺度索引，按 [§5.6](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=39) 用 D.1.2 尺度和 0.035 量化步长恢复幅度。沿用 OOA 的 Q25 步长与 Q4 增益约定。每隔 64 个样本放置一个值，再用 D.8 的 512 个系数对整段信号直接卷积。所得结果与 FFmpeg 的标量浮点输出最大相差 1.0625 Q23，与另一组定点低频系数的输出最大相差 161,305 Q23。

复验需要 FFmpeg 9.1、NumPy、Poppler 的 `pdftotext`、启用原生 Core 的共享库和[固定版本的标准 PDF 与 dcadec 源码](../../third_party/etsi/dts-pinned.json)。下例在独立工作目录使用 [libdcaenc 源码包](https://gitlab.com/patrakov/dcaenc/-/archive/v3/dcaenc-v3.tar.gz) 和 dcadec 静态库。两者只用于离线对照。

```sh
work=$(mktemp -d)
tar -xzf "$DCAENC_ARCHIVE" -C "$work"
tar -xzf "$DCADEC_ARCHIVE" -C "$work"
(
  cd "$work/dcaenc-v3"
  touch config.h
  cc -O2 gentables.c -lm -o gentables
  ./gentables > math_tables.c
  cc -O2 -fPIC -shared dcaenc.c math_tables.c -lm -o "$work/libdcaenc.so"
)
decoder="$work/dcadec-0.2.0"
make -C "$decoder" lib -j1
cc -std=c11 -O2 -I"$decoder" tests/fixtures/dts_core_pairs.c "$decoder/libdcadec/libdcadec.a" -lm -o "$work/pairs"
python3 -B tests/dts_core_layouts.py "$OOA_LIBRARY" "$work/libdcaenc.so" "$DTS_PDF" "$work/pairs"
```

### 原生和差 Core 与自写 XBR

[libdcaenc v3](https://gitlab.com/patrakov/dcaenc/-/tree/v3) 可直接写出 AMODE 3。输入为 [`stereo_noise(5120, 2026)`](../../tests/dts_core_reference.py) 的 $M=(L+R)/2$、$S=(L-R)/2$。同一输入分别选 AMODE 2 与 3，按采样率的 30 倍设置码率（bit/s），启用大端 16 位封装，分别选两种合成滤波器。每组保留 10 个 512 样本的原始 AU。两次编码仅 AMODE 有别，SUMF、SUMS 均为零。第三条流按 `2 3 2 3 3 2 2 3 2 3` 选取两次编码的完整 AU。

九种 [Core 时钟](dts.md#原生-dts-hd-hra)共 54 条。除 11.025 kHz 外，另在每个 AU 后附加自写的 ExSS 0，组件掩码为 `0x021`。XBR 为单组双声道，每路子带 0 和 1 采用分配 2、尺度索引 46，按[逐路脉冲](../../tests/dts_xxch_reference_extensions.py)的两倍码值写入两个连续的八样本组。用两个 dcadec 0.2.0 解码上下文分别取 $B$、$T$，逐 AU 验得每路四个非零修正值。

| 输入 | 条数 | 与合成前变换参考逐位相同的 Q23 声道值 |
| --- | ---: | ---: |
| Core，含原始 AU 拼接组 | 54 | 552,960 |
| AMODE 2 加 XBR | 16 | 163,840 |
| AMODE 3 加 XBR | 16 | 163,840 |
| AMODE 2、3 切换加 XBR | 16 | 163,840 |

AMODE 3 加 XBR 的 16 条流中，$A(B)+(T-B)$ 产生 154,536 个不同值。FFmpeg 9.1 的 `+bitexact` 与 dcadec 默认的合成后和差结果相同。表内参考按 C.3.5 在 dcadec 合成前变换，参考合成器与 OOA 的[定点响应测量](../../third_party/etsi/README.md#dts-core-响应测量)有共同来源。独立编码覆盖 Core，扩展层由测试生成。

另取[各时钟的 FFmpeg 5.1 Core](../../tests/dts_core_reference.py)，启用 ADPCM，在八种可用的 ExSS 资产时钟下给五路全频声道附加同一规则的 XBR。比较 dcadec 的连续子带与单 AU 冷启动子带，72 个跨帧边界共 1,338 个预测子带受历史影响。每条流分别预卷 1 至 9 个 AU，所有后缀共 1,105,920 个声道值与 FFmpeg 连续定点解码的对应区间逐位相同。

### 量化残差、和差顺序与双低频

[分析对照程序](../../tests/dts_hra_analysis.py)保留 libdcaenc v3 写出的每个 Core 字节。前置输入为 `stereo_noise(6144, 225)`，分别直接编码 L、R（AMODE 2），或编码 $M=(L+R)/2$、$S=(L-R)/2$（AMODE 3）。两者的 SUMF 和 SUMS 均为零。Core LFE1 使用 43 Hz 正弦。独立的 89 Hz 变幅正弦用同版本编码器编码为单声道，保留声道编码字段与子带数据，按[表 6-22](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=82)放入外置 XXCH 的 LFE2。每条流含 12 个输入窗口和一个用于排空的零输入窗口。

[制样辅助程序](../../tests/fixtures/dts_core_analysis.c)从[编码器](https://gitlab.com/patrakov/dcaenc/-/blob/v3/dcaenc.c#L626-691)读取量化前的分析子带及实际的分配、尺度和量化码。分析值除以 128 得到 Q23 单位的 $U$。码值按 D.1.2 和 D.2.1 反量化得到 $B$。测试程序按 [§6.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=65) 取 $U-B$，每路每带选能容纳 16 个残差的最小尺度，用分配 13 写入十位有符号数，再按[表 6-16](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=70)及 D.2.2 还原为 $E$。XBR、XXCH 及 ExSS 的封装由测试程序生成。由外部编码器直接生成的对照见 [Subwoofa 原生和差与有损扩展](#subwoofa-原生和差与有损扩展)。

设 $A(M,S)=(M+S,M-S)$，直达声道取恒等变换。按 [C.3.5–6](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=208)，参考合成 $F$ 用双精度矩阵 $D_{kn}=\frac14\cos(\pi(k+\frac12)(n+\frac12)/32)$ 直接变换，再用 D.8 的 512 个系数在连续信号上卷积。Core 和 HRA 分别与 $F(A(B))$、$F(A(B+E))$ 对照。比较原始母带时扣除 512 帧编解码延迟。单独比较量化误差时使用 $F(A(U))$，以保留相同的分析和合成滤波响应。

八档 ExSS 资产时钟各验两种 FILTS 和三种 Core 码率（采样率的 8、14、24 倍，单位 bit/s）。共 96 条流、1,248 个 AU，两路前置在每个 AU 均有非零修正。下表按每条流、每个声道分别计算信噪比。

| 对照 | 结果 |
| --- | --- |
| 前置与输入母带，每种解码各 1,179,648 个样值 | Core 15.37–68.95 dB，HRA 69.09–80.71 dB。同一输入逐路提高 3.55–58.87 dB |
| 前置与双精度合成，每种解码各 1,277,952 个样值 | 最低 98.98 dB，最大绝对差 49.08 Q23 以内 |
| 以无量化滤波输出为参考 | HRA 相对 Core 提高 28.97–60.13 dB。48 条 AMODE 3 的逆序对照 $F(A(B)+E)$ 比正确顺序低 26.14–64.08 dB |
| 两路低频与 dcadec 0.2.0 `-b -m` | 全部 1,277,952 个样值逐位相同。LFE2 另与独立单声道解码逐位相同，与 89 Hz 原始信号的信噪比为 66.83–101.08 dB |
| C 读取器的预卷与复制 | 每条从 AU 7 起读，预卷前一 AU，送入八字节后复制并销毁原实例。四路共 1,179,648 个样值和完整解码对应区间逐位相同 |

AMODE 2 的前置与 dcadec 定点结果逐位相同。[dcadec 0.2.0 的和差分支](https://github.com/foo86/dcadec/blob/v0.2.0/libdcadec/core_decoder.c#L1135-L1150)在 XXCH 存在时跳过矩阵。AMODE 3 的前置有 619,753 / 638,976 个样值与 OOA 不同，dcadec 相对 $F(B+E)$ 的信噪比为 95.96–97.14 dB。此处左右声道的参考采用原始母带和独立合成。低频对照中，OOA 的 LFE1 定点响应测量也源自 dcadec。

在上文[十种 AMODE 的制样环境](#十种-amode独立低频与物理帧长)中复验。辅助程序仅链接离线编码器。解码工具和共享库需启用原生 HRA。

```sh
encoder="$work/dcaenc-v3"
cc -O2 -fPIC -shared -I"$encoder" "$encoder/dcaenc.c" "$encoder/math_tables.c" \
    tests/fixtures/dts_core_analysis.c -lm -o "$work/libanalysis.so"
make -C "$decoder" dcadec -j1
python3 -B tests/dts_hra_analysis.py "$OOA_BUILD/ooa_streams" "$OOA_LIBRARY" \
    "$work/libanalysis.so" "$decoder/dcadec" "$DTS_PDF"
```

### XXCH 拆组与 X96 顺序

[表 6-3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=54)逐组给出 X96 的字节数与声道数。[XXCH 组头](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=83)另有扬声器位置掩码。OOA 沿用[解码声道重映射的顺序](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=108)，先按组号、再按组内声道顺序排列全频输入，按 X96 各组路数依次分配。X96 和 XXCH 的组边界可以不同。例如 5.1 Core 后依次传 Rsr、Lsr 两组，X96 采用 3+4 分组时，第二组依次为 Lss、Rss、Rsr、Lsr。联合编码按传输顺序找源，跨 AU 预测历史跟随扬声器。

[分组对照](../../tests/dts_xxch_reference_extensions.py)让七路全频信号在六个间隙中取零至三个分界，共 42 种。每条流有四个 AU，后环绕每个 AU 交换传输顺序，子带 32 跨 AU 预测。44.1 和 48 kHz Core 各取内嵌或外置 XXCH，分别启用和省略低带 XBR。336 条流的 11,010,048 个声道样值与 FFmpeg 9.1 解码的等价合组输入逐位一致，包含独立 LFE。FFmpeg 对这批拆组流每条交付 4,096 帧、六路兼容声道。此对照验证 OOA 的顺序约定，厂商拆组码流仍待核对。

### 一至四组 XXCH 与多级逆下混

[§6.5.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=79)允许每帧最多四个 XXCH 组。[表 6-23](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=83)逐组指定路数、扬声器位置与折入前面各组的矩阵。内嵌于 Core 的 XXCH 合计至多八路，包含单独插值的 LFE1。组内按掩码从低位到高位编码，组间可以交错。例如第一组 Lsr、Lss，第二组 Rsr、Rss。两组各自的两路在合并掩码中都相隔一位。解码器按传输顺序读取联合源、XBR 与 X96，按扬声器保留预测和滤波历史，合成后依次撤销各组的下混。

[逐路脉冲对照](../../tests/dts_xxch_reference_extensions.py)让四个连续 AU 分别携带一、二、三、四个 XXCH 组。各路脉冲具有不同的到达时间。参考以 FFmpeg 9.1 的 `-flags +bitexact` 分别解码等效单声道信号，LFE1 取带相同低频码字的 5.1 解码结果。采样率为 48 和 96 kHz，每 AU 分别为 512 和 1,024 帧。

| 信号与控制 | 流数 | 与分路参考逐位一致的声道样值 |
| --- | ---: | ---: |
| 三路前置与 LFE1，XXCH 扩展四路环绕。内嵌或外置，分别带 XXCH、XXCH 加 XBR、XXCH 加 X96、三者并用 | 8 | 196,608 |
| 单声道 Core 加七路 XXCH，子带 0 跨 AU 预测，倍频时子带 32 也跨 AU 预测 | 2 | 49,152 |

7.1 信号逐 AU 切换 SUMF。参考在单声道编码前将 $M,S$ 还原为 $M+S,M-S$，XBR 只加到 Core 子流携带的全频声道。合成后左前声道减去 $L_{sr}-R_{sr}+L_{ss}-R_{ss}$，每一组的末路再减去下一组所有输入之和。八路全频信号的首个 AU 将全部七路扩展放在一组，输出按 FC、BC、Lss、Rss、Lsr、Rsr、FLC、FRC 核对。

**连续分组对照。** 按 Lsr、Rsr、Lss、Rss 的顺序为四路分配组号。组数从一递增至四，每个组号至少出现一次，组号元组按字典序排列。以 `surround_unit` 将全部 75 种分组依次写入八条 7.1 流，每种分组持续一个 AU。取尺度索引 46 的脉冲值 144,544 Q23，将残差加入传输声道后，对各带还原和差，用[双精度余弦变换和连续 FIR 卷积](../../tests/dts_xxch_quantized.py)合成并执行逆下混。七路全频共 3,225,600 个样值，逐流逐路最低信噪比 91.46 dB。LFE1 的 460,800 个样值与 FFmpeg 对照逐位一致。宿主按 AU 输入和按 71 字节分块输入的起始样本、采样率、声道身份与 PCM 均相同。第 46 个 AU 结束时克隆解码器，余下 29 个 AU 的 1,425,408 个样值与连续输出逐位一致。

表中两项的复验命令为 `python3 -B tests/dts_xxch_reference_extensions.py "$OOA_BUILD/ooa_streams" --ffmpeg ffmpeg`。分组、矩阵、和差切换和扩展码字由测试指定。FFmpeg 对照解码各路的独立编码，定点滤波与 OOA 的响应测量有共同来源。厂商编码器生成的多组 XXCH 仍待交叉验证。

### 外置 XXCH 的 12 至 25 路声道床

[§4.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=21)区分 Core 内的声道扩展与独立扩展子流。[§6.5.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=79)允许 XXCH 增加至多 32 路。OOA 按[表 6-22](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=82)与[表 7-10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=108)共有的 25 个位置绑定声道。使用全部位置时，Core 提供 C、L、R、Ls、Rs 和 LFE1，扩展提供其余 19 路，含 LFE2。每组最多八路，后组可折入此前任一组的声道。

[分路对照](../../tests/dts_xxch_reference_extensions.py)生成 12、16 和 25 路信号，每种各取 48 和 96 kHz，每条流四个 AU。按顺序切换直通、SUMF、SUMS 和两对和差。每个多声道 XXCH 组的末路用 JOINX 复制首路的第 2 带，首组末路折入前左，其余组的末路折入上一组末路。XBR 修正 Core，96 kHz 另按独立分组传输 X96。参考值先把每路最终子带单独编码，再经 FFmpeg 9.1 定点解码，LFE1 取带相同低频码字的 5.1 参考。合成后按单位增益逐组扣除折入信号。共 325,632 个声道样值逐位相同。

另用 FFmpeg 9.1 的 DCA 编码器制作 44.1、48 kHz 的 5.1 主组和独立扩展声道。12、16、25 路三种组合的扩展分组依次为 2+2+2、5+5 和 5+5+5+4。保留编码器写入的分配、比例、预测和样本码字，按 XXCH 语法重封装并逐 AU 轮换组序。这六条流的 SUMF、SUMS、JOINX 均为零。按扬声器身份与各组原始码流的定点解码比较，72 个 AU 的 651,264 个样值和每条流预卷五个 AU 后的 379,904 个样值分别逐位相同。

[文件对照](../../tests/dts_hra_container.py)将 48 和 96 kHz 的 12 路流写为普通与分片 MP4，核对 7.1.4 渲染和跨编辑区间的重复定位。另以 C 接口分块读取 48 和 96 kHz 的六条流，在第二个 AU 后克隆解码器，将具名扬声器按相反顺序接入[自定义输出](dts.md#xxch-扬声器位置)。源信号和交织输出各 325,632 个声道样值与原始导出逐位相同。分组与和差标志由测试指定。厂商 HRA 编码器与硬件输出仍待核对。

### XXCH 联合编码与跨帧预测

[离线制样器](../../tests/fixtures/dts_subband_reference.rs)调用 [OxideAV b37b11b](https://github.com/OxideAV/oxideav-dts/tree/b37b11bde808704684e4740bc9269e772f6e40c2) 将两对自写信号分别编码为立体声 Core。每条 18 个 AU，首个输入窗口为静音。每对信号的两路分别激励低频，高频共用连续与间歇正弦，增益不同。A 对为 384 kb/s，B 对为 128 或 192 kb/s。44.1、48 kHz 各用两种 FILTS，尺度编码分别选线性或允许 Huffman。B 对编码两遍，一遍独立编码，一遍从子带 15 起允许右路联合编码。另按“联合、独立、联合”循环从两遍的对应位置取完整 AU。

**预测历史。** [测试程序](../../tests/dts_xxch_quantized.py)通过 OxideAV 读取反量化值和 D.10 码本，再按 [C.3.3–4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=207) 实施四阶预测和联合复制。在 16 条交替流中，395 次预测用到上一 AU 联合编码的子带。OOA 和 FFmpeg 9.1 定点输出逐位一致，按复制后更新历史的模型逐路测得 99.18 dB 以上。FFmpeg 与 OOA 的 [D.10 响应测量](../../third_party/etsi/README.md#dts-core-响应测量)同源。[OxideAV](https://github.com/OxideAV/oxideav-dts/blob/b37b11bde808704684e4740bc9269e772f6e40c2/src/audio_array.rs#L812-L818) 在[联合复制前](https://github.com/OxideAV/oxideav-dts/blob/b37b11bde808704684e4740bc9269e772f6e40c2/src/subframe_pcm.rs#L627-L652)更新历史，按该模型测得 112.90 dB 以上。右路互换模型时为 21.88–25.62 dB。交替顺序由测试指定。

**分组与矩阵。** 保留编码器的选择器、预测、量化、联合增益和样本码字，按[表 6-23 至 6-25](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=83)写入内嵌或外置 XXCH。输出顺序为 FL、FR、Lsr、Rsr。B 对合组时选 `local`。跨组时选 `dca`，分别测试 Lsr 引用 Rsr、Rsr 引用 Lsr、Lsr 引用 Core 末路。传输顺序始终把被引用的声道放在前面。独立编码区间还会换序或并组。每三个 AU 的首个直通，后两个应用逆下混。拆组时，第二组同时折入前置与第一组。

X96 按[表 6-4 至 6-10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=55)写入预测、向量量化和标量脉冲。四路按传输顺序轮换全部八种分组，最高编码子带在 31 至 63 之间变化。定点参考用 FFmpeg 分别解码两对原始声道，倍频时各带对应的双声道 X96，再对四路应用 Q16、Q15 逆下混。双精度参考以 $D_{kn}=\sqrt{2/N}\cos(\pi(k+1/2)(n+1/2)/N)$ 直接变换，再对连续的 16 个块按 D.8 或 D.9 卷积。

| AMODE 2 | 流数 | 与定点参考一致的声道样值 | 对双精度参考的最低信噪比 |
| --- | ---: | ---: | ---: |
| 32 带 | 384 | 14,155,776 | 97.55 dB |
| 64 带 | 384 | 28,311,552 | 95.89 dB |

**受控和差。** 对 16 条交替流，另将 A 左路与 B 左路作为 $M,S$，由测试写入 AMODE 3。两种载体和两种合成带数共 64 条。Lsr 联合引用 $S$ 时，信噪比至少 96.88 dB。假设引用还原后的 $M-S$，信噪比降至 8.82–11.23 dB。带 X96 时，前置两路对 64 带一起还原和差的参考至少 97.96 dB。先还原低带和差，再把高带加入前置，保持后路与逆下混不变，结果为 38.11–45.02 dB。

共 832 条流。内嵌 XXCH 预卷 7 个 AU，外置预卷 13 个 AU，20,447,232 个后缀样值与连续解码逐位一致。以上数据衡量解码器与参考模型的一致性。外部编码器提供 Core 码字，XXCH、X96、矩阵和和差组合由测试生成。独立 HRA 编码器实际采用的低带联合编码跨组编号仍待核对。

复验使用 Rust 2024、NumPy、FFmpeg 9.1、Poppler 的 `pdftotext` 和上述固定版本的标准 PDF。`oxide` 指向固定提交的本地源码。OxideAV 采用 [MIT 许可](https://github.com/OxideAV/oxideav-dts/blob/b37b11bde808704684e4740bc9269e772f6e40c2/LICENSE)，仅链接离线制样器。

```sh
rustc --edition=2024 --crate-type=rlib --crate-name oxideav_dts -O \
    "$oxide/src/lib.rs" -o "$work/liboxideav_dts.rlib"
rustc --edition=2024 -O tests/fixtures/dts_subband_reference.rs \
    --extern oxideav_dts="$work/liboxideav_dts.rlib" -o "$work/dts_subband_reference"
python3 -B tests/dts_xxch_quantized.py "$OOA_BUILD/ooa_streams" "$work/dts_subband_reference" "$DTS_PDF"
```

### 三对联合编码与九档采样率

[逐声道对照](../../tests/dts_joint_pairs.py)使用上节的 OxideAV 制样器。九档 Core 采样率各取两种 FILTS 和 AMODE 2、8、9。每条流连续编码 18 个 512 帧窗口，允许从子带 15 起联合编码。四路和五路的码率在 8–12、16–24、32–48 kHz 分别取 96、192、384 kb/s，立体声取其一半。前置、环绕、后环绕三对信号分别从第 2、6、10 个窗口起改用低频单音，各持续七个窗口，序号从零算起。编码器按[实际编码的带宽选择 JOINX](https://github.com/OxideAV/oxideav-dts/blob/b37b11bde808704684e4740bc9269e772f6e40c2/src/encoder.rs#L1549-L1559)。

**外部原件。** 54 条 Core 共 972 个 AU，使用 22,705 次 ADPCM 预测。FILTS 为 0 时，18 条四路或五路流均出现前置和环绕同时联合编码、仅前置、仅环绕、两对均独立四种状态。FILTS 为 1 时，两对始终联合编码。连同立体声原件，按 AU 和声道对累计，联合编码命中 1,350 次。[离线参考](../../tests/fixtures/dts_core_pairs.c)在 dcadec 0.2.0 解出联合信号后逐带计数，每次均有非零值，合计 136,172 个。全部原件的 1,824,768 个 PCM 声道样值与 dcadec 和 FFmpeg 9.1 定点输出逐位相同。

**受控扩展。** 在四路和五路原件副本上按十六进制掩码 `00 20 30 10 30 00` 循环设置 SUMF 与 SUMS。参考在合成前按 [C.3.5](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=208) 还原两对信号。ES 将独立立体声原件的第一路码字放入 XCh，按 Q15 系数 23170 从两个环绕声道扣除后中置。XXCH 将两路码字分置于两个单声道组，分别以 Lsr 或 Rsr 为第一组。第二组保留立体声原件的 JOINX 和增益。X96 用自写高带激励，按传输顺序拆成一至四组。各路参考在原始 Core 分组下分别解码，再按扬声器身份组合。

| 受控输入 | 流数 | 逐位相同的声道样值 |
| --- | ---: | ---: |
| 四路、五路 Core | 36 | 1,492,992 |
| 六路 ES | 18 | 995,328 |
| 88.2、96 kHz 的 96/24 | 8 | 663,552 |
| 32 带 HRA | 136 | 8,146,944 |
| 64 带 HRA | 32 | 3,833,856 |

四路和五路受控 Core 与原版 OxideAV 解码的逐声道信噪比至少为 92.77 dB，与原版 FFmpeg 定点输出有 926,499 个值不同。

HRA 使用内嵌和外置 XXCH，11.025 kHz 仅用内嵌。3,024 个 AU 中有 2,520 个按 `--joint-coding dca` 跨组复制低带信号，其中 1,848 个同时有前置和环绕联合编码，588 个还同时开启 SUMF 与 SUMS。兼容入口 `dts` 预卷七个 AU 后又核对了 7,321,600 个后缀样值。

**编码器边界。** [OxideAV](https://github.com/OxideAV/oxideav-dts/blob/b37b11bde808704684e4740bc9269e772f6e40c2/src/encoder.rs#L2024-L2025)、[FFmpeg](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dcaenc.c#L1094-L1098)、[libdcaenc](https://gitlab.com/patrakov/dcaenc/-/blob/v3/dcaenc.c#L767-771)、[harlettizer](https://github.com/harletty/harlettizer/blob/950031efb9947a265a89a97a26a9d54f9e2d718e/crates/hz-dca/src/encoder.rs#L668-L669) 和 [Subwoofa](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/encoder/pack.rs#L105-L106) 的这些版本均将 SUMF、SUMS 写为零。此次观察到的编码器自主切换限于 Core 的 JOINX。和差标志与跨组映射由测试指定，厂商 HRA 编码器的选择仍待核对。

复验沿用上节的制样器和[定点参考程序](#十种-amode独立低频与物理帧长)。

```sh
python3 -B tests/dts_joint_pairs.py "$OOA_BUILD/ooa_streams" "$work/dts_subband_reference" "$work/pairs" "$DTS_PDF"
```

### 原生和差 Core 与 HRA、MA

[独立对照程序](../../tests/dts_pairs_hd.py)使用 libdcaenc v3 编码 `stereo_noise(4096, 1409)` 的和、差，各乘二分之一。AMODE 2 和 3 的输出逐字节核对，两次编码仅模式位有别。另按 `3 2 2 3 3 2 2 3 3` 从两者选取完整 AU。码率为采样率的 24 倍，单位 bit/s。每条流的九个 AU 保留全部 Core 字节，最后一个窗口送入全零以排出滤波尾音。各时钟均验证两种 FILTS。ExSS 目录和扩展信号由测试程序写入。

**HRA。** 44.1 和 48 kHz 的两路 Core 增加 Lsr、Rsr，X96 将四路合为一组。后环绕在低带使用独立脉冲，另以四路各自的脉冲激励子带 32，逐 AU 开启 ADPCM。[离线参考](../../tests/fixtures/dts_core_pairs.c)检查 dcadec 解出的四路高带每个 AU 都有信号，再对 AMODE 3 的前置子带按 C.3.5 做和差变换并调用定点合成器。未修改的 dcadec 和 FFmpeg 9.1 对合组 XXCH 都保留原编码的前置两路，两者的合组输出逐样本一致。

| 四声道对照 | 与合成前和差参考相同的声道样值 |
| --- | ---: |
| 12 条 XXCH 合组流 | 442,368 |
| 相同信号拆成两个 XXCH 组，逐 AU 交换顺序 | 442,368 |
| 拆组流预卷 3 个 AU 后的 6 个 AU | 294,912 |

在 12 条合组流上，合成前和差参考与原版 FFmpeg 的前置声道有 124,960 个值不同，均来自 AMODE 3 和切换组。两个后环绕声道均逐位一致。

**MA。** XLL 左右两路均传非零残差，采用 24 位线性码，每 AU 两段。母带在开头保留 512 帧编码延迟。以 [dcadec 0.2.0 的定点 Core 合成](https://github.com/foo86/dcadec/blob/v0.2.0/libdcadec/core_decoder.c#L1135-L1150)为参考，AMODE 3 在合成后恢复左右两路。每路用母带减去这份参考得到残差。32、44.1、48 kHz 三档原速之外，48 kHz Core 另验 96 kHz XLL，母带在相邻样值之间插入均值，预测使用 64 带合成。

| 输入 | 整段与母带逐位一致 | XLL 跨包与预期逐位一致 | FFmpeg 9.1 整段偏离母带 |
| --- | ---: | ---: | ---: |
| 8 条 AMODE 2 | 92,160 | 88,064 | 0 |
| 8 条 AMODE 3 | 92,160 | 88,064 | 88,480 |
| 8 条切换组 | 92,160 | 88,064 | 47,520 |

整段比较中，OOA 和原版 `dcadec -b` 各自还原母带的全部 276,480 个值。FFmpeg 9.1 的结果等于 AMODE 2 对照的合成值加上同一残差。若将 HRA 的合成前和差用作预测，另有 143,011 个值偏离母带。跨包测试把每个后续 XLL 帧的前四字节提前一个 AU 传输，原速时首个 AU 对照合成前和差的兼容输出，倍频时先预卷一个 AU。其余窗口直接与母带比较。该组残差按 dcadec 的预测约定制作，商业编码器的选择仍待核实。

在上文[十种 AMODE 的制样环境](#十种-amode独立低频与物理帧长)编译更新后的 `pairs`，并使用同一版本的 dcadec 命令行工具。以下命令分别运行 XXCH 分组和独立和差对照。

```sh
make -C "$decoder" dcadec -j1
python3 -B tests/dts_xxch_reference_extensions.py "$OOA_BUILD/ooa_streams" --ffmpeg ffmpeg
python3 -B tests/dts_pairs_hd.py "$OOA_BUILD/ooa_streams" "$work/libdcaenc.so" "$work/pairs" "$decoder/dcadec"
```

### 逐帧和差与滤波历史

在 44.1 和 48 kHz 上使用 5.1 声床，总码率分别为采样率的 16、24 和 30 倍，单位 bit/s，分别开关 ADPCM。保留原 Core，另行添加自制 XBR，或调整帧长和扩展头后添加 XCh。12 组 XBR 的 368,640 个值与 FFmpeg 定点输出相同。24 组 XCh 后再添加 XBR 的 860,160 个值也相同。独立编码的范围限于 Core。

在上述信号的副本上逐 AU 设置 SUMF 和 SUMS。合成器跨帧保留历史，直接对输出 PCM 分帧做和差会同时改变前一帧延续的响应。独立估算使用 FFmpeg 解码前 $k$ 帧并补无预测、零修正的同配置静音至第十帧，得到全长响应 $F_k$。令 $A_k$ 为第 $k$ 帧的声道变换，以

$$
\sum_{k=1}^{10} A_k(F_k - F_{k-1})
$$

估计先变换、后合成的 PCM。含后中置折叠时另加 PCMR 开关的控制差。定点舍入限制此估算的精度。72 组的前置和环绕四路共 1,474,560 个样值，峰值绝对差 84 Q23，逐声道信噪比最低 109.25 dB。对 12 组含 XBR 的信号，$A(T)$ 各路峰差为 36–84 Q23，$A(B)+(T-B)$ 为 646–1,551 Q23。下节另验独立编码器生成的 AMODE 3 与非零扩展。

### Subwoofa 原生和差与有损扩展

[离线驱动](../../tests/fixtures/dts_subwoofa.rs)调用 [Subwoofa f87f512](https://github.com/callumcomplains/subwoofa/tree/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts) 的 Rust 接口。对两路自写正弦和噪声，先将 Q23 输入取为偶数，再计算 $M=(L+R)/2$ 和 $S=(L-R)/2$。把相同的 $M,S$ 分别送入 AMODE 2 和 3。[编码器](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/encoder/pack.rs#L60-L106)写入模式和扩展标志。[逐 AU 对照](../../tests/dts_subwoofa.py)确认每对原件只相差一个 AMODE 位，SUMF 与 SUMS 均为零。

- [XBR](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/hra/stage.rs)用编码器的分析值减去 Core 重建值，分别选双声道一组和单声道两组。Core 用 32、44.1、48 kHz，码率取采样率的 8 或 16 倍，单位 bit/s。带 XBR 的立体声总码率设为 2,500 kb/s。
- [XXCH](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/encoder/extension_pack.rs#L13-L31)增加 Lsr、Rsr 两路独立正弦。驱动指定掩码与字节预算，同时带 XBR 时按[上游的固定槽位约定](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/native_xxch.rs#L264-L282)在 XBR 尾部填充至预算，再调用[上游 ExSS 写入器](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/container/exss.rs#L149-L170)。布局、扩展组合和前置和差由驱动选择，音频分析、量化、码字和各层头部由外部库生成。
- [X96](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/dts96.rs)输入为 88.2 或 96 kHz，另在左右声道加入 29,117 和 31,791 Hz 正弦。内嵌 X96 的 Core 子流分别为 1,411.2 和 1,509 kb/s。每个 Core 块给 X96 分配 50 字节。另用 `set_hra` 同时编码 XBR。

每组分别取 16、32 个 Core 块。每条输入 24 个窗口，X96 编码器另交付一个排空 AU。下表计 AMODE 3。[定点参考](../../tests/fixtures/dts_core_pairs.c)先用 dcadec 0.2.0 解码各层，在合成前按 [C.3.5](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=208)还原左右。活动窗口要求两路 M、S 同时有非零子带值。若有 XBR，须在两路都观测到修正前后的子带差异。若有 X96，须在两路的子带 32–63 都观测到非零样点。若有 XXCH，须在两路后环绕都有非零 PCM。

| 扩展 | 流数 | 活动窗口 / 总 AU | 与合成前和差参考逐位一致的声道样值 |
| --- | ---: | ---: | ---: |
| XBR 单组、双组 | 24 | 576 / 576 | 884,736 |
| XXCH | 12 | 288 / 288 | 884,736 |
| XXCH 与 XBR | 12 | 288 / 288 | 884,736 |
| X96 | 4 | 96 / 100 | 307,200 |
| X96 与 XBR | 4 | 96 / 100 | 307,200 |
| 合计 | 56 | 1,344 / 1,352 | 3,268,608 |

预卷 7 个 AU 后，2,322,432 个后缀样值与连续解码一致。56 条 AMODE 2 对照的 3,268,608 个值与原版 FFmpeg 9.1 定点输出一致。原版 FFmpeg 和 dcadec 的 AMODE 3 前置也彼此相同。带 XXCH 时两者保留 M、S，共 875,110 / 884,736 个前置样值与 OOA 不同，峰差 2,487,075 Q23。其余流在合成后处理和差，1,328,198 / 1,499,136 个值不同，峰差 185 Q23。

**对照原始母带。** 32 带路径按编码器返回的 480 帧延迟对齐。X96 编码器已在分析时补偿延迟。首尾各排除 2,048 帧。36 条仅在 32 带上应用 XBR 的流，前置各路信噪比从 22.87–48.70 dB 提升至 68.09–76.04 dB，逐路提高 19.49–53.17 dB。若先做和差再把修正加入左右声道，只有 18.86–51.67 dB。后环绕各路为 66.45–78.07 dB。X96 的两路高频投影为输入幅度的 100.07%–100.50%。

在 X96 与 XBR 同时启用时，上半带的有损量化也影响对母带的误差。令 $D$ 为 AMODE 2 下启用 XBR 前后的 PCM 差，$P$ 为 AMODE 3 下只启用 X96 的输出。将 $P+(D_M+D_S,D_M-D_S)$ 和 $P+D$ 分别与完整输出比较，前者逐路高 23.13–34.02 dB。两项估算都包含定点滤波的舍入差。

**完整文件。** 另用同一提交的命令行编码器 `--engine native` 直接读取每声道一份 24 位 WAV。测试期间清空该子进程的程序搜索路径。27 份 HRA 文件覆盖 5.1、离散 6.1 和七种 7.1 布局。48 kHz 用 2,046 和 4,000 kb/s，96 kHz 用 4,224 kb/s。完整文件与提取的 STRMDATA 共核对 6,994,944 个值，按扬声器重排后与 FFmpeg 定点输出逐位一致。另有 5.1 的 96/24 全部 294,912 个值和离散 ES 的 144,384 个全频值相同。ES 的 24,064 个 LFE 样值采用 D.8，和定点参考峰差 83,087 Q23，和标量浮点参考峰差 1.0625 Q23。53 Hz 的 LFE 投影在 HRA 中约为输入的 1.17 倍，见[低频滤波差异](#hra-低频插值对照)。

将 48 kHz 的逐帧变相探针与 96 kHz 的整周期探针对调时，29 项中 27 项生成文件并通过。两项 `7.1-height-side` 在[上游 XXCH 编码阶段](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/encoder/extension_pack.rs#L44-L90)超出预算，48 kHz 的 4,000 kb/s 为 1,141 / 1,140 字节，96 kHz 的 4,224 kb/s 为 513 / 512 字节。两项均未进入 OOA 解码。该布局的 22 位扬声器掩码需要 [13 字节的帧头](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/encoder/extension_pack.rs#L209-L224)，码率搜索为帧头预留 88 位，另有 8 位余量。

上述结果验证了调用方指定的 AMODE 3 和有损扩展，以及命令行编码的离散声道文件。该版本[固定关闭 JOINX](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/encoder/pack.rs#L118-L130)。编码器自主选择和差的行为、SUMF/SUMS、低带联合编码跨组编号和商业编码器输出仍待独立核对。

**复验。** Subwoofa 采用 [GPL-3.0-or-later](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/Cargo.toml#L5-L9)。在单独工作目录编译外部程序，OOA 与 SDK 均不链接该编码器。使用 Rust 1.100.1、NumPy、FFmpeg 9.1 和上文的 [dcadec 0.2.0](#十种-amode独立低频与物理帧长)。`subwoofa` 指向本地 Git 源码，`work` 为独立临时目录，`decoder` 指向已构建静态库的 dcadec 目录。

```sh
mkdir -p "$work/source"
git -C "$subwoofa" archive f87f512b73fec9cb81198f9ec4ac057280474fd1 \
    Cargo.toml Cargo.lock LICENSE crates app/src-tauri/Cargo.toml app/src-tauri/src | tar -x -C "$work/source"
mkdir -p "$work/source/crates/sw-codec-dts/examples"
cp tests/fixtures/dts_subwoofa.rs "$work/source/crates/sw-codec-dts/examples/"
export CARGO_TARGET_DIR="$work/build"
cargo build --release -j1 --locked --manifest-path "$work/source/Cargo.toml" -p sw-codec-dts --example dts_subwoofa
cargo build --release -j1 --locked --manifest-path "$work/source/Cargo.toml" -p sw-cli
cc -std=c11 -O2 -I"$decoder" tests/fixtures/dts_core_pairs.c "$decoder/libdcadec/libdcadec.a" -lm -o "$work/pairs"
python3 -B tests/dts_subwoofa.py "$OOA_BUILD/ooa_streams" \
    "$work/build/release/examples/dts_subwoofa" "$work/pairs" --cli "$work/build/release/subwoofa"
```

### 7.1 逆下混与两对和差

[矩阵对照](../../tests/dts_xxch_mix.py)用上节的命令行编码器生成 147 份 HRA 原件。两种布局均以 Lsr、Rsr 为扩展，兼容环绕分别映射到 Ls、Rs 或 Lss、Rss。每个原始 AU 的 AMODE 为 9，SUMF 和 SUMS 均为零。3,293 个 AU 的 17,027,072 个声道样值按扬声器重排后与 FFmpeg 9.1 定点结果逐位一致。

- **六路下混目标**。51 份 48 kHz、3,840 kb/s 原件用 31 Hz、73 Hz 激励两个后环绕，同时折入主声道和 LFE1。遍历 0 至 40 dB 的 51 档主衰减，两行矩阵共使用 0 至 60 dB 的全部 61 档正增益。按[表 6-23](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=83)的位序，LFE1 在 Ls、Rs 后面，在 Lss、Rss 前面。逐 AU 核对 dcadec 读出的 Q16 逆缩放、每个 Q15 系数与 dB 输入，包含 D.11 的等功率行。两种布局共 3,133,440 个样值与 dcadec 定点输出逐位一致。
- **五路下混目标**。另 96 份原件将后环绕分别折入 L、R、C 和两路环绕。主衰减取 0、4.5、12、40 dB。48 kHz 分别用 1,920 kb/s 的 XXCH 和 3,840 kb/s 的 XXCH 加 XBR。96 kHz 用 4,224 kb/s 的 XXCH 加 X96，每个全频声道另含 27–32.25 kHz 的探针。对每条流的前置和环绕四路分别核对 XBR 造成的子带变化及 X96 高 32 带的非零样点。

**可逆的和差输入。** 设物理声道对为 $X$，主增益为 $p$，两路后环绕按对应系数折入的信号为 $E$，$A(L,R)=(L+R,L-R)$。[外部编码器](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/dca/native_xxch.rs#L316-L352)对输入 $U$ 编码 $pU+E$。要编码折入后的和差，传入

$$
U=\frac{A(pX+E)/2-E}{p}.
$$

24 份直达对照使用 $U=X$。其余 72 份分别对前置、环绕或两对同时预处理。在这些原件的副本上仅设置相应 SUMF、SUMS 位。[合成前参考](../../tests/fixtures/dts_core_pairs.c)在 dcadec 解出扩展子带后按 [C.3.5](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=208)还原声道对，再由原版定点合成器和逆下混输出。对照的 3,473,408 个直达样值、10,420,224 个受控样值均逐位一致。

按 AUPR-HDR 延迟对齐母带，取 250 ms 信号的中间 125 ms。七路全频信噪比在前三级衰减下最低 65.55 dB，在 40 dB 下最低 49.68 dB。反例对已经逆下混的直达解码结果再做和差，目标声道仅为 −11.09 至 12.63 dB。另有六条序列逐 AU 切换缩放、矩阵与和差标志，共 868,352 个样值与连续参考逐位一致。预卷七个 AU 后又核对 638,976 个后缀样值。切换序列验证逐帧应用 XXCH 逆矩阵的行为。独立编码器自主启用 SUMF、SUMS 的案例仍待核对。

使用上节编译的工具复验。

```sh
python3 -B tests/dts_xxch_mix.py "$OOA_BUILD/ooa_streams" "$work/build/release/subwoofa" "$work/pairs"
```

### XLL 存储位宽和跨包对照

[独立测试](../../tests/dts_xll_subwoofa.py)通过同一 Rust 驱动调用 `XllEncoder`。每条输入包含 14 帧互不相同的声道斜坡和错位脉冲，分别按 DTS 掩码顺序编码、按扬声器顺序核对。ExSS 采用一帧一包、提前 4 字节传输同步字、跨帧预取三种打包方式。每组从头解码，再分别预卷 1、4、7、12 个 AU 重读后缀。

[表 8-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=126)根据存储位宽选择分配码长度。有效精度决定归一化满幅。20 位源可以直接写入 20 位字，也能写入 24 位字。两种输入使用相同的 5 位分配码。主床和外部矩阵输入的有效精度至少为 16 位，上限为存储位宽和 ExSS 声明精度中的较小值。

| 编码方式 | 采样率 | 输入数 | 打包组合 | 整段逐值相等 |
| --- | --- | ---: | ---: | ---: |
| 固定版本原始编码 | 8、12、16、22.05、24、32、44.1、48、64、88.2、96 kHz | 99 | 297 | 11,354,112 |
| 固定上频带历史位宽 | 128、176.4、192 kHz | 27 | 81 | 12,386,304 |

各档采样率均覆盖 2、6、8 路及 16、20、24 位字。两行分别计数，后缀重读另行核对。三档双频带输入的[原编码器](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/lossless/xll/write.rs#L236-L256)按历史样本峰值压缩位宽。[§8.5.2.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=143)要求固定 32 位。原始 27 条流均在第一帧报告 `invalid_dts_xll_history_width`。第二行在外部编码器的独立副本里只将 `write_decimator_history` 的 `nbits` 设为 `32u32`，由编码器重新生成各段和目录。

用前节的驱动复测单频带。双频带复测另用同一构建方法编译固定历史位宽的独立副本，以下以 `$wide_driver` 指定其路径。

```sh
python3 -B tests/dts_xll_subwoofa.py "$OOA_BUILD/ooa_streams" "$work/build/release/examples/dts_subwoofa"
python3 -B tests/dts_xll_subwoofa.py "$OOA_BUILD/ooa_streams" "$wide_driver" --two-band
```

## 复验

按 [DTS 独立制样命令](dts.md#复验)使用指定版本的编码器重新生成 `$work/vectors`。原生对照需要启用 [DTS Core 与 VQ](../../third_party/etsi/README.md#dts-core-响应测量)。文件跳转还需带文件输入和扬声器渲染的 `ooa`。`dts_reference.py` 使用当前构建的通用 DTS 接口，`--library` 指向对应平台的共享库，`--cli` 启用 QuickTime 对照。以下命令从仓库根目录运行，以 macOS 为例。

```sh
python3 -B tests/dts_core_reference.py build-core/ooa_streams --all-clocks
python3 -B tools/verify_dts_pcm.py build-core/ooa_streams "$work/vectors"
python3 -B tools/verify_dts_pcm.py build-full/ooa_streams "$work/vectors" --cli build-full/ooa
python3 -B tests/dts_reference.py build-full/ooa_streams "$work/vectors" --library build-full/libooa.dylib --cli build-full/ooa
python3 -B tests/dts_corpus.py build-core/ooa_streams /path/to/dcadec-samples --native --ffmpeg ffmpeg
python3 -B tests/dts_corpus.py build-full/ooa_streams /path/to/dcadec-samples --cli build-full/ooa --ffmpeg ffmpeg
```
