export module storage.google.account;

import std;
import storage.state;
import storage.google.oauth;

export
{
    class google_account_t
    {
        struct implementation_t;
        std::unique_ptr<implementation_t> m_impl;
    public:
        static auto default_set(google_account_t account) -> void;
        static auto default_get() -> google_account_t&;
        static auto default_shared() -> std::shared_ptr<google_account_t>;
        static auto default_shared_set(std::shared_ptr<google_account_t> account) -> void;
        // Shared refreshes serve multiple tasks/accounts and use the current
        // application setting, independently of any single task's pause state.
        static auto token_retry_limit_set(int limit) -> void;
        static auto clock_now() -> std::chrono::steady_clock::time_point;
        static auto set_test_clock(std::function<std::chrono::steady_clock::time_point()> clock_fn) -> void;
        static auto set_token_endpoint_for_test(std::string url) -> void;

        google_account_t();
        google_account_t(std::string address, std::string_view key);
        ~google_account_t();
        google_account_t(google_account_t&& in) noexcept;
        auto operator=(google_account_t&& in) noexcept -> google_account_t&;
        // Configure before starting requests; replacing an account stops its old worker.
        auto init(std::string address, std::string_view key) -> void;

        auto init_oauth(std::shared_ptr<google_oauth_user_t> user) -> void;
        // Re-login for the same identity also updates existing queue requests.
        auto update_oauth(std::shared_ptr<google_oauth_user_t> user) -> void;
        // Newly provisioned service account keys may return 400 invalid_grant briefly
        // while IAM propagates across regions. Allow bounded retries within window.
        auto set_new_key_grace(std::chrono::steady_clock::time_point created_at,
                               std::chrono::seconds window = std::chrono::seconds{ 90 }) -> void;

        // Poll cached credentials. Starts a shared background refresh when needed;
        // nullopt means callers should keep pumping their event/transfer loop.
        auto try_token() -> std::optional<std::string>;
        // Compatibility helper for synchronous callers; never used to prepare GUI requests.
        auto get_token() -> std::string;
        auto get_token(const std::shared_ptr<request_control_t>& control,
                       std::chrono::steady_clock::time_point deadline = {}) -> std::string;
        // A late 401 for an old token must not invalidate a newer cached token.
        auto reject_token(std::string_view rejected) -> void;
        // Wake network waits and make credential waiters fail before joining tasks.
        auto stop() -> void;
        auto retry() -> void;
        auto address() const -> std::string;
        auto appdata() const -> bool;
        auto set_appdata_for_test(bool enabled) -> void;
    };
}
