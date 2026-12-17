module;
#include <nlohmann/json.hpp>
module storage.kernel.runtime;
import std;
import lgo.io.file;
import storage.kernel.load;
import storage.google;
import storage.http;
import storage.state;

namespace
{
    auto queue_path(std::string_view address) -> std::filesystem::path
    {
        return std::filesystem::path{"blob_queue"}/storage_digest(address);
    }
    auto generated_queue_path(std::string_view address, bool appdata) -> std::filesystem::path
    {
        return std::filesystem::path{"blob_queue"}/
            ("gen_" + storage_digest(std::string{address} + "|" + (appdata ? "appDataFolder" : "drive")));
    }
    auto clear_path(std::string_view address) -> std::filesystem::path
    {
        return "clear." + storage_digest(address);
    }
    auto is_canonical_clear_marker(std::string_view name) -> bool
    {
        if (name.size() != 70 || !name.starts_with("clear.")) return false;
        for (const char ch : name.substr(6))
        {
            const bool hex{(ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')};
            if (!hex) return false;
        }
        return true;
    }
    auto validate_clear_checkpoint_json(const nlohmann::json& saved,
                                      std::set<std::string>& accounts_out,
                                      bool& user_cancelled_out,
                                      std::string& clear_id_out,
                                      std::string* space_id_out = nullptr) -> bool
    {
        accounts_out.clear();
        user_cancelled_out = false;
        clear_id_out.clear();
        if (space_id_out) space_id_out->clear();
        if (!saved.is_object() || !saved.contains("accounts") || !saved.at("accounts").is_array())
            return false;
        for (const auto& address : saved.at("accounts"))
        {
            if (!address.is_string() || address.get<std::string>().empty())
                return false;
            accounts_out.insert(address.get<std::string>());
        }
        if (accounts_out.empty())
            return false;
        if (const auto uc = saved.find("user_cancelled"); uc != saved.end())
        {
            if (!uc->is_boolean()) return false;
            user_cancelled_out = uc->get<bool>();
        }
        if (const auto cid = saved.find("clear_id"); cid != saved.end())
        {
            if (!cid->is_string() || cid->get<std::string>().empty()) return false;
            clear_id_out = cid->get<std::string>();
        }
        if (const auto sid = saved.find("space_id"); sid != saved.end())
        {
            if (!sid->is_string() || sid->get<std::string>().empty()) return false;
            if (space_id_out) *space_id_out = sid->get<std::string>();
        }
        const bool has_ids{ saved.contains("ids") };
        const bool has_completed{ saved.contains("completed") };
        if (has_ids != has_completed)
            return false;
        if (has_ids)
        {
            if (!saved.at("ids").is_array() || !saved.at("completed").is_array())
                return false;
            for (const auto& item : saved.at("ids"))
            {
                if (!item.is_object() ||
                    !item.contains("id") || !item.at("id").is_string() || item.at("id").get<std::string>().empty() ||
                    !item.contains("account") || !item.at("account").is_string() ||
                    !accounts_out.contains(item.at("account").get<std::string>()) ||
                    !item.contains("kind") || !item.at("kind").is_string())
                    return false;
                const auto& kind = item.at("kind").get<std::string>();
                if (kind != "file" && kind != "folder")
                    return false;
            }
            for (const auto& comp : saved.at("completed"))
            {
                if (!comp.is_string() || comp.get<std::string>().empty())
                    return false;
            }
        }
        if (const auto nra = saved.find("new_root_account"); nra != saved.end())
        {
            if (!nra->is_string() || nra->get<std::string>().empty() ||
                !accounts_out.contains(nra->get<std::string>()))
                return false;
        }
        if (const auto nr = saved.find("new_root"); nr != saved.end())
        {
            if (!nr->is_string() || nr->get<std::string>().empty() || !saved.contains("new_root_account"))
                return false;
        }
        return true;
    }
} // namespace
auto storage_service_accounts(const std::filesystem::path& directory)
    -> std::vector<service_account_file_t>
{
    std::vector<service_account_file_t> accounts;
    const auto registry = directory / "accounts.json";
    if (!std::filesystem::exists(registry)) return accounts;
    // Only successful in-app provisioning registers a key. Unrelated JSON
    // files dropped in key/ are intentionally never enumerated or opened.
    const auto managed = nlohmann::json::parse(storage_read(registry));
    for (const auto& [address,path] : managed.items())
        accounts.push_back({address,path.get<std::string>()});
    std::ranges::sort(accounts, [](const auto& a, const auto& b)
        { return std::tie(a.address,a.account_path) < std::tie(b.address,b.account_path); });
    return accounts;
}
auto storage_inspect_clear_checkpoint(const std::string& storage_id,
                                    const std::set<std::string>& session_accounts)
    -> clear_checkpoint_check_t
{
    clear_checkpoint_check_t out;
    const auto marker = clear_path(storage_id);
    if (!std::filesystem::exists(marker))
        return out;
    out.exists = true;
    try
    {
        const auto saved = nlohmann::json::parse(storage_read(marker), nullptr, false);
        std::set<std::string> checkpoint_accounts;
        std::string marker_space_id;
        if (!validate_clear_checkpoint_json(saved, checkpoint_accounts, out.user_cancelled,
                                            out.clear_id, &marker_space_id))
        {
            out.error = "未完成的清除紀錄格式無效，已保留紀錄並停止清除";
            return out;
        }
        if (!marker_space_id.empty() && marker_space_id != storage_id)
        {
            out.error = "未完成的清除紀錄空間識別不符，已保留紀錄並停止清除";
            return out;
        }
        out.valid = true;
        out.accounts_match = (checkpoint_accounts == session_accounts);
        if (!out.accounts_match)
            out.error = "空間關聯帳戶與未完成的清除紀錄不一致，已保留紀錄並停止清除";
        out.snapshot = saved;
        return out;
    }
    catch (...)
    {
        out.error = "無法讀取未完成的清除紀錄，已保留紀錄並停止清除";
        return out;
    }
}
storage_runtime_t::storage_runtime_t(std::atomic_bool* close) : m_close{close}
{
}
auto storage_runtime_t::space_mutex(const std::string& storage_id) -> std::shared_ptr<std::mutex>
{
    std::lock_guard lock{m_mutex};
    auto& entry = m_space_locks[storage_id];
    if (!entry) entry = std::make_shared<std::mutex>();
    return entry;
}
auto storage_runtime_t::sync_spaces(const std::vector<storage_space_t>& spaces) -> void
{
    std::vector<std::pair<std::string, std::shared_ptr<google_account_t>>> to_rebuild;
    std::error_code scan1_ec;
    {
        std::lock_guard lock{m_mutex};
        m_has_known_spaces = true;
        m_known_spaces.clear();
        for (const auto& space : spaces)
        {
            std::set<std::string> accounts(space.accounts.begin(), space.accounts.end());
            m_known_spaces.emplace(storage_digest(space.id), std::pair{space.id, std::move(accounts)});
        }
        const auto disk_clearing = scan_disk_clearing_accounts_locked({}, nullptr, {}, nullptr, &scan1_ec);
        if (!scan1_ec)
        {
            for (const auto& [address, account] : m_accounts)
            {
                if (m_active_clears.contains(address) || disk_clearing.contains(address))
                    continue;
                const auto q_it = m_queues.find(address);
                const auto lq_it = m_legacy_queues.find(address);
                if ((q_it != m_queues.end() && q_it->second->is_stopped()) ||
                    (lq_it != m_legacy_queues.end() && lq_it->second->is_stopped()))
                {
                    to_rebuild.emplace_back(address, account);
                }
            }
        }
    }
    std::map<std::string, std::shared_ptr<blob_queue_t>> new_queues, new_legacy;
    for (const auto& [address, account] : to_rebuild)
    {
        new_queues[address] = std::make_shared<blob_queue_t>(
            generated_queue_path(address, account->appdata()),
            account.get(), m_close, blob_queue_mode_t::generated, false);
        new_legacy[address] = std::make_shared<blob_queue_t>(
            queue_path(address), account.get(), m_close, blob_queue_mode_t::legacy, false);
    }
    std::vector<std::shared_ptr<blob_queue_t>> old_queues, to_stop, to_start;
    std::vector<std::shared_ptr<storage_session_t>> live_pending;
    {
        std::lock_guard lock{m_mutex};
        std::error_code scan2_ec;
        const auto disk_clearing_now = scan_disk_clearing_accounts_locked({}, nullptr, {}, nullptr, &scan2_ec);
        const bool scan_failed = bool(scan1_ec) || bool(scan2_ec);
        live_pending.reserve(m_pending_sessions.size());
        for (const auto& weak : m_pending_sessions)
        {
            if (auto locked = weak.lock()) live_pending.push_back(std::move(locked));
        }
        for (auto& [address, replacement] : new_queues)
        {
            auto& legacy_replacement = new_legacy.at(address);
            const auto q_it = m_queues.find(address);
            const auto lq_it = m_legacy_queues.find(address);
            const bool currently_stopped =
                (q_it != m_queues.end() && q_it->second->is_stopped()) ||
                (lq_it != m_legacy_queues.end() && lq_it->second->is_stopped());
            const bool eligible = !scan_failed &&
                m_accounts.contains(address) &&
                !m_active_clears.contains(address) &&
                !disk_clearing_now.contains(address) &&
                currently_stopped;
            if (!eligible)
            {
                old_queues.push_back(std::move(replacement));
                old_queues.push_back(std::move(legacy_replacement));
                continue;
            }
            if (q_it != m_queues.end())
            {
                old_queues.push_back(std::move(q_it->second));
                q_it->second = replacement;
            }
            else
            {
                m_queues.emplace(address, replacement);
            }
            if (lq_it != m_legacy_queues.end())
            {
                old_queues.push_back(std::move(lq_it->second));
                lq_it->second = legacy_replacement;
            }
            else
            {
                m_legacy_queues.emplace(address, legacy_replacement);
            }
            auto update_context = [&](const std::shared_ptr<storage_session_t>& context)
            {
                if (!context) return;
                std::lock_guard qlock{context->queue_mutex};
                if (const auto cq = context->queues.find(address); cq != context->queues.end())
                {
                    old_queues.push_back(std::move(cq->second));
                    cq->second = replacement;
                    if (const auto clq = context->legacy_queues.find(address); clq != context->legacy_queues.end())
                    {
                        old_queues.push_back(std::move(clq->second));
                        clq->second = legacy_replacement;
                    }
                    context->queue = context->queues.begin()->second;
                }
            };
            for (auto& context : m_sessions) update_context(context);
            for (auto& context : live_pending) update_context(context);
            to_start.push_back(std::move(replacement));
        }
        for (const auto& [address, q] : m_queues)
        {
            if (m_active_clears.contains(address) || disk_clearing_now.contains(address))
            {
                if (!q->is_stopped()) to_stop.push_back(q);
                if (const auto lq_it = m_legacy_queues.find(address);
                    lq_it != m_legacy_queues.end() && !lq_it->second->is_stopped())
                    to_stop.push_back(lq_it->second);
            }
        }
        auto refresh_clearing = [&](const std::shared_ptr<storage_session_t>& context)
        {
            if (!context) return;
            const bool active_or_disk = std::ranges::any_of(context->accounts, [&](const auto& entry)
                { return m_active_clears.contains(entry.first) || disk_clearing_now.contains(entry.first); });
            context->clearing = scan_failed ? (context->clearing.load() || active_or_disk) : active_or_disk;
        };
        for (auto& context : m_sessions) refresh_clearing(context);
        for (auto& context : live_pending) refresh_clearing(context);
        std::erase_if(m_pending_sessions, [](const auto& weak) { return weak.expired(); });
    }
    for (auto& q : to_stop) q->stop();
    for (auto& q : to_start) q->start();
    old_queues.clear();
    live_pending.clear();
}
auto storage_runtime_t::prepare_clear_checkpoint(const std::string& storage_id,
                                                 const std::set<std::string>& session_accounts,
                                                 const std::optional<std::string>& expected_clear_id,
                                                 std::string& clear_id_out,
                                                 std::string& error_out,
                                                 bool require_existing) -> bool
{
    clear_id_out.clear();
    error_out.clear();
    try
    {
        std::lock_guard marker_lock{m_clear_marker_mutex};
        const auto ck = storage_inspect_clear_checkpoint(storage_id, session_accounts);
        if (ck.exists && (!ck.valid || !ck.accounts_match))
        {
            error_out = ck.error;
            return false;
        }
        if (require_existing && (!ck.exists || !ck.valid || !ck.accounts_match || ck.user_cancelled))
        {
            error_out = "未找到可續跑的清除紀錄，已停止自動續跑";
            return false;
        }
        if (expected_clear_id &&
            (!ck.exists || !ck.valid || !ck.accounts_match || ck.user_cancelled ||
             ck.clear_id.empty() || ck.clear_id != *expected_clear_id))
        {
            error_out = "原清除作業已結束或已變更，無法重試；如需重新清除請開啟清除對話框";
            return false;
        }
        std::string clear_id;
        if (ck.exists && !ck.clear_id.empty())
        {
            clear_id = ck.clear_id;
        }
        else
        {
            std::random_device random;
            clear_id = storage_digest(
                storage_id + "|" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "|" +
                std::to_string(random()));
        }
        nlohmann::json marker;
        if (ck.exists)
        {
            marker = ck.snapshot;
            marker.erase("user_cancelled");
        }
        else
        {
            std::vector<std::string> target_accounts(session_accounts.begin(), session_accounts.end());
            marker = nlohmann::json{{"accounts", std::move(target_accounts)}};
        }
        marker["space_id"] = storage_id;
        marker["clear_id"] = clear_id;
        storage_atomic_write(clear_path(storage_id), marker.dump());
        clear_id_out = std::move(clear_id);
        return true;
    }
    catch (const std::exception& error)
    {
        error_out = error.what();
        return false;
    }
}
auto storage_runtime_t::mark_clear_user_cancelled(const std::string& storage_id,
                                                  const std::string& expected_clear_id,
                                                  const std::set<std::string>& session_accounts,
                                                  std::string& err_out) noexcept -> bool
{
    err_out.clear();
    if (storage_id.empty()) return true;
    if (expected_clear_id.empty())
    {
        err_out = "缺少清除作業識別碼";
        return false;
    }
    try
    {
        std::lock_guard marker_lock{m_clear_marker_mutex};
        const auto ck = storage_inspect_clear_checkpoint(storage_id, session_accounts);
        if (!ck.exists) return true;
        if (!ck.valid || !ck.accounts_match || ck.clear_id != expected_clear_id)
            return true;
        auto marker = ck.snapshot;
        marker["user_cancelled"] = true;
        storage_atomic_write(clear_path(storage_id), marker.dump());
        return true;
    }
    catch (const std::exception& error)
    {
        err_out = error.what();
        return false;
    }
    catch (...)
    {
        err_out = "unknown error";
        return false;
    }
}
auto storage_runtime_t::scan_disk_clearing_accounts_locked(const std::string& current_space_id,
                                                           const std::set<std::string>* current_accounts,
                                                           const std::string& exclude_digest,
                                                           const std::vector<storage_space_t>* fallback_spaces,
                                                           std::error_code* scan_ec) const
    -> std::set<std::string>
{
    if (scan_ec) scan_ec->clear();
    std::set<std::string> clearing_accounts;
    std::error_code dir_ec;
    const auto current_digest = current_space_id.empty() ? std::string{} : storage_digest(current_space_id);
    std::filesystem::directory_iterator it{".", dir_ec};
    if (dir_ec)
    {
        if (scan_ec) *scan_ec = dir_ec;
        return clearing_accounts;
    }
    for (const std::filesystem::directory_iterator end; it != end; it.increment(dir_ec))
    {
        if (dir_ec)
        {
            if (scan_ec) *scan_ec = dir_ec;
            return {};
        }
        const auto& entry = *it;
        const auto fname = lgo::path_utf8(entry.path().filename());
        if (!is_canonical_clear_marker(fname)) continue;
        const auto file_digest = fname.substr(6);
        if (!exclude_digest.empty() && file_digest == exclude_digest) continue;
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec))
        {
            if (entry_ec)
            {
                std::error_code ex_ec;
                const bool still_there = std::filesystem::exists(entry.path(), ex_ec);
                if ((ex_ec || still_there) && scan_ec && !*scan_ec)
                    *scan_ec = entry_ec;
            }
            continue;
        }
        std::string raw_checkpoint;
        try
        {
            raw_checkpoint = storage_read(entry.path());
        }
        catch (...)
        {
            std::error_code ex_ec;
            const bool still_there = std::filesystem::exists(entry.path(), ex_ec);
            if ((ex_ec || still_there) && scan_ec && !*scan_ec)
                *scan_ec = ex_ec ? ex_ec : std::make_error_code(std::errc::io_error);
            continue;
        }
        const auto checkpoint = nlohmann::json::parse(raw_checkpoint, nullptr, false);
        std::set<std::string> cp_accounts;
        bool user_cancelled{};
        std::string clear_id, marker_space_id;
        if (!validate_clear_checkpoint_json(checkpoint, cp_accounts, user_cancelled, clear_id, &marker_space_id))
            continue;
        if (!marker_space_id.empty() && storage_digest(marker_space_id) != file_digest)
            continue;
        if (!current_digest.empty() && file_digest == current_digest && current_accounts)
        {
            if (cp_accounts != *current_accounts)
                continue;
        }
        else if (m_has_known_spaces)
        {
            const auto known_it = m_known_spaces.find(file_digest);
            if (known_it == m_known_spaces.end())
                continue;
            if (!marker_space_id.empty() && marker_space_id != known_it->second.first)
                continue;
            if (cp_accounts != known_it->second.second)
                continue;
        }
        else if (fallback_spaces && !fallback_spaces->empty())
        {
            const auto found = std::ranges::find_if(*fallback_spaces, [&](const storage_space_t& sp)
                { return storage_digest(sp.id) == file_digest; });
            if (found == fallback_spaces->end())
                continue;
            if (!marker_space_id.empty() && marker_space_id != found->id)
                continue;
            const std::set<std::string> sp_accounts(found->accounts.begin(), found->accounts.end());
            if (cp_accounts != sp_accounts)
                continue;
        }
        if (!m_has_known_spaces &&
            !(current_accounts && !current_digest.empty() && file_digest == current_digest))
        {
            bool loaded_mismatch{};
            auto check_loaded = [&](const std::shared_ptr<storage_session_t>& s)
            {
                if (!s || storage_digest(s->storage_id) != file_digest) return;
                std::set<std::string> s_accounts;
                for (const auto& [addr, unused] : s->accounts) s_accounts.insert(addr);
                if (s_accounts != cp_accounts) loaded_mismatch = true;
            };
            for (const auto& s : m_sessions) check_loaded(s);
            for (const auto& weak : m_pending_sessions) check_loaded(weak.lock());
            if (loaded_mismatch) continue;
        }
        clearing_accounts.insert(cp_accounts.begin(), cp_accounts.end());
    }
    if (dir_ec)
    {
        if (scan_ec) *scan_ec = dir_ec;
        return {};
    }
    return clearing_accounts;
}
auto storage_runtime_t::prune_unused_resources_locked() -> void
{
    std::erase_if(m_pending_sessions, [](const auto& weak) { return weak.expired(); });
    std::erase_if(m_retained_sessions, [](const auto& weak) { return weak.expired(); });
    auto account_in_use = [&](const std::string& address)
    {
        if (m_active_clears.contains(address)) return true;
        for (const auto& [token, addrs] : m_opening_accounts)
            if (addrs.contains(address)) return true;
        for (const auto& session : m_sessions)
            if (session->accounts.contains(address)) return true;
        for (const auto& weak : m_pending_sessions)
            if (const auto pending = weak.lock(); pending && pending->accounts.contains(address))
                return true;
        for (const auto& weak : m_retained_sessions)
            if (const auto retained = weak.lock(); retained && retained->accounts.contains(address))
                return true;
        return false;
    };
    std::erase_if(m_queues, [&](const auto& entry)
    {
        if (account_in_use(entry.first)) return false;
        entry.second->stop();
        return true;
    });
    std::erase_if(m_legacy_queues, [&](const auto& entry)
    {
        if (account_in_use(entry.first)) return false;
        entry.second->stop();
        return true;
    });
    std::erase_if(m_accounts, [&](const auto& entry)
    {
        if (m_queues.contains(entry.first)) return false;
        entry.second->stop();
        return true;
    });
}
auto storage_runtime_t::register_session(const std::shared_ptr<storage_session_t>& session) -> bool
{
    if (!session) return false;
    std::lock_guard lock{m_mutex};
    std::erase_if(m_pending_sessions, [&](const auto& weak)
    {
        const auto pending = weak.lock();
        return !pending || pending == session;
    });
    {
        std::lock_guard qlock{session->queue_mutex};
        for (const auto& [address, account] : session->accounts)
        {
            const auto acc_it = m_accounts.find(address);
            const auto q_it = m_queues.find(address);
            const auto lq_it = m_legacy_queues.find(address);
            if (acc_it == m_accounts.end() || acc_it->second != account ||
                q_it == m_queues.end() || lq_it == m_legacy_queues.end())
            {
                prune_unused_resources_locked();
                return false;
            }
            session->queues[address] = q_it->second;
            session->legacy_queues[address] = lq_it->second;
        }
        session->queue = session->queues.begin()->second;
    }
    std::error_code scan_ec;
    const auto disk_clearing = scan_disk_clearing_accounts_locked({}, nullptr, {}, nullptr, &scan_ec);
    bool is_clearing{bool(scan_ec)};
    for (const auto& [address, unused] : session->accounts)
    {
        if (m_active_clears.contains(address) || disk_clearing.contains(address))
        {
            is_clearing = true;
            if (auto q = session->queue_for(address, true)) q->stop();
            if (auto lq = session->queue_for(address, false)) lq->stop();
        }
    }
    session->clearing = is_clearing;
    std::erase_if(m_sessions, [&](const auto& active)
    {
        if (active->storage_id != session->storage_id) return false;
        if (active != session) m_retained_sessions.push_back(active);
        return true;
    });
    m_sessions.push_back(session);
    prune_unused_resources_locked();
    return true;
}
auto storage_runtime_t::discard_pending_session(const std::shared_ptr<storage_session_t>& session) -> void
{
    std::lock_guard lock{m_mutex};
    std::erase_if(m_pending_sessions, [&](const auto& weak)
    {
        const auto pending = weak.lock();
        return !pending || pending == session;
    });
    prune_unused_resources_locked();
}
auto storage_runtime_t::invalidate_stale_root_sessions(const std::string& root_path) -> void
{
    std::lock_guard lock{m_mutex};
    const auto base = lgo::utf8_path(root_path);
    std::erase_if(m_sessions, [&](const auto& active)
    {
        if (active->root_path == lgo::path_generic_utf8(base / active->storage_id))
            return false;
        m_retained_sessions.push_back(active);
        return true;
    });
    std::erase_if(m_pending_sessions, [&](const auto& weak)
    {
        const auto pending = weak.lock();
        if (!pending) return true;
        if (pending->root_path == lgo::path_generic_utf8(base / pending->storage_id))
            return false;
        m_retained_sessions.push_back(pending);
        return true;
    });
    prune_unused_resources_locked();
}
auto storage_runtime_t::mark_clearing(const std::shared_ptr<storage_session_t>& session, bool active) -> void
{
    if (!session) return;
    std::lock_guard lock{m_mutex};
    if (active)
    {
        for (const auto& [address, unused] : session->accounts)
        {
            ++m_active_clears[address];
            if (const auto q = m_queues.find(address); q != m_queues.end()) q->second->stop();
            if (const auto lq = m_legacy_queues.find(address); lq != m_legacy_queues.end()) lq->second->stop();
        }
        auto mark_if_sharing = [&](const std::shared_ptr<storage_session_t>& target)
        {
            if (target && std::ranges::any_of(target->accounts, [&](const auto& entry)
                { return session->accounts.contains(entry.first); }))
                target->clearing = true;
        };
        for (const auto& s : m_sessions) mark_if_sharing(s);
        for (const auto& weak : m_pending_sessions) mark_if_sharing(weak.lock());
    }
    else
    {
        for (const auto& [address, unused] : session->accounts)
        {
            if (const auto it = m_active_clears.find(address); it != m_active_clears.end())
            {
                if (--it->second == 0) m_active_clears.erase(it);
            }
        }
        prune_unused_resources_locked();
    }
}
auto storage_runtime_t::open_space(const storage_settings_t& settings, const storage_space_t& space,
    const std::shared_ptr<request_control_t>& control, bool register_immediately,
    std::chrono::steady_clock::time_point deadline) -> std::shared_ptr<storage_session_t>
{
    const auto per_space_lock = space_mutex(space.id);
    std::lock_guard space_guard{*per_space_lock};
    const auto expected_root_path = lgo::path_generic_utf8(lgo::utf8_path(settings.root_path)/space.id);
    std::set<std::string> requested_accounts(space.accounts.begin(), space.accounts.end());
    {
        std::lock_guard lock{m_mutex};
        for (const auto& active : m_sessions)
        {
            if (active->storage_id != space.id || active->root_path != expected_root_path)
                continue;
            std::set<std::string> active_accounts;
            for (const auto& [addr, unused] : active->accounts) active_accounts.insert(addr);
            if (active_accounts == requested_accounts)
                return active;
        }
    }
    auto session = std::make_shared<storage_session_t>();
    session->storage_id = space.id;
    session->address = space.name;
    session->root_path = expected_root_path;
    const auto registered = storage_service_accounts();
    std::uint64_t open_token{};
    {
        std::lock_guard lock{m_mutex};
        open_token = m_next_open_token++;
        m_opening_accounts[open_token];
    }
    struct open_guard_t
    {
        storage_runtime_t& rt;
        std::uint64_t token;
        bool committed{};
        ~open_guard_t()
        {
            if (!committed)
            {
                std::lock_guard lock{rt.m_mutex};
                rt.m_opening_accounts.erase(token);
                rt.prune_unused_resources_locked();
            }
        }
    } open_guard{*this, open_token};
    // Start queue workers in project rounds as well: association order must not
    // start every worker in one project before any worker in the next project.
    std::map<std::string,std::deque<std::string>> by_project;
    for (const auto& address : space.accounts) by_project[address.substr(address.find('@')+1)].push_back(address);
    std::vector<std::string> interleaved;
    while (interleaved.size()<space.accounts.size())
        for (auto& [project,addresses] : by_project)
            if (!addresses.empty()) { interleaved.push_back(addresses.front()); addresses.pop_front(); }
    for (const auto& address : interleaved)
    {
        const auto found = std::ranges::find(registered,address,&service_account_file_t::address);
        if (found==registered.end()) throw std::runtime_error{"無法讀取程式建立的服務帳戶："+address};
        const auto key_path = lgo::utf8_path(found->account_path);
        const auto credential = nlohmann::json::parse(storage_read(key_path));
        std::lock_guard lock{m_mutex};
        auto& account = m_accounts[address];
        if (!account)
        {
            account = std::make_shared<google_account_t>(address,credential.at("private_key").get<std::string>());
            std::error_code ec;
            const auto mtime = std::filesystem::last_write_time(key_path, ec);
            if (!ec)
            {
                const auto age = std::chrono::duration_cast<std::chrono::seconds>(
                    std::filesystem::file_time_type::clock::now() - mtime);
                if (age >= std::chrono::seconds{0} && age < std::chrono::seconds{90})
                    account->set_new_key_grace(google_account_t::clock_now(), std::chrono::seconds{90} - age);
            }
        }
        auto& reserve = m_queues[address];
        if (!reserve)
            reserve = std::make_shared<blob_queue_t>(
                generated_queue_path(address, account->appdata()), account.get(), m_close,
                blob_queue_mode_t::generated);
        auto& legacy_reserve = m_legacy_queues[address];
        if (!legacy_reserve)
            legacy_reserve = std::make_shared<blob_queue_t>(
                queue_path(address), account.get(), m_close, blob_queue_mode_t::legacy);
        m_opening_accounts[open_token].insert(address);
        session->accounts[address] = account;
        session->queues[address] = reserve;
        session->legacy_queues[address] = legacy_reserve;
    }
    if (session->accounts.empty()) throw std::runtime_error{"請先編輯空間並新增服務帳戶"};
    session->account = session->accounts.begin()->second;
    session->queue = session->queues.begin()->second;
    auto is_stale_pending_locked = [&]
    {
        if (register_immediately || !m_has_known_spaces) return false;
        const auto known_it = m_known_spaces.find(storage_digest(space.id));
        return known_it == m_known_spaces.end() ||
               known_it->second.first != space.id ||
               known_it->second.second != requested_accounts;
    };
    std::filesystem::create_directories(lgo::utf8_path(settings.root_path));
    const auto session_root_path = lgo::utf8_path(session->root_path);
    if (std::filesystem::exists(session_root_path))
    {
        const auto root = nlohmann::json::parse(storage_read(session_root_path));
        session->root = root.at("id");
        session->root_account = root.at("account");
    }
    else
    {
        session->root_account = session->choose(drive_write_quota_units);
        struct root_create_guard_t
        {
            storage_runtime_t& rt;
            std::string account;
            bool held{};
            ~root_create_guard_t()
            {
                if (!held) return;
                std::lock_guard lock{rt.m_mutex};
                if (const auto it = rt.m_root_creating_accounts.find(account);
                    it != rt.m_root_creating_accounts.end())
                {
                    if (--it->second == 0) rt.m_root_creating_accounts.erase(it);
                }
                rt.m_clear_cv.notify_all();
            }
        } root_create_guard{*this, session->root_account, false};
        {
            std::lock_guard lock{m_mutex};
            if (is_stale_pending_locked())
                throw std::runtime_error{"空間設定已變更，略過過期啟動登入"};
            std::error_code scan_ec;
            const auto disk_clearing = scan_disk_clearing_accounts_locked(
                register_immediately ? space.id : std::string{},
                register_immediately ? &requested_accounts : nullptr,
                {}, &settings.spaces, &scan_ec);
            if (scan_ec)
                throw std::runtime_error{"無法掃描清除紀錄目錄，暫停建立根目錄"};
            if (m_active_clears.contains(session->root_account) ||
                disk_clearing.contains(session->root_account))
                throw std::runtime_error{"關聯帳戶正在清除中，暫停建立根目錄"};
            ++m_root_creating_accounts[session->root_account];
            root_create_guard.held = true;
        }
        google_easy_t request;
        request.m_account_context = session->accounts.at(session->root_account);
        request.control_set(control);
        if (deadline != std::chrono::steady_clock::time_point{})
            request.set_deadline(deadline);
        session->root = folder_root_create(request);
        storage_atomic_write(session_root_path,nlohmann::json{{"account",session->root_account},{"id",session->root}}.dump());
    }
    session->remember(session->root,session->root_account,"folder");
    {
        std::lock_guard lock{m_mutex};
        if (is_stale_pending_locked())
            throw std::runtime_error{"空間設定已變更，略過過期啟動登入"};
        std::error_code scan_ec;
        const auto disk_clearing = scan_disk_clearing_accounts_locked(
            register_immediately ? space.id : std::string{},
            register_immediately ? &requested_accounts : nullptr,
            {}, &settings.spaces, &scan_ec);
        if (scan_ec)
            throw std::runtime_error{"無法掃描清除紀錄目錄"};
        bool is_clearing{};
        {
            std::lock_guard qlock{session->queue_mutex};
            for (const auto& [address, unused] : session->accounts)
            {
                if (const auto acc_it = m_accounts.find(address); acc_it != m_accounts.end())
                    session->accounts[address] = acc_it->second;
                if (const auto q_it = m_queues.find(address); q_it != m_queues.end())
                    session->queues[address] = q_it->second;
                if (const auto lq_it = m_legacy_queues.find(address); lq_it != m_legacy_queues.end())
                    session->legacy_queues[address] = lq_it->second;
                if (m_active_clears.contains(address) || disk_clearing.contains(address))
                {
                    is_clearing = true;
                    if (const auto q = session->queues.find(address); q != session->queues.end()) q->second->stop();
                    if (const auto lq = session->legacy_queues.find(address); lq != session->legacy_queues.end()) lq->second->stop();
                }
            }
            session->account = session->accounts.begin()->second;
            session->queue = session->queues.begin()->second;
        }
        session->clearing = is_clearing;
        m_opening_accounts.erase(open_token);
        open_guard.committed = true;
        if (register_immediately)
        {
            std::erase_if(m_sessions, [&](const auto& active)
            {
                if (active->storage_id != space.id) return false;
                if (active != session) m_retained_sessions.push_back(active);
                return true;
            });
            m_sessions.push_back(session);
        }
        else
        {
            std::erase_if(m_pending_sessions, [&](const auto& weak)
            {
                const auto pending = weak.lock();
                return !pending || pending->storage_id == session->storage_id;
            });
            m_pending_sessions.push_back(session);
        }
        prune_unused_resources_locked();
    }
    return session;
}
auto storage_runtime_t::clear(const std::shared_ptr<storage_session_t>& session,
    const std::shared_ptr<request_control_t>& control, std::atomic_uint64_t& progress,
    std::atomic_uint64_t& total, const std::string& expected_clear_id) -> std::string
{
    // Every linked account is cleared in full, including other spaces' blobs
    // and unlinked reserves. Freeze shared queues before taking the inventory.
    std::set<std::string> session_accounts;
    for (const auto& [address, unused] : session->accounts) session_accounts.insert(address);
    const auto marker=clear_path(session->storage_id);
    nlohmann::json saved;
    std::string active_clear_id = expected_clear_id;
    {
        std::lock_guard marker_lock{m_clear_marker_mutex};
        const auto ck = storage_inspect_clear_checkpoint(session->storage_id, session_accounts);
        if (!expected_clear_id.empty())
        {
            if (!ck.exists || !ck.valid || !ck.accounts_match || ck.clear_id != expected_clear_id)
                throw std::runtime_error{"清除紀錄已變更或遺失，已停止清除"};
        }
        else if (ck.exists && (!ck.valid || !ck.accounts_match))
        {
            throw std::runtime_error{ck.error};
        }
        if (!ck.exists)
        {
            std::vector<std::string> addresses(session_accounts.begin(), session_accounts.end());
            std::random_device random;
            const auto generated_id = storage_digest(
                session->storage_id + "|" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "|" +
                std::to_string(random()));
            saved={{"accounts",addresses},{"space_id",session->storage_id},{"clear_id",generated_id}};
            storage_atomic_write(marker,saved.dump());
            active_clear_id = generated_id;
        }
        else
        {
            saved = ck.snapshot;
            if (active_clear_id.empty())
            {
                if (!ck.clear_id.empty())
                {
                    active_clear_id = ck.clear_id;
                }
                else
                {
                    std::random_device random;
                    const auto generated_id = storage_digest(
                        session->storage_id + "|" +
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "|" +
                        std::to_string(random()));
                    saved["space_id"] = session->storage_id;
                    saved["clear_id"] = generated_id;
                    storage_atomic_write(marker, saved.dump());
                    active_clear_id = generated_id;
                }
            }
        }
        m_active_clear_ids[session->storage_id] = active_clear_id;
    }
    auto persist_checkpoint = [&]
    {
        std::lock_guard marker_lock{m_clear_marker_mutex};
        const auto ck_now = storage_inspect_clear_checkpoint(session->storage_id, session_accounts);
        if (!ck_now.exists || !ck_now.valid || !ck_now.accounts_match ||
            active_clear_id.empty() || ck_now.clear_id != active_clear_id)
            throw std::runtime_error{"清除紀錄已變更或遺失，已停止清除"};
        storage_atomic_write(marker, saved.dump());
    };
    {
        std::vector<std::shared_ptr<blob_queue_t>> gen_q, leg_q;
        session->snapshot_queues(gen_q, leg_q);
        for (const auto& reserve : gen_q) reserve->stop();
        for (const auto& reserve : leg_q) reserve->stop();
    }
    {
        std::unique_lock lock{m_mutex};
        auto any_creating = [&]
        {
            return std::ranges::any_of(session->accounts, [&](const auto& entry)
            {
                return m_root_creating_accounts.contains(entry.first);
            });
        };
        while (any_creating())
        {
            if (control && control->cancelled)
                throw std::runtime_error{"Clear cancelled."};
            m_clear_cv.wait_for(lock, std::chrono::milliseconds{10});
        }
    }
    auto ids=saved.value("ids",nlohmann::json::array());
    if (!saved.contains("ids"))
    {
        for (const auto& [address, account] : session->accounts)
        {
            google_easy_t request;
            request.m_account_context=account;
            request.control_set(control);
            std::string page;
            do
            {
                request.clear();
                request.path_set("/drive/v3/files");
                request.query_set("pageSize","1000");
                request.query_set("fields","nextPageToken,files(id,name)");
                if (!page.empty()) request.query_set("pageToken",page);
                request.method_get(); request.run();
                const auto response=nlohmann::json::parse(request.payload());
                for (const auto& file : response.at("files"))
                {
                    // Arbitrary Drive files may not use our JSON names. Only
                    // folder metadata needs a direct request; all other files
                    // remain eligible for same-account deletion batches.
                    const auto name=nlohmann::json::parse(file.value("name",std::string{}),nullptr,false);
                    const bool folder=name.is_object() && name.contains("next") && !name.contains("size");
                    ids.push_back({{"id",file.at("id")},{"account",address},{"kind",folder ? "folder" : "file"}});
                }
                page=response.value("nextPageToken",std::string{});
                total=ids.size();
            } while (!page.empty());
        }
        // Finish and persist every account's inventory before deleting anything;
        // paging an account while deleting its files can skip entries.
        saved["ids"]=ids;
        saved["completed"]=nlohmann::json::array();
        persist_checkpoint();
    }
    {
        std::vector<std::shared_ptr<blob_queue_t>> gen_q, leg_q;
        session->snapshot_queues(gen_q, leg_q);
        for (const auto& reserve : gen_q)
        {
            reserve->clear_end();
            reserve->clear_begin();
        }
        for (const auto& reserve : leg_q)
        {
            reserve->clear_end();
            reserve->clear_begin();
        }
    }
    std::set<std::string> completed=saved.at("completed").get<std::set<std::string>>();
    total=ids.size(); progress=completed.size();
    for (const auto& item : ids)
    {
        const auto first=item.at("id").get<std::string>();
        if (completed.contains(first)) continue;
        const auto address=item.at("account").get<std::string>();
        const bool single = item.at("kind")=="folder" || !batch_request.load();
        const bool folder=item.at("kind")=="folder";
        const auto limit = single ? std::size_t{1} : batch_size.load();
        std::vector<std::string> group;
        for (const auto& other : ids)
            if (!completed.contains(other.at("id").get<std::string>()) && other.at("account")==address &&
                (other.at("kind")=="folder")==folder && group.size()<limit)
                group.push_back(other.at("id"));
        if (single)
        {
            class delete_t : public google_easy_t
            { public: auto valid() -> bool override { return m_response_code==404 || google_easy_t::valid(); } };
            delete_t request;
            request.m_account_context=session->accounts.at(address);
            request.control_set(control);
            request.path_set("/drive/v3/files/"+group.front()); request.method_delete(); request.run();
        }
        else
        {
            google_batch_t batch;
            batch.boundary_set("+");
            batch.m_account_context=session->accounts.at(address);
            batch.control_set(control); batch.path_set("/drive/v3");
            for (std::size_t i{};i<group.size();++i)
            {
                auto& request=batch.request_add_handle();
                request.path_set("/drive/v3/files/"+group[i]); request.method_set("DELETE");
                batch.response_allow_missing(i);
            }
            batch.method_post(); batch.run();
        }
        completed.insert(group.begin(),group.end());
        progress=completed.size();
        saved["completed"]=completed;
        persist_checkpoint();
    }
    // Commit the new root identity before removing the clear checkpoint. A lost
    // response may leave an unreachable empty root; retry uses the saved identity.
    auto address=saved.value("new_root_account",std::string{});
    if (address.empty()) { address=session->choose(drive_write_quota_units); saved["new_root_account"]=address; persist_checkpoint(); }
    google_easy_t request;
    request.m_account_context=session->accounts.at(address); request.control_set(control);
    const auto root=saved.contains("new_root") ? saved.at("new_root").get<std::string>() : folder_root_create(request);
    saved["new_root"]=root; persist_checkpoint();
    storage_atomic_write(session->root_path,nlohmann::json{{"account",address},{"id",root}}.dump());
    session->root_account=address;
    session->remember(root,address,"folder");
    return root;
}
auto storage_runtime_t::cleared(const std::shared_ptr<storage_session_t>& session, std::string root,
                                const std::string& expected_clear_id) -> void
{
    std::map<std::string, std::shared_ptr<blob_queue_t>> new_queues, new_legacy;
    for (const auto& [address, account] : session->accounts)
    {
        new_queues[address] = std::make_shared<blob_queue_t>(
            generated_queue_path(address, account->appdata()),
            account.get(), m_close, blob_queue_mode_t::generated, false);
        new_legacy[address] = std::make_shared<blob_queue_t>(
            queue_path(address), account.get(), m_close, blob_queue_mode_t::legacy, false);
    }
    std::vector<std::shared_ptr<blob_queue_t>> to_start, old_queues;
    std::vector<std::shared_ptr<storage_session_t>> live_pending;
    {
        std::lock_guard marker_lock{m_clear_marker_mutex};
        std::lock_guard lock{m_mutex};
        std::set<std::string> session_accounts;
        for (const auto& [address, unused] : session->accounts) session_accounts.insert(address);
        std::string required_id = expected_clear_id;
        const auto active_id_it = m_active_clear_ids.find(session->storage_id);
        if (required_id.empty())
        {
            if (active_id_it != m_active_clear_ids.end())
                required_id = active_id_it->second;
        }
        else if (active_id_it != m_active_clear_ids.end() && active_id_it->second != required_id)
        {
            throw std::runtime_error{"清除紀錄識別碼與進行中之作業不符，已停止提交清除"};
        }
        if (required_id.empty())
            throw std::runtime_error{"缺少清除紀錄識別碼，已停止提交清除"};
        const auto ck = storage_inspect_clear_checkpoint(session->storage_id, session_accounts);
        if (!ck.exists || !ck.valid || !ck.accounts_match || ck.clear_id != required_id)
            throw std::runtime_error{"清除紀錄已變更或遺失，已停止提交清除"};
        std::error_code scan_ec;
        const auto other_disk_clearing = scan_disk_clearing_accounts_locked(
            {}, nullptr, storage_digest(session->storage_id), nullptr, &scan_ec);
        if (scan_ec)
            throw std::runtime_error{"無法掃描清除紀錄目錄"};
        live_pending.reserve(m_pending_sessions.size());
        for (const auto& weak : m_pending_sessions)
        {
            if (auto locked = weak.lock()) live_pending.push_back(std::move(locked));
        }
        to_start.reserve(new_queues.size());
        old_queues.reserve((2 + 2 * (m_sessions.size() + live_pending.size() + 1)) * session->accounts.size());

        // Pre-stop any replacement queue that must stay frozen BEFORE deleting the marker,
        // so no failable stop() runs after the marker leaves disk.
        for (const auto& [address, unused] : session->accounts)
        {
            const auto active_it = m_active_clears.find(address);
            const bool still_active = active_it != m_active_clears.end() && active_it->second > 1;
            const bool still_clearing = still_active || other_disk_clearing.contains(address);
            if (still_clearing)
            {
                new_queues.at(address)->stop();
                new_legacy.at(address)->stop();
            }
            else
            {
                to_start.push_back(new_queues.at(address));
            }
        }

        // Last failable step: remove marker directly before non-throwing commit.
        const auto marker = clear_path(session->storage_id);
        std::error_code rm_ec;
        const bool removed = std::filesystem::remove(marker, rm_ec);
        if (rm_ec || !removed)
            throw std::runtime_error{"無法移除已完成的新根目錄清除紀錄"};

        // Strictly non-throwing commit below.
        m_active_clear_ids.erase(session->storage_id);
        for (const auto& [address, unused] : session->accounts)
        {
            if (const auto it = m_active_clears.find(address); it != m_active_clears.end())
            {
                if (--it->second == 0) m_active_clears.erase(it);
            }
        }
        for (const auto& [address, unused] : session->accounts)
        {
            auto replacement = new_queues.find(address)->second;
            auto legacy_replacement = new_legacy.find(address)->second;
            if (const auto q_it = m_queues.find(address); q_it != m_queues.end())
            {
                if (q_it->second != replacement) old_queues.push_back(std::move(q_it->second));
                q_it->second = replacement;
            }
            else
            {
                m_queues.insert(new_queues.extract(address));
            }
            if (const auto lq_it = m_legacy_queues.find(address); lq_it != m_legacy_queues.end())
            {
                if (lq_it->second != legacy_replacement) old_queues.push_back(std::move(lq_it->second));
                lq_it->second = legacy_replacement;
            }
            else
            {
                m_legacy_queues.insert(new_legacy.extract(address));
            }
            auto update_context = [&](const std::shared_ptr<storage_session_t>& context) noexcept
            {
                if (!context) return;
                std::lock_guard qlock{context->queue_mutex};
                if (const auto cq = context->queues.find(address); cq != context->queues.end())
                {
                    if (cq->second != replacement) old_queues.push_back(std::move(cq->second));
                    cq->second = replacement;
                    if (const auto clq = context->legacy_queues.find(address); clq != context->legacy_queues.end())
                    {
                        if (clq->second != legacy_replacement) old_queues.push_back(std::move(clq->second));
                        clq->second = legacy_replacement;
                    }
                    context->queue = context->queues.begin()->second;
                }
            };
            for (auto& context : m_sessions) update_context(context);
            for (auto& context : live_pending) update_context(context);
            update_context(session);
        }
        auto refresh_clearing = [&](const std::shared_ptr<storage_session_t>& context) noexcept
        {
            if (!context) return;
            context->clearing = std::ranges::any_of(context->accounts, [&](const auto& entry)
                { return m_active_clears.contains(entry.first) || other_disk_clearing.contains(entry.first); });
        };
        for (auto& context : m_sessions) refresh_clearing(context);
        for (auto& context : live_pending) refresh_clearing(context);
        refresh_clearing(session);
        session->root=std::move(root);
        std::erase_if(m_pending_sessions, [](const auto& weak) { return weak.expired(); });
    }
    for (auto& q : to_start) q->start();
    old_queues.clear();
    live_pending.clear();
}
auto storage_runtime_t::stop() -> void
{
    std::lock_guard lock{m_mutex};
    for (auto& [email, account] : m_accounts)
        account->stop();
    for (auto& [email, queue] : m_queues)
        queue->stop();
    for (auto& [email, queue] : m_legacy_queues)
        queue->stop();
}

auto storage_runtime_t::sign_out(const std::string& storage_id) -> void
{
    const auto per_space_lock = space_mutex(storage_id);
    std::lock_guard space_guard{*per_space_lock};
    std::lock_guard lock{m_mutex};
    std::erase_if(m_sessions,[&](const auto& session) { return session->storage_id==storage_id; });
    std::erase_if(m_pending_sessions,[&](const auto& weak)
    {
        const auto pending = weak.lock();
        return !pending || pending->storage_id == storage_id;
    });
    prune_unused_resources_locked();
}

auto storage_runtime_t::retry_accounts() -> void
{
    std::lock_guard lock{m_mutex};
    for (auto& [email, account] : m_accounts)
        account->retry();
}

auto storage_runtime_t::signed_in_sessions() -> std::vector<std::shared_ptr<storage_session_t>>
{
    std::lock_guard lock{m_mutex};
    std::vector<std::shared_ptr<storage_session_t>> sessions;
    std::set<std::string> identities;
    for (const auto& session : m_sessions)
        if (identities.insert(session->storage_id).second) sessions.push_back(session);
    return sessions;
}
