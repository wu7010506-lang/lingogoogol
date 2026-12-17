module;

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

export module external.Windows;

using REFIID_export = REFIID;
#undef REFIID

constexpr auto S_OK_export{ S_OK };
#undef S_OK
constexpr auto CP_UTF8_export{ CP_UTF8 };
#undef CP_UTF8
constexpr auto MB_ERR_INVALID_CHARS_export{ MB_ERR_INVALID_CHARS };
#undef MB_ERR_INVALID_CHARS
constexpr auto WC_ERR_INVALID_CHARS_export{ WC_ERR_INVALID_CHARS };
#undef WC_ERR_INVALID_CHARS

constexpr auto INVALID_FILE_ATTRIBUTES_export{ INVALID_FILE_ATTRIBUTES };
#undef INVALID_FILE_ATTRIBUTES
constexpr auto FILE_ATTRIBUTE_REPARSE_POINT_export{ FILE_ATTRIBUTE_REPARSE_POINT };
#undef FILE_ATTRIBUTE_REPARSE_POINT
constexpr auto ERROR_FILE_NOT_FOUND_export{ ERROR_FILE_NOT_FOUND };
#undef ERROR_FILE_NOT_FOUND
constexpr auto ERROR_PATH_NOT_FOUND_export{ ERROR_PATH_NOT_FOUND };
#undef ERROR_PATH_NOT_FOUND

constexpr auto MB_OK_export{ MB_OK };
#undef MB_OK
constexpr auto MB_ICONERROR_export{ MB_ICONERROR };
#undef MB_ICONERROR

export
{
    using ::BYTE;
    using ::DWORD;
    using ::ULONG;
    using ::HRESULT;
    using ::HINSTANCE;
    using ::PWSTR;
    using ::LPCSTR;
    using ::LPWSTR;
    using ::FILETIME;
    using ::SYSTEMTIME;
    
    using REFIID = REFIID_export;

    using ::MultiByteToWideChar;
    using ::WideCharToMultiByte;
    using ::OutputDebugStringW;
    using ::MessageBoxW;
    using ::GetModuleHandleW;
    using ::GetModuleFileNameW;
    using ::GetProcAddress;
    using ::GetLastError;
    using ::GetFileAttributesW;
    using ::FileTimeToSystemTime;
    
    constexpr auto MB_OK{ MB_OK_export };
    constexpr auto MB_ICONERROR{ MB_ICONERROR_export };
    constexpr auto S_OK{ S_OK_export };
    constexpr auto CP_UTF8{ CP_UTF8_export };
    constexpr auto MB_ERR_INVALID_CHARS{ MB_ERR_INVALID_CHARS_export };
    constexpr auto WC_ERR_INVALID_CHARS{ WC_ERR_INVALID_CHARS_export };
    constexpr auto INVALID_FILE_ATTRIBUTES{ INVALID_FILE_ATTRIBUTES_export };
    constexpr auto FILE_ATTRIBUTE_REPARSE_POINT{ FILE_ATTRIBUTE_REPARSE_POINT_export };
    constexpr auto ERROR_FILE_NOT_FOUND{ ERROR_FILE_NOT_FOUND_export };
    constexpr auto ERROR_PATH_NOT_FOUND{ ERROR_PATH_NOT_FOUND_export };
}
