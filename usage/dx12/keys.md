# 按键与变量

在 Mod 的 INI 中添加：

```ini
[Constants]
global persist $variant = 0

[KeyVariant]
key = NO_MODIFIERS F6
type = cycle
$variant = 0, 1
```

按 F10 重载。F6 在 0、1 间循环，选择保存到用户设置。变量必须被替换逻辑引用，才会改变画面。

## 按键类型

| `type` | 行为 |
| --- | --- |
| `activate`（默认） | 按下时应用一次设定值或触发命令列表，不自动恢复 |
| `cycle` | 按列表循环 |
| `hold` | 按住应用，松开恢复 |
| `toggle` | 按下应用，再次按下恢复 |

反向循环可用 `back`：

```ini
[KeyCycle]
key = NO_MODIFIERS F6
back = NO_MODIFIERS F7
type = cycle
$variant = 0, 1, 2
```

此段替代第一个按键示例，避免 F6 重复绑定。

## 组合键

字母与数字直接写，如 `K`、`1`；其他按键可写 `F6`、`VK_NUMPAD1`、`RBUTTON`。

- `ctrl K`：Ctrl + K。
- `NO_ALT K`：未按 Alt 时的 K。
- `NO_MODIFIERS F6`：未按 Ctrl、Alt、Shift、Win 时的 F6。

F8–F12 和小键盘已用于内置工具，Mod 按键尽量避开。

同一段可以重复写 `key` 来绑定多个按键。只有 `type = cycle` 支持 `back`，也可以重复写来绑定多个反向循环键。其他类型会忽略 `back`。多个变量列表按循环位置配对。

## 加载时确定的按键设置

`delay`、`release_delay`、循环开关 `smart` 和 `wrap`，以及非循环按键的 `transition` 和 `release_transition`，都可以用全局变量的声明值计算。下面的按键按住 100 毫秒后生效，再用 200 毫秒把 `$zoom` 从 1 调到 2。

```ini
[Constants]
global $unit = 100
global $zoom = 1
$unit = 500

[KeyZoom]
key = RBUTTON
type = hold
delay = $unit
transition = $unit * 2
$zoom = 2
```

每次加载时先读取变量声明和按键设置，再执行 `[Constants]` 中的普通赋值。因此 `$unit = 500` 会改变变量的运行时值，按键延时仍为 100 毫秒。上述设置、`type` 和过渡曲线重复填写时，各取第一条非空值。循环按键的过渡时间按档写整数毫秒，例如 `transition = 0, 100, 200`。详见[循环、延时和过渡](./mods#控制循环的起点和边界)。

## 按键条件

`condition` 在按键触发时求值。例如，`condition = $enabled && res_width >= 1920` 只在已声明的 `$enabled` 非零且分辨率宽度至少为 1920 时触发。这里可读取全局变量、`x0` 等 IniParams 分量、`time`、`frame_number`、`res_width`、`res_height`、`effective_dpi`、`hunting` 以及兼容保留的 `sli`、`stereo_active`、`stereo_available`（在 DX12 中均恒为 `0`）。按键条件会读取逻辑运算两侧的值。

按键处于命令列表之外，`frame_time`、`fps`、`frame_analysis` 和 `draw_type` 等操作数只能放在命令列表内。按键条件写错时，加载会告警，该按键随后按无条件执行。即使写成 `0 && draw_type` 也会触发这个回退。同一段有多行 `condition` 时取第一条非空值。

普通按键条件最多读取 259 个 UTF-16 代码单元。对于 `type = cycle`，可写 `condition = $enabled, 0, 1`，每档单独解析，单档条件可以超过上述长度。某一档条件写错，只会使该档按无条件执行。

## 条件调用

```ini
[KeyNext]
key = NO_MODIFIERS F6
run = CommandListNext

[CommandListNext]
if $variant == 0
    $variant = 1
else
    $variant = 0
endif
```

它是独立的 F6 示例，使用前删除其他 F6 绑定。

在带 `namespace` 的 Mod 中，`[Key...]` 和 `[Preset...]` 的 `run = CommandListNext` 优先使用本命名空间的列表，找不到时使用全局同名列表。`BuiltInCommandList...` 同样支持这两种查找。要直接调用其他命名空间的列表，可写 `run = CommandList\wardrobe\Next`。

回调使用段中第一条非空的 `run`。`type = cycle` 可以在这一行用逗号逐档指定列表。某一档留空或引用不存在的列表时，这一档跳过回调，后续档位仍按原位置执行。缺失的列表会在加载时给出警告。
