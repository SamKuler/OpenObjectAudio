# OAR 渲染器依赖

私有 IAMF/OAR 模块使用 liboar 及其双耳渲染器（OBR）的静态库。liboar 固定在 libiamf 2.0.1 的 OAR 子模块提交 `a7a5cc8`，选择原因见[格式范围与依赖评估](../../docs/formats/iamf-oar.md#渲染器oar-的版本与接入)。版本、来源、归档散列与许可见 [pinned.json](pinned.json)。

配方需要 CMake 3.28+ 与 C11/C++20 编译器，只读取本地归档。OBR 的 CMake 以 Git 地址声明 Abseil、GoogleTest、Eigen 与 PFFFT；CMake 以每个名称的第一次声明为准，本配方先用固定归档声明这些名称，OBR 随后的获取即解析到本地归档，不访问网络。OBR 与 IAMF 双耳混音器共用同一套 Eigen 头文件，均定义 `EIGEN_MPL2_ONLY`；GoogleTest 只满足 OBR 测试辅助库的声明，不参与构建。

```sh
cmake -S third_party/oar -B build/oar-deps -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/path/to/oar-prefix \
  -DOAR_ARCHIVE=/path/to/oar-a7a5cc8.tar.gz \
  -DABSEIL_ARCHIVE=/path/to/abseil-cpp-20250512.1.tar.gz \
  -DGOOGLETEST_ARCHIVE=/path/to/googletest-1.17.0.tar.gz \
  -DPFFFT_ARCHIVE=/path/to/pffft-0aec032.tar \
  -DEIGEN_ARCHIVE=/path/to/eigen-3147391.tar.gz
cmake --build build/oar-deps --parallel
cmake --install build/oar-deps
```

从 GitHub 镜像获取 PFFFT 的固定提交并生成构建归档，按 `pinned.json` 中的 `archive_sha256` 校验。[Bitbucket 上游](https://bitbucket.org/jpommier/pffft) · [GitHub 镜像](https://github.com/bungee-audio-stretch/pffft)

```sh
git init pffft && cd pffft
git fetch --depth 1 https://github.com/bungee-audio-stretch/pffft.git 0aec0327a6912e1a0ec5326eef737c2ce19bc836
git -c core.autocrlf=false -c core.eol=lf archive --format=tar \
  --prefix=pffft-0aec0327a6912e1a0ec5326eef737c2ce19bc836/ \
  0aec0327a6912e1a0ec5326eef737c2ce19bc836 > pffft-0aec032.tar
```

前缀内容：

- `lib/`：`oar`、`obr_capi`、`obr`、`pffft` 静态库，以及 Abseil 的静态库与 CMake 包（`lib/cmake/absl`）；
- `include/oar/`：liboar 公开头文件；`include/oar/internal/` 包含 libiamf 编译所需的公共容器与峰值限幅头，以及 IAMF 双耳混音所需的 OAR 元数据、OBR、PFFFT 与 Eigen 头。它们仅用于构建，SDK 的公开头文件独立于这些接口。旧私有前缀需重新构建 liboar，再用新前缀构建 libiamf；
- `ooa-oar.json`：固定记录（其中 Eigen 一项写全版本、提交、来源、归档 SHA-256 与许可，不再指向源码树中的 libear 记录）、按链接顺序列出的库、OBR 使用的 Abseil 组件，以及库（含 Abseil 静态库）与头文件的 SHA-256。OOA 配置时逐一核对这些摘要，并把这些文件列为重新配置的依赖：前缀中任一受核对的文件改变后，下一次增量构建会重新核对并报告两个摘要；
- `share/licenses/`：liboar 的 LICENSE 与 PATENTS、Abseil 的 Apache-2.0、Eigen 的 MPL-2.0 与其许可说明 `COPYING.README`，以及含 FFTPACKv5 许可的 `pffft.h` 文件头；`share/ooa-oar/pinned.json`。

liboar 与 libiamf 使用 BSD-3-Clause-Clear 与 AOM 专利许可 1.0。三种双耳配置的滤波器系数嵌在 liboar 源码中，随同一许可分发；OAR 规范与仓库均未说明其测量来源数据集。[binaural-filters.json](binaural-filters.json) 列出各配置的文件、格式、声道映射与 SHA-256，由 `ooa.binaural_filters` 与实际链接的数据核对；更新固定提交时须一并更新。
