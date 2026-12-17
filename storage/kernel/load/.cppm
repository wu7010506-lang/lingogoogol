module;

#include <nlohmann/json.hpp>

export module storage.kernel.load;

import std;

import external.curl;

import lgo.GUI;

import storage.http;
import storage.google;

//Structure of a file blob's name:
//{
//  "name": the name of the file (str),
//  "size": the size of the file (int),
//  "parent": the directory id this file belongs to (str),
//  "next": the id of next file blob of the same file (str),
//  "parent_account": owner of parent folder main blob,
//  "next_account": owner of next file page,
//  "account": one owner for all chunk IDs in this page
//}

//Structure of a file blob's description:
//[
//  up to 100 ids of the file's chunk blobs (str)
//]

//Structure of a file chunk blob's name:
//{
//  "parent": the file main blob id this chunk belongs to (str),
//  "parent_account": owner of parent file main blob,
//  "account": one owner for all content IDs in this chunk (str),
//             or one for every ten of them ([str])
//}

//Structure of a chunk blob's description:
//[
//  up to 100 ids of the chunk's file content blobs (str)
//]

//Structure of a file content blob's name:
//{
//  "parent": the chunk blob id this content belongs to (str),
//  "parent_account": owner of parent chunk,
//  "c": "zstd" (absent = raw), "r": uncompressed byte length,
//  "e": "62" (absent = the text is Base64URL), "t": end of the text if it exceeds the description
//}

//A file content blob's description contains the text of a fixed raw slice, optionally compressed.

//Structure of a folder blob's name:
//{
//  "name": the name of the folder (str),
//  "parent": the directory id this file belongs to (str),
//  "next": the id of next folder blob of the same folder (str),
//  "parent_account": owner of parent folder main blob,
//  "next_account": owner of next folder page
//}

//Structure of a folder blob's description:
//[
//  up to 100
//  {
//      "id": the id of the entity blob (str),
//      "account": owner of that entity main blob (str),
//      "type": "file" or "folder" (str),
//      "name": the name of the entity (str),
//      "size": size of the file. This field is only present in the links to files, not folders. (int)
//  }
//]

export
{
    struct download_io_error_t : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };

    constexpr std::size_t transfer_slot_count{64};
    constexpr std::uint64_t download_prefetch_window{4};
    // So many consecutive contents of a chunk have the same owner, and share a request.
    constexpr std::size_t account_contents{ 10 };
    constexpr std::uint64_t drive_write_quota_units{ 50 };
    constexpr std::uint64_t drive_read_quota_units{ 5 };

    enum class upload_write_mode_t
    {
        legacy_patch,
        generated_post
    };

    struct load_state_t;
    struct load_task_t;
    struct upload_task_t;
    struct upload_entity_t;
    struct upload_file_t;
    struct upload_chunk_t;
    struct upload_folder_t;
    struct download_task_t;
    struct download_file_t;
    struct download_chunk_t;
    struct directory_task_t;

    // `account` is the field in the name of the chunk.
    auto content_owner(const nlohmann::json& account, std::size_t index) -> std::string;

    // Sorted, disjoint, half-open index ranges. Work finishes almost in order, so
    // a few of them describe any number of finished pieces.
    using index_ranges_t = std::vector<std::pair<std::uint64_t, std::uint64_t>>;
    auto ranges_contain(const index_ranges_t& ranges, std::uint64_t value) -> bool;
    auto ranges_contain(const index_ranges_t& ranges, std::uint64_t first, std::uint64_t last) -> bool;
    auto ranges_count(const index_ranges_t& ranges) -> std::uint64_t;
    auto ranges_add(index_ranges_t& ranges, std::uint64_t value) -> void;

    // The project that a service account belongs to. Google limits both.
    auto account_project(const std::string& address) -> std::string;

    // Requests in flight, in total and by service account. Both engines share one
    // pool of request slots; what an account may use at once is up to the limiter.
    class request_lanes_t : public std::enable_shared_from_this<request_lanes_t>
    {
        mutable std::mutex m_mutex;
        std::size_t m_slots{transfer_slot_count}, m_used{};
        std::map<std::string, std::size_t> m_accounts, m_projects;
      public:
        // Follows one request. The slot is returned while the request is parked,
        // and when its callback is destroyed for any reason.
        class lane_t
        {
            std::shared_ptr<request_lanes_t> m_pool;
            std::string m_account, m_project;
            bool m_held{};
          public:
            lane_t(std::shared_ptr<request_lanes_t> pool, std::string account);
            lane_t(const lane_t&) = delete;
            ~lane_t();
            auto hold(bool value) -> void;
        };

        auto slots_set(std::size_t count) -> void;
        auto slots() const -> std::size_t;
        // Never zero: the caller has an idle handle.
        auto idle() const -> std::size_t;
        // Requests of this account, or nothing while it must not start another one.
        auto used(const std::string& account) const -> std::optional<std::size_t>;
        auto take(std::string account) -> std::shared_ptr<lane_t>;
    };

    // The requests of one task that Google has not answered yet.
    //
    // Now and then it leaves a single one unanswered for 10 seconds and longer, while it
    // answers others of the same account at once. Nobody notices as long as there is more
    // to do, but the end of a task would have to wait. The request is therefore sent again,
    // and whichever answer arrives first counts: writing the same blob twice does no harm.
    template <typename object_t>
    class flights_t
    {
        using clock_type = std::chrono::steady_clock;
      public:
        struct flight_t
        {
            std::string address;  // account
            std::vector<object_t> objects;
            clock_type::time_point begin{clock_type::now()}, since{begin};
            std::atomic_bool done{};  // also cancels the request that was slower
        };
      private:
        std::vector<std::shared_ptr<flight_t>> m_flights;
        double m_typical{1};  // seconds until there is an answer
      public:
        auto add(std::string address, std::vector<object_t> objects) -> std::shared_ptr<flight_t>
        {
            m_flights.push_back(std::make_shared<flight_t>(std::move(address), std::move(objects)));
            return m_flights.back();
        }
        // Returns whether this is the first answer.
        auto finish(const std::shared_ptr<flight_t>& flight) -> bool
        {
            if (flight->done.exchange(true)) return false;
            std::erase(m_flights, flight);
            m_typical += (std::chrono::duration<double>{clock_type::now() - flight->begin}.count() - m_typical) / 16;
            return true;
        }
        // One that takes much longer than the others, for an account that may start a request.
        auto overdue(const request_lanes_t& lanes) -> std::shared_ptr<flight_t>
        {
            const auto now = clock_type::now();
            const std::chrono::duration<double> limit{0.5 + 1.5 * m_typical};
            for (const auto& flight : m_flights)
                if (now - flight->since > limit && lanes.used(flight->address))
                {
                    flight->since = now;
                    return flight;
                }
            return nullptr;
        }
        // After a pause all of them have been sent again.
        auto restart() -> void
        {
            for (const auto& flight : m_flights) flight->since = clock_type::now();
        }
    };

    class payload_budget_t : public std::enable_shared_from_this<payload_budget_t>
    {
        std::size_t m_capacity{ 64ULL * 1024 * 1024 };
        std::size_t m_used{};
        std::size_t m_peak{};
        mutable std::mutex m_mutex{};
        std::condition_variable m_cv{};
        auto release_bytes(std::size_t bytes) noexcept -> void;
      public:
        class lease_t
        {
            payload_budget_t* m_raw{};
            std::shared_ptr<payload_budget_t> m_keepalive{};
            std::size_t m_bytes{};
            friend class payload_budget_t;
            lease_t(payload_budget_t* raw, std::shared_ptr<payload_budget_t> keepalive, std::size_t bytes) noexcept;
          public:
            lease_t() = default;
            lease_t(const lease_t&) = delete;
            auto operator=(const lease_t&) -> lease_t& = delete;
            lease_t(lease_t&& other) noexcept;
            auto operator=(lease_t&& other) noexcept -> lease_t&;
            ~lease_t();
            explicit operator bool() const noexcept { return m_raw != nullptr; }
            auto bytes() const noexcept -> std::size_t { return m_bytes; }
            auto release() noexcept -> void;
        };

        explicit payload_budget_t(std::size_t capacity_bytes = 128ULL * 1024 * 1024);
        auto try_acquire(std::size_t bytes) -> std::optional<lease_t>;
        auto try_acquire_reserved(std::size_t bytes, bool allow_head_reserve) -> std::optional<lease_t>;
        auto acquire(std::size_t bytes, const std::atomic_bool* cancel = nullptr,
                     std::stop_token stop = {}, const std::atomic_bool* paused = nullptr,
                     const std::atomic_bool* failed_paused = nullptr) -> std::optional<lease_t>;
        auto notify_all() noexcept -> void;
        auto used() const -> std::size_t;
        auto peak() const -> std::size_t;
        auto capacity() const -> std::size_t;
    };

    struct upload_prefetch_job_t
    {
        std::string chunk_id;
        std::string path_local;
        std::uint64_t offset{};
        std::uint64_t batch_size{};
        std::vector<std::string> content_ids;
        std::string chunk_owner;
        bool content_zstd{};
        std::shared_ptr<request_control_t> control;
    };

    struct prepared_upload_chunk_t
    {
        std::vector<blob_str_opt_t> blobs;
        payload_budget_t::lease_t lease;
        std::string error;
    };

    class upload_prefetch_pool_t
    {
        struct implementation_t;
        std::unique_ptr<implementation_t> m_impl;
      public:
        explicit upload_prefetch_pool_t(std::shared_ptr<payload_budget_t> budget, std::size_t worker_count = 4);
        ~upload_prefetch_pool_t();
        auto submit(upload_prefetch_job_t job) -> bool;
        auto is_ready(const std::string& chunk_id) const -> bool;
        auto has_job(const std::string& chunk_id) const -> bool;
        auto try_take(const std::string& chunk_id) -> std::optional<prepared_upload_chunk_t>;
        auto cancel_owner(const std::shared_ptr<request_control_t>& control) -> void;
        auto in_flight_or_ready_count() const -> std::size_t;
    };

    struct download_write_event_t
    {
        std::size_t file_index{};
        std::uint64_t generation{1};
        std::uint64_t next_filesystem_progress{};
        std::uint64_t bytes_written{};
        std::uint64_t total_written{};
        std::string prefix_sha256;
        std::string error;
        bool is_io_error{};
    };

    class download_writer_t
    {
        struct implementation_t;
        std::unique_ptr<implementation_t> m_impl;
      public:
        explicit download_writer_t(std::shared_ptr<payload_budget_t> budget = nullptr);
        ~download_writer_t();
        auto enqueue_chunk(std::size_t file_index, std::uint64_t generation, std::size_t chunk_index,
                           std::string path_local, std::uint64_t base_written,
                           std::string expected_prefix_sha256, std::uint64_t base_filesystem_progress,
                           bool flush_on_write, std::vector<std::string> raw_part_bodies,
                           payload_budget_t::lease_t lease = {}) -> void;
        auto enqueue_decoded_chunk(std::size_t file_index, std::uint64_t generation, std::size_t chunk_index,
                                   std::string path_local, std::uint64_t base_written,
                                   std::string expected_prefix_sha256, std::uint64_t base_filesystem_progress,
                                   bool flush_on_write, std::vector<std::string> decoded_parts,
                                   payload_budget_t::lease_t lease = {}) -> void;
        auto reset_file(std::size_t file_index, std::uint64_t new_generation,
                        std::uint64_t base_written, std::string expected_prefix_sha256,
                        std::uint64_t base_filesystem_progress) -> void;
        auto poll_events() -> std::vector<download_write_event_t>;
        auto close_file(std::size_t file_index) -> void;
        auto close_file_async(std::size_t file_index) -> void;
        auto close_all_handles() -> void;
        auto close_all_handles_async() -> void;
        auto wait_idle() -> void;
        auto has_pending_work() const -> bool;
    };

    // Uploads every task that uses pre-generated blob IDs. A planner per task
    // reserves IDs in bulk, shared builders read and encode, and the GUI thread only
    // hands finished requests to idle slots. Every blob of a file can be created in
    // any order, because the tree becomes visible when its root is linked last.
    struct upload_engine_state_t;
    struct upload_run_t;
    class upload_engine_t
    {
        std::shared_ptr<upload_engine_state_t> m_state;
      public:
        explicit upload_engine_t(std::shared_ptr<request_lanes_t> lanes);
        ~upload_engine_t();
        static auto handles(const upload_task_t& task) -> bool;
        // Returns whether `easy` was consumed by a new request.
        auto begin(load_state_t& state, curl_multi_worker_t& multi, curl_easy_t& easy, upload_task_t& task) -> bool;
        // Release the memory and the share of the window that a stopped task holds.
        auto suspend(const std::shared_ptr<request_control_t>& control) -> void;
        auto cancel(const std::shared_ptr<request_control_t>& control) -> void;
    };
    // Waits for the planner, which reads the entities of the task.
    auto upload_run_stop(upload_task_t& task) noexcept -> void;
    auto upload_run_busy(const upload_task_t& task) -> bool;
    // Hand finished work to the journal without waiting for the disk.
    auto upload_run_checkpoint(upload_task_t& task) -> void;

    // Downloads every task started by this version. Folder, file and chunk indexes
    // are read in parallel, and workers write each content to its place in the file
    // as soon as it arrives.
    struct download_engine_state_t;
    struct download_run_t;
    class download_engine_t
    {
        std::shared_ptr<download_engine_state_t> m_state;
      public:
        explicit download_engine_t(std::shared_ptr<request_lanes_t> lanes);
        ~download_engine_t();
        // Returns whether `easy` was consumed by a new request.
        auto begin(load_state_t& state, curl_multi_worker_t& multi, curl_easy_t& easy, download_task_t& task) -> bool;
        // Close the files of a stopped task.
        auto suspend(const std::shared_ptr<request_control_t>& control) -> void;
        // Also delete its unfinished files when nothing will continue them.
        auto cancel(const std::shared_ptr<request_control_t>& control, bool discard) -> void;
    };
    auto download_run_stop(download_task_t& task) noexcept -> void;
    // Workers may still write to files of this task.
    auto download_run_busy(const download_task_t& task) -> bool;
    auto download_run_poll(download_task_t& task) -> void;
    // Remove what a task that never ran in this session left on the disk.
    auto download_discard_saved(task_journal_t& journal) -> void;

    struct download_dest_registry_t
    {
        mutable std::mutex mutex{};
        std::map<std::string, std::weak_ptr<load_task_t>> entries{};
    };

    struct storage_session_t {
        std::shared_ptr<google_account_t> account;
        std::shared_ptr<google_oauth_user_t> oauth;
        std::shared_ptr<blob_queue_t> queue;
        std::string account_path;
        std::string address;
        // Space ID; address is the display name shown in the browser.
        std::string storage_id;
        std::string root_path;
        std::string root;
        std::atomic_bool clearing{false};
        // A space owns identities, while queues remain shared per service account.
        std::string root_account;
        std::map<std::string,std::shared_ptr<google_account_t>> accounts;
        mutable std::mutex queue_mutex;
        std::map<std::string,std::shared_ptr<blob_queue_t>> queues;
        std::map<std::string,std::shared_ptr<blob_queue_t>> legacy_queues;
        mutable std::mutex routing_mutex;
        std::map<std::string,std::string> owners, kinds;
        std::map<std::string,std::uint64_t> project_units, account_units;
        auto queue_for(const std::string& addr, bool use_generated) const -> std::shared_ptr<blob_queue_t>
        {
            std::lock_guard lock{queue_mutex};
            const auto& pool_map = (!use_generated && !legacy_queues.empty()) ? legacy_queues : queues;
            const auto it = pool_map.find(addr);
            return it == pool_map.end() ? nullptr : it->second;
        }
        auto primary_queue() const -> std::shared_ptr<blob_queue_t>
        {
            std::lock_guard lock{queue_mutex};
            return queue;
        }
        auto snapshot_queues(std::vector<std::shared_ptr<blob_queue_t>>& gen_out,
                             std::vector<std::shared_ptr<blob_queue_t>>& leg_out) const -> void
        {
            std::lock_guard lock{queue_mutex};
            gen_out.clear();
            gen_out.reserve(queues.size());
            for (const auto& [addr, q] : queues) gen_out.push_back(q);
            leg_out.clear();
            leg_out.reserve(legacy_queues.size());
            for (const auto& [addr, q] : legacy_queues) leg_out.push_back(q);
        }
        auto remember(const std::string& id, const std::string& owner, std::string kind = {}) -> void;
        auto owner(const std::string& id) const -> std::string;
        auto find_owner(const std::string& id) const -> std::optional<std::string>;
        auto kind(const std::string& id) const -> std::string;
        auto bind(curl_easy_t& request, const std::string& id) const -> void;
        auto observe(const std::string& id, const nlohmann::json& name,
                     const nlohmann::json& content = nullptr) -> void;
        auto choose(std::uint64_t units, const google_rate_limiter_t* limiter = nullptr) -> std::string;
        // One account per entry, balanced as if choose() had been called for each.
        auto choose_many(std::span<const std::uint64_t> units, const google_rate_limiter_t* limiter = nullptr)
            -> std::vector<std::string>;
        auto routing() const -> nlohmann::json;
        auto restore_routing(const nlohmann::json& saved) -> void;
        auto forget(const std::vector<std::string>& ids) -> void;
    };

    struct load_state_t
    {
        std::shared_ptr<storage_session_t> m_session;
        storage_settings_t m_settings;
        // The GUI publishes the logical dispatch window; background directory
        // coordinators must not read mutable settings across threads.
        std::atomic_size_t m_directory_request_window{transfer_slot_count*100};
        // Requests that may run at once; published with the window above.
        std::atomic_size_t m_request_slots{transfer_slot_count};
        std::function<void(std::string, std::function<void(bool)>)> m_confirm;
        std::function<void()> m_settings_page;
        std::function<void()> m_clear_page;
        std::list<std::shared_ptr<load_task_t>> m_task_list{};
        std::weak_ptr<load_task_t> m_next_transfer;
        // Terminal rows stay visible until acknowledged. Owners also outlive
        // cancelled requests and asynchronous preparation/publication.
        std::list<std::shared_ptr<load_task_t>> m_finished_tasks{};
        std::map<CURL*, std::function<void(std::unique_ptr<curl_easy_t>&)>> m_end{};
        struct end_lease_t
        {
            payload_budget_t::lease_t lease;
            std::shared_ptr<request_control_t> control;
            std::size_t lease_bytes{};
            std::function<void()> on_pause_release{};
            std::function<bool()> on_unpark_acquire{};
        };
        std::map<CURL*, end_lease_t> m_end_leases{};
        struct parked_request_t
        {
            std::unique_ptr<curl_easy_t> request;
            std::function<void(std::unique_ptr<curl_easy_t>&)> complete;
            std::size_t lease_bytes{};
            std::function<void()> release_lease{};
            std::function<bool()> acquire_lease{};
        };
        // Logical requests and callbacks remain; no curl handles or pool slots.
        std::deque<parked_request_t> m_parked;
        struct pending_part_t
        {
            std::shared_ptr<request_control_t> control;
            std::function<void(curl_multi_worker_t&, curl_easy_t&&)> submit;
            std::function<void()> release_lease{};
            std::function<bool()> acquire_lease{};
        };
        std::deque<pending_part_t> m_pending_parts;
        std::shared_ptr<lgo::divy_soft_t> m_progress_column{};
        //Serialize read/modify/write publication to existing folders to avoid lost entries.
        std::shared_future<void> m_upload_linked{};
        //Invoked on the GUI thread after publication succeeds.
        std::function<void(const std::string&)> m_on_upload_linked{};
        std::function<void(const directory_task_t&)> m_on_directory_changed;
        // Budget outlives prefetch pool so lease cleanup stays valid during teardown.
        std::shared_ptr<payload_budget_t> m_payload_budget{ std::make_shared<payload_budget_t>() };
        std::shared_ptr<upload_prefetch_pool_t> m_upload_prefetch{ std::make_shared<upload_prefetch_pool_t>(m_payload_budget, 4) };
        std::shared_ptr<request_lanes_t> m_lanes{ std::make_shared<request_lanes_t>() };
        std::shared_ptr<upload_engine_t> m_upload_engine{ std::make_shared<upload_engine_t>(m_lanes) };
        std::shared_ptr<download_engine_t> m_download_engine{ std::make_shared<download_engine_t>(m_lanes) };
        std::shared_ptr<download_dest_registry_t> m_dest_registry{ std::make_shared<download_dest_registry_t>() };
        std::atomic_uint64_t m_upload_raw_bytes{};
        std::atomic_uint64_t m_download_raw_bytes{};
    };
    
    enum class task_result_t { active, cancelling, completed, cancelled, failed, signed_out };

    using progress_button_t = lgo::button_text_t<lgo::text_line_std_t>;

    struct load_task_t
    {
        virtual ~load_task_t() = default;

        std::shared_ptr<storage_session_t> m_session;
        std::shared_ptr<request_control_t> m_control{ std::make_shared<request_control_t>() };
        std::shared_ptr<task_journal_t> m_journal;
        // Stable operation and target name; never includes a preparation phase.
        std::string m_label;
        // GUI-thread snapshot: pause must retain the current progress/phase,
        // rather than replacing it with the original preparation label.
        std::string m_paused_text;
        std::uint64_t m_saved_progress{};
        task_result_t m_result{task_result_t::active};
        bool m_dismissed{};
        bool m_row_removed{};
        bool m_preparation_failed{};
        bool m_prep_queued{};
        bool m_has_row{};
        std::function<void()> m_retry_prepare;
        // Why the task waits for the user, unless the network is the reason.
        std::string m_error;
        auto pause(bool value) -> void
        {
            const bool changed{value != m_control->user_paused.load()};
            if (value && changed && m_progress_text)
                m_paused_text = m_progress_text->get_text();
            // Persist first: restarting the application must not restart a task
            // that the user explicitly paused.
            if (m_journal)
            {
                if (value && changed)
                    m_journal->set("paused_text", m_paused_text);
                m_journal->set("user_paused", value);
                if (value) m_journal->flush();
            }
            m_control->pause(value);
            on_pause_state(value);
            if (value && m_state && m_state->m_upload_prefetch)
                m_state->m_upload_prefetch->cancel_owner(m_control);
            if (changed && m_progress_text && !m_control->paused && !m_control->cancelled)
                m_progress_text->set_text(value ? "已暫停：" + m_paused_text : m_paused_text, false);
        }
        virtual auto on_pause_state(bool) -> void {}
        std::shared_ptr<lgo::progress_bar_t> m_progress_bar;
        std::shared_ptr<progress_button_t> m_confirm_button;
        std::shared_ptr<progress_button_t> m_pause_button;
        std::shared_ptr<progress_button_t> m_resume_button;
        std::shared_ptr<progress_button_t> m_retry_button;
        std::shared_ptr<progress_button_t> m_cancel_button;
        std::shared_ptr<progress_button_t> m_skip_button;
        std::shared_ptr<lgo::std_liney_t> m_action_separator;
        load_state_t* m_state{};
        std::list<std::shared_ptr<load_task_t>>::iterator m_self_i{};
        std::string m_type{};
        std::uint64_t m_progress_div{};
        std::shared_ptr<lgo::text_line_scroll_std_t> m_progress_text{};
    };
    
    struct upload_entity_t
    {
        virtual ~upload_entity_t() = default;

        upload_task_t* m_task{};
        upload_folder_t* m_parent{};
        std::string m_type{};
        std::string m_name{};
        std::string m_path_local{};
        std::size_t m_self_i{};
    };

    struct upload_chunk_t
    {
        //The upload file that this chunk belongs to.
        upload_file_t* m_file{};
        std::string m_id{};
        std::vector<std::string> m_content_id{};
        std::uint64_t m_size{};
        bool m_transfer_end{ false };
        bool m_load_end{ false };
        bool m_link_end{ false };
        // In-flight work is transient: restore only confirmed completion flags.
        bool m_transfer_started{}, m_load_started{};
    };

    struct upload_page_t
    {
        std::string id, next;
        std::size_t begin{}, count{};
        bool complete{}, started{};
    };

    struct upload_file_t: public upload_entity_t
    {
        std::string m_main_id{};
        std::string m_next_id{};
        //The total size in bytes of the file.
        std::uint64_t m_size{};
        //Together with the size, this tells whether the file is still the same. Zero if unknown.
        std::int64_t m_write_time{};
        //The total size in bytes that is covered by chunks that began loading.
        std::uint64_t m_chunk_cover_progress{ 0 };
        //The total number of chunks that began linking to a file blob.
        std::size_t m_file_load_begin_progress{ 0 };
        //The first chunk that has not finished linking to a file blob.
        std::size_t m_file_load_end_progress{ 0 };
        //The total number of chunk blobs that began creating in the cloud.
        std::size_t m_chunk_load_begin_progress{ 0 };
        //The first chunk blob that has not finished creating in the cloud.
        std::size_t m_chunk_load_end_progress{ 0 };
        //The first chunk that has not finished transfer.
        std::size_t m_chunk_transfer_end_progress{ 0 };
        std::vector<upload_chunk_t> m_chunk_arr{};
        //Also required for empty files, whose chunk counters are always zero.
        bool m_load_end{ false };
        bool m_retired{ false };
        std::vector<upload_page_t> m_pages;
        // Finished by the upload engine in an earlier session.
        index_ranges_t m_done_chunks, m_done_pages;
    };

    struct upload_folder_t: public upload_entity_t
    {
        std::string m_main_id{};
        std::string m_next_id{};
        //The total number of entities that began linking to a folder blob.
        std::uint64_t m_folder_load_begin_progress{ 0 };
        //The first chunk that has not finished linking to a folder blob.
        std::uint64_t m_folder_load_end_progress{ 0 };
        std::vector<std::size_t> m_entity_arr{};
        std::vector<bool> m_entity_load_end{};
        //An empty folder still needs a successful metadata response.
        bool m_load_end{ false };
        bool m_retired{ false };
        std::vector<upload_page_t> m_pages;
        index_ranges_t m_done_pages;
    };

    inline constexpr std::size_t upload_entity_window{ 32 };
    inline constexpr std::size_t upload_alloc_concurrency{ 8 };

    struct upload_alloc_result_t
    {
        enum class kind_t { chunk, file_page, folder_page };
        kind_t kind{};
        std::size_t entity_index{};
        std::uint64_t generation{};
        std::uint64_t expected_cover_progress{};
        std::string expected_next_id{};
        std::string chunk_id;
        std::vector<std::string> content_ids;
        std::uint64_t batch_size{};
        std::string page_next_id;
        std::string error;
    };

    // A file or folder that cannot be uploaded for now.
    struct upload_problem_t
    {
        std::string path, reason;
        bool missing{};
    };

    //`upload_task_t` has `upload_folder_t` as a member, so it must be defined after `upload_folder_t`.
    struct upload_task_t: public load_task_t
    {
        bool m_content_zstd{};
        bool m_is_batch{};
        bool m_link_failed{};
        upload_write_mode_t m_write_mode{ upload_write_mode_t::legacy_patch };
        std::vector<std::string> m_batch_paths{};
        std::vector<std::size_t> m_top_level_indices{};
        std::string m_name{};
        std::future<void> m_prepared{};
        std::uint64_t m_size{ 0 };
        //The total size in bytes of chunks that has finished transferring to the cloud.
        std::uint64_t m_progress{ 0 };
        upload_folder_t m_pos{};
        //Valid only after every entity has finished uploading successfully.
        std::shared_future<void> m_linked{};
        //The root entity is at `m_entity.begin()`.
        std::vector<std::shared_ptr<upload_entity_t>> m_entity_arr{};
        //Contiguous prefix of entities whose requests have all been dispatched.
        std::vector<std::shared_ptr<upload_entity_t>>::iterator m_begin_progress{};
        //Contiguous prefix of entities whose requests have all completed.
        std::vector<std::shared_ptr<upload_entity_t>>::iterator m_end_progress{};
        //In-memory multi-entity sliding window scheduler and async allocation state.
        std::size_t m_scan_index{};
        bool m_scheduler_initialized{};
        std::vector<std::size_t> m_active_entities;
        std::size_t m_dispatch_cursor{};
        std::uint64_t m_alloc_generation{};
        std::map<std::size_t, std::pair<std::string, std::string>> m_prepared_page_next;
        mutable std::mutex m_alloc_mutex;
        std::condition_variable m_alloc_cv;
        std::size_t m_alloc_inflight{};
        std::set<std::size_t> m_alloc_entities_inflight;
        std::deque<upload_alloc_result_t> m_alloc_ready;
        std::vector<std::future<void>> m_alloc_futures;
        // State inside the upload engine, which replaces the scheduler above.
        std::shared_ptr<upload_run_t> m_run;
        // One bad file does not stop the others. These remain for the user to decide.
        std::vector<upload_problem_t> m_problems;
        // Paths that the user wants to leave out. The next preparation records them.
        std::set<std::string> m_skip;
        std::size_t m_skipped{};
        // Problems are tried once more at the end before the user is asked.
        bool m_tried_again{};

        auto has_pending_allocations() const -> bool
        {
            std::lock_guard lock{ m_alloc_mutex };
            return m_alloc_inflight > 0;
        }
        auto wait_allocations() -> void
        {
            std::unique_lock lock{ m_alloc_mutex };
            m_alloc_cv.wait(lock, [this] { return m_alloc_inflight == 0; });
        }
        auto reset_scheduler_state() -> void
        {
            upload_run_stop(*this);
            ++m_alloc_generation;
            m_scheduler_initialized = false;
            m_scan_index = 0;
            m_active_entities.clear();
            m_dispatch_cursor = 0;
            m_prepared_page_next.clear();
            std::lock_guard lock{ m_alloc_mutex };
            m_alloc_ready.clear();
        }
        ~upload_task_t() override
        {
            // Preparation and allocation workers capture this task; join before member destruction.
            m_control->cancel();
            if (m_prepared.valid()) m_prepared.wait();
            upload_run_stop(*this);
            wait_allocations();
            for (auto& f : m_alloc_futures)
                if (f.valid()) f.wait();
        }
    };

    // Split only newly submitted task batches; existing worker objects are immutable.
    auto task_batch_submit(load_state_t& state, curl_multi_worker_t& multi, google_batch_t&& request) -> void;
    auto task_part_begin(load_state_t& state, curl_multi_worker_t& multi, curl_easy_t&& easy) -> bool;

    struct directory_request_t
    {
        // Each description appends exactly one part to a shared-pool batch.
        std::function<void(google_batch_t&)> configure;
        std::function<void(google_easy_t&)> single;
        std::string account;
        std::promise<std::string> response;
        bool allow_missing{};
    };

    struct directory_task_t: public load_task_t
    {
        ~directory_task_t() override
        {
            // A coordinator can be waiting for a GUI-dispatched request during
            // shutdown. Cancel before joining, when no more frames will run.
            m_control->cancel();
            if (m_operation.valid()) m_operation.wait();
        }
        std::string m_kind, m_name, m_source, m_destination;
        nlohmann::json m_entity;
        std::shared_future<void> m_operation;
        std::atomic_uint64_t m_completed{}, m_total{};
        // The coordinator publishes successful unlinking; only the GUI thread
        // consumes the notification and changes visible controls.
        std::atomic_bool m_source_unlinked{};
        bool m_unlink_notified{};
        // Only descriptions cross threads; physical handles come exclusively
        // from the same pool used by uploads and downloads on the GUI thread.
        std::mutex m_requests_mutex;
        std::deque<std::shared_ptr<directory_request_t>> m_requests;
    };

    auto directory_validate_name(std::string_view name) -> void;
    auto directory_execute(directory_task_t& task) -> void;
    auto directory_notify_unlinked(directory_task_t& task) -> void;
    auto directory_transfer_begin(directory_task_t& task, curl_multi_worker_t& multi,
                                  curl_easy_t&& easy) -> bool;

    struct download_chunk_t
    {
        //The download file that this chunk belongs to.
        download_file_t* m_file{};
        std::string m_id{};
        std::vector<std::string> m_content_id{};
        // Decoded raw bytes, including when restored from a saved response.
        std::vector<std::string> m_content{};
        bool m_loaded{ false };
        bool m_received{};
        std::string m_response_key;
    };

    struct download_file_t
    {
        //The task that this loading file belongs to.
        download_task_t* m_task{};
        std::string m_name{};
        std::string m_path_local{};
        std::string m_source_id{};
        std::uint64_t m_size{};
        std::uint64_t m_written{};
        std::string m_prefix_sha256{};
        storage_sha256_t m_prefix_hasher{};
        bool m_prefix_verified{ false };
        //`m_idle` means this file can send more requests for now.
        //If `m_idle` is false, the file must wait for a response from the server before it can send more requests.
        //Specifically, m_idle does not mean that the file is not running tranfers.
        //There can be more transfers to run (`m_idle == true`) while already running tranfers.
        bool m_idle{ true };
        //`m_file_loading` is true if it is loading more file blobs into `m_chunk_arr`.
        bool m_file_loading{ false };
        bool m_complete{ false };
        //The first chunk that needs to be loaded.
        //We can't use an iterator for this variable because this file may still be loading,
        // and `m_chunk_arr` may be modified, invalidating the iterator.
        std::uint64_t m_chunk_load_begin_progress{ 0 };
        //The first chunk that the loading process hasn't ended.
        //We can't use an iterator for this variable because this file may still be loading,
        // and `m_chunk_arr` may be modified, invalidating the iterator.
        std::uint64_t m_chunk_load_end_progress{ 0 };
        //The first chunk that needs to be transferred.
        //We can't use an iterator for this variable because this file may still be loading,
        // and `m_chunk_arr` may be modified, invalidating the iterator.
        std::uint64_t m_chunk_transfer_begin_progress{ 0 };
        //The first chunk that has not finished writing to local filesystem.
        //We can't use an iterator for this variable because this file may still be loading,
        // and `m_chunk_arr` may be modified, invalidating the iterator.
        std::uint64_t m_filesystem_progress{ 0 };
        std::uint64_t m_writer_generation{ 1 };
        std::vector<download_chunk_t> m_chunk_arr{};
        //`m_next_id` equal to `"null"` indicates that chunk loading has completed.
        std::string m_next_id{};
    };

    struct download_task_t: public load_task_t
    {
        std::shared_ptr<download_dest_registry_t> m_dest_registry{};
        std::string m_dest_lock_key{};
        ~download_task_t() override
        {
            m_control->cancel();
            if (m_prepared.valid()) m_prepared.wait();
            download_run_stop(*this);
            m_writer.reset();
            if (m_dest_registry && !m_dest_lock_key.empty())
            {
                std::lock_guard lock{ m_dest_registry->mutex };
                m_dest_registry->entries.erase(m_dest_lock_key);
                m_dest_lock_key.clear();
            }
        }
        auto on_pause_state(bool paused) -> void override
        {
            if (paused && m_writer) m_writer->close_all_handles_async();
        }
        std::string m_name{};
        std::string m_pos{};
        // Transferred by the download engine, which uses none of the file state below.
        // The other scheduler only continues downloads that an older version started.
        bool m_engine{};
        bool m_folder{};
        std::string m_note;
        std::shared_ptr<download_run_t> m_run;
        // Failed tasks remain visible; outstanding responses are drained without writes.
        bool m_io_paused{};
        std::deque<std::pair<std::unique_ptr<curl_easy_t>,
                             std::function<void(std::unique_ptr<curl_easy_t>&)>>> m_deferred_callbacks{};
        std::shared_ptr<download_writer_t> m_writer{};
        std::future<void> m_prepared{};
        std::uint64_t m_size{ 0 };
        //The total size in bytes of chunks that has finished writing to local filesystem.
        std::uint64_t m_progress{ 0 };
        std::vector<download_file_t> m_file_arr{};
        std::vector<std::string> m_directories;
        std::size_t m_files_remaining{};
        //The first file that can send more requests.
        std::vector<download_file_t>::iterator m_idle_first{};
    };

    // Local disk
    // For Windows functions: lifts their limit of about 260 characters.
    auto native_path(const std::filesystem::path& path) -> std::wstring;
    auto system_message(unsigned long code) -> std::string;
    struct disk_entry_t
    {
        bool reparse{}, directory{};
        std::uint64_t size{};
        std::int64_t write_time{};
    };
    auto disk_entry(const std::filesystem::path& path) -> std::expected<disk_entry_t, unsigned long>;
    // Sorted names of everything in a folder.
    auto disk_list(const std::filesystem::path& path)
        -> std::expected<std::vector<std::filesystem::path>, unsigned long>;
    inline constexpr unsigned long source_changed{0x20000001};  // not used by Windows
    struct source_error_t : std::runtime_error
    {
        unsigned long code{};
        explicit source_error_t(unsigned long error);
        auto missing() const -> bool;
    };
    // A file that is being uploaded. Other programs may go on using it.
    class source_file_t
    {
        void* m_handle{};
      public:
        explicit source_file_t(const std::filesystem::path& path);
        source_file_t(const source_file_t&) = delete;
        ~source_file_t();
        auto entry() const -> disk_entry_t;
        auto read(std::uint64_t offset, std::size_t size) const -> std::string;
    };

    auto finish_task(load_task_t& task, task_result_t result, std::string text) -> void;
    auto collect_finished_tasks(load_state_t& state, curl_multi_worker_t& multi) -> void;

    auto list_folder_content(google_easy_t& easy, std::string* pos, storage_session_t* session = nullptr) -> nlohmann::json;

    auto file_upload
    (
        blob_queue_t* blob_queue,
        upload_task_t* task,
        std::filesystem::path path_local,
        upload_folder_t* parent
    )
    -> std::size_t;
    auto folder_upload
    (
        blob_queue_t* blob_queue,
        upload_task_t* task,
        std::filesystem::path path_local,
        upload_folder_t* parent
    )
    -> std::size_t;
    // Any number of files and folders, with one durable record per few thousand
    // entities. Returns the index of each root.
    auto upload_prepare(blob_queue_t* blob_queue, upload_task_t* task,
                        const std::vector<std::filesystem::path>& roots, upload_folder_t* parent)
        -> std::vector<std::size_t>;

    auto file_download
    (
        google_easy_t* easy,
        download_task_t* task,
        std::string pos,
        std::filesystem::path path_local
    )
    -> void;
    auto folder_download
    (
        google_easy_t* easy,
        download_task_t* task,
        std::string pos,
        std::filesystem::path path_local
    )
    -> void;

    auto folder_data_add
    (
        google_easy_t& easy,
        std::string last_id,
        std::string name,
        std::string parent,
        nlohmann::json content = nlohmann::json::array()
    )
    -> std::string;
    auto folder_add_many
    (
        google_easy_t& easy,
        std::string pos,
        const std::vector<nlohmann::json>& entities,
        storage_session_t* session = nullptr
    )
    -> void;
    auto folder_add
    (
        google_easy_t& easy,
        std::string pos,
        nlohmann::json entity,
        storage_session_t* session = nullptr
    )
    -> void;

    auto folder_root_create(google_easy_t& easy) -> std::string;
    auto task_owner(load_task_t& task, const std::string& key,
                    std::uint64_t units = drive_write_quota_units) -> std::string;
    auto task_reserve(load_task_t& task, const std::string& key, std::size_t count = 1,
                      std::string owner = {}, std::string kind = {},
                      std::string owner_field_key = {}) -> std::vector<std::string>;
    auto transfer_begin(load_state_t* state, curl_multi_worker_t& multi, curl_easy_t&& easy, blob_queue_t* blob_queue) -> bool;
    auto transfer_end(load_state_t* state, std::unique_ptr<curl_easy_t>& easy) -> void;

    auto upload_complete(upload_entity_t* entity) -> void;
    auto upload_file_load_begin
    (
        curl_multi_worker_t& multi,
        curl_easy_t&& easy,
        blob_queue_t* blob_queue,
        upload_file_t* file,
        std::string prepared_next_id = {}
    )
    -> void;
    auto upload_file_load_end
    (
        std::unique_ptr<curl_easy_t>&,
        upload_file_t* file,
        std::uint64_t begin_i,
        std::uint64_t chunk_count
    )
    -> void;
    auto upload_chunk_load_begin(curl_multi_worker_t& multi, curl_easy_t&& easy, upload_file_t* file) -> void;
    auto upload_chunk_load_end
    (
        std::unique_ptr<curl_easy_t>&,
        upload_file_t* file,
        std::uint64_t begin_i,
        std::uint64_t chunk_count
    )
    -> void;
    auto upload_chunk_transfer_begin
    (
        curl_multi_worker_t& multi,
        curl_easy_t&& easy,
        blob_queue_t* blob_queue,
        upload_file_t* file,
        std::size_t chunk_index = (std::numeric_limits<std::size_t>::max)()
    )
    -> void;
    auto upload_chunk_transfer_end(std::unique_ptr<curl_easy_t>&, upload_file_t* file, std::size_t chunk_i) -> void;
    auto upload_folder_load_begin
    (
        curl_multi_worker_t& multi,
        curl_easy_t&& easy,
        blob_queue_t* blob_queue,
        upload_folder_t* folder,
        std::string prepared_next_id = {}
    )
    -> void;
    auto upload_folder_load_end
    (
        std::unique_ptr<curl_easy_t>&,
        upload_folder_t* folder,
        std::uint64_t begin_i,
        std::uint64_t entity_count
    )
    -> void;

    auto download_idle_update(std::vector<download_file_t>::iterator file_i) -> void;
    auto download_file_load_begin
    (
        curl_multi_worker_t& multi,
        curl_easy_t&& easy,
        std::vector<download_file_t>::iterator file_i
    )
    -> void;
    auto download_file_load_end(std::unique_ptr<curl_easy_t>& easy, std::vector<download_file_t>::iterator file_i) -> void;
    auto download_chunk_load_begin
    (
        curl_multi_worker_t& multi,
        curl_easy_t&& easy,
        std::vector<download_file_t>::iterator file_i
    )
    -> void;
    auto download_chunk_load_end
    (
        std::unique_ptr<curl_easy_t>& easy,
        std::vector<download_file_t>::iterator file_i,
        std::size_t i_begin
    )
    -> void;
    auto download_chunk_transfer_begin(curl_multi_worker_t& multi, curl_easy_t&& easy, download_chunk_t& chunk) -> bool;
    auto download_chunk_transfer_end(std::unique_ptr<curl_easy_t>& easy, download_file_t* file, std::size_t chunk_i,
                                     std::shared_ptr<payload_budget_t::lease_t> lease = nullptr) -> void;
    auto download_retry_files(download_task_t& task) -> void;
    auto normalize_destination_key(const std::filesystem::path& path) -> std::string;
    auto destinations_overlap(std::string_view a, std::string_view b) -> bool;
    auto acquire_download_destination(load_state_t& state, const std::string& path_utf8,
                                    const std::shared_ptr<load_task_t>& owner) -> std::optional<std::string>;
    auto release_download_destination(download_task_t& task) -> void;
    // What upload_progress_save() writes.
    auto upload_progress_state(const upload_entity_t& entity) -> nlohmann::json;
    auto upload_progress_save(upload_entity_t& entity, bool immediate = false) -> void;
    auto upload_progress_restore(upload_entity_t& entity) -> void;
    auto upload_progress_ready(upload_task_t& task) -> void;
    auto upload_finished(const upload_entity_t& entity) -> bool;
    // Set every counter of an entity whose blobs all exist.
    auto upload_mark_finished(upload_entity_t& entity) -> void;
    auto upload_retire_chunk_after_transfer(upload_file_t& file, std::size_t chunk_index) -> bool;
    auto upload_retire_chunk_after_load(upload_file_t& file, std::size_t chunk_index) -> bool;
    auto upload_retire_chunks_after_load(upload_file_t& file, std::size_t begin_index, std::size_t count) -> bool;
    auto upload_retire_finished_file(upload_file_t& file) -> bool;
    auto upload_retire_finished_folder(upload_folder_t& folder) -> bool;
    auto download_progress_save(download_file_t& file, bool immediate = true) -> void;
    auto download_progress_restore(download_file_t& file) -> bool;
    auto download_manifest_restore(google_easy_t& easy, download_task_t& task) -> bool;
    auto download_manifest_save(download_task_t& task) -> void;
    auto download_write_ready(download_file_t& file) -> void;
    auto download_writer_poll(download_task_t& task) -> void;
    auto load_pipeline_poll(load_state_t* state) -> void;
    auto download_complete(download_file_t& file) -> void;
    auto download_fail(download_task_t& task, const std::exception& error) -> void;
    auto download_on_end(download_task_t& task, CURL* key,
        std::function<void(std::unique_ptr<curl_easy_t>&)> callback) -> void;
    auto task_progress_save(load_task_t& task, bool immediate = false) -> void;
    auto upload_progress_show(upload_task_t& task) -> void;
    auto download_progress_show(download_task_t& task) -> void;
    // What the row of a task says that waits for the user.
    auto task_failure_text(const load_task_t& task) -> std::string;
    // Whether an upload can go on without the files that cause problems.
    auto upload_can_skip(const upload_task_t& task) -> bool;

    struct folder_page_plan_t
    {
        nlohmann::json content = nlohmann::json::array();
        std::size_t next_cursor{};
        bool needs_next{};
    };
    auto plan_folder_page(const upload_folder_t& folder, std::size_t begin, std::size_t end, bool replay)
        -> folder_page_plan_t;

    // Requests that these accounts can keep busy. Google runs the parts of a batch
    // one after another, so throughput comes from many batches at the same time.
    auto transfer_slots(const storage_session_t* session, const storage_settings_t& settings) -> std::size_t;

    constexpr std::uint64_t content_size_max{ 25000 };
    constexpr std::uint64_t content_size_max_base64{ 18750 };
    std::string folder_root_name{ "folder_root" };
}
