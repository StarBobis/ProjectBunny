# Remielle Race Queen DX12 移植与裙摆物理 CS 深度优化示例

以《绝区零》Windows x64 + DX12（4K + 光追）为验收环境。本目录提供赛车女郎蕾米埃尔（Remielle Race Queen）的完整 DX12 高性能移植配置 [`port_v2.ini`](port_v2.ini)、**18.8× 加速的弹性裙摆骨骼求解器** [`shaders/rq_skirt_dx12_fast.hlsl`](shaders/rq_skirt_dx12_fast.hlsl)、蒙皮着色器 [`shaders/rq_skin_dx12.hlsl`](shaders/rq_skin_dx12.hlsl) 及资源 SHA-256 校验清单 [`资源校验.tsv`](资源校验.tsv)（不含第三方二进制网格与贴图素材）。

## 针对 DX12 的关键 Mod 与着色器优化

1. **弹性裙摆骨骼碰撞求解 CS 提速 18.8×（`4.1 ms -> 0.22 ms`）**：
   - 原版单线程组裙摆物理 CS 在每个骨骼线程内串行遍历 6 个采样点与全部 152 条胶囊体分段，单次 Dispatch GPU 耗时高达 ~4.1 ms。
   - [`shaders/rq_skirt_dx12_fast.hlsl`](shaders/rq_skirt_dx12_fast.hlsl) 保持 `dispatch = 1, 1, 1` 与数学等价结果不变，将 `36 根裙摆骨骼 × 6 个采样点` 展开为 **`216` 线程并行（`[numthreads(36, 6, 1)]`）**，先在 `groupshared` 内存中紧致筛选有效胶囊体并预计算包围球，再用包围球快速剔除 + 160-bit 命中掩码加速第二轮柔化法线迭代，单帧 GPU 耗时降至 **~0.22 ms**。
2. **零全局逻辑追踪 + 单次 Dispatch PreSkin 管线（`descriptor_native_palette_views = 1`）**：
   - 在角色原生蒙皮 Dispatch 时通过 `cs_palette_srv_slot = 2` 直接捕获实时 `t2` 骨骼矩阵（`Resource_RemielleBody_LivePalette` / `Resource_RemielleLegs_LivePalette`）；
   - `CommandList_PreSkin_RemielleLegs` 在同一录制点依次执行 `CustomShader_RemielleSkirt`（生成修正后裙摆骨骼 `Resource_RemielleSkirtBones`）与 `CustomShader_RemielleLegsSkin`（输出蒙皮顶点 `Resource_RemielleLegs_SkinnedOut`），每帧仅计算一次，后续 23 段多材质 `drawindexed` 直接复用已重定向的 IA 顶点缓冲。
3. **录制期计算缓冲池满写复用（`compute_full_write = 1`）**：
   - `Resource_RemielleBody_SkinnedOut`、`Resource_RemielleLegs_SkinnedOut` 与 `Resource_RemielleSkirtBones` 均配置 `compute_scope = command_list` + `compute_full_write = 1`，完全消除每帧临时 `DEFAULT` 堆缓冲分配开销。
4. **DXR 光追加速结构兼容**：
   - `[TextureOverride_PreSkin_RemielleBody]` 与 `[TextureOverride_PreSkin_RemielleLegs]` 不设置 `handling = skip`，保证游戏原生输出缓冲 `nativeU0` 在切人后始终写入有效蒙皮坐标，避免 DXR BLAS 构建读到未初始化大包围盒导致 GPU 负载异常飙升。

## 编译着色器与启用方式

1. 使用 Windows SDK `fxc.exe` 编译裙摆求解 CS 与 LBS 蒙皮 CS：
   ```powershell
   fxc /T cs_5_0 /E main /O3 /Fo RemielleStageMeshes\Skirt\rq_skirt_dx12-test.cso shaders\rq_skirt_dx12_fast.hlsl
   fxc /T cs_5_0 /E main /O3 /Fo RemielleStageMeshes\Skirt\rq_skin_dx12.cso shaders\rq_skin_dx12.hlsl
   ```
2. 将本地持有的原 Mod 网格、贴图及 `rq_skirt_sb19_data.buf` 按 [`资源校验.tsv`](资源校验.tsv) 路径放置于游戏目录 `RemielleStageMeshes/` 下（可逐项核对字节长度与 SHA-256）。
3. 在 `d3dx.ini` 中启用 `descriptor_native_palette_views = 1` 并引入 `port_v2.ini`：
   ```ini
   [DX12Gates]
   descriptor_native_palette_views = 1

   [Include]
   include = port_v2.ini
   ```
4. **热键**：在角色在场时按方向键 `↑`（`VK_UP`）切换翅膀显示/隐藏。

## 双角色同开实机基准（4K + 光追，蕾米埃尔 + 挽昼完整双 Mod）

| 阶段 | 配置 | 同机位帧率 | 中位帧时间 P50 | `d3d12.dll` 渲染线程占比 |
| --- | --- | ---: | ---: | ---: |
| v1 | 全局逻辑追踪 + 0.22 ms 加速裙摆 | ~56–57 FPS | 17.56 ms | 41.7% |
| v2 | `descriptor_native_palette_views = 1` + 单次 PreSkin | ~65–70 FPS | 15.01 ms | 31.9% |
| v3（本分支） | + 16B 用户态来源表 + 无锁 TLS VB 区间直通 + 单比特空槽位图 | **75–76 FPS** | **13.54 ms** | **26.3%** |
