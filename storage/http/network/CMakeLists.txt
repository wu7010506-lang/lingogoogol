add_library(storage.http.network STATIC)

target_sources(
    storage.http.network
    PUBLIC
        FILE_SET CXX_MODULES
        FILES
            .cppm
    PRIVATE
        .cpp
)

if(LGO_BUILD_CONTENT_TESTS)
    add_executable(network-test "${PROJECT_SOURCE_DIR}/tests/network.cpp")
    target_link_libraries(network-test PRIVATE common storage.http.network)
    add_test(NAME network COMMAND network-test)
endif()

target_link_libraries(
    storage.http.network
    PRIVATE
        common
        $<IF:$<BOOL:${MINGW}>,iphlpapi,Iphlpapi>
        $<IF:$<BOOL:${MINGW}>,ws2_32,Ws2_32>
)
