# 命令列表

```ini
[Constants]
global $enabled = 1

[CommandListApply]
if $enabled
    x0 = 1
else
    x0 = 0
endif

[Present]
run = CommandListApply
```

`run` 调用已声明的列表；`[Present]` 每帧运行。嵌套深度受限，不能照搬 DX11 的 256 层递归设计。

## 命令范围

| 语法 | 用途 |
| --- | --- |
| `$变量 = 表达式` | 更新数值 |
| `local $变量 = 表达式` | 局部值 |
| `if/else if/elif/else/endif` | 分支 |
| `run = CommandList名称` | 调用 |
| `run = CustomShader名称` | 调用自定义着色器元素 |
| `CheckTextureOverride = ps-t0` | 检查固定槽的覆盖规则 |
| `handling = skip` | 跳过原始 draw/dispatch |
| `drawinstanced = 顶点数, 实例数, 首顶点, 首实例` | 以给定实例范围绘制 |
| `drawindexedinstanced = 索引数, 实例数, 首索引, 基顶点, 首实例` | 使用当前索引绑定绘制，基顶点可为负数 |
| `draw = auto`、`drawindexed = auto` | 按 VB0 或索引视图的容量绘制一个实例 |
| `drawindexedinstanced = auto` | 按索引视图容量绘制，保留调用者实例范围 |
| `ib/vbN = Resource名称` | 模型缓冲绑定 |
| `ps-tN/vs-tN/cs-tN` | SRV 绑定 |
| `阶段-cbN`、`ps-uN/cs-uN` | 受相应执行路径支持的 CB/UAV 绑定 |
| `ResourceA = ref ResourceB` | 资源别名 |
| `xN/yN/zN/wN = 表达式` | IniParams 分量 |

命令能被解析与能在所有钩子执行是两回事。绘制、纹理捕获、计算和自定义元素各自需要相应资源上下文。

在替换绘制的命令列表里，`ps_srv_format(4)`、`ps_srv_width(4)`、`ps_srv_height(4)` 和 `ps_srv_mips(4)` 读取当前应用绘制原来的像素着色器 `t4`。格式是 SRV 视图的 DXGI 格式，宽、高和 mip 数是底层二维纹理的属性。缺少可辨识的二维纹理绑定时返回 0。属性查询使用记录中的描述符，无需 GPU 读回。

用 `ps-t4 = ref ResourceNormalMap unless_null` 或 `vs-t4 = ref ResourceNormalMap unless_null` 做可选绑定。资源为空或无法解析时保留同一次绘制原有的绑定，包括前面命令已经选中的替换纹理。

计算 `CustomShader` 可设置 `compute_ini_params = local`。此时该次调用的 `xN/yN/zN/wN` 从零开始，按执行顺序写入和读取，供其 `t120` 的 `IniParams` 使用。局部值在调用结束后释放，其他命令列表继续使用自己的参数。默认模式沿用全局 `IniParams`。

## pre / post

支持命令列表链接的 `run`、`pre/pre run/prerun`、`post/post run/postrun` 写法；数值与 IniParams 还支持 `post` 赋值。

不要将 DX11 任意 `post <资源命令>` 或自定义资源复制语义整体迁移。需要恢复时先确认该类型命令的执行路径。

## 不可套用的命令

当前没有 DX11 通用的 `store`、`dump`、`clear`、`analyse_options`、`preset/exclude_preset`、命令列表 `ref` 回调、池重置等功能。导出使用内置 F8/F9。
