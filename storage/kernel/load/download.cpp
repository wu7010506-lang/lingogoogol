module;
#include <nlohmann/json.hpp>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
module storage.kernel.load;
import std;
import external.curl;
import lgo.io;
import storage.encode;
import storage.http;
import storage.google;
import storage.state;

// How a download reaches the speed of the line
//
// A folder is a chain of pages that name its files, a file is a chain of pages that name
// its chunks, and a chunk names up to 100 contents of 18,750 bytes. Read one after
// another, the names alone keep a large folder waiting for minutes. The engine asks for
// everything it knows about at once and begins with the first file it hears of:
//
//   GUI thread         hands requests to idle slots, shows progress, writes the journal
//   workers (shared)   decode answers, write contents, request what the answers name
//
// The place of a content in its file follows from its index. Contents are therefore
// written in the order in which they arrive, and nothing waits in memory for another one.
//
// A file bears a temporary name until every byte of it is on the disk. Whatever exists
// under its final name is complete, also after a crash, and needs no record. The journal
// only knows which contents of a large unfinished file are on the disk. Both hold for sure
// after a flush and never before. When the disk reports an error, the task therefore
// starts again from what has been recorded, instead of trusting what it has written.
namespace
{
    using nlohmann::json;
    using clock_type = std::chrono::steady_clock;

    constexpr std::uint64_t content_span{content_size_max_base64};
    constexpr std::uint64_t chunk_contents{100};
    constexpr std::uint64_t chunk_span{content_span * chunk_contents};
    constexpr std::size_t page_chunks{100};
    // Google runs the parts of a batch one after another, so larger ones only take longer.
    constexpr std::size_t batch_parts{10};
    // Contents whose file or chunk has been requested. They are the supply that keeps all
    // slots busy while the names of the next ones are on their way.
    constexpr std::size_t window_contents{12000};
    // Contents that are requested at the same time. More would only queue up in the line.
    constexpr std::size_t window_flight{4000};
    // Files that are known but not started. Larger folders are listed as we go.
    constexpr std::size_t window_files{100000};
    // Answers that wait for a worker. A slow disk must not fill the memory.
    constexpr std::size_t window_answers{64ULL * 1024 * 1024};
    // Requests before a blob counts as missing or damaged.
    constexpr unsigned attempts_max{3};
    // Files that are forced to the disk at once. One flush covers all of them.
    constexpr std::size_t finish_files{64};

    auto divide_up(std::uint64_t value, std::uint64_t by) -> std::uint64_t { return (value + by - 1) / by; }

    auto utf8(const std::wstring& text) -> std::string { return lgo::path_utf8(std::filesystem::path{text}); }

    // Windows limits ordinary paths to about 260 characters.
    auto native(const std::filesystem::path& path) -> std::wstring
    {
        auto text = path.wstring();
        if (text.size() < 240 || text.starts_with(L"\\\\?\\")) return text;
        return text.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + text.substr(2) : L"\\\\?\\" + text;
    }

    // Something is wrong with the disk, not with the data.
    struct disk_error_t : download_io_error_t
    {
        bool general{};  // it concerns the whole disk, not only this file
        disk_error_t(std::string_view action, const std::filesystem::path& path, DWORD code)
        : download_io_error_t{std::format("{}：{}（{}）", action, lgo::path_utf8(path), text(code))},
          general{is_general(code)} {}

        static auto is_general(DWORD code) -> bool
        {
            constexpr std::array<DWORD, 18> codes{
                ERROR_DISK_FULL, ERROR_HANDLE_DISK_FULL, ERROR_DISK_QUOTA_EXCEEDED, ERROR_WRITE_PROTECT,
                ERROR_NOT_READY, ERROR_IO_DEVICE, ERROR_DEVICE_NOT_CONNECTED, ERROR_DEVICE_REMOVED,
                ERROR_NO_SUCH_DEVICE, ERROR_DEV_NOT_EXIST, ERROR_NO_MEDIA_IN_DRIVE, ERROR_WRONG_DISK,
                ERROR_FILE_INVALID, ERROR_BAD_NETPATH, ERROR_NETNAME_DELETED, ERROR_UNEXP_NET_ERR,
                ERROR_NO_SYSTEM_RESOURCES, ERROR_NOT_ENOUGH_MEMORY};
            return std::ranges::contains(codes, code);
        }
        static auto text(DWORD code) -> std::string
        {
            if (code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL) return "磁碟空間不足";
            wchar_t* buffer{};
            const auto length = FormatMessageW(
                FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
            std::wstring result(buffer ? buffer : L"", length);
            LocalFree(buffer);
            while (!result.empty() && result.back() <= L' ') result.pop_back();
            return result.empty() ? std::format("錯誤 {}", code) : utf8(result);
        }
    };

    // Virus scanners and indexers hold new files for a moment. Returns the error that
    // remains after a second, or nothing.
    template <typename action_t>
    auto patiently(action_t action) -> DWORD
    {
        for (DWORD wait{10};; wait *= 2)
        {
            if (action()) return ERROR_SUCCESS;
            const auto error = GetLastError();
            const bool busy = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION ||
                              error == ERROR_ACCESS_DENIED;
            if (!busy || wait > 640) return error;
            Sleep(wait);
        }
    }

    // An open file. Its last user closes it.
    class part_file_t
    {
        std::filesystem::path m_path;
        HANDLE m_handle{};
      public:
        part_file_t(const std::filesystem::path& path, bool existing) : m_path{path}
        {
            const auto error = patiently([&]
            {
                m_handle = CreateFileW(native(path).c_str(), GENERIC_READ | GENERIC_WRITE | DELETE,
                                       FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                       existing ? OPEN_EXISTING : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                return m_handle != INVALID_HANDLE_VALUE;
            });
            if (error) throw disk_error_t{existing ? "無法開啟檔案" : "無法建立檔案", m_path, error};
        }
        part_file_t(const part_file_t&) = delete;
        ~part_file_t() { CloseHandle(m_handle); }

        // Reserves the space, so a full disk is noticed before the work is done.
        auto resize(std::uint64_t size) -> void
        {
            FILE_END_OF_FILE_INFO info{};
            info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
            if (!SetFileInformationByHandle(m_handle, FileEndOfFileInfo, &info, sizeof(info)))
                throw disk_error_t{"無法配置檔案空間", m_path, GetLastError()};
        }
        auto write(std::uint64_t offset, std::string_view data) -> void
        {
            OVERLAPPED place{};
            place.Offset = static_cast<DWORD>(offset);
            place.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD written{};
            if (!WriteFile(m_handle, data.data(), static_cast<DWORD>(data.size()), &written, &place))
                throw disk_error_t{"無法寫入檔案", m_path, GetLastError()};
            if (written != data.size()) throw disk_error_t{"無法寫入檔案", m_path, ERROR_DISK_FULL};
        }
        auto flush() -> void
        {
            if (!FlushFileBuffers(m_handle)) throw disk_error_t{"無法寫入磁碟", m_path, GetLastError()};
        }
        // Hands everything to the disk, which may keep it in its own memory until a file is
        // flushed. Any file will do, so one flush serves many files.
        auto write_back() -> void
        {
            using function_t = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PIO_STATUS_BLOCK);
            static const auto function = reinterpret_cast<function_t>(reinterpret_cast<void*>(
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtFlushBuffersFileEx")));
            constexpr ULONG no_sync{2};
            IO_STATUS_BLOCK status{};
            if (!function || function(m_handle, no_sync, nullptr, 0, &status) < 0) flush();
        }
        // Returns false when another file already has this name.
        auto rename(const std::filesystem::path& path) -> bool
        {
            const auto name = native(path);
            std::vector<std::uint64_t> buffer((sizeof(FILE_RENAME_INFO) + name.size() * sizeof(wchar_t)) / 8 + 1);
            auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
            info->FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
            std::memcpy(info->FileName, name.data(), info->FileNameLength);
            const auto error = patiently([&] { return SetFileInformationByHandle(
                m_handle, FileRenameInfo, info, static_cast<DWORD>(buffer.size() * 8)) != FALSE; });
            if (!error) return true;
            if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) return false;
            throw disk_error_t{"無法命名檔案", path, error};
        }
    };

    struct entry_info_t
    {
        bool directory{};
        std::uint64_t size{};
    };
    auto inspect(const std::filesystem::path& path) -> std::optional<entry_info_t>
    {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(native(path).c_str(), GetFileExInfoStandard, &data)) return std::nullopt;
        return entry_info_t{(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                            (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow};
    }
    auto make_directory(const std::filesystem::path& path) -> void
    {
        if (CreateDirectoryW(native(path).c_str(), nullptr)) return;
        const auto error = GetLastError();
        if (const auto present = inspect(path); present && present->directory) return;
        throw disk_error_t{"無法建立資料夾", path, error};
    }

    auto upper(std::wstring text) -> std::wstring
    {
        CharUpperBuffW(text.data(), static_cast<DWORD>(text.size()));
        return text;
    }
    // Drive accepts any name. Windows does not, and a name must never lead out of its folder.
    auto local_name(std::string_view name) -> std::wstring
    {
        auto text = lgo::utf8_path(name).wstring();
        for (auto& c : text)
            if (c < 32 || std::wstring_view{L"<>:\"/\\|?*"}.contains(c)) c = L'_';
        for (auto i = text.size(); i && (text[i - 1] == L' ' || text[i - 1] == L'.'); --i) text[i - 1] = L'_';
        if (text.empty()) return L"_";
        const auto stem = upper(text.substr(0, text.find(L'.')));
        constexpr std::array<std::wstring_view, 4> devices{L"CON", L"PRN", L"AUX", L"NUL"};
        const bool port = stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
                          stem[3] >= L'0' && stem[3] <= L'9';
        if (port || std::ranges::contains(devices, stem)) text.insert(0, L"_");
        return text;
    }
    // Shorten a name to what a file system accepts, but keep its type.
    auto fit_name(const std::wstring& name, const std::wstring& suffix) -> std::wstring
    {
        constexpr std::size_t length_max{255};
        auto dot = name.rfind(L'.');
        if (dot == std::wstring::npos || !dot || name.size() - dot > 20) dot = name.size();
        const auto type = name.substr(dot);
        auto stem = name.substr(0, std::min(dot, length_max - suffix.size() - type.size()));
        if (!stem.empty() && stem.back() >= 0xD800 && stem.back() < 0xDC00) stem.pop_back();
        return stem + suffix + type;
    }

    auto part_path(const std::filesystem::path& path, const std::string& id) -> std::filesystem::path
    {
        auto name = path.filename().wstring();
        name.resize(std::min<std::size_t>(name.size(), 200));
        if (!name.empty() && name.back() >= 0xD800 && name.back() < 0xDC00) name.pop_back();
        return path.parent_path() / (name + L"." + std::filesystem::path{storage_digest(id).substr(0, 8)}.wstring() + L".part");
    }
    // An unfinished file is useless, unless it can never be finished: then what exists of
    // it may be all that is left.
    auto abandon(const std::filesystem::path& path, const std::string& id, bool lost) -> void
    {
        const auto part = native(part_path(path, id));
        auto kept = path;
        kept += L".incomplete";
        if (!lost || !MoveFileExW(part.c_str(), native(kept).c_str(), 0)) DeleteFileW(part.c_str());
    }
    auto abandon(const std::string& id, const json& record) -> void
    {
        if (record.is_object() && record.contains("path"))
            abandon(lgo::utf8_path(record.at("path").get<std::string>()), id, record.value("lost", std::uint64_t{}) != 0);
    }

    auto readable(std::uint64_t bytes) -> std::string
    { return std::format("{:.2f} GB", static_cast<double>(bytes) / (1024. * 1024. * 1024.)); }

    struct folder_t
    {
        std::filesystem::path path;
        // Windows ignores case, Drive even allows equal names. Only used by the worker
        // that reads the current page of the folder.
        std::set<std::wstring> names;

        auto claim(const std::wstring& name, std::vector<std::wstring>& claimed) -> std::wstring
        {
            for (unsigned copy{1};; ++copy)
            {
                auto result = fit_name(name, copy == 1 ? L"" : L" (" + std::to_wstring(copy) + L")");
                auto key = upper(result);
                if (!names.insert(key).second) continue;
                claimed.push_back(std::move(key));
                return result;
            }
        }
    };

    struct file_t
    {
        std::filesystem::path path;   // final place
        std::string id;
        std::uint64_t size{};
        bool sized{};                 // `size` is known

        // Guarded by the mutex of the engine
        bool entered{};                      // counted in the totals of the task
        std::uint64_t left{};                // chunks that are neither written nor lost
        std::uint64_t lost{};                // chunks that Google does not have
        std::vector<std::uint64_t> written;  // contents that have not been flushed
        index_ranges_t done;                 // contents that are on the disk
        bool dirty{}, recorded{}, flushing{};
        clock_type::time_point flushed{};
        std::atomic_bool broken{};           // given up in this attempt, ignore its answers

        std::mutex mutex;  // Guards the rest. Taken before the mutex of the engine.
        std::shared_ptr<part_file_t> part;
        bool created{};

        auto chunks() const -> std::uint64_t { return divide_up(size, chunk_span); }
        auto chunk_size(std::uint64_t index) const -> std::uint64_t
        { return std::min(chunk_span, size - index * chunk_span); }
        auto contents() const -> std::uint64_t { return divide_up(size, content_span); }
        auto chunk_done(std::uint64_t index) const -> bool
        {
            const auto first = index * chunk_contents;
            return ranges_contain(done, first, std::min(first + chunk_contents, contents()));
        }
        // Chunks from `first` on that are not on the disk.
        auto undone(std::uint64_t first) const -> std::uint64_t
        {
            std::uint64_t result{};
            for (auto index = first; index < chunks(); ++index) result += !chunk_done(index);
            return result;
        }
        // Smaller files are downloaded again after an interruption. Recording every one of
        // them would take longer.
        auto recordable() const -> bool { return size > chunk_span; }
    };

    struct chunk_t
    {
        std::shared_ptr<file_t> file;
        std::uint64_t index{};
        std::atomic_size_t left{};
        std::atomic_bool incomplete{};
    };

    enum class kind_t : std::uint8_t { folder_page, file_page, chunk, content };

    // One blob that has to be read.
    struct object_t
    {
        kind_t kind{};
        std::uint8_t attempts{};
        std::uint32_t weight{};  // contents behind it that count as planned
        std::uint64_t index{};   // first chunk of a page, chunk of a file or content of a chunk
        std::string id{}, account{};
        std::shared_ptr<folder_t> folder{};
        std::shared_ptr<file_t> file{};
        std::shared_ptr<chunk_t> chunk{};
    };
    struct bin_t { std::deque<object_t> names, contents; };

    struct answer_t
    {
        object_t object{};
        std::string body{};
        std::string failure{};  // why there is no body
    };
    enum class work_t : std::uint8_t { answers, settle, discard };
    struct job_t
    {
        std::shared_ptr<download_run_t> run{};
        work_t work{};
        std::vector<answer_t> answers{};
        std::size_t bytes{};
    };

    // What an earlier session left of a file.
    struct leftover_t
    {
        std::optional<entry_info_t> final{};
        std::optional<index_ranges_t> done{};
    };

    // What the answers of one request completed.
    struct outcome_t
    {
        std::uint64_t raw{};
        std::size_t released{};  // contents that no longer count as planned
        std::vector<std::pair<std::shared_ptr<file_t>, std::uint64_t>> contents;
        std::vector<std::shared_ptr<chunk_t>> chunks;
    };

    auto name_of(const json& blob) -> json { return json::parse(blob.at("name").get<std::string>()); }
    auto list_of(const json& blob) -> json
    {
        auto list = json::parse(blob.at("description").get<std::string>());
        if (!list.is_array()) throw std::runtime_error{"索引格式不符"};
        return list;
    }
}

struct download_engine_state_t
{
    std::mutex mutex;
    std::condition_variable_any work, idle;
    std::shared_ptr<request_lanes_t> lanes;
    std::vector<std::shared_ptr<download_run_t>> runs;
    std::deque<job_t> jobs;
    std::size_t waiting{};  // bytes of answers at the workers

    // Contents per request. One is best as long as the slots suffice to fill the line: its
    // answer comes soonest and is certainly compressed. Whether they suffice depends on how
    // long Google takes, so larger requests are tried now and then.
    struct pace_t
    {
        std::size_t parts{1};
        std::size_t parts_before{};  // set while a trial is running
        double rate_before{};
        std::size_t arrived{};
        bool full{true};             // every slot was in use
        clock_type::time_point from{}, next_trial{};
    } pace;
    std::vector<std::jthread> workers;

    explicit download_engine_state_t(std::shared_ptr<request_lanes_t> pool) : lanes{std::move(pool)} {}
    auto loop(std::stop_token stop) -> void;
    auto start_locked() -> void
    {
        if (!workers.empty()) return;
        const auto count = std::clamp(std::thread::hardware_concurrency() / 2, 2U, 6U);
        for (unsigned i{}; i < count; ++i)
            workers.emplace_back([this](std::stop_token stop) { loop(stop); });
    }
    auto push_locked(job_t job) -> void;
    auto pace_locked(std::size_t contents) -> void;
};

struct download_run_t : std::enable_shared_from_this<download_run_t>
{
    std::shared_ptr<download_engine_state_t> engine;
    download_task_t& task;  // GUI thread only
    std::shared_ptr<storage_session_t> session;
    std::shared_ptr<task_journal_t> journal;
    std::shared_ptr<request_control_t> control;
    const bool folder{};
    std::filesystem::path root;
    std::map<std::string, json> saved;  // unfinished files of an earlier session, by ID

    // Guarded by engine->mutex.
    std::map<std::string, bin_t> bins;       // ready to be requested, by account
    std::size_t ready_names{}, ready_contents{};
    std::deque<object_t> folders;            // pages that have not been requested
    std::deque<object_t> soon, later;        // chunks of started files, files that are not started
    std::set<std::string> seen;              // folder pages, against loops
    std::set<std::shared_ptr<file_t>> active;  // have a temporary file
    std::deque<std::shared_ptr<file_t>> complete;  // every chunk is written or lost
    std::deque<std::shared_ptr<file_t>> written;   // handed to the disk, but not flushed
    bool finishing{};                        // a worker takes care of them
    std::vector<std::shared_ptr<file_t>> dirty;  // have to be recorded
    std::vector<std::string> obsolete;       // recorded files that are finished
    std::vector<std::pair<std::string, std::string>> failures;  // path and reason
    std::size_t planned{}, flight{}, jobs{};
    std::uint64_t pages{};                   // folder pages that have not been read
    std::uint64_t files{}, files_left{};
    std::uint64_t bytes{}, bytes_done{}, bytes_unreserved{};
    bool suspended{}, space_checked{};
    bool usable{};                           // the disk has taken a file ...
    unsigned refusals{};                     // ... or not yet
    std::string error;                       // ends this attempt

    std::atomic_bool stopped{}, abandoned{};
    std::atomic_uint64_t received{};

    // GUI thread only.
    bool ended{};  // another attempt starts from the beginning
    std::uint64_t saved_bytes{};
    clock_type::time_point next_checkpoint{}, next_show{};

    download_run_t(std::shared_ptr<download_engine_state_t> state, download_task_t& owner);

    // Workers
    auto work(job_t& job) -> void;
    auto take(answer_t& answer, outcome_t& out) -> void;
    auto handle(answer_t& answer, outcome_t& out) -> void;
    auto read_folder(object_t& at, const json& name, const json& entries) -> void;
    auto read_file(object_t& at, const json& name, const json& ids) -> void;
    auto read_chunk(object_t& at, const json& name, const json& ids, outcome_t& out) -> void;
    auto write(object_t& at, const json& blob, outcome_t& out) -> void;
    auto reject(object_t object, const std::string& reason, outcome_t& out) -> void;
    auto refuse(const std::shared_ptr<file_t>& file, const disk_error_t& failure) -> void;
    auto hopeless(const disk_error_t& failure) -> bool;
    auto look(const file_t& file) const -> leftover_t;
    auto open(const std::shared_ptr<file_t>& file) -> std::shared_ptr<part_file_t>;
    auto close(file_t& file) -> std::shared_ptr<part_file_t>;
    auto flush(const std::shared_ptr<file_t>& file, part_file_t& part) -> void;
    auto finish() -> void;
    auto write_back(const std::shared_ptr<file_t>& file) -> bool;
    auto name_files(const std::vector<std::shared_ptr<file_t>>& files) -> void;
    auto check_space() -> void;
    auto settle() -> void;
    auto discard() -> void;

    // With engine->mutex held
    auto ready_locked(object_t object) -> void
    {
        auto& bin = bins[object.account];
        const bool content = object.kind == kind_t::content;
        ++(content ? ready_contents : ready_names);
        (content ? bin.contents : bin.names).push_back(std::move(object));
    }
    auto plan_locked() -> void;
    auto enter_locked(const std::shared_ptr<file_t>& file, const leftover_t& found) -> bool;
    auto fail_locked(const std::filesystem::path& path, const std::string& reason) -> void;
    auto suspend_locked() -> void;
    auto resume_locked() -> void;
    auto drop_jobs_locked() -> void;

    // GUI thread
    auto receive(google_batch_t& batch, std::vector<object_t>& objects) -> void;
    auto poll() -> void;
    auto checkpoint() -> void;
    auto failure_text() const -> std::string;
};

auto download_engine_state_t::push_locked(job_t job) -> void
{
    ++job.run->jobs;
    waiting += job.bytes;
    jobs.push_back(std::move(job));
    work.notify_one();
}

auto download_engine_state_t::pace_locked(std::size_t contents) -> void
{
    using namespace std::chrono_literals;
    const auto now = clock_type::now();
    if (now < pace.from) return;  // an answer to a request from before the change
    if (now - pace.from > 10s) pace = {.parts = pace.parts, .from = now, .next_trial = pace.next_trial};
    pace.arrived += contents;
    pace.full = pace.full && lanes->idle() <= 1 + lanes->slots() / 16;
    const auto seconds = std::chrono::duration<double>{now - pace.from}.count();
    if (seconds < 2) return;
    const auto rate = static_cast<double>(pace.arrived) / seconds;
    const bool trial = pace.parts_before != 0;
    const auto parts = pace.parts;
    auto next_trial = pace.next_trial;
    auto next = pace_t{.parts = parts};
    if (trial && (!pace.full || rate < pace.rate_before * 1.15))
    {
        next.parts = pace.parts_before;
        next_trial = now + 60s;
    }
    else if (pace.full && now >= next_trial && parts < batch_parts)
    {
        next.parts = std::min(parts * 2, batch_parts);
        next.parts_before = parts;
        next.rate_before = rate;
    }
    next.next_trial = next_trial;
    next.from = next.parts == parts ? now : now + 3s;
    pace = next;
}

auto download_engine_state_t::loop(std::stop_token stop) -> void
{
    while (true)
    {
        job_t job;
        {
            std::unique_lock lock{mutex};
            if (!work.wait(lock, stop, [&] { return !jobs.empty(); })) return;
            job = std::move(jobs.front());
            jobs.pop_front();
        }
        const auto run = job.run;
        const auto bytes = job.bytes;
        try { run->work(job); }
        catch (const std::exception& failure)
        {
            std::lock_guard lock{mutex};
            if (run->error.empty()) run->error = failure.what();
        }
        job = {};
        {
            std::lock_guard lock{mutex};
            waiting -= bytes;
            --run->jobs;
        }
        idle.notify_all();
    }
}

download_run_t::download_run_t(std::shared_ptr<download_engine_state_t> state, download_task_t& owner)
: engine{std::move(state)}, task{owner}, session{owner.m_session}, journal{owner.m_journal}, control{owner.m_control},
  folder{owner.m_folder}
{
    std::error_code failure;
    root = std::filesystem::absolute(lgo::utf8_path(owner.m_name), failure);
    if (failure) root = lgo::utf8_path(owner.m_name);
    root.make_preferred();
    const auto data = journal->data();
    for (const auto& [key, value] : data.items())
        if (key.starts_with("got:")) saved.emplace(key.substr(4), value);
    object_t first{.id = owner.m_pos, .account = session->find_owner(owner.m_pos).value_or(session->address)};
    if (folder)
    {
        first.kind = kind_t::folder_page;
        first.folder = std::make_shared<folder_t>(root);
        pages = 1;
        seen.insert(first.id);
        folders.push_back(std::move(first));
    }
    else
    {
        first.kind = kind_t::file_page;
        first.weight = 1;
        first.file = std::make_shared<file_t>();
        first.file->path = root;
        first.file->id = first.id;
        files = files_left = 1;
        later.push_back(std::move(first));
    }
}

// Moves work towards the slots, in the order in which files can be finished.
auto download_run_t::plan_locked() -> void
{
    for (; !folders.empty() && later.size() < window_files; folders.pop_front())
        ready_locked(std::move(folders.front()));
    for (std::size_t moved{}; moved < 1000 && planned < window_contents; ++moved)
    {
        auto& source = soon.empty() ? later : soon;
        if (source.empty()) return;
        if (!source.front().file->broken)
        {
            planned += source.front().weight;
            ready_locked(std::move(source.front()));
        }
        source.pop_front();
    }
}

auto download_run_t::fail_locked(const std::filesystem::path& path, const std::string& reason) -> void
{
    const auto relative = path.lexically_relative(root);
    failures.emplace_back(lgo::path_utf8(relative.empty() || relative == "." ? path.filename() : relative), reason);
    lgo::log_file("Download incomplete: " + failures.back().first + " (" + reason + ")\n");
}

auto download_run_t::look(const file_t& file) const -> leftover_t
{
    leftover_t result{.final = inspect(file.path)};
    const auto record = saved.find(file.id);
    if (result.final || record == saved.end()) return result;
    const auto part = inspect(part_path(file.path, file.id));
    if (!part || part->directory || part->size != file.size) return result;
    try
    {
        if (record->second.at("size").get<std::uint64_t>() != file.size) return result;
        auto done = record->second.at("done").get<index_ranges_t>();
        std::uint64_t end{};
        for (const auto& [first, last] : done)
        {
            if (first < end || last <= first || last > file.contents()) return result;
            end = last;
        }
        result.done = std::move(done);
    }
    catch (const json::exception&) {}  // it is downloaded again
    return result;
}

// Adds a file of known size to the task. Returns whether it has to be transferred.
auto download_run_t::enter_locked(const std::shared_ptr<file_t>& file, const leftover_t& found) -> bool
{
    file->entered = true;
    bytes += file->size;
    const auto record = saved.find(file->id);
    if (found.final)
    {
        // It only got this name when it was complete.
        --files_left;
        if (!found.final->directory && found.final->size == file->size) bytes_done += file->size;
        else fail_locked(file->path, "已有同名但大小不同的檔案");
        if (record != saved.end()) obsolete.push_back(file->id);
        return false;
    }
    file->recorded = record != saved.end();
    if (found.done)
    {
        file->done = *found.done;
        file->created = true;
        active.insert(file);
        for (const auto& [first, last] : file->done)
            bytes_done += std::min(file->size, last * content_span) - std::min(file->size, first * content_span);
    }
    else bytes_unreserved += file->size;
    return true;
}

auto download_run_t::read_folder(object_t& at, const json& name, const json& entries) -> void
{
    auto& folder = *at.folder;
    if (at.index == 0 && folder.path == root)
    {
        std::error_code error;
        std::filesystem::create_directories(folder.path, error);
        make_directory(folder.path);
    }
    // A page that fails halfway is read again from its beginning.
    std::vector<std::wstring> claimed;
    std::vector<object_t> found;
    std::vector<leftover_t> leftovers;
    std::vector<std::pair<std::filesystem::path, std::string>> refused;
    try
    {
        for (const auto& entry : entries)
        {
            const auto type = entry.at("type").get<std::string>();
            if (type != "folder" && type != "file") throw std::runtime_error{"目錄包含未知的項目類型"};
            object_t object{.id = entry.at("id").get<std::string>(), .account = entry.value("account", at.account)};
            const auto path = folder.path / folder.claim(local_name(entry.at("name").get<std::string>()), claimed);
            if (type == "folder")
            {
                try { make_directory(path); }
                catch (const disk_error_t& failure)
                {
                    if (hopeless(failure)) throw;
                    refused.emplace_back(path, failure.what());
                    continue;
                }
                object.kind = kind_t::folder_page;
                object.folder = std::make_shared<folder_t>(path);
            }
            else
            {
                object.kind = kind_t::file_page;
                object.file = std::make_shared<file_t>();
                object.file->path = path;
                object.file->id = object.id;
                if (const auto size = entry.find("size"); size != entry.end() && size->is_number_unsigned())
                {
                    object.file->size = size->get<std::uint64_t>();
                    object.file->sized = true;
                }
                object.weight = static_cast<std::uint32_t>(
                    std::clamp<std::uint64_t>(divide_up(object.file->size, content_span), 1, chunk_contents));
            }
            leftovers.push_back(object.file && object.file->sized ? look(*object.file) : leftover_t{});
            found.push_back(std::move(object));
        }
        const auto next = name.at("next").get<std::string>();
        if (next != "null")
            found.push_back({.kind = kind_t::folder_page, .index = at.index + 1, .id = next,
                             .account = name.value("next_account", at.account), .folder = at.folder});
    }
    catch (...)
    {
        for (const auto& key : claimed) folder.names.erase(key);
        throw;
    }
    std::lock_guard lock{engine->mutex};
    --pages;
    for (const auto& [path, reason] : refused) fail_locked(path, reason);
    for (std::size_t i{}; i < found.size(); ++i)
    {
        auto& object = found[i];
        if (object.kind == kind_t::folder_page)
        {
            if (!seen.insert(object.id).second)
            {
                fail_locked(object.folder->path, "目錄頁重複出現");
                continue;
            }
            ++pages;
            folders.push_back(std::move(object));
            continue;
        }
        ++files;
        ++files_left;
        if (!object.file->sized || enter_locked(object.file, leftovers[i])) later.push_back(std::move(object));
    }
}

auto download_run_t::read_file(object_t& at, const json& name, const json& ids) -> void
{
    auto& file = *at.file;
    const auto size = name.at("size").get<std::uint64_t>();
    const auto next = name.at("next").get<std::string>();
    const auto owner = name.value("account", at.account);
    const auto chunks = divide_up(size, chunk_span), end = at.index + ids.size();
    if (ids.size() > page_chunks || end > chunks || (next == "null" ? end != chunks : ids.empty()))
        throw std::runtime_error{"檔案索引與大小不符"};
    std::vector<object_t> found;
    found.reserve(ids.size() + 1);
    for (std::size_t i{}; i < ids.size(); ++i)
        found.push_back({.kind = kind_t::chunk, .index = at.index + i, .id = ids[i].get<std::string>(),
                         .account = owner, .file = at.file});
    leftover_t leftover;
    if (!at.index && !file.sized)
    {
        file.size = size;
        file.sized = true;
        leftover = look(file);
        if (std::error_code ignored; !folder) std::filesystem::create_directories(file.path.parent_path(), ignored);
    }

    std::lock_guard lock{engine->mutex};
    if (at.index == 0)
    {
        if (file.size != size)
        {
            file.broken = true;
            --files_left;
            return fail_locked(file.path, "目錄與檔案記載的大小不同");
        }
        if (!file.entered && !enter_locked(at.file, leftover)) return;
        file.left = file.undone(0);
        file.flushed = clock_type::now();
        if (!file.left) complete.push_back(at.file);
    }
    std::erase_if(found, [&](const object_t& object) { return file.chunk_done(object.index); });
    for (auto& object : found)
        object.weight = static_cast<std::uint32_t>(divide_up(file.chunk_size(object.index), content_span));
    // Ask for the next page while there is still work from this one.
    if (next != "null")
        found.insert(found.begin() + static_cast<std::ptrdiff_t>(found.size() / 2),
                     object_t{.kind = kind_t::file_page, .index = end, .id = next,
                              .account = name.value("next_account", at.account), .file = at.file});
    std::ranges::move(found, std::back_inserter(soon));
}

auto download_run_t::read_chunk(object_t& at, const json& name, const json& ids, outcome_t& out) -> void
{
    const auto count = divide_up(at.file->chunk_size(at.index), content_span);
    if (ids.size() != count) throw std::runtime_error{"區塊索引與大小不符"};
    const auto owner = name.value("account", at.account);
    auto chunk = std::make_shared<chunk_t>();
    chunk->file = at.file;
    chunk->index = at.index;
    std::vector<object_t> found;
    found.reserve(ids.size());
    for (std::size_t i{}; i < ids.size(); ++i)
        found.push_back({.kind = kind_t::content, .weight = 1, .index = i, .id = ids[i].get<std::string>(),
                         .account = owner, .chunk = chunk});
    std::lock_guard lock{engine->mutex};
    std::erase_if(found, [&](const object_t& object)
        { return ranges_contain(at.file->done, at.index * chunk_contents + object.index); });
    chunk->left = found.size();
    out.released += at.weight - std::min<std::size_t>(at.weight, found.size());
    for (auto& object : found) ready_locked(std::move(object));
}

auto download_run_t::write(object_t& at, const json& blob, outcome_t& out) -> void
{
    auto& chunk = *at.chunk;
    const auto& file = chunk.file;
    const auto offset = at.index * content_span;
    const auto size = std::min(content_span, file->chunk_size(chunk.index) - offset);
    const auto raw = content_blob_decode(blob);
    if (raw.size() != size) throw std::runtime_error{"內容長度不符"};
    open(file)->write(chunk.index * chunk_span + offset, raw);
    out.raw += size;
    if (file->recordable()) out.contents.emplace_back(file, chunk.index * chunk_contents + at.index);
    if (--chunk.left == 0) out.chunks.push_back(at.chunk);
}

auto download_run_t::handle(answer_t& answer, outcome_t& out) -> void
{
    auto& at = answer.object;
    const auto blob = json::parse(answer.body);
    if (blob.value("id", at.id) != at.id) throw std::runtime_error{"回應與請求不符"};
    if (at.kind == kind_t::content)
    {
        write(at, blob, out);
        ++out.released;
        return;
    }
    const auto name = name_of(blob), list = list_of(blob);
    // The contents of a chunk take over its share of the plan.
    if (at.kind == kind_t::chunk) return read_chunk(at, name, list, out);
    if (at.kind == kind_t::folder_page) read_folder(at, name, list);
    else read_file(at, name, list);
    out.released += at.weight;
}

// A blob is missing or damaged. Everything else is still downloaded.
auto download_run_t::reject(object_t object, const std::string& reason, outcome_t& out) -> void
{
    std::lock_guard lock{engine->mutex};
    if (++object.attempts < attempts_max) return ready_locked(std::move(object));
    out.released += object.weight;
    const auto lose = [&](const std::shared_ptr<file_t>& file, std::uint64_t count)
    {
        if (!file->lost) fail_locked(file->path, reason);
        file->lost += count;
    };
    switch (object.kind)
    {
        case kind_t::folder_page:
            --pages;
            fail_locked(object.folder->path, reason);
            break;
        case kind_t::file_page:
        {
            // The chunks of this page and of all further ones are unknown.
            auto& file = *object.file;
            const auto unknown = file.undone(object.index);
            lose(object.file, std::max<std::uint64_t>(1, unknown));
            file.left = object.index ? file.left - std::min(file.left, unknown) : 0;
            if (!file.left) complete.push_back(object.file);
            break;
        }
        case kind_t::chunk:
            lose(object.file, 1);
            if (--object.file->left == 0) complete.push_back(object.file);
            break;
        case kind_t::content:
            if (!object.chunk->incomplete.exchange(true)) lose(object.chunk->file, 1);
            if (--object.chunk->left == 0) out.chunks.push_back(object.chunk);
            break;
    }
}

// Whether other files would fail as well.
auto download_run_t::hopeless(const disk_error_t& failure) -> bool
{
    if (failure.general || !inspect(folder ? root : root.parent_path())) return true;
    std::lock_guard lock{engine->mutex};
    return !usable && ++refusals >= 3;
}

// The disk does not take a file. The others go on if they can. What was written to this
// one without a flush is not trusted any more, so nothing of it is recorded.
auto download_run_t::refuse(const std::shared_ptr<file_t>& file, const disk_error_t& failure) -> void
{
    if (file) close(*file);
    const bool all = !file || hopeless(failure);
    std::lock_guard lock{engine->mutex};
    if (all)
    {
        if (error.empty()) error = failure.what();
        return;
    }
    if (file->broken.exchange(true)) return;
    --files_left;
    if (!file->lost) fail_locked(file->path, failure.what());
}

auto download_run_t::open(const std::shared_ptr<file_t>& file) -> std::shared_ptr<part_file_t>
{
    std::lock_guard lock{file->mutex};
    if (file->part) return file->part;
    auto part = std::make_shared<part_file_t>(part_path(file->path, file->id), file->created);
    if (!file->created)
    {
        {
            std::lock_guard guard{engine->mutex};
            usable = true;
            active.insert(file);
        }
        if (file->size > content_span) part->resize(file->size);
        file->created = true;
        std::lock_guard guard{engine->mutex};
        bytes_unreserved -= std::min(bytes_unreserved, file->size);
    }
    return file->part = std::move(part);
}

auto download_run_t::close(file_t& file) -> std::shared_ptr<part_file_t>
{
    std::lock_guard lock{file.mutex};
    return std::exchange(file.part, nullptr);
}

// Afterwards the contents that were written so far would survive a power failure.
auto download_run_t::flush(const std::shared_ptr<file_t>& file, part_file_t& part) -> void
{
    std::vector<std::uint64_t> contents;
    {
        std::lock_guard lock{engine->mutex};
        contents.swap(file->written);
    }
    if (!contents.empty()) part.flush();
    std::lock_guard lock{engine->mutex};
    file->flushing = false;
    file->flushed = clock_type::now();
    for (const auto index : contents) ranges_add(file->done, index);
    if (!contents.empty() && !std::exchange(file->dirty, true)) dirty.push_back(file);
}

// Forcing a small file to the disk takes longer than downloading it. Therefore each worker
// hands over its files, but a single one waits for the disk, for all the files that have
// gathered in the meantime.
auto download_run_t::finish() -> void
{
    std::unique_lock lock{engine->mutex};
    while (!complete.empty() && !stopped)
    {
        const auto file = std::move(complete.front());
        complete.pop_front();
        lock.unlock();
        const bool handed = write_back(file);
        lock.lock();
        if (handed) written.push_back(file);
    }
    if (finishing) return;
    finishing = true;
    while (!written.empty() && !stopped)
    {
        const auto end = written.begin() + static_cast<std::ptrdiff_t>(std::min(written.size(), finish_files));
        const std::vector<std::shared_ptr<file_t>> files(written.begin(), end);
        written.erase(written.begin(), end);
        lock.unlock();
        name_files(files);
        lock.lock();
    }
    finishing = false;
}

auto download_run_t::write_back(const std::shared_ptr<file_t>& file) -> bool
{
    if (file->broken) return false;
    try
    {
        if (!file->lost)
        {
            open(file)->write_back();
            return true;
        }
        // Keep what there is, so that another attempt only needs the rest.
        if (const auto part = close(*file)) flush(file, *part);
        std::lock_guard lock{engine->mutex};
        --files_left;
        if (!std::exchange(file->dirty, true)) dirty.push_back(file);
    }
    catch (const disk_error_t& failure) { refuse(file, failure); }
    return false;
}

auto download_run_t::name_files(const std::vector<std::shared_ptr<file_t>>& files) -> void
{
    try { open(files.back())->flush(); }
    catch (const disk_error_t& failure)
    {
        for (const auto& file : files) refuse(file, failure);
        return;
    }
    for (const auto& file : files)
    {
        try
        {
            const bool named = open(file)->rename(file->path);
            close(*file);
            std::lock_guard lock{engine->mutex};
            --files_left;
            if (!named)
            {
                fail_locked(file->path, "下載期間出現了同名檔案");
                continue;
            }
            file->written.clear();
            active.erase(file);
            if (file->recorded) obsolete.push_back(file->id);
        }
        catch (const disk_error_t& failure) { refuse(file, failure); }
    }
}

// Once everything is listed it is certain whether the disk is large enough.
auto download_run_t::check_space() -> void
{
    std::uint64_t needed{};
    {
        std::lock_guard lock{engine->mutex};
        if (pages || space_checked) return;
        space_checked = true;
        needed = bytes_unreserved;
    }
    ULARGE_INTEGER available{};
    const auto place = folder ? root : root.parent_path();
    if (!needed || !GetDiskFreeSpaceExW(native(place).c_str(), &available, nullptr, nullptr) ||
        available.QuadPart >= needed) return;
    std::lock_guard lock{engine->mutex};
    if (error.empty())
        error = std::format("磁碟空間不足：還需要 {}，目前可用 {}", readable(needed), readable(available.QuadPart));
}

// Pause and exit: nothing that is on the disk has to be downloaded again.
auto download_run_t::settle() -> void
{
    std::vector<std::shared_ptr<file_t>> open_files;
    {
        std::lock_guard lock{engine->mutex};
        open_files.assign(active.begin(), active.end());
    }
    for (const auto& file : open_files)
    {
        const auto part = close(*file);
        if (!part || file->broken) continue;
        try { flush(file, *part); }
        catch (const disk_error_t& failure) { refuse(file, failure); }
    }
}

// The user gave up.
auto download_run_t::discard() -> void
{
    std::vector<std::shared_ptr<file_t>> unfinished;
    {
        std::unique_lock lock{engine->mutex};
        engine->idle.wait(lock, [&] { return jobs <= 1; });
        unfinished.assign(active.begin(), active.end());
        active.clear();
    }
    for (const auto& file : unfinished)
    {
        close(*file);
        abandon(file->path, file->id, file->lost != 0);
    }
    // Some of them may not have been listed again yet.
    for (const auto& [id, record] : saved) abandon(id, record);
}

auto download_run_t::take(answer_t& answer, outcome_t& out) -> void
{
    auto& at = answer.object;
    const auto file = at.chunk ? at.chunk->file : at.file;
    if (file && file->broken)
    {
        out.released += at.weight;
        return;
    }
    std::string reason = std::move(answer.failure);
    if (reason.empty())
    {
        try { return handle(answer, out); }
        catch (const disk_error_t& failure)
        {
            out.released += at.weight;
            return refuse(file, failure);
        }
        catch (const std::exception& failure) { reason = std::format("資料損毀：{}", failure.what()); }
    }
    reject(std::move(at), reason, out);
}

auto download_run_t::work(job_t& job) -> void
{
    if (job.work == work_t::settle) return settle();
    if (job.work == work_t::discard) return discard();
    outcome_t out;
    for (auto& answer : job.answers)
    {
        if (stopped) return;
        take(answer, out);
    }
    received.fetch_add(out.raw, std::memory_order_relaxed);
    std::vector<std::shared_ptr<file_t>> due;
    {
        using namespace std::chrono_literals;
        const auto now = clock_type::now();
        std::lock_guard lock{engine->mutex};
        planned -= std::min(planned, out.released);
        bytes_done += out.raw;
        for (const auto& chunk : out.chunks)
            if (!chunk->file->broken && --chunk->file->left == 0) complete.push_back(chunk->file);
        for (const auto& [file, index] : out.contents)
        {
            if (file->broken || !file->left) continue;  // given up or about to get its name
            file->written.push_back(index);
            if (file->flushing || now - file->flushed < 1s) continue;
            file->flushing = true;
            due.push_back(file);
        }
        plan_locked();
    }
    for (const auto& file : due)
    {
        if (stopped) return;
        const auto part = [&] { std::lock_guard lock{file->mutex}; return file->part; }();
        if (!part)
        {
            // It has been closed in the meantime, and flushed or finished before that.
            std::lock_guard lock{engine->mutex};
            file->flushing = false;
            continue;
        }
        try { flush(file, *part); }
        catch (const disk_error_t& failure) { refuse(file, failure); }
    }
    finish();
    check_space();
    const bool late = [&] { std::lock_guard lock{engine->mutex}; return suspended; }();
    if (late) settle();
}

auto download_run_t::suspend_locked() -> void
{
    if (suspended || stopped) return;
    suspended = true;
    engine->push_locked({.run = shared_from_this(), .work = work_t::settle});
}

auto download_run_t::resume_locked() -> void
{
    if (std::exchange(suspended, false)) space_checked = false;
}

auto download_run_t::drop_jobs_locked() -> void
{
    std::erase_if(engine->jobs, [&](const job_t& job)
    {
        if (job.run.get() != this || job.work == work_t::discard) return false;
        engine->waiting -= job.bytes;
        --jobs;
        return true;
    });
}

auto download_run_t::receive(google_batch_t& batch, std::vector<object_t>& objects) -> void
{
    job_t job{.run = shared_from_this()};
    job.answers.reserve(objects.size());
    const auto contents = static_cast<std::size_t>(
        std::ranges::count(objects, kind_t::content, &object_t::kind));
    for (std::size_t i{}; i < objects.size(); ++i)
    {
        const auto& response = batch.response_get(i);
        answer_t answer{.object = std::move(objects[i])};
        if (response.status_code_get() == "404") answer.failure = "雲端找不到資料";
        else answer.body = response.body_get();
        job.bytes += answer.body.size();
        job.answers.push_back(std::move(answer));
    }
    std::lock_guard lock{engine->mutex};
    flight -= std::min(flight, contents);
    if (stopped) return;
    if (contents) engine->pace_locked(contents);
    engine->push_locked(std::move(job));
}

auto download_run_t::checkpoint() -> void
{
    using namespace std::chrono_literals;
    if (abandoned) return;
    journal_change_t change;
    {
        std::lock_guard lock{engine->mutex};
        for (const auto& file : dirty)
        {
            file->dirty = false;
            if (!active.contains(file)) continue;  // finished in the meantime
            file->recorded = true;
            change.fields.emplace_back("got:" + file->id, json{{"size", file->size}, {"done", file->done},
                {"path", lgo::path_utf8(file->path)}, {"lost", file->lost}});
        }
        dirty.clear();
        for (const auto& id : obsolete) change.retire.fields.push_back("got:" + id);
        obsolete.clear();
    }
    if (std::exchange(saved_bytes, task.m_progress) != task.m_progress)
        change.progress.emplace_back("task", json{{"progress", task.m_progress}, {"size", task.m_size}});
    journal->apply_deferred(std::move(change));
    next_checkpoint = clock_type::now() + 500ms;
}

auto download_run_t::failure_text() const -> std::string
{
    std::string names;
    for (std::size_t i{}; i < std::min<std::size_t>(failures.size(), 3); ++i)
        names += std::format("{}{}（{}）", i ? "、" : "", failures[i].first, failures[i].second);
    if (failures.size() > 3) names += "……其餘見記錄檔";
    return std::format("{} 個項目無法還原，其他檔案已完成：{}", failures.size(), names);
}

auto download_run_t::poll() -> void
{
    using namespace std::chrono_literals;
    if (stopped || ended || control->cancelled) return;
    const bool paused = control->paused || control->user_paused;
    std::string failure, note;
    const auto now = clock_type::now();
    const bool show = !paused && now >= next_show;
    bool finished{};
    {
        std::lock_guard lock{engine->mutex};
        if (!paused && !error.empty())
        {
            failure = std::move(error);
            ended = stopped = true;
            drop_jobs_locked();
            engine->push_locked({.run = shared_from_this(), .work = work_t::settle});
        }
        finished = !paused && !ended && !pages && !files_left && !jobs;
        task.m_size = bytes;
        task.m_progress = bytes_done;
        if (show && pages) note = std::format("（讀取目錄中，已找到 {} 個檔案）", files);
        else if (show && folder) note = std::format("（{}/{} 個檔案）", files - files_left, files);
    }
    if (task.m_state) task.m_state->m_download_raw_bytes.fetch_add(received.exchange(0), std::memory_order_relaxed);
    if (now >= next_checkpoint || finished || !failure.empty()) checkpoint();
    if (show)
    {
        next_show = now + 100ms;
        task.m_note = std::move(note);
        download_progress_show(task);
    }
    if (finished)
    {
        if (failures.empty())
            return finish_task(task, task_result_t::completed, "已完成：下載 " + task.m_name);
        // Another attempt only has to fetch what is missing.
        ended = true;
        failure = failure_text();
    }
    if (!failure.empty()) download_fail(task, download_io_error_t{failure});
}

download_engine_t::download_engine_t(std::shared_ptr<request_lanes_t> lanes)
: m_state{std::make_shared<download_engine_state_t>(std::move(lanes))} {}

download_engine_t::~download_engine_t()
{
    {
        // Tasks may outlive the engine, but nobody works for them any more.
        std::lock_guard lock{m_state->mutex};
        for (const auto& run : m_state->runs)
        {
            run->stopped = true;
            run->drop_jobs_locked();
        }
    }
    for (auto& worker : m_state->workers) worker.request_stop();
    m_state->workers.clear();
    m_state->runs.clear();
}

auto download_engine_t::suspend(const std::shared_ptr<request_control_t>& control) -> void
{
    std::lock_guard lock{m_state->mutex};
    for (const auto& run : m_state->runs)
        if (run->control == control) run->suspend_locked();
}

auto download_engine_t::cancel(const std::shared_ptr<request_control_t>& control, bool discard) -> void
{
    std::lock_guard lock{m_state->mutex};
    for (const auto& run : m_state->runs)
    {
        if (run->control != control) continue;
        run->stopped = true;
        run->drop_jobs_locked();
        if (discard && !run->abandoned.exchange(true))
            m_state->push_locked({.run = run, .work = work_t::discard});
    }
}

auto download_run_busy(const download_task_t& task) -> bool
{
    if (!task.m_run) return false;
    std::lock_guard lock{task.m_run->engine->mutex};
    return task.m_run->jobs != 0;
}

auto download_run_poll(download_task_t& task) -> void
{
    if (const auto run = task.m_run) run->poll();
}

auto download_run_stop(download_task_t& task) noexcept -> void
{
    const auto run = std::exchange(task.m_run, nullptr);
    if (!run) return;
    try
    {
        auto& engine = *run->engine;
        {
            std::unique_lock lock{engine.mutex};
            run->stopped = true;
            run->drop_jobs_locked();
            engine.idle.wait(lock, [&] { return run->jobs == 0; });
            std::erase(engine.runs, run);
        }
        run->settle();
        run->checkpoint();
    }
    catch (const std::exception& error) { lgo::log_file("Download stop: " + std::string{error.what()} + "\n"); }
}

auto download_discard_saved(task_journal_t& journal) -> void
{
    const auto data = journal.data();
    for (const auto& [key, value] : data.items())
        if (key.starts_with("got:")) abandon(key.substr(4), value);
}

auto download_engine_t::begin(load_state_t& state, curl_multi_worker_t& multi, curl_easy_t& easy,
                              download_task_t& task) -> bool
{
    if (task.m_run && task.m_run->ended)
    {
        // Another attempt lists everything again and finds most of it on the disk.
        download_run_stop(task);
        task.m_journal->flush();
    }
    if (!task.m_run)
    {
        task.m_run = std::make_shared<download_run_t>(m_state, task);
        std::lock_guard lock{m_state->mutex};
        m_state->start_locked();
        m_state->runs.push_back(task.m_run);
    }
    const auto run = task.m_run;
    run->poll();
    if (task.m_result != task_result_t::active || task.m_control->paused) return false;

    std::vector<object_t> objects;
    std::string address;
    std::shared_ptr<request_lanes_t::lane_t> lane;
    const auto limit = state.m_settings.batch_request
        ? std::clamp<std::size_t>(state.m_settings.batch_size, 1, batch_parts) : std::size_t{1};
    {
        auto& engine = *m_state;
        std::lock_guard lock{engine.mutex};
        run->resume_locked();
        run->plan_locked();
        auto take = [&](std::deque<object_t> bin_t::* kind, std::size_t& ready, std::size_t target)
        {
            std::pair<std::size_t, std::size_t> best_key;
            std::deque<object_t>* best{};
            for (auto& [candidate, bin] : run->bins)
            {
                auto& waiting = bin.*kind;
                if (waiting.empty()) continue;
                if (!run->session->accounts.contains(candidate))
                {
                    job_t job{.run = run};
                    for (auto& object : waiting)
                        job.answers.push_back({.object = std::move(object), .failure = "服務帳戶未加入此空間：" + candidate});
                    ready -= waiting.size();
                    waiting.clear();
                    engine.push_locked(std::move(job));
                    continue;
                }
                const auto used = engine.lanes->used(candidate);
                if (!used) continue;
                const std::pair key{*used, std::numeric_limits<std::size_t>::max() - waiting.size()};
                if (best && key >= best_key) continue;
                best = &waiting;
                best_key = key;
                address = candidate;
            }
            if (!best) return;
            const auto count = std::min(target, best->size());
            const auto end = best->begin() + static_cast<std::ptrdiff_t>(count);
            objects.assign(std::make_move_iterator(best->begin()), std::make_move_iterator(end));
            best->erase(best->begin(), end);
            ready -= count;
            lane = engine.lanes->take(address);
        };
        if (run->ready_names)
        {
            // Nothing can be written before its name is known: use every free slot.
            const auto share = divide_up(run->ready_names, engine.lanes->idle());
            take(&bin_t::names, run->ready_names, std::clamp<std::size_t>(share, 1, limit));
        }
        if (objects.empty() && run->ready_contents && run->flight < window_flight && engine.waiting < window_answers)
        {
            take(&bin_t::contents, run->ready_contents, std::min(engine.pace.parts, limit));
            run->flight += objects.size();
        }
    }
    if (objects.empty()) return false;

    easy.m_account_context = run->session->accounts.at(address);
    // Saved answers are not needed: what they contained is on the disk, and the rest can
    // be requested again.
    easy.m_journal.reset();
    google_batch_t batch{std::move(easy)};
    for (std::size_t i{}; i < objects.size(); ++i)
    {
        blob_get(batch, objects[i].id, "id,name,description");
        batch.response_allow_missing(i);
    }
    if (objects.size() == 1) batch.method_single();
    else
    {
        batch.path_set("/drive/v3");
        batch.method_post();
    }
    auto* key{batch.interface_get()};
    state.m_end_leases.emplace(key, load_state_t::end_lease_t{
        {}, run->control, 0, [lane] { lane->hold(false); }, [lane] { lane->hold(true); return true; }});
    state.m_end.emplace(key, [run, lane, objects = std::make_shared<std::vector<object_t>>(std::move(objects))]
        (std::unique_ptr<curl_easy_t>& finished)
        {
            lane->hold(false);
            run->receive(dynamic_cast<google_batch_t&>(*finished), *objects);
        });
    multi.add(std::move(batch));
    return true;
}
