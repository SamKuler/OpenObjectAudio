# 音频结果校验

`tools/verify_audio.py` 按清单运行 `ooa decode` / `ooa render`，把输出 WAVE 与参考 WAVE 逐样本比较，并核对 sidecar JSONL 中指定的元数据。素材来源、大小与哈希仍由 [`tools/corpus_manifest.py`](VALIDATION.md#离线manifest工具) 负责，本工具在清单引用语料时直接调用其校验。

```sh
python3 tools/verify_audio.py cases.json --cli /path/to/sdk/bin/ooa \
  --work /tmp/ooa-verify/run-1 --report /tmp/ooa-verify/run-1.json
```

全部用例通过时退出码为 0；任一校验失败、子进程失败或输出缺失时为 1；清单、路径或参数错误时为 2。`--work` 须为空或不存在，每个用例在其中的独立子目录运行。`--case ID` 可重复，只运行指定用例。

## 清单

```json
{
  "schema_version": 1,
  "corpus": {"manifest": "corpus.json", "root": "."},
  "cases": [
    {
      "id": "programme-1-base",
      "input": {"asset": "multi-dependent"},
      "command": ["decode", "{input}", "--programme", "1", "--base", "--output", "{output}"],
      "segments": [
        {
          "sample_rate": 48000,
          "samples": 3072,
          "speakers": ["front_left", "front_right", "centre", "lfe"],
          "reference": {"kind": "independent", "wav": "refs/programme-1.wav"},
          "pcm": {"mode": "tolerance", "max_abs_error": 1e-6, "rms_error": 1e-7}
        }
      ],
      "metadata": [
        {"type": "configuration", "index": 0, "path": "presentation_source_id", "equals": 1}
      ]
    }
  ]
}
```

- `input` 二选一：`path`（相对清单目录或绝对路径）或 `asset`（`corpus` 清单中的 id）。给出 `corpus` 时先执行语料校验，其结果写入报告；语料不符时整体失败。
- `command` 是 CLI 参数数组，各含一个完整的 `{input}` 与 `{output}` 参数。工具以参数数组启动子进程，不经过 shell。
- `segments` 按 sidecar 中 `segment` 行的顺序对应每个输出 WAVE；配置变化产生的后续文件同样逐个声明。每段必须声明 `speakers`（扬声器身份名称，按输出顺序）或 `signal_ids`，以及采样率、样本数和参考文件。
- `reference.kind` 为 `regression`（同一实现先前输出的回归对照）、`independent`（独立参考，例如分别编码的源信号或独立计算）或 `final_mix`（其他产品对某一目标输出的最终混音，例如厂商播放器渲染到 7.1.4 的结果）。`final_mix` 必须用非空的 `reference.target` 写明该目标输出，其他两类不得给出 `target`。与最终混音相符只说明该目标输出一致，不说明源信号、对象或其他布局。报告的 `summary` 按三类分别给出段数（`by_reference_kind`）与通过的段数（`passed_by_reference_kind`），并列出用到的全部 `final_mix_targets`。
- `reference.offset_frames`（可选，非负整数，默认 0）在比较前丢弃参考开头的若干样本帧，用于参考自带的、已登记的起始延迟（例如语料 `capture.delay_frames` 记录的播放器延迟）。偏移只按声明执行并写入报告，工具不推断偏移。
- 参考二选一：`wav`（相对清单目录或绝对路径）或 `asset`（`corpus` 清单中的 id，按语料清单核对过的文件）。`--corpus-root DIR` 在运行时代替清单中的 `corpus.root`，语料可放在仓库之外。
- 参考须在运行前已经存在，且不得位于 `--work` 之内。工具在启动 CLI 前固定每个参考的路径与 SHA-256；比较时参考若与输出是同一文件，或内容已改变，该段即失败。参考缺失或位于工作目录时，该用例不运行 CLI，直接记为失败。
- `pcm.mode` 为 `exact` 时要求声道数、样本数与全部字节相同；两个声道数相同的零样本段视为相同。`tolerance` 必须同时给出有限的 `max_abs_error` 与 `rms_error`，任一超出即失败。
- `pcm.reference_saturates: true`（只用于 `tolerance`）说明整数 PCM 参考在满幅处削波：比较前先把输出中超出参考格式范围的样本限制到该范围（16 位为 −1 到 32767/32768），与把输出写成同一格式时相同。被限制的样本数逐声道记在报告的 `saturated_actual`。参考不是整数 PCM 时该段记为 `saturation_needs_integer_reference`。限制只作用于超出满幅的输出；参考在满幅而输出未达满幅时照常计误差。
- `metadata` 按行类型与该类型的序号（默认 0）选取 sidecar 行，用点分路径取字段（数组下标用数字），与 `equals` 做 JSON 值比较。

## 比较规则

- 输出与参考可以是 IEEE float32，或 16、24、32 位整数 PCM 的 RIFF/RF64 WAVE（含 `WAVE_FORMAT_EXTENSIBLE`）。整数样本按 `值 ÷ 2^(位数−1)` 换成 float32 再比较，等于该值的 float 输出逐位相同；报告记录两边的 `sample_format`。两者按固定块大小流式读取，sidecar 逐行读取，长音频不整体载入内存。
- 声道保持原始顺序，样本保持原始时间对齐，不交换声道、不归一化增益；除声明的 `reference.offset_frames` 外不平移。采样率、声道数、样本数分别核对。
- sidecar 的每个 `segment` 须由同一文件名的 `segment_end` 结束；缺少结束记录的段记为 `sidecar_missing_end`，文件名与当前段不符或没有对应段的结束记录记为 `sidecar_orphan_end` 并列出其文件名。`segment` 记录的 `rate` 与 WAVE 实际采样率不符记为 `sidecar_sample_rate`，结束记录的样本数与 WAVE 帧数不符记为 `sidecar_sample_count`。
- 输出或参考的 `WAVE_FORMAT_EXTENSIBLE` 声道掩码非零且可解释（每个置位都有对应的扬声器名、置位数不多于声道数）时，按置位从低到高得到前若干声道的扬声器名，与清单声明的 `speakers` 逐路比较，不符分别记为 `output_speaker_identity` 或 `reference_speaker_identity`。普通 float WAVE、零掩码、含无名置位或置位多于声道的掩码不提供可核对的身份，只声明 `signal_ids` 的对象信号也不看掩码；这些情况仍按 sidecar 的扬声器与信号身份核对。
- 逐声道报告最大绝对误差、RMS 误差、首个不同样本位置，以及输出和参考中的 NaN/Inf 个数。任何非有限样本都使校验失败；与 NaN 的差值按无穷大计。样本数不同时，重叠部分照常比较并同时报告样本数失败。
- 报告记录工具版本、清单摘要、CLI 路径与摘要、`ooa capabilities` 给出的库版本与 ABI、每个输入/输出/参考的 SHA-256、执行参数、子进程退出码与 stderr 末尾，以及每项失败原因。

## 测试

`tests/verify_audio_tests.py` 用脚本化 CLI 检查：相同输出及同形状的零样本段通过；交换两个不同声道、身份顺序改变、截短、偏移一个样本、增益变化、超出阈值、NaN/Inf（包括参考末尾之后的样本）、子进程失败、缺失输出与参考、指向本次输出的参考、运行中被改写的参考、元数据和分段数量不符、缺少或错配的 `segment_end`、sidecar 采样率与 WAVE 不符都给出明确失败；相同的单声道 PCM 在参考掩码标为前右而清单与输出为中置时报身份不符，输出自身掩码与清单不符同样失败，后环绕掩码不被当作侧环绕或泛称环绕；普通 WAVE、零掩码与无法解释的掩码以及对象信号按原有身份通过；容差缺省或参考类型不明的清单被拒绝；16、24（EXTENSIBLE）、32 位整数参考与等于其缩放值的 float 输出逐位相同，未量化的输出只在半个量化步长的容差内通过；在满幅处削波的 16 位参考只有声明 `reference_saturates` 时才与超出满幅的输出相符，被限制的样本数逐声道与超出满幅的样本数相同，输出在削波处未达满幅时仍然失败，float 参考与 `exact` 模式不接受该选项；按语料 id 指定的参考经 `--corpus-root` 找到且报告带出该资产的 `capture`，未知 id 或同时给出 `wav` 与 `asset` 被拒绝，参考字节改变时语料校验失败；8 位 PCM 与截断在样本帧内部的数据被拒绝。`final_mix` 参考缺少或给出空白 `target`、其他类型带 `target` 时清单被拒绝，失败的最终混音段计入段数而不计入通过数；参考开头多出 7 帧时，只有 `offset_frames` 恰为 7 才通过，负数、小数、布尔值或字符串偏移被拒绝。每个声道使用不同频率与极性的已知信号。CTest 名称为 `ooa.verify_audio`。

启用 CLI 时，`ooa.verify_audio_cli` 用真实 CLI 解码自写的 16 声道多 dependent 素材。参考由各源单独编码后分别解码、按声道身份组装，与组合解码的结果逐位相同；交换、偏移、增益和截短后的参考均被检出，截断输入的解码失败也被报告。
