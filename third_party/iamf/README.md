# IAMF 解码依赖

私有 IAMF 适配器使用 libiamf 2.0.1 的静态库。libiamf 仓库的完整标签树带有约 5 GB 一致性测试素材，固定材料因此只取解码器源码目录 `code/`，以固定提交的 `git archive` 普通 tar 提供。版本、来源、散列与许可见 [pinned.json](pinned.json)，接点评估见[格式范围与依赖评估](../../docs/formats/iamf-oar.md)。

```sh
git init libiamf && cd libiamf
git remote add origin https://github.com/AOMediaCodec/libiamf.git
git fetch --depth 1 --filter=blob:none origin 63cafdd9b2d7bdba08cfeec2f008718198d7362e
git sparse-checkout set --no-cone '/.gitattributes' /code/
git -c core.autocrlf=false checkout 63cafdd9b2d7bdba08cfeec2f008718198d7362e
GIT_NO_LAZY_FETCH=1 git -c core.autocrlf=false -c core.eol=lf archive \
  --worktree-attributes --format=tar --prefix=libiamf-2.0.1/ \
  63cafdd9b2d7bdba08cfeec2f008718198d7362e code > libiamf-2.0.1-code.tar
```

`--worktree-attributes` 从稀疏工作区读取属性，归档阶段无需拉取测试向量。生成的 tar 应与 [pinned.json](pinned.json) 的 `archive_sha256` 一致。

配方需要 CMake 3.28+、C11 编译器与 [OAR 前缀](../oar/README.md)。配置时核对 OAR 版本以及 `pinned.json` 中的源码与补丁摘要。OOA 只编译一份 liboar，供 libiamf 和渲染器共用。

| 补丁 | 用途 |
| --- | --- |
| [observer.patch](observer.patch) | 为所选 mix presentation 提供渲染前的元素信号 |
| [flac-bounds.patch](flac-bounds.patch) | 按回调缓冲区容量分批读取 FLAC |
| [pending-frames.patch](pending-frames.patch) | 释放尚未收齐的时间单元及子流帧 |
| [scalable-layers.patch](scalable-layers.patch) | 按布局分量选层，应用输出增益与重建增益，按 L、R 顺序交付布局 9 的双耳信号 |
| [aac-planar.patch](aac-planar.patch) | 直接接收浮点平面，补齐 7350 Hz 和 12000 Hz 两档采样率 |

解码器启用 LPCM（`ipcm`）、Opus 与 FLAC，设置 `OOA_NATIVE_AAC=ON` 时另启用 AAC-LC。Opus 由 [libopus 1.5.2](https://opus-codec.org/) 的官方发布包构建（版本、来源与 SHA-256 记在 `pinned.json` 的 `dependencies.opus`，另见 Xiph 的 [SHA256SUMS](https://downloads.xiph.org/releases/opus/SHA256SUMS.txt)）：只构建静态库，不构建程序、测试与包配置文件，关闭 SIMD 内建函数，各机器运行同一份 C 代码。FLAC 由 [libFLAC 1.5.0](https://xiph.org/flac/) 的官方发布包构建（`dependencies.flac`，另见 Xiph 的 [SHA256SUMS](https://downloads.xiph.org/releases/flac/SHA256SUMS.txt)）：只构建 C 静态库，不带 Ogg、程序、测试、文档与包配置文件，单线程且不用汇编例程；libiamf 以 `CONFIG_FLAC_CODEC` 编译。

开启 [AAC-LC](../../docs/formats/iamf-oar.md#aac) 时，libiamf 以 `CONFIG_AAC_CODEC` 编译，保留多流接口声明。最终链接由 [OOA 适配器](../../src/aac/iamf.cpp)实现这些入口。顶层工程需提供双精度 `OOA_KISSFFT_PREFIX`。SDK 脚本通过 `--with-iamf` 自动选择所需的依赖。

```sh
cmake -S third_party/iamf -B build/iamf-deps -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/path/to/iamf-prefix \
  -DIAMF_ARCHIVE=/path/to/libiamf-2.0.1-code.tar -DOPUS_ARCHIVE=/path/to/opus-1.5.2.tar.gz \
  -DFLAC_ARCHIVE=/path/to/flac-1.5.0.tar.xz -DOAR_PREFIX=/path/to/oar-prefix \
  -DOOA_NATIVE_AAC=ON  # 可选：解 AAC-LC
cmake --build build/iamf-deps --parallel
cmake --install build/iamf-deps
```

前缀中的 `ooa-iamf.json` 记录静态库、头文件、OAR 依赖摘要及编码列表。启用 AAC-LC 时，`codecs` 包含 `mp4a`，`aac_backend` 为 `ooa`。消费方按 `ooa-iamf.json` 和 `ooa-oar.json` 的顺序链接静态库，并在启用 AAC 时链接原生解码器与 KISS FFT。依赖许可和补丁分别位于 `share/licenses` 与 `share/ooa-iamf`。
