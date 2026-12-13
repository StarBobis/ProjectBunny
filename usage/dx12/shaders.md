# 着色器覆盖与模型筛选

## ShaderOverride

```ini
[ShaderOverrideExample]
hash = 0123456789abcdef
CheckTextureOverride = ps-t0
```

Hash 使用 64 位着色器标识。命中后可以调用命令列表。对直接绘制和直接派发，`handling = skip` 可跳过游戏的原始调用。

一次绘制同时命中多个图形着色器时，按 VS → HS → DS → GS → PS 执行对应的覆盖命令。计算派发按 CS 匹配。同一着色器可能被多个物体共用。要限定到部件，结合资源检查与 TextureOverride 的绘制条件。

### 间接绘制与派发

游戏通过 [`ExecuteIndirect`](./runtime-values#executeindirect) 发出绘制或派发时，已登记且以 Draw、DrawIndexed 或 Dispatch 结束的命令签名会触发完整 `ShaderOverride` 和 `ShaderRegex` 命令，包括标量赋值、条件、命名 CommandList、`handling = skip`/`abort`、`CheckTextureOverride`、SRV/CBV/UAV/IA 资源覆写与自动恢复，以及自定义绘制/派发。

间接绘制的 pre 和 post 均可读取当前管线的 `vs`、`hs`、`ds`、`gs`、`ps` 索引；间接派发可读取计算阶段的 `cs` 索引。把下面的片段放入匹配段或其命名列表，只有当前 VS 和 PS 的 [`filter_index`](#在命令列表中读取另一个阶段的着色器) 同时匹配时，才在 post 中把绘制类型写入已声明的全局变量 `$last_kind`。

```ini
if vs == 11.5 && ps == -2.25
    post $last_kind = draw_type
endif
```

同时，Mod 侧的 `drawinstancedindirect`、`drawindexedinstancedindirect` 与 `dispatchindirect` 支持直接读取另一条命令列表或先前计算派发写入的持久 GPU UAV 缓冲（跨命令列表自动管理状态转换）。[蒙皮覆盖](./texture-overrides#计算输出替换)按原逻辑处理。

### 计算派发的前后命令

普通游戏 `Dispatch` 会先运行 CS 哈希对应的 ShaderOverride，再按组顺序运行命中的计算 ShaderRegex。两者均可使用标量赋值、条件和命名 CommandList。如果实际绑定了显式 CS 替换文件，该 CS 只运行直接哈希段。下面的例子只跳过 X 方向恰好有一个线程组的派发，并在 post 中保存原始组数。

```ini
[Constants]
global $last_groups = 0

[ShaderOverrideCompute]
hash = 0123456789abcdef
local $groups = thread_group_count_x * thread_group_count_y * thread_group_count_z
if thread_group_count_x == 1
    handling = skip
endif
post $last_groups = $groups
```

直接派发的 `handling = skip` 生效后，post 仍会运行。`pre handling = abort` 会结束本次前置命令链，包括尚未执行的后续正则组。原始派发是否执行取决于此前是否已经执行过 `skip`。

要用游戏当前的 CS 和绑定资源再派发一次，可在上述哈希段、计算正则组或它们运行的 CommandList 中写 `dispatch = x, y, z`。三个参数按命令所在位置求值，小数向零取整，每个方向允许 0 到 65535。零组为空派发，越界和非有限值会跳过该条命令。`draw = from_caller` 会使用游戏原始的三个线程组数。

```ini
[ShaderOverrideReplay]
hash = 0123456789abcdef
handling = skip
post draw = from_caller
```

这个例子在 post 派发一次。将最后一行改成 `post dispatch = thread_group_count_x, 1, 1` 可以只沿 X 方向派发。F10 可重载这些命令。

#### 查询游戏 CS 的纹理覆盖

普通游戏 `Dispatch` 的前后命令和命名命令列表可以读取空间 0 的 `cs-t0` 至 `cs-t127`。例如，在计算着色器覆盖段中用 `$index = cs-t3` 读取该槽命中的 [TextureOverride 索引](./texture-overrides.md)，用 `if cs-t3->tocandidate` 判断是否命中。显式设置 `filter_index = 0` 也算命中。查询不会执行覆盖段的命令。派发的顶点、索引和实例数量均按 0 匹配。

未绑定或重载后尚未观察到的槽、已释放的描述符资源，以及无法确定唯一跟踪分配的根缓冲槽返回 `-0.0`，已绑定且没有匹配时返回 `+0.0`，两者的 `->tocandidate` 都返回 0。兼容的 `cs-tN` 替换从赋值行生效，描述符表槽可用 `null` 清空。查询只检查所读槽，实际派发还要满足其余槽和资源状态的要求。这项查询不适用于独立 CustomShader 或间接派发。

#### 替换游戏 CS 的输入和输出

`cs-tN` 和 `cs-uN` 从赋值位置起生效。下面的游戏派发从 `ResourceNewInput` 读取，写到原来的 UAV。post 再把输出改到 `ResourceResult`，用同一游戏 CS 和组数再运行一次。下次游戏调用从游戏自己的绑定开始。

```ini
[ShaderOverrideComputeSlots]
hash = 0123456789abcdef
cs-t0 = ref ResourceNewInput
post cs-u0 = ResourceResult
post draw = from_caller

[ResourceNewInput]
type = Buffer
stride = 4
filename = input.buf

[ResourceResult]
type = RWStructuredBuffer
stride = 4
array = 1024
```

缓冲区的格式或结构步长应与游戏槽兼容。使用 GPU 地址直接绑定的缓冲区时，Mod 缓冲区至少要覆盖从游戏绑定地址到原缓冲区末尾的字节数。描述符表里的槽位还支持 `cs-tN = null`、`cs-uN = null` 和兼容的 Texture2D 文件。资源别名按赋值时的目标解析。

游戏 CS 的常量缓冲区用 `cs-cbN` 绑定，`N` 对应 HLSL 的 `register(bN)`。下面的游戏派发读取文件中的常量。post 重放时将同一槽清空，着色器读取到零。根 CBV、有界描述符表内的 CBV 和内联 32 位根常量均支持文件替换和清零。

```ini
[ShaderOverrideComputeConstants]
hash = 0123456789abcdef
cs-cb0 = ref ResourceConstants
post cs-cb0 = null
post draw = from_caller

[ResourceConstants]
type = Buffer
filename = constants.buf
```

按着色器的常量布局写入二进制文件。对于根 CBV 和描述符表 CBV，代理处理 256 字节对齐，可见范围最多为源数据的前 64 KiB，短数据的补齐部分读零。也可以绑定当前命令列表复制出来的缓冲区或已写入的 Mod UAV。如果游戏将该槽声明为 DATA_STATIC，则使用文件或其他录制时已确定的不可变上传数据。派发结束后恢复原来的根地址和描述符表。

对于内联根常量，文件前 4 个字节对应根参数的第一个 32 位值，最多读取根签名声明的长度。数据过短时，末尾的字节读零。游戏可以分次写入常量。代理要观察到该槽的所有字都已写入，才能在派发后恢复它。换根签名、重置命令列表或 F10 重载后，需要重新观察完整写入。对于游戏的间接派发，代理按命令签名将受影响的字恢复为零，并保留其余字。如果命令签名无法识别，需要等游戏重新写入。内联槽可以读取文件、当前命令列表复制出的缓冲区，或前一次派发已经写入的 Mod UAV。后两种来源由 GPU 在派发前读取。一次派发可以同时替换多个内联槽，也可以一起更改根缓冲区或描述符表中的槽。

例如下面的配置在记录游戏派发时复制缓冲区，用复制结果替换 `b3`，沿用游戏的线程组数。游戏随后在其他命令中读取 `b3` 时仍可见原值。

```ini
[ShaderOverrideInlineConstants]
hash = 0123456789abcdef
ResourceConstantsCopy = copy ResourceConstants
cs-cb3 = ResourceConstantsCopy

[ResourceConstants]
type = Buffer
stride = 4
filename = constants.buf
```

找不到资源、根 SRV/UAV 缓冲区过短或无法复制整组绑定时，显式派发会跳过，原本要执行的游戏派发继续使用原配置。`handling = skip` 仍然生效。无界描述符表整体改绑、短尾根 CBV 的未知默认堆位块传输（带精确字节零填充）、向量分量级内联根常量掩码、非整元素根 SRV/UAV 位块传输，以及 SM 6.6 `SamplerDescriptorHeap[]` 动态采样器继承均已接入。

要在同一次游戏派发中另运行一个计算着色器，可以从哈希段、计算正则组或命名 CommandList 调用带有独立 CS 的 CustomShader。例如下面的 Mod 按游戏的线程组数写入自己的缓冲区，游戏随后继续使用原管线和原 UAV。

```ini
[ShaderOverrideComputeAux]
hash = 0123456789abcdef
run = CustomShaderAux

[CustomShaderAux]
cs = aux.hlsl
cs-cb2 = ref ResourceAuxConstants
cs-u0 = ResourceAux
draw = from_caller

[ResourceAuxConstants]
type = Buffer
filename = aux-constants.buf

[ResourceAux]
type = RWStructuredBuffer
stride = 4
array = 1024
```

`aux.hlsl` 的 `u0` 对应 `ResourceAux`，着色器应自行检查写入下标。也可以写 `dispatch = x, y, z` 指定组数。一次 `run` 会在调用处依次执行 CustomShader 的 pre 和 post。写成 `post run = CustomShaderAux` 可将整个调用移至游戏派发之后。随后可用 `if compute_dispatch_succeeded` 检查结果。至少一次派发成功、且该次调用的派发均成功时，结果为 1。着色器缺失、所需资源未绑定或组数无效时，结果为 0。

在带独立 `cs` 的 `[CustomShader]` 中，`dispatchindirect = ResourceArgs, $offset` 从参数缓冲读取 X、Y、Z 三个连续的 32 位无符号线程组数。第二个参数是字节偏移，可写整数或表达式，须按 4 字节对齐且剩余至少 12 字节。可以使用文件缓冲、命名别名、命令列表复制的缓冲或本次录制中先前着色器写入的缓冲。缓冲中的组数须符合 D3D12 限制，每个方向最大 65535。`compute_dispatch_succeeded` 表示这次调用已成功录制。任一维为零，或提交时所需的易变采样器或 UAV 计数器失效，GPU 可以执行零个线程组。来源无效、录制期缓冲尚未写入或偏移越界会使录制失败。绘制命令列表和普通游戏 Dispatch 均可调用此类 CustomShader。[D3D12 派发参数](https://learn.microsoft.com/zh-cn/windows/win32/api/d3d12/ns-d3d12-d3d12_dispatch_arguments)

如果 `aux.hlsl` 声明了 `cbuffer Settings : register(b2) { float4 tint; };`，文件开头的四个浮点数就是 `tint`。独立 CS 也能从 GPU 复制的缓冲区和此前派发写入的 Mod UAV 读取常量。对于 `space0` 中从 `b2` 开始、长度为 2 的常量缓冲区数组，`cs-cb2` 和 `cs-cb3` 分别控制两个元素。

如果 `aux.hlsl` 声明了 `Texture2D<float4> color : register(t1);`，省略 `cs-t1` 就可以读取游戏计算描述符表中同号的纹理。缓冲区同样保留游戏视图的起点和元素数量，纹理保留格式、分量映射、mip 和数组切片。对于有界 SRV 数组，每个寄存器分别继承，也可以用 `cs-tN = Resource名称` 显式赋值，或用 `cs-tN = null` 让该元素读零。

在计算命令中，`cs-tN = Resource名称` 会绑定这一行选定的文件纹理或已捕获的游戏纹理。即使派发前清空或改写该名称，已经绑定的槽仍使用原视图。下面的例子让同一次派发从 `t1` 读取原图，从 `t2` 读取替换图。

```ini
[CustomShaderCompare]
cs = compare.hlsl
ResourceChoice = ref ResourceOriginal
cs-t1 = ResourceChoice
ResourceChoice = ref ResourceReplacement
cs-t2 = ResourceChoice
ResourceChoice = null
dispatch = 1, 1, 1
```

如需让空源保留计算输入，可以写 `cs-t1 = ResourceOptional unless_null`。资源为空、文件缺失或本次录制尚未产生所需缓冲时，`t1` 保持之前的显式绑定。若之前没有给 `t1` 赋值，它继续继承游戏槽。存在的纹理或缓冲仍会替换 `t1`，其维度、格式和状态须满足消费方要求。直接写 `cs-t1 = null unless_null` 仍会解绑。

游戏 CS 的 `[ShaderOverride]` 中也可以这样改绑纹理。读取从图形槽捕获的游戏资源时，DX12 需要在当前列表上确认视图覆盖的子资源状态，并在派发后恢复。若状态未知，或游戏继承的 UAV 与读取视图覆盖同一子资源，原游戏派发使用原有绑定。独立 CS 的失败可通过 `compute_dispatch_succeeded` 检查。

版本 1.1 的静态描述符按录制时的视图绑定。易变描述符在每次提交时核对，游戏在 `Close` 之后合法更换的视图会在当次执行生效。录制时若同一资源同时作为继承输入和 Mod 输出 UAV，独立派发会跳过。易变槽在提交前才变得不兼容、被清空或与输出冲突时，该槽读零。如果跟踪器无法确认游戏资源的生命周期，静态槽会使派发跳过，易变槽读零。如需显式提供纹理，可绑定同一命令序列中由独立 CS 写出的兼容二维纹理。

游戏通过根地址绑定缓冲区时，独立 CS 可以用同号的 `StructuredBuffer<T>` 或 `ByteAddressBuffer` 读取它。例如，游戏的 `t5` 指向某个缓冲区内的第 16 字节，则 `StructuredBuffer<float3>` 的第一个元素从第 16 字节开始，下一个从第 28 字节开始。可见长度按分配末尾的完整元素计算。如果起点无法表示为整数个元素，代理会在每次执行时把这段数据复制到临时 GPU 缓冲区。此时需能确认源缓冲区的复制状态。地址未绑定、与输出 UAV 冲突或所需状态未知时，独立派发跳过。显式赋值和 `null` 仍然优先。

要读取 Mod 自带的纹理，可以给独立 CS 的 `cs-tN` 指定文件资源。例如，下面的 `sky_filter.hlsl` 从 `TextureCube<float4> sky : register(t4);` 读取六个面及其 mip。运行这段命令时，游戏可以没有绑定 `t4`。

```ini
[ResourceSky]
filename = sky.dds

[CustomShaderSkyFilter]
cs = sky_filter.hlsl
cs-t4 = ResourceSky
dispatch = 1, 1, 1
```

DDS 支持 `Texture1D`、`Texture1DArray`、`Texture2D`、`Texture2DArray`、`Texture3D`、`TextureCube` 和 `TextureCubeArray`。按文件实际布局声明 HLSL 类型。立方体须包含全部六个面，体纹理的深度随 mip 缩小。寄存器数组中的每个元素可指定不同文件。UINT 格式使用 `uint`，SINT 使用 `int`，浮点和归一化格式使用 `float`。普通 BMP、PNG 等 WIC 图像按单层 RGBA 的 `Texture2D<float4>` 读取。所需文件缺失、DDS 数据截断或声明与视图不匹配时，本次独立派发跳过。修改文件并按 F10 后，新录制的命令使用新内容，已录制的命令可继续读取原图。

要让独立 CS 读取先前绘制绑定的游戏纹理，可在绘制时用 `ResourceImage = ref ps-t3` 保存视图，再在 CustomShader 中写 `cs-t8 = ResourceImage`。HLSL 的 `t8` 应与捕获视图的维度、数值类型和采样数兼容。命令列表内的状态要求见[捕获当前纹理](./resources.md#捕获当前纹理)。

独立 CS 可以直接声明采样器。例如，`SamplerState surface : register(s1);` 配合 `tex.SampleLevel(surface, uv, 0)` 会沿用游戏计算阶段 `s1` 的过滤、寻址、边框颜色和 LOD 设置。支持根签名中的静态采样器、游戏采样器描述符表和有界采样器数组（寄存器空间 0）。如果游戏没有声明这个普通采样槽，使用 DX11 的默认线性过滤和 clamp 寻址。[DX11 计算阶段默认采样器](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-cssetsamplers)

SM 6.0–6.5 的独立 CS 也可以声明 `SamplerState taps[] : register(s1);`。例如 `taps[0]` 和 `taps[4]` 分别继承游戏的 `s1` 和 `s5`，未访问的中间槽可以使用其他过滤器。编译后的 DXIL 必须能确定每个下标为常量，且所需描述符必须能放入同一采样器堆。运行时下标或超出堆容量会使该独立派发跳过。

对于普通的非比较 `SamplerState`，若游戏已声明的采样器表未绑定或描述符尚未就绪（静态或易变槽均适用），独立派发会回退到默认线性 clamp 采样器继续执行；仅在静态采样器类型不匹配时跳过。`SamplerComparisonState` 需要游戏同号槽提供比较过滤器，采样器表未绑定、未就绪或类型不匹配时，该独立派发跳过。易变槽可以在命令列表关闭后填写或更换。每次提交按当时的描述符决定是否执行，`compute_dispatch_succeeded` 表示录制成功。INI 中的 `sampler =` 属于图形像素阶段设置。

独立 CS 也可以省略 `cs-uN`，直接写入游戏计算描述符表中同号的 UAV。例如，`RWBuffer<uint> dst : register(u1);` 会沿用游戏 `u1` 的格式、起始元素和元素数量。纹理 UAV 保留游戏视图的 mip 与切片。有界数组中的每个槽可以分别继承、指定 Mod 资源，或用 `cs-uN = null` 丢弃该槽的写入。显式清空一个输出后，其余输出继续工作，派发仍可成功。

游戏通过根地址绑定 UAV 时，独立 CS 可以用同号的 `RWByteAddressBuffer` 或 `RWStructuredBuffer<T>` 读写从该地址起的完整元素。例如，游戏的 `u4` 指向 48 字节缓冲区的第 16 字节，`RWStructuredBuffer<uint3>` 的两个元素分别从第 16、28 字节开始。此时起点无法用 12 字节的整数倍表示，代理会在每次执行时复制这两个元素，派发后写回原位置；前 16 字节和末尾 8 字节保留。需要复制时，代理须在当前录制中观察到该缓冲区进入 UAV 状态，否则独立派发跳过。如果起点满足描述符对齐要求，则直接读写原缓冲区。[D3D12 根描述符支持的类型](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-descriptors-directly-in-the-root-signature)

游戏资源需处于允许 UAV 访问的状态。静态输出以录制时的视图为准，易变输出在每次提交时核对。同一缓冲区在录制时同时作为输入和输出，或同时绑定到两个输出时，独立派发跳过。普通易变输出在提交前才变成空槽、视图类型不兼容或与输入冲突时，该槽丢弃写入。后续提交恢复有效绑定后可继续写入。

如果游戏的描述符表 UAV 带有计数器，可以省略对应的 `cs-uN`，在独立 CS 中使用 `AppendStructuredBuffer<T>`、`ConsumeStructuredBuffer<T>` 或 `RWStructuredBuffer<T>` 的 `IncrementCounter()`、`DecrementCounter()`。Mod 沿用游戏当前的计数值。例如游戏已向 `u3` 追加一个元素，独立 CS 的下一次 `Append` 会写第二个元素，随后游戏可以接着写第三个。数据和计数器都需要允许 UAV 访问。多个槽可使用同一计数器缓冲区内的不同计数位置。[D3D12 UAV 计数器](https://learn.microsoft.com/en-us/windows/win32/direct3d12/uav-counters)

计数器着色器需要游戏描述符表提供有效的计数器。静态槽缺少计数器、改用根地址、显式赋普通 Mod 资源或 `null` 时，独立派发跳过。对于易变槽，游戏可在关闭命令列表后设置计数器。代理在每次提交时核对，计数器缺失或与其他绑定冲突时整次独立派发跳过，恢复有效绑定后，同一条命令列表即可继续执行。这种情况下，`compute_dispatch_succeeded` 表示录制成功，最终是否执行取决于提交时的槽。

如果 `TextureOverride` 通过 `this = Resource名称` 在游戏写入描述符时替换了纹理，独立 CS 会读取该描述符实际指向的替换图。F10 后，旧描述符及其副本仍指向旧图。游戏重新写入槽后，后续录制或易变槽的下一次提交才能读到新图。若替换图无法提供游戏请求的数组切片，则保留原游戏视图。

如果想让 `aux.hlsl` 读取游戏的常量，可以省略相应的 `cs-cbN` 赋值。当前游戏计算根签名可通过描述符表、根 CBV 或内联根常量提供同一 `bN`。描述符表保留游戏视图的地址和可见长度，游戏在提交前合法更新的易变槽也会生效。显式赋值优先，需要固定读零时写 `cs-cbN = null`。

游戏使用内联根常量时，每次独立派发读取录制到该处时的值。游戏可以分多次设置一个槽。代理根据独立 CS 的反射信息检查它使用的变量，未写入的填充字可以略过。所需变量在根参数范围内缺少任何一个字时，`compute_dispatch_succeeded` 为 0。无法获取变量用量时按整个根参数检查。独立 CS 读取超出游戏根参数长度的部分会得到零。如果 F10 发生在同一条命令列表的录制过程中，并且游戏沿用之前的根签名，需要等游戏重新写全该签名的计算内联根参数，独立着色器才可继承内联常量。这也包括只有游戏使用的内联槽。已录制的派发在 F10 后再次提交仍使用原值。

根 CBV 从游戏最近绑定的 GPU 地址开始读取，保留它在缓冲区内的偏移，可见数据最多 64 KiB。若视图末尾不足 256 字节且着色器会用到这部分，代理在 GPU 执行派发时复制有效字节并补零。上传堆可以直接作为复制源。对于默认堆的短尾，代理需要在当前录制中观察到源缓冲区进入可读的常量缓冲区状态，才能在复制后恢复它。未绑定根地址、无法定位缓冲区或无法确定必要的复制状态时，`compute_dispatch_succeeded` 为 0。游戏重新设置被间接命令清除的根 CBV 后，后续独立派发可以继续继承它。

同一次派发将同一缓冲区同时用作常量和可写 UAV 时，录制会跳过这次派发。如果游戏在录制结束后才将易变槽改到有冲突的缓冲区，该槽在此次执行中读零。

## 按着色器模型与指令匹配

`shader_model` 选择候选模型。在图形绘制或直接计算派发时，对 SM4／SM5 的 DXBC 着色器可用 `.Pattern` 把命令限定到含有特定汇编指令的着色器。例如，下面的组只在像素着色器把输入寄存器直接写入 `o0.xyzw` 时运行命令列表。

```ini
[ShaderRegexPixel]
shader_model = ps_5_0
exclude_hash = 0123456789abcdef
run = CommandListPixel

[ShaderRegexPixel.Pattern]
^\s*mov\s+o0\.xyzw,\s*v\d+\.xyzw

[CommandListPixel]
x0 = 1
```

第一组从游戏原始字节码的反汇编开始匹配，后续组可以匹配前面替换过的指令。PCRE2 默认忽略大小写，`^` 和 `$` 可匹配各行。INI 会去掉模式行首尾的空白，跳过空行和 `;` 注释行，再直接拼接各行。要匹配换行请写 `\n`。省略 `.Pattern` 时，该组只按模型和哈希筛选；空的 `.Pattern` 会匹配所有通过筛选的指令文本。

`exclude_hash` 每行排除一个着色器，只影响当前组。接受 1–16 位十六进制数，可带 `0x` 前缀。无效哈希或正则会产生配置警告并禁用整组。修改 INI 后按 F10，已创建的管线也会使用新条件。

显式文件被接受后，该阶段的 ShaderRegex 命令会停用，即使文件内容与游戏原始着色器完全相同。例如，安装 PS 文件后，VS 仍可触发同一个正则组，每次绘制该组最多运行一次。按原始哈希指定的 `[ShaderOverride]` 仍然生效。删除文件并按 F10，下一次绑定管线时会恢复该阶段的正则命令。若驱动拒绝新文件，是否执行正则命令取决于最终采用的着色器来源。

对于 VS、HS、DS、GS、PS 和 CS 的 SM6 着色器，`.Pattern` 使用 DXC 的 UTF-8 反汇编文本。先按 F9 导出游戏着色器，再从对应的 `.asm.txt` 选择指令。例如，下面的规则在命中计算着色器中的屏障调用时执行命令列表。

```ini
[ShaderRegexBarrier]
shader_model = cs_6_0
run = CommandListBarrier

[ShaderRegexBarrier.Pattern]
^\s*call void @dx\.op\.barrier\(

[CommandListBarrier]
x0 = 1
```

SM6 可以用 `.Pattern.Replace` 改写 F9 文本中的 DXIL 指令，支持 PCRE2 捕获引用。例如，以下规则将一次整数写入的值从 17 改为 53。请按你的 F9 文本缩小匹配范围。

```ini
[ShaderRegexWriteValue]
shader_model = cs_6_0

[ShaderRegexWriteValue.Pattern]
(i32 undef, i32 )17(, i32 undef)

[ShaderRegexWriteValue.Pattern.Replace]
${1}53${2}
```

如果新指令需要调用 F9 文本中尚未声明的 DXIL 函数，可在同组的 `.InsertDeclarations` 中每行写一个模块级 `declare` 原型。下面的规则给写入指令加上无符号取最大值运算，UAV 将收到 53。

```ini
[ShaderRegexMaxWrite]
shader_model = cs_6_0

[ShaderRegexMaxWrite.Pattern]
^([ \t]*call void @dx\.op\.bufferStore[^\n]*?i32 undef, i32 )17(, i32 undef)

[ShaderRegexMaxWrite.Pattern.Replace]
%modValue = call i32 @dx.op.binary.i32(i32 39, i32 17, i32 53)\n${1}%modValue${2}

[ShaderRegexMaxWrite.InsertDeclarations]
declare i32 @dx.op.binary.i32(i32, i32, i32) nounwind readnone
```

Pattern 命中后，原型按书写顺序添加，已有的相同行只保留一次。也可以在前一组用 Pattern 和声明添加原型，随后由另一组调用。省略 Pattern 时只按模型和哈希链接命令。`dcl_` 声明适用于 SM4／SM5。

SM6 的 `temps` 会为替换指令分配未占用的 SSA 名称，保留游戏原有的数字编号。在上例的主节添加 `temps = result`，再将替换行改为下面这一行，即可省去手动选择 `%modValue`。

```ini
$result = call i32 @dx.op.binary.i32(i32 39, i32 17, i32 53)\n${1}${result}${2}
```

在同一组内，`$result` 和 `${result}` 引用同一个值，每条执行路径上的用法须满足 DXIL 的 SSA 规则，包括每个名称只能定义一次。多组可各自声明 `result`，每组使用独立的名称。与 Pattern 命名捕获重名会禁用该组。替换文本中需要保留字面美元符号时可写 `$$`。

声明段也支持 DXIL 命名类型（包括单行、多行结构体、压缩结构体 `<{...}>` 与 `type opaque`）。例如，`ShaderRegexBatch` 的替换指令要使用 `%ModBatch` 时，先定义元素，再定义包含这组元素的类型。Pattern 命中后，多行类型会规范化并插在函数体之前，可以用于同组或后续组的 `alloca`、`getelementptr` 等指令。与原文或前面已插入的定义相同的声明会去重。

```ini
[ShaderRegexBatch.InsertDeclarations]
%ModPair = type {
    i32,
    i32
}
%ModPacked = type <{ i32, i32 }>
%ModBatch = type { [4 x %ModPair] }
```

同一声明段可添加模块内的只读常量。每行写一个带名称的 `internal constant` 定义。例如，加入 `@modAnswer = internal constant i32 53, align 4` 后，同组或后续组的替换指令可用 `%modValue = load i32, i32* @modAnswer, align 4` 读取 53。只插入未引用的常量时，继续使用原着色器；重名且内容不同的定义会使本次补丁回退。

F9 文本中的只读查找表可保留 `internal unnamed_addr constant` 写法。`unnamed_addr` 表示只关心常量的内容，仍可按名称引用它。显式指定默认地址空间时写成 `internal unnamed_addr addrspace(0) constant`。沿用上例的 `ShaderRegexMaxWrite` 主节和 Pattern，下面的替换从表中取下标 1 的值，将 53 写入原有 UAV。

```ini
[ShaderRegexMaxWrite.Pattern.Replace]
%cell = getelementptr inbounds [3 x i32], [3 x i32]* @modTable, i32 0, i32 1\n
%modValue = load i32, i32* %cell, align 4\n${1}%modValue${2}

[ShaderRegexMaxWrite.InsertDeclarations]
@modTable = internal unnamed_addr constant [3 x i32] [i32 11, i32 53, i32 71], align 4
```

需要在多条指令间读写同一个值时，可声明带初值的 `internal global`。每次着色器调用都有独立的变量，同组或后续组插入的指令可按名称访问。默认地址空间也可显式写成 `internal addrspace(0) global`。沿用上面的 `ShaderRegexMaxWrite` 主节和 Pattern，把替换和声明两节改成下面的内容，即可读取初值 11，加上 42，写回变量后再读出 53 送往 UAV。

```ini
[ShaderRegexMaxWrite.Pattern.Replace]
%seed = load i32, i32* @modLocal, align 4\n%next = add i32 %seed, 42\n
store i32 %next, i32* @modLocal, align 4\n%modValue = load i32, i32* @modLocal, align 4\n${1}%modValue${2}

[ShaderRegexMaxWrite.InsertDeclarations]
@modLocal = internal global i32 11, align 4
```

SM6 计算着色器可在该段声明 HLSL 的 `groupshared` 线程组共享内存，同时支持 `@modScratch = external addrspace(3) global i32, align 4` 与 DXC 隐式外部链接形式 `@modTgsm = addrspace(3) global [2 x i32] undef, align 4`。同一线程组跨线程读写时，按算法需要在替换指令中加入同步。该段还支持默认链接地址空间 0 的全局变量/常量、全局别名（`alias`）、内部辅助函数定义（`define internal ... { ... }`）、函数属性组（`attributes #N = { ... }`，可配对 `declare ... #N`）以及编号/非 `!dx.*` 元数据节点（`!N = !{...}`）。未使用的类型、全局变量、属性组或元数据单独插入时保留原着色器。

DX12 用 DXC 重新汇编并验证完整容器，保留嵌入的根签名和私有数据。着色器模型、输入输出签名、管线验证数据和其他随附区块必须相容。如果修改仅添加了未引用的类型，仍使用游戏着色器。函数原型或类型定义冲突、函数调用缺少原型、有新增的外部函数未使用，或补丁未通过容器和签名验证时，该阶段同样恢复游戏着色器，纯匹配组按原文执行。修正规则后按 F10 即可重试。

每组可以有一个 `.Pattern`。要先后应用两条规则，把它们分别放入两个组，按组名排序，例如 `ShaderRegexA` 和 `ShaderRegexB`。

### 在命令列表中读取另一个阶段的着色器

用 `filter_index` 给 `[ShaderOverride]` 或 `[ShaderRegex]` 标记一个数值。在命令列表表达式里写 `vs`、`hs`、`ds`、`gs`、`ps` 或 `cs`，即可读取当前管线对应阶段的值。例如，下面的顶点着色器只会在同时绑定指定像素着色器时跳过绘制。请把两个哈希换成自己的。

```ini
[ShaderOverrideOutlinePixel]
hash = 0123456789abcdef
filter_index = 7.5

[ShaderOverrideMeshVertex]
hash = fedcba9876543210
if ps == 7.5
    handling = skip
endif
```

`filter_index` 也接受数值表达式。引用 `[Constants]` 中的全局变量时，它读取本次加载的声明初值。例如，声明 `$bias = -4` 后，`filter_index = $bias - 2.25` 得到 `-6.25`。之后在命令列表里修改 `$bias` 会影响运行时变量，索引保持到下次重新加载。

按哈希指定的 `filter_index` 优先。若该阶段没有直接指定索引，首个提供索引的匹配正则组生效，顺序与正则替换相同。只含 `filter_index` 的组也能提供索引。显式 ShaderFixes 会屏蔽对应阶段的正则索引，直接按原始哈希指定的索引仍可读取。按 F10 后，命令用新规则查询各自命令列表上已绑定的阶段。

图形 `[ShaderOverride]` 和 `[ShaderRegex]` 主节可直接写 `post $last_ps = ps`，在该次绘制的 post 阶段将像素着色器索引保存到已声明的全局变量。同一个正则组同时匹配多个图形阶段时，这条赋值只执行一次。

| 当前阶段 | 表达式读数 |
|---|---|
| 有直接覆盖或链接了正则命令，未指定索引 | `1` |
| 绑定着色器但没有匹配的覆盖，或仅有字节码替换 | `+0.0` |
| 未绑定着色器 | `-0.0` |

普通 `==` 会把两种零视为相等。用 `ps === -0.0` 可按位判断负零。如果配置主动指定 `filter_index = -0.0`，匹配时也会得到负零。 单精度浮点数的最大有限值（`FLT_MAX`）是 DX11 和 DX12 共用的“未指定索引”标记。

### 替换 DXBC 汇编指令

在 `[Rendering]` 中可以调整 ShaderRegex 匹配的 SM4／SM5 汇编文本。以下选项均默认关闭。

| 选项 | 开启后的效果 |
| --- | --- |
| `patch_assembly_cb_offsets` | 将常量缓冲区反射注释中的字节偏移改成寄存器及分量。例如，偏移 4 的单个 `uint` 显示为 `Index: 0.y`。F9 在发起导出时记录此选项。 |
| `disassemble_undecipherable_custom_data` | 在 ShaderRegex 输入中保留无法解码的 DXBC 自定义数据块，以十六进制 DWORD 表示。关闭时这些块不会出现在匹配文本中。F9 手动导出的汇编始终保留该数据，以便重新汇编。 |

按 F10 更改选项后，后续绘制和派发使用新文本匹配，旧选项的 DXBC 匹配缓存会失效。查看新的 F9 输出时请选择空目录或移走旧的同名 `.asm.txt`，F9 会保留已有文件。

主配置内重复设置时取首个非空值。若该值无效，运行时会提示并采用默认值。包含文件中的全局设置按加载顺序覆盖主配置。这两个布尔值在 `[Constants]` 之前求值，适合使用布尔字面量或不依赖 Mod 变量的表达式。

下面的规则把原本直接输出输入颜色的像素着色器改成输出蓝色。`${dst}` 取自 Pattern 的命名捕获。图形和计算着色器都可使用替换，只有替换规则的组也会生效。

```ini
[ShaderRegexBlue]
shader_model = ps_5_0

[ShaderRegexBlue.Pattern]
^[ \t]*mov\s+(?<dst>o0\.xyzw),\s*v\d+\.xyzw

[ShaderRegexBlue.Pattern.Replace]
mov ${dst}, l(0, 0, 1.000000, 1.000000)
```

每组替换第一处匹配。替换文本支持 `$1`、`${名称}` 和 `\n`；要删除匹配内容，保留空的 `.Pattern.Replace` 节。有效的显式 ShaderFixes 文件优先决定该阶段执行的字节码，移除文件后按 F10 可重新启用正则替换。替换结果按配置代际缓存在内存中。

### 跨启动复用 ShaderRegex 结果

要让游戏下次启动时复用 DXBC 或 DXIL 的匹配与替换结果，可在 `d3dx.ini` 中配置缓存目录。相对路径以 `d3d12.dll` 所在目录为基准，也可以使用绝对路径。

```ini
[Rendering]
cache_directory = ShaderCache
cache_shaders = 1
```

首次遇到着色器时，DX12 保存匹配组和成功生成的补丁，也记录未命中的结果。下次启动或按 F10 时，DXIL 纯匹配会核对 DXC 构建版本。DXIL 替换还会核对游戏原始容器、当前 ShaderRegex 配置、PCRE2 版本，以及实际加载的 DXC 编译器和签名器版本。命中时，DLL 会再次校验补丁签名和管线接口，省去正则替换和重新汇编。命令与 `filter_index` 随实际采用的着色器一起切换。

DXIL 补丁必须保留资源绑定和视图布局。即使仍绑定到 `u0`，将结构化缓冲区的步长从 4 改为 8 字节也会回退到原着色器。读取磁盘缓存时，DLL 会反汇编原程序和补丁来核对步长。

更换游戏着色器、规则或 DXC 工具链后，匹配和替换会重新计算。文件损坏会触发重建。当前改写失败时，游戏继续用原着色器，修正规则后按 F10 即可重试。工具链版本无法核实时，DXIL 替换仅在本次配置加载期间复用。

`cache_shaders = 0` 允许读取已有结果，只在内存中保留新结果。省略 `cache_directory` 则只用内存。每个着色器在目录中对应一个 `<哈希>-<阶段>_dx12_regex.dat` 文件，可以和 DX11 缓存共用目录。

在 `[Rendering]` 中设置 `export_fixed = 1`，可将 ShaderRegex 提交给汇编器的候选文本写到 `cache_directory/<哈希>-<阶段>_regex.txt`（首行按执行顺序列出修改文本的组，SM4/5 导出 DXBC 汇编，SM6 导出 LLVM IR），并将 `ShaderFixes` 编译或汇编成功的二进制导出到 `cache_directory/<哈希>-<阶段>_fixed.bin`。汇编或签名失败时也可以检查 `_regex.txt`，实际生效结果以游戏渲染和日志为准。默认关闭。

`[Rendering]` 还支持与 DX11 一致的自动导出与反编译选项：
- `export_binary = 1`：首次见到游戏着色器时自动写入 `cache_directory/<哈希>-<阶段>.bin`。
- `export_shaders = 1`：首次见到游戏着色器时自动写入反汇编 `cache_directory/<哈希>-<阶段>.txt`（DXBC 与 SM6 DXIL 均支持）。
- `export_hlsl = 1|2|3`：自动使用内置 `HLSLDecompiler` 将 DXBC SM4/SM5 着色器反编译为 `<哈希>-<阶段>_replace.txt`（写入 `cache_directory`，F9 导出时同时写入 `override_directory`；`1` 仅 HLSL，`2` 附带 `Original ASM` 注释，`3` 另用 FXC 重编译并附带 `Recompiled ASM` 及错误信息；存在 `<哈希>-<阶段>_bad.txt` 时跳过；SM6 DXIL 自动跳过不报错）。
- `dump_usage = 1`：按 DX11 XML 格式生成 `ShaderUsage.txt`（包含各阶段着色器、同 PSO 的 `<PeerShaders>` 与零外部依赖的静态反射资源寄存器列表）。
- `shader_hash = 3dmigoto | embedded | bytecode`：切换 64 位着色器哈希算法（默认 `3dmigoto` 64 位 FNV-1a；`embedded` 读取 DXBC/DXIL 容器头部内嵌哈希；`bytecode` 仅对核心字节码与签名区块做 CRC32C，不受调试/私有块变化影响）。
- `texture_hash = 1 | 0`：控制二维纹理内容哈希（DX12 省略时默认 `1` 完整行精确哈希；显式设 `0` 可切回 DX11 v1.2 `width*height*array` 字节预算）。

内存或磁盘缓存命中时沿用已有导出。若在开启选项前已经缓存了匹配结果，可移走该着色器的 `_dx12_regex.dat` 后按 F10，再触发一次对应绘制或调度。`cache_shaders = 0` 时也可导出。开启导出后，重新匹配发现本次没有修改会清理旧生成件。DLL 使用文件末尾的 SHA-256 校验识别完整生成件，保留同名手写文件和手工编辑过的正文。需要继续自动更新时，可将手工版本另存并移走原件。

更新生成件期间，如果其他程序抢先占用了目标文件名，DLL 会保留该程序的文件，并在原目录用 `.previous.<进程号>.<序号>` 后缀保留上一份完整导出。

### 临时寄存器与声明

需要中间结果时，在主节用 `temps` 写入以空格分隔的名称。DX12 从当前 `dcl_temps` 之后按名称顺序分配，每个不同的名称占一个寄存器。下面的规则通过暂存寄存器写入蓝色，并保留游戏着色器原有的寄存器编号。

```ini
[ShaderRegexScratch]
shader_model = ps_5_0
temps = scratch

[ShaderRegexScratch.Pattern]
^[ \t]*mov\s+(?<dst>o0\.xyzw),\s*v\d+\.xyzw

[ShaderRegexScratch.Pattern.Replace]
mov ${scratch}.xyzw, l(0, 0, 1.000000, 1.000000)\nmov ${dst}, ${scratch}.xyzw
```

替换成功后，运行时更新 `dcl_temps`，缺少时会补上。申请后总数超过 4096 时，这个组跳过替换和命令，前面组的结果保留。临时寄存器名与 Pattern 命名捕获重名会禁用整组。

要添加其他汇编声明，可在对应组下添加 `.InsertDeclarations`。每行写一条，例如在尚未使用 `x0` 的着色器中添加 `dcl_indexableTemp x0[1], 4`。Pattern 命中后，声明按书写顺序插到现有声明之后，已有的相同行会跳过。组可以只有 Pattern 和声明。省略 Pattern 时只执行模型和哈希筛选的命令。

每组接受一个名为 `.Pattern` 的模式。本节的 `dcl_temps` 寄存器分配与 `dcl_*` 声明插入适用于 DXBC SM4／SM5；SM6 DXIL 的 SSA `temps` 与 `.InsertDeclarations`（命名类型、只读常量、模块内全局变量、`groupshared` 与 `declare` 原型）见上方[按着色器模型与指令匹配](#按着色器模型与指令匹配)。

## 导出与文件

默认使用主配置旁的 `ShaderFixes`。要让着色器替换、编译缓存、F9 导出和 MCP 读取使用同一处自定义目录，在配置中写入：

```ini
[Rendering]
override_directory = 我的补丁/Shaders
```

相对路径从代理 DLL 所在目录起算，也可以填写绝对路径。加载 Mod 配置时会创建指定目录。修改后按 F10，接下来的绑定和导出会使用新目录。已经按下 F9 的抓取会写完请求时选中的目录。显式写入空值 `override_directory =` 会停用文件替换和 F9 导出。删除这一行再按 F10 可恢复默认目录。

F9 输出着色器、反汇编、使用摘要和分析报告。即使游戏随后释放了管线，仍可按捕获时的管线序号查到原来的着色器摘要。

## 二进制替换

将编译后的字节码直接放进选定的着色器目录。下例使用默认目录。文件名使用游戏原始着色器的 16 位十六进制哈希和阶段。图形阶段支持 `vs`、`hs`、`ds`、`gs`、`ps`，计算阶段使用 `cs`。例如，同一个像素着色器有以下两种命名，DLL 按从上到下的顺序尝试。

```text
ShaderFixes/0123456789abcdef-ps_replace.bin
ShaderFixes/0123456789abcdef-ps.bin
```

单独分发二进制即可生效。如果旁边也有同名文本（例如 `0123456789abcdef-ps_replace.txt`），请保留编译时的文件时间。DLL 会精确比较最后修改时间，文本比缓存早或晚都会让该缓存失效。两个二进制都不可用时，DLL 先尝试同阶段的 HLSL 源文件，再尝试汇编文本。

第一个可用文件决定该阶段的字节码。如果它与游戏原始字节码相同，该阶段沿用原样。如果首选文件被独占而普通文件可读，DLL 会采用普通文件，解除独占后可按 F10 重新选择。一个阶段的文件暂时无法读取且没有可用备选时，当前绑定沿用游戏管线，下一次绑定会重试整组。多个阶段可同时替换，字节码须与相邻阶段的输入、输出及游戏根签名兼容。

对运行时已记录完整描述的管线，添加、修改或删除文件后按 F10。游戏下一次绑定该 PSO 时会采用新配置，即使游戏复用原来的 PSO 对象也能更新。此前已录制的绘制和计算派发继续使用录制时的着色器，即使游戏已释放原来的 PSO。覆盖规则始终匹配原始哈希。

游戏输入布局的 `elementformat`、`elementoffset` 可以与二进制替换同时使用。`scope = caller` 的自定义 PS 对其显式绘制生效，结束后恢复该次游戏绑定的着色器。游戏使用设备创建管线流或从管线库加载时，这些规则同样生效。驱动成功创建的管线若包含当前 DLL 无法解析的新子对象，会沿用游戏原始着色器。[游戏输入布局](./command-lists#修改游戏顶点输入布局)

### HLSL 文本替换

在选定的目录中创建 HLSL 文件 `<原始哈希>-<阶段>_replace.txt`，入口函数命名为 `main`。例如下面的 `0123456789abcdef-ps_replace.txt` 会让该像素着色器输出绿色。

```hlsl
float4 main() : SV_Target
{
    return float4(0, 1, 0, 1);
}
```

默认按游戏着色器的原始模型编译。SM4／SM5 使用 FXC，SM6 使用 DXC，需要可用的 `dxcompiler.dll` 和 `dxil.dll`。同一阶段要指定模型时，可在相应原始哈希的 `[ShaderOverride…]` 中设置 `model = ps_5_0` 等目标。编译新模型之前，请移除仍然有效的二进制缓存。

```ini
[Rendering]
cache_shaders = true
recursive_include = 1
```

`cache_shaders` 默认关闭。开启后，编译成功会生成同名 `_replace.bin`，并保存主源文件的修改时间。缓存写入失败时，本次绘制仍使用已编译的字节码。若只改了被包含的头文件，请一并更新主源文件的修改时间，或删除缓存后按 F10。

FXC 默认从主源文件的目录查找嵌套的 `#include`，找不到时再尝试当前工作目录。`recursive_include = 1` 改为相对于当前包含文件查找。SM6 使用 DXC 自身的包含规则，主源文件目录加入搜索路径。

修改后按 F10，游戏下次绑定管线时生效。如果源码编译失败，已成功替换过的管线沿用该阶段上一次可用的字节码。首次加载失败时使用游戏原始阶段，其他阶段的有效替换仍可生效。移除该阶段的源码与二进制并按 F10 可恢复游戏着色器。

即使编译成功，游戏的根签名也必须提供补丁使用的资源槽，相邻图形阶段的输入和输出也必须匹配。驱动因此拒绝新管线时，DX12 会保留能一起工作的替换，包括需要配对修改的阶段。对被拒绝的阶段，日志和屏幕警告中的 `(previous)` 表示沿用该管线上次可用的显式文件，`(ShaderRegex)` 表示改用当前规则生成的字节码，`(game)` 表示使用游戏原始着色器。若首次安装的文件被驱动拒绝，匹配的正则补丁仍可生效。修正文件后按 F10 重试。切换 `override_directory` 会清除旧目录的替换历史。

### DXBC 与 SM6 DXIL 汇编文本替换

F9 会导出 `<原始哈希>-<阶段>.asm.txt`。可复制该文件并命名为 `<原始哈希>-<阶段>.txt`，编辑指令后按 F10。例如，`0123456789abcdef-ps.txt` 对应游戏的像素着色器。若同时保留 F9 导出的同名 `.bin`，请删除它，或确保改过的文本有新的修改时间，以便 DLL 重新汇编。

- **SM4／SM5 DXBC**：默认只替换游戏容器中的指令，保留输入、输出签名和其他区块。需要连同签名一起修改时，在 `[Rendering]` 设置 `assemble_signature_comments = true`，并在汇编文本中保留完整的反汇编签名注释。开启 `cache_shaders` 后，成功汇编的结果写入同名 `.bin`。更改签名选项后，删除之前生成的缓存再按 F10。首次加载遇到个别无法解析的指令行时，DLL 会显示警告并尝试使用其余指令，跳过这次缓存写入；热重载遇到错误时沿用上一次的结果。
- **SM6 DXIL**：直接编辑 F9 导出的 LLVM IR 文本并保存为 `<原始哈希>-<阶段>.txt`（自动剥离 UTF-8 BOM）。DLL 使用 `dxcompiler.dll` 重新汇编，保留原容器内嵌根签名与私有数据，核对着色器模型、资源绑定与结构化缓冲步长，并用零售 `dxil.dll` 重新签名。开启 `cache_shaders` 后写入同名 `.bin`，复用缓存时会重新校验零售签名与容器接口（缓存遭篡改时自动回退重新汇编）；F10 热重载遇到非法 IR 或校验失败时保留上一次可用的替换着色器。

独立自定义绘制的配置见[自定义着色器](./custom-shaders)。
