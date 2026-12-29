# SDK 构建入口

[`tools/build_sdk.py`](../tools/build_sdk.py) 默认构建 `full` SDK。`build` 构建固定依赖和 libooa，运行 CTest，将 SDK 安装到临时目录，迁移后通过独立消费测试再交付。`package` 从对应的 Release 安装目录和构建报告生成候选包。`materials`、`prepare`、`build` 和 `package` 省略 `--config` 时均选择 `full`。

`read` 和 `full` 默认包含原生 AC-3 / E-AC-3、AHT 矢量表与 DTS Core、VQ、HRA 和 Express。`libooa` 直接接收编码数据。`libooa_io` 与 CLI 共用[原生读取器](#原生文件读取)解析 MOV、MP4 和 Matroska。标准构建和常规 CI 均无需 FFmpeg 命令或源码，SDK 和 CLI 也无需 FFmpeg 运行库。

两种配置均需 Poppler 的 `pdftotext` 提取 ETSI 表。[材料脚本](../packaging/fetch_materials.sh)优先复用[已校验的 DTS 测量表](#adpcm高频-vq-和-xll-低频参考)，仅在缺表时编译 dcadec 进行测量。可在另一台机器准备材料，复制后用 `python3 -B tools/build_sdk.py materials --config full --check DIR` 核验。

直接运行 CMake 且省略依赖前缀时构建核心功能。`OOA_BUILD_STREAMS=OFF` 可关闭独立码流模块。使用 `cmake --install <构建目录> --component stream-tools --prefix <目标目录>` 单独安装码流工具，改用 `--component transport` 安装传输接口。macOS 宿主另可安装 [coreaudio-ac3](formats/hdmi.md#macos-iec-输出适配器) 组件，链接 `OOA::coreaudio_ac3`。Windows 宿主可在安装 `transport` 后安装 [wasapi](formats/wasapi.md) 组件，链接 `OOA::wasapi`。详见[码流工具](formats/dts.md)与[传输 C 接口](TRANSPORT_API.md)。

Homebrew 配方、Debian 包和签名仓库制作见[发行指南](DISTRIBUTION.md)。

## 配置

`read` 与 `full` 默认安装[文件接口](FILE_IO.md) `libooa_io`、`ooa/io.h` 和 CMake 目标 `OOA::ooa_io`。`read` 可探测音轨和节目，读取渲染 PCM 和导出 WAV 需要 `full`。使用 `--without-io` 或直接配置 CMake 时指定 `-DOOA_BUILD_IO=OFF` 可单独关闭文件组件。CLI 和文件库共用 [Matroska 时间处理](HOST_API.md#matroska-时间处理)。

| 配置 | 内容 |
| --- | --- |
| `--config core` | 精简 SDK，使用 C++ 标准库，提供 TrueHD 裸流与 DTS-UHD 多呈现 XLL 声道床、点对象和声场解码。基础配置可直接构建，启用 `--with-*` 时需提供相应材料 |
| `--config core --native-eac3` | 原生 AC-3 / E-AC-3、JOC、OAMD、ISF、MPEG-H FD 和扬声器渲染。依赖 KISS FFT、libear 及其编译依赖、JOC 和 ISF 表 |
| `--config read` | 在核心上增加 AC-3 / E-AC-3、JOC、DTS Core/HD、MPEG-H FD、ADM/BW64 读取、文件接口和完整 CLI。使用 KISS FFT、ETSI 表、Boost.Program_options/JSON 和下列 ADM 依赖。libear 仅为 libadm 配方提供 Boost 头文件。此配置用于解码和读取元数据 |
| `--config adm-read` | 在核心上增加 ADM/BW64 读取，依赖 libadm、Expat、libbw64 和 zlib 1.4。libear 同样只为 libadm 配方提供 Boost 头文件。默认安装库和开发文件，省去文件 CLI 与渲染器 |
| `--config full`（默认） | 在 `read` 基础上增加 libear、ISF、空间和双耳渲染、IAMF/OAR 的 C 接口与实验性 C++ SDK。liboar 提供扬声器与双耳渲染，libiamf 2.0.1 支持 LPCM、Opus、FLAC 与 OOA 原生 AAC-LC |

`--variant release` 是默认变体，生成 Release 产物。`--variant sanitize` 以 Debug 和 `OOA_ENABLE_SANITIZERS=ON` 构建 libooa。该检测变体的 C++ 编译默认使用 `-O1`，保留断言和调试信息，并允许编译器内联 PSR 逐射线积分。可通过 `CXXFLAGS` 指定其他优化级别。KISS FFT、libear、libadm/Expat 与 zlib 通过 `CFLAGS`、`CXXFLAGS`、`LDFLAGS` 追加 `-fsanitize=address,undefined`，Boost 使用 `--sanitizers`。GCC 在 UBSan 下不能编译 Abseil 哈希容器中的常量表达式，因此 OAR 配方中的 C++ 部分（Abseil 与双耳渲染器）只用 ASan，liboar 的 C 源码与 libiamf 两者都用。两种变体的依赖、构建目录和安装目录各自独立。

构建、安装和 CTest 都显式传递配置名（`--config Release|Debug`、`ctest -C`），程序按单配置或多配置生成器的目录布局查找，因此 `CMAKE_GENERATOR` 可以是 Unix Makefiles、Ninja 或 Ninja Multi-Config 等。Windows 上未设置时使用 CMake 默认的 Visual Studio 生成器。

### BW64 压缩 XML

`read`、`adm-read` 和 `full` 使用[固定的 zlib 静态库](../third_party/zlib/README.md)解压 BXML 与 SXML 子块中的 gzip 数据。构建脚本按变体分别缓存 zlib，libbw64 的头文件仍可跨变体复用。直接配置 CMake 时，在 `OOA_BW64_PREFIX` 之外传入 `OOA_ZLIB_PREFIX` 启用 gzip。省略该前缀时，读取器支持未压缩 XML，收到 gzip 时报告格式不支持。系统安装的 zlib 不参与选择。

`share/OpenObjectAudio/licenses/manifest.json` 的 `zlib` 项记录版本、来源归档及实际静态库和头文件的 SHA-256。独立安装 `OpenObjectAudioAdm` 时，相同记录和上游许可位于 `share/OpenObjectAudioAdm/licenses/zlib/`。

### 为 TrueHD 双耳渲染启用 SOFA 读取器

`--with-mysofa` 仅适用于 `full`。启用后，`ooa render`、`ooa truehd render` 和 `ooa truehd seek` 可以用 `--target binaural --binaural-sofa FILE` 读取 [SOFA 文件](rendering.md#外部-hrtf)。`ooa capabilities` 的 `cli_truehd_sofa` 表示当前 CLI 与所加载的核心能否配合完成这项渲染。`truehd_external_filters` 表示核心能否使用宿主提供的滤波器系数，默认 `full` 已具备此能力。

在默认材料目录中加入 [libmysofa 1.3.5 源码归档](../third_party/mysofa/pinned.json)，使用相同的选项核验材料和构建。SOFA 测量文件由调用方在渲染时提供。

```sh
python3 -B tools/build_sdk.py materials --config full --with-mysofa --check ../ooa-materials
python3 -B tools/build_sdk.py build --config full --with-mysofa \
  --materials ../ooa-materials --cache ../ooa-cache \
  --build ../ooa-build --install ../ooa-install
../ooa-install/full-release/bin/ooa capabilities
```

`prepare --with-mysofa` 和 `build --with-mysofa` 都使用 [reader-only-v1 配方](../third_party/mysofa/README.md)。`mysofa` 组件与 BW64 读取器共用同一变体的 `OOA_ZLIB_PREFIX`。构建脚本通过 `OOA_MYSOFA_PREFIX` 将读取器传给顶层 CMake。安装后，`share/OpenObjectAudio/cli-licenses/` 下的 `libmysofa/` 和 `zlib/` 各自保存许可及构建记录。省略选项后重新配置时，构建脚本会清除先前的读取器前缀和本地测试文件路径。

打包和验包时，工具按材料清单核对两个组件的归档摘要及随包许可文本的 SHA-256，并确认 CLI 与 ADM 读取器使用同一份 zlib。验包还会运行包内的 `ooa capabilities`，核对 `cli_truehd_sofa` 与 libmysofa 材料记录。该项表示命令行可直接读取 SOFA 文件。核心支持接收外部滤波器的能力由 `truehd_external_filters` 单独报告。

### 原生 DTS Core

`--with-dts-core` 可用于四种配置。准备 [ETSI TS 102 114 V1.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf) 的本地 PDF 并将 Poppler 的 `pdftotext` 加入 `PATH`。下例构建仅使用原生编解码器的 SDK，并额外安装码流工具。

```sh
python3 -B tools/build_sdk.py build --config core --with-dts-core \
  --materials /path/to/standards --cache /tmp/ooa-sdk/cache \
  --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install
cmake --install /tmp/ooa-sdk/build/core-release --component stream-tools --prefix /tmp/ooa-sdk/streams
```

构建脚本按[固定摘要](../third_party/etsi/dts-pinned.json)选取材料，缓存生成表，并将来源写入安装目录下的 `share/OpenObjectAudio/licenses/manifest.json` 的 `dts-core` 项。直接配置 CMake 时指定 [`OOA_DTS_CORE_TABLES_DIR`](formats/dts.md#原生-core-与-xll-残差)。宿主按 [ABI 1.17](HOST_API.md#dts-的-c-接口) 查询原生 Core 系列，无标志 DTS 解码查询对应通用呈现，当前完整 VQ 与 HRA 表启用这些入口。切换配置后以实际加载的库为准。

#### ADPCM、高频 VQ 和 XLL 低频参考

`--with-dts-vq` 包含 `--with-dts-core`。下例的 Core SDK 只需 TS 102 114 PDF 和 [DTS 响应测量文件](../third_party/etsi/README.md#dts-core-响应测量)。材料脚本按固定摘要核验并复用以 SHA-256 命名的测量文件或 `core-vq.bin`。两者都缺少时，脚本获取并校验 dcadec 0.2.0 源码包，用 CMake 临时编译命令行工具，测量自写脉冲的 PCM 响应。材料备齐后即可离线构建，SDK 无需链接 dcadec。

```sh
bash packaging/fetch_materials.sh /path/to/standards --config core --with-dts-vq
python3 -B tools/build_sdk.py build --config core --with-dts-vq \
  --materials /path/to/standards --cache /tmp/ooa-sdk/cache \
  --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install
```

ABI 1.19 的 `OOA_DTS_NATIVE_XCH` 对应 Core 表构建。`OOA_DTS_NATIVE_X96` 还需要 D.9 的 1,024 个抽头与 VQ 测量表。已固定摘要的旧版表仍可构建 Core 和 XCh。当前 `--with-dts-vq` 同时启用 ABI 1.20 的 `OOA_DTS_NATIVE_HRA`。1.18 的表止于 D.8，1.19 的表含 D.9，1.20 加入 XBR 所需的 D.2.2。直接指定旧表目录时，能力查询按实际表内容返回。使用现有 PDF 与测量文件重新提取即可更新。

从 ABI 1.21 起，`--with-dts-core` 和 `--with-dts-vq` 都从同一份 PDF 生成 `ooa_dts_lbr.hpp`。CMake 独立核对该文件与来源记录的摘要。旧表目录保持原有能力，重新运行提取命令即可增加 [Express](formats/dts.md#原生-dts-express)。`OOA_DTS_NATIVE_EXPRESS` 可单独查询，运行时仅依赖原生模块。

VQ 构建通过 ABI 1.18 的 `OOA_DTS_NATIVE_VQ` 查询识别。仅使用 PDF 的构建仍可复制原生读取器，遇到依赖码本或 64 倍低频残差的帧时返回 `OOA_UNSUPPORTED`。生成的头文件由 CMake 核对摘要。再次使用同一表目录时以最后一次成功生成的 `provenance.json` 为准。

### DTS-UHD ACE

四种配置均可追加 `--with-dts-ace`，为 `libooa` 和 `ooa streams` 启用实验性 [ACE 解码](formats/dts-uhd.md)。`core` 和 `adm-read` 增加双精度 KISS FFT 和 ACE 表，`read` 和 `full` 复用 JOC 已有的 KISS FFT。该选项独立于原生 DTS Core 与 VQ。

从 ABI 1.23 起，宿主以 `OOA_CAP_DTS_DECODE` 和 `required_flags = OOA_DTS_NATIVE_ACE` 查询支持状态，未启用时查询成功且 `supported = 0`。支持时可用 `OOA_DTS_NATIVE_ACE_V1` 读取访问单元或连续字节流。ABI 1.67 起，`dts_native_ace_rem` 报告[已知输入行序的矩阵绑定](formats/dts-uhd.md#渲染例外矩阵)。扬声器渲染另查场景能力。无标志的 `dts_decode` 报告通用声道解码能力。`ooa streams` 可从普通或分片 MP4 中选择 `dtsx` 或 `dtsy` 的 ACE 音轨。构建完整 CLI 时，`ooa capabilities` 的 `dts_native_ace_channel_mask` 表示当前库支持 ABI 1.81 的轨道位图，供 [`ooa inspect` 和 `ooa render`](formats/dts-uhd.md#文件检查和渲染)读取 `dtsx` 和 `dtsy` 完整混音轨。

下例只需 [KISS FFT 固定版本的源码包](../third_party/kissfft/pinned.json)、[ETSI TS 103 491 V1.2.1](https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf) 的本地 PDF 和 Poppler 的 `pdftotext`。

```sh
python3 -B tools/build_sdk.py build --config core --with-dts-ace \
  --materials /path/to/materials --materials /path/to/standards \
  --cache /tmp/ooa-sdk/cache --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install
cmake --install /tmp/ooa-sdk/build/core-release --config Release \
  --component stream-tools --prefix /tmp/ooa-sdk/streams
```

材料标识 `etsi-dts-ace` 按 PDF 摘要匹配。`etsi-dts-ace-tables` 缓存[第 10 章数值表](../third_party/etsi/README.md#ts-103-491-的-ace-解码表)，Release 与 sanitize 可复用同一份。

SDK 的 `share/OpenObjectAudio/licenses/manifest.json` 在 `dts-ace` 项下记录表号、来源、权利声明和摘要。KISS FFT 的归档摘要与 BSD-3-Clause 许可只安装一份。与 JOC 共用时沿用 `qmf-kissfft`，单独用于 ACE 时为 `kissfft`。`verify-package` 会核对材料、许可文件及 Python 和可用 CLI 报告的 `dts_native_ace`。上例第二条命令单独安装码流工具，其表来源记录位于 `share/OOAStreams/dts-ace/ooa-dts-ace.json`。

### MPEG-H FD

`read`、`full` 和 `core --native-eac3` 默认启用频域解码。精简构建可选择 `--config core --with-mpegh-fd`，只需双精度 KISS FFT。`adm-read` 也接受 `--with-mpegh-fd`。直接配置 CMake 时，提供 `OOA_KISSFFT_PREFIX` 并启用码流组件即可，设置 `OOA_BUILD_MPEGH_FD=OFF` 可关闭此模块。

CMake 按[固定摘要](../third_party/mpegh-aac/pinned.json)核对来自 libxaac 的频谱表。安装目录的 `share/OpenObjectAudio/licenses/mpegh-aac` 包含来源、许可和数据生成说明，SDK 清单的 `MPEGH_AAC` 项记录来源与摘要。安装测试通过 `OOA_EXPECT_MPEGH_FD` 核对 C 和 Python 宿主。

[MPEG-H 主节目](formats/mpegh-main.md)的每个访问单元在裁剪前每路信号有 1,024 个样本。启用 `mpegh_fd` 时自动启用下表中对应 ABI 的所有能力。仅使用分包检查的构建保留函数表，下表各项均为假。打包和验包按所装 SDK 的 ABI 核对能力。

| 起始 ABI | 包内能力名 | 宿主查询 | 适用范围 |
| --- | --- | --- | --- |
| 1.63 | `mpegh_fd` | `OOA_CAP_MPEGH_FD` | 48 kHz、CICP 2 的单个频域声道对 |
| 1.64 | `mpegh_fd_dependent` | `OOA_CAP_MPEGH_FD_DEPENDENT` | 相依帧 |
| 1.65 | `mpegh_fd_short` | `OOA_CAP_MPEGH_FD_SHORT` | 过渡窗和分组八短窗 |
| 1.66 | `mpegh_fd_kbd` | `OOA_CAP_MPEGH_FD_KBD` | Kaiser-Bessel 派生窗 |
| 1.66 | `mpegh_fd_tns` | `OOA_CAP_MPEGH_FD_TNS` | 时域噪声整形 |
| 1.69 | `mpegh_fd_separate` | `OOA_CAP_MPEGH_FD_SEPARATE` | 两个声道可分别使用一次长变换或八次短变换 |
| 1.70 | `mpegh_fd_bed` | `OOA_CAP_MPEGH_FD_BED` | 单个 CICP 扬声器组的单声道与多声道声床 |
| 1.71 | `mpegh_fd_objects` | `OOA_CAP_MPEGH_FD_OBJECTS` | 一组带低延迟对象音频元数据（OAM）的动态点对象，组前可带一个声床 |
| 1.74 | `mpegh_fd_spread` | `OOA_CAP_MPEGH_FD_SPREAD` | [均匀和非均匀对象扩散](formats/mpegh-main.md#对象扩散)及端点时序 |
| 1.76 | `mpegh_fd_hoa` | `OOA_CAP_MPEGH_FD_HOA` | [一阶固定环境声场](formats/mpegh-main.md#固定环境声场)，以 `OOA_MPEGH_FD_HOA` 创建 |
| 1.76 | `mpegh_fd_element_lengths` | `OOA_CAP_MPEGH_FD_ELEMENT_LENGTHS` | [声道元素位数](formats/mpegh-main.md#声道元素位数)，按配置读取 |
| 1.77 | `mpegh_fd_mae` | `OOA_CAP_MPEGH_FD_MAE` | [预设、组增益和成员选择](formats/mpegh-main.md#场景交互)，在声床或对象模式上加 `OOA_MPEGH_FD_MAE` |
| 1.78 | `mpegh_fd_mae_position` | `OOA_CAP_MPEGH_FD_MAE_POSITION` | [对象位置交互](formats/mpegh-main.md#对象位置和下混条件) |
| 1.78 | `mpegh_fd_mae_downmix` | `OOA_CAP_MPEGH_FD_MAE_DOWNMIX` | 按下混 ID 选择预设条件 |
| 1.82 | `mpegh_fd_hoa_higher` | `OOA_CAP_MPEGH_FD_HOA_HIGHER` | [二、三阶固定声场](formats/mpegh-main.md#固定环境声场)，与 `OOA_MPEGH_FD_HOA` 一起启用 |
| 1.83 | `mpegh_fd_prediction` | `OOA_CAP_MPEGH_FD_PREDICTION` | [实数和复数立体声预测](formats/mpegh-main.md#预测立体声)，按声道对选择 |
| 1.83 | `mpegh_fd_hoa_directions` | `OOA_CAP_MPEGH_FD_HOA_DIRECTIONS` | [方向信号与固定环境](formats/mpegh-main.md#方向与环境混合声场)，需本地节点表 |
| 1.86 | `mpegh_fd_hoa_variable` | `OOA_CAP_MPEGH_FD_HOA_VARIABLE` | [逐帧分配额外环境分量](formats/mpegh-main.md#可变环境分配)，使用 HOA 与 HOA_HIGHER |
| 1.87 | `mpegh_fd_hoa_vectors` | `OOA_CAP_MPEGH_FD_HOA_VECTORS` | [直传标量向量](formats/mpegh-main.md#标量量化向量)和无固定槽配置，使用 HOA、HOA_HIGHER 与 HOA_VECTORS |
| 1.89 | `mpegh_fd_hoa_huffman` | `OOA_CAP_MPEGH_FD_HOA_HUFFMAN` | [Huffman 标量向量](formats/mpegh-main.md#huffman-标量向量)，沿用向量模式，需本地码表 |
| 1.90 | `mpegh_fd_hoa_codebook` | `OOA_CAP_MPEGH_FD_HOA_CODEBOOK` | [码本量化向量](formats/mpegh-main.md#码本量化向量)，沿用向量模式，需本地 ROM，码本 0 另需方向表 |
| 1.91 | `mpegh_fd_hoa_spatial_prediction` | `OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION` | [全带空间预测](formats/mpegh-main.md#全带空间预测)，随本地方向表启用 |
| 1.105 | `mpegh_fd_fdp` | `OOA_CAP_MPEGH_FD_FDP` | [频域预测](formats/mpegh-main.md#频域预测)，随本地系数表启用，各模式的相依长窗均按码流使用 |
| 1.108 | `mpegh_fd_bed_downmix` | `OOA_CAP_MPEGH_FD_BED_DOWNMIX` | 按目标 CICP 布局应用[被动声床矩阵](formats/mpegh-main.md#声床下混矩阵) |

宿主查询上表各项时将 `ooa_capability_query.required_flags` 设为零。创建时，`ooa_mpegh_config.required_flags = 0` 保持立体声行为。独立选窗时，读取器按各声道的码流参数选择正弦窗或 KBD 窗，应用 TNS 并分别维护算术解码状态。恢复共用窗时可使用 M/S 立体声。

读取纯声床时，先确认 `OOA_CAP_MPEGH_FD_BED` 可用，再将 `ooa_mpegh_config.required_flags` 设为 `OOA_MPEGH_FD_BED`。使用 ABI 1.70 的完整 `ooa_mpegh_block` 接收交错 PCM，按 `channels`、`cicp_layout`、`cicp_speakers` 和 `speaker_roles` 确定声道数、布局与顺序。

读取对象时，以零标志查询 `OOA_CAP_MPEGH_FD_OBJECTS`。确认可用后，将 `ooa_mpegh_config.required_flags` 设为 `OOA_MPEGH_FD_OBJECTS`（值为 4）。读取点对象时单独使用这一标志。接收扩散前查询 `OOA_CAP_MPEGH_FD_SPREAD`，在创建时加上 `OOA_MPEGH_FD_SPREAD`，并提供覆盖 `object_spreads` 的输出容量。

对象模式下，`ooa_mpegh_block` 的容量须覆盖 ABI 1.71 的 `object_updates`。交错 PCM 的前 `channels - object_count` 路为声床，随后是各对象的干声。OAM 更新中的 `signal_index` 从零开始索引这组 PCM。要得到目标扬声器的混音，需另行渲染。详见 [MPEG-H 的 C 接口](HOST_API.md#mpeg-h-的-c-接口)。

需要验证方向型 HOA 时，按[节点表说明](../third_party/mpegh-hoa/README.md)将原始文件放在源码树外，直接配置 CMake 并指定 `-DOOA_MPEGH_HOA_NODES=/path/to/900.txt`。验证 Huffman 标量向量时按[码表说明](../third_party/mpegh-hoa/README.md#标量向量-huffman-码表)指定 `-DOOA_MPEGH_HOA_HUFFMAN=/path/to/impeghd_hoa_rom.c`。验证[向量码本](../third_party/mpegh-hoa/README.md#向量码本)时指定 `-DOOA_MPEGH_HOA_CODEBOOK=/path/to/impeghd_hoa_rom.c`。[频域预测](formats/mpegh-main.md#频域预测)按[系数表说明](../third_party/mpegh-fdp/README.md)指定 `-DOOA_MPEGH_FDP=/path/to/ia_core_coder_rom.c`。四项独立配置，构建时校验来源摘要和表内容，运行时读取编译进库的表。常规 `build_sdk.py` 清空四个选项。打包工具只接受该流程生成且与构建报告一致的 SDK，并按能力名拒绝本地 HOA 表和 FDP 系数表。启用这些表的独立 CMake 构建用于本地和 [CI 联合回归](#可选编解码表联合回归)。在同一构建目录中以 `-DOOA_MPEGH_FDP=` 关闭系数表并重新编译后，C、Python 与 `ooa capabilities` 都报告 `mpegh_fd_fdp` 不可用。

### AC-4 ASF

四种配置均可追加 `--with-ac4-asf`，为 `libooa` 和 `ooa streams` 启用 [AC-4 Part 1 SIMPLE/ASF 单声道、立体声、5.0、5.1、7.0 和 7.1 解码](formats/ac4.md#simpleasf-解码)。默认关闭。ABI 1.64 起，该选项同时编译 [Part 2 直接对象和 OAMD](formats/ac4-oamd.md)，对应 `ac4_direct_objects`、`ac4_oamd`。从 1.79 起，ASF 还需报告 `ac4_oamd_precision`，支持[扩展精度位置](formats/ac4-oamd.md#扩展精度位置)。从 1.80 起还需报告 `ac4_oamd_zones`，提供[分区属性](formats/ac4-oamd.md#扬声器分区)和独立的点增益计算。1.82 起 ASF 另提供 `ac4_oamd_divergence` 和[水平发散目标增益](formats/ac4-scene.md#水平发散)。读取器交付增益处理前的 PCM 和所选更新。[扬声器渲染](formats/ac4-scene.md)还需启用 libear 的场景渲染路径。ABI 1.65 起，ASF 另提供 [A-JOC 静态下混](#ac-4-a-joc)。

本地构建 `core` 只需 [KISS FFT 131.2.0 源码包](../third_party/kissfft/pinned.json)和 [ETSI TS 103 190-1 V1.4.1 电子附件 ZIP](../third_party/etsi/ac4-asf-pinned.json)。将两份材料保留在本机，使用前核对[附件声明](../third_party/etsi/README.md#ts-103-190-1-的-ac-4-asf-码表)。已启用 ACE 或 JOC 时，ASF 复用同一个双精度 KISS FFT 前缀。

```sh
python3 -B tools/build_sdk.py build --config core --with-ac4-asf \
  --materials /path/to/materials --materials /path/to/standards \
  --cache /tmp/ooa-asf/cache --build /tmp/ooa-asf/build --install /tmp/ooa-asf/install
```

`materials --with-ac4-asf` 在完整材料清单中追加 `etsi-ac4-asf`。构建按 SHA-256 匹配 ZIP，[提取器](../tools/extract_ac4_asf.py)校验包内源码和生成头，`etsi-ac4-asf-tables` 缓存可跨变体复用。构建入口把表目录和本地 ZIP 分别传给 `OOA_AC4_ASF_TABLES_DIR` 与 `OOA_AC4_ASF_ARCHIVE`，供解码器编译和逐码字对照使用。

ABI 1.61 起，宿主查询 `OOA_CAP_AC4_ASF`。1.62 起，接收 5.0 和 5.1 时另查 `OOA_CAP_AC4_ASF_MULTICHANNEL`，并按[宿主接口](HOST_API.md#ac-4-的-c-接口)设置创建标志。1.63 起，接收 7.0 或 7.1 时查询 `OOA_CAP_AC4_ASF_SEVEN_CHANNELS`。安装测试核对 `features.ac4_asf`、`features.ac4_asf_multichannel` 和 `features.ac4_asf_seven_channels`，并用 [C11 宿主](../tests/ac4_host.c)和 [Python 封装](../tests/ac4_host.py)读取访问单元和同步帧。SDK 的 `share/OpenObjectAudio/licenses/manifest.json` 以 `ac4-asf` 记录表来源和摘要。打包与验包核对能力、材料、表来源、KISS FFT 许可和摘要。ZIP、包内 C 源文件与生成头仅供本地构建使用，打包工具按摘要拒绝包含上述文件的 SDK。

### AC-4 A-JOC

四种配置均可构建 [A-JOC 读取器](formats/ac4-ajoc.md)。宿主按[所需输出](HOST_API.md#ac-4-的-c-接口)查询能力，在创建时从下表选择一种模式。`--with-ac4-ajoc` 包含 `--with-ac4-asf` 的全部能力。

| 构建选项 | AC-4 能力 | 创建标志 | 输出 |
| --- | --- | --- | --- |
| `--with-ac4-asf` | `ac4_ajoc_core`（1.65） | `OOA_AC4_AJOC_CORE` | 静态 5.0 或 5.1 下混 |
| `--with-ac4-asf` | `ac4_direct_slots`（1.109） | `OOA_AC4_DIRECT_OBJECTS \| OOA_AC4_BIND_OAMD \| OOA_AC4_DIRECT_BIND_SLOTS` | [直接信号](formats/ac4.md#多子流直接对象)的声床、ISF 和动态身份 |
| `--with-ac4-ajoc` | `ac4_ajoc_objects`（1.65） | `OOA_AC4_AJOC_OBJECTS` | 从静态 5.0 下混按干声矩阵重构的对象信号与 OAMD 更新 |
| `--with-ac4-ajoc` | `ac4_ajoc_wet`（1.66） | `OOA_AC4_AJOC_WET` | 从静态 5.0 或 5.1 下混按干湿声矩阵重构的对象信号与 OAMD 更新 |
| `--with-ac4-ajoc` | `ac4_ajoc_adaptive`（1.72） | `OOA_AC4_AJOC_ADAPTIVE` | 从自适应下混按干湿声矩阵重构的对象信号与 OAMD 更新 |
| `--with-ac4-ajoc` | `ac4_direct_qmf`（1.75） | `OOA_AC4_DIRECT_OBJECTS \| OOA_AC4_DIRECT_QMF` | [直接对象 QMF 时钟](formats/ac4.md#直接对象的-qmf-时钟) |
| `--with-ac4-ajoc` | `ac4_ajoc_adaptive_core`（1.73） | `OOA_AC4_AJOC_ADAPTIVE_CORE` | [下混对象](formats/ac4-ajoc.md#自适应-core)与第一段 OAMD 更新 |
| `--with-ac4-ajoc` | `ac4_ajoc_slots`（1.109） | 对对象模式追加 `OOA_AC4_AJOC_BIND_SLOTS` | [床、ISF、动态与独立 LFE 的身份](formats/ac4-ajoc.md#信号身份) |

ABI 1.112 起，`--with-ac4-asf` 和 `--with-ac4-ajoc` 构建都提供 `ac4_distributed_beds`。宿主以零标志查询 `OOA_CAP_AC4_DISTRIBUTED_BEDS`。读取分布声床时，在直接对象或 A-JOC 的信号身份绑定选项上追加 `OOA_AC4_ALLOW_DISTRIBUTED_BEDS`，通过 `ooa_ac4_block.distribute_bed_channels` 读取所选声床的声明。AC-4 渲染限每个逻辑声道对应一个成员的具名扬声器预设。打包和验包按 SDK 的 ABI 检查此项，沿用原有 ASF 表和许可材料。

自适应模式接收 1–16 路全频下混，最多重构 17 个全频信号，可另带 1 路独立 LFE。C 宿主以零标志查询 `OOA_CAP_AC4_AJOC_ADAPTIVE`。Python 读取器使用 `ac4_reader(ajoc="adaptive")`，文件工具使用 `ooa streams decode ac4-ajoc-adaptive`。

ABI 1.86 起，`--with-ac4-asf` 提供 [`ac4_playback`](HOST_API.md#ac-4-多节目切换)，同一会话内不同节目的输出模式分别受构建能力约束。

ABI 1.88 起，`--with-ac4-asf` 增加 `ac4_grouped_channels`。C 宿主查询 `OOA_CAP_AC4_GROUPED_CHANNELS`，在声道输出模式上追加 `OOA_AC4_GROUPED_CHANNELS`，即可接收[版本 2 单组声道节目](formats/ac4.md#part-2-声道组)。分片输入另需 `OOA_AC4_HFR`。

ABI 1.89 起，`--with-ac4-asf` 提供 `ac4_embedded`。使用[内嵌呈现](formats/ac4.md#内嵌呈现)时同时查询相应输出模式。A-JOC 对象重构仍需 A-JOC 构建。

ABI 1.90 起，`--with-ac4-asf` 提供 `ac4_oamd_width` 和 [AC-4 对象增益计算](formats/ac4-scene.md#对象宽度)。ABI 1.91 同时提供 `ac4_oamd_anchors`、屏幕缩放增益和原始距离系数。ABI 1.102 提供 `ac4_direct_lfe`，ABI 1.103 提供 `ac4_direct_substreams`。Python 的 `render_objects` 还需要可用的场景渲染器。

ABI 1.85 起，`--with-ac4-asf` 同时提供 `ac4_presentation`。可用 [C 读取器](HOST_API.md#ac-4-呈现选择)、[Python](PYTHON.md#ac-4-呈现选择)或码流工具按 ID 或序号提取一条本地节目。选择 A-JOC 自适应下混或重构对象仍需 `--with-ac4-ajoc`。

ABI 1.84 起，`--with-ac4-asf` 提供 `ac4_hfr`，覆盖直接对象与静态 A-JOC Core 的[分片解码](formats/ac4.md#分片对象解码)。`--with-ac4-ajoc` 另启用直接对象 QMF、自适应 Core 和 Full 的分片解码。C 宿主查询 `OOA_CAP_AC4_HFR`，创建时追加 `OOA_AC4_HFR`。

ABI 1.83 起，`--with-ac4-ajoc` 同时提供 `ac4_ajoc_group_timing`，支持[独立 OAMD 子流的组时序](formats/ac4-oamd.md#a-joc-组时序)。

自适应 Core 采用 QMF 分析与合成，直接支持全部帧率索引 0–13。选择 Full 并单独使用任一重构模式标志时，C 读取器接收帧率索引 13。ABI 1.68 起，`--with-ac4-ajoc` 同时提供 `ac4_ajoc_rates`。要接收索引 0–12 的 48 kHz 输出，C 宿主以零标志查询 `OOA_CAP_AC4_AJOC_RATES`，创建时将 `OOA_AC4_AJOC_RATES` 与所选对象模式标志按位或。Python 封装和 `ooa streams` 在能力可用时自动启用。静态下混沿用 `OOA_AC4_AJOC_CORE`。

`core --with-ac4-ajoc` 需要 KISS FFT、[两份 ETSI 电子附件和 Part 1 V1.4.1 PDF](../third_party/etsi/README.md#ts-103-190-的-ac-4-a-joc-码表与-qmf-窗)。将 Poppler 的 `pdftotext` 加入 `PATH`。从 1.65 升级时可复用两个 ZIP，Part 1 取自 ASF 的 `etsi-ac4-asf`，Part 2 取自 ISF 的 `etsi-isf`。该配置保持 `OOA_BUILD_JOC_SIGNAL=OFF`，只编译 ASF 和 A-JOC 所需的表。

```sh
python3 -B tools/build_sdk.py build --config core --with-ac4-ajoc \
  --materials /path/to/materials --materials /path/to/standards \
  --cache /tmp/ooa-ajoc/cache --build /tmp/ooa-ajoc/build --install /tmp/ooa-ajoc/install
```

`materials --with-ac4-ajoc` 在两个 ZIP 和 `etsi-ac4-ajoc-pdf` 的 `needed_by` 中列出 `etsi-ac4-ajoc-tables`。构建按[固定摘要](../third_party/etsi/ac4-ajoc-pinned.json)匹配 PDF，通过 `--part1-pdf` 传给[提取器](../tools/extract_ac4_ajoc.py)。生成的 QMF 窗、干湿矩阵码表和去相关滤波器系数由 Release 与 sanitize 共享缓存。

直接配置 CMake 时在 ASF 的参数之外增加 `OOA_AC4_AJOC_TABLES_DIR`。逐表对照使用 `OOA_AC4_ASF_ARCHIVE`、`OOA_ETSI_ISF_ARCHIVE` 和 `OOA_AC4_AJOC_PDF`，分别指向 Part 1 ZIP、Part 2 ZIP 和 Part 1 PDF。安装测试启用 `OOA_EXPECT_AC4_ASF` 和 `OOA_EXPECT_AC4_AJOC`。只选 ASF 时将后者设为 `OFF`。

安装清单的 `ac4-ajoc` 项来自 `ooa-ac4-ajoc.json`。打包与验包核对对象重构能力、两个 ZIP 的摘要和共享来源。ABI 1.66 起，湿声能力还要求 `part1_pdf.archive_sha256` 与构建材料记录一致。启用对象重构的 SDK 从 ABI 1.68 起须列出 `ac4_ajoc_rates`，从 1.72 起须列出 `ac4_ajoc_adaptive`，从 1.73 起须列出 `ac4_ajoc_adaptive_core`，从 1.75 起须列出 `ac4_direct_qmf`。这些选项沿用湿声模式的材料记录。原始附件、PDF、包内 C 文件和生成头仅供本地构建使用，打包工具按摘要拒绝包含上述文件的 SDK。只启用 ASF 时，`ac4_ajoc_core` 使用 `ac4-asf` 的来源记录。

### 可选编解码表联合回归

[Linux Full 工作流](../.github/workflows/full-linux.yml)的 `Extended codecs` 任务随代码 PR、`main` 代码变更或手动触发运行。在同一次 Release 构建中，[`check_extended.sh`](../packaging/check_extended.sh) 先用 `prepare --config full --with-ac4-ajoc --with-dts-ace` 准备含 ASF 的依赖，再在 CMake 的 `-C` 参数后启用 FDP、HOA 方向节点、Huffman 和向量码本。下载脚本按来源文件的 SHA-256 复用材料，Huffman 和向量码本共用一个 ROM。

合成码流覆盖 AC-4 声床和对象重构、DTS ACE 解码与容器读取、MPEG-H 频域及空间预测和文件渲染。安装目录迁移后，独立 CMake 工程和 Python 宿主加载安装的库，使用原表对照 HOA 预测与码本的 PCM。脚本按 CTest 的 JUnit 结果逐项核对必测项。

任务只恢复常规 Release 的依赖缓存。原件、生成表和安装树留在本次 runner，联合配置仅供验证。标准 SDK 沿用原有构建与打包选项。在 Linux 或 macOS 上复现时，先核对 [ETSI](../third_party/etsi/README.md)、[FDP](../third_party/mpegh-fdp/README.md) 和 [HOA](../third_party/mpegh-hoa/README.md) 材料的使用条件，在仓库根目录运行以下命令。工作目录容纳全部下载、构建、安装和测试结果。

```sh
work=$(mktemp -d)
CMAKE_GENERATOR="Unix Makefiles" bash packaging/check_extended.sh "$work"
```

### 原生 DTS 可选配置的回归

标准 SDK 任务使用默认的 DTS 构建选项，`ooa.dts_exss_chain` 等测试只在启用对应表时注册。[`tools/dts_native_check.py`](../tools/dts_native_check.py) 在本机或手动启动的 CI 中复用 `build_sdk.py`，对三套配置分别构建、测试、安装和消费。此项回归使用 CTest 3.21 起提供的 JUnit 报告。

| 配置 | 参数 | 验证内容 |
| --- | --- | --- |
| `dts-core` | `--with-dts-core` | Core、XCh、XLL 与 Express 测试通过；VQ、X96、XBR、XXCH、依赖 HRA 的 ExSS 测试与 ACE 测试未注册；宿主与安装测试按无 VQ 的参数运行，验证依赖码本的 ADPCM 帧被拒绝 |
| `dts-vq` | `--with-dts-vq` | 另外运行跨 AU 的 Core 对齐、ExSS 链（含 Python 宿主）、XLL 替换组和逐资产混音；宿主带 `--hra` |
| `dts-ace` | `--with-dts-ace` | ACE 测试和 `--enabled` 的安装测试运行，原生 Core 系列测试未注册 |

三套配置都在 `core` 配置上构建，安装后的 Python 测试核对 `capability_report()` 的 `dts_native_*` 与配置一致。

```sh
bash packaging/fetch_materials.sh /path/to/materials --config core --with-dts-vq --with-dts-ace
python3 -B tools/dts_native_check.py prepare --materials /path/to/materials
python3 -B tools/dts_native_check.py run --materials /path/to/materials \
  --cache /tmp/ooa-dts/cache --build /tmp/ooa-dts/build --install /tmp/ooa-dts/install
```

第一条命令准备两份 ETSI PDF、KISS FFT 源码包和 DTS 测量表。`dts_native_check.py prepare` 按摘要核对材料，列出状态、文件名和来源。自行准备材料时，可复用已有测量表，也可在缺表时给 `prepare` 追加 `--dcadec-archive FILE` 或 `--ffmpeg PATH` 在本地测量。`run` 仅读本地材料，材料目录应位于源码、构建、安装和缓存目录之外。`--profile` 可重复指定，默认运行全部三套配置。

Linux 上 `--offline auto` 使用 `unshare` 建立非特权用户命名空间和网络命名空间，系统限制该操作时会在摘要中标明未隔离。macOS 和 Windows 的默认模式也会记录未隔离。`--offline require` 在无法新建命名空间时退出。`--offline inherited` 适用于外部已创建网络命名空间的 Linux 任务，工具会检查网络接口仅有回环设备。`--offline off` 显式关闭隔离。

结果写入 `BUILD/dts-native-check.json`，每套配置列出参数、网络隔离方式、构建树与安装消费工程的必测项结果、unittest 跳过数和注册问题。每个必测 CTest 都须实际通过。Python 套件内部的可选用例跳过数单独统计。

| 退出码 | 状态 | 含义 |
| --- | --- | --- |
| 0 | `ok` | 全部通过 |
| 3 | `missing_materials` | 材料目录中没有符合摘要的文件 |
| 4 | `digest_mismatch` | 有文件使用了固定的下载名，但摘要不符 |
| 5 | `unregistered` | 必需测试未注册、不应出现的测试被注册，或宿主测试的参数属于其他配置 |
| 1 | `failed` | 构建或测试失败，或已注册的必测项缺少结果、被禁用或跳过 |
| 2 | — | 参数错误、材料目录位置错误或无法离线 |

[`dts-native.yml`](../.github/workflows/dts-native.yml) 只能手动启动。它在 `ubuntu-24.04` 上安装 Poppler，按上述流程准备材料。工作流用 `sudo unshare --net` 为构建进程创建独立网络命名空间，随即通过 `setpriv` 切回 runner 身份，以 `--offline inherited` 运行三套配置。系统的 AppArmor 用户命名空间策略保持原样。

### macOS 完整配置

[macOS 完整 SDK 工作流](../.github/workflows/full-macos.yml)使用 `macos-26` arm64 runner、Apple Clang 与 Unix Makefiles 构建 Release，设置 `MACOSX_DEPLOYMENT_TARGET=14.0`。工作流检查已安装 CLI 以及核心、文件、ADM、IAMF 和传输动态库的 Mach-O 最低版本，构建缓存按部署目标隔离。ADM 数字解析使用固定 Boost 中的 fast_float 实现。部署目标检查与 macOS 14 实机运行分别验收。它从固定来源取得归档并核对 SHA-256，运行 CTest 与迁移后的独立 SDK 消费测试，另记录长流资源观测和重跑时的依赖缓存复用。

本地需要 Xcode 或 Xcode Command Line Tools、CMake 3.28 以上、Python 3.11 以上。先准备并核对下文的固定材料，再运行：

```sh
MACOSX_DEPLOYMENT_TARGET=14.0 CMAKE_GENERATOR='Unix Makefiles' python3 tools/build_sdk.py build --config full --variant release \
  --materials /path/to/materials --cache /tmp/ooa-sdk/cache \
  --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install --jobs 3
```

### Windows 完整配置

Windows x64 使用 MSVC 构建，完整配置支持 `--variant release`。常规构建需要以下工具。

- MSVC 编译环境。在 x64 Native Tools 命令行中运行，或先执行 Visual Studio 的 `vcvars64.bat`。
- [libear](../tools/build_libear.py) 等配方使用 `patch`。可运行 `C:\msys64\usr\bin\pacman -S patch diffutils`，将 `C:\msys64\usr\bin` 追加到 `PATH` 末尾。
- Python 3.11 以上与 CMake 3.28 以上。
- Poppler 的 `pdftotext` 用于读取标准表。可用 MSYS2 的 `mingw-w64-ucrt-x86_64-poppler`，将 UCRT64 的 `bin` 目录追加到 `PATH`。

CLI 用的 Boost 以 `bootstrap.bat` 与 MSVC 工具集构建 64 位静态库（`--layout=system`，关闭自动链接）。libear 配方把 `-DEIGEN_MPL2_ONLY` 放在 `CMAKE_CXX_FLAGS_INIT`，保留 MSVC 默认的 `/EHsc /GR`。仅在启用 [IAMF 参考编解码器](../third_party/ffmpeg/README.md#参考编解码器)时，额外准备 MSYS2 的 `sh`、`make` 与 LLVM 的 `llvm-objcopy`。

```bat
call "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
set PATH=%PATH%;C:\msys64\usr\bin;C:\msys64\ucrt64\bin
python tools\build_sdk.py build --config full --variant release --materials D:\ooa-materials ^
  --cache D:\ooa-cache --build D:\ooa-build --install D:\ooa-sdk --jobs 8
```

Sanitizer 变体与 Debug 配置不在 Windows 完整配置的支持范围内（MSVC Debug 的情况见[验证记录](VALIDATION.md#windows-默认核心)）。

## IAMF 与 OAR

Full 默认包含 IAMF 与 OAR。`core`、`adm-read` 和 `read` 通过 `--with-iamf` 启用。下面的 Core 配置使用 libiamf、liboar、libopus、libFLAC、KISS FFT 及 OAR 构建依赖。原始 OBU 和普通、分片 MP4 通过 [IAMF 宿主接口](HOST_API.md#iamfoar-的-c-接口)读取。

```sh
bash packaging/fetch_materials.sh ../iamf-materials --config core --with-iamf
python3 -B tools/build_sdk.py build --config core --with-iamf \
    --materials ../iamf-materials --cache ../ooa-cache \
    --build ../iamf-build --install ../iamf-install
```

[私有配方](../third_party/iamf/README.md)以 `OOA_NATIVE_AAC=ON` 将 AAC-LC 的多流入口交给 OOA。顶层工程使用 `OOA_IAMF_PREFIX`、`OOA_OAR_PREFIX` 和 `OOA_KISSFFT_PREFIX`。安装清单的 `iamf.codecs` 含 `mp4a`，`iamf.aac_backend` 为 `ooa`。`AAC_LC` 记录频谱码本，`MPEGH_AAC` 记录共用的比例因子表。MPEG-H 解码能力单独查询 `mpegh_fd`。

### 可选的 IAMF 对照测试

在 `full` 或显式启用 `--with-iamf` 的配置上，为 `materials` 和 `build` 同时加上 `--with-codec-reference`，即可比较同一批 Opus 与 AAC 包的解码结果。下载脚本将该选项传给 `materials`。仅 [`ooa.iamf_opus_reference` 和 `ooa.iamf_aac`](../third_party/ffmpeg/README.md#参考编解码器) 链接 FFmpeg 9.0.2 测试库。`prepare` 只生成生产依赖的初始缓存，安装后的 IAMF 解码能力保持一致。

下例在 Core 上运行含两项对照的完整测试。[手动对照工作流](../.github/workflows/codec-reference.yml)使用同一配置，给 `build` 追加 `--skip-tests` 后用 CTest 分别运行这两项，覆盖 Linux、macOS 和 Windows 的 Release 及 Linux 的 ASan/UBSan。常规 Full 回归保留 Opus 与原生 AAC-LC 测试，省去 FFmpeg 对照。

```sh
bash packaging/fetch_materials.sh ../ooa-ref-materials --config core --with-iamf --with-codec-reference
python3 -B tools/build_sdk.py build --config core --with-iamf --with-codec-reference \
    --materials ../ooa-ref-materials --cache ../ooa-cache \
    --build ../ooa-ref-build --install ../ooa-ref-install
```

## 原生文件读取

CLI 和 [`libooa_io`](FILE_IO.md) 通过同一[容器读取器](../src/container/reader.cpp)建立音轨和包索引，按文件位置提取压缩数据。各入口的解码与播放范围见[支持矩阵](SUPPORT.md#载体与节目)。以下示例使用 Core 的 `stream-tools`。先按[安装步骤](#原生-ac-3--e-ac-3)构建并安装组件，再将安装目录的 `bin` 加入 `PATH`。

```sh
ooa tracks movie.mkv
ooa extract movie.mkv --stream 1 -o audio.thd
ooa truehd decode --stream 1 --presentation 3 movie.mkv pcm.s24le
ooa decode concert.mp4 --stream 0 --base -o bed.wav
```

- `tracks` 每条音轨输出一行 JSON。用 `stream` 选轨，编号从 0 开始，包含视频等轨道占用的序号。多个匹配项需要显式选轨。`declared_channels` 是封装声明值，PCM 声道排列以解码结果为准。
- `extract` 支持 AC-3、E-AC-3、TrueHD 和 DTS，逐包恢复头部并按原顺序写入新文件。提取保留预卷和尾部，播放时的编辑列表、CodecDelay 和 DiscardPadding 留在原容器中。Full 也提供此命令。
- TrueHD 支持直接探测、解码和跳转，带渲染器的构建还可直接渲染。普通和分片 MP4 均可[跨样本重组 AU](formats/truehd.md#文件工具与容器)。每个样本须有正时长。含 AU 起点的样本可与后续纯续片分摊时长。分片 MP4 按各轨首个 `tfdt` 建立原点，同轨时间戳须连续，后续 `trun` 需显式数据偏移。Matroska 头部剥离支持顺序读取和跳转。
- 最后一条命令需要原生 E-AC-3。MP4 使用编辑列表和媒体时钟裁剪。Matroska 支持 Xiph、EBML 和固定长度分帧，含 DiscardPadding 的轨道先按同步帧计算每块的 PCM 范围，再对整个 Block 裁剪一次。
- Full 和 Read 默认安装文件库与 CLI。文件接口的 C 和 Python 入口按同一全局流号选轨。Full 的文件游标支持 MOV/MP4 中的 E-AC-3/JOC 和 TrueHD。`--without-io` 仅省去文件库，文件命令仍可用。

## 原生 AC-3 / E-AC-3

在 macOS 或 Linux 的仓库根目录执行下列命令。第一步取得七个固定来源的材料。后续步骤只读取本地目录。普通 Core SDK 安装包含库、开发文件和 Python 绑定，最后的组件安装增加 `ooa` 命令和传输库。

```sh
bash packaging/fetch_materials.sh ../ooa-native-materials --config core --native-eac3
python3 -B tools/build_sdk.py build --config core --native-eac3 \
    --materials ../ooa-native-materials --cache ../ooa-cache \
    --build ../ooa-native-build --install ../ooa-native-install
prefix="$PWD/../ooa-native-install/core-release"
cmake --install ../ooa-native-build/core-release --config Release --component stream-tools --prefix "$prefix"
"$prefix/bin/ooa" decode tests/c_api_mono.ac3 --base -o mono.wav
"$prefix/bin/ooa" decode tests/c_api_room.ec3 --scene -o scene.wav
"$prefix/bin/ooa" render tests/c_api_room.ec3 --target 7.1.4 -o room.wav
```

- `--base` 写兼容声道，`--scene` 按信号顺序写重构 PCM，`render` 按目标布局写扬声器信号。`--programme 0..7` 选择独立节目。原生命令每次写一个恒定采样率和布局的文件。输出存在时需显式指定 `--overwrite`。
- 需要 AHT 矢量量化时，将下载与构建命令的 `--native-eac3` 换成 `--with-eac3-aht`，另需 `pdftotext`。提取器从固定版本的 ETSI TS 102 366 PDF 生成本地头文件并验证摘要。分发前按[标准表说明](../third_party/etsi/NOTICE.md)核对具体条件。
- 直接配置 CMake 时，设置 `-DOOA_EAC3_NATIVE=ON` 和 `OOA_KISSFFT_PREFIX` 即可解码基础声道。JOC 和扬声器渲染分别需要 `OOA_ETSI_TABLES_DIR`、`OOA_LIBEAR_PREFIX`，ISF 另需 `OOA_ETSI_ISF_TABLES_DIR`。可选 `OOA_EAC3_AHT_TABLES_DIR` 指向 [AHT 表提取工具](../tools/extract_eac3_aht.py)的输出目录。
- `full` 和 `read` 默认启用 `--with-eac3-aht` 和 `--with-dts-vq`。安装清单 `share/OpenObjectAudio/licenses/manifest.json` 的 `EAC3` 为 `native`。安装文件库时，`OpenObjectAudioIO.backend` 也为 `native`。`eac3-aht` 和 `dts-core` 记录输入与测量摘要。
- [原生解码范围](formats/eac3-joc.md#原生-pcm-后端)与[独立 PCM 对照](formats/eac3-joc.md#原生-pcm-验证)按输入分别记录。

## 外部材料

材料由调用方提供。归档按 SHA-256 识别，文件名不限。入口每次运行都会计算材料目录中每个文件的摘要，因此该目录宜只存放材料。`materials` 列出所需材料、来源地址、固定摘要和用途。下例检查完整配置，其他配置可追加 `--config read`、`--config adm-read` 或 `--config core`。启用可选解码器时，检查与构建传入相同的 `--with-*` 参数。缺项时退出码为 3。若缺项对应的固定下载名下有摘要不符的文件，退出码为 4。

```sh
python3 tools/build_sdk.py materials --check /path/to/materials
```

需要从上游取得默认 `full` 的归档时，在仓库根目录运行 `bash packaging/fetch_materials.sh /path/to/materials`。[下载脚本](../packaging/fetch_materials.sh)读取同一份清单，用 curl 和 Git 获取源文件，经 `sha256sum` 或 `shasum` 校验。目录内已有按摘要命名的归档会先校验再复用。`prepare` 和 `build` 均从本地目录读取材料。

| 材料 | 固定版本与来源记录 |
| --- | --- |
| KISS FFT 131.2.0 | [kissfft/pinned.json](../third_party/kissfft/pinned.json) |
| libear、Eigen、xsimd、Boost 1.92.0 | [libear/pinned.json](../third_party/libear/pinned.json) |
| libadm 0.14.0、Expat 2.11.0 | [adm/pinned.json](../third_party/adm/pinned.json) |
| libbw64 0.10.0 | [bw64/pinned.json](../third_party/bw64/pinned.json) |
| zlib 1.4 | [zlib/pinned.json](../third_party/zlib/pinned.json) |
| libmysofa 1.3.5（仅 `full --with-mysofa`） | [mysofa/pinned.json](../third_party/mysofa/pinned.json) |
| ETSI TS 103 420 V1.2.1 与 TS 103 190-2 V1.2.1 电子附件 | [JOC 与 ISF 表](../third_party/etsi/README.md) |
| ETSI TS 102 366 V1.4.1、TS 102 114 V1.6.1 PDF | [AHT 矢量表](../third_party/etsi/eac3-aht-pinned.json)和 [DTS Core 表](../third_party/etsi/dts-pinned.json) |
| DTS 测量文件 | [`core-vq.bin`](#adpcm高频-vq-和-xll-低频参考)，按固定摘要复用。材料清单的 `measurement_source` 指定缺表时使用的 [dcadec 源码包](../third_party/etsi/dts-pinned.json) |
| liboar（a7a5cc8）、Abseil 20250512.1、GoogleTest 1.17.0、PFFFT（0aec032） | [oar/pinned.json](../third_party/oar/pinned.json)；Eigen 沿用 libear 的固定归档 |
| libiamf 2.0.1 的 `code/` 目录、libopus 1.5.2、libFLAC 1.5.0 | [iamf/pinned.json](../third_party/iamf/pinned.json) |

PFFFT 与 libiamf 的构建材料为固定提交的 `git archive` 普通 tar，按 LF 换行写出。`materials` 输出的 `git` 字段给出仓库、提交、目录前缀和路径。macOS 工作流用部分克隆和稀疏检出生成 libiamf 的 `code/` 归档，再核对固定摘要。libiamf 完整标签树约含 5 GB 一致性测试素材。

缺少材料时，入口仍构建材料齐全且依赖已就绪的组件，然后逐项列出缺失材料的名称、地址和摘要，按上述退出码结束，保留已有的 libooa 安装。

## 使用

`--cache`、`--build` 和 `--install` 指向源码树之外的独立目录。第一条命令使用默认的 `full` 配置和 Release 变体。第二条命令构建精简的 `core` SDK。

```sh
python3 tools/build_sdk.py build --materials /path/to/materials \
  --cache /tmp/ooa-sdk/cache --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install --jobs 8

python3 tools/build_sdk.py build --config core \
  --cache /tmp/ooa-sdk/cache --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install
```

产物位置：

- `CACHE/<组件>/<身份>/prefix` 是依赖前缀，CMake 通过对应的 `OOA_*_PREFIX` 或 `OOA_ETSI_*_DIR` 使用。上一级目录保存 `ooa-sdk.log` 与完成记录 `ooa-sdk-component.json`。libadm 配方以 libear 前缀提供 Boost 头文件与许可。libiamf 配方应用固定的观察回调补丁后编译到 liboar 前缀上，两者共用同一份 OAR，同时构建 libopus。libooa 以 `OOA_OAR_PREFIX`、`OOA_IAMF_PREFIX` 构建 IAMF 适配器。可选的 `opus-reference` 组件仅用于 [IAMF 对照测试](#可选的-iamf-对照测试)。
- `BUILD/<配置>-<变体>`：libooa 构建树、构建树身份记录 `ooa-sdk-tree.json`，以及本次运行的报告 `ooa-sdk-build.json`。
- `INSTALL/<配置>-<变体>`：安装好的 SDK。安装先写入同级私有目录，迁移到带空格的路径后运行消费测试，全部通过才替换同名旧 SDK；失败时删除未发布的副本与消费端构建树，原有 SDK 保持不变。

每次安装运行[通用 C11、ctypes 与 Python 消费测试](../tests/installed/README.md)，含以冻结头文件编译的旧宿主。随后运行 [ABI 1.4 发布时的全部 C 宿主](../tests/abi/1.4/clients/README.md)，按当前配置启用解码、渲染、ADM 与 IAMF 宿主和示例。

Python 消费测试按[各配置声明的能力](../tools/build_sdk.py)核对安装库。四种配置均提供 TrueHD 解码和 DTS-UHD XLL 对象读取。CLI 可用时还与 `ooa capabilities` 逐字段比较。ACE 的独立开关由 C11 宿主通过带标志的能力查询验证。带 CLI 的构建可通过 `ooa_cli_fixture` 生成额外的多节目输入。

启用相应模块时，安装流程还运行 [ADM C++](../tests/installed_adm/README.md)、[ADM C11](../tests/installed_adm_c/README.md)、[IAMF/OAR C++](../tests/installed_iamf/README.md)及 [IAMF/OAR C11](../tests/installed_iamf_c/README.md) 消费测试。素材生成使用构建树中的程序，独立 C11 工程链接迁移后的 `OOA::ooa`。`--skip-tests` 只跳过构建树中的 CTest，安装消费测试始终执行。

### 为独立 CMake 构建准备依赖

[Homebrew 与 Debian 配方](DISTRIBUTION.md)通过 `prepare` 生成 CMake 初始缓存。自定义安装布局可以使用相同的入口。它使用与 `build` 相同的材料选择和 Release 依赖缓存，省略测试专用的 `opus-reference`。`--cache` 指向源码树之外，`--output` 指向依赖缓存之外。初始缓存包含本机路径，构建期间保留材料和依赖前缀。

```sh
python3 -B tools/build_sdk.py prepare --materials /path/to/materials \
  --cache /tmp/ooa-sdk/cache --output /tmp/ooa-sdk/full.cmake
cmake -S . -B /tmp/ooa-sdk/cmake-build -C /tmp/ooa-sdk/full.cmake \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build /tmp/ooa-sdk/cmake-build --config Release --parallel
cmake --install /tmp/ooa-sdk/cmake-build --config Release --prefix /tmp/ooa-sdk/cmake-install
```

`prepare --config core` 同样适用，基础配置可省略材料目录。CMake 的构建、测试和安装由调用方控制。如需使用 `package`，通过上节的 `build` 生成 `ooa-sdk-build.json` 和安装消费记录。

用 `prepare --require-reuse` 验证已有依赖。默认检查 Release，加 `--variant sanitize` 检查插桩构建。所选配置需要至少一个依赖前缀。所有前缀的构建身份和文件摘要匹配后才写入 `--output`。缺失或损坏时保留缓存原状。CI 用此方式复查依赖，保留首次构建的安装目录、测试结果和消费记录。

## 缓存身份

每个依赖组件的身份是以下内容的 SHA-256：

- 组件使用的归档摘要，以及所依赖组件的身份（libadm 依赖 libear，libiamf 依赖 liboar）。
- 对结果有影响的仓库文件内容，包括构建脚本与 CMake 配方、依赖补丁、表提取工具、固定版本记录与 NOTICE。libear 的补丁列表取自其 `pinned.json`。
- 步骤模板（不含路径与并行度）；
- 影响产物或目标平台的环境：`CC`、`CXX`、`CPPFLAGS`、`CFLAGS`、`CXXFLAGS`、`LDFLAGS`、`AR`、`RANLIB`、`MACOSX_DEPLOYMENT_TARGET`、`SDKROOT`、`DEVELOPER_DIR`、`CMAKE_OSX_ARCHITECTURES`、`CMAKE_TOOLCHAIN_FILE`、`CMAKE_GENERATOR`、`CMAKE_GENERATOR_INSTANCE`、`CMAKE_GENERATOR_PLATFORM`、`CMAKE_GENERATOR_TOOLSET`，MSVC 读取的 `CL`、`_CL_`、`LINK`、`_LINK_` 与 `INCLUDE`、`LIB`、`LIBPATH`，以及 `CMAKE_TOOLCHAIN_FILE` 所指文件内容的 SHA-256（路径不变、原地修改其中的编译参数也会选中新身份；该文件再包含的文件不跟踪）；
- 系统与架构、C 库版本、Python 版本，`cc`、`c++`、`gcc`、`g++`、`clang`、`clang++`、`cmake`、`make`、`ninja`、`patch`、`git`、`sh` 的实际路径与版本输出（按 `PATH` 解析，与各步骤找到的相同），Windows 上另有 MSVC 的 `cl`、`link`、`lib` 的路径、版本横幅与可执行文件的 SHA-256，以及 macOS 上的开发者目录、SDK 路径与版本；
- CMake 实际选中的工具：入口在同一环境中以配方相同的方式（不指定生成器）配置一个 C/C++ 探针工程，记录生成器及其实例、平台与工具集，C 与 C++ 编译器的路径、版本与 SHA-256，链接器与归档器的路径与 SHA-256。Visual Studio 生成器自行选择实例与工具集，所用的 `cl` 不一定是 `PATH` 中的那个，换实例或升级工具集都会选中新身份；
- Windows 上可选的 `opus-reference` 配方从 `PATH` 中第一个同时包含 `sh` 与 `make` 的目录选择这两项工具。缓存记录路径、版本和 SHA-256，另记录 `llvm-objcopy` 及 MSYS2 运行库 `msys-2.0.dll` 的身份。

只含数据或头文件的组件（ETSI 表、libbw64）仍包含工具链信息，但不区分 Release 与 sanitizer 变体，也不随编译参数变化。

组件先在 `CACHE/<组件>/.build-*` 新目录中构建，满足底层脚本对空目录的要求；目录建立后立即写入标记 `ooa-sdk-work.json`（工具名、组件与身份键）。步骤成功后，入口记录前缀内每个文件的摘要，再整体改名为身份目录。复用时同时核对身份记录和全部文件摘要；记录缺失、身份不同或文件被改动的目录会被丢弃并重建。失败的构建保留在 `.build-*` 目录中供排查，从不被复用；重跑会使用新的目录，已经完成的其他组件与配置保持不变。

身份变化后，旧前缀仍留在缓存中供其他配置使用。`prune` 只删除能确认由本入口建立的项：完成记录的组件名与身份键和目录一致的身份目录，以及带标记的未完成 `.build-*` 目录；给定报告引用的前缀保留。缓存中其他工具的文件、组件目录里的普通文件、没有完成记录的目录和没有标记的 `.build-*` 目录都不动，结果分别列为 `kept`、`removed` 与 `untouched`。`--keep` 必须是 `build` 写出的 `ooa-sdk-build.json`；其他文件会在删除前报错。

`core` 省略所有 `--with-*` 选项时组件列表为空。仅保留这份报告会删除全部组件前缀。启用可选解码器后，要保留相应构建的报告。例如 `core --with-ac4-asf` 的报告会保留 KISS FFT 和 ASF 表前缀。下例同时保留两种 `full` 构建的前缀。

```sh
python3 tools/build_sdk.py prune --cache /tmp/ooa-sdk/cache \
  --keep /tmp/ooa-sdk/build/full-release/ooa-sdk-build.json --keep /tmp/ooa-sdk/build/full-sanitize/ooa-sdk-build.json
```

## 目录冲突

发布 SDK 会替换安装目录中的同名配置目录，构建树身份变化时会删除旧树。入口因此在写入任何内容前，按解析后的路径（Windows 上不区分大小写）检查 `BUILD/<配置>-<变体>` 与 `INSTALL/<配置>-<变体>`：两者相同或一个位于另一个之内时报错；缓存目录位于其中任一目录之内时同样报错。原有文件保持不变。

## libooa 构建树

CMake 只在首次配置时从环境读取编译器与编译参数。入口因此为 `BUILD/<配置>-<变体>` 记录构建树身份：变体、配置名、上述环境变量的实际值、工具链文件内容摘要与工具链信息。身份与记录相同时增量构建；不同或缺少记录的已配置目录会被删除后重新配置，依赖前缀与 libooa 因而始终使用同一组参数。

## 报告

`ooa-sdk-build.json` 记录配置、变体、源码提交及工作树是否有未提交改动、缓存/构建/安装/材料目录、实际使用的材料路径与摘要、目标平台与 CMake 选中的编译器（不含路径）、每个组件的身份键、前缀路径和是否复用、构建树状态（`fresh`、`reused` 或 `reconfigured`）、CMake 配置参数、测试结论、已运行的消费工程、安装位置，以及发布后 SDK 中每个文件的 SHA-256、可执行文件列表与每个符号链接的目标。缺少材料时记录 `missing_materials` 与 `blocked_components`，状态为 `missing_materials`。若材料目录中有使用固定下载名但摘要不符的文件，另记录 `mismatched_materials`，状态为 `digest_mismatch`，退出码为 4。构建后 `build_tests` 记录构建树注册的测试及其命令，`consumer_tests` 按消费工程记录同样内容。加 `--test-results` 后，两个清单还会记录各项的 CTest 执行结果与 Python unittest 跳过数。构建失败时报告仍会写出，状态为 `failed`，并附 `error`。

## 候选包

`package` 将 `build` 生成的 Release SDK 打包，`verify-package` 在新目录中解开并消费它。下例选用默认的 `full`。打包精简版时给 `package` 加上 `--config core`，并将验包命令中的 `-full-` 换成 `-core-`。验包会编译并运行示例，导入 Python 封装，带 CLI 时还会执行 CLI。只验证来源可信的 SDK。

```sh
python3 tools/build_sdk.py package \
  --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install --output /tmp/ooa-sdk/packages
python3 tools/build_sdk.py verify-package \
  /tmp/ooa-sdk/packages/openobjectaudio-*-full-*.tar.gz --work /tmp/ooa-sdk/package-check \
  --forbid "$PWD" --forbid /tmp/ooa-sdk/cache --forbid /tmp/ooa-sdk/build --forbid /tmp/ooa-sdk/install
```

`package` 只接受报告状态为 `ok`、构建树测试已运行且通过（空测试集会令 CTest 失败）且安装位置与参数一致的 Release 构建，并把 SDK 当前内容与报告中发布时的文件摘要逐一比较：构建后被改动、增删的 SDK 会被拒绝，需要重新构建。源码树有未提交改动或不在 Git 中时同样拒绝，`--allow-dirty` 可以放行，此时包名和记录都带 `dirty`。输出目录应位于构建时和打包时的源码树、缓存、构建树、安装目录及材料目录之外。

包名为 `openobjectaudio-<版本>-g<提交前 12 位>-<配置>-<系统>-<架构>`，Linux 与 macOS 默认 `.tar.gz`，Windows 默认 `.zip`（`--format` 可改）。归档内是一个同名顶层目录，内容为发布的 SDK 原样，加上 `share/OpenObjectAudio/package/`：

- `package.json`：版本、C ABI（取自所装 `ooa/ooa.h`）、源码提交与时间、是否有未提交改动、配置与可用模块、平台与编译器、链接进库的依赖版本/许可/归档摘要（即 `licenses/manifest.json`）、主库、CLI、ADM 与 IAMF/OAR C++ SDK 各许可目录内的文件列表、所用材料的 SHA-256、可执行文件列表、符号链接，以及二进制中出现的构建机目录（见下）；
- `SHA256SUMS`：除自身外每个普通文件的 SHA-256；
- `README.md`：校验、在 CMake 工程和 Python 中使用、构建示例工程的说明。

SDK 本身另外安装 `share/OpenObjectAudio/examples`：C 示例工程与 Python 示例，其中 `ooa_c_capabilities` 打印头文件与所装库的 ABI、库版本和各模块是否可用。

包清单使用 schema 2。旧构建报告缺少执行权限记录，需要重新构建。普通文件的执行位应为全开或全关，打包时核对安装树与报告中的可执行文件列表。条目按路径排序，时间统一为源码提交时间，属主为 0，权限归一为 0755/0644（符号链接保留），gzip 头不含文件名和时间。同一 SDK 打包两次得到相同的 SHA-256。归档旁写出 `<包名>.<扩展名>.sha256` 与 `<包名>.json`（`package.json` 加归档名、大小与摘要）。

### 构建路径

Release 构建在编译阶段映射源码、构建目录和依赖前缀，诊断信息保留文件名和相对目录。OpenObjectAudio、ADM、OAR 和 IAMF 的 CMake 工程共用 [OOAReleasePaths.cmake](../third_party/OOAReleasePaths.cmake)，分别探测 C 和 C++ 编译器的选项。macOS 的 Release 链接还会去掉调试映射中的对象文件和静态库路径。

`package` 检查打包工具所在的源码目录，以及报告记录的源码、缓存、构建、安装与材料目录，覆盖原样、正斜杠和 JSON 转义三种写法。文本文件命中时打包失败。二进制命中时，`package` 和 `verify-package --forbid` 在各自的 `build_paths_in_binaries` 里记录文件名和目录类别。Release 工作流通过 [sdk_release_paths.py](../tests/sdk_release_paths.py) 要求两份记录均为空，同时检查材料、核心依赖和文件库依赖中是否误收 FFmpeg。[IAMF 对照工作流](../.github/workflows/codec-reference.yml)的 Release 任务只传入构建报告，用同一脚本确认 FFmpeg 标为 `test_only`，并检查参考静态库中的缓存路径。

### 验包

CI 通过 [sdk_release_paths.py](../tests/sdk_release_paths.py) 核对三份报告。构建与打包报告须具有相同的源码版本、配置、平台、能力和交付材料。验包报告须成功，归档名和 SHA-256 须与打包报告一致。

同一提交的不同构建选项可以得到同名归档。验包从解包目录重新计算安装文件的摘要、符号链接目标和执行位，排除打包时新增的三个文件。工具再用包内 `package.json` 与实际归档名、大小、SHA-256 重建打包报告。两份记录合并为 `{"installed": …, "package": …}`，按键排序并用紧凑 JSON 编码，摘要写入验包报告的 `release_record_sha256`。CI 用构建报告的 `installed` 和归档旁的打包报告独立复算，核对消费过的文件和随包说明。构建目录或解包位置改变时，摘要只取决于这些记录的内容。

验包分为三步。

1. `verify-package` 比对归档与 `.sha256` 后，在工作目录下带空格的新路径解包。逐项核对顶层目录与本机解析的目标路径，仅接收权限为 0755 的目录、权限为 0644 或 0755 的普通文件，以及 tar 内最终指向包内普通文件的相对符号链接。文件名和链接目标均须使用正斜杠分隔的相对路径，禁止父目录分量与盘符，Windows 还会拒绝保留设备名。
2. 对照 `SHA256SUMS` 与 `package.json` 检查文件集合、摘要、执行权限、链接、头文件 ABI、许可索引与依赖清单。每个校验路径只允许出现一次。按 `--forbid` 给出的目录重复路径检查。
3. 在同一台机器的独立工作目录中清除影响编译、链接和模块查找的环境变量（如 `LDFLAGS`、`LD_*`、`DYLD_*`、`CMAKE_PREFIX_PATH`、`PYTHONPATH`），从 `PATH` 等搜索路径移除禁用目录。CMake 关闭包注册表，以解包目录为前缀，构建示例并核对 `OpenObjectAudio_DIR`。Windows 验包关闭示例的 DLL 复制，直接从解包目录的 `bin` 加载。

`ooa_c_capabilities` 和带 CLI 时的 `ooa capabilities --library-path` 根据能力查询函数的地址报告实际模块路径。`python -I -B` 从包内导入封装，核对 `Library.from_prefix` 显式打开的共享库路径。每个消费者的库都必须位于解包目录中，文件摘要须与安装清单记录的 libooa 一致。ABI、库版本与可用模块逐项核对包清单。结果与路径写入工作目录的 `ooa-package-verify.json`。

候选包只在本地和 CI 中生成并验证，仓库不发布、不上传。包中含有按固定版本构建的第三方组件与由 ETSI 附件生成的表；这些内容能否再分发尚未核对，对外发布前需要先确认。

## 验证

`tests/build_sdk_tests.py` 用脚本化组件验证：二次运行复用、归档改名后按内容复用、仓库输入/编译参数/工具链/变体变化后重建、部署目标/SDK/生成器/预处理参数变化后重建、依赖前缀传递及依赖身份变化后重建、不随变体变化的数据共享、失败构建不被复用及重跑、被改动或缺少完成记录的前缀重建、材料按摘要识别。`build` 命令另以模拟的 CMake 端到端运行：分开的构建与安装目录可重复构建安装；构建与安装目录相同、等价、互相包含或缓存位于构建树内时，在写入前报错且原文件保留；原地修改工具链文件后依赖重建、构建树重新配置且新参数生效，下一次无改动运行复用；`prune` 以真实构建报告删除旧前缀与失败构建，保留其他工具的目录、组件目录中的普通文件、无完成记录的目录和无标记的构建目录，以核心配置的空组件报告删除全部前缀而其他文件仍在，非构建报告被拒绝且不删除任何内容；构建树在编译参数或编译器变化后重新配置，未记录身份的已配置目录不被沿用；程序在单配置与多配置布局中都能找到。真实组件表另经检查：每个组件的材料均已固定、仓库输入存在、`{名称_prefix}` 占位符只引用已声明的依赖，git 材料给出提交、目录前缀和路径，普通 tar 材料按内容获得 `.tar` 扩展名。打包另以脚本化的 SDK 与报告验证：同一 SDK 两次打包字节相同，包名、时间、属主、符号链接与 `package.json`、`SHA256SUMS` 内容正确且记录中不含本机路径；测试未运行、报告未完成、缺少发布记录或 SDK 在构建后被改动时拒绝；未提交改动需要 `--allow-dirty` 且包名带 `dirty`；输出目录位于安装、缓存或源码目录内时拒绝；构建目录出现在文本文件中时失败、出现在二进制中时只记录；`verify-package` 发现归档摘要不符或重新打包后内容与 `SHA256SUMS` 不符；解包拒绝越出包目录的成员、绝对或越界的符号链接与设备文件；清理后的环境去掉查找变量与禁用目录中的 `PATH` 条目。另以真实 C 宿主加载两份字节相同的动态库，验证只接受 SDK 目录内的那份。CTest 名称为 `ooa.build_sdk`。实际平台记录见[验证方案](VALIDATION.md#sdk-构建入口)。
