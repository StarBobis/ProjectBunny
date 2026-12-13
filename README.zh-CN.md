# 🐰 Project Bunny · 重装小兔

**[📖 在线文档](https://starbobis.github.io/ProjectBunny/)** · [📦 下载发布版](https://github.com/StarBobis/ProjectBunny/releases/latest) · [English](README.md)

[![GitHub stars](https://img.shields.io/github/stars/StarBobis/ProjectBunny?style=social)](https://github.com/StarBobis/ProjectBunny/stargazers)
[![GitHub forks](https://img.shields.io/github/forks/StarBobis/ProjectBunny?style=social)](https://github.com/StarBobis/ProjectBunny/network/members)
[![GitHub issues](https://img.shields.io/github/issues/StarBobis/ProjectBunny)](https://github.com/StarBobis/ProjectBunny/issues)
[![GitHub license](https://img.shields.io/github/license/StarBobis/ProjectBunny)](LICENSE.txt)

Project Bunny 基于 3Dmigoto 进行重构与扩展，面向 Windows x64 的 **DirectX 11 与 DirectX 12** 游戏，用于检查渲染流程、追踪绘制和计算背后的资源与着色器，并编写可热重载的替换 Mod。

## ✨ 主要特点

- **DX11 中文屏幕通知（中文绿字）**：Unicode 覆盖层使用 Microsoft YaHei UI 与 Consolas 渲染中文通知、警告和错误，并对纯 ASCII 性能摘要提供内嵌字形图集快速路径。[覆盖层排查](https://starbobis.github.io/ProjectBunny/dx11/troubleshooting.html#%E5%B1%8F%E5%B9%95%E9%80%9A%E7%9F%A5%E4%B8%AD%E7%9A%84%E4%B8%AD%E6%96%87)
- **DX12 模型替换、GPU 蒙皮与 ShaderRegex**：支持原生计算蒙皮与单次派发自定义蒙皮（`descriptor_native_palette_views` / PreSkin）、贴图与着色器覆盖、DXBC 与 SM6 DXIL `ShaderRegex`、持久 `RWTexture2D` UAV、文件纹理池、自定义 HLSL 图形/计算绘制以及 F10 热重载。[DX12 模型与贴图替换](https://starbobis.github.io/ProjectBunny/dx12/texture-overrides.html) · [Eldreda DX12 示例](examples/eldreda-dx12-port/README.md) · [Remielle DX12 示例](examples/remielle-racequeen-dx12-port/README.md)
- **DX11 与 DX12 MCP 自动化和实时诊断**：内置本机 MCP 桥（`scripts/dx11-mcp.py`、`scripts/dx12-mcp.py`），支持快捷键远程控制、定点缓冲与贴图 dHash 抓取、F8 帧分析读取、GPU 命令时间线、资源上传溯源、DX12 蒙皮探针（`dx12_skin_probe`）、崩溃转储解析及启动前共享内存监控。[DX11 MCP](https://starbobis.github.io/ProjectBunny/dx11/mcp.html) · [DX12 MCP](https://starbobis.github.io/ProjectBunny/dx12/mcp.html)
- **DX12 帧分析与性能工具**：提供 Hunting、F8 帧分析（`log.jsonl`、逐调用 `analyse_options`、命名 `dump`）、F9 着色器导出、四模式性能 HUD、`[DX12Gates]` 逐阶段开关与 TIMING 构建诊断。[DX12 帧分析](https://starbobis.github.io/ProjectBunny/dx12/frame-analysis.html)
- **DX11 扩展 INI 能力**：支持资源池与变量池、`[Filter*]` 感知 dHash 贴图筛选、缓冲区域、GPU 读回、命令列表回调以及运行期优化回退开关。[DX11 INI 扩展语言](docs/ini-language-extensions/README.md)

## 🚀 快速开始与下载

1. 确认目标游戏使用的 DirectX 版本，并选择适配该游戏的配置包与加载器。
2. 从 [GitHub Releases](https://github.com/StarBobis/ProjectBunny/releases/latest) 下载最新 x64 发布包 `ProjectBunny-PACKAGE-vX.Y.Z.zip`。按 [DX11 安装说明](https://starbobis.github.io/ProjectBunny/dx11/) 部署 `d3d11.dll`，或按 [DX12 安装说明](https://starbobis.github.io/ProjectBunny/dx12/) 部署 `d3d12.dll`。
3. 更新 DLL 时请保留游戏适配包原有的 `d3dx.ini`，再从对应 DirectX 版本的 Mod 开始验证。

发布包包含 `d3d11.dll`、`d3d12.dll`、`d3dcompiler_47.dll`、DXC 运行库（`dxcompiler.dll`、`dxil.dll`）、**DX12 示例配置** `d3dx.ini`（来自 `config/d3dx.ini`），以及本项目 `LICENSE.txt` 与随包第三方许可证（`DirectXTK`、`DirectXTex`、`MinHook`、`ReShade`、`PCRE2`，存在时含 `dxc-LICENSE.TXT`）。`Manifest.json` 提供版本、源提交与 SHA-256 校验和。详见[发布流程](docs/Release-Package.md)。

加载器（`Run.exe`）由 [SSMT5](https://github.com/StarBobis/SSMT5) 维护和提供，本仓库不再构建或分发。

更多参考见[在线文档](https://starbobis.github.io/ProjectBunny/)、[手册源码](usage/)、[功能参考](docs/README.md)与[DX12 功能对齐进度](docs/DX12-Parity.md)。

## 🛠️ 开发与构建

- Windows x64（当前不维护 32 位发布构建），使用 CMake 与 Ninja。
- Visual Studio C++ x64 构建工具及 Windows SDK；推荐使用 VS Code 与 C++ Extension Pack。
- DX11 基于 [SpectrumQT/XXMI-Libs-Package](https://github.com/SpectrumQT/XXMI-Libs-Package) 持续同步，使用 C++17；DX12 使用 C++20。

同时构建 DX11 和 DX12 的 Release x64，不部署或启动游戏（构建目录 `build/cmake-x64-release/`，产物复制到 `x64/Release/`）：

```powershell
.\scripts\build-cmake.ps1 -Configuration Release -Platform x64 -ReleasePackage
```

DX12 开发构建（可按 `build_config.json` 自动部署并启动游戏）：

```powershell
.\scripts\build_release_x64.ps1
.\scripts\build_release_timing_x64.ps1
```

仅构建 DX11 Release x64，不部署（产物位于 `build/dx11-release-x64/src/DirectX11/d3d11.dll`）：

```powershell
.\scripts\build_release_dx11_x64.ps1
```

完整构建与测试说明见[构建、部署和集成](docs/Build-and-Integration.md)。

## 📦 发布版本

```powershell
.\scripts\publish_release.ps1
```

脚本构建双 DX，自动递增最新 Release 的 patch 版本，打包并发布到本仓库。指定版本时添加 `-Version X.Y.Z`。所有附件先上传至草稿，成功后公开。支持 `-Token`、`GITHUB_TOKEN`、`GH_TOKEN` 或 Windows Git Credential Manager 提供凭据。详见[双 DX x64 发布流程](docs/Release-Package.md)。

## 💛 支持开发与特别感谢

- [原版 3Dmigoto](https://github.com/bo3b/3Dmigoto)
- [SpectrumQT 的 XXMI-Libs-Package](https://github.com/SpectrumQT/XXMI-Libs-Package)

<a href="https://afdian.com/a/NicoMico666"><img width="200" src="https://pic1.afdiancdn.com/static/img/welcome/button-sponsorme.png" alt="Support development on Afdian"></a>

![Star 历史](https://api.star-history.com/svg?repos=StarBobis/ProjectBunny&theme=default)
