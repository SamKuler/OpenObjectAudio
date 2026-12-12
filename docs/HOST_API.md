# 宿主接口与文件工具

库版本 0.2.0，开发函数表 ABI 1.5。接口处于预发布验证阶段，稳定兼容承诺按[路线图](ROADMAP.md)的发布门槛冻结。

## 构建和安装

`ooa_shared` 构建共享库 `libooa`，唯一公开入口为 `ooa_get_api`。C11 宿主使用 `ooa/ooa.h`，通过函数表管理读取器、解码会话、帧和 renderer。核心的静态 C++ 模块仍用于库内开发。

默认构建可创建、持有和检查合成场景帧。解码会话需要固定 FFmpeg 与 KISS FFT；完整 JOC 场景需要经校验的 ETSI 码表与 QMF 窗。renderer 需要固定 libear，ISF 另外需要标准矩阵。各项来源与构建步骤见 [README](../README.md) 的依赖链接。

文件 CLI 复用同一 C 函数表。其 FFmpeg 前缀通过 `tools/build_ffmpeg_backend.py --with-file-io` 构建，仅启用本地文件协议；Boost.Program_options 与 Boost.JSON 通过 `tools/build_cli_boost.py` 从固定 1.92.0 本地源码包构建。

```sh
cmake -S . -B /tmp/ooa-build -DCMAKE_BUILD_TYPE=Release \
  -DOOA_FFMPEG_PREFIX=/path/to/ffmpeg-file-prefix \
  -DOOA_KISSFFT_PREFIX=/path/to/kissfft-prefix \
  -DOOA_LIBEAR_PREFIX=/path/to/libear-prefix \
  -DOOA_ETSI_TABLES_DIR=/path/to/etsi-tables \
  -DOOA_ETSI_ISF_TABLES_DIR=/path/to/isf-tables \
  -DOOA_CLI_BOOST_PREFIX=/path/to/cli-boost-prefix
cmake --build /tmp/ooa-build --parallel
ctest --test-dir /tmp/ooa-build --output-on-failure
cmake --install /tmp/ooa-build --prefix /tmp/ooa-install
```

安装提供共享库、C 头文件、CMake 包及启用时的 `ooa` 命令。安装目录相对于前缀时，可整体迁移安装目录。宿主以 `find_package(OpenObjectAudio 0.2.0 EXACT CONFIG REQUIRED)` 查找，再链接 `OOA::ooa`。发布打包还需收集对应构建的依赖许可、notice 与源码材料。各版本的构建、安装迁移与平台结果见[验证记录](VALIDATION.md)。

安装后可通过[独立 SDK 消费测试](../tests/installed/README.md)验证导出的 CMake 包、C11 接口、ctypes 加载及已启用的解码/渲染行为。测试工程直接链接指定安装前缀，也适用于无后端的最小构建。[`tools/build_sdk.py`](SDK_BUILD.md) 把依赖构建、库构建、测试、安装和迁移后的消费测试串成一条可重跑的流程。安装目录另含 [Python 基础解码封装](PYTHON.md)，CMake 包以 `OpenObjectAudio_PYTHON_DIR` 给出其位置。

## ADM/BW64 的 C 接口

ABI 1.4 将 `adm_direct_polar_v1` 读取器接入 `libooa`。构建时提供 `OOA_ADM_PREFIX` 和 `OOA_BW64_PREFIX`，宿主通过 `query_capability` 查询 `OOA_CAP_ADM_READ`。默认核心返回 `supported=0`，读取器打开入口返回 `OOA_UNSUPPORTED`。渲染另外查询 `OOA_CAP_SCENE_RENDER`，该能力由配置的 libear 后端提供。两项能力各自可用，具体输入和目标布局按[格式 profile](formats/adm-bw64.md)准入。

用 `ooa_get_api(OOA_ABI_MAJOR, 4, sizeof(api), &api)` 获取包含 ADM 入口的函数表，检查返回状态、`written_size` 和对应函数指针。以下视图均由宿主清零并设置结构体容量。

1. **打开输入**。清零 `ooa_adm_input` 并设置 `struct_size`，填写固定的 `byte_count`、`context` 和带 `OOA_CALL` 的 `read_at` 回调。长度至多为 `INT64_MAX`。回调同步读取库请求的非空、界内字节范围，填满 `dst` 后返回 `OOA_OK`。短读或读取错误应返回错误，库以 `OOA_IO_ERROR` 报告失败范围的起始偏移。回调目标缓冲区的借用限于当次回调。输入描述符和配置只在 `adm_reader_open` 期间借用。打开成功后，宿主保持数据源、上下文及回调有效，直至 `adm_reader_destroy` 返回。打开失败即结束借用。
2. **选择节目**。向 `adm_reader_open` 传入 NULL 配置可采用默认节目选择、epoch 0 和默认资源预算。使用 `ooa_adm_config` 时，`programme_id` 为可选的 NUL 结尾字符串，借用期为打开调用；`epoch` 标识首段时间轴。可用 `ooa_adm_limits` 逐项覆盖预算，NULL、零值与超出结构体长度的字段都采用原默认值。ABI 1.5 的 `complementary_objects`／`complementary_object_count` 为每个互补对象组至多选择一个 audioObject ID，代替组的默认成员，借用期为打开调用。发送非空选择前，宿主须确认函数表的 `written_size` 覆盖 `adm_complementary_group` 且该入口非空。旧 SDK 会忽略配置尾部的选择并使用默认成员。支持选择的 SDK 在 ID 不在组内、同一组选择两次或所选对象不在呈现之内时返回 `OOA_INVALID_ARGUMENT`。C 接口在成功打开呈现后提供节目清单。CLI 与实验性 C++ SDK 提供独立的文件目录读取，即使默认呈现超出读取 profile 也可以列出节目。
3. **获取元数据**。`adm_reader_metadata` 每次交付一个独立持有的句柄，使用 `adm_metadata_release` 释放。`adm_metadata_info` 提供源 PCM 格式（ABI 1.5 起含 `sample_format` 与有效位，`bits_per_sample` 为容器字宽）、所选节目是否含 diffuse（ABI 1.5 的 `diffuse`，为真时以去相关创建渲染器）、源长度、实际可读长度、可选的节目声明长度、profile、所选节目和原始 AXML 字节。`adm_programme` 按索引返回 programme 的 ID、名称和原始时间字符串。`adm_binding` 交付元素与信号 ID，以及 content、channel、TrackUID、物理轨号与 CHNA 行；使用 `adm_binding_path` 查询对象路径及 pack 路径；ABI 1.5 起对象路径的 `alternative_value_set` 给出该对象在这条路径上生效的 alternativeValueSet，没有时为 NULL。元数据视图的 `complementary_group_count` 与 `adm_complementary_group` 列出呈现到达的互补对象组：成员（默认在前）与实际呈现的成员，指针在元数据句柄释放前有效。物理轨号从 1 开始，查询索引、CHNA 行、pack 实例和槽及路径出现序号从 0 开始。可选字段以标志或 NULL 表示，缺少 AXML 时为 NULL 和零长度。
4. **读取帧**。`adm_reader_read(reader, max_frames, &frame, diagnostic)` 要求正帧数。返回 `OOA_OK` 时交付一个 `ooa_frame` 引用，可在场景或资源边界处少于请求帧数。读到实际可读长度后返回 `OOA_END`，帧指针为 NULL。失败时帧指针为 NULL，逻辑位置和 epoch 保持原值。`adm_reader_position` 给出下一未交付样本的位置。`frame_info` 报告 `OOA_SCENE_PROFILE`。`frame_signal` 提供渲染前 PCM，`frame_element` 提供与绑定视图一致的元素和信号身份。
5. **读取原生场景视图**。`frame_update` 的 `OOA_ADM_POLAR` 与 ABI 1.5 的 `OOA_ADM_CARTESIAN` 更新以整数采样时刻减去相应的 `begin_fraction` 或 `end_fraction` 表达每个绝对端点，分数为 `numerator / denominator`，分母至少为 1。其他更新类型的这两个字段为零。ADM 扬声器的 `kind` 为 `OOA_ADM_DIRECT_SPEAKER`，关联一个信号，输出路由由其原生元数据决定。`adm_direct_speaker` 按帧内元素索引提供位置、线性幅度增益、可选位置范围、频率字段、common pack ID 和原序扬声器标签。ADM 更新另以 `first_extent`／`last_extent` 给出端点尺寸，视图止于这两个字段之前而尺寸非零时返回 `OOA_ABI_MISMATCH`；`first_params`／`last_params` 同理给出处理参数，在帧释放前有效，没有时为 NULL。Cartesian 更新的端点 `position` 为 ADM 的 X/Y/Z；Cartesian 扬声器的 `cartesian` 为 1，`cartesian_position` 给出 X/Y/Z，polar 字段不使用，视图结构止于这些字段之前时返回 `OOA_ABI_MISMATCH`。带 BS.2076-3 增益渐变的扬声器 `gain_ramp` 为 1，`ramp_begin_sample`／`ramp_end_sample`（减去各自分数）与 `ramp_first_gain` 给出渐变，视图止于这些字段之前时同样返回 `OOA_ABI_MISMATCH`；`frame_create` 的描述可以给出同样的字段。坐标与渲染语义见 [ADM/BW64 合同](formats/adm-bw64.md#cartesian-坐标)。
6. **渲染与跳转**。按元数据采样率和当前 epoch 以 `OOA_SCENE_PROFILE` 调用 `renderer_create`，用 `renderer_speaker` 查询目标顺序，再用 `renderer_process` 写入宿主提供的浮点 PCM 平面。跳转调用 `adm_reader_seek(reader, sample, new_epoch, diagnostic)`，成功后以目标 epoch 重置或重建 renderer。跳转可到达精确 EOF，超出可读长度时保持位置与 epoch。遇到 I/O 错误时，下一次成功 seek 可恢复读取。跨越目标样本的 polar 运动保留原始端点。

同一读取器的操作和回调在宿主工作线程串行执行。已交付帧与元数据句柄在读取器销毁后保持有效。使用 `frame_retain` 和 `frame_release` 管理帧引用。帧内借用指针（含扬声器标签）有效至最后一个帧引用释放，元数据内字符串与 AXML 有效至对应元数据句柄释放。卸载共享库前释放其创建的所有句柄。[独立 C11 宿主示例](../examples/c_adm_player.c)

打开、读取和跳转可接收由宿主初始化并设置 `struct_size` 的 `ooa_adm_diagnostic`，也可传 NULL。诊断报告状态、容器/XML/绑定/时间线/读取阶段和已知位置。字节偏移相对于出错的容器或 AXML，XML 行号从 1 开始，列与 CHNA 行从 0 开始。`message` 提供最多 255 字节的消息前缀，以 NUL 结尾。`message_bytes` 报告完整 UTF-8 消息的字节数（不含 NUL）。`OOA_OK` 与 `OOA_END` 清空位置和消息。诊断结构至少容纳输出头，过小时返回 `OOA_ABI_MISMATCH` 并保持读取状态。节目缺席、绑定歧义、损坏数据与资源超限分别报告 `OOA_NOT_FOUND`、`OOA_BINDING_UNRESOLVED`、`OOA_CORRUPT` 和 `OOA_LIMIT_EXCEEDED`。

## IAMF/OAR 的 C 接口

启用 `OOA_IAMF_PREFIX` 和配套的 `OOA_OAR_PREFIX` 后，安装包的 `OOA::ooa` 可在宿主工作线程读取原始 IAMF 描述符与时间单元，并调用 OAR。通过 `query_capability` 分别查询 `OOA_CAP_IAMF_DECODE` 与 `OOA_CAP_OAR_RENDER`。默认核心两项均回报 `supported=0`，创建入口回报 `OOA_UNSUPPORTED`。ABI 1.5 另提供描述符目录和 MP4 中 IAMF 轨的样本表，见[下文](#描述符目录与-mp4-中的-iamf-轨abi-15)。

1. 对以描述符开头的连续字节调用 `iamf_presentations`。数据 OBU 紧跟描述符时可列出 ID，只有完整描述符前缀时设置 `at_end`。零容量查询返回 `OOA_BUFFER_TOO_SMALL` 和所需数量；再次调用按文件顺序写入 ID。这是码流提供的 presentation 清单，能否解码取决于所选 presentation 的编码、布局及后端。
2. 填写 `ooa_iamf_config` 并调用 `iamf_reader_create`。缺省选第一个 presentation；显式 ID 设置 `presentation_id_known=1`，允许 ID 为零。所选 ID 缺席时读取器回报 `OOA_NOT_FOUND`。`epoch` 标记时间轴；`start_sample` 是第一个输入时间单元的有符号样本位置。ABI 1.5 追加 `playback_sound_system_known` 与 `playback_sound_system`：回放布局的 IAMF sound_system，为可伸缩声道元素选层（不设时取最高层，见[格式说明](formats/iamf-oar.md#可伸缩声道元素)）。
3. 调用 `iamf_reader_push(reader, bytes, size, &consumed)`，按实际接受量移动输入指针。产生一帧并留有输入时回报 `OOA_NEED_OUTPUT`，先 `iamf_reader_receive` 再投剩余字节。已有待取帧时接受量为零。全部接受时，`OOA_OK` 表示有帧，`OOA_NEED_INPUT` 表示等待后续字节。输入投完后 `iamf_reader_finish`，继续接收至 `OOA_END`。读取错误后 `iamf_reader_diagnostic` 提供阶段、字节位置、原生元素 ID（`element_known` 时的 `element_index`）与 libiamf 返回码。
4. `frame_info` 报告 `OOA_IAMF_PROFILE`、原生 presentation ID、时间单元序号（`access_unit`）、起始字节偏移、epoch 和样本区间。偏移从本轮输入的描述符开头计数，指向该时间单元的首个 OBU；省略 temporal delimiter 的序列按所有音频子流的物理单元边界定位。`frame_signal` 提供元素顺序内的原始 PCM，每个信号 ID 由标记位、原生元素 ID 与平面序号组成。`iamf_frame` 给出原生元素与 sub-mix 的个数，以及通用场景绑定结果。`iamf_element.first_signal` 是该元素第一平面在 `frame_signal` 中的索引。通用绑定成功后可通过 `frame_element`、`frame_update` 查看转换结果：对象的每个位置子块是一个 `OOA_IAMF_MOTION` 更新（`iamf_position` 指向其曲线，`first`／`last` 为起止值），对象与声道床的元素视图以 `iamf_gains` 给出元素 mix gain、element gain offset 与输出 mix gain 的增益轨，布局代码 0–8 的声道元素是具名床，视图止于这些字段之前时返回 `OOA_ABI_MISMATCH`。绑定帧的 profile 仍是 IAMF，场景渲染器通过 `frame_create` 重建的帧渲染；`frame_info.element_count` 只计通用元素。原生元素与参数在绑定失败的帧上同样可读。
5. `iamf_parameter` 和 `iamf_subblock` 的 scope 选 `OOA_IAMF_ELEMENT_GAIN` 或 `OOA_IAMF_POSITION` 时按帧内元素索引取值；选 `OOA_IAMF_OUTPUT_GAIN` 时按 sub-mix 索引取值。参数保留 ID、时钟速率、默认值标志及覆盖本帧的所有子块。样本区间为半开区间，`begin_tick` 和 `duration_ticks` 属于参数时钟。`values[对象][分量]` 提供起点、终点、控制点及其相对时间，`control_samples[对象][分量]`（ABI 1.5）给出贝塞尔子块各值控制点所在的 epoch 样本（IAMF 7.5.3 节，与子块边界同样换算），其他子块为 `begin_sample`；增益用 dB，极坐标用左正方位角、上正仰角（度）及归一化距离。笛卡尔位置沿用 IAMF 单位立方体坐标。可读取的动画类型与 OAR 实际支持的类型见[格式范围](formats/iamf-oar.md)。
6. 调用 `oar_create`，传入持有的 IAMF 帧、扬声器布局或 `OOA_BINAURAL` 和所需位置更新粒度。诊断输出可为 NULL；创建失败时消息使用静态字符串。用 `oar_info` 读取实际通道数、时延、滤波尾长和位置更新粒度。按索引调用 `oar_channel` 得到 PCM 顺序、声道名称及扬声器身份；双耳名称为 `left_ear`、`right_ear`，`speaker_known=0`。
7. 逐帧调用 `renderer_process`。首帧可从该代的任意已解码帧开始，后续样本须连续。`frame_signal` 保留完整原始块。OAR 在滤波前将 codec 有效区外的输入置零，返回完整输出块与原 `codec_valid`。两个端点均未知时取整块；存在 codec trim 时两个端点均已知。`OOA_BUFFER_TOO_SMALL` 返回所需帧数，可使用同一输入重试。
8. `renderer_drain_audio` 首次交付完整的待排滤波输出，起点为最后原始块的结束样本；之后返回 `OOA_END`。无尾部或尚未交付输入时直接结束。若末帧从样本 S 开始、有效结束偏移为 E，则相应响应的结束位置为 S + E + tail_samples；其中一部分可能落在最后的 process 块中。宿主按该时间窗截取最后一块和 drain 输出。旧 `renderer_drain` 遇到实际待排尾部时回报 `OOA_NEED_OUTPUT`，此时仍可用 `renderer_drain_audio` 取出全部样本。
9. `renderer_reset(renderer, epoch)` 以相同 epoch 清空滤波历史，供同一代帧重放。`iamf_reader_reset(reader, &config)` 开始新一代，可换 presentation、epoch 和媒体起点。准确 seek 由宿主选择编解码器预滚动位置，重新输入描述符与该位置起的时间单元，并用新一代的首帧创建 OAR。销毁读取器或 renderer 后，持有的帧与其借用视图继续有效，直至 `frame_release`。

### 描述符目录与 MP4 中的 IAMF 轨（ABI 1.5）

ABI 1.5 让 C 宿主在解码前检查 IAMF 码流，并自行读取 MP4 中的 IAMF 轨。用 `ooa_get_api(OOA_ABI_MAJOR, 5, …)` 取得函数表。

- **目录**：`iamf_catalogue_create` 接收以描述符开头的字节（`ooa_probe_input`，与 `iamf_presentations` 相同），字节停在描述符内部且未设 `at_end` 时返回 `OOA_NEED_INPUT`。成功时交付独立持有的目录句柄，由 `iamf_catalogue_release` 释放；视图中的字符串与数组属于目录，与输入字节无关。`iamf_catalogue_info` 给出 IA 序列头的两个 profile、编码配置/音频元素/mix presentation 的个数与描述符字节数（首个数据 OBU 的位置）。`iamf_codec` 给出编码配置 ID、四字符 `codec_id`、每帧样本数、`audio_roll_distance`、本库能否解码（`decoded`）及 LPCM 的采样率与位深；`iamf_audio_element` 给出元素 ID、类型、所用编码配置、子流 ID、声道数、可伸缩层数与最高层的 `loudspeaker_layout`。`iamf_presentation` 给出 ID、按语言的标签（`ooa_iamf_label` 数组）与 sub-mix 个数，并给出为该 presentation 创建的读取器对这些描述符的结论：`support` 为 `OOA_OK` 时可解码渲染，否则是读取器报告的状态、阶段（`OOA_STAGE_IAMF_*`）、元素与消息，例如编码、采样率、层数或 libiamf 的 IA profile 规则。`iamf_sub_mix`、`iamf_mix_element`（元素 ID、各标签语言的注释、耳机渲染模式、双耳滤波 profile、mix gain 参数 ID 与缺省值）与 `iamf_mix_layout`（布局类型与 `sound_system`）按 presentation、sub-mix 与序号逐层读取。描述符有误时创建返回 `OOA_CORRUPT` 等状态，可选的诊断给出 `OOA_STAGE_IAMF_OBU`、字节偏移与消息。
- **MP4**：`iamf_mp4_open` 通过与 ADM 输入相同的 `read_at` 回调读取盒结构与样本表，不读样本数据；`max_box_bytes`、`max_samples`、`max_depth` 为零时取缺省上限。打开后句柄保存所需的全部内容，不再调用回调。含 IAMF 轨的文件在完成目录解析后返回 `OOA_OK` 和句柄，可读 IAMF 轨数可以为零。无 IAMF 轨时返回 `OOA_NOT_FOUND`。文件格式、盒结构或读取失败时按原因返回 `OOA_UNSUPPORTED`、`OOA_CORRUPT` 或 `OOA_IO_ERROR`。打开失败时句柄为空，诊断给出文件偏移与原因。`iamf_mp4_info` 给出 movie 时间刻度、全部轨数和可读 IAMF 轨数（`iamf_track_count`）；`iamf_mp4_track` 按 `moov` 中的序号描述每条轨（track ID、handler、样本项类型），IAMF 轨不可读时给出状态、文件偏移与原因；可读的 IAMF 轨另给出时间刻度、是否分片、样本数、edit 数、`roll` 样本组的距离、成员数与是否推定，以及 `iacb` 中的描述符字节和它们在文件中的偏移。`iamf_mp4_sample` 给出样本的文件偏移、大小、时长（不含末尾裁剪的样本）、解码时间、所属样本项（`entry`，从 0 起）及该样本项的描述符与其文件偏移，`iamf_mp4_edit` 照写给出 edit。轨视图的 `sample_entry_count` 为样本项数，其描述符为第一个样本项的。
- **读取与 seek**：宿主把样本所属样本项的描述符送入 `iamf_reader_push`，再依次送入从文件读出的样本字节，二者连起来就是 IA 序列（MP4 样本不含时间分隔符）。样本的 `entry` 改变处开始一个新的 IA 序列：宿主为它新建读取器，送入新样本项的描述符，`start_sample` 取该样本的解码时间。`iamf_mp4_locate(track, decode_time)` 给出含该时刻的样本、按 `roll` 距离提前（但不越过同一样本项连续样本段的第一个样本）的预滚动起点样本及其解码时间；从预滚动起点读取时，把 `ooa_iamf_config.start_sample` 设为该解码时间（时间刻度等于采样率时直接相同），丢弃目标样本之前的帧。时刻在最后一个样本结束处或之后返回 `OOA_NOT_FOUND`。

创建与打开先清零输出句柄。失败时诊断中的消息在同一线程下一次创建目录或打开 MP4 之前有效。目录与 MP4 句柄可在任意时刻释放，读取器与已交付帧不受影响。[验证](../tests/iamf_host_c_api_tests.c)

## 状态推进

`ooa_decoder_config.presentation_source_id` 接受原生独立节目 ID `0…7`，默认选择 `0`。每个 session 解码一个节目及其按顺序排列的至多八个 dependent（ID 0…7），交付最多 16 个具名基础 PCM 声道。pending 配置和帧中的 `presentation_source_id` 保留原生 ID，`presentation_id` 为 `presentation_source_id + 1`。reset 保留选择；切换节目通过新 session 和 epoch 完成。

超出 `0…7` 的选择在创建时返回 `OOA_UNSUPPORTED`。完整 AU 确认所选节目缺席时，诊断位于 `OOA_STAGE_BASE`，后端原因是 `presentation_not_found`。多个 dependent 分别补充独立位置或替换 independent 的对应位置；两个 dependent 争用同一位置、多 dependent 中出现双单声道、最终位置超过 16 个以及 converted-from-AC-3 类型按实际拓扑报告不支持。整个 AU 先验证帧边界与分组结构；音频语法、CRC、JOC 和 OAMD 仅处理所选节目，未选节目的合法额外 dependent 保留为跳过内容。分组规则见[载体文档](formats/eac3-joc.md)，解码与渲染范围见[支持矩阵](SUPPORT.md)。

1. 以 `ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api)` 获取表。检查返回状态、字段完整写入长度和所需函数指针。
2. 清零配置并填写 `struct_size`，选择 `OOA_INSPECT`、`OOA_BASE_AUDIO` 或 `OOA_COMPLETE_SCENE`，设置初始 epoch。意图区分结构检查、基础声道 PCM 和完整原生场景。
3. `decoder_push` 接受 AU 或任意字节分块，返回实际接受数。`OOA_NEED_OUTPUT` 时先调用 receive，再重投尚未接受的字节。
4. `decoder_receive` 返回帧、`OOA_NEED_INPUT`、`OOA_CONFIG_CHANGED` 或错误。配置变化时读取 `decoder_pending_config`，按其采样率和语义准备消费路径，再确认相同 config ID。
5. 首次确认使用创建时的 epoch；后续配置边界使用新 epoch。旧配置的滤波尾部先交付，再出现新配置。宿主持有的旧帧继续有效，其播放资格由宿主 epoch 判断。
6. 输入结束后调用 `decoder_finish`，继续 receive 并处理期间的配置确认，直至 `OOA_END`。错误通过 diagnostic 定位阶段、AU、字节/位或样本；数据路径失败后用新 epoch reset 或销毁。

`finish` 可在等待配置确认时发生，EOF 状态保留。错误 ID、重复当前 epoch、非法时间基等调用错误保持既有待处理状态。reset 清空解码、滤波、元数据历史并把源样本时钟置零。精确随机访问由宿主预滚动，所需长度见[访问单元、seek 与目标切换](#访问单元seek-与目标切换)；接口提供从已知起点重放所需的样本与 PTS 映射。

## 帧、时间和输出

帧拥有 PCM 与元数据。receive 返回一个引用，`frame_retain` / `frame_release` 管理生命周期。getter 中的指针在该帧至少保留一个引用期间有效，decoder reset 或销毁保持已交付帧的内容。单个 decoder 或 renderer 的可变操作在工作线程串行执行。当前 `OOA_CAP_REALTIME` 为 false，设备回调消费宿主提前准备的 PCM。

源样本索引、媒体 PTS/DTS 和字节位置分开表示。PTS 使用整数 tick 与有理时间基，滤波输出的媒体起点按精确采样偏移换算。`source_pts` 与 `dts` 保留所属 AU 内最近一次显式提供的原始时标。字节流模式可在同一 AU 内的各主时间组更新时标。每组时标锚定独立 ID 0 的起点，组内所选节目的字节位置保留为来源位置；选择非零节目时沿用该时间组的 PTS/DTS。后续组的媒体 PTS 按样本数外推。`codec_valid` 分别标识两端是否已知，`filter_tail`、delay 和 tail 长度保留算法贡献。宿主应先渲染所有维持历史所需的帧，再将 codec、容器及 seek 范围求交。

宿主用 `frame_create` 创建的帧可表达读取器交付的同类元素：`OOA_DIRECT_SPEAKERS` 床、物理或 ADM polar 运动的点对象，以及 ABI 1.5 起的 `OOA_ADM_DIRECT_SPEAKER` 元素、`OOA_ADM_CARTESIAN` 运动、分数端点和 IAMF 位置与增益。`OOA_IAMF_MOTION` 运动的 `iamf_position` 指向 `ooa_iamf_position`：`coordinates` 为 `OOA_IAMF_POLAR` 或 `OOA_IAMF_CARTESIAN`，三个 `ooa_iamf_curve` 各给出形状（`OOA_IAMF_STEP`、`OOA_IAMF_LINEAR`、`OOA_IAMF_BEZIER`）、起值、终值，贝塞尔另有控制值与控制点样本，时段为运动的 `begin_sample`／`end_sample`；这一类运动不读 `first`／`last`，也不接受分数、尺寸、处理参数与 diffuse。极坐标三值形状相同且不能是贝塞尔，笛卡尔三值同为 STEP 或都不是，取值须在 IAMF 的范围内，控制点样本须在时段内。对象与 `OOA_DIRECT_SPEAKERS` 床的 `ooa_element_desc.iamf_gains` 是 `ooa_iamf_gain_track` 数组，每条轨的 `subblocks` 是首尾相接的 `ooa_iamf_gain_subblock`（起止样本与 dB 曲线），覆盖整帧；各轨的 dB 值相加后作用于元素的每个信号。ADM DirectSpeakers 元素带增益轨返回 `OOA_INVALID_ARGUMENT`。语义见[渲染](rendering.md#iamf-位置与增益)。ABI 1.5 的 `OOA_HOA` 元素是高阶 Ambisonics 分量：`ooa_element_desc` 末尾的 `hoa_components` 为每个信号给出一个 `ooa_hoa_component`（阶 `order` 与度 `degree`，|度| 不大于阶，阶至多 31，同一阶与度不重复），顺序与 `signal_ids` 相同，`hoa_normalization` 为 `OOA_HOA_N3D`、`OOA_HOA_SN3D` 或 `OOA_HOA_FUMA`（只到 3 阶），不带扬声器与运动，可带与对象相同的 IAMF 增益轨；`frame_element` 的视图在同名字段中给出这些值，视图结构在其之前结束时返回 `OOA_ABI_MISMATCH`，描述结构在其之前结束时不能给出 HOA 元素，其他种类的元素带 HOA 字段返回 `OOA_INVALID_ARGUMENT`。IAMF 读取器把场景元素交付为这种元素，见 [IAMF 适配器](formats/iamf-oar.md#适配器)。`ooa_motion` 末尾的 `begin_fraction`／`end_fraction` 与 `ooa_update_view` 同义，ADM polar 与 Cartesian 端点等于整数样本减去该分数；其后的 `first_extent`／`last_extent` 给出端点的 ADM 尺寸（width、height、depth，含义见 [ADM/BW64 合同](formats/adm-bw64.md#对象尺寸)），较短的结构与全零表示点源，物理运动不接受尺寸；其后的 `first_params`／`last_params` 指向 ADM polar 端点的处理参数 `ooa_adm_object_params`（channelLock 与 maxDistance、divergence 与 azimuth_range、zoneExclusion 的 `ooa_adm_zone` 数组，`screen_ref` 与参考屏幕 `ooa_adm_screen`，NULL 表示默认屏幕，以及 `screen_edge_horizontal`／`screen_edge_vertical` 给出的 screenEdgeLock），NULL 或较短的结构表示没有，创建时只借用，Cartesian 运动带参数返回 `OOA_UNSUPPORTED`（分子小于分母，零表示整数端点），物理运动不接受分数；最后的 `first_diffuse`／`last_diffuse` 给出 ADM 端点的 diffuse（0…1），物理运动不接受。ADM DirectSpeakers 元素只关联一个信号，`ooa_element_desc.adm_direct_speaker` 指向 `ooa_adm_direct_speaker_desc`：polar 位置、线性幅度增益、可选的位置范围与频率、common pack ID 与原序扬声器标签，或以 `cartesian`／`cartesian_position` 给出不带范围的 Cartesian 位置，以及 polar 位置的 screenEdgeLock，字符串在创建时复制；查询与读取器的帧相同，通过 `frame_element` 与 `adm_direct_speaker`，后者不再依赖 ADM 读取模块。按 ABI 1.5 之前的头文件编译的宿主传入较短的 `ooa_motion`（整数端点）与 `ooa_element_desc`，照常创建；较短的元素描述不能给出 ADM DirectSpeakers，返回 `OOA_ABI_MISMATCH`。由 ADM 读取器各帧的视图重建的帧、由 IAMF 位置与增益的视图重建的帧经场景渲染器输出与原帧逐样本相同。[验证](../tests/scene_c_api_tests.c)

`renderer_process` 每次消费一个完整不可变帧，把平面 float32 写入调用方的声道指针与 stride。容量不足时返回所需帧数并保持 renderer 状态。输出顺序通过 `renderer_speaker` 查询，与创建配置一致。输出布局按扬声器身份和几何匹配；8 路与 10 路分别可能代表不同空间布局。

C ABI 的 `OOA_9_1_6`（值 9）提供 16 路目标，顺序为 L、R、C、LFE、侧左、侧右、后左、后右、前宽左、前宽右、顶前左、顶前右、顶侧左、顶侧右、顶后左、顶后右，几何与各类元素的规则见 [9.1.6 目标](rendering-oamd.md#916-目标)；ISF 槽位返回 `OOA_UNSUPPORTED`（`missing_isf_matrix`）。已有布局的值不变。

C ABI 的 `OOA_7_1_4`（值 8）提供 12 路目标，适用于三个原生 profile。PCM 顺序为 L、R、C、LFE、侧左、侧右、后左、后右、顶前左、顶前右、顶后左、顶后右。调用方为 `ooa_audio_buffer` 提供 12 路存储；`OOA_LAYOUT_CUSTOM` 可表达同一几何的其他顺序。C++ 对应 `OamdLayout::surround_7_1_4`。此布局追加值沿用 ABI 1.1 的结构和函数表；实际可用性通过创建实例检查，几何及控制合同见[7.1.4 目标](rendering-oamd.md#714-目标)。

JOC 尾部由 decoder_receive 交付并经过 renderer；当前直接声 renderer 的 drain 结束处理并返回 END。布局变更创建新 renderer，增益历史由宿主送入保留的帧重建，见[访问单元、seek 与目标切换](#访问单元seek-与目标切换)。基础音频回退必须通过显式意图选择。

## 访问单元、seek 与目标切换

ABI 1.2 新增 `access_unit_probe`，供播放宿主列出节目、定位访问单元。`ooa_probe_input.bytes` 必须从独立子流 0 的同步帧开始；函数按字节流解码器的分组方式读到下一个独立子流 0 的同步帧之前，或在 `at_end` 为真时读到末尾，再按 ETSI TS 102 366 附录 F.2 检查这一访问单元。`ooa_access_unit_info` 返回其字节数、采样率、每节目样本数、同步帧数、时间组数，以及各独立节目的类型（`OOA_PROGRAMME_*`）与 dependent 数；节目 i 即 `ooa_decoder_config.presentation_source_id` 的 i。`at_end` 为假时，单元要等下一单元首个同步帧的帧头到达才算完整，此前返回 `OOA_NEED_INPUT`。截断、损坏和不支持的同步帧分别返回 `OOA_TRUNCATED`、`OOA_CORRUPT`、`OOA_UNSUPPORTED`，`error_byte_offset` 给出其位置。函数不解码、不保留状态。宿主用第一个单元列出节目，逐单元调用得到各单元的起始字节；解码器的字节流输入必须从同步帧开始，不会自行重新同步。

seek 到第 k 个访问单元时，宿主以新 epoch 调用 `decoder_reset` 与 `renderer_reset`，从第 k − p 个单元的起始字节送入 p 个单元的预滚动，此时源样本时钟的零点即该单元起点，单元 k 起点之前的输出丢弃。重启后的输出与连续播放的差异来自三部分历史：

- **解码器**：E-AC-3 的 IMDCT 重叠、QMF 分析与合成的滤波历史，以及 JOC 矩阵的帧间插值。reset 时重建 FFmpeg 解码上下文，抖动噪声按帧确定（`cons_noisegen`）。实测解码信号在重启后至多 1471 个样本内与连续解码相同，不到一个访问单元。
- **渲染器**：OAMD 增益斜坡。重新开始的渲染器从静音开始（`cold_start_first_target` 为零时；为一时直接取第一个更新的目标），增益与连续渲染的不同。一个更新在上一斜坡（D + 1 个样本）已经走过 k 个样本时开始，差异保留 1 − k/(D + 1)；上一斜坡已到达目标，或 D 为零时，差异消失。宿主从所渲染帧的 `frame_update` 读出 `activation` 为 `OOA_INITIAL`（渲染器的第一帧）与 `OOA_UPDATE` 的 `begin_sample`、`end_sample`，即可算出保留的比例。
- **OAMD 元数据**：更新可以沿用前一更新的属性（增益、优先级、zone、size、screen、snap、位置与 divergence 等，原生视图中的来源为 `OOA_PREVIOUS_UPDATE`）。reset 与配置边界都清空元数据历史，此后沿用的属性没有前驱：帧来源带 `OOA_ISSUE_MISSING_PREDECESSOR`，属性来源为 `OOA_MISSING_PREDECESSOR`，渲染器用到这样的属性时以 `OOA_UNSUPPORTED` 拒绝该帧，诊断的 `property_origin` 指出缺少前驱。这一状态不随滤波收敛或斜坡完成而恢复，斜坡为零的更新、访问单元边界都不能使其恢复；只有重新编码这些属性的更新才是恢复点，此后沿用的属性取新值。

因此从第 k − p 个单元重启时，输出要与连续播放逐样本相同，三项须同时成立：解码信号已经追上（下面两份素材都不到一个单元）；渲染器的斜坡差异已经消失；目标之后用到的每个沿用属性在重启后都已重新编码，即预滚动起点与目标之间有元数据恢复点。访问单元边界本身不保证第三项。宿主可在预滚动期间检查帧来源的问题：目标帧之前仍有 `OOA_ISSUE_MISSING_PREDECESSOR` 时，需要更早的起点。

所需预滚动因此由素材决定，下面的长度只适用于所测的两份素材：它们的每个访问单元都重新编码所用的属性，播放宿主在每个 seek 目标与预滚动长度下都没有遇到缺少前驱的帧，长度只由解码器与斜坡决定。没有斜坡的自写流预滚动 1 个单元即与连续播放逐样本相同。Dolby Encoding Engine 编码的 9.1.6 素材每个单元一个 1536 样本的斜坡，下一个更新恰在上一斜坡到达目标的样本开始，每个更新只把差异乘以 1/1537：预滚动 1、2 个单元后最大差异约为 3e-4 与 2e-7，3 个单元后逐样本相同。更新跨单元沿用属性的素材，恢复点可能更远，须按上面三项判断。

切换目标布局时，宿主在帧边界销毁原渲染器，为新布局新建渲染器。宿主可以保留最近几帧（`frame_retain`），先依次送入新渲染器并丢弃其输出，再送入切换帧。差异规则同上：在上述 9.1.6 素材上，不送入旧帧时最大差异约为 0.26，送入 1、2 帧后约为 1.7e-4、1.2e-7，送入 3 帧后逐样本相同。

配置边界（例如 JOC 序列重启）同样清空滤波与元数据历史。旧配置的滤波尾部先以旧 epoch 交付，宿主照常渲染；随后以新 epoch 确认新配置（重复当前 epoch 返回 `OOA_INVALID_ARGUMENT`，配置保持待确认），新配置的帧带新 epoch，渲染器须以新 epoch `renderer_reset` 或新建，否则按 epoch 不符拒绝。保留帧属于旧配置，不能送入新渲染器，边界之后切换目标时只能送入新配置的帧。宿主只导出每帧的 codec 有效区间：旧配置尾部的有效部分止于边界，新配置的有效样本从边界开始，二者不重叠。测量与最小宿主见[验证记录](VALIDATION.md#播放宿主)。

ABI 1.3 在原函数表末尾追加 IAMF/OAR 入口，ABI 1.4 继续追加 ADM 入口，并在 `ooa_update_view` 末尾追加分数采样端点，ABI 1.5 追加 IAMF 描述符目录与 MP4 入口。ABI 1.1 至 1.4 的宿主继续以自身表和视图容量协商，库只写入完整字段，并报告当前次版本与完整结构大小。

## 原生信息和能力

接口逐项提供信号、元素、定时更新、原始 payload、来源、控制、问题及增益记录。原生属性与有效端点同时可读，包括属性来源、粗位置、差分操作数、精细调整、zone、screen、size、snap、divergence 与其候选时间前驱。检查意图可返回尚未完成信号绑定的原生信息，字段中的 known / origin 描述其可用程度。

检查意图成功解析 JOC 时，`frame_gain` 提供一条 `OOA_GAIN_CLIP` 记录，包含原始 `raw_x/raw_y` 和所选 `policy`，独立 JOC 载荷也可查询。检查记录的 `applied` 与 `ramp_known` 均为零。重构记录通过这两个标志标明实际应用的目标增益和斜坡。

原生渲染能力查询报告当前构建是否提供所选 profile。`OOA_COMPLETE_SCENE` 成功表示该帧所需的信号与绑定完整。`renderer_process` 成功表示该帧已按所选 profile 的规则渲染到目标布局，结果中带有实际执行的算法标识。超出该算法准入范围的输入或控制组合由 renderer 诊断。默认的 `native_room_s420_s448_v2` 采用固定床路由和中性 ISF 矩阵，床与 ISF 的原始 trim 可读，发送系数按 v2 的兼容规则保持原值。宿主可显式选择 `ooa_room_v1` 以执行其支持的床和 ISF 控制。[原生渲染规则](rendering-oamd.md)

`ooa_frame_info.eac3_extension_type_a` 描述所属音频组中已选 E-AC-3 同步帧的 type-A 标记。读取前，宿主同时核对 `source_known` 与 `written_size` 是否覆盖该成员；旧结构前缀及合成帧的此项信息为未知。已知字段为零表示该组未声明标记，为一表示至少一个已选同步帧声明标记；滤波尾部沿用所属源组的值。JOC 解析、对象绑定和完整渲染能力仍由各自结果确定。

## 原生 profile 选择

ABI 1.5 在 `ooa_render_config` 末尾为场景 profile 追加去相关与实际屏幕。`decorrelation` 为 1 时按 BS.2127 去相关 ADM diffuse：`ooa_render_result.delay_samples` 为 255，所有输出随之延迟；处理过帧之后 `renderer_drain` 返回 `OOA_NEED_OUTPUT` 并给出 511 的 `required_frames`，`renderer_drain_audio` 交付这段尾部（`filter_tail` 为 1，起点为最后一帧的结束样本），之后返回 `OOA_END`。未开启时带 diffuse 的对象返回 `OOA_UNSUPPORTED`；去相关需要具名目标布局。实际屏幕：`adm_screen_mode` 为 `OOA_ADM_SCREEN_DEFAULT`（BS.2076 默认屏幕，也是较短结构的含义）、`OOA_ADM_SCREEN_GIVEN`（使用 `adm_screen` 指向的 `ooa_adm_screen`）或 `OOA_ADM_SCREEN_NONE`（screenRef 与 screenEdgeLock 不改变位置），边界无法确定的屏幕返回 `OOA_INVALID_ARGUMENT`。处理规则见 [ADM/BW64 合同](formats/adm-bw64.md#屏幕)。

`ooa_render_config` 尾部的 `native_profile_known` 和 `native_profile` 选择原生算法。known 为零或使用 1.0 的结构前缀时采用 S420/S448 v2（ID 1）；显式 ID 2 选择 OOA room v1，ID 3 选择 [OOA ISF reference v1](rendering-isf-reference.md)。`ooa_render_result` 的对应字段报告实际实例。scene renderer 接收通用场景参数，原生选择用于 OAMD renderer。

能力查询以 `OOA_CAP_OAMD_RENDER` 和相同选择字段核对支持。known 为真时，返回的 supported 描述请求的 ID；历史 ID 0 及未知 ID 返回不支持。算法支持、输入语义准入和具体目标渲染分别检查。1.0 的函数表及输出结构前缀继续工作；需要显式选择的宿主请求 ABI 1.1。LP64 的旧配置尾部填充保留为兼容空间。

## CLI

```sh
ooa capabilities
ooa tracks input.mkv
ooa programmes input.mkv --stream 2
ooa inspect input.ec3 --output report.jsonl
ooa decode input.ec3 --base --output base.wav
ooa decode input.ec3 --scene --output signals.wav
ooa render input.ec3 --target 5.1.4 --native-profile ooa-room-v1 --output rendered.wav
ooa render input.mkv --stream 2 --programme 1 --target 5.1.4 --native-profile ooa-room-v1 --output selected.wav
ooa render input.ec3 --target 7.1.4 --native-profile ooa-isf-reference-v1 --output isf.wav
```

CLI 的原生渲染目标为 `2.0`、`5.1`、`5.1.2`、`5.1.4`、`7.1`、`7.1.2`、`7.1.4`、`9.1.6`（16 路，顺序同 `OOA_9_1_6`，`wave_mask` 为 0），其中 `5.1.2` 和 `7.1.2` 使用顶侧扬声器；`7.1.4` 输出 12 路，顺序为 L、R、C、LFE、侧环绕对、后环绕对、顶前对、顶后对，侧对排在后对之前，WAVE 声道掩码无法表达这一顺序，故 `wave_mask` 为 0，实际顺序以 sidecar 的 `speakers` 为准。`--native-profile` 接受 `s420-s448-v2`（ID 1，默认）、`ooa-room-v1`（ID 2）和 `ooa-isf-reference-v1`（ID 3）；`capabilities` 的 `native_render_profiles` 逐个查询这三个 ID，只列出 C 接口报告支持的项。`capabilities` 输出一行 JSON：所加载库的 `abi_major`、`abi_minor` 与 `library_version`，`features` 按 `ooa_capability_query` 的顺序给出 `decode`、`joc`、`scene_render`、`oamd_render`、`isf`、`realtime`、`iamf_decode`、`oar_render`、`adm_read` 是否可用，`native_render_profile` 为缺省原生算法，`iamf` 说明 CLI 读取 IAMF 文件的编码、采样率与目标（CLI 未编入 IAMF 时为 `null`）。通用场景渲染另可选 `5.1.2-top-front`，对应 ITU 2+5+0 顶前布局。`render --base` 显式请求基础声道呈现。文件输入覆盖已启用的 AC-3/E-AC-3 裸流及 MOV/MP4、Matroska、WAVE 解复用范围。

`ooa tracks INPUT` 按容器头中发现的流输出 JSONL 目录。每行的 `stream` 是容器中从零开始的实际流索引，其他字段包括 `media_type`、`codec`、`codec_supported`、`sample_rate`、`channels`、`title`、`language` 和 `default`。`codec_supported` 与 `default` 始终为布尔值，未设置 default 标记时为 `false`。其余可选属性缺失或文本不是有效 UTF-8 时为 `null`；采样率和声道数只用于音频流。目录仅描述文件头信息，`codec_supported` 表示 AC-3/E-AC-3 编码种类受支持，完整 JOC 场景和目标渲染能力由后续处理判断。

`inspect`、`decode`、`render` 使用 `--stream N` 选择上述索引。只有一条受支持音频流时可省略，多条候选时需明确指定。显式选择不存在的流、非音频流或不支持的编码会报错。语言、标题和 default 标记供选择参考，未指定时沿用唯一候选规则。

输入记录中的 `initial_padding` 保留解复用器的原始头字段。packet 记录中的 `skip_samples` 和 `discard_padding` 使用实际 PCM 样本单位；当前固定 MOV 解复用器为顺序读取的 AC-3/E-AC-3 交付编辑列表的 leading 值时，以媒体 tick 计数，消费端按所选轨的时间基和采样率换算。其他已交付的样本单位保持原值。

Matroska 的 `DiscardPadding` 作用于整个 Block。解复用适配器收齐其全部 lace，按主同步帧的实际采样率把原始有符号纳秒值换算到最近的 PCM 样本，再把首部或尾部裁剪分配给各包。裁剪可以跨越多个 lace，也可以覆盖整块；超过 Block 总样本数时返回错误。所有压缩音频继续送入解码器，以保留滤波历史。`CodecDelay` 沿源样本时钟推进，输出取它与 Block 裁剪各自可见区间的交集；两项同属首部时按较晚的可见起点交付。Matroska 的 packet 记录以 `skip_samples`、`discard_padding` 报告该包实际分配的裁剪，PTS/DTS 保持各包原值。

`inspect`、`decode`、`render` 使用 `--programme N` 选择音轨内的 E-AC-3 独立节目，范围为 `0…7`，默认 `0`。`--stream` 选择容器音轨，两项可同时指定；例如 `--stream 2 --programme 1` 表示第三条容器流中的独立节目 ID 1。`tracks` 目录列出容器流，`programmes` 列出一条音轨首个完整 AU 中的节目，解码时由每个完整 AU 确认所选节目的存在性。

`ooa programmes INPUT [--stream N]` 读取所选音轨的首个完整 AU，每个观察到的独立节目输出一行 JSONL：`stream` 为容器流索引；`programme` 为原生独立节目 ID，可直接传给 `--programme`；`stream_type` 为 `independent`、`ac3_core` 或 `converted_from_ac3`；`dependents` 为该节目在此 AU 中的 dependent 子流数；`sample_rate` 为同步帧声明的采样率；`observation` 固定为 `first_access_unit`；`time_groups` 与 `syncframes` 给出该 AU 的主时间组数与同步帧数。流选择、容器范围和错误语义与 `inspect` 相同。裸流、Matroska 与 WAVE 按解码会话的字节流规则组装首个 AU，MOV/MP4 以首个 sample 为 AU；随后按载体解析检查子流顺序、各时间组的配置一致性与六块时长。

目录只描述首个完整 AU，后续 AU 的节目集合可能不同。它不解码音频，节目的基础解码、JOC、绑定与渲染资格由对应命令判断。基础声道数和最终合并布局取决于 dependent 的 channel map 与解码合并，目录不报告。首个 AU 不完整、子流顺序错误或配置不一致时，stderr 输出一行 `{"type":"diagnostic","operation":"programmes","stage":"framing","error":…,"elementary_offset":…}`，退出码为 1。

输入 JSONL 的 `programme` 记录请求的原生 ID，配置和帧记录保留实际节目身份。所选节目缺席时返回解码诊断；文件输出沿用事务暂存，失败时保留既有目标文件。C API 宿主使用对应的 `presentation_source_id`。

音频输出配有 `FILE.wav.jsonl`，记录输入包、原生与有效属性、信号和扬声器身份、配置、源时间与实际导出切片。配置记录在确认成功后写入，epoch 与该配置的帧一致。配置变化产生带 config ID 的后续 WAVE。标准 WAVE mask 无法完整表达的输出通过 sidecar 保留身份与顺序。

MOV/MP4 以完整六块 AU 交付。Matroska、WAVE 适配器复用核心同步帧读取器，把主同步字所在的包映射到源样本区间，再通过 C 接口的字节流模式组装和解码。一个包可覆盖多个 AU，也可只包含一个短时间组或同步帧的续片。包记录保留 ES 起点、样本范围和文件位置；WAVE 的文件位置指向负载首字节，Matroska 的文件位置指向所在块。包的时间戳用于包内首个主时间组，独立标时的短组保留原时标和跳变。

裸流导出保留实际解码范围及滤波前后缀，作者内容终点标为未知。容器导出按可见的包时间、skip/discard 与有效范围求交，报告实际写出的源样本区间。输出先暂存，成功排空并完成文件后再写入最终路径；已有目标需显式 `--overwrite`。

### IAMF 原始文件

同时给出 `OOA_OAR_PREFIX` 与 `OOA_IAMF_PREFIX` 构建的 CLI 读取原始 IAMF 文件（以 IA 序列头 OBU 开头的 OBU 序列，不经 FFmpeg；识别与 `IamfReader` 共用有界的 OBU 分帧，只读到首个 OBU 的结尾、至多 2 MB，文件在一致的序列头内部结束时按 IAMF 报告截断）与 ISO 基础媒体文件（MP4）中的 IAMF 轨（`iamf` 样本项及其 `iacb` 盒，IAMF 第 6 节；含 `iamf` 样本项的 MP4 走 IAMF 路径，其余 MP4 仍经 FFmpeg），`capabilities` 的 `iamf` 字段列出解码的编码（`ipcm`、`Opus`、`fLaC` 与 `mp4a`，即 IAMF 的 `codec_id`）、各编码解码的采样率（`sample_rates`，以编码为键）与目标；未启用时该字段为 `null`，IAMF 输入报错退出。其他编码与 IAMF 不允许的配置（例如 AAC-LC 的 `audio_roll_distance` 不为 −1）的 presentation 照样列出，`programmes` 给出不可解码的原因，`render` 以不支持退出。

```sh
ooa programmes input.iamf
ooa inspect input.iamf --presentation 43 --output report.jsonl
ooa render input.iamf --presentation 43 --target 7.1.4 --output rendered.wav
ooa render input.iamf --presentation 43 --target binaural --output ears.wav
```

选择语义与 E-AC-3 分开：`--stream` 是容器流（原始 IAMF 只有流 0；MP4 中是轨在 `moov` 中的序号，缺省取第一条可读的 IAMF 轨，指向非 IAMF 轨时报参数错误，指向不可读的 IAMF 轨时报告其原因），`--presentation ID` 是 IAMF 的 `mix_presentation_id`（缺省为码流中第一个 mix presentation），`--programme` 只用于 E-AC-3 独立节目，对 IAMF 输入报参数错误；`--presentation` 用于 E-AC-3 输入同样报参数错误。`decode`、`--base` 与 `--native-profile` 只适用于 E-AC-3。

- MP4 输入：`input` 行的 `format` 为 `iamf-mp4`，随后的 `container` 行记录轨 ID、时间刻度、样本数、是否分片、edit 列表、样本所属 `roll` 样本组的距离、成员样本数与归属是否为推定（`roll_distance`、`roll_samples`、`roll_implied`）、样本项数（`sample_entries`）以及 `stsd` 表首项的描述符文件偏移（`descriptor_offset`）；每个 `unit` 行的 `container` 给出对应 MP4 样本的序号、所属样本项、解码时间与时长，`consistent` 表示二者与解码出的单元一致（解码时间等于单元起点，时长等于到末尾裁剪为止的样本数，IAMF 6.2.2 节）；`end` 行的 `container` 汇总不一致的单元数，以及唯一 edit 与起始裁剪、有效样本数是否相符（没有 edit 时为 `null`）。裁剪由音频帧 OBU 中的字段决定，edit 列表只用于核对。`source_byte_offset` 与诊断的字节偏移（包括描述符阶段的诊断与 presentation 不能渲染的原因）都换算为文件偏移。样本项改变处开始新的 IA 序列（IAMF 6.2.3 节），CLI 为每段新建读取器，送入该样本项的描述符，样本时钟接着上一段，每段输出一行带 `sample_entry` 的 `configuration`；`programmes`、`tracks` 和所选 presentation 的检查读取首个实际样本关联的描述符，空轨读取 `stsd` 表首项。`render` 在新的一段中所选 presentation 的元素（`configuration` 中的 IamfElementInfo）不变时用同一渲染器接着写入同一文件，元素改变时以 `element` 阶段的不支持退出，输出文件不发布；`inspect` 照常读完每一段。
- MP4 的 `tracks` 按 `moov` 顺序列出每条轨，`stream` 为轨的序号，另有 `track_id` 与 `diagnostic`。IAMF 轨的 `codec` 为 `iamf`，有可渲染的 mix presentation 时 `codec_supported` 为 `true`，否则 `diagnostic` 给出第一个 presentation 不能渲染的原因；不可读的 IAMF 轨（例如 `iacb` 版本 2）由 `diagnostic` 给出 MP4 层的状态、文件偏移与原因；其他轨的 `media_type` 取自 handler 类型，`codec` 为样本项类型，IAMF 路径不读取它们。`default` 标出不指定 `--stream` 时选中的轨。原始 IAMF 文件只有流 0，其行同样带 `diagnostic`。
- `programmes` 与 `tracks` 只读描述符，不解码：`programmes` 每个 mix presentation 一行（`presentation`、按语言的 `annotations`、各 sub-mix 的元素与布局、`renderable` 及不能渲染的原因），编码或布局超出本库范围的 presentation 也会列出。`renderable` 与读取的结果一致：原因取自 `iamf_presentation_support()`，即为该 presentation 构造的 `IamfReader` 对描述符 OBU 的结果，`render` 对不能渲染的 presentation 以同一原因退出。
- `inspect` 先输出 `input`、`sequence`（profile 与描述符字节数）、`codec_config`、`audio_element`（类型、编码、子流、声道数、可伸缩层数、每层的布局代码 `layer_layouts` 与最高层布局代码）、`presentation` 各行，再解码所选 presentation，输出 `configuration`（各元素的 IamfElementInfo）与每个时间单元一行 `unit`：字节偏移、起始样本、有效范围、各元素的信号 ID、mix gain 与位置子块（样本区间、块内刻度、动画与数值）、输出 mix gain 以及场景绑定结果。
- `render` 的目标为 `2.0`、`5.1`、`7.1`、`5.1.4`、`7.1.4`、`9.1.6`（16 路，顺序与身份见[格式说明](formats/iamf-oar.md#oar-渲染器)，`wave_mask` 为 0）与 `binaural`，经 [OAR 渲染器](formats/iamf-oar.md#oar-渲染器)输出 float32 WAVE。可伸缩声道元素按目标的 sound_system 选层（双耳取最高层），见[可伸缩声道元素](formats/iamf-oar.md#可伸缩声道元素)。sidecar 的 `segment` 记录扬声器身份（耳机为 `left_ear`／`right_ear`）、`delay_samples`、`tail_samples` 与位置更新粒度，`unit` 行另含 `render` 与实际写出的切片。导出每帧的有效样本；有效范围之外的输入样本先置零再渲染，不留痕迹；最后一个有效样本之后继续写出 `tail_samples` 个样本的渲染尾部（扬声器目标为 0，双耳为滤波器长度减一）。
- 所选 presentation 不存在时 stderr 输出 `{"type":"diagnostic","status":"not_found",…}` 并列出码流中的 ID，编码、采样率、层数或 sub-mix 数超出范围时给出对应阶段与原因，退出码为 1；输出文件不发布。

### ADM/BW64 文件

带 ADM 元数据的 WAVE、RF64 与 BW64 文件（含 `axml`、`bxml`、`sxml` 或 `chna` 区块，识别只沿区块头走一遍，按 `ds64` 取 64 位长度）由 ADM 模块读取目录，再通过 [ADM C 接口](#admbw64-的-c-接口)打开具体呈现。普通 WAVE 仍走 FFmpeg 容器路径（`tracks` 列出其 PCM 流，`programmes` 等按 E-AC-3 处理并报告没有可解码的音频）。ADM 输入需要 `OOA_CAP_ADM_READ`，`render` 另需 `OOA_CAP_SCENE_RENDER`。

```sh
ooa programmes input.wav
ooa tracks input.wav
ooa inspect input.wav --programme APR_1001 --output report.jsonl
ooa render input.wav --programme APR_1001 --target 5.1 --output rendered.wav
```

`--programme` 对 ADM 输入是 `audioProgrammeID`，缺省时读取器选择数值最小的节目，没有节目时读取根对象。`--stream`、`--presentation`、`decode`、`--base`、`--native-profile` 与 `binaural` 只适用于其他格式，对 ADM 输入报参数错误。

容器与 ADM 文档解析成功后即可列出目录。所有呈现均不可读时，`programmes` 仍报告各呈现的诊断，`tracks` 仍列出物理 PCM 轨，绑定数组为空。容器或文档解析失败时，目录命令报错退出。

- `programmes` 每个 `audioProgramme` 一行：`id`、`name`、原始 `start`／`end`、`default`（不指定 `--programme` 时选中），以及按 `render` 与 `inspect` 的方式打开该节目的结果：`readable`、元素数、可读帧数、声明帧数，不可读时 `diagnostic` 给出阶段、状态与位置。没有节目的文件输出一行 `id` 为 `null` 的根对象呈现。
- `tracks` 每条物理 PCM 轨一行（`track` 与 CHNA 相同，从 1 开始；位深、采样率、源帧数），`bindings` 列出各可读节目绑定到该轨的元素：节目、元素与信号 ID、TrackUID、channel、content、CHNA 行（从 0 开始）、pack 实例与槽、对象路径（含同一引用的出现序号）与 pack 路径。打不开的节目各有一行 `programme_unreadable`。静音槽不占物理轨，不出现在轨的绑定中。
- `inspect` 与 `render` 可多次使用 `--complementary AO_ID`，在各自的互补对象组中选择要呈现的对象。`inspect` 输出 `input`（profile、所选节目、采样率、声道数、位深、AXML 版本、源帧数、节目声明帧数、实际可读帧数、AXML 字节数，以及 `complementary_groups`：各组成员与实际呈现的成员）、各 `programme` 行（`selected` 标出所选节目）、所选节目每个元素的 `binding` 行（字段同上，静音槽的 TrackUID、物理轨与 CHNA 行为 `null`），再逐块输出 `frame`：信号、元素与其扬声器、`OOA_ADM_POLAR` 更新的端点与精确分数时刻（`begin_fraction`／`end_fraction` 为 `[分子, 分母]`，整数样本时刻减去该分数即原端点）、DirectSpeakers 的位置、范围、增益、频率、common pack 与原序标签。`end` 行汇总帧数与样本数。
- `render` 以 `OOA_SCENE_PROFILE` 的场景渲染器输出 float32 WAVE，样本数恰为实际可读帧数（节目声明长度短于源 PCM 时按声明长度）。含 diffuse 的节目以去相关渲染：WAVE 为可读帧的输出（整体延迟 255 个样本）加上 511 个样本的尾部，`input` 行的 `export_extent` 为 `readable_frames_then_renderer_tail`，`segment` 记录 `decorrelation`，尾部单独记为 `tail` 行。sidecar 的 `segment` 记录渲染器给出的扬声器顺序与身份、`render_profile`（`scene`）、`input_profile`（`adm_direct_polar_v1`）与所选节目，`frame` 行另含 `render` 与实际写出的切片。目标名同 E-AC-3；场景渲染器不接受的布局以渲染器诊断退出。
- 打开、读取或渲染失败时，stderr 输出 `{"type":"diagnostic","format":"adm",…}`：`stage`（`container`、`xml`、`binding`、`timeline`、`reader`）、`status_name`、字节偏移、XML 行列、CHNA 行与消息，退出码为 1，输出文件不发布。

[独立 C11 示例](../examples/README.md)通过安装后的 `OOA::ooa` 目标构建。流式解码示例读取裸流，演示部分输入接受、背压、配置确认和 EOF 排空，打印实际 PCM 统计；渲染示例创建合成场景并输出两个样本。测试中的 C11 与独立 ctypes 消费者验证函数表、实际 PCM、容量、所有权和状态转换；自动测试保持无声、无原生窗口。
