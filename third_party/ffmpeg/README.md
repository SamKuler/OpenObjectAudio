# 固定 FFmpeg 后端

后端基于 [FFmpeg 9.0.2 官方源码包](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz)，SHA-256 为 `8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e`。本目录保存对该版本的补丁和私有 C 接口；完整源码由构建入口从调用方提供的本地归档解包。

`eac3-observer.patch` 复用 AC-3/E-AC-3 已有语法解析，在 skip/aux 边界交付精确位范围。`ooa_eac3.h` 定义同步借用的回调、packet 坐标与错误处理。调用方在整个解码事务成功后提交数据，并在失败时丢弃候选。

OOA 适配器从完整访问单元选定一个 independent 节目。观察器解码上下文接收该节目的原始同步帧，每组含一个 independent（ID 0…7 或 AC-3 核心）及最多八个从 ID 0 起连续编号的 dependent。私有 BSI 接口返回 AC-3/E-AC-3 的有效声道位置，观察事件携带码流子流 ID 以及同步帧在 packet 中的起点。普通 FFmpeg 解码入口保留 ID 0 规则。

每个编码源分别保存 IMDCT 重叠样本、输出缓冲和噪声状态。启用 `cons_noisegen` 时，噪声种子来自该源同步帧的原始内容，包含子流 ID 和 CRC。按传输位置映射每个 dependent 的平面，可以替换 independent 的同名位置或加入新位置，每组最多输出 16 个具名声道。多个 dependent 同时占用同一位置和多 dependent 组中的双单声道标为 unsupported。

多 dependent 组采用最后 dependent 的 `compr` 与逐块 `dynrng` 作为完整节目的 DRC，各源分别保留 dialnorm。中间 dependent 需要省略压缩词及逐块动态范围词，末 dependent 需要携带压缩词。增益预读复用音频语法解析，skip/aux 回调由各源实际解码时依次交付。显式 mono/stereo 兼容下混使用 independent 的音频。每个同步帧分别校验边界，九个最大尺寸的 E-AC-3 同步帧可组成 36,864 字节的时间组。

补丁在同一音频组的各个已解码同步帧中读取 FFmpeg 解析出的 `eac3_extension_type_a`。任一 E-AC-3 子流置位时，组输出的 codec profile 为 `AV_PROFILE_EAC3_DDP_ATMOS`。每组独立计算，AC-3 核心帧自身贡献零。此标记描述码流声明。JOC、OAMD 及场景重构由各自的处理结果报告。

## 构建

需要 Python 3.12+、C 编译器、make 和 patch。构建入口校验归档，使用独立输出目录，保存补丁、原始来源、完整配置和实际许可证信息。

```sh
python3 tools/build_ffmpeg_backend.py \
  --archive /path/to/ffmpeg-9.0.2.tar.xz \
  --output /tmp/ooa-ffmpeg --jobs 8
cmake -S . -B /tmp/ooa-with-ffmpeg \
  -DCMAKE_BUILD_TYPE=Release -DOOA_FFMPEG_PREFIX=/tmp/ooa-ffmpeg
cmake --build /tmp/ooa-with-ffmpeg --parallel
ctest --test-dir /tmp/ooa-with-ffmpeg --output-on-failure
```

默认配置启用 E-AC-3 decoder、AC-3 parser 和 AAC decoder，采用 scalar 实现进行数值验证。AAC decoder 供 libiamf 解 IAMF 的 AAC-LC 子流：[libiamf 配方](../iamf/README.md)得到本前缀时经固定补丁调用它，与 E-AC-3 后端共用同一份 libavcodec。可通过 `CFLAGS`、`LDFLAGS` 启用 sanitizer；主库和测试需使用相应构建配置。CMake 核对构建记录中的补丁与私有头版本。

## 耦合 AC-3 测试素材

`tests/fixtures/ffmpeg/coupled_core.ac3` 含两个 384 字节的 48 kHz、96 kbit/s AC-3 同步帧。左、右声道分别为 557 Hz 和 733 Hz 的正弦波，LFE 输入为数字静音。该素材用于比较带声道耦合的 2.1 核心单独解码及其与 E-AC-3 dependent 组合时的 PCM。测试直接读取素材。以下命令可使用 FFmpeg 9.0.2（Homebrew 9.0.2_1，Apple clang 21.0.0）重建，SHA-256 为 `a64193dae3931255dcf9c246e55b1eee0c5179c6dc6e5ff919bcd5b42b930b14`。

```sh
ffmpeg -hide_banner -loglevel error -f lavfi \
  -i 'aevalsrc=0.2*sin(2*PI*557*t)|0.2*sin(2*PI*733*t)|0:sample_rate=48000:channel_layout=2.1' \
  -frames:a 2 -c:a ac3 -b:a 96k coupled_core.ac3
```

## 本地文件配置

为新的输出目录指定 `--with-file-io`，即可在同一版本的 FFmpeg 中构建 libavformat。此配置启用 file 协议，AC-3、E-AC-3、MOV/MP4、Matroska 和 WAVE demuxer，以及 float32 little-endian PCM encoder 和 WAVE muxer。网络协议、avdevice 和 FFmpeg 命令行程序均关闭。WAVE demuxer 供测试复读导出结果。

`matroska-padding.patch` 属于本地文件配置。Matroska demuxer 的私有选项 `ooa_export_block_padding` 默认关闭。CLI 启用它后，非零的 Block `DiscardPadding` 以原始带符号纳秒值写入各 lace 的 packet 字典字段 `ooa_discard_padding_ns`。同一 Block 的各 lace 具有相同裁剪值。通用 demuxer 仍通过 `AV_PKT_DATA_SKIP_SAMPLES` 提供 CodecDelay。

`ooa-backend.json` 记录实际配置以及 `matroska-padding.patch`、`libavformat.a` 的 SHA-256。CMake 配置时核对两项散列。安装 CLI 时，`OpenObjectAudio/cli-licenses/ffmpeg.json` 记录其 FFmpeg 输入；核心库的依赖清单只记录实际链接的解码配置。

文件 CLI 使用 [Boost.Program_options](https://www.boost.org/library/1.92.0/program_options/) 解析参数，使用 [Boost.JSON](https://www.boost.org/library/1.92.0/json/) 写入逐行 JSON。两者复用 [libear 依赖记录](../libear/pinned.json) 中固定的 Boost 1.92.0 源码归档和 BSL-1.0 许可。Unix 构建入口调用该归档自带的 Boost.Build，保留实际静态库的哈希、构建参数和许可证。

```sh
python3 tools/build_ffmpeg_backend.py --with-file-io \
  --archive /path/to/ffmpeg-9.0.2.tar.xz --output /tmp/ooa-file-ffmpeg
python3 tools/build_cli_boost.py \
  --archive /path/to/boost-1.92.0-b2-nodocs.tar.xz --output /tmp/ooa-cli-boost
```

在主库构建参数中指定 `OOA_FFMPEG_PREFIX` 和 `OOA_CLI_BOOST_PREFIX` 指向上述目录，目标 `ooa_cli` 生成可执行文件 `ooa`。AddressSanitizer/UndefinedBehaviorSanitizer 使用独立前缀，FFmpeg 通过 `CFLAGS` 和 `LDFLAGS` 配置，Boost 通过 `--sanitizers` 配置。

## 参考编解码器

`--opus-reference` 以同一 FFmpeg 9.0.2 官方源码包构建另一个独立前缀：不打补丁，只启用 FFmpeg 自己的 Opus decoder（不依赖 libopus，SILK 输出经 libswresample 重采样）以及 AAC encoder 与 AAC decoder，关闭 libavformat、程序和汇编优化。Opus decoder 是 IAMF Opus 测试 `ooa.iamf_opus_reference` 的独立参考，用于和 libiamf 内的 libopus 解码同一批压缩数据；AAC encoder 为 IAMF AAC 测试 `ooa.iamf_aac` 编出码流，AAC decoder 解码同一批包，与读取器的输出对照。库、CLI 与安装的 SDK 都不链接这一前缀；两项测试从共享的 IAMF C++ SDK 取读取器，库自身的 FFmpeg 留在该共享库内部。主库构建参数 `OOA_OPUS_REFERENCE_PREFIX` 指向该前缀时（同时需要相应编码的 `OOA_IAMF_PREFIX`）才生成这些测试；`ooa-backend.json` 的 `opus_reference` 为 `true`。

```sh
python3 tools/build_ffmpeg_backend.py --opus-reference   --archive /path/to/ffmpeg-9.0.2.tar.xz --output /tmp/ooa-opus-reference
```

## 许可与来源

FFmpeg 保留原项目身份与版权。本目录的 FFmpeg 修改和私有后端头按 LGPL-2.1-or-later 提供；OOA 的 Apache-2.0 许可用于其原创核心和适配代码。当前最小构建报告为 LGPL-2.1-or-later。实际组合以构建记录及依赖闭包为准。[FFmpeg 许可说明](https://ffmpeg.org/legal.html)

每个输出目录保留对应的 FFmpeg 源码、补丁、`COPYING.LGPLv2.1`、configure 命令和 `ooa-backend.json`。正式二进制分发另行完成对应源码、许可和链接方式的发布验收。
