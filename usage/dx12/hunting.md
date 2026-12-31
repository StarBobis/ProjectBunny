# 定位与导出

随包配置使用**小键盘 0**开启或关闭定位。以下表格列出默认按键。数字均指小键盘，使用时检查 Num Lock。

`[Hunting]` 中的 `hunting` 控制加载后的状态。它在 `[Constants]` 之前读取。

| 配置值 | 加载后的行为 | 命令列表中的 `hunting` |
| --- | --- | --- |
| 0 | 关闭定位，不注册定位、标记和抓帧快捷键。重载、清除用户设置、Mod 总开关（`toggle_mods`）和性能 HUD 快捷键仍可用 | 2 |
| 1 | 立即开启定位，按切换键可关闭 | 1 |
| 2 | 启动时关闭定位，按切换键可开启 | 2 |

DX11 在处理值 0 时会跳过定位热键注册，随后将运行时值设为 2。DX12 沿用这一规则。判断定位是否开启请写 `if hunting == 1`。旧 DX12 配置省略此项时保留现有快捷键，重载时保留当时的开关状态。

## 查找目标

停在目标可见的场景，切换选择，观察哪些物体被跳过绘制。找到目标后复制 Hash。

IB 和 VB 的分母是本轮定位已发现的缓冲区布局数。相同布局的跨帧副本、绑定偏移和同规格的 VB 槽位共用一个条目，选中后一起隐藏。显示和复制使用这个条目首次见到的实际绑定 Hash，可用于原有 `ib` 和 `vb` 匹配。`[Hunting]` 的 `overlay_buffer_hash_lifetime` 默认是 `-1`，保留已发现的候选。设为非负整数可以在指定帧数后清掉未再次提交的候选。`0` 表示未选中，按「上一个」会到末项。

| 目标 | 上一个 | 下一个 | 复制/标记 Hash |
| --- | --- | --- | --- |
| 像素着色器 PS | 1 | 2 | 3 |
| 顶点着色器 VS | 4 | 5 | 6 |
| 索引缓冲区 IB | 7 | 8 | 9 |
| 顶点缓冲区 VB | `/` | `*` | `-` |
| 计算着色器 CS | `.` + 1 | `.` + 2 | `.` + 3 |
| 几何 / 域 / 外壳着色器（GS / DS / HS） | `previous_*`（可配） | `next_*`（可配） | `mark_*`（可配） |
| 渲染目标 RT | `previous_rendertarget` | `next_rendertarget` | `mark_rendertarget` |
| VB 槽位过滤（`vb0`–`vb31` / 全部） | `previous_vertexbuffer_slot` | `next_vertexbuffer_slot` | — |

按**小键盘 `+`**（`done_hunting`）清除当前选中状态，并清空全部类别候选列表重新积累；无操作 60 秒后自动超时退回未选中状态以释放跟踪开销。DX12 支持**同时锁定多类目标**（例如同时选中 PS、IB、VB、GS/DS/HS 与 RT），切换新类别时保留先前已选中的类别与位置，步进采用 `lower_bound` 有序定位；未激活任何类别时保持闲置零额外开销。使用 `previous_vertexbuffer_slot` / `next_vertexbuffer_slot` 可将 VB 搜索范围限定到单个槽位（`vb0`–`vb31`），叠字以 `VB:1/1[slot0]` 标示，底部状态栏实时显示当前 `marking_mode`，页眉同时支持读取 `ShaderFixes` 与命中 `ShaderRegex` 的首行说明文本。`mark_*` 时自动输出基于同一绘制关联统计的 Peer Shader / Buffer 共现标记日志，即使仅启用 `marking_actions = clipboard` 也会检测同哈希文件冲突并刷新 mtime。叠加层支持 5 级严格优先级队列（`Dire` > `Warning` > `WarningMonospace` > `Notice` > `Info`，同级上限 10 槽，避免 `Info` 刷屏挤掉错误告警，`PostNotice` 同步写入日志，`reload_fixes`/`MarkEnd` 清理过时通知）、长文自动折行与 `WarningMonospace` 双宽 CJK 等宽对齐、半透明底框、狩猎文字描边以及动态 Unicode/CJK 字形渲染（同时覆盖通知叠字与性能面板）。

## 标记模式、标记动作与原画面对比

在 `[Hunting]` 中可配置标记方式与标记动作：

```ini
[Hunting]
marking_mode = skip
next_marking_mode = VK_F5
marking_actions = clipboard hlsl asm
show_original = VK_F7
toggle_mods = no_modifiers no_VK_DECIMAL VK_F6
reload_fixes = ctrl VK_F10
```

- **`marking_mode` / `next_marking_mode`**：控制命中当前选中目标时的渲染效果，按 `next_marking_mode` 可在运行期循环切换，且 F10 重载在 INI 值未变时保留当前循环模式：
  - `skip`（默认）：跳过命中的绘制或计算派发（与 DX11 一致，命中绘制仍完整执行所属 `[ShaderOverride*]`/`[TextureOverride*]` 的 pre/post 命令列表与变量赋值，仅抑制原绘制与替换绘制）；
  - `original`：跳过 ShaderFix 与覆盖命令，以游戏原始着色器执行；
  - `pink`：使用派生的洋红色像素着色器 `(1, 0, 1, 1)`（关闭混合）高亮绘制目标；与 DX11 一致，不跳过已选中的计算派发；
  - `mono`：保持正常渲染不跳过；
  - `zero`：使用派生的全零像素着色器 `(0, 0, 0, 0)`（关闭混合）渲染绘制目标；与 DX11 一致，不跳过已选中的计算派发。
- **`marking_actions`**：按下 `mark_*` 标记目标时触发的动作组合（默认 `clipboard hlsl`）：
  - `clipboard`：将目标 Hash 复制到剪贴板（同时检查 `ShaderFixes` 既有文件冲突与刷新 mtime）；
  - `hlsl`：将 DXBC SM4/SM5 着色器自动反编译（固定附带原 ASM 注释）写入 `ShaderFixes/<hash>-<stage>_replace.txt` 并立即做编译校验——若与 `asm` 同用且 HLSL 编译通过，仅保留 `_replace.txt` 避免同哈希自冲突；若反编译或编译失败且启用了 `asm`，自动删除失败的 `_replace.txt`、弹出提示并回退写出含报错注释的 `.txt` 汇编；
  - `asm`：导出着色器汇编或 SM6 DXIL 文本到 `ShaderFixes/<hash>-<stage>.txt`；
  - `regex`：目标命中 `ShaderRegex` 补丁时，在首行添加 `// MANUALLY DUMPED` 标记并保留 RDEF 注释导出补丁后的着色器指令；成功导出新文件后自动解绑该哈希的 `ShaderRegex` 并热重载 `ShaderFixes`；
  - `mono_snapshot`：在下次 Present 叠字合成前捕获当前后缓冲并保存为 `ShaderFixes/<hash>-<stage>.jpg`；
  - `snapshot_if_pink`：与 `mono_snapshot` 合用时，仅在 `marking_mode = pink` 时触发快照。
- **`show_original`**：长按热键（即使 `hunting = 2` 软关闭时也生效）。按住期间临时跳过全部图形/计算 ShaderFix、`ShaderOverride`、`ShaderRegex`、Present 覆盖与间接绘制修改，显示游戏原生画面，松开后立即恢复。
- **`toggle_mods`**：全局 Mod 开关（默认 `no_modifiers no_VK_DECIMAL VK_F6`，即使 `hunting = 0` 也会注册；留空 `toggle_mods =` 可禁用）。按一次暂停全部 Mod 替换钩子（Draw/Dispatch/ExecuteIndirect 覆盖、ShaderFix PSO、PreSkin、Mod 热键与 `[Present]` 命令列表）并在屏幕显示 `MODS: OFF` 提示，同时保留 F8 帧分析、F10 重载与定位功能；再按一次恢复 `MODS: ON`，无需重新加载磁盘资源。
- **`reload_fixes`**：仅重新扫描并热重载 `override_directory` 中的 `ShaderFixes` 着色器文件，不重新解析 `d3dx.ini`，保留运行中的 `[Constants]` 标量、资源池、命令列表、按键与 Preset 状态（使用独立的 `ShaderFix` 代次，不影响 INI 配置代次）；重载时通过与主编译路径一致的 `#include` 与 Unicode 路径编译器立即校验全部扫描到的修复文件，语法或绑定错误第一时间以 `Dire` 级告警显示在叠加层上。
- **`overlay_language`**：控制叠字与通知提示语言，支持 `auto`（默认，按系统语言自动选择）、`zh-CN` 与 `en`，与 DX11 保持一致。

## 更改定位快捷键

在主配置的 `[Hunting]` 段内设置按键，用当前重载快捷键（默认 F10）使修改生效。例如用 Ctrl + 右方向键选择下一个像素着色器，长按每秒前进四项。

```ini
[Hunting]
next_pixelshader = ctrl no_shift no_alt VK_RIGHT
repeat_rate = 4
```

上一个、下一个和标记分别使用 `previous_`、`next_` 和 `mark_` 前缀。目标后缀支持 `pixelshader`、`vertexshader`、`computeshader`、`geometryshader`、`domainshader`、`hullshader`、`indexbuffer`、`vertexbuffer` 与 `rendertarget`；VB 槽位切换使用 `previous_vertexbuffer_slot` / `next_vertexbuffer_slot`。定位开关对应 `toggle_hunting`，清除选择对应 `done_hunting`，模式切换对应 `next_marking_mode`，原画面对比对应 `show_original`，全局 Mod 开关对应 `toggle_mods`，仅重载着色器修复对应 `reload_fixes`。`repeat_rate = 0` 时每次按键只前进一步，标记与单次动作始终每次按键只触发一次。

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

> **注意**：按 `F9` 导出的原版 `<hash>-<stage>.bin` 若继续留在 `ShaderFixes` 目录中，加载器会将其视为显式手工着色器覆盖，并**静默屏蔽**同一着色器上的全部 `[ShaderRegex]`（例如 2D UI 动态替换、反虚化或共享核心链）。排查或分析完成后请及时移走或清理不需要的 `F9` 导出文件并按 `F10` 重载。

## 性能面板

默认按 F11 循环切换性能面板（`Off` → `Overview` → `Buckets` → `Counters` → `TopCommandLists` → `TopCommands`，若当前配置存在隐式 post `CheckTextureOverride` 警告则额外切入 `CtoWarning` 诊断页，无警告时自动跳过；`Counters` 与 `CtoWarning` 页实时汇总生产路径 Mod 操作计数），按 F12 冻结或恢复显示（冻结瞬间若 `[Logging]` 日志已开启，同时将剥离内部列控制符的纯文本报告快照写入 `d3d12_log.txt`，MCP `PROFILE`/`PROFILE_READ` 同理输出纯文本）。对应的配置键为 `monitor_performance` 和 `freeze_performance_monitor`。`TopCommandLists` 与 `TopCommands` 覆盖 Draw、Dispatch、Present、Clear 与 Key 全部执行器并区分 pre/post 及独占耗时，采用全宽行按总耗时降序排行且完整支持 CJK/Unicode，仅在切到对应页时启用命令采样（其余页零开销）；更细粒度的 API 逐项计时需使用 TIMING 版。

`Overview` 顶部显示最近一帧的游戏 FPS、帧间隔和采样窗口平均 FPS。阶段表汇总绘制、派发、`ExecuteIndirect`、网格/光追/工作图、管线状态、图形/计算根参数、描述符堆、资源屏障、命令列表 Reset/Close、Draw/Dispatch 钩子、队列提交/等待/信号、系统等待、Present 与覆盖层文字，列出每帧调用次数、每帧 CPU 耗时和平均单次耗时。各行的 CPU 墙钟时间可能重叠，横杠表示当前窗口没有该行的样本。
