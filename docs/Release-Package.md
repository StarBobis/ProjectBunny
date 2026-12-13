# 双 DX x64 Release 发布

执行 `powershell -ExecutionPolicy Bypass -File scripts/publish_release.ps1`，从 `StarBobis/ProjectBunny` 的 GitHub Releases（`releases?per_page=100`，不区分正式版/草稿/预发布）中取最新 `vX.Y.Z` 并自动递增 patch；若尚无 `v*` 发布，首次发布须显式传入 `-Version X.Y.Z`（例如 `-Version 1.3.16`）。脚本不会修改仓库可见性。

脚本调用 `scripts/build-cmake.ps1 -Configuration Release -Platform x64 -ReleasePackage` 构建 `DirectX11`、`DirectX12` 和 `D3DCompiler_46`（关闭 `DX12_RELEASE_TIMING`，不清理、不部署、不启动游戏），产物先复制到 `x64/Release/`，再由发布脚本在 `build/release-stage-<guid>/` 下暂存并打包，最终产物输出到 `build/`。

产物参考 XXMI-Libs-Package 的扁平 PACKAGE zip + `Manifest.json` 布局：

- `build/ProjectBunny-PACKAGE-vX.Y.Z.zip`：
  - 运行时二进制：`d3d11.dll`、`d3d12.dll`、`d3dcompiler_47.dll`、`dxcompiler.dll`、`dxil.dll`（缺少 `third_party/dxc/` 下的 DXC 二进制会直接报错中止）
  - 配置模板：`d3dx.ini`（取自 DX12 出厂模板 `config/d3dx.ini`；DX11 参考模板见仓库 `Dependencies/d3dx.ini`）
  - 许可证与声明：`LICENSE.txt`、`DirectXTK-LICENSE.txt`、`DirectXTex-LICENSE.txt`、`MinHook-LICENSE.txt`、`ReShade-LICENSE.txt`、`PCRE2-LICENSE.txt`，以及存在时的 `dxc-LICENSE.TXT`
- `build/Manifest.json`：包版本、`source_commit`、`configuration`（`Release`）、`architecture`（`x64`）与每个文件的 SHA256（打包前会校验所有 `.dll`/`.exe` 的 AMD64 PE 头）。这里使用校验和，不冒充上游签名格式。

上传至草稿，全部文件上传成功后公开为 latest。失败的草稿保留用于诊断；同版本重试前需处理该草稿与已有 tag，避免覆盖正式版。使用 `-Token`、`GITHUB_TOKEN`、`GH_TOKEN` 或 Windows Git Credential Manager，不打印凭据。

本地验证打包使用 `-Version X.Y.Z -PackageOnly`，不会创建 Release（但仍要求处于 `main` 分支，并会执行 `git fetch origin main` 与落后检查）；`-SkipBuild` 仅供复用 `x64/Release/` 中已确认的 Release 构建。发布包版本与 `CMakeLists.txt` 的 DLL 内部版本是两个字段，脚本在不一致时告警；工作区存在未提交改动时也会告警并继续打包。

> 历史记录（2026-11-14）：本地双 DX Release 构建与 AMD64 PE / SHA256 打包检查曾验证通过；目标游戏实机验证仍按具体发布版本单独确认。

`Run.exe` 由 SSMT5 维护和提供，ProjectBunny 不保留其源码、构建目标或发布副本。开发部署只更新 DLL，不覆盖目标目录已有的加载器。DX12 对外部 `Run.exe` 的引导进程识别仍保留。
