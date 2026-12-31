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

图形自定义元素支持全 5 个图形阶段（`vs`、`hs`、`ds`、`gs`、`ps`）任意组合、泛化 VS+PS 与混合图形+计算执行、单阶段覆写（在游戏绘制中未指定的阶段继承调用者管线）、独立/Present/Inline 自动反射 `InputLayout` 以及 `ps = null`（配合仅深度或流输出使用）；独立 Present 图形元素无 64 项硬上限，支持非 256 字节 CBV 自动暂存与稀疏 MRT 槽位保留。着色器可以是 `.hlsl`、`.cso`、`.dxil` 或 `.bin`，`.hlsl` 默认入口为 `main`。部署编译器时保留配套的 `dxcompiler.dll` 与 `dxil.dll`。

独立图形路径根据反射布局支持多寄存器空间与显式 CBV/UAV/SRV/自定义采样器（默认提供 `s0` 线性 clamp 采样器，可用 `sampler = ...` 定制）。`IniParams` 默认占用 `t120`，可在 `[Rendering]` 下设置 `ini_params = 0..127`（负数关闭自动绑定）。对于游戏自有的图形/计算 PSO，如果通过 `ShaderFixes` 替换且着色器引用了 `IniParams`（`Texture1D<float4>` 或 `Buffer<float4>`）而游戏原根签名不含该槽位，DX12 运行时会自动派生增强根签名并注入 `IniParams`。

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
| `vs/hs/ds/gs/ps` | 全 5 图形阶段着色器文件（`.hlsl`/`.cso`/`.dxil`/`.bin`）或 `ps = null`；游戏绘制中支持单阶段覆写继承其余调用者阶段 |
| `blend` / `blend[0]`–`blend[7]` | `disable`、3 项形式 `操作 源因子 目标因子`，或 6 项形式 `颜色操作 源因子 目标因子 Alpha操作 Alpha源因子 Alpha目标因子`；指定目标索引自动启用 `IndependentBlendEnable` |
| `alpha` / `alpha[0]`–`alpha[7]` | 单独覆盖全局或指定渲染目标的 Alpha 混合，格式 `操作 源因子 目标因子` |
| `mask` / `mask[0]`–`mask[7]` / `write_mask[0]`–`write_mask[7]` | 颜色通道写掩码（`r`/`g`/`b`/`a`/`all`/`none` 或十六进制 `0x0`–`0xF`），可作用于全局或单个渲染目标；整数格式与未绑定 MRT 槽位在构建 PSO 时自动禁用混合以符合 D3D12 校验 |
| `rasterizer_state_merge` / `blend_state_merge` / `depth_stencil_state_merge` | 布尔表达式；省略或为 `true` 时未指定字段继承调用者对应光栅化/混合/深度模板状态，显式设为 `false` 时先重置对应状态块为 D3D 默认值（含动态 `blend_factor`/`stencil_ref`/`scissor_enable` 及 Present 逐元素 OM 状态隔离）再应用本节显式指定的字段 |
| `flags` | HLSL 编译标志列表（空格、逗号或 `|` 分隔，可带可选 `d3dcompile_` 前缀），支持全部 22 个 DX11 `D3DCompileFlags`（如 `debug`、`skip_validation`、`skip_optimization`、`pack_matrix_row_major`/`column_major`、`optimization_level0..3`、`warnings_are_errors`、`resources_may_alias`、`all_resources_bound` 等）；同步转发到 FXC SM5 与 DXC SM6（`-Zi`/`-Vd`/`-Od`/`-Zpr`/`-Zpc`/`-Gfa`/`-Gfp`/`-Ges`/`-Gec`/`-Gis`/`-O0..3`/`-WX`/`-res-may-alias`/`-all-resources-bound`），并按编译标志隔离着色器缓存 |
| `depth` / `stencil` | 深度/模板快捷预设（如 `depth = off/on/read/write`、`stencil = off/on`），可与细粒度 `depth_*`/`stencil_*` 搭配，同时支持独立图形与游戏绘制 |
| `sampler` | 自定义采样器描述（过滤、寻址与比较模式），或设 `sampler = null` 显式关闭默认采样器，同时支持独立图形与调用者图形元素 |
| `scissor_enable` | 在独立图形与游戏绘制中显式控制裁剪矩形开关（`on`/`off`/`true`/`false`） |
| `so_decl` / `stream_output` / `so_stride` / `so_rasterized_stream` | 流输出语义声明（如 `0:TEXCOORD0.xyzw`）、最多 4 个槽位步长字节数（如 `so_stride = 32`）与光栅化流索引（`0`–`3` 或 `no_rasterized_stream`/`none` 禁用光栅化并自动清空 PS/RTV/DSV），配合 `so0`–`so3` 捕获顶点/几何阶段输出（必要时自动增强 `ALLOW_STREAM_OUTPUT` 根签名） |
| `blend_factor[0]`–`blend_factor[3]` | 混合常数因子（支持有限浮点字面量及每绘制运行时表达式，如 `blend_factor[0] = $opacity`，对应 `OMSetBlendFactor`）；在游戏绘制、`scope = caller` 与 `scope = inline` 中生效并在返回后恢复原值，独立 Present 绘制不应用 |
| `scope` | `caller`（沿用调用者 VS/输入布局/根签名）或 `inline`（在当前游戏命令列表上内联执行自定义全屏/合成或索引绘制，完整支持 `IniParams`、CBV/UAV、多 RTV+DSV、`stencil_ref`、`DrawIndexedInstanced` 与 `rasterizer_disable_scissor`，并自动恢复调用者状态） |
| `ps_epilogue` | 指定 `PB_DXIL_EPILOGUE_V1`（单阶段尾段/中段嫁接，支持 `albedo_ndv_basis`、`tex_uv_st_override`、`tex_mask_override`）或 `PB_DXIL_INLINE_V2`（SESE 子 CFG 多阶段内联嫁接：`toon_albedo`、`toon_cel_shade`、`toon_paint`、`toon_rim`、`toon_mrt_o2w`、`outline_main`、`carry_float4_count = 0..3`）格式的 `.dxilp` 文件路径，在 `scope = caller` 下向游戏原 SM6 DXIL 像素着色器无侵入嫁接代码；通过 Root CBV `b0, space120` 传递 `IniParams`（零描述符堆拷贝，兼容 >2048 槽 bindless 堆与原生 `BeginRenderPass`） |
| `ps_aux0`–`ps_aux15` / `ps_aux_slots` | 为 `ps_epilogue` / `PB_DXIL_INLINE_V2` 绑定最多 16 个辅助 SRV（映射到 `t0`–`t15, space120`）。单槽 `ps_aux<N>` 支持命名资源、`ps-t<M>` / `ref ps-t<M>` 动态转发当前绘制的实时像素纹理槽，或 `null` 清除；简写 `ps_aux_slots = 72, 73, 76, ...`（支持逗号/空格分隔的槽号、`ps-t<M>` 或 `ref ps-t<M>`）按顺序填充 `t0..t{N-1}, space120`。未绑定或为 `null` 的辅助槽自动回退为设备缓存的 1×1 `R8G8B8A8_UNORM` `(0,0,0,0)` 黑图 SRV |
| `defer` | 设为 `end_render_pass` 时将绘制延迟至当前渲染通道结束前刷出（兼容 `OMSetRenderTargets` 与原生 `BeginRenderPass`/`EndRenderPass` 通道） |
| `root_const[0]`–`root_const[3]` | 为 `scope = inline` 着色器 `cbuffer : register(b0)` 传递最多 4 个运行时浮点根常量（同 `root_const0`–`root_const3`） |
| `cache_on_iniparams` | 对自定义计算（含 PreSkin 内仅写入持久非 `recording` `Texture2D` UAV 的烘焙通道）或独立 Present 烘焙通道启用基于 `IniParams` 与输入资源内容世代的结果缓存：填 `1`/`on`/`auto`/`all` 监视全部非零 `IniParams` 前缀，或填逗号/空格分隔的寄存器区间（如 `88-115`、`0-3, 88-115`）；命中且输入与派发/绘制签名未变化时跳过重复 GPU 烘焙（`recording` 临时缓冲/纹理或 PreSkin 内非 `Texture2D` 瞬态输出不会缓存） |
| `alpha_to_coverage` | 多重采样目标使用像素着色器输出的 alpha 生成采样覆盖掩码。支持 `on`、`off` 及加载时求值的布尔表达式 |
| `sample_mask` | 用十六进制掩码指定可写的采样，`0x` 前缀可省略。例如在 4× MSAA 下，`A` 开放采样 1 和 3，`12` 只开放采样 1 |
| `fill` | `solid`、`wireframe`，也接受 `D3D11_FILL_SOLID`、`D3D11_FILL_WIREFRAME` |
| `cull` | `none`、`front`、`back`，可带 `D3D11_CULL_` 前缀 |
| `front` | 用 `Clockwise` 或 `CounterClockwise` 指定正面绕序 |
| `depth_clip_enable` | 是否按近、远裁剪平面裁剪几何体。支持 `on`、`off`、`true`、`false` 和加载时求值的布尔表达式 |
| `multisample_enable` | 开启时使用宽四边形线条算法，优先于 `antialiased_line_enable` |
| `antialiased_line_enable` | 关闭 `multisample_enable` 时，开启此项选择基于 Alpha 的抗锯齿线条，关闭则选择普通线条 |
| `depth_bias` | 有符号整数深度偏移。实际偏移量依赖深度缓冲格式 |
| `slope_scaled_depth_bias` | 乘以三角形最大深度斜率的浮点系数 |
| `depth_bias_clamp` | 限制常量及斜率偏移之和。正值指定上限，负值指定下限，零表示不限幅 |
| `topology` | point_list、line_list/strip、triangle_list/strip 及支持的邻接/patch 形式，可加 `D3D11_PRIMITIVE_TOPOLOGY_` 前缀，例如 `D3D11_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST` |
| `o0`–`o7` / `oD` / `so0`–`so3` | 渲染目标、深度模板与流输出槽（值含 `bb` 时使用后备缓冲；支持命名 RTV/DSV/SO 资源、`null`，以及 `caller` / `default` 恢复调用者绑定） |

混合操作支持 add、subtract、rev_subtract、min、max。常用因子为 zero、one、src_alpha、inv_src_alpha、src_color、dest_color 及对应逆值。`blend` 和 `alpha` 中的操作和因子可分别加 `D3D11_BLEND_OP_` 和 `D3D11_BLEND_` 前缀，大小写不限。例如 `blend = D3D11_BLEND_OP_ADD D3D11_BLEND_SRC_ALPHA inv_src_alpha` 与上面的短写等效。

独立 Present 绘制使用单采样后备缓冲，只有 `sample_mask` 的最低一位决定该采样是否可写。光栅化默认使用实心填充，正面按顺时针判断。

图形状态中支持表达式的开关和深度偏移值使用 `[Constants]` 的变量声明值。比如先写 `global $depth = 1`，再写 `$depth = 0`，那么 `depth_enable = $depth` 仍然开启。普通赋值和保存的用户设置在这些图形状态求值后才生效。

同一节中，先计算 `alpha_to_coverage`、深度和模板开关，再计算光栅化设置，最后计算 `max_executions_per_frame`。如果多项使用 `random()`，调整这些键的书写顺序不会改变取样次序。每帧执行次数也取本节第一条非空设置，包括带命名空间的配置。

`depth_clip_enable` 取节内第一条非空设置。省略或值无效时，游戏绘制沿用调用者的深度裁剪设置，独立 Present 绘制默认开启深度裁剪。

两个线条开关分别取第一条非空设置，支持加载时布尔表达式。省略或值无效时，游戏绘制沿用调用者相应设置，独立 Present 的两项默认均关闭。它们只选择线条的光栅化算法，渲染目标的采样数仍由游戏或后备缓冲决定。[微软 D3D12 光栅化说明](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_rasterizer_desc)

使用新版 `RASTERIZER2` 的游戏只记录最终线条模式。对游戏的宽四边形线条单独设置 `multisample_enable = off` 会切回普通线条，要选 Alpha 抗锯齿可同时写 `antialiased_line_enable = on`。游戏原来使用窄四边形线条时，省略 `multisample_enable` 可保留窄线，包括只设置 `antialiased_line_enable` 的情况。显式写 `multisample_enable = on` 会选宽线。[微软线条模式转换规范](https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#line-rasterization-updates)

三种深度偏移设置也各自取第一条非空值，支持加载时数值表达式。`depth_bias` 将表达式结果向零取整。省略或解析失败的字段在游戏绘制中继承调用者值，在独立 Present 中取零。独立 Present 使用仅颜色的后备缓冲。要通过深度比较观察偏移，可在绑定了深度缓冲的游戏绘制中使用。

游戏管线启用动态深度偏移时，显式配置了以上任一偏移值的自定义绘制会跳过，以保留游戏通过 `RSSetDepthBias` 设置的当前值。[DirectX 动态深度偏移规范](https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#depth-bias-state)

### 游戏绘制的深度和模板测试

在游戏绘制调用的图形 CustomShader 中，可以单独覆盖以下设置。它们也适用于 `scope = caller`。独立 Present 使用仅颜色的后备缓冲，深度和模板测试保持关闭。

| 字段 | 设置 |
| --- | --- |
| `depth_enable` | 开关深度测试。关闭后也不会写入深度 |
| `depth_write_mask` | `zero` 禁止写入，`all` 允许写入。可带 `D3D11_DEPTH_WRITE_MASK_` 前缀 |
| `depth_func` | `never`、`less`、`equal`、`less_equal`、`greater`、`not_equal`、`greater_equal` 或 `always`。可带 `D3D11_COMPARISON_` 前缀 |
| `stencil_enable` | 开关模板测试。开启时需要带模板的深度缓冲 |
| `stencil_ref` | 临时替换正面和背面的模板参考值。省略时保留游戏设置，写 `0` 则显式使用零 |
| `stencil_read_mask` | 选择模板比较使用的位。例如 `0F` 只比较低四位，`00` 使比较双方的值都变成零 |
| `stencil_write_mask` | 选择模板操作可以改写的位。例如 `F0` 仅允许改写高四位，`00` 保留原模板值 |
| `stencil_front`、`stencil_back` | 分别设置正面、背面的模板比较和操作。省略的一面沿用游戏设置 |

如果游戏原本关闭某项测试，管线中可能没有有效的比较函数或模板操作。重新开启时，缺少的深度比较使用 `less`，模板比较使用 `always`，模板操作使用 `keep`。已有的有效设置和零掩码保持不变。

`stencil_ref` 支持整数和加载时表达式，例如 `stencil_ref = $layer + 1`。首个非空值无效时保留原参考值并告警。该设置不会自动开启模板测试。绘制结束后会分别恢复游戏原有的正面和背面参考值。若调用者的参考值无法确定，例如执行了未跟踪的命令包，依赖此覆盖的绘制将跳过，直到游戏重新设置参考值或重置命令列表。

两个模板掩码均按十六进制读取，`0x` 前缀可省略，取最低 8 位。显式指定的掩码同时作用于正面和背面。若游戏分别设置了正面和背面掩码，省略或写错的那一项仍分别沿用原值。首个非空值无效时，每次加载只对该项警告一次。设置掩码不会自动开启模板测试。

每项取节内第一条非空设置，后续同名设置不会生效。深度设置和模板开关在省略或无效时沿用调用者设置。两个开关支持 `on/off`、`yes/no`、`true/false`、`1/0` 和加载时求值的布尔表达式。按 F10 重载后重新求值。

`stencil_front` 和 `stencil_back` 都按 **比较函数、模板与深度均通过时的操作、仅深度失败时的操作、模板失败时的操作** 顺序填写。比较函数与 `depth_func` 相同。操作可用 `keep`、`zero`、`replace`、`incr_sat`、`decr_sat`、`invert`、`incr`、`decr`，可带 `D3D11_STENCIL_OP_` 前缀。设置这些操作不会自动开启模板测试。

例如，以下配置在正面通过深度测试时将当前模板参考值写入允许修改的位，背面保留原有比较和操作。

```ini
stencil_enable = on
stencil_front = always replace keep keep
```

每面只读取前四项。单个操作无效时，仅该操作改用 `keep` 并告警。缺项、单项超过 31 个字符或比较函数无效时，加载会告警。若绘制时开启了模板测试（包括沿用游戏的开启状态），整组深度和模板设置都会恢复默认值。此时关闭模板测试，有深度缓冲时使用 `less` 比较并允许写入深度。若模板测试本来就关闭，则保留指定的深度设置。

DX12 省略某一面时沿用游戏中该面的设置，与 DX11 的 `depth_stencil_state_merge = true` 一致。DX11 未合并状态时，开启模板测试但省略一面也可能触发整组回退。跨版本配置建议明确写出两面。

例如，要按游戏当前的深度比较规则绘制一层颜色，同时保留原深度，可在图形元素里加上这两行。

```ini
depth_enable = on
depth_write_mask = zero
```

独立图形与游戏绘制现均已支持逐目标混合（`blend[0..7]`/`alpha[0..7]`/`mask[0..7]`）、显式状态合并/重置（`rasterizer_state_merge`/`blend_state_merge`/`depth_stencil_state_merge`）、编译标志（`flags`）、自定义采样器（`sampler`）、5 阶段图形管线、单阶段覆盖与 Stream Output（`so_decl`/`so_stride`/`so_rasterized_stream` + `so0`–`so3`）。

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

像素着色器的资源寄存器须与继承的根签名相容。加载 `.hlsl` 时会自动匹配继承阶段的着色器模型（SM5/SM6）；当自定义 `.hlsl` 像素着色器的 `main(...)` 输入语义寄存器编号或分量掩码与上游阶段（VS/DS/GS）输出变体不一致时，运行时会自动生成并缓存适配上游输出签名的像素着色器包装变体（若上游不含所需语义或签名结构无法适配，再回退到原始字节码）。若只需在游戏原 SM6 DXIL 像素着色器上叠加颜色变换、视角 `N·V` 基展开、多阶段卡通/描边内联、UV `_ST` 条件覆写或遮罩通道切换而无需完整重写像素着色器，可直接使用 `ps_epilogue = xxx.dxilp`（支持 `PB_DXIL_EPILOGUE_V1` 与 `PB_DXIL_INLINE_V2`，详见下文）。该调用沿用已经绑定的渲染目标。管线创建失败时跳过这条自定义绘制，后续绘制继续使用游戏原管线。

`alpha_to_coverage` 取节内第一条非空设置。省略或设置值无效时，游戏绘制沿用调用者的设置，独立 Present 图形元素默认关闭该选项。在支持多重采样的颜色目标上，开启后 alpha 为 0 的片元会保留目标原色，alpha 为 1 的片元覆盖全部原本可写的采样。

`sample_mask` 为零时所有采样都保留原色。同一节取第一次非空设置。省略该项或十六进制值无效时，游戏绘制沿用调用者的掩码，独立 Present 绘制默认开放所有采样。

### DXIL 像素嫁接（`ps_epilogue` / `PB_DXIL_INLINE_V2`）与 `space120` 辅助 SRV

在 `scope = caller` 下，使用 `ps_epilogue = xxx.dxilp` 可直接在游戏原 SM6 DXIL 像素着色器中无侵入嫁接代码，通过 Root CBV `b0, space120` 传递 `IniParams`（512 个 `float4` 起，零描述符堆拷贝），天然兼容 >2048 槽 bindless 堆与原生 `BeginRenderPass`。若目标着色器不兼容、`[Rendering] ini_params = -1` 或根签名槽位已满，运行时会自动回退原像素着色器，按 F10 重载自动失效缓存。

#### 1. 辅助 SRV 槽（`ps_aux0`–`ps_aux15` / `ps_aux_slots`，`space120`）

运行时为派生根签名附加 1 个 1-DWORD 描述符表，最多支持 **16 个辅助 SRV**（`t0`–`t15, space120`）：

- **单槽绑定**：`ps_aux<N> = ResourceName` 绑定命名资源；`ps_aux<N> = ps-t<M>` 或 `ref ps-t<M>`（`M` 为 `0`–`127`）动态转发当前绘制的实时像素纹理槽；`ps_aux<N> = null` 清除该槽。
- **批量动态转发简写**：`ps_aux_slots = 72, 73, 76, ...`（支持逗号/空格分隔的槽号、`ps-t<M>` 或 `ref ps-t<M>`）依次映射至 `t0, t1, t2, ... , space120`（上限 16 槽）。
- **未绑定自动回退**：任何未绑定、`null` 或缺失的 `space120` 辅助槽在绑定时自动填充设备级缓存的 **1×1 `R8G8B8A8_UNORM` `(0,0,0,0)`** 黑图 SRV，避免 D3D12 未绑定描述符越界或采样垃圾数据。

#### 2. `PB_DXIL_EPILOGUE_V1`（尾段/中段嫁接与 `albedo_ndv_basis`）

`.dxilp` 文件首部须包含 `; PB_DXIL_EPILOGUE_V1` 魔数头，支持以下指令，并在 `[Body]` 后书写 LLVM/DXIL IR 片段：

```llvm
; PB_DXIL_EPILOGUE_V1
uses_iniparams_buffer = 1
aux_srv_count = 2
space = auto_unpremultiply
; 可选：tex_sample_slot = 3
; 可选：tex_uv_st_override = slot=3, cond_slot=0, cond_comp=0, cond_op=one, cond_val=0.0, uv_slot=1
; 可选：tex_mask_override = slot=4, cond_slot=0, cond_comp=1, cond_op=one, cond_val=0.0, src_comp=3
; 可选：视角 N·V 三节点基展开（n0 -> aux_graze, n1 -> 原 slot, n2 -> aux_face）
; albedo_ndv_basis = slot=3 n0=0.08 n1=0.55 n2=1.00 aux_graze=0 aux_face=1 cel_base=0.85 cel_ndl=0.14 paint_blend=0.5 paint_base=0.75 paint_ndl=0.098039
; 可选：declare = declare float @dx.op.unary.f32(i32, float)
out_r = %pb_ep_r
out_g = %pb_ep_g
out_b = %pb_ep_b
out_a = %pb_ep_a

[Body]
; 在此基于 ${in_r}/${in_g}/${in_b}/${in_a}、${iniparams_handle} 与可选 ${texN_r}..${texN_a}
; 计算 %pb_ep_r/%pb_ep_g/%pb_ep_b/%pb_ep_a（%pb_ep_ 前缀会在多出口基本块自动去重）
```

- `space`：`auto_unpremultiply`（默认，自动处理预乘 Alpha）或 `direct`（直接作用于原输出分量）。
- `albedo_ndv_basis`：校验 `0 < n0 < n1 < n2 <= 1.0` 且 `aux_graze != aux_face`（范围 `0..15`），可选启用 `cel_base`/`cel_ndl` 卡通阴影斜坡柔化与 `paint_blend`（`0..1`）/`paint_base`/`paint_ndl` 漆面混合（遮罩取自 `aux_graze.a`），自动提升所需 `aux_srv_count`。
- `tex_uv_st_override` / `tex_mask_override` 参数以英文逗号 `,` 分隔，并自动启用 `uses_iniparams_buffer = 1`。

#### 3. `PB_DXIL_INLINE_V2`（SESE 子 CFG 多阶段 DXIL 内联嫁接）

面向复杂卡通/描边着色器的无侵入分阶段内联：在宿主 SM6 DXIL 像素着色器内通过 6 锚点语义识别与 SESE（单入口单出口）子 CFG 内联，直接将预编译 DXIL 辅助阶段 `.dxil`/`.cso` 片段拼入宿主函数体并通过零售 `IDxcValidator` 校验。

```ini
[CustomShaderInlineToon]
scope = caller
ps_epilogue = pb_inline_main.dxilp
ps_aux_slots = 72, 73, 76
drawindexed = from_caller
```

`pb_inline_main.dxilp` 示例：

```llvm
; PB_DXIL_INLINE_V2
uses_iniparams_buffer = 1
aux_srv_count = 3
carry_float4_count = 2
stage = toon_albedo, blob=stages/toon_albedo.dxil
stage = toon_cel_shade, blob=stages/toon_cel_shade.dxil, optional=1
stage = toon_paint, blob=stages/toon_paint.dxil, optional=1
stage = toon_rim, blob=stages/toon_rim.dxil, optional=1
stage = toon_mrt_o2w, blob=stages/toon_mrt_o2w.dxil, optional=1
stage = outline_main, blob=stages/outline_main.dxil, optional=1
```

| 阶段类型 | 作用与约束 |
| --- | --- |
| `toon_albedo` | 宿主反照率采样锚点；若匹配成功且 `carry_float4_count > 0`，可将最多 3 个 `float4` 跨阶段携带值（`carry0`–`carry2`）传递给后续被其支配的阶段 |
| `toon_cel_shade` | 卡通阶梯阴影阶段 |
| `toon_paint` | 漆面/高光着色阶段 |
| `toon_rim` | 边缘光阶段 |
| `toon_mrt_o2w` | MRT 世界法线/材质输出阶段 |
| `outline_main` | 描边主着色阶段 |

- `carry_float4_count`：取值 `0`–`3`（默认 `0`），控制由 `toon_albedo` 向下游阶段传递的 `float4` 携带寄存器数量。
- `optional = 1`：当宿主着色器不含对应语义锚点时跳过该阶段而非报错中止；若全部阶段均未命中宿主着色器，则整体拒绝嫁接并回退原像素着色器。
- `blob` 路径相对于 `.dxilp` 所在目录解析，辅助字节码哈希参与嫁接缓存键，修改或 F10 重载自动重建。

### 多分辨率离屏 RT 池与声明式清屏

对于在多个分辨率渲染通道间交替触发的离屏合成效果（例如角色泛光/发光遮罩），推荐使用 `copy_desc o0` 创建按分辨率分桶复用的离屏 RT 池，配合声明式 `clear` 清屏，并在状态失效时显式置 `null`：

```ini
ResourceGlowRT = copy_desc o0
clear = ResourceGlowRT 0 0 0 0
o0 = ResourceGlowRT
run = CustomShaderGlowMask
o0 = caller
```

当 `o0` 在不同分辨率（如主画面与 UI/角色界面）间切换时，运行时会复用对应分辨率的池化 RT，避免反复销毁重建资源或导致绘制缓存抖动；需要主动释放或重置时执行 `ResourceGlowRT = null`。

## 内联自定义着色器与通道末延迟绘制

### 内联绘制（`scope = inline`）

在游戏绘制的命令列表中，使用 `scope = inline` 可直接在当前命令列表上执行自定义着色器绘制（如阴影/轮廓叠加或离屏合成），无需切换到独立 Present 通道：

```ini
[CustomShaderComposite]
scope = inline
defer = end_render_pass
vs = composite.hlsl
ps = composite.hlsl
blend = add one one
write_mask[0] = rgba
root_const[0] = $intensity
ps-t0 = ResourceMask
draw = 3, 0
```

- 着色器使用共享根签名：槽 `t0`–`t127`（参数 0）绑定自定义或继承的像素纹理，参数 1 提供 4 个 32 位根常量（`cbuffer : register(b0)`，由 `root_const[0]`–`root_const[3]` 写入）。
- 运行时自动根据当前 `o0` 渲染目标推导 RTV 格式与尺寸（位于原生 `BeginRenderPass` 内时自动同步通道 DSV 格式并默认保持深度测试关闭，避免破坏深度缓冲或触发校验错误）。
- 绘制完成后自动恢复调用者的渲染目标、混合因子、视口/裁剪矩形、PSO、拓扑、描述符堆与图形根参数。

### 通道末延迟绘制（`defer = end_render_pass`）

在 `[CustomShader*]` 中设置 `defer = end_render_pass` 后，该绘制会排入当前渲染通道的延迟队列，在通道结束前按提交顺序统一刷出（并可捕获当时绑定的离屏 RT 与 `clear = ResourceRT` 清屏顺序）：

- **原生 Render Pass**：在 `EndRenderPass` 之前自动刷出；处于 Render Pass 期间不会插入非法资源屏障或 `OMSetRenderTargets`。
- **传统 `OMSetRenderTargets` 通道**：在切换不同渲染目标、清除已绑定 RTV/DSV、`ResourceBarrier` / Enhanced `Barrier` / `DiscardResource` 离开已绑定目标的写状态、`ClearState`、`BeginRenderPass` 或命令列表 `Close` 之前自动刷出，并在刷出后恢复被中断时的管线与根签名状态。
- 在同一命令列表内，支持混合多次 `ib`/`vbN` 逐绘制 IA 拆分（含持久 UAV 缓冲自动状态转换）与 `o0`–`o7` / `oD` / `so0`–`so3 = caller` 恢复调用者输出绑定。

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
| `drawauto` | 读取当前 Stream-Out 缓冲的 GPU 填充字节数并通过原生 GPU 间接绘制提交 |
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

要绘制其中一段，可以写 `drawindexed = 6, $first, -2`，三个参数依次为索引数、首索引和有符号基顶点。`drawindexedinstanced` 还可指定实例数和首实例。文件缺失、`ib = null` 或索引范围超过视图时会跳过对应绘制。修改索引文件后按 F10 重载。独立 Present 图形元素中，输出槽仅接受 `o0 = bb` 或 `o0 = set_viewport bb`（不支持 `od`）；资源赋值仅接受已就绪资源或文件纹理池引用（不支持 GPU `copy`、`resolve_msaa` 或 `sample`）；间接索引绘制仅接受单参数形式（`drawindexedinstancedindirect = ResourceArgs, 偏移`，不支持批量 `maxDraws`）。

如果顶点着色器用 `SV_VertexID` 生成顶点，可以用 Mod 缓冲区的长度控制顶点数。在上例的图形元素中设置 `vb0 = ResourceRows`，并将绘制命令改为 `draw = auto`。例如 `ResourceRows` 的 `stride = 12` 且文件为 74 字节时，绘制 6 个顶点。显式绘制也可以写成 `draw = $count, $first`。

独立元素可以逐条改绑或清空 `vb0` 至 `vb31`。自动计数始终使用当前 VB0。优先采用资源的 `stride`，省略时按 `format` 的元素大小计算，两者均缺省时按整个缓冲区作为一个元素。VB0 缺失、数据不足一个元素或步长超过 2048 字节时，自动绘制会跳过。独立 Present 使用空输入布局。顶点着色器从 `POSITION`、`TEXCOORD` 等属性读取数据时需要游戏输入布局，相关调用链走游戏绘制入口。

在独立元素内，可用 `ib->size` 或 `vb0->stride` 等表达式检查当前绑定。先在 `[Present]` 中指定缓冲区，再在 `post run` 调用的 CustomShader 中读取即可。属性和返回值见[读取当前顶点和索引缓冲](./expressions.md#读取当前顶点和索引缓冲)。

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

三种 `auto` 写法都可用于普通替换命令列表，以及由游戏图形覆盖调用的 VS/PS CustomShader 和它的命名子表。数量按绘制时的有效视图计算，游戏绑定、外层替换和 CustomShader 的局部绑定都可用。视图从缓冲中间开始时，只计算该视图覆盖的完整元素。显式解绑、步长为零、索引格式不支持或数据不足一个元素时，会跳过该次绘制。

`draw = auto` 和 `drawindexed = auto` 各画一个实例，首实例为 0。`drawindexedinstanced = auto` 沿用游戏调用的实例数和首实例，实例数为 0 时跳过。旧版 DX12 的 `drawindexed = auto` 会继承调用者的实例范围，依赖这一行为的 Mod 请改用 `drawindexedinstanced = auto`。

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

在目标绘制的覆盖中调用 `run = CommandListDrawFromGPU`。要替代原绘制可同时设置 `handling = skip`。运行到每条间接绘制时会复制当前参数。非索引绘制需要连续 16 字节，索引绘制需要连续 20 字节。随后再次写入同一缓冲时，已记录的绘制继续使用先前的副本。使用别名或字节偏移表达式时，偏移须按 4 字节对齐，并且资源必须覆盖全部参数。

每次调用需要先由独立 CS 的直接 `dispatch` 写满该记录。未提交的其他命令列表、前一次游戏调用、线程组数来自 GPU 的间接派发、可被提交时采样器或 UAV 计数器检查取消的派发，都不能为此路径提供参数。重新录制的游戏命令列表使用新配置。已关闭的命令列表重播时继续运行原来的生产者和绘制。

使用 `drawindexedinstancedindirect = ResourceDrawArgs, 0` 时，将示例的 `array` 改为 5，并让 CS 写入每实例索引数、实例数、首索引、有符号基顶点、首实例。`RWBuffer<uint>` 可用 `asuint(baseVertex)` 保留负基顶点的位表示。

GPU 在绘制前按实际绑定的 `R16_UINT` 或 `R32_UINT` 索引视图检查首索引和索引数。覆盖中可以沿用游戏的索引缓冲，也可以用 `ib = ResourceIndices` 临时指定模组缓冲。缺少有效的 `ib` 或索引范围超出视图容量时会跳过该次绘制。实例数为零时不会产生图元。基顶点只影响取顶点的位置，模组需提供覆盖这些顶点的顶点数据。

批量写法 `drawindexedinstancedindirect = ResourceDrawArgs, 0, 10` 为最多 10 条绘制预留 200 字节，并在偏移 200 处读取实际条数（一个 `uint`）。CS 须在同次调用中写入实际使用的记录和条数。GPU 在指定上限内按顺序执行条数范围内的绘制，跳过索引范围越界的记录。整段参数和条数最多占 64 KiB。实际条数为 0 时跳过整批。批量绘制可配合 `gpu_draw_gate`，共享当前管线和材质绑定。需要逐条更换贴图时，请使用 `run_direct_draw_batch` 和显式索引绘制。门控替换需显式绑定有效的 `ib`。门控值为零或录制时无法准备替换时，沿用原绘制。

游戏 ShaderOverride 调用带 VS 和 PS 的 CustomShader 时，也可在 `vb0` 至 `vb31` 临时绑定命名的只读上传缓冲。游戏输入布局决定每个槽读取的语义和格式。下面的元素在两次绘制中沿用游戏的位置流，只切换第 31 槽。

```ini
[CustomShaderColors]
vs = colors-vs.hlsl
ps = colors-ps.hlsl
vb31 = ref ResourceFirstColors
draw = 3, 0
vb31 = ResourceSecondColors
draw = 3, 0
```

步长优先使用资源的 `stride`，其次取 `format` 的字节数，再次取整个缓冲的字节数。可用 `vb31->stride`、`vb31->size` 检查刚绑定的视图。`vb31 = null` 会解绑该槽，后续显式绘制仍执行。若资源不可作为只读顶点缓冲、步长超过 2048 字节，或包装器尚未观察到该槽可恢复的游戏绑定，依赖该状态的自定义绘制会跳过。该元素完成后，后续游戏绘制继续使用原绑定。F10 重载后，重新录制的列表读取新资源，已录制的列表继续使用旧资源。

当备用颜色缓冲可能为空时，可以先选定默认缓冲，然后在同一图形元素中按需替换。

```ini
vb31 = ResourceDefaultColors
vb31 = ref ResourceOptionalColors unless_null
draw = 3, 0
```

`ref` 可以省略。`ResourceOptionalColors` 为空或文件加载失败时，后续的 `draw`、`vb31->stride` 与 `vb31->size` 继续使用该槽先前的绑定。省略第一行即可保留外层命令或游戏本身的绑定。未声明的可选资源名会使这一条赋值被忽略。字面量 `vb31 = null unless_null` 仍会解绑。若命名资源确实存在，但不适合用作顶点缓冲（例如步长为 2049），依赖该槽的绘制仍会跳过，直到重新绑定有效缓冲或显式解绑。

索引缓冲也可使用 `unless_null`。下面的元素通常绘制基础网格，有可用的备用索引时切换到备用网格。

```ini
[CustomShaderMesh]
vs = mesh-vs.hlsl
ps = mesh-ps.hlsl
ib = ResourceBaseIndices
ib = ref ResourceOptionalIndices unless_null
drawindexed = auto
```

备用资源为空、文件缺失或没有声明时，仍会使用基础索引。省略 `ib = ResourceBaseIndices` 可在这些情况下沿用外层命令或游戏的索引缓冲。写成 `ib = null unless_null` 会解绑。已加载的索引缓冲需要使用 `R16_UINT` 或 `R32_UINT` 格式，字节数须是相应索引大小的整数倍。格式或长度不合要求时，后续索引绘制会跳过，直到绑定可用索引。命名子表中的写法相同。

### 让多个游戏图形着色器共用绘制命令

从游戏的图形覆盖调用 VS/PS CustomShader 时，可以把全部绘制写在普通命名命令列表中。子表沿用该 CustomShader 的管线、当前渲染目标和输入布局。下面的着色器绑定索引缓冲，子表用它绘制三个索引。

```ini
[CustomShaderLayer]
vs = layer-vs.hlsl
ps = layer-ps.hlsl
ib = ResourceLayerIndices
run = CommandListLayerGeometry

[CommandListLayerGeometry]
drawindexed = 3, 0, 0

[ResourceLayerIndices]
type = Buffer
format = R16_UINT
filename = layer-indices.buf
```

子表可用 `draw`、`drawindexed`、上述三种自动计数写法、条件、`local` 变量声明和 `preset`，也可调用其他普通命名列表。无前缀的 `run` 在 CustomShader 的 pre 和 post 分别执行子表对应的阶段。写成 `pre run` 或 `post run` 时，子表的两个阶段都会在指定位置依次执行。子表对 `ib` 或 `vb0` 至 `vb31` 的修改会用于同一次 CustomShader 调用的后续绘制。

若子表执行 `handling = abort`，之前记录的绘制保留，中止会返回到发起调用的图形覆盖。`max_executions_per_frame` 按 CustomShader 调用次数计数。

### 在游戏绘制中更新全局变量

从游戏的图形覆盖调用 VS/PS CustomShader 时，着色器和它的普通命名子表可以给 `[Constants]` 中声明的全局变量赋值。下面的例子在每次调用时递增计数，只在第一次调用时绘制。调用方可以在 `run` 返回后读取 `$last_layer`。

```ini
[Constants]
global $layers = 0
global $last_layer = 0

[CustomShaderLayer]
vs = layer-vs.hlsl
ps = layer-ps.hlsl
pre $layers = $layers + 1
if $layers == 1
    draw = 3, 0
endif
post $last_layer = $layers
```

无前缀赋值和 `pre` 赋值在前半段按顺序执行，`post` 在后半段执行。两个阶段都在这次调用内完成。变量在录制时更新，后续条件和绘制参数立即看到新值。即使条件跳过了绘制，已经执行的赋值也会保留。重复提交同一份录制不会重复赋值。

本段中已执行的 `local` 声明优先于同名全局变量。调用方、图形 CustomShader 和各子表的局部变量相互隔离。例如，全局 `$gate = 1` 时，即使调用方设了 `local $gate = 0`，着色器中的 `if $gate == 1` 仍然成立，除非着色器自己也声明了同名局部变量。

同一段的前后两阶段共享本次调用的局部值。分支内的变量只在对应分支中有效，见[在绘制前后共用局部变量](./command-lists.md#在绘制前后共用局部变量)。包含文件先查本命名空间，再查全局，也可用 `$\Mod Name.ini\layers` 指定完整名称。`global persist` 变量的值改变后，按已有的用户设置保存规则写回。

这个游戏图形入口会跳过写入未声明目标或 `locked` 全局变量的赋值。右侧引用未声明变量、未知名称或表达式不完整时，也会跳过该次赋值。其他命令在运行时写出的临时名称不能代替全局声明。

例如，`local $layers = 1 +` 的初值不完整，局部声明会被忽略。紧跟的 `$layers = $layers + 1` 仍会更新示例中的全局变量。若先成功声明了 `local $layers = 2`，再写 `$layers = 1 +`，局部值仍是 2，全局值不变。

### 在游戏绘制中提前结束命令列表

从图形 `ShaderOverride` 或 `ShaderRegex` 调用命名列表时，`handling = abort` 会结束当前阶段的调用链。下面的着色器先绘制一次。当 `$stop` 为真时，它跳过自己的后续命令、父列表的 `handling = skip`，以及链接到同一游戏着色器的后续 ShaderRegex 命令，原游戏绘制继续执行。

```ini
[Constants]
global $stop = 1

[CommandListLayer]
run = CustomShaderLayer
handling = skip

[CustomShaderLayer]
vs = layer-vs.hlsl
ps = layer-ps.hlsl
draw = 3, 0
if $stop
    pre handling = abort
endif
```

在相应的 `ShaderOverride` 中用 `pre run = CommandListLayer` 调用。将 `handling = skip` 写在 `run` 之前，则中止后仍跳过原绘制。已经记录的绘制和已执行的赋值会保留。只有实际调用的 CustomShader 才消耗 `max_executions_per_frame`。

`pre` 中止会跳过这次 CustomShader 自身的 `post`。正常进入 `post` 时，它也在原游戏绘制之前执行。若把例子中的命令改为 `post handling = abort`，它会在着色器的后半段中止，并跳过父列表尚未执行的 `handling = skip`。其他着色阶段和游戏绘制后独立发起的 `post` 命令仍可执行。

## 录制期计算缓冲区和原生输入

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

## 跨命令列表使用可写纹理

要在一次计算后让后续绘制或计算继续读取结果，可声明没有 `filename` 和 `data` 的持久纹理。以下示例在 Direct 命令列表上写入一张纹理，着色器以 `RWTexture2D<float4>` 绑定 `u0`，每组处理 8 × 8 个像素。

```ini
[ResourceBaked]
type = Texture2D
mode = uav
width = 256
height = 256
format = R8G8B8A8_UNORM

[CustomShaderBake]
cs = bake.hlsl
cs-u0 = ResourceBaked
dispatch = 32, 32, 1
```

先执行 `run = CustomShaderBake`。写入成功后，后续绘制可用 `ps-t0 = ResourceBaked`，后续计算可用 `cs-t0 = ResourceBaked`。同一派发不能同时读写这张纹理。首次读取前请写入所需像素，F10 重载后需重新生成内容。

也可以直接用 `type = RWTexture2D` 并省略 `mode`。数组使用 `type = RWTexture2DArray` 和 `array = 层数`。每张纹理只有一个 mip，格式须支持 typed UAV 写入，着色器的维度和数值类型须与资源一致。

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
