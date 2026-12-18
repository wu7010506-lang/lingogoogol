module;
#include <nlohmann/json.hpp>
#ifdef LGO_HAVE_ZLIB
#include <zlib.h>
#endif
module storage.google.batch;

import std;

import external.curl;

import lgo.dev.error;
import lgo.io.file;

import storage.http;
import storage.google.easy;

namespace
{
    std::atomic_bool batch_gzip{};

    auto make_verify_get_request(const blob_create_verify_t& verify) -> http_request_t
    {
        http_request_t req;
        req.host_set(google_easy_t::default_api_host());
        req.path_set("/drive/v3/files/" + verify.id);
        req.query_set("fields", "id,name,description,spaces,trashed,appProperties");
        req.method_set("GET");
        return req;
    }

    // Gives an existing blob the content that the request wanted to create.
    auto make_replace_request(const http_request_t& create, const std::string& id) -> http_request_t
    {
        auto blob = nlohmann::json::parse(create.body_get());
        blob.erase("id");
        blob.erase("parents");
        http_request_t req;
        req.host_set(google_easy_t::default_api_host());
        req.path_set("/drive/v3/files/" + id);
        req.query_set("fields", "id");
        req.header_set("Content-Type", "application/json; charset=UTF-8");
        req.method_set("PATCH");
        req.body_set(blob.dump());
        return req;
    }

    auto method_units(std::string_view verb) -> std::uint64_t
    {
        return verb == "POST" || verb == "PATCH" || verb == "DELETE" ? 50 : 5;
    }

    // The same rule as for a single request in storage/google/easy/.cpp: a 403
    // rateLimitExceeded is Drive's limit for the one user that was refused ("The user
    // has reached Google Drive API's maximum request rate"); only the project's quota
    // holds back all of its accounts.
    auto rate_limit_project_wide(long status, std::string_view reason) -> bool
    {
        return (status == 429 && (reason.empty() || reason == "rateLimitExceeded")) ||
               reason == "dailyLimitExceeded" || reason == "sharingRateLimitExceeded";
    }

    auto class_priority(http_error_class_t cls) -> int
    {
        switch (cls)
        {
            case http_error_class_t::ok: return 0;
            case http_error_class_t::transient_server: return 1;
            case http_error_class_t::rate_limited: return 2;
            case http_error_class_t::auth_rejected: return 3;
            case http_error_class_t::permanent_client: return 4;
            case http_error_class_t::quota_exhausted: return 5;
        }
        return 0;
    }

    // Prepared sections embed the boundary, so it is the same for every envelope.
    constexpr std::string_view prepared_boundary{"+"};
    std::atomic_uint64_t prepared_serial{std::uint64_t{1} << 32};

    auto section_text(std::uint64_t id, const std::string& content) -> std::string
    {
        std::string text;
        text.reserve(content.size() + 128);
        text.append("--").append(prepared_boundary).append("\r\n")
            .append("Content-Type: application/http\r\n")
            .append("Content-Transfer-Encoding: binary\r\n")
            .append("Content-ID: ").append(std::to_string(id)).append("\r\n\r\n")
            .append(content).append("\r\n");
        return text;
    }

    struct section_t
    {
        std::shared_ptr<const std::string> wire;
        std::uint32_t crc{};
        std::uint64_t size{};
    };

    #ifdef LGO_HAVE_ZLIB
    auto deflate_section(std::string_view text) -> section_t
    {
        // Content is random letters and digits, where matching earlier text gains nothing:
        // Huffman coding alone is smaller and four times faster than the default strategy.
        struct deflater_t
        {
            z_stream stream{};
            deflater_t()
            {
                if (deflateInit2(&stream,1,Z_DEFLATED,-15,8,Z_HUFFMAN_ONLY)!=Z_OK)
                    throw std::runtime_error{"Cannot initialize batch gzip."};
            }
            ~deflater_t() { deflateEnd(&stream); }
        };
        thread_local deflater_t deflater;
        auto& stream{deflater.stream};
        if (text.size()>std::numeric_limits<uInt>::max()/2 || deflateReset(&stream)!=Z_OK)
            throw std::runtime_error{"Cannot gzip batch section."};
        std::string out(deflateBound(&stream,static_cast<uLong>(text.size()))+64,'\0');
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(text.data()));
        stream.avail_in = static_cast<uInt>(text.size());
        stream.next_out = reinterpret_cast<Bytef*>(out.data());
        stream.avail_out = static_cast<uInt>(out.size());
        // A full flush ends on a byte boundary and drops all history, which makes
        // the section independent of its neighbours.
        if (deflate(&stream,Z_FULL_FLUSH)!=Z_OK || stream.avail_in || !stream.avail_out)
            throw std::runtime_error{"Cannot gzip batch section."};
        out.resize(out.size()-stream.avail_out);
        out.shrink_to_fit();
        return {std::make_shared<const std::string>(std::move(out)),
                static_cast<std::uint32_t>(crc32_z(0,reinterpret_cast<const Bytef*>(text.data()),text.size())),
                text.size()};
    }

    auto inflate_section(std::string_view wire, std::uint64_t size) -> std::string
    {
        std::string out(size,'\0');
        z_stream stream{};
        if (inflateInit2(&stream,-15)!=Z_OK) throw std::runtime_error{"Cannot read batch section."};
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(wire.data()));
        stream.avail_in = static_cast<uInt>(wire.size());
        stream.next_out = reinterpret_cast<Bytef*>(out.data());
        stream.avail_out = static_cast<uInt>(out.size());
        const auto status = inflate(&stream,Z_SYNC_FLUSH);
        const bool complete = (status==Z_OK || status==Z_BUF_ERROR) && !stream.avail_out;
        inflateEnd(&stream);
        if (!complete) throw std::runtime_error{"Cannot read batch section."};
        return out;
    }

    auto gzip_body(const std::string& body) -> std::string
    {
        // Batch bodies are bounded; do not silently truncate zlib's uInt input.
        if (body.size()>std::numeric_limits<uInt>::max())
            throw std::runtime_error{"Batch body exceeds zlib input limit."};
        z_stream stream{};
        if (deflateInit2(&stream,1,Z_DEFLATED,15+16,8,Z_DEFAULT_STRATEGY)!=Z_OK)
            throw std::runtime_error{"Cannot initialize batch gzip."};
        struct end_t { z_stream* stream; ~end_t() { deflateEnd(stream); } } end{&stream};
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(body.data()));
        stream.avail_in = static_cast<uInt>(body.size());
        std::string result;
        std::array<char,16384> buffer;
        int status{};
        do
        {
            stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
            stream.avail_out = static_cast<uInt>(buffer.size());
            status = deflate(&stream,Z_FINISH);
            if (status!=Z_OK && status!=Z_STREAM_END)
                throw std::runtime_error{"Cannot gzip batch body."};
            result.append(buffer.data(),buffer.size()-stream.avail_out);
        } while (status!=Z_STREAM_END);
        return result;
    }
    #endif
}

auto google_batch_t::gzip_available() -> bool
{
    #ifdef LGO_HAVE_ZLIB
    return true;
    #else
    return false;
    #endif
}

auto google_batch_t::gzip_enabled_set(bool enabled) -> void
{
    batch_gzip = enabled && gzip_available();
    if (!gzip_available())
        lgo::log_file("batch_gzip disabled: this build has no ZLIB; sending uncompressed batch bodies.\n");
}

google_batch_t::google_batch_t()
: google_easy_t{} {}

google_batch_t::google_batch_t(curl_easy_t&& easy)
: google_easy_t{ std::move(easy) }
{
    boundary_set("+");
    return;
}

auto google_batch_t::size() const -> std::uint64_t
{
    return m_part.size();
}

auto google_batch_t::clear() -> void
{
    google_easy_t::clear();
    m_part.clear();
    m_id_current = 0;
    m_auth_rejected = false;
    m_direct = false;
    m_gzip = false;
    m_body.clear();
    m_pieces.clear();
    m_failure.clear();
    m_batch_error_class = http_error_class_t::ok;
    m_batch_error_reason.clear();
    m_batch_retry_after.reset();
    m_had_rate_limit = false;
    m_had_project_rate_limit = false;
    m_had_project_quota_exhausted = false;
    m_had_account_quota_exhausted = false;
    m_account_quota_reason.clear();
    m_had_auth_error = false;
    m_had_write_success = false;
    m_had_verify_transition = false;
    m_precheck_evaluated = false;
    m_last_attempt_units = 0;
    return;
}

auto google_batch_t::path_set(std::string path) -> void
{
    google_easy_t::path_set("/batch" + static_cast<std::string>(path));
    return;
}

auto google_batch_t::boundary_get() const -> std::string
{
    return m_boundary;
}

auto google_batch_t::boundary_set(std::string boundary) -> void
{
    m_boundary = boundary;
    return;
}

auto google_batch_t::part_count() -> std::uint64_t
{
    return m_part.size();
}

auto google_batch_t::request_add() -> std::uint64_t
{
    m_part[m_id_current] = part_t{};
    m_part[m_id_current].m_request.host_set(default_api_host());
    return m_id_current++;
}

auto google_batch_t::request_add_handle() -> http_request_t&
{
    return request_get(request_add());
}

auto google_batch_t::request_get(std::uint64_t id) -> http_request_t&
{
    return m_part[id].m_request;
}

auto google_batch_t::response_get(std::uint64_t id) -> http_response_t&
{
    return m_part[id].m_response;
}

auto google_batch_t::set_part_create_verify(std::uint64_t id, blob_create_verify_t verify) -> void
{
    m_part.at(id).m_create_verify = std::move(verify);
}

auto google_batch_t::copy_part_from(const google_batch_t& source, std::uint64_t source_id) -> std::uint64_t
{
    const auto& src = source.m_part.at(source_id);
    // A prepared section already carries its Content-ID.
    const auto new_id = src.m_prepared ? part_add(src.m_prepared) : request_add();
    auto& dst = m_part.at(new_id);
    dst = src;
    return new_id;
}

auto google_batch_part_t::body() const -> std::string
{
    #ifdef LGO_HAVE_ZLIB
    if (deflated) return inflate_section(*wire, size).substr(body_begin, body_size);
    #endif
    return wire->substr(body_begin, body_size);
}

auto google_batch_part_t::request() const -> http_request_t
{
    auto result = head;
    result.body_set(body());
    return result;
}

auto google_batch_t::part_make(http_request_t request, std::optional<blob_create_verify_t> verify,
                               blob_compare_t compare)
    -> std::shared_ptr<const google_batch_part_t>
{
    auto part = std::make_shared<google_batch_part_t>();
    part->id = prepared_serial.fetch_add(1, std::memory_order_relaxed);
    part->units = method_units(request.method_get());
    part->verify = std::move(verify);
    part->compare = compare;
    auto text = section_text(part->id, request.to_str());
    part->body_size = request.body_get().size();
    part->body_begin = text.size() - 2 - part->body_size;
    request.body_set({});
    part->head = std::move(request);
    #ifdef LGO_HAVE_ZLIB
    if (batch_gzip.load())
    {
        auto section = deflate_section(text);
        part->wire = std::move(section.wire);
        part->crc = section.crc;
        part->size = section.size;
        part->deflated = true;
        return part;
    }
    #endif
    part->size = text.size();
    part->wire = std::make_shared<const std::string>(std::move(text));
    return part;
}

auto google_batch_t::part_add(std::shared_ptr<const google_batch_part_t> part) -> std::uint64_t
{
    const auto id = part->id;
    auto& target = m_part[id];
    target = part_t{};
    target.m_request = part->head;
    target.m_create_verify = part->verify;
    target.m_prepared = std::move(part);
    return id;
}

auto google_batch_t::response_allow_missing(std::uint64_t id) -> void
{
    m_part.at(id).m_allow_missing = true;
}

auto google_batch_t::configure_direct_request(const http_request_t& request) -> void
{
    m_path = request.path_get();
    m_query.clear();
    for (const auto& [name, value] : request.queries()) m_query[name] = value;
    m_header.clear();
    for (const auto& [name, value] : request.headers()) m_header[name] = value;
    const auto verb_str = request.method_get();
    if (verb_str == "GET") curl_easy_t::method_get();
    else if (verb_str == "PATCH") curl_easy_t::method_patch(request.body_get());
    else if (verb_str == "DELETE") curl_easy_t::method_delete();
    else if (verb_str == "POST") curl_easy_t::method_post(request.body_get());
    else throw std::logic_error{"Unsupported direct request method."};
}

auto google_batch_t::estimated_quota_units() const -> std::uint64_t
{
    if (m_last_attempt_units > 0) return m_last_attempt_units;
    if (m_direct) return google_easy_t::estimated_quota_units();
    std::uint64_t sum{};
    for (const auto& [unused, part] : m_part)
    {
        if (part.m_valid || part.m_verify_permanent_fail) continue;
        const bool reads = part.m_verify_phase == create_verify_phase_t::precheck_get ||
                           part.m_verify_phase == create_verify_phase_t::conflict_get;
        sum += reads ? 5 : method_units(part.m_request.method_get());
    }
    return sum;
}

auto google_batch_t::part_request(const part_t& part) -> http_request_t
{
    const auto phase = part.m_create_verify ? part.m_verify_phase : create_verify_phase_t::none;
    if (phase == create_verify_phase_t::precheck_get || phase == create_verify_phase_t::conflict_get)
        return make_verify_get_request(*part.m_create_verify);
    auto request = part.m_prepared ? part.m_prepared->request() : part.m_request;
    return phase == create_verify_phase_t::replace ? make_replace_request(request, part.m_create_verify->id) : request;
}

auto google_batch_t::method_post() -> void
{
    if (!size())
    {
        throw;
    }

    m_direct = false;
    m_gzip = batch_gzip.load() && m_host==default_api_host() && m_path=="/batch/drive/v3";
    if (std::ranges::any_of(m_part, [](const auto& entry) { return entry.second.m_prepared != nullptr; }))
        m_boundary = prepared_boundary;
    m_header.erase("Content-Encoding");
    m_header.erase("Content-Length");
    body_generate();
    header_set("Content-Type", "multipart/mixed; boundary=" + m_boundary);

    if (m_pieces.empty()) curl_easy_t::method_post(body_payload());
    else curl_easy_t::method_post(std::move(m_pieces));
    return;
}

auto google_batch_t::body_refresh() -> void
{
    m_header.erase("Content-Encoding");
    body_generate();
    // The method remains POST. Replacing just the pending body preserves the
    // authentication retry budget; method_post() would start a new request.
    if (m_pieces.empty()) m_read->assign(body_payload());
    else m_read->assign(std::move(m_pieces));
    if (m_interface)
        api_curl(curl_easy_setopt(m_interface, CURLOPT_POSTFIELDSIZE_LARGE,
            static_cast<curl_off_t>(m_read->size())));
}

auto google_batch_t::method_single() -> void
{
    if (m_part.size()!=1) throw std::logic_error{"A direct request requires exactly one part."};
    m_direct = true;
    const auto request = part_request(m_part.begin()->second);
    configure_direct_request(request);
    m_last_attempt_units = method_units(request.method_get());
}

auto google_batch_t::evaluate_replay_journal() -> bool
{
    bool any_durable{};
    for (const auto& [unused, part] : m_part)
    {
        if (part.m_create_verify && part.m_create_verify->durable_reservation)
        {
            any_durable = true;
            break;
        }
    }
    if (!any_durable || !m_journal) return false;

    bool changed{};
    std::vector<blob_create_verify_t> new_intents;
    std::vector<std::uint64_t> confirmed_ids;
    std::vector<std::uint64_t> precheck_ids;
    const bool first_eval = !m_precheck_evaluated;

    for (auto& [part_id, part] : m_part)
    {
        if (!part.m_create_verify || !part.m_create_verify->durable_reservation || part.m_valid)
            continue;
        const auto& verify = *part.m_create_verify;
        if (first_eval)
        {
            if (const auto stored = m_journal->create_intent(verify.id);
                stored && *stored != verify)
            {
                throw std::runtime_error{"Saved upload verification fingerprint changed."};
            }
        }
        if (m_journal->is_blob_confirmed(verify.id))
        {
            confirmed_ids.push_back(part_id);
            continue;
        }
        if (first_eval)
        {
            if (m_journal->has_restored_create_intent(verify.id))
                precheck_ids.push_back(part_id);
            else
                new_intents.push_back(verify);
        }
    }
    if (!new_intents.empty()) m_journal->record_create_intents(new_intents);
    for (const auto part_id : confirmed_ids)
    {
        auto& part = m_part.at(part_id);
        part.m_valid = true;
        part.m_verify_phase = create_verify_phase_t::none;
        part.m_response = http_response_t{"HTTP/1.1 200 OK\r\n\r\n{\"id\":\"" + part.m_create_verify->id + "\"}"};
        changed = true;
    }
    for (const auto part_id : precheck_ids)
    {
        auto& part = m_part.at(part_id);
        part.m_verify_phase = create_verify_phase_t::precheck_get;
        changed = true;
    }
    m_precheck_evaluated = true;

    bool all_valid{true};
    for (const auto& [unused, part] : m_part)
    {
        if (!part.m_valid)
        {
            all_valid = false;
            break;
        }
    }
    if (all_valid)
    {
        m_response_code = 200;
        return true;
    }
    if (changed)
    {
        if (m_direct)
        {
            const auto saved = auth_retries();
            method_single();
            auth_retries_set(saved);
        }
        else body_refresh();
    }
    return false;
}

auto google_batch_t::replay() -> bool
{
    bool any_durable{};
    for (const auto& [unused, part] : m_part)
    {
        if (part.m_create_verify && part.m_create_verify->durable_reservation)
        {
            any_durable = true;
            break;
        }
    }
    if (any_durable)
        return evaluate_replay_journal();
    return curl_easy_t::replay();
}

auto google_batch_t::checkpoint() -> void
{
    bool any_durable{};
    for (const auto& [unused, part] : m_part)
    {
        if (part.m_create_verify && part.m_create_verify->durable_reservation)
        {
            any_durable = true;
            break;
        }
    }
    if (any_durable)
    {
        flush_confirmed();
        return;
    }
    curl_easy_t::checkpoint();
}

auto google_batch_t::run_clear_if_full() -> void
{
    if (size() >= 100)
    {
        run();
        clear();
    }
    return;
}

auto google_batch_t::parse() -> void
{
    m_auth_rejected = false;
    m_failure.clear();
    m_batch_error_class = http_error_class_t::ok;
    m_batch_error_reason.clear();
    m_batch_retry_after.reset();
    m_had_rate_limit = false;
    m_had_project_rate_limit = false;
    m_had_project_quota_exhausted = false;
    m_had_account_quota_exhausted = false;
    m_account_quota_reason.clear();
    m_had_auth_error = false;
    m_had_write_success = false;
    m_had_verify_transition = false;

    std::map<std::string, std::size_t> failures;
    auto record_failure_class = [&](http_error_class_t cls, const std::string& reason, long code,
                                    std::optional<std::chrono::seconds> part_ra, bool write_op)
    {
        if (cls == http_error_class_t::ok)
        {
            if (write_op) m_had_write_success = true;
            return;
        }
        if (cls == http_error_class_t::auth_rejected)
        {
            m_auth_rejected = true;
            m_had_auth_error = true;
        }
        else if (cls == http_error_class_t::rate_limited)
        {
            m_had_rate_limit = true;
            if (rate_limit_project_wide(code, reason))
                m_had_project_rate_limit = true;
        }
        else if (cls == http_error_class_t::quota_exhausted)
        {
            if (reason == "dailyLimitExceeded")
            {
                m_had_project_quota_exhausted = true;
            }
            else
            {
                m_had_account_quota_exhausted = true;
                if (m_account_quota_reason.empty() && !reason.empty())
                    m_account_quota_reason = reason;
            }
        }
        if (class_priority(cls) > class_priority(m_batch_error_class))
        {
            m_batch_error_class = cls;
            m_batch_error_reason = reason;
        }
        else if (m_batch_error_reason.empty() && !reason.empty())
        {
            m_batch_error_reason = reason;
        }
        if (part_ra && (!m_batch_retry_after || *part_ra > *m_batch_retry_after))
            m_batch_retry_after = part_ra;
    };

    auto process_part = [&](part_t& part, long code, const http_response_t& resp,
                            std::optional<std::chrono::seconds> part_ra)
    {
        const auto& body = resp.body_get();
        const auto& req_verb = part.m_request.method_get();
        const bool is_write_verb = (req_verb == "POST" || req_verb == "PATCH");

        if (part.m_create_verify && part.m_create_verify->durable_reservation)
        {
            const auto& verify = *part.m_create_verify;
            if (part.m_verify_phase == create_verify_phase_t::none)
            {
                if (code >= 200 && code < 300)
                {
                    if (verify_create_2xx_id(body, verify.id))
                    {
                        part.m_valid = true;
                        queue_pending_confirm(verify.id);
                        m_had_write_success = true;
                        part.m_response = resp;
                        return;
                    }
                    part.m_verify_permanent_fail = true;
                    part.m_response = resp;
                    ++failures["HTTP " + std::to_string(code) + " (id_mismatch)"];
                    record_failure_class(http_error_class_t::permanent_client, "invalid", code, part_ra, false);
                    return;
                }
                if (code == 409)
                {
                    part.m_verify_phase = create_verify_phase_t::conflict_get;
                    part.m_verify_404_attempts = 0;
                    part.m_response = resp;
                    m_had_verify_transition = true;
                    return;
                }
                part.m_response = resp;
                const auto reason = google_api_error_reason(body);
                auto status = "HTTP " + std::to_string(code);
                if (!reason.empty()) status += " (" + reason + ")";
                ++failures[status];
                const auto cls = classify_google_http(code, reason, part.m_allow_missing);
                record_failure_class(cls, reason, code, part_ra, false);
                return;
            }

            // The blob exists already: it has just been read, or overwritten.
            if (code >= 200 && code < 300)
            {
                const bool replaced = part.m_verify_phase == create_verify_phase_t::replace;
                const auto existing = replaced || verify_created_blob_response(body, verify) ? existing_blob_t::same
                    : part.m_prepared && part.m_prepared->compare
                        ? part.m_prepared->compare(body, part.m_prepared->body()) : existing_blob_t::foreign;
                if (existing == existing_blob_t::same)
                {
                    part.m_valid = true;
                    part.m_verify_phase = create_verify_phase_t::none;
                    part.m_response = http_response_t{"HTTP/1.1 200 OK\r\n\r\n{\"id\":\"" + verify.id + "\"}"};
                    queue_pending_confirm(verify.id);
                    m_had_verify_transition = true;
                    if (replaced) m_had_write_success = true;
                    return;
                }
                if (existing == existing_blob_t::outdated)
                {
                    part.m_verify_phase = create_verify_phase_t::replace;
                    part.m_response = resp;
                    m_had_verify_transition = true;
                    return;
                }
                part.m_verify_permanent_fail = true;
                part.m_verify_phase = create_verify_phase_t::none;
                part.m_response = resp;
                ++failures["HTTP " + std::to_string(code) + " (verify_mismatch)"];
                record_failure_class(http_error_class_t::permanent_client, "forbidden", code, part_ra, false);
                return;
            }
            if (code == 404)
            {
                part.m_response = resp;
                if (part.m_verify_phase == create_verify_phase_t::precheck_get)
                {
                    part.m_verify_phase = create_verify_phase_t::none;
                    m_had_verify_transition = true;
                    return;
                }
                if (++part.m_verify_404_attempts > 4)
                {
                    part.m_verify_permanent_fail = true;
                    part.m_verify_phase = create_verify_phase_t::none;
                    ++failures["HTTP 404 (verify_notFound)"];
                    record_failure_class(http_error_class_t::permanent_client, "notFound", code, part_ra, false);
                }
                else
                {
                    ++failures["HTTP 404 (verify_retry)"];
                    record_failure_class(http_error_class_t::transient_server, "notFound", code, part_ra, false);
                }
                return;
            }
            part.m_response = resp;
            const auto reason = google_api_error_reason(body);
            auto status = "HTTP " + std::to_string(code);
            if (!reason.empty()) status += " (" + reason + ")";
            ++failures[status];
            const auto cls = classify_google_http(code, reason, false);
            record_failure_class(cls, reason, code, part_ra, false);
            return;
        }

        part.m_valid = (code >= 200 && code < 300) || (part.m_allow_missing && code == 404);
        part.m_response = resp;
        if (part.m_valid)
        {
            if (is_write_verb) m_had_write_success = true;
            return;
        }
        const auto reason = google_api_error_reason(body);
        auto status = "HTTP " + std::to_string(code);
        if (!reason.empty()) status += " (" + reason + ")";
        ++failures[status];
        const auto cls = classify_google_http(code, reason, part.m_allow_missing);
        record_failure_class(cls, reason, code, part_ra, false);
    };

    if (m_direct)
    {
        curl_easy_t::parse();
        if (transport_failed()) return;
        auto& part = m_part.begin()->second;
        http_response_t synthetic{"HTTP/1.1 " + std::to_string(m_response_code) +
                                  " Response\r\n\r\n" + payload()};
        process_part(part, m_response_code, synthetic, m_retry_after);
        api_reason_set(m_batch_error_reason);
        if (!part.m_valid && !m_had_verify_transition)
        {
            m_failure = "Google request failed: HTTP " + std::to_string(m_response_code);
            if (!m_batch_error_reason.empty()) m_failure += " (" + m_batch_error_reason + ")";
        }
        return;
    }
    if (!curl_easy_t::valid())
    {
        curl_easy_t::parse();
        const auto reason = google_api_error_reason(payload());
        api_reason_set(reason);
        m_batch_error_class = transport_failed() ? curl_easy_t::error_class() : classify_google_http(m_response_code, reason);
        m_batch_error_reason = reason;
        m_batch_retry_after = m_retry_after;
        if (m_batch_error_class == http_error_class_t::auth_rejected)
        {
            m_auth_rejected = true;
            m_had_auth_error = true;
        }
        return;
    }

    // A successful outer HTTP response can still contain a truncated or invalid
    // multipart body. Validate the entire frame before committing any subresponse;
    // otherwise an unexpected ID can grow m_part and overrun download chunk arrays.
    try
    {
        curl_header* content_type{};
        if (curl_easy_header(*this, "Content-Type", 0, CURLH_HEADER, -1, &content_type) != CURLHE_OK || !content_type)
            throw std::invalid_argument{ "Missing multipart Content-Type." };
        std::string type{ content_type->value };
        const auto parameter{ type.find("boundary=") };
        if (parameter == std::string::npos)
            throw std::invalid_argument{ "Missing multipart boundary." };
        auto boundary{ type.substr(parameter + 9) };
        if (boundary.starts_with('"'))
        {
            const auto closing{ boundary.find('"', 1) };
            if (closing == std::string::npos) throw std::invalid_argument{ "Unclosed multipart boundary." };
            boundary = boundary.substr(1, closing - 1);
        }
        else
        {
            boundary = boundary.substr(0, boundary.find_first_of("; \t\r\n"));
        }
        if (boundary.empty()) throw std::invalid_argument{ "Empty multipart boundary." };
        const auto delimiter{ "--" + boundary };
        const auto& response{ m_write->m_payload };
        std::map<std::uint64_t, http_response_t> parsed;
        std::map<std::uint64_t, std::string> diagnostics;
        auto position{ response.find(delimiter) };
        if (position == std::string::npos) throw std::invalid_argument{ "Multipart boundary not found." };
        while (true)
        {
            position += delimiter.size();
            if (response.compare(position, 2, "--") == 0) break;
            if (response.compare(position, 2, "\r\n") != 0)
                throw std::invalid_argument{ "Invalid multipart separator." };
            position += 2;
            const auto next{ response.find("\r\n" + delimiter, position) };
            const auto header_end{ response.find("\r\n\r\n", position) };
            if (next == std::string::npos || header_end == std::string::npos || header_end >= next)
                throw std::invalid_argument{ "Truncated multipart response." };
            const auto headers{ response.substr(position, header_end - position) };
            std::string_view id_text_view;
            bool found_content_id{};
            std::size_t line_pos{};
            const std::string_view headers_view{ headers };
            while (line_pos <= headers_view.size())
            {
                const auto eol = headers_view.find("\r\n", line_pos);
                const auto line = (eol == std::string_view::npos)
                    ? headers_view.substr(line_pos)
                    : headers_view.substr(line_pos, eol - line_pos);
                constexpr std::string_view prefix{ "content-id:" };
                if (line.size() >= prefix.size())
                {
                    bool match = true;
                    for (std::size_t k{}; k < prefix.size(); ++k)
                    {
                        const unsigned char c = static_cast<unsigned char>(line[k]);
                        const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
                        if (lower != prefix[k]) { match = false; break; }
                    }
                    if (match)
                    {
                        auto val = line.substr(prefix.size());
                        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
                        while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
                        if (val.starts_with("response-"))
                        {
                            id_text_view = val.substr(std::string_view{"response-"}.size());
                            found_content_id = true;
                            break;
                        }
                    }
                }
                if (eol == std::string_view::npos) break;
                line_pos = eol + 2;
            }
            if (!found_content_id)
                throw std::invalid_argument{ "Missing multipart Content-ID." };
            const std::string id_text{ id_text_view };
            std::uint64_t id{};
            const auto conversion{ std::from_chars(id_text.data(), id_text.data() + id_text.size(), id) };
            if (conversion.ec != std::errc{} || conversion.ptr != id_text.data() + id_text.size())
                throw std::invalid_argument{ "Invalid multipart Content-ID." };
            const auto requested{ m_part.find(id) };
            if (requested == m_part.end() || requested->second.m_valid || parsed.contains(id))
                throw std::invalid_argument{ "Unexpected or duplicate multipart Content-ID." };
            const auto body_begin{ header_end + 4 };
            parsed.emplace(id, http_response_t{ response.substr(body_begin, next - body_begin) });
            const auto code = std::stol(parsed.at(id).status_code_get());
            if (http_error_log_matches(code))
                diagnostics.emplace(id, response.substr(body_begin, next - body_begin));
            position = next + 2;
        }
        if (parsed.size() != m_count)
            throw std::invalid_argument{ "Missing multipart subresponses." };
        // Validate the full frame first, then pair each selected inner status
        // with its own request summary (no raw bodies/headers or raw Drive IDs). The outer batch is normally HTTP 200.
        for (const auto& [id, raw] : diagnostics)
        {
            (void)raw;
            const auto& resp = parsed.at(id);
            const auto reason = google_api_error_reason(resp.body_get());
            const auto& req = m_part.at(id).m_request;
            const auto phase = m_part.at(id).m_verify_phase;
            const std::string req_verb = phase == create_verify_phase_t::none ? req.method_get()
                : phase == create_verify_phase_t::replace ? "PATCH" : "GET";
            log_http_error_exchange(std::stol(resp.status_code_get()),
                req_verb + " " + sanitize_drive_path(req.path_get()),
                "HTTP " + resp.status_code_get() + (reason.empty() ? "" : " (" + reason + ")"),
                "batch=" + m_host + m_path + " " + error_context() +
                " Content-ID=" + std::to_string(id));
        }
        for (auto& [id, response] : parsed)
        {
            auto& part{ m_part.at(id) };
            const auto part_code = std::stol(response.status_code_get());
            std::optional<std::chrono::seconds> part_ra;
            if (const auto ra_header = response.header_find("Retry-After"))
                part_ra = parse_retry_after_header(*ra_header);
            process_part(part, part_code, response, part_ra);
        }
        for (const auto& [status, count] : failures)
        {
            if (m_failure.empty()) m_failure = "Google batch subrequests failed: ";
            else m_failure += "; ";
            m_failure += std::to_string(count) + " x " + status;
        }
    }
    catch (const std::invalid_argument& error)
    {
        // Leave pending parts invalid so the existing retry path resends them.
        // Responses from earlier successful attempts remain available.
        m_batch_error_class = http_error_class_t::transient_server;
        m_failure = std::string{"Invalid Google batch response: "} + error.what();
        lgo::log_file(m_failure + " " + error_context() + "\n");
    }
    catch (const std::out_of_range& error)
    {
        m_batch_error_class = http_error_class_t::transient_server;
        m_failure = std::string{"Invalid Google batch response: "} + error.what();
        lgo::log_file(m_failure + " " + error_context() + "\n");
    }
}

auto google_batch_t::error_class() const -> http_error_class_t
{
    if (m_curl_result != CURLE_OK) return curl_easy_t::error_class();
    if (m_batch_error_class != http_error_class_t::ok) return m_batch_error_class;
    if (m_direct && m_had_verify_transition) return http_error_class_t::transient_server;
    const bool outer_ok = (m_response_code >= 200 && m_response_code < 300);
    if (!m_direct && !outer_ok) return google_easy_t::error_class();
    return http_error_class_t::ok;
}

auto google_batch_t::pending_verification() const -> bool
{
    const bool outer_ok = (m_response_code >= 200 && m_response_code < 300);
    const bool all_valid = (m_direct || outer_ok) &&
        std::ranges::all_of(m_part, [](const auto& kv) { return kv.second.m_valid; });
    const bool any_quota = m_had_project_quota_exhausted || m_had_account_quota_exhausted;
    return !all_valid && m_batch_error_class == http_error_class_t::ok &&
           !m_auth_rejected && !m_had_rate_limit && !any_quota &&
           !m_had_auth_error && m_had_verify_transition;
}

auto google_batch_t::record_rate_limit_feedback(bool succeeded) -> void
{
    const bool outer_ok = (m_response_code >= 200 && m_response_code < 300);
    if (m_direct || !outer_ok)
    {
        google_easy_t::record_rate_limit_feedback(succeeded);
        return;
    }
    auto* limiter = rate_limiter();
    const auto [proj, addr] = rate_limit_identity();
    if (!limiter || addr.empty()) return;

    if (m_had_rate_limit)
    {
        limiter->record_rate_limit(proj, addr, retry_after().value_or(std::chrono::seconds{ 1 }),
                                   m_had_project_rate_limit);
    }
    if (m_had_project_quota_exhausted)
    {
        limiter->record_quota_exhausted(proj, addr, "dailyLimitExceeded");
    }
    if (m_had_account_quota_exhausted)
    {
        limiter->record_quota_exhausted(proj, addr,
            m_account_quota_reason.empty() ? std::string_view{ "storageQuotaExceeded" } : std::string_view{ m_account_quota_reason });
    }
    if (m_had_auth_error)
    {
        limiter->record_auth_error(addr);
    }
    const bool any_quota = m_had_project_quota_exhausted || m_had_account_quota_exhausted;
    if (succeeded && !m_had_rate_limit && !any_quota && !m_had_auth_error)
    {
        limiter->record_success(proj, addr, m_had_write_success);
    }
}

auto google_batch_t::retry_after() const -> std::optional<std::chrono::seconds>
{
    if (m_batch_retry_after && (!m_retry_after || *m_batch_retry_after > *m_retry_after))
        return m_batch_retry_after;
    return m_retry_after;
}

auto google_batch_t::error_context() const -> std::string
{
    return google_easy_t::error_context() + (m_gzip ? " gzip" : "");
}

auto google_batch_t::failure_reason() const -> std::string
{
    return m_failure.empty() ? google_easy_t::failure_reason() : m_failure;
}

auto google_batch_t::valid() -> bool
{
    if (!m_direct && !curl_easy_t::valid())
    {
        return false;
    }
    for (auto& i : m_part)
    {
        if (!i.second.m_valid)
        {
            return false;
        }
    }
    return true;
}

auto google_batch_t::resume() -> void
{
    if (authorization_rejected())
    {
        if (auth_retries_increment() != 0)
            throw std::runtime_error{ "Google API rejected refreshed credentials (HTTP " +
                std::to_string(m_response_code) + ")." };
        reject_sent_token();
    }
    curl_easy_t::resume();
    // Consume this attempt's auth failure. A later transport/framing failure
    // must not mistake an old retained subresponse for another fresh auth failure.
    m_auth_rejected = false;
    m_batch_error_class = http_error_class_t::ok;
    m_batch_error_reason.clear();
    m_batch_retry_after.reset();
    m_had_rate_limit = false;
    m_had_project_rate_limit = false;
    m_had_project_quota_exhausted = false;
    m_had_account_quota_exhausted = false;
    m_account_quota_reason.clear();
    m_had_auth_error = false;
    m_had_write_success = false;
    m_had_verify_transition = false;
    // After a rejection the user has asked for another attempt: start over with those parts.
    if (std::ranges::all_of(m_part, [](const auto& entry)
            { return entry.second.m_valid || entry.second.m_verify_permanent_fail; }))
        for (auto& [unused, part] : m_part)
        {
            part.m_verify_permanent_fail = false;
            part.m_verify_404_attempts = 0;
        }
    if (m_direct)
    {
        const auto saved = auth_retries();
        method_single();
        auth_retries_set(saved);
        return;
    }
    body_refresh();
    return;
}

auto google_batch_t::suspend_sync_pending() -> void
{
    google_easy_t::suspend_sync_pending();
    m_auth_rejected = false;
    m_batch_error_class = http_error_class_t::ok;
    m_batch_error_reason.clear();
    m_batch_retry_after.reset();
    m_had_rate_limit = false;
    m_had_project_rate_limit = false;
    m_had_project_quota_exhausted = false;
    m_had_account_quota_exhausted = false;
    m_account_quota_reason.clear();
    m_had_auth_error = false;
    m_had_write_success = false;
    m_had_verify_transition = false;
    if (m_direct)
    {
        const auto saved = auth_retries();
        method_single();
        auth_retries_set(saved);
        return;
    }
    body_refresh();
}

auto google_batch_t::request_body() const -> const std::string&
{
    return m_direct ? curl_easy_t::request_body() : m_body;
}

auto google_batch_t::body_payload() -> std::string
{
    #ifdef LGO_HAVE_ZLIB
    if (m_gzip)
    {
        auto body = gzip_body(m_body);
        header_set("Content-Encoding", "gzip");
        // Content-Length comes from CURLOPT_POSTFIELDSIZE_LARGE; a manual header
        // could go stale when resume() regenerates a smaller body.
        return body;
    }
    #endif
    return m_body;
}

auto google_batch_t::authorization_rejected() const -> bool
{
    return google_easy_t::authorization_rejected() || m_auth_rejected;
}

auto google_batch_t::body_generate_prepared() -> bool
{
    std::vector<std::shared_ptr<const google_batch_part_t>> sections;
    bool prepared{}, deflated{};
    for (const auto& [id, part] : m_part)
    {
        if (part.m_valid || part.m_verify_permanent_fail) continue;
        // Questions about existing blobs go out first, in an ordinary body.
        if (part.m_verify_phase != create_verify_phase_t::none) return false;
        prepared = prepared || part.m_prepared;
        deflated = deflated || (part.m_prepared && part.m_prepared->deflated);
        sections.push_back(part.m_prepared);
    }
    if (!prepared) return false;
    if (std::ranges::find(sections, nullptr) != sections.end())
        throw std::logic_error{"A batch cannot mix prepared and ordinary requests."};
    m_pieces.reserve(sections.size() + 3);
    const auto closing = "--" + std::string{prepared_boundary} + "--\r\n";
    for (const auto& section : sections) m_last_attempt_units += section->units;
    m_count = sections.size();
    #ifdef LGO_HAVE_ZLIB
    if (deflated)
    {
        static const auto head = std::make_shared<const std::string>("\x1f\x8b\x08\0\0\0\0\0\0\xff", 10);
        static const auto tail = deflate_section(closing);
        m_pieces.push_back(head);
        uLong crc{};
        std::uint64_t total{};
        auto append = [&](const std::shared_ptr<const std::string>& wire, std::uint32_t part_crc, std::uint64_t size)
        {
            m_pieces.push_back(wire);
            crc = crc32_combine(crc, part_crc, static_cast<z_off_t>(size));
            total += size;
        };
        for (const auto& section : sections)
        {
            if (section->deflated) append(section->wire, section->crc, section->size);
            else
            {
                // The gzip setting changed after this section was encoded.
                const auto late = deflate_section(*section->wire);
                append(late.wire, late.crc, late.size);
            }
        }
        append(tail.wire, tail.crc, tail.size);
        std::string end("\x03\0", 2); // final empty block
        for (const auto value : {static_cast<std::uint32_t>(crc), static_cast<std::uint32_t>(total)})
            for (unsigned shift{}; shift < 32; shift += 8)
                end.push_back(static_cast<char>(value >> shift & 0xff));
        m_pieces.push_back(std::make_shared<const std::string>(std::move(end)));
        header_set("Content-Encoding", "gzip");
        return true;
    }
    #endif
    for (const auto& section : sections) m_pieces.push_back(section->wire);
    m_pieces.push_back(std::make_shared<const std::string>(closing));
    return true;
}

auto google_batch_t::body_generate() -> void
{
    m_body.clear();
    m_pieces.clear();
    m_count = 0;
    m_last_attempt_units = 0;
    if (body_generate_prepared()) return;
    m_body = "--" + m_boundary + "\r\n";
    bool has_verify_parts{};
    for (const auto& [unused, part] : m_part)
    {
        if (!part.m_valid && !part.m_verify_permanent_fail &&
            part.m_verify_phase != create_verify_phase_t::none)
        {
            has_verify_parts = true;
            break;
        }
    }
    for (const auto& [id, part] : m_part)
    {
        if (part.m_valid || part.m_verify_permanent_fail)
            continue;
        if (has_verify_parts && part.m_verify_phase == create_verify_phase_t::none)
            continue;
        const auto request = part_request(part);
        const auto content = request.to_str();
        m_last_attempt_units += method_units(request.method_get());
        m_body += "Content-Type: application/http\r\n";
        m_body += "Content-Transfer-Encoding: binary\r\n";
        m_body += "Content-ID: " + std::to_string(id) + "\r\n";
        m_body += "\r\n" + content + "\r\n";
        m_body += "--" + m_boundary + "\r\n";
        ++m_count;
    }
    m_body.pop_back();
    m_body.pop_back();
    m_body += "--\r\n";
    return;
}

auto google_batch_t::saved_response() -> std::string
{
    auto parts = nlohmann::json::object();
    for (const auto &[id, part] : m_part)
        parts[std::to_string(id)] = part.m_response.body_get();
    return parts.dump();
}
auto google_batch_t::restore_response(std::string_view value) -> void
{
    const auto parts = nlohmann::json::parse(value);
    if (parts.size() != m_part.size())
        throw std::runtime_error{"Saved batch size differs."};
    for (auto &[id, part] : m_part)
    {
        part.m_response =
            http_response_t{"HTTP/1.1 200 OK\r\n\r\n" + parts.at(std::to_string(id)).get<std::string>()};
        part.m_valid = true;
    }
    m_response_code = 200;
}
