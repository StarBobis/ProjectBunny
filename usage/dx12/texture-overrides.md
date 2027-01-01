# TextureOverride 与模型替换

```ini
[TextureOverrideBody]
hash = 12345678
match_first_index = 0
match_index_count = 300
handling = skip
ib = ResourceIndices
vb0 = ResourceVertices
drawindexed = 300, 0, 0
```

这是替换片段：需要真实 Hash、文件资源、正确顶点布局和绘制范围。没有这些前提不能直接用于任意游戏。

## 匹配字段

| 字段 | 含义 |
| --- | --- |
| `hash` | 32 位资源 Hash |
| `match_vertex_count/match_index_count/match_instance_count` | 绘制数量 |
| `match_first_vertex/match_first_index/match_first_instance` | 绘制起点 |
| `match_width`、`match_height` | 按绑定纹理的资源宽度、高度筛选，单位为像素 |
| `match_depth` | 三维纹理第 0 级 mip 的深度 |
| `match_array` | 一维或二维纹理的数组层数，普通非数组纹理取 1，立方体的每个面计为一层 |
| `match_mips` | 一维、二维或三维纹理的完整 mip 级数，单级纹理取 1 |
| `match_type` | 只按资源类型筛选，可写 `Buffer`、`Texture1D`、`Texture2D` 或 `Texture3D` |
| `match_usage` | `default` 匹配 DEFAULT 堆中的纹理或缓冲；`immutable` 匹配 DEFAULT 堆只读资源（无 RT/DS/UAV 标志）；`dynamic` 匹配 UPLOAD / GPU_UPLOAD 堆缓冲；`staging` 匹配 READBACK 堆缓冲 |
| `match_cpu_access_flags` | 匹配指定用法下的 CPU 访问位：`default`/`immutable` 为 `0`，`dynamic` 为 `write`，`staging` 为 `read` |
| `match_bind_flags` | 支持全套 DX11 绑定标志掩码（`vertex_buffer`、`index_buffer`、`constant_buffer`、`shader_resource`、`stream_output`、`render_target`、`depth_stencil`、`unordered_access` 等），结合资源创建位（含 `DENY_SHADER_RESOURCE`）与当前绑定槽位推断 |
| `match_misc_flags` | 支持 DX11 杂项标志掩码（`texturecube`、`buffer_allow_raw_views`、`buffer_structured`、`shared`、`tiled` 等），结合当前视图与资源属性推断 |
| `match_byte_width` | 缓冲区的完整分配字节数，可用数值比较或 `res_width * res_height` 等表达式。支持描述符表、命名缓冲绑定、IA 顶点/索引缓冲以及 GPU 地址可解析的根描述符 |
| `match_stride` | 缓冲区元素步长（结构化 SRV/UAV 的 `StructureByteStride`、顶点缓冲的 `StrideInBytes` 或索引缓冲的 `2`/`4` 字节步长），支持数值比较表达式 |
| `match_uav_bytes` | UAV 缓冲区视图字节数，支持 `=`/`!`/`<`/`<=`/`>`/`>=` 数值比较表达式，可用于独立模糊 UAV 匹配或 PreSkin 计算输出匹配 |
| `match_msaa` | 二维纹理的每像素采样数，单采样为 1 |
| `match_msaa_quality` | 二维纹理创建时指定的多重采样质量索引，普通单采样为 0 |
| `match_format` | 原始纹理资源的 DXGI 格式，按相等匹配 |
| `match_priority` | 匹配优先级。加载或 F10 重载时按节内第一条非空设置求值，可引用已声明的变量，例如 `match_priority = $layer * 2`。表达式结果向零截断为整数，无效时告警并取默认值 0 |
| `filter_index` | 给命中的资源设置浮点值。加载或 F10 时可用静态表达式求值，例如 `filter_index = $material + 0.5` |
| `match_indexed_draw = 1` | 直接按 IB 哈希和精确的索引范围触发，无需着色器覆盖段 |

数值匹配支持比较形式。资源 Hash 匹配范围过宽时，先加 draw 条件，不用碰运气的目录排序解决。

使用 `match_indexed_draw` 时，需指定非零 `hash`、精确的 `match_first_index` 和非零的 `match_index_count`。可以额外限制实例数。若只需要替换贴图（例如仅写 `ps-tN = Resource...`），无需写 `handling = skip` 或显式 `drawindexed`，运行时会直接在保留原始绘制的前提下应用贴图、二维纹理数组（`Texture2DArray` 起始切片 0）或图形缓冲区 SRV（`Buffer` / `StructuredBuffer` / `ByteAddressBuffer`）替换；对异步读回完成后才出哈希的静态贴图（如 2D UI 贴图包），运行时会在哈希就绪后自动补写对应的 CPU SRV 描述符。着色器资源布局可用于选择贴图绑法。配合 `gpu_draw_gate` 时，贴图直绑准备失败会沿用游戏贴图，几何仍由 GPU 判定。

### 在命令列表中查询匹配

游戏绘制时，`$material = ps-t3` 读取当前像素着色器 t3 槽命中的 `filter_index`。只想判断是否匹配，可以写 `if ps-t3->tocandidate`。两种查询都考虑本次绘制的条件和着色器可见性，并且不会执行匹配段中的命令。

| 当前槽状态 | `ps-t3` | `ps-t3->tocandidate` |
| --- | --- | --- |
| 未绑定或重载后尚未重新观测到绑定 | `-0.0` | `0` |
| 已绑定，无匹配 | `+0.0` | `0` |
| 有匹配，所有段均省略索引或填入 `FLT_MAX` 对应数值 | `1` | `1` |
| 有匹配，至少一个段指定索引 | 选中的浮点值，包括正零或负零 | `1` |

绘制支持 VS、HS、DS、GS、PS，普通游戏 [Dispatch 支持 CS](./shaders#查询游戏-cs-的纹理覆盖)。可读取寄存器空间 0 中的固定槽 `t0` 到 `t127`。多个段同时命中时，先在有索引的资源描述匹配段中选择，找不到再查精确哈希匹配段。同组取 `match_priority` 最大的段，同优先级时，按包含命名空间的完整节名区分大小写排序，取最后一个。

`ps-t3 === -0.0` 可以检查符号位。如果配置中主动使用了负零索引，需要结合 `->tocandidate` 才能区分未绑定和匹配。按键和预设的条件、静态 INI 设置不能读取绑定。独立 Present 等缺少游戏绘制上下文的运行时命令读取索引得到 `NaN`，查询匹配得到 `0`。

### 按纹理尺寸或格式匹配

在着色器段对目标槽执行 `checktextureoverride`，然后在无 `hash` 的纹理段中填写尺寸条件。以下规则匹配宽高比为 2∶1 且高度至少 256 像素的二维纹理。宽高取自原始资源，选择其他 mip 的视图也使用同一组尺寸。

```ini
[ShaderOverrideBodyPixel]
hash = 0123456789abcdef
checktextureoverride = ps-t0

[TextureOverrideWideImage]
match_type = Texture2D
match_width = height * 2
match_height = >= 256
this = ResourceWideImage
```

把示例中的 shader hash、目标槽和资源名换成模组实际使用的值。资源描述字段均可单独使用，同段中的字段和 draw 条件须同时满足。有效的纹理格式及尺寸条件均排除缓冲。一维纹理可以匹配宽、数组层数、mip 级数及格式。仅需按类型筛选时，例如只想抓取该槽绑定的缓冲，在无哈希段中单写 `match_type = Buffer` 即可。对于 DEFAULT 堆上的 256 字节缓冲，即使 SRV 只绑定其中 16 字节，仍使用 `match_byte_width = 256`。对于根描述符，地址偏移到同一缓冲起点之后 32 字节时也按 256 字节匹配。位于较大堆中的缓冲同样使用自身创建时的字节数。根描述符的这项支持用于执行匹配段中的命令，`this` 视图替换仍要求描述符表里的 SRV。

例如，在二维数组纹理段中写 `match_array = 4` 和 `match_mips = 3`，可以命中四层、三级的底层资源，即使当前 SRV 只选择第 2 层的一个 mip。对三维纹理使用 `match_depth`。零级深度为 8 的纹理在当前 SRV 选择更小的 mip 时仍满足 `match_depth = 8`。字段须适用于底层资源类型；`match_depth = ! 4` 仅筛选深度不等于 4 的三维纹理，`match_array = ! 4` 则只筛选一维和二维纹理。

例如，一张以 `R8G8B8A8_TYPELESS` 创建的纹理，即使用 `R8G8B8A8_UNORM_SRGB` 视图读取，仍应写 `match_format = R8G8B8A8_TYPELESS`。格式名称不分大小写，可带 `DXGI_FORMAT_` 前缀，也可写十进制枚举值，如 `match_format = 27`。`UNKNOWN` 和 `0` 均为合法的精确格式值，普通有格式纹理及缓冲都不会命中。

无法识别的格式名称会产生配置警告，并按 DX11 行为忽略这一项。空的 `match_format =` 行会被跳过，单独一行不能建立匹配规则。若段中还写有 `match_width = 2`，宽度条件仍会筛选。若拼错的格式是唯一条件，这一段会命中所有可检查的默认堆纹理和缓冲。`draw_has_override` 在配置的 SRV 槽上使用相同的规则。

尺寸比较符支持 `=`、`!`、`<`、`<=`、`>` 和 `>=`，省略时取相等。右侧可写十进制整数，或写 `width`、`height`、`depth`、`array`、`res_width`、`res_height`。字段可以再乘另一个字段或整数，并除以整数，运算符与字段之间使用空格。除法取整数商。例如 `match_width = res_width / 2` 匹配主交换链半宽的纹理，主交换链首次 Present 后提供分辨率，成功调整缓冲尺寸后更新。

尺寸表达式的除数写成 `0` 时按 DX11 的约定用 `1` 计算。空表达式、残缺表达式、无效绘制条件、额外的未支持 `match_*` 资源条件会使整个无哈希尺寸段失效。

省略 `match_usage` 等同于 `default`（`D3D11_USAGE_DEFAULT` 或 `0`）。四种用法均已支持：`immutable`（`1`）匹配 DEFAULT 堆中无 RT/DS/UAV 写入标志的只读纹理和缓冲；`dynamic`（`2`）匹配 UPLOAD / GPU_UPLOAD 堆缓冲（CPU 访问位 `write` = `0x10000`）；`staging`（`3`）匹配 READBACK 堆缓冲（CPU 访问位 `read` = `0x20000`）。自定义堆和无法确定所属堆的资源会跳过。

`match_bind_flags` 支持全套 DX11 绑定标志与 `+`/`-` 掩码及 `0x值 / 0x掩码` 语法：创建期和无 `DENY_SHADER_RESOURCE` 的非 READBACK 纹理默认包含 `shader_resource` 位，绑定在 `vbN`/`ib`/`*-cbN`/`*-tN`/`*-uN`/`o0..7`/`oD` 时会自动附加对应绑定标志。例如 `match_bind_flags = +depth_stencil -shader_resource` 仅命中带 `DENY_SHADER_RESOURCE` 的深度纹理，`match_bind_flags = +vertex_buffer` + `match_stride = 24` 可在 `checktextureoverride = vb0` 时按顶点步长精准匹配。`match_misc_flags` 同样支持 `+`/`-` 掩码与十六进制掩码（如 `+texturecube`、`+buffer_allow_raw_views`、`+buffer_structured`、`+shared`、`+tiled`）。重复标志、不可能的位组合或语法错误仍会使该无哈希段失效并给出配置警告。

同一段同时写 `hash` 与尺寸、格式、用法或访问标志时，按 `hash` 匹配。要让两类规则各自生效，请写成两个段。执行 `checktextureoverride` 时先处理精确哈希段，再按 `match_priority` 从低到高处理命中的资源描述段。精确哈希段的无条件 `this` 替换可以在创建 SRV 时生效。尺寸和格式段在检查绑定槽时执行，允许同一纹理按绘制条件选择不同操作。

## 替换字段

| 字段 | 用途 |
| --- | --- |
| `handling = skip` | 跳过游戏的直接绘制 |
| `ib`、`vbN` | 索引、顶点缓冲 |
| `ps-tN`、`vs-tN` | 指定纹理/缓冲 SRV |
| `this` | 替换命中的贴图资源 |
| `override_byte_stride` | 扩容相关顶点字节步长 |
| `override_vertex_count` | 扩容相关顶点数 |
| `override_byte_width` | 创建期缓冲区目标字节数（覆盖或替代 `override_byte_stride * override_vertex_count`，受 `[Rendering] allow_buffer_resize` 门控） |
| `uav_byte_stride` | 输出缓冲步长 |
| `Format` | 创建期覆写纹理格式（支持 DXGI 格式名或枚举值，并自动同步匹配的 `pOptimizedClearValue->Format`） |
| `Width`、`Height` | 创建期覆写纹理宽、高（像素） |
| `width_multiply`、`height_multiply` | 创建期按比例缩放纹理宽、高（按 `match_priority` 由低到高叠加；溢出时回退原描述） |
| `Iteration` | 1-based 逗号分隔创建序号（如 `Iteration = 2, 4`），仅对命中的第 N 次资源创建生效；`GetResourceAllocationInfo*` 预览时不消耗计数 |
| `deny_cpu_read = 1` | 拒绝匹配资源的 CPU 读 `Map`（`pReadRange == nullptr` 或 `End > Begin`）与 `ReadFromSubresource`（返回 `E_ACCESSDENIED`），保留只写 `Map({0,0})` |
| `expand_region_copy = 1` | 对匹配目标的二维 `CopyTextureRegion` 将水平复制范围扩展为整行宽度（`DstX = 0`、`left = 0`、`right = min(dstMipWidth, srcMipWidth)`） |

`this` 与阶段槽赋值可放在分支中，由变量决定当前资源。资源路径必须存在；扩容参数不能替代真实数据和骨骼计算。创建期覆写同样作用于 `CreateCommittedResource*`、`CreatePlacedResource*`（与 `GetResourceAllocationInfo*` 成对生效）及 `CreateReservedResource*`。

## 计算输出替换

GPU 蒙皮相关路径还接受：

| 字段 | 用途 |
| --- | --- |
| `cs_hash` | 限定计算着色器 |
| `match_cs_tN_hash` 或 `match_srvN_hash` | 计算输入资源 Hash |
| `match_cs_bone_count` | 按原生骨骼调色板 SRV 元素的骨骼数量筛选 PreSkin 派发（支持数值比较表达式） |
| `cs-tN` 或 `srvN` | 对应计算输入资源 |
| `match_uav_bytes` | 计算输出匹配相关字段 |
| `original_vertex_count_offset` | 顶点数在 CBV 内的字节偏移，多个偏移用逗号分隔 |
| `cs_palette_capture_draw` | 采集与原绘制关联的调色板输入 |
| `cs_palette_srv_slot` / `cs_palette_srv_space` | 调色板 SRV 的槽位和寄存器空间 |
| `cs_preskin_command_list` | 在匹配的原生蒙皮 Dispatch 处执行的命令列表 |
| `cs_preskin_palette_resource` | 可选资源名，供本次命令列表读取原生调色板 SRV 的视图范围 |
| `cs_preskin_output_resource` | 自定义计算在本次调用中写入的输出缓冲，运行时将其复制到 IA 可绑定的顶点缓冲；若省略 `cs_preskin_command_list`，则启用 **Tag-Only PreSkin 身份标记模式**（不重定向 `vb0`、不插入额外屏障，仅记录身份标签供 `match_preskin_output` 校验） |
| `match_preskin_output` | 限定本次 `[TextureOverride*]` 仅当当前绘制 `vb0` 来自指定 PreSkin 输出资源（对应 `cs_preskin_output_resource`）时才命中，防止仅靠元数据哈希的 IB/IA 覆盖误匹配到其他角色或场景网格 |

在 `[DX12Gates]` 中启用 `descriptor_native_palette_views = 1` 后，可用 `cs_hash` 与 `match_cs_tN_hash` 选择蒙皮生产者，再用上述字段运行自定义蒙皮。输出资源的 `stride` 应与生成的顶点布局一致。默认继续执行游戏原生 Dispatch，供仍读取原 UAV 的其他阶段使用。仅在这些阶段也可以跳过时设置 `handling = skip`。命令列表未写入指定输出时，游戏仍会执行这次 Dispatch。若同一命名空间内存在原生 PreSkin 覆盖，运行时还会自动按该命名空间的近期 PreSkin 活跃状态保护同命名空间的绘制段，避免角色不在视野内时残留 IB 覆盖误触发；也可通过 `match_preskin_output` 显式绑定到具体的 PreSkin 输出资源。

对于无需替换顶点蒙皮但需要精准防止同元数据哈希串模的角色绘制（例如仅改材质/`ps_epilogue` 或 `match_preskin_output` 守卫），可配置 **Tag-Only PreSkin 身份守卫**：在 `[TextureOverride*]` 中设置 `cs_hash`、`match_cs_tN_hash` 与 `cs_preskin_output_resource`，并省略 `cs_preskin_command_list`。运行时会在该原生蒙皮输出上写入 `stride = 0` 且源/目标相同的身份标记记录（不修改 `vb0` 绑定也不插屏障），后续 IA 绑定自动提取 `vb0PreSkinProducerTag`，使绘制段的 `match_preskin_output` 精准命中对应角色。

这里的 `handling = skip` 只影响直接派发。游戏通过 [`ExecuteIndirect`](./runtime-values#executeindirect) 发起间接派发时，即使命中蒙皮覆盖，原始调用仍会执行。`dispatch` 也不会改写游戏参数缓冲区中的线程组数。

`match_uav_bytes` 已支持真实数值比较（如 `match_uav_bytes = 512`、`match_uav_bytes >= 4096`），既可在带 `cs_hash` 的 PreSkin 覆盖中筛选输出 UAV，也可在无哈希模糊 `[TextureOverride*]` 中直接筛选 `ps-uN`/`cs-uN` UAV 缓冲区视图。

`original_vertex_count_offset` 使用 4 字节对齐的偏移，例如 `0, 16`。指定的偏移必须都在 CBV 范围内，且原值都等于原顶点数。省略此项时，自动改写仅用于原顶点数恰好出现一次的 CBV。

这类配置依赖游戏蒙皮流程。先确定输出由哪个 dispatch 生产、哪次 draw 消费，再调整输入、输出容量与 dispatch；只改最终 draw 无法保证动画正确。

启用蒙皮探测需要着色器覆盖中的 `checktextureoverride` 触发器。本次间接调用匹配的 ShaderOverride 含有这个触发器时，[普通着色器命令](./shaders#间接绘制与派发)整组跳过，蒙皮探测仍可命中。命中后，TextureOverride 段内的普通赋值在游戏调用前执行，`post $变量 = 表达式` 在调用返回后求值。

直接派发的 `draw_type` 为 8，三个 `thread_group_count_*` 参数取自游戏的原始组数。已登记的间接派发返回 `draw_type = 9`，`indirect_offset` 给出参数数组的起始字节偏移。签名未知时，若仍命中蒙皮覆盖，这两项均为 0。间接调用的三个线程组参数均为 0。

使用 `cs_palette_capture_draw = 1` 配合 `copy palette vb0` 可在绘制时取得绑定顶点流所用的调色板副本。`copy recording palette vb0` 可将副本传递给同一命令列表中的后续命令。调色板合并和蒙皮可由模组通过自定义 CS 执行。

按顶点流捕获的规则可声明 `cs_palette_gpu_history = 1`。加载器在原生调色板上传所属的 DIRECT 命令列表内录制 GPU 快照。`copy recording palette vb0` 和 `copy recording previous palette vb3` 根据游戏原有顶点流关联使用当前和上一帧的 GPU 缓冲。跨列表读取要求生产列表已经提交，执行顺序沿用游戏对原生顶点流的依赖。

两个 GPU 调色板规则可在 `cs_palette_gpu_peer` 填写对方的规则哈希。`copy recording peer palette vb0` 和 `copy recording previous peer palette vb3` 从对应顶点流的原生生产列表中取得配对调色板。同一列表中出现多个同角色输出时，配对读取会失败。

当绘制使用独立的上一帧顶点流时，用 `copy recording previous palette vb3` 获取与该顶点视图对应的上一帧调色板。该命令要求同一资源世代的上一帧捕获可用，无可用副本时返回空资源。把 `vb3` 换成目标着色器实际使用的历史顶点槽。

若首个绘制早于骨骼供体的 Draw，可在启用了 `cs_palette_capture_draw` 的原生蒙皮覆盖中用 `cs_palette_recording = ResourceCurrent` 发布本帧上传数据。可选的 `cs_palette_previous_recording = ResourcePrevious` 按同一个上传资源世代取上一帧数据。两个名字应分别声明为匹配原生骨骼步长的 `StructuredBuffer`。同一设备上在发布之后录制的计算可以直接绑定这些资源，并使用 `->size` 判断数据是否就绪，即使供体和绘制使用不同的命令列表。首次录制、帧间断或同名资源匹配多个不同上传缓冲时，未能确定的输入为空。
