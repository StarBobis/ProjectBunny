# 排错

## 配置没有生效

1. 确认游戏使用 DX12，加载的是 `d3d12.dll`（文件属性包含嵌入式版本号与产品名）。
2. 检查进程工作目录与 DLL 目录是否各有一份 `d3dx.ini`；前者优先，两处存在冲突文件时启动会自动发出告警。
3. 检查 INI 编码是否为 UTF-8：UTF-16 BOM 文件会被直接拒绝并报错，非法 UTF-8 字节会输出带行号的警告。
4. 检查 `[Include]` 与 `DISABLED*` 排除规则（路径分隔符请统一使用反斜杠 `\`，避免正斜杠 `/` 导致相对目录解析异常），以及 `[Loader] target` / `targets` 门控是否匹配当前进程名。
5. 若 `[ShaderRegex]` 未触发，检查 `ShaderFixes` 目录中是否残留了按 `F9` 导出的原版 `<hash>-<stage>.bin` 文件——显式着色器覆盖会静默屏蔽同一着色器上的 `[ShaderRegex]`，移走或清理后按 F10 重载即可恢复。
6. 按 F10，查看完成提示及错误数量（叠加层最多堆叠显示 10 条 5 级通知）。
7. 确认 Mod 已适配当前游戏的 DX12 版本。

更新 DLL 后必须重启游戏。

## 按键无效

默认 `check_foreground_window = 0` 时不限制前台窗口；若启用了 `[System] check_foreground_window = 1`，请确保游戏窗口或 `additional_foreground_window` 指定的窗口位于前台。按随包模板的 `reload_config`（`no_modifiers VK_F10`）时松开 Ctrl、Alt、Shift 和 Win；若省略了该键使用内置回退，还需松开小键盘 `.`。

还要排查以下几项：

- **输入暂停**：检查 `[Input]` 的 `input` 是否被 `toggle_input` 切到 `off`（`input_disable_mode = all` 会连同 Hunting 与 F10 一并屏蔽）。
- **Hunting 关闭或禁用**：定位与 F8 需要 `[Hunting] hunting` 不为 `0` 且已按小键盘 0 开启，并检查 Num Lock。
- **阶段门控与启动延迟**：确认 `[DX12Gates]` 未关闭 `mod_keys`；游戏启动初期约有 2 秒且至少 3 次 Present 的延迟加载窗口。
- **自定义改绑**：检查 `[Hunting]` 下对应的键名和组合键，留空会禁用该操作，无法解析的组合键会在重载时产生警告。

Mod 自定义按键还需检查重复绑定和 `condition`。

## 修改默认值无效

持久变量会恢复保存值。可以在游戏内按 `wipe_user_config`（随包模板为 `Ctrl+Alt+F10`）清空用户设置并重载默认配置，或退出游戏后备份并移走配置指定的用户设置文件（默认 `d3dx_user.ini`）再启动。如需自动清理已移除 Mod 的残留设置，可将 `[System] clear_unknown_settings` 设为 `1`（两次显式重载确认相同未知项后清理）。

## 画面异常或崩溃

先在游戏内按 **F6（`toggle_mods`）** 即时暂停全部 Mod 替换钩子做同帧对照（无需重启）；若仍需彻底隔离，再禁用全部 Mod 或在 `[System]` 设置 `native_passthrough = 1` 重启做原生对照。若恢复正常，再逐个启用 Mod 或用 `[DX12Gates]` 逐阶段定位触发项；若 `d3d12.dll` 未介入（例如迟加载触发 `DX12BootstrapWarning` 或 `[Loader] target` 门控拒绝，可在调试器看到 `[Bunny-D3D12Gate]`），需核对加载时机与目标进程名。若无 Mod 仍异常，恢复上一个 DLL 与配套配置对比。

## 使用 D3D11On12 的 DX12 游戏（例如 Unity DX12）

部分 DX12 游戏（如部分 Unity DX12 标题或使用 D2D/视频解码互操作的游戏）会在启动时在 D3D12 设备与命令队列上调用 `D3D11On12CreateDevice`。**这类游戏本身仍运行在 DirectX 12 上，必须继续使用 `d3d12.dll`，不需要（也不应该）改放 `d3d11.dll`**（放 `d3d11.dll` 只适合把游戏本身切到纯 DX11 渲染后端的场景）。

早期版本中，部分 D3D12 对象创建入口按基础 IID（如 `ID3D12CommandList` / `ID3D12Object`）查询返回时未正确包装，或未转发 `ID3D12CompatibilityDevice` / `ID3D12SwapChainAssistant`，会导致 `D3D11On12CreateDevice` 内部混用裸指针与包装指针而闪退。当前版本已完整修复基础 IID 包装、兼容设备包装及 `D3D11On12CreateDevice` 互操作链路，直接使用新版 `d3d12.dll` 即可正常加载与运行 Mod。

## 收集诊断

提供游戏版本、DLL 版本、加载方式、触发步骤、相关 INI，并说明禁用 Mod 后的结果。

`d3d12_log.txt` 与崩溃转储在 **Release 与 TIMING 全构建**均已支持：
- **日志**：TIMING 构建默认开启日志；Release 构建默认 `log_level = disabled`（零开销），在 `[Logging]` 设置 `log_level = warning` / `info` / `debug`（或 `unbuffered = 1` / `debug_locks = 1`）后即可输出到 `d3d12.dll` 目录的 `d3d12_log.txt`。日志较大时先读取尾部：

```powershell
Get-Content .\d3d12_log.txt -Tail 200
```

- **崩溃转储**：崩溃时自动通过独立工作线程在 `<d3d12.dll 目录>\CrashDumps`（不可写时回退 `%TEMP%\3Dmigoto-DX12-CrashDumps`）生成 `d3d12_crash_*.dmp` 与含 DLL 版本号的 `d3d12_crash_*.txt`；也可通过 [DX12 MCP 崩溃转储与日志监控](./mcp#启动、卡死和闪退日志) 在启动前采集并在退出后读取。并非每次崩溃都能生成报告。
- **锁顺序死锁检测**：在 `[Logging]` 开启 `debug_locks = 1` 可检测直接 AB-BA 与传递性锁顺序环，命中时立即写日志并弹出叠字警告。

每次复现后及时另存日志，避免下一次启动或部署覆盖：DLL 启动时会把上一份日志轮转为 `d3d12_log_<时间戳tick>.txt`，构建脚本部署时则会轮转为 `d3d12_log.before_*.txt`。
