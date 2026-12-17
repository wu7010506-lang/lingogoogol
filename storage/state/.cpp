module;
#include <nlohmann/json.hpp>
#include <winsock2.h>
#include <windows.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
module storage.state;
import std;

namespace
{
    std::mutex index_mutex;

    // A single worker owns only paths, never task objects or GUI state. In
    // particular, destroying a completed row must not join a per-task future
    // and move a long directory deletion back onto the GUI thread.
    class journal_cleanup_t
    {
        std::mutex m_mutex;
        std::condition_variable_any m_ready;
        std::deque<std::filesystem::path> m_paths;
        // Declared last so jthread stops/joins before its queue and locks die.
        // Drain queued paths on normal exit; an interrupted deletion only
        // leaves unindexed cache files, never a resumable completed task.
        std::jthread m_worker{[this](std::stop_token stop)
        {
            for (;;)
            {
                std::unique_lock lock{m_mutex};
                m_ready.wait(lock,stop,[this] { return !m_paths.empty(); });
                if (m_paths.empty()) return;
                auto path=std::move(m_paths.front());
                m_paths.pop_front();
                lock.unlock();
                std::error_code error;
                std::filesystem::remove_all(path,error);
                // A locked cache can remain orphaned. It must not turn an
                // already durable successful transfer into a failed task.
                if (error)
                    OutputDebugStringW((L"Cannot remove completed task cache: "+path.wstring()+
                                        L" (Windows error "+std::to_wstring(error.value())+L")\n").c_str());
            }
        }};

      public:
        auto add(std::filesystem::path path) -> void
        {
            {
                std::lock_guard lock{m_mutex};
                m_paths.push_back(std::move(path));
            }
            m_ready.notify_one();
        }
    };

    auto journal_cleanup() -> journal_cleanup_t&
    {
        static journal_cleanup_t cleanup;
        return cleanup;
    }

    auto update_index(const std::string& id, bool present) -> void
    {
        std::lock_guard lock{index_mutex};
        auto index = nlohmann::json::array();
        if (std::filesystem::exists("task"))
            index = nlohmann::json::parse(storage_read("task"));
        if (!index.is_array())
            throw std::runtime_error{"Invalid task index; original file was preserved."};
        std::erase_if(index.get_ref<nlohmann::json::array_t&>(),
                      [&](const auto& entry) { return entry == id; });
        if (present)
            index.push_back(id);
        storage_atomic_write("task", index.dump());
    }
} // namespace
auto storage_flush_file(const std::filesystem::path& path) -> void
{
    const auto handle{CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error{"Cannot flush download: " + path.string()};
    const auto ok{FlushFileBuffers(handle)};
    CloseHandle(handle);
    if (!ok)
        throw std::runtime_error{"Cannot flush download: " + path.string()};
}
auto storage_read(const std::filesystem::path& path) -> std::string
{
    const auto handle{CreateFileW(path.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error{"Cannot read: " + path.string()};
    struct close_t { HANDLE handle; ~close_t() { CloseHandle(handle); } } close{handle};
    std::string out;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(handle, &size) && size.QuadPart > 0 && size.QuadPart <= 64LL * 1024 * 1024)
        out.reserve(static_cast<std::size_t>(size.QuadPart));
    char buffer[65536];
    while (true)
    {
        DWORD got{};
        if (!ReadFile(handle, buffer, sizeof(buffer), &got, nullptr))
            throw std::runtime_error{"Cannot read: " + path.string()};
        if (got == 0) break;
        out.append(buffer, got);
    }
    return out;
}
auto storage_rewrite_tail(const std::filesystem::path& path, std::uint64_t offset,
                          std::string_view tail) -> void
{
    const auto handle=CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,
                                 OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (handle==INVALID_HANDLE_VALUE) throw std::runtime_error{"Cannot edit queue: "+path.string()};
    struct close_t { HANDLE handle; ~close_t() { CloseHandle(handle); } } close{handle};
    LARGE_INTEGER position;
    position.QuadPart=static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(handle,position,nullptr,FILE_BEGIN))
        throw std::runtime_error{"Cannot seek queue: "+path.string()};
    while (!tail.empty())
    {
        DWORD written{};
        const auto count=static_cast<DWORD>(std::min<std::size_t>(tail.size(),0x40000000));
        if (!WriteFile(handle,tail.data(),count,&written,nullptr) || !written)
            throw std::runtime_error{"Cannot write queue tail: "+path.string()};
        tail.remove_prefix(written);
    }
    if (!SetEndOfFile(handle) || !FlushFileBuffers(handle))
        throw std::runtime_error{"Cannot flush queue tail: "+path.string()};
}
auto storage_atomic_write(const std::filesystem::path& path, std::string_view content) -> void
{
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path());
    auto temporary{path};
    temporary += ".tmp";
    const auto handle{CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error{"Cannot create checkpoint: " + path.string()};
    bool ok{true};
    while (!content.empty())
    {
        DWORD written{};
        const auto count{static_cast<DWORD>(std::min<std::size_t>(content.size(), 0x40000000))};
        if (!WriteFile(handle, content.data(), count, &written, nullptr) || written == 0)
        {
            ok = false;
            break;
        }
        content.remove_prefix(written);
    }
    if (ok)
        ok = FlushFileBuffers(handle);
    CloseHandle(handle);
    if (!ok) throw std::runtime_error{"Cannot flush checkpoint: " + path.string()};
    // External readers may omit FILE_SHARE_DELETE. Keep the old checkpoint
    // intact and tolerate short sharing/antivirus locks during atomic replace.
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds{2};
    while (!MoveFileExW(temporary.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        const auto error=GetLastError();
        if ((error!=ERROR_SHARING_VIOLATION && error!=ERROR_LOCK_VIOLATION && error!=ERROR_ACCESS_DENIED) ||
            std::chrono::steady_clock::now()>=deadline)
            throw std::runtime_error{"Cannot save checkpoint: "+path.string()+" (Windows error "+std::to_string(error)+")"};
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
}
auto storage_digest(std::string_view content) -> std::string
{
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(content.data()), content.size(), digest);
    std::string result;
    for (auto byte : digest)
        result += std::format("{:02x}", byte);
    return result;
}

storage_sha256_t::storage_sha256_t() : m_ctx{EVP_MD_CTX_new()}
{
    if (!m_ctx) throw std::runtime_error{"Cannot allocate SHA-256 context."};
    reset();
}
storage_sha256_t::~storage_sha256_t()
{
    if (m_ctx) EVP_MD_CTX_free(static_cast<EVP_MD_CTX*>(m_ctx));
}
storage_sha256_t::storage_sha256_t(const storage_sha256_t& other) : m_ctx{EVP_MD_CTX_new()}
{
    if (!m_ctx) throw std::runtime_error{"Cannot allocate SHA-256 context."};
    if (EVP_MD_CTX_copy_ex(static_cast<EVP_MD_CTX*>(m_ctx), static_cast<const EVP_MD_CTX*>(other.m_ctx)) != 1)
    {
        EVP_MD_CTX_free(static_cast<EVP_MD_CTX*>(m_ctx));
        m_ctx = nullptr;
        throw std::runtime_error{"Cannot copy SHA-256 context."};
    }
}
storage_sha256_t::storage_sha256_t(storage_sha256_t&& other) noexcept
: m_ctx{std::exchange(other.m_ctx, nullptr)} {}
auto storage_sha256_t::operator=(const storage_sha256_t& other) -> storage_sha256_t&
{
    if (this == &other) return *this;
    storage_sha256_t copy{other};
    std::swap(m_ctx, copy.m_ctx);
    return *this;
}
auto storage_sha256_t::operator=(storage_sha256_t&& other) noexcept -> storage_sha256_t&
{
    if (this == &other) return *this;
    if (m_ctx) EVP_MD_CTX_free(static_cast<EVP_MD_CTX*>(m_ctx));
    m_ctx = std::exchange(other.m_ctx, nullptr);
    return *this;
}
auto storage_sha256_t::reset() -> void
{
    if (!m_ctx) m_ctx = EVP_MD_CTX_new();
    if (!m_ctx || EVP_DigestInit_ex(static_cast<EVP_MD_CTX*>(m_ctx), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error{"Cannot initialize SHA-256 context."};
}
auto storage_sha256_t::update(std::string_view data) -> void
{
    if (data.empty()) return;
    if (!m_ctx || EVP_DigestUpdate(static_cast<EVP_MD_CTX*>(m_ctx), data.data(), data.size()) != 1)
        throw std::runtime_error{"Cannot update SHA-256 context."};
}
auto storage_sha256_t::update_file_prefix(const std::filesystem::path& path, std::uint64_t bytes) -> void
{
    if (bytes == 0) return;
    const auto handle = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error{"Cannot open file for SHA-256 check: " + path.string()};
    struct close_t { HANDLE h; ~close_t() { CloseHandle(h); } } closer{handle};
    std::vector<char> buf(65536);
    std::uint64_t remaining = bytes;
    while (remaining > 0)
    {
        const auto to_read = static_cast<DWORD>(std::min<std::uint64_t>(remaining, buf.size()));
        DWORD got{};
        if (!ReadFile(handle, buf.data(), to_read, &got, nullptr))
            throw std::runtime_error{"Cannot read file for SHA-256 check: " + path.string()};
        if (got == 0)
            throw std::runtime_error{"File shorter than expected SHA-256 prefix: " + path.string()};
        update(std::string_view{buf.data(), got});
        remaining -= got;
    }
}
auto storage_sha256_t::hex() const -> std::string
{
    if (!m_ctx) throw std::runtime_error{"Uninitialized SHA-256 context."};
    EVP_MD_CTX* tmp = EVP_MD_CTX_new();
    if (!tmp) throw std::runtime_error{"Cannot allocate SHA-256 snapshot."};
    struct guard_t { EVP_MD_CTX* ctx; ~guard_t() { EVP_MD_CTX_free(ctx); } } guard{tmp};
    if (EVP_MD_CTX_copy_ex(tmp, static_cast<const EVP_MD_CTX*>(m_ctx)) != 1)
        throw std::runtime_error{"Cannot copy SHA-256 snapshot."};
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digest_len{};
    if (EVP_DigestFinal_ex(tmp, digest, &digest_len) != 1)
        throw std::runtime_error{"Cannot finalize SHA-256 snapshot."};
    std::string result;
    result.reserve(digest_len * 2);
    for (unsigned int i{}; i < digest_len; ++i)
        result += std::format("{:02x}", digest[i]);
    return result;
}
auto storage_file_prefix_sha256(const std::filesystem::path& path, std::uint64_t bytes) -> std::string
{
    storage_sha256_t hasher;
    hasher.update_file_prefix(path, bytes);
    return hasher.hex();
}
auto storage_settings_t::parse_http_log_codes(std::string_view text) -> std::set<long>
{
    std::set<long> codes;
    while (!text.empty())
    {
        const auto end = text.find_first_of(", \t\r\n");
        const auto token = text.substr(0, end);
        if (!token.empty())
        {
            long code{};
            const auto [last, error] = std::from_chars(token.data(), token.data() + token.size(), code);
            if (error != std::errc{} || last != token.data() + token.size())
                throw std::runtime_error{"HTTP 狀態碼須為可表示的整數，以逗號或空白分隔；留空停用"};
            codes.insert(code);
        }
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    return codes;
}
auto storage_settings_t::parse_worker_count(std::string_view text) -> std::size_t
{
    std::size_t count{};
    const auto [end,error] = std::from_chars(text.data(),text.data()+text.size(),count);
    if (error!=std::errc{} || end!=text.data()+text.size() || !count)
        throw std::runtime_error{"worker 數量必須是有效的正整數"};
    return count;
}

auto storage_settings_t::parse_batch_size(std::string_view text) -> std::size_t
{
    std::size_t count{};
    const auto [end,error] = std::from_chars(text.data(),text.data()+text.size(),count);
    if (error!=std::errc{} || end!=text.data()+text.size() || count<1 || count>100)
        throw std::runtime_error{"batch_size 必須是 1 到 100 的整數"};
    return count;
}

auto storage_settings_t::load() -> storage_settings_t
{
    storage_settings_t result;
    if (!std::filesystem::exists("settings.json"))
        return result;
    const auto data = nlohmann::json::parse(storage_read("settings.json"));
    result.logfile_path = data.value("logfile_path", result.logfile_path);
    result.font_path = data.value("font_path", result.font_path);
    result.account_path = data.value("account_path", result.account_path);
    result.root_path = data.value("root_path", result.root_path);
    for (const auto& space : data.value("spaces", nlohmann::json::array()))
        result.spaces.push_back({space.at("id"),space.at("name"),
            space.at("accounts").get<std::vector<std::string>>(),space.at("signed_in")});
    result.selected_space = data.value("selected_space",std::string{});
    result.http_log_codes = data.value("http_log_codes", std::string{});
    parse_http_log_codes(result.http_log_codes);
    result.batch_request = data.value("batch_request", true);
    result.batch_gzip = data.value("batch_gzip", false);
    result.content_zstd = data.value("content_zstd", false);
    // Parse the JSON representation as an integer too: typed JSON conversion
    // to size_t would silently wrap negative values and truncate decimals.
    result.worker_count = parse_worker_count(data.value("worker_count",nlohmann::json(64)).dump());
    result.batch_size = parse_batch_size(data.value("batch_size",nlohmann::json(100)).dump());
    result.network_retries = data.value("network_retries", -1);
    if (result.network_retries < -1)
        throw std::runtime_error{"Network retries must be nonnegative or -1 (unlimited)."};
    return result;
}
auto storage_settings_t::save() const -> void
{
    parse_http_log_codes(http_log_codes);
    if (!worker_count) throw std::runtime_error{"worker 數量必須大於零"};
    if (batch_size<1 || batch_size>100) throw std::runtime_error{"batch_size 必須是 1 到 100 的整數"};
    auto data = nlohmann::json{{"logfile_path", logfile_path},
                                                         {"http_log_codes", http_log_codes},
                                                         {"font_path", font_path},
                                                         {"account_path", account_path},
                                                         {"root_path", root_path},
                                                         {"network_retries", network_retries},
                                                         {"batch_request", batch_request},
                                                         {"batch_gzip", batch_gzip},
                                                         {"content_zstd", content_zstd},
                                                         {"batch_size", batch_size},
                                                         {"worker_count", worker_count}};
    data["spaces"] = nlohmann::json::array();
    for (const auto& space : spaces)
        data["spaces"].push_back({{"id",space.id},{"name",space.name},
            {"accounts",space.accounts},{"signed_in",space.signed_in}});
    data["selected_space"] = selected_space;
    storage_atomic_write("settings.json",data.dump(2));
}
auto request_control_t::fail(std::string reason) -> void
{
    std::lock_guard lock{mutex};
    error = std::move(reason);
    paused = true;
}
auto request_control_t::retry() -> void
{
    std::lock_guard lock{mutex};
    error.clear();
    ++epoch;
    paused = false;
}
auto request_control_t::reason() const -> std::string
{
    std::lock_guard lock{mutex};
    return error;
}

task_journal_t::task_journal_t(std::filesystem::path path, nlohmann::json intent)
    : m_path{std::move(path)}, m_data(std::move(intent)), m_last_flush{std::chrono::steady_clock::now()}
{
    m_initial_saved=std::filesystem::exists(m_path/"state");
    if (!m_initial_saved) return;
    m_snapshot_seq = m_data.value<std::uint64_t>("last_seq", 0);
    m_next_record = m_snapshot_seq;
    if (m_data.contains("create_intents") && m_data.at("create_intents").is_object())
        for (const auto& [id, unused] : m_data.at("create_intents").items())
            m_restored_intents.insert(id);
    std::vector<std::filesystem::path> records;
    for (const auto& entry : std::filesystem::directory_iterator{m_path})
        if (entry.path().extension()==".record") records.push_back(entry.path());
    std::ranges::sort(records);
    for (const auto& record : records)
    {
        const auto stem=record.stem().string();
        std::uint64_t sequence{};
        const auto [end,error]=std::from_chars(stem.data(),stem.data()+stem.size(),sequence);
        if (error!=std::errc{} || end!=stem.data()+stem.size())
            throw std::runtime_error{"Invalid task record sequence: "+record.string()};
        if (sequence < m_snapshot_seq)
        {
            std::error_code ignore;
            std::filesystem::remove(record, ignore);
            continue;
        }
        if (sequence != m_next_record)
            throw std::runtime_error{"Invalid task record sequence: "+record.string()};
        const auto changes=nlohmann::json::parse(storage_read(record));
        if (changes.contains("fields"))
            for (const auto& [key,value] : changes.at("fields").items()) m_data[key]=value;
        if (changes.contains("allocations"))
            for (const auto& [key,value] : changes.at("allocations").items()) m_data["allocations"][key]=value;
        if (changes.contains("routing"))
            for (const auto& [kind,entries] : changes.at("routing").items())
                for (const auto& [id,value] : entries.items()) m_data["routing"][kind][id]=value;
        if (changes.contains("confirmed_blobs") && changes.at("confirmed_blobs").is_object())
            for (const auto& [id,value] : changes.at("confirmed_blobs").items())
                m_data["confirmed_blobs"][id]=value;
        if (changes.contains("create_intents") && changes.at("create_intents").is_object())
            for (const auto& [id,value] : changes.at("create_intents").items())
            {
                m_data["create_intents"][id]=value;
                m_restored_intents.insert(id);
            }
        if (changes.contains("retire") && changes.at("retire").is_object())
        {
            const auto& retire = changes.at("retire");
            auto erase_from_obj = [](nlohmann::json& root, const char* section, const nlohmann::json& keys)
            {
                if (!keys.is_array() || !root.contains(section) || !root.at(section).is_object())
                    return;
                auto& obj = root.at(section);
                for (const auto& k : keys)
                    if (k.is_string()) obj.erase(k.get_ref<const std::string&>());
            };
            if (retire.contains("create_intents") && retire.at("create_intents").is_array())
            {
                erase_from_obj(m_data, "create_intents", retire.at("create_intents"));
                for (const auto& k : retire.at("create_intents"))
                    if (k.is_string()) m_restored_intents.erase(k.get_ref<const std::string&>());
            }
            if (retire.contains("confirmed_blobs"))
                erase_from_obj(m_data, "confirmed_blobs", retire.at("confirmed_blobs"));
            if (retire.contains("allocations"))
                erase_from_obj(m_data, "allocations", retire.at("allocations"));
            if (retire.contains("routing") && retire.at("routing").is_array() &&
                m_data.contains("routing") && m_data.at("routing").is_object())
            {
                erase_from_obj(m_data.at("routing"), "owners", retire.at("routing"));
                erase_from_obj(m_data.at("routing"), "kinds", retire.at("routing"));
            }
            if (retire.contains("fields") && retire.at("fields").is_array() && m_data.is_object())
            {
                for (const auto& k : retire.at("fields"))
                    if (k.is_string()) m_data.erase(k.get_ref<const std::string&>());
            }
        }
        ++m_next_record;
    }
}
task_journal_t::~task_journal_t()
{
    try { flush(); } catch (...) {}
}
auto task_journal_t::set_coalesce_policy(std::size_t max_events, std::chrono::milliseconds max_age) -> void
{
    std::lock_guard lock{m_mutex};
    m_coalesce_limit = max_events;
    m_coalesce_window = max_age;
}
auto task_journal_t::set_compaction_threshold(std::size_t record_count) -> void
{
    std::lock_guard lock{m_mutex};
    m_compaction_threshold = record_count;
    m_compaction_next_retry_seq = 0;
    m_compaction_fail_streak = 0;
}
auto task_journal_t::has_pending_retire_locked() const -> bool
{
    return !m_pending_retire_intents.empty() || !m_pending_retire_confirmed.empty() ||
           !m_pending_retire_allocations.empty() || !m_pending_retire_routing.empty() ||
           !m_pending_retire_fields.empty();
}
auto task_journal_t::compact_locked() -> void
{
    const bool had_last_seq = m_data.contains("last_seq");
    nlohmann::json prev_last_seq = had_last_seq ? m_data["last_seq"] : nlohmann::json{};
    try
    {
        m_data["last_seq"] = m_next_record;
        storage_atomic_write(m_path / "state", m_data.dump());
        m_snapshot_seq = m_next_record;
        m_compaction_fail_streak = 0;
        m_compaction_next_retry_seq = 0;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator{m_path, ec})
        {
            if (entry.path().extension() != ".record") continue;
            const auto stem = entry.path().stem().string();
            std::uint64_t seq{};
            const auto [end, err] = std::from_chars(stem.data(), stem.data() + stem.size(), seq);
            if (err == std::errc{} && end == stem.data() + stem.size() && seq < m_snapshot_seq)
                std::filesystem::remove(entry.path(), ec);
        }
    }
    catch (const std::exception&)
    {
        if (had_last_seq) m_data["last_seq"] = std::move(prev_last_seq);
        else m_data.erase("last_seq");
        ++m_compaction_fail_streak;
        const auto backoff = (std::min<std::uint64_t>)(
            256, std::uint64_t{1} << (std::min<std::uint64_t>)(m_compaction_fail_streak + 3, 8));
        m_compaction_next_retry_seq = m_next_record + backoff;
        // .record is already durable; retry compaction on a later write.
        OutputDebugStringA("Journal compaction deferred; durable records retained.\n");
    }
}
auto task_journal_t::flush() -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished) return;
    if (!m_initial_saved || m_dirty || !m_pending_progress.empty() || has_pending_retire_locked())
        save_locked();
}
auto task_journal_t::flush_count() const -> std::uint64_t
{
    std::lock_guard lock{m_mutex};
    return m_flush_count;
}
auto task_journal_t::record_count_since_snapshot() const -> std::uint64_t
{
    std::lock_guard lock{m_mutex};
    return m_next_record - m_snapshot_seq;
}
auto task_journal_t::maybe_flush_locked() -> void
{
    const auto age = std::chrono::steady_clock::now() - m_last_flush;
    if (!m_initial_saved || m_coalesce_limit <= 1 ||
        m_coalesced_events >= m_coalesce_limit || age >= m_coalesce_window)
    {
        save_locked();
    }
}
auto task_journal_t::save_locked() -> void
{
    bool wrote{};
    for (auto it = m_pending_progress.begin(); it != m_pending_progress.end();)
    {
        storage_atomic_write(m_path / (storage_digest(it->first) + ".progress"), it->second.dump());
        it = m_pending_progress.erase(it);
        wrote = true;
    }
    if (!m_initial_saved)
    {
        m_data["last_seq"] = m_snapshot_seq;
        storage_atomic_write(m_path / "state", m_data.dump());
        m_initial_saved = true;
        wrote = true;
    }
    else if (m_dirty || has_pending_retire_locked())
    {
        std::vector<std::string> eff_intents;
        if (!m_pending_retire_intents.empty())
        {
            const bool has_obj = m_data.contains("create_intents") && m_data.at("create_intents").is_object();
            for (const auto& k : m_pending_retire_intents)
                if ((has_obj && m_data.at("create_intents").contains(k)) || m_restored_intents.contains(k))
                    eff_intents.push_back(k);
        }
        std::vector<std::string> eff_confirmed;
        if (!m_pending_retire_confirmed.empty() &&
            m_data.contains("confirmed_blobs") && m_data.at("confirmed_blobs").is_object())
        {
            const auto& obj = m_data.at("confirmed_blobs");
            for (const auto& k : m_pending_retire_confirmed)
                if (obj.contains(k)) eff_confirmed.push_back(k);
        }
        std::vector<std::string> eff_allocs;
        if (!m_pending_retire_allocations.empty() &&
            m_data.contains("allocations") && m_data.at("allocations").is_object())
        {
            const auto& obj = m_data.at("allocations");
            for (const auto& k : m_pending_retire_allocations)
                if (obj.contains(k)) eff_allocs.push_back(k);
        }
        std::vector<std::string> eff_routing;
        if (!m_pending_retire_routing.empty() &&
            m_data.contains("routing") && m_data.at("routing").is_object())
        {
            const auto& r = m_data.at("routing");
            const bool has_owners = r.contains("owners") && r.at("owners").is_object();
            const bool has_kinds = r.contains("kinds") && r.at("kinds").is_object();
            for (const auto& k : m_pending_retire_routing)
                if ((has_owners && r.at("owners").contains(k)) || (has_kinds && r.at("kinds").contains(k)))
                    eff_routing.push_back(k);
        }
        std::vector<std::string> eff_fields;
        if (!m_pending_retire_fields.empty() && m_data.is_object())
        {
            for (const auto& k : m_pending_retire_fields)
                if (m_data.contains(k)) eff_fields.push_back(k);
        }

        const bool any_retire = !eff_intents.empty() || !eff_confirmed.empty() ||
                                !eff_allocs.empty() || !eff_routing.empty() || !eff_fields.empty();
        if (!m_dirty && !any_retire)
        {
            m_pending_retire_intents.clear();
            m_pending_retire_confirmed.clear();
            m_pending_retire_allocations.clear();
            m_pending_retire_routing.clear();
            m_pending_retire_fields.clear();
        }
        else
        {
            nlohmann::json record = m_pending;
            if (any_retire)
            {
                auto strip_keys = [](nlohmann::json& obj, const char* section, const std::vector<std::string>& keys)
                {
                    if (keys.empty() || !obj.contains(section) || !obj.at(section).is_object())
                        return;
                    auto& sec = obj.at(section);
                    for (const auto& k : keys) sec.erase(k);
                    if (sec.empty()) obj.erase(section);
                };
                strip_keys(record, "create_intents", eff_intents);
                strip_keys(record, "confirmed_blobs", eff_confirmed);
                strip_keys(record, "allocations", eff_allocs);
                strip_keys(record, "fields", eff_fields);
                if (!eff_routing.empty() && record.contains("routing") && record.at("routing").is_object())
                {
                    strip_keys(record.at("routing"), "owners", eff_routing);
                    strip_keys(record.at("routing"), "kinds", eff_routing);
                    if (record.at("routing").empty()) record.erase("routing");
                }
                nlohmann::json retire_json = nlohmann::json::object();
                if (!eff_intents.empty()) retire_json["create_intents"] = eff_intents;
                if (!eff_confirmed.empty()) retire_json["confirmed_blobs"] = eff_confirmed;
                if (!eff_allocs.empty()) retire_json["allocations"] = eff_allocs;
                if (!eff_routing.empty()) retire_json["routing"] = eff_routing;
                if (!eff_fields.empty()) retire_json["fields"] = eff_fields;
                record["retire"] = std::move(retire_json);
            }
            // Persist only this change, never the accumulated entity/routing table.
            // Atomic files make interrupted writes ignorable (.tmp); the initial
            // intent plus the ordered records reconstruct the in-memory snapshot.
            storage_atomic_write(m_path / std::format("{:020}.record", m_next_record), record.dump());
            ++m_next_record;

            if (!eff_intents.empty())
            {
                if (m_data.contains("create_intents") && m_data.at("create_intents").is_object())
                    for (const auto& k : eff_intents) m_data["create_intents"].erase(k);
                for (const auto& k : eff_intents) m_restored_intents.erase(k);
            }
            if (!eff_confirmed.empty() && m_data.contains("confirmed_blobs") && m_data.at("confirmed_blobs").is_object())
                for (const auto& k : eff_confirmed) m_data["confirmed_blobs"].erase(k);
            if (!eff_allocs.empty() && m_data.contains("allocations") && m_data.at("allocations").is_object())
                for (const auto& k : eff_allocs) m_data["allocations"].erase(k);
            if (!eff_routing.empty() && m_data.contains("routing") && m_data.at("routing").is_object())
            {
                if (m_data["routing"].contains("owners") && m_data["routing"]["owners"].is_object())
                    for (const auto& k : eff_routing) m_data["routing"]["owners"].erase(k);
                if (m_data["routing"].contains("kinds") && m_data["routing"]["kinds"].is_object())
                    for (const auto& k : eff_routing) m_data["routing"]["kinds"].erase(k);
            }
            if (!eff_fields.empty() && m_data.is_object())
                for (const auto& k : eff_fields) m_data.erase(k);

            m_pending = nlohmann::json::object();
            m_pending_retire_intents.clear();
            m_pending_retire_confirmed.clear();
            m_pending_retire_allocations.clear();
            m_pending_retire_routing.clear();
            m_pending_retire_fields.clear();
            m_dirty = false;
            wrote = true;
            if (m_compaction_threshold > 0 && (m_next_record - m_snapshot_seq) >= m_compaction_threshold &&
                m_next_record >= m_compaction_next_retry_seq)
            {
                compact_locked();
            }
        }
    }
    m_pending = nlohmann::json::object();
    m_dirty = false;
    if (wrote)
    {
        ++m_flush_count;
        m_coalesced_events = 0;
        m_last_flush = std::chrono::steady_clock::now();
    }
}
auto task_journal_t::data() const -> nlohmann::json
{
    std::lock_guard lock{m_mutex};
    return m_data;
}
auto task_journal_t::field(std::string_view key) const -> std::optional<nlohmann::json>
{
    std::lock_guard lock{m_mutex};
    const auto found=m_data.find(std::string{key});
    return found==m_data.end() ? std::nullopt : std::optional<nlohmann::json>{*found};
}
auto task_journal_t::progress(std::string_view key) const -> std::optional<nlohmann::json>
{
    std::lock_guard lock{m_mutex};
    if (m_finished) return std::nullopt;
    if (const auto pending = m_pending_progress.find(std::string{key}); pending != m_pending_progress.end())
        return pending->second;
    const auto path=m_path/(storage_digest(key)+".progress");
    if (!std::filesystem::exists(path)) return std::nullopt;
    return nlohmann::json::parse(storage_read(path));
}
auto task_journal_t::progress(std::string_view key, const nlohmann::json& value) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished) return;
    storage_atomic_write(m_path/(storage_digest(key)+".progress"),value.dump());
    m_pending_progress.erase(std::string{key});
    ++m_flush_count;
}
auto task_journal_t::progress_coalesced(std::string_view key, const nlohmann::json& value) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished) return;
    m_pending_progress.insert_or_assign(std::string{key}, value);
    ++m_coalesced_events;
    maybe_flush_locked();
}
auto task_journal_t::record_routing(const std::vector<std::string>& ids, const std::string& address,
                                   const std::string& type) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished) return;
    for (const auto& id : ids)
    {
        m_pending_retire_routing.erase(id);
        auto& owner=m_data["routing"]["owners"][id];
        if (owner!=address)
        { owner=address; m_pending["routing"]["owners"][id]=address; m_dirty=true; }
        if (!type.empty())
        {
            auto& kind=m_data["routing"]["kinds"][id];
            if (kind!=type)
            { kind=type; m_pending["routing"]["kinds"][id]=type; m_dirty=true; }
        }
    }
    if (m_dirty) save_locked();
}
auto task_journal_t::confirm_blobs(const std::vector<std::string>& ids) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished || ids.empty()) return;
    std::vector<std::string> added;
    for (const auto& id : ids)
    {
        if (id.empty()) continue;
        m_pending_retire_confirmed.erase(id);
        const bool already = m_data.contains("confirmed_blobs") &&
            m_data.at("confirmed_blobs").is_object() &&
            m_data.at("confirmed_blobs").value(id, false);
        if (!already)
        {
            m_data["confirmed_blobs"][id] = true;
            m_pending["confirmed_blobs"][id] = true;
            added.push_back(id);
            m_dirty = true;
        }
    }
    if (m_dirty)
    {
        try { save_locked(); }
        catch (...)
        {
            for (const auto& id : added)
            {
                if (m_data.contains("confirmed_blobs") && m_data.at("confirmed_blobs").is_object())
                    m_data["confirmed_blobs"].erase(id);
                if (m_pending.contains("confirmed_blobs") && m_pending["confirmed_blobs"].is_object())
                    m_pending["confirmed_blobs"].erase(id);
            }
            if (m_pending.contains("confirmed_blobs") && m_pending["confirmed_blobs"].empty())
                m_pending.erase("confirmed_blobs");
            if (m_pending.empty()) m_dirty = false;
            throw;
        }
    }
}
auto task_journal_t::confirm_blobs_coalesced(const std::vector<std::string>& ids) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished || ids.empty()) return;
    for (const auto& id : ids)
    {
        if (id.empty()) continue;
        m_pending_retire_confirmed.erase(id);
        const bool already = m_data.contains("confirmed_blobs") &&
            m_data.at("confirmed_blobs").is_object() &&
            m_data.at("confirmed_blobs").value(id, false);
        if (!already)
        {
            m_data["confirmed_blobs"][id] = true;
            m_pending["confirmed_blobs"][id] = true;
            m_dirty = true;
        }
    }
    ++m_coalesced_events;
    if (m_dirty) maybe_flush_locked();
}
auto task_journal_t::is_blob_confirmed(std::string_view id) const -> bool
{
    std::lock_guard lock{m_mutex};
    if (!m_data.contains("confirmed_blobs") || !m_data.at("confirmed_blobs").is_object())
        return false;
    return m_data.at("confirmed_blobs").value(std::string{id}, false);
}
auto task_journal_t::record_create_intents(const std::vector<blob_create_verify_t>& intents) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished || intents.empty()) return;
    std::vector<std::pair<std::string, std::optional<nlohmann::json>>> previous;
    for (const auto& intent : intents)
    {
        if (intent.id.empty()) continue;
        m_pending_retire_intents.erase(intent.id);
        nlohmann::json value{
            {"space", intent.expected_space},
            {"name_sha256", intent.expected_name_sha256},
            {"desc_sha256", intent.expected_desc_sha256},
            {"op_nonce", intent.op_nonce},
            {"durable_reservation", intent.durable_reservation}
        };
        const bool same = m_data.contains("create_intents") &&
            m_data.at("create_intents").is_object() &&
            m_data.at("create_intents").contains(intent.id) &&
            m_data.at("create_intents").at(intent.id) == value;
        if (!same)
        {
            std::optional<nlohmann::json> prev;
            if (m_data.contains("create_intents") && m_data.at("create_intents").is_object() &&
                m_data.at("create_intents").contains(intent.id))
            {
                prev = m_data.at("create_intents").at(intent.id);
            }
            previous.emplace_back(intent.id, std::move(prev));
            m_data["create_intents"][intent.id] = value;
            m_pending["create_intents"][intent.id] = std::move(value);
            m_dirty = true;
        }
    }
    if (m_dirty)
    {
        try { save_locked(); }
        catch (...)
        {
            for (const auto& [id, prev] : previous)
            {
                if (prev)
                    m_data["create_intents"][id] = *prev;
                else if (m_data.contains("create_intents") && m_data["create_intents"].is_object())
                    m_data["create_intents"].erase(id);
                if (m_pending.contains("create_intents") && m_pending["create_intents"].is_object())
                    m_pending["create_intents"].erase(id);
            }
            if (m_pending.contains("create_intents") && m_pending["create_intents"].empty())
                m_pending.erase("create_intents");
            if (m_pending.empty()) m_dirty = false;
            throw;
        }
    }
}
auto task_journal_t::create_intent(std::string_view id) const -> std::optional<blob_create_verify_t>
{
    std::lock_guard lock{m_mutex};
    if (!m_data.contains("create_intents") || !m_data.at("create_intents").is_object())
        return std::nullopt;
    const auto key = std::string{id};
    const auto& intents = m_data.at("create_intents");
    const auto found = intents.find(key);
    if (found == intents.end() || !found->is_object()) return std::nullopt;
    return blob_create_verify_t{
        key,
        found->at("space").get<std::string>(),
        found->at("name_sha256").get<std::string>(),
        found->at("desc_sha256").get<std::string>(),
        found->value("op_nonce", std::string{}),
        found->value("durable_reservation", false)
    };
}
auto task_journal_t::has_restored_create_intent(std::string_view id) const -> bool
{
    std::lock_guard lock{m_mutex};
    return m_restored_intents.contains(std::string{id});
}
auto task_journal_t::retire_coalesced(const journal_retire_t& retire) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished || retire.empty()) return;
    for (const auto& id : retire.create_intents)
        if (!id.empty()) m_pending_retire_intents.insert(id);
    for (const auto& id : retire.confirmed_blobs)
        if (!id.empty()) m_pending_retire_confirmed.insert(id);
    for (const auto& key : retire.allocations)
        if (!key.empty()) m_pending_retire_allocations.insert(key);
    for (const auto& id : retire.routing)
        if (!id.empty()) m_pending_retire_routing.insert(id);
    for (const auto& key : retire.fields)
        if (!key.empty()) m_pending_retire_fields.insert(key);
    ++m_coalesced_events;
    if (has_pending_retire_locked())
        maybe_flush_locked();
}
auto task_journal_t::compact_now() -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished) return;
    if (!m_initial_saved || m_dirty || !m_pending_progress.empty() || has_pending_retire_locked())
        save_locked();
    if (m_initial_saved && m_next_record > m_snapshot_seq)
    {
        m_compaction_next_retry_seq = 0;
        compact_locked();
    }
}
auto task_journal_t::set(std::string key, nlohmann::json value) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished)
        return;
    m_pending_retire_fields.erase(key);
    const auto found=m_data.find(key);
    if (found==m_data.end() || *found!=value)
    { m_pending["fields"][key]=value; m_data[std::move(key)] = std::move(value); m_dirty=true; }
    // A failed flush must remain dirty even if a retry supplies the same value.
    if (m_dirty) save_locked();
}
auto task_journal_t::allocate(std::string key, std::size_t count,
                              const std::function<std::vector<std::string>(std::size_t)>& reserve,
                              const nlohmann::json& fields, const std::string& address, const std::string& type)
    -> std::vector<std::string>
{
    std::unique_lock lock{m_mutex};
    if (m_finished)
        throw std::runtime_error{"Task cancelled."};
    m_pending_retire_allocations.erase(key);
    auto& entries{m_data["allocations"]};
    std::vector<std::string> result;
    if (entries.contains(key))
    {
        result=entries.at(key).get<std::vector<std::string>>();
        if (result.size() != count)
            throw std::runtime_error{"Upload source changed since the saved task."};
    }
    else
    {
        lock.unlock();
        result = reserve(count);
        lock.lock();
        if (m_finished)
            throw std::runtime_error{"Task cancelled."};
        auto& refreshed{m_data["allocations"]};
        if (refreshed.contains(key))
        {
            result = refreshed.at(key).get<std::vector<std::string>>();
            if (result.size() != count)
                throw std::runtime_error{"Upload source changed since the saved task."};
        }
        else
        {
            if (result.size()!=count) throw std::runtime_error{"Incomplete ID reservation."};
            m_pending["allocations"][key]=result;
            refreshed[std::move(key)]=result;
            m_dirty=true;
        }
    }
    for (const auto& [field,value] : fields.items())
    {
        m_pending_retire_fields.erase(field);
        if (!m_data.contains(field) || m_data.at(field)!=value)
        { m_data[field]=value; m_pending["fields"][field]=value; m_dirty=true; }
    }
    if (!address.empty())
        for (const auto& id : result)
        {
            m_pending_retire_routing.erase(id);
            for (const auto& [kind,value] : std::array<std::pair<std::string,std::string>,2>{{{"owners",address},{"kinds",type}}})
            {
                if (value.empty()) continue;
                auto& stored=m_data["routing"][kind][id];
                if (stored!=value)
                { stored=value; m_pending["routing"][kind][id]=value; m_dirty=true; }
            }
        }
    if (m_dirty) save_locked();
    return result;
}
auto task_journal_t::response(std::string_view key) const -> std::optional<std::string>
{
    std::lock_guard lock{m_mutex};
    if (m_finished) return std::nullopt;
    const auto path{m_path / (std::string{key} + ".response")};
    if (!std::filesystem::exists(path))
        return std::nullopt;
    return storage_read(path);
}
auto task_journal_t::response(std::string_view key, std::string_view value) -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished)
        return;
    storage_atomic_write(m_path / (std::string{key} + ".response"), value);
}
auto task_journal_t::finish() -> void
{
    std::lock_guard lock{m_mutex};
    if (m_finished)
        return;
    update_index(m_path.filename().string(), false);
    m_pending_progress.clear();
    m_pending_retire_intents.clear();
    m_pending_retire_confirmed.clear();
    m_pending_retire_allocations.clear();
    m_pending_retire_routing.clear();
    m_pending_retire_fields.clear();
    m_dirty = false;
    m_finished = true;
    // The small index must be durable before publishing completion. Removing
    // tens of thousands of response files must not block input/rendering.
    // m_finished and the journal mutex prevent late writers from recreating
    // files while the independent worker deletes them.
    journal_cleanup().add(std::filesystem::absolute(m_path));
}
auto task_journal_t::create(nlohmann::json intent) -> std::shared_ptr<task_journal_t>
{
    static std::atomic_uint64_t serial{};
    const auto id{std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "-" +
                  std::to_string(++serial)};
    auto result{std::make_shared<task_journal_t>(std::filesystem::path{"task.data"} / id, std::move(intent))};
    {
        std::lock_guard lock{result->m_mutex};
        result->save_locked();
    }
    update_index(id, true);
    return result;
}
auto task_journal_t::restore() -> std::vector<std::shared_ptr<task_journal_t>>
{
    std::vector<std::shared_ptr<task_journal_t>> result;
    if (!std::filesystem::exists("task"))
        return result;
    const auto index = nlohmann::json::parse(storage_read("task"));
    if (!index.is_array())
        throw std::runtime_error{"Invalid task index; original file was preserved."};
    for (const auto& entry : index)
    {
        const auto id{entry.get<std::string>()};
        if (id.empty() || id.find_first_not_of("0123456789-") != std::string::npos)
            throw std::runtime_error{"Invalid saved task identifier."};
        const auto path{std::filesystem::path{"task.data"} / id};
        result.push_back(
            std::make_shared<task_journal_t>(path, nlohmann::json::parse(storage_read(path / "state"))));
    }
    return result;
}

auto request_control_t::cancel() -> void
{
    std::lock_guard lock{mutex};
    cancelled = true;
    for (const auto socket : sockets)
        ::shutdown(static_cast<SOCKET>(socket), SD_BOTH);
}
auto request_control_t::pause(bool value) -> void
{
    std::lock_guard lock{mutex};
    if (user_paused.exchange(value) == value) return;
    if (value)
    {
        // Generation survives a rapid Pause/Continue before the curl owner wakes.
        ++pause_epoch;
        for (const auto socket : sockets)
            ::shutdown(static_cast<SOCKET>(socket), SD_BOTH);
    }
}
auto request_control_t::socket_open(int family, int type, int protocol) -> std::uintptr_t
{
    std::lock_guard lock{mutex};
    if (cancelled || user_paused)
        return INVALID_SOCKET;
    const auto socket{::socket(family, type, protocol)};
    if (socket != INVALID_SOCKET)
        sockets.insert(static_cast<std::uintptr_t>(socket));
    return static_cast<std::uintptr_t>(socket);
}
auto request_control_t::socket_close(std::uintptr_t socket) -> int
{
    std::lock_guard lock{mutex};
    sockets.erase(socket);
    return ::closesocket(static_cast<SOCKET>(socket));
}
