# DX12 命令与资源参考

面向 `d3d12.dll` 的使用者与 Mod 作者。本文件按当前源码的**注册 → 解析 → 消费**路径逐条列出 DX12 支持的命令、变量、运行时值与资源语义，并标注每条结论的源码位置，便于逐项复核。

- 使用者侧说明见 [`usage/dx12/`](../usage/dx12/index.md)：[命令列表](../usage/dx12/command-lists.md)、[变量与表达式](../usage/dx12/expressions.md)、[运行时参数](../usage/dx12/runtime-values.md)、[资源与引用](../usage/dx12/resources.md)、[TextureOverride 与模型替换](../usage/dx12/texture-overrides.md)。
- DX11 的同名功能见 [`ini-language-extensions/`](ini-language-extensions/commands/README.md)。DX12 **不是** DX11 命令集的超集，本文逐条标注支持 / 不支持。
- 本文中的示例用于说明语法与调用链，**未在游戏中实测**，不构成"已验证可用"的结论。

---

## 1. 解析与执行总览

### 1.1 节前缀 → 解析器

所有 INI 段先按前缀分派，再由对应解析器生成配置对象。命令列表是其中之一。

| 节前缀 | 解析入口 | 产物 |
| --- | --- | --- |
| `CommandList`、`BuiltInCommandList`、`CustomShader`、`BuiltInCustomShader`；以及精确的 `Present`、`Constants`、`ClearRenderTargetView`、`ClearDepthStencilView`、`ClearUnorderedAccessViewUint`、`ClearUnorderedAccessViewFloat` | `MigotoCommandListParser::ParseSections` / `DX12CompileClearEventPrograms` | `CommandListConfig`（动作流）与 Clear 事件程序 |
| `ShaderOverride` | `MigotoShaderOverrideParser::ParseSections` | `ShaderOverrideConfig` |
| `TextureOverride` | `MigotoTextureOverrideParser::ParseSections` | `TextureOverrideConfig` |
| `Resource`、`Pool` | `MigotoResourceParser::ParseSections` / `DX12TextureFifo.h` / `IniSpatialPool.h` | `ResourceConfig` 与通用资源/变量池（`ring`/`fifo`/`static`/`spatial`、超时淘汰、持久化与整池代理） |
| `Filter` | `MigotoFilterParser::ParseSections` / `DX12DHashGpu.cpp` | `RuntimeResourceFilter`（`match_dhash`/`original_dhash`、`match_format`/`original_format`、`match_confidence` 与代理链）与 64 位 GPU 感知哈希（dHash）引擎 |
| `Preset` | `DX12Presets`（`src/DirectX12/ModRuntime/DX12Presets.cpp`） | 按帧触发/排除的标量与 IniParams 预设 |
| `ShaderRegex` | `MigotoShaderRegexParser::ParseSections` | `ShaderRegexConfig`（DXBC 与 SM6 DXIL） |

源码：`src/DirectX12/Config/DX12Config.h`；节前缀判定：`src/common/MigotoIniCommandListUtils.hpp:46`（`IsExplicitCommandListSection`）。

> **注意**：`CommandList` 族前缀是"命令列表"的判定，`CustomShader` 族前缀的段同时进入命令列表解析；只有当该段确实带阶段着色器文件或渲染状态行时，才被登记为"自定义着色器元素"（`src/DirectX12/ModRuntime/DX12CustomShaderElement.h:160`，`BuildSpec`）。

### 1.2 动作流

解析结果是**动作流**（`std::vector<CommandListAction>`），每个动作有一个 `CommandListActionKind`（`src/DirectX12/Config/DX12Config.h:453`）。执行器按动作流逐条消费（`src/DirectX12/ModRuntime/DX12CommandListExecutor.h:1504`、`:1596`）。

同一段动作流有两个执行路径：

- **编译计划路径**：不含条件分支的命令列表会被预编译为 `DX12CompiledCommandListPlan`，走 `ExecuteCompiledCommandListPlan`（`:928`）。
- **VM 路径**：含 `if/else` 等分支时由 `MigotoCommandVmUtils::State` 逐条求值（`src/common/MigotoCommandVmUtils.hpp:300`）。

两条路径对同一动作的语义一致；VM 路径额外负责条件分支、变量赋值与 `post` 延迟写。

### 1.3 键名匹配顺序（重要）

`MigotoCommandListParser::ParseActionFromEntry`（`src/DirectX12/Config/DX12Config.h:815`）按固定顺序判定键名，**先匹配者胜出**：

```
run / run_draw_batch / run_direct_draw_batch → reset_per_frame_limits → preset / exclude_preset
→ checktextureoverride（含 this） → special（draw_3dmigoto_overlay） → gpu_draw_gate → handling(skip|abort)
→ draw / drawindexed / drawinstanced / drawindexedinstanced / drawinstancedindirect / drawindexedinstancedindirect
→ dispatch / dispatchindirect → dump / analyse_options / store / clear
→ vs/hs/ds/gs/ps/cs → pre/post $x | pre/post xNN → local $x → $x | global $x | persist $x
→ Resource* / Pool*（ref/copy/resolve_msaa/sample/->Region/区间/整池重置）
→ Filter*（FilterA = [ref|reference] FilterB | null 代理链与成环保护）
→ ps-t[Filter*] / ps->MatchTextures(Resource|Pool[i])（感知哈希贴图匹配与最小汉明距离竞争）
→ run = SnapshotInitialTextures | SnapshotOriginalTextures | RestoreInitialTextures | RestoreOriginalTextures（裸 RestoreOriginalTextures 默认 post 阶段）
→ xNN/yNN/zNN/wNN → vbN->elementformat / vbN->elementoffset → this
→ 绑定目标（ib | vbN/vb[$i] | o0..o7/o[$i]/oD | so0..so3/so[$i] | <6阶段>-cb/t/u 静态/动态槽/范围）
→ 渲染状态键（blend/alpha/blend_factor/cull/fill/front/topology/depth_*/stencil_*/sample_mask/alpha_to_coverage）
```

键名统一转小写后比较，因此 `RUN`、`Run`、`run` 等价。值的大小写按各命令单独判定（`skip`、`auto`、`from_caller` 等均小写比较）。

**未被识别的键会被静默丢弃**（`ParseActionFromEntry` 返回 `false` 后该条目不入动作流）。拼写错误没有报错、也没有警告，只能靠逐条核对本文的键名表发现。

DX12 的 `IsRenderStateKey` 在共享状态键之外，还识别 `fill`、`front`、`alpha`、`sample_mask` 等 CustomShader 状态键，并生成 `SetRenderState` 动作（见 §2.10）。

### 1.4 名称解析与命名空间

- `CommandListA = [ref|reference] CommandListB` / `CommandListA = null`（`SetCommandListProxy`，`src/DirectX12/Config/DX12CommandListProxyStore.h`）：运行时回调代理。目标与非空源都必须是已声明的 `[CommandList*]`/`[BuiltInCommandList*]` 节；绑定时展平到源的当前根目标，自动拒绝自环与间接环，禁止跨命名空间覆盖非空命令列表（允许覆盖空列表、跨命名空间置 `null` 恢复原体或覆盖全局节）。未写 `pre`/`post` 前缀时同时进入 `pre` 与 `post` 阶段；支持 `[Constants]`、`[Key*]`、`[Present]`、图形绘制覆盖、计算派发与 `TextureOverride`；重载时原子清空并重新应用 `[Constants]` 中的代理赋值。

- `run = X`：`X` 以 `CommandList` / `BuiltInCommandList` / `CustomShader` / `BuiltInCustomShader` 开头，或精确等于 `Present` / `Constants` 时，按显式节名解析；否则按 `CommandList` + 名称在当前命名空间内解析（`src/DirectX12/Config/DX12Config.h:705`，`ResolveCommandListReference`）。
- 资源引用：`ref ` 前缀会被剥掉后按 `Resource` 命名空间解析（`:717`，`ResolveResourceReference`）。绑定值上也可直接写 `ref `：`ps-tN = ref ResourceX` 与 `ps-tN = ResourceX` 等价（`src/DirectX12/ModRuntime/DX12ResourceAliasStore.h:109`）。
- `$foo` 先查当前命名空间内的局部变量和全局声明，再查根全局变量。`$\Example\foo` 直接访问该命名空间的全局变量。

---

## 2. 命令一览

### 2.1 调用与阶段链接

| 语法 | 解析 | 说明 |
| --- | --- | --- |
| `run = CommandList名称` | `Run`（`DX12Config.h:824`） | 调用另一个命令列表。目标缺失时写日志 `run_target_missing`（`DX12CommandListExecutor.h:1517`）后跳过。 |
| `pre = 名称` / `pre run = 名称` / `prerun = 名称` | `links.pre`（`DX12Config.h:955`） | 前置列表，在主列表之前执行。 |
| `post = 名称` / `post run = 名称` / `postrun = 名称` | `links.post`（`DX12Config.h:959`） | 后置列表，在主列表之后、且只在 post 阶段执行。 |

`pre` / `post` / `run` 三个链接键可同时出现在同一段中，各自可重复（`AppendRunList` 按出现顺序追加，`DX12Config.h:696`）。

链接目标为 `CustomShader*` 时，按调用上下文执行对应入口：独立 `[Present]` 与游戏绘制图形元素由分阶段执行器解释分支、多条绘制与局部/全局变量（混合 `[Present]` 仍在首个游戏绘制时记录并在 Present 回放），独立 `cs` 由 `DX12CustomCompute.cpp` 执行计算派发。

### 2.2 控制流

原始行（无 `=`）被识别为控制流（`src/common/MigotoIniCommandListUtils.hpp:107`，`IsControlFlowRawLine`）：

| 语法 | 说明 |
| --- | --- |
| `if <表达式>` | 进入分支。父分支不激活时，条件不再求值。 |
| `else if <表达式>` / `elif <表达式>` | 两种拼写等价；仅在父分支激活且尚无分支命中时求值。 |
| `else` | 父分支激活且无分支命中时激活。 |
| `endif` | 关闭当前分支。 |

分支栈由 VM 维护（`MigotoCommandVmUtils.hpp:420`，`ApplyControlFlow`）。`if` / `elif` / `else` 在没有对应 `if` 时被忽略；`endif` 在没有分支时是空操作。**没有循环语法**，也不需要闭合检查——未闭合的 `if` 会一直保持到段末。

### 2.3 变量与延迟写

| 语法 | 动作 | 作用域 |
| --- | --- | --- |
| `$名 = 表达式` | `VariableAssignment` | 先在 local 作用域由内向外查找命中；未命中则写全局表。 |
| `global $名 = 表达式` | `VariableAssignment` | 在 `[Constants]` 声明所属命名空间的标量。缺省初值为 0。 |
| `global locked $名 = 表达式` | `VariableAssignment` | 只读，后续赋值及热键跳过此目标。 |
| `global persist $名 = 表达式` | `VariableAssignment` | 同上，并登记为持久变量。 |
| `persist $名 = 表达式` | `VariableAssignment` | 同上，并登记为持久变量。 |
| `local $名 = 表达式` | `LocalVariableAssignment` | 写入**当前最内层** local 作用域。 |
| `post $名 = 表达式` | `PostVariableAssignment` | 延后到 post 阶段写。 |
| `post x87 = 表达式` | `PostVariableAssignment` | 延后到 post 阶段写着色器常量。 |

判定规则见 `src/common/MigotoIniCommandListUtils.hpp:116`（`IsVariableAssignmentKey` / `IsVariableDeclarationKey` / `IsLocalVariableAssignmentKey` / `IsPostVariableAssignmentKey`）。

加载 `[Constants]` 时先登记有效全局声明，再执行局部变量、条件、赋值，最后执行排队的 `post` 赋值。全局初值可以引用前面已经声明的变量。同一完整名称以第一次有效声明为准。声明标志的解析复用 DX11 实现。

**作用域规则**：每次进入一个命令列表或动作列表，执行器压入一个 local 作用域，退出时弹出（`DX12CommandListExecutor.h:74`，`CommandVmRunScope`）。因此：

- `local $x` 只在**声明它的那个列表**内可见；被调用列表返回后即失效。
- 读取同样由内向外查找 local，找不到才落到全局表（`MigotoCommandVmUtils.hpp:528`，`LookupVariable`）。

**`global` 不强制写全局**：`global $x = 1` 与 `$x = 1` 走同一条写入路径（`Assign` → `AssignResolvedName`），若当前作用域链上存在同名 local，写入的是那个 local。DX12 的 VM 没有"跳过 local 直写全局"的分支，需要全局语义时请确保作用域链上没有同名 local。

### 2.4 着色器常量（IniParams）

`x0` / `y0` / `z0` / `w0` 形式（首字母 `x|y|z|w`，其后全为数字）被识别为着色器常量（`src/common/MigotoIniCommandListUtils.hpp:156`，`IsShaderConstantKey`），赋值走 `AssignSymbol`，写入与变量同一张全局表。

打包规则（`src/DirectX12/ModRuntime/DX12CustomShaderRegisters.h`）：

- 常量 `xNN` 对应 IniParams 的第 `NN` 个 float4 的 `.x`；`x87/y87/z87/w87` 即 `IniParams[87].xyzw`。
- IniParams 是 1D float4 纹理，共 **512** 个槽位（`kIniParamsFloat4Count = 512`），在独立计算和 Present 图形 CustomShader 中默认占用 `t120`。`[Rendering] ini_params` 可选择 0–127，设置负数可关闭自动绑定。
- 打包在**元素登记时**对全局表做一次快照（`DX12CommandListExecutor.h:1480`），所以同一个元素里先写常量再 `run` 才看得到新值。

只有配套的自定义着色器实际读取该寄存器时，设值才影响画面。

### 2.5 绘制与调度

| 语法 | 参数 | 说明 |
| --- | --- | --- |
| `draw = 顶点数, 起始顶点` | 2 个无符号整数 | 非索引绘制。 |
| `drawindexed = 索引数, 起始索引, 基顶点` | 3 个无符号整数 | 索引绘制。基顶点在 DX12 中按有符号使用。 |
| `drawinstanced = 顶点数, 实例数, 首顶点, 首实例` | 4 个数值 | 每实例顶点数和实例范围均由该命令指定。 |
| `drawindexedinstanced = 索引数, 实例数, 首索引, 基顶点, 首实例` | 5 个数值 | 基顶点接受有符号 32 位整数，其余参数取无符号 32 位整数。 |
| `draw = auto` | — | 顶点数取当前 VB0 视图字节数除以步长，绘制一个实例。 |
| `drawindexed = auto` | — | 索引数按当前索引视图的格式和字节数计算，绘制一个实例。 |
| `drawindexedinstanced = auto` | — | 同上，实例数及首实例取自被拦截的绘制。缺少原调用时跳过。 |
| `draw = from_caller` | — | 顶点数与起始顶点取自被拦截的原始绘制。 |
| `drawindexed = from_caller` | — | 索引数、起始索引、基顶点取自被拦截的原始绘制。 |
| `dispatch = X组, Y组, Z组` | 3 个表达式/整数 | 计算派发（每维 0–65535）。 |
| `dispatchindirect = ResourceArgs, 字节偏移` | 缓冲 + 偏移表达式 | 独立计算 `CustomShader` 间接派发（4 字节对齐、至少 12 字节）。 |
| `drawinstancedindirect = ResourceArgs, 字节偏移` | 缓冲 + 偏移表达式 | 独立 Present 只读参数或游戏绘制替换（同次独立 CS 写入 16 字节）。 |
| `drawindexedinstancedindirect = ResourceArgs, 字节偏移 [, 最大绘制数]` | 缓冲 + 偏移 [+ 上限] | 独立 Present 仅接受单参数形式；游戏绘制替换支持单次与批量 `maxDraws`（20 字节/条 + 尾部 `uint` 计数字，总计 ≤ 64 KiB）。 |

参数以逗号分隔，个数必须精确匹配。`ParseDrawArgs`（`DX12Config.h`）对 `draw`、`drawindexed`、`drawinstanced`、`drawindexedinstanced`、`dispatch` 以及间接绘制/派发的偏移参数均支持运行时数值表达式（向零截断，非法表达式、非有限值或整数越界跳过本条指令）。

执行语义（`src/DirectX12/Hooks/DX12IaReplacement.h:118`，`ExecuteReplacementDraws`）：

- 整数参数形式的 `draw` 与 `drawindexed` 继承原调用的实例数与首实例。显式实例绘制将配置的值传给 DX12，包括零计数。
- `from_caller`：沿用原始绘制的顶点/索引数与起点；得到的计数为 0 时该次绘制被跳过。
- 自动数量使用绘制回放时实际绑定的视图。索引视图只接受 R16_UINT 和 R32_UINT。DX12 视图字节数已计入绑定偏移，除法只保留完整元素。零步长、空视图和零元素均跳过。自动绘制从顶点或索引 0 开始，基顶点为 0。
- 普通绘制：顶点数为 0 时跳过。
- `dispatch`：`X/Y/Z` 任一为 0 时该次派发被跳过（`DX12IaReplacement.h:131`）。

底层调用分别是 `DrawInstanced` / `DrawIndexedInstanced` / `Dispatch`。

### 2.6 绑定目标

`MigotoCommandListParser::ParseTarget`（`src/DirectX12/Config/DX12Config.h:647`）支持的键：

| 键 | 含义 | 约束 |
| --- | --- | --- |
| `ib` | 索引缓冲 | — |
| `vbN` / `vb[<expr>]` | 顶点缓冲 | `0–31`；动态表达式越界或非有限值时跳过 |
| `o0`–`o7` / `o[<expr>]` / `oD` | 渲染目标（RTV）与深度模板目标（DSV） | `o0`–`o7`、`oD` 支持重绑自定义渲染目标/深度纹理或置 `null`，绘制后自动恢复调用者原 RTV/DSV；也支持作为 `copy` 源与 `CheckTextureOverride` 目标 |
| `so0`–`so3` / `so[<expr>]` | 流输出目标（Stream Output） | 支持 `so0`–`so3` 重绑命名流输出缓冲或置 `null`、`post soN` 无 post 绘制持久化以及 `Resource = copy soN` |
| `<stage>-cbN` / `<stage>-cb[<expr>]` / `<stage>-cb[<start>:<end>]` | 常量缓冲 | 全部 6 个着色阶段（`vs`、`hs`、`ds`、`gs`、`ps`、`cs`）；槽位 `0–13` |
| `<stage>-tN` / `<stage>-t[<expr>]` / `<stage>-t[<start>:<end>]` | 着色器资源视图（SRV） | 全部 6 个着色阶段（`vs`、`hs`、`ds`、`gs`、`ps`、`cs`）；槽位 `0–127` |
| `ps-uN` / `cs-uN`（及动态槽/范围） | 无序访问视图（UAV） | **仅 `ps` 与 `cs`**；槽位 `0–7`（`ps`）或 `0–63`（`cs`） |
| `bb` / `r_bb` / `f_bb`、`iniparams`、`cursor_mask`、`cursor_color` | 只读特殊源（仅右侧） | 可用于 `Resource = copy <src>` 或绑定右侧源（捕获主交换链当前后缓冲、CPU `IniParams` 1D 纹理或当前 Win32 系统光标掩码/彩色位图） |

槽范围 `[start:end]` 为闭区间（含两端），按 DX11 规则求值并截断到零，负界、反向或超出槽位上限时跳过本条命令：

- **单源广播**：`<stage>-t[a:b] = ResourceX` / `null` / 单个槽源，将单源依次写入区间内每个槽位。
- **Pool ↔ 槽区间**：`<stage>-t[a:b] = [ref|copy] PoolX[c:d]` 与 `PoolX[c:d] = [ref|copy] <stage>-t[a:b]`，两端长度必须相等，否则忽略。
- **槽到槽区间**：`<stage>-t[a:b] = [ref|copy] <stage2>-t[c:d]`，两端长度相等且**先整体快照源区间再写入**，重叠区间（如 `ps-t[1:2] = ref ps-t[0:1]`）不发生覆盖串扰。
- **`CheckTextureOverride` 区间**：`CheckTextureOverride = <stage>-t[a:b]` 或 `PoolX[a:b]` 依次匹配并执行每个槽的覆盖段，命中 `handling = abort` 时立即中止后续槽与当前阶段。
- **复制与绑定选项**：所有资源赋值与管线槽绑定均支持顺序无关的 `copy`、`ref`/`reference`、`copy_desc`/`copy_description`、`unless_null`、`raw`、`set_viewport`、`no_view_cache`、`reuse_unchanged`、`resolve_msaa` 与 `mono`：
  - `copy_desc` / `copy_description`：仅按源资源描述符分配全零存储（不复制像素/字节），并应用目标 `[Resource*]` 的 `width`/`height`/`depth`/`width_multiply`/`height_multiply`/`mips`/`array`/`format`/`msaa`/`msaa_quality`/`bind_flags`/`misc_flags` 覆写。
  - `raw`：按 `R32_TYPELESS` + 4 字节步长 + `RAW` 标志建立 `ByteAddressBuffer`/`RWByteAddressBuffer` 原始视图（亦可通过 `misc_flags = buffer_allow_raw_views` 或 `type = [RW]ByteAddressBuffer` 启用）。
  - `set_viewport`：将活动视口设为所绑定纹理的 `(0, 0, width, height, 0, 1)`，并在本次绘制完成后自动恢复调用方原有视口数组。
  - `no_view_cache`：在本次赋值/绑定前清除目标命名资源的已缓存 SRV/UAV/RTV/DSV 视图。
  - `reuse_unchanged`：按 DX11 规则仅允许用于完整 `oD` 向命名 `Resource*` 的 `copy`（可搭配 `unless_null`）；当深度目标未被新绘制或未跳过的 `ClearDepthStencilView` 写入且目标仍驻留同一视图时直接复用上次快照，非法位置（如 `o0`、`ps-t0`、`ref`、`copy_desc`、`->Region`）解析期即拒绝。
  - `mono`：DX12 单眼渲染接受并在解析期归一化（单眼空操作）。
  - `ref <src>->Region(offset, length)`：零拷贝引用命名资源或当前 `ib`/`vbN`/`soN`/`*-cbN`/`*-tN`/`*-uN` 的字节窗口，可直接赋给 `Resource*`、`vbN`、`ib`、`*-cbN`（要求 `offset % 256 == 0 && length % 256 == 0`，支持图形描述符表 CBV、图形根 CBV 与计算 CBV）、`*-tN` 与可写 `cs-uN`（对声明为 RW 的缓冲自动确保默认堆 UAV 并在原缓冲偏移处就地写入）。

绑定值必须非空，否则该条命令被丢弃（`DX12Config.h:939`）。

绑定语义：绑定不是"写入某个固定寄存器"，而是解析**当前根签名与描述符**中该槽位的现有绑定，再把资源替换进去（`ApplySetDescriptorResourceAction`，`DX12CommandListExecutor.h:446`）。因此：

- 目标槽位必须在游戏当前的根签名里存在对应类型的描述符范围，否则无法解析出可替换的绑定。
- 计算阶段（`cs`）的绑定从计算根签名解析，与图形根签名分开。
- `ps-tN` 赋值会被额外记入"当前像素 SRV 绑定"，供后续自定义元素回放复现（`DX12CommandListExecutor.h:481`）。

`ib = null` / `vbN = null` 表示显式解绑：解析器记录 `explicitNullBindings` 标记，但**不**产生运行时动作（`DX12Config.h:1579`），实际语义仍由 `handling = skip` 承担。

### 2.7 `this` 与 `handling`

| 语法 | 位置 | 说明 |
| --- | --- | --- |
| `this = 资源名` | TextureOverride 段**顶层** | 静态快路径：替换本次命中贴图的内容（`drawReplaceThisResource`，`DX12Config.h:1725`）。 |
| `this = 资源名` | TextureOverride 段的 `if/else` 内 | 运行时分支：动作流中的 `SetThisResource`，由 VM 决定用哪个资源（`DX12Config.h:1730`）。 |
| `handling = skip` | 任意段 | 设置替换对象的 skip 标志，拦截到的原始绘制不再执行。 |

`SetThisResource` 需要一个**已按描述符命中**的目标；没有命中目标时是空操作，并写诊断日志 `DX12SetThisResourceDiag` / `skipped_no_target`（`DX12CommandListExecutor.h:507`）。因此按 IA 绑定命中的覆盖段里，`this` 没有可替换对象。

`handling` 识别 `skip`（跳过原始直接绘制/派发/Clear）与 `abort`（含 `pre handling = abort`、`post handling = abort` 与同时作用于两阶段的裸 `handling = abort`），在按键回调、`[Constants]`、独立与游戏绑定 `[Present]`、Clear 事件、`TextureOverride`（含 `CheckTextureOverride`）、普通计算覆盖、图形覆盖/正则链及自定义着色器子调用中逐层传播；其它取值（如 `handling = force`）不被识别。

### 2.8 `CheckTextureOverride`

`CheckTextureOverride = <绑定目标>`（`DX12Config.h:830`）：在当前上下文查找该目标上是否存在可命中的 TextureOverride，若命中则执行该覆盖段的命令列表与动作（`DX12CommandListExecutor.h:894`，`RunCheckTextureOverrideTarget`）。

- 目标按 §2.6 的目标语法解析；常量缓冲 / SRV / UAV 三类目标会预热描述符覆盖缓存。
- 在四个 Clear 事件段（`[ClearRenderTargetView]`、`[ClearDepthStencilView]`、`[ClearUnorderedAccessViewUint]`、`[ClearUnorderedAccessViewFloat]`）中，还支持 `CheckTextureOverride = this`，按当前被清除视图的描述哈希及模糊尺寸规则匹配 `[TextureOverride*]`，并在 `pre` 阶段尊重 `handling = skip`（跳过原生 Clear）与 `pre`/`post handling = abort`。
- 未命中时不做任何事，不报错。
- 命中时执行的是该覆盖段自己的 `pre` / `run` / `post` 链接与动作，递归深度同样受限。

### 2.8.1 内置命令列表与 `special = draw_3dmigoto_overlay`

配置加载时自动向全局命名空间注入三个与 DX11 一致的内置段（用户配置已定义同名段时以用户配置为准）：

- `[BuiltInCustomShaderDisableScissorClipping]`：`scissor_enable = false` + `rasterizer_state_merge = true` + `draw = from_caller` + `handling = skip`，绘制期间将裁剪矩形临时放宽为全视口范围并在绘制后恢复调用者原裁剪矩形。
- `[BuiltInCustomShaderEnableScissorClipping]`：`scissor_enable = true` + `rasterizer_state_merge = true` + `draw = from_caller` + `handling = skip`。
- `[BuiltInCommandListUnbindAllRenderTargets]`：`o0`–`o7` 与 `oD` 置 `null`，绘制期间临时解绑当前 RTV/DSV 并在绘制后恢复调用者的原始输出目标。

`special = draw_3dmigoto_overlay`（`DrawOverlay`）可在 `[Present]`、命令列表或 Clear 事件中手动指定 3DMigoto 叠字/HUD 的绘制顺序；执行后抑制本次 Present 尾部的重复自动 HUD 渲染，避免叠字绘制两次。

### 2.9 资源赋值、复制、区域、采样与资源池

`Resource名 = ...` 与 `Pool名[...] = ...` 支持以下操作：

| 语法 | 行为 |
| --- | --- |
| `ResourceA = ref ResourceB [unless_null]` | 注册资源别名（缓冲为名称别名；纹理固定赋值时的视图）。 |
| `ResourceA = null` | 清空名称引用（即使写成 `null unless_null` 仍清空）。 |
| `ResourceA = ref ps-tN` / `ref vs-tN` | 捕获当前图形 SRV 槽的活动纹理视图引用。 |
| `ResourceA = copy ps-tN` / `vs-tN` / `hs-tN` / `ds-tN` / `gs-tN` / `o0..o7` / `oD` / `so0..so3` / `bb` / `iniparams` / `cursor_mask` / `cursor_color` / `ResourceB`（可省略 `copy`） | 在直接命令列表中由 GPU 复制整张纹理、输出目标、流输出或缓冲区快照（支持 `unless_null`）；`copy recording ...` 在同条命令列表内共享只读缓冲快照；`copy [recording] [previous\|peer] palette vbN` 捕获原生蒙皮骨骼调色板。 |
| `ResourceA = resolve_msaa ps-tN` / `vs-tN` / `ResourceB` | 将多重采样颜色纹理（全部数组切片）解析到单采样命名纹理快照。 |
| `ResourceA = sample vbN [行数] [reuse]` / `sample ib [typed] [reuse]` | 在绘制命令中对当前 VB/IB 采样供同次自定义计算读取。 |
| `ResourceA = copy <Resource\|ib\|vb0..vb31>->Region(offset, length)` | 按底层物理字节偏移和长度复制缓冲区片段。 |
| `PoolX[i] = ref\|copy\|copy_desc\|null ...` / `PoolX[*] = null\|ref ...` / `PoolA[a:b] = ref\|copy PoolB[c:d]` / `PoolA = ref\|copy_desc\|null PoolB` | 通用资源与变量池（支持所有缓冲区/RW 缓冲/RT/DSV/纹理模板、`ring`/`fifo`/`static`/`spatial` 4096×256×4096 空间网格索引、超时淘汰与 `->LastFrame`、`pool_lazy_initialization`、`pool_element_type_switch_reset`、按槽 `max_copies_per_frame` 与 `reset_per_frame_limits = PoolX`、整池代理/复制元数据/重置、`$PoolX[idx]` / `pre` / `post` 池变量赋值与 Ring 池 `pool_persist_variables = 1` 持久化）。 |
| `clear = <目标> [int\|depth\|stencil] [v0..v3]` | 通用清除命令：支持命名 RTV/DSV/UAV 纹理（1D/2D/2DArray/3D）、RW 缓冲/`RWByteAddressBuffer`/可写 `->Region` 引用，以及 `o0`–`o7`/`o[$i]`、`oD`（`depth`/`stencil`，无模板格式自动屏蔽模板位并递增 `depthWriteVersion`）、`bb`/`r_bb`/`f_bb` 与 `ps-u0..63`/`cs-u0..63`/`*-u[$i]` 管线槽。 |
| `store = $变量\|$Pool[idx], <源>, 下标` | 从命名上传缓冲、已提交默认堆 UAV/SO 缓冲，或绑定的 `*-cbN`/`*-tN`/`*-uN`/`vbN`/`ib`/`soN`（含动态槽与 GPU 同步默认堆读回）读取 float32 写入标量或池变量（未提交当前录制副本/写入与未初始化默认堆安全跳过）。 |

别名链最多跟随 **16** 跳，随 F10 配置重载清空；文件纹理资源赋值还受 `[Resource*] max_copies_per_frame` 与 `reset_per_frame_limits` 控制。

### 2.10 自定义着色器元素专用键

以下键在 `CustomShader*` 段内生效（普通命令列表中忽略）：

| 键 | 取值 | 说明 |
| --- | --- | --- |
| `vs` / `hs` / `ds` / `gs` / `ps` / `cs` | 着色器文件路径（`.hlsl`/`.cso`/`.dxil`/`.bin`）或 `null` | 每个阶段一个文件；图形支持独立 Present 与游戏绘制的 5 阶段任意组合（`vs`/`hs`/`ds`/`gs`/`ps`）、单阶段覆写（继承其余调用者阶段）、`ps = null`（仅深度/流输出）与 `scope = caller`；计算支持 `cs`。 |
| `scope` | `caller` | 在游戏绘制中沿用调用者未覆写阶段、输入布局与根签名，并叠加显式着色器与渲染状态。 |
| `blend` / `blend[0..7]` / `alpha` / `alpha[0..7]` / `mask` / `mask[0..7]` | `disable`、3 项或 6 项 `blend`；`alpha = op src dst`；`mask = r\|g\|b\|a\|all\|none\|0x0..0xF` | 全局或逐渲染目标混合与颜色写掩码（设置任一 `blend[N]`/`alpha[N]`/`mask[N]` 自动开启 `IndependentBlendEnable`）。 |
| `blend_state_merge` / `depth_stencil_state_merge` | 布尔表达式 | 开启时仅覆写显式声明的混合/深度模板字段，未指定字段继承调用者管线；关闭时未指定字段重置为 D3D12 默认值。 |
| `depth` / `stencil` | 预设速记（如 `depth = off\|on\|read\|write`、`stencil = off\|on`） | 深度/模板状态快捷预设，可与细粒度 `depth_*`/`stencil_*` 组合。 |
| `sampler` | 采样器描述（过滤/寻址/比较模式） | 为独立图形元素定制动态采样器（替代默认线性 clamp）。 |
| `so_decl` / `stream_output` / `so_stride` / `so_rasterized_stream` | 流输出语义声明（如 `0:TEXCOORD0.xyzw; 0:POSITION.xyz`）、步长与光栅化流号 | 配置图形管线 Stream Output 声明，配合 `so0`–`so3` 将顶点/几何阶段输出直接写入命名缓冲（必要时自动增强 `ALLOW_STREAM_OUTPUT` 根签名）。 |
| `blend_factor[0]`–`blend_factor[3]` | 有限浮点数 | 游戏绘制与 `scope = caller` 中调用 `OMSetBlendFactor` 并恢复原值；独立 Present 不应用。 |
| `alpha_to_coverage` / `sample_mask` | 布尔表达式 / 十六进制掩码 | 覆盖采样掩码与 Alpha-to-Coverage。 |
| `fill` / `cull` / `front` | 枚举（支持 `D3D11_*` 前缀） | 光栅化填充、剔除与正面绕序。 |
| `depth_clip_enable`、`multisample_enable`、`antialiased_line_enable`、`scissor_enable`、`rasterizer_state_merge`、`depth_bias`、`slope_scaled_depth_bias`、`depth_bias_clamp` | 加载期表达式 | 深度裁剪、线条光栅化模式、动态裁剪矩形放宽/恢复与静态深度偏移（动态深度偏移管线会跳过冲突覆盖）。 |
| `depth_enable`、`depth_write_mask`、`depth_func`、`stencil_enable`、`stencil_read_mask`、`stencil_write_mask`、`stencil_front`、`stencil_back`、`stencil_ref` | 枚举 / 掩码 / 加载期表达式 | 游戏绘制与 `scope = caller` 的深度模板覆盖。 |
| `topology` | 图元拓扑枚举 | 独立 Present 默认 `TriangleList`；游戏绘制省略时沿用游戏拓扑（支持 `1..32_control_point_patch_list` 等曲面细分拓扑）。 |
| `o0` – `o7` / `oD` / `so0` – `so3` | `bb` / `set_viewport bb` / 命名 RTV/DSV/SO 资源 / `null` | 多渲染目标、深度模板与流输出绑定及自动恢复。 |
| `max_executions_per_frame` | 非负整数 | 单帧跨入口共享的最大调用次数（`0` 不限），可用 `reset_per_frame_limits` 重置。 |
| `compute_native_inputs`、`compute_recording_context`、`compute_shared_uavs`、`compute_ini_params` | 计算专用配置 | 独立 CS 原生只读槽直读、录制帧/渲染序号上下文、跨列表共享 UAV 与局部 `IniParams`。 |

此外，在游戏自有图形/计算 PSO 经 `ShaderFixes` 替换且声明了 `IniParams`（默认 `t120` 或 `[Rendering] ini_params` 配置槽位的 `Texture1D<float4>`/`Buffer<float4>`），但游戏原始根签名未覆盖该槽位时，运行时自动派生并缓存增强根签名（镜像游戏描述符表并在绘制/派发结束后恢复原始根签名与参数）。游戏 `ExecuteIndirect`（Draw/DrawIndexed/Dispatch）除标量快路径外，完整支持 SRV/CBV/UAV/IA 资源覆写与自动恢复、`handling = skip`/`abort`、`CheckTextureOverride`、跨命令列表 GPU 间接参数与增强根签名 `IniParams` 注入；游戏 CS 改绑支持无界描述符表整体镜像、短尾根 CBV 的未知默认堆位块传输复制（精确字节零填充）、向量分量级内联根常量掩码、非整元素根 SRV/UAV 位块传输，以及 SM 6.6 `SamplerDescriptorHeap[]` 动态无界采样器继承。

独立 Present、游戏绘制和独立 CS 均完整解释元素内的条件分支、多条绘制/派发与局部/全局变量；Present 覆盖层单帧最多回放 64 个元素。

### 2.11 TextureOverride / ShaderOverride 匹配键

`TextureOverride` 段除 `hash`、6 项绘制参数匹配（`match_vertex_count` / `index_count` / `instance_count` / `first_vertex` / `first_index` / `first_instance`）、`match_priority`（支持加载期静态整数表达式）、`cs_hash`、`match_cs_tN_hash`/`match_srvN_hash` 与扩容键外，还支持：

- **资源描述与格式匹配**（无 `hash` 规则，支持 SRV/UAV/CBV/RTV/DSV/IB/VB 全槽位及创建期）：`match_width`、`match_height`、`match_depth`、`match_array`、`match_mips`、`match_type`、`match_usage`（`default`/`immutable`/`dynamic`/`staging`，其中 `immutable` 匹配 DEFAULT 堆只读无 RT/DS/UAV 标志资源，`staging` 匹配 READBACK 堆）、`match_cpu_access_flags`（`dynamic`=`write`、`staging`=`read`、`default`/`immutable`=`0`）、全 8 位 `match_bind_flags`、`match_misc_flags`（`texturecube`/`buffer_allow_raw_views`/`buffer_structured`/`shared`/`tiled` 等）、`match_byte_width`、`match_stride`、`match_uav_bytes`（支持 `=`/`!`/`<`/`<=`/`>`/`>=` 真实数值匹配，同时作用于普通 UAV 槽与 PreSkin 计算 UAV 匹配）、`match_msaa`、`match_msaa_quality`、`match_format`；
- **创建期资源覆写与行为标志**：`Format`（支持 DXGI 格式名或十进制枚举，修改格式时自动同步匹配的 `pOptimizedClearValue->Format`）、`Width`、`Height`、`width_multiply`、`height_multiply`（按 `match_priority` 由低到高依次叠加，溢出时安全回退原始描述）、`Iteration`（1-based 逗号分隔创建序号，与 `GetResourceAllocationInfo*` + `CreatePlacedResource*` 配对预览而不提前消耗计数）、`override_byte_width` / `override_byte_stride` + `override_vertex_count`（受 `[Rendering] allow_buffer_resize` 默认 `1` 门控，覆盖全部 `Create*Resource*` 与 `GetResourceAllocationInfo*` 变体）、`deny_cpu_read = 1`（对含 CPU 读意图的 `Map` 及 `ReadFromSubresource` 返回 `E_ACCESSDENIED`，保留只写 `Map({0,0})`）、`expand_region_copy = 1`（对匹配目标的二维 `CopyTextureRegion` 将 `DstX`/`srcBox.left` 扩展为 `0`、`srcBox.right` 扩展为 `min(dstMipWidth, srcMipWidth)`）；
- **查询与直达绘制**：`filter_index`（加载期静态浮点表达式）、`match_indexed_draw = 1`（支持纯贴图 SRV 替换，无需 `handling = skip`）；
- **蒙皮与骨骼调色板**：`original_vertex_count_offset`、`cs_palette_capture_draw`、`cs_palette_gpu_history`、`cs_palette_gpu_peer`、`cs_palette_recording`、`cs_palette_previous_recording`、`cs_palette_srv_slot`、`cs_palette_srv_space`、`cs_preskin_command_list`、`cs_preskin_palette_resource`、`cs_preskin_output_resource`。

`ShaderOverride` 支持 `hash`（最多 16 位十六进制，超长告警并忽略）、`handling`（`skip`/`abort`）、`filter_index`、`model` 及全部通用命令列表动作。

- **`ShaderFixes` 与 `[Rendering]` 着色器工具链**：
  - `ShaderFixes/<hash>-<stage>.txt` 同时支持 DXBC SM4/SM5 汇编与 SM6 DXIL LLVM IR 汇编（自动剥离 UTF-8 BOM、保留根签名与私有数据、零售 `dxil.dll` 签名校验、资源绑定与结构化步长核对、`cache_shaders = 1` 缓存 `.bin` 并校验防篡改、F10 热重载与失败回退）。
  - `[Rendering]` 完整支持 `export_hlsl`（`0` 关闭、`1` 反编译 HLSL、`2` 附带 `Original ASM`、`3` 另用 FXC 重编译并附带 `Recompiled ASM` / `HLSL errors`；用于 DXBC SM4/SM5 自动缓存与 F9 导出）、`export_shaders`（自动导出 `.txt` 反汇编）、`export_binary`（自动导出 `.bin`）、`export_fixed`（导出 `ShaderRegex` `_regex.txt` 与 `ShaderFixes` `_fixed.bin`）、`dump_usage`（按 DX11 XML 格式导出含 `<PeerShaders>` 与静态反射寄存器的 `ShaderUsage.txt`）、`shader_hash`（`3dmigoto` 默认 FNV-1a / `embedded` 容器内置哈希 / `bytecode` 白名单区块 CRC32C）、`texture_hash`（默认 `1` 完整行精确哈希，`0` 兼容 DX11 v1.2 `width*height*array` 字节预算）。
  - SM6 `ShaderRegex` `.InsertDeclarations` 支持模块级 `declare` 原型、单行/多行/压缩 `<{...}>`/不透明命名类型定义、模块内只读常量与 `unnamed_addr` 查找表、默认地址空间可写全局变量（`internal`/`addrspace(0)`/默认链接）与全局别名（`alias`）、`external` 与隐式 `addrspace(3) global ... undef` 线程组共享内存、`define internal ... { ... }` 内部辅助函数、`attributes #N = { ... }` 属性组与非 `!dx.*` 元数据节点（`!N = !{...}`）。

---

## 3. pre / post 阶段模型

### 3.1 分阶段命令列表执行

DX12 的分阶段执行器（`src/DirectX12/Config/DX12CpuCommandLists.h`）在动态图形覆盖、普通计算覆盖、独立 `[Present]`、按键回调与 `[Constants]` 中均支持统一的 `pre` / `post` 阶段模型：

- 无前缀命令与 `pre ...` 在前置阶段执行；`post ...` 在后置阶段执行（例如绘制/派发/原生 Present 返回后，或 `hold`/`toggle` 释放时）。
- `pre` 与 `post` 分别求值分支条件，同一分支块内声明的 `local` 变量会在本次调用的 `pre` 与 `post` 之间传递并隔离于外层同名全局变量。
- `post` 表达式在真正进入 post 阶段执行时求值（因此需要恢复旧值时应先在 pre 保存到临时变量）。
- 除 `post $var =` / `post xNN =` 外，全部通用命令均支持单层 `pre ` / `post ` 前缀（重复前缀如 `pre pre`/`pre post` 会被拒绝）：包括资源绑定（`ps-tN`/`vs-tN`/`cs-tN`/`cs-uN`/`*-cbN`/`ib`/`vbN`）、资源赋值/复制/别名/采样/池操作、`run =`、`CheckTextureOverride =`、`CommandListA = ...`、`draw`/`dispatch`、`clear`/`store`/`dump`/`preset`/`analyse_options`/`reset_per_frame_limits`/`special = draw_3dmigoto_overlay` 与 `handling = abort`。
- 在图形与计算覆盖中，原始绘制/派发返回后会先恢复游戏原始 SRV/IA/计算描述符绑定，再执行 `post` 阶段的复制、赋值、绘制或派发，并在 `post draw` / `post dispatch` 结束后再次恢复调用者绑定；若 `post` 阶段仅显式改绑 `post vbN` / `post ib` 而未发起 `post draw`，该 IA 改绑会按 DX11 语义持续生效到后续游戏绘制。
- 裸 `run = CustomShader*` 按 DX11 语义仅在 `pre` 阶段运行一次（依次执行其自身的 `pre` 与 `post` 并在退出时恢复调用者计算资源表）；显式 `post run = CustomShader*` 则延后到 `post` 阶段执行。

---

## 4. 表达式

表达式由 `src/common/MigotoCommandVmUtils.hpp` 中的 `ExpressionParser` 求值。

### 4.1 优先级（高 → 低）

| 级别 | 语法 |
| --- | --- |
| 1 | `(` `)`、数学函数调用、单目 `!` `~` `+` `-` |
| 2 | `**`，右结合 |
| 3 | `*` `/` `//` `%` |
| 4 | `+` `-` |
| 5 | `<<` `>>` |
| 6 | `<` `<=` `>` `>=` |
| 7 | `==` `!=` `===` `!==` |
| 8–10 | `&`、`^`、`\|`，依次降低 |
| 11–12 | `&&`、`\|\|` |

### 4.2 数值规则

| 规则 | 取值 | 源码 |
| --- | --- | --- |
| 算术精度 | 操作数与各步结果均为 float32 | `src/common/IniExpressionNumbers.h` |
| 数值相等 | 精确比较 float32 数值。正负零相等，NaN 与自身不相等 | `ParseEquality` |
| 真值判定 | 正负零为假，其余数值和 NaN 为真 | `Truthy` |
| 除法 / 整除 / 取模 | 非零除数正常参与运算。`//` 对商向下取整，`%` 使用 `fmod`。非零有限数除以零得到有符号无穷，零除以零或对零取模得到 NaN | `src/common/IniExpressionNumbers.h` |
| `&&` / `\|\|` | 满足安全可跳过条件且 `[Rendering] mod_runtime_optimizations = 1` 且 `expression_short_circuit = 1` 时短路；F8 抓帧或 `[Logging] log_level = debug`（或旧式 `calls=1`+`debug=1`）时对两侧求值 | `MigotoCommandVmUtils.hpp` |
| 数字字面量 | `0b` 或 `0B` 后可接 1–64 个二进制位，读入时舍入到 float32。支持 `DXGI_FORMAT_*` 与 `D3D11_BIND_*` 常量名 | `ReadExpressionNumber` |
| 一元数学函数与反射查询 | 21 个一元数学函数，以及 `ps_srv_format(N)`、`ps_srv_width(N)`、`ps_srv_height(N)`、`ps_srv_mips(N)`、`ps_declares_texture(N)`（0–63）、`draw_rt_count()` | `src/common/IniUnaryMath.h`、`DX12ShaderReflection.h` |
| `random(max)` | 两端共用有界采样器。正上限取 [0, max)，负上限取 (max, 0]。换帧更新种子并保留采样序号。含多个取样的二元运算先求右侧操作数 | `src/common/ExpressionFunctions.cpp` |
| 位运算与移位 | `~ & ^ \| << >>` 与 DX11 共用操作数转换、算术右移和 float32 结果舍入规则。移位数取低 5 位 | `src/common/IniBitwise.h` |
| 资源、池与反射属性 | `@` 身份标识（`@Resource`/`@Pool`/`@Pool[i]`/`@slot`/`@null`），命名资源、池槽 `Pool[i]`、`ib`/`vbN`/`o0..7`/`oD`/`so0..3`/`*-cbN`/`*-tN`/`ps-u0..63`/`cs-u0..63`/`null` 的 `->width`/`height`/`array`/`mips`/`format`/`stride`/`size`/`offset`/`bindflags`/`sourcestride`/`getmatchformat`/`originalformat`/`tocandidate`，`vbN->elementformat(semantic, index)`/`elementoffset(semantic, index)`，6 阶段着色器反射 `vs/hs/ds/gs/ps/cs->cb_mask`/`cb_type(N)`/`cb_size(N)`/`cb_first_slot`/`cb_last_slot`/`cb_slot_count`/`srv_mask`/`srv_type(N)`/`srv_stride(N)`/`srv_dimension(N)`/`srv_first_slot`/`srv_last_slot`/`srv_slot_count`，区域哈希 `->HashRegion(offset, size)` 与 `->SpatialHash(x, y, z, cell_size)`，以及 `#Pool`、`#Pool[i]`、`Pool->size`/`index`、`Pool[i]->index`/`lastframe` 与 `$Pool[i]` | `MigotoCommandVmUtils.hpp`、`DX12ShaderReflection.h` |
| 标识符 | 首字符 `$` `_` 字母；后续可含 `\` 与数字（支持 `$\命名空间\变量`） | `MigotoCommandVmUtils.hpp` |

安全条件短路时右侧表达式仍须完整解析语法，仅在运行期跳过可证明无副作用子表达式的求值；含 `random()` 等有副作用或不可跳过子表达式时仍对两侧求值。

### 4.3 失败路径

- 表达式无法完整解析时，**整个表达式返回 0**，不会抛异常。
- 未定义的标识符读取为 **0**，不是功能探测手段。
- **不带 `$` 的裸标识符不会命中变量**，只能命中着色器常量（`x87` 等）与内置运行时名称。引用变量必须写 `$变量名`。
- 除数为 0 按 IEEE float32 规则返回 `+inf`/`-inf`/`NaN`（`0/0` 与 `1%0` 得 `NaN`），不会抛异常；脚本应自行检查除数。

---

## 5. 可见运行时值

### 5.1 帧变量

帧变量在**帧边界**（Present）采集并写入全局表（`src/DirectX12/Runtime/DX12VmFrameVariablesUtils.h:93`，`ApplyGlobals`）：

| 名称 | 含义 | 取值来源与回退 |
| --- | --- | --- |
| `window_width` / `window_height` | 客户区尺寸 | 客户区 < 640（宽）/480（高）时依次回退到 `res_*`、`rt_*`，最后用 `GetSystemMetrics` 屏幕尺寸（`:224`、`:235`） |
| `res_width` / `res_height` | 后备缓冲尺寸 | 交换链 `BufferDesc`；`IDXGISwapChain1::GetDesc1` 的非零值优先；≤0 时回退到窗口尺寸（`:68`、`:129`） |
| `rt_width` / `rt_height` | 帧快照中的缓冲尺寸 | 取 `res_*`，为 0 时取窗口尺寸（`:74`） |
| `cursor_screen_x` / `cursor_screen_y` | 屏幕坐标 | `GetCursorInfo` / `GetCursorPos` |
| `cursor_window_x` / `cursor_window_y` | 窗口内坐标 | `ScreenToClient`；失败时等于屏幕坐标 |
| `cursor_x` / `cursor_y` | 归一化位置 | 窗口坐标 ÷ 对应维度；窗口坐标比值接近 0（≤1e-6）时改用屏幕坐标 ÷ 维度；两者都接近 0 时才为 0。维度 ≤1e-6 时直接为 0（`src/DirectX12/Runtime/DX12VmFrameVariablesUtils.h:246`） |
| `cursor_showing` | 光标是否显示 | `CURSOR_SHOWING` 标志 |
| `cursor_visible` | 同 `cursor_showing` | 写入的是同一个值（`:111`） |
| `cursor_hotspot_x` / `cursor_hotspot_y` | 光标热点 | `GetIconInfo`，光标句柄不变时缓存复用（`:188`） |
| `effective_dpi` | 有效 DPI | `GetDpiForWindow` → 设备 DPI → 下限 96（`:261`） |

采集是**惰性**的：只有当某个表达式引用过帧变量时（`frameVariableReferenced` 标志），Present 才会做交换链查询、光标轮询与约 20 次全局写入（`DX12VmFrameVariablesUtils.h:39`）。配置重载会清除该标志（`src/common/MigotoCommandVmUtils.hpp:803`）。

因此**帧变量反映的是上一次帧边界采集到的值**，不是表达式求值瞬间的系统状态。

### 5.2 帧时间与兼容名

| 名称 | 返回 | 说明 |
| --- | --- | --- |
| `time` | 运行秒数 | 从 DLL 启动到最近一次主交换链进入正式 Present，以单调时钟计。 |
| `frame_time` | 帧间隔秒数 | 与上一次正式 Present 入口比较，第一次从 DLL 启动起算。回退的时钟间隔记为 0。 |
| `fps` | 平滑帧率 | 使用共享的 DX11 FPSCounter，以 0.1 为平滑系数；零间隔和长于一秒的间隔保持上次帧率。 |
| `frame_number` | 帧号 | 正式 Present 返回后递增。四个帧参数都按 float32 发布，同一条表达式读到同一份帧数据。 |
| `draw_type` | 调用类型 | `DrawInstanced` 为 3，`DrawIndexedInstanced` 为 4，直接 `Dispatch` 为 8；已登记 `ExecuteIndirect` 分别为 5 / 6 / 9。无调用上下文时为 0。 |
| `indirect_offset` | 间接参数偏移 | 已登记间接绘制/派发的 `ArgumentBufferOffset`（64 位字节偏移转 float32）。 |
| `draw_number`、`dispatch_number` | 逐命令列表调用计数 | 每个游戏命令列表包装器独立累计的绘制与派发次数（首个为 1，跨 Reset/重载保留）；无游戏录制列表时返回 `NaN`。 |
| `thread_group_count_x`、`thread_group_count_y`、`thread_group_count_z` | 原派发的线程组数 | 在直接 Dispatch 命中的覆盖里可读（间接派发与图形中为 0）。 |
| `vertex_count`、`index_count`、`instance_count` | 当前直接绘制的数量 | 每实例的顶点数或索引数及实例数。 |
| `first_vertex`、`first_index`、`first_instance` | 当前直接绘制的起点 | 索引绘制的基顶点按 DX11 的 UINT 转 float32 规则取值。 |
| `scissor_left/top/right/bottom`、`scissor0_*`–`scissor15_*` | 裁剪矩形 | 当前游戏直接命令列表上的裁剪矩形像素边界（省略槽号取 0）。 |
| `hunting`、`frame_analysis` | 实时工具状态 | `hunting` 开启为 1、关闭为 2；`frame_analysis` 抓帧中为 1、否则为 0。 |
| `vs`、`hs`、`ds`、`gs`、`ps`、`cs` | 着色器筛选索引 | 当前管线各阶段的 `filter_index`（未绑定 `-0.0`，无匹配 `+0.0`，默认匹配 `1`）。 |
| `ps_hash0`–`ps_hash3` | 像素着色器哈希分段 | 当前图形 PSO 像素着色器 64 位哈希的四个 16 位无符号分段。 |
| `draw_has_override` | 绘制覆盖候选门控 | 按 `[Rendering] draw_has_override_slots` 检测 `ib`/`vb0..31`/`o0..7`/`oD`/`so0..3` 及 6 阶段 `-t`/`-cb`/`ps-u`/`cs-u` 是否可能命中 `[TextureOverride]`（含模糊缓冲与描述规则；命中为 1）。 |
| `compute_dispatch_succeeded` | 自定义计算结果 | 最近一次独立自定义 CS 派发成功时为 1，否则为 0。 |
| `ps_srv_format/width/height/mips(N)`、`ps_declares_texture(N)`、`draw_rt_count()` | 原始 PS 纹理与静态反射查询 | 查询绘制开始时原始 `ps-tN` 二维纹理属性，及基于静态 PSV0+RDEF 反射的 PS 纹理声明与 PSO 颜色目标数。 |

仅以下兼容立体名称恒返回 `0`：

| 名称 |
| --- |
| `sli`、`stereo_active`、`stereo_available` |

---

## 6. 资源

### 6.1 资源节与选项

`Resource` 前缀的段由 `MigotoResourceParser::ParseSections` 解析（`src/DirectX12/Config/DX12Config.h:1869`）：

| 键 | 含义 | 默认值 |
| --- | --- | --- |
| `type` | 资源类型说明（缓冲类、`Texture1D/2D/3D/Cube`、`RWTexture2D`/`RWTexture2DArray` 等） | 空且无 `mode = uav` 时按缓冲处理 |
| `mode` | `mode = uav`（无 `filename`/`data`/`compute_scope` 时创建跨帧持久可写二维纹理或纹理数组 UAV） | 空 |
| `filename` / `file` | 初始数据路径 | 空 → 只考虑内联 `data` |
| `color_space` | 文件纹理 RGB 采样空间：`sRGB` / `Linear`（省略按文件判断，PNG 可配 `[System] force_detect_color_space = 1`） | 自动 |
| `format` | 完整 DXGI 格式名（可带或不带 `DXGI_FORMAT_` 前缀）或十进制编号 | 空 → `DXGI_FORMAT_UNKNOWN` |
| `match_format` / `original_format` | 资源匹配格式元数据（`->getmatchformat` / `->originalformat`），同节内 `match_format` 优先 | `-1` |
| `data` | 内联十六进制字节、带类型数值序列或双引号 ASCII 文本 | 空 |
| `stride` | 元素步长（字节），支持静态整数表达式 | 按格式推导 |
| `array` / `array_size` | 缓冲元素数或纹理数组层数（`->array`；持久 `RWTexture2D` `array > 1` 建数组） | 省略 |
| `byte_width` / `width`、`height`、`mips` | 缓冲字节数（`byte_width` 优先于 `width`）或纹理宽/高/mip 声明值（支持静态表达式） | 省略 |
| `bind_flags` | 对缓冲类型控制 UAV 写入与 `clear` 权限（识别短名称如 `shader_resource`、`unordered_access`） | 按类型推导 |
| `compute_scope` / `compute_full_write` | `recording`/`command_list` 录制期局部可写缓冲与满写复用池提示 | 省略 |
| `max_copies_per_frame` | 单帧最大非空赋值次数（`0` 不限） | `0` |

缓冲的 D3D12 描述固定使用 `DepthOrArraySize = 1`。`array` 通过“元素数 × 步长”决定 `Width`，显式 `byte_width` 优先。`byte_width`、`array` 和 `stride` 支持静态整数表达式，取值 `-1` 时按省略处理。录制期缓冲和驻留上传缓冲均使用此规则。[资源大小配置](../usage/dx12/resources.md)

### 6.2 路径解析

`ResolveResourcePath`（`src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp:1673`）：

- 相对路径以**声明该资源的 INI 所在目录**为基准；读取失败时回退到配置根目录（`DX12FallbackPath` 日志）。
- 路径整体受 `MAX_PATH` 限制。文件名或拼接结果超长时**整条解析被拒绝**，写日志 `DX12ResourcePathRejected`（`filename_too_long` / `combined_path_too_long`），加载失败，**不会**退回内联数据。
- 内联 `data` 允许 `0x` 前缀，会去掉所有空白字符；长度必须为偶且非空，否则加载失败。

### 6.3 资源类型

| 类型判定 | 取值 | 加载路径 |
| --- | --- | --- |
| 缓冲类 | `type` 为空，或 `buffer` / `structuredbuffer` / `appendstructuredbuffer` / `consumestructuredbuffer` / `byteaddressbuffer` / `rwbuffer` / `rwstructuredbuffer` / `rwbyteaddressbuffer` | `BuildLoadedBufferResource`：D3D12 上传堆缓冲，`DXGI_FORMAT_UNKNOWN`，1 mip |
| 纹理类 | `type` 为 `texture` / `texture2d`，**或**文件扩展名是 `.dds` / `.png` / `.jpg` / `.jpeg` / `.bmp` / `.gif` / `.tif` / `.tiff` | DDS 走 `ParseDds`；其余走 WIC 解码（`src/DirectX12/ModRuntime/DX12DdsTextureLoadUtils.h:100`） |

注意 `type` 为空时按缓冲处理，因此**纹理资源必须显式写 `type = texture` 或使用受支持的图片扩展名**。

缓冲加载的失败路径（`src/DirectX12/ModRuntime/DX12LoadedResources.cpp:81`，日志事件 `DX12ResourceLoad`）：

| 原因 | 日志 `reason` | 行为 |
| --- | --- | --- |
| 路径无法解析 | `path_rejected` | 加载失败，忽略 `data` |
| 读取失败 | `read_failed` | 失败，叠加 overlay warning |
| 最终长度为零、数组字节数超出 UINT 或结构步长与总长度不兼容 | `empty_resource` | 失败 |
| `CreateCommittedResource` 失败 | `create_failed` | 失败，叠加 overlay error |
| `Map` 失败 | `map_failed` | 失败，叠加 overlay error |

创建大小大于文件或内联数据长度时，末尾补零。创建大小较小时，只上传能容纳的前缀。

### 6.4 格式与 DDS 支持

- **格式解析**（`ParseDx12ResourceFormat`，`DX12ModRuntimeLoad.cpp`）：通过共享 `ParseFormatString` 接受十进制 DXGI 枚举值以及完整 DXGI 格式名（大小写不敏感，可带或不带 `DXGI_FORMAT_` 前缀），供索引缓冲、格式化缓冲、持久 `RWTexture2D` UAV、`data` 类型编码与 `->format` 使用。
- **DDS 维度支持**（`src/DirectX12/ModRuntime/DX12DdsLayout.cpp`）：支持 `Texture1D`、`Texture1DArray`、`Texture2D`、`Texture2DArray`、`Texture3D`、`TextureCube` 与 `TextureCubeArray` 及其完整 mip 链；`color_space`（`sRGB`/`Linear`）可覆盖支持线性/sRGB 变体的格式视图。
- 纹理 `bind_flags`、`width_multiply`/`height_multiply`、`msaa`/`msaa_quality`、`misc_flags`、`match_dhash`/`original_dhash`/`match_confidence` 均已完整接入。

### 6.5 资源与绘制绑定

资源的实际接入点：

- **索引缓冲** `ib = ResourceX`：替换索引缓冲视图并重算索引内容 Hash（`DX12CommandListExecutor.h:370`）。索引格式按 §6.4 决定。
- **顶点缓冲** `vbN = ResourceX`：替换顶点缓冲视图；`stride` 缺省时沿用游戏当前该槽位步长（`:413`）。槽位号 ≥ 32 的绑定被忽略（`:411`）。
- **SRV / CBV / UAV** `ps-tN` 等：按 §2.6 解析当前描述符后替换。

顶点缓冲与索引缓冲替换同时会更新该次绘制的匹配 Hash，因此 `match_*` 条件与替换后的资源保持一致。

### 6.6 引用、别名与捕获

见 §2.9。要点回顾：

- `ref ResourceY` 是**名字级别名**，不复制任何数据。
- `ref ps-tN` 是**活动引用捕获**，不是快照。
- 别名链最多 16 跳，成环时回到最初的查询名。
- 别名随配置重载清空。
- 捕获只支持 2D 纹理 SRV。

### 6.7 DX11 资源与命令对齐状态与原生 Render Pass 延迟读回

所有跨 API 的 DX11 资源与命令列表操作（含 F1–F15 全量特性）均已在 DX12 中接入。仅以下 genuinely DX11-only 驱动与旧版立体项不适用：

| 项目 | 说明 |
| --- | --- |
| 3D Vision `[Stereo]`/`[ConvergenceMap]`/`[Profile]`、DX11 延迟上下文 `kill_deferred`/`deferred_ctx_*`、DX11 `proxy_d3d11`/`allow_platform_update`/`allow_create_device` | DX11 驱动专有项，D3D12 不适用 |

F8 帧分析扩展能力（源码：`DX12AnalysisBufferFormats.h`、`DX12FrameAnalysisState.h`、`DX12AsyncReadback.cpp`、`DX12CustomCompute.cpp`、`DX12ResourceDump.h`、`DX12CommandListWrapper.h`）：

- **全量 `analyse_options`**：支持 `dump_rt`/`dump_depth`/`dump_tex`/`dump_cb`/`dump_vb`/`dump_ib`/`dump_indirect`、`buf`/`txt`/`desc`/`dds`/`jpg`/`jpeg`/`jps`/`jpg_dds`/`jps_dds`、`persist`、`clear_rt`（每帧会话首次绘制绑定清零且不重复清零）、`hold`（长按 `analyse_frame` 跨多帧持续捕获并以 `<frameNo>.` 前缀区分）、`dump_on_unmap`、`dump_on_update`（`WriteToSubresource`/`CopyBufferRegion`/`CopyTextureRegion`/`CopyResource`）、`share_dupes`（共享同级 `FrameAnalysisDeduped`）、`symlink`（优先相对符号链接，依次回退硬链接与复制）、`filename_reg`、`filename_handle` 与 `mono`。
- **扩展 `dump =` 目标**：除 plain 命名 `Resource*` 外，支持命名资源 `->Region(offset, size)`、通用池与文件纹理池单槽/区间（`Pool[i]`/`Pool[a:b]`）、以及全部管线槽/动态槽/闭区间槽范围（`ib`、`vbN`/`vb[$i]`、`soN`、`o0..7`/`o[a:b]`、`oD`、`bb`/`r_bb`/`f_bb`、`iniparams`、`*-cbN`/`*-tN`/`*-uN`/`ps-t[a:b]`），并自动解析实时资源状态进行安全 GPU 读回。
- **原生 Render Pass 延迟读回**：在 `ID3D12GraphicsCommandList4::BeginRenderPass`..`EndRenderPass` 内部触发的 `dump =` 与 `dump_indirect` 读回不会在 Render Pass 内插入非法 `ResourceBarrier` 或 `Copy*`；非 suspending pass 会记录 `RenderPassReadbackDeferred` 并保留源资源引用，在 `EndRenderPass()` 返回后立即刷出全部延迟读回；suspending pass 或未正常结束便 Reset/Close 的通道会安全记为 `unsafe_copy_scope` / `recording_discarded`。

---

## 7. 重载、Hunting 与同步

### 7.0 Hunting 完整配置与热键

`[Hunting]` 完整支持以下多目标导航、标记模式、标记动作与热重载项（源码：`src/DirectX12/Config/DX12HuntingHotkeys.h`、`src/DirectX12/ShaderTools/DX12ShaderHunt.cpp`）：

- **同时多目标锁定**：VS、PS、CS、GS、DS、HS、IB、VB、RT 各自独立维护候选与当前选中项，可同时选中多类目标并按 `done_hunting`（小键盘 `+`）统一清空；未激活任何类别时保持零额外遍历开销。支持 `previous_geometryshader`/`next_geometryshader`/`mark_geometryshader`、`previous_domainshader`/`next_domainshader`/`mark_domainshader`、`previous_hullshader`/`next_hullshader`/`mark_hullshader`、`previous_rendertarget`/`next_rendertarget`/`mark_rendertarget` 及 `previous_vertexbuffer_slot`/`next_vertexbuffer_slot`（按 `vb0`–`vb31` 单槽过滤 VB）。
- **`marking_mode` 与 `next_marking_mode`**：支持 `skip`（跳过绘制/派发）、`original`（跳过 ShaderFix/覆盖直通原着色器）、`pink`（派生无混合洋红 `(1,0,1,1)` 像素着色器 PSO 渲染）、`mono`（正常渲染不跳过）、`zero`（派生无混合全零 `(0,0,0,0)` 像素着色器 PSO 渲染）；F10 重载时若 INI 中 `marking_mode` 未修改则保留运行期循环状态（与 DX11 一致）。
- **`marking_actions`**：支持 `clipboard`、`hlsl`（将 DXBC SM4/SM5 反编译到 `ShaderFixes/<hash>-<stage>_replace.txt`）、`asm`（导出 `.txt` 汇编或 DXIL）、`regex`（存在 `ShaderRegex` 补丁时导出补丁后字节码）、`mono_snapshot`（在下次 Present 叠字合成前捕获后缓冲 JPEG）与 `snapshot_if_pink`（仅 `marking_mode = pink` 时触发快照），默认 `clipboard hlsl`。
- **`show_original`**：长按直通键（支持在 `hunting = 2` 软关闭时生效），按下期间跳过图形/计算 ShaderFix、`ShaderOverride`/`ShaderRegex`、Present 覆盖与间接绘制修改，松开即恢复。
- **`reload_fixes`**：仅重新扫描并热重载 `override_directory` 中的 `ShaderFixes`，递增管线重载代次而不重新解析 `d3dx.ini`、也不重置 `[Constants]` 运行时标量、资源池与 Preset。

### 7.1 配置重载

随包配置用 F10 触发 `DX12ModRuntimeReload`。`[Hunting] reload_config` 可以重绑或留空禁用。

1. **先保存**持久变量（`DX12UserConfigSave::SavePending("reload")`），使重载读到的文件里已经包含最新值（DX11 的 `ReloadConfig` 同序）。
2. 重新解析配置、重建命令列表 / 覆盖 / 资源映射。
3. 重置自动保存计时器（`ResetAutosaveTimer`）。
4. 结果通过 overlay 状态提示：成功 / 有警告 / 有错误（`"DX12 mod config reloaded with N error(s)"` 等）。

重载**不替换正在运行的 DLL**；DLL 与注入方式的变更需要重启游戏。

启动阶段的首个加载是延迟执行的：只有在 Present 计数 > 2 且距请求已超过 `kDeferredInitialModLoadDelayMs`（2000 ms）时才真正加载（`src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp:277`）。

随包配置还绑定了 `[Hunting] wipe_user_config = ctrl alt no_shift VK_F10`。按下时会放弃待保存的改动，删除原来生效的用户设置文件并重载配置。若新配置指定了另一个文件，会加载该文件。配置读取或删除失败时保留当前运行状态，修复后可重试。旧 DX12 配置需要显式添加清空快捷键。

重载会根据新配置重建全局值、只读标志和持久变量登记表，并在初始化后一起发布。

### 7.2 持久变量与自动保存

| 项 | 值 | 源码 |
| --- | --- | --- |
| 保存间隔 | 默认 **60 秒**；负值禁用周期写入 | `src/DirectX12/ModRuntime/DX12ModRuntimeInternal.h:2488` |
| 首次写入时机 | 加载后第一次变化**几乎立即**写入（计时器初值为 0） | `:2558`（`AutosaveDue`） |
| 写入触发 | 只有持久变量的**值真的发生变化**才置脏并写盘 | `src/common/MigotoCommandVmUtils.hpp:828` |
| 写入时机 | 自动保存（帧边界）、重载前、DLL 退出时 | `DX12ModRuntimeLoad.cpp:1641`、`:1668` |
| 文件格式 | `; AUTOMATICALLY GENERATED FILE - DO NOT EDIT` + `[Constants]` + `$名 = 值`（`%.9g`） | `src/common/MigotoCommandVmUtils.hpp:686` |
| 路径 | `[Include] user_config`，默认 `d3dx_user.ini` | `src/DirectX12/Config/DX12ConfigLoader.h:369` |

设置先写入同目录的独占临时文件，成功关闭后再替换目标文件。写入或替换失败时保留旧文件和待保存的值，记录 `DX12UserConfig` 的 `save_failed`。F10 遇到保存失败会保留当前配置，可再次重载。

属于某个命名空间的持久变量用完整名称写入 UTF-8 文件，例如 `$\testmod\panel_x`。旧 DX12 存档里的 `$panel_x` 优先恢复根变量。没有根变量时，恢复同名的可写持久变量。带 `locked` 标志的声明跳过保存和恢复。

保存时保留当前用户文件中来自未加载 Mod 的数值字面量。`[System] clear_unknown_settings` 省略时按 1 处理，随包配置显式设为 0，与 DX11 模板一致。一次显式重载记录未知项，下一次完整重载见到同一文件、同一组名称和完全相同的 float32 位模式时，才写盘清理。设置为 0 时仍记录本次重载看到的未知项并保留它们。随后切换到 1 时，若集合及数值都没变化，可在该次重载立即清理。在清理前重新启用持久变量会恢复旧值。已声明资源池的槽值会继续保留，池模板及槽位范围校验仍待接入。

用户配置文件最后加载，因此其中的持久值**覆盖** Mod INI 里的默认值（`src/DirectX12/Config/DX12ConstantsVmUtils.h:25`）。

### 7.3 纹理上传的同步

DDS 纹理的像素上传走一条**私有队列 + 围栏**通道（`src/DirectX12/ModRuntime/DX12DdsTextureLoadUtils.h:457`）：

- 上传命令在私有队列上执行，不进入游戏的命令列表（避免在录制中间插入 `CopyTextureRegion` 与屏障）。
- 游戏的队列在下次 `ExecuteCommandLists` 时**在 GPU 侧等待**上传围栏，不阻塞 CPU。
- 上传槽位是 4 环（`kUploadChannelSlots = 4`），每个槽位在围栏值完成后才复用。
- 未完成的上传由 `DX12UploadChannelWaitOnQueue`（`src/DirectX12/ModRuntime/DX12LoadedResources.cpp:16`）在队列侧等待。

### 7.4 并发保护

配置与资源表由 `gModLock`（SRWLOCK）保护：

- 只读快路径用**共享**锁（每次绘制的资源可用性检查走这条路），避免与录制线程争用独占锁（`src/DirectX12/ModRuntime/DX12LoadedResources.cpp:228`）。
- 加载 / 写入用**独占**锁；同一资源并发加载时后到者会重新检查并复用已加载结果（`:237`）。
- 资源对象通过延迟销毁路径释放，保证在途命令列表里的描述符仍然有效。

---

## 8. 与 DX11 的差异速查

| 主题 | DX11 | DX12 |
| --- | --- | --- |
| 表达式数值 | float32 算术、比较、位操作、数学函数、`**`、`===`、二进制字面量 | 数字解析、算术、位运算、移位和一元数学函数与 DX11 共享实现。`===`、`!==` 比较 float32 位模式 |
| 逻辑求值 | 安全条件受 `expression_short_circuit` 控制 | 同 DX11（`mod_runtime_optimizations` & `expression_short_circuit`，F8/debug 时两侧求值） |
| 除零 | IEEE float32（`±inf` / `NaN`） | 同 DX11 |
| `[Constants]` 全局声明 | 支持 `global`、`locked`、`persist` | 标量沿用 DX11 声明标志和命名空间规则，同时兼容旧版 `persist $x` 写法 |
| 递归深度 | 256 层 | `depth > 16` 即停止 |
| 自递归 | — | 同名列表已在调用栈上时跳过该次调用 |
| 帧与调用计数器 | `frame_number`、`draw_number`、`dispatch_number` | 均已接入（`draw_number`/`dispatch_number` 按游戏命令列表包装器累计） |
| `store` / `Region` / `Pool` / `Preset` | 完整支持 | 已支持上传缓冲与默认堆同步 GPU `store`、缓冲 `copy`/`copy_desc`/`ref` `->Region`、通用资源/变量/空间/淘汰/持久化/代理 `Pool`、动态槽/槽范围与标量 `Preset` |
| CubeMap / 3D / 1D / 数组 DDS | 支持 | 支持（`DX12DdsLayout.cpp`） |
| 资源 `array`、`mips`、`color_space`、`mode = uav` | 支持 | 均已接入（`RWTexture2D`/`RWTexture2DArray` 持久 UAV、DDS 颜色空间与数组缓冲/纹理） |
| `format` | 完整 DXGI 格式名与编号 | 同 DX11（`ParseFormatString`） |

---

## 9. 示例

> 以下示例用于说明语法与调用链，**未在游戏中实测**。

### 9.1 常量、分支与每帧命令

```ini
[Constants]
global $enabled = 1
global persist $variant = 0

[CommandListNext]
local $next = ($variant + 1) % 3
$variant = $next

[Present]
if $enabled
    run = CommandListNext
endif
```

- `$variant` 是持久变量，会写进 `d3dx_user.ini`（写出的名字是 `$variant`）。
- `local $next` 只在 `CommandListNext` 这一层作用域内存在。
- `[Present]` 每帧执行一次。

### 9.2 延迟恢复着色器常量

```ini
[Constants]
global $saved_x = 0

[CommandListTemporary]
$saved_x = x87
x87 = 1
post x87 = $saved_x
```

`post x87 = $saved_x` 会在调用的 post 阶段执行：先记下旧值，改写常量，待 post 阶段再把旧值写回。注意表达式在**写入时刻**求值，所以必须在改写前先保存。在动态图形、计算、独立 Present、按键与 `[Constants]` 的分阶段命令列表中，常规 `run = CommandListTemporary` 即可按 pre/post 阶段分别运行。

### 9.3 按分支替换纹理

```ini
[ResourceVariantA]
filename = variant_a.dds

[ResourceVariantB]
filename = variant_b.dds

[ResourceSelected]

[CommandListSelect]
if $variant == 0
    ResourceSelected = ref ResourceVariantA
else
    ResourceSelected = ref ResourceVariantB
endif
```

别名在命令列表执行时注册，因此别名目标由分支决定；别名表在配置重载时清空。

### 9.4 捕获当前绑定的纹理

```ini
[ResourceCaptured]

[CommandListCapture]
ResourceCaptured = ref ps-t0
```

只有在能解析出当前图形 SRV 的绘制上下文中才生效；捕获的是活动引用而非内容快照。只支持 2D 纹理。

### 9.5 模型替换片段

```ini
[ResourceIndices]
type = Buffer
format = R32_UINT
filename = mesh.ib

[ResourceVertices]
type = Buffer
stride = 32
filename = mesh.buf

[TextureOverrideBody]
hash = 12345678
match_index_count = 300
handling = skip
ib = ResourceIndices
vb0 = ResourceVertices
drawindexed = 300, 0, 0
```

- `format = R32_UINT` 必须与索引位宽一致，否则替换后的索引视图格式与实际数据不符。
- `stride = 32` 必须与顶点布局一致。
- `drawindexed = 300, 0, 0` 为索引数、起始索引、基顶点。
- `handling = skip` 跳过被拦截的原始绘制。

### 9.6 计算派发

```ini
[CommandListCompute]
dispatch = 64, 1, 1
```

`X/Y/Z` 任一为 0 时该派发会被跳过。派发在替换流的派发阶段执行，沿用原绘制的实例语义不适用（派发没有实例概念）。

---

## 10. 源码证据索引

| 主题 | 文件 | 位置 |
| --- | --- | --- |
| 动作种类枚举 | `src/DirectX12/Config/DX12Config.h` | 453 |
| 动作解析（键名与顺序） | `src/DirectX12/Config/DX12Config.h` | 815 |
| 绑定目标解析 | `src/DirectX12/Config/DX12Config.h` | 647 |
| 绘制参数解析 | `src/DirectX12/Config/DX12Config.h` | 750 |
| `run` / `pre` / `post` 链接解析 | `src/DirectX12/Config/DX12Config.h` | 944 |
| 资源节解析 | `src/DirectX12/Config/DX12Config.h` | 1869 |
| TextureOverride 解析（`this`、分支深度、`null`） | `src/DirectX12/Config/DX12Config.h` | 1497 |
| 键名/前缀判定工具 | `src/common/MigotoIniCommandListUtils.hpp` | 全文 177 行 |
| DX12 渲染状态键集合 | `src/DirectX12/Config/DX12Config.h` | `IsRenderStateKey` |
| TextureOverride / ShaderOverride 匹配键 | `src/DirectX12/Config/DX12Config.h` | 1497、1128 |
| 表达式求值器 | `src/common/MigotoCommandVmUtils.hpp` | 72 |
| 变量作用域与延迟写 | `src/common/MigotoCommandVmUtils.hpp` | 300 |
| 持久变量写盘 | `src/common/MigotoCommandVmUtils.hpp` | 686 |
| `[Constants]` 回放与持久登记 | `src/DirectX12/Config/DX12ConstantsVmUtils.h` | 21 |
| 命令执行器（动作流、深度、别名、捕获） | `src/DirectX12/ModRuntime/DX12CommandListExecutor.h` | 49 |
| 递归深度与重入保护 | `src/DirectX12/ModRuntime/DX12CommandListExecutor.h` | 1417、1744 |
| 绘制/派发回放语义 | `src/DirectX12/Hooks/DX12IaReplacement.h` | 118 |
| 资源别名表 | `src/DirectX12/ModRuntime/DX12ResourceAliasStore.h` | 33 |
| 纹理捕获 | `src/DirectX12/ModRuntime/DX12DrawTextureCaptureUtils.h` | 27 |
| 缓冲资源加载与失败路径 | `src/DirectX12/ModRuntime/DX12LoadedResources.cpp` | 81 |
| 资源路径解析 | `src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp` | 1673 |
| 资源类型判定 | `src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp` | 1716 |
| 资源格式解析 | `src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp` | 6 |
| DDS 解析与格式限制 | `src/DirectX12/ModRuntime/DX12DdsTextureLoadUtils.h` | 325 |
| 上传通道与围栏 | `src/DirectX12/ModRuntime/DX12DdsTextureLoadUtils.h` | 457 |
| 自定义着色器元素 | `src/DirectX12/ModRuntime/DX12CustomShaderElement.h` | 105 |
| IniParams 打包 | `src/DirectX12/ModRuntime/DX12CustomShaderRegisters.h` | 22 |
| 帧变量采集与写入 | `src/DirectX12/Runtime/DX12VmFrameVariablesUtils.h` | 39 |
| 重载流程 | `src/DirectX12/ModRuntime/DX12ModRuntimeLoad.cpp` | 1625 |
| 自动保存策略 | `src/DirectX12/ModRuntime/DX12ModRuntimeInternal.h` | 2483 |

---

## 11. 待确认事项

已由源码与 WARP + D3D12 调试层回归确认并已对齐的事项：

- **`match_uav_bytes`**：已实现真实数值模糊匹配（`=`/`!`/`<`/`<=`/`>`/`>=`），同时参与普通描述符 UAV 模糊匹配与 PreSkin 计算 UAV 匹配（§2.11）。
- **`post` 的目标集合**：支持标量、`xNN`、资源绑定/复制/赋值、`clear`/`store`、`run`、`CheckTextureOverride`、`handling = abort` 等完整后置阶段命令（§3.1）。

以下为写文档时**无法仅凭源码判定**、需要实机或运行日志确认的点：

1. **`checktextureoverride` 的实际命中面**：源码按绑定目标解析并查找覆盖，实际能命中哪些目标取决于游戏根签名与描述符跟踪结果，未实测。
2. **描述符绑定替换的槽位映射**：目标槽位（`ps-tN` 等）与游戏根签名寄存器槽的对应关系由描述符跟踪得出，替换是否落到预期寄存器需用帧分析确认，参见[计算输出替换](../usage/dx12/texture-overrides.md)。
3. **上传通道与游戏队列的等待时序**：源码为 GPU 侧围栏等待，跨队列的实际表现需在游戏中观察。
