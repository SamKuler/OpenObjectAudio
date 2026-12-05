# 安装后的 SDK 消费测试

此工程使用 CMake 3.20 及以上版本、C11 编译器和 Python 3.9 及以上版本。C 程序通过 `find_package(OpenObjectAudio 0.2.0 EXACT CONFIG REQUIRED)` 链接安装包中的 `OOA::ooa`，ctypes 直接加载该目标指向的共享库。测试源码和自制音频素材来自仓库 `tests/`。测试全程无声运行。

在仓库根目录构建并安装默认 SDK，再迁移前缀以验证安装包的可迁移性。以下命令使用新建临时目录。

```sh
ooa_test_dir=$(mktemp -d)
cmake -S . -B "$ooa_test_dir/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ooa_test_dir/build" --parallel 2
cmake --install "$ooa_test_dir/build" --prefix "$ooa_test_dir/staging"
mv "$ooa_test_dir/staging" "$ooa_test_dir/relocated SDK"

cmake -S tests/installed -B "$ooa_test_dir/consumer" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$ooa_test_dir/relocated SDK"
cmake --build "$ooa_test_dir/consumer"
ctest --test-dir "$ooa_test_dir/consumer" --output-on-failure
```

也可用同一测试工程验证已安装的完整 SDK。为每个前缀使用独立的消费端构建目录。

```sh
cmake -S tests/installed -B "$ooa_test_dir/consumer-full" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/full-sdk
cmake --build "$ooa_test_dir/consumer-full"
ctest --test-dir "$ooa_test_dir/consumer-full" --output-on-failure
```

Windows 通过 `PATH` 查找 DLL。各测试运行时把迁移后安装目录的 `bin`（`ooa.dll` 所在目录）加到 `PATH` 前端，原位使用安装的库；Windows 上此工程需要 CMake 3.22 及以上版本。Visual Studio 等多配置生成器在构建与测试时给出配置名：`cmake --build … --config Release`、`ctest … -C Release`。

默认 SDK 覆盖 ABI 版本协商、结构体容量、场景帧生命周期和后端不可用时的状态。完整 SDK 还会运行其已启用的解码与渲染分支，验证实际 PCM。基础 CI 使用默认 SDK 并同时运行核心测试。

`ooa.installed_c_api_abi_1_1`、`ooa.installed_c_api_abi_1_3` 和 `ooa.installed_c_api_abi_1_4` 分别用仓库保存的 ABI 1.1、1.3、1.4 头文件编译同一 C 测试，验证按旧头文件构建的宿主在当前库上运行。`ooa.installed_player` 只用 `ooa/ooa.h` 建立访问单元索引、列出节目、播放、seek、切换目标与排空，并逐样本对照连续播放。需要 JOC 解码能力。[最小播放宿主](../player_host.c)

`ooa.installed_python` 从 `OpenObjectAudio_PYTHON_DIR` 导入安装的 [Python 封装](../../docs/PYTHON.md)，加载安装的共享库；SDK 带 `bin/ooa` 时以它的输出作为 PCM 与身份参考。核心 SDK 中验证缺少解码后端时的能力错误。库报告的 ABI 与安装头文件一致，能力项与头文件的 `OOA_CAP_*` 顺序一致；配置时给出 `-DOOA_EXPECTED_FEATURES=decode;joc;adm_read`（或无后端 SDK 的 `none`），则还要求库报告的可用能力恰为所列各项，带 CLI 时与 `ooa capabilities` 逐字段相同。配置时给出 `-DOOA_TEST_FIXTURE=/path/to/build/ooa_cli_fixture` 可生成多节目、多 dependent 与配置变化输入；未给出时这些用例标为跳过。[`tools/build_sdk.py`](../../docs/SDK_BUILD.md) 在迁移安装目录后自动运行本工程。

ADM 与 IAMF/OAR 的 C 接口分别由相应的纯 C 工程验收。[ADM/BW64](../installed_adm_c/README.md) · [IAMF/OAR](../installed_iamf_c/README.md)
