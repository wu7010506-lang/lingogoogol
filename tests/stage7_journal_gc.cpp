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
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        return out;
    }

    auto query_param(std::string_view target, std::string_view key) -> std::string
    {
        const auto qpos = target.find('?');
        if (qpos == std::string::npos) return {};
        auto rest = target.substr(qpos + 1);
        while (!rest.empty())
        {
            const auto amp = rest.find('&');
            const auto pair = amp == std::string::npos ? rest : rest.substr(0, amp);
            const auto eq = pair.find('=');
            if (eq != std::string::npos && pair.substr(0, eq) == key)
                return std::string{ pair.substr(eq + 1) };
            if (amp == std::string::npos) break;
            rest.remove_prefix(amp + 1);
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

    auto parse_multipart_request(std::string_view raw) -> std::vector<parsed_batch_part_t>
    {
        std::vector<parsed_batch_part_t> out;
        const auto hdr_end = raw.find("\r\n\r\n");
        if (hdr_end == std::string::npos) return out;
        const auto headers = ascii_lower(raw.substr(0, hdr_end));
        const auto bpos = headers.find("boundary=");
        if (bpos == std::string::npos) return out;
        auto bend = headers.find_first_of("\r\n;", bpos + 9);
        std::string boundary = std::string{ raw.substr(bpos + 9,
            (bend == std::string::npos ? headers.size() : bend) - (bpos + 9)) };
        if (boundary.size() >= 2 && boundary.front() == '"' && boundary.back() == '"')
            boundary = boundary.substr(1, boundary.size() - 2);
        const std::string delim = "--" + boundary;
        const auto body = raw.substr(hdr_end + 4);

        std::size_t pos = body.find(delim);
        while (pos != std::string::npos)
        {
            pos += delim.size();
            if (body.substr(pos, 2) == "--") break;
            if (body.substr(pos, 2) == "\r\n") pos += 2;
            const auto next = body.find("\r\n" + delim, pos);
            if (next == std::string::npos) break;
            const auto part = body.substr(pos, next - pos);
            const auto part_hdr_end = part.find("\r\n\r\n");
            if (part_hdr_end == std::string::npos) { pos = next + 2; continue; }
            const auto part_hdr = ascii_lower(part.substr(0, part_hdr_end));
            std::string cid;
            if (const auto cpos = part_hdr.find("content-id:"); cpos != std::string::npos)
            {
                auto vs = cpos + 11;
                while (vs < part_hdr.size() && part_hdr[vs] == ' ') ++vs;
                const auto ve = part_hdr.find("\r\n", vs);
                cid = std::string{ part.substr(vs, (ve == std::string::npos ? part_hdr.size() : ve) - vs) };
            }
            const auto inner = part.substr(part_hdr_end + 4);
            const auto inner_hdr_end = inner.find("\r\n\r\n");
            const auto first_nl = inner.find("\r\n");
            const auto req_line = inner.substr(0, first_nl);
            const auto sp1 = req_line.find(' ');
            const auto sp2 = req_line.find(' ', sp1 + 1);
            out.push_back({
                cid,
                std::string{ req_line.substr(0, sp1) },
                std::string{ req_line.substr(sp1 + 1, sp2 - sp1 - 1) },
                inner_hdr_end == std::string_view::npos ? std::string{} : std::string{ inner.substr(inner_hdr_end + 4) }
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

        explicit keepalive_server_t(handler_fn handler, std::size_t worker_count = 16)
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
        return std::make_shared<google_account_t>(std::move(email), pem);
    }

    auto make_deterministic_bytes(std::size_t count, std::uint8_t seed) -> std::string
    {
        std::string out(count, '\0');
        for (std::size_t i{}; i < count; ++i)
            out[i] = static_cast<char>((seed + (i * 131u) + (i >> 8)) & 0xFFu);
        return out;
    }

    struct mock_drive_state_t
    {
        std::mutex mu;
        std::map<std::string, nlohmann::json> files;
        std::atomic_uint64_t next_gen_id{ 1 };
        std::atomic_uint64_t create_post_calls{};
        std::atomic_uint64_t content_create_calls{};
        std::atomic_uint64_t root_patch_calls{};
        std::atomic_uint64_t duplicate_creates{};
        std::atomic_bool fail_root_patch{ false };
        std::mutex filter_mu;
        std::string fail_desc_prefix;
    };

    auto start_mock_drive(mock_drive_state_t& store) -> std::unique_ptr<keepalive_server_t>
    {
        return std::make_unique<keepalive_server_t>(
            [&store](const std::string& method, const std::string& target, const std::string& raw)
                -> keepalive_server_t::response_t
            {
                if (target == "/token")
                    return { 200, "OK", {}, R"({"access_token":"tok-s7","expires_in":3600,"token_type":"Bearer"})" };

                auto handle_single = [&](const std::string& m, const std::string& t, const std::string& body)
                    -> std::pair<int, std::string>
                {
                    if (m == "GET" && t.starts_with("/drive/v3/files/generateIds"))
                    {
                        const auto cs = query_param(t, "count");
                        const int cnt = cs.empty() ? 10 : std::stoi(cs);
                        auto arr = nlohmann::json::array();
                        for (int i = 0; i < cnt; ++i)
                            arr.push_back("id-" + std::to_string(store.next_gen_id.fetch_add(1)));
                        return { 200, nlohmann::json{ { "ids", arr } }.dump() };
                    }
                    if (m == "POST" && t.starts_with("/drive/v3/files"))
                    {
                        const auto doc = nlohmann::json::parse(body, nullptr, false);
                        if (!doc.is_object())
                            return { 400, R"({"error":{"errors":[{"reason":"badRequest"}]}})" };
                        const std::string desc = doc.value("description", "");
                        {
                            std::lock_guard flk{ store.filter_mu };
                            if (!store.fail_desc_prefix.empty() && desc.starts_with(store.fail_desc_prefix))
                                return { 400, R"({"error":{"errors":[{"reason":"badRequest"}]}})" };
                        }
                        store.create_post_calls.fetch_add(1);
                        const std::string name_str = doc.value("name", "");
                        if (name_str.find("\"parent\"") != std::string::npos &&
                            name_str.find("\"parent_account\"") != std::string::npos &&
                            name_str.find("\"account\"") == std::string::npos &&
                            name_str.find("\"next\"") == std::string::npos)
                        {
                            store.content_create_calls.fetch_add(1);
                        }
                        const std::string id = doc.contains("id")
                            ? doc.at("id").get<std::string>()
                            : "leg-" + std::to_string(store.next_gen_id.fetch_add(1));
                        nlohmann::json stored{
                            { "id", id },
                            { "name", name_str },
                            { "description", desc },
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
                        if (id == "root-id")
                        {
                            if (store.fail_root_patch.load())
                                return { 400, R"({"error":{"errors":[{"reason":"badRequest"}]}})" };
                            store.root_patch_calls.fetch_add(1);
                        }
                        const auto patch = nlohmann::json::parse(body, nullptr, false);
                        std::lock_guard lk{ store.mu };
                        auto& doc = store.files[id];
                        doc["id"] = id;
                        for (auto& [k, v] : patch.items()) doc[k] = v;
                        return { 200, doc.dump() };
                    }
                    if (m == "GET" && t.starts_with("/drive/v3/files/"))
                    {
                        auto id = t.substr(16);
                        if (const auto q = id.find('?'); q != std::string::npos) id.resize(q);
                        std::lock_guard lk{ store.mu };
                        const auto it = store.files.find(id);
                        if (it == store.files.end())
                            return { 404, R"({"error":{"errors":[{"reason":"notFound"}]}})" };
                        return { 200, it->second.dump() };
                    }
                    return { 404, R"({"error":{"errors":[{"reason":"notFound"}]}})" };
                };

                if (method == "POST" && target == "/batch/drive/v3")
                {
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
            }, 16);
    }

    auto make_fresh_session(const std::filesystem::path& dir, const std::string& sp_id,
                            const std::shared_ptr<google_account_t>& acc,
                            std::atomic_bool& close_flag,
                            std::shared_ptr<blob_queue_t>& gen_out,
                            std::shared_ptr<blob_queue_t>& leg_out,
                            bool start_gen = true) -> std::shared_ptr<storage_session_t>
    {
        gen_out = std::make_shared<blob_queue_t>(dir / "gen_q", acc.get(), &close_flag, blob_queue_mode_t::generated, start_gen);
        leg_out = std::make_shared<blob_queue_t>(dir / "leg_q", acc.get(), &close_flag, blob_queue_mode_t::legacy, false);
        auto session = std::make_shared<storage_session_t>();
        session->account = acc;
        session->queue = gen_out;
        session->address = acc->address();
        session->storage_id = sp_id;
        session->root_path = lgo::path_utf8(dir / "roots" / sp_id);
        session->root = "root-id";
        session->root_account = session->address;
        session->accounts[session->address] = acc;
        session->queues[session->address] = gen_out;
        session->legacy_queues[session->address] = leg_out;
        session->remember("root-id", session->address, "folder");
        return session;
    }

    auto seed_root(mock_drive_state_t& store) -> void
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

    auto pump_until(load_state_t& state,
                    std::shared_ptr<storage_session_t> session,
                    const std::function<bool()>& stop_when,
                    std::chrono::seconds timeout = std::chrono::seconds{ 30 },
                    bool fail_on_pause = true) -> void
    {
        curl_multi_worker_t multi;
        std::vector<curl_easy_t> pool(32);
        struct stop_guard_t
        {
            curl_multi_worker_t& m;
            ~stop_guard_t() { m.stop(); }
        } guard{ multi };
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline && !stop_when())
        {
            if (fail_on_pause)
            {
                for (const auto& t : state.m_task_list)
                {
                    if (t->m_control->paused && !t->m_control->user_paused)
                    {
                        if (state.m_upload_prefetch)
                            state.m_upload_prefetch->cancel_owner(t->m_control);
                        throw std::runtime_error{ "Task failed/paused: " + t->m_control->reason() };
                    }
                }
            }
            load_pipeline_poll(&state);
            while (!pool.empty())
            {
                if (!transfer_begin(&state, multi, std::move(pool.back()), session->primary_queue().get())) break;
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
            std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
        }
    }

    // 1. Journal tombstone retirement replay, compact_now(), and .progress-before-.record ordering.
    auto test_journal_retire_replay_and_compact() -> void
    {
        temp_scope_t scope{ "stage7_retire" };
        auto j = task_journal_t::create({ { "kind", "upload-folder" }, { "source:main", { { "size", 42 } } } });
        j->allocate("file:main", 1, [](std::size_t) { return std::vector<std::string>{ "id-main" }; },
                    { { "owner:file:main", "sa@proj" } }, "sa@proj", "file");
        j->allocate("content:ch1", 2, [](std::size_t) { return std::vector<std::string>{ "d1", "d2" }; },
                    { { "owner:content:ch1", "sa@proj" } }, "sa@proj", "data");
        j->record_create_intents({
            { "d1", "sp", "ns", "ds", "n1", true },
            { "d2", "sp", "ns", "ds", "n2", true },
            { "ch1", "sp", "ns", "ds", "n3", true },
            { "id-main", "sp", "ns", "ds", "n4", true }
        });
        j->confirm_blobs({ "d1", "d2", "ch1", "id-main" });
        j->compact_now();
        const auto bloated_size = std::filesystem::file_size(j->path() / "state");

        // Block progress write with a directory at <digest>.progress to prove .progress is written BEFORE .record.
        const auto prog_path = j->path() / (storage_digest("upload:fail") + ".progress");
        std::filesystem::create_directories(prog_path);
        {
            std::ofstream block{ prog_path / "blocker.txt" };
            block << "lock";
        }
        j->progress_coalesced("upload:fail", { { "ok", true } });
        j->retire_coalesced({
            .create_intents = { "d1", "d2", "ch1" },
            .confirmed_blobs = { "d1", "d2", "ch1" },
            .allocations = { "content:ch1" },
            .routing = { "d1", "d2", "ch1" },
            .fields = { "owner:content:ch1" }
        });
        bool threw{};
        try { j->flush(); }
        catch (const std::exception&) { threw = true; }
        check(threw, "Expected blocked .progress write to throw.");
        check(j->is_blob_confirmed("d1") && j->is_blob_confirmed("ch1"),
              "Failed .progress flush still retired in-memory journal entries!");
        std::filesystem::remove_all(prog_path);
        j->flush();
        check(!j->is_blob_confirmed("d1") && !j->is_blob_confirmed("ch1"),
              "Retirements did not commit after .progress succeeded.");

        // Reload from state + .record before compaction -> replay must apply "retire" tombstones.
        {
            const auto restored = task_journal_t::restore();
            check(restored.size() == 1, "Expected 1 restored journal.");
            const auto& r = restored.front();
            check(!r->is_blob_confirmed("d1") && !r->is_blob_confirmed("d2") && !r->is_blob_confirmed("ch1"),
                  "Replayed journal did not remove retired confirmed_blobs.");
            check(!r->create_intent("d1") && !r->create_intent("ch1"),
                  "Replayed journal did not remove retired create_intents.");
            check(!r->has_restored_create_intent("d1") && !r->has_restored_create_intent("ch1"),
                  "Replayed journal kept retired ids in m_restored_intents.");
            check(!r->field("owner:content:ch1"), "Replayed journal kept retired field.");
            check(r->is_blob_confirmed("id-main") && r->create_intent("id-main").has_value(),
                  "Replay accidentally removed main_id entries.");
            const auto d = r->data();
            check(!d.at("allocations").contains("content:ch1") &&
                  d.at("allocations").contains("file:main"),
                  "Replay allocations mismatch.");
            check(!d.at("routing").at("owners").contains("d1") &&
                  !d.at("routing").at("owners").contains("ch1") &&
                  d.at("routing").at("owners").at("id-main") == "sa@proj",
                  "Replay routing owners mismatch.");
        }

        j->compact_now();
        check(j->record_count_since_snapshot() == 0, "compact_now() left uncompacted records.");
        std::size_t rec_count{};
        for (const auto& e : std::filesystem::directory_iterator{ j->path() })
            if (e.path().extension() == ".record") ++rec_count;
        check(rec_count == 0, "compact_now() did not delete compacted .record files.");
        const auto compact_size = std::filesystem::file_size(j->path() / "state");
        check(compact_size < bloated_size,
              "Compacted state file did not shrink (" + std::to_string(compact_size) + " >= " +
              std::to_string(bloated_size) + ").");
        j->finish();
        std::puts("PASS: Journal tombstone retire replay, compact_now(), and .progress-before-.record verified.");
    }

    // 2. Live multi-chunk upload keeps state + session routing bounded and triggers early 100-chunk load.
    auto test_large_upload_bounded_state_and_early_chunk_load(const std::string& pem) -> void
    {
        // Part A: 10-chunk upload (18.75 MB) -> state & session routing must drop all chunk/content IDs.
        {
            test_hooks_reset_t reset_guard;
            temp_scope_t scope{ "stage7_bounded" };
            mock_drive_state_t store;
            seed_root(store);
            store.fail_root_patch.store(true);
            auto server = start_mock_drive(store);
            google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
            google_easy_t::set_api_host_for_test(server->base_url());

            const auto src_dir = scope.root / "src_big";
            std::filesystem::create_directories(src_dir);
            const std::string payload(10ULL * 1875000ULL, 'A');
            {
                std::ofstream os{ src_dir / "big.bin", std::ios::binary };
                os.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            }

            std::atomic_bool close{ false };
            auto acc = make_sa("big@proj-b.iam.gserviceaccount.com", pem);
            std::shared_ptr<blob_queue_t> gq, lq;
            auto session = make_fresh_session(scope.root / "queues", "sp-big", acc, close, gq, lq, true);
            load_state_t state{};
            state.m_session = session;
            state.m_settings.batch_request = true;
            state.m_settings.batch_size = 100;
            state.m_settings.content_zstd = content_zstd_available();
            begin_task(&state, session, "upload-folder", lgo::path_utf8(src_dir), "root-id");
            auto t = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
            pump_until(state, session, [&] { return t->m_control->paused.load(); }, std::chrono::seconds{ 30 }, false);
            check(t->m_end_progress == t->m_entity_arr.end(), "Part A did not finish entities before root gate.");
            t->m_journal->compact_now();

            const auto state_doc = nlohmann::json::parse(storage_read(t->m_journal->path() / "state"));
            check(state_doc.at("allocations").size() == 2,
                  "Expected only folder+file allocations in compacted state, got " +
                  std::to_string(state_doc.at("allocations").size()));
            check(!state_doc.contains("confirmed_blobs") || state_doc.at("confirmed_blobs").empty(),
                  "Retired confirmed_blobs remained in state.");
            check(!state_doc.contains("create_intents") || state_doc.at("create_intents").empty(),
                  "Retired create_intents remained in state.");
            const auto sess_routing = session->routing();
            check(sess_routing.at("owners").size() == 3,
                  "Session routing retained retired chunk/content IDs: " +
                  std::to_string(sess_routing.at("owners").size()));

            // Complete root publication & verify full download roundtrip.
            store.fail_root_patch.store(false);
            t->m_control->retry();
            pump_until(state, session, [&] { return t->m_result != task_result_t::active; }, std::chrono::seconds{ 20 });
            check(t->m_result == task_result_t::completed, "Part A upload did not complete.");

            google_easy_t req;
            std::string root = "root-id";
            const auto entries = list_folder_content(req, &root, session.get());
            check(entries.size() == 1, "Part A expected 1 root entry.");
            const auto dl_dir = scope.root / "dl_big";
            begin_task(&state, session, "download-folder", lgo::path_utf8(dl_dir), entries[0].at("id"));
            auto dl = std::static_pointer_cast<download_task_t>(state.m_task_list.back());
            pump_until(state, session, [&] { return dl->m_result != task_result_t::active; }, std::chrono::seconds{ 30 });
            check(dl->m_result == task_result_t::completed, "Part A download did not complete.");
            check(storage_read(dl_dir / "big.bin") == payload, "Part A roundtrip mismatch.");

            state.m_upload_prefetch->cancel_owner(t->m_control);
            state.m_task_list.clear();
            state.m_finished_tasks.clear();
            gq->stop();
            lq->stop();
            acc->stop();
            server->stop();
        }

        // Part B: 105-chunk file triggers upload_chunk_load_begin + Tier 2 retirement for [0..99] before cover completes!
        // Covers the scheduler that still finishes uploads older than pre-generated IDs.
        {
            test_hooks_reset_t reset_guard;
            temp_scope_t scope{ "stage7_early_load" };
            mock_drive_state_t store;
            seed_root(store);
            auto server = start_mock_drive(store);
            google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
            google_easy_t::set_api_host_for_test(server->base_url());

            std::atomic_bool close{ false };
            auto acc = make_sa("early@proj-e.iam.gserviceaccount.com", pem);
            std::shared_ptr<blob_queue_t> gq, lq;
            auto session = make_fresh_session(scope.root / "queues", "sp-early", acc, close, gq, lq, true);

            auto task = std::make_shared<upload_task_t>();
            task->m_session = session;
            task->m_journal = task_journal_t::create({ { "kind", "upload-file" }, { "path", "synthetic.bin" }, { "pos", "root-id" } });
            task->m_type = "upload";
            task->m_name = "synthetic.bin";
            task->m_write_mode = upload_write_mode_t::generated_post;
            task->m_pos.m_main_id = "root-id";
            task->m_size = 105ULL * content_size_max_base64 * 100ULL;

            auto folder = std::make_shared<upload_folder_t>();
            folder->m_task = task.get();
            folder->m_main_id = "root-id";

            auto file = std::make_shared<upload_file_t>();
            file->m_task = task.get();
            file->m_parent = folder.get();
            file->m_type = "file";
            file->m_name = "synthetic.bin";
            file->m_path_local = "synthetic.bin";
            file->m_main_id = "id-synth-file";
            file->m_next_id = "id-synth-file";
            file->m_size = task->m_size;
            // Cover 102 chunks (< m_size): [0..99] already transferred; [100..101] started so only group [0..99] is runnable.
            file->m_chunk_cover_progress = 102ULL * content_size_max_base64 * 100ULL;
            file->m_chunk_transfer_end_progress = 100;
            session->remember(file->m_main_id, session->address, "file");
            for (int i = 0; i < 102; ++i)
            {
                const std::string cid = "ch-" + std::to_string(i);
                session->remember(cid, session->address, "chunk");
                const std::string did = "d-" + std::to_string(i) + "-0";
                session->remember(did, session->address, "data");
                file->m_chunk_arr.push_back({
                    .m_file = file.get(),
                    .m_id = cid,
                    .m_content_id = { did },
                    .m_size = content_size_max_base64 * 100ULL,
                    .m_transfer_end = (i < 100),
                    .m_transfer_started = true
                });
            }
            task->m_entity_arr.push_back(file);
            task->m_begin_progress = task->m_entity_arr.begin();
            task->m_end_progress = task->m_entity_arr.begin();

            load_state_t state{};
            state.m_session = session;
            state.m_settings.batch_request = true;
            state.m_settings.batch_size = 100;
            state.m_upload_engine.reset();
            task->m_state = &state;
            state.m_task_list.push_back(task);
            task->m_self_i = state.m_task_list.begin();

            pump_until(state, session, [&]
            {
                return file->m_chunk_load_end_progress == 100 &&
                       file->m_chunk_arr[0].m_content_id.empty() &&
                       file->m_chunk_arr[99].m_content_id.empty();
            }, std::chrono::seconds{ 15 });

            check(file->m_chunk_load_end_progress == 100,
                  "Early 100-chunk load did not complete while cover < size.");
            check(file->m_chunk_cover_progress < file->m_size,
                  "Test expected chunk_cover_progress < file_size.");
            check(file->m_chunk_arr[0].m_content_id.empty() && file->m_chunk_arr[99].m_content_id.empty(),
                  "Early 100-chunk load did not clear chunk m_content_id vectors.");

            task->m_control->cancel();
            task->wait_allocations();
            task->m_journal->finish();
            state.m_task_list.clear();
            gq->stop();
            lq->stop();
            acc->stop();
            server->stop();
        }

        std::puts("PASS: Bounded state/routing and early 100-chunk metadata load verified.");
    }

    // 3. Startup GC on legacy Stage 6 bloated checkpoint shrinks state+.progress cleanly without re-uploading completed chunks.
    auto test_startup_gc_legacy_bloated_checkpoint_resume(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage7_startup_gc" };
        mock_drive_state_t store;
        seed_root(store);
        auto server = start_mock_drive(store);
        google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
        google_easy_t::set_api_host_for_test(server->base_url());

        const auto src_dir = scope.root / "src_legacy";
        std::filesystem::create_directories(src_dir);
        const std::string data_a = make_deterministic_bytes(60000, 0x11);
        const std::string data_b = make_deterministic_bytes(48000, 0x22);
        const std::uint64_t chunk_span = content_size_max_base64 * 100ULL;
        std::string data_c(5ULL * chunk_span + 4096ULL, '\0');
        for (std::size_t i{}; i < data_c.size(); ++i)
            data_c[i] = static_cast<char>((0x33u + (i >> 8) + i) & 0xFFu);

        auto write_file_bin = [](const std::filesystem::path& p, const std::string& s)
        {
            std::ofstream os{ p, std::ios::binary | std::ios::trunc };
            os.write(s.data(), static_cast<std::streamsize>(s.size()));
            check(bool(os), "Failed writing test file: " + lgo::path_utf8(p));
        };
        write_file_bin(src_dir / "a.bin", data_a);
        write_file_bin(src_dir / "b.bin", data_b);
        write_file_bin(src_dir / "c.bin", data_c);

        const auto q_dir = scope.root / "queues";
        std::uint64_t bloated_state_size{};
        std::filesystem::path journal_path;
        std::filesystem::path prog_a_path;
        std::filesystem::path prog_c_path;
        std::uint64_t expected_resumed_bytes = data_a.size() + data_b.size() + 5ULL * chunk_span;

        {
            std::atomic_bool close{ false };
            auto acc = make_sa("legacy@proj-l.iam.gserviceaccount.com", pem);
            std::shared_ptr<blob_queue_t> gq, lq;
            auto session = make_fresh_session(q_dir, "sp-leg", acc, close, gq, lq, true);

            // Manually build a realistic pre-Stage-7 bloated checkpoint where:
            // - a.bin & b.bin are 100% uploaded, linked & stored on Drive, but still have legacy bloat in state + .progress (no "finished" field).
            // - c.bin has chunks [0..2] transferred+loaded, chunks [3..4] transferred-only (not yet chunk-loaded!), chunk [5] pending.
            auto j = task_journal_t::create({
                { "kind", "upload-folder" },
                { "path", lgo::path_utf8(src_dir) },
                { "pos", "root-id" },
                { "account_path", lgo::path_utf8(q_dir) },
                { "account_email", session->address },
                { "account_namespace", session->storage_id },
                { "root_directory", lgo::path_utf8(q_dir / "roots") },
                { "root", "root-id" },
                { "routing", session->routing() },
                { "write_mode", "generated_post" },
                { "content_zstd", false }
            });
            journal_path = j->path();

            std::uint64_t seq{ 1000 };
            auto next_id = [&] { return "leg-id-" + std::to_string(++seq); };
            auto put_blob = [&](const std::string& id, const nlohmann::json& name, const nlohmann::json& desc)
            {
                std::lock_guard lk{ store.mu };
                store.files[id] = {
                    { "id", id },
                    { "name", name.dump() },
                    { "description", desc.is_string() ? desc.get<std::string>() : desc.dump() },
                    { "spaces", nlohmann::json::array({ "drive" }) },
                    { "trashed", false }
                };
            };
            auto seed_alloc_single = [&](const std::string& key, const std::string& id, const std::string& type)
            {
                j->allocate(key, 1, [&](std::size_t) { return std::vector<std::string>{ id }; },
                            { { "owner:" + key, session->address } }, session->address, type);
            };

            const std::string folder_id = next_id();
            std::vector<std::string> names{ "a.bin", "b.bin", "c.bin" };
            j->set("children:" + lgo::path_utf8(src_dir), names);
            seed_alloc_single("folder:" + lgo::path_utf8(src_dir), folder_id, "folder");

            auto seed_finished_file = [&](const std::string& fname, const std::string& body) -> void
            {
                const auto fpath = src_dir / fname;
                const auto fkey = lgo::path_utf8(fpath);
                const std::string fid = next_id();
                j->set("source:" + fkey, nlohmann::json{
                    { "size", body.size() },
                    { "mtime", std::filesystem::last_write_time(fpath).time_since_epoch().count() }
                });
                seed_alloc_single("file:" + fkey, fid, "file");

                const std::string cid = next_id();
                seed_alloc_single("chunk:" + fid + ":0", cid, "chunk");
                const std::size_t nparts = (body.size() + content_size_max_base64 - 1) / content_size_max_base64;
                std::vector<std::string> dids;
                for (std::size_t p = 0; p < nparts; ++p) dids.push_back(next_id());
                j->allocate("content:" + cid, dids.size(), [&](std::size_t) { return dids; },
                            { { "owner:content:" + cid, session->address } }, session->address, "data");
                for (std::size_t p = 0; p < nparts; ++p)
                {
                    const auto off = p * content_size_max_base64;
                    const auto len = (std::min)(content_size_max_base64, body.size() - off);
                    nlohmann::json nm = { { "parent", cid }, { "parent_account", session->address } };
                    const auto encoded = content_blob_encode(body.substr(off, len), false, nm);
                    put_blob(dids[p], nm, encoded);
                    j->record_create_intents({ { dids[p], session->storage_id, "s", "d", "o", true } });
                    j->confirm_blobs({ dids[p] });
                }
                put_blob(cid, { { "parent", fid }, { "parent_account", session->address }, { "account", session->address } }, nlohmann::json(dids));
                put_blob(fid, { { "name", fname }, { "size", body.size() }, { "parent", folder_id }, { "next", "null" },
                                { "parent_account", session->address }, { "next_account", "null" }, { "account", session->address } },
                         nlohmann::json::array({ cid }));
                j->record_create_intents({ { cid, session->storage_id, "s", "d", "o", true }, { fid, session->storage_id, "s", "d", "o", true } });
                j->confirm_blobs({ cid, fid });

                // Legacy Stage 6 .progress (no "finished" flag, full chunk+content_id arrays).
                j->progress("upload:" + fkey, nlohmann::json{
                    { "main_id", fid },
                    { "next_id", "null" },
                    { "chunk_cover_progress", body.size() },
                    { "file_load_begin_progress", 1 },
                    { "file_load_end_progress", 1 },
                    { "chunk_load_begin_progress", 1 },
                    { "chunk_load_end_progress", 1 },
                    { "chunk_transfer_end_progress", 1 },
                    { "load_end", true },
                    { "pages", nlohmann::json::array({ { { "id", fid }, { "next", "null" }, { "begin", 0 }, { "count", 1 }, { "complete", true } } }) },
                    { "chunks", nlohmann::json::array({ { { "id", cid }, { "content_id", dids }, { "size", body.size() }, { "transfer_end", true }, { "load_end", true }, { "link_end", true } } }) }
                });
            };

            seed_finished_file("a.bin", data_a);
            seed_finished_file("b.bin", data_b);

            // Partial c.bin: chunks [0..2] transferred+loaded; chunks [3..4] transferred-only; chunk [5] pending.
            const auto cpath = src_dir / "c.bin";
            const auto ckey = lgo::path_utf8(cpath);
            const std::string cfid = next_id();
            j->set("source:" + ckey, nlohmann::json{
                { "size", data_c.size() },
                { "mtime", std::filesystem::last_write_time(cpath).time_since_epoch().count() }
            });
            seed_alloc_single("file:" + ckey, cfid, "file");

            nlohmann::json c_chunks_json = nlohmann::json::array();
            for (std::size_t ci = 0; ci < 5; ++ci)
            {
                const auto c_off = ci * chunk_span;
                const std::string cid = next_id();
                seed_alloc_single("chunk:" + cfid + ":" + std::to_string(c_off), cid, "chunk");
                std::vector<std::string> dids;
                for (std::size_t p = 0; p < 100; ++p) dids.push_back(next_id());
                j->allocate("content:" + cid, 100, [&](std::size_t) { return dids; },
                            { { "owner:content:" + cid, session->address } }, session->address, "data");
                for (std::size_t p = 0; p < 100; ++p)
                {
                    const auto off = c_off + p * content_size_max_base64;
                    nlohmann::json nm = { { "parent", cid }, { "parent_account", session->address } };
                    const auto encoded = content_blob_encode(data_c.substr(off, content_size_max_base64), false, nm);
                    put_blob(dids[p], nm, encoded);
                    j->record_create_intents({ { dids[p], session->storage_id, "s", "d", "o", true } });
                    j->confirm_blobs({ dids[p] });
                }
                const bool loaded = (ci < 3);
                if (loaded)
                {
                    put_blob(cid, { { "parent", cfid }, { "parent_account", session->address }, { "account", session->address } }, nlohmann::json(dids));
                    j->record_create_intents({ { cid, session->storage_id, "s", "d", "o", true } });
                    j->confirm_blobs({ cid });
                }
                c_chunks_json.push_back({
                    { "id", cid }, { "content_id", dids }, { "size", chunk_span },
                    { "transfer_end", true }, { "load_end", loaded }, { "link_end", false }
                });
            }
            j->progress("upload:" + ckey, nlohmann::json{
                { "main_id", cfid },
                { "next_id", cfid },
                { "chunk_cover_progress", 5ULL * chunk_span },
                { "file_load_begin_progress", 0 },
                { "file_load_end_progress", 0 },
                { "chunk_load_begin_progress", 3 },
                { "chunk_load_end_progress", 3 },
                { "chunk_transfer_end_progress", 5 },
                { "load_end", false },
                { "pages", nlohmann::json::array() },
                { "chunks", c_chunks_json }
            });
            j->compact_now();

            bloated_state_size = std::filesystem::file_size(journal_path / "state");
            prog_a_path = journal_path / (storage_digest("upload:" + lgo::path_utf8(src_dir / "a.bin")) + ".progress");
            prog_c_path = journal_path / (storage_digest("upload:" + ckey) + ".progress");

            gq->stop();
            lq->stop();
            acc->stop();
        }

        // Restore in a fresh session and inspect Startup GC BEFORE transferring chunk 5!
        {
            std::atomic_bool close{ false };
            auto acc2 = make_sa("legacy@proj-l.iam.gserviceaccount.com", pem);
            std::shared_ptr<blob_queue_t> gq2, lq2;
            auto session2 = make_fresh_session(q_dir, "sp-leg", acc2, close, gq2, lq2, true);
            load_state_t state2{};
            state2.m_session = session2;
            state2.m_settings.batch_request = true;
            state2.m_settings.batch_size = 100;
            restore_tasks(&state2, [&](const nlohmann::json&) { return session2; });
            check(state2.m_task_list.size() == 1, "Failed to restore bloated legacy task.");
            auto t2 = std::static_pointer_cast<upload_task_t>(state2.m_task_list.front());
            t2->m_control->pause(true);

            // Wait for asynchronous preparation (folder_upload + upload_progress_ready + Startup GC) to finish.
            pump_until(state2, session2, [&] { return t2->m_progress >= expected_resumed_bytes && !t2->m_prepared.valid(); },
                       std::chrono::seconds{ 15 }, false);
            t2->m_journal->flush();

            const auto gc_state_size = std::filesystem::file_size(journal_path / "state");
            check(gc_state_size * 4 < bloated_state_size,
                  "Startup GC did not compact bloated state dramatically (" + std::to_string(gc_state_size) +
                  " vs bloated " + std::to_string(bloated_state_size) + ").");

            const auto prog_a = nlohmann::json::parse(storage_read(prog_a_path));
            check(prog_a.value("finished", false) && prog_a.at("chunks").empty(),
                  "Finished a.bin .progress did not shrink to compact format.");

            const auto prog_c = nlohmann::json::parse(storage_read(prog_c_path));
            check(!prog_c.value("finished", true), "Partial c.bin unexpectedly marked finished.");
            check(prog_c.at("chunks").size() >= 5, "Expected at least 5 chunks in c.bin progress.");
            for (std::size_t i = 0; i < 3; ++i)
                check(prog_c.at("chunks").at(i).at("content_id").empty(),
                      "Loaded chunk " + std::to_string(i) + " still kept content_id in .progress.");
            for (std::size_t i = 3; i < 5; ++i)
                check(prog_c.at("chunks").at(i).at("content_id").size() == 100,
                      "Transferred-only chunk " + std::to_string(i) + " lost content_id before chunk load!");

            // Finish c.bin (ONLY chunk [5] has 1 data content blob to upload!), then roundtrip download!
            t2->m_control->pause(false);
            pump_until(state2, session2, [&] { return t2->m_result != task_result_t::active; }, std::chrono::seconds{ 25 });
            check(t2->m_result == task_result_t::completed, "Resumed bloated checkpoint task did not complete.");
            check(store.content_create_calls.load() == 1,
                  "Expected ONLY 1 content blob upload for chunk 5 tail, got " +
                  std::to_string(store.content_create_calls.load()));
            check(store.root_patch_calls.load() == 1, "Expected 1 root publication.");

            google_easy_t req;
            std::string root = "root-id";
            const auto entries = list_folder_content(req, &root, session2.get());
            check(entries.size() == 1, "Expected 1 root folder after startup GC resume.");
            const auto dl_dir = scope.root / "dl_legacy";
            begin_task(&state2, session2, "download-folder", lgo::path_utf8(dl_dir), entries[0].at("id"));
            auto dl = std::static_pointer_cast<download_task_t>(state2.m_task_list.back());
            pump_until(state2, session2, [&] { return dl->m_result != task_result_t::active; }, std::chrono::seconds{ 30 });
            check(dl->m_result == task_result_t::completed,
                  "Startup GC roundtrip download failed: result=" +
                  std::to_string(static_cast<int>(dl->m_result)) +
                  " progress=" + std::to_string(dl->m_progress) + "/" + std::to_string(dl->m_size) +
                  " err=" + dl->m_error + " reason=" + dl->m_control->reason());
            check(storage_read(dl_dir / "a.bin") == data_a &&
                  storage_read(dl_dir / "b.bin") == data_b &&
                  storage_read(dl_dir / "c.bin") == data_c,
                  "Startup GC restored download content mismatch!");

            state2.m_upload_prefetch->cancel_owner(t2->m_control);
            state2.m_task_list.clear();
            state2.m_finished_tasks.clear();
            gq2->stop();
            lq2->stop();
            acc2->stop();
        }
        server->stop();
        std::puts("PASS: Startup GC shrunk legacy bloated checkpoint cleanly and completed exact roundtrip.");
    }
}

int main()
{
    try
    {
        wsa_guard_t wsa_guard;
        const auto pem = generate_rsa_pem();
        test_journal_retire_replay_and_compact();
        test_large_upload_bounded_state_and_early_chunk_load(pem);
        test_startup_gc_legacy_bloated_checkpoint_resume(pem);
        std::puts("ALL STAGE 7 JOURNAL GC TESTS PASSED.");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "STAGE 7 TEST FAILED: %s\n", error.what());
        return 1;
    }
}
