# OpenObjectAudio

Open-source object audio decoding, scene representation and spatial rendering.

OpenObjectAudio（`libooa`）把音频码流解码为带时间戳的场景帧。应用可以读取每路 PCM、声道或对象身份、位置和增益，也可以把场景渲染到扬声器或耳机。

**0.3.0 开发预览 · C++20 · 核心 C ABI 1.135 · 文件 C ABI 1.8 · 传输 C ABI 1.10**

[支持矩阵](docs/SUPPORT.md) · [SDK 构建](docs/SDK_BUILD.md) · [C 接口](docs/HOST_API.md) · [Python](docs/PYTHON.md) · [示例](examples/README.md)

## 快速开始

[SDK 发行构建](docs/SDK_BUILD.md)和 [Homebrew、APT 配方](docs/DISTRIBUTION.md)默认采用 **Full**，包含空间渲染和文件接口。核心库原生解码 AC-3、E-AC-3、DTS 及 IAMF AAC-LC。文件库和 CLI 共用[原生读取器](docs/SDK_BUILD.md#原生文件读取)解析 MOV、MP4 和 Matroska。CLI 还可直接读取 AC-3 / E-AC-3 裸流和 WAVE。标准构建和运行均无需 FFmpeg。

在 macOS 或 Linux 上，按[构建说明](docs/SDK_BUILD.md)安装工具链后，可以从源码构建 Full。从标准文档提取解码表需要 Poppler 的 `pdftotext`。材料脚本优先复用[校验合格的 DTS 测量表](docs/SDK_BUILD.md#adpcm高频-vq-和-xll-低频参考)，仅在缺表时编译 dcadec 0.2.0 进行测量。备齐材料后可离线构建。

```sh
bash packaging/fetch_materials.sh ../ooa-materials
python3 tools/build_sdk.py build --materials ../ooa-materials --cache ../ooa-cache \
    --build ../ooa-build --install ../ooa-install
export PATH="$PWD/../ooa-install/full-release/bin:$PATH"
ooa capabilities
```

### 按需扩展 Core

Core 的 `ooa` 可从 MP4、MOV 和 Matroska 中列出音轨、提取压缩流并读取 TrueHD。安装方式见[原生文件读取](docs/SDK_BUILD.md#原生文件读取)。

| Core 选项 | 增加的能力 |
| --- | --- |
| [`--with-iamf`](docs/SDK_BUILD.md#iamf-与-oar) | IAMF、OAR 和原生 AAC-LC，另含 LPCM、Opus 和 FLAC |
| `--with-mpegh-fd` | 基于 KISS FFT 的 MPEG-H 频域解码 |
| `--native-eac3` | AC-3 / E-AC-3、JOC 场景和扬声器渲染，含 MPEG-H FD |
| `--with-dts-core` 或 `--with-dts-vq` | [DTS 原生自动选型](docs/formats/dts.md#原生声道自动选择)，覆盖范围取决于构建时的解码表 |

### 轻量开发构建

直接运行 CMake 会构建 Core，提供 TrueHD 读取、DTS-UHD XLL 解码、场景模型和码流工具。需要 CMake 3.20+ 和 C++20 编译器，测试另需 Python 3.9+。

```sh
cmake -S . -B ../ooa-build -DCMAKE_BUILD_TYPE=Release
cmake --build ../ooa-build --config Release --parallel
ctest --test-dir ../ooa-build -C Release --output-on-failure
cmake --install ../ooa-build --config Release --prefix ../ooa-sdk
```

### 查看已安装库的能力

[C11 示例](examples/c_capabilities.c) 输出一行 JSON，列出实际加载的库路径、ABI 版本和可用模块。

```sh
cmake -S examples -B ../ooa-examples -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PWD/../ooa-sdk"
cmake --build ../ooa-examples --config Release --target ooa_c_capabilities
../ooa-examples/ooa_c_capabilities
```

以上路径适用于单配置生成器。使用 Visual Studio 等多配置生成器时，可执行文件通常在 `Release` 子目录下。

## 选择构建配置

[SDK 构建工具](docs/SDK_BUILD.md) 按用途提供四种配置。AC-4、DTS-UHD ACE 等可选解码器需另行启用。

| 配置 | 主要用途 |
| --- | --- |
| `full`（默认发行） | 在 `read` 基础上增加空间渲染、双耳输出和 IAMF/OAR |
| `core` | 读取 TrueHD 和 DTS-UHD XLL，通过 C 接口访问场景帧 |
| `adm-read` | 读取 ADM/BW64 文件和 S-ADM 帧 |
| `read` | 在文件解码和容器解复用后获取源信号与元数据，支持 JOC、DTS、MPEG-H FD 和 ADM |

### 渲染一段 5.1 音频

按[构建说明](docs/SDK_BUILD.md)准备依赖，构建 `full` 并把安装目录的 `bin` 加入 `PATH`。下面的命令将[仓库自带的 E-AC-3 样本](tests/c_api_room.ec3)渲染成六声道 WAV，逐帧时间和声道顺序写入 `room.wav.jsonl`。

```sh
ooa capabilities --library-path
ooa inspect tests/c_api_room.ec3
ooa check tests/c_api_room.ec3 --target 5.1
ooa render tests/c_api_room.ec3 --target 5.1 --output room.wav
```

[`ooa check`](docs/HOST_API.md#e-ac-3joc-逐帧渲染预检) 连续解码选定的 JOC 节目，逐帧试算布局和算法，只写 JSONL。C 和 Python 也可以对持有的[场景帧执行预检](docs/HOST_API.md#单帧渲染能力)。

### 按扬声器位置渲染

Full 构建可直接使用 [22.2 布局文件](examples/layouts/22.2.json)。数组顺序决定输出声道顺序。

```sh
ooa render tests/c_api_room.ec3 --layout-file examples/layouts/22.2.json -o room-222.wav
ooa render movie.mkv --layout-file examples/layouts/22.2.json -o movie-222.wav
ooa truehd render --layout-file examples/layouts/22.2.json movie.mkv room-222.f32le
```

## 格式支持

[支持矩阵](docs/SUPPORT.md)列出声道解码、对象重构和空间渲染的范围。[路线图](docs/ROADMAP.md#对象音频功能与验收缺口)列出待实现的功能和验收依据。[扬声器布局](docs/SUPPORT.md#扬声器布局)按渲染路径列出。JOC 和 TrueHD 第四呈现提供 14 种预设，另可用[自定义几何](docs/rendering-oamd.md#极坐标输出)输出 1–64 路。[通用场景自定义阵列](docs/rendering.md#通用场景自定义阵列)覆盖声道床、点源和 HOA。

| 格式 | 可用路径与边界 |
| --- | --- |
| [AC-3 / E-AC-3 / JOC](docs/formats/eac3-joc.md) | 独立节目选择、[半采样率 E-AC-3](docs/formats/eac3-joc.md#半采样率互通)、六档采样率的 [JOC 环绕相位重构](docs/algorithms/joc-phase.md)及 [OAMD 场景绑定](docs/formats/joc-scene-binding.md) |
| [TrueHD](docs/formats/truehd.md) | 兼容呈现最高 192 kHz，可读取[带 AC-3 伴随帧的文件](docs/formats/truehd.md#交织的-ac-3-伴随帧)。[MKV、普通和分片 MP4](docs/formats/truehd.md#文件工具与容器)支持跨包重组。`ooa truehd seek` 可[跨 MKV 节目读取](docs/formats/truehd.md#跨节目读取-mkv)。宿主可通过 [C 和 Python](docs/HOST_API.md#truehd-宿主分段供给) 逐块送入 DASH 媒体段。第四呈现支持 [48、96 kHz 源信号](docs/formats/truehd.md#第四呈现的源信号)及[扬声器渲染](docs/HOST_API.md#truehd-扬声器时钟)，支持头部跟踪和 [48 kHz 双耳输出](docs/formats/truehd.md#耳机输出)。[外部滤波器](docs/formats/truehd.md#外部双耳滤波器)可保留 96 kHz 原采样率，CLI 可选[直接加载 SOFA](docs/formats/truehd.md#从-sofa-文件渲染)。MKV/MKA 可[选段或连续导出](docs/FILE_IO.md#matroska-中的独立节目) |
| [DTS / DTS-HD](docs/formats/dts.md) | Core、ES、96/24、Express、HRA、MA、[最多 25 路的外置 XXCH 声道床](docs/formats/dts-independent.md#外置-xxch-的-12-至-25-路声道床)、[独立 XLL 空间呈现](docs/formats/dts.md#独立-xll-空间呈现)、[XLL Lo/Ro 下混](docs/formats/dts.md#xll-主声道-loro-下混)、多节目选择、[多资产混音](docs/formats/dts.md#exss-0-多资产混音)与[跨段换轨](docs/formats/dts.md#分段切换混音资产)。Core、ES、96/24、HRA、MA、独立 XLL 和 Express 支持[停用预卷](docs/formats/dts.md#混音资产的停用预卷)。另支持最多 64 路 XLL 矩阵输入、双频带 [XLL 替换组](docs/formats/dts.md#xll-替换声道集)和 MOV 重复、倒序及重叠剪辑。CLI 支持[附加独立节目](docs/formats/dts.md#附加独立节目)和 DTS-HD [分支播放](docs/formats/dts.md#分支播放)。Full 和 Read 默认启用原生解码器 |
| [DTS-UHD XLL](docs/formats/dts-uhd-objects.md) | 声道床、点对象、Ambisonics、交互控制及随机访问。[PSR](docs/formats/dts-uhd-objects.md#近场与扩散) 支持 5.1、7.1、5.1.4 和 7.1.4。可用[无声宿主示例](examples/README.md#dts-uhd-对象播放队列)测量解码、渲染与回调交付 |
| [DTS-UHD ACE](docs/formats/dts-uhd.md) | `--with-dts-ace` 启用实验性声道混合解码，支持独立 LFE 流、[跨流集声道重分组](docs/formats/dts-uhd.md#流集切换)与[同步换布局](docs/formats/dts-uhd.md#同步换布局)。多对立体声可用[同步参考片段校准声道顺序](docs/formats/dts-uhd.md#用参考波形校准声道顺序)，在裸流、MKV、MP4 和分片 MP4 中按[校准结果跳转](docs/formats/dts-uhd.md#从校准结果读取区间)。封装轨道可按[影片时间轴读取](docs/formats/dts-uhd.md#影片剪辑与分段校准) |
| [AC-4](docs/formats/ac4.md) | `--with-ac4-asf` 支持声道、[动态对象深度变换](docs/formats/ac4-oamd.md#前后坐标变换)、[按播放屏幕计算衰减](docs/formats/ac4-oamd.md#按播放屏幕计算-trim)、[多子流的声床、ISF 与动态对象](docs/formats/ac4.md#多子流直接对象)、[单路 LFE](docs/formats/ac4.md#直接对象的独立-lfe) 和[同床双低频](docs/formats/ac4.md#直接声床中的双低频)。CLI 支持[混合主节目与解说](docs/formats/ac4.md#主节目与解说混合)，C 和 Python 通过 `libooa_io`（文件 ABI 1.2 起）调用。`--with-ac4-ajoc` 增加 [A-JOC 重构](docs/formats/ac4-ajoc.md)，可分别绑定下混与上混的[声床、ISF 和动态对象](docs/formats/ac4-ajoc.md#信号身份)。直接对象与 Full A-JOC 可读取[分布床](docs/formats/ac4-oamd.md#分布床)与[按布局和吸附位置调整增益](docs/formats/ac4-oamd.md#按吸附目标计算-trim)，按需启用[最多 30 路全频信号](docs/formats/ac4-oamd.md#全频信号上限)。支持[同组直接编码与 A-JOC](docs/formats/ac4-ajoc.md#同组直接编码与-a-joc)和[声道组与对象组同步输出](docs/formats/ac4-ajoc.md#声道组与信号来源)，含[主节目双低频](docs/formats/ac4-ajoc.md#主节目的双低频)。Python 可选[双耳监听](docs/formats/ac4-scene.md#双耳输出) |
| [MPEG-H](docs/formats/mpegh-main.md) | [定长和变长提示音](docs/formats/mpegh-earcon.md#帧长与尾部裁剪)、48 kHz LC 和 [Baseline 1–4](docs/formats/mpegh-main.md#baseline-profile) 频域子集、[灵活声床](docs/formats/mpegh-main.md#灵活声床)、[22.2 预设与显式声道顺序](docs/formats/mpegh-main.md#声道组和扬声器顺序)、[独立声床分组](docs/formats/mpegh-main.md#保留各声床的分组边界)、[多组被动下混](docs/formats/mpegh-main.md#多个声道组的下混)或[主动下混](docs/formats/mpegh-main.md#主动下混)及[58 带输入均衡](docs/formats/mpegh-main.md#输入均衡器)、[多组动态对象](docs/formats/mpegh-main.md#多对象组)和 HOA。[提示音](docs/formats/mpegh-earcon.md)可单独导出、按节目和电影时间轴对齐或混入声床。独立帧可[从预卷恢复对象轨迹](docs/formats/mpegh-main.md#预卷中的对象轨迹)。检查器可[跨帧提取元数据](docs/formats/mpegh.md#oam-与-hoa-原始载荷)，解码器可显式按[末片时钟](docs/formats/mpegh-main.md#跨-au-元数据时钟)更新 OAM 和固定环境 HOA。相依长窗的[频域预测](docs/formats/mpegh-main.md#频域预测)需本地系数表，[空间预测](docs/formats/mpegh-main.md#全带空间预测)需方向表。LC 可[联合输出声床、对象与 HOA](docs/formats/mpegh-main.md#对象与-hoa-联合输出)，支持[整场增益和组切换](docs/formats/mpegh-main.md#声场交互)、[带内交互](docs/formats/mpegh-main.md#带内用户交互)和[交互响度补偿](docs/formats/mpegh-main.md#交互响度补偿)。[LC 单双声道时域核心](docs/formats/mpegh-td.md)为单独构建的可选目标 |
| [ADM / BW64 / S-ADM](docs/formats/adm-bw64.md) | 节目选择、对象与扬声器绑定、[增益、静音和位置交互](docs/formats/adm-bw64.md#对象交互)、矩阵、[HOA 分段增益](docs/formats/adm-bw64.md#hoa-分段增益)和逐帧更新。C++ SDK 支持 [S-ADM 分片重排](docs/formats/adm-bw64.md#离线接收)和[异步时钟校准](docs/formats/adm-bw64.md#异步采集的时钟读数)、[分段录制接续](docs/formats/adm-bw64.md#分段录制) |
| [IAMF / OAR](docs/formats/iamf-oar.md) | 从原始流或 MP4 选择混音呈现，输出元素 PCM、[15 种扬声器布局](docs/formats/iamf-oar.md#oar-渲染器)或[双耳混音](docs/formats/iamf-oar.md#双耳混音与尾部增益)。支持[帧间切换扬声器布局](docs/formats/iamf-oar.md#扬声器目标切换)。文件渲染可[跨样本项切换输入布局和帧长](docs/formats/iamf-oar.md#样本项切换)。支持[单层扩展码 0–19](docs/formats/iamf-oar.md#扩展扬声器布局)、[换层与恢复上一呈现](docs/formats/iamf-oar.md#播放游标)、[单向流多呈现同时输出与切换](docs/formats/iamf-oar.md#单向字节流换层)及[外部双耳滤波器](docs/HOST_API.md#oar-外部双耳滤波器) |

## 码流与传输

统一入口 `ooa` 可在构建目录直接运行，也可通过 `stream-tools` 组件[单独安装](docs/TRANSPORT_API.md#安装与链接)。`ooa capabilities` 报告当前库的能力。

```sh
../ooa-build/ooa pack eac3 tests/c_api_room.ec3 room.iec
../ooa-build/ooa hdmi --inspect room.iec
```

- [DTS-UHD 同步定位](docs/HOST_API.md#dts-uhd-裸流同步定位)使用 `ooa streams inspect dts-uhd-sync INPUT` 查找可重新接入的位置。
- [ACE 参考波形校准](docs/formats/dts-uhd.md#联合校准解码配置与声道顺序)可联合选择解码配置和声道顺序。[位分配诊断](docs/formats/dts-uhd.md#向量分区与顶端频带)可在 `ooa streams decode dts-ace` 后加 `--ace-trace FILE`，将各编码流的分配和失败位点写入新的 JSONL 文件。
- [文件混音与分支播放](docs/FILE_IO.md#文件混音与分支播放)支持 AC-4 解说、DTS ExSS 外部节目和 DTS-HD 分支路径。C 和 Python 均可按块接收 PCM。
- [传输接口](docs/TRANSPORT_API.md)支持按帧读取载波及按采集时钟恢复 DTS Type IV，区分[暂停与停送](docs/TRANSPORT_API.md#stop-与预取恢复对照)。C 宿主和 `ooa unpack` 均可[恢复 AC-3、E-AC-3 与 TrueHD](docs/TRANSPORT_API.md#按周期恢复压缩音频)。TrueHD 使用 MAT 1.0 载荷，[WASAPI](docs/formats/wasapi.md) 可显式选择 DD+ 或 DD+ Atmos，按输出周期核对 JOC 和声道位置。[CoreAudio](docs/formats/hdmi.md#时钟与中断) 可在停止时取得续播时钟。HDMI 设备互通仍需实机验证，实时 MAT 2.0 对象编码尚未实现。

## 开发文档

[架构](docs/ARCHITECTURE.md) · [渲染与布局](docs/rendering.md) · [宿主示例](examples/README.md) · [兼容性验收](docs/ABI_ACCEPTANCE.md) · [验证记录](docs/VALIDATION.md) · [路线图](docs/ROADMAP.md)

## License

Project-authored code is licensed under [Apache-2.0](LICENSE). Third-party dependencies and test materials retain their own licenses. Codec patent and trademark rights are separate from the source-code license.
