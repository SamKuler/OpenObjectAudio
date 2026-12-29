# DTS 裸流、兼容声道和 DTS-HD 对象

`ooa streams` 在工作线程按访问单元（AU）处理裸流。文件工具可选取容器中的编码轨，随机定位与预卷由输入端负责。构建树提供 C++20 接口和文件工具，宿主可用 [C ABI 1.8](../HOST_API.md#dts-的-c-接口)读取具名声道场景。已有压缩流的传输见[独立封装接口](../TRANSPORT_API.md)。

## 使用

DTS 音频由 libooa 原生解码。[SDK 构建](../SDK_BUILD.md#原生-dts-core)的 `full` 和 `read` 默认启用 `--with-dts-vq`。直接使用 CMake 时，准备 TS 102 114 V1.6.1 的 PDF 和 [Core 响应测量文件](../../third_party/etsi/README.md#dts-core-响应测量)，在仓库根目录运行以下命令。

```sh
python3 -B tools/extract_dts_tables.py /path/to/ts_102114v010601p.pdf /tmp/ooa-dts-tables --vq /path/to/core-vq.bin
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DOOA_DTS_CORE_TABLES_DIR=/tmp/ooa-dts-tables
cmake --build build --target ooa_cli --parallel
build/ooa streams inspect dts input.dts
build/ooa streams decode dts input.dts output.f32le
build/ooa streams decode dts-bed input.dts bed.f32le
build/ooa pack dts-hd input.dts output.iec
```

工具与运行库可通过单独的安装组件一起迁移。先完成默认构建，再运行 `cmake --install build --config Release --component stream-tools --prefix /path/to/tools`。头文件及 CMake 导入目标通过 [transport 组件](../TRANSPORT_API.md#安装与链接)安装。两个组件均独立于默认 SDK 安装。

省略 DTS 表时，工具仍提供 `inspect`、`pack` 和[独立 XLL 主床解码](#原生-xll-主声道床) `decode dts-xll`。仅启用 `--with-dts-core` 时，`decode dts` 使用 `dts-native-auto`。含 VQ 和 HRA 表时，`dts` 和 `dts-bed` 提供下表中的兼容接口。用 `ooa streams --help` 查看当前构建可用的命令。

- `inspect dts` 每个 AU 输出一行 JSON。偏移与长度以原文件字节计，`core_bytes` 包含物理打包开销。资产的采样率与位深是声明的上限。XLL 尾部长度包含对齐填充，`xll_tail_word` 为对齐后的首个大端 32 位字。完整直连帧的 `xll_speaker_mask` 报告 XLL 各声道集的显式位置并集。多频带帧的 `xll_bands` 和 `xll_band_rate` 分别给出每组频带数和单带采样率。
- `decode dts` 解码当前可验证的声道呈现。`decode dts-bed` 显式选择兼容声道，跳过高度展开。每种模式均写出小端 float32 交织 PCM，满幅为 1。按输出 JSON 的 `speakers` 数组解释通道顺序。带侧环绕和后环绕的 7.1 顺序为 FL、FR、FC、LFE、Lss、Rss、Lsr、Rsr，7.1.4 追加 TFL、TFR、TBL、TBR。
- `height_units` 统计实际还原四路高度的 AU，`fallback_units` 统计等待 XLL 等情况下交付兼容信号的 AU。采样率或扬声器身份变化时停止，删除本次创建的文件。输出路径必须是新文件。
- `pack dts` 只接收独立 Core。`pack dts-compatible` 按[节目编号](../TRANSPORT_API.md#提取兼容-core)提取 Core。`pack dts-hd` 和 `pack dts-hd-2ch` 分别采用八通道与双通道 [Type IV 载波](../TRANSPORT_API.md#dts-hd-type-iv)。两者保留 Core、对齐字节和扩展子流，也可实验性封装独立 ExSS 0。4,096 刻度的 Express 使用双通道。IEC 61937 输出是压缩数据载波，禁止按 PCM 播放。

## 原生声道自动选择

`ooa streams decode` 的以下三种模式共用原生解码器。文件 CLI 的 `inspect`、`decode` 和 `render` 可指定 `--dts-native-auto`。流命令可加 `--presentation N` 选择 ExSS 节目。C 宿主按节目自动解码时使用 `OOA_DTS_NATIVE_AUTO_V1`。

| 流命令模式 | C 接口呈现 | 已验证的固定高度输入 | `backend_profile` 示例 |
|---|---|---|---|
| `dts-native-auto` | `OOA_DTS_NATIVE_AUTO_V1` | 展开为 7.1.4 | `native_fixed_heights` |
| `dts`（含 VQ 和 HRA 表） | `OOA_DTS_AUTO` | 展开为 7.1.4 | `hd_ma_x` |
| `dts-bed` | `OOA_DTS_COMPATIBILITY_BED` | 保留折叠后的 7.1 | `hd_ma_x` |

`dts-native-auto` 按所选解码器命名。兼容接口沿用编码类型标识，XLL 根据尾部标记报告 `hd_ma`、`hd_ma_x` 或 `hd_ma_x_imax`，输出中含多种标识时记作 `mixed`。按 `speakers` 和 `height_units` 确认实际输出。兼容接口将裸 Core 内嵌的 XXCH 标为 ES，显式原生解码按 HRA 报告。混合 XLL 签名的一组输出在 C 接口报告共同的 HD MA，包含 Core 回退时报告 Core，流摘要为 `mixed`。兼容接口沿用原有声道顺序，后中置排在侧环绕和后环绕声道对之后。旧版 FFmpeg DCA 的浮点 Core 输出与原生定点合成可能存在逐样本差异。

读取器按首个完整 AU（包括预卷）选择 Core、ES、96/24、HRA、带兼容 Core 的 XLL、独立 XLL 或 Express。选择依据是扩展组件和节目的资产绑定。独立 XLL 在等待有效数据时保持自身的静音与淡入规则。只有目录声明的兼容 Core 才能参与残差重建。后续 AU 改变编码类型时需重置读取器。文件 CLI 通过 `dts_profile` 报告当前帧的编码类型。

两种自动模式逐帧检查带 Core 的 XLL 和[独立 XLL](#独立-xll-空间呈现)。满足[固定绑定](#固定-714-的数值规则)时，读取器从兼容床扣除折叠分量并交付四路高度。HD 点对象扩展在自动模式下只交付兼容床。分离点对象、解码矩阵输入或混合多个资产时需显式选择对应呈现。缺少所需的表或采样率超出范围时报告不支持。对照见[宿主测试](../../tests/dts_native_auto_tests.cpp)和[文件与流测试](../../tests/dts_auto_cli.py)。

## dtshd 文件

文件工具按 `DTSHDHDR` 识别可寻址的 v0 文件，支持 1–8 个节目共用一个 `STRMDATA`。每个节目有一份 `AUPR-HDR`，可位于音频块前后，按 `Audio_Pres_Index` 匹配。所有节目共享 AU 数与每帧的实际时长，采样率、编码延迟和原始长度各自独立。读取器按物理帧长度去掉块末尾的 0–3 个对齐零字节。目录结构见 [ATSC A/103:2014 附录 E](https://www.atsc.org/wp-content/uploads/2021/04/A103-2014.pdf#page=143)。

`ooa programmes` 按编号逐行列出节目。`ooa tracks` 对多节目文件返回一条音轨，各节目的解码能力、声道数和时钟列在 `dts_presentations` 内。`--stream 0` 指物理音轨。多节目文件用 `--presentation N` 选择节目，编号从 0 开始，资产掩码取自最高层 ExSS 目录。可用性按每个节目首次解码的结果报告。缺失或重复的节目头、与音频帧不符的节目时钟会使文件校验失败。

```sh
ooa programmes collection.dtshd
ooa inspect collection.dtshd --presentation 1
ooa render collection.dtshd --presentation 1 --target 5.1 -o second.wav
ooa pack dts-compatible collection.dtshd second.iec --presentation 1
```

单节目文件可省略节目编号。`inspect` 和 `render` 自动选择原生解码器，显式指定的解码器优先。Express 优先使用完整声床，只有内嵌立体声可解时采用该声道对。双单声道需按目录选择 A 或 B。以下示例使用带 Core 的单节目 MA 文件。`--ranges` 每行以输出采样点为单位指定起点和长度。

```sh
ooa tracks album.dtshd
ooa inspect album.dtshd
ooa render album.dtshd --target 7.1 -o programme.wav
printf '512 128\n0 256\n' > ranges.txt
ooa render album.dtshd --dts-native-core --target 5.1 --ranges ranges.txt -o core.wav
```

- `data_offset` 是音频块首个编码字节在文件中的位置。`source_byte` 和诊断偏移从文件起点计数。`inspect` 的 `start_sample` 包含编码延迟。`tracks` 的对象节目声道数按兼容声床报告，点对象及展开信号在逐帧视图中另列。
- [表 E.11](https://www.atsc.org/wp-content/uploads/2021/04/A103-2014.pdf#page=148) 的 `encoder_delay` 与 `original_samples` 使用节目最高采样率 `container_sample_rate`。播放按半开区间取样，两个端点分别向上取整到所选 PCM 时钟。96 kHz 的 `[537, 1538)` 对应 48 kHz 兼容床的 `[269, 769)`。`--ranges` 从裁剪后的第一个样本起算。
- 延迟覆盖初始 XLL 等待段时，读取器先预卷。混音节目只在延迟范围内查找各 XLL 资产同时就绪的起点。需要独立交错交付的资产仍按原顺序播放。节目目录逐项确认各资产曾交付信号，显式 `--dts-start-at-xll` 则要求同一 AU 的所有选中资产就绪。若解码需要跳过有效音频，`tracks` 会列出 `--dts-start-at-xll`。节目完全落在必需的预卷段内时，该呈现没有可导出的样本。
- `ooa streams inspect dts`、`decode` 和 [`pack`](../TRANSPORT_API.md#dtshd-文件载波对照)使用完整编码顺序，包括预热和尾部 AU。C 读取器、Python 读取器和传输 API 继续接收宿主分离出的编码数据。

### 创作标记

[表 E.20](https://www.atsc.org/wp-content/uploads/2021/04/A103-2014.pdf#page=152) 的 `BRANCHPT` 用帧号标记分支点，所有节目共用一张表。OOA 将[表 E.13](https://www.atsc.org/wp-content/uploads/2021/04/A103-2014.pdf#page=150) 的 `AUPRINFO` 描述文本作为节目名称，按 `Audio_Pres_Info_Text_Index` 对应节目头的 `Audio_Pres_Index`。`ooa programmes` 和 `ooa tracks` 的节目记录用 `name` 返回该文本，缺少该块时为 `null`。

```sh
ooa markers collection.dtshd
ooa markers collection.dtshd --presentation 1 --from-sample 0 --to-sample 96000
ooa markers collection.dtshd --presentation-name Commentary
```

- 首行 `marker_table` 的 `present` 区分没有 `BRANCHPT` 和空表。`entries` 是表项数，`frames` 是不同帧号的个数。
- 每个所选节目的每个表项输出一行 `marker`。`frame` 是表中的帧号，`entry` 是表项序号，均从 0 开始。同一帧号的多个表项分别输出，按 `sample` 再按 `entry` 排序。
- `sample` 是 `frame × Samples_Per_Frame_At_Max_Fs − Codec_Delay_At_Max_Fs`。标记行的 `sample_rate` 对应节目记录的 `container_sample_rate`。`--ranges` 使用输出 PCM 时钟，选择较低采样率的兼容床时须按上文的端点规则换算。`placement` 为 `leading_trim`（负数）、`audio`、`end`（恰为原始长度）或 `trailing_trim`。`--from-sample` 与 `--to-sample` 按此值取半开区间。
- `--presentation` 和 `--presentation-name` 互斥。名称按字节完全匹配，多个节目同名时全部列出，没有匹配时报错。

#### 分支表的读取与校验

- OOA 将帧号视为 `STRMDATA` 中从 0 计的 AU 序号，包含表 E.11 注释中的前导帧。表 E.20 将表项数的长度标为 4 字节，类型标为 `uint3B`，OOA 按 4 字节读取。表项宽度支持 1–8 字节，接受乱序表。外部制作的分支表仍待核对。
- `markers` 读取目录后用首个 AU 核对节目数及可用的时钟信息。分支点以节目头声明的 `Num_Frames_Total` 为上界，逐 AU 校验可用 `ooa streams inspect dts`。重复的 `BRANCHPT`、表项超出块边界、帧号越界、重复或越界的 `AUPRINFO` 索引以及非 ASCII 文本均报告文件字节位置。
- OOA 读取节目描述至首个 NUL 或块末尾，每个节目的文本上限为 64 KiB。`markers` 和 `--branch-path` 最多索引 2²⁴ 个表项。常规解码和封装逐项校验分支表，内存占用与表项数无关。

[标记测试](../../tests/dts_hd_markers.py)用自写 48 kHz Core 和 96 kHz MA 双节目 ExSS 对照节目目录、前后裁剪、同名查询及重复分支点，另验空表、截断表、目录与首个 AU 冲突、资源上限和封装输出一致性。

### 分支播放

[文件 ABI 1.2](../FILE_IO.md#文件混音与分支播放) 和 [Python](../PYTHON.md#dts-hd-分支播放) 直接接收分支区间数组，按输出顺序回调 PCM。

附录 E 只给出分支点的帧号，不规定哪些分支点相连，也不规定播放顺序。OOA 由宿主给出路径：`--branch-path` 文件的每行是一段 `FROM TO`，取 `ooa markers` 中的 `entry` 序号，或 `start`、`end` 表示所选节目的首尾。`#` 之后为注释，空行忽略。

```sh
# 两条路径共用开头，分开后在表项 2 汇合
printf 'start 0\n0 1\n2 end\n' > path-a.txt
printf 'start 0\n1 2\n2 end\n' > path-b.txt
ooa render collection.dtshd --dts-native-core --target 5.1 --branch-path path-a.txt -o a.wav
```

- 各段按行依次导出，输出等于对整段渲染结果按段截取后的显式拼接。分支点按 `ceil(frame × Samples_Per_Frame_At_Max_Fs × sample_rate / container_sample_rate)` 换算到输出时钟，再减去裁剪起点。起点取换算后的编码延迟与 XLL 预卷终点中的较晚者。落在前导或末尾裁剪中的分支点分别按节目首尾处理。
- 每段从不晚于其起点的检查点解码并预卷，JSONL 中每段一行 `range`。`segment`、`from`、`to`、`from_frame`、`to_frame` 记录该段。`jump` 表示起点不同于上一段终点，重复表项指向相同位置时视为连续。末行 `end` 的 `branch_jumps` 是跳转次数。
- `start` 从裁剪后的首个样本计数。`source_sample` 和 `checkpoint_frame` 从首个进入跳转索引的 AU 计数，二者之差为 `preroll_frames`。有 XLL 预卷时，`source_sample + xll_preroll_samples` 对应文件起点以来的输出样本位置。`--interval` 和 `--max-checkpoints` 与 `--ranges` 相同。
- 路径逐行读取，空段、倒序段、越界表项和格式错误会报告首个出错行。空路径也会报错。仅在所有分段成功后写入最终 WAV 和 JSONL。缺少 `BRANCHPT` 时可用 `start` 和 `end`。`--branch-path` 与 `--ranges` 互斥，仅用于 `.dtshd` 文件。

每段都从检查点重建解码历史，所以跳转后的第一帧与整段解码在同一位置的样本相同。附录 E 没有规定跨分支点的解码器历史与淡变，实际播放器若沿用上一段的历史，跳转后的前几帧可能不同。[分支测试](../../tests/dts_hd_branch.py)用两条共用开头、分开后汇合的路径，在 48 kHz Core 和 96 kHz MA（含 48 kHz 兼容 Core）上逐声道对照显式拼接，并核对仅有起点检查点时的预卷长度和每次跳转后的首帧。另用共用分支表的三个节目核对 XLL 预卷、重复表项与回跳。

[文件测试](../../tests/dts_hd_file.py)覆盖变长帧、后置节目头、部分 AU 裁剪、跨包 XLL、异频评论轨、Express 和对象场景。[节目选择](../../tests/dts_hd_programmes.py)与[时钟边界](../../tests/dts_hd_programme_edges.py)另验资产换序、共用音源的独立裁剪、混音和兼容 Core。外部样本与声道对照见[直接读取验证](dts-independent.md#dtshd-文件直接读取)。

## ExSS 0 节目选择

从 `ooa tracks` 返回的 `dts_presentations` 中选择节目。`--stream` 指定容器轨号，`--presentation` 指定该轨的节目编号，两者从 0 开始。以下示例假定轨道 1 的第二个节目带有 Core。前两条命令检查目录与帧信息，第三条按编码顺序导出交织样本。

```sh
ooa tracks film.mkv
ooa inspect film.mkv --stream 1 --dts-native-core --presentation 1
ooa streams decode dts-core film.mkv core.f32le --coded-stream 1 --presentation 1
```

按 [ETSI TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=99)，节目掩码的置位位置给出逻辑资产 ID。原生读取器接受 ExSS 0 中启用一个独立资产的节目，编号范围为 0 至 7。Core、HRA、带 Core 的 MA、固定高度、HD 对象、独立 XLL 与 Express 沿用各自的解码条件。启用多个资产时，用[多资产混音](#exss-0-多资产混音)读取完整节目。宿主接口见 [C](../HOST_API.md#exss-0-节目选择) 与 [Python](../PYTHON.md#exss-0-节目选择)。

- 资产描述符可以逐 AU 换序。读取器按 ID 跟踪同一资产，保持滤波、预卷与跨包缓冲。独立 XLL 声道床还支持[跨段换号](#独立-xll-跨段换号)。
- 目录 CRC、资产边界和组件长度对整包有效。选择后校验相应资产的组件头和导航后的混音字段。XLL 头损坏或 Rev2 系数截断只影响使用该资产的节目。`ooa streams inspect dts` 检查整个 AU。
- MKV 和 MP4 按所选输出的采样率处理时间区间。普通与分片 MP4 的多资产轨使用 `dtsh`，按[附录 E](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=284)核对 `ddts` 的多资产标志和首个物理资产的构造、频率及帧时长。

[合成测试](../../tests/dts_exss_presentations.py)将 48、96、192 kHz 的五个节目复用到同一轨道，逐个与独立码流对照 PCM、声道顺序和区间输出。商业发行流互通仍待验证。

### 独立 XLL 跨段换号

[表 7-2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)把节目掩码列为流的静态字段。为连续读取拼接的编码段，OOA 允许同一节目在新目录中改选另一份独立 XLL 声道床。[XLL 帧内预测](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=140)和帧携带的分带历史支持从完整帧恢复音频。

- 切换 AU 的每层均须声明静态字段，后续沿用同一资产时可继承。两侧的 ExSS 参考时钟、每 AU 刻度数、PCM 采样率与扬声器位置须一致。ExSS 省略扬声器组时，按到期 XLL 帧的直连掩码核对位置。
- 进入新资产时，首个声明的同步位置须提供本 AU 到期的完整 XLL 帧，起始延迟为零，活动声道均独立编码。读取器丢弃旧资产的预取数据，跳过新资产同步位置之前的尾部，保留其后提前到达的帧或帧片段。切回旧编号时使用同样的条件。
- 同一流 ID 内换号直接交付新资产。流 ID 同时改变时，沿用[切流静音和淡入](#xll-跨包缓冲)。涉及 Core、HRA、带 Core 的 MA、Express 或需要更早分片的切换，须重置读取器并从相应的起点预卷。
- 如果一个资产段的正式输出全是等待或切流静音，换出该资产或结束读取时报告截断。只参与预卷的资产段可直接换出。

`ooa inspect` 的 `exss_asset` 逐帧报告逻辑 ID，`ooa streams decode` 摘要的 `asset_index` 取最后一个 AU 的值。[跨子流测试](../../tests/dts_exss_chain.py)用子流 0 和 1 各自的资产 0 核对预取、克隆、残差和乱序区间读取。

### 跨子流节目

ABI 1.48 的原生读取器按最高编号子流的节目目录选择音频。使用 `--presentation` 指定节目，单个活动资产沿用对应的原生解码选项，多个活动资产使用 `--dts-native-mix`。同一 AU 内，子流按 ExSS 0 至 3 连续排列，合计最多八份资产描述符。各层的参考时钟、帧长、显式时间码和已声明的混音输出布局须一致，省略静态字段的层见下文。传输层可以在附加子流同步字前添加 1 至 3 个零字节以对齐到 32 位边界。

[节目表](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=99)为每个子流单独编码资产掩码。读取器把子流编号乘以 8 再加上本地 ID，按所得编号从低到高混合。例如两个子流各自的资产 0 分别对应位 0 和位 8，合并掩码为 `0x101`。各层目录和长度都会校验。混音器还会[预卷停用中的 Core、扩展声道、独立 XLL 和 Express](#混音资产的停用预卷)，该载荷损坏只影响以后选用它的节目段。`ooa_streams inspect dts` 检查全部载荷。[跨子流对照](../../tests/dts_exss_chain.py)覆盖资产换序、分片与显式时间码、增益继承、未选载荷损坏、MKV 和 MP4 的编辑与跳转。

#### 省略静态字段

[表 7-2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98) 允许某层把 `bStaticFieldsPresent` 置 0。这样的层只有一个节目和一个资产。头部的参考时钟、帧长、节目掩码和混音输出布局，以及描述符中的位深、采样率、声道数、扬声器映射和嵌入下混标志都不再出现。读取器按子流编号分别保存本次读取中最近一次的声明，后续 AU 重新声明时整体替换。继承的嵌入下混标志、声道数和混音布局仍决定动态字段的长度，DRC、混音系数和组件导航每个 AU 都重新解析。资产长度、偏移和兼容 Core 链接始终在线路上，不继承。显式时间码也不继承。

继承只在有可靠前序的连续读取中启用：

- 该层尚无声明时报 `dts_exss_chain_missing_static_fields`，字节偏移指向省略的那一层。reset 或跳转后，须从各层都带静态目录的 AU 开始。
- 被继承的声明须只有一个节目和一个资产，否则报 `unsupported_dts_exss_inherited_layout`。多资产换序的层因此每个 AU 都须声明。
- 省略层的资产 ID 须与声明相同，否则报 `dts_exss_inherited_asset_mismatch`。
- 声明只在整个 AU 通过检查后生效。读取器快照和副本保留已读的声明，reset 清除。
- 单层 ExSS 0 的连续检查、节目选择和 [Type IV 封装](../TRANSPORT_API.md#dts-hd-type-iv)按同一规则恢复目录。外部主音频的附加资产编号大于零，须先声明混音布局。当上层退出，OOA 要求接管节目选择的那一层重新声明目录。
- 无状态的单 AU 检查仍要求多子流的各层携带静态目录。对单层的普通资产 0，封装器可直接从前置 Core 取得周期。

`ooa streams inspect dts` 对使用了继承值的 AU 输出 `"exss_inherited_static":true`，C++ 的 `DtsHdFrame::inherited_static` 含义相同。原生解码、`pack dts-compatible`、IEC 61937 的 `create_dts_compatible` 和 C 读取器都按上述规则读取。

[继承对照](../../tests/dts_exss_inheritance.py)把上层目录写成每个 AU 完整声明和合法省略两种形式，用原生 XLL 比较 PCM、节目掩码和源偏移，并覆盖首次缺失、分层更新、预卷、跳转、快照、reset、多资产布局和资产 ID 不符。[兼容 Core 提取](../../tests/transport_cli.py)和[跨子流混音](../../tests/dts_exss_chain.py)也对照两种形式。商业发行流互通仍待验证。

## ExSS 0 多资产混音

同一节目可由电影原声和评论等多份编码音频组成。`ooa tracks` 在 `dts_presentations` 中列出节目，`asset_mask` 的各置位对应参与解码的逻辑资产 ID。若该项的 `dts_profile_option` 为 `--dts-native-mix`，可用以下命令读取轨道 1 的节目 0。

```sh
ooa inspect film.mkv --stream 1 --dts-native-mix --presentation 0
ooa render film.mkv --stream 1 --dts-native-mix --presentation 0 --adapt-bed --target 2.0 -o mix.wav
ooa streams decode dts-mix film.mkv mix.f32le --coded-stream 1 --presentation 0
```

`ooa render` 应用容器编辑和目标布局。`ooa streams` 保留编码顺序，写出主声道床布局的交织 float32。压缩传输通过[独立的兼容 Core 声明](../TRANSPORT_API.md#提取兼容-core)选择原始载荷。

### 路由与增益

[读取器](../../src/dts/exss_mix.cpp)按[第 7.5.2 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=99)从最低活动 ID 开始逐路混合。每份资产保留自己的预测和滤波历史。主音频可来自前置 Core，包括省略主资产描述符的形式。播放器按主床扬声器组选择一套输出配置。

- 直接相加时，补充音频只送往同名声道。`bDecodeAssetInSecondaryDecoder` 为真时缩放之前的混合结果，为假时缩放当前资产。每个节目至多使用一个次解码器。
- 矩阵模式读取完整声道床对应的映射。扬声器输入和输出按表 7-10 的组位从低到高排列，每对声道左先右后。例如 5.1 按 C、L、R、Ls、Rs、LFE 读取系数，再按声道身份关联 PCM。
- 每一级先对之前的混合结果施加主声道缩放，再累加各路矩阵输出。最终只应用最高活动 ID 的后级增益。按[附录 C.5 至 C.7](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=210)使用 Q15 混音系数与 Q20 后级增益，浮点求和保留峰值。新系数从当前 AU 的首个样本开始线性过渡，下一 AU 的起点到达新值。省略更新时沿用同一资产的上次设置。

### 分段切换混音资产

[TS 102 114 §7.5.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)把节目活动掩码列为编码流静态字段。OOA 另支持连续节目在分段边界重新声明主轨和补充资产，按新目录中最低的活动逻辑 ID 确定主轨。例如节目从 `0x03` 切到 `0x07` 再切到 `0x05`，资产 0 始终为主轨，资产 2 在第二段加入，在第三段接替资产 1 成为首个混音级。

- 分段边界须同时对齐前后两组活动 Core。切入 AU 的各层须显式声明目录，前后均有至少两个活动资产。参考时钟、AU 时长和输出扬声器顺序保持一致。
- 首个物理 AU 的主轨确定输出采样率，即使该 AU 仅用于预卷。启用[异频转换](#异频资产)后，混音器把后续的异频音轨转到这一采样率。例如 96 kHz 主轨退出、两路 48 kHz 音轨继续播放时，先把两路分别升到 96 kHz，再按新的主副顺序应用增益。关闭转换时，各路均须与输出同频。[`.dtshd` 文件](#dtshd-文件)还要求每个 AU 的活动资产最高采样率与该节目 `AUPR-HDR` 一致。
- `0x05 → 0x06` 将主轨从资产 0 换为资产 1，资产 2 继续混入。新主轨用自己的初始缩放，省略缩放时使用单位增益。主轨的每个声道位置都须与原输出相符，即使两个目录的声道数相同。
- 连续活动的资产按逻辑 ID 保留解码、XLL 预取与采样率转换历史。保持主副角色时沿用已有增益。资产从补充声道改作主床时须显式声明主床缩放。新加入、重新启用或从主床转为补充声道时须给出直接相加或完整矩阵控制。变更角色的第一点使用新系数，DRC 按当期的活动资产和混音顺序计算。
- 独立 XLL 优先从当期声明的同步位置重开。完整、零初始延迟且独立于 Core 的帧取代旧队列，允许携带后续帧的预取数据。切入包仅含续段或稍后到期的同步字时，可按[停用预卷规则](#混音资产的停用预卷)接续已收到的帧。已声明过的 ID 在停用期间和重新启用时须保持独立 XLL 的流 ID、采样率、路数及扬声器映射。ExSS 省略扬声器掩码时，重新启用的声道床须与该 ID 上次实际解码的扬声器顺序一致。持续播放中的 XLL 流 ID 变化仍按[切流规则](#混音中的-xll-延迟)处理。
- 节目中途首次出现的 Core 资产可以从编码帧起点加入，要求 [HFLAG 为 0](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=30)。这条新音轨的 QMF、LFE 滤波历史从零开始。此前已经传输的纯 Core 按下文的预卷规则加入。
- 退出的资产只参与退出前的混音。转换器按该段结尾排完 FIR 窗口，重新加入时从新段起点转换。首次发生异频转换后，读取器继续保留一组，至 `dts_finish` 排空。每组的 `exss_mix_lookahead_samples` 只表示本组 FIR 前瞻，各路采样率都与输出相同时为 0。

[分段回归](../../tests/dts_exss_chain.py)用不同幅度的波形检查主副互换、快照和排空。`exss.asset` 与 `exss_asset_mask` 描述已交付组。命令行摘要的 `asset_index` 取最后一个交付组的主轨，`asset_mask` 为交付组的并集。

宿主和 `ooa inspect` 按交付组报告活动掩码、DRC 和 XLL 状态。`ooa streams decode dts-mix` 对正式交付区间的前瞻取最大值。[混音测试](../../tests/dts_exss_mix.py)核对分片 Core 升为主轨又转回补充轨时的滤波历史、矩阵与增益，以及 XLL 切流后的整段静音和淡入。[宿主测试](../../tests/dts_mix_host_cli.py)覆盖全组资产更替、克隆和重置。[区间测试](../../tests/dts_mix_seek.py)比较首个可听 AU 已更换主轨时的连续输出、分片 MP4 编辑和重复跳读。

#### 混音资产的停用预卷

例如掩码 `0x05 → 0x06 → 0x05` 中，资产 0 和 1 轮流担任主轨。只要两条纯 Core 持续传输，混音器就按各自的逻辑 ID 维护 ADPCM、QMF 和 LFE 历史。停用期间只推进解码器，混音矩阵、增益和采样率转换按重新启用的区间起算。切回后的首个 Core 即使使用跨帧预测，也能接续该轨的原始波形。

- 支持前置纯 Core 和构造 19 的内嵌纯 Core，含类型 `000` 的内嵌矩阵输入。前置 Core 即使省略描述符也占用逻辑 ID 0。跨子流的相同本地编号各自保存状态。
- 预卷衔接以停用前最后一个活动 AU 为起点。宿主须把每个新 ID 的首个载荷从轨道起点送入读取器。首次声明时已经停用的资产从这一帧开始预卷，前一 AU 与这一帧之间的时间码跳变只影响已有的轨道。检查持续到该轨切回后的首个完整编码帧结束。在此期间每个 AU 都须有该 ID 的载荷，并保持解码方式、声道配置与采样率。描述符中的位深、声道组和映射方式也须一致。纯 Core 与 HRA 还须保持载体和扩展组合。
- 中途首次声明的 Core 首帧要求 HFLAG 为 0。停用期间的分片按 1、2、4、8 个 AU 独立重组，切入须落在新 Core 帧起点。每路至多保存一帧的未完成片段（上限 16 KiB）。`dts_clone` 和文件检查点保留这些片段，当前节目的分组和交付时间只由活动资产决定。
- [ExSS 时间码](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)以参考时钟的刻度计，按 24 小时回绕。两次显式时间码之间按 AU 时长累计。预卷衔接期间，时间码跳变、缺包、重组或解码失败会中断该路预卷。需要接续的资产缺少历史时返回 `unsupported_dts_mix_asset_history`。整段省略时间码时连续性由宿主按顺序供包保证，源流中断后需重置并重新预卷。
- 各轨按自己的 Core 帧长结束检查。例如主轨每四个 AU 编成一帧，补充轨在 AU 8 切回，首帧占 AU 8 和 AU 9。即使这组音频等到 AU 11 才交付，补充轨从 AU 10 起就沿用连续活动时的解码规则。
- ES、96/24 和 HRA 继续更新扩展声道与高频滤波历史。按[表 7-15](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=113)，前置 Core 内的 XXCH 可由 `0x003` 声明。内嵌 Core 跨越多个 AU 时，每个区间的 XXCH 随各自的原始分片重放。
- MA 按逻辑 ID 维护 Core 预测和 XLL 预取队列。若解码配置和声道映射兼容，Core 可在前置与内嵌之间切换。例见[载体切换回归](../../tests/dts_mix_sets.py)。XLL 残差可以在停用时提前到达，选回时按原定帧时钟交付。`--dts-start-at-xll` 同步推进这些队列，仅根据当前活动资产确定共同起播位置。未选中的 MA 仍在等待首个 XLL 时，其他轨道可以交付、换轨和结束。
- 构造 17 的独立 XLL 声道床和类型 `000` 的[矩阵输入](#由矩阵分配的补充信号)按物理 AU 推进峰值码率缓冲。停用时检查到期帧的时长、采样率、声道集头、实际输入路数和直连位置，跳过编码样本的解码与混音。切入时队列须已有该帧的全部或部分字节，初始延迟已结束，并且当前 AU 能补齐到期帧。此时补充轨使用当期提供的混音控制，矩阵行按到期帧选中的声道集排列。停用期的帧头错误仅中断该轨的接续，仍可按上述独立帧规则重开。
- 例如资产 2 在 AU 0 收到同步字，声明延迟 2 个 AU，在 AU 1 收齐该帧。节目在 AU 2 从 `0x03` 切为 `0x05`，即使这时资产 2 传输的是下一帧，也会先交付前两包预取的帧。`--dts-start-at-xll` 按相同顺序确定起点。[矩阵回归](../../tests/dts_exss_mix.py)在 48 和 192 kHz 下核对四个活动声道集的五行矩阵、重新选用时的异频转换和跨段跳读。
- 独立 LBR 资产按每 AU 一帧预卷。声道须按扬声器一一映射。读取器从该 ID 首次出现的初始化帧（`init=2`）以空历史起播，即使该帧尚未入选。停用期间继续更新音调、残差、滤波器和低频通道。切回点可为仅带同步字或直接以音频块开始的续帧。
- 例如 `0x07 → 0x03 → 0x07` 中，资产 2 保留解码历史。恢复混入时须重新给出直接相加或矩阵控制。已有 ID 丢失中间数据时，重发初始化头无法补回先前的滤波状态，须从更早的连续区间预卷。
- 以上规则适用于多资产混音。单资产节目切换见[独立 XLL 跨段换号](#独立-xll-跨段换号)。

[混音测试](../../tests/dts_exss_mix.py)核对前置 Core、内嵌直连与矩阵输入的切回样本，以及 Express 在无同步字续帧恢复并交换左右声道的输出。[跨子流测试](../../tests/dts_exss_chain.py)在停用资产只有同步字时复制读取器，并在无本地同步的 MA 续包切回，核对交付时钟、前瞻和后续 PCM。[文件测试](../../tests/io_render.py)用 `BRANCHPT` 重复播放切回区间，逐样本对照两条独立解码的原始 Core，另验历史损坏时首块回调前的索引错误。

### 由矩阵分配的补充信号

[表 7-11 和表 8-3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=109) 的类型 `000` 配合 `bOne2OneMapChannels2Speakers=0`，允许 ExSS 混音矩阵为编码信号分配输出声道。此类资产仅供附加输入使用，首个 AU 须给出矩阵。

Core 补充输入支持无 LFE 的单声道（`AMODE 0`）和立体声（`AMODE 2` 或 `AMODE 3`）。按[表 5-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=26)和[附录 C.3.5](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=208)，`AMODE 3` 或 `SUMF=1` 时，解码器在合成前对和差子带 $M$、$S$ 做一次变换，得到 $L=M+S$、$R=M-S$。[混音矩阵](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=112)的两行依次接收合成后的 L、R。切换立体声编码时保留左右滤波历史。此入口拒绝双单声道和 Lt/Rt。

独立 XLL 采用[表 8-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=125) 的 `bMappingCoeffsPresent=0`。支持 1 至 4 个活动集合，每个集合至多 16 路，合计最多 64 路矩阵输入，每路每个 AU 至多 8,192 个样本。各集合的采样率和频带数须一致，存储位宽可在 16 至 24 位之间逐组指定。96 kHz 及以下采用单频带，128、176.4 和 192 kHz 采用[双频带合成](#双频带合成)。[替换组](#xll-替换声道集)可逐帧切换。该路径要求独立信号，Core 残差和内部映射系数仍受限。

读取器先在集合内恢复各路信号的原始顺序。双频带信号结合上带历史合成为完整波形。各路按集合编号依次送入 ExSS 矩阵，每行对应一路输入。输出列遵循表 7-10，混音后的 PCM 按主声道床的扬声器顺序交付。等待期间按资产声明的输入路数静音，保留矩阵更新。解码出的路数须与声明一致。同一 XLL 流内矩阵输入总数固定。直接交付的 XLL 声道床仍限八路。

[切流静音](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=117)期间可以重新绑定矩阵行。条件为 XLL 流 ID 改变、补充资产仍是类型 `000`，且切换当帧提供完整新矩阵。活动资产的逻辑 ID、编码方式、采样率和主床扬声器顺序保持不变。异频混音先按旧通道数排完待交付区间，新时钟转换从静音处开始。新资产到期后淡入，快照保留分段状态。[混音测试](../../tests/dts_exss_mix.py)用独立脉冲位置区分 64 行，并核对矩阵换宽和后级增益更新。

[Core 对照](../../tests/dts_exss_mix.py)使用反量化后完全对应的两组码字。和差输入为 2、4，直接左右输入为 6、−2。主声道静音，矩阵以单位增益交换左右两路。测试覆盖双标记、跨 AU 分片、资产换序和预卷。另在 32、44.1、48 kHz 下用 FFmpeg 9.1 的 `-flags +bitexact` 解码直接左右输入，再交换两路。每档 3,072 帧与原生混音输出逐样本相同。此对照使用自写 ExSS 目录，商业混音码流仍待验证。

[XLL 对照](../../tests/dts_exss_mix.py)使用两个集合的三路信号，覆盖 8、12、22.05、24、48、96 kHz 及三个双频带采样率。双频带测试将每路信号以单位增益送入左或右声道，与整数母带逐点比对，覆盖上带跨 AU 分片、单组 16 位输入和逆序读取。另验 192 至 48 kHz 转换、[小块输入与快照](../../tests/dts_mix_host_cli.py)以及[区间读取](../../tests/dts_mix_seek.py)，包括 MA 和 XLL 分别延迟一帧和两帧、资产换序、切流及淡入。

### 混音前动态范围压缩

每次将新资产加入已有混音时，读取器先应用动态范围压缩（DRC），再应用声道缩放和矩阵。默认请求 100%，设置 0 可单独关闭压缩。例如，以 35% 的强度收听节目 0，可使用以下命令。

```sh
ooa streams decode dts-mix input.dts mix.f32le --presentation 0 --mix-drc 35
ooa inspect film.mkv --stream 1 --dts-native-mix --presentation 0 --dts-mix-drc 35
ooa render film.mkv --stream 1 --dts-native-mix --presentation 0 --dts-mix-drc 35 --adapt-bed --target 2.0 -o mix.wav
```

[TS 102 114 表 7-12、7-13](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=110)定义各级的系数来源和压缩上限。

| `nuControlMixerDRC` | 已混合的低编号资产 | 当前资产 |
| --- | --- | --- |
| 0 | 自身系数 | 原电平 |
| 1 | 原电平 | 自身系数 |
| 2 | 自身系数 | 自身系数 |
| 3 | 两路共用当前级的 `nuCustomDRCCode` | 同左 |

模式 0 至 2 取请求比例与码流上限的较小值。上限依次为 0%、15%、30%、45%、60%、75%、90% 和 100%。模式 3 按请求比例应用共用系数，要求该资产声明帧压缩系数。增益码 `c` 对应 `(c − 127) / 4` dB。按百分数 `p` 缩放后，线性增益为 `10^((c − 127) × p / 8000)`。例如请求 80%、上限 60% 时，−6 dB 变为 −3.6 dB。

- 当帧省略混音元数据时，路由和后级增益沿用上次设置，压缩恢复为模式 2、上限 100%。
- 优先读取 ExSS Rev2，其次为 ExSS 帧系数。跨 ExSS 混音按资产读取 Rev2，即使主资产所在层省略混音布局，后续层也会应用该资产的压缩系数。使用 Core 解码的资产可在两者都缺省时读取 Core Rev2AUX 或子帧 RANGE。Rev2 版本 1 每 256 个参考时钟刻度提供一个系数，按输出采样率映射到 PCM。缺省系数和高于版本 1 的 Rev2 采用单位增益。主轨仅解码 Core 时，次解码器音频另按有效的 ES 下混系数缩放。
- 低编号资产的曲线相同时，在已有混音上逐级施加增益。曲线不同时，OOA 在各路合并前计算后续各级的压缩量，每级先取自身上限，同一系数的增益按 dB 相加。自定义共用增益仍在指定级生效。这是 OOA 的逐资产计算规则，[合成信号](../../tests/dts_exss_mix.py)按独立公式核对，厂商舍入规则待验证。

`ooa inspect` 和宿主接口按交付帧报告 [`exss_drc`](../HOST_API.md#exss-0-多资产混音)。`ooa streams decode` 在输出摘要中合并全部交付 AU 的系数来源掩码，预卷仅更新解码历史。

### 混音中的 XLL 延迟

例如，电影原声和评论各有一条 XLL 码流，原声需要缓冲一个 AU，评论需要两个 AU。播放器从两条码流的同一时间点开始读取。按[第 115 至 117 页的缓冲和切流规则](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=115)，每条资产有自己的接收缓冲。描述符换序时，缓冲和滤波历史跟随逻辑资产 ID。

| 时间 | 带 Core 的原声 | 独立 XLL 评论 |
| --- | --- | --- |
| AU 0 | 兼容 Core | 等待静音 |
| AU 1 | XLL 主床 | 等待静音 |
| AU 2 | XLL 主床 | XLL 评论 |

默认播放保留片头。等待时，Core 或 ES 的采样率和扬声器布局须与完整资产一致。主轨实际使用带 ES 下混系数的 Core 时，副轨按该系数缩放。恢复 XLL 后停止这项缩放。独立 XLL 切换流 ID 时仅该资产静音，在首个可播放 AU 淡入。

若要从所有活动 XLL 资产都已就绪的第一个 AU 起播，可按以下方式导出上例。等待期间仍处理其他轨道、Core 残差参考、矩阵和增益历史。

```sh
ooa render film.mkv --stream 1 --dts-native-mix --presentation 0 --dts-start-at-xll --target 2.0 --adapt-bed -o mix.wav
ooa streams decode dts-mix film.mkv mix.f32le --coded-stream 1 --presentation 0 --preroll 2
```

兼容声道与完整资产的时钟或布局不同时，起播需要预卷。例如 48 kHz Core 配 192 kHz 主床，或 5.1 Core 配 7.1 主床。容器剪辑已完整裁去等待段时，文件工具自动预卷。其他情况下，`ooa tracks` 在该节目下给出 `dts_start_option`。按扬声器声道床建立预卷矩阵或安排独立 XLL 声道床静音，需要 ExSS 声明完整的扬声器组。中途切流仍需保持可交付的时钟与布局。

`ooa inspect` 按交付帧列出 [`exss_xll` 的四个掩码](../HOST_API.md#exss-0-多资产混音)。`ooa streams decode` 输出各掩码在正式交付期间的按位或。`fallback_units` 统计至少一条资产使用兼容信号的 AU，`xll_muted_units` 与 `xll_fade_in_units` 只统计整组静音与整组淡入。正式输入中始终处于初始等待的 XLL 资产，在退出或结束读取时报告截断，已进入转换器等待交付的组也计入正式输入。只在预卷期间活动的资产可以在首个正式 AU 之前或该 AU 起点退出。

### 异频资产

一个 AU 中的各路资产共用 ExSS 参考时钟，解码后的 PCM 时长须相同。混音器按[首个 AU 中最低活动逻辑 ID](#分段切换混音资产)的采样率输出。ABI 1.49 支持 48 ↔ 96 kHz，1.50 追加 44.1 ↔ 88.2 kHz。1.94 起，同一行内的资产可双向转换，也可同时混合多种采样率。连续活动的同一逻辑资产保持采样率固定。

| 参考时钟 | ExSS 资产采样率（kHz） | 低采样率端前瞻 L | Kaiser β | 通带上限占低采样率的比例 |
| --- | --- | --- | --- | --- |
| 32 kHz | 8、16、32、64、128 | 40 | 10.06 | 20/48 |
| 44.1 kHz | 22.05、44.1、88.2、176.4 | 72 | 10.5 | 20/44.1 |
| 48 kHz | 12、24、48、96、192 | 40 | 10.06 | 20/48 |

11.025 kHz 由前置 Core 头声明。它可作为 44.1 kHz 族的隐式主资产，其他四档转到 11.025 kHz。ExSS 资产描述符缺少该频率的编码。各编码器与解码器的帧长、声道及残差约束仍然适用。例如 8 kHz Core 的 256 个样本和 128 kHz MA 的 4,096 个样本均占 1,024 个 32 kHz 时钟周期。

**128 ms 的 Express 节目。** 32 kHz 参考时钟的 4,096 个刻度可同时容纳 8、16、32 kHz 的常规帧和 12、24、48 kHz 的[延长帧](#express-采样率与带宽)。例如常规 32 kHz 的 4,096 个样本可与延长 24 kHz 的 3,072 个样本混合。常规 24 kHz 的 2,048 个样本时长较短，读取器拒绝该组合。两族之间的[转换器](../../src/dts/clock_resampler.cpp)在采样率的最小公倍数上定位样本，按低采样率两侧各取 40 个周期的 Kaiser 窗，β 为 10.06，截止频率为低采样率的 11/24。各输出相位分别归一为单位直流增益。详见[独立变换与混音对照](dts-independent.md#express-的-128-ms-多资产节目)。

[C 接口](../HOST_API.md#exss-0-多资产混音)和 [Python](../PYTHON.md#exss-异频混音) 需显式启用转换。`ooa streams decode dts-mix` 及 `ooa inspect`、`ooa render` 的 `--dts-native-mix` 自动启用。`exss_mix_lookahead_samples` 按**输出**样本报告各路最大前瞻。设两路采样率之比为 R（高除以低），降采样前瞻为 L，升采样为 ⌈R × L⌉。例如 24 kHz 转到 32 kHz 需 54 个输出样本。同时将 44.1 和 88.2 kHz 转到 176.4 kHz，前瞻分别为 288 和 144，报告 288。

[同族转换器](../../src/mix_resampler.cpp)在高采样率端使用 2RL + 1 个抽头的对称 Kaiser 窗 sinc 滤波器。阻带从低采样率端的奈奎斯特频率开始，截止频率位于通带上限与阻带起点的中点。升采样的 R 个相位各自归一为单位直流增益，低采样率端第 k 个样本与高采样率端第 Rk 个样本对齐。每路直接转换一次，混音器补偿滤波前瞻，保持音频起点和总时长。

- 转换在[混音前压缩](#混音前动态范围压缩)、声道缩放和矩阵之前进行。DRC 系数、C.7 线性过渡和后级增益都按输出采样率的 PCM 计算，与同频资产一致。
- 异频混音保留一组音频，收齐下一组时交付。普通节目每组一个 AU，[分片 Core](#内嵌-core-分片) 在各路共同边界分组。结尾按静音延拓滤波窗口，排出最后一组。
- 预卷 AU 同样送入转换器以建立滤波历史，初始等待期间的 XLL 预卷按完整 AU 的时长推进滤波器。显式静音的资产在重采样后保持静音，避免下一帧的声音进入静音末尾。

全程同频的节目在本组收齐后立即输出，前瞻为 0。`ooa streams` 仅在发生转换时给出 `"exss_resampled":true` 和前瞻样本数。`ooa tracks` 列出探测到的节目前瞻。`ooa inspect` 和 `ooa render` 在输入信息中报告首个交付组的前瞻，`ooa inspect` 另逐组报告。

[验证记录](../VALIDATION.md#exss-异频混音)列出滤波器频响、逐声道 PCM、预卷、快照和容器回读结果。滤波器参数属于 OOA 的混音规则。

### 附加独立节目

同一条流的各资产共用 [ExSS 帧时长](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=286)。例如 48 kHz 参考时钟的 512 个周期对应 44.1 kHz 下的 470.4 个样本。OOA 在两个独立节目的 PCM 输出端提供 44.1 与 48 kHz 之间的转换。

```sh
ooa streams decode dts-mix main.dts mix.f32le --presentation 0 --external second.dtshd --external-presentation 1
```

`--external FILE` 指定第二条裸流或 `.dtshd` 文件，`--external-presentation N` 选择其中的节目，默认 0。`--coded-stream` 只对主输入生效。以下规则由 OOA 定义。

- 两路分别按 `dts-mix` 解码，第二路同样需要两份以上的活动资产。`--mix-drc` 对两路都生效。
- 两路按编码顺序解码，从各自交付的第一个样本对齐。起点独立于 ExSS 时间码和容器剪辑，包含 `.dtshd` 的 `AUPR-HDR` 延迟区间。
- 第二路的每个扬声器以单位增益加到主混音中身份相同的声道。主混音缺少其中任一扬声器时返回 `unsupported_dts_external_mix_speakers`。
- 采样率、布局和总长取自主节目。第二路较短时，其后只有主混音。较长时，超出部分不输出，计入 `trailing_frames`。
- 采样率相同时直接相加，44.1 与 48 kHz 之间先转换再相加，其他组合返回 `unsupported_dts_external_mix_clock`。
- `--preroll N` 跳过主节目的前 N 个 AU，按主资产的解码帧数定位第二路，支持在 Core 分片组内结束预卷。第二路从头解码以保留历史，转换器只接收所需窗口内的样本。

[转换器](../../src/dts/clock_resampler.cpp)以 7,056 kHz 公共时钟的整数刻度表示每个样本的时刻，44.1 kHz 每个周期 160 刻度，48 kHz 每个周期 147 刻度，不累计浮点相位。滤波器沿用 44.1 kHz 族的窄带参数：两侧各覆盖 72 个 44.1 kHz 周期，Kaiser β 为 10.5，通带上限 20 kHz，阻带从 22.05 kHz 起，截止频率 21.025 kHz。升采样有 160 个相位，降采样有 147 个，每个相位归一为单位直流增益。滤波器对称并与样本时刻对齐，群延迟为零。N 个输入样本转换为 ⌈N × 输出采样率 ÷ 输入采样率⌉ 个输出样本，结尾按静音排空。升采样的前瞻为 72 个输入或 79 个输出样本，降采样为 79 个输入或 72 个输出样本。

摘要的 `external` 字段按两种采样率计数。

- 第二路的 `sample_rate` 和 `frames` 采用所选节目的输出时钟。节目内部异频混音时，`exss_mix_lookahead_samples` 按此采样率计数。
- `mixed_frames`、`trailing_frames` 和跨族转换的 `lookahead_samples` 按最终输出采样率计数。前瞻表示滤波器需要的未来样本，输出时间戳保持对齐。

[文件 ABI 1.2](../FILE_IO.md#文件混音与分支播放) 与 [Python](../PYTHON.md#dts-exss-混音) 可直接接收 PCM。命令行使用 `ooa streams decode dts-mix`。[转换器测试](../../tests/dts_clock_resampler_tests.cpp)和[节目测试](../../tests/dts_exss_external_mix.py)的结果见[验证记录](../VALIDATION.md#exss-附加独立节目)。

### 混音范围

需启用原生 Core，并具备各参与资产所需的解码器。各资产的每 AU 时长须相同，采样率相同或符合[异频资产](#异频资产)的规则，连续活动的资产保持编码方式和声道身份。主轨和补充资产可按[分段切换规则](#分段切换混音资产)更换。直接映射的 XLL 资产取主声道床，类型 `000` 的补充资产按[矩阵输入规则](#由矩阵分配的补充信号)提供信号。支持[跨子流节目](#跨子流节目)和资产内的 [XLL 替换组](#xll-替换声道集)。`bExternalMixFlag` 所述的导出资产外部混音待支持，独立的第二条流见[附加独立节目](#附加独立节目)。输出为具名声道，HD 对象呈现另用专门入口。

[离线测试](../../tests/dts_exss_mix.py)用 OOA 分别解码的单资产波形和自写整数母带计算逐样本期望值，覆盖 Core、HRA、带 Core 的 MA、独立 XLL 和 Express，包含三路混合、资产换序、矩阵继承、兼容 Core 传输、MKV、普通与分片 MP4 的裁剪和跳转。商业发行流和厂商混音器互通仍待核验。

## 原生 DTS Express

[残差层边界](dts-express-residual.md)说明 Grid1 和 TS2 的三字节零前瞻、重排编号与独立编码器的逐路对照。已知 LFE 编码精度与节目声明不同时，`ooa inspect` 和 `ooa render` 可用 `--dts-native-express --lbr-lfe-bits 16|24` [指定预测位宽](dts-express-residual.md#指定-lfe-预测位宽)。连续渲染与 `--ranges` 的检查点保留相同选择。

`ooa streams decode dts-express` 解码独立 ExSS 0 中的一个 LBR v8 资产，交付 `backend_profile=native_express` 的交织 float32 PCM。使用[标准表生成器](../../third_party/etsi/README.md#dts-express-解码表)或 SDK 的 `--with-dts-core` 选项。构建和解码均可省略 FFmpeg 与 Core VQ 测量文件。[C 接口](../HOST_API.md#原生-dts-express)选择 `OOA_DTS_NATIVE_EXPRESS_V1`，Python 选择 `native_express_v1`。

### Express 内嵌立体声

带 `LBR_FLAG_STEREO_DOWNMIX` 的资产在前两个编码声道存放独立混音。按 [ETSI TS 102 114 §9.6.6.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=188) 选择这对声道可直接取得 FL 和 FR。解码器按完整编码声道数读取共享音调与量化参数，只合成混音声道的音调、残差和滤波历史。两种呈现均核对帧边界、校验和与 ECS 选择信息。独立混音可在原声道床的环绕残差层缺失时使用。

6.1、7.0、7.1、8.1 原件可选择标志 `0x20` 的独立混音。音调索引覆盖全部编码全频信号，包括两路混音在内最多十路。位于后部的原声道也可作为主音调，通过幅度差和相位差影响左右两路。宽声床可按[外部指定的顺序](#express-编码槽与多声道混音)导出。自动判定原声道顺序和第二路 LFE 的路由仍待验证。

```sh
ooa streams decode dts-express-stereo input.dts stereo.f32le
ooa tracks film.mkv
ooa render film.mkv --stream 1 --dts-native-express-stereo --presentation 0 --target 2.0 --output stereo.wav
```

`ooa streams` 报告 `backend_profile=native_express_stereo`。完整 CLI 的 `tracks` 在试解成功的轨道或节目上列出 `dts_embedded_stereo_option`。多节目按索引选择，每个节目限一个独立资产。普通双声道流用 `dts-express`，显式请求缺失的内嵌混音会返回 `unsupported_dts_lbr_missing_stereo_downmix`。

[合成码流](../../tests/dts_express.py)给混音和原声道床分配不同频率，再与独立编码的立体声逐样本比较。八帧混音音调与 FFmpeg 9.1 独立进程的左右声道对照得到 42.82 至 43.36 dB 信噪比。[容器测试](../../tests/dts_express_container.py)覆盖 MKV 内的资产换序、普通及分片 MP4 的编辑与跳转。商业发行流待验证。

### Express 跨帧音调和共享子带

[跨帧对照](../../tests/dts_lbr_reference_extra.py)在 8、12、16、22.05、24、32、44.1、48 kHz 各生成两条 11 AU 序列，覆盖 5.0、5.1 和内嵌立体声。每条序列包含五种时间分辨率、主声道轮换、两帧包络尾部和一帧静音。16 条序列共 1,622,016 个声道样值。以 FFmpeg 9.1 输出为参考，帧长 1,024、2,048 和 4,096 时的最低逐声道信噪比分别为 31.19、37.66 和 44.44 dB。带内嵌立体声和仅含声床的两种写法，原声床输出逐位一致。

[直接变换对照](../../tests/fixtures/dts_lbr_tonal_reference.py)从 [TS 102 114 V1.6.1 表 9-41 至 9-43](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=191)读取幅度、包络和校正系数。按表 9-13 延迟 11 个子帧，每个子帧分两个变换块。以八个相位码表示一周，从包络峰值分别计算各块相位，在整段时间轴上直接计算 IMDCT 与重叠相加。4,096 帧长采用表 9-51 的长窗，较短帧沿用 OOA 的半样本窗函数。去掉 LFE 后共 1,576,960 个声道样值，与 OOA 的最低逐声道信噪比为 144.33 dB。

**长窗取样。** 令 $M$ 为半窗长度，$0 \le j < M$。[OOA](../../src/dts/lbr_synthesis.cpp) 取 $u=\sin^2(\pi(j+1/2)/(2M))$，窗值为 $\sqrt{10u^3-15u^4+6u^5}$。$M=128$ 时与[表 9-51](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=195)的最大绝对差小于 $4.09\times10^{-11}$。其他长度沿用半样本中心，使相邻窗重叠处的平方和为 1。

[FFmpeg 9.1](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dca_lbr.c#L954-L970) 对常规帧按 $128/M$ 的步长抽取[自己的长窗表](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dcadata.c#L9061-L9094)。把上式中的 $1/2$ 换成 $M/1536$ 即可近似这一取样，表值最大绝对差小于 $3\times10^{-8}$。以同一批常规帧的 FFmpeg 输出为对照，只改取样位置时，最低逐声道信噪比为 56.92 dB。只将幅度码 $L$（38 至 41）改按 $2^{L/2-1.75}$ 换算时为 31.29 dB。两项同时调整后为 130.55 dB。采用独立单音实测窗和相同幅度换算时为 127.64 dB。该模型仅用于分析外部解码差异。

共享子带测试在八个采样率下分别激励 4 至 7 号子带，编码带数均为 8。每对流只交换第二组平衡码的左右顺序。32 对流共 983,040 个声道样值。按各自分组计算直接变换，OOA 与 FFmpeg 9.1 对应的最低逐声道信噪比分别为 139.92 和 33.65 dB。

| 采样率 | 子带 4、5 | 子带 6、7 |
| --- | --- | --- |
| 8、16、32 kHz | 两实现各自的 PCM 均保持原值 | OOA 左右声道均方根之比从 0.420448 变为 2.378414，FFmpeg 的 PCM 逐字节不变 |
| 12、22.05、24、44.1、48 kHz | 两实现各自的 PCM 均保持原值 | 两实现的左右声道均方根之比均从约 0.42 变为约 2.38 |

[表 9-23](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=172)从子带 2 开始，每四带读取一组。OOA 按此边界应用增益。FFmpeg 9.1 的响应符合从 2 kHz 分界处开始分组，在 8、16、32 kHz 下该分界位于子带 4。32 kHz 下交换平衡码后，第 6、7 带在两实现间的左右声道信噪比分别为 −2.81 和 4.75 dB。标准中合成分组的含义仍待独立编码器或厂商 PCM 核实。

### Express 共享带增益

[表 9-23](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=172)给出四位最小值与 [stGrid 变长码](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=202)之和 $c$。OOA 的线性增益根据 [FFmpeg 9.1](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dca_lbr.c#L1597-L1620) 的[双声道脉冲响应](../../tests/dts_lbr_short_grid.py)确定。右路保持单位增益，左路逐 AU 改变增益，两个脉冲均落在前 32 点过渡结束后。

令 $r=\lfloor c/2\rfloor$。码 0 和 1 对应单位增益。码 2 至 31 的偶数码放大 $2^a$ 倍，奇数码衰减为 $2^{-a}$ 倍。$r\leq10$ 时 $a=r/2-1/4$，其后 $a=r-21/4$。例如码 30 的左右幅度比约为 861.078。码 32 沿用该峰值，码 33 的增益为 $2^{-10.75}$，码 35 的目标增益为零，保留 32 点过渡。码 34 和大于 35 的码超出[系数索引](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dca_lbr.c#L496-L508)范围，OOA 返回 `unsupported_dts_lbr_balance`。

35 个有效码在 48 kHz 八带模式下共输出 286,720 个声道样值。逐 AU 带同步字和交替省略同步字的 OOA 输出逐位相同。对每一帧，用左路与增益乘右路的差计算相对均方根误差。非零增益下 OOA 的误差小于百万分之一。FFmpeg 9.1 的最大偏差出现在码 33，[最小非零系数](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dcadata.c#L9049-L9059)乘以 32 得到的增益约为 0.00058240，较指数公式高约 0.30%。两者均在码 35 的左路输出全零。

**连续脉冲与替代噪声。** [32 带对照](../../tests/dts_lbr_reference_extra.py)在第 4 带每帧放置九个正负脉冲，含首末样本。左路逐帧使用上述 35 个码再回到单位增益，右路按 16 点区间改变极性。第 28 至 31 带由解码器补入替代噪声。分别输入原脉冲、反向脉冲和零码，输出记为 $P_+$、$P_-$ 和 $P_0$。下表按每条 36 AU 的单次输出统计样值数，列出与直接变换参考比较的最低逐声道信噪比。

| 解码器与时钟 | 声道样值数 | $P_+-P_0$ | $(P_+-P_-)/2$ |
| --- | ---: | ---: | ---: |
| OOA 32 kHz 常规帧 | 294,912 | 147.81 dB | 148.75 dB |
| OOA 48 kHz 延长帧，2/3 带宽 | 442,368 | 147.83 dB | 148.79 dB |
| FFmpeg 9.1 32 kHz，按其长窗偏移计算参考 | 294,912 | 93.78 dB | 140.19 dB |

从第 10 带起，遇到整带缺失时，[FFmpeg 9.1](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dca_lbr.c#L1442-L1478) 按 $0.5+0.25\sum_{b=2}^5 |x_b|$ 调制替代噪声，$x_b$ 为同一时刻的反量化样本。脉冲变号保持噪声幅度，改为零码则改变噪声幅度。半差可分离脉冲响应。[第 9.6.3.6 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=184)给出伪随机替代值的范围。OOA 按子带编号设定替代值的峰值，再应用增益网格。

### Express 延长帧与续帧

[直接变换对照](../../tests/dts_lbr_reference_extra.py)覆盖[带宽表](#express-采样率与带宽)中的六种延长帧组合。每条自写流含 11 个 128 ms 的 AU，依次轮换初始化头、仅同步头和无同步字续帧。首帧提供 ExSS 静态字段。前八帧使用五种长度的音调，原声床前左第 0 带末点和前右第 1 带首点另有正、负残差脉冲。按编码带数归一化残差，在输出时钟上直接计算短 MDCT、长 IMDCT 和重叠相加，窗函数沿用 OOA 的半样本约定。

5.0 与内嵌立体声合计 1,655,808 个声道样值，最低逐声道信噪比 144.14 dB。预卷八个 AU 后的三帧与连续解码的同一区间逐位相同，涵盖无同步字起点、跨帧尾音与静音。该组使用数学参考，FFmpeg 的[常规帧投影](../TRANSPORT_API.md#独立-exss-软件接收)另行统计。

省略 `--etsi-pdf` 可单独运行常规帧解码器对照及共享子带测试。直接变换、延长帧和差异诊断使用 NumPy、`pdftotext` 和[固定版本的标准 PDF](../../third_party/etsi/dts-pinned.json)。

```sh
python3 -B tests/dts_lbr_short_grid.py build-core/ooa_streams --ffmpeg ffmpeg
python3 -B tests/dts_lbr_reference_extra.py build-core/ooa_streams --ffmpeg ffmpeg --etsi-pdf /path/to/ts_102114v010601p.pdf
```

### Express 节目选择

`ooa streams inspect dts` 在带静态字段的 AU 上列出 `presentations`。每个节目的 `asset_mask` 按资产 ID 编号，位 0 对应 `assets[].index=0`。例如掩码 2 选择 ID 1，即使它存放在第一项。节目和资产的语义见 [TS 102 114 第 7.5.2 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=99)。

```sh
ooa streams inspect dts programme.dts
ooa streams decode dts-express programme.dts music.f32le --presentation 0
ooa streams decode dts-express film.mkv commentary.f32le --coded-stream 1 --presentation 1
```

`--coded-stream` 选择容器轨道，`--presentation` 选择该轨道的 ExSS 0 节目，两个编号都从 0 起算。多节目或多资产时需指定节目。每个所选节目必须只启用一个独立 LBR 资产。解码按逻辑 ID 延续预测和滤波状态，支持资产表换序。选中资产 ID 改变或其帧校验失败时停止导出。`ooa streams` 保留编码顺序和编辑区间外的音频。

[ABI 1.24](../HOST_API.md#原生-dts-express) 和 [Python](../PYTHON.md#dts-express-节目选择) 支持在创建读取器时选择节目。完整 CLI 可先用 `tracks` 查看容器内的 `dts_presentations`，再组合 `--stream` 与 `--presentation`。例如第 2 条流中节目 0 为 5.1、节目 1 为立体声时，可分别导出两个节目。

```sh
ooa tracks film.mkv
ooa inspect film.mkv --stream 1 --dts-native-express --presentation 0
ooa render film.mkv --stream 1 --dts-native-express --presentation 0 --target 5.1 --output main.wav
ooa render film.mkv --stream 1 --dts-native-express --presentation 1 --target 2.0 --output stereo.wav
```

同一 AU 内各节目的持续时间相同，采样率和帧长可以不同。`sample_rate` 表示所选节目的 PCM 采样率，显式选节目时另以 `container_sample_rate` 记录容器声明。裸流省略 `--stream`。`--ranges` 的起点和长度按所选节目的编辑后样本计，双耳目标要求所选节目为 48 kHz。

- Matroska 轨道采样率须匹配其中一项资产。[Matroska 时间处理](../HOST_API.md#matroska-时间处理)按所选节目的采样率换算 `DiscardPadding`，每个 Block 应用一次。轨道级 `CodecDelay` 从原始纳秒值直接换算到所选节目的 PCM 时钟。例如 48 kHz 轨中的 96 kHz 节目，31,250 ns 对应 3 个样本。
- 普通和分片 MP4 的多资产轨按 [TS 102 114 附录 E](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=283) 使用 `dtsh`，`ddts` 设置 `MultiAssetFlag`。读取器按首项资产核对采样率，按所选节目的帧时长核对持续时间，再将编辑区间换算到所选时钟。

每项资产的 `lbr.header` 标识初始化、仅同步或延续帧。`init` 带有版本、采样率、扬声器掩码、带宽、原始及缩减后码率、立体声与多声道下混标志。`samples` 是按 LBR 初始化参数推算的每声道样本数。若同时有 ExSS 静态时钟，`duration_matches_exss` 将这个时长与 `exss_ticks / exss_clock_hz` 比较。冲突时仍能查看声明，解码器会拒绝该节目。

`ecs_bytes` 是嵌入声道集的载荷字节数，零表示缺省。块长度或校验和异常时以 `chunk_error` 记录原因。结构检查独立于解码表，`multichannel_downmix=true` 仅表明码流声明了多声道下混。只置多声道标志且 ECS 非空时，`ecs_downmix` 按[系数语法](#express-多声道下混系数)逐帧列出编码值，同步与延续帧按逻辑资产编号沿用本次读取中最近的初始化头。资产描述符换序时，各自的标志与扬声器掩码随编号保留。

### Express 采样率与带宽

[读取器](../../src/dts/lbr.cpp)从首帧的 ExSS 静态字段和 LBR 初始化取得扬声器、采样率及帧长。后续可只传同步头或沿用原有同步。支持 16、24 位，扬声器组为前置左右、前中置、环绕左右和可选 LFE。完整 5.1 的顺序为 FL、FR、FC、LFE、Ls、Rs。重置后需重新提供初始化帧。

[带宽标志](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=158)决定编码频带。[LBRDurationMod](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=283)描述 2/3 与 1/3 带宽的时长修正。下表按输入采样率依次列出每声道、每个 AU 的输出样本数。各档输出均保持原采样率。

| 编码带宽 | 采样率（kHz） | 每声道输出样本数 |
| --- | --- | --- |
| 全带宽 | 8、12 / 16、22.05、24 / 32、44.1、48 | 1,024 / 2,048 / 4,096 |
| 1/2 | 8、12 / 16、22.05、24 / 32、44.1、48 | 1,024 / 2,048 / 4,096 |
| 1/4 | 16、22.05、24 / 32、44.1、48 | 2,048 / 4,096 |
| 1/8 | 32、44.1、48 | 4,096 |
| 2/3 | 12 / 24 / 48 | 1,536 / 3,072 / 6,144 |
| 1/3 | 12 / 24 / 48 | 1,536 / 3,072 / 6,144 |

[帧长](../../src/dts/lbr_clock.hpp)需与 ExSS 参考时钟精确对应。设每帧输出 $S$ 个样本，编码带宽比例为 $r$。OOA 按 $Sr/128$ 个子带读取残差，最少四带。例如 12 kHz、1/3 带宽的帧含 1,536 个输出样本、四个编码带，对应 32 kHz 时钟下的 4,096 个刻度。其子带间隔与 8 kHz、1/2 带宽相同，输出变换的半窗长度分别为 48 和 32。

四带模式的峰值子带为 0 至 3。高优先级层给出前两带，TS1 处理第 2、3 带（从零计）。采样率为 $f_s$ 时，子带间隔为 $64 f_s/S$。间隔为 500 Hz 时，TS1 中的两带分别编码左右声道。间隔为 689.0625 或 750 Hz 时，TS2 可提供独立的右声道，缺失时沿用主声道。

四带规则按 [表 9-22 至 9-27](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=172)和第 9.6.3.3.5、9.6.3.3.6 节限定。表 9-22 仍列出超出四带范围的第 4、5 带，表 9-23 保留一个 Grid3 均值，正文则从第 4 带开始映射 Grid2 和 Grid3。OOA 只读取实际编码带，Grid2 限八个零标志。Grid1 包络后可使用零填充，或在零填充前写入中性均值码 `11`。

[四带时钟对照](../../tests/dts_lbr_short_grid.py)按这一约定验证 8 至 24 kHz 的六种四带组合。每组前三帧在左右声道的各个子带分别编码脉冲，第四帧排出滤波尾音。共 77,824 个声道样值，与直接变换参考的最低逐声道信噪比为 140.83 dB。预卷两个 AU 后从无同步字续帧开始的 PCM 与整段解码逐位一致。四带码流的独立编码器互通仍待核对。

### Express 四带空间网格

有共享带时，独立立体声、内嵌混音和多声道节目中的每个声道对都可携带四带空间网格。读取器分别按有、无 Grid3 均值的语法解析两个最小值和每侧四个增益。共享带每 32 点过渡到下一个增益，以上帧的最后一组增益为起点。TS2 完整编码的右声道优先使用自身残差。

首对还可按[表 9-23](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=172)为其余每个全频声道写入一个四位最小值和四个变长码。两种读法都须核对到最后一个声道及字节对齐。只有一种读法成立时才应用增益，[增益码](#express-共享带增益)支持 0 至 33 和 35，含均值的分支要求中性值。长零填充也可能构成合法增益，遇到歧义返回 `unsupported`。

原声道床接受缺省或按表 9-23 逐声道读取时全为零码的附加网格。[V1.3.1 §9.4.8.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=156)把各路最小值集中写在变长码之前。两种顺序可在同一字节边界得到不同的增益，跨组增益仍待独立码流核实。非零附加码返回 `unsupported_dts_lbr_spatial`。显式选择内嵌立体声时，附加网格只参与语法判定。首对混音使用自己的两组增益。

[三声道脉冲对照](../../tests/dts_lbr_short_grid.py)覆盖 12、22.05、24、44.1 和 48 kHz。LBR 分量每帧固定 512 字节，对应 44.1 或 48 kb/s，另有 36 字节 ExSS 头。[同步字间距](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=115)覆盖 1、2、4、8 个 AU。每条流含 10 个 AU，前置左右在固定增益与四个不同增益间逐帧交替，中置独立编码。附加网格缺省和全零码两种写法的 PCM 逐位相同。按每条流一次输出计，共 399,360 个声道样值，最低逐声道信噪比为 136.79 dB。

FFmpeg 9.1 的外部对照使用同频八带投影，第 4 至 7 带显式编码零样本。按编码带数将参考幅度除以 $\sqrt{2}$ 后，前置两路最低 33.65 dB，中置最低 29.35 dB。四带原流与低分辨率附加网格仍待独立编码器验证。

### Express 四带次路增益

[TS 102 114 V1.3.1 §9.4.8.3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=157)在 TS2 的次路 Grid1 包络之后列出 Grid3 均值。[V1.6.1 表 9-25、9-26](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=173)在此处直接进入 Grid2。四带模式支持省略均值或写入中性值 16。按[表 9-60](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=202)，连续四位零解出 13，中性值的直接码 `11` 和转义码均可与 Grid2 的八个零标志区分。两种写法均须提供完整的八个标志。以八个零标志开头时按省略均值处理，这种前缀与旧语法中的非中性值 13 存在歧义。

[五声道测试](../../tests/dts_lbr_short_grid.py)在 12、22.05、24、44.1 和 48 kHz 下逐帧切换次路均值的写法。环绕第 2 带先按左右各自的包络缩放，再交换两路并按 16 点区间反相。第 3 带随 TS2 的可用长度切换独立残差和共享带增益。对照直接变换逐路核验，预卷后输出与连续解码相同。

### Express 内嵌混音的残差替换

[嵌入立体声](../../src/dts/lbr_downmix.cpp)占用开头两个编码声道。原始声道按 ECS 表逐子带、每 32 个时域样本选择本地、混音左或混音右。目标声道使用自己的增益包络和预测历史。默认呈现只输出原始声道床。支持直接码、逐样本变长码和成组量化。完整本地带连续打包 128 个样本。部分借用时，每段本地 32 个样本独立打包，三级量化使用 7 个八位码字，五级量化使用 11 个七位码字。末组的多余数字只在本段内丢弃。借用区间可以跨越目标声道的两个 16 点立体声处理区间。借用源需在该区间提供独立残差。两路均完整的高带仅在 LR 置位时交换，单独的 MS 位保持原值。实际源交换或中侧变换仍需独立编码器核对。

按 [TS 102 114 V1.3.1 §9.4.8.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=158)，编码槽位决定第二遍传一路还是两路，重排后的目标带决定是否再次读取 MS 标志。共享槽的主路可借用完整的残差片段。若次路本身也声明了借用，则它必须完整交付。双路槽缺少配对数据时返回不支持。

在共享带中，次路取主路预测前的残差，再按声像标志决定极性。独立编码的声道先做线性预测，平衡增益随后作用于共享带。切回双路时，前 16 点使用上一帧给出的系数，历史取上帧最终的子带输出。显式编码的零残差允许预测延续，缺失的层跳过预测。这组顺序由[逐点递推](../../tests/dts_lbr_residual_tests.cpp)和 [FFmpeg 9.1](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavcodec/dca_lbr.c#L1490-L1509) 的信号对照验证。

### Express 多声道下混系数

[表 9-38](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=188) 定义了 ECS 的替换和系数两条分支。`inspect dts` 在仅置多声道下混标志 `0x40` 时，用 [LBR 结构读取器](../../src/dts/lbr_frame.cpp)逐帧报告 `ecs_downmix`。单独置位的立体声标志 `0x20` 对应替换分支。两个标志同时置位时，分支选择待确认，报告保留 `ecs_bytes`。

| 字段 | 读法 |
| --- | --- |
| `contributor_a`、`contributor_b` | 两个 4 位编码编号，保留码流顺序。按表中 `nFullbandChannels + (bMultichannelDownMix ? 0 : 2)` 的读法，多声道分支将含 LFE 的声道总数作为上限。A 越界返回错误，B 达到或超过上限时为 `null`。 |
| `contribution_db` | 四个 6 位无符号索引，按 [V1.3.1 §9.4.10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=160) 的 L→A、R→A、L→B、R→B 顺序列出。码 62、63 超出查表范围。[V1.4.1 表 9-57](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.04.01_60/ts_102114v010401p.pdf#page=190) 给出 V1.6.1 漏列的 55 号值 −34 dB。 |
| `scaling`、`scaling_db` | 5 位无符号索引。`shared` 将一项展开到全部位置，`per_channel` 逐项读取。按 V1.6.1 表 9-38 取全频声道数减 4，至少一项。 |
| `lfe_scaling_db` | LFE 标志与掩码均指示 LFE1 时，取末项缩放值。两者冲突或掩码包含 LFE2 时，`ecs_downmix.error` 给出原因。 |

以上 dB 数值来自[表 9-56 和 9-57](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=199)，0 号为 −200 dB，1 号为 0 dB。将表 9-38 条件中的 `=` 读作相等比较时，这两个缩放码都对应单位线性增益，其余缩放码按 `10^(-dB/20)` 换算。报告保留查表值。负 dB 描述幅度，波形极性须另行确定。

多声道系数分支按 [V1.3.1 §9.4.10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=160) 的 `uimsbf` 高位在前读取，末尾补零至字节边界。[V1.6.1 §3.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=20) 也以高位在前为默认位序。初始化头中的扬声器掩码和码率字段按 §9.3 读取小端值。立体声替换分支保留原有的低位在前读法。

V1.6.1 表 9-6 缺少 `LBR_FLAG_CS_IS_LAST_DOWNMIX` 的定义，这里采用四个贡献项。旧版缩放项数写作 `nInputChannels - 2`，新版按单独编码 LFE 的方式计算 `nChannels`。两版的计数关系及 `ContChOrderForDecode` 的下标仍待独立码流验证。

[合成 ECS 向量](../../tests/dts_lbr_downmix_tests.cpp)和[逐帧检查](../../tests/streams_cli.py)覆盖上述读法。默认解码器对 `0x40` 返回 `unsupported_dts_lbr_multichannel_downmix`。独立编码器或发行流仍需核对扬声器映射、极性、逆下混顺序、跨帧切换和 LFE 路由。

### Express 编码槽与多声道混音

`ooa streams decode` 提供下列离线导出方式。扬声器掩码给出声道集合，编码顺序由调用方依据输入来源指定。以下示例使用掩码为 `0x84b` 的原件，七个全频编码槽的已知顺序为 FL、FR、Lss、Rss、Lsr、Rsr、FC，LFE 使用独立块。

```sh
ooa streams decode dts-express-coded input.dts slots.f32le
ooa streams decode dts-express bed.dts bed.f32le --lbr-source-order FL,FR,Lss,Rss,Lsr,Rsr,FC
ooa streams decode dts-express multichannel.dts embedded.f32le --lbr-source-order FL,FR,Lss,Rss,_,_,FC
ooa streams decode dts-express-ecs-v1 multichannel.dts inverse.f32le \
  --lbr-source-order FL,FR,Lss,Rss,Lsr,Rsr,FC --lbr-contributors FC,_,Rss,_,_,Lss
```

| `backend_profile` | 信号与顺序 |
| --- | --- |
| `native_express_coded` | 按全频编码槽顺序导出，`speakers` 中对应位置为 `null`，存在 LFE 时置于末尾。`0x20` 先恢复被替换的片段，再导出原始槽并跳过两路混音。`0x40` 保留码流中的混音与附加信号。 |
| `native_express_ordered` | 普通或 `0x20` 资产。全频槽须与扬声器掩码一一对应，输出按 OOA 扬声器顺序排列。 |
| `native_express_embedded_51` | `0x40` 资产。用 `_` 跳过附加槽，保留未做逆混音的六路信号。[表 7-10 前的六声道布局说明](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=107)将 `0x84b` 的混音指定为 FL、FR、FC、LFE、Lss、Rss，其他原件需具备完整的 FL、FR、FC、LFE、Ls、Rs。 |
| `ooa_express_ecs_v1` | 显式选择 OOA 实验性 7.1 逆矩阵。仅接受 `0x84b`、`0x4f` 两种 7.1 布局、单独置位的 `0x40` 和共享缩放。 |

`--lbr-source-order` 只列全频槽。`--lbr-contributors` 单独按从零起的编码编号列出贡献目标，最多八项。上述示例将 0、2、5 分别绑定至 FC、Rss、Lss。有效编号必须在对应位置给出六路混音中的全频声道。输出摘要用 `lbr_source_order` 和 `lbr_contributors` 保留所选映射。`_` 在摘要中写作 `null`。两种 ECS 标志同时置位、LFE2、超过十路编码全频信号的输入均返回不支持。

[OOA ECS v1](../../src/dts/lbr_downmix.cpp) 采用独立数学约定。设 $D$ 为内嵌六路混音，$R$ 为 Lsr、Rsr 两路附加信号，$P$ 为恢复后的六路。每个 AU 在滤波后的 PCM 上计算

$$D=s(P+CR),\qquad P=D/s-CR.$$

共享缩放 $s$ 作用于全部六路，索引 0 和 1 取 1，其余取 $10^{\mathrm{dB}/20}$。矩阵 $C$ 的 A、B 两行分别使用左右两项贡献，索引 0 取 0，其余取 $10^{\mathrm{dB}/20}$。同一目标的贡献累加，缺省的 B 跳过。其余各行（含 LFE）均取零。系数在 AU 边界更新，附加两路保持原值。

[逐路测试](../../tests/dts_express.py)覆盖两种编码顺序、仅同步和无同步续帧、贡献目标切换、B 缺省和预卷。每组 6 个 AU 共 24,576 帧，编码槽和内嵌六路与相同信号的 5.1、立体声直传编码逐样本一致。重新混入附加两路后，六路与 $D$ 的最大绝对偏差低于 $3\times10^{-8}$。FFmpeg 9.1 拒绝 `0x40` 原流，对两份直传信号的逐路信噪比为 43.16 至 57.22 dB。[容器对照](../../tests/dts_express_container.py)覆盖 Matroska 内的资产换序。矩阵验证范围限于自写信号和上述数学约定。

### Express 的数值规则

- [音调](../../src/dts/lbr_tones.cpp)按五组时频分辨率读取主声道和各次声道的幅度、相位差。支持合并和分组传输。音调延迟 11 个子帧，最长包络延伸至后两个 AU。
- [残差](../../src/dts/lbr_residual.cpp)按声道对解析增益网格、时域样本及线性预测。按原始码率选择配置，量化等级跟随编码位置，再把样本分配到目标子带。可缩减的第二层时域块在完整码字处结束，缺失的高频样本使用可复现的噪声序列。噪声序列按读取器保存。[带 ECS 的原声道](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=169)在同一时频位置共用替代值，再分别应用各自的增益包络。新初始化头改变原始码率时重新选择 Grid3 的截止带，后续延续帧沿用该档位。
- [合成滤波器](../../src/dts/lbr_synthesis.cpp)将残差的短 MDCT 与音调谱相加，执行逆变换、加窗与重叠相加。短变换按编码子带数归一化，长变换按输出帧长选择 32、48、64、96、128 或 192 条谱线，采用 [OOA 的半样本窗](#express-跨帧音调和共享子带)。高频抵消的方向按独立子带脉冲的泄漏符号验证。极低电平、窗函数和噪声序列会造成与外部解码器的差异。
- [LFE](../../src/dts/lbr_lfe.cpp)使用帧内 ADPCM 预测和连续的十阶椭圆插值滤波器。48 kHz 下为 64 倍插值，通带至 120 Hz。表 9-36 和第 9.6.5.2 节对低采样率的倍数有不同描述。OOA 按块长选择 16、32 或 64 倍插值，常规帧使用 64 个差值，延长帧使用 96 个。低采样率的短块采用固定 64 倍插值。单个节目内保持相同倍数。低采样率 LFE 已核对独立数学向量，外部解码对照限 48 kHz。

[TS 102 114 第 9 章](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=155)中有几处需要结合码流判定。表 9-18 的转义宽度取三位字段加一，依据音调距离、幅度、相位和残差的直接码与转义码对照。表 9-59 的相位列和幅差列有重叠，重建码字和依据记录在标准表来源清单。表 9-24 中前八个量化位置的等级按实测的峰值子带选择器确定。这些规则的适用范围以测试向量为限。

## 原生 Core 与 XLL 残差

[原生 Core 解码器](../../src/dts/core.cpp)按流保存滤波器状态，能独立交付 Core PCM、含残差的兼容床、固定 7.1.4 和带对象的场景。构建时使用本地 [ETSI TS 102 114 V1.6.1 标准表](../../third_party/etsi/README.md#ts-102-114-的-dts-core-解码表)。下例仅需 C++20、CMake、Python 和 Poppler 的 `pdftotext`。

```sh
python3 -B tools/extract_dts_tables.py /path/to/ts_102114v010601p.pdf /tmp/ooa-dts-tables
cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DOOA_DTS_CORE_TABLES_DIR=/tmp/ooa-dts-tables
cmake --build build-core --parallel
build-core/ooa streams decode dts-core audio.dts core.f32le
build-core/ooa streams decode dts-xll-core audio.dtshd bed.f32le --preroll 1
```

| C 接口呈现 | 命令行 | 交付内容 |
| --- | --- | --- |
| `OOA_DTS_NATIVE_CORE_V1` | `ooa streams decode dts-core` | Core 本身的具名声道，摘要为 `native_core` |
| `OOA_DTS_NATIVE_MONO_A_V1`、`OOA_DTS_NATIVE_MONO_B_V1` | `ooa streams decode dts-mono-a` 或 `dts-mono-b` | ABI 1.41，选择 A 或 B，摘要分别为 `native_mono_a` 与 `native_mono_b` |
| `OOA_DTS_NATIVE_ES_V1` | `ooa streams decode dts-es` | ABI 1.19，解出独立后中置，摘要为 `native_es` |
| `OOA_DTS_NATIVE_96_24_V1` | `ooa streams decode dts-96-24` | ABI 1.19，使用 D.9 与 VQ 表，摘要为 `native_96_24` |
| `OOA_DTS_NATIVE_HRA_V1` | `ooa streams decode dts-hra` | ABI 1.20，使用含 D.2.2 的标准表和 VQ 表，摘要为 `native_hra` |
| `OOA_DTS_NATIVE_XLL_CORE_V1` | `ooa streams decode dts-xll-core` 或 `ooa render --dts-native-xll-core` | 完整 XLL 主床，摘要为 `native_xll_core` |
| `OOA_DTS_NATIVE_FIXED_HEIGHTS_V1` | `ooa streams decode dts-fixed-heights` 或 `ooa render --dts-native-fixed-heights` | [固定 7.1.4](#固定-714-的数值规则)，摘要为 `native_fixed_heights`。缺少四路高度扩展时返回错误 |
| `OOA_DTS_NATIVE_HD_OBJECTS_V1` | 完整 CLI 的 `ooa inspect` 或 `ooa render` 加 `--dts-native-objects` | [HD Objects v1](#dts-hd-objects-v1) 及扩展源。沿用逐点逆折叠和位置估算规则 |

Core、双单声道、XLL 主床、XXCH 和多资产混音支持[内嵌 Core 分片](#内嵌-core-分片)。ABI 1.48 起，固定高度和 HD 对象也可使用分片的 Core 参考。无 Core 的独立 XLL 主床使用[独立入口](#原生-xll-主声道床)。各呈现的能力查询见[宿主接口](../HOST_API.md#dts-的-c-接口)。

`ooa streams inspect dts` 逐 AU 报告 `audio_mode`、前置标志 `sumf` 和环绕标志 `sums`。筛选和差样本时，前置条件为 `audio_mode == 3` 或 `sumf`，环绕条件为 `sums`。结合 `core_extension_id` 和各资产的 `component_mask` 可定位候选 AU。组件声明仅表示存在该层，验证非零修正还需检查对应子带或参考 PCM。

**Core 信号。** 支持编码版本 0–7，AMODE 0 至 9。解码器处理线性、块码、Huffman、瞬态比例变化和联合编码，在合成前按 [TS 102 114 C.3.5–6](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=208) 的示例还原和差声道。主声道先合入 XBR 或 X96 修正，再在 32 或 64 个子带上还原左右信号。SUMF、SUMS 切换时，预测历史沿用编码顺序，合成滤波历史沿用扬声器顺序。兼容播放允许 AMODE 2 与 3 在相同采样率和声道配置下交替。两者都交付左右声道，AMODE 3 恢复和差。切换到 Lt/Rt 或双单声道仍需重新选择呈现。LFE 按 D.8 的 512 抽头滤波器进行 64 或 128 倍插值。输出处于播放增益之前。Core 的旧 CRC 字段按位宽跳过，子组同步字和样本总数参与校验。带内嵌 XCh、X96 或 XXCH 的输入可显式选择 `dts-core`。解码器在最后一个主声道同步字之后校验扩展边界，输出主声道的采样率和布局。选择 `dts-hra` 可按扬声器掩码解出内嵌或外置 XXCH 的扩展声道。

**XCh。** AMODE 9 的内嵌 XCh 使用主组子帧时序，单独解出 Cs。显式 ES 在声道和差还原后按矩阵标志从 Ls 和 Rs 扣除 Cs 的等功率分量。XLL 重建沿用折叠前的参考约定，按各组的下混矩阵撤销混合。

**X96。** 44.1 或 48 kHz Core 配合内嵌 X96，或配合 ExSS 0 的单个 X96 组件。后者可同时带内嵌 XCh。解码器核对活动资产、时长、采样率、声道数与扬声器组。子带修正加入主组后使用 D.9 的 64 带滤波器，512 个 Core 样本对应 1,024 个 88.2 或 96 kHz 样本。实测覆盖修订 1 和 8。

**零比特分配。** [表 6-10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=60) 对 `ABITS96=0` 要求按比例因子缩放均匀噪声。OOA 每个读取器使用独立的 `std::minstd_rand`，初始种子为 1。按子帧、声道、子带及样本的次序取值，映射到 −0.5 至 0.5 之间，乘该带比例因子并舍入到整数，然后做逆预测与联合编码还原。预卷与常规解码按相同顺序推进，快照保留生成器状态，重置回到初始种子。其他实现可使用不同的随机序列。

**预测和矢量量化。** [附录 D.10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=275) 省略了两张码本的内容。使用[测量文件](../../third_party/etsi/README.md#dts-core-响应测量)时，在提取命令追加 `--vq /path/to/core-vq.bin`。四阶 ADPCM 用上一时刻起的四个已还原子带样本预测，Q13 乘积累加后舍入并限幅，加上逆量化结果后再次限幅。`HFLAG` 控制跨帧历史，`CHIST` 是复制历史字段。高频 VQ 在每个子帧按组数取同一行的前 8、16、24 或 32 个样本。联合编码还原后的数值也进入下一子帧历史。

### 倍频参考能力

ABI 1.96 可在 `OOA_CAP_DTS_DECODE` 查询中单独传 `OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE`，查看构建是否包含 [TS 102 114 附录 D.9](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=268) 的 1,024 抽头原型滤波器。读取器继续选择 `OOA_DTS_NATIVE_XLL_CORE_V1`，配置标志保持原值。`ooa capabilities` 和 Python 的 `capability_report()` 均报告 `dts_native_xll_core_double_rate`。

| 输入 | 参考信号要求 |
|---|---|
| 独立 XLL 频带 | 直接重构。高采样率本身不要求 Core 倍频 |
| 48 kHz Core 与 96 kHz 低带差分 | D.9 产生低带参考，单频带输出 96 kHz，双频带输出 192 kHz |
| Core 含 ADPCM、高频 VQ 或需 64 倍 LFE 参考 | 另查 `OOA_DTS_NATIVE_VQ` |
| 有损 96/24 播放 | 单独查询 `OOA_DTS_NATIVE_X96`，要求 D.9 和 VQ 表 |

旧版库缺少独立的倍频参考查询。一个节目可以先传独立频带、再传差分。`tracks` 的首帧试解成功只证明已读取的部分可用。

**残差恢复。** XLL 须符合下节的直接映射条件。依赖 Core 的低带与参考信号同采样率。当低带采样率为 Core 的两倍时，采用 D.9 的 64 带合成。X96 有损扩展只参与 96/24 与 HRA 播放。按 [第 8.2.5 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=120)，双频带目标的低带时钟为输出的一半。即使 XLL 头跨 AU，预卷时也可由 ExSS 目标时钟选定滤波器。仅带 D.8 的旧版表也能预卷独立编码的高采样率声道。若解码到依赖倍频 Core 参考的残差，读取器会在绑定该声道时报告缺少支持。48 kHz Core 对应 96 或 192 kHz 输出。另有两组实验性时钟，32 kHz 对应 64 或 128 kHz，44.1 kHz 对应 88.2 或 176.4 kHz。设有效位宽为 P，拆分低位数为 L，Core 样本为 Q23 整数 C，累计逆增益为 Q16 整数 I（单位增益 65536），重排并合并低位后的差值为 R。以最近整数舍入，半步向正无穷，按下式恢复折叠前的中间量

```text
C′ = floor(C × I / 65536 + 0.5)
X = R + clip24(floor(C′ / 2^(24 − P + L) + 0.5)) × 2^L
```

差值及折叠中间量可以超出 P 位。全速 PCM 须落在 P 位有符号范围内。按原始扬声器身份选取参考。在侧环绕加后环绕的 7.1 布局（掩码 `0x7a7`）中，Core 环绕对应侧环绕，后环绕独立编码。Ls、Rs 与 Lss、Rss 并存时，Core 环绕只对应 Ls、Rs。测量表配置下，`LFF=2` 的 64 倍定点参考用于恢复 LFE 差值。在不含差值的 AU 上也推进滤波历史。`LFF=1` 的 128 倍低频仅支持独立编码。

**历史。** 重置后的合成器从零历史开始。即使当前 XLL 帧为独立编码，仍推进每路 Core 的滤波历史。精确切入需要提供前序 AU。流首第一个完整 XLL 帧可直接合成 Core 残差。

### 双单声道和终止帧

[TS 102 114 表 5-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=26) 将 AMODE 1 定义为两个单声道节目 A 和 B。读取器先还原两个节目的联合编码子带，再对选定节目进行合成并绑定到中置。LFE 保持独立输出。普通 Core 和 A/B 选择各有独立入口。

```sh
ooa streams inspect dts dialogue.dts
ooa streams decode dts-mono-b dialogue.dts second.f32le
```

[第 5.4.2 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=26) 的编码窗口为 `32 × (NBLKS + 1)`。终止帧允许 6 至 128 个块，SHORT 取 0 至 30，在窗口末尾追加 `SHORT + 1` 个零样本对齐画面。内嵌 X96 的输出时钟和对齐长度均翻倍。`ooa streams inspect dts` 用 Core 时钟报告窗口 `core_samples`、对齐长度 `core_padding_samples` 与两者之和 `core_output_samples`。[C 接口](../HOST_API.md#dts-core-节目和对齐)与 Python 则按输出时钟报告。

[libdcaenc v3](https://gitlab.com/patrakov/dcaenc/-/tree/v3) 的结束调用可写出包含滤波尾音的完整窗口。兼容解码保留 `FTYPE=0` 和 `SHORT=31`，只接受 8、16、32、64、128 块，额外填充为零。普通终止帧仍按上面的缺额规则处理。

[第 5.5、5.6 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=38)的最后一个子组按八块读取编码数据，PSC 标明其中的有效块数。OOA 要求 PSC 与窗口余数一致，核对 DSYNC，只让有效块推进预测和滤波历史。连续两个终止帧分别对齐。当前覆盖独立 Core 和内嵌 XCh、X96、XXCH。带 ExSS 的终止帧及 IEC 61937 定周期封装另行验证。

[对照程序](../../tests/dts_core_reference.py)将六条独立左右声道的编码流改标为 A+B，分别解出两个节目，98,304 个样本与独立运行的 FFmpeg 9.1 定点输出一致。[原生双单声道对照](dts-independent.md#跨编码器预测与双单声道尾帧)另以 72 条 libdcaenc 码流核对实际终止窗口。[终止帧测试](../../tests/dts_core_tests.cpp)将 246 组自写立体声和 5.1 窗口与长帧前缀逐样本比较。实际发行流的末组编码与连续帧边界仍待核对。

### ExSS 内嵌 Core

[ETSI TS 102 114 表 E-2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=282) 定义了三种将 Core 放在扩展子流中的构造。原生解码器按 ExSS 导航定位 Core 和后续组件。单节目、单资产且一帧 Core 完整落在一个 AU 时，`ooa streams inspect dts` 报告 `core_in_exss=true` 和相对 AU 起点的 `core_offset`。此时 `core_bytes` 已计入 `exss_bytes`，读取下一帧用 `bytes`。

| 构造 | 资产内容 | 原生呈现 |
| --- | --- | --- |
| 19 | Core | `--dts-native-core` |
| 20 | Core + XXCH | `--dts-native-hra` 按 XXCH 掩码输出完整声道床 |
| 21 | Core + XLL | `--dts-native-xll-core` 恢复无损主床。按扩展内容可用 `--dts-native-fixed-heights` 或 `--dts-native-objects` |

构造 20、21 也能显式选择兼容 Core。在 ExSS 0 中可按[节目](#exss-0-节目选择)选取资产。ABI 1.47 支持为 XXCH、XLL 残差及[多资产混音](#exss-0-多资产混音)重组 Core。XLL 可独立跨包，沿用[预卷和切换规则](#xll-跨包缓冲)。

MP4 和分片 MP4 使用 `dtsh`。表 E-3 将 `ddts.CoreLayout` 设为 31，`CoreSize` 为 0。工具还核对构造编号、时钟、帧长及声明的声道组。MKV 通过 `A_DTS` 读取。[文件回归](../../tests/dts_core_container.py)比较多段编辑、跨包 D4 对象、随机访问与独立 Core 子流的渲染结果。固定高度和动态对象分别测试。

[外部对照](../../tests/dts_core_reference.py)用 FFmpeg 9.1 生成 30 条 Core 流，覆盖 32、44.1、48 kHz，768 和 1,509 kbit/s，以及 1、2、4、5、6 声道。将相同音频重封装为构造 19，原生解码的 PCM 与独立 Core 输入逐字节一致。构造 20、21 使用自写样本和独立 Core 加扩展子流的配对结果，另有[公开编码组件重封装对照](dts-independent.md#dtshd-文件直接读取)。内嵌 Core 自带扩展时返回 `unsupported_dts_nested_core_extension`。发行码流和厂商解码器互通待验证。

#### 内嵌 Core 分片

[ETSI TS 102 114 §7.5.3.4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=114)定义了相邻 Core 同步字之间的 ExSS 帧数。`ooa streams inspect dts` 在每份资产下报告 `core_component_bytes` 和 `core_sync_distance`。带同步字 `0x02b09261` 的首片报告距离 1、2、4 或 8，续片报告 0。

ABI 1.46 的原生 Core 和双单声道读取器按逻辑资产 ID 选择同一组内的各片。首片可以仅含同步字。解码器逐片读取导航表指定的字节，按 Core 头的 `FSIZE + 1` 验证整帧长度，再核对整帧样本时长与各物理 AU 的时长之和。进入码流时应从带同步字的首片开始。遇到提前同步、组内资产或时钟冲突、末尾缺片时，读取器返回错误。

ABI 1.47 按 ExSS 时间切分已解码的 Core 子带，各片字节数可以不同。按[表 7-3 的参考时钟](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)，每个 AU 的 Core 样本数等于 ExSS 帧长刻度数乘以 Core 采样率，再除以参考时钟频率。8 kHz 配 32 kHz 参考时钟、12 kHz 配 48 kHz 参考时钟时，512 个刻度对应 128 个样本。一个 256 样本组跨越两个 AU，共用该组的 Core 压缩系数。低频按各段的采样位置连续插值。

| 呈现 | 时间对齐 |
| --- | --- |
| XLL 主床 | 每个 AU 单独推进 XLL 缓冲，用同一时段的 Core 合成样本恢复残差。96 和 192 kHz 输出沿用倍频低带参考。独立编码和预卷时段同样更新滤波历史。 |
| XXCH | 按[表 6-24](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=86)继承 Core 子帧分区。每个 AU 的扩展声道和逆下混矩阵只作用于对应子帧。边界切入子帧时返回 `unsupported_dts_xxch_partition`。 |
| 多资产混音 | 按逻辑 ID 重组各路，在 8 个物理 AU 内的首个共同边界交付。增益和矩阵逐 AU 插值，Core 压缩曲线每 256 个 Core 样本更新一次。若两路分别按 2+4 和 4+2 个 AU 编码，第一组覆盖 6 个 AU。超出窗口返回 `unsupported_dts_core_group_alignment`。 |
| 固定高度与 HD 对象 | ABI 1.48 起，按原始 48 kHz、512 样本间隔恢复 7.1.4 或分离点对象。后续每个 AU 的位置在对应采样点生效，保留逐点逆折叠增益历史。 |

同组内的对象数量、索引、声明数和扬声器身份须保持稳定。初始等待跨入对象或高度声道时，用 `--dts-start-at-xll` 将前缀送入预卷。[容器测试](../../tests/dts_core_container.py)覆盖 D0、D1、D4、固定高度、分片周期变化和按样本裁剪。空间元数据损坏时，`ooa tracks` 保留诊断并独立试解 MA 主床和兼容 Core。

[128 样本分段测试](../../tests/dts_core_alignment.py)用自写码流让首个 AU 交付兼容 Core，第二个 AU 起按当段的 Core 样本恢复左路 XLL 残差，右路独立编码。8 和 12 kHz 各验证同步距离 2、4、8。[异频混音测试](../../tests/dts_exss_mix.py)逐样本核对跨段压缩、滤波和 5.1 低频。[区间读取](../../tests/dts_mix_seek.py)在 12 与 192 kHz 两个方向对照预卷后的连续输出。

以上呈现允许在组内结束预卷。正式输出从第一个未预卷的 AU 开始，组内的采样率和扬声器顺序须一致。兼容床与完整主床的布局或时钟不同且 XLL 延迟到达时，按 `ooa tracks` 的提示加上 `--dts-start-at-xll`。[对照测试](../../tests/dts_core_alignment.py)使用相同子帧分别组成短帧和长帧，比较 48、96、192 kHz 的 XLL、八声道 XXCH、混音增益和乱序跳转的逐声道 PCM。独立发行码流互通仍待验证。

例如，48 kHz 的 2,048 样本 Core 可以分成四个各占 512 刻度的 48 kHz ExSS AU。通过以下命令读取节目 0，预卷首个完整 Core 帧后输出其余 PCM。

```sh
ooa streams inspect dts input.dtshd
ooa streams decode dts-core input.dtshd output.f32le --presentation 0 --preroll 4
```

跨片时，摘要中的 `access_units` 统计正式读取的物理 AU，`core_frames` 统计输出帧，`exss_core_max_aus` 记录一帧最多使用的 AU 数。`ooa inspect` 的 `exss_core_aus` 按帧报告。MKV 和 MP4 的剪辑先按各片的容器时间计算，再从解码后的整帧中取样。详情见 [C 接口](../HOST_API.md#原生-dts-core-系列)、[Python](../PYTHON.md#exss-内嵌-core-的跨包读取)和[兼容 Core 传输](../TRANSPORT_API.md#提取兼容-core)。

[外部对照程序](../../tests/dts_core_reference.py)将[合成样本](../../tests/dts_host_fixture.cpp)按 2、4、8 个 AU 分片，在 32、44.1、48 kHz 下共 129,024 个立体声声道样本与 FFmpeg 9.1 对完整帧的定点解码逐字节一致。另有 5.1 样本共 73,728 个声道样本，原生分片与完整输入的 PCM 完全一致。对照 FFmpeg，五个主声道与定点结果一致，LFE 与浮点结果的最大差为 0.999 个 Q23 单位。

### Core 文件选轨和跳转

完整 CLI 为每个呈现提供单独的选项。裸流直接指定选项。MKV、MP4 先用 `ooa tracks` 查询容器轨号，`dts_profile_option` 给出可用的解码选项。双单声道轨用 `dts_mono_options` 列出 A、B 两项。只有选定节目才会输出 PCM。

| 码流 | `inspect` 和 `render` 选项 | 输出 |
| --- | --- | --- |
| Core | `--dts-native-core` | 兼容声道床，Core 时钟 |
| 双单声道 | `--dts-native-mono-a` 或 `--dts-native-mono-b` | 选定的单声道和可选的 LFE |
| 内嵌 XCh | `--dts-native-es` | 独立后中置，Core 时钟 |
| 内嵌 X96 | `--dts-native-96-24` | 88.2 或 96 kHz，亦可显式选 Core 取得半速率兼容床 |

```sh
ooa tracks programme.mkv
ooa inspect programme.mkv --stream 1 --dts-native-mono-a
ooa render programme.mkv --stream 1 --dts-native-mono-b --adapt-bed --target 2.0 -o second.wav
ooa render song.mp4 --dts-native-96-24 --target 2.0 --ranges cuts.tsv -o excerpts.wav
```

每行区间以导出时钟的起始样本、样本数两列表示。双耳目标限 48 kHz。索引保留当前解码器与渲染器的快照，可逆序读取或多次读取同一段。

[文件测试](../../tests/dts_core_container.py)覆盖同一 Matroska Block 内多个包和多个 AU、跨终止帧的 DiscardPadding，以及普通和分片 MP4 的剪辑。MP4 的 `dtsc` 入口按 [TS 102 114 表 E-2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=282) 核对 `ddts` 的构造号 1、2、4，帧时长和采样率采用完整呈现。分片 MP4 限每个样本一个固定时长 AU。变长终止帧的文件验证覆盖裸流与 MKV。

### 带 Core 的无损声道床与固定高度

`ooa tracks` 区分 MA 声道床、固定 7.1.4 和动态对象。若 XLL 跨包，读取器先按同步偏移和声明的延迟拼出首个完整帧，辨认扩展类型，再从轨道起点用对应解码器试解。扩展校验失败的轨道会给出诊断。固定高度的 `channels` 为 12，包含四路独立恢复的高度信号。显式选择主床可以单独导出同一音轨中的兼容混音。

```sh
ooa tracks movie.mkv
ooa inspect movie.mkv --stream 1 --dts-native-xll-core
ooa render movie.mkv --stream 1 --dts-native-xll-core --target 7.1 -o bed.wav
ooa render movie.mkv --stream 1 --dts-native-fixed-heights --target 7.1.4 -o heights.wav
```

两种呈现均支持裸流、MKV、普通和分片 MP4。MP4 的 `dtsh` 按[表 E-2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=282) 校验构造号 14、15、16（Core、内嵌 XCh、内嵌 X96 分别搭配 XLL）、帧时长及 XLL 声道组。容器时钟描述完整资产，编辑和跳转按选定呈现的输出采样率计算。对同一段 512 个 48 kHz Core 样本，96/24 输出 1,024 个 96 kHz 样本，双频带 MA 输出 2,048 个 192 kHz 样本。

`ooa capabilities` 分别给出 `dts_native_xll_core_seek` 和 `dts_native_fixed_heights_seek`，双耳对应后缀为 `_binaural_seek`，限 48 kHz。原生索引保存读取器和渲染器快照。[文件测试](../../tests/dts_ma_container.py)核对多段编辑、逆序与重复读取、起始等待和错误轨道声明。固定高度和高采样率主床的起始等待可由[宿主索引](../HOST_API.md#dts-hd-的-c20-索引)或文件工具预卷。

### 从首个无损帧起播

XLL 残差参考按原编码通道合成，再对 Q23 样本做和差运算。同采样率的兼容播放使用 Core 的扬声器信号。每对声道首次采用和差编码时，解码器分开保存两套合成历史。[跨包测试](../../tests/dts_xll_buffer_tests.cpp)分别核对等待期间的兼容输出、恢复后的残差和切换流时的尾音。

带 Core 的 DTS-HD 音轨可能把一个 XLL 帧分在多个 AU 中传输。`--dts-native-auto`、`--dts-native-xll-core` 和 `--dts-native-objects` 在等待期间可先交付同采样率的兼容声道。用 `ooa inspect` 或 `ooa render` 的 `--dts-start-at-xll` 从首个完整 XLL 帧起播。此选项也适用于 `--dts-native-fixed-heights` 和[含 XLL 的混音节目](#混音中的-xll-延迟) `--dts-native-mix`。

`--dts-hd-mode1` 和 `--dts-hd-objects` 从首个正式 AU 起交付点对象。遇到初始等待时，使用 `--dts-start-at-xll` 预卷，需 `ooa capabilities` 报告 `dts_clone=true`。

```sh
ooa tracks movie.mkv
ooa render movie.mkv --stream 1 --dts-native-fixed-heights --dts-start-at-xll --target 7.1.4 -o heights.wav
ooa inspect concert.dtshd --dts-native-xll-core --dts-start-at-xll
```

固定高度要求四路高度信号齐备，高采样率 MA 主床要求解码时钟稳定。两者需要预卷时，`tracks` 会在实际试解后报告 `xll_preroll_aus` 和 `xll_preroll_samples`。后者按无损输出采样率计，覆盖剪辑前的完整等待期。

- MP4 编辑、MKV 的 CodecDelay 或 DiscardPadding 已裁去全部等待段时，工具自动预卷，保留剪辑中的每个样本。
- 剪辑包含等待段时，目录会额外给出 `dts_start_option`。将它和 `dts_profile_option` 一同传入命令行，明确同意省略片头的兼容声道音频。需要保留这段音频时可选择 `--dts-native-core` 导出完整兼容声道。

预卷按码流的实际同步与切流顺序建立解码历史。报告保留原始 AU 序号、字节位置与样本时钟，`--ranges` 从剪辑后的首个输出样本起计。双耳滤波从首个交付帧开始。该选项只改变起点，播放中途的切流继续使用各呈现原有的规则。

## XLL 跨包缓冲

[ETSI TS 102 114 第 115–117 页](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=115)规定了 XLL 的峰值码率缓冲和起始解码延迟。一个 ExSS 包可以先补完上一帧，再携带完整的未来帧和下一帧的开头。[原生缓冲器](../../src/dts/xll_buffer.cpp)按帧长和声明的同步偏移分离这些数据。物理包与交付时钟分别处理。

- `ooa streams inspect dts` 报告资产的 `xll_stream_id` 和本包的 `xll_component_bytes`。有同步字时还报告 `xll_sync_offset`、`xll_delay_frames` 和 `xll_buffer_bytes`。同步偏移从本包 XLL 组件起点计。缓冲上限按声明值计算，最高 240 KiB。
- 首次同步时跳过前一帧的尾部，按声明的 AU 数等待。已同步时继续收取无同步字的片段，后续同步头的初始延迟仅供重新切入使用。依赖 Core 残差的 XLL 帧使用当前 AU 的 Core 参考信号。主床、固定高度与对象扩展共用同一重组帧。
- `dts-xll-core` 和 `--dts-native-objects` 在同采样率的等待期间交付实际 Core 或 ES 声道。切换流 ID 时清除旧 XLL 和对象位置历史，保留连续的 Core 滤波状态，切换当帧输出兼容声道。跨包交付的时间与字节归属以当前 AU 为准。
- 无 Core 的独立 XLL 在初始同步等待和流 ID 切换帧交付静音。等待时长按 ExSS 的参考时钟与每 AU 的刻度数换算，输出使用资产采样率和已声明的扬声器组。交付静音需要完整的 ExSS 声道位置。单纯起始延迟到期后按原增益交付第一帧。
- 流 ID 改变时丢弃旧流的待用字节。新流需要继续缓冲时，静音延续到首个可播放 AU。按[第 117 页的切流规则](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=117)，该 AU 做淡入。OOA 对各声道使用相同的线性增益 `g(i) = i / (N − 1)`，其中 `N` 是该 AU 的每声道样本数，首样本为零，末样本恢复原增益。再次换流会重新安排淡入，重置会清除该状态。
- 带 Core 的输入使用 `dts-xll`、`dts-fixed-heights` 或高采样率 XLL 主床时，用 `--preroll N` 覆盖起始等待。无头 PCM 文件要求声道顺序固定，兼容床和完整床不同时也应预卷。
- 到期时帧数据不足、同步偏移与帧长冲突或待用字节超过缓冲上限会终止解码。正式输出全是兼容帧或等待静音时，结束读取报告截断。有效 XLL 帧即使信号本身为零也算成功交付。已交付过完整帧的流按最后一个 AU 结束，提前到达的后续字节不增加输出时长。

[调度测试](../../tests/dts_xll_buffer_tests.cpp)覆盖两帧延迟、无同步续包、同包多帧、公共头拆分、后中置和错误边界。[宿主测试](../../tests/dts_xll_buffer_host_tests.cpp)对照 D4 的五个点对象、Core 残差、快照、重置与切流。[文件测试](../../tests/dts_xll_buffer_cli.py)检查 MKV 和普通、分片 MP4 的选轨、剪辑、双耳与扬声器区间渲染。

## 原生 DTS-HD HRA

选择 `ooa streams decode dts-hra`、C 接口 `OOA_DTS_NATIVE_HRA_V1` 或 Python `native_hra_v1` 可恢复具名声道床。单独内嵌 XXCH 时，声道映射由 Core 和 XXCH 头给出。使用 ExSS 时限子流 0 的单个活动资产，首帧提供静态映射，后续 AU 可继承。组件掩码、采样率、帧长及扬声器组须与实际解码相符。切换组件、扬声器位置或 AU 时长时须重置读取器。

| 编码组件 | Core 采样率（kHz） | PCM 时钟 |
| --- | --- | --- |
| 内嵌 XXCH，无 ExSS | 8、11.025、12、16、22.05、24、32、44.1、48 | 同 Core |
| 带 ExSS 的 XBR、XXCH，省略 X96 | 8、12、16、22.05、24、32、44.1、48 | 同 Core |
| 含 X96 的组合 | 44.1、48 | 88.2、96 kHz |

表中列出 OOA 解码器对编码组件的支持范围。商用设备和发行规格可另有限制。[XBR 的低带修正](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=68)与 XXCH 沿用 Core 的 32 带合成。按[表 7-3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=98)及[表 7-9](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=106)，ExSS 参考时钟为 32、44.1 或 48 kHz，资产采样率由单独的索引给出。8 kHz 的 512 个样本占 32 kHz 时钟的 2,048 个刻度。11.025 kHz 只有 Core 采样率编码。扬声器区间导出按实际 PCM 时钟定位，双耳限 48 kHz。

[ETSI TS 102 114 表 E-2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=282) 的六种 XXCH 组合对应以下解码路径。编号为 MP4 `ddts` 的 `StreamConstruction`，裸流直接按组件识别。

| XXCH 位置 | 无附加修正 | 加 XBR，Core 时钟 | 加 X96，88.2 或 96 kHz |
| --- | --- | --- | --- |
| 内嵌于 Core | 3 | 8，修正全部全频声道 | 12 |
| 外置于 ExSS | 5 | 9，只修正 Core 全频声道 | 13 |

- [XXCH](../../src/dts/core_xxch.cpp) 在 [AMODE 0、2 至 9](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=26) 的一至五路全频声道和可选 LFE 上增加[一至四组具名声道](dts-independent.md#一至四组-xxch-与多级逆下混)。每组最多八路。内嵌于 Core 时总计至多八路，外置于 ExSS 时可解出[最多 25 路具名信号](dts-independent.md#外置-xxch-的-12-至-25-路声道床)，两者均计入 LFE。组间位置可以交错，预测与滤波历史跟随扬声器身份。联合编码的编号约定见[后环绕联合编码](#后环绕联合编码)。
- [XBR](../../src/dts/core_xbr.cpp) 沿用主层的尺度表和瞬态位置，按 D.2.2 量化步长解出残差。保存预测历史后，按编码顺序叠加修正。内嵌 XCh 的后中置可另带一组修正。
- [X96](../../src/dts/core_x96.cpp) 支持 XCh 6.1，以及内嵌或外置 XXCH。内嵌 X96 使用一组。外置 X96 按[表 6-3](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=54)将全频声道分成一至四组，LFE 独立插值。高带按 Core 和 XXCH 的全频声道传输顺序独立分组。即使 XXCH 拆成两个单声道组，同一 X96 组也可覆盖主声道和两路扩展。XXCH 各组换序时，预测历史随扬声器保留。见[拆组对照](dts-independent.md#xxch-拆组与-x96-顺序)。

### XBR 与 X96 组合

[表 6-16](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=71) 给出 X96 存在时的修正目标。解码器先完成 X96 重构和预测历史更新，再将 XBR 残差加入相应的 64 带信号。X96 可以内嵌于 Core 或置于 ExSS。两者都使输出采样率与每 AU 帧数翻倍。

[组合测试](../../tests/dts_xxch_reference_extensions.py)覆盖组件掩码 `0x025`、`0x0a1`、`0x0a9`、`0x0a3`、`0x0e1`。FFmpeg 9.1 可直接对照低带修正，64 带 XBR 的对照使用逐声道等效 X96 信号。自写输入按 [E.2.2.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=282) 采用 `dtsh`、`StreamConstruction=0`、`CoreLayout=31`。[文件测试](../../tests/dts_hra_container.py)在 44.1/48 kHz 基础时钟下核对普通和分片 MP4 的编辑区间、Matroska 的分组裁剪与各路 PCM。

### XXCH 扬声器位置

按 [TS 102 114 §6.5.2 和表 6-22](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=81)，`dts-core` 保留 AMODE 的兼容布局。`dts-hra` 将 `nuCoreSpkrActivityMask` 与主声道逐一核对。AMODE 8、9 的 Ls、Rs 可在完整布局中对应 Lss、Rss，其余位置须一致。含 LFE 时再置位 `0x020`。各组的 `nuXXChSpkrLayoutMask` 指定新增位置。下表列出部分组合，输出顺序见[声道映射](../../src/dts/speaker_masks.hpp)。

| Core 掩码 | 扩展掩码 | 输出顺序 |
| --- | --- | --- |
| `0x006` | `0x180` | FL、FR、Lsr、Rsr |
| `0x027` | `0x180` | FL、FR、FC、LFE、Lsr、Rsr |
| `0x047` | `0x180` | FL、FR、FC、BC、Lsr、Rsr |
| `0x626` | `0x180` | FL、FR、LFE、Lss、Rss、Lsr、Rsr |
| `0x03f` | `0x040` | FL、FR、FC、LFE、Ls、Rs、BC |
| `0x03f` | `0x10000` | FL、FR、FC、LFE、Ls、Rs、LFE2 |
| `0x627` | `0x180` | FL、FR、FC、LFE、Lss、Rss、Lsr、Rsr |
| `0x03f` | `0xa000` | FL、FR、FC、LFE、Ls、Rs、TFL、TFR |
| `0x03f` | `0x300000` | FL、FR、FC、LFE、Ls、Rs、TML、TMR |
| `0x03f` | `0x4040` | FL、FR、FC、LFE、Ls、Rs、BC、TFC |
| `0x627` | `0x180a180` | FL、FR、FC、LFE、Lss、Rss、Lsr、Rsr、TFL、TFR、TBL、TBR |
| `0x627` | `0x1b6a180` | 同上十二路，再加 WL、WR、TML、TMR |

扩展位置须能组成表 7-10 的完整扬声器组。左右声道可分两组按相反顺序传输。掩码重叠、单边缺失或与 ExSS 声明冲突时停止解码。下层三个位置 Cl、Ll、Rl 仅见于表 6-22，当前返回不支持。高度位置随声道床交付，`height_units` 只统计独立四高度扩展。

[表 6-22](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=82) 的 `0x10000` 指定 XXCH 中独立编码的 LFE2，对应 [ExSS 表 7-10](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=108) 的 `0x1000`。LFE2 与同组信号共用子带编码和合成规则。Core 的 `LFF` 单独控制 LFE1 的低速样本和插值。若 LFE2 折入 LFE1，解码器在两路均达到输出采样率后按 XXCH 矩阵还原。声道床保留两条信号及各自的扬声器身份。

渲染目标按扬声器位置匹配。例如 `0x027` 加 `0x180` 的六路包含后环绕 Lsr、Rsr。导出标准 5.1 的 Ls、Rs 时需启用 [`--adapt-bed`](#适配扬声器布局)。`0x626` 加 `0x180` 可直接输出到 7.1，此时中置保持静音。[索引测试](../../tests/dts_hra_seek_tests.cpp)在 48 和 96 kHz 逐帧切换后环绕合组与反序拆组，核对七条信号及八路渲染的区间读取。

外置 XXCH 的 12 路示例可以直接渲染到 `7.1.4`。16 路示例中的 TML、TMR 与 `9.1.6` 预设的顶侧角色不同，CLI 使用 `--adapt-bed` 按方向分配。保留全部源信号时，可用 `ooa streams decode dts-hra` 导出，或在 C 接口用 `OOA_SCENE_PROFILE` 和 `OOA_LAYOUT_CUSTOM` 指定对应的扬声器角色、位置和输出顺序。

启用 XXCH 下混时，按[表 6-23](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=83)的目标掩码从低位到高位读取系数，按组号从小到大，依次还原各组折入 Core 和此前各组的信号。每一级用 Q16 逆增益缩放此前各组，含已声明的 LFE，再扣除当前组贡献并限制到 Q23。每项带符号的 Q15 系数先乘 Q16 逆增益再舍入。XXCH 后中置使用本组矩阵，XCh 后中置沿用 ES 的等功率规则。

#### 后环绕联合编码

[ETSI TS 102 114 表 6-24](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=87) 和[表 6-9](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=59) 在当前组内按索引减一选择源。联合编码从目标已编码频带的上界开始，读到源的直接编码上界。上带的增益、预测历史和联合信号都在合入低带前处理。

编号零表示独立编码。外置 X96 首组从 1 开始按组内顺序编号。后续组的 `JOINX96` 和 XXCH 的 `JOINX` 有两种编号惯例。`local` 始终从 1 起算本组声道。`dca` 将编号 1 留给上一组最后传输的全频声道，本组从 2 起算。两种约定都要求源在目标之前，并且能提供额外的直接编码子带。

例如五路主声道按 C、L、R、Lss、Rss 的顺序分成 2+3 组。Rss 的 `JOINX96=2` 在 `local` 下取 Lss，在 `dca` 下取 R。自动模式在两种约定各有可用来源时报告不支持，跨组引用须选择 DCA 约定。仅一个组内来源可用时自动选用该路。

下表以五路主声道之后的 Lsr、Rsr 合组为例，列出 Rsr 的低带和上带来源。

| 模式 | 编号 1 | 编号 2 |
|---|---|---|
| 默认，含宿主 API | 仅 Lsr 能提供新增频带时取 Lsr。Rss 也能供给时返回 unsupported | 沿用成对声道的 Lsr 绑定 |
| `--joint-coding local` | 按组内顺序取 Lsr | 拒绝自引用 |
| `--joint-coding dca` | 取此前一组的末路全频声道 Rss | 取 Lsr |

兼容入口 `dts` 与 `dts-bed` 使用 DCA 约定。`dts-native-auto`、`dts-96-24` 和默认的 `dts-hra` 使用自动模式。两个显式选项仅用于 `ooa streams decode dts-hra`，摘要中的 `joint_coding` 记录所选约定。DCA 编号依据 FFmpeg 9.1 的输出对照。后环绕拆成两个单声道组时，第二组的编号 1 可按该约定引用第一组。两组可以交换传输顺序，预测历史仍按扬声器保存。

[低带拆组测试](../../tests/dts_xxch_joint_tests.cpp)用直接编码的相同脉冲核对两种顺序、连续 AU 和同一 Core 的相邻窗口。FFmpeg 9.1 对这批拆组流只交付兼容 Core，外部对照使用等效合组信号。该跨组编号属于显式兼容规则，厂商码流的约定仍待核实。

**外部解码器核对。** [测试生成器](../../tests/dts_host_fixture.cpp)生成三条 96 kHz、7.1、各 3 AU 的码流。`xxch-join.dts` 的 Rsr 使用 `JOINX96=1`，`xxch-lsr.dts` 与 `xxch-rss.dts` 分别直接编码两条候选脉冲。用同一版本的解码器和相同设置分别导出同名 WAVE，保持原采样率和 7.1 声道顺序，关闭重映射、响度处理、重采样和抖动。

```sh
cmake --build build --target ooa_dts_host_fixture
build/ooa_dts_host_fixture /tmp/xxch-check
# 将三个 WAVE 输出放在对应码流旁边
python3 -B tests/dts_xxch_reference.py /tmp/xxch-check --decoder "解码器名称与版本"
```

[核对程序](../../tests/dts_xxch_reference.py)校验输入摘要、3,072 帧及 WAVE 掩码 `0x63f`，要求两条对照只在右后环绕有区别。按归一化 float32 全声道样本精确匹配，结果为 `lsr`、`rss` 或 `null`。解码器标识由调用者提供。该项只判定当前工具对这条 5+2 高带码流的处理。FFmpeg 9.1 的定点输出匹配 `rss`，两路对照的右后环绕相差 3,068 个样本。

上述编号实验仍缺相同输入的[厂商解码结果](#厂商工具与验证范围)。

HRA 与 96/24 的 LFE 先恢复到 Core 采样率。带 X96 时再执行二倍插值，保留前一帧末样本。`LFF=2` 沿用 64 倍定点参考。`LFF=1` 用 D.8 的 128 倍 FIR。[第 6.2.4.7 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=63) 描述了 64 倍后的插值，128 倍路径的后级使用浮点脉冲对照得到的 1/4 和 3/4 两个相位。XLL 的低频差值仍限 64 倍定点参考。

## 原生 XLL 主声道床

`ooa streams decode dts-xll` 只解出 DTS-HD MA 主 XLL 的兼容混音。以下构建从本地裸流导出小端 float32 交织 PCM，使用 OOA 自身的解码器。

```sh
cmake -S . -B build-native -DCMAKE_BUILD_TYPE=Release
cmake --build build-native --target ooa_cli --parallel
build-native/ooa streams decode dts-xll input.dts bed.f32le
```

输出摘要包含 `backend_profile=native_xll_bed`、帧数、采样率和扬声器顺序。`xll_muted_units` 和 `xll_fade_in_units` 分别统计正式输出中的等待或切换静音、换流淡入 AU。带文件 I/O 的构建还可使用 `--coded-stream N`。工具始终按编码顺序读取，`--preroll N` 用前 N 个 AU 建立静态映射并丢弃对应 PCM。

[C ABI 1.25](../HOST_API.md#独立-xll-声道床)、[Python](../PYTHON.md#独立-xll-声道床) 和 `ooa --dts-native-xll` 接收无 Core 的独立 XLL。裸流和 MKV 每 AU 支持至多 8,192 个样本。普通和分片 MP4 使用 `dtsl` 与 `ddts`，核对构造 17、单资产、时钟及声明的帧长（至多 4,096 个样本）。`tracks` 会越过等待帧，探测到实际解码的声道床后才报告可用。区间导出按编辑后的时间轴计入静音和淡入，检查点保留未送出的 XLL 字节和换流状态。

```sh
ooa inspect music.dts --dts-native-xll
ooa tracks music.mkv
ooa render music.mkv --stream 1 --dts-native-xll --target 7.1 --output bed.wav
```

- **载体**按节目选择一个独立 XLL 资产，按 AU 时钟从[跨包缓冲](#xll-跨包缓冲)取出完整 XLL v1 帧。码流工具 `ooa streams decode dts-xll` 也可从随附 Core 的访问单元中提取独立编码的主声道。支持单频带与双频带。遇到依赖 Core 的残差或四频带时返回错误，清理本次输出。带 Core 残差时选用 `dts-xll-core` 或 `dts-bed`。
- **声道**一至四个主集合排在前面，随后可有一至两个补充集合，合计至多八路。各集合使用一对一显式掩码、相同的采样率和频带数。[逐声道掩码](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=82)按各组独立解释，再与 [ExSS 成组映射](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=108)核对。单组 7.1 的 `0x7a7` 先编码后环绕再编码侧环绕。双组 `0x627` 和 `0x180` 先编码侧环绕再编码后环绕。两者导出的后四路都按 Lss、Rss、Lsr、Rsr 排列。
- **精度**存储位宽为 16 至 24 位，包括[20 位直接存储](dts-independent.md#xll-存储位宽和跨包对照)。按各组有效位数归一化。[拆分码流](#xll-采样精度)覆盖 16、18、20、24 位有效精度、预测、声道重排及可变低位宽度。
- **范围**[主床测试](../../tests/dts_xll_bed_tests.cpp)核对 48 kHz 的单声道、双声道、5.1 和两种 7.1 编码。双组还覆盖前六路 20 位、后两路 16 位的混合精度，各组按独立信号公式校验。使用 D4 载荷时只交付主床，额外的高度和对象由对象呈现接口处理。[独立 XLL 宿主](../../tests/dts_standalone_xll_host_tests.c)与[容器测试](../../tests/dts_standalone_xll_cli.py)核对初始静音、换流及恢复、帧时钟、错误归属和随机读取。

### 独立 XLL 空间呈现

[构造 17](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=282)的 XLL 可独立提供空间扩展的参考床。固定高度选择 `--dts-native-fixed-heights`，点对象选择 `--dts-native-objects`。使用与带 Core 输入相同的 C、Python 呈现和[逆折叠规则](#参考床与波形)。`--dts-native-xll` 保留折叠后的主床。多节目输入按逻辑资产 ID 选择其中一个资产，混音接口仍使用各资产的兼容床。

```sh
ooa tracks scene.mkv
ooa render scene.mkv --presentation 0 --dts-native-objects --target 7.1.4 -o scene.wav
ooa render delayed.mp4 --dts-native-fixed-heights --dts-start-at-xll --target 7.1.4 -o heights.wav
```

- **参考床。** 48 kHz、24 位 ExSS 声明、每 AU 512 个样本。按[表 8-4 与表 8-7](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=124)选出活动版本，合并直连扬声器掩码。ExSS 声道组可省略，声明时须与 XLL 一致。独立资产的所有活动声道都要独立编码。相邻节目的 Core 仅供其所属节目使用。带 Core 与独立 XLL 之间切换时需重置读取器。
- **起始等待。** 显式空间呈现从首个完整、到期的 XLL 帧开始。等待期间调用 `dts_preroll`，文件工具按 `tracks` 提示使用 `--dts-start-at-xll`。自动呈现在等待期按 ExSS 声道组输出带静音标志的主床，首个完整帧可展开为 7.1.4。已建立空间绑定后更换 XLL 流 ID 需重置。相同流 ID 内[换号](#独立-xll-跨段换号)时，位置增益从新资产的目标开始。只改变资产存放顺序时原有位置历史延续。
- **损坏的扩展。** `tracks` 将空间解码错误保存在 `dts_spatial_diagnostic`，另行试解同一资产的兼容床。试解成功时推荐 `--dts-native-xll`。显式空间呈现保留错误，应用可自行决定是否播放主床。

[外部编码对照](dts-independent.md#独立-xll-的双节目高度)覆盖固定高度双节目。[自写向量](../../tests/dts_mode1_tests.cpp)用六组编码 7.1 床，轮换两版中置并交换侧、后环绕顺序，以折叠前母带核对 D0、D1、D3 的显式行。[文件对照](../../tests/dts_auto_cli.py)覆盖分片 MP4 的跨包固定高度、5.1 单点及 D4 五点、Matroska 中未选资产的扩展损坏和 D1 位置历史。私有扩展的这些组合属于 OOA 兼容约定，发行流及厂商解码器输出待核对。

### XLL 主声道 Lo/Ro 下混

`ooa streams decode` 可显式应用主声道组自带的 Lo/Ro 矩阵，按 FL、FR 输出交织 float32。独立编码的 XLL 使用 `dts-xll-loro`，需要 Core 残差恢复的 MA 使用 `dts-xll-core-loro`，后者需要原生 Core 解码表。两者的 `backend_profile` 分别为 `native_xll_loro` 和 `native_xll_core_loro`。普通 `dts-xll` 和 `dts-xll-core` 仍交付完整声道床。

```sh
ooa streams decode dts-xll-loro input.dts stereo.f32le --presentation 0
ooa streams decode dts-xll-core-loro film.mkv stereo-ma.f32le --coded-stream 1
```

[TS 102 114 表 8-8 与 §8.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=129) 以 `001` 表示 Lo/Ro。每个到期的 XLL 帧须有一张覆盖全部 3 至 8 路主声道的矩阵，可位于任一主集合中。`bDownmixCoeffCodeEmbedded` 表示矩阵存在，`bDownmixEmbedded` 描述编码时是否已经折叠。显式 Lo/Ro 命令按前者和矩阵类型选择，接受后者的两个取值。Lt/Rt、缺少矩阵、携带补充集合均返回不支持。补充集合与主矩阵联用仍需验证中间混音的缩放。

[原生解码](../../src/dts/xll_bed.cpp)先恢复 Core 差值、低位和双频带波形，再取各集合原始声道顺序，按集合编号连接。第一组系数生成 Lo，第二组生成 Ro。OOA 从矩阵所属 XLL 帧的首个样本开始整帧使用该矩阵，左右输出均读取原始输入。按 [C.9 和 D.11](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=213) 读取带符号 Q15 系数。所有输入先对齐至主组内最高有效位宽，每项贡献为 `floor((样本 × 系数 + 16384) / 32768)`。逐项累加后按该位宽归一化，保留超出单位满幅的峰值。LFE 与其他输入同样按矩阵处理。

独立 XLL 的等待、换流静音和淡入使用双声道时钟。带 Core 时，等待 AU 只允许用 `--preroll N` 预卷，避免把兼容 Core 当作矩阵输出。[缓冲测试](../../tests/dts_xll_buffer_tests.cpp)覆盖跨 AU 矩阵、缺失矩阵和两种等待行为。[主组测试](../../tests/dts_xll_bed_tests.cpp)和[双频带测试](../../tests/dts_xll_bands_tests.cpp)核对主组分拆、混合位宽、Lt/Rt 拒绝、重置和 192 kHz 合成顺序。

[逐样本对照](../../tests/dts_mix_sets.py)使用[自写 5.1 信号](../../tests/dts_host_fixture.cpp)，分别编码为 16 位与 24 位独立 XLL、带中置 Core 残差的 24 位 MA。每条流有 4 个 48 kHz AU，每 AU 512 帧。每帧先逐路激励再同时发声，按独立整数公式计算期望值。MA 的中置差值使用单独解出的 Core 作为参考。三条流共 12,288 个输出声道值与期望逐位一致。

- 前三个 AU 保持前左、前右各自直通，中间一帧交换环绕与低频贡献。全部 9,216 个声道值与 FFmpeg 9.1 的 `-flags +bitexact -downmix stereo` 逐位一致。
- 第四个 AU 交换完整矩阵的左右两组系数，前左、前右也交叉路由。两条独立 XLL 各有 880/1,024 个声道值与 FFmpeg 不同，MA 有 944/1,024 个。独立 XLL 中单独激励前左时，OOA 只在右侧交付该信号，FFmpeg 两侧均静音。交叉路由、跨主集合位宽及商业发行流仍待厂商参考核验。

在启用原生 Core 表的构建中可同时复验三条流。省略 `--ffmpeg` 可单独运行整数对照。

```sh
python3 -B tests/dts_mix_sets.py build-core/ooa_streams build-core/ooa_dts_host_fixture --ffmpeg ffmpeg StandaloneMatrices.test_loro MixSets.test_loro_with_core
```

### XLL 替换声道集

[TS 102 114 §8.6.2.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=151)允许同一个 XLL 资产携带多个版本。原生主床和 ExSS 矩阵的独立补充输入都按每帧标记选择活动版本。全部物理集合都占用 NAVI 条目，只有选中集合参与声道绑定、残差恢复和 PCM 输出。选择发生在资产内部，节目资产 ID 保持不变。存在未激活版本时，`ooa streams inspect dts` 的 `xll_channel_sets` 给出传输集合总数，`xll_inactive_sets` 的每个置位对应一个跳过的物理集合，从位 0 开始。

每份 XLL 资产可含最多 16 个传输集合和三个替换组。每组恰好一个活动版本，全部集合共用采样率和频带数。各资产独立解释组号。

**直接映射的声道床**要求同组版本使用相同的扬声器位置。选中后沿用原有主集合、补充集合和声道数上限。[数值测试](../../tests/dts_xll_bed_tests.cpp)检查版本选择和错误映射，[混音测试](../../tests/dts_mix_sets.py)覆盖切换、XLL 延迟、预卷和区间导出。

[内部下混矩阵](#分层与并行逆下混)按物理集合确定系数位置。补充集合的两种折叠方式遵循 [TS 102 114 §§8.6.2.3–4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=152)。

- **并行折叠**只以主声道为目标。固定的补充矩阵可以位于独立替换组之前或之后，全部主集合须先于并行矩阵。
- **分层折叠**只对此前 `bHierChSet=1` 的集合计列，至少须有一个主集合参与。位于矩阵前的独立集合可带替换版本。若 L 和 R 之间还有独立通道，它保留自己的波形，矩阵的第二列仍指向 R。
- 实际参与折叠的补充集合须采用同一方式。未折叠的独立集合保留自己的信号，撤销顺序由实际折叠方式决定。

**含未选版本的矩阵**按 [§8.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=130) 统计矩阵涉及的全部物理声道，按[表 8-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=124) 跳过未选版本的信号。OOA 逐帧检查矩阵，只解码能唯一确定物理宽度的帧。矩阵中对应未选版本的位置可以有非零系数，缩放与贡献系数均须满足[附录 C.9](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=214) 的取值范围。

- **主组降维矩阵**由一个活动主集合携带，可以是固定主集合或当前选中的替换主集合。每个输出都按物理主声道顺序取系数，只累加活动输入。Lo/Ro 输出要求全部活动信号来自主集合。若有多张主矩阵，或矩阵位于未选版本，解码器返回不支持。
- **并行与分层折叠**由固定补充集合（`nReplacementSet=0`）携带，为每个物理目标保留整列。例如目标顺序为 L、R、C₁、C₂，当前选中 C₂。解码器跳过第三列的缩放和全部贡献系数，将第四列应用到第三个活动平面 C₂。Core 残差参考、上带和上带历史沿用同一选择。
- **矩阵边界**逐一检查从活动声道数到物理声道数之间的每种较短解释。只要有一种仍可成立，解码器就返回不支持。检验分两种情况。
  - [一对一映射](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=106)的显式掩码须为每路分配一个独占位置。已读活动集合占用各自的位置。后续集合的起点由子头长度给出，其中已选中且没有系数表的集合也能直接确定位置。未选版本和后续尚待解析的矩阵均排除在此次占位计算之外。
  - [表 8-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=125)的极坐标标志之后，到子头 CRC 之前，$N$ 路至少需要 $25N$ 位坐标、1 位去相关标志和 $6N$ 位低带预测字段。启用高低位拆分时，还要容纳段长字段和每路两项 4 位宽度。这里仅检查最少位数，保留位的取值与判定无关。

例如六位掩码的 5.1 码流中，第四列的缩放码 465 以二进制 `1 110100` 开头。若按三列解释，随后的三路环绕集合会使用掩码 `0x34`，与前方 L/R 集合的 R 冲突。完整四列后的掩码 `0x38` 指向 Ls、Rs 和 LFE，可唯一确定该矩阵的边界。

[7.1 测试](../../tests/dts_mix_sets.py)使用九路物理输入，其中两路是中置的替换版本。首组 L、R、LFE 携带 Lo/Ro 矩阵。若只计八路活动输入，部分帧的短掩码为 `0x608`，与后续四路环绕的 `0x780` 重叠。其余帧的短解释只剩 93 位，拆分低位后剩 133 位，分别比所需的 94 位和 134 位少一位。四个 AU 的 4,096 个立体声样值与整数公式逐位一致。另一路带 Core 残差的 MA 与提前一帧传输的独立 XLL 混音，逐 AU 交换资产顺序，16,384 个声道样值与预期逐位一致。残差参考取自单独解码的 Core。

OOA 另保留替换版本自身携带并行矩阵的兼容规则，要求全部物理主声道均为活动目标。只有选中版本的增益及系数进入逆下混。替换组自身携带分层矩阵仍返回不支持。

[命令行对照](../../tests/dts_mix_sets.py)以 48 kHz 的两个中置版本携带相反极性的 Lo/Ro 系数，逐样本核对 A、B、B、A 的跨包切换与预卷，另以两个错开一个 AU 的资产核对完整声道床混音。[残差测试](../../tests/dts_xll_residual_tests.cpp)让固定环绕组的目标数从四路变为三路，再恢复至四路。四列矩阵的分包点落在最后一个系数内。中置版本 B 按到期 AU 的 Core 参考恢复，A 独立编码。[整数母带测试](../../tests/dts_xll_bed_tests.cpp)覆盖 128、176.4、192 kHz，逐声道核对低带、上带以及七个上带历史样本的恢复。[C 读取器](../../tests/dts_standalone_xll_host_tests.c)和命令行另以 192 kHz 码流核对延迟、预卷、连续切换和快照。发行码流的多版本矩阵仍需独立对照。

**类型 `000` 的独立补充输入**由 [ExSS 外部矩阵](#由矩阵分配的补充信号)分配。同组版本可以分散在其他集合之间，路数也可不同。解码器按当前帧的传输顺序选取活动集合，先在各自集合内还原信号顺序，再按实际路数依次占用矩阵行。活动信号总路数须等于资产声明，同一流 ID 内保持固定。切换流 ID 时可重新绑定。

相依帧沿用同一资产的矩阵时，行号仍按当前帧的活动信号顺序分配。假设单路替换组 A、B 选中 A，后面是固定信号 F，前两行依次接收 A、F。下一帧改选 B，前两行接收 B、F。如果同时将 F 移到替换组之前，前两行则接收 F、B。

[混音测试](../../tests/dts_exss_mix.py)核对交错排列、跨资产预取与版本切换。两组信号从 2+1 路变为 1+2 路时，仍对应三行输入。测试分别覆盖同频和 48 与 192 kHz 之间的双向转换。

### 声道组与位置

原生 XLL 的[扬声器映射](../../src/dts/speaker_masks.hpp)将 16 个 ExSS 组对应到 25 个位置。单个声道床最多八路。每个双声道组要求左右齐全。XLL 的独立位置位按各自的集合编号，输出按扬声器身份排列。以下三个直接映射的声道床均为八路。

| 布局 | XLL 逐声道掩码 | ExSS 与 MP4 组掩码 | 原生输出顺序 |
|---|---|---|---|
| 7.1 | `0x7a7` | `0x84b` | FL、FR、FC、LFE、Lss、Rss、Lsr、Rsr |
| 5.1.2 前高 | `0xa03f` | `0x2f` | FL、FR、FC、LFE、Ls、Rs、TFL、TFR |
| 中置与七路高度 | `0x1c8e001` | `0xc1a1` | FC、TFL、TFR、TFC、TC、TBL、TBR、TBC |

普通和分片 MP4 的 `ddts.ChannelLayout` 使用[表 E-5](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=283) 的组掩码。独立 XLL 轨的首个 AU 优先取 ExSS 的显式掩码。ExSS 省略分组时，可由当前到期、起始同步且带完整直接映射的 XLL 帧推导分组。两边都有非零声明且冲突时，`tracks` 将该轨标记为不可用，检查和导出返回错误。前高 5.1.2 的直接输出目标是 `5.1.2-top-front`。

兼容声道解码也使用当前可核对的 XLL 分组区分 Ls/Rs 和 Lss/Rss。延迟帧、非零同步偏移与 Core 恢复期间保留各自的时序和映射。不同后端的声道顺序可以不同，逐路比较时按角色对齐。

参考 WAVE 使用[微软的扬声器位定义](https://learn.microsoft.com/en-us/windows/win32/api/mmreg/ns-mmreg-waveformatextensible)。例如后中置高度 TBC 对应的 WAVE 位为 `0x10000`，XLL 位为 `0x00400000`，ExSS 组位为 `0x4000`。[音频校验工具](../../tools/verify_audio.py)按 WAVE 掩码的置位顺序核对参考及导出文件。

### 双频带合成

按 [TS 102 114 表 8-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=125) 读取频带数。高于 96 kHz 时，`bXtraFreqBands=0` 表示双频带，`1` 表示四频带，后者返回不支持。第 132、138 页的文字与表中伪代码有出入。两条 192 kHz 声道床验证流均符合表中取值，每组每段各有两个 NAVI 条目。

ExSS 双频带主床沿用 5 位 ABIT 的兼容约定。[外部矩阵输入](#由矩阵分配的补充信号)和 [DTS-UHD](dts-uhd-objects.md#双频带波形重构) 按该表的存储位宽和组数确定 ABIT。单个 16 位集合用 4 位，其余用 5 位。各组须有相同的频带数和采样率。每带分别恢复预测、声道重排、低位与嵌入的下混。上带首段还携带每路七个有符号历史值。按原始声道次序复原历史后，用[整数提升步骤](../../src/dts/xll_synthesis.cpp)交替输出两个相位。

[双频带测试](../../tests/dts_xll_bands_tests.cpp)覆盖四种校验模式、独立的上带排序与精度、跨段继承、192 kHz 整帧 PCM 和尾段损坏。合成系数由低带、上带及历史脉冲测得，逐步按 Q23 舍入。128 和 176.4 kHz 的验证使用合成码流。高采样率验证覆盖声道床和外部矩阵输入，固定高度和 HD 对象沿用 48 kHz 合同。

### 分层与并行逆下混

[TS 102 114 §8.6.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=151) 允许按位宽拆分主声道。解析器分别记录已读声道总数和主声道数。前者确定下一组信号的起点，矩阵的目标列数取决于下混方式。

| 方式 | 每个补充集合的目标 | 两个补充集合的撤销顺序 |
|---|---|---|
| 分层 | 此前 `bHierChSet=1` 的主声道与补充声道 | 第一组、第二组 |
| 并行 | 全部主声道 | 第二组、第一组 |

主集合的 Lo/Ro 等矩阵描述可选的降维输出。连续主集合中任选一个子头携带一张矩阵。按 [TS 102 114 §8.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=130)，输入数覆盖全部主声道，输出数由表 8-8 的降维类型决定。解析器沿后续子头的长度字段统计主声道，按完整矩阵尺寸定位扬声器掩码。恢复完整声道时保留原始主声道顺序，只扣除编码时实际混入的补充信号。混合两种拓扑待支持。替换集合与矩阵的组合见[上文](#xll-替换声道集)。

每个目标有一个缩放码和每路源信号的一个系数。按编码顺序累积缩放，先恢复 Core 差值和低位，再按表中顺序还原各频带。上带启用下混时，其七点历史使用同一矩阵。最终按扬声器身份输出。

**定点运算。** 增益表见 [附录 C.9 与 D.11](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=214)。本库沿用 DCA 参考输出的符号与舍入规则。本级先将逆增益绝对值与系数绝对值相乘，舍入后施加系数符号，再依次乘外层目标逆增益与源增益。缩放符号参与跨层运算和 Core 参考换算。负缩放及负系数恰好落在半步时，结果可能与 C.9 中直接对带符号乘积舍入的公式不同。

**跨位宽换算。** 以各组有效位数确定满幅，存储宽度只影响码字解析。设源信号整数为 `s`、组合后的 Q15 系数为 `g`，令 `k = 15 + 源有效位数 − 目标有效位数`。在目标声道中逐项扣除 `floor((g × s + 2^(k−1)) / 2^k)`。例如 16 位源样本 129 以等功率系数 23170 混入 24 位目标时，扣除 23351。每项只舍入一次，半步向正无穷取整。

[主床测试](../../tests/dts_xll_bed_tests.cpp)核对混合精度、矩阵列数和声道顺序。四主组加两补充组的 7.1 向量依次把同一张六输入矩阵放在四个不同子头中，逐样本核对全声道输出与掩码。[并行 5.1 样本](../../tests/fixtures/dts_xll_standalone.hpp)使用 24 位 L/R、24 位 C 和 16 位 Ls/Rs/LFE，覆盖 C 接口、裸流、MKV 和分片 MP4。另有 [Core 残差](../../tests/dts_xll_residual_tests.cpp)与 [192 kHz 双频带历史](../../tests/dts_xll_bands_tests.cpp)对照。跨位宽舍入与并行缩放由合成信号验证，商业发行流的逐位互通仍待核对。

## 声道流预卷

精确跳转到使用 Core 残差的 XLL 帧时，从已有快照恢复，或顺序提交同一条流上的前置 AU。预卷建立滤波、[XLL 跨包缓冲](#xll-跨包缓冲)和扩展绑定历史。

```sh
ooa streams decode dts input.dts output.f32le --preroll 1
ooa streams decode dts movie.mkv track.f32le --coded-stream 1 --preroll 12
```

`--preroll N` 从输入起点按编码顺序解码 N 个完整 AU 并丢弃其 PCM。指定时报告另列 `preroll_units`，其余统计只计算输出的 AU。输入须在预卷后至少剩一个完整 AU。默认值 0 从流首开始交付。自动模式和 `dts-bed` 在 XLL 初始等待期可交付同采样率的 Core 或 ES。导出无头 PCM 时，若完整床的布局或采样率与兼容信号不同，须预卷至首个完整 XLL 帧。需要保留开头的完整 Core 音频时，显式选择 `dts-core`。

[ABI 1.12](../HOST_API.md#dts-声道预卷) 与 [Python](../PYTHON.md#dts-声道预卷) 可将前置 AU 和正式输入分别提交。该接口作用于 Core 与 DTS-HD。DTS-UHD 点对象使用[检查点](dts-uhd-objects.md#按区间导出)恢复元数据和渲染状态。

## 读取容器中的原始轨道

带文件 I/O 的构建可在命令末尾接受 `--coded-stream N`。N 是 MKV、MP4 或 MOV 的从零开始的绝对流索引，计入视频和字幕。示例从第二条流提取 DTS 编码序列参与检查、解码或封装，磁盘无需中转裸流。

```sh
build/ooa streams inspect dts movie.mkv --coded-stream 1
build/ooa streams decode dts album.mp4 track.f32le --coded-stream 1
build/ooa pack dts-hd movie.mkv track.iec --coded-stream 1
```

`--coded-stream` 按解封装顺序读取原始包，保留编码预卷和结束填充，忽略 MP4 编辑列表与 Matroska 裁剪。诊断偏移从选中流的首字节起算，时间以编码采样为准。该模式适用于码流检查和载荷对照。按播放时间导出时需要另行处理容器时间轴。工具从 AU 与解码结果确定扬声器布局，容器的声道数字可能只描述兼容床。

## 实现边界

| 层 | 输入与行为 | 证据范围 |
| --- | --- | --- |
| [物理帧](../../include/ooa/dts_probe.hpp) | Core 的大端、小端、14 位、16 位打包，ExSS 头部与长度 | 从给定帧边界读取。帧内出现的同步字节不触发重同步 |
| [DTS-HD](../../include/ooa/dts_hd.hpp) | ExSS 头 CRC、呈现与资产索引、组件导航、XLL v1 头和分带 NAVI | 多资产检查与解码选取分开。仅在第一处声明的 XLL 同步、完整帧且可验证所有分段时报告尾部 |
| [访问单元](../../include/ooa/dts_access_unit.hpp) | 单个 Core、单个 ExSS 0、或大端 16 位 Core 加 0–3 个零字节对齐和 ExSS 0 | 按 32 位边界关联子流。多 ExSS、时长冲突和截断有明确诊断 |
| [基础 PCM](../../include/ooa/dts_decoder.hpp) | 原生解码，按真实扬声器重排。内嵌 Core 分片由流读取器合组后交付 | 非零向量覆盖 Core、ES、96/24、HRA、MA 与 Express。XLL 无损测试含 16/24 位与 48/96/192 kHz。IMAX 的独立声道证据待补 |
| [四路高度](../../src/dts/height.cpp) | OOA 原生解析 XLL 尾部的固定四声道组，按整数域逆折叠交付 7.1.4 | 限下述 48 kHz、24 位配置。动态对象、任意位置元数据与其他折叠参数另行验证 |
| [DTS-UHD](dts-uhd.md) | 独立 `inspect dts-uhd`，验证一种 Profile 2 声道混合的帧目录和连续帧时钟 | 可选 `dts-ace` 检查流组成并按编码顺序解码多路波形。[XLL 声道床、点对象与声场](dts-uhd-objects.md)由独立的场景路径解码 |

流式调用 `inspect_dts_access_unit(bytes, at_end)` 时，`need_more` 保留全部前缀。连续文件可能需要下一帧的头部来确定当前 Core 是否附带扩展。独立包传入 `at_end=true`，并核对 `consumed_bytes` 等于包长。C++ `DtsDecoder` 每次接收一个完整 AU，每条流持有一个实例并串行调用，结果拥有 PCM 和扬声器表。跨 AU 的 Core 分片使用 [C 读取器](../HOST_API.md#原生-dts-core-系列)或流命令。切流、错误或跳转后重置解码器并从可独立解码的位置预卷。

## 固定 7.1.4 的数值规则

[ETSI TS 102 114 V1.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf) 第 5、7、8 节分别描述 Core、扩展子流及 XLL。标准的声道组语法和预测公式用于还原整数采样。额外包头和四路绑定依据编码前后信号对照，范围限定到已验证的组合。

1. 48 kHz、每 AU 512 样本，按交付时钟对应一个完整 XLL v1 帧。活动声道集联合掩码为 `0x7a7`，对应 ExSS 兼容床 `0x084b`。可使用 48 kHz Core 参考或[独立 XLL](#独立-xll-空间呈现)。时钟、延迟、流 ID 和 7.1 扬声器身份必须匹配。
2. 通过主 XLL 的分段导航定位对齐后的扩展。只接受已验证的 22 字节包头及绑定，检查 CRC、四路独立声道组、独立 NAVI 和分段边界。支持 2–256 个等长分段，每段 2–256 个样本，分段数为 2 的幂。支持单频带的[高低位拆分与校验](#xll-采样精度)。额外频带待验证。
3. [原生高度解码器](../../src/dts/height.cpp)还原定长或 Rice 残差，应用固定预测或自适应线性预测、成对去相关和声道重排。四路签名由逐声道激励验证。
4. 高度信号采用 24 位存储，先按有效位数左对齐到 24 位，再依次将 TFL、TFR、TBL、TBR 的折叠分量从 FL、FR、Lsr、Rsr 减去。高度采样为 `h` 时，分量是 `(23170 × h + 16384) >> 15`，采用算术右移。最后除以 8388608 得到浮点 PCM。[分包的 XLL](#xll-跨包缓冲)按到期的完整帧执行同一校验。越界或未验证的绑定返回错误。
5. 自动模式建立高度绑定后，丢失高度组、切换 XLL 流 ID 或改变绑定均需重置读取器。高度扩展损坏时返回错误。Core 残差从零历史起步时也能得到 `fallback_units=0`，精确跳转仍需恢复滤波历史。

## DTS-HD 选轨和区间导出

### QuickTime 的 DTS 压缩包

`qt  ` 主品牌的 MOV 可在没有 `ddts` 的 `dtsc` 条目中描述单资产 DTS。读取器识别 [QuickTime v1](https://developer.apple.com/documentation/quicktime-file-format/sound_sample_description_version_1) 和 [v2](https://developer.apple.com/documentation/quicktime-file-format/sound_sample_description_version_2) 的压缩包表（`compressionID = −2`）。每个表项对应一个完整 AU，呈现类型由码流识别。播放时核对采样率、编码声床宽度和包时钟。电影编辑及跳转按选中音轨换算。独立 Core 与 HD 扩展可打在同一包中，内嵌于 ExSS 的 Core 和多资产目录另行处理。

[容器回归](../../tests/dts_ma_container.py)覆盖纯 Core 兼容输出、MA 和固定高度。固定帧数指向完整呈现，例如 96 kHz MA 的 1,024 帧对应 48 kHz Core 的 512 帧。在 44.1 kHz 的媒体时基中，三个连续 512 点的 AU 应结束于 512、1,024、1,536。若封装时间表提前一整个采样，读取器报告时钟不连续。

### 轨道选择

完整 CLI 的 `--dts-native-objects`、`--dts-hd-objects` 和 `--dts-hd-mode1` 可读取 48 kHz 裸流，以及本地 MKV、MOV、普通 MP4 和分片 MP4 中符合对应呈现的音轨。`--dts-native-hra` 从同类文件读取 44.1、48、88.2 或 96 kHz 声道床。`--dts-native-express` 支持裸流、Matroska 和普通或分片 MP4。用 `ooa tracks` 查看从 0 开始的绝对流编号。多条 DTS 音轨需要 `--stream N`。在多节目音轨中读取对象时，用 `--dts-native-objects --presentation N` 指定节目。

MP4 的 `dtse` 轨限单一采样描述。存在 `ddts` 时核对构造类型 18、采样率、时长和延长标志。兼容缺省 `ddts` 的旧式单资产轨道时，采样条目可写实际采样率，也可按 [ETSI TS 102 114 E.2.2.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=281) 将 16、22.05、24 kHz 分别写为 32、44.1、48 kHz。[剪辑和区间导出](../../tests/dts_express_container.py)均按 ExSS 资产的实际采样率定位，多个节目共用同一资产时也适用。

```sh
ooa tracks movie.mkv
ooa render concert.mp4 --stream 1 --dts-native-hra --target 7.1 --output bed.wav
ooa render music.mkv --dts-native-express --target 5.1 --output mix.wav
ooa inspect movie.mkv --stream 1 --dts-hd-objects
ooa render movie.mkv --stream 1 --dts-hd-objects --target 7.1.4 --output full.wav
printf '48000 12000\n0 24000\n' > excerpts.txt
ooa render movie.mp4 --stream 1 --dts-hd-objects --target binaural \
  --ranges excerpts.txt --interval 24000 --max-checkpoints 128 --output excerpts.wav
```

目录的 `probe=first_access_unit` 表示首个 AU 已经由 `dts_profile_option` 指示的读取器解码。声明 XLL 缓冲的对象轨优先试用原生对象读取器。若有起始等待，`probe=first_lossless_access_unit` 表示已解出首个完整 XLL 帧。对象轨的 `channels` 取该帧的兼容声道数，HRA 的 `channels` 来自解码后的声道床。实际场景的各条信号与点对象见 `inspect`，输出声道见渲染报告。完整扫描还会校验后续的时钟、绑定和扩展。[原生容器读取器](../../src/container/reader.hpp)索引本地文件，[播放时间线](../../src/cli/timed_audio.cpp)按所选节目的采样率核对 AU 时钟。

- **MKV** 支持一个包内多个完整 AU，以及 Xiph、EBML 和定长分帧。恢复包头后的每个 Block 上限 64 MiB。`DiscardPadding` 按整块分配一次，保留范围与轨道 `CodecDelay` 之后的样本取交集。`source_byte` 按拼接后的编码流计数，`packet_position` 和 `packet_offset` 分别给出块位置和解封装包内偏移。`packet_pts` 使用块首时间戳和 `BlockDuration` 或 `DefaultDuration` 推算后续分帧的时间戳。缺少时长时，后续分帧记作 `null`。区间导出按每个 lace 的有效载荷偏移定位。采用去头压缩时，每个 lace 的索引先引用轨道的公共帧头，再引用包体，可按区间导出。
- **MP4 和 MOV** 支持正时长、1 倍速的媒体段，[可重复、逆序排列或部分重叠](dts-independent.md#quicktime-选轨与剪辑)。普通和分片文件均按媒体时钟取起点、按电影时钟取时长，两个绝对端点分别向上取整到 PCM 样本。每次引用流尾时，时长允许小于一个电影刻度的取整误差，输出裁到实际可用的样本。分片文件中唯一的 `(0, 0)` 编辑代表完整轨道。空编辑（`media_time = -1`）和变速编辑会报错。显式 `--dts-start-at-xll` 从每段剔除 XLL 预卷，全部落在预卷内的列表导出零帧。`source_byte` 为文件偏移。普通 MP4 还兼容[单个样本打包多个完整 AU](../../tests/dts_hd_mp4_cli.py)的文件，`ddts` 描述单个 AU，`stts` 记录整组时长。分片要求每个样本一个完整 AU。单个时长和累计解码时间都按轨道时基核对，允许小于一个刻度的取整差，跨片保持余量。48 kHz 下的 512 样本与 96 kHz 下的 1,024 样本在 90 kHz 时钟下均为 960 刻度。在 10 kHz 下可按 106、107、107 个刻度循环，每三个 AU 合计 320 刻度。

`ooa capabilities` 对 HD Objects v1 报告 `dts_hd_seek` 和 `dts_hd_binaural_seek`，对 `--dts-native-objects` 报告 `dts_native_hd_seek` 和 `dts_native_hd_binaural_seek`，对独立 XLL 报告 `dts_native_xll_seek` 和 `dts_native_xll_binaural_seek`，对 HRA 报告 `dts_native_hra_seek` 和 `dts_native_hra_binaural_seek`，对 Express 报告 `dts_native_express_seek` 和 `dts_native_express_binaural_seek`。双耳目标限 48 kHz。区间文件每行给出起点和长度，以补偿延迟、拼接编辑后的 PCM 帧计，从 0 起，可乱序或重复读取。上例先导出第 1 秒起的 0.25 秒，再导出开头 0.5 秒。首次建表需顺序处理全轨。报告中的 `checkpoint_frame` 对应第一段的编码流采样位置，预卷和读量累计各段，含解码重试。详见 [宿主索引](../HOST_API.md#dts-hd-的-c20-索引)。

### 适配扬声器布局

`ooa capabilities` 报告 `scene_adapt_bed=true` 时可用 `--adapt-bed` 将混合场景导出到缺少部分源声道的扬声器布局。例如将 7.1.4 床和独立对象直接渲染到立体声，或从 MKV 的第二条轨道导出 5.1。

```sh
ooa render input.dts --dts-native-objects --adapt-bed --target 2.0 --output stereo.wav
ooa render input.mkv --stream 1 --dts-hd-objects --adapt-bed --target 5.1 --output surround.wav
```

该选项适用于 `--dts-native-express`、`--dts-native-hra`、`--dts-native-objects`、`--dts-hd-objects` 和 `--dts-hd-mode1`，可与 `--ranges` 合用。源端先做对象与高度的逆折叠，再按[声道床适配规则](../rendering.md#声道床适配)混音。位置独立的对象始终按目标几何渲染。立体声省略 LFE。JSONL 的 `segment` 记录 `adapt_bed=true`。默认要求目标扬声器覆盖全部床角色。

## DTS-HD Objects v1

ABI 1.14 的 `OOA_DTS_HD_OBJECTS_V1` 接受下列 48 kHz、每 AU 512 个样本的访问单元。每个对象保留自己的单声道波形和位置。渲染后的目标布局与原始波形数量分别报告。

| 参考床 | 扩展 | 场景输出 | 每帧的 `hd_fold` |
|---|---|---|---|
| 5.1 | D0 单层，Mode 1 | 5.1 床与 1 个点 | `explicit` |
| 7.1 | D1 双层，Mode 0 | 7.1.4 床与 2 个点 | `position`，近似还原 |
| 7.1 | [D0、D1、D3 双层，Mode 1](#dts-hd-mode-1-v1) | 7.1.4 床与 1、2 或 4 个点 | `explicit` |

```sh
ooa inspect input.dts --dts-hd-objects
ooa render one-point.dts --dts-hd-objects --target 5.1 --output room.wav
ooa render pair.dts --dts-hd-objects --target 7.1.4 --output overhead.wav
ooa render pair.dts --dts-hd-objects --target binaural --binaural-filters oar-direct --output ears.wav
```

`ooa capabilities` 的 `dts_hd_objects_v1` 表示读取器可用。C 宿主通过 [DTS-HD Objects v1](../HOST_API.md#dts-hd-objects-v1) 查询，Python 使用 `library.dts_reader(presentation="hd_objects_v1")`。原来的 `--dts-hd-mode1` 只接受表中最后一行。默认读取仍输出具名声道。

### LCR 分量与五点混合场景

ABI 1.15 的 [扩展对象源](../HOST_API.md#dts-hd-扩展对象源)沿用 `OOA_DTS_HD_OBJECTS_V1`。C 宿主单独查询并设置 `OOA_DTS_HD_EXPANDED_SOURCES`。CLI 的 `--dts-hd-objects` 和 Python 的 `hd_objects_v1` 在库报告 `dts_hd_expanded_sources` 时自动协商。未启用该标志的 C 宿主保持 ABI 1.14 的读取范围。

**D0 前方三分量。** [公开测量](https://github.com/harletty/harletty-bridge/blob/649fde121078ac78c054ff304a318c6b16e40bc9/docs/private-metadata-probe.md#the-three-component-form-under-the-d0-marker)记录了一种 52 字节的受保护前缀。类型 241 声明一个对象，附加字段为 `0x04`，其后两段 20 位参数只接受观测到的固定组合。三个位置条目各自对应一条波形。每条波形在水平面 0°、−30°、+30° 中占一个方位，从对应的 C、L、R 参考声道按单位增益扣除。三者各出现一次。未知方向、重复方位、错误的续接标志或波形数不符时拒绝绑定。

`hd_declarations=1` 和 `hd_fold=components` 表示这个对象按三条分量交付。宿主从位置读取实际方位。7.1.4 床加三个点共 15 条独立信号，按 7.1.4 渲染时各点回到自身的扬声器。

**D4 五点。** [D4 载荷的公开记录](https://github.com/harletty/harletty-bridge/pull/55)给出五条对象波形和四条固定高度波形。五个声明的索引为 0 至 4。位置和辅助字段按声明顺序读取，各自绑定同索引的波形。两层均按本层公共头读取帧长、分段和 NAVI，支持首组帧长字段为 13 位的长帧。输出的 7.1.4 床加五个点共 17 条信号。

- 显式行按 Q15 计算，缺席行和空掩码贡献为零。位置估算使用[位置折叠模型](#位置折叠模型)。同帧两种方式并存时 `hd_fold=mixed`，全部显式或全部估算分别为 `explicit`、`position`。C 接口的 `hd_position_mask` 和 CLI、Python 的 `hd_position_ids` 标出估算项。
- 连续 D4 序列按索引保留上一次的位置增益目标。中间的显式行只作用于当前 AU。该索引回到位置模式时，从保留的目标插值至新目标。退出 D4 或重置即清空对应历史。跳转时，前置输入需要覆盖每个估算项最近的一次位置更新。D1 的成对切换规则保持不变。
- 检查工具 `ooa streams inspect dts` 报告声明数、位置位集及每个点的 `fold_codes`、`target_gains` 或 `component_gains`。后端 `dts_profile` 可能沿用前一帧的标签，判断场景组成时应读取这些对象字段。

[三分量和五点测试](../../tests/dts_hd_sources_tests.cpp)覆盖前方分量的全部排列、带有效 CRC 的错误声明、D4 索引重排、按点切换折叠方式、残差预卷和重置。[载波测试](../../tests/streams_cli.py)从各自的 IEC 61937 突发帧逐字节还原了两组输入。另将这两条自写轨道复用到 MKV、MP4、MOV，`ooa_streams --coded-stream` 的两条轨道在三种容器中均与裸流的扩展检查、兼容床 PCM 和压缩突发帧一致。此项对照覆盖编码序列，按容器时间轴裁剪的对象渲染和硬件直通仍待验收。

混合模式、空行与历史规则通过自写码流及固定参考实现核对，公开测量尚缺发行流的逐点模式真值。

### 参考床与波形

主 XLL 使用 24 位 ExSS 声明。按照 [TS 102 114 表 8-4 与表 8-8](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=124) 读取直连声道集，按层级和降混类型跨过系数表，合并各组显式扬声器掩码。解码器核对 ExSS 声道组、XLL 位置和基础 PCM 输出身份。相同的后端侧环绕标签可能来自 Ls/Rs 或 Lss/Rss。缺少可核对的显式位置或身份冲突时，读取器停止交付扩展场景。

- [单层 D0](https://github.com/harletty/harletty-bridge/blob/649fde121078ac78c054ff304a318c6b16e40bc9/docs/private-metadata-probe.md#the-object-only-variant-on-a-51-bed) 的参考掩码为 `0x00f`，主 XLL 活动声道集联合掩码为 `0x03f`。六列按 C、L、R、Ls、Rs、LFE 排列。组标志 1 后只有一条独立对象波形。按下述 Q15 规则扣除对象，保留六路声道，`standard_heights` 为零。
- 双层扩展的参考掩码为 `0x84b`，主 XLL 活动声道集联合掩码为 `0x7a7`。八列按 C、L、R、LFE、Lsr、Rsr、Lss、Rss 排列。类型 3 映射和四路高度恢复沿用 Mode 1 的规则。
- `ooa streams inspect dts` 可单独检查扩展波形与保护字段。单层和位置模式输出 `hd_objects_v1`，已支持的双层 Mode 1 保留 `hd_mode1_v1`。前者按模式提供显式的 `fold_codes` 或推算的 `target_gains`。扩展校验失败时仅给出错误，能确认的载体类别以已通过 CRC 的元数据为准。兼容床输出和完整场景由宿主读取器另行验证。

### 位置折叠模型

D1 的两种形式由源声明区分。短式每个点携带四位选项值 1 和单位半径位置，省略显式折叠行。以下为 OOA 对[公开测量](https://github.com/harletty/harletty-bridge/blob/649fde121078ac78c054ff304a318c6b16e40bc9/docs/private-metadata-probe.md#the-mode-0-law-the-encoders-object-renderer)的独立几何实现，适用于 D1 双点及 D4 中单位增益的位置点。推算误差会留在还原的声道床里。

1. 在 0°、±30°、±90°、±150° 布置水平全频参考点，上下各加仰角 ±45° 的虚拟环。LFE 权重恒为零。
2. 在相邻方位间分解水平投影，得到左右分量 `a, b`，垂直分量取绝对值 `z`。若 `z ≤ a + b`，两条对角线的三角剖分给出两个非负解。左侧虚拟点的水平分量取 `max(0, z − b)` 与 `min(a, z)` 的均值 `t`。真实点功率为 `a − t, b − z + t`，虚拟点功率为 `√2 t, √2 (z − t)`。
3. 极区将方向投影到虚拟环平面，合并所有包含投影点的三角形重心坐标。投影点落在三角形内部时计全权，落在边上时计半权。加权累加的结果作为虚拟点功率，参与下一步分配。水平带和侧面带连续。仰角绝对值超过 45° 时，跨过环内弦线可能改变参与的三角形数量，引起增益跳变。网格中有 844 组角度码落在环内弦线上，对应 366 个方向。天顶、天底各有 240 个方位码指向同一方向，各自的增益与方位码无关。
4. 位置选项 `0x20` 用同方位和左右各偏 45° 的三个水平探针，将虚拟点功率按 1、½、½ 加权分配。每行归一化。选项 `0x24` 将全部功率归给同方位真实点。合并功率并归一化，开方得到振幅增益。
5. D1 连续位置帧在样本 `n = 0…511` 用 `previous + (target − previous) × n / 512` 扣除各点贡献。首次输入、重置后及显式行切回位置模式时直接使用当前目标值。预卷传递前一帧目标，包括建立 Core 残差历史的首帧。增益插值只作用于兼容混音的分离。D4 按[各点历史](#lcr-分量与五点混合场景)选择起始目标。交付的点位置在 AU 起点更新，整帧保持。

[自写码流](../../tests/fixtures/dts_mode1.hpp)覆盖基础五种组合、D0 三分量与 D4 混合模式，共七种，每种两帧。与社区实现 [dca 0.9.0](https://github.com/harletty/harletty-bridge/tree/649fde121078ac78c054ff304a318c6b16e40bc9/dca) 对照的 192 个源平面共 98,304 个 float32 样本逐位相同，36 个位置的笛卡尔分量差小于 10⁻¹²。55,296 个分离后参考床样本的最大绝对差小于 10⁻⁹，18 组角度与选项的目标增益差小于 3 × 10⁻⁸。覆盖全部 240 × 121 组角度码和两种选项的[离线对照记录](https://github.com/SamKuler/OpenObjectAudio/pull/79)报告，与 dca 折叠渲染器的目标增益最大差为 7.3 × 10⁻⁹。

[轨迹测试](../../tests/dts_mode1_tests.cpp)覆盖连续 7 个 AU。第一点从前方仰角 85.5° 经天顶移到后方仰角 85.5°，第二点在仰角 60° 跨过后方 ±180°，并在同一位置切换为选项 `0x24`。正向混音与分离共用目标增益函数，逐列还原已知母带验证了增益插值和历史传递。另用弦线交点 (−180°, 60°) 的几何解核对直接折叠权重。商业发行素材、连续运动的真实编码规律与商业渲染器的等价性仍待验证。

## DTS-HD Mode 1 v1

此实验模型从一帧 DTS-HD 的 7.1 兼容混音中分离出 7.1.4 声道床和 1、2 或 4 个点对象。含 VQ 和 HRA 表的 SDK 通过 [C ABI 1.13](../HOST_API.md#dts-hd-mode-1-混合场景) 和 [Python](../PYTHON.md) 交付各自的 PCM。默认声道路径保持原有行为。完整 CLI 用显式选项读取裸流或容器中的编码轨。

```sh
ooa inspect input.dts --dts-hd-mode1
ooa render input.dts --dts-hd-mode1 --target 7.1.4 --output room.wav
ooa render input.dts --dts-hd-mode1 --target binaural --binaural-filters oar-direct --output ears.wav
```

`ooa capabilities` 的 `dts_hd_mode1_v1` 表示读取能力。渲染另查目标布局和滤波器。默认扬声器输出需要完整容纳床的角色，也可显式[适配扬声器布局](#适配扬声器布局)。双耳使用 48 kHz 场景渲染器。按 ID 筛选仅对 DTS-UHD 对象开放。

### 帧结构和信号

- 主 XLL 和兼容床沿用[固定高度路径](#固定-714-的数值规则)的 48 kHz、512 样本、24 位和扬声器身份约束。原生解码器从带 Core 的 XLL 或独立 XLL 得到兼容床，再独立解码附加波形。`hd_ma` 和 `hd_ma_x_imax` 标签均可能出现。判定依据是 XLL 尾部的实际字段、校验和信号布局。
- [扩展读取器](../../src/dts/hd_objects.cpp)按声明顺序解析类型 241 的 D0、D1、D3 单点记录及类型 3 的四路高度映射，验证元数据 CRC。每个对象为单位半径、单位增益。附加记录仅保留存在标志。角度按半度定点数表示，水平向右为正，位置在 AU 起点更新，帧内保持。
- 两组附加波形的掩码依次为 3、2，私有同步字为 `0x34388c4f`。各组分别读取公共头、组头、NAVI 及分段，依照声明的帧长定位下一组。首组按点索引排列，第二组为 TFL、TFR、TBL、TBR。每组独立校验三个头部的 CRC、分段样本总数和零填充。单频带组使用 24 位存储、16 至 24 个有效位。各层独立声明[低位拆分与校验](#xll-采样精度)，在逆折叠前左对齐到有符号 24 位。
- `ooa streams inspect dts` 遇到匹配前缀时在资产中输出 `hd_mode1_v1`，包含每组位深与段数、角度码、折叠码及附加记录标志。扩展校验失败时只给出 `error`。此工具可单独检查两组波形。兼容床身份、时钟、联合重构与渲染需用上述读取器验证。

### 逆折叠规则与验证范围

对象行的八列依次为 C、L、R、LFE、Lsr、Rsr、Lss、Rss。缺席列在检查报告中记作 0。已置位列的码值 `c` 取 1 至 61，增益为 [TS 102 114 表 D.11](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=275) 的零基索引 `4 × (c − 1)` 对应的 Q15 值。四路高度按顺序折入 L、R、Lsr、Rsr，折叠码限 55 或 61，分别对应 23170 或 32768。

每路采样先按有效位数对齐到有符号 24 位。对每个参考声道，从兼容混音中逐项减去 `floor(signal × gain_q15 / 32768 + 0.5)`。结果越界时报错。对象与高度各自保留独立波形。

[公开测量](https://github.com/harletty/harletty-bridge/blob/649fde121078ac78c054ff304a318c6b16e40bc9/docs/private-metadata-probe.md#mode-1-variable-data-and-waveform-validation)提供私有字段和部分增益的依据。增益码到表项的完整映射、逐项舍入和帧内保持是 OOA v1 的数值约定。验证分为两层。

1. [合成码流](../../tests/fixtures/dts_mode1.hpp)每种对象数各两帧。与社区实现 [dca 0.9.0](https://github.com/harletty/harletty-bridge/tree/649fde121078ac78c054ff304a318c6b16e40bc9/dca) 比对了 48 个兼容床平面、24 个高度平面、14 个对象平面和 14 个位置。D1 使用合成的 20 位扩展，D0、D3 为 24 位。
2. [母带往返测试](../../tests/dts_mode1_tests.cpp)按上述规则将对象和高度混入已知 7.1 信号，解码后逐样本核对 12 路床及全部对象。另验两层长度、校验、映射与残差预卷。

商业发行覆盖率、其他 D0/D1/D3 变体、多资产缓冲、辅助记录的替代呈现、连续插值和商业渲染器等价性仍待验证。

## 厂商工具与验证范围

| 来源 | 可验证的内容 | 还需要的证据 |
|---|---|---|
| [DTS:X MediaPlayer](https://dts.com/insights/dts-announces-new-dtsx-tools-for-content-professionals/) | 对打包前的 DTS 音轨与视频做专业质检 | 确认工具版本支持目标码流及呈现。逐样本核对还需取得同一呈现、同一布局的未处理多声道 PCM。厂商公告未说明 WAV 导出能力 |
| [DTS:X Encoder Suite](https://dts.com/insights/new-dtsx-tools-for-content-professionals/) | 用已知母带生成 DTS-HD 或 DTS:X 码流，在配套 MediaPlayer 中检查编码结果 | 保存原始声道、对象轨迹、编码设置与码流摘要。无损声道核对延迟、长度和扬声器顺序后再逐样本比较 |
| [DTS Sound Unbound 的 DTS:X 解码器](https://dts.com/dts-sound-unbound-faq/) | 在使用系统解码器的 Windows 播放器中复核播放兼容性。DTS 提供试用与授权 | 确认播放器实际选中的解码器及版本。MKV 解封装、系统空间处理和设备输出分别记录 |

[DTS-UHD 声道床](dts-uhd-objects.md#声道床与波形顺序)的互通测试应记录工具版本、Profile、节目、帧率和采样率。给每个输入声道写入时刻和极性各异的脉冲，用母带核对原始 XLL 波形的身份。对声道床和 Ambisonics 声场分别选取一个命中[渲染例外矩阵](dts-uhd-objects.md#渲染例外矩阵)的布局和一个未命中的布局。保留两次解码的声道标签、采样延迟、增益处理设置及 PCM，单独比较矩阵切换点和低频声道。当前覆盖来自公开规范和合成码流，厂商工具的对应 Profile 和输出仍待核对。

[DTS-UHD 类型 7](dts-uhd-objects.md#新点的首次登记)的互通验证需要保留编码器版本、具体 profile、原始位置时间线与同一输入的参考输出。用已知方向的三个点开始，在帧中途加入左右环绕两点，随后停用并恢复这两点。核对首次出现时刻、声道增益及恢复时的平滑历史。同步帧复用同一编号时，分别检查延续点和新点。厂商播放器支持 DTS:X 这一项信息本身无法确定特定 profile 的参数读法。

[增强点对象](dts-uhd-objects.md#增强点对象控制)的厂商对照需要分别测量吸附边界、等距候选、两层高度排除和弧形扩散。在同一布局上固定单个声源，依次改变一个参数。记录每路增益、被排除声道的残余电平和矩阵切换点。保留播放器版本、码流 Profile、输入摘要、参考 PCM 与原始声道顺序。仅有监听结果时记录播放兼容性。

[对象交互](dts-uhd-objects.md#对象响度与交互控制)的验证须先确认工具支持相应 DTS-UHD Profile 及交互设置。使用带已知中心轨迹的点群，按同一节目与布局分别导出默认输出、仅改增益、仅改位置和命中矩阵时的结果。比较各声道电平和目标跳变时刻时，记录响度管理、增益平滑和设备后处理设置。厂商工具仅提供试听时，记录可用操作与播放结果，逐样本验收留待取得可导出的参考信号。

以 ETSI 语法、已知输入和独立数学公式建立可重复测试。FFmpeg、社区 dca 等用于差异定位。原生 Core 的可选 [VQ 与低频响应数据](../../third_party/etsi/README.md#dts-core-响应测量)默认由 dcadec 0.2.0 解码合成信号测得。FFmpeg 的 DCA 解码器与 dcadec 有共同技术来源，两者的响应对照仅用于回归。厂商对照须独立提供码流和已知响应，分别核对预测系数、高频子带与低频脉冲。仅有 7.1.4 混音时，比较范围限于该布局的渲染结果。验证对象重构还需分离前的源信号、轨迹与时间基准。

## XLL 采样精度

[原生 XLL 解码器](../../src/dts/xll.cpp)由 [DTS-UHD 对象](dts-uhd-objects.md)、[原生主床](#原生-xll-主声道床)、固定高度扩展和 HD 对象扩展共用。ExSS 主床和外部矩阵输入支持 16 至 24 位存储。UHD 对象支持 16 或 24 位存储，HD 对象及高度扩展要求 24 位存储。有效位数为 16 至存储位宽。依据 [TS 102 114 表 8-4](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=124)，分配码的长度取决于存储位宽与声道集数。浮点 PCM 的归一化按有效位数计算。

[§§8.4–8.6](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=137) 的单频带数据以 NAVI 中每段、每组的长度为界。先解出高位并完成跨段预测和成对去相关，再按原始声道顺序合入无符号低位。支持固定与逐声道可变分割。每段的低位字节数必须与声道位宽及样本数一致。按公共头指示分别核对高位、低位的 CRC16。制作端若已削减位宽，解码器按剩余码字和削减量恢复量级，丢弃的低位信息无法还原。

[§8.3.2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=129) 的 WAV 移位文字和 [§8.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=149) 的输出字组装方向有差异。OOA 对照有符号母带与独立解码路径，按后者将有效整数左对齐到存储位宽。对于 20 位高度采样，先乘 16，再在 24 位域中对折叠分量舍入。[高度测试](../../tests/dts_decoder_tests.cpp)覆盖正负半单位边界和 16、18、20、24 位高度信号。

[HD 对象层测试](../../tests/dts_mode1_tests.cpp)覆盖独立位宽、定宽和可变拆分、削减量、四种 CRC 设置及末段破坏。七类自写场景各编码四个 AU，拆分与整字两种形式的 196,608 个 PCM 样本逐字节一致，对象位置与时间一致。该轮对照中的原生入口与旧版 DCA 入口共用扩展层解码，独立波形依据来自制样前的整数信号。

[拆分码流测试](../../tests/dts_uhd_xll_tests.cpp)从两路双极性波形生成预测残差，涵盖极值、逆序配对、跨段继承、四种频带校验模式及位宽调整。同一组残差另封成常规 ExSS 立体声，逐样本比对原生对象与原生主床。当时的完整构建另核对了 FFmpeg DCA 的输出。该对照验证波形恢复，私有对象关联和运动时序需另行验证。

## 复验

[独立编码与母带对照](dts-independent.md)覆盖多段 XLL、7.1 与固定 7.1.4 的跨包预取、预卷和裸流及分片 MP4 跳转。`ooa streams inspect dts` 对完整的 XLL 导航表报告 `xll_segments` 与 `xll_scalable_lsb`，用于核对每个 AU 的分段数和低位拆分方式。

默认的 C++ 测试用自写比特流检查分帧、CRC、残差、声道身份、恢复与重置。`tests/streams_oracle.py` 可用单独安装的 FFmpeg 命令行生成 Core 信号，比较 PCM 与压缩载波。该工具仅在运行对照时使用。

[带 Core 的 XLL 对照](../../tests/dts_ma_reference.py)使用自写码流和外部 FFmpeg 9.1 的 `+bitexact` 输出。按扬声器身份重排后，七条流的 54,272 个声道样本逐字节一致。固定高度样例只比较 7.1 主床。另两条流的起播各相差一个 AU。首帧使用中置残差时，FFmpeg 在 AU 0 输出 Core。同步字后拆包且声明等待一帧时，FFmpeg 在 AU 1 仍输出 Core。测试对照独立的 Core 解码结果，分别用已知整数差值和完整 XLL 流验证 OOA 在这两帧上的输出，其余 AU 逐字节一致。

```sh
python3 -B tests/dts_ma_reference.py build-core/ooa_streams build-core/ooa_dts_host_fixture
```

原生 Core 的参考测试使用外部 FFmpeg 进程，运行时解码库可独立构建。`--native` 的语料对照使用同一套测量表构建。

```sh
python3 -B tests/dts_core_filter_reference.py build-core/ooa_streams
python3 -B tests/dts_core_reference.py build-core/ooa_streams --fixture build-core/ooa_dts_host_fixture
# 可选，用本地 libdcaenc v3 动态库编码合成输入
python3 -B tests/dts_core_reference.py build-core/ooa_streams --libdcaenc /path/to/libdcaenc.so --all-clocks
# 启用测量表后的逐地址验证
python3 -B tests/dts_core_vq_reference.py build-core/ooa_streams
python3 -B tests/dts_core_96_filter_reference.py build-core/ooa_streams
```

第一组用逐带脉冲和极值检查两种合成滤波器，共 136,192 个样本。完美重构滤波器有两对反对称系数（239/272、248/263）在印刷精度下相差一个 Q21 单位，按逐带脉冲的定点输出校准。第二组覆盖 32、44.1、48 kHz，768、1509 kbit/s 和五种布局。835,584 个全频样本与 `+bitexact` 输出一致。LFE 使用浮点解码参考，49,152 个样本的实测最大误差为 1.125 个 Q23 单位，测试上限为 2。[残差向量](../../tests/dts_xll_residual_tests.cpp)另验重排、舍入、跨组映射、历史、有效位宽与溢出。

[倍频验证](../../tests/dts_core_96_filter_reference.py)覆盖 142,336 个定点样本，另用 16,384 个样本核对同一 Core 在开启与关闭上半区子带时的 96/24 与 XLL 输出。该对照中，显式 96/24 的 PCM 随 X96 修正变化，XLL 保持原值。

[倍频残差测试](../../tests/dts_xll_residual_tests.cpp)覆盖三种 Core 时钟。48 kHz 输入的含残差样本可直接与 FFmpeg 9.1 的定点输出对照。32、44.1 kHz 输入的含残差 AU 在 FFmpeg 9.1 的定点模式下被拒绝。对这两档时钟，用无子带修正的 64 带合成得到 Core 参考，逐样本加入自写差值，再将结果独立编码为 XLL 比较完整输出。该对照验证重构公式，外部编码器的残差互操作仍待验证。

[逐地址验证](../../tests/dts_core_vq_reference.py)使用与测量脚本分开的码流生成器，覆盖 4,096 个预测地址、1,024 个高频地址、跨帧联合编码与峰值输入。436,736 个样本与 FFmpeg 9.1 定点输出一致。该次测量和对照均使用 FFmpeg。独立 WAV 证据见下文。

独立编码对照使用 [harlettizer 8315155](https://github.com/harletty/harlettizer/tree/831515549097b155e852a07a6b0d5645781f0484) 的外部制样工具（GPL-3.0-or-later）。其代码只链接临时生成器。下列命令需支持 edition 2024 的 Rust，输出在临时目录。

```sh
hz=/path/to/harlettizer
work=$(mktemp -d)
rustc --edition=2024 -O --crate-name hz_core --crate-type rlib "$hz/crates/hz-core/src/lib.rs" --out-dir "$work"
rustc --edition=2024 -O --crate-name hz_dca --crate-type rlib "$hz/crates/hz-dca/src/lib.rs" --extern hz_core="$work/libhz_core.rlib" --out-dir "$work"
rustc --edition=2024 -O tests/fixtures/dts_reference.rs --extern hz_dca="$work/libhz_dca.rlib" -L dependency="$work" -o "$work/generate"
"$work/generate" "$work/vectors"
python3 -B tests/dts_reference.py build/ooa_streams "$work/vectors"
python3 -B tests/streams_oracle.py build/ooa_streams --ffmpeg /path/to/ffmpeg
# 文件配置另验多轨选择与编码序列
python3 -B tests/streams_tracks.py build/ooa_streams "$work/vectors" --ffmpeg /path/to/ffmpeg
```

[制样程序](../../tests/fixtures/dts_reference.rs)先保存母带，再编码。主向量依次单独激励每一路，然后同时激励所有声道。额外八组覆盖分段数、单最低有效位、极值、脉冲、反相和静音。[验证程序](../../tests/dts_reference.py)按扬声器身份重排后逐字节比较，另检查冷启动与中途缺失高度的输出回滚。[AndroidX 抽取测试](https://github.com/androidx/media/pull/2485)两条静音流各 94 个 AU，用于验证分帧、兼容床和传输。[双轨容器对照](../../tests/streams_tracks.py)在 MKV、MP4、MOV 中各检查一条固定 7.1.4 和一条 7.1 流，从第 12 个 AU（从 0 计）开始的输出与完整顺序解码的相应片段逐字节比较。商业发行音轨、独立对象参考及功放输出另行验收。

### ES、96/24 和 HRA 逐声道对照

[扩展层测试](../../tests/dts_xxch_reference_extensions.py)按 [TS 102 114 表 E-2](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf#page=282)生成构造 2 至 13 的裸流。44.1 和 48 kHz 各验 15 条，8、12、16、22.05、24、32 kHz 各验 9 条，11.025 kHz 验 3 条。共 87 条，每条含四个连续 AU，带 XCh 的构造分别开启和关闭 ES 矩阵。各全频声道的脉冲到达时间不同，低频使用独立的正负脉冲。测试逐路核对 5.1、6.1、7.1 的扬声器身份、采样率、帧数和 PCM。

| 对照 | 实测范围与结果 |
| --- | --- |
| FFmpeg 9.1 独立进程 | 核对 WAVE 掩码 `0x60f`、`0x70f`、`0x63f` 后按声道重排。1,433,600 个定点样本逐样本一致。构造 2 的 36,864 个 LFE 样本单独对照浮点路径，最大绝对差 0.999 个 Q23 单位 |
| 逐路重编码 | 每个全频声道的目标子带值另编码为单声道 Core 或内嵌 X96，由原生合成器解出后独立计算逆混。1,267,712 个声道样本逐样本一致 |
| XXCH 后环绕拆组 | 构造 3、5、8、9、12、13 将 Lsr、Rsr 分组并逐 AU 交换传输顺序，671,744 个样本与合组输出逐样本一致。FFmpeg 9.1 对这些拆组输入只交付六路，八路外部对照限合组输入 |

按附录 D.1.1、D.2.1 和 D.2.2，尺度索引 46 对应 144544。量化分配为 2 时，Core 的步长为 1，XBR 为 1/2。在子带 1 上用两倍码值的 XBR 脉冲交替叠加和抵消 Core 脉冲。构造 8 的 XBR 覆盖两路内嵌后环绕，构造 9 的 XBR 只修正 Core 的五路全频声道。X96 在各路子带 32 单独激励。ES 按等功率系数扣除后中置，XXCH 的两个交叉下混系数分别为 +1 和 −1。表中各项覆盖同一批信号，单声道对照与多声道路径共用合成滤波器。

[双低频测试](../../tests/dts_xxch_reference_extensions.py)将独立脉冲作为 LFE2，按单位增益折入 LFE1。内嵌与外置 XXCH 各四个 48 kHz AU。逐点核对 LFE2 的单声道重编码、LFE1 的逆混结果及其余五路信号。FFmpeg 9.1 选 `-flags +bitexact -channel_order coded` 保留两个低频位置，按表 6-22 的位序重排后共 28,672 个声道样本逐位一致。

外置 X96 的主声道拆组另测 5.1、6.1、7.1。将五路主声道拆成两组，由第五路引用子带 32。四个可选拆分位置与有效的 DCA 编号共形成十种组合。三种布局共 30 条流，兼容入口、显式 DCA 模式与 FFmpeg 9.1 定点输出的 860,160 个样本均与直接编码对照一致。其中 18 条也有可用的组内来源，显式 `local` 模式的 516,096 个样本与对应的直接编码对照一致。

7.1 的四个连续 AU 依次使用一至四个高带组，第一子帧启用跨 AU 预测。44.1 和 48 kHz 两种 Core 时钟分别覆盖内嵌与外置 XXCH、启用与省略低带 XBR。XXCH 合组时，262,144 个样本与 FFmpeg 9.1 定点输出一致。将后两帧的 XXCH 改为拆组、最后一帧交换传输顺序，原生输出与合组结果逐样本一致。[联合编码与预卷测试](../../tests/streams_cli.py)另以 64 带 XBR 核对后环绕交替引用、预测历史和逐 AU 起播。

```sh
python3 -B tests/dts_xxch_reference_extensions.py build-core/ooa_streams --ffmpeg ffmpeg
```

省略 `--ffmpeg` 时仅运行原生对照。上述测试覆盖自写码流，厂商编码器、独立母带及实际播放设备另行验证。

### 其他参考信号

[dcadec 测试集 8665d57](https://github.com/foo86/dcadec-samples/tree/8665d5718888f2b9192516f86014cc3642ed653a) 提供 19 份有独立参考 WAV 的信号。[测试脚本](../../tests/dts_corpus.py)从容器中提取 `STRMDATA`，按 `AUPR-HDR` 的原始延迟、原长裁切，按扬声器身份对齐。

原生 VQ 构建的验收用 `--native` 选择。18 份带 Core 的文件中，276,480 个全频样本与定点参考一致，低频与浮点参考最大差 1.5 个 Q23 单位。内嵌 XXCH 边界使用自写合成帧。另验 XCh 6.1、内嵌 X96 5.1 和外置 X96 配 XCh 6.1。三条有损轨的全频声道与定点参考一致，低频与独立 WAV 的 24 位 RMS 误差分别约为 990,187、736,404、736,404 LSB。

在 44.1 和 48 kHz 的同一组合成波形上，以 D.8 的 512 个系数和 Q4 反量化结果独立卷积，普通 Core 的 LFE 与卷积结果逐位一致，与 FFmpeg 浮点输出的峰差小于 1 个 Q23 单位。FFmpeg 定点路径与 HRA 的 64 倍参考使用另一组系数，同一波形相对 D.8 的峰差为 109,303 个 Q23 单位。该数值只适用于这组输入。

自写 XLL 跨包码流包含立体声与 5.1、独立波形与 Core 差值、六种收包时序。24 条流的 192 个 AU 共 393,216 个声道样本，与按播放时钟拼接的完整 XLL 和原生 Core 逐样本一致。与 FFmpeg 9.1 定点输出相比，差异集中在 7,168 个等待或切换期的 LFE 样本中，最大差 109,303 个 Q23 单位。原生兼容帧沿用 Core 低频插值，其他 386,048 个样本完全一致。另以 16 字节前帧尾部切入 D0、D1、D3、D4 的自写载荷，各选五个分包位置。每条流预卷一个 AU 后，共 307,200 个兼容床样本与完整帧及 FFmpeg 9.1 定点输出一致。该对照只验证兼容床，点对象另按自写波形和位置验收。

[X96](../../tests/dts_x96_tests.cpp) 和 [XXCH](../../tests/dts_xxch_sets_tests.cpp) 的 44.1 与 48 kHz 系列测试使用相同的非静音码字，覆盖时钟继承和重置。12 对自写码流通过 15 条解码路径对照 FFmpeg 9.1 定点输出，604,160 个 Q23 比对点相同。[LFF=1](../../tests/dts_core_lfe_tests.cpp) 单独对照浮点输出，26 份码流的 92,160 个低频样本最大绝对差为 2.53 个 Q23 单位。零分配子带按随机分布验证，归一化 RMS 实测 0.2900，外部输出 0.2884，均匀分布理论值约 0.2887。

[libdcaenc 对照](../../tests/dts_core_reference.py)预先计算 M、S，并分别以 AMODE 2、3 编码。32、44.1、48 kHz 各选两种合成滤波器，按 512 点延迟对齐原始信号，逐路信噪比均超过 40 dB。结束调用交付的尾音与显式补送一个静音窗口逐样本一致。按测试时序拼接两种模式的原始 AU，输出与固定 AMODE 2、切换 SUMF 的对照相同。[原始 AMODE 3 与自写 XBR](dts-independent.md#原生和差-core-与自写-xbr)另验八种 ExSS 资产时钟。[Subwoofa 原生编码](dts-independent.md#subwoofa-原生和差与有损扩展)覆盖由调用方指定 AMODE 3 且带非零 XBR、X96 或 XXCH 的组合。由编码器自主选择的 SUMF、SUMS 以及跨 XXCH 组的联合编码仍需独立原件。

[自写 XXCH 码流](../../tests/fixtures/dts_xxch.hpp)覆盖表 E-2 的六种组合。各取三个连续 AU，合组后环绕的 98,304 个 Q23 声道样本按扬声器身份重排后与 FFmpeg 9.1 定点输出逐样本一致。[分组测试](../../tests/dts_xxch_sets_tests.cpp)用等价合组信号与独立逆混公式验收两组的顺序、交换和级联。[联合编码测试](../../tests/dts_xxch_joint_tests.cpp)单独核对低带引用。[容器测试](../../tests/dts_hra_container.py)比较裸流、普通和分片 MP4、Matroska 的采样率、各声道 PCM、编辑与重复区间导出。

[一至四路主声道测试](../../tests/dts_xxch_sets_tests.cpp)在上述六种组合中分别启用和省略 LFE。以 `XxchPrimary::packet` 生成合组后环绕，每条重复三个 AU。AMODE 0、2、4 至 8 共 96 条，其中 AMODE 8 分别使用 Ls、Rs 和 Lss、Rss。按扬声器重排后，1,056,768 个 Q23 声道样本与 FFmpeg 9.1 的 `-flags +bitexact` 输出逐位一致。

另有 12 条 AMODE 3 输入。启用 XXCH 时，FFmpeg 9.1 对 AMODE 2 和 3 输出相同的前置声道。[分组测试](../../tests/dts_xxch_sets_tests.cpp)将和差信号的码值 2、4 改写为直接编码的 6、−2，两者反量化后严格满足 $L=M+S$、$R=M-S$。M 上的 XBR 修正同时加入 L、R，S 上的 X96 高带分别以正负号加入 L、R。

按上述扩展顺序构造直接编码参照，原 12 条共 110,592 个声道样本和另加的 4 条高带脉冲共 55,296 个声道样本均与参照逐位一致。另以 5 路主声道验证 36 组固定标志和 72 组跨帧切换，合计 1,658,880 个声道样本与直接编码参照一致。两组对照使用自写码流，扩展修正与和差处理的先后次序还需独立编码器验证。

六条 HRA 原始流（XBR、XBR 与 XCh、XXCH、XBR 与 XXCH、X96 与 XCh、X96 与 XXCH）共 181,248 个声道样本，按扬声器身份重排后与 FFmpeg 9.1 定点输出逐样本一致。三条原始 XXCH 样本的前置、环绕和差标志均为零。对照独立 WAV，全频声道 24 位 RMS 误差约为 10 至 48 LSB，低频约为 734,073 至 739,664 LSB。

[声道位置对照](../../tests/dts_corpus.py)保留三条原始 XXCH 的音频载荷，重写声道掩码、下混目标与目录。每条分别使用 Ls/Rs 和 Lss/Rss 两种主组，搭配后环绕、前中置左右、前高、侧高、后高、前宽或后中置加前中高。42 条变体共 1,376,256 个声道样本，按输出顺序重排后与 FFmpeg 9.1 定点结果逐样本一致。FFmpeg 会把部分位置映射到同一 WAVE 声道，DTS 的扬声器身份另按输入掩码核对。另三条同时使用 Ls/Rs 和 Lss/Rss 的变体，FFmpeg 9.1 只交付六路，原生八路的 98,304 个样本按相同矩阵与改写前逐样本一致。单路后中置用[自写脉冲](../../tests/dts_xxch_sets_tests.cpp)核对 LFE 与右侧环绕的反向系数。这些变体用于验证映射和逆下混，发行码流互通仍待验证。

九条 XLL 音轨共 227,328 个有效声道样本与独立 WAV 逐位一致。覆盖 48 kHz 的 5.1、6.1 和 7.1，96 kHz 的 5.1 和 7.1，以及两条 192 kHz 5.1。对照按每条轨道的起始延迟和原始长度裁切。

```sh
python3 -B tests/dts_corpus.py build-core/ooa_streams /path/to/dcadec-samples --native --ffmpeg ffmpeg
```

以下记录来自旧版 FFmpeg DCA 后端，复验命令使用对应的旧版 `ooa_streams`。

- 9 份 XLL 无损信号的 61 个声道与独立 WAV 逐位一致。
- 另外 10 份覆盖 Core、ES、96/24、HRA。与 FFmpeg 9.1 的标量声道输出逐样本一致。两者共享解码器来源。对独立 WAV，LFE 的主要差异可由 FIR 与 IIR 插值选择复现，XCh 侧环绕大误差集中在反折叠前超满幅的样本。OOA 保留后端的浮点余量。

```sh
python3 -B tests/dts_corpus.py build/ooa_streams /path/to/dcadec-samples --ffmpeg /path/to/ffmpeg
```

### Express 对照

[自写 ExSS 和 LBR 码流](../../tests/dts_express.py)覆盖八种时钟、独立初始化与继承、校验和、预卷、五个不同频率的主声道以及 LFE。48 kHz 的 5.1 信号与 FFmpeg 9.1 对照，各路信噪比为 42.82 至 57.23 dB。[立体声残差](../../tests/fixtures/dts_lbr_residual.py)在 32 个子带依次激励，两路为 44.19 和 44.35 dB。半带宽和四分之一带宽的 48 kHz 5.1 对照为 42.83 至 57.23 dB。FFmpeg 9.1 作为独立进程提供对照。

[合成器测试](../../tests/dts_lbr_synthesis_tests.cpp)用直接 MDCT 与 IMDCT 计算跨帧脉冲响应，覆盖 15 种编码与输出变换长度组合。[ECS 信号](../../tests/fixtures/dts_lbr_downmix.py)分别编码借用片段和逐声道独立片段，比较不同包络、预测和预卷下的 PCM。替换顺序依据 [V1.3.1 第 9.4.8.4、9.4.10 节](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.03.01_60/ts_102114v010301p.pdf#page=158)和 V1.6.1 第 9.6.3.6 节，先替换反量化样本再应用目标包络。[原生残差测试](../../tests/dts_lbr_residual_tests.cpp)对照不同量化等级、双倍目标增益和 16 点标志，逐点检查 32 点借用区间和后续子带。

对三组 48 kHz 联合立体声信号，分别用 ECS 和逐路直传编码同一组残差。两种写法经 OOA 输出的原始声道逐样本相同。FFmpeg 9.1 在 ECS 输入上输出内嵌立体声，原始声道另以等价的直传码流交给它解码。最后一个包络结点采用显式零增量码，提供足够的变长码预读位数。

| 量化档 | 原始声道样值数 | 逐声道信噪比 | 内嵌立体声信噪比 |
|---|---:|---:|---:|
| `0xc0` | 73,728 | 43.36–57.29 dB | 42.10–42.19 dB |
| `0xd8` | 61,440 | 43.40–43.78 dB | 42.92–43.03 dB |
| `0xe0` | 61,440 | 43.10–43.29 dB | 42.67–42.83 dB |

另以 `0xe0` 编码 5.1 的共享主路，两组声道对使用有跨帧过渡的平衡增益。ECS 与直传的 73,728 个原始声道样值逐值一致，直传信号的逐声道外部对照为 43.20–57.29 dB。32 带立体声交换第 6、18 带的传输位置后，输出与自然顺序逐值一致，和 FFmpeg 9.1 对照为 44.19、44.35 dB。

原始声道对照验证目标增益、立体声处理、滤波与通道路由。ECS 借用本身及 2/3、1/3 和 1/8 带宽仍需独立发行码流对照。

[四带脉冲](../../tests/dts_lbr_short_grid.py)用直接变换公式核对单声道、独立左右、共享和截短的次声道。空间网格另用七帧 64 kb/s 立体声测试跨帧增益、静音、反相和独立右声道。四带输出与直接变换参考的信噪比超过 139 dB。FFmpeg 9.1 的外部对照仅覆盖同频八带投影。四带分支和成组替换仍需其他编码器验证。[多节目测试](../../tests/dts_express_presentations.py)将立体声与 5.1 在相邻 AU 中交换存放顺序，按节目逐样本对照独立解码和预卷输出。另以八个节目验证掩码高位及同一参考时钟下的多种采样率。

[容器测试](../../tests/dts_express_container.py)核对静态字段继承、同包多 AU、Matroska 跨帧裁剪、MP4 多轨编辑与重复跳转。48 kHz 双耳路径逐样本比较顺序导出与跨编辑点的切片。

```sh
python3 -B tests/dts_express.py build-core/ooa_streams --native --ffmpeg ffmpeg
python3 -B tests/dts_lbr_short_grid.py build-core/ooa_streams --ffmpeg ffmpeg
python3 -B tests/dts_express_presentations.py build-core/ooa_streams
```

[量化档位对照](../../tests/dts_express_quantizers.py)使用 NumPy，覆盖八个采样率、全部 256 个量化配置和两种编码顺序。每组先测定当前解码器的单带脉冲响应，再由混合信号拟合各带增量，用于判断量化档位及目标子带。两种解码器的滤波器和增益差异由前述波形对照单独衡量。

```sh
python3 -B tests/dts_express_quantizers.py build-core/ooa_streams --ffmpeg ffmpeg
```

[AndroidX 的 LBR 样本](https://github.com/androidx/media/blob/289a0c6d93fd8639783d5d23a2070c39f3a53f86/libraries/test_data/src/test/assets/media/ts/sample_dts_hd.ts)接近静音，适合检查资产选择、扩展头、分层数据和重复读取。11 个 AU 共解出 45,056 帧 48 kHz 5.1 PCM。三个预卷位置的输出与完整顺序读取逐字节相同。样本由测试方本地提供，非静音参考见上面的合成信号。

```sh
ffmpeg -i sample_dts_hd.ts -map 0:a:0 -c copy -f data express.dts
python3 -B tests/dts_express.py build-core/ooa_streams --native --androidx express.dts
```
