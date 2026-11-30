# 着色器覆盖与模型筛选

## ShaderOverride

```ini
[ShaderOverrideExample]
hash = 0123456789abcdef
CheckTextureOverride = ps-t0
```

Hash 使用 64 位着色器标识。也可用 `handling = skip` 跳过命中着色器的操作，或在命中时调用命令列表。

一次绘制同时命中多个图形着色器时，按 VS → HS → DS → GS → PS 执行对应的覆盖命令。计算派发按 CS 匹配。同一着色器可能被多个物体共用。要限定到部件，结合资源检查与 TextureOverride 的绘制条件。

## ShaderRegex 的当前范围

DX12 当前只运行**没有 Pattern 子节**的 shader-model 筛选路径：

```ini
[ShaderRegexPixel]
shader_model = ps_5_0
exclude_hash = 0123456789abcdef
run = CommandListPixel

[CommandListPixel]
x0 = 1
```

它对匹配模型的候选着色器执行命令。`exclude_hash` 每行排除一个着色器，可重复填写，只影响当前组。值为 1–16 位十六进制数，可带 `0x` 前缀。无效值会产生配置警告并禁用整组。不要在未经限定时使用 `handling = skip`，否则可能隐藏大量内容。

以下 DX11 语义不适用：

- `.Pattern` / `.Pattern.Replace` 的 PCRE2 汇编修补。
- `.InsertDeclarations` 插入声明。
- `temps` 自动临时寄存器与 `filter_index` 行为。

存在 Pattern 子节的组不会进入当前模型筛选执行路径，不能通过添加空 Pattern 规避。

## 导出与文件

F9 在 `ShaderFixes` 输出着色器与分析数据。即使游戏随后释放了管线，仍可按捕获时的管线序号查到原来的着色器摘要。二进制、汇编和使用摘要用于分析；不保证每个格式都能反编译成 HLSL。

## 二进制替换

将编译后的字节码直接放进主配置旁的 `ShaderFixes` 目录即可。文件名使用游戏原始着色器的 16 位十六进制哈希和阶段。图形阶段支持 `vs`、`hs`、`ds`、`gs`、`ps`，计算阶段使用 `cs`。例如，同一个像素着色器有以下两种命名，DLL 按从上到下的顺序尝试。

```text
ShaderFixes/0123456789abcdef-ps_replace.bin
ShaderFixes/0123456789abcdef-ps.bin
```

单独分发二进制即可生效。如果旁边也有同名文本（例如 `0123456789abcdef-ps_replace.txt`），请保留编译时的文件时间。DLL 会精确比较最后修改时间，文本比缓存早或晚都会让该缓存失效。DX12 当前只用配套文本校验时间，直接编译文本着色器仍待支持。

第一个可用文件决定该阶段的字节码。如果它与游戏原始字节码相同，该阶段沿用原样。如果首选文件被独占而普通文件可读，DLL 会采用普通文件，解除独占后可按 F10 重新选择。一个阶段的文件暂时无法读取且没有可用备选时，当前绑定沿用游戏管线，下一次绑定会重试整组。多个阶段可同时替换，字节码须与相邻阶段的输入、输出及游戏根签名兼容。

对运行时已记录完整描述的管线，添加、修改或删除文件后按 F10。游戏下一次绑定该 PSO 时会采用新配置，即使游戏复用原来的 PSO 对象也能更新。此前已录制的绘制和计算派发继续使用录制时的着色器，即使游戏已释放原来的 PSO。覆盖规则始终匹配原始哈希。

游戏输入布局的 `elementformat`、`elementoffset` 可以与二进制替换同时使用。`scope = caller` 的自定义 PS 对其显式绘制生效，结束后恢复该次游戏绑定的着色器。游戏使用设备创建管线流或从管线库加载时，这些规则同样生效。驱动成功创建的管线若包含当前 DLL 无法解析的新子对象，会沿用游戏原始着色器。[游戏输入布局](./command-lists#修改游戏顶点输入布局)

独立自定义绘制的配置见[自定义着色器](./custom-shaders)。
