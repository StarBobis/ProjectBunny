# 常用写法

各例独立使用，先替换 Hash 和资源文件。未适配具体游戏的数据不会自动生成正确模型。

## 条件贴图替换

```ini
[Constants]
global persist $variant = 0

[KeyVariant]
key = NO_MODIFIERS F7
type = cycle
$variant = 0, 1

[ResourceA]
filename = a.dds

[ResourceB]
filename = b.dds

[TextureOverrideDiffuse]
hash = 12345678
if $variant == 0
    this = ResourceA
else
    this = ResourceB
endif
```

INI、`a.dds`、`b.dds` 放在同一 Mod 目录。目标需是实际命中的贴图 Hash。

## 按部件替换模型

```ini
[ResourceIndices]
type = Buffer
format = R32_UINT
filename = body.ib

[ResourceVertices]
type = Buffer
stride = 32
filename = body.buf

[TextureOverrideBody]
hash = 12345678
match_first_index = 0
match_index_count = 300
handling = skip
ib = ResourceIndices
vb0 = ResourceVertices
drawindexed = 300, 0, 0
```

步长、索引格式、数量和基础顶点必须来自实际数据。如果顶点由计算着色器先行处理，继续核对计算输入/输出链，不能只替换这次 draw。

## 图形着色器最小结构

INI：

```ini
[CustomShaderTint]
vs = triangle_vs.hlsl
ps = triangle_ps.hlsl
o0 = set_viewport bb
cull = none
blend = add src_alpha inv_src_alpha
draw = 3, 0

[Present]
run = CustomShaderTint
```

`triangle_vs.hlsl`：

```hlsl
float4 main(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
```

`triangle_ps.hlsl`：

```hlsl
float4 main() : SV_Target
{
    return float4(1, 0, 0, 0.1);
}
```

该结构画一层半透明红色全屏三角形，不依赖顶点文件。三个文件放在同一 Mod 目录，按 F10 重载；关闭时禁用该目录再重载。

需要 SM6 编译器、可用后备缓冲与自定义图形执行路径。代码结构对应当前编译接口，仍需在目标游戏确认绘制结果。

## 单次 PreSkin 角色蒙皮（`descriptor_native_palette_views = 1`）

对由计算着色器驱动骨骼蒙皮的角色模型，推荐在主 `d3dx.ini` 中启用零全局追踪门控与直绑预留槽：

```ini
[DX12Gates]
descriptor_native_palette_views = 1

[System]
reserve_direct_draw_slots = 1
```

每个独立顶点缓冲只声明 **1 份** `[TextureOverride_PreSkin_*]`（多 IB 分段共享同一 VB 时不要重复声明）；每帧被 CS 全量覆盖的瞬态蒙皮输出缓冲应同时设置 `compute_scope = command_list` 与 `compute_full_write = 1` 以池化复用：

```ini
[ResourceSkinnedOut]
type = RWStructuredBuffer
stride = 40
array = 12345
compute_scope = command_list
compute_full_write = 1

[TextureOverridePreSkinBody]
hash = 12345678
cs_hash = 0123456789abcdef
; 可选：按实际骨骼矩阵数精确过滤（填正整数，例如 64）
match_cs_bone_count = 64
cs_palette_srv_slot = 2
cs_preskin_palette_resource = ResourceNativePalette
cs_preskin_output_resource = ResourceSkinnedOut
cs_preskin_command_list = CommandListRunSkinCS
; 注意：默认保留游戏原生 Dispatch，切勿随意添加 handling = skip，
; 否则开启 DXR 光追时 BLAS 读到未初始化原 UAV 可能导致显著 GPU 掉帧。

[TextureOverrideBodyDraw]
hash = 87654321
match_first_index = 0
match_index_count = 3000
match_preskin_output = ResourceSkinnedOut
handling = skip
ib = ResourceIndices
vb0 = ResourceSkinnedOut
drawindexed = 3000, 0, 0
```

## 2D UI 贴图包（静态零开销 vs 动态条件）

- **纯静态全局 UI 包**（仅包含无条件 `this = Resource...`）：在 `descriptor_native_palette_views = 1` 下无需编写 `[ShaderRegex]`，运行时会在异步读回得到贴图哈希后自动补写 CPU SRV 描述符，实现零开销替换。
- **动态条件 UI 包**（带热键开关、`[Present]` 状态机或依赖 3D 角色在场状态）：配合 `[ShaderRegex]` 对 UI 像素着色器调用 `CheckTextureOverride = ps-t0`，并用**被动在场探针**（仅写变量、不改几何或贴图槽的 `[TextureOverride*]`）感知角色是否在场，避免与同角色的 3D 皮肤 Mod 冲突：

```ini
[TextureOverrideCharPresenceProbe]
hash = 87654321
match_first_index = 0
match_index_count = 3000
$char_active = 1
```

## 形态键（ShapeKeys）原地变形与 `RWTexture2D` 烘焙缓存

形态键可在录制期复制基缓冲供计算着色器原地累加变形量，再回存给后续蒙皮/绘制使用：

```ini
[CommandListApplyShapeKeys]
cs-u0 = copy ResourceBasePosition
run = CustomShaderShapeKeyDelta
ResourceMorphedPosition = copy cs-u0
```

对依赖 `IniParams` 滑块/调色盘的 2D 烘焙贴图（`RWTexture2D`），建议配置 `cache_on_iniparams`（指定实际使用的寄存器区间），仅当参数或输入贴图变化时重新派发 GPU 烘焙：

```ini
[CustomShaderBakeHsl]
cs = bake_hsl.hlsl
cache_on_iniparams = 88-95
cs-t0 = ResourceBaseDiffuse
cs-u0 = ResourceBakedDiffuse
dispatch = 128, 128, 1
```

## 局部槽位恢复与共享 `namespace` 材质路由

在同一套 Draw 中仅对部分子分段覆写额外贴图槽（如 `ps-t7` 反射贴图）时，应在条件分支前顶层刷入公共材质，并在局部覆写后恢复原始槽位，避免污染后续子分段：

```ini
; 在顶层先刷入基础材质路由（如共享 namespace 的 CommandList）
run = CommandList\Common\SetTextures
drawindexed = 1200, 0, 0

if $enable_extra_spec == 1
    ResourceOriginalT7 = ref ps-t7
    ps-t7 = ResourceCustomSpec
    drawindexed = 600, 1200, 0
    ps-t7 = ref ResourceOriginalT7
endif
```

## Tag-Only PreSkin 身份守卫与 `match_preskin_output`

无需替换骨骼蒙皮、仅需防止元数据哈希串模时，省略 `cs_preskin_command_list` 仅保留 `cs_preskin_output_resource`，即可零开销向对应 `vb0` 注入身份标签供绘制段校验：

```ini
[TextureOverridePreSkinTag]
hash = 12345678
cs_hash = 0123456789abcdef
cs_preskin_output_resource = ResourceCharIdentity

[TextureOverrideCharDraw]
hash = 87654321
match_first_index = 0
match_index_count = 3000
match_preskin_output = ResourceCharIdentity
ps-t3 = ResourceCustomDiffuse
```

## `PB_DXIL_INLINE_V2` 多阶段内联嫁接与 `ps_aux_slots`

通过 `scope = caller` 配合 `ps_epilogue` 和 `ps_aux_slots` 将最多 16 个实时 `ps-t<M>` 槽位动态转发至 `t0`–`t15, space120`（未绑定或 `null` 自动回退 1×1 `(0,0,0,0)`）：

```ini
[CustomShaderInlineToon]
scope = caller
ps_epilogue = pb_inline_main.dxilp
ps_aux_slots = 72, 73, 76
drawindexed = from_caller
```

## 持久 2D `RWTexture2D` 烘焙缓存（`cache_on_iniparams = auto`）

对依赖 `IniParams` 的持久 `RWTexture2D` 贴图烘焙（包括 PreSkin 内非 `recording` 的持久 2D UAV），设置 `cache_on_iniparams = auto` 可在参数与输入世代未变化时跳过重复 GPU 派发：

```ini
[ResourceBaked2D]
type = RWTexture2D
width = 256
height = 256
format = R8G8B8A8_UNORM

[CustomShaderBake2D]
cs = bake_2d.hlsl
cache_on_iniparams = auto
cs-t0 = ResourceBaseTex
cs-u0 = ResourceBaked2D
dispatch = 32, 32, 1
```
