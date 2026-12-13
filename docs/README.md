# Project Bunny 文档

[在线手册](https://starbobis.github.io/ProjectBunny/)（[源码](../usage/)）按使用场景组织，适合安装 DLL、配置 Mod 和查找示例。本目录按功能域组织，适合核对配置项、查阅实现边界和维护项目。

## DirectX 11

| 功能 | 参考 |
| --- | --- |
| 配置查找、Include、命名空间、版本、重载 | [配置参考](DX11-Configuration.md) |
| 着色器与纹理覆盖、Filter、正则补丁、自定义着色器 | [Mod 编写](DX11-Mod-Authoring.md) |
| 命令列表、绘制、表达式、按键、预设和持久化 | [命令参考](DX11-Command-Reference.md) |
| 资源加载、槽位、复制、布局、读回和池 | [资源参考](DX11-Resource-Reference.md) |
| Hunting、帧分析、日志、崩溃诊断、MCP 与性能观察 | [诊断](DX11-Diagnostics.md) · [DX11 MCP 用户指南](../usage/dx11/mcp.md) |
| 深度重建、反投影与立体渲染修正 | [HLSL 反编译修正](DX11-Legacy-Stereo.md) |
| 扩展语法、命令、逐项参数与组合示例 | [INI 扩展语言](ini-language-extensions/README.md) |
| 上游来源、移植决策和验证记录 | [上游同步](DX11-Upstream-Sync.md) |

## DirectX 12

| 功能 | 参考 |
| --- | --- |
| 加载、配置搜索、Include、热重载、键绑定与门控 | [配置参考](DX12-Configuration.md) |
| 覆盖匹配、着色器、ShaderRegex、管线状态与自定义着色器 | [覆盖与着色器](DX12-Overrides-and-Shaders.md) |
| 命令、变量、表达式、资源、池和替换 | [命令与资源参考](DX12-Command-and-Resource-Reference.md) |
| 定位、帧分析、日志、崩溃诊断、MCP 与兼容性 | [诊断与兼容性](DX12-Diagnostics-and-Compatibility.md) · [DX12 MCP 用户指南](../usage/dx12/mcp.md) |
| DX11→DX12 功能对齐进度与回归记录 | [DX12 功能对齐进度](DX12-Parity.md) |
| 录制期替换、原生骨骼调色板视图与交接记录 | [录制替换交接](DX12-Recording-Replacement-Handoff.md) |
| 崩溃自诊断与专项故障记录 | [DX12 崩溃自诊断](DX12-崩溃自诊断.md) |
| 帧生成功能的历史修复 | [DLSSFG 修复报告](DX12-DLSSFG-修复报告.md)、[交接记录](DX12-DLSSFG-交接文档.md) |
| 性能工作与测量结果 | [Mod 性能报告](DX12-Mod性能优化报告.md)、[DrawIndexedInstanced 优化](DX12-DrawIndexedInstanced优化报告.md)、[NonCopyDescriptor 优化](DX12-NonCopyDescriptor优化报告.md)、[描述符复制范围缓存优化](DX12-描述符复制范围缓存优化报告.md)、[剩余热点记录](DX12-RemainingHotspots-20260918.md) |
| DX12 高性能 Mod 移植示例 | [Eldreda DX12 示例](../examples/eldreda-dx12-port/README.md)、[Remielle Race Queen DX12 示例](../examples/remielle-racequeen-dx12-port/README.md) |

先根据游戏实际使用的 DirectX 版本选择文档。同名 INI 节、命令和键绑定的行为按各自后端的参考为准。

## 构建与发布

- [构建、部署和集成](Build-and-Integration.md)
- [双 DX x64 发布流程](Release-Package.md)
- [站点构建](../usage/README.md)
