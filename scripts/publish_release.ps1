# Build and publish DirectX 11 + DirectX 12 Release x64 to StarBobis/ProjectBunny.
# Usage: ./scripts/publish_release.ps1 [-Version X.Y.Z] [-PackageOnly]
# Without Version, increment the latest release patch. PackageOnly needs Version.
# Auth: -Token, GITHUB_TOKEN, GH_TOKEN, then Windows Git Credential Manager.
# Package layout: flat runtime files in ProjectBunny-PACKAGE-vX.Y.Z.zip,
# plus Manifest.json containing version, source commit and SHA256 checksums.
# Source remains in this repository; releases never change repository visibility.

param(
    [string]$Version = "",
    [string]$Token = "",
    [switch]$SkipBuild,
    [switch]$PackageOnly
)

$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$root = Split-Path -Parent $PSScriptRoot

# The public repository that hosts the binary releases. Keep this in sync
# with the URL at the top of this file.
$releaseRepo = 'StarBobis/ProjectBunny'
$releaseRepoUrl = "https://github.com/$releaseRepo"

# ----------------------------------------------------------------------------
# Auth
# ----------------------------------------------------------------------------
if (-not $Token) { $Token = $env:GITHUB_TOKEN }
if (-not $Token) { $Token = $env:GH_TOKEN }
if (-not $Token -and -not $PackageOnly) {
    $credInput = Join-Path $env:TEMP ("gitcred_" + [guid]::NewGuid().ToString('N') + ".txt")
    try {
        [IO.File]::WriteAllText($credInput, "protocol=https`nhost=github.com`n`n", (New-Object System.Text.ASCIIEncoding))
        $credential = cmd /c "git credential fill < `"$credInput`""
        if ($LASTEXITCODE -eq 0) {
            $password = $credential | Where-Object { $_ -like 'password=*' } | Select-Object -First 1
            if ($password) { $Token = $password.Substring(9) }
        }
    } finally {
        Remove-Item $credInput -Force -ErrorAction SilentlyContinue
    }
}
if (-not $Token -and -not $PackageOnly) {
    Write-Host "ERROR: no GitHub token found." -ForegroundColor Red
    Write-Host "       Create a PAT with the 'repo' scope at https://github.com/settings/tokens" -ForegroundColor Yellow
    Write-Host "       and set it via `$env:GITHUB_TOKEN (or pass -Token)." -ForegroundColor Yellow
    exit 1
}

$apiHeaders = @{
    'Authorization'        = "Bearer $Token"
    'Accept'               = 'application/vnd.github+json'
    'X-GitHub-Api-Version' = '2022-11-28'
    'User-Agent'           = 'publish_release.ps1'
}

function Invoke-GitHubApi {
    param(
        [string]$Method,
        [string]$Uri,
        [object]$Body = $null,
        [string]$ContentType = 'application/json'
    )
    try {
        $params = @{
            Method      = $Method
            Uri         = $Uri
            Headers     = $apiHeaders
            ContentType = $ContentType
        }
        if ($null -ne $Body) {
            if ($Body -is [byte[]]) {
                $params.Body = $Body
            } else {
                # Windows PowerShell 5.1 encodes string -Body as ISO-8859-1, turning
                # UTF-8 text (such as Chinese release notes) into '?'. Always send
                # explicit UTF-8 bytes so PS 5.1 and PS 7+ behave identically.
                $params.Body = [System.Text.Encoding]::UTF8.GetBytes(($Body | ConvertTo-Json -Depth 10))
                if ($ContentType -eq 'application/json') {
                    $params.ContentType = 'application/json; charset=utf-8'
                }
            }
        }
        return Invoke-RestMethod @params
    } catch {
        Write-Host "ERROR: GitHub API call failed: $Method $Uri" -ForegroundColor Red
        Write-Host "       $($_.Exception.Message)" -ForegroundColor Red
        if ($_.ErrorDetails.Message) {
            Write-Host "       $($_.ErrorDetails.Message)" -ForegroundColor Red
        }
        exit 1
    }
}

# ----------------------------------------------------------------------------
# Working tree sanity checks (the release ships whatever is built locally,
# including uncommitted changes, so warn loudly about those)
# ----------------------------------------------------------------------------
$branch = (git -C $root rev-parse --abbrev-ref HEAD).Trim()
if ($branch -ne 'main') {
    Write-Host "ERROR: releases must be published from main (current branch: $branch)." -ForegroundColor Red
    exit 1
}

git -C $root fetch origin main --quiet
$remote = (git -C $root rev-parse origin/main).Trim()
$base = (git -C $root merge-base HEAD origin/main).Trim()
if ($remote -ne $base) {
    Write-Host "ERROR: local main is behind origin/main. Run 'git pull' first." -ForegroundColor Red
    exit 1
}

$dirty = git -C $root status --porcelain
if ($dirty) {
    Write-Host "WARNING: uncommitted changes detected - they WILL be built into this release:" -ForegroundColor Yellow
    Write-Host $dirty -ForegroundColor Yellow
    Write-Host "Commit them first if the release should match a pushed commit." -ForegroundColor Yellow
}

# ----------------------------------------------------------------------------
# Resolve the version to publish
# ----------------------------------------------------------------------------
function Get-LatestReleaseVersion {
    # Returns the newest vX.Y.Z release tag on the release repo, or $null.
    $releases = Invoke-GitHubApi -Method Get -Uri "https://api.github.com/repos/$releaseRepo/releases?per_page=100"
    $versions = @()
    foreach ($rel in $releases) {
        if ($rel.tag_name -match '^v(\d+)\.(\d+)\.(\d+)$') {
            $versions += [version]"$($Matches[1]).$($Matches[2]).$($Matches[3])"
        }
    }
    if ($versions.Count -eq 0) {
        return $null
    }
    return ($versions | Sort-Object | Select-Object -Last 1)
}

if ($PackageOnly -and -not $Version) { throw "PackageOnly requires -Version." }
if ($Version) {
    $newVersion = $Version.Trim().TrimStart('v')
} else {
    $latest = Get-LatestReleaseVersion
    if (-not $latest) {
        Write-Host "ERROR: no v* releases found on $releaseRepo to bump from. Pass -Version explicitly for the first release (e.g. -Version 0.1.0)." -ForegroundColor Red
        exit 1
    }
    $newVersion = "{0}.{1}.{2}" -f $latest.Major, $latest.Minor, ($latest.Build + 1)
    Write-Host "Auto-bumped patch version: v$latest -> v$newVersion" -ForegroundColor Cyan
}
if ($newVersion -notmatch '^\d+\.\d+\.\d+$') {
    Write-Host "ERROR: version '$newVersion' must look like 1.2.3" -ForegroundColor Red
    exit 1
}
$tag = "v$newVersion"

# Refuse to overwrite an existing tag on the release repo.
$existingRef = $null
try {
    if (-not $PackageOnly) {
    $existingRef = Invoke-RestMethod -Method Get -Headers $apiHeaders `
        -Uri "https://api.github.com/repos/$releaseRepo/git/ref/tags/$tag"
    }
} catch {
    if ($_.Exception.Response.StatusCode.value__ -ne 404) {
        Write-Host "ERROR: could not check existing tags on $releaseRepo." -ForegroundColor Red
        Write-Host "       $($_.Exception.Message)" -ForegroundColor Red
        if ($_.ErrorDetails.Message) {
            Write-Host "       $($_.ErrorDetails.Message)" -ForegroundColor Red
        }
        exit 1
    }
}
if ($existingRef) {
    Write-Host "ERROR: tag $tag already exists on $releaseRepo. Pick a new version." -ForegroundColor Red
    exit 1
}

# Warn (not fail) when CMakeLists.txt version drifts from the release tag:
# the DLL reports the CMake project version.
$cmakeLine = Select-String -Path "$root\CMakeLists.txt" -Pattern 'VERSION\s+(\d+\.\d+\.\d+)' | Select-Object -First 1
if ($cmakeLine) {
    $cmakeVersion = $cmakeLine.Matches[0].Groups[1].Value
    if ($cmakeVersion -ne $newVersion) {
        Write-Host "WARNING: CMakeLists.txt project version is $cmakeVersion but the release tag is $tag. The DLL will report $cmakeVersion." -ForegroundColor Yellow
    }
}

# ----------------------------------------------------------------------------
# Build + package
# ----------------------------------------------------------------------------
if (-not $SkipBuild) {
    Write-Host "===== Local Release x64 build =====" -ForegroundColor Cyan
    & "$root\scripts\build-cmake.ps1" -Configuration Release -Platform x64 -ReleasePackage
    if ($LASTEXITCODE -ne 0) {
        Write-Host "FAILED: local Release build, aborting release." -ForegroundColor Red
        exit $LASTEXITCODE
    }
} else {
    Write-Host "SkipBuild: reusing existing artifacts under x64\Release." -ForegroundColor Yellow
}

$outDir = "$root\x64\Release"
$stage = "$root\build\release-stage"
$zipName = "ProjectBunny-PACKAGE-$tag.zip"
$zipPath = "$root\build\$zipName"
$dxcDir = "$root\third_party\dxc"

New-Item -ItemType Directory -Path $stage -Force | Out-Null
$stage = Join-Path $root ("build/release-stage-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stage | Out-Null

# dxcompiler.dll + dxil.dll are listed as shipped files on purpose: the
# loader in DX12CustomShaderCompile.h probes the d3d12.dll directory first,
# so the pair must sit beside it in the unpacked release exactly as the dev
# build deploys it. Missing them is a hard error, not a degraded release.
$shipFiles = @(
    @{ Src = "$outDir\d3d11.dll"; Dst = 'd3d11.dll' },
    @{ Src = "$root\Dependencies\d3dcompiler_47.dll"; Dst = 'd3dcompiler_47.dll';
       Hint = "Microsoft redistributable D3DCompiler_47 runtime required by d3d11.dll/d3d12.dll. Restore Dependencies\d3dcompiler_47.dll (do not ship the legacy D3DCompiler_46 hook wrapper)." },
    @{ Src = "$outDir\d3d12.dll"; Dst = 'd3d12.dll' },
    @{ Src = "$dxcDir\dxcompiler.dll"; Dst = 'dxcompiler.dll';
       Hint = "Runtime HLSL compiler for [CustomShaderX] elements. Restore the official drop: third_party\dxc\dxcompiler.dll + dxil.dll." },
    @{ Src = "$dxcDir\dxil.dll"; Dst = 'dxil.dll';
       Hint = "DXIL backend required by dxcompiler.dll (and by d3dcompiler_47's SM6 path). Restore third_party\dxc\dxil.dll." },
    @{ Src = "$root\LICENSE.txt"; Dst = 'LICENSE.txt' },
    @{ Src = "$root\3rdparty\DirectXTK\LICENSE"; Dst = 'DirectXTK-LICENSE.txt' },
    @{ Src = "$root\3rdparty\DirectXTex\LICENSE"; Dst = 'DirectXTex-LICENSE.txt' },
    @{ Src = "$root\3rdparty\MinHook\LICENSE.txt"; Dst = 'MinHook-LICENSE.txt' },
    @{ Src = "$root\3rdparty\ReShade\LICENSE.md"; Dst = 'ReShade-LICENSE.txt' },
    @{ Src = "$root\3rdparty\pcre2\LICENCE.txt"; Dst = 'PCRE2-LICENSE.txt' },
    @{ Src = "$root\config\d3dx.ini"; Dst = 'd3dx.ini' }
)
foreach ($f in $shipFiles) {
    if (-not (Test-Path $f.Src)) {
        Write-Host "ERROR: expected file not found: $($f.Src)" -ForegroundColor Red
        if ($f.Hint) {
            Write-Host "       $($f.Hint)" -ForegroundColor Yellow
        } else {
            Write-Host "       Build first (drop -SkipBuild) or restore the missing file." -ForegroundColor Yellow
        }
        exit 1
    }
    Copy-Item $f.Src (Join-Path $stage $f.Dst) -Force
}

# Upstream notice for the Microsoft DirectXShaderCompiler binaries. Shipped
# whenever the source drop carries it, so a checkout without the text can
# still publish - but the notice must travel with the binaries.
$dxcLicense = "$dxcDir\LICENSE.TXT"
if (Test-Path $dxcLicense) {
    Copy-Item $dxcLicense (Join-Path $stage 'dxc-LICENSE.TXT') -Force
    Write-Host "Packaged DXC license notice: dxc-LICENSE.TXT" -ForegroundColor Gray
} else {
    Write-Host "WARNING: $dxcLicense not found - the shipped dxcompiler/dxil pair needs its upstream" -ForegroundColor Yellow
    Write-Host "         (NCSA/LLVM) license notice. Copy LICENSE.TXT from the official DXC release into that folder." -ForegroundColor Yellow
}

$hashes = [ordered]@{}
foreach ($file in Get-ChildItem $stage -File | Sort-Object Name) {
    if ($file.Extension -in '.dll', '.exe') {
        $bytes = [IO.File]::ReadAllBytes($file.FullName)
        if ($bytes.Length -lt 64 -or [BitConverter]::ToUInt16($bytes, 0) -ne 0x5a4d) { throw "Invalid PE: $($file.Name)" }
        $pe = [BitConverter]::ToInt32($bytes, 60)
        if ($pe -lt 0 -or $pe + 6 -gt $bytes.Length -or [BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550 -or [BitConverter]::ToUInt16($bytes, $pe + 4) -ne 0x8664) { throw "Not AMD64 PE: $($file.Name)" }
        if ($file.Name -ieq 'd3dcompiler_47.dll' -and $bytes.Length -lt 1048576) {
            throw "Refusing to ship stub D3DCompiler_46 wrapper as d3dcompiler_47.dll ($($bytes.Length) bytes); use Microsoft redistributable Dependencies\d3dcompiler_47.dll."
        }
    }
    $hashes[$file.Name] = (Get-FileHash $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
}
$manifestPath = Join-Path $root 'build/Manifest.json'
$manifestJson = @{ version = $newVersion; configuration = 'Release'; architecture = 'x64'; sha256 = $hashes; source_commit = (git -C $root rev-parse HEAD).Trim() } | ConvertTo-Json -Depth 5
[IO.File]::WriteAllText($manifestPath, $manifestJson + "`n", (New-Object System.Text.UTF8Encoding($false)))
Compress-Archive -Path "$stage\*" -DestinationPath $zipPath -CompressionLevel Optimal -Force
Write-Host "Packaged: $zipPath" -ForegroundColor Green

# ----------------------------------------------------------------------------
# Create the GitHub Release and upload the zip
# ----------------------------------------------------------------------------
Write-Host "===== Publishing $tag to $releaseRepoUrl =====" -ForegroundColor Cyan

# Release notes for the versions whose user-visible content needs spelling
# out. Tags not listed here fall back to the generic one-liner, so bumping
# the version never requires touching this switch.
$releaseBody = "ProjectBunny $tag - DirectX 11 + DirectX 12, Release x64."
switch ($tag) {
    'v1.3.56' {
        $releaseBody = @'
## DX12 外部中间件共存加固、全套 `IID_ReShadeUnwrappedObject` 解包与文档完善（PR #38 / PR #39）

审核、修复并合并 PR #38 与 PR #39（`@lsCoding666` 提交），解决 `extra_libraries` 并发延迟初始化竞态、全套 DX12/DXGI/调试包装器接入 ReShade 6.6+ `IID_ReShadeUnwrappedObject` 原生解包、对外部图形中间件直通 GPU 专用纹理，并补齐生产级 DX12 使用文档与示例修正：

### 1. 外部图形中间件共存与初始化竞态修复（PR #38 + 审核加固）
- **消除 `extra_libraries` 延迟初始化竞态（`D3D12Proxy.cpp`）**：
  - `D3D12ProxyRuntime::Initialize()` 改为在 `DX12Runtime::Initialize()` 完成并释放发布 `gD3D12ProxyRuntimeInitialized` 之后再清除 `gDeferredInitPending`，`EnsureInitialized()` 先执行 acquire 快路径检查，防止并发线程在扩展库与钩子初始化尚未完成前绕过 `InitOnceExecuteOnce`。
- **全套 DX12/DXGI/调试包装器支持 `IID_ReShadeUnwrappedObject`（`DX12WrapperCore.h` / `DX12DeviceWrapper.h` / `DX12CommandListWrapper.h` / `DX12CommandWrappers.h` / `DX12FactoryWrappers.h` / `DX12PipelineWrappers.h` / `DX12ResourceWrappers.h` / `DX12DebugWrappers.h`）**：
  - 接入标准 ReShade 6.6+ / RenoDX / DLSS5-NR 原生解包 IID（`{7F2C9A11-3B4E-4D6A-812F-5E9CD37A1B42}`）与 `TryHandleReShadeUnwrappedObject` 单跳穿透转发（含 `ppvObject == nullptr` 返回 `E_POINTER` 防护），审核补齐 `DX12DebugWrappers.h` 全部 11 个调试/辅助包装器覆盖。
- **外部中间件 GPU 专用纹理直通与完整原生追踪（`DX12ExtraLibraries.h` / `DX12DeviceWrapper.h`）**：
  - 新增无锁原子 `DX12ExtraLibraries::HasLoadedModules()`（并在 `ResetForTests()` 持锁同步归零计数）。
  - 检测到 `extra_libraries` 已加载模块时，`DeviceWrapper::ShouldSkipResourceWrapForExternalMiddleware()` 对 `DEFAULT` 堆、保留资源及不可 CPU 映射的 `CUSTOM` 堆（`D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE`）1D/2D/3D GPU 纹理保持原生对象直通，防止 ReShade/NGX/Streamline/FSR 直接将纹理传入原生 `D3D12Core` 时发生访问冲突；Buffer 与 CPU 可访问 `CUSTOM` 堆纹理保持包装，未包装纹理仍完整保留 `gResourceByPtr` 追踪、`CopyTextureRegion`、SRV/RTV/DSV/UAV 视图记录与释放哨兵回收。

### 2. DX12 使用文档补齐与审核修正（PR #39 + 审核修复）
- 同步完善 VitePress 2 文档 [configuration.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.56/usage/dx12/configuration.md)、[compatibility.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.56/usage/dx12/compatibility.md)、[custom-shaders.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.56/usage/dx12/custom-shaders.md)、[recipes.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.56/usage/dx12/recipes.md)、[hunting.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.56/usage/dx12/hunting.md) 与 [troubleshooting.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.56/usage/dx12/troubleshooting.md)：
  - 补充 `[Include]` 反斜杠 `\` 路径指引、`pb_i18n.json` 词典结构、`ps_epilogue` / 多分辨率 `copy_desc o0` RT 池、单次 PreSkin、2D UI、形态键与局部槽位恢复生产配方，以及 `F9` 残留 `.bin` 屏蔽 `[ShaderRegex]` 与 `F6` 即时对照排错。
  - **审核同步修正 PR #39 文档中 3 处与运行时实现不符的示例**：补全 `tex_uv_st_override`/`tex_mask_override` 必需的英文逗号 `,` 分隔符与多出口安全前缀 `%pb_ep_*`；修正 `pb_i18n.json` 说明（`fragments` 作用于命中 `prefixRules` 后的中间片段而非独立兜底）；修正 `match_cs_bone_count = >= 64` 为精确正整数 `match_cs_bone_count = 64` 并补齐 `ResourceOriginalT7 = ref ps-t7` 捕获步骤。

## 验证

- **全量构建与 CTest**：DX11 Release x64（C++20）与 DX12 Release x64（C++20，含非审计发布构建与 `DX12_AUDIT_TESTS=ON` 审计构建）均 0 报错、本次改动 0 新增告警；全套串行 CTest（`-j 1`）**182/182 全部通过**（DX11 **20/20** + DX12 **162/162**，WARP + D3D12 Debug Layer 0 报错），其中 `dx12_h8_02_ssmt_overlay_language_reshade_swapchain` 扩充覆盖调试包装器解包、嵌套单跳转发、`CUSTOM/NOT_AVAILABLE` vs `CUSTOM/WRITE_BACK`、`CopyTextureRegion` + SRV 与 `gResourceByPtr` 释放回收。
- **实卡硬件审计与文档**：NVIDIA GeForce RTX 5070 实卡硬件审计 `dx12_runtime_audit --gpu-static-index-pages-hardware` 与 `--gpu-native-palette-uploads-hardware` 均通过且 D3D12 Debug Layer 0 报错；VitePress 2 文档构建通过（`scripts/build-docs.ps1`）。
- **待目标环境验证**：真实游戏中与 ReShade 6.6+ / RenoDX / DLSS5-NR / OptiScaler 共存时的实际渲染链路与启动并发时序尚待目标游戏实机验证。
'@
    }
    'v1.3.55' {
        $releaseBody = @'
## DX12 隔离扩展库加载、早期 IAT 引导、ImGui 本地化与 DXIL PS 尾段/中段嫁接（PR #37）

审核、修复并合并 PR #37（`@lsCoding666` 提交），新增 `[System] extra_libraries` 隔离目录扩展加载与无侵入 Dear ImGui 运行时本地化，以及 `scope = caller` 下的 SM6 DXIL 像素着色器尾段/中段嫁接（`ps_epilogue` / `.dxilp`）与 Root CBV `IniParams`（`b0, space120`）支持：

### 1. 隔离目录扩展加载、早期 IAT 引导与无侵入 ImGui 本地化（PR #37）
- **`[System] extra_libraries` 与中间件共存（`DX12ExtraLibraries.h` / `DX12RuntimeControl.h` / `DX12ModRuntimeLoad.cpp` / `DXGIHooks.cpp` / `DX12DbgHelpHooks.cpp`）**：
  - 支持在 `[System]` 配置分号/换行分隔的 `extra_libraries` 隔离扩展 DLL 列表（支持环境变量与双引号路径），在 Windows 加载器锁外使用独立搜索路径加载并屏蔽自加载与 `System32\d3d12.dll` 递归；启动时按需预加载 `System32\dxgi.dll`。
  - 新增 `[System] allow_extra_swapchain_hooks` 与 `bypass_foreign_private_devices` 开关，使已注册扩展模块、本地代理 `dxgi.dll` 与常见第三方图形中间件可在交换链链式挂钩与私有辅助设备直通上和平共存（主渲染设备完成包装前严格禁止旁路）。
- **Pre-Streamline 早期 `LoadLibrary*` IAT 引导（`D3D12Proxy.cpp`）**：
  - 检测到 `extra_libraries` 配置时，在 `DllMain` 轻量化重定向主进程/引擎模块的 `LoadLibrary*` IAT 槽，在首次加载器锁外调用时同步完成 `EnsureInitialized()` 并还原 IAT，确保扩展先于 Streamline 等中间件加载。
- **无侵入 Dear ImGui UTF-8 运行时本地化（`DX12ImGuiI18n.h`）**：
  - 不修改磁盘上的上游扩展 DLL；仅当扩展同目录存在 `pb_i18n.json` 时启用，基于 PE x64 `.pdata` 与调用图交集动态定位 `ImFont::CalcTextSizeA`/`ImFont::RenderText`，支持 `exact`、前后空白修剪、`prefixRules` 与数据驱动 `fragments` 片段替换，且不改动 `ImGuiID`。

### 2. SM6 DXIL PS 尾段/中段嫁接（`ps_epilogue`）与 Root CBV `IniParams`（PR #37）
- **`ps_epilogue`（`PB_DXIL_EPILOGUE_V1` `.dxilp`）嫁接（`DX12DxilPsEpilogue.{h,cpp}` / `DX12ShaderRegexMatch.cpp` / `DX12ShaderOverrideRuntime.cpp` / `DX12CustomShaderElement.h` / `DX12DxilAssembly.cpp`）**：
  - 在 `scope = caller` 的 `[CustomShader*]` 中支持 `ps_epilogue = xxx.dxilp`，无需完整替换游戏原 SM6 DXIL 像素着色器即可嫁接色彩空间处理（`auto_unpremultiply` / `direct`）、中段 UV `_ST` 条件覆写（`tex_uv_st_override`）、单通道遮罩覆写（`tex_mask_override`）与多槽 RGBA 采样读取（`tex_sample_slot`），兼容含 `ILDN` 调试名与 `#0` 属性组去重的零售容器。
  - 在 `CompileCommandListPlanRecursive` 中禁止内联 `[CustomShader*]` 节，确保调用者作用域管线派生不被静态内联绕过。
- **Root CBV `IniParams`（`b0, space120`）与 RenderPass 预提交上传（`DX12DerivedRootSignature.{h,cpp}` / `DX12ShaderFixPipeline.cpp` / `DX12IaReplacement.h` / `DX12WrapperRuntimeUtils.h` / `DX12DispatchHookFlow.h` / `DX12AsyncReadback.cpp`）**：
  - 支持仅附加 Root CBV（`b0, space120`）的轻量增强根签名路径，零描述符堆拷贝兼容 >2048 槽 bindless 堆与原生 `BeginRenderPass`；在 `DX12ReadbackExecute` 统一刷出待决 `Texture1D` `IniParams` 预提交上传，并以 `DX12ShaderFixRootOrFallbackScope` 统一保护各绘制/派发入口在增强根签名绑定失败时安全回退原游戏 PSO。

### 3. 审核修复与加固
- **跨游戏合规、并发安全与加载器引导加固（`DX12ExtraLibraries.h` / `DX12DbgHelpHooks.cpp` / `D3D12Proxy.cpp` / `DX12ImGuiI18n.h`）**：
  - 移除硬编码游戏可执行文件名（改为通用 `.exe` 排除与 `GetModuleHandleW(nullptr)`）；将 `LoadConfiguredLibraries` 回退路径改为 `LOAD_WITH_ALTERED_SEARCH_PATH`（消除 `AddDllDirectory` 永久泄漏）、拒绝目录路径并加锁串行化及支持长路径；在 `HookedLoadLibraryW`/`HookedLoadLibraryA` 补齐扩展模块调用者放行。
  - 将 `HasConfiguredExtraLibrariesLite` 由 16 KB 固定缓冲扩展为完整 INI 读取（兼容 >16 KB 的 `d3dx.ini` 与多 `[System]` 节），修复 `RedirectEarlyLoadLibraryBootstrap` 与 `RestoreEarlyLoadLibraryBootstrap` 竞态、卸载模块悬空槽与初始化前卸载未恢复 IAT 的缺陷。
  - 将 `DX12ImGuiI18n` 内局部 `struct` 全部移至类私有声明；将内置中文片段表改为 `pb_i18n.json` 数据驱动的 `fragments` 字段；修复多扩展目录词典合并加载、UTF-16 孤立代理对拒绝、未知规则字段跳过、PE 可读/非可弃节与完整字符串边界校验及测试复位。
- **DXIL 嫁接、根签名与预提交上传生命周期加固（`DX12DxilPsEpilogue.cpp` / `DX12ShaderRegexMatch.cpp` / `DX12DxilAssembly.cpp` / `DX12ShaderOverrideRuntime.cpp` / `DX12ShaderFixPipeline.cpp` / `DX12DerivedRootSignature.cpp` / `DX12IaReplacement.h` / `DX12ModRuntimeLoad.cpp` / `DX12NativeOverlay.cpp`）**：
  - 将 `tex_uv_st_override`/`tex_mask_override` 的 `cond_val` 规范化为 IEEE-754 64 位十六进制浮点字面量，修复 `0.1`/`-0.3` 等非二进小数在 DXC LLVM 3.7 汇编器报错问题并防止非法文本注入；补齐 CBV 槽位越界（`>= 512`）、`ini_params = -1` 禁用尊重、游戏已有 `b0, space120` 碰撞拒绝、多类型 `phi` 块插入位置、SSA 支配性与重叠 IR 编辑校验，并接入 F10 重载与退出时的 `DX12ClearDxilPsEpilogueCache()` 清理及 64-DWORD 根签名满载回退。
  - `AcquireIniParamsTex1DResource` 对 DIRECT 列表统一采用 `COMMON` + 预提交队列上传并严格区分 DIRECT/COMPUTE 缓存读取态，避免丢弃/并行命令列表命中未上传的 `COPY_DEST` 纹理（同时保留 COMPUTE 列表内联上传以兼容原生异步计算队列）；在 `PreUploadCommandSlot` 保留待传资源引用直至围栏完成、仅在 `Close()` 成功后出队并接入队列销毁哨兵防止句柄泄漏与 ABA 复用；修复 `originalDraw` 同时存在 `callerPipeline` 与 `boundReplacement` 时的根签名覆盖冲突。
- **回归测试与文档**：
  - 扩充 `dx12_h7_37_dxil_insert_declarations_binding` 与 `dx12_h7_45_load_library_redirect_parity` 回归（覆盖丢弃命令列表缓存隔离、非二进小数、禁用 `ini_params = -1`、`b0, space120` 碰撞、多词典合并、`fragments` 及合成 x64 PE `.pdata` 确定性解析）；顺手修复 `dx12_pr34` 与 `dx12_pr36` 既有测试在 `Close()` 前释放局部资源/根签名触发的 D3D12 Debug Layer `[921]` 报错。
  - 同步更新 VitePress 2 文档 [configuration.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.55/usage/dx12/configuration.md)、[custom-shaders.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.55/usage/dx12/custom-shaders.md) 与 [compatibility.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.55/usage/dx12/compatibility.md)。

## 验证

- **全量构建与 CTest**：DX11 Release x64（C++20）与 DX12 Release x64（C++20，含非审计发布构建与 `DX12_AUDIT_TESTS=ON` 审计构建）均 0 报错、PR #37 相关改动 0 新增告警通过；全套串行 CTest（`-j 1`）**182/182 全部通过**（DX11 **20/20** + DX12 **162/162**，WARP + D3D12 Debug Layer 0 报错）。
- **实卡硬件审计与文档**：NVIDIA GeForce RTX 5070 实卡硬件审计 `dx12_runtime_audit --gpu-static-index-pages-hardware` 与 `--gpu-native-palette-uploads-hardware` 均通过且 D3D12 Debug Layer 0 报错；VitePress 2 文档构建通过（`scripts/build-docs.ps1`）。
- **待目标环境验证**：真实游戏中加载 OptiScaler / ReShade 等第三方 `extra_libraries` 扩展、与 Streamline 的实际启动顺序、扩展内嵌 ImGui 汉化显示效果以及复杂零售着色器上的 `ps_epilogue` 实机表现尚待目标环境实测验证。
'@
    }
    'v1.3.54' {
        $releaseBody = @'
## DX12 多分辨率 `copy_desc` RT 池、RTV Clear/`copy_desc` 可缓存、4 路 IA 记忆化与运行时加固（PR #36）

审核、修复并合并 PR #36（`@lsCoding666` 提交，整合 `@LEEziming2953` fork PR #6–#9，共 14 笔提交），显著降低战斗期多分辨率 RT 重建与绘制缓存失效开销，并补齐多处并发/内存与退出稳定性加固：

### 1. DX12 多分辨率 `copy_desc` RT 池与热路径绘制优化（PR #36）
- **每资源 6 槽多分辨率 `copy_desc` RT/DSV 池与可缓存回放（`DX12LoadedResources.cpp` / `DX12CommandListExecutor.h` / `DX12ShaderOverrideRuntime.cpp`）**：
  - `[Resource*]` 的 `copy_desc` 渲染目标/深度模板槽由单实例升级为每资源最多 6 个分辨率/格式变体的 LRU 池，切换阴影图或 LOD 分辨率时按需复用池内变体，避免反复重建资源与描述符堆导致的战斗卡顿。
  - 放行 `clear = Resource*`（已解析命名 RTV）与 RT0 `copy_desc` 的 `IndependentDrawCache` 录制与回放，并在命中时精确回放 RTV 清屏与 RT0 变体切换。
- **4 路 IA 记忆化、CBV 条件旁路与三档显存压力策略（`DX12BindingTracker.cpp` / `DX12DescriptorRecords.h` / `DX12ResourceTrackerHooks.cpp` / `DX12ModRuntimeLoad.cpp` / `DX12VramPressure.h` / `DX12LoadedResources.cpp`）**：
  - 图形管线 `IASetVertexBuffers`/`IASetIndexBuffer` 引入 4 路记忆化（带 `iaStateVersion` 版本校验），非 Mod 槽位或无静态替换时跳过多余记录与校验。
  - 启动/重载期扫描 INI 指令并仅在配置确实使用原生 CBV、运行时 CBV 或计算绑定时开启完整追踪；`GetCurrentComputeAll` 增加 TLS 复用缓存。
  - 显存 LRU 回收升级为挂钟 20 分钟（单步驱逐）+ 三档 DXGI 压力阈值（常态 5 分钟 / 70%–78% 中度 60 秒且满 3600 帧 / 78%–86% 20 秒且满 1200 帧 / ≥ 86% 紧急 300 帧），动态软上限调整为 `clamp(45% 预算, 2.5 GiB, 6.5 GiB)`；支持活跃命名空间后台线程池预加载，按显存余量节流；移除 `DX12AsyncReadback` 闲置备页无限增长并施加 32 MiB 上限。
- **DXC 退出安全、资源布局清理与 MCP/静态分析加固**：
  - 修复 `DX12CustomShaderCompile.h` 中 `dxcompiler.dll` 进程退出期代理卸载崩溃（新增 `dx12_dxc_proxy_exit` 回归）；清理提交贴图布局与预存贴图队列交接超时保护（新增 `dx12_vram_pressure`、`dx12_fixed_indexed_replay`、`dx12_sparse_draw_scene`、`dx12_texture_staging_reuse`、`dx12_lifetime_tracker` 等 5 项测试）。

### 2. 审核修复与加固
- **修复 `copy_desc` 池化双执行、并发去重与 `IndependentDrawCache` 陈旧变体缺陷（`DX12CommandListExecutor.h` / `DX12LoadedResources.cpp` / `DX12LoadedResourceState.h` / `DX12ModRuntimeInternal.h` / `DX12ShaderOverrideRuntime.cpp`）**：
  - 修复 `ApplyResourceAssignment` 中 `TryAssignTexture` 成功返回 `true` 后仍落入下方分支被重复执行两次的缺陷，改为捕获返回值按池化状态记录 `copyDescRt0Targets` 或阻塞缓存并立即返回。
  - 在 `DX12DrawTextureCaptureUtils::Save` 中对并发创建的同规格 `copy_desc` 变体做就地去重（退役旧 COM 对象并递增 `gDynamicRtPayloadVersion`），满 6 槽淘汰时优先驱逐最旧非活跃变体；`ActivateCopyDescVariantLocked` 仅对仍由池保留引用的指针调用 `Release()`，其余改走 GPU 安全延迟退役（`RetirePreSkinResource`/`RetirePreSkinDescriptorHeap`）。
  - 为 `IndependentDrawCache` 补齐 `CopyDescRt0Target` 激活资源校验与 `NamedDynamicResourceCheck` 消费侧变体校验（覆盖 `ApplyUavClear`、`ApplySetRenderTargetAction`、`ApplySetDepthStencilAction` 及 `InlineCustomDrawOp` 贴图槽），并补全 `noViewCache` 阻塞标记，在保持生产者零未命中乒乓复用的同时防止固定 RT 消费者绑定到过期变体。
- **恢复静态贴图替换的异步回读覆盖范围（`DX12AsyncReadback.cpp`）**：
  - 保留 32 MiB 备页上限与锁外释放优化，同时恢复 `isStaticTextureAsset` / `isEligibleStrip2dAsset` 的广谱只读贴图资格，避免 BC4/BC5 法线/遮罩贴图、BC6H/HDR 贴图、`Texture2DArray` 与 8K 贴图被跳过哈希导致静态替换失效。
- **修复活跃命名空间后台预加载竞态与进程退出隐患（`DX12LoadedResources.cpp`）**：
  - 将 `SubmitThreadpoolWork` 移入 `gNamespacePreloadMutex` 锁内消除与 `DX12ShutdownActiveNamespacePreload` 的 `PTP_WORK` UAF 竞态；进程退出中跳过等待与关闭工作项且持久保持关闭标志；先检查显存余量再置位排队标记，入队失败时回滚；丢失竞态的临时纹理标记 `evictableFileTexture = true` 防止误递增动态 RT 世代；统一 `RetireExpiredLoadedResources` 节流时间戳。
- **修复 `GetCurrentComputeAll` TLS 根常量缓存污染与原生 CBV 检测缺口（`DX12BindingTrackerModels.h` / `DX12BindingTracker.cpp` / `DX12DescriptorRecords.h` / `DX12ModRuntimeLoad.cpp` / `DX12ResourceTrackerHooks.cpp`）**：
  - 为 `BindingTlsComputeAllQueryCache` 新增 `constantsValid` 标志，仅在调用方请求或缓存有效时读取/写入根常量，防止 `preferRuntimeSnapshot` 下空指针查询污染后续有效查询；补齐 `!completeLogicalViews` 路径的活动描述符堆校验、`cb[` 动态槽扫描与 `DX12Mcp::Tracing` 追踪门控。
- **新增回归测试、DX11 测试清理修复与文档更新**：
  - 新增 `dx12_pr36_audit_fixes`（WARP + D3D12 Debug Layer 0 报错），覆盖多分辨率 `copy_desc` 消费端缓存失效、并发同规格去重、BC5/`Texture2DArray` 异步回读、`GetCurrentComputeAll` TLS 常量隔离与预加载退出回滚；同步更新 VitePress 2 文档 [usage/dx12/resources.md](https://github.com/StarBobis/ProjectBunny/blob/v1.3.54/usage/dx12/resources.md)。
  - 顺手修复 3 处既有 DX11 测试清理顺序缺陷（`hunting_present_audit.cpp` `F-113` 3 个用例先释放 backbuffer 再释放 swapchain 避免 `gFrameActionGroup` 悬空上下文、`ssmt_integration_regression.cpp` RAII `ScopedModuleHandle` 与 `parser_optimization_regression.cpp` 设备/配置析构顺序避免提前 `FreeLibrary(d3d11.dll)`）。

## 验证

- **全量构建与 CTest**：DX11 Release x64（C++20）与 DX12 Release x64（C++20，含非审计打包构建与 `DX12_AUDIT_TESTS=ON` 审计构建）均 0 报错通过；全套串行 CTest（`-j 1`）**182/182 全部通过**（DX11 **20/20** + DX12 **162/162**，含新增 `dx12_pr36_audit_fixes`、PR #36 新增 6 项审计测试及完整 H1–H8 套件，WARP + D3D12 Debug Layer 0 报错）。
- **实卡硬件审计、上游与文档**：NVIDIA GeForce RTX 5070 Ti Laptop GPU 实卡硬件审计 `dx12_runtime_audit --gpu-static-index-pages-hardware` 与 `--gpu-native-palette-uploads-hardware` 均通过；DX11 上游检查无新增提交（`eee4e2af`，`new: 0`）；VitePress 2 文档构建通过（`scripts/build-docs.ps1`）。
- **待目标环境验证**：目标游戏战斗场景多分辨率 `copy_desc` 池实测帧率收益、活跃命名空间预加载与复杂多 Mod 长时间游玩稳定性尚待目标环境实测验证。
'@
    }
    'v1.3.53' {
        $releaseBody = @'
## DX11 C++20 升级、上游词法同步与 DX11/DX12 公共层统一

完成 DX11 Scope A 全面升级至 C++20、同步上游 `XXMI-Libs-Package` C++20 词法与构建清理，并分三轮将 DX11 与 DX12 重复及跨目录错位的基础组件统一抽离至 `src/common/`：

### 1. DX11 Scope A 升级至 C++20 与 `/permissive-` 合规化（`fc1a23b2` / `2cc9ea65` / `e7064fbd`）
- **C++20 与 `/permissive-` 平滑升级**：完成 28 个文件的 C++17 兼容前置修正，将 9 个 DX11 CMake 目标、独立测试脚本与模拟环境统一切换至 C++20，并清理全部新增 C++20 编译告警及更新工程文档。
- **Present 路径并发优化与兼容性边界**：`HackerDXGI.cpp` 将 `SSMTFrameActionGroup::selected` 迁移至 `std::atomic<std::shared_ptr<...>>`，消除多交换链帧动作归属槽在 `Present` 路径的进程全局自旋锁及全部 `C4996/STL4029` 告警；根配置与第三方静态库保持 C++17 且不开启 `/Zc:__cplusplus`，完整保留 `/OPT:NOICF`、Nektra Deviare（`NktHookLib`）钩子后端与本地 `ResourceHash` `const find_ptr` 优化；Release `d3d11.dll` 45/45 导出符号与 70/70 Hook RVA 零冲突。

### 2. DX11 上游同步检查与 C++20 清理（`b4c2a3ff`）
- **上游同步与死代码清理**：核对 `XXMI-Libs-Package` `master` 基线至 `eee4e2af`（510 条已登记提交，0 新增）；同步 PR #92（`f0657f68`）与 PR #94（`b0ed4b59`）C++20 `std::wstring_view` 词法拆分与 `starts_with` 分词器；在 `DirectX11` 目标启用私有 `NOMINMAX` 并完成 `std::min`/`std::max` 类型对齐（`a530a705`）；移除未编译死代码 `src/DirectX11/nvprofile.{cpp,h}`（`b2037cac`）；更新 `docs/dx11-upstream-sync.json` 与 `docs/DX11-Diagnostics.md`。
- **既有测试不稳定根因修复**：修复 `ssmt_integration_regression.cpp:480`（改为通过 `GetSystemDirectoryW` 显式加载系统 `d3d11.dll`）与 `hunting_present_audit.cpp:761-826`（通过 `ComPtr<IDXGISwapChain>` 规范释放 `F-113` 包装器）两处既有测试不稳定根因。

### 3. DX11 / DX12 C++20 公共层抽离（`45b9728b` / `3b128132` / `15c393c7`）
- 三轮合计在 `src/DirectX11` 与 `src/DirectX12` 调用侧净删 2,348 行（消除 ~1,300+ 行重复与错位代码），`DirectX12 -> DirectX11` 跨目录引用归零，同时严格保持 `log.h`/`util.h`/`bounded_path_format.h`/`shader.h`/`version.h` 五个 C++17 边界头与零分配 `DX12JsonUtils.h` 不受影响：
  - **第 1 批（`45b9728b`）**：将 `SSMTOverlayText.{h,cpp}` 与 `DHash64Gpu.{h,cpp}` 迁入 `src/common/`；新增 `DHash64Shader.h`、`DxgiFormatInfo.h`（修复 `DX12TextureHashUtils.h` 中 `A8P8` BPP 偏差）、`GenerateMigotoVersion.cmake` 与 `MigotoVersionMacros.h`；统一接入 `IniSpatialPool.h`（`std::bit_cast`）与 `ResourcePropertyResult.h`（`std::popcount`）。
  - **第 2 批（`3b128132`）**：新增 `HostedReShadeRuntime.h` 与 560 字节线协议锁定的 `McpMonitorRing.h`，统一 DX11 `HackerDXGI.cpp`/`McpDiagnostics.cpp` 与 DX12 `DX12HostedReShade.h`/`DX12McpMonitor.cpp`。
  - **第 3 批（`15c393c7`）**：新增 `McpProtocol.h`（补齐 `McpProvenance.cpp` 的 RFC 8259 `\u00xx` 控制字符转义及 UTF-8 分片边界检查）、`McpNamedPipe.h`（统一当前用户 SID SDDL ACL 与命名管道状态机并保留 DX11/DX12 各自重试与超时策略）、`DxbcShaderModel.h`（防 32 位回绕偏移校验并保持 DX11 `LastToFirst/"xx"` F-201 与 DX12 `FirstToLast/nullptr` F-201b 语义）、`ShaderBytecodeHash.h`（修复 DX11 字节码偏移边界检查并严格保持 DX11 FNV-0/1 与 DX12 FNV-1a 历史哈希逐位一致）及 C++17 兼容的零堆分配 `AddressFormat.h`（保持 DX11/DX12 各自崩溃目录回退契约）。

## 验证

- **构建与全量 CTest**：DX11 Release/Debug x64（9 目标）、DX12 Release 与 `DX12_AUDIT_TESTS=ON` x64，以及 4 个 C++17 兄弟目标（`D3DCompiler_46`、`dxgi`、`D3D_Shaders`、`BinaryDecompiler`）全部 0 报错、0 新增警告构建通过；全量 CTest **176/176 全部通过**（DX11 Release **20/20** + DX12 Audit Release `-j 1` **156/156**，含 `dx11_upstream_regression`、`dx11_crash_diagnostics_regression`、全部 6 项 `dx11_mcp_*`、`dx12_shader_model_audit`、`dx12_analysis_options_capture` 及完整 H1–H8 套件）。
- **专项审计、ABI 与文档**：DX11 Stage 1 双 ASan 专项回归（`F-115`、`F-190`、`8/8 F-103`）、独立 Python 回归脚本、Release `d3d11.dll` 45/45 导出与 70/70 Hook RVA 一致性校验、5 轮交替微基准与 `P-01` 行为摘要一致性校验（`ac7e6f03e557f587`）、上游检查脚本（`eee4e2af`，`new: 0`）以及 VitePress 2 文档构建（`scripts/build-docs.ps1`）全部通过。
- **待目标环境验证**：目标游戏内实机表现、真实硬件显卡帧率对照、外接 ReShade 与复杂多 Mod 长时间游玩稳定性尚待目标环境实测验证。
'@
    }
    'v1.3.52' {
        $releaseBody = @'
## DX12 2D UI 待决 SRV 锁风暴修复与运行时热点优化（PR #35）

审核、修复并合并 PR #35，消除 2D UI 静态贴图替换路径在 GPU 描述符堆上的 `SRWLOCK` 争用，并引入 5 项 DX12 运行时性能与退出持久化可靠性优化（保留原作者提交署名）：

### 1. 2D UI 待决静态贴图 SRV 锁风暴消除（`DX12ResourceTrackerHooks.cpp` / `DX12ModRuntimeLoad.cpp`）
- **GPU 描述符堆无锁旁路与 CPU 堆过滤**：`gPendingStaticTextureSrv` 仅追踪 CPU 暂存堆（`gpuStart == 0`），在 `RecordConstantBufferView`、`DX12RecordCreatedShaderResourceViewFast`、`DX12RecordCreatedUnorderedAccessViewFast` 与 `PropagatePendingStaticTextureSrvCopySimple` 中新增 `gpuStart != 0` 无锁跳过与 32 槽位 CPU 堆过滤，避免每次向着色器可见主堆写入/拷贝描述符都争用排他 `SRWLOCK`。
- **防止无关贴图持续堆积**：跳过已知且不匹配任何静态替换哈希的贴图登记；在 `DX12NotifyStaticTextureHashReady` 未命中时及时清理该资源的待决条目；F10 重载禁用静态贴图替换时自动清空待决表。

### 2. 五项 DX12 运行时性能与可靠性优化
- **512 KiB 原生骨骼调色板上传页与 64 KiB 降级（`DX12PreSkinRuntime.cpp` / `DX12UploadPageAllocator.h`）**：`AllocateNativePaletteUploadLocked` 优先使用 512 KiB `UPLOAD` 页降低频繁姿态上传的翻页开销，创建失败且尺寸小于 512 KiB 时自动回退原有 64 KiB 策略。
- **每线程 64 字节缓存行录制计数器（`DX12RecordingCounters.h` / `DX12CommandListRuntime.h` / `DX12ModState.h`）**：将 `Draw`/`Dispatch` 与 7 项热点 `DX12PerfDiag` 计数器迁移至 128 路 64B 对齐独立线程槽（溢出回退共享槽），通过读侧基线保持诊断清零语义无写入干扰。
- **小型静态 `.ib` 索引缓冲共享 `GPU_UPLOAD` 放置页（`DX12StaticIndexPages.h` / `DX12LoadedResources.cpp`）**：在支持 `D3D12_OPTIONS16::GPUUploadHeapSupported` 的显卡上，将未填充的小型只读 `.ib` 缓冲（`<= 256 KiB`、`R16_UINT`/`R32_UINT`）按需放置到共享 `D3D12_HEAP_TYPE_GPU_UPLOAD` 页并由 `SetPrivateDataInterface` 跨重载固定堆生命周期；不支持或竞争/失败时回退原上传路径。
- **静态精确索引绘制规则 O(1) 常量时间查找（`DX12CommandRuntimeSnapshot.h` / `DX12TextureOverrideMatching.cpp` / `DX12ShaderOverrideRuntime.cpp`）**：为无运行时谓词的 `independentIndexedOverrides` 桶预构建单条目/稠密 `FirstInstance` 查找表，重叠/稀疏及依赖 VB1、PreSkin 输出标签或命名空间 PreSkin 活跃度的规则保持原顺序优先级扫描。
- **退出持久化预留一次性文件名（`SSMTPersistentSettings.h/.cpp` / `DX12RuntimeControl.h`）**：DX12 在注册 `std::atexit` 前预生成 2 个 128 位随机文件名后缀，避免进程退出阶段系统 RNG 已卸载导致 `d3dx_user.ini` 退出保存失败；同时保持与 DX11 C++17 隔离兼容。

### 3. 审核修复与加固
- **修复待决静态贴图 SRV 过滤器的并发与边界缺陷（`DX12ResourceTrackerHooks.cpp`）**：
  - 将 `gPendingStaticTextureSrv.epoch` 改为标准奇偶 Seqlock 并在读侧 `HeapMayHavePendingStaticTextureSrv` 补齐 `std::atomic_thread_fence(acquire)`，消除并发清表时的乱序与漏检窗口。
  - 在待决表排空（`byResource` 与 `ownerByDest` 归零）时通过 `ResetTrackedCpuHeapsLocked` 重置 32 槽位 CPU 堆过滤器，防止长时间游玩创建/销毁超过 32 个瞬态 CPU 堆后 `trackedCpuHeapOverflow` 永久粘滞；补齐无堆记录时的保守溢出保护与空指针防护。
  - 修复 `TryWriteStaticShaderResourceView` 立即覆写已有待决槽位时未清除旧资源待决记录导致旧贴图哈希晚到反覆写新替换的缺陷；修复 `RecordPendingStaticTextureSrv` 超过 16 槽位时遗留孤儿 `ownerByDest` 键的缺陷，并在锁外补做已知匹配哈希立即重写与解锁后复检闭合异步哈希到达 TOCTOU 窗口。
- **回归测试与文档**：新增 `dx12_pr35_pending_srv_and_audit_fixes` 端到端 WARP 渲染像素回读 + D3D12 Debug Layer 回归测试，同步更新 `usage/dx12/resources.md`。

## 验证

- DX11 Release x64（C++17）与 DX12 Release x64（C++20）全量构建及全套 CTest（`-j 1`）**176/176 全部通过**（DX11 **20/20** + DX12 **156/156**，含新增 `dx12_pr35_pending_srv_and_audit_fixes`、`dx12_recording_counters`、`dx12_static_index_pages`、`dx12_gpu_static_index_pages`、`dx12_indexed_selector`、`dx12_exit_settings_{create,replace,unavailable}`、`dx12_native_palette_uploads`、`dx12_gpu_native_palette_uploads`、`dx12_pr33_*`、`dx12_pr34_*` 及完整 H1–H8 套件，WARP + D3D12 Debug Layer 0 报错）。
- 实卡 GPU 硬件审计（NVIDIA GeForce RTX 5070 + D3D12 Debug Layer）：`dx12_runtime_audit --gpu-static-index-pages-hardware`（共享 `GPU_UPLOAD` 页 + 重载回读）与 `--gpu-native-palette-uploads-hardware` 均通过且 0 报错。
- VitePress 2 文档构建通过（`scripts/build-docs.ps1`）。
- 目标游戏内实机帧率收益、2D UI 贴图包与复杂多 Mod 长时间游玩表现尚待目标环境实测验证。
'@
    }
    'v1.3.51' {
        $releaseBody = @'
## DX12 战斗/切人卡顿优化、裸 `null` 表达式修复与 `IndependentDrawCache` 全面解锁（PR #34）

审核、修复并合并 PR #34（Waves 1–5.6），面向高复杂度 V4 / RabbitFX Mod 显著扩展 DX12 `IndependentDrawCache` 覆盖范围、消除战斗与多角色切换期 CPU/显存抖动，并修复裸 `null` 表达式解析缺陷：

### 1. 表达式解析与重型 V4 / RabbitFX 绘制缓存解锁（PR #34）
- **修复共享表达式解析器裸 `null` 识别（`MigotoCommandVmUtils.hpp`）**：在 `ExpressionParser::ParsePrimaryValue` 中将运行时裸 `null`（`!dynSlot && lowerBare == "null"`）路由至 `ParseTextureFilter`，修复含 `oD !== null` / `ps-tN === null` 的变量赋值在加载期被静默丢弃的问题，同时保持非运行时校验拒绝语义与 DX11 C++17 兼容。
- **8 路 `IndependentDrawCache` 与扩展依赖覆盖（`DX12ShaderOverrideRuntime.cpp` / `DX12CommandListExecutor.h/.cpp` / `DX12ResourceAliasStore.h`）**：
  - TLS 绘制缓存扩容至 2048 键 × 8 路变体桶（`kMaxVariants = 8`），新增逐条目全局别名读写追踪（`ScopedObserver`）与 `matchFormat` 回放，消除 `Resource_V4_CurIb = ref ...` 导致的整表清空。
  - 补齐 `IniParams`（`x0..w511`）、纯空值检查（`o0..o7`/`oD`/`[pvhdg]s-tN === null`，在缓存键引入 `omBoundMask`）、`$var = time` 心跳回放、`time <cmp> $global` / `$A <cmp> $B` 比较守卫、`$A = $B` 复制回放与自动降级（`DemoteGlobalCopiesReadingSlot`）、静态多 IB `hasPerDrawIaOverride`（补全 `DX12ModIaReplacement` 拷贝/移动语义）以及绘制内死分支跳过。
  - 新增绘制内临时调用者 SRV 保存/恢复通道（`DrawLocalSavedCallerSrv`），对 `Resource = ref ps-tN` → 同槽 `ps-tN = ref Resource` → `Resource = null` 模式实现零热路径阻塞并自动在跨槽/属性/自定义着色器/未闭合路径回退物化；将 `readResourceProps` 上限由 16 提升至 256（时间/全局比较由 16 提升至 64），不可变 `.dds` 属性省略改为按资源名检查别名；移除 `vramEvictionVersion` 触发的整表清空（改为基于 `weak_ptr` 逐变体淘汰），并为持续不可缓存绘制增加 4 次阻塞后 64 次退避。
  - 为 `DIRECT_DRAW_DIAG` 新增限频 `last_block_detail` 诊断字段。
- **VM 热路径、堆分配与显存上传调度优化（`MigotoCommandVmUtils.hpp` / `DX12DdsTextureLoadUtils.h` / `DX12LoadedResources.cpp` / `DX12CustomCompute.cpp` / `DX12PreSkinRuntime.cpp` / `DX12GraphicsTextureCopy.cpp` / `DX12Presets.cpp`）**：
  - 引入自同步 64 位 `LocalScopeBloom`、TLS `NamespacedVariableTls`、透明大小写不敏感 `mLocalResourceAliases`、内联 ASCII `ScanIndependentCacheExpr`、`HasAnyBufferSnapshotsFast` 快速守卫与 `ReadNamedView` 冗余查找跳过。
  - DDS 上传通道槽位由 4 扩至 32（移除整块 WC 内存清零与逐文件刷盘日志）；DXGI 显存预算查询节流至 5 秒一次；常态空闲驱逐调整为 5 分钟、动态软上限为 `clamp(35% 预算, 2.5 GiB, 5.5 GiB)`（中度压力 1200 帧且满 20 秒、86% 紧急压力 300 帧），PreSkin 与 CopyPool 保留延长至 10,800 帧；`PrepareDeferredPresetDraw` 补齐 `SetShaderConstant` 执行。

### 2. 审核修复与加固
- **缓存表达式扫描与比较语义修复（`DX12CommandListExecutor.h` / `DX12ShaderOverrideRuntime.cpp`）**：
  - 将 `o0..o7`/`oD`/`[pvhdg]s-tN` 的纯空值缓存判定严格限定为 `===`/`!==`（拒绝依赖 `filter_index` 的 `==`/`!=`），并补齐前后运算符优先级边界（移除不安全的 `!` 前边界，防止 `!a == b` 或 `ps-t0 === null + 1` 误缓存）；`EvalTimeCompare` 对齐 `ExpressionParser` 的 `float` 精度与 `StrictEq`/`StrictNe` 位等语义；`writtenGlobalCopies` 回放对齐 `float` 截断并重置 `ApplyDynamicBlendFactorRenderState` 后的空值允许标记。
- **全局别名追踪与缓存一致性修复（`DX12ResourceAliasStore.h` / `DX12ShaderOverrideRuntime.cpp`）**：
  - 修复 `entry.aliasRevision` 在缓存写入和回放阶段用写后修订号覆盖导致的自读后写（如 `ib = ResourceCurIb; ResourceCurIb = ref ResourceIb2`）及跨线程并发别名修改静默漏检问题。
  - 缓存命中回放全局别名写入时调用 `DX12ForgetRecordingBufferSnapshot`，防止旧计算/录制缓冲快照遮蔽新别名。
  - 修复 `DX12ResourceAliasStore::Resolve` 在 `ScopedObserver` 激活且经过本绘制自写别名时遗漏下游外部跳（如 `ResourceA = ref ResourceB` 后读取 `ResourceA -> ResourceB -> Leaf`）及循环别名溢出标记。
- **绘制内 SRV 暂存与自定义着色器元素修复（`DX12CommandListExecutor.h/.cpp` / `DX12ShaderOverrideRuntime.cpp` / `DX12Presets.cpp`）**：
  - 在 `~DX12CommandListExecutor()`、伴随覆盖循环之后及所有非简单资源读写入口补齐 `mSavedCallerSrvSlots` 物化/刷出；将 `DrawLocalSavedCallerSrv` 捕获限定为空占位资源（避免跳过静态 DDS/缓冲的 `= null` 清理），并修正 `ALL` 可见性表跨阶段补丁过滤。
  - 修复 `RunRegisteredCustomShaderElement` 中 `pre`/`post` 拆成两个 `CommandVmRunScope` 导致 `local $saved = x0; ...; post x0 = $saved` 丢失局部变量的回归，并接入 `BlockIndependentCache()`、`MarkChanged()` 及 `ReplacementHasAnyEffect`/`ReplacementIsStaticTemplateCandidate` 对 `customElementRecords` 的判定。
  - 修复 `PrepareDeferredPresetDraw` 在 `post` 阶段执行 `post x0 = 0` 之后才抓取 `record.iniParams` 的时机问题。
- **显存驱逐与 `LocalScopeBloom` 加固（`DX12LoadedResources.cpp` / `MigotoCommandVmUtils.hpp` / `DX12CpuCommandLists.h`）**：
  - 实际驱逐文件纹理后重置 `gLastVramQueryTickMs`，避免在 5 秒节流窗内基于陈旧压力读数反复过度驱逐；低帧率挂钟驱逐时同步退役指向已驱逐文件的 `<captured>` 别名。
  - 补齐 `NamespacedVariableTls` 空命名空间保护、`LocalNameBloomMask` 非 ASCII 折叠与 `PhasedBranchLocals`/`CpuListCallScope`/`SavePostLocals` 的 bloom 失效同步。
- **文档与测试**：同步更新 `usage/dx12/resources.md` 显存 LRU 策略说明；新增 `dx12_pr34_indep_cache_parser_and_audit_fixes` 端到端 WARP + D3D12 Debug Layer 回归测试。

## 验证

- DX11 Release x64（C++17）与 DX12 Release x64（C++20）全量构建及全套 CTest（`-j 1`）**168/168 全部通过**（DX11 **20/20** + DX12 **148/148**，含新增 `dx12_pr34_indep_cache_parser_and_audit_fixes`、`dx12_pr33_cbv_snapshot_and_preskin_suppress`、`dx12_d3d11on12_interop` 连续 5/5 稳定通过、`dx12_runtime_audit` 及 `dx12_analysis_options_capture`，WARP + D3D12 Debug Layer 0 报错）。
- VitePress 2 文档构建通过（`scripts/build-docs.ps1`）。
- 目标游戏与真实硬件显卡下的实机帧率收益、多角色战斗切换与重型 V4/RabbitFX Mod 兼容性尚待目标环境实测验证。
'@
    }
    'v1.3.50' {
        $releaseBody = @'
## DX11 `d3d11.dll` F10 配置重载失效与 Mod 自定义着色器加载失败修复

修复 `v1.3.47`–`v1.3.49` 中用户反馈的 `d3d11.dll` 按 F10 无法重载配置，以及部分 Mod（如携带第三方分支 24 字节头 `.bin` 缓存的自定义计算着色器）无法正确加载 Shader 的问题，并同步加固 DX12 侧等价路径：

### 1. 修复 `d3d11.dll` F10 无法重载 Mod（及多交换链/持久化阻塞）
- **修复多交换链空闲主控永久饿死全局帧动作（`HackerDXGI.cpp` / `HookedDXGI.cpp` / DX12 `DXGIHookRuntime.h`）**：
  - `SSMTFrameActionTarget` 将永久单向标记 `has_presented` 改为基于 `GetTickCount64()` 的活跃提交时间窗（500 ms）；当早期启动/过场/探测/旧窗口交换链停止 `Present()` 但尚未销毁时，当前活跃渲染交换链会自动接管全局 `RunFrameActions` 与热键分发，不再永久吞掉 F10 等热键与 `[Present]` 命令，同时保留双活跃交换链防重复执行与代理交换链驱动非提交渲染设备的语义。
  - 修复 `HookedDXGI.cpp` 在 `IDXGIDevice` 与 `hook = recommended/all` 下误将已跟踪设备记为 `device_was_wrapped = false` 的问题。
- **修复 `SSMTPersistentSettings::Save` 严格拒绝导致的 F10 静默中止（`SSMTPersistentSettings.cpp` / `IniHandler.cpp`）**：
  - 兼容升级历史非 UTF-8（如中文 Windows GBK/CP936、UTF-16LE/BE）`d3dx_user.ini`（先原样备份原始字节至 `.ssmt-backup-*`，再无损转码合并为 UTF-8），不再因 `ERROR_NO_UNICODE_TRANSLATION (1113)` 阻断 F10。
  - 允许路径命名空间含 `=`、非 ASCII 大小写折叠重复键、硬链接（`nNumberOfLinks > 1`）以及 OneDrive / CompactOS（WOF）/ Dedup 等良性重解析点（仍拒绝目录、符号链接与挂载点）。
  - 在 `ReplaceFileW` 前关闭自身只读句柄，在不支持 `ReplaceFileW` 的文件系统（FAT32/exFAT/网络卷）回退至 `MoveFileExW` 原子替换并清理失败临时文件。
  - 当持久化保存确实因外部锁等原因失败时，通过 `LogOverlay` 显示可见提示，不再静默清空提示后无响应。

### 2. 修复 `d3d11.dll` 自定义着色器加载失败与发布包 `d3dcompiler_47.dll` 打包错误
- **校验 `.bin` 着色器缓存 DXBC 容器合法性（`DxbcContainerValidation.h` / DX11 `CommandList.cpp` / DX12 `DX12CustomShaderCompile.h`）**：
  - 校验磁盘 `.bin` 缓存必须为完整合法的原始 DXBC 容器（`size >= 32`、`'DXBC'` 魔数、声明总长与全部 chunk 偏移/边界一致）。遇到时间戳与 `.hlsl` 相同但带有第三方分支自定义头（如 24 字节头 + `DXBC`）或截断损坏的 `.bin` 缓存时自动丢弃并从 `.hlsl` 重新编译。
  - `CustomShader::substantiate` 在 `Create*Shader` 失败时记录带 `HRESULT` 的警告日志，避免静默失败。
- **修复发布包错误打入 `D3DCompiler_46` 调试桩包装器（`scripts/publish_release.ps1` / `scripts/build-cmake.ps1`）**：
  - 此前发布包将 218 KB 的 `D3DCompiler_46` 包装器（缺 `D3DCompiler_46_org.dll` 时所有 `D3DCompile`/`D3DCreateBlob` 均返回 `0x8007007E`）以 `d3dcompiler_47.dll` 打包发布；现改为打包仓库内微软官方签名重分发版 `Dependencies/d3dcompiler_47.dll`（4.9 MB），并在打包脚本增加大小防回退校验。

## 验证
- Release x64 全量 CTest **167/167 通过**（DX11 20/20 + DX12 147/147，含新增多交换链空闲接管 F10 重载、非 UTF-8/UTF-16/`=` 键/硬链接持久化，以及中文空格路径下 24 字节异源头 `.bin` 自动丢弃并重编译创建 WARP `ID3D11ComputeShader` 回归测试）。
- 使用新构建 `d3d11.dll` + 微软重分发版 `d3dcompiler_47.dll` 在 WARP 上实测加载用户反馈 Mod 的 `Kafka.ini` 与 `Shader\LegMatch133/172.{hlsl,cs_5_0.8000.bin}` 副本：确认自动丢弃两份异源头 `.bin` 缓存并零报错完成编译。
- 注：目标实机游戏内交互体验待用户更新此版本后实测确认。
'@
    }
    'v1.3.49' {
        $releaseBody = @'
## DX12 跨绘制/同命令列表 CBV 快照查找与 PreSkin 跳过派发重定向抑制（PR #33）

审核、加固并合并 PR #33，修复 DX12 图形阶段 CBV 持久快照跨绘制查找与共享 PreSkin 部件切换皮肤后的陈旧重定向残留问题：

- **跨绘制与同命令列表图形 CBV 快照解析（PR #33）**：
  - 新增 `DX12TryGetInputBufferSnapshot`，允许 `vs-cb*`/`ps-cb*` 等图形阶段 CBV 覆盖解析同一命令列表内尚未提交的早期绘制/计算 `copy` 快照（`entry.dirtyOnList == currentListId`），以及已提交的跨绘制/跨命令列表持久复制快照，无需依赖活动计算会话。
- **PreSkin 跳过派发时即时抑制陈旧扩容重定向（PR #33）**：
  - 当已匹配的原生 PreSkin 命令列表因皮肤门控等条件返回 `false` 而改由原版计算着色器回写 `originalResource` 时，通过 `DX12PreSkinOutputResizeCacheEntry::redirectSuppressed` 与 `SuppressPreSkinOutputResizeForOriginalResource` 立即抑制缓存重定向、重建已发布 VA 区间并清除活动全局/单命令列表/基线映射，让 IA 顶点缓冲即时回退至原版缓冲；当后续再次执行 Mod PreSkin 派发时透明重新激活缓存条目。

## 审核修复与加固

- **CBV 持久快照生命周期与语义修复**：
  - 在 `DX12ModForgetPendingPreSkinSubmissionsForCommandList` 接入 `DX12ForgetPendingPersistentCopySnapshotsForCommandList`，在命令列表未提交即被 `Reset` 或销毁时自动清除 `pendingByList` 及其未提交快照，防止后续复用同一命令列表地址时误读未执行的 GPU 缓冲。
  - 修复 `DX12TryGetInputBufferSnapshot` 与图形 CBV 绑定路径的 `null` 快照墓碑遮蔽（`bool *nullMasked`），避免失败拷贝后误回退复活静态加载资源，并补齐 `gResourceAliases` 别名解析及“同 CL 脏拷贝 > 当帧 `frameBuffers.named` > 跨绘制已提交快照”的精确新鲜度优先级。
  - 修复 `RecordBufferSnapshot` 中 `persistentCopyBuffers` 池复用遗漏 `|| pooledHit` 前导状态转换屏障（`NON_PIXEL_SHADER_RESOURCE -> COPY_DEST`）导致的跨命令列表/跨帧 D3D12 屏障失配。
- **PreSkin 重定向抑制加固**：
  - 为 `AcquirePreSkinOutputResizeCacheEntry` 增加 `allowReactivateSuppressed` 门控并由 `PreloadPreSkinOutputResizeCache` 传入 `false`，防止加载后前 120 帧内每次 `Present` 预热重新激活并重注册已被皮肤门控抑制的条目。
  - 补齐 `AcquirePreSkinOutputResizeCacheEntry` 双锁竞争重入分支漏掉的 `BumpPreSkinOutputResizeGeneration()` 与 `originalViewBytes` 更新；为 `ExecuteNativePreSkinCommandList` 全部回退原版派发的早退路径接入 `SuppressPreSkinOutputResizeForOriginalResource`；引入 `gHasPreSkinOutputResizeBaseline` 原子标记并在仅缓存抑制时同样递增 `gPreSkinOutputResizeClearGeneration`，避免 `tlsRegMemo` 缓存陈旧。
- **回归测试**：新增 `dx12_pr33_cbv_snapshot_and_preskin_suppress` 端到端 WARP + D3D12 Debug Layer 回归，覆盖同 CL 未提交/别名/跨 CL 已提交 CBV 快照、池复用屏障、CL Reset 丢弃、null 墓碑遮蔽、以及 PreSkin 同帧/跨 Present 抑制、Preload 防误激活与重新激活。

## 验证

- DX11 Release x64（C++17）与 DX12 Release x64（C++20）全量构建与全套 CTest **167/167** 通过（DX11 **20/20** + DX12 **147/147**，含新增 `dx12_pr33_cbv_snapshot_and_preskin_suppress`、`dx12_h7_59_native_primitives_p1_to_p5`、`dx12_custom_compute_commands`、`dx12_game_graphics_shaders`、`dx12_runtime_audit` 及 `dx12_analysis_options_capture`，WARP + D3D12 Debug Layer 0 报错）。
- 目标游戏与真实硬件显卡下的实机皮肤切换与跨绘制 CBV 管线表现尚待目标环境实测验证。
'@
    }
    'v1.3.48' {
        $releaseBody = @'
## DX12 全域深度复审与 10 轮兼容性/正确性闭环（H8-01–H8-10）

在 `v1.3.47` 基础上对 `src/DirectX11` 与 `src/DirectX12` 全部子系统进行了逐模块深度排查，定位并闭环了 10 批隐蔽内存安全、并发生命周期、DXGI/设备、表达式求值、命令列表 VM、着色器/CustomShader/反编译器、资源池/复制/清除/转储、TextureOverride/追踪与 Hunting/F8/MCP 一致性缺陷：

- **并发生命周期、DXGI 与设备对齐（H8-01–H8-03）**：
  - 修复多线程内存与锁序边界、崩溃转储工作线程生命周期与性能 HUD 统计/列格式化缺陷。
  - 在 DX12 补齐 `[Hunting] overlay_language`（`auto`/`zh-CN`/`en`）、托管 ReShade D3D12（`GIMI_HOSTED_RESHADE_DLL` / `GIMI_HOSTED_RESHADE_CONFIG`）、`[System] skip_swapchain_wrap`、私有直通互操作 IID 与多交换链动态渲染主交换链选举。
  - 对齐交换链创建期覆写、`ForceFullScreen`、`waitfordebugger` 等待前先行完成日志/崩溃/钩子初始化、`ResizeBuffers(0, 0)`、`D3D12ProcessGate`/`D3D12Proxy` 与 `IniDocument::GetInt` 边界。
- **表达式求值、命令列表 VM 与回调时机（H8-04–H8-06）**：
  - 修复表达式大小写不敏感解析、阶段槽判断、短路求值、`kFrameVarAll`、`[BuiltIn*]`/`[Key*]`/`[Preset*]`/`[Constants]` 的 `@Pool*`/`post $PoolPersist`/`Pool->SourceStride` 及未绑定 `rt_width = -1` / `ps = -0.0f`（保持 `draw_number`/`dispatch_number` 严格限定于游戏命令列表录制上下文）。
  - 修复命令列表 VM 快路径、编译期 pre/post、静态 `local $x`、子 `[CommandList*]` 局部变量跨越 `[TextureOverride*]` pre→post 传递、`handling = skip/abort` 守卫、重复哈希槽位重映射、非索引绘制绑定 IB 匹配，以及 `[Present]`/`[Clear*]`/`[Key*]`/`[Dispatch*]`/`ExecuteIndirect` 回调对齐、`UpscalingSwitchBb`、`DX12ClearEventInvocation` pre→post 局部变量传递与成环代理警告。
- **着色器、CustomShader、反编译器与资源管线（H8-07–H8-09）**：
  - 修复 `IniParams` 探测（`ini_params = -1`、DXBC `SHEX`/`SHDR` 回退、4096 无界上限）、`blend` 合并、FXC SM5 回退、Present 默认混合因子 `{1,1,1,1}`、`scope = inline` 与 `RecordInlineGraphicsElement` 绘制模式、19 项反编译器自动修复标志与 FXC 校验报错注释，以及 `[ShaderRegex*]` 配置告警（同时保留 `PrepareGameShader` 跨 F10 重载的拓扑世代守卫）。
  - 统一文件纹理池 `FileTexturePool::views` 与通用池 `\x1fPool[slot]`（含区间 `resolve_msaa`）、`copy_desc` 无类型颜色纹理底层、`copy o0/oD/bb/this` 目标覆写、颜色 MSAA 静息态、零拷贝实时 `ResourceDst = ref <buffer slot>`、无类型 RTV/DSV `clear` 与 `clear` 优先级，以及对 GPU 副本/着色器写入/全视图捕获命名纹理的同步 GPU 回读像素 `dump`（保留部分子视图/重解释视图的诊断拒绝与正确可写缓冲 `.dsc` 步长）。
  - 修复共享 `ExpressionParser::BindingProperties()` 漏放裸资源/槽位键导致 `IaProperties` 与 `$fi = vb1` 失效的问题；对齐 `track_region_hashes` 索引绘制 VB 估算与区域优先规则；修复 `DX12ModAdjustUavDesc` `FirstElement > 0`、创建期精确哈希跳过模糊与溢出回滚、`expand_region_copy = 1` 作用于 `PLACED_FOOTPRINT`、全尺寸 `pSrcBox`/`pDstBox` 误污染、`DX12DHashGpu` 写回与最优 mip 选择、亚 4 KiB 局部缓冲页缓存合并、异步读回 8192 上限与 BC4/BC5/BC6H 条带支持及跨线程分片 `Map`/`Unmap` 追踪。
- **Hunting、F8 帧分析与 MCP 完善（H8-10）**：
  - Hunting `marking_mode = pink/zero` 不再跳过计算派发（仅 `skip` 抑制 CS，与 DX11 一致）；`marking_mode = skip` 仍执行 `[ShaderOverride*]`/`[TextureOverride*]` pre/post 命令列表并仅抑制绘制；拆离 `gShaderFixGeneration` 与 `gReloadGeneration`，使 `reload_fixes` 与 `ShaderRegex` 解绑不再意外失效动态命令列表/资源池/按键，并为 `reload_fixes` 补齐 `#include` 与 Unicode 路径支持。
  - F8 帧分析支持任意空白分隔 `analyse_options` 与 `deferred_ctx_immediate`/`deferred_ctx_accurate`、`hold` 模式结束叠字提示、自动跳过内部 `IniParams`（`t120`）、`dump_on_unmap`/`dump_on_update` 接入 `FrameAnalysisDeduped`/`deduped` 去重链接，并修复单子资源非平面纹理 `Subresource = 0` 的屏障状态追踪。
  - MCP 补齐 `TEXTURE_DHASH` 静态默认堆纹理回读、`LIVE_ARM` `stage=vs|hs|ds|gs|ps|cs` 阶段消歧与 `indexed_range=1` 校验、真实生产路径 Mod 注入绘制/派发 `source=mod` 捕获、`TRACE_ARM shader=` 下 `TRACE_CHAIN` 完整上游因果溯源，以及 `ClearRenderTargetView`/`ClearDepthStencilView` 真实目标资源指针记录。
- **文档更新**：同步更新 `docs/DX12-Parity.md` 与 `usage/dx12/`（`hunting.md`、`frame-analysis.md`、`configuration.md`、`mcp.md`、`compatibility.md`）全部 VitePress 2 使用文档。

## 验证

- DX11 Release x64（C++17）与 DX12 Release x64（C++20）全量构建与全套 CTest **166/166** 通过（DX11 **20/20** + DX12 **146/146**，覆盖 `dx12_h8_01`–`dx12_h8_10`、`dx12_runtime_audit` 及 `dx12_analysis_options_capture --debug-layer` 51 项实采，WARP + D3D12 Debug Layer 0 报错）。
- DX12 Release TIMING x64 构建验证通过；DX11 上游检查无新增提交（基线 `eee4e2af`）；VitePress 2 文档构建通过。
- 目标游戏与真实硬件显卡、外接 ReShade 及 SSMT4 宿主下的实机兼容性、帧率与复杂多 Mod 组合尚待目标环境实测验证。
'@
    }
    'v1.3.47' {
        $releaseBody = @'
## DX12 Native 2.0 原语与 2D UI 贴图包支持 + DX11/DX12 SSMT4 全栈集成（PR #31 / #32）

审核、修复并合并 PR #31 与 PR #32，覆盖 DX12 Native 2.0 烘焙缓存 / 图形缓冲与 `Texture2DArray` 替换 / 2D UI 延迟贴图重写 / Win11 交换链兼容 / 挂钟显存 LRU，以及 DX11/DX12 的 SSMT4 管理器集成与扩展 D3D11.5/DXGI1.5 包装：

- **DX12 Native 2.0 原语、2D UI 与显存管理（PR #31）**：
  - 新增 `[CustomShader*]` 的 `cache_on_iniparams` 烘焙结果缓存（支持 `auto`/`1` 及寄存器区间如 `88-115`，结合资源内容世代跳过未变化的重复计算/Present 烘焙）。
  - 新增 `[TextureOverride*]` 的 `match_cs_bone_count` 按骨骼数量筛选 PreSkin 派发；图形直绑与命令执行补齐 `Buffer`/`StructuredBuffer`/`ByteAddressBuffer` SRV 与 `Texture2DArray`（切片 0）替换，并支持非镜像模式下的 `Texture2DArray`/CBV 快照追踪。
  - 新增异步静态贴图哈希完成后的延迟 CPU SRV 描述符补写与多条带读回，改善 2D UI 贴图包命中；补齐 Win11 交换链代理兼容与主线程无阻塞崩溃转储卸载。
  - 显存 LRU 回收升级为挂钟 60 秒常态空闲淘汰与 2.5 GiB 软上限（显存压力下维持 300 帧阈值），新增 MCP 管道命令 `MOD_KEYS_LOCK` 用于实时锁定/解锁 Mod 按键。
- **SSMT4 支持与 DX11 现代接口扩展（PR #32）**：
  - DX11 与 DX12 统一接入跨进程加锁（`Local\SSMT.UserSettings.v1.<sha256>`）、原地合并且写入 `.ssmt-backup-<sha256>` 备份的持久化引擎（`SSMTPersistentSettings`），并静态导出 `SSMT_ModLibraryCapabilitiesV1` 能力声明与 `SSMTBridge` PluginHost 桥接。
  - DX11 补齐 `ID3D11Device2`–`5`、`ID3D11DeviceContext2`–`4`、`IDXGISwapChain2`–`4` 包装、`HackerSwapChain::GetDevice` 包装返回、vtable 安全帧分析、未跟踪设备懒包装、`[System] skip_swapchain_wrap`、私有直通互操作 IID、多设备 `IniParams` 惰性同步、多交换链帧动作归属、托管 ReShade（`GIMI_HOSTED_RESHADE_DLL` / `GIMI_HOSTED_RESHADE_CONFIG`）及 `[Hunting] overlay_language`（`auto`/`zh-CN`/`en`）叠字本地化。

## 审核修复与加固

- **PR #31 修复**：修复 `DeviceWrapper::CreateConstantBufferView` 在开启 `NativePaletteViews` 且关闭镜像时遗漏 `RecordCreatedConstantBufferView` 导致 CBV 槽位被丢弃的问题；钳位 `Texture2DArray` `MipLevels == UINT_MAX` 并跳过 `FirstArraySlice > 0` 错误切片打包；补齐延迟静态贴图 SRV 条目在槽位覆写/拷贝/描述符堆销毁与清理时的全路径失效及活动堆校验；修复 `CaptureTexture` 拷贝失败时推入未初始化条目的问题并将条带页析构移出锁外；引入单调资源内容世代与销毁/LRU 淘汰清理消除烘焙缓存 ABA 误命中与内存泄漏，完善烘焙签名字段并保护 `UPLOAD` 堆 CBV 覆盖状态转换与非法 `cache_on_iniparams` 区间拒绝；消除 `DX12CrashReport` 竞态与函数内局部 `struct` 定义；注册 `dx12_h7_59_native_primitives_p1_to_p5` 及 `dx12_custom_compute_commands` 资源锁。
- **PR #32 修复**：修复 `SSMTOverlayText` 中 `> Cleared %u unknown user settings from %ls\n` 中文译文 `%ls`/`%u` 占位符倒置导致的解引用崩溃（并加空格式保护、4096 宽字符缓冲与自动占位符校验回归）；将 `G->iniParamsGeneration` 改为原子计数，初始化 `Globals::IniParamsReg = -1` 并追踪 `HackerContext::mBoundIniParamsReg`，防止无 `IniParams` 时覆写游戏 `t0` 等无关槽位；修复多交换链 `SSMTFrameActionGroup` 注册抢占与跨线程误调其他已呈现交换链上下文的问题，确保 `Dx11Mcp::OnPresent` 始终归属当前呈现交换链；修复托管 ReShade 在 `ResizeBuffers` 时重复 `LoadLibraryW` 泄漏与交换链释放清理；修复 `skip_swapchain_wrap` 4 条路径未解包 `HackerDevice`、以及 `CreateDeferredContext2/3` 空指针验证与 `DEFERRED_CONTEXTS` 钩子遗漏；优化 `SSMTPersistentSettings::Save` 在内容无变化时先比对再跳过冗余备份，并为 DX12 持久化后端透传 `pruneUnlistedConstants`；修复集成回归测试中 `makeWarpPair` 缺少 `AddRef()` 导致的 COM 双重释放崩溃。
- **文档更新**：同步更新 VitePress 2 使用文档（DX12 `cache_on_iniparams`、`match_cs_bone_count`、图形缓冲与 `Texture2DArray` 直绑、挂钟 LRU 60s/2.5 GiB、`MOD_KEYS_LOCK`，及 DX11 `overlay_language`、`skip_swapchain_wrap`、D3D11.5/DXGI1.5 与 SSMT4 加锁备份持久化）。

## 验证

- DX11 Release x64 C++17 与 DX12 Release x64 C++20 全量构建通过；全套 CTest **156/156** 通过（DX11 **20/20** + DX12 **136/136**，含 WARP + D3D12 Debug Layer 0 报错及全部新增 Native 2.0 与 SSMT 回归），DX11 上游检查无新增提交，VitePress 2 文档构建通过。
- 目标游戏与真实硬件显卡/外接 ReShade/SSMT4 宿主下的实机兼容性、帧率与多 Mod 组合尚待目标环境实测验证。
'@
    }
    'v1.3.46' {
        $releaseBody = @'
## DX12 显存管理、PreSkin 身份隔离与全链路 CPU 热路径优化（PR #28 / #29 / #30）

合并并审核加固 PR #28、PR #29、PR #30 与 DX11 帧分析日志修复，覆盖显存自动回收、PreSkin `vb0` 生产者隔离与全链路录制热路径优化：

- **显存 LRU 自动回收与超大 DDS 保护（PR #28）**：
  - 按最近使用帧号对可回收静态文件纹理与辅助 GPU 缓存池（持久拷贝缓冲池、纹理副本复用池、PreSkin 输出扩容缓存）执行自动 LRU 回收（1.5 GiB 软上限或 DXGI 预算压力触发），被淘汰的文件纹理在下次绑定时按需透明重载。
  - 对宽高超过 4096 像素且带完整 mip 链的非数组 `Texture2D` DDS 文件自动跳过超出 4096 像素的顶部 mip 级（如 8K→4K），修复 `TYPELESS` 图像缓冲双重分配问题。
- **PreSkin `vb0` 生产者身份隔离与命名空间活跃门控（PR #29）**：
  - 新增 `[TextureOverride*]` 的 `match_preskin_output`，按当前 `vb0` 对应的原生 PreSkin 输出生产者标签精准筛选绘制，并结合同命名空间近期 PreSkin 活跃状态保护绘制段，避免仅靠元数据哈希的 IB 覆盖误匹配到其他角色或场景网格。
- **Wave 1–12 CPU 热路径优化栈（PR #30）**：
  - 无锁描述符影子页读取、稀疏 `CopyDescriptors` 批量拷贝、32B `GpuVa` 线程本地缓存与紧凑原生调色板槽位存储。
  - 零分配命令录制句柄、IA/根表快路径、`FastIniParams` 不可变快照与按键空闲索引优化。
  - `IndependentDrawCache` 独立绘制缓存、零分配直接绘制批处理、PreSkin 活跃段世代快照与无镜像 DirectDraw 路径。
- **DX11 修复**：
  - 隔离辅助立即上下文，防止次级上下文在帧分析期间误截断主 `log.txt`。

## 审核修复与加固

- **显存与生命周期安全**：移除 `QueryProcessLocalVram` 静态 DXGI 适配器缓存避免 `DLL_PROCESS_DETACH` 持加载器锁释放；`IndependentDrawCache` 缓存的贴图视图降级为 `weak_ptr` 并在单次绘制后释放瞬态强引用，防止 TLS 缓存钉死显存阻止 LRU 回收；引入独立 `DX12VramEvictionVersion()` 避免破坏 `DX12PipelineLifetime` 环票据不变量；为持 COM 对象的 TLS 缓存补齐进程退出保护与 `WaitForHeapReaders` 死线程/卸载保护。
- **正确性与并发修复**：修复 `MigotoCommandVmUtils` 保持 DX11 C++17 兼容并以不可变快照隔离 F10 重载数据竞争；修复 `MigotoKeyBindingUtils` 条件由 `0→1` 翻转时长按按键误触发伪按压边沿及 `cycleConditions` 遗漏问题；修复 `MASK_DISPATCH_WORK` 与 `TryForwardNoopDispatch` 遗漏 `FLAG_DUMP_USAGE` 导致 `dump_usage = 1` 下计算 UAV `ShaderUsage.txt` 漏记问题；修复非紧凑描述符覆盖/拷贝遗留陈旧紧凑槽、PreSkin 扩容标签在非原生重注册时被清零以及若干热路径门控与缓存失效缺口。
- **文档更新**：同步更新 VitePress 2 使用文档（`match_preskin_output`、超大 DDS 顶层 mip 跳过与自动显存 LRU 回收）。

## 验证

- DX11 Release x64 C++17 全量 CTest **20/20** 通过，DX12 Release x64 C++20 全量 CTest **135/135** 通过（合计 **155/155**，含 WARP + D3D12 Debug Layer 0 报错及新增 VRAM LRU、PreSkin `vb0` 标签传播、独立绘制缓存、按键条件边沿与 `FastIniParams` 重载隔离专项回归），VitePress 2 文档构建通过。
- 目标游戏与真实硬件显卡下的实机帧率、显存占用与复杂多 Mod 组合尚待目标环境实测验证。
'@
    }
    'v1.3.45' {
        $releaseBody = @'
## DX12 全子系统与 DX11 语义深度对齐（H1–H5b）

对 DX12 运行时相对 DX11 的剩余语义缺口与边界偏差进行了全面排查与分批修复（排除 NVAPI 3D Vision `[Stereo]`/`[ConvergenceMap]`/`[Profile]`、Win7/DX11 专有桥接及游戏专属硬编码项）：

- **表达式、动态槽与运行时查询（H1）**：补齐动态槽表达式、`$Pool[*]`、`->Region->HashRegion`/`SpatialHash`、`this`/`bb`/`r_bb`/`f_bb`/`cursor_*`/`iniparams` 只读源与属性查询、通用纹理过滤器、`#target`/`->index`/`->lastframe`/`->offset`，以及实时 `cursor_showing` 与当前绑定 RTV/DSV 的 `rt_width`/`rt_height`。
- **命令列表语义、`ExecuteIndirect` 与原生 GPU `drawauto`（H2）**：补齐 `TextureOverride` 按 `match_priority` 升序与精确优先于模糊排序、IA-only 匹配、`ib`/`vbN = null`、非 PreSkin `cs-tN`、条件 `pre/post run`、256 层递归保护、`local` PRE→POST 传递、`checktextureoverride = Resource*`、`clear`/`store`/`dump = this`、`[Clear*]` 裸 `dispatch`/`dispatchindirect`、`[Constants]` `Resource = ref`/`reset_per_frame_limits`/`analyse_options`、`ExecuteIndirect` 完整命令列表支持与原生 GPU Stream-Out `drawauto`。
- **资源池、槽区间、`->Region`、资源加载与 UAV 计数器（H3）**：补齐 `Pool[*]`、`ps-uN`/`cs-uN`/`o-uN`（含 `o-uN` 别名）、`resolve_msaa`、`CopyMetadataFrom`/`ExpireElements`/Ring NaN 与 FIFO 默认值、`HammingDistance` 防护、槽区间↔池区间/槽区间、`->Region` 括号内逗号/`Pool[i]`/`this`/缓冲 SRV+UAV、`Resource = copy ib|ps-tN|ps-uN|o-uN`、`ib`/`vbN = unless_null`、跨命令列表 `PersistentCopySnapshots`、`.ico`/`.jxr`/`.wdp`/`.webp` 与内联 `data=`/`Texture1DArray`/`Cube`/`CubeArray`/`mips=0` 加载、Append/Consume UAV 计数器、纹理副本复用池与 `uavGpuSubmitted` 保护。
- **`[Rendering]` 追踪、1D/3D 贴图哈希、VLR 与绑定冒险诊断（H4）**：补齐 `cache_resource_data` 与有界 L2 缓冲区 CRC32C 缓存、`auto_check_texture_slots`（图形+计算+零 `ShaderOverride`+去重+`handling=skip`）、`track_implicit_index_buffers`、`track_texture_updates`（`0`/`1`/`2`）、1D/3D 纹理内容哈希、`ResolveSubresource*`/`Clear*`/`DiscardResource`/`WriteBufferImmediate` 失效链、创建期覆写失败回退重试、`override_vertex_count` 告警、typed UAV VLR 扩容、`CopyResource` 缓冲宽不匹配改写、`CUSTOM` 堆 `match_cpu_access_flags`/`match_usage`、dHash gen-0 跳过/SRV mip 钳位/`Live` 策略、`SnapshotOriginalTextures` 清理及静态 `BindHazards` 告警。
- **`[ShaderOverride]` 重复哈希合并、`[CustomShader]` 缓存与 `sampler=null`、3D/MSAA 抓帧与 Hunting（H5a）**：补齐 `allow_duplicate_hash` 真正多段合并执行、`sampler = null` + DXC/FXC `#include` + `-O3` + 磁盘着色器缓存、F8 3D DDS 与 MSAA 解析导出 + 二次按 `analyse_frame` 取消 + `ShaderUsage.txt`，以及 Hunting 60 秒无操作自动超时、同文件冲突告警、Peer Shader/Buffer 标记日志、`overlay_buffer_hash_lifetime` 钳位与 `lower_bound` 步进。
- **版本资源、全构建日志/崩溃转储、`debug_locks`、`upscale_mode=1`、CJK 叠字、Profiler 与 MCP（H5b）**：
  - `d3d12.dll` 嵌入 Windows 版本资源；Release 与 TIMING 全构建均支持 4 级 `[Logging]`（`disabled`/`warning`/`info`/`debug`，Release 默认关闭保持零开销）、`CrashDumps/` 专用工作线程 minidump（无写权限时回退 `%TEMP%\3Dmigoto-DX12-CrashDumps`）与 `[Logging] debug_locks` 运行期锁顺序死锁环检测。
  - `[Device] upscale_mode = 1` 创建隐藏窗口真实次级 `IDXGISwapChain3`（支持就地 `ResizeBuffers` 与失败回退）；完善窗口钩子 `WM_SETCURSOR` 追踪、失败回滚与退出卸载；`[Loader]` 支持多目标 `targets = A | B`、`check_target_even_without_loader`、`\\?\`/UNC 规范化与 `rundll32.exe` 引导；`[System] proxy_d3d12` 代理链含自加载保护；新增冲突 `d3dx.ini` 告警、UTF-16 BOM 拒绝与非法 UTF-8 行号告警；`[Input] optimize_hotkey_dispatch` 对齐 DX11 每帧共享 VK 快照并新增 `[Key*]` 锁定/未声明变量告警。
  - 叠加层升级为 10 槽堆叠 5 级通知、半透明底框、狩猎文字描边与 208 槽动态 Unicode/CJK 字形图集；性能 HUD 新增 `TopCommandLists` 与 `TopCommands` 全宽排行页，按 `F12` 冻结时同步写入 `d3d12_log.txt`；MCP 补齐 `STATUS` 版本号、`SHADERS`/`SHADER`、`CUSTOMS`/`CUSTOM`（结构化错误码）、`PROFILE_BEGIN`/`META`/`READ`、`TEXTURE_DHASH`、`TRACE_EVENT`/`CHAIN` 与 `LIVE_ARM` 的 `execute_indirect`/`indirect`、`so` 目标。

## 验证

- DX12 Release x64 全量 CTest **71/71** 通过（含 H1–H5b 共 6 项新增 WARP + D3D12 Debug Layer 零报错专项回归与 `dx12_analysis_options_capture`），DX11 Release x64 C++17 全量 CTest **20/20** 通过（验证 `src/common/` 共享改动零回归），TIMING 构建与 `dx12_stage_gates` **1/1** 通过，VitePress 2 文档构建通过。
- 目标游戏与真实硬件显卡下的实机帧率、中文叠字观感及复杂多 Mod 组合尚待目标环境复测；DX11 保持现有实现未引入行为回退。
'@
    }
    'v1.3.44' {
        $releaseBody = @'
## DX12 修复与兼容性增强（PR #27）

- **自定义 HLSL 像素着色器上游签名自动适配**：在 `scope = caller` 的 `.hlsl` 像素着色器构建派生 PSO 前，自动对比上游阶段（VS/DS/GS）输出签名，按需生成并缓存匹配上游寄存器编号与分量掩码的包装变体，解决同一游戏多种 VS 输出布局（如 `SV_Position@Reg0 + float2 TEXCOORD0@Reg1` 与 `float4 TEXCOORD0@Reg0` 混用）导致的 PSO 创建失败。
- **命名空间下输出恢复关键字修复与回退恢复**：修复带 `namespace = ...` 的 INI 中 `o0..o7`、`oD`、`so0..so3 = default|caller` 与 `bb` 被错误加上命名空间前缀的问题；在 `callerOutputs` 不可用时通过命令列表已记录的 `OMSetRenderTargets` 视图回退恢复；将含 `outputOverride`/`streamOutputOverride` 的绘制移出直接批处理路径，避免覆盖与屏障顺序错乱。
- **内联绘制与通道末延迟绘制根参数恢复保护**：在 `DX12ModExecuteInlineCustomDraw` 与 `FlushDeferredRenderPassDraws` 中，基于当前根签名摘要校验根描述符表、根描述符与 32 位根常量槽位类型、堆有效性与常量字数上限；内联绘制执行前先刷出延迟 SRV 替换，并在动态绘制阶段（`RunDynamicDrawPhase`）补齐内联图形自定义着色器调度。
- **SkinProbe 共享四边形索引缓冲过滤**：在 PreSkin 链接阶段采用通用启发式过滤大尺寸（≥ 64 KB）共享动态四边形索引缓冲（`firstIndex = 0` 且 `indexCount ≤ 6`，且该 IB 仅绘制 ≤ 6 索引、全为 `firstIndex = 0` 的四边形倍数或跨多个 VB0 共享），避免后处理/UI 残余 `VB0` 误关联到角色蒙皮派发。

## 审核修复与加固

- 将 `CompilePsAdaptedToUpstreamStage` 提前至 `CreateGraphicsPipelineState` 之前执行，并对适配后字节码做反射校验（寄存器编号 + 分量掩码子集匹配），消除首次失配触发的 D3D12 Debug Layer `[660]`/`[662]` 报错与 HLSL 打包错位隐患；补充 `SV_RenderTargetArrayIndex`/`SV_ViewportArrayIndex` 语义处理与无失配时免重复反射优化；规避 MSVC 14.52 在 lambda 内的内部编译器错误（C1001）。
- 将输出恢复关键字保护扩展到 `so0..so3 = default|caller`，并在两处根常量恢复循环中按根签名声明的 `num32BitValues` 与上限 64 做截断保护；移除 SkinProbe 中的游戏专属硬编码 IB 哈希，改用跨游戏通用的共享四边形缓冲池判定，并补充多四边形批次共存时的回归验证与文档更新。

## 验证

- DX12 Release x64 全量 CTest **65/65** 通过（含 WARP + D3D12 Debug Layer 零报错专项回归、`G4 S7/S8` 及 `dx12_skin_probe` 新增回归），DX11 Release x64 C++17 全量 CTest **20/20** 通过，VitePress 2 文档构建通过。
- 目标游戏实机运行与复杂后处理/多 Mod 组合场景尚待目标环境复测；DX11 保持现有实现未作功能改动。
'@
    }
    'v1.3.43' {
        $releaseBody = @'
## DX12 新特性（PR #26）

- **通用通道末延迟绘制与内联自定义着色器**：支持 `[CustomShader*]` 的 `defer = end_render_pass`（兼容 `OMSetRenderTargets` 通道与原生 `BeginRenderPass`/`EndRenderPass` 通道，在切换目标、清屏、屏障离开写状态、`ClearState` 或命令列表 `Close` 前自动刷出），以及 `scope = inline` 内联绘制与 `root_const[0..3]` 运行时根常量。
- **逐绘制 IA 拆分、持久 UAV IA 绑定与无锁 Draw 局部别名**：支持同一命令列表内多次改绑 `ib`/`vbN` 的逐绘制拆分与持久 UAV 缓冲区自动状态转换；支持 `[Resource*]` `alias_scope = draw`，将单次 Draw/Dispatch 内的临时别名限定在当前执行栈，消除多线程录制的全局锁竞争。
- **图形状态与资源查询增强**：支持每绘制运行时 `blend_factor[0..3]` 表达式、`write_mask[0..7]` 别名、整数/未绑定 MRT 槽位自动混合保护、`o0..o7`/`oD`/`so0..so3 = caller|default` 恢复调用者绑定，以及 `NativePaletteViews` 模式下的轻量 Texture2D SRV 属性查询（含 `MipLevels=0` 完整链、`@ps-tN` 与 `->BindFlags`）。
- **F6 全局 Mod 总开关**：新增 `[Hunting] toggle_mods`（默认 `F6`，支持 `hunting = 0` 下生效并显示 `MODS: ON/OFF` 屏幕提示），一键暂停全部 Mod 替换、热键与 `[Present]` 命令列表，同时保留 F8 帧分析、F10 重载与狩猎功能。

## 审核修复与加固

- 轻量输出视图改为不朽注册表 + COM `SetPrivateDataInterface` 销毁哨兵，在资源/堆失效及 `ID3D12Resource` 销毁时自动清理条目，并在重叠 `CopyDescriptors*` 拷贝前快照源槽位。
- 补齐原生 `BeginRenderPass` 内联绘制的 `DSVFormat` 匹配（默认保持深度测试关闭，消除 D3D12 Debug Layer `[1170]` 格式冲突）、8-MRT 延迟追踪、`ClearState`/Enhanced `Barrier`/`DiscardResource` 延迟刷出与非对称前后模板参考值恢复。
- 将 F6 总开关完整接入 `[Present]`、Draw/Dispatch/ExecuteIndirect 钩子及替换 PSO 路径；为继承计算描述符页分配与自定义着色器默认堆延迟初始化补齐并发互斥保护；修复计算派发下 `clear` 误入图形延迟队列、命名 RTV 视图格式/设备归属检查及 `PipelineKey` 常量根签名碰撞问题。

## 验证

- DX12 Release x64 全量 CTest **65/65** 通过（含 WARP + D3D12 Debug Layer 零报错专项回归与本次新增回归），DX11 Release x64 C++17 全量 CTest **20/20** 通过，VitePress 2 文档构建通过。
- 目标游戏实机运行与多 Mod 复杂组合表现尚待目标环境复测；DX11 保持现有实现未作功能改动。
'@
    }
    'v1.3.42' {
        $releaseBody = @'
## DX12 配置兼容和资源池修复

- 递归加载子配置时继承根配置的 `exclude_recursive`。自定义着色器可直接使用 DX11 的拓扑、混合操作和混合因子枚举名。资源匹配兼容旧版哈希字段。
- 修正 Clear 事件中 `CheckTextureOverride = this` 的执行顺序、显式 `pre` 和 `post` 的行为，以及缓冲区 UAV 视图的字节数匹配。
- 支持用 `PoolA = PoolB` 引用整池。首次读取缓冲池和查询未分配的键时使用当前模板。写入额度用尽或复制布局不兼容时保留原引用。修复整池 `copy_desc` 和 F10 重载期间，尚在执行的复制操作可能访问已释放额度对象的问题。

## 性能和验证

- 优化 IniParams 快照，省去整张变量表的复制和逐个寄存器名称查找。写满 2048 个寄存器分量时，两轮 CPU 微基准的单次中位耗时分别从 510.43 降到 24.69 微秒、从 543.47 降到 24.15 微秒。详见[测量记录](https://github.com/StarBobis/ProjectBunny/blob/v1.3.42/docs/DX12-IniParams-Snapshot.md)。
- 最后一轮 13 项相关回归均已跑通，其中 3 项在 CTest 超时后单独运行通过。WARP 验证覆盖资源池重载、Present 命令列表和描述符跟踪。尚未在目标游戏中测量帧率和帧时间。
'@
    }
    'v1.3.41' {
        $releaseBody = @'
DX12 高顶点数模型性能优化与 ShapeKey/PreSkin 修复：
- 静态 Mod 缓冲区迁移至显存 DEFAULT 堆：通过内部独立上传通道将高顶点数 VB/IB/SRV 与扩宽 SRV 拷入 `D3D12_HEAP_TYPE_DEFAULT`（64 KiB 及以下保留轻量 CPU 镜像供 CBV/间接参数读取），并在 GPU 上传围栏完成后立即释放静态缓冲与 DDS 贴图的临时 `UPLOAD` 暂存资源与命令分配器引用，避免高面数模型跨 PCIe 读取系统内存及额外占用内存。
- 缓冲 `copy` 快照跨帧缓冲池与 `cs-uN = copy` 支持：为 `RecordBufferSnapshot` 新增跨帧持久化 `DEFAULT` 缓冲池（重载时清理），消除 `copy` 路径每帧重建缓冲与资源屏障抖动；新增 `cs-uN = copy/copy_desc Resource` 与 `Resource = copy/copy_desc cs-uN`（ShapeKey 等自定义计算着色器常用写法），并修复 `AppendResourceViews` 对录制期缓冲快照别名未即时刷新的问题。
- PreSkin 输出扩容改为单缓冲自输出并启用持久化描述符缓存：`AcquirePreSkinOutputResizeCacheEntry` 不再分配双份扩容缓冲及执行整份顶点拷贝（复用同一 `DEFAULT` UAV 缓冲并保留前段原容量回拷兜底）；为需要顶点计数 CBV 补丁与输出 UAV 扩容的 PreSkin 派发启用 `PersistentPreSkinDescriptorPatch` 与线程局部描述符表缓存，并避免单次派发重复读取上传堆 CBV。
- 降低 Unmap 内容捕获的 WC 内存重复读取：`DX12CacheBufferContentRange` 改为逐页单次拷贝到 L1 栈缓冲后再比对差异，并延迟按需分配变更页数组，减少未命中变化时的临时内存开销与写合并内存二次读取。

说明与验证：
- 全部 65 项 DX12 自动化测试（含 WARP 真实 GPU 读回、D3D12 Debug Layer 校验、以及本次新增的 VRAM 上传/暂存释放、`cs-uN = copy` + 跨帧池复用、PreSkin 单缓冲扩容与持久化描述符缓存、跨页 Unmap 捕获回归）与双 DX Release x64 构建打包均已通过。
- 上述改动的实际游戏帧率/帧时间收益与高顶点数实机表现仍待目标游戏实测验证；DX11 未改动，维持现有实现。
'@
    }
    'v1.3.19' {
        $releaseBody = @'
DX11 更新：
- 屏幕通知、错误、Hunting 和统计支持 UTF-8/中文路径，使用 GDI Unicode 遮罩和现有 D3D11 合成，不新增静态 DLL 依赖；移除 SpriteFont 字库依赖。
- 修复 hook=all 下内部设备获取路径导致包装 InputLayout 进入原生调用链的问题，保留游戏侧 GetDevice 身份和引用计数语义。
- ShaderRegex 支持重复填写 exclude_hash，每行一个 Shader Hash；排除发生在 Shader 处理阶段。
- VB TXT 仅保留 [0]～[10] 的 11 个样例及布局说明，BUF 仍完整保存。依赖完整 VB TXT 的导入工具应改用支持 BUF 的流程。
- 同步上游 4b29e9b3、1231d8dd、b0bff3fa：共享 HammingDistance，新增 match_format/match_dhash、->getmatchformat 及 PS dHash 贴图槽位匹配。
- 新增 ps->MatchTextures(ResourceFilter) = ref ResourceReplacement、run = SnapshotOriginalTextures 和 run = RestoreOriginalTextures。修正置信度钳制并补齐快照失效、空槽位恢复和候选优先级处理。
- 保留 original_format/original_dhash 与 ->originalformat 旧语法；新键优先。

验证：DX11 Release 构建、全部 7 项 CTest 通过，包含真实 WARP、原生 Hook、DLL 加载、Present/缩放、中文渲染、INI 和贴图匹配回归。中文 GDI 版本已由用户在 Naraka 验证；新增 dHash 匹配功能尚待目标游戏验证。DX12 保持现有功能和标准。
'@
    }
    'v1.3.18' {
        $releaseBody = @'
DX11 F8 帧分析修复与优化：
- 修复通用 Buffer 文本导出将问号写入文件名、导致部分 TXT 创建失败的问题；文件名与文本标签统一使用 bufN。
- Frame Analysis 日志固定使用 UTF-8，支持中文路径、名称及 emoji。
- 增大 TXT 写入缓冲，减少 VB/IB 格式化调用；DDS 紧密行布局直接同步写入，减少中间复制。
- 新增 Dump timing 分阶段汇总，可检查 Map 等待、哈希、文本/二进制/纹理保存及链接耗时。包含嵌套阶段的项目不应重复相加。
- 保留同步抓取、内容哈希、资源命名与链接流程。实际游戏中的提速幅度取决于抓取内容与环境。

验证：DX11 Release 构建及全部 4 项 CTest 通过，涵盖原生 WARP 导出、文本字节、DDS 像素/mip、UTF-8 和链接回归。发布包另执行双 DX x64 Release 构建、AMD64 PE 与 SHA256 校验。
'@
    }
    'v0.1.13' {
        $releaseBody = @'
修复：
- 修复贴图替换在切换场景后失效的问题。旧的贴图内容哈希是单发追踪：上传时的捕获一旦丢失（读回队列压力、上传形状不被识别、上传发生在追踪开启之前），该贴图整场游戏都无法再被内容哈希匹配，表现为换场景后 mod 贴图悄然失效。现在改为 wanted-texture 集合 + 有界重试：任何对顶层 mip 的写入都会把贴图标记为"需要哈希"，读回管线按指数退避自动重试（最多 6 次、约 20 秒窗口），丢失的捕获只带来一两帧延迟，不再永久失效。
- 贴图匹配时遇到未哈希贴图的按需补算也切换到同一管线：补算请求去重后进入重试循环，哈希在一两帧内发布，而不是按冷却时间零散重试。
- 通过 CopyResource 整体拷贝上传的贴图此前完全没有内容哈希覆盖（只有 CopyTextureRegion 被追踪），现已纳入，以这种方式流式加载贴图的场景也能正常匹配。

其它：
- 覆盖口径从"上传形状识别"改为"内容写入标记"，移除旧的单发上传追踪、覆盖形状判定及相关诊断代码，逻辑更直接。
'@
    }
    'v0.1.12' {
        $releaseBody = @'
修复：
- 修复卧龙启动崩溃：接管主 EXE 导入表里的 D3D12CreateDevice / D3D12GetDebugInterface / D3D12GetInterface（兼容序号导入），并修正交换链与资源包装的对象边界，不再让代理对象进入原生调用链。
- 回退到 3e94127 的 IA 内容哈希四步与全屏闪烁修复，保留 DX12StoredPso 自有存储化与崩溃报告的改进。

其它：
- Profiling HUD 显示方式优化。
'@
    }
}

if ($PackageOnly) { return }

$release = Invoke-GitHubApi -Method Post `
    -Uri "https://api.github.com/repos/$releaseRepo/releases" `
    -Body @{
        target_commitish = (git -C $root rev-parse HEAD).Trim()
        tag_name   = $tag
        name       = "ProjectBunny $tag"
        body       = $releaseBody
        draft      = $true
        prerelease = $false
    }

foreach ($assetPath in @($zipPath, $manifestPath)) {
    $assetName = Split-Path -Leaf $assetPath
    $uploadUri = ($release.upload_url -replace '\{\?name,label\}$', '') + "?name=$assetName"
    Invoke-GitHubApi -Method Post -Uri $uploadUri -Body ([IO.File]::ReadAllBytes($assetPath)) -ContentType 'application/octet-stream' | Out-Null
}

$published = Invoke-GitHubApi -Method Patch -Uri "https://api.github.com/repos/$releaseRepo/releases/$($release.id)" -Body @{ draft = $false; make_latest = 'true' }
Write-Host "Release published: $($published.html_url)" -ForegroundColor Green
