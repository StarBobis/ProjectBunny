# CustomShader

通过自定义元素定义图形着色器文件、状态、资源和绘制，再用 `run` 调用。

```ini
[CustomShaderDraw]
vs = draw_vs.hlsl
ps = draw_ps.hlsl
o0 = set_viewport bb
draw = 3, 0

[Present]
run = CustomShaderDraw
```

需提供实际 HLSL；两个文件入口均为 `main`，当前图形路径分别编译为 `vs_6_0`、`ps_6_0`，两阶段都必须可用。部署编译器时保留配套的 `dxcompiler.dll` 与 `dxil.dll`。

共享图形根签名提供 space 0 的 t0–t127 与 s0 线性 clamp 采样器，t120 用于 IniParams。默认深度和模板关闭，输出单个非 MSAA 颜色目标。不能把游戏的整套根签名或 DX11 管线合并规则作为隐含前提。

只配置 `cs` 的自定义元素可以从带 GPU 记录上下文的替换命令列表调用。图形元素与计算元素分别创建各自的 PSO。

## 当前可直接配置的图形状态

```ini
[CustomShaderDraw]
vs = draw_vs.hlsl
ps = draw_ps.hlsl
cull = none
topology = triangle_list
blend = add src_alpha inv_src_alpha
draw = 3, 0
```

| 字段 | 值 |
| --- | --- |
| `vs/ps` | 当前图形路径接入的文件 |
| `blend` | `disable` 或 `操作 源因子 目标因子` |
| `cull` | none/front/back |
| `topology` | point_list、line_list/strip、triangle_list/strip 及支持的邻接/patch 形式 |
| `o0`–`o7` | 自定义元素识别的渲染目标槽。值含 `bb` 时使用后备缓冲 |

混合操作支持 add、subtract、rev_subtract、min、max；常用因子为 zero、one、src_alpha、inv_src_alpha、src_color、dest_color 及对应逆值。

当前独立图形路径会忽略 `alpha`、`fill`、`front` 和 `sample_mask`。光栅化使用实心填充，正面按顺时针判断。

深度、模板、采样器和逐目标混合的完整 DX11 状态集合不视为兼容。需要这些状态时，先核对当前执行路径，避免得到默认状态却误以为配置生效。

## 沿用调用者的图形管线

在替换绘制里，用 `scope = caller` 保留当前管线的顶点阶段、输入布局和根签名。在该作用域内可配置混合、剔除、深度状态，以及通过 `ps` 指定像素着色器。像素着色器可以是 `.hlsl` 或预编译字节码。

```ini
[CustomShaderMaskPass]
scope = caller
ps = capture_mask.dxil
cull = back
depth_enable = true
drawindexed = from_caller
```

像素着色器的输入签名和资源寄存器须与继承的顶点输出及根签名相容。该调用沿用已经绑定的渲染目标。管线创建失败时跳过这条自定义绘制，后续绘制继续使用游戏原管线。

## draw / dispatch

| 命令 | 参数 |
| --- | --- |
| `draw` | 顶点数、首顶点 |
| `drawindexed` | 索引数、首索引、基础顶点 |
| `drawinstanced` | 每实例顶点数、实例数、首顶点、首实例 |
| `drawindexedinstanced` | 每实例索引数、实例数、首索引、有符号基顶点、首实例 |
| `dispatch` | X、Y、Z 线程组数 |
| `draw = from_caller` | 沿用调用者绘制参数 |
| `drawindexed = from_caller` | 沿用调用者索引绘制参数 |
| `draw = auto` | 从当前 VB0 的视图大小和步长推导顶点数，绘制一个实例 |
| `drawindexed = auto` | 从当前 R16/R32 索引视图推导索引数，绘制一个实例 |
| `drawindexedinstanced = auto` | 推导索引数，沿用当前绘制调用的实例数和首实例 |

在原绘制的替换命令列表内，两条实例绘制命令都接受整数和运行时数值表达式。例如 `drawindexedinstanced = 12, $copies, 0, -2, 4` 使用当前索引绑定，从实例 4 开始绘制。参数数量错误或数值越界会跳过该条命令。

独立的 Present 图形元素可以按顺序执行多条绘制。每条命令使用抵达该行时的 IniParams、像素纹理和索引缓冲区。`run = CustomShaderDraw` 默认在呈现前调用一次元素，`post run = CustomShaderDraw` 在呈现后绘制到新的当前后缓冲区。每次调用依次执行该元素自身的 pre 和 post。

下例使用 Mod 自带的 16 位索引文件。顶点着色器可根据 `SV_VertexID` 查找或生成顶点。将资源格式换为 `R32_UINT` 即可使用 32 位索引。

```ini
[ResourcePanelIndices]
type = Buffer
format = R16_UINT
filename = panel.ib

[CustomShaderPanel]
vs = panel-vs.hlsl
ps = panel-ps.hlsl
ib = ResourcePanelIndices
drawindexed = auto

[Present]
run = CustomShaderPanel
```

要绘制其中一段，可以写 `drawindexed = 6, $first, -2`，三个参数依次为索引数、首索引和有符号基顶点。`drawindexedinstanced` 还可指定实例数和首实例。文件缺失、`ib = null` 或索引范围超过视图时会跳过对应绘制。修改索引文件后按 F10 重载。

如果顶点着色器用 `SV_VertexID` 生成顶点，可以用 Mod 缓冲区的长度控制顶点数。在上例的图形元素中设置 `vb0 = ResourceRows`，并将绘制命令改为 `draw = auto`。例如 `ResourceRows` 的 `stride = 12` 且文件为 74 字节时，绘制 6 个顶点。显式绘制也可以写成 `draw = $count, $first`。

独立元素可以逐条改绑或清空 `vb0` 至 `vb31`。自动计数始终使用当前 VB0。优先采用资源的 `stride`，省略时按 `format` 的元素大小计算，两者均缺省时按整个缓冲区作为一个元素。VB0 缺失、数据不足一个元素或步长超过 2048 字节时，自动绘制会跳过。独立 Present 使用空输入布局。顶点着色器从 `POSITION`、`TEXCOORD` 等属性读取数据时需要游戏输入布局，相关调用链走游戏绘制入口。

### Present 间接绘制

在 `[Present]` 调用的独立图形 CustomShader 中，可以把绘制参数写入 Mod 的只读 `Buffer`。例如，以下文件在偏移 0 存放非索引绘制参数，在偏移 16 存放索引绘制参数。

```ini
[ResourceDrawArgs]
type = Buffer
filename = draw-args.buf

[Present]
run = CustomShaderPanel

[CustomShaderPanel]
vs = panel-vs.hlsl
ps = panel-ps.hlsl
drawinstancedindirect = ResourceDrawArgs, 0
ib = ResourcePanelIndices
drawindexedinstancedindirect = ResourceDrawArgs, 16
```

| 命令 | 按文件顺序排列的 32 位小端整数 |
| --- | --- |
| `drawinstancedindirect`（16 字节） | 每实例顶点数、实例数、首顶点、首实例 |
| `drawindexedinstancedindirect`（20 字节） | 每实例索引数、实例数、首索引、有符号基顶点、首实例 |

字节偏移可用变量或表达式，须为 4 的非负整数倍，并留足一整条记录。索引绘制还需要当前 `ib` 覆盖指定的首索引和索引数。计数或实例数为零时，此次绘制不产生图元。

参数可来自 `filename`、内联 `data` 或指向它们的 `ref` 别名。当前实现会跳过空别名、无效的参数窗口、越界索引范围、已作为 GPU 输出的缓冲和 `compute_scope=recording` 资源。F10 重载后，新绘制使用新配置，先前已提交的绘制继续使用提交时的参数。

三种 `auto` 写法适用于普通替换命令列表。数量按实际绑定的视图计算，游戏绑定和 Mod 替换绑定都可用。未绑定、步长为零、索引格式不支持或数据不足一个元素时，跳过该次绘制。旧版 DX12 的 `drawindexed = auto` 会继承调用者的实例范围，依赖这一行为的 Mod 请改用 `drawindexedinstanced = auto`。

完整图形文件结构见[常用写法](./recipes)。

### GPU 写入的绘制参数

游戏绘制替换可以接续同一次调用中的独立计算着色器。下面的 CS 使用 `RWBuffer<uint>` 写出四个 32 位无符号整数，依次是每实例顶点数、实例数、首顶点、首实例。写入和绘制在同一张 DIRECT 命令列表中执行。

```ini
[ResourceDrawArgs]
type = RWBuffer
format = R32_UINT
array = 4
compute_scope = recording

[CustomShaderWriteArgs]
cs = write-args.hlsl
cs-u0 = ResourceDrawArgs
dispatch = 1, 1, 1

[CommandListDrawFromGPU]
run = CustomShaderWriteArgs
drawinstancedindirect = ResourceDrawArgs, 0
```

在目标绘制的覆盖中调用 `run = CommandListDrawFromGPU`。要替代原绘制可同时设置 `handling = skip`。运行到每条间接绘制时会复制当前 16 字节参数。随后再次写入同一缓冲时，已记录的绘制继续使用先前的副本。使用别名或字节偏移表达式时，偏移须按 4 字节对齐，并且资源必须覆盖全部参数。

每次调用需要先由独立 CS 的直接 `dispatch` 写满该记录。未提交的其他命令列表、前一次游戏调用、线程组数来自 GPU 的间接派发、可被提交时采样器或 UAV 计数器检查取消的派发，都不能为此路径提供参数。重新录制的游戏命令列表使用新配置。已关闭的命令列表重播时继续运行原来的生产者和绘制。`drawindexedinstancedindirect` 目前仅支持前述 Present 只读参数路径。

用 `compute_scope = command_list` 声明由同一命令列表的多次调用共享的缓冲。直接派发写入后，后续的 `vbN = Resource名称` 或 `cs-tN = Resource名称` 可绑定同一份 GPU 缓冲。`Resource名称->size` 可用来检查结果是否就绪。命令列表重置或 F10 重载后，新录制的命令需要重新生成数据。

如果着色器在首次读取之前一定会覆盖整块输出缓冲，可在该缓冲区声明 `compute_full_write = 1`。命令分配器成功重置后，后续录制可复用分配器中同尺寸的缓冲区，上一次使用的字节可能仍在其中。部分写入和依赖初始值的着色器应使用常规缓冲区声明。

独立计算着色器可以用 `Buffer<float4> IniParams : register(t120)` 访问参数，元素编号与 `Texture1D<float4>` 一致。缓冲区形式直接读取录制时写入的上传区，适合只传少量绘制参数的派发。

计算着色器可声明 `compute_native_inputs = cs-cb0, cs-t0`，直接使用当前游戏计算管线已绑定的只读原生表槽。每个槽必须是空间 0 中单独声明的 CBV 或缓冲区 SRV，并在执行这条计算命令时处于可读状态。其余输入和输出使用命名的结构化或字节地址缓冲，并通过 GPU 地址绑定。根缓冲描述符没有视图长度，着色器需要使用与资源声明一致的元素范围。采样器、纹理、带计数器的输出和间接派发沿用常规计算绑定。

从绘制命令调用计算着色器时，`compute_native_inputs = vs-cb1` 可将游戏顶点着色器描述符表内的 `b1` 作为计算着色器的 `b1` 使用。

`compute_native_inputs` 也可声明 `cs-uN`，供位于原生派发之后的计算着色器读取结构化缓冲区 UAV。运行时沿用游戏的原生绑定，并录制 UAV 屏障。模组着色器应只读取这个槽，计算输出写入另行声明的模组资源。

`compute_recording_context = cs-cb13` 将声明槽内的 16 字节常量块绑定为四个 `uint`，依次为当前 Present 序号、重载代次低 32 位、重载代次高 32 位和保留值。`compute_shared_uavs = cs-u1` 可显式绑定跨命令列表复用的命名模组缓冲。着色器负责初始化、限制访问范围和验证数据代次。原生命令涉及多个队列时，读写仍须处于游戏已有的队列依赖范围内。

需要配对相邻渲染帧的着色器可以用 `compute_recording_context = cs-cb13, rendered`。第一个 `uint` 此时是渲染序号。主交换链 Present 只在观察到新的应用图形提交时推进该序号。命令列表内的录制期快照跟随 Reset 和加载代次。

### 插帧和生产者快照

插帧路径可以重复绘制已经完成的几何，绘制前可能没有新的原生蒙皮派发。渲染序号用于限制快照的有效期。绘制和快照的对应关系由模组的计算着色器验证。

- 在原生生产命令之后把实例标识、加载代次、生产时的渲染序号和所需数据写入共享缓冲。实例标识可以来自原生输出的稳定属性或顶点样本。
- 绘制时在有限的历史范围内，用原生输入匹配最新的快照。当前实例匹配成功且唯一时才启用替换。同样验证上一帧数据，用该数据生成上一帧顶点流供运动矢量使用。
- 为缺少上一帧数据的情况定义行为。模组接受局部暂时没有模型运动时，可以在上一帧顶点流使用已核验的当前姿态。当前快照缺失或匹配歧义时，保留原绘制。

`Resource名称 = sample vb0 8` 可在支持顶点采样的绘制中读取前八行，供后续计算使用。省略行数时读取整个顶点流。

`sample ib typed reuse` 和 `sample vb0 8 reuse` 适用于同一次命令列表录制中重复读取同一原生缓冲区的绘制。模组声明此范围在两次取样间保持稳定时，运行时可复用已经生成的 GPU 样本。复制、写入屏障、别名、命令列表重置和配置代次变化会使对应样本失效。录制中已明确观察到顶点缓冲的读状态时，`reuse` 也允许当前绘制直接使用原生缓冲。

## 计算着色器的临时纹理

用 `compute_scope = recording` 为当前命令列表声明可由计算着色器写入的纹理。以下示例先写入两层纹理，再在同一次命令列表调用中通过 SRV 读取。着色器分别声明 `RWTexture2DArray<uint> : register(u0)` 与 `Texture2DArray<uint> : register(t0)`。

```ini
[ResourceLayers]
type = RWTexture2DArray
width = 128
height = 64
array = 2
format = R32_UINT
compute_scope = recording

[CustomShaderWriteLayers]
cs = write_layers.hlsl
cs-u0 = ResourceLayers
dispatch = 16, 8, 2

[CustomShaderReadLayers]
cs = read_layers.hlsl
cs-t0 = ResourceLayers
dispatch = 16, 8, 2

[CommandListProcessLayers]
run = CustomShaderWriteLayers
if compute_dispatch_succeeded
    run = CustomShaderReadLayers
endif
```

单张纹理使用 `RWTexture2D` 和 `Texture2D`，省略 `array`。纹理有一个 mip，格式须支持 GPU 的 typed UAV 写入，声明维度须与着色器一致。首个派发负责初始化后续会访问的像素和层。同一派发中，资源只能以 SRV 或 UAV 之一绑定。每次命令列表调用须先完成写入才能读取，纹理也随所属记录失效。
