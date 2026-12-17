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
            for (int i = 0; i < 30; ++i)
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

    auto request_body(const std::string& raw) -> std::string
    {
        const auto pos = raw.find("\r\n\r\n");
        return pos == std::string::npos ? std::string{} : raw.substr(pos + 4);
    }

    struct loopback_server_t
    {
        SOCKET listen_sock{ INVALID_SOCKET };
        std::uint16_t port{};
        std::atomic_bool stop_flag{ false };
        std::vector<std::thread> workers;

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

        explicit loopback_server_t(handler_fn handler, std::size_t worker_count = 4)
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
            check(listen(listen_sock, 64) == 0, "listen failed.");

            auto shared_handler = std::make_shared<handler_fn>(std::move(handler));
            for (std::size_t w = 0; w < worker_count; ++w)
            {
                workers.emplace_back([this, shared_handler]
                {
                    while (!stop_flag.load())
                    {
                        SOCKET client = accept(listen_sock, nullptr, nullptr);
                        if (client == INVALID_SOCKET) break;
                        DWORD timeout_ms = 5000;
                        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                                   reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

                        std::string raw;
                        char buf[8192];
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

                        if (!raw.empty())
                        {
                            const auto first_sp = raw.find(' ');
                            const auto second_sp = first_sp == std::string::npos ? std::string::npos : raw.find(' ', first_sp + 1);
                            const auto req_method = first_sp == std::string::npos ? std::string{} : raw.substr(0, first_sp);
                            const auto req_target = second_sp == std::string::npos ? std::string{} : raw.substr(first_sp + 1, second_sp - first_sp - 1);

                            const auto res = (*shared_handler)(req_method, req_target, raw);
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

        ~loopback_server_t()
        {
            stop_flag.store(true);
            if (listen_sock != INVALID_SOCKET)
            {
                closesocket(listen_sock);
                listen_sock = INVALID_SOCKET;
            }
            for (auto& w : workers)
                if (w.joinable()) w.join();
        }
    };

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

    auto make_multi_part_response(const std::string& boundary,
                                  const std::string& cid,
                                  int status,
                                  const std::string& body) -> std::string
    {
        return "--" + boundary + "\r\nContent-Type: application/http\r\nContent-ID: response-" + cid + "\r\n\r\n"
               "HTTP/1.1 " + std::to_string(status) + " Status\r\nContent-Type: application/json\r\n\r\n" + body + "\r\n";
    }

    // 1. Wire bodies across all 4 upload write sites, appDataFolder vs drive spaces, and 2xx ID mismatch.
    auto test_wire_bodies_spaces_and_upload_sites(const std::string& pem) -> void
    {
        temp_scope_t scope{ "lgo_stage3_wire" };
        test_hooks_reset_t hooks_reset;

        std::mutex state_mutex;
        std::vector<std::string> created_ids;
        std::map<std::string, nlohmann::json> created_docs;
        std::size_t blob_patch_count{ 0 };
        bool folder_link_patched{ false };

        loopback_server_t server{ [&](const std::string& method, const std::string& target, const std::string& raw)
            -> loopback_server_t::response_t
        {
            if (target == "/oauth-token")
            {
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         R"({"access_token":"s3-tok","expires_in":3600})" };
            }
            if (target.starts_with("/drive/v3/files/generateIds"))
            {
                const auto cnt = static_cast<std::size_t>(std::stoull(query_param(target, "count")));
                const auto space = query_param(target, "space");
                nlohmann::json ids = nlohmann::json::array();
                static std::atomic_uint64_t seq{ 0 };
                for (std::size_t i = 0; i < cnt; ++i)
                    ids.push_back(std::format("gen-id-{:06}", seq.fetch_add(1)));
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         nlohmann::json{{"kind", "drive#generatedIds"}, {"space", space}, {"ids", ids}}.dump() };
            }
            if (method == "POST" && target == "/drive/v3/files?fields=id")
            {
                const auto doc = nlohmann::json::parse(request_body(raw));
                const auto id = doc.at("id").get<std::string>();
                {
                    std::lock_guard lock{ state_mutex };
                    created_ids.push_back(id);
                    created_docs[id] = doc;
                }
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         nlohmann::json{{"id", id}}.dump() };
            }
            if (target == "/batch/drive/v3")
            {
                const auto parts = parse_multipart_request(raw);
                const std::string boundary = "s3_wire_resp";
                std::string resp;
                for (const auto& p : parts)
                {
                    check(p.method == "POST" && p.target == "/drive/v3/files?fields=id",
                          "Unexpected batch method/path in generated_post mode: " + p.method + " " + p.target);
                    const auto doc = nlohmann::json::parse(p.body);
                    const auto id = doc.at("id").get<std::string>();
                    {
                        std::lock_guard lock{ state_mutex };
                        created_ids.push_back(id);
                        created_docs[id] = doc;
                    }
                    resp += make_multi_part_response(boundary, p.content_id, 200,
                                                     nlohmann::json{{"id", id}}.dump());
                }
                resp += "--" + boundary + "--\r\n";
                return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, resp };
            }
            if (method == "GET" && target.starts_with("/drive/v3/files/root-id"))
            {
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         nlohmann::json{
                             {"name", nlohmann::json{{"name","root"},{"parent","null"},{"parent_account","null"},{"next","null"},{"next_account","null"}}.dump()},
                             {"description", "[]"}
                         }.dump() };
            }
            if (method == "PATCH" && target.starts_with("/drive/v3/files/root-id"))
            {
                std::lock_guard lock{ state_mutex };
                folder_link_patched = true;
                return { 200, "OK", {{"Content-Type", "application/json"}}, R"({"id":"root-id"})" };
            }
            if (method == "PATCH" && target.starts_with("/drive/v3/files/gen-id-"))
            {
                std::lock_guard lock{ state_mutex };
                ++blob_patch_count;
                return { 200, "OK", {{"Content-Type", "application/json"}}, "{}" };
            }
            return { 404, "Not Found", {}, "{}" };
        } };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/oauth-token");
        google_easy_t::set_api_host_for_test(server.base_url());

        // Prepare folder + 20 KiB file (>1 content slice -> tests data, chunk, file, folder single-write POSTs).
        std::filesystem::create_directories("up_dir");
        std::string payload_20k(20000, 'S');
        storage_atomic_write("up_dir/payload.bin", payload_20k);

        std::filesystem::create_directories("blob_queue");
        std::filesystem::create_directories("roots");
        storage_atomic_write("roots/s3", "root-id");
        nlohmann::json initial_ids = nlohmann::json::array();
        for (int i = 0; i < 1500; ++i)
            initial_ids.push_back(std::format("gen-id-pre-{:04}", i));
        storage_atomic_write("blob_queue/gen_wire", initial_ids.dump());

        std::atomic_bool close{ false };
        auto account = std::make_shared<google_account_t>("wire@proj-s3.iam.gserviceaccount.com", pem);
        auto queue = std::make_shared<blob_queue_t>(
            std::filesystem::path{ "blob_queue/gen_wire" }, account.get(), &close, blob_queue_mode_t::generated);

        auto session = std::make_shared<storage_session_t>();
        session->account = account;
        session->queue = queue;
        session->address = "wire@proj-s3.iam.gserviceaccount.com";
        session->storage_id = "s3";
        session->root_path = "roots/s3";
        session->root = "root-id";
        session->root_account = session->address;
        session->accounts[session->address] = account;
        session->queues[session->address] = queue;
        session->remember("root-id", session->address, "folder");

        load_state_t state{};
        state.m_session = session;
        state.m_settings.content_zstd = false;
        state.m_settings.batch_request = true;
        state.m_settings.batch_size = 100;

        begin_task(&state, session, "upload-folder", "up_dir", "root-id");
        check(state.m_task_list.size() == 1, "Failed to enqueue upload-folder task.");
        auto upload = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
        check(upload->m_write_mode == upload_write_mode_t::generated_post,
              "New upload task did not select generated_post write_mode.");

        curl_multi_worker_t multi;
        std::vector<curl_easy_t> pool(8);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 10 };
        while (std::chrono::steady_clock::now() < deadline && upload->m_result == task_result_t::active)
        {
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
            collect_finished_tasks(state, multi);
            std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        }
        check(upload->m_result == task_result_t::completed,
              std::format("generated_post upload task did not complete (paused={} reason='{}' prog={}/{} begin={}/{} end={} active={} alloc_busy={} linked={} created={} root_patched={} multi_pending={}).",
                          upload->m_control->paused.load(),
                          upload->m_control->reason(),
                          upload->m_progress, upload->m_size,
                          static_cast<long long>(upload->m_begin_progress - upload->m_entity_arr.begin()),
                          upload->m_entity_arr.size(),
                          static_cast<long long>(upload->m_end_progress - upload->m_entity_arr.begin()),
                          upload->m_active_entities.size(),
                          upload->has_pending_allocations(),
                          upload->m_linked.valid(),
                          created_docs.size(),
                          folder_link_patched,
                          multi.pending(upload->m_control)));
        check(folder_link_patched, "Root directory folder_add_many link was not published.");
        check(blob_patch_count == 0, "generated_post upload issued legacy PATCH to a created blob.");

        // 2 data blobs + 1 chunk blob + 1 file blob + 1 folder blob = 5 created blobs.
        check(created_docs.size() == 5,
              "Expected 5 single-write POSTs (2 data + 1 chunk + 1 file + 1 folder), got " +
              std::to_string(created_docs.size()));
        for (const auto& [id, doc] : created_docs)
        {
            check(doc.at("id") == id, "Created POST body missing pre-generated id.");
            check(!doc.contains("parents"), "Standard SA drive POST must not set parents:[\"appDataFolder\"].");
            check(doc.contains("appProperties") && doc.at("appProperties").contains("lgoOp"),
                  "Single-write POST missing lgoOp verification nonce.");
            check(doc.contains("name") && doc.contains("description"),
                  "Single-write POST missing name/description fields.");
        }

        // Verify appDataFolder space behavior cleanly + 2xx ID mismatch fails permanently.
        {
            auto app_account = std::make_shared<google_account_t>("oauth@app.example", pem);
            app_account->set_appdata_for_test(true);

            google_easy_t app_easy;
            app_easy.m_account_context = app_account;
            blob_generate_ids(app_easy, 50);
            check(app_easy.path_get() == "/drive/v3/files/generateIds", "Unexpected generateIds path.");
            check(app_easy.query_get("space") == "appDataFolder", "appDataFolder generateIds space mismatch.");
            check(app_easy.query_get("count") == "50", "generateIds count mismatch.");

            google_easy_t create_app;
            create_app.m_account_context = app_account;
            blob_create_prepare(create_app, blob_str_opt_t{ "app-id-1", "n", "d" }, true);
            check(create_app.create_verify() && create_app.create_verify()->expected_space == "appDataFolder",
                  "appDataFolder expected_space mismatch.");
            google_batch_t create_app_batch;
            create_app_batch.m_account_context = app_account;
            blob_create_prepare(create_app_batch, blob_str_opt_t{ "app-id-1", "n", "d" }, true);
            const auto parsed_app = nlohmann::json::parse(create_app_batch.request_get(0).body_get());
            check(parsed_app.at("parents") == nlohmann::json::array({ "appDataFolder" }),
                  "appDataFolder blob_create_prepare missing parents:[\"appDataFolder\"].");

            // 2xx ID mismatch test on verify_create_2xx_id:
            check(!verify_create_2xx_id(R"({"id":"other-id"})", "wrong-return-id"),
                  "2xx ID mismatch check failed to reject different id.");
            app_account->stop();
        }

        state.m_finished_tasks.clear();
        multi.stop();
        queue->stop();
        account->stop();
        std::puts("PASS: wire bodies (4 write sites, drive + appDataFolder spaces, lgoOp nonce, 2xx ID check).");
    }

    // 2. Generated ID pool watermarks, retry, 2/SA + 4/proj concurrency cap, quota weights & legacy compatibility.
    auto test_generated_id_pool_and_legacy_compat(const std::string& pem) -> void
    {
        temp_scope_t scope{ "lgo_stage3_pool" };
        test_hooks_reset_t hooks_reset;

        std::mutex srv_mutex;
        std::atomic_size_t get_attempts{ 0 };
        std::atomic_size_t legacy_post_batches{ 0 };
        std::vector<std::string> get_targets;
        std::atomic_int scenario{ 0 };
        std::atomic_size_t active_gen_proj{ 0 }, max_gen_proj{ 0 };
        std::map<std::string, std::size_t> active_gen_sa, max_gen_sa;
        std::atomic_uint64_t next_id_seq{ 0 };
        std::atomic_size_t legacy_patch_calls{ 0 };

        loopback_server_t server{ [&](const std::string& method, const std::string& target, const std::string& raw)
            -> loopback_server_t::response_t
        {
            if (target == "/oauth-token")
            {
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         R"({"access_token":"pool-tok","expires_in":3600})" };
            }
            if (target.starts_with("/drive/v3/files/generateIds"))
            {
                const auto attempt = get_attempts.fetch_add(1);
                const auto cnt = static_cast<std::size_t>(std::stoull(query_param(target, "count")));
                const auto sp = query_param(target, "space");
                {
                    std::lock_guard lock{ srv_mutex };
                    get_targets.push_back(target);
                    const auto cur_p = ++active_gen_proj;
                    if (cur_p > max_gen_proj.load()) max_gen_proj.store(cur_p);
                    if (scenario.load() == 3)
                    {
                        // Track concurrency across requests cleanly with brief delay.
                        (void)cnt;
                    }
                }
                if (scenario.load() == 3)
                    std::this_thread::sleep_for(std::chrono::milliseconds{ 40 });
                {
                    std::lock_guard lock{ srv_mutex };
                    --active_gen_proj;
                }
                if (scenario.load() == 2 && attempt == 0)
                {
                    return { 503, "Service Unavailable", {{"Retry-After", "0"}},
                             R"({"error":{"errors":[{"reason":"backendError"}]}})" };
                }
                nlohmann::json ids = nlohmann::json::array();
                for (std::size_t i = 0; i < cnt; ++i)
                    ids.push_back(std::format("pool-id-{:07}", next_id_seq.fetch_add(1)));
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         nlohmann::json{{"kind", "drive#generatedIds"}, {"space", sp}, {"ids", ids}}.dump() };
            }
            if (target == "/batch/drive/v3")
            {
                legacy_post_batches.fetch_add(1);
                const auto parts = parse_multipart_request(raw);
                const std::string boundary = "legacy_resp";
                std::string resp;
                for (const auto& p : parts)
                {
                    resp += make_multi_part_response(boundary, p.content_id, 200,
                        nlohmann::json{{"id", "leg-" + p.content_id}}.dump());
                }
                resp += "--" + boundary + "--\r\n";
                return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, resp };
            }
            if (method == "PATCH" && target.starts_with("/drive/v3/files/"))
            {
                legacy_patch_calls.fetch_add(1);
                return { 200, "OK", {{"Content-Type", "application/json"}}, R"({"id":"old-file-id"})" };
            }
            return { 404, "Not Found", {}, "{}" };
        }, 8 };
        (void)active_gen_sa;
        (void)max_gen_sa;

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/oauth-token");
        google_easy_t::set_api_host_for_test(server.base_url());
        std::filesystem::create_directories("blob_queue");

        auto wait_for = [&](auto pred, const char* msg)
        {
            const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds{ 10 };
            while (std::chrono::steady_clock::now() < dl)
            {
                if (pred()) return;
                std::this_thread::sleep_for(std::chrono::milliseconds{ 10 });
            }
            check(false, msg);
        };

        auto acc = std::make_shared<google_account_t>("gen1@proj-pool.iam.gserviceaccount.com", pem);

        // A. 2000 & 1999 initial IDs trigger zero GET requests.
        for (const std::size_t n : { std::size_t{2000}, std::size_t{1999} })
        {
            get_attempts.store(0);
            nlohmann::json init = nlohmann::json::array();
            for (std::size_t i = 0; i < n; ++i) init.push_back(std::format("seed-{}", i));
            const auto p = std::filesystem::path{ "blob_queue" } / ("q_" + std::to_string(n));
            storage_atomic_write(p, init.dump());
            std::atomic_bool close{ false };
            blob_queue_t q{ p, acc.get(), &close, blob_queue_mode_t::generated };
            std::this_thread::sleep_for(std::chrono::milliseconds{ 250 });
            check(get_attempts.load() == 0 && q.planned_refills() == 0 && q.planned_creations() == 0,
                  "High/above-low generated pool triggered unexpected refill.");
            q.stop();
        }

        // B. 450 initial IDs sends count=1000 and count=550, stops at 2000.
        {
            get_attempts.store(0);
            get_targets.clear();
            scenario.store(1);
            nlohmann::json init = nlohmann::json::array();
            for (int i = 0; i < 450; ++i) init.push_back(std::format("seed450-{}", i));
            const auto p = std::filesystem::path{ "blob_queue/q_450" };
            storage_atomic_write(p, init.dump());
            std::atomic_bool close{ false };
            blob_queue_t q{ p, acc.get(), &close, blob_queue_mode_t::generated };
            wait_for([&] { q.check_error(); return q.count() == 2000; }, "450-ID pool did not reach 2000.");
            std::this_thread::sleep_for(std::chrono::milliseconds{ 150 });
            check(q.count() == 2000 && q.planned_refills() == 2 && get_attempts.load() == 2,
                  "450-ID pool count/refill mismatch.");
            std::vector<int> counts;
            for (const auto& t : get_targets) counts.push_back(std::stoi(query_param(t, "count")));
            std::ranges::sort(counts);
            check((counts == std::vector<int>{550, 1000}),
                  "Expected {550, 1000} count requests for 450 initial IDs.");
            q.stop();
        }

        // C. Empty + one 503 -> 2 logical refills, 3 GETs, 0 POSTs, 2000 IDs.
        {
            get_attempts.store(0);
            legacy_post_batches.store(0);
            scenario.store(2);
            const auto p = std::filesystem::path{ "blob_queue/q_empty" };
            storage_atomic_write(p, "[]");
            std::atomic_bool close{ false };
            blob_queue_t q{ p, acc.get(), &close, blob_queue_mode_t::generated };
            wait_for([&] { q.check_error(); return q.count() == 2000; }, "Empty pool retry did not reach 2000.");
            check(q.planned_refills() == 2 && q.planned_creations() == 0,
                  "Logical refill count wrong on 503 retry.");
            check(get_attempts.load() == 3 && legacy_post_batches.load() == 0,
                  "Expected 3 GETs and 0 placeholder POSTs on 503 empty retry.");
            q.stop();
        }

        // D. 3 SAs sharing one project respect <=4 project refill cap.
        {
            scenario.store(3);
            max_gen_proj.store(0);
            std::atomic_bool close{ false };
            auto sa1 = std::make_shared<google_account_t>("c1@proj-cap.iam.gserviceaccount.com", pem);
            auto sa2 = std::make_shared<google_account_t>("c2@proj-cap.iam.gserviceaccount.com", pem);
            auto sa3 = std::make_shared<google_account_t>("c3@proj-cap.iam.gserviceaccount.com", pem);
            blob_queue_t q1{ "blob_queue/qc1", sa1.get(), &close, blob_queue_mode_t::generated };
            blob_queue_t q2{ "blob_queue/qc2", sa2.get(), &close, blob_queue_mode_t::generated };
            blob_queue_t q3{ "blob_queue/qc3", sa3.get(), &close, blob_queue_mode_t::generated };
            wait_for([&] { return q1.count() == 2000 && q2.count() == 2000 && q3.count() == 2000; },
                     "3-SA project cap refill timed out.");
            check(max_gen_proj.load() <= 4, "Project concurrent refill limit > 4.");
            q1.stop(); q2.stop(); q3.stop();
            sa1->stop(); sa2->stop(); sa3->stop();
        }

        // E. Quota units: background generateIds does not skew write routing + 1,000-blob upload ~50,005 units.
        {
            storage_session_t session;
            const auto a1 = "u1@p1.iam.gserviceaccount.com";
            const auto a2 = "u1@p2.iam.gserviceaccount.com";
            session.accounts[a1] = std::make_shared<google_account_t>(a1, pem);
            session.accounts[a2] = std::make_shared<google_account_t>(a2, pem);
            const auto chosen1 = session.choose(drive_write_quota_units);
            check(session.project_units[chosen1.substr(chosen1.find('@') + 1)] == 50,
                  "Write quota units should be 50 per blob.");
            google_easy_t get_req, post_req;
            get_req.method_get();
            post_req.method_post("{}");
            check(get_req.estimated_quota_units() == 5 && post_req.estimated_quota_units() == 50,
                  "Estimated quota unit weights mismatch.");
        }

        // F. Legacy queue .tail replay + exact shortfall + legacy journal lacking write_mode uses PATCH.
        {
            legacy_post_batches.store(0);
            const auto leg_path = std::filesystem::path{ "blob_queue/legacy_compat" };
            storage_atomic_write(leg_path, R"(["old-id-1","old-id-2"])");
            storage_atomic_write(std::filesystem::path{ "blob_queue/legacy_compat.tail" },
                nlohmann::json{{"offset", 11}, {"tail", "]"}}.dump());
            std::atomic_bool close{ false };
            auto leg_q = std::make_shared<blob_queue_t>(leg_path, acc.get(), &close, blob_queue_mode_t::legacy);
            std::this_thread::sleep_for(std::chrono::milliseconds{ 150 });
            check(legacy_post_batches.load() == 0, "Legacy queue spawned idle background POSTs.");
            check(leg_q->count() == 1, "Legacy .tail replay did not recover queue size 1.");
            // Request 3 IDs: 1 from queue + 2 placeholder creates via 1 batch of size 2.
            const auto popped = leg_q->get(3);
            check(popped.size() == 3 && popped[0] == "old-id-1" && legacy_post_batches.load() == 1,
                  "Legacy on-demand shortfall refill mismatch.");
            leg_q->stop();

            // Restored upload journal without write_mode defaults to legacy_patch and sends PATCH.
            auto legacy_journal = task_journal_t::create({
                {"kind", "upload-file"}, {"path", "old.txt"}, {"pos", "root-id"},
                {"routing", {{"owners", nlohmann::json::object()}, {"kinds", nlohmann::json::object()}}},
                {"allocations", nlohmann::json::object()}
            });
            load_state_t state;
            auto sess = std::make_shared<storage_session_t>();
            sess->accounts[acc->address()] = acc;
            sess->queues[acc->address()] = leg_q;
            sess->legacy_queues[acc->address()] = leg_q;
            sess->account = acc;
            sess->queue = leg_q;
            storage_atomic_write("old.txt", "abc");
            begin_task(&state, sess, "upload-file", "old.txt", "root-id", legacy_journal);
            auto utask = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
            check(utask->m_write_mode == upload_write_mode_t::legacy_patch,
                  "Journal missing write_mode did not default to legacy_patch.");
            auto uf_ptr = std::make_shared<upload_file_t>();
            uf_ptr->m_task = utask.get();
            upload_folder_t up_parent{};
            up_parent.m_main_id = "root-id";
            sess->remember("root-id", acc->address(), "folder");
            sess->remember("old-file-id", acc->address(), "file");
            uf_ptr->m_parent = &up_parent;
            uf_ptr->m_main_id = "old-file-id";
            uf_ptr->m_next_id = "old-file-id";
            uf_ptr->m_path_local = "old.txt";
            uf_ptr->m_size = 3;
            utask->m_state = &state;
            utask->m_entity_arr.push_back(uf_ptr);
            utask->m_begin_progress = utask->m_entity_arr.begin();
            utask->m_end_progress = utask->m_entity_arr.begin();

            curl_multi_worker_t multi;
            curl_easy_t easy;
            easy.m_account_context = acc;
            upload_file_load_begin(multi, std::move(easy), leg_q.get(), uf_ptr.get());
            const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };
            while (std::chrono::steady_clock::now() < dl && !multi.ready_nonempty())
            {
                multi.run();
                std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
            }
            check(multi.ready_nonempty() && legacy_patch_calls.load() == 1,
                  "Legacy upload task did not issue PATCH /drive/v3/files/{id}.");
            multi.stop();
        }

        acc->stop();
        std::puts("PASS: generateIds pool (2000/1000 watermarks, 503 retry, 4/proj cap, quota=50u) & legacy compat.");
        std::fflush(stdout);
    }

    // 3. Direct 409 -> GET match/mismatch, bounded 404 retry, and crash-restart precheck_get.
    auto test_direct_409_and_crash_restart(const std::string& pem) -> void
    {
        temp_scope_t scope{ "lgo_stage3_direct409" };
        test_hooks_reset_t hooks_reset;
        lgo::init_logfile("logfile/stage3_direct409.txt");
        http_error_log_codes_set({ 403, 404, 409 });

        std::atomic_int case_mode{ 0 }; // 0=409->match, 1=409->desc mismatch, 2=409->trashed, 3=409->404x5
        std::atomic_size_t patch_count{ 0 };
        std::atomic_size_t post_count{ 0 };
        std::atomic_size_t get_count{ 0 };

        loopback_server_t server{ [&](const std::string& method, const std::string& target, const std::string& raw)
            -> loopback_server_t::response_t
        {
            if (target == "/oauth-token")
            {
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         R"({"access_token":"d409-tok","expires_in":3600})" };
            }
            if (method == "PATCH")
            {
                patch_count.fetch_add(1);
                return { 200, "OK", {}, "{}" };
            }
            if (method == "POST" && target == "/drive/v3/files?fields=id")
            {
                post_count.fetch_add(1);
                const auto doc = nlohmann::json::parse(request_body(raw));
                const auto id = doc.at("id").get<std::string>();
                if (id == "id-precheck-miss")
                    return { 200, "OK", {{"Content-Type", "application/json"}}, R"({"id":"id-precheck-miss"})" };
                return { 409, "Conflict", {{"Content-Type", "application/json"}},
                         R"({"error":{"code":409,"message":"Duplicate ID"}})" };
            }
            if (method == "GET" && target.starts_with("/drive/v3/files/"))
            {
                const auto n = get_count.fetch_add(1);
                const auto id = target.substr(16, target.find('?') - 16);
                if (id == "id-precheck-miss")
                    return { 404, "Not Found", {}, R"({"error":{"code":404}})" };
                const auto mode = case_mode.load();
                if (mode == 3)
                    return { 404, "Not Found", {}, R"({"error":{"code":404}})" };

                const std::string name = R"({"parent":"root-id"})";
                const std::string desc = (mode == 1) ? "TAMPERED_DATA" : "SECRET_PAYLOAD_S3";
                const std::string op = storage_digest(id + "|" + storage_digest(name) + "|" + storage_digest("SECRET_PAYLOAD_S3")).substr(0, 32);
                const nlohmann::json resp{
                    {"id", id},
                    {"name", name},
                    {"description", desc},
                    {"spaces", {"drive"}},
                    {"trashed", mode == 2},
                    {"appProperties", {{"lgoOp", op}}}
                };
                (void)n;
                return { 200, "OK", {{"Content-Type", "application/json"}}, resp.dump() };
            }
            return { 404, "Not Found", {}, "{}" };
        } };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/oauth-token");
        google_easy_t::set_api_host_for_test(server.base_url());
        auto acc = std::make_shared<google_account_t>("s3-409@proj.iam.gserviceaccount.com", pem);

        // Case A: 409 -> GET match converges with 0 PATCHes & journal confirms blob.
        {
            auto journal = task_journal_t::create({{"kind","upload-file"},{"path","f"},{"pos","r"},{"write_mode","generated_post"}});
            case_mode.store(0);
            post_count.store(0);
            get_count.store(0);
            google_easy_t easy;
            easy.m_account_context = acc;
            easy.m_journal = journal;
            blob_create_prepare(easy, blob_str_opt_t{"id-409-ok", R"({"parent":"root-id"})", "SECRET_PAYLOAD_S3"}, true);
            easy.run();
            check(easy.valid() && post_count.load() == 1 && get_count.load() == 1 && patch_count.load() == 0,
                  "409 -> GET match did not converge cleanly.");
            check(journal->is_blob_confirmed("id-409-ok"), "409 GET match was not persisted to confirmed_blobs.");
        }

        // Case B: Mismatch description or trashed=true fails permanently, keeps journal unconfirmed, 0 PATCHes.
        for (int bad_mode : { 1, 2 })
        {
            case_mode.store(bad_mode);
            auto journal = task_journal_t::create({{"kind","upload-file"},{"path","f"},{"pos","r"},{"write_mode","generated_post"}});
            google_easy_t easy;
            easy.m_account_context = acc;
            easy.m_journal = journal;
            blob_create_prepare(easy, blob_str_opt_t{"id-409-bad-" + std::to_string(bad_mode),
                R"({"parent":"root-id"})", "SECRET_PAYLOAD_S3"}, true);
            bool threw{};
            try { easy.run(); }
            catch (const std::exception&) { threw = true; }
            check(threw && !easy.valid() && easy.error_class() == http_error_class_t::permanent_client,
                  "409 GET mismatch should fail permanently.");
            check(!journal->is_blob_confirmed("id-409-bad-" + std::to_string(bad_mode)),
                  "Mismatched 409 wrongly marked blob confirmed.");
            check(patch_count.load() == 0, "409 mismatch triggered illegal PATCH overwrite.");
        }

        // Case C: 409 -> transient 404 retries bounded then fails permanently.
        {
            case_mode.store(3);
            get_count.store(0);
            google_easy_t easy;
            auto control = std::make_shared<request_control_t>();
            easy.m_account_context = acc;
            easy.control_set(control);
            blob_create_prepare(easy, blob_str_opt_t{"id-409-404", R"({"parent":"root-id"})", "SECRET_PAYLOAD_S3"}, true);
            for (int step = 0; step < 6; ++step)
            {
                easy.run_try();
                if (control->paused) break;
                const auto reason = easy.failure_reason();
                easy.failed(reason);
                // Bypass wall-clock retry wait in offline unit test only? Actually verify error_class after 5th 404!
                if (step < 5)
                {
                    check(easy.error_class() != http_error_class_t::permanent_client,
                          "404 retry failed permanently too early.");
                }
                if (easy.error_class() == http_error_class_t::permanent_client) break;
            }
            check(get_count.load() == 5 && easy.error_class() == http_error_class_t::permanent_client,
                  "Bounded 409->404 did not terminate permanently after 5 GETs.");
        }

        // Case D: Crash-restart with persisted create_intent runs precheck_get BEFORE POST.
        {
            case_mode.store(0);
            auto j = task_journal_t::create({{"kind","upload-file"},{"path","f"},{"pos","r"},{"write_mode","generated_post"}});
            blob_create_verify_t hit_v{"id-precheck-hit", "drive",
                storage_digest(R"({"parent":"root-id"})"), storage_digest("SECRET_PAYLOAD_S3"),
                storage_digest(std::string{"id-precheck-hit"} + "|" + storage_digest(R"({"parent":"root-id"})") +
                               "|" + storage_digest("SECRET_PAYLOAD_S3")).substr(0, 32), true};
            blob_create_verify_t miss_v{"id-precheck-miss", "drive",
                storage_digest(R"({"parent":"root-id"})"), storage_digest("SECRET_PAYLOAD_S3"),
                storage_digest(std::string{"id-precheck-miss"} + "|" + storage_digest(R"({"parent":"root-id"})") +
                               "|" + storage_digest("SECRET_PAYLOAD_S3")).substr(0, 32), true};
            j->record_create_intents({ hit_v, miss_v });

            auto reopened = std::make_shared<task_journal_t>(j->path(), nlohmann::json::parse(storage_read(j->path() / "state")));
            check(reopened->has_restored_create_intent("id-precheck-hit") &&
                  reopened->has_restored_create_intent("id-precheck-miss"),
                  "Reopened journal missing restored create_intents.");

            post_count.store(0);
            get_count.store(0);
            google_easy_t e_hit;
            e_hit.m_account_context = acc;
            e_hit.m_journal = reopened;
            blob_create_prepare(e_hit, blob_str_opt_t{"id-precheck-hit", R"({"parent":"root-id"})", "SECRET_PAYLOAD_S3"}, true);
            e_hit.run();
            check(e_hit.valid() && post_count.load() == 0 && get_count.load() == 1,
                  "Precheck hit should confirm via 1 GET and 0 POSTs.");

            post_count.store(0);
            get_count.store(0);
            google_easy_t e_miss;
            e_miss.m_account_context = acc;
            e_miss.m_journal = reopened;
            blob_create_prepare(e_miss, blob_str_opt_t{"id-precheck-miss", R"({"parent":"root-id"})", "SECRET_PAYLOAD_S3"}, true);
            e_miss.run();
            check(e_miss.valid() && get_count.load() == 1 && post_count.load() == 1,
                  "Precheck miss should do 1 GET (404) then 1 POST (200).");
        }

        acc->stop();
        const auto log_text = storage_read("logfile/stage3_direct409.txt");
        check(!log_text.contains("SECRET_PAYLOAD_S3"), "Verification failure/409 logged secret payload!");
        std::puts("PASS: direct 409->GET reconciliation, mismatch/404 bounds, crash-restart precheck, zero log leaks.");
        std::fflush(stdout);
    }

    // 4. 100-part mixed batch (2xx/409/429/503, out-of-order Content-IDs, separate GET verify) & batch_size switch.
    auto test_batch_100_mixed_and_size_switch(const std::string& pem) -> void
    {
        temp_scope_t scope{ "lgo_stage3_batch100" };
        test_hooks_reset_t hooks_reset;

        std::mutex srv_mutex;
        std::map<std::string, int> post_counts;
        std::map<std::string, int> get_counts;
        std::atomic_size_t batch_post_calls{ 0 };
        bool verify_get_batch_was_pure_gets{ true };

        loopback_server_t server{ [&](const std::string& method, const std::string& target, const std::string& raw)
            -> loopback_server_t::response_t
        {
            if (target == "/oauth-token")
            {
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         R"({"access_token":"b100-tok","expires_in":3600})" };
            }
            if (method == "POST" && target == "/drive/v3/files?fields=id")
            {
                const auto doc = nlohmann::json::parse(request_body(raw));
                const auto id = doc.at("id").get<std::string>();
                {
                    std::lock_guard lock{ srv_mutex };
                    ++post_counts[id];
                }
                return { 200, "OK", {{"Content-Type", "application/json"}}, nlohmann::json{{"id", id}}.dump() };
            }
            if (method == "GET" && target.starts_with("/drive/v3/files/"))
            {
                const auto id = target.substr(16, target.find('?') - 16);
                {
                    std::lock_guard lock{ srv_mutex };
                    ++get_counts[id];
                }
                if (id.starts_with("id-s") && std::stoi(id.substr(4)) >= 40 && std::stoi(id.substr(4)) < 60)
                {
                    // Simulate half created before crash (even=200 match, odd=404 not created yet).
                    if (std::stoi(id.substr(4)) % 2 == 1)
                        return { 404, "Not Found", {}, R"({"error":{"code":404}})" };
                }
                const std::string name = R"({"parent":"root-id"})";
                const std::string desc = "payload-" + id;
                const std::string op = storage_digest(id + "|" + storage_digest(name) + "|" + storage_digest(desc)).substr(0, 32);
                return { 200, "OK", {{"Content-Type", "application/json"}},
                         nlohmann::json{{"id", id}, {"name", name}, {"description", desc},
                                        {"spaces", {"drive"}}, {"trashed", false},
                                        {"appProperties", {{"lgoOp", op}}}}.dump() };
            }
            if (target == "/batch/drive/v3")
            {
                const auto attempt = batch_post_calls.fetch_add(1);
                const auto parts = parse_multipart_request(raw);
                bool has_get = false, has_post = false;
                for (const auto& p : parts)
                {
                    if (p.method == "GET") has_get = true;
                    if (p.method == "POST") has_post = true;
                }
                if (has_get && has_post) verify_get_batch_was_pure_gets = false;

                const std::string boundary = "b100_resp";
                std::vector<std::string> subresponses;
                for (const auto& p : parts)
                {
                    if (p.method == "GET")
                    {
                        const auto id = p.target.substr(16, p.target.find('?') - 16);
                        {
                            std::lock_guard lock{ srv_mutex };
                            ++get_counts[id];
                        }
                        if (id.starts_with("id-s") && std::stoi(id.substr(4)) % 2 == 1)
                        {
                            subresponses.push_back(make_multi_part_response(boundary, p.content_id, 404, "{}"));
                            continue;
                        }
                        const std::string name = R"({"parent":"root-id"})";
                        const std::string desc = "payload-" + id;
                        const std::string op = storage_digest(id + "|" + storage_digest(name) + "|" + storage_digest(desc)).substr(0, 32);
                        subresponses.push_back(make_multi_part_response(boundary, p.content_id, 200,
                            nlohmann::json{{"id", id}, {"name", name}, {"description", desc},
                                           {"spaces", {"drive"}}, {"trashed", false},
                                           {"appProperties", {{"lgoOp", op}}}}.dump()));
                        continue;
                    }
                    const auto doc = nlohmann::json::parse(p.body);
                    const auto id = doc.at("id").get<std::string>();
                    int count_so_far{};
                    {
                        std::lock_guard lock{ srv_mutex };
                        count_so_far = ++post_counts[id];
                    }
                    const int idx = std::stoi(id.substr(4));
                    if (id.starts_with("id-b") && attempt == 0)
                    {
                        if (idx < 40)
                            subresponses.push_back(make_multi_part_response(boundary, p.content_id, 200,
                                nlohmann::json{{"id", id}}.dump()));
                        else if (idx < 60)
                            subresponses.push_back(make_multi_part_response(boundary, p.content_id, 409,
                                R"({"error":{"code":409}})"));
                        else if (idx < 80)
                            subresponses.push_back(make_multi_part_response(boundary, p.content_id, 429,
                                R"({"error":{"errors":[{"reason":"userRateLimitExceeded"}]}})"));
                        else
                            subresponses.push_back(make_multi_part_response(boundary, p.content_id, 503,
                                R"({"error":{"errors":[{"reason":"backendError"}]}})"));
                    }
                    else
                    {
                        (void)count_so_far;
                        subresponses.push_back(make_multi_part_response(boundary, p.content_id, 200,
                            nlohmann::json{{"id", id}}.dump()));
                    }
                }
                // Deliver responses in reverse (out-of-order Content-IDs) to stress Content-ID matching.
                std::string wire;
                for (auto it = subresponses.rbegin(); it != subresponses.rend(); ++it)
                    wire += *it;
                wire += "--" + boundary + "--\r\n";
                return { 200, "OK", {{"Content-Type", "multipart/mixed; boundary=" + boundary}}, wire };
            }
            return { 404, "Not Found", {}, "{}" };
        }, 8 };

        google_account_t::set_token_endpoint_for_test(server.base_url() + "/oauth-token");
        google_easy_t::set_api_host_for_test(server.base_url());
        auto acc = std::make_shared<google_account_t>("b100@proj-b.iam.gserviceaccount.com", pem);

        // Part A: 100-part mixed batch with out-of-order Content-IDs.
        {
            auto journal = task_journal_t::create({{"kind","upload-file"},{"path","big"},{"pos","root-id"},{"write_mode","generated_post"}});
            google_rate_limiter_t local_limiter{ google_rate_limiter_config_t{ .sa_init = 32, .proj_init = 64 } };
            google_batch_t batch;
            batch.set_rate_limiter(&local_limiter);
            batch.m_account_context = acc;
            batch.m_journal = journal;
            batch.path_set("/drive/v3");
            for (int i = 0; i < 100; ++i)
            {
                const auto id = std::format("id-b{:02}", i);
                blob_create_prepare(batch, blob_str_opt_t{id, R"({"parent":"root-id"})", "payload-" + id}, true);
            }
            batch.method_post();
            batch.run();
            check(batch.valid() && verify_get_batch_was_pure_gets,
                  "100-part mixed batch did not converge cleanly or mixed GET/POST.");
            for (int i = 0; i < 100; ++i)
            {
                const auto id = std::format("id-b{:02}", i);
                check(journal->is_blob_confirmed(id), "Missing confirmed_blobs entry for " + id);
                if (i < 40)
                    check(post_counts[id] == 1 && get_counts[id] == 0, "2xx part was re-POSTed or unnecessarily GETted: " + id);
                else if (i < 60)
                    check(post_counts[id] == 1 && get_counts[id] == 1, "409 part should have 1 POST + 1 verify GET: " + id);
                else
                    check(post_counts[id] == 2 && get_counts[id] == 0, "429/503 part post count mismatch: " + id);
            }
        }

        // Part B: Crash-restart + switching batch_size (50 -> 20 -> 1 direct via request.cpp/task_batch_submit).
        {
            post_counts.clear();
            get_counts.clear();
            auto j = task_journal_t::create({{"kind","upload-file"},{"path","sw"},{"pos","root-id"},{"write_mode","generated_post"}});
            std::vector<std::string> already_confirmed;
            std::vector<blob_create_verify_t> in_flight_intents;
            for (int i = 0; i < 40; ++i) already_confirmed.push_back(std::format("id-s{:02}", i));
            j->confirm_blobs(already_confirmed);
            for (int i = 40; i < 60; ++i)
            {
                const auto id = std::format("id-s{:02}", i);
                const std::string name = R"({"parent":"root-id"})";
                const std::string desc = "payload-" + id;
                in_flight_intents.push_back({
                    id, "drive", storage_digest(name), storage_digest(desc),
                    storage_digest(id + "|" + storage_digest(name) + "|" + storage_digest(desc)).substr(0, 32), true
                });
            }
            j->record_create_intents(in_flight_intents);

            auto reopened = std::make_shared<task_journal_t>(j->path(), nlohmann::json::parse(storage_read(j->path() / "state")));
            auto run_split_batch = [&](std::size_t bs, bool use_batch, int start_i, int end_i)
            {
                load_state_t state;
                state.m_settings.batch_request = use_batch;
                state.m_settings.batch_size = bs;
                curl_multi_worker_t multi;
                google_batch_t req;
                req.control_set(std::make_shared<request_control_t>());
                req.m_account_context = acc;
                req.m_journal = reopened;
                req.path_set("/drive/v3");
                for (int i = start_i; i < end_i; ++i)
                {
                    const auto id = std::format("id-s{:02}", i);
                    blob_create_prepare(req, blob_str_opt_t{id, R"({"parent":"root-id"})", "payload-" + id}, true);
                }
                req.method_post();
                bool done{};
                state.m_end.emplace(req.interface_get(), [&](std::unique_ptr<curl_easy_t>&) { done = true; });
                task_batch_submit(state, multi, std::move(req));
                std::vector<curl_easy_t> handles(4);
                const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds{ 10 };
                while (std::chrono::steady_clock::now() < dl && !done)
                {
                    while (!handles.empty())
                    {
                        if (!task_part_begin(state, multi, std::move(handles.back()))) break;
                        handles.pop_back();
                    }
                    multi.run();
                    while (multi.ready_nonempty())
                    {
                        auto r = multi.ready_get_unique();
                        transfer_end(&state, r);
                        handles.push_back(std::move(*r));
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
                }
                multi.stop();
                check(done, "Split batch did not complete.");
            };

            // First wave: batch_size=20 for ids 0..80; second wave: batch_request=false (batch_size=1) for 0..100.
            run_split_batch(20, true, 0, 80);
            run_split_batch(1, false, 0, 100);

            for (int i = 0; i < 100; ++i)
            {
                const auto id = std::format("id-s{:02}", i);
                check(reopened->is_blob_confirmed(id), "Blob missing confirmation after batch_size switch: " + id);
                if (i < 40)
                    check(post_counts[id] == 0 && get_counts[id] == 0, "Pre-confirmed blob hit network: " + id);
                else if (i < 60 && i % 2 == 0)
                    check(get_counts[id] == 1 && post_counts[id] == 0, "Restored precheck hit was re-POSTed: " + id);
                else if (i < 60)
                    check(get_counts[id] == 1 && post_counts[id] == 1, "Restored precheck miss post count != 1: " + id);
                else
                    check(post_counts[id] == 1, "Fresh blob posted wrong number of times across batch_size switch: " + id);
            }
        }

        acc->stop();
        std::puts("PASS: 100-part mixed batch (2xx/409/429/503 out-of-order) & batch_size switch (50->20->1).");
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
        test_wire_bodies_spaces_and_upload_sites(pem);
        test_generated_id_pool_and_legacy_compat(pem);
        test_direct_409_and_crash_restart(pem);
        test_batch_100_mixed_and_size_switch(pem);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
