module storage.google.easy;
import std;
import external.curl;
import storage.http.curl.easy;
import storage.google.account;
namespace {
    std::mutex owner_mutex;
    std::map<google_easy_t*, std::thread::id> thread_local_owners;
    std::mutex host_mutex;
    std::string host_override;
    auto mock_host() -> std::string {
        std::lock_guard lock{ host_mutex };
        if (!host_override.empty()) return host_override;
        const char* port{ std::getenv("STORAGE_GPU_TEST_PORT") };
        if (!port) throw std::runtime_error{ "Missing mock server port." };
        return std::string{ "http://127.0.0.1:" } + port;
    }
}
auto google_api_error_reason(std::string_view) -> std::string { return {}; }
auto classify_google_http(long status, std::string_view, bool allow_missing) -> http_error_class_t {
    if ((status >= 200 && status < 300) || (allow_missing && status == 404)) return http_error_class_t::ok;
    if (status == 401) return http_error_class_t::auth_rejected;
    if (status == 429) return http_error_class_t::rate_limited;
    if (status == 408 || status >= 500) return http_error_class_t::transient_server;
    return http_error_class_t::permanent_client;
}
auto verify_create_2xx_id(std::string_view, std::string_view) -> bool { return true; }
auto verify_created_blob_response(std::string_view, const blob_create_verify_t&) -> bool { return true; }

auto google_rate_limiter_t::lease_t::release() noexcept -> void { m_limiter = nullptr; }
auto google_rate_limiter_t::instance() -> google_rate_limiter_t& {
    static google_rate_limiter_t singleton{};
    return singleton;
}
google_rate_limiter_t::google_rate_limiter_t() : m_config{} {}
google_rate_limiter_t::google_rate_limiter_t(config_t config) : m_config{ config } {}
auto google_rate_limiter_t::set_clock_for_test(std::function<std::chrono::steady_clock::time_point()>) -> void {}
auto google_rate_limiter_t::try_acquire(const std::string& p, const std::string& a) -> std::optional<lease_t> {
    return lease_t{ this, p, a };
}
auto google_rate_limiter_t::release_slot(const std::string&, const std::string&) noexcept -> void {}
auto google_rate_limiter_t::record_success(const std::string&, const std::string&, bool) -> void {}
auto google_rate_limiter_t::record_rate_limit(const std::string&, const std::string&, std::chrono::seconds, bool) -> void {}
auto google_rate_limiter_t::record_quota_exhausted(const std::string&, const std::string&, std::string_view) -> void {}
auto google_rate_limiter_t::record_auth_error(const std::string&) -> void {}
auto google_rate_limiter_t::health(const std::string&, const std::string&) const -> health_t { return {}; }
auto google_rate_limiter_t::project_window(const std::string&) const -> std::size_t { return m_config.proj_init; }
auto google_rate_limiter_t::account_window(const std::string&) const -> std::size_t { return m_config.sa_init; }
auto google_rate_limiter_t::inflight(const std::string&, const std::string&) const -> std::pair<std::size_t, std::size_t> { return {0, 0}; }

auto google_easy_t::get() -> google_easy_t& {
    thread_local google_easy_t easy{};
    std::unique_lock lock{ owner_mutex };
    thread_local_owners[&easy] = std::this_thread::get_id();
    return easy;
}
auto google_easy_t::default_api_host() -> std::string { return mock_host(); }
auto google_easy_t::set_api_host_for_test(std::string host) -> void {
    std::lock_guard lock{ host_mutex };
    host_override = std::move(host);
}
google_easy_t::google_easy_t() : curl_easy_t{} { host_set(mock_host()); }
google_easy_t::google_easy_t(curl_easy_t&& in) : curl_easy_t{std::move(in)} { host_set(mock_host()); }
auto google_easy_t::clear() -> void {
    {
        std::unique_lock lock{ owner_mutex };
        auto owner{ thread_local_owners.find(this) };
        if (owner != thread_local_owners.end() && owner->second != std::this_thread::get_id())
            throw std::runtime_error{ "Preparation reused another thread's HTTP handle." };
    }
    curl_easy_t::clear(); host_set(mock_host());
    m_create_verify.reset();
    m_verify_phase = create_verify_phase_t::none;
}
auto google_easy_t::set_create_verify(blob_create_verify_t verify) -> void { m_create_verify = std::move(verify); }
auto google_easy_t::estimated_quota_units() const -> std::uint64_t { return 50; }
auto google_easy_t::replay() -> bool { return curl_easy_t::replay(); }
auto google_easy_t::checkpoint() -> void { curl_easy_t::checkpoint(); }
auto google_easy_t::method() -> void { curl_easy_setopt(interface_get(), CURLOPT_VERBOSE, 0L); curl_easy_t::method(); }

auto google_easy_t::prepare() -> bool {
    if (m_account_context) header_set("X-Fixture-Account",std::static_pointer_cast<google_account_t>(m_account_context)->address());
    curl_easy_t::method(); return true;
}
auto google_easy_t::parse() -> void { curl_easy_t::parse(); }
auto google_easy_t::valid() -> bool { return curl_easy_t::valid(); }
auto google_easy_t::resume() -> void { curl_easy_t::resume(); }
auto google_easy_t::suspend_sync_pending() -> void { curl_easy_t::suspend_sync_pending(); }
auto google_easy_t::flush_confirmed() -> void {}
auto google_easy_t::queue_pending_confirm(std::string) -> void {}
auto google_easy_t::drain_pending_confirms() -> std::vector<std::string> { return {}; }
auto google_easy_t::restore_pending_confirms(std::vector<std::string>) -> void {}

auto google_easy_t::error_context() const -> std::string {
    auto context = curl_easy_t::error_context();
    if (m_account_context) context += " account="+std::static_pointer_cast<google_account_t>(m_account_context)->address();
    return context;
}
auto google_easy_t::failure_reason() const -> std::string { return curl_easy_t::failure_reason(); }
auto google_easy_t::error_class() const -> http_error_class_t { return curl_easy_t::error_class(); }
auto google_easy_t::acquire_dispatch_slot() -> bool { return true; }
auto google_easy_t::release_dispatch_slot(bool, bool) -> void {}
auto google_easy_t::pending_verification() const -> bool { return false; }
auto google_easy_t::record_rate_limit_feedback(bool) -> void {}
auto google_easy_t::reject_sent_token() const -> void {}
auto google_easy_t::authorization_rejected() const -> bool { return false; }
auto google_easy_t::rate_limit_identity() const -> std::pair<std::string, std::string> { return {}; }

auto google_easy_t::authentication_failure() const -> bool { return false; }

auto google_easy_t::manual_retry() -> void { resume(); }
