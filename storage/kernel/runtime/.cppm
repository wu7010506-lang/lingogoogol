module;
#include <nlohmann/json.hpp>
export module storage.kernel.runtime;
import std;
import storage.kernel.load;
import storage.google;
import storage.http;
import storage.state;
export {
    struct service_account_file_t
    {
        // Keep only the address and credential path in the account menu.
        std::string address, account_path;
    };
    auto storage_service_accounts(const std::filesystem::path& directory = "key")
        -> std::vector<service_account_file_t>;

    struct clear_checkpoint_check_t
    {
        bool exists{};
        bool valid{};
        bool user_cancelled{};
        bool accounts_match{};
        std::string clear_id;
        std::string error;
        nlohmann::json snapshot;
    };
    auto storage_inspect_clear_checkpoint(const std::string& storage_id,
                                        const std::set<std::string>& session_accounts)
        -> clear_checkpoint_check_t;

    class storage_runtime_t
    {
        std::atomic_bool* m_close;
        std::mutex m_clear_marker_mutex;
        std::mutex m_mutex;
        std::condition_variable m_clear_cv;
        std::map<std::string, std::shared_ptr<std::mutex>> m_space_locks;
        std::vector<std::shared_ptr<storage_session_t>> m_sessions;
        std::vector<std::weak_ptr<storage_session_t>> m_pending_sessions;
        std::vector<std::weak_ptr<storage_session_t>> m_retained_sessions;
        bool m_has_known_spaces{};
        std::map<std::string, std::pair<std::string, std::set<std::string>>> m_known_spaces;
        std::uint64_t m_next_open_token{1};
        std::map<std::uint64_t, std::set<std::string>> m_opening_accounts;
        std::map<std::string, std::size_t> m_active_clears;
        std::map<std::string, std::string> m_active_clear_ids;
        std::map<std::string, std::size_t> m_root_creating_accounts;
        std::map<std::string, std::shared_ptr<blob_queue_t>> m_queues;
        std::map<std::string, std::shared_ptr<blob_queue_t>> m_legacy_queues;
        std::map<std::string, std::shared_ptr<google_account_t>> m_accounts;

        auto space_mutex(const std::string& storage_id) -> std::shared_ptr<std::mutex>;
        auto prune_unused_resources_locked() -> void;
        auto scan_disk_clearing_accounts_locked(const std::string& current_space_id = {},
                                                const std::set<std::string>* current_accounts = nullptr,
                                                const std::string& exclude_digest = {},
                                                const std::vector<storage_space_t>* fallback_spaces = nullptr,
                                                std::error_code* scan_ec = nullptr) const
            -> std::set<std::string>;

      public:
        std::atomic_bool batch_request{true};
        std::atomic_size_t batch_size{100};
        explicit storage_runtime_t(std::atomic_bool* close);
        ~storage_runtime_t()
        {
            stop();
        }
        auto sync_spaces(const std::vector<storage_space_t>& spaces) -> void;
        auto prepare_clear_checkpoint(const std::string& storage_id,
                                      const std::set<std::string>& session_accounts,
                                      const std::optional<std::string>& expected_clear_id,
                                      std::string& clear_id_out,
                                      std::string& error_out,
                                      bool require_existing = false) -> bool;
        auto mark_clear_user_cancelled(const std::string& storage_id,
                                       const std::string& expected_clear_id,
                                       const std::set<std::string>& session_accounts,
                                       std::string& err_out) noexcept -> bool;
        auto open_space(const storage_settings_t& settings, const storage_space_t& space,
                        const std::shared_ptr<request_control_t>& control,
                        bool register_session = true,
                        std::chrono::steady_clock::time_point deadline = {}) -> std::shared_ptr<storage_session_t>;
        auto register_session(const std::shared_ptr<storage_session_t>& session) -> bool;
        auto discard_pending_session(const std::shared_ptr<storage_session_t>& session) -> void;
        auto invalidate_stale_root_sessions(const std::string& root_path) -> void;
        auto mark_clearing(const std::shared_ptr<storage_session_t>& session, bool active) -> void;
        auto clear(const std::shared_ptr<storage_session_t>& session,
                   const std::shared_ptr<request_control_t>& control, std::atomic_uint64_t& progress,
                   std::atomic_uint64_t& total, const std::string& expected_clear_id = {}) -> std::string;
        auto cleared(const std::shared_ptr<storage_session_t>& session, std::string root,
                     const std::string& expected_clear_id = {}) -> void;
        auto stop() -> void;
        auto sign_out(const std::string& storage_id) -> void;
        // Switching the browser retains these sessions and their background tasks.
        auto signed_in_sessions() -> std::vector<std::shared_ptr<storage_session_t>>;
        auto retry_accounts() -> void;
    };
}
