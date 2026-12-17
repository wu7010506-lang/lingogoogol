export module storage.http.curl.easy;

import std;
export import storage.state;

import external.curl;

export
{
    enum class http_error_class_t
    {
        ok,
        rate_limited,
        quota_exhausted,
        auth_rejected,
        transient_server,
        permanent_client
    };

    auto parse_retry_after_header(
        std::string_view value,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now())
        -> std::optional<std::chrono::seconds>;

    // The certificates beside the program, for a TLS library that does not use those of
    // Windows. Nothing: the library knows where to look.
    auto curl_ca_bundle() -> const char*;

    // Process-wide diagnostics also apply to transfers already running on workers.
    auto http_error_log_codes_set(std::set<long> codes) -> void;
    auto http_error_log_matches(long code) -> bool;
    auto sanitize_drive_path(std::string_view path) -> std::string;
    auto log_http_error_exchange(long code, std::string_view request, std::string_view response,
                                 std::string_view context) -> void;

    class curl_easy_t
    {
    public:
        static auto get() -> curl_easy_t&;

        struct read_t
        {
            std::string m_payload{};
            std::uint64_t m_progress{};
            // Optional scatter body: immutable buffers sent back to back in
            // place of m_payload. Large prepared bodies are shared, not copied.
            std::vector<std::shared_ptr<const std::string>> m_pieces{};
            std::uint64_t m_pieces_size{};
            std::size_t m_piece{};
            std::uint64_t m_piece_offset{};
            bool m_counted{};

            ~read_t() { count(false); }
            auto size() const -> std::uint64_t
            { return m_pieces.empty() ? static_cast<std::uint64_t>(m_payload.size()) : m_pieces_size; }
            auto assign(std::string payload) -> void;
            auto assign(std::vector<std::shared_ptr<const std::string>> pieces) -> void;
            auto seek(std::uint64_t position) -> void;
            // What curl has not taken yet of the bodies that are counted. Those are the
            // bodies of all requests that a worker is sending or about to send.
            auto count(bool value) -> void;
            static auto unsent() -> std::uint64_t;
        };

        struct write_t
        {
            std::string m_payload{};
            std::uint64_t m_progress{};
        };

        curl_easy_t();
        //Explicit because the destructor of this class calls curl_easy_cleanup.
        explicit curl_easy_t(CURL* in);
        curl_easy_t(const curl_easy_t&) = delete;
        curl_easy_t(curl_easy_t&& in);
        auto operator=(curl_easy_t&& in) -> curl_easy_t&;
        virtual ~curl_easy_t();
        auto free() -> void;
        //Make this a null handle without calling curl_easy_cleanup.
        auto release() -> void;
        // Detached requests can surrender their physical pool slot while paused.
        auto take_transport() -> CURL*;
        auto bind_transport(CURL* handle) -> void;
        auto interrupted() const -> bool;
        auto acknowledge_pause() -> void;
        auto pause_generation() const -> unsigned { return m_pause_epoch; }

        auto interface_get() const -> CURL*;
        operator CURL*() const;
        auto operator->() const -> CURL*;

        auto nonempty() const -> bool;
        operator bool() const;

        virtual auto clear() -> void;
        auto host_get() const -> std::string;
        auto host_set(std::string host) -> void;
        auto path_get() const -> std::string;
        auto path_set(std::string path) -> void;
        auto query_get(std::string key) const -> std::string;
        auto query_set(std::string key, std::string val) -> void;
        auto header_get(std::string name) const -> std::string;
        auto header_set(std::string name, std::string val) -> void;

        auto method_get() -> void;
        auto method_post(std::string payload) -> void;
        auto method_post(std::vector<std::shared_ptr<const std::string>> pieces) -> void;
        auto method_patch(std::string payload) -> void;
        auto verb() const -> const std::string& { return m_verb; }

        auto set_deadline(std::chrono::steady_clock::time_point deadline) -> void { m_deadline = deadline; }
        auto deadline() const -> std::chrono::steady_clock::time_point { return m_deadline; }

        auto run() -> void;
        auto run_try() -> void;
        auto log_http_response() const -> void;
        // Typed clients attach identity without coupling the transport module
        // to Google account modules (which themselves depend on this module).
        virtual auto error_context() const -> std::string;
        // Nonblocking preparation before each attempt. False keeps the request
        // outside CURLM while asynchronous credentials are being refreshed.
        virtual auto prepare() -> bool;
        //Call parse() first then valid().
        virtual auto parse() -> void;
        //valid() is meaningful only after a call to parse().
        virtual auto valid() -> bool;
        // Safe status-only default; batch responses report their inner failures.
        virtual auto failure_reason() const -> std::string;
        virtual auto error_class() const -> http_error_class_t;
        auto transport_failed() const -> bool { return m_curl_result != CURLE_OK; }
        auto last_http_version() const -> long { return m_http_version; }
        auto last_num_connects() const -> long { return m_num_connects; }
        virtual auto retry_after() const -> std::optional<std::chrono::seconds>;
        virtual auto acquire_dispatch_slot() -> bool;
        virtual auto release_dispatch_slot(bool succeeded, bool record_feedback = true) -> void;
        virtual auto pending_verification() const -> bool;
        virtual auto resume() -> void;
        // Resets only transport/attempt buffers on pause abort, preserving any
        // deferred verify-GET or journal confirmation intent across resume.
        virtual auto suspend_sync_pending() -> void;
        virtual auto flush_confirmed() -> void {}
        virtual auto has_pending_checkpoint() const -> bool { return m_checkpoint_pending; }
        auto mark_checkpoint_pending(bool pending) -> void { m_checkpoint_pending = pending; }

        auto payload() -> std::string;
        std::shared_ptr<void> m_account_context{};
        std::shared_ptr<request_control_t> m_control{};
        std::shared_ptr<request_control_t> m_secondary_control{};
        const std::atomic_bool* m_external_cancel{};
        std::shared_ptr<task_journal_t> m_journal{};
        bool m_suspended{};
        bool m_checkpoint_pending{};
        bool m_park_on_failure{};
        bool m_throw_on_pause{};
        auto control_set(std::shared_ptr<request_control_t> control) -> void;
        auto set_secondary_control(std::shared_ptr<request_control_t> control) -> void;
        auto runnable() -> bool;
        virtual auto replay() -> bool;
        virtual auto checkpoint() -> void;
        virtual auto failed(std::string reason) -> void;
        virtual auto saved_response() -> std::string;
        virtual auto restore_response(std::string_view value) -> void;
        virtual auto authentication_failure() const -> bool;
        virtual auto manual_retry() -> void;
        auto set_external_cancel(const std::atomic_bool* cancel) -> void { m_external_cancel = cancel; }
        auto method_delete() -> void;
        auto cancelled() const -> bool
        {
            return (m_control && m_control->cancelled) ||
                   (m_secondary_control && m_secondary_control->cancelled) ||
                   (m_external_cancel && m_external_cancel->load());
        }

      private:
        struct socket_dispatch_t
        {
            std::shared_ptr<request_control_t> primary;
            std::shared_ptr<request_control_t> secondary;
        };
        std::unique_ptr<socket_dispatch_t> m_socket_dispatch{};
        auto update_socket_hooks() -> void;
        // Retain synchronous connection reuse across preparation/publication
        // requests; creating/destroying a multi per request loses its TLS cache.
        std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> m_sync_multi{nullptr, curl_multi_cleanup};
        unsigned m_sync_pause_epoch{};
        std::string m_verb;
        std::string m_cache_key;
        unsigned m_failures{};
        unsigned m_epoch{};
        unsigned m_pause_epoch{};
        std::chrono::steady_clock::time_point m_retry_at{};
        std::chrono::steady_clock::time_point m_deadline{};

      public:
        auto checkpoint_key() const -> const std::string& { return m_cache_key; }
      protected:
        auto configure_post() -> void;
        // Logical body for diagnostics and stable checkpoints, even if encoded on wire.
        virtual auto request_body() const -> const std::string&;
        auto configure_transport() -> void;
        static auto debug_callback(CURL*, curl_infotype type, char* data, std::size_t size, void*) -> int;
        static auto read_callback(char* dest, std::size_t, std::size_t size, void* src_void) -> std::size_t;
        static auto seek_callback(void* read_void, curl_off_t offset, int origin) -> int;
        static auto write_callback(char* src, std::size_t, std::size_t size, void* dest_void) -> std::size_t;

        CURL* m_interface{};
        std::string m_host{};
        std::string m_path{};
        std::map<std::string, std::string> m_query{};
        std::map<std::string, std::string> m_header{};
        //Use a unique_ptr to ensure that the address is unchanged under move.
        std::unique_ptr<read_t> m_read{};
        //Use a unique_ptr to ensure that the address is unchanged under move.
        std::unique_ptr<write_t> m_write{};
        long m_response_code{};
        long m_http_version{};
        long m_num_connects{};
        CURLcode m_curl_result{ CURLE_OK };
        std::optional<std::chrono::seconds> m_retry_after{};
        curl_slist* m_header_curl{};

        auto capture_response_metadata() -> void;

        //Finalizes URL and headers.
        virtual auto method() -> void;

        //Do NOT write `friend class curl_multi_t;` here.
        //In standard C++23 modules (enforced by Clang), an unqualified friend declaration
        //`friend class curl_multi_t;` forward-declares `curl_multi_t` as belonging to module
        //`storage.http.curl.easy`, which conflicts with its actual definition in downstream module
        //`storage.http.curl.multi`. Instead, expose a helper struct in this module for `curl_multi_t`.
        friend struct curl_easy_multi_access_t;
    };
    struct curl_easy_multi_access_t
    {
        static auto write_get(curl_easy_t& e) -> std::unique_ptr<curl_easy_t::write_t>& { return e.m_write; }
        static auto read_get(curl_easy_t& e) -> std::unique_ptr<curl_easy_t::read_t>& { return e.m_read; }
        static auto interface_get(curl_easy_t& e) -> CURL*& { return e.m_interface; }
        static auto response_code_get(curl_easy_t& e) -> long& { return e.m_response_code; }
        static auto curl_result_get(curl_easy_t& e) -> CURLcode& { return e.m_curl_result; }
        static auto capture_response_metadata(curl_easy_t& e) -> void { e.capture_response_metadata(); }
    };
}
