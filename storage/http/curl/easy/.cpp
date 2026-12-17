module;

#include <stdio.h>
#include <nlohmann/json.hpp>

module storage.http.curl.easy;

import std;

import external.curl;

import lgo.dev;
import lgo.io.file;

import storage.http.curl.curl;
import storage.http.network;

namespace
{
    // Of requests without a task that could interrupt them.
    auto open_socket(void*, curlsocktype, curl_sockaddr* address) -> curl_socket_t
    {
        return static_cast<curl_socket_t>(
            network_socket(address->family, address->socktype, address->protocol, &address->addr));
    }

    std::atomic_int64_t unsent_bytes{};

    // llvm-mingw libc++ does not provide atomic<shared_ptr<T>>. Protect the
    // filter itself; release the lock before formatting or writing diagnostics.
    std::mutex http_log_mutex;
    std::set<long> http_log_codes;

    auto redact_http_secrets(std::string value) -> std::string
    {
        // Apply this to entire multipart messages too: nested HTTP headers and
        // JSON/form credentials must never become a second credential store.
        static const std::regex headers{
            R"((^(?:authorization|proxy-authorization|cookie|set-cookie|x-goog-api-key|dpop):)[^\r\n]*)",
            std::regex::icase | std::regex::multiline};
        static const std::string names{
            "access_token|refresh_token|id_token|client_secret|client_assertion|assertion|code_verifier|token|"
            "private_key|private_key_data|privateKeyData|accessToken|refreshToken|idToken|clientSecret|code"};
        static const std::regex json{
            "(\"(?:" + names + ")\"\\s*:\\s*)\"(?:[^\"\\\\]|\\\\.)*\"", std::regex::icase};
        static const std::regex form{
            "((?:^|[?&\\s])(?:" + names + "|key)=)[^&\\s]*", std::regex::icase};
        static const std::regex bearer{R"((Bearer\s+)[A-Za-z0-9._~+/-]+=*)", std::regex::icase};
        static const std::regex pem{
            R"(-----BEGIN [A-Z ]*PRIVATE KEY-----[\s\S]*?-----END [A-Z ]*PRIVATE KEY-----)"};
        value = std::regex_replace(value, headers, "$1 [REDACTED]");
        value = std::regex_replace(value, json, "$1\"[REDACTED]\"");
        value = std::regex_replace(value, form, "$1[REDACTED]");
        value = std::regex_replace(value, bearer, "$1[REDACTED]");
        return std::regex_replace(value, pem, "[REDACTED PRIVATE KEY]");
    }
}

auto curl_ca_bundle() -> const char*
{
    // Relative to the directory of the program, which does not change while it runs.
    static constexpr auto path = "certs/ca-bundle.crt";
    static const bool present = [] { std::error_code error; return std::filesystem::is_regular_file(path, error); }();
    return present ? path : nullptr;
}

auto http_error_log_codes_set(std::set<long> codes) -> void
{
    std::lock_guard lock{http_log_mutex};
    http_log_codes = std::move(codes);
}

auto http_error_log_matches(long code) -> bool
{
    std::lock_guard lock{http_log_mutex};
    return http_log_codes.contains(code);
}

auto parse_retry_after_header(std::string_view value, std::chrono::system_clock::time_point now)
    -> std::optional<std::chrono::seconds>
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' || value.front() == '\n'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' || value.back() == '\n'))
        value.remove_suffix(1);
    if (value.empty()) return std::nullopt;

    if (std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; }))
    {
        std::uint64_t seconds{};
        const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), seconds);
        if (ec != std::errc{} || ptr != value.data() + value.size()) return std::nullopt;
        return std::chrono::seconds{ std::min<std::uint64_t>(seconds, 86400ULL) };
    }

    const std::string text{ value };
    const auto parsed = curl_getdate(text.c_str(), nullptr);
    if (parsed == static_cast<std::time_t>(-1)) return std::nullopt;
    const auto target = std::chrono::system_clock::from_time_t(parsed);
    if (target <= now) return std::chrono::seconds{ 0 };
    const auto delta = std::chrono::duration_cast<std::chrono::seconds>(target - now);
    return std::chrono::seconds{ std::min<std::int64_t>(delta.count(), 86400) };
}

auto sanitize_drive_path(std::string_view path) -> std::string
{
    constexpr std::string_view prefix{ "/drive/v3/files/" };
    if (!path.starts_with(prefix)) return std::string{ path };
    const auto rest = path.substr(prefix.size());
    const auto end = rest.find_first_of("/?");
    const auto id = rest.substr(0, end);
    if (id.empty() || id == "generateIds") return std::string{ path };
    const auto suffix = end == std::string_view::npos ? std::string_view{} : rest.substr(end);
    return std::string{ prefix } + storage_digest(id).substr(0, 12) + std::string{ suffix };
}

auto log_http_error_exchange(long code, std::string_view request, std::string_view response,
                             std::string_view context) -> void
{
    if (!http_error_log_matches(code)) return;
    // Never log request/response bodies, query parameters, or credentials:
    // emit only sanitized method/path summaries and byte lengths.
    lgo::log_file("HTTP status summary: " + std::format("{:%FT%T}", std::chrono::system_clock::now()) +
        " status=" + std::to_string(code) + " " + std::string{context} +
        " request=[" + redact_http_secrets(std::string{request}) + "]" +
        " response=[" + redact_http_secrets(std::string{response}) + "]\n");
}

auto curl_easy_t::read_t::assign(std::string payload) -> void
{
    const bool counted{std::exchange(m_counted, false)};
    if (counted) unsent_bytes -= static_cast<std::int64_t>(size() - m_progress);
    m_payload = std::move(payload);
    m_pieces.clear();
    m_pieces_size = 0;
    seek(0);
    count(counted);
}

auto curl_easy_t::read_t::assign(std::vector<std::shared_ptr<const std::string>> pieces) -> void
{
    const bool counted{std::exchange(m_counted, false)};
    if (counted) unsent_bytes -= static_cast<std::int64_t>(size() - m_progress);
    m_payload.clear();
    m_pieces = std::move(pieces);
    m_pieces_size = 0;
    for (const auto& piece : m_pieces) m_pieces_size += piece->size();
    seek(0);
    count(counted);
}

auto curl_easy_t::read_t::seek(std::uint64_t position) -> void
{
    const auto before{m_progress};
    m_progress = std::min(position, size());
    if (m_counted) unsent_bytes += static_cast<std::int64_t>(before) - static_cast<std::int64_t>(m_progress);
    m_piece = 0;
    m_piece_offset = m_progress;
    while (m_piece < m_pieces.size() && m_piece_offset >= m_pieces[m_piece]->size())
        m_piece_offset -= m_pieces[m_piece++]->size();
}

auto curl_easy_t::read_t::count(bool value) -> void
{
    if (std::exchange(m_counted, value) == value) return;
    const auto rest{static_cast<std::int64_t>(size() - m_progress)};
    unsent_bytes += value ? rest : -rest;
}

auto curl_easy_t::read_t::unsent() -> std::uint64_t
{
    return static_cast<std::uint64_t>(std::max<std::int64_t>(0, unsent_bytes));
}

auto curl_easy_t::log_http_response() const -> void
{
    if (!http_error_log_matches(m_response_code)) return;
    std::string request{ m_verb + " " + m_host + sanitize_drive_path(m_path) +
        " (" + std::to_string(m_read->m_pieces.empty() ? request_body().size() : m_read->size()) + "B)" };
    std::string response{ "HTTP " + std::to_string(m_response_code) +
        " (" + std::to_string(m_write ? m_write->m_payload.size() : 0) + "B)" };
    if (m_retry_after)
        response += " retry-after=" + std::to_string(m_retry_after->count()) + "s";
    log_http_error_exchange(m_response_code, request, response, error_context());
}

auto curl_easy_t::capture_response_metadata() -> void
{
    m_retry_after.reset();
    m_http_version = 0;
    m_num_connects = 0;
    if (!m_interface) return;
    curl_easy_getinfo(m_interface, CURLINFO_HTTP_VERSION, &m_http_version);
    curl_easy_getinfo(m_interface, CURLINFO_NUM_CONNECTS, &m_num_connects);
    curl_header* header{};
    if (curl_easy_header(m_interface, "Retry-After", 0, CURLH_HEADER, -1, &header) == CURLHE_OK &&
        header && header->value)
    {
        m_retry_after = parse_retry_after_header(header->value);
    }
    if (!m_retry_after)
    {
        curl_off_t retry_after_sec{};
        if (curl_easy_getinfo(m_interface, CURLINFO_RETRY_AFTER, &retry_after_sec) == CURLE_OK &&
            retry_after_sec > 0)
        {
            m_retry_after = std::chrono::seconds{ std::min<curl_off_t>(retry_after_sec, 86400) };
        }
    }
}

auto curl_easy_t::error_context() const -> std::string
{
    return "interface=" + std::format("{:016x}", reinterpret_cast<std::uintptr_t>(m_interface));
}

auto curl_easy_t::get() -> curl_easy_t&
{
    thread_local curl_easy_t easy{};
    return easy;
}

curl_easy_t::curl_easy_t()
: curl_easy_t{ curl_easy_init() } {}

curl_easy_t::curl_easy_t(CURL* in)
: m_interface{ in }, m_read{ std::make_unique<read_t>() }, m_write{ std::make_unique<write_t>() }
{
    configure_transport();
}

auto curl_easy_t::configure_transport() -> void
{
    if (!m_interface) throw std::runtime_error{"Cannot create curl handle."};
    curl_easy_reset(m_interface);
    if (const auto* certificates = curl_ca_bundle())
        api_curl(curl_easy_setopt(m_interface, CURLOPT_CAINFO, certificates));
	api_curl(curl_easy_setopt(m_interface, CURLOPT_READFUNCTION, &curl_easy_t::read_callback));
	api_curl(curl_easy_setopt(m_interface, CURLOPT_READDATA, static_cast<void*>(m_read.get())));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_SEEKFUNCTION, &curl_easy_t::seek_callback));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_SEEKDATA, static_cast<void*>(m_read.get())));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_WRITEFUNCTION, &curl_easy_t::write_callback));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_WRITEDATA, static_cast<void*>(m_write.get())));
    // Verbose headers expose Bearer credentials on stderr even in Release.
    api_curl(curl_easy_setopt(m_interface, CURLOPT_VERBOSE, 0L));
    #ifdef LGO_DEBUG_CURL
    api_curl(curl_easy_setopt(m_interface, CURLOPT_DEBUGDATA, this));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_DEBUGFUNCTION, &debug_callback));
    #endif
    api_curl(curl_easy_setopt(m_interface, CURLOPT_TIMEOUT, 300L));
    // Reused requests clear the total limit above, and a healthy batch on a slow
    // uplink may legitimately exceed it. Abort only a transfer that stops moving:
    // otherwise one lost response would occupy its slot until the task ends.
    api_curl(curl_easy_setopt(m_interface, CURLOPT_LOW_SPEED_LIMIT, 1L));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_LOW_SPEED_TIME, 180L));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_CONNECTTIMEOUT, 100L));
    const auto* version = curl_version_info(CURLVERSION_NOW);
    if (version && (version->features & CURL_VERSION_HTTP2) != 0)
    {
        api_curl(curl_easy_setopt(m_interface, CURLOPT_HTTP_VERSION,
            static_cast<long>(CURL_HTTP_VERSION_2TLS)));
        api_curl(curl_easy_setopt(m_interface, CURLOPT_PIPEWAIT, 1L));
    }
    else
    {
        api_curl(curl_easy_setopt(m_interface, CURLOPT_HTTP_VERSION,
            static_cast<long>(CURL_HTTP_VERSION_1_1)));
    }
    // Contents are Base64, so compression saves a quarter of the line. Google requires
    // both the header and a user agent that contains "gzip".
    if (version && (version->features & CURL_VERSION_LIBZ) != 0)
    {
        api_curl(curl_easy_setopt(m_interface, CURLOPT_ACCEPT_ENCODING, "gzip"));
        api_curl(curl_easy_setopt(m_interface, CURLOPT_USERAGENT, "lingogoogol (gzip)"));
    }
    api_curl(curl_easy_setopt(m_interface, CURLOPT_TCP_KEEPALIVE, 1L));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_TCP_KEEPIDLE, 30L));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_TCP_KEEPINTVL, 15L));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_TCP_KEEPCNT, 4L));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_OPENSOCKETFUNCTION, &open_socket));
    return;
}

curl_easy_t::curl_easy_t(curl_easy_t &&in)
    : m_account_context{std::move(in.m_account_context)}, m_control{std::move(in.m_control)},
      m_secondary_control{std::move(in.m_secondary_control)},
      m_external_cancel{in.m_external_cancel},
      m_journal{std::move(in.m_journal)}, m_suspended{in.m_suspended}, m_checkpoint_pending{in.m_checkpoint_pending},
      m_park_on_failure{in.m_park_on_failure}, m_throw_on_pause{in.m_throw_on_pause},
      m_socket_dispatch{std::move(in.m_socket_dispatch)},
      m_sync_multi{std::move(in.m_sync_multi)},
      m_sync_pause_epoch{in.m_sync_pause_epoch}, m_verb{std::move(in.m_verb)},
      m_cache_key{std::move(in.m_cache_key)}, m_failures{in.m_failures}, m_epoch{in.m_epoch}, m_pause_epoch{in.m_pause_epoch},
      m_retry_at{in.m_retry_at}, m_deadline{in.m_deadline}, m_interface{in.m_interface}, m_host{std::move(in.m_host)},
      m_path{std::move(in.m_path)}, m_query{std::move(in.m_query)}, m_header{std::move(in.m_header)},
      m_read{std::move(in.m_read)}, m_write{std::move(in.m_write)}, m_response_code{in.m_response_code},
      m_http_version{in.m_http_version}, m_num_connects{in.m_num_connects},
      m_curl_result{in.m_curl_result}, m_retry_after{in.m_retry_after},
      m_header_curl{in.m_header_curl}
{
    in.m_interface = nullptr;
    in.m_header_curl = nullptr;
    if (m_interface && m_control)
        curl_easy_setopt(m_interface, CURLOPT_XFERINFODATA, this);
    return;
}

auto curl_easy_t::operator=(curl_easy_t&& in) -> curl_easy_t&
{
    if (this == &in) return *this;
    free();
    m_account_context = std::move(in.m_account_context);
    m_control = std::move(in.m_control);
    m_secondary_control = std::move(in.m_secondary_control);
    m_external_cancel = in.m_external_cancel;
    m_journal = std::move(in.m_journal);
    m_socket_dispatch = std::move(in.m_socket_dispatch);
    m_sync_multi = std::move(in.m_sync_multi);
    m_sync_pause_epoch = in.m_sync_pause_epoch;
    m_verb = std::move(in.m_verb);
    m_cache_key = std::move(in.m_cache_key);
    m_failures = in.m_failures;
    m_epoch = in.m_epoch;
    m_pause_epoch = in.m_pause_epoch;
    m_suspended = in.m_suspended;
    m_checkpoint_pending = in.m_checkpoint_pending;
    m_park_on_failure = in.m_park_on_failure;
    m_throw_on_pause = in.m_throw_on_pause;
    m_retry_at = in.m_retry_at;
    m_deadline = in.m_deadline;
    m_interface = in.m_interface;
    m_path = std::move(in.m_path);
    m_host = std::move(in.m_host);
    m_query = std::move(in.m_query);
    m_header = std::move(in.m_header);
    m_read = std::move(in.m_read);
    m_write = std::move(in.m_write);
    m_response_code = in.m_response_code;
    m_http_version = in.m_http_version;
    m_num_connects = in.m_num_connects;
    m_curl_result = in.m_curl_result;
    m_retry_after = in.m_retry_after;
    m_header_curl = in.m_header_curl;
    
    in.m_interface = nullptr;
    in.m_header_curl = nullptr;
    if (m_interface && m_control)
        curl_easy_setopt(m_interface, CURLOPT_XFERINFODATA, this);
    return *this;
}

curl_easy_t::~curl_easy_t()
{
    free();
    return;
}

auto curl_easy_t::free() -> void
{
    // Socket callbacks still refer to m_control until the connection cache dies.
    m_sync_multi.reset();
    //Passing in a nullptr makes curl_easy_cleanup return immediately with no action.
    curl_easy_cleanup(std::exchange(m_interface, nullptr));
    curl_slist_free_all(std::exchange(m_header_curl, nullptr));
    return;
}

auto curl_easy_t::release() -> void
{
    m_interface = nullptr;
    return;
}

auto curl_easy_t::take_transport() -> CURL*
{
    m_sync_multi.reset();
    return std::exchange(m_interface, nullptr);
}

auto curl_easy_t::bind_transport(CURL* handle) -> void
{
    if (m_interface || !handle) throw std::logic_error{"Invalid curl transport handoff."};
    m_interface = handle;
    configure_transport();
    // Reconstruct only transport options. Calling the virtual method builders
    // here would reset Google authentication retries and batch request state.
    curl_easy_t::method();
    if (m_verb == "POST")
    {
        api_curl(curl_easy_setopt(handle, CURLOPT_POST, 1L));
        api_curl(curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE,
            static_cast<curl_off_t>(m_read->size())));
    }
    else if (m_verb == "PATCH")
    {
        api_curl(curl_easy_setopt(handle, CURLOPT_UPLOAD, 1L));
        api_curl(curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, "PATCH"));
        api_curl(curl_easy_setopt(handle, CURLOPT_INFILESIZE_LARGE,
            static_cast<curl_off_t>(m_read->m_payload.size())));
    }
    else if (m_verb == "DELETE")
        api_curl(curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, "DELETE"));
    m_suspended = false;
    acknowledge_pause();
}

auto curl_easy_t::interrupted() const -> bool
{
    return m_control && (m_control->user_paused || m_control->pause_epoch != m_pause_epoch);
}

auto curl_easy_t::acknowledge_pause() -> void
{
    m_pause_epoch = m_control ? m_control->pause_epoch.load() : 0;
}

auto curl_easy_t::interface_get() const -> CURL*
{
    return m_interface;
}

curl_easy_t::operator CURL*() const
{
    return m_interface;
}

auto curl_easy_t::operator->() const -> CURL*
{
    return m_interface;
}

auto curl_easy_t::nonempty() const -> bool
{
    return m_interface;
}

curl_easy_t::operator bool() const
{
    return nonempty();
}

auto curl_easy_t::clear() -> void
{
    m_cache_key.clear();
    m_secondary_control.reset();
    m_external_cancel = nullptr;
    m_verb.clear();
    m_failures = 0;
    m_suspended = false;
    m_checkpoint_pending = false;
    m_retry_at = {};
    m_deadline = {};
    if (m_interface)
        api_curl(curl_easy_setopt(m_interface, CURLOPT_TIMEOUT_MS, 0L));
    m_host.clear();
    m_path.clear();
    m_query.clear();
    m_header.clear();
    m_response_code = 0;
    m_http_version = 0;
    m_num_connects = 0;
    m_curl_result = CURLE_OK;
    m_retry_after.reset();
    return;
}

auto curl_easy_t::host_get() const -> std::string
{
    return m_host;
}

auto curl_easy_t::host_set(std::string host) -> void
{
    m_host = host;
    return;
}

auto curl_easy_t::path_get() const -> std::string
{
    return m_path;
}

auto curl_easy_t::path_set(std::string path) -> void
{
    m_path = path;
    return;
}

auto curl_easy_t::query_get(std::string key) const -> std::string
{
    return m_query.at(key);
}

auto curl_easy_t::query_set(std::string key, std::string val) -> void
{
    m_query[key] = val;
    return;
}

auto curl_easy_t::header_get(std::string name) const -> std::string
{
    return m_header.at(name);
}

auto curl_easy_t::header_set(std::string name, std::string val) -> void
{
    m_header[name] = val;
    return;
}

auto curl_easy_t::method_get() -> void
{
    m_verb = "GET";
    m_cache_key.clear();
    m_read->assign(std::string{});
    method();
    if (m_interface)
    {
        api_curl(curl_easy_setopt(m_interface, CURLOPT_CUSTOMREQUEST, nullptr));
        api_curl(curl_easy_setopt(m_interface, CURLOPT_UPLOAD, 0L));
        //When setting CURLOPT_HTTPGET to 1, libcurl automatically sets CURLOPT_NOBODY to 0 and CURLOPT_UPLOAD to 0.
        api_curl(curl_easy_setopt(m_interface, CURLOPT_HTTPGET, 1L));
    }
    return;
}

auto curl_easy_t::method_post(std::string payload) -> void
{
    m_verb = "POST";
    m_cache_key.clear();
    method();
    m_read->assign(std::move(payload));
    configure_post();
    return;
}

auto curl_easy_t::method_post(std::vector<std::shared_ptr<const std::string>> pieces) -> void
{
    m_verb = "POST";
    m_cache_key.clear();
    method();
    m_read->assign(std::move(pieces));
    configure_post();
    return;
}

auto curl_easy_t::configure_post() -> void
{
    if (!m_interface) return;
    api_curl(curl_easy_setopt(m_interface, CURLOPT_CUSTOMREQUEST, nullptr));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_UPLOAD, 0L));
    //When setting CURLOPT_POST to 1, libcurl automatically sets CURLOPT_NOBODY and CURLOPT_HTTPGET to 0.
    api_curl(curl_easy_setopt(m_interface, CURLOPT_POST, 1L));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_POSTFIELDSIZE_LARGE,
        static_cast<curl_off_t>(m_read->size())));
}

auto curl_easy_t::method_patch(std::string payload) -> void
{
    m_verb = "PATCH";
    m_cache_key.clear();
    method();
    m_read->assign(std::move(payload));
    if (m_interface)
    {
        api_curl(curl_easy_setopt(m_interface, CURLOPT_CUSTOMREQUEST, "PATCH"));
        api_curl(curl_easy_setopt(m_interface, CURLOPT_UPLOAD, 1L));
        api_curl(curl_easy_setopt(m_interface, CURLOPT_INFILESIZE_LARGE,
            static_cast<curl_off_t>(m_read->m_payload.size())));
    }
    return;
}

auto curl_easy_t::run() -> void
{
    while (true)
	{
		run_try();
        if (valid())
        {
            break;
        }
        const auto reason = failure_reason();
        lgo::log_file
        (
            "A transfer failed in curl_easy_t::run:"
            "  current_time:" + std::format("{:%T}", std::chrono::system_clock::now()) +
            "  " + error_context() +
            // Detailed diagnostics are opt-in and redact credential fields.
            "  response_code: " + std::to_string(m_response_code) + "\n" + reason + "\n"
        );
        //Rewind the request body before retrying a failed PATCH/POST. Otherwise
        //folder publication retries send an empty body after the first attempt.
        failed(reason);
        if (m_throw_on_pause && m_control && m_control->paused)
            throw std::runtime_error{m_control->reason()};
        }
	return;
}

auto curl_easy_t::run_try() -> void
{
    if (m_interface && m_control)
        api_curl(curl_easy_setopt(m_interface, CURLOPT_XFERINFODATA, this));
    while (true)
    {
        acknowledge_pause();
        auto check_deadline = [this]
        {
            if (m_deadline != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= m_deadline)
            {
                if (m_control)
                    m_control->fail("HTTP request timed out.");
                throw std::runtime_error{"HTTP request timed out."};
            }
        };
        while (!runnable())
        {
            if (cancelled())
                throw std::runtime_error{"Task cancelled."};
            if (m_throw_on_pause && m_control && m_control->paused)
                throw std::runtime_error{m_control->reason()};
            check_deadline();
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        if (replay())
            return;
        bool prepared{};
        while (!prepared)
        {
            if (cancelled())
                throw std::runtime_error{"Task cancelled."};
            check_deadline();
            if (!runnable())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
                continue;
            }
            try
            {
                prepared = prepare();
            }
            catch (const std::exception &error)
            {
                lgo::log_file("Request preparation failed: " + std::string{error.what()} +
                    " " + error_context() + "\n");
                if (!m_control)
                    throw;
                m_control->fail(error.what());
                if (m_throw_on_pause && m_control->paused)
                    throw std::runtime_error{m_control->reason()};
            }
            if (!prepared)
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        if (interrupted()) continue;
        bool slot_acquired{};
        while (true)
        {
            if (cancelled())
                throw std::runtime_error{"Task cancelled."};
            if (interrupted())
                break;
            check_deadline();
            if (acquire_dispatch_slot())
            {
                slot_acquired = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        if (!slot_acquired) continue;
        struct dispatch_guard_t
        {
            curl_easy_t& owner;
            bool released{ false };
            auto finish(bool succeeded, bool record_feedback = true) -> void
            {
                if (!released)
                {
                    released = true;
                    owner.release_dispatch_slot(succeeded, record_feedback);
                }
            }
            ~dispatch_guard_t()
            {
                if (!released) owner.release_dispatch_slot(false, false);
            }
        } dispatch_guard{ *this };
        if (interrupted())
        {
            dispatch_guard.finish(false, false);
            continue;
        }
        if (m_deadline != std::chrono::steady_clock::time_point{})
        {
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                m_deadline - std::chrono::steady_clock::now());
            if (rem <= std::chrono::milliseconds{0})
            {
                dispatch_guard.finish(false, false);
                check_deadline();
            }
            const auto clamped = std::clamp(rem, std::chrono::milliseconds{1}, std::chrono::milliseconds{300000});
            api_curl(curl_easy_setopt(m_interface, CURLOPT_TIMEOUT_MS, static_cast<long>(clamped.count())));
        }
        else if (m_interface)
        {
            api_curl(curl_easy_setopt(m_interface, CURLOPT_TIMEOUT_MS, 0L));
        }
        m_response_code = 0;
        m_http_version = 0;
        m_num_connects = 0;
        m_curl_result = CURLE_OK;
        m_retry_after.reset();
        m_write = std::make_unique<write_t>();
        api_curl(curl_easy_setopt(m_interface, CURLOPT_WRITEDATA, static_cast<void*>(m_write.get())));
        try
        {
            if (!m_control)
            {
                const CURLcode res{ curl_easy_perform(m_interface) };
                if (res != CURLE_OK)
                {
                    m_curl_result = res;
                    api_curl(res);
                }
            }
            else
            {
                // Preparation and publication run on their own threads. Drive a
                // local multi so user pause can abort in-flight chunk/preparation I/O;
                // sleeping in a curl callback would prevent cancellation/polling.
                // A quick Pause/Continue also invalidates cached connections
                // after a completed request; never reuse a shutdown socket.
                if (m_sync_multi && m_sync_pause_epoch != m_pause_epoch)
                    m_sync_multi.reset();
                if (!m_sync_multi)
                {
                    m_sync_multi.reset(curl_multi_init());
                    m_sync_pause_epoch = m_pause_epoch;
                }
                auto* multi{m_sync_multi.get()};
                if (!multi)
                    throw std::runtime_error{"Cannot create controlled curl multi."};
                auto checked = [](CURLMcode result)
                {
                    if (result != CURLM_OK)
                        throw lgo::error_t{curl_multi_strerror(result)};
                };
                checked(curl_multi_add_handle(multi, m_interface));
                bool aborted{};
                bool finished{};
                CURLcode result{CURLE_OK};
                try
                {
                    int running{1};
                    while (running && !cancelled() && !interrupted())
                    {
                        checked(curl_multi_perform(multi, &running));
                        if (running)
                        {
                            if (m_deadline != std::chrono::steady_clock::time_point{} &&
                                std::chrono::steady_clock::now() >= m_deadline)
                            {
                                result = CURLE_OPERATION_TIMEDOUT;
                                break;
                            }
                            checked(curl_multi_poll(multi, nullptr, 0, 5, nullptr));
                        }
                    }
                    aborted = interrupted();
                    int remaining{};
                    while (auto* message{curl_multi_info_read(multi, &remaining)})
                        if (message->msg == CURLMSG_DONE)
                        {
                            result = message->data.result;
                            finished = true;
                        }
                }
                catch (...)
                {
                    curl_multi_remove_handle(multi, m_interface);
                    throw;
                }
                checked(curl_multi_remove_handle(multi, m_interface));
                if (aborted && !(finished && result == CURLE_OK))
                {
                    // Intentional abort is not a network/authentication failure.
                    dispatch_guard.finish(false, false);
                    suspend_sync_pending();
                    m_response_code = 0;
                    // No active transfer or idle connection is retained while paused.
                    m_sync_multi.reset();
                    acknowledge_pause();
                    continue;
                }
                if (cancelled())
                    throw std::runtime_error{"Task cancelled."};
                if (result != CURLE_OK)
                {
                    m_curl_result = result;
                    api_curl(result);
                }
            }
		    api_curl(curl_easy_getinfo(m_interface, CURLINFO_RESPONSE_CODE, &m_response_code));
            capture_response_metadata();
        }
        catch (lgo::error_t error)
        {
            dispatch_guard.finish(false, true);
            lgo::log_file(std::string{ error.what() } + " " + error_context() + "\n");
            if (m_deadline != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= m_deadline)
            {
                if (m_control) m_control->fail("HTTP request timed out.");
                throw std::runtime_error{"HTTP request timed out."};
            }
            //A connection failure can also leave a partially consumed request body.
            failed("Network connection failed.");
            continue;
        }
        log_http_response();
        parse();
        dispatch_guard.finish(valid(), true);
        break;
    }
    if (valid())
    {
        flush_confirmed();
        checkpoint();
        mark_checkpoint_pending(false);
    }
    return;
}

auto curl_easy_t::prepare() -> bool { return true; }

auto curl_easy_t::parse() -> void {}

auto curl_easy_t::valid() -> bool
{
    return m_response_code >= 200 && m_response_code < 300;
}

auto curl_easy_t::failure_reason() const -> std::string
{
    return "HTTP request failed (status " + std::to_string(m_response_code) + ").";
}

auto curl_easy_t::error_class() const -> http_error_class_t
{
    if (m_curl_result != CURLE_OK)
    {
        switch (m_curl_result)
        {
            case CURLE_URL_MALFORMAT:
            case CURLE_SSL_CERTPROBLEM:
            case CURLE_SSL_CIPHER:
            case CURLE_PEER_FAILED_VERIFICATION:
            case CURLE_SSL_CACERT_BADFILE:
            case CURLE_SSL_ISSUER_ERROR:
                return http_error_class_t::permanent_client;
            default:
                return http_error_class_t::transient_server;
        }
    }
    if (m_response_code >= 200 && m_response_code < 300) return http_error_class_t::ok;
    if (m_response_code == 401) return http_error_class_t::auth_rejected;
    if (m_response_code == 429) return http_error_class_t::rate_limited;
    if (m_response_code == 408 || (m_response_code >= 500 && m_response_code < 600))
        return http_error_class_t::transient_server;
    if (m_response_code >= 400 && m_response_code < 500)
        return http_error_class_t::permanent_client;
    return http_error_class_t::transient_server;
}

auto curl_easy_t::retry_after() const -> std::optional<std::chrono::seconds>
{
    return m_retry_after;
}

auto curl_easy_t::acquire_dispatch_slot() -> bool
{
    return true;
}

auto curl_easy_t::release_dispatch_slot(bool, bool) -> void
{
}

auto curl_easy_t::pending_verification() const -> bool
{
    return false;
}

auto curl_easy_t::resume() -> void
{
    m_read->seek(0);
    m_write->m_progress = 0;
    m_write->m_payload.clear();
    m_curl_result = CURLE_OK;
    m_retry_after.reset();
    return;
}

auto curl_easy_t::suspend_sync_pending() -> void
{
    curl_easy_t::resume();
}

auto curl_easy_t::payload() -> std::string
{
    return m_write->m_payload;
}

auto curl_easy_t::debug_callback(CURL*, curl_infotype type, char*, std::size_t size, void*) -> int
{
    std::string type_str{ "unknown" };
    switch (type)
    {
        case CURLINFO_TEXT:
            type_str = "text";
            break;
        case CURLINFO_HEADER_OUT:
            type_str = "header_out";
            break;
        default:
            break;
    }
    lgo::log_file("curl_easy_t::debug_callback: type=" + type_str + " bytes=" + std::to_string(size) + "\n");
    return 0;
}

auto curl_easy_t::read_callback(char* dest, std::size_t, std::size_t size, void* src_void) -> std::size_t
{
    auto src{ static_cast<read_t*>(src_void) };
    if (!src->m_pieces.empty())
    {
        std::size_t copied{};
        while (copied < size && src->m_piece < src->m_pieces.size())
        {
            const auto& piece{ *src->m_pieces[src->m_piece] };
            const auto count{ std::min(size - copied, static_cast<std::size_t>(piece.size() - src->m_piece_offset)) };
            std::memcpy(dest + copied, piece.data() + src->m_piece_offset, count);
            copied += count;
            src->m_piece_offset += count;
            if (src->m_piece_offset == piece.size())
            {
                ++src->m_piece;
                src->m_piece_offset = 0;
            }
        }
        src->m_progress += copied;
        if (src->m_counted) unsent_bytes -= static_cast<std::int64_t>(copied);
        return copied;
    }
    size = std::min(size, static_cast<std::size_t>(src->m_payload.size() - src->m_progress));
    if (size)
    {
        std::memcpy(dest, src->m_payload.data() + src->m_progress, size);
        src->m_progress += size;
        if (src->m_counted) unsent_bytes -= static_cast<std::int64_t>(size);
    }
    return size;
}

auto curl_easy_t::seek_callback(void* read_void, curl_off_t offset, int origin) -> int
{
    auto read{ static_cast<read_t*>(read_void) };
    auto position{ static_cast<std::int64_t>(offset) };
    switch (origin)
    {
        case SEEK_SET:
        {
            break;
        }
        case SEEK_CUR:
        {
            position += static_cast<std::int64_t>(read->m_progress);
            break;
        }
        case SEEK_END:
        {
            position += static_cast<std::int64_t>(read->size());
            break;
        }
        default:
        {
            throw;
        }
    }
    read->seek(static_cast<std::uint64_t>(std::max<std::int64_t>(0, position)));
    return CURL_SEEKFUNC_OK;
}

auto curl_easy_t::write_callback(char* src, std::size_t, std::size_t size, void* dest_void) -> std::size_t
{
    auto dest{ static_cast<write_t*>(dest_void) };
    dest->m_payload.append(src, size);
    return size;
}

auto curl_easy_t::method() -> void
{
    if (!m_interface) return;
    //Set URL.
    std::string url{ m_host + m_path };
	if (!m_query.empty())
	{
		auto i{ m_query.begin() };
		url += "?" + i->first + "=" + i->second;
		++i;
		for (; i != m_query.end(); ++i)
        {
			url += "&" + i->first + "=" + i->second;
		}
	}
    api_curl(curl_easy_setopt(m_interface, CURLOPT_URL, url.c_str()));

    //Set headers.
    //Passing in a nullptr in makes curl_slist_free_all return immediately with no action.
    curl_slist_free_all(m_header_curl);
    m_header_curl = nullptr;
    for (auto i : m_header)
    {
        m_header_curl = curl_slist_append(m_header_curl, (i.first + ": " + i.second).c_str());
    }
    if ((m_verb == "POST" || m_verb == "PATCH") && !m_header.contains("Expect") && !m_header.contains("expect"))
    {
        m_header_curl = curl_slist_append(m_header_curl, "Expect:");
    }
    api_curl(curl_easy_setopt(m_interface, CURLOPT_HTTPHEADER, m_header_curl));
    return;
}

auto curl_easy_t::method_delete() -> void
{
    method_get();
    m_verb = "DELETE";
    if (m_interface)
        api_curl(curl_easy_setopt(m_interface, CURLOPT_CUSTOMREQUEST, "DELETE"));
}
auto curl_easy_t::update_socket_hooks() -> void
{
    if (!m_interface) return;
    if (!m_control && !m_secondary_control)
    {
        api_curl(curl_easy_setopt(m_interface, CURLOPT_OPENSOCKETFUNCTION, &open_socket));
        api_curl(curl_easy_setopt(m_interface, CURLOPT_CLOSESOCKETFUNCTION, nullptr));
        api_curl(curl_easy_setopt(m_interface, CURLOPT_NOPROGRESS, 1L));
        return;
    }
    if (!m_socket_dispatch) m_socket_dispatch = std::make_unique<socket_dispatch_t>();
    m_socket_dispatch->primary = m_control ? m_control : m_secondary_control;
    m_socket_dispatch->secondary = (m_control && m_secondary_control && m_control != m_secondary_control)
        ? m_secondary_control
        : nullptr;
    api_curl(curl_easy_setopt(
        m_interface, CURLOPT_OPENSOCKETFUNCTION,
        +[](void* context, curlsocktype, curl_sockaddr* address) -> curl_socket_t
        {
            auto* dispatch = static_cast<socket_dispatch_t*>(context);
            const auto sock = dispatch->primary->socket_open(address->family, address->socktype, address->protocol);
            if (sock == static_cast<std::uintptr_t>(-1))
                return static_cast<curl_socket_t>(sock);
            network_pin(sock, &address->addr);
            if (dispatch->secondary)
            {
                bool already_cancelled{};
                {
                    std::unique_lock lock{ dispatch->secondary->mutex };
                    already_cancelled = dispatch->secondary->cancelled;
                    if (!already_cancelled) dispatch->secondary->sockets.insert(sock);
                }
                if (already_cancelled)
                {
                    dispatch->primary->socket_close(sock);
                    return static_cast<curl_socket_t>(-1);
                }
            }
            return static_cast<curl_socket_t>(sock);
        }));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_OPENSOCKETDATA, m_socket_dispatch.get()));
    api_curl(curl_easy_setopt(
        m_interface, CURLOPT_CLOSESOCKETFUNCTION, +[](void* context, curl_socket_t socket) -> int
        {
            auto* dispatch = static_cast<socket_dispatch_t*>(context);
            if (dispatch->secondary)
            {
                std::unique_lock lock{ dispatch->secondary->mutex };
                dispatch->secondary->sockets.erase(socket);
            }
            return dispatch->primary->socket_close(socket);
        }));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_CLOSESOCKETDATA, m_socket_dispatch.get()));
    api_curl(curl_easy_setopt(
        m_interface, CURLOPT_XFERINFOFUNCTION,
        +[](void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int
        { return context && static_cast<curl_easy_t*>(context)->cancelled() ? 1 : 0; }));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_XFERINFODATA, this));
    api_curl(curl_easy_setopt(m_interface, CURLOPT_NOPROGRESS, 0L));
}
auto curl_easy_t::set_secondary_control(std::shared_ptr<request_control_t> control) -> void
{
    m_secondary_control = std::move(control);
    update_socket_hooks();
}
auto curl_easy_t::control_set(std::shared_ptr<request_control_t> control) -> void
{
    // Close cached sockets before releasing the callback context that opened
    // them. An easy may be reused with another task/account on its next request.
    if (control != m_control)
        m_sync_multi.reset();
    m_control = std::move(control);
    m_epoch = m_control ? m_control->epoch.load() : 0;
    acknowledge_pause();
    update_socket_hooks();
}
auto curl_easy_t::runnable() -> bool
{
    if (m_control)
    {
        if (m_epoch != m_control->epoch)
        {
            m_epoch = m_control->epoch;
            m_failures = 0;
            m_retry_at = {};
            if (!has_pending_checkpoint())
                manual_retry();
        }
        if (m_control->cancelled || m_control->paused || m_control->user_paused)
            return false;
    }
    return std::chrono::steady_clock::now() >= m_retry_at;
}

auto curl_easy_t::manual_retry() -> void
{
    resume();
}
auto curl_easy_t::authentication_failure() const -> bool
{
    return m_response_code == 401;
}
auto curl_easy_t::failed(std::string reason) -> void
{
    const bool auth{authentication_failure()};
    const auto cls{error_class()};
    const auto server_retry_after{retry_after()};
    const bool verifying{pending_verification()};
    try
    {
        resume();
    }
    catch (const std::exception &error)
    {
        if (!m_control)
            throw;
        m_control->fail(error.what());
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_deadline != std::chrono::steady_clock::time_point{} && now >= m_deadline)
    {
        auto msg = reason + " (timeout deadline reached)";
        if (m_control)
            m_control->fail(std::move(msg));
        else
            throw std::runtime_error{std::move(msg)};
        return;
    }
    if (!auth)
    {
        if (verifying)
        {
            m_retry_at = {};
            return;
        }
        if (cls == http_error_class_t::permanent_client || cls == http_error_class_t::quota_exhausted)
        {
            if (m_control)
                m_control->fail(std::move(reason));
            else
                throw std::runtime_error{std::move(reason)};
            return;
        }
        if (server_retry_after && *server_retry_after > std::chrono::seconds{300})
        {
            auto timeout_msg = reason + " (Retry-After " + std::to_string(server_retry_after->count()) + "s exceeds budget)";
            if (m_control)
                m_control->fail(std::move(timeout_msg));
            else
                throw std::runtime_error{std::move(timeout_msg)};
            return;
        }
        const int limit{m_control ? m_control->retry_limit.load() : -1};
        if (limit >= 0 && m_failures >= static_cast<unsigned>(limit))
        {
            if (m_control)
                m_control->fail(std::move(reason));
            else
                throw std::runtime_error{std::move(reason)};
        }
        else
        {
            const auto base_ms = std::chrono::milliseconds{ (1ULL << std::min<unsigned>(m_failures, 6u)) * 1000ULL };
            thread_local std::mt19937_64 rng{ std::random_device{}() };
            const auto jitter_max = static_cast<std::uint64_t>(base_ms.count() / 2);
            const auto jitter_ms = jitter_max
                ? std::chrono::milliseconds{ std::uniform_int_distribution<std::uint64_t>{ 0, jitter_max }(rng) }
                : std::chrono::milliseconds{ 0 };
            auto backoff = std::min(base_ms + jitter_ms, std::chrono::milliseconds{ 180000 });
            if (server_retry_after)
            {
                const auto server_ms = std::chrono::duration_cast<std::chrono::milliseconds>(*server_retry_after);
                if (server_ms > backoff) backoff = server_ms;
            }
            auto retry_at = now + backoff;
            if (m_deadline != std::chrono::steady_clock::time_point{} && retry_at > m_deadline)
                retry_at = m_deadline;
            if (m_failures < std::numeric_limits<unsigned>::max()) ++m_failures;
            m_retry_at = retry_at;
        }
    }
}
auto curl_easy_t::request_body() const -> const std::string&
{
    return m_read->m_payload;
}

auto curl_easy_t::replay() -> bool
{
    if (!m_journal)
        return false;
    if (m_cache_key.empty())
    {
        std::string request{m_verb + " " + m_host + m_path + "\n"};
        for (const auto &[name, value] : m_query)
            request += name + "=" + value + "\n";
        request += request_body();
        m_cache_key = storage_digest(request);
    }
    if (auto saved{m_journal->response(m_cache_key)})
    {
        restore_response(*saved);
        return true;
    }
    return false;
}
auto curl_easy_t::checkpoint() -> void
{
    if (m_journal && !m_cache_key.empty())
        m_journal->response(m_cache_key, saved_response());
}
auto curl_easy_t::saved_response() -> std::string
{
    return nlohmann::json{{"status", m_response_code}, {"body", m_write->m_payload}}.dump();
}
auto curl_easy_t::restore_response(std::string_view value) -> void
{
    const auto saved = nlohmann::json::parse(value);
    m_response_code = saved.at("status").get<long>();
    m_write->m_payload = saved.at("body").get<std::string>();
    parse();
    if (!valid())
        throw std::runtime_error{"Invalid saved HTTP response."};
}
