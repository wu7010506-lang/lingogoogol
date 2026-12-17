module;

#include <nlohmann/json.hpp>

module storage.google.drive.blob_queue;

import std;

import external.curl;
import lgo.io.file;

import storage.http.curl;
import storage.google.account;
import storage.google.easy;
import storage.google.batch;
import storage.google.drive.blob;

namespace
{
    constexpr std::size_t project_refill_limit{ 4 };
    std::mutex project_refill_mutex;
    std::map<std::string, std::size_t> project_refill_inflight;

    auto account_project(google_account_t* account) -> std::string
    {
        if (!account) return {};
        const auto address = account->address();
        const auto at = address.find('@');
        return at == std::string::npos ? address : address.substr(at + 1);
    }

    auto try_acquire_project_slots(const std::string& project, std::size_t requested) -> std::size_t
    {
        if (!requested) return 0;
        std::lock_guard lock{ project_refill_mutex };
        auto& count = project_refill_inflight[project];
        if (count >= project_refill_limit) return 0;
        const auto granted = std::min(requested, project_refill_limit - count);
        count += granted;
        return granted;
    }

    auto release_project_slots(const std::string& project, std::size_t count) -> void
    {
        if (!count) return;
        std::lock_guard lock{ project_refill_mutex };
        auto found = project_refill_inflight.find(project);
        if (found == project_refill_inflight.end()) return;
        if (found->second <= count) project_refill_inflight.erase(found);
        else found->second -= count;
    }
}

auto blob_queue_t::process() -> void
{
    using namespace std::chrono_literals;

    auto &multi{*m_worker};
    constexpr std::size_t max_generate_count{1000}, account_inflight_limit{2},
                          reserve_low{1000}, reserve_high{2000};
    struct inflight_req_t
    {
        std::size_t requested{};
        std::string space;
    };
    std::vector<google_easy_t> easy_idle_arr(account_inflight_limit);
    std::map<CURL*, inflight_req_t> inflight_reqs;
    std::size_t pending_ids{};
    bool refilling_to_high{};
    std::uint64_t last_wake_seq{};
    std::size_t project_slots{};
    const auto project = account_project(m_account);
    struct slot_guard_t
    {
        const std::string& project;
        std::size_t& slots;
        ~slot_guard_t() { release_project_slots(project, slots); }
    } slot_guard{project, project_slots};
    struct worker_stop_guard_t
    {
        std::unique_ptr<curl_multi_worker_t>& worker;
        ~worker_stop_guard_t()
        {
            // Drain multi worker and release AIMD leases before releasing project refill slots.
            if (worker) worker->stop();
        }
    } worker_stop_guard{m_worker};
    for (auto& easy : easy_idle_arr)
    {
        easy = google_easy_t{ curl_easy_t{} };
        easy.control_set(m_control);
        easy.m_account_context = std::shared_ptr<google_account_t>{m_account, [](google_account_t *) {}};
    }

    while (!(m_close && *m_close) && !m_stopped)
    {
        {
            std::unique_lock wait_lock{ m_mutex };
            const bool need_work = !m_clearing &&
                (refilling_to_high || (m_id.size() + pending_ids) < std::max(reserve_low, m_demand_target));
            const bool idle = inflight_reqs.empty() && !need_work;
            m_condition_variable.wait_for(wait_lock, idle ? 500ms : 100ms,
                [this, last_wake_seq]
                {
                    return m_stopped.load() || (m_close && *m_close) || m_wake_seq != last_wake_seq;
                });
            last_wake_seq = m_wake_seq;
        }
        if ((m_close && *m_close) || m_stopped)
            return;
        std::chrono::high_resolution_clock::time_point now{ std::chrono::high_resolution_clock::now() };
        std::unique_lock cycle_lock{ m_mutex };
        m_cycle_time.push_back(now);
        while (m_cycle_time.front() <= now - 1s)
        {
            m_cycle_time.pop_front();
        }
        cycle_lock.unlock();

        multi.run();
        while (true)
        {
            if (!multi.ready_nonempty())
            {
                break;
            }
            auto response{multi.ready_get_unique()};
            google_easy_t easy{std::move(dynamic_cast<google_easy_t &>(*response))};
            inflight_req_t meta{};
            if (const auto it = inflight_reqs.find(easy.interface_get()); it != inflight_reqs.end())
            {
                meta = it->second;
                pending_ids = pending_ids >= meta.requested ? (pending_ids - meta.requested) : 0;
                inflight_reqs.erase(it);
            }
            if (project_slots)
            {
                --project_slots;
                release_project_slots(project, 1);
            }
            bool cleared_snapshot{};
            {
                std::unique_lock lock{ m_mutex };
                if (m_stopped)
                    return;
                cleared_snapshot = m_cleared;
            }
            std::vector<std::string> ids;
            if (!cleared_snapshot)
                ids = blob_generate_ids_parse(easy.payload(), meta.space);
            std::unique_lock lock{ m_mutex };
            if (m_stopped)
                return;
            if (!m_cleared && !ids.empty())
            {
                std::vector<std::string> unique_ids;
                unique_ids.reserve(ids.size());
                for (auto& id : ids)
                {
                    if (!m_id_counts.contains(id))
                        unique_ids.push_back(std::move(id));
                }
                append_locked(unique_ids);
                if (m_demand_target > 0 && m_id.size() >= m_demand_target)
                    m_demand_target = 0;
                m_condition_variable.notify_all();
            }
            easy.clear();
            m_cleared = false;
            easy_idle_arr.push_back(std::move(easy));
        }

        std::unique_lock lock{ m_mutex };
        const auto target = std::max(reserve_high, m_demand_target);
        const auto trigger = std::max(reserve_low, m_demand_target);
        auto projected = m_id.size() + pending_ids;
        if (!m_clearing && projected < trigger)
            refilling_to_high = true;
        if (m_clearing || projected >= target)
            refilling_to_high = false;
        if (!refilling_to_high || projected >= target)
            continue;

        const auto account_room = inflight_reqs.size() < account_inflight_limit
            ? account_inflight_limit - inflight_reqs.size()
            : std::size_t{0};
        const auto max_needed = ((target - projected) + max_generate_count - 1) / max_generate_count;
        const auto wanted = std::min({account_room, easy_idle_arr.size(), max_needed});
        lock.unlock();
        if (!wanted) continue;
        const auto submit_count = try_acquire_project_slots(project, wanted);
        project_slots += submit_count;
        for (std::size_t submitted{}; submitted < submit_count; ++submitted)
        {
            const auto remaining_gap = target > projected ? (target - projected) : std::size_t{0};
            if (!remaining_gap)
            {
                --project_slots;
                release_project_slots(project, 1);
                continue;
            }
            const auto req_count = std::min(max_generate_count, remaining_gap);
            google_easy_t easy{ std::move(easy_idle_arr.back()) };
            easy_idle_arr.pop_back();
            const std::string space = (m_account && m_account->appdata()) ? "appDataFolder" : "drive";
            blob_generate_ids(easy, req_count, space);
            inflight_reqs.emplace(easy.interface_get(), inflight_req_t{ req_count, space });
            pending_ids += req_count;
            projected += req_count;
            m_planned_refills.fetch_add(1, std::memory_order_relaxed);
            multi.add(std::move(easy));
        }
    }
    return;
}

auto blob_queue_t::refill_legacy_sync(std::size_t deficit, const std::atomic_bool* cancelled,
                                        const std::shared_ptr<request_control_t>& task_control)
    -> std::vector<std::string>
{
    if (!deficit) return {};
    if ((cancelled && cancelled->load()) || (task_control && task_control->cancelled) || m_stopped.load())
        throw std::runtime_error{m_stopped.load() ? "Blob queue stopped." : "Task cancelled."};
    const auto chunk = std::min<std::size_t>(100, deficit);
    if (task_control && m_control)
        m_control->retry_limit = task_control->retry_limit.load();
    google_batch_t batch;
    batch.boundary_set("+");
    batch.control_set(m_control);
    batch.set_secondary_control(task_control);
    batch.set_external_cancel(cancelled);
    batch.m_throw_on_pause = true;
    batch.m_account_context = std::shared_ptr<google_account_t>{m_account, [](google_account_t *) {}};
    batch.path_set("/drive/v3");
    for (std::size_t i{}; i < chunk; ++i)
        blob_upload(batch, "", "");
    batch.method_post();
    m_planned_creations.fetch_add(chunk, std::memory_order_relaxed);
    batch.run();
    if (m_stopped.load()) throw std::runtime_error{"Blob queue stopped."};
    if ((cancelled && cancelled->load()) || (task_control && task_control->cancelled))
        throw std::runtime_error{"Task cancelled."};
    std::vector<std::string> out;
    out.reserve(chunk);
    for (std::size_t i{}; i < chunk; ++i)
        out.push_back(nlohmann::json::parse(batch.response_get(i).body_get()).at("id").get<std::string>());
    return out;
}

auto blob_queue_t::start_worker_locked() -> void
{
    m_thread_exited = false;
    m_thread = std::thread{ [this]
    {
        std::exception_ptr worker_error;
        try { process(); }
        catch (...)
        {
            worker_error = std::current_exception();
        }
        {
            std::unique_lock lock{ m_mutex };
            if (worker_error && !m_stopped) m_error = worker_error;
            m_thread_exited = true;
        }
        m_condition_variable.notify_all();
    } };
}

blob_queue_t::blob_queue_t(std::filesystem::path path, google_account_t* account,
                           const std::atomic_bool* close, blob_queue_mode_t mode, bool start_worker)
: m_path{ path }, m_account{ account }, m_close{ close }, m_mode{ mode }
{
    recover_locked();
    std::unique_lock lock{ m_mutex };
    if (m_mode == blob_queue_mode_t::generated && start_worker)
        start_worker_locked();
    else
        m_thread_exited = true;
    return;
}

auto blob_queue_t::start() noexcept -> void
{
    try
    {
        std::lock_guard stop_lock{m_stop_mutex};
        std::unique_lock lock{m_mutex};
        if (m_mode != blob_queue_mode_t::generated || m_stopped || (m_close && *m_close) || m_thread.joinable())
            return;
        start_worker_locked();
    }
    catch (...)
    {
        std::unique_lock lock{m_mutex};
        m_error = std::current_exception();
        m_thread_exited = true;
        m_condition_variable.notify_all();
    }
}

auto blob_queue_t::stop() -> void
{
    std::lock_guard stop_lock{m_stop_mutex};
    // Publish cancellation under the same mutex as get()'s predicate to avoid lost wakeups.
    {
        std::unique_lock lock{ m_mutex };
        m_stopped = true;
    }
    if (m_control) m_control->cancel();
    m_condition_variable.notify_all();
    if (m_worker) m_worker->stop();
    if (m_thread.joinable())
        m_thread.join();
    reserve_return();
}

auto blob_queue_t::reserve_return() noexcept -> void
{
    try
    {
        std::unique_lock lock{m_mutex};
        if (m_mode != blob_queue_mode_t::generated || m_reserve_returned) return;
        m_reserve_returned = true;
        if (m_id.empty()) return;
        std::error_code ec;
        // A removed space deletes this file; do not bring it back.
        if (!std::filesystem::exists(m_path, ec)) return;
        storage_atomic_write(m_path, nlohmann::json(m_id).dump());
    }
    catch (...) {} // Only unused IDs are lost.
}

blob_queue_t::~blob_queue_t()
{
    stop();
    return;
}

auto blob_queue_t::get() -> std::string
{
    if (m_mode == blob_queue_mode_t::legacy)
        return get(1, nullptr).front();
    std::unique_lock lock{m_mutex};
    if (m_needs_recovery) recover_locked();
    if (m_id.size() <= 1 && m_demand_target < 2)
    {
        m_demand_target = 2;
        ++m_wake_seq;
        m_condition_variable.notify_all();
    }
    while (!m_stopped && !m_error && !m_control->paused && (m_clearing || m_id.size() <= 1))
        m_condition_variable.wait_for(lock, std::chrono::milliseconds{50});
    if (m_stopped)
        throw std::runtime_error{"Blob queue stopped."};
    if (m_error) std::rethrow_exception(m_error);
    if (m_control->paused)
        throw std::runtime_error{m_control->reason()};
    auto result{m_id.back()};
    trim_locked(1);
    if (m_id.size() < 1000)
    {
        ++m_wake_seq;
        m_condition_variable.notify_all();
    }
    return result;
}

auto blob_queue_t::get(std::uint64_t count, const std::atomic_bool *cancelled,
                       const std::shared_ptr<request_control_t>& task_control) -> std::vector<std::string>
{
    std::unique_lock lock{ m_mutex };
    if (m_needs_recovery) recover_locked();
    if (m_mode == blob_queue_mode_t::legacy)
    {
        while (true)
        {
            if ((cancelled && cancelled->load()) || (task_control && task_control->cancelled))
                throw std::runtime_error{"Task cancelled."};
            if (m_stopped) throw std::runtime_error{ "Blob queue stopped." };
            if (m_error) std::rethrow_exception(m_error);
            if (m_control->paused)
                throw std::runtime_error{m_control->reason()};
            if (m_clearing)
            {
                m_condition_variable.wait_for(lock, std::chrono::milliseconds{50});
                continue;
            }
            if (m_id.size() >= count) break;
            const auto deficit = static_cast<std::size_t>(count - m_id.size());
            lock.unlock();
            auto created = refill_legacy_sync(deficit, cancelled, task_control);
            lock.lock();
            if (m_needs_recovery) recover_locked();
            if (!m_cleared && !created.empty())
                append_locked(created);
        }
        std::vector<std::string> out{ m_id.end()-count, m_id.end() };
        trim_locked(count);
        return out;
    }
    if (count > m_id.size() && count > m_demand_target)
    {
        m_demand_target = static_cast<std::size_t>(count);
        ++m_wake_seq;
        m_condition_variable.notify_all();
    }
    while (!m_stopped && !m_error && !m_control->paused && (m_clearing || m_id.size() < count))
    {
        if (cancelled && cancelled->load())
            throw std::runtime_error{"Task cancelled."};
        m_condition_variable.wait_for(lock, std::chrono::milliseconds{50});
    }
    if (cancelled && cancelled->load())
        throw std::runtime_error{"Task cancelled."};
    if (m_stopped) throw std::runtime_error{ "Blob queue stopped." };
    if (m_error) std::rethrow_exception(m_error);
    if (m_control->paused)
        throw std::runtime_error{m_control->reason()};
    std::vector<std::string> out{ m_id.end()-count, m_id.end() };
    trim_locked(count);
    if (m_id.size() < 1000)
    {
        ++m_wake_seq;
        m_condition_variable.notify_all();
    }
    return out;
}

auto blob_queue_t::check_error() const -> void
{
    std::unique_lock lock{ m_mutex };
    if (m_error) std::rethrow_exception(m_error);
    if (m_control->paused)
        throw std::runtime_error{m_control->reason()};
}

auto blob_queue_t::count() -> std::uint64_t
{
    std::unique_lock lock{ m_mutex };
    return m_id.size();
}

auto blob_queue_t::cycle_rate() const -> std::uint64_t
{
    std::unique_lock lock{ m_mutex };
    return m_cycle_time.size();
}

auto blob_queue_t::clear_begin() -> void
{
    std::unique_lock lock{ m_mutex };
    m_clearing = true;
    return;
}

auto blob_queue_t::clear_end() -> void
{
    std::unique_lock lock{ m_mutex };
    if (m_needs_recovery) recover_locked();
    trim_locked(m_id.size());
    m_cleared = true;
    m_clearing = false;
    ++m_wake_seq;
    lock.unlock();
    m_condition_variable.notify_all();
    return;
}

auto blob_queue_t::recover_locked() -> void
{
    auto journal=m_path; journal+=".tail";
    if (std::filesystem::exists(journal))
    {
        const auto edit=nlohmann::json::parse(storage_read(journal));
        storage_rewrite_tail(m_path,edit.at("offset"),edit.at("tail").get<std::string>());
    }
    if (!std::filesystem::exists(m_path)) storage_atomic_write(m_path,"[]");
    const auto content=storage_read(m_path);
    const auto ids=nlohmann::json::parse(content).get<std::deque<std::string>>();
    m_file_size=content.size();
    // Existing queues can contain whitespace. Canonicalize once at load;
    // subsequent edits serialize only the IDs being appended or removed.
    const auto canonical=nlohmann::json(ids).dump();
    if (m_mode == blob_queue_mode_t::generated)
    {
        // The edit journal describes the full file; drop it before emptying that.
        std::filesystem::remove(journal);
        if (!ids.empty()) storage_atomic_write(m_path,"[]");
    }
    else if (content!=canonical) write_tail_locked(0,canonical);
    m_id=ids;
    m_id_counts.clear();
    for (const auto& id : m_id) ++m_id_counts[id];
    m_needs_recovery=false;
}
auto blob_queue_t::write_tail_locked(std::uint64_t offset, const std::string& tail) -> void
{
    auto journal=m_path; journal+=".tail";
    m_needs_recovery=true;
    // Keep the latest edit even after success: replay is idempotent. It also
    // repairs a truncated/partially overwritten JSON suffix after termination.
    // Replacing this small journal durably always precedes editing live bytes.
    storage_atomic_write(journal,nlohmann::json{{"offset",offset},{"tail",tail}}.dump());
    storage_rewrite_tail(m_path,offset,tail);
    m_file_size=offset+tail.size();
    m_needs_recovery=false;
}
auto blob_queue_t::append_locked(const std::vector<std::string>& ids) -> void
{
    if (m_needs_recovery) recover_locked();
    if (ids.empty()) return;
    if (m_mode == blob_queue_mode_t::legacy)
    {
        auto tail=nlohmann::json(ids).dump().substr(1);
        if (!m_id.empty()) tail.insert(tail.begin(),',');
        write_tail_locked(m_file_size-1,tail);
    }
    for (const auto& id : ids) ++m_id_counts[id];
    m_id.insert(m_id.end(),ids.begin(),ids.end());
}
auto blob_queue_t::trim_locked(std::size_t count) -> void
{
    if (!count) return;
    auto size=m_file_size;
    for (auto entry=m_id.end()-count;entry!=m_id.end();++entry)
    {
        size-=nlohmann::json(*entry).dump().size()+1;
        if (const auto it = m_id_counts.find(*entry); it != m_id_counts.end())
        {
            if (--it->second == 0) m_id_counts.erase(it);
        }
    }
    if (count==m_id.size()) size=2;
    if (m_mode == blob_queue_mode_t::legacy) write_tail_locked(size-1,"]");
    m_id.erase(m_id.end()-count,m_id.end());
}

auto blob_queue_t::retry() -> void
{
    std::lock_guard stop_lock{m_stop_mutex};
    if (m_mode == blob_queue_mode_t::legacy)
    {
        std::unique_lock lock{ m_mutex };
        if (m_stopped || (m_close && *m_close)) return;
        m_error = {};
        m_account->retry();
        m_control->retry();
        m_condition_variable.notify_all();
        return;
    }
    std::thread exited_thread;
    bool need_restart{};
    {
        std::unique_lock lock{m_mutex};
        if (m_stopped || (m_close && *m_close)) return;
        m_error = {};
        m_account->retry();
        m_control->retry();
        need_restart = m_thread_exited;
        if (m_thread_exited && m_thread.joinable())
        {
            exited_thread = std::move(m_thread);
        }
    }
    if (exited_thread.joinable())
    {
        exited_thread.join();
    }
    if (need_restart)
    {
        if (m_worker) m_worker->stop();
        std::unique_lock lock{m_mutex};
        if (!m_stopped && !(m_close && *m_close) && m_thread_exited && !m_thread.joinable())
        {
            m_worker = std::make_unique<curl_multi_worker_t>();
            start_worker_locked();
        }
    }
    m_condition_variable.notify_all();
}
