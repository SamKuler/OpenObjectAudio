# MPEG-H FDP 可选系数表

[频域预测](../../docs/formats/mpegh-main.md#频域预测)的两张 129 项 Q15 抽头表 `ia_core_coder_fdp_s1`、`ia_core_coder_fdp_s2` 来自固定版 libmpegh。选项默认关闭，输入原件和生成头文件都保存在源码树外。幂表、比例因子增益和谐波间距由解码器按公式计算，[提取工具](../../tools/extract_mpegh_fdp.py)核对原件中的对应三张表与公式逐项相同。

## 使用条件

[固定的原件](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_rom.c#L162-L213)版权归 Ittiam Systems Pvt. Ltd.。使用和分发请一并核对固定版本的 [README](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/README.md)、[LICENSE](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE)、[LICENSE2](https://github.com/ittiam-systems/libmpegh/blob/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/LICENSE2) 和原文件头。上游标明 BSD-3-Clause-Clear，并在 LICENSE2 单列专利要求及名称使用限制。生成头保留原文件头的许可声明。分发含表的二进制时需在随附材料中保留相应声明。专利授权须按用途另行确认。

## 构建

确认适用条件后，将 [ia_core_coder_rom.c](https://raw.githubusercontent.com/ittiam-systems/libmpegh/f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8/decoder/ia_core_coder_rom.c) 按原字节保存。CMake 离线运行提取工具，按 [pinned.json](pinned.json) 校验原件和生成头文件 `generated/mpegh-fdp/ooa_mpegh_fdp.hpp` 的 SHA-256。

```sh
cmake -S . -B build-fdp -DOOA_BUILD_STREAMS=ON \
  -DOOA_BUILD_MPEGH_FD=ON -DOOA_KISSFFT_PREFIX=/path/to/kissfft \
  -DOOA_MPEGH_FDP=/path/to/ia_core_coder_rom.c
cmake --build build-fdp --target ooa_shared ooa_streams ooa_mpegh_cpe_tests
ctest --test-dir build-fdp -R 'mpegh_(cpe|fdp)' --output-on-failure
```

`ooa.mpegh_fdp_python` 在启用选项时获得 `--rom` 并运行完整对照，未启用时验证普通声道的 FDP 标志置位即返回 `unsupported MPEG-H FDP`，覆盖完整 AU、截断间距和窄带帧。启用后 C 查询 `OOA_CAP_MPEGH_FD_FDP`、Python 与 `ooa capabilities` 的 `mpegh_fd_fdp` 均为可用，[C11 宿主](../../tests/mpegh_host.c)还核对查询结果与实际解码一致。默认 SDK 请使用独立的构建目录。已有目录可通过 `-DOOA_MPEGH_FDP=` 关闭此选项并重新编译，三处随即报告不可用，FDP 帧恢复为 `unsupported MPEG-H FDP`。打包工具拒绝报告 `mpegh_fd_fdp` 的库。
