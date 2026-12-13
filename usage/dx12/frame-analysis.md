# 帧分析与性能诊断

## 捕获流程

1. 进入目标可见且动作稳定的场景，按小键盘 0 开启 Hunting。
2. 按 F8 一次，等待完成提示。
3. 打开 DLL 旁的 `FrameAnalysis-日期-时间`。
4. 按 draw/dispatch 编号对照资源、绑定和着色器信息。

按绘制导出资源时（启用了任一资源导出标志且未启用 `hold`），只有 Present、没有提交 Draw 或 Dispatch 的插帧会延后本次 F8。若连续 8 次实际呈现都没有可捕获的绘制或派发，抓取会结束，`log.jsonl` 会记录 `FrameCaptureNoSubmittedWork`。测试呈现不计入这 8 次。若未请求任何绘制资源导出标志，则在首个 Present 结束。

F8 捕获一帧，前提是 `[DX12Gates]` 的 `descriptor_history`（及从设备创建起持续有效的 SRV/UAV 视图记录）保持启用且当前没有正在进行的 F8 或 F9 任务。默认导出该帧中已跟踪的资源。资源复制可能停顿，请预留磁盘空间。

## 按调用选择导出资源

对于直接的 `DrawInstanced`、`DrawIndexedInstanced` 和 `Dispatch`，可以在着色器命令列表中用 `analyse_options` 限定当前调用的资源文件。它在 F8 录制期间生效。完整的绘制和派发时间线仍会写入 `log.jsonl`。MCP 的仅元数据捕获保留原有绑定信息。

| 选项 | 选取的绑定 |
| --- | --- |
| `dump_vb`、`dump_ib` | 顶点缓冲区、索引缓冲区 |
| `dump_tex`、`dump_cb` | SRV、常量缓冲区，包括根描述符 |
| `dump_rt` | 颜色输出和 UAV |
| `dump_depth` | 深度模板输出 |

多个选项以空格分隔。普通命令默认在 pre 执行。同一次调用里的普通选项会合并，作为该次调用的完整选择。`persist` 设置本次捕获后续调用的默认选项。如果一次性选项和 `persist` 同时出现，当前调用采用一次性选项。下一次 F8 恢复默认范围。无法识别的选项会产生配置警告，同一行中的有效选项继续生效。空值或只含无效选项的命令会让当前调用跳过绑定资源导出。

`buf` 导出缓冲区的原始字节，`txt` 导出文本。两者可以合用。这两个选项只决定文件格式，还需要用上表的选项选取绑定。选了 `dump_cb`、`dump_vb` 或 `dump_ib` 但省略格式时，当前调用选中的所有缓冲区均导出文本，包括同时选中的 SRV 或 UAV 缓冲区。仅选 `dump_tex` 或 `dump_rt` 时，添加 `buf` 或 `txt` 才会导出其中的缓冲区。省略纹理格式时，选中的纹理默认导出 DDS。`dump_cb_txt`、`dump_vb_txt`、`dump_ib_txt` 分别等价于对应的绑定选项加 `txt`。

`dds` 指定纹理文件格式，可与绑定选项组合。例如 `analyse_options = dump_tex dds` 导出 SRV 纹理。DX11 兼容写法 `dump_tex_dds`、`dump_rt_dds` 和 `dump_depth_dds` 还包含 `buf`。在同一绑定类别下，它们会将纹理导出为 DDS、缓冲区导出为二进制。单写 `dds` 不选择任何绑定。旧式 `dump_rt_jps`、`dump_depth_jps` 和 `dump_tex_jps` 会保留对应绑定标志，但省略不受支持的 JPS 格式并给出配置警告；`jpg`/`jpeg`/`jps`/`dump_indirect`/`clear_rt`/`mono`/`hold`/`log`/`share_dupes`/`symlink` 等其余 DX11 选项在 DX12 `analyse_options` 中不受支持并告警。

在 `[Hunting]` 中，`dump_mips = 1`（默认）会把普通二维纹理的全部 mip 和数组切片写进同一个 DDS。通过立方体 SRV 观察到的资源还会保留立方体面。设为 `0` 时只读回第一张图的最高分辨率层。设置在 F10 重载后生效。多个 mip 或切片的 DDS 文件名以 `-full`、`-cube` 或 `-top` 区分。对于使用独立深度／模板平面或视频平面的多层资源，当前沿用首表面导出，并在抓帧日志中记录 `TextureDumpTopSurface`。

可以在 `[Hunting]` 里用 `analyse_options` 指定整次 F8 的默认范围。例如 `analyse_options = dump_depth dump_ib buf` 会为绘制导出深度纹理和二进制索引。命令列表中的一次性选项只覆盖当前绘制或派发，`persist` 会改变本次捕获后续调用的默认值。每次开始捕获时读取当时的配置。省略全局选项时，F8 沿用原有默认范围，缓冲区同时写出二进制和文本。清单中 `file` 指向实际生成的主文件，纯文本捕获时为 `.txt`。`text` 指向按绑定解释的文本文件，未选择文本时为 `null`。同一字节范围用于不同槽位、顶点布局或索引区间时，可通过该字段找到各自的文本。F8 原始缓冲文件名中的八位十六进制数由资源描述、导出范围和内容计算。这些值相同时，重新启动程序后仍可按相同文件名比对。

着色器缓冲的 `txt` 从资源起点计算寄存器和分量位置，每 4 字节按一个浮点数解释。常量缓冲使用 `cbN`，SRV 和 UAV 使用 `bufN`，其中 `N` 是槽号。用 `analyse_options = dump_rt buf txt` 捕获偏移 4 字节、长度 12 字节的 `u1` 时，文本从 `buf1[0].y` 写到 `buf1[0].w`。

窗口首尾不完整的分量会在文本中省略。例如根常量缓冲 `b6` 从偏移 256 字节处开始，分配仅剩 6 字节时，`analyse_options = dump_cb buf txt` 保存全部 6 字节到 `.buf`，文本只列出偏移和 `cb6[16].x`。

在 `[Hunting]` 或单条绘制、调度的 `analyse_options` 中，将 `desc` 和 `dump_cb`、`dump_vb` 或 `dump_ib` 合用，可保存实际绑定缓冲的分配描述。例子 `analyse_options = dump_cb buf desc` 同时保存常量缓冲绑定窗口内的字节和整项分配的 `.dsc`。仅写 `dump_cb desc` 时，这些缓冲只生成描述，无需读取 GPU 字节。绘制或调度命令中的选项覆盖该次调用的全局设置。

着色器绑定的缓冲也支持 `desc`。`dump_tex` 选择 SRV，`dump_rt` 选择 UAV，均覆盖根描述符和描述符表。例如，`analyse_options = dump_rt buf desc` 同时导出 UAV 所绑定窗口的字节和其数据缓冲的物理描述。带计数器的 UAV 也使用数据缓冲的描述。

清单的 `BindResource`、`BindIA` 行在 `description` 字段给出对应文件。相同描述可共用文件。描述的 `byte_width` 是整项分配的字节数，绑定窗口见清单的 `offset` 和 `bytes`。D3D12 缓冲的分配描述没有结构步长，自动导出的 `.dsc` 记为 0。结构化视图的步长见 `BindResource.structure_byte_stride`，顶点绑定步长见 `BindIA.stride`。如果资源已销毁、地址已复用，或多个放置资源重叠导致绑定不明确，日志会记录 `BufferDescriptionSkipped`。

二维纹理也支持 `desc`。`dump_tex` 选取 SRV，`dump_rt` 选取颜色目标和纹理 UAV，`dump_depth` 选取深度目标。例如，`analyse_options = dump_tex desc` 只保存二维纹理的描述，无需复制像素；`analyse_options = dump_depth dds desc` 同时请求深度 DDS 和描述。`BindResource.description` 指向包含分配宽高、完整 mip 数、数组层数、原始格式、采样参数及资源标志的 `.dsc`。即使 SRV 只绑定了一个 mip，或 `dump_mips = 0` 让 DDS 只保存最高分辨率层，描述仍保留整张纹理的信息。

若深度纹理的各个子资源处于不同状态，F8 仍可生成描述，对应绑定行的 `file` 为空并记录 `unknown_depth_resource_state`。当 SRV 或 UAV 所指的原分配已失效，捕获会记录 `TextureDescriptionSkipped`。渲染目标和深度目标使用绘制时保存的绑定。

例如，以下计算着色器在当前派发导出 SRV 和常量缓冲区，并把后续调用的默认范围改为顶点缓冲区。将示例哈希替换为抓帧里对应的 CS 哈希。

```ini
[ShaderOverrideInspectCompute]
hash = 0123456789abcdef
analyse_options = dump_tex
pre analyse_options = dump_cb
post analyse_options = persist dump_vb
```

图形绘制可以直接在 pre 使用 `analyse_options`。要在图形 post 中筛选，使用 `post = CommandList...` 或 `post run = CommandList...` 链接，并在目标列表中写筛选命令。post 对当前绘制生效。计算派发支持示例中的内联 `pre` 和 `post` 写法。

使用传统 ResourceBarrier 的深度目标按抓帧结束时的物理资源状态读回。若只观察到部分子资源的转换，无法确认整张纹理的状态，绑定记录会标记 `unknown_depth_resource_state`。标记会保留对应的绘制和 DSV 信息。

### 在命令列表中导出命名资源

在绘制或派发覆盖中写 `dump = Resource名称`，F8 实际采集的那一帧会把资源写入捕获目录。命名上传缓冲默认同时生成 `.buf` 和 `.txt`。只需要一种缓冲格式时，在目标前写 `buf` 或 `txt`。二进制保存全部资源字节，文本按完整的 16 字节寄存器显示浮点分量。

如果在写入期间按 F10 重载，尚未发布的命名资源描述和缓冲文件会被丢弃。要导出重载后的资源，请重新按 F8 采集。

`dump = desc Resource名称` 只生成 `.dsc`，记录该次命令实际选中的资源。缓冲描述包含分配字节数和步长，纹理描述包含原始宽高、mip 数、数组层数、DXGI 格式和采样参数。两者都包含 D3D12 对齐量、布局和资源标志。用 `dump = desc buf ResourceWeights` 或 `dump = desc dds ResourceAlbedo` 可同时保存描述与数据，两份文件使用相同的序号。即使设置了 `dump_mips = 0`，描述仍保留资源的完整尺寸。

对设置了 `compute_scope = recording` 的命名缓冲，可在同一次命令列表执行中先用 `clear` 或自定义计算着色器写入，再用 `dump = desc Resource名称` 查看 GPU 工作分配。描述中的 `byte_width` 是该分配的完整字节数，`flags` 记录实际 D3D12 资源标志，允许 UAV 的位为 `0x4`。`stride` 记录底层结构化缓冲的结构大小，普通 typed 或 raw 缓冲为 0。只读命名上传缓冲的描述沿用其绑定步长。在直接命令列表中，`dump = buf Resource名称` 和 `dump = txt Resource名称` 保存执行到这条命令时的 GPU 内容。可与 `desc` 合用。后续的清除或再次写入不会改动先前的转储。新一次录制需重新写入缓冲，清空别名后该别名也会跳过。

等到 GPU 提交完成，F8 才发布对应的 `.buf` 或 `.txt`。单次回读最多 64 MiB，一次抓帧最多申请 256 MiB。未提交的命令列表、提交前重置、读回前重放、F10 切换配置，以及限制复制的渲染通道、谓词或受保护会话，都会在 `log.jsonl` 的 `CommandDumpSkipped` 中留下序号和原因。抓帧结束最多等待已提交的命令回读两秒。

对一维 DDS 纹理和从受支持图像加载的二维纹理，`dump = dds Resource名称` 和 `dump = Resource名称` 都会生成 DDS。导出使用加载后的像素及其颜色空间。抓帧前修改磁盘文件时，已驻留的纹理仍导出原内容，F10 重新加载后才会使用新图像。在 `[Hunting]` 中设置 `dump_mips = 1` 会保留全部 mip、数组切片与立方体面。设为 `0` 只导出第一张图的最高分辨率层。一维纹理在两种设置下均保留 DDS 的 1D 维度。

命名二维文件纹理还可以导出 JPEG 预览。`dump = jpg ResourceAlbedo` 只保存第一张图的最高分辨率层，不含透明通道。`jpeg` 和 `jps` 也生成 `.jpg`。需要同时保留原始像素时，用 `dump = jpg dds ResourceAlbedo`，两个文件共用序号。即使 JPEG 写入失败，仍会尝试写入 DDS，并在同一序号下记录失败原因。可再加 `desc` 保存描述。

`dump = jpg_dds ResourceAlbedo` 优先生成 JPEG，失败时才按 `dump_mips` 设置生成 DDS。`jpeg_dds` 和 `jps_dds` 含义相同。一维纹理、BC 压缩纹理等不支持 JPEG 预览的资源会走这条回退路径。只请求 `jpg` 时，失败会在 `log.jsonl` 中记录 `CommandDumpSkipped`。这些 JPEG 选项仅用于命令列表的 `dump`。

```ini
[ShaderOverrideCapture]
hash = 0123456789abcdef
dump = buf ResourceWeights
dump = dds ResourceAlbedo
post run = CommandListCaptureAfter

[CommandListCaptureAfter]
dump = txt ResourceWeights
```

默认和 `pre dump` 在调用前执行。图形覆盖使用上面的 `post run` 写法在绘制后导出。普通 Dispatch 还可直接写 `post dump = ResourceWeights`。使用 `ref` 别名时读取该次执行时指向的资源，文件名保留命令中写的目标。每次执行都有独立序号，例如 `cmd-000001-[ShaderOverrideCapture]-ResourceWeights.buf`。段名或目标中的 Windows 文件名保留字符会替换成下划线。

要查看游戏纹理的描述，可在图形覆盖中先写 `ResourceCaptured = ref ps-t3`，再写 `dump = desc ResourceCaptured`。游戏二维纹理即使只绑定一个 mip，`.dsc` 仍记录底层分配的宽高、格式和完整 mip 数。命名引用保留赋值时选中的纹理，清空引用后再次执行会跳过。若同时请求 `desc dds`，游戏纹理会生成描述，`log.jsonl` 的 `CommandDumpSkipped` 行记录同一序号下跳过像素导出的原因。

纹理像素导出需要文件加载器创建的完整只读视图，或对该视图的命名引用。GPU 副本和游戏纹理可以导出二维分配描述。直接指定绑定槽、资源区间等 [DX11 定点导出写法](../dx11/frame-analysis#定点导出) 暂不支持。

#### 同时导出 JPEG、DDS 和 GPU 副本描述

将 `Albedo.png` 放在这份 INI 旁，把 `hash` 换成目标绘制的像素着色器哈希。已有匹配的图形覆盖时，把 `if` 到 `endif` 的命令放入该段，保留下方三个资源段。[复制纹理](./resources#保存纹理副本) 需要正在录制的直接命令列表。按 F10 重载后，开启 Hunting 并在目标可见时按 F8。

```ini
[ShaderOverrideDumpImage]
hash = 0123456789abcdef
if frame_analysis
    dump = jpg dds ResourceProbeImage
    ResourceProbeCopy = copy ResourceProbeImage
    ResourceProbeSaved = ref ResourceProbeCopy
    ResourceProbeCopy = null
    dump = desc ResourceProbeSaved
    ResourceProbeSaved = null
endif

[ResourceProbeImage]
filename = Albedo.png

[ResourceProbeCopy]

[ResourceProbeSaved]
```

第一条 `dump` 生成同一序号的 `.jpg` 和 `.dds`。`ref` 保留赋值时的 GPU 副本，清空 `ResourceProbeCopy` 后，第二条 `dump` 仍能以 `ResourceProbeSaved` 的名字生成另一个序号的 `.dsc`。复制失败时会保留目标原有的内容。每次保存引用后都要清空 `ResourceProbeCopy`，这样下次复制失败时就不会读到旧副本。导出后再清空 `ResourceProbeSaved`，释放这条引用。

把第二条 `dump` 改为 `dump = desc jpg_dds ResourceProbeSaved` 时，仍可得到描述。GPU 副本没有可供导出的只读上传数据，日志会记录 `no_immutable_texture_upload`。导出器不会用原文件的像素代替副本内容。

在 `log.jsonl` 中搜索 `CommandDumpSkipped`，用 `target` 核对段名和资源名，用 `occurrence` 对照文件序号。例如 `7` 对应 `cmd-000007-`。同序号的其他格式可能已成功写入。

| `CommandDumpSkipped` 的 `reason` | 排查方法 |
| --- | --- |
| `no_immutable_upload` | 检查文件路径和图像内容是否有效，确认别名尚未清空。 |
| `no_immutable_texture_upload` | 游戏纹理或 GPU 副本没有可用的文件上传数据。二维纹理可改用 `desc`。 |
| `partial_or_reinterpreted_view` | 检查视图是否只覆盖部分 mip、切片，或使用了与分配不同的格式。 |
| `unsupported_texture_dimension` | 多重采样纹理和三维纹理不能通过此命令导出像素。 |
| `texture_write_failed` | 检查输出目录及同序号文件。BC 压缩纹理可改用 `dds` 或 `jpg_dds`。 |
| `description_write_failed` | 检查捕获目录能否写入，以及同名 `.dsc` 是否已存在。 |
| `unsafe_copy_scope` | 录制缓冲复制处于渲染通道、谓词门控或受保护会话等受限上下文。 |
| `readback_budget` | 超出单次 64 MiB 或单帧 256 MiB 缓冲回读预算。 |
| `not_submitted` | 录制该命令的命令列表在抓帧结束前未被提交。 |
| `readback_timeout` | GPU 回读在抓帧结束后的 2 秒等待上限内未完成。 |
| `configuration_reloaded` | 回读或发布期间触发了 F10 重载，未发布结果被丢弃。 |
| `recording_discarded` | 命令列表在提交前被重置或丢弃。 |
| `replayed_before_readback` | 同一命令列表在回读完成前被再次重放覆盖。 |
| `buffer_write_failed` | 检查捕获目录权限及磁盘空间。 |

## 读数据

| 数据 | 用途 |
| --- | --- |
| Draw/Dispatch 顺序 | 找到部件实际绘制与计算位置 |
| IB/VB 绑定 | 确认 Hash、步长与索引范围 |
| 描述符/资源绑定 | 对照阶段槽与底层资源 |
| 计算生产者信息 | 判断模型是否先经过 GPU 蒙皮 |
| 实际资源文件 | 检查导出数据，不只依赖屏幕 Hash |

同一资源可有多个视图，Hash 相同不等于视图、偏移和用途相同。缺少某个资源文件时检查跳过/失败记录，不当作该资源内容为空。

F8 导出增强屏障纹理时，清单的 `enhanced_layout` 记录用于复制和恢复的 D3D12 布局。在只提交过一个 Direct 队列且没有未关闭外部命令列表的设备上，F8 可读回默认堆上的独立已提交（committed）、非共享、非跨适配器、非受保护、非 simultaneous-access 纹理，包括颜色与深度目标。读回要求已知整张纹理的非 `COMMON`/`UNDEFINED` 布局。布局只覆盖部分子资源、处于拆分或别名屏障中、停留在 `COMMON`/`UNDEFINED`，或设备有多个队列提交过命令列表时，可在 `BindResource` 行看到 `unresolved_texture_layout`，该行保留绑定信息，文件字段为空。

## 着色器

F9 抓取帧内着色器，输出目录由 `[Rendering] override_directory` 控制（默认位于所加载 `d3dx.ini` 旁的 `ShaderFixes`；显式留空会禁用 F9 导出）。等待完成后结合汇编、使用关系与 PSO 摘要分析；它不代替 F8 的完整资源抓取。

## 性能面板

F11 循环切换 Off、Overview、Buckets、Counters。F12 冻结或恢复当前显示。TIMING 版提供详细计时，数据可用性取决于构建。

定位工具与抓帧会引入额外开销。比较 Mod 性能时保持同场景、同 DLL 构建与相同面板/工具状态，不把抓取期间的停顿当作正常帧率。

## 日志

通过 [DX12 MCP 日志监控](./mcp#启动、卡死和闪退日志)，可以在启动前开启采集，并在卡死或退出后读取已收到的诊断记录。

```powershell
Get-Content .\d3d12_log.txt -Tail 200
Select-String -Path .\d3d12_log.txt -Pattern 'failed|unsupported|warning|error' | Select-Object -Last 50
```

在实际部署目录执行。复现后另存日志；TIMING 构建部署会轮转旧日志。反馈异常时附触发步骤、配置和对应抓取目录中的相关文件。
