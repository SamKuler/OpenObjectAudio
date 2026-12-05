# IAMF C 接口安装验收

本工程仅启用 C11，从安装目录获取 `ooa/ooa.h` 和 `OOA::ooa`，运行[功能测试](../iamf_c_api_tests.c)与[宿主示例](../../examples/c_iamf_player.c)。输入来自[合成码流生成器](../iamf_c_api_fixture.cpp)。完整码流含对象和立体声床两个 presentation。跳转码流含描述符、带贝塞尔增益的单元和末尾裁剪单元，用于核对渲染拒绝及恢复。裁剪对照码流省略可选的 temporal delimiter，并将裁剪区间的输入样本预先置零。

```sh
/path/to/ooa-build/ooa_iamf_c_api_fixture /tmp/full.iamf /tmp/seek.iamf /tmp/masked.iamf
cmake -S tests/installed_iamf_c -B /tmp/ooa-iamf-c-consumer \
  -DCMAKE_PREFIX_PATH="/path/to/relocated SDK" \
  -DOOA_IAMF_FIXTURE=/tmp/full.iamf -DOOA_IAMF_SEEK_FIXTURE=/tmp/seek.iamf \
  -DOOA_IAMF_MASKED_FIXTURE=/tmp/masked.iamf
cmake --build /tmp/ooa-iamf-c-consumer --config Release
ctest --test-dir /tmp/ooa-iamf-c-consumer -C Release --output-on-failure
```

给出 `-DOOA_IAMF_HOST_FIXTURE_DIR`（由 `ooa_iamf_host_c_api_fixture DIR` 写入）时另运行 [ABI 1.5 测试](../iamf_host_c_api_tests.c)：描述符目录、能否解码的结论，以及普通与分片 MP4 中 IAMF 轨的样本表、按预滚动 seek 和与原始序列逐样本相同的解码。

SDK 需启用 IAMF/OAR。Windows 上 CTest 将 SDK 的 DLL 目录加入 `PATH`，需要 CMake 3.22 或更高版本。
