# SDK 构建入口

`tools/build_sdk.py` 串联仓库已有的依赖脚本、第三方 CMake 配方与主 CMake 流程：构建固定依赖，配置并构建 libooa，运行 CTest，安装 SDK，再把安装目录迁移一次并在新位置执行独立消费测试。依赖脚本、补丁、固定版本与收据格式保持不变，本入口只负责编排、缓存与报告。

完整构建和 read 构建中的 `ooa_streams` 与常规 CLI 使用同一个 FFmpeg 9.0.2 前缀，复用 DCA、E-AC-3、AAC 与容器解封装的相应组件。原生 DTS:X 高度处理由 OOA 完成。`OOA_BUILD_STREAMS=OFF` 可在直接配置 CMake 时关闭这些独立模块。默认 SDK 的安装内容保持原有边界，额外组件分别使用 `cmake --install <构建目录> --component stream-tools --prefix <目标目录>` 或 `--component transport` 安装。详见[码流工具](formats/dts.md)与[传输 C 接口](TRANSPORT_API.md)。

## 配置

| 配置 | 内容 |
| --- | --- |
| `--config core` | 默认核心提供 TrueHD 裸流与 DTS-UHD 多呈现 XLL 点对象解码，使用 C++ 标准库 |
| `--config read` | 只含读取器：带文件 I/O 的 FFmpeg 9.0.2、KISS FFT、TS 103 420 的 JOC Huffman 与 QMF 窗、CLI 用 Boost.Program_options/JSON、libadm 与 Expat、libbw64。libear 只为 libadm 配方提供 Boost 头文件，不配置进 libooa。安装产物为能解码 TrueHD、DTS-UHD 点对象、DTS Core/HD、E-AC-3/JOC 和读取 ADM/BW64 而不含任何渲染器的 `libooa` 与 `ooa` CLI |
| `--config adm-read` | 在核心上加入 ADM/BW64 读取。libadm 与 Expat、libbw64。libear 同样只为 libadm 配方提供 Boost 头文件。安装产物为能读取 ADM/BW64、TrueHD 和 DTS-UHD XLL 点对象的 `libooa`，不含 FFmpeg、KISS FFT 与 CLI，验证最小的读取组合 |
| `--config full` | 带文件 I/O 的 FFmpeg 9.0.2、KISS FFT、libear（含 Eigen、xsimd 与 Boost 头文件）、CLI 用 Boost.Program_options/JSON、libadm 与 Expat、libbw64、TS 103 420 的 JOC Huffman 与 QMF 窗、TS 103 190-2 的 ISF 矩阵，以及 IAMF/OAR 工作线的 liboar（含双耳渲染器及其 Abseil、PFFFT、Eigen 依赖）与解码 LPCM、Opus、FLAC 和 AAC-LC 的 libiamf 2.0.1 前缀（含 libopus 1.5.2 与 libFLAC 1.5.0，AAC-LC 用同一 FFmpeg 前缀的 AAC 解码器），以及只供测试的 FFmpeg 参考编解码器前缀（Opus 解码器与 AAC 编解码器）。安装产物包括启用 DTS、ADM 和 IAMF/OAR C 接口的 `libooa`、`ooa` CLI 及实验性 ADM、IAMF/OAR C++ SDK |

`--variant release` 生成 Release 产物。`--variant sanitize` 以 Debug 和 `OOA_ENABLE_SANITIZERS=ON` 构建 libooa；FFmpeg、KISS FFT、libear 与 libadm/Expat 通过 `CFLAGS`、`CXXFLAGS`、`LDFLAGS` 追加 `-fsanitize=address,undefined`，Boost 使用 `--sanitizers`。GCC 在 UBSan 下不能编译 Abseil 哈希容器中的常量表达式，因此 OAR 配方中的 C++ 部分（Abseil 与双耳渲染器）只用 ASan，liboar 的 C 源码与 libiamf 两者都用。两种变体的依赖、构建目录和安装目录各自独立。

构建、安装和 CTest 都显式传递配置名（`--config Release|Debug`、`ctest -C`），程序按单配置或多配置生成器的目录布局查找，因此 `CMAKE_GENERATOR` 可以是 Unix Makefiles、Ninja 或 Ninja Multi-Config 等。Windows 上未设置时使用 CMake 默认的 Visual Studio 生成器。

### 原生 DTS Core

`--with-dts-core` 可用于四种配置。准备 [ETSI TS 102 114 V1.6.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf) 的本地 PDF 并将 Poppler 的 `pdftotext` 加入 `PATH`。下例构建仅使用原生编解码器的 SDK，并额外安装码流工具。

```sh
python3 -B tools/build_sdk.py build --config core --with-dts-core \
  --materials /path/to/standards --cache build-cache \
  --build build-sdk --install build-install
cmake --install build-sdk/core-release --component stream-tools --prefix "$PWD/build-install/core-release"
```

构建脚本按[固定摘要](../third_party/etsi/dts-pinned.json)选取材料，缓存生成表，并将来源写入安装目录下的 `share/OpenObjectAudio/licenses/manifest.json` 的 `dts-core` 项。直接配置 CMake 时指定 [`OOA_DTS_CORE_TABLES_DIR`](formats/dts.md#原生-core-与-xll-残差)。宿主按 [ABI 1.17](HOST_API.md#dts-的-c-接口) 查询原生 Core 系列，原来的无标志 DTS 解码查询专指 DCA。切换配置后以实际加载的库为准。

#### ADPCM、高频 VQ 和 XLL 低频参考

`--with-dts-vq` 包含 `--with-dts-core`，并使用本地测量文件。先在备有 FFmpeg 命令行的机器上运行一次[测量脚本](../tools/measure_dts_vq.py)，把结果与 PDF 一起放入材料目录。只需传递这两份材料就能离线构建原生 SDK。生成过程与[校验方法](../third_party/etsi/README.md#dts-core-响应测量)可复现。

```sh
python3 -B tools/measure_dts_vq.py /path/to/standards/core-vq.bin
python3 -B tools/build_sdk.py build --config core --with-dts-vq \
  --materials /path/to/standards --cache build-cache \
  --build build-sdk --install build-install
```

ABI 1.19 的 `OOA_DTS_NATIVE_XCH` 对应 Core 表构建。`OOA_DTS_NATIVE_X96` 还需要 D.9 的 1,024 个抽头与 VQ 测量表。已固定摘要的旧版表仍可构建 Core 和 XCh。当前 `--with-dts-vq` 同时启用 ABI 1.20 的 `OOA_DTS_NATIVE_HRA`。1.18 的表止于 D.8，1.19 的表含 D.9，1.20 加入 XBR 所需的 D.2.2。直接指定旧表目录时，能力查询按实际表内容返回。使用现有 PDF 与测量文件重新提取即可更新。

从 ABI 1.21 起，`--with-dts-core` 和 `--with-dts-vq` 都从同一份 PDF 生成 `ooa_dts_lbr.hpp`。CMake 独立核对该文件与来源记录的摘要。旧表目录保持原有能力，重新运行提取命令即可增加 [Express](formats/dts.md#原生-dts-express)。`OOA_DTS_NATIVE_EXPRESS` 可单独查询，运行时仅依赖原生模块。

VQ 构建通过 ABI 1.18 的 `OOA_DTS_NATIVE_VQ` 查询识别。仅使用 PDF 的构建仍可复制原生读取器，遇到依赖码本或 64 倍低频残差的帧时返回 `OOA_UNSUPPORTED`。生成的头文件由 CMake 核对摘要。再次使用同一表目录时以最后一次成功生成的 `provenance.json` 为准。

### DTS-UHD ACE

四种配置均可追加 `--with-dts-ace`，为 `libooa` 和 `ooa_streams` 启用实验性 [ACE 解码](formats/dts-uhd.md)。`core` 和 `adm-read` 增加双精度 KISS FFT 和 ACE 表，`read` 和 `full` 复用 JOC 已有的 KISS FFT。该选项独立于 FFmpeg、原生 DTS Core 与 VQ。

从 ABI 1.23 起，宿主以 `OOA_CAP_DTS_DECODE` 和 `required_flags = OOA_DTS_NATIVE_ACE` 查询支持状态，未启用时查询成功且 `supported = 0`。支持时可用 `OOA_DTS_NATIVE_ACE_V1` 读取访问单元或连续字节流。无标志的 `dts_decode` 仍指 DCA。`ooa_streams` 另可从普通或分片 MP4 中选择 `dtsx` 音轨。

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

### 原生 DTS 可选配置的回归

常规 CI 只构建默认配置，`ooa.dts_exss_chain` 等测试只在启用对应表时注册。[`tools/dts_native_check.py`](../tools/dts_native_check.py) 在本机或手动启动的 CI 中复用 `build_sdk.py`，对三套配置分别构建、测试、安装和消费：

| 配置 | 参数 | 验证内容 |
| --- | --- | --- |
| `dts-core` | `--with-dts-core` | Core、XCh、XLL 与 Express 测试通过；VQ、X96、XBR、XXCH、ExSS 与 ACE 测试未注册；宿主与安装测试按无 VQ 的参数运行，验证依赖码本的 ADPCM 帧被拒绝 |
| `dts-vq` | `--with-dts-vq` | 另外运行跨 AU 的 Core 对齐、ExSS 链（含 Python 宿主）、XLL 替换组和逐资产混音；宿主带 `--hra` |
| `dts-ace` | `--with-dts-ace` | ACE 测试和 `--enabled` 的安装测试运行，原生 Core 系列测试未注册 |

三套配置都在 `core` 配置上构建，安装后的 Python 测试核对 `capability_report()` 的 `dts_native_*` 与配置一致。

```sh
python3 -B tools/dts_native_check.py prepare --materials /path/to/materials --ffmpeg ffmpeg
python3 -B tools/dts_native_check.py run --materials /path/to/materials \
  --cache /tmp/ooa-dts/cache --build /tmp/ooa-dts/build --install /tmp/ooa-dts/install
```

`prepare` 只写材料目录：缺少 `core-vq.bin` 且给出 `--ffmpeg` 时运行测量脚本，再按摘要列出每份材料的状态、文件名和来源。PDF 与 KISS FFT 源码包需自行下载到该目录。`run` 不下载任何内容，材料目录不得位于源码、构建、安装或缓存目录内。`--profile` 可重复指定，默认三套全跑。

Linux 上 `run` 默认在新的网络命名空间中运行整个构建（`--offline auto`，需要 `unshare` 和非特权用户命名空间）。`--offline require` 在无法隔离时报错，`off` 不隔离。macOS 和 Windows 不隔离，摘要中记录这一点。

结果写入 `BUILD/dts-native-check.json`，每套配置列出参数、网络隔离方式、关注测试的结果和 unittest 跳过数，以及注册问题。退出码区分以下情况：

| 退出码 | 状态 | 含义 |
| --- | --- | --- |
| 0 | `ok` | 全部通过 |
| 3 | `missing_materials` | 材料目录中没有符合摘要的文件 |
| 4 | `digest_mismatch` | 有文件使用了固定的下载名，但摘要不符 |
| 5 | `unregistered` | 必需测试未注册、不应出现的测试被注册，或宿主测试的参数属于其他配置 |
| 1 | `failed` | 构建或测试失败 |
| 2 | — | 参数错误、材料目录位置错误或无法离线 |

[`dts-native.yml`](../.github/workflows/dts-native.yml) 只能手动启动。它在 `ubuntu-24.04` 上安装 Poppler 和 FFmpeg，从固定来源下载并核对材料，允许非特权用户命名空间后以 `--offline require` 运行三套配置。

### macOS 完整配置

[macOS 完整 SDK 工作流](../.github/workflows/full-macos.yml)使用 `macos-26` arm64 runner、Apple Clang 与 Unix Makefiles 构建 Release。它从固定来源取得归档并核对 SHA-256，运行 CTest 与迁移后的独立 SDK 消费测试，另记录长流资源观测和重跑时的依赖缓存复用。

本地需要 Xcode 或 Xcode Command Line Tools、CMake 3.28 以上、Python 3.11 以上。先准备并核对下文的固定材料，再运行：

```sh
CMAKE_GENERATOR='Unix Makefiles' python3 tools/build_sdk.py build --config full --variant release \
  --materials /path/to/materials --cache /tmp/ooa-sdk/cache \
  --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install --jobs 3
```

### Windows 完整配置

完整配置在 Windows x64 上用 MSVC 构建全部依赖，只支持 `--variant release`。需要：

- MSVC 的编译环境：在 x64 Native Tools 命令行中运行，或先执行 Visual Studio 的 `vcvars64.bat`。FFmpeg 的 MSVC 工具链从 `PATH` 调用 `cl`、`lib` 与 `link`，其余组件经 CMake 找到同一编译器。
- MSYS2 的 `make` 与 `patch`（以及 MSYS2 自带的 `sh`），例如 `C:\msys64\usr\bin\pacman -S make patch diffutils`，并把 `C:\msys64\usr\bin` 追加到 `PATH` 末尾。只有 FFmpeg 配方使用它们：配方取 `PATH` 中第一个同时含有 `sh`、`make` 与 `patch` 的目录（单独的 MinGW `make` 或 Git 的 `sh` 不算），并让这个目录在 FFmpeg 的 configure 与 Makefile 中排在 Windows 自带的同名工具之前；FFmpeg 的 `compat/windows/mslink` 调用 `cl` 旁边的 `link.exe`，不会用到 MSYS2 的 `link`。
- LLVM 的 [`llvm-objcopy`](https://llvm.org/docs/CommandGuide/llvm-objcopy.html) 需在 `PATH` 中。仅构建 FFmpeg 时使用。SDK 消费端沿用 MSVC。
- Python 3.11 以上与 CMake。

FFmpeg 以 `--toolchain=msvc` 和 `-MD` 构建（与 CMake 默认的 DLL C 运行库一致），静态库名为 `<名称>.lib`（如 `avcodec.lib`），configure 找到的系统库（如 `bcrypt`）记在收据中并由 CMake 链接。CLI 用的 Boost 以 `bootstrap.bat` 与 MSVC 工具集构建 64 位静态库（`--layout=system`，关闭自动链接）。libear 配方把 `-DEIGEN_MPL2_ONLY` 放在 `CMAKE_CXX_FLAGS_INIT`，保留 MSVC 默认的 `/EHsc /GR`。

```bat
call "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
set PATH=%PATH%;%ProgramFiles%\LLVM\bin;C:\msys64\usr\bin
python tools\build_sdk.py build --config full --variant release --materials D:\ooa-materials ^
  --cache D:\ooa-cache --build D:\ooa-build --install D:\ooa-sdk --jobs 8
```

Sanitizer 变体与 Debug 配置不在 Windows 完整配置的支持范围内（MSVC Debug 的情况见[验证记录](VALIDATION.md#windows-默认核心)）。

## 外部材料

完整配置只读取本地归档，不下载、不接受额外条款。归档按 SHA-256 识别，文件名不限；入口每次运行都会计算材料目录中每个文件的摘要，因此该目录宜只存放材料。以下命令列出所需材料、来源地址、固定摘要和用途；加 `--check DIR` 时同时报告目录中已有哪些材料，缺项时退出码为 3。

```sh
python3 tools/build_sdk.py materials --check /path/to/materials
```

| 材料 | 固定版本与来源记录 |
| --- | --- |
| FFmpeg 9.0.2 源码包 | [third_party/ffmpeg](../third_party/ffmpeg/README.md)，`tools/build_ffmpeg_backend.py` |
| KISS FFT 131.2.0 | [kissfft/pinned.json](../third_party/kissfft/pinned.json) |
| libear、Eigen、xsimd、Boost 1.92.0 | [libear/pinned.json](../third_party/libear/pinned.json) |
| libadm 0.14.0、Expat 2.11.0 | [adm/pinned.json](../third_party/adm/pinned.json) |
| libbw64 0.10.0 | [bw64/pinned.json](../third_party/bw64/pinned.json) |
| ETSI TS 103 420 V1.2.1 与 TS 103 190-2 V1.2.1 电子附件 | [third_party/etsi](../third_party/etsi/README.md)；使用与分发条件见该说明 |
| liboar（a7a5cc8）、Abseil 20250512.1、GoogleTest 1.17.0、PFFFT（0aec032） | [oar/pinned.json](../third_party/oar/pinned.json)；Eigen 沿用 libear 的固定归档 |
| libiamf 2.0.1 的 `code/` 目录、libopus 1.5.2、libFLAC 1.5.0 | [iamf/pinned.json](../third_party/iamf/pinned.json) |

PFFFT 与 libiamf 的构建材料为固定提交的 `git archive` 普通 tar，按 LF 换行写出。`materials` 输出的 `git` 字段给出仓库、提交、目录前缀和路径。macOS 工作流用部分克隆和稀疏检出生成 libiamf 的 `code/` 归档，再核对固定摘要。libiamf 完整标签树约含 5 GB 一致性测试素材。

缺少材料时，入口仍构建材料齐全且依赖已就绪的组件，然后逐项列出缺失材料的名称、地址和摘要，以退出码 3 结束，不进入 libooa 构建。

## 使用

三个目录都由调用方指定，且须位于源码树之外。

```sh
python3 tools/build_sdk.py build --config core \
  --cache /tmp/ooa-sdk/cache --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install

python3 tools/build_sdk.py build --config full --materials /path/to/materials \
  --cache /tmp/ooa-sdk/cache --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install --jobs 8
```

产物位置：

- `CACHE/<组件>/<身份>/prefix`：依赖前缀，CMake 通过对应的 `OOA_*_PREFIX` / `OOA_ETSI_*_DIR` 使用；同一目录还保存 `ooa-sdk.log` 与完成记录 `ooa-sdk-component.json`。libadm 配方以 libear 前缀提供 Boost 头文件与许可；libiamf 配方应用固定的观察回调补丁后编译到 liboar 前缀上，两者共用同一份 OAR，同时构建 libopus；libooa 以 `OOA_OAR_PREFIX`、`OOA_IAMF_PREFIX` 构建 IAMF 适配器。`opus-reference` 组件由同一 FFmpeg 源码包构建独立的 Opus 解码器和 AAC 编解码器。仅 `ooa.iamf_opus_reference` 和 `ooa.iamf_aac` 测试链接该前缀（`OOA_OPUS_REFERENCE_PREFIX`）。
- `BUILD/<配置>-<变体>`：libooa 构建树、构建树身份记录 `ooa-sdk-tree.json`，以及本次运行的报告 `ooa-sdk-build.json`。
- `INSTALL/<配置>-<变体>`：安装好的 SDK。安装先写入同级私有目录，迁移到带空格的路径后运行消费测试，全部通过才替换同名旧 SDK；失败时删除未发布的副本与消费端构建树，原有 SDK 保持不变。

每次安装运行[通用 C11、ctypes 与 Python 消费测试](../tests/installed/README.md)，含以冻结头文件编译的旧宿主。随后运行 [ABI 1.4 发布时的全部 C 宿主](../tests/abi/1.4/clients/README.md)，按当前配置启用解码、渲染、ADM 与 IAMF 宿主和示例。

Python 消费测试按[各配置声明的能力](../tools/build_sdk.py)核对安装库。四种配置均提供 TrueHD 解码和 DTS-UHD XLL 对象读取。CLI 可用时还与 `ooa capabilities` 逐字段比较。ACE 的独立开关由 C11 宿主通过带标志的能力查询验证。带 CLI 的构建可通过 `ooa_cli_fixture` 生成额外的多节目输入。

启用相应模块时，安装流程还运行 [ADM C++](../tests/installed_adm/README.md)、[ADM C11](../tests/installed_adm_c/README.md)、[IAMF/OAR C++](../tests/installed_iamf/README.md)及 [IAMF/OAR C11](../tests/installed_iamf_c/README.md) 消费测试。素材生成使用构建树中的程序，独立 C11 工程链接迁移后的 `OOA::ooa`。`--skip-tests` 只跳过构建树中的 CTest，安装消费测试始终执行。

## 缓存身份

每个依赖组件的身份是以下内容的 SHA-256：

- 组件使用的归档摘要，以及所依赖组件的身份（libadm 依赖 libear，libiamf 依赖 liboar）；
- 对结果有影响的仓库文件内容，包括构建脚本与 CMake 配方、全部补丁、私有头、固定版本记录与 NOTICE；libear 的补丁列表取自其 `pinned.json`；
- 步骤模板（不含路径与并行度）；
- 影响产物或目标平台的环境：`CC`、`CXX`、`CPPFLAGS`、`CFLAGS`、`CXXFLAGS`、`LDFLAGS`、`AR`、`RANLIB`、`MACOSX_DEPLOYMENT_TARGET`、`SDKROOT`、`DEVELOPER_DIR`、`CMAKE_OSX_ARCHITECTURES`、`CMAKE_TOOLCHAIN_FILE`、`CMAKE_GENERATOR`、`CMAKE_GENERATOR_INSTANCE`、`CMAKE_GENERATOR_PLATFORM`、`CMAKE_GENERATOR_TOOLSET`，MSVC 读取的 `CL`、`_CL_`、`LINK`、`_LINK_` 与 `INCLUDE`、`LIB`、`LIBPATH`，以及 `CMAKE_TOOLCHAIN_FILE` 所指文件内容的 SHA-256（路径不变、原地修改其中的编译参数也会选中新身份；该文件再包含的文件不跟踪）；
- 系统与架构、C 库版本、Python 版本，`cc`、`c++`、`gcc`、`g++`、`clang`、`clang++`、`cmake`、`make`、`ninja`、`patch`、`git`、`sh` 的实际路径与版本输出（按 `PATH` 解析，与各步骤找到的相同），Windows 上另有 MSVC 的 `cl`、`link`、`lib` 的路径、版本横幅与可执行文件的 SHA-256，以及 macOS 上的开发者目录、SDK 路径与版本；
- CMake 实际选中的工具：入口在同一环境中以配方相同的方式（不指定生成器）配置一个 C/C++ 探针工程，记录生成器及其实例、平台与工具集，C 与 C++ 编译器的路径、版本与 SHA-256，链接器与归档器的路径与 SHA-256。Visual Studio 生成器自行选择实例与工具集，所用的 `cl` 不一定是 `PATH` 中的那个，换实例或升级工具集都会选中新身份；
- Windows 上 FFmpeg 配方实际使用的 `sh`、`make`、`patch`：与配方同一个函数（`PATH` 中第一个同时含有三者的目录）选出，记录路径、版本输出与 SHA-256，以及同目录 MSYS2 运行库 `msys-2.0.dll` 的 SHA-256。按 `PATH` 单独解析的 `sh` 可能是 Git 的，与配方运行的不同。核心配置的构建树按同一套工具链与环境判定是否重新配置。

只含数据或头文件的组件（ETSI 表、libbw64）仍包含工具链信息，但不区分 Release 与 sanitizer 变体，也不随编译参数变化。

组件先在 `CACHE/<组件>/.build-*` 新目录中构建，满足底层脚本对空目录的要求；目录建立后立即写入标记 `ooa-sdk-work.json`（工具名、组件与身份键）。步骤成功后，入口记录前缀内每个文件的摘要，再整体改名为身份目录。复用时同时核对身份记录和全部文件摘要；记录缺失、身份不同或文件被改动的目录会被丢弃并重建。失败的构建保留在 `.build-*` 目录中供排查，从不被复用；重跑会使用新的目录，已经完成的其他组件与配置保持不变。

身份变化后，旧前缀仍留在缓存中供其他配置使用。`prune` 只删除能确认由本入口建立的项：完成记录的组件名与身份键和目录一致的身份目录，以及带标记的未完成 `.build-*` 目录；给定报告引用的前缀保留。缓存中其他工具的文件、组件目录里的普通文件、没有完成记录的目录和没有标记的 `.build-*` 目录都不动，结果分别列为 `kept`、`removed` 与 `untouched`。`--keep` 必须是 `build` 写出的 `ooa-sdk-build.json`；其他文件会在删除前报错。核心配置的报告不含组件，以它为准会删除全部组件前缀：

```sh
python3 tools/build_sdk.py prune --cache /tmp/ooa-sdk/cache \
  --keep /tmp/ooa-sdk/build/full-release/ooa-sdk-build.json --keep /tmp/ooa-sdk/build/full-sanitize/ooa-sdk-build.json
```

## 目录冲突

发布 SDK 会替换安装目录中的同名配置目录，构建树身份变化时会删除旧树。入口因此在写入任何内容前，按解析后的路径（Windows 上不区分大小写）检查 `BUILD/<配置>-<变体>` 与 `INSTALL/<配置>-<变体>`：两者相同或一个位于另一个之内时报错；缓存目录位于其中任一目录之内时同样报错。原有文件保持不变。

## libooa 构建树

CMake 只在首次配置时从环境读取编译器与编译参数。入口因此为 `BUILD/<配置>-<变体>` 记录构建树身份：变体、配置名、上述环境变量的实际值、工具链文件内容摘要与工具链信息。身份与记录相同时增量构建；不同或缺少记录的已配置目录会被删除后重新配置，依赖前缀与 libooa 因而始终使用同一组参数。

## 报告

`ooa-sdk-build.json` 记录配置、变体、源码提交及工作树是否有未提交改动、缓存/构建/安装/材料目录、实际使用的材料路径与摘要、目标平台与 CMake 选中的编译器（不含路径）、每个组件的身份键、前缀路径和是否复用、构建树状态（`fresh`、`reused` 或 `reconfigured`）、CMake 配置参数、测试结论、已运行的消费工程、安装位置，以及发布后 SDK 中每个文件的 SHA-256、可执行文件列表与每个符号链接的目标。缺少材料时记录 `missing_materials` 与 `blocked_components`，状态为 `missing_materials`。若材料目录中有使用固定下载名但摘要不符的文件，另记录 `mismatched_materials`，状态为 `digest_mismatch`，退出码为 4。构建后 `build_tests` 记录构建树注册的测试及其命令，`consumer_tests` 按消费工程记录同样内容。构建失败时报告仍会写出，状态为 `failed`，并附 `error`。

## 候选包

`package` 把 `build` 发布的 Release SDK 打成一个归档，`verify-package` 在新目录中解开并消费它。验证会构建并运行包内示例、导入 Python 封装，带 CLI 时还会执行 CLI。只验证来源可信的 SDK。两步都使用本地材料。

```sh
python3 tools/build_sdk.py package --config core \
  --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install --output /tmp/ooa-sdk/packages
python3 tools/build_sdk.py verify-package \
  /tmp/ooa-sdk/packages/openobjectaudio-*-core-*.tar.gz --work /tmp/ooa-sdk/package-check \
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

[FFmpeg 配方](../tools/build_ffmpeg_backend.py)在 `build/` 下以 `./src/configure` 配置，使用相对安装前缀 `..`，关闭默认调试符号。Windows 上的编译步骤通过 `CL` 为 MSVC 设置 `/d1trimfile`，裁掉头文件 `__FILE__` 中的构建目录。该参数只传给编译器，库内的 `FFMPEG_CONFIGURATION` 保留可迁移的配置命令。共享 CMake 文件和 FFmpeg 构建脚本分别计入相关组件的缓存身份。

MSVC 的 COFF 目标文件还可能在 `.debug$S` 中记录本机对象路径。Windows 构建对安装前缀中的 FFmpeg 静态库执行 `llvm-objcopy --strip-debug`，然后计算收据摘要并链接。工具路径、版本和 SHA-256 参与缓存判定。最终 SDK 和静态库分别执行路径检查。

`package` 检查打包工具所在的源码目录，以及报告记录的源码、缓存、构建、安装与材料目录，覆盖原样、正斜杠和 JSON 转义三种写法。文本文件命中时打包失败。二进制命中时，`package` 和 `verify-package --forbid` 在各自的 `build_paths_in_binaries` 里记录文件名和目录类别。Release 工作流通过 [sdk_release_paths.py](../tests/sdk_release_paths.py) 要求两份记录均为空，并检查 FFmpeg 静态库中的缓存路径。静态库检查也覆盖链接器按需省略的配置查询函数。

### 验包

验包分为三步。

1. `verify-package` 比对归档与 `.sha256` 后，在工作目录下带空格的新路径解包。逐项核对顶层目录与本机解析的目标路径，仅接收权限为 0755 的目录、权限为 0644 或 0755 的普通文件，以及 tar 内最终指向包内普通文件的相对符号链接。文件名和链接目标均须使用正斜杠分隔的相对路径，禁止父目录分量与盘符，Windows 还会拒绝保留设备名。
2. 对照 `SHA256SUMS` 与 `package.json` 检查文件集合、摘要、执行权限、链接、头文件 ABI、许可索引与依赖清单。每个校验路径只允许出现一次。按 `--forbid` 给出的目录重复路径检查。
3. 在同一台机器的独立工作目录中清除影响编译、链接和模块查找的环境变量（如 `LDFLAGS`、`LD_*`、`DYLD_*`、`CMAKE_PREFIX_PATH`、`PYTHONPATH`），从 `PATH` 等搜索路径移除禁用目录。CMake 关闭包注册表，以解包目录为前缀，构建示例并核对 `OpenObjectAudio_DIR`。Windows 验包关闭示例的 DLL 复制，直接从解包目录的 `bin` 加载。

`ooa_c_capabilities` 和带 CLI 时的 `ooa capabilities --library-path` 根据能力查询函数的地址报告实际模块路径。`python -I -B` 从包内导入封装，核对 `Library.from_prefix` 显式打开的共享库路径。每个消费者的库都必须位于解包目录中，文件摘要须与安装清单记录的 libooa 一致。ABI、库版本与可用模块逐项核对包清单。结果与路径写入工作目录的 `ooa-package-verify.json`。

候选包只在本地和 CI 中生成并验证，仓库不发布、不上传。包中含有按固定版本构建的第三方组件与由 ETSI 附件生成的表；这些内容能否再分发尚未核对，对外发布前需要先确认。

## 验证

`tests/build_sdk_tests.py` 用脚本化组件验证：二次运行复用、归档改名后按内容复用、仓库输入/编译参数/工具链/变体变化后重建、部署目标/SDK/生成器/预处理参数变化后重建、依赖前缀传递及依赖身份变化后重建、不随变体变化的数据共享、失败构建不被复用及重跑、被改动或缺少完成记录的前缀重建、材料按摘要识别。`build` 命令另以模拟的 CMake 端到端运行：分开的构建与安装目录可重复构建安装；构建与安装目录相同、等价、互相包含或缓存位于构建树内时，在写入前报错且原文件保留；原地修改工具链文件后依赖重建、构建树重新配置且新参数生效，下一次无改动运行复用；`prune` 以真实构建报告删除旧前缀与失败构建，保留其他工具的目录、组件目录中的普通文件、无完成记录的目录和无标记的构建目录，以核心配置的空组件报告删除全部前缀而其他文件仍在，非构建报告被拒绝且不删除任何内容；构建树在编译参数或编译器变化后重新配置，未记录身份的已配置目录不被沿用；程序在单配置与多配置布局中都能找到。真实组件表另经检查：每个组件的材料均已固定、仓库输入存在、`{名称_prefix}` 占位符只引用已声明的依赖，git 材料给出提交、目录前缀和路径，普通 tar 材料按内容获得 `.tar` 扩展名。打包另以脚本化的 SDK 与报告验证：同一 SDK 两次打包字节相同，包名、时间、属主、符号链接与 `package.json`、`SHA256SUMS` 内容正确且记录中不含本机路径；测试未运行、报告未完成、缺少发布记录或 SDK 在构建后被改动时拒绝；未提交改动需要 `--allow-dirty` 且包名带 `dirty`；输出目录位于安装、缓存或源码目录内时拒绝；构建目录出现在文本文件中时失败、出现在二进制中时只记录；`verify-package` 发现归档摘要不符或重新打包后内容与 `SHA256SUMS` 不符；解包拒绝越出包目录的成员、绝对或越界的符号链接与设备文件；清理后的环境去掉查找变量与禁用目录中的 `PATH` 条目。另以真实 C 宿主加载两份字节相同的动态库，验证只接受 SDK 目录内的那份。CTest 名称为 `ooa.build_sdk`。实际平台记录见[验证方案](VALIDATION.md#sdk-构建入口)。
