export module storage.google.drive.blob_queue;

import std;

import storage.google.account;
import storage.http.curl.worker;
import storage.state;

export {
    enum class blob_queue_mode_t
    {
        generated,
        legacy
    };

    class blob_queue_t
    {
      private:
        std::deque<std::string> m_id{};
        std::unordered_map<std::string, std::size_t> m_id_counts{};
        mutable std::mutex m_mutex{};
        std::mutex m_stop_mutex;
        std::exception_ptr m_error{};
        std::thread m_thread{};
        std::condition_variable m_condition_variable{};
        std::filesystem::path m_path{};
        std::uint64_t m_file_size{2};
        bool m_needs_recovery{};
        // Generated IDs cost nothing to replace. This queue takes the whole saved
        // reserve out of the file when it loads and puts back what is left when it
        // stops, so handing out IDs needs no disk write and can never repeat one
        // after a crash. Pre-created legacy blobs keep their durable bookkeeping.
        bool m_reserve_returned{};
        google_account_t* m_account{};
        const std::atomic_bool* m_close{};
        blob_queue_mode_t m_mode{ blob_queue_mode_t::generated };
        std::atomic_bool m_stopped{false};
        // Cumulative logical creates/refills scheduled by this queue.
        std::atomic_uint64_t m_planned_creations{};
        std::atomic_uint64_t m_planned_refills{};
        bool m_clearing{false};
        bool m_cleared{false};
        bool m_thread_exited{false};
        std::size_t m_demand_target{0};
        std::uint64_t m_wake_seq{0};
        std::deque<std::chrono::steady_clock::time_point> m_cycle_time{};

        std::unique_ptr<curl_multi_worker_t> m_worker{std::make_unique<curl_multi_worker_t>()};
        std::shared_ptr<request_control_t> m_control{std::make_shared<request_control_t>()};
        auto recover_locked() -> void;
        auto reserve_return() noexcept -> void;
        auto write_tail_locked(std::uint64_t offset, const std::string& tail) -> void;
        auto append_locked(const std::vector<std::string>& ids) -> void;
        auto trim_locked(std::size_t count) -> void;
        auto refill_legacy_sync(std::size_t count, const std::atomic_bool* cancelled,
                                const std::shared_ptr<request_control_t>& task_control = nullptr)
            -> std::vector<std::string>;
        auto start_worker_locked() -> void;
        auto process() -> void;

      public:
        blob_queue_t(std::filesystem::path path, google_account_t* account, const std::atomic_bool* close,
                     blob_queue_mode_t mode = blob_queue_mode_t::generated, bool start_worker = true);
        ~blob_queue_t();
        auto start() noexcept -> void;
        auto stop() -> void;
        auto is_stopped() const noexcept -> bool
        {
            return m_stopped.load(std::memory_order_acquire);
        }
        auto check_error() const -> void;
        auto retry() -> void;
        auto mode() const -> blob_queue_mode_t { return m_mode; }
        auto control() -> std::shared_ptr<request_control_t>
        {
            return m_control;
        };

        auto get() -> std::string;
        auto get(std::uint64_t count, const std::atomic_bool* cancelled = nullptr,
                 const std::shared_ptr<request_control_t>& task_control = nullptr)
            -> std::vector<std::string>;
        auto count() -> std::uint64_t;
        auto planned_creations() const -> std::uint64_t
        {
            return m_planned_creations.load(std::memory_order_relaxed);
        };
        auto planned_refills() const -> std::uint64_t
        {
            return m_planned_refills.load(std::memory_order_relaxed);
        };
        auto cycle_rate() const -> std::uint64_t;

        auto clear_begin() -> void;
        auto clear_end() -> void;
    };
}
