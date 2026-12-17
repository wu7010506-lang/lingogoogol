module;

#include <nlohmann/json.hpp>

module storage.google.account;

import std;
import external.curl;
import storage.encode;
import storage.crypto;
import storage.http.curl;
import storage.google.oauth;

namespace
{
    constexpr auto default_token_endpoint{ "https://oauth2.googleapis.com/token" };
    std::atomic_int token_retry_limit{-1};
    std::mutex test_hooks_mutex;
    std::function<std::chrono::steady_clock::time_point()> test_clock_fn;
    std::string test_token_endpoint;

    auto current_token_endpoint() -> std::string
    {
        std::lock_guard lock{ test_hooks_mutex };
        return test_token_endpoint.empty() ? std::string{ default_token_endpoint } : test_token_endpoint;
    }

    auto parse_safe_oauth_error(std::string_view body) -> std::string
    {
        static constexpr std::string_view known[]{
            "invalid_grant", "invalid_client", "unauthorized_client",
            "invalid_request", "unsupported_grant_type", "invalid_scope"};
        if (body.size() > 65536) return {};
        const auto data = nlohmann::json::parse(body, nullptr, false);
        if (!data.is_object()) return {};
        if (const auto err = data.find("error"); err != data.end() && err->is_string())
        {
            const auto& text = err->get_ref<const std::string&>();
            if (std::ranges::find(known, text) != std::end(known)) return text;
        }
        return {};
    }

    // Both signing and network I/O run on the OAuth worker, never under the
    // account mutex or while the GUI is constructing a Drive request.
    class token_request_t : public curl_easy_t
    {
        std::string m_address;
        std::string m_key;
        std::chrono::steady_clock::time_point m_grace_deadline{};
        bool m_ever_succeeded{};
        unsigned m_retries{};
        std::string m_last_failure;
        std::string m_oauth_error;
        bool m_saw_invalid_grant{};
        std::chrono::steady_clock::time_point m_retry_at{};
        std::chrono::steady_clock::time_point m_attempt_started{};
    public:
        std::string token;
        std::chrono::steady_clock::time_point expires_at{};
        std::chrono::steady_clock::time_point refresh_at{};

        token_request_t(std::string address, std::string key,
                        std::chrono::steady_clock::time_point grace_deadline = {},
                        bool ever_succeeded = false)
            : m_address{ std::move(address) }, m_key{ std::move(key) },
              m_grace_deadline{ grace_deadline }, m_ever_succeeded{ ever_succeeded }
        {
            api_curl(curl_easy_setopt(interface_get(), CURLOPT_VERBOSE, 0L));
        }
        auto error_context() const -> std::string override
        {
            return curl_easy_t::error_context() + " account=" + storage_digest(m_address).substr(0, 12);
        }
        auto failure_reason() const -> std::string override
        {
            auto msg = "OAuth token request failed (HTTP " + std::to_string(m_response_code) + ")";
            if (!m_oauth_error.empty()) msg += " (" + m_oauth_error + ")";
            return msg;
        }
        auto error_class() const -> http_error_class_t override
        {
            if (m_response_code == 400 && m_oauth_error == "invalid_grant" &&
                !m_ever_succeeded && m_grace_deadline != std::chrono::steady_clock::time_point{} &&
                google_account_t::clock_now() < m_grace_deadline)
            {
                return http_error_class_t::transient_server;
            }
            return curl_easy_t::error_class();
        }
        auto prepare() -> bool override
        {
            const auto now_tp{ google_account_t::clock_now() };
            if (now_tp < m_retry_at) return false;
            if (m_saw_invalid_grant && !m_ever_succeeded && m_grace_deadline != std::chrono::steady_clock::time_point{} &&
                m_retries > 0 && now_tp >= m_grace_deadline)
            {
                throw std::runtime_error{ "OAuth token request rejected (HTTP 400: invalid_grant, grace expired)." };
            }
            if (m_saw_invalid_grant && m_grace_deadline != std::chrono::steady_clock::time_point{} &&
                !m_ever_succeeded && m_retries > 0)
            {
                const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(m_grace_deadline - now_tp).count();
                const auto timeout_s = std::clamp<long>(remaining, 5L, 300L);
                api_curl(curl_easy_setopt(interface_get(), CURLOPT_TIMEOUT, timeout_s));
            }
            else
            {
                api_curl(curl_easy_setopt(interface_get(), CURLOPT_TIMEOUT, 300L));
            }
            const auto endpoint = current_token_endpoint();
            // Unlimited retries can outlive a JWT's one-hour validity. Sign
            // each attempt on this background worker instead of reusing it.
            const auto now{ std::time(nullptr) };
            const auto header{ base64url_encode(R"({"alg":"RS256","typ":"JWT"})") };
            const auto claims{ base64url_encode(nlohmann::json{
                { "iss", m_address }, { "scope", "https://www.googleapis.com/auth/drive" },
                { "aud", default_token_endpoint }, { "exp", now + 3600 }, { "iat", now }
            }.dump()) };
            auto assertion{ header + "." + claims };
            try { assertion += "." + base64url_encode(sha256withrsa(assertion, m_key)); }
            catch (...) { throw std::runtime_error{ "Could not sign the OAuth token request." }; }
            host_set(endpoint);
            header_set("Content-Type", "application/x-www-form-urlencoded");
            // RFC 7523 uses the full grant-type URN; omitting "grant-type:"
            // makes the OAuth endpoint reject startup authentication with HTTP 400.
            method_post("grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=" + assertion);
            m_attempt_started = google_account_t::clock_now();
            return true;
        }
        auto parse() -> void override
        {
            if (!curl_easy_t::valid())
            {
                m_oauth_error = parse_safe_oauth_error(payload());
                m_saw_invalid_grant = (m_response_code == 400 && m_oauth_error == "invalid_grant");
                return;
            }
            m_oauth_error.clear();
            m_saw_invalid_grant = false;
            // Do not expose token endpoint bodies in exceptions or logs.
            try
            {
                const auto response = nlohmann::json::parse(payload());
                token = response.at("access_token").get<std::string>();
                if (!response.at("expires_in").is_number_integer())
                    throw std::invalid_argument{ "Invalid token lifetime type." };
                const auto lifetime{ response.at("expires_in").get<std::int64_t>() };
                if (token.empty() || lifetime <= 0 || lifetime > std::numeric_limits<int>::max())
                    throw std::invalid_argument{ "Invalid token lifetime." };
                // Be conservative about time spent waiting for the response;
                // receiving a delayed reply must not extend the token lifetime.
                const auto now_tp = google_account_t::clock_now();
                expires_at = m_attempt_started + std::chrono::seconds{ lifetime };
                if (expires_at <= now_tp)
                    throw std::invalid_argument{ "Token already expired." };
                refresh_at = expires_at - std::chrono::seconds{ std::min<std::int64_t>(60, lifetime / 10) };
            }
            catch (...) { throw std::runtime_error{ "Invalid OAuth token response." }; }
        }
        auto failed(std::string reason) -> void override
        {
            // Preserve the safe HTTP/transport summary before resume() rewinds
            // the attempt. Never copy token response bodies into this exception.
            m_last_failure = std::move(reason);
            resume();
        }
        auto resume() -> void override
        {
            const auto now_tp{ google_account_t::clock_now() };
            const bool saw_invalid_grant{
                m_response_code == 400 && m_oauth_error == "invalid_grant"
            };
            m_saw_invalid_grant = saw_invalid_grant;
            const bool grace_eligible{
                saw_invalid_grant && !m_ever_succeeded &&
                m_grace_deadline != std::chrono::steady_clock::time_point{}
            };
            const auto server_retry_after{ retry_after() };
            if (grace_eligible)
            {
                if (now_tp >= m_grace_deadline)
                    throw std::runtime_error{ "OAuth token request rejected (HTTP 400: invalid_grant, grace expired)." };
                const auto base_ms = std::chrono::milliseconds{ (1ULL << std::min<unsigned>(m_retries, 4u)) * 1000ULL };
                thread_local std::mt19937_64 rng{ std::random_device{}() };
                const auto jitter_max = static_cast<std::uint64_t>(base_ms.count() / 2);
                const auto jitter_ms = jitter_max
                    ? std::chrono::milliseconds{ std::uniform_int_distribution<std::uint64_t>{ 0, jitter_max }(rng) }
                    : std::chrono::milliseconds{ 0 };
                auto delay = std::min(base_ms + jitter_ms, std::chrono::milliseconds{ 15000 });
                if (server_retry_after)
                {
                    const auto server_ms = std::chrono::duration_cast<std::chrono::milliseconds>(*server_retry_after);
                    if (server_ms > delay) delay = server_ms;
                }
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(m_grace_deadline - now_tp);
                if (delay > remaining) delay = remaining;
                if (m_retries < std::numeric_limits<unsigned>::max()) ++m_retries;
                curl_easy_t::resume();
                m_oauth_error.clear();
                m_retry_at = now_tp + delay;
                return;
            }
            if (m_response_code >= 400 && m_response_code < 500 && m_response_code != 429)
            {
                throw std::runtime_error{ "OAuth token request rejected (HTTP " + std::to_string(m_response_code) +
                    (m_oauth_error.empty() ? "" : ": " + m_oauth_error) + ")." };
            }
            if (server_retry_after && *server_retry_after > std::chrono::seconds{ 300 })
            {
                throw std::runtime_error{ "OAuth token request throttled (Retry-After " +
                    std::to_string(server_retry_after->count()) + "s exceeds budget)." };
            }
            const auto limit = token_retry_limit.load(std::memory_order_relaxed);
            if (limit >= 0 && m_retries >= static_cast<unsigned>(limit))
                throw std::runtime_error{ "OAuth token request failed after " + std::to_string(m_retries) +
                    " retries. Last failure: " + m_last_failure };
            const auto base_ms = std::chrono::milliseconds{ (1ULL << std::min<unsigned>(m_retries, 5u)) * 1000ULL };
            thread_local std::mt19937_64 rng{ std::random_device{}() };
            const auto jitter_max = static_cast<std::uint64_t>(base_ms.count() / 2);
            const auto jitter_ms = jitter_max
                ? std::chrono::milliseconds{ std::uniform_int_distribution<std::uint64_t>{ 0, jitter_max }(rng) }
                : std::chrono::milliseconds{ 0 };
            auto delay = std::min(base_ms + jitter_ms, std::chrono::milliseconds{ 30000 });
            if (server_retry_after)
            {
                const auto server_ms = std::chrono::duration_cast<std::chrono::milliseconds>(*server_retry_after);
                if (server_ms > delay) delay = server_ms;
            }
            if (m_retries < std::numeric_limits<unsigned>::max()) ++m_retries;
            curl_easy_t::resume();
            m_oauth_error.clear();
            m_retry_at = now_tp + delay;
        }
    };
}

struct google_account_t::implementation_t
{
    std::mutex mutex;
    std::string address;
    std::string key;
    std::string token;
    std::chrono::steady_clock::time_point expires_at{};
    std::chrono::steady_clock::time_point refresh_at{};
    std::chrono::steady_clock::time_point grace_deadline{};
    bool ever_succeeded{};
    bool refreshing{};
    bool stopped{};
    bool force_appdata{};
    std::exception_ptr error;
    std::shared_ptr<google_oauth_user_t> oauth;
    std::shared_ptr<request_control_t> oauth_control{std::make_shared<request_control_t>()};
    std::future<oauth_tokens_t> oauth_job;
    // Last: destroy the worker (and its socket callbacks) before account state.
    std::unique_ptr<curl_multi_worker_t> worker;
};

namespace
{
std::mutex default_account_mutex;
std::shared_ptr<google_account_t> default_account;
} // namespace
auto google_account_t::default_set(google_account_t account) -> void
{
    default_shared_set(std::make_shared<google_account_t>(std::move(account)));
}
auto google_account_t::default_shared_set(std::shared_ptr<google_account_t> account) -> void
{
    std::lock_guard lock{default_account_mutex};
    default_account = std::move(account);
}
auto google_account_t::default_shared() -> std::shared_ptr<google_account_t>
{
    std::lock_guard lock{default_account_mutex};
    if (!default_account)
        default_account = std::make_shared<google_account_t>();
    return default_account;
}
auto google_account_t::default_get() -> google_account_t &
{
    return *default_shared();
}

google_account_t::google_account_t() : m_impl{ std::make_unique<implementation_t>() } {}
auto google_account_t::token_retry_limit_set(int limit) -> void
{
    if (limit < -1) throw std::invalid_argument{"Invalid OAuth token retry limit."};
    token_retry_limit.store(limit, std::memory_order_relaxed);
}
auto google_account_t::clock_now() -> std::chrono::steady_clock::time_point
{
    std::function<std::chrono::steady_clock::time_point()> fn;
    {
        std::lock_guard lock{ test_hooks_mutex };
        fn = test_clock_fn;
    }
    return fn ? fn() : std::chrono::steady_clock::now();
}
auto google_account_t::set_test_clock(std::function<std::chrono::steady_clock::time_point()> clock_fn) -> void
{
    std::lock_guard lock{ test_hooks_mutex };
    test_clock_fn = std::move(clock_fn);
}
auto google_account_t::set_token_endpoint_for_test(std::string url) -> void
{
    std::lock_guard lock{ test_hooks_mutex };
    test_token_endpoint = std::move(url);
}
google_account_t::google_account_t(std::string address, std::string_view key) : google_account_t{}
{
    init(std::move(address), key);
}
google_account_t::~google_account_t() = default;
google_account_t::google_account_t(google_account_t&&) noexcept = default;
auto google_account_t::operator=(google_account_t&&) noexcept -> google_account_t& = default;

auto google_account_t::init(std::string address, std::string_view key) -> void
{
    auto state{ std::make_unique<implementation_t>() };
    state->address = std::move(address);
    state->key = key;
    m_impl = std::move(state);
}

auto google_account_t::init_oauth(std::shared_ptr<google_oauth_user_t> user) -> void
{
    auto state{std::make_unique<implementation_t>()};
    state->address = user->address();
    const auto tokens = user->tokens();
    state->token = tokens.access;
    state->expires_at = std::chrono::steady_clock::now() + std::chrono::seconds{
        std::max<std::int64_t>(0,tokens.expires-std::time(nullptr)-5)};
    state->refresh_at = state->expires_at-std::chrono::seconds{60};
    state->oauth = std::move(user);
    m_impl = std::move(state);
}

auto google_account_t::update_oauth(std::shared_ptr<google_oauth_user_t> user) -> void
{
    std::future<oauth_tokens_t> previous;
    std::shared_ptr<request_control_t> control;
    {
        std::lock_guard lock{m_impl->mutex};
        if (!m_impl->oauth || user->storage_id()!=m_impl->oauth->storage_id() || m_impl->stopped)
            throw std::runtime_error{"Cannot replace a different or stopped OAuth account."};
        if (m_impl->oauth->credential_id()==user->credential_id()) return;
        previous = std::move(m_impl->oauth_job);
        control = std::move(m_impl->oauth_control);
        m_impl->oauth_control = std::make_shared<request_control_t>();
        m_impl->oauth = std::move(user);
        const auto tokens = m_impl->oauth->tokens();
        m_impl->token = tokens.access;
        m_impl->expires_at = std::chrono::steady_clock::now()+std::chrono::seconds{
            std::max<std::int64_t>(0,tokens.expires-std::time(nullptr)-5)};
        m_impl->refresh_at = m_impl->expires_at-std::chrono::seconds{60};
        m_impl->error = {};
    }
    // Join outside the account lock so GUI requests can use the new token.
    control->cancel();
    if (previous.valid()) previous.wait();
}

auto google_account_t::set_new_key_grace(
    std::chrono::steady_clock::time_point created_at, std::chrono::seconds window) -> void
{
    std::lock_guard lock{ m_impl->mutex };
    if (m_impl->ever_succeeded || window <= std::chrono::seconds{ 0 }) return;
    const auto deadline = created_at + window;
    if (deadline > m_impl->grace_deadline) m_impl->grace_deadline = deadline;
}

auto google_account_t::try_token() -> std::optional<std::string>
{
    std::unique_lock lock{ m_impl->mutex };
    if (m_impl->stopped) throw std::runtime_error{ "OAuth token worker stopped." };
    if (m_impl->oauth)
    {
        if (m_impl->oauth_job.valid() &&
            m_impl->oauth_job.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
        {
            try
            {
                const auto tokens = m_impl->oauth_job.get();
                m_impl->token = tokens.access;
                m_impl->expires_at = std::chrono::steady_clock::now()+std::chrono::seconds{
                    std::max<std::int64_t>(0,tokens.expires-std::time(nullptr)-5)};
                m_impl->refresh_at = m_impl->expires_at-std::chrono::seconds{60};
            }
            catch (...) { m_impl->error = std::current_exception(); }
        }
        const auto now = std::chrono::steady_clock::now();
        const bool usable = !m_impl->token.empty() && now<m_impl->expires_at;
        if (!usable && m_impl->error) std::rethrow_exception(m_impl->error);
        if (now>=m_impl->refresh_at && !m_impl->oauth_job.valid() && !m_impl->error)
            m_impl->oauth_job = std::async(std::launch::async,
                [user=m_impl->oauth,control=m_impl->oauth_control] { return user->refresh(control); });
        return usable ? std::optional{m_impl->token} : std::nullopt;
    }
    if (m_impl->refreshing)
    {
        try
        {
            m_impl->worker->run();
            if (m_impl->worker->ready_nonempty())
            {
                auto result{ m_impl->worker->ready_get_unique() };
                const auto& response{ dynamic_cast<token_request_t&>(*result) };
                m_impl->token = response.token;
                m_impl->expires_at = response.expires_at;
                m_impl->refresh_at = response.refresh_at;
                m_impl->ever_succeeded = true;
                m_impl->grace_deadline = {};
                m_impl->refreshing = false;
            }
        }
        catch (...)
        {
            m_impl->error = std::current_exception();
            m_impl->refreshing = false;
        }
    }
    const auto now{ clock_now() };
    const bool usable{ !m_impl->token.empty() && now < m_impl->expires_at };
    // A failed proactive refresh does not discard a still-valid token. Once it
    // expires (or is rejected), surface the error instead of endlessly retrying.
    if (!usable && m_impl->error) std::rethrow_exception(m_impl->error);
    if (now >= m_impl->refresh_at && !m_impl->refreshing && !m_impl->error)
    {
        if (m_impl->address.empty() || m_impl->key.empty())
            throw std::runtime_error{ "Google account credentials are not configured." };
        if (!m_impl->worker) m_impl->worker = std::make_unique<curl_multi_worker_t>();
        m_impl->worker->add(token_request_t{
            m_impl->address, m_impl->key, m_impl->grace_deadline, m_impl->ever_succeeded });
        m_impl->refreshing = true;
    }
    if (usable) return m_impl->token;
    return std::nullopt;
}

auto google_account_t::get_token() -> std::string
{
    return get_token({});
}

auto google_account_t::get_token(const std::shared_ptr<request_control_t>& control,
                                 std::chrono::steady_clock::time_point deadline) -> std::string
{
    while (true)
    {
        if (control && control->cancelled) throw std::runtime_error{ "Task cancelled." };
        if (auto token{ try_token() }) return *token;
        if (deadline != std::chrono::steady_clock::time_point{} && clock_now() >= deadline)
        {
            stop();
            throw std::runtime_error{ "OAuth token acquisition timed out." };
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
    }
}

auto google_account_t::reject_token(std::string_view rejected) -> void
{
    std::unique_lock lock{ m_impl->mutex };
    if (m_impl->token == rejected)
    {
        m_impl->token.clear();
        m_impl->expires_at = {};
        m_impl->refresh_at = {};
    }
}

auto google_account_t::stop() -> void
{
    std::unique_ptr<curl_multi_worker_t> worker;
    std::future<oauth_tokens_t> oauth_job;
    {
        std::unique_lock lock{ m_impl->mutex };
        m_impl->oauth_control->cancel();
        oauth_job = std::move(m_impl->oauth_job);
        m_impl->stopped = true;
        worker = std::move(m_impl->worker);
    }
    // Never hold the account mutex across socket shutdown or thread joins.
    if (worker) worker->stop();
    if (oauth_job.valid()) oauth_job.wait();
}

auto google_account_t::retry() -> void
{
    std::unique_ptr<curl_multi_worker_t> failed;
    {
        std::lock_guard lock{m_impl->mutex};
        if (!m_impl->error || m_impl->stopped)
            return;
        m_impl->error = {};
        m_impl->refreshing = false;
        failed = std::move(m_impl->worker);
    }
    if (failed)
        failed->stop();
}

auto google_account_t::address() const -> std::string
{
    std::lock_guard lock{m_impl->mutex};
    return m_impl->address;
}

auto google_account_t::appdata() const -> bool
{
    std::lock_guard lock{m_impl->mutex};
    return m_impl->oauth != nullptr || m_impl->force_appdata;
}

auto google_account_t::set_appdata_for_test(bool enabled) -> void
{
    std::lock_guard lock{m_impl->mutex};
    m_impl->force_appdata = enabled;
}
