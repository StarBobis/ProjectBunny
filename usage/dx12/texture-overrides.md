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
| `match_format` | 原始纹理资源的 DXGI 格式，按相等匹配 |
| `match_priority` | 匹配优先级 |
| `match_indexed_draw = 1` | 直接按 IB 哈希和精确的索引范围触发，无需着色器覆盖段 |

数值匹配支持比较形式。资源 Hash 匹配范围过宽时，先加 draw 条件，不用碰运气的目录排序解决。

使用 `match_indexed_draw` 时，需指定非零 `hash`、精确的 `match_first_index` 和非零的 `match_index_count`。可以额外限制实例数。着色器资源布局可用于选择贴图绑法。配合 `gpu_draw_gate` 时，贴图直绑准备失败会沿用游戏贴图，几何仍由 GPU 判定。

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

把示例中的 shader hash、目标槽和资源名换成模组实际使用的值。五个尺寸字段与格式字段均可单独使用，同段中的字段和 draw 条件须同时满足。有效的纹理格式及尺寸条件均排除缓冲。一维纹理可以匹配宽、数组层数、mip 级数及格式。`match_type` 可限定 `Texture1D`、`Texture2D` 或 `Texture3D`。

例如，在二维数组纹理段中写 `match_array = 4` 和 `match_mips = 3`，可以命中四层、三级的底层资源，即使当前 SRV 只选择第 2 层的一个 mip。对三维纹理使用 `match_depth`。零级深度为 8 的纹理在当前 SRV 选择更小的 mip 时仍满足 `match_depth = 8`。字段须适用于底层资源类型；`match_depth = ! 4` 仅筛选深度不等于 4 的三维纹理，`match_array = ! 4` 则只筛选一维和二维纹理。

例如，一张以 `R8G8B8A8_TYPELESS` 创建的纹理，即使用 `R8G8B8A8_UNORM_SRGB` 视图读取，仍应写 `match_format = R8G8B8A8_TYPELESS`。格式名称不分大小写，可带 `DXGI_FORMAT_` 前缀，也可写十进制枚举值，如 `match_format = 27`。`UNKNOWN` 和 `0` 均为合法的精确格式值，普通有格式纹理及缓冲都不会命中。

无法识别的格式名称会产生配置警告，并按 DX11 行为忽略这一项。空的 `match_format =` 行会被跳过，单独一行不能建立匹配规则。若段中还写有 `match_width = 2`，宽度条件仍会筛选。若拼错的格式是唯一条件，这一段会命中所有可检查的默认堆纹理和缓冲。`draw_has_override` 在配置的 SRV 槽上使用相同的规则。

尺寸比较符支持 `=`、`!`、`<`、`<=`、`>` 和 `>=`，省略时取相等。右侧可写十进制整数，或写 `width`、`height`、`depth`、`array`、`res_width`、`res_height`。字段可以再乘另一个字段或整数，并除以整数，运算符与字段之间使用空格。除法取整数商。例如 `match_width = res_width / 2` 匹配主交换链半宽的纹理，主交换链首次 Present 后提供分辨率，成功调整缓冲尺寸后更新。

尺寸表达式的除数写成 `0` 时按 DX11 的约定用 `1` 计算。空表达式、残缺表达式、无效绘制条件、额外的未支持 `match_*` 资源条件会使整个无哈希尺寸段失效。`match_usage` 当前支持 `default`，表示普通 GPU 纹理。

同一段同时写 `hash` 与尺寸或格式时，按 `hash` 匹配。要让两类规则各自生效，请写成两个段。执行 `checktextureoverride` 时先处理精确哈希段，再按 `match_priority` 从低到高处理命中的资源描述段。精确哈希段的无条件 `this` 替换可以在创建 SRV 时生效。尺寸和格式段在检查绑定槽时执行，允许同一纹理按绘制条件选择不同操作。

## 替换字段

| 字段 | 用途 |
| --- | --- |
| `handling = skip` | 跳过原始绘制 |
| `ib`、`vbN` | 索引、顶点缓冲 |
| `ps-tN`、`vs-tN` | 指定纹理/缓冲 SRV |
| `this` | 替换命中的贴图资源 |
| `override_byte_stride` | 扩容相关顶点字节步长 |
| `override_vertex_count` | 扩容相关顶点数 |
| `uav_byte_stride` | 输出缓冲步长 |

`this` 与阶段槽赋值可放在分支中，由变量决定当前资源。资源路径必须存在；扩容参数不能替代真实数据和骨骼计算。

## 计算输出替换

GPU 蒙皮相关路径还接受：

| 字段 | 用途 |
| --- | --- |
| `cs_hash` | 限定计算着色器 |
| `match_cs_tN_hash` 或 `match_srvN_hash` | 计算输入资源 Hash |
| `cs-tN` 或 `srvN` | 对应计算输入资源 |
| `match_uav_bytes` | 计算输出匹配相关字段 |
| `cs_palette_capture_draw` | 采集与原绘制关联的调色板输入 |
| `cs_palette_srv_slot` / `cs_palette_srv_space` | 调色板 SRV 的槽位和寄存器空间 |

`match_uav_bytes` 在当前解析器中只记录存在标记，不能把它当作已经验证的精确字节筛选。先用帧分析确认实际匹配与输出路径。

这类配置依赖游戏蒙皮流程。先确定输出由哪个 dispatch 生产、哪次 draw 消费，再调整输入、输出容量与 dispatch；只改最终 draw 无法保证动画正确。

启用蒙皮探测需要着色器覆盖中的 `checktextureoverride` 触发器。命中直接派发时，段内可读取 `draw_type` 和三个 `thread_group_count_*` 参数。普通赋值在派发前执行，`post $变量 = 表达式` 在派发返回后求值。

使用 `cs_palette_capture_draw = 1` 配合 `copy palette vb0` 可在绘制时取得绑定顶点流所用的调色板副本。`copy recording palette vb0` 可将副本传递给同一命令列表中的后续命令。调色板合并和蒙皮可由模组通过自定义 CS 执行。

按顶点流捕获的规则可声明 `cs_palette_gpu_history = 1`。加载器在原生调色板上传所属的 DIRECT 命令列表内录制 GPU 快照。`copy recording palette vb0` 和 `copy recording previous palette vb3` 根据游戏原有顶点流关联使用当前和上一帧的 GPU 缓冲。跨列表读取要求生产列表已经提交，执行顺序沿用游戏对原生顶点流的依赖。

两个 GPU 调色板规则可在 `cs_palette_gpu_peer` 填写对方的规则哈希。`copy recording peer palette vb0` 和 `copy recording previous peer palette vb3` 从对应顶点流的原生生产列表中取得配对调色板。同一列表中出现多个同角色输出时，配对读取会失败。

当绘制使用独立的上一帧顶点流时，用 `copy recording previous palette vb3` 获取与该顶点视图对应的上一帧调色板。该命令要求同一资源世代的上一帧捕获可用，无可用副本时返回空资源。把 `vb3` 换成目标着色器实际使用的历史顶点槽。

若首个绘制早于骨骼供体的 Draw，可在启用了 `cs_palette_capture_draw` 的原生蒙皮覆盖中用 `cs_palette_recording = ResourceCurrent` 发布本帧上传数据。可选的 `cs_palette_previous_recording = ResourcePrevious` 按同一个上传资源世代取上一帧数据。两个名字应分别声明为匹配原生骨骼步长的 `StructuredBuffer`。同一设备上在发布之后录制的计算可以直接绑定这些资源，并使用 `->size` 判断数据是否就绪，即使供体和绘制使用不同的命令列表。首次录制、帧间断或同名资源匹配多个不同上传缓冲时，未能确定的输入为空。
