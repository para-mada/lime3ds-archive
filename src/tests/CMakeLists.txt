add_executable(tests
    common/bit_field.cpp
    common/file_util.cpp
    common/param_package.cpp
    network/wifi_packet.cpp
    network/uds_receive_buffer.cpp
    core/core_timing.cpp
    core/perf_stats.cpp
    core/file_sys/path_parser.cpp
    core/hle/kernel/hle_ipc.cpp
    core/memory/cro_trace.cpp
    core/memory/memory.cpp
    core/memory/rpc_write_policy.cpp
    core/memory/sm_store_receipt.cpp
    core/memory/vm_manager.cpp
    precompiled_headers.h
    audio_core/hle/hle.cpp
    audio_core/hle/source.cpp
    audio_core/lle/lle.cpp
    audio_core/audio_fixures.h
    audio_core/audio_timing.cpp
    audio_core/dsp_output.cpp
    audio_core/decoder_tests.cpp
    video_core/shader/shader_jit_compiler.cpp
    audio_core/merryhime_3ds_audio/merry_audio/merry_audio.cpp
    audio_core/merryhime_3ds_audio/merry_audio/merry_audio.h
    audio_core/merryhime_3ds_audio/merry_audio/service_fixture.cpp
    audio_core/merryhime_3ds_audio/merry_audio/service_fixture.h
    audio_core/merryhime_3ds_audio/audio_test_biquad_filter.cpp
)

create_target_directory_groups(tests)

target_link_libraries(tests PRIVATE lime_common lime_core video_core audio_core)
target_link_libraries(tests PRIVATE ${PLATFORM_LIBRARIES} catch2 nihstro-headers Threads::Threads)

if(TARGET dynarmic)
    target_sources(tests PRIVATE core/memory/cpu_write_trace.cpp)
    target_link_libraries(tests PRIVATE dynarmic)
endif()

if(ENABLE_SCRIPTING)
    target_sources(tests PRIVATE core/memory/rpc_diagnostics.cpp)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
    # GCC 15 reports false positives from nihstro's packed instruction helpers.
    target_compile_options(tests PRIVATE -Wno-error=maybe-uninitialized -Wno-error=uninitialized)
endif()

add_test(NAME tests COMMAND tests)

if (LIME3DS_USE_PRECOMPILED_HEADERS)
    target_precompile_headers(tests PRIVATE precompiled_headers.h)
endif()

# Bundle in-place on MSVC so dependencies can be resolved by builds.
if (MSVC)
    include(BundleTarget)
    bundle_target_in_place(tests)
endif()

add_executable(limomada_room_test EXCLUDE_FROM_ALL network/paired_room.cpp)
target_link_libraries(limomada_room_test PRIVATE lime_core network lime_common)
target_link_libraries(limomada_room_test PRIVATE ${PLATFORM_LIBRARIES} Threads::Threads)
