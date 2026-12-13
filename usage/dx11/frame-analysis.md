# 帧分析

## 抓取缓冲

```ini
[Hunting]
analyse_frame = no_modifiers F8
analyse_options = dump_cb dump_vb dump_ib buf txt
```

按 F10 后，在目标可见时按 F8。检查 FrameAnalysis 输出目录中的日志、资源和对应 draw 编号。

开启插帧时，两次画面呈现之间可能没有游戏绘制。单次 F8 配置了按绘制抓取的资源（例如 `dump_vb`、`dump_tex`）时，会等待游戏的 Draw 或 Dispatch，完成该帧后保存。如果连续 8 次呈现仍没有可分析的绘制或派发，抓取会结束，`log.txt` 会写入 `No analysable Draw or Dispatch`。仅记录日志、仅抓取资源更新以及 `hold` 模式沿用原有的帧边界。

帧分析目录中的 `log.txt` 和延迟上下文的 `log-*.txt` 使用 UTF-8 编码。通用缓冲的去重文本文件使用 `-buf0.txt`、`-buf1.txt` 等槽位后缀，内容标签对应 `buf0[...]`、`buf1[...]`；常量缓冲仍使用 `cbN`。通用文本按 `float4` 展示，不代表已按 SRV/UAV 的实际元素格式解码。

日志关闭时会追加 `Dump timing` 汇总，记录各阶段调用次数、累计毫秒与最大单次毫秒：`hash`、`text-save`、`binary-save`、`link`、`buffer-create` 和 `map-wait`。`capture-inclusive` 是 Draw/Dispatch 后抓取函数的累计时间，`texture-save-inclusive` 是纹理保存调用时间，两者包含内部阶段，不能与子阶段相加；它们也不是整个 F8 操作的墙钟耗时。`map-wait` 统计导出器直接调用的 Map，纹理保存库内部的 Map 包含在 `texture-save-inclusive` 中。计时为每个上下文独立汇总。

## 选项

| 选项 | 输出/行为 |
| --- | --- |
| `dump_rt` | 渲染目标与 UAV |
| `dump_depth` | 深度模板 |
| `dump_tex` | 着色器输入资源 |
| `dump_cb/dump_vb/dump_ib` | 常量、顶点、索引缓冲 |
| `dump_indirect` | 单独抓取 `DrawIndexedInstancedIndirect` 的参数。`dump_ib` 也会抓取这些参数 |
| `buf/txt` | 二进制/解码文本缓冲 |
| `dds` | DDS 纹理；完整数据可能很大 |
| `jpg/jpeg/jps` | 较小的预览图片，不能覆盖所有资源（`jpeg` 与 `jpg` 等价） |
| `jpg_dds/jpeg_dds/jps_dds` | 可预览时用 JPG/JPS，否则回退 DDS |
| `desc` | 资源描述 |
| `persist` | 在命令列表中更新本次抓帧后续调用的默认 `analyse_options` |
| `hold` | 按住键连续抓帧 |
| `clear_rt` | 首次使用目标时清空，可能改变效果 |
| `filename_reg` | 文件名先按寄存器排序 |
| `filename_handle` | 文件名包含底层 D3D 资源句柄 |
| `mono` | 单目输出（不拆分左右眼立体视图；没有名为 `stereo` 的选项） |
| `dump_on_unmap` | 捕获 Map/Unmap 更新 |
| `dump_on_update` | 捕获 UpdateSubresource 更新 |
| `share_dupes` | 跨抓帧目录共享去重文件 |
| `symlink` | 尝试符号链接去重 |
| `deferred_ctx_immediate` | 用即时上下文抓延迟上下文资源，存在状态与线程限制 |
| `deferred_ctx_accurate` | 延后抓取以保留更新后数据，额外保存资源 |

在 `[Hunting]` 中，`dump_mips = 1`（默认）会将纹理已有的全部 mip、数组切片和立方体面写入 DDS。设为 `0` 时只导出第一张图的最高分辨率层。完整导出按所有子资源内容去重，只有低层 mip 变化时也会生成独立的文件。

延迟上下文优先限定具体资源，不全量打开。`hold` 与大范围 DDS 组合会迅速消耗磁盘。

游戏发起并实际提交的间接索引绘制会生成参数文件，文件沿用同一次 draw 的编号和着色器后缀，资源名为 `indirect-args`。其 `.buf` 从文件偏移 0 开始保存原参数缓冲区在日志 `AlignedByteOffsetForArgs` 处的 20 字节，其 `.txt` 写出每实例索引数、实例数、起始索引、带符号的顶点基址和起始实例。格式由 `buf`、`txt` 控制，两项都未指定时同时输出。参数复制随 draw 一起记录到延迟命令列表，读回发生在命令列表执行后，即使其他资源使用 `deferred_ctx_immediate`。

## 定点导出

在匹配的 ShaderOverride 或命令列表中：

```ini
pre dump = buf txt vs-cb0
post dump = dds o0
```

`pre` 在原始操作前，`post` 在操作后。`dump` 可指定自定义资源、动态槽和明确范围。

```ini
analyse_options = dump_tex dds
```

放在 Override 中可改变该 draw 的分析选项；加 `persist` 可保留到后续分析。先用小范围抓取确认触发，再增加数据量。
