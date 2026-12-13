# 定位与导出

随包配置使用**小键盘 0**开启或关闭定位。以下表格列出默认按键。数字均指小键盘，使用时检查 Num Lock。

`[Hunting]` 中的 `hunting` 控制加载后的状态。它在 `[Constants]` 之前读取。

| 配置值 | 加载后的行为 | 命令列表中的 `hunting` |
| --- | --- | --- |
| 0 | 关闭定位，不注册定位、标记和抓帧快捷键。重载、清除用户设置和性能 HUD 快捷键仍可用 | 2 |
| 1 | 立即开启定位，按切换键可关闭 | 1 |
| 2 | 启动时关闭定位，按切换键可开启 | 2 |

DX11 在处理值 0 时会跳过定位热键注册，随后将运行时值设为 2。DX12 沿用这一规则。判断定位是否开启请写 `if hunting == 1`。旧 DX12 配置省略此项时保留现有快捷键，重载时保留当时的开关状态。

## 查找目标

停在目标可见的场景，切换选择，观察哪些物体被跳过绘制。找到目标后复制 Hash。

IB 和 VB 的分母是本轮定位已发现的缓冲区布局数。相同布局的跨帧副本、绑定偏移和同规格的 VB 槽位共用一个条目，选中后一起隐藏。显示和复制使用这个条目首次见到的实际绑定 Hash，可用于原有 `ib` 和 `vb` 匹配。`[Hunting]` 的 `overlay_buffer_hash_lifetime` 默认是 `-1`，保留已发现的候选。设为非负整数可以在指定帧数后清掉未再次提交的候选。`0` 表示未选中，按「上一个」会到末项。

| 目标 | 上一个 | 下一个 | 复制 Hash |
| --- | --- | --- | --- |
| 像素着色器 PS | 1 | 2 | 3 |
| 顶点着色器 VS | 4 | 5 | 6 |
| 索引缓冲区 IB | 7 | 8 | 9 |
| 顶点缓冲区 VB | `/` | `*` | `-` |
| 计算着色器 CS | `.` + 1 | `.` + 2 | `.` + 3 |

按**小键盘 `+`**（`done_hunting`）清除当前选中状态，并清空全部五类（PS、VS、CS、IB、VB）候选列表重新积累。DX12 同一时刻只跟踪一类目标，切换到另一类目标（例如从 PS 切到 IB）时会重置先前类别的候选和选择，并在下一帧后进入新目标的候选列表。复制 Hash 不会导出着色器文件。

## 更改定位快捷键

在主配置的 `[Hunting]` 段内设置按键，用当前重载快捷键（默认 F10）使修改生效。例如用 Ctrl + 右方向键选择下一个像素着色器，长按每秒前进四项。

```ini
[Hunting]
next_pixelshader = ctrl no_shift no_alt VK_RIGHT
repeat_rate = 4
```

上一个、下一个和复制 Hash 分别使用 `previous_`、`next_` 和 `mark_` 前缀。目标后缀是 `pixelshader`、`vertexshader`、`computeshader`、`indexbuffer` 或 `vertexbuffer`。定位开关对应 `toggle_hunting`，清除选择对应 `done_hunting`。`repeat_rate = 0` 时每次按键只前进一步，复制 Hash 始终每次按键只触发一次。

物理按键的前台窗口限制由 `[System]` 的 `check_foreground_window` 和 `additional_foreground_window` 控制；全局按键暂停由 `[Input]` 的 `input`、`input_disable_mode` 和 `toggle_input` 控制（见[INI 与命名空间](./configuration)）。只需定位与性能 HUD 时，可在 `[System]` 设 `hunting_hud_only = 1` 并重启。

组合键用空格分隔。`no_modifiers` 要求松开 Ctrl、Alt、Shift 和两个 Win 键，`no_VK_DECIMAL` 要求松开小键盘小数点。等号右侧留空可禁用该操作。旧配置省略这些键时沿用原快捷键。也支持 XInput 手柄。例如将 `toggle_hunting` 设为 `XB2_START`，即可用 2 号手柄的 Start 键切换定位。键盘与手柄可以组成同一组合键。

## 导出

| 按键 | 作用 |
| --- | --- |
| F8 | 开启 Hunting 后抓取帧分析与资源 |
| F9 | 抓取并导出帧内着色器到 `ShaderFixes` |
| F10 | 重载 Mod 配置 |
| Ctrl+Alt+F10 | 清除用户设置文件并重载默认配置（`wipe_user_config`，模板默认键） |

帧分析对应 `analyse_frame`，配置重载对应 `reload_config`，清除用户设置对应 `wipe_user_config`（省略键时默认禁用，随包模板配置为 `ctrl alt no_shift VK_F10`）。F9 为 DX12 固定的着色器导出键（不可重绑）。让目标保持可见，按一次后等待完成提示。F8 可能卡顿并产生大量文件；不要连续触发。

F8 输出位于 DLL 旁的 `FrameAnalysis-日期-时间` 目录；F9 输出目录由 `[Rendering] override_directory` 控制，省略时默认落在所加载 `d3dx.ini` 旁的 `ShaderFixes`（无主配置时回退到 DLL 旁），显式留空则禁用 F9 导出。

F9 的汇编或分析输出不等于可直接编辑的 HLSL。导出失败时检查提示、目录权限与日志。

## 性能面板

默认按 F11 循环切换性能面板，按 F12 冻结或恢复显示。对应的配置键为 `monitor_performance` 和 `freeze_performance_monitor`。数据是否可用取决于构建版本；需要详细诊断时使用 TIMING 版。

`Overview` 顶部显示最近一帧的游戏 FPS、帧间隔和采样窗口平均 FPS。阶段表汇总绘制、派发、`ExecuteIndirect`、网格/光追/工作图、管线状态、图形/计算根参数、描述符堆、资源屏障、命令列表 Reset/Close、Draw/Dispatch 钩子、队列提交/等待/信号、系统等待、Present 与覆盖层文字，列出每帧调用次数、每帧 CPU 耗时和平均单次耗时。各行的 CPU 墙钟时间可能重叠，横杠表示当前窗口没有该行的样本。
