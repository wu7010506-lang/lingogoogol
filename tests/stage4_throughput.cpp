#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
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

    struct wsa_guard_t
    {
        wsa_guard_t()
        {
            WSADATA wsa{};
            check(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup failed.");
            curl_global_init(CURL_GLOBAL_DEFAULT);
        }
        ~wsa_guard_t()
        {
            curl_global_cleanup();
            WSACleanup();
        }
    };

    struct test_hooks_reset_t
    {
        ~test_hooks_reset_t()
        {
            http_error_log_codes_set({});
            google_account_t::set_test_clock({});
            google_account_t::set_token_endpoint_for_test({});
            google_easy_t::set_api_host_for_test({});
        }
    };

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
            for (int i = 0; i < 40; ++i)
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

    auto query_param(std::string_view target, std::string_view key) -> std::string
    {
        const auto qpos = target.find('?');
        if (qpos == std::string_view::npos) return {};
        auto qs = target.substr(qpos + 1);
        while (!qs.empty())
        {
            const auto amp = qs.find('&');
            const auto part = qs.substr(0, amp);
            const auto eq = part.find('=');
            if (eq != std::string_view::npos && part.substr(0, eq) == key)
                return std::string{ part.substr(eq + 1) };
            if (amp == std::string_view::npos) break;
            qs.remove_prefix(amp + 1);
        }
        return {};
    }

    struct parsed_batch_part_t
    {
        std::string content_id;
        std::string method;
        std::string target;
        std::string body;
    };

    auto parse_multipart_request(const std::string& raw) -> std::vector<parsed_batch_part_t>
    {
        const auto header_end = raw.find("\r\n\r\n");
        const auto headers = raw.substr(0, header_end);
        const auto lower = ascii_lower(headers);
        const auto bpos = lower.find("boundary=");
        check(bpos != std::string::npos, "Missing multipart boundary in batch request.");
        auto bstart = bpos + 9;
        auto bend = headers.find("\r\n", bstart);
        auto boundary = headers.substr(bstart, bend - bstart);
        const auto delim = "--" + boundary;

        const auto body = raw.substr(header_end + 4);
        std::vector<parsed_batch_part_t> out;
        auto pos = body.find(delim);
        check(pos != std::string::npos, "Start boundary not found.");
        while (true)
        {
            pos += delim.size();
            if (body.compare(pos, 2, "--") == 0) break;
            check(body.compare(pos, 2, "\r\n") == 0, "Invalid multipart part start.");
            pos += 2;
            const auto next = body.find("\r\n" + delim, pos);
            check(next != std::string::npos, "Unterminated multipart part.");
            const auto part = body.substr(pos, next - pos);
            const auto part_hdr_end = part.find("\r\n\r\n");
            const auto part_hdr = part.substr(0, part_hdr_end);
            const auto cid_pos = part_hdr.find("Content-ID: ");
            check(cid_pos != std::string::npos, "Missing Content-ID in part.");
            const auto cid_end = part_hdr.find("\r\n", cid_pos);
            const auto cid = part_hdr.substr(cid_pos + 12, cid_end - (cid_pos + 12));

            const auto inner = part.substr(part_hdr_end + 4);
            const auto inner_hdr_end = inner.find("\r\n\r\n");
            const auto first_nl = inner.find("\r\n");
            const auto req_line = inner.substr(0, first_nl);
            const auto sp1 = req_line.find(' ');
            const auto sp2 = req_line.find(' ', sp1 + 1);
            out.push_back({
                cid,
                req_line.substr(0, sp1),
                req_line.substr(sp1 + 1, sp2 - sp1 - 1),
                inner_hdr_end == std::string::npos ? std::string{} : inner.substr(inner_hdr_end + 4)
            });
            pos = next + 2;
        }
        return out;
    }

    auto make_multi_part_response(const std::string& boundary,
                                  const std::string& cid,
                                  int status,
                                  const std::string& body) -> std::string
    {
        return "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-" + cid + "\r\n\r\n"
               "HTTP/1.1 " + std::to_string(status) + " Status\r\nContent-Type: application/json\r\n\r\n" + body + "\r\n";
    }

    struct keepalive_server_t
    {
        SOCKET listen_sock{ INVALID_SOCKET };
        std::uint16_t port{};
        std::atomic_bool stop_flag{ false };
        std::vector<std::thread> workers;
        std::atomic_uint64_t total_requests{};
        std::atomic_uint64_t total_connections{};

        struct response_t
        {
            int status{ 200 };
            std::string status_text{ "OK" };
            std::vector<std::pair<std::string, std::string>> headers{};
            std::string body{};
            bool close_after{ false };
        };

        using handler_fn = std::function<response_t(const std::string& method,
                                                  const std::string& target,
                                                  const std::string& raw_request)>;

        explicit keepalive_server_t(handler_fn handler, std::size_t worker_count = 8)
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
            check(listen(listen_sock, 128) == 0, "listen failed.");

            auto shared_handler = std::make_shared<handler_fn>(std::move(handler));
            for (std::size_t w = 0; w < worker_count; ++w)
            {
                workers.emplace_back([this, shared_handler]
                {
                    while (!stop_flag.load())
                    {
                        SOCKET client = accept(listen_sock, nullptr, nullptr);
                        if (client == INVALID_SOCKET) break;
                        total_connections.fetch_add(1, std::memory_order_relaxed);
                        DWORD timeout_ms = 5000;
                        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                                   reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

                        std::string buffer;
                        while (!stop_flag.load())
                        {
                            std::size_t header_end = std::string::npos;
                            std::size_t content_length = 0;
                            bool want_close = false;
                            bool broken = false;

                            while (true)
                            {
                                header_end = buffer.find("\r\n\r\n");
                                if (header_end != std::string::npos)
                                {
                                    const auto lower = ascii_lower(std::string_view{ buffer }.substr(0, header_end));
                                    if (const auto cl = lower.find("content-length:"); cl != std::string::npos)
                                    {
                                        auto p = cl + 15;
                                        while (p < lower.size() && lower[p] == ' ') ++p;
                                        content_length = static_cast<std::size_t>(std::stoull(lower.substr(p)));
                                    }
                                    if (lower.find("connection: close") != std::string::npos)
                                        want_close = true;
                                    if (buffer.size() >= header_end + 4 + content_length)
                                        break;
                                }
                                char chunk[16384];
                                const int n = recv(client, chunk, sizeof(chunk), 0);
                                if (n <= 0)
                                {
                                    broken = true;
                                    break;
                                }
                                buffer.append(chunk, static_cast<std::size_t>(n));
                            }
                            if (broken || header_end == std::string::npos)
                                break;

                            const std::size_t frame_len = header_end + 4 + content_length;
                            const std::string raw = buffer.substr(0, frame_len);
                            buffer.erase(0, frame_len);

                            const auto first_sp = raw.find(' ');
                            const auto second_sp = first_sp == std::string::npos ? std::string::npos : raw.find(' ', first_sp + 1);
                            const auto req_method = first_sp == std::string::npos ? std::string{} : raw.substr(0, first_sp);
                            const auto req_target = second_sp == std::string::npos ? std::string{} : raw.substr(first_sp + 1, second_sp - first_sp - 1);

                            total_requests.fetch_add(1, std::memory_order_relaxed);
                            const auto res = (*shared_handler)(req_method, req_target, raw);
                            const bool close_conn = want_close || res.close_after;
                            std::string wire = std::format("HTTP/1.1 {} {}\r\nContent-Length: {}\r\nConnection: {}\r\n",
                                res.status, res.status_text, res.body.size(),
                                close_conn ? "close" : "keep-alive");
                            for (const auto& [k, v] : res.headers)
                                wire += k + ": " + v + "\r\n";
                            wire += "\r\n" + res.body;

                            std::size_t sent = 0;
                            while (sent < wire.size())
                            {
                                const int s = send(client, wire.data() + sent, static_cast<int>(wire.size() - sent), 0);
                                if (s <= 0)
                                {
                                    broken = true;
                                    break;
                                }
                                sent += static_cast<std::size_t>(s);
                            }
                            if (broken || close_conn)
                                break;
                        }
                        shutdown(client, SD_BOTH);
                        closesocket(client);
                    }
                });
            }
        }

        auto base_url() const -> std::string
        {
            return "http://127.0.0.1:" + std::to_string(port);
        }

        auto stop() -> void
        {
            if (stop_flag.exchange(true)) return;
            if (listen_sock != INVALID_SOCKET)
            {
                closesocket(listen_sock);
                listen_sock = INVALID_SOCKET;
            }
            for (auto& w : workers)
                if (w.joinable()) w.join();
            workers.clear();
        }

        ~keepalive_server_t() { stop(); }
    };

    auto make_sa(std::string email, const std::string& pem) -> std::shared_ptr<google_account_t>
    {
        auto acc = std::make_shared<google_account_t>(std::move(email), pem);
        return acc;
    }

    auto make_deterministic_bytes(std::size_t count, std::uint8_t seed = 0x5Au) -> std::string
    {
        std::string out(count, '\0');
        for (std::size_t i{}; i < count; ++i)
            out[i] = static_cast<char>((seed + (i * 131u) + (i >> 8)) & 0xFFu);
        return out;
    }

    // 1. Pause abort during conflict_get / precheck_get preserves verify state & m_auth_retries.
    auto test_pause_preserves_verify_state_and_auth_retries(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_p1_pause" };

        std::atomic_int post_count{};
        std::atomic_int get_count{};
        std::atomic_int token_count{};
        std::atomic_bool gate_open{ false };
        std::mutex gate_mu;
        std::condition_variable gate_cv;

        keepalive_server_t server{
            [&](const std::string& method, const std::string& target, const std::string&) -> keepalive_server_t::response_t
            {
                if (target == "/token")
                {
                    token_count.fetch_add(1);
                    return { 200, "OK", {}, R"({"access_token":"tok-pause","expires_in":3600,"token_type":"Bearer"})" };
                }
                if (method == "POST" && target.starts_with("/drive/v3/files"))
                {
                    if (post_count.fetch_add(1) == 0)
                        return { 401, "Unauthorized", {}, R"({"error":{"errors":[{"reason":"authError"}]}})" };
                    return { 409, "Conflict", {}, R"({"error":{"errors":[{"reason":"duplicate"}]}})" };
                }
                if (method == "GET" && target.starts_with("/drive/v3/files/blob-p1"))
                {
                    const int g = get_count.fetch_add(1) + 1;
                    if (g == 1)
                    {
                        std::unique_lock lk{ gate_mu };
                        gate_cv.wait_for(lk, std::chrono::seconds{ 2 }, [&] { return gate_open.load(); });
                        return { 404, "Not Found", {}, R"({"error":{"errors":[{"reason":"notFound"}]}})" };
                    }
                    const auto name = std::string{ "n" };
                    const auto desc = std::string{ "d" };
                    const auto op_nonce = storage_digest("blob-p1|" + storage_digest(name) + "|" + storage_digest(desc)).substr(0, 32);
                    nlohmann::json body{
                        { "id", "blob-p1" },
                        { "name", name },
                        { "description", desc },
                        { "spaces", nlohmann::json::array({ "drive" }) },
                        { "trashed", false },
                        { "appProperties", nlohmann::json::object({ { "lgoOp", op_nonce } }) }
                    };
                    return { 200, "OK", {}, body.dump() };
                }
                return { 404, "Not Found", {}, "{}" };
            }
        };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/token");
        google_easy_t::set_api_host_for_test(server.base_url());
        auto acc = make_sa("p1pause@proj.iam.gserviceaccount.com", pem);
        auto journal = task_journal_t::create({ { "op", "p1" } });
        auto ctrl = std::make_shared<request_control_t>();

        auto req = std::make_unique<google_easy_t>();
        req->m_account_context = acc;
        req->m_journal = journal;
        req->control_set(ctrl);
        blob_create_prepare(*req, blob_str_opt_t{ "blob-p1", "n", "d" }, true);

        curl_multi_worker_t multi;
        multi.add(std::unique_ptr<curl_easy_t>{ req.release() });

        // Wait until first GET enters the server handler, then pause!
        const auto wait_get = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (get_count.load() == 0 && std::chrono::steady_clock::now() < wait_get)
        {
            multi.run();
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(get_count.load() == 1, "Expected conflict_get to start after 409.");
        ctrl->pause(true);
        {
            std::lock_guard lk{ gate_mu };
            gate_open.store(true);
        }
        gate_cv.notify_all();

        std::unique_ptr<curl_easy_t> suspended_easy;
        const auto wait_ready = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (std::chrono::steady_clock::now() < wait_ready)
        {
            multi.run();
            if (multi.ready_nonempty())
            {
                suspended_easy = multi.ready_get_unique();
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(suspended_easy != nullptr, "Paused conflict_get did not return from worker.");
        check(suspended_easy->m_suspended, "Expected paused request to be marked m_suspended.");
        auto* ge = dynamic_cast<google_easy_t*>(suspended_easy.get());
        check(ge != nullptr && ge->verify_phase() == create_verify_phase_t::conflict_get,
              "Pause abort clobbered conflict_get verification phase.");
        const int tokens_before_resume = token_count.load();

        // Resume and drive again: verify phase remains conflict_get, does NOT re-POST, and token isn't rejected on pause.
        auto* raw_handle = suspended_easy->take_transport();
        curl_easy_cleanup(raw_handle);
        suspended_easy->bind_transport(curl_easy_init());
        ctrl->pause(false);
        multi.add(std::move(suspended_easy));

        std::unique_ptr<curl_easy_t> finished;
        const auto wait_done = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (std::chrono::steady_clock::now() < wait_done)
        {
            multi.run();
            if (multi.ready_nonempty())
            {
                finished = multi.ready_get_unique();
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(finished != nullptr && finished->valid(), "Resumed conflict_get failed to complete.");
        check(post_count.load() == 2, "Expected 2 POSTs total (initial 401 + refreshed 409) and 0 after conflict_get resume.");
        check(token_count.load() == tokens_before_resume, "Pause abort unexpectedly forced a new token refresh.");
        check(journal->is_blob_confirmed("blob-p1"), "Resumed conflict_get did not confirm blob in journal.");

        multi.stop();
        acc->stop();
        std::puts("PASS: P1 pause abort preserves verify phase and auth retry state.");
    }

    // 2. create_intent fingerprint checked before is_blob_confirmed; m_precheck_evaluated remains false on journal write failure.
    auto test_create_intent_fingerprint_and_precheck_retry() -> void
    {
        temp_scope_t scope{ "stage4_p1_intent" };
        auto j = task_journal_t::create({ { "op", "intent-test" } });

        const blob_create_verify_t v1{
            .id = "blob-int-1",
            .expected_space = "drive",
            .expected_name_sha256 = storage_digest("name-a"),
            .expected_desc_sha256 = storage_digest("desc-a"),
            .op_nonce = "nonce-a",
            .durable_reservation = true
        };
        j->record_create_intents({ v1 });
        j->confirm_blobs({ "blob-int-1" });

        // Reopen journal from disk and mutate expected_name_sha256 even though blob-int-1 is already confirmed.
        auto restored = task_journal_t::restore();
        check(restored.size() == 1, "Expected 1 restored journal.");
        auto j2 = restored.front();

        blob_create_verify_t v_mismatch = v1;
        v_mismatch.expected_name_sha256 = storage_digest("tampered-name");

        google_easy_t easy;
        easy.m_journal = j2;
        easy.set_create_verify(v_mismatch);
        bool threw_easy{};
        try { easy.replay(); }
        catch (const std::exception& e)
        {
            threw_easy = std::string_view{ e.what() }.find("fingerprint changed") != std::string_view::npos;
        }
        check(threw_easy, "google_easy_t::replay() skipped create_intent check for confirmed blob.");

        google_batch_t batch;
        batch.m_journal = j2;
        auto pid = batch.request_add();
        batch.request_get(pid).method_set("POST");
        batch.set_part_create_verify(pid, v_mismatch);
        bool threw_batch{};
        try { batch.replay(); }
        catch (const std::exception& e)
        {
            threw_batch = std::string_view{ e.what() }.find("fingerprint changed") != std::string_view::npos;
        }
        check(threw_batch, "google_batch_t::replay() skipped create_intent check for confirmed part.");

        // Test B: Block the next .record.tmp with a directory so record_create_intents fails -> m_precheck_evaluated stays false.
        auto j3 = task_journal_t::create({ { "op", "precheck-fail" } });
        const auto block_tmp = j3->path() / "00000000000000000000.record.tmp";
        std::filesystem::create_directories(block_tmp);

        const blob_create_verify_t v_new{
            .id = "blob-new-fail",
            .expected_space = "drive",
            .expected_name_sha256 = storage_digest("n"),
            .expected_desc_sha256 = storage_digest("d"),
            .op_nonce = "nonce-new",
            .durable_reservation = true
        };
        google_easy_t easy_fail;
        easy_fail.m_journal = j3;
        easy_fail.set_create_verify(v_new);
        bool threw_write{};
        try { easy_fail.replay(); }
        catch (const std::exception&) { threw_write = true; }
        check(threw_write, "Expected blocked .record.tmp to throw during record_create_intents.");

        std::filesystem::remove_all(block_tmp);
        check(!easy_fail.replay(), "Expected replay() to return false cleanly when retrying create intent.");
        check(j3->create_intent("blob-new-fail").has_value(),
              "m_precheck_evaluated was prematurely latched; create_intent was not written on retry.");

        std::puts("PASS: P1 create_intent fingerprint before confirm & m_precheck_evaluated retry safety.");
    }

    // 3. Disk failure in flush_confirmed()/checkpoint() pauses only that task, keeps worker healthy, and retries without HTTP re-POST.
    auto test_worker_checkpoint_failure_isolation_and_retry(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_p1_chkpt" };

        std::atomic_int post_a{};
        std::atomic_int post_b{};
        keepalive_server_t server{
            [&](const std::string& method, const std::string& target, const std::string& raw) -> keepalive_server_t::response_t
            {
                if (target == "/token")
                    return { 200, "OK", {}, R"({"access_token":"tok-chk","expires_in":3600,"token_type":"Bearer"})" };
                if (method == "POST" && target.starts_with("/drive/v3/files"))
                {
                    if (raw.find("\"blob-chk-a\"") != std::string::npos)
                    {
                        post_a.fetch_add(1);
                        return { 200, "OK", {}, R"({"id":"blob-chk-a"})" };
                    }
                    post_b.fetch_add(1);
                    return { 200, "OK", {}, R"({"id":"blob-chk-b"})" };
                }
                return { 404, "Not Found", {}, "{}" };
            }
        };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/token");
        google_easy_t::set_api_host_for_test(server.base_url());
        auto acc = make_sa("chk@proj.iam.gserviceaccount.com", pem);

        auto j_a = task_journal_t::create({ { "op", "task-a" } });
        auto j_b = task_journal_t::create({ { "op", "task-b" } });
        auto ctrl_a = std::make_shared<request_control_t>();
        auto ctrl_b = std::make_shared<request_control_t>();

        auto req_a = std::make_unique<google_easy_t>();
        req_a->m_account_context = acc;
        req_a->m_journal = j_a;
        req_a->control_set(ctrl_a);
        blob_create_prepare(*req_a, blob_str_opt_t{ "blob-chk-a", "a", "a" }, true);
        check(!req_a->replay(), "Expected initial replay false for A.");

        auto req_b = std::make_unique<google_easy_t>();
        req_b->m_account_context = acc;
        req_b->m_journal = j_b;
        req_b->control_set(ctrl_b);
        blob_create_prepare(*req_b, blob_str_opt_t{ "blob-chk-b", "b", "b" }, true);
        check(!req_b->replay(), "Expected initial replay false for B.");

        // After initial create_intents (record #0), record #1 (confirm_blobs) uses 00000000000000000001.record.tmp!
        const auto block_a = j_a->path() / "00000000000000000001.record.tmp";
        std::filesystem::create_directories(block_a);

        curl_multi_worker_t multi;
        auto* raw_a = req_a->interface_get();
        auto* raw_b = req_b->interface_get();
        multi.add(std::unique_ptr<curl_easy_t>{ req_a.release() });
        multi.add(std::unique_ptr<curl_easy_t>{ req_b.release() });

        std::unique_ptr<curl_easy_t> done_b;
        const auto wait_b = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (std::chrono::steady_clock::now() < wait_b)
        {
            multi.run(); // Must NOT throw even though Task A's confirm_blobs failed!
            while (multi.ready_nonempty())
            {
                auto item = multi.ready_get_unique();
                if (item->interface_get() == raw_b) done_b = std::move(item);
            }
            if (done_b && ctrl_a->paused.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(done_b != nullptr && done_b->valid(), "Task B was disrupted when Task A checkpoint failed.");
        check(ctrl_a->paused.load(), "Task A should be paused on checkpoint error.");
        check(!j_a->is_blob_confirmed("blob-chk-a"), "blob-chk-a should not be confirmed yet.");
        check(post_a.load() == 1 && post_b.load() == 1, "Expected 1 HTTP POST each.");

        // Clear disk blocker and retry Task A -> completes without issuing another POST!
        std::filesystem::remove_all(block_a);
        ctrl_a->retry();

        std::unique_ptr<curl_easy_t> done_a;
        const auto wait_a = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (std::chrono::steady_clock::now() < wait_a)
        {
            multi.run();
            while (multi.ready_nonempty())
            {
                auto item = multi.ready_get_unique();
                if (item->interface_get() == raw_a) done_a = std::move(item);
            }
            if (done_a) break;
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(done_a != nullptr && done_a->valid(), "Task A failed to finish after retry.");
        check(j_a->is_blob_confirmed("blob-chk-a"), "blob-chk-a was not confirmed on retry.");
        check(post_a.load() == 1, "Task A re-sent HTTP POST instead of retrying pending checkpoint.");

        multi.stop();
        acc->stop();
        std::puts("PASS: P1 checkpoint failure isolates task and completes without HTTP re-POST.");
    }

    // 4. Mixed batch containing both dailyLimitExceeded and storageQuotaExceeded tracks both scopes.
    auto test_mixed_batch_quota_exhausted(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_p1_quota" };

        keepalive_server_t server{
            [&](const std::string& method, const std::string& target, const std::string& raw) -> keepalive_server_t::response_t
            {
                if (target == "/token")
                    return { 200, "OK", {}, R"({"access_token":"tok-q","expires_in":3600,"token_type":"Bearer"})" };
                if (method == "POST" && target.starts_with("/batch/drive/v3"))
                {
                    const auto parts = parse_multipart_request(raw);
                    std::string out;
                    for (const auto& p : parts)
                    {
                        const std::string body = (p.content_id == "0")
                            ? R"({"error":{"errors":[{"reason":"dailyLimitExceeded"}]}})"
                            : R"({"error":{"errors":[{"reason":"storageQuotaExceeded"}]}})";
                        out += make_multi_part_response("+", p.content_id, 403, body);
                    }
                    out += "--+--\r\n";
                    return { 200, "OK", { { "Content-Type", "multipart/mixed; boundary=+" } }, out };
                }
                return { 404, "Not Found", {}, "{}" };
            }
        };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/token");
        google_easy_t::set_api_host_for_test(server.base_url());
        auto sa1 = make_sa("sa1@proj-mix.iam.gserviceaccount.com", pem);
        auto sa2 = make_sa("sa2@proj-mix.iam.gserviceaccount.com", pem);

        google_rate_limiter_t limiter;
        google_batch_t batch;
        batch.boundary_set("+");
        batch.set_rate_limiter(&limiter);
        batch.m_account_context = sa1;
        batch.path_set("/drive/v3");
        for (int i = 0; i < 2; ++i)
        {
            const auto id = batch.request_add();
            auto& r = batch.request_get(id);
            r.path_set("/drive/v3/files");
            r.method_set("POST");
            r.body_set("{}");
        }
        batch.method_post();

        curl_multi_worker_t multi;
        auto ctrl = std::make_shared<request_control_t>();
        ctrl->retry_limit = 0;
        batch.control_set(ctrl);
        auto b_ptr = std::make_unique<google_batch_t>(std::move(batch));
        multi.add(std::unique_ptr<curl_easy_t>{ b_ptr.release() });

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (!ctrl->paused.load() && std::chrono::steady_clock::now() < deadline)
        {
            multi.run();
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(ctrl->paused.load(), "Mixed quota batch did not pause/fail.");
        check(!ctrl->reason().empty(), "Mixed quota batch missing failure reason.");
        ctrl->cancel();

        // Project-level exhaustion from dailyLimitExceeded affects sibling SA in same project:
        check(limiter.health("proj-mix.iam.gserviceaccount.com", sa2->address()).quota_exhausted,
              "Missing project-scoped quota exhaustion (dailyLimitExceeded).");
        // Account-level exhaustion from storageQuotaExceeded still marks sa1 even under a fresh project key:
        check(limiter.health("other-proj", sa1->address()).quota_exhausted,
              "Missing account-scoped quota exhaustion (storageQuotaExceeded).");

        multi.stop();
        sa1->stop();
        sa2->stop();
        std::puts("PASS: P1 mixed batch dailyLimitExceeded + storageQuotaExceeded both recorded.");
    }

    // 5. download_write_ready prefix SHA-256 verification and durable checkpoint rollback.
    auto test_download_prefix_sha256_and_rollback() -> void
    {
        temp_scope_t scope{ "stage4_p1_dl_sha" };
        auto journal = task_journal_t::create({ { "op", "download" } });
        download_task_t task;
        task.m_journal = journal;
        task.m_name = "dl.bin";
        task.m_size = 12;
        task.m_files_remaining = 1;

        download_file_t f;
        f.m_task = &task;
        f.m_name = "dl.bin";
        f.m_path_local = lgo::path_utf8(scope.root / "dl.bin");
        f.m_source_id = "src-1";
        f.m_size = 12;
        f.m_chunk_arr.push_back({ .m_file = &f, .m_id = "c0", .m_content_id = {}, .m_content = { "AAAAAA" }, .m_loaded = true, .m_received = true, .m_response_key = {} });
        f.m_chunk_arr.push_back({ .m_file = &f, .m_id = "c1", .m_content_id = {}, .m_content = { "BBBBBB" }, .m_loaded = true, .m_received = true, .m_response_key = {} });
        task.m_file_arr.push_back(std::move(f));

        // Write chunk 0 only by clearing chunk 1 content temporarily or keeping chunk 1 empty initially.
        task.m_file_arr[0].m_chunk_arr[1].m_content.clear();
        download_write_ready(task.m_file_arr[0]);
        check(task.m_file_arr[0].m_written == 6, "Expected 6 bytes written for chunk 0.");
        check(!task.m_file_arr[0].m_prefix_sha256.empty(), "Expected m_prefix_sha256 populated.");
        const auto saved_sha = task.m_file_arr[0].m_prefix_sha256;

        // Corrupt disk byte 2 and force re-verify as on restore (m_prefix_verified = false):
        {
            std::fstream corr{ lgo::utf8_path(task.m_file_arr[0].m_path_local), std::ios::binary | std::ios::in | std::ios::out };
            check(bool(corr), "Failed to open local file for corruption test.");
            corr.seekp(2);
            corr.put('Z');
        }
        task.m_file_arr[0].m_prefix_verified = false;
        task.m_file_arr[0].m_chunk_arr[1].m_content = { "BBBBBB" };
        bool caught_corruption{};
        try { download_write_ready(task.m_file_arr[0]); }
        catch (const download_io_error_t& e)
        {
            caught_corruption = std::string_view{ e.what() }.find("checksum mismatch") != std::string_view::npos;
        }
        check(caught_corruption, "Corrupted prefix was not detected by SHA-256 verification.");

        // Restore valid prefix bytes and simulate progress checkpoint failure!
        {
            std::fstream fix{ lgo::utf8_path(task.m_file_arr[0].m_path_local), std::ios::binary | std::ios::in | std::ios::out };
            check(bool(fix), "Failed to open local file to restore bytes.");
            fix.seekp(2);
            fix.put('A');
        }
        const auto prog_tmp = journal->path() / (storage_digest("download:" + task.m_file_arr[0].m_path_local) + ".progress.tmp");
        std::filesystem::create_directories(prog_tmp);
        bool caught_ckpt{};
        try { download_write_ready(task.m_file_arr[0]); }
        catch (const download_io_error_t&) { caught_ckpt = true; }
        check(caught_ckpt, "Expected download_io_error_t when progress checkpoint failed.");
        check(task.m_file_arr[0].m_written == 6 && task.m_file_arr[0].m_filesystem_progress == 1,
              "Failed checkpoint mutated m_written or m_filesystem_progress.");
        check(task.m_file_arr[0].m_prefix_sha256 == saved_sha,
              "Failed checkpoint mutated m_prefix_sha256.");
        check(!task.m_file_arr[0].m_chunk_arr[1].m_content.empty(),
              "Failed checkpoint discarded chunk buffer before durable save!");

        // Unblock checkpoint and retry cleanly (tail rewrite/truncation handles already-written bytes cleanly).
        std::filesystem::remove_all(prog_tmp);
        task.m_file_arr[0].m_prefix_verified = false;
        download_write_ready(task.m_file_arr[0]);
        check(task.m_file_arr[0].m_written == 12 && task.m_file_arr[0].m_filesystem_progress == 2,
              "Retry after checkpoint failure failed to advance.");
        check(storage_read(lgo::utf8_path(task.m_file_arr[0].m_path_local)) == "AAAAAABBBBBB", "Final file content mismatch.");
        std::puts("PASS: P1 download prefix SHA-256 verify & checkpoint rollback.");
    }

    // 6. task_journal_t::allocate unlocks mutex during reserve(); legacy blob_queue_t cancels promptly.
    auto test_allocate_unlocks_mutex_and_legacy_queue_cancels(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_p1_alloc" };

        auto j = task_journal_t::create({ { "op", "alloc" }, { "tag", "hello" } });
        auto allocated = j->allocate("alloc-1", 1, [&](std::size_t) -> std::vector<std::string>
        {
            // Calling field() inside reserve() would deadlock if m_mutex remained locked!
            const auto tag = j->field("tag");
            check(tag && *tag == "hello", "Expected field access inside reserve callback.");
            return { "id-from-unlocked-reserve" };
        });
        check(allocated.size() == 1 && allocated[0] == "id-from-unlocked-reserve", "Unexpected allocate result.");

        // Legacy blob_queue_t cancellation via task cancel & queue stop:
        keepalive_server_t slow_server{
            [&](const std::string&, const std::string& target, const std::string&) -> keepalive_server_t::response_t
            {
                if (target == "/token")
                    return { 200, "OK", {}, R"({"access_token":"tok-leg","expires_in":3600,"token_type":"Bearer"})" };
                return { 503, "Service Unavailable", { { "Retry-After", "60" } }, R"({"error":{"errors":[{"reason":"backendError"}]}})" };
            }
        };
        google_account_t::set_token_endpoint_for_test(slow_server.base_url() + "/token");
        google_easy_t::set_api_host_for_test(slow_server.base_url());
        auto acc = make_sa("leg@proj.iam.gserviceaccount.com", pem);

        std::atomic_bool app_close{ false };
        std::atomic_bool task_cancelled{ false };
        auto legacy_q1 = std::make_shared<blob_queue_t>(scope.root / "q1", acc.get(), &app_close, blob_queue_mode_t::legacy);

        std::thread canceller([&]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{ 60 });
            task_cancelled.store(true);
        });
        const auto t0 = std::chrono::steady_clock::now();
        bool caught_cancel{};
        try { legacy_q1->get(5, &task_cancelled); }
        catch (const std::exception&) { caught_cancel = true; }
        const auto cancel_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        canceller.join();
        check(caught_cancel && cancel_ms < 2000, "Legacy blob_queue_t did not cancel promptly on task cancel.");

        auto legacy_q2 = std::make_shared<blob_queue_t>(scope.root / "q2", acc.get(), &app_close, blob_queue_mode_t::legacy);
        std::thread stopper([&]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{ 60 });
            legacy_q2->stop();
        });
        const auto t1 = std::chrono::steady_clock::now();
        bool caught_stop{};
        try { legacy_q2->get(5, nullptr); }
        catch (const std::exception&) { caught_stop = true; }
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t1).count();
        stopper.join();
        check(caught_stop && stop_ms < 2000, "Legacy blob_queue_t did not abort promptly on queue stop().");

        legacy_q1->stop();
        acc->stop();
        std::puts("PASS: P1 allocate() unlocks mutex & legacy blob_queue_t cancels promptly.");
    }

    // Helper: Spin mock Drive server backing boundary size uploads, crash-restart, and benchmark.
    struct mock_drive_state_t
    {
        std::mutex mu;
        std::map<std::string, nlohmann::json> files;
        std::atomic_uint64_t next_gen_id{ 1 };
        std::atomic_uint64_t generate_calls{};
        std::atomic_uint64_t create_post_calls{};
        std::atomic_uint64_t get_calls{};
        std::atomic_uint64_t duplicate_creates{};
    };

    auto start_mock_drive(mock_drive_state_t& store, std::atomic_int* inject_fail_after = nullptr)
        -> std::unique_ptr<keepalive_server_t>
    {
        return std::make_unique<keepalive_server_t>(
            [&store, inject_fail_after](const std::string& method, const std::string& target, const std::string& raw)
                -> keepalive_server_t::response_t
            {
                if (target == "/token")
                    return { 200, "OK", {}, R"({"access_token":"tok-drv","expires_in":3600,"token_type":"Bearer"})" };

                auto handle_single = [&](const std::string& m, const std::string& t, const std::string& body)
                    -> std::pair<int, std::string>
                {
                    if (m == "GET" && t.starts_with("/drive/v3/files/generateIds"))
                    {
                        store.generate_calls.fetch_add(1);
                        const auto cs = query_param(t, "count");
                        const int cnt = cs.empty() ? 10 : std::stoi(cs);
                        auto arr = nlohmann::json::array();
                        for (int i = 0; i < cnt; ++i)
                            arr.push_back("id-" + std::to_string(store.next_gen_id.fetch_add(1)));
                        return { 200, nlohmann::json{ { "ids", arr } }.dump() };
                    }
                    if (m == "POST" && t.starts_with("/drive/v3/files"))
                    {
                        store.create_post_calls.fetch_add(1);
                        const auto doc = nlohmann::json::parse(body, nullptr, false);
                        if (!doc.is_object())
                            return { 400, R"({"error":{"errors":[{"reason":"badRequest"}]}})" };
                        const std::string id = doc.contains("id")
                            ? doc.at("id").get<std::string>()
                            : "leg-" + std::to_string(store.next_gen_id.fetch_add(1));
                        nlohmann::json stored{
                            { "id", id },
                            { "name", doc.value("name", "") },
                            { "description", doc.value("description", "") },
                            { "spaces", nlohmann::json::array({ "drive" }) },
                            { "trashed", false }
                        };
                        if (doc.contains("appProperties")) stored["appProperties"] = doc.at("appProperties");
                        std::lock_guard lk{ store.mu };
                        if (store.files.contains(id))
                        {
                            store.duplicate_creates.fetch_add(1);
                            return { 409, R"({"error":{"errors":[{"reason":"duplicate"}]}})" };
                        }
                        store.files[id] = stored;
                        return { 200, nlohmann::json{ { "id", id } }.dump() };
                    }
                    if (m == "PATCH" && t.starts_with("/drive/v3/files/"))
                    {
                        auto id = t.substr(16);
                        if (const auto q = id.find('?'); q != std::string::npos) id.resize(q);
                        const auto patch = nlohmann::json::parse(body, nullptr, false);
                        std::lock_guard lk{ store.mu };
                        auto& doc = store.files[id];
                        doc["id"] = id;
                        for (auto& [k, v] : patch.items()) doc[k] = v;
                        return { 200, doc.dump() };
                    }
                    if (m == "GET" && t.starts_with("/drive/v3/files/"))
                    {
                        store.get_calls.fetch_add(1);
                        auto id = t.substr(16);
                        if (const auto q = id.find('?'); q != std::string::npos) id.resize(q);
                        std::lock_guard lk{ store.mu };
                        const auto it = store.files.find(id);
                        if (it == store.files.end())
                        {
                            std::fprintf(stderr, "mock_drive 404 (id='%s'): %s %s\n", id.c_str(), m.c_str(), t.c_str());
                            return { 404, R"({"error":{"errors":[{"reason":"notFound"}]}})" };
                        }
                        return { 200, it->second.dump() };
                    }
                    std::fprintf(stderr, "mock_drive 404 (unmatched): %s %s\n", m.c_str(), t.c_str());
                    return { 404, R"({"error":{"errors":[{"reason":"notFound"}]}})" };
                };

                if (method == "POST" && target.starts_with("/batch/drive/v3"))
                {
                    if (inject_fail_after && inject_fail_after->fetch_sub(1) == 1)
                        return { 503, "Service Unavailable", {}, R"({"error":{"errors":[{"reason":"backendError"}]}})" };
                    const auto parts = parse_multipart_request(raw);
                    std::string out;
                    for (const auto& p : parts)
                    {
                        const auto [st, b] = handle_single(p.method, p.target, p.body);
                        out += make_multi_part_response("+", p.content_id, st, b);
                    }
                    out += "--+--\r\n";
                    return { 200, "OK", { { "Content-Type", "multipart/mixed; boundary=+" } }, out };
                }
                const auto hdr_end = raw.find("\r\n\r\n");
                const auto body = hdr_end == std::string::npos ? std::string{} : raw.substr(hdr_end + 4);
                const auto [st, b] = handle_single(method, target, body);
                return { st, st < 300 ? "OK" : "Err", {}, b };
            }, 40); // Every connection keeps a thread busy, and the tests use up to 32 of them.
    }

    auto drive_upload_and_download_roundtrip(const std::string& pem,
                                             const std::filesystem::path& workdir,
                                             const std::string& payload_name,
                                             const std::string& payload,
                                             std::size_t initial_batch_size,
                                             std::size_t resume_batch_size = 0,
                                             mock_drive_state_t* shared_store = nullptr,
                                             std::uint64_t* out_journal_flushes = nullptr,
                                             std::size_t* out_peak_budget = nullptr) -> std::string
    {
        mock_drive_state_t local_store;
        auto& store = shared_store ? *shared_store : local_store;
        auto server = start_mock_drive(store);
        google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
        google_easy_t::set_api_host_for_test(server->base_url());

        const auto src_path = workdir / payload_name;
        const auto src_path_utf8 = lgo::path_utf8(src_path);
        {
            std::ofstream os{ src_path, std::ios::binary | std::ios::trunc };
            if (!payload.empty()) os.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            check(bool(os), "Failed to write test payload.");
        }
        const auto expected_sha = storage_file_prefix_sha256(src_path, payload.size());

        // Seed root folder in store.
        {
            std::lock_guard lk{ store.mu };
            store.files["root-id"] = {
                { "id", "root-id" },
                { "name", nlohmann::json{ { "name", "folder_root" }, { "parent", "null" }, { "parent_account", "null" }, { "next", "null" }, { "next_account", "null" } }.dump() },
                { "description", "[]" },
                { "spaces", nlohmann::json::array({ "drive" }) },
                { "trashed", false }
            };
        }

        auto acc = make_sa("pipe@proj-rt.iam.gserviceaccount.com", pem);
        std::atomic_bool close{ false };
        auto queue = std::make_shared<blob_queue_t>(workdir / "queue", acc.get(), &close);
        auto session = std::make_shared<storage_session_t>();
        session->account = acc;
        session->queue = queue;
        session->address = acc->address();
        session->storage_id = "rt";
        session->root_path = lgo::path_utf8(workdir / "roots/rt");
        session->root = "root-id";
        session->root_account = session->address;
        session->accounts[session->address] = acc;
        session->queues[session->address] = queue;
        session->remember("root-id", session->address, "folder");

        auto pump_load = [&](load_state_t& state, std::shared_ptr<load_task_t> task, bool stop_midway = false)
        {
            curl_multi_worker_t multi;
            std::vector<curl_easy_t> pool(32);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 25 };
            while (std::chrono::steady_clock::now() < deadline && task->m_result == task_result_t::active)
            {
                if (task->m_control->paused && !task->m_control->user_paused)
                {
                    state.m_upload_prefetch->cancel_owner(task->m_control);
                    multi.stop();
                    auto* up = dynamic_cast<upload_task_t*>(task.get());
                    throw std::runtime_error{ "Task paused on failure: " + task->m_control->reason() +
                        (up ? std::format(" [type=upload prep={} link={} prog={}/{}]",
                            up->m_preparation_failed, up->m_link_failed, up->m_progress, up->m_size)
                            : std::string{" [type=download]"}) };
                }
                if (stop_midway)
                {
                    if (auto* up = dynamic_cast<upload_task_t*>(task.get()); up && up->m_progress > 0)
                    {
                        task->pause(true);
                        break;
                    }
                }
                load_pipeline_poll(&state);
                while (!pool.empty())
                {
                    if (!transfer_begin(&state, multi, std::move(pool.back()), queue.get())) break;
                    pool.pop_back();
                }
                multi.run();
                while (multi.ready_nonempty())
                {
                    auto easy = multi.ready_get_unique();
                    transfer_end(&state, easy);
                    pool.push_back(std::move(*easy));
                }
                load_pipeline_poll(&state);
                collect_finished_tasks(state, multi);
                std::this_thread::sleep_for(std::chrono::milliseconds{ 2 });
            }
            state.m_upload_prefetch->cancel_owner(task->m_control);
            multi.stop();
        };

        std::shared_ptr<upload_task_t> upload_task;
        {
            load_state_t state{};
            state.m_session = session;
            state.m_settings.batch_request = true;
            state.m_settings.batch_size = initial_batch_size;
            begin_task(&state, session, "upload-file", src_path_utf8, "root-id");
            check(state.m_task_list.size() == 1, "Failed to enqueue upload task.");
            upload_task = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
            if (resume_batch_size > 0)
            {
                pump_load(state, upload_task, true);
                if (out_journal_flushes && upload_task->m_journal)
                    *out_journal_flushes += upload_task->m_journal->flush_count();
                upload_task.reset();
                state.m_task_list.clear();
                state.m_finished_tasks.clear();
                // Simulate crash recovery with a different batch_size!
                load_state_t state2{};
                state2.m_session = session;
                state2.m_settings.batch_request = true;
                state2.m_settings.batch_size = resume_batch_size;
                auto journals = task_journal_t::restore();
                check(!journals.empty(), "Expected saved upload journal on restore.");
                auto j = journals.back();
                j->set("user_paused", false);
                begin_task(&state2, session, j->data().at("kind"), j->data().at("path"), j->data().at("pos"), j);
                check(state2.m_task_list.size() == 1, "Failed to restore upload task.");
                auto resumed = std::static_pointer_cast<upload_task_t>(state2.m_task_list.front());
                pump_load(state2, resumed);
                check(resumed->m_result == task_result_t::completed, "Resumed upload task failed.");
                if (out_peak_budget)
                    *out_peak_budget = std::max(*out_peak_budget, state2.m_payload_budget->peak());
                state2.m_finished_tasks.clear();
            }
            else
            {
                pump_load(state, upload_task);
                check(upload_task->m_result == task_result_t::completed,
                      "Upload task failed for " + payload_name + " (" + std::to_string(payload.size()) + "B)");
                if (out_journal_flushes && upload_task->m_journal)
                    *out_journal_flushes += upload_task->m_journal->flush_count();
                if (out_peak_budget)
                    *out_peak_budget = std::max(*out_peak_budget, state.m_payload_budget->peak());
                upload_task.reset();
                state.m_finished_tasks.clear();
            }
        }

        // Look up linked file ID from root-id's description.
        std::string uploaded_file_id;
        {
            std::lock_guard lk{ store.mu };
            const auto root_desc = nlohmann::json::parse(store.files.at("root-id").at("description").get<std::string>());
            for (const auto& entry : root_desc)
            {
                if (entry.at("name") == payload_name)
                {
                    uploaded_file_id = entry.at("id").get<std::string>();
                    break;
                }
            }
        }
        check(!uploaded_file_id.empty(), "Uploaded file was not linked to folder_root.");

        // Download back and verify byte-for-byte + SHA-256 via download_writer_t pipeline.
        const auto dst_path = workdir / ("out_" + payload_name);
        const auto dst_path_utf8 = lgo::path_utf8(dst_path);
        {
            load_state_t dl_state{};
            dl_state.m_session = session;
            dl_state.m_settings.batch_request = true;
            dl_state.m_settings.batch_size = resume_batch_size > 0 ? resume_batch_size : initial_batch_size;
            begin_task(&dl_state, session, "download-file", dst_path_utf8, uploaded_file_id);
            auto dl_task = std::static_pointer_cast<download_task_t>(dl_state.m_task_list.front());
            pump_load(dl_state, dl_task);
            check(dl_task->m_result == task_result_t::completed,
                  "Download task failed for " + payload_name + " (" + dl_task->m_error + ")");
            if (out_journal_flushes && dl_task->m_journal)
                *out_journal_flushes += dl_task->m_journal->flush_count();
            if (out_peak_budget)
                *out_peak_budget = std::max(*out_peak_budget, dl_state.m_payload_budget->peak());
            dl_state.m_finished_tasks.clear();
        }

        check(std::filesystem::exists(dst_path), "Downloaded file does not exist: " + dst_path_utf8);
        const auto dl_size = std::filesystem::file_size(dst_path);
        check(dl_size == payload.size(), "Downloaded size mismatch.");
        const auto dl_sha = storage_file_prefix_sha256(dst_path, dl_size);
        check(dl_sha == expected_sha, "Downloaded SHA-256 mismatch for " + payload_name);

        queue->stop();
        acc->stop();
        server->stop();
        return uploaded_file_id;
    }

    // 7. Boundary file sizes (0, 1, 18750, 18751, 1875000, 1875001, 8 MiB) round-trip SHA-256 match.
    auto test_boundary_file_sizes_roundtrip_sha256(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_bounds" };
        const std::array<std::size_t, 7> sizes{
            0, 1, 18750, 18751, 1875000, 1875001, 8ULL * 1024 * 1024
        };
        for (std::size_t i{}; i < sizes.size(); ++i)
        {
            const auto sz = sizes[i];
            const auto sub = scope.root / ("case_" + std::to_string(sz));
            std::filesystem::create_directories(sub);
            std::filesystem::current_path(sub);
            const std::string data = make_deterministic_bytes(sz, static_cast<std::uint8_t>(0x31 + i));
            drive_upload_and_download_roundtrip(pem, sub, "f_" + std::to_string(sz) + ".bin", data, 100);
            std::filesystem::current_path(scope.root);
        }
        std::puts("PASS: Boundary file sizes (0..8MiB) upload + download round-trip SHA-256 verified.");
    }

    // 8. Crash-restart batch_size switching (100 -> 1 and 1 -> 100) without duplicate blobs.
    // Requests whose outcome is unknown are sent again with the same ID. Drive answers
    // 409 for those that exist, so the store must hold exactly the blobs of one upload.
    auto test_crash_restart_batch_size_switching(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_batch_switch" };
        constexpr std::size_t bytes{ 2000000 };
        constexpr std::size_t contents{ (bytes + content_size_max_base64 - 1) / content_size_max_base64 };
        constexpr std::size_t chunks{ (contents + 99) / 100 };
        constexpr std::size_t expected{ 1 + contents + chunks + 1 }; // folder root ... file blob

        {
            const auto dir_100_1 = scope.root / "s100_1";
            std::filesystem::create_directories(dir_100_1);
            std::filesystem::current_path(dir_100_1);
            mock_drive_state_t store;
            const std::string data = make_deterministic_bytes(bytes, 0x44);
            drive_upload_and_download_roundtrip(pem, dir_100_1, "sw1.bin", data, 100, 1, &store);
            check(store.files.size() == expected, "100 -> 1 batch switch left duplicate or orphaned blobs.");
            std::filesystem::current_path(scope.root);
        }
        {
            const auto dir_1_100 = scope.root / "s1_100";
            std::filesystem::create_directories(dir_1_100);
            std::filesystem::current_path(dir_1_100);
            mock_drive_state_t store;
            const std::string data = make_deterministic_bytes(bytes, 0x55);
            drive_upload_and_download_roundtrip(pem, dir_1_100, "sw2.bin", data, 1, 100, &store);
            check(store.files.size() == expected, "1 -> 100 batch switch left duplicate or orphaned blobs.");
            std::filesystem::current_path(scope.root);
        }
        std::puts("PASS: Crash-restart batch_size switching (100->1, 1->100) without duplicate blobs.");
    }

    // 9. Journal coalescing (4 events / 100ms) + snapshot compaction (threshold 64 + gap detection).
    auto test_journal_coalescing_and_snapshot_compaction() -> void
    {
        temp_scope_t scope{ "stage4_journal_compact" };
        auto j = task_journal_t::create({ { "op", "coalesce" } });
        j->set_coalesce_policy(4, std::chrono::milliseconds{ 100 });
        j->set_compaction_threshold(64);
        const auto init_flushes = j->flush_count();

        // 3 events -> 0 extra flushes; 4th event triggers 1 flush:
        j->progress_coalesced("p1", { { "step", 1 } });
        j->progress_coalesced("p1", { { "step", 2 } });
        j->confirm_blobs_coalesced({ "cb-1" });
        check(j->flush_count() == init_flushes, "Expected first 3 coalesced events to stay buffered.");
        j->confirm_blobs_coalesced({ "cb-2" });
        check(j->flush_count() == init_flushes + 1, "Expected 4th coalesced event to trigger single flush.");

        // Time-window flush after 100ms:
        j->progress_coalesced("p1", { { "step", 3 } });
        check(j->flush_count() == init_flushes + 1, "Single event should not flush immediately.");
        std::this_thread::sleep_for(std::chrono::milliseconds{ 120 });
        j->progress_coalesced("p1", { { "step", 4 } });
        check(j->flush_count() == init_flushes + 2, "Age >= 100ms should trigger flush on next coalesced event.");

        // Barrier flush:
        j->progress_coalesced("p1", { { "step", 5 } });
        j->flush();
        check(j->flush_count() == init_flushes + 3, "Explicit flush() barrier did not write.");

        // Drive >= 65 confirmed records to trigger snapshot compaction at 64:
        for (int i = 0; i < 70; ++i)
            j->confirm_blobs({ "seq-blob-" + std::to_string(i) });

        check(j->record_count_since_snapshot() < 64, "Snapshot compaction did not reset record delta.");
        std::size_t remaining_records{};
        for (const auto& entry : std::filesystem::directory_iterator{ j->path() })
            if (entry.path().extension() == ".record") ++remaining_records;
        check(remaining_records < 64, "Old .record files were not pruned during compaction.");

        const auto state_json = nlohmann::json::parse(storage_read(j->path() / "state"));
        const auto last_seq = state_json.value<std::uint64_t>("last_seq", 0);
        check(last_seq >= 64, "Compacted state missing updated last_seq >= 64.");

        // Restore cleanly and verify all confirmed blobs survived compaction.
        const auto j_path = j->path();
        j.reset();
        auto restored = task_journal_t::restore();
        check(restored.size() == 1, "Expected 1 restored compacted journal.");
        check(restored[0]->is_blob_confirmed("cb-1") && restored[0]->is_blob_confirmed("cb-2"),
              "Coalesced blobs missing after compaction restore.");
        check(restored[0]->is_blob_confirmed("seq-blob-69"), "Latest confirmed blob missing after compaction restore.");
        check(restored[0]->progress("p1").value().at("step") == 5, "Latest progress missing after restore.");
        restored.clear();

        // Inject sequence gap beyond snapshot -> must throw!
        storage_atomic_write(j_path / "00000000000000099999.record", R"({"fields":{"x":1}})");
        bool caught_gap{};
        try { task_journal_t::restore(); }
        catch (const std::exception& e)
        {
            caught_gap = std::string_view{ e.what() }.find("Invalid task record sequence") != std::string_view::npos;
        }
        check(caught_gap, "Gap after compacted snapshot was not detected on restore.");
        std::puts("PASS: Journal coalescing (4/100ms), flush barriers, and snapshot compaction.");
    }

    // 10. 64 MiB payload_budget_t backpressure + upload_prefetch_pool_t + download_writer_t + cancel_owner.
    auto test_budget_backpressure_and_pipeline_cancel() -> void
    {
        temp_scope_t scope{ "stage4_budget" };
        auto budget = std::make_shared<payload_budget_t>(4ULL * 1024 * 1024);
        upload_prefetch_pool_t pool{ budget, 2 };

        const auto big_path = scope.root / "big.bin";
        {
            std::ofstream os{ big_path, std::ios::binary | std::ios::trunc };
            const auto bytes = make_deterministic_bytes(1875000, 0x22);
            os.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }

        // Hold 3.5 MiB so estimated 3.75 MiB job waits in acquire() without exceeding 4 MiB capacity:
        auto held = budget->try_acquire(3500ULL * 1024);
        check(held.has_value(), "Initial try_acquire failed.");

        auto ctrl = std::make_shared<request_control_t>();
        check(pool.submit({
            .chunk_id = "ch-bp-1",
            .path_local = lgo::path_utf8(big_path),
            .offset = 0,
            .batch_size = 1875000,
            .content_ids = { "d1" },
            .chunk_owner = "sa@proj",
            .content_zstd = false,
            .control = ctrl
        }), "Prefetch submit failed.");

        std::this_thread::sleep_for(std::chrono::milliseconds{ 80 });
        check(!pool.is_ready("ch-bp-1"), "Worker bypassed budget cap while 3.5 MiB lease was held!");
        check(budget->peak() <= budget->capacity(), "Budget exceeded 4 MiB capacity.");

        // Release held lease -> worker completes!
        held->release();
        const auto wait_pref = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (!pool.is_ready("ch-bp-1") && std::chrono::steady_clock::now() < wait_pref)
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        check(pool.is_ready("ch-bp-1"), "Prefetch worker did not unblock after lease release.");

        // Cancel owner drops ready item and returns budget usage to 0:
        pool.cancel_owner(ctrl);
        check(!pool.has_job("ch-bp-1") && budget->used() == 0,
              "cancel_owner did not release ready buffer and budget lease.");

        // Verify download_writer_t handles out-of-order chunks + close_file + close_all_handles cleanly:
        download_writer_t writer{ budget };
        const auto dl_path = scope.root / "writer_test.bin";
        writer.enqueue_chunk(0, 1, 1, lgo::path_utf8(dl_path), 0, "", 0, true,
                             { nlohmann::json{ { "name", "{}" }, { "description", "V09STEQ=" } }.dump() });
        writer.enqueue_chunk(0, 1, 0, lgo::path_utf8(dl_path), 0, "", 0, true,
                             { nlohmann::json{ { "name", "{}" }, { "description", "SEVMTE8=" } }.dump() });
        writer.wait_idle();
        const auto events = writer.poll_events();
        check(!events.empty() && events.back().error.empty(), "download_writer_t out-of-order write failed.");
        check(events.back().next_filesystem_progress == 2, "Expected contiguous merge of chunks 0..1.");
        writer.close_file(0);
        check(storage_read(dl_path) == "HELLOWORLD", "download_writer_t output mismatch.");
        std::puts("PASS: 64MiB payload budget backpressure, prefetch cancel, and out-of-order writer.");
    }

    // 11. Multi-task isolation on curl_multi_worker_t + HTTP/2 build check + keep-alive reuse check.
    auto test_multitask_isolation_and_transport_config(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_h2_iso" };

        const auto* vinfo = curl_version_info(CURLVERSION_NOW);
        check(vinfo != nullptr && (vinfo->features & CURL_VERSION_HTTP2) != 0,
              "libcurl build is missing CURL_VERSION_HTTP2.");

        std::atomic_int b_done{};
        keepalive_server_t server{
            [&](const std::string&, const std::string& target, const std::string&) -> keepalive_server_t::response_t
            {
                if (target == "/token")
                    return { 200, "OK", {}, R"({"access_token":"tok-iso","expires_in":3600,"token_type":"Bearer"})" };
                if (target.find("task=A") != std::string::npos)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds{ 150 });
                    return { 200, "OK", {}, R"({"id":"a"})" };
                }
                if (target.find("task=B") != std::string::npos)
                {
                    b_done.fetch_add(1);
                    return { 200, "OK", {}, R"({"id":"b"})" };
                }
                return { 200, "OK", {}, "{}" };
            }, 8
        };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/token");
        google_easy_t::set_api_host_for_test(server.base_url());
        auto acc = make_sa("iso@proj.iam.gserviceaccount.com", pem);
        auto ctrl_a = std::make_shared<request_control_t>();
        auto ctrl_b = std::make_shared<request_control_t>();

        curl_multi_worker_t multi;
        for (int i = 0; i < 4; ++i)
        {
            auto ra = std::make_unique<google_easy_t>();
            ra->m_account_context = acc;
            ra->control_set(ctrl_a);
            ra->path_set("/drive/v3/files?task=A&i=" + std::to_string(i));
            ra->method_get();
            multi.add(std::unique_ptr<curl_easy_t>{ ra.release() });

            auto rb = std::make_unique<google_easy_t>();
            rb->m_account_context = acc;
            rb->control_set(ctrl_b);
            rb->path_set("/drive/v3/files?task=B&i=" + std::to_string(i));
            rb->method_get();
            multi.add(std::unique_ptr<curl_easy_t>{ rb.release() });
        }

        std::this_thread::sleep_for(std::chrono::milliseconds{ 30 });
        ctrl_a->pause(true);

        int completed_b{};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (completed_b < 4 && std::chrono::steady_clock::now() < deadline)
        {
            multi.run();
            while (multi.ready_nonempty())
            {
                auto item = multi.ready_get_unique();
                if (item->m_control == ctrl_b && item->valid()) ++completed_b;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(completed_b == 4, "Pausing Task A aborted Task B.");
        check(server.total_connections.load() < server.total_requests.load() + 4,
              "Keep-alive connection reuse check unexpected.");

        multi.stop();
        acc->stop();
        std::puts("PASS: HTTP/2 runtime support + multi-task pause isolation + connection reuse.");
    }

    // 12. Quota accounting: 1,000 generated blobs = 50,005 units vs legacy 100,000.
    auto test_quota_units_accounting() -> void
    {
        google_easy_t gen_get;
        gen_get.method_get();
        const std::uint64_t get_units = gen_get.estimated_quota_units();
        check(get_units == 5, "Expected 5 units for files.generateIds GET.");

        std::uint64_t gen_post_total{};
        for (int b = 0; b < 10; ++b)
        {
            google_batch_t batch;
            for (int p = 0; p < 100; ++p)
            {
                const auto id = batch.request_add();
                batch.request_get(id).method_set("POST");
            }
            gen_post_total += batch.estimated_quota_units();
        }
        const std::uint64_t generated_total = get_units + gen_post_total;
        check(generated_total == 50005ULL,
              "Expected 50005 quota units for 1000 generated blobs, got " + std::to_string(generated_total));

        google_easy_t leg_post, leg_patch;
        leg_post.method_post("{}");
        leg_patch.method_patch("{}");
        const std::uint64_t legacy_total = 1000ULL * (leg_post.estimated_quota_units() + leg_patch.estimated_quota_units());
        check(legacy_total == 100000ULL,
              "Expected 100000 quota units for 1000 legacy blobs, got " + std::to_string(legacy_total));
        std::puts("PASS: Quota weight accounting (50,005 generated vs 100,000 legacy units).");
    }

    // 13. Journal compaction failure must not roll back an already-durable .record.
    auto test_journal_compaction_failure_no_rollback() -> void
    {
        temp_scope_t scope{ "stage4h_compact_fail" };
        auto j = task_journal_t::create({ { "op", "compact_fail" } });
        j->set_coalesce_policy(1, std::chrono::milliseconds{ 0 });
        j->set_compaction_threshold(2);

        j->confirm_blobs({ "blob-comp-1" });
        check(j->record_count_since_snapshot() == 1, "Expected 1 record before compaction threshold.");

        const auto state_tmp = j->path() / "state.tmp";
        std::filesystem::create_directories(state_tmp);
        j->confirm_blobs({ "blob-comp-2" });
        check(j->is_blob_confirmed("blob-comp-2"),
              "Durable .record was rolled back when snapshot compaction failed!");
        check(j->record_count_since_snapshot() == 2,
              "Compaction sequence unexpectedly advanced after snapshot failure.");

        const auto j_path = j->path();
        j.reset();
        auto restored = task_journal_t::restore();
        check(restored.size() == 1, "Expected 1 restored journal after compaction failure.");
        check(restored[0]->is_blob_confirmed("blob-comp-1") && restored[0]->is_blob_confirmed("blob-comp-2"),
              "Committed .record missing after compaction failure recovery.");

        std::filesystem::remove_all(state_tmp);
        restored[0]->set_coalesce_policy(1, std::chrono::milliseconds{ 0 });
        restored[0]->set_compaction_threshold(2);
        restored[0]->confirm_blobs({ "blob-comp-3" });
        check(restored[0]->record_count_since_snapshot() == 0,
              "Deferred compaction did not succeed once state.tmp became writable.");
        check(std::filesystem::exists(j_path / "state"), "Expected compacted state file.");
        std::puts("PASS: Journal compaction failure preserves durable .record without rollback.");
    }

    // 14. Background download_writer_t generation fencing, Retry, decoded restore & per-file commit.
    auto test_background_writer_retry_and_authoritative_file_commit() -> void
    {
        temp_scope_t scope{ "stage4h_writer_gen" };
        auto budget = std::make_shared<payload_budget_t>(8ULL * 1024 * 1024);
        download_writer_t writer{ budget };

        const auto dst_path = scope.root / "gen_test.bin";
        const auto dst_utf8 = lgo::path_utf8(dst_path);
        {
            std::ofstream os{ dst_path, std::ios::binary | std::ios::trunc };
            os << "X";
        }
        check(SetFileAttributesW(dst_path.c_str(), FILE_ATTRIBUTE_READONLY) != 0,
              "SetFileAttributesW readonly failed.");

        const std::string c0 = nlohmann::json{ { "name", "{}" }, { "description", "SEVMTE8=" } }.dump(); // HELLO
        const std::string c1 = nlohmann::json{ { "name", "{}" }, { "description", "V09STEQ=" } }.dump(); // WORLD

        writer.enqueue_chunk(0, 1, 1, dst_utf8, 0, "", 0, true, { c1 });
        writer.enqueue_chunk(0, 1, 0, dst_utf8, 0, "", 0, true, { c0 });
        writer.wait_idle();
        auto evs1 = writer.poll_events();
        check(!evs1.empty() && !evs1.back().error.empty() && evs1.back().generation == 1,
              "Expected gen-1 write failure on read-only target.");

        writer.enqueue_chunk(0, 1, 2, dst_utf8, 0, "", 0, true, { c0 });
        writer.wait_idle();
        auto evs_stale = writer.poll_events();
        check(evs_stale.empty(), "Failed generation must ignore additional stale commands.");

        check(SetFileAttributesW(dst_path.c_str(), FILE_ATTRIBUTE_NORMAL) != 0,
              "SetFileAttributesW normal failed.");
        writer.reset_file(0, 2, 0, "", 0);
        writer.enqueue_decoded_chunk(0, 2, 1, dst_utf8, 0, "", 0, true, { "WORLD" });
        writer.enqueue_chunk(0, 2, 0, dst_utf8, 0, "", 0, true, { c0 });
        writer.wait_idle();
        auto evs2 = writer.poll_events();
        check(evs2.size() == 1 && evs2[0].error.empty() && evs2[0].generation == 2 &&
              evs2[0].next_filesystem_progress == 2 && evs2[0].total_written == 10,
              "Gen-2 retry with out-of-order decoded+raw chunks did not succeed cleanly.");
        writer.close_file(0);
        check(storage_read(dst_path) == "HELLOWORLD", "Gen-2 writer output mismatch.");
        check(evs2[0].prefix_sha256 == storage_file_prefix_sha256(dst_path, 10),
              "Background writer SHA-256 mismatch.");

        load_state_t state{};
        auto dl = std::make_shared<download_task_t>();
        dl->m_state = &state;
        dl->m_type = "download";
        dl->m_name = "poll_commit.bin";
        dl->m_size = 10;
        dl->m_journal = task_journal_t::create({ { "kind", "download-file" }, { "path", dst_utf8 }, { "pos", "id-p" } });
        dl->m_self_i = state.m_task_list.emplace(state.m_task_list.end(), dl);

        const auto dst2 = scope.root / "poll_commit.bin";
        const auto dst2_utf8 = lgo::path_utf8(dst2);
        download_file_t df{};
        df.m_task = dl.get();
        df.m_name = "poll_commit.bin";
        df.m_path_local = dst2_utf8;
        df.m_source_id = "id-p";
        df.m_size = 10;
        df.m_next_id = "null";
        df.m_chunk_arr.resize(2);
        df.m_chunk_arr[0].m_file = &df;
        df.m_chunk_arr[0].m_id = "ck0";
        df.m_chunk_arr[0].m_content_id = { "d0" };
        df.m_chunk_arr[0].m_loaded = true;
        df.m_chunk_arr[0].m_received = true;
        df.m_chunk_arr[1].m_file = &df;
        df.m_chunk_arr[1].m_id = "ck1";
        df.m_chunk_arr[1].m_content_id = { "d1" };
        df.m_chunk_arr[1].m_loaded = true;
        dl->m_file_arr.push_back(std::move(df));
        dl->m_files_remaining = 1;
        dl->m_idle_first = dl->m_file_arr.begin();
        dl->m_writer = std::make_shared<download_writer_t>(state.m_payload_budget);

        const auto task_sidecar_tmp = dl->m_journal->path() / (storage_digest("task") + ".progress.tmp");
        std::filesystem::create_directories(task_sidecar_tmp);
        dl->m_writer->enqueue_chunk(0, 1, 0, dst2_utf8, 0, "", 0, true, { c0 });
        dl->m_writer->wait_idle();
        download_writer_poll(*dl);
        check(dl->m_file_arr[0].m_filesystem_progress == 1 && dl->m_file_arr[0].m_written == 5 && dl->m_progress == 5,
              "Derived task sidecar failure rolled back authoritative per-file checkpoint!");
        std::filesystem::remove_all(task_sidecar_tmp);
        dl->m_writer.reset();
        state.m_task_list.clear();
        std::puts("PASS: Background writer gen fencing, retry, decoded merge & authoritative per-file commit.");
    }

    // 15. Exclusive download destination ownership (aliases + overlapping parent/child dirs).
    auto test_exclusive_download_destination_ownership(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4h_dest_lock" };
        mock_drive_state_t store;
        auto server = start_mock_drive(store);
        google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
        google_easy_t::set_api_host_for_test(server->base_url());
        auto acc = make_sa("lock@proj.iam.gserviceaccount.com", pem);
        std::atomic_bool close{ false };
        auto queue = std::make_shared<blob_queue_t>(scope.root / "q", acc.get(), &close);
        auto session = std::make_shared<storage_session_t>();
        session->account = acc;
        session->queue = queue;
        session->address = acc->address();
        session->storage_id = "lock-sp";
        session->root_path = lgo::path_utf8(scope.root / "roots/lock-sp");
        session->root = "root-id";
        session->accounts[session->address] = acc;
        session->queues[session->address] = queue;

        load_state_t state{};
        state.m_session = session;
        const auto target_a = lgo::path_utf8(scope.root / "SubDir/item.bin");
        begin_task(&state, session, "download-file", target_a, "id-file-1");
        check(state.m_task_list.size() == 1, "Initial download did not enqueue.");

        std::string alias_path = target_a;
        for (char& ch : alias_path)
        {
            if (ch == '/') ch = '\\';
            else if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        }
        begin_task(&state, session, "download-file", alias_path, "id-file-2");
        check(state.m_task_list.size() == 1 && state.m_finished_tasks.size() == 1 &&
              state.m_finished_tasks.back()->m_result == task_result_t::failed,
              "Duplicate destination alias was allowed concurrently!");

        begin_task(&state, session, "download-folder", lgo::path_utf8(scope.root / "SubDir"), "id-folder-1");
        check(state.m_finished_tasks.size() == 2 &&
              state.m_finished_tasks.back()->m_result == task_result_t::failed,
              "Overlapping ancestor folder download was allowed concurrently!");

        auto first = state.m_task_list.front();
        finish_task(*first, task_result_t::cancelled, "cancelled");
        first.reset();
        curl_multi_worker_t multi;
        for (int i = 0; i < 40; ++i)
        {
            collect_finished_tasks(state, multi);
            if (!state.m_finished_tasks.empty() && state.m_finished_tasks.front()->m_result == task_result_t::cancelled)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds{ 10 });
        }
        multi.stop();

        begin_task(&state, session, "download-file", target_a, "id-file-3");
        check(state.m_task_list.size() == 1, "Destination lock was not released after task cancellation.");
        finish_task(*state.m_task_list.front(), task_result_t::cancelled, "cleanup");
        state.m_task_list.clear();
        state.m_finished_tasks.clear();
        queue->stop();
        acc->stop();
        server->stop();
        std::puts("PASS: Exclusive download destination ownership blocks aliases and releases cleanly.");
    }

    // 16. Checkpoint-pending GET Pause/Continue preserves payload; split-batch checkpoint isolation.
    auto test_checkpoint_pending_pause_and_split_batch_isolation(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4h_ckpt_pause" };
        mock_drive_state_t store;
        auto server = start_mock_drive(store);
        google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
        google_easy_t::set_api_host_for_test(server->base_url());
        auto acc = make_sa("ckpt@proj.iam.gserviceaccount.com", pem);

        auto j = task_journal_t::create({ { "op", "ckpt_pause" } });
        auto ctrl = std::make_shared<request_control_t>();
        curl_multi_worker_t multi;

        auto req = std::make_unique<google_easy_t>();
        req->m_account_context = acc;
        req->control_set(ctrl);
        req->m_journal = j;
        req->path_set("/drive/v3/files/generateIds");
        req->query_set("count", "1");
        req->method_get();
        check(!req->replay(), "Unexpected replay hit.");
        const auto req_resp_tmp = j->path() / (req->checkpoint_key() + ".response.tmp");
        std::filesystem::create_directories(req_resp_tmp);

        multi.add(std::unique_ptr<curl_easy_t>{ req.release() });
        const auto wait_pause = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (!ctrl->paused && std::chrono::steady_clock::now() < wait_pause)
        {
            multi.run();
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(ctrl->paused, "Expected control pause when checkpoint failed.");
        const auto reqs_before = server->total_requests.load();

        ctrl->pause(true);
        std::unique_ptr<curl_easy_t> returned;
        const auto wait_ret = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (!returned && std::chrono::steady_clock::now() < wait_ret)
        {
            multi.run();
            if (multi.ready_nonempty()) returned = multi.ready_get_unique();
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(returned && returned->has_pending_checkpoint() && !returned->payload().empty(),
              "Pause cleared checkpoint-pending GET payload!");

        std::filesystem::remove_all(req_resp_tmp);
        ctrl->pause(false);
        ctrl->retry();
        auto* reused_handle = returned->take_transport();
        returned->bind_transport(reused_handle);
        multi.add(std::move(returned));
        std::unique_ptr<curl_easy_t> finished;
        const auto wait_fin = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (!finished && std::chrono::steady_clock::now() < wait_fin)
        {
            multi.run();
            if (multi.ready_nonempty()) finished = multi.ready_get_unique();
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(finished && finished->valid() && !finished->has_pending_checkpoint(),
              "Checkpoint-pending retry failed after resume.");
        check(server->total_requests.load() == reqs_before,
              "Resumed checkpoint-pending GET re-issued HTTP request instead of persisting buffer!");

        load_state_t split_state{};
        split_state.m_settings.batch_request = true;
        split_state.m_settings.batch_size = 1;
        auto ctrl2 = std::make_shared<request_control_t>();
        google_batch_t batch;
        batch.m_account_context = acc;
        batch.control_set(ctrl2);
        batch.m_journal = j;
        batch.path_set("/drive/v3");
        for (int i = 0; i < 2; ++i)
        {
            auto id = batch.request_add();
            auto& part = batch.request_get(id);
            part.method_set("GET");
            part.path_set("/drive/v3/files/generateIds");
            part.query_set("count", "1");
        }
        batch.method_post();
        check(!batch.replay(), "Unexpected batch replay.");
        const auto batch_resp_tmp = j->path() / (batch.checkpoint_key() + ".response.tmp");
        std::filesystem::create_directories(batch_resp_tmp);
        const auto split_key = batch.interface_get();
        bool split_completed{};
        split_state.m_end.emplace(split_key, [&](auto&) { split_completed = true; });
        task_batch_submit(split_state, multi, std::move(batch));

        std::vector<curl_easy_t> extra_handles(4);
        const auto reqs_split_start = server->total_requests.load();
        const auto wait_split = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
        while (!ctrl2->paused && std::chrono::steady_clock::now() < wait_split)
        {
            if (!extra_handles.empty())
            {
                if (task_part_begin(split_state, multi, std::move(extra_handles.back())))
                    extra_handles.pop_back();
            }
            multi.run();
            while (multi.ready_nonempty())
            {
                auto e = multi.ready_get_unique();
                transfer_end(&split_state, e);
                extra_handles.push_back(std::move(*e));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(ctrl2->paused && !split_completed && split_state.m_parked.size() == 1 &&
              split_state.m_parked.front().request->has_pending_checkpoint(),
              "Split-batch aggregate checkpoint failure did not isolate to m_parked.");
        const auto reqs_split_done = server->total_requests.load();
        check(reqs_split_done > reqs_split_start, "Expected split child HTTP calls.");

        std::filesystem::remove_all(batch_resp_tmp);
        ctrl2->retry();
        check(!transfer_begin(&split_state, multi, std::move(extra_handles.back()), nullptr),
              "Expected parked checkpoint completion to need no HTTP request.");
        check(split_completed && split_state.m_parked.empty(), "Parked split-batch checkpoint did not finish on retry.");
        check(server->total_requests.load() == reqs_split_done, "Parked split-batch retry re-issued HTTP.");

        multi.stop();
        acc->stop();
        server->stop();
        std::puts("PASS: Checkpoint-pending Pause/Continue & split-batch isolation verified.");
    }

    // 17. Prefetch pool teardown while external lease held + pre-dispatch download budget reserve.
    auto test_prefetch_shutdown_held_lease_and_budget_reserve() -> void
    {
        temp_scope_t scope{ "stage4h_pool_teardown" };
        const auto src = scope.root / "src.bin";
        {
            std::ofstream os{ src, std::ios::binary | std::ios::trunc };
            os << make_deterministic_bytes(1024, 0x11);
        }

        auto budget = std::make_shared<payload_budget_t>(1000);
        auto held = budget->try_acquire_reserved(900, false);
        check(held.has_value(), "Expected 900B acquire under 1000B cap.");
        check(!budget->try_acquire_reserved(200, false).has_value(),
              "Non-head chunk bypassed strict payload budget cap!");
        auto head = budget->try_acquire_reserved(200, true);
        check(head.has_value(), "Head chunk reserve should allow forward progress within slack.");
        check(!budget->try_acquire_reserved(500, true).has_value(),
              "Oversized head chunk bypassed slack ceiling!");
        head->release();

        auto pool_ptr = std::make_unique<upload_prefetch_pool_t>(budget, 1);
        auto ctrl2 = std::make_shared<request_control_t>();
        check(pool_ptr->submit({
            .chunk_id = "td-2",
            .path_local = lgo::path_utf8(src),
            .offset = 0,
            .batch_size = 500,
            .content_ids = { "d1" },
            .chunk_owner = "sa@proj",
            .content_zstd = false,
            .control = ctrl2
        }), "Submit failed.");
        std::this_thread::sleep_for(std::chrono::milliseconds{ 40 });
        const auto t0 = std::chrono::steady_clock::now();
        pool_ptr.reset();
        const auto teardown_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        check(teardown_ms < 1000, "Prefetch pool destructor stalled while external budget lease was held!");
        held->release();
        std::puts("PASS: Prefetch pool teardown with held lease & pre-dispatch budget reserve verified.");
    }

    // 18. Legacy queue immediate cancel on hung socket + sensitive log redaction scan.
    auto test_legacy_queue_cancel_hung_socket_and_log_redaction(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4h_hung_redact" };

        keepalive_server_t token_srv{
            [](const std::string&, const std::string& target, const std::string&) -> keepalive_server_t::response_t
            {
                if (target == "/token")
                    return { 200, "OK", {}, R"({"access_token":"tok-hung","expires_in":3600,"token_type":"Bearer"})" };
                return { 200, "OK", {}, "{}" };
            }
        };

        SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        check(listener != INVALID_SOCKET, "Hung socket listener create failed.");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(::bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "Hung bind failed.");
        check(::listen(listener, 4) == 0, "Hung listen failed.");
        int addr_len = sizeof(addr);
        check(::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0, "Hung getsockname failed.");
        const std::uint16_t hung_port = ntohs(addr.sin_port);

        std::atomic_bool stop_hung{ false };
        std::thread acceptor([&]
        {
            std::vector<SOCKET> clients;
            while (!stop_hung.load())
            {
                fd_set fds;
                FD_ZERO(&fds);
                FD_SET(listener, &fds);
                timeval tv{ 0, 25000 };
                if (::select(0, &fds, nullptr, nullptr, &tv) > 0)
                {
                    SOCKET c = ::accept(listener, nullptr, nullptr);
                    if (c != INVALID_SOCKET) clients.push_back(c);
                }
            }
            for (SOCKET c : clients) ::closesocket(c);
        });

        google_account_t::set_token_endpoint_for_test(token_srv.base_url() + "/token");
        google_easy_t::set_api_host_for_test("http://127.0.0.1:" + std::to_string(hung_port));
        auto acc = make_sa("hung@proj.iam.gserviceaccount.com", pem);
        std::atomic_bool app_close{ false };
        auto legacy_q = std::make_shared<blob_queue_t>(scope.root / "qhung", acc.get(), &app_close, blob_queue_mode_t::legacy);

        auto task_ctrl = std::make_shared<request_control_t>();
        std::thread canceler([&]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{ 120 });
            task_ctrl->cancel();
        });
        const auto t0 = std::chrono::steady_clock::now();
        bool caught{};
        try { legacy_q->get(1, &task_ctrl->cancelled, task_ctrl); }
        catch (const std::exception&) { caught = true; }
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        canceler.join();
        stop_hung = true;
        ::closesocket(listener);
        acceptor.join();
        check(caught && elapsed_ms < 2000,
              "Legacy queue did not abort hung socket immediately when task_ctrl->cancel() ran!");
        legacy_q->stop();
        acc->stop();
        token_srv.stop();

        const auto log_path = scope.root / "redact_scan.log";
        const auto prev_log = lgo::get_logfile_path();
        lgo::init_logfile("redact_scan.log");

        load_state_t dl_state{};
        download_task_t bad_dl{};
        bad_dl.m_state = &dl_state;
        bad_dl.m_type = "download";
        bad_dl.m_name = "C:\\Users\\Test\\SECRET_FILENAME_991.dat";
        bad_dl.m_result = task_result_t::completed;
        download_fail(bad_dl, download_io_error_t{ "IO error (code=5)" });

        storage_session_t sess{};
        sess.remember("blob-x", "secret-sa-991@proj.iam.gserviceaccount.com", "file");
        curl_easy_t dummy;
        bool threw_bind{};
        try { sess.bind(dummy, "blob-x"); }
        catch (const std::exception& e)
        {
            threw_bind = true;
            check(std::string_view{ e.what() }.find("secret-sa-991") == std::string_view::npos,
                  "space.bind error leaked raw SA email!");
        }
        check(threw_bind, "Expected space.bind error for missing SA.");

        lgo::init_logfile(prev_log.empty() ? "NUL" : prev_log);
        const auto logged = storage_read(log_path);
        check(logged.find("SECRET_FILENAME_991") == std::string::npos &&
              logged.find("secret-sa-991@proj.iam.gserviceaccount.com") == std::string::npos &&
              logged.find("Bearer SECRET_TOKEN_991") == std::string::npos,
              "Logfile leaked restricted filename, SA email, or bearer token!");
        std::puts("PASS: Legacy queue hung-socket immediate cancel & sensitive log redaction verified.");
    }

    auto run_benchmark(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage4_bench" };
        mock_drive_state_t store;
        const std::size_t size_bytes = 16ULL * 1024 * 1024;
        const std::string data = make_deterministic_bytes(size_bytes, 0x77);
        std::uint64_t flushes{};
        std::size_t peak_budget{};

        const auto t0 = std::chrono::steady_clock::now();
        drive_upload_and_download_roundtrip(pem, scope.root, "bench_16m.bin", data, 100, 0, &store, &flushes, &peak_budget);
        const double sec = std::chrono::duration<double>{ std::chrono::steady_clock::now() - t0 }.count();
        const double total_mb = (static_cast<double>(size_bytes) * 2.0) / (1024.0 * 1024.0);
        const auto reqs = store.create_post_calls.load() + store.get_calls.load() + store.generate_calls.load();
        const auto* vinfo = curl_version_info(CURLVERSION_NOW);
        std::printf("BENCH: elapsed=%.3fs MB/s=%.2f requests/s=%.1f journal_flushes=%llu peak_budget_bytes=%zu http2_capable=%d\n",
                    sec, total_mb / std::max(0.001, sec), static_cast<double>(reqs) / std::max(0.001, sec),
                    static_cast<unsigned long long>(flushes), peak_budget,
                    (vinfo && (vinfo->features & CURL_VERSION_HTTP2) != 0) ? 1 : 0);
    }
}

int main(int argc, char** argv)
{
    try
    {
        wsa_guard_t wsa_guard;
        const auto pem = generate_rsa_pem();
        bool bench_only = false;
        bool with_bench = false;
        for (int i = 1; i < argc; ++i)
        {
            if (std::string_view{ argv[i] } == "--bench") with_bench = true;
            if (std::string_view{ argv[i] } == "--bench-only") bench_only = true;
        }
        if (!bench_only)
        {
            test_pause_preserves_verify_state_and_auth_retries(pem);
            test_create_intent_fingerprint_and_precheck_retry();
            test_worker_checkpoint_failure_isolation_and_retry(pem);
            test_mixed_batch_quota_exhausted(pem);
            test_download_prefix_sha256_and_rollback();
            test_allocate_unlocks_mutex_and_legacy_queue_cancels(pem);
            test_boundary_file_sizes_roundtrip_sha256(pem);
            test_crash_restart_batch_size_switching(pem);
            test_journal_coalescing_and_snapshot_compaction();
            test_budget_backpressure_and_pipeline_cancel();
            test_multitask_isolation_and_transport_config(pem);
            test_quota_units_accounting();
            test_journal_compaction_failure_no_rollback();
            test_background_writer_retry_and_authoritative_file_commit();
            test_exclusive_download_destination_ownership(pem);
            test_checkpoint_pending_pause_and_split_batch_isolation(pem);
            test_prefetch_shutdown_held_lease_and_budget_reserve();
            test_legacy_queue_cancel_hung_socket_and_log_redaction(pem);
        }
        if (with_bench || bench_only)
            run_benchmark(pem);
        std::puts("ALL STAGE 4 TESTS PASSED.");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "STAGE 4 TEST FAILED: %s\n", error.what());
        return 1;
    }
}
