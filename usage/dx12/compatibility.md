# DX11 配置迁移范围

按当前仓库运行时整理。节名被识别或某个字段被存入内部结构，不等于已经接入执行。

| 功能 | DX12 |
| --- | --- |
| Include、递归加载、排除规则、命名空间 | 可用 |
| global/local/persist、分支、基本四则与逻辑表达式 | 可用 |
| Key cycle/hold/toggle、反向循环、标量过渡 | 变量和 IniParams 分量均可按线性或余弦曲线过渡，支持逐档条件、激活与释放回调，见[按键配置](./mods#让变量平滑变化) |
| TextureOverride、ShaderOverride | 可用，支持字段以对应参考页为准 |
| Resource 文件、资源别名、图形纹理 SRV 捕获 | 可用，依赖执行上下文 |
| CustomShader | 有独立执行路径，状态与资源支持不等同 DX11 |
| Present、CommandList | 可用；post 和嵌套边界不同 |
| ShaderRegex 无 Pattern 的模型筛选 | 可用 |
| ShaderRegex PCRE2 Pattern 指令匹配 | DXBC SM4／SM5、DXIL SM6 可用，支持 F10 重载 |
| ShaderRegex Pattern.Replace | DXBC 和保持原管线接口的 DXIL 图形与计算着色器可用，支持捕获引用和 F10 重载 |
| ShaderRegex InsertDeclarations 与 temps | DXBC SM4／SM5 支持逐行插入声明和分配临时寄存器。DXIL SM6 支持用 `.InsertDeclarations` 添加命名类型、模块内只读常量、默认地址空间的模块内可写变量、线程组共享内存和模块级函数原型，并可用 `temps` 自动分配 SSA 名称 |
| 显式 ShaderFixes 与 ShaderRegex 绘制命令 | 按实际绑定的着色器阶段决定优先级，支持 F10 和历史文件回退 |
| 着色器 `filter_index` | 可从命令列表读取六个阶段的索引，支持 ShaderOverride 和 ShaderRegex |
| 纹理 `filter_index` 与 `->tocandidate` | 绘制和普通游戏派发可[查询固定 SRV 槽的匹配](./texture-overrides#在命令列表中查询匹配)，支持空间 0 的 t0 到 t127 |
| ShaderRegex 磁盘缓存 | DXBC、DXIL 均支持跨启动复用命中、未命中和补丁。DXIL 补丁重新校验签名和游戏管线接口。见[缓存配置](./shaders#跨启动复用-shaderregex-结果) |
| ShaderRegex DXIL 指令改写 | 从 F9 导出的 DXIL 文本改写指令，保留根签名，使用 DXC 重新汇编和签名验证 |
| Pool、Region、动态槽与槽范围 | 不支持 DX11 扩展语法 |
| 资源 getter、`@/#`、dHash | 绘制和派发命令列表可读取命名资源的 `->width`、`->height`、`->array`、`->mips`、`->format`，见[命名资源](./expressions#读取命名资源的纹理属性)。还可读取[缓冲区步长](./expressions#读取缓冲区步长)、[命名缓冲和 SRV 槽的字节数](./expressions#读取缓冲区字节数)，以及[六个着色阶段 SRV 的格式和尺寸](./expressions#读取各阶段-srv-槽的格式和尺寸) |
| 一元数学函数、二进制字面量、幂、float32 位模式比较、位运算、位移 | 可用，见[表达式](./expressions) |
| `random(上限)` | 可用，支持变量、负上限和嵌套表达式 |
| `locked` | 支持只读全局标量，声明和持久化规则见[表达式](./expressions) |
| clear | 可清除命名的可写计算缓冲区，见[命令列表](./command-lists) |
| store | 绘制和派发命令列表可从命名上传缓冲区或游戏各着色阶段的 `*-cbN` 上传缓冲区读取 float32 到标量，见[命令列表](./command-lists#从缓冲区读取标量) |
| analyse_options | F8 捕获支持按绑定选取资源和 `persist`，见[帧分析](./frame-analysis#按调用选择导出资源) |
| `dump` 命令 | F8 录制期间可[导出命名资源](./frame-analysis#在命令列表中导出命名资源)，包括二维文件纹理的 JPEG 预览和二维纹理 GPU 副本的描述。暂不支持直接指定绑定槽或资源区间 |
| Preset 标量覆盖、激活条件、逐帧触发与排除 | 支持命名空间、命令去重、线性和余弦过渡，见[命令列表](./command-lists#用-preset-按帧覆盖变量) |
| 输入暂停模式、DX11 全局 Device/Rendering/Logging | 不按 DX11 语义执行 |
| 显式实例绘制 | 替换绘制支持 `drawinstanced` 和 `drawindexedinstanced`。独立 Present 图形元素支持前者 |
| 间接绘制与间接派发命令 | [独立 Present 图形元素](./custom-shaders.md#present-间接绘制)支持 `drawinstancedindirect` 和 `drawindexedinstancedindirect`，参数来自 Mod 只读缓冲。游戏绘制替换也支持这两条命令读取同次独立计算写入的参数，索引绘制按当前索引视图校验。独立计算 CustomShader 支持 [`dispatchindirect`](./shaders.md)。 |
| DX11 输入布局设置器、Stream Output | 不直接迁移 |
| DX11 立体驱动配置 | 不适用 |

## 迁移顺序

1. 先确认游戏的 DX12 加载方案。
2. 重新捕获 Hash、槽位、draw/dispatch 参数。
3. 从单个静态贴图或模型开始，验证资源格式与布局。
4. 加入按键、变量与条件逻辑。
5. 最后处理 GPU 蒙皮、自定义着色器和复杂状态。

游戏能启动、INI 没有报错都不足以证明替换路径已执行。每次只增加一类行为，对照原画面与禁用 Mod 的结果。
