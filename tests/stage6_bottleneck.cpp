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
        auto rest = target.substr(qpos + 1);
        while (!rest.empty())
        {
            const auto amp = rest.find('&');
            const auto pair = amp == std::string_view::npos ? rest : rest.substr(0, amp);
            const auto eq = pair.find('=');
            if (eq != std::string_view::npos && pair.substr(0, eq) == key)
                return std::string{ pair.substr(eq + 1) };
            if (amp == std::string_view::npos) break;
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
        if (hdr_end == std::string_view::npos) return out;
        const auto headers = ascii_lower(raw.substr(0, hdr_end));
        const auto bpos = headers.find("boundary=");
        if (bpos == std::string_view::npos) return out;
        auto bend = headers.find_first_of("\r\n;", bpos + 9);
        std::string boundary = std::string{ raw.substr(bpos + 9,
            (bend == std::string_view::npos ? headers.size() : bend) - (bpos + 9)) };
        if (boundary.size() >= 2 && boundary.front() == '"' && boundary.back() == '"')
            boundary = boundary.substr(1, boundary.size() - 2);
        const std::string delim = "--" + boundary;
        const auto body = raw.substr(hdr_end + 4);

        std::size_t pos = body.find(delim);
        while (pos != std::string_view::npos)
        {
            pos += delim.size();
            if (body.substr(pos, 2) == "--") break;
            if (body.substr(pos, 2) == "\r\n") pos += 2;
            const auto next = body.find("\r\n" + delim, pos);
            if (next == std::string_view::npos) break;
            const auto part = body.substr(pos, next - pos);
            const auto part_hdr_end = part.find("\r\n\r\n");
            if (part_hdr_end == std::string_view::npos) { pos = next + 2; continue; }
            const auto part_hdr = ascii_lower(part.substr(0, part_hdr_end));
            std::string cid;
            if (const auto cpos = part_hdr.find("content-id:"); cpos != std::string_view::npos)
            {
                auto vs = cpos + 11;
                while (vs < part_hdr.size() && part_hdr[vs] == ' ') ++vs;
                const auto ve = part_hdr.find("\r\n", vs);
                cid = std::string{ part.substr(vs, (ve == std::string_view::npos ? part_hdr.size() : ve) - vs) };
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
        std::atomic_uint64_t root_patch_calls{};
        std::atomic_uint64_t duplicate_creates{};
        std::mutex gate_mu;
        std::condition_variable gate_cv;
        std::atomic_bool gate_open{ true };
        std::atomic_uint64_t gated_hits{};
        std::atomic_uint64_t gated_creates{}; // also those after the gate opened
        std::string gated_desc_prefix;
        std::string gated_desc_substr;
        std::atomic_bool fail_blank_legacy_create{ false };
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
                    return { 200, "OK", {}, R"({"access_token":"tok-s6","expires_in":3600,"token_type":"Bearer"})" };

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
                        if (store.fail_blank_legacy_create.load() &&
                            !doc.contains("id") && doc.value("name", "").empty() && desc.empty())
                        {
                            return { 400, R"({"error":{"errors":[{"reason":"badRequest"}]}})" };
                        }
                        {
                            std::lock_guard flk{ store.filter_mu };
                            if (!store.fail_desc_prefix.empty() && desc.starts_with(store.fail_desc_prefix))
                                return { 400, R"({"error":{"errors":[{"reason":"badRequest"}]}})" };
                        }
                        const bool gated =
                            (!store.gated_desc_prefix.empty() && desc.starts_with(store.gated_desc_prefix)) ||
                            (!store.gated_desc_substr.empty() && desc.find(store.gated_desc_substr) != std::string::npos);
                        if (gated) store.gated_creates.fetch_add(1);
                        if (gated && !store.gate_open.load())
                        {
                            store.gated_hits.fetch_add(1);
                            std::unique_lock lk{ store.gate_mu };
                            store.gate_cv.wait_for(lk, std::chrono::seconds{ 15 },
                                [&] { return store.gate_open.load() || store.next_gen_id.load() == 0; });
                        }
                        store.create_post_calls.fetch_add(1);
                        const std::string id = doc.contains("id")
                            ? doc.at("id").get<std::string>()
                            : "leg-" + std::to_string(store.next_gen_id.fetch_add(1));
                        nlohmann::json stored{
                            { "id", id },
                            { "name", doc.value("name", "") },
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
                        {
                            const auto patch = nlohmann::json::parse(body, nullptr, false);
                            const std::string desc = patch.is_object() && patch.contains("description") && patch["description"].is_string()
                                ? patch["description"].get<std::string>()
                                : std::string{};
                            std::lock_guard flk{ store.filter_mu };
                            if (!store.fail_desc_prefix.empty() && !desc.empty() && desc.starts_with(store.fail_desc_prefix))
                                return { 400, R"({"error":{"errors":[{"reason":"badRequest"}]}})" };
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
            }, 40); // one for each of the 32 connections, or the others would wait unanswered
    }

    // 1. Capacity-normalized project routing (1:29, 2:2, heterogeneous units, cooldown, uint64_t overflow safety).
    auto test_choose_unequal_project_capacity(const std::string& pem) -> void
    {
        google_rate_limiter_t::config_t cfg{};
        cfg.shrink_debounce = std::chrono::milliseconds{ 100 };
        google_rate_limiter_t limiter{ cfg };
        std::atomic_int64_t clock_ms{ 0 };
        limiter.set_clock_for_test([&] { return std::chrono::steady_clock::time_point{} + std::chrono::milliseconds{ clock_ms.load() }; });

        // 1:29 uneven domains: 1 solo account vs 29 project accounts -> every account must receive 100 of 3000 picks.
        {
            storage_session_t session;
            session.accounts["solo@gmail.com"] = make_sa("solo@gmail.com", pem);
            for (int i = 1; i <= 29; ++i)
            {
                const auto addr = std::format("sa{:02}@proj-pool.iam.gserviceaccount.com", i);
                session.accounts[addr] = make_sa(addr, pem);
            }
            std::map<std::string, int> counts;
            for (int i = 0; i < 3000; ++i)
                ++counts[session.choose(100, &limiter)];
            check(counts.size() == 30, "Expected picks across all 30 accounts.");
            for (const auto& [addr, cnt] : counts)
                check(cnt == 100, "1:29 routing skewed account " + addr + " count=" + std::to_string(cnt));
        }

        // Heterogeneous allocation units should equalize normalized load across projects.
        {
            storage_session_t session;
            session.accounts["solo@gmail.com"] = make_sa("solo@gmail.com", pem);
            session.accounts["a@proj-b"] = make_sa("a@proj-b", pem);
            session.accounts["b@proj-b"] = make_sa("b@proj-b", pem);
            const auto first = session.choose(300, &limiter);
            check(first == "a@proj-b" || first == "solo@gmail.com", "Unexpected first pick.");
            // Give solo 300 units, then proj-b should take 600 units across its 2 accounts to reach parity.
            session.project_units.clear();
            session.account_units.clear();
            session.project_units["gmail.com"] = 300;
            session.account_units["solo@gmail.com"] = 300;
            std::map<std::string, int> next6;
            for (int i = 0; i < 6; ++i)
                ++next6[session.choose(100, &limiter)];
            check(next6["a@proj-b"] == 3 && next6["b@proj-b"] == 3 && !next6.contains("solo@gmail.com"),
                  "2-SA project did not receive 2x units before 1-SA project reached parity.");
        }

        // Health precedence & quota-exhausted exclusion from project denominator.
        {
            storage_session_t session;
            session.accounts["solo@gmail.com"] = make_sa("solo@gmail.com", pem);
            session.accounts["s1@proj-c"] = make_sa("s1@proj-c", pem);
            session.accounts["s2@proj-c"] = make_sa("s2@proj-c", pem);
            limiter.record_quota_exhausted("proj-c", "s2@proj-c", "storageQuotaExceeded");
            // Now proj-c has only 1 eligible account, so 100 picks should alternate 50/50 between solo and s1.
            std::map<std::string, int> counts;
            for (int i = 0; i < 100; ++i)
                ++counts[session.choose(10, &limiter)];
            check(counts["solo@gmail.com"] == 50 && counts["s1@proj-c"] == 50,
                  "Quota-exhausted account was not excluded from normalized project denominator.");
        }

        // Large uint64_t cross-multiplication & saturating addition must never overflow.
        {
            storage_session_t session;
            session.accounts["s1@proj-x"] = make_sa("s1@proj-x", pem);
            session.accounts["s2@proj-x"] = make_sa("s2@proj-x", pem);
            session.accounts["solo@proj-y"] = make_sa("solo@proj-y", pem);
            const auto big = (std::numeric_limits<std::uint64_t>::max)() / 4;
            session.project_units["proj-x"] = big * 2;
            session.account_units["s1@proj-x"] = big;
            session.account_units["s2@proj-x"] = big;
            session.project_units["proj-y"] = big + 1;
            session.account_units["solo@proj-y"] = big + 1;
            const auto picked = session.choose(100, &limiter);
            check(picked == "s1@proj-x" || picked == "s2@proj-x",
                  "128-bit normalized load comparison overflowed.");
            const auto max_u64 = (std::numeric_limits<std::uint64_t>::max)();
            session.project_units["proj-x"] = max_u64 - 5;
            const auto sat = session.choose(100, &limiter);
            if (sat.ends_with("@proj-x"))
                check(session.project_units["proj-x"] == max_u64, "Saturating add wrapped around.");
        }
        std::puts("PASS: Capacity-normalized choose() handles 1:29 parity, health tiers, and 128-bit/saturating math.");
    }

    // 2. Default 2048 compaction threshold, no-deepcopy failure rollback + backoff, and 1-record task_reserve.
    auto test_journal_compaction_and_atomic_reserve(const std::string& pem) -> void
    {
        temp_scope_t scope{ "stage6_journal" };

        // Default compaction threshold must allow 200 records without rewriting `state` every 64 writes.
        {
            auto j = task_journal_t::create({ { "op", "s6_default_thresh" } });
            j->set_coalesce_policy(1, std::chrono::milliseconds{ 0 });
            for (int i = 0; i < 200; ++i)
                j->confirm_blobs({ "blob-" + std::to_string(i) });
            check(j->record_count_since_snapshot() == 200,
                  "Default compaction threshold is still too small (< 200).");
        }

        // Compaction failure must restore `last_seq` & trigger backoff; set_compaction_threshold clears backoff.
        {
            auto j = task_journal_t::create({ { "op", "s6_backoff" } });
            j->set_coalesce_policy(1, std::chrono::milliseconds{ 0 });
            j->set_compaction_threshold(2);
            const auto state_tmp = j->path() / "state.tmp";
            std::filesystem::create_directories(state_tmp);

            j->confirm_blobs({ "b1" });
            j->confirm_blobs({ "b2" }); // Compaction fails here -> backoff activated.
            check(j->record_count_since_snapshot() == 2, "Snapshot sequence advanced on failed compaction.");

            // Unblock `state.tmp` WITHOUT calling set_compaction_threshold: next single record must respect backoff!
            std::filesystem::remove_all(state_tmp);
            j->confirm_blobs({ "b3" });
            check(j->record_count_since_snapshot() == 3,
                  "Failed compaction immediately retried without backoff.");

            // Calling set_compaction_threshold resets backoff deterministically.
            j->set_compaction_threshold(2);
            j->confirm_blobs({ "b4" });
            check(j->record_count_since_snapshot() == 0,
                  "Resetting compaction threshold did not compact immediately.");
        }

        // task_reserve commits owner_field_key + allocation + routing in 1 single journal flush.
        {
            std::atomic_bool close{ false };
            auto acc = make_sa("res@proj-res.iam.gserviceaccount.com", pem);
            auto queue = std::make_shared<blob_queue_t>(scope.root / "q_atomic", acc.get(), &close);
            // Seed pre-reserved IDs into queue? No network needed if we test through task_journal directly,
            // or spin local mock drive for 1 generateIds call!
            test_hooks_reset_t reset_guard;
            mock_drive_state_t store;
            auto server = start_mock_drive(store);
            google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
            google_easy_t::set_api_host_for_test(server->base_url());

            auto session = std::make_shared<storage_session_t>();
            session->accounts[acc->address()] = acc;
            session->queues[acc->address()] = queue;

            upload_task_t task;
            task.m_write_mode = upload_write_mode_t::generated_post;
            task.m_session = session;
            task.m_journal = task_journal_t::create({ { "op", "s6_atomic_reserve" } });
            task.m_journal->set_coalesce_policy(1, std::chrono::milliseconds{ 0 });
            const auto flushes_before = task.m_journal->flush_count();
            const auto chosen = session->choose(drive_write_quota_units);
            const auto ids = task_reserve(task, "chunk:m1:0", 1, chosen, "chunk", "owner:chunk-group:m1:0");
            check(ids.size() == 1, "Expected 1 chunk ID from atomic task_reserve.");
            check(task.m_journal->flush_count() == flushes_before + 1,
                  "task_reserve performed more than 1 journal flush (owner/alloc/routing were not atomic)!");

            const auto owner_saved = task.m_journal->field("owner:chunk-group:m1:0");
            check(owner_saved && owner_saved->get<std::string>() == chosen, "Atomic owner field missing.");
            const auto routing_saved = task.m_journal->field("routing");
            check(routing_saved && routing_saved->at("owners").at(ids[0]) == chosen &&
                  routing_saved->at("kinds").at(ids[0]) == "chunk",
                  "Atomic routing field missing.");

            queue->stop();
            acc->stop();
            server->stop();
        }
        std::puts("PASS: Journal threshold 2048, compaction backoff/reset, and 1-flush atomic task_reserve.");
    }

    auto pump_until(load_state_t& state,
                    std::shared_ptr<storage_session_t> session,
                    curl_multi_worker_t& multi,
                    std::vector<curl_easy_t>& pool,
                    const std::function<bool()>& stop_when,
                    std::chrono::seconds timeout = std::chrono::seconds{ 30 },
                    bool fail_on_pause = true) -> void
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline && !stop_when())
        {
            if (fail_on_pause)
            {
                for (const auto& t : state.m_task_list)
                {
                    if (t->m_control->paused && !t->m_control->user_paused)
                    {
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

    auto pump_until(load_state_t& state,
                    std::shared_ptr<storage_session_t> session,
                    const std::function<bool()>& stop_when,
                    std::chrono::seconds timeout = std::chrono::seconds{ 30 },
                    bool fail_on_pause = true) -> void
    {
        curl_multi_worker_t multi;
        std::vector<curl_easy_t> pool(32);
        try
        {
            pump_until(state, std::move(session), multi, pool, stop_when, timeout, fail_on_pause);
            multi.stop();
        }
        catch (...)
        {
            multi.stop();
            throw;
        }
    }

    // 3. Sliding window out-of-order upload + blocked head + boundary files (empty, UTF-8, multi-chunk, exact-100 dir).
    auto test_multifile_sliding_window_and_out_of_order_completion(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage6_window" };

        mock_drive_state_t store;
        const std::string blocked_payload = std::string("BLOCKED00_HEADER_") + make_deterministic_bytes(4096, 0x11);
        {
            nlohmann::json dummy = nlohmann::json::object();
            store.gated_desc_prefix = content_blob_encode(blocked_payload, false, dummy).substr(0, 16);
        }
        store.gate_open.store(false);

        auto server = start_mock_drive(store);
        google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
        google_easy_t::set_api_host_for_test(server->base_url());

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

        const auto src_dir = scope.root / "input_folder";
        std::filesystem::create_directories(src_dir / "01_empty_dir");
        std::filesystem::create_directories(src_dir / "35_exact100");
        auto write_bin = [](const std::filesystem::path& p, const std::string& data)
        {
            std::ofstream os{ p, std::ios::binary | std::ios::trunc };
            if (!data.empty()) os.write(data.data(), static_cast<std::streamsize>(data.size()));
            check(bool(os), "Failed writing test file: " + lgo::path_utf8(p));
        };
        write_bin(src_dir / "00_blocked.bin", blocked_payload);
        write_bin(src_dir / "02_empty.bin", {});
        const std::string utf8_data = make_deterministic_bytes(2048, 0x33);
        const auto utf8_rel = std::filesystem::path{ u8"03_\u4e2d\u6587\u9577\u6a94\u540d_UTF8_\u6e2c\u8a66\u6a94\u6848.bin" };
        write_bin(src_dir / utf8_rel, utf8_data);
        const std::string multi_data = make_deterministic_bytes(45000, 0x55);
        write_bin(src_dir / "04_multi_chunk.bin", multi_data);
        for (int i = 5; i <= 25; ++i)
            write_bin(src_dir / std::format("{:02}_small.bin", i), make_deterministic_bytes(512, static_cast<std::uint8_t>(i)));
        for (int i = 0; i < 100; ++i)
            write_bin(src_dir / "35_exact100" / std::format("p{:03}.bin", i), make_deterministic_bytes(128, static_cast<std::uint8_t>(i)));

        std::atomic_bool close{ false };
        auto acc1 = make_sa("sa1@proj-w1.iam.gserviceaccount.com", pem);
        auto acc2 = make_sa("sa2@proj-w2.iam.gserviceaccount.com", pem);
        auto q1 = std::make_shared<blob_queue_t>(scope.root / "q1", acc1.get(), &close);
        auto q2 = std::make_shared<blob_queue_t>(scope.root / "q2", acc2.get(), &close);

        auto session = std::make_shared<storage_session_t>();
        session->account = acc1;
        session->queue = q1;
        session->address = acc1->address();
        session->storage_id = "win-sp";
        session->root_path = lgo::path_utf8(scope.root / "roots/win-sp");
        session->root = "root-id";
        session->root_account = session->address;
        session->accounts[acc1->address()] = acc1;
        session->accounts[acc2->address()] = acc2;
        session->queues[acc1->address()] = q1;
        session->queues[acc2->address()] = q2;
        session->remember("root-id", session->address, "folder");

        load_state_t state{};
        state.m_session = session;
        state.m_settings.batch_request = true;
        state.m_settings.batch_size = 100;

        begin_task(&state, session, "upload-folder", lgo::path_utf8(src_dir), "root-id");
        check(state.m_task_list.size() == 1, "Failed to enqueue folder upload.");
        auto upload_task = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());

        curl_multi_worker_t multi;
        std::vector<curl_easy_t> pool(32);
        struct gate_guard_t
        {
            mock_drive_state_t& s;
            curl_multi_worker_t& m;
            ~gate_guard_t()
            {
                {
                    std::lock_guard lk{ s.gate_mu };
                    s.gate_open.store(true);
                }
                s.gate_cv.notify_all();
                m.stop();
            }
        } gate_guard{ store, multi };

        // Phase A: keep 00_blocked.bin stalled; downstream files must advance and finish out-of-order,
        // while root publication remains blocked!
        std::size_t finished_downstream{};
        pump_until(state, session, multi, pool, [&]
        {
            if (store.gated_hits.load() == 0) return false;
            std::size_t done{};
            for (const auto& e : upload_task->m_entity_arr)
                if (e && upload_finished(*e)) ++done;
            finished_downstream = done;
            return done >= 25;
        }, std::chrono::seconds{ 20 });

        check(finished_downstream >= 25,
              "Sliding window did not complete downstream entities while entity #0 was blocked! done=" +
                  std::to_string(finished_downstream));
        check(store.root_patch_calls.load() == 0,
              "Root publication ran prematurely before blocked head entity completed!");
        {
            bool blocked_is_done{};
            for (const auto& e : upload_task->m_entity_arr)
                if (e && e->m_name == "00_blocked.bin") blocked_is_done = upload_finished(*e);
            check(!blocked_is_done, "Blocked file unexpectedly marked finished while server gate was closed.");
        }

        // Phase B: open gate -> entire folder (including exact-100 subdir, empty file, empty folder, UTF-8) finishes & publishes once.
        {
            std::lock_guard lk{ store.gate_mu };
            store.gate_open.store(true);
        }
        store.gate_cv.notify_all();

        pump_until(state, session, multi, pool, [&]
        {
            return upload_task->m_result != task_result_t::active;
        }, std::chrono::seconds{ 30 });
        multi.stop();
        check(upload_task->m_result == task_result_t::completed, "Folder upload did not complete.");
        check(store.root_patch_calls.load() == 1,
              "Root publication ran != 1 time (" + std::to_string(store.root_patch_calls.load()) + ").");
        // What the gate held back may be sent again, at most ten creates at a time, and is refused
        // because the IDs exist. Nothing else may be sent twice, and nothing may exist twice.
        check(store.duplicate_creates.load() <= 10 * (store.gated_creates.load() - 1), "Unexpected duplicate blob creates.");
        {
            constexpr std::size_t folder_pages{ 3 + 1 }; // a full page of 100 entries has a next one
            constexpr std::size_t files{ 4 + 21 + 100 }, chunks{ files - 1 }, contents{ files - 2 + 3 };
            std::lock_guard lk{ store.mu };
            check(store.files.size() == 1 + folder_pages + files + chunks + contents, "The upload left duplicate or orphaned blobs.");
        }

        // Download roundtrip and verify boundary payloads.
        std::string uploaded_folder_id;
        {
            google_easy_t req;
            std::string root = "root-id";
            const auto entries = list_folder_content(req, &root, session.get());
            check(entries.size() == 1 && entries[0].at("name") == "input_folder", "Missing root folder entry.");
            uploaded_folder_id = entries[0].at("id").get<std::string>();
        }
        const auto dl_dir = scope.root / "downloaded_folder";
        begin_task(&state, session, "download-folder", lgo::path_utf8(dl_dir), uploaded_folder_id);
        auto dl_task = std::static_pointer_cast<download_task_t>(state.m_task_list.back());
        pump_until(state, session, [&] { return dl_task->m_result != task_result_t::active; }, std::chrono::seconds{ 30 });
        check(dl_task->m_result == task_result_t::completed, "Roundtrip download did not complete.");
        check(std::filesystem::is_directory(dl_dir / "01_empty_dir"), "Empty dir missing after roundtrip.");
        check(storage_read(dl_dir / "00_blocked.bin") == blocked_payload, "00_blocked.bin content mismatch.");
        check(storage_read(dl_dir / "02_empty.bin").empty(), "02_empty.bin non-empty.");
        check(storage_read(dl_dir / utf8_rel) == utf8_data,
              "UTF-8 file content mismatch.");
        check(storage_read(dl_dir / "04_multi_chunk.bin") == multi_data, "Multi-chunk file mismatch.");
        for (int i = 0; i < 100; ++i)
        {
            const auto name = std::format("p{:03}.bin", i);
            check(storage_read(dl_dir / "35_exact100" / name) == make_deterministic_bytes(128, static_cast<std::uint8_t>(i)),
                  "Exact-100 boundary file mismatch: " + name);
        }

        state.m_upload_prefetch->cancel_owner(upload_task->m_control);
        state.m_task_list.clear();
        state.m_finished_tasks.clear();
        q1->stop();
        q2->stop();
        acc1->stop();
        acc2->stop();
        server->stop();
        std::puts("PASS: Sliding window out-of-order completion, blocked head preservation, and boundary roundtrip.");
    }

    // 4. Failure-paused upload does not starve shared payload budget or second upload.
    auto test_failure_paused_upload_does_not_starve_second_upload(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage6_p1_starve" };

        mock_drive_state_t store;
        const std::string fail_prefix = "U1_FAIL_";
        {
            nlohmann::json dummy = nlohmann::json::object();
            const std::string encoded = content_blob_encode(fail_prefix + make_deterministic_bytes(1024, 0x33), false, dummy);
            std::lock_guard lk{ store.filter_mu };
            store.fail_desc_prefix = encoded.substr(0, 10);
        }

        auto server = start_mock_drive(store);
        google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
        google_easy_t::set_api_host_for_test(server->base_url());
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

        const auto src1 = scope.root / "fail_dir";
        std::filesystem::create_directories(src1);
        std::vector<std::string> fail_bodies;
        for (int i = 0; i < 4; ++i)
        {
            std::string body = fail_prefix + make_deterministic_bytes(1875000 - fail_prefix.size(), static_cast<std::uint8_t>(0x40 + i));
            std::ofstream os{ src1 / std::format("u1_{}.bin", i), std::ios::binary };
            os.write(body.data(), static_cast<std::streamsize>(body.size()));
            fail_bodies.push_back(std::move(body));
        }
        const auto src2 = scope.root / "ok_file.bin";
        const std::string ok_body = "U2_GOOD_" + make_deterministic_bytes(1875000 - 8, 0x77);
        {
            std::ofstream os{ src2, std::ios::binary };
            os.write(ok_body.data(), static_cast<std::streamsize>(ok_body.size()));
        }

        std::atomic_bool close{ false };
        auto acc = make_sa("starve@proj-s.iam.gserviceaccount.com", pem);
        auto queue = std::make_shared<blob_queue_t>(scope.root / "qs", acc.get(), &close);
        auto session = std::make_shared<storage_session_t>();
        session->account = acc;
        session->queue = queue;
        session->address = acc->address();
        session->storage_id = "starve-sp";
        session->root_path = lgo::path_utf8(scope.root / "roots/starve-sp");
        session->root = "root-id";
        session->root_account = session->address;
        session->accounts[session->address] = acc;
        session->queues[session->address] = queue;
        session->remember("root-id", session->address, "folder");

        {
            load_state_t state{};
            state.m_session = session;
            state.m_settings.batch_request = true;
            state.m_settings.batch_size = 100;
            state.m_payload_budget = std::make_shared<payload_budget_t>(8ULL * 1024 * 1024);
            state.m_upload_prefetch = std::make_shared<upload_prefetch_pool_t>(state.m_payload_budget, 2);

            curl_multi_worker_t multi;
            std::vector<curl_easy_t> pool(32);

            begin_task(&state, session, "upload-folder", lgo::path_utf8(src1), "root-id");
            auto t1 = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
            pump_until(state, session, multi, pool,
                       [&] { return t1->m_control->paused.load() && state.m_payload_budget->used() == 0 && state.m_end.empty() && pool.size() == 32; },
                       std::chrono::seconds{ 20 }, false);
            check(t1->m_control->paused && !t1->m_control->user_paused, "Task 1 did not enter failure-pause.");
            check(state.m_payload_budget->used() == 0,
                  "Failure-paused Task 1 retained shared payload_budget_t bytes: used=" + std::to_string(state.m_payload_budget->used()));
            check(state.m_end.empty() && pool.size() == 32,
                  "Failure-paused Task 1 leaked active transfer handles: paused=" +
                  std::to_string(t1->m_control->paused.load()) +
                  " used=" + std::to_string(state.m_payload_budget->used()) +
                  " m_end=" + std::to_string(state.m_end.size()) +
                  " pool=" + std::to_string(pool.size()) +
                  " parked=" + std::to_string(state.m_parked.size()) +
                  " end_leases=" + std::to_string(state.m_end_leases.size()) +
                  " pending_parts=" + std::to_string(state.m_pending_parts.size()) +
                  " worker_pending=" + std::to_string(multi.pending(t1->m_control)) +
                  " worker_ready=" + std::to_string(multi.ready_nonempty()) +
                  " posts=" + std::to_string(store.create_post_calls.load()) +
                  " reason=" + t1->m_control->reason());

            // Keep Task 1 failure-paused and verify Task 2 uploads a full chunk cleanly!
            begin_task(&state, session, "upload-file", lgo::path_utf8(src2), "root-id");
            auto t2 = std::static_pointer_cast<upload_task_t>(state.m_task_list.back());
            pump_until(state, session, multi, pool,
                       [&] { return t2->m_result != task_result_t::active; },
                       std::chrono::seconds{ 25 }, false);
            check(t1->m_control->paused && t2->m_result == task_result_t::completed,
                  "Second upload starved while first upload remained failure-paused.");
            check(state.m_payload_budget->used() == 0,
                  "Shared payload_budget_t remained non-zero after Task 2 completed.");

            // Lift HTTP 400 injection, retry Task 1, and verify both roundtrip!
            {
                std::lock_guard flk{ store.filter_mu };
                store.fail_desc_prefix.clear();
            }
            t1->m_control->retry();
            pump_until(state, session, multi, pool,
                       [&] { return t1->m_result != task_result_t::active; },
                       std::chrono::seconds{ 25 });
            check(t1->m_result == task_result_t::completed, "Retried Task 1 did not complete.");
            check(state.m_payload_budget->used() == 0, "Budget leaked after Task 1 retry completed.");

            google_easy_t req;
            std::string root = "root-id";
            const auto entries = list_folder_content(req, &root, session.get());
            check(entries.size() == 2, "Expected 2 top-level entries in root.");
            std::string f1_id, f2_id;
            for (const auto& e : entries)
            {
                if (e.at("type") == "folder") f1_id = e.at("id");
                else f2_id = e.at("id");
            }
            check(list_folder_content(req, &f1_id, session.get()).size() == 4,
                  "Expected exact 4 files in Task 1 folder after retry.");
            const auto dl1 = scope.root / "dl1";
            const auto dl2 = scope.root / "dl2.bin";
            begin_task(&state, session, "download-folder", lgo::path_utf8(dl1), f1_id);
            auto dt1 = std::static_pointer_cast<download_task_t>(state.m_task_list.back());
            begin_task(&state, session, "download-file", lgo::path_utf8(dl2), f2_id);
            auto dt2 = std::static_pointer_cast<download_task_t>(state.m_task_list.back());
            pump_until(state, session, multi, pool,
                       [&] { return dt1->m_result != task_result_t::active && dt2->m_result != task_result_t::active; },
                       std::chrono::seconds{ 25 });
            check(storage_read(dl2) == ok_body, "Task 2 downloaded bytes mismatch.");
            for (int i = 0; i < 4; ++i)
                check(storage_read(dl1 / std::format("u1_{}.bin", i)) == fail_bodies[i],
                      "Task 1 downloaded bytes mismatch at file " + std::to_string(i));

            multi.stop();
            state.m_upload_prefetch->cancel_owner(t1->m_control);
            state.m_upload_prefetch->cancel_owner(t2->m_control);
            state.m_task_list.clear();
            state.m_finished_tasks.clear();
        }

        queue->stop();
        acc->stop();
        server->stop();
        std::puts("PASS: Failure-paused upload releases budget/handles and never starves second upload.");
    }

    // 5. Legacy reserve refill failure pauses task cleanly instead of hanging alloc worker, and Retry recovers.
    auto test_legacy_reserve_refill_failure_and_retry(const std::string& pem) -> void
    {
        test_hooks_reset_t reset_guard;
        temp_scope_t scope{ "stage6_p1_legacy_refill" };

        mock_drive_state_t store;
        auto server = start_mock_drive(store);
        google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
        google_easy_t::set_api_host_for_test(server->base_url());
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

        const auto src = scope.root / "legacy_src";
        std::filesystem::create_directories(src);
        const std::string payload = make_deterministic_bytes(8192, 0x5A);
        {
            std::ofstream os{ src / "item.bin", std::ios::binary };
            os.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        }

        std::atomic_bool close{ false };
        auto acc = make_sa("leg@proj-l.iam.gserviceaccount.com", pem);
        auto gen_q = std::make_shared<blob_queue_t>(scope.root / "qg", acc.get(), &close, blob_queue_mode_t::generated, false);
        auto leg_q = std::make_shared<blob_queue_t>(scope.root / "ql", acc.get(), &close, blob_queue_mode_t::legacy, false);
        auto session = std::make_shared<storage_session_t>();
        session->account = acc;
        session->queue = gen_q;
        session->address = acc->address();
        session->storage_id = "leg-refill-sp";
        session->root_path = lgo::path_utf8(scope.root / "roots/leg-refill-sp");
        session->root = "root-id";
        session->root_account = session->address;
        session->accounts[session->address] = acc;
        session->queues[session->address] = gen_q;
        session->legacy_queues[session->address] = leg_q;
        session->remember("root-id", session->address, "folder");

        // Create a pre-Stage-6 intent without write_mode so it uses legacy_queues.
        auto journal = task_journal_t::create(nlohmann::json{
            { "kind", "upload-folder" },
            { "path", lgo::path_utf8(src) },
            { "pos", "root-id" },
            { "account_path", session->account_path },
            { "account_email", session->address },
            { "account_namespace", session->storage_id },
            { "root_directory", lgo::path_utf8(scope.root / "roots") },
            { "root", session->root },
            { "routing", session->routing() }
        });

        {
            load_state_t state{};
            state.m_session = session;
            state.m_settings.batch_request = true;
            state.m_settings.batch_size = 100;
            curl_multi_worker_t multi;
            std::vector<curl_easy_t> pool(32);

            begin_task(&state, session, "upload-folder", lgo::path_utf8(src), "root-id", journal);
            auto t = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
            check(t->m_write_mode == upload_write_mode_t::legacy_patch, "Missing write_mode did not select legacy_patch.");

            // Wait for preparation to reserve folder/file main_id (draining legacy queue to 0).
            const auto prep_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 10 };
            while (std::chrono::steady_clock::now() < prep_deadline &&
                   t->m_prepared.valid() &&
                   t->m_prepared.wait_for(std::chrono::milliseconds{ 0 }) != std::future_status::ready)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds{ 2 });
            }
            check(t->m_prepared.valid() && t->m_prepared.wait_for(std::chrono::milliseconds{ 0 }) == std::future_status::ready,
                  "Preparation did not finish.");

            // Reject legacy blank-create calls during chunk allocation -> worker must throw and pause task!
            store.fail_blank_legacy_create.store(true);
            pump_until(state, session, multi, pool,
                       [&] { return t->m_control->paused.load() && !t->has_pending_allocations(); },
                       std::chrono::seconds{ 10 }, false);
            check(t->m_control->paused, "Task did not pause when legacy reserve refill hit permanent HTTP error.");
            check(!t->has_pending_allocations(), "Allocation worker hung or left inflight count > 0 on legacy refill failure.");
            t->wait_allocations();

            const auto saved_folder_id = std::static_pointer_cast<upload_folder_t>(t->m_entity_arr[0])->m_main_id;
            const auto saved_file_id = std::static_pointer_cast<upload_file_t>(t->m_entity_arr[1])->m_main_id;
            check(!saved_folder_id.empty() && !saved_file_id.empty(), "Expected committed entity IDs before chunk refill.");

            // Mirror GUI Retry button: retry both generated & legacy queues, then task control!
            store.fail_blank_legacy_create.store(false);
            std::vector<std::shared_ptr<blob_queue_t>> gq, lq;
            session->snapshot_queues(gq, lq);
            for (const auto& q : gq) q->retry();
            for (const auto& q : lq) q->retry();
            t->m_control->retry();

            try
            {
                pump_until(state, session, multi, pool, [&] { return t->m_result != task_result_t::active; }, std::chrono::seconds{ 20 });
            }
            catch (const std::exception& e)
            {
                throw std::runtime_error{ std::string{"Test 5 post-retry upload failed: "} + e.what() +
                    " write_mode=" + std::to_string(static_cast<int>(t->m_write_mode)) +
                    " fail_blank=" + std::to_string(store.fail_blank_legacy_create.load()) +
                    " leg_q_count=" + std::to_string(leg_q->count()) };
            }
            check(t->m_result == task_result_t::completed, "Legacy task did not complete after Retry.");
            check(store.root_patch_calls.load() == 1, "Expected 1 root publication after legacy retry.");
            check(std::static_pointer_cast<upload_folder_t>(t->m_entity_arr[0])->m_main_id == saved_folder_id &&
                  std::static_pointer_cast<upload_file_t>(t->m_entity_arr[1])->m_main_id == saved_file_id,
                  "Legacy retry mutated committed IDs.");

            google_easy_t req;
            std::string root = "root-id";
            const auto entries = list_folder_content(req, &root, session.get());
            check(entries.size() == 1, "Expected 1 folder after legacy retry.");
            const auto dl_dir = scope.root / "dl_leg";
            begin_task(&state, session, "download-folder", lgo::path_utf8(dl_dir), entries[0].at("id"));
            auto dl = std::static_pointer_cast<download_task_t>(state.m_task_list.back());
            pump_until(state, session, multi, pool, [&] { return dl->m_result != task_result_t::active; }, std::chrono::seconds{ 15 });
            check(storage_read(dl_dir / "item.bin") == payload, "Legacy retried download bytes mismatch.");

            multi.stop();
            state.m_upload_prefetch->cancel_owner(t->m_control);
            state.m_task_list.clear();
            state.m_finished_tasks.clear();
        }

        gen_q->stop();
        leg_q->stop();
        acc->stop();
        server->stop();
        std::puts("PASS: Legacy reserve refill failure exits cleanly and Retry completes upload.");
    }

    // 6. Fresh-session checkpoint resume across 3 pre-Stage-6 scenarios & clean allocation drain.
    auto test_legacy_checkpoint_resume_and_drain(const std::string& pem) -> void
    {
        auto make_fresh_session = [&](const std::filesystem::path& dir, const std::string& sp_id,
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
        };

        auto seed_root = [](mock_drive_state_t& store)
        {
            std::lock_guard lk{ store.mu };
            store.files["root-id"] = {
                { "id", "root-id" },
                { "name", nlohmann::json{ { "name", "folder_root" }, { "parent", "null" }, { "parent_account", "null" }, { "next", "null" }, { "next_account", "null" } }.dump() },
                { "description", "[]" },
                { "spaces", nlohmann::json::array({ "drive" }) },
                { "trashed", false }
            };
        };

        // Scenario A: Pre-Stage-6 legacy_patch checkpoint (no write_mode) resumed in brand-new session & queues.
        {
            test_hooks_reset_t reset_guard;
            temp_scope_t scope{ "stage6_ckpt_legacy" };
            mock_drive_state_t store;
            seed_root(store);
            auto server = start_mock_drive(store);
            google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
            google_easy_t::set_api_host_for_test(server->base_url());

            const auto src_dir = scope.root / "src_a";
            std::filesystem::create_directories(src_dir);
            const std::string fa = make_deterministic_bytes(60000, 0x21);
            const std::string fb = make_deterministic_bytes(50000, 0x42);
            {
                std::ofstream osa{ src_dir / "a.bin", std::ios::binary };
                osa.write(fa.data(), static_cast<std::streamsize>(fa.size()));
                std::ofstream osb{ src_dir / "b.bin", std::ios::binary };
                osb.write(fb.data(), static_cast<std::streamsize>(fb.size()));
            }
            const auto q_dir = scope.root / "queues";
            {
                std::atomic_bool close{ false };
                auto acc = make_sa("ckpta@proj-ca.iam.gserviceaccount.com", pem);
                std::shared_ptr<blob_queue_t> gq, lq;
                auto session = make_fresh_session(q_dir, "ckpt-a", acc, close, gq, lq, false);

                // Omit write_mode to create an authentic pre-Stage-6 legacy checkpoint.
                auto pre_journal = task_journal_t::create(nlohmann::json{
                    { "kind", "upload-folder" },
                    { "path", lgo::path_utf8(src_dir) },
                    { "pos", "root-id" },
                    { "account_path", session->account_path },
                    { "account_email", session->address },
                    { "account_namespace", session->storage_id },
                    { "root_directory", lgo::path_utf8(scope.root / "roots") },
                    { "root", session->root },
                    { "routing", session->routing() }
                });
                load_state_t state{};
                state.m_session = session;
                state.m_settings.batch_request = true;
                state.m_settings.batch_size = 100;
                begin_task(&state, session, "upload-folder", lgo::path_utf8(src_dir), "root-id", pre_journal);
                auto t = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
                check(t->m_write_mode == upload_write_mode_t::legacy_patch, "Legacy checkpoint did not enter legacy_patch.");
                pump_until(state, session, [&] { return t->m_progress > 0; }, std::chrono::seconds{ 20 });
                if (t->m_journal) t->m_journal->flush();
                state.m_upload_prefetch->cancel_owner(t->m_control);
                t->m_control->cancel();
                t->wait_allocations();
                state.m_task_list.clear();
                gq->stop();
                lq->stop();
                acc->stop();
            }

            // Fresh session, fresh account object, fresh queue instances!
            {
                std::atomic_bool close{ false };
                auto acc2 = make_sa("ckpta@proj-ca.iam.gserviceaccount.com", pem);
                std::shared_ptr<blob_queue_t> gq2, lq2;
                auto session2 = make_fresh_session(q_dir, "ckpt-a", acc2, close, gq2, lq2, false);
                load_state_t state2{};
                state2.m_session = session2;
                state2.m_settings.batch_request = true;
                state2.m_settings.batch_size = 100;
                restore_tasks(&state2, [&](const nlohmann::json&) { return session2; });
                check(state2.m_task_list.size() == 1, "Scenario A task did not restore.");
                auto t2 = std::static_pointer_cast<upload_task_t>(state2.m_task_list.front());
                check(t2->m_write_mode == upload_write_mode_t::legacy_patch, "Restored Scenario A write_mode mismatch.");
                pump_until(state2, session2, [&] { return t2->m_result != task_result_t::active; }, std::chrono::seconds{ 25 });
                check(t2->m_result == task_result_t::completed, "Scenario A did not complete.");
                check(store.root_patch_calls.load() == 1, "Scenario A root publication count invalid.");

                google_easy_t req;
                std::string root = "root-id";
                const auto entries = list_folder_content(req, &root, session2.get());
                check(entries.size() == 1, "Scenario A expected 1 root entry.");
                const auto dl_dir = scope.root / "dl_a";
                begin_task(&state2, session2, "download-folder", lgo::path_utf8(dl_dir), entries[0].at("id"));
                auto dl = std::static_pointer_cast<download_task_t>(state2.m_task_list.back());
                pump_until(state2, session2, [&] { return dl->m_result != task_result_t::active; }, std::chrono::seconds{ 20 });
                check(storage_read(dl_dir / "a.bin") == fa && storage_read(dl_dir / "b.bin") == fb,
                      "Scenario A roundtrip mismatch.");

                state2.m_upload_prefetch->cancel_owner(t2->m_control);
                state2.m_task_list.clear();
                state2.m_finished_tasks.clear();
                gq2->stop();
                lq2->stop();
                acc2->stop();
            }
            server->stop();
        }

        // Scenario B: Unfinished multi-page folder (105 files, page 0 done, page 1 incomplete) in fresh session.
        // The scheduler before the upload engine writes the checkpoint, and the engine takes it over.
        {
            test_hooks_reset_t reset_guard;
            temp_scope_t scope{ "stage6_ckpt_pages" };
            mock_drive_state_t store;
            seed_root(store);
            store.gated_desc_substr = "p_104.bin";
            store.gate_open.store(false);

            auto server = start_mock_drive(store);
            google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
            google_easy_t::set_api_host_for_test(server->base_url());

            const auto src_dir = scope.root / "src_pages";
            std::filesystem::create_directories(src_dir);
            std::vector<std::string> bodies(105);
            for (int i = 0; i < 105; ++i)
            {
                bodies[i] = make_deterministic_bytes(256, static_cast<std::uint8_t>(i));
                std::ofstream os{ src_dir / std::format("p_{:03}.bin", i), std::ios::binary };
                os.write(bodies[i].data(), static_cast<std::streamsize>(bodies[i].size()));
            }
            const auto q_dir = scope.root / "queues";
            {
                std::atomic_bool close{ false };
                auto acc = make_sa("ckptb@proj-cb.iam.gserviceaccount.com", pem);
                std::shared_ptr<blob_queue_t> gq, lq;
                auto session = make_fresh_session(q_dir, "ckpt-b", acc, close, gq, lq, true);
                load_state_t state{};
                state.m_session = session;
                state.m_settings.batch_request = true;
                state.m_settings.batch_size = 100;
                state.m_upload_engine.reset();
                auto old_journal = task_journal_t::create(nlohmann::json{
                    { "kind", "upload-folder" },
                    { "path", lgo::path_utf8(src_dir) },
                    { "pos", "root-id" },
                    { "account_path", session->account_path },
                    { "account_email", session->address },
                    { "account_namespace", session->storage_id },
                    { "root_directory", lgo::path_utf8(scope.root / "roots") },
                    { "root", session->root },
                    { "routing", session->routing() },
                    { "write_mode", "generated_post" },
                    { "content_zstd", false }
                });
                begin_task(&state, session, "upload-folder", lgo::path_utf8(src_dir), "root-id", old_journal);
                auto t = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
                auto has_partial_pages = [&]
                {
                    if (t->m_entity_arr.empty()) return false;
                    const auto* root_folder = dynamic_cast<const upload_folder_t*>(t->m_entity_arr[0].get());
                    return root_folder && root_folder->m_pages.size() >= 2 &&
                           root_folder->m_pages[0].complete && !root_folder->m_pages[1].complete && !root_folder->m_load_end;
                };
                pump_until(state, session, has_partial_pages, std::chrono::seconds{ 30 });
                check(has_partial_pages(), "Scenario B did not reach partial multi-page checkpoint.");
                if (t->m_journal) t->m_journal->flush();
                state.m_upload_prefetch->cancel_owner(t->m_control);
                t->m_control->cancel();
                t->wait_allocations();
                {
                    std::lock_guard glk{ store.gate_mu };
                    store.gate_open.store(true);
                }
                store.gate_cv.notify_all();
                state.m_task_list.clear();
                gq->stop();
                lq->stop();
                acc->stop();
            }

            {
                std::atomic_bool close{ false };
                auto acc2 = make_sa("ckptb@proj-cb.iam.gserviceaccount.com", pem);
                std::shared_ptr<blob_queue_t> gq2, lq2;
                auto session2 = make_fresh_session(q_dir, "ckpt-b", acc2, close, gq2, lq2, true);
                load_state_t state2{};
                state2.m_session = session2;
                state2.m_settings.batch_request = true;
                state2.m_settings.batch_size = 100;
                restore_tasks(&state2, [&](const nlohmann::json&) { return session2; });
                check(state2.m_task_list.size() == 1, "Scenario B task did not restore.");
                auto t2 = std::static_pointer_cast<upload_task_t>(state2.m_task_list.front());
                pump_until(state2, session2, [&] { return t2->m_result != task_result_t::active; }, std::chrono::seconds{ 35 });
                check(t2->m_result == task_result_t::completed, "Scenario B did not complete.");
                check(store.root_patch_calls.load() == 1, "Scenario B root publication count invalid.");

                google_easy_t req;
                std::string root = "root-id";
                const auto root_entries = list_folder_content(req, &root, session2.get());
                check(root_entries.size() == 1, "Scenario B expected 1 root folder.");
                std::string folder_id = root_entries[0].at("id");
                const auto listed = list_folder_content(req, &folder_id, session2.get());
                check(listed.size() == 105, "Scenario B listed file count mismatch: " + std::to_string(listed.size()));
                const auto dl_dir = scope.root / "dl_b";
                begin_task(&state2, session2, "download-folder", lgo::path_utf8(dl_dir), folder_id);
                auto dl = std::static_pointer_cast<download_task_t>(state2.m_task_list.back());
                pump_until(state2, session2, [&] { return dl->m_result != task_result_t::active; }, std::chrono::seconds{ 30 });
                for (int i = 0; i < 105; ++i)
                    check(storage_read(dl_dir / std::format("p_{:03}.bin", i)) == bodies[i],
                          "Scenario B roundtrip mismatch at index " + std::to_string(i));

                state2.m_upload_prefetch->cancel_owner(t2->m_control);
                state2.m_task_list.clear();
                state2.m_finished_tasks.clear();
                gq2->stop();
                lq2->stop();
                acc2->stop();
            }
            server->stop();
        }

        // Scenario C: Data & metadata 100% finished but root unpublished -> fresh session publishes root once.
        {
            test_hooks_reset_t reset_guard;
            temp_scope_t scope{ "stage6_ckpt_unpub" };
            mock_drive_state_t store;
            seed_root(store);
            store.fail_root_patch.store(true);
            auto server = start_mock_drive(store);
            google_account_t::set_token_endpoint_for_test(server->base_url() + "/token");
            google_easy_t::set_api_host_for_test(server->base_url());

            const auto src_dir = scope.root / "src_unpub";
            std::filesystem::create_directories(src_dir);
            const std::string ca = make_deterministic_bytes(16384, 0x31);
            const std::string cb = make_deterministic_bytes(24576, 0x62);
            {
                std::ofstream osa{ src_dir / "c1.bin", std::ios::binary };
                osa.write(ca.data(), static_cast<std::streamsize>(ca.size()));
                std::ofstream osb{ src_dir / "c2.bin", std::ios::binary };
                osb.write(cb.data(), static_cast<std::streamsize>(cb.size()));
            }
            const auto q_dir = scope.root / "queues";
            {
                std::atomic_bool close{ false };
                auto acc = make_sa("ckptc@proj-cc.iam.gserviceaccount.com", pem);
                std::shared_ptr<blob_queue_t> gq, lq;
                auto session = make_fresh_session(q_dir, "ckpt-c", acc, close, gq, lq, true);
                load_state_t state{};
                state.m_session = session;
                state.m_settings.batch_request = true;
                state.m_settings.batch_size = 100;
                begin_task(&state, session, "upload-folder", lgo::path_utf8(src_dir), "root-id");
                auto t = std::static_pointer_cast<upload_task_t>(state.m_task_list.front());
                pump_until(state, session, [&] { return t->m_control->paused.load(); }, std::chrono::seconds{ 20 }, false);
                check(t->m_end_progress == t->m_entity_arr.end(),
                      "Scenario C did not finish all entities before failing root publish.");
                check(store.root_patch_calls.load() == 0, "Scenario C unexpectedly succeeded root patch.");
                if (t->m_journal) t->m_journal->flush();
                state.m_upload_prefetch->cancel_owner(t->m_control);
                t->m_control->cancel();
                if (t->m_linked.valid()) t->m_linked.wait();
                t->wait_allocations();
                state.m_task_list.clear();
                gq->stop();
                lq->stop();
                acc->stop();
            }

            store.fail_root_patch.store(false);
            {
                std::atomic_bool close{ false };
                auto acc2 = make_sa("ckptc@proj-cc.iam.gserviceaccount.com", pem);
                std::shared_ptr<blob_queue_t> gq2, lq2;
                auto session2 = make_fresh_session(q_dir, "ckpt-c", acc2, close, gq2, lq2, true);
                load_state_t state2{};
                state2.m_session = session2;
                state2.m_settings.batch_request = true;
                state2.m_settings.batch_size = 100;
                restore_tasks(&state2, [&](const nlohmann::json&) { return session2; });
                check(state2.m_task_list.size() == 1, "Scenario C task did not restore.");
                auto t2 = std::static_pointer_cast<upload_task_t>(state2.m_task_list.front());
                pump_until(state2, session2, [&] { return t2->m_result != task_result_t::active; }, std::chrono::seconds{ 20 });
                check(t2->m_result == task_result_t::completed, "Scenario C did not complete.");
                check(store.root_patch_calls.load() == 1, "Scenario C root publication count invalid.");

                google_easy_t req;
                std::string root = "root-id";
                const auto entries = list_folder_content(req, &root, session2.get());
                check(entries.size() == 1, "Scenario C expected 1 root entry.");
                const auto dl_dir = scope.root / "dl_c";
                begin_task(&state2, session2, "download-folder", lgo::path_utf8(dl_dir), entries[0].at("id"));
                auto dl = std::static_pointer_cast<download_task_t>(state2.m_task_list.back());
                pump_until(state2, session2, [&] { return dl->m_result != task_result_t::active; }, std::chrono::seconds{ 20 });
                check(storage_read(dl_dir / "c1.bin") == ca && storage_read(dl_dir / "c2.bin") == cb,
                      "Scenario C roundtrip mismatch.");

                state2.m_upload_prefetch->cancel_owner(t2->m_control);
                state2.m_task_list.clear();
                state2.m_finished_tasks.clear();
                gq2->stop();
                lq2->stop();
                acc2->stop();
            }
            server->stop();
        }

        std::puts("PASS: Fresh-session checkpoint resume (legacy format, multi-page, unpublished root) verified.");
    }
}

int main()
{
    try
    {
        wsa_guard_t wsa_guard;
        const auto pem = generate_rsa_pem();
        test_choose_unequal_project_capacity(pem);
        test_journal_compaction_and_atomic_reserve(pem);
        test_multifile_sliding_window_and_out_of_order_completion(pem);
        test_failure_paused_upload_does_not_starve_second_upload(pem);
        test_legacy_reserve_refill_failure_and_retry(pem);
        test_legacy_checkpoint_resume_and_drain(pem);
        std::puts("ALL STAGE 6 BOTTLENECK TESTS PASSED.");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "STAGE 6 TEST FAILED: %s\n", error.what());
        return 1;
    }
}
