# ============================================================
# DirectX11 — 主模块 d3d11.dll (DirectX 11 API Hook)
# ============================================================
find_package(Git QUIET)
set(DX11_VERSION_TAG "" CACHE STRING "Optional DX11 version tag override")
set(DX11_VERSION_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(DX11_VERSION_HEADER "${DX11_VERSION_DIRECTORY}/dx11-version.generated.h")
add_custom_target(dx11_version_header
    COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT_FILE=${DX11_VERSION_HEADER}"
        "-DFALLBACK_VERSION=${PROJECT_VERSION}"
        "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
        "-DVERSION_TAG=${DX11_VERSION_TAG}"
        "-DRELEASE_MACRO=DX11_VERSION_IS_RELEASE"
        -P "${CMAKE_SOURCE_DIR}/cmake/GenerateMigotoVersion.cmake"
    BYPRODUCTS "${DX11_VERSION_HEADER}"
    VERBATIM
)
set_source_files_properties(DirectX11.rc PROPERTIES OBJECT_DEPENDS
    "${DX11_VERSION_HEADER};${CMAKE_SOURCE_DIR}/resources/fonts/couriersmall.spritefont")

add_library(DirectX11 SHARED
    # DirectX11 自身源文件
    CommandList.cpp
    BindHazards.cpp
    SlotCache.cpp
    CrashDiagnostics.cpp
    CrashDiagnostics.h
    cursor.cpp
    User32Hooks.cpp
    ${CMAKE_SOURCE_DIR}/3rdparty/ReShade/hook.cpp
    ${CMAKE_SOURCE_DIR}/3rdparty/ReShade/dll_log.cpp
    D3D11Wrapper.cpp
    DX11Version.cpp
    DX11Version.h
    DX11ResourceIds.h
    DLLMainHook.cpp
    FrameAnalysis.cpp
    FrameAnalysisDDS.cpp
    FrameAnalysisTiming.h
    FrameTiming.cpp
    FrameTiming.h
    PngColorSpace.cpp
    PngColorSpace.h
    HackerContext.cpp
    TextureUploadTracking.cpp
    TextureUploadTracking.h
    HackerDevice.cpp
    ShaderHeader.h
    HackerDXGI.cpp
    HackerInputLayout.cpp
    HookAddresses.c
    HookedContext.cpp
    HookedDevice.cpp
    HookedDXGI.cpp
    Hunting.cpp
    IniHandler.cpp
    InitializationGate.h
    D3D11Initialization.h
    D3D11DebugInfo.h
    input.cpp
    lock.cpp
    Logging.cpp
    Logging.h
    McpAgent.cpp
    McpAgent.h
    McpApmiProducer.cpp
    McpApmiProducer.h
    McpProvenance.cpp
    McpProvenance.h
    McpDiagnostics.cpp
    McpDiagnostics.h
    Overlay.cpp
    OverlayText.cpp
    OverlayText.h
    Override.cpp
    profiling.cpp
    ResourceHash.cpp
    TextureMatch.cpp
    TextureMatch.h
    ShaderRegex.cpp
    ShaderBindings.cpp
    ShaderBindings.h
    SSMTBridge.cpp
    SSMTBridge.h
    d3d11TokenizedProgramFormat.hpp

    # 从外部项目编译的源文件 (直接包含编译)
    ${CMAKE_SOURCE_DIR}/src/common/DHash64Gpu.cpp
    ${CMAKE_SOURCE_DIR}/src/common/DHash64Gpu.h
    ${CMAKE_SOURCE_DIR}/src/common/SSMTOverlayText.cpp
    ${CMAKE_SOURCE_DIR}/src/common/SSMTOverlayText.h
    ${CMAKE_SOURCE_DIR}/src/common/iid.cpp
    ${CMAKE_SOURCE_DIR}/src/common/ini_parser_lite.cpp
    ${CMAKE_SOURCE_DIR}/src/common/ExpressionFunctions.cpp
    ${CMAKE_SOURCE_DIR}/src/common/FrameRate.cpp
    ${CMAKE_SOURCE_DIR}/src/common/util.cpp
    ${CMAKE_SOURCE_DIR}/src/common/ShaderRegexMatch.cpp
    ${CMAKE_SOURCE_DIR}/src/common/ShaderRegexAssembly.cpp
    ${CMAKE_SOURCE_DIR}/src/common/SSMTPersistentSettings.cpp
    ${CMAKE_SOURCE_DIR}/src/common/SSMTPersistentSettings.h
    ${CMAKE_SOURCE_DIR}/src/D3D_Shaders/Assembler.cpp
    ${CMAKE_SOURCE_DIR}/src/D3D_Shaders/SignatureParser.cpp
    ${CMAKE_SOURCE_DIR}/src/HLSLDecompiler/DecompileHLSL.cpp

    # 资源文件
    DirectX11.rc
)

add_dependencies(DirectX11 dx11_version_header)
add_executable(dx11_crash_diagnostics_host EXCLUDE_FROM_ALL tests/crash_diagnostics_host.cpp CrashDiagnostics.cpp)
target_include_directories(dx11_crash_diagnostics_host PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src/common
)
target_compile_features(dx11_crash_diagnostics_host PRIVATE cxx_std_20)
target_link_libraries(dx11_crash_diagnostics_host PRIVATE Dbghelp.lib)
set_target_msvc_options(dx11_crash_diagnostics_host)
if(MSVC)
    target_compile_options(DirectX11 PRIVATE /Zi)
endif()
target_include_directories(DirectX11 PRIVATE
    ${DX11_VERSION_DIRECTORY}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src                              # 跨项目引用: BinaryDecompiler/, HLSLDecompiler/, D3D_Shaders/
    ${CMAKE_SOURCE_DIR}/src/common                        # log.h, util.h, util_min.h, shader.h, version.h
    ${CMAKE_SOURCE_DIR}/src/HLSLDecompiler                 # DecompileHLSL.h
    ${CMAKE_SOURCE_DIR}/src/BinaryDecompiler
    ${CMAKE_SOURCE_DIR}/src/BinaryDecompiler/include
    ${CMAKE_SOURCE_DIR}/3rdparty                           # Nektra/NktHookLib.h
    ${CMAKE_SOURCE_DIR}/3rdparty/DirectXTK/Inc             # SpriteBatch.h, DDSTextureLoader.h, etc.
    ${CMAKE_SOURCE_DIR}/3rdparty/crc32c-hw-1.0.5/include   # crc32c.h
)

target_link_libraries(DirectX11 PRIVATE
    BinaryDecompiler
    DirectXTK
    DirectXTex
    minhook
    pcre2-8-static
    Nektra::NktHookLib
    crc32c
    XINPUT9_1_0.lib
    d3dcompiler.lib
    DXGI.lib
    Shlwapi.lib
    Dbghelp.lib
    Advapi32.lib
    bcrypt.lib
)

target_compile_features(DirectX11 PRIVATE cxx_std_20)

# 模块定义文件 — CMake 3.4+ 自动处理 .def 文件
target_sources(DirectX11 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/d3d11Wrapper.def
)

# ForceSymbolReferences: 强制链接特定符号
target_link_options(DirectX11 PRIVATE
    $<$<EQUAL:${CMAKE_SIZEOF_VOID_P},4>:/INCLUDE:_CreateDXGIFactory@8>
    $<$<EQUAL:${CMAKE_SIZEOF_VOID_P},8>:/INCLUDE:CreateDXGIFactory>
)

set_target_properties(DirectX11 PROPERTIES
    OUTPUT_NAME "d3d11"
)

# 预处理器定义
target_compile_definitions(DirectX11 PRIVATE
    NOMINMAX
    UNICODE
    _UNICODE
    CRC32C_STATIC=1
    PCRE2_STATIC
    PCRE2_CODE_UNIT_WIDTH=8
    MIGOTO_DX=11
    DX11_VERSION_GENERATED=1
    _USRDLL
    $<$<CONFIG:Debug>:_DEBUG_LAYER=1>
)

# Hook registration relies on distinct wrapper and export addresses.
set_target_msvc_options(DirectX11 PRESERVE_FUNCTION_ADDRESSES)
set_target_common_definitions(DirectX11)
if(MSVC)
    # F-113 AV diagnostics: map file for RVA -> function lookup.
    target_link_options(DirectX11 PRIVATE /MAP)
endif()

if(BUILD_TESTING)
    option(DX11_AUDIT_ASAN_LOCKS "Instrument lock cleanup in the regression host with AddressSanitizer" OFF)
    option(DX11_AUDIT_ASAN_DECOMPILER "Instrument the decompiler bounds regression with AddressSanitizer" OFF)
    configure_file(tests/data/wic.png wic-regression.png COPYONLY)
    # Exercise the real parser/globals/resource lifecycle without exporting test
    # hooks from d3d11.dll or replacing production dependencies with mocks.
    get_target_property(DX11_REGRESSION_SOURCES DirectX11 SOURCES)
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "\\.def$")
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)DLLMainHook\\.cpp$")
    list(APPEND DX11_REGRESSION_SOURCES tests/dllmain_hook_audit_regression.cpp)
    set_source_files_properties(tests/dllmain_hook_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/DLLMainHook.cpp")
    string(REPLACE "${CMAKE_SOURCE_DIR}/src/D3D_Shaders/Assembler.cpp" "tests/assembler_audit_regression.cpp"
        DX11_REGRESSION_SOURCES "${DX11_REGRESSION_SOURCES}")
    set_source_files_properties(tests/assembler_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/D3D_Shaders/Assembler.cpp")
    string(REPLACE "${CMAKE_SOURCE_DIR}/src/D3D_Shaders/SignatureParser.cpp" "tests/signature_audit_regression.cpp"
        DX11_REGRESSION_SOURCES "${DX11_REGRESSION_SOURCES}")
    set_source_files_properties(tests/signature_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/D3D_Shaders/SignatureParser.cpp")
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)Hunting\\.cpp$")
    list(APPEND DX11_REGRESSION_SOURCES tests/hunting_audit_regression.cpp)
    set_source_files_properties(tests/hunting_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Hunting.cpp")
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)IniHandler\\.cpp$")
    list(APPEND DX11_REGRESSION_SOURCES tests/ini_audit_regression.cpp)
    set_source_files_properties(tests/ini_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/IniHandler.cpp")
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)FrameAnalysis\\.cpp$")
    list(APPEND DX11_REGRESSION_SOURCES tests/frame_analysis_audit_regression.cpp)
    set_source_files_properties(tests/frame_analysis_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/FrameAnalysis.cpp")
    string(REPLACE "${CMAKE_SOURCE_DIR}/src/HLSLDecompiler/DecompileHLSL.cpp" "tests/hlsl_decompiler_audit_regression.cpp"
        DX11_REGRESSION_SOURCES "${DX11_REGRESSION_SOURCES}")
    set_source_files_properties(tests/hlsl_decompiler_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/HLSLDecompiler/DecompileHLSL.cpp")
    if(DX11_AUDIT_ASAN_DECOMPILER)
        if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
            message(FATAL_ERROR "DX11_AUDIT_ASAN_DECOMPILER requires MSVC x64 with AddressSanitizer.")
        endif()
        # F-103: only the TU that includes DecompileHLSL.cpp is instrumented, so
        # stack overflows in the production local buffers get a redzone and a
        # source line. The DLL is instrumented by the real build, not here.
        set_source_files_properties(tests/hlsl_decompiler_audit_regression.cpp PROPERTIES
            COMPILE_OPTIONS "/GL-;/fsanitize=address;/Zi"
            COMPILE_DEFINITIONS "_DISABLE_VECTOR_ANNOTATION;_DISABLE_STRING_ANNOTATION;_DISABLE_OPTIONAL_ANNOTATION")
    endif()
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)HackerDevice\\.cpp$")
    list(APPEND DX11_REGRESSION_SOURCES tests/hacker_device_audit_regression.cpp)
    set_source_files_properties(tests/hacker_device_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/HackerDevice.cpp")
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)HookedContext\\.cpp$")
    list(APPEND DX11_REGRESSION_SOURCES tests/hooked_context_native_regression.cpp)
    set_source_files_properties(tests/hooked_context_native_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/HookedContext.cpp")
    foreach(component Context Device)
        string(TOLOWER "${component}" component_lower)
        # Keep real hooks for native WARP integration. The deterministic audit
        # copies use distinct entry points and cannot replace production hooks.
        list(APPEND DX11_REGRESSION_SOURCES "tests/hooked_${component_lower}_lookup_audit.cpp")
        set_source_files_properties("tests/hooked_${component_lower}_lookup_audit.cpp" PROPERTIES
            OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Hooked${component}.cpp")
        if(DX11_AUDIT_ASAN_LOCKS)
            set_source_files_properties("tests/hooked_${component_lower}_lookup_audit.cpp" PROPERTIES
                COMPILE_OPTIONS "/GL-;/fsanitize=address;/Zi"
                COMPILE_DEFINITIONS "_DISABLE_VECTOR_ANNOTATION;_DISABLE_STRING_ANNOTATION;_DISABLE_OPTIONAL_ANNOTATION")
        endif()
    endforeach()
    string(REPLACE "${CMAKE_SOURCE_DIR}/src/common/util.cpp" "tests/util_audit_regression.cpp"
        DX11_REGRESSION_SOURCES "${DX11_REGRESSION_SOURCES}")
    set_source_files_properties(tests/util_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/common/util.cpp")
    list(APPEND DX11_REGRESSION_SOURCES tests/shader_tool_audit_regression.cpp)
    list(APPEND DX11_REGRESSION_SOURCES tests/ini_upload_audit_regression.cpp)
    set_source_files_properties(tests/shader_tool_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/src/D3D_Shaders/Shaders.cpp")
    list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)CommandList\\.cpp$")
    list(APPEND DX11_REGRESSION_SOURCES tests/command_list_audit_regression.cpp)
    set_source_files_properties(tests/command_list_audit_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/CommandList.cpp")
    if(DX11_AUDIT_ASAN_LOCKS)
        if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
            message(FATAL_ERROR "DX11_AUDIT_ASAN_LOCKS requires MSVC x64 with AddressSanitizer.")
        endif()
        # Include the unchanged production implementation in its test TU so its
        # private cleanup state is observable; do not compile a second copy.
        list(FILTER DX11_REGRESSION_SOURCES EXCLUDE REGEX "(^|/)lock\\.cpp$")
        list(APPEND DX11_REGRESSION_SOURCES tests/lock_audit_regression.cpp)
        set_source_files_properties(tests/lock_audit_regression.cpp PROPERTIES
            OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/lock.cpp"
            COMPILE_OPTIONS "/GL-;/fsanitize=address;/Zi"
            # Match uninstrumented STL libraries; heap UAF detection stays on.
            COMPILE_DEFINITIONS "_DISABLE_VECTOR_ANNOTATION;_DISABLE_STRING_ANNOTATION;_DISABLE_OPTIONAL_ANNOTATION")
    endif()
    add_executable(dx11_upstream_regression
        ${DX11_REGRESSION_SOURCES}
        tests/upstream_regression.cpp
        tests/regression_isolation.cpp
        tests/audit_regressions.cpp
        tests/hook_lookup_audit_regression.cpp
        tests/audit_dx9_regression.cpp
        tests/reflect_bounds_audit.cpp
        tests/shader_regex_temp_regression.cpp
        tests/shader_ownership_audit.cpp
        tests/shader_regex_declaration_audit.cpp
        tests/file_publication_audit.cpp
        tests/device_initialization_audit.cpp
        tests/resource_file_audit.cpp
        tests/shader_model_bounds_audit.cpp
        tests/finish_command_audit.cpp
        tests/d3d11_vtable_layout.c
        tests/hunting_present_audit.cpp
        tests/hunting_shader_selection_audit.cpp
        tests/persistence_regression.cpp
        tests/input_layout_regression.cpp
        tests/ini_expression_regression.cpp
        tests/layout_override_regression.cpp
        tests/tokenizer_regression.cpp
        tests/time_locked_regression.cpp
        tests/unary_function_regression.cpp
        tests/readback_pool_regression.cpp
        tests/readback_hash_regression.cpp
        tests/argument_reader_regression.cpp
        tests/spatial_grid_regression.cpp
        tests/enum_option_regression.cpp
        tests/command_list_callback_regression.cpp
        tests/draw_dispatch_regression.cpp
        tests/store_readback_regression.cpp
        tests/resource_region_regression.cpp
        tests/reader_variable_regression.cpp
        tests/pool_lifecycle_regression.cpp
        tests/initial_data_ownership_regression.cpp
        tests/utf8_tokenizer_regression.cpp
        tests/pool_missing_regression.cpp
        tests/proxy_recovery_regression.cpp
        tests/persist_preservation_regression.cpp
        tests/critical_section_guard_regression.cpp
        tests/store_structured_regression.cpp
        tests/legacy_source_regression.cpp
        tests/shader_bindings_regression.cpp
        tests/frame_timing_regression.cpp
        tests/overlay_text_regression.cpp
        tests/callback_namespace_regression.cpp
        tests/png_color_space_regression.cpp
        tests/texture_properties_regression.cpp
        tests/color_detection_options_regression.cpp
        tests/log_level_regression.cpp
        tests/input_toggle_hold_regression.cpp
        tests/initialization_gate_regression.cpp
        tests/parser_optimization_regression.cpp
        tests/input_scope_regression.cpp
        tests/persist_unknown_pool_regression.cpp
        tests/file_append_regression.cpp
        tests/resource_metadata_v2_regression.cpp
        tests/ini_parser_v2_regression.cpp
        tests/persist_settings_v2_regression.cpp
        tests/persist_write_failure_regression.cpp
        tests/slot_batch_regression.cpp
        tests/slot_cache_regression.cpp
        tests/pool_range_flags_regression.cpp
        tests/texture_override_cache_regression.cpp
        tests/f197_override_lifetime_regression.cpp
        tests/dynamic_slot_regression.cpp
        tests/dynamic_pipeline_slot_regression.cpp
        tests/slot_range_regression.cpp
        tests/slot_range_cb_regression.cpp
        tests/slot_range_exception_regression.cpp
        tests/range_capture_example_regression.cpp
        tests/cache_resource_data_regression.cpp
        tests/store_cache_regression.cpp
        tests/check_to_range_regression.cpp
        tests/view_reference_regression.cpp
        tests/conditional_batch_regression.cpp
        tests/conditional_batch_followup_regression.cpp
        tests/region_reference_followup_regression.cpp
        tests/region_followup_regression.cpp
        tests/stream_output_regression.cpp
        tests/shader_summary_regression.cpp
        tests/shader_dump_filter_regression.cpp
        tests/stream_output_append_regression.cpp
        tests/texture_upload_state_regression.cpp
        tests/texture_hash_layout_regression.cpp
        tests/original_resource_metadata_regression.cpp
        tests/dhash_gpu_regression.cpp
        tests/member_argument_regression.cpp
        tests/dhash_cache_regression.cpp
        tests/hamming_distance_regression.cpp
        tests/texture_match_regression.cpp
        tests/adversarial_region_regression.cpp
        tests/adversarial_dhash_regression.cpp
        tests/adversarial_store_regression.cpp
        tests/round2_spatial_boundary_regression.cpp
        tests/round2_handle_info_exception_regression.cpp
        tests/round2_reload_snapshot_regression.cpp
        tests/round2_region_clamp_regression.cpp
        tests/round2_snapshot_stride_regression.cpp
        tests/round3_nondraw_metadata_regression.cpp
        tests/round3_composition_regression.cpp
        tests/round3_lifetime_regression.cpp
        tests/round3_oracle_regression.cpp
        tests/round4_alias_regression.cpp
        tests/round4_gpu_regression.cpp
        tests/round4_config_regression.cpp
        tests/round5_assignment_regression.cpp
        tests/round5_config_regression.cpp
        tests/round7_descriptor_regression.cpp
        tests/round8_pool_regression.cpp
        tests/user32_hooks_regression.cpp
        tests/dds_mips_regression.cpp
        tests/dump_range_regression.cpp
        tests/slot_range_numeric_regression.cpp
        tests/profiling_generation_regression.cpp
        tests/profiling_legacy_regression.cpp
        tests/dx11_version_regression.cpp
        tests/dx11_version_fallback_regression.cpp
        tests/ssmt_integration_regression.cpp
    )
    set_source_files_properties(tests/dx11_version_fallback_regression.cpp PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/DX11Version.cpp")
    target_include_directories(dx11_upstream_regression PRIVATE
        $<TARGET_GENEX_EVAL:DirectX11,$<TARGET_PROPERTY:DirectX11,INCLUDE_DIRECTORIES>>)
    add_executable(dx11_loader_test_host "${CMAKE_SOURCE_DIR}/模拟环境/src/dx11_sim_host.cpp")
    target_compile_features(dx11_loader_test_host PRIVATE cxx_std_20)
    set_target_msvc_options(dx11_loader_test_host)
    set_target_common_definitions(dx11_loader_test_host)
    target_link_libraries(dx11_loader_test_host PRIVATE user32)
    add_dependencies(dx11_upstream_regression dx11_loader_test_host)
    target_compile_definitions(dx11_upstream_regression PRIVATE
        $<TARGET_GENEX_EVAL:DirectX11,$<TARGET_PROPERTY:DirectX11,COMPILE_DEFINITIONS>>
        DX11_LOADER_TEST_HOST="$<TARGET_FILE:dx11_loader_test_host>"
        DX11_LOADER_TEST_DLL="$<TARGET_FILE:DirectX11>"
        F281_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/f281"
        F126_FIXTURE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/f126/F-126-vs3-dcl-c0.txt")
    target_link_libraries(dx11_upstream_regression PRIVATE
        $<TARGET_GENEX_EVAL:DirectX11,$<TARGET_PROPERTY:DirectX11,LINK_LIBRARIES>>)
    target_compile_features(dx11_upstream_regression PRIVATE cxx_std_20)
    if(DX11_AUDIT_ASAN_LOCKS)
        target_compile_definitions(dx11_upstream_regression PRIVATE DX11_AUDIT_ASAN_LOCKS=1)
    endif()
    if(DX11_AUDIT_ASAN_DECOMPILER)
        target_compile_definitions(dx11_upstream_regression PRIVATE DX11_AUDIT_ASAN_DECOMPILER=1)
        # The regression host re-execs itself in an isolated directory and only
        # copies the ASan runtime if it is already next to the executable.
        get_filename_component(F103_ASAN_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
        set(F103_ASAN_RUNTIME "${F103_ASAN_COMPILER_DIR}/clang_rt.asan_dynamic-x86_64.dll")
        if(EXISTS "${F103_ASAN_RUNTIME}")
            add_custom_command(TARGET dx11_upstream_regression POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${F103_ASAN_RUNTIME}"
                    "$<TARGET_FILE_DIR:dx11_upstream_regression>/clang_rt.asan_dynamic-x86_64.dll"
                VERBATIM)
        else()
            message(WARNING "DX11_AUDIT_ASAN_DECOMPILER: clang_rt.asan_dynamic-x86_64.dll not found next to ${CMAKE_CXX_COMPILER}; copy it next to the regression exe before running.")
        endif()
    endif()
    set_target_msvc_options(dx11_upstream_regression)
    set_target_common_definitions(dx11_upstream_regression)
    if(MSVC)
        # F-113 AV diagnostics: map file for RVA -> function lookup.
        target_link_options(dx11_upstream_regression PRIVATE /MAP)
    endif()
    add_dependencies(dx11_upstream_regression DirectX11 dx11_version_header)
    target_link_libraries(dx11_upstream_regression PRIVATE Version.lib)
    add_library(dx11_debug_layer_audit STATIC tests/debug_layer_audit_regression.cpp)
    target_include_directories(dx11_debug_layer_audit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(dx11_debug_layer_audit PRIVATE _DEBUG_LAYER=1)
    target_compile_features(dx11_debug_layer_audit PRIVATE cxx_std_20)
    set_target_msvc_options(dx11_debug_layer_audit)
    set_target_common_definitions(dx11_debug_layer_audit)
    target_link_libraries(dx11_upstream_regression PRIVATE dx11_debug_layer_audit)
    add_executable(dx11_legacy_version_regression tests/legacy_version_regression.cpp)
    target_compile_definitions(dx11_legacy_version_regression PRIVATE MIGOTO_DX=12)
    target_include_directories(dx11_legacy_version_regression PRIVATE ${CMAKE_SOURCE_DIR}/src/common)
    target_compile_features(dx11_legacy_version_regression PRIVATE cxx_std_20)
    set_target_properties(dx11_legacy_version_regression PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    add_dependencies(dx11_upstream_regression dx11_legacy_version_regression)
    add_test(NAME dx11_legacy_version_regression COMMAND dx11_legacy_version_regression)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND AND GIT_FOUND)
        add_test(NAME dx11_version_generator_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-version.py"
                --source-root "${CMAKE_SOURCE_DIR}"
                --work-dir "${CMAKE_SOURCE_DIR}/build/version-generator-regression")
    endif()
    add_test(NAME dx11_upstream_regression COMMAND dx11_upstream_regression)
    add_test(NAME dx11_shader_filter_context_swap COMMAND dx11_upstream_regression --audit-item Shader-filter-context-swap)
    add_test(NAME dx11_ini_expression_regression COMMAND dx11_upstream_regression --ini-expressions)
    add_test(NAME dx11_slot_bindings COMMAND dx11_upstream_regression --slot-bindings)
    set_tests_properties(dx11_upstream_regression PROPERTIES TIMEOUT 60)
    add_executable(dx11_toolkit_audio tests/toolkit_audio_regression.cpp)
    target_compile_definitions(dx11_toolkit_audio PRIVATE _WIN32_WINNT=0x0603)
    target_compile_features(dx11_toolkit_audio PRIVATE cxx_std_20)
    target_link_libraries(dx11_toolkit_audio PRIVATE DirectXTK)
    add_dependencies(dx11_upstream_regression dx11_toolkit_audio)
    add_test(NAME dx11_toolkit_audio COMMAND dx11_toolkit_audio)
    add_test(NAME dx11_user32_hooks COMMAND dx11_upstream_regression --user32-hooks)
    add_test(NAME dx11_overlay_text_regression COMMAND dx11_upstream_regression --overlay-text)
    add_test(NAME dx11_texture_match_regression COMMAND dx11_upstream_regression --texture-match)
    add_test(NAME dx11_texture_match_hooked_regression COMMAND dx11_upstream_regression --texture-match-hooked)
    add_executable(dx11_proxy_smoke tests/proxy_smoke.cpp)
    target_include_directories(dx11_proxy_smoke PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(dx11_proxy_smoke PRIVATE d3dcompiler)
    target_compile_features(dx11_proxy_smoke PRIVATE cxx_std_20)
    set_target_msvc_options(dx11_proxy_smoke)
    set_target_common_definitions(dx11_proxy_smoke)
    add_dependencies(dx11_proxy_smoke DirectX11)
    add_dependencies(dx11_upstream_regression dx11_proxy_smoke)
    add_test(NAME dx11_proxy_smoke COMMAND dx11_proxy_smoke
        "$<TARGET_FILE:DirectX11>" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(dx11_proxy_smoke PROPERTIES TIMEOUT 30)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        add_executable(dx11_apmi_producer_regression McpApmiProducer.cpp tests/apmi_producer_regression.cpp)
        target_include_directories(dx11_apmi_producer_regression PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/3rdparty ${CMAKE_SOURCE_DIR}/src/common)
        target_compile_definitions(dx11_apmi_producer_regression PRIVATE DX11_APMI_PRODUCER_TEST=1)
        target_compile_features(dx11_apmi_producer_regression PRIVATE cxx_std_20)
        target_link_libraries(dx11_apmi_producer_regression PRIVATE Nektra::NktHookLib Advapi32.lib)
        set_target_msvc_options(dx11_apmi_producer_regression)
        set_target_common_definitions(dx11_apmi_producer_regression)
        add_test(NAME dx11_apmi_producer_regression COMMAND dx11_apmi_producer_regression)
        set_tests_properties(dx11_apmi_producer_regression PROPERTIES TIMEOUT 15)
    endif()
    if(Python3_Interpreter_FOUND)
        add_dependencies(dx11_upstream_regression dx11_crash_diagnostics_host)
        add_test(NAME dx11_crash_diagnostics_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-crash.py"
                "$<TARGET_FILE:dx11_crash_diagnostics_host>" "${CMAKE_BINARY_DIR}/crash-regression")
        set_tests_properties(dx11_crash_diagnostics_regression PROPERTIES TIMEOUT 55)
        add_test(NAME dx11_mcp_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-mcp.py"
                "$<TARGET_FILE:dx11_proxy_smoke>" "$<TARGET_FILE:DirectX11>")
        set_tests_properties(dx11_mcp_regression PROPERTIES TIMEOUT 55)
        add_test(NAME dx11_mcp_provenance_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-mcp.py"
                --provenance "$<TARGET_FILE:dx11_proxy_smoke>" "$<TARGET_FILE:DirectX11>")
        set_tests_properties(dx11_mcp_provenance_regression PROPERTIES TIMEOUT 55)
        add_test(NAME dx11_mcp_monitor_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-mcp.py"
                --monitor "$<TARGET_FILE:dx11_proxy_smoke>" "$<TARGET_FILE:DirectX11>")
        set_tests_properties(dx11_mcp_monitor_regression PROPERTIES TIMEOUT 55)
        add_test(NAME dx11_mcp_map_reload_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-mcp.py"
                --map-reload "$<TARGET_FILE:dx11_proxy_smoke>" "$<TARGET_FILE:DirectX11>")
        set_tests_properties(dx11_mcp_map_reload_regression PROPERTIES TIMEOUT 55)
        add_test(NAME dx11_mcp_multi_target_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-mcp.py"
                --multi-target "$<TARGET_FILE:dx11_proxy_smoke>" "$<TARGET_FILE:DirectX11>")
        set_tests_properties(dx11_mcp_multi_target_regression PROPERTIES TIMEOUT 55)
        add_test(NAME dx11_mcp_alternating_devices_regression
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test-dx11-mcp.py"
                --alternating "$<TARGET_FILE:dx11_proxy_smoke>" "$<TARGET_FILE:DirectX11>")
        set_tests_properties(dx11_mcp_alternating_devices_regression PROPERTIES TIMEOUT 35)
    endif()
endif()
