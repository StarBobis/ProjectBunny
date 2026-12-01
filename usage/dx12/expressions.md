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

在 INI 表达式和命令列表赋值中，`x`、`y`、`z`、`w` 分别是第 0 个 IniParams 向量的四个分量。`x`、`x0` 和 `x00` 读写同一个值，`w0007` 和 `w7` 也等价。目前这些值供 CPU 端的 Mod 逻辑使用，向着色器绑定 IniParams 仍待实现。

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

`random($bound)` 在每次执行时取样。零边界返回 0，NaN 或无穷边界返回 NaN，这些情况都不会消耗样本。在 `[Constants]` 初始化变量时取一次样，后续命令再次调用会取新样本。两次取样的结果可能相同。

含有多个取样的算术、比较或位运算表达式与 Windows x64 版 DX11 一样，先求右侧操作数。例如 `random(8) - random(2)` 先以 2 为上限取样，再以 8 为上限取样，最后用后一次结果减去前一次结果。`random(random(2))` 先计算内层上限。

`sqrt(-1)` 得到 NaN，`rsqrt(0)` 得到正无穷。当前仍缺少 `@/#/->` 和 Pool 访问。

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

## 读取各阶段 SRV 槽的格式和尺寸

绘制或派发命令列表可以用 `vs-tN->format`、`hs-tN->format`、`ds-tN->format`、`gs-tN->format`、`ps-tN->format` 和 `cs-tN->format` 读取对应着色阶段的 SRV 格式。相同槽号可以在不同阶段绑定不同视图。根签名禁止某个阶段访问时，读取该阶段的游戏槽返回 -2。`N` 是寄存器空间 0 中的十进制槽号，范围为 0 到 127。

```ini
if ps-t3->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
    ps-t3 = ResourceAlbedoSRGB
endif
```

对这些槽位也可以读取 `->width`、`->height`、`->array` 和 `->mips`。它们描述底层纹理的宽、高、数组层数和 mip 总数。视图即使只显示其中一层或一级 mip，表达式也返回整张纹理的值。缓冲区没有纹理尺寸，读取时返回 -4。三维纹理有 mip 总数，其 `->array` 返回 -4。空槽返回 -2。

格式取自当前视图。例如，同一张无类型纹理分别绑定 UINT 和 sRGB 视图，两次读取会得到各自的 DXGI 格式编号。命令列表中的重新绑定和清空也会影响后续读取。已绑定的无格式结构化缓冲或根 SRV 返回 -1。空槽、已清空的视图或当前阶段无法访问的槽返回 -2。F10 首次启用或重新启用槽位读取时，正在录制的命令列表会在游戏重新绑定根签名、描述符堆和槽位后提供视图格式。

`ps_srv_format(N)` 读取绘制开始时原始二维纹理的格式，缺失时返回 0。需要判断命令列表内的重新绑定时，使用 `ps-tN->format`。

## 检查当前绘制是否可能命中纹理覆盖

在 `[Rendering]` 的 `draw_has_override_slots` 中列出希望检查的槽。绘制命令列表中的 `draw_has_override` 在其中任一已绑定资源命中 `[TextureOverride]` 且符合该段的绘制条件时返回 1。可以借此跳过当前绘制用不到的命令。

```ini
[Rendering]
draw_has_override_slots = ib vb[0:3] vs-t0 ps-t[0:7]

[CommandListCheckMaterial]
if draw_has_override
    checktextureoverride = ps-t0
endif
```

可检查 `ib`、`vb0`–`vb31` 和 PS、VS、CS 的 `t0`–`t127`，区间包含两端。各项以空白分隔。设置缺失、为空或含有无效项时，表达式返回 1，命令列表继续执行原有检查。一次绘制中的后续读取和 post 使用第一次读取的结果，下一次绘制重新检查。`[Constants]`、独立 Present 及计算派发中的值为 1。

命中结果取决于是否有候选，`filter_index = 0` 的段也可以命中。启用 `[Rendering] track_region_hashes = true` 时，只要存在纹理覆盖，所选槽上已绑定的 VB 或 IB 就会使条件成立，后续 `checktextureoverride` 仍按 DX12 的资源与绘制条件决定是否执行覆盖。
