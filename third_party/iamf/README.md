# IAMF 解码依赖

私有 IAMF 适配器使用 libiamf 2.0.1 的静态库。libiamf 仓库的完整标签树带有约 5 GB 一致性测试素材，固定材料因此只取解码器源码目录 `code/`，以固定提交的 `git archive` 普通 tar 提供。版本、来源、散列与许可见 [pinned.json](pinned.json)，接点评估见[格式范围与依赖评估](../../docs/formats/iamf-oar.md)。

```sh
git init libiamf && cd libiamf
git fetch --depth 1 --filter=blob:none https://github.com/AOMediaCodec/libiamf.git 63cafdd9b2d7bdba08cfeec2f008718198d7362e
git sparse-checkout set --no-cone code
git -c core.autocrlf=false checkout 63cafdd9b2d7bdba08cfeec2f008718198d7362e
git -c core.autocrlf=false -c core.eol=lf archive --format=tar --prefix=libiamf-2.0.1/ \
  63cafdd9b2d7bdba08cfeec2f008718198d7362e code > libiamf-2.0.1-code.tar
```

配方需要 CMake 3.28+ 与 C11 编译器，以及 [OAR 配方](../oar/README.md)安装的前缀。libiamf 自身的 CMake 会下载编码库并构建其 OAR 子模块；本配方不使用它，而是应用固定补丁 [observer.patch](observer.patch)（为所选 mix presentation 增加渲染前观察回调，见[适配器](../../docs/formats/iamf-oar.md#适配器)）、[flac-bounds.patch](flac-bounds.patch)（FLAC 封装的读取与帧不越出其缓冲，见 [FLAC](../../docs/formats/iamf-oar.md#flac)）、[scalable-layers.patch](scalable-layers.patch)（按布局分量选择可伸缩声道层，按所选层应用 output gain 与 recon gain，见[可伸缩声道元素](../../docs/formats/iamf-oar.md#可伸缩声道元素)）与 [aac-ffmpeg.patch](aac-ffmpeg.patch)（AAC-LC 改由 FFmpeg 的 AAC 解码器解码，见 [AAC](../../docs/formats/iamf-oar.md#aac)），SHA-256 记在 `pinned.json` 的 `patches_sha256`，再把 `code/src` 与 wav 写出器编译为静态库 `iamf`，链接时与 OAR 前缀中的同一份 liboar 配合。配置时核对 OAR 前缀的提交与 libiamf 2.0.1 的子模块提交一致。

解码器启用 LPCM（`ipcm`）、Opus 与 FLAC，给出 FFmpeg 前缀时另启用 AAC-LC。Opus 由 [libopus 1.5.2](https://opus-codec.org/) 的官方发布包构建（版本、来源与 SHA-256 记在 `pinned.json` 的 `dependencies.opus`，另见 Xiph 的 [SHA256SUMS](https://downloads.xiph.org/releases/opus/SHA256SUMS.txt)）：只构建静态库，不构建程序、测试与包配置文件，关闭 SIMD 内建函数，各机器运行同一份 C 代码。FLAC 由 [libFLAC 1.5.0](https://xiph.org/flac/) 的官方发布包构建（`dependencies.flac`，另见 Xiph 的 [SHA256SUMS](https://downloads.xiph.org/releases/flac/SHA256SUMS.txt)）：只构建 C 静态库，不带 Ogg、程序、测试、文档与包配置文件，单线程且不用汇编例程；libiamf 以 `CONFIG_FLAC_CODEC` 编译。AAC-LC 只在给出 `FFMPEG_PREFIX` 时构建：该前缀由 [tools/build_ffmpeg_backend.py](../../tools/build_ffmpeg_backend.py) 构建且含 AAC decoder，配置时核对其构建记录；libiamf 以 `CONFIG_AAC_CODEC` 编译补丁后的 AAC 封装，只用该前缀的头文件，libavcodec 与 libavutil 由消费方在 libiamf 之后链接。不给时 AAC 不构建，相应流在适配器中以原因拒绝。

```sh
cmake -S third_party/iamf -B build/iamf-deps -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/path/to/iamf-prefix \
  -DIAMF_ARCHIVE=/path/to/libiamf-2.0.1-code.tar -DOPUS_ARCHIVE=/path/to/opus-1.5.2.tar.gz \
  -DFLAC_ARCHIVE=/path/to/flac-1.5.0.tar.xz -DOAR_PREFIX=/path/to/oar-prefix \
  -DFFMPEG_PREFIX=/path/to/ffmpeg-prefix  # 可选：解 AAC-LC
cmake --build build/iamf-deps --parallel
cmake --install build/iamf-deps
```

前缀包含 `lib/iamf`、`lib/opus` 与 `lib/FLAC` 静态库、`include/iamf/` 的公开头文件（含补丁新增的 `IAMF_observer.h`）、`include/opus/` 与 `include/FLAC/`、`ooa-iamf.json`（固定记录及其中的解码编码列表、所用 OAR 前缀收据的 SHA-256，解 AAC-LC 时另有所用 FFmpeg 前缀构建记录的 SHA-256，以及库与头文件的 SHA-256）、`share/licenses/libiamf/`（LICENSE、PATENTS、Speex 重采样器与 wav 写出器的随附许可）、`share/licenses/opus/COPYING`（BSD-3-Clause）、`share/licenses/flac/COPYING.Xiph`（BSD-3-Clause）和 `share/ooa-iamf/` 下的 `pinned.json` 与所用补丁。消费方按 `ooa-iamf.json` 与 `ooa-oar.json` 的链接列表依次链接 libiamf、libopus、libFLAC 与 liboar，解 AAC-LC 时其后再链接所记 FFmpeg 前缀的 libavcodec 与 libavutil；适配器只接受收据所列的编码。
