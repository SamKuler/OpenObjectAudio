# 安装后的 SDK 消费测试

此工程使用 CMake 3.20 及以上版本、C11 与 C++20 编译器和 Python 3.9 及以上版本。C 程序通过 `find_package(OpenObjectAudio 0.3.0 EXACT CONFIG REQUIRED)` 链接安装包中的 `OOA::ooa`，ctypes 直接加载该目标指向的共享库。测试源码和自制音频素材来自仓库 `tests/`。测试全程无声运行。

在仓库根目录构建并安装默认 SDK，再迁移前缀以验证安装包的可迁移性。以下命令使用新建临时目录。

```sh
ooa_test_dir=$(mktemp -d)
cmake -S . -B "$ooa_test_dir/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ooa_test_dir/build" --parallel 2
cmake --install "$ooa_test_dir/build" --prefix "$ooa_test_dir/staging"
mv "$ooa_test_dir/staging" "$ooa_test_dir/relocated SDK"

cmake -S tests/installed -B "$ooa_test_dir/consumer" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$ooa_test_dir/relocated SDK"
cmake --build "$ooa_test_dir/consumer"
ctest --test-dir "$ooa_test_dir/consumer" --output-on-failure
```

也可用同一测试工程验证已安装的完整 SDK。为每个前缀使用独立的消费端构建目录。

```sh
cmake -S tests/installed -B "$ooa_test_dir/consumer-full" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/full-sdk
cmake --build "$ooa_test_dir/consumer-full"
ctest --test-dir "$ooa_test_dir/consumer-full" --output-on-failure
```

Windows 通过 `PATH` 查找 DLL。各测试运行时把迁移后安装目录的 `bin`（`ooa.dll` 所在目录）加到 `PATH` 前端，原位使用安装的库；Windows 上此工程需要 CMake 3.22 及以上版本。Visual Studio 等多配置生成器在构建与测试时给出配置名：`cmake --build … --config Release`、`ctest … -C Release`。

`ooa.installed_truehd_seek` 用 C++20 通过同一 C 函数表验证边播边建索引、双耳可读前缀、短尾和随机回读。

`ooa.installed_truehd` 用 C11 宿主验证分块解码、192 kHz 兼容呈现的选择与重置、第四呈现的槽位、元数据与时钟，按可用能力追加扬声器及双耳检查。默认 SDK 覆盖 ABI 版本协商、结构体容量、场景帧生命周期和后端不可用时的状态。完整 SDK 还会运行其已启用的解码与渲染分支，验证实际 PCM。基础 CI 使用默认 SDK 并同时运行核心测试。

`ooa.installed_c_api_abi_1_1` 至 `ooa.installed_c_api_abi_1_8` 分别用 ABI 1.1 至 1.8 的头文件编译同一 C 测试，验证旧头文件构建的宿主在当前库上运行。ABI 1.4 发布时的全部 C 宿主另见 [ABI 1.4 宿主](../abi/1.4/clients/README.md)。`ooa.installed_player` 只用 `ooa/ooa.h` 建立访问单元索引、列出节目、播放、seek、切换目标与排空，并逐样本对照连续播放。需要 JOC 解码和 OAMD 渲染能力。[最小播放宿主](../player_host.c)

`ooa.installed_abi_1_5_host` 和 `ooa.installed_abi_current_host` 分别用冻结的 ABI 1.5 头和安装头编译 [C11 宿主](../abi/1.5/host.c)。两者均检查 ABI 1.5 的最后一个函数指针、结构数组的步长与实际 PCM。默认测试链接并加载当前库。提供两个 SDK 后，可用 [cross.py](../abi/1.5/cross.py) 让各自链接的二进制分别加载两版库，验证新宿主向旧库协商降级。运行方法和验证边界见 [ABI 验收](../../docs/ABI_ACCEPTANCE.md#双向换库)。

`ooa.installed_python` 从 `OpenObjectAudio_PYTHON_DIR` 导入安装的 [Python 封装](../../docs/PYTHON.md)，加载安装的共享库。库报告的 ABI 与安装头文件一致，能力项与头文件的 `OOA_CAP_*` 顺序一致。

安装目录含 `bin/ooa` 时，消费工程通过 `ooa inspect --help` 识别可用命令。两种 CLI 都逐字段核对其能力报告，并按可用模块逐样本比较 WAVE 输出。文件 CLI 还核对分段报告、信号身份、场景元数据与显式渲染算法。精简的 `stream-tools` 使用默认渲染算法。直接运行 `python_wrapper_tests.py` 测试精简 CLI 时加上 `--stream-cli`。

`OOA_EXPECTED_FEATURES` 要求库报告的可用能力恰为所列各项。ABI 1.104 起，默认核心 SDK 使用 `"-DOOA_EXPECTED_FEATURES=truehd_decode;truehd_segments;dts_uhd_objects;dts_uhd_sync"`。ABI 1.99 至 1.103 省略 `truehd_segments`。ABI 1.71 的 `read` SDK 使用 `"-DOOA_EXPECTED_FEATURES=decode;joc;adm_read;truehd_decode;dts_decode;dts_fixed_heights;dts_uhd_objects;mpegh_fd;mpegh_fd_dependent;mpegh_fd_short;mpegh_fd_kbd;mpegh_fd_tns;mpegh_fd_separate;mpegh_fd_bed;mpegh_fd_objects"`。验证 ABI 1.70 的 `read` SDK 时，列表保留到 `mpegh_fd_bed`。

[`tools/build_sdk.py`](../../docs/SDK_BUILD.md) 在迁移安装目录后自动运行本工程，并传入构建树中可用的测试素材生成器。配置 `OOA_EXPECTED_FEATURES` 后，同一 [S-ADM C11 宿主](../adm_serial_host_tests.c)按 `adm_read` 的启用状态测试逐帧交付或功能缺席时的返回值。手工配置可选用以下参数。

- `-DOOA_TEST_FIXTURE=/path/to/build/ooa_cli_fixture` 生成多节目、多 dependent 与配置变化输入。
- `-DOOA_DTS_TEST_FIXTURE=/path/to/build/ooa_dts_host_fixture` 生成 DTS 读取测试素材。启用 `dts_uhd_objects` 与 `scene_render` 时，`ooa.installed_dts_seek` 同时核验 C++20 随机访问宿主。
- 提供 `OOA_DTS_TEST_FIXTURE` 且 `OOA_EXPECTED_FEATURES` 包含 `dts_uhd_objects` 时，`ooa.installed_dts_xll` 经安装的 C 接口读取独立 XLL。覆盖逐帧静音、淡入、跨包及预卷后的 PCM 和错误诊断。
- `-DOOA_EXPECT_DTS_LBR=ON` 让 `ooa.installed_dts_express` 用安装的 C11 头文件和库验证 ABI 1.24 的节目选择。用自写立体声与 5.1 逐样本核对分块读取、快照和预卷。`OFF` 验证能力查询与创建结果。
- `-DOOA_EXPECT_DTS_ACE=ON` 或 `OFF` 让 `ooa.installed_dts_ace` 用安装的 ABI 1.23 头文件与库校验原生 ACE 的能力查询和读取器配置。此项独立于 DTS Core、DCA 与测试素材生成器。
- ABI 1.108 起，启用 MPEG-H FD 的 SDK 在 `OOA_EXPECTED_FEATURES` 中追加 `mpegh_fd_bed_downmix`。设置 `-DOOA_EXPECT_MPEGH_FD=ON` 后，[C11 宿主](../mpegh_host.c)以零标志查询 `OOA_CAP_MPEGH_FD_BED_DOWNMIX`，用 `OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX` 和目标 CICP 布局 `downmix_layout=2` 验证 5.1 声床下混后的立体声 PCM 与扬声器身份。[Python 宿主](../mpegh_host.py)用六路余弦信号和已知矩阵计算参考值，逐样本核对输出，并验证裁剪、重置和预卷。
- ABI 1.112 起，ASF 和 A-JOC 构建均在 `OOA_EXPECTED_FEATURES` 中追加 `ac4_distributed_beds`。[Python 宿主](../ac4_host.py)核对该能力，读取分布声床时使用 `bind_slots=True, allow_distributed_beds=True`。输出块的 `distribute_bed_channels` 标明所选声床的分布声明。具名预设按每个逻辑声道一个成员渲染。
- ABI 1.109 起，在 `OOA_EXPECTED_FEATURES` 中给 ASF 构建追加 `ac4_direct_slots`，启用 A-JOC 对象重构时再追加 `ac4_ajoc_slots`。[直接对象宿主](../ac4_objects_host.py)用 `direct_objects=True, bind_oamd=True, bind_slots=True` 读取信号身份。[播放测试](../ac4_playback.py)按块步长核对节目切换。床的静态增益另需原生 OAMD 渲染，ISF 还需对应的矩阵。
- ABI 1.102 起，`ac4_direct_lfe` 核对[直接对象 LFE](../ac4_direct_lfe.py)的信号顺序、绑定和渲染。ABI 1.103 起，`ac4_direct_substreams` 核对[同组多子流](../ac4_direct_substreams.py)的信号与元数据，含后置 LFE。
- ABI 1.90 起，`ac4_oamd_width` 验证[对象宽度、分区、切换和重置](../ac4_width.py)。常规 SDK 使用[码本测试](../mpegh_codebook.py)核对缺表诊断与恢复。
- ABI 1.91 起，`ac4_oamd_anchors` 验证[屏幕锚定、距离和节目切换](../ac4_anchors.py)。常规 SDK 关闭方向表及依赖它的空间预测。
- ABI 1.89 起，`ac4_embedded` 验证[内嵌节目](../ac4_embedded.py)的 PCM、对象绑定、分片、配置与随机进入。常规 SDK 的 `mpegh_fd_hoa_huffman` 关闭。
- ABI 1.88 起，ASF 构建增加 `ac4_grouped_channels`，运行 [Part 2 声道组](../ac4_grouped_channels.py)的 PCM、分片、呈现选择和混合切换测试。
- ABI 1.86 起，ASF 构建增加 `ac4_playback`，运行[独立节目时钟、预读和切换](../ac4_playback.py)。MPEG-H FD 构建增加 `mpegh_fd_hoa_variable`，运行[不依赖方向表的额外 ACN 分配](../mpegh_hoa.py)。
- ABI 1.85 起，ASF 构建的 `OOA_EXPECTED_FEATURES` 追加 `ac4_presentation`。安装测试按 ID 与序号核对[多呈现 PCM 和对象属性](../ac4_presentations.py)。启用 A-JOC 后另测[混合分片率](../ac4_presentation_hfr.py)。
- ABI 1.84 起，启用 ASF 时将 `ac4_hfr` 加入 `OOA_EXPECTED_FEATURES`。[分片测试](../ac4_hfr.py)核对时钟、元数据和 PCM。`OOA_EXPECT_AC4_AJOC=ON` 另验证[分片重构及排空](../ac4_hfr_ajoc.py)。
- ABI 1.83 起，`OOA_EXPECTED_FEATURES` 中的 `mpegh_fd_prediction` 和 `ac4_ajoc_group_timing` 分别启用[立体声预测](../mpegh_prediction.py)和[A-JOC 组时序](../ac4_group_timing.py)的安装消费测试。方向型 HOA 须以[本地节点配置](../../third_party/mpegh-hoa/README.md)单独验收。
- 安装了 `ooa streams` 时，设置 `-DOOA_EXPECT_STREAMS=ON`。AC-4 用例核对内嵌与分组声道、呈现选择、分片预卷、MP4 剪辑、坐标精度和组时序。MPEG-H FD 用例核对预测、标量向量与 MP4 剪辑。Core 默认仅安装库，保持该选项关闭。
- A-JOC 分片的干湿声相位复算另需 `-DOOA_AC4_AJOC_TABLES_DIR=/path/to/tables`，指向 [提取工具](../../tools/extract_ac4_ajoc.py)生成 `ooa_ac4_ajoc.hpp` 的目录。此项独立于 CLI。MPEG-H 扩展配置通过 `OOA_MPEGH_HOA_HUFFMAN`、`OOA_MPEGH_HOA_CODEBOOK` 和 `OOA_MPEGH_HOA_NODES` 传入本地参考表。参考表仅供本地验收，SDK 保留公开头文件。
- `-DOOA_EXPECT_MPEGH_FD=ON` 运行 [C11](../mpegh_host.c) 和 [Python](../mpegh_host.py) 读取测试。按 [SDK 的 ABI](../../docs/SDK_BUILD.md#mpeg-h-fd) 将各项 MPEG-H FD 能力加入 `OOA_EXPECTED_FEATURES`。ABI 1.70 起，`mpegh_fd_bed` 对应 5.1 声床的交错 PCM 与扬声器顺序检查。ABI 1.71 起增加 `mpegh_fd_objects`。宿主以零标志查询 `OOA_CAP_MPEGH_FD_OBJECTS`，创建时传入 `OOA_MPEGH_FD_OBJECTS`，核对各路信号的 PCM 和低延迟 OAM 更新。ABI 1.74 起增加 `mpegh_fd_spread`，调用[扩散测试](../mpegh_spread.py)核对端点和裁剪。ABI 1.76 起增加 `mpegh_fd_hoa` 和 `mpegh_fd_element_lengths`，检查[一阶声场](../mpegh_hoa.py)和[声道元素位数](../mpegh_lengths.py)。ABI 1.77 起增加 `mpegh_fd_mae`，逐帧核对[组选择和增益](../mpegh_mae.py)。ABI 1.78 起追加 `mpegh_fd_mae_position` 和 `mpegh_fd_mae_downmix`，核对[对象移动与预设覆盖](../mpegh_mae_position.py)。ABI 1.82 的 `mpegh_fd_hoa_higher` 还覆盖 9 和 16 个固定环境分量。ABI 1.87 的 `mpegh_fd_hoa_vectors` 增加[向量和预卷](../mpegh_vectors.py)及无固定槽配置。具备场景渲染时另核对逐声道输出。缺少后端时设置 `OFF` 检查能力协商。
- `-DOOA_EXPECT_AC4_ASF=ON` 让 [`ooa.installed_ac4`](../ac4_host.c) 和 [`ooa.installed_ac4_python`](../ac4_host.py) 对照默认与多声道读取器、前瞻排空、重置与损坏帧诊断。[多声道测试](../ac4_surround_host.py)另核对 5.0、5.1、7.0 和 7.1 的 PCM。同步在 `OOA_EXPECTED_FEATURES` 中追加 `ac4_asf;ac4_asf_multichannel;ac4_asf_seven_channels;ac4_direct_objects;ac4_oamd;ac4_ajoc_core`。ABI 1.79 起还需追加 `ac4_oamd_precision`，以[精度测试](../ac4_precision.py)核对绝对与差分更新。ABI 1.80 起追加 `ac4_oamd_zones`，以[分区测试](../ac4_zones.py)核对扬声器约束、吸附与渐变。ABI 1.82 起追加 `ac4_oamd_divergence`，检查[发散量与目标增益](../ac4_divergence.py)。[对象宿主](../ac4_objects_host.py)核对独立 OAMD。启用场景渲染后还会验证[多布局扬声器输出](../ac4_scene.py)。`OFF` 验证能力关闭与创建结果。使用旧版 SDK 时省略此开关。
- 启用 A-JOC 对象重构时，在 ASF 的参数上增加 `-DOOA_EXPECT_AC4_AJOC=ON`。ABI 1.68–1.71 在 `OOA_EXPECTED_FEATURES` 中追加 `ac4_ajoc_objects;ac4_ajoc_wet;ac4_ajoc_rates`，1.72 起在这三项之后追加 `ac4_ajoc_adaptive`，1.73 起追加 `ac4_ajoc_adaptive_core`，1.75 起追加 `ac4_direct_qmf`。[直接对象测试](../ac4_direct_qmf.py)逐样本比较直接信号和自适应 Core。[自适应 Core 测试](../ac4_adaptive_core.py)核对下混对象、第一段 OAMD 和 QMF 时钟。[`ooa.installed_ac4_ajoc`](../ac4_ajoc_host.py) 核对干声与干湿声模式在帧率索引 0–12 下的输出时钟、OAMD 更新和排空。只启用 ASF 时将 `OOA_EXPECT_AC4_AJOC` 设为 `OFF`。
- `-DOOA_ADM_FIXTURE_DIR=/path/to/fixtures` 指定 `ooa_adm_c_api_fixture DIR` 写入的目录，验证 Python 的 ADM 读取。

ADM 与 IAMF/OAR 的 C 接口分别由相应的纯 C 工程验收。[ADM/BW64](../installed_adm_c/README.md) · [IAMF/OAR](../installed_iamf_c/README.md)
