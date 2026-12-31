# INI 与命名空间

DX12 与 DX11 一致，优先读取 `d3d12.dll` 所在目录的 `d3dx.ini`，其次回退到进程工作目录（若两处存在内容不同的 `d3dx.ini`，启动时会发出冲突警告）。INI 文件应使用 UTF-8（带或不带 BOM 均可）；UTF-16 BOM 文件在启动与加载阶段都会被直接拒绝并报错，含非法 UTF-8 字节的文件会输出带具体行号的警告并将非法字节替换为 `U+FFFD`（保留其余合法 UTF-8 中文/Unicode 字符）；注释行仅识别 `;`（不将 `#` 静默当作注释），节头兼容 `]` 后尾部注释与未闭合节头；`[Include*]` 中的未知键会发出 `Unrecognised entry` 告警，且 `user_config` 仅在根配置精确 `[Include]` 节中生效；加载期同时会对节外孤立行、缺少 `=` 的无效行与未闭合括号等结构异常输出诊断警告。配置路径确定后，include 与资源以所属文件的位置解析。

```ini
[Include]
include = Common\settings.ini
include_recursive = Mods
exclude_recursive = DISABLED*
exclude_recursive = desktop.ini
user_config = d3dx_user.ini
```

`include` 加载指定文件，`include_recursive` 递归加载目录。两者都可重复。路径分隔符请统一使用反斜杠 `\`（避免 Windows `PathRemoveFileSpecW` 在含正斜杠 `/` 的路径下解析相对目录异常）。根配置 `[Include]` 的 `exclude_recursive` 对所有递归扫描生效，包括由子文件发起的扫描。子文件还能为自己发起的扫描追加排除规则。显式 `include` 不受这些规则影响。F10 重载时重新读取规则。用户设置最后加载，覆盖持久变量默认值。

### 按条件加载整个文件

在第一个节名之前写 `condition`。要临时停用一整个文件，可以将条件设为 `0` 并按 F10。改为 `1` 后再次重载，文件中的声明就会生效。

```ini
namespace = Example
condition = 0

[Constants]
global $enabled = 1
```

条件在加载或 F10 重载时求值。结果为零就跳过本文件，其中的变量、快捷键和嵌套包含都不会注册。多行 `condition` 按书写顺序处理，遇到第一个零就停止读取该文件。

文件条件支持常数、数学运算和静态设备标志。引用 Mod 变量、绘制参数、时间或 `random()` 会产生带文件位置的诊断，随后跳过该文件。其他包含文件仍会加载。活动用户设置文件自身的条件无效时，重载会保留上一份配置及设置文件。

## 可用配置入口

| 节 | 用途 |
| --- | --- |
| `[Loader]` | 外部加载器与进程门控（`target` / `targets = A.exe \| B.exe`、`check_target_even_without_loader`、`module`、`loader` 等） |
| `[Device]` | 交换链分辨率、刷新率过滤、全屏切换、窗口消息控制与自定义缩放（`upscaling`、`upscale_mode = 1` 次级交换链） |
| `[System]` | 代理链（`proxy_d3d12`）、`load_library_redirect`、前台输入检查、MCP 服务、启动模式、直绑预留槽与色彩空间检测 |
| `[Rendering]` | 着色器目录、缓存、贴图自动检测（`auto_check_texture_slots`）、更新跟踪（`track_texture_updates`）、`IniParams` 寄存器与运行期求值优化 |
| `[Logging]` | Release 与 TIMING 通用 4 级日志（`log_level = disabled\|warning\|info\|debug`）、`show_warnings`、`unbuffered`、`debug_locks` 锁顺序死锁环检测与 `crash_dump` |
| `[Hunting]` | Hunting 模式、F8 帧分析选项、5 页性能 HUD 与内置快捷键 |
| `[Input]` | 快捷键的初始状态、开关键、禁用范围与轮询优化（`optimize_hotkey_dispatch`） |
| `[DX12Gates]` | 按阶段启停 Mod 管线、描述符记录与物理镜像（详见[MCP 逐阶段性能测试](./mcp#逐阶段性能测试)） |
| `[Constants]` | 全局变量、持久声明与 IniParams 初始化 |
| `[Present]` | 每帧命令 |
| `[Key名称]` | 按键 |
| `[Preset名称]` | 按帧触发/排除的标量覆盖与过渡预设 |
| `[CommandList名称]` / `[BuiltInCommandList名称]` | 复用命令与内置命令列表 |
| `[Resource名称]` | 文件资源、占位资源、可写计算缓冲与持久 `RWTexture2D` |
| `[Pool名称]` | 通用资源与变量池（`ring`、`fifo`、`static` 与 `spatial` 空间池） |
| `[Filter名称]` | GPU 感知哈希（dHash）与格式/置信度贴图过滤器，供 `ps-t[Filter*]` 与 `->HammingDistance(...)` 使用 |
| `[TextureOverride名称]` | 资源与绘制匹配 |
| `[ShaderOverride名称]` | 按着色器 Hash 匹配 |
| `[CustomShader名称]` / `[BuiltInCustomShader名称]` | 自定义绘制/计算 |
| `[ShaderRegex名称]` | 按模型、排除哈希和 DXBC／DXIL 指令匹配运行绘制或派发命令，用 Pattern.Replace 改写 DXBC 指令或保持原管线接口的 DXIL 指令 |

解析器识别部分 DX11 节名用于兼容，不等于运行时实现其功能。完整边界见[兼容范围](./compatibility)。

## 临时禁用快捷键

`[Input]` 的 `input` 决定首次加载时是否启用快捷键，默认为 `on`。可以配置一个始终可用的开关键；`optimize_hotkey_dispatch`（默认 `1`）控制是否在单帧内对同一虚拟键共享一次轮询快照（设为 `0` 恢复逐绑定轮询）。`[Key*]` 写入只读 `locked` 全局变量或未声明 `$var` 时，加载期会输出配置警告。

```ini
[Input]
input = on
input_disable_mode = mods
toggle_input = ctrl alt F7
```

| 禁用范围 | 按下开关键后的效果 |
| --- | --- |
| `mods`（默认） | 暂停通过 `include_recursive` 加载的文件里的 `[Key]`，包括循环的 `back`。主配置、显式 `include` 文件和 Hunting 快捷键仍可用。 |
| `all` | 同时暂停主配置、显式包含文件和 Hunting 的快捷键，包括 F10。再次按 `toggle_input` 可以重新启用。 |

如果同一文件既被显式包含，又出现在递归目录中，首次加载它的方式决定范围。当前一批配置里的包含指令会先处理，新文件自己的包含指令在下一批处理。修改 `namespace` 不改变范围。同一命名空间出现重复的 `[Key]` 节名时，以先加载的节为准。

重载会读取新的范围和开关键，并保留当前启用状态。在禁用期间松开 `hold` 键，重新启用后的第一帧会处理松开并恢复变量。

## 命名空间

递归加载的自定义节与变量按 INI 命名空间隔离。需要跨文件接口时，使用显式 namespace：

```ini
namespace = Example

[Constants]
global $enabled = 1

[CommandListUpdate]
$enabled = 1
```

从其他命名空间调用 `run = CommandList\Example\Update`。`[Present]` 和 `[Constants]` 仍为共享入口，内部命名变量保留所属命名空间。

## Loader 与系统设置

在 `[System]` 中设置 `check_foreground_window = 1` 后，只有游戏进程的窗口在前台时才处理 Mod 和 Hunting 快捷键。默认值为 0。若需要在另一个控制窗口中使用快捷键，可以填写它的完整标题，大小写必须一致。

```ini
[System]
check_foreground_window = 1
additional_foreground_window = My Controller
```

切到其他窗口时，正在进行的变量过渡会继续。已按下的 `hold` 会保持，回到允许的窗口后才检查按键是否已经松开。窗口标题最多可配置 259 个 UTF-16 代码单元。更换标题后按 F10 即可生效。删除标题再按 F10 会沿用上次的标题，重启游戏后才会清除该例外。

模板中的 `[Loader] target/targets/loader/check_target_even_without_loader` 驱动进程门控（`targets` 支持任意长度的 `|` 分隔可执行文件名列表且优先于 `target`，自动规范化 `/`→`\`、`\\?\` 与 UNC 路径，绝对路径按完整路径精确匹配，支持 DLL/EXE 双向目录树校验与 `rundll32.exe` 引导校验；配置了 `loader=` 且 `check_target_even_without_loader = 0` 时同目录非目标进程安全进入原生直通）；`module` 为 `d3d12.dll`，`launch`、`require_admin`、`delay` 等是否生效由外部加载器决定。

`[System]` 还支持以下运行期控制项（标“需重启”的项只在进程启动时读取）：

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `proxy_d3d12` | 空（默认 `System32\d3d12.dll`，需重启） | 自定义代理链下游 `d3d12` DLL 路径（支持相对 DLL 目录、绝对路径或按 `SearchPathW` 系统搜索），带自加载递归保护并在失败时自动回退至 `System32\d3d12.dll` |
| `skip_swapchain_wrap` | `0`（需重启） | 设为 `1` 时跳过 DXGI 交换链包装，直接返回原生交换链对象（适用于特殊宿主/叠层冲突排查，同步兼容 `GIMI_HOSTED_RESHADE_DLL` / `GIMI_HOSTED_RESHADE_CONFIG` 托管 ReShade D3D12 与多交换链动态主渲染交换链选举） |
| `load_library_redirect` | `2`（启用 `proxy_d3d12` 时自动为 `0`） | 拦截 `LoadLibraryExW` 对 `System32\d3d12.dll` 绝对路径的加载并重定向到本机代理 `d3d12.dll`（`0` 关闭、`1` 延迟启用、`2` 启动即安装；支持 `SUPPRESS_3DMIGOTO_REDIRECT` 单次线程级抑制与 `original_d3d12.dll` 绕过） |
| `extra_libraries` | 空 | 分号或换行分隔的隔离目录扩展 DLL 列表（支持环境变量展开与双引号路径），在加载器锁外使用独立依赖搜索路径加载并自动屏蔽自加载与 `System32\d3d12.dll`；配置后自动启用早期 `LoadLibrary*` IAT 引导以确保扩展先于 Streamline 等中间件加载；加载外部图形中间件后，全套 DX12/DXGI Wrapper 支持通过 `IID_ReShadeUnwrappedObject`（`{7F2C9A11-3B4E-4D6A-812F-5E9CD37A1B42}`）解包底层原生对象，且对 `DEFAULT` 堆、保留资源及不可 CPU 映射的 `CUSTOM` 堆 1D/2D/3D GPU 纹理自动直通（跳过包装以保护 NGX/Streamline/FSR 深度与引导贴图，同时保留完整原生追踪，Buffer 与 CPU 可访问的 `CUSTOM` 堆纹理保持包装）；若同目录存在 `pb_i18n.json` UTF-8 词典，自动为扩展内嵌 Dear ImGui 启用无侵入运行时本地化 |
| `allow_extra_swapchain_hooks` | `1` | 设为 `1` 时允许 `DXGIHooks` 与通过 `extra_libraries` 加载的模块、本地代理 `dxgi.dll` 及常见第三方图形中间件链式共存，自动解包命令队列并保留交换链拦截 |
| `bypass_foreign_private_devices` | `1` | 设为 `1` 时在游戏主 D3D12 设备完成包装后，允许第三方图形扩展/神经渲染辅助模块创建的私有辅助 D3D12 设备及显式 `System32\d3d12.dll` 加载直通，避免包装冲突 |
| `clear_unknown_settings` | `1`（模板显式设为 `0`） | `0` 保留未加载 Mod 的已保存变量；`1` 在连续两次显式重载观察到相同未知项后清理。用户设置写回采用与 DX11 共用的 SSMT 跨进程加锁原地合并与 `.ssmt-backup-<sha256>` 内容寻址备份机制 |
| `settings_auto_save_interval` | `60` | 持久设置自动保存间隔（秒）；负值禁用周期自动保存（正常退出经 `atexit` 安全刷盘，不在 `DLL_PROCESS_DETACH` 持加载器锁执行文件 I/O） |
| `screen_width` / `screen_height` | 自动探测（无效范围回退 `1920`/`1080`） | 窗口/后备缓冲尺寸无效时的 `window_width`/`window_height` 回退值（有效范围 `640..15360` / `480..8640`） |
| `dll_initialization_delay` | `0`（需重启） | 启动初始化延迟毫秒数 |
| `skip_early_includes_load` | `1`（需重启） | 设为 `0` 时在启动初始化阶段即同步加载包含文件；设为 `1` 时延后至延迟重载阶段（默认等待 2 帧） |
| `config_initialization_delay` | 省略时 `2` 秒（需重启） | 首次延迟重载等待秒数（负值启动时同步加载并禁用延迟重载、`0` 在首个 Present 立即触发、正值等待对应秒数） |
| `force_detect_color_space` | `0` | 设为 `1` 时对未声明 `color_space` 的 PNG/JPG/WIC 纹理自动检测 sRGB（见[资源与引用](./resources)） |
| `mcp_enabled` | `0` | 设为 `1` 开启本机 DX12 MCP 命名管道，支持 F10 重载开关 |
| `mcp_trace_startup_frames` | `0`（需重启） | 范围 `1`–`300`；在首个 Present 前即自动开启资源上传追踪窗口 |
| `timing_background` | `0` | TIMING 构建中即使关闭性能 HUD 也记录 API 明细计时 |
| `recording_variants` | `0` | 录制路径性能对照位掩码（`0`–`2047`，详见[MCP 录制变体](./mcp#读取-gpu-命令时间戳)） |
| `reserve_direct_draw_slots` | `0`（需重启） | 建堆时为 `run_direct_draw_batch` 预留可见 CBV/SRV/UAV 描述符槽 |
| `hunting_hud_only` | `0`（需重启） | 仅保留交换链 HDR、MCP、Hunting 与性能 HUD，跳过 Mod 加载和描述符记录 |
| `native_passthrough` | `0`（需重启） | 直接转发原生 D3D12 接口，跳过运行时钩子、Mod 加载和 MCP，用于无 Mod 帧率对照 |

#### `extra_libraries` 伴随本地化词典（`pb_i18n.json`）

在通过 `extra_libraries` 加载的扩展 DLL 同目录下放置 UTF-8 编码的 `pb_i18n.json`（允许 BOM），运行时会自动为扩展内嵌 Dear ImGui 界面提供无侵入文本翻译：先按 `exact`（含首尾空白裁剪）精确查表，未命中再匹配 `prefixRules`；命中 `prefixRules` 时，对其前后缀之间的中间片段自动应用 `fragments`（别名 `inlineFragments`）子串替换：

```json
{
  "exact": {
    "Settings": "设置"
  },
  "prefixRules": [
    { "prefix": "Frame time: ", "replace": "帧耗时: ", "suffix": " fps", "replace_suffix": " 帧/秒" }
  ],
  "fragments": {
    " ms / ": " 毫秒 / "
  }
}
```

### `[Rendering]`、`[Hunting]`、`[Logging]` 与 `[DX12Gates]`

`[Rendering]` 支持以下与 DX11 同名的键：

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `override_directory` | `<d3dx.ini 目录>\ShaderFixes` | `ShaderFixes` 加载与 F9 导出目录；显式设为空（`override_directory =`）将禁用加载与 F9 导出 |
| `cache_directory` | `<d3dx.ini 目录>\ShaderCache`（启用自动导出时回退） | `ShaderRegex` 磁盘缓存与自动着色器导出目录 |
| `cache_shaders` | `0` | 设为 `1` 时跨启动缓存 `ShaderFixes` `.bin` 与 `ShaderRegex` 匹配/补丁结果 |
| `shader_hash` | `3dmigoto` | 着色器哈希模式：`3dmigoto`（64 位 FNV-1a）、`embedded`（DXBC/DXIL 容器头部内嵌哈希）或 `bytecode`（白名单字节码与签名区块 CRC32C） |
| `texture_hash` | `1`（省略时） | 二维纹理内容哈希模式：`1` 为完整行精确哈希；显式设 `0` 使用 DX11 v1.2 `width*height*array` 字节预算 |
| `ini_params` | `120` | `IniParams` 在自定义计算着色器和独立 Present 着色器中绑定的 `t` 槽号（`0`–`127`；负值禁用） |
| `export_fixed` | `0` | 设为 `1` 时导出 `ShaderRegex` 候选文本（`_regex.txt`）与 `ShaderFixes` 编译/汇编二进制（`_fixed.bin`） |
| `export_shaders` | `0` | 设为 `1` 时自动将首次见到的游戏着色器反汇编为 `cache_directory/<哈希>-<阶段>.txt`（支持 DXBC 与 DXIL） |
| `export_hlsl` | `0` | 自动使用内置反编译器将 DXBC SM4/SM5 着色器导出为 `_replace.txt`（`1` 仅 HLSL、`2` 含原 ASM、`3` 含重编译 ASM 并遵循 `[ShaderOverride*] model =` 目标模型；同时作用于 F9 导出） |
| `export_binary` | `0` | 设为 `1` 时自动将首次见到的游戏着色器原始字节码导出为 `cache_directory/<哈希>-<阶段>.bin`（遇到同哈希字节码冲突时自动附加后缀避免覆盖） |
| `dump_usage` | `0` | 设为 `1` 时持续记录运行期绘制/派发的 SRV/RT/DSV/UAV/CopySource 并在 F8 之外也能按 DX11 XML 格式导出含 `<PeerShaders>` 与静态反射寄存器的 `ShaderUsage.txt` |
| `assemble_signature_comments` | `1` | DXBC 汇编时是否校验/保留签名注释 |
| `disassemble_undecipherable_custom_data` | `0` | F9 反汇编 DXBC 时保留无法识别的自定义数据段 |
| `patch_assembly_cb_offsets` | `0` | F9 反汇编 DXBC 时修补常量缓冲偏移注释 |
| `recursive_include` | `1` | `ShaderFixes` 编译 HLSL 时是否允许递归查找头文件 |
| `draw_has_override_slots` | 空 | 为 `draw_has_override` 配置参与检测的绑定槽位列表（支持 `ib`/`vb0..31`/`o0..7`/`oD`/`so0..3` 及 6 阶段 `-t`/`-cb`/`ps-u`/`cs-u` 与区间） |
| `auto_check_texture_slots` | 空 | 为每次图形绘制与计算派发自动执行 `CheckTextureOverride` 的固定槽位列表（如 `ps-t0 cs-t0`，支持无 `ShaderOverride` 触发、同绘制去重与 `handling = skip`） |
| `track_texture_updates` | `1` | 纹理更新内容哈希策略：`0` 保持首次哈希不随更新重算；`1` 在 `CopyTextureRegion`/`WriteToSubresource` 等更新时重算并在 `Clear*`/`ResolveSubresource*`/`DiscardResource` 时失效；`2` 启用完整更新与哈希污染追踪（记录 `orig_hash` 与 `M`/`U`/`C`/`S` 污染来源，导出至 F8 文件名、`log.txt` 与 `ShaderUsage.txt`） |
| `cache_resource_data` | `none` | 控制允许 `->HashRegion` / `->SpatialHash` 读取的缓冲类别（`none`/`vertex_buffer`/`index_buffer`/`constant_buffer`/`all`，空格分隔；无效项告警并复位为 `none`） |
| `track_region_hashes` | `0` | 设为 `1` 时启用全部缓冲数据缓存（覆盖 `cache_resource_data` 为 `all`，支持跨线程 `Map`/`Unmap` 与亚 4 KiB 局部写合并）、索引绘制 VB 区域哈希估算与区域优先匹配，并放宽 `draw_has_override` 对已绑定 IB/VB 的快速放行 |
| `dhash_mip_size` | `256` | GPU 感知哈希（dHash）计算优先选取的最小 mip 尺寸（`0` 表示始终使用 mip 0） |
| `dhash_allow_rehash` | `0` | 设为 `1` 时在纹理经 `CopyTextureRegion`/`CopyResource` 更新后允许重新计算 dHash，默认复用首次哈希缓存 |
| `allow_buffer_resize` | `1` | 控制 `[TextureOverride*]` 的创建期缓冲区扩容（`override_byte_width` / `override_byte_stride` + `override_vertex_count` 及 `VertexLimitRaise` 回退）；设为 `0` 时禁止扩容 |
| `rasterizer_disable_scissor` | `0` | 设为 `1` 时全局放宽光栅化裁剪矩形以禁用裁剪；仍可由 `[ShaderOverride]` 的 `disable_scissor = 0` 按着色器恢复原始裁剪 |
| `track_implicit_index_buffers` | `0` | 设为 `1` 时对跨多次 `DrawIndexedInstanced` 隐式复用同一索引缓冲区的绘制保持准确匹配（配合 `match_first_index` 等绘制参数过滤） |
| `mod_runtime_optimizations` | `1` | 运行期等价优化开关（关闭可做诊断对照） |
| `expression_short_circuit` | `1` | 逻辑表达式 `&&`/`||` 安全短路开关 |

```ini
[Rendering]
mod_runtime_optimizations = 1
expression_short_circuit = 1
```

例如在 `if $enabled && vertex_count > 0` 中，若 `$enabled` 为 0，就会跳过右侧比较。整个逻辑子表达式都满足 DX11 的可跳过条件时才会短路。`0 && random(1)` 仍会取一次随机数，含有时间读取或普通加减法的逻辑子表达式也会对两侧求值。

任一开关关闭、正在捕获帧或主 INI 的 `[Logging] log_level = debug` 生效时，逻辑运算对两侧求值。旧式 `calls = 1` 和 `debug = 1` 同时生效时也使用此规则。`[Logging]` 在 **Release 与 TIMING 全构建**均支持 4 级 `log_level`（`disabled`/`warning`/`info`/`debug`，Release 默认 `disabled` 保持零开销）、`show_warnings`（默认 `1`，设为 `0` 抑制全部非 Info 级告警叠字）、`unbuffered`（实时刷新日志）、`debug = 1` / `log_level = debug` 自动在 DLL 目录输出 `hooks_log.txt`（共享冲突时自动轮转 `hooks_log1..10.txt`）记录 Nektra 与 User32 MinHook 安装/卸载事件、`debug_locks`（运行期 `SRWLOCK` + `CRITICAL_SECTION` 锁顺序死锁环检测，含 `DeleteCriticalSection` 图清理、`module+0xoffset` 调用栈记录与附加调试器时 `__debugbreak()`）、`force_cpu_affinity`、`waitfordebugger` 与 `crash_dump`/`crash`（支持 F10 热重载；预创建常驻崩溃转储工作线程，崩溃时零 `CreateThread` 写出 `CrashDumps/` minidump）。

### 显示器与交换链（`[Device]`）

`[Device]` 控制 DXGI 交换链创建参数、分辨率探测、窗口缩放与全屏热键（修改交换链创建项后通常需重启游戏生效，全屏热键与分辨率模式支持 F10 重载）：

| 键 | 默认值 | 说明 |
| --- | --- | --- |
| `width` / `height` | `-1`（保持游戏原始值） | 覆写交换链后备缓冲宽度/高度（像素） |
| `refresh_rate` | `-1`（保持游戏原始值） | 覆写全屏显示模式刷新率（Hz） |
| `full_screen` | `0` | `0` 不干预；`1` 强制全屏；`2` 禁止切入独占全屏并覆写为窗口模式 |
| `filter_refresh_rate` | 无（逗号分隔 Hz 列表） | 在 `IDXGIOutput::GetDisplayModeList*` 中过滤仅允许列出的刷新率 |
| `allow_windowcommands` | `0` | 设为 `1` 时允许 `Alt+Enter` 等 DXGI 窗口切换命令（拦截屏蔽 `DXGI_MWA_NO_WINDOW_CHANGES`/`NO_ALT_ENTER` 的标志） |
| `get_resolution_from` | `swap_chain` | 指定 `res_width`/`res_height` 与 `SRES`/`SR*2`/`SR/2` 分辨率相对哈希来源：`swap_chain`、`depth_stencil`（应用 `>=640x480` 且非方/非 4:1 启发式过滤，且不被交换链创建/Present/Resize 覆盖）、`display_mode` 或 `window` |
| `upscaling` | `0` | 设为 `1` 时向游戏暴露虚拟缩放后备缓冲（`f_bb`），并在呈现阶段与真实交换链后备缓冲（`r_bb`）分离，可配合 `special = upscaling_switch_bb` 切换；创建或 `ResizeBuffers` 失败时自动原子回滚缩放状态 |
| `upscale_mode` | `0` | 配合 `upscaling = 1` 与窗口尺寸钩子选择缩放模式：`0` 使用虚拟纹理后备缓冲；`1` 创建隐藏窗口真实次级 `IDXGISwapChain3`（支持就地 `ResizeBuffers`，创建失败自动回退模式 `0`） |
| `toggle_full_screen` / `force_full_screen_on_key` | 空 | 绑定快捷键以切换全屏状态或强制进入全屏 |

`[Hunting]` 支持 `hunting`（`0`/`1`/`2`，省略时重载保留当前状态；`0` 禁用 Hunting 热键且运行时值 `hunting` 保持为 `2`）、`overlay_language`（`auto`/`zh-CN`/`en`，控制叠字与通知语言）、`repeat_rate`（默认 `6` 次/秒，`0` 关闭长按连发）、`overlay_buffer_hash_lifetime`（默认 `-1` 不自动过期，非负整数按未出现帧数淘汰 IB/VB 候选）、`dump_mips`（默认 `1`）、`analyse_options`、`verbose_overlay`、`monitor_performance_interval`（性能 HUD 刷新间隔秒数）、`tune_enable`/`tune_step`/`tune1_up`–`tune4_down` 及各内置热键（详见[定位与导出](./hunting)与[帧分析](./frame-analysis)）。`[Include] exclude_recursive` 支持与 DX11 一致的 PCRE2 通配符（`*`、`?`、中间与后缀通配）。

`[DX12Gates]` 提供 46 个按阶段开关，可隔离 Mod 管线、描述符逻辑记录、物理镜像、`texture_hash_eager` 和 `descriptor_native_palette_views`（需启动时启用）；完整列表见[MCP 逐阶段性能测试](./mcp#逐阶段性能测试)。

`mod_runtime_optimizations` 与 `expression_short_circuit` 在 `[Constants]` 之前读取，引用 Mod 变量（如 `$enabled`）时会回退到 1。`[System]` 的 `check_foreground_window`、`clear_unknown_settings`，以及 `[Input] input` 和 `[Hunting] repeat_rate` 也在此阶段读取。请使用字面量或不依赖 Mod 变量的表达式，例如 `repeat_rate = 2 * 2`。`[Input] input` 只在首次加载时生效。

F10 重载 Mod 配置和可热更新的 `[DX12Gates]`；DLL、注入方式和标注“需重启”的启动项变更需要重启。
