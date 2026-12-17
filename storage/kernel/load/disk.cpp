module;
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
module storage.kernel.load;
import std;
import lgo.io.file;

namespace
{
    auto entry_of(DWORD attributes, DWORD size_high, DWORD size_low, FILETIME time) -> disk_entry_t
    {
        const auto wide = [](DWORD high, DWORD low) { return (static_cast<std::uint64_t>(high) << 32) | low; };
        // Tasks contain std::filesystem::last_write_time(), in nanoseconds since 1970,
        // while Windows counts 100 ns since 1601.
        constexpr std::int64_t epoch{116444736000000000};
        return {(attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0, (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                wide(size_high, size_low),
                (static_cast<std::int64_t>(wide(time.dwHighDateTime, time.dwLowDateTime)) - epoch) * 100};
    }
}

auto native_path(const std::filesystem::path& path) -> std::wstring
{
    auto text = path.wstring();
    if (text.size() < 240 || text.starts_with(L"\\\\?\\")) return text;
    text = std::filesystem::absolute(path).lexically_normal().make_preferred().wstring();
    return text.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + text.substr(2) : L"\\\\?\\" + text;
}

auto system_message(unsigned long code) -> std::string
{
    if (code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL) return "磁碟空間不足";
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return "找不到檔案";
    if (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION) return "正被其他程式使用";
    if (code == ERROR_ACCESS_DENIED) return "沒有權限";
    wchar_t* buffer{};
    const auto length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring result(buffer ? buffer : L"", length);
    LocalFree(buffer);
    while (!result.empty() && result.back() <= L' ') result.pop_back();
    return result.empty() ? std::format("錯誤 {}", code) : lgo::path_utf8(std::filesystem::path{result});
}

auto disk_entry(const std::filesystem::path& path) -> std::expected<disk_entry_t, unsigned long>
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(native_path(path).c_str(), GetFileExInfoStandard, &data))
        return std::unexpected{GetLastError()};
    return entry_of(data.dwFileAttributes, data.nFileSizeHigh, data.nFileSizeLow, data.ftLastWriteTime);
}

auto disk_list(const std::filesystem::path& path) -> std::expected<std::vector<std::filesystem::path>, unsigned long>
{
    std::vector<std::filesystem::path> names;
    WIN32_FIND_DATAW data{};
    const auto search = FindFirstFileExW(native_path(path / L"*").c_str(), FindExInfoBasic, &data,
                                         FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (search == INVALID_HANDLE_VALUE)
    {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) return names;  // an empty drive
        return std::unexpected{error};
    }
    do
    {
        const std::wstring_view name{data.cFileName};
        if (name != L"." && name != L"..") names.emplace_back(name);
    } while (FindNextFileW(search, &data));
    const auto error = GetLastError();
    FindClose(search);
    if (error != ERROR_NO_MORE_FILES) return std::unexpected{error};
    std::ranges::sort(names);
    return names;
}

source_file_t::source_file_t(const std::filesystem::path& path)
: m_handle{CreateFileW(native_path(path).c_str(), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                       0, nullptr)}  // several threads read different parts, so reading ahead is wasted
{
    if (m_handle == INVALID_HANDLE_VALUE) throw source_error_t{GetLastError()};
}

source_file_t::~source_file_t() { CloseHandle(m_handle); }

auto source_file_t::entry() const -> disk_entry_t
{
    BY_HANDLE_FILE_INFORMATION data{};
    if (!GetFileInformationByHandle(m_handle, &data)) throw source_error_t{GetLastError()};
    return entry_of(data.dwFileAttributes, data.nFileSizeHigh, data.nFileSizeLow, data.ftLastWriteTime);
}

auto source_file_t::read(std::uint64_t offset, std::size_t size) const -> std::string
{
    std::string data(size, '\0');
    OVERLAPPED place{};
    place.Offset = static_cast<DWORD>(offset);
    place.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD count{};
    if (!ReadFile(m_handle, data.data(), static_cast<DWORD>(size), &count, &place) && GetLastError() != ERROR_HANDLE_EOF)
        throw source_error_t{GetLastError()};
    if (count != size) throw source_error_t{source_changed};
    return data;
}

source_error_t::source_error_t(unsigned long error)
: std::runtime_error{error == source_changed ? "上傳期間被修改" : system_message(error)}, code{error} {}

auto source_error_t::missing() const -> bool
{
    return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
}
