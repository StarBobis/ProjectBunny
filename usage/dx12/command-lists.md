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
| `handling = abort` | 结束当前按键回调或 `[Constants]` 初始化阶段的命令列表调用链 |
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

## pre / post

支持命令列表链接的 `run`、`pre/pre run/prerun`、`post/post run/postrun` 写法；数值与 IniParams 还支持 `post` 赋值。

### 在按键命令列表中提前结束

```ini
[Constants]
global $enabled = 0
global $count = 0

[KeyCount]
key = F6
run = CommandListCount

[CommandListCount]
if $enabled == 0
    handling = abort
endif
$count = $count + 1
```

这里 `$enabled` 为 0 时，按下 F6 会在加一之前结束。如果子列表触发 `abort`，调用它的父列表也会跳过剩余命令。在同一个键上注册的其他回调仍会执行。

默认的 `handling = abort` 同时存在于 pre 和 post 两个阶段。可用 `pre handling = abort` 或 `post handling = abort` 指定阶段。普通 `run` 继承调用者阶段，显式的 `pre run`、`post run` 在一次调用中依次进入子列表的 pre 和 post。若子列表在其中的 pre 中终止，该次调用会同时跳过子列表的 post。独立发起的 post 回调会重新求值。

### 在 Constants 初始化中提前结束

配置首次加载和重载时，`[Constants]` 先登记全局变量，再运行 pre 和 post。每个阶段会按当时的变量值重新判断条件。下面的配置会跳过 `$value = 2`，随后在 post 阶段把 `$value` 设为 3。

```ini
[Constants]
global $value = 1
pre handling = abort
$value = 2
post $value = 3
```

`[Constants]` 通过 `run` 调用的标量命令列表也能终止调用它的阶段。用户设置文件中的持久变量赋值按执行顺序恢复，若在抵达该赋值前终止，变量保留当时的值。

不要将 DX11 任意 `post <资源命令>` 或自定义资源复制语义整体迁移。需要恢复时先确认该类型命令的执行路径。

## 不可套用的命令

当前没有 DX11 通用的 `store`、`dump`、`clear`、`analyse_options`、`preset/exclude_preset`、命令列表 `ref` 回调、池重置等功能。导出使用内置 F8/F9。
