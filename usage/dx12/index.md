# 安装

适用于以 DirectX 12 运行的游戏，核心文件为 `d3d12.dll`。

1. 关闭游戏，备份现有 DLL、`d3dx.ini` 和 `d3dx_user.ini`。
2. 使用支持该游戏的 DX12 加载方案，部署 `d3d12.dll` 及其配套文件。
3. 保留游戏适配包的配置；首次手动配置时，以仓库 `config/d3dx.ini` 为模板。
4. 启动游戏，按 F10，检查配置重载提示。

配置模板含 `[Loader]`，不表示任意加载器都支持 DX12。使用 XXMI Launcher 时，以启动器对应游戏组件的支持情况为准。

## 文件位置

```text
d3d12.dll
dxcompiler.dll      ← 可选：运行期编译 HLSL（CustomShader/ShaderFixes）与 F9 DXIL 反汇编
dxil.dll            ← 可选：与 dxcompiler.dll 配套用于 DXIL 签名验证
d3d12.pdb           ← 可选：TIMING 构建崩溃堆栈符号化
d3dx.ini
Mods/
ShaderFixes/
d3dx_user.ini       ← 保存的设置
d3d12_log.txt       ← 日志文件（TIMING 构建或启用 [Logging] 时生成）
hooks_log.txt       ← 可选：[Logging] debug = 1 / log_level = debug 时生成钩子日志（共享冲突时轮转 hooks_log1..10.txt）
CrashDumps/         ← 崩溃转储目录（Release 与 TIMING 全构建常驻工作线程生成）
FrameAnalysis-*/    ← F8 帧分析输出目录
```

DX12 主配置与 DX11 一致，优先查找 `d3d12.dll` 所在目录的 `d3dx.ini`，其次回退到进程当前工作目录；进程门控（`[Loader]`）固定检查 DLL 同目录的 `d3dx.ini`。当工作目录与 DLL 目录不同时：

- `Mods/`、`d3dx_user.ini` 以及省略 `[Rendering] override_directory` 时的默认 `ShaderFixes/` 跟随所加载 `d3dx.ini` 所在目录；
- `d3d12_log.txt`、`hooks_log.txt`、`CrashDumps/` 和 `FrameAnalysis-*` 固定输出在 `d3d12.dll` 所在目录。

修改配置无效时，先排除两处存在不同 `d3dx.ini`。

## 与 DX11 的区别

| 项目 | DX12 |
| --- | --- |
| Mod | 使用 DX12 游戏适配版本 |
| 定位开关 | 小键盘 0 |
| F9 | 导出着色器 |
| 配置模板 | `config/d3dx.ini` |
| DX11 全局设置 | 可复用已支持的 `[Hunting]`、`[Input]`、`[Rendering]`、`[System]` 与 `[Logging]` 键；详细边界见[INI 与命名空间](./configuration)及[兼容范围](./compatibility) |

替换 DLL 后重启游戏。移除时在加载器中禁用组件，或恢复手动部署前的备份。

下一步：[管理 Mod](./mods) · [MCP 自动化与资源追踪](./mcp)。
