module;

#include <curl/curl.h>

export module external.curl;

constexpr auto CURLH_HEADER_export{ CURLH_HEADER };
#undef CURLH_HEADER
constexpr auto CURL_GLOBAL_DEFAULT_export{ CURL_GLOBAL_DEFAULT };
#undef CURL_GLOBAL_DEFAULT
constexpr auto CURL_SEEKFUNC_OK_export{ CURL_SEEKFUNC_OK };
#undef CURL_SEEKFUNC_OK
constexpr auto CURL_SOCKET_BAD_export{ CURL_SOCKET_BAD };
#undef CURL_SOCKET_BAD
constexpr auto CURLVERSION_NOW_export{ CURLVERSION_NOW };
#undef CURLVERSION_NOW
constexpr auto CURL_VERSION_HTTP2_export{ CURL_VERSION_HTTP2 };
#undef CURL_VERSION_HTTP2
constexpr auto CURL_VERSION_LIBZ_export{ CURL_VERSION_LIBZ };
#undef CURL_VERSION_LIBZ
constexpr auto CURL_HTTP_VERSION_1_1_export{ CURL_HTTP_VERSION_1_1 };
#undef CURL_HTTP_VERSION_1_1
constexpr auto CURL_HTTP_VERSION_2TLS_export{ CURL_HTTP_VERSION_2TLS };
#undef CURL_HTTP_VERSION_2TLS
constexpr auto CURLPIPE_MULTIPLEX_export{ CURLPIPE_MULTIPLEX };
#undef CURLPIPE_MULTIPLEX

export
{
    using ::CURL;
    using ::CURLM;
    using ::CURLMsg;
    using ::curl_slist;
    using ::curl_header;
    using ::curl_version_info_data;
    using ::curl_off_t;
    using ::curl_socket_t;
    using ::curl_sockaddr;
    using ::curlsocktype;

    using ::CURLcode;
    using enum ::CURLcode;
    using ::CURLHcode;
    using enum ::CURLHcode;
    using ::CURLMcode;
    using enum ::CURLMcode;
    using ::CURLMoption;
    using enum ::CURLMoption;
    using ::curl_infotype;
    using enum ::curl_infotype;
    using ::CURLoption;
    using enum ::CURLoption;
    using ::CURLINFO;
    using enum ::CURLINFO;
    using ::CURLMSG;
    using enum ::CURLMSG;

    using ::curl_global_init;
    using ::curl_global_cleanup;

    using ::curl_easy_init;
    using ::curl_easy_reset;
    using ::curl_easy_cleanup;
    using ::curl_easy_getinfo;
    using ::curl_easy_strerror;
    using ::curl_easy_setopt;
    using ::curl_easy_perform;
    using ::curl_easy_header;
    using ::curl_easy_nextheader;
    using ::curl_getdate;
    using ::curl_version_info;

    using ::curl_multi_init;
    using ::curl_multi_cleanup;
    using ::curl_multi_strerror;
    using ::curl_multi_add_handle;
    using ::curl_multi_perform;
    using ::curl_multi_info_read;
    using ::curl_multi_remove_handle;
    using ::curl_multi_poll;
    using ::curl_multi_setopt;
    using ::curl_multi_wakeup;

    using ::curl_slist_append;
    using ::curl_slist_free_all;
    
    constexpr auto CURLH_HEADER{ CURLH_HEADER_export };
    constexpr auto CURL_GLOBAL_DEFAULT{ CURL_GLOBAL_DEFAULT_export };
    constexpr auto CURL_SEEKFUNC_OK{ CURL_SEEKFUNC_OK_export };
    constexpr auto CURL_SOCKET_BAD{ CURL_SOCKET_BAD_export };
    constexpr auto CURLVERSION_NOW{ CURLVERSION_NOW_export };
    constexpr auto CURL_VERSION_HTTP2{ CURL_VERSION_HTTP2_export };
    constexpr auto CURL_VERSION_LIBZ{ CURL_VERSION_LIBZ_export };
    constexpr auto CURL_HTTP_VERSION_1_1{ CURL_HTTP_VERSION_1_1_export };
    constexpr auto CURL_HTTP_VERSION_2TLS{ CURL_HTTP_VERSION_2TLS_export };
    constexpr auto CURLPIPE_MULTIPLEX{ CURLPIPE_MULTIPLEX_export };
}
