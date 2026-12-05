# ADM/BW64 读取与渲染

`adm_direct_polar_v1` 将多轨 PCM、ADM 场景和 CHNA 轨道关联编译为拥有型场景帧。C11 宿主可通过 `libooa` 的 [C ABI 1.4](../HOST_API.md#admbw64-的-c-接口)读取，C++20 宿主可使用独立实验性 SDK 中的 [adm_reader.hpp](../../include/ooa/adm_reader.hpp)。两个接口使用同一读取器和场景时间线。

## 输入 profile

| 内容 | 已实现范围 |
| --- | --- |
| 容器 | BW64、RF64、RIFF/WAVE；声明范围、ds64 替代尺寸、奇数补齐、尾置元数据及 64 位定位 |
| PCM | 小端有符号 16、24、32 位整数；WAVEFORMATEXTENSIBLE 的完整 PCM GUID、与字宽相等的有效位，以及合法扩展尾 |
| 元数据 | AXML 与 CHNA；无 AXML 时可由 CHNA 和固定 common definitions 唯一建立的场景 |
| XML | 明确的 EBUCore、ituADM 与裸 audioFormatExtended 入口；命名空间与有效字段按所在路径解释，原始 AXML 字节完整保留 |
| 轨道关联 | UID → AC，以及 UID → AT → AS → AC；实际 PCM 轨号来自 CHNA；允许跨 UID 复用物理轨 |
| 呈现 | 显式 programme 或默认最小数值 ID；无 programme 时选择根对象；complementary 组默认选择组根 |
| 点对象 | polar、单位距离、零 extent/diffuse/divergence；对象/块增益、静音、分数时间、普通运动及 jump 插值 |
| DirectSpeakers | polar 位置与 bounds、原序标签、最近 common pack、LFE 频率信息；块内固定路由和增益 |

AXML 按声明的 BS.2076 版本解释已实现字段，省略版本按第 0 版读取。第 0、1 版支持经典 PCM 轨道关联及 Objects 块的线性增益。第 2 版增加对象 gain、mute、positionOffset、AVS、headLocked、块级 headphoneVirtualise、DirectSpeakers 块的 gain 与 importance，以及增益单位和长格式分数时间。直接 UID → AC 关联从第 2 版开始。第 3 版支持分数形式的短 interpolationLength，以及 DirectSpeakers 的显式 cartesian 标志和 jumpPosition。早期版本也允许以 X/Y/Z 描述扬声器位置，本 profile 的渲染范围为 polar。[BS.2076 各版本](https://www.itu.int/rec/R-REC-BS.2076/en)

打开文件时按字段的所有者、所在位置和声明版本检查 AXML。出现在较早版本的上述字段，即使取中性值，也会产生带来源位置的 XML 错误。对版本合法的处理字段，按所选节目判断能否渲染。CHNA 补入的直接 AC 关联在选中轨道时检查 AXML 版本；只有 CHNA 的输入按容器规则分配。[BS.2088-2](https://www.itu.int/rec/R-REC-BS.2088-2-202511-I/en)

PCM 转换采用二次幂归一化。16/24 位整数可以精确表示为 float，32 位整数的低位按 float 精度舍入。20 位、不同有效位宽、IEEE float 和压缩 PCM 载体留待独立适配。

输入需要可定位的流。普通合法 WAV 缺少所需 ADM 关联时返回 `unsupported`；显式空 AXML 返回 XML `invalid_data`。无 AXML 且存在尚未解释的 bxml/sxml 时，返回未支持的元数据载体。有效 AXML 可与独立的其他 XML 区块共存。

## 源身份与呈现选择

每个输出元素保存 programme/content 上下文、完整对象路径、相同引用的出现序号、pack 实例和槽、channel ID、UID、CHNA 原始行与物理轨号。一个对象可以同时拥有自己的音轨和子对象；每条被选择的路径分别建立元素。共享定义保持一次存储，元素与 PCM 轨的数量独立。

绑定按 pack 槽、channel 与 UID 的 pack 祖先关系求解。经典 PCM 路径要求 `AT_yyyyxxxx_01` 与实际引用的 `AS_yyyyxxxx` 具有相同的类型和编号；每个 PCM stream 关联一个 track format。同一 track format 可由多个 UID 使用。完整实例交换属于同一分配，改变立体声实例内的左右轨分组可能产生多个解。无解、歧义和搜索工作量超限分别提供诊断。

`AT_00000000_00` 标记尚未分配的物理轨。其原始 CHNA 行、UID 与轨号保留，自动分配跳过这条记录；节目显式选择该 UID 时返回带行号的绑定错误。只有未分配记录的 CHNA 产生按源时长读取的空场景。对象中的 `ATU_00000000` 则占用一个明确的静音槽。全零 CHNA 存储槽属于预留容量。[BS.2076-3 §6](https://www.itu.int/rec/R-REC-BS.2076-3-202502-I/en)

同一物理轨可供多个元素使用，单帧只交付一份相应 PCM 平面。静音槽可以共用零平面，但各自保留元素身份。`ElementId`、`SignalId` 和来源谱系在分块读取与 seek 中保持稳定。元数据采用规范化十六进制 ID；原始大小写仍可从 AXML 字节查阅。

## 时间与增益

文件样本 0 对应所选节目的起点。`audioProgramme.start` 是对外时间码。存在 `end` 时，声明时长为 `end − start`，声明帧数向上取整，实际可读帧数为声明帧数与源 PCM 帧数的较小值。缺少 `end` 时读取到源末尾。元数据分别交付源长度、声明长度与实际长度。

对象 start 位于同一节目时间轴，子对象起点沿该轴解释。明确的对象和祖先时限先验证，之后才按可读长度裁剪。省略子对象 duration 时保留缺省语义；有限祖先下无法按本 profile 确认隐式包含关系的组合返回 `unsupported`，附带父子来源。

源时间使用精确有理数。活动区间在采样时刻取 `[ceil(start), ceil(end))`，运动仍使用原来的分数端点。首块或间隙后的块立即采用其目标；连续 Objects 块在前后扬声器增益向量之间线性插值，jump 可设置较短插值时长。零时长和没有覆盖整数采样的块仍参与下一段的前态计算。[BS.2127-1 §§6–7](https://www.itu.int/rec/R-REC-BS.2127-1-202311-I/en)

块增益和所属对象的有效增益各应用一次，原始 PCM 平面保持源幅度。叶对象的静音和已启用初始增益范围参与处理。有子对象的非中性父增益/静音、活动 AVS、实际超出 profile 的空间或交互处理会在选中呈现中给出诊断。

DirectSpeakers 采用 BS.2127 的块内固定增益合同，相邻块在边界切换。显式非零有效插值长度返回 `unsupported`。BS.2076-3 §9.3 描述的通用 DirectSpeakers 连续增益自动化属于后续功能。

## C11 消费

宿主通过 `find_package(OpenObjectAudio CONFIG REQUIRED)` 链接 `OOA::ooa`。读取器从宿主提供的固定长度 `read_at` 数据源同步读取，打开时选择节目并验证绑定和时间线。每次读取交付拥有型 `ooa_frame`；独立元数据句柄提供节目清单、原始 AXML、TrackUID、物理轨号、CHNA 行及对象和 pack 路径。读取器销毁后，已持有的帧和元数据仍可独立访问。

帧内的 `OOA_ADM_POLAR` 更新保留分数采样端点，`OOA_ADM_DIRECT_SPEAKER` 元素保留原生 polar 位置、范围、扬声器标签、common pack ID、增益和频率字段。具备 `OOA_CAP_SCENE_RENDER` 的构建可用通用 `OOA_SCENE_PROFILE` 生成目标 PCM。调用步骤和错误语义见[宿主接口](../HOST_API.md#admbw64-的-c-接口)，独立 C 工程见[安装消费](../../tests/installed_adm_c/README.md)。

## 命令行

`ooa` CLI 通过同一 C 接口读取带 ADM 元数据的 WAVE、RF64 与 BW64 文件：`programmes` 列出节目并逐个检查能否打开，`tracks` 按物理轨列出各节目的 TrackUID、CHNA 行与对象路径，`inspect` 报告源长度、声明长度、实际可读长度、绑定与逐块场景，`render` 经场景渲染器写出恰为可读长度的 WAVE，sidecar 记录扬声器身份与渲染 profile。没有 ADM 区块的普通 WAVE 不进入 ADM 路径。见[文件工具](../HOST_API.md#admbw64-文件)。

## C++ 消费与所有权

使用[独立安装说明](../../tests/installed_adm/README.md)配置 `OpenObjectAudioAdm::adm`。一个 worker 串行使用一个 reader：

1. `AdmReader::open(path, options)` 或传入独占的 `std::istream`；打开阶段完成元数据、选择、绑定与时序验证。
2. 保存 `metadata()`，按其采样率和相同 epoch 创建 `EarRenderer`。
3. 循环调用 `read(max_frames)`，把每个拥有型帧交给 renderer。一次调用可以少于请求帧数；空指针表示精确 EOF。
4. 跳转时调用 `seek(sample, new_epoch)` 并对 renderer 执行 `reset(new_epoch)`。seek 后保留跨越目标样本的原始运动端点。

读取失败保持逻辑位置和 epoch。I/O 可通过下一次成功 seek 恢复；PCM 已读出、公共帧尚未交付时的分配失败也保留原逻辑位置。调用方分别处理 `AdmReaderError` 和实际 `std::bad_alloc`。诊断包含容器/XML/绑定/时间线/读取阶段，以及已知的字节位置、XML 行列、CHNA 行或来源路径。

帧和元数据可以在 reader 销毁后继续使用。原始 AXML 使用共享别名持有，其所有者同时保留不可变解析图。宿主持有多少个返回帧，由宿主决定。动态卸载前释放该共享库创建的全部对象和异常。实验性 C++ 套件要求匹配的编译器、标准库和 ABI，更新套件时重新构建客户端。

## 资源与验证边界

所有解析、编译、读取和当前 renderer 都在工作线程运行。限制按真实成本分别计量：XML 字节/节点/展开名称、图深度和路径、绑定搜索、共享块、端点预检、每帧可变元数据和 PCM 请求负载。默认 PCM 请求预算为 1 MiB，当前计划的可变元数据预算为 8 MiB；这些计数独立于分配器开销和进程 RSS。创建 `SceneFrame` 时，输入计划与返回帧可能同时持有一份元数据。

自动验证使用原创多轨信号、真实 BW64 区块和独立参考。测试分别核对源 PCM、身份、精确时间和目标输出，并覆盖分块、seek、失败恢复及持有对象的寿命。参考分为完整 Python EAR 文件渲染、自定义顶侧布局的 polar 组件和闭式数值向量；各自的证明范围独立记录。具体平台、次数和差值见[验证记录](../VALIDATION.md)。

Cartesian、活动 extent/diffuse/divergence、屏幕/zone/channelLock、Matrix、HOA、活动 AVS、双耳输出、S-ADM、压缩 XML 及更广制作 profile 均按后续范围推进。ADM 点对象与 DirectSpeakers 使用通用直接声渲染的 2、6、8、10 路目标，7.1.4 和 9.1.6 超出本 profile 的目标范围。具体几何见[渲染合同](../rendering.md)。
