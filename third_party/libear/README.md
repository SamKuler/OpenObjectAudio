# libear

场景渲染后端使用 EBU 的 libear 0.9.0。`pinned.json` 记录固定提交、归档 URL、SHA-256 与许可文件。Eigen 和 xsimd 采用 libear 记录的子模块提交。KISS FFT 的 C++ 实现在同一个 libear 归档中。关闭 `EAR_SIMD` 后，libear 仍通过 xsimd 头文件编译标量 dispatch 和内存分配器。Boost 1.92.0 提供 libear 公开接口所用的头文件。

准备 `pinned.json` 中列出的四个归档后，在仓库根目录运行以下命令。安装前缀使用新的本地目录。

```sh
python3 tools/build_libear.py \
  --libear-archive /tmp/libear.tar.gz \
  --eigen-archive /tmp/eigen.tar.gz \
  --xsimd-archive /tmp/xsimd.tar.gz \
  --boost-archive /tmp/boost-1.92.0-b2-nodocs.tar.xz \
  --prefix /tmp/ooa-libear
```

构建需要 Python 3.12 或更新版本、CMake 3.20 或更新版本、`patch` 和本机 C/C++ 工具链。脚本离线校验输入，构建 Release 静态库，启用 `EIGEN_MPL2_ONLY`，并关闭上游示例、单元测试和 SIMD 专用内核。安装包含 libear 公开头文件、Boost 头文件、私有静态库与 `share/licenses/` 下的许可文本。归档、源码与安装目录存放在 Git 工作树之外。

私有构建标识为 `ooa-without-hoa-adm-v1`。

- `omit-hoa.patch` 从源文件清单、包装实现和安装头文件中裁去 HOA 解码器及球面积分点的生成步骤，保留 Objects、DirectSpeakers 和布局等接口。该点集（`resources/Design_5200_100_random.dat`）只注明取自作者主页，没有写明使用条款。场景渲染器的 HOA 解码不用这一组件，而以对象增益器的点源增益与代码计算的求积点实现同一 AllRAD 设计，见[渲染](../../docs/rendering.md#hoa)。
- `polar-extent-coverage.patch` 在初始化预计算及对象增益计算时检查 panner 返回值，并以 `ear::invalid_argument` 报告缺少覆盖的方向。
- `adm-direct-speakers.patch` 依据 [ITU-R BS.2127-1 第 8 节](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en) 使用标称扬声器位置选择极坐标范围内的最近候选，对 URN 提取后的扬声器名称应用现有别名，并为最终点声源回退报告无方向或无有效增益解。

补丁及上游署名随包记录在 `share/licenses/libear/NOTICE`。`ooa-libear.json` 记录固定上游版本、私有构建标识、补丁摘要、实际配置及安装文件 SHA-256。Apple 静态归档使用确定性时间戳。ASan 与 UBSan 构建可设置 `CXXFLAGS='-g -fsanitize=address,undefined -fno-omit-frame-pointer'` 并使用新的安装前缀，消费方同步使用相应链接参数。

OpenObjectAudio 通过 `OOA_LIBEAR_PREFIX` 校验收据、补丁和静态库，使用该前缀中的 libear 与 Boost 头文件。此私有前缀仅供 OpenObjectAudio 集成；上游完整包的 CMake 配置与 HOA API 由原版 libear 提供。
