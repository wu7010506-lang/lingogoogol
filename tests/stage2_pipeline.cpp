#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <nlohmann/json.hpp>

import std;
import external.curl;
import lgo.io;
import storage.encode;
import storage.state;
import storage.http;
import storage.google;
import storage.kernel;

namespace
{
    auto check(bool condition, std::string_view message) -> void
    {
        if (!condition)
            throw std::runtime_error{ std::string{ message } };
    }

    struct temp_scope_t
    {
        std::filesystem::path old_cwd;
        std::filesystem::path root;

        explicit temp_scope_t(std::string_view name)
            : old_cwd{ std::filesystem::current_path() }
            , root{ std::filesystem::temp_directory_path() /
                    (std::string{ name } + "_" + std::to_string(GetCurrentProcessId())) }
        {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
            std::filesystem::create_directories(root);
            std::filesystem::current_path(root);
        }

        temp_scope_t(const temp_scope_t&) = delete;
        auto operator=(const temp_scope_t&) -> temp_scope_t& = delete;

        ~temp_scope_t()
        {
            std::error_code ec;
            std::filesystem::current_path(old_cwd, ec);
            for (int i = 0; i < 20; ++i)
            {
                std::filesystem::remove_all(root, ec);
                if (!std::filesystem::exists(root, ec)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds{ 25 });
            }
        }
    };

    auto generate_rsa_pem() -> std::string
    {
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
        check(ctx != nullptr, "EVP_PKEY_CTX_new_id failed.");
        struct ctx_guard_t { EVP_PKEY_CTX* p; ~ctx_guard_t() { EVP_PKEY_CTX_free(p); } } cg{ ctx };
        check(EVP_PKEY_keygen_init(ctx) > 0 && EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) > 0,
              "RSA keygen init failed.");
        EVP_PKEY* raw_key{};
        check(EVP_PKEY_keygen(ctx, &raw_key) > 0 && raw_key != nullptr, "EVP_PKEY_keygen failed.");
        struct key_guard_t { EVP_PKEY* p; ~key_guard_t() { EVP_PKEY_free(p); } } kg{ raw_key };
        BIO* bio = BIO_new(BIO_s_mem());
        check(bio != nullptr, "BIO_new failed.");
        struct bio_guard_t { BIO* p; ~bio_guard_t() { BIO_free(p); } } bg{ bio };
        check(PEM_write_bio_PrivateKey(bio, raw_key, nullptr, nullptr, 0, nullptr, nullptr) == 1,
              "PEM_write_bio_PrivateKey failed.");
        char* data{};
        const long len = BIO_get_mem_data(bio, &data);
        check(len > 0 && data != nullptr, "Empty generated PEM.");
        return std::string{ data, static_cast<std::size_t>(len) };
    }

    auto ascii_lower(std::string_view input) -> std::string
    {
        std::string out{ input };
        for (char& ch : out)
        {
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<char>(ch - 'A' + 'a');
        }
        return out;
    }

    struct loopback_server_t
    {
        SOCKET listen_sock{ INVALID_SOCKET };
        std::uint16_t port{};
        std::thread worker;

        struct response_t
        {
            int status{ 200 };
            std::string status_text{ "OK" };
            std::vector<std::pair<std::string, std::string>> headers{};
            std::string body{};
        };

        using handler_fn = std::function<response_t(const std::string& method,
                                                  const std::string& target,
                                                  const std::string& raw_request)>;

        explicit loopback_server_t(handler_fn handler, std::size_t max_requests)
        {
            listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            check(listen_sock != INVALID_SOCKET, "socket failed.");
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            check(bind(listen_sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "bind failed.");
            int addr_len = sizeof(addr);
            check(getsockname(listen_sock, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0, "getsockname failed.");
            port = ntohs(addr.sin_port);
            check(listen(listen_sock, 16) == 0, "listen failed.");

            worker = std::thread{ [this, handler = std::move(handler), max_requests]
            {
                for (std::size_t i = 0; i < max_requests; ++i)
                {
                    SOCKET client = accept(listen_sock, nullptr, nullptr);
                    if (client == INVALID_SOCKET) break;
                    DWORD timeout_ms = 5000;
                    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                               reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

                    std::string raw;
                    char buf[4096];
                    std::size_t header_end = std::string::npos;
                    std::size_t content_length = 0;
                    while (true)
                    {
                        const int n = recv(client, buf, sizeof(buf), 0);
                        if (n <= 0) break;
                        raw.append(buf, static_cast<std::size_t>(n));
                        if (header_end == std::string::npos)
                        {
                            header_end = raw.find("\r\n\r\n");
                            if (header_end != std::string::npos)
                            {
                                const auto lower = ascii_lower(std::string_view{ raw }.substr(0, header_end));
                                if (const auto cl = lower.find("content-length:"); cl != std::string::npos)
                                {
                                    auto p = cl + 15;
                                    while (p < lower.size() && lower[p] == ' ') ++p;
                                    content_length = static_cast<std::size_t>(std::stoull(lower.substr(p)));
                                }
                            }
                        }
                        if (header_end != std::string::npos && raw.size() >= header_end + 4 + content_length)
                            break;
                    }

                    const auto first_sp = raw.find(' ');
                    const auto second_sp = first_sp == std::string::npos ? std::string::npos : raw.find(' ', first_sp + 1);
                    const auto req_method = first_sp == std::string::npos ? std::string{} : raw.substr(0, first_sp);
                    const auto req_target = second_sp == std::string::npos ? std::string{} : raw.substr(first_sp + 1, second_sp - first_sp - 1);

                    const auto res = handler(req_method, req_target, raw);
                    std::string wire = std::format("HTTP/1.1 {} {}\r\nContent-Length: {}\r\nConnection: close\r\n",
                        res.status, res.status_text, res.body.size());
                    for (const auto& [k, v] : res.headers)
                        wire += k + ": " + v + "\r\n";
                    wire += "\r\n" + res.body;

                    std::size_t sent{};
                    while (sent < wire.size())
                    {
                        const int s = send(client, wire.data() + sent, static_cast<int>(wire.size() - sent), 0);
                        if (s <= 0) break;
                        sent += static_cast<std::size_t>(s);
                    }
                    shutdown(client, SD_BOTH);
                    closesocket(client);
                }
            } };
        }

        auto base_url() const -> std::string
        {
            return "http://127.0.0.1:" + std::to_string(port);
        }

        ~loopback_server_t()
        {
            if (listen_sock != INVALID_SOCKET) closesocket(listen_sock);
            if (worker.joinable()) worker.join();
        }
    };

    auto test_error_classification_and_privacy(const std::string& pem) -> void
    {
        // 1. Exhaustive classification matrix.
        check(classify_google_http(200, "") == http_error_class_t::ok, "200 should be ok.");
        check(classify_google_http(204, "") == http_error_class_t::ok, "204 should be ok.");
        check(classify_google_http(404, "", true) == http_error_class_t::ok, "Allowed 404 should be ok.");
        check(classify_google_http(404, "", false) == http_error_class_t::permanent_client,
              "Disallowed 404 should be permanent_client.");
        check(classify_google_http(401, "") == http_error_class_t::auth_rejected, "401 should be auth_rejected.");
        check(classify_google_http(403, "authError") == http_error_class_t::auth_rejected,
              "authError should be auth_rejected.");
        check(classify_google_http(429, "") == http_error_class_t::rate_limited, "429 should be rate_limited.");
        check(classify_google_http(403, "rateLimitExceeded") == http_error_class_t::rate_limited,
              "rateLimitExceeded should be rate_limited.");
        check(classify_google_http(403, "userRateLimitExceeded") == http_error_class_t::rate_limited,
              "userRateLimitExceeded should be rate_limited.");
        check(classify_google_http(403, "sharingRateLimitExceeded") == http_error_class_t::rate_limited,
              "sharingRateLimitExceeded should be rate_limited.");
        check(classify_google_http(403, "storageQuotaExceeded") == http_error_class_t::quota_exhausted,
              "storageQuotaExceeded should be quota_exhausted.");
        check(classify_google_http(403, "dailyLimitExceeded") == http_error_class_t::quota_exhausted,
              "dailyLimitExceeded should be quota_exhausted.");
        check(classify_google_http(403, "activeItemCreationLimitExceeded") == http_error_class_t::quota_exhausted,
              "activeItemCreationLimitExceeded should be quota_exhausted.");
        check(classify_google_http(408, "") == http_error_class_t::transient_server, "408 should be transient.");
        check(classify_google_http(500, "") == http_error_class_t::transient_server, "500 should be transient.");
        check(classify_google_http(503, "") == http_error_class_t::transient_server, "503 should be transient.");
        check(classify_google_http(403, "backendError") == http_error_class_t::transient_server,
              "backendError should be transient.");
        check(classify_google_http(400, "") == http_error_class_t::permanent_client, "400 should be permanent.");
        check(classify_google_http(403, "forbidden") == http_error_class_t::permanent_client,
              "403 forbidden should be permanent.");

        // 2. Reason parser safety.
        check(google_api_error_reason("{not json") == "", "Malformed JSON should yield empty reason.");
        check(google_api_error_reason(R"({"error":{"errors":[{"reason":"customSecretLeak"}]}})") == "",
              "Unknown reason must not be echoed.");
        check(google_api_error_reason(std::string(70000, 'a')) == "", "Oversized body should be ignored.");

        // 3. Retry-After parser (integer, HTTP-date, invalid).
        const auto fixed_now = std::chrono::system_clock::from_time_t(1792567680); // 2026-10-21T07:28:00Z
        check(parse_retry_after_header("  7 ") == std::chrono::seconds{ 7 }, "Retry-After seconds failed.");
        check(parse_retry_after_header("0") == std::chrono::seconds{ 0 }, "Retry-After 0 failed.");
        check(parse_retry_after_header("-5") == std::nullopt, "Negative Retry-After should be nullopt.");
        check(parse_retry_after_header("not-a-date") == std::nullopt, "Garbage Retry-After should be nullopt.");
        check(parse_retry_after_header("Wed, 21 Oct 2026 07:28:05 GMT", fixed_now) == std::chrono::seconds{ 5 },
              "HTTP-date Retry-After parsing failed.");

        // 4. Loopback direct + mixed batch + log hygiene.
        temp_scope_t scope{ "lgo_stage2_classify" };
        lgo::init_logfile("logfile/stage2_privacy.txt");
        http_error_log_codes_set({ 403, 429, 503 });
        struct log_reset_t
        {
            ~log_reset_t() { http_error_log_codes_set({}); }
        } log_reset;

        struct account_hook_reset_t
        {
            ~account_hook_reset_t()
            {
                google_account_t::set_test_clock({});
                google_account_t::set_token_endpoint_for_test({});
            }
        } account_hook_reset;

        std::atomic_size_t batch_attempts{ 0 };
        std::atomic_bool second_batch_omitted_part0{ false };
        loopback_server_t server{ [&](const std::string&, const std::string& target, const std::string& raw) -> loopback_server_t::response_t
        {
            if (target == "/oauth-token")
            {
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         R"({"access_token":"SECRET_TOKEN_ABC","expires_in":3600})" };
            }
            if (target.starts_with("/drive/v3/direct"))
            {
                return { 403, "Forbidden",
                         {{"Content-Type", "application/json"}, {"Retry-After", "2"}},
                         R"({"error":{"errors":[{"reason":"rateLimitExceeded","message":"SECRET_BODY_XYZ SECRET_FILE_999.docx"}]}})" };
            }
            if (target == "/batch/drive/v3")
            {
                const auto attempt = batch_attempts.fetch_add(1);
                if (attempt == 0)
                {
                    const std::string boundary = "batch_resp_test";
                    std::string body =
                        "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-0\r\n\r\n"
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"id\":\"ok-0\"}\r\n"
                        "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-1\r\n\r\n"
                        "HTTP/1.1 403 Forbidden\r\nretry-after: 3\r\nContent-Type: application/json\r\n\r\n"
                        "{\"error\":{\"errors\":[{\"reason\":\"rateLimitExceeded\",\"message\":\"SECRET_BODY_XYZ\"}]}}\r\n"
                        "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-2\r\n\r\n"
                        "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\n\r\n"
                        "{\"error\":{\"errors\":[{\"reason\":\"backendError\",\"message\":\"SECRET_FILE_999.docx\"}]}}\r\n"
                        "--" + boundary + "--\r\n";
                    return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, body };
                }
                second_batch_omitted_part0 = !raw.contains("SECRET_FILE_999.docx") &&
                                             raw.contains("Content-ID: 1") &&
                                             raw.contains("Content-ID: 2");
                const std::string boundary = "batch_resp_test2";
                std::string body =
                    "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-1\r\n\r\n"
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"id\":\"ok-1\"}\r\n"
                    "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-2\r\n\r\n"
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"id\":\"ok-2\"}\r\n"
                    "--" + boundary + "--\r\n";
                return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, body };
            }
            return { 404, "Not Found", {}, "" };
        }, 10 };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/oauth-token");
        auto account = std::make_shared<google_account_t>("privacy@proj-p.iam.gserviceaccount.com", pem);
        google_rate_limiter_t local_limiter;

        // Direct 403 rateLimitExceeded + Retry-After: 2.
        {
            google_easy_t easy;
            easy.set_rate_limiter(&local_limiter);
            easy.m_account_context = account;
            easy.host_set(server.base_url());
            easy.path_set("/drive/v3/direct");
            easy.query_set("q", "SECRET_FILE_999.docx");
            easy.method_post("SECRET_BODY_XYZ");
            easy.run_try();
            check(easy.error_class() == http_error_class_t::rate_limited, "Direct 403 classify mismatch.");
            check(easy.retry_after() == std::chrono::seconds{ 2 }, "Direct Retry-After mismatch.");
            check(!easy.failure_reason().contains("SECRET_BODY_XYZ") &&
                  !easy.failure_reason().contains("SECRET_FILE_999"),
                  "failure_reason leaked secret payload.");
        }

        // A direct 403 rateLimitExceeded slows down only the account that was refused:
        // it is Drive's limit for one user, not the project's quota.
        {
            google_rate_limiter_t own;
            google_easy_t easy;
            easy.set_rate_limiter(&own);
            easy.m_account_context = account;
            easy.host_set(server.base_url());
            easy.path_set("/drive/v3/direct");
            easy.method_post("x");
            easy.run_try();
            easy.release_dispatch_slot(false, true);
            const google_rate_limiter_t::config_t defaults{};
            check(own.account_window("privacy@proj-p.iam.gserviceaccount.com") == defaults.sa_init / 2,
                  "Direct 403 rateLimitExceeded did not shrink the refused account's window.");
            check(own.project_window("proj-p.iam.gserviceaccount.com") == defaults.proj_init,
                  "Direct 403 rateLimitExceeded of one account shrank the whole project's window.");
            check(!own.health("proj-p.iam.gserviceaccount.com", "other@proj-p.iam.gserviceaccount.com").in_cooldown,
                  "Direct 403 rateLimitExceeded of one account put the project in cooldown.");
        }

        // An account that is refused again once its wait is over waits twice as long,
        // up to 32 s and a quarter more; one accepted request starts it again at 1 s.
        {
            std::atomic_int64_t now_ms{ 0 };
            google_rate_limiter_t own;
            own.set_clock_for_test([&] { return std::chrono::steady_clock::time_point{} + std::chrono::milliseconds{ now_ms.load() }; });
            const std::string proj{ "proj-b.iam.gserviceaccount.com" };
            const std::string sa{ "b1@proj-b.iam.gserviceaccount.com" }, other{ "b2@proj-b.iam.gserviceaccount.com" };
            const auto remaining = [&] { return own.health(proj, sa).cooldown_remaining.count(); };
            own.record_rate_limit(proj, sa, std::chrono::seconds{ 0 });
            check(remaining() == 1000, std::format("The first refusal waited {} ms instead of 1 s.", remaining()));
            now_ms = 500;   // a request that was sent before the wait began
            own.record_rate_limit(proj, sa, std::chrono::seconds{ 0 });
            check(remaining() == 1000 && own.health(proj, sa).refusals == 1,
                  "A refusal during the wait did not hold it for one more second, or counted as another one.");
            std::int64_t expected{ 2000 };
            for (int refusal{ 2 }; refusal <= 8; ++refusal)
            {
                now_ms += remaining();
                own.record_rate_limit(proj, sa, std::chrono::seconds{ 0 });
                check(remaining() >= expected && remaining() <= expected + expected / 4,
                      std::format("Refusal {} in a row waited {} ms, expected {} ms.", refusal, remaining(), expected));
                expected = std::min<std::int64_t>(expected * 2, 32000);
            }
            check(!own.health(proj, other).in_cooldown, "Backing off one account held back the other of its project.");
            now_ms += remaining();
            own.record_success(proj, sa);
            check(own.health(proj, sa).refusals == 0, "An accepted request did not end the refusals in a row.");
            own.record_rate_limit(proj, sa, std::chrono::seconds{ 0 });
            check(remaining() == 1000, "After an accepted request the next refusal did not wait 1 s.");
            now_ms += remaining();
            own.record_rate_limit(proj, sa, std::chrono::seconds{ 7 });
            check(remaining() == 7000, "A longer Retry-After did not win over the backoff.");

            // The setting from before 2026-12-18, kept for measurements: one second each
            // time, and the whole project waits.
            google_rate_limiter_t::config_t old{};
            old.backoff_max = std::chrono::milliseconds{ 1000 };
            old.account_limit_holds_project = true;
            own.configure(old);
            for (int refusal{ 1 }; refusal <= 3; ++refusal)
            {
                now_ms += remaining();
                own.record_rate_limit(proj, sa, std::chrono::seconds{ 0 });
                check(remaining() == 1000, std::format("The old setting waited {} ms instead of 1 s.", remaining()));
            }
            check(own.health(proj, other).in_cooldown, "The old setting did not hold back the whole project.");
        }

        // Mixed batch: outer 200, inner 200 + 403 (retry-after: 3) + 503 -> resume() omits part 0 and succeeds.
        {
            google_batch_t batch;
            batch.set_rate_limiter(&local_limiter);
            batch.m_account_context = account;
            batch.host_set(server.base_url());
            batch.path_set("/drive/v3");

            auto& r0 = batch.request_add_handle();
            r0.path_set("/drive/v3/files/SECRET_FILE_999.docx");
            r0.method_set("POST");
            r0.body_set("SECRET_BODY_XYZ");

            auto& r1 = batch.request_add_handle();
            r1.path_set("/drive/v3/files/p1");
            r1.method_set("GET");

            auto& r2 = batch.request_add_handle();
            r2.path_set("/drive/v3/files/p2");
            r2.method_set("GET");

            batch.method_post();
            batch.run_try();
            check(!batch.valid(), "Mixed batch should not be valid on first attempt.");
            check(batch.error_class() == http_error_class_t::rate_limited, "Mixed batch error_class mismatch.");
            check(batch.retry_after() == std::chrono::seconds{ 3 }, "Mixed batch inner Retry-After mismatch.");
            check(batch.response_get(0).status_code_get() == "200", "Batch part 0 was not saved.");

            batch.resume();
            batch.run_try();
            check(batch.valid() && second_batch_omitted_part0,
                  "Batch retry re-sent already-completed part 0 or failed.");
        }

        account->stop();
        const auto log_text = storage_read("logfile/stage2_privacy.txt");
        check(!log_text.contains("SECRET_FILE_999") &&
              !log_text.contains("SECRET_BODY_XYZ") &&
              !log_text.contains("SECRET_TOKEN_ABC") &&
              !log_text.contains("privacy@proj-p.iam.gserviceaccount.com"),
              "HTTP diagnostic logfile leaked secret filename, body, Bearer token, or raw email!");
        std::puts("PASS: Drive error classifier, case-insensitive Retry-After, mixed batch recovery, and log hygiene.");
    }

    auto test_oauth_grace_window(const std::string& pem) -> void
    {
        struct hook_reset_t
        {
            ~hook_reset_t()
            {
                google_account_t::set_test_clock({});
                google_account_t::set_token_endpoint_for_test({});
            }
        } hook_reset;

        const auto base_t = std::chrono::steady_clock::time_point{ std::chrono::seconds{ 10000 } };
        std::atomic<std::int64_t> offset_ms{ 0 };
        google_account_t::set_test_clock([&]
        {
            return base_t + std::chrono::milliseconds{ offset_ms.load() };
        });

        enum class mode_t { succeed_after_two, always_invalid_grant, invalid_client };
        std::atomic<mode_t> server_mode{ mode_t::succeed_after_two };
        std::atomic_size_t attempt_count{ 0 };

        loopback_server_t server{ [&](const std::string&, const std::string&, const std::string&) -> loopback_server_t::response_t
        {
            const auto n = attempt_count.fetch_add(1);
            const auto mode = server_mode.load();
            if (mode == mode_t::succeed_after_two && n >= 2)
            {
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         R"({"access_token":"tok-stage2-ok","expires_in":3600})" };
            }
            if (mode == mode_t::invalid_client)
            {
                return { 400, "Bad Request", {{"Content-Type", "application/json"}},
                         R"({"error":"invalid_client"})" };
            }
            return { 400, "Bad Request", {{"Content-Type", "application/json"}},
                     R"({"error":"invalid_grant"})" };
        }, 32 };
        google_account_t::set_token_endpoint_for_test(server.base_url() + "/token");

        // 1. New key with 90s grace succeeds after two 400 invalid_grant responses + concurrent callers share 1 refresh.
        {
            attempt_count.store(0);
            server_mode.store(mode_t::succeed_after_two);
            google_account_t account{ "new-sa@proj.iam.gserviceaccount.com", pem };
            account.set_new_key_grace(google_account_t::clock_now(), std::chrono::seconds{ 90 });

            std::string tok;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
            while (std::chrono::steady_clock::now() < deadline)
            {
                auto t1 = account.try_token();
                auto t2 = account.try_token();
                if (t1)
                {
                    check(t2 && *t1 == *t2, "Concurrent callers did not share the refreshed token.");
                    tok = *t1;
                    break;
                }
                offset_ms.fetch_add(2000);
                std::this_thread::sleep_for(std::chrono::milliseconds{ 15 });
            }
            check(tok == "tok-stage2-ok" && attempt_count.load() == 3,
                  "Grace window should succeed on 3rd attempt (count=" + std::to_string(attempt_count.load()) + ").");
            account.stop();
        }

        // 2. Grace expiry at 90s fails cleanly.
        {
            offset_ms.store(0);
            attempt_count.store(0);
            server_mode.store(mode_t::always_invalid_grant);
            google_account_t account{ "expired-sa@proj.iam.gserviceaccount.com", pem };
            account.set_new_key_grace(google_account_t::clock_now(), std::chrono::seconds{ 90 });

            bool failed{};
            std::string err;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
            while (std::chrono::steady_clock::now() < deadline)
            {
                try
                {
                    if (account.try_token()) check(false, "Unexpected token on invalid_grant.");
                }
                catch (const std::exception& e)
                {
                    failed = true;
                    err = e.what();
                    break;
                }
                offset_ms.fetch_add(16000);
                std::this_thread::sleep_for(std::chrono::milliseconds{ 15 });
            }
            check(failed && err.contains("400"), "Expected grace expiry 400 error, got: " + err);
            account.stop();
        }

        // 3. Old key (no grace) & other 400 error (invalid_client) & empty PEM fail in 1 attempt.
        for (const auto test_case : { 0, 1, 2 })
        {
            offset_ms.store(0);
            attempt_count.store(0);
            server_mode.store(test_case == 1 ? mode_t::invalid_client : mode_t::always_invalid_grant);
            google_account_t account{ "fastfail@proj.iam.gserviceaccount.com", test_case == 2 ? std::string_view{ "" } : std::string_view{ pem } };
            if (test_case == 1) account.set_new_key_grace(google_account_t::clock_now(), std::chrono::seconds{ 90 });

            bool failed{};
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
            while (std::chrono::steady_clock::now() < deadline)
            {
                try
                {
                    account.try_token();
                }
                catch (const std::exception&)
                {
                    failed = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{ 10 });
            }
            check(failed, "Fast-fail OAuth case did not throw.");
            check(attempt_count.load() <= 1, "Non-grace/permanent OAuth case retried more than once.");
            account.stop();
        }

        std::puts("PASS: OAuth 90s IAM grace window (2x invalid_grant -> 200, 90s expiry, fast-fail cases).");
    }

    auto test_aimd_and_routing() -> void
    {
        const auto base_t = std::chrono::steady_clock::time_point{ std::chrono::seconds{ 5000 } };
        std::atomic<std::int64_t> offset_ms{ 0 };

        google_rate_limiter_t::config_t cfg{};
        cfg.sa_init = 4;
        cfg.sa_min = 1;
        cfg.sa_max = 8;
        cfg.proj_init = 6;
        cfg.proj_min = 2;
        cfg.proj_max = 12;
        cfg.shrink_debounce = std::chrono::milliseconds{ 500 };

        google_rate_limiter_t limiter{ cfg };
        limiter.set_clock_for_test([&] { return base_t + std::chrono::milliseconds{ offset_ms.load() }; });

        // Window limit & RAII lease cleanup.
        {
            std::vector<google_rate_limiter_t::lease_t> leases;
            for (int i = 0; i < 4; ++i)
            {
                auto l = limiter.try_acquire("projA", "sa1@projA");
                check(l.has_value(), "Failed to acquire initial SA lease.");
                leases.push_back(std::move(*l));
            }
            check(!limiter.try_acquire("projA", "sa1@projA").has_value(), "Exceeded SA window 4.");
            const auto inf = limiter.inflight("projA", "sa1@projA");
            check(inf.first == 4 && inf.second == 4, "Unexpected inflight counts.");
        }
        check(limiter.inflight("projA", "sa1@projA").second == 0, "RAII lease did not release slot.");

        // Debounced burst shrink: 3x 429 at same timestamp halves window ONCE (4 -> 2).
        limiter.record_rate_limit("projA", "sa1@projA", std::chrono::seconds{ 2 }, false);
        limiter.record_rate_limit("projA", "sa1@projA", std::chrono::seconds{ 2 }, false);
        limiter.record_rate_limit("projA", "sa1@projA", std::chrono::seconds{ 2 }, false);
        check(limiter.account_window("sa1@projA") == 2, "Multiple 429s in one round shrank window more than once.");
        check(!limiter.try_acquire("projA", "sa1@projA").has_value(), "Cooldown did not block try_acquire.");

        // After cooldown, 1 full round (2 successes) grows window 2 -> 3.
        offset_ms.store(2500);
        check(limiter.try_acquire("projA", "sa1@projA").has_value(), "Cooldown did not expire at +2.5s.");
        limiter.record_success("projA", "sa1@projA");
        check(limiter.account_window("sa1@projA") == 2, "Window grew before full round.");
        limiter.record_success("projA", "sa1@projA");
        check(limiter.account_window("sa1@projA") == 3, "Window did not grow after full round.");

        // Health-aware routing in storage_session_t::choose().
        auto session = std::make_shared<storage_session_t>();
        session->accounts["sa1@projA"] = std::make_shared<google_account_t>("sa1@projA", "");
        session->accounts["sa2@projA"] = std::make_shared<google_account_t>("sa2@projA", "");
        session->accounts["sa3@projB"] = std::make_shared<google_account_t>("sa3@projB", "");

        limiter.record_quota_exhausted("projA", "sa1@projA", "storageQuotaExceeded");
        limiter.record_rate_limit("projA", "sa2@projA", std::chrono::seconds{ 5 }, false);
        check(session->choose(1, &limiter) == "sa3@projB",
              "choose() did not steer to healthy SA away from exhausted/cooldown SAs.");

        limiter.record_quota_exhausted("projB", "sa3@projB", "storageQuotaExceeded");
        check(session->choose(1, &limiter) == "sa2@projA",
              "choose() did not fall back to cooldown SA when others exhausted.");

        limiter.record_quota_exhausted("projA", "sa2@projA", "dailyLimitExceeded");
        bool threw_all_exhausted{};
        try { session->choose(1, &limiter); }
        catch (const std::exception&) { threw_all_exhausted = true; }
        check(threw_all_exhausted, "choose() should throw when all accounts/projects are quota_exhausted.");

        // Persisted journal owner never switches even when that SA is unhealthy.
        temp_scope_t scope{ "lgo_stage2_routing" };
        load_task_t task;
        task.m_session = session;
        task.m_journal = task_journal_t::create({{"kind", "upload-file"}, {"path", "x"}, {"pos", "r"},
                                                 {"owner:chunk-0", "sa1@projA"}});
        check(task_owner(task, "chunk-0") == "sa1@projA",
              "Persisted journal owner changed despite existing allocation.");

        std::puts("PASS: AIMD window (debounced shrink + round growth), leases, and health-aware choose().");
    }

    auto test_parallel_provision() -> void
    {
        temp_scope_t scope{ "lgo_stage2_provision" };
        const std::string setup_id(64, 'a');

        std::mutex state_mutex;
        std::atomic_size_t active_proj_calls{ 0 };
        std::atomic_size_t max_proj_calls{ 0 };
        std::map<std::string, std::size_t> active_sa_calls;
        std::map<std::string, std::size_t> max_sa_calls;
        std::set<std::string> active_projects;
        std::map<std::string, std::string> number_to_project;
        std::set<std::string> enabled_drive_projects;
        std::atomic_size_t next_proj_num{ 10000 };
        std::atomic_size_t post_count{ 0 };

        auto bump_max = [](std::atomic_size_t& cur, std::atomic_size_t& hi)
        {
            const auto v = cur.fetch_add(1) + 1;
            auto prev = hi.load();
            while (v > prev && !hi.compare_exchange_weak(prev, v)) {}
        };

        const auto pem = generate_rsa_pem();
        cloud_transport_fn mock_transport = [&](const std::string& method, const std::string& url,
                                                const std::string& body,
                                                const std::shared_ptr<request_control_t>&) -> oauth_response_t
        {
            if (method == "POST" && url == "https://cloudresourcemanager.googleapis.com/v3/projects")
            {
                post_count.fetch_add(1);
                bump_max(active_proj_calls, max_proj_calls);
                std::this_thread::sleep_for(std::chrono::milliseconds{ 15 });
                const auto parsed = nlohmann::json::parse(body);
                const auto project_id = parsed.at("projectId").get<std::string>();
                {
                    std::lock_guard lock{ state_mutex };
                    active_projects.insert(project_id);
                }
                active_proj_calls.fetch_sub(1);
                return { 200, nlohmann::json{{"name", "operations/proj-" + project_id}, {"done", true}}.dump() };
            }
            if (method == "GET" && url.starts_with("https://cloudresourcemanager.googleapis.com/v3/projects/"))
            {
                const auto project_id = url.substr(std::string_view{ "https://cloudresourcemanager.googleapis.com/v3/projects/" }.size());
                std::string proj_num;
                {
                    std::lock_guard lock{ state_mutex };
                    for (const auto& [num, id] : number_to_project)
                    {
                        if (id == project_id) { proj_num = num; break; }
                    }
                    if (proj_num.empty())
                    {
                        proj_num = std::to_string(next_proj_num.fetch_add(1));
                        number_to_project[proj_num] = project_id;
                    }
                }
                return { 200, nlohmann::json{{"projectId", project_id},
                                              {"name", "projects/" + proj_num},
                                              {"state", "ACTIVE"},
                                              {"displayName", "storage-ai"}}.dump() };
            }
            if (method == "POST" && url.ends_with("/services:batchEnable"))
            {
                post_count.fetch_add(1);
                const auto req = nlohmann::json::parse(body);
                check(req.at("serviceIds")[0] == "drive.googleapis.com", "Unexpected service enable call.");
                const auto prefix = std::string_view{ "https://serviceusage.googleapis.com/v1/projects/" };
                const auto rest = url.substr(prefix.size());
                const auto proj_num = rest.substr(0, rest.find('/'));
                {
                    std::lock_guard lock{ state_mutex };
                    enabled_drive_projects.insert(number_to_project.at(proj_num));
                }
                return { 200, nlohmann::json{{"name", "operations/svc-enable"}, {"done", true}}.dump() };
            }
            if (method == "POST" && url.ends_with("/serviceAccounts"))
            {
                post_count.fetch_add(1);
                const auto prefix = std::string_view{ "https://iam.googleapis.com/v1/projects/" };
                const auto rest = url.substr(prefix.size());
                const auto proj = rest.substr(0, rest.find('/'));
                {
                    std::lock_guard lock{ state_mutex };
                    check(active_projects.contains(proj), "SA created before project ACTIVE.");
                    check(enabled_drive_projects.contains(proj), "SA created before Drive API enabled.");
                    const auto cur = ++active_sa_calls[proj];
                    if (cur > max_sa_calls[proj]) max_sa_calls[proj] = cur;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{ 15 });
                const auto name = nlohmann::json::parse(body).at("accountId").get<std::string>();
                {
                    std::lock_guard lock{ state_mutex };
                    --active_sa_calls[proj];
                }
                return { 200, nlohmann::json{{"email", name + "@" + proj + ".iam.gserviceaccount.com"},
                                              {"disabled", false}}.dump() };
            }
            if (method == "POST" && url.ends_with("/keys"))
            {
                post_count.fetch_add(1);
                // Extract project & email from URL: .../projects/{proj}/serviceAccounts/{email}/keys
                const auto prefix = std::string_view{ "https://iam.googleapis.com/v1/projects/" };
                const auto rest = url.substr(prefix.size());
                const auto proj = rest.substr(0, rest.find('/'));
                const auto sa_pos = rest.find("/serviceAccounts/") + std::string_view{ "/serviceAccounts/" }.size();
                auto encoded_email = rest.substr(sa_pos, rest.find("/keys") - sa_pos);
                const auto at_pos = encoded_email.find("%40");
                if (at_pos != std::string::npos) encoded_email.replace(at_pos, 3, "@");

                const auto key_json = nlohmann::json{
                    {"type", "service_account"},
                    {"project_id", proj},
                    {"client_email", encoded_email},
                    {"private_key", pem}
                }.dump();
                const auto b64 = base64url_encode(std::move(key_json));
                return { 200, nlohmann::json{
                    {"name", "projects/" + proj + "/serviceAccounts/" + encoded_email + "/keys/key1"},
                    {"privateKeyData", b64}}.dump() };
            }
            return { 404, "{}" };
        };

        std::atomic_size_t probed_count{ 0 };
        cloud_probe_fn mock_probe = [&](const std::filesystem::path& key_path,
                                        const std::shared_ptr<request_control_t>&,
                                        std::chrono::seconds timeout)
        {
            check(std::filesystem::exists(key_path), "Key missing at probe time.");
            check(timeout == std::chrono::seconds{ 90 }, "Unexpected probe timeout.");
            probed_count.fetch_add(1);
        };

        auto control = std::make_shared<request_control_t>();
        std::atomic_size_t completed{ 0 };
        const std::vector<std::size_t> counts{ 3, 3, 3, 3 };

        const auto addresses = google_cloud_provision_with_transport(
            nullptr, control, setup_id, counts, completed, mock_transport, mock_probe);

        check(addresses.size() == 12 && completed.load() == 12 && probed_count.load() == 12,
              "Provision did not complete all 12 SAs.");
        check(max_proj_calls.load() <= 2, "Exceeded max 2 concurrent projects.");
        for (const auto& [proj, hi] : max_sa_calls)
            check(hi <= 2, "Exceeded max 2 concurrent SAs in project " + proj);

        // Check deterministic project/SA ordering.
        for (std::size_t i = 0; i < 4; ++i)
        {
            const auto base_prefix = "storage-1@" + addresses[i * 3].substr(addresses[i * 3].find('@') + 1);
            check(addresses[i * 3] == base_prefix, "Project row ordering mismatch.");
            check(addresses[i * 3 + 1].starts_with("storage-2@"), "SA 2 ordering mismatch.");
            check(addresses[i * 3 + 2].starts_with("storage-3@"), "SA 3 ordering mismatch.");
        }

        // Verify zero lost writes in key/accounts.json and known projects.
        const auto managed = nlohmann::json::parse(storage_read("key/accounts.json"));
        check(managed.size() == 12, "accounts.json lost entries under concurrent writes.");
        for (const auto& addr : addresses) check(managed.contains(addr), "Missing SA in accounts.json: " + addr);
        const auto known = nlohmann::json::parse(
            storage_read(std::filesystem::path{ "cloud_project/known" } / storage_digest("offline")));
        check(known.size() == 4, "known projects file lost entries.");

        // Verify cancellation mid-flight stops new dispatch cleanly.
        const std::string cancel_setup(64, 'b');
        auto cancel_control = std::make_shared<request_control_t>();
        std::atomic_size_t cancel_completed{ 0 };
        std::atomic_size_t cancel_posts{ 0 };
        cloud_transport_fn cancel_transport = [&](const std::string& method, const std::string& url,
                                                  const std::string& body,
                                                  const std::shared_ptr<request_control_t>& ctl) -> oauth_response_t
        {
            if (method == "POST") cancel_posts.fetch_add(1);
            if (url.ends_with("/projects") && cancel_posts.load() >= 1)
                cancel_control->cancel();
            return mock_transport(method, url, body, ctl);
        };
        bool cancelled_threw{};
        try
        {
            google_cloud_provision_with_transport(
                nullptr, cancel_control, cancel_setup, { 3, 3, 3, 3 }, cancel_completed, cancel_transport, mock_probe);
        }
        catch (const std::exception&)
        {
            cancelled_threw = true;
        }
        check(cancelled_threw, "Cancelled provision did not throw.");
        const auto posts_after_return = cancel_posts.load();
        std::this_thread::sleep_for(std::chrono::milliseconds{ 40 });
        check(cancel_posts.load() == posts_after_return, "Detached worker continued posting after provision returned.");

        std::puts("PASS: parallel provisioning (<=2 proj x <=2 SA, ordered, atomic registries, probe, clean cancel).");
    }

    auto test_stage2_p1_hardening(const std::string& pem) -> void
    {
        temp_scope_t scope{ "lgo_stage2_p1" };
        lgo::init_logfile("logfile/stage2_p1.txt");
        http_error_log_codes_set({ 403, 429, 503 });
        struct reset_t
        {
            ~reset_t()
            {
                http_error_log_codes_set({});
                google_account_t::set_test_clock({});
                google_account_t::set_token_endpoint_for_test({});
                google_easy_t::set_api_host_for_test({});
            }
        } reset_guard;

        std::atomic_size_t token_calls{ 0 };
        std::atomic_int oauth_mode{ 0 }; // 0=ok, 1=429 then 503 then ok, 2=hang/503 always
        std::atomic_size_t drive_calls{ 0 };
        std::atomic_size_t batch_calls{ 0 };
        std::atomic_int api_mode{ 0 }; // 0=403 authError->200, 1=batch(400+429), 2=about hang/503, 3=batch(200+403 rateLimitExceeded)

        loopback_server_t server{ [&](const std::string&, const std::string& target, const std::string& raw)
            -> loopback_server_t::response_t
        {
            if (target == "/oauth-token")
            {
                const auto n = token_calls.fetch_add(1);
                const auto mode = oauth_mode.load();
                if (mode == 1)
                {
                    if (n == 0)
                        return { 429, "Too Many Requests", {{"Retry-After", "0"}}, R"({"error":"rate_limit"})" };
                    if (n == 1)
                        return { 503, "Service Unavailable", {{"Retry-After", "0"}}, R"({"error":"unavailable"})" };
                }
                if (mode == 2)
                {
                    return { 503, "Service Unavailable", {{"Retry-After", "1"}}, R"({"error":"unavailable"})" };
                }
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         std::format(R"({{"access_token":"tok-{}","expires_in":3600}})", n) };
            }
            if (target.starts_with("/drive/v3/files/paused_file"))
            {
                return { 200, "OK", {{"Content-Type", "application/json"}}, R"({"id":"paused_file"})" };
            }
            if (target.starts_with("/drive/v3/files/PERSISTENT_401"))
            {
                drive_calls.fetch_add(1);
                return { 401, "Unauthorized", {{"Content-Type", "application/json"}},
                         R"({"error":{"errors":[{"reason":"authError"}]}})" };
            }
            if (target.starts_with("/drive/v3/files/RAW_SECRET_FILE_ID_777"))
            {
                const auto n = drive_calls.fetch_add(1);
                if (n == 0)
                {
                    return { 403, "Forbidden", {{"Content-Type", "application/json"}},
                             R"({"error":{"errors":[{"reason":"authError","message":"Expired auth"}]}})" };
                }
                return { 200, "OK", {{"Content-Type", "application/json"}}, R"({"id":"RAW_SECRET_FILE_ID_777"})" };
            }
            if (target.starts_with("/drive/v3/about"))
            {
                if (api_mode.load() == 2)
                {
                    return { 503, "Service Unavailable", {{"Retry-After", "1"}},
                             R"({"error":{"errors":[{"reason":"backendError"}]}})" };
                }
                return { 200, "OK", {{"Content-Type", "application/json"}}, R"({"user":{"emailAddress":"x"}})" };
            }
            if (target == "/batch/drive/v3")
            {
                const auto b = batch_calls.fetch_add(1);
                const std::string boundary = "p1_batch";
                if (api_mode.load() == 0)
                {
                    if (b == 0)
                    {
                        check(raw.contains("Bearer tok-"), "Expected Bearer token on batch.");
                        std::string body =
                            "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-0\r\n\r\n"
                            "HTTP/1.1 403 Forbidden\r\nContent-Type: application/json\r\n\r\n"
                            "{\"error\":{\"errors\":[{\"reason\":\"authError\"}]}}\r\n"
                            "--" + boundary + "--\r\n";
                        return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, body };
                    }
                    std::string body =
                        "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-0\r\n\r\n"
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"id\":\"ok\"}\r\n"
                        "--" + boundary + "--\r\n";
                    return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, body };
                }
                if (api_mode.load() == 3)
                {
                    // part 0 = 200, part 1 = 403 rateLimitExceeded (one account's limit)
                    std::string body =
                        "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-0\r\n\r\n"
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"id\":\"p0\"}\r\n"
                        "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-1\r\n\r\n"
                        "HTTP/1.1 403 Forbidden\r\nContent-Type: application/json\r\n\r\n"
                        "{\"error\":{\"errors\":[{\"reason\":\"rateLimitExceeded\"}]}}\r\n"
                        "--" + boundary + "--\r\n";
                    return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, body };
                }
                // api_mode == 1: part 0 = 400 permanent_client, part 1 = 429 rateLimitExceeded (project-scoped)
                std::string body =
                    "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-0\r\n\r\n"
                    "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\n\r\n"
                    "{\"error\":{\"errors\":[{\"reason\":\"badRequest\"}]}}\r\n"
                    "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-1\r\n\r\n"
                    "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 2\r\nContent-Type: application/json\r\n\r\n"
                    "{\"error\":{\"errors\":[{\"reason\":\"rateLimitExceeded\"}]}}\r\n"
                    "--" + boundary + "--\r\n";
                return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, body };
            }
            return { 404, "Not Found", {}, "{}" };
        }, 64 };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/oauth-token");
        google_easy_t::set_api_host_for_test(server.base_url());

        // 1. 403 authError refreshes token in BOTH direct and batch requests + sanitized Drive ID & account logs.
        {
            auto account = std::make_shared<google_account_t>("p1-auth@proj-h.iam.gserviceaccount.com", pem);
            google_rate_limiter_t local_limiter;
            google_easy_t direct;
            direct.set_rate_limiter(&local_limiter);
            direct.m_account_context = account;
            direct.host_set(server.base_url());
            direct.path_set("/drive/v3/files/RAW_SECRET_FILE_ID_777");
            direct.method_get();
            direct.run();
            check(direct.valid() && token_calls.load() == 2 && drive_calls.load() == 2,
                  "Direct 403 authError did not trigger token refresh and retry.");

            token_calls.store(0);
            api_mode.store(0);
            google_batch_t batch;
            batch.set_rate_limiter(&local_limiter);
            batch.m_account_context = account;
            batch.host_set(server.base_url());
            batch.path_set("/drive/v3");
            auto& p0 = batch.request_add_handle();
            p0.path_set("/drive/v3/files/RAW_SECRET_FILE_ID_777");
            p0.method_set("GET");
            batch.method_post();
            batch.run();
            check(batch.valid() && token_calls.load() == 1 && batch_calls.load() == 2,
                  "Batch 403 authError did not trigger token refresh and retry.");

            // Persistent 401 in direct method_single() mode must fail after at most 1 refresh retry.
            drive_calls.store(0);
            google_batch_t single_401;
            single_401.set_rate_limiter(&local_limiter);
            single_401.m_account_context = account;
            auto& sp = single_401.request_add_handle();
            sp.path_set("/drive/v3/files/PERSISTENT_401");
            sp.method_set("GET");
            single_401.method_single();
            bool threw_401{};
            try { single_401.run(); }
            catch (const std::exception&) { threw_401 = true; }
            check(threw_401 && drive_calls.load() == 2,
                  "method_single() persistent 401 did not stop after 1 auth retry (calls=" +
                  std::to_string(drive_calls.load()) + ").");
            account->stop();
        }

        // 2. Batch with 400 permanent_client + 429 rateLimitExceeded shrinks BOTH SA & project AIMD windows.
        {
            api_mode.store(1);
            google_rate_limiter_t::config_t cfg{};
            cfg.sa_init = 8;
            cfg.sa_min = 1;
            cfg.proj_init = 12;
            cfg.proj_min = 2;
            google_rate_limiter_t limiter{ cfg };
            auto account = std::make_shared<google_account_t>("p1-aimd@proj-aimd.iam.gserviceaccount.com", pem);
            google_batch_t batch;
            batch.set_rate_limiter(&limiter);
            batch.m_account_context = account;
            batch.host_set(server.base_url());
            batch.path_set("/drive/v3");
            for (int i = 0; i < 2; ++i)
            {
                auto& p = batch.request_add_handle();
                p.path_set("/drive/v3/files/p" + std::to_string(i));
                p.method_set("GET");
            }
            batch.method_post();
            batch.run_try();
            batch.release_dispatch_slot(batch.valid(), true);
            check(batch.error_class() == http_error_class_t::permanent_client,
                  "Mixed 400+429 batch error_class should stay permanent_client.");
            check(limiter.account_window("p1-aimd@proj-aimd.iam.gserviceaccount.com") == 4,
                  "Concurrent 400+429 batch failed to shrink SA window.");
            check(limiter.project_window("proj-aimd.iam.gserviceaccount.com") == 6,
                  "Concurrent 400+429 batch failed to shrink project window for rateLimitExceeded.");
            account->stop();
        }

        // 2b. A 403 rateLimitExceeded part slows down only the account that was refused.
        {
            api_mode.store(3);
            google_rate_limiter_t::config_t cfg{};
            cfg.sa_init = 8;
            cfg.sa_min = 1;
            cfg.proj_init = 12;
            cfg.proj_min = 2;
            google_rate_limiter_t limiter{ cfg };
            auto account = std::make_shared<google_account_t>("p1-user@proj-user.iam.gserviceaccount.com", pem);
            google_batch_t batch;
            batch.set_rate_limiter(&limiter);
            batch.m_account_context = account;
            batch.host_set(server.base_url());
            batch.path_set("/drive/v3");
            for (int i = 0; i < 2; ++i)
            {
                auto& p = batch.request_add_handle();
                p.path_set("/drive/v3/files/u" + std::to_string(i));
                p.method_set("GET");
            }
            batch.method_post();
            batch.run_try();
            batch.release_dispatch_slot(batch.valid(), true);
            check(batch.error_class() == http_error_class_t::rate_limited,
                  "200+403 rateLimitExceeded batch should be rate_limited.");
            check(limiter.account_window("p1-user@proj-user.iam.gserviceaccount.com") == 4,
                  "403 rateLimitExceeded did not shrink the refused account's window.");
            check(limiter.project_window("proj-user.iam.gserviceaccount.com") == 12,
                  "403 rateLimitExceeded of one account shrank the whole project's window.");
            check(!limiter.health("proj-user.iam.gserviceaccount.com", "p2-user@proj-user.iam.gserviceaccount.com").in_cooldown,
                  "403 rateLimitExceeded of one account put the other accounts of the project in cooldown.");
            check(limiter.health("proj-user.iam.gserviceaccount.com", "p1-user@proj-user.iam.gserviceaccount.com").in_cooldown,
                  "403 rateLimitExceeded did not put the refused account in cooldown.");
            account->stop();
        }

        // 3. Quota exhausted: 2xx GET must NOT clear storageQuotaExceeded; 2xx POST clears account quota;
        //    dailyLimitExceeded on project is not cleared by 2xx.
        {
            google_rate_limiter_t limiter;
            limiter.record_quota_exhausted("projQ", "sa1@projQ", "storageQuotaExceeded");
            check(limiter.health("projQ", "sa1@projQ").quota_exhausted, "SA quota not marked.");
            limiter.record_success("projQ", "sa1@projQ", false); // GET 2xx
            check(limiter.health("projQ", "sa1@projQ").quota_exhausted, "Read 2xx prematurely cleared SA quota_exhausted.");
            limiter.record_success("projQ", "sa1@projQ", true); // Write POST 2xx
            check(!limiter.health("projQ", "sa1@projQ").quota_exhausted, "Write 2xx did not clear SA quota_exhausted.");

            limiter.record_quota_exhausted("projD", "sa2@projD", "dailyLimitExceeded");
            limiter.record_success("projD", "sa2@projD", true);
            check(limiter.health("projD", "sa2@projD").quota_exhausted, "dailyLimitExceeded project quota cleared by 2xx.");
        }

        // 4. run_try() interrupted during dispatch wait or transfer leaks 0 slots & applies 0 shrink.
        {
            google_rate_limiter_t::config_t cfg{};
            cfg.sa_init = 4;
            cfg.proj_init = 8;
            google_rate_limiter_t limiter{ cfg };
            auto account = std::make_shared<google_account_t>("p1-pause@proj-pause.iam.gserviceaccount.com", pem);
            auto control = std::make_shared<request_control_t>();
            google_easy_t easy;
            easy.set_rate_limiter(&limiter);
            easy.m_account_context = account;
            easy.control_set(control);
            easy.host_set(server.base_url());
            easy.path_set("/drive/v3/files/paused_file");
            easy.method_get();

            control->pause(true);
            std::thread resume_thread([&]
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{ 40 });
                control->pause(false);
            });
            api_mode.store(0);
            drive_calls.store(1); // skip first 403
            easy.run();
            resume_thread.join();
            const auto inf = limiter.inflight("proj-pause.iam.gserviceaccount.com",
                                              "p1-pause@proj-pause.iam.gserviceaccount.com");
            check(inf.first == 0 && inf.second == 0, "Interrupted run_try leaked AIMD slot.");
            check(limiter.account_window("p1-pause@proj-pause.iam.gserviceaccount.com") == 4,
                  "Pause/resume incorrectly shrank AIMD window.");
            account->stop();
        }

        // 5. OAuth token worker retries 429 and 503 with Retry-After + never misreports 503 as invalid_grant.
        {
            oauth_mode.store(1);
            token_calls.store(0);
            google_account_t account{ "p1-oauth@proj-o.iam.gserviceaccount.com", pem };
            account.set_new_key_grace(google_account_t::clock_now(), std::chrono::seconds{ 90 });
            const auto tok = account.get_token({});
            check(tok == "tok-2" && token_calls.load() == 3,
                  "OAuth worker did not retry 429 + 503.");
            account.stop();

            // Pure 503 timeout during grace window must NOT mention invalid_grant.
            oauth_mode.store(2);
            token_calls.store(0);
            const auto key_path = std::filesystem::path{ "p1_probe_key.json" };
            storage_atomic_write(key_path, nlohmann::json{
                {"client_email", "p1-timeout@proj-o.iam.gserviceaccount.com"},
                {"private_key", pem}
            }.dump());
            bool probe_failed{};
            std::string probe_err;
            try
            {
                google_cloud_probe_account(key_path, std::make_shared<request_control_t>(), std::chrono::seconds{ 1 });
            }
            catch (const std::exception& e)
            {
                probe_failed = true;
                probe_err = e.what();
            }
            check(probe_failed && !probe_err.contains("invalid_grant"),
                  "503 timeout probe misreported as invalid_grant: " + probe_err);

            // Probe bounded across /drive/v3/about as well (token succeeds, /about 503s past deadline).
            oauth_mode.store(0);
            api_mode.store(2);
            bool about_timed_out{};
            try
            {
                google_cloud_probe_account(key_path, std::make_shared<request_control_t>(), std::chrono::seconds{ 1 });
            }
            catch (const std::exception&)
            {
                about_timed_out = true;
            }
            check(about_timed_out, "google_cloud_probe_account did not bound /about within shared deadline.");
        }

        const auto p1_log = storage_read("logfile/stage2_p1.txt");
        check(!p1_log.contains("p1-auth@proj-h.iam.gserviceaccount.com") &&
              !p1_log.contains("RAW_SECRET_FILE_ID_777"),
              "Stage 2 P1 logfile leaked raw account email or Drive object ID!");

        std::puts("PASS: Stage 2 P1 fixes (403 authError, mixed 400+429 AIMD, quota reset gating, pause slot leak, OAuth 429/503 + deadline, log redaction).");
    }
}

auto main() -> int
{
    struct wsa_guard_t
    {
        wsa_guard_t()
        {
            WSADATA data{};
            if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
                throw std::runtime_error{ "WSAStartup failed." };
        }
        ~wsa_guard_t() { WSACleanup(); }
    } wsa_guard;

    try
    {
        const auto pem = generate_rsa_pem();
        test_error_classification_and_privacy(pem);
        test_oauth_grace_window(pem);
        test_aimd_and_routing();
        test_parallel_provision();
        test_stage2_p1_hardening(pem);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
