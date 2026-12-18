module;
#include <nlohmann/json.hpp>
module storage.google.easy;

import std;
import external.curl;
import storage.google.account;

namespace
{
    std::mutex api_host_mutex;
    std::string api_host_override;
}

auto google_api_error_reason(std::string_view body) -> std::string
{
    // Emit only documented reason identifiers; never expose server error messages or payloads.
    static constexpr std::string_view known[]{
        "badRequest", "invalid", "invalidParameter", "invalidValue", "parseError", "required",
        "notFound", "insufficientPermissions", "appNotAuthorizedToFile", "forbidden", "authError",
        "rateLimitExceeded", "userRateLimitExceeded", "dailyLimitExceeded", "storageQuotaExceeded",
        "activeItemCreationLimitExceeded", "teamDriveFileLimitExceeded", "teamDriveHierarchyTooDeep",
        "numChildrenInNonRootLimitExceeded", "notSupportedForAppDataFolderFiles",
        "downloadQuotaExceeded", "sharingRateLimitExceeded", "backendError", "internalError",
        "invalid_grant", "invalid_client", "unauthorized_client", "invalid_request",
        "unsupported_grant_type", "invalid_scope"};
    if (body.size() > 65536) return {};
    const auto data = nlohmann::json::parse(body, nullptr, false);
    if (!data.is_object()) return {};
    if (const auto top_error = data.find("error"); top_error != data.end() && top_error->is_string())
    {
        const auto& text = top_error->get_ref<const std::string&>();
        if (std::ranges::find(known, text) != std::end(known)) return text;
    }
    const auto error = data.find("error");
    if (error == data.end() || !error->is_object()) return {};
    if (const auto status = error->find("status"); status != error->end() && status->is_string())
    {
        if (status->get_ref<const std::string&>() == "RESOURCE_EXHAUSTED")
            return "rateLimitExceeded";
    }
    const auto errors = error->find("errors");
    if (errors == error->end() || !errors->is_array()) return {};
    for (const auto& item : *errors)
    {
        if (!item.is_object()) continue;
        const auto reason = item.find("reason");
        if (reason != item.end() && reason->is_string())
        {
            const auto& text = reason->get_ref<const std::string&>();
            if (std::ranges::find(known, text) != std::end(known)) return text;
        }
    }
    return {};
}

auto classify_google_http(long status, std::string_view reason, bool allow_missing) -> http_error_class_t
{
    if ((status >= 200 && status < 300) || (allow_missing && status == 404))
        return http_error_class_t::ok;
    if (status == 401 || reason == "authError")
        return http_error_class_t::auth_rejected;
    if (status == 429 ||
        (status == 403 &&
         (reason == "rateLimitExceeded" || reason == "userRateLimitExceeded" ||
          reason == "sharingRateLimitExceeded")))
        return http_error_class_t::rate_limited;
    if (status == 403 &&
        (reason == "storageQuotaExceeded" || reason == "dailyLimitExceeded" ||
         reason == "activeItemCreationLimitExceeded"))
        return http_error_class_t::quota_exhausted;
    if (status == 408 || (status >= 500 && status < 600) ||
        reason == "backendError" || reason == "internalError")
        return http_error_class_t::transient_server;
    if (status >= 400 && status < 500)
        return http_error_class_t::permanent_client;
    return http_error_class_t::transient_server;
}

namespace
{
    // Whether a rate limit holds back every account of the project rather than only
    // the account that was refused. A 403 rateLimitExceeded is Drive's own limit for
    // one user: "The user has reached Google Drive API's maximum request rate."
    // Holding back the whole project for it kept all of its accounts slow: on a long
    // upload a few refusals per second, about 2-4 % of the requests, cut the speed
    // from 9 MB/s to 1-2 MB/s for ten minutes at a time. storage/google/batch/.cpp
    // applies the same rule to the parts of a batch.
    auto rate_limit_project_wide(long status, std::string_view reason) -> bool
    {
        return (status == 429 && (reason.empty() || reason == "rateLimitExceeded")) ||
               reason == "dailyLimitExceeded" || reason == "sharingRateLimitExceeded";
    }

    // How long to hold back after the given number of refusals in a row: 1, 2, 4 ...
    // seconds, at most `limit`. Accounts that were refused together would all try
    // again at the same moment, so from the second refusal on each waits up to a
    // quarter longer, depending on its name. With a limit of one second every
    // refusal waits exactly one second.
    auto backoff_wait(std::size_t refusals, std::string_view key, std::chrono::milliseconds limit)
        -> std::chrono::milliseconds
    {
        constexpr std::chrono::milliseconds first{ 1000 };
        if (limit <= first || refusals <= 1) return first;
        auto wait = first;
        for (std::size_t n{ 1 }; n < refusals && wait < limit; ++n) wait *= 2;
        wait = std::min(wait, limit);
        return wait + wait * static_cast<long long>(std::hash<std::string_view>{}(key) % 251) / 1000;
    }
}

auto verify_create_2xx_id(std::string_view body, std::string_view expected_id) -> bool
{
    const auto data = nlohmann::json::parse(body, nullptr, false);
    if (!data.is_object()) return false;
    const auto id = data.find("id");
    return id != data.end() && id->is_string() && id->get_ref<const std::string&>() == expected_id;
}

auto verify_created_blob_response(std::string_view body, const blob_create_verify_t& expected) -> bool
{
    const auto data = nlohmann::json::parse(body, nullptr, false);
    if (!data.is_object()) return false;
    const auto id = data.find("id");
    if (id == data.end() || !id->is_string() || id->get_ref<const std::string&>() != expected.id)
        return false;
    if (const auto trashed = data.find("trashed"); trashed != data.end() && trashed->is_boolean() && trashed->get<bool>())
        return false;
    const auto spaces = data.find("spaces");
    if (spaces == data.end() || !spaces->is_array()) return false;
    bool has_space{};
    for (const auto& sp : *spaces)
    {
        if (sp.is_string() && sp.get_ref<const std::string&>() == expected.expected_space)
        {
            has_space = true;
            break;
        }
    }
    if (!has_space) return false;
    const auto name = data.find("name");
    const std::string name_str = (name != data.end() && name->is_string()) ? name->get<std::string>() : std::string{};
    if (storage_digest(name_str) != expected.expected_name_sha256)
        return false;
    const auto desc = data.find("description");
    const std::string desc_str = (desc != data.end() && desc->is_string()) ? desc->get<std::string>() : std::string{};
    if (storage_digest(desc_str) != expected.expected_desc_sha256)
        return false;
    if (!expected.op_nonce.empty())
    {
        const auto props = data.find("appProperties");
        if (props == data.end() || !props->is_object()) return false;
        const auto op = props->find("lgoOp");
        if (op == props->end() || !op->is_string() || op->get_ref<const std::string&>() != expected.op_nonce)
            return false;
    }
    return true;
}

auto google_rate_limiter_t::lease_t::release() noexcept -> void
{
    if (m_limiter)
    {
        m_limiter->release_slot(m_project, m_account);
        m_limiter = nullptr;
    }
}

auto google_rate_limiter_t::instance() -> google_rate_limiter_t&
{
    static google_rate_limiter_t singleton{};
    return singleton;
}

google_rate_limiter_t::google_rate_limiter_t()
    : m_config{}
{}

google_rate_limiter_t::google_rate_limiter_t(config_t config)
    : m_config{ config }
{}

auto google_rate_limiter_t::set_clock_for_test(
    std::function<std::chrono::steady_clock::time_point()> clock_fn) -> void
{
    std::lock_guard lock{ m_mutex };
    m_clock = std::move(clock_fn);
}

auto google_rate_limiter_t::configure(config_t config) -> void
{
    std::lock_guard lock{ m_mutex };
    m_config = config;
}

auto google_rate_limiter_t::now_locked() const -> std::chrono::steady_clock::time_point
{
    return m_clock ? m_clock() : std::chrono::steady_clock::now();
}

auto google_rate_limiter_t::try_acquire(const std::string& project, const std::string& account)
    -> std::optional<lease_t>
{
    std::lock_guard lock{ m_mutex };
    const auto now = now_locked();

    auto* proj = project.empty() ? nullptr : &m_projects[project];
    if (proj && proj->window == 0) proj->window = m_config.proj_init;
    auto* sa = account.empty() ? nullptr : &m_accounts[account];
    if (sa && sa->window == 0) sa->window = m_config.sa_init;

    if (proj && (now < proj->cooldown_until || proj->inflight >= proj->window))
        return std::nullopt;
    if (sa && (now < sa->cooldown_until || sa->inflight >= sa->window))
        return std::nullopt;

    if (proj) ++proj->inflight;
    if (sa) ++sa->inflight;
    return lease_t{ this, project, account };
}

auto google_rate_limiter_t::release_slot(const std::string& project, const std::string& account) noexcept -> void
{
    std::lock_guard lock{ m_mutex };
    if (!project.empty())
    {
        if (auto it = m_projects.find(project); it != m_projects.end() && it->second.inflight > 0)
            --it->second.inflight;
    }
    if (!account.empty())
    {
        if (auto it = m_accounts.find(account); it != m_accounts.end() && it->second.inflight > 0)
            --it->second.inflight;
    }
}

auto google_rate_limiter_t::record_success(const std::string& project, const std::string& account,
                                           bool clears_account_quota) -> void
{
    std::lock_guard lock{ m_mutex };
    auto reward = [](bucket_t& bucket, std::size_t init_win, std::size_t max_win, bool clear_quota)
    {
        if (bucket.window == 0) bucket.window = init_win;
        bucket.refusals = 0;
        bucket.auth_degraded_until = {};
        if (clear_quota) bucket.quota_exhausted_until = {};
        // Slow start: until the first limit is seen, a window that is really in
        // use doubles every round. One slot per round would need minutes to reach
        // the rate the server accepts.
        if (bucket.last_shrink == std::chrono::steady_clock::time_point{} &&
            bucket.inflight * 2 >= bucket.window)
        {
            bucket.success_streak = 0;
            bucket.window = std::min(max_win, bucket.window + 1);
            return;
        }
        if (++bucket.success_streak >= bucket.window)
        {
            bucket.success_streak = 0;
            bucket.window = std::min(max_win, bucket.window + 1);
        }
    };
    if (!project.empty()) reward(m_projects[project], m_config.proj_init, m_config.proj_max, false);
    if (!account.empty()) reward(m_accounts[account], m_config.sa_init, m_config.sa_max, clears_account_quota);
}

auto google_rate_limiter_t::record_rate_limit(const std::string& project, const std::string& account,
                                              std::chrono::seconds retry_after, bool project_scoped) -> void
{
    std::lock_guard lock{ m_mutex };
    const auto now = now_locked();
    auto penalize = [&](bucket_t& bucket, std::string_view key, std::size_t init_win, std::size_t min_win)
    {
        if (bucket.window == 0) bucket.window = init_win;
        if (bucket.last_shrink == std::chrono::steady_clock::time_point{} ||
            now - bucket.last_shrink >= m_config.shrink_debounce)
        {
            bucket.last_shrink = now;
            bucket.window = std::max(min_win, bucket.window / 2);
            bucket.success_streak = 0;
        }
        // A refusal that arrives after the wait is over is one more in a row: the
        // next wait is twice as long. Refusals of requests that were sent before
        // the wait began arrive while it lasts; they only hold it until a second
        // after the last of them, as every refusal did before.
        std::chrono::milliseconds cooldown = std::max<std::chrono::milliseconds>(retry_after, std::chrono::seconds{ 1 });
        if (now >= bucket.cooldown_until)
        {
            if (bucket.refusals < 16) ++bucket.refusals;
            cooldown = std::max(cooldown, backoff_wait(bucket.refusals, key, m_config.backoff_max));
        }
        if (now + cooldown > bucket.cooldown_until)
            bucket.cooldown_until = now + cooldown;
    };
    if (!account.empty()) penalize(m_accounts[account], account, m_config.sa_init, m_config.sa_min);
    if ((project_scoped || m_config.account_limit_holds_project) && !project.empty())
        penalize(m_projects[project], project, m_config.proj_init, m_config.proj_min);
}

auto google_rate_limiter_t::record_quota_exhausted(const std::string& project, const std::string& account,
                                                   std::string_view reason) -> void
{
    std::lock_guard lock{ m_mutex };
    const auto until = now_locked() + std::chrono::minutes{ 10 };
    if (reason == "dailyLimitExceeded")
    {
        if (!project.empty())
        {
            auto& b = m_projects[project];
            if (b.window == 0) b.window = m_config.proj_init;
            b.quota_exhausted_until = std::max(b.quota_exhausted_until, until);
        }
    }
    else
    {
        if (!account.empty())
        {
            auto& b = m_accounts[account];
            if (b.window == 0) b.window = m_config.sa_init;
            b.quota_exhausted_until = std::max(b.quota_exhausted_until, until);
        }
    }
}

auto google_rate_limiter_t::record_auth_error(const std::string& account) -> void
{
    if (account.empty()) return;
    std::lock_guard lock{ m_mutex };
    const auto until = now_locked() + std::chrono::seconds{ 15 };
    auto& b = m_accounts[account];
    if (b.window == 0) b.window = m_config.sa_init;
    b.auth_degraded_until = std::max(b.auth_degraded_until, until);
}

auto google_rate_limiter_t::health(const std::string& project, const std::string& account) const -> health_t
{
    std::lock_guard lock{ m_mutex };
    const auto now = now_locked();
    health_t out{};
    out.window = m_config.sa_init;

    auto apply = [&](const std::map<std::string, bucket_t>& map, const std::string& key,
                     std::size_t init_win, bool update_window)
    {
        const auto it = map.find(key);
        if (it == map.end()) return;
        const auto& b = it->second;
        if (b.quota_exhausted_until > now) out.quota_exhausted = true;
        if (b.auth_degraded_until > now) out.auth_degraded = true;
        if (b.cooldown_until > now)
        {
            out.in_cooldown = true;
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(b.cooldown_until - now);
            if (rem > out.cooldown_remaining) out.cooldown_remaining = rem;
        }
        if (update_window)
        {
            out.window = b.window ? b.window : init_win;
            out.inflight = b.inflight;
            out.refusals = b.refusals;
        }
    };
    if (!project.empty()) apply(m_projects, project, m_config.proj_init, false);
    if (!account.empty()) apply(m_accounts, account, m_config.sa_init, true);
    return out;
}

auto google_rate_limiter_t::project_window(const std::string& project) const -> std::size_t
{
    std::lock_guard lock{ m_mutex };
    const auto it = m_projects.find(project);
    return (it == m_projects.end() || it->second.window == 0) ? m_config.proj_init : it->second.window;
}

auto google_rate_limiter_t::account_window(const std::string& account) const -> std::size_t
{
    std::lock_guard lock{ m_mutex };
    const auto it = m_accounts.find(account);
    return (it == m_accounts.end() || it->second.window == 0) ? m_config.sa_init : it->second.window;
}

auto google_rate_limiter_t::inflight(const std::string& project, const std::string& account) const
    -> std::pair<std::size_t, std::size_t>
{
    std::lock_guard lock{ m_mutex };
    const auto p = m_projects.find(project);
    const auto a = m_accounts.find(account);
    return {
        p == m_projects.end() ? 0 : p->second.inflight,
        a == m_accounts.end() ? 0 : a->second.inflight
    };
}

auto google_easy_t::get() -> google_easy_t&
{
    thread_local google_easy_t easy{};
    return easy;
}

auto google_easy_t::default_api_host() -> std::string
{
    std::lock_guard lock{ api_host_mutex };
    return api_host_override.empty() ? std::string{ "https://www.googleapis.com" } : api_host_override;
}

auto google_easy_t::set_api_host_for_test(std::string host) -> void
{
    std::lock_guard lock{ api_host_mutex };
    api_host_override = std::move(host);
}

google_easy_t::google_easy_t() : curl_easy_t{} { host_set(default_api_host()); }
google_easy_t::google_easy_t(curl_easy_t&& in) : curl_easy_t{ std::move(in) }
{
    host_set(default_api_host());
}

auto google_easy_t::clear() -> void
{
    curl_easy_t::clear();
    host_set(default_api_host());
    m_sent_token.clear();
    m_auth_retries = 0;
    m_api_reason.clear();
    m_lease.reset();
    m_create_verify.reset();
    m_verify_phase = create_verify_phase_t::none;
    m_verify_confirmed = false;
    m_verify_permanent_fail = false;
    m_verify_transitioned = false;
    m_precheck_evaluated = false;
    m_verify_404_attempts = 0;
    m_saved_post_path.clear();
    m_saved_post_query.clear();
    m_saved_post_headers.clear();
    m_saved_post_body.clear();
    m_pending_confirm_ids.clear();
}

auto google_easy_t::set_create_verify(blob_create_verify_t verify) -> void
{
    m_create_verify = std::move(verify);
    m_verify_phase = create_verify_phase_t::none;
    m_verify_confirmed = false;
    m_verify_permanent_fail = false;
    m_verify_transitioned = false;
    m_precheck_evaluated = false;
    m_verify_404_attempts = 0;
    m_saved_post_path = m_path;
    m_saved_post_query = m_query;
    m_saved_post_headers = m_header;
    m_saved_post_body = request_body();
    m_pending_confirm_ids.clear();
}

auto google_easy_t::configure_verify_get(const std::string& id) -> void
{
    const auto saved = m_auth_retries;
    m_path = "/drive/v3/files/" + id;
    m_query.clear();
    m_query["fields"] = "id,name,description,spaces,trashed,appProperties";
    m_header.erase("Content-Type");
    if (!m_sent_token.empty()) m_header["Authorization"] = "Bearer " + m_sent_token;
    curl_easy_t::method_get();
    m_auth_retries = saved;
}

auto google_easy_t::restore_original_post() -> void
{
    const auto saved = m_auth_retries;
    m_path = m_saved_post_path;
    m_query = m_saved_post_query;
    m_header = m_saved_post_headers;
    if (!m_sent_token.empty()) m_header["Authorization"] = "Bearer " + m_sent_token;
    curl_easy_t::method_post(m_saved_post_body);
    m_auth_retries = saved;
}

auto google_easy_t::estimated_quota_units() const -> std::uint64_t
{
    const auto& v = verb();
    return (v == "POST" || v == "PATCH" || v == "DELETE") ? 50ULL : 5ULL;
}

auto google_easy_t::method() -> void
{
    // Request construction is GUI-safe: OAuth I/O/signing is deferred until
    // prepare(), immediately before the attempt is attached to CURLM.
    m_auth_retries = 0;
    curl_easy_t::method();
}

auto google_easy_t::replay() -> bool
{
    if (m_create_verify && m_create_verify->durable_reservation && m_journal)
    {
        if (!m_precheck_evaluated)
        {
            if (const auto stored = m_journal->create_intent(m_create_verify->id);
                stored && *stored != *m_create_verify)
            {
                throw std::runtime_error{"Saved upload verification fingerprint changed."};
            }
            if (!m_journal->is_blob_confirmed(m_create_verify->id))
            {
                if (m_journal->has_restored_create_intent(m_create_verify->id))
                {
                    m_verify_phase = create_verify_phase_t::precheck_get;
                    configure_verify_get(m_create_verify->id);
                }
                else
                {
                    m_journal->record_create_intents({*m_create_verify});
                }
            }
            m_precheck_evaluated = true;
        }
        if (m_journal->is_blob_confirmed(m_create_verify->id))
        {
            m_verify_confirmed = true;
            m_verify_phase = create_verify_phase_t::none;
            m_response_code = 200;
            m_write->m_payload = "{\"id\":\"" + m_create_verify->id + "\"}";
            return true;
        }
        return false;
    }
    return curl_easy_t::replay();
}

auto google_easy_t::queue_pending_confirm(std::string id) -> void
{
    if (std::ranges::find(m_pending_confirm_ids, id) == m_pending_confirm_ids.end())
        m_pending_confirm_ids.push_back(std::move(id));
}

auto google_easy_t::drain_pending_confirms() -> std::vector<std::string>
{
    auto out = std::move(m_pending_confirm_ids);
    m_pending_confirm_ids.clear();
    return out;
}

auto google_easy_t::restore_pending_confirms(std::vector<std::string> ids) -> void
{
    for (auto& id : ids)
        queue_pending_confirm(std::move(id));
}

auto google_easy_t::flush_confirmed() -> void
{
    if (m_journal && !m_pending_confirm_ids.empty())
    {
        auto pending = drain_pending_confirms();
        try
        {
            m_journal->confirm_blobs(pending);
        }
        catch (...)
        {
            restore_pending_confirms(std::move(pending));
            throw;
        }
    }
}

auto google_easy_t::checkpoint() -> void
{
    if (m_create_verify && m_create_verify->durable_reservation)
    {
        flush_confirmed();
        return;
    }
    curl_easy_t::checkpoint();
}

auto google_easy_t::prepare() -> bool
{
    if (!m_account_context)
        m_account_context = google_account_t::default_shared();
    auto token{std::static_pointer_cast<google_account_t>(m_account_context)->try_token()};
    if (!token) return false;
    m_sent_token = std::move(*token);
    header_set("Authorization", "Bearer " + m_sent_token);
    // Rebuild curl_slist as well as the header map, preserving method and body.
    curl_easy_t::method();
    return true;
}

auto google_easy_t::parse() -> void
{
    curl_easy_t::parse();
    m_verify_transitioned = false;
    if (m_create_verify && m_create_verify->durable_reservation)
    {
        if (transport_failed())
        {
            m_api_reason.clear();
            return;
        }
        if (m_verify_phase == create_verify_phase_t::none)
        {
            if (curl_easy_t::valid())
            {
                if (verify_create_2xx_id(payload(), m_create_verify->id))
                {
                    m_api_reason.clear();
                    m_verify_confirmed = true;
                    queue_pending_confirm(m_create_verify->id);
                }
                else
                {
                    m_verify_permanent_fail = true;
                    m_api_reason = "invalid";
                }
                return;
            }
            if (m_response_code == 409)
            {
                m_api_reason.clear();
                m_verify_phase = create_verify_phase_t::conflict_get;
                m_verify_404_attempts = 0;
                m_verify_transitioned = true;
                return;
            }
            m_api_reason = google_api_error_reason(payload());
            return;
        }

        // Verification GET phase (precheck_get or conflict_get).
        if (curl_easy_t::valid())
        {
            if (verify_created_blob_response(payload(), *m_create_verify))
            {
                m_api_reason.clear();
                m_verify_confirmed = true;
                m_verify_phase = create_verify_phase_t::none;
                m_write->m_payload = "{\"id\":\"" + m_create_verify->id + "\"}";
                queue_pending_confirm(m_create_verify->id);
            }
            else
            {
                m_verify_permanent_fail = true;
                m_verify_phase = create_verify_phase_t::none;
                m_api_reason = "forbidden";
            }
            return;
        }
        if (m_response_code == 404)
        {
            m_api_reason = "notFound";
            if (m_verify_phase == create_verify_phase_t::precheck_get)
            {
                m_verify_phase = create_verify_phase_t::none;
                m_verify_transitioned = true;
            }
            else
            {
                if (++m_verify_404_attempts > 4)
                {
                    m_verify_permanent_fail = true;
                    m_verify_phase = create_verify_phase_t::none;
                }
            }
            return;
        }
        m_api_reason = google_api_error_reason(payload());
        return;
    }
    m_api_reason = curl_easy_t::valid() ? std::string{} : google_api_error_reason(payload());
}

auto google_easy_t::valid() -> bool
{
    if (m_create_verify && m_create_verify->durable_reservation)
        return m_verify_confirmed && !m_verify_permanent_fail;
    return curl_easy_t::valid();
}

auto google_easy_t::authorization_rejected() const -> bool
{
    return m_response_code == 401 || (m_response_code == 403 && m_api_reason == "authError");
}

auto google_easy_t::reject_sent_token() const -> void
{
    if (m_account_context && !m_sent_token.empty())
        std::static_pointer_cast<google_account_t>(m_account_context)->reject_token(m_sent_token);
}

auto google_easy_t::error_context() const -> std::string
{
    auto context = curl_easy_t::error_context();
    if (m_account_context)
    {
        const auto addr = std::static_pointer_cast<google_account_t>(m_account_context)->address();
        context += " account=" + (addr.empty() ? std::string{ "none" } : storage_digest(addr).substr(0, 12));
    }
    return context;
}

auto google_easy_t::failure_reason() const -> std::string
{
    if (m_verify_permanent_fail)
        return "Google API generated-ID verification failed (HTTP " + std::to_string(m_response_code) + ")";
    auto msg = "Google API request failed (HTTP " + std::to_string(m_response_code) + ")";
    if (!m_api_reason.empty()) msg += " (" + m_api_reason + ")";
    return msg;
}

auto google_easy_t::error_class() const -> http_error_class_t
{
    if (transport_failed()) return curl_easy_t::error_class();
    if (m_verify_permanent_fail) return http_error_class_t::permanent_client;
    if (m_create_verify && m_create_verify->durable_reservation)
    {
        if (m_response_code == 409 && m_verify_phase == create_verify_phase_t::conflict_get)
            return http_error_class_t::transient_server;
        if (m_response_code == 404 && (m_verify_phase != create_verify_phase_t::none || m_verify_transitioned))
            return http_error_class_t::transient_server;
    }
    return classify_google_http(m_response_code, error_reason());
}

auto google_easy_t::pending_verification() const -> bool
{
    return m_create_verify && m_create_verify->durable_reservation &&
           !m_verify_permanent_fail && m_verify_transitioned;
}

auto google_easy_t::rate_limit_identity() const -> std::pair<std::string, std::string>
{
    if (!m_account_context) return {};
    const auto addr = std::static_pointer_cast<google_account_t>(m_account_context)->address();
    if (addr.empty()) return {};
    const auto at = addr.find('@');
    const auto proj = at == std::string::npos ? addr : addr.substr(at + 1);
    return { proj, addr };
}

auto google_easy_t::acquire_dispatch_slot() -> bool
{
    if (!m_rate_limiter || m_lease) return true;
    const auto [proj, addr] = rate_limit_identity();
    if (addr.empty()) return true;
    auto lease = m_rate_limiter->try_acquire(proj, addr);
    if (!lease) return false;
    m_lease = std::move(lease);
    return true;
}

auto google_easy_t::release_dispatch_slot(bool succeeded, bool record_feedback) -> void
{
    m_lease.reset();
    if (!record_feedback || !m_rate_limiter) return;
    record_rate_limit_feedback(succeeded);
}

auto google_easy_t::record_rate_limit_feedback(bool succeeded) -> void
{
    const auto [proj, addr] = rate_limit_identity();
    if (addr.empty()) return;

    const auto cls = error_class();
    const auto reason = error_reason();
    if (succeeded && cls == http_error_class_t::ok)
    {
        const auto& v = verb();
        const bool write_op = (v == "POST" || v == "PATCH");
        m_rate_limiter->record_success(proj, addr, write_op);
    }
    else if (cls == http_error_class_t::rate_limited)
    {
        m_rate_limiter->record_rate_limit(proj, addr, retry_after().value_or(std::chrono::seconds{ 1 }),
                                          rate_limit_project_wide(m_response_code, reason));
    }
    else if (cls == http_error_class_t::quota_exhausted)
    {
        m_rate_limiter->record_quota_exhausted(proj, addr, reason);
    }
    else if (cls == http_error_class_t::auth_rejected)
    {
        m_rate_limiter->record_auth_error(addr);
    }
}

auto google_easy_t::resume() -> void
{
    if (authorization_rejected())
    {
        if (m_auth_retries++ != 0)
            throw std::runtime_error{ "Google API rejected refreshed credentials (HTTP " +
                std::to_string(m_response_code) + ")." };
        std::static_pointer_cast<google_account_t>(m_account_context)->reject_token(m_sent_token);
    }
    const bool transitioning = m_verify_transitioned;
    m_verify_transitioned = false;
    m_api_reason.clear();
    curl_easy_t::resume();
    if (m_create_verify && m_create_verify->durable_reservation && !m_verify_permanent_fail && transitioning)
    {
        if (m_verify_phase != create_verify_phase_t::none)
            configure_verify_get(m_create_verify->id);
        else
            restore_original_post();
    }
}

auto google_easy_t::suspend_sync_pending() -> void
{
    const bool transitioning = m_verify_transitioned;
    m_verify_transitioned = false;
    m_api_reason.clear();
    curl_easy_t::suspend_sync_pending();
    if (m_create_verify && m_create_verify->durable_reservation && !m_verify_permanent_fail && transitioning)
    {
        if (m_verify_phase != create_verify_phase_t::none)
            configure_verify_get(m_create_verify->id);
        else
            restore_original_post();
    }
}

auto google_easy_t::authentication_failure() const -> bool
{
    return authorization_rejected();
}

auto google_easy_t::manual_retry() -> void
{
    m_auth_retries = 0;
    resume();
}
