# DX12 诊断与兼容性指南

本文面向 DX12 版 `d3d12.dll`（3DMigoto / ProjectBunny）的使用者、Mod 作者与仓库维护者，汇总 **DX12 Hunting、FrameAnalysis、着色器导出与日志、TIMING 版诊断与崩溃自诊断、兼容链（DXGI / DLSS 帧生成 / 外部加载器边界）** 的实际用法、适用条件、默认值与失败路径。

阅读约定：

- 本文所有行为描述均对照**当前仓库源码**（注册、解析与实际消费路径）写成，涉及的源码位置逐条给出，见 [§10 源码证据](#10-源码证据)。
- 仓库里已有的专题报告用相对链接引用，并标注**适用条件**与**历史结论**；历史报告描述的是当时的现场，不等于当前结论。
- 本文**没有**执行任何游戏内测试。凡属"需要在目标游戏里复测"的条目一律标为 *待验证*，不写成已验证结论。
- 使用者视角的操作说明见 [usage/dx12/](../usage/dx12/index.md)；本文是诊断链路的深入版，两者有出入时以本文的源码依据为准。

---

## 1. 功能速查

| 能力 | 触发方式 | 产物 | 适用构建 | 前置条件 |
| --- | --- | --- | --- | --- |
| 定位（Hunting） | 小键盘 `0`（可在 `[Hunting]` 重绑） | 游戏内绿色文字 + 剪贴板 Hash | 全部构建 | `[Hunting] hunting != 0`；按键条件与前台限制按 `[Hunting]`/`[System]`/`[Input]` 判定 |
| 抓帧（FrameAnalysis） | `F8`（`analyse_frame`） | `FrameAnalysis-<日期-时间>\` 目录 | 全部构建 | **必须先开启 Hunting** 且 `[DX12Gates] descriptor_history` 与持续视图记录有效 |
| 着色器导出 | `F9`（固定键） | `[Rendering] override_directory`（默认 `<d3dx.ini 目录>\ShaderFixes\`） | 全部构建 | `override_directory` 非空（Hunting 可关） |
| 重载 Mod 配置 / 清空用户设置 | `F10` / `Ctrl+Alt+F10`（可重绑） | 覆盖层提示 | 全部构建 | 无（`[Input] input_disable_mode = all` 暂停时需先 `toggle_input`） |
| 性能面板（HUD） | `F11` 切换（5 页）/ `F12` 冻结并写日志 | 游戏内叠加文本 + 冻结快照写入 `d3d12_log.txt` | 全部构建 | 无 |
| 本机 MCP 自动化与探针 | `[System] mcp_enabled = 1` + `scripts/dx12-mcp.py` | 完整 MCP 工具集（快捷键、F8、`SHADERS`/`SHADER`、`CUSTOMS`/`CUSTOM`、`PROFILE_*`、`TEXTURE_DHASH`、`LIVE_ARM` 含 `so`/`indirect`、`TRACE_EVENT`/`CHAIN`、蒙皮探针、GPU 时间线、转储解析、共享内存监控） | 全部构建（唤醒追踪与 TIMING 细节仅 TIMING 版） | 本机同账户；监控支持启动前开启 |
| 诊断日志与锁顺序检测 | `[Logging] log_level` / `debug_locks` | `d3d12_log.txt`（4 级日志）+ 叠字/日志锁环告警 | **全部构建**（Release 默认关闭，按 INI 开启；TIMING 默认开启） | `native_passthrough = 0` |
| 卡死看门狗 / DRED / 长等待见证 | 自动 | 日志 | **仅 TIMING 版** | `native_passthrough = 0` |
| 崩溃自诊断 | 崩溃时自动 | `CrashDumps/`（或 `%TEMP%\3Dmigoto-DX12-CrashDumps`）`d3d12_crash_*.txt` + 专用线程 `.dmp` | **全部构建**（TIMING 额外带面包屑环） | `native_passthrough = 0` |

> TIMING 版 = 用 `scripts/build_release_timing_x64.ps1` 构建的 Release（定义 `DX12_RELEASE_TIMING`）。普通 Release 版也已支持 4 级 `[Logging]` 日志、`debug_locks` 死锁环检测、`CrashDumps/` 崩溃转储与 5 页性能 HUD（默认关闭日志以保持零开销）；TIMING 版在此基础上增加热路径 API 分段计时、面包屑环、卡死看门狗与长等待见证。

---

## 2. DX12 Hunting（定位）

### 2.1 开关与前提

- `toggle_hunting`（默认小键盘 `0`）切换 Hunting。开关与游戏内绿色文字是**同一个状态**：不存在"Hunting 开着但文字被隐藏"的中间态（`DX12HuntToggle` 同时翻转 `gHuntingActive` 与运行模式 `DX12RuntimeMode::Hunting` / `Mod`）。
- 打开 Hunting 会清空先前累积的候选集合并提升跟踪代次（`DX12CommandListRuntime::BumpTrackingGeneration`）；日志 `DX12HuntToggle` 记录 `stage=state|hotpath_update|bump_generation`（`DX12PrimeDescriptorHistoryForHunting` 仅在 F8 帧分析路径调用，不在 Hunting 开关处调用）。
- 关闭 Hunting 会清掉热路径开关，但**不会**清理描述符/资源跟踪队列里已经记录的条目。
- **多目标同时锁定状态机**：Hunting 支持同时锁定多个类别（VS / PS / CS / GS / DS / HS / IB / VB / VB 槽位筛选 / RT），切到新类别时保留先前类别的选中位置，闲置时保持零额外开销；默认启用 60 秒无操作自动超时退回、同文件修改冲突告警、Peer Shader/Buffer 标记日志与 `lower_bound` 索引步进。
- 支持完整的 `marking_mode`（`skip`/`original`/`pink`/`mono`/`zero`）、`next_marking_mode`、`marking_actions`（`clipboard`/`hlsl`/`asm`/`regex`/`mono_snapshot`/`snapshot_if_pink`）、`show_original`、`toggle_mods`（F6）与 `reload_fixes`。

DX12 **已完整实现 `[Hunting]` 配置段**（见 `config/d3dx.ini` 与 `src/DirectX12/Config/DX12HuntingHotkeys.h`）：支持 `hunting`（`0`/`1`/`2`，`0` 禁用定位热键并将运行时值设为 `2`）、`overlay_buffer_hash_lifetime`（默认 `-1` 不淘汰，非负整数按未提交帧数过期 IB/VB 候选）、`repeat_rate`（默认 `6` 次/秒，`0` 关闭连发）、`dump_mips`、`analyse_options` 以及 22 个可重绑热键（另含固定不可重绑的 `F9` 着色器导出键，以及 `[Input] toggle_input`）。

### 2.2 按键

内置热键由 `[Hunting]` 中的组合键配置驱动（支持键盘、鼠标与 XInput 手柄），不再写死全局修饰键屏蔽或强制前台：

- 前台检查由 `[System] check_foreground_window`（默认 `0`，允许后台）与 `additional_foreground_window` 控制；
- 输入暂停由 `[Input]` 的 `input`、`input_disable_mode = mods|all`、`toggle_input` 控制；
- 随包模板默认绑定下表按键（`reload_config = no_modifiers VK_F10`、`wipe_user_config = ctrl alt no_shift VK_F10`；若省略 `reload_config`，内置回退才会附加 `no_VK_DECIMAL`）：

| 目标 | 上一个 | 下一个 | 复制 Hash |
| --- | --- | --- | --- |
| 像素着色器 PS | 小键盘 `1` | 小键盘 `2` | 小键盘 `3` |
| 顶点着色器 VS | 小键盘 `4` | 小键盘 `5` | 小键盘 `6` |
| 索引缓冲区 IB | 小键盘 `7` | 小键盘 `8` | 小键盘 `9` |
| 顶点缓冲区 VB | 小键盘 `/` | 小键盘 `*` | 小键盘 `-` |
| 计算着色器 CS | 小键盘 `.` + `1` | 小键盘 `.` + `2` | 小键盘 `.` + `3` |

- `done_hunting`（默认小键盘 `+`）调用 `DX12HuntResetSelection()` → `SetSearchTargetLocked(None)`，**清空全部五类（VS/PS/CS/IB/VB）候选列表并重置当前选择**（并非仅清除 armed 标记）。
- 小键盘 `.` 的匹配由每条绑定自己的 `VK_DECIMAL` / `no_VK_DECIMAL` 决定，可自由改绑；留空即禁用该绑定。

### 2.3 采到的 Hash 是什么

| 类别 | Hash 位宽 | 来源 |
| --- | --- | --- |
| VS / PS / CS | 64 位 | 着色器字节码的 FNV-1a 64（`Fnv1a64`） |
| IB / VB | 32 位 | 按布局归并（`IaSelectionHash`），显示并复制该条目首次观测到的视图内容 Hash（`DX12HashIaBufferContentView`） |

IB/VB 候选按布局归并，同一个网格跨帧副本与同规格槽位会折叠成同一条候选。复制出来的 IB/VB Hash 与 Mod 里 `ib=` / `vb=` 匹配使用的那套值一致，可直接粘贴。

`[Hunting] overlay_buffer_hash_lifetime` 默认为 `-1`（不自动过期，避免已选中隐藏的目标在切换时抖动）；设为非负整数后，未在指定帧数内再次提交的 IB/VB 候选会自动淘汰。

### 2.4 选择的效果与屏幕文本

由于 Hunting 采用单目标状态机，一次仅高亮/跳过当前激活的那个类别（VS、PS、CS、IB 或 VB 之一）：

- armed VS 或 PS：跳过 PSO 里带该 VS / PS 的绘制。
- armed IB：跳过绑定了同布局索引缓冲的索引绘制。
- armed VB：跳过绑定了同布局顶点缓冲的绘制。
- armed CS：跳过 PSO 里带该 CS 的 `Dispatch`。

屏幕叠加文本（`DX12HuntComposeOverlayText`）只显示当前正在跟踪的单一类别位置/总数及其 armed Hash（不会同时出现多个类别同时 armed）。

复制 Hash 走剪贴板（`CF_UNICODETEXT`）：VS/PS/CS 为 16 位十六进制，IB/VB 为 8 位十六进制。没有 armed 选择时提示 `DX12 hunting: no selected hash to copy`；剪贴板写入失败提示 `Copy <目标> hash failed`。**复制 Hash 不会导出着色器文件**，需要文件请用 `F9`。

### 2.5 日志字段

Hunting 相关的日志行（TIMING 版）：

| `func` | 关键字段 | 含义 |
| --- | --- | --- |
| `DX12HuntToggle` | `stage=state\|hotpath_update\|bump_generation`、`enabled` | 开关 Hunting 的各个阶段 |
| `DX12HuntSelect` | `target=VS\|PS\|CS\|IB\|VB`、`selected`、`count`、`hash` | 上下切换候选 |
| `DX12HuntIaStats` | `frame`、`ib`、`vb` | 每 120 个呈现帧统计一次候选数量 |
| `DX12ShaderHunt` | `stage=unregister_command_list`、`commandList` | 命令列表注销 |

### 2.6 失败路径与限制

- 候选是在命令列表**发布**（publish）时才并入全局列表，因此刚出现的对象可能要等一个命令列表结束才会出现在计数里。
- 小键盘按键在 Num Lock 关闭时会被系统当作导航键，务必确认 Num Lock 状态。
- 复制 Hash 依赖剪贴板可用；某些以更高完整性级别运行的进程里剪贴板可能被拒绝，此时只有失败提示，没有降级路径。

---

## 3. FrameAnalysis（`F8` 抓帧）

### 3.1 触发与前提

`F8` 的入口是 `DX12UiActions::RunFrameAnalysisRequest`：

1. **检查阶段门控**：要求 `[DX12Gates] descriptor_history`（及从设备创建起连续的 SRV/UAV 视图记录）有效；否则提示 `"Frame analysis requires continuous SRV/UAV views and descriptor history"`。
2. **检查忙状态**：若已有 F8 抓帧或 F9 着色器导出正在进行，则跳过本次请求。
3. **检查运行模式**：不是 Hunting 模式时失败，写 `func=FrameAnalysisBeginFailed,reason=requires_hunting_mode`，叠加层提示 `Enable Hunting before Frame Dump`，**不会**创建目录。
4. 创建目录 `<d3d12.dll 所在目录>\FrameAnalysis-%Y-%m-%d-%H%M%S`；创建失败写 `func=FrameAnalysisBeginFailed,reason=create_directory_failed`，叠加层提示 `Frame analysis failed: cannot create directory`。
5. 成功则写 `func=FrameAnalysisArmed`，叠加层提示 `Frame analysis armed`，并请求捕获。

捕获窗口通常为 1 个呈现帧；当启用任一资源导出标志且未启用 `hold` 时，对没有提交任何 Draw/Dispatch 的空插帧最多延后 **8** 次实际 Present（非 `DXGI_PRESENT_TEST`），满 8 次仍无提交工作时结束并写入 `FrameCaptureNoSubmittedWork`（`empty_presents: 8`）。

支持通过 `[Hunting] analyse_options`（全局默认）、命令列表 `analyse_options`（按直接 Draw/Dispatch 覆写及 `persist`）、`[Hunting] dump_mips`（默认 `1` 导出完整 mip/数组/立方体）以及命令列表 `dump = [buf|txt|desc|dds|jpg|jpeg|jps|jpg_dds|jpeg_dds|jps_dds] ResourceName` 控制导出内容。

### 3.2 目录结构

```
<d3d12.dll 所在目录>/
└─ FrameAnalysis-2026-12-13-181234/
   ├─ log.jsonl                                     # 帧清单（JSON Lines）
   ├─ cmd-000001-[Section]-ResourceName.{buf|txt|dsc|dds|jpg}  # 命名资源 dump 产物
   └─ deduped/                                      # 去重后的绑定资源文件
      ├─ 1a2b3c4d_5e6f7a8b-DXGI_FORMAT_R8G8B8A8_UNORM[-full|-cube|-top].dds
      ├─ 0a1b2c3d.buf
      ├─ 0a1b2c3d.txt                               # 按语义解码的文本视图（float4 寄存器/十进制索引/输入布局顶点）
      └─ 0a1b2c3d.dsc                               # 启用 desc 时的物理分配描述
```

- 纹理导出为 **DDS**（多 mip/数组/立方体按 `-full`、`-cube`、`-top` 区分文件名）；命名二维文件纹理还支持 `dump = jpg` / `jpg_dds` 生成 JPEG 预览。
- 缓冲区 `.txt` **不是原始十六进制转储**：CBV/SRV/UAV 缓冲按 16 字节 `float4` 寄存器格式输出（`cbN[i].xyzw` / `bufN[i].xyzw`），IB 输出十进制索引，VB 按 InputLayout 解码（仅布局未知时回退 hex+float）。
- 去重键在 Hunting 模式下按"一个 `ID3D12Resource` 只读回一次"归并（对齐 RenderDoc 粒度）；非 Hunting 模式按描述符视图归并。

### 3.3 `log.jsonl`

每行一条 JSON，首行是表头：

```json
{"index":0,"func":"Header","schema":"dx12-fa-log/3","present_count_at_start":12345}
```

主要记录类型（`src/DirectX12/Runtime/DX12FrameAnalysisManifest.h`）：

| `func` | `type` / 位置 | 内容 |
| --- | --- | --- |
| `Header` / `FrameCaptureBegin` / `FrameCaptureEnd` | — | schema 版本、起始 present 计数与 `mcp_qpc` 时间戳 |
| `DrawIndexedInstanced` / `DrawInstanced` / `Dispatch` | `call.draw` / `call.dispatch` | `call_index`、`draw_id` / `dispatch_id`、`cmdlist`、`pipeline_state`、`pso`、`vs` / `ps` / `cs`（16 位十六进制，缺失为 `-`）、`topology`、顶点/索引数、`ib_gpu` / `ib_bytes` / `ib_fmt`、dispatch 的 `groups_x/y/z` |
| `BindIA` | `DX12FrameAnalysisManifest.h` | IA 绑定：`role`（`IB` / `VB`）、`slot`、`resource`、`dim`、`gpu`、`offset`、`bytes`、`stride`、`fmt`、`fmt_name`、`start_index` / `index_count` / `base_vertex`、`state` / `state_known`、`skin_source`、`producer_*`、`file`、`text`、`description`、`file_offset/bytes`、`view_offset/bytes`、`draw_offset/bytes`、`dump_scope`、`dump_is_draw_slice`、`hash` / `hunt_hash` / `file_hash` / `content_hash` / `descriptor_hash` |
| `BindResource` | `DX12FrameAnalysisManifest.h` | 描述符/资源绑定：`bind`、`root`、`range`、`reg`、`space`、`desc`、`kind`、`shader_visibility`、`resource`、`dim`、`width` / `height` / `fmt` / `fmt_name`、`view_dimension`、`first_element`、`num_elements`、`structure_byte_stride`、`buffer_view_offset/bytes`、`gpu` / `offset` / `bytes`、`state` / `state_known`、`enhanced_layout`、`file`、`text`、`description`、`status`、`note`、`hash` / `hunt_hash` / `file_hash` / `content_hash` / `descriptor_hash`、`hash_source` |
| `FileDump` | `DX12FrameAnalysisManifest.h` | 一次成功的资源导出：`status`、`kind`（`texture` / `buffer`）、`file`、`text`、`hash`、`bytes`、`note` |
| `CommandDumpSkipped` | `DX12CustomCompute.cpp` / `DX12AsyncReadback.cpp` | 命名 `dump` 跳过记录（`target`、`occurrence`、`reason`：纹理/描述跳过及录制缓冲回读跳过原因） |

`hash_source` 区分 `content`（TEXTURE2D 读回内容哈希）与 `descriptor_fallback`（拿不到内容哈希时用描述符视图哈希兜底）——两者数值含义不同，不要混用。

### 3.4 资源导出与跳过记录

导出前会先算候选任务，再逐个复制/映射。

> **这批 `func=` 记录的落盘文件**：下面 `func=ResourceDump`、`func=ResourceDumpComputeBindingsCollected`、`func=ResourceCopyResult`、`func=ResourceMapWriteSkipped`、`func=IaBindingPrepareSkipped`、`func=IaBindingAliasSkipped`、`func=IaBindingAliasMissingCanonicalDump`、`func=FrameAnalysisComplete` 都由 `DX12FrameAnalysis::LogJsonFunc` 写出，落到**抓帧目录下的 `log.jsonl`**（`DX12FrameAnalysisState::OpenLogLocked` 打开的那个文件），**不在 `d3d12_log.txt` 里**——请用 `Select-String` 查 `log.jsonl`。只有同名的 `func=DX12ResourceDump` 一行（`"bindings":…,"ia":…,"outputs":…,"frameReadbackBudget":…`）走 `DX12_LOG`，落在 `d3d12_log.txt`。两套记录各自独立：`log.jsonl` 每条都 `fflush`，不会像 `d3d12_log.txt` 的队列那样丢行（后者溢出时才出现 `func=DX12DiagLog,count=N`）。

相关日志：

- `func=ResourceDump,mode=Hunting|Mod,bindings=,ia=,outputs=,frameReadbackBudget=`：`mode` 反映当时的运行模式。
- `func=ResourceDumpComputeBindingsCollected`：计算管线绑定的收集与排队统计。
- `func=ResourceCopyResult,gpuCopy=,readbackOk=,copied=,copyFailed=,directMap=,tasks=,duplicates=`：复制阶段结果。
- `func=FrameAnalysisComplete,...`：收尾汇总，含 `resourceFilesWritten` / `resourceFilesSkipped` / `resourceFilesFailed`。

**失败与跳过路径**（这些是"某个资源没导出"的正常原因，不要当成抓帧整体失败）：

| `func` | `reason` / `note` | 含义 |
| --- | --- | --- |
| `ResourceMapWriteSkipped` | `missing_direct_resource` / `missing_readback` | 源资源或回读堆已失效 |
| `ResourceMapWriteSkipped` | `map_failed` | `Map` 失败，`hr` 字段给出 HRESULT |
| `ResourceMapWriteSkipped` | `exception=0x...` | 映射/写盘过程中触发结构化异常 |
| `IaBindingPrepareSkipped` | `ia_dedupe_key_build_failed` | 索引/顶点缓冲无法构造去重键 |
| `IaBindingPrepareSkipped` | `unresolved_gpu_va` | GPU VA 无法解析到资源；附带 `nearest_begin` / `nearest_end` / `nearest_resource` 供人工定位 |
| `IaBindingPrepareSkipped` | `unsupported_or_no_resource_pointer` | 绑定存在但没有可导出的资源指针 |
| `IaBindingAliasSkipped` | `note=copy_batch_aborted` | 复制批次被中止，别名条目不再写 |
| `IaBindingAliasMissingCanonicalDump` | `note=canonical_dedupe_path_missing` | 去重主条目缺失 |

另外，常规资源转储常量 `frameReadbackBudget`（`DX12ResourceDump.h`）当前恒为 `0`，即绑定资源导出未设置整帧字节上限；命令列表中的录制缓冲 `dump` 则单独受单次 64 MiB、单帧 256 MiB 预算约束。

### 3.5 已知限制

- 只抓 1 帧；帧内的 draw/dispatch 数量可能很大，抓帧本身会明显卡顿并占用磁盘。
- 同一资源可有多个视图（不同偏移/大小），**Hash 相同不等于视图、偏移与用途相同**。
- 缺少某个资源文件时，先查上面的跳过/失败记录，不要直接认定"该资源内容为空"。
- 资源状态（`state`）在无法从创建或 barrier 追踪到观测值时是由推断函数（`InferDescriptorSourceState` / `InferIaBufferSourceState`）补的，此时 `state_known=false`。

---

## 4. 着色器导出（`F9`）

### 4.1 流程与产物

`F9` 不要求 Hunting 开启。流程是"上膛 → 抓下一帧 → 后台线程写文件"：

1. `DX12RequestShaderDump()`：若 `[Rendering] override_directory` 被显式设为空，直接禁用并提示 `F9 shader dump disabled: override_directory is empty`；若已有导出在进行（armed / capturing / running），叠加层提示 `F9 shader dump still running`（不再写旧的 ignored 日志行）。
2. 上膛后叠加层提示 `F9 armed: waiting for next frame`；下一帧开始抓取时提示 `F9 capturing next frame shaders`。
3. 抓到的帧内着色器在独立线程里落盘；线程内异常会被捕获，叠加层提示 `F9 shader dump failed`，**异常码 `exception=0x...` 只出现在 TIMING 版日志里**（日志行 `F9 shader dump failed after exception=0x...`），普通 Release 没有日志文件，异常码完全不可见。

输出目录由 **`[Rendering] override_directory`** 控制（`DX12GetShaderFixesDirectory()`）：省略时默认 `<所加载 d3dx.ini 所在目录>\ShaderFixes`（无主配置时回退 `<d3d12.dll 目录>\ShaderFixes`）；相对路径以 DLL 目录解析；显式留空会禁用 F9 导出。目录无法创建时提示 `F9 shader dump failed: cannot create shader directory`，日志为 `Cannot create F9 shader directory <path>: error=<err>`。

| 文件 | 内容 |
| --- | --- |
| `<16位 hash>-<stage>.bin` | 着色器字节码原始文件，stage 支持全部 8 个阶段：`vs` / `ps` / `cs` / `hs` / `ds` / `gs` / `as` / `ms` |
| `<16位 hash>-<stage>.asm.txt` | 反汇编文本：DXBC 使用 `d3dcompiler_47.dll`（受 `[Rendering] patch_assembly_cb_offsets` 控制），DXIL 使用 `dxcompiler.dll` |
| `ShaderUsage.txt` | 着色器 → PSO 的使用关系 |
| `ShaderAnalysis.txt` | 着色器分析汇总 |
| `PsoResourceSummaryDX12.txt` | PSO 资源摘要 |
| `pso_log.txt` | 帧内捕获的 PSO 明细日志 |

**已存在的同名文件不会被覆盖**，会被计入 `skippedShaders` / `skippedAsm`，状态栏以 `F9 <模式> complete: <n> bin / <n> asm, PSO summary ok|failed` 汇报。

### 4.2 失败路径

| 情况 | 叠加层提示 |
| --- | --- |
| `override_directory` 显式留空 | `F9 shader dump disabled: override_directory is empty` |
| 导出已在进行 | `F9 shader dump still running` |
| 该帧没抓到任何着色器/PSO | `F9 not ready: no frame shaders captured` |
| 内存不足 | `F9 shader dump failed: out of memory` |
| 无法创建线程 | `F9 shader dump failed: cannot start thread` |
| 目录不可用 | `F9 shader dump failed: cannot create shader directory` |
| 导出线程内异常 | `F9 shader dump failed`（异常码只写在 TIMING 版日志的 `F9 shader dump failed after exception=0x...` 里） |

### 4.3 边界

- 导出的 `.asm.txt` 是反汇编（DXBC 汇编或 DXIL LLVM IR），**不等于可直接编辑的 HLSL**；但 DXBC 汇编可复制为 `<hash>-<stage>.txt` 配合 F10 重汇编替换。
- `F9` 抓的是**帧内**用到的着色器，不是缓存里全部着色器。
- DX12 **已完整实现 `ShaderFixes` 替换与 F10 热重载**（`DX12ShaderFixFiles.cpp`、`DX12ShaderFixPipeline.cpp`）：支持 `_replace.bin`/`.bin` 二进制替换、`_replace.txt` HLSL 编译（FXC/DXC）以及 DXBC `.txt` 汇编补丁，见 [DX12-Overrides-and-Shaders.md](DX12-Overrides-and-Shaders.md#6-着色器二进制替换shaderfixes)。

---

## 5. 诊断日志

### 5.1 位置与轮转

- **Release 与 TIMING 全构建均支持 4 级日志**：`DX12DiagLog::ConfigureFromIni` 读取 `[Logging] log_level = disabled | warning | info | debug`（兼容旧式 `calls`/`debug`）。Release 版默认 `disabled`（零开销放松原子短路，不建文件不启写线程），配置非 `disabled` 后即可动态打开写日志；TIMING 版默认开启并附带高频 API 分段耗时与脉冲输出。
- 文件位置 = **已加载的 `d3d12.dll` 所在目录** + `d3d12_log.txt`（`GetModuleFileNameW(DX12RuntimeState::GetModule())` 取目录）。例如把 DLL 放在 `D:\MMTCacheFolder\3Dmigoto\ZZMIDX12\`，日志就在该目录。
- **运行期轮转**：启动时若已存在 `d3d12_log.txt`，先复制成 `d3d12_log_<GetTickCount64()>.txt` 再覆盖（best-effort，两个名字任一构造失败就跳过复制，不动截断路径）。
- **构建期轮转**：构建脚本会把上一份日志轮转为同目录的 `d3d12_log.before_<时间戳>.txt`（见 `AGENTS.md` 与 [交接文档](DX12-DLSSFG-交接文档.md)）。
- 日志很大，**不要整文件读**，用采样或只读尾部。

### 5.2 行格式与写入模型

`d3d12_log.txt` 中并存**两种行格式**（`src/DirectX12/Core/Diag/DX12Diag.h`）：

1. **普通事件行**（`DX12_LOG` / `DX12_LOG_FLUSH` / `DX12_LOG_DEBUG` / `DX12_LOG_TEXT`，经 `NormalizeFields` 写出）：`time=<tick>,func=<name>,key=value,...`（无引号，保留 Windows 路径反斜杠）。
2. **性能汇总与脉冲行**（经 `WriteDirect` 直接写出，**无 `time=` 前缀，字段为带引号 JSON 片段**）：`func=<Name>,"key":value,...`，涵盖 `DX12FramePulse`（仅当 `DX12DiagProf::Enabled() || DX12DiagLog::DebugEnabled()` 时输出）、`DX12FrameTimeline`（60 帧聚合窗口）、`DX12ApiWallTiming`、`DX12HotPathTiming`、`DX12CreateTiming`、`DX12CpuStageTiming`、`DX12ModLockTiming`、`DX12ResidentMaintenance`、`DX12DescriptorShadowTiming`。

调试级日志由 `DX12DiagLog::DebugEnabled()` 门控，可通过 `[Logging] log_level = debug`（或旧式 `calls=1`+`debug=1`）或 MCP 监控 `level="debug"` 开启，控制 `DX12_LOG_DEBUG`、`DX12ExecuteGapDiag`、`DX12WaitStack` 等高频输出。

写入是异步的：每个线程把行追加进自己的 TLS 缓冲（热路径无锁、无分配），缓冲超过 8 KB 或显式 Flush 时整块发布给队列；队列上限 8192 行，**溢出被丢弃的行数**会以 `func=DX12DiagLog,count=<N>` 单独记一行——出现这一行就说明日志有缺口，不要把缺口当成"没有发生"。

写线程在事件上等待，超时 100 ms 轮询；帧汇总的合并、排序与格式化全部在写线程上完成，不发生在渲染线程的 Present 里。

### 5.3 常用检索

```powershell
# 只看尾部
Get-Content .\d3d12_log.txt -Tail 200

# 找失败/告警
Select-String -Path .\d3d12_log.txt -Pattern 'failed|unsupported|warning|error' | Select-Object -Last 50

# 崩溃自诊断（仅 TIMING 版）
Select-String -Path .\d3d12_log.txt -Pattern 'func=DX12Crash'

# 交换链创建结果（DLSS 帧生成重建时重点看）
Select-String -Path .\d3d12_log.txt -Pattern 'func=DX12SwapChainCreate'
```

常用 `func` 前缀速查：

| 前缀 | 含义 |
| --- | --- |
| `DX12Config` | 配置文件路径与加载结果 |
| `DX12ModRuntimeReload` | `F10` 重载：`status=begin_sync\|done_sync\|skipped` |
| `DX12Hunt*` / `DX12ShaderHunt` | Hunting 状态与选择 |
| `DX12SwapChainCreate` / `DX12SwapChainBoundary` | 交换链创建与包装边界 |
| `DX12BootstrapWarning` | 代理边界告警（例如设备未被拦截） |
| `DX12FrameLatency` | 帧延迟可等待对象 |
| `DX12LongWait` | 长等待见证 |
| `DX12FreezeWatchdog` / `DX12ThreadStack*` | 卡死看门狗与线程栈快照 |
| `DX12Crash*` | 崩溃自诊断 |
| `DX12ExecuteGapDiag` | 提交间隔（墙钟 + 线程 CPU） |

> **两套日志不要混查**：上表的前缀全部属于 `d3d12_log.txt`（仅 TIMING 版存在）。抓帧产生的 `func=ResourceDump` / `BindResource` / `BindIA` / `FileDump` / `FrameAnalysisComplete` 等记录属于**抓帧目录下的 `log.jsonl`**，用
> `Select-String -Path .\FrameAnalysis-*\log.jsonl -Pattern 'BindResource'` 查。
> 去 `d3d12_log.txt` 里搜这些 `func=` 不会有结果（普通 Release 更是连日志文件都没有）。

### 5.4 日志分析脚本（已知格式漂移）

仓库中的 `scripts/analyze-dx12-log.ps1` 仍按旧版无引号 `key=value` 格式及已移除的 `category=preskin_bind_cache`（`hits=`）字段编写，且将 60 帧聚合窗口的 `DX12FrameTimeline` 当作单帧处理。面对当前 `WriteDirect` 写出的 `"key":value` 汇总行，脚本现有正则无法直接提取有效数值；分析当前 TIMING 日志建议直接检索 `d3d12_log.txt` 或使用 MCP 工具（`dx12_profiling`、`dx12_gpu_timeline`、`dx12_submit_wake_trace`、`dx12_log_tail`）。脚本内注释提及的 `docs/log-analysis-guide.md` 亦不存在。

---

## 6. TIMING 版诊断

### 6.1 构建与代价

```powershell
.\scripts\build_release_timing_x64.ps1
```

它调用 `scripts/build-cmake.ps1 -ReleaseTiming`，打开 `DX12_RELEASE_TIMING` 选项（`src/DirectX12/CMakeLists.txt`），从而定义 `DX12_RELEASE_TIMING` / `DX12_TIMING_BUILD`。

TIMING 版在热路径上插入了 QPC 计时、每帧计数、看门狗、wait 钩子等。**不要用 TIMING 版测帧率**，它只用来读分段耗时日志；游戏内体验请用普通 Release 版。

TIMING 专属（普通 Release 里不编译或零开销关闭）：

- 高频 API 分段计时与面包屑环（`DX12CrashBreadcrumb()` 在非 TIMING 版为空内联）。
- wait 钩子（`DX12WaitHooks`）、卡死看门狗（`DX12FreezeWatchdog`）、长等待见证线程。

Release 与 TIMING 共享：

- 崩溃自诊断：`Core/Diag/DX12CrashReport.cpp` 已在全部构建中编译，包含模块版本（`MigotoDx12FileVersionString()`）、DLL 钉住与独立工作线程 `MiniDumpWriteDump`（优先落盘 `<DLL 目录>\CrashDumps`，不可写时回退 `%TEMP%\3Dmigoto-DX12-CrashDumps`）。
- 4 级 `[Logging]` 文件日志与 `[Logging] debug_locks` 锁顺序环检测。

### 6.2 性能面板（F11 / F12）

- `F11` 循环切换模式。当前源码共 5 页：**Off → Overview → Buckets → Counters → TopCommandLists → TopCommands**（`DX12ProfilingHud::Mode` 枚举），页码写在标题行里，截图即可自证是哪一页；`TopCommandLists` 与 `TopCommands` 采用全宽行按总耗时降序排行，仅在切到对应页时才开启命令列表采样（其他页零开销）。
- `F12` 冻结/恢复显示：探针继续采样，屏幕上数字停住方便读数；**冻结瞬间若日志已开启，会自动把当前完整报告快照写入 `d3d12_log.txt`**。
- 聚合窗口按**帧数**而不是墙钟计（`kWindowFrames = 60`，下限 30 帧，20 fps 兜底约 3 秒）。按帧计数是刻意的：按毫秒计会让 `max` 随帧率漂移。
- 面板是 **Release 也有的功能**。在 **TIMING 版**中，仅 `FrameTelemetryEnabled()`（帧时间遥测）无条件开启；逐调用 API 明细采样由 `DX12DiagProf::Enabled()`（即 `DX12ProfilingHud::IsEnabled() || sBackgroundTimings`）门控，HUD 关闭时需通过 `[System] timing_background = 1` 或 MCP `dx12_timing_background` 开启才会采集明细。
- HUD 首行会写明当前构建的时间戳（`DX12BuildStamp`），用来判断"截图是不是带修复的那个构建"。

### 6.3 卡死看门狗、DRED 与长等待见证

**看门狗**（`DX12FreezeWatchdog`，TIMING 专属）在 `DX12ModBeginFrame` 与 `DX12ModOnQueueSubmit` 处刷新心跳，每 250 ms 轮询一次，停顿达到 `1500 ms` 阈值（`kReportAfterStallMs` / `kStackCaptureAfterStallMs`）时：

1. 先调 `DX12DbgHelpHooks::Rescan()`——晚于安装时刻加载的 dbghelp/symsrv 副本是唯一能靠"扫模块"化解的卡死源。
2. 写 `func=DX12FreezeWatchdog,event=stall` 与 `event=locks`（探测 7 把锁状态）。若 `GetDeviceRemovedReason()` 返回失败，额外查询 DRED（`ID3D12DeviceRemovedExtendedData1`）并输出 **`DX12Dred`**（含 `present`、`removed`、`breadcrumbs`、`pageFault`、`pageFaultVa` 及最多 8 条 `event=incomplete_list`）。
3. 抓一次全线程栈（上限 256 线程、每线程 32 帧、512 模块）：先写 `DX12ThreadStackSummary`，再逐帧写 `DX12ThreadStack`（仅模块与偏移）；展开异常时写 **`DX12ThreadStackTruncated`**（`threadId`、`frames`、`exception=0x...`）。写线程自身会被跳过。

`stage` 字段来自 `DX12MarkStage`，除帧边界标记外还包含 `queue_execute_enter/leave`、`execute_present_enter`、`pending_present_check`、`frame_var_collect/apply`、`hunt_overlay_begin/done`、`tex_uploaded`、`tex_srv_create/created`、`tex_hash_cache/cached`、`drawsrv_resolve/resolved`、`element_record`、`key_press_sink`、`begin_frame`、`key_bindings`、`pre_skin_clear` 等。

**长等待见证**（`DX12LongWait`，TIMING 专属，阈值 `1200 ms`，最多 32 槽 × 4 句柄）由 `DX12WaitHooks`（拦截 `kernel32.dll` 的 5 个等待导出：`WaitForSingleObject`、`WaitForMultipleObjects`、`WaitForSingleObjectEx`、`WaitForMultipleObjectsEx`、`SignalObjectAndWait`，同时为 `DX12SubmitWakeTrace` 提供事件）驱动，但长等待记录当前仅覆盖 `WaitForSingleObject` 与 `WaitForMultipleObjects`（不覆盖 `*Ex` 与 `SignalObjectAndWait`）。匹配 Fence / 帧延迟对象时的 24 帧堆栈 `DX12WaitStack` 仅在 `DX12DiagLog::DebugEnabled()` 开启时输出。

```
func=DX12LongWait,event=blocked,api=WaitForMultipleObjects,threadId=<T>,elapsedMs=<N>,waitMs=<M>,count=<n>
func=DX12LongWait,event=handle,api=WaitForMultipleObjects,slot=0,handle=<H0>
```

拿到句柄后反查同目录日志里的其它事件（`DX12FrameLatency`、`DX12WaitableObject` 等）即可判断是 GPU 没完成还是 CPU 没 signal。等待钩子对**小于 50 ms 且句柄未被跟踪**的等待直接跳过测量（`CanSkipMeasurement`），短轮询不付记账开销。

### 6.4 崩溃自诊断

TIMING 版在 `DX12Runtime::Initialize` 里、`DX12DiagLog::Open()` 之后、**任何 D3D12 对象创建之前**安装未处理异常过滤器（`DX12CrashReportInstall`，当 `[System] native_passthrough = 1` 时跳过安装），并把"让写线程先停机"的回调交给报告器（`DX12CrashReportSetLogQuiesce(&DX12DiagLog::QuiesceForCrash)`）。

两个组成部分：

1. **面包屑环**：512 条定长记录（作用域名指针、线程 ID、tick），挂在每个被打点的 `Api.*` / `Create.*` / `Stage.*` 包装器入口上，热路径无锁无分配。
2. **崩溃报告**：异常记录、寄存器、按本地 PDB 符号化的栈（展开失败记 `status=unwalkable`）、全部线程的 RIP、面包屑尾巴，以及一份含 `MiniDumpWithFullMemoryInfo` 和最多 576 KiB 栈 PC 可执行页的 minidump（供 MCP `dx12_crash_dump_regions(view="virtual")` 与 `dx12_crash_dump_read` 离线解析）。

报告字段：

| `func` | 关键字段 |
| --- | --- |
| `DX12Crash` | `event=detected`、`event=report_done`、`mode=log\|separate_file`、`file` |
| `DX12CrashRecord` | `code`、`flags`、`address`、`where`、`access`、`accessAddress` |
| `DX12CrashContext` | 崩溃线程的全部寄存器 |
| `DX12CrashStack` | `threadId`、`frame`、`address`、`where`、`symbol`、`line`（或 `status=unwalkable`） |
| `DX12CrashThread` | 其它线程当时的 `rip` / `where` / `faulting` |
| `DX12CrashBreadcrumb` | `seq`、`ageMs`、`threadId`、`crashThread`、`scope`；以及 `event=summary` 的 `written` / `kept` / `capacity` |
| `DX12CrashDump` | `status=ok\|create_failed\|write_failed\|path_too_long\|retry_core_streams`、`bytes`、`path` |
| `DX12CrashCode` | `event=requested`、`address`、`bytes`、`fnv1a`、`where`（崩溃地址处的代码字节） |

**落盘位置的选择**：报告默认追加到 `d3d12_log.txt` 尾部（`mode=log`）；若写线程在 500 ms 内停不下来或 `d3d12_log.txt` 无法打开，则改写独立的 `d3d12_crash_<YYYYMMDD-HHMMSS>.txt`（`mode=separate_file`，与同名 `.dmp` 均可经 MCP `dx12_log_tail` / `dx12_crash_dumps` 读取）。

**文件名**：报告正文与 minidump **同目录、同时间戳**——`d3d12_crash_<YYYYMMDD-HHMMSS>.txt` 与 `d3d12_crash_<YYYYMMDD-HHMMSS>.dmp`（源码 `DX12CrashReport.cpp` 里两处拼接共用同一个 `stamp`，格式 `%04u%02u%02u-%02u%02u%02u`）。该目录就是日志所在目录。

**边界**：

- 报告是**进程内**写的：`MiniDumpWriteDump` 会短暂挂起其它线程；崩溃线程若卡在堆锁里，报告可能不完整，因此报告正文先落盘、转储最后写。
- 只有**本模块**的栈帧能解析出函数名与源码行；`D3D12Core.dll` / 驱动只有"模块+偏移"（符号服务器路径被 [§6.5](#65-dbghelp--symsrv-加固) 的加固层挡住）。
- 每个进程只报一次（第二个崩溃线程不重复写，但仍走链式调用，引擎自带的崩溃上报不受影响）。
- 面包屑环允许读到一条撕裂记录（诊断用途，不是有依赖的数据结构）。
- 崩溃发生在 `DX12Runtime::Initialize` 之前（连 `D3D12CreateDevice` 都没走到）时没有报告。
- 报告刻意不依赖运行时状态，因此**不含 present 计数**；需要帧信息时看面包屑的 `ageMs` 与日志里最后的 `Present.*` 行。

完整设计与回归验证见 [DX12-崩溃自诊断.md](DX12-崩溃自诊断.md)。

### 6.5 dbghelp / symsrv 加固

`DX12DbgHelpHooks` **在非 `native_passthrough` 构建里都安装**（`native_passthrough = 1` 在启动 `WorkerThread` 前提前返回，不安装此钩子）。正常模式下 `WorkerThread` 无条件调用 `DX12DbgHelpHooks::Install()`，并循环 200 次 × 50 ms 以覆盖"游戏晚加载 dbghelp"的情况。它做两件事：

1. **搜索路径消毒**：`SymInitialize` / `SymInitializeW` / `SymSetSearchPath` / `SymSetSearchPathW` 的搜索路径里的 `srv*`、`symsrv*`、含 `://` 的 token 被剥掉，符号服务器相关环境变量一并清理。
2. **取数出口打桩**：symsrv 的 16 个取数导出（`SymbolServer*` / `SymbolServerPing*` / `SymbolServerStore*`）全部桩成"立即失败"。

原因是实测过的：某些引擎在开帧生成等时刻会做一次原生栈符号化，dbghelp 带着符号服务器路径去取 PDB，symsrv 走 wininet 做**无超时**网络请求，把渲染线程钉死在用户态。

> 这两个缺陷的历史定位过程、证据与"不要重复走的方向"见 [DX12-DLSSFG-交接文档.md](DX12-DLSSFG-交接文档.md)（该文档顶部有明确的"旧结论已被推翻"说明）。

### 6.6 本机 MCP 自动化、逐阶段门控与实时蒙皮探针

DX12 内置本机命名管道 MCP 服务（`\\.\pipe\ProjectBunny-DX12-<pid>`，仅限同 Windows 账户，`[System] mcp_enabled = 1` 开启，支持 F10 热重载）以及启动前共享内存监控（`Local\ProjectBunny-DX12-Monitor-v1`，4096 条环形记录），配套 `scripts/dx12-mcp.py`（共暴露 62 个 `dx12_*` 工具）、`scripts/dx12-draw-plan.py` 与 `scripts/dx12_minidump.py`：

- **运行时控制与配置检查**：`dx12_discover`、`dx12_status`、`dx12_stage_gates`（核对 `[DX12Gates]` 46 个开关的请求值与生效值）、`dx12_recording_variants`（0–2047 录制变体位掩码）、`dx12_hotkeys`、`dx12_hotkey`、`dx12_reload`、`dx12_hunting`、`dx12_profiling`、`dx12_command_lists`、`dx12_command_list`、`dx12_custom_buffers`、`dx12_custom_buffer`、`dx12_shaders`、`dx12_shader`。
- **帧抓取、定点读回与贴图 dHash**：`dx12_capture`（支持 `metadata_only=true`）、`dx12_capture_status`、`dx12_capture_cancel`、`dx12_calls`、`dx12_bindings`、`dx12_capture_bytes`、`dx12_capture_save`、`dx12_frame_analysis_files`、`dx12_frame_analysis_read`、`dx12_frame_timeline`、`dx12_draw_plan`、`dx12_live_capture`、`dx12_gpu_readback`、`dx12_texture_dhash`、`dx12_live_capture_status`、`dx12_live_capture_cancel`、`dx12_live_capture_bytes`。
- **资源上传溯源、GPU 时间线与提交唤醒追踪**：`dx12_resource_trace*`（配合 `[System] mcp_trace_startup_frames` 覆盖首个 Present 前上传）、`dx12_command_list_execution`、`dx12_gpu_timeline*`、`dx12_submit_wake_*`（TIMING 专属）、`dx12_timing_background`。
- **实时蒙皮与索引绘制探针（`DX12SkinProbe.cpp`）**：`dx12_skin_probe`、`dx12_skin_probe_status`、`dx12_skin_probe_results`（`draws`/`preskins`/`shaders` 三段，含静态 PSV0+RDEF 反射绑定与候选 DX11 哈希桥接）、`dx12_skin_probe_clear`，兼容 `descriptor_native_palette_views = 1`。
- **启动/卡死监控与崩溃转储解析**：`dx12_monitor_start`、`dx12_monitor_poll`、`dx12_monitor_stop`、`dx12_log_tail`、`dx12_crash_dumps`、`dx12_crash_dump_state`、`dx12_crash_dump_regions`、`dx12_crash_dump_read`。

完整参数与操作流程见 [DX12 MCP 自动化与资源追踪](../usage/dx12/mcp.md)。

---

## 7. 兼容链

### 7.1 外部加载器边界（进程门）

`d3d12.dll` 是**代理 DLL**：它按名字被外部加载器注入目标进程，再转发到系统 `d3d12.dll`。第一道关卡是进程门 `D3D12ProcessGateUtils::Evaluate`，它读 `<d3d12.dll 所在目录>\d3dx.ini` 的 `[Loader]` 段：

**判定顺序**（`D3D12ProcessGateUtils::Evaluate`）：

1. **先读 `d3dx.ini` 的 `[Loader]` 段**。读不到该段，或该段里 `target` 与 `loader` 都没写 → 走第 3 条；读到 → 走第 2 条。
2. **存在 `[Loader]` 段时**：
   - 进程路径匹配 `target` → 允许，**运行完整运行时**（`role = target`）。
   - 否则，进程名匹配 `loader`，**或**（DLL 与进程同目录 **且** 进程名为 `Run.exe`）→ 允许，**仅引导**（`role = bootstrap`）。
   - 否则 → **拒绝**（`role = reject`，reason = `rejected by configured loader target`）。
3. **不存在 `[Loader]` 段时**：DLL 与进程同目录 → 允许，**运行完整运行时**（`role = target`，reason = `same directory proxy fallback`）；不同目录 → **拒绝**（reason = `no configured target and not same directory`）。

> "同目录 + `Run.exe`"这条**只在存在 `[Loader]` 段时**才可能被判成 `bootstrap`；没有 `[Loader]` 段时，同目录一律走第 3 条，得到的是 `target`（完整运行时）。

判定结果（**允许与拒绝都会写**）会进 `OutputDebugStringW`：

```
[Bunny-D3D12Gate] deny role=reject: pid=1234 process=… module=… target=… loader=… config=… reason=rejected by configured loader target
```

路径发现失败（模块路径过长、进程路径过长、缺少分隔符等）一律按**拒绝**处理——宁可拒绝，也不要拿截断路径去比目录。

**进程门读取的字段**：`target` / `targets`（支持 `|` 分隔多个目标）、`loader` 与 `check_target_even_without_loader`（自动规范化 `\\?\` 与 `\\?\UNC\` 路径前缀，未配置 `loader` 且 `check_target_even_without_loader = 0` 时放行 DLL 目录及其子目录进程，并放行 `rundll32.exe` 为 `bootstrap`）。`config/d3dx.ini` 的 `[Loader]` 段里还有 `module`、`launch`、`require_admin`、`delay`，它们**只给外部加载器（XXMI Launcher）使用，本仓库不解析**。

### 7.2 D3D12 代理

- 真实实现默认从 `%SystemRoot%\System32\d3d12.dll` 加载（`D3D12ProxyRuntime::LoadRealD3D12`）；若 `[System] proxy_d3d12` 配置了自定义代理 DLL（如挂链的其它 `d3d12` 包装器），会优先解析并转发到该路径，同时具备**自加载递归保护**（指向本 DLL 自身或加载失败时自动回退至 `System32\d3d12.dll`）。并缓存 `D3D12CreateDevice`、`D3D12GetDebugInterface`、根签名序列化等导出。
- `D3D12CreateDevice` 成功之后才包装设备；失败时原样返回 HRESULT。
- 代理导出函数本身也是打点对象（日志里 `D3D12CreateDevice,event=enter|leave,…,wrapped=true|false`），可以直接判断"设备到底有没有被拦截"。

### 7.3 DXGI 钩子

`DXGIHooks::Install()` 对 `dxgi.dll` 的三个导出打补丁：`CreateDXGIFactory`、`CreateDXGIFactory1`、`CreateDXGIFactory2`。若 `dxgi.dll` 尚未加载，本次安装会被推迟（由 worker 线程重试），日志为 `dxgi.dll is not loaded yet; DXGI wrapper bootstrap deferred`。

工厂被包装后，`CreateSwapChainForHwnd` / `CreateSwapChain` / `CreateSwapChainForCoreWindow` 才会走我们的包装路径。

### 7.4 交换链边界（Mod 生效的前提）

`WrapCreatedSwapChain` 的判定只有一条：**传入的 device 必须是我们包装过的**（`DX12Wrapper::Unwrap(device) != device`）。

| 情况 | `DX12SwapChainBoundary` 的 `mode` | 后果 |
| --- | --- | --- |
| device 是包装过的 | `wrapped` | `modInterception=active`，交换链被包装，Mod 生效 |
| device 是包装过的但包装失败 | `wrap_failed` | Mod 不生效 |
| device 是**原生**的 | `native_passthrough` | 交换链保持原生；同时写 `DX12BootstrapWarning,reason=unwrapped_swapchain_queue,action=load_proxy_before_device_creation,note=DLL_loaded_does_not_mean_D3D12_device_intercepted` |

> **"DLL 已被加载"不等于"D3D12 设备已被拦截"**。若代理注入晚于 `D3D12CreateDevice`，整个 Mod 链路就是旁路状态——此时画面正常、INI 正常、没有报错，但替换一条都不生效。排查"Mod 完全没反应"时先在日志里搜 `DX12SwapChainBoundary` 与 `DX12BootstrapWarning`。

### 7.5 DLSS 帧生成

帧生成会**重建交换链**，请求里带一组 DXGI 标志位。现场日志里的 `flags=0x842` 按 Windows SDK 的 `DXGI_SWAP_CHAIN_FLAG_*` 定义（`dxgi.h`：`ALLOW_MODE_SWITCH = 0x2`、`FRAME_LATENCY_WAITABLE_OBJECT = 0x40`、`ALLOW_TEARING = 0x800`）分解为 `0x800 | 0x40 | 0x2`，即 `ALLOW_TEARING | FRAME_LATENCY_WAITABLE_OBJECT | ALLOW_MODE_SWITCH`。

> 这些标志位**由 DLSS / 游戏侧请求，本仓库不设置它们**：`src/DirectX12/Presentation/DX12FactoryWrappers.h:329-334` 只把调用方传入的 `pDesc->Flags` 原样记进日志（`"flags":"0x%x"`）。
>
> `docs/DX12-DLSSFG-交接文档.md:153` 把 `0x842` 写成 `FRAME_LATENCY_WAITABLE_OBJECT (0x40) | ALLOW_TEARING (0x800)`——两者相加是 `0x840`，不含 `0x2`，**该历史文档此处数值有误**；本文按 SDK 头文件更正。该历史文档不在本轮可写范围内，未做修改。

相关探针：

- `func=DX12SwapChainCreate,api=CreateSwapChainForHwnd,hwnd=,width=,height=,format=,buffers=,sampleCount=,flags=,swapEffect=`：每次创建一行，**在调用前**就写出参数（调用卡住时不会有事后日志）。
- `func=DX12SwapChainCreate,event=result,api=CreateSwapChainForHwnd,hr=0x…,swapchain=…`：**返回后的真实 HRESULT**。注意旧的 `swapchain_create_return` 标记只表示"调用返回了"，不代表成功——判断成功只看 `event=result` 的 `hr`。
- `func=DX12FrameLatency,event=get_waitable,swapchain=,handle=`：`GetFrameLatencyWaitableObject` 的句柄与交换链身份配对。

历史结论（**均为历史现场，不是当前结论**）：

- [DX12-DLSSFG-交接文档.md](DX12-DLSSFG-交接文档.md) 顶部已写明旧结论被推翻："交换链创建成功"、"只能继续查等待句柄"都不成立；`STATUS_BREAKPOINT` 也不能单独证明引擎触发了卡死检测。该文档保留作历史记录。
- 当前定位与修复见 [DX12-DLSSFG-修复报告.md](DX12-DLSSFG-修复报告.md)：绘制缓存持有旧原生交换链的 QI 引用、wrapper 销毁时未失效缓存，导致旧 flip-model 交换链继续占用 HWND，帧生成创建替代交换链失败（游戏侧 `CreateSwapChainForHwnd failed (80070005)`）。
- 修复报告中的验证是 WARP / DXGI 层面的回归测试与构建部署核对，**游戏内 DLSS 帧生成复测仍需用户完成**（报告里给出了复测步骤）。本文不把该复测写成已完成。

### 7.6 与 DX11 配置的兼容边界

DX12 已支持 `[Hunting]`、`[Input]`、`[System]`（11 键）、`[Rendering]`（13 键）、`[Logging]`（debug 门控）、`[Preset*]`、文件纹理 `[Pool*]`、缓冲 `->Region`、`store`/`dump`/`clear`/`analyse_options` 以及 DXBC/DXIL `ShaderRegex`；尚未迁移的扩展语法（如 `[Device]`、动态槽、槽范围、非文件纹理池、`[Filter*]` 等）见 [DX11 配置迁移范围](../usage/dx12/compatibility.md) 与 [DX12 功能对齐进度](DX12-Parity.md)。

---

## 8. 已知限制

**功能边界**

- `F8` 抓帧**必须先开 Hunting** 且 `descriptor_history` 持续有效，否则报错不建目录。
- `F8` 只抓 1 帧（对无绘制插帧最多顺延 8 次 Present）；`F9` 只抓帧内用到的着色器。
- 复制 Hash 不导出文件；`F9` 导出的 `.asm.txt` 是反汇编文本（非 HLSL，但 DXBC 汇编可复制为 `.txt` 配合 F10 重汇编）。
- `dump` 命令目前针对命名资源（不含直接绑定槽或资源区间）；`clear` 仅限命名可写缓冲；`store` 仅限驻留上传缓冲与游戏上传 CBV。
- Hunting 的 IB/VB Hash 按布局归并；跨不同布局的视图不通用。

**构建边界**

- 普通 Release **不写日志**、**没有**崩溃自诊断、**没有** wait 钩子、卡死看门狗与提交唤醒追踪。
- TIMING 版会改变热路径时序，**不能**用来测帧率；游戏内卡死阈值敏感的对比实验要用普通 Release（或 `[System] native_passthrough = 1` 原生基线）做对照组。
- 非 TIMING 版的本地诊断有 HUD 叠加层（3 页 + 冻结）和大部分 MCP 工具。

**兼容边界**

- 代理注入晚于 `D3D12CreateDevice` 时整条 Mod 链路旁路（`native_passthrough`），且**不会报错**。
- 进程门拒绝时（`role=reject`）不会加载运行时，只能从 `OutputDebugString` 里看到原因。
- `ShaderFixes` 替换与 F10 热重载要求字节码与游戏原始根签名、相邻阶段签名兼容（不兼容时按回退链路退回上一次有效替换、正则补丁或游戏原着色器）。
- `d3d12.dll` 只代理系统 `d3d12.dll`；游戏若自带或使用第三方 D3D12 运行时，代理边界之外的行为不在本仓库控制范围内。

**分析边界**

- 崩溃报告只有本模块的帧能解析符号；其它模块只有"模块+偏移"。
- 线程栈快照只有模块与偏移，没有符号。
- `frameReadbackBudget` 当前恒为 0，没有按字节截断。
- 日志队列溢出会丢行（以 `func=DX12DiagLog,count=N` 提示），丢行之后不能断言"某事件没发生"。
- 交换链重建、资源回读都会带来停顿；不要把抓取期间的停顿当成正常帧率。

---

## 9. 已有报告索引

以下都是仓库内既有文档，本文按需引用；每份的**适用条件**与**历史结论属性**见各文档开头。

| 文档 | 内容 | 适用条件 |
| --- | --- | --- |
| [DX12-崩溃自诊断.md](DX12-崩溃自诊断.md) | TIMING 版崩溃自诊断的设计、报告格式、日志写线程交接、回归验证、已知边界 | 仅 TIMING 版；验证用的是仓库内崩溃子进程脚本 |
| [DX12-DLSSFG-交接文档.md](DX12-DLSSFG-交接文档.md) | 帧生成卡死、闪退的排查记录及探针清单 | 历史记录，当前结论见修复报告 |
| [DX12-DLSSFG-修复报告.md](DX12-DLSSFG-修复报告.md) | 交换链重建失败（`80070005`）的定位与修复、WARP 回归用例、用户复测步骤 | 修复与 WARP 回归已验证；**游戏内帧生成复测待用户完成** |
| [DX12-Mod性能优化报告.md](DX12-Mod性能优化报告.md) | Mod 路径的性能优化 | 性能结论只在其自身条件下成立 |
| [DX12-RemainingHotspots-20260918.md](DX12-RemainingHotspots-20260918.md) | 剩余热点 | 快照式结论，随代码变化失效 |
| [DX12-描述符复制范围缓存优化报告.md](DX12-描述符复制范围缓存优化报告.md) | 描述符复制范围缓存优化 | 同上 |
| [DX12-DrawIndexedInstanced优化报告.md](DX12-DrawIndexedInstanced优化报告.md) | `DrawIndexedInstanced` 路径优化 | 同上 |
| [DX12-NonCopyDescriptor优化报告.md](DX12-NonCopyDescriptor优化报告.md) | 非拷贝描述符优化 | 同上 |
| [wolong-model-load-crash-20260919.md](wolong-model-load-crash-20260919.md) | 模型加载崩溃调查 | 单次现场 |
| [wolong-startup-crash-20260919.md](wolong-startup-crash-20260919.md) | 启动崩溃调查 | 单次现场 |
| [ini-language-extensions/logging.md](ini-language-extensions/logging.md) | INI 语言扩展的日志相关约定 | 与 DX11 语义对齐的扩展 |
| [usage/dx12/](../usage/dx12/index.md) | 使用者视角的 DX12 文档 | 速查；与本文冲突时以本文的源码依据为准 |

---

## 10. 源码证据

本文结论对应的源码位置：

| 主题 | 位置 |
| --- | --- |
| 快捷键注册与消费 | `src/DirectX12/Resources/DX12RuntimeControl.h`（`DX12UiActionBits`、`DX12UiActions::PollKeyboard` / `Consume` / `RunFrameAnalysisRequest`） |
| 运行时初始化、日志打开、崩溃过滤器安装 | `src/DirectX12/Resources/DX12RuntimeControl.h`（`DX12Runtime::Initialize`） |
| 进程门（外部加载器边界） | `src/DirectX12/Proxy/D3D12ProcessGate.h` |
| D3D12 代理与真实库加载 | `src/DirectX12/Proxy/D3D12Proxy.cpp`、`src/DirectX12/Proxy/D3D12ProxyRuntime.h` |
| DXGI 工厂钩子 | `src/DirectX12/Presentation/DXGIHooks.cpp` |
| 交换链创建与包装边界 | `src/DirectX12/Presentation/DX12FactoryWrappers.h`（`CreateSwapChainForHwnd`、`WrapCreatedSwapChain`、`GetFrameLatencyWaitableObject`） |
| Hunting 状态机、跳过逻辑、复制、叠加文本 | `src/DirectX12/ShaderTools/DX12ShaderHunt.cpp` |
| 帧分析状态机与 `log.jsonl` | `src/DirectX12/Core/CommandState/DX12FrameAnalysisState.h`、`src/DirectX12/Tracking/DX12FrameAnalysisTracking.h` |
| 帧分析清单字段 | `src/DirectX12/Runtime/DX12FrameAnalysisManifest.h` |
| 资源导出、去重命名、跳过原因 | `src/DirectX12/Resources/Dump/DX12ResourceDump.h`、`…/DX12ResourceDumpCore.h`、`…/DX12ResourceDumpFileWriter.h`、`…/DX12ResourceDumpNaming.h`、`…/DX12ResourceDumpDedupedNaming.h`、`…/DX12ResourceDumpIndexWriter.h` |
| 着色器导出（`F9`）与产物文件名 | `src/DirectX12/ShaderTools/DX12ShaderDump.cpp` |
| 日志写入、队列、轮转、崩溃静默 | `src/DirectX12/Core/Diag/DX12Diag.h` |
| 崩溃自诊断 | `src/DirectX12/Core/Diag/DX12CrashReport.h`、`src/DirectX12/Core/Diag/DX12CrashReport.cpp` |
| TIMING 编译开关 | `src/DirectX12/CMakeLists.txt`（`option(DX12_RELEASE_TIMING …)`、`Core/Diag/DX12CrashReport.cpp`） |
| 性能面板模式与窗口 | `src/DirectX12/Core/Diag/DX12ProfilingHud.h` |
| 卡死看门狗与线程栈快照 | `src/DirectX12/ModRuntime/DX12CommandListExecutor.cpp` |
| 长等待见证 | `src/DirectX12/Presentation/DX12WaitHooks.cpp` |
| dbghelp / symsrv 加固 | `src/DirectX12/Presentation/DX12DbgHelpHooks.cpp`（声明见 `src/DirectX12/Resources/DX12RuntimeControl.h`） |
| 本机 MCP 服务、实时蒙皮探针、GPU 时间线与监控 | `src/DirectX12/Runtime/DX12Mcp*.cpp`、`DX12SkinProbe.cpp`、`DX12GpuTimeline.cpp`、`DX12SubmitWakeTrace.cpp`、`scripts/dx12-mcp.py`、`scripts/dx12-draw-plan.py`、`scripts/dx12_minidump.py` |
| 静态 PSV0+RDEF 着色器反射 | `src/DirectX12/ShaderTools/DX12ShaderReflection.h`、`DX12ShaderReflection.cpp` |
| 逐阶段门控与 DX12 模板配置 | `src/DirectX12/Core/DX12StageGates.h`、`config/d3dx.ini` |

---

## 11. 待确认事项

以下条目留给维护者处理；其中标出位置的已对照源码或 Windows SDK 头文件核实。

- `scripts/analyze-dx12-log.ps1` 的正则与字段名落后于当前 `DX12Diag.h` 的 `"key":value` 汇总格式且仍引用已移除的 `category=preskin_bind_cache`，需要更新后才能用于新版 TIMING 日志。
- [DX12 崩溃自诊断](DX12-崩溃自诊断.md) 引用的 `dev_tests/crash_report_test.ps1`、`dev_tests/crash_site_probe.exe`、`dev_tests/sym_probe.exe` 在当前仓库中缺失，原验证命令无法按文中路径复跑。
- 当前常规绑定资源转储的 `frameReadbackBudget` 为 0（未按字节截断）；命令列表录制缓冲 `dump` 单次上限 64 MiB、单帧上限 256 MiB。
- 游戏内 DLSS 帧生成复测仍按 [DLSSFG 修复报告](DX12-DLSSFG-修复报告.md) 的步骤执行。
