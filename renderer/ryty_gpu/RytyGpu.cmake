# Builds shadGT's HLE libraries as Ryty host libraries (libs/*.prx).
#
# - libSceVideoOut.prx: shadGT's video output, Gnm driver and Vulkan renderer. It also exports the
#   libSceGnmDriver NIDs; Ryty's loader searches every loaded library for each NID.
# - libSceNgs2.prx: shadGT's Ngs2 audio library, replacing Ryty's PS5 one for PS4 titles.

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(RYTY_GPU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ryty_gpu")

option(RYGT_PGO_TRAIN "Write the LLVM instrumentation profile before terminating the game" OFF)
if (RYGT_PGO_TRAIN)
    if (NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR NOT CMAKE_CXX_FLAGS MATCHES "fprofile-generate")
        message(FATAL_ERROR "RYGT_PGO_TRAIN requires Clang with -fprofile-generate")
    endif()
    set_property(SOURCE ryty_gpu/ryty_entry.cpp ryty_gpu/ryty_vr.cpp APPEND PROPERTY COMPILE_DEFINITIONS RYGT_PGO_TRAIN=1)
endif()

# PERF-SGT-122: Release builds of the libraries below with ThinLTO and the checked-in profile
# (pgo/renderer.profdata: instrumented IR PGO, merged from RYGT_PGO_TRAIN runs of GT7 and GT Sport
# with LLVM 23.1.3, the CI's compiler). GT7 Tokyo replay, chase cam: about +3% against plain
# Release. A profile older than the code is still used where it matches; the rest compiles as
# without one. RYGT_RELEASE_LTO_PGO=OFF builds plain Release. Not with RYGT_PGO_TRAIN or diagnostics.
option(RYGT_RELEASE_LTO_PGO "ThinLTO and the checked-in PGO profile for Release builds" ON)
set(RYGT_PGO_PROFILE "${CMAKE_CURRENT_SOURCE_DIR}/pgo/renderer.profdata" CACHE FILEPATH
    "The PGO profile Release builds use (RYGT_RELEASE_LTO_PGO)")
# Diagnostics are on in Release only when asked for (SHADGT_DIAGNOSTICS=ON; AUTO is off there).
set(rygt_release_diagnostics OFF)
if (NOT SHADGT_DIAGNOSTICS STREQUAL "AUTO" AND SHADGT_DIAGNOSTICS)
    set(rygt_release_diagnostics ON)
endif()
if (RYGT_RELEASE_LTO_PGO AND NOT RYGT_PGO_TRAIN AND NOT rygt_release_diagnostics AND
    CMAKE_BUILD_TYPE STREQUAL "Release" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
    NOT CMAKE_CXX_FLAGS MATCHES "fprofile-")
    if (NOT CMAKE_LINKER MATCHES "lld")
        message(STATUS "PERF-SGT-122: ThinLTO and PGO off (the linker is not lld: ${CMAKE_LINKER})")
    else()
        set(RYGT_LTO_PGO_FLAGS -flto=thin)
        if (EXISTS "${RYGT_PGO_PROFILE}")
            # The profile names a file's static and anonymous-namespace functions by the file's
            # name only (it was trained with the same option), not its full path: it matches
            # wherever the sources are, and holds no paths of the machine that trained it.
            list(APPEND RYGT_LTO_PGO_FLAGS "-fprofile-use=${RYGT_PGO_PROFILE}"
                 "SHELL:-mllvm -static-func-full-module-prefix=false"
                 -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin)
            # Ninja does not see the profile as an input of the objects: a new profile rebuilt only
            # changed sources, and ThinLTO refused to link objects from two profiles ("linking
            # module flags 'ProfileSummary': IDs have conflicting values"). The profile's hash in
            # every command line rebuilds them all, and CMake reconfigures when the profile changes.
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${RYGT_PGO_PROFILE}")
            file(SHA256 "${RYGT_PGO_PROFILE}" rygt_pgo_profile_hash)
            string(SUBSTRING "${rygt_pgo_profile_hash}" 0 16 rygt_pgo_profile_hash)
            list(APPEND RYGT_LTO_PGO_FLAGS "-DRYGT_PGO_PROFILE_ID=0x${rygt_pgo_profile_hash}")
        else()
            message(WARNING "PERF-SGT-122: ${RYGT_PGO_PROFILE} is missing; ThinLTO without PGO")
        endif()
        foreach (flag IN LISTS RYGT_LTO_PGO_FLAGS)
            add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:${flag}>")
        endforeach()
        message(STATUS "PERF-SGT-122: Release with ${RYGT_LTO_PGO_FLAGS}")
    endif()
endif()

# Emulator-core pieces every library needs, with Ryty stand-ins for the rest.
set(RYTY_COMMON_SOURCES
    ${COMMON}
    src/core/emulator_settings.cpp
    src/core/emulator_state.cpp
    src/core/user_settings.cpp
    src/core/user_manager.cpp
    src/core/file_format/psf.cpp
    src/core/signals.cpp
    src/core/libraries/kernel/sync/mutex.cpp
    ryty_gpu/ryty_library.cpp
    ryty_gpu/ryty_core_shims.cpp
    ryty_gpu/ryty_stubs.cpp
    ryty_gpu/ryty_app0.cpp
    src/core/file_format/npbind.cpp
)
# shadGT's Discord presence is not part of the Ryty build.
list(FILTER RYTY_COMMON_SOURCES EXCLUDE REGEX "discord_rpc_handler")

set(RYTY_COMMON_LIBRARIES spdlog::spdlog magic_enum::magic_enum fmt::fmt toml11::toml11 tsl::robin_map
    xbyak::xbyak Tracy::TracyClient RenderDoc::API Dear_ImGui gcn half::half Boost::headers
    GPUOpen::VulkanMemoryAllocator sirit Vulkan::Headers xxHash::xxhash Zydis::Zydis SDL3::SDL3
    pugixml::pugixml stb::headers nlohmann_json::nlohmann_json ZLIB::ZLIB PNG::PNG Freetype::Freetype
    miniz::miniz res::embedded absl::flat_hash_map absl::flat_hash_set shadgt::zstd)

# ryty_add_library(<target> <output name> EXPORT_SOURCES <files registering NIDs> SOURCES <files>
#                  [HLE_HEADER <header> HLE_REGISTER <RegisterLib> LOG <log file>])
function(ryty_add_library target output)
    cmake_parse_arguments(RYTY "" "HLE_HEADER;HLE_REGISTER;LOG" "SOURCES;EXPORT_SOURCES" ${ARGN})
    set(generated "${CMAKE_CURRENT_BINARY_DIR}/ryty_gpu/${target}")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${RYTY_GPU_DIR}/gen_exports.py" "${CMAKE_CURRENT_SOURCE_DIR}/src"
                "${generated}" "${output}.prx" ${RYTY_EXPORT_SOURCES}
        COMMAND_ERROR_IS_FATAL ANY)
    foreach(source ${RYTY_EXPORT_SOURCES})
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/${source}")
    endforeach()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${RYTY_GPU_DIR}/gen_exports.py")

    add_library(${target} SHARED ${RYTY_SOURCES} ${RYTY_COMMON_SOURCES}
        "${generated}/ryty_exports.cpp" "${generated}/ryty_exports.def")
    if (RYTY_HLE_REGISTER)
        target_sources(${target} PRIVATE ryty_gpu/ryty_hle_entry.cpp ryty_gpu/ryty_hle_stubs.cpp)
        target_compile_definitions(${target} PRIVATE RYTY_HLE_HEADER="${RYTY_HLE_HEADER}"
            RYTY_HLE_REGISTER=${RYTY_HLE_REGISTER} RYTY_HLE_LOG="${RYTY_LOG}")
    endif()
    set_target_properties(${target} PROPERTIES OUTPUT_NAME ${output} SUFFIX .prx PREFIX "")
    target_link_libraries(${target} PRIVATE ${RYTY_COMMON_LIBRARIES})
    target_compile_definitions(${target} PRIVATE IMGUI_USER_CONFIG="imgui/imgui_config.h" RYTY_GPU=1)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}
        ${HOST_SHADERS_INCLUDE} ${IMGUI_RESOURCES_INCLUDE})
    add_dependencies(${target} host_shaders ImGui_Resources)
    # DIAG-SGT-015: Nsight Systems ranges in the renderer libraries too (common/nvtx.h; builds
    # without NDEBUG). Only shadps4 got them, so -DSHADGT_NVTX_INCLUDE left the .prx without any.
    if (SHADGT_NVTX_INCLUDE)
        target_include_directories(${target} PRIVATE "${SHADGT_NVTX_INCLUDE}")
        target_compile_definitions(${target} PRIVATE SHADGT_NVTX)
    endif()
    if (WIN32)
        target_link_libraries(${target} PRIVATE mincore wbemuuid)
        target_link_options(${target} PRIVATE /errorlimit:0)
        # Line tables and a PDB, so crash and assertion stacks (module+offset) can be symbolized.
        target_compile_options(${target} PRIVATE /clang:-gline-tables-only /Z7)
        target_link_options(${target} PRIVATE /DEBUG:FULL)
        if (MSVC)
            target_link_libraries(${target} PRIVATE clang_rt.builtins-x86_64.lib)
        endif()
    endif()
endfunction()

ryty_add_library(ryty_gpu libSceVideoOut
    EXPORT_SOURCES
        core/libraries/gnmdriver/gnmdriver.cpp
        core/libraries/videoout/video_out.cpp
        core/libraries/ime/ime_dialog.cpp
        core/libraries/ime/ime.cpp
    SOURCES
        # ryGT: shadGT's on-screen keyboard dialog (libSceImeDialog), drawn with ImGui.
        src/core/libraries/ime/ime_dialog.cpp
        src/core/libraries/ime/ime_dialog_ui.cpp
        src/core/libraries/ime/ime.cpp
        src/core/libraries/ime/ime_ui.cpp
        src/core/libraries/ime/ime_kb_layout.cpp
        src/core/libraries/ime/ime_ui_shared.cpp
        ${SHADER_RECOMPILER}
        ${VIDEO_CORE}
        ${GNM_LIB}
        ${VIDEOOUT_LIB}
        src/imgui/renderer/imgui_core.cpp
        src/imgui/renderer/imgui_impl_sdl3.cpp
        src/imgui/renderer/imgui_impl_vulkan.cpp
        src/imgui/renderer/font_data.cpp
        src/imgui/renderer/font_stack.cpp
        src/imgui/renderer/texture_manager.cpp
        # FIX-GT7-100: the compile notice shown while the game shows no new frame.
        src/imgui/compile_notice_layer.cpp
        # FEAT-GT7-186: the trophy pop-up; libSceNpAuth.prx calls its RytyTrophyToast export.
        src/imgui/trophy_toast_layer.cpp
        src/sdl_window.cpp
        ${INPUT}
        src/core/debug_state.cpp
        ryty_gpu/ryty_entry.cpp
        # FIX-SGT-121: the write-fault export, which keeps the guest's AVX state (built without AVX below).
        ryty_gpu/ryty_fault_xstate.cpp
        ryty_gpu/ryty_input_bridge.cpp
        ryty_gpu/ryty_controller_overlay.cpp
        ryty_gpu/ryty_camera_overlay.cpp
        ryty_gpu/ryty_camera_settings.cpp
        ryty_gpu/ryty_camera_runtime.cpp
        ryty_gpu/ryty_write_watch.cpp
        # Stutter diagnostics (SHARED_DIAG=1), ryty_diag.h.
        ryty_gpu/ryty_diag.cpp
        # NVIDIA DLSS through the optional plugin dlss\ryGT_dlss.dll (ryty_dlss.h).
        ryty_gpu/ryty_dlss.cpp
        ryty_gpu/ryty_gts_dlss.cpp
        # AMD FSR 3.1 through amd_fidelityfx_vk.dll (ryty_fsr3.h).
        ryty_gpu/ryty_fsr3.cpp
        # Intel XeSS-SR through libxess.dll (ryty_xess.h).
        ryty_gpu/ryty_xess.cpp
        # GT7 in a headset through OpenXR (ryty_vr.h).
        ryty_gpu/ryty_vr.cpp
        ryty_gpu/ryty_vr_places.cpp
        ryty_gpu/ryty_vr_focus.cpp
        # PERF-GT7-321: and what of it serves a monitor as well.
        ryty_gpu/gt7_scene.cpp
        # PERF-SGT-501: a race's next picture is handed over while the card draws the last one.
        ryty_gpu/gt7_late_frames.cpp
        ryty_gpu/ryty_wheel.cpp
        # FEAT-GT7-464: Gran Turismo Sophy for the PS4 game's computer cars (ryty_sophy.h).
        ryty_gpu/ryty_sophy.cpp
        ryty_gpu/ryty_sophy_core.cpp
        # FEAT-GT7-793: the car's data for SimHub and Simucube Tuner (ryty_rig.h).
        ryty_gpu/ryty_rig.cpp
        ryty_gpu/ryty_vr_watch.cpp
        # AMD FSR 3.1 frame generation (ryty_framegen.h).
        ryty_gpu/ryty_framegen.cpp
        # NVIDIA DLSS frame generation through Streamline (ryty_dlssg.h).
        ryty_gpu/ryty_dlssg.cpp
        # FIX-074: shadGT's static red-zone patching, applied to the converted game code.
        ryty_gpu/ryty_red_zone.cpp
        ryty_gpu/ryty_game_patch.cpp
        # GTS-010: Scapes and photo mode PJXR pictures exported as PNG to Photos.
        ryty_gpu/gts_photo_export.cpp
        ryty_gpu/gts_file_share.cpp
        ryty_gpu/gts_replay_video.cpp
        # NAT-001/002: hook points in GT Sport's code for the native renderer (experimental).
        ryty_gpu/native/entry_hook.cpp
        ryty_gpu/native/gts_hooks.cpp
        ryty_gpu/native/job_walker.cpp
        ryty_gpu/native/parallel_pass_recording.cpp
        ryty_gpu/native/parallel_pass_coordinator.cpp
        ryty_gpu/native/native_xxh512.c
        ryty_gpu/native/shadow.cpp
        # NAT-010/011: the native renderer's backend interface and its Vulkan backend.
        ryty_gpu/native/rhi/rhi_vulkan.cpp
        ryty_gpu/native/rhi/rhi_selftest.cpp
        # NAT-020/021: the native image registry and its self test.
        ryty_gpu/native/image_registry.cpp
        ryty_gpu/native/native_selftest.cpp
        # NAT-100: native mode (SHADGT_NATIVE=1): draws recorded with native images.
        src/video_core/renderer_vulkan/vk_rasterizer_native.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_images.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_passes.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_writebacks.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_regions.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_one_offs.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_guest_buffers.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_regions.cpp ryty_gpu/native/rhi/rhi_vulkan.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_targets.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_probes.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_async.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_bindings.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_buffer_areas.cpp
    src/video_core/renderer_vulkan/vk_rasterizer_native_keep.cpp
        src/video_core/renderer_vulkan/vk_bindless_heap.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_vertices.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_sync.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_second_queue.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_draw.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_temporal.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_smooth_mirror.cpp
        src/video_core/renderer_vulkan/smooth_mirror.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_prepared.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_dispatch.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_memory.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_eviction.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_present.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_reports.cpp
        src/video_core/renderer_vulkan/vk_rasterizer_native_internal.h
        src/core/cpu_patches.cpp
        src/core/loader/dwarf.cpp
)

# Keep the dispatch/feature-test translation unit baseline-safe; xxHash selects
# its AVX-512 implementation only after checking CPU and OS vector state.
if (CMAKE_C_COMPILER_ID MATCHES "Clang|GNU" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i.86)$")
    set_source_files_properties(ryty_gpu/native/native_xxh512.c PROPERTIES COMPILE_OPTIONS "-march=x86-64")
endif()
# FIX-SGT-121: nothing may run AVX code before the write-fault export has saved the guest's AVX
# state, so this translation unit is built for the x86-64 baseline (XSAVE by target attribute).
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i.86)$")
    set_source_files_properties(ryty_gpu/ryty_fault_xstate.cpp PROPERTIES COMPILE_OPTIONS "-march=x86-64")
endif()
# RYTY_DIAG: this library holds the stutter diagnostics (ryty_diag.h), when the build has them.
target_compile_definitions(ryty_gpu PRIVATE RYTY_HAS_CPU_PATCHES=1
    $<${SHADGT_DIAGNOSTICS_ON}:RYTY_DIAG=1>)

# FEAT-GT7-300: VR needs Khronos's OpenXR SDK (its static loader); without it the switch does nothing.
set(RYGT_OPENXR_SDK "" CACHE PATH "The OpenXR-SDK source folder, for GT7 in a headset")
if (RYGT_OPENXR_SDK)
    set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)
    set(BUILD_WITH_SYSTEM_JSONCPP OFF CACHE BOOL "" FORCE)
    set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${RYGT_OPENXR_SDK}" openxr EXCLUDE_FROM_ALL)
    target_link_libraries(ryty_gpu PRIVATE openxr_loader)
    target_compile_definitions(ryty_gpu PRIVATE RYGT_OPENXR)
    option(RYGT_VR_DEV "Test switches and picture dumps for GT7 in a headset" OFF)
    if (RYGT_VR_DEV)
        set_property(SOURCE ryty_gpu/ryty_vr.cpp ryty_gpu/ryty_vr_focus.cpp ryty_gpu/ryty_vr_watch.cpp ryty_gpu/ryty_entry.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_vertices.cpp src/video_core/renderer_vulkan/vk_shader_util.cpp src/video_core/renderer_vulkan/vk_pipeline_cache_prewarm.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_fences.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_dispatch.cpp
            src/video_core/amdgpu/draw_pipe.cpp src/video_core/amdgpu/liverpool.cpp src/core/libraries/gnmdriver/gnmdriver.cpp
            src/core/libraries/videoout/driver.cpp src/core/libraries/videoout/video_out.cpp
            ryty_gpu/native/rhi/rhi_vulkan.cpp
            src/shader_recompiler/recompiler.cpp
            src/video_core/renderer_vulkan/vk_graphics_pipeline.cpp
            src/video_core/renderer_vulkan/vk_compute_pipeline.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_passes.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_bindings.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_images.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_draw.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_ahead.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_memory.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_sync.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_writebacks.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_fences.cpp
            src/video_core/renderer_vulkan/vk_async_compute.cpp src/video_core/buffer_cache/direct_memory.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_guest_buffers.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_regions.cpp ryty_gpu/native/rhi/rhi_vulkan.cpp
            src/video_core/renderer_vulkan/vk_rasterizer_native_async.cpp APPEND PROPERTY COMPILE_DEFINITIONS RYGT_VR_DEV)
    endif()
endif()

# Discord Rich Presence is linked into the renderer library only.
if (ENABLE_DISCORD_RPC)
    target_sources(ryty_gpu PRIVATE src/common/discord_rpc_handler.cpp)
    target_compile_definitions(ryty_gpu PRIVATE ENABLE_DISCORD_RPC)
    target_link_libraries(ryty_gpu PRIVATE discord-rpc)
endif()

ryty_add_library(ryty_ngs2 libSceNgs2
    EXPORT_SOURCES
        core/libraries/ngs2/ngs2.cpp
    SOURCES
        src/core/libraries/ngs2/ngs2.cpp
        src/core/libraries/ngs2/ngs2_impl.cpp
        src/core/libraries/ngs2/ngs2_custom.cpp
        src/core/libraries/ngs2/ngs2_reverb.cpp
        src/core/libraries/ngs2/ngs2_geom.cpp
        src/core/libraries/ngs2/ngs2_pan.cpp
        src/core/libraries/ngs2/ngs2_report.cpp
        src/core/libraries/ngs2/ngs2_eq.cpp
        src/core/libraries/ngs2/ngs2_mastering.cpp
        src/core/libraries/ngs2/ngs2_sampler.cpp
        src/core/libraries/ngs2/ngs2_submixer.cpp
    HLE_HEADER core/libraries/ngs2/ngs2.h
    HLE_REGISTER Libraries::Ngs2::RegisterLib
    LOG shadgt_ngs2.log
)

# shadGT's audio decoder (ATRAC9, AAC, MP3), which the firmware's libSceNgs2 calls to decode
# compressed waveforms.
ryty_add_library(ryty_ajm libSceAjm
    EXPORT_SOURCES core/libraries/ajm/ajm.cpp
    SOURCES ${AJM_LIB}
        # FEAT-GT7-340: GT4's menu music in GT7 (here for ATRAC9; GT7 loads this library at its start)
        ryty_gpu/gt4_music/at9_encoder.cpp
        ryty_gpu/gt4_music/at9_stream.cpp
        ryty_gpu/gt4_music/cd_tracks.cpp
        ryty_gpu/gt4_music/gt4_loop.cpp
        ryty_gpu/gt4_music/gt4_race_songs.cpp
        ryty_gpu/gt4_music/gt4_song.cpp
        ryty_gpu/gt4_music/gt7_menu_music.cpp
        ryty_gpu/gt4_music/loudness.cpp
        ryty_gpu/gt4_music/resample.cpp
        ryty_gpu/gt4_music/sound_file.cpp
        # FEAT-GT7-346: GT4's map as GT7's world map
        ryty_gpu/gt4_map/gt4_map_picture.cpp
        ryty_gpu/gt4_map/gt7_world_map.cpp
        ryty_gpu/native/entry_hook.cpp
    HLE_HEADER core/libraries/ajm/ajm.h
    HLE_REGISTER Libraries::Ajm::RegisterLib
    LOG shadgt_ajm.log
)
target_link_libraries(ryty_ajm PRIVATE LibAtrac9 fdk-aac FFmpeg::ffmpeg minimp3)
target_compile_definitions(ryty_ajm PRIVATE RYTY_GT4_MUSIC=1)
if (WIN32)
    target_link_libraries(ryty_ajm PRIVATE mfplat mfreadwrite mfuuid ole32)
endif()

# shadGT's Audio3d (the SDL-backend version), mixing into Ryty's AudioOut ports.
ryty_add_library(ryty_audio3d libSceAudio3d
    EXPORT_SOURCES core/libraries/audio3d/audio3d.cpp
    SOURCES src/core/libraries/audio3d/audio3d.cpp ryty_gpu/ryty_audio3d_shims.cpp
    HLE_HEADER core/libraries/audio3d/audio3d.h
    HLE_REGISTER Libraries::Audio3d::RegisterLib
    LOG shadgt_audio3d.log
)

ryty_add_library(ryty_zlib libSceZlib
    EXPORT_SOURCES core/libraries/zlib/zlib.cpp
    SOURCES src/core/libraries/zlib/zlib.cpp
    HLE_HEADER core/libraries/zlib/zlib_sce.h
    HLE_REGISTER Libraries::Zlib::RegisterLib
    LOG shadgt_zlib.log
)

ryty_add_library(ryty_discmap libSceDiscMap
    EXPORT_SOURCES core/libraries/disc_map/disc_map.cpp
    SOURCES src/core/libraries/disc_map/disc_map.cpp
    HLE_HEADER core/libraries/disc_map/disc_map.h
    HLE_REGISTER Libraries::DiscMap::RegisterLib
    LOG shadgt_discmap.log
)

ryty_add_library(ryty_screenshot libSceScreenShot
    EXPORT_SOURCES core/libraries/screenshot/screenshot.cpp
    SOURCES src/core/libraries/screenshot/screenshot.cpp
    HLE_HEADER core/libraries/screenshot/screenshot.h
    HLE_REGISTER Libraries::ScreenShot::RegisterLib
    LOG shadgt_screenshot.log
)

# shadGT's NP libraries in one library; see ryty_gpu/ryty_np_entry.cpp.
set(RYTY_NP_SOURCES ${NP_LIBS})
list(FILTER RYTY_NP_SOURCES INCLUDE REGEX "/np/")
# The trophy pop-up is an ImGui overlay; ryty_np_shims.cpp logs unlocks instead.
list(FILTER RYTY_NP_SOURCES EXCLUDE REGEX "trophy_ui\.cpp$")
set(RYTY_NP_EXPORT_SOURCES)
foreach(source ${RYTY_NP_SOURCES})
    if (source MATCHES "\.cpp$")
        file(READ "${CMAKE_CURRENT_SOURCE_DIR}/${source}" contents)
        if (contents MATCHES "LIB_FUNCTION")
            string(REGEX REPLACE "^src/" "" relative "${source}")
            list(APPEND RYTY_NP_EXPORT_SOURCES "${relative}")
        endif()
    endif()
endforeach()
ryty_add_library(ryty_np libSceNpAuth
    EXPORT_SOURCES ${RYTY_NP_EXPORT_SOURCES}
    SOURCES ${RYTY_NP_SOURCES} ${SHADNET} ryty_gpu/ryty_np_entry.cpp ryty_gpu/ryty_np_shims.cpp ryty_gpu/ryty_np_p2p.cpp ryty_gpu/ryty_game_log.cpp
            ryty_gpu/ryty_trophy.cpp # FEAT-GT7-185
            ryty_gpu/ryty_hle_stubs.cpp src/core/libraries/network/net_upnp.cpp
            src/core/libraries/network/net_util.cpp
)
target_compile_definitions(ryty_np PRIVATE RYTY_GUEST_PTHREADS RYTY_NP_LIBRARY)
target_link_libraries(ryty_np PRIVATE libprotobuf Cpp_Httplib minimp3 miniupnpc::miniupnpc ws2_32 iphlpapi)
target_include_directories(ryty_np PRIVATE "${SHADNET_PROTO_OUT}")

# Non-renderer libraries do not link the Vulkan shader compiler.
foreach(target IN ITEMS ryty_ngs2 ryty_ajm ryty_audio3d ryty_zlib ryty_discmap ryty_screenshot ryty_np)
    target_sources(${target} PRIVATE ryty_gpu/ryty_hle_overlay_stub.cpp)
endforeach()

target_link_libraries(ryty_gpu PRIVATE bcrypt windowscodecs ole32 shell32 mfplat mfreadwrite mfuuid mmdevapi ws2_32) # GTS-010, GTS-015

# FEAT-GTS-436: ryty-feel-test, the launcher's Test buttons for HD rumble and the adaptive triggers
# (shipped in tools\). It plays one effect through the same headers the renderer uses.
add_executable(ryty_feel_test ryty_gpu/tools/feel_test.cpp)
set_target_properties(ryty_feel_test PROPERTIES OUTPUT_NAME ryty-feel-test)
target_include_directories(ryty_feel_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ryty_feel_test PRIVATE SDL3::SDL3)
if (MSVC)
    target_link_libraries(ryty_feel_test PRIVATE clang_rt.builtins-x86_64.lib)
endif()