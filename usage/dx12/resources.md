# 资源与引用

## 命名资源的匹配格式

`match_format` 在资源分配前即可读取。其值独立于文件或视图实际使用的 `format`。可填 DXGI 格式名、带 `DXGI_FORMAT_` 前缀的格式名或十进制编号。`UNKNOWN` 返回 0。省略或填入无法识别的格式返回 -1。`original_format` 是旧键，同一节内 `match_format` 首项优先，空值或无效值也会覆盖旧键。

```ini
[ResourcePaint]
filename = paint.dds
match_format = R16_UINT

[ResourceSaved]
[CommandListSavePaint]
ResourceSaved = ref ResourcePaint
if ResourceSaved->getmatchformat == DXGI_FORMAT_R16_UINT
    ResourceSaved = null
endif
```

`->originalformat` 与 `->getmatchformat` 读取同一值。成功的命名资源引用、复制与物理槽引用会传递所选资源当时的匹配格式。目标置空或复制失败会保留原值，成功捕获管线绑定则将目标值设为 -1。重载会按新 INI 重新初始化。直接读取 `ps-t0->getmatchformat` 等管线槽得到 -1。未声明的资源名会使表达式无效。

## 文件资源

```ini
[ResourceIndices]
type = Buffer
format = R32_UINT
filename = mesh.ib

[ResourceVertices]
type = Buffer
stride = 32
filename = mesh.buf

[ResourceDiffuse]
filename = diffuse.dds
```

文件相对声明它的 INI 查找。索引位宽、顶点步长必须与文件一致。

| 选项 | 用途 |
| --- | --- |
| `type` | 资源类型说明，如 `Buffer`、`RWBuffer`、`StructuredBuffer`、`RWStructuredBuffer`、`AppendStructuredBuffer`、`ConsumeStructuredBuffer`、`ByteAddressBuffer`、`RWByteAddressBuffer`、`Texture1D`、`RWTexture1D`、`Texture2D`、`Texture2DArray`、`RWTexture2D`、`RWTexture2DArray`、`Texture3D`、`RWTexture3D` |
| `mode` | 设为 `mode = uav` 且不设 `filename`/`data`/`compute_scope` 时，配合空 `type`、`Texture`、`Texture1D`/`Texture2D`/`Texture2DArray`/`Texture3D` 创建可跨帧持久化的可写纹理 UAV（详见[跨命令列表使用可写纹理](./custom-shaders#跨命令列表使用可写纹理)） |
| `filename` 或 `file` | 初始数据路径 |
| `color_space` | 文件纹理的 RGB 取样方式。可填 `sRGB` 或 `Linear`，忽略大小写。省略时按文件判断 |
| `format` | DXGI 格式名或十进制编号，例如 `R32G32_FLOAT`、`DXGI_FORMAT_R32G32_FLOAT` 或 `16`。名称忽略大小写。`->format` 可读取声明的具体格式 |
| `match_format`、`original_format` | 资源匹配格式声明，供 `->getmatchformat` / `->originalformat` 读取；同节内 `match_format` 优先于旧键 `original_format` |
| `match_dhash`、`original_dhash`、`match_confidence` | 64 位十六进制感知哈希与匹配置信度阈值（`match_confidence` 钳位到 `[0, 1]`，无效或缺失时回退 `0.75`）。在 `[Resource*]` 中只在缺少 `match_dhash` 时读取 `original_dhash`。首条 `match_dhash` 为空或无效时不设置哈希，显式 `0` 是有效值 |
| `data` | 内联初始数据。支持十六进制字节、带格式的数值和双引号文本 |
| `stride` | 缓冲区步长，以字节计，支持静态整数表达式 |
| `byte_width` | 缓冲区的创建大小，以字节计，支持静态整数表达式 |
| `bind_flags` | 声明资源绑定标志（如 `render_target`、`depth_stencil`、`shader_resource`、`unordered_access`、`vertex_buffer`、`index_buffer`、`constant_buffer`、`stream_output`）；对所有缓冲区变体控制是否允许 UAV 写入与清除，对纹理及 `copy_desc` 控制是否允许创建 RTV/DSV/UAV |
| `misc_flags` | 声明资源杂项标志（如 `buffer_allow_raw_views`、`texturecube`、`generate_mips`、`buffer_structured`、`drawindirect_args` 等）；包含 `buffer_allow_raw_views` 时启用原始 `R32_TYPELESS` 缓冲视图 |
| `compute_scope` | 可写计算缓冲的作用域：`recording` 或 `command_list`（录制期单列表局部可写缓冲，用于蒙皮输出、门控参数或间接绘制参数） |
| `compute_full_write` | 设为 `1` 时表示计算着色器完整覆写该缓冲，可省略初次读取前置同步假设 |
| `max_copies_per_frame` | 限制单帧内向该命名资源赋值的最大次数（`0` 或省略为不限） |
| `alias_scope` | 设为 `draw` 时将该资源的 `ref` / `copy` 别名作用域限定在当前单次 Draw/Dispatch 执行期内，无锁隔离并发录制线程（省略时为全局作用域） |
| `width`、`height`、`depth` | 纹理宽、高、三维深度（`Texture3D`/`RWTexture3D`）声明值；`width` 亦可用作缓冲区字节数 |
| `width_multiply`、`height_multiply` | 纹理宽高缩放倍率（用于 `copy_desc` 与自定义纹理创建，例如 `0.5` 将源纹理尺寸减半并向上保护至至少 1 像素） |
| `msaa`、`msaa_quality` | 二维纹理多重采样数与质量等级（用于自定义 RTV/DSV 及 `copy_desc` 创建） |
| `array` 或 `array_size` | 数组大小配置，表达式可通过 `->array` 读取；配合 `RWTexture2D` / `mode = uav` 且 `> 1` 时创建二维纹理数组 |
| `mips` | 设置 `->mips` 的声明值或用于 `copy_desc` / 自定义纹理创建。文件纹理仍使用文件自带的 mip 链 |

省略 `bind_flags` 或所有标志都无法识别时，计算着色器按绑定需求创建 UAV，`clear` 只接受 `RW` 类型。只要有一个可识别的标志，就按声明判断这两种写入是否允许。包含 `unordered_access` 时允许写入，单独填写 `shader_resource` 会禁止写入，即使声明为 `RWBuffer`。别名按实际引用的缓冲区判断，`compute_scope = recording` 也遵循此规则。

多个标志用空格分隔，名称忽略大小写。同一节取首个非空值，超过 259 个 UTF-16 代码单元时会告警并截断。`bind_flags` 只识别短名称。`0`、`128`、`0x80` 和 `D3D11_BIND_UNORDERED_ACCESS` 均属未知标志。未知标志会逐个告警，其他标志仍然生效。例如 `bind_flags = shader_resource unknown unordered_access` 仍允许写入。DX12 这里只检查 UAV 权限，其他标志不会改变读取或其他绑定，也不会验证整组标志能否用于 DX11 资源创建。

`ref` 指向的实际缓冲区决定能否写入。`copy` 和 `copy recording` 得到的缓冲区快照仍然只读，目标声明中的 `unordered_access` 不会把快照转换为可写缓冲区；重复尺寸的缓冲 `copy` 快照会在跨帧缓冲池中复用，避免大顶点数模型每帧重新分配 GPU 缓冲（`copy_desc` 仍按需建立清空副本）。静态文件与内联数据模型缓冲（如高顶点数 VB/IB/Blend/ShapeKey 缓冲）通过专用上传通道拷入显存 `DEFAULT` 堆，并在 GPU 上传完成后释放临时 `UPLOAD` 暂存缓冲（64 KiB 及以下缓冲保留轻量 CPU 镜像供常量/间接参数读取；在支持 `D3D12_HEAP_TYPE_GPU_UPLOAD` 的显卡上，多个未填充的小型只读 `.ib` 静态索引缓冲（`<= 256 KiB`、`R16_UINT`/`R32_UINT`）会自动共享按需放置的 `GPU_UPLOAD` 页，免去二次暂存拷贝并在不支持或资源受限时回退原路径）。通用 `[Pool*]` 可按任意缓冲区或纹理模板创建每槽资源并支持 `ref`/`copy`/`copy_desc`。

缓冲区优先使用 `byte_width`，即使 `width` 写在它后面。两个键都只读取各自第一个非空值，表达式在加载和重载时求值。`byte_width` 省略、为 `-1` 或表达式无效时，使用非负的 `width`。无效表达式会产生警告。

`byte_width = 0` 会让创建失败，即使同时填了正数 `width`。小于 `-1` 的整数（例如 `byte_width = -2`）会产生警告并按零处理，创建同样失败。

没有指定字节数时，`array` 表示元素数，乘以 `stride` 得到总字节数。省略步长时使用 `format` 的单元素大小。字节数和元素数都省略时，缓冲区与初始数据等长。`byte_width`、`array` 或 `stride` 取 `-1` 相当于省略该项。最终大小为零或元素数乘步长超过 4,294,967,295 字节时，缓冲区创建失败。

对于既无步长又无格式的 `StructuredBuffer` 及其可写变体，整份初始数据视为一个结构。如果文件包含多个结构，请显式填写单个结构的 `stride`。结构步长必须是 4 的倍数且最多 2048 字节，总长度必须能容纳整数个结构。普通 `Buffer` 可以保留最后一个完整元素之后的剩余字节。

数值初始数据在 `data` 的行首指定分量格式，后面用空格分隔数值。支持 DX11 初始数据使用的 32 位 FLOAT、8/16/32 位 UINT 和 SINT、8/16 位 UNORM 和 SNORM 及其多分量格式。例如 `data = R32G32_FLOAT 1 2 3 4` 写入四个 float。行首格式只决定初始数据的编码，缓冲区的视图仍使用资源段的 `format` 或 `stride`。数值前的 `0x` 可提供原始位模式，如 `R32_FLOAT 0x80000000` 写入负零。归一化值会先限制到有效范围，NaN 写作零。无效数值会跳过，整行没有有效分量或格式不受支持时资源加载失败。

省略行首格式时，DX12 优先读取十六进制字节。字节串可在开头加一个 `0x`，移除空白后每两位十六进制数字表示一个字节。例如在 `format = R32_UINT` 下，`data = 11 22 33 44` 写入四个字节。要写入四个 32 位整数，可显式写 `data = R32_UINT 11 22 33 44`。

如果整行无法读作字节串，DX12 按资源段的 `format` 读取数值。指定 `format` 时，正负号属于数值。例如 `format = R32_FLOAT` 配合 `data = -1` 写入 `00 00 80 BF`，`data = +1.5 -2` 写入两个浮点数。旧配置若想保留单字节 `FF`，可直接写 `data = FF`。

`data = "Ab c"` 写入四个字节 `41 62 20 63`。首尾双引号之间的大小写、空格和反斜杠按原样保留，末尾没有附加的零字节。省略 `format` 时，缓冲区使用 `R8_UINT` 视图，也可显式指定 `R8_UINT` 或 `R8_SINT`。与 DX11 相同，非 ASCII 文本只保留每个 UTF-16 码元的低 8 位。若着色器需要 UTF-8，请通过 `filename` 加载相应编码的文件。`data = ""` 提供零字节初始数据，可配合正数 `byte_width` 建立全零缓冲。

例如，下面的资源有三个 32 位整数，GPU 读到的值依次是 1、2、0。将 `byte_width = 4` 加入资源段后，重载时只保留第一个整数。文件缓冲也按同样规则截取前缀或在末尾补零。

```ini
[ResourceWeights]
type = Buffer
format = R32_UINT
array = 3
data = 01 00 00 00 02 00 00 00
```

DDS 默认采用文件格式。对同时提供线性和 sRGB 视图的格式，例如 RGBA8、BGRA8、BC1 和 BC7，可以用 `color_space` 覆盖。R32_UINT 等只有一种取样方式的格式保留原类型。对宽高超过 4096 像素且包含多级 mip 链的非数组 `Texture2D` DDS 文件（例如 8K 贴图），加载器会自动跳过超出 4096 像素的顶部 mip 级以显著降低显存占用；单级无 mip 链或数组/3D 纹理保持原尺寸加载。

此外，DX12 运行时会按三档显存水位与挂钟空闲时长对可回收的静态文件纹理及辅助 GPU 缓存池执行自动显存 LRU 回收：软上限按当前适配器 DXGI 显存预算的 45% 动态计算并钳位在 2.5 GiB–6.5 GiB 之间；显存占用低于 70%（充裕档）时常态保留 20 分钟、超出软上限部分在空闲满 3600 帧且 5 分钟后温和回收；70%–78%（中度档）或预算未知时对超软上限部分按 3600 帧且 60 秒回收；达到 78% 时按 1200 帧且 20 秒回收至水位线以下；仅达到 86% 紧急阈值时启用 300 帧快速淘汰，同时保护仍被静态替换描述符或活跃 `<captured>` 别名引用的资源；被淘汰的文件纹理在下次绑定时自动按需重新加载。

PNG 默认读取 sRGB 标记或值为 45455 的 gAMA 块。其他 WIC 图像读取 Windows 提供的颜色空间元数据。缺少可识别标记时使用线性取样。在 `[System]` 中启用 `force_detect_color_space = 1` 后，加载器还会在第一个 IDAT 之前查找 PNG 的 sRGB 块。资源段显式填写的 `color_space` 优先。Alpha 始终按线性值读取。

例如，颜色贴图可以指定 `color_space = sRGB`，数值贴图可以指定 `color_space = Linear`。文件中取值为 128 的 8 位 RGB 分量分别会读成约 0.216 和 0.502。替换游戏纹理时同样使用文件资源选定的颜色空间。填入无法识别的值会产生配置警告，并回到自动判断。按 F10 重载后，新录制的命令使用更新后的设置。

DDS 维度、格式和数组类型还需满足 DX12 加载器与目标视图要求。

## `[Filter*]` 感知哈希匹配与贴图快照

DX12 已接入与 DX11 一致的 64 位 GPU 感知哈希（dHash）计算着色器（含纯色 RGBA 16 位温度计回退、`[Rendering] dhash_mip_size` 与 `dhash_allow_rehash`）、`[Filter*]` 过滤段、`ps-t[FilterName]` / `ps->MatchTextures(...)` 与初始贴图快照恢复：

```ini
[FilterAlbedo]
match_dhash = FFFFFFFFFFFFFFFF
match_format = R8G8B8A8_UNORM
match_confidence = 0.9

[ShaderOverrideChar]
hash = 0123456789abcdef
run = SnapshotInitialTextures
ps-t[FilterAlbedo] = ResourceNewAlbedo
ps->MatchTextures(ResourceRefTex) = ResourceAltAlbedo
run = RestoreOriginalTextures
```

- **`[Filter*]` 字段**：支持 `match_dhash` / `original_dhash`（64 位十六进制）、`match_format` / `original_format`（省略时默认任意格式）、`match_confidence`（钳位到 `[0, 1]`，默认 `0.75`，允许的最大汉明距离为 `floor((1 - confidence) * 64)`）。
- **代理重定向**：命令列表（含 `[Constants]`）支持 `FilterA = [ref|reference] FilterB` 与 `FilterA = null`，绑定时展平到根过滤器并自动拒绝自环/间接环；空过滤器的 `@FilterEmpty` 返回 `0`。
- **匹配与竞争**：`ps-t[FilterName] = <rhs>` 与 `ps->MatchTextures(Resource|Pool[i]) = <rhs>`（支持 `Resource*`、`Pool[i]`、`null`、`unless_null` 与槽来源）会自动快照当前像素着色器声明的所有 `ps-t` 槽，仅在匹配格式且汉明距离 `<= limit` 时替换最佳匹配槽；同一绘制内多个规则命中同一槽位时，汉明距离更小者胜出，较差候选不会覆写已命中的更佳替换。
- **贴图快照与恢复**：
  - `run = SnapshotInitialTextures` / `SnapshotOriginalTextures`（默认 `pre`）在同一次绘制中是幂等的，重复调用不会用已替换贴图覆盖初始快照。
  - `run = RestoreInitialTextures`（默认 `pre`）立即把所有像素着色器声明槽恢复到快照状态并重置竞争距离。
  - 裸 `run = RestoreOriginalTextures` 默认落在 `post` 阶段（与 DX11 一致，可用显式 `pre run = RestoreOriginalTextures` 覆盖），在绘制完成后恢复快照状态。

## 资源别名

```ini
[ResourceSelected]
[ResourceVariantA]
filename = variant_a.dds

[CommandListSelect]
ResourceSelected = ref ResourceVariantA
```

对于文件纹理和从图形槽捕获的纹理，`ref` 保存这一行执行时的视图。上例执行后，即使将 `ResourceVariantA` 改绑到另一张图或设为 `null`，`ResourceSelected` 仍能读取原图。游戏写入原纹理后，这个引用也能看到新内容。

缓冲区别名指向目标名称。`ResourceA = ref ResourceA` 保留当前引用或快照。`ResourceA = copy recording ResourceA` 重新复制当前内容，生成只读快照。

在绘制命令中，`copy`、省略 `copy` 的普通赋值和 `ref` 遇到已确认的空资源，都会清空目标原有的缓冲区别名或纹理视图。加上 `unless_null` 可以保留目标。显式写 `null` 始终清空目标，即使同时写了 `unless_null`。

```ini
[ResourceSelectedBuffer]
[ResourceValues]
type = Buffer
format = R32_UINT
data = 01000000

[ResourceEmpty]

[CommandListSelectBuffer]
ResourceSelectedBuffer = ref ResourceValues
; 空源加 unless_null 后保留对 ResourceValues 的引用
ResourceSelectedBuffer = copy ResourceEmpty unless_null
; 省略 unless_null 后清空别名
ResourceSelectedBuffer = copy ResourceEmpty
```

上例中的 `[ResourceEmpty]` 已声明，但没有内容。若把它声明为 `type = Buffer`、`format = R32_UINT`、`byte_width = 0`，它也是空源。执行 `ResourceSelected = copy ResourceEmpty` 会清空前例保存的纹理视图。声明了 `filename` 但文件缺失的纹理也按空源处理。

未设置复制次数上限时，若 `ResourceMissing` 既没有资源段，也没有可用的临时资源，`ref ResourceMissing` 和 `copy ResourceMissing` 都会保留已有缓冲区别名或纹理视图。若 `copy ResourceMissing` 未加 `unless_null`，同一命令列表内紧接着读取目标的 `->size` 会得到失败值 `-2`。复制尚未写入的录制缓冲区或与目标布局不兼容的非空缓冲区，也会保留原有缓冲区别名。请使用 `null` 明确解除引用。

用 `max_copies_per_frame` 限制同一帧内向一个命名资源赋值的次数。例如，下列配置每帧只允许一次非空来源的引用或复制，多处命令共用这个次数。

```ini
[ResourceSelected]
max_copies_per_frame = 1

[CommandListChoose]
ResourceSelected = ref ResourceFirst
ResourceSelected = ref ResourceSecond
```

第一次引用取得 `ResourceFirst` 后，本帧第二次引用保留原值。重复引用同一个非空来源也会用掉一次。值为 `0` 或省略时不限次数。运行到 `reset_per_frame_limits = ResourceSelected` 时立即恢复该资源的本帧额度。主交换链完成 Present 或重新加载配置后会获得新的额度。用 `clear` 写入可写缓冲区后，本帧仍可使用原有的赋值额度。来源为空时按下面的规则处理，也不会消耗次数。

`ResourceSelected = null` 清空名称，即使该资源段声明了文件也会保持为空。若要从可能为空的来源赋值，写 `ResourceSelected = ref ResourceOptional unless_null`，来源为空时会保留已有视图。直接写 `null unless_null` 仍然清空目标。

对于只在单次 Draw/Dispatch 命令列表内部临时周转的别名资源（例如逐部件切换的临时 IB/VB/贴图引用），可在该 `[Resource*]` 段设置 `alias_scope = draw`：别名仅在本次命令执行栈内生效，不写入全局别名表，从而避免多线程录制命令列表之间的锁竞争与跨线程串扰。此外，由计算着色器写入的持久 UAV 缓冲区也可直接绑定到 `vb0`–`vb31` 或 `ib`，运行时会在绘制前后自动插入 `UNORDERED_ACCESS` 与顶点/索引读状态之间的转换屏障。

## 捕获当前纹理

```ini
[ResourceCaptured]

[CommandListCapture]
ResourceCaptured = ref ps-t0

[CustomShaderReadImage]
cs = read-image.hlsl
cs-t4 = ResourceCaptured
dispatch = 1, 1, 1
```

从绘制命令调用 `CommandListCapture`，保存像素着色器 `t0` 的游戏纹理视图。用 `ref vs-t0` 可捕获顶点着色器的槽。随后在计算覆盖中调用 `CustomShaderReadImage`，HLSL 从 `register(t4)` 读取同一资源。捕获保留视图格式、分量映射、mip 和数组切片，游戏后续写入的内容在队列同步后可见。

如果 `TextureOverride` 已在游戏创建 SRV 时把它替换为 Mod 文件，捕获得到实际绑定的替换图，保留替换视图的颜色空间。即使游戏把描述符复制到另一个堆再绑定，结果也相同。F10 后，游戏仍可绑定旧描述符。捕获该槽会取得旧图，等游戏重写描述符并再次捕获后，才会取得新图。

如果在同一次绘制的命令列表中先改绑槽，再捕获它，捕获使用赋值时选定的视图。下面的子列表将 `ResourceDiffuse` 保存为 `ResourceSaved`。示例先保存游戏槽，最后按名称恢复它。这种写法也适用于 DX11。

```ini
[CommandListSelectImage]
ResourceOriginal = ref ps-t3
ps-t3 = ResourceDiffuse
run = CommandListSaveImage
ps-t3 = ResourceOriginal

[CommandListSaveImage]
ResourceSaved = ref ps-t3

[ResourceSaved]
[ResourceOriginal]
```

此后改写源资源名称或别名，已保存的视图仍可绑定到独立 CS 的 `cs-tN`。目标名称原先指向别名时，成功捕获会覆盖这项引用。可选赋值 `ps-t3 = ResourceOptional unless_null` 找不到源时保留前一次绑定。对顶点着色器使用 `vs-tN`。在 `[TextureOverride]` 中也可以直接写这些指令。同一槽多次赋值时，捕获和显式绘制使用各自所在行的视图。继续执行原游戏绘制时使用最后一次生效的绑定。

在图形描述符表上，`ps-t3 = null` 会解绑纹理，后续着色器从该槽读取零。`ResourceSaved = ref ps-t3` 会把空引用保存到目标名称，覆盖此前保存的图像。若希望空槽保留原有目标，写 `ResourceSaved = ref ps-t3 unless_null`。绑定命名资源时，`ps-t3 = ResourceSaved unless_null` 会在源为空时保留当前槽。`ps-t3 = null unless_null` 的源是显式解绑指令，仍会解绑。恢复游戏纹理可使用上例中预先保存的 `ResourceOriginal`。在含自定义着色器元素的独立 `[Present]` 中，`ResourceSaved = ref ps-tN`（含可选 `unless_null`）也会直接从当前 Present 像素纹理槽保存/恢复视图而不退回游戏命令列表路径（动态槽表达式或未支持复制选项仍自动回退到录制路径）。

读取游戏管理的纹理时，代理需要在本次命令列表录制中观察到传统资源屏障，确认视图覆盖的每个子资源的状态。需要时会在派发前转换，并在派发后恢复。状态未知、仅观察到 `COMMON`、分离屏障尚未结束，或队列无法执行所需转换时，本次独立派发跳过。别名屏障、增强屏障和 F10 会使先前的状态记录失效。替换源是另一张已捕获的游戏纹理时，按那张纹理的状态检查。替换源是 Mod 文件时，代理会同步文件上传。重新捕获或 F10 后，已录制的派发仍持有当时的资源和视图。

## 复制缓冲的一段数据

在游戏绘制或派发的命令列表内，可以从命名缓冲的物理起点按字节选取一段数据，供同一次命令执行后续的 CustomShader 使用。下例把第二、第三个整数复制到新缓冲，绑定后 `Buffer<uint>` 读到 22 和 33。

```ini
[ResourceWords]
type = Buffer
format = R32_UINT
data = R32_UINT 11 22 33 44

[ResourceSlice]

[CommandListSelectWords]
ResourceSlice = copy ResourceWords->Region(4, 8)
cs-t7 = ResourceSlice
```

`Region(offset, length)` 的两项都可使用表达式。偏移须非负，长度至少为 1，两项均须有限且能用 32 位无符号数表示，小数向零截断。普通缓冲和 ByteAddressBuffer 可以从任意字节开始。结构化缓冲要求偏移和长度均为结构步长的整数倍。无效区域或缺少源时，目标保留上一次的内容。

目标缺省按请求长度和源分配总长中的较小值创建。若从指定偏移开始只剩一部分数据，只会复制可用前缀，其余字节的内容未定义。目标可以通过 `byte_width` 指定分配大小。可以复制命名上传缓冲、已知状态的 Mod 计算输出或同一执行中的完整缓冲副本。只捕获了原生绑定窗口的资源仍须按该窗口使用。

原生顶点槽 `vb0` 至 `vb31` 也可以直接作为区域源。例如，游戏将 `vb31` 绑定到一块缓冲的第 16 字节，视图长 32 字节时，`ResourceSlice = copy vb31->Region(4, 8)` 复制底层缓冲的第 4 至 11 字节（从 0 计数）。普通的 `ResourceSlice = copy vb31` 复制视图覆盖的第 16 至 47 字节。顶点视图的步长不限制区域的字节偏移。上传堆可直接读取。默认堆需要代理在当前录制及配置代际观察到已完成的传统屏障，确认缓冲处于顶点可读状态。空槽、状态未知或跟踪重新启用后尚未重新绑定的槽会保留目标原值。

游戏绑定的 16 位或 32 位索引缓冲支持 `ResourceSlice = copy ib->Region(4, 8)`。偏移从底层分配的第 0 字节起算，即使绑定视图从第 16 字节开始，仍复制第 4 至 11 字节。目标未指定格式或步长时沿用 `R16_UINT` 或 `R32_UINT`，上例分别产生 4 个或 2 个索引。要逐字节读取非对齐区间，可将目标设为 `format = R8_UINT`。默认堆要求已观察到索引可读状态，复制后恢复原状态。空绑定、无效区域、未知状态，或视图地址范围同时覆盖多个仍存活的放置缓冲时，目标保留原值。

### 通用复制选项与零拷贝 `ref ...->Region`

资源赋值与管线槽绑定支持顺序无关的复制/绑定修饰选项：

- **`copy_desc` / `copy_description`**：仅按源纹理或源缓冲的描述符创建全零新资源（不复制像素或字节），并叠加目标 `[Resource*]` 的 `width`/`height`/`depth`/`width_multiply`/`height_multiply`/`mips`/`array`/`format`/`msaa`/`msaa_quality`/`bind_flags`/`misc_flags` 覆写。例如 `ResourceHalfRt = copy_desc o0` 配合 `width_multiply = 0.5`、`height_multiply = 0.5`、`bind_flags = render_target shader_resource` 会创建半分辨率 RT 供离屏渲染；同一命名资源支持按 `(宽, 高, 格式, 采样数, 标志)` 缓存最多 6 个多分辨率 RT/DSV 变体池，在同帧高低分辨率通道间切换时零重建复用（显式置 `null` 或 `no_view_cache` 时释放全部变体）。
- **`set_viewport`**：在绑定 `o0`–`o7`、`oD` 或图形 SRV 时（如 `o0 = ref ResourceHalfRt set_viewport`），同步将视口设为该纹理的 `(0, 0, width, height, 0, 1)`，绘制结束后自动恢复调用方原视口。
- **`raw`**：以 `R32_TYPELESS` + `RAW` 标志（4 字节步长）建立 `ByteAddressBuffer` / `RWByteAddressBuffer` 视图，也可直接在 `[Resource*]` 上声明 `type = [RW]ByteAddressBuffer` 或 `misc_flags = buffer_allow_raw_views`。
- **`no_view_cache`**：绑定或赋值前失效目标命名资源的已缓存 SRV/UAV/RTV/DSV 视图。
- **`reuse_unchanged`**：遵循 DX11 规则，仅可用于完整 `oD` 向命名 `Resource*` 的 `copy`（可搭配 `unless_null`）；当深度目标未被后续绘制或未跳过的 `ClearDepthStencilView` 修改且快照仍驻留时直接复用，跳过重复 GPU 拷贝。
- **`mono`**：单眼渲染下接受并作为空操作处理。
- **零拷贝 `ref ...->Region(offset, length)`**：可直接对命名资源或当前 `ib`/`vbN`/`soN`/`*-cbN`/`*-tN`/`*-uN` 建立零拷贝子区域引用，赋给 `Resource*`、`vbN`、`ib`、`*-cbN`、`*-tN` 或可写 `cs-uN`：
  - 绑定到 `*-cbN`（含图形描述符表 CBV、图形根 CBV 与计算 CBV）时遵循 DX11 规则要求 `offset` 与 `length` 均为 256 字节整数倍，否则忽略。
  - 对声明为 RW 的命名缓冲执行 `ResourceSub = ref ResourceBigUav->Region(16, 16)` 并绑定到 `cs-u0` 时，计算着色器的写入直接落入父缓冲对应字节偏移处，不产生拷贝。

## 在同一条命令列表中共享缓冲区副本

用 `ResourceSnapshot = copy recording ResourceResult` 复制命名缓冲区。GPU 会在当前命令列表中保存复制时的内容，供同一条列表内后续的绘制或派发命令读取。再次复制到同名目标后，后续调用使用新的副本。`unless_null` 在源资源不可用时保留原副本。

`ResourceIndices = sample ib typed` 将当前索引绘制的原生索引范围作为无符号整数 SRV 提供给计算着色器。着色器用 `Buffer<uint>` 读取，直接借用原生缓冲时保留 `R16_UINT` 或 `R32_UINT` 格式。通过 GPU 取样时每个索引展开为 32 位无符号整数。使用 `sample ib` 时仍按 `ByteAddressBuffer` 的约定读取。

## 按索引保存纹理引用

`[Pool…]` 可以声明一组循环使用的纹理槽，也可配置 `pool_variable_default_value`（默认 `0`）保存每槽浮点变量，通过 `store = $Pool名称[索引], ...` 写入并在表达式中用 `$Pool名称[索引]` 读取（F10 重载自动重置为默认值）。下例把红色纹理放入槽 1，再通过普通命名资源让着色器读取它。用 `ref` 首次读取尚未赋值的槽时，会从该池声明的文件加载纹理。只查询池容量或匹配格式时不会加载文件。

```ini
[PoolPaint]
pool_size = 2
pool_index_type = ring
filename = default.dds
color_space = linear

[ResourceRed]
filename = red.dds

[ResourceSelected]

[CommandListPaint]
local $i = -1.9
PoolPaint[$i] = ref ResourceRed
$i = 3
ResourceSelected = ref PoolPaint[$i]
ps-t3 = ResourceSelected
```

Ring 索引每次执行时求值，先向零截断，再按池大小循环。两槽池中的 `-1.9` 和 `3` 都选中槽 1。省略 `pool_size` 时默认一个槽，省略 `pool_index_type` 时默认 Ring。可在后续命令列表读取已写入的槽。之后重新绑定源名称时，槽仍保留赋值当时的视图。

`PoolPaint[1] = null` 会清空该槽，直到再次赋值。即使写成 `null unless_null`，显式清空也会执行。`ResourceSelected = ref PoolPaint[1] unless_null` 只会在源槽有纹理时替换目标。`ref` 和 `unless_null` 可以放在资源名或池元素前后。Ring 的非有限索引用在目的端时保留已有内容，用在源端时按空源处理。

F10 重新加载池声明，后续录制从新的模板开始读取。已经录制的命令仍持有当时绑定的纹理。除文件纹理外，`[Pool*]` 亦支持任意缓冲区、RW 缓冲、RT/DSV/UAV 纹理等通用资源模板，支持超时淘汰、空间索引、变量池持久化、整池代理与按槽 `max_copies_per_frame`（见下方对应小节）。

按键与独立 `[Present]` 也能读写同一组槽。例如，在上述配置中加入以下按键，按住 Q 时把红色写入槽 1，松开时清空。Present 在当前阶段使用自己的局部变量选取槽，再把当时的视图交给 `CustomShaderShow` 绘制。

```ini
[KeyPaint]
key = Q
type = hold
run = CommandListChoosePaint

[CommandListChoosePaint]
local $i = -1.9
PoolPaint[$i] = ref ResourceRed
post PoolPaint[1] = null

[Present]
local $i = 3
ResourceSelected = ref PoolPaint[$i]
post run = CustomShaderShow
```

`CustomShaderShow` 的像素着色器可通过 `ps-t3 = ResourceSelected` 读取选中的纹理。后续阶段重新绑定或清空池槽时，已经保存到 `ResourceSelected` 的视图仍然有效。

### 在命令中读取池容量

`PoolPaint->Size`、`#PoolPaint` 和不带下标的 `PoolPaint->Index` 都返回池声明的槽位数。Static、Ring、FIFO 文件纹理池在第一次写入前即可查询。查询不会加载模板纹理、占用槽位或改变 FIFO 的淘汰顺序。F10 重载后，命令读取新配置的容量。

```ini
[Constants]
global $slots = 0
$slots = PoolPaint->Size

[PoolPaint]
pool_size = 8

[Present]
if #PoolPaint > 4
  run = CommandListLargePool
endif
```

包含文件内的命令优先读取当前命名空间的同名池，然后查找全局池。也可以用 `#Pool\Mod Name.ini\Paint` 指定命名空间。`[Constants]` 应先声明变量，再用赋值命令读取容量。Key 或 Preset 触发的命令列表也可使用此查询。`condition=`、包含文件条件、`pool_size=` 等静态配置字段只接受各自允许的操作数。

池容量由 `pool_size` 决定。纹理的 `width`、`height`、`mips` 和数组层数 `array` 或 `array_size` 都不会改变槽位数。

### 查询物理槽号

`#PoolPaint[$id]` 和 `PoolPaint[$id]->Index` 返回从 0 开始的物理槽号。查询不会加载纹理。槽号 0 有效，判断是否选中槽位可用 `>= 0`。DX11 的 `PoolPaint[$id]->Size` 查询元素的资源字节数，DX12 尚未支持。

```ini
[PoolPaint]
pool_size = 3
pool_index_type = ring

[Present]
local $id = -1.9
local $slot = #PoolPaint[$id]
```

上例先向零截断到 -1，再循环到槽 2。Ring 下标为 NaN 或无穷值时返回 -3。Static 只接受有限浮点数字面量。

FIFO 查询已登记的 UID 时返回其槽号，默认查询缺失 UID 时返回 -1。设置 `pool_allocate_slot_on_missing = 1` 后，缺失 UID 会占用下一槽，池满时会淘汰旧 UID。清空槽内容会保留 UID 对应关系，F10 重载时重新建立映射。

### 查询池中纹理的匹配格式

`PoolPaint[$i]->getmatchformat` 和 `PoolPaint[$i]->originalformat` 读取相同的匹配格式。未写入的槽沿用池声明。成功引用纹理后，槽会记住来源当时的匹配格式。单槽或整池置空保留该值，F10 重载后重新读取池声明。

池段会跳过空的 `match_format`，采用第一个非空值。没有非空值时回退到 `original_format`。两项都省略时返回 -1。非空但无法识别的格式也返回 -1，并阻止回退。显式填写 `UNKNOWN` 返回 0。

```ini
[PoolPaint]
pool_size = 2
filename = paint.dds
match_format = R16_UINT

[ResourceSelected]

[Present]
local $i = -1
if PoolPaint[$i]->getmatchformat == DXGI_FORMAT_R16_UINT
  ResourceSelected = ref PoolPaint[$i]
endif
```

上例先读取槽 1 的匹配格式，条件满足后才加载 `paint.dds`。文件实际使用的格式可以与 `match_format` 不同。命名资源支持的 `->width`、`->height`、`->mips`、`->array` 和 `->format` 目前不能直接用于池下标。把这些查询写在赋值右侧时，目标变量保留原值。

下标与单槽引用遵循相同规则。Ring 遇到无穷值或 NaN 时返回 -1。Static 只接受有限浮点数字面量。FIFO 查询缺失 UID 时默认返回模板的匹配格式，已有 UID 不受影响。设置 `pool_allocate_slot_on_missing = 1` 后，查询也会占用下一槽并读取该槽之前的匹配格式。

### 使用固定索引的 Static 池

`pool_index_type = static` 在加载 INI 时确定每次引用的槽位，适合命令始终使用同一槽的文件纹理。方括号内填写有限浮点数字面量。下例中的 `-1.9` 向零截断为 `-1`，在两个槽中循环到槽 1，所以读回的是刚写入的红色纹理。

```ini
[PoolFixed]
pool_index_type = static
pool_size = 2
filename = default.dds

[CommandListFixed]
PoolFixed[1] = ref ResourceRed
ResourceSelected = ref PoolFixed[-1.9]
```

变量、算术表达式、NaN 和无穷值会使整条 Static 引用命令失效。若目标索引无效，该命令也会跳过源池的读取。F10 会按新声明的池大小重新确定槽位。

### 按 UID 轮换的 FIFO 池

`pool_index_type = fifo` 适合按对象标识保存最近分配的纹理。写入新 UID 时依次占用下一槽。池满时淘汰最早获得槽的 UID。再次读取或更新已有 UID 都会沿用它的槽。UID 取索引表达式的 32 位浮点位型，因此 `0` 与 `-0` 各占一个键，`inf` 和 NaN 位型也可用作键。

```ini
[PoolObjectPaint]
pool_index_type = fifo
pool_size = 2
filename = default.dds

[CommandListObjectPaint]
PoolObjectPaint[11] = ref ResourceRed
PoolObjectPaint[22] = ref ResourceGreen
ResourceSaved = ref PoolObjectPaint[11]
PoolObjectPaint[33] = null
ResourceSelected = ref PoolObjectPaint[11]
```

示例中 `ResourceSaved` 保留红色。写入 UID 33 后，UID 11 已淘汰，`ResourceSelected` 读到 `default.dds`。缺失 UID 的普通读取使用池模板，保留现有映射。若设置 `pool_allocate_slot_on_missing = 1`，读取缺失 UID 也会占用下一槽，并读到该物理槽当前的纹理或空值。

显式向新 UID 写入 `null` 会分配并清空槽。使用 `unless_null` 读取空的命名源时会跳过整次赋值，保留下一次分配的位置。F10 会清除 UID 映射，已经录制的绘制和计算命令仍持有各自选定的纹理。

### 一次清空池中的纹理引用

`PoolPaint[*] = null` 清空池内已用作资源目标的槽。`null unless_null` 同样执行清空。已保存到普通命名资源或已录制进 GPU 命令的视图仍可使用。下面的 Ring 池操作会保留 `ResourceSaved` 的红色纹理，再从槽 0 读取时得到空视图。

```ini
[CommandListResetPaint]
PoolPaint[0] = ref ResourceRed
ResourceSaved = ref PoolPaint[0]
PoolPaint[*] = null
ResourceSelected = ref PoolPaint[0]
```

Ring 池中仅从模板读取的槽继续使用模板。FIFO 池保留已登记 UID 的槽号和下一次淘汰位置。已清空的 UID 读到空视图，未登记的 UID 仍遵循 `pool_allocate_slot_on_missing`。

Static 池会在解析写入命令时标记目标槽，即使该命令位于未执行的分支。第一次通配清空会清除标记槽中已经读入或写入的纹理。尚未加载的文件模板在首次读取时仍可取得。默认设置下，这次清空也会撤销目标标记。之后用固定索引重新写入的值可以通过 `PoolFixed[1] = null` 单独清空。若希望每次 `PoolFixed[*] = null` 都清空这些槽，请在池段设置 `pool_element_type_switch_reset = 0`。

### 成批引用文件纹理

`PoolPaint[*] = ref ResourcePaint` 会将当前纹理赋给所有物理槽，之后更改源名称的绑定不影响这些引用。对 FIFO 池执行此操作会保留 UID 的位置和淘汰顺序。读取尚未登记的 UID 仍遵循该池的缺失键设置。

```ini
[CommandListCopyPaint]
PoolPaint[*] = ref ResourceRed
PoolSaved[0:2] = ref PoolPaint[-1:1] unless_null
```

两个区间都包含首尾位置，长度必须相等。端点可使用变量和算术表达式，向零截断后按各池容量回绕。例如 `[-1:1]` 依次选中末槽、槽 0 和槽 1。非有限值、结束位置小于开始位置、跨越超过一圈和长度不同的区间都会跳过整条命令。`unless_null` 逐槽保留空源所对应的原目标。

同池区间单侧重叠时会按保留源数据的方向赋值；相同区间和从首尾两侧同时重叠的区间会跳过。批量引用与复制支持 `ref`、`copy` 与 `copy_desc`，双端区间可用于文件纹理池及通用缓冲区/纹理池之间的操作，整池清空使用 `PoolSaved[*] = null`。

### 通用资源池、变量池、空间索引、超时淘汰与整池代理

`[Pool*]` 除文件纹理外，支持声明任意缓冲区（`Buffer`、`StructuredBuffer`、`RWStructuredBuffer`、`RWByteAddressBuffer` 等，支持 `data = ...`）及 GPU 纹理（`Texture1D/2D/3D`、`bind_flags = render_target shader_resource` / `depth_stencil` / `unordered_access`、`mode = uav`）。池槽可直接绑定到 `vbN`/`ib`/`o0..o7`/`oD`/`so0..so3`/`*-cbN`/`*-tN`/`*-uN`，并可用于 `clear = PoolX[i] ...`、`store = $v, PoolX[i], idx` 及 `PoolA[a:b] = copy PoolB[c:d]`。

| 池配置项 | 默认值 | 说明 |
| --- | --- | --- |
| `pool_index_type` | `ring` | 支持 `ring`、`fifo`、`static`、`spatial`（4096×256×4096 环形空间网格） |
| `pool_spatial_radius` | `1` | `spatial` 模式在 120 FPS 下的切比雪夫复用半径（低于 1 时告警并钳位至 1；运行时按 `ceil(radius * frame_time * 120)` 随帧时间缩放，上限 2048） |
| `pool_lazy_initialization` | `1` | 设为 `0` 时在加载期预先登记全部物理槽资源与默认变量 |
| `pool_element_type_switch_reset` | `1` | 同槽在资源与变量之间切换时重置另一侧状态；设为 `0` 时允许同槽同时保留资源与变量（Mixed） |
| `pool_variable_default_value` | `0` | 变量池未写入或重置时的默认值 |
| `pool_persist_variables` | `0` | 仅 `ring` 池有效：设为 `1` 时通过 `d3dx_user.ini` 自动持久化 `$PoolName[0..N-1]` 并跨重载恢复（非 `ring` 池产生告警并忽略） |
| `pool_expiration_timeout_frames` / `pool_keep_alive_frames` | `-1`（无限） | 超过指定帧数未更新则淘汰对应槽位（FIFO/Spatial 同步释放键映射） |
| `pool_expiration_reset_elements` / `pool_reset_expired_elements` | `1` | 淘汰时是否同时重置该槽资源与变量至默认状态 |
| `pool_expiration_refresh_on_read` | `0` | 设为 `1` 时读取池槽或 `->LastFrame` 也刷新最后活跃帧号 |
| `pool_allocate_slot_on_missing` | `0` | `fifo`/`spatial` 池读取缺失键时是否分配新槽 |
| `max_copies_per_frame` | `0`（不限） | 为池中每个物理槽维护独立的单帧写入额度；可用 `reset_per_frame_limits = PoolName` 立即重置整池全部槽位额度 |

向缓冲池槽复制数据时，`ref`、`copy` 和 `copy_desc` 共用该槽的写入额度。额度用尽后，后续复制会保留该槽原有的引用。例如，额度为 2 时，连续两次成功的 `ref` 后再执行 `copy`，该槽仍指向第二次引用的资源。若非空缓冲已占用一次额度，随后因目标步长与源数据长度不兼容而复制失败，原引用也会保留，已用的额度不退还。

缓冲池默认按需初始化。在绘制命令中首次读取 `PoolData[0]->size` 或 `PoolData[0]->HashRegion(0, 16)` 时，可以直接使用该池声明的缓冲数据，无需先写入槽位。FIFO 或空间池设置 `pool_allocate_slot_on_missing = 0` 时，未命中的键读取池模板，不占用物理槽，`->LastFrame` 返回 `0`。

常用运行时语法：

- **变量池读写**：支持 `$PoolName[expr] = val`、`pre $PoolName[expr] = val`、`post $PoolName[expr] = val`、`store = $PoolName[expr], src, idx` 及在任意表达式中读取 `$PoolName[expr]`。
- **最后更新帧号**：`PoolName[expr]->LastFrame` 返回该槽最后活跃帧号；Ring 未写入或已淘汰返回 `-1`，FIFO/Spatial 缺失键且不分配时返回 `0`。
- **整池代理与元数据复制**　`[Constants]`、`[Present]` 及命令列表中的 `PoolA = PoolB` 等同于 `PoolA = ref PoolB`。代理转发全部读写与容量查询 `#PoolA`，成环引用会被拒绝。`PoolA = copy_desc PoolB` 复制池元配置并重置槽状态，整池不支持深复制 `copy`。`PoolA = null` 解除代理并重置自身，保留被代理目标的内容。

## 保存纹理副本

```ini
[ResourceSnapshot]

[CommandListSaveImageCopy]
ResourceSnapshot = copy ps-t3 unless_null

[CommandListUseCopy]
ps-t1 = ResourceSnapshot
```

在绘制命令中运行 `CommandListSaveImageCopy` 时，GPU 会复制当前像素着色器 `t3` 对应的整张纹理。游戏随后写入源纹理时，副本保留复制时的内容。也可以从 `vs-tN` 复制，或将副本绑定到独立计算着色器的 `cs-tN`。如果源是一个只展示部分 mip 或数组层的视图，副本仍包含完整资源。副本使用源视图的格式、全范围和默认分量映射。`ref` 适合需要保留原视图范围和分量映射的情况。

命名纹理也可以作为复制源。下面三行依次取得当前视图、复制像素并清空临时名称。游戏随后修改原纹理时，`ResourceSnapshot` 仍保留复制时的内容。

```ini
[CommandListKeepFrame]
ResourceSource = ref ps-t3
ResourceSnapshot = ResourceSource
ResourceSource = null
```

目标为命名纹理时，`ResourceSnapshot = ResourceSource` 等价于 `ResourceSnapshot = copy ResourceSource`。`ResourceSnapshot = ps-t3` 也会复制整张图。复制需要正在录制的直接命令列表，可以放在游戏的绘制覆盖中。独立 `[Present]` 和按键命令可以选择纹理引用，内容复制应放到绘制路径。

读取多重采样颜色纹理时，可在绘制覆盖中写 `ResourceSnapshot = resolve_msaa ps-t3`。也可从 `vs-tN` 或命名纹理读取。结果使用单采样，保留源图宽高和全部数组切片，即使源 SRV 只显示其中一层。设备须支持源视图格式的 MSAA 解析。单采样源、深度模板源或源切片状态不完整时保留原有目标。`unless_null` 可用于保留空源之前的结果。

使用游戏纹理时，代理须在当前直接命令列表上确认所有子资源的状态，再执行复制和恢复。活动原生 render pass、未完成的分离屏障或未知状态会使本次复制跳过，原有副本继续可用。当槽确实为空时，`unless_null` 保留旧副本，省略它会将目标设为空。在另一条队列上使用副本时，消费队列需要等待生成副本的 GPU 工作完成。

## 绑定

```ini
[TextureOverrideDiffuse]
hash = 12345678
this = ResourceDiffuse
```

替换为目标贴图 Hash。`this` 指命中的贴图；用 `ps-tN` 则是特定阶段槽，需核对当前根签名与描述符绑定。
