# 命令列表

```ini
[Constants]
global $enabled = 1

[CommandListApply]
if $enabled
    x0 = 1
else
    x0 = 0
endif

[Present]
run = CommandListApply
```

`run` 调用已声明的列表。主交换链每次实际呈现遵循与 DX11 一致的每帧执行顺序：`[Present]` pre → `[Key*]` 按键处理 → `[Preset*]` 预设生效 → 原生 Present/Present1 → `[Present]` post；游戏在这一帧没有发出 draw 时也会执行。测试呈现（`DXGI_PRESENT_TEST`）和次交换链不会触发这些阶段。

这套时序适用于标量命令、命名资源引用及独立绘制到后缓冲区的 VS/PS 元素。独立元素可以绑定自己的 `ib`、`vb0` 等资源。`drawindexed = auto` 根据当前索引缓冲计算索引数，使用 `SV_VertexID` 生成顶点时还可用 `draw = auto` 根据 VB0 计算顶点数。依赖游戏输入布局、继承调用者图形状态或运行计算命令的调用链仍由本帧首个适用 draw 触发，在无绘制帧会跳过执行。

## 命令范围

| 语法 | 用途 |
| --- | --- |
| `global`/`global persist`/`global locked $变量 = 表达式` | 在 `[Constants]` 声明全局、持久或只读变量 |
| `$变量 = 表达式`、`pre`/`post $变量 = 表达式` | 按阶段更新标量数值 |
| `local $变量 = 表达式` | 局部值 |
| `if/else if/elif/else/endif` | 分支 |
| `run = CommandList名称`、`pre`/`post run = CommandList名称` | 按阶段调用命名列表 |
| `CommandListA = ref CommandListB`、`CommandListA = null` | 运行时回调代理：将 `CommandListA` 重定向到 `CommandListB` 当前根目标，或用 `null` 恢复原体（禁止跨命名空间覆盖非空列表、拒绝成环、重载清空） |
| `run_draw_batch = CommandList名称` | 调用并成对准备连续两个显式索引绘制的 SRV 表 |
| `run_direct_draw_batch = CommandList名称` | 优先用原堆的预留槽完成连续两个显式索引绘制的换绑 |
| `run = CustomShader名称` | 调用自定义着色器。普通计算覆盖可运行带独立 CS 的段，调用后通过 `compute_dispatch_succeeded` 读取结果。[计算示例](./shaders.md#计算派发的前后命令) |
| `reset_per_frame_limits = CustomShader名称` 或 `reset_per_frame_limits = Resource名称` | 清零该着色器的本帧调用次数或该资源的本帧赋值次数。包含文件优先匹配同一命名空间的目标，其次匹配全局目标。 |
| `preset = 名称`、`exclude_preset = 名称` | 向命名 `[Preset*]` 发出本帧触发或排除信号 |
| `CheckTextureOverride = ps-t0` / `ps-t[$i]` / `ps-t[0:2]` / `PoolX[0:2]` / `Resource*` / `o0` / `oD` / `so0` / `bb` / `r_bb` / `f_bb` / `cursor_mask` / `cursor_color` / `iniparams` / `this` | 检查固定槽、动态槽、槽范围、资源池区间、命名资源、只读内置源或输出目标的覆盖规则；在四个 `[Clear*]` 事件段与 `ExecuteIndirect` 中可用 `this` 匹配当前视图或参数缓冲 |
| `special = draw_3dmigoto_overlay` | 在 `[Present]` 或命令列表中手动指定 3DMigoto 叠字/HUD 的绘制顺序，并抑制帧尾重复绘制 |
| `special = upscaling_switch_bb` | 启用 `[Device] upscaling = 1` 时在真实后备缓冲（`r_bb`）与虚拟后备缓冲（`f_bb`）之间切换默认 `bb` 指向 |
| `gpu_draw_gate = Resource名称` | 读取同次计算写入的录制缓冲，由 GPU 决定提交替换绘制或保留原绘制 |
| `handling = skip` | 跳过原始 draw/dispatch |
| `cs-tN = Resource名称`、`cs-uN = Resource名称`、`cs-cbN = Resource名称` | 指定后续游戏计算派发或独立 CustomShader 的输入、输出或常量缓冲区。`cs-uN = copy/copy_desc Resource名称` 可按帧复制基缓冲供变形/ShapeKey 计算着色器原地写入，随后通过 `Resource名称 = copy/copy_desc cs-uN` 回存结果；`cs-cbN = null` 使对应常量读零。[资源改绑示例](./shaders.md#替换游戏-cs-的输入和输出) |
| `dispatch = x, y, z` | 在普通计算覆盖里按三个表达式的组数派发 |
| `draw = from_caller` | 在计算覆盖里按游戏调用的原始组数重放当前 CS |
| `dispatchindirect = ResourceArgs, 字节偏移` | 独立 CustomShader、图形绘制覆盖与 `[Key*]` 上下文中从命名缓冲的连续三个整数读取 X、Y、Z 组数派发 |
| `drawinstancedindirect = ResourceArgs, 字节偏移` | 独立 Present 图形 CustomShader 读取只读参数。游戏绘制替换可读取同次调用内独立 CS 写出的 16 字节参数。见[GPU 写入的绘制参数](./custom-shaders.md#gpu-写入的绘制参数) |
| `drawindexedinstancedindirect = ResourceArgs, 字节偏移` | 独立 Present 图形 CustomShader 读取只读参数。游戏绘制替换可读取同次独立 CS 写出的 20 字节参数，按绘制时的索引视图检查范围。 |
| `drawindexedinstancedindirect = ResourceArgs, 字节偏移, 最大绘制数` | 批量提交游戏绘制替换。独立 CS 写出按顺序排列的 20 字节索引绘制参数，在最大条数对应的参数区之后写入一个 `uint` 实际条数。见[GPU 写入的绘制参数](./custom-shaders.md#gpu-写入的绘制参数)。 |
| `handling = abort`、`pre`/`post handling = abort` | 结束按键回调、`[Constants]`、独立与游戏绑定 `[Present]`、Clear 事件、`TextureOverride`/`CheckTextureOverride`、普通计算覆盖或图形覆盖当前阶段的调用链并向上传播 |
| `drawinstanced = 顶点数, 实例数, 首顶点, 首实例` | 以给定实例范围绘制 |
| `drawindexedinstanced = 索引数, 实例数, 首索引, 基顶点, 首实例` | 使用当前索引绑定绘制，基顶点可为负数 |
| `draw = auto`、`drawindexed = auto`、`drawauto` | `draw`/`drawindexed = auto` 按 VB0 或索引视图容量绘制一个实例；`drawauto` 读取当前 Stream-Out 缓冲的 GPU 填充字节数通过原生 GPU 间接绘制提交 |
| `drawindexedinstanced = auto` | 按索引视图容量绘制，保留调用者实例范围 |
| `ib/vbN/vb[$i] = Resource名称\|管线槽\|null`（支持 `unless_null`） | 模型缓冲绑定（含直接管线槽 `vb0 = vb1/so0/ps-cb0/this`、`ib = vb0/so0/this`）、显式解绑或可选绑定（支持动态槽表达式） |
| `o0..o7`/`o[$i]`/`oD`/`so0..so3`/`so[$i] = Resource名称\|null` | 渲染目标（RTV）、深度模板目标（DSV）与流输出目标（SO）重绑与绘制后自动恢复（支持 `post soN` 持久化与 `copy oN/oD/soN`） |
| `vbN->elementformat(语义, 索引) = 格式`、`vbN->elementoffset(语义, 索引) = 字节偏移` | 在游戏 `ShaderOverride` 作用域内修改顶点输入布局 |
| `this = Resource名称`、`<vs\|hs\|ds\|gs\|ps\|cs>-tN/t[$i]/t[a:b] = ...` | 命中贴图、全部 6 个着色阶段 SRV、动态槽与闭区间槽范围绑定（支持广播、Pool↔槽区间、重叠槽到槽快照、`bb`/`iniparams`/`cursor_*` 源及 `unless_null`） |
| `<vs\|hs\|ds\|gs\|ps\|cs>-cbN/cb[$i]/cb[a:b]`、`ps-uN`/`o-uN`/`cs-uN`（含动态槽/范围） | 全 6 阶段 CBV、图形贴图到计算 SRV（`cs-t0 = ps-t0`）与游戏图形/计算 PS/输出（`ps-uN`/`o-uN`）/CS UAV 绑定 |
| `ResourceA = ref/copy/resolve_msaa/sample ...`、`->Region(偏移, 长度)` | 资源别名、纹理或缓冲快照（含 `copy ib\|ps-tN\|ps-uN\|o-uN`）、MSAA 解析、IA 采样与缓冲区段复制（详见[资源与引用](./resources)） |
| `Pool名称[索引] = ref ...`、`Pool名称[*] = null/ref/copy ...`、`PoolA[a:b] = ref PoolB[c:d]` | 通用/文件资源池单槽读写、整池清空/广播与区间引用（详见[资源与引用](./resources#按索引保存纹理引用)） |
| `store = $变量\|$\命名空间\变量\|$Pool[$i], Resource/管线槽/this, 下标` | 从驻留上传缓冲、已提交默认堆 UAV/SO 缓冲、`this` 或绑定的 `*-cbN`/`*-tN`/`*-uN`/`vbN`/`ib`/`soN` 同步读回 float32 到全局/命名空间全局/局部标量或池变量 `$Pool[$i]` |
| `clear = 目标/this [int\|depth\|stencil] [值...]` | 清除命名 RTV/DSV/UAV 纹理（1D/2D/2DArray/3D）、RW/Raw 缓冲、可写 `->Region` 引用、`this`，以及 `o0`–`o7`/`o[$i]`/`oD`/`bb`/`vbN`/`ib`/`soN`/`*-cbN`/`ps-uN`/`o-uN`/`cs-uN` 管线槽 |
| `analyse_options = ...`、`dump = [格式...] Resource名称` | F8 帧分析期间按调用选择导出项或导出命名资源 |
| `xN/yN/zN/wN = 表达式` | IniParams 分量 |

### Clear 事件与内置命令列表

- 支持 `[ClearRenderTargetView]`、`[ClearDepthStencilView]`、`[ClearUnorderedAccessViewUint]` 和 `[ClearUnorderedAccessViewFloat]` 四个事件段，支持 `pre`/`post`、局部变量、`handling = skip`（跳过原生清除）、`handling = abort`、`CheckTextureOverride = this`、命令列表调用、裸 `dispatch`/`dispatchindirect` 与计算/资源操作。
- `CheckTextureOverride = this` 检查正在清除的视图。每个阶段先执行哈希匹配段，再执行资源描述匹配段。组内按 `match_priority` 从小到大执行，同优先级按段名排序。Clear 没有绘制上下文，带绘制数量或起点条件的段会跳过，即使条件写成 `match_index_count = 0`。
- `match_uav_bytes` 检查缓冲区 UAV 的视图大小，搭配 `hash` 时也生效。例如，512 字节的缓冲区只向 UAV 暴露 64 个 R32 元素时，匹配值为 256。无法获得有效视图大小、清除纹理或清除 RTV、DSV 时，该条件不会命中。
- 默认在清除前运行匹配段的 `pre`，清除后运行它们的 `post`。显式写 `pre CheckTextureOverride = this` 时，清除前就会依次运行所有匹配段的 `pre`，再运行所有匹配段的 `post`。显式写 `post CheckTextureOverride = this` 时，两轮都在清除后执行，此时 `skip` 无法撤销已完成的清除。`abort` 会停止后续匹配和调用方当前阶段的剩余命令。
- 加载配置时自动注入三个 DX11 内置段（未在用户 INI 中重定义时生效）：`[BuiltInCustomShaderDisableScissorClipping]`（临时禁用裁剪并恢复）、`[BuiltInCustomShaderEnableScissorClipping]` 与 `[BuiltInCommandListUnbindAllRenderTargets]`（临时解绑 `o0`–`o7`/`oD` 并在绘制后恢复）。

命令能被解析与能在所有钩子执行是两回事。绘制、纹理捕获、计算和自定义元素各自需要相应资源上下文。

在替换绘制的命令列表里，`ps_srv_format(4)`、`ps_srv_width(4)`、`ps_srv_height(4)` 和 `ps_srv_mips(4)` 读取当前应用绘制原来的像素着色器 `t4`。格式是 SRV 视图的 DXGI 格式，宽、高和 mip 数是底层二维纹理的属性。缺少可辨识的二维纹理绑定时返回 0。属性查询使用记录中的描述符，无需 GPU 读回。

用 `ps-t4 = ref ResourceNormalMap unless_null` 或 `vs-t4 = ref ResourceNormalMap unless_null` 做可选绑定。资源为空或无法解析时保留同一次绘制原有的绑定，包括前面命令已经选中的替换纹理。资源赋值与槽绑定同时支持 `copy_desc`/`copy_description`、`raw`、`set_viewport`（绘制后自动恢复原视口）、`no_view_cache`、`reuse_unchanged`（深度 `oD` 快照复用）、`mono` 以及零拷贝 `ref ...->Region(offset, length)`（支持图形表/根 CBV 256 字节对齐窗口、VB/IB 区域及就地可写 UAV 区域，详见[资源与引用](./resources#通用复制选项与零拷贝-ref-region)）。

在 `[CustomShader名称]` 中使用 `max_executions_per_frame = 1`，可以让多条命令在一帧内合计只调用该着色器一次。正整数指定次数，默认值 `0` 表示不限次数。每次进入着色器时计数，它自己的 pre 和 post 共用这一次。即使着色器因缺少资源而未发出 GPU 命令，这次调用也已消耗额度。图形绘制、计算派发和独立 Present 共享同一着色器的额度。主交换链完成 Present 后开始下一帧，重新加载配置也会刷新计数。

独立 Present 和普通 Dispatch 可以写 `post reset_per_frame_limits = CustomShader名称`。在绘制覆盖的 post 阶段，用 `post run = CommandList重置` 调用含有 `reset_per_frame_limits` 的命令列表。

计算 `CustomShader` 可设置 `compute_ini_params = local`。此时该次调用的 `xN/yN/zN/wN` 从零开始，按执行顺序写入和读取，供该计算着色器的 `IniParams` 使用。局部值在调用结束后释放，其他命令列表继续使用自己的参数。默认模式沿用全局 `IniParams`。

独立计算着色器和 Present 自定义图形元素默认从 `t120` 读取一维 `float4` 参数纹理。`[Rendering]` 中的 `ini_params = 13` 把它移到 `t13`，对应 HLSL 声明为 `Texture1D<float4> IniParams : register(t13);`。若该槽位于一组纹理寄存器中，只替换该元素。可用槽位为 0–127，负数关闭自动绑定，128 及以上同样关闭并产生配置告警。F10 后生效。

## 修改游戏顶点输入布局

在游戏的 `ShaderOverride` 或其调用的命令列表里，用固定的 `vb0` 至 `vb31` 选择输入槽。括号中的名称和索引对应游戏顶点着色器的输入语义，例如 `TEXCOORD1` 写作 `texcoord, 1`。

```ini
[ShaderOverrideMesh]
hash = 0123456789abcdef
run = CommandListMeshLayout

[CommandListMeshLayout]
vb0->elementformat(position, 0) = R32G32_FLOAT
vb1->elementoffset(texcoord, 1) = 40
```

把示例哈希换成目标游戏着色器的哈希。第一行改变 `POSITION0` 的格式。如果元素缩短，同槽中位于其原始末尾之后的显式偏移也相应前移，自动排列的偏移交给 D3D12 计算。第二行把 `TEXCOORD1` 的起点设为 40 字节。语义索引可以使用变量或表达式，偏移需填写非负整数字节数。

没有写 `draw` 时，覆盖作用于这次游戏绘制。命令列表显式绘制时，前面的布局指令在该条绘制前生效，后续指令可以继续修改。语义或槽号不匹配时保留当前布局，设备不支持所选顶点格式时沿用最近一次有效布局。游戏已绑定二进制替换着色器时，布局覆盖保留这些着色器。退出绘制后恢复游戏当时实际使用的管线。这也适用于通过管线流创建或从管线库加载、且运行时能完整识别的顶点输入布局。[二进制替换](./shaders#二进制替换)

## 两个绘制批量换绑

`run_draw_batch` 用在匹配后的绘制命令列表里。先完成蒙皮并绑定输出 VB，再调用包含两个 `drawindexed` 的列表。每个子绘制前可以设置自己的贴图。加载器在录制第一个子绘制前准备好两个表，在同一个堆里共享相同的表。原生表版本和修改的槽位保持一致时可以复用已准备的表。

    run_draw_batch = CommandListBodyPair

    [CommandListBodyPair]
    ps-t0 = ResourceBodyDiffuse
    drawindexed = 28836, 0, 0
    ps-t0 = ResourceTrimDiffuse
    drawindexed = 576, 41178, 0

当前批量路径覆盖同一个原生 Draw 下的两个显式索引绘制，沿用同一个原生图形根签名。无法批量准备时，继续按命令列表的原顺序执行。

`run_direct_draw_batch` 使用相同的子列表格式。启动前在主 `d3dx.ini` 的 `[System]` 中设 `reserve_direct_draw_slots = 1`。兼容的固定 SRV 在原描述符堆的预留槽里写入一次，绘制时用同一份着色器和拆分后的根签名绑定。预留预算从 64 槽起步，使用量超过一半时为后续新堆翻倍，上限 4096 槽。动态索引数组、原生签名不兼容或当前堆的预留槽耗尽时回退到批量表路径。已有预留堆上的批量指令可通过 F10 切换。

三个及以上的显式索引子绘制也可用 `run_direct_draw_batch` 一起录制，批次按实际子绘制数量分配。子绘制共享当前 IB 和 VB，每条 Draw 前可以指定自己的固定贴图槽。可先用 `dx12_draw_plan` 从 F8 生成渲染阶段的着色器条件，再把这一组 Draw 写进配置。

预留贴图槽可跨 F10 复用。同一视图共享已写好的槽位。更换视图时，运行时使用空闲槽位，并在持有旧槽位的命令分配器重置后回收其槽位。分配器未被跟踪的录制会保守地保留旧槽位。

子列表也可以包含一次 `drawindexed = from_caller` 和固定的 VS／PS Texture2D 槽赋值。该形式可用于关闭逻辑记录和物理镜像后的直接绑定测试。它沿用调用方的几何和实例参数，准备成功就以新贴图录制一次。`[DX12Gates]` 的 `mod_draw_srv_direct` 和 `mod_draw_srv_legacy` 分别控制两条路线。开启 `mod_draw_srv_direct_strict` 时，直接绑定准备失败会拒绝该 Draw，并记录 `DirectDrawCallerRejected` 或 `DirectDrawPairRejected`。这三个开关支持 F10 热重载。依赖原描述符内容的查找和原生骨骼采集需要各自的记录路径。

当前绘制的原生 VB 若为 40 字节的 `POSITION(float3) / NORMAL(float3) / TANGENT(float4)`，可用 `ResourcePose = sample vb0` 取得一份 GPU 顶点采样，供同一命令列表内的自定义计算读取。采样走 IA 和无光栅化的流输出，要求当前允许独立 GPU 命令且游戏未绑定流输出。需要继续绘制模型时，等采样与自定义计算成功后再执行 `handling = skip`。

`ResourceIndices = sample ib` 取得当前索引绘制的原生索引区间，供同次调用的自定义计算读取。已知资源状态且对齐允许时，资源直接引用原生区间，保留原来的 16 位或 32 位编码。流输出采样时每个索引展开为一个 32 位值。采用 `ByteAddressBuffer` 读取，并用实际字节数区分布局。索引值未叠加 `first_vertex`。

`gpu_draw_gate = ResourceDecision` 使用同次调用中由自定义计算直接写出的录制作用域缓冲。缓冲至少 16 字节，前 8 字节为 GPU 判定。非零时执行显式索引替换，零时保留原绘制。替换需要设置有效的 `ib`。如果还指定了贴图换绑，则用 `run_direct_draw_batch` 准备整批。无法取得门控输入或准备替换几何时执行原绘制。通过 `match_indexed_draw` 触发时，若仅贴图换绑失败，仍可沿用原贴图并由 GPU 判定几何。GPU 的判定值无需回读。

门控替换也可提交 GPU 写入的索引间接参数，整批使用同一管线和材质绑定。需要逐条换绑贴图时，请在 `run_direct_draw_batch` 中使用显式索引绘制。参数布局和索引范围见[GPU 写入的绘制参数](./custom-shaders.md#gpu-写入的绘制参数)。

需要让一份 IB 配置兼容多种像素着色器时，可用 `draw_rt_count()` 读取当前 PSO 的颜色目标数量，用 `ps_declares_texture(3)` 判断 PS 是否在空间 0 声明了 `t3` 纹理。两项来自管线布局与着色器反射，关闭描述符逻辑记录和物理镜像时仍可使用。管线资料缺失时，颜色目标数返回 `-1`，纹理声明返回 `0`。

## pre / post

支持命令列表链接的 `run`、`pre/pre run/prerun`、`post/post run/postrun` 写法。数值与 IniParams 还支持 `post` 赋值。

普通命名列表里的 `pre $变量 = 表达式` 在默认赋值阶段执行。下面的列表把局部变量加一，再把结果 3 写入已声明的全局变量。包含文件可以通过 `$\Mod Name.ini\saved` 指定命名空间。

```ini
[Constants]
global $saved = 0

[CommandListRemember]
local $next = 2
pre $next = $next + 1
pre $saved = $next
```

用于游戏绘制的普通命名列表在加载时检查 `$变量 = 表达式`、`pre $变量 = 表达式` 和 `post $变量 = 表达式`。先在 `[Constants]` 中声明全局变量，或在本段当前作用域内用 `local` 声明局部变量。写入只读全局变量、引用未声明的变量、名称不合法或表达式不完整时，会跳过这一行，原值保持不变。写入 `x87` 等 IniParams 分量无需声明变量。

### 在绘制前后共用局部变量

把下面的哈希换成目标图形着色器的哈希。覆盖段直接写了 `post $draws`，普通 `run` 会在游戏绘制前后分别执行子列表的对应阶段。

```ini
[Constants]
global $draws = 0
global $before = 0
global $shared = 20
global $copy = 0

[ShaderOverrideCross]
hash = 0123456789abcdef
post $draws = $draws + 1
run = CommandListCross

[CommandListCross]
local $start = $draws
post $before = $start
if 1
    local $shared = 5
    post $shared = $shared + 1
    post $copy = $shared
endif
```

第一次绘制后，`$draws` 为 1，`$before` 仍为 0。第二次分别为 2 和 1。分支里的两条 `post` 共用本次绘制的局部值，每次都把 6 写入 `$copy`。出了这个分支，`$shared` 仍是全局值 20。

`post` 在执行时才计算右侧表达式。若在 `endif` 前再加一行 `pre $shared = 8`，两条 `post` 会从 8 开始计算，`$copy` 得到 9。前后阶段各自判断条件。若只有后半段进入某个分支，该分支的局部值从 0 开始，不会重跑前半段的初始化表达式。

在分支里的两条 `post` 之间加入 `post handling = abort` 会跳过写入 `$copy` 的命令和调用方本阶段剩余的命令。已经更新的 `$draws` 和 `$before` 会保留。

如果只需要在绘制后处理变量，可以把原例覆盖段中的计数和调用两行合并为 `post run = CommandListCross`。这样整段在绘制后执行一次，只有实际进入的分支会留下待执行的 `post` 赋值。即使已经走过 `endif`，这些赋值仍能在返回前按顺序读写对应分支的局部值，`$copy` 仍得到 6。若这两行只换成 `run = CommandListCross`，这份简化配置只执行前半段，`$copy` 保持初值 0。

### 在按键命令列表中提前结束

```ini
[Constants]
global $enabled = 0
global $count = 0

[KeyCount]
key = F6
run = CommandListCount

[CommandListCount]
if $enabled == 0
    handling = abort
endif
$count = $count + 1
```

这里 `$enabled` 为 0 时，按下 F6 会在加一之前结束。如果子列表触发 `abort`，调用它的父列表也会跳过剩余命令。在同一个键上注册的其他回调仍会执行。

默认的 `handling = abort` 同时存在于 pre 和 post 两个阶段。可用 `pre handling = abort` 或 `post handling = abort` 指定阶段。普通 `run` 继承调用者阶段，显式的 `pre run`、`post run` 在一次调用中依次进入子列表的 pre 和 post。若子列表在其中的 pre 中终止，该次调用会同时跳过子列表的 post。独立发起的 post 回调会重新求值。

### 在游戏绘制前结束命令列表

图形 `[ShaderOverride]` 和它调用的普通 `[CommandList...]` 可以使用静态绘制列表。在这些列表中使用常量参数的 `draw`、`drawindexed`、`drawinstanced`、`drawindexedinstanced`，并用 `run`、`handling = skip` 或 `handling = abort` 控制顺序。

```ini
[ShaderOverrideOutline]
hash = 0123456789abcdef
run = CommandListOutline
handling = skip
post draw = 3, 0

[CommandListOutline]
draw = 6, 0
pre handling = abort
```

匹配时先绘制 6 个顶点。子列表的 pre 中止会跳过父列表中尚未执行的 `skip`，随后运行原始游戏绘制，再由独立 post 绘制 3 个顶点。若将 `skip` 移到 `run` 之前，原始游戏绘制会被跳过。带变量条件、资源改绑或自定义着色器的图形列表仍由各自的执行路径处理。

匹配图形着色器的 `[ShaderRegex...]` 也支持上述静态命令。按哈希运行的列表和后续命中的正则组共享该着色器的 pre、post 两条命令链。例如，某组在子列表中执行 `pre handling = abort`，该着色器后面各静态组的 pre 都会跳过，它们的 post 仍可运行。另一着色器阶段和下一次绘制会分别计算各自可执行的命令。

### 在 Constants 初始化中提前结束

配置首次加载和重载时，`[Constants]` 先登记全局变量，再运行 pre 和 post。每个阶段会按当时的变量值重新判断条件。下面的配置会跳过 `$value = 2`，随后在 post 阶段把 `$value` 设为 3。

```ini
[Constants]
global $value = 1
pre handling = abort
$value = 2
post $value = 3
```

`[Constants]` 通过 `run` 调用的标量命令列表也能终止调用它的阶段。用户设置文件中的持久变量赋值按执行顺序恢复，若在抵达该赋值前终止，变量保留当时的值。

图形、计算、`TextureOverride`、混合 `[Present]` 和 Clear 事件均支持单层 `pre ` / `post ` 前缀的资源绑定、复制、赋值、绘制/派发与 `handling = abort`（重复前缀如 `pre pre`/`pre post` 会被忽略）。在 `ShaderOverride` 中，原始绘制/派发结束后会自动恢复游戏绑定，再执行 `post` 阶段的复制、改绑和 `post draw`/`post dispatch`；若 `post` 阶段仅改绑 `post vbN`/`post ib` 而没有 `post draw`，改绑会持续作用于后续游戏绘制（与 DX11 一致）。裸 `run = CustomShader*` 仅在 `pre` 阶段运行一次，显式 `post run = CustomShader*` 在 `post` 阶段运行。

## 从缓冲区读取标量

绘制、派发和自定义计算命令列表可以用 `store` 从命名缓冲区或绑定的游戏管线缓冲区读取一个 32 位浮点数。目标可以是已声明的全局/局部标量，也可以是池变量 `$Pool名称[下标表达式]`（在表达式中用 `$Pool名称[下标]` 读取，未写入槽返回 `[Pool*]` 的 `pool_variable_default_value`，默认 `0`），下一条命令即可使用。资源可以通过 `ref` 别名指定。

```ini
[ResourceSamples]
type = Buffer
format = R32_FLOAT
filename = samples.buf

[PoolValues]
pool_index_type = ring
pool_size = 4
pool_variable_default_value = -5.0

[CommandListRead]
local $sample = 0
store = $sample, ResourceSamples, 1
store = $PoolValues[1], ResourceGpuOut, 2
if $sample > 0.5 && $PoolValues[1] > 0
    handling = skip
endif
```

下标从底层缓冲区的第一个 float 开始。例中的 `1` 读取字节 4 至 7；`1.75` 读取相同位置。有效下标超出缓冲末尾时写入 0。空资源、负数、非有限或超过 32 位无符号整数范围的下标会保留原值。锁定变量也保留原值。

- **上传堆快路径**：命名上传缓冲与游戏上传堆 CBV 直接从 CPU 映射读取，无 GPU 同步。
- **默认堆同步 GPU 读回**：已提交到队列的持久化默认堆 UAV 缓冲（如前一命令列表派发写入的 `RWStructuredBuffer`）、流输出缓冲，以及游戏绑定在 `vs/hs/ds/gs/ps/cs-cbN`（经 `CopyBufferRegion`/`CopyResource` 写入的默认堆 CBV）、`*-tN`、`ps-uN`/`cs-uN`、`vbN`、`ib`、`soN`（含动态槽如 `cs-u[$i]`）上的默认堆缓冲，会通过独立同步拷贝列表与围栏读回实际 GPU 浮点值，并遵循 D3D12 隐式状态衰减规则保持调试层零报错。
- **安全保护**：对于仍在当前未提交命令列表中新建/清空/复制的缓冲副本（`copy` 快照、录制域缓冲或本条命令列表刚清/写的 UAV）、从未写入的未初始化默认堆 CBV、已释放资源、可别名的 placed resource 以及重载前/已关闭命令列表上的过期绑定，`store` 均保持目标原值不变，不读取未执行或无效字节。

## 清除渲染目标、深度模板、纹理与 UAV 缓冲区

`clear` 支持 DX11 顺序无关的参数语法 `clear = <目标> [int|depth|stencil] [v0 [v1 [v2 [v3]]]]`，可用于绘制、计算、`[Clear*]` 事件和 `[CustomShader*]` 命令列表：

- **渲染目标与后缓冲**：`o0`–`o7`、动态槽 `o[$i]`、`bb`/`r_bb`/`f_bb` 以及带 `bind_flags = render_target` 的命名纹理，执行 `ClearRenderTargetView`（使用 4 通道浮点颜色，未填写通道沿用最后一个值）。
- **深度与模板目标**：`oD` 与带 `bind_flags = depth_stencil` 的命名深度纹理，支持 `depth`、`stencil`、`depth stencil` 或省略关键字（同时清除）；深度/模板值在通道广播前按 DX11 规则提取（例如 `clear = oD 0.4 3` 清除深度 `0.4`、模板 `3`）。对不含模板平面的深度格式（如 `D32_FLOAT`）请求仅清除 `stencil` 时安全跳过而不触发 D3D12 调试层错误；清除 `oD` 会递增深度写入版本使 `reuse_unchanged` 快照正确失效。
- **UAV 纹理与缓冲区**：命名持久/录制域 `RWTexture1D`/`RWTexture2D`/`RWTexture2DArray`/`RWTexture3D`、`RWBuffer`/`RWStructuredBuffer`/`RWByteAddressBuffer`/`AppendStructuredBuffer`/`ConsumeStructuredBuffer`、可写 `ref Resource->Region(offset, length)` 缓冲区子区域，以及当前绑定的 `ps-u0..7`、`cs-u0..63`、`ps-u[$i]`、`cs-u[$i]` 管线槽（支持根 UAV 与描述符表 UAV）。

```ini
[CommandListClearDemo]
clear = o0 0 1 0 1
clear = oD depth 0.5
clear = oD stencil 0x2A
clear = ResourceRwTex2D 0.25 0.5 0.75 1.0
clear = ResourceRwTex3D int 0x11223344
clear = ResourceSubUav int 0xCAFEBABE
clear = cs-u0 int 0x55667788
```

省略数值时写零。任何十六进制字面量或 `int` 关键字都会选用整数清除（`ClearUnorderedAccessViewUint`），否则对可浮点清除格式使用 `ClearUnorderedAccessViewFloat`。普通 `Buffer` 和 `StructuredBuffer` 可通过 `bind_flags = unordered_access` 启用清除。

## 帧分析命令

F8 录制期间，`analyse_options` 可[按调用选择导出资源](./frame-analysis#按调用选择导出资源)。在绘制或派发命令中用 `dump` 可[导出命名资源](./frame-analysis#在命令列表中导出命名资源)。例如，`dump = jpg_dds ResourceAlbedo` 优先生成二维文件纹理的 JPEG 预览，`dump = desc ResourceSnapshot` 可查看二维纹理 GPU 副本的分配描述。

## 不可套用的命令

`dump` 暂不接受直接绑定槽或资源区间。命令列表 `ref` 回调仍待实现。文件纹理池已支持 `Pool[*] = null` 整池清空，详见[一次清空池中的纹理引用](./resources#一次清空池中的纹理引用)。


## 用 Preset 按帧覆盖变量

在命令列表中写 `preset = Night` 或 `preset = PresetNight`，两者都会向同一命名空间的 `[PresetNight]` 发出本帧信号。主交换链进入下一次 Present 时，运行时先处理输入，再检查 Preset，然后更新过渡并执行 `[Present]` 的 pre 阶段。`[Present]` 本身发出的信号留给下一帧。测试呈现和次交换链不消耗信号。

```ini
[Constants]
global $brightness = 1
global $enabled = 1

[CommandListDetectNight]
preset = Night

[PresetNight]
condition = $enabled
$brightness = 0.4
transition = 100
release_transition = 250
release_transition_type = cosine
```

在绘制或派发命令中调用 `CommandListDetectNight`。本帧取得信号时，Preset 检查激活条件，并覆盖已声明的标量变量或 CPU 端 IniParams 分量。后续帧维持激活只需要继续触发。在图形覆盖中，可以用 `post run = CommandListName` 让命名列表在绘制后发出信号。独立 `[Present]` 和普通计算覆盖也可直接写 `post preset = Night`。当一帧没有触发，或执行了 `exclude_preset = Night`，就按释放过渡恢复保存的值。多个 Preset 可以覆盖同一变量，最后一个释放后恢复原值。

`unique_triggers_required = 2` 要求同一帧至少有两条不同的 `preset` 语句命中。重复调用同一条语句只计一次。`run = CommandListName` 在激活时运行该列表的 pre 阶段，释放时运行 post 阶段。两个回调均可在过渡更新前读到旧值，也可为下一帧重新触发本 Preset。

独立的 `[Present]` 在交换链上执行。它调用带 VS 和 PS 的 CustomShader 时，元素内直接写的 `preset`、`post preset` 和 `exclude_preset` 随成功提交的绘制生效。和调用方的其他信号一样，它们在下一次主交换链 Present 检查。独立的间接绘制还要求参数缓冲区、偏移和索引范围有效，并且实例数以及顶点数或索引数都大于零。

需要游戏绑定的混合 `[Present]` 则在本帧首个游戏绘制时记录元素。元素内的条件在记录时读取，信号在交换链真正提交对应绘制时发出。同次主交换链 Present 会把元素与调用方的信号一起计入 `unique_triggers_required`。键盘组合和控制器沿用进入该次 Present 时的输入状态。不可用的着色器、未进入的绘制分支和只记录后丢弃的元素都不会发出元素信号。

普通游戏 `[ShaderOverride]` 也可以用 `run` 或 `post run` 调用同时声明 VS 和 PS 的独立 CustomShader。显式的 `draw`、`drawindexed` 使用游戏当时的渲染目标、视口、裁剪区、根签名和已绑定资源。前者在原始游戏绘制之前运行，后者在其后运行。着色器可以读取与游戏根签名兼容的资源，或只依靠 `SV_VertexID` 生成顶点。元素内的 Preset 信号在游戏命令列表提交后生效。该入口支持条件、局部变量、[全局变量赋值](./custom-shaders.md#在游戏绘制中更新全局变量)和兼容的混合、光栅化状态。可以调用普通命名子表。声明独立输出、间接绘制或嵌套调用其他 CustomShader 的元素会跳过。

元素内的 `ib = Resource名称` 和 `ib = ref Resource名称` 从该行起为后续 `drawindexed` 选用命名索引缓冲区。请给只读缓冲区声明 `format = R16_UINT` 或 `R32_UINT`。`ib = null`、缺少资源、格式不匹配或索引范围越界都会跳过受影响的索引绘制。下一次有效赋值可继续绘制，普通 `draw` 可照常执行。游戏在当前录制中设置过索引缓冲区（包括显式解绑）后，元素才能临时绑定自己的缓冲区，并在绘制后恢复游戏绑定。

省略 `topology` 时，元素沿用游戏的图元拓扑。例如，要将四个顶点画成首尾相接的三条线段，可在元素里写 `topology = line_strip` 和 `draw = 4, 0`。同一元素的 pre 和 post 绘制都使用该拓扑，返回后恢复游戏的拓扑。这个 VS/PS 入口会跳过需要细分阶段的 patch 拓扑。若游戏在当前命令列表中执行了 bundle，或在录制过程中按 F10 重载，显式拓扑绘制要等游戏在该命令列表上再次设置拓扑后才能执行。

Preset 的命名回调可以运行没有 GPU 着色器阶段的 CustomShader，并和 Key、其他命令列表、独立 `[Present]` 共用该着色器的 `max_executions_per_frame`。需要绑定 VS、PS 或 CS 等 GPU 阶段的着色器，请从相应的绘制或派发入口调用。
