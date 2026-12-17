export module storage.http.curl.multi;

import std;

import external.curl;

import storage.http.curl.easy;

export
{
    auto api_curlm(CURLMcode code) -> void;

    class curl_multi_t
    {
    public:
        static auto get() -> curl_multi_t&;

        curl_multi_t();
        curl_multi_t(const curl_multi_t&) = delete;
        ~curl_multi_t();

        auto interface_get() const -> CURLM*;
        operator CURLM*() const;
        auto operator->() const -> CURLM*;

        template<typename t_easy>
        auto add(t_easy&& easy) -> void;
        // Preserve the dynamic type when a background queue transfers ownership.
        auto add(std::unique_ptr<curl_easy_t> easy) -> void;
        //Returns the number of failed requests.
        auto run(const std::atomic_bool* cancelled = nullptr) -> std::uint64_t;
        auto running_count() -> int;
        auto read_progress(CURL* key) -> std::uint64_t;
        //Block until one of the handles has activity, or the timeout set or the internal timeout expires.
        auto poll(int timeout_ms) -> void;
        auto wakeup() -> void;

        auto ready_nonempty() -> bool;
        //Returns the added t_easy with the response.
        template<typename t_easy>
        auto ready_get() -> t_easy;
        //Returns the added curl_easy_t with the response.
        auto ready_get_unique() -> std::unique_ptr<curl_easy_t>;
    private:
        CURLM* m_interface{};
        int m_running_count{};
        std::map<CURL*, std::unique_ptr<curl_easy_t>> m_added{};
        std::set<CURL*> m_ready{};
        std::set<CURL*> m_waiting{};
        std::set<CURL*> m_active{};
    };
}

template<typename t_easy>
auto curl_multi_t::add(t_easy&& easy) -> void
{
    add(std::unique_ptr<curl_easy_t>{ std::make_unique<std::remove_cvref_t<t_easy>>(std::forward<t_easy>(easy)) });
}

template<typename t_easy>
auto curl_multi_t::ready_get() -> t_easy
{
    auto easy{ ready_get_unique() };
    return std::move(dynamic_cast<t_easy&>(*easy));
}

auto curl_multi_t::ready_get_unique() -> std::unique_ptr<curl_easy_t>
{
    if (m_ready.empty())
    {
        throw std::logic_error{ "No completed curl request is available." };
    }
    CURL* ptr{ *m_ready.begin() };
    m_ready.erase(ptr);
    auto out_ptr{ std::move(m_added.at(ptr)) };
    // A returned handle can be destroyed or submitted to a different worker.
    // Keeping its old pointer here makes destruction touch a foreign/freed handle.
    m_added.erase(ptr);
    return out_ptr;
}
