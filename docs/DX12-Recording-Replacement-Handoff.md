# ProjectBunny DX12 录制期替换架构交接

更新日期 2026 年 12 月 1 日

## 目标与结论

把模型、贴图、着色器、骨骼矩阵、蒙皮及相关计算，改成在目标 Draw／Dispatch 的**命令录制阶段**组织和替换。保留 Mod 的外观、动作和数据依赖，减少无关绘制的额外处理。代表性验收场景是 **3000 个不同对象中只改 10 个**，实机性能目标是**平均帧间隔 50 ms**，对应约 20 FPS，同时报告 P95 和超过 50 ms 的占比。

对能明确定位目标和输入的 Mod，资源可提前准备，录制时直接换绑。日常替换可以关闭全局物理镜像。固定槽规则也可以绕开全量逻辑描述符记录。需要按任意原生槽位或内容 Hash 匹配的规则，仍要保留足够的来源信息。GPU 中间结果能由后续 GPU 命令直接消费时，运行链路无需等待 CPU 回传。

整套方案是迁移方向。本文分别列出已有实现、运行证据和待接入部分。完整模组等效性与持续 50 ms 仍待同场景验证。

## 三条路线及其对应关系

| 环节 | DX11 现有写法 | DX12 旧兼容路线 | DX12 录制期方案 |
| --- | --- | --- | --- |
| 匹配入口 | Draw／Dispatch 前查看当前上下文，按 ShaderOverride、TextureOverride 和 Draw 参数执行已解析的 INI | 支持 IA 和描述符匹配。需要原槽身份时通过逻辑记录解析 | 先用 IB／VB、范围、原始着色器 Hash、pass 或生产者筛选。只让候选命令进入替换 |
| 模型与贴图 | IASetIndexBuffer、IASetVertexBuffers 换几何。PSSetShaderResources 可单槽换贴图。子 Draw 之间继续改绑 | 可换 IA。旧 SRV 路径使用可复制的镜像准备描述符表，并切换与恢复。版本未变时已有缓存路径 | 提前准备 Mod 资源。独立根表可直接切句柄，混在大表里的固定 SRV 可拆成小表。同一批次共用几何和管线，只切变化的绑定 |
| 游戏着色器 | 用原字节码 Hash 选 ShaderFixes，分别替换 VS／PS／CS 等阶段 | 从原管线记录生成替换 PSO。既有直接纹理批次对已绑定替换 PSO 的 Draw 有拒绝条件 | 以实际生效的着色器和兼容根签名生成同一个管线变体，按布局和版本复用。模型、着色器与贴图可以在一条 Draw 上组合 |
| 自定义着色器与蒙皮 | 运行 CustomShader，插入 Draw／Dispatch，再恢复相应状态。蒙皮可读取原生骨骼输入 | 自定义计算已支持部分资源类型。现有 PreSkin 探测读逻辑记录，应用会从物理镜像复制部分原表 | 录制时识别生产者并绑定必要的原生输入和 Mod 输入。自己的 CS 产出新顶点流，后续目标 Draw 直接消费 |
| INI 顺序与恢复 | 条件、赋值、资源引用、Draw、Dispatch 和 post 按语义执行 | 已解析的动作仍可能反复执行。逐 Draw 的状态变化可能重新准备绑定。每行的实际成本不同 | 把固定动作和可确定的依赖提前整理成计划。值或版本变化时重建。蒙皮先于消费它的 Draw，同帧 GPU 依赖保持顺序 |
| 开关和重载 | 按键修改 INI 变量，F10 加载新规则 | F10 已能刷新门控。中途启用记录无法补回遗漏的原生槽 | 发布新的规则和资源代次，下一次采用该代次的录制帧使用。既有资源和 Hash 直接复用，旧代次留到 GPU 用完 |

对照文档见 [DX12 命令列表](../usage/dx12/command-lists.md)、[着色器替换](../usage/dx12/shaders.md) 和 [TextureOverride 与蒙皮](../usage/dx12/texture-overrides.md)。

## 录制时能取得什么

- 资源上传告诉 CPU 数据写进了哪个资源。CreateShaderResourceView 再把该资源和视图参数写入明确的槽。CopyDescriptors 是 CPU 侧即时操作，调用时可观察源槽与目标槽。更新目标槽的视图 ID 即可保留来源。
- SetGraphicsRootDescriptorTable 给出表的基址。根签名可以把固定寄存器定位到堆槽。该句柄没有公开接口可反查资源对象或完整视图参数。应用可以直接在可见堆创建 Mod 视图。游戏发出的原生复制按原语义执行。
- DrawIndexedInstanced 本身是录制入口。目标一旦明确，加载器就能在这条未关闭的列表中换绑、发替换子 Draw、恢复原绑定。两次 Draw 共用原贴图时，只需在目标 Draw 的范围内绑定 Mod 贴图。
- 若两个目标在同一条实例化 Draw，要拆成两次绘制，或让着色器按实例选择。ExecuteIndirect 的内部批次可以由 GPU 生成，录制时只看到参数缓冲和命令签名。逐对象分流要接到参数生产者或 GPU 侧材质逻辑。
- 计算产生的骨骼、表情、顶点和流体状态可直接交给后续 GPU 命令。需要确保资源格式、屏障、Fence 和下游访问正确。如果下一步必须由 CPU 根据本帧 GPU 数值决定，就要分段提交等待，或者把这项判定移到 GPU。

D3D12 接口约束见 [Microsoft 创建描述符堆](https://learn.microsoft.com/en-us/windows/win32/direct3d12/creating-descriptor-heaps) 和 [可见堆作为复制源的限制](https://learn.microsoft.com/windows/win32/api/d3d12/ne-d3d12-d3d12_descriptor_heap_flags)。

## 三次审查与模式划分

| 审查 | 需要保留的结论 | 实施落点 |
| --- | --- | --- |
| 直接绑定、逻辑记录和物理镜像 | 固定槽能绕开搬表。现有兼容路线的两层记录各有用途。模板默认没有启用建堆预留。已有堆无法原地扩容 | 按已知槽或原生身份需求分流。日常直接绑定用原堆的预留槽或已有独立根表。旧镜像单独作为兼容能力 |
| 不透明描述符与 CopyDescriptors | 直接创建可见描述符合法。源和目标的 CPU 调用可以跟踪。GPU 可以消费绑定的数据，无法通过公开 HLSL 还原 CPU 侧资源身份 | 完整模式保存视图来源和版本即可。扁平表可考虑每槽 4～8 字节 ID，完整元数据单存。亚毫秒开销要实测 |
| 只标记当前 Mod 关注对象的反例 | 未关注的 B 覆盖目标旧槽时要失效。延迟首载和 F10 无法补漏记的持久槽。建视图时可能还没有内容 Hash。完整 F8 会查未预知的槽 | 槽身份和资源内容代次分开。写入或复制时传播当时的视图版本。F10 复用先前记录。只对能证明覆盖结果的范围跳过处理 |

**日常模式。** 已知槽直接绑定，保持原生顺序。若规则只描述目标 IB／范围和要绑定的 Mod 资源，就不必逐槽判断游戏写入与 Mod 是否相关。确实要认出原资源的规则才使用来源记录。收窄的追踪仍要处理目标槽被覆盖，即使新值与 Mod 无关。

**F10 与按键。** F10 加载 INI 和匹配规则。小键盘 0 开关狩猎，F8 才是抓帧。已预载的档位切换只更新 CPU 选择并录制新绑定。新文件可由 Mod 自行上传，资源就绪后发布代次。新规则若要识别此前未跟踪的原生槽，要等已知源的复制或重新写入，或者有从早期保存的来源。重新绑定同一表句柄不会补回槽身份。

**抓帧模式。** 可以另做按需抓取，临时创建读回和导出。IB／VB 和着色器狩猎可以独立。若要求随时完整识别从设备创建起写好且长期未重写的槽，完整 F8 必须在此前保留足够的逻辑历史。日常轻量模式缺失的描述符应明确标成未知。

## 仪玄墨形影踪移植所需信息

DX11 完整模组位于 K:\SSMT-Package-master\3Dmigoto\ZZZ\Mods\新建文件夹\仪玄·墨形影踪。5 份 INI 中主 INI 有 433 个 CustomShader 段。整个包实际引用 178 个不同的 HLSL 文件，涉及 CS、VS、PS、GS。主体有 5 组 IB 和 11 个索引范围。包内清点到 220 个 .buf、2 个 .ib 和 58 张 DDS。另有 37 个 DDS 引用在目录中没有对应文件。原来通过 SlotFix 的 unless_null 保留原值的分支要等价保留。外部依赖包括 ZZMI／SlotFix、TTLib 和流体配置。

| 模块 | 等价接入要确认的原生数据 |
| --- | --- |
| 模型和材质 | DX12 的 IB／VB 范围与颜色、深度、阴影对应，材质 pass 的槽位映射。已知身体一段从 DX11 的 95de0d39 映射到 DX12 的 e86cea62，首索引 48399、索引数 15021 |
| 骨骼和形变 | 原版从 vs-t0 取骨骼表，身体还依赖 vs-cb1 的基准转换。用 SO 输出和后续 VB 对应区分角色实例。部分脸部形变从原生 Morph Dispatch 的 cs-cb0 取权重。DX12 移植要找到等价生产者、变换和实例关系 |
| 布料与撕裂 | 蒙皮输出、碰撞网格、区域权重、跨帧状态和鼠标输入。GPU 能直接处理拖拽意图和重置。撕裂 PS 的 t116 遮罩需要和对应材质、深度等阶段一起验证 |
| 流体与透明层 | 场景颜色、深度、相机、表面和原生合成时点。TTLib 的透明层先后顺序影响结果。流体是否排空可以由 GPU 判定，若 CPU 也要停止录制，保留低频状态反馈 |
| 切换与界面 | 按键和档位由 CPU 判定。骨骼、表情、布料和流体的 GPU 中间数据留在 GPU。原主 INI 读取两个拖拽 UI 编号，包内未发现后续替换或模拟消费这两个变量 |

当前测试包 K:\SSMT-Package-master\3Dmigoto\ZZMIDX12\Mods\YixuanDirectTest 已验证一个身体范围的三子 Draw 独立贴图。它从已蒙皮的 VB0／VB3 取样后运行 CubeAttach。完整包接入要以原生骨骼输入和正确的实例对应验证，测试包的拟合方案不能代替这项验收。

原始资料见 [F8 身体绘制计划](../build/dx12-latency-opt/direct-cube-fixture/YixuanDirectTest/F8-DrawPlan.json)、[身体离线蒙皮](../build/dx12-latency-opt/palette-small-table/recorded-body.txt) 和 [原技术报告](../build/artifacts/ProjectBunny%20DX12%20%E5%91%BD%E4%BB%A4%E5%BD%95%E5%88%B6%E6%9B%BF%E6%8D%A2%E6%8A%80%E6%9C%AF%E6%8A%A5%E5%91%8A.pdf)。

## 已验证的状态和性能证据

本次本地同步的 merge 为 f833f845，包含上游 4f94e88b 和本地优化 6fac2d3。缓冲状态检查接入上游新的跟踪实现，取样快路径继续要求源已处于可复制状态。

合并后的 DX12 DLL 和审计程序编译通过。定向验证共 11 项，6 项通过，增强屏障帧抓取 1 项跳过。4 项失败在纯上游 4f94e88b 上也复现，涉及 analyse_options 告警、F10 后继承计算 SRV，以及两项提交纹理布局测试。严格直绑稀疏场景、骨骼输入与重载释放用例通过。 [合并验证](../build/dx12-handoff-sync-20261201/ctest.txt) · [纯上游抓帧与计算验证](../build/dx12-handoff-sync-20261201/upstream-ctest.txt) · [纯上游布局验证](../build/dx12-handoff-sync-20261201/upstream-layouts-ctest.txt)

- PR [#11](https://github.com/StarBobis/ProjectBunny/pull/11) 已把早期 DX12 录制和诊断工作合到上游。后续本地优化提交为 **6fac2d3**，先前已合到本地 main。该改动关闭严格直绑用不到的原生纹理 Hash 追踪，并给已处于 COPY_SOURCE 的顶点缓冲增加复制快路径。源码见 [Hash 门控](../src/DirectX12/Core/HotPath/DX12HotPathState.h) 和 [顶点取样](../src/DirectX12/ModRuntime/DX12DirectDrawSrv.cpp)。
- 6fac2d3 对应的主线编译及 **9 项定向回归通过**。3000 个对象改 10 个的严格直绑用例验证其余 2990 个对象原样录制。部署到 K:\ssmt4_1\resources\DX12 的优化 DLL 有独立部署记录，包含备份和 SHA-256。源码提交与部署 DLL 的编译基线应分别核对。 [定向回归](../build/dx12-recording-hotspot-20261201/mainline-ctest.txt) · [部署记录](../build/dx12-recording-hotspot-20261201/deployment.json)
- 较早不开启执行的样本平均 **56.07 ms**，两层跟踪生效且开启 Mod 执行时平均 **113.97 ms**。窗口分时采集且无前台子样本。更细的一轮里，资源赋值约 **26.05 ms／帧**，分支约 **10.74 ms／帧**，目标槽查询约 **0.25 ms／帧**，镜像复制约 **0.09 ms／帧**。这些计时可能嵌套，不能相加或用来给整帧增量归因。 [门控样本](../build/dx12-latency-opt/stage-gates/live-reload-20261130-012609/summary.json) · [命令明细](../build/dx12-latency-opt/live-20261129-143416-88436/mod-command-breakdown.csv)
- 后续 30 秒前台对比，原版平均 **27.24 ms**、P95 **31.79 ms**，注入加测试 Mod 平均 **43.89 ms**、P95 **51.48 ms**。GPU Wait **13.04 → 25.11 ms**。两组 Present 模式一致，差值包含注入和测试 Mod。提交探针里 UnityGfxDeviceWorker 平均实际占用 **36.32 ms／帧**，短 GPU 追踪中长图形队列空档大多发生在 CPU 到达下一次提交入口之前。 [原版前台](../build/dx12-latency-opt/native-current-steady-20261201-030217-47908/conditions.json) · [注入前台](../build/dx12-latency-opt/injected-recheck-steady-20261201-030803-11292/conditions.json) · [CPU 提交](../build/dx12-latency-opt/wake-20261201-031642-11292.json) · [GPU 空档](../build/dx12-latency-opt/gpu-timeline-20261201-031704-11292/queue-gaps.csv)
- 优化版与旧版同为 Composed Flip 的后台样本平均 **48.21 → 45.83 ms**，P95 **60.60 → 56.64 ms**。另一次后台采样切换了呈现模式，须单列。新版短探针确认原生纹理 Hash 异步读回发布 **0 次**。当前场景顶点复制快路径 **0 次命中**，仍走流输出。一个 50 帧窗口内，顶点取样 **5.61 ms／帧**，创建缓冲 **5.18 ms／帧**。优先处理这个已定位的开销。 [新版后台](../build/dx12-latency-opt/optimized-live-steady-20261201-034035-46724/conditions.json) · [命中计数与耗时](../build/dx12-recording-hotspot-20261201/optimized-live-counter-probe-46724.json)
- 链路归因应沿用对齐但分开的时间口径。2026 年 9 月 18 日的 **4.285 ms／帧** 是历史 CPU Record 桶。2026 年 11 月 29 日的 **16.52 ms** 是两组后台 PresentMon 的 GPU Wait 差值。两组数字不能直接互换。 [历史热点报告](DX12-RemainingHotspots-20260918.md) · [GPU Wait 对比](../build/dx12-latency-opt/native-no-injection-high-steady-20261129-225505-95580/comparison.json)

## 接手顺序与验收

1. **先去掉流输出取样反复分配的成本。** 保留取样时点和结果字节一致。若采用回收池，要同时覆盖命令列表重置、重复提交、GPU 完成、设备切换和资源释放。保持源状态未知时的保守路径。不能仅用帧号推定缓冲不再使用。
2. **打通真实原生蒙皮输入。** 按角色实例建立骨骼表、表情权重、变换、原生计算生产者与后续 Draw 的关联。原派发若还写其他实例数据，要保证其输出仍能生成。验证颜色、深度、阴影和运动向量所需的当前与上一帧数据。
3. **合成替换着色器与直接纹理绑定。** 对实际生效的着色器做反射，创建兼容 PSO。对固定槽独立验证，对动态材质索引明确选取规则。GS、MRT 和流体合成是另一个真实接入点。
4. **按依赖简化命令。** 用加载期计划和版本复用代替无变化的逐 Draw 资源准备。固定贴图和模型规则无需原槽身份。只有需要原生对象匹配的规则才进入来源查询。保留 F10、键位和缺资源时的原有语义。
5. **同场景分层实测。** 前台比较原版、注入无 Mod、测试 Mod、完整移植模组。保持呈现模式、画质、镜头和 HUD／狩猎状态一致。先采常态 PresentMon，再单独启用 MCP CPU／GPU 探针。利用 CPU 线程时间和 GPU 队列时间戳区分录制、提交与 Fence。每轮报告平均、P95、样本数和超目标帧占比。

后续诊断可继续用 diagnose 技能，配合同一场景 PresentMon、MCP 的 submit_wake_trace、GPU 时间线和稀疏 Draw 的 WARP 回归。新实现先测正确性和命中，再量化收益。上游着色器和配置能力一直在更新，接手时按实际源码与 [DX12 兼容性](../usage/dx12/compatibility.md) 核对门控及入口。
