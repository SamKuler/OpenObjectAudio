# SDK 构建入口

`tools/build_sdk.py` 串联仓库已有的依赖脚本、第三方 CMake 配方与主 CMake 流程：构建固定依赖，配置并构建 libooa，运行 CTest，安装 SDK，再把安装目录迁移一次并在新位置执行独立消费测试。依赖脚本、补丁、固定版本与收据格式保持不变，本入口只负责编排、缓存与报告。

## 配置

| 配置 | 内容 |
| --- | --- |
| `--config core` | 默认核心，无外部材料。可选读取、解码与渲染能力均报告不可用 |
| `--config read` | 只含读取器：带文件 I/O 的 FFmpeg 9.0.2、KISS FFT、TS 103 420 的 JOC Huffman 与 QMF 窗、CLI 用 Boost.Program_options/JSON、libadm 与 Expat、libbw64。libear 只为 libadm 配方提供 Boost 头文件，不配置进 libooa。安装产物为能解码 E-AC-3/JOC、读取 ADM/BW64 而不含任何渲染器的 `libooa` 与 `ooa` CLI |
| `--config full` | 带文件 I/O 的 FFmpeg 9.0.2、KISS FFT、libear（含 Eigen、xsimd 与 Boost 头文件）、CLI 用 Boost.Program_options/JSON、libadm 与 Expat、libbw64、TS 103 420 的 JOC Huffman 与 QMF 窗、TS 103 190-2 的 ISF 矩阵，以及 IAMF/OAR 工作线的 liboar（含双耳渲染器及其 Abseil、PFFFT、Eigen 依赖）与解码 LPCM、Opus、FLAC 和 AAC-LC 的 libiamf 2.0.1 前缀（含 libopus 1.5.2 与 libFLAC 1.5.0，AAC-LC 用同一 FFmpeg 前缀的 AAC 解码器），以及只供测试的 FFmpeg 参考编解码器前缀（Opus 解码器与 AAC 编解码器）。安装产物包括启用 ADM 和 IAMF/OAR C 接口的 `libooa`、`ooa` CLI 及实验性 ADM、IAMF/OAR C++ SDK |

`--variant release` 生成 Release 产物。`--variant sanitize` 以 Debug 和 `OOA_ENABLE_SANITIZERS=ON` 构建 libooa；FFmpeg、KISS FFT、libear 与 libadm/Expat 通过 `CFLAGS`、`CXXFLAGS`、`LDFLAGS` 追加 `-fsanitize=address,undefined`，Boost 使用 `--sanitizers`。GCC 在 UBSan 下不能编译 Abseil 哈希容器中的常量表达式，因此 OAR 配方中的 C++ 部分（Abseil 与双耳渲染器）只用 ASan，liboar 的 C 源码与 libiamf 两者都用。两种变体的依赖、构建目录和安装目录各自独立。

构建、安装和 CTest 都显式传递配置名（`--config Release|Debug`、`ctest -C`），程序按单配置或多配置生成器的目录布局查找，因此 `CMAKE_GENERATOR` 可以是 Unix Makefiles、Ninja 或 Ninja Multi-Config 等。Windows 上未设置时使用 CMake 默认的 Visual Studio 生成器。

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
- Python 3.11 以上与 CMake。

FFmpeg 以 `--toolchain=msvc` 和 `-MD` 构建（与 CMake 默认的 DLL C 运行库一致），静态库名为 `<名称>.lib`（如 `avcodec.lib`），configure 找到的系统库（如 `bcrypt`）记在收据中并由 CMake 链接。CLI 用的 Boost 以 `bootstrap.bat` 与 MSVC 工具集构建 64 位静态库（`--layout=system`，关闭自动链接）。libear 配方把 `-DEIGEN_MPL2_ONLY` 放在 `CMAKE_CXX_FLAGS_INIT`，保留 MSVC 默认的 `/EHsc /GR`。

```bat
call "%ProgramFiles%\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
set PATH=%PATH%;C:\msys64\usr\bin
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

- `CACHE/<组件>/<身份>/prefix`：依赖前缀，CMake 通过对应的 `OOA_*_PREFIX` / `OOA_ETSI_*_DIR` 使用；同一目录还保存 `ooa-sdk.log` 与完成记录 `ooa-sdk-component.json`。libadm 配方以 libear 前缀提供 Boost 头文件与许可；libiamf 配方应用固定的观察回调补丁后编译到 liboar 前缀上，两者共用同一份 OAR，同时构建 libopus；libooa 以 `OOA_OAR_PREFIX`、`OOA_IAMF_PREFIX` 构建 IAMF 适配器。`opus-reference` 组件由同一 FFmpeg 源码包只构建 FFmpeg 自己的 Opus 解码器（`OOA_OPUS_REFERENCE_PREFIX`），只有测试 `ooa.iamf_opus_reference` 链接它，不进入安装的 SDK。
- `BUILD/<配置>-<变体>`：libooa 构建树、构建树身份记录 `ooa-sdk-tree.json`，以及本次运行的报告 `ooa-sdk-build.json`。
- `INSTALL/<配置>-<变体>`：安装好的 SDK。安装先写入同级私有目录，迁移到带空格的路径后运行消费测试，全部通过才替换同名旧 SDK；失败时删除未发布的副本与消费端构建树，原有 SDK 保持不变。

每次安装运行[通用 C11、ctypes 与 Python 消费测试](../tests/installed/README.md)，含以冻结头文件编译的旧宿主；Python 消费测试按配置声明的能力核对所装库的报告：`core` 全部不可用，`read` 只有 `decode`、`joc`、`adm_read`，`full` 除 `realtime` 外全部可用，带 CLI 时还与 `ooa capabilities` 的输出逐字段比较。带 CLI 的构建可通过 `ooa_cli_fixture` 生成额外的多节目输入。启用相应模块时，安装流程还运行 [ADM C++](../tests/installed_adm/README.md)、[ADM C11](../tests/installed_adm_c/README.md)、[IAMF/OAR C++](../tests/installed_iamf/README.md)及 [IAMF/OAR C11](../tests/installed_iamf_c/README.md) 消费测试。素材生成使用构建树中的程序，独立 C11 工程链接迁移后的 `OOA::ooa`。`--skip-tests` 只跳过构建树中的 CTest，安装消费测试始终执行。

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

`ooa-sdk-build.json` 记录配置、变体、实际使用的材料路径与摘要、每个组件的身份键、前缀路径和是否复用、构建树状态（`fresh`、`reused` 或 `reconfigured`）、CMake 配置参数、测试结论、已运行的消费工程与安装位置。缺少材料时记录 `missing_materials` 与 `blocked_components`。

## 验证

`tests/build_sdk_tests.py` 用脚本化组件验证：二次运行复用、归档改名后按内容复用、仓库输入/编译参数/工具链/变体变化后重建、部署目标/SDK/生成器/预处理参数变化后重建、依赖前缀传递及依赖身份变化后重建、不随变体变化的数据共享、失败构建不被复用及重跑、被改动或缺少完成记录的前缀重建、材料按摘要识别。`build` 命令另以模拟的 CMake 端到端运行：分开的构建与安装目录可重复构建安装；构建与安装目录相同、等价、互相包含或缓存位于构建树内时，在写入前报错且原文件保留；原地修改工具链文件后依赖重建、构建树重新配置且新参数生效，下一次无改动运行复用；`prune` 以真实构建报告删除旧前缀与失败构建，保留其他工具的目录、组件目录中的普通文件、无完成记录的目录和无标记的构建目录，以核心配置的空组件报告删除全部前缀而其他文件仍在，非构建报告被拒绝且不删除任何内容；构建树在编译参数或编译器变化后重新配置，未记录身份的已配置目录不被沿用；程序在单配置与多配置布局中都能找到。真实组件表另经检查：每个组件的材料均已固定、仓库输入存在、`{名称_prefix}` 占位符只引用已声明的依赖，git 材料给出提交、目录前缀和路径，普通 tar 材料按内容获得 `.tar` 扩展名。CTest 名称为 `ooa.build_sdk`。实际平台记录见[验证方案](VALIDATION.md#sdk-构建入口)。
