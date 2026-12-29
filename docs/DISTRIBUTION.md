# Homebrew 和 APT 发行

Homebrew 和 APT 默认使用 [Full 配置](SDK_BUILD.md)，提供解码、空间与双耳渲染、IAMF/OAR、ADM、[文件接口](FILE_IO.md)、传输库、C11 头文件、CMake 配置、Python 绑定和命令行程序 `ooa`。可选实验解码器和需本地授权表的扩展按[支持矩阵](SUPPORT.md)单独启用。

两个配方都调用 `tools/build_sdk.py prepare`，从已校验的源码生成 CMake 初始缓存。文件组件和 CLI 共用原生 MOV、MP4 与 Matroska 读取器。构建机需提供 Poppler。准备[原生 DTS 测量表](SDK_BUILD.md#adpcm高频-vq-和-xll-低频参考)时可复用已校验的结果，或临时编译 dcadec 0.2.0 测量。两个配方从材料准备到运行均无需 FFmpeg。对外分发前应核对[第三方组件与标准表的分发条件](DISTRIBUTION_AUDIT.md)并准备对应源码材料。

下列流程在本地生成发行材料。[安装测试](../.github/workflows/distribution.yml)在临时环境中验证包和调用方。对外发行需要可访问的源码归档、独立 tap 或签名 APT 仓库。

## 0.3.0 开发预览与源码归档

[VERSION](../VERSION) 给出 SDK 三段版本号。CMake 工程、动态库文件、安装摘要和 `ooa --version` 均使用该版本。预览序号来自 [Debian changelog](../packaging/debian/changelog) 首条记录。两种包管理器均将预览版本排在对应正式版本之前。

| 阶段 | 源码包版本 | Homebrew 安装版本 | Debian 版本 |
| --- | --- | --- | --- |
| 当前预览 | `0.3.0-preview2` | `0.3.0-pre2` | `0.3.0~preview2-1` |
| 同预览的打包修订示例 | `0.3.0-preview2-r2` | `0.3.0-pre2_1` | `0.3.0~preview2-2` |
| 正式版示例 | `0.3.0` | `0.3.0` | `0.3.0-1` |

预览功能变更递增 `preview` 序号。只调整打包时递增 Debian 末尾的修订号，Homebrew 的 `revision` 从 0 开始，取该修订号减一。换预览或 SDK 版本时，Debian 修订号重新从 1 开始。已有版本的归档和二进制包保留原始字节。

`libooa` 和 `libooa_io` 的 SONAME 主版本保持 0，`libooa_transport_host` 保持 1。旧 C 宿主通过各自的版本化函数表协商功能。重新配置构建时，使用 `find_package(OpenObjectAudio 0.3.0 EXACT CONFIG REQUIRED)`。实验性 ADM 和 IAMF C++ SDK 的库名包含完整版本号，升级时以匹配的头文件与共享库重新编译。

从拟打包的干净 Git 检出目录执行。以下命令在新目录中生成源码归档和 SHA-256 校验文件，后续两套配方使用这份归档。

```sh
OUT="$(mktemp -d)"
ARCHIVE="$(python3 -B packaging/source_archive.py --output "$OUT")"
(cd "$OUT" && shasum -a 256 -c *.sha256)
```

[归档工具](../packaging/source_archive.py) 导出 HEAD 跟踪的文件，保留 Git 提交 ID、时间戳和可执行位，固定文件权限掩码与 gzip 头。同一提交在相同 Git、Python 与压缩库环境下可以逐字节复现。用 `tools/build_sdk.py materials --config full` 列出另外需要的依赖材料。Linux 可用 `sha256sum -c` 校验。更新 SDK 三段版本时同步修改 `VERSION` 和 changelog。

## C11 消费

两个包管理器都安装 CMake 配置和 `pkg-config` 元数据。CMake 宿主可依次使用 `find_package(OpenObjectAudio CONFIG REQUIRED COMPONENTS io)`、`find_package(OOATransport CONFIG REQUIRED)`。

| 用途 | CMake 目标 | pkg-config 模块 |
| --- | --- | --- |
| 解码与渲染 | `OOA::ooa` | `libooa` |
| 文件读取和解码 | `OOA::ooa_io`、`OOA::ooa` | `libooa-io`，同时链接同版 `libooa` |
| 独立传输 | `OOA::transport_host` | `libooa-transport`，版本随传输库 |

下例从安装目录编译并运行 C11 渲染示例。Homebrew 设置 `prefix="$(brew --prefix libooa)"`，Debian 安装 `libooa-dev` 后设置 `prefix=/usr`。Debian 的 `pkg-config` 默认包含系统多架构库目录。

```sh
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
cc -std=c11 "$prefix/share/OpenObjectAudio/examples/c_render.c" \
  $(pkg-config --cflags --libs libooa) -Wl,-rpath,"$(pkg-config --variable=libdir libooa)" -o render
./render
```

## 命令行

```sh
ooa --version
ooa capabilities
ooa probe input.thd
ooa render tests/c_api_room.ec3 --target 7.1.4 --output room.wav
ooa truehd decode --presentation 2 input.thd audio.s24le
ooa streams inspect dts input.dts
ooa pack eac3 input.ec3 room.iec
ooa hdmi --inspect room.iec
```

安装目录只提供 `bin/ooa`。文件级操作使用 `ooa inspect`、`ooa decode`、`ooa render` 等命令，具体能力取决于构建配置。码流级操作使用 `ooa streams inspect` 或 `ooa streams decode`。运行 `ooa --help` 查看当前命令，`ooa capabilities` 查询加载库的能力。源码树保留供测试脚本调用的独立工具。

## macOS

在同一版本的仓库根目录生成配方。将 `TAP` 设为独立 tap 的检出目录，`ARCHIVE` 使用上一步的归档。

```sh
mkdir -p "$TAP/Formula"
python3 -B packaging/homebrew/formula.py "$ARCHIVE" > "$TAP/Formula/libooa.rb"
```

[生成器](../packaging/homebrew/formula.py)校验归档与检出目录的版本、changelog、材料脚本和依赖锁定信息，使用归档原始字节计算 SHA-256。上面的命令生成本机测试用的 `file://` 地址。外部分发时增加 `--url "$SOURCE_URL"` 指向同一文件的 HTTPS 地址。资源列表来自同一版本的 `tools/build_sdk.py materials`。默认配方将固定版本的 dcadec 源码包列为资源，安装时用它生成 DTS 测量表。本地测试可省略 `--url`，传入 `--materials DIR` 使用含测量表的完整材料目录，省去 dcadec 的下载与编译。每次更新归档都应重新生成并验证配方。

```sh
# 核对本地配方及资源来源后，按 Homebrew 版本信任这一份配方。
if brew command trust >/dev/null 2>&1; then
  brew trust --formula "$TAP_NAME/libooa"
fi
brew install --build-from-source --include-test "$TAP_NAME/libooa"
brew test "$TAP_NAME/libooa"
brew linkage --test "$TAP_NAME/libooa"
prefix="$(brew --prefix "$TAP_NAME/libooa")"
python3 -B packaging/test_install.py "$prefix"
```

`TAP_NAME` 采用 `owner/tap` 形式。发布后用户可用 `brew install owner/tap/libooa` 安装，更新 tap 后用 `brew upgrade owner/tap/libooa` 升级。安装验证另需 `pkg-config`（Homebrew 的 `pkgconf`）。Python 模块位于 `$prefix/share/OpenObjectAudio/python`，传给 `ooa.Library.from_prefix` 的是 `prefix`。详见 [Homebrew tap 维护指南](https://docs.brew.sh/How-to-Create-and-Maintain-a-Tap)。申请 [homebrew/core](https://docs.brew.sh/Acceptable-Formulae) 需另行核对稳定版与依赖要求。

## Debian 和 Ubuntu

构建机需要 CMake 3.28+ 和 Python 3.12+。在对应发行版和架构的干净源码目录中构建。打包前检查 [changelog](../packaging/debian/changelog) 的版本、维护者和目标发行版。

```sh
sudo apt-get install build-essential cmake pkg-config debhelper dh-python python3-all dpkg-dev apt-utils gnupg gpgv curl git patch poppler-utils
tar -xf "$ARCHIVE" -C "$OUT"
export OOA_MATERIALS="$OUT/ooa-materials"
export OOA_CACHE="$OUT/ooa-cache"
(
  cd "${ARCHIVE%.tar.gz}"
  bash packaging/fetch_materials.sh "$OOA_MATERIALS" --config full
  cp -R packaging/debian debian
  dpkg-buildpackage -b -us -uc -j2
)
```

| 安装包 | 内容 |
| --- | --- |
| `libooa0` | Full 解码与渲染共享库 |
| `libooa-io0` | 文件探测、分块读取、定位与 WAVE 导出 |
| `libooa-transport1` | 独立传输库 |
| `libooa-dev` | 头文件、链接名、CMake 配置、pkg-config 元数据、示例、许可与安装摘要 |
| `ooa` | 命令行程序 |
| `python3-ooa` | 系统 Python 模块，支持 `ooa.Library.from_prefix("/usr")` |

Debian 包提供 Full 的 C 接口。实验性 OpenObjectAudioAdm 和 OpenObjectAudioIamf C++ SDK 随完整源码安装，Homebrew 配方也保留这两个组件。

提前备齐 `OOA_MATERIALS` 后可跳过材料下载，直接复制 Debian 配方并离线打包。CMake 消费方使用 `find_package(OpenObjectAudio CONFIG REQUIRED COMPONENTS io)` 和 `OOA::ooa_io`。仅运行 Python 程序时安装 `python3-ooa` 即可。

已有 0.2.0~preview1 安装可通过 `apt install ooa` 替换旧命令包。传输库沿用 `libooa_transport_host.so.1` 和 `OOA::transport_host`，现有二进制和 CMake 消费方可继续使用。

在只包含同一版本构建结果的目录中选取二进制包。以下命令在源码目录执行，`FPR` 是签名密钥的完整指纹，`SUITE` 为发行版代号，如 `trixie`。将签名密钥留在本机密钥环或专用签名环境中。

```sh
python3 tools/apt_repo.py --suite "$SUITE" --key "$FPR" --output "$OUT/ooa-apt" "$OUT"/*.deb
```

[仓库生成器](../tools/apt_repo.py)使用 `dpkg-parsechangelog` 与 `dh_listpackages` 核对发行版本和包名，逐架构检查包含 `Architecture: all` 在内的完整安装包集合，然后生成独立目录，含 `pool`、按架构区分的 Packages 索引、Release、InRelease、Release.gpg 和归档公钥。它会校验两种签名。先运行 `python3 -B packaging/debian/test_repository.py "$OUT"` 可在签名前验证包集合、索引复现和旧地址下载。

更新时将 `PREVIOUS` 指向同一套件上一轮生成的完整仓库，选取新的输出目录。

```sh
python3 tools/apt_repo.py --suite "$SUITE" --key "$FPR" --previous "$PREVIOUS" \
  --output "$OUT/ooa-apt-next" "$OUT"/*.deb
```

仓库按 SHA-256 和 SHA-512 提供 `by-hash` 索引。新目录保留旧的按哈希寻址的索引和 `pool` 包文件，当前 Packages 只列出本轮版本。原包名下字节发生变化或漏传既有架构时生成中止。先在暂存目录完成校验，再整体切换同一套件的服务目录。每轮继承上轮保留的下载文件，目录占用随版本累积。

同一工具环境、同一批二进制包下，构建前设置 `SOURCE_DATE_EPOCH` 为计划发布的 Unix 秒数，可复现 Packages、Packages.gz 和 Release。默认使用生成时的日期。签名时间由签名环境管理。

客户端从可信渠道核对公钥指纹后，将公钥安装为 `/etc/apt/keyrings/ooa-archive-keyring.gpg`，权限 0644。将以下示例的主机和套件换成实际发布值，写入 `/etc/apt/sources.list.d/openobjectaudio.sources`。

```text
Types: deb
URIs: https://packages.example.org/ooa
Suites: trixie
Components: main
Signed-By: /etc/apt/keyrings/ooa-archive-keyring.gpg
```

```sh
sudo apt-get update
sudo apt-get install ooa libooa-dev
/usr/bin/python3 -B packaging/debian/test_install.py /usr
/usr/bin/python3 -B packaging/test_install.py /usr
```

部分最小容器镜像通过 dpkg 的 `path-exclude=/usr/share/doc/*` 省略随包文档。做完整安装验收时，在安装命令中加 `-o 'Dpkg::Options::=--path-include=/usr/share/doc/libooa0/*'`，让依赖许可、来源与摘要一同落盘。已安装的容器需以相同选项重新安装 `libooa0`。

信任范围由 [APT 的 Signed-By](https://manpages.debian.org/trixie/apt/apt-secure.8.en.html) 限定。进入 Debian 官方归档另走[新包提交流程](https://www.debian.org/doc/manuals/developers-reference/pkgs.en.html)。
