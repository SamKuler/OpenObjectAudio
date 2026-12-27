# JOC 环绕相位模型

[ETSI TS 103 420 表 47、48](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf#page=57)将配置 3、4 标为带 90° 移相的下混。OOA 使用具名近似模型恢复环绕声道。配置 0、1、2 使用 `unshifted`。

| 解码 PCM 采样率 | 配置 3、4 的 `JocSignalProfile` | 低频曲线 |
|---|---|---|
| 48 kHz | `ooa_phase_48k_v1` | 48 kHz 已知源拟合，沿用原系数 |
| 44.1、32 kHz | `ooa_phase_hz_v1` | 保持相同的物理过渡频率，按采样率分别拟合系数 |

滤波器组按 [TS 102 366 表 E.1.2](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=127)的 `fscod` 选择时钟。[Core CMAF Media Profile](https://www.etsi.org/deliver/etsi_ts/102300_102399/102366/01.04.01_60/ts_102366v010401p.pdf#page=242)及 OOA 的[稳定候选范围](../PROFILE.md)仍限 48 kHz。宿主可以[查询适用采样率及实际模型](../HOST_API.md#joc-环绕相位)。

## 算法

每个 QMF 时隙包含 64 个样本。物理时隙为 t，延迟后的分析时隙为 k=t−10。配置 3 的列为 L、R、C、Ls、Rs；配置 4 再增加 Tfl、Tfr。仅 Ls/Rs 使用相位算子：

- 最低子带为 `sum(h[d] * A[0,k-d], d=-10..10)`，h 为对称复数 FIR。
- 其余 63 个子带使用 `-i * A[band,k]`。
- 前方和高度列使用 `A[band,k]`，全部列随后与当前矩阵 `M[t]` 相乘。

实现以有限环形历史执行这组方程。对象分支的 clip gain 在 QMF 分析之前恢复；LFE 使用相同幅度后进入样本延时线。JOC 参数矩阵沿用当前物理时隙。[增益合同](../formats/eac3-joc.md#对象分支的-clip-gain)

未移相 QMF 的公共延迟为 577 个样本，尾部为 1152。移相 profile 加入 640 样本等待，公共时钟偏移为 1217，完整滤波尾部为 2432（38 个时隙）。各切片的 `JocSignalInfo::timing` 是消费方的依据；既有类常量仅表达未移相路径。环绕算子的频率相关相角还带来相应群延迟，公共偏移表达统一的媒体时钟。

流首采用零历史，配置或采样率变化、seek 和 reset 清除滤波状态。EOF 使用最后编码端点排空滤波历史，矩阵处理按其 24 时隙生命周期分段保持端点。

## 系数来源与复算

OOA 采用以下正频率传递函数，$f$ 和采样率 $F_s$ 均以 Hz 表示。

$$
H(f)=e^{-i\theta(f)},\qquad
\theta(f)=\frac{\pi}{2}\sin\left(\frac{\pi}{2}\min\left(\frac{f}{75.28},1\right)\right).
$$

75.28 Hz 来自 48 kHz 已知源的低频拟合。跨时钟保持此频率是 OOA 的建模选择。对每个 $F_s$，中心抽头的权重为 1，左右相距 $d$ 个时隙的对称抽头合并为 $2\cos(2\pi f d\,64/F_s)$。对 QMF 的 64 个冲激相位构造直达、最低带实/虚响应及高带旋转响应，再对 0..1500 Hz 的整数频点等权求解 22 个实参数，得到 21 个对称复抽头。校准用 [ICLForge 固定素材及生成方程](https://github.com/iainchesworthlabs/iclforge/tree/5b4d9cd23663458b4d3b84d1666383eca310c957/testdata/object-fixture)；QMF 采用 [TS 103 420](https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf) 的分析、合成与窗口定义。

`tools/design_joc_phase.py` 使用 NumPy 和本地提取的标准窗口复算系数，包含全部 64 个冲激相位，可离线运行。命令中的 `tables.json` 来自 `tools/extract_etsi_tables.py`。

```sh
for rate in 48000 44100 32000; do
    python3 tools/design_joc_phase.py tables.json --rate "$rate"
done
```

48 kHz 下使用 NumPy 2.3.5 的复算与实现系数最大复数差为 1.54×10⁻¹⁴。NumPy 是离线数值工具依赖，采用 BSD-3-Clause；运行时核心使用固定 KISS FFT。[NumPy 许可](https://github.com/numpy/numpy/blob/v2.3.5/LICENSE.txt)

## 48 kHz 对照

独立离线方程与生产工作器使用同一原生基础 PCM 和解出的矩阵，分别排列双边卷积、物理时间乘法与合成。四份配置 3/4 文件共 175 个 AU，对象行最大绝对差为 3.70×10⁻⁸；LFE 延时后逐样本一致。该对照复用了 OOA QMF，覆盖相位、卷积和调度实现。

另与作者方程比较 35 个配置 3 激励和配置 4 的七个主要音调。配置 3 的最大载频相角误差约 0.200°，最低有符号相关为 0.991；幅度包含有损编码与矩阵误差。自算模型与外部公开的 14 个比较频点最大相角差为 0.176°、幅值差为 0.00163。这些点未参与本次系数求解，外部比较不属于盲测。[外部算子测量](https://github.com/blast1see/oadec/blob/e3ab44b8fd6221b6a256916813201eb085175e1c/docs/audit/evidence/engine-round-2026-11/49-the-operator-on-the-lowest-subband.json)

## 44.1 和 32 kHz 对照

对 64 个起始相位分别输入单位冲激，用独立的双精度矩阵法求解分析、卷积与合成。按 0.125 Hz 网格比较移相响应与直达响应的比值和上述模型。幅比上界计入网格间的线性插值余量，取二阶导数界乘以步长平方再除以 8。奈奎斯特频率附近的直达响应趋于零，各组检验的上限取 $F_s/2 - F_s/64$ 后向下取整至 10 Hz。

| 采样率 | 频段 | 最大相角误差 | 幅比偏差上界 |
|---|---|---:|---:|
| 44.1 kHz | 0–21,360 Hz | 0.510° | 0.00312 |
| 32 kHz | 0–15,500 Hz | 0.328° | 0.00261 |

配置 3、4 的四组测试共 730 个访问单元，含滤波尾部共 7,917,056 个输出样值。全频输出与独立矩阵法的最大绝对差为 1.491×10⁻⁸，LFE 逐值一致。整块与变长切片的结果逐字节一致。

### 非静音环绕与增益过渡

[相位测试](../../tests/joc_phase_reference.py)使用 FFmpeg 9.1 在两个时钟分别编码 48 个 AU 的 5.0(side) E-AC-3，码率 640 kb/s，关闭声道耦合。Ls 的测试频率为 997、7327、12113 Hz，Rs 为 1237、6151、10903 Hz。每组基底复用两次，分别写入自构配置 0 和 3 的 JOC 参数。两行各选择一侧环绕，矩阵系数为 $3 \times 820/4096$。每 12 个 AU 切换一次 clip gain，依次为 1、2.375、0.6875、1。

关闭按帧播种的噪声后，FFmpeg 在写入辅助数据前后解出的基础 PCM 逐字节一致。启用按帧播种后，FFmpeg 与 OOA 解码相同的带 JOC 数据，基础 PCM 峰值绝对差为 1.79×10⁻⁷。参考端取 FFmpeg 的 Ls/Rs，应用 256 样本增益过渡和矩阵系数，配置 3 再用整段 FFT 做 Hilbert 变换。按声明延迟对齐，剔除首尾各 4096 样本，另核对每次过渡前后各 512 样本及过渡本身。各恒定增益区间取中央 8 个 AU 用 Hann 窗同步检波，直接比较六个频点相对基础 PCM 的相角和幅比。

| 配置 3 | 主体最低 SNR | 过渡区最低 SNR | 相对 −90° 最大偏差 | 归一化幅比最大偏差 |
|---|---:|---:|---:|---:|
| 32 kHz | 76.11 dB | 75.93 dB | 0.000003° | 0.000160 |
| 44.1 kHz | 76.03 dB | 75.04 dB | 0.000001° | 0.000164 |

复现需要 NumPy、FFmpeg 和启用原生 JOC 的共享库。

```sh
PYTHONPATH=python python3 -B tests/joc_phase_reference.py build/libooa.dylib --ffmpeg ffmpeg
```

独立编码覆盖 E-AC-3 基础声道。JOC 编码器在这两个时钟的低频预处理、强环绕与非单位增益实际节目、厂商逐对象 PCM 仍待独立验证。
