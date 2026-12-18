# 运行时参数

| 参数 | DX12 含义 |
| --- | --- |
| `time` | 从 DLL 启动到最近一次主交换链进入 Present 的秒数 |
| `frame_number` | 帧号从 0 开始，每次主交换链正式 Present 返回后加 1 |
| `frame_time` | 相邻两次正式 Present 入口之间的秒数，第一次从 DLL 启动起算 |
| `fps` | 按 DX11 算法平滑后的帧率，收到两个有效时间点后开始有值 |
| `draw_type` | `DrawInstanced` 为 3，`DrawIndexedInstanced` 为 4，直接 `Dispatch` 为 8。已登记的间接签名以 Draw、DrawIndexed、Dispatch 结束时分别为 5、6、9。签名未知时，命中的蒙皮覆盖读到 0，普通着色器命令不执行 |
| `indirect_offset` | 已登记的间接绘制或间接派发读取参数缓冲区中命令数组的起始字节偏移。直接调用、未知签名及调用之外均为 0 |
| `thread_group_count_x`、`thread_group_count_y`、`thread_group_count_z` | 当前直接派发在三个方向上的原始线程组数 |
| `vertex_count`、`index_count` | 当前绘制每个实例的顶点数或索引数，另一项为 0 |
| `instance_count`、`first_instance` | 当前绘制的实例数和起始实例 |
| `first_vertex`、`first_index` | 普通绘制的起始顶点，或索引绘制的基顶点与起始索引 |
| `scissor_left/top/right/bottom` | 当前游戏命令列表上第 0 个裁剪矩形的四条边，按像素读取 |
| `window_width/window_height` | 窗口尺寸 |
| `res_width/res_height` | 后备缓冲尺寸，必要时回退窗口尺寸 |
| `rt_width/rt_height` | 当前命令列表实时绑定的首张 RTV/DSV 尺寸，未绑定时回退后备缓冲/窗口尺寸 |
| `cursor_screen_x/cursor_screen_y` | 屏幕坐标 |
| `cursor_window_x/cursor_window_y` | 窗口内坐标 |
| `cursor_x/cursor_y` | 归一化位置 |
| `cursor_showing/cursor_visible` | 实时光标显示状态（实时查询 `GetCursorInfo`，兼容 `hide_cursor`） |
| `cursor_hotspot_x/cursor_hotspot_y` | 光标热点 |
| `effective_dpi` | 游戏窗口所在显示器的有效 DPI。100% 缩放为 96，150% 为 144。首次取得窗口前读取主显示器，查询失败时取 96 |
| `frame_analysis` | 帧分析会话开启时为 1，关闭时为 0 |
| `hunting` | 定位开启时为 1，正常关闭时为 2。切换热键生效后立刻更新 |
| `ps_hash0`、`ps_hash1`、`ps_hash2`、`ps_hash3` | 当前图形 PSO 像素着色器 64 位哈希的四个 16 位无符号分段（由低到高，每段 `(hash >> (16 * i)) & 0xffff`），可配合 `dx12_draw_plan` 区分不同着色器分支 |
| `vs`、`hs`、`ds`、`gs`、`ps`、`cs` | 当前绑定着色器在对应阶段的 `filter_index`（无匹配时为 0），详见[着色器覆盖与模型筛选](./shaders#在命令列表中读取另一个阶段的着色器) |
| `draw_has_override` | 当前绘制按 `[Rendering] draw_has_override_slots` 检测到已绑定资源可能命中 `[TextureOverride]` 时为 1，否则为 0（详见[变量与表达式](./expressions#检查当前绘制是否可能命中纹理覆盖)） |
| `compute_dispatch_succeeded` | 最近一次独立自定义计算着色器派发成功时为 1，否则为 0 |
| `ps_srv_format(N)`、`ps_srv_width(N)`、`ps_srv_height(N)`、`ps_srv_mips(N)` | 绘制开始时原始 `ps-tN` 二维纹理的格式、宽高和 mip 总数，缺失时返回 0 |
| `ps_declares_texture(N)`、`draw_rt_count()` | 基于静态着色器反射和 PSO 布局查询 PS 是否在空间 0 声明 `tN`（`0`–`63`）及当前颜色目标数（缺失时分别为 `0` 和 `-1`），关闭描述符跟踪后仍可用 |

窗口、光标和分辨率值在帧边界更新，不是每次表达式都查询系统。

`frame_analysis` 在命令列表求值时读取当前状态。例如，帧分析期间重载 INI，`[Constants]` 中的 `global $capture_on_load = frame_analysis` 会记下 1。后续命令直接读取 `frame_analysis` 时会随会话结束变为 0。文件头 `condition` 和普通数值配置只接受各自作用域内的操作数，使用此名称会报无效表达式或回退到默认值。

以下名称返回固定兼容值。

| 名称 | 当前返回 |
| --- | --- |
| `sli/stereo_active/stereo_available` | 固定为 0 |

四个帧参数在第一次正式 Present 前均为 0。读同一条表达式时使用同一份帧数据，重载 INI 后继续计数。`time` 已改为按帧采样，同一帧内反复读取会得到相同结果。`fps` 忽略零间隔和超过一秒的间隔，`frame_time` 仍反映长帧。

直接绘制的 ShaderOverride 和它调用的命令列表在 pre、post 阶段都能读到原绘制参数。即使顶点数或实例数为 0，`draw_type` 仍按实际入口取值。在 Constants、Present 和 Key 中，上表的绘制参数均为 0。和 DX11 一样，索引绘制的 `first_vertex` 先按 32 位无符号数解释，再转换成 float32，例如基顶点 −1 在表达式中读作 4294967296。

直接派发通过 `cs_hash` 和 `match_cs_tN_hash` 命中蒙皮覆盖时，三个线程组参数始终取自游戏的原始 `Dispatch`。即使覆盖段用 `dispatch` 改写实际组数，`post` 赋值也能在派发返回后读到原始组数。普通计算着色器的 ShaderOverride 和命中的 ShaderRegex 也能读取这些参数，包括它们调用的命名列表。即使前面已经发起过额外派发，后续表达式读取的仍是游戏的原始组数。图形绘制和独立 Present 中的线程组数为 0。

`draw_number` 和 `dispatch_number` 分别读取当前游戏命令列表包装器收到的绘制和计算派发调用次数，首个同类调用读到 1。计数在 pre 和 post 命令前更新，零数量、被跳过和未匹配覆盖的游戏调用也计入。Mod 自己发出的绘制和派发，以及绕过包装器的原生调用，不增加这两个数。

各个列表独立计数。对同一对象调用 Reset、ClearState、Present、执行 bundle、重复提交已有列表或按 F10 重载配置时，先前录制的次数仍然保留。新建列表从零开始。独立 Present、按键回调等没有当前游戏录制列表的命令读到 NaN。该值按录制时的 API 调用顺序计算。

游戏直接命令列表中的 Draw 和 Dispatch 覆盖可以读取 `scissor0_left` 到 `scissor15_bottom`。索引范围为 0–15，省略索引时使用 0。未绑定的矩形和无游戏命令列表的独立命令返回 0。Reset 和 ClearState 清除当前列表的记录。

```ini
[Constants]
global $wide = 0

[Present]
if res_height > 0
    $wide = res_width / res_height > 1.7
endif
```

## ExecuteIndirect

已登记的命令签名以 Draw、DrawIndexed 或 Dispatch 结束时，按录制的 API 调用计一次绘制或派发。即使执行上限或计数缓冲区中的值为 0，也计一次。签名类型未知、网格绘制和光线追踪不计入。

`indirect_offset` 取自游戏传入的 `ArgumentBufferOffset`，与计数缓冲区的偏移无关。即使一次调用包含多条命令，读取的也是整个数组的起点。表达式将 64 位字节偏移转换为 float32，较大的偏移可能发生舍入。

### 着色器覆盖与完整命令执行

上述三种已登记的签名支持 `ShaderOverride` 和 `ShaderRegex` 中的完整命令列表语义，包括标量赋值、条件分支、`run = CommandList…`、SRV/CBV/UAV/IA 改绑与绘制后自动恢复、`handling = skip` / `handling = abort`、`CheckTextureOverride` 及自定义绘制/派发（`CustomShader`）。默认在每次录制时运行一次 pre，在游戏 API 返回后运行一次 post（未跳过原调用时）。即使实际执行零条命令，这两个阶段也会运行。签名未知时，两者都跳过。

表达式可读取变量、`draw_type`、`draw_number`、`dispatch_number` 和 `indirect_offset`。间接派发还可读取 `cs` 和三个线程组数。间接绘制可用 `vs`、`hs`、`ds`、`gs`、`ps` 读取[当前图形阶段的着色器索引](./shaders#在命令列表中读取另一个阶段的着色器)，也可读取 `vertex_count`、`index_count`、`instance_count`、`first_vertex`、`first_index` 和 `first_instance`。录制时不回读 GPU 参数，因此这些几何参数和线程组数均为 0。

间接调用中的命名列表也遵守[命令列表](./command-lists.md)的变量作用域。赋值只能写入当前可见的局部变量或已声明且未锁定的全局变量。pre 和 post 分别判断条件，局部变量在 post 中从声明处开始可见，仅在本次调用的两个阶段之间传递。

显式着色器替换只遮蔽对应阶段的正则命令，哈希命令仍可执行。同一正则组命中多个未被遮蔽的图形阶段时，本次调用只运行一次该组的 pre 和一次 post。关闭 `mod_draw_post` 时，间接绘制也跳过 post。

### 蒙皮覆盖

即使普通着色器命令跳过，命中的[蒙皮 TextureOverride](./texture-overrides#计算输出替换) 仍可在录制时运行普通赋值和 `post` 赋值。已登记的间接派发返回 `draw_type = 9` 和参数数组的起始偏移。签名未知时，`draw_type` 和 `indirect_offset` 均为 0。三个 `thread_group_count_*` 始终为 0，实际工作量由 GPU 从游戏的缓冲区读取。
