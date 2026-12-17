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
import lgo.GUI.misc;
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

    class loopback_drive_mock_t
    {
        SOCKET m_listen{ INVALID_SOCKET };
        std::uint16_t m_port{};
        std::atomic_bool m_stop{ false };
        std::vector<std::thread> m_workers;

      public:
        std::mutex mutex;
        std::vector<nlohmann::json> patched_descriptions;
        std::vector<std::string> seen_requests;

        loopback_drive_mock_t()
        {
            m_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            check(m_listen != INVALID_SOCKET, "socket() failed.");
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            check(bind(m_listen, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "bind() failed.");
            int len{ sizeof(addr) };
            check(getsockname(m_listen, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "getsockname() failed.");
            m_port = ntohs(addr.sin_port);
            check(listen(m_listen, 16) == 0, "listen() failed.");
            for (int w = 0; w < 4; ++w)
                m_workers.emplace_back([this] { serve(); });
        }

        ~loopback_drive_mock_t()
        {
            m_stop = true;
            if (m_listen != INVALID_SOCKET)
            {
                closesocket(m_listen);
                m_listen = INVALID_SOCKET;
            }
            for (auto& t : m_workers)
                if (t.joinable()) t.join();
        }

        auto host() const -> std::string
        {
            return "http://127.0.0.1:" + std::to_string(m_port);
        }

      private:
        static auto ascii_lower(std::string_view input) -> std::string
        {
            std::string out{ input };
            for (char& ch : out)
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            return out;
        }

        auto serve() -> void
        {
            while (!m_stop)
            {
                SOCKET client{ accept(m_listen, nullptr, nullptr) };
                if (client == INVALID_SOCKET) break;
                handle_client(client);
                shutdown(client, SD_BOTH);
                closesocket(client);
            }
        }

        auto handle_client(SOCKET client) -> void
        {
            DWORD timeout_ms{ 5000 };
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
            std::string buffer;
            while (!m_stop)
            {
                std::size_t header_end{ std::string::npos };
                std::size_t content_len{};
                bool want_close{ false };
                bool sent_continue{ false };
                bool broken{ false };

                while (!m_stop)
                {
                    header_end = buffer.find("\r\n\r\n");
                    if (header_end != std::string::npos)
                    {
                        const auto lower{ ascii_lower(std::string_view{ buffer.data(), header_end }) };
                        if (!sent_continue && lower.find("expect: 100-continue") != std::string::npos)
                        {
                            constexpr std::string_view cont{ "HTTP/1.1 100 Continue\r\n\r\n" };
                            send(client, cont.data(), static_cast<int>(cont.size()), 0);
                            sent_continue = true;
                        }
                        content_len = 0;
                        if (const auto pos{ lower.find("content-length:") }; pos != std::string::npos)
                        {
                            auto p{ pos + 15 };
                            while (p < lower.size() && (lower[p] == ' ' || lower[p] == '\t')) ++p;
                            std::from_chars(lower.data() + p, lower.data() + lower.size(), content_len);
                        }
                        if (lower.find("connection: close") != std::string::npos)
                            want_close = true;
                        if (buffer.size() >= header_end + 4 + content_len)
                            break;
                    }
                    char buf[8192];
                    const int n{ recv(client, buf, sizeof(buf), 0) };
                    if (n <= 0)
                    {
                        broken = true;
                        break;
                    }
                    buffer.append(buf, static_cast<std::size_t>(n));
                }
                if (broken || header_end == std::string::npos)
                    break;

                const std::size_t frame_len{ header_end + 4 + content_len };
                const std::string raw{ buffer.substr(0, frame_len) };
                buffer.erase(0, frame_len);

                const std::string_view head{ raw.data(), header_end };
                const std::string body{ raw.substr(header_end + 4, content_len) };
                {
                    const auto line_end{ head.find("\r\n") };
                    std::lock_guard lock{ mutex };
                    seen_requests.emplace_back(head.substr(0, line_end));
                }
                std::string resp_body;
                if (head.starts_with("POST "))
                {
                    resp_body = R"({"access_token":"dummy-token","token_type":"Bearer","expires_in":3600})";
                }
                else if (head.starts_with("GET "))
                {
                    resp_body = nlohmann::json{
                        { "id", "root_folder_id" },
                        { "name", nlohmann::json{
                            { "name", "root" },
                            { "parent", "null" },
                            { "parent_account", "null" },
                            { "next", "null" },
                            { "next_account", "null" }
                        }.dump() },
                        { "description", nlohmann::json::array().dump() }
                    }.dump();
                }
                else if (head.starts_with("PATCH "))
                {
                    bool recorded{};
                    try
                    {
                        const auto direct = nlohmann::json::parse(body);
                        if (direct.contains("description"))
                        {
                            std::lock_guard lock{ mutex };
                            patched_descriptions.push_back(
                                nlohmann::json::parse(direct.at("description").get<std::string>()));
                            recorded = true;
                        }
                    }
                    catch (...) {}
                    if (!recorded)
                    {
                        for (std::size_t i{}; i < body.size(); ++i)
                        {
                            if (body[i] != '{') continue;
                            try
                            {
                                const auto candidate = nlohmann::json::parse(body.substr(i, body.find("\r\n--", i) - i));
                                if (candidate.contains("description"))
                                {
                                    std::lock_guard lock{ mutex };
                                    patched_descriptions.push_back(
                                        nlohmann::json::parse(candidate.at("description").get<std::string>()));
                                    break;
                                }
                            }
                            catch (...) {}
                        }
                    }
                    resp_body = nlohmann::json{ { "id", "root_folder_id" } }.dump();
                }
                else
                {
                    resp_body = nlohmann::json::object().dump();
                }

                const std::string reply{
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: " +
                    std::string{ want_close ? "close" : "keep-alive" } +
                    "\r\nContent-Length: " + std::to_string(resp_body.size()) + "\r\n\r\n" + resp_body
                };
                std::size_t sent{};
                while (sent < reply.size())
                {
                    const int s{ send(client, reply.data() + sent, static_cast<int>(reply.size() - sent), 0) };
                    if (s <= 0)
                    {
                        broken = true;
                        break;
                    }
                    sent += static_cast<std::size_t>(s);
                }
                if (broken || want_close) break;
            }
        }
    };

    auto test_drop_planner_and_mixed_batch_publish() -> void
    {
        temp_scope_t scope{ "stage5_suite1" };
        test_hooks_reset_t hooks;

        const auto folder{ scope.root / "drop_dir" };
        const auto nested_sub{ folder / "sub" };
        std::filesystem::create_directories(nested_sub);
        const auto file_a{ scope.root / "alpha.txt" };
        const auto file_nested{ nested_sub / "deep.dat" };
        const auto file_b{ scope.root / "beta.bin" };
        {
            std::ofstream{ file_a, std::ios::binary } << "hello";
            std::ofstream{ file_nested, std::ios::binary } << "nested";
            std::ofstream{ file_b, std::ios::binary } << "world";
        }

        std::vector<std::string> raw_drops{
            lgo::path_utf8(file_nested), // child before parent -> should be deduplicated by depth sort
            lgo::path_utf8(file_a),
            lgo::path_utf8(folder),
            lgo::path_utf8(file_a), // duplicate
            lgo::path_utf8(scope.root / "missing_file.xyz"),
            lgo::path_utf8(file_b),
        };

        std::error_code sym_ec;
        const auto sym_path{ scope.root / "sym_alpha.txt" };
        std::filesystem::create_symlink(file_a, sym_path, sym_ec);
        const bool symlink_created{ !sym_ec };
        if (symlink_created)
            raw_drops.push_back(lgo::path_utf8(sym_path));

        // Create a real Windows NTFS directory junction (works without admin elevation).
        const auto outside_dir{ scope.root / "outside_target" };
        std::filesystem::create_directories(outside_dir);
        std::ofstream{ outside_dir / "secret.txt", std::ios::binary } << "outside";
        const auto junction_path{ scope.root / "dir_junction" };
        const std::wstring mklink_cmd{
            L"cmd.exe /c mklink /J \"" + junction_path.wstring() + L"\" \"" + outside_dir.wstring() + L"\"" };
        _wsystem(mklink_cmd.c_str());
        std::error_code jec;
        const bool junction_created{ lgo::is_reparse_or_symlink(junction_path, jec) && !jec };
        check(junction_created, "Expected real Windows NTFS junction to be detected by lgo::is_reparse_or_symlink.");
        raw_drops.push_back(lgo::path_utf8(junction_path));

        // Direct single-item preparation/retry entry points must reject junction/reparse roots specifically.
        {
            upload_task_t root_check_task;
            bool folder_threw{ false };
            try { folder_upload(nullptr, &root_check_task, junction_path, &root_check_task.m_pos); }
            catch (const std::exception& e)
            {
                folder_threw = std::string_view{ e.what() }.find("symlink or reparse point") != std::string_view::npos;
            }
            check(folder_threw, "folder_upload must refuse a Windows NTFS junction root via reparse check.");

            bool file_threw{ false };
            try { file_upload(nullptr, &root_check_task, junction_path, &root_check_task.m_pos); }
            catch (const std::exception& e)
            {
                file_threw = std::string_view{ e.what() }.find("symlink or reparse point") != std::string_view::npos;
            }
            check(file_threw, "file_upload must refuse a Windows NTFS junction root via reparse check.");
        }

        const auto plan{ plan_upload_drop(raw_drops) };
        check(plan.accepted_paths.size() == 3, "Expected 3 accepted top-level drop items.");
        check(plan.skipped_nonexistent == 1, "Expected 1 nonexistent drop skipped.");
        check(plan.skipped_duplicates == 2, "Expected 2 duplicates/nested overlaps skipped.");
        check(plan.skipped_symlinks == (symlink_created ? 2u : 1u),
              "Expected symlink and Windows junction drops to be skipped.");

        // Mixed-batch publish check: only top-level indices (0 and 2) may publish to parent folder,
        // NOT index 1 (nested child inside dropped folder).
        loopback_drive_mock_t server;
        google_easy_t::set_api_host_for_test(server.host());
        google_account_t::set_token_endpoint_for_test(server.host() + "/token");

        auto acct{ std::make_shared<google_account_t>("sa-test@example.com", generate_rsa_pem()) };
        auto session{ std::make_shared<storage_session_t>() };
        session->root = "root_folder_id";
        session->account = acct;
        session->accounts["sa-test@example.com"] = acct;
        session->remember("root_folder_id", "sa-test@example.com", "folder");
        session->remember("folder_root_id", "sa-test@example.com", "folder");
        session->remember("nested_child_id", "sa-test@example.com", "file");
        session->remember("top_file_id", "sa-test@example.com", "file");

        load_state_t state;
        state.m_session = session;

        auto task{ std::make_shared<upload_task_t>() };
        task->m_state = &state;
        task->m_session = session;
        task->m_type = "upload";
        task->m_is_batch = true;
        task->m_name = "mixed";
        task->m_pos.m_main_id = "root_folder_id";

        auto f_dir{ std::make_shared<upload_folder_t>() };
        f_dir->m_task = task.get();
        f_dir->m_type = "folder";
        f_dir->m_name = "drop_dir";
        f_dir->m_main_id = "folder_root_id";
        f_dir->m_load_end = true;

        auto f_child{ std::make_shared<upload_file_t>() };
        f_child->m_task = task.get();
        f_child->m_parent = f_dir.get();
        f_child->m_type = "file";
        f_child->m_name = "deep.dat";
        f_child->m_main_id = "nested_child_id";
        f_child->m_load_end = true;
        f_dir->m_entity_arr.push_back(1);
        f_dir->m_entity_load_end.push_back(true);
        f_dir->m_folder_load_end_progress = 1;

        auto f_top{ std::make_shared<upload_file_t>() };
        f_top->m_task = task.get();
        f_top->m_parent = &task->m_pos;
        f_top->m_type = "file";
        f_top->m_name = "alpha.txt";
        f_top->m_main_id = "top_file_id";
        f_top->m_load_end = true;

        task->m_entity_arr = { f_dir, f_child, f_top };
        task->m_top_level_indices = { 0, 2 };
        task->m_begin_progress = task->m_entity_arr.end();
        task->m_end_progress = task->m_entity_arr.begin();

        upload_complete(task->m_entity_arr.front().get());
        check(task->m_linked.valid(), "Mixed-batch upload_complete must schedule publication.");
        task->m_linked.get();
        acct->stop();

        std::lock_guard lock{ server.mutex };
        if (server.patched_descriptions.size() != 1)
        {
            std::string reqs;
            for (const auto& r : server.seen_requests) reqs += r + "; ";
            throw std::runtime_error{ "Expected 1 parent folder publication PATCH (saw " +
                std::to_string(server.patched_descriptions.size()) + ", reqs: " + reqs + ")." };
        }
        const auto& desc{ server.patched_descriptions.front() };
        check(desc.is_array() && desc.size() == 2, "Published root must contain only 2 top-level entries.");
        std::vector<std::string> published_ids;
        for (const auto& item : desc) published_ids.push_back(item.at("id").get<std::string>());
        check(std::ranges::find(published_ids, "folder_root_id") != published_ids.end(),
              "Top-level folder must be published.");
        check(std::ranges::find(published_ids, "top_file_id") != published_ids.end(),
              "Top-level file must be published.");
        check(std::ranges::find(published_ids, "nested_child_id") == published_ids.end(),
              "Nested child inside dropped folder must NOT be published at parent level.");
    }

    auto test_search_and_shortcuts() -> void
    {
        const std::vector<directory_entry_info_t> entries{
            { 0, "id0", "readme_Doc.md", "file", 100 },
            { 1, "id1", "2026年度報告", "folder", 0 },
            { 2, "id2", "Docs", "folder", 0 },
            { 3, "id3", "doc_財務報告.pdf", "file", 500 },
        };

        const auto all{ filter_directory_entries(entries, "") };
        check(all.size() == 4, "Empty query must keep all entries.");
        check(all[0].type == "folder" && all[1].type == "folder", "Folders must sort first.");
        check(all[0].id == "id1" && all[1].id == "id2", "Relative order within folders must stay stable.");

        const auto doc_hits{ filter_directory_entries(entries, "DOC") };
        check(doc_hits.size() == 3, "Case-insensitive 'DOC' must match folder and 2 files.");
        check(doc_hits[0].id == "id2", "Matching folder must still sort before matching files.");

        const auto cjk_hits{ filter_directory_entries(entries, "報告") };
        check(cjk_hits.size() == 2 && cjk_hits[0].id == "id1" && cjk_hits[1].id == "id3",
              "CJK query must match both folder and file with folders first.");

        const shortcut_keycodes_t keys{ 256, 294, 70, 85, 86, 261, 259, 265, 264, 257, 335 };
        check(dispatch_shortcut({ .modal_open = true, .key = keys.f5 }, keys) == shortcut_action_t::none,
              "Modal dialog must block F5.");
        check(dispatch_shortcut({ .text_input_focused = true, .key = keys.del_key }, keys) == shortcut_action_t::none,
              "Text input focus must block Del shortcut.");
        check(dispatch_shortcut({ .text_input_focused = true, .key = keys.backspace }, keys) == shortcut_action_t::none,
              "Text input focus must block Backspace navigation.");
        check(dispatch_shortcut({ .text_input_focused = true, .ctrl = true, .key = keys.v_key }, keys) == shortcut_action_t::none,
              "Text input focus must let input handle Ctrl+V itself.");
        check(dispatch_shortcut({ .is_repeat = true, .key = keys.f5 }, keys) == shortcut_action_t::none,
              "Repeat F5 must be suppressed.");
        check(dispatch_shortcut({ .is_repeat = true, .key = keys.down }, keys) == shortcut_action_t::move_selection_down,
              "Repeat Down arrow must still navigate.");
        check(dispatch_shortcut({ .ctrl = true, .key = keys.f_key }, keys) == shortcut_action_t::focus_search,
              "Ctrl+F must focus search.");
        check(dispatch_shortcut({ .key = keys.u_key }, keys) == shortcut_action_t::upload_prompt,
              "U must trigger upload.");
        check(dispatch_shortcut({ .key = keys.f_key }, keys) == shortcut_action_t::new_folder_prompt,
              "F must trigger new folder.");
        check(dispatch_shortcut({ .ctrl = true, .key = keys.v_key }, keys) == shortcut_action_t::paste_items,
              "Ctrl+V outside input must paste.");
        check(dispatch_shortcut({ .key = keys.enter }, keys) == shortcut_action_t::activate_selected,
              "Enter must activate selected item.");
    }

    auto test_batch_controls_and_sa_presets() -> void
    {
        load_state_t state;
        auto running{ std::make_shared<upload_task_t>() };
        running->m_result = task_result_t::active;
        auto already_paused{ std::make_shared<upload_task_t>() };
        already_paused->m_result = task_result_t::active;
        already_paused->m_control->pause(true);
        auto cancelling{ std::make_shared<upload_task_t>() };
        cancelling->m_result = task_result_t::active;
        cancelling->m_control->cancel();
        state.m_task_list = { running, already_paused, cancelling };

        auto done{ std::make_shared<upload_task_t>() };
        done->m_result = task_result_t::completed;
        auto canceled_done{ std::make_shared<upload_task_t>() };
        canceled_done->m_result = task_result_t::cancelled;
        auto failed{ std::make_shared<upload_task_t>() };
        failed->m_result = task_result_t::failed;
        state.m_finished_tasks = { done, canceled_done, failed };

        check(batch_pause_all(state) == 1, "Only 1 unpaused active task should be newly paused.");
        check(running->m_control->user_paused && already_paused->m_control->user_paused,
              "Both active tasks must be user_paused.");
        check(batch_resume_all(state) == 2, "Both user-paused active tasks must resume.");
        check(!running->m_control->user_paused && !already_paused->m_control->user_paused,
              "Resumed tasks must clear user_paused.");

        check(batch_clear_completed(state) == 2, "Completed and cancelled tasks must be dismissed.");
        check(done->m_dismissed && canceled_done->m_dismissed, "Done/cancelled must be dismissed.");
        check(!failed->m_dismissed, "Failed tasks must stay visible for retry.");

        auto newly_cancelled_done{ std::make_shared<upload_task_t>() };
        newly_cancelled_done->m_result = task_result_t::cancelled;
        state.m_finished_tasks.push_back(newly_cancelled_done);
        running->m_control->pause(true);
        check(batch_cancel_all(state) == 3, "All active/paused/cancelling tasks in task list must be cancelled.");
        check(running->m_control->cancelled && already_paused->m_control->cancelled &&
                  cancelling->m_control->cancelled &&
                  running->m_dismissed && already_paused->m_dismissed && cancelling->m_dismissed &&
                  newly_cancelled_done->m_dismissed,
              "batch_cancel_all must cancel & dismiss active tasks and clear finished cancelled rows.");

        const auto presets{ sa_preset_counts() };
        check((presets == std::array<std::size_t, 3>{ 5, 10, 25 }), "SA presets must be 5/10/25.");
        check((sa_preset_project_counts(5) == std::vector<std::size_t>{ 5 }), "5 SA -> 1 project of 5.");
        check((sa_preset_project_counts(10) == std::vector<std::size_t>{ 5, 5 }), "10 SA -> 2 projects of 5.");
        check((sa_preset_project_counts(25) == std::vector<std::size_t>{ 5, 5, 5, 5, 5 }),
              "25 SA -> 5 projects of 5.");
        check(sa_preset_project_counts(0).empty(), "0 SA -> empty counts.");
        const auto clamped{ sa_preset_project_counts(999, 5, 20) };
        check(clamped.size() == 20 && std::accumulate(clamped.begin(), clamped.end(), std::size_t{}) == 100,
              "Exceeding project limit must clamp cleanly.");
    }

    auto test_telemetry_and_privacy() -> void
    {
        telemetry_sampler_t sampler{ 0.35 };
        const auto t0{ std::chrono::steady_clock::now() };
        telemetry_input_t in{};
        in.active_tasks = 2;
        in.paused_tasks = 1;
        in.failed_tasks = 1;
        in.pending_parts = 7;
        in.active_workers = 4;
        in.worker_limit = 16;
        in.healthy_accounts = 9;
        in.total_accounts = 10;
        in.cooldown_accounts = 1;
        in.queue_size = 42;

        const auto s0{ sampler.sample(t0, in) };
        check(s0.upload_mb_s == 0.0 && s0.download_mb_s == 0.0, "Initial sample rates must be 0.");

        in.upload_bytes_total = 10'000'000;
        in.download_bytes_total = 4'000'000;
        const auto s_zero_dt{ sampler.sample(t0, in) };
        check(s_zero_dt.upload_mb_s == 0.0 && s_zero_dt.download_mb_s == 0.0, "dt=0 must not divide by zero.");

        const auto s1{ sampler.sample(t0 + std::chrono::seconds{ 1 }, in) };
        check(std::abs(s1.upload_mb_s - 3.5) < 1e-6 && std::abs(s1.download_mb_s - 1.4) < 1e-6,
              "1s EMA step must compute alpha * rate.");

        in.upload_bytes_total = 20'000'000;
        in.download_bytes_total = 8'000'000;
        const auto s2{ sampler.sample(t0 + std::chrono::seconds{ 2 }, in) };
        check(std::abs(s2.upload_mb_s - 5.775) < 1e-6, "2nd EMA step must accumulate smoothly.");

        in.upload_bytes_total = 5'000'000; // counter reset simulation -> must not underflow
        const auto s3{ sampler.sample(t0 + std::chrono::seconds{ 3 }, in) };
        check(std::isfinite(s3.upload_mb_s) && s3.upload_mb_s < 4.0, "Counter reset must clamp delta to 0.");

        storage_session_t session;
        session.root_account = "root-only@root-proj.iam.gserviceaccount.com";
        const std::string canary_sa{ "secret-sa@secret-proj.iam.gserviceaccount.com" };
        const std::string cooled_sa{ "sa2@proj-stage5-b.iam.gserviceaccount.com" };
        const std::string canary_token{ "ya29.secret_oauth_token" };
        const std::string canary_file_id{ "canary_file_id_12345" };
        const std::string canary_path{ R"(C:\Users\SecretUser\report.pdf)" };
        session.accounts[canary_sa] = {};
        session.accounts[cooled_sa] = {};
        google_rate_limiter_t::instance().record_rate_limit(
            "proj-stage5-b.iam.gserviceaccount.com", cooled_sa, std::chrono::seconds{ 5 }, true);
        load_state_t load_state;
        const auto collected{ collect_telemetry_input(load_state, &session, 3, 16, 15) };
        check(collected.total_accounts == 2 && collected.healthy_accounts == 1 && collected.cooldown_accounts == 1,
              "Session per-project SA health must reflect cooled second project independently of root_account.");

        // Verify exact constexpr sRGB-to-linear precision for dark slate shades (#0D1117 vs #161B22 vs #21262D vs #30363D).
        check(std::abs(lgo::srgb_channel_to_linear(13) - 0.0040248f) < 1e-4f, "sRGB 13 linear accuracy check.");
        check(std::abs(lgo::srgb_channel_to_linear(22) - 0.0080232f) < 1e-4f, "sRGB 22 linear accuracy check.");
        check(lgo::srgb_channel_to_linear(22) > lgo::srgb_channel_to_linear(13) * 1.8f,
              "Dark slate shades must remain clearly distinct.");

        // Verify redact_sensitive_text removes emails, file paths, and tokens.
        const std::string raw_err{
            "Cannot read " + canary_path + " or key/" + canary_sa + " with Bearer " + canary_token };
        const auto clean_err{ redact_sensitive_text(raw_err) };
        for (const auto& forbidden : { canary_sa, canary_token, canary_path,
                                       std::string{ "gserviceaccount.com" } })
        {
            check(clean_err.find(forbidden) == std::string::npos,
                  "redact_sensitive_text leaked sensitive token, email, or path.");
        }

        // Multi-line PEM block must redact the entire body, not just the header word.
        const std::string pem_err{
            "Bad key:\n-----BEGIN PRIVATE KEY-----\nMIIEvQIBADANBgkqhkiG9w0BAQ==\n-----END PRIVATE KEY-----\ndone" };
        const auto clean_pem{ redact_sensitive_text(pem_err) };
        check(clean_pem.find("MIIEvQIBADANBgkqhkiG9w0BAQ==") == std::string::npos &&
                  clean_pem.find("END PRIVATE KEY") == std::string::npos &&
                  clean_pem.find("done") != std::string::npos,
              "redact_sensitive_text must scrub complete multi-line PEM blocks.");

        // Spaced Windows & relative secret paths must redact through spaces without stripping trailing clause text.
        const std::string spaced_err{
            R"(Cannot read C:\Users\Alice Smith\My Secrets\client.json: denied ("key/my dir/sa key.json"))" };
        const auto clean_spaced{ redact_sensitive_text(spaced_err) };
        check(clean_spaced.find("Alice Smith") == std::string::npos &&
                  clean_spaced.find("My Secrets") == std::string::npos &&
                  clean_spaced.find("sa key.json") == std::string::npos &&
                  clean_spaced.find(": denied") != std::string::npos,
              "redact_sensitive_text must scrub spaced paths completely.");

        // Embedded query parameter & URL path tokens must be redacted while preserving surrounding structure.
        const std::string query_err{
            "GET https://example.test/cb?access_token=ya29.secret_tok&refresh_token=1//ref_tok&ok=1" };
        const auto clean_query{ redact_sensitive_text(query_err) };
        check(clean_query.find("ya29.") == std::string::npos &&
                  clean_query.find("secret_tok") == std::string::npos &&
                  clean_query.find("1//") == std::string::npos &&
                  clean_query.find("ref_tok") == std::string::npos &&
                  clean_query.find("access_token=") != std::string::npos &&
                  clean_query.find("&ok=1") != std::string::npos,
              "redact_sensitive_text must scrub embedded query tokens.");

        const std::string url_path_err{
            "GET https://api.example.test/v1/ya29.path_secret/items and /1//path_ref/ok" };
        const auto clean_url_path{ redact_sensitive_text(url_path_err) };
        check(clean_url_path.find("ya29.") == std::string::npos &&
                  clean_url_path.find("path_secret") == std::string::npos &&
                  clean_url_path.find("1//") == std::string::npos &&
                  clean_url_path.find("path_ref") == std::string::npos &&
                  clean_url_path.find("/items") != std::string::npos &&
                  clean_url_path.find("/ok") != std::string::npos,
              "redact_sensitive_text must scrub embedded URL path tokens.");

        // Parenthesized Windows path must redact completely across "(x86)" while preserving outer parens/clause.
        const std::string paren_path_err{
            R"(Open (C:\Program Files (x86)\My App\secret.json): denied)" };
        const auto clean_paren_path{ redact_sensitive_text(paren_path_err) };
        check(clean_paren_path.find("Program Files") == std::string::npos &&
                  clean_paren_path.find("x86") == std::string::npos &&
                  clean_paren_path.find("My App") == std::string::npos &&
                  clean_paren_path.find("secret.json") == std::string::npos &&
                  clean_paren_path.find("Open (") != std::string::npos &&
                  clean_paren_path.find("): denied") != std::string::npos,
              "redact_sensitive_text must scrub parenthesized Windows paths completely.");

        // Parenthesized Windows path with legal punctuation (comma/space) inside parens must not leak tail.
        const std::string paren_comma_path_err{
            R"(Open (C:\Program Files (Corp, Inc)\secret.json): denied)" };
        const auto clean_paren_comma{ redact_sensitive_text(paren_comma_path_err) };
        check(clean_paren_comma.find("Program Files") == std::string::npos &&
                  clean_paren_comma.find("Corp") == std::string::npos &&
                  clean_paren_comma.find("Inc") == std::string::npos &&
                  clean_paren_comma.find("secret.json") == std::string::npos &&
                  clean_paren_comma.find("Open (") != std::string::npos &&
                  clean_paren_comma.find("): denied") != std::string::npos,
              "redact_sensitive_text must scrub parenthesized comma Windows paths completely.");

        // Unquoted Windows path containing a legal apostrophe/single-quote must not truncate early.
        const std::string apos_path_err{
            R"(Open (C:\Program Files (O'Brien)\secret.json): denied)" };
        const auto clean_apos_path{ redact_sensitive_text(apos_path_err) };
        check(clean_apos_path.find("Program Files") == std::string::npos &&
                  clean_apos_path.find("O'Brien") == std::string::npos &&
                  clean_apos_path.find("Brien") == std::string::npos &&
                  clean_apos_path.find("secret.json") == std::string::npos &&
                  clean_apos_path.find("Open (") != std::string::npos &&
                  clean_apos_path.find("): denied") != std::string::npos,
              "redact_sensitive_text must scrub apostrophe Windows paths completely.");

        // Unquoted Windows paths containing balanced square brackets must not truncate early.
        const std::string bracket_in_parens_err{
            R"(Open (C:\Users\[Team]\O'Brien\secret.json): denied)" };
        const auto clean_bracket_in_parens{ redact_sensitive_text(bracket_in_parens_err) };
        check(clean_bracket_in_parens.find("Users") == std::string::npos &&
                  clean_bracket_in_parens.find("Team") == std::string::npos &&
                  clean_bracket_in_parens.find("O'Brien") == std::string::npos &&
                  clean_bracket_in_parens.find("Brien") == std::string::npos &&
                  clean_bracket_in_parens.find("secret.json") == std::string::npos &&
                  clean_bracket_in_parens.find("Open (") != std::string::npos &&
                  clean_bracket_in_parens.find("): denied") != std::string::npos,
              "redact_sensitive_text must scrub bracketed Windows paths inside parens completely.");

        const std::string wrapped_brackets_err{
            R"(Error [C:\Users\[Team]\O'Brien\secret.json]: denied)" };
        const auto clean_wrapped_brackets{ redact_sensitive_text(wrapped_brackets_err) };
        check(clean_wrapped_brackets.find("Users") == std::string::npos &&
                  clean_wrapped_brackets.find("Team") == std::string::npos &&
                  clean_wrapped_brackets.find("O'Brien") == std::string::npos &&
                  clean_wrapped_brackets.find("secret.json") == std::string::npos &&
                  clean_wrapped_brackets.find("Error [") != std::string::npos &&
                  clean_wrapped_brackets.find("]: denied") != std::string::npos,
              "redact_sensitive_text must preserve outer square brackets around paths.");

        // Comma followed by balanced brackets/parens inside path must keep scanning; trailing prose comma must stop.
        const std::string comma_bracket_path_err{
            R"(Open (C:\Users\Last, [Team]\O'Brien\secret.json): denied)" };
        const auto clean_comma_bracket{ redact_sensitive_text(comma_bracket_path_err) };
        check(clean_comma_bracket.find("Users") == std::string::npos &&
                  clean_comma_bracket.find("Last") == std::string::npos &&
                  clean_comma_bracket.find("Team") == std::string::npos &&
                  clean_comma_bracket.find("O'Brien") == std::string::npos &&
                  clean_comma_bracket.find("Brien") == std::string::npos &&
                  clean_comma_bracket.find("secret.json") == std::string::npos &&
                  clean_comma_bracket.find("Open (") != std::string::npos &&
                  clean_comma_bracket.find("): denied") != std::string::npos,
              "redact_sensitive_text must scrub comma+bracket Windows paths completely.");

        const std::string comma_paren_path_err{
            R"(Open (C:\Users\Last, (Corp, Inc)\O'Brien\secret.json): denied)" };
        const auto clean_comma_paren{ redact_sensitive_text(comma_paren_path_err) };
        check(clean_comma_paren.find("Users") == std::string::npos &&
                  clean_comma_paren.find("Last") == std::string::npos &&
                  clean_comma_paren.find("Corp") == std::string::npos &&
                  clean_comma_paren.find("Inc") == std::string::npos &&
                  clean_comma_paren.find("O'Brien") == std::string::npos &&
                  clean_comma_paren.find("secret.json") == std::string::npos &&
                  clean_comma_paren.find("Open (") != std::string::npos &&
                  clean_comma_paren.find("): denied") != std::string::npos,
              "redact_sensitive_text must scrub comma+paren Windows paths completely.");

        const std::string trailing_comma_prose_err{
            R"(Open (C:\foo\bar, baz): denied)" };
        const auto clean_trailing_comma{ redact_sensitive_text(trailing_comma_prose_err) };
        check(clean_trailing_comma.find("foo") == std::string::npos &&
                  clean_trailing_comma.find("bar") == std::string::npos &&
                  clean_trailing_comma.find(", baz): denied") != std::string::npos,
              "redact_sensitive_text must stop before trailing comma+prose.");

        const std::string comma_sep_in_brackets_err{
            R"(Open (C:\Users\Last, [Team\O'Brien] secret.json): denied)" };
        const auto clean_comma_sep_brackets{ redact_sensitive_text(comma_sep_in_brackets_err) };
        check(clean_comma_sep_brackets.find("Users") == std::string::npos &&
                  clean_comma_sep_brackets.find("Last") == std::string::npos &&
                  clean_comma_sep_brackets.find("Team") == std::string::npos &&
                  clean_comma_sep_brackets.find("O'Brien") == std::string::npos &&
                  clean_comma_sep_brackets.find("Brien") == std::string::npos &&
                  clean_comma_sep_brackets.find("secret.json") == std::string::npos &&
                  clean_comma_sep_brackets.find("Open (") != std::string::npos &&
                  clean_comma_sep_brackets.find("): denied") != std::string::npos,
              "redact_sensitive_text must scrub path with separator inside brackets after comma.");

        const std::string trailing_comma_brackets_err{
            R"(Open (C:\foo\bar, [baz]): denied)" };
        const auto clean_trailing_brackets{ redact_sensitive_text(trailing_comma_brackets_err) };
        check(clean_trailing_brackets.find("foo") == std::string::npos &&
                  clean_trailing_brackets.find("bar") == std::string::npos &&
                  clean_trailing_brackets.find(", [baz]): denied") != std::string::npos,
              "redact_sensitive_text must stop before trailing comma+[prose] without separator.");

        {
            storage_session_t sess;
            std::vector<std::shared_ptr<blob_queue_t>> gq, lq;
            sess.snapshot_queues(gq, lq);
            check(!sess.queue_for("none@example.com", true) && !sess.primary_queue() &&
                      gq.empty() && lq.empty() && !sess.clearing.load(),
                  "Empty storage_session_t thread-safe accessors must return null/empty.");
        }

        {
            temp_scope_t ck_scope{ "stage5_clear_ckpt" };
            const std::string space_id{ "space-5h6-test" };
            const std::set<std::string> accs{ "sa-a@proj.iam.gserviceaccount.com" };
            const auto marker = std::filesystem::path{ "clear." + storage_digest(space_id) };

            std::atomic_bool close_flag{ false };
            storage_runtime_t rt{ &close_flag };
            std::string prepared_cid, prep_err;
            check(!rt.prepare_clear_checkpoint(space_id, accs, std::nullopt, prepared_cid, prep_err, true) &&
                      !std::filesystem::exists(marker),
                  "prepare_clear_checkpoint(require_existing=true) must fail without creating marker.");

            storage_atomic_write(marker, nlohmann::json{
                { "accounts", { "sa-a@proj.iam.gserviceaccount.com" } },
                { "space_id", "" },
                { "clear_id", "cid-1" } }.dump());
            const auto empty_space = storage_inspect_clear_checkpoint(space_id, accs);
            check(empty_space.exists && !empty_space.valid,
                  "Checkpoint with explicit empty space_id must be rejected.");

            storage_atomic_write(marker, nlohmann::json{
                { "accounts", { "sa-a@proj.iam.gserviceaccount.com" } },
                { "space_id", space_id },
                { "clear_id", "" } }.dump());
            const auto empty_cid = storage_inspect_clear_checkpoint(space_id, accs);
            check(empty_cid.exists && !empty_cid.valid,
                  "Checkpoint with explicit empty clear_id must be rejected.");

            storage_atomic_write(marker, nlohmann::json{
                { "accounts", { "sa-a@proj.iam.gserviceaccount.com" } },
                { "space_id", space_id },
                { "clear_id", "cid-cancelled" },
                { "user_cancelled", true } }.dump());
            check(!rt.prepare_clear_checkpoint(space_id, accs, std::nullopt, prepared_cid, prep_err, true),
                  "prepare_clear_checkpoint(require_existing=true) must reject user_cancelled checkpoint.");

            storage_atomic_write(marker, nlohmann::json{
                { "accounts", { "sa-a@proj.iam.gserviceaccount.com" } },
                { "space_id", space_id },
                { "clear_id", "cid-ok" } }.dump());
            const auto ok_ck = storage_inspect_clear_checkpoint(space_id, accs);
            check(ok_ck.exists && ok_ck.valid && ok_ck.accounts_match &&
                      ok_ck.clear_id == "cid-ok" && ok_ck.snapshot.is_object(),
                  "Valid checkpoint must pass validation and expose snapshot.");

            std::string cancel_err;
            check(!rt.mark_clear_user_cancelled(space_id, "", accs, cancel_err) && !cancel_err.empty(),
                  "mark_clear_user_cancelled must reject empty expected_clear_id.");
            check(rt.mark_clear_user_cancelled(space_id, "wrong-cid", accs, cancel_err),
                  "mark_clear_user_cancelled mismatch should be a safe no-op.");
            const auto untouched = storage_inspect_clear_checkpoint(space_id, accs);
            check(!untouched.user_cancelled,
                  "Mismatched mark_clear_user_cancelled must not modify checkpoint.");
        }

        const auto formatted{ format_telemetry_strip(s2) };
        check(formatted.find("MB/s") != std::string::npos &&
                  formatted.find("Worker:") != std::string::npos &&
                  formatted.find("SA:") != std::string::npos &&
                  formatted.find("Reserve:") != std::string::npos,
              "Telemetry strip must contain rate, worker, SA, and reserve fields.");
        for (const auto& forbidden : { canary_sa, canary_token, canary_file_id, canary_path,
                                       std::string{ "gserviceaccount.com" }, std::string{ "BEGIN PRIVATE KEY" } })
        {
            check(formatted.find(forbidden) == std::string::npos,
                  "Telemetry strip leaked sensitive identifier or path.");
        }
    }
} // namespace

auto main() -> int
{
    try
    {
        wsa_guard_t wsa;
        test_drop_planner_and_mixed_batch_publish();
        test_search_and_shortcuts();
        test_batch_controls_and_sa_presets();
        test_telemetry_and_privacy();
        std::cout << "stage5-ux-telemetry: all 4 test suites passed.\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "stage5-ux-telemetry FAILED: " << error.what() << "\n";
        return 1;
    }
}
