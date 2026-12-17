module;

#include <nlohmann/json.hpp>
#include <windows.h>

module storage.kernel.load;

import std;

import lgo.io;
import storage.encode;
import storage.state;

payload_budget_t::lease_t::lease_t(payload_budget_t* raw, std::shared_ptr<payload_budget_t> keepalive,
                                   std::size_t bytes) noexcept
: m_raw{raw}, m_keepalive{std::move(keepalive)}, m_bytes{bytes}
{}

payload_budget_t::lease_t::lease_t(lease_t&& other) noexcept
: m_raw{std::exchange(other.m_raw, nullptr)},
  m_keepalive{std::move(other.m_keepalive)},
  m_bytes{std::exchange(other.m_bytes, 0)}
{}

auto payload_budget_t::lease_t::operator=(lease_t&& other) noexcept -> lease_t&
{
    if (this == &other) return *this;
    release();
    m_raw = std::exchange(other.m_raw, nullptr);
    m_keepalive = std::move(other.m_keepalive);
    m_bytes = std::exchange(other.m_bytes, 0);
    return *this;
}

payload_budget_t::lease_t::~lease_t()
{
    release();
}

auto payload_budget_t::lease_t::release() noexcept -> void
{
    auto* raw = std::exchange(m_raw, nullptr);
    auto keepalive = std::move(m_keepalive);
    const auto bytes = std::exchange(m_bytes, 0);
    if (raw && bytes > 0)
        raw->release_bytes(bytes);
}

payload_budget_t::payload_budget_t(std::size_t capacity_bytes)
: m_capacity{capacity_bytes ? capacity_bytes : 1}
{}

auto payload_budget_t::try_acquire(std::size_t bytes) -> std::optional<lease_t>
{
    return try_acquire_reserved(bytes, false);
}

auto payload_budget_t::try_acquire_reserved(std::size_t bytes, bool allow_head_reserve) -> std::optional<lease_t>
{
    std::lock_guard lock{m_mutex};
    const bool fits_normal = (m_used + bytes <= m_capacity);
    const bool fits_head = allow_head_reserve && (m_used == 0 || m_used + bytes <= m_capacity + m_capacity / 4);
    if (!fits_normal && !fits_head)
        return std::nullopt;
    m_used += bytes;
    if (m_used > m_peak) m_peak = m_used;
    return lease_t{this, weak_from_this().lock(), bytes};
}

auto payload_budget_t::acquire(std::size_t bytes, const std::atomic_bool* cancel,
                               std::stop_token stop, const std::atomic_bool* paused,
                               const std::atomic_bool* failed_paused) -> std::optional<lease_t>
{
    std::unique_lock lock{m_mutex};
    while (m_used > 0 && m_used + bytes > m_capacity)
    {
        if ((cancel && cancel->load()) || (paused && paused->load()) ||
            (failed_paused && failed_paused->load()) || stop.stop_requested())
            return std::nullopt;
        m_cv.wait_for(lock, std::chrono::milliseconds{10});
    }
    if ((cancel && cancel->load()) || (paused && paused->load()) ||
        (failed_paused && failed_paused->load()) || stop.stop_requested())
        return std::nullopt;
    m_used += bytes;
    if (m_used > m_peak) m_peak = m_used;
    return lease_t{this, weak_from_this().lock(), bytes};
}

auto payload_budget_t::notify_all() noexcept -> void
{
    m_cv.notify_all();
}

auto payload_budget_t::release_bytes(std::size_t bytes) noexcept -> void
{
    {
        std::lock_guard lock{m_mutex};
        m_used = bytes <= m_used ? m_used - bytes : 0;
    }
    m_cv.notify_all();
}

auto payload_budget_t::used() const -> std::size_t
{
    std::lock_guard lock{m_mutex};
    return m_used;
}

auto payload_budget_t::peak() const -> std::size_t
{
    std::lock_guard lock{m_mutex};
    return m_peak;
}

auto payload_budget_t::capacity() const -> std::size_t
{
    return m_capacity;
}

struct upload_prefetch_pool_t::implementation_t
{
    std::shared_ptr<payload_budget_t> budget;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::deque<upload_prefetch_job_t> pending;
    std::set<std::string> active;
    std::unordered_map<std::string, prepared_upload_chunk_t> ready;
    std::unordered_map<std::string, std::shared_ptr<request_control_t>> owners;
    std::unordered_map<const request_control_t*, std::size_t> owner_counts;
    std::vector<std::jthread> workers;
    bool stopping{};

    auto erase_owner_locked(const std::string& id) -> void
    {
        const auto it = owners.find(id);
        if (it == owners.end()) return;
        if (it->second)
        {
            if (const auto cit = owner_counts.find(it->second.get()); cit != owner_counts.end())
            {
                if (--cit->second == 0) owner_counts.erase(cit);
            }
        }
        owners.erase(it);
    }

    implementation_t(std::shared_ptr<payload_budget_t> b, std::size_t count)
    : budget{b ? std::move(b) : std::make_shared<payload_budget_t>()}
    {
        const auto n = std::max<std::size_t>(1, count);
        workers.reserve(n);
        for (std::size_t i{}; i < n; ++i)
            workers.emplace_back([this](std::stop_token token) { run(token); });
    }

    ~implementation_t()
    {
        {
            std::lock_guard lock{mutex};
            stopping = true;
            pending.clear();
            ready.clear();
            owners.clear();
            owner_counts.clear();
        }
        for (auto& w : workers) w.request_stop();
        if (budget) budget->notify_all();
        cv.notify_all();
        workers.clear();
    }

    auto run(std::stop_token token) -> void
    {
        while (!token.stop_requested())
        {
            upload_prefetch_job_t job;
            {
                std::unique_lock lock{mutex};
                cv.wait(lock, [this, &token]
                {
                    return stopping || token.stop_requested() || !pending.empty();
                });
                if (stopping || token.stop_requested())
                    return;
                job = std::move(pending.front());
                pending.pop_front();
                if (job.control && (job.control->cancelled || job.control->user_paused || job.control->paused))
                {
                    erase_owner_locked(job.chunk_id);
                    continue;
                }
                active.insert(job.chunk_id);
            }

            const std::size_t est_bytes = std::max<std::size_t>(1,
                static_cast<std::size_t>(job.batch_size) * 2 + job.content_ids.size() * 512);
            std::optional<payload_budget_t::lease_t> lease =
                budget->acquire(est_bytes,
                                job.control ? &job.control->cancelled : nullptr,
                                token,
                                job.control ? &job.control->user_paused : nullptr,
                                job.control ? &job.control->paused : nullptr);

            const bool aborted = token.stop_requested() || !lease ||
                (job.control && (job.control->cancelled || job.control->user_paused || job.control->paused));
            if (aborted)
            {
                std::lock_guard lock{mutex};
                active.erase(job.chunk_id);
                erase_owner_locked(job.chunk_id);
                continue;
            }

            prepared_upload_chunk_t result;
            result.lease = std::move(*lease);
            try
            {
                std::ifstream stream{lgo::create_ifstream(job.path_local)};
                if (!stream)
                    throw std::runtime_error{"Cannot open upload source file."};
                stream.seekg(static_cast<std::streamoff>(job.offset));
                if (!stream)
                    throw std::runtime_error{"Cannot seek upload source file."};

                const auto count = job.content_ids.size();
                result.blobs.reserve(count);
                for (std::size_t i{}; i < count; ++i)
                {
                    if (token.stop_requested() ||
                        (job.control && (job.control->cancelled || job.control->user_paused || job.control->paused)))
                    {
                        throw std::runtime_error{"Task cancelled."};
                    }
                    const std::uint64_t size = (i == count - 1)
                        ? job.batch_size - static_cast<std::uint64_t>(count - 1) * content_size_max_base64
                        : content_size_max_base64;
                    blob_str_opt_t blob{
                        .m_id{job.content_ids[i]},
                        .m_name{nlohmann::json{
                            {"parent", job.chunk_id},
                            {"parent_account", job.chunk_owner}
                        }.dump()}
                    };
                    std::string content(size, 0);
                    stream.read(content.data(), static_cast<std::streamsize>(size));
                    if (stream.gcount() != static_cast<std::streamsize>(size))
                        throw std::runtime_error{"The upload source could not be read completely."};
                    auto name = nlohmann::json::parse(*blob.m_name);
                    blob.m_content = content_blob_encode(std::move(content), job.content_zstd, name);
                    blob.m_name = name.dump();
                    result.blobs.push_back(std::move(blob));
                }
            }
            catch (const std::exception& error)
            {
                result.blobs.clear();
                result.lease.release();
                result.error = error.what();
            }

            {
                std::lock_guard lock{mutex};
                active.erase(job.chunk_id);
                const bool still_owned = owners.contains(job.chunk_id);
                const bool still_valid = still_owned && !stopping && !token.stop_requested() &&
                    (!job.control || (!job.control->cancelled && !job.control->user_paused && !job.control->paused));
                if (still_valid)
                {
                    ready.emplace(job.chunk_id, std::move(result));
                }
                else
                {
                    result.blobs.clear();
                    result.lease.release();
                    erase_owner_locked(job.chunk_id);
                }
            }
        }
    }
};

upload_prefetch_pool_t::upload_prefetch_pool_t(std::shared_ptr<payload_budget_t> budget, std::size_t worker_count)
: m_impl{std::make_unique<implementation_t>(std::move(budget), worker_count)}
{}

upload_prefetch_pool_t::~upload_prefetch_pool_t() = default;

auto upload_prefetch_pool_t::submit(upload_prefetch_job_t job) -> bool
{
    if (job.chunk_id.empty()) return false;
    if (job.control && (job.control->cancelled || job.control->user_paused || job.control->paused))
        return false;
    std::lock_guard lock{m_impl->mutex};
    if (m_impl->stopping) return false;
    if (m_impl->owners.contains(job.chunk_id))
        return false;
    const auto id = job.chunk_id;
    m_impl->owners.emplace(id, job.control);
    if (job.control) ++m_impl->owner_counts[job.control.get()];
    m_impl->pending.push_back(std::move(job));
    m_impl->cv.notify_one();
    return true;
}

auto upload_prefetch_pool_t::is_ready(const std::string& chunk_id) const -> bool
{
    std::lock_guard lock{m_impl->mutex};
    return m_impl->ready.contains(chunk_id);
}

auto upload_prefetch_pool_t::has_job(const std::string& chunk_id) const -> bool
{
    std::lock_guard lock{m_impl->mutex};
    return m_impl->owners.contains(chunk_id);
}

auto upload_prefetch_pool_t::try_take(const std::string& chunk_id) -> std::optional<prepared_upload_chunk_t>
{
    std::lock_guard lock{m_impl->mutex};
    const auto it = m_impl->ready.find(chunk_id);
    if (it == m_impl->ready.end())
        return std::nullopt;
    auto out = std::move(it->second);
    m_impl->ready.erase(it);
    m_impl->erase_owner_locked(chunk_id);
    return out;
}

auto upload_prefetch_pool_t::cancel_owner(const std::shared_ptr<request_control_t>& control) -> void
{
    if (!control) return;
    {
        std::lock_guard lock{m_impl->mutex};
        const auto cit = m_impl->owner_counts.find(control.get());
        if (cit == m_impl->owner_counts.end() || cit->second == 0)
            return;
        for (auto it = m_impl->pending.begin(); it != m_impl->pending.end();)
        {
            if (it->control == control)
            {
                m_impl->erase_owner_locked(it->chunk_id);
                it = m_impl->pending.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (auto it = m_impl->ready.begin(); it != m_impl->ready.end();)
        {
            const auto owner_it = m_impl->owners.find(it->first);
            if (owner_it != m_impl->owners.end() && owner_it->second == control)
            {
                m_impl->erase_owner_locked(it->first);
                it = m_impl->ready.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (auto it = m_impl->owners.begin(); it != m_impl->owners.end();)
        {
            if (it->second == control)
                it = m_impl->owners.erase(it);
            else
                ++it;
        }
        m_impl->owner_counts.erase(control.get());
    }
    if (m_impl->budget) m_impl->budget->notify_all();
}

auto upload_prefetch_pool_t::in_flight_or_ready_count() const -> std::size_t
{
    std::lock_guard lock{m_impl->mutex};
    return m_impl->pending.size() + m_impl->active.size() + m_impl->ready.size();
}

struct download_writer_t::implementation_t
{
    struct chunk_item_t
    {
        std::size_t file_index{};
        std::uint64_t generation{1};
        std::size_t chunk_index{};
        std::string path_local;
        std::uint64_t base_written{};
        std::string expected_prefix_sha256;
        std::uint64_t base_filesystem_progress{};
        bool flush_on_write{};
        bool already_decoded{};
        std::vector<std::string> raw_part_bodies;
        payload_budget_t::lease_t lease;
    };

    enum class command_kind_t
    {
        chunk,
        decoded_chunk,
        reset_file,
        close_file,
        close_all
    };

    struct command_t
    {
        command_kind_t kind{command_kind_t::chunk};
        chunk_item_t chunk;
        std::size_t file_index{};
        std::uint64_t generation{1};
        std::uint64_t base_written{};
        std::string expected_prefix_sha256;
        std::uint64_t base_filesystem_progress{};
        std::shared_ptr<std::promise<void>> ack;
    };

    struct decoded_chunk_t
    {
        std::vector<std::string> parts;
        payload_budget_t::lease_t lease;
    };

    struct file_state_t
    {
        std::uint64_t generation{1};
        bool initialized{};
        bool failed{};
        std::string path_local;
        HANDLE handle{INVALID_HANDLE_VALUE};
        std::uint64_t next_chunk_index{};
        std::uint64_t written{};
        std::string expected_prefix_sha256;
        storage_sha256_t hasher{};
        bool prefix_verified{};
        std::map<std::size_t, decoded_chunk_t> pending_decoded;

        auto close_handle() noexcept -> void
        {
            if (handle != INVALID_HANDLE_VALUE)
            {
                CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
            }
            initialized = false;
            prefix_verified = false;
        }
        ~file_state_t() { close_handle(); }
    };

    std::shared_ptr<payload_budget_t> budget;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable idle_cv;
    std::deque<command_t> commands;
    std::vector<download_write_event_t> events;
    std::map<std::size_t, file_state_t> files;
    bool busy{};
    bool stopping{};
    std::jthread worker;

    explicit implementation_t(std::shared_ptr<payload_budget_t> b)
    : budget{std::move(b)}, worker{[this](std::stop_token token) { run(token); }}
    {}

    ~implementation_t()
    {
        std::vector<std::shared_ptr<std::promise<void>>> pending_acks;
        {
            std::lock_guard lock{mutex};
            stopping = true;
            for (auto& cmd : commands)
                if (cmd.ack) pending_acks.push_back(std::move(cmd.ack));
            commands.clear();
        }
        for (auto& ack : pending_acks) ack->set_value();
        worker.request_stop();
        cv.notify_all();
        if (worker.joinable()) worker.join();
        files.clear();
    }

    static auto win32_err(const std::string& msg) -> std::string
    {
        return msg + " (Windows error " + std::to_string(GetLastError()) + ")";
    }

    static auto prepare_handle(file_state_t& fs) -> void
    {
        if (fs.handle == INVALID_HANDLE_VALUE)
        {
            const auto local_path = lgo::utf8_path(fs.path_local);
            if (local_path.has_parent_path())
            {
                std::error_code ec;
                std::filesystem::create_directories(local_path.parent_path(), ec);
            }
            std::error_code exist_err;
            const bool existed = std::filesystem::exists(local_path, exist_err);
            if (exist_err)
                throw download_io_error_t{"Cannot inspect download file."};
            if (fs.written > 0 && !existed)
                throw download_io_error_t{"Download prefix missing before resume."};
            fs.handle = CreateFileW(local_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (fs.handle == INVALID_HANDLE_VALUE)
                throw download_io_error_t{win32_err("Cannot open download file")};
        }

        LARGE_INTEGER current_size{};
        if (!GetFileSizeEx(fs.handle, &current_size))
        {
            fs.close_handle();
            throw download_io_error_t{win32_err("Cannot inspect download file size")};
        }
        const auto disk_bytes = static_cast<std::uint64_t>(current_size.QuadPart);
        if (fs.written > 0)
        {
            if (disk_bytes < fs.written)
            {
                fs.close_handle();
                throw download_io_error_t{"Download prefix truncated before resume."};
            }
            if (disk_bytes > fs.written)
            {
                LARGE_INTEGER pos{};
                pos.QuadPart = static_cast<LONGLONG>(fs.written);
                if (!SetFilePointerEx(fs.handle, pos, nullptr, FILE_BEGIN) || !SetEndOfFile(fs.handle))
                {
                    fs.close_handle();
                    throw download_io_error_t{win32_err("Cannot truncate download tail")};
                }
            }
            if (!fs.prefix_verified)
            {
                fs.hasher.reset();
                LARGE_INTEGER zero{};
                if (!SetFilePointerEx(fs.handle, zero, nullptr, FILE_BEGIN))
                {
                    fs.close_handle();
                    throw download_io_error_t{win32_err("Cannot rewind download prefix")};
                }
                std::vector<char> buf(65536);
                std::uint64_t remaining = fs.written;
                while (remaining > 0)
                {
                    const auto to_read = static_cast<DWORD>(std::min<std::uint64_t>(remaining, buf.size()));
                    DWORD got{};
                    if (!ReadFile(fs.handle, buf.data(), to_read, &got, nullptr) || got == 0)
                    {
                        fs.close_handle();
                        throw download_io_error_t{win32_err("Cannot verify download prefix")};
                    }
                    fs.hasher.update(std::string_view{buf.data(), got});
                    remaining -= got;
                }
                if (!fs.expected_prefix_sha256.empty() && fs.hasher.hex() != fs.expected_prefix_sha256)
                {
                    fs.close_handle();
                    throw download_io_error_t{"Download prefix checksum mismatch before resume."};
                }
                fs.prefix_verified = true;
            }
        }
        else
        {
            if (disk_bytes > 0)
            {
                LARGE_INTEGER zero{};
                if (!SetFilePointerEx(fs.handle, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(fs.handle))
                {
                    fs.close_handle();
                    throw download_io_error_t{win32_err("Cannot reset download file")};
                }
            }
            fs.hasher.reset();
            fs.prefix_verified = true;
        }

        LARGE_INTEGER write_pos{};
        write_pos.QuadPart = static_cast<LONGLONG>(fs.written);
        if (!SetFilePointerEx(fs.handle, write_pos, nullptr, FILE_BEGIN))
        {
            fs.close_handle();
            throw download_io_error_t{win32_err("Cannot seek download file")};
        }
        fs.initialized = true;
    }

    auto process_chunk(command_t& cmd) -> void
    {
        auto& chunk = cmd.chunk;
        auto& fs = files[chunk.file_index];
        if (chunk.generation < fs.generation)
            return;
        if (fs.failed && chunk.generation == fs.generation)
            return;
        if (chunk.generation > fs.generation)
        {
            fs.failed = false;
            fs.close_handle();
            fs.pending_decoded.clear();
            fs.generation = chunk.generation;
            fs.path_local = chunk.path_local;
            fs.next_chunk_index = chunk.base_filesystem_progress;
            fs.written = chunk.base_written;
            fs.expected_prefix_sha256 = chunk.expected_prefix_sha256;
        }
        else if (fs.path_local.empty())
        {
            fs.path_local = chunk.path_local;
            if (chunk.base_filesystem_progress >= fs.next_chunk_index)
            {
                fs.next_chunk_index = chunk.base_filesystem_progress;
                fs.written = chunk.base_written;
                fs.expected_prefix_sha256 = chunk.expected_prefix_sha256;
            }
        }
        if (chunk.chunk_index < fs.next_chunk_index)
            return;

        decoded_chunk_t decoded;
        decoded.lease = std::move(chunk.lease);
        try
        {
            if (cmd.kind == command_kind_t::decoded_chunk || chunk.already_decoded)
            {
                decoded.parts = std::move(chunk.raw_part_bodies);
            }
            else
            {
                decoded.parts.reserve(chunk.raw_part_bodies.size());
                for (const auto& body : chunk.raw_part_bodies)
                    decoded.parts.push_back(content_blob_decode(nlohmann::json::parse(body)));
                chunk.raw_part_bodies.clear();
            }
        }
        catch (const std::exception& error)
        {
            fs.failed = true;
            fs.close_handle();
            std::lock_guard lock{mutex};
            download_write_event_t ev;
            ev.file_index = chunk.file_index;
            ev.generation = fs.generation;
            ev.error = error.what();
            ev.is_io_error = false;
            events.push_back(std::move(ev));
            return;
        }

        fs.pending_decoded.emplace(chunk.chunk_index, std::move(decoded));

        if (!fs.pending_decoded.contains(fs.next_chunk_index))
            return;

        std::uint64_t batch_bytes{};
        try
        {
            if (!fs.initialized)
                prepare_handle(fs);

            auto tmp_next = fs.next_chunk_index;
            auto tmp_written = fs.written;
            auto tmp_hasher = fs.hasher;
            for (auto it = fs.pending_decoded.find(tmp_next);
                 it != fs.pending_decoded.end();
                 it = fs.pending_decoded.find(tmp_next))
            {
                for (const auto& slice : it->second.parts)
                {
                    const char* data = slice.data();
                    std::size_t rem = slice.size();
                    while (rem > 0)
                    {
                        const auto n = static_cast<DWORD>(std::min<std::size_t>(rem, 0x40000000));
                        DWORD written_now{};
                        if (!WriteFile(fs.handle, data, n, &written_now, nullptr) || written_now == 0)
                            throw download_io_error_t{win32_err("Cannot write download file")};
                        data += written_now;
                        rem -= written_now;
                    }
                    tmp_hasher.update(slice);
                    batch_bytes += slice.size();
                    tmp_written += slice.size();
                }
                ++tmp_next;
            }

            if (chunk.flush_on_write && fs.handle != INVALID_HANDLE_VALUE)
            {
                if (!FlushFileBuffers(fs.handle))
                    throw download_io_error_t{win32_err("Cannot flush download file")};
            }

            // Commit state and erase decoded buffers only after FlushFileBuffers succeeds.
            for (auto i = fs.next_chunk_index; i < tmp_next; ++i)
                fs.pending_decoded.erase(i);
            fs.next_chunk_index = tmp_next;
            fs.written = tmp_written;
            fs.hasher = std::move(tmp_hasher);
            const auto new_sha = fs.written > 0 ? fs.hasher.hex() : std::string{};
            fs.expected_prefix_sha256 = new_sha;
            std::lock_guard lock{mutex};
            download_write_event_t ev;
            ev.file_index = chunk.file_index;
            ev.generation = fs.generation;
            ev.next_filesystem_progress = fs.next_chunk_index;
            ev.bytes_written = batch_bytes;
            ev.total_written = fs.written;
            ev.prefix_sha256 = new_sha;
            events.push_back(std::move(ev));
        }
        catch (const download_io_error_t& error)
        {
            fs.failed = true;
            fs.close_handle();
            std::lock_guard lock{mutex};
            download_write_event_t ev;
            ev.file_index = chunk.file_index;
            ev.generation = fs.generation;
            ev.error = error.what();
            ev.is_io_error = true;
            events.push_back(std::move(ev));
        }
        catch (const std::exception& error)
        {
            fs.failed = true;
            fs.close_handle();
            std::lock_guard lock{mutex};
            download_write_event_t ev;
            ev.file_index = chunk.file_index;
            ev.generation = fs.generation;
            ev.error = std::string{"Cannot write download file ("} + error.what() + ")";
            ev.is_io_error = true;
            events.push_back(std::move(ev));
        }
    }

    auto run(std::stop_token token) -> void
    {
        while (!token.stop_requested())
        {
            command_t cmd;
            {
                std::unique_lock lock{mutex};
                cv.wait(lock, [this, &token]
                {
                    return stopping || token.stop_requested() || !commands.empty();
                });
                if (stopping || token.stop_requested())
                    return;
                cmd = std::move(commands.front());
                commands.pop_front();
                busy = true;
            }

            if (cmd.kind == command_kind_t::close_file)
            {
                if (const auto it = files.find(cmd.file_index); it != files.end())
                    it->second.close_handle();
                if (cmd.ack) cmd.ack->set_value();
            }
            else if (cmd.kind == command_kind_t::close_all)
            {
                for (auto& [idx, fs] : files)
                    fs.close_handle();
                if (cmd.ack) cmd.ack->set_value();
            }
            else if (cmd.kind == command_kind_t::reset_file)
            {
                auto& fs = files[cmd.file_index];
                fs.failed = false;
                fs.close_handle();
                fs.pending_decoded.clear();
                fs.generation = cmd.generation;
                fs.next_chunk_index = cmd.base_filesystem_progress;
                fs.written = cmd.base_written;
                fs.expected_prefix_sha256 = std::move(cmd.expected_prefix_sha256);
            }
            else
            {
                process_chunk(cmd);
            }

            {
                std::lock_guard lock{mutex};
                busy = false;
            }
            idle_cv.notify_all();
        }
    }
};

download_writer_t::download_writer_t(std::shared_ptr<payload_budget_t> budget)
: m_impl{std::make_unique<implementation_t>(std::move(budget))}
{}

download_writer_t::~download_writer_t() = default;

auto download_writer_t::enqueue_chunk(std::size_t file_index, std::uint64_t generation, std::size_t chunk_index,
                                      std::string path_local, std::uint64_t base_written,
                                      std::string expected_prefix_sha256, std::uint64_t base_filesystem_progress,
                                      bool flush_on_write, std::vector<std::string> raw_part_bodies,
                                      payload_budget_t::lease_t lease) -> void
{
    {
        std::lock_guard lock{m_impl->mutex};
        if (m_impl->stopping) return;
        implementation_t::command_t cmd;
        cmd.kind = implementation_t::command_kind_t::chunk;
        cmd.chunk = {
            .file_index = file_index,
            .generation = generation,
            .chunk_index = chunk_index,
            .path_local = std::move(path_local),
            .base_written = base_written,
            .expected_prefix_sha256 = std::move(expected_prefix_sha256),
            .base_filesystem_progress = base_filesystem_progress,
            .flush_on_write = flush_on_write,
            .already_decoded = false,
            .raw_part_bodies = std::move(raw_part_bodies),
            .lease = std::move(lease)
        };
        m_impl->commands.push_back(std::move(cmd));
    }
    m_impl->cv.notify_one();
}

auto download_writer_t::enqueue_decoded_chunk(std::size_t file_index, std::uint64_t generation, std::size_t chunk_index,
                                              std::string path_local, std::uint64_t base_written,
                                              std::string expected_prefix_sha256, std::uint64_t base_filesystem_progress,
                                              bool flush_on_write, std::vector<std::string> decoded_parts,
                                              payload_budget_t::lease_t lease) -> void
{
    {
        std::lock_guard lock{m_impl->mutex};
        if (m_impl->stopping) return;
        implementation_t::command_t cmd;
        cmd.kind = implementation_t::command_kind_t::decoded_chunk;
        cmd.chunk = {
            .file_index = file_index,
            .generation = generation,
            .chunk_index = chunk_index,
            .path_local = std::move(path_local),
            .base_written = base_written,
            .expected_prefix_sha256 = std::move(expected_prefix_sha256),
            .base_filesystem_progress = base_filesystem_progress,
            .flush_on_write = flush_on_write,
            .already_decoded = true,
            .raw_part_bodies = std::move(decoded_parts),
            .lease = std::move(lease)
        };
        m_impl->commands.push_back(std::move(cmd));
    }
    m_impl->cv.notify_one();
}

auto download_writer_t::reset_file(std::size_t file_index, std::uint64_t new_generation,
                                   std::uint64_t base_written, std::string expected_prefix_sha256,
                                   std::uint64_t base_filesystem_progress) -> void
{
    {
        std::lock_guard lock{m_impl->mutex};
        if (m_impl->stopping) return;
        implementation_t::command_t cmd;
        cmd.kind = implementation_t::command_kind_t::reset_file;
        cmd.file_index = file_index;
        cmd.generation = new_generation;
        cmd.base_written = base_written;
        cmd.expected_prefix_sha256 = std::move(expected_prefix_sha256);
        cmd.base_filesystem_progress = base_filesystem_progress;
        m_impl->commands.push_back(std::move(cmd));
    }
    m_impl->cv.notify_one();
}

auto download_writer_t::poll_events() -> std::vector<download_write_event_t>
{
    std::lock_guard lock{m_impl->mutex};
    std::vector<download_write_event_t> out;
    out.swap(m_impl->events);
    return out;
}

auto download_writer_t::close_file(std::size_t file_index) -> void
{
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();
    {
        std::lock_guard lock{m_impl->mutex};
        if (m_impl->stopping) return;
        implementation_t::command_t cmd;
        cmd.kind = implementation_t::command_kind_t::close_file;
        cmd.file_index = file_index;
        cmd.ack = std::move(promise);
        m_impl->commands.push_back(std::move(cmd));
    }
    m_impl->cv.notify_one();
    future.wait();
}

auto download_writer_t::close_file_async(std::size_t file_index) -> void
{
    {
        std::lock_guard lock{m_impl->mutex};
        if (m_impl->stopping) return;
        implementation_t::command_t cmd;
        cmd.kind = implementation_t::command_kind_t::close_file;
        cmd.file_index = file_index;
        m_impl->commands.push_back(std::move(cmd));
    }
    m_impl->cv.notify_one();
}

auto download_writer_t::close_all_handles() -> void
{
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();
    {
        std::lock_guard lock{m_impl->mutex};
        if (m_impl->stopping) return;
        implementation_t::command_t cmd;
        cmd.kind = implementation_t::command_kind_t::close_all;
        cmd.ack = std::move(promise);
        m_impl->commands.push_back(std::move(cmd));
    }
    m_impl->cv.notify_one();
    future.wait();
}

auto download_writer_t::close_all_handles_async() -> void
{
    {
        std::lock_guard lock{m_impl->mutex};
        if (m_impl->stopping) return;
        implementation_t::command_t cmd;
        cmd.kind = implementation_t::command_kind_t::close_all;
        m_impl->commands.push_back(std::move(cmd));
    }
    m_impl->cv.notify_one();
}

auto download_writer_t::wait_idle() -> void
{
    std::unique_lock lock{m_impl->mutex};
    m_impl->idle_cv.wait(lock, [this]
    {
        return m_impl->stopping || (!m_impl->busy && m_impl->commands.empty());
    });
}

auto download_writer_t::has_pending_work() const -> bool
{
    std::lock_guard lock{m_impl->mutex};
    return m_impl->busy || !m_impl->commands.empty() || !m_impl->events.empty();
}
