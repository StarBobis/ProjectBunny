# DX12 功能对齐进度

对照起点为本仓库 DX11 的 `0ce23af`。以 Mod 实际能执行的操作核对兼容性，配置解析、运行时执行、重载和失败回退都属于同一项工作。独立于图形 API 的规则放在 `src/common`，资源绑定、命令提交和同步由各后端实现。

| 功能范围 | 当前已接入 | 待对齐 |
| --- | --- | --- |
| ShaderRegex | 模型匹配、逐组排除着色器 Hash（`66848dd`）、DXBC Pattern 命中后运行绘制命令列表，Pattern.Replace 可改写图形和计算着色器，支持插入声明和按名分配临时寄存器，驱动拒绝显式文件时可回退到当前正则补丁，绘制命令按各阶段实际绑定的文件来源链接，命令列表可读取六阶段的 `filter_index`，DXBC 正则结果可跨进程复用，SM6 可匹配、改写 F9 的 DXIL 文本，并按实际绑定的阶段运行命令，验证过的 DXIL 补丁可跨进程复用 | DXIL 声明和临时寄存器改写 |
| 表达式、变量和命名空间 | INI 文件头 `condition`（`8c4b49e`），表达式中的 `DXGI_FORMAT_*` 和 `D3D11_BIND_*` 常量（`67a230c`），早期配置读取顺序（`ffa7773`），float32 字面量、算术、数值比较与条件判断，位模式比较（`8ea57d6`），21 个共享一元数学函数（`d82316d`），6 个共享位运算与移位运算符（`3ac9c70`），有界随机数、含随机调用时二元运算的求值顺序、按 DX11 规则对已支持的操作数执行逻辑短路（`ed422c8`），Key 与普通数值配置按 DX11 核对操作数作用域，CPU 端 IniParams 分量别名、标量按命名空间解析、只读声明、标量持久化、保留未加载 Mod 的数值设置、原子保存、按 `clear_unknown_settings` 跨重载确认并清理未知项、通过可配置热键清空当前用户设置，Preset 的激活、排除及每帧去重，命名纹理的数组层数和 mip 总数、命名资源的 DXGI 格式，已提交的独立和混合 Present 图形元素的 Preset 信号 | 资源池运行时持久化、普通游戏绘制内的独立图形元素 |
| 命令列表和触发时机 | 基本 run、阶段链接、按键命名列表、`[Constants]` 标量初始化和独立 `[Present]` 的嵌套 abort。独立 Present 在原生呈现前后运行，覆盖无绘制帧。绘制、普通 Dispatch 和独立 Present 共享 CustomShader 的每帧执行额度，支持按名称重置，绘制与派发支持把命名上传缓冲及六个着色阶段绑定的常量缓冲中的 float32 读入标量，命名资源的每帧复制限制及重置 | 依赖游戏绑定的 Present、绘制、计算资源命令及静态计划中的 abort，回调和代理、资源命令的 pre/post、清理事件 |
| 运行时参数和输入 | 窗口、光标、键盘和 XInput 共用 Key 开关与循环、按变量同步或按位置步进、可选环绕、按键和释放延时、按前台进程或完整窗口标题过滤输入、按加载来源或全局范围禁用快捷键、逐档条件和命令、标量线性和余弦过渡、按下和释放的命令列表时序、标量持久化、Hunting 模式及定位热键注册（`2fe507f`）、帧分析实时状态（`bdfa277`）、帧号、逐帧时间、DX11 平滑帧率、直接绘制的类型和六项参数、计算蒙皮和普通 CS 的直接派发类型和线程组数，普通 CS 哈希和正则命令的 pre/post、skip 与 abort，当前 CS 上的显式派发及原始组数重放，普通计算覆盖调用有独立 CS 和 Mod 资源的 CustomShader，游戏 CS 的逐条 SRV/UAV/CBV 改绑（有界描述符表、根缓冲区和内联常量，支持文件与 GPU 缓冲区）、独立 CustomShader 的显式常量缓冲区、有界常量缓冲区数组，以及游戏描述符表 CBV/SRV（含写入时替换的 DDS）、游戏表 UAV 的有界数组及追加、消费和显式增减计数器、根 CBV、内联根常量及结构化和原始缓冲区根 SRV/UAV 的继承，独立 CS 的静态和表采样器、有界采样器数组与比较取样、命名 DDS 的一维、二维、体纹理、数组、立方体与完整 mip 输入，以及从图形 SRV 捕获的游戏纹理输入。独立 CS 与游戏派发均按赋值时的视图读取命名纹理，并支持计算 SRV 的 unless_null 可选赋值 | 游戏 CS 整个无界表的改绑、短尾根 CBV 的未知默认堆状态、内联常量的向量分量级用量、无界采样器数组、无法确认复制状态的非整元素根 SRV/UAV、间接调用上下文、draw_has_override、绘制与派发计数、IniParams 绑定、Preset、IniParams 过渡、暂停 |
| 资源与匹配 | 基本文件资源、DDS 与 WIC 纹理的颜色空间、别名、固定 PS/VS 槽的纹理视图捕获、命名命令列表和 TextureOverride 顶层的顺序改绑、显式解绑与空槽捕获、从 PS/VS 槽或命名纹理复制整张资源（支持省略 copy）、保存命名纹理当前视图、按名称清空、Present 按赋值时的视图绘制、Hash 和绘制条件、无哈希的纹理宽高与分辨率匹配、绘制和计算命令列表中的命名资源宽高 getter、按指定槽读取 draw_has_override、清除命名的可写计算缓冲区，纹理深度、数组层数、mip 数及底层 DXGI 格式的条件匹配 | 通用复制、创建选项、资源池、区域、动态槽、范围、资源和着色器 getter、其余描述匹配、dHash Filter、贴图快照、GPU 写入缓冲的同步 store |
| 图形与计算 | IB/VB 和 SRV 替换、图形自定义元素、部分计算蒙皮、按原始哈希自动发现 VS/HS/DS/GS/PS/CS 二进制替换，按 DX11 优先级和源文件时间选择缓存，按游戏模型编译 ShaderFixes 的 HLSL（FXC／DXC）、用 DX11 汇编器替换 DXBC 指令并保留或重建签名、在驱动拒绝替换时按游戏 PSO 保留上次可用的阶段组合、通过 `override_directory` 同时选择替换、F9 和 MCP 的着色器目录、显式实例绘制（`73f4e70`）、从当前 VB0/IB 自动推导绘制数量、带 GPU 命令列表的自定义 CS、独立 CS 的命名缓冲区间接派发、直接计算派发命令中的组数表达式、按绘制切换图形 SRV、独立 Present 元素逐条绑定 Mod 索引和顶点缓冲、游戏图形 PSO 的输入布局与二进制替换及调用者 PS 组合，设备和管线库的图形与计算流入口、原生 PSO 销毁后的活动记录回收与已录制替换管线的保留，独立 Present 的命名只读缓冲间接绘制、同列表内计算写入的非索引间接绘制参数 | ShaderFixes 的 DXIL 汇编、新 SDK 子对象、图形状态合并、流输出、游戏绘制命令列表内逐条切换 IA 绑定、游戏绘制回调中的索引间接命令和跨列表 GPU 参数、文本补丁 |
| 分析与设备配置 | Hunting 和性能 HUD 可配置快捷键、导航重复速率、F8/F9、DX12 日志、MCP 的快捷键、命令列表、抓帧产物、资源追踪与独立日志监控、定点 buffer GPU 读回、Draw/Dispatch 执行前后缓冲区、Texture2D dHash、提交与帧时间线，上传堆 VB 抓帧避免非法状态转换，F8 可按绘制或派发选择六种绑定类别、沿用选项并读取深度纹理 | 完整 GPU 命令重放、原生 render pass 内定点读回、其他 Loader/Device/Rendering/Logging 设置 |

每轮用生产入口做功能回归，共享逻辑同时跑 DX11 回归。驱动特有能力按具体效果评估。WARP 或离线配置回归覆盖的阶段与实机游戏复测分别记录。

## 已执行的回归

| 范围 | 验证入口 |
| --- | --- |
| 按键命令终止 | DX11 F-193 与 DX12 WARP 交换链读取同一份 INI，通过已注册的键盘或手柄回调逐次核对 9 次按键的 7 个计数，包括分支内终止、显式和继承阶段、父列表剩余命令、另一个监听者及下一次触发。 |
| 按键条件 | 两端使用同一组 21 条表达式核对命令列表外的操作数，通过配置注册及 F16–F21 的按键事件检查普通与循环条件、错误回退、重复键、长度边界和 IniParams 别名。DX12 另用 WARP 交换链核对首次 Present 按键读取分辨率。 |
| 图形常量 | 两端的生产求值器遍历 DX11 格式名称表和 10 个绑定标志，核对格式编号、组合表达式和无效名称。DX12 另通过文件头条件、数值配置、Constants 赋值和逻辑短路检查常量的使用。 |
| 文件头条件 | 两端使用同一组 21 条表达式核对文件取舍和随机数计数。DX12 通过完整加载及重载核对嵌套包含、命名空间、变量和按键注册，并验证无效条件不会确认删除未知设置。文件头读取加载前的 Hunting 状态，只有值 0 能用于静态求值。 |
| Hunting 模式 | 两端通过配置加载、真实热键注册和运行时表达式验证 0、1、2、其他数值及非法输入。DX12 同时检查 Constants 快照、软关闭的跟踪开销开关、失败重载和重试。旧 DX12 配置省略 `hunting` 时保留定位快捷键和当前开关状态。 |
| 帧分析表达式 | DX11 使用 WARP 命令列表和已优化表达式核对 `frame_analysis` 的活动期。DX12 在真实帧分析会话中核对开始、结束、会话内重载和 Constants 快照，同时检查读取此标志不会启动窗口和光标查询。 |
| 早期配置读取 | DX11 的配置代际回归与 DX12 的独立启动回归使用相同的含变量配置和固定随机序列，检查早期开关与 `[Constants]` 的读取顺序。DX12 经快捷键分发和实际用户设置文件核对前台过滤、输入启用、Hunting 重复间隔、重复键与包含覆盖，以及未知条目确认清理。 |
| 逻辑短路 | DX11 与 DX12 的生产求值器共用 19 组子表达式和 4 组随机顺序用例。DX11 通过 WARP 资源查询计数验证短路，DX12 通过浮点转换异常标志观测变量读取，并覆盖开关、调试、帧分析、重载失败与重试。WARP 交换链验证真实 Present 和测试 Present 的按键条件及采样次数。 |
| 输入禁用范围 | DX11 输入注册表和 DX12 逐帧按键处理加载同一组多文件 INI，验证显式与递归包含的顺序、嵌套包含、命名空间、开关、循环、长按和重载。DX12 另通过 WARP 交换链验证手柄开关、禁用期间松手后的恢复，以及跨重载的旧输入采样。 |
| 前台窗口过滤 | 两端通过实际配置和 Win32 隐藏窗口验证同进程、完整标题、大小写、无前台窗口、重载和无效配置。测试提供前台句柄和进程身份。DX12 在普通及轻量帧检查后台期间的按键、手柄采样、Hunting 动作和已开始的标量过渡。 |
| 按键事件延时 | DX11 注册表分发与 DX12 逐帧按键处理读取同一份 INI，使用相同时间点检查短按取消、按下和释放临界值、释放期间重按、条件变化，以及循环前进、后退和备用键的独立计时。DX12 另在 WARP 交换链上验证长按期间重载、测试帧及手柄断开后的延时恢复。 |
| ShaderRegex 排除规则 | DX11 的 `dx11_upstream_regression --shader-regex-exclusions`，DX12 的 `dx12_runtime_audit`。后者读入 INI、调用运行时组匹配，并重新加载配置 |
| 数字字面量与运算符 | DX11 的 `dx11_upstream_regression --audit-item P-02`，DX12 的 `dx12_runtime_audit`。后者执行 `[Constants]` 并覆盖结合顺序、负零、最大长度和非法输入 |
| 算术、数值比较和条件 | 抽取前后的 DX11 分别运行 36 条表达式，检查运行时、静态求值和优化后的结果。DX12 执行同一组表达式，并通过 `[Constants]` 检查局部变量、条件和着色器常量。用例覆盖逐步舍入、小除数、正负零、无穷和 NaN。 |
| 位运算与移位 | 抽取前的 DX11 求值器、抽取后的 DX11 P-02 及 DX12 运行时执行相同的 24 组表达式，包括负数右移、移位数边界、非有限值和连续运算的 float32 舍入 |
| 一元数学函数 | 两端执行 `src/common/tests/IniUnaryMathCases.h` 中同一组用例。DX11 的 `dx11_upstream_regression` 同时检查静态求值和优化，DX12 的 `dx12_runtime_audit` 同时检查变量、嵌套调用和非法调用 |
| 有界随机数 | DX11 主回归覆盖极小边界、并发采样和换种。DX12 的 `dx12_runtime_audit` 检查 Constants、嵌套顺序、非法表达式、非有限边界、按帧换种、WARP 交换链的 Present 入口和采样次数 |
| 帧时间与帧号 | DX11 主回归覆盖真实时间表达式与 FPSCounter。DX12 回归验证平滑、零间隔、长帧、倒退时间戳、跨帧表达式快照和配置重载，并在 WARP 交换链上调用 Present、Present1 与 DXGI_PRESENT_TEST |
| 显式实例绘制 | DX11 的 `dx11_upstream_regression` 覆盖共用的参数分割入口。DX12 的 `dx12_runtime_audit` 从 INI 经静态计划和动态执行到原生绘制回调核对参数，包括负基顶点、零实例、越界和非法表达式 |
| 直接绘制参数 | DX12 的 `dx12_runtime_audit` 使用 WARP 图形 PSO、真实 INI 和绘制包装器，检查两类绘制、相同参数的连续调用、零计数、float32 舍入、负基顶点、重载和 post。DX11 主回归覆盖共享绘制参数在原后端的读取及匹配。 |
| 标量按键过渡 | DX11 F-193 和 DX12 WARP Present 使用相同的激活、长按和开关配置，逐帧核对执行次数、局部变量、嵌套 pre/post、覆盖前后的值及交错释放。DX12 另用固定时钟核对线性、余弦曲线及改向，并在实际 Present1 上验证测试帧、断开释放和配置重载。 |
| 按键循环 | DX11 的 F-193 和 DX12 的 WARP Present 使用同一组 9 份 INI，逐次核对 37 次前进或后退后的变量和命令执行结果，覆盖重复值、外部改值、空项、短列表、单档、边界、非法配置与重载。DX11 另验证原有定时过渡及 pre/post 回调。 |
| XInput 与多键状态 | DX11 和 DX12 的按钮解析与判定使用同一组手柄状态样本，覆盖所有数字按钮、端口、取反和扳机边界。DX12 运行时另验证交替触发、组合键、断开恢复、重连、重载撤销以及普通帧与轻量帧的按键处理。在 WARP 交换链上调用 Present 和 Present1，确认按键命令执行、断开后长按值恢复，DXGI_PRESENT_TEST 保留输入状态。实体手柄与游戏实测待进行。 |
| Hunting 快捷键 | DX12 运行时回归检查快速点按、配置速率、重载时长按、无效与禁用绑定、多个动作共用按键和单次采样。按键经实际动作消费入口选择 WARP 计算着色器，叠字显示所选 Hash，清除选择后计数保持。 |
| 用户设置重置 | DX12 运行时回归通过配置热键读取临时设置文件，覆盖长按、改绑、文件占用、重载中写入、配置缺失、切换设置路径和保护主配置。DX11 主回归覆盖键盘与手柄组合解析、无效组合和原有设置清空行为。 |
| 用户设置保留 | DX11 主回归验证原保存和清理行为。DX12 通过 F10 和退出保存入口验证禁用和重新启用 Mod、切换文件、读锁、替换失败和重试。写入、刷新或关闭失败时，回归逐字节核对旧文件。两端使用同一套未知项比较规则；DX12 另覆盖 ±0、NaN、只含未知项的文件、包含项加载失败、资源池声明、重新启用和 F10 提示。 |
| 命名空间与只读声明 | DX11 主回归覆盖原变量解析与非法声明。DX12 通过多个实际 INI、命令列表、Key 和 UTF-8 用户配置覆盖同名隔离、局部遮蔽、延后赋值、旧格式恢复和重载更换标志。 |
| 计算蒙皮派发参数 | DX12 的 `dx12_runtime_audit` 用 WARP 执行原始派发和替换派发，跨描述符页复用暂存槽，通过 UAV 回读核对着色器实际读取的缓冲值。另覆盖匹配失败、资源缺失、重复派发、零组数、重载，以及原生调用前后的变量值。 |
| 自动绘制数量 | DX11 的 `dx11_upstream_regression --audit-item F-155` 核对 WARP 上的偏移、步长和空绑定。DX12 的 `dx12_runtime_audit` 经命令列表包装器记录真实缓冲视图，在绘制回调处核对原绑定、替换绑定及失效后的数量和实例范围 |

以上脚本语义已通过本地回归，游戏内 Mod 的组合行为仍需目标环境复测。

## 2026-12-01 交接 · 第 107 轮（并行）

- 合入 `cd48940`。图形命令列表的 `store` 支持 PS、HS、DS、GS 的常量缓冲，与 VS、CS 共用已有的绑定追踪和标量读取。读取遵循根签名的阶段可见性，也支持根 CBV 和描述符表。
- WARP 用 VS、HS、DS、GS、PS 同时读取各自的 b0，并由 PS 写回五项。两种绑定方式、同槽覆盖、256 字节偏移和禁止像素阶段访问均有读回断言。分支 21 项 CTest 在同一二进制的较短路径通过，原路径既有 Present 用例曾读到零像素。实机 GPU_UPLOAD 路径待验证。

## 2026-12-01 交接 · 第 106 轮（并行）

- 合入 `de1c282`。无 Hash 的 `TextureOverride.match_format` 从底层资源读取格式，复用现有 DXGI 格式解析。与 DX11 实测一致，无法识别的格式名告警，同段的其他条件仍生效。
- 同一类型重建堆、堆地址复用、同槽描述符改写及第二个槽从空变为有效后，绘制、派发和间接路径均重新检查匹配结果。WARP 实测 typeless 纹理以 UNORM、UNORM_SRGB 视图绑定时仍命中，改为 UNORM 底层资源后两个查询均失配。
- 分支原生 22 项 CTest 通过，两项核心 WARP 另各重复五遍。独立 pre-skin 计算模板的描述符更新判定尚需核对，游戏实机待验证。

## 2026-12-01 交接 · 第 105 轮（并行）

- 合入 `9aab3cf`。独立与混合 `[Present]` 图形 CustomShader 只在实际提交的有效绘制上采纳 `preset`、`exclude_preset`。共用同一原始键盘采样以及原有的每帧额度，保持绘制先后。间接绘制的参数无效或实际工作量为零时跳过信号。
- 独立 WARP 原生用例及其 25 项全量 CTest 通过。有效非索引与索引绘制分别得到 7、9，错位、越界、错误 PSO 或零顶点/索引/实例均为零，修正后恢复。两块重叠像素最终都是后画的蓝色，调试层通过。普通游戏 ShaderOverride 中无 `scope=caller` 的独立 VS+PS 绘制另外实现。

### 第 100–103 轮合并验证

DX12 原生测试首跑 24/26，完整审计在原时限内复跑通过。稀疏绘制独立运行通过，3000 个物体中应替换的 8 个正确，错误替换 0，120 字节顶点数据完整。该项两次 CTest 达到 60 秒时限。DX11 首跑 15/18，三个失败项分别为全量回归、代理加载和映射重载，在原时限内重跑 3/3 通过。TIMING 包通过常规 MCP、HUD 和跨进程正则缓存三组测试，三份 DLL 与构建产物哈希相等，`d3d12.dll` 为 `8d636830d9cdb9d0fa954dd0cb9d6774e6fcde4b01a47d107bf1e3a4a4e55b9c`。VitePress 构建通过。

## 2026-12-01 交接 · 第 104 轮（并行）

- 合入 `ae505a5`。F8 捕获期间，`analyse_options` 能按绘制和派发选择六类资源绑定并用 `persist` 跨调用沿用。计算支持内联 pre/post，图形 post 可通过命名命令列表执行。已修正传统深度状态和 wrapper 查找引用的生命周期。
- 独立 Release 模式实际抓取九次，启用 D3D12 调试层再抓九次。IB/VB 数据、可写与只读 D32 深度图的角落和中心像素均按预期；部分 mip 状态不一致时记录跳过。跨线程释放 wrapper、超过八个屏障的异步收集及引用平衡通过专项回归。增强屏障纹理和用户选择缓冲导出格式另行实现。

## 2026-12-01 交接 · 第 103 轮（并行）

- 合入 `6f18520`。在游戏绘制与派发的命令列表中，`store` 可从空间 0 的 `vs-cb0..13` 和 `cs-cb0..13` 读取已确认上传缓冲中的 float32。按 DX11 从底层缓冲开头计算下标，支持根 CBV 和描述符表。空槽、无效身份、默认堆和可别名资源保留目标变量。
- WARP 调试层实读五个 GPU 输出 9、10、8、3、11。覆盖 256 字节偏移、视图窗口及底层边界、描述符重写、资源释放和复用、F10、Close 和 Reset。独立 DX12 原生测试 21/21、DX11 Store 三项及 VitePress 通过。物理设备的 GPU_UPLOAD、其他图形阶段的绑定读取待验证。

### 第 98、99 轮合并验证

合并时统一了资源属性表与第 97 轮的每帧额度类型。首次集成编译发现快照缺少额度字段，补齐后 DX12 的 24 项 CTest 全部通过，耗时 47.06 秒。TIMING 发布包的常规、HUD、跨进程 ShaderRegex 三项通过，三个发布 DLL 的 SHA-256 均与对应构建产物相等，`d3d12.dll` 为 `32f182e68f7240755f6cb84562cf53dfcfe51baf5b631657221498ccb4fba26a`。DX11 分项 17/18，完整回归在 60 秒时限内未结束，相同二进制和数据单独运行退出码为 0。文档构建通过，DX11 上游新增 0 条。游戏实机待验证。

## 2026-12-01 交接 · 第 102 轮（并行）

- 合入 `f3c6f28`。游戏 ShaderOverride 内的直接计算派发可在同一 DIRECT 命令列表写入非索引间接绘制参数。每次绘制保留自己的 16 字节参数快照。未提交的其他列表、缺少有效写入以及无效偏移不会提供参数。
- 隔离 WARP 实读两条 GPU 参数为 `{3,1,0,0}` 和 `{3,1,3,0}`。真实顶点缓冲画出红绿两块，F10 将第二条顶点数改为零后变为红黑，重播旧命令列表恢复红绿。专项和六项相邻测试及 VitePress 构建通过。GPU 写入的索引参数和跨队列数据仍待对齐。

## 2026-12-01 交接 · 第 101 轮（并行）

- 合入 `844a2fd`。DXIL 补丁缓存记录绑定原容器、规则、命名空间和实际加载的 DXC、验证器及 PCRE2 版本。读取时核对签名、管线接口和附带数据，同时保留旧版 DXBC 和 DXIL 纯匹配记录的读取方式。
- 七项 Release x64 原生测试和 VitePress 构建通过。两个独立进程共享同一缓存，第二个进程命中时文件时间戳保持不变，WARP 读出 53、索引 9。F10 加载非法改写后分别为 17 和 3，修正后复用原补丁。测试还覆盖截断、错误工具身份、损坏签名及变更的根签名和 PSV0。版本失配通过构造具有不同工具身份的记录验证。

## 2026-12-01 交接 · 第 100 轮（并行）

- 合入 `5d17d08`。`[Resource]` 的 `width`、`height`、`mips`、`array` 和每帧复制额度在同一次资源段解析中按 DX11 顺序求值，可引用本次 INI 的声明。首次加载和 F10 都使用当前声明集合。
- 通过 `dx12_runtime_audit --custom-compute-commands`，D3D12 调试层已启用。每次加载逐值核对九个随机样本。用真实 DDS、可写二维纹理及其数组验证声明、命名空间、文件回退和 GPU 写读。`mips` 控制 getter，文件沿用自身 mip 链，录制期间创建的可写纹理仍分配一级 mip。

## 2026-12-01 交接 · 第 99 轮（并行）

- 合入 `155cf3c`。绘制和派发命令列表可读命名资源的 `->format`。优先使用资源声明中的具体格式，再读已保存的缓冲布局或纹理视图格式。资源存在但格式未知时返回 −1，资源缺失或为 null 时返回 −2。
- 隔离 Release x64 在真实 WARP 上验证无类型 1D、2D 立方数组和 3D 纹理的 UINT、sRGB、SNORM 视图，格式表达式控制实际采样与类型化缓冲派发。覆盖同字节宽度的拷贝、空引用、声明优先、文件失效和 F10。完整审计、三项专项测试和 VitePress 构建通过，首次完整 CTest 曾达到 60 秒时限。
- 整合时保留第 97 轮共用的资源与着色器每帧额度。直接绑定槽的格式与游戏实机效果待验证。

### 第 91–97 轮合并验证

Release x64 DX12 全套 WARP、Present 专项和 DX11 全量回归的相同可执行文件分别单独运行，退出码均为 0。原时限下的 DX12 分项首跑 22/24，复跑 Present 通过，完整审计仍超过 60 秒。DX11 分项为 17/18，超时项为全量回归。TIMING 发布包通过常规 MCP、HUD 和跨进程 ShaderRegex 缓存验证。缓存第一次在已验证命中后等待进程退出时超过 10 秒，独立复跑通过。三个 DLL 的 SHA-256 均与对应构建产物相等，`d3d12.dll` 为 `638b75a5b85bc0a80cc1ad8a1f660c5d8b73c9e14ef0f860b9270cd677b22dde`。VitePress 构建通过，DX11 上游检查新增 0 条。七个合并提交已分别推送到 `main` 并核对，各自工作分支及工作树已清理。目标游戏实测待进行。

## 2026-12-01 交接 · 第 98 轮（并行）

- 合入 `c2412ca`。SM6 的 ShaderRegex `.Pattern.Replace` 使用与 F9 相同的 DXIL 文本，沿用共享 PCRE2 捕获替换，经 DXC 汇编、接口核对和外部验证器签名后创建 PSO。保留原容器的根签名和私有数据。命令与 `filter_index` 跟随各阶段实际绑定的着色器。
- 隔离 Release x64 的六项原生测试通过。WARP 从同一计算管线实读 17、53、17、53，覆盖原始着色器、成功改写、F10 加载非法改写及修正。另验证 VS 和 PS 同时改写时驱动创建成功、同组命令只执行一次。VitePress 构建通过。
- DXIL 改写结果当前按配置代次在内存复用。跨进程补丁缓存、DXIL 声明和临时寄存器改写及游戏实机验证仍待完成。

## 2026-12-01 交接 · 第 97 轮（并行）

命名资源可设置 `max_copies_per_frame` 限制每帧向该资源的赋值次数，命令列表可以按资源名执行 `reset_per_frame_limits`。与 CustomShader 的每帧执行次数共用配置代际和计数机制。达到限额时保留目标前值。单独的 `clear` 动作不消耗复制次数。[资源用法](../usage/dx12/resources.md)

独立分支的完整 WARP 审计及两项图形、计算专项通过。合入第 89 轮后，分支 `fbc4146` 又通过 `--custom-compute-commands` 与 D3D12 调试层。两次重放的读回均为 42、42、8、19，其中 19 来自清除写入的 3、首个被准许复制的 5，以及重置后可复制的 11。第二次未获准的覆盖没有改写前值。

## 2026-12-01 交接 · 第 96 轮（并行）

DX12 绘制和普通计算命令列表支持 `store = $变量, Resource名称, 下标`，从可确认内容仍有效的命名上传缓冲或其别名读取 float32，紧接的 INI 命令即可使用该值。与 DX11 共用底层缓冲绝对浮点索引和转换规则。实际已提升为 UAV 的数据、GPU 快照和录制期专用 GPU 缓冲仍需同步读回，这些情况保留原标量。[store 用法](../usage/dx12/command-lists.md)

分支 `4b933f8` 的 21 项 DX12 CTest 与 DX11 的 staging、缓存及结构化缓冲真实回归通过。同一组 WARP 命令先录两次绘制、一次派发，F10 后再录一次绘制，最后才提交四条列表。脚本读取 3.5、3.5、3.5、7.25，GPU 线程组计数依次为 3、3、3、7。正式 TIMING 代理的同类断言已接入。[代理回归](../scripts/test-dx12-mcp.py)

## 2026-12-01 交接 · 第 95 轮（并行）

绘制和派发可读取命名资源的 `->array` 和 `->mips`。显式整数优先，包括 0；省略或填 -1 时查询完整资源。立方体按面计数，3D 纹理的 array 为 -4。空资源与未声明名称沿用宽高 getter 的 DX11 规则。配置字段的一般静态表达式及直接读取绑定槽仍待处理。[资源属性](../usage/dx12/expressions.md)

分支 `8f52732` 经受限视图 WARP 回归验证真实 1D 数组 5 层、两个立方体 12 面以及 3D 体纹理。另覆盖录制资源与 UserReload 清空。最终原生全量直接运行和原 CTest 均通过，CTest 用时 58 秒。较早一次独立图形像素断言和一次 60 秒超时未在这两次最终全量验证中复现。文档新、旧锚点与 VitePress 构建通过。

## 2026-12-01 交接 · 第 94 轮（并行）

独立 [Present] 图形 CustomShader 可用 `drawinstancedindirect` 和 `drawindexedinstancedindirect`。DX12 从命名只读缓冲及其别名取 16 或 20 字节参数，接受可求值的字节偏移。参数不可用、索引窗口越界时跳过该条绘制。普通游戏图形替换和 GPU 写入的绘制参数待后续支持。[图形着色器用法](../usage/dx12/custom-shaders.md#present-间接绘制)

分支 `d71ef32` 的独立 WARP Present 回归读取到左红右绿，覆盖两种命令、非法偏移、短缓冲、空源、可写 UAV、宿主 IB 和越界索引。原队列被阻塞时执行 F10，已入队的绘制仍用旧参数，新配置的零实例绘制保持黑色。另四项图形及计算回归、VitePress 构建通过。[原生回归](../src/DirectX12/tests/runtime_audit.cpp)

## 2026-12-01 交接 · 第 93 轮（并行）

SM6 ShaderRegex 的 Pattern 可匹配与 F9 导出一致的 DXIL 反汇编文本。命中后进入绘制或派发命令列表，支持阶段、模型小版本、排除哈希和 F10。DXIL 磁盘缓存区分产生文本的 DXC 版本和提交信息。此轮的 SM6 文本匹配不执行 Replace、声明插入或临时寄存器编辑。混合组中合法的 SM4/SM5 规则仍照常执行。[兼容性说明](../usage/dx12/compatibility.md)

分支 `33a87e6` 的四项 Release CTest 通过。真实 DXC 编译 CS、VS 和 PS 后在 WARP 执行，验证派发 pre/post、图形两个阶段触发一次、排除与重载后命中及失配、磁盘缓存和未改写标记。跨 DXC 版本及实机游戏尚待验证。

## 2026-12-01 交接 · 第 92 轮（并行）

TextureOverride 可以用 `match_depth`、`match_array`、`match_mips` 匹配底层纹理。深度适用于 3D，数组层数适用于 1D 和 2D，mip 数适用于所有纹理。仅暴露少量层或 mip 的视图仍按完整资源匹配。创建时请求完整 mip 链，会从基础维度还原实际级数。[纹理覆盖用法](../usage/dx12/texture-overrides.md)

分支 `6b81074` 在集成第 89 轮代码后完成 WARP 验证，纹理尺寸、图形 SRV、计算命令三项均通过。对同一实际绘制，维持一层、一级 mip 的同一 2D 资源绑定，数组和 mip 条件均为 1 才命中，把其中一个改成 2 或为 2D 添加否定深度条件均使 `draw_has_override` 返回 0。另查验了 3D 深度、受限视图、重新绑定、resize 和离屏像素。[原生回归](../src/DirectX12/tests/texture_subresource_matching.inc)

## 2026-12-01 交接 · 第 91 轮

F8 / MCP 从真实 UPLOAD 顶点缓冲区抓帧时保留 GENERIC_READ。绑定记录未携带堆信息时，抓帧准备阶段在已保活的源缓冲上查询物理堆类型，避免发出 COMMON → COPY_SOURCE 屏障。默认堆和纹理仍按跟踪状态执行原有屏障。[抓帧准备](../src/DirectX12/Resources/Dump/DX12ResourceDumpPrepare.h) · [微软的 UPLOAD 堆状态要求](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_type)

在带调试层的原生 WARP 工作负载上，旧 TIMING DLL 与分支 `2a67c70` 的 VB 导出均为同一组三角形的 48 个字节。旧版报告一次状态不匹配，修复版为零。正式代理回归现在同时检查抓帧文件内容及抓帧期间的原生屏障错误。第 90 轮的主线代码还通过全部 22 项 DX12 原生 CTest，其中稀疏绘制场景用时 31.72 秒。[打包代理回归](../scripts/test-dx12-mcp.py)

## 2026-12-01 交接 · 第 90 轮

修复配置重载后首帧丢绘制。旧版实测在 GPU 上一批工作未结束时放弃新配置的 8 条顶点绘制记录，两侧像素保留旧蓝色；另一次连同 pre 与 post 一起丢失，读回全零。现在立即切换命名输入缓冲和图形 PSO 查找表，按设备保留旧对象至切换时已提交的 fence 值。后续提交不会延长旧对象寿命。IniParams 纹理、描述符堆、固定根签名和交换链视图可跨重载使用。即使着色器编译失败而整个录制被丢弃，下一次参数纹理上传仍从正确状态开始。[绘制执行器](../src/DirectX12/ModRuntime/DX12CommandListExecutor.cpp) · [设备资源](../src/DirectX12/ModRuntime/DX12CustomShaderDevice.h)

分支 `5a8ca71` 的定向 WARP 测试连续通过两次，完整 `dx12_runtime_audit` 在原 CTest 的 60 秒限时内以 44.06 秒通过。定向用例把旧绘制阻塞在未发信号的队列，在另一个交换链上录制坏着色器、重载修好的同名着色器并提交，再放行原队列。旧目标仍是蓝、白，新目标两个像素均为青色，调试层通过。旧索引缓冲的销毁回调仅在 GPU 完成后的空闲 Present 触发。[WARP 回归](../src/DirectX12/tests/runtime_audit.cpp)

第 87–89 轮合并代码的 TIMING 包通过完整 MCP、HUD 和 ShaderRegex 三种模式。DX12 DLL 的 SHA-256 为 `D8E7365E4882C3D0C05808DB36581142939E9E28C63AF011F305605E7207F8FF`。DX11 重新构建生产 DLL，F-195、F-195-EXCLUDE、F-195-CONCURRENCY、P-AUTO-TEX 与 P-TO-DRAW-GATE 五项通过。并行构建期间，DX11 全套首跑 16/18，代理冒烟在原限时下复测通过，聚合回归在原 CTest 60 秒处超时，随后使用同一二进制和 DLL 在隔离目录执行完整断言，退出码为 0。VitePress 构建通过。游戏内验证待进行。

## 2026-12-01 交接 · 第 89 轮（并行）

`clear` 可以按配置顺序清除命名的可写计算缓冲及其别名。与 DX11 共用浮点及整数清除值的解析，支持默认零、重复分量和高位。只读资源或不对齐的范围按失败路径处理。[使用方法](../usage/dx12/command-lists.md)

集成分支 `501f70a` 的六项 WARP 测试和 DX11 清除回归通过。真实代理将两组间接参数依次设为 (3,2,1) 和 (2,1,1)，两次派发后 GPU 计数为 8，原始游戏派发的 48 字节输出完整恢复。共享和录制专用的命名缓冲均已覆盖。重载后重放同一命令列表两次均得到 (42,42,8)。[生产入口回归](../scripts/test-dx12-mcp.py)

## 2026-12-01 交接 · 第 88 轮（并行）

命令列表可以用 `preset` 和 `exclude_preset` 控制预设。Key 与 Preset 复用 DX11 的激活、排除和同帧触发去重逻辑，下一次 Present 应用过渡和停用。CPU 回调运行无着色阶段的 CustomShader 时遵守同一代的每帧次数限制。实际组合 VS/PS 绘制体内的延迟预设信号仍待支持，可把信号写在调用该绘制的命令列表中。[预设用法](../usage/dx12/command-lists.md)

分支 `c50792c` 的 20 项 DX12 原生测试及文档构建通过，包含多次独立运行的 WARP 回归。打包代理用实际绘制及派发写出 INI 状态，检查预设生效、排除与阶段信号。DX11 与 DX12 共用的部分另由集成版 DX11 的 F-195、F-195-EXCLUDE、F-195-CONCURRENCY 复核。[打包代理回归](../scripts/test-dx12-mcp.py)

## 2026-12-01 交接 · 第 87 轮（并行）

绘制回调可通过 `draw_has_override` 判断所选 IB、VB、VS/PS/CS 纹理槽是否存在符合当前绘制条件的覆盖。多次读取和 post 读取共用本次绘制的结果。执行器在 F10 后继续使用录制时的配置快照。候选的 `filter_index = 0` 也能命中；空设置、无效设置、独立 Present 和派发按 DX11 的默认值返回 1。[使用方法](../usage/dx12/expressions.md)

分支 `d1e8c12` 通过三项 DX12 原生回归，含 WARP 像素读回、无候选、绘制条件、选槽与重载。DX11 生产 DLL 的 P-AUTO-TEX 和 P-TO-DRAW-GATE 两项回归通过。上一轮主线 `a4a1fb0` 的 22 项 DX12 原生测试、DX11 表达式回归、VitePress 构建以及 TIMING 包的完整 MCP、HUD 和 ShaderRegex 三组验证均通过。该 DLL 的 SHA-256 为 `0710C6FACDE0FE5331FAB25C574038DF59310108984A867B0264A4420895F298`。目标游戏尚待验证。

## 2026-12-01 交接 · 第 86 轮（并行）

绘制和计算命令列表可以读取命名资源的 `->width` 和 `->height`。声明显式覆盖的尺寸优先，包括 0。实际纹理使用完整资源尺寸，一维纹理高度为 1，普通缓冲返回 -4，已声明的空源返回 -2。引用未声明的资源时，在含随机取样的表达式执行前检查本次配置代际和命名空间。已缓存的同一个表达式在重载后重新绑定声明。[表达式用法](../usage/dx12/expressions.md)

旧包在真实绘制回调中将声明宽度 23 读成 0。分支 `448dec6` 经 WARP 普通派发验证 mip 受限的 4×4 纹理视图仍返回整资源尺寸，配置、重载、空资源和严格声明的随机样本数均已覆盖。独立分支四项 DX12 回归和 VitePress 构建通过，DX11 生产翻译单元以 Release C++17 编译通过。[原生测试](../src/DirectX12/tests/runtime_audit.cpp) · [共享资源返回值](../src/common/ResourcePropertyResult.h)

## 2026-12-01 交接 · 第 85 轮（并行）

独立 CustomShader 可用 `dispatchindirect = ResourceArgs, 字节偏移` 从命名缓冲区读取三个线程组数。游戏绘制和普通计算派发触发的独立 CS 共用实现，支持静态上传缓冲、本次录制的 GPU 输出及其快照。偏移须对齐，源缓冲必须覆盖 12 字节。录制成功后，实际 GPU 执行仍取决于提交时有效的计数器和参数。[用户用法](../usage/dx12/shaders.md)

旧版 TIMING 代理用直接派发读回 13、14、15，相同着色器换成间接派发后全部为零。分支 `201ab50` 的四项原生回归通过。两个独立 CS 入口均回读 42，两次重放得到相同结果。用例还覆盖间接偏移超界、不对齐、空源、零组、F10 后提交，以及提交时才确定的 UAV 计数器。普通游戏 CS 上直接执行该命令、间接绘制和重放游戏原有 ExecuteIndirect 仍待实现。[原生回归](../src/DirectX12/tests/named_indirect_dispatch.inc) · [打包代理回归](../scripts/test-dx12-mcp.py)

第 82–85 轮合并到 `ccd0334` 后，从主工作树重编了 DX12、DX11 和 TIMING 包。DX12 CTest 22/22 通过，额外的 pre-skin 派发也通过 D3D12 调试层检查。DX11 首次 17/18，全量宿主触及 60 秒上限，同一项目按原时限单独重跑用时 43.01 秒，通过。打包代理的新间接派发回归读到了 13、14、15。第一次运行全流程在 F9 导出后等待状态回复超时，同一 DLL 完整复跑通过，HUD 和跨进程 ShaderRegex 缓存也通过。VitePress 构建通过。三个 DLL 打包前后的 SHA-256 一致，`d3d12.dll` 为 `F7003769F6024D1B97A29AE1AF96B59E3DF824D02D8FB14C3E4A690941AAE083`。验证日志在 `build/r82-85-*`，分支测试日志保存在 `build/parity-branch-evidence/`。

打包宿主失败日志还记录了一个早于本组提交的状态屏障诊断。代码指定的旧状态为 COMMON，调试层观察到 GENERIC_READ。第 80 轮基线日志也有相同诊断。该资源身份和触发命令仍待定位。[打包宿主](../src/DirectX12/tests/mcp_live.cpp)

## 2026-12-01 交接 · 第 84 轮（并行）

`checktextureoverride` 可按纹理的 `match_width` 和 `match_height` 匹配，无须预先取得内容哈希。比较、字段乘除和整数截断与 DX11 复用同一解析和数值逻辑。尺寸可结合绘制条件，调整主交换链大小会使已有查询缓存失效。段中同时提供哈希时，保留已有的精确哈希语义。无哈希规则中的未知匹配项、非法绘制条件和不支持的 usage 会阻止该规则命中。[用户用法](../usage/dx12/texture-overrides.md)

分支 `3e8013c` 的 WARP 测试在同一条命令列表上检查尺寸未命中、命中和再次未命中，并对替换像素做 GPU 回读。已有精确哈希的静态描述符替换同样覆盖。DX12 该分支构建的 20 个审计分项全部通过。DX11 的全量回归、两项纹理回归以及四项专项均通过。全量宿主曾在并行编译期间达到 60 秒上限，按原时限单独复跑通过。上游检查 `9c6b40d5` 新增 0 项。游戏内窗口与纹理缩放仍待复测。[共享匹配器](../src/common/FuzzyNumericMatch.h) · [原生用例](../src/DirectX12/tests/runtime_audit.cpp)

## 2026-12-01 交接 · 第 83 轮（并行）

含 `random()` 的非逻辑二元表达式按 Windows x64 版 DX11 的求值顺序执行。先读取右侧操作数，再使用原运算符和 float32 规则组合结果。表达式计划保存源文本位置，各次求值读取当前变量和资源。带逻辑运算的嵌套表达式继续遵守已有短路规则。[用户用法](../usage/dx12/expressions.md)

分支 `5fd52b5` 在旧版上复现固定种子下 `random(1) - random(1)` 的差异。DX11 和 DX12 对照了 17 类用例的结果位模式和取样次数，包括严格声明、重复调用及资源回调重入。最终两个原生目标构建成功，表达式和早期配置三个 CTest 通过。完整 DX12 WARP 审核在并行构建期间单独运行 64.1 秒并通过，CTest 的 60 秒包装曾超时。DX11 同二进制在独立测试目录运行全量断言通过。本轮覆盖表达式显式含随机调用的场景。[共享用例](../src/common/tests/IniEagerRandomCases.h)

## 2026-12-01 交接 · 第 82 轮（并行）

CustomShader 的 `max_executions_per_frame` 和 `reset_per_frame_limits` 已接入游戏绘制、普通计算派发和独立 Present。配置代际内同名着色器共享计数。一次调用中的 pre 和 post 合计扣一次，执行失败也消耗本次额度。命名空间中的无限额着色器会遮蔽全局同名着色器。重载创建新计数，旧快照继续使用原有计数。绘制覆盖在 post 阶段可以通过 `post run` 调用带 reset 的命令列表。[用户用法](../usage/dx12/command-lists.md)

分支提交 `b126074` 的 Release 回归通过完整运行时审计、自定义计算、顺序 SRV 三个 CTest 和独立的 `--preskin-dispatch`。WARP 交换链覆盖真实 Present 换帧、同帧重载和跨入口计数。并发测试让八个线程竞争同一着色器的两次额度。资源复制次数限制仍待实现，游戏环境待实测。[回归入口](../src/DirectX12/tests/runtime_audit.cpp)

## 2026-12-01 交接 · 第 81 轮

基线 `39d213c`。DX11 的资源命令会先处理字面量 `null`，对其他来源则在取得指针后判断 `unless_null`。本轮将已有的后缀解析和这个赋值规则接到 DX12 计算 SRV。空名称、缺失文件及失败的缓冲复制不会覆盖槽中的已有绑定。槽尚未显式赋值时，独立 CS 和游戏派发继续读取原游戏输入。有效的文件纹理、缓冲或本次录制已产生的资源仍按赋值位置选用，字面量 `null unless_null` 会解绑描述符表槽。打包测试还发现带前缀的 `ref null` 原会被补成资源段名 `ResourceNull`，现在普通命令和 TextureOverride 共用同一个来源名称解析入口。[DX11 资源命令](../src/DirectX11/CommandList.cpp#L13931) · [用户用法](../usage/dx12/shaders.md)

打包代理的回归从独立 CS 同时读取四个输入，覆盖游戏继承的渐变纹理、嵌套命令中保留的黑图、保留的白图和显式清空的槽。第 80 轮 DLL 的四项结果均为 0。普通游戏 CS 另测可选的根缓冲区 SRV 与表纹理组合，并用同名文件作为失败缓冲快照的后备声明，检查该文件不会重新占用槽。绘制命令中的独立 CS 还使用录制期二维纹理与数组作为可选输入。[打包代理回归](../scripts/test-dx12-mcp.py) · [原生回归](../src/DirectX12/tests/runtime_audit.cpp)

最终 Release 的 DX12 原生回归通过 20/20。DX11 的 17 项 CTest 中 16 项通过，全量回归进程两次触及 CTest 的 60 秒上限。将同一 EXE、DLL 和 PNG 放进独立目录，以项目的 `--fixture-isolated` 入口运行后，全量断言通过，退出码为 0。日志见 `build/r81-final-ctest.log`、`build/r81-dx11.log`、`build/r81-dx11-retry.log` 及 `build/r81-dx11-private.log`。

TIMING 包的 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存回归和 VitePress 文档构建通过。独立 CS 四个槽的 GPU 读回依次为 `207、65280、65535、0`，随后游戏派发恢复原有 48 字节。三个 DLL 的打包 SHA-256 与对应构建产物一致，`d3d12.dll` 为 `95D38204E25040085A19863B58A52C566CE9D3C6739B9991779FC8118FBD5FC8`。记录见 `build/r81-final-{package,proxy,hud,regex}.log` 和 `build/r81-docs.log`。游戏实机复测、计算纹理的命名复制与跨队列状态仍待完成。

## 2026-12-01 交接 · 第 80 轮

基线 `0298b94`。DX11 在计算槽赋值时将实际 SRV 交给 `CSSetShaderResources`。DX12 的独立 CS 与游戏派发替换现在也在执行 `cs-tN = Resource名称` 的那一行保存文件或图形捕获纹理的视图。之后改写或清空名称，已绑定槽继续持有原资源、格式、分量映射和 mip／数组范围。两条路径共享已有的纹理捕获、子资源状态检查和录制引用保留机制。DX11 源码无改动。[DX11 计算槽绑定](../src/DirectX11/CommandList.cpp#L11378) · [计算纹理用法](../usage/dx12/shaders.md)

打包代理在第 79 轮 DLL 上先绑定白图、空引用、黑图，再清空来源名称，三个槽的 alpha 都读到 0。本轮在同一位置同时采样红色和 alpha，按 `R | (A << 8)` 编码，分别读到 `0xffff`、`0x0000`、`0xff00`。紧随其后的原游戏派发逐字节恢复 48 字节预期输出。普通游戏 CS 另测白图绑定后改黑、黑图绑定后改白，以及读取前一帧从图形槽捕获的纹理。[打包代理用例](../scripts/test-dx12-mcp.py)

游戏派发读取捕获纹理时按视图覆盖的子资源转换状态，派发后恢复。对有 UAV 能力的游戏纹理，复制描述符表之前检查继承的 UAV，复制后确认所检查的描述符没有被改写。原生 WARP 通过真实着色器覆盖、游戏派发和 GPU 回读，分别检查状态未知、UAV 覆盖同一 mip、覆盖不同 mip 和空 UAV。独立 CS 用例在派发前清空两个槽共用的命名来源，验证不同录制之间的视图选择、子资源状态、F10 后提交及重放。[原生用例](../src/DirectX12/tests/runtime_audit.cpp) · [计算资源绑定](../src/DirectX12/ModRuntime/DX12CustomCompute.cpp)

最终的完整 DX12 CTest 通过 20/20，DX11 隔离回归通过 17/17。WARP 在未知状态与 UAV 重叠时回读 0，在 UAV 仅写另一个 mip 或为空时回读 `0x0d0c0b0a`。最终 TIMING 包的 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存及用户文档构建均通过，缺失 DDS 的游戏派发使用了原始绑定。三个 DLL 的打包与构建 SHA-256 一致，`d3d12.dll` 为 `AD957008CD1D4F322380BEFF03F38372713F46A12DB5CDA2DE46F2E9991D7204`。本地日志为 `build/r80-baseline.log`、`build/r80-final-{audit-build,ctest,package,proxy,hud,regex}.log`、`build/r80-{dx11,docs}.log`。

下一轮优先核对 `cs-tN = ResourceOptional unless_null`。现有 INI 解析仅为 PS／VS 的 SRV 槽识别此后缀。计算侧需要覆盖已有显式绑定与继承游戏槽、普通空源与字面量 null、嵌套命令及后续派发。纹理资源池、录制期 RWTexture 的命名复制、增强屏障、跨队列状态和游戏实机验证仍待完成。按既有七域评分，整体估计仍约 55%。

## 2026-12-01 交接 · 第 79 轮

基线 `e31d05b`。DX11 在目标为自定义资源、没有显式指定方式时选择完整复制。本轮把该规则接到 DX12 已有的纹理复制路径。绘制覆盖中的 `ResourceB = ps-t3`、`ResourceB = ResourceA` 和显式 `copy` 都能保存独立像素。对文件纹理和从图形槽取得的纹理，`ref ResourceA` 保留赋值当时的资源与 SRV，允许源名称稍后改绑或清空。普通空源遇到 `unless_null` 时保留目标，显式 `null` 清空目标。[DX11 默认复制规则](../src/DirectX11/CommandList.cpp#L9654) · [用户示例](../usage/dx12/resources.md#保存纹理副本)

独立 Present 在执行像素纹理槽赋值时取得视图。此后的清空或改绑只影响后续赋值，已录制的叠加绘制持有纹理到队列 fence 完成。原生 WARP 通过交换链 Present 的 pre/post 各画两次，读取实际像素和 alpha，区分黑色文件纹理与空槽，并验证可选赋值保留当前槽。仅有图形复制的配置还验证了先从 VS 槽取引用、再通过名称复制，无需独立计算着色器触发状态记录。[Present 实现](../src/DirectX12/ModRuntime/DX12PresentCommandLists.cpp) · [WARP 回归](../src/DirectX12/tests/runtime_audit.cpp)

打包代理在第 78 轮 DLL 上新增的五项采样全部为 0。本轮实测为 `(207, 207, 239, 0, 0)`，前两项是修改前的副本，第三项引用看到修改后的像素，末两项为空。文件纹理用例读回 `(128, 55, 0, 0)`，包含线性图和 sRGB 图、空资源上的可选赋值、未声明的可选源和显式清空。两项用例都逐字节核对了随后原游戏派发的 48 字节。[打包代理回归](../scripts/test-dx12-mcp.py)

完整 DX12 CTest 通过 20/20。DX11 首轮出现一项超时和一项 MCP 多目标响应读取失败。编译和其他测试结束后，保持相同配置单独运行全部 17 项并通过。打包 TIMING 代理通过 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存，VitePress 构建通过。三个发布目录 DLL 的 SHA-256 与实际构建产物一致，`d3d12.dll` 为 `0ABB78F1FBA7D2021435328E37C90E72D9D1444FCD10DAD5244FCF43E6855A78`。本地记录见 `build/r79-{baseline,audit-build,ctest,package,proxy,hud,regex,dx11,dx11-isolated,docs}.log`。

下一轮优先核对计算槽的赋值顺序。独立 CS 和原游戏派发替换使用的 `DX12ComputeResourceRef` 缓存名称，应通过“先绑定纹理、再改写名称、最后派发”的 GPU 回读确定各自所见的视图。录制期 RWTexture 的命名复制、纹理资源池、增强屏障与跨队列状态、原游戏绘制与显式绘制的顺序仍在差距清单内。七个功能域按既有标准为 16/28 分，整体估计约完成 55%，目标游戏与硬件显卡复测待进行。

## 2026-12-01 交接 · 第 78 轮

基线 `a5aa5cc`。图形命令列表中的 `ResourceB = copy ps-tN` 和 `copy vs-tN` 按 DX11 普通纹理复制规则取得整个资源，建立独立存储和全范围 SRV。像素格式取自当前视图，分量映射重置为默认值。显式 `ref` 继续保留原视图的范围和映射。原游戏槽、命令链中已改绑的槽及已被 Mod 文件替换的描述符，共用现有槽解析；空槽支持 `unless_null`。[DX11 复制执行](../src/DirectX11/CommandList.cpp) · [DX12 纹理复制](../src/DirectX12/ModRuntime/DX12GraphicsTextureCopy.cpp) · [使用示例](../usage/dx12/resources.md#保存纹理副本)

游戏纹理由当前直接命令列表上已知的传统屏障状态决定能否复制。复制先检查全部 mip、数组层及格式平面，只转换需要的子资源，复制后恢复。已录制列表持有源和目标分配，可在名称被覆盖或 F10 后提交和重放。Mod 文件和副本的稳定读取状态同时允许 SRV 和复制源访问。仅有图形复制时也需要记录绑定和纹理屏障，无需配置自定义 CS。活动原生 render pass、未知状态及未完成的分离屏障会跳过本次复制。增强屏障及跨队列状态推导仍待实现。

打包代理基线在游戏纹理坐标 (3,0) 上执行显式复制后，独立 CS 读到 0，预期为 207。本轮在同一游戏绘制上同时执行 `copy` 和 `ref`，下一帧先把该像素写成 239 再派发。GPU 回读依次为 207 和 239，随后原游戏派发的 48 字节也与预期一致。用实际复制过的描述符绑定线性和 sRGB 文件纹理时，副本分别读到 128 和 55。[集成测试](../scripts/test-dx12-mcp.py)

原生 WARP 测试从三层 mip、三个数组切片的游戏纹理取一个带通道重映射的局部 SRV。复制后游戏改写全部子资源，再用独立 CS 分别采样副本和引用。副本从完整范围和默认映射读出 `0x05040201`，引用从原视图读出 `0x4e4d4b4a`。同一命令列表在 F10 后再次提交，副本仍读出原值。用例还检查活动原生 render pass 中保持旧目标、同一资源存在多种原始状态、源视图外存在未完成的分离屏障、仅配置图形复制时的 VS 入口，以及从已改绑的 VS 槽再次复制。[WARP 回归](../src/DirectX12/tests/runtime_audit.cpp)

完整 DX12 CTest 通过 20/20，DX11 CTest 通过 17/17。打包 TIMING 代理通过 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存，VitePress 构建通过。三个打包 DLL 的 SHA-256 与实际构建产物相同，`d3d12.dll` 为 `59A27CF18064148CCA5266812083E68116C6614B42439EE70C25CB952E0B260C`。复现和验证日志见 `build/r78-{baseline,texture,final-texture,verified-audit,final-package,final-proxy,final-hud,final-regex,ctest,dx11,docs}.log`。本轮未修改 DX11 源码。

下一轮继续核对 DX11 命名纹理间的 `ResourceB = copy ResourceA`、默认复制语法和清空命名资源的行为。DX11 在目标为自定义资源且未指定方式时默认执行完整复制，应覆盖 `ResourceB = ps-t3`。涉及物理顺序的显式绘制、增强屏障和跨队列同步仍需独立验证。当前每次成功复制都会分配独立资源，尚未实现 DX11 的纹理复制资源池。七个功能域等权估计仍约完成 55%，目标游戏及硬件复测待进行。

## 2026-12-01 交接 · 第 77 轮

基线 `ec606ae`。对照 DX11 `ResourceCopyOperation::RunWithBinding` 对 `EMPTY` 的处理，以及普通源为空时对 `UNLESS_NULL` 的判断，DX12 的 PS/VS 纹理描述符表现在支持显式解绑。常规路径从游戏视图取得类型，缺少描述符跟踪时可从当前着色器声明取得类型。绘制镜像和直接绘制共用按设备、维度、格式及结构步长缓存的空 SRV。缓存随配置重载清理，已录制的绘制保留自己的描述符。创建空描述符复用独立计算路径的视图布局。[DX11 复制执行](../src/DirectX11/CommandList.cpp) · [DX12 空视图](../src/DirectX12/ModRuntime/DX12NullGraphicsSrv.cpp)

从显式空槽捕获可覆盖文件或旧引用，独立 CS 按消费槽的声明读取零。源是空命名资源时，`unless_null` 保留目标原值。显式 `null` 解绑后，可用先前保存的原图名称恢复。实机游戏复测待进行。根描述符形式的缓冲区 SRV 尚未接入这条解绑路径。七个功能域估计完成约 55%，剩余约 45%。[用户用法](../usage/dx12/resources.md#捕获当前纹理)

原生 WARP 回归验证了三个入口。PS 在显式绘制中读到透明黑，随后的原游戏绘制读到最后绑定的线性绿色（G=128）。VS 从游戏创建的空 Texture2DArray 捕获到同一名称，F10 后重放已录制的命令列表，独立 CS 读到零。关闭描述符跟踪和镜像时，同一保留堆在 28 帧执行 224 次直接绘制，合计写入两个 Mod 描述符，所有目标和未命中对象的像素均符合预期。[原生回归](../src/DirectX12/tests/runtime_audit.cpp) · [直接绘制回归](../src/DirectX12/tests/sparse_draw_scene.inc)

打包代理按纹理 Hash 命中顶层覆盖。基线 DLL 的七个采样值为 `(255,128,55,255,55,255,255)`。本轮的显式空槽和带 `unless_null` 的显式空槽均得到 `(255,128,55,0,55,255,0)`，用保存的游戏视图恢复时得到 `(255,128,55,255,255,255,255)`，三种情况下原游戏派发的 48 字节均与期望相同。[打包代理回归](../scripts/test-dx12-mcp.py)

完整 DX12 CTest 通过 20/20，DX11 CTest 通过 17/17。打包 TIMING DLL 通过 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存测试，VitePress 构建通过。三个打包 DLL 的 SHA-256 均与构建产物一致，`d3d12.dll` 为 `1A03AC14797BFBA0081923F73531CF1B9FFF1629F2E364E4996D437522BF4767`。日志位于 `build/r77-{baseline,final-build,verified-package,ctest,dx11,proxy,hud,regex,docs}.log`。本轮未修改 DX11 源码。

后续优先处理 `ResourceB = copy ps-tN` 的纹理内容快照，区分引用和独立副本。应覆盖复制后游戏改写源资源、子资源屏障恢复及命令列表重放。原游戏绘制与 Mod 显式绘制的前后顺序、增强屏障和跨队列状态也仍待对齐。

## 2026-12-01 交接 · 第 76 轮

基线 `12a0404`。`[TextureOverride]` 顶层和分支内的 `ps-tN`、`vs-tN` 现共用命名命令列表的解析、资源解析及执行路径。已移除按槽折叠的两份配置表和对应的编译计划。可编译的命令仍按序写入计划，包含捕获或动态控制流的列表由运行时逐条执行。每次显式绘制保留当时的视图，未跳过的游戏绘制使用最终绑定。旧的 `this` 描述符写入时替换及 IB、VB 的加载期判断继续独立工作。[执行器](../src/DirectX12/ModRuntime/DX12CommandListExecutor.h) · [绘制回放](../src/DirectX12/Hooks/DX12IaReplacement.h)

打包 TIMING 代理通过真实 ShaderOverride 的 `checktextureoverride = ps-t3` 进入纹理覆盖，按游戏上传的纹理 Hash `c1d31cff` 命中。下一帧的独立 CS 依次采样改绑前、嵌套列表内、第二次改绑后和恢复后的四个视图。第 75 轮 DLL 全部读出 255，本轮读出 `(255, 128, 55, 255)`。用保存的原图名称恢复和按现有 DX12 规则清除改绑，两组都逐字节核对了随后游戏派发的 48 字节。[打包代理回归](../scripts/test-dx12-mcp.py)

原生 WARP 用例注入已知纹理 Hash，以生产绘制准备和回放入口执行 INI，绘制回调把四次调用定位到不同像素。三次显式绘制得到游戏红色、sRGB 绿色（G=55）、游戏红色，原游戏绘制得到最后绑定的线性绿色（G=128）。另在 PS 和 VS 分别声明 t3 的根签名上，从绘制前阶段进入顶层 VS 改绑，嵌套捕获在重载后重放读到 `0x0d0c0b0a`。两项独立回归均通过 D3D12 调试层检查。用例核对每次绘制所见的视图，重叠像素的绘制先后另行验证。[原生回归](../src/DirectX12/tests/runtime_audit.cpp)

完整 DX12 CTest 通过 20/20，DX11 CTest 通过 17/17。打包代理 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 构建通过。三个打包 DLL 的 SHA-256 均与构建产物一致，`d3d12.dll` 为 `AE0760211F8726FE8A954955E49769854E3050203FD90031B7E0DCB4C6648998`。两套构建首次并发链接时以退出码 `1073807364` 中止，分开链接后完成。日志见 `build/r76-{baseline,ordered,custom-compute,verified-build,verified-package,live-final,hud,regex,ctest,dx11,docs}.log`。DX11 源码无修改。

下一轮优先对齐显式空槽。DX11 的 `ResourceCopyOperation::RunWithBinding` 遇到 `EMPTY` 时发布空视图，现有 DX12 的 `ps-tN = null` 会撤销本次槽替换，重新露出游戏绑定。恢复原图应使用跨后端写法，先把原槽保存到命名资源，再显式绑定回去。还需验证空槽捕获覆盖旧名称、`unless_null`、占位空 SRV 的维度、图形与独立 CS 的读取结果及游戏绑定恢复。其后的资源工作包括 `ResourceB = copy ps-tN` 的内容快照。当前 DX12 回放会先提交原游戏绘制，再提交显式绘制，仍需对齐 DX11 的绘制前后阶段。增强屏障、跨队列状态及硬件游戏复测尚待进行。七个功能域约完成 55%，剩余约 45%。[DX11 复制执行](../src/DirectX11/CommandList.cpp) · [用法](../usage/dx12/resources.md#捕获当前纹理)

## 2026-12-01 交接 · 第 75 轮

基线 `39edb71`。绘制命令链中的 `ResourceB = ref ps-tN` 和 `ref vs-tN` 读取该位置已生效的纹理赋值。后续改写源名称、嵌套调用、覆盖目标别名都保留先前选定的资源与 SRV。清除本次槽替换后，从游戏当前的描述符表读取原视图。普通图形槽、静态描述符替换及直接绘制使用同一种不可变视图，包含实际资源、CPU 描述符堆、完整视图描述和游戏分配代际。文件与命名捕获在驻留表加锁时取得引用。独立派发继续复用上一轮的子资源状态转换。[命令执行](../src/DirectX12/ModRuntime/DX12CommandListExecutor.h) · [资源用法](../usage/dx12/resources.md#捕获当前纹理)

带捕获副作用的命令每次执行。命令内合成的槽匹配结果只用于本次求值，供物理绘制使用的镜像表按视图身份复用。命令分配器保留已录制绘制引用的实际纹理。DX11 源码无修改。

原生 WARP 回归在相同的寄存器编号上分别绑定 PS 与 VS 视图。嵌套命令改写源名称、再尝试缺失的可选赋值后，独立 CS 仍从 VS 捕获结果读到 `0x0d0c0b0a`。清除替换后读到游戏槽的 `0x04030201`，再重放旧列表恢复前一个值。直接绘制回归关闭描述符跟踪，从嵌套列表捕获顶点调色板再改绑到原槽。每帧 3,000 个物体的完整场景录得 280 次直接调用、1 次 Mod 描述符写入，GPU 顶点采样的 120 字节全部匹配。计算命令、顺序图形槽、计算蒙皮和直接绘制四项独立运行均通过 D3D12 调试层检查，DX12 CTest 为 20/20。[原生回归](../src/DirectX12/tests/runtime_audit.cpp) · [直接绘制回归](../src/DirectX12/tests/sparse_draw_scene.inc)

打包 TIMING DLL 的 MCP 回归由 ShaderOverride 进入命名命令列表。在绑定线性 DDS 后切换源别名，再从嵌套列表覆盖已有的目标别名，最后清除 PS 槽替换并保存游戏原图。下一次独立 CS 同时采样两个资源。基线 DLL 读出 `(0, 0)`，本轮读出 `(128, 255)`，随后的游戏派发与预期 48 字节逐字节一致。三个打包 DLL 的 SHA-256 与各自构建输出一致，`d3d12.dll` 为 `BF67424F1EAB49EE9A509153C88FFC08BA45CF581964C21F9727B683FC52640B`。[打包代理回归](../scripts/test-dx12-mcp.py)

DX11 完整 CTest 通过 17/17。打包代理 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存及 VitePress 构建均通过。验证日志在 `build/r75-baseline.log`、`build/r75-verified-*.log`、`build/r75-{live-final,hud,regex,dx11,docs-final}.log`。硬件 GPU 和目标游戏尚未复测。

下一轮先处理 `[TextureOverride]` 顶层无条件 `ps-tN` / `vs-tN` 赋值与捕获的穿插顺序。解析器当前把这些赋值折叠到按槽索引的静态表，再由执行器在命令动作之后应用。需要同时验证赋值前后捕获、同槽多次改绑、嵌套调用和原游戏绘制。其后处理 `ResourceB = copy ps-tN` 的纹理内容快照，覆盖游戏改写源纹理、复制所需的子资源状态和已录制列表重放。增强屏障、跨队列初始状态和硬件游戏复测仍在差距清单内。七个功能域暂估完成约 55%，剩余约 45%。

## 2026-12-01 交接 · 第 74 轮

基线 `db9db1e`。图形槽的 `ref` 捕获现在从实际绑定的描述符槽取得纹理和视图。写入时已被 TextureOverride 替换的 SRV 沿用该物理视图的资源、CPU 描述符堆和格式，描述符复制与 F10 后继续使用原槽也遵循这一规则。普通游戏纹理仍按分配代际取得引用。现有的两级槽查询、静态替换视图、文件上传同步、命令列表保留机制以及 INI 解析均沿用原实现。[捕获实现](../src/DirectX12/ModRuntime/DX12LoadedResources.cpp) · [Mod 用法](../usage/dx12/resources.md#捕获当前纹理)

替换来源也可以是另一个已捕获的游戏资源。写入静态描述符时保存该物理资源的分配代际，再次捕获时根据最终视图重新计算子资源范围。独立 CS 据此检查和恢复实际被读取的纹理状态。文件上传产生的纹理由上传队列同步，不依赖游戏原图在当前列表上的屏障。用于 Hunting 和 TextureOverride 匹配的逻辑资源标识仍取自游戏。

WARP 原生回归为隔离样例提供了逻辑纹理的 Hash，随后由真实 INI、DDS 加载器、设备包装器和 GPU 执行。旧 sRGB 视图先复制到 CPU 堆，F10 换文件后再复制到可见堆并捕获。旧列表读出 `0x37373737`，直接写入的新线性视图读出 `0xa0a0a0a0`。另将原图替换为此前捕获的游戏纹理，验证未观察到源纹理状态时跳过，补齐源纹理状态后读出 `0x04030201`。删除 DDS、清除描述符、重载配置并清理延迟引用后，重放旧列表仍取得原值。[原生回归](../src/DirectX12/tests/runtime_audit.cpp)

打包 TIMING DLL 的 MCP 回归使用工作负载实际上传的渐变纹理，按原图 Hash `c1d31cff` 匹配。在图形 SRV 先后经过 `CopyDescriptors` 和 `CopyDescriptorsSimple` 后从 PS 捕获，由下一帧的独立 CS 读取。第 73 轮 DLL 在新增线性 DDS 用例读回原图 255。本轮分别读回线性 DDS 的 128、sRGB DDS 的 55，移除覆盖并重写描述符后回到原图的 255。三次均逐字节验证了随后游戏派发的 48 字节输出。[打包代理回归](../scripts/test-dx12-mcp.py)

最终 DX12 CTest 通过 20/20。独立计算、计算蒙皮均通过 D3D12 调试层检查。TIMING 包 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 构建通过。三个打包 DLL 的 SHA-256 均与构建输出一致，`d3d12.dll` 为 `79EA1ED82C5EC328EF0B00AB9C610024735F2335F15CD93871BF38BC2A69D715`。日志见 `build/r74-{baseline,verified-build,verified-native-final,verified-preskin,verified-ctest,package,live-final,hud,regex,docs}.log`。

DX11 源码无修改。完整 CTest 首跑时 `dx11_upstream_regression` 达到 60 秒上限。单独复跑整套，保持原超时与断言，17/17 通过，其中该项耗时 38.91 秒。两次结果分别见 `build/r74-dx11.log` 和 `build/r74-dx11-verified.log`。

下一轮优先处理同一条绘制命令链内先执行 `ps-tN = ResourceA`，再执行 `ResourceB = ref ps-tN` 的顺序语义。该路径暂存待应用的绘制替换，与本轮验证的描述符写入时替换属于不同入口。应分别验证直接绘制、嵌套 CommandList、失效与恢复，再由独立 CS 读取 B。七个功能域整体仍估约完成 55%，剩余约 45%，硬件 GPU 与目标游戏复测待进行。

## 2026-12-01 交接 · 第 73 轮

基线 `5954132`。独立 CustomShader 可以用 `cs-tN = Resource名称` 读取先前从 `ps-tM` 或 `vs-tM` 保存的游戏纹理。图形捕获沿用现有命令解析和引用赋值入口，按分配代际取得活动资源，保留 SRV 的格式、分量映射、mip、数组切片和采样数。重新捕获成功后替换该名称的引用，已录制的派发继续持有原资源及描述符。DX11 后端无修改。[Mod 用法](../usage/dx12/resources.md#捕获当前纹理) · [计算绑定](../src/DirectX12/ModRuntime/DX12CustomCompute.cpp)

当前命令列表按资源分配代际和子资源记录传统屏障。派发前检查整个视图，只转换需要切换的子资源，派发后恢复各自的原状态。多个槽引用同一子资源时共用一对屏障。缺少任何子资源状态、处于 COMMON 或未结束的 split、或队列不支持所需转换时跳过本次派发。Reset、配置代际变化、别名屏障和增强屏障使先前记录失效。只有同时配置图形捕获和独立 CS 时才启用纹理状态记录。[状态记录](../src/DirectX12/Core/CommandState/DX12CommandListRuntime.cpp) · [视图范围与屏障](../src/DirectX12/ModRuntime/DX12CapturedTexture.cpp)

WARP 在三层 mip、三个数组切片的纹理中选择四个子资源，分别从不同的游戏状态读取。两个 CS 槽引用同一视图。旧 DIRECT 列表读回 `0x0d0c0b0a`，更换颜色分量映射后录制的 COMPUTE 列表读回 `0x04030201`。F10 和延迟回收后，首次提交和旧列表重放均保留录制时的视图。另覆盖未观察到转换、未完成的 split，以及第二个列表只确认了四个子资源中的三个。打包代理通过 PS 哈希覆盖从游戏 `t3` 捕获默认 SRV，在下一帧用独立 CS 的 `t8` 读取像素值 207，并逐字节核对游戏后续派发的原输出。[原生回归](../src/DirectX12/tests/runtime_audit.cpp) · [打包代理回归](../scripts/test-dx12-mcp.py)

最终构建的 DX12 CTest 通过 20/20，DX11 CTest 通过 17/17。独立 CS 和计算蒙皮均通过 D3D12 调试层检查。范围计算另用生产函数核对立方体数组剩余面与 mip、第二平面、默认多重采样数组、体纹理及越界拒绝。TIMING 包 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存回归和 VitePress 构建通过。三份打包 DLL 的 SHA-256 与构建输出逐一相同，`d3d12.dll` 为 `48B48646F6181664BC9CEB79D0E9FEBA25EBEA24404D627AE3A514A960BED4B6`。日志见 `build/r73-{verify-build,verify-package,native-final,preskin,ctest,dx11,live-final,hud,regex,docs}.log`。

整体按七个功能域仍估约完成 55%，剩余约 45%。下一轮优先核对游戏 SRV 在描述符写入时已被 Mod 的 DDS 替换的情形。当前命名捕获读取跟踪器中的游戏逻辑资源，而物理槽可能已指向替换图。可用两个不同的像素值覆盖原图、替换图，以及描述符复制后的捕获。跨列表初始状态、增强屏障状态推导和目标游戏硬件验证也仍待处理。

## 2026-12-01 交接 · 第 72 轮

基线 `a91d8f9`。文件纹理支持资源段的 `color_space = sRGB` 和 `Linear`，未识别值进入重载告警并采用自动判断。DDS 默认取文件格式，两种显式模式复用 DX11 DirectXTK 的格式映射。WIC 使用两端共享的首帧元数据判断，处理 PNG 的 sRGB 和 gAMA，以及其他容器的 Windows 颜色空间属性。DX12 解码仍输出单层、直通 Alpha 的 RGBA8。[文件资源](../usage/dx12/resources.md) · [WIC 元数据](../3rdparty/DirectXTK/Src/WICColorSpace.h)

`[System] force_detect_color_space` 使用早期配置布尔表达式，按 DX11 的顺序在输入设置前求值。启用后，DX12 从本次解码所用的同一份字节检查首个 IDAT 前的 sRGB 标记。DX11 仍按文件偏移读取，两端共用块边界、长度和渲染意图检查，以及加载线程的 COM 初始化与释放逻辑。[PNG 块检查](../src/common/PngSrgbChunk.h) · [COM 生命周期](../src/common/ComScope.h)

文件上传在同一配置代际中选定格式并创建纹理和 SRV。绘制和按哈希替换保留该格式，同时使用兼容的游戏 mip 和切片范围。游戏 CS 的纹理 SRV 可以绑定同格式族的线性或 sRGB 视图，UAV 和缓冲区沿用原有格式检查。[绘制视图](../src/DirectX12/ModRuntime/DX12DrawTextureSrvViewUtils.h) · [计算绑定](../src/DirectX12/ModRuntime/DX12CustomCompute.cpp)

原生 WARP 在图形绘制中从线性游戏槽读取 sRGB 文件的中灰，8 位颜色目标回读 55。独立 CS 先录制线性红，再录制 sRGB 绿。删除 DDS、清空配置并经过回收期后，按旧、新、旧顺序提交，回读 `0x80000080`、`0x80003700`、`0x80000080`。三个结果的 Alpha 都是 128。按哈希创建的静态数组视图也核对了物理资源与描述符的 sRGB 格式。DX12 CTest 20/20，独立 CS 和计算蒙皮均通过 D3D12 调试层检查。[原生回归](../src/DirectX12/tests/runtime_audit.cpp)

TIMING 包经真实 INI、着色器及 UAV 回读覆盖线性与 sRGB DDS、BGRA、BC1、无 sRGB 配对的整数格式、BMP、两种 EXIF ColorSpace 的 JPEG，以及带 sRGB、带两种 gAMA 或无标记的 PNG。开启和关闭 PNG 扫描时分别验证资源覆盖、无效枚举回退和 Alpha。游戏 CS 从同一张 DDS 读出不同的分支结果。首次 MCP 全流程曾在查询捕获状态时超时，记录时上传围栏已完成，设备未报告移除。随后两次完整运行通过。首次超时根因尚未确认。[打包代理回归](../scripts/test-dx12-mcp.py)

DX11 完整 CTest 最终 17/17，耗时 81.96 秒，包含 PNG 块边界、颜色配置、WIC 加载和 COM 生命周期回归。此前总回归和 overlay 子进程曾达到等待上限；复跑使用原有超时和断言。DX11 上游新增 0 项。VitePress、TIMING 包 Hunting HUD 和跨进程 ShaderRegex 缓存回归通过。三个打包 DLL 的 SHA-256 均与构建输出一致，`d3d12.dll` 为 `A81E0F54C089EB27456B074ABD3DFF2C1DBA22FD5359A9C8259C7583BCC9FF97`。构建使用 `scripts/build-cmake.ps1 -Configuration Release -Platform x64 -ReleaseTiming -ReleasePackage`。日志位于 `build/r72-{final-build,final-package,native,preskin,ctest,dx11-verified,final-live,hud,regex,docs,upstream}.log`，首次 MCP 超时日志为 `build/r72-live.log`。

整体沿用七个功能域的估算，约完成 55%，剩余约 45%。下一轮优先处理独立 CS 读取命名捕获的游戏纹理。现有文件输入由加载器控制上传与状态，捕获输入另需核对游戏视图子资源、派发时的可读状态、状态恢复和重录前的所有权。硬件 GPU 与目标游戏的显示效果和重载验证仍待进行。

## 2026-12-01 交接 · 第 71 轮

基线 `25deff1`。独立 CustomShader 的 `cs-tN = Resource名称` 可以绑定 Mod 自带的 DDS，也可使用现有的 WIC 加载入口读取普通二维图像。通过反射核对寄存器的视图维度和返回数值类型。资源别名在命令赋值时解析，有界数组的寄存器可分别赋值。计算命令复用已有文件驻留、私有上传队列和提交前的 GPU 等待。CPU 描述符与资源在同一把锁下取得引用，录制分配器持有独立派发使用的堆和纹理。[计算绑定](../src/DirectX12/ModRuntime/DX12CustomCompute.cpp) · [Mod 用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

DDS 加载复用了本仓库 DX11 所用的 DirectXTK 文件头读取、旧格式映射、行距计算和类型转换。DX12 处理 D3D12 设备限制、视图和上传足迹，覆盖一维和二维纹理及数组、三维纹理、立方体和立方体数组。上传包含全部 mip，并按每一层的实际行距复制压缩块和深度切片。无效尺寸、残缺的立方体、越界的 mip 数、截断像素或设备不支持的单平面采样格式会拒绝加载。[DDS 布局](../src/DirectX12/ModRuntime/DX12DdsLayout.cpp)

原生 WARP 先把旧 DDS 录入直接命令列表，再把同名的新 DDS 录入计算命令列表。删除文件、F10 清空配置并经过资源回收期后，依次提交旧、新、旧三次，GPU 分别读回红、绿、红。两次独立派发的输入和输出全部显式命名。原生独立 CS 与计算蒙皮回归均通过调试层检查。[跨重载原生回归](../src/DirectX12/tests/runtime_audit.cpp)

打包 DLL 经 INI 和 HLSL 同时绑定七种纹理视图，并用应用读回核对 Mod 和后续游戏派发的 96 字节。数组第二项、立方体的负 Z 面、第二个立方体的负 Y 面和体纹理深度切片均读取各自的值。覆盖旧式完整和缺面的立方体、BC1 的三个 mip、WIC BMP、同名文件重载、数值类型不匹配、维度不匹配、截断和缺失文件。[打包代理回归](../scripts/test-dx12-mcp.py)

DX12 CTest 20/20、DX11 CTest 17/17、VitePress 构建通过。TIMING 包通过启用调试层的 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存回归。三个 DLL 的 SHA-256 与构建输出一致，`d3d12.dll` 为 `F0421EC76F289B4F2E8AADD3B8E0CBA1CF1B9B7D095A114C4D4FB45A0E766B13`。DX11 上游新增 0 项。验证日志在 `build/r71-{verified-build,verified-package,native,preskin,ctest,dx11,final-live,hud,regex,docs,upstream}.log`。

下一轮处理文件资源的 `color_space`。DX11 对 DDS 和 WIC 分别处理强制 sRGB 与强制线性，WIC 的默认行为另外考虑文件元数据和配置。在 DX12 使用中灰像素验证 GPU 取样的线性值，同时核对文件资源重载和旧命令列表重放。命名游戏纹理捕获的通用状态转换、多平面文件视图、硬件 GPU 和目标游戏复测仍待处理。

## 2026-12-01 交接 · 第 70 轮

基线 `9f9afee`。DX11 的独立 CS 沿用游戏绑定的采样器，INI 的 `sampler =` 通过 `PSSetSamplers` 应用于像素阶段。DX12 复用现有的独立 CS 编译、绑定解析、命令列表状态恢复和提交前刷新机制，按独立 CS 的反射信息解析游戏空间 0 的 `sN`。静态与描述符表中的采样器可以出现在同一个有界数组中。游戏根签名没有声明普通槽时，使用 DX11 的默认线性过滤和 clamp 寻址。[DX11 命令实现](../src/DirectX11/CommandList.cpp) · [Mod 用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

采样器描述与游戏描述符的复制一同追踪，支持在开启 Mod 前创建的槽。代理在私有采样器堆中保留录制时的静态描述，对易变槽在提交前更新。关闭命令列表后才设置的易变槽仍可使用。提交时类型不兼容或描述缺失会令本次独立派发执行零次，游戏命令继续执行。私有堆随录制的分配器保活，允许 F10 后重新提交。[采样器实现](../src/DirectX12/ModRuntime/DX12ComputeSamplers.cpp) · [D3D12 描述符规则](https://microsoft.github.io/DirectX-Specs/d3d/ResourceBinding.html)

原生 WARP 在关闭命令列表并重载配置后才首次写入易变采样器。同一条命令列表先执行独立 CS，再执行游戏 CS。把普通过滤器换为比较过滤器后，Mod 的输出保留上一次结果，游戏读到了刚更新的输入。换回普通过滤器，两个着色器均读到新值。测试使用 SM 5.1 动态索引的有界采样器数组。[原生回归](../src/DirectX12/tests/runtime_audit.cpp)

打包 TIMING DLL 在渐变纹理上读回四个红色通道值。静态 wrap、表中 clamp、默认线性过滤和游戏点过滤分别得到 255、15、247、239。在 Close 后将表中 clamp 换为边框取样，第二个值变为 64。测试同时覆盖静态及易变比较采样器、比较函数的两种结果、普通与比较类型不符、关闭抓帧时从应用直接回读连续两次派发的 96 字节。[代理回归](../scripts/test-dx12-mcp.py)

DX12 CTest 20/20，DX11 CTest 17/17。独立 CS 和计算蒙皮的原生回归均通过调试层检查。TIMING 包通过 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存回归。另用普通 Release 审计 DLL 运行 MCP 全流程时，采样用例通过，后续停滞监控用例读取日志失败。该构建的 `DX12_RELEASE_TIMING` 为 OFF。VitePress 构建通过，打包的三个 DLL 与构建输出的 SHA-256 均一致，TIMING `d3d12.dll` 为 `14B607A1B5309369983C3CDFCD9A24A988BA3A900F80FAB1BC35F45F9D3BA2EE`。验证日志在 `build/r70-*.log`。

下一轮优先处理独立 CS 通过 `cs-tN = Resource名称` 直接读取 DDS 文件。当前独立 CS 的显式纹理绑定检查同次运行中写过的纹理，游戏 CS 的槽替换已有 DDS 驻留入口可复用。仍待验证的环境包括硬件 GPU、目标游戏，以及新设备接口的扩展采样器标志。按页首七个功能域等权粗估，整体约完成 55%，剩余约 45%。

## 2026-12-01 交接 · 第 69 轮

基线 `a5f4c2d`。独立 CustomShader 可从游戏计算描述符表继承带计数器的 UAV。`Append`、`Consume`、`IncrementCounter`、`DecrementCounter` 都访问游戏保存在 GPU 上的计数值。DX11 的 CustomShader 切换 CS 时保留游戏 UAV，重绑槽时传入保留计数的初始值。DX12 继续复用现有命令解析和资源绑定逻辑，后端按游戏描述符重建数据视图及计数器关联。[DX11 命令实现](../src/DirectX11/CommandList.cpp) · [Mod 用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 描述符复制同时保留数据和计数器的分配代次。私有视图持有原生资源，沿用数据的起始元素、步长、元素数和计数器的字节偏移。多个 UAV 可使用同一缓冲区中不同的 4 字节计数值。使用同一计数地址的两个计数输出会触发冲突检查。普通 RW 声明继续只使用数据视图。
- 静态计数器缺失时拒绝录制该派发。易变计数器可在 Close 后首次设置或更换，代理在每次提交时更新私有描述符。仅对这类派发使用间接命令计数，有效时执行一次，缺失或冲突时执行零次，其他游戏命令照常执行。已录制的命令在 F10 后仍可重放。[D3D12 计数器约束](https://learn.microsoft.com/en-us/windows/win32/direct3d12/uav-counters)
- 本仓库 DX11 创建命名缓冲区 UAV 时仍将 append/counter 创建标志列作待办。DX12 当前的命名 Mod 资源只提供数据 UAV，需要计数器的着色器应继承游戏描述符表中的槽。根 UAV 本身无法携带计数器。[D3D12 根描述符](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-descriptors-directly-in-the-root-signature)

原生 WARP 在 F10 后重放同一命令列表七次，每次核对 52 字节的数据和计数值。有效时 Mod 消费到 30，追加 130，随后游戏追加 777，追加计数从 1 变为 3。更换计数器资源或选用同一分配内的另一偏移时，Mod 改为消费 20。易变槽缺失计数器或改指已被占用的计数位置时，只有游戏追加，计数变为 2。用例也覆盖计数器与数据位于同一分配、游戏通过显式递减读到 Mod 的递增结果，以及经暂存描述符复制后保留计数器分配代次。[原生 GPU 回归](../src/DirectX12/tests/inherited_compute_counters.inc)

TIMING DLL 经 Mod 配置验证静态计数器追加和递减。易变槽在 Close 后只更换计数器偏移时，同样的追加值 `(69, 70)` 从第 24 字节移到第 16 字节。关闭实时抓帧后，应用直接核对 96 字节的 Mod 和游戏输出，分别验证了有效计数器和提交前移除计数器的情形。[打包代理回归](../scripts/test-dx12-mcp.py)

最终 DX12 CTest 20/20、DX11 CTest 17/17。DX11 首次与全量编译并行时，`dx11_upstream_regression` 超过 60 秒时限，全套按原时限重跑后通过。独立计算和蒙皮原生 WARP 回归均检查了调试层。TIMING 包通过 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存回归，三个打包 DLL 的 SHA-256 均与构建输出一致，`d3d12.dll` 为 `A654518C7F851BE4504D00FCED436855FDDC68AABBD7D471B47D877DCDBB7B0D`。VitePress 构建通过，DX11 上游新增 0 项。详见 `build/r69-verified-{package,native,preskin,ctest,live,hud,regex}.log` 和 `build/r69-{hashes,dx11,final-dx11,docs,upstream}.log`。

下一轮优先处理独立 CS 的采样器，核对游戏静态采样器与采样器描述符表，从 Mod 内实际取样验证寻址、过滤和切回游戏后的结果。无界数组及需要复制但无法确认状态的根缓冲区仍待处理。目标游戏和硬件 GPU 待实测。

## 2026-12-01 交接 · 第 68 轮

基线 `02770ab`。独立 CustomShader 在省略 `cs-uN` 时可以继承游戏的根 UAV。普通 `RWStructuredBuffer<T>` 和 `RWByteAddressBuffer` 从游戏设置的 GPU 地址开始读写，只公开到分配末尾的完整元素。有界着色器数组的各元素可以分别对应游戏的不同根参数。显式 Mod 资源与 `null` 继续优先。[用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 根 SRV/UAV 共用原生分配查找、反射步长、元素范围计算以及 GPU 复制逻辑。起点能用表描述符表示时直接使用游戏资源。根 UAV 的起点无法直接表示时，每次执行都先从游戏资源复制完整元素，派发后把同一范围写回并恢复 UAV 状态。根地址、录制代次或必要的 UAV 转换记录缺失时跳过独立派发。
- 冲突判定使用原始游戏分配。即使某个根 UAV 在临时缓冲区上执行，别的输出也不能写同一游戏缓冲区。易变输入在提交前改指该根输出时读零，根输出仍可写入。DX11 生产代码沿用原样。

原生 WARP 在配置重载后连续提交同一命令列表六次，每次更换上传数据。两个 72 字节缓冲区分别从第 16、48 字节起绑定为 12 字节结构。独立 CS 看到 4、2 个完整元素，测试逐字核对原数据、写入值和前后相邻字。恢复的游戏 CS 通过原根地址读到第一个 Mod 写入并据此更新下一个元素。另覆盖未绑定、只剩 8 字节、缺少复制所需状态、两个根输出冲突、根输出与表输出冲突，以及提交前重新绑定易变输入。[原生 GPU 回归](../src/DirectX12/tests/inherited_compute_uavs.inc)

TIMING DLL 经真实 Mod 配置继承 48 字节缓冲区内偏移 16 的根 UAV。原始缓冲区报告 32 个可见字节，12 字节结构报告元素数 2、步长 12。关闭抓帧后，应用直接读回两次派发的 96 字节，前半段在第 28 字节起得到 `(2, 12, 69)`，后半段得到游戏原输出。命名覆盖测试将 Mod 写出的 `(3, 5, 7, 11)` 交给后续游戏派发读取。还覆盖了显式清空、类型不匹配、根地址缺失、根与表指向同一缓冲区。[打包代理回归](../scripts/test-dx12-mcp.py)

DX12 CTest 20/20、DX11 CTest 17/17、独立计算和计算蒙皮的 WARP 调试层回归、TIMING 包 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存与 VitePress 构建通过。三个打包 DLL 与构建输出的 SHA-256 均一致，`d3d12.dll` 为 `98F7BF2BE70E41D3ACB047D2673175B7B09A4F46B2F4372B6F53356546F894A5`。DX11 上游新增 0 项。详见 `build/r68-{package,hashes,native,preskin,ctest,dx11,docs,upstream}.log` 和 `build/r68-final-{live,hud,regex}.log`。

下一轮优先接独立 CS 继承游戏描述符表中的 UAV 计数器，检查数据和计数器的实际资源、偏移、提交时变更以及派发后的计数。采样器、无界数组和未知状态下需要改起点的根缓冲区仍待处理。目标游戏和硬件 GPU 待实测。

## 2026-12-01 交接 · 第 67 轮

基线 `06bf2bb`。独立 CustomShader 现在沿用游戏计算描述符表里省略赋值的 `uN`，与 DX11 切换 CS 时保留已绑定 UAV 的用法一致。继续使用现有命令解析、显式资源解析、根签名映射和命令列表恢复。DX12 按反射匹配普通类型化、结构化、原始缓冲区及纹理输出，静态视图保留录制时的原生资源，易变输出按每次提交时的游戏槽赋值。[用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 地址复用检查和描述符复制使用原生资源代次。普通 RW 声明只访问数据，私有视图保留数据资源的完整视图范围。带计数器的游戏视图供普通 RW 声明使用时，游戏计数器留在原视图中。需要 Append、Consume 或显式增减计数器的着色器尚待实现。[D3D12 UAV 计数器](https://learn.microsoft.com/en-us/windows/win32/direct3d12/uav-counters)
- 独立派发前后添加 UAV 屏障。静态目标使用指向该资源的屏障，可能在提交时更换的目标使用全局 UAV 屏障。录制时检查已绑定的读写资源冲突，提交时先刷新易变输入，再检查每个输出，即使输出描述符本身没有变化也会重新核对。[D3D12 资源屏障](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12)
- 显式 `cs-uN = null` 会丢弃该槽的写入，其他着色器操作仍执行。旧版把显式清空当作缺失资源，导致整次独立派发失败。配置要控制整次派发时可以用 `if` 条件包住 `dispatch`。

原生 WARP 使用 SM5.1 的两个 UAV 数组元素、一个易变输入和二维数组纹理。关闭命令列表后触发配置重载，同一录制连续提交五次。第二个输出先写入 25，改指输入缓冲区时丢弃写入，只更换输入后即在原先冲突的位置写入 25，显式空视图和恢复有效槽也分别通过。首个输出始终为 15，恢复后的游戏 CS 从原槽读回 15 并写入 31，纹理切片 1 的 mip 1 为 35。录制时的重复写入和读写冲突均使独立派发失败。[原生 GPU 用例](../src/DirectX12/tests/inherited_compute_uavs.inc)

TIMING 包经 Mod 配置触发独立派发，类型化 UAV 写出 `43, 44, 45`。关闭命令列表后重绑槽，写入位置随之从第 4 字节移到第 28 字节。关闭实时抓帧后，测试直接从应用读回 96 字节，同时核对独立派发写入新位置以及随后游戏派发的原始输出。原始缓冲区回报 16 字节，带游戏计数器的结构化视图经普通 RW 声明回报 2 个元素、步长 8。还核对了命名覆盖、显式空槽、两个输出冲突，以及清空其中一个槽后另一个仍能写入。[代理回归](../scripts/test-dx12-mcp.py)

最终 DX12 CTest 20/20、DX11 CTest 17/17 通过。独立计算和计算蒙皮原生回归均启用 D3D12 调试层。TIMING 包通过 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存回归。三个打包 DLL 的 SHA-256 均与构建输出一致，`d3d12.dll` 为 `A4AB733229ADD23E83DC3154B03D6B212130CF50A46CD4734D8B8AF2CF803964`。VitePress 构建通过，DX11 上游检查新增 0 项。验证日志见 `build/r67-final-{package,native,preskin,ctest}.log` 和 `build/r67-{live,hud,regex,dx11,hashes,docs,upstream}.log`。

下一轮接游戏根 UAV 的原生地址、非零偏移、写入范围和后续游戏访问。有冲突的纹理暂按整个资源判断。计数器着色器、采样器和无界着色器数组仍待推进。目标游戏和硬件 GPU 待实测。

## 2026-12-01 交接 · 第 66 轮

基线 `2ee3d82`。本仓库 DX11 的 `RunCustomShaderCommand::run` 切换 CS 时，省略的资源槽沿用调用方绑定。DX12 的独立 CustomShader 现可从游戏计算根签名的 `tN` 继承结构化或原始缓冲区，沿用已有命令解析、显式资源优先级和派发后的游戏状态恢复。[用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出) · [D3D12 根描述符适用类型](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-descriptors-directly-in-the-root-signature)

- 按录制位置和配置代次读取游戏最后绑定的地址，并持有对应的原生分配。私有 SRV 从该地址起，只公开到缓冲区末尾的完整元素。有界数组逐项组成描述符表。纹理和需要类型转换的 `Buffer<T>` 无法从根 SRV 继承。
- 起点能用 `FirstElement` 表达时直接使用源资源。否则复用 GPU 缓冲区复制及状态恢复逻辑，上传堆可直接复制，默认堆须有本次录制中观察到的可读状态。源数据在每次重放时读取。若缺少地址、无法取得分配、与输出 UAV 冲突或无法恢复必要的复制状态，独立派发跳过。
- 总体进度按页首 7 个功能域等权估算，当前约完成 55%，剩余约 45%，估算范围为完成 50%–60%。粗估采用 0–4 档。0 表示尚未接入，1 表示基础入口可用，2 表示主要路径可用且仍缺成组功能，3 表示多数路径已覆盖，4 表示对照项已验收。按表中顺序分别给 3、3、2、3、1、2、2，共 16/28 分，约 57%，按 5 个百分点取整为 55%。各档为工程判断，工作量会随资源生命周期和状态验证而变化。该数值用于安排开发顺序，目标游戏和硬件验证另行记录。

原生 WARP 的 SM5.1 用例把同一有界数组的两个元素分别接到游戏根地址。一个从 768 字节缓冲区的第 16 字节开始读取 12 字节结构，可见 62 个完整元素。另一个从缓冲区起点读取。独立 CS 还从第 32 字节读取原始缓冲区。F10 后重放读回 `(137,157,177,201)`。修改上传缓冲区后，同一录制读回 `(140,160,180,207)`，其后游戏派发读回 `(1,2,3,7)`。用例另检查缺少根地址、与输出冲突、默认堆复制状态未知、末尾只剩 6 字节。[原生 GPU 回归](../src/DirectX12/tests/runtime_audit.cpp)

TIMING 包的 WARP 代理回归分别让 `ByteAddressBuffer` 和 `StructuredBuffer<uint>` 继承同一根地址、显式赋值或显式清空，每组逐字节核对 48 字节输出。48 字节默认堆缓冲区从第 16 字节起继承为 `uint3` 时，回读的元素数为 2、步长为 12。另在关闭实时抓帧后经过至少三次 Present，核对普通游戏派发成功执行这段独立 CS。`Buffer<uint>` 和缺失根地址的失败用例均保持输出全零。[代理回归](../scripts/test-dx12-mcp.py)

最终构建通过 DX12 CTest 20/20 和 DX11 CTest 17/17。独立计算和计算蒙皮原生用例均检查了 D3D12 调试层。TIMING 包通过 MCP 全流程、Hunting HUD 和跨进程 ShaderRegex 缓存回归，三个 DLL 的 SHA-256 均与构建输出一致，`d3d12.dll` 为 `7100A07E7ED14EE1D71DED175AF74C82478A2DD2040A9E640837F6418F3FE013`。VitePress 构建通过。DX11 上游检查新增 0 项。详见 `build/r66-{final-package,hashes,native,preskin,ctest,dx11,live,hud,regex,docs,upstream}.log`。目标游戏和硬件 GPU 待实测。

下一轮优先处理独立 CS 继承游戏 UAV，先覆盖有界表的缓冲区写入、显式覆盖、同一资源读写冲突与原调用恢复。根 UAV、采样器和无界数组仍待推进。

## 2026-12-01 交接 · 第 65 轮

基线 `07b9fcd`。独立计算着色器继承游戏 SRV 时可以读取静态 `TextureOverride` 在描述符写入时选定的 DDS。纹理匹配、Hunting 和历史查询继续使用原游戏资源，独立派发按真实替换视图检查格式、维度和 UAV 冲突。DDS 的默认颜色分量映射与 DX11 的资源加载行为一致。[用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 已写出的视图及其副本各自保留实际 DDS。F10 后新写的描述符使用新配置，旧录制仍可读取先前的纹理。解码和上传在私有记录中完成，发布时核对配置代次和当前资源。相同物理视图共用一个 CPU 描述符，缓存键只读取对应视图类型的有效字段。
- 游戏请求的切片必须存在于替换资源，mip 数量限制在实际范围内。二维数组使用自身的字段记录起始切片和层数。已过期的视图在最后一个活动描述符释放后回收，历史快照只保存诊断使用的逻辑字段。[D3D12 二维数组视图](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_tex2d_array_srv)
- 普通游戏描述符和替换图都可能比加载它们的配置活得更久。早期实现曾在进程退出时向已析构的队列归还纹理，原生审计以 `0xC0000005` 结束。现有活动描述符各自持有物理视图，卸载后仍被引用的视图留到 Present 检查，在描述符跟踪锁外释放。崩溃栈见 `build/r65-stack.log`。
- 打包时还复现了 Windows 批处理漏报负错误码。原脚本在链接失败后复制了另两个 DLL 并返回成功。修复后，隔离测试让 CMake 替身分别返回 `-1` 和 `1`，并在返回零时省略一个必需 DLL。三种失败均保留原包。提供齐全的三个文件后，脚本才成功复制。见 `build/r65-verified-package-guards.log`。

原生 WARP 用例显式提供测试纹理哈希，经真实的描述符写入、两种复制 API、配置重载和旧加载记录回收，在同一条已关闭的命令列表上依次读取红、蓝、红、蓝，随后验证旧视图释放。替换图没有切片 1 时读回原游戏视图 `(119,121,123,129)`。TIMING 代理用例由真实上传的 16×8 游戏纹理产生哈希 `c1d31cff`，按根签名 1.1 的静态 SRV 读取两份 DDS，每次核对 48 字节。灰度 153 的每组为 `(233,236,239,242)`，灰度 204 的每组为 `(284,287,290,293)`。原生用例验证易变槽的重放，代理用例验证静态槽录制和显式清空。

最终构建通过 DX12 CTest 20/20、DX11 CTest 17/17，原生独立计算及计算蒙皮通过 D3D12 调试层检查。TIMING 包通过 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存，VitePress 构建通过。DX11 上游 `9c6b40d5` 新增 0 项。三个打包 DLL 的 SHA-256 与构建输出逐个匹配，`d3d12.dll` 为 `243A7CA3D957CC92ED1FDEA04250B5B49BF71EFBA482119AA5F7F0D482F2127C`。日志见 `build/r65-release-{build,package,native,preskin,live,hud,regex,ctest,hashes}.log`、`build/r65-dx11.log`、`build/r65-docs.log` 和 `build/r65-upstream.log`。

下一轮从独立 CS 的游戏根 SRV 接手，核对原始地址、非零偏移、结构化步长和原始字节缓冲区，继续处理游戏 UAV、采样器和无界数组。目标游戏与硬件 GPU 待实测。

## 2026-12-01 交接 · 第 64 轮

基线 `843e259`。独立计算 CustomShader 可以从游戏计算根签名的 `space0` 描述符表继承未显式赋值的 SRV。沿用 CBV 的根表定位、私有描述符页和提交时刷新路径。读取游戏 SRV 的 CPU 镜像，保留原视图的格式、元素窗口、分量映射、mip 和切片。有界数组的每个元素单独选择来源。[用法](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- DX11 的 `RunCustomShaderCommand::run` 通过 `CSSetShader` 切换计算着色器，游戏的资源槽继续有效。DX12 切换根签名后需要重新绑定，用现有命令解析和 CBV 根表定位实现同一行为。显式 `cs-tN = null` 现在会保留清空标记。`cs-uN = null` 仍清除输出，缺少必需输出时跳过派发。
- 静态描述符保留录制时的资源。易变槽按提交检查版本，仅在视图变化时更新。资源地址和创建代次必须同时匹配，录制时的 SRV/UAV 别名会阻止派发，提交前才发生的冲突只令该槽读零。读取同一命名缓冲区的 CBV 和继承 SRV 可以共用临时可读状态。
- TIMING 包通过真实代理入口派发。旧 DLL 的新增测试读回 48 字节全零。新版用例同时读取有偏移的类型化缓冲区、结构化缓冲区、原始字节缓冲区和默认二维纹理视图，得到 `(335,338,341,344)`，每组重复三次。另核对显式空槽、显式文件资源、提交前复制新视图、静态空描述符和错误类型的易变描述符。见 `build/r64-before.log` 和 `scripts/test-dx12-mcp.py`。
- 原生 WARP 使用 SM5.1 结构化缓冲区数组，加上只读取 mip 1、切片 1 且交换红蓝分量的纹理视图。关闭命令列表后重载配置，先回读 `(137,157,177,201)`，换为空或与输出冲突的视图后均为 `(117,117,117,121)`，换为有效视图后为 `(119,121,123,129)`。四次重放中游戏着色器均读回 `(1,2,3,4)`。见 `src/DirectX12/tests/runtime_audit.cpp` 中的 `TestInheritedSrvArray`。

DX12 CTest 20/20，原生独立计算与计算蒙皮均通过 D3D12 调试层检查。TIMING 包的 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 构建通过。DX11 首次整组测试有一个代理子进程超时，完整重跑 17/17 通过，其中代理冒烟测试耗时 4.48 秒。DX11 上游 `9c6b40d5` 新增 0 项。三个 DLL 的打包文件与构建输出逐个匹配，`d3d12.dll` 的 SHA-256 为 `C2FFE1DA508CE6D7734A54B64A7C283AE62D91C557B7C32DC2E456826B55DF92`。证据在 `build/r64-native-final.log`、`build/r64-preskin.log`、`build/r64-ctest.log`、`build/r64-dx11.log`、`build/r64-dx11-repeat.log`、`build/r64-checked-*.log`、`build/r64-docs.log` 和 `build/r64-hashes.log`。

写入时已被静态 DDS 替换的游戏 SRV 当前仍记录原游戏资源。独立派发无法据此持有实际 DDS，在这种槽上按静态跳过、易变读零处理。下一轮优先补上实际 DDS 资源跨描述符复制、F10 和命令列表重放的生命周期验证，再接游戏根 SRV。游戏 UAV、采样器、无界着色器数组、硬件 GPU 和目标游戏复测仍待推进。

## 2026-12-01 交接 · 第 63 轮

基线 `a037430`。独立计算 CustomShader 的未赋值 `bN` 现在也可以继承游戏计算根签名上的内联 32 位常量。复用普通游戏 CS 的逐字写入记录、着色器反射和已有的上传页分配器。每次独立派发将当时的值放入单独的 256 字节窗口，未声明的尾部补零。显式资源和 `null` 保持优先。[使用说明](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 游戏可以乱序分批写入。独立 CS 根据着色器反射使用的变量按字验证，允许跳过未用变量和填充。反射只描述整项变量的使用情况，使用向量的一个分量时会保守检查该向量在游戏根参数范围内的所有字。普通游戏 CS 整槽替换仍要求能恢复整个根参数。[D3D12 内联根常量](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-constants-directly-in-the-root-signature)
- 已知间接命令按签名更新发生变化的字，其余字继续有效。识别不了签名时等待游戏重写。命令列表重置、切换根签名和配置重载都会使旧写入失效。若配置在录制中途重载而游戏沿用根签名，继承内联常量前会等待该签名的所有计算内联参数重新写全，以保护只有游戏使用的槽。
- 上轮 TIMING DLL 在新增的第一个继承用例中读回 48 字节全零。新版从游戏 `b3`、`b4` 取值，三组结果都是 `(104, 108, 116, 132)`。改用读取中段的着色器，结果变为 `(107, 114, 128, 231)`。仅去掉中段第 4 个字的写入后，前者继续执行，后者跳过派发。见 `build/r63-before.log`、`build/r63-checked-live.log`。
- 原生 WARP 用例用两个内联槽给已编译的常量缓冲区数组供值。在同一命令列表上只改写一个分量，两次独立派发分别读回 `(21, 42, 63, 84)` 和 `(21, 42, 67, 84)`。在录制中途停用 Mod，改写只有游戏读取的另一个槽，再启用 Mod。重新确认该槽和两个输入后，原游戏管线读回 `(20, 31, 46, 53)`。关闭命令列表后重载并提交两次，逐次核对了四组回读。见 `build/r63-native.log`。
- 回归期间发现，将重载检查应用到全部独立派发会拦住原有计算蒙皮用例。检查现位于继承内联常量的分支。使用显式 Mod 资源的旧用例及新增内联用例均通过 D3D12 调试层检查。

DX12 CTest 20/20、DX11 CTest 17/17、TIMING 包的 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 构建均通过。DX11 上游 `9c6b40d5` 新增 0 项。三个打包 DLL 的 SHA-256 与各自构建输出相同，`d3d12.dll` 为 `099367C87B5576B9C2A3D1D965406F39214CEB7B3AF7C1C066CEFC4511FEA281`。见 `build/r63-ctest.log`、`build/r63-dx11.log`、`build/r63-checked-hud.log`、`build/r63-checked-regex.log`、`build/r63-docs.log` 和 `build/r63-hashes.log`。

下一轮从独立计算着色器继承游戏 SRV 入手，按实际根签名、描述符类型和窗口核对读取，并验证提交前合法更新的易变描述符、显式覆盖与 UAV 别名冲突。游戏 UAV 继承、根缓冲区的视图推导、硬件 GPU 和目标游戏复测仍待推进。

## 2026-12-01 交接 · 第 62 轮

基线 `9c8a5db`。独立计算 CustomShader 的未赋值 `bN` 可以从游戏计算根签名的同号根 CBV 取值。根地址没有长度，后端用着色器反射得到所需窗口，再根据游戏资源和根地址偏移限制可读范围。显式文件与 `null` 仍优先。游戏同时使用根 CBV 和描述符表、或只使用根参数时，走同一继承路径。[配置说明](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 长度满足 256 字节对齐的窗口直接引用原 GPU 地址。短尾使用已有的 GPU 常量缓冲区复制路径，在执行时取值并补零。上传堆及已观察到完整读取状态的默认堆支持短尾复制。默认堆状态未知时跳过该独立派发，避免在录制中改变游戏资源的未知状态。
- 命令签名记录受间接派发影响的根参数。执行后按签名清除对应绑定。遇到来源未知的命令签名，会等待游戏重新设置先前有效的根参数，再允许切换独立管线。[D3D12 间接命令](https://learn.microsoft.com/en-us/windows/win32/direct3d12/indirect-drawing)
- 原生 WARP 用例用无游戏描述符堆的根签名读取两个常量槽。重载后首次提交，独立 CS 和恢复后的游戏 CS 分别读回 `(21, 42, 63, 84)`、`(11, 22, 33, 44)`。改写短源并重提同一录制后分别得到 `(28, 47, 66, 85)`、`(18, 27, 36, 45)`。独立计算和计算蒙皮均通过 D3D12 调试层检查。见 `build/r62-native.log`。
- 对新工作负载运行上一轮 DLL，首次继承根 CBV 时 48 字节全零。新版 TIMING DLL 从偏移 2048 处读取游戏根 CBV，并与两个表槽混用，输出三组 `(192, 195, 198, 201)`。分别换成仅剩 6 字节的上传堆和默认堆后，提交前的更新及尾部补零得到 `(109, 115, 102, 102)`。还覆盖了显式文件、显式清空、间接命令清除与重新绑定。见 `build/r62-before.log`、`build/r62-live.log`。

DX12 CTest 20/20、DX11 CTest 17/17、TIMING 包的 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 构建均通过。DX11 上游 `9c6b40d5` 新增 0 项。三个打包 DLL 的 SHA-256 与构建输出逐一相同，`d3d12.dll` 为 `E43E7573BF9DE403447CCA92BB31D0F3F6B6BD71291D3D009415EF17320B8E02`。见 `build/r62-ctest.log`、`build/r62-dx11.log`、`build/r62-hud.log`、`build/r62-regex.log`、`build/r62-docs.log` 和 `build/r62-hashes.log`。

下一轮从独立计算继承游戏内联根常量接手，覆盖分批写入、部分有效、重载和间接命令失效。游戏 SRV/UAV 继承、短尾默认堆的未知状态、目标游戏与硬件 GPU 验证仍待推进。

## 2026-12-01 交接 · 第 61 轮

基线 `97dae41`。对照 DX11 的 `RunCustomShaderCommand::run`，独立计算着色器未赋值的 `bN` 现在能继承当前游戏计算根签名中同一寄存器的描述符表 CBV。解析使用游戏实际绑定的堆、根表起点、范围偏移和寄存器空间，保留视图的 GPU 地址与长度。数组的每个元素独立选择来源，显式 Mod 资源和 `null` 优先。图形绘制命令列表和普通游戏计算覆盖共用该实现。[配置示例](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

1. 根签名 1.1 的静态描述符在录制时确定。1.0 或 1.1 的易变描述符在每次提交时核对，包括已经关闭并重载过配置的录制。每份含继承槽的私有表使用只追加的描述符页，分配器持有该页及派发对象到重置。成功重置或释放命令列表时移除提交记录。[D3D12 描述符更新时序](https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signature-version-1-1)
2. 原生 WARP 测试使用非零堆起点、追加偏移和 SM 5.1 常量缓冲区数组。录制时两个游戏槽均为空，重载后才填写。首次提交读回 `(21, 42, 63, 84)`，清空第一个槽后再次提交读回 `(20, 40, 60, 80)`。录制时已与输出 UAV 冲突的输入使派发失败，提交前才改成冲突地址的槽读零。见 `build/r61-native.log`。
3. 旧版 TIMING DLL 在首个继承用例读回 48 字节全零。新版 MCP 工作负载从游戏 1.1 表同时继承静态 `b2` 和易变 `b1`，初始输出的每组四个字为 `(111, 112, 113, 114)`。在 `Close` 后将另一个 256 字节视图复制到 `b1`，输出变为 `(160, 163, 166, 169)`，紧邻视图末尾的非零数据仍被边界检查挡住。用例还核对了游戏静态和易变空描述符、显式文件和显式清零的优先级。见 `build/r61-before.log`、`build/r61-live.log`。

DX12 CTest 20/20、DX11 CTest 17/17、TIMING 包的 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 构建均通过。DX11 上游 `9c6b40d5` 新增 0 项。三个打包 DLL 的 SHA-256 与构建输出相同，`d3d12.dll` 为 `93F337DB48C35C9735699DB22E7172F8F778762D13C8AA043CC5492F70F741F6`。日志位于 `build/r61-ctest.log`、`build/r61-dx11.log`、`build/r61-hud.log`、`build/r61-regex.log`、`build/r61-docs.log` 和 `build/r61-hashes.log`。

下一轮接手游戏根 CBV 的继承。根地址没有描述符长度，需要核对资源范围、非零偏移、短缓冲区和与显式槽混用时的行为。随后处理内联根常量的完整写入、部分写入及失效。游戏 SRV/UAV 继承、间接派发的命令上下文、目标游戏和硬件 GPU 验证仍待推进。

## 2026-12-01 交接 · 第 60 轮

基线 `e9b1ffa`。独立计算 CustomShader 支持 `cs-cbN = ref Resource名称` 和 `cs-cbN = null`。HLSL 或编译后的着色器通过反射确定所需的常量槽，支持 `space0` 内的单槽及有界常量缓冲区数组。普通计算覆盖和绘制命令列表调用的独立元素共用这条绑定路径。配置沿用原有命令解析，缓冲区解析、256 字节对齐、短数据补零、GPU 状态转换和录制期资源保留均复用游戏 CS 已有的实现。[配置示例](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 资源别名在槽位赋值时解析。改写别名后，已赋值的槽仍引用当时的目标。显式 `null` 读零，缺少反射要求的槽、找不到输入或对同一缓冲区同时请求常量读取与 UAV 写入时，独立派发失败。
- 旧版 TIMING DLL 在第一个新增用例读回 48 字节全零。新版由独立 CS 读取 `b2` 和 `b5` 写入 Mod UAV，再由游戏 CS 把结果写入捕获目标。逐字节验证了文件首尾常量、赋值后改写别名、GPU 快照、6 字节短文件补零、显式清空和缺少绑定。嵌套着色器写入的 `37` 可在同一录制的后续独立派发中作为常量读回。见 `build/r60-baseline-mcp.log` 和 `build/r60-live.log`。
- 原生 WARP 用例从绘制命令列表入口执行已编译的 SM 5.1 着色器，将文件和前次 GPU 派发的结果分别绑定到数组的 `b2`、`b3`。录制完成、提交前重载配置，回读结果仍为 `(10, 26, 39, 52)`。随后录制的原游戏 CS 也读回预期的 `(11, 22, 33, 44)`。独立计算和计算蒙皮用例均通过 D3D12 调试层检查。见 `build/r60-native.log`。

DX12 CTest 20/20、DX11 CTest 17/17、TIMING 包的 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 构建均通过。DX11 上游 `9c6b40d5` 新增 0 项。三个打包 DLL 的 SHA-256 与对应构建输出一致，`d3d12.dll` 为 `08E366011864A5D572912B311AE4A329FAA7C27C7D2AC6DD29E1F0A1FE983992`。见 `build/r60-ctest.log`、`build/r60-dx11.log`、`build/r60-live.log`、`build/r60-hud.log`、`build/r60-regex.log`、`build/r60-docs.log` 和 `build/r60-hashes.log`。

下一轮处理独立计算 CustomShader 继承游戏实际绑定的常量缓冲区。优先核对有界描述符表中 CBV 的偏移、可见范围和空描述符，再逐类覆盖根 CBV 与内联常量。需验证显式 Mod 赋值和清零的优先级、游戏状态恢复，以及录制后重新写入游戏描述符的行为。无界表、游戏间接派发的命令上下文、硬件 GPU 与目标游戏验证仍待后续处理。

## 2026-12-01 交接 · 第 59 轮

基线 `e280b6b`。游戏计算着色器的 `cs-cbN` 内联根常量现可读取 GPU 缓冲区快照和已写入的 Mod UAV。配置沿用 DX11 命令解析与上一轮的槽位、别名和完整性检查。只要一次派发含有 GPU 来源的内联槽，代理就按根签名顺序准备这些常量块，在末尾写入本次实际派发的 X、Y、Z 组数，随后执行一条间接计算命令。文件常量仍可直接写入根槽，原有 SRV、UAV、CBV 绑定可以配合使用。[使用示例](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出) · [D3D12 间接命令布局](https://learn.microsoft.com/en-us/windows/win32/direct3d12/indirect-drawing)

- 每个块只复制可见的源字节，声明范围内的其余字节补零。数据和组数使用互不重叠的区间。GPU 复制完成后，源缓冲区回到之前的状态，当前派发可以继续写这个 UAV。完成派发后恢复游戏根常量、根描述符和描述符表。
- 同一份录制内复用参数缓冲，每次调用都在使用前填充，并在使用后转回复制目标状态。组数和补零字节写入只追加的上传页。原生根签名与需要 GPU 常量的根槽组合确定命令签名，配置重载清空缓存，已录制命令的引用由命令分配器持有。
- 第 58 轮 TIMING DLL 在首个 GPU 快照替换用例中仍返回游戏原始的 48 字节。同一份工作负载已先验证原有文件替换、清零和不完整写入的回退，见 `build/r59-before.log`。

WARP 原生用例在同一录制里让游戏 CS 先将 `11 + 37` 写进 Mod UAV，再从 GPU 快照显式派发、直接从 UAV 做游戏派发。两次读取的输出都是 `59`。当内联输入和 UAV 输出指向同一资源时，再次消费它读回 `70`。提交前重载同名资源并将 `37` 改为 `83`，第二组结果分别为 `105、105、116`。着色器在三维线程坐标 `(1,2,3)` 写出结果，测试使用 `(2,3,4)` 个组。删除覆盖后读回游戏原值 `11`。

TIMING 包的 MCP 独立进程还核对了 GPU 与文件常量混用、两个 GPU 内联槽、6 字节输入跨 32 位字末尾补零、X/Y/Z 各自为零时跳过写入，以及上一帧写入的 Mod UAV。两次连续派发共回读 96 字节，第一份同时使用两个 GPU 内联槽和已清零的表 CBV，第二份使用原游戏绑定。

最终 DX12 CTest 20/20、DX11 CTest 17/17、原生 WARP 派发、TIMING 包 MCP 全流程、Hunting HUD、ShaderRegex 跨进程缓存和 VitePress 构建通过。DX11 上游 `9c6b40d5` 新增 0 项。三个打包 DLL 均已逐个核对 SHA-256，`d3d12.dll` 为 `A24412213962C07D860449D29DF2A74A481999DD6DA948B4173420902C8AED8B`。记录见 `build/r59-final-native.log`、`build/r59-final-ctest.log`、`build/r59-dx11.log`、`build/r59-live.log`、`build/r59-hud.log`、`build/r59-regex.log`、`build/r59-docs.log` 和 `build/r59-hashes.log`。

下一轮从独立 CustomShader 的常量缓冲区接手。现有反射只接入 SRV、UAV 和 IniParams，独立 CS 中的 `cs-cbN` 尚未进入描述符准备流程。应复用普通 CS 的常量缓冲区解析、补零和 GPU 状态转换，覆盖哈希命令与独立元素入口的派发、清零、嵌套和重载。游戏本身发起的间接调用的命令列表语义、硬件 GPU 和目标游戏验证仍待完成。

## 2026-12-01 交接 · 第 58 轮

基线 `c3f8a9d`。游戏 CS 使用内联根常量实现 HLSL 的 `bN` 时，普通计算覆盖可以用 `cs-cbN = ref Resource名称` 替换不可变上传数据，也可以用 `null` 清零。哈希段、计算正则和命名列表沿用第 57 轮接入的同一套命令解析与资源解析。1.0 和 1.1 两条根签名解析路径都保存声明的字数，按该长度截断或逐字节补零。不可变文件最多缓存根签名可容纳的 256 字节，按设备和配置代际复用。[使用示例](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 游戏可以用单值或多值接口写入任意偏移。只有当前录制、当前根签名及当前配置下完整观察到该槽的写入，才替换并恢复原值。游戏执行间接命令后，等该槽再次写全才允许替换。单个命令的多个绑定一起准备，任一失败时，游戏按原绑定执行，显式额外派发跳过。[内联根常量的部分更新](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-constants-directly-in-the-root-signature) · [间接命令后的根参数](https://learn.microsoft.com/en-us/windows/win32/direct3d12/indirect-drawing)
- 修复了根常量追踪中一个独立的有效性错误。命令列表重置或更换根签名时只清除槽位标志，首次部分写入现在同时清理上一轮的逐字标志。原生回归先写满四个字，关闭并重置列表，随后只写最后一个字，直接检查代理记录的值和四个有效标志。
- 对照第 57 轮 DLL 与本轮工作负载，第一次 `cs-cb3` 文件替换仍返回游戏原来的 48 字节。最终工作负载在 `b3` 声明 12 个字，着色器读取首尾两个向量。中间故意留出填充字，可检验写入范围中间出现缺口时的回退。见 `build/r58-old-final-live.log`。

WARP 调试层下，TIMING 包的独立进程核对了 6 字节文件的末字补零、长文件按根参数长度截断、F10 更换同名文件、清零后显式重放，以及直接游戏派发和额外派发的失败路径。工作负载实际执行修改首字的游戏间接命令，后续直接派发读取驱动重置后的值。同一命令列表内连续两次派发，首次同时替换表 CBV 和内联常量，第二次沿用游戏绑定，两次 UAV 输出各 48 字节都符合预期。

DX12 CTest 20/20、DX11 CTest 17/17、原生计算蒙皮派发、TIMING 包 MCP 全流程、Hunting HUD、跨进程 ShaderRegex 缓存和 VitePress 均通过。DX11 上游 `9c6b40d5` 新增 0 项。包内三个 DLL 的 SHA-256 已与构建输出逐个核对，`d3d12.dll` 为 `9FC7F1624155478105925C5E5CEC1646D970E4E4B370FB6B450CD219678983C7`。记录见 `build/r58-ctest.log`、`build/r58-dx11.log`、`build/r58-native.log`、`build/r58-live.log`、`build/r58-hud.log`、`build/r58-regex.log`、`build/r58-docs.log` 及 `build/r58-hashes.log`。

下一轮处理 GPU 生成的内联常量，覆盖 GPU 复制快照和已写 Mod UAV。准备间接派发时需要保留游戏的实际组数、同一调用内的其他绑定和派发后的游戏状态，并验证配置重载至 GPU 提交之间的资源寿命。独立 CustomShader 的自定义常量缓冲区、游戏间接派发命令列表、目标游戏与硬件 GPU 仍待验证或实现。

## 2026-12-01 交接 · 第 57 轮

基线 `1c3399d`。对照 DX11 `ResourceCopyTarget::SetResource` 的整缓冲区绑定和按区域绑定，普通游戏计算覆盖支持 `cs-cbN = Resource名称`、`ref` 和 `null`。哈希段、计算正则及其调用的命名列表沿用原有命令解析和阶段顺序。根 CBV 与有界描述符表 CBV 共用命名资源、命令列表快照和已写 Mod UAV 的解析，原来的 CBV 地址、表和相邻槽在每次原生派发后恢复。[使用示例](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 根 CBV 和允许驱动移除越界检查的静态表项提供完整的 64 KiB 常量窗口。其他表项按源范围向上对齐到 256 字节。短文件的不可变补零缓冲按设备和配置缓存。对齐且范围足够的 GPU 缓冲区直接绑定，需要补齐的动态来源每次派发会分配暂存并记录 GPU 复制。同一资源同时作为 SRV 和 CBV 时合并读取状态。已经录制的命令持有各自需要的资源。[D3D12 常量限制](https://learn.microsoft.com/en-us/windows/win32/direct3d12/constants)
- 根 CBV 清空时绑定全零缓冲区。有界且保留越界检查的表可以使用空 CBV。显式声明 `DATA_STATIC` 的槽只接收录制时已确定的常量，只有 GPU 执行后才有值的来源按现有失败路径回退。[根签名 1.1 约定](https://learn.microsoft.com/en-us/windows/win32/direct3d12/root-signature-version-1-1)
- 上一轮 TIMING DLL 运行新工作负载时，第一项根 CBV 替换仍输出游戏原有的 48 字节。见 `build/r57-old-live.log`。根绑定偏移 256 字节，表内绑定偏移 512 字节。恢复测试在一次录制中连续派发两次，每次都把 UAV 复制到独立的回读位置，等待同一提交的 fence 后核对 96 字节。

WARP 原生回归在 GPU 提交前两次重载同名资源，再清除 Mod 配置。着色器以游戏输入 `11` 分别加上 `37`、`83` 和原常量 `0`，提交后读回 `48、94、11`。TIMING 包的独立进程覆盖了 16 字节输入的补零、同一 GPU 快照在 SRV/CBV 两种读取状态下共用、64 KiB 根缓冲区、GPU 写出的 UAV 作为下一帧常量，以及静态表项访问原文件末尾之外的 `c32`。早期恢复测试试图从下一个绘制抓取 VB，返回 `no_binding`。最终用同一工作负载原生复制两次派发输出，直接观察到改绑与恢复。

最终 DX12 CTest 20/20、DX11 CTest 17/17、原生 D3D12 调试层、TIMING 包 MCP 全流程、Hunting HUD、ShaderRegex 跨进程缓存与 VitePress 构建通过。DX11 上游 `9c6b40d5` 新增 0 项。已核对包内三个 DLL 与构建输出的 SHA-256，`d3d12.dll` 为 `71D75FE63354C5089ADDC17F27DA3C77521AF19127DC4ACA26EAB8B3FAC119D4`。记录见 `build/r57-checked-native.log`、`build/r57-checked-ctest.log`、`build/r57-dx11.log`、`build/r57-checked-live.log`、`build/r57-checked-hud.log`、`build/r57-checked-regex.log`、`build/r57-final-docs.log` 和 `build/r57-hashes.log`。

下一轮从 HLSL 同样显示为 `bN` 的内联 32 位根常量接手，核对已有根参数长度、部分更新、派发后的逐项恢复和不具备 CPU 可读数据的情况。独立 CustomShader 的自定义常量缓冲区、无界表、间接派发、目标游戏和硬件 GPU 仍待覆盖。[D3D12 内联根常量](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-constants-directly-in-the-root-signature)

## 2026-12-01 交接 · 第 56 轮

基线 `12e1249`。普通游戏计算派发与 `dispatch`、`draw = from_caller` 共用逐槽绑定。pre 指定的 SRV/UAV 供后续命令和游戏调用使用，post 可以改绑后再派发。每次原生调用结束即恢复对应游戏状态。同一个调用中，外层游戏绑定和独立 CustomShader 绑定分别保存，继续共用资源解析、记录级缓冲区、GPU 状态转换和释放路径。[使用示例](../usage/dx12/shaders.md#替换游戏-cs-的输入和输出)

- 有界表从可读描述符副本构建，保留原表的范围偏移及同一计算根签名的其他有效表。切换堆后重绑采样器表，并在结束时恢复图形和计算表。根 SRV/UAV 直接替换 GPU 地址，仅更改根槽时保留原堆。按原地址剩余字节数检查替换缓冲区容量。[D3D12 描述符堆规则](https://learn.microsoft.com/en-us/windows/win32/direct3d12/setting-descriptor-heaps) · [根描述符类型](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-descriptors-directly-in-the-root-signature)
- 缓冲区支持结构化、定型和原始视图，普通 Texture2D 文件复用既有纹理加载器。有界表支持显式 null，根地址槽的 null 仍待处理。表复制与地址检查失败时，游戏调用沿原路径执行，额外派发跳过。描述符副本反映录制时的绑定，录制后至提交之间的易变描述符更新仍待覆盖。
- 上一轮 TIMING DLL 在第一项根 SRV 改绑用例中仍输出游戏三角形的原始 48 字节。见 `build/r56-before.log`。

WARP 原生回归使用游戏自己的计算着色器，在同一张表里依次替换输入和输出。游戏 UAV 与 Mod UAV 均读回 `77`，随后缺失资源的游戏派发和移除配置后的派发均读回原输入 `11`。测试在 GPU 提交前用 F10 清掉配置，另外在绑定后重定向资源别名，覆盖了已录制命令的资源生命周期。入口为 `dx12_runtime_audit.exe --preskin-dispatch`。

跨帧回归还发现，只安装普通 CS 资源改绑时，实时抓取以外的帧可能没有记录游戏根槽。复现时一次性写入分支已执行，`$primed` 保存为 `1`，之后读回的 48 字节仍全零。见 `build/r56-pair-live.log`。配置加载现在检查实际可达的命令列表，遇到 CS 资源赋值就启用根绑定和描述符表跟踪，卸载配置时同步更新。

修复后的 TIMING 包在无实时抓取时先将替换输入写入 Mod UAV，经过至少三次 Present 后，游戏 CS 通过根 SRV 读取同一缓冲区。此时开始抓取，游戏 UAV 的 48 字节由全零变为预期的三角形数据。另测了根缓冲区过短、同一派发同时使用根缓冲区和表内 Texture2D、白色和黑色 DDS 及显式 null，结果均符合各自的回读断言。入口为 `scripts/test-dx12-mcp.py`，传入 TIMING 包的 `d3d12.dll` 和 `dx12_mcp_live.exe`，加 `--debug-layer`。

最终构建通过 DX12 CTest 20/20、DX11 CTest 17/17、WARP 原生调试层回归、TIMING 包 MCP 全流程、Hunting HUD、ShaderRegex 跨进程缓存和 VitePress 构建。DX11 上游 `9c6b40d5` 新增 0 项。包内三个 DLL 的 SHA-256 与构建输出一致，`d3d12.dll` 为 `CCBAD707334B708A7FC92648175129EDDE0F898777D61B3C36254619D21C92C9`。本地复查记录见 `build/r56-final-native.log`、`build/r56-final-ctest.log`、`build/r56-dx11.log`、`build/r56-final-live.log`、`build/r56-final-hud.log`、`build/r56-final-regex.log`、`build/r56-docs.log` 和 `build/r56-final-hashes.log`。

下一轮从游戏 CS 常量缓冲区 `cs-cbN` 接手，分别验证描述符表 CBV 与根 CBV 的偏移、容量、256 字节对齐、局部替换以及派发结束后的恢复。无界表、录制后修改描述符、与计算蒙皮私有堆叠加、间接派发及目标游戏和硬件 GPU 仍待验证。

## 2026-12-01 交接 · 第 55 轮

基线 `7a87925`。普通 CS 哈希段、计算 ShaderRegex 及它们调用的命名列表可以运行带独立 CS 的 CustomShader。对照 DX11 `RunCustomShaderCommand::run`，一次调用在当前位置执行子段的 pre 和 post，随后恢复调用者管线。`draw = from_caller` 使用本次游戏的组数，`dispatch` 在命令位置求值。配置示例见[计算派发的前后命令](../usage/dx12/shaders.md#计算派发的前后命令)。

- 复用既有命令列表执行器的资源绑定、别名、快照和独立计算管线，只有遇到需要这些能力的命令才创建执行器。调用者可读取 `compute_dispatch_succeeded`。独立参数块归当前 CustomShader 调用所有，子命名列表共享该块。计算程序缓存按配置代次核对来源，跟踪记录恢复后实际绑定的 PSO。
- 旧 TIMING 包在新用例的首次有效自定义调用后，游戏 UAV 的 48 字节读回全零。该配置仅在自定义派发成功时放行游戏调用。复现见 `build/r55-before.log`。

WARP 原生审计使用两个独立 UAV 读回同一次录制。Mod UAV 的 6 个整数依次为 `10、11、30、31、60、61`，对应外层 pre、外层 post 和嵌套 CS 的独立参数。游戏 UAV 在通行一次游戏派发、一次 post 调用者重放后增加 2。缺少自定义 UAV 返回失败，原始参数和后续游戏派发仍然可用。入口为 `dx12_runtime_audit.exe --preskin-dispatch`，D3D12 调试层检查通过。

TIMING 包的独立 WARP 进程分别经哈希段和单独的计算正则组调用自定义 CS。可用的 Mod UAV 让游戏派发恢复预期的 48 字节，空绑定按脚本跳过并保持全零。安装显式 CS 文件后，同一调用返回该替换着色器的 `11、22、33、44`，连续三组均一致。

最终 DX12 CTest 20/20、DX11 CTest 17/17、TIMING 代理完整 MCP 流程、Hunting HUD、ShaderRegex 跨进程缓存和 VitePress 构建均通过。首次 DX11 整套运行中 `dx11_proxy_smoke` 的第三个子进程超时，原样复跑整套通过，该项用时 4.32 秒。DX11 上游 `9c6b40d5` 本轮新增 0 项。包内三个 DLL 均与对应构建产物的 SHA-256 一致，`d3d12.dll` 为 `F375E3556B6ED1F17480CAE13CBAAC4143017B13B826EAD1AA49D34ACDF35AAF`。复查记录见 `build/r55-checked-native.log`、`build/r55-checked-ctest.log`、`build/r55-dx11-final.log`、`build/r55-checked-live.log`、`build/r55-checked-hud.log`、`build/r55-checked-regex.log`、`build/r55-docs-final.log` 和 `build/r55-checked-hashes.log`。

下一轮从游戏 CS 上的逐条资源改绑接手。先处理普通计算覆盖中的 `cs-tN` 或 `cs-uN = Resource...`，核对原表、单槽替换、额外派发、post 恢复、空槽和 F10，再扩展常量缓冲及根描述符。仍待覆盖间接派发、继承游戏绑定的自定义 CS，以及目标游戏和硬件显卡。

## 2026-12-01 交接 · 第 54 轮

基线 `b9769a3`。对照 DX11 `CommandList.cpp` 的 `DrawCommand::run` 和 `eval_three_args`，普通 CS 哈希覆盖、命中的计算正则组及其命名列表现在能在命令所在位置发起 `dispatch` 或 `draw = from_caller`。`handling = skip` 只影响本次游戏调用。显式派发使用当时的绑定和变量，重放使用原始调用参数。DX11 和 DX12 继续共用参数拆分和命名列表的阶段规则。[配置示例](../usage/dx12/shaders.md#计算派发的前后命令)

- 绘制和派发共用 DX12 表达式求值器。固定参数可编入静态计划，动态组数在录制时求值。自定义计算和蒙皮匹配也走这个入口。缓存命中后仍按当前调用求值，无效的蒙皮组数会恢复原绑定和原始派发。蒙皮匹配结果持有共享的只读配置，F10 替换段表后，已经取得匹配的录制仍能读取旧段。
- 命令列表发起的派发通过原生入口录制。相邻派发对未知游戏 UAV 的读写由 UAV 屏障排序。命中尚未支持的普通 CS 改绑时，略过之后依赖该绑定的显式派发。复现用上一轮的 TIMING 包，跳过游戏调用后，额外派发未执行，48 字节读回仍全零，见 `build/r54-before.log`。[D3D12 UAV 屏障语义](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_resource_uav_barrier)

WARP 原生回归通过。对同一个 UAV 连续执行读、改、写，三次调用的增量分别为 2、3、2。原生回调还逐项核对了前置命令、游戏调用和后置重放的组数，覆盖小数取整、65535 和零组、越界、负数、非有限值，以及已请求未支持的资源改绑。蒙皮回归在相同绑定上改变游戏组数，确认动态组数重新求值、超限时恢复原资源，成功替换后的 post 重放也恢复原始 SRV。保留的匹配在 F10 移除旧段后仍能读取。独立运行 `dx12_runtime_audit.exe --preskin-dispatch`，D3D12 调试层检查通过。见 `build/r54-native.log`。

最终 TIMING 包在独立 WARP 进程中通过 MCP 全流程。游戏调用保持 skip 时，用命名列表中的表达式派发、post 原始组数重放、只有计算正则组的 post 派发，三者均恢复预期的 48 字节。DX12 CTest 20/20、DX11 CTest 17/17、Hunting HUD、ShaderRegex 跨进程缓存及 VitePress 构建通过。包内三个 DLL 的 SHA-256 均与构建产物一致。DX11 上游 `9c6b40d5`，新增提交为 0。记录见 `build/r54-ctest.log`、`build/r54-dx11.log`、`build/r54-checked-live.log`、`build/r54-checked-hud.log`、`build/r54-regex-cache.log`、`build/r54-hashes.log` 和 `build/r54-checked-docs.log`。目标游戏与硬件显卡尚未验证。

下一轮可从计算哈希覆盖内的 `run = CustomShader...` 接手。已有 `DX12RunCustomCompute` 负责创建管线、资源绑定和恢复。应在计算触发的 pre/post 中接入其真实命名空间、命令顺序和原始组数，验证自定义写入与随后游戏派发读取各自的绑定，再处理普通覆盖的逐条 CS 资源改绑。

## 2026-12-01 交接 · 第 53 轮

基线 `644ade4`。DX11 的 `BeforeDispatch` 和 `AfterDispatch` 在游戏直接派发的两侧运行 CS 覆盖命令。DX12 此前只处理直接哈希的静态 skip 和计算蒙皮。本轮把普通 CS 的哈希段和命中正则组的标量命令接入同一个 Dispatch 入口。配置与命名列表复用已有的分阶段编译器、DX11 的嵌套 run 阶段规则和 DX12 表达式 VM。每次录制单独保存局部变量、分支和递归状态，pre 与 post 持有同一代命令。显式 CS 文件只屏蔽该阶段的正则命令。

- 旧包按 `thread_group_count_x == 1` 配置 skip，实际仍在 UAV 写入 48 字节。复现保存在 `build/r53-before.log`。发布代理的回归先清零 UAV，再从同一 WARP 工作负载读回派发前后各 48 字节，同时经 F10 保存变量。测试涵盖按条件跳过、正常执行、先哈希再正则的前后顺序、显式 CS、局部变量和过滤索引。
- 原生回归使用含 SRV/UAV 的计算 PSO。保持绑定时重载配置，比较不同组数和零组派发，检查嵌套 pre abort 是否阻止后续 skip、同阶段的正则组，以及 post 是否能读到原生回调写入的值。

最终 TIMING 包在 WARP 上通过带 D3D12 调试层的 MCP 全流程。条件成立时 UAV 保持全零，条件不成立时恢复原始 48 字节。直接哈希和正则均命中时，变量记录的前后执行顺序为 `1234`。绑定显式 CS 文件后顺序为 `13`。只保留一条 `pre handling=skip` 的计算正则也能跳过，F10 移除后恢复写入。普通 Release 审计 DLL 的额外 MCP 试跑在后续 `log_tail` 检查因缺少 TIMING 日志失败，包内 DLL 的同项检查通过。

DX12 CTest 20/20、DX11 CTest 17/17、VitePress 和独立 Hunting HUD 回归通过。DX11 上游仍为 `9c6b40d5`，新增提交为 0。包内三个 DLL 均与对应构建输出的 SHA-256 一致。详见 `build/r53-ctest.log`、`build/r53-dx11.log`、`build/r53-live-final.log`、`build/r53-audit-live.log`、`build/r53-hud.log`、`build/r53-hashes.log` 和 `build/r53-docs.log`。目标游戏与硬件显卡尚未实测。

下一轮可从普通 CS 命令内的 `dispatch = x, y, z` 和 `draw = from_caller` 接手。检查实际录制的组数、参数表达式、额外派发与游戏派发的顺序、skip 后仍能发起显式派发，以及 F10。通用 CS 资源绑定、CustomShader 调用、ExecuteIndirect 与硬件游戏验证仍需分别跟进。

## 2026-12-01 交接 · 第 52 轮

基线 `c8fad57`。DX11 在 `HackerContext.cpp` 处理延迟着色器替换时，已有缓存可以直接恢复未命中、匹配组或补丁。DX12 现在也从 `[Rendering] cache_directory` 读取这三类 DXBC 结果，`cache_shaders=1` 时写入。未配置目录时沿用内存缓存。相对目录和显式 ShaderFixes 一样，以代理 DLL 为基准。[使用示例](../usage/dx12/shaders.md#跨启动复用-shaderregex-结果)

- DX11 和 DX12 共用原 DX11 的 16 字节元数据头和长度检查，DX11 保留 v3 文件布局。DX12 使用独立文件名，把规则指纹、按序的组编号、可选补丁及校验值一起原子发布。读取先核对版本、配置、当前阶段的候选组、文件长度和完整性，再恢复运行时的组和字节码。着色器哈希及阶段参与校验，F10 前已经开始计算的线程只能发布同一代配置的结果。
- 旧包在真实 WARP 进程运行计算替换并读回像素命令变量后，三种阶段都没有留下缓存记录，见 `build/r52-before-cache.log`。复跑使用 `python scripts/test-dx12-mcp.py --dll x64/Release/d3d12.dll --workload build/dx12-goal-audit/src/DirectX12/dx12_mcp_live.exe --debug-layer --regex-cache-only`。脚本等待启动配置加载完成，从独立进程的首次加载日志核对 CS 补丁、PS 匹配及 VS 未命中。每次都从计算 UAV 回读 48 字节，并从绘制命令保存的用户文件核对 PS 索引。

- 包内 `d3d12.dll` 的跨进程测试通过。关闭写入后使用已有缓存，文件时间保持。F10 改规则后 UAV 首个分量由 9 变为 23，新进程再次读到 23。损坏校验值、伪造超大匹配数和截短文件三种情况下，运行时分别重算并恢复了原记录。占用旧缓存文件时，新规则仍得到 57，解除占用后旧规则仍可命中 23。以普通文件作为缓存目录时，也得到正确画面命令变量和计算输出。见 `build/r52-final-cache.log`。

DX12 CTest 20/20 和 DX11 CTest 17/17 通过。DX11 首次运行时上游主回归触及 60 秒时限，按相同命令完整复跑后该项用时 29.05 秒。记录见 `build/r52-ctest.log`、`build/r52-d11.log`、`build/r52-final-d11.log`。TIMING 包的 MCP 全流程、独立 Hunting HUD 及 VitePress 构建通过。三个打包 DLL 与构建输出的 SHA-256 一致，见 `build/r52-final-live.log`、`build/r52-final-hud.log`、`build/r52-docs.log`、`build/r52-hashes.log`。上游仍为 `9c6b40d5`，新增提交为 0。目标游戏与硬件显卡待验证。

下一轮从普通计算派发的 ShaderOverride 命令接手。先对照 DX11 `HackerContext::BeforeDispatch`、`AfterDispatch` 和 DX12 `DX12DispatchHookFlow.h` 的实际派发路径，用没有计算蒙皮的 CS 验证 pre、post、组数、条件跳过和 F10。已有计算 ShaderRegex 字节码替换和着色器索引可提供对照。DXIL 指令匹配继续单列。

## 2026-12-01 交接 · 第 51 轮

基线 `5cc6134`。DX12 的命令列表可以用 `vs`、`hs`、`ds`、`gs`、`ps`、`cs` 读取当前命令列表绑定的着色器索引。索引先取原始哈希对应的 `[ShaderOverride]`，再按组名顺序查找该阶段允许的 `[ShaderRegex]`。只声明索引的正则组也能命中。已有覆盖或链接命令但省略索引时返回 `1`，仅绑定着色器时返回正零，未绑定阶段时返回负零。显式文件的优先级与第 50 轮相同。示例见[着色器替换](../usage/dx12/shaders.md)。

- 共用 `src/common/ShaderFilter.h` 的阶段识别、首个索引选择和默认值规则，浮点字面量沿用 DX11 的 `wcstof` 行为。DX12 在全局声明登记完成后、执行 Constants 的 pre/post 命令前计算索引，按本次加载的命名空间和变量求值。F10 会重算。命令列表只在实际查询索引时匹配管线，保留各自已绑定的游戏 PSO 和显式文件阶段。
- 旧 DLL 在有显式 ShaderFixes 时读出的 PS 索引为 0。修复期间另复现了两条独立路径：条件内的 `handling=skip` 被提前当成无条件跳过，以及只有筛选规则的计算配置没有记录当前绑定。图形回归读取 `151` 个像素，覆盖传统图形 PSO、设备流和管线库流，检查同一 PSO 在两份命令列表上的新旧绑定、正负零、排除和按序匹配、纯字节码补丁、非法索引和条件跳过。计算回归关闭 Hunting，从已绑定的管线库 CS 读出 `12.25`，重载后在同一绑定上读出 `-7`。
- 加载顺序用同一组值核对。声明 `$bias=-4`，随后执行 `$bias=20`，修复前 DX12 代理持久化了错误的 PS 索引 `17.75`，见 `build/r51-order-before.log`。DX11 的 `Constants-abort` 用真实配置加载与 `InitIniParams` 检查哈希和正则索引。DX12 的发布包回归通过 F9、绘制和 F10 核对变量 `20`、直接索引 `-6.25`，以及移除显式 PS 文件和直接索引后的正则值 `7.5`。

DX11 完整 CTest 17/17、DX12 完整 CTest 20/20 通过，见 `build/r51-order-dx11.log`、`build/r51-order-ctest.log`。真实 DX11 初始化的单项结果在 `build/r51-d11-filter.log`。x64 Release TIMING 包的 MCP 调试层全流程、独立 Hunting HUD 和 VitePress 均通过，见 `build/r51-order-live.log`、`build/r51-order-hud.log`、`build/r51-order-docs.log`。三个包内 DLL 的 SHA-256 与对应构建产物一致，见 `build/r51-package-hashes.log`。本轮 DX11 上游检查新增提交为 0，tip 为 `9c6b40d5`。目标游戏及硬件显卡仍待验证。

下一轮从 `src/DirectX11/ShaderRegex.cpp` 的 `load_shader_regex_cache`、`save_shader_regex_cache_meta` 和 `save_shader_regex_cache_bin` 接手，对齐 `cache_directory`、`cache_shaders`、未命中、仅匹配及已补丁结果的跨进程复用。先验证重启、配置变动和缓存损坏后的重新匹配。普通计算派发的 ShaderOverride 命令和 DXIL 指令匹配仍待实现。

## 2026-12-01 交接 · 第 50 轮

基线 `f8ec4ca`。按 DX11 `HackerDevice` 和 `HackerContext` 中的延迟替换条件修复图形 ShaderRegex 命令的链接。DX12 从显式文件、历史文件、正则和游戏字节码的最终选择记录每个阶段的来源。绑定真实 PSO 时把显式阶段掩码保存在命令列表，构建绘制计划时跳过这些阶段的正则。按哈希指定的 ShaderOverride 继续按阶段运行。共享组先筛选阶段再去重，因此只要有一个合格阶段就会执行一次。配置重载后两份命令列表可以各自使用实际绑定的来源，临时读取失败也能在同一配置代际内重新选择。

- 在旧 TIMING 包上，用 F9 导出的原始 VS 和 PS 文件加载规则，按哈希的变量为 37，PS 和 VS 正则变量仍分别写入 41 和 43。修复后两个正则变量均为 0，删除 PS 文件并 F10 后仅 PS 写入 41，哈希命令始终生效。见 `build/r50-before.log`、`build/r50-live.log`。
- 传统图形 PSO、设备流和管线库流均完成 143 像素 WARP 回读。逐次绘制还核对了多阶段匹配、与游戏相同的显式文件、非法文件的历史回退、动态命令和静态 `handling=skip`。两份命令列表使用同一游戏 PSO，在同一代配置里分别保留旧的显式绑定和新绑定，画面和变量均符合各自的状态。原有 GS 回归曾要求已替换的 GS 也执行正则命令，现对五组 HS／DS／GS 掩码分别断言，并增加临时文件锁解除后同代重试的检查。DX12 CTest 20/20 通过，见 `build/r50-ctest-final.log`。
- DX11 CTest 17/17、TIMING 代理的完整 MCP 调试层回归、独立 Hunting HUD 和 VitePress 构建通过，见 `build/r50-dx11.log`、`build/r50-live.log`、`build/r50-hud.log`、`build/r50-docs.log`。另行尝试的非 TIMING 审计 DLL 通过了变量断言，在读 `log_tail` 时缺少日志文件。三个打包 DLL 已与构建目录逐一校验 SHA-256，TIMING `d3d12.dll` 为 `4A0F30D59B5CD3A734D9508C63B7DBF876231610EA1146FBBAAD2FF03740ADE0`。上游仍为 `9c6b40d5`，目标游戏和硬件显卡待验证。

后续从 ShaderRegex 的 `filter_index` 继续。DX11 的 `ShaderRegexGroup::link_command_lists_and_filter_index` 仅在直接覆盖尚未指定索引时填充值，`CommandListOperand::process_shader_filter` 从当前绑定阶段查找。DX12 在 ShaderRegex 配置解析中跳过该键。应从真实 INI 表达式验证直接覆盖、多个正则、未绑定阶段和 F10，同时沿用本轮的显式文件优先级。正则磁盘缓存、普通计算命令列表和 DXIL 指令匹配仍在差距表中。

## 2026-12-01 交接 · 第 49 轮

基线 `cb1c22e`。在发布包的 DX12 代理上复现了计算着色器回退问题：游戏的根签名提供 `u0`，显式 CS 文件使用 `u7`，驱动拒绝创建管线后，写回的 48 字节与有效的正则替换不符。复现命令为 `python scripts/test-dx12-mcp.py --dll x64/Release/d3d12.dll --workload build/dx12-goal-audit/src/DirectX12/dx12_mcp_live.exe --debug-layer`，见 `build/r49-before.log`。

`DX12CreateShaderFixPipeline` 在显式文件与正则补丁竞争且驱动拒绝首选组合时，按完整管线验证备选组合。优先保留更多当前显式阶段，其次是该 PSO 的历史显式阶段，再次是本次配置的正则阶段。只有字节码不同的备选才需要单独验证。相同哈希的新 PSO 独立建立历史。现有的单次成功创建路径、暂时性错误重试以及 F10 清理已删除文件和旧正则补丁的规则继续生效。

- WARP 在传统图形 PSO、设备管线流、管线库流三个入口分别核对 132 个像素。新增用例覆盖首次拒绝、沿用绿色历史文件、沿用与游戏相同的显式文件、删除后重新命中正则，以及显式 VS 的半透明 alpha 与正则 PS 的蓝色同时生效。见 `build/r49-ctest-final.log`。
- 打包代理的 MCP 回读中，首次拒绝显式 CS 后，三个线程都写出正则指定的 `(9, 8, 7, 6)`。显式和正则都使用未绑定的 `u7` 时恢复游戏输出。两个结果均逐字节核对，日志另验 `(ShaderRegex)` 回退来源。见 `build/r49-live-final.log`。
- DX11 的 17 项 CTest、独立 Hunting HUD 和 VitePress 构建通过。上游 `9c6b40d5` 无新增提交。三个打包 DLL 已对照构建产物校验 SHA-256，`d3d12.dll` 为 `DB5DF9A601E8F676E3184BC3948E0A95D3E643882CABF51D5AD03EAA14A20255`。目标游戏与硬件显卡待验证。

下一轮处理绘制命令。DX11 在显式文件被接受后禁止同阶段的延迟正则命令链接。DX12 必须按命令列表实际绑定的阶段来源筛选，保留其他阶段的正则命令和按哈希指定的 ShaderOverride。重点验证显式文件与游戏字节码相同、同一 PSO 在 F10 前后被不同列表绑定，以及同一正则组同时匹配 VS 和 PS 时的执行次数。

## 2026-12-01 交接 · 第 48 轮

基线 `55ce42e`。第 47 轮打包 DLL 遇到含 `temps` 或 `.InsertDeclarations` 的计算补丁会禁用组。独立 WARP 进程的 48 字节 UAV 抓取得到原来的三个顶点，预期写入的整数未出现。见 `build/r48-before.log`。

两端现在编译同一份 `src/common/ShaderRegexAssembly.cpp`，共用名称解析与排序、临时寄存器引用展开、寄存器计数检查、声明位置查找和逐行去重。DX12 从命中的当前汇编读取 `dcl_temps`，只在成功替换后增加计数。没有计数声明时，在合法声明区末尾补上。`.InsertDeclarations` 也可独立配合 Pattern 使用，后续组能匹配或使用插入的声明。只有主节和声明子节时，沿用 DX11 的模型筛选和命令链接。F10 发布新的只读配置，旧命令列表仍保有录制时的管线。

- DX11 的 F-296 验证无声明着色器、重复声明、较晚的 HS 阶段，以及四种带 Level9 兼容字节码的配置。F-297 实际在 WARP 执行 `0 → 1`、`1 → 2`、`4095 → 4096` 三种分配，像素均为 `(96, 159, 223, 255)`。F-199 补验反斜杠和双美元符号转义，命名引用经 PCRE2 后仍保留为字面量。见 `build/r48-F-296.log`、`build/r48-F-297.log`、`build/r48-F-199.log`。
- DX12 在普通图形 PSO、设备管线流和管线库流三条路径分别读回 122 个像素。还用系统 `D3DDisassemble` 检查驱动已接受的 PS 字节码：两个不同名称按名称顺序分配，重复名称只占一个寄存器；从 4094 个开始时可读到 `r4094`、`r4095` 和 `dcl_temps 4096`；从 4095 个再申请两个时保留前一组的 `dcl_temps 4095`。另覆盖满额时只匹配、纯声明、顺序与去重、捕获重名和 F10 移除。DX12 全套通过 20/20，见 `build/r48-dx12-final.log`。
- 独立进程加载 x64 Release TIMING 包，使用插入的 `x0[0]` 和两枚新分配的临时寄存器，经三次真实存储读回 48 字节，即三组 `(71, 72, 73, 74)`。移除规则按 F10 后恢复原顶点数据。Hunting HUD 和 VitePress 构建通过，三个 DLL 的 SHA-256 与构建目录逐一相符，`d3d12.dll` 为 `AC18FA91EB3043CB23AF1D41882FAC82E907E8B750440DFAABB3FC775CA14B27`。见 `build/r48-live.log`、`build/r48-hud.log`、`build/r48-docs.log`、`build/r48-hashes.log`。目标游戏和硬件显卡待验证。

DX11 完整 CTest 在并行链接期间有一项达到既有 60 秒超时。链接结束后以原设置复跑，同一项用时 23.68 秒，全套 17/17 通过。上游仍为 `9c6b40d5`，检查报告新增提交数为 0。见 `build/r48-dx11-final.log`、`build/r48-dx11-verified.log`、`build/r48-upstream.log`。

接下来核对显式 ShaderFixes 与 ShaderRegex 同时存在时的命令链接。DX11 在成功创建显式替换后把 `deferred_replacement_candidate` 设为 `false`，删除文件时恢复候选资格。DX12 的 `AppendShaderRegexForShaderLocked` 使用原始模型、哈希与正则命中缓存生成绘制计划，实际阶段字节码由 `DX12CreateShaderFixPipeline` 另行选择。应在同一游戏 PSO 上分别观察文件安装、文件内容与游戏相同、文件被驱动拒绝和移除后的实际像素与命令变量，并检查其他阶段的独立命中。`filter_index`、正则磁盘缓存、普通计算命令列表与 DXIL 继续跟踪。

## 2026-12-01 交接 · 第 47 轮

基线 `62ad5c0`。用上一轮包内代理在独立 WARP 进程运行只含计算指令替换的规则。F10 后派发正常完成，但 48 字节 UAV 与要求的三组 `(9, 8, 7, 6)` 不符。见 `build/r47-before.log`。

DX11 与 DX12 现在共用 PCRE2 的首次替换、捕获展开、扩展转义和输出缓冲区不足时的重试。DX11 继续在替换前展开临时寄存器。DX12 每个阶段从游戏原始 DXBC 开始，按组名顺序传递改写后的汇编。只有成功替换的组才记录为命中，后续只匹配的组也能识别新指令。最后使用 DX11 的签名解析和汇编器一次性生成该阶段的字节码。F10 清除当前代际的匹配和字节码缓存，现有游戏 PSO 下次绑定时重新选择。纯替换组可单独生效，显式禁用文件目录也可使用。

同阶段的显式文件优先决定实际执行的字节码，包括与原版完全相同的文件。删除文件后重新加载即可使用正则结果。正则没有沿用上一代补丁的历史，重新组装失败或正则字节码被驱动拒绝时可恢复游戏阶段。显式文件保留原有的按阶段回退规则。替换表达式出错时，该组的命令也跳过。带 `temps` 的替换组及 `.InsertDeclarations` 仍会报告配置警告。

- 普通图形 PSO、设备管线流和管线库流分别读回 114 个像素。新增 14 次绘制覆盖已创建与新建管线、按组名连续改色、匹配改写后指令并跳过绘制、换行和空替换、显式文件覆盖及删除、排除哈希、无效引用、缺少 Pattern 和组装失败。旧录制在多次 F10 后重放仍通过。定向回归 3/3，DX12 全套 20/20。见 `build/r47-native.log` 和 `build/r47-dx12-final.log`。
- DX11 全套 17/17。F-199 增加了超出初始缓冲区的捕获展开，实际结果包含三个 1700 字节捕获和换行，第二处命中保留。DX11 上游 `9c6b40d5` 新增提交数为 0。见 `build/r47-dx11-final.log` 和 `build/r47-upstream.log`。
- Release TIMING 包内三个 DLL 的 SHA-256 与构建结果一致，`d3d12.dll` 为 `4E69336D1EA26CA0762F8267760A63262432C0DBA6AA8208C3D0A0D172A16A4C`。独立 WARP 工作负载在 F10 后读回三组 `(9, 8, 7, 6)`。将 UAV 声明和存储同时改到根签名未提供的 `u7` 后，驱动拒绝管线，读回恢复为原来的 48 字节顶点数据，日志记录对应 CS 哈希和 `(game)`。移除规则后再核对一次原值。包内 Hunting HUD 与 VitePress 构建另行验证。见 `build/r47-live-final.log`、`build/r47-hud.log`、`build/r47-hashes.log` 和 `build/r47-docs.log`。目标游戏和硬件显卡仍待验证。

下轮可从 `src/DirectX11/ShaderRegex.cpp` 的 `get_dcl_temps`、`update_dcl_temps`、`substitute_temp_regs` 和 `insert_declarations` 继续，复用寄存器上限、声明位置和重复声明处理，参照 DX11 F-296、F-297 在实际着色器上回读。后续还要对照 DX11 验证显式文件与正则命令同时存在时的命令链接，以及显式文件被驱动拒绝后同阶段的正则选择。磁盘正则缓存、`filter_index`、普通计算命令列表和 DXIL 仍在差距范围内。

## 2026-12-01 交接 · 第 46 轮

基线 `bd367f2`。使用旧包内代理，两个带 `.Pattern` 的 `ps_5_0` 组都没有写入持久变量，F10 后没有产生预期的 `regex-results.ini`。原生图形回归还复现了另一条路径：主节与子节只差大小写时，一个组退化为仅按模型匹配，导致原本应保留的绿色像素被跳过。见 `build/r46-package-baseline.log`、`build/r46-pattern-baseline.log`。

DX11 和 DX12 共用 PCRE2 的编译、逐行锚点、大小写、匹配及模式文本窄字符转换。DX12 用仓库原有的 DXBC 反汇编器读取原始着色器。先检查模型和排除哈希，只有存在候选 Pattern 时才在 Mod 锁外反汇编并匹配。同一配置代际内，同一着色器的命中和未命中均可跨 PSO 复用。F10 清除两类结果，重新取得锁后按代际发布。无效正则、命名捕获与 `temps` 冲突、尚未接入的替换或声明子节会禁用当前组。DX11 的实际解析器只接受一个精确的 `.Pattern`；多个独立组都可匹配，`.PatternA`、`.PatternB` 不能作为同组的并列规则。

DX11 的 INI 表接受大小写不同的父节名，ShaderRegex 运行时有序表则按声明拼写查找。用两个真实的 `ps_5_0` 着色器交叉测试时，旧查找丢掉 Pattern，原本不匹配的常量着色器也触发了组。现在解析器从 INI 表取父节的声明拼写，再链接 Pattern 和 Replace；有序表的执行顺序保留。对同一份配置做修改前后对照，规范拼写的缓存指纹均为 `2eedce53`，需要修正父节拼写的配置由 `765b3999` 变为 `7d5eb959`。F-199 验证两个着色器的命中与未命中、大小写、重复 Pattern 的首节优先、字面 `#`、命名多 Pattern 的拒绝及实际 Replace；F-186 用真实 DXBC 核对替换、重新组装和磁盘缓存。见 `build/r46-f199-checksum-before.log`、`build/r46-f199-after.log`、`build/r46-f186.log`。

DX12 的普通图形 PSO、设备管线流和管线库流各读回 100 个像素。新增的 15 个绘制覆盖同模型的正反例、已创建与新建管线、重复绑定、F10 更换条件、排除哈希、非法正则、错误子节、重复 Pattern 首节优先、字面 `#`、`temps` 名称冲突与空 Pattern。两个命中组从含点号的命名空间加载，按 DX11 组名顺序执行后，运行时变量为 12。定向回归 3/3、完整 DX12 CTest 20/20、DX11 CTest 17/17 均通过。DX11 上游为 `9c6b40d5`，无新增提交；VitePress 构建通过。见 `build/r46-pattern-final.log`、`build/r46-dx12-final.log`、`build/r46-dx11-final.log`、`build/r46-upstream.log` 和 `build/r46-docs-final.log`。

x64 Release TIMING 包的三个 DLL 与构建目录逐一核对 SHA-256，`d3d12.dll` 为 `ED44FE00B38ED17CA8F3971C2CD5CB2C0302D0A164A6DA43C99A72D3017126F5`。独立 WARP 进程加载打包 DLL，在真实绘制中测试两个图形命令列表。首次 F10 保存的变量对是 `(17, 0)`，互换正则后保存为 `(17, 91)`；第一组动作已改写为 31，此时未触发。相同包通过 Hunting HUD 回归。见 `build/r46-hashes.log`、`build/r46-published-warp.log`、`build/r46-published-hud.log`。本轮尚未在目标游戏或硬件显卡上复测。

下一轮从 DXBC `.Pattern.Replace` 继续。DX11 的 `ShaderRegexPattern::patch` 负责 PCRE2 替换，`ShaderRegexGroup::apply_regex_patterns` 决定整组的命令是否链接。DX12 已有原始汇编、共享汇编器和第 45 轮的原生管线回退。先以两个实际像素着色器验证改写和不匹配，再覆盖多个组的顺序、显式 ShaderFixes 的优先级、替换失败和 F10 恢复。`.InsertDeclarations`、临时寄存器分配、`filter_index`、普通计算命令列表和 DXIL 继续单列。

## 2026-12-01 交接 · 第 45 轮

基线 `ad45eaf`。DX11 的 `Hunting.cpp::ReloadShader` 在设备成功创建新着色器后才更换旧对象。DX12 的各着色器阶段由驱动一起链接为管线状态对象（PSO）。在基线上把已经生效的计算补丁改为访问根签名中没有的 `u7`，HLSL 编译成功，驱动拒绝创建 PSO，同一游戏管线的两次派发都从预期的 9 个线程退回 64 个。图形测试中，一个引用未绑定 `b0` 的 PS 同时使可用的 GS 替换失效。包内旧 DLL 的 48 字节 GPU 读回也复现了计算问题。见 `build/r45-baseline-final.log`、`build/r45-package-baseline.log`。

DX12 沿用原有着色器文件加载、缓存及共享 DX11 汇编逻辑。`DX12ShaderFixPipeline.cpp` 在锁外创建原生管线，成功时直接采用。驱动返回 `E_INVALIDARG` 或 `DXGI_ERROR_UNSUPPORTED` 后，按可共同使用的新阶段数从多到少验证组合。相邻阶段可以一起更改接口。回退按同目录、同一游戏 PSO 上次接受的阶段计算；已有原生 PSO 仍完全适用时直接复用。删除文件会先剔除对应历史，切换目录会清空历史。运行时在发布时核对当前代际，缓存到下一次 F10，并在日志与屏幕警告中标出退回上次替换或游戏代码的阶段。其他驱动创建错误留给后续绑定重试。

WARP 图形回归通过普通设备入口、设备流和管线库流分别核对 85 个像素，包括失败重载、保留其他有效阶段、需要一起链接的 GS 与 PS、删除配对阶段，以及录好的命令列表重放。计算回归核对 25 次派发。新增五次依序得到 9、64、9、11、64 个线程，覆盖旧替换、首次失败、再次绑定、修正和删除。还核实回退复用了此前已成功执行的原生计算 PSO，并在新配置代际发布。定向回归 4/4，完整 DX12 CTest 20/20、DX11 CTest 17/17，VitePress 构建通过。DX11 上游仍为 `9c6b40d5`，新增提交数为 0。见 `build/r45-native-check.log`、`build/r45-dx12-final-ctest.log`、`build/r45-dx11-final-ctest.log`、`build/r45-docs.log` 和 `build/r45-upstream.log`。

x64 Release TIMING 三个打包 DLL 的 SHA-256 均与构建产物一致，`d3d12.dll` 为 `4AB63AEDF26C0CEA1A597A37DFC9E02D9AA84AE03523413B6CDF088AA0200276`。独立 WARP 进程加载包内代理后，真实重载和调度读回 48 字节。拒绝后得到三组 `11,22,33,44`，修正后得到三组 `12,23,34,45`，日志包含对应 CS 哈希和 `(previous)`。Hunting HUD 回归另行通过。见 `build/r45-package-hashes.log`、`build/r45-package-warp.log`、`build/r45-package-hud.log`。本轮未在目标游戏或硬件 GPU 上运行，也未注入设备移除或显存耗尽。

下一轮从 DXBC 的 `[ShaderRegex*.Pattern]` 匹配和命令列表触发继续。DX11 的 `ShaderRegexPattern::compile/matches` 和 `ShaderRegexGroup::apply_regex_patterns` 已有生产实现；DX12 的 `ShaderModelMatchesRegex` 和加载阶段仍跳过带 Pattern 的组。先用相同模型的两个真实着色器区分匹配与不匹配，并覆盖排除规则、多个 Pattern 和 F10；文本替换、声明插入和 DXIL 汇编仍在差距表中。

## 2026-12-01 交接 · 第 44 轮

基线 `2d020c0`。在主配置指定 `[Rendering] override_directory=补丁 A/Shaders` 后，用上一轮打包 DLL 启动 WARP 工作负载，目录创建断言失败。见 `build/r44-package-baseline.log`。原来的替换加载器取主 INI 旁的 `ShaderFixes`，F9 和 MCP 则单独从代理 DLL 的路径推导目录。

DX11 和 DX12 现在共用显式路径解析。相对路径从代理 DLL 起算，支持绝对路径。DX11 继续通过自己的目录创建函数处理访问权限，对超过既有缓冲区的设置报告配置警告。DX12 在启动和 F10 完整加载时创建配置指定的目录；未填写这个键时沿用主 INI 旁的 `ShaderFixes`，显式空值关闭文件替换和 F9。新索引和目录同时发布。同目录下的失败编辑可以保留上次成功替换，切到另一个目录会清除历史。新目录不可创建时报告警告。原加载器在主 INI 读不到时也可能成功返回用户设置，进而发布空配置；`build/r44-dx12-directory-first.log` 记录了该失败。运行时现在先核对主 INI 已读入，再发布配置与目录。

F9 在收到请求时保存目的地。着色器二进制与反汇编写完后才发布，已有文件保留。MCP 从代理状态的 `shader_fixes_path` 列出和读取文件。旧版 DLL 没有这个字段时，客户端沿用旧版 F9 的目录规则。仅 Hunting HUD 模式的启动和 F10 也会更新目录。

原生 WARP 回归在同一计算命令列表内核对 20 次派发。新增的六次分别得到 5、5、5、64、64、9 个着色器调用，覆盖有效补丁、等价路径下的错误编辑、缺失主 INI、被普通文件占用的目录、显式空值及恢复默认目录。用真实 PSO 的身份作为抓取记录，固定 F9 请求、F10 和工作线程的先后次序，确认在途导出写回原目录。完整 DX12 CTest 20/20 通过，DX11 CTest 17/17 通过。DX11 的生产解析器已覆盖相对路径、绝对缓存目录、空值、缺省及超长路径。DX11 上游检查为 `9c6b40d5`，无新增提交。VitePress 构建通过。见 `build/r44-dx12-ctest.log`、`build/r44-dx12-directory.log`、`build/r44-dx11-final-ctest.log`、`build/r44-upstream.log` 和 `build/r44-vitepress.log`。

x64 Release TIMING 三个 DLL 与构建输出逐一核对 SHA-256，`d3d12.dll` 为 `C6D2CC2F89585727952ABFA9DDC5187667162641F0683755D3A72027B9CBFCCF`。独立 WARP 进程实际加载包内代理，依次使用中文相对路径、通过 include 指定的超过 520 字符的 Windows 扩展绝对路径、空值和默认目录。验证了 F9 二进制、反汇编、四个摘要文件、MCP 列表及读取、已有替换文件的内容和时间戳，以及切换前后各 48 字节的计算结果。使用相同 DLL 复跑 Hunting HUD 及仅诊断模式的 F10 成功。旧版状态报文的路径兼容另作本地检查。详见 `build/r44-package-final.log`、`build/r44-package-hashes.log`、`build/r44-package-live.log`、`build/r44-package-hud.log` 和 `build/r44-mcp-compat.log`。打包用例复跑命令见第 42 轮。目标游戏及硬件 GPU 待验证。

下一轮从驱动拒绝替换 PSO 后的回退继续。入口是 `DX12ShaderOverrideRuntime.cpp` 的 `DX12ModGetReplacementPipelineState`，应通过真实图形和计算管线分别验证首次失败、同目录热重载、删除补丁、重新绑定与已录制命令的生命周期。DXIL 汇编另列待办。

## 2026-12-01 交接 · 第 43 轮

基线 `0d5b623` 上，独立的 `<hash>-ps.txt` 没有生成缓存，`<hash>-cs.txt` 要求派发 13 个线程，WARP 查询仍返回游戏的 64 个。复现命令为 `ctest --test-dir build/dx12-goal-audit -R 'dx12_(graphics_stream|cached_compute_pipeline)$' --output-on-failure`，记录见 `build/r43-baseline.log`。

DX12 在启动和 F10 时识别 `<hash>-<阶段>.txt`，按 DX11 顺序选择两个二进制、HLSL 和汇编。DX11 与 DX12 直接使用同一份 Flugan 汇编器和签名解析器。默认保留游戏的 DXBC 容器，只替换 SHDR/SHEX 代码，按实际字节位置修正后续区块偏移。启用 `[Rendering] assemble_signature_comments` 时从注释重建签名。两条路径只为汇编结果准备一次可写容器。完整汇编成功时按 `cache_shaders` 写同名普通 `.bin`，并精确匹配文本时间。F9 的 `.asm.txt` 保留作分析，复制为 `.txt` 后才成为替换候选。

首次装载时，个别指令的解析错误可以警告后跳过，这种结果不会写入缓存。已经成功装载的同一管线和阶段在重载出错时保留上次使用的代码。文件与游戏代码完全相同时，只记录该阶段已成功装载，后续编辑按热重载处理，当前绑定直接使用游戏管线。删除全部对应候选后重载会清除这段历史。SM6 原始容器不会送入 DXBC 汇编器。

DX12 的传统图形 PSO、设备管线流、管线库各回读 73 个像素，核对原始签名与注释签名、两种文本共存时的选择、无缓存的部分汇编、严格重载、删除以及完全相同字节码的重载历史。14 次计算派发核对了 DXBC 文本替换后的 13 个线程、移除后的 64 个线程以及 SM6 容器面对 DXBC 文本时仍为 16 个线程。完整 DX12 CTest 20/20 通过，日志见 `build/r43-dx12-ctest.log`。DX11 上游仍在 `9c6b40d5`，本次检查无新增提交。

DX11 完整 CTest 17/17 通过，独立 F-171 使用 WARP 接受加长指令块的着色器，并从重组容器中逐字节核对附在代码之后的游戏私有数据。VitePress 构建通过。x64 Release TIMING 包内三个 DLL 均与对应的构建输出 SHA-256 相同，`d3d12.dll` 为 `AB2103265251CC815BF1203658EB066F1A90CB6EDBBA7428895FAC152AFC3BE6`。独立进程加载包内代理，修改实际 F9 反汇编中的 UAV 写入指令后，回读到连续三组 `(9, 8, 7, 6)`。移除汇编和缓存后恢复原来的 48 字节。调试层与 Hunting HUD 检查均通过。日志见 `build/r43-dx11-ctest.log`、`build/r43-dx11-f171.log`、`build/r43-vitepress.log`、`build/r43-package.log`、`build/r43-package-live.log` 和 `build/r43-package-hud.log`。打包 DLL 的两条复跑命令见第 42 轮。目标游戏和硬件 GPU 尚待实测。

下一轮优先接入 DX11 的 `[Rendering] override_directory`。替换目录涉及运行时扫描、F9 导出和 MCP 文件读取，当前三者分别在 `DX12ModRuntimeLoad.cpp`、`DX12ShaderDump.cpp`、`scripts/dx12-mcp.py` 取路径。需核对初次加载和 F10 切换目录时的发现、缓存与上一阶段历史清理，并用打包 DLL 验证导出和读取落在配置选择的目录。DXIL 汇编以及驱动拒绝新管线时的回退单独跟踪。

## 2026-11-30 交接 · 第 42 轮

基线 `252596b`。在主配置仅包含 Rendering 设置时，向 ShaderFixes 添加 `<hash>-ps_replace.txt`。设备和管线库两个图形流入口都未生成预期的缓存，基线失败见 `build/r42-baseline.log`。DX11 的首次替换在 `HackerDevice::CreateShader` 中按二进制、HLSL、汇编依次尝试。重新加载已知着色器时，`Hunting.cpp` 的 `ReloadShader` 在新代码和着色器创建成功后才换掉旧对象。

DX12 在两个二进制候选都不可用后编译同名 HLSL。默认使用原始字节码的阶段和模型，支持 ShaderOverride 的 `model`。SM4／SM5 复用 DX11 的 FXC Unicode 路径、包含文件及诊断处理。SM6 复用现有 DXC 加载器，传入原始目标、主文件路径和包含目录。`[Rendering] cache_shaders` 默认关闭，开启后先写完临时文件并设置源码时间，再核对配置代数并替换缓存。编译期间保持主文件的读句柄，缓存写入失败时仍可使用内存中的结果。FXC 的 `recursive_include` 控制嵌套头文件的基准目录，DXC 使用原生包含规则。

每个有替换的 PSO 按阶段保留曾成功绑定的字节码。重载后的源码编译失败时只沿用该阶段的上次结果，首次失败保留游戏原始阶段。文件在一次重载中消失时随即清除对应历史，即便本次配置从未绑定该 PSO。已录制命令仍持有自己的管线。磁盘缓存只校验主文件修改时间，单独改头文件或切换编译模型时应更新主源文件时间或删除缓存。

WARP 在传统图形 PSO、设备管线流、管线库三个入口各核对了 62 个像素，覆盖嵌套 include、缓存有效和过期、缓存写入失败、显式模型、编译失败后保留成功阶段，以及移除文件后清除历史。计算管线的 11 次派发依次返回 `32, 32, 32, 64, 64, 64, 64, 8, 16, 7, 7`，包含源码解锁后原 PSO 的重试，以及 SM6 替换和包含文件出错后的重载。D3D12 调试层检查通过。DX12 完整 CTest 20/20、DX11 完整 CTest 17/17；另单跑 DX11 的 F-153，验证真实 FXC 包含文件、缓存时间和像素结果。VitePress 构建通过，DX11 上游 `9c6b40d5` 无新增提交。本机记录分别见 `build/r42-dx12-ctest.log`、`build/r42-dx11-ctest.log`、`build/r42-dx11-f153.log`、`build/r42-vitepress.log` 和 `build/r42-upstream.log`。

x64 Release TIMING 包的三个 DLL 均与构建输出逐个核对 SHA-256，包内 `d3d12.dll` 为 `06802A3E5E58C250AE636EF5AE6FC4B5BB34DC290EF99810543E67BC1E9E9941`。独立进程加载该 DLL 后，已通过 MCP 的着色器缓存读取、48 字节 UAV 替换与恢复、交换链重建、诊断转储和 Hunting HUD 检查。集成测试首跑在交换链重建时失败，所用工作负载缺少 PR #11 已合入的 Present 围栏等待。重新编译 `dx12_mcp_live` 后，使用同一 DLL 和调试层从头复跑通过。记录为 `build/r42-package.log`、`build/r42-package-live.log`、`build/r42-live-host-build.log`、`build/r42-package-live-final.log` 和 `build/r42-package-hud.log`。复跑前先在相应 MSVC 环境构建 `dx12_mcp_live`，再执行下列命令。目标游戏和硬件 GPU 尚待实测。

```powershell
python scripts/test-dx12-mcp.py --dll x64/Release/d3d12.dll --workload build/dx12-goal-audit/src/DirectX12/dx12_mcp_live.exe --debug-layer
python scripts/test-dx12-mcp.py --dll x64/Release/d3d12.dll --workload build/dx12-goal-audit/src/DirectX12/dx12_mcp_live.exe --hunting-hud-only --debug-layer
```

下一轮处理 DX11 `ReplaceASMShader` 对应的 `<hash>-<stage>.txt` 路径。先核对 `src/D3D_Shaders/SignatureParser.cpp` 中 `AssembleFluganWithOptionalSignatureParsing` 的依赖、对原始 DXBC 签名和其他容器块的保留，以及 `[Rendering] assemble_signature_comments`。DXIL 汇编与 DXBC 使用不同格式，需分别验证。自定义 ShaderFixes 目录、Bundle 状态继承及游戏绘制内逐条切换 VB/IB 仍在差距表中跟踪。

## 2026-11-30 交接 · 第 41 轮

基线 `08d562b`。移除所有 ShaderOverride 声明后，两个图形管线流入口的 WARP 回读都显示 GS 替换未生效，计算测试也无法取得替换 PSO。DX11 的 F-153 另复现了目录名含 `.bin` 时仍使用过期缓存的问题，当时它截取的是路径中第一个 `.bin`。基线日志为 `build/r41-baseline.log`、`build/r41-dx11-baseline.log`。

启动配置加载和 F10 会扫描主配置旁的 ShaderFixes，按原始哈希和阶段建立索引。没有 ShaderOverride 的独立文件可以通过游戏的 PSO 绑定生效，无需启用绘制命令匹配。目录枚举发生错误时记录错误码，首次绑定仍按标准文件名尝试打开。原有显式声明在首次绑定时也保留按路径发现文件的能力。两个后端共享 `_replace.bin` 优先、普通 `.bin` 次之的顺序，以及对已打开二进制和同名文本精确比较最后修改时间的实现。

首选字节码等于原始着色器时保留原样。首选不可读时可以选择有效的普通文件，该选择持续到下一次重载。如果两个文件均无可用结果且发生读取错误，绑定暂用原始管线，同一 PSO 下次绑定即可重试。F10 只关闭 mod_load 时配置代数不会递增，重复绑定的快速路径也要核对替换执行开关。

WARP 在传统图形 PSO、设备管线流和管线库三个入口各回读 51 个像素。新增的 11 个像素覆盖独立 GS、首选文件与游戏原码相同、文本时间早于／晚于／等于缓存、独占首选时选用普通文件、普通缓存失效、只禁用加载后重新绑定、重新启用以及删除最后一个有效文件。错误哈希、未知阶段、子目录均未开启文件替换。传统、流和库创建的计算 PSO 在没有 ShaderOverride 时均实际派发 32 个线程，移除缓存后恢复 64 个。D3D12 调试层通过。完整 CTest 通过 DX12 20/20、DX11 17/17，DX11 F-153 独立回读验证和 VitePress 构建均通过。DX11 上游 `9c6b40d5` 新增提交为 0。日志见 `build/r41-dx12-ctest.log`、`build/r41-dx11-ctest.log`、`build/r41-dx11-shader.log` 和 `build/r41-vitepress.log`。

x64 Release TIMING 包内的三个 DLL 均与构建输出的 SHA-256 一致，`d3d12.dll` 为 `B06DED17A2C93EDF1AC9A6E2ED8EC86D560F214634A8D97695AE74C88BD46DEB`。独立进程加载包内 DLL 后通过 WARP、D3D12 调试层和 Hunting HUD 检查。日志见 `build/r41-package.log` 和 `build/r41-package-hud.log`。目标游戏和硬件 GPU 尚待实测。

下一轮从 ShaderFixes 的 HLSL `<hash>-<stage>_replace.txt` 编译入口继续，对齐原始模型选择、编译失败后的回退，以及配套二进制缓存写入和重载。汇编文本、DXIL 编译能力、`[Rendering] override_directory` 和游戏环境验证仍待分别核对。

## 2026-11-30 交接 · 第 40 轮

基线 `b4e7f50`。DX11 的普通 GS、HS、DS 创建入口都经过 `HackerDevice::CreateShader`。DX12 此前会保存这三个阶段的字节码，但替换管线只读取 VS、PS 的文件。基线 WARP 测试在传统图形 PSO、设备管线流和管线库三个入口回读到相同的失败结果。各阶段单独替换后颜色仍为原始红色，三个阶段各自配置的跳过规则也未生效。日志见 `build/r40-baseline.log`。

DX12 现按原始哈希读取五个图形阶段的二进制。相同字节码和缺失文件保留该阶段原样。一个文件被独占时，当前绑定回退到原始管线，下一次绑定同一 PSO 会重试整组。输入布局和调用者 PS 的派生管线继承绑定时的全部替换。设备和管线库共用同一实现。两个后端共用图形着色器覆盖的遍历顺序 VS → HS → DS → GS → PS。DX12 的模型匹配与帧分析按原始阶段、哈希和模型登记，历史摘要保留已销毁 PSO 的身份。

WARP 分别通过传统描述、设备管线流和管线库加载管线，各回读 40 个像素，并在重载后重放了旧命令。新增的 13 个像素覆盖无替换、HS／DS／GS 各自替换、三者组合、与调用者 PS 及输入布局组合、独占文件释放后的同 PSO 重试、按三个原始哈希分别跳过，以及还原文件后恢复。另从 PSO 摘要核对五个原始哈希与模型，绘制实际执行 HS、DS、GS 的命令，并命中 GS 模型规则。三个入口均通过 D3D12 调试层检查。日志见 `build/r40-stage-audit.log`。

DX11 的 WARP 回归通过真实 `Draw` 检查了五个着色器阶段的前置和后置命令。HS 前置命令解绑 GS 后，同一次绘制的 GS 前置与后置都随之消失。测试首次在规则安装前绑定着色器，触发了 DX11 原有的无规则快速路径。按游戏时序先安装规则再重新绑定后，分别观测到 `vhdgpVHDGP` 和 `vhdpVHDP`。DX11 上游仍为 `9c6b40d5`，新增提交为 0。

完整 CTest 通过 DX12 20/20、DX11 17/17。VitePress 构建通过。x64 Release TIMING 包中的三个 DLL 与构建输出的 SHA-256 一致。`d3d12.dll` 为 `66CBA8E4F85E83DF63198471511151FE6D4D43665CD5EFAA5DCCED74472CE3F4`，独立 WARP 进程加载包内 DLL 后通过调试层、Hunting 和 HUD 检查。目标游戏与硬件 GPU 实测待进行。日志见 `build/r40-dx12-ctest.log`、`build/r40-dx11-final-ctest.log` 和 `build/r40-package-hud.log`。

下一轮处理 ShaderFixes 的独立文件发现、`<hash>-<stage>_replace.bin` 与普通 `.bin` 的优先级，并核对与同名文本的时间戳。当前 DX12 二进制入口仍要求对应的 ShaderOverride 声明。HLSL／汇编文本替换、Bundle 状态继承与游戏绘制内逐条切换 VB/IB 仍待对齐。

## 2026-11-30 交接 · 第 39 轮

基线为 `9e32b66`。WARP 的原生销毁通知确认 16 个管线状态对象（PSO）已全部销毁，此时旧版仍保留 16 份创建描述。现在每个原生 PSO 通过私有接口登记自己的地址和诊断序号。对象销毁时将这对值交给回收队列，下一次创建管线、提交命令队列、运行 Present 维护或重载配置时才释放描述、根签名引用、派生管线和匹配缓存。空闲期间最后一批通知会等待下一次维护。回收前核对序号，防止旧通知删除同一地址上的新管线。F9 和帧分析继续按序号查历史着色器信息。[微软私有接口寿命说明](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12object-setprivatedatainterface)

录制线程的缓存不再持有游戏 PSO 的 COM 引用。其他线程销毁管线后，录制线程下次查找时会重新判断着色器和覆盖规则。已录制的替换管线由该次录制使用的命令分配器持有。着色器计划只保存在当前 DLL 的内存中，首次查询现在会保留创建 PSO 时已经编译好的计划。

WARP 回归 `dx12_pipeline_lifetime` 创建 12 批、每批 16 个原生计算 PSO，由另一线程释放游戏包装器。额外持有原生引用的对象仍可查询，最后一个原生引用释放后，每批活动描述都回到零。此次有 58 次同一地址被不同着色器复用，逐次核对了派发哈希和跳过规则，并按序号取回全部 192 个历史摘要。地址复用次数由分配器决定。

无交换链的 WARP 队列另用围栏挡住一次提交。原游戏 PSO 已销毁且活动记录为零时，已录制的替换 PSO 仍存活。解除围栏后，管线统计读回 1 次 CS 调用，符合替换着色器的线程数。原命令分配器 Reset 后收到替换 PSO 的销毁通知。D3D12 调试层检查通过。日志见 `build/r39-before.log` 和 `build/r39-replay-audit.log`。

完整 CTest 通过 DX12 20/20、DX11 17/17。DX11 上游仍为 `9c6b40d5`，新增提交为 0。VitePress 构建通过。x64 Release TIMING 包内三个 DLL 与各自构建输出的 SHA-256 一致，`d3d12.dll` 为 `C7B6985F8486D263B73277679D25623F3D7E866D4B3035D5F5B6338B01BA7E24`。包内 DLL 在独立 WARP 进程通过调试层、Hunting 与 HUD 检查。日志见 `build/r39-dx12-final-ctest.log`、`build/r39-dx11-final-ctest.log` 和 `build/r39-package-hud.log`。

后续先核对 DX11 的几何、外壳和域着色器替换入口，再补齐 DX12 对应的二进制替换及图形回读。Bundle 状态继承与游戏绘制内逐条切换 VB/IB 仍待对齐。本轮尚未在目标游戏或硬件 GPU 上测量。

## 2026-11-30 交接 · 第 38 轮

基线为 `600386f`。设备 `ID3D12Device2::CreatePipelineState` 与管线库 `ID3D12PipelineLibrary1::LoadPipeline` 现在都把包装过的根签名转换为原生指针，并在创建成功后登记 Mod 重建所需的游戏描述。原始流的字节与调用者的根签名指针不变。流的遍历按 SDK 的子对象布局和指针对齐规则进行。遇到未知类型或不完整的子对象时，跳过该流的替换，并清除该地址此前的重建记录。[微软管线流格式说明](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_pipeline_state_stream_desc)

图形变体通过原生管线流重建，保留原有子对象及扩展字段。输入布局、语义字符串、流输出、着色器和视图实例位置均使用已保存的数据。替换字节码时舍弃驱动旧 PSO 缓存。显式绘制覆盖的状态可以补入原流省略的子对象。计算流提取原始 CS、根签名、节点与标志，沿用原有的计算替换逻辑。两条图形入口沿用第 36 轮与 DX11 共用的输入布局算法。

WARP 的两个独立进程分别经设备与管线库绘制并回读 27 个像素，原始哈希、同时替换 VS/PS、调用者 PS、布局覆盖、热重载、旧命令重放均符合预期。软件设备报告支持视图实例化和深度边界，两组测试都把视口 0 裁剪为空，仅让视口 1 绘制。模板引用和深度边界分别挡住了对应像素，恢复状态后下一像素重新着色。自定义绘制把原流中省略的采样掩码设为零，只屏蔽该次绘制。计算统计分别覆盖传统、直接创建的流、管线库加载的流，三者的 CS 调用数均从替换时的 32 恢复为 64。目标游戏、硬件 GPU、网格管线以及扩展光栅化器的硬件效果仍待验证。

DX12 Release 完整 CTest 19/19 通过，含新增的两个管线流入口。畸形输入回归另查末尾截断、未知类型、重复类型、错误对齐和旧地址记录的失效。DX11 上游仍为 `9c6b40d5`，新增提交为 0。DX11 上游回归首次与编译并行时达到 60 秒时限，独立复跑用时 27.61 秒，随后完整 CTest 17/17 通过。VitePress 构建通过。x64 Release TIMING 包三个 DLL 与构建输出的 SHA-256 均一致，`d3d12.dll` 为 `0AB1DFC879B9232C75DED3A28FCADF395820CCDD33C0FC4188E88104D2EC39CC`。包内 DLL 在独立 WARP 进程通过调试层、Hunting 与 HUD 检查。日志见 `build/r38-final-audit.log`、`build/r38-dx12-ctest.log`、`build/r38-dx11-final-ctest.log` 和 `build/r38-package-hud.log`。

下一轮检查原始 PSO 销毁后创建描述及缓存的回收。当前记录以原生指针为键，需用反复创建、释放和地址复用验证跨代命中与内存占用。Bundle 状态继承、游戏绘制命令列表内逐条切换 VB/IB 及其他着色器阶段仍在差距表中。

## 2026-11-30 交接 · 第 37 轮

基线为 `4874ce7`。原先包装设备一旦在创建 PSO 时替换字节码，就会用替换后的哈希登记游戏管线。绑定时取得的替换指针也可能在配置重载后失效。本轮在创建时登记游戏的原始描述和哈希，在绑定时选择当前配置的 VS/PS/CS。已绑定的二进制字节码随录制状态保存。第 36 轮共用的 DX11 布局算法和 DX11 源码均沿用原实现。

生成调用者布局或自定义 PS 变体时，使用该次绑定的确切字节码。缓存同时区分游戏原始 PSO、规则代际、二进制代际、布局和自定义图形状态。F10 后再次绑定同一 PSO 会重新选择替换。缺失文件和相同字节码按配置代际缓存。普通命令列表、初始 PSO、Reset 和 ClearState 使用同一选择逻辑。[用户用法](../usage/dx12/shaders.md)

在已知命令分配器的录制路径上，分配器持有实际用到的替换和变体 PSO，成功重置分配器时清除。这样旧录制在重载后仍可重复提交。首次观察时已在录制、无法取得分配器的原生命令列表沿用原有的提交回收路径。[D3D12 命令分配器重置约定](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset)

WARP 图形回归逐个比较了 22 个像素。覆盖游戏原始哈希匹配、同时替换 VS 和 PS、输入布局与显式绘制的自定义 PS 叠加、绘制后恢复、F10 前后再次绑定、移除替换和初始 PSO。重放时先用 fence 挡住队列，三个命令列表换到新分配器并关闭，再放行旧录制，回读的颜色与透明度全部符合预期。计算回归用管线统计查询实测，替换启用时一次 dispatch 执行 32 个 CS 调用，移除文件、重载并重新绑定原 PSO 后执行 64 个。另验了首次观察已在录制的原生命令列表时记录的原始和实际 PSO。见 `build/r37-replay-audit.log`。

DX12 Release 和 DX11 Release 完整 CTest 各 17/17 通过。DX11 上游 `9c6b40d5`，新增提交为 0。VitePress 构建通过。x64 Release TIMING 包的三个 DLL 与对应构建输出逐个核对了 SHA-256，`d3d12.dll` 为 `E4029EB37127DC2AD1EFCA158B3FE4762DACCBC110E447C6860C4A99934887BD`。包内 DLL 在启用调试层的独立 WARP 进程通过 Hunting 和 HUD 检查。日志见 `build/r37-dx12-final-ctest.log`、`build/r37-dx11-ctest.log`、`build/r37-docs-final.log` 和 `build/r37-package-hud.log`。目标游戏画面与硬件 GPU 待验证。

后续应检查 `CreatePipelineState` 和管线库 `LoadPipeline` 的图形流入口，保留对齐、未知子对象和扩展状态，验证能够安全重建的范围。Bundle 继承和游戏命令列表内逐条切换 VB/IB 仍单列跟踪。

## 2026-11-30 交接 · 第 36 轮

基线为 `11263cd`。DX12 在有原始描述的游戏图形 PSO 上支持 `vbN->elementformat(semantic,index)` 和 `vbN->elementoffset(semantic,index)`。索引使用当前命令列表变量和绘制上下文求值。规则在显式 draw 前按批应用，未显式绘制时在原始游戏 draw 前应用。每次绘制结束后还原 PSO。用法见[命令列表](../usage/dx12/command-lists.md)。

两端共用 `src/common/InputLayoutOverride.h` 中的语义规范化、数值边界、元素匹配和同槽偏移调整。DX12 按原 PSO、配置代际、实际元素格式与偏移及调用者图形状态缓存管线。未匹配的动态索引不会新增缓存项。无效调整或不支持的顶点格式保留先前有效布局。PSO 变体沿用命令列表的 GPU 延迟释放机制。

WARP 通过包装设备创建图形 PSO，加载着色器哈希匹配的 INI，并通过包装命令列表实际绘制。回读覆盖槽 31 的格式缩短、位于描述数组前方的颜色元素随之移动、显式偏移、动态索引未匹配、负数和小数索引、错误槽号、BC1 顶点格式回退、提交前重载和随后直调原生绘制的状态恢复。初次测试管线创建返回 `E_INVALIDARG`，补齐测试像素着色器与 VS 对应的 `SV_Position` 输入后通过。共享的槽号解析器也拒绝会溢出到槽 0 的十进制后缀。

DX11 上游 `9c6b40d5`，新增提交为 0。DX11 Release 完整 CTest 17/17，含原有 WARP 布局回归。早期并发验证遇到 DLL 链接占用、上游回归超时，最终整组通过，上游回归用时 26.29 秒。日志见 `build/r36-dx11-verified-ctest.log`。VitePress 构建通过。x64 TIMING 包三个 DLL 与各自构建输出 SHA-256 一致，`d3d12.dll` 为 `54F8E5B0C0285EA3D44E54F540A7C4EEDBC6AD06CBE281DDABD066CDD42AA10A`，独立进程通过调试层下的 Hunting 和 HUD 验证。见 `build/r36-package-hud.log`。目标游戏与硬件 GPU 待验证。

DX12 Release 完整 CTest 17/17。专项目标还用零顶点的第一次显式绘制建立蓝色布局，再请求不支持的 BC1 格式，最终蓝色像素来自第二次绘制。见 `build/r36-dx12-final-ctest.log` 和 `build/r36-layout-final.log`。

下一轮可接着处理已经启用二进制着色器替换的游戏 PSO。现有作用域会保留正在使用的替换管线。需从实际替换字节码创建输入布局变体，并在游戏绘制后还原正确的替换管线。流式 PSO、Bundle 以及游戏命令列表内逐条切换 VB/IB 的组合仍需单独核对。

## 2026-11-30 交接 · 第 35 轮

基线为 `8a08857`。独立 Present 元素支持逐行改绑或清空 `vb0` 至 `vb31`，`draw = auto` 只取该次绘制的 VB0。Mod 的索引和顶点视图共用按设备和资源名管理的缓冲区，跨重载沿用第 34 轮的 GPU fence 释放机制。普通双参数 `draw` 也可计算数量和起始顶点，数量求值为零时保留显式零绘制语义。

对照 DX11 的 `FillInMissingInfo` 和 `get_vertex_count_from_current_vb` 后，把命名缓冲的步长选择和两端原有的 77 项 DXGI 格式大小映射抽到了 `src/common`。已按基线源码逐项核对格式与字节数。对于带有顶点绑定的 Present，加载时检查 VS 的输入签名，依赖游戏顶点属性的调用链继续在游戏 draw 入口触发。独立着色器可以读取 `SV_VertexID`、`SV_InstanceID`。用法见[图形元素](../usage/dx12/custom-shaders.md)。

WARP 的双槽几何测试发现，旧 DX12 资源加载器只识别五种格式名，导致 `R32G32_FLOAT` 位置缓冲的默认步长取了整个文件大小。本轮让 `ParseDx12ResourceFormat` 直接读取 DX11 的格式名称表，保留原有的十进制编号和 `DXGI_FORMAT_` 前缀。格式用途和设备支持仍由实际创建 IB、SRV 或 UAV 的接口各自检查。

DX12 Release 完整 CTest 为 17/17。实际 Present/Present1 像素读回覆盖父阶段绑定、逐条别名快照、非整除步长、缺失文件、越界步长、显式零数量和重载后的顶点数量变化。另用已知输入布局走生产绑定函数，在槽 0 读取位置、槽 31 读取颜色，清空高槽后再次绘制，核对红、蓝两半的像素。回归还遍历 DX11 表中的全部 116 个格式名称。初次测试管线创建失败，补齐测试像素着色器的输入签名后暴露出资源格式解析缺陷，修复后整组通过。日志见 `build/r35-vertex-audit.log`、`build/r35-verified-vertex-audit.log`、`build/r35-dx12-ctest.log`。

DX11 上游为 `9c6b40d5`，新增提交为 0。DX11 DLL、回归程序均已重新构建，17/17 CTest 和独立 F-155 WARP 用例通过。VitePress 构建通过。x64 Release TIMING 包的三个 DLL 与构建输出 SHA-256 一致，`d3d12.dll` 为 `2B9EB45F106F19ECC5A3DEE4E62BED85B69D4F7255D7629D3D0FC3BFF53CD7FF`，独立 WARP 进程的调试层、Hunting 和 HUD 检查通过。日志见 `build/r35-dx11-ctest.log`、`build/r35-dx11-f155.log`、`build/r35-format-package.log`、`build/r35-package-hud.log`。目标游戏与硬件 GPU 待验证。

下一轮可从游戏布局覆盖接手。DX11 现有配置使用 `vb0->elementformat(position,0)` 和 `vb1->elementoffset(texcoord,0)` 修改已绑定布局。`src/DirectX11/tests/layout_override_regression.cpp` 覆盖动态语义索引、格式大小变化后的偏移修正和恢复原布局。DX12 已有 `DX12ResolveCallerGraphicsPipeline` 和 `DX12CallerPipelineScope` 管理调用者 PSO 变体与恢复，可沿此入口验证正常 draw、原生 PSO 创建失败和热重载。

## 2026-11-30 交接 · 第 34 轮

基线为 `3b786c9`。在主交换链的 `[Present]` 中，独立 VS/PS 元素可以使用 Mod 自带的 R16/R32 索引缓冲区，执行 `drawindexed`、`drawindexedinstanced` 和 `drawindexed = auto`。绑定时解析别名，每条绘制记录当时的绑定和参数。普通三参数索引绘制也支持用表达式计算起始索引和有符号基顶点。使用路径和 INI 示例见[图形元素](../usage/dx12/custom-shaders.md)。

索引数量复用 DX11 和 DX12 共用的 `migoto::IndexCount`。DX12 的场景替换和 Present 使用相同的索引视图构造。设备通道持有该代绘制实际引用的资源，重载后等最后一次提交的 fence 完成再释放。空帧也执行到期清理。没有自有索引绑定的调用链保留原有首个游戏 draw 的触发时机。旧元素回放遇到显式索引绘制时跳过，避免用默认四顶点图形替代。

DX12 Release 的 17 项 CTest 全部通过，见 `build/r34-dx12-ctest.log`。`TestPresentIndexBuffers` 在 WARP 的 Present/Present1 上读回左右像素，覆盖 R16/R32、跳过前置索引、绘制第二个实例、自动计数包含第二个三角形、逐条切换别名、空绑定、错误格式、超范围、零实例和缺失文件重载。另在绘制回调处核对三参数表达式产生的负基顶点。队列阻塞时卸载最后一个 Mod，推进超过八个 CPU 帧后，销毁回调仍未触发。放行 GPU 后读回原定画面，下一次空闲 Present 触发旧索引资源的销毁回调。目标游戏、硬件 GPU 和跨物理设备切换仍待验证。

DX11 上游仍为 `9c6b40d5`，新增提交为 0。DX11 Release 完整 CTest 17/17 通过，日志为 `build/r34-dx11-ctest.log`。VitePress 文档构建通过。x64 Release TIMING 包的三个 DLL 与各自的构建输出逐个核对了 SHA-256。`d3d12.dll` 为 `F2AF73EBB8558A6C72DB1EF17DD7CA748DD0C88BA18DDFF0064639E95CDD6477`，包内 DLL 通过独立 WARP 进程的调试层、Hunting 和 HUD 检查。日志为 `build/r34-final-package.log` 和 `build/r34-package-hud.log`。

下一轮可从顶点输入接手。DX11 的 `UpdateInputLayout` 修改当前已绑定布局，独立 DX12 元素的 `DX12CustomShaderPipeline` 当前创建空布局。应先区分两种使用场景，再分别核对 Mod 自带 VB 的步长、`draw = auto` 和游戏布局覆盖。依赖游戏 IA 状态的绘制、`from_caller` 和间接命令仍待对齐。

## 2026-11-30 交接 · 第 33 轮

基线为 `690aa48`。DX11 的 `HackerDXGI.cpp` 在原生 Present 或 Present1 前后分别运行一条命令列表。DX12 以主交换链为入口，标量列表和具备独立 VS/PS、显式非索引 draw 的元素可以在空帧执行。嵌套普通列表继承当前阶段，显式调用进入子列表的两个阶段；自定义着色器默认在 pre 调用一次。每次绘制单独保存 IniParams 和像素纹理绑定。代码复用按键与 Constants 的阶段执行器、DX11 的显式调用规则，以及原有的 DX12 绘制参数求值和后缓冲区提交路径。

两端读取 `src/common/tests/IniPresentPhaseCases.h` 的六组样例，检查 pre/post、局部变量、父列表和两层嵌套 abort。DX12 的 `TestPresentCommandLists` 还调用 WARP 的 Present、Present1、测试呈现和次交换链。图形用例在双缓冲交换链连续翻转，分别读取左右像素，检查两个阶段选择的缓冲区、每阶段两条绘制、IniParams 和纹理别名变化。用法见[命令列表](../usage/dx12/command-lists.md)和[图形元素](../usage/dx12/custom-shaders.md)。

DX11 上游检查仍为 `9c6b40d5`，新增提交为 0。DX11 Release 完整 CTest 为 17/17，共享样例也单独通过 `--audit-item Present-phases`。初次并行构建期间版本生成器子进程超过自带的 15 秒时限，完成构建后原样重跑通过。日志见 `build/r33-dx11-ctest.log` 和 `build/r33-final-dx11-ctest.log`。面向使用者的 VitePress 文档构建通过，见 `build/r33-docs.log`。

DX12 Release 完整 CTest 为 17/17，见 `build/r33-verified-dx12-ctest.log`。x64 Release TIMING 打包成功，三个 DLL 与各自构建输出的 SHA-256 一致。包内 `d3d12.dll` 的 SHA-256 为 `CC00D8D6452AE2FBCFDC8A525B1CA18687CFA68E92D5E3A988E2148B5C0185E0`，启用调试层的独立 WARP 进程完成 Hunting 和 HUD 检查，见 `build/r33-package-hud.log`。

下一轮可从显式绑定 Mod 自带索引缓冲区的图形元素接手。可复用 `DX12LoadedResources.cpp` 的加载结果及 `DX12CommandListExecutor.h` 中建立索引视图的规则，用 WARP 对照 R16/R32、起始索引和有符号基顶点。带 IA 绑定、索引绘制、调用者作用域或计算命令的整个 Present 仍由首个适用 draw 触发，当前回归检查该路径不会在交换链上重复执行标量部分。没有显式绘制的旧式图形元素也保留原有处理。目标游戏及硬件交换链待验证。

## 2026-11-30 交接 · 第 32 轮

以 `5e71b95` 为基线对齐 `effective_dpi`。DX11 和 DX12 共用 `src/common/EffectiveDpi.h`。两端都取窗口所在显示器的有效 DPI，有系统接口时临时切换线程的 DPI 感知上下文，查询结束后恢复。DX12 的 Constants 首次求值可以读取主显示器，实际 Present 采样后供按键和命令列表读取。用法见[运行时参数](../usage/dx12/runtime-values.md)。

本轮上游仍为 `9c6b40d5`，新增提交为 0。回归包含 DX11 的实际表达式、DX12 的 Constants 与 WARP 交换链按键回调。监视器接口替身负责重现 150% 与 200% 缩放、低值、查询失败及系统接口缺失。本机枚举到一台 96 DPI 显示器，跨不同缩放显示器移动游戏窗口仍待实机验证。

DX11、DX12 最终完整 CTest 均为 17/17。DX11 上游主回归早先数次触及 60 秒时限，复制同一测试程序、DLL 和图像夹具到独立目录后，以 `--fixture-isolated` 跑完用时 135.79 秒。最终原样复跑 CTest 时，该项用时 31.41 秒。两端结果见 `build/r32-dpi-final-dx11-ctest.log` 和 `build/r32-dpi-dx12-ctest.log`。

VitePress 和 x64 Release TIMING 打包通过。包内三个 DLL 的 SHA-256 均与对应构建输出一致，包内 `d3d12.dll` 在启用调试层的 WARP 进程通过 Hunting HUD 检查。记录见 `build/r32-dpi-docs.log`、`build/r32-dpi-package.log` 和 `build/r32-dpi-package-hud.log`。

下一项从 `HackerDXGI.cpp` 的 pre/post Present 独立回调接手。DX12 的 `DX12ModPreparePresentReplacement` 目前在帧内首个绘制记录命令，主交换链在 Present 前合成元素。需要核对无绘制帧、嵌套 abort、测试 Present 以及包含 GPU 命令的混合列表。

## 2026-11-30 · PR #11 集成

基于主线 `36c9f36` 审核 [PR #11](https://github.com/StarBobis/ProjectBunny/pull/11) 的 `58825dd`。直接绘制替换、独立计算着色器和 MCP 诊断的用户入口见 [DX12 命令列表](../usage/dx12/command-lists.md) 和 [MCP](../usage/dx12/mcp.md)。合并保留第 31 轮的 Constants 初始化与新配置的执行开关。

- 捕获期间禁用 MCP 时会停止记录，已提交的 GPU 查询会一直保留到 fence 完成。回归在队列上阻塞真实工作，覆盖提交期间禁用、首次发信号失败、旧命令列表重放和下一次捕获。
- 帧分析清单导出根签名的着色器可见性。绘制计划区分同一寄存器上的顶点和像素贴图，旧清单缺少阶段时把候选列入待核实项。
- 修复交换链重建测试中仍在显示的后缓冲区被提前释放、长帧后 MCP 丢掉已到达的请求、失败转储留下空文件的问题。WARP 测试实际重建四次交换链，再触发预期崩溃，从转储中读回异常、线程和栈内存。
- DX12 Release 的 17 项 CTest 全部通过。TIMING 的 MCP 全流程、提交唤醒与 GPU 时间线、Hunting HUD、三组阶段开关及热重载均在 D3D12 调试层下通过。独立 GPU 子用例也检查调试层错误。日志见 `build/pr11-final-*.log`。
- DX11 的 17 个测试项均有通过记录。整组运行时上游主回归触及 60 秒时限，单独复跑用时 34.23 秒并通过。见 `build/pr11-quiet-dx11-ctest.log` 和 `build/pr11-dx11-isolated-upstream.log`。VitePress 构建通过。目标游戏画面和硬件队列行为待验证。

## 2026-11-30 交接 · 第 31 轮

本轮以 `fc9a7c0` 为基线。该合并保留了原 `backup/dx12-refactor` 的头文件拆分。原提交 `eacfa0d` 可从主线历史查到。DX11 上游检查读到 `9c6b40d5`，新增提交数为 0。

- DX12 的 `[Constants]` 和按键使用同一套标量命令列表编译和执行逻辑，显式调用的阶段选择继续复用 DX11 抽出的 `RunExplicitCommandListPhases`。初始化时先登记全局声明。pre 和 post 的终止状态相互独立。可执行的子列表终止时，会结束本次父调用。
- 恢复用户设置时，只有执行到的赋值才会覆盖已声明的持久变量。扫描未知设置仍可识别未执行的存档条目。pre 结束后清除本次初始化的持久变量修改标记。post 即使改回原值，也会将实际发生过的修改提交给保存逻辑。
- 两端共用 `src/common/tests/IniConstantsAbortCases.h` 的 10 组配置。DX11 由 `dx11_upstream_regression --audit-item Constants-abort` 调用正式的 `InitIniParams`。DX12 由 `dx12_runtime_audit` 在首次加载和用户重载时核对相同结果，并检查退出保存后的用户文件。
- 本轮验证通过：DX11 的 17 项 CTest、DX12 的 3 项 CTest，以及 x64 Release TIMING 的 DLL 打包构建和 VitePress 使用文档构建。上述回归在本机运行。
- 下一轮可从 DX11 的 `HackerDXGI.cpp` 和 DX12 的 `DX12CommandListExecutor.cpp` 核对 Present 前后的独立回调，再处理绘制与计算。逐项核对解释执行和静态执行计划中的提前返回，以及宿主的原始 GPU 命令是否仍应提交。分支内局部变量的词法遮蔽、Constants 中需要 GPU 上下文的命令仍待单独核对。游戏内验证待进行。

## 2026-11-30 交接 · 第 30 轮

这一轮从 `ffe0c05` 接续。相对第 29 轮的 `fb64988`，主线新增了 DX11 资源及调色板来源追踪（`5345a8b`）和旧用户设置处理（`ffe0c05`）。上游检查仍为 `9c6b40d5a12743439182f215450001a84744bd39`，新增提交数为 0。

- 两端共用 `src/common/IniCommandListPhases.h` 中从 DX11 抽出的显式列表阶段选择与恢复逻辑。DX12 在 `DX12KeyCommandLists.cpp` 的按键列表编译和执行入口处理 `handling = abort`、`pre handling = abort` 与 `post handling = abort`。终止状态沿当前调用链返回，独立的按键监听者和下一次回调各自重新开始。
- 回归样本位于 `src/common/tests/IniKeyAbortCases.h`。抽取前的 DX11 F-193 已单独通过同一套用例。DX12 回归使用 WARP 交换链实际调用 Present，输入采用可重复的手柄状态。可参考[命令列表示例](../usage/dx12/command-lists.md)复测目标游戏。
- 最终版本通过 DX11 的 17/17 项 CTest 及 DX12 的 3/3 项 CTest，日志为 `build/abort-key-dx11-tests.log` 和 `build/abort-key-dx12-tests.log`。VitePress 及 x64 Release TIMING 打包均通过，见 `build/abort-key-docs.log` 和 `build/abort-key-package.log`。三个打包 DLL 的 SHA-256 均与构建输出一致。目标游戏尚未运行。
- 继续对齐时，先核对 `DX12ConstantsVmUtils::Initialize` 的声明登记、初始化执行和用户设置恢复边界。Present、绘制及计算还需分别处理动态解释、静态执行计划、嵌套调用和原始 GPU 命令。此轮仅接入按键执行入口。

## 2026-11-28 交接 · 第 29 轮

本次工作停在按键条件对齐。代码基线是本仓库 DX11 的 `0ce23af`，前一轮检查点是 `2fe507f`。本轮代码、回归、使用文档与本节同次提交。可用 `git log -1 --diff-filter=A -- src/common/IniExpressionOperands.h` 找到该检查点。上游检查在本轮读到 `SpectrumQT/XXMI-Libs-Package` 的 `9c6b40d5a12743439182f215450001a84744bd39`，新增提交数为 0。上游逐项验证状态单独保存在 `docs/dx11-upstream-sync.json`。

### 已合入的工作从哪里找

| 范围 | 提交与作用 |
| --- | --- |
| ShaderRegex 与绘制 | `66848dd` 实现按组排除 Hash，`73f4e70` 支持显式实例绘制参数，`071a4c1` 从有效 IA 视图推导自动绘制数量，`753f863` 提供原始直接绘制参数，`69295c4` 提供计算蒙皮原始派发参数 |
| 表达式 | `8ea57d6` 二进制字面量、位比较和幂，`d82316d` 一元函数，`3ac9c70` 位运算，`5785b34` 随机数，`c5abf88` float32 算术与比较，`ed422c8` 逻辑短路，`67a230c` 图形常量 |
| 配置与用户设置 | `e2063c7` 命名空间和只读标量，`bd0ac38` 原子保存并保留未加载 Mod 的设置，`9a38c95` 清理未知项，`238656c` 组合键与清空用户设置，`ffa7773` 早期配置求值顺序，`8c4b49e` 文件头条件 |
| 输入和过渡 | `7287576` Hunting/HUD 热键，`9080d1f` XInput，`5298eaf` 逐档循环，`ea55c81` 标量过渡与按下/释放阶段，`f2354b6` 输入延时，`31efd47` 前台过滤，`b66790c` 按来源控制输入 |
| 帧与诊断 | `d3a557c` 帧号、时间与 FPS，`bdfa277` 帧分析活动状态，`2fe507f` Hunting 模式和重载。已有 DX12 配置省略 `[Hunting] hunting` 时，保留此前的快捷键和当前开关状态 |

### 本轮实现与边界

- DX11 与 DX12 共用 `src/common/IniExpressionOperands.h` 的关键字与命令列表外操作数规则，共用 `src/common/IniParameterName.h` 的分量名及索引解析。DX11 保留原有的设备对象、参数分配、求值器和 C++17 构建。DX12 中 `x`、`x0`、`x00` 引用同一 CPU 参数，GPU 绑定仍待对齐。
- DX12 的普通数值配置和按键条件现在会在求值前检查作用域。`random(2) + frame_time` 作为数值配置无效且不消耗随机样本，命令列表仍可读取 `frame_time`。按键可读取已声明的全局变量、分辨率等合法操作数，两侧逻辑表达式均求值。有效且绑定了按键的分辨率条件会在首个实际 Present 采样，未绑定及无效条件不会开启采样。
- 普通 Key 取第一条非空 `condition`，读取上限为 259 个 UTF-16 代码单元。解析失败会告警并让该按键按无条件执行。循环按键读取完整的逗号分档条件，错误回退仅影响对应档。用法见 [按键与变量](../usage/dx12/keys.md)。
- 共用样本在 `src/common/tests/IniKeyConditionCases.h`。DX11 的 `ini_expression_regression.cpp` 核对表达式，`key_cycle_audit.inl` 的 F-193 验证实际配置注册和按键回调。DX12 的 `runtime_audit.cpp` 中，`TestKeyConditions` 核对回调与错误回退，`TestKeyCyclesOnPresent` 在 WARP 交换链验证首次读分辨率。DX11 用例须先通过设备创建 IniParams 资源，再执行 Constants，本轮已修正测试夹具的这一初始化顺序。

### 复跑与接手

| 本轮最终验证 | 结果 | 本机记录 |
| --- | --- | --- |
| DX11 Release 完整 CTest | 15/15 通过，含上游主回归及其 WARP 用例。修正夹具后也单独运行了 F-193，通过 | `build/key-scope-d11-verified.log` |
| DX12 Release 的 CTest | 3/3 通过，覆盖着色器模型、含 WARP 的运行时审计、独立进程早期配置 | `build/key-scope-d12-verified.log` |
| VitePress | 构建通过 | `build/key-scope-docs.log` |
| x64 Release TIMING 包 | 构建通过。逐个核对 SHA-256，包内的 `d3d11.dll`、`d3d12.dll`、`d3dcompiler_47.dll` 均与对应构建产物一致。游戏内验证待进行 | `build/key-scope-package-final.log` |

在仓库根目录的 x64 MSVC 开发环境中可复跑下列命令。此处的两个测试目录均为 Ninja Release，DX12 测试目录启用了 `BUILD_TESTING` 和 `DX12_AUDIT_TESTS`。最后一条生成 x64 TIMING 包，输出至仓库的 `x64/Release`。

```powershell
python scripts/check-dx11-upstream.py
cmake -S . -B build/dx11-dump-validation -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build/dx11-dump-validation --target DirectX11 dx11_upstream_regression
cmake --build build/dx11-dump-validation --target dx11_legacy_version_regression dx11_toolkit_audio dx11_proxy_smoke dx11_crash_diagnostics_host dx11_loader_test_host
ctest --test-dir build/dx11-dump-validation --output-on-failure
cmake -S . -B build/dx12-goal-audit -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DDX12_AUDIT_TESTS=ON
cmake --build build/dx12-goal-audit --target DirectX12 dx12_runtime_audit dx12_shader_model_audit
ctest --test-dir build/dx12-goal-audit -R '^dx12_' --output-on-failure
npm run docs:build --prefix usage
.\scripts\build-cmake.ps1 -Configuration Release -Platform x64 -ReleaseTiming -ReleasePackage
```

下次可从命令列表的 `handling = abort` 接手。DX11 在 `src/DirectX11/CommandList.cpp` 中把它登记到 pre 和 post，并由 `AbortCommand::run` 更新当前执行状态。DX12 的 `src/DirectX12/Config/DX12Config.h` 已有 `handling = skip` 分支。对齐前先用相同 INI 在 DX11 确定嵌套 `run`、显式 pre/post、下一独立回调各自的终止范围，再核对 DX12 的普通命令列表、按键回调及静态执行计划。该项此次尚未实现。

更大的待办按本文开头的七个功能范围追踪。其中 ShaderRegex 的文本改写、通用资源复制和资源池、GPU IniParams、独立自定义计算着色器、逐绘制帧分析仍需分别实现并验证。游戏实测待进行，可用含合法条件、错误条件及逐档条件的 Mod，在首次显示和 F10 重载后分别核对触发结果、日志告警及画面。
