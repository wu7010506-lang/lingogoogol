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

target_link_libraries(
    storage.http.network
    PRIVATE
        common
        $<IF:$<BOOL:${MINGW}>,iphlpapi,Iphlpapi>
        $<IF:$<BOOL:${MINGW}>,ws2_32,Ws2_32>
)
