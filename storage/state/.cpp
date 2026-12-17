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
    result.avoid_phone_network = data.value("avoid_phone_network", true);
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
                                                         {"avoid_phone_network", avoid_phone_network},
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
    if (m_flusher.joinable())
    {
        m_flusher.request_stop();
        m_flusher.join();
    }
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
auto task_journal_t::has_pending_locked() const -> bool
{
    return !m_initial_saved || m_dirty || !m_pending_progress.empty() || has_pending_retire_locked();
}
auto task_journal_t::compact(std::unique_lock<std::mutex>& lock) -> void
{
    const bool had_last_seq = m_data.contains("last_seq");
    nlohmann::json prev_last_seq = had_last_seq ? m_data["last_seq"] : nlohmann::json{};
    const auto sequence = m_next_record;
    bool failed{};
    m_writing = true;
    try
    {
        m_data["last_seq"] = sequence;
        // Changes that are still pending may be part of the text. Their record is
        // replayed on top of this snapshot, which sets or erases the same keys again.
        const auto text = m_data.dump();
        lock.unlock();
        storage_atomic_write(m_path / "state", text);
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator{m_path, ec})
        {
            if (entry.path().extension() != ".record") continue;
            const auto stem = entry.path().stem().string();
            std::uint64_t seq{};
            const auto [end, err] = std::from_chars(stem.data(), stem.data() + stem.size(), seq);
            if (err == std::errc{} && end == stem.data() + stem.size() && seq < sequence)
                std::filesystem::remove(entry.path(), ec);
        }
    }
    catch (const std::exception&) { failed = true; }
    if (!lock.owns_lock()) lock.lock();
    m_writing = false;
    if (!failed)
    {
        m_snapshot_seq = sequence;
        m_record_bytes = 0;
        m_compaction_fail_streak = 0;
        m_compaction_next_retry_seq = 0;
    }
    else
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
    m_written.notify_all();
}
auto task_journal_t::flush() -> void
{
    std::unique_lock lock{m_mutex};
    while (true)
    {
        drain_inbox_locked();
        if (m_finished) return;
        if (has_pending_locked()) return save(lock);
        if (!m_writing) return;
        // A failed commit hands its changes back; look again afterwards.
        m_written.wait(lock, [this] { return !m_writing; });
    }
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
auto task_journal_t::maybe_flush(std::unique_lock<std::mutex>& lock) -> void
{
    const auto age = std::chrono::steady_clock::now() - m_last_flush;
    if (!m_initial_saved || m_coalesce_limit <= 1 ||
        m_coalesced_events >= m_coalesce_limit || age >= m_coalesce_window)
    {
        save(lock);
    }
}

namespace
{
    // Sections of m_data and of a record that map a key to one value.
    constexpr std::array<std::array<std::string_view, 2>, 5> journal_sections{{
        {"allocations", ""}, {"confirmed_blobs", ""}, {"create_intents", ""},
        {"routing", "owners"}, {"routing", "kinds"}}};

    auto section_find(nlohmann::json& root, std::string_view outer, std::string_view inner = {}) -> nlohmann::json*
    {
        const auto found = root.find(outer);
        if (found == root.end() || !found->is_object()) return nullptr;
        if (inner.empty()) return &*found;
        const auto nested = found->find(inner);
        return nested == found->end() || !nested->is_object() ? nullptr : &*nested;
    }
}

struct task_journal_t::commit_t
{
    std::map<std::string, nlohmann::json> progress;
    std::optional<nlohmann::json> record;
    std::string state; // first snapshot, instead of a record
    std::uint64_t upto{};
    // Everything below restores the previous state when the write fails.
    nlohmann::json pending = nlohmann::json::object();
    struct removed_t { std::string outer, inner, key; nlohmann::json value; };
    std::vector<removed_t> removed;
    std::vector<std::string> removed_restored;
    std::set<std::string> retire_intents, retire_confirmed, retire_allocations, retire_routing, retire_fields;
};

auto task_journal_t::commit_begin_locked() -> commit_t
{
    commit_t commit;
    commit.upto = m_change_seq;
    commit.progress.swap(m_pending_progress);
    m_writing_progress = commit.progress;
    if (!m_initial_saved)
    {
        m_data["last_seq"] = m_snapshot_seq;
        commit.state = m_data.dump();
        commit.pending = std::exchange(m_pending, nlohmann::json::object());
        m_dirty = false;
        return commit;
    }
    if (!m_dirty && !has_pending_retire_locked()) return commit;

    commit.pending = std::exchange(m_pending, nlohmann::json::object());
    commit.retire_intents.swap(m_pending_retire_intents);
    commit.retire_confirmed.swap(m_pending_retire_confirmed);
    commit.retire_allocations.swap(m_pending_retire_allocations);
    commit.retire_routing.swap(m_pending_retire_routing);
    commit.retire_fields.swap(m_pending_retire_fields);
    const bool dirty = std::exchange(m_dirty, false);

    auto record = commit.pending;
    auto retired = nlohmann::json::object();
    // Drop the value from memory and from the record itself. Only keys that an
    // earlier record or snapshot may contain have to be listed as retired.
    auto retire = [&](const std::set<std::string>& keys, std::string_view outer, std::string_view inner,
                      std::string_view listed, bool unwritten_only_in_record)
    {
        auto* stored = section_find(m_data, outer, inner);
        auto* fresh = section_find(record, outer, inner);
        for (const auto& key : keys)
        {
            const bool in_record = fresh && fresh->erase(key) != 0;
            bool present{};
            if (stored)
                if (const auto found = stored->find(key); found != stored->end())
                {
                    commit.removed.push_back({std::string{outer}, std::string{inner}, key, std::move(*found)});
                    stored->erase(found);
                    present = true;
                }
            if (outer == "create_intents" && m_restored_intents.erase(key))
            {
                commit.removed_restored.push_back(key);
                present = true;
            }
            if (present && !(unwritten_only_in_record && in_record))
            {
                auto& list = retired[listed];
                if (list.empty() || list.back() != key) list.push_back(key);
            }
        }
        if (fresh && fresh->empty())
        {
            if (inner.empty()) record.erase(outer);
            else record.at(outer).erase(inner);
        }
    };
    retire(commit.retire_intents, "create_intents", "", "create_intents", false);
    retire(commit.retire_confirmed, "confirmed_blobs", "", "confirmed_blobs", true);
    retire(commit.retire_allocations, "allocations", "", "allocations", false);
    {
        // One list covers both routing tables.
        retire(commit.retire_routing, "routing", "owners", "owners", false);
        retire(commit.retire_routing, "routing", "kinds", "kinds", false);
        std::set<std::string> ids;
        for (const auto* table : {"owners", "kinds"})
            if (const auto found = retired.find(table); found != retired.end())
            {
                for (const auto& id : *found) ids.insert(id.get<std::string>());
                retired.erase(found);
            }
        if (!ids.empty()) retired["routing"] = ids;
        if (const auto found = record.find("routing"); found != record.end() && found->empty()) record.erase(found);
    }
    if (!commit.retire_fields.empty())
    {
        auto* fresh = section_find(record, "fields");
        for (const auto& key : commit.retire_fields)
        {
            if (fresh) fresh->erase(key);
            const auto found = m_data.find(key);
            if (found == m_data.end()) continue;
            commit.removed.push_back({{}, {}, key, std::move(*found)});
            m_data.erase(found);
            retired["fields"].push_back(key);
        }
        if (fresh && fresh->empty()) record.erase("fields");
    }
    if (!dirty && retired.empty()) return commit;
    if (!retired.empty()) record["retire"] = std::move(retired);
    commit.record = std::move(record);
    return commit;
}
auto task_journal_t::commit_rollback_locked(commit_t& commit) -> void
{
    // Newer values and newer requests for the same key take precedence.
    for (auto& [key, value] : commit.progress) m_pending_progress.try_emplace(key, std::move(value));
    for (auto& item : commit.removed)
    {
        auto* target = &m_data;
        if (!item.outer.empty()) target = &m_data[item.outer];
        if (!item.inner.empty()) target = &(*target)[item.inner];
        if (!target->contains(item.key)) (*target)[item.key] = std::move(item.value);
    }
    for (auto& key : commit.removed_restored) m_restored_intents.insert(std::move(key));
    auto retire_again = [&](std::set<std::string>& target, std::set<std::string>& keys,
                            std::string_view outer, std::string_view inner = {})
    {
        // A key that was set again in the meantime is in use and must stay.
        if (const auto* renewed = section_find(m_pending, outer, inner))
            std::erase_if(keys, [&](const auto& key) { return renewed->contains(key); });
        target.merge(keys);
    };
    retire_again(m_pending_retire_intents, commit.retire_intents, "create_intents");
    retire_again(m_pending_retire_confirmed, commit.retire_confirmed, "confirmed_blobs");
    retire_again(m_pending_retire_allocations, commit.retire_allocations, "allocations");
    retire_again(m_pending_retire_routing, commit.retire_routing, "routing", "owners");
    retire_again(m_pending_retire_fields, commit.retire_fields, "fields");
    auto merge = [&](std::string_view outer, std::string_view inner, const std::set<std::string>& retired)
    {
        auto* saved = section_find(commit.pending, outer, inner);
        if (!saved) return;
        auto& section = m_pending[std::string{outer}];
        auto& target = inner.empty() ? section : section[std::string{inner}];
        for (auto& [key, value] : saved->items())
            if (!target.contains(key) && !retired.contains(key)) target[key] = value;
        if (!target.empty()) m_dirty = true;
    };
    merge("fields", "", m_pending_retire_fields);
    merge("allocations", "", m_pending_retire_allocations);
    merge("confirmed_blobs", "", m_pending_retire_confirmed);
    merge("create_intents", "", m_pending_retire_intents);
    merge("routing", "owners", m_pending_retire_routing);
    merge("routing", "kinds", m_pending_retire_routing);
    if (!commit.pending.empty()) m_dirty = true;
}
auto task_journal_t::save(std::unique_lock<std::mutex>& lock) -> void
{
    const auto target = ++m_change_seq;
    m_written.wait(lock, [this] { return !m_writing; });
    // A commit that started after this change already carried it.
    if (m_durable_seq >= target || m_finished) return;
    drain_inbox_locked();
    auto commit = commit_begin_locked();
    const bool wrote = !commit.progress.empty() || !commit.state.empty() || commit.record;
    if (wrote)
    {
        const auto sequence = m_next_record;
        std::exception_ptr error;
        std::size_t bytes{};
        m_writing = true;
        lock.unlock();
        try
        {
            for (auto it = commit.progress.begin(); it != commit.progress.end(); it = commit.progress.erase(it))
                storage_atomic_write(m_path / (storage_digest(it->first) + ".progress"), it->second.dump());
            // Persist only this change, never the accumulated entity/routing table.
            // Atomic files make interrupted writes ignorable (.tmp); the initial
            // intent plus the ordered records reconstruct the in-memory snapshot.
            if (!commit.state.empty())
                storage_atomic_write(m_path / "state", commit.state);
            else if (commit.record)
            {
                const auto text = commit.record->dump();
                bytes = text.size();
                storage_atomic_write(m_path / std::format("{:020}.record", sequence), text);
            }
        }
        catch (...) { error = std::current_exception(); }
        lock.lock();
        m_writing = false;
        m_writing_progress.clear();
        if (error)
        {
            commit_rollback_locked(commit);
            m_written.notify_all();
            std::rethrow_exception(error);
        }
        if (!commit.state.empty()) m_initial_saved = true;
        else if (commit.record)
        {
            ++m_next_record;
            m_record_bytes += bytes;
        }
        ++m_flush_count;
        m_coalesced_events = 0;
        m_last_flush = std::chrono::steady_clock::now();
    }
    m_durable_seq = commit.upto;
    m_written.notify_all();
    constexpr std::uint64_t compaction_bytes{32ULL * 1024 * 1024};
    const auto records = m_next_record - m_snapshot_seq;
    if (commit.record && !m_finished && m_compaction_threshold > 0 &&
        (records >= m_compaction_threshold || (records >= 64 && m_record_bytes >= compaction_bytes)) &&
        m_next_record >= m_compaction_next_retry_seq)
    {
        compact(lock);
    }
}
auto task_journal_t::merge_locked(journal_change_t&& change) -> void
{
    for (auto& [key, value] : change.fields)
    {
        m_pending_retire_fields.erase(key);
        auto& stored = m_data[key];
        if (stored == value) continue;
        stored = value;
        m_pending["fields"][key] = std::move(value);
        m_dirty = true;
    }
    for (auto& [key, ids] : change.allocations)
    {
        m_pending_retire_allocations.erase(key);
        m_data["allocations"][key] = ids;
        m_pending["allocations"][key] = std::move(ids);
        m_dirty = true;
    }
    if (!change.confirmed_blobs.empty())
    {
        auto& stored = m_data["confirmed_blobs"];
        for (const auto& id : change.confirmed_blobs)
        {
            if (id.empty() || stored.contains(id)) continue;
            stored[id] = true;
            m_pending["confirmed_blobs"][id] = true;
            m_dirty = true;
        }
    }
    for (auto& [key, value] : change.progress) m_pending_progress.insert_or_assign(std::move(key), std::move(value));
    auto retire = [](std::set<std::string>& target, std::vector<std::string>& keys)
    {
        for (auto& key : keys) if (!key.empty()) target.insert(std::move(key));
    };
    retire(m_pending_retire_intents, change.retire.create_intents);
    retire(m_pending_retire_confirmed, change.retire.confirmed_blobs);
    retire(m_pending_retire_allocations, change.retire.allocations);
    retire(m_pending_retire_routing, change.retire.routing);
    retire(m_pending_retire_fields, change.retire.fields);
}
auto task_journal_t::drain_inbox_locked() -> void
{
    std::vector<journal_change_t> changes;
    {
        std::lock_guard lock{m_inbox_mutex};
        changes.swap(m_inbox);
    }
    if (m_finished) return;
    for (auto& change : changes) merge_locked(std::move(change));
}
auto task_journal_t::apply(journal_change_t change) -> void
{
    std::unique_lock lock{m_mutex};
    if (m_finished) throw std::runtime_error{"Task cancelled."};
    // Deferred changes are older, so they must not replace what this call sets.
    drain_inbox_locked();
    // Only values that this call introduces are taken back if it cannot be saved.
    std::vector<std::pair<std::string, std::optional<nlohmann::json>>> fields, allocations;
    for (const auto& [key, value] : change.fields)
    {
        const auto found = m_data.find(key);
        if (found == m_data.end()) fields.emplace_back(key, std::nullopt);
        else if (*found != value) fields.emplace_back(key, *found);
    }
    const auto* known = section_find(m_data, "allocations");
    for (const auto& [key, ids] : change.allocations)
        allocations.emplace_back(key, known && known->contains(key) ? std::optional{known->at(key)} : std::nullopt);
    merge_locked(std::move(change));
    if (!has_pending_locked()) return;
    try { save(lock); }
    catch (...)
    {
        if (auto* pending = section_find(m_pending, "fields"))
            for (const auto& [key, previous] : fields) pending->erase(key);
        for (auto& [key, previous] : fields)
        {
            if (previous) m_data[key] = std::move(*previous);
            else m_data.erase(key);
        }
        if (auto* pending = section_find(m_pending, "allocations"))
            for (const auto& [key, previous] : allocations) pending->erase(key);
        if (auto* section = section_find(m_data, "allocations"))
            for (auto& [key, previous] : allocations)
            {
                if (previous) (*section)[key] = std::move(*previous);
                else section->erase(key);
            }
        throw;
    }
}
auto task_journal_t::apply_deferred(journal_change_t change) -> void
{
    if (change.empty()) return;
    {
        std::lock_guard lock{m_inbox_mutex};
        m_inbox.push_back(std::move(change));
        if (!m_flusher.joinable())
            m_flusher = std::jthread{[this](std::stop_token stop) { flusher_run(stop); }};
    }
    m_inbox_ready.notify_one();
}
auto task_journal_t::flusher_run(std::stop_token stop) -> void
{
    using namespace std::chrono_literals;
    while (!stop.stop_requested())
    {
        {
            std::unique_lock inbox{m_inbox_mutex};
            if (!m_inbox_ready.wait(inbox, stop, [this] { return !m_inbox.empty(); })) return;
            // Completions arrive in bursts; let them share one record.
            m_inbox_ready.wait_for(inbox, stop, 250ms, [] { return false; });
        }
        if (stop.stop_requested()) return; // The destructor writes what is left.
        bool failed{};
        try { flush(); }
        catch (const std::exception&) { failed = true; }
        if (!failed) continue;
        // The changes stay pending. New ID reservations fail visibly meanwhile,
        // so a full or missing disk stops the task instead of losing records.
        std::unique_lock inbox{m_inbox_mutex};
        m_inbox_ready.wait_for(inbox, stop, 2s, [] { return false; });
        m_inbox.emplace_back();
    }
}
auto task_journal_t::saved_progress() const -> std::set<std::string>
{
    std::set<std::string> result;
    std::lock_guard lock{m_mutex};
    if (m_finished) return result;
    for (const auto* newer : {&m_pending_progress, &m_writing_progress})
        for (const auto& [key, unused] : *newer) result.insert(storage_digest(key));
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{m_path, ec})
        if (entry.path().extension() == ".progress") result.insert(entry.path().stem().string());
    return result;
}
auto task_journal_t::allocation(std::string_view key) const -> std::optional<std::vector<std::string>>
{
    std::lock_guard lock{m_mutex};
    const auto entries = m_data.find("allocations");
    if (entries == m_data.end()) return std::nullopt;
    const auto found = entries->find(key);
    if (found == entries->end()) return std::nullopt;
    return found->get<std::vector<std::string>>();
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
    for (const auto* newer : {&m_pending_progress, &m_writing_progress})
        if (const auto found = newer->find(std::string{key}); found != newer->end())
            return found->second;
    const auto path=m_path/(storage_digest(key)+".progress");
    if (!std::filesystem::exists(path)) return std::nullopt;
    return nlohmann::json::parse(storage_read(path));
}
auto task_journal_t::progress(std::string_view key, const nlohmann::json& value) -> void
{
    std::unique_lock lock{m_mutex};
    m_written.wait(lock, [this] { return !m_writing; });
    if (m_finished) return;
    m_writing = true;
    lock.unlock();
    std::exception_ptr error;
    try { storage_atomic_write(m_path/(storage_digest(key)+".progress"),value.dump()); }
    catch (...) { error = std::current_exception(); }
    lock.lock();
    m_writing = false;
    m_written.notify_all();
    if (error) std::rethrow_exception(error);
    m_pending_progress.erase(std::string{key});
    ++m_flush_count;
}
auto task_journal_t::progress_coalesced(std::string_view key, const nlohmann::json& value) -> void
{
    std::unique_lock lock{m_mutex};
    if (m_finished) return;
    m_pending_progress.insert_or_assign(std::string{key}, value);
    ++m_coalesced_events;
    maybe_flush(lock);
}
auto task_journal_t::progress_shrink(std::string_view key, const nlohmann::json& value) -> void
{
    std::unique_lock lock{m_mutex};
    m_written.wait(lock, [this] { return !m_writing; });
    if (m_finished) return;
    std::ofstream file{m_path / (storage_digest(key) + ".progress"), std::ios::binary};
    file << value.dump();
}
auto task_journal_t::record_routing(const std::vector<std::string>& ids, const std::string& address,
                                   const std::string& type) -> void
{
    std::unique_lock lock{m_mutex};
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
    if (m_dirty) save(lock);
}
auto task_journal_t::confirm_blobs(const std::vector<std::string>& ids) -> void
{
    std::unique_lock lock{m_mutex};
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
        try { save(lock); }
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
    std::unique_lock lock{m_mutex};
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
    if (m_dirty) maybe_flush(lock);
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
    std::unique_lock lock{m_mutex};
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
        try { save(lock); }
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
    std::unique_lock lock{m_mutex};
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
        maybe_flush(lock);
}
auto task_journal_t::compact_now() -> void
{
    std::unique_lock lock{m_mutex};
    if (m_finished) return;
    drain_inbox_locked();
    if (has_pending_locked()) save(lock);
    m_written.wait(lock, [this] { return !m_writing; });
    if (!m_finished && m_initial_saved && m_next_record > m_snapshot_seq)
    {
        m_compaction_next_retry_seq = 0;
        compact(lock);
    }
}
auto task_journal_t::set(std::string key, nlohmann::json value) -> void
{
    std::unique_lock lock{m_mutex};
    if (m_finished)
        return;
    m_pending_retire_fields.erase(key);
    const auto found=m_data.find(key);
    if (found==m_data.end() || *found!=value)
    { m_pending["fields"][key]=value; m_data[std::move(key)] = std::move(value); m_dirty=true; }
    // A failed flush must remain dirty even if a retry supplies the same value.
    if (m_dirty) save(lock);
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
    if (m_dirty) save(lock);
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
    std::unique_lock lock{m_mutex};
    if (m_finished)
        return;
    // Independent of the ordered commits; finish() waits for it.
    ++m_side_writes;
    lock.unlock();
    std::exception_ptr error;
    try { storage_atomic_write(m_path / (std::string{key} + ".response"), value); }
    catch (...) { error = std::current_exception(); }
    lock.lock();
    --m_side_writes;
    m_written.notify_all();
    if (error) std::rethrow_exception(error);
}
auto task_journal_t::finish() -> void
{
    std::unique_lock lock{m_mutex};
    m_written.wait(lock, [this] { return !m_writing && !m_side_writes; });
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
        std::unique_lock lock{result->m_mutex};
        result->save(lock);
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
