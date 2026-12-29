# 发行包的第三方组件与标准表

**Full 的公开再分发仍需确认 ETSI 表、DTS 测量响应、OAR 双耳数据及适用的专利许可。** [Homebrew、Debian](DISTRIBUTION.md) 和 [SDK](SDK_BUILD.md) 默认把标准表、测量数据和第三方实现编入二进制。公开发行前，按目标地区和具体用途记录下表中的权利依据、适用版本与核对结果。缺少依据的组件留在本地构建范围。

## Full 组件与随包材料

下列路径以 `share/OpenObjectAudio/licenses/` 为起点。[安装规则](../cmake/OOAInstallNotices.cmake)将来源和摘要写入 `manifest.json`。固定归档、补丁和实际静态库各有独立摘要，复核时按对应字段比对。

| 组件与来源 | 随包材料和复核要点 |
| --- | --- |
| [OOA](../LICENSE)、[libear 0.9.0](../third_party/libear/pinned.json)、[libadm 0.14.0](../third_party/adm/pinned.json)、[libbw64 0.10.0](../third_party/bw64/pinned.json)、Abseil 20250512.1 | 按 [Apache-2.0 §4](https://www.apache.org/licenses/LICENSE-2.0) 保留原许可、适用的署名和 NOTICE，分发修改过的源文件时显著标明改动。核对 `libear/libear/NOTICE`、`libear/`、`adm/` 和 `libbw64/` 下的补丁。libadm 内嵌的 `resources/common_definitions.xml` 由 `adm.common_definitions_sha256` 标识，标准定义的使用条件另行核对。 |
| [AAC-LC](../third_party/aac-lc/pinned.json) 与 [MPEG-H FD](../third_party/mpegh-aac/pinned.json) | 两组表来自 Apache-2.0 的 libxaac `797de4d1`。源码归档含改写的头文件，二进制包在 `aac-lc/`、`mpegh-aac/` 保留 LICENSE、NOTICE 和来源。 |
| [Eigen 3.4.0](../third_party/libear/pinned.json) | libear、OAR 和 IAMF 双耳混音器均启用 `EIGEN_MPL2_ONLY`。按 [MPL-2.0 §§3.1–3.4](https://www.mozilla.org/en-US/MPL/2.0/) 提供对应源码、修改与获取方式。固定配方保留原始头文件及逐文件声明，见[随包源码](#随包源码)。 |
| Boost 1.92.0、RapidXML 1.13、Expat 2.11.0、[zlib 1.4](../third_party/zlib/pinned.json) | `libear/boost`、`adm/`、`zlib/` 保留许可。Boost 按 [BSL-1.0](https://www.boost.org/LICENSE_1_0.txt) 及逐文件声明处理，RapidXML 可选 BSL 或 MIT，Expat 按 MIT 保留版权与许可。[zlib](https://zlib.net/zlib_license.html) 源码须保留声明并标明修改。 |
| [KISS FFT 131.2.0](../third_party/kissfft/pinned.json)、libear 内嵌 KISS FFT、xsimd 12.1.1、libopus 1.5.2、libFLAC 1.5.0、PFFFT `0aec0327` | 两份 KISS FFT 分别见 `qmf-kissfft/`、`libear/kissfft/`。按各自 [BSD 三条款](https://opensource.org/license/bsd-3-clause)或 FFTPACK 条款保留版权、条件和免责声明，遵守名称使用限制。保留 `oar/pffft/LICENSE-header.h` 和 `iamf/libiamf/` 中的 Speex、WAV writer 声明。 |
| [libiamf 2.0.1](../third_party/iamf/pinned.json) 与 [liboar](../third_party/oar/pinned.json) `a7a5cc89` | 两者分别附 BSD-3-Clause-Clear 的 LICENSE 和 AOM PATENTS。OAR 内嵌双耳滤波器的文件与摘要见 [binaural-filters.json](../third_party/oar/binaural-filters.json)，原始测量数据集来源待确认。 |

## 随包源码

[Eigen](https://libeigen.gitlab.io/#license) 的实现位于头文件中。`tools/build_sdk.py prepare` 和 `build` 自动传递[固定归档](../third_party/libear/pinned.json)。[打包脚本](../third_party/libear/eigen_sources.py) 校验上游 SHA-256 后，保留 `Eigen/` 下全部 337 个文件及 7 份 `COPYING.*`，逐字节保留原文。上游测试、基准数据和 `unsupported/` 模块留在构建机。主库的 `manifest.json` 在 `eigen-source` 下分别记录上游归档、随包源码及获取说明的 SHA-256。

| 独立安装范围 | 获取说明和源码包所在目录 |
| --- | --- |
| C SDK | `share/OpenObjectAudio/licenses/eigen/` |
| ADM、IAMF C++ SDK | `share/OpenObjectAudioAdm/licenses/eigen/`、`share/OpenObjectAudioIamf/licenses/eigen/` |
| `stream-tools` | `share/OOAStreams/eigen/` |
| Debian 运行库 | `/usr/share/doc/libooa0/licenses/eigen/` |

在对应目录查看 `SOURCE.md`，运行 `tar -xzf sources.tar.gz` 取得 `eigen-3.4.0/`。直接用 CMake 配置带 libear 或 OAR 的构建时，传入 `-DOOA_EIGEN_SOURCE_ARCHIVE=/path/to/eigen.tar.gz` 并提供 Python 3.9+。省略归档的手工构建仅提供上游地址和摘要，分发核对工具会报告缺少本地源码。

## 标准表与测量数据

| 范围 | 编入的材料 | 发行前需确认 |
| --- | --- | --- |
| Full | [TS 103 420](../third_party/etsi/pinned.json) JOC 与 QWIN、[TS 103 190-2 V1.2.1](../third_party/etsi/isf-pinned.json) ISF | 分别核对电子附件的贡献者条款及合规实现范围。AC-4 系数用于 E-AC-3 与 TrueHD 场景时另核对跨规范用途。 |
| Full | [TS 102 366](../third_party/etsi/eac3-aht-pinned.json) AHT、[TS 102 114](../third_party/etsi/dts-pinned.json) Core 与 Express | 核对 PDF 表格提取、转换及编译分发依据。DTS V1.6.1 两处 Huffman 校订另引 [V1.2.1](../tools/dts_huffman.py)。 |
| Full | [DTS 脉冲测量](../third_party/etsi/README.md#dts-core-响应测量)的 ADPCM、高频 VQ、64 倍 LFE 响应 | 随包的 `dts-core/vq-measurement-source.json` 标识参考解码器 dcadec 0.2.0 及归档摘要。`dts-core.vq` 标识实际使用的测量数据。仅在需要重新测量时运行参考解码器。按其 [LGPL-2.1 §0](https://github.com/foo86/dcadec/blob/v0.2.0/COPYING.LGPLv2.1) 单独评估输出内容与原库的关系，核对测量数据和包含它的二进制的分发条件。 |
| 可选 | [DTS ACE](../third_party/etsi/dts-ace-pinned.json)、[AC-4 ASF](../third_party/etsi/ac4-asf-pinned.json)、[A-JOC](../third_party/etsi/ac4-ajoc-pinned.json) | 分别核对 TS 103 491、TS 103 190-1 和 Part 2。A-JOC 用 Part 2 V1.3.1，与 ISF 的 V1.2.1 附件摘要相同，两版的[版权声明](../third_party/etsi/NOTICE.md)各自保留。 |
| 本地 MPEG-H 扩展 | [HOA 方向、Huffman、向量码本](../third_party/mpegh-hoa/README.md)及 [FDP](../third_party/mpegh-fdp/README.md) | [Fliege 900 点](https://www.personal.soton.ac.uk/jf1w07/nodes/nodes.html)的再分发许可待确认。libmpegh ROM 另按 BSD-3-Clause-Clear 及 [LICENSE2](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE2) 核对专利和名称限制。自定义构建需补齐随包版权、条款、免责声明及来源记录。 |

[ETSI Directives v54，Annex 6](https://portal.etsi.org/directives/54_ETSI_directives_dec_2026.pdf#page=53) §15(14) 涵盖可执行指令及可转换为实现代码的数据、码流结构定义和模式示例。C 附件及 PDF 数值表需要逐项判定。§9.2.1(c) 涉及实施评估与符合性判断，§9.2.2 将用途扩展到合规实现，并列出贡献者另作书面承诺的例外。需核对具体贡献和[实际实现范围](SUPPORT.md)。源码内直接编写的[频带边界](../src/qmf_bands.hpp)等常量另按其规范出处审查。

## 专利、商标与认证

- 编解码专利按功能和地区核对。[Apache-2.0 §3](https://www.apache.org/licenses/LICENSE-2.0) 限定贡献者授权范围。ETSI §9.2.4 将软件版权许可与专利分开，[ETSI 声明数据库](https://www.etsi.org/resources/intellectual-property-rights/)提供检索线索。Opus 另见随包 `iamf/opus/COPYING` 列出的声明。
- 依赖 [AOM Patent License 1.0](https://raw.githubusercontent.com/AOMediaCodec/oar/a7a5cc890ee088e71ff6dc13628e6e7fe74a1481/PATENTS) 时，先按 §§2.3、2.6 核对必选规范覆盖与组件用途，再按 §§1.1–1.3 核对直接授权与终止条件。适用时，发行方须按同一许可提供其必要专利权利要求的授权，并在实现源码根目录及二进制随附材料中分别提供许可全文。当前安装目录含 PATENTS，源码分发仍需核对根目录。
- [Dolby](https://www.dolby.com/brand) 与 [DTS](https://dts.com/patents-mobile/) 等名称用于说明格式。商标、徽标、产品认证和厂商背书各需对应依据。

## 逐包复核

在同一版本的源码目录中，将 `PREFIX` 指向安装根目录，`MATERIALS` 指向本地固定输入目录。先按[验包步骤](SDK_BUILD.md#验包)核对 SDK 文件和二进制摘要，再复核第三方材料。

```sh
python3 -B tools/check_distribution.py "$PREFIX" --materials "$MATERIALS" > distribution.json
```

[核对工具](../tools/check_distribution.py)按实际安装清单选择默认 Full 的 21 项材料，启用 DTS ACE、AC-4 ASF 和 A-JOC 时共 24 项。它逐份比对原始归档中的许可、源码树中的声明与补丁、Eigen 源码成员及各独立组件的安装副本。报告按相对路径列出文件摘要。Debian 安装全部拆分包后追加 `--c-only`，仅略过两份独立 C++ SDK。另用[安装测试](../packaging/debian/test_install.py)核对运行包和开发包拆分后的声明及实际库摘要。

- CLI 的 `share/OpenObjectAudio/cli-licenses/boost/ooa-cli-boost.json` 记录 Boost 归档及三个静态库摘要。单独安装 `stream-tools` 时，`share/OOAStreams/` 包含 `boost/`、主库依赖声明和 `dependencies.json`。后者记录所用输入，库文件摘要以最终交付物为准。
- GoogleTest 供 OAR 配置使用，Poppler 用于读取 PDF，[FFmpeg](../third_party/ffmpeg/README.md) 仅供可选对照或离线测量。可选的 [libmysofa](../third_party/mysofa/README.md) 读取器、外部 SOFA 文件以及另发的工具、源码缓存或测试材料单独核对。
- 为交付物保存版本、配置、源码获取方式、最终摘要及按地区和用途核对的权利记录。材料比对确认归档、声明和已安装文件的对应关系。公开分发仍以上述权利依据为准。
