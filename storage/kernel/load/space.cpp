module;
#include <nlohmann/json.hpp>
module storage.kernel.load;
import std;

auto storage_session_t::remember(const std::string& id, const std::string& address, std::string type) -> void
{
    if (id == "null") return;
    std::lock_guard lock{routing_mutex};
    owners[id] = address;
    if (!type.empty()) kinds[id] = std::move(type);
}
auto storage_session_t::owner(const std::string& id) const -> std::string
{
    if (id == "null") return "null";
    std::lock_guard lock{routing_mutex};
    return owners.at(id);
}
auto storage_session_t::find_owner(const std::string& id) const -> std::optional<std::string>
{
    std::lock_guard lock{routing_mutex};
    const auto found = owners.find(id);
    return found == owners.end() ? std::nullopt : std::optional{found->second};
}
auto storage_session_t::kind(const std::string& id) const -> std::string
{
    std::lock_guard lock{routing_mutex};
    return kinds.at(id);
}
auto storage_session_t::bind(curl_easy_t& request, const std::string& id) const -> void
{
    const auto address=owner(id);
    const auto account=accounts.find(address);
    if (account==accounts.end()) throw std::runtime_error{"此 blob 的服務帳戶未關聯到空間"};
    request.m_account_context=account->second;
}
auto content_owner(const nlohmann::json& account, std::size_t index) -> std::string
{
    return (account.is_array() ? account.at(index / account_contents) : account).get<std::string>();
}

auto storage_session_t::observe(const std::string& id, const nlohmann::json& name,
                                const nlohmann::json& content) -> void
{
    const auto type = kind(id);
    remember(name.at("parent"),name.at("parent_account"),type == "data" ? "chunk" : type == "chunk" ? "file" : "folder");
    if (name.contains("next")) remember(name.at("next"),name.at("next_account"),type);
    if (!content.is_array()) return;
    for (std::size_t i{}; i < content.size(); ++i)
        if (const auto& child = content[i]; type == "folder") remember(child.at("id"),child.at("account"),child.at("type"));
        else remember(child.get<std::string>(),content_owner(name.at("account"),i),type == "file" ? "chunk" : "data");
}
auto storage_session_t::choose(std::uint64_t units, const google_rate_limiter_t* limiter) -> std::string
{
    return choose_many({&units, 1}, limiter).front();
}
auto storage_session_t::choose_many(std::span<const std::uint64_t> units, const google_rate_limiter_t* limiter)
    -> std::vector<std::string>
{
    std::lock_guard lock{routing_mutex};
    if (accounts.empty()) throw std::runtime_error{"請先關聯服務帳戶"};
    const auto& rate_limiter = limiter ? *limiter : google_rate_limiter_t::instance();
    // Compare health tier and capacity-normalized project load before per-user
    // load so rate-limited, degraded, or single-account domains are not overloaded.
    // Generated ID refills do not create blobs and never skew write routing.
    struct candidate_t
    {
        const std::string* address{};
        std::string project;
        int tier{};
        std::int64_t cooldown_ms{};
        std::uint64_t* account_load{};
        std::uint64_t* project_load{};
        std::uint64_t project_accounts{};
    };
    std::vector<candidate_t> candidates;
    candidates.reserve(accounts.size());
    std::map<std::string, std::size_t> project_eligible;
    for (const auto& [address, unused] : accounts)
    {
        const auto at = address.find('@');
        const auto project = at == std::string::npos ? address : address.substr(at + 1);
        const auto health = rate_limiter.health(project, address);
        if (health.quota_exhausted) continue;
        const int tier = health.auth_degraded ? 2 : (health.in_cooldown ? 1 : 0);
        const auto cooldown_ms = health.in_cooldown ? health.cooldown_remaining.count() : std::int64_t{0};
        candidates.push_back({&address, project, tier, cooldown_ms, &account_units[address], &project_units[project]});
        ++project_eligible[project];
    }
    if (candidates.empty())
        throw std::runtime_error{"所有服務帳戶均已達配額上限，請稍後重試或新增服務帳戶"};
    for (auto& candidate : candidates)
        candidate.project_accounts = std::max<std::size_t>(1, project_eligible[candidate.project]);

    auto better = [](const candidate_t& lhs, const candidate_t& rhs) -> bool
    {
        if (lhs.tier != rhs.tier) return lhs.tier < rhs.tier;
        if (lhs.cooldown_ms != rhs.cooldown_ms) return lhs.cooldown_ms < rhs.cooldown_ms;
        const auto norm_a = static_cast<unsigned __int128>(*lhs.project_load) * rhs.project_accounts;
        const auto norm_b = static_cast<unsigned __int128>(*rhs.project_load) * lhs.project_accounts;
        if (norm_a != norm_b) return norm_a < norm_b;
        if (*lhs.account_load != *rhs.account_load) return *lhs.account_load < *rhs.account_load;
        return *lhs.address < *rhs.address;
    };
    auto add_saturated = [](std::uint64_t current, std::uint64_t delta) -> std::uint64_t
    {
        constexpr auto max_u64 = (std::numeric_limits<std::uint64_t>::max)();
        return max_u64 - current < delta ? max_u64 : current + delta;
    };
    std::vector<std::string> result;
    result.reserve(units.size());
    for (const auto amount : units)
    {
        const auto best = std::ranges::min_element(candidates, better);
        *best->project_load = add_saturated(*best->project_load, amount);
        *best->account_load = add_saturated(*best->account_load, amount);
        result.push_back(*best->address);
    }
    return result;
}
auto storage_session_t::routing() const -> nlohmann::json
{
    std::lock_guard lock{routing_mutex};
    return {{"owners",owners},{"kinds",kinds}};
}
auto storage_session_t::restore_routing(const nlohmann::json& saved) -> void
{
    std::lock_guard lock{routing_mutex};
    for (const auto& [id,address] : saved.at("owners").items()) owners[id] = address;
    for (const auto& [id,type] : saved.at("kinds").items()) kinds[id] = type;
}
auto storage_session_t::forget(const std::vector<std::string>& ids) -> void
{
    if (ids.empty()) return;
    std::lock_guard lock{routing_mutex};
    for (const auto& id : ids)
    {
        owners.erase(id);
        kinds.erase(id);
    }
}
auto task_owner(load_task_t& task, const std::string& key, std::uint64_t units) -> std::string
{
    const auto field = "owner:" + key;
    if (task.m_journal)
    {
        if (const auto saved=task.m_journal->field(field)) return saved->get<std::string>();
    }
    auto address = task.m_session->choose(units);
    // Persist the identity before reserving IDs. A crash must never replay a
    // reserved ID against another account, even after project load has changed.
    if (task.m_journal) task.m_journal->set(field,address);
    return address;
}
auto task_reserve(load_task_t& task, const std::string& key, std::size_t count,
                   std::string address, std::string type,
                   std::string owner_field_key) -> std::vector<std::string>
{
    const auto owner_key = owner_field_key.empty() ? ("owner:" + key) : owner_field_key;
    nlohmann::json fields = nlohmann::json::object();
    if (address.empty())
    {
        if (task.m_journal)
        {
            if (const auto saved = task.m_journal->field(owner_key))
                address = saved->get<std::string>();
        }
        if (address.empty())
        {
            address = task.m_session->choose(static_cast<std::uint64_t>(count) * drive_write_quota_units);
            fields[owner_key] = address;
        }
    }
    else if (!owner_field_key.empty())
    {
        if (!task.m_journal || !task.m_journal->field(owner_key))
            fields[owner_key] = address;
    }
    const auto* upload = dynamic_cast<const upload_task_t*>(&task);
    const bool use_generated = upload && upload->m_write_mode == upload_write_mode_t::generated_post;
    auto reserve = [&](std::size_t size)
    {
        auto held_queue = task.m_session->queue_for(address, use_generated);
        if (!held_queue) throw std::runtime_error{"No account reserve is available."};
        return held_queue->get(size, &task.m_control->cancelled, task.m_control);
    };
    auto ids = task.m_journal
        ? task.m_journal->allocate(key, count, reserve, fields, address, type)
        : reserve(count);
    for (const auto& id : ids) task.m_session->remember(id, address, type);
    return ids;
}
