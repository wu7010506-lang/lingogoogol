module storage.kernel.load;
import std;
import storage.google;

auto ranges_contain(const index_ranges_t& ranges, std::uint64_t value) -> bool
{
    return ranges_contain(ranges, value, value + 1);
}

auto ranges_contain(const index_ranges_t& ranges, std::uint64_t first, std::uint64_t last) -> bool
{
    const auto next = std::ranges::upper_bound(ranges, first, {}, &index_ranges_t::value_type::first);
    return next != ranges.begin() && last <= std::prev(next)->second;
}

auto ranges_count(const index_ranges_t& ranges) -> std::uint64_t
{
    std::uint64_t result{};
    for (const auto& [first, last] : ranges) result += last - first;
    return result;
}

auto ranges_add(index_ranges_t& ranges, std::uint64_t value) -> void
{
    const auto next = std::ranges::upper_bound(ranges, value, {}, &index_ranges_t::value_type::first);
    const bool has_left = next != ranges.begin();
    if (has_left && value < std::prev(next)->second) return;
    const bool joins_left = has_left && std::prev(next)->second == value;
    const bool joins_right = next != ranges.end() && next->first == value + 1;
    if (joins_left && joins_right)
    {
        std::prev(next)->second = next->second;
        ranges.erase(next);
    }
    else if (joins_left) std::prev(next)->second = value + 1;
    else if (joins_right) next->first = value;
    else ranges.insert(next, {value, value + 1});
}

auto account_project(const std::string& address) -> std::string
{
    const auto at = address.find('@');
    return at == std::string::npos ? address : address.substr(at + 1);
}

namespace
{
    auto count_of(const std::map<std::string, std::size_t>& counts, const std::string& key) -> std::size_t
    {
        const auto found = counts.find(key);
        return found == counts.end() ? 0 : found->second;
    }
}

request_lanes_t::lane_t::lane_t(std::shared_ptr<request_lanes_t> pool, std::string account)
: m_pool{std::move(pool)}, m_account{std::move(account)}, m_project{account_project(m_account)}
{
    hold(true);
}

request_lanes_t::lane_t::~lane_t()
{
    hold(false);
}

auto request_lanes_t::lane_t::hold(bool value) -> void
{
    std::lock_guard lock{m_pool->m_mutex};
    if (std::exchange(m_held, value) == value) return;
    for (auto* count : {&m_pool->m_accounts[m_account], &m_pool->m_projects[m_project], &m_pool->m_used})
        *count = value ? *count + 1 : *count - std::min<std::size_t>(*count, 1);
}

auto request_lanes_t::slots_set(std::size_t count) -> void
{
    std::lock_guard lock{m_mutex};
    m_slots = std::max<std::size_t>(1, count);
}

auto request_lanes_t::slots() const -> std::size_t
{
    std::lock_guard lock{m_mutex};
    return m_slots;
}

auto request_lanes_t::idle() const -> std::size_t
{
    std::lock_guard lock{m_mutex};
    return m_slots > m_used ? m_slots - m_used : 1;
}

auto request_lanes_t::used(const std::string& account) const -> std::optional<std::size_t>
{
    const auto project = account_project(account);
    const auto& limiter = google_rate_limiter_t::instance();
    const auto health = limiter.health(project, account);
    if (health.in_cooldown) return std::nullopt;
    const auto project_window = limiter.project_window(project);
    std::lock_guard lock{m_mutex};
    const auto result = count_of(m_accounts, account);
    if (result >= health.window || count_of(m_projects, project) >= project_window) return std::nullopt;
    return result;
}

auto request_lanes_t::take(std::string account) -> std::shared_ptr<lane_t>
{
    return std::make_shared<lane_t>(shared_from_this(), std::move(account));
}
