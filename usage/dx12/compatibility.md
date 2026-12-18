# DX11 配置迁移范围

按当前仓库运行时整理。节名被识别或某个字段被存入内部结构，不等于已经接入执行。

| 功能 | DX12 |
| --- | --- |
| Include、递归加载、排除规则、命名空间 | 可用 |
| global/local/persist、分支、基本四则与逻辑表达式 | 可用 |
| Key cycle/hold/toggle、反向循环、标量过渡 | 变量和 IniParams 分量均可按线性或余弦曲线过渡，支持逐档条件、激活与释放回调，见[按键配置](./mods#让变量平滑变化) |
| TextureOverride、ShaderOverride | 全面支持精确哈希与模糊描述匹配（全 4 种 `match_usage`、全 8 位 `match_bind_flags`、`match_misc_flags`、`match_stride`、实值数值 `match_uav_bytes`、`match_cpu_access_flags` 与按 `match_priority` 升序/精确优先排序），创建期资源覆写（`Format`+清除值同步、`Width`/`Height`、`width_multiply`/`height_multiply`、`Iteration`、`override_byte_width`/`override_vertex_count`、typed UAV VLR 扩容与创建失败回退重试）、`deny_cpu_read`、`expand_region_copy`，以及 `[ShaderOverride]` 的 `depth_filter`（`depth_active`/`depth_inactive`）、`disable_scissor` 与 `allow_duplicate_hash` 多段合并执行，详见[编写替换](./overrides)与[TextureOverride 与模型替换](./texture-overrides) |
| Resource 文件、资源别名、复制选项与持久 UAV | 支持文件/内存资源（含 `.ico`/`.jxr`/`.wdp`/`.webp`、内联 `data=`、`Texture1DArray`/`Cube`/`CubeArray`/`mips=0`）、别名、完整 `[Resource*]` 创建选项（`depth`/`msaa`/`msaa_quality`/`width_multiply`/`height_multiply`/`bind_flags`/`misc_flags`/`match_dhash`/`match_confidence`）、通用复制选项（`copy_desc`/`raw`/`set_viewport`/`no_view_cache`/`reuse_unchanged`/`mono`/`resolve_msaa`）、`copy`/`copy_desc`/`ref` `->Region`（含括号内逗号、`Pool[i]`、`this`、缓冲 SRV/UAV 与图形表/根 CBV/VB/IB 窗口）、`Resource = copy ib\|ps-tN\|ps-uN\|o-uN`、Append/Consume UAV 计数器、纹理副本复用池以及 `Texture1D`/`RWTexture1D`/`Texture2D`/`RWTexture2D`/`RWTexture2DArray`/`Texture3D`/`RWTexture3D` 持久可写纹理 |
| CustomShader | 完整支持全 5 图形阶段（`vs`/`hs`/`ds`/`gs`/`ps` 任意组合、单阶段覆写继承与 `ps = null`）、独立计算 `cs`、DXC/FXC `#include` 与 `-O3` 磁盘缓存、逐 RT 混合与掩码（`blend[0..7]`/`alpha[0..7]`/`mask[0..7]`）、显式 `rasterizer_state_merge`/`blend_state_merge`/`depth_stencil_state_merge`（`false` 重置为 D3D 默认、`true`/省略继承调用者）、`flags`（全部 22 个 `D3DCompileFlags`，同步支持 FXC SM5 与 DXC SM6 及按标志隔离缓存）、自定义采样器与 `sampler = null`、`o0`–`o7`/`oD`、Stream Output（`so_decl`/`stream_output`/`so_stride`/`so_rasterized_stream` + `so0`–`so3` 与原生 GPU `drawauto`）、独立图形 CBV/UAV/多空间、Agility SDK 子对象 29 与游戏 PSO `IniParams` 根签名自动注入，见[CustomShader](./custom-shaders) |
| Present、CommandList、Clear 事件与内置段 | 完整支持独立与游戏绑定 `Present`、`CommandList`（含 256 层递归保护、`CheckTextureOverride = Resource*`、`clear`/`store`/`dump = this`、`o-uN` 别名、`ib`/`vbN = null\|unless_null`）、运行时回调代理、四个 `[Clear*]` 事件段（含裸 `dispatch`/`dispatchindirect`）、`[Constants]` `Resource = ref`/`reset_per_frame_limits`/`analyse_options`、`BuiltIn*` 内置段、`special = draw_3dmigoto_overlay`，以及全链路 `pre`/`post` 资源绑定恢复与动态子命令 `abort` 传播 |
| ShaderRegex 无 Pattern 的模型筛选 | 可用 |
| ShaderRegex PCRE2 Pattern 指令匹配 | DXBC SM4／SM5、DXIL SM6 可用，支持 F10 重载 |
| ShaderRegex Pattern.Replace | DXBC 和保持原管线接口的 DXIL 图形与计算着色器可用，支持捕获引用和 F10 重载 |
| ShaderRegex InsertDeclarations 与 temps | DXBC SM4／SM5 支持逐行插入声明和分配临时寄存器。DXIL SM6 全面支持单行/多行/压缩/不透明命名类型、模块内只读常量与 `unnamed_addr` 查找表、默认地址空间可写全局变量与 `alias`、计算着色器 `external` 与隐式 `addrspace(3) global ... undef` 线程组共享内存、`declare` 原型、`define internal` 内部辅助函数、`attributes #N` 属性组与非 `!dx.*` 元数据节点，并可用 `temps` 自动分配 SSA 名称 |
| 显式 ShaderFixes 与 ShaderRegex 绘制命令 | 支持 VS/HS/DS/GS/PS/CS 的 `.bin`、HLSL `_replace.txt`、DXBC `.txt` 与 SM6 DXIL `.txt` 汇编替换（含零售签名校验与 `.bin` 缓存防篡改重建），按实际绑定的着色器阶段决定优先级，支持 F10 热重载与历史文件回退 |
| 着色器 `filter_index` | 可从命令列表读取六个阶段的索引，支持 ShaderOverride 和 ShaderRegex |
| 纹理 `filter_index` 与 `->tocandidate` | 绘制和普通游戏派发可[查询固定 SRV 槽的匹配](./texture-overrides#在命令列表中查询匹配)，支持空间 0 的 t0 到 t127 |
| ShaderRegex 磁盘缓存 | DXBC、DXIL 均支持跨启动复用命中、未命中和补丁。DXIL 补丁重新校验签名和游戏管线接口。见[缓存配置](./shaders#跨启动复用-shaderregex-结果) |
| ShaderRegex DXIL 指令改写 | 从 F9 导出的 DXIL 文本改写指令，保留根签名，使用 DXC 重新汇编、签名验证，并核对资源绑定与结构化缓冲区步长 |
| 6 阶段目标、输出/流输出、动态槽与槽范围 | 全面支持 `vs`/`hs`/`ds`/`gs`/`ps`/`cs` 6 阶段目标、`o0`–`o7`/`oD`/`so0`–`so3` 重绑与自动恢复、`bb`/`r_bb`/`f_bb`/`iniparams`/`cursor_mask`/`cursor_color` 只读源、动态槽表达式（如 `ps-t[$i]`、`vb[$i]`、`o[$i]`、`so[$i]`、`cs-t[$i]`）以及闭区间槽范围（如 `ps-t[0:2]`、`cs-t[$a:$b]`、Pool↔槽区间、重叠槽到槽快照与 `CheckTextureOverride` 区间传播） |
| Pool 与 Region | `[Pool*]` 完整支持通用资源与变量池（文件纹理、RT/DSV/UAV 纹理、VB/IB/CB/RWStructuredBuffer 等任意模板；`ring`/`fifo`/`static`/`spatial` 4096×256×4096 空间网格索引；`$Pool[i]`、`pre`/`post` 赋值与 `pool_persist_variables` 持久化；超时淘汰与 `Pool[i]->LastFrame`；`pool_lazy_initialization`、`pool_element_type_switch_reset`；整池代理 `PoolA = ref\|copy_desc\|null PoolB`；按槽 `max_copies_per_frame` 与 `reset_per_frame_limits = PoolName`；`#Pool`、`Pool[a:b]` 区间复制与槽范围互拷）；缓冲区全面支持 `copy`/`copy_desc`/`ref` `->Region(offset, length)` |
| 资源 getter、`#`、`@`、着色器反射与区域哈希 | 完整支持 `@` 身份标识（`@Resource`/`@Pool`/`@Pool[i]`/`@Filter`/`@slot`/`@null`），命名资源、池槽 `Pool[i]`、`ib`/`vbN`/`o0..7`/`oD`/`so0..3`/`*-cbN`/`*-tN`/`ps-u0..63`/`cs-u0..63`/`null` 的 `->width`/`height`/`array`/`mips`/`format`/`offset`/`stride`/`size`/`bindflags`/`sourcestride`/`getmatchformat`/`originalformat`/`tocandidate`/`hammingdistance`，`vbN->ElementFormat`/`ElementOffset`，6 阶段着色器静态反射（`vs/hs/ds/gs/ps/cs->cb_*/srv_*`），`[Rendering] cache_resource_data` + `track_region_hashes` + `->HashRegion` + `->SpatialHash`，以及扩展 `draw_has_override_slots`（含 `o0..7`/`oD`/`so0..3`/6 阶段 `-t`/`-cb`/`-u`/模糊缓冲规则） |
| 感知哈希 dHash、`[Filter*]` 与贴图快照 | 完整支持 64 位 GPU dHash 计算着色器（含纯色 RGBA 温度计回退、`[Rendering] dhash_mip_size` / `dhash_allow_rehash`）、`[Filter*]` 过滤段与代理链（`FilterA = [ref] FilterB \| null`）、`Filter->Format`/`Confidence`、`->HammingDistance(...)`、`ps-t[Filter*]` 与 `ps->MatchTextures(Resource\|Pool[i])`（含格式门控、置信度阈值与最小距离竞争），以及 `run = SnapshotInitialTextures` / `SnapshotOriginalTextures` / `RestoreInitialTextures` / `RestoreOriginalTextures`（裸 `RestoreOriginalTextures` 默认 `post` 阶段） |
| 一元数学函数、二进制字面量、幂、float32 位模式比较、位运算、位移 | 可用，见[表达式](./expressions) |
| `random(上限)` | 可用，支持变量、负上限和嵌套表达式 |
| `locked` | 支持只读全局标量，声明和持久化规则见[表达式](./expressions) |
| clear | 完整支持命名 RTV/DSV/UAV 纹理（1D/2D/2DArray/3D）、RW/Raw 缓冲、可写 `->Region` 引用，以及 `o0`–`o7`/`o[$i]`/`oD`（`depth`/`stencil`）/`bb`/`ps-uN`/`cs-uN` 管线槽清除，见[命令列表](./command-lists#清除渲染目标深度模板纹理与-uav-缓冲区) |
| store | 支持命名上传缓冲、已提交默认堆 UAV/SO 缓冲及游戏 `*-cbN`/`*-tN`/`*-uN`/`vbN`/`ib`/`soN`（含默认堆同步 GPU 读回）写入全局/局部标量或 `$Pool[$i]` 池变量，见[命令列表](./command-lists#从缓冲区读取标量) |
| Hunting 定位、标记模式、叠字与性能面板 | 完整支持同时多目标锁定（VS/PS/CS/GS/DS/HS/IB/VB/VB-Slot/RT，含 60 秒无操作自动超时、冲突告警、Peer Shader/Buffer 标记日志）、`marking_mode`/`next_marking_mode`/`marking_actions`/`show_original`/`toggle_mods`/`reload_fixes`、10 槽堆叠 5 级通知与动态 CJK/Unicode 字形叠字、5 页性能 HUD（含 `TopCommandLists`/`TopCommands` 全宽排行与 F12 冻结写日志），见[定位与导出](./hunting) |
| analyse_options | F8 捕获完整支持绑定筛选（含 `dump_indirect`）、`buf`/`txt`/`desc`/`dds`（含 3D DDS 与 MSAA 解析）/`jpg`/`jps`/`jpg_dds`、`persist`、`clear_rt`、`hold` 跨多帧持续抓帧、`dump_on_unmap`/`dump_on_update`、`share_dupes`、`symlink`、`filename_reg`/`filename_handle`、`mono`、二次按 `analyse_frame` 取消与 `ShaderUsage.txt`，见[帧分析](./frame-analysis#按调用选择导出资源) |
| `dump` 命令 | F8 录制期间完整支持命名资源及 `->Region(offset, size)`、通用池/文件纹理池单槽与区间（`Pool[a:b]`）、`this`、全部管线槽/动态槽/槽范围（`ib`/`vbN`/`vb[$i]`/`soN`/`o0..7`/`oD`/`bb`/`iniparams`/`*-cbN`/`*-tN`/`*-uN`/`o-uN`/`ps-t[a:b]`）以及原生 Render Pass 内自动延迟读回，见[帧分析](./frame-analysis#在命令列表中导出命名资源) |
| Preset 标量覆盖、激活条件、逐帧触发与排除 | 支持命名空间、命令去重、线性和余弦过渡，见[命令列表](./command-lists#用-preset-按帧覆盖变量) |
| 输入暂停模式、`[Rendering]`、`[Logging]`、`[Device]`、`[Loader]` 与 `[System]` | `[Input]` 暂停模式与 `optimize_hotkey_dispatch`（默认 `1`，每帧共享 VK 快照）及 `[Key*]` 锁定/未声明变量告警；完整 `[Rendering]`（含 `auto_check_texture_slots`/`track_texture_updates`（`0`/`1`/`2`）/`export_hlsl`/`export_shaders`/`export_binary`/`export_fixed`/`dump_usage`/`shader_hash`/`texture_hash`/`allow_buffer_resize`/`dhash_mip_size`/`dhash_allow_rehash`/`cache_resource_data`/`track_region_hashes`/`rasterizer_disable_scissor`/`track_implicit_index_buffers`）；Release 与 TIMING 全构建 4 级 `[Logging]`（`log_level`/`show_warnings`/`unbuffered`/`debug_locks` 锁顺序环检测）与 `CrashDumps/` 专用线程崩溃转储；`[Device]`（含 `upscale_mode = 1` 真实次级交换链、窗口钩子清理与 `force_full_screen_on_key`）；`[Loader]` 多目标 `targets = A \| B`/`check_target_even_without_loader`；`[System] proxy_d3d12` 代理链与冲突 `d3dx.ini`/UTF-16 BOM/非法 UTF-8 诊断，见[INI 与命名空间](./configuration) |
| D3D11On12 互操作游戏（如 Unity DX12） | 原生兼容 `D3D11On12CreateDevice`（基础 IID 包装、`ID3D12CompatibilityDevice`、`ID3D12SwapChainAssistant` 与设备/队列解包），直接使用 `d3d12.dll` 即可，无需切换为 `d3d11.dll`，见[排错](./troubleshooting#使用-d3d11on12-的-dx12-游戏例如-unity-dx12) |
| 显式实例绘制与 `drawauto` | 替换绘制与独立 Present 图形元素均支持 `drawinstanced`、`drawindexed`、`drawindexedinstanced`、`draw`/`drawindexed = auto` 及原生 GPU Stream-Out `drawauto` |
| 间接绘制、间接派发与原生 `ExecuteIndirect` | 独立 Present 与游戏绘制均支持 `drawinstancedindirect` / `drawindexedinstancedindirect` 读取只读或跨命令列表 GPU 写入的 UAV 缓冲；独立 CS 支持 [`dispatchindirect`](./shaders)；原生 `ExecuteIndirect` 完整支持 `ShaderOverride`/`ShaderRegex` 标量与资源操作（SRV/CBV/UAV/IA 改绑与恢复、`handling = skip`/`abort`、`CheckTextureOverride`、自定义绘制/派发）及 PreSkin 间接派发 |
| DX11 输入布局设置器、Stream Output | 输入布局支持作用域内的 `vb0..vb31->ElementFormat(semantic, index)` 与 `ElementOffset`（见[命令列表](./command-lists)）；Stream Output 完整支持 `so0`–`so3` / `so[$i]` 重绑恢复、`post soN`、`copy soN` 以及 `[CustomShader]` 自定义 `so_decl`/`stream_output` 流输出管线（自动增强 `ALLOW_STREAM_OUTPUT` 根签名） |
| DX11 立体驱动配置与专有桥接 | 不适用（NVAPI 3D Vision `[Stereo]`/`[ConvergenceMap]`/`[Profile]`、`proxy_d3d11`、DX11 Deferred Context 及驱动级 `depth_buffer_separation` 等 DX11 专有项） |

## 迁移顺序

1. 先确认游戏的 DX12 加载方案。
2. 重新捕获 Hash、槽位、draw/dispatch 参数。
3. 从单个静态贴图或模型开始，验证资源格式与布局。
4. 加入按键、变量与条件逻辑。
5. 最后处理 GPU 蒙皮、自定义着色器和复杂状态。

游戏能启动、INI 没有报错都不足以证明替换路径已执行。每次只增加一类行为，对照原画面与禁用 Mod 的结果。
