export module storage.google.easy;

import std;
export import storage.http.curl.easy;

export
{
    enum class create_verify_phase_t
    {
        none,
        precheck_get,
        conflict_get,
        // Overwrites an earlier version of the blob. Only batches do this.
        replace
    };

    auto google_api_error_reason(std::string_view body) -> std::string;
    auto classify_google_http(long status, std::string_view reason, bool allow_missing = false)
        -> http_error_class_t;
    auto verify_create_2xx_id(std::string_view body, std::string_view expected_id) -> bool;
    auto verify_created_blob_response(std::string_view body, const blob_create_verify_t& expected) -> bool;

    struct google_rate_limiter_config_t
    {
        // Google runs a batch at about two writes per second. These windows start
        // below its published quota of 333 writes per second and project, and
        // shrink as soon as it reports a lower limit.
        std::size_t sa_init{ 16 };
        std::size_t sa_min{ 1 };
        std::size_t sa_max{ 32 };
        std::size_t proj_init{ 112 };
        std::size_t proj_min{ 2 };
        std::size_t proj_max{ 256 };
        std::chrono::milliseconds shrink_debounce{ 500 };
        // A refused account that is refused again as soon as its wait is over
        // waits twice as long the next time, up to this limit; one accepted
        // request starts it again at one second. Google asks clients to back off
        // exponentially. Trying again every second kept refused accounts refused:
        // on 2026-12-18 a third of all requests were refused for a while.
        std::chrono::milliseconds backoff_max{ 32000 };
        // Whether a limit on one account holds back every account of its project,
        // as it did before 2026-12-18. Only for measuring the difference.
        bool account_limit_holds_project{};
    };

    class google_rate_limiter_t
    {
    public:
        using config_t = google_rate_limiter_config_t;

        struct health_t
        {
            bool quota_exhausted{};
            bool auth_degraded{};
            bool in_cooldown{};
            std::chrono::milliseconds cooldown_remaining{};
            std::size_t window{};
            std::size_t inflight{};
            std::size_t refusals{};     // of the account, in a row
        };

        class lease_t
        {
            google_rate_limiter_t* m_limiter{};
            std::string m_project{};
            std::string m_account{};
            friend class google_rate_limiter_t;
            lease_t(google_rate_limiter_t* limiter, std::string project, std::string account)
                : m_limiter{ limiter }, m_project{ std::move(project) }, m_account{ std::move(account) }
            {}
        public:
            lease_t() = default;
            lease_t(const lease_t&) = delete;
            auto operator=(const lease_t&) -> lease_t& = delete;
            lease_t(lease_t&& other) noexcept
                : m_limiter{ std::exchange(other.m_limiter, nullptr) },
                  m_project{ std::move(other.m_project) },
                  m_account{ std::move(other.m_account) }
            {}
            auto operator=(lease_t&& other) noexcept -> lease_t&
            {
                if (this == &other) return *this;
                release();
                m_limiter = std::exchange(other.m_limiter, nullptr);
                m_project = std::move(other.m_project);
                m_account = std::move(other.m_account);
                return *this;
            }
            ~lease_t() { release(); }
            auto release() noexcept -> void;
        };

        static auto instance() -> google_rate_limiter_t&;
        google_rate_limiter_t();
        explicit google_rate_limiter_t(config_t config);

        auto set_clock_for_test(std::function<std::chrono::steady_clock::time_point()> clock_fn) -> void;
        // For measurements that compare settings: takes effect with the next request.
        auto configure(config_t config) -> void;
        auto try_acquire(const std::string& project, const std::string& account) -> std::optional<lease_t>;
        auto record_success(const std::string& project, const std::string& account,
                            bool clears_account_quota = false) -> void;
        auto record_rate_limit(const std::string& project, const std::string& account,
                               std::chrono::seconds retry_after, bool project_scoped = false) -> void;
        auto record_quota_exhausted(const std::string& project, const std::string& account,
                                    std::string_view reason) -> void;
        auto record_auth_error(const std::string& account) -> void;
        auto health(const std::string& project, const std::string& account) const -> health_t;
        auto project_window(const std::string& project) const -> std::size_t;
        auto account_window(const std::string& account) const -> std::size_t;
        auto inflight(const std::string& project, const std::string& account) const
            -> std::pair<std::size_t, std::size_t>;

    private:
        struct bucket_t
        {
            std::size_t window{};
            std::size_t inflight{};
            std::size_t success_streak{};
            std::size_t refusals{};
            std::chrono::steady_clock::time_point cooldown_until{};
            std::chrono::steady_clock::time_point last_shrink{};
            std::chrono::steady_clock::time_point quota_exhausted_until{};
            std::chrono::steady_clock::time_point auth_degraded_until{};
        };

        config_t m_config;
        mutable std::mutex m_mutex{};
        std::map<std::string, bucket_t> m_projects{};
        std::map<std::string, bucket_t> m_accounts{};
        std::function<std::chrono::steady_clock::time_point()> m_clock{};

        auto now_locked() const -> std::chrono::steady_clock::time_point;
        auto release_slot(const std::string& project, const std::string& account) noexcept -> void;
    };

    class google_easy_t: public curl_easy_t
    {
        std::string m_sent_token;
        unsigned m_auth_retries{};
        std::string m_api_reason;
        google_rate_limiter_t* m_rate_limiter{ &google_rate_limiter_t::instance() };
        std::optional<google_rate_limiter_t::lease_t> m_lease{};

        std::optional<blob_create_verify_t> m_create_verify{};
        create_verify_phase_t m_verify_phase{ create_verify_phase_t::none };
        bool m_verify_confirmed{};
        bool m_verify_permanent_fail{};
        bool m_verify_transitioned{};
        bool m_precheck_evaluated{};
        unsigned m_verify_404_attempts{};
        std::string m_saved_post_path;
        std::map<std::string, std::string> m_saved_post_query;
        std::map<std::string, std::string> m_saved_post_headers;
        std::string m_saved_post_body;
        std::vector<std::string> m_pending_confirm_ids{};

        auto configure_verify_get(const std::string& id) -> void;
        auto restore_original_post() -> void;
    public:
        // Distinct from curl_easy_t::get(), and local to the executing thread.
        static auto get() -> google_easy_t&;
        static auto default_api_host() -> std::string;
        static auto set_api_host_for_test(std::string host) -> void;

        google_easy_t();
        google_easy_t(curl_easy_t&& in);
        auto set_rate_limiter(google_rate_limiter_t* limiter) -> void { m_rate_limiter = limiter; }
        auto set_create_verify(blob_create_verify_t verify) -> void;
        auto create_verify() const -> const std::optional<blob_create_verify_t>& { return m_create_verify; }
        auto verify_phase() const -> create_verify_phase_t { return m_verify_phase; }
        virtual auto estimated_quota_units() const -> std::uint64_t;
        auto clear() -> void override;
        auto replay() -> bool override;
        auto checkpoint() -> void override;
        auto prepare() -> bool override;
        auto parse() -> void override;
        auto valid() -> bool override;
        auto error_context() const -> std::string override;
        auto failure_reason() const -> std::string override;
        auto error_class() const -> http_error_class_t override;
        auto acquire_dispatch_slot() -> bool override;
        auto release_dispatch_slot(bool succeeded, bool record_feedback = true) -> void override;
        auto pending_verification() const -> bool override;
        auto resume() -> void override;
        auto suspend_sync_pending() -> void override;
        auto flush_confirmed() -> void override;
        auto authentication_failure() const -> bool override;
        auto manual_retry() -> void override;
    protected:
        // Batch requests can carry a 401/403 authError inside an otherwise successful response.
        virtual auto authorization_rejected() const -> bool;
        virtual auto error_reason() const -> std::string { return m_api_reason; }
        virtual auto record_rate_limit_feedback(bool succeeded) -> void;
        auto auth_retries_reset() -> void { m_auth_retries = 0; }
        auto auth_retries() const -> unsigned { return m_auth_retries; }
        auto auth_retries_set(unsigned value) -> void { m_auth_retries = value; }
        auto auth_retries_increment() -> unsigned { return m_auth_retries++; }
        auto queue_pending_confirm(std::string id) -> void;
        auto drain_pending_confirms() -> std::vector<std::string>;
        auto restore_pending_confirms(std::vector<std::string> ids) -> void;
        auto reject_sent_token() const -> void;
        auto api_reason_set(std::string reason) -> void { m_api_reason = std::move(reason); }
        auto rate_limiter() const -> google_rate_limiter_t* { return m_rate_limiter; }
        auto rate_limit_identity() const -> std::pair<std::string, std::string>;
    private:
        auto method() -> void override;
    };
}
