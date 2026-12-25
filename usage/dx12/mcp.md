# DX12 MCP 自动化与资源追踪

DX12 MCP 可以从本机控制 ProjectBunny 的快捷键，读取运行时状态和命令列表，提取抓帧产物，以及关联 draw、dispatch、GPU 拷贝与 CPU 上传。日志监控可以在游戏启动前开启。

## 连接

在 DX12 的 `d3dx.ini` 中设置以下项目并启动游戏。Hunting 需要在配置中允许，才能按快捷键进入 Hunting 或启动 F8。

```ini
[System]
mcp_enabled = 1

[Hunting]
hunting = 2
```

使用 Windows 和 64 位 Python 3.9 或更新版本。`dx12-mcp.py`、`dx12_minidump.py`、`dx11-mcp.py` 和 `dx11_mcp_monitor.py` 放在同一目录。客户端配置使用仓库中的实际路径。

```json
{
  "mcpServers": {
    "projectbunny-dx12": {
      "command": "python",
      "args": ["C:/path/to/ProjectBunny/scripts/dx12-mcp.py", "stdio"]
    }
  }
}
```

桥脚本支持以下启动参数：`--pid <PID>`（默认目标进程）、`--monitor`（启动即开启共享内存监控）、`--monitor-exe <进程名>`、`--monitor-level {warning,info,debug}`（默认 `warning`）、`--output-dir <目录>`（`dx12_capture_save` 另存目录，默认 `<仓库>/build/mcp-captures-dx12`）、`--crash-dir <目录>`（覆盖崩溃转储搜索目录）。

`dx12_discover` 列出能接收运行时命令的进程。多个实例同时运行时，所有连接运行期管道的工具均支持传入 `pid` 或发现结果中的 `target_id`（单实例可省略）。控制命令在主交换链 Present 时执行。同一 Windows 账户可以连接。即使游戏停在后台，MCP 也可以调用已经启用的快捷键和抓帧。物理按键仍按 `check_foreground_window` 和 `additional_foreground_window` 检查允许的窗口。

无 Mod 的性能对照可以在 `[System]` 中设置 `native_passthrough = 1` 后重启游戏。该模式在进程启动时选定，直接转发 D3D12 接口，跳过运行时钩子、Mod 加载和 MCP 服务。用 PresentMon 从进程外采帧。恢复常规模组和抓帧功能时，将该项改回 `0` 并重启游戏。

只使用狩猎和性能 HUD 时，在 `[System]` 中设置 `hunting_hud_only = 1` 并重启。该模式保留交换链的 HDR 调用、MCP 和着色器及 IB/VB 狩猎。性能 HUD 由 `[Hunting]` 的 `monitor_performance` 键控制。设为 `ctrl no_shift no_alt F9` 时用 Ctrl+F9。`hunting = 2` 会让狩猎在启动时保持关闭，可用 `toggle_hunting` 独立切换。该模式跳过 Mod 加载和描述符记录，完整 F8 抓帧与基于描述符的 SRV、UAV、CBV 捕获在常规模式中可用。

## 逐阶段性能测试

在加载器主 `d3dx.ini` 中使用 `[DX12Gates]`，每项设 `0` 或 `1`。改完按 F10 刷新，Mod 加载关闭时也能刷新门控。省略的设置沿用常规档或 `hunting_hud_only` 的默认值。`dx12_stage_gates` 显示每项请求值和依赖计算后的生效值。

热开启描述符记录和镜像后，会从已有堆的后续写入开始采集。D3D12 无法补读已经错过的槽位内容。需要完整记录或镜像的替换和抓取要求从设备创建开始持续覆盖，MCP 的 `logical_descriptor_reads` 和 `physical_mirror_reads` 可核对。切换描述符写入与镜像时，加载器仍保留堆地址索引，用于定位已有堆。

仅关闭 `descriptor_cbv` 时，SRV、UAV 等视图仍可供录制期查询，MCP 的 `logical_view_reads` 会显示这些视图是否持续覆盖。CBV 覆盖已有视图时会清除旧槽记录。若计算或抓帧需要读取原生描述符表中的 CBV，请开启 `descriptor_cbv` 并重新启动游戏。

| 测试范围 | 开关 |
| --- | --- |
| 读取 Mod INI、构建规则 | `mod_load` |
| Mod 执行总开关、常量和存档变量、Mod 按键 | `mod_execute`、`mod_constants`、`mod_keys` |
| 帧末 Present 命令、着色器 PSO 替换 | `mod_present`、`mod_shader_pso` |
| Draw 匹配、命令准备、替换提交、后置命令 | `mod_draw_match`、`mod_draw_commands`、`mod_draw_apply`、`mod_draw_post` |
| Dispatch 规则、PreSkin 绑定探测、PreSkin 匹配和应用、PreSkin 预热、自定义计算 | `mod_dispatch`、`mod_preskin_probe`、`mod_preskin_apply`、`mod_preskin_preload`、`mod_custom_compute` |
| 资源视图准备、绑定时静态模型替换、写入时静态贴图替换、Draw 的 SRV 应用 | `mod_resource_views`、`mod_static_ia`、`mod_static_srv`、`mod_draw_srv` |
| Draw 的直接绑定、旧批量镜像、直接绑定失败时拒绝绘制 | `mod_draw_srv_direct`、`mod_draw_srv_legacy`、`mod_draw_srv_direct_strict` |
| 描述符堆注册和逻辑记录总开关 | `descriptor_heap`、`descriptor_logical` |
| 各类型逻辑写入 | `descriptor_cbv`、`descriptor_srv`、`descriptor_uav`、`descriptor_rtv`、`descriptor_dsv`、`descriptor_sampler`、`descriptor_feedback` |
| 逻辑拷贝和版本快速比较 | `descriptor_copy_ranges`、`descriptor_copy_simple`、`descriptor_version_probe` |
| F8 和 MCP 抓帧使用的描述符历史 | `descriptor_history` |
| 原生骨骼缓冲视图 | `descriptor_native_palette_views` |
| 普通贴图拷贝主动计算内容哈希 | `texture_hash_eager` |
| CPU 镜像分配和写入 | `descriptor_mirror`、`mirror_writes`、`mirror_cbv`、`mirror_srv`、`mirror_uav`、`mirror_feedback` |
| 两种物理镜像拷贝、CBV 延后重建 | `mirror_copy_ranges`、`mirror_copy_simple`、`mirror_defer_cbv` |

测「只加载、不执行」时，可以设 `mod_load = 1`、`mod_execute = 0`。单测逻辑记录和物理镜像时，先打开 `descriptor_heap`，再分别开 `descriptor_logical` 或 `descriptor_mirror`。关闭版本快速比较时，底层仍会避免发布没有变化的值。关闭任何一段逻辑记录后，依赖完整记录的抓帧和描述符读取会停用。关闭镜像子阶段后，需要完整镜像的 SRV 替换和 PreSkin 应用会停用。游戏原生 D3D12 调用仍照常提交。

`texture_hash_eager` 默认开启。关闭后，普通贴图拷贝仍按提交顺序使旧哈希失效，运行时查到缺失哈希后会在后续合法的拷贝或状态转换处按需采样。狩猎、着色器转储、F8 和 MCP 定点采集保留自身的采集行为。依赖原生贴图内容哈希的模组可能要等一次后续采样才能匹配。

## 快捷键、命令列表和抓取

| 要做的事 | MCP 工具 |
| --- | --- |
| 发现进程并读取运行时状态、帧号、抓帧与重载结果 | `dx12_discover`、`dx12_status` |
| 查询或调用内置键、Mod 键和 cycle 的 back 键 | `dx12_hotkeys`、`dx12_hotkey` |
| 重载配置与刷新运行时状态 | `dx12_reload` 或 `dx12_hotkey(action="reload_config")` |
| 查询 Hunting 或性能 HUD（含 `PROFILE_BEGIN`/`META`/`READ` 分片流式快照） | `dx12_hunting`、`dx12_profiling` |
| 读取名字空间中的命令列表和命令原文 | `dx12_command_lists`、`dx12_command_list` |
| 抓取一帧并筛选绘制、计算和资源 | `dx12_capture`、`dx12_capture_status`、`dx12_capture_cancel`、`dx12_calls`、`dx12_bindings` |
| 读取或另存导出的 buffer、DDS 和其他 F8 文件 | `dx12_capture_bytes`、`dx12_capture_save`、`dx12_frame_analysis_files`、`dx12_frame_analysis_read` |
| 读取 Mod 资源及其已缓存字节（协议 `CUSTOMS`/`CUSTOM` 返回结构化错误码） | `dx12_custom_buffers`、`dx12_custom_buffer` |
| 导出和读取运行时捕获或 ShaderFixes 编译的 DXIL/DXBC（协议 `SHADERS`/`SHADER`） | `dx12_hotkey(action="F9")`、`dx12_shaders`、`dx12_shader` |

`dx12_status` 返回进程、模块、DLL 版本号（`version`）、模式标志（含 `show_original` 与 `mod_keys_locked`）、当前 Present 与渲染帧计数、Hunting/F8 状态、`shader_fixes_path`、`shader_dump_busy`、`reload_busy` 和 `reload_result`。底层管道另提供 `MOD_KEYS_LOCK [0|1]` 命令，可在不重载配置的情况下即时查询或锁定/解锁 Mod 按键输入。F10 重载 `[Rendering] override_directory` 后，`dx12_shaders` 和 `dx12_shader` 随之切换；底层管道还支持直接分页查询当前 Hunting 候选与选中索引（`HUNT <target> [offset]`）、查询运行期捕获的着色器目录（`SHADERS` 跨重载保持单调稳定 ID）与分片下载完整原始字节码（`SHADER <id>` / `SHADER_BYTES <id> <off> <len>`）；`CUSTOM` 在资源缺失或尚未 GPU 实例化时分别返回结构化错误码 `CUSTOM_RESOURCE_NOT_FOUND` / `CUSTOM_RESOURCE_UNINITIALIZED`，对于默认堆/UAV/Stream-Output 等不在 CPU 内容缓存中的缓冲自动回退 GPU 暂存读回；`PROFILE_BEGIN` / `PROFILE_META` / `PROFILE_READ` 支持对剥离内部列控制符的纯文本性能报告分片流式读取（过期 ID 返回 `PROFILE_SNAPSHOT_EXPIRED`）。

`dx12_hotkey` 的内置动作（包括 `toggle_hunting`、`previous_*`/`next_*`/`mark_*`、`done_hunting`、`analyse_frame`/`F8`、`show_original`、`dump_shaders`/`F9`、`reload_config`/`F10`、`wipe_user_config`、`monitor_performance`/`F11`、`freeze_performance_monitor`/`F12`、`toggle_input`）支持 `tap`，其中 `show_original` 与 `analyse_frame`（`hold` 模式）等按住型内置动作同时支持 `press`/`release`（`show_original` 的 `tap` 为开关切换）；当 `[Input] input_disable_mode = all` 且输入已暂停时，远程热键除 `toggle_input` 外均被拦截。Mod 键可以用 `tap`、`press` 和 `release`（对 Hold 键使用一对 `press`/`release`）。`trigger` 是 `dx12_hotkeys` 返回的 `triggers` 数组中从 0 开始的索引，该数组元素带有 `reverse: true` 标记对应 cycle `back` 触发项。MCP 直接投递动作边沿，条件、变量过渡与命令列表仍使用当前运行时逻辑。物理输入的按下与释放延时用于本机轮询。清空用户设置需要显式传 `confirm_wipe: true`。

`dx12_capture` 使用原生 F8 抓取整帧。结束后可按 `call_index`、draw/dispatch ID、hash、资源类型和槽位筛选。绑定里的 `artifact` 是可交给读取工具的相对路径，`file` 保留原始 manifest 文件名。提取 draw 对应的字节范围时，以 manifest 中的 file/view/draw 字段为准。原生 F8 会报告未导出或失败的绑定。`dx12_custom_buffer` 优先读取已有内容缓存，对 GPU 写入的默认堆 UAV/SO 缓冲自动回退 GPU 暂存读回。`dx12_capture_cancel` 可取消正在等帧的抓取，GPU 导出阶段会按原生 F8 流程完成。

## 定点 GPU 采集

`dx12_live_capture` 在下一次匹配的应用 `draw`（同时匹配 `DrawInstanced` 与 `DrawIndexedInstanced`）、`draw_indexed`、`dispatch` 或 `execute_indirect` 周围录制 GPU 复制（底层 `LIVE_ARM` 支持 `source=game|mod` 区分游戏原调用与生产路径 Mod 注入的绘制/派发、`stage=any|vs|hs|ds|gs|ps|cs` 阶段消歧（避免同槽位 VS 与 PS 绑定冲突）、着色器/IB 哈希匹配与 `COMMON` 状态资源直接安全读回）。可以选择 `ib`、`vb`、`cbv`、`srv`、`uav`、`so`（Stream Output 目标缓冲）或 `indirect`（`ExecuteIndirect` 参数缓冲），指定槽位/寄存器、space、字节范围，以及 before、after 或 both。也可以用着色器 hash、命令列表地址、元素数量和匹配序号缩小范围。对于 `draw_indexed` 的 `ib`，`indexed_range: true` 先缩到本次 draw 消耗的索引范围（对非 `draw_indexed`/`ib` 组合会在武装阶段直接报错拒绝）。`ib`、`vb`、`so` 与 `indirect` 在关闭逻辑描述符追踪时同样可用。

`dx12_gpu_readback` 按目前仍存活的 buffer GPU 虚拟地址，在主 direct 队列上提交独立的复制列表（单次最大 16 MiB，数据写入 `phase="before"`）。可以使用实时抓取返回的 `gpu_address`，或 F8 绑定中实际需要的 GPU 地址。请在读取前完成其他队列对同一资源的写入。两个入口都通过 `dx12_live_capture_status` 等待 GPU fence，用 `dx12_live_capture_bytes` 分页取回字节（每片最大 60 KiB，返回 Base64），或用 `dx12_live_capture_cancel` 取消尚未完成的定点任务。

`dx12_texture_dhash` 按匹配调用的 SRV 寄存器和 space 采集 Texture2D 输入的一个 mip（底层 `TEXTURE_DHASH` 支持逗号/区间多槽如 `0,1` / `0-2` 与可选 IB 哈希过滤，在一次匹配调用中采集全部目标槽并通过 `"slots": [...]` 数组返回各槽独立 dHash 与元数据；对早期命令列表已上传的静态只读默认堆纹理，自动查询全局追踪状态以安全读回，不再误报 `source_state_unobserved`）。复制后的纹理交给隔离的 WARP 设备执行 DX11 的 dHash 着色器。支持规格化采样和 sRGB 视图，结果为 64 位十六进制。`mip_min` 默认 256，设为 0 时取视图的首个 mip。

额外的绑定跟踪和复制只在请求有效时启用。每个进程同时接收一个定点任务。新任务会替换已结束的结果，请先读完字节。工具会报告资源状态未观测、列表在采集开始前已开始录制、帧数超时，以及渲染通道、受保护资源或 predication 等复制限制。实时前后快照包围应用调用，启用 Mod 时可能涵盖该调用内部的 Mod 命令。

## 提交顺序与帧时间线

使用 `dx12_capture(metadata_only=true)` 可以采集帧时间线和绑定，不执行 F8 的资源文件读回。需要资源内容时再选择定点缓冲区读回或原生 F8 文件抓取。

F8 和 MCP 的帧抓取需要启用 `descriptor_history`，从下一个 Present 边界开始记录一帧的描述符历史。关闭常态 CBV 记录后，抓取仍可使用连续记录的 SRV、UAV 等视图元数据。历史以捕获开始时可用的视图为起点，未记录的绑定可能显示为未知。

给使用原生 GPU 骨骼快照和贴图直绑的模组设置 `descriptor_native_palette_views = 1` 时，DX12 关闭全局逻辑槽记录，保留原生骨骼生产者需要的缓冲 SRV、UAV 槽信息。默认开启的物理镜像支持绘制时的贴图换绑，可通过 `descriptor_mirror = 0` 关闭；若游戏宿主 3D 根签名未声明高位 UI 槽位（例如 `ps-t100`/`ps-t127`，含无描述符堆绘制），自定义 UI 纹理绑定会自动回退到普通逻辑记录路径而不再被丢弃。该模式在启动时确定。通过 F10 关闭 `descriptor_heap` 后，需重启游戏才能恢复原生视图跟踪。任意描述符槽匹配和完整 F8 使用常规模式。

`dx12_frame_timeline` 读取 F8 中的 draw/dispatch 顺序、命令列表、PSO、着色器、资源与输出绑定，并统计各阶段着色器关联的调用次数。`dx12_bindings(call_index=...)` 可分页查看某次调用的全部已记录绑定。`dx12_command_list_execution` 用 resource_trace 的 submit 事件号读取该次提交中的录制步骤，包括 GPU 拷贝、资源转换、PSO 和输出设置。

`dx12_draw_plan` 按 IB hash、原始索引起点和索引数提取匹配的 Draw。每个结果带着色器哈希、输入缓冲区、目标 PS 贴图槽（默认 `slot = 3`，限寄存器空间 0）和可放进 INI 的 `ps_hash0` 至 `ps_hash3` 条件。同一寄存器上的 VS 专用贴图会被排除。旧抓帧没有记录着色器可见性，对应的候选贴图列在 `unverified_textures`。提供覆盖同一次 F8 的 `trace_id` 时，可核对提交与队列。只有命令列表和调用顺序吻合，或匹配唯一时才填入提交。

也可离线读取已有 F8 文件（`--slot` 默认 3，`--trace` 可附加 `dx12_resource_trace_list` 导出的 JSON，`--output` 省略时输出到标准输出）：

```powershell
python scripts/dx12-draw-plan.py FrameAnalysis-001 --ib e86cea62 --first-index 48399 --index-count 15021 --slot 3 --trace trace.json --output draw-plan.json
```

这些记录可以重建已观测的提交和调用顺序。实际着色器线程数还取决于图元、渲染覆盖范围和 GPU 执行，游戏对象名和引擎渲染层需要生产端标记。完整 GPU 重放需要另行保存资源初始内容、完整状态与同步依赖。

## 从绘制追踪上传

1. 用 `dx12_resource_trace` 开启观察窗口（默认 `frames = 30`、`stacks = true`、`samples = false`）。预留前置帧以覆盖上传和录制阶段。期间可用 `dx12_resource_trace_status` 查询进度，或用 `dx12_resource_trace_cancel` 提前取消。
2. 窗口内用 `dx12_capture` 抓取目标帧，等 F8 完成。
3. 结束记录后，从 `dx12_calls` 取得 `call_index`，调用 `dx12_resource_trace_chain`（`call_index` 与 `event` 二选一）。有多个匹配时，用 `dx12_resource_trace_list` 的 submit 引用选定具体 event。
4. 用 `dx12_resource_trace_event` 检查单个证据。启用了 `samples` 且事件包含样本时，使用 `dx12_resource_trace_bytes` 读取 CPU 字节（单样本上限 4096 字节）。

命令列表的录制事件和每次提交的回放记录分别保留。GPU 拷贝会保存源、目标与已知字节范围；`ClearRenderTargetView`/`ClearDepthStencilView` 同步解析并记录真实的渲染目标/深度资源指针。创建、Map、Unmap、WriteToSubresource 和销毁事件保留 CPU 线程与 QPC，`stacks` 可记录原生调用栈地址并同步解析 `stack_symbols`（`module.dll+0x偏移` 格式）；底层 `TRACE_ARM` 支持按 `op=`/`resource=`/`ib=`/`shader=<hex>` 定向过滤 `TRACE_LIST` 事件列表，同时保留完整血缘事件缓冲供 `TRACE_CHAIN` 穿透被过滤掉的上游 `CopyBuffer`/计算派发生产者进行完整因果溯源（含着色器哈希、已绑定资源句柄/字节范围与 Mod 注入的计算派发）。GPU 计算生产者根据 F8 的 UAV 绑定和录制事件关联。跨队列路径返回观测到的 Signal/Wait 候选，用于判断先后关系。

对于首个 Present 前发生的资源创建与上传，可在 [System] 下设置 `mcp_trace_startup_frames`（1 至 300）并重启。记录会受采集窗口、事件容量和采样上限约束。持续映射内存的普通 CPU 写入、采集开始前的调用、未通过包装接口的操作和引擎内部排队需要相应的生产者观测点。UAV 绑定记录表明资源可写，着色器实际写入的精确字节范围需要额外证据。

## 按需追踪提交与唤醒

TIMING 构建中，调用 `dx12_submit_wake_trace` 按 Windows 线程名采集，默认观察 `SRPSubmitThread` 四秒（`duration_ms` 范围 `250`–`10000`）。探针在采集期间标记目标线程的单对象等待、同一进程内对相同句柄执行的 `SetEvent` 和 `ReleaseSemaphore`、原始 `ExecuteCommandLists`、队列 `Signal`／`Wait` 调用和 Present 后的帧序号。默认不记录这些事件。达到时限或容量（4096 条事件、2048 条工作线程采样）后会停止，也可调用 `dx12_submit_wake_stop` 提前停止。

`handoff` 可增加一个与 `thread` 不同的等待线程。线程也可用 `#` 加 Windows 线程 ID 指定，适用于本进程中没有线程名的工作线程。设置 `handoff` 后，探针还记录 `SetEventOnCompletion` 的事件句柄、Fence 和目标值，以及等待和发信号线程的累计 CPU 时间（`thread_cpu_us`）。

用 `dx12_submit_wake_status` 读取采集状态、等待对象类型及 QPC 频率，再用 `dx12_submit_wake_events` 按 `trace_id` 和 `next_offset` 分页读取。等待和发信号端都提供线程名和原生调用栈的模块偏移。比较同句柄和 QPC 可缩小唤醒来源，句柄别名、其他进程或内核发信号需另有证据。队列 `Wait` 的开始和结束时间表示 CPU 调用边界。

开启 `cpu_stages` 时，每次提交附带同一个 CPU 线程自上次提交以来的阶段调用次数和 QPC 累计时间，覆盖描述符、屏障、资源拷贝、PSO 和命令录制。窗口内第一次提交只覆盖探针启动后的部分。`queue_type` 使用 D3D12 队列类型枚举，可按 Fence 地址和值关联 Direct、Compute 和 Copy 队列。CPU 阶段记录关闭时，发出或返回队列命令的时间仍可用于查看提交顺序。

开启 `descriptor_details` 可对部分 `CopyDescriptors` 和 `CreateConstantBufferView` 调用采样，查看解析堆、比对版本、写槽、物理镜像和发布版本的耗时。报告 `CopyDetail.Sample` 或 `CbvDetail.Sample` 的次数用于归一化。物理镜像准备阶段可包含提前刷出的驱动调用，因此镜像相关的子阶段有重叠。

指定 `worker`（例如 `UnityGfxDeviceWorker`）会在采集期间从本进程的指定线程抽取指令地址，并记录抓取寄存器时暂停线程的 QPC 区间。用 `dx12_submit_worker_samples` 读取模块偏移和采样时所在的 CPU 阶段。采样点用于定位代码和等待栈，函数耗时由阶段计时提供。

TIMING 版默认保留帧时间，显示性能 HUD 时会记录 API 明细。需要在 HUD 关闭时采集这些明细，可调用 `dx12_timing_background`，或在 `[System]` 下设置 `timing_background = 1`。

逐帧 `DX12FramePulse`、帧阶段日志和贴图槽诊断在性能 HUD、后台计时或调试日志开启时输出。普通运行仍在内存中累计帧时间。

## 追踪蒙皮计算与索引绘制

在角色可见时调用 `dx12_skin_probe`，默认采集两次 Present。可将 `frames` 设为 1 至 8。多帧采集有助于识别每帧轮换的骨骼矩阵缓冲区。探针也支持 `descriptor_native_palette_views = 1`。

1. 保存返回的 `probe_id`，轮询 `dx12_skin_probe_status`，等到 `state` 从 `armed`/`processing` 变为 `ready`。返回状态还包含 `preskin_count`、`draw_count`、`linked_draw_count`、`shader_layout_count`、`native_palette_views`，以及是否触及原始上限（16384 次派发、65536 次绘制）的 `dropped_dispatches` 和 `dropped_draws`。
2. 调用 `dx12_skin_probe_results`，传入 `probe_id`（默认 `0` 取最新）、`section`（`draws`、`preskins` 或 `shaders`，默认 `draws`）和初始 `offset = 0`（每页上限 44 KiB）。将返回的 `next_offset` 用作下一页的 `offset`，直到它达到 `total`。
3. 先查看 `draws` 中的 IB、绘制范围、顶点流（`vbs`）、`preskin_id`、`vb0_offset_in_uav` 以及候选 DX11 哈希（`dx11_ib_hashes`、`dx11_vb1_hashes`、`dx11_textures`）。用 `preskin_id` 在 `preskins` 中找到候选计算着色器、输出 UAV、`inferred`（推断的位置/混合/调色板槽与推荐着色器）、可选 `palette_producer` 与 `dx11_hashes`。值为 `null` 时表示没有找到关联。用 `shaders` 核对基于静态 PSV0+RDEF 反射得到的 DXIL 或 DXBC 绑定声明。
4. 调用 `dx12_skin_probe_clear` 停止采集并清空结果。重新启动探针也会替换上一次的结果。

关联依据是录制顺序和 GPU 地址范围。并行录制、地址复用或缺失的资源状态可能影响判断。DX11 哈希是候选值，转换模组前请核对顶点布局和实际绘制。采集结束时会进行有限的 GPU 回读（单次上限 16 MiB、总计上限 64 MiB，仅覆盖已关联蒙皮的绘制、共用蒙皮 IB 哈希的绘制，或在无蒙皮且绘制总数不超过 32 时覆盖全部绘制；贴图桥接仅检查 PS 空间 0 的 `t0`–`t11` 且要求默认堆、单采样、非增强屏障历史、非 RT/DS/UAV、宽高不超过 8192 的二维纹理），可能短暂停顿。

## 读取 GPU 命令时间戳

`dx12_recording_variants` 可在同一进程内切换录制性能试验，无需重载模组。掩码 `1` 选择预处理后的 INI 变量键，`2` 选择原生槽布局缓存，`4` 同时选择屏障批处理和分片包装对象缓存，`8` 提供模组自己的可选变体位。`16` 单独选择屏障批处理，`32` 单独选择分片包装对象缓存。这两个诊断位不传给 INI 变量 `$\dx12perf\variant`。省略掩码时只读当前值，`0` 使用基线路径。实测选中的掩码可保存为 `[System]` 的 `recording_variants`，下一次启动时生效。

`64` 在帧率对照时启用此前的屏障重复解包和纹理快照复制方式。它的值不传给模组的 INI 变量。

计算命令的分支计划和常量参数槽位在加载或 F10 时生成，变量在执行该条命令时读取。录制期缓冲状态表在后续有效转换上更新已有条目。对照时可用 `128` 恢复计算命令的逐条解释，用 `256` 恢复状态条目的删除和重插。两项可以独立切换。

普通 INI 条件里的括号分组和 `&&`、`||` 组合，在加载或 F10 时可编译成录制用的判断计划。录制时读取变量当前值。掩码 `512` 可让这些分组条件走共用 INI 求值器，用于同一进程对照。

掩码 `1024` 可让旧式资源屏障通过包装对象注册表解包，用于和资源包装对象直接解包的录制耗时对照。

`dx12_gpu_timeline` 在指定的 1 至 4 次 Present 内，对 Direct、Compute 和支持时间戳的 Copy 队列插入标记。Draw、Dispatch、拷贝、清屏、屏障等条目保留命令列表、提交编号、参数和起止 GPU tick。使用队列频率计算区间长度，支持时可用校准后的 QPC 对齐 CPU 提交。队列批次保留原本的命令列表顺序。

提交批次的 `cpu_latest_list_close_qpc` 记录该批次中已观察到的最后一个命令列表关闭时点。比较关闭到提交准备的间隔时，可用 `observed_list_closes` 与提交列表数核对覆盖情况。

命中模组替换时，时间线还可返回带 `label` 的内部命令，包括计算着色器段名、IB/VB 取样、门控参数复制和替换绘制。这些区间可以嵌套在原生 Draw、Dispatch 或提交区间中。统计 GPU 耗时请按同一队列的时间区间合并，避免重复累计外层和内层。

`waits` 开启时，`QueueWait` 也有独立的 GPU 时间戳区间。其参数包含 Fence 目标值、CPU 入队时观察到的已完成值和调用结果。标记本身会经过 GPU 调度。可结合 `dx12_submit_wake_trace` 中同地址、同值的 Signal，核对生产队列和提交时刻。

用 `dx12_gpu_timeline_status` 等待 GPU 回读完成（需要提前结束时调用 `dx12_gpu_timeline_stop`），再用 `dx12_gpu_timeline_events` 分页读取。屏障数组和 ExecuteIndirect 请求各自保留原有批次边界。渲染通道内、受谓词门控、受保护或捕获前录完的列表可能只有批次时间。查看未计时列表和跳过条目的计数。各队列可以重叠执行，逐命令区间可用于定位延迟，帧级 GPU Busy 和 GPU Wait 以 PresentMon 的口径单独报告。

## 启动、卡死和闪退日志

先调用 `dx12_monitor_start`（可选 `target_exe`、`level` 与 `stall_ms` 2000–120000 毫秒，默认 `warning` / `5000`），也可在桥参数中加入 `--monitor --monitor-exe 游戏.exe --monitor-level debug`。支持 `warning`、`info` 和 `debug`。`debug` 最详细，请用 TIMING 构建采集渲染、同步和崩溃诊断。加载、帧进度、失败和保留的日志由独立共享内存提供，游戏停止 Present 或退出后仍可用 `dx12_monitor_poll`（支持 `after_seq`、`limit` 1–128、`wait_ms` 0–10000、`pid`）分页读取，结束监控调用 `dx12_monitor_stop`。以返回的 `next_seq` 接着读，并查看 `transport_dropped` 与 `history_lost`。

在 TIMING 构建中，逐绘制重放、资源别名、贴图查找明细和匹配 Fence 或帧延迟对象的等待调用栈按需记录。用 `debug` 启动 MCP 监控即可在当前进程开启，也可在 `[Logging]` 设置 `log_level = debug` 并重载。等待耗时、贴图首次加载和失败仍有独立日志。

`dx12_log_tail` 可读取监控到的实例的 `d3d12_log.txt` 或时间戳崩溃报告（`name` 仅接受 `d3d12_log.txt` 或 `d3d12_crash_YYYYMMDD-HHMMSS.txt`，`length` 1–61440 字节，同时返回可用 `crash_reports` 列表；不包含轮转旧日志）。异常处理器能运行时，TIMING 版将记录异常、线程、堆栈和 breadcrumbs。进程被强制结束时，监控保留结束前收到的内容及可取得的退出码。

## 读取崩溃转储

`dx12_crash_dumps` 列出 DX12 生成的转储，`dx12_crash_dump_state` 读取异常码、故障地址、模块偏移、寄存器和线程堆栈范围。缺省读取最新转储，也可以传入 `name` 选择历史文件。用 `thread_id` 查看另一个线程。

`dx12_crash_dump_regions` 列出已保存的地址范围。使用 `view=virtual` 可读取转储记录的提交、保留和页保护状态。新生成的转储会包含虚拟内存映射，旧转储也可以读取已有的内存范围。`dx12_crash_dump_read` 按十六进制虚拟地址读取实际保存的字节，返回 `complete` 和 `bytes`，用于确认读取范围是否完整。

以上命令在游戏退出后仍可使用。桥会通过已观测进程定位转储目录，也可以传入 `directory`，或启动桥时设置 `--crash-dir <目录>`。
