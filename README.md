# 🐰 Project Bunny · 重装小兔

**[📖 Online documentation (简体中文)](https://starbobis.github.io/ProjectBunny/)** · [📦 Download](https://github.com/StarBobis/ProjectBunny/releases/latest) · [简体中文](README.zh-CN.md)

Project Bunny extends 3Dmigoto for Windows x64 games using **DirectX 11 or DirectX 12**. Use it to inspect what a game renders, trace the resources and shaders behind a draw or dispatch call, and build mods that replace them.

[![GitHub stars](https://img.shields.io/github/stars/StarBobis/ProjectBunny?style=social)](https://github.com/StarBobis/ProjectBunny/stargazers)
[![GitHub forks](https://img.shields.io/github/forks/StarBobis/ProjectBunny?style=social)](https://github.com/StarBobis/ProjectBunny/network/members)
[![GitHub issues](https://img.shields.io/github/issues/StarBobis/ProjectBunny)](https://github.com/StarBobis/ProjectBunny/issues)
[![License](https://img.shields.io/github/license/StarBobis/ProjectBunny)](LICENSE.txt)

## ✨ What sets Project Bunny apart

- **Chinese in-game notifications on DX11（中文绿字）.** The Unicode overlay renders Chinese characters in notifications, warnings, and errors (Microsoft YaHei UI / Consolas), with an embedded glyph atlas fast path for ASCII profiling summaries. [Overlay troubleshooting](https://starbobis.github.io/ProjectBunny/dx11/troubleshooting.html#%E5%B1%8F%E5%B9%95%E9%80%9A%E7%9F%A5%E4%B8%AD%E7%9A%84%E4%B8%AD%E6%96%87)
- **DX12 model replacement, GPU skinning, and ShaderRegex.** Mods can target compute skinning passes (`NativePaletteViews` / single-pass PreSkin compute) as well as indexed draws, with texture/shader overrides, DXBC & SM6 DXIL `ShaderRegex`, persistent `RWTexture2D` UAVs, file texture pools, custom HLSL draws/computes, and F10 hot-reloading. [DX12 overrides](https://starbobis.github.io/ProjectBunny/dx12/texture-overrides.html) · [DX12 examples](examples/eldreda-dx12-port/README.md) · [Remielle DX12 example](examples/remielle-racequeen-dx12-port/README.md)
- **DX11 & DX12 MCP automation and live diagnostics.** Built-in local MCP servers (`scripts/dx11-mcp.py`, `scripts/dx12-mcp.py`) expose hotkeys, live buffer/texture dHash captures, F8 frame analysis reading, GPU command timelines, resource upload provenance, live DX12 skinning probes (`dx12_skin_probe`), crash minidump inspection, and pre-Present startup monitoring. [DX11 MCP](https://starbobis.github.io/ProjectBunny/dx11/mcp.html) · [DX12 MCP](https://starbobis.github.io/ProjectBunny/dx12/mcp.html)
- **DX12 frame analysis and performance tooling.** Use Hunting, F8 frame analysis (`log.jsonl`, per-call `analyse_options`, named `dump`), F9 shader export, the 4-mode profiling HUD, `[DX12Gates]` stage gates, and TIMING builds to diagnose rendering behavior and stalls. [DX12 frame analysis](https://starbobis.github.io/ProjectBunny/dx12/frame-analysis.html)
- **Extended DX11 INI authoring.** Resource and variable pools, `[Filter*]` perceptual dHash texture matching, buffer regions, GPU readback, command-list callbacks, and runtime optimization controls. [DX11 INI extensions](docs/ini-language-extensions/README.md)

> Note: The online user guide and technical reference pages under `docs/` are primarily written in Simplified Chinese (with English reference notes under `docs/ini-language-extensions/`).

## 🚀 Get started

1. Check which DirectX version your game runs and choose an appropriate game adapter and loader.
2. Download the [latest x64 release](https://github.com/StarBobis/ProjectBunny/releases/latest) (`ProjectBunny-PACKAGE-vX.Y.Z.zip`). Follow the [DX11 installation guide](https://starbobis.github.io/ProjectBunny/dx11/) for `d3d11.dll` or the [DX12 installation guide](https://starbobis.github.io/ProjectBunny/dx12/) for `d3d12.dll`.
3. Start with a mod made for that game and DirectX version. Keep the game adapter's `d3dx.ini` when updating the DLL.

Each release archive includes `d3d11.dll`, `d3d12.dll`, `d3dcompiler_47.dll`, the DXC runtime (`dxcompiler.dll` / `dxil.dll`), the DX12 sample `d3dx.ini` (`config/d3dx.ini`), Project Bunny's `LICENSE.txt`, and bundled third-party licenses (`DirectXTK`, `DirectXTex`, `MinHook`, `ReShade`, `PCRE2`, plus `dxc-LICENSE.TXT` when present). `Manifest.json` records the release version, source commit, and SHA-256 checksums. [Release packaging](docs/Release-Package.md)

If your setup uses `Run.exe`, get it from [SSMT5](https://github.com/StarBobis/SSMT5), which maintains the loader separately.

## 🛠️ Build and contribute

- Windows x64 with Visual Studio C++ x64 build tools, the Windows SDK, CMake, and Ninja (32-bit builds are not actively maintained for releases).
- The DX11 backend uses C++20 (DX11 targets and test scripts use C++20 while root/third-party static libraries remain C++17) and tracks [SpectrumQT/XXMI-Libs-Package](https://github.com/SpectrumQT/XXMI-Libs-Package); the DX12 backend uses C++20.

Build both Release x64 DLLs locally without deploying or launching a game (stages outputs to `x64/Release/` using `build/cmake-x64-release/`):

```powershell
.\scripts\build-cmake.ps1 -Configuration Release -Platform x64 -ReleasePackage
```

For a DX11-only Release x64 build (output at `build/dx11-release-x64/src/DirectX11/d3d11.dll`), run `.\scripts\build_release_dx11_x64.ps1`. The DX12 development wrappers (`.\scripts\build_release_x64.ps1` and `.\scripts\build_release_timing_x64.ps1`) can deploy and launch according to `build_config.json`.

[Feature reference](docs/README.md) · [DX12 parity progress](docs/DX12-Parity.md) · [Build guide](docs/Build-and-Integration.md) · [Release workflow](docs/Release-Package.md)

## 💛 Support and credits

Project Bunny builds on [3Dmigoto](https://github.com/bo3b/3Dmigoto) and [SpectrumQT's XXMI-Libs-Package](https://github.com/SpectrumQT/XXMI-Libs-Package).

<a href="https://afdian.com/a/NicoMico666"><img width="200" src="https://pic1.afdiancdn.com/static/img/welcome/button-sponsorme.png" alt="Support development on Afdian"></a>

![Star history](https://api.star-history.com/svg?repos=StarBobis/ProjectBunny&theme=default)
