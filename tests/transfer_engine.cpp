// What the throughput benchmark does not show about the transfer engines: names that
// Windows refuses, blobs that are missing, files that cannot be written or read, a full
// disk, pauses, cancellation and restarts.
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
    using nlohmann::json;
    using namespace std::chrono_literals;
    using clock_type = std::chrono::steady_clock;
    namespace fs = std::filesystem;

    constexpr std::size_t span{content_size_max_base64};

    auto check(bool condition, std::string_view message) -> void
    {
        if (!condition) throw std::runtime_error{std::string{message}};
    }

    auto private_key() -> const std::string&
    {
        static const auto pem = []
        {
            std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048), &EVP_PKEY_free};
            std::unique_ptr<BIO, decltype(&BIO_free)> bio{BIO_new(BIO_s_mem()), &BIO_free};
            check(key && bio && PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr),
                  "Cannot generate a throwaway key.");
            char* data{};
            const auto size = BIO_get_mem_data(bio.get(), &data);
            return std::string{data, static_cast<std::size_t>(size)};
        }();
        return pem;
    }

    // A Drive that keeps its blobs in memory. Accounts only see their own.
    struct drive_t
    {
        struct blob_t { std::string owner, name, description; json app; };

        std::mutex mutex;
        std::map<std::string, blob_t> blobs;
        std::set<std::string> missing;           // answered with 404
        std::string creating;                    // refuse blobs whose name contains this
        std::set<std::string> seen;              // IDs that were read
        std::atomic_size_t reads{}, creates{}, conflicts{}, updates{};
        std::atomic_int delay_ms{};              // of every request
        std::atomic_int stuck{}, stuck_later{};  // so many get no answer, before or after they take effect
        std::atomic_int stuck_total{};
        std::atomic_bool reserve{};              // a blob that does not exist yet can be changed, as if it were a reserved one
        std::atomic_bool closing{};
        std::atomic_uint64_t next_id{1};

        SOCKET listener{INVALID_SOCKET};
        std::uint16_t port{};
        std::jthread acceptor;
        std::mutex connection_mutex;
        std::vector<SOCKET> connections;
        std::vector<std::jthread> threads;

        drive_t()
        {
            listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            int length = sizeof(address);
            check(bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
                  getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0 &&
                  listen(listener, SOMAXCONN) == 0, "The mock server cannot listen.");
            port = ntohs(address.sin_port);
            acceptor = std::jthread{[this]
            {
                for (SOCKET client; (client = accept(listener, nullptr, nullptr)) != INVALID_SOCKET;)
                {
                    std::lock_guard lock{connection_mutex};
                    connections.push_back(client);
                    threads.emplace_back([this, client] { serve(client); });
                }
            }};
            google_account_t::set_token_endpoint_for_test(url() + "/token");
            google_easy_t::set_api_host_for_test(url());
        }
        ~drive_t()
        {
            closing = true;
            closesocket(listener);
            acceptor.join();
            for (const auto client : connections) shutdown(client, SD_BOTH);
            threads.clear();
            for (const auto client : connections) closesocket(client);
        }
        auto url() const -> std::string { return "http://127.0.0.1:" + std::to_string(port); }

        auto serve(SOCKET client) -> void
        {
            std::string buffer;
            auto fill = [&]
            {
                char data[65536];
                const int count = recv(client, data, sizeof(data), 0);
                if (count > 0) buffer.append(data, static_cast<std::size_t>(count));
                return count > 0;
            };
            while (true)
            {
                std::size_t end{};
                while ((end = buffer.find("\r\n\r\n")) == std::string::npos) if (!fill()) return;
                const auto head = buffer.substr(0, end + 2);
                const auto header = [&](std::string_view name) -> std::string
                {
                    const auto found = std::ranges::search(head, name, [](char a, char b)
                        { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
                    if (found.empty()) return {};
                    const auto from = static_cast<std::size_t>(found.end() - head.begin());
                    return head.substr(from, head.find("\r\n", from) - from);
                };
                const auto size = header("\r\nContent-Length: ");
                const std::size_t length = size.empty() ? 0 : std::stoull(size);
                while (buffer.size() < end + 4 + length) if (!fill()) return;
                const auto body = buffer.substr(end + 4, length);
                buffer.erase(0, end + 4 + length);
                if (const int wait = delay_ms) std::this_thread::sleep_for(std::chrono::milliseconds{wait});

                const auto first = head.find(' '), second = head.find(' ', first + 1);
                const auto method = head.substr(0, first), target = head.substr(first + 1, second - first - 1);
                const auto stick = [&](std::atomic_int& left)
                {
                    if (!target.contains("/drive/v3") || target.contains("generateIds") || left.fetch_sub(1) <= 0) return false;
                    ++stuck_total;
                    while (!closing) std::this_thread::sleep_for(5ms);
                    return true;
                };
                if (stuck > 0 && stick(stuck)) return;
                auto account = header("\r\nAuthorization: Bearer ");
                std::string type{"application/json"}, answer;
                int status{200};
                if (target == "/token") answer = token(body);
                else if (target.starts_with("/batch/"))
                {
                    type = "multipart/mixed; boundary=answer";
                    answer = batch(header("\r\nContent-Type: "), body, account);
                }
                else std::tie(status, answer) = request(method, target, body, account);
                if (stuck_later > 0 && stick(stuck_later)) return;
                const auto wire = std::format("HTTP/1.1 {} Status\r\nContent-Type: {}\r\nContent-Length: {}\r\n\r\n{}",
                                              status, type, answer.size(), answer);
                for (std::size_t sent{}; sent < wire.size();)
                {
                    const int count = send(client, wire.data() + sent, static_cast<int>(wire.size() - sent), 0);
                    if (count <= 0) return;
                    sent += static_cast<std::size_t>(count);
                }
            }
        }

        // The access token is the address of the account.
        static auto token(const std::string& body) -> std::string
        {
            auto claims = body.substr(body.find("assertion=") + 10);
            claims.erase(0, claims.find('.') + 1);
            claims.resize(claims.find('.'));
            const auto address = json::parse(base64url_decode(claims)).at("iss").get<std::string>();
            return json{{"access_token", address}, {"expires_in", 3600}, {"token_type", "Bearer"}}.dump();
        }

        auto batch(const std::string& type, const std::string& body, const std::string& account) -> std::string
        {
            auto boundary = type.substr(type.find("boundary=") + 9);
            std::erase(boundary, '"');
            std::string answer;
            const auto mark = "--" + boundary;
            for (auto from = body.find(mark); ; )
            {
                from += mark.size();
                if (body.compare(from, 2, "--") == 0) break;
                const auto to = body.find("\r\n" + mark, from);
                check(to != std::string::npos, "Unterminated batch.");
                const auto part = body.substr(from, to - from);
                const auto name = part.find("Content-ID: ") + 12;
                const auto id = part.substr(name, part.find("\r\n", name) - name);
                const auto inner = part.substr(part.find("\r\n\r\n") + 4);
                const auto first = inner.find(' '), second = inner.find_first_of(" \r", first + 1);
                const auto [status, text] = request(inner.substr(0, first), inner.substr(first + 1, second - first - 1),
                                                    inner.substr(inner.find("\r\n\r\n") + 4), account);
                answer += std::format("--answer\r\nContent-Type: application/http\r\nContent-ID: response-{}\r\n\r\n"
                    "HTTP/1.1 {} Status\r\nContent-Type: application/json\r\n\r\n{}\r\n", id, status, text);
                from = to + 2;
            }
            return answer + "--answer--\r\n";
        }

        auto request(const std::string& method, const std::string& target, const std::string& body,
                     const std::string& account) -> std::pair<int, std::string>
        {
            const auto failure = [](int status, std::string_view reason)
            { return std::pair{status, json{{"error", {{"code", status}, {"errors", {{{"reason", reason}}}}}}}.dump()}; };
            const auto path = target.substr(0, target.find('?'));
            if (path.ends_with("/generateIds"))
            {
                auto ids = json::array();
                const auto count = target.find("count=");
                for (auto left = count == std::string::npos ? 10 : std::stoi(target.substr(count + 6)); left; --left)
                    ids.push_back(new_id());
                return {200, json{{"ids", std::move(ids)}}.dump()};
            }
            std::lock_guard lock{mutex};
            if (method == "POST")
            {
                const auto blob = json::parse(body);
                const auto id = blob.at("id").get<std::string>();
                if (!creating.empty() && blob.at("name").get_ref<const std::string&>().contains(creating))
                    return failure(500, "backendError");
                if (blobs.contains(id)) { ++conflicts; return failure(409, "fileIdInUse"); }
                ++creates;
                blobs[id] = {account, blob.at("name"), blob.at("description"), blob.value("appProperties", json::object())};
                return {200, json{{"id", id}}.dump()};
            }
            const auto id = path.substr(path.rfind('/') + 1);
            if (reserve && method == "PATCH" && !blobs.contains(id)) blobs[id] = {account, "{}", "", json::object()};
            const auto found = blobs.find(id);
            if (method == "GET")
            {
                ++reads;
                seen.insert(id);
            }
            if (found == blobs.end() || missing.contains(id) || found->second.owner != account)
                return failure(404, "notFound");
            auto& blob = found->second;
            if (method == "DELETE")
            {
                blobs.erase(found);
                return {204, ""};
            }
            if (method == "PATCH")
            {
                const auto change = json::parse(body);
                blob.name = change.value("name", blob.name);
                blob.description = change.value("description", blob.description);
                blob.app.update(change.value("appProperties", json::object()));
                ++updates;
            }
            else check(method == "GET", "Unexpected request.");
            return {200, json{{"id", id}, {"name", blob.name}, {"description", blob.description},
                              {"appProperties", blob.app}, {"spaces", {"drive"}}, {"trashed", false}}.dump()};
        }

        auto new_id() -> std::string { return std::format("id{:06}", next_id++); }

        // Content that is already in the cloud ---------------------------------------
        std::vector<std::string> accounts;
        std::size_t turn{};

        auto add(const std::string& owner, const json& name, const json& description) -> std::string
        {
            const auto id = new_id();
            blobs[id] = {owner, name.dump(), description.is_string() ? description.get<std::string>() : description.dump(),
                         json::object()};
            return id;
        }
        auto next_account() -> const std::string& { return accounts[turn++ % accounts.size()]; }
        // Each level may belong to another account.
        auto add_file(const std::string& name, const std::string& data) -> json
        {
            const auto file_owner = next_account(), chunk_owner = next_account();
            auto chunks = json::array();
            for (std::size_t from{}; from < data.size(); from += 100 * span)
            {
                // Every other chunk has one owner, as all had before.
                const bool divided = chunks.size() % 2 == 0;
                auto owners = json::array({next_account()}), contents = json::array();
                for (auto at = from; at < std::min(data.size(), from + 100 * span); at += span)
                {
                    if (divided && !contents.empty() && contents.size() % account_contents == 0) owners.push_back(next_account());
                    json blob_name{{"parent", "x"}, {"parent_account", "x"}};
                    const auto text = content_blob_encode(data.substr(at, span), true, blob_name);
                    contents.push_back(add(owners.back(), blob_name, text));
                }
                chunks.push_back(add(chunk_owner, {{"parent", "x"}, {"parent_account", "x"},
                                                   {"account", divided ? owners : owners.front()}}, contents));
            }
            const auto id = add(file_owner, {{"name", name}, {"size", data.size()}, {"parent", "x"}, {"next", "null"},
                {"parent_account", "x"}, {"next_account", "null"}, {"account", chunk_owner}}, chunks);
            return {{"id", id}, {"account", file_owner}, {"type", "file"}, {"name", name}, {"size", data.size()}};
        }
        auto add_folder(const std::string& name, const std::vector<json>& entries, std::size_t page_size = 99) -> json
        {
            std::string next{"null"}, next_owner{"null"};
            auto from = (std::max<std::size_t>(entries.size(), 1) - 1) / page_size * page_size;
            while (true)
            {
                auto page = json::array();
                for (auto i = from; i < std::min(entries.size(), from + page_size); ++i) page.push_back(entries[i]);
                const auto owner = next_account();
                next = add(owner, {{"name", name}, {"parent", "x"}, {"next", next}, {"parent_account", "x"},
                                   {"next_account", next_owner}}, page);
                next_owner = owner;
                if (!from) break;
                from -= page_size;
            }
            return {{"id", next}, {"account", next_owner}, {"type", "folder"}, {"name", name}};
        }
        // Blob IDs of the contents of a file.
        auto contents_of(const json& entry) -> std::vector<std::string>
        {
            std::vector<std::string> result;
            for (const auto& chunk : json::parse(blobs.at(entry.at("id")).description))
                for (const auto& id : json::parse(blobs.at(chunk.get<std::string>()).description)) result.push_back(id);
            return result;
        }
    };

    // One running application without a window.
    struct client_t
    {
        std::shared_ptr<storage_session_t> session{std::make_shared<storage_session_t>()};
        std::atomic_bool close{};
        std::vector<std::shared_ptr<blob_queue_t>> queues;
        std::unique_ptr<load_state_t> state{std::make_unique<load_state_t>()};
        curl_multi_worker_t multi;
        std::vector<curl_easy_t> idle;

        explicit client_t(drive_t& drive, std::size_t slots = 32) : idle(slots)
        {
            for (int i{}; i < 4; ++i)
            {
                auto account = std::make_shared<google_account_t>(
                    std::format("sa{}@project{}.iam.gserviceaccount.com", i, i % 2), private_key());
                auto queue = std::make_shared<blob_queue_t>(fs::path{"queue"} / std::to_string(i), account.get(), &close);
                if (!i)
                {
                    session->account = account;
                    session->queue = queue;
                    session->address = session->root_account = account->address();
                }
                session->accounts[account->address()] = account;
                session->queues[account->address()] = queue;
                queues.push_back(queue);
            }
            drive.accounts.clear();
            for (const auto& [address, unused] : session->accounts) drive.accounts.push_back(address);
            session->storage_id = "test";
            session->root_path = "roots/test";
            session->root = "root";
            session->remember("root", session->address, "folder");
            if (std::lock_guard lock{drive.mutex}; !drive.blobs.contains("root"))
                drive.blobs["root"] = {session->address, json{{"name", "folder_root"}, {"parent", "null"},
                    {"parent_account", "null"}, {"next", "null"}, {"next_account", "null"}}.dump(), "[]", json::object()};
            state->m_session = session;
            state->m_settings.batch_request = true;
            state->m_settings.batch_size = 100;
            state->m_settings.network_retries = -1;
            state->m_settings.content_zstd = true;
            state->m_request_slots = slots;
        }
        ~client_t()
        {
            for (const auto* list : {&state->m_task_list, &state->m_finished_tasks})
                for (const auto& task : *list) state->m_upload_prefetch->cancel_owner(task->m_control);
            multi.stop();
            state.reset();
            close = true;
            for (const auto& queue : queues) queue->stop();
            for (const auto& [address, account] : session->accounts) account->stop();
        }

        auto download(const json& entry, const fs::path& target) -> std::shared_ptr<download_task_t>
        {
            const auto id = entry.at("id").get<std::string>(), type = entry.at("type").get<std::string>();
            session->remember(id, entry.at("account"), type);
            begin_task(state.get(), session, "download-" + type, lgo::path_utf8(target), id);
            return std::dynamic_pointer_cast<download_task_t>(state->m_task_list.back());
        }
        auto upload(const fs::path& source) -> std::shared_ptr<upload_task_t>
        {
            begin_task(state.get(), session, fs::is_directory(source) ? "upload-folder" : "upload-file",
                       lgo::path_utf8(source), "root");
            return std::dynamic_pointer_cast<upload_task_t>(state->m_task_list.back());
        }
        // An upload that an older version of the program has begun.
        auto upload_old(const fs::path& source) -> std::shared_ptr<upload_task_t>
        {
            state->m_upload_engine.reset();
            auto journal = task_journal_t::create({{"kind", "upload-folder"}, {"path", lgo::path_utf8(source)}, {"pos", "root"},
                {"routing", session->routing()}, {"write_mode", "generated_post"}, {"content_zstd", true}});
            begin_task(state.get(), session, "upload-folder", lgo::path_utf8(source), "root", journal);
            return std::dynamic_pointer_cast<upload_task_t>(state->m_task_list.back());
        }
        template <typename task_t = load_task_t>
        auto restore() -> std::shared_ptr<task_t>
        {
            restore_tasks(state.get(), [&](const json&) { return session; });
            check(state->m_task_list.size() == 1, "Expected one saved task.");
            return std::dynamic_pointer_cast<task_t>(state->m_task_list.back());
        }
        auto frame() -> void
        {
            multi.run();
            while (multi.ready_nonempty())
            {
                auto easy = multi.ready_get_unique();
                transfer_end(state.get(), easy);
                idle.push_back(std::move(*easy));
            }
            load_pipeline_poll(state.get());
            for (auto entry = state->m_task_list.begin(); entry != state->m_task_list.end();)
                if (const auto task = *entry++; task->m_control->cancelled)
                    finish_task(*task, task_result_t::cancelled, "已取消：" + task->m_label);
            while (!idle.empty() && transfer_begin(state.get(), multi, std::move(idle.back()), nullptr)) idle.pop_back();
            collect_finished_tasks(*state, multi);
            std::this_thread::sleep_for(1ms);
        }
        // Runs until the condition holds.
        auto until(auto condition, std::string_view what, std::chrono::seconds limit = 30s) -> void
        {
            for (const auto deadline = clock_type::now() + limit; !condition(); frame())
                check(clock_type::now() < deadline, std::format("Timeout: {}", what));
        }
        auto finish(load_task_t& task) -> void
        {
            until([&] { return task.m_result != task_result_t::active || task.m_control->paused.load(); }, "task");
            check(task.m_result == task_result_t::completed,
                  std::format("The task stopped: {}", task.m_control->reason()));
        }
        // Waits for the task to ask the user.
        auto fail(load_task_t& task) -> std::string
        {
            until([&] { return task.m_result != task_result_t::active || task.m_control->paused.load(); }, "failure");
            check(task.m_result == task_result_t::active && task.m_control->paused,
                  std::format("The task should wait for the user, but its result is {}.", static_cast<int>(task.m_result)));
            return task.m_control->reason();
        }
    };

    struct directory_t
    {
        fs::path before{fs::current_path()}, path;
        explicit directory_t(std::string_view name)
        : path{fs::temp_directory_path() / std::format("lgo-transfer-{}-{}", name, GetCurrentProcessId())}
        {
            fs::remove_all(path);
            fs::create_directories(path);
            fs::current_path(path);
        }
        ~directory_t()
        {
            std::error_code ignored;
            fs::current_path(before, ignored);
            for (int i{}; i < 40 && (fs::remove_all(path, ignored), fs::exists(path, ignored)); ++i)
                std::this_thread::sleep_for(25ms);
        }
    };

    auto bytes(std::size_t size, unsigned seed) -> std::string
    {
        std::mt19937 random{seed};
        std::string result(size, '\0');
        for (auto& c : result) c = static_cast<char>(random());
        return result;
    }
    // Also for paths that are longer than Windows usually accepts.
    auto unlimited(fs::path path) -> fs::path { return L"\\\\?\\" + path.make_preferred().wstring(); }
    auto write(const fs::path& path, std::string_view data) -> void
    {
        fs::create_directories(unlimited(path.parent_path()));
        std::ofstream{unlimited(path), std::ios::binary}.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    auto read(const fs::path& path) -> std::string
    {
        std::ifstream file{unlimited(path), std::ios::binary};
        check(file.is_open(), "Missing file: " + lgo::path_utf8(path));
        return {std::istreambuf_iterator<char>{file}, {}};
    }
    auto files_in(const fs::path& root) -> std::set<std::string>
    {
        std::set<std::string> result;
        const auto base = unlimited(root);
        for (const auto& entry : fs::recursive_directory_iterator{base})
            if (!entry.is_directory()) result.insert(lgo::path_generic_utf8(entry.path().lexically_relative(base)));
        return result;
    }
    auto parts_in(const fs::path& root) -> std::size_t
    {
        return static_cast<std::size_t>(std::ranges::count_if(files_in(root),
            [](const auto& name) { return name.ends_with(".part"); }));
    }
    auto part_of(const fs::path& path, const json& entry) -> fs::path
    {
        auto result = path;
        result += "." + storage_digest(entry.at("id").get<std::string>()).substr(0, 8) + ".part";
        return result;
    }

    // Downloads what the last upload has linked into the root and compares it.
    auto check_copy(client_t& client, drive_t& drive, const std::map<std::string, std::string>& expected) -> void
    {
        const auto root = json::parse(drive.blobs.at("root").description);
        check(!root.empty(), "Nothing was linked.");
        const auto copy = fs::current_path() / "copy";
        client.finish(*client.download(root.back(), copy));
        std::set<std::string> names;
        for (const auto& [name, data] : expected) names.insert(name);
        check(files_in(copy) == names, "The uploaded folder has other files.");
        for (const auto& [name, data] : expected)
            check(read(copy / lgo::utf8_path(name)) == data, "Wrong content in the uploaded folder: " + name);
        fs::remove_all(unlimited(copy));
    }

    auto test_names() -> void
    {
        directory_t directory{"names"};
        drive_t drive;
        client_t client{drive};
        // Name in the cloud, expected name on the disk.
        const std::vector<std::pair<std::string, std::string>> names{
            {"一般 檔案.txt", "一般 檔案.txt"}, {"a:b?c*.txt", "a_b_c_.txt"}, {"con.txt", "_con.txt"},
            {"com1", "_com1"}, {"結尾. ", "結尾__"}, {"..", "__"}, {"..\\escape.txt", ".._escape.txt"},
            {"x/y.txt", "x_y.txt"}, {"", "_"}, {"same.txt", "same.txt"}, {"Same.TXT", "Same (2).TXT"},
            {"same.txt", "same (3).txt"}, {"空的.bin", "空的.bin"}, {"😀.txt", "😀.txt"}};
        std::vector<json> entries;
        std::map<std::string, std::string> expected;
        for (std::size_t i{}; i < names.size(); ++i)
        {
            const auto data = names[i].first == "空的.bin" ? std::string{} : bytes(1 + i * 977, static_cast<unsigned>(i));
            entries.push_back(drive.add_file(names[i].first, data));
            expected[names[i].second] = data;
        }
        std::string long_name;
        for (int i{}; i < 300; ++i) long_name += "長";
        std::string short_name;
        for (int i{}; i < 251; ++i) short_name += "長";
        entries.push_back(drive.add_file(long_name + ".mp4", "long"));
        expected[short_name + ".mp4"] = "long";
        // A folder may have the name of a file.
        entries.push_back(drive.add_folder("same.txt", {drive.add_file("內.txt", "inside")}));
        expected["same (4).txt/內.txt"] = "inside";
        // Longer than Windows usually accepts.
        const std::string level(100, 'd');
        auto deep = drive.add_folder(level, {drive.add_file("deep.txt", "deep")});
        for (int i{}; i < 3; ++i) deep = drive.add_folder(level, {deep});
        entries.push_back(deep);
        entries.push_back(drive.add_folder("empty", {}));
        const auto target = directory.path / "out";
        const auto task = client.download(drive.add_folder("root", entries, 4), target);
        client.finish(*task);
        for (const auto& [name, data] : expected)
            check(read(target / lgo::utf8_path(name)) == data, "Wrong content: " + name);
        check(read(target / level / level / level / level / "deep.txt") == "deep", "A long path was not written.");
        check(fs::is_directory(target / "empty"), "An empty folder is missing.");
        check(!fs::exists(directory.path / "escape.txt"), "A name led out of the folder.");
        check(task->m_progress == task->m_size, "The progress is incomplete.");
        std::error_code ignored;
        fs::remove_all(unlimited(target), ignored);
        std::println("PASS: names that Windows refuses, duplicates, empty and deep folders");
    }

    auto test_missing() -> void
    {
        directory_t directory{"missing"};
        drive_t drive;
        client_t client{drive};
        std::vector<json> entries;
        std::map<std::string, std::string> expected;
        for (unsigned i{}; i < 150; ++i)
        {
            const auto name = std::format("f{:03}.bin", i);
            expected[name] = bytes(i == 5 ? 240 * span : 1 + i * 300, i);
            entries.push_back(drive.add_file(name, expected[name]));
        }
        // A content in the middle of a large file, the index of a small one, and a blob with wrong data.
        const auto lost = drive.contents_of(entries[5])[150], index = entries[7].at("id").get<std::string>(),
                   damaged = drive.contents_of(entries[9])[0];
        drive.missing = {lost, index};
        const auto original = std::exchange(drive.blobs[damaged].description, "AAAA");
        const auto target = directory.path / "out";
        const auto task = client.download(drive.add_folder("root", entries), target);
        const auto reason = client.fail(*task);
        check(reason.starts_with("3 個項目無法還原"), "Unexpected text: " + reason);
        check(task->m_error == reason, "The row does not show the reason.");
        for (const auto& [name, data] : expected)
        {
            const bool complete = name != "f005.bin" && name != "f007.bin" && name != "f009.bin";
            check(fs::exists(target / name) == complete, "Unexpected state of " + name);
            if (complete) check(read(target / name) == data, "Wrong content: " + name);
        }
        check(fs::file_size(part_of(target / "f005.bin", entries[5])) == 240 * span, "The rest of a file was not kept.");

        // Another attempt only fetches what is missing.
        {
            std::lock_guard lock{drive.mutex};
            drive.missing.clear();
            drive.blobs[damaged].description = original;
        }
        drive.reads = 0;
        retry_task(task);
        client.finish(*task);
        for (const auto& [name, data] : expected) check(read(target / name) == data, "Wrong content: " + name);
        check(!parts_in(target), "A temporary file was left behind.");
        check(drive.reads < 130, std::format("The second attempt read {} blobs.", drive.reads.load()));
        std::println("PASS: missing and damaged blobs, second attempt fetches only what is missing");
    }

    auto test_refused() -> void
    {
        directory_t directory{"refused"};
        drive_t drive;
        client_t client{drive};
        std::vector<json> entries;
        for (unsigned i{}; i < 20; ++i)
            entries.push_back(drive.add_file(std::format("f{:02}.bin", i), bytes(span + i, i)));
        const auto target = directory.path / "out";
        const auto task = client.download(drive.add_folder("root", entries), target);
        // Something else occupies the temporary name of one file.
        client.until([&] { return fs::exists(target); }, "target");
        const auto obstacle = part_of(target / "f03.bin", entries[3]);
        fs::create_directory(obstacle);
        const auto reason = client.fail(*task);
        check(reason.contains("1 個項目") && reason.contains("f03.bin"), "Unexpected text: " + reason);
        for (unsigned i{}; i < 20; ++i)
            check(fs::exists(target / std::format("f{:02}.bin", i)) == (i != 3), "One file stopped the others.");
        fs::remove(obstacle);
        retry_task(task);
        client.finish(*task);
        check(read(target / "f03.bin") == bytes(span + 3, 3), "Wrong content.");
        std::println("PASS: a file that cannot be written does not stop the others");
    }

    auto test_space() -> void
    {
        directory_t directory{"space"};
        drive_t drive;
        client_t client{drive};
        auto huge = drive.add_file("huge.bin", "x");
        huge["size"] = 1ULL << 55;
        const auto task = client.download(drive.add_folder("root", {huge, drive.add_file("small.txt", "small")}),
                                          directory.path / "out");
        const auto reason = client.fail(*task);
        check(reason.contains("磁碟空間不足"), "Unexpected text: " + reason);
        std::println("PASS: a full disk is noticed before the download");
    }

    // Folders are copied, moved and deleted, with files whose contents belong to several accounts.
    auto test_directory() -> void
    {
        directory_t directory{"directory"};
        drive_t drive;
        drive.reserve = true;
        client_t client{drive};
        const std::map<std::string, std::string> files{
            {"large.bin", bytes(2'500'000, 41)}, {"sub/medium.bin", bytes(120'000, 42)}, {"sub/small.txt", "small"}};
        for (const auto& [name, data] : files) write(directory.path / "source" / name, data);
        const auto upload = client.upload(directory.path / "source");
        client.finish(*upload);
        const auto entry = [&](const std::string& folder, std::string_view name)
        {
            std::lock_guard lock{drive.mutex};
            for (const auto& child : json::parse(drive.blobs.at(folder).description))
                if (child.at("name") == name) return child;
            return json{};
        };
        const auto operate = [&](std::string kind, const std::string& from, const json& what, const std::string& to, std::string name)
        {
            begin_directory_task(client.state.get(), client.session, kind, from, what, to, name);
            const auto task = client.state->m_task_list.back();
            client.until([&] { return task->m_result != task_result_t::active; }, kind);
            check(task->m_result == task_result_t::completed, kind + " failed.");
        };
        const auto compare = [&](const json& what, const std::string& target)
        {
            const auto download = client.download(what, directory.path / target);
            client.finish(*download);
            for (const auto& [name, data] : files)
                check(read(directory.path / target / name) == data, std::format("Different content: {}/{}", target, name));
        };
        {
            const auto large = entry(entry("root", "source").at("id"), "large.bin");
            std::lock_guard lock{drive.mutex};
            std::set<std::string> owners;
            for (const auto& id : drive.contents_of(large)) owners.insert(drive.blobs.at(id).owner);
            check(owners.size() > 1, "The contents of a large file belong to one account.");
        }
        const auto blobs = [&] { std::lock_guard lock{drive.mutex}; return drive.blobs.size(); };
        const auto tree = blobs() - 1;
        operate("directory-create", "root", {}, {}, "copies");
        const auto copies = entry("root", "copies").at("id").get<std::string>();
        operate("directory-copy", "root", entry("root", "source"), copies, "source");
        check(blobs() == 2 * tree + 2, "The copy is incomplete.");
        operate("directory-delete", "root", entry("root", "source"), {}, "source");
        check(blobs() == tree + 2 && entry("root", "source").is_null(), "The original was not deleted completely.");
        compare(entry(copies, "source"), "copy");
        operate("directory-move", copies, entry(copies, "source"), "root", "source");
        compare(entry("root", "source"), "moved");
        operate("directory-delete", "root", entry("root", "source"), {}, "source");
        operate("directory-delete", "root", entry("root", "copies"), {}, "copies");
        check(blobs() == 1, std::format("{} blobs are left.", blobs() - 1));
        std::println("PASS: folders with divided files are copied, moved and deleted completely");
    }

    // Google does not answer some requests. The task must not wait for them.
    auto test_stuck() -> void
    {
        directory_t directory{"stuck"};
        drive_t drive;
        client_t client{drive, 64};
        std::map<std::string, std::string> files;
        for (unsigned i{}; i < 12; ++i) files[std::format("file{}.bin", i)] = bytes(i % 4 * 150000 + 3000, 700 + i);
        for (const auto& [name, data] : files) write(directory.path / "source" / name, data);
        const auto contents = [&]
        {
            std::size_t result{};
            for (const auto& [name, data] : files) result += (data.size() + span - 1) / span;
            return result;
        }();
        for (auto* left : {&drive.stuck, &drive.stuck_later})
        {
            const auto creates = drive.creates.load(), conflicts = drive.conflicts.load();
            *left = 5;
            const auto upload = client.upload(directory.path / "source");
            const auto begin = clock_type::now();
            client.until([&] { return upload->m_result != task_result_t::active || upload->m_control->paused.load(); }, "upload", 20s);
            check(upload->m_result == task_result_t::completed, "The upload stopped: " + upload->m_control->reason());
            check(clock_type::now() - begin < 15s && *left <= 0, "The upload waited for the requests.");
            // Every blob exists once: contents, chunks, pages and the folder.
            check(drive.creates - creates == contents + 2 * files.size() + 1, "A blob is missing or superfluous.");
            check(left == &drive.stuck || drive.conflicts > conflicts, "The repeated requests did not meet existing blobs.");
            upload->m_dismissed = true;
            client.until([&] { return client.state->m_finished_tasks.empty(); }, "requests that were given up");
        }
        const auto entry = [&]
        {
            std::lock_guard lock{drive.mutex};
            return json::parse(drive.blobs.at("root").description).at(0);
        }();
        const auto download = client.download(entry, directory.path / "target");
        client.until([&]
        {
            std::lock_guard lock{drive.mutex};
            return drive.seen.contains(entry.at("id").get<std::string>());
        }, "the folder");
        drive.stuck = 5;
        client.until([&] { return download->m_result != task_result_t::active || download->m_control->paused.load(); }, "download", 20s);
        check(download->m_result == task_result_t::completed, "The download stopped: " + download->m_control->reason());
        for (const auto& [name, data] : files) check(read(directory.path / "target" / name) == data, "Different content: " + name);
        check(drive.stuck_total == 15, "The mock server did not withhold the answers.");
        std::println("PASS: requests that Google does not answer are sent again, and nothing is written twice");
    }

    auto test_pause_cancel() -> void
    {
        directory_t directory{"pause"};
        drive_t drive;
        drive.delay_ms = 10;
        client_t client{drive};
        std::vector<json> entries{drive.add_file("big.bin", bytes(450 * span + 7, 1)), drive.add_file("a.txt", "a")};
        const auto folder = drive.add_folder("root", entries);
        auto target = directory.path / "out";
        auto task = client.download(folder, target);
        const auto part = part_of(target / "big.bin", entries[0]);
        client.until([&] { return task->m_progress > 120 * span; }, "progress");
        task->pause(true);
        // Nothing is requested any more, and the file is released.
        client.until([&] { return client.idle.size() == 32 && !download_run_busy(*task); }, "pause");
        for (int i{}; i < 20; ++i) client.frame();
        const auto reads = drive.reads.load();
        for (int i{}; i < 100; ++i) client.frame();
        check(drive.reads == reads, "A paused download went on.");
        const auto handle = CreateFileW(part.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        check(handle != INVALID_HANDLE_VALUE, "A paused download keeps its file open.");
        CloseHandle(handle);
        task->pause(false);
        client.finish(*task);
        check(read(target / "big.bin") == bytes(450 * span + 7, 1), "Wrong content after a pause.");
        check(drive.reads < 480, std::format("A pause cost {} requests.", drive.reads.load()));

        target = directory.path / "cancelled";
        task = client.download(folder, target);
        client.until([&] { return task->m_progress > 120 * span && fs::exists(target / "a.txt"); }, "progress");
        const auto journal = task->m_journal->path();
        check(fs::exists(journal), "The task is not saved.");
        task->m_control->cancel();
        client.until([&] { return task->m_result == task_result_t::cancelled; }, "cancellation");
        check(files_in(target) == std::set<std::string>{"a.txt"}, "Cancelling left a temporary file or removed a complete one.");
        check(!fs::exists(journal), "A cancelled task is still saved.");
        std::println("PASS: pause releases files and keeps progress, cancelling removes temporary files");
    }

    auto test_restart() -> void
    {
        directory_t directory{"restart"};
        drive_t drive;
        drive.delay_ms = 10;
        const auto data = bytes(650 * span + 99, 3);
        const auto target = directory.path / "out";
        const std::size_t small{300};
        json folder, big;
        {
            client_t client{drive};
            big = drive.add_file("big.bin", data);
            std::vector<json> entries{big};
            for (unsigned i{}; i < small; ++i)
                entries.push_back(drive.add_file(std::format("s{:03}", i), bytes(100 + i, i)));
            folder = drive.add_folder("root", entries);
            const auto task = client.download(folder, target);
            client.until([&] { return task->m_progress > 400 * span; }, "progress");
        }
        check(parts_in(target) != 0, "Nothing was interrupted.");
        drive.seen.clear();
        {
            client_t client{drive};
            const auto task = client.restore();
            client.finish(*task);
        }
        check(read(target / "big.bin") == data, "Wrong content after a restart.");
        for (unsigned i{}; i < small; ++i)
            check(read(target / std::format("s{:03}", i)) == bytes(100 + i, i), "Wrong small file after a restart.");
        check(!parts_in(target), "A temporary file was left behind.");
        const auto again = std::ranges::count_if(drive.contents_of(big), [&](const auto& id) { return drive.seen.contains(id); });
        check(again <= 251, std::format("A restart read {} contents of the large file.", again));

        // The same for an upload, which is then downloaded for comparison.
        {
            client_t client{drive};
            const auto task = client.upload(target);
            client.until([&] { return task->m_progress > 300 * span; }, "progress");
        }
        drive.creates = drive.conflicts = 0;
        {
            client_t client{drive};
            client.finish(*client.restore());
            check(drive.creates + drive.conflicts < 1300,
                  std::format("A restart sent {} blobs again.", drive.creates + drive.conflicts));
            const auto root = json::parse(drive.blobs.at("root").description);
            check(root.size() == 1, "The folder was not linked once.");
            const auto copy = directory.path / "copy";
            client.finish(*client.download(root.at(0), copy));
            check(files_in(copy) == files_in(target), "Files are missing in the copy.");
            for (const auto& name : files_in(copy)) check(read(copy / name) == read(target / name), "Wrong copy: " + name);
        }
        std::println("PASS: upload and download continue after a restart");
    }

    // Another program that does not let anybody else read its file.
    struct lock_t
    {
        HANDLE handle;
        explicit lock_t(const fs::path& path)
        : handle{CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr)}
        { check(handle != INVALID_HANDLE_VALUE, "Cannot lock a file."); }
        ~lock_t() { CloseHandle(handle); }
    };

    auto test_upload_problems() -> void
    {
        directory_t directory{"problems"};
        drive_t drive;
        client_t client{drive};
        const auto source = directory.path / "src";
        std::map<std::string, std::string> expected;
        for (unsigned i{}; i < 60; ++i)
            expected[std::format("{}f{:02}.bin", i % 3 ? "" : "sub/", i)] = bytes(1 + i * 700, i);
        expected["big.bin"] = bytes(230 * span + 5, 99);
        // Longer than Windows usually accepts.
        const std::string level(100, 'd');
        expected[level + "/" + level + "/" + level + "/deep.txt"] = "deep";
        for (const auto& [name, data] : expected) write(source / lgo::utf8_path(name), data);

        // One locked file does not stop the others.
        auto lock = std::make_unique<lock_t>(source / "f01.bin");
        auto task = client.upload(source);
        auto reason = client.fail(*task);
        check(reason.starts_with("1 個項目無法上傳") && reason.contains("f01.bin（正被其他程式使用）"), "Unexpected text: " + reason);
        check(task_failure_text(*task) == "未完成：上傳：" + lgo::path_utf8(source) + "（" + reason + "）", "Unexpected row.");
        check(upload_can_skip(*task), "The file cannot be left out.");
        check(task->m_progress == task->m_size - expected["f01.bin"].size(), "Something else is missing.");
        check(json::parse(drive.blobs.at("root").description).empty(), "An incomplete folder was linked.");
        lock.reset();
        auto creates = drive.creates.load();
        retry_task(task);
        client.finish(*task);
        check(drive.creates - creates < 10, "The second attempt sent more than what was missing.");
        check_copy(client, drive, expected);

        // A file that changes meanwhile is uploaded again without asking. One that has been deleted is the user's decision.
        task = client.upload(source);
        task->m_prepared.wait();
        write(source / "f02.bin", expected["f02.bin"] = bytes(5000, 1000));
        fs::remove(source / "f04.bin");
        expected.erase("f04.bin");
        reason = client.fail(*task);
        check(reason.starts_with("1 個項目無法上傳") && reason.contains("f04.bin（找不到檔案）"), "Unexpected text: " + reason);
        skip_problems(task);
        client.finish(*task);
        check(task->m_skipped == 1, "The number of skipped files is wrong.");
        check_copy(client, drive, expected);

        // Without its disk the whole task waits.
        task = client.upload(source);
        task->m_prepared.wait();
        fs::rename(source, directory.path / "unplugged");
        reason = client.fail(*task);
        check(reason.starts_with("無法讀取 " + lgo::path_utf8(source)), "Unexpected text: " + reason);
        check(!upload_can_skip(*task), "All files would be left out.");
        fs::rename(directory.path / "unplugged", source);
        retry_task(task);
        client.finish(*task);
        check_copy(client, drive, expected);

        // There is nothing left without the only file.
        lock = std::make_unique<lock_t>(source / "f05.bin");
        task = client.upload(source / "f05.bin");
        reason = client.fail(*task);
        check(reason.contains("正被其他程式使用") && !upload_can_skip(*task), "Unexpected text: " + reason);
        lock.reset();
        retry_task(task);
        client.finish(*task);
        std::println("PASS: files that are locked, changed or deleted do not stop an upload");
    }

    // `old` continues an upload that an older version of the program has begun.
    auto test_upload_changed(bool old) -> void
    {
        directory_t directory{"changed"};
        drive_t drive;
        const auto source = directory.path / "src";
        std::map<std::string, std::string> expected;
        for (unsigned i{}; i < 40; ++i)
            expected[std::format("{}f{:02}.bin", i % 3 ? "" : "sub/", i)] = bytes(1 + i * 700, i);
        // Only these can be compressed, which the server can see.
        for (const auto* name : {"late1.bin", "late2.bin", "late3.bin", "sub/late4.bin"})
            expected[name] = std::string(3 * span + 1, static_cast<char>('a' + expected.size() % 26));
        for (const auto& [name, data] : expected) write(source / lgo::utf8_path(name), data);
        const auto exists = [&](std::string_view name)
        {
            std::lock_guard lock{drive.mutex};
            return std::ranges::any_of(drive.blobs, [&](const auto& entry)
                { return json::parse(entry.second.name).value("name", "") == name; });
        };
        std::vector<fs::path> finished;
        {
            // Four files remain unfinished, while both folders exist already.
            drive.creating = "zstd";
            client_t client{drive};
            const auto task = old ? client.upload_old(source) : client.upload(source);
            const auto count = [&]
            {
                finished.clear();
                for (const auto& entity : task->m_entity_arr)
                    if (entity->m_type == "file" && upload_finished(*entity)) finished.push_back(lgo::utf8_path(entity->m_path_local));
                return finished.size();
            };
            client.until([&] { return exists("src") && exists("sub") && count() > 10; }, "first session");
            for (const auto until = clock_type::now() + 700ms; clock_type::now() < until;) client.frame();
            count();
            check(task->m_result == task_result_t::active && finished.size() <= 40, "The first session should not end.");
        }
        drive.creating.clear();
        write(source / "late1.bin", expected["late1.bin"] = bytes(7 * span, 500));
        write(source / "sub/late4.bin", expected["sub/late4.bin"] = bytes(span, 501));
        fs::remove(source / "late2.bin");
        expected.erase("late2.bin");
        fs::remove(finished[0]);
        write(finished[1], "changed after it was uploaded");
        write(source / "new.bin", "not part of this upload");
        {
            client_t client{drive};
            const auto task = client.restore<upload_task_t>();
            const auto reason = client.fail(*task);
            check(reason.starts_with("1 個項目無法上傳") && reason.contains("late2.bin（找不到檔案）"), "Unexpected text: " + reason);
            skip_problems(task);
            client.finish(*task);
            check(drive.updates >= 3, std::format("The folders were not written again: {} updates, {} conflicts.",
                drive.updates.load(), drive.conflicts.load()));
            check_copy(client, drive, expected);
        }
        std::println("PASS: an upload{} goes on although its files have changed", old ? " of an older version" : "");
    }

    auto test_foreign() -> void
    {
        directory_t directory{"foreign"};
        drive_t drive;
        client_t client{drive};
        write(directory.path / "file.bin", "data");
        const auto task = client.upload(directory.path / "file.bin");
        task->m_prepared.wait();
        const auto& id = static_cast<const upload_file_t&>(*task->m_entity_arr.front()).m_main_id;
        const auto owner = client.session->owner(id);
        const drive_t::blob_t other{owner, json{{"name", "file.bin"}, {"parent", "elsewhere"}}.dump(), "[]", json::object()};
        {
            std::lock_guard lock{drive.mutex};
            drive.blobs[id] = other;
        }
        client.fail(*task);
        retry_task(task);
        client.fail(*task);
        check(drive.blobs.at(id).name == other.name && drive.blobs.at(id).description == "[]",
              "A blob of somebody else was overwritten.");
        std::println("PASS: a blob that belongs to something else is never overwritten");
    }
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try
    {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        curl_global_init(CURL_GLOBAL_DEFAULT);
        const std::map<std::string, void (*)()> tests{
            {"names", test_names}, {"missing", test_missing}, {"refused", test_refused}, {"space", test_space},
            {"directory", test_directory}, {"stuck", test_stuck}, {"pause", test_pause_cancel}, {"restart", test_restart}, {"problems", test_upload_problems},
            {"changed", [] { test_upload_changed(false); }}, {"older", [] { test_upload_changed(true); }},
            {"foreign", test_foreign}};
        for (const auto& [name, run] : tests)
            if (argc < 2 || name == argv[1]) run();
        std::println("ALL TRANSFER ENGINE TESTS PASSED.");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::println("FAILED: {}", error.what());
        return 1;
    }
}
