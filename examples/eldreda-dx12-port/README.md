# Eldreda OG DX12 移植与零全局追踪优化配置

以《绝区零》Windows x64 + DX12（含 4K 光追）为验收环境。本目录包含两代可复现 DX12 移植配置、通用蒙皮 Compute Shader 源码、素材转换脚本与 SHA-256 校验表（不含原 Mod 二进制网格与贴图素材；`资源校验.tsv` 与 `prepare_assets.py` 校验范围覆盖基础版 `port.ini` 及转换后的网格/贴图，不含 `port_v2.ini` 与 HLSL/CSO 着色器）。

- **`port.ini`**：基础 PreSkin 移植配置（使用游戏原生蒙皮 CS 替换输入缓冲）。
- **`port_v2.ini`（推荐，配合 `[DX12Gates] descriptor_native_palette_views = 1`）**：面向零全局逻辑描述符追踪的高性能单次 Dispatch PreSkin 配置。

## 针对 DX12 的关键 Mod 侧优化（`port_v2.ini`）

1. **零全局逻辑追踪 + 单次 Dispatch PreSkin（`cs_preskin_command_list`）**：
   - 在 `d3dx.ini` 开启 `[DX12Gates] descriptor_native_palette_views = 1` 后，引擎关闭全量 SRV/CBV/UAV 逻辑描述符记录，仅在角色蒙皮 Dispatch 时捕获 `t2` 骨骼矩阵调色板（`cs_palette_srv_slot = 2`）并执行一次自定义蒙皮 CS，通过 `cs_preskin_output_resource` 把结果复制到 IA 顶点缓冲，再在 `IASetVertexBuffers` 阶段重定向顶点流。
2. **区分 4 骨骼 LBS（32 B/顶点）与单骨骼刚体（4 B/顶点）权重布局**：
   - `31c1e79c`、`e12e13f8`、`deeb209c` 使用 32 字节 4 骨骼权重布局（[`shaders/generic_lbs_skin_dx12.hlsl`](shaders/generic_lbs_skin_dx12.hlsl)）；
   - `4b55e749`（`cs_hash = 943a90d03368f560`，1,663 顶点 / 6,652 字节）为 **4 字节单骨骼 `uint` 索引布局**，使用带调色板越界钳制保护的 [`shaders/generic_1bone_skin_dx12.hlsl`](shaders/generic_1bone_skin_dx12.hlsl)，避免按 32 字节步长越界读取引发 GPU Page Fault。
3. **录制期缓冲池零分配复用（`compute_full_write = 1`）**：
   - 所有 `SkinnedOut` 输出缓冲声明 `compute_scope = command_list` 与 `compute_full_write = 1`，使运行时直接从录制期缓冲池复用 `DEFAULT` 堆缓冲，消除每帧 `CreateCommittedResource` 内核开销。
4. **兼容 DXR 光追 BLAS 构建（PreSkin 节不加 `handling = skip`）**：
   - DXR `BuildRaytracingAccelerationStructure` 仍读取游戏原始 `nativeU0` 缓冲。保留原生蒙皮执行（仅 ~0.01 ms）可确保切人后 `nativeU0` 始终包含紧致包围盒，避免未初始化垃圾坐标撑爆 BVH 导致光追 GPU 耗时暴涨。
5. **移除无效静态 IA 哨兵**：
   - 清理早期移植遗留的 `hash = deadbeef` 占位节，避免无意义的静态 IA 快照启用。

## 生成素材并编译着色器

1. 下载 St. Megumi 发布的 `eldreda_og_high_heels_recolor_v01.zip` 并解压（原 Mod 采用 CC BY-NC-ND 4.0，本仓库仅提供配置与转换脚本，通过原作者发布页获取原始素材）：[原 Mod 页面](https://gamebanana.com/mods/750792) · [v01 原包下载](https://gamebanana.com/dl/1918667) · [许可证](https://creativecommons.org/licenses/by-nc-nd/4.0/)
2. 运行转换脚本生成并校验 `PortMeshes` 与 `PortTextures`：
   ```powershell
   python prepare_assets.py "D:\Mods\Eldreda OG High Heels & Recolor v01" "D:\Mods\Eldreda DX12 输出"
   ```
3. 使用 Windows SDK `fxc.exe` 编译两个通用蒙皮着色器到 Mod 加载目录（或游戏根目录）：
   ```powershell
   fxc /T cs_5_0 /E main /O3 /Fo generic_lbs_skin_dx12.cso shaders\generic_lbs_skin_dx12.hlsl
   fxc /T cs_5_0 /E main /O3 /Fo generic_1bone_skin_dx12.cso shaders\generic_1bone_skin_dx12.hlsl
   ```
4. 将 `port_v2.ini` 和两个编译好的 CSO 放到素材输出目录。将同目录的基础版 `port.ini` 移出加载范围，只启用一套配置。在 `d3dx.ini` 中启用零全局逻辑追踪并引入 `port_v2.ini`（若未放到 `d3dx.ini` 同目录，请把 `include` 改为相对或绝对路径，或把整个输出目录放进 `Mods/` 由 `include_recursive = Mods` 自动加载）：
   ```ini
   [DX12Gates]
   descriptor_native_palette_views = 1

   [Include]
   include = port_v2.ini
   ```

## 按键一览

| 按键 | 用途 |
| --- | --- |
| `→` | 显示或隐藏披风 |
| `Ctrl + →` | 切换连体衣 |
| `0` | 切换鞋跟 |
| `↑` | 切换头发颜色 |
| `Ctrl + ↑` | 切换 `$hairgloss` 档位（`0/1/2`，配置保留键，当前未绑定材质分支） |
| `Ctrl + 9` | 切换披风颜色 |
| `↓` / `Ctrl + ↓` | 切换衣装颜色／肤色 |
| `Ctrl + 0` | 切换手套颜色 |
| `←` / `Ctrl + ←` | 切换衣装／手套光泽 |
