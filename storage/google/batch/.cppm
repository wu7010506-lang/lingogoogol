export module storage.google.batch;

import std;

import external.curl;

import storage.http;
import storage.google.easy;
import storage.google.account;

export
{
    class google_batch_t: public google_easy_t
    {
    public:
        // Importers need the definition when sizing their bounded request windows.
        constexpr static auto part_count_max() -> std::uint64_t { return 100; }
        static auto gzip_available() -> bool;
        // Snapshotted by method_post(); existing attempts keep their encoding.
        static auto gzip_enabled_set(bool enabled) -> void;

        google_batch_t();
        google_batch_t(curl_easy_t&& easy);
        
        auto size() const -> std::uint64_t;
        auto clear() -> void override;
        
        auto path_set(std::string path) -> void;
        auto boundary_get() const -> std::string;
        auto boundary_set(std::string boundary) -> void;

        auto part_count() -> std::uint64_t;
        auto request_add() -> std::uint64_t;
        auto request_add_handle() -> http_request_t&;
        auto request_get(std::uint64_t id) -> http_request_t&;
        auto response_get(std::uint64_t id) -> http_response_t&;
        auto set_part_create_verify(std::uint64_t id, blob_create_verify_t verify) -> void;
        auto copy_part_from(const google_batch_t& source, std::uint64_t source_id) -> std::uint64_t;
        // Opt in per part: replayed DELETEs can legitimately return 404. A
        // caller accepting missing GETs must still inspect their status.
        auto response_allow_missing(std::uint64_t id) -> void;
        auto method_post() -> void;
        // Retain the indexed response API while sending one ordinary HTTP request.
        auto method_single() -> void;

        auto estimated_quota_units() const -> std::uint64_t override;
        auto run_clear_if_full() -> void;
        auto replay() -> bool override;
        auto checkpoint() -> void override;
        auto parse() -> void override;
        virtual auto valid() -> bool override;
        auto error_context() const -> std::string override;
        auto failure_reason() const -> std::string override;
        auto error_class() const -> http_error_class_t override;
        auto retry_after() const -> std::optional<std::chrono::seconds> override;
        auto pending_verification() const -> bool override;
        virtual auto resume() -> void override;
        auto suspend_sync_pending() -> void override;
        auto saved_response() -> std::string override;
        auto restore_response(std::string_view value) -> void override;
    protected:
        auto authorization_rejected() const -> bool override;
        auto error_reason() const -> std::string override { return m_batch_error_reason; }
        auto record_rate_limit_feedback(bool succeeded) -> void override;
        auto request_body() const -> const std::string& override;
    private:
        struct part_t
        {
            http_request_t m_request{};
            http_response_t m_response{};
            bool m_valid{ false };
            bool m_allow_missing{};
            std::optional<blob_create_verify_t> m_create_verify{};
            create_verify_phase_t m_verify_phase{ create_verify_phase_t::none };
            bool m_verify_permanent_fail{};
            unsigned m_verify_404_attempts{};
        };

        auto body_generate() -> void;
        auto body_payload() -> std::string;
        auto configure_direct_request(const http_request_t& request) -> void;
        auto evaluate_replay_journal() -> bool;

        std::map<std::uint64_t, part_t> m_part{};
        std::string m_boundary{};
        std::uint64_t m_id_current{};
        std::string m_body{};
        bool m_auth_rejected{};
        bool m_direct{};
        bool m_gzip{};
        std::string m_failure;
        http_error_class_t m_batch_error_class{ http_error_class_t::ok };
        std::string m_batch_error_reason{};
        std::optional<std::chrono::seconds> m_batch_retry_after{};
        bool m_had_rate_limit{};
        bool m_had_project_rate_limit{};
        bool m_had_project_quota_exhausted{};
        bool m_had_account_quota_exhausted{};
        std::string m_account_quota_reason{};
        bool m_had_auth_error{};
        bool m_had_write_success{};
        bool m_had_verify_transition{};
        bool m_precheck_evaluated{};
        std::uint64_t m_last_attempt_units{};
        //The number of parts generated in `m_body` in the last call to `body_generate`.
        std::uint64_t m_count{};
    };
}
