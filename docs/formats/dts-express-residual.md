# DTS Express 残差层的零前瞻

[Subwoofa 的原生编码器](https://github.com/callumcomplains/subwoofa/tree/f87f512b73fec9cb81198f9ec4ac057280474fd1)在部分 LBR 残差块的有效字段对齐到字节后，再附加三个零字节。这一写法会影响后续空间信息和子带编号的判定。[读取器](../../src/dts/lbr_residual.cpp)在以下两个边界识别该写法，要求剩余 24 至 31 位全部为零。

- **Grid1 的完整立体声像之后。** [TS 102 114 V1.6.1 表 9-23](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=172)中，每路附加声道先给出 4 位最小值，再按每四个子带给出四个增益码。连续零在[表 9-60](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=202)中每个 `stGrid` 码占四位。八带模式至少需要 36 位才能构成这样的附加声像。四带模式沿用[独立的语法判定](dts.md#express-四带空间网格)。
- **TS2 要求显式重排编号的位置。** [表 9-28](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=175)给出的条件是槽号大于 6。OOA 按实测码流从槽 6 起读取显式重排编号，第二遍的双路段也读取目标子带。按此约定，零编号会与已解码的第 0 带重复。共享段的次路复用主路编号，零位可以表示合法的立体声标志。读取器保留这些位参与解码和 `SecChPres` 判断。

[残差测试](../../tests/dts_lbr_residual_tests.cpp)核对时域样本、附加中置时的首对增益、延长帧双路段的终点，以及非零尾部、超长尾部和重复编号的拒绝。

若将槽 6 解释为隐式编号，25 至 31 个零位也可能是 8 个 Grid3 码字、采样方法位和对齐位，例如末路单声道的四段采样都借用嵌入混音时。两种写法仅凭尾部位串无法区分。读取器采用上述显式编号约定。

## 外部编码对照

[离线脚本](../../tests/dts_express_subwoofa.py)使用独立进程运行上述版本的 Subwoofa 和 FFmpeg 9.1。每种布局写入 48 kHz、24 位的独立单声道 WAV。全频声道各有一个主测量频率及两个较弱的高频分量，LFE 用 61 Hz。每条流有六个 4,096 样本的 AU。

默认位宽下的 11 条流共 884,736 个声道样值。OOA 每路的主频都与输入落在同一个 FFT 频点。预卷三个 AU 后的 PCM 与连续解码对应区间逐位相同。下表的相关系数是各全频声道输出与原始输入的零时移归一化内积。LFE 有独立的插值滤波器，两组 LFE 相对 FFmpeg 的信噪比均为 58.67 dB。

| 布局 | 码率（kb/s） | 最低输入相关系数 | 相对 FFmpeg 的最低逐路信噪比（dB） |
| --- | ---: | ---: | ---: |
| 1.0 | 96 | 0.984 | 44.10 |
| 1.0 | 192 | 0.997 | 43.38 |
| 2.0 | 96 | 0.937 | 44.08 |
| 2.0 | 192 | 0.983 | 44.13 |
| 2.0 | 384 | 0.997 | −6.57 |
| 3.0 | 192 | 0.978 | 34.43 |
| 3.0 | 256 | 0.983 | 44.13 |
| 5.0 | 256 | 0.935 | 43.78 |
| 5.0 | 512 | 0.980 | 7.41 |
| 5.1 | 384 | 0.915 | 15.55 |
| 5.1 | 768 | 0.995 | −6.33 |

### 高码率下的跨帧音调

[音调合成](../../src/dts/lbr_tones.cpp)按 [TS 102 114 §9.6.2.3.3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=169)累加每个包络的贡献。每个 AU 有 32 个变换块，最长包络从第 22 块延续到第 84 块（从零计）。OOA 直接保留后续 53 个块的频谱。[预卷测试](../../tests/dts_express.py)在左路发一条长音，后两个 AU 各在右路发 256 条短音。预卷两个 AU 后，两路分别与单独解码的 PCM 逐样本相同。

FFmpeg 9.1 先将整帧音调写入 [512 项环形缓冲](https://github.com/FFmpeg/FFmpeg/blob/74e4393595cf2b5857f0da925c4e0dd74ea306e5/libavcodec/dca_lbr.h#L37)，再按[各组的记录位置](https://github.com/FFmpeg/FFmpeg/blob/74e4393595cf2b5857f0da925c4e0dd74ea306e5/libavcodec/dca_lbr.c#L1625-L1702)合成。最早仍需读取的记录到本帧写入末尾的跨度超过容量时，旧音调会被新记录覆盖。上例将右路短音总数从 511 增至 512，左路第三帧首次出现差异。

下表使用同一批 Subwoofa 文件，仅在独立对照程序中改变 `DCA_LBR_TONES`。数值为 OOA 相对该程序的最低逐路信噪比（dB）。

| 布局与码率 | 最大跨度 | 512 项 | 1,024 项 | 2,048 项 |
| --- | ---: | ---: | ---: | ---: |
| 2.0 · 384 kb/s | 810 | −6.57 | 44.23 | 44.23 |
| 5.0 · 512 kb/s | 749 | 7.41 | 43.53 | 43.53 |
| 5.1 · 768 kb/s | 1,064 | −6.33 | 10.20 | 37.79 |

另外 8 条流的跨度均未超过 494 项。2,048 项与 4,096 项的 11 条流输出逐位一致，所有声道的主频均落在原始信号的 FFT 频点。该容量结论只覆盖这组输入。

### 中置声道的缺失样本

[§9.6.3.6](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=184)以伪随机值填充缺失的残差样本。5.1、384 kb/s 首帧的中置第 11 带缺少样本。移动 TS2 的三字节零尾后，两套解码器的输出各自保持不变。仅补入该带时，解码器间的中置信噪比从 15.55 提升到 37.77 dB，改补第 12 带则为 15.57 dB。补带会改变信号，只用于定位差异。商业编码流互通仍待独立验证。

另一组对照保留伪随机序列和残差位流，仅把首帧中置第 11 带的 Grid3 平均码值提高 12 级，使该带增益降到 1/64。320 和 384 kb/s 的中置均方误差分别下降 99.33% 和 99.34%，其余五路各自逐位不变。按 OOA 的噪声序列[直接计算变换](../../tests/dts_lbr_short_grid.py)，该带的预期差分与实际 PCM 差分的信噪比分别为 143.04 和 140.76 dB。

### 指定 LFE 预测位宽

默认使用[表 9-6 的节目位宽](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=158)。在 48 kHz 的 4,096 样本帧中，[表 9-36 和 9-37](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=186)的 16 位预测值、8 位步长索引和 64 个 4 位差值占 35 字节。24 位预测值与 6 位差值占 52 字节。完整的窄编码也可能是截短的宽编码前缀，默认遇到声明与块长冲突时返回 `invalid_dts_lbr_lfe_size`。

已从编码端确认低频精度时，离线导出可用 `--lbr-lfe-bits 16` 或 `--lbr-lfe-bits 24` 指定整段的低频预测位宽。

```sh
ooa streams inspect dts input.dtshd
ooa streams decode dts-express input.dtshd output.f32le --lbr-lfe-bits 16
```

检查结果的 `assets[].lbr.declared_bits` 来自初始化头，`lfe_bytes` 是通过块解析的低频载荷长度。导出摘要用 `lbr_lfe_bits_override` 标明显式选择。该选项适用于输出低频的 `dts-express`、`dts-express-coded` 和 `dts-express-ecs-v1`。位宽受 ExSS 精度上限约束，块长、校验和、步长索引及插值倍率仍按所选格式检查。自动解码沿用节目声明。ABI 1.128 起，独立 Express 声道床可通过 [C 读取器标志](../HOST_API.md#原生-dts-express)或 [Python 的 `express_lfe_bits`](../PYTHON.md#dts-express-低频精度)指定同一位宽。

在 `ooa inspect` 和 `ooa render` 中指定位宽需要 ABI 1.128 及原生 Express 解码能力。`--lbr-lfe-bits` 与 `--dts-native-express` 配合使用。支持裸 ExSS、DTS-HD 文件、Matroska、普通及分片 MP4。`--stream` 选择容器音轨，`--presentation` 选择该音轨的 ExSS 节目。下例读取第二条音轨的第二个节目。

```sh
ooa inspect input.mkv --stream 1 --presentation 1 --dts-native-express --lbr-lfe-bits 16
ooa render input.mkv --stream 1 --presentation 1 --dts-native-express --lbr-lfe-bits 16 \
  --target 5.1 --ranges ranges.txt --output excerpts.wav
```

`input.lbr_lfe_bits_override` 记录所选位宽。连续导出与 `--ranges` 索引沿用同一配置，范围按裁剪或编辑后的 PCM 时钟指定。`tracks` 仍按节目声明试解。自动模式、内嵌立体声、其他解码器及 TrueHD 的 `--segment` 与该选项互斥。所选节目须含 LFE，且各 AU 的低频编码须与指定位宽一致。

[文件测试](../../tests/dts_express_container.py)用两个声明与编码位宽相反的 5.1 资产交替交换物理位置。解码跟随所选节目的逻辑资产 ID。测试对照原始声道床、DTS-HD 编码延迟、Matroska 跨帧裁剪与 MP4 编辑窗口，并将回跳和重复区间与连续渲染结果逐样本比较。

Subwoofa f87f512 按[扣除 ExSS 头的载荷码率](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/express/native.rs#L139-L150)选择[低频编码精度](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/express/encoder.rs#L71-L72)，[初始化头](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/express/encoder.rs#L479-L490)始终标记 24 位。7 条使用 16 位低频的 5.1 原始流在显式选择后，共 1,032,192 个输出值与仅修正初始化位的对照逐位一致。低频相对 FFmpeg 9.1 的信噪比为 58.70 dB。其余 6 条宽编码沿用默认设置。13 条流另验证了 Matroska、MP4、分片 MP4 的编码顺序导出和三个 AU 的预卷。

同一组 13 条原始流经 Python 调用 C 读取器，分别按整 AU 与 173 字节分块输入。78 个 AU 的 1,916,928 个浮点输出值与 CLI 一致。另对原始流和只翻转初始化位的副本分别在部分输入和待交付输出处复制读取器，52 次续读均与连续解码逐位一致。

[外部编码回归](../../tests/dts_express_subwoofa.py)在上表之外用 256 kb/s 验证显式选择，最低输入相关系数为 0.935。另测的 192 kb/s 文件首帧触发编码端[静音残差和音调舍弃](https://github.com/callumcomplains/subwoofa/blob/f87f512b73fec9cb81198f9ec4ac057280474fd1/crates/sw-codec-dts/src/express/encoder.rs#L413-L432)。OOA 与 FFmpeg 在该文件上的最低逐路信噪比为 43.43 dB，两者与母带的最低相关系数均为 0.738。

## 复跑

使用带原生 DTS Express 的 `ooa_streams` 和安装了 NumPy 的 Python，指定本机两个外部程序的位置。

```sh
python3 -B tests/dts_express_subwoofa.py build/ooa_streams --encoder /path/to/subwoofa --ffmpeg /path/to/ffmpeg
```
