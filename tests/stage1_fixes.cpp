#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <nlohmann/json.hpp>

import std;
import external.curl;
import lgo.io;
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

    auto wait_until(std::chrono::milliseconds timeout, const std::function<bool()>& pred) -> bool
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds{ 15 });
        }
        return pred();
    }

    auto test_batch_upload_and_prep_queue() -> void
    {
        temp_scope_t scope{ "lgo_stage1_batch" };
        std::filesystem::create_directories("blob_queue");
        std::filesystem::create_directories("batch_files");
        std::filesystem::create_directories("roots");
        storage_atomic_write("roots/batch", "root-id");

        std::vector<std::string> paths;
        std::uint64_t expected_bytes{};
        paths.reserve(120);
        for (int i = 0; i < 120; ++i)
        {
            const auto path = std::format("batch_files/file_{:03}.txt", i);
            const auto content = std::format("payload-{:03}-stage1", i);
            storage_atomic_write(path, content);
            expected_bytes += content.size();
            paths.push_back(path);
        }

        storage_atomic_write("blob_queue/batch",
            nlohmann::json(std::vector<std::string>(600, "id-stub")).dump());

        std::atomic_bool close{ true };
        auto account = std::make_shared<google_account_t>("batch@test.invalid", "");
        auto queue = std::make_shared<blob_queue_t>(
            std::filesystem::path{ "blob_queue/batch" }, account.get(), &close);

        auto session = std::make_shared<storage_session_t>();
        session->account = account;
        session->queue = queue;
        session->address = "batch@test.invalid";
        session->storage_id = "batch";
        session->root_path = "roots/batch";
        session->root = "root-id";
        session->accounts.emplace("batch@test.invalid", account);
        session->queues.emplace("batch@test.invalid", queue);

        load_state_t state{};
        state.m_settings.content_zstd = false;

        begin_upload_batch(&state, session, paths, "root-id");
        check(state.m_task_list.size() == 1, "begin_upload_batch should enqueue exactly 1 task.");
        auto upload = std::dynamic_pointer_cast<upload_task_t>(state.m_task_list.front());
        check(upload != nullptr, "Batch task is not an upload_task_t.");
        check(upload->m_is_batch, "m_is_batch was not set.");
        check(!upload->m_has_row, "Headless batch task unexpectedly attached a GUI row.");
        check(upload->m_journal != nullptr, "Batch upload did not create a journal.");
        check(upload->m_journal->data().at("kind") == "upload-files", "Unexpected batch journal kind.");

        check(upload->m_prepared.valid(), "Batch upload preparation did not start.");
        upload->m_prepared.get();
        check(upload->m_entity_arr.size() == 120, "Batch preparation entity count mismatch.");
        check(upload->m_size == expected_bytes, "Batch preparation byte count mismatch.");

        // Null-safety when m_has_row == false (m_progress_text == nullptr).
        upload->pause(true);
        check(upload->m_control->user_paused, "User pause did not stick without GUI row.");
        upload->pause(false);
        check(!upload->m_control->user_paused, "User unpause did not clear without GUI row.");

        const auto restored = task_journal_t::restore();
        bool found_batch_journal{};
        for (const auto& j : restored)
        {
            if (j->data().value("kind", "") == "upload-files" &&
                j->data().at("paths").size() == 120)
            {
                found_batch_journal = true;
                break;
            }
        }
        check(found_batch_journal, "task_journal_t::restore() did not recover the upload-files journal.");

        // Clear first task, then saturate max_concurrent_preparations (= 8) across
        // BOTH m_task_list and m_finished_tasks, confirming Retry/new uploads queue.
        state.m_task_list.clear();
        upload.reset();

        std::vector<std::promise<void>> blockers(8);
        for (std::size_t i = 0; i < 6; ++i)
        {
            auto dummy = std::make_shared<upload_task_t>();
            dummy->m_type = "upload";
            dummy->m_prepared = blockers[i].get_future();
            state.m_task_list.push_back(std::move(dummy));
        }
        for (std::size_t i = 6; i < 8; ++i)
        {
            auto canceling = std::make_shared<download_task_t>();
            canceling->m_type = "download";
            canceling->m_result = task_result_t::cancelling;
            canceling->m_prepared = blockers[i].get_future();
            state.m_finished_tasks.push_back(std::move(canceling));
        }

        begin_upload_batch(&state, session, { paths[0], paths[1] }, "root-id");
        auto queued_batch = std::dynamic_pointer_cast<upload_task_t>(state.m_task_list.back());
        check(queued_batch && queued_batch->m_prep_queued, "9th batch upload should wait in m_prep_queued.");
        check(!queued_batch->m_prepared.valid(), "Queued batch upload started preparing prematurely.");

        begin_task(&state, session, "upload-file", paths[2], "root-id");
        auto queued_single = std::dynamic_pointer_cast<upload_task_t>(state.m_task_list.back());
        check(queued_single && queued_single->m_prep_queued, "10th single upload should wait in m_prep_queued.");
        check(!queued_single->m_prepared.valid(), "Queued single upload started preparing prematurely.");

        for (auto& p : blockers) p.set_value();
        state.m_task_list.clear();
        state.m_finished_tasks.clear();
        session.reset();
        queue->stop();
        queue.reset();
        account.reset();
        std::puts("PASS: batch upload (120 files -> 1 task/journal), headless null safety, and prep cap across lists.");
    }

    auto test_utf8_supplementary_paths() -> void
    {
        temp_scope_t scope{ "lgo_stage1_utf8" };
        std::filesystem::create_directories("blob_queue");
        std::filesystem::create_directories("roots");
        storage_atomic_write("roots/utf8", "root-id");

        const std::string utf8_file1 = "batch_測試/測試😀𠮷.txt";
        const std::string utf8_file2 = "batch_測試/第二個檔案_🚀.txt";
        std::filesystem::create_directories(lgo::utf8_path("batch_測試"));
        storage_atomic_write(lgo::utf8_path(utf8_file1), "hello-emoji-1");
        storage_atomic_write(lgo::utf8_path(utf8_file2), "hello-emoji-2");
        check(lgo::get_file_str(utf8_file1) == "hello-emoji-1",
              "lgo::get_file_str failed on UTF-8 supplementary-plane filename.");

        storage_atomic_write("blob_queue/utf8",
            nlohmann::json(std::vector<std::string>(64, "id-utf8")).dump());

        std::atomic_bool close{ true };
        auto account = std::make_shared<google_account_t>("utf8@test.invalid", "");
        auto queue = std::make_shared<blob_queue_t>(
            std::filesystem::path{ "blob_queue/utf8" }, account.get(), &close);
        auto session = std::make_shared<storage_session_t>();
        session->account = account;
        session->queue = queue;
        session->address = "utf8@test.invalid";
        session->storage_id = "utf8";
        session->root_path = "roots/utf8";
        session->root = "root-id";
        session->accounts.emplace("utf8@test.invalid", account);
        session->queues.emplace("utf8@test.invalid", queue);

        load_state_t state{};
        state.m_settings.content_zstd = false;

        begin_upload_batch(&state, session, { utf8_file1, utf8_file2 }, "root-id");
        auto upload = std::dynamic_pointer_cast<upload_task_t>(state.m_task_list.front());
        check(upload != nullptr && upload->m_prepared.valid(), "UTF-8 batch upload failed to start.");
        upload->m_prepared.get();
        check(upload->m_name.contains("測試😀𠮷.txt"), "UTF-8 display name corrupted: " + upload->m_name);
        check(upload->m_entity_arr.size() == 2 && upload->m_size == 26, "UTF-8 batch entity/byte count mismatch.");
        check(upload->m_entity_arr[0]->m_name == "測試😀𠮷.txt", "Entity filename corrupted.");

        const auto restored = task_journal_t::restore();
        check(!restored.empty() && restored.front()->data().at("paths")[0] == utf8_file1,
              "Restored journal did not preserve exact UTF-8 path.");

        state.m_task_list.clear();
        upload.reset();
        session.reset();
        queue->stop();
        queue.reset();
        account.reset();
        std::puts("PASS: UTF-8 supplementary-plane path (測試😀𠮷.txt) read, upload batch, and journal restore.");
    }

    auto test_link_failure_recovery() -> void
    {
        curl_multi_worker_t multi;
        load_state_t state{};
        auto upload = std::make_shared<upload_task_t>();
        upload->m_state = &state;
        upload->m_type = "upload";
        upload->m_control = std::make_shared<request_control_t>();

        std::promise<void> fail_promise;
        fail_promise.set_exception(std::make_exception_ptr(std::runtime_error{ "simulated link error" }));
        upload->m_linked = fail_promise.get_future().share();
        state.m_task_list.push_back(upload);

        transfer_begin(&state, multi, curl_easy_t{}, nullptr);
        check(!upload->m_linked.valid(), "Failed m_linked future was not reset.");
        check(upload->m_link_failed, "m_link_failed flag was not set.");
        check(upload->m_control->paused, "Failed link did not pause task control.");
        check(upload->m_control->reason() == "simulated link error", "Unexpected failure reason.");

        state.m_task_list.clear();
        multi.stop();
        std::puts("PASS: m_linked exception resets future and marks recoverable m_link_failed.");
    }

    auto test_download_write_ready_and_two_download_recovery() -> void
    {
        temp_scope_t scope{ "lgo_stage1_download" };
        std::filesystem::create_directories("dir_conflict");

        load_state_t state{};
        auto task1 = std::make_shared<download_task_t>();
        task1->m_state = &state;
        task1->m_type = "download";
        task1->m_name = "out1.bin";
        task1->m_size = 11;
        task1->m_file_arr.resize(1);
        task1->m_file_arr[0].m_task = task1.get();
        task1->m_file_arr[0].m_name = "out1.bin";
        task1->m_file_arr[0].m_size = 11;
        task1->m_file_arr[0].m_next_id = "null";
        task1->m_file_arr[0].m_written = 0;
        task1->m_file_arr[0].m_filesystem_progress = 0;
        task1->m_file_arr[0].m_path_local = "dir_conflict";
        task1->m_file_arr[0].m_chunk_arr.resize(2);
        task1->m_file_arr[0].m_chunk_arr[0].m_content = { "hello " };
        task1->m_idle_first = task1->m_file_arr.end();
        task1->m_files_remaining = 1;
        task1->m_self_i = state.m_task_list.emplace(state.m_task_list.end(), task1);

        auto task2 = std::make_shared<download_task_t>();
        task2->m_state = &state;
        task2->m_type = "download";
        task2->m_name = "out2.bin";
        task2->m_size = 5;
        task2->m_file_arr.resize(1);
        task2->m_file_arr[0].m_task = task2.get();
        task2->m_file_arr[0].m_name = "out2.bin";
        task2->m_file_arr[0].m_size = 5;
        task2->m_file_arr[0].m_next_id = "null";
        task2->m_file_arr[0].m_path_local = "out2.bin";
        task2->m_file_arr[0].m_chunk_arr.resize(1);
        task2->m_file_arr[0].m_chunk_arr[0].m_content = { "ok123" };
        task2->m_idle_first = task2->m_file_arr.end();
        task2->m_files_remaining = 1;
        task2->m_self_i = state.m_task_list.emplace(state.m_task_list.end(), task2);

        // Register an in-flight chunk callback for task1's second chunk before triggering I/O failure.
        std::unique_ptr<curl_easy_t> chunk2_easy{ std::make_unique<google_easy_t>() };
        CURL* const chunk2_key = chunk2_easy->interface_get();
        download_on_end(*task1, chunk2_key, [&task1](std::unique_ptr<curl_easy_t>&)
        {
            task1->m_file_arr[0].m_chunk_arr[1].m_content = { "world" };
        });

        try
        {
            download_write_ready(task1->m_file_arr[0]);
            check(false, "Expected download_io_error_t on directory path.");
        }
        catch (const download_io_error_t& err)
        {
            download_fail(*task1, err);
        }
        check(task1->m_io_paused && task1->m_control->paused, "Task1 did not enter recoverable IO pause.");
        check(task1->m_file_arr[0].m_filesystem_progress == 0 && task1->m_file_arr[0].m_written == 0,
              "Progress advanced despite failed write.");
        check(task1->m_file_arr[0].m_chunk_arr[0].m_content[0] == "hello ", "Chunk 0 buffer discarded on error.");

        // Chunk 2 arrives via transfer_end while task1 is paused: callback must be deferred
        // AND returned `chunk2_easy` must still hold a live CURL* transport handle.
        transfer_end(&state, chunk2_easy);
        check(chunk2_easy != nullptr && chunk2_easy->interface_get() != nullptr,
              "Deferred download_on_end left caller with null curl_easy_t or null handle.");
        check(task1->m_deferred_callbacks.size() == 1, "Deferred callback was dropped instead of queued.");

        // Meanwhile task2 finishes cleanly while task1 is paused.
        download_write_ready(task2->m_file_arr[0]);
        download_complete(task2->m_file_arr[0]);
        check(task2->m_result == task_result_t::completed && storage_read("out2.bin") == "ok123",
              "Task2 did not complete cleanly during task1 pause.");

        // Simulate torn bytes past m_written on out1.bin, fix path, retry, and drain via transfer_begin.
        storage_atomic_write("out1.bin", "0123456789abcdefghij");
        task1->m_file_arr[0].m_path_local = "out1.bin";
        task1->m_error.clear();
        task1->m_io_paused = false;
        task1->m_control->retry();

        curl_multi_worker_t multi;
        transfer_begin(&state, multi, curl_easy_t{}, nullptr);
        check(task1->m_deferred_callbacks.empty(), "Deferred callbacks did not drain on retry.");
        check(storage_read("out1.bin") == "hello world", "Task1 recovered file content mismatch.");
        check(task1->m_file_arr[0].m_written == 11 && task1->m_file_arr[0].m_filesystem_progress == 2,
              "Task1 recovered progress mismatch.");
        check(task1->m_result == task_result_t::completed, "Task1 did not complete after deferred drain.");

        // Simulate truncated committed prefix: must throw download_io_error_t (never leave zero-filled hole).
        {
            download_file_t trunc_file{};
            trunc_file.m_task = task1.get();
            trunc_file.m_name = "trunc.bin";
            trunc_file.m_path_local = "trunc.bin";
            trunc_file.m_size = 10;
            trunc_file.m_written = 5;
            trunc_file.m_next_id = "null";
            trunc_file.m_filesystem_progress = 1;
            trunc_file.m_chunk_arr.resize(2);
            trunc_file.m_chunk_arr[1].m_content = { "world" };

            storage_atomic_write("trunc.bin", "he");
            bool threw_trunc{};
            try { download_write_ready(trunc_file); }
            catch (const download_io_error_t&) { threw_trunc = true; }
            check(threw_trunc, "Truncated prefix before resume did not throw download_io_error_t.");
            check(storage_read("trunc.bin") == "he", "Failed resume mutated truncated file.");
            check(trunc_file.m_written == 5 && trunc_file.m_filesystem_progress == 1,
                  "Truncated resume failure modified file progress.");

            // Missing prefix file must also throw cleanly.
            std::filesystem::remove("trunc.bin");
            bool threw_missing{};
            try { download_write_ready(trunc_file); }
            catch (const download_io_error_t&) { threw_missing = true; }
            check(threw_missing, "Missing prefix before resume did not throw download_io_error_t.");

            // Restoring exact committed prefix + torn tail recovers cleanly.
            storage_atomic_write("trunc.bin", "helloTORN");
            download_write_ready(trunc_file);
            check(storage_read("trunc.bin") == "helloworld", "Recovered prefix write mismatch.");
        }

        state.m_task_list.clear();
        state.m_finished_tasks.clear();
        multi.stop();
        std::puts("PASS: 2-download IO failure defers in-flight callbacks, keeps handle, truncates torn writes, rejects short/missing prefix, and recovers.");
    }

    auto test_blob_queue_retry_restarts_dead_worker() -> void
    {
        temp_scope_t scope{ "lgo_stage1_blob_retry" };
        std::filesystem::create_directories("blob_queue");

        std::atomic_bool close{ false };
        google_account_t account{ "test@example.invalid", "" };
        blob_queue_t queue{ std::filesystem::path{ "blob_queue/retry_test" }, &account, &close };

        auto wait_for_queue_error = [&]
        {
            return wait_until(std::chrono::milliseconds{ 5000 }, [&]
            {
                try
                {
                    queue.check_error();
                    return false;
                }
                catch (...)
                {
                    return true;
                }
            });
        };

        check(wait_for_queue_error(), "blob_queue_t did not surface initial credential error.");
        queue.retry();
        check(wait_for_queue_error(), "blob_queue_t::retry() did not restart dead worker thread.");

        queue.stop();
        std::puts("PASS: blob_queue_t::retry() rejoins exited worker and restarts processing cleanly.");
    }

    auto test_curl_easy_patch_and_large_write() -> void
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

        SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        check(listen_sock != INVALID_SOCKET, "Failed to create loopback listen socket.");
        struct sock_closer_t
        {
            SOCKET& s;
            ~sock_closer_t()
            {
                if (s != INVALID_SOCKET) closesocket(s);
            }
        } listen_closer{ listen_sock };

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(bind(listen_sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0,
              "Failed to bind loopback socket.");
        int addr_len = sizeof(addr);
        check(getsockname(listen_sock, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
              "getsockname failed.");
        const auto port = ntohs(addr.sin_port);
        check(listen(listen_sock, 4) == 0, "listen failed.");

        std::string expected_response(49152, '\0');
        for (std::size_t i = 0; i < expected_response.size(); ++i)
            expected_response[i] = static_cast<char>('A' + (i % 26));

        std::string large_patch_body(40960, '\0');
        for (std::size_t i = 0; i < large_patch_body.size(); ++i)
            large_patch_body[i] = static_cast<char>('a' + (i % 26));

        std::vector<std::string> captured_requests(2);
        std::thread server{ [&]
        {
            for (int i = 0; i < 2; ++i)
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
                            const auto lower_hdr = ascii_lower(std::string_view{ raw }.substr(0, header_end));
                            const auto cl_pos = lower_hdr.find("content-length:");
                            if (cl_pos != std::string::npos)
                            {
                                auto val_start = cl_pos + std::string_view{ "content-length:" }.size();
                                while (val_start < lower_hdr.size() && lower_hdr[val_start] == ' ')
                                    ++val_start;
                                content_length = static_cast<std::size_t>(
                                    std::stoull(lower_hdr.substr(val_start)));
                            }
                        }
                    }
                    if (header_end != std::string::npos &&
                        raw.size() >= header_end + 4 + content_length)
                    {
                        break;
                    }
                }
                captured_requests[static_cast<std::size_t>(i)] = std::move(raw);

                const auto response = std::format(
                    "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                    expected_response.size()) + expected_response;
                std::size_t sent_total{};
                while (sent_total < response.size())
                {
                    const int s = send(client, response.data() + sent_total,
                                       static_cast<int>(response.size() - sent_total), 0);
                    if (s <= 0) break;
                    sent_total += static_cast<std::size_t>(s);
                }
                shutdown(client, SD_BOTH);
                closesocket(client);
            }
        } };

        const auto host = "http://127.0.0.1:" + std::to_string(port);

        // Request 1: synchronous curl_easy_t::method_patch + run().
        {
            curl_easy_t easy;
            easy.host_set(host);
            easy.path_set("/patch-test");
            easy.method_patch(R"({"patch":123})");
            easy.run();
            check(easy.payload() == expected_response, "Sync PATCH response payload mismatch.");
        }

        // Request 2: explicit take_transport() + curl_easy_reset() + bind_transport()
        // sending a large 40 KiB PATCH request body via curl_multi_worker_t.
        {
            curl_easy_t easy;
            easy.host_set(host);
            easy.path_set("/patch-rebind");
            easy.method_patch(large_patch_body);
            CURL* detached = easy.take_transport();
            curl_easy_reset(detached);
            easy.bind_transport(detached);

            curl_multi_worker_t multi;
            multi.add(std::move(easy));
            check(wait_until(std::chrono::milliseconds{ 5000 }, [&]
            {
                multi.run();
                return multi.ready_nonempty();
            }), "Multi worker large PATCH request timed out.");
            auto completed = multi.ready_get_unique();
            check(completed && completed->payload() == expected_response,
                  "Rebound large PATCH response payload mismatch.");
            multi.stop();
        }

        server.join();

        auto verify_req = [&](std::size_t idx, std::string_view expected_line, std::string_view expected_body)
        {
            const auto& req = captured_requests[idx];
            const auto lower = ascii_lower(req);
            check(req.starts_with(expected_line), "Request line mismatch: " + req.substr(0, 64));
            check(lower.contains(std::format("content-length: {}\r\n", expected_body.size())),
                  "Missing or wrong Content-Length header on PATCH.");
            check(!lower.contains("expect: 100-continue"),
                  "Unexpected Expect: 100-continue header on PATCH.");
            check(req.ends_with(expected_body), "PATCH request body mismatch.");
        };

        verify_req(0, "PATCH /patch-test HTTP/1.1", R"({"patch":123})");
        verify_req(1, "PATCH /patch-rebind HTTP/1.1", large_patch_body);
        std::puts("PASS: curl_easy_t PATCH + explicit bind_transport() 40KiB body & 48KiB write.");
    }
}

auto main() -> int
{
    try
    {
        test_batch_upload_and_prep_queue();
        test_utf8_supplementary_paths();
        test_link_failure_recovery();
        test_download_write_ready_and_two_download_recovery();
        test_blob_queue_retry_restarts_dead_worker();
        test_curl_easy_patch_and_large_write();
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
