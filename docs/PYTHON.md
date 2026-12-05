# Python 基础解码封装

`python/ooa` 通过版本化 C 函数表提供离线基础声道解码，只依赖 Python 3.9+ 标准库的 `ctypes`。SDK 安装时把它放在 `share/OpenObjectAudio/python/ooa`，CMake 包以 `OpenObjectAudio_PYTHON_DIR` 给出该目录。首期范围是基础音频解码会话；场景重构、渲染、播放设备与异步服务不在此封装中。

```python
import sys
sys.path.insert(0, "/path/to/sdk/share/OpenObjectAudio/python")
import ooa

library = ooa.Library("/path/to/sdk/lib/libooa.so")   # 或 ooa.Library.from_prefix("/path/to/sdk")
library.require("decode")                              # 缺少解码后端时抛出 ooa.CapabilityError

with library.decoder(programme=1) as decoder:
    for event in decoder.decode(ooa.read_chunks("input.ec3")):
        if isinstance(event, ooa.StreamConfig):
            print(event.config_id, event.sample_rate, [s.name for s in event.speakers])
        else:                                          # ooa.Frame
            print(event.start_sample, event.sample_count, event.planes[0][:4])
```

示例程序 [`examples/python_decode.py`](../examples/python_decode.py) 把裸 AC-3/E-AC-3 文件的所选节目解码为 float32 WAVE：

```sh
PYTHONPATH=/path/to/sdk/share/OpenObjectAudio/python \
  python3 examples/python_decode.py --library /path/to/sdk/lib/libooa.so --programme 1 input.ec3 out.wav
```

## 加载与能力

`Library(path)` 只加载调用方指定的共享库，以 ABI 1.1 请求函数表（封装只用到其中的入口），并核对主版本、次版本、写入长度和所用函数指针。不满足时抛出 `ooa.Error`（状态 `abi_mismatch`）。`library.abi` 为所加载库实现的 ABI（主、次版本），`library.version` 为库版本。`library.capabilities()` 按 `ooa_capability_query` 的顺序返回当前二进制是否编入 `decode`、`joc`、`scene_render`、`oamd_render`、`isf`、`realtime`、`iamf_decode`、`oar_render`、`adm_read`；早于某项所属 ABI 的库（IAMF/OAR 为 1.3，ADM 为 1.4）对该项报告不可用。`library.capability_report()` 另给出 ABI、缺省原生渲染算法和支持的原生算法（逐个查询 `s420-s448-v2`、`ooa-room-v1`、`ooa-isf-reference-v1`），字段与 `ooa capabilities` 的同名字段相同。创建解码会话前检查 `decode`，缺失时抛出 `CapabilityError`，其 `feature` 字段给出模块名。

## 会话与状态

`library.decoder(programme=0, input_mode="byte_stream", epoch=1)` 以基础音频意图创建会话，`programme` 为原生独立节目 ID `0…7`；`8…2³²−1` 由库在创建时返回 `unsupported`。传给 C 接口的整数先按其 C 类型检查：`programme` 为 `uint32`，`epoch` 与 `source_byte_offset` 为 `uint64`；非整数（包括 `bool`）抛出 `TypeError`，超出范围抛出 `ValueError`，不会被截断。

`decode(chunks)` 驱动完整流程：任意分块输入、部分接受后的重投、`need_output` 背压时先取输出、配置变化时确认、输入结束后的 finish 与排空。它依次产出已确认的 `StreamConfig` 和属于该配置的 `Frame`，直到库返回 END。首个配置使用创建时（或 reset 时）的 epoch，之后的每个配置边界使用下一个 epoch，与 CLI 相同；`2⁶⁴−1` 的下一个 epoch 为 `0`，与 C 接口的 64 位 epoch 一致。

需要自行控制时可直接使用对应 C 调用的方法：

| 方法 | 行为 |
| --- | --- |
| `push(data)` | 返回实际接受的字节数。少于输入长度表示背压，先 `receive()` 至返回 `None`，再重投剩余部分 |
| `receive()` | 返回 `Frame`、待确认的 `StreamConfig`、`None`（需要输入）或 `ooa.END`；END 之后再次调用仍返回 END |
| `accept_config(config, epoch=None)` | 确认配置并返回带实际 epoch 的配置对象 |
| `finish()` | 标记输入结束，之后继续 `receive()` 直至 END |
| `reset(epoch)` | 清空解码历史，保留节目选择，进入新 epoch |
| `close()` | 销毁会话，可重复调用；关闭后其他方法抛出 `ooa.ClosedError` |

会话支持 `with` 语句，退出时（包括异常）关闭。库调用失败时抛出 `ooa.Error`：`operation` 为 C 函数名，`status` / `status_name` 为状态码，`diagnostic` 为会话诊断（阶段、细节码、字节/位/AU/样本位置、消息与后端字段）。所选节目缺席时，诊断阶段为 `base`，状态为 `unsupported`。

## 数据与所有权

`StreamConfig` 包含 config ID、确认的 epoch、采样率、原生节目 ID 与 `presentation_id`、扬声器身份（`Speaker` 的 role、名称、custom ID 与已知时的极坐标）、信号数、所在 AU 与字节位置、起始样本、延迟与尾长。

`Frame` 的 `planes` 是每个信号一个 `array('f')`，顺序与配置中的扬声器顺序一致；`signal_ids`、`start_sample`（源样本时钟）、`epoch`、`codec_valid`（帧内有效区间，未知端为 `None`）、`access_unit`、`source_byte_offset` 与 `filter_tail` 一并给出。库交付的帧在复制后立即释放，因此 Python 侧数据完全自有：关闭会话或丢弃库对象后仍然有效。会话只保留当前配置用于标注后续帧；确认新配置或 reset 后，旧配置只由已交付的帧继续持有，长时间反复 reset 不会累积。

## sanitizer 构建

加载 ASan 构建的 libooa 时，Python 进程需要在启动时载入 sanitizer 运行时。Linux 上用 `LD_PRELOAD` 依次载入 libooa 依赖的 `libasan` 与 `libstdc++`；后者让 ASan 能解析 C++ 异常拦截，libooa 在部分路径内部抛出并捕获异常。宿主解释器自身的分配不计入泄漏检测。安装测试中的 `preload_sanitizer` 演示了这一步。

## 测试

[安装消费工程](../tests/installed/README.md)中的 `ooa.installed_python` 使用安装后的库、包和 CLI 运行 `tests/python_wrapper_tests.py`：函数表与能力（核心 SDK 中验证 `CapabilityError`）；`from ooa import *` 导出文档中使用的名称；`c_api_mono.ac3`、`coupled_core.ac3` 的 PCM 与 CLI 逐位一致，1、7、4096 字节分块与整块相同；节目 0、1、7 的选择与 CLI 一致且互不相同；16 个具名信号的身份与顺序；缺席节目与超范围节目的错误；超出 C 类型的整数被拒绝；配置变化的 epoch 与各段 PCM，以及从 `2⁶⁴−1` 回绕到 `0`；200 次 decode/reset 后不残留旧配置；手动 push/receive、END 重复、reset 重放；重复 close、关闭后使用、异常退出、截断输入，以及示例程序的输出。完整 SDK 通过 `OOA_TEST_FIXTURE` 使用构建树的 `ooa_cli_fixture` 生成多节目输入。
