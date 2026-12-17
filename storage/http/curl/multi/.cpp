module storage.http.curl.multi;

import std;

import external.curl;

import lgo.io.file;
import lgo.dev.error;

import storage.http.curl.curl;
import storage.http.curl.easy;

auto api_curlm(CURLMcode code) -> void
{
    if (code != CURLM_OK)
    {
        throw lgo::error_t{ curl_multi_strerror(code) };
    }
    return;
}

auto curl_multi_t::get() -> curl_multi_t&
{
    thread_local curl_multi_t multi{};
    return multi;
}

curl_multi_t::curl_multi_t()
: m_interface{ curl_multi_init() }
{
    if (!m_interface)
    {
        throw;
    }
    api_curlm(curl_multi_setopt(m_interface, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX));
    // Google runs the parts of a batch one after another, so throughput comes
    // from how many requests are in flight. 16 x 32 streams never queues the
    // configured request slots, while one lost connection only repeats 32.
    api_curlm(curl_multi_setopt(m_interface, CURLMOPT_MAX_HOST_CONNECTIONS, 16L));
    api_curlm(curl_multi_setopt(m_interface, CURLMOPT_MAX_TOTAL_CONNECTIONS, 24L));
    api_curlm(curl_multi_setopt(m_interface, CURLMOPT_MAXCONNECTS, 24L));
    api_curlm(curl_multi_setopt(m_interface, CURLMOPT_MAX_CONCURRENT_STREAMS, 32L));
    return;
}

curl_multi_t::~curl_multi_t()
{
    if (m_interface)
    {
        for (auto& added : m_added)
        {
            if (!m_ready.contains(added.first) && !m_waiting.contains(added.first))
            {
                curl_multi_remove_handle(m_interface, added.first);
            }
        }
        api_curlm(curl_multi_cleanup(m_interface));
    }
    return;
}

auto curl_multi_t::interface_get() const -> CURLM*
{
    return m_interface;
}

curl_multi_t::operator CURLM*() const
{
    return m_interface;
}

auto curl_multi_t::operator->() const -> CURLM*
{
    return m_interface;
}

auto curl_multi_t::add(std::unique_ptr<curl_easy_t> easy) -> void
{
    if (!easy || !easy->nonempty()) throw std::invalid_argument{ "Cannot submit an empty curl request." };
    CURL* key{ easy->interface_get() };
    easy->m_suspended = false;
    if (m_added.contains(key)) throw std::logic_error{ "Curl request is already submitted." };
    if (!easy->has_pending_checkpoint() || !curl_easy_multi_access_t::write_get(*easy))
        curl_easy_multi_access_t::write_get(*easy) = std::make_unique<curl_easy_t::write_t>();
    api_curl(curl_easy_setopt(key, CURLOPT_WRITEDATA,
        static_cast<void*>(curl_easy_multi_access_t::write_get(*easy).get())));
    auto [entry, inserted]{ m_added.emplace(key, std::move(easy)) };
    try { m_waiting.emplace(key); }
    catch (...) { m_added.erase(entry); throw; }
}

auto curl_multi_t::run(const std::atomic_bool* cancelled) -> std::uint64_t
{
    // Abort on the curl owner thread; never invoke completion callbacks for a
    // partial response or charge an intentional pause to the retry budget.
    for (auto entry{m_active.begin()}; entry != m_active.end();)
    {
        auto& easy{*m_added.at(*entry)};
        const bool failure_park = easy.m_park_on_failure && easy.m_control && easy.m_control->paused;
        if (easy.cancelled() || easy.interrupted() || failure_park)
        {
            api_curlm(curl_multi_remove_handle(m_interface, *entry));
            easy.release_dispatch_slot(false, false);
            easy.m_suspended = !easy.cancelled();
            if (easy.m_suspended) easy.suspend_sync_pending();
            curl_easy_multi_access_t::read_get(easy)->count(false);
            m_ready.emplace(*entry);
            entry = m_active.erase(entry);
        }
        else ++entry;
    }
    // Waiting for credentials must not stall other transfers in this multi.
    for (auto entry{ m_waiting.begin() }; entry != m_waiting.end();)
    {
        if (cancelled && cancelled->load()) return 0;
        auto& easy{ *m_added.at(*entry) };
        // While it waits, for another attempt or for its account, others may use the line.
        curl_easy_multi_access_t::read_get(easy)->count(false);
        const bool failure_park = easy.m_park_on_failure && easy.m_control && easy.m_control->paused;
        if (easy.cancelled() || easy.interrupted() || failure_park)
        {
            if (!easy.cancelled() && easy.has_pending_checkpoint())
            {
                if (failure_park)
                {
                    easy.m_suspended = true;
                }
                else
                {
                    try
                    {
                        easy.flush_confirmed();
                        easy.checkpoint();
                        easy.mark_checkpoint_pending(false);
                    }
                    catch (const std::exception& error)
                    {
                        lgo::log_file("Checkpoint flush on pause failed: " + std::string{error.what()} +
                            " " + easy.error_context() + "\n");
                        easy.mark_checkpoint_pending(true);
                        easy.m_suspended = true;
                    }
                }
            }
            else
            {
                easy.m_suspended = !easy.cancelled();
            }
            m_ready.emplace(*entry);
            entry = m_waiting.erase(entry);
            continue;
        }
        if (!easy.runnable())
        {
            ++entry;
            continue;
        }
        if (easy.has_pending_checkpoint())
        {
            try
            {
                easy.flush_confirmed();
                easy.checkpoint();
                easy.mark_checkpoint_pending(false);
                m_ready.emplace(*entry);
                entry = m_waiting.erase(entry);
            }
            catch (const std::exception& error)
            {
                lgo::log_file("Checkpoint retry failed: " + std::string{error.what()} +
                    " " + easy.error_context() + "\n");
                if (!easy.m_control)
                    throw;
                easy.m_control->fail(error.what());
                ++entry;
            }
            continue;
        }
        try
        {
            // Take the slot first: rebuilding headers and consulting the journal
            // for every request that merely waits for a slot would repeat on
            // each pass of this loop.
            if (!easy.acquire_dispatch_slot())
            {
                ++entry;
                continue;
            }
            if (easy.replay())
            {
                easy.release_dispatch_slot(false, false);
                m_ready.emplace(*entry);
                entry = m_waiting.erase(entry);
                continue;
            }
            if (!easy.prepare())
            {
                easy.release_dispatch_slot(false, false);
                ++entry;
                continue;
            }
        }
        catch (const std::exception &error)
        {
            easy.release_dispatch_slot(false, false);
            lgo::log_file("Request preparation failed: " + std::string{error.what()} +
                " " + easy.error_context() + "\n");
            if (!easy.m_control)
                throw;
            easy.m_control->fail(error.what());
            ++entry;
            continue;
        }
        curl_easy_multi_access_t::response_code_get(easy) = 0;
        curl_easy_multi_access_t::curl_result_get(easy) = CURLE_OK;
        try
        {
            api_curlm(curl_multi_add_handle(m_interface, *entry));
        }
        catch (...)
        {
            easy.release_dispatch_slot(false, false);
            throw;
        }
        curl_easy_multi_access_t::read_get(easy)->count(true);
        m_active.emplace(*entry);
        entry = m_waiting.erase(entry);
    }
    api_curlm(curl_multi_perform(m_interface, &m_running_count));
    int message_count{};
    std::uint64_t failed_count{ 0 };
    while (true)
    {
        // Socket shutdown may have interrupted Schannel inside perform(). Do not
        // parse, regenerate or retry requests while the owner is stopping.
        if (cancelled && cancelled->load()) return failed_count;
        CURLMsg* message{ curl_multi_info_read(m_interface, &message_count) };
        if (message)
        {
            switch (message->msg)
            {
                case CURLMSG_DONE:
                {
                    CURL* const easy_handle{ message->easy_handle };
                    const CURLcode curl_result{ message->data.result };
                    std::unique_ptr<curl_easy_t>& easy_ptr{ m_added[easy_handle] };
                    curl_easy_multi_access_t::curl_result_get(*easy_ptr) = curl_result;
                    curl_easy_multi_access_t::read_get(*easy_ptr)->count(false);
                    bool successful{ true };
                    bool handle_removed{ false };
                    try
                    {
                        // A task-owned socket shutdown may have woken Schannel.
                        // Detach before interpreting the intentional abort.
                        if (easy_ptr->cancelled() || (curl_result != CURLE_OK && easy_ptr->interrupted()))
                        {
                            curl_multi_remove_handle(m_interface, easy_handle);
                            handle_removed = true;
                            easy_ptr->release_dispatch_slot(false, false);
                            easy_ptr->m_suspended = !easy_ptr->cancelled();
                            if (easy_ptr->m_suspended) easy_ptr->suspend_sync_pending();
                            m_active.erase(easy_handle);
                            m_ready.emplace(easy_handle);
                            break;
                        }
                        api_curl(curl_result);
                        curl_multi_remove_handle(m_interface, easy_handle);
                        handle_removed = true;
                        api_curl
                        (
                            curl_easy_getinfo
                            (
                                easy_handle,
                                CURLINFO_RESPONSE_CODE,
                                &curl_easy_multi_access_t::response_code_get(*easy_ptr)
                            )
                        );
                        curl_easy_multi_access_t::capture_response_metadata(*easy_ptr);
                        easy_ptr->log_http_response();
                        easy_ptr->parse();
                    }
                    catch (lgo::error_t e)
                    {
                        successful = false;
                        if (!handle_removed)
                        {
                            curl_multi_remove_handle(m_interface, easy_handle);
                        }
                        lgo::log_file(e.message() + " " + easy_ptr->error_context() + "\n");
                    }
                    if (cancelled && cancelled->load())
                    {
                        easy_ptr->release_dispatch_slot(false, false);
                        return failed_count;
                    }
                    m_active.erase(easy_handle);
                    if (easy_ptr->cancelled())
                    {
                        easy_ptr->release_dispatch_slot(false, false);
                        m_ready.emplace(easy_handle);
                        break;
                    }
                    const bool req_valid{ successful && easy_ptr->valid() };
                    const bool record_feedback{ req_valid || !easy_ptr->interrupted() };
                    easy_ptr->release_dispatch_slot(req_valid, record_feedback);
                    if (req_valid)
                    {
                        try
                        {
                            easy_ptr->flush_confirmed();
                            easy_ptr->checkpoint();
                            easy_ptr->mark_checkpoint_pending(false);
                            m_ready.emplace(easy_handle);
                        }
                        catch (const std::exception& error)
                        {
                            lgo::log_file(
                                "Checkpoint persistence failed: " + std::string{error.what()} +
                                " " + easy_ptr->error_context() + "\n");
                            if (!easy_ptr->m_control)
                                throw;
                            easy_ptr->mark_checkpoint_pending(true);
                            easy_ptr->m_control->fail(error.what());
                            m_waiting.emplace(easy_handle);
                            ++failed_count;
                        }
                    }
                    else if (easy_ptr->interrupted())
                    {
                        easy_ptr->m_suspended = true;
                        easy_ptr->suspend_sync_pending();
                        m_ready.emplace(easy_handle);
                    }
                    else
                    {
                        if (successful)
                        {
                            try
                            {
                                easy_ptr->flush_confirmed();
                            }
                            catch (const std::exception& error)
                            {
                                lgo::log_file(
                                    "Partial confirmation flush failed: " + std::string{error.what()} +
                                    " " + easy_ptr->error_context() + "\n");
                            }
                        }
                        // curl's static error text contains no request data. Keep it
                        // with the failure so nested OAuth retries retain the cause.
                        const auto reason = successful ? easy_ptr->failure_reason() :
                            std::format("Network connection failed (curl {}: {}).",
                                static_cast<int>(curl_result), curl_easy_strerror(curl_result));
                        // Reading a blob that exists already is a step of creating it.
                        if (!easy_ptr->pending_verification()) lgo::log_file
                        (
                            "A transfer failed in curl_multi_t::run:\n"
                            "  current_time:" + std::format("{:%T}", std::chrono::system_clock::now()) +
                            "  " + easy_ptr->error_context() +
                            "  response_code: " + std::to_string(curl_easy_multi_access_t::response_code_get(*easy_ptr)) +
                            "\n" + reason + "\n"
                        );
                        easy_ptr->failed(reason);
                        m_waiting.emplace(easy_handle);
                        ++failed_count;
                    }
                    break;
                }
                default:
                {
                    lgo::log_file("curl_multi_t::run: An unknown message was received.");
                    break;
                }
            }
        }
        else if (message_count)
        {
            throw;
        }
        if (!message_count)
        {
            return failed_count;
        }
    }
}

auto curl_multi_t::running_count() -> int
{
    return m_running_count + static_cast<int>(m_waiting.size());
}

auto curl_multi_t::read_progress(CURL* key) -> std::uint64_t
{
    auto found{ m_added.find(key) };
    return found == m_added.end() ? 0 : curl_easy_multi_access_t::read_get(*found->second)->m_progress;
}

auto curl_multi_t::poll(int timeout_ms) -> void
{
    api_curlm(curl_multi_poll(m_interface, nullptr, 0, timeout_ms, nullptr));
    return;
}

auto curl_multi_t::wakeup() -> void
{
    if (m_interface) api_curlm(curl_multi_wakeup(m_interface));
}

auto curl_multi_t::ready_nonempty() -> bool
{
    return !m_ready.empty();
}
