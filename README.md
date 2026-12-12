# OpenObjectAudio

Open-source object-audio decoding, scene representation, and spatial rendering.

OpenObjectAudio（OOA）面向播放器、音频工具和研究应用，目标是提供独立于 UI 框架的对象音频处理核心 `libooa` 与版本化 C 接口。

项目处于 0.2.0 开发预览阶段。当前代码提供 AC-3/E-AC-3 分帧、EMDF/JOC/OAMD 原生解析、拥有型场景帧和扬声器几何。可选后端提供基础 PCM 解码、流式 JOC 信号重构、原生信号绑定及场景渲染。版本化 C 函数表和文件 CLI 已接入同一处理链。完整格式工具、空间属性组合与稳定宿主接口依照分阶段验证继续开发。

可选 ADM/BW64 组件通过 C ABI 1.4 和实验性 C++ SDK 读取极坐标与 Cartesian 点对象及 ADM DirectSpeakers（增益块内固定或按 jumpPosition 渐变）。C11 宿主提供可定位的字节流，可选择节目、读取逐源 PCM 与轨道身份、精确 seek，并由通用 renderer 生成 2、6、8 或 10 路目标 PCM。具体输入和读取约定见 [ADM/BW64](docs/formats/adm-bw64.md)。

从 ABI 1.3 起，启用 IAMF/OAR 的 `libooa` 可接收原始 IAMF v2 描述符和时间单元，按 IAMF 允许的采样率解码 LPCM、Opus、FLAC 与 AAC-LC。宿主可选择 mix presentation，读取渲染前元素 PCM、信号身份及子块位置和增益，并经 OAR 生成立体声、5.1、7.1、5.1.4、7.1.4、9.1.6 或双耳 PCM。ABI 1.5 另提供解码前的描述符目录与普通或分片 MP4 中 IAMF 轨的样本表；C++ SDK 与完整配置的 `ooa` CLI 同样读取 MP4。输入边界和依赖见 [IAMF 与 OAR](docs/formats/iamf-oar.md)。

## 研发范围

- 以 Dolby Digital Plus / JOC 为首个载体，保留基础音频、对象信号和定时元数据。
- 对象场景采用明确的坐标、声道语义和时间基准。
- 渲染器根据实际扬声器几何输出 PCM，覆盖立体声与带高度声道的布局。
- 流式读取、时间戳、重置与跳转保持可重复。
- 版本化 C 接口服务 C++、Rust 等宿主；Moonwake 是首个集成客户端；库的接口、支持范围和发布节奏独立维护。

## 设计文档

- [当前支持范围](docs/SUPPORT.md)：0.2.0 的载体、节目、渲染算法、目标布局与平台边界。
- [首个稳定 profile](docs/PROFILE.md)：候选的 E-AC-3/JOC 范围及按 M6 门槛整理的证据与缺口。

- [顶层架构](docs/ARCHITECTURE.md)：模块职责、流式场景、时间、内存、线程与能力边界。
- [宿主接口与 CLI](docs/HOST_API.md)：当前可构建接口、安装、调用和能力边界。
- [独立 C11 示例](examples/README.md)：使用已安装 SDK 进行流式解码与合成场景渲染。
- [ADM/BW64 C11 消费](tests/installed_adm_c/README.md)演示使用已安装的 `libooa` 读取与渲染场景。
- [ADM C++ SDK](tests/installed_adm/README.md)：独立安装、文件读取、随机跳转和场景渲染。
- [IAMF/OAR C11 示例](examples/c_iamf_player.c)：通过 `libooa` 选择 presentation、解码与渲染，配套 [独立安装验收](tests/installed_iamf_c/README.md)。
- [IAMF/OAR C++ SDK](tests/installed_iamf/README.md)：独立安装、IAMF 元素读取与 OAR 扬声器、双耳渲染。
- [SDK 构建入口](docs/SDK_BUILD.md)：从本地固定材料构建、测试、安装并验证默认核心或完整 SDK。
- [Python 基础解码封装](docs/PYTHON.md)：通过安装的 libooa 解码基础声道 PCM。
- [音频结果校验](docs/VERIFY_AUDIO.md)：按清单运行 CLI 并与回归或独立参考逐样本比较。
- [C ABI 设计](docs/API_DESIGN.md)：完整目标契约及后续冻结条件。
- [研发路线图](docs/ROADMAP.md)：阶段产物与发布门槛。
- [格式生态与优先级](docs/ECOSYSTEM.md)：ADM/BW64、IAMF/OAR、耳机、HOA 与其他载体的实施顺序。
- [解码器集成](docs/DECODER_INTEGRATION.md)、[E-AC-3 / JOC](docs/formats/eac3-joc.md)、[OAMD](docs/formats/oamd.md)、[原生绑定](docs/formats/joc-scene-binding.md)、[渲染](docs/rendering.md)、[相位模型](docs/algorithms/joc-phase.md)：技术合同、依赖与已核对的范围。
- [验证方案](docs/VALIDATION.md)：语料来源、行为测试与分阶段证据。

## 当前实现

| 模块 | 当前范围 |
| --- | --- |
| `BitReader` | 有界位读取、非字节对齐位范围、跳过和字节对齐 |
| AC-3 / E-AC-3 检查 | 各自的帧长、采样率和声道前缀、连续与任意分块同步帧定界、完整访问单元的子流顺序与块数检查 |
| EMDF | 容器与 payload 配置、精确源位范围、保护字段及未验证状态 |
| 场景帧 | 拥有型 PCM、独立元素/信号身份、具名声道床、原始 ramp 端点和原生 metadata |
| JOC 数学内核 | 已解析量化矩阵的频带展开、逐时隙插值、跨帧历史及对象 QMF 输出 |
| JOC payload | Huffman、dense/sparse 参数及频率差分；缺少 side info 的行保留未确定状态 |
| OAMD v0 | 节目与 slot、原生属性和来源、更新时序、trim/扩展、拥有型原始位范围 |
| OAMD 坐标 | ROOM 距离投影、有限/无穷远、SCREEN 目标变换，保留 speaker/ISF 锚点 |
| 可选 QMF | 固定 64 带分析/合成、流式历史、reset 与尾部，采用标准正文矩阵 |
| 可选 JOC 信号 | 配置 0/1/2 与 48 kHz 配置 3/4 的具名相位模型、原生命名输入、对象分支增益恢复、独立 LFE 对齐、切片交付与 EOF 排空。默认 `encoded_downmix`，可显式选择 ETSI 印刷公式 `etsi_103420`。[增益合同](docs/formats/eac3-joc.md#对象分支的-clip-gain) |
| ISF | 来源/目标身份明确的有符号矩阵、拥有型 setup 和混合场景；[数据与验证](docs/formats/isf.md) |
| 原生房间 renderer | ROOM/SCREEN、三轴尺寸、divergence、zone、snap、源床、真实增益历史与多声道 PCM；默认 [S420/S448 v2](docs/rendering-oamd.md)，可选 [OOA room v1](docs/rendering-ooa-room.md) 提供床/动态 balance 与 ISF 整环恒定增益；C/C++ 可显式选择 [ISF reference v1](docs/rendering-isf-reference.md) 的角向控制工程近似 |
| 原生 JOC 场景 | 已定界载荷关联、逻辑信号/元素身份、拥有型原生属性及精确事件时间 |
| 可选场景 renderer | 已绑定物理点对象、ADM polar 与 Cartesian 增益 ramp、具名床身份与播放参考；7.1.4 和 9.1.6 可输出按身份直送的具名床，ADM 点对象使用其独立的目标集合 |
| 可选 ADM/BW64 | 整数与浮点 PCM、AXML/CHNA、节目选择、唯一 pack 分配、分数采样时间线、分块和 seek。提供 C11 入口与独立实验性 C++ SDK |
| 可选 IAMF/OAR | 独立实验性 C++ SDK；符合[绑定条件](docs/formats/iamf-oar.md#适配器)的极坐标对象与 mono/stereo 声道元素可进入通用场景帧。IAMF 场景元素的系数 PCM 可直接交由 OAR 渲染，通用 HOA 场景绑定尚待实现 |
| 扬声器几何 | 物理坐标换算和具名通道排列；原生 JOC 扬声器目标覆盖 2、6、8、10、12、16 路。9.1.6 支持床、动态对象和 LFE，ISF 在该目标返回 `missing_isf_matrix` |
| 可选 FFmpeg 后端 | 固定源码构建、所选节目至多八个 dependent 与 16 个具名基础 PCM 声道、skip/aux 语法边界导出和元数据事务 |
| 解码会话与 C API | E-AC-3 独立节目 ID 0…7 选择、配置确认、输入背压、EOF 与 reset、独立持有帧、原生及有效属性视图。ABI 1.3 加入 IAMF/OAR，ABI 1.4 加入 ADM 读取和原生场景视图，ABI 1.5 加入 IAMF 描述符目录与 MP4，实际模块能力可查询 |
| 文件 CLI | 本地文件检查、容器选轨、节目选择、PCM 导出及 JSONL 时间/语义报告；E-AC-3/JOC 提供八种原生目标和通用场景的顶前 5.1.2 渲染，IAMF 提供 OAR 扬声器与双耳渲染 |
| 语料清单工具 | 来源和使用条件记录、文件大小与 SHA-256 校验 |

C++ 接口处于实验阶段。ADM 和 IAMF 套件各自安装其公共头文件与库，消费方使用匹配的 C++ 工具链并随套件重新构建。内部 C++ 接口继续随实现演进。CMake 的 `ooa` 静态目标用于核心开发，`ooa_shared` 生成宿主使用的 `libooa`，可选 `ooa_cli` 生成命令行 `ooa`。C 头文件位于 `include/ooa/ooa.h`，当前函数表仍处于预发布验证阶段。EMDF 解析成功表示字段及边界有效，保护算法状态单独报告。对象绑定、原生属性渲染及其他 JOC 语义组合各自按支持范围验收。

## 构建与测试

需要 CMake 3.20+、支持 C++20 的编译器，以及运行测试所需的 Python 3.9+。当前核心只使用 C++ 标准库；测试在本地处理合成数据与临时文件，运行时保持无声执行。

从仓库根目录执行，构建产物保存到源码目录之外：

```sh
cmake -S . -B /tmp/openobjectaudio-build/release -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/openobjectaudio-build/release --parallel
ctest --test-dir /tmp/openobjectaudio-build/release --output-on-failure
```

CTest 注册载体、EMDF、场景、几何、JOC 数学内核及语料清单的行为测试。关闭测试时可设置 `-DBUILD_TESTING=OFF`，此时 Python 依赖也随测试关闭。

Clang、AppleClang 或 GCC 开发构建可同时启用 ASan 和 UBSan：

```sh
cmake -S . -B /tmp/openobjectaudio-build/sanitize \
  -DCMAKE_BUILD_TYPE=Debug -DOOA_ENABLE_SANITIZERS=ON
cmake --build /tmp/openobjectaudio-build/sanitize --parallel
UBSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir /tmp/openobjectaudio-build/sanitize --output-on-failure
```

安装包可用性通过[独立 C11／ctypes 消费工程](tests/installed/README.md)验证。[基础 CI](.github/workflows/core.yml)执行默认核心与迁移后的安装测试；完整后端按固定依赖单独构建，实际平台结果见[验证记录](docs/VALIDATION.md)。

[`tools/build_sdk.py`](docs/SDK_BUILD.md) 用同一套依赖脚本完成默认核心或完整后端的构建、测试、安装与迁移验证，并按内容身份复用依赖：

```sh
python3 tools/build_sdk.py materials --check /path/to/materials
python3 tools/build_sdk.py build --config full --materials /path/to/materials \
  --cache /tmp/ooa-sdk/cache --build /tmp/ooa-sdk/build --install /tmp/ooa-sdk/install
```

可选后端的准备步骤见 [FFmpeg](third_party/ffmpeg/README.md)、[KISS FFT](third_party/kissfft/README.md)、[libear](third_party/libear/README.md)、[ETSI 表数据](third_party/etsi/README.md)、[OAR](third_party/oar/README.md) 和 [libiamf](third_party/iamf/README.md)。给定本地构建与提取目录后，CMake 同时启用对应目标和具名验证项：

```sh
cmake -S . -B /tmp/openobjectaudio-build/full -DCMAKE_BUILD_TYPE=Release \
  -DOOA_FFMPEG_PREFIX=/tmp/ooa-ffmpeg \
  -DOOA_KISSFFT_PREFIX=/tmp/ooa-kissfft \
  -DOOA_LIBEAR_PREFIX=/tmp/ooa-libear \
  -DOOA_ETSI_TABLES_DIR=/tmp/ooa-etsi
cmake --build /tmp/openobjectaudio-build/full --parallel
ctest --test-dir /tmp/openobjectaudio-build/full --output-on-failure
```

`ooa_eac3_backend` 在宿主工作线程交付拥有型基础音频帧，`ooa_qmf` 提供可组合的分析与合成，`ooa_joc_signal` 管理信号重构与排空，`ooa_joc_scene_binding` 交付原生绑定帧，`ooa_renderer` 消费通用已绑定场景，`ooa_oamd_renderer` 消费原生绑定帧。同时给出 `OOA_OAR_PREFIX` 与 `OOA_IAMF_PREFIX` 时，`ooa_iamf_adapter` 读取 IAMF，`ooa_oar_renderer` 经 OAR 渲染，两者供 `libooa` 的 C 接口和 `ooa_iamf_shared` 生成的 `OpenObjectAudioIamf` C++ 套件使用。默认 JOC 参数测试使用独立合成码表，官方表测试作为单独的 CTest 项注册。

## 开发原则

公开标准与可重复的信号验证构成实现依据。成熟基础库按许可作为依赖使用，第三方实现作为对照时保留来源和能力边界。对象重构、语义绑定、空间渲染和用户可见支持状态分别验收。

C++20 是初始核心实现语言。构建产物与下载的外部语料保存在源码目录之外。

## License

Project-authored code is licensed under Apache-2.0. Third-party dependencies and test materials retain their own licenses. Codec patent and trademark rights are separate from the source-code license.
