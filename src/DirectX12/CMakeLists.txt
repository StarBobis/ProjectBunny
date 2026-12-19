# ============================================================
# DirectX12 - d3d12.dll proxy and minimal DXGI/Present hook
# ============================================================
find_package(Git QUIET)
set(DX12_VERSION_TAG "" CACHE STRING "Optional DX12 version tag override")
set(DX12_VERSION_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(DX12_VERSION_HEADER "${DX12_VERSION_DIRECTORY}/dx12-version.generated.h")
add_custom_target(dx12_version_header
    COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT_FILE=${DX12_VERSION_HEADER}"
        "-DFALLBACK_VERSION=${PROJECT_VERSION}"
        "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
        "-DVERSION_TAG=${DX12_VERSION_TAG}"
        -P "${CMAKE_SOURCE_DIR}/cmake/GenerateDX11Version.cmake"
    BYPRODUCTS "${DX12_VERSION_HEADER}"
    VERBATIM
)
set_source_files_properties(DirectX12.rc PROPERTIES OBJECT_DEPENDS
    "${DX12_VERSION_HEADER}")

add_library(DirectX12 SHARED
    Runtime/DX12AnalysisOptions.cpp
    # Layered module headers (later layers include earlier ones)
    DX12Core.h
    DX12Hooks.h
    Hooks/DX12DispatchHookFlow.h
    Hooks/DX12IaReplacement.h
    Hooks/DX12DrawHookFlow.h
    Hooks/DX12HookRegistry.h
    Proxy/D3D12ProcessGate.h
    Proxy/D3D12ProxyRuntime.h
    DX12Tracking.h
    Tracking/DX12BindingCollect.h
    Tracking/DX12BindingTrackerQuery.h
    Tracking/DX12CaptureLedger.h
    Tracking/DX12CommandListHookState.h
    Tracking/DX12CommandQueueExecution.h
    Tracking/DX12DescriptorArena.h
    Tracking/DX12SubmittedTextureLayouts.h
    Tracking/DX12SubmittedTextureLayouts.cpp
    Tracking/DX12FrameAnalysisTracking.h
    Tracking/DX12DescriptorHeapShard.h
    Tracking/DX12DescriptorRecords.h
    Tracking/DX12DescriptorSlotArray.h
    Tracking/DX12ResourcePublishedState.h
    Tracking/DX12BufferResolveCache.h
    DX12Runtime.h
    Runtime/DX12DescriptorHeapShadowUtils.h
    Runtime/DX12DeviceHooks.h
    Runtime/DX12ResourceTrackerHooks.h
    Runtime/DX12ExecuteIndirectRuntime.h
    Runtime/DX12FrameAnalysisManifest.h
    Runtime/DX12VmFrameVariablesUtils.h
    Runtime/DX12Overlay.h
    Runtime/DX12Input.h
    Runtime/DX12Mcp.h
    Runtime/DX12Mcp.cpp
    Runtime/DX12McpTrace.cpp
    Runtime/DX12GpuTimeline.cpp
    Runtime/DX12SkinProbe.h
    Runtime/DX12SkinProbe.cpp
    Runtime/DX12McpReadback.h
    Runtime/DX12McpReadback.cpp
    ${CMAKE_SOURCE_DIR}/src/DirectX11/DHash64Gpu.cpp
    Runtime/DX12McpMonitor.cpp
    Runtime/DX12McpMonitor.h
    ModRuntime/DX12McpMod.cpp
    DX12Resources.h
    Resources/DX12ResourceLifetime.h
    Resources/DX12PreSkinBindingCache.h
    Resources/DX12PsoDecisionCache.h
    Resources/DX12ResourceHookRuntime.h
    Resources/DX12RuntimeControl.h
    DX12Presentation.h
    Presentation/DX12WrapperNamespace.h
    Presentation/DXGIHookRuntime.h
    Presentation/DX12WrapperRuntimeUtils.h
    Presentation/DXGIHookState.h
    Presentation/DX12WrapperCore.h
    Presentation/DX12DebugWrappers.h
    Presentation/DX12SwapChainQueues.h
    Presentation/DX12FactoryWrappers.h
    Presentation/DX12CommandWrappers.h
    Presentation/DX12ResourceWrappers.h
    Presentation/DX12PipelineWrappers.h
    Presentation/DX12CommandListWrapper.h
    Presentation/DX12DeviceWrapper.h
    Core/DX12Platform.h
    Core/DX12CoreModels.h
    Core/Models/DX12PsoModels.h
    Core/Models/DX12BindingModels.h
    Core/Models/DX12BindingTrackerModels.h
    Core/DX12Diagnostics.h
    Core/DX12Version.h
    Core/DX12Version.cpp
    Core/Diag/DX12Diag.h
    Core/Diag/DX12CrashReport.h
    Core/Diag/DX12CrashReport.cpp
    Core/Diag/DX12LockOrderChecker.h
    Core/Diag/DX12ProfilingHud.h
    Core/Diag/DX12ProfilingText.h
    Core/DX12RuntimeState.h
    Core/DX12RuntimeState.cpp
    Core/DX12JsonUtils.h
    Core/DX12CommandState.h
    Core/CommandState/DX12IaDecisionState.h
    Core/CommandState/DX12IaHashCaches.h
    Core/CommandState/DX12SimulateContext.h
    Core/CommandState/DX12CommandListRuntime.h
    Core/CommandState/DX12CallerOutputs.h
    Core/CommandState/DX12FrameAnalysisState.h
    Core/DX12HotPath.h
    Core/HotPath/DX12HotPathState.h
    Core/DX12CommandFlow.h
    Core/CommandFlow/DX12CommandListBindingFlow.h
    Core/CommandFlow/DX12HuntListModels.h
    Core/CommandFlow/DX12CommandListStateFlow.h
    Core/DX12ModState.h
    Core/ModState/DX12ModIaReplacement.h
    Core/ModState/DX12PreSkinDispatchOverride.h
    Core/ModState/DX12PreSkinOutputResizeBinding.h
    Core/DX12HashUtils.h
    Core/ModState/DX12PreSkinPlanUtils.h
    Core/ModState/DX12CommandRuntimeSnapshot.h
    Core/ModState/DX12CompiledPlans.h
    Core/ModState/DX12DrawSrvMirrorState.h
    Core/ModState/DX12LoadedResourceState.h
    Core/ModState/DX12ModRuntimeState.h
    Config/DX12Config.h
    Config/DX12ConfigLoader.h
    Config/DX12FrameInput.h
    Config/DX12CpuCommandLists.h
    Config/DX12ConstantsVmUtils.h
    Resources/DX12ResourceDump.h
    Resources/Dump/DX12PsoInputLayoutUtils.h
    Resources/Dump/DX12ResourceCollectQueue.h
    Resources/Dump/DX12ResourceDumpCore.h
    Resources/Dump/DX12ResourceDumpBufferText.h
    Resources/Dump/DX12ResourceDumpDedupedNaming.h
    Resources/Dump/DX12ResourceDumpDds.h
    Resources/Dump/DX12ResourceDumpPolicy.h
    Resources/Dump/DX12ResourceDumpNaming.h
    Resources/Dump/DX12TextureHashUtils.h
    Resources/Dump/DX12ResourceDumpFileWriter.h
    Resources/Dump/DX12ResourceDumpPrepare.h
    Resources/Dump/DX12ResourceDumpGpuCopy.h
    Resources/Dump/DX12ResourceDumpIndexWriter.h
    Resources/Dump/DX12ResourceDump.h
    ModRuntime/DX12ModRuntimeInternal.h
    ModRuntime/DX12PoolResources.h
    ModRuntime/DX12DrawTextureSrvViewUtils.h
    ModRuntime/DX12DdsTextureLoadUtils.h
    ModRuntime/DX12DrawSrvReplacementUtils.h
    ModRuntime/DX12BundleSrvMirror.h
    ModRuntime/DX12CommandListExecutor.h
    ModRuntime/DX12CustomShaderElementState.h
    ModRuntime/DX12TextureOverrideMatching.h
    ModRuntime/DX12ShaderOverrideIaTargetPlanUtils.h

    # Proxy and presentation integration
    Proxy/D3D12Proxy.cpp
    Presentation/DX12WrapperApi.cpp
    Presentation/DXGIHooks.cpp
    Presentation/DX12DeviceWindowHooks.cpp
    Presentation/DX12WaitHooks.cpp
    Presentation/DX12DbgHelpHooks.cpp
    Runtime/DX12SubmitWakeTrace.cpp

    # Tracking and command execution modules
    Tracking/DX12CaptureLedger.cpp
    Tracking/DX12BindingCollectQueue.cpp
    Tracking/DX12BindingTracker.cpp
    Tracking/DX12BindingExport.cpp
    Tracking/DX12ResourceCollectQueue.cpp
    Tracking/DX12ResourceTrackingCore.cpp
    Tracking/DX12ResourceMapCapture.cpp
    Tracking/DX12ResourceTrackerHooks.cpp
    Tracking/DX12ResourceContentHashing.cpp
    Tracking/DX12DescriptorQuery.cpp
    Tracking/DX12AsyncReadback.cpp
    Core/CommandState/DX12CommandListRuntime.cpp
    Core/CommandState/DX12CallerOutputs.cpp
    Core/CommandFlow/DX12CommandListStateCapture.cpp
    Tracking/DX12CommandListHookState.cpp

    # Shader dump & hunt
    ShaderTools/DX12ShaderDump.cpp
    ShaderTools/DX12DxilAssembly.cpp
    ShaderTools/DX12HlslDecompile.h
    ShaderTools/DX12HlslDecompile.cpp
    ShaderTools/DX12ShaderModelParse.h
    ShaderTools/DX12ShaderReflection.h
    ShaderTools/DX12ShaderReflection.cpp
    ShaderTools/DX12ShaderHunt.cpp
    ShaderTools/DX12NativeOverlay.cpp

    # Mod runtime
    ModRuntime/DX12ModRuntimeLoad.cpp
    ModRuntime/DX12PreSkinRuntime.cpp
    ModRuntime/DX12LoadedResources.cpp
    ModRuntime/DX12DrawSrvReplacement.cpp
    ModRuntime/DX12DirectDrawSrv.cpp
    ModRuntime/DX12BundleSrvMirror.cpp
    ModRuntime/DX12TextureOverrideMatching.cpp
    ModRuntime/DX12CommandListExecutor.cpp
    ModRuntime/DX12DispatchConstantBuffer.cpp
    ModRuntime/DX12InheritedComputeViews.cpp
    ModRuntime/DX12ComputeSamplers.cpp
    ModRuntime/DX12DdsLayout.cpp
    ModRuntime/DX12DispatchConstantBuffer.h
    ModRuntime/DX12ComputeDescriptorTables.h
    ModRuntime/DX12NullGraphicsSrv.cpp
    ModRuntime/DX12CapturedTexture.cpp
    ModRuntime/DX12GraphicsTextureCopy.cpp
    ModRuntime/DX12DHashGpu.h
    ModRuntime/DX12DHashGpu.cpp
    ModRuntime/DX12CustomCompute.cpp
    ModRuntime/DX12KeyCommandLists.cpp
    ModRuntime/DX12Presets.h
    ModRuntime/DX12Presets.cpp
    ModRuntime/DX12DispatchCommandLists.cpp
    ModRuntime/DX12PresentCommandLists.cpp
    ModRuntime/DX12ClearCommandLists.h
    ModRuntime/DX12ClearCommandLists.cpp
    Core/Models/DX12PipelineStream.h
    Core/Models/DX12PipelineLifetime.h
    ModRuntime/DX12PipelineLifetime.cpp
    ModRuntime/DX12PipelineStream.cpp
    ModRuntime/DX12DerivedRootSignature.h
    ModRuntime/DX12DerivedRootSignature.cpp
    ModRuntime/DX12ShaderOverrideRuntime.cpp
    ModRuntime/DX12ShaderFixFiles.cpp
    ModRuntime/DX12ShaderFixPipeline.cpp
    ModRuntime/DX12ShaderRegexCache.cpp
    ModRuntime/DX12ShaderRegexMatch.cpp
    ${CMAKE_SOURCE_DIR}/src/common/ShaderRegexMatch.cpp
    ${CMAKE_SOURCE_DIR}/src/common/ShaderRegexAssembly.cpp
    ${CMAKE_SOURCE_DIR}/src/D3D_Shaders/Assembler.cpp
    ${CMAKE_SOURCE_DIR}/src/D3D_Shaders/SignatureParser.cpp
    ${CMAKE_SOURCE_DIR}/src/HLSLDecompiler/DecompileHLSL.cpp

    # 3Dmigoto config/runtime model used only by DX12
    ${CMAKE_SOURCE_DIR}/src/common/ini_parser_lite.cpp
    ${CMAKE_SOURCE_DIR}/src/common/ExpressionFunctions.cpp
    ${CMAKE_SOURCE_DIR}/src/common/FrameRate.cpp

    DirectX12.rc
)

add_dependencies(DirectX12 dx12_version_header)

target_include_directories(DirectX12 PRIVATE
    ${DX12_VERSION_DIRECTORY}
    ${CMAKE_CURRENT_SOURCE_DIR}
    # Config and ModRuntime headers include each other by bare name
    # (DX12ModRuntimeInternal.h -> DX12ConstantsVmUtils.h -> DX12Config.h), so
    # both directories are on the search path rather than spelled out per
    # include.
    ${CMAKE_CURRENT_SOURCE_DIR}/Config
    ${CMAKE_CURRENT_SOURCE_DIR}/ModRuntime
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/common
    ${CMAKE_SOURCE_DIR}/src/HLSLDecompiler
    ${CMAKE_SOURCE_DIR}/src/BinaryDecompiler
    ${CMAKE_SOURCE_DIR}/src/BinaryDecompiler/include
    ${CMAKE_SOURCE_DIR}/3rdparty
    ${CMAKE_SOURCE_DIR}/3rdparty/crc32c-hw-1.0.5/include
)

set_source_files_properties(ModRuntime/DX12DdsLayout.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/3rdparty/DirectXTK/Inc")

target_link_libraries(DirectX12 PRIVATE
    BinaryDecompiler
    DirectXTex
    Nektra::NktHookLib
    minhook
    pcre2-8-static
    crc32c
    dxgi.lib
    d3dcompiler.lib
    bcrypt.lib
    windowscodecs.lib
    ole32.lib
    XINPUT9_1_0.lib
    User32.lib
    Advapi32.lib
    Gdi32.lib
    comctl32.lib
    Dwmapi.lib
    Shlwapi.lib
    dbghelp.lib
)

target_compile_features(DirectX12 PRIVATE cxx_std_20)

target_sources(DirectX12 PRIVATE
    d3d12Wrapper.def
)

set_target_properties(DirectX12 PROPERTIES
    OUTPUT_NAME "d3d12"
)

# Optional: build a Release binary with the unified diagnostics compiled in
# (Core/Diag/DX12Diag.h: async logger + per-thread bucket profiler, frame
# summaries on a writer thread). Usage: cmake -DDX12_RELEASE_TIMING=ON ...
option(DX12_RELEASE_TIMING "Enable DX12 timing diagnostics in non-Debug builds" OFF)

target_compile_definitions(DirectX12 PRIVATE
    UNICODE
    _UNICODE
    _USRDLL
    MIGOTO_DX=12
    DX12_VERSION_GENERATED=1
)

if(DX12_RELEASE_TIMING)
    target_compile_definitions(DirectX12 PRIVATE
        DX12_RELEASE_TIMING
    )
endif()

set_target_msvc_options(DirectX12)
set_target_common_definitions(DirectX12)

if(MSVC)
    # The ModRuntime implementation units are heavy; Debug symbols exceed the
    # default COFF section limit without this MSVC switch.
    target_compile_options(DirectX12 PRIVATE /bigobj)

    # Package global data and discard unreferenced COMDATs in optimized builds.
    # These complement /Gy + /OPT:REF already supplied by CompilerOptions.cmake.
    target_compile_options(DirectX12 PRIVATE
        $<$<CONFIG:Release>:/Gw>
        $<$<CONFIG:Release>:/Zc:inline>
    )
endif()

# F-201b: the shader-model container parser is pure C++ (no D3D12 device), so
# its audit binary builds and runs without the proxy.  Opt-in until DX12 grows
# a full audit harness; see the usage line in tests/shader_model_bounds_audit.cpp.
option(DX12_AUDIT_TESTS "Build the DX12 audit test executables" OFF)

if(BUILD_TESTING AND DX12_AUDIT_TESTS)
    add_executable(dx12_mcp_live tests/mcp_live.cpp)
    target_compile_features(dx12_mcp_live PRIVATE cxx_std_20)
    target_link_libraries(dx12_mcp_live PRIVATE dxgi.lib d3dcompiler.lib user32.lib)
    set_target_msvc_options(dx12_mcp_live)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME dx12_analysis_options_capture
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx12-mcp.py" --analysis-options-only
            --dll $<TARGET_FILE:DirectX12> --workload $<TARGET_FILE:dx12_mcp_live>)
        set_tests_properties(dx12_analysis_options_capture PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
        if(DX12_RELEASE_TIMING)
            add_test(NAME dx12_mcp_live
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx12-mcp.py"
                --dll $<TARGET_FILE:DirectX12> --workload $<TARGET_FILE:dx12_mcp_live>)
            # The full suite runs multiple frame captures and reloads through the proxy.
            set_tests_properties(dx12_mcp_live PROPERTIES RUN_SERIAL TRUE TIMEOUT 300)
            add_test(NAME dx12_stage_gates
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx12-stage-gates.py"
                --dll $<TARGET_FILE:DirectX12> --workload $<TARGET_FILE:dx12_mcp_live>)
            set_tests_properties(dx12_stage_gates PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
            add_test(NAME dx12_enhanced_frame_rtv
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx12-mcp.py"
                --dll $<TARGET_FILE:DirectX12> --workload $<TARGET_FILE:dx12_mcp_live> --enhanced-frame-rtv-only)
            set_tests_properties(dx12_enhanced_frame_rtv PROPERTIES RUN_SERIAL TRUE TIMEOUT 60 SKIP_RETURN_CODE 77)
        endif()
    endif()

    add_executable(dx12_submitted_texture_layouts tests/submitted_texture_layouts.cpp Tracking/DX12SubmittedTextureLayouts.cpp)
    target_compile_features(dx12_submitted_texture_layouts PRIVATE cxx_std_20)
    target_compile_definitions(dx12_submitted_texture_layouts PRIVATE PROJECTBUNNY_DX12_AUDIT)
    target_link_libraries(dx12_submitted_texture_layouts PRIVATE dxgi.lib d3d12.lib)
    set_target_msvc_options(dx12_submitted_texture_layouts)
    set_target_properties(dx12_submitted_texture_layouts PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/audit")
    add_test(NAME dx12_submitted_texture_layouts COMMAND dx12_submitted_texture_layouts)
    add_test(NAME dx12_preexisting_texture_queue COMMAND dx12_submitted_texture_layouts --preexisting-queue)
    add_test(NAME dx12_texture_handoff_timeout COMMAND dx12_submitted_texture_layouts --handoff-timeout)
    set_tests_properties(dx12_submitted_texture_layouts dx12_preexisting_texture_queue dx12_texture_handoff_timeout PROPERTIES TIMEOUT 60)

    add_executable(dx12_shader_model_audit tests/shader_model_bounds_audit.cpp)
    target_include_directories(dx12_shader_model_audit PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ShaderTools
    )
    target_compile_features(dx12_shader_model_audit PRIVATE cxx_std_20)
    set_target_msvc_options(dx12_shader_model_audit)
    set_target_common_definitions(dx12_shader_model_audit)
    add_test(NAME dx12_shader_model_audit
        COMMAND dx12_shader_model_audit --audit-item F-201b)
    set_tests_properties(dx12_shader_model_audit PROPERTIES TIMEOUT 60)

    # Exercise the same wrapper, queues, worker and caches against WARP. Keep
    # the executable away from the proxy DLL so it loads the system runtime.
    get_target_property(dx12_sources DirectX12 SOURCES)
    list(FILTER dx12_sources EXCLUDE REGEX "(Proxy/D3D12Proxy\\.cpp|d3d12Wrapper\\.def|DirectX12\\.rc)$")
    add_executable(dx12_runtime_audit tests/runtime_audit.cpp tests/parity_tests.cpp tests/parity_tests_g.cpp tests/parity_tests_h.cpp tests/parity_tests_h6.cpp tests/parity_tests_h7.cpp ${dx12_sources})
    add_dependencies(dx12_runtime_audit dx12_version_header)
    target_include_directories(dx12_runtime_audit PRIVATE
        $<TARGET_PROPERTY:DirectX12,INCLUDE_DIRECTORIES>)
    target_link_libraries(dx12_runtime_audit PRIVATE
        $<TARGET_PROPERTY:DirectX12,LINK_LIBRARIES> d3d12.lib)
    target_compile_definitions(dx12_runtime_audit PRIVATE MIGOTO_DX=12 PROJECTBUNNY_DX12_AUDIT DX12_VERSION_GENERATED=1)
    target_compile_features(dx12_runtime_audit PRIVATE cxx_std_20)
    set_target_msvc_options(dx12_runtime_audit)
    set_target_common_definitions(dx12_runtime_audit)
    target_compile_options(dx12_runtime_audit PRIVATE /bigobj)
    set_target_properties(dx12_runtime_audit PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/audit"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_BINARY_DIR}/audit"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_CURRENT_BINARY_DIR}/audit")
    # The swap-chain audit compiles real SM6 graphics elements with the shipped DXC pair.
    add_custom_command(TARGET dx12_runtime_audit POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/third_party/dxc/dxcompiler.dll"
            "${PROJECT_SOURCE_DIR}/third_party/dxc/dxil.dll" "$<TARGET_FILE_DIR:dx12_runtime_audit>"
        VERBATIM)
    add_test(NAME dx12_json_fields COMMAND dx12_runtime_audit --json-fields)
    add_test(NAME dx12_runtime_audit COMMAND dx12_runtime_audit)
    add_test(NAME dx12_game_graphics_shaders COMMAND dx12_runtime_audit --game-graphics-shaders)
    add_test(NAME dx12_static_draw_abort COMMAND dx12_runtime_audit --static-draw-abort)
    add_test(NAME dx12_graphics_preset_signals COMMAND dx12_runtime_audit --graphics-preset-signals)
    add_test(NAME dx12_random_expression COMMAND dx12_runtime_audit --random-expression)
    add_test(NAME dx12_recording_conditions COMMAND dx12_runtime_audit --recording-conditions)
    add_test(NAME dx12_gpu_timeline_reload COMMAND dx12_runtime_audit --gpu-timeline-reload)
    add_test(NAME dx12_present_command_lists COMMAND dx12_runtime_audit --present-command-lists)
    add_test(NAME dx12_gpu_draw_arguments COMMAND dx12_runtime_audit --gpu-draw-arguments)
    add_test(NAME dx12_gpu_indexed_draw_arguments COMMAND dx12_runtime_audit --gpu-indexed-draw-arguments)
    add_test(NAME dx12_gpu_index_gate COMMAND dx12_runtime_audit --gpu-index-gate)
    add_test(NAME dx12_gpu_index_gate_typed COMMAND dx12_runtime_audit --gpu-index-gate-typed)
    add_test(NAME dx12_legacy_barrier_resources COMMAND dx12_runtime_audit --legacy-barrier-resources)
    add_test(NAME dx12_direct_srv_slot_lifetime COMMAND dx12_runtime_audit --direct-srv-slot-lifetime)
    add_test(NAME dx12_early_configuration COMMAND dx12_runtime_audit --early-config)
    add_test(NAME dx12_declared_mod_buffer_arrays COMMAND dx12_runtime_audit --declared-mod-buffer-arrays)
    add_test(NAME dx12_named_compute_buffer_views COMMAND dx12_runtime_audit --named-compute-buffer-views)
    add_test(NAME dx12_custom_compute_commands COMMAND dx12_runtime_audit --custom-compute-commands)
    add_test(NAME dx12_texture_dimensions COMMAND dx12_runtime_audit --texture-dimensions)
    add_test(NAME dx12_bound_srv_formats COMMAND dx12_runtime_audit --bound-srv-formats)
    add_test(NAME dx12_named_texture_copies COMMAND dx12_runtime_audit --named-texture-copies)
    set_tests_properties(dx12_named_texture_copies PROPERTIES TIMEOUT 60)
    add_test(NAME dx12_ordered_graphics_srv COMMAND dx12_runtime_audit --ordered-graphics-srv)
    add_test(NAME dx12_graphics_stream COMMAND dx12_runtime_audit --graphics-stream)
    add_test(NAME dx12_library_graphics_stream COMMAND dx12_runtime_audit --library-graphics-stream)
    add_test(NAME dx12_sparse_draw_scene COMMAND dx12_runtime_audit --sparse-draw-scene)
    add_test(NAME dx12_preskin_reload_retirement COMMAND dx12_runtime_audit --preskin-reload-retirement)
    add_test(NAME dx12_physical_descriptor_shadow COMMAND dx12_runtime_audit --physical-descriptor-shadow)
    add_test(NAME dx12_logical_views_without_cbv COMMAND dx12_runtime_audit --logical-without-cbv)
    add_test(NAME dx12_native_palette_views COMMAND dx12_runtime_audit --native-palette-views)
    add_test(NAME dx12_hunting_descriptor_current COMMAND dx12_runtime_audit --hunting-descriptors)
    add_test(NAME dx12_hunting_focus COMMAND dx12_runtime_audit --hunting-ia-navigation)
    add_test(NAME dx12_shader_regex_runtime COMMAND dx12_runtime_audit --shader-regex-runtime)
    add_test(NAME dx12_dxbc_listing_options COMMAND dx12_runtime_audit --dxbc-listing-options)
    set_tests_properties(dx12_dxbc_listing_options PROPERTIES TIMEOUT 60)
    add_test(NAME dx12_dxil_shader_regex COMMAND dx12_runtime_audit --dxil-shader-regex)
    add_test(NAME dx12_dxil_patch_cache COMMAND ${CMAKE_COMMAND}
        "-DAUDIT=$<TARGET_FILE:dx12_runtime_audit>" -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/dxil_patch_cache.cmake")
    add_test(NAME dx12_native_palette_uploads COMMAND dx12_runtime_audit --native-palette-uploads)
    add_test(NAME dx12_gpu_native_palette_uploads COMMAND dx12_runtime_audit --gpu-native-palette-uploads)
    add_test(NAME dx12_pipeline_lifetime COMMAND dx12_runtime_audit --pipeline-lifetime)
    add_test(NAME dx12_cached_compute_pipeline COMMAND dx12_runtime_audit --cached-compute-pipeline)
    add_test(NAME dx12_async_barrier_collect COMMAND dx12_runtime_audit --async-barrier-collect)
    add_test(NAME dx12_skin_probe COMMAND dx12_runtime_audit --skin-probe)
    add_test(NAME dx12_persistent_rw_texture COMMAND dx12_runtime_audit --persistent-rw-texture)
    add_test(NAME dx12_clear_builtin_overlay COMMAND dx12_runtime_audit --clear-builtin-overlay)
    add_test(NAME dx12_post_restore_and_abort COMMAND dx12_runtime_audit --post-restore-and-abort)
    add_test(NAME dx12_stages_dynamic_slots_ranges COMMAND dx12_runtime_audit --stages-dynamic-slots-ranges)
    add_test(NAME dx12_copy_options_region_resource COMMAND dx12_runtime_audit --copy-options-region-resource)
    add_test(NAME dx12_clear_and_gpu_store COMMAND dx12_runtime_audit --clear-and-gpu-store)
    add_test(NAME dx12_general_pools COMMAND dx12_runtime_audit --general-pools)
    add_test(NAME dx12_identity_getters_reflection_hashes COMMAND dx12_runtime_audit --identity-getters-reflection-hashes)
	add_test(NAME dx12_dhash_filters_snapshots COMMAND dx12_runtime_audit --dhash-filters-snapshots)
	add_test(NAME dx12_texture_override_creation_fuzzy COMMAND dx12_runtime_audit --texture-override-creation-fuzzy)
	add_test(NAME dx12_shaderfixes_dxil_decompile_decls COMMAND dx12_runtime_audit --shaderfixes-dxil-decompile-decls)
	add_test(NAME dx12_customshader_indirect_parity COMMAND dx12_runtime_audit --customshader-indirect-parity)
	add_test(NAME dx12_hunting_full_parity COMMAND dx12_runtime_audit --hunting-full-parity)
	add_test(NAME dx12_frame_analysis_full_parity COMMAND dx12_runtime_audit --frame-analysis-full-parity)
	add_test(NAME dx12_d3d11on12_interop COMMAND dx12_runtime_audit --d3d11on12-interop)
	add_test(NAME dx12_device_controls_parity COMMAND dx12_runtime_audit --device-controls-parity)
	add_test(NAME dx12_shader_override_rendering_parity COMMAND dx12_runtime_audit --shader-override-rendering-parity)
	add_test(NAME dx12_customshader_remaining_parity COMMAND dx12_runtime_audit --customshader-remaining-parity)
	add_test(NAME dx12_h1_expressions_parity COMMAND dx12_runtime_audit --h1-expressions-parity)
	add_test(NAME dx12_h2_commandlist_drawauto_parity COMMAND dx12_runtime_audit --h2-commandlist-drawauto-parity)
	add_test(NAME dx12_h3_pools_resources_parity COMMAND dx12_runtime_audit --h3-pools-resources-parity)
	add_test(NAME dx12_h4_rendering_tracking_parity COMMAND dx12_runtime_audit --h4-rendering-tracking-parity)
	add_test(NAME dx12_h5a_shaders_analysis_hunting_parity COMMAND dx12_runtime_audit --h5a-shaders-analysis-hunting-parity)
	add_test(NAME dx12_h5b_runtime_overlay_mcp_parity COMMAND dx12_runtime_audit --h5b-runtime-overlay-mcp-parity)
	add_test(NAME dx12_h6a_core_vm_lock_parity COMMAND dx12_runtime_audit --h6a-core-vm-lock-parity)
	add_test(NAME dx12_h6b_contexts_outputs_store_parity COMMAND dx12_runtime_audit --h6b-contexts-outputs-store-parity)
	add_test(NAME dx12_h6c_resources_hashing_tracking_parity COMMAND dx12_runtime_audit --h6c-resources-hashing-tracking-parity)
	add_test(NAME dx12_h6d_shaders_customshader_parity COMMAND dx12_runtime_audit --h6d-shaders-customshader-parity)
	add_test(NAME dx12_h6e_device_loader_ini_parity COMMAND dx12_runtime_audit --h6e-device-loader-ini-parity)
	add_test(NAME dx12_h6f_hunting_fa_overlay_mcp_parity COMMAND dx12_runtime_audit --h6f-hunting-fa-overlay-mcp-parity)
	add_test(NAME dx12_h7_01_compiled_abort COMMAND dx12_runtime_audit --h7-01-compiled-abort)
	add_test(NAME dx12_h7_02_compiled_unless_null COMMAND dx12_runtime_audit --h7-02-compiled-unless-null)
    set_tests_properties(dx12_runtime_audit dx12_game_graphics_shaders dx12_static_draw_abort dx12_graphics_preset_signals dx12_gpu_timeline_reload dx12_present_command_lists dx12_gpu_draw_arguments dx12_gpu_indexed_draw_arguments dx12_early_configuration dx12_declared_mod_buffer_arrays
        dx12_gpu_index_gate dx12_gpu_index_gate_typed dx12_legacy_barrier_resources dx12_direct_srv_slot_lifetime
        dx12_named_compute_buffer_views dx12_custom_compute_commands dx12_bound_srv_formats dx12_physical_descriptor_shadow
        dx12_logical_views_without_cbv
        dx12_hunting_descriptor_current dx12_hunting_focus dx12_shader_regex_runtime
        dx12_native_palette_uploads dx12_gpu_native_palette_uploads dx12_cached_compute_pipeline dx12_async_barrier_collect
        dx12_skin_probe dx12_persistent_rw_texture dx12_clear_builtin_overlay dx12_post_restore_and_abort dx12_stages_dynamic_slots_ranges dx12_copy_options_region_resource dx12_clear_and_gpu_store dx12_general_pools dx12_identity_getters_reflection_hashes dx12_dhash_filters_snapshots dx12_texture_override_creation_fuzzy dx12_shaderfixes_dxil_decompile_decls dx12_customshader_indirect_parity dx12_hunting_full_parity dx12_frame_analysis_full_parity dx12_d3d11on12_interop dx12_device_controls_parity dx12_shader_override_rendering_parity dx12_customshader_remaining_parity dx12_h1_expressions_parity dx12_h2_commandlist_drawauto_parity dx12_h3_pools_resources_parity dx12_h4_rendering_tracking_parity dx12_h5a_shaders_analysis_hunting_parity dx12_h5b_runtime_overlay_mcp_parity dx12_h6a_core_vm_lock_parity dx12_h6b_contexts_outputs_store_parity dx12_h6c_resources_hashing_tracking_parity dx12_h6d_shaders_customshader_parity dx12_h6e_device_loader_ini_parity dx12_h6f_hunting_fa_overlay_mcp_parity
        dx12_sparse_draw_scene dx12_graphics_stream dx12_library_graphics_stream dx12_pipeline_lifetime PROPERTIES TIMEOUT 60)
endif()
