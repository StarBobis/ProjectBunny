# 变量与表达式

```ini
[Constants]
global $enabled = 1
global persist $variant = 0

[CommandListNext]
local $next = ($variant + 1) % 3
$variant = $next
```

`global` 为共享数值，`local` 属于调用作用域，`persist` 记录到用户设置文件。表达式与 DX11 一样使用 float32。数值和变量读入时舍入，每一步算术也按 float32 舍入。例如 `(16777216 + 1) - 16777216` 得到 0。

在 INI 表达式和命令列表赋值中，`x`、`y`、`z`、`w` 分别是第 0 个 IniParams 向量的四个分量。`x`、`x0` 和 `x00` 读写同一个值，`w0007` 和 `w7` 也等价。命令列表可在 CPU 上读取这些值。独立计算着色器和 Present 自定义图形元素都可通过一维浮点参数纹理读取这些值。默认槽位为 `t120`，可用 `[Rendering] ini_params` 改绑或关闭。

## 运算

从高到低：

| 优先级 | 支持语法 |
| --- | --- |
| 1 | `()`、单目 `! ~ + -` |
| 2 | `**`，右结合 |
| 3 | `* / // %` |
| 4 | `+ -` |
| 5 | `<< >>` |
| 6 | `< <= > >=` |
| 7 | `== != === !==` |
| 8–10 | 按位与 `&`、异或 `^`、或 `\|`，依次降低 |
| 11–12 | 逻辑与 `&&`、或 `\|\|` |

`//` 为向下取整的除法，例如 `-3 // 2` 得到 −2。很小的非零除数仍然参与运算，例如 `1 / 0.00000025` 得到 4000000。`1 / 0` 得到正无穷，`1 / -0` 得到负无穷，`0 / 0` 和 `1 % 0` 得到 NaN。

`==` 和 `!=` 精确比较舍入后的数值，因此 `1 == 1.0000001` 为假，`0 == -0` 为真。NaN 与自身比较也不相等。`===` 和 `!==` 比较位模式，可以用 `0 !== -0` 区分正负零。条件判断中只有正零和负零为假。逻辑运算的短路范围由 [表达式配置](./configuration) 控制。

在文件头条件、数值配置或命令列表中，可以直接使用 DX11 Mod 的 `DXGI_FORMAT_*` 和 `D3D11_BIND_*` 常量，名称忽略大小写。例如 `DXGI_FORMAT_R8G8B8A8_UNORM` 等于 28，`D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE` 等于 10。`DXGI_FORMAT_UNKNOWN` 是有效的零值；其他名称拼写错误会让整条表达式无效。

`0b101` 表示 5。二进制字面量最多可写 64 位，读入表达式时转换为 float32。`2**3**2` 的结果是 512，`-2**2` 的结果是 4。

函数接受一个表达式作为参数，可嵌套调用。例如 `$pulse = (sin(time) + 1) / 2`，`frac(-1.25)` 返回 0.75。函数的输入和结果使用 DX11 的 float32 精度。

| 用途 | 函数 |
| --- | --- |
| 三角与反三角 | `sin cos tan asin acos atan` |
| 符号、取整与小数部分 | `abs sign ceil floor trunc round frac` |
| 平方根、指数与对数 | `sqrt rsqrt exp exp2 log log2` |
| 限幅与计数 | `saturate` 限制到 0–1，`countbits` 统计转换后的 32 位整数中的置位数 |
| 随机数 | `random(8)` 返回大于等于 0 且小于 8 的值。`random(-8)` 返回大于 -8 且小于等于 0 的值 |
| 原始 PS 纹理与反射查询 | `ps_srv_format(N)`、`ps_srv_width(N)`、`ps_srv_height(N)`、`ps_srv_mips(N)` 读取原始二维纹理 SRV 属性；`ps_declares_texture(N)`（`N` 为 0–63）判断 PS 是否在空间 0 声明了纹理；`draw_rt_count()` 返回当前 PSO 的颜色目标数 |

`random($bound)` 在每次执行时取样。零边界返回 0，NaN 或无穷边界返回 NaN，这些情况都不会消耗样本。在 `[Constants]` 初始化变量时取一次样，后续命令再次调用会取新样本。两次取样的结果可能相同。

含有多个取样的算术、比较或位运算表达式与 Windows x64 版 DX11 一样，先求右侧操作数。例如 `random(8) - random(2)` 先以 2 为上限取样，再以 8 为上限取样，最后用后一次结果减去前一次结果。`random(random(2))` 先计算内层上限。

`sqrt(-1)` 得到 NaN，`rsqrt(0)` 得到正无穷。资源、池与着色器属性支持下文及[资源与引用](./resources)列出的 `@` 身份标识、`->` 成员、`vbN->ElementFormat/ElementOffset`、6 阶段着色器反射（`vs/hs/ds/gs/ps/cs->cb_*/srv_*`）、缓冲区区域与空间哈希（`->HashRegion`、`->SpatialHash`）以及 `#Pool`/`#Pool[i]`/`Pool[i]->*` 全部查询。

命令列表还支持 `ps_hash0`–`ps_hash3`（当前像素着色器 64 位哈希的四个 16 位分段）和 `compute_dispatch_succeeded`（最近一次自定义计算派发是否成功），详见[运行时参数](./runtime-values)。

例如 `$flags = $flags ^ (1 << 2)` 翻转第 2 位。位运算会先将操作数转为 float32，再向零截断为有符号 32 位整数，运算结果按 float32 舍入。右移保留符号位，移位数取低 5 位。连续存储标志位时请使用第 0–23 位，以免舍入丢失低位。

## 分支

```ini
[CommandListSelect]
if $variant == 0
    x0 = 0
else if $variant == 1
    x0 = 1
else
    x0 = 2
endif
```

`elif` 与 `else if` 都可用。每个分支必须闭合；没有通用循环语法。

## IniParams 与延后恢复

`x0/y0/z0/w0`、`x1/y1/...` 为着色器常量分量。

```ini
[Constants]
global $saved_x = 0

[CommandListTemporary]
$saved_x = x87
x87 = 1
post x87 = $saved_x
```

`post` 延后恢复到该调用的 post 阶段，不表示普通语句执行完就立刻恢复。只有配套着色器实际读取该分量时，设值才影响画面。

在 `[Constants]` 中写 `global locked $limit = 32` 可以声明只读值。命令列表和热键都能读取它。重复声明沿用第一次有效声明的值和标志。`locked` 与 `persist` 同时使用时，该值由 Mod 提供，不写入用户设置文件。

同名标量按 INI 命名空间区分。例如两个 Mod 都声明了 `$variant`，它们各自的热键只更改本 Mod 的值。跨 Mod 读取时写 `$\Example\variant`。旧 DX12 存档使用短名，加载时优先匹配根变量。没有根变量时，用旧值初始化各个同名的可写持久变量。下一次保存会分别写入完整名称。

持久值恢复默认的方法见[管理 Mod](./mods)。

<a id="读取命名资源的宽高"></a>

## 读取命名资源的纹理属性

在绘制或计算派发触发的命令列表中，可以用 `Resource名称->width`、`->height`、`->array`、`->mips` 和 `->format` 读取命名资源的宽、高、数组层数、mip 总数和 DXGI 格式。下面的命令只为宽度为 2048 且包含多级 mip 的贴图切换采样槽。

```ini
[CommandListCheckAlbedo]
if ResourceAlbedo->width == 2048 && ResourceAlbedo->mips > 1
    ps-t3 = ResourceAlbedo
endif
```

Resource 段的 `width`、`height`、`array` 和 `mips` 接受整数和静态表达式，例如 `width = $base * 2`。加载 INI 和按 F10 重载时，先读取本次 `[Constants]` 的变量声明，按各资源段所在的命名空间求值，随后才执行普通赋值命令。小数向零截断，显式填写的 0 有效。字段省略、结果为 -1 或表达式无效时，getter 读取实际资源。即使捕获的视图只包含一个 mip 或数组切片，getter 也会读取完整分配。

| 实际资源 | `->array` | `->mips` |
| --- | --- | --- |
| 一维或二维纹理 | 数组层数，普通纹理为 1 | mip 总数 |
| 立方体纹理或立方体数组 | 面数，每个立方体有 6 面 | mip 总数 |
| 三维纹理 | -4 | mip 总数 |
| 缓冲 | -4 | -4 |
| 已声明的空资源、缺失文件或 `null` | -2 | -2 |

`->format` 返回 DXGI 格式编号，可以直接写 `if ResourceAlbedo->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB`。资源段填写的具体 `format` 优先，即使资源尚未加载也能读取。省略或填写 `UNKNOWN` 时，引用和拷贝沿用所保存的格式。纹理优先读取视图格式，例如在无类型纹理上捕获 sRGB 视图会返回 sRGB 格式。视图没有提供格式时读取纹理自身的格式。

有格式的缓冲返回其 DXGI 格式。已存在的无格式缓冲（如结构化缓冲）返回 -1。缺少实际资源且没有格式声明时返回 -2。

一维纹理的 `->height` 为 1。缓冲的宽、高返回 -4，空资源的宽、高返回 -2。引用未声明的 Resource 段会使整条表达式失效，式中的随机函数也不会取样。名称先在当前 INI 命名空间查找，再查找全局名称。可以写 `Resource\命名空间\名称->array` 指定作用域。

## 读取缓冲区步长

`Resource名称->stride` 优先读取资源段的 `stride`，显式填写的 0 有效。省略时，已声明的有类型 `format` 按每个元素的字节数换算。例如 `R32G32_UINT` 返回 8。

六个着色阶段的 SRV 槽均支持 `->stride`。结构化缓冲返回视图的结构字节步长，普通有类型 SRV、原始 SRV 和根 SRV 在缺少结构步长时返回 -1。空槽返回 -2，纹理 SRV 返回 -3。

常量缓冲槽的步长固定为 16 字节，即使该槽为空也可读取。例如 `vs-cb0->stride` 或 `cs-cb13->stride` 都返回 16。各阶段支持槽 0 到 13。

## 读取缓冲区字节数

在绘制或派发命令列表里，`Resource名称->size` 返回命名缓冲的字节数。文件缓冲使用加载后的大小，录制中复制或写入的缓冲使用当前副本的大小。读取已声明的空资源或 `null->size` 会得到 -2，读取纹理会得到 -3。未声明的资源名会使表达式无效。旧版会把查不到的大小读成 0，依靠该行为判断是否绑定的脚本应先声明资源，再检查 -2。

六个着色阶段的 SRV 槽也支持 `->size`。例如，一个 256 字节缓冲即使只通过 `ps-t3` 暴露 16 字节，`ps-t3->size` 仍返回 256。根 SRV 绑定在缓冲内部的地址时也使用完整分配大小。空槽或无法解析的根地址返回 -2。

在游戏计算派发的命令列表中改绑根 SRV 后，兼容的替换缓冲会立即提供自己的大小。例如游戏根 SRV 从 256 字节缓冲的第 32 字节开始读取，替换缓冲至少要提供 224 字节，且长度必须是 4 的倍数。换成 512 字节后，`cs-t0->size` 返回 512。替换缓冲只有 220 字节时，读取结果仍为原缓冲的 256。

### 读取常量缓冲的窗口

在游戏绘制或派发的命令列表中，六个着色阶段的 `cb0` 到 `cb13` 都支持 `->size` 和 `->offset`，单位是字节。描述符表使用 CBV 声明的窗口大小和它在底层缓冲中的起点。例如 4096 字节的缓冲从第 256 字节开始绑定 512 字节时，`ps-cb2->offset` 为 256，`ps-cb2->size` 为 512。

根 CBV 只有起始地址。它的 `->size` 取从该地址到分配末尾的剩余字节数，上限是 65536。例如同一个缓冲以根地址绑定到第 256 字节时，结果为 3840。这里描述的是底层分配可提供的范围。DX11 整缓冲绑定可以报告 65536 字节的默认窗口。

属性在命令录制时求值。空槽、内联根常量、地址所属分配不明确或尚未观察到的绑定返回 -2。在游戏计算命令列表中执行 `cs-cbN = null` 后返回 -2；指定替换缓冲后，实际 CBV 要到派发时才准备，当前属性返回 -1。

## 读取当前顶点和索引缓冲

在游戏绘制或派发的命令列表中，`ib` 指当前索引缓冲，`vb0` 至 `vb31` 指对应的顶点缓冲槽。

独立 `[Present]` 图形元素也可以读取下表的属性。每条可能执行到读取位置的路径，都要先给同一槽赋值。例如，pre 中的 `ib = ResourceIndices` 可供 post 的 `ib->size` 读取，即使这一帧没有游戏绘制。绑定之后更改资源别名，读取的仍是赋值时选中的缓冲区。显式绑定 `null` 后读取返回 -2。若存在先读取游戏槽的路径，整段仍交给游戏绘制入口，执行范围沿用该入口支持的命令及阶段。

| 属性 | `ib` | `vbN` |
| --- | --- | --- |
| `->stride` | R16 索引为 2，R32 索引为 4 | 绑定时的字节步长 |
| `->format` | 绑定的 DXGI 索引格式 | -1，顶点缓冲视图没有单一格式 |
| `->size` | 底层缓冲区的完整字节数 | 底层缓冲区的完整字节数 |
| `->offset` | 绑定起点加上当前绘制的首个索引乘以索引步长 | 绑定起点加上当前绘制的首个顶点乘以顶点步长 |

例如，索引视图从缓冲内第 8 字节开始，以 `R16_UINT` 从第 3 个索引绘制时，`ib->offset` 为 14。索引绘制中的顶点偏移使用 base vertex。偏移运算沿用 DX11 的 32 位无符号规则。

```ini
if ib->format == DXGI_FORMAT_R16_UINT && vb0->stride == 16
    analyse_options = dump_depth
endif
```

空槽返回 -2。重载首次启用属性跟踪后，命令列表要再次绑定该槽，才能读取它的当前值。视图已绑定但无法确定底层分配时，大小和偏移返回 -1。绘制命令列表内成功改绑后，后续条件读取新视图。

## 查询当前槽的纹理覆盖

在游戏绘制命令列表中，`ps-t3` 的数值是当前像素着色器 t3 槽命中的纹理覆盖索引。要区分未命中和索引为 0 的匹配，可以先判断 `ps-t3->tocandidate`。

```ini
[Constants]
global $material = 0

[CommandListReadMaterial]
if ps-t3->tocandidate
    $material = ps-t3
endif
```

普通游戏派发中可将上例的 `ps-t3` 换成 `cs-t3`。查询只读取匹配结果。有关空槽、多个规则的优先级和重载行为，见[纹理覆盖索引](./texture-overrides#在命令列表中查询匹配)。

## 读取像素与计算着色器的 UAV 槽

绘制或直接派发命令列表可以读取游戏像素着色器的 `ps-u0` 至 `ps-u63` 与计算着色器的 `cs-u0` 至 `cs-u63`，限寄存器空间 0。例如，`cs-u0->size` 返回整个缓冲区的字节数。一个 256 字节的缓冲即使只公开三个 16 字节的结构，读取大小仍为 256，`cs-u0->stride` 为 16。带独立计数器的 UAV 读取数据缓冲区的属性。

| 表达式 | 对应值 |
| --- | --- |
| `cs-u0->format` | 视图的 DXGI 格式编号。无格式的结构化缓冲和根 UAV 返回 -1 |
| `cs-u0->size` | 缓冲分配的完整大小，包括根地址之前的字节。纹理返回 -3 |
| `cs-u0->stride` | 视图的结构步长。有类型缓冲、原始缓冲和根 UAV 返回 -1，纹理返回 -3 |
| `cs-u1->width`、`->height`、`->array`、`->mips` | 纹理分配的宽、高、数组层数和 mip 总数。选取单个子资源不改变这些值。对缓冲查询这些属性或对三维纹理查询数组层数返回 -4 |

没有指定改绑时，空槽、已释放的视图和无法确认所属缓冲的根地址返回 -2。游戏切换描述符堆后，需要重新指定描述符表，独立的根 UAV 仍可读。切换根签名后，两者都需要重新指定。F10 重新启用读取后，需要游戏重新设置根签名和槽位。描述符表还需要重新绑定堆。

命令列表中指定 `cs-u0 = ResourceOutput` 后，该槽的七项查询均返回 -1。指定 `cs-u0 = null` 后，均返回 -2。两种结果只反映本次命令列表中的赋值，即使原槽无法定位或已进入 post 阶段也一样。查询不会创建可写缓冲或初始化 GPU 数据。

普通游戏派发只有描述符表上的 UAV 支持改绑为 `null`。游戏通过根地址直接绑定 UAV 时，赋 `null` 会使替换失败，原派发继续使用游戏绑定。不要用读取到的 -2 判断 GPU 已停止写入。当前未开放 UAV 的 `->tocandidate` 与过滤索引查询。

## 读取各阶段 SRV 槽的格式和尺寸

绘制或派发命令列表可以用 `vs-tN->format`、`hs-tN->format`、`ds-tN->format`、`gs-tN->format`、`ps-tN->format` 和 `cs-tN->format` 读取对应着色阶段的 SRV 格式。相同槽号可以在不同阶段绑定不同视图。根签名禁止某个阶段访问时，读取该阶段的游戏槽返回 -2。`N` 是寄存器空间 0 中的十进制槽号，范围为 0 到 127。

```ini
if ps-t3->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    ps-t3 = ResourceAlbedoSRGB
endif
```

对这些槽位也可以读取 `->width`、`->height`、`->array` 和 `->mips`。它们描述底层纹理的宽、高、数组层数和 mip 总数。视图即使只显示其中一层或一级 mip，表达式也返回整张纹理的值。缓冲区没有纹理尺寸，读取时返回 -4。三维纹理有 mip 总数，其 `->array` 返回 -4。空槽返回 -2。

格式取自当前视图。例如，同一张无类型纹理分别绑定 UINT 和 sRGB 视图，两次读取会得到各自的 DXGI 格式编号。命令列表中的重新绑定和清空也会影响后续读取。已绑定的无格式结构化缓冲或根 SRV 返回 -1。空槽、已清空的视图或当前阶段无法访问的槽返回 -2。F10 首次启用或重新启用槽位读取时，正在录制的命令列表会在游戏重新绑定根签名、描述符堆和槽位后提供视图格式。

在普通绘制命令中，`ps-t3` 从 DDS 纹理成功改绑为缓冲区后， `ps-t3->size` 读取缓冲区字节数，`ps-t3->width` 返回 -4。已记录的绘制仍使用原来的纹理。仅清空保存纹理的资源名，不会自动清空先前绑定的槽位。要清空该槽，请写 `ps-t3 = null`。

在游戏计算着色器的命令列表中，给 `cs-tN` 赋一张纹理后，属性按该槽能接受的视图读取。把一张 1×1 DDS 赋给游戏的 16×8 二维纹理槽，视图兼容时 `cs-tN->width` 返回 1。若对应槽是根缓冲，或表内纹理的维度、格式与 DDS 不兼容，属性仍来自原绑定。同一颜色格式的线性和 sRGB 视图可以互换，`->format` 返回替换视图的格式。

`ps_srv_format(N)`、`ps_srv_width(N)`、`ps_srv_height(N)` 与 `ps_srv_mips(N)` 读取绘制开始时原始二维纹理的视图格式与底层纹理尺寸，缺失时返回 0。需要判断命令列表内的重新绑定时，使用 `ps-tN->format` 等槽位属性。`ps_declares_texture(N)`（空间 0 的 `t0`–`t63`）与 `draw_rt_count()` 基于着色器静态反射与 PSO 布局工作，关闭描述符逻辑记录和物理镜像时仍可使用（管线信息缺失时 `draw_rt_count()` 返回 -1，`ps_declares_texture(N)` 返回 0）。

## 身份标识（`@`）、扩展资源属性与着色器反射

- **`@` 身份标识**：`@Resource名称`、`@Pool名称`、`@Pool名称[i]`、`@Filter名称`、`@vbN`、`@ib`、`@o0`–`@o7`、`@oD`、`@so0`–`@so3`、`@<stage>-tN/cbN/uN` 返回底层 GPU 对象、池根或过滤根实例的 30 位正浮点指针哈希，可用于判断两个槽、别名或代理是否指向同一底层对象；`@PoolB` 在 `PoolB = ref PoolA` 期间返回 `PoolA` 的根身份，`@FilterB` 在 `FilterB = ref FilterA` 期间返回 `FilterA` 的根身份（空过滤器返回 `0`），置 `null` 后恢复自身身份；`@null` 或空槽返回 `0`。
- **`Filter*` 属性与 `->HammingDistance(...)`**：
  - `Filter名称->Format` 返回过滤器解析后的 DXGI 格式编号（未指定时为 `0`，无效格式为 `-1`）；`Filter名称->Confidence` 返回 `[0, 1]` 置信度阈值（默认 `0.75`）。
  - `<target>->HammingDistance(Filter名称 | Resource名称 | Pool名称[i])`（`<target>` 支持 `Resource*`、`Pool[i]`、`*-tN`、`ps-uN`、`cs-uN`、`o0`–`o7`、`oD`、`null`）实时计算或读取缓存的 64 位 GPU dHash 并返回与参考哈希的汉明距离（`0..64`）；目标为空或 `null` 返回 `-2`，目标无法计算 dHash（如缓冲/三维/MSAA/数组纹理）或过滤器未设置 `match_dhash` 返回 `-1`。
- **`->BindFlags`、`->SourceStride`、`o0`–`o7`/`oD`/`so0`–`so3` 与 `Pool[i]->*`**：
  - `->BindFlags` 返回与 DX11 `D3D11_BIND_*` 兼容的绑定标志掩码（如 `Resource->BindFlags`、`vb0->BindFlags`、`o0->BindFlags`、`oD->BindFlags`），空槽或 `null` 返回 `0`。
  - `->SourceStride` 返回从 `copy vbN`/`ib`/`cbN` 复制到自定义缓冲时保留的源步长；未复制的命名资源返回 `0`，非自定义管线槽返回 `-1`。
  - `o0`–`o7`、`oD`、`so0`–`so3` 与 `Pool[i]` 支持 `->width`/`height`/`array`/`mips`/`format`/`size`/`stride`/`bindflags`/`sourcestride` 等全部属性查询。
  - `vb0`–`vb31->ElementFormat(SEMANTIC, index)` 与 `vb0`–`vb31->ElementOffset(SEMANTIC, index)` 读取当前 PSO 输入布局（叠加命令列表内尚未提交的 `vbN->ElementFormat/ElementOffset` 覆写，自动展开 `D3D12_APPEND_ALIGNED_ELEMENT`）；未找到语义返回 `-1`。
- **6 阶段着色器静态反射**：`vs`/`hs`/`ds`/`gs`/`ps`/`cs` 支持 `->cb_mask`（固定返回 `0`）、`->cb_slot_count`、`->cb_first_slot`、`->cb_last_slot`、`->cb_type(N)`（`0`=未声明，`1`=立即索引，`2`=动态索引，越界返回 `-1`）、`->cb_size(N)`（以 `float4` 计，未声明或越界返回 `-1`），以及 `->srv_mask`（固定返回 `0`）、`->srv_slot_count`、`->srv_first_slot`、`->srv_last_slot`、`->srv_type(N)`（`0`=未声明，`1`=Typed，`2`=Structured，`3`=Raw）、`->srv_stride(N)` 与 `->srv_dimension(N)`（`D3D_SRV_DIMENSION` 枚举）。未绑定该着色阶段时在检查槽越界之前即返回 `-0.0`（可用 `=== -0` 区分）。

## 缓冲区区域哈希与空间哈希

在绘制、派发或 Clear 命令列表中，可用 `->HashRegion(offset, size)` 对命名缓冲、缓冲池槽或已绑定的缓冲区计算 CRC32C，结果编码为 float30。独立执行的 Key 和 Present 没有区域哈希查询上下文。要在这些位置使用结果，可以先在绘制时把哈希保存到全局变量。

- 偏移和长度以字节为单位，相对于当前视图。若起点有效、长度超过视图末尾，只计算剩余字节。例如，`ResourceWindow = ref ResourceSource->Region(4, 8)` 后，`ResourceWindow->HashRegion(1, 99)` 读取源缓冲的第 5 到第 11 字节，从 0 开始计数。
- 起点越界、长度为零、CRC32C 为零或缓存策略禁止访问时返回 `-1`。资源不存在或已解绑时返回 `-2`，目标不是缓冲区时返回 `-3`。
- 管线槽受 `[Rendering] cache_resource_data` 控制，可选 `none`、`vertex_buffer`、`index_buffer`、`constant_buffer`、`all`。`track_region_hashes = 1` 等效于 `all`。无效策略会告警并重置为 `none`。命名缓冲和缓冲池槽可直接查询。

`->SpatialHash(x_idx, y_idx, z_idx, cell_size)` 读取三个 float32 坐标，按 12/8/12 位打包为空间池键。结果可以直接用作 `pool_index_type = spatial` 的池下标。

## 检查当前绘制是否可能命中纹理覆盖

在 `[Rendering]` 的 `draw_has_override_slots` 中列出希望检查的槽。绘制命令列表中的 `draw_has_override` 在其中任一已绑定资源命中 `[TextureOverride]` 且符合该段的绘制条件时返回 1。可以借此跳过当前绘制用不到的命令。

```ini
[Rendering]
draw_has_override_slots = ib vb[0:3] o0 oD so0 vs-t0 ps-t[0:7] ps-cb[0:1]

[CommandListCheckMaterial]
if draw_has_override
    checktextureoverride = ps-t0
endif
```

可检查 `ib`、`vb0`–`vb31`、`o0`–`o7`、`oD`、`so0`–`so3`、全部 6 个着色阶段（`vs`/`hs`/`ds`/`gs`/`ps`/`cs`）的 `t0`–`t127` 与 `cb0`–`cb13`，以及 `ps-u0`–`ps-u7`、`cs-u0`–`cs-u63`，区间包含两端（亦支持按描述符模糊匹配的缓冲区/纹理规则）。各项以空白分隔。设置缺失、为空或含有无效项时，表达式返回 1，命令列表继续执行原有检查。一次绘制中的后续读取和 post 使用第一次读取的结果，下一次绘制重新检查。`[Constants]`、独立 Present 及计算派发中的值为 1。

命中结果取决于是否有候选，`filter_index = 0` 的段也可以命中。启用 `[Rendering] track_region_hashes = true` 时，只要存在纹理覆盖，所选槽上已绑定的 VB 或 IB 就会使条件成立，后续 `checktextureoverride` 仍按 DX12 的资源与绘制条件决定是否执行覆盖。
