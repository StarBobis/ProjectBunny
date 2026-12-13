# DX12 替换与着色器：ShaderOverride、TextureOverride、PSO 与 CustomShader

本文面向 DX12 DLL 的使用者、Mod 作者与本仓库维护者，说明 `[ShaderOverride]`、`[TextureOverride]`、`[ShaderRegex]`、`[CustomShader]` 在 **当前源码** 中是如何被解析、注册、匹配和消费的。

- 用户侧的精简操作说明见 [`usage/dx12/shaders.md`](../usage/dx12/shaders.md)、[`usage/dx12/texture-overrides.md`](../usage/dx12/texture-overrides.md)、[`usage/dx12/custom-shaders.md`](../usage/dx12/custom-shaders.md)、[`usage/dx12/overrides.md`](../usage/dx12/overrides.md)。
- INI 语言本身的扩展语义见 [`ini-language-extensions/README.md`](ini-language-extensions/README.md) 与 [`ini-language-extensions/command-lists/README.md`](ini-language-extensions/command-lists/README.md)（该目录描述的是 DX11 侧的完整语言，DX12 只实现了其中一部分，见第 10 节）。
- 崩溃现场的排查入口见 [`DX12-崩溃自诊断.md`](DX12-崩溃自诊断.md)。

**证据基线**：本文所有结论均来自本仓库当前工作树的源码，文中给出 `文件:行号` 以便复核。凡是"游戏内实测"才能确认的结论，本文一律标注为待验证，不写成已验证行为。

> 约定：本文保留源码中的标识符原样（`ShaderOverrideConfig`、`DX12ModReplaceShaderBytecode`、`gReloadGeneration` 等），不做翻译；中文只用于解释语义。

---

## 1. 从 INI 到 GPU 的链路

### 1.1 加载、重载与"代际"（generation）

DX12 的 Mod 配置由 `MigotoIniLoader::LoadWithIncludes` 统一加载（`src/DirectX12/Config/DX12ConfigLoader.h:406`）：

| 行为 | 说明 |
| --- | --- |
| 根 INI | `d3dx.ini`。查找顺序为"当前工作目录 → DLL 所在目录"（`src/DirectX12/Config/DX12ConfigLoader.h:562`）；DX12 代理进程在 `src/DirectX12/Proxy/D3D12ProcessGate.h:130-131` 处按 DLL 目录拼接 `d3dx.ini`。 |
| `[Include] include` | 相对**包含它的那个 INI 所在目录**解析，递归加载（`DX12ConfigLoader.h:284`）。 |
| `[Include] include_recursive` | 目录递归加载 `.ini`；目录内 `.ini` 按文件名小写排序，目录也按小写排序，**文件先于子目录**（`DX12ConfigLoader.h:222`）。 |
| `[Include] exclude_recursive` | 排除名；`disabled` 前缀的名字总是被排除（`DX12ConfigLoader.h:91`）。 |
| `[Include] user_config` | 持久化文件，默认 `d3dx_user.ini`，**最后加载**，因此它的值覆盖其它 INI（`DX12ConfigLoader.h:346`、`DX12ConfigLoader.h:436`）。 |

加载成功后由 `DX12ModRuntimeLoad` 解析出各章节（`src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp:1265`）：

```cpp
Bunny::MigotoShaderOverrideParser::ParseSections(iniLoad.document, &shaderOverrides);
Bunny::MigotoShaderRegexParser::ParseSections(iniLoad.document, &shaderRegexes);
Bunny::MigotoTextureOverrideParser::ParseSections(iniLoad.document, &textureOverrides);
Bunny::MigotoResourceParser::ParseSections(iniLoad.document, &resources);
Bunny::MigotoCommandListParser::ParseSections(iniLoad.document, &commandLists);
```

**重载代际**是 DX12 的核心失效机制：

- 每次加载成功 `++gReloadGeneration`（`DX12ModRuntimeLoad.cpp:1538`），并把 `gShaderOverrideNegativeCacheGeneration` 同步为新代际（`DX12ModRuntimeLoad.cpp:1539`）。
- 重载会清空 `gShaderOverridePsoMatchCache`、把已记录 PSO 的 `replacementGeneration` / `skipGeneration` 归零（`DX12ModRuntimeLoad.cpp:1503`、`DX12ModRuntimeLoad.cpp:1560`）。
- `F10` 触发 `DX12ModRuntimeReload` → 先保存持久化设置再重新加载，因此 F10 是"保存 + 重载"（`DX12ModRuntimeLoad.cpp:1625`）。
- **首次加载是延迟的**：启动时只"预约"路径（`DX12ModScheduleInitialLoad`，`src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp:246`），真正加载要等到 `present > 2` 且距预约已超过 `kDeferredInitialModLoadDelayMs = 2000`（常量定义在 `src/DirectX12/ModRuntime/DX12ModRuntimeInternal.h:63`，判定处 `src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp:277`）。这意味着**进程刚起来的前几帧不会有任何 Mod 生效**。

### 1.2 章节前缀与命名空间

节名匹配一律是**前缀匹配、忽略大小写**（`MigotoShaderOverrideParserText::StartsWithI`，`src/DirectX12/Config/DX12Config.h:1087`）。因此 `[ShaderOverrideFoo]`、`[shaderoverridefoo]` 都会进入同一类解析器。

前缀型节（`TextureOverride`、`CommandList`、`ShaderOverride`、`CustomShader`、`ShaderRegex`、`BuiltInCommandList`、`BuiltInCustomShader`、`Pool`、`Resource`、`Key`…）在命名空间化的 INI 中会被改名为 `前缀\命名空间\原名`（`DX12Config.h:121`、`DX12Config.h:190`）；**精确匹配**的节（`[Present]`、`[Constants]`、`[System]`、`[Logging]`、`[Hunting]`、`[Device]`、`[Rendering]`、`[Loader]`、`[Profile]`、`[Stereo]`、`[ConvergenceMap]`）是全局共享的，不会被命名空间改名（`DX12Config.h:137`、`DX12Config.h:157`）。

这一点很重要：`[Present]` 里的 `run = CustomShaderX` 与 `[CustomShaderX]` 处在不同命名空间时，引用会被解析成同命名空间的版本（`ResolveNamespacedSectionReference`，`DX12Config.h:206`）。

### 1.3 热路径开关

解析完成后运行时只打开确实需要的开关（`DX12ModGetHotPathFlags`，`src/DirectX12/ModRuntime/DX12ShaderOverrideRuntime.cpp:170`）：

| 标志 | 打开条件 | 置位位置 |
| --- | --- | --- |
| `DX12_MOD_HOT_SHADER_OVERRIDES` | 存在 `[ShaderOverride*]`（`gHasShaderOverrides`）**或**存在"带可执行动作的 ShaderRegex 组"（`gHasShaderRegexes`）。 | `DX12ShaderOverrideRuntime.cpp:181` |
| `DX12_MOD_HOT_IA_RESIDENT_STATE` | ① 有 Draw/Dispatch 侧覆盖工作且 `gHasIaResidentStateRequirements != 0`；② **或**存在绑定期静态 IA 替换（`gHasStaticIaReplacements != 0`，这是独立路径，源码刻意不把它挂到 `FLAG_SHADER_OVERRIDES`）。 | ① `:183-184`　② `:213-214` |
| `DX12_MOD_HOT_PRESENT_REPLACEMENT` | `gHasPresentRuntimeEffect != 0`，即 `[Present]` 侧存在运行时效果。**这是第 8.6 节整条 `[Present]` 路径的总闸门。** | `:185-186` |
| `DX12_MOD_HOT_PRE_SKIN_PROBE` | `gHasTextureOverrides != 0 && gHasShaderTriggeredTextureOverrides != 0`（存在被着色器触发的 TextureOverride）**且** `gHasPreSkinTextureOverrideCandidates != 0`（存在 PreSkin 候选）。 | `:187-190` |
| `DX12_MOD_HOT_PRE_SKIN_BINDING_TRACK` | 只在 `PRE_SKIN_PROBE` 打开的前提下置位：`gHasActivePreSkinTextureOverridesFast != 0`（有活跃的 PreSkin 覆盖）**或** `gPreSkinBindingIdleFrames < kPreSkinBindingIdleMax`（绑定追踪尚未连续空闲到上限）。 | `:191-197` |
| `DX12_MOD_HOT_DRAW_SRV_SLOT_REPLACEMENT` | 存在被着色器触发的 TextureOverride **且** `gHasDrawSrvTextureReplacementOverrides != 0`（存在 `ps-tN` / `vs-tN` / `this =` 的绘制期槽位替换）。 | `:199-201` |
| `DX12_MOD_HOT_SHADER_DESCRIPTOR_TRACK` | `gHasShaderDescriptorTextureOverrideTriggers != 0`（着色器侧的描述符型 TextureOverride 触发器）。 | `:202-205` |

`DX12ModHasActiveShaderOverrides()` 返回的就是第一个标志（`DX12ShaderOverrideRuntime.cpp:137`）。**没有 ShaderOverride 时，整条 PSO 替换与绘制解释路径都不会进入。**

同理，**没有 `DX12_MOD_HOT_PRESENT_REPLACEMENT` 时 `[Present]` 章节完全不会被执行**——`DX12ModPreparePresentReplacement` 在 `src/DirectX12/ModRuntime/DX12CommandListExecutor.cpp:266` 据此提前返回。

---

## 2. 哈希约定

### 2.1 着色器哈希：64 位 FNV-1a

DX12 的着色器哈希是 **DXIL 字节码的 64 位 FNV-1a**（偏移基 `14695981039346656037`、素数 `1099511628211`）：

- 运行时：`DX12ModHashShaderBytecode`（`src/DirectX12/ModRuntime/DX12ShaderOverrideRuntime.cpp:125`）
- 导出工具：`Fnv1a64`（`src/DirectX12/ShaderTools/DX12ShaderDump.cpp:112`）

两者是**同一算法**，所以 F9 导出的哈希可以直接填进 `[ShaderOverride] hash =`。哈希对象是 `D3D12_SHADER_BYTECODE` 的**原始字节**（`pShaderBytecode` / `BytecodeLength`），不是反汇编文本、不是 DXBC。

### 2.2 资源哈希：32 位

TextureOverride 用的资源哈希是 32 位（`MigotoTextureOverrideParser::ParseHash`，`src/DirectX12/Config/DX12Config.h:1345`）。它由三条不同的计算路径产生，都落在同一个 32 位通道上：

| 用途 | 函数 | 位置 |
| --- | --- | --- |
| 索引 / 顶点缓冲（IA）内容视图哈希 | `DX12HashIaBufferContentView` | `src/DirectX12/Tracking/DX12ResourceContentHashing.cpp:1201` |
| 描述符（SRV / UAV / CBV）绑定哈希 | `DX12HashDescriptorBufferView` | `src/DirectX12/Tracking/DX12ResourceContentHashing.cpp:1547` |
| DX11 风格的纹理描述符哈希 | `Dx11StyleTexture2DDescHash` | `src/DirectX12/Resources/Dump/DX12TextureHashUtils.h:410` |

其中 `DX12HashIaBufferContentView` 是**元数据型**哈希（GPUVA / 大小 / 步长 / 格式 / 槽位），不含内容字节；`DX12HashDescriptorBufferView` 哈希的是描述符的 kind、view format、dimension、`firstElement`、`numElements` 等描述符字段。

抓取工具复制到剪贴板的格式也印证了这一点（`src/DirectX12/ShaderTools/DX12ShaderHunt.cpp:763`）：

- VS / PS / CS：`%016llx`（16 位十六进制，64 位）
- IB / VB：`%08x`（8 位十六进制，32 位）

### 2.3 书写规则与失败路径

| 场景 | 规则 | 失败行为 |
| --- | --- | --- |
| `[ShaderOverride] hash =` | 纯十六进制，可带 `0x` / `0X` 前缀，大小写均可，**最多 16 位十六进制**（64 位，`MigotoShaderOverrideParser::ParseHash` 拒绝超过 16 位）。 | 非法字符或超过 16 位 → 产生配置警告 `invalid shader hash=... (expected up to 16 hexadecimal digits)`，该行忽略，`hasHash` 保持 false。 |
| `[TextureOverride] hash =` | 同上，**最多 8 位十六进制**（32 位）。 | 非法字符或超过 8 位 → 整行忽略（`hasHash` 保持 false）。 |

两者均在位数超限时拒绝非法哈希（着色器 16 位、资源 8 位）。**排查时第一件事仍是确认哈希位数与来源匹配**，并检查加载诊断中的警告输出。

---

## 3. `[ShaderOverride]`

### 3.1 语法

```ini
[ShaderOverride<任意名字>]
hash = 0123456789abcdef
handling = skip
run = CommandListFoo
pre = CommandListBar
post = CommandListBaz
CheckTextureOverride = ps-t0
```

支持的键：

| 键 | 类型 | 说明 |
| --- | --- | --- |
| `hash` | 64 位十六进制 | **必需**。缺失或非法则不注册；同一哈希保留覆盖后的最新章节。 |
| `handling` | `skip` / `abort` | `skip` 跳过原始调用（见 3.4）；`abort`（含 `pre`/`post handling = abort`）中止当前阶段命令链。 |
| `filter_index` | 浮点/静态表达式 | 供命令列表读取 `vs`/`hs`/`ds`/`gs`/`ps`/`cs` 阶段筛选值；省略时匹配段读作 `1`。 |
| `model` | 着色器模型字符串 | 指定 `ShaderFixes` 中 `_replace.txt` HLSL 的编译目标（如 `ps_5_0`、`cs_6_0`）。 |
| `run` / `pre` / `post` | 命令列表引用 | `pre`/`pre run`/`prerun` 与 `post`/`post run`/`postrun` 是等价写法。 |
| `CheckTextureOverride` | 资源槽 | 取值为 `ib`、`vbN`、`cs-cbN`、`ps-cbN`、`vs-cbN`、`cs-tN`、`ps-tN`、`vs-tN`、`cs-uN`、`ps-uN`。阶段前缀识别 `vs-` / `ps-` / `cs-`，UAV 限 `ps-uN` / `cs-uN`。 |
| 其它动作键 | — | `draw` / `drawindexed` / `drawinstanced` / `drawindexedinstanced` / `dispatch` / `draw*indirect` / `dispatchindirect` / `vbN->elementformat`/`elementoffset` / `store` / `clear` / `dump` / `analyse_options` / `preset` / `exclude_preset` / `gpu_draw_gate` / 变量赋值 / `pre`/`post $x = ...` / `xNN = ...` / `Resource* = ...` / `Pool* = ...` / `this = ...` 等，与命令列表同一套动作语法。 |

### 3.2 注册与匹配：按 PSO 的着色器字节码哈希

`[ShaderOverride]` **不按绘制参数匹配**，只按着色器哈希匹配。匹配发生在 PSO 层面：

`FindShaderOverridesForPsoLocked`（`DX12ShaderOverrideRuntime.cpp:1031`）从 PSO 中取出着色器信息：

- 图形绘制按 VS、HS、DS、GS、PS 顺序检查实际绑定的阶段，执行命中原始哈希的覆盖。
- 计算派发检查 CS 的原始哈希。

匹配结果按 PSO 指针缓存到 `gShaderOverridePsoMatchCache`，缓存带代际；代际不匹配时重新计算（`DX12ShaderOverrideRuntime.cpp:945`）。

### 3.3 图形与计算的区别

| | 图形（Draw） | 计算（Dispatch） |
| --- | --- | --- |
| 参与匹配的着色器 | VS、HS、DS、GS、PS（全部 5 个图形阶段） | CS |
| 章节命令列表执行 | 绘制解释器内 | 计算解释器内 |
| `handling = skip` 的作用 | 跳过该 PSO 上的原始直接绘制 | 跳过该 PSO 上的原始直接 dispatch |

### 3.4 `handling = skip`

`handling = skip` 的语义**不是**"跳过这一段绘制"，而是"**凡是使用这个着色器的直接绘制/派发都跳过**"（间接 `ExecuteIndirect` 原始调用始终执行）。

判定发生在 PSO 记录上（`UpdateStoredPsoSkipLocked`、`DX12ModGetPipelineStateSkipFlags`、`BuildGraphicsOverrideMatchLocked`）：

- 计算 PSO：`skipDispatch = ShaderBytecodeHasSkipLocked(record->computeDesc.CS)`；
- 图形 PSO：遍历全部 5 个图形阶段（`VS`、`HS`、`DS`、`GS`、`PS`），任一阶段标记 `handlingSkip` 即置位 `skipDraw`。

因此只要 VS、HS、DS、GS 或 PS 中任一阶段被标记 skip，**整个 PSO 的所有直接绘制都被跳过**。

**这是 DX12 里最容易误伤的一项**：同一着色器被多个模型共用时，skip 会同时隐藏它们。

### 3.5 命令列表与时序

`[ShaderOverride]` 的 `pre` / `run` / `post` 展开为 `CommandListLinks`，执行顺序固定为 **pre → main → post**（`RunCommandListLinks`，`src/DirectX12/ModRuntime/DX12CommandListExecutor.h:1703`）：

1. `pre` 列表按声明顺序执行；
2. `main`（即 `run`）列表按声明顺序执行；
3. `post` 列表按声明顺序执行。

其中：

- `pre` / `main` 在绘制**之前**执行（`includePost = false`），`post` 在绘制**之后**执行（`includePost = true`）。
- `post` 列表是在 `DX12ModRunPostShaderOverrideReplacement` 里单独跑的（`DX12ShaderOverrideRuntime.cpp:1755`），它会在**同一绘制点**再次构造一次执行器，只跑 post 列表与排队的 post TextureOverride。
- 递归深度上限 **16**；超过即停止展开（`DX12CommandListExecutor.h:1707`、`DX12CommandListExecutor.h:1417`）。
- 同一命令列表被递归调用时用栈检测防止自引用（`EnterCommandList` / `LeaveCommandList`，`DX12CommandListExecutor.h:1744`）。

`[ShaderOverride]` 的动作流本身在 `pre`/`main` 阶段执行（`RunShaderOverride`，`DX12CommandListExecutor.h:232`）：先登记 post 列表，再按 `handlingSkip` 设置 skip，最后执行 `commandLists` 与 `actions`。

### 3.6 `CheckTextureOverride`

`CheckTextureOverride = ps-t0` 是一条**动作**，不是匹配条件。它声明："执行本章节时，需要检查绑在 `ps-t0` 上的资源是否命中某个 `[TextureOverride]`"。

它的作用是**扩大绘制决策的预取范围**：绘制决策需要知道哪些 IA 槽位与哪些描述符槽位必须先算哈希，才能决定这次绘制是"必然不匹配"还是"需要继续匹配"。`RequireTargetLocked` 把 `CheckTextureOverride` 的目标翻译成目标计划里的必需项——索引缓冲、顶点缓冲槽位或描述符目标（`src/DirectX12/ModRuntime/DX12ShaderOverrideIaTargetPlanUtils.h:17`），计划由 `BuildDrawPlanLocked` 汇总（`DX12ShaderOverrideIaTargetPlanUtils.h:169`）。

因此：

- 不写 `CheckTextureOverride` 的章节，运行时不会为对应槽位计算哈希，可能匹配不到依赖该槽位的 TextureOverride；
- 写了但目标槽位不存在（例如该 PSO 没有 `ps-t0`），该槽位不会有绑定可检查，匹配自然落空。

### 3.7 失败路径

| 现象 | 原因 | 位置 |
| --- | --- | --- |
| 章节完全不生效 | 缺 `hash`，或 `hash` 含非十六进制字符 | `DX12Config.h:1160`、`DX12Config.h:1194` |
| 改了哈希没反应 | 哈希与该 PSO 各阶段的原始着色器都不匹配 | `DX12ShaderOverrideRuntime.cpp:1031` |
| F10 后仍看到旧着色器 | 已录制的命令列表重放时沿用录制时的管线。对有完整记录的游戏 PSO，新录制的绑定会按当前代际重新选择着色器。 | `DX12ModGetReplacementPipelineState` |
| 命中章节但命令列表没跑 | 章节没有运行时效果（命令列表既无可执行动作也无 IO 效果），会被预检剔除 | `CommandListRuntimeEffectLocked`，`src/DirectX12/ModRuntime/DX12ShaderOverrideIaTargetPlanUtils.h:10` |

---

## 4. `[TextureOverride]`

### 4.1 注册条件与桶

`[TextureOverride]` 的注册条件是 **或**关系（`DX12Config.h:1788`）：

```cpp
if (hasHash || config.hasVertexLimitRaise || config.hasCsHash || hasDrawContextMatch)
    (*textureOverrides)[config.hash].push_back(config);
```

即：写了 `hash`、写了扩容字段（`override_byte_stride` / `override_vertex_count` / `uav_byte_stride`）、写了 `cs_hash`、或写了任一 `match_*` 绘制上下文字段，章节都会被注册。**只有这四类都没有的章节会被丢弃**（例如只写 `ib =` 的章节不会被注册）。

没有 `hash` 的章节进入 **hash = 0 的通用桶**。运行时候选集分两批取：先取 hash=0 的通用批（`FindIaTextureOverridesCached(target, 0, ...)`），再取哈希命中批（`src/DirectX12/ModRuntime/DX12TextureOverrideMatching.cpp:1662`、`DX12TextureOverrideMatching.cpp:1670`）。所以"不写 hash、只写 `match_index_count = 300`"的章节可以对**任何**索引数为 300 的绘制生效——这是它最容易被滥用的地方。

### 4.2 匹配字段

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `hash` | 32 位十六进制 | 资源哈希。 |
| `match_vertex_count` | 数值匹配 | 绘制顶点数。 |
| `match_index_count` | 数值匹配 | 绘制索引数。 |
| `match_instance_count` | 数值匹配 | 实例数。 |
| `match_first_vertex` | 数值匹配 | 首顶点。 |
| `match_first_index` | 数值匹配 | 首索引。 |
| `match_first_instance` | 数值匹配 | 首实例。 |
| `match_priority` | 整数/静态表达式 | 匹配优先级，加载/F10 时求值并向零截断，**数值大者优先**。 |
| `filter_index` | 浮点/静态表达式 | 命中时返回给 `ps-tN` / `cs-tN` 等槽位查询的值（配合 `->tocandidate` 区分未命中与 0）。 |
| `match_indexed_draw` | `1` | 直接按非零 IB `hash` 与精确 `match_first_index` / `match_index_count` 触发，无需 `ShaderOverride`。仅写 `ps-tN = Resource...` 时也无需 `handling = skip` / 显式 `drawindexed`，可直接保留原始绘制并应用 SRV 替换。 |
| 资源描述匹配 | 尺寸/格式/标志 | 无 `hash` 规则支持 `match_width`、`match_height`、`match_depth`、`match_array`、`match_mips`、`match_type`、`match_usage`（`default`/`dynamic`）、`match_cpu_access_flags`、`match_bind_flags`（`render_target`/`depth_stencil`/`unordered_access` 显式掩码）、`match_byte_width`、`match_msaa`、`match_msaa_quality`、`match_format`。 |
| `cs_hash` | 64 位十六进制 | 限定计算着色器哈希（PreSkin 路径）。 |

数值匹配支持比较前缀（`ParseNumericMatch`，`DX12Config.h:1410`），按下列顺序判定：

```text
<=   >=   !   =   <   >
```

无前缀时等价于 `=`。比较运算符之后的数字用 `wcstoul(..., 0)` 解析（**基 0**，因此 `0x10` 会被当成 16 进制，`DX12Config.h:1392`）。

匹配判定在 `TextureOverrideMatchesDrawContext`（`DX12TextureOverrideMatching.cpp:31`）——六个字段全部满足才算命中，**是 AND 关系**。

### 4.3 替换字段与"分支深度"规则

这是 DX12 与 DX11 差异最大的一块。`[TextureOverride]` 的绑定类字段在**顶层**和**分支内**语义不同（`DX12Config.h:1515`）：

解析时维护一个 `branchDepth`：遇到 `if ` 开头的控制流行 +1，遇到 `endif` -1（`DX12Config.h:1543`）。

| 字段 | 顶层（`branchDepth == 0`） | 分支内（`if` / `else`） |
| --- | --- | --- |
| `ib = X` | 记入 `indexBufferResource`，同时产生一条运行时动作 | 只产生运行时动作（分支依赖） |
| `vbN = X` | 记入 `vertexBufferResources[N]`，同时产生运行时动作 | 只产生运行时动作 |
| `ps-tN = X` / `vs-tN = X` | 按源行顺序执行，嵌套命令与显式绘制可观察到当前槽 | 同一动作，由 VM 判定分支 |
| `this = X` | 记入 `drawReplaceThisResource`，静态快路径 | 置 `hasConditionalThisReplacement = true`，产生 `SetThisResource` 动作 |
| `ib = null` / `vbN = null` | 置 `explicitNullBindings = true`，**不**产生指向 `Resourcenull` 的动作 | 同左 |

顶层 IB、VB 和 `this` 保留加载时可以判定的字段。PS/VS 槽赋值由命令列表在绘制时执行，同槽多次赋值之间可以插入捕获、嵌套调用和绘制。

注意 `else` **不会**改变 `branchDepth`——只有 `if ` 与 `endif` 会。所以 `if`/`else`/`endif` 结构里，绑定行一律处于分支内。

### 4.4 计算（PreSkin）相关字段

| 字段 | 说明 |
| --- | --- |
| `cs_hash` | 64 位，限定计算着色器。 |
| `match_cs_tN_hash` | 32 位，计算输入 SRV 的资源哈希，`N` 为槽位。 |
| `match_srvN_hash` | 同上，`match_srv` 前缀的等价写法。 |
| `cs-tN` | 计算输入资源引用（`[Resource...]` 名）。 |
| `srvN` | 同上，`srv` 前缀的等价写法。 |
| `match_uav_bytes` | **只记录"存在"标记，数值本身被丢弃**（禁用静态贴图替换并清空维度匹配标记）。不能把它当成精确的输出字节筛选。 |
| `original_vertex_count_offset` | 逗号分隔的 4 字节对齐 CBV 字节偏移列表，用于限定 PreSkin 顶点数改写位置。 |
| `cs_palette_capture_draw` / `cs_palette_gpu_history` / `cs_palette_gpu_peer` | 控制原生绘制/GPU 历史/配对骨骼调色板采集（配合 `copy [recording] [previous|peer] palette vbN`）。 |
| `cs_palette_recording` / `cs_palette_previous_recording` | 向同设备后续录制命令发布当帧/上一帧骨骼调色板资源名。 |
| `cs_palette_srv_slot` / `cs_palette_srv_space` | 指定原生蒙皮调色板 SRV 槽号（默认 `2`）和寄存器空间（默认 `0`）。 |
| `cs_preskin_command_list` / `cs_preskin_palette_resource` / `cs_preskin_output_resource` | 配合 `[DX12Gates] descriptor_native_palette_views = 1` 运行单次派发自定义蒙皮 CS 并将输出重定向到 IA 顶点流。 |

这一组字段只在 PreSkin（GPU 蒙皮输出替换）路径上生效，且要求游戏本身存在对应的 compute dispatch 流程。运行时是否对某个 CS 哈希做探测，由 `DX12ModShouldProbePreSkinningForCs` 决定（`src/DirectX12/ModRuntime/DX12PreSkinRuntime.cpp:5549`），条件是"存在被着色器触发的 TextureOverride"且"存在 PreSkin 候选"。

### 4.5 扩容字段

| 字段 | 说明 |
| --- | --- |
| `override_byte_stride` | 顶点字节步长。 |
| `override_vertex_count` | 顶点数。 |
| `uav_byte_stride` | 输出缓冲步长。 |

派生量在解析末尾计算（`DX12Config.h:1779`）：

```text
overrideByteWidth  = overrideByteStride * overrideVertexCount
overrideNumElements = overrideByteWidth / uavByteStride
```

只要写了其中任意一个，章节就被标记为"扩容目标"（`hasVertexLimitRaise`）并进入 `gVertexLimitRaiseConfigs`。运行时会用 `DX12VertexLimitRaiseConfig` 日志行回报实际生效值（`DX12ModRuntimeLoad.cpp:1596`）。

### 4.6 排序与优先级

最终匹配结果按以下顺序排序（`SortTextureOverrideMatches`，`DX12TextureOverrideMatching.cpp:1607`）：

1. `match_priority` **降序**；
2. 章节名**小写升序**；
3. `matchedHash` 降序。

章节桶内的初始排序（解析结束时）同样是 `match_priority` 降序 + 章节名小写升序（`DX12Config.h:1792`）。

因此**同一 `match_priority` 下，章节名决定顺序**——不要依赖 INI 文件的先后顺序。

### 4.7 匹配阶段

TextureOverride 的匹配入口按目标类型分三路（`FindTargetTextureOverride`，`DX12TextureOverrideMatching.cpp:1629`）：

| 目标 | 匹配依据 |
| --- | --- |
| `ib`（索引缓冲） | 索引缓冲的**内容视图哈希** `DX12HashIaBufferContentView`（元数据型：GPUVA / 大小 / 步长 / 格式 / 槽位，不含内容字节）；未命中时再试"区域哈希" `DX12IaRegion::HashIndexBufferView`（`src/DirectX12/ModRuntime/DX12TextureOverrideMatching.cpp:1683`，定义在 `src/DirectX12/Core/Models/DX12BindingTrackerModels.h:256`）。 |
| `vbN`（顶点缓冲） | 顶点缓冲的**内容视图哈希** `DX12HashIaBufferContentView`；未命中时再试 `DX12IaRegion::HashVertexBufferView`（`DX12TextureOverrideMatching.cpp:1746`，定义在 `DX12BindingTrackerModels.h:265`）。 |
| `ps-tN` / `vs-tN` / `ps-uN` / `cs-uN` / `*-cbN` | 描述符（SRV / UAV / CBV）绑定哈希 `DX12HashDescriptorBufferView`（哈希描述符的 kind、view format、dimension、`firstElement`、`numElements` 等字段）（`FindDescriptorTextureOverrides`，`src/DirectX12/ModRuntime/DX12TextureOverrideMatching.cpp:1768`；哈希实现 `src/DirectX12/Tracking/DX12ResourceContentHashing.cpp:1547`）。 |

IA 侧还有一条"资源要求"规则（`TextureOverrideMatchesIaBinding`，`DX12TextureOverrideMatching.cpp:205`）：

- `handling = skip` 的章节**匹配它哈希命名的那个 IA 资源**——经典 3DMigoto 的 `[TextureOverride_IB_xxxxxxxx]` 写法就靠这条生效（`DX12TextureOverrideMatching.cpp:216`）。
- 非 skip 章节若要匹配索引缓冲，必须有 `ib =` 或 `drawindexed` 动作；匹配顶点缓冲必须有对应 `vbN` 且槽位相符。

### 4.8 执行时序

TextureOverride 的执行分三段（`RunTextureOverride`，`src/DirectX12/ModRuntime/DX12CommandListExecutor.h:598`）：

1. **pre**：先跑 `pre` 命令列表，再跑章节自身的动作（`RunTextureOverrideActions`），再跑 `main` 命令列表；
2. **post**：单独排队，由 `DX12ModRunPostShaderOverrideReplacement` 在绘制之后执行（`DX12ShaderOverrideRuntime.cpp:1781`）；
3. **绘制期槽位替换**：`ps-tN` / `vs-tN` / `this =` 的静态捕获在动作之后应用（`ApplyTextureOverrideDrawSrvResources`，`DX12CommandListExecutor.h:675`）。

注意 `pre` / `main` 的执行被 `mExecuteCommands` 门控（`DX12CommandListExecutor.h:632`），而 post 阶段即使 `preRuntimeEffect` 为 false 也会在 `QueuePostTextureOverride` 里排队（`DX12CommandListExecutor.h:622`）。

### 4.9 失败路径

| 现象 | 原因 |
| --- | --- |
| 章节毫无作用 | 既没有 `hash`，也没有扩容/`cs_hash`/`match_*` 字段 → 未注册（`DX12Config.h:1788`）。 |
| `this =` 不生效 | 写在分支里时走运行时动作路径，需要对应的运行时判定；不是加载期静态替换。 |
| `match_uav_bytes` 看起来没筛掉任何东西 | 该字段只存存在标记，数值被丢弃（`DX12Config.h:1663`）。 |
| 同哈希多章节，只有一个生效 | 对 `[ShaderOverride]` 成立：它的键是 `hash`，同名哈希的章节**互相覆盖**，只保留最后一个（`DX12Config.h:1195`）。`[TextureOverride]` 不同：同一 `hash` 的多个章节会**全部保留**并按 4.6 的规则排序。 |
| 优先级看起来随机 | 同 `match_priority` 时按**章节名**排序，不是按文件顺序（`DX12TextureOverrideMatching.cpp:1620`）。 |

---

## 5. PSO 记录与替换

### 5.1 拦截点

DX12 侧与本文相关的拦截点（`src/DirectX12/Hooks/DX12HookRegistry.h:145`）：

| 接口 | 槽位 | 作用 |
| --- | --- | --- |
| `ID3D12Device::CreateGraphicsPipelineState` | 设备包装器 | 原始着色器与 PSO 记录（`src/DirectX12/Presentation/DX12DeviceWrapper.h:476`）。 |
| `ID3D12Device::CreateComputePipelineState` | 设备包装器 | 同上（`DX12DeviceWrapper.h:527`）。 |
| `ID3D12GraphicsCommandList::SetPipelineState` | 命令列表包装器 | 替换 PSO 代入（`src/DirectX12/Core/CommandFlow/DX12CommandListStateCapture.cpp:153`）。 |
| `DrawInstanced` / `DrawIndexedInstanced` | 命令列表包装器 | 绘制覆盖解释器入口（`src/DirectX12/Hooks/DX12DrawHookFlow.h:88`）。 |
| `Dispatch` | 命令列表包装器 | 计算覆盖解释器入口（`src/DirectX12/Hooks/DX12DispatchHookFlow.h`）。 |
| `ExecuteIndirect` | 命令列表包装器 | 记录间接命令。着色器狩猎从当前 PSO 收集 VS、PS 和 CS。 |

### 5.2 PSO 记录内容

`DX12ModRecordGraphicsPipelineState`（`DX12ShaderOverrideRuntime.cpp:1903`）在 PSO 创建成功后**深拷贝**创建输入：

- `D3D12_GRAPHICS_PIPELINE_STATE_DESC` 全量拷贝；
- VS / PS / DS / HS / GS 的字节码**拷贝到自有缓冲**（`StoreShaderBytecode`，`DX12ShaderOverrideRuntime.cpp:29`），避免游戏释放原字节码后悬垂；
- 输入布局元素、语义名、StreamOutput 描述与 `CachedPSO` blob 同样拷贝；
- `pRootSignature` **AddRef 保活**（`DeepCopyGraphicsDesc`，`DX12ShaderOverrideRuntime.cpp:82`）。

计算 PSO 由 `DX12ModRecordComputePipelineState` 同法记录（`DX12ShaderOverrideRuntime.cpp:1954`）。

### 5.3 替换管线的产生

绑定已有记录的游戏 PSO 时，`DX12ModGetReplacementPipelineState` 先检查当前配置代际的缓存。需要创建管线时，它保存游戏描述符、设备和根签名的快照，在 Mod 锁外选择各阶段的字节码，再交给 `DX12CreateShaderFixPipeline` 验证。成功发布前再检查一次配置代际。

每个阶段先选有效的显式 ShaderFixes。驱动拒绝新文件时，在同一游戏管线上优先保留兼容的显式文件，再尝试本次配置生成的 ShaderRegex 字节码，最后回退到游戏阶段。相邻阶段可以一起参与链接。日志和屏幕警告会标出回退阶段的哈希和最终来源。 图形绘制只在本次绑定未采用显式文件的阶段链接 ShaderRegex 命令，按原始哈希指定的 ShaderOverride 继续执行。同一条游戏管线可在不同的命令列表上保有各自的绑定结果。 `filter_index` 使用同样的阶段来源，命令列表可用 `vs`、`hs`、`ds`、`gs`、`ps`、`cs` 查询伙伴着色器。显式 ShaderOverride 的索引优先，首个有效的正则索引可填补未配置的阶段值。

### 5.4 缓存与失效

F10 清空正则匹配与组装结果，更新文件索引和绘制计划。游戏重复绑定同一 PSO 时使用新代际。已经录好的命令列表保留原生管线和所需资源，可以在重载后重放。

### 5.5 根签名约束

替换 PSO **沿用游戏原本的根签名**（`DeepCopyGraphicsDesc` 只 AddRef，不替换 `pRootSignature`）。因此替换后的着色器必须与**游戏的根签名兼容**：

- 使用的 SRV / UAV / CBV 槽位必须在原根签名的 register space 中存在；
- 常量缓冲的寄存器号、大小与绑定方式不能超出原根签名声明；
- 原根签名的 visibility 决定新着色器能否看到某个资源。

驱动拒绝后，可用 `DX12ShaderFixFallback` 日志核对阶段哈希、错误码，以及最终使用的字节码来源。

---

## 6. 着色器二进制替换（`ShaderFixes`）

### 6.1 目录与文件名

主配置中的 `[Rendering] override_directory` 同时指定替换、编译缓存和 F9 导出目录。默认使用主 INI 旁的 `ShaderFixes`。用原始着色器的 16 位十六进制哈希和阶段命名，例如 `0123456789abcdef-ps.bin`。图形阶段包括 `vs`、`hs`、`ds`、`gs`、`ps`，计算阶段使用 `cs`。

### 6.2 生效路径

文件可独立生效。运行时先尝试有效的二进制文件，再尝试 HLSL `_replace.txt` 和 DXBC 汇编 `.txt`。没有选中的显式替换时，可执行第 7 节的正则替换结果。每阶段的文件优先顺序、时间戳规则和按 F10 重载的操作见[着色器覆盖与文件替换](../usage/dx12/shaders.md)。

### 6.3 约束

替换需要和原阶段、相邻着色器接口以及游戏根签名兼容。显式文件编译或驱动验证失败时，可在同一目录保留该游戏管线此前可用的文件替换。正则匹配从当前代际的游戏原始字节码重新开始。

### 6.4 导出的着色器

F9 保存原始字节码、反汇编和使用摘要。要编辑导出的 DXBC 汇编，可把 `<hash>-<stage>.asm.txt` 复制为 `<hash>-<stage>.txt`，编辑后按 F10。

---

## 7. `[ShaderRegex]`

### 7.1 当前支持的范围

DX12 可按 `shader_model` 与 `exclude_hash` 筛选，并对 **DXBC SM4/SM5** 与 **DXIL SM6** 的图形和计算着色器均支持 `.Pattern` 匹配、`.Pattern.Replace` 改写、`.InsertDeclarations` 声明插入、`temps` 临时寄存器/SSA 名称分配以及 `[Rendering] cache_directory` / `cache_shaders` / `export_fixed` 跨启动磁盘缓存与候选导出。

```ini
[ShaderRegexPixel]
shader_model = ps_6_0
exclude_hash = 0123456789abcdef
run = CommandListPixel
```

- `exclude_hash` 每行填写一个 1–16 位十六进制着色器 Hash，可带 `0x`。同组重复项合并。匹配时先排除当前 Hash，再链接命令。无效值会产生配置警告并禁用该组。
- `shader_model` 的值按空白切分成多个 token，统一转小写。
- 运行时用 PSO 里的实际着色器模型字符串比较，模型格式为 `ps_6_0` / `vs_6_0` / `cs_5_1` 这种 `前缀_主版本_次版本`（DXIL 优先于 DXBC）。
- 匹配到后，组的 `pre` / `run` / `post` 与动作按与 `[ShaderOverride]` 相同的顺序执行。

精确的 `.Pattern` 子节使用与 DX11 相同的 PCRE2 编译和匹配规则（在 `.Pattern` / `.Pattern.Replace` / `.InsertDeclarations` 中保留 `#` 开头行，仅跳过 `;` 注释）。模型和排除哈希先筛选候选项，运行时在锁外反汇编，按着色器哈希缓存命中和未命中，F10 后重新匹配。SM6 DXIL 补丁会通过 DXC 重新汇编、验证容器与签名，并核对资源绑定与结构化缓冲区步长；不兼容时回退游戏原着色器。具体 INI 示例见[着色器覆盖与模型筛选](../usage/dx12/shaders.md)。

### 7.2 寄存器、声明与过滤索引

| DX11 语义 | DX12 状态 |
| --- | --- |
| `.InsertDeclarations` | DXBC 支持插入 `dcl_*` 等声明；SM6 DXIL 支持模块级 `declare` 函数原型、单行命名类型、模块内 `internal [unnamed_addr] [addrspace(0)] constant`、`internal [addrspace(0)] global` 及计算着色器 `addrspace(3)` `groupshared` 全局声明。 |
| `temps` | 检查与命名捕获的冲突；DXBC 按名称顺序分配 `rN` 并更新/插入 `dcl_temps`（上限 4096）；SM6 DXIL 自动分配未占用 SSA 名称（`DX12DxilRegexTemps.h`）。 |
| `filter_index` | 可从当前绑定的着色器阶段读取（支持加载期表达式），覆盖带 Pattern 与仅按模型筛选的组。 |

---

## 8. `[CustomShader]`

### 8.1 元素识别与执行入口

`[CustomShader*]` 章节先被当作命令列表解析，再由 `DX12CustomShaderElementParser::BuildRegistry` 从动作流重建出元素规格（至少含一个阶段文件或一条渲染状态行）。DX12 当前支持四类实际执行入口：

1. **独立 `[Present]` 图形元素**（`vs` + `ps`）：由 `DX12PresentCommandLists.cpp` 在主交换链原生 Present 前/后直接录制并提交（无绘制帧也运行），支持条件分支、多次绘制、`ib`/`vb0..31`、`draw`/`drawindexed = auto`、`drawinstanced`/`drawindexedinstanced` 以及单参数 `drawinstancedindirect`/`drawindexedinstancedindirect`。
2. **游戏绘制调用的 VS/PS 图形元素**（从游戏 `[ShaderOverride]` 触发）：复用游戏当前渲染目标、视口、裁剪区、根签名与已绑定资源，支持 `topology`、作用域内 `ib`/`vb0..31`、三种 `auto` 计数、普通命名子表、全局变量/局部变量更新、阶段 `abort` 以及深度/模板/光栅化/混合覆盖。
3. **调用者管线派生图形元素（`scope = caller`）**：仅需提供 `ps`（`.hlsl` 或与调用者 SM 匹配的字节码如 `.cso`/`.dxil`）及可选状态覆盖，沿用调用者 VS、输入布局与根签名（见 `DX12CustomShaderPipeline.h`）。
4. **独立计算着色器元素（`cs = ...`）**：由 `src/DirectX12/ModRuntime/DX12CustomCompute.cpp` 执行，可从绘制覆盖或普通计算覆盖调用，支持 `dispatch`、`draw = from_caller`、`dispatchindirect`、`cs-tN`/`cs-uN`/`cs-cbN`（含游戏描述符表/根描述符/内联根常量/UAV 计数器/采样器继承与持久 `RWTexture2D` UAV）、`compute_native_inputs`、`compute_recording_context`、`compute_shared_uavs`、`compute_ini_params = local` 与录制期缓冲池。

### 8.2 阶段文件与编译

- 路径解析：绝对路径直接用；相对路径依次尝试 **INI 所在目录 → 加载根目录 → 原样**。
- 编译 profile：默认 `vs_6_0` / `ps_6_0` / `cs_6_0` 等（`main` 入口），预编译 `.cso`/`.dxil`/`.bin` 字节码也可直接加载。
- 后端顺序：先 **DXC**（`dxcompiler.dll` + `dxil.dll`，需同目录配对），必要时回退 `d3dcompiler_47.dll`。
- 编译缓存按路径 + profile 键并按文件最后写入时间失效（含负缓存），F10 重载时清空。

### 8.3 根签名与 IniParams

- **独立 Present 图形元素**共用共享图形根签名：space 0 的 SRV `t0`–`t127` + 静态线性 clamp 采样器 `s0`。`IniParams`（512 × `float4` 一维纹理）默认绑定到 **`t120`**，可通过 **`[Rendering] ini_params`**（`0`–`127`，负值禁用）调整。
- **独立计算 `CustomShader`** 按着色器反射动态构造根签名，可访问 CBV、SRV、UAV、采样器及可配置的 `IniParams`（支持 `Texture1D<float4>` 与 `Buffer<float4>`）。
- **游戏绘制图形元素与 `scope = caller`** 沿用游戏原始根签名。

### 8.4 管线状态与默认值

| 项 | 独立 Present 默认值 | 游戏绘制 / `scope = caller` 行为 |
| --- | --- | --- |
| `blend` / `alpha` | 默认关闭；支持 `disable`、3 项 `op src dst`、6 项含 Alpha 通道形式，以及跟在 `blend =` 后的独立 `alpha = op src dst` | 显式设置覆盖对应目标，省略时沿用调用者设置 |
| `blend_factor[0..3]` | **不应用**（独立 Present 不调用 `OMSetBlendFactor`） | 调用 `OMSetBlendFactor` 并在返回后恢复调用者原值 |
| `alpha_to_coverage` / `sample_mask` | 默认关闭 / `0xffffffff`（单采样目标仅 bit 0 生效） | 省略或无效时沿用调用者设置 |
| `fill` / `cull` / `front` | `SOLID` / `BACK` / 顺时针 | 同上（支持 `D3D11_FILL_*`、`D3D11_CULL_*` 前缀） |
| `depth_clip_enable`、`multisample_enable`、`antialiased_line_enable` | 默认 `TRUE` / `FALSE` / `FALSE` | 省略时沿用调用者设置（兼容 `RASTERIZER2` 窄/宽四边形线规则） |
| `depth_bias`、`slope_scaled_depth_bias`、`depth_bias_clamp` | 默认 `0` | 省略时沿用调用者设置；游戏启用动态深度偏移时跳过显式覆盖 |
| `depth_enable`、`depth_write_mask`、`depth_func` | 独立 Present 仅颜色目标，保持关闭 | 支持覆盖并在省略时沿用调用者（裸 `depth =` / `stencil =` 键不消费） |
| `stencil_enable`、`stencil_read_mask`、`stencil_write_mask`、`stencil_front`、`stencil_back`、`stencil_ref` | 保持关闭 | 支持按面覆盖及 `stencil_ref` 正反面保存/恢复（原值未知时跳过） |
| `topology` | 默认 `TriangleList` | 省略时沿用游戏拓扑，绘制后恢复 |
| `o0`–`o7` / `od` | 独立 Present 仅允许 `o0 = bb` 或 `o0 = set_viewport bb`（拒绝 `od`） | 游戏绘制沿用游戏当前渲染目标 |

### 8.5 描述符表、Present 回放与执行时序

- 独立 `[Present]` 在主交换链原生 Present 前（pre）与后（post）直接执行；若 `[Present]` 依赖游戏输入布局或游戏绑定（混合 `[Present]`），则在当帧首个适用绘制时记录元素，再由 `DX12PresentOverlayCompose` 统一提交。
- 独立 Present 图形元素的描述符表堆按帧轮转 4 槽 × 64 元素 × 128 槽，空槽预填 1×1 黑色纹理，按 `[Rendering] ini_params` 绑定 `IniParams` SRV。
- 完整用法示例与细节见 [`usage/dx12/custom-shaders.md`](../usage/dx12/custom-shaders.md) 与 [`usage/dx12/shaders.md`](../usage/dx12/shaders.md)。

### 8.6 失败路径与诊断

诊断事件统一打在 `DX12CustomShaderDiag` 日志通道。**该通道只在 TIMING 构建存在**：`DX12_LOG` / `DX12_LOG_FLUSH` 在非 TIMING 构建下被编译成空语句（`src/DirectX12/Core/Diag/DX12Diag.h:2197` 与 `:2206`），日志文件也只在 TIMING 构建里打开（`src/DirectX12/Resources/DX12RuntimeControl.h:112`）。因此下表事件在 Release 版**完全不会出现**，而不是"信息较少"。

| 事件 | 原因 |
| --- | --- |
| `event=replay_skip reason=invalid_spec` | 元素缺少 `vs` 或 `ps`（`src/DirectX12/ModRuntime/DX12CommandListExecutor.cpp:828`）。 |
| `event=replay_skip reason=element_capacity_exceeded` | 单帧元素数超过 64，剩余元素被**跳过**（可见降级，不损坏画面）（`DX12CommandListExecutor.cpp:839`）。 |
| `event=replay_skip reason=ini_params_upload_failed` | IniParams 上传失败（`DX12CommandListExecutor.cpp:847`）。 |
| `event=replay_skip reason=pipeline_unavailable` | 根签名创建失败、阶段编译失败或 `CreateGraphicsPipelineState` 失败（`DX12CommandListExecutor.cpp:866`）。 |
| `event=replay_skip reason=overlay_channel_unavailable` | 取不到游戏的 direct queue、覆盖层通道或 back buffer 视图（`DX12CommandListExecutor.cpp:951`）。 |
| `event=replay_skip reason=overlay_begin_record_failed` | 通道槽位仍在上一次提交中，等待超时（`kSlotWaitMs = 2000`，`src/DirectX12/ModRuntime/DX12CustomShaderDevice.h:1188`），该帧被丢弃。 |
| `event=element_deferred section=... recorded=0` | 元素规格未找到（注册表与命令列表不一致）（`src/DirectX12/ModRuntime/DX12CommandListExecutor.h:1491`）。 |
| `event=element_registered ...` | 加载期登记的元素摘要（`src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp:1295`），位于 `#if DX12_TIMING_BUILD` 内。 |

**没有编译错误文本**：编译失败时 `errorText` 只写进局部变量，不会输出到日志（`DX12CustomShaderDevice.h:387`）。排查编译问题要单独用 DXC 编译 HLSL。

---

## 9. 时序总表

| 阶段 | 触发 | 发生什么 | 相关缓存 |
| --- | --- | --- | --- |
| 进程启动 | `DX12Runtime::Initialize` | 只**预约**配置路径，不解析 | — |
| `present > 2` 且 ≥ 2 s | `DX12ModMaybeRunDeferredInitialLoad` | 首次完整加载：`++gReloadGeneration` | 全部缓存建立 |
| `CreateGraphicsPipelineState` | 设备包装器 | 保存原始 PSO 与着色器，预编译绘制计划 | `gPsoRecords` |
| `CreateComputePipelineState` | 设备包装器 | 同上（CS） | `gPsoRecords` |
| `SetPipelineState` | 命令列表包装器 | 代入本代际选中的 PSO | 命令列表局部缓存、`gPsoRecords[].replacement` |
| `DrawInstanced` / `DrawIndexedInstanced` | 绘制钩子 | 绘制决策 → 负缓存 → 覆盖解释器 → pre/main → 原绘制 → post；**本帧第一个被拦截的绘制**还会抢占并执行 `[Present]` 命令列表 | `gShaderOverridePsoMatchCache`、负缓存、预编译计划、`gPresentCommandListExecutedPresent` |
| `Dispatch` | 计算钩子 | 计算侧覆盖解释器 | 同上（dispatch 计划） |
| `Present` | `DX12PresentOverlayCompose` | 回放此前记录的自定义元素与调试文字 | 描述符表堆轮转、IniParams 上传环、PSO 缓存 |
| `F10` | UI 动作 | 保存持久化设置 → 重新加载 → `++gReloadGeneration` → 清缓存 | 全部按代际失效 |

---

## 10. 不支持语法速查

下列 DX11 语义在 DX12 当前源码中**没有对应的注册或消费路径**：

| 语法 | 状态 | 说明 |
| --- | --- | --- |
| `[ShaderOverride]` 省略 `hash` | 不支持 | 章节不会被注册。 |
| `[ShaderOverride]` 的模糊匹配 / 绘制参数匹配 | 不支持 | 按游戏着色器的原始字节码哈希匹配。 |
| `[ShaderOverride]` 匹配 GS / HS / DS | 支持 | 这些阶段均按绑定的原始着色器哈希匹配。 |
| `_replace.txt` / HLSL 文本替换 | 支持 | 在配置的着色器目录中加载，使用 F10 重载。 |
| `[ShaderRegex] .Pattern` | 支持 DXBC 与 SM6 DXIL | 图形与计算着色器均支持，按 PCRE2 匹配并触发命令。 |
| `[ShaderRegex] .Pattern.Replace` | 支持 DXBC 与 SM6 DXIL | 支持 PCRE2 首次替换、捕获引用、换行、空替换、DXIL 容器/签名/步长验证与 F10 重载。 |
| `[ShaderRegex] .InsertDeclarations` | 支持 DXBC 与 SM6 DXIL | DXBC 插入 `dcl_*`；SM6 DXIL 支持 `declare`、单行命名类型、只读常量/查找表、模块内全局变量与计算 `groupshared`。 |
| `[ShaderRegex] temps` | 支持 DXBC 与 SM6 DXIL | DXBC 分配 `rN` 并维护 `dcl_temps`；SM6 DXIL 自动分配未占用 SSA 名称。 |
| `[Rendering] cache_directory` | 支持 DXBC 与 DXIL 正则缓存 | `cache_shaders=1` 允许原子写入匹配组及补丁，关闭写入时仍读取有效记录，DXIL 读取时复验签名与步长。 |
| `[ShaderRegex] filter_index` | 支持 | 显式覆盖索引优先；正则索引只在匹配且未采用显式文件的阶段生效。 |
| `[CustomShader]` 单阶段 `ps` / 仅 `vs` | 部分支持 | `scope = caller` 支持单阶段 `ps` 替换游戏绘制；独立图形元素仍要求 `vs` + `ps` 成对提供。 |
| `[CustomShader]` 的 `cs =` | 支持 | 独立计算着色器入口（`DX12CustomCompute.cpp`），支持直接/间接派发、原生资源继承、录制缓冲与持久 `RWTexture2D` UAV。 |
| `[CustomShader]` 深度/模板/光栅化/混合状态 | 大部分支持 | 游戏绘制与 `scope = caller` 支持深度/模板（含 `stencil_ref`）、光栅化、线条模式、深度偏移、`alpha_to_coverage`、`sample_mask`、`blend`/`alpha` 与 `blend_factor[0..3]`；裸 `depth =`/`stencil =`、采样器与 `blend1`… 未消费。 |
| `[CustomShader]` 访问 CBV / UAV / 多 register space | 计算支持，独立 Present 限 SRV | 独立 CS 根签名由反射动态构建并支持 CBV/UAV/采样器；独立 Present 共享图形根签名仍仅提供 `t0`–`t127` 与 `s0`。 |
| `[CustomShader]` 元素内条件与多绘制 | 支持 | 独立 Present、游戏绘制和独立 CS 均解释分支、局部/全局变量与多条绘制/派发；仅混合 Present 需在首个游戏绘制时记录。 |
| `[TextureOverride]` 的 `match_uav_bytes` 精确筛选 | 只记录标记 | 数值被丢弃。 |
| 显式实例绘制 | 支持 | 替换绘制与独立 Present 图形元素均支持 `drawinstanced`、`drawindexed`、`drawindexedinstanced` 和 `auto` 计数。 |
| 间接绘制与间接派发 | 支持 | 支持独立 Present 间接绘制、游戏绘制替换（含同次计算写入的批量 `drawindexedinstancedindirect`）、独立 CS `dispatchindirect` 以及原生 `ExecuteIndirect` 标量回调。 |
| `IniParams` (`xNN`–`wNN`) | 支持自定义 CS、独立 Present 与 CPU VM | 通过 `[Rendering] ini_params` 配置槽位（默认 `t120`）；暂不向游戏自有着色器根签名注入。 |

---

## 11. 诊断入口

**日志可见性前提**：`DX12_LOG` / `DX12_LOG_FLUSH` 只在 **TIMING 构建**下有实现，非 TIMING 构建被编译成空语句（`src/DirectX12/Core/Diag/DX12Diag.h:2197` 与 `:2206`），且日志文件也只在 TIMING 构建里打开（`src/DirectX12/Resources/DX12RuntimeControl.h:112`）。**下表所有通道都只在 TIMING 版存在**；Release 版没有任何这些输出。

| 目的 | 手段 |
| --- | --- |
| 确认配置是否被加载 | 日志通道 `DX12ModRuntime`，含 `shaderOverrides` / `shaderRegexes` / `textureOverrides` / `resources` / `commandLists` 计数，以及 `activeShaderOverrides`、`activeTextureOverrides`、`shaderTriggeredTextureOverrides`、`descriptorTextureOverrideTriggers`、`preSkinCandidates`、`preSkinProbeEnabled`、`presentRuntimeEffect`、`shaderFixes` 与 `generation`（格式串在 `src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp:1572`）。第 12 节第 3、4、6 条要判断的正是 `presentRuntimeEffect` / `activeTextureOverrides` / `preSkinProbeEnabled` 这几个字段。 |
| 确认 INI 解析错误 | 日志通道 `DX12ModRuntimeIni`，逐条列出 `error` 与 `warning`（`DX12ModRuntimeLoad.cpp:1588`）。 |
| 确认实际展开了哪些章节 | 日志通道 `DX12ModRuntimeIni`，`status=loaded` 行带 ini 路径（`DX12ModRuntimeLoad.cpp:1585`）。 |
| 确认扩容参数 | 日志通道 `DX12VertexLimitRaiseConfig`（`DX12ModRuntimeLoad.cpp:1596`）。 |
| 确认自定义元素注册 | TIMING 版日志通道 `DX12CustomShaderDiag`，`event=element_registered`（`DX12ModRuntimeLoad.cpp:1295`，位于 `#if DX12_TIMING_BUILD` 内）。 |
| 确认抓到的哈希 | 抓取界面复制到剪贴板：VS/PS/CS 为 16 位十六进制，IB/VB 为 8 位（`src/DirectX12/ShaderTools/DX12ShaderHunt.cpp:763`）。 |
| 运行时崩溃 | 见 [`DX12-崩溃自诊断.md`](DX12-崩溃自诊断.md)。 |

**通用排查顺序**：先确认哈希位数与来源正确（着色器 16 位 / 资源 8 位）→ 再确认章节被加载（计数不为 0）→ 再确认匹配条件（`match_*` 是 AND 关系、`match_priority` 同级按章节名排序）→ 最后才怀疑拦截路径（PSO 是否经过包装器、替换字节码是否与根签名兼容）。

---

## 12. 待确认事项

以下条目**在当前源码中可以确认解析与注册路径，但没有在目标游戏中实测**，使用前需按第 11 节逐项核对：

1. `ShaderFixes\<hash>-<stage>.bin` 在**真实游戏根签名**下创建替换 PSO 的成功率。可结合 `DX12ShaderFixFallback` 日志和实际画面核对。
2. `[ShaderOverride] handling = skip` 的实际影响范围。源码按字节码哈希判定 PSO 级跳过，但"同一着色器被多少模型共用"取决于游戏。
3. `[CustomShader]` 在真实游戏中的回放效果。回放发生在 Present、走 mod 自有命令列表与独立提交，是否与游戏的 present 模型冲突需要实机确认。
4. PreSkin 相关的 `cs_hash` / `match_cs_tN_hash` / `cs-tN` / `match_uav_bytes` 组合。`match_uav_bytes` 的数值当前被解析器丢弃，其预期语义需要先补实现或改用其他筛选条件。
5. 区域哈希回退（`DX12IaRegion::HashIndexBufferView` / `HashVertexBufferView`）在真实游戏资源上的命中率。
6. `override_byte_stride` / `override_vertex_count` / `uav_byte_stride` 触发的扩容在真实蒙皮流程中的正确性。源码只保证派生量计算与候选筛选，不保证骨骼与输出格式正确。
7. 自定义元素单帧 64 个的上限在实际 UI Mod 中是否够用。

---

## 附录：源码索引

| 主题 | 文件 |
| --- | --- |
| INI 模型、章节前缀、命名空间 | `src/DirectX12/Config/DX12Config.h` |
| INI 加载、include、user_config | `src/DirectX12/Config/DX12ConfigLoader.h` |
| ShaderOverride / TextureOverride / ShaderRegex 解析 | `src/DirectX12/Config/DX12Config.h` |
| 动作语法与命令列表引用 | `src/common/MigotoIniCommandListUtils.hpp` |
| 加载、重载、代际、热路径索引 | `src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp` |
| 着色器覆盖运行时、PSO 匹配与缓存 | `src/DirectX12/ModRuntime/DX12ShaderOverrideRuntime.cpp` |
| TextureOverride 匹配 | `src/DirectX12/ModRuntime/DX12TextureOverrideMatching.cpp` |
| 覆盖执行器（pre/main/post） | `src/DirectX12/ModRuntime/DX12CommandListExecutor.h`、`DX12CommandListExecutor.cpp` |
| 绘制/计算钩子 | `src/DirectX12/Hooks/DX12DrawHookFlow.h`、`DX12DispatchHookFlow.h` |
| 绘制决策 | `src/DirectX12/Core/CommandState/DX12IaDecisionState.h` |
| PSO 拦截与记录 | `src/DirectX12/Presentation/DX12DeviceWrapper.h`、`src/DirectX12/Core/CommandFlow/DX12CommandListStateCapture.cpp` |
| 着色器字节码替换与 PreSkin | `src/DirectX12/ModRuntime/DX12PreSkinRuntime.cpp` |
| 着色器导出与模型解析 | `src/DirectX12/ShaderTools/DX12ShaderDump.cpp`、`DX12ShaderModelParse.h` |
| 抓取（哈希来源） | `src/DirectX12/ShaderTools/DX12ShaderHunt.cpp` |
| CustomShader 元素、编译、管线、设备对象 | `src/DirectX12/ModRuntime/DX12CustomShaderElement.h`、`DX12CustomShaderCompile.h`、`DX12CustomShaderPipeline.h`、`DX12CustomShaderDevice.h`、`DX12CustomShaderRegisters.h` |
| 拦截点清单 | `src/DirectX12/Hooks/DX12HookRegistry.h` |
