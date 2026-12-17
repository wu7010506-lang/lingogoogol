add_library(storage.kernel STATIC)

target_sources(
    storage.kernel
    PUBLIC
        FILE_SET CXX_MODULES
        FILES
            .cppm
)

add_subdirectory(load)
add_subdirectory(GUI)
add_subdirectory(runtime)

target_link_libraries(
    storage.kernel
    PRIVATE
        common
    PUBLIC
        storage.kernel.runtime
        storage.kernel.load
        storage.kernel.GUI
)

if(LGO_BUILD_CONTENT_TESTS)
    add_executable(stage1-fixes-test "${PROJECT_SOURCE_DIR}/tests/stage1_fixes.cpp")
    target_link_libraries(stage1-fixes-test PRIVATE common storage.kernel storage.google storage.http storage.state external.curl lgo.io ws2_32)
    add_test(NAME stage1-fixes COMMAND stage1-fixes-test)

    add_executable(stage2-pipeline-test "${PROJECT_SOURCE_DIR}/tests/stage2_pipeline.cpp")
    target_link_libraries(stage2-pipeline-test PRIVATE common storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32)
    add_test(NAME stage2-pipeline COMMAND stage2-pipeline-test)

    add_executable(stage3-single-write-test "${PROJECT_SOURCE_DIR}/tests/stage3_single_write.cpp")
    target_link_libraries(stage3-single-write-test PRIVATE common storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32)
    add_test(NAME stage3-single-write COMMAND stage3-single-write-test)

    add_executable(stage4-throughput-test "${PROJECT_SOURCE_DIR}/tests/stage4_throughput.cpp")
    target_link_libraries(stage4-throughput-test PRIVATE common storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32)
    add_test(NAME stage4-throughput COMMAND stage4-throughput-test)

    add_executable(stage5-ux-telemetry-test "${PROJECT_SOURCE_DIR}/tests/stage5_ux_telemetry.cpp")
    target_link_libraries(stage5-ux-telemetry-test PRIVATE common lgo.GUI.misc storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32)
    add_test(NAME stage5-ux-telemetry COMMAND stage5-ux-telemetry-test)

    add_executable(stage6-bottleneck-test "${PROJECT_SOURCE_DIR}/tests/stage6_bottleneck.cpp")
    target_link_libraries(stage6-bottleneck-test PRIVATE common lgo.GUI.misc storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32)
    add_test(NAME stage6-bottleneck COMMAND stage6-bottleneck-test)

    add_executable(stage7-journal-gc-test "${PROJECT_SOURCE_DIR}/tests/stage7_journal_gc.cpp")
    target_link_libraries(stage7-journal-gc-test PRIVATE common lgo.GUI.misc storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32)
    add_test(NAME stage7-journal-gc COMMAND stage7-journal-gc-test)

    add_executable(transfer-engine-test "${PROJECT_SOURCE_DIR}/tests/transfer_engine.cpp")
    target_link_libraries(transfer-engine-test PRIVATE common lgo.GUI.misc storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32)
    add_test(NAME transfer-engine COMMAND transfer-engine-test)

    # Throughput under realistic service times; run by tests/bench/run_bench.py, not by ctest.
    add_executable(bench-pipeline "${PROJECT_SOURCE_DIR}/tests/bench/bench_pipeline.cpp")
    target_link_libraries(bench-pipeline PRIVATE common lgo.GUI.misc storage.kernel storage.google storage.http storage.state storage.encode external.curl external.OpenSSL lgo.io ws2_32 psapi winmm)
endif()
