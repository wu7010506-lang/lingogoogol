export module storage.google.batch;

import std;

import external.curl;

import storage.http;
import storage.google.easy;
import storage.google.account;

export
{
    // What is known about a blob that already has the ID of a new one.
    enum class existing_blob_t
    {
        foreign,  // never touched
        same,     // holds the same data, perhaps compressed by another zstd version
        outdated  // an earlier version of the new one, which replaces it
    };
    using blob_compare_t = existing_blob_t (*)(std::string_view response, std::string_view request);

    // One request of a batch, encoded once on a preparation thread. With gzip the
    // section is deflated on its own and ends on a byte boundary, so any subset of
    // sections joins into one valid gzip body. Building and resending an envelope
    // therefore never touches the content again.
    struct google_batch_part_t
    {
        std::uint64_t id{};          // Content-ID, unique within this process
        http_request_t head;         // the request without its body
        std::shared_ptr<const std::string> wire;
        std::uint32_t crc{};         // of the section before deflate
        std::uint64_t size{};        // of the section before deflate
        std::uint64_t body_begin{}, body_size{}; // within the section before deflate
        bool deflated{};
        std::uint64_t units{};
        std::optional<blob_create_verify_t> verify;
        // Judges an existing blob whose bytes differ from the request.
        blob_compare_t compare{};

        auto body() const -> std::string;
        auto request() const -> http_request_t;
    };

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
        // Thread-safe: uses no transport handle.
        static auto part_make(http_request_t request, std::optional<blob_create_verify_t> verify = {},
                              blob_compare_t compare = nullptr)
            -> std::shared_ptr<const google_batch_part_t>;
        auto part_add(std::shared_ptr<const google_batch_part_t> part) -> std::uint64_t;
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
            std::shared_ptr<const google_batch_part_t> m_prepared{};
        };

        // What the current phase of a part asks for.
        static auto part_request(const part_t& part) -> http_request_t;
        auto body_generate() -> void;
        auto body_generate_prepared() -> bool;
        auto body_payload() -> std::string;
        auto body_refresh() -> void;
        auto configure_direct_request(const http_request_t& request) -> void;
        auto evaluate_replay_journal() -> bool;

        std::map<std::uint64_t, part_t> m_part{};
        std::string m_boundary{};
        std::uint64_t m_id_current{};
        std::string m_body{};
        // Wire sections of the current body when it consists of prepared parts.
        std::vector<std::shared_ptr<const std::string>> m_pieces{};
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
