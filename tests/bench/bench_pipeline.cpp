// Drives the real upload/download pipeline without a window, against
// mock_google_h2.mjs. It answers one question: how many MB/s does this client
// reach when Google takes as long as it really does?
//
// The working directory must contain certs/ca-bundle.crt that trusts the mock.
//
// --live <key directory of an installation> uses the real Google with the
// service accounts registered there. Everything goes below a root folder of its
// own that the first run creates (root.json); no existing folder is touched and
// nothing is deleted.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <psapi.h>
#include <timeapi.h>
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
    using clock_type = std::chrono::steady_clock;

    auto generate_rsa_pem() -> std::string
    {
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048), &EVP_PKEY_free};
        std::unique_ptr<BIO, decltype(&BIO_free)> bio{BIO_new(BIO_s_mem()), &BIO_free};
        if (!key || !bio || !PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr))
            throw std::runtime_error{"Cannot generate a throwaway key."};
        char* data{};
        const auto size = BIO_get_mem_data(bio.get(), &data);
        return {data, static_cast<std::size_t>(size)};
    }

    auto post(const std::string& host, const std::string& path, const std::string& body) -> std::string
    {
        curl_easy_t easy;
        easy.host_set(host);
        easy.path_set(path);
        easy.method_post(body);
        easy.run();
        return easy.payload();
    }

    auto seconds_of(const FILETIME& time) -> double
    {
        ULARGE_INTEGER value{};
        value.LowPart = time.dwLowDateTime;
        value.HighPart = time.dwHighDateTime;
        return static_cast<double>(value.QuadPart) / 1e7;
    }
    auto thread_cpu() -> double
    {
        FILETIME a{}, b{}, kernel{}, user{};
        GetThreadTimes(GetCurrentThread(), &a, &b, &kernel, &user);
        return seconds_of(kernel) + seconds_of(user);
    }
    auto process_cpu() -> double
    {
        FILETIME a{}, b{}, kernel{}, user{};
        GetProcessTimes(GetCurrentProcess(), &a, &b, &kernel, &user);
        return seconds_of(kernel) + seconds_of(user);
    }
    auto private_mb() -> double
    {
        PROCESS_MEMORY_COUNTERS_EX info{};
        info.cb = sizeof(info);
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&info), sizeof(info));
        return static_cast<double>(info.PrivateUsage) / 1e6;
    }

    struct options_t
    {
        std::map<std::string, std::string> values;
        auto text(const std::string& key, std::string fallback) const -> std::string
        {
            const auto found = values.find(key);
            return found == values.end() ? fallback : found->second;
        }
        auto number(const std::string& key, double fallback) const -> double
        {
            const auto found = values.find(key);
            return found == values.end() ? fallback : std::stod(found->second);
        }
        auto count(const std::string& key, std::size_t fallback) const -> std::size_t
        { return static_cast<std::size_t>(number(key, static_cast<double>(fallback))); }
    };

    struct result_t
    {
        double seconds{}, bytes{}, gui_cpu{}, cpu{}, peak_mb{}, longest_frame_ms{};
        std::size_t peak_active{};
        bool completed{};
        std::string reason;
    };

    // What the limiter currently allows, for judging a real server.
    auto limiter_text(const storage_session_t& session) -> std::string
    {
        std::size_t window{}, busy{}, cooling{}, backing_off{};
        for (const auto& [address, unused] : session.accounts)
        {
            const auto health = google_rate_limiter_t::instance().health(account_project(address), address);
            window += health.window;
            busy += health.inflight;
            cooling += health.in_cooldown || health.quota_exhausted || health.auth_degraded;
            backing_off += health.refusals >= 2;
        }
        return std::format("window={} inflight={} cooling={} backoff={}", window, busy, cooling, backing_off);
    }

    // Reproduces the window's frame loop: a fixed time budget per frame on the
    // thread that also draws, with the rest of the frame spent waiting.
    auto pump(load_state_t& state, const std::shared_ptr<load_task_t>& task, const options_t& options,
              const std::atomic_uint64_t& raw_bytes) -> result_t
    {
        // Like a power failure: nothing is cleaned up, nothing is saved.
        const auto crash = options.number("crash-" + task->m_type, 0);
        const auto workers = state.m_request_slots.load();
        const auto frame = std::chrono::duration_cast<clock_type::duration>(
            std::chrono::duration<double>{1. / options.number("fps", 60)});
        const auto budget = std::chrono::duration_cast<clock_type::duration>(
            std::chrono::duration<double, std::milli>{options.number("budget-ms", 2)});
        const auto timeout = std::chrono::duration<double>{options.number("timeout", 900)};
        const bool verbose = options.number("verbose", 1) != 0;

        curl_multi_worker_t multi;
        std::vector<google_easy_t> idle(workers);
        result_t result;
        const auto start = clock_type::now();
        // For lining up the seconds below with the times in http.log.
        std::println("START {} {:%FT%T}", task->m_type, std::chrono::system_clock::now());
        const auto cpu_start = process_cpu(), gui_start = thread_cpu();
        const auto bytes_start = raw_bytes.load();
        auto next = start, report = start + std::chrono::seconds{1};
        auto last_bytes = bytes_start;
        while (task->m_result == task_result_t::active)
        {
            const auto begin = clock_type::now();
            if (begin - start > timeout) { result.reason = "timeout"; break; }
            if (crash > 0 && begin - start > std::chrono::duration<double>{crash})
            {
                std::println("CRASH {} after {:.1f} s and {:.1f} MB", task->m_type, crash,
                             static_cast<double>(raw_bytes.load() - bytes_start) / 1e6);
                std::fflush(stdout);
                TerminateProcess(GetCurrentProcess(), 77);
            }
            if (task->m_control->paused && !task->m_control->user_paused)
            { result.reason = "paused: " + task->m_control->reason(); break; }
            const auto deadline = begin + budget;
            multi.run();
            for (std::size_t n{}; n < 256 && clock_type::now() < deadline && multi.ready_nonempty(); ++n)
            {
                auto easy = multi.ready_get_unique();
                transfer_end(&state, easy);
                idle.push_back(std::move(dynamic_cast<google_easy_t&>(*easy)));
            }
            load_pipeline_poll(&state);
            for (std::size_t n{}; n < 256 && !idle.empty() && clock_type::now() < deadline; ++n)
            {
                if (!transfer_begin(&state, multi, std::move(idle.back()), nullptr)) break;
                idle.pop_back();
            }
            collect_finished_tasks(state, multi);

            const auto end = clock_type::now();
            result.longest_frame_ms = std::max(result.longest_frame_ms,
                std::chrono::duration<double, std::milli>{end - begin}.count());
            result.peak_active = std::max(result.peak_active, workers - std::min(workers, idle.size()));
            if (end >= report)
            {
                const auto bytes = raw_bytes.load();
                const auto memory = private_mb();
                result.peak_mb = std::max(result.peak_mb, memory);
                if (verbose)
                    std::println("{:6.1f}s {:6.2f} MB/s  active={} budget={:.0f}MB rss={:.0f}MB total={:.1f}MB {}",
                        std::chrono::duration<double>{end - start}.count(), static_cast<double>(bytes - last_bytes) / 1e6,
                        workers - std::min(workers, idle.size()),
                        static_cast<double>(state.m_payload_budget->used()) / 1e6, memory,
                        static_cast<double>(bytes - bytes_start) / 1e6, limiter_text(*state.m_session));
                std::fflush(stdout);
                last_bytes = bytes;
                report += std::chrono::seconds{1};
            }
            next += frame;
            if (next < end) next = end;
            std::this_thread::sleep_until(next);
        }
        result.seconds = std::chrono::duration<double>{clock_type::now() - start}.count();
        result.bytes = static_cast<double>(raw_bytes.load() - bytes_start);
        result.gui_cpu = thread_cpu() - gui_start;
        result.cpu = process_cpu() - cpu_start;
        result.peak_mb = std::max(result.peak_mb, private_mb());
        result.completed = task->m_result == task_result_t::completed;
        if (!result.completed && result.reason.empty())
            result.reason = "result " + std::to_string(static_cast<int>(task->m_result));
        multi.stop();
        return result;
    }

    auto show(std::string_view label, const result_t& r) -> void
    {
        std::println("RESULT {} {} {:.2f} MB/s  {:.1f} MB in {:.1f} s  peak_active={} peak_mem={:.0f}MB "
                     "main_thread={:.0f}% process={:.0f}% longest_frame={:.0f}ms{}",
            label, r.completed ? "ok" : "FAILED", r.bytes / 1e6 / r.seconds, r.bytes / 1e6, r.seconds,
            r.peak_active, r.peak_mb, 100 * r.gui_cpu / r.seconds, 100 * r.cpu / r.seconds, r.longest_frame_ms,
            r.reason.empty() ? "" : "  (" + r.reason + ")");
        std::fflush(stdout);
    }

    auto tree_digest(const std::filesystem::path& root) -> std::map<std::string, std::string>
    {
        std::map<std::string, std::string> out;
        for (const auto& entry : std::filesystem::recursive_directory_iterator{root})
            out[lgo::path_utf8(std::filesystem::relative(entry.path(), root))] = entry.is_directory()
                ? std::string{"dir"}
                : std::to_string(entry.file_size()) + ":" + storage_file_prefix_sha256(entry.path(), entry.file_size());
        return out;
    }
}

int main(int argc, char** argv)
{
    try
    {
        options_t options;
        for (int i{1}; i + 1 < argc; i += 2) options.values[std::string{argv[i]}.substr(2)] = argv[i + 1];
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        curl_global_init(CURL_GLOBAL_DEFAULT);
        timeBeginPeriod(1);

        const auto host = options.text("host", "https://127.0.0.1:8443");
        const auto source = std::filesystem::absolute(lgo::utf8_path(options.text("src", "src")));
        const auto live = lgo::utf8_path(options.text("live", ""));
        if (live.empty())
        {
            google_account_t::set_token_endpoint_for_test(host + "/token");
            google_easy_t::set_api_host_for_test(host);
        }
        else
        {
            // One line per refused or failed request: status, reason, account digest.
            http_error_log_codes_set({400, 401, 403, 404, 408, 409, 413, 429, 500, 502, 503, 504});
            lgo::init_logfile("http.log");
        }
        google_batch_t::gzip_enabled_set(options.number("gzip", 1) != 0);
        // --policy compares how refused accounts wait: v1 as before 2026-12-18 (one
        // second, the whole project), v2 one second for the account alone, v3 (the
        // default) twice as long for each refusal in a row.
        {
            google_rate_limiter_t::config_t limits{};
            const auto policy = options.text("policy", "v3");
            if (policy != "v1" && policy != "v2" && policy != "v3") throw std::runtime_error{"--policy v1, v2 or v3"};
            if (policy != "v3") limits.backoff_max = std::chrono::milliseconds{ 1000 };
            limits.account_limit_holds_project = policy == "v1";
            limits.backoff_max = std::chrono::milliseconds{
                options.count("backoff-max-ms", static_cast<std::size_t>(limits.backoff_max.count())) };
            limits.sa_init = options.count("sa-init", limits.sa_init);
            limits.sa_max = options.count("sa-max", limits.sa_max);
            google_rate_limiter_t::instance().configure(limits);
            std::println("POLICY {} backoff_max={}ms holds_project={} sa_init={} sa_max={}", policy,
                         limits.backoff_max.count(), limits.account_limit_holds_project, limits.sa_init, limits.sa_max);
        }
        // A client that starts again after a crash continues with what it finds.
        if (live.empty() && !std::filesystem::exists("started"))
        {
            post(host, "/__seed", nlohmann::json{{"root-id", {
                {"name", nlohmann::json{{"name", "folder_root"}, {"parent", "null"}, {"parent_account", "null"},
                                        {"next", "null"}, {"next_account", "null"}}.dump()},
                {"description", "[]"}}}}.dump());
            std::ofstream{"started"};
        }

        std::vector<std::pair<std::string, std::string>> credentials;   // address, private key
        if (live.empty())
        {
            const auto pem = generate_rsa_pem();
            const auto projects = options.count("projects", 5), total = options.count("accounts", 33);
            for (std::size_t i{}; i < total; ++i)
                credentials.emplace_back(std::format("sa{:02}@bench-p{}.iam.gserviceaccount.com", i, i % projects), pem);
        }
        else
        {
            auto entries = storage_service_accounts(live);
            // --half 0 or 1: every other project of those with more than one account,
            // so that two clients can compare settings at the same time without
            // sharing a project.
            if (const auto half = options.number("half", -1); half >= 0)
            {
                std::map<std::string, std::size_t> sizes;
                for (const auto& entry : entries) ++sizes[account_project(entry.address)];
                std::vector<std::string> shared;
                for (const auto& [project, size] : sizes)
                    if (size > 1) shared.push_back(project);
                std::erase_if(entries, [&](const auto& entry)
                {
                    const auto at = std::ranges::find(shared, account_project(entry.address));
                    return at == shared.end() || static_cast<double>((at - shared.begin()) % 2) != half;
                });
                std::println("HALF {}: {} accounts", half, entries.size());
            }
            for (const auto& entry : entries)
                // The registry names the files as seen from the installation.
                credentials.emplace_back(entry.address, nlohmann::json::parse(storage_read(
                    std::filesystem::absolute(live).parent_path() / lgo::utf8_path(entry.account_path)))
                    .at("private_key").get<std::string>());
        }
        if (credentials.empty()) throw std::runtime_error{"No accounts."};
        std::atomic_bool close{};
        auto session = std::make_shared<storage_session_t>();
        std::vector<std::shared_ptr<blob_queue_t>> queues;
        for (std::size_t i{}; i < credentials.size(); ++i)
        {
            const auto& [email, key] = credentials[i];
            auto account = std::make_shared<google_account_t>(email, key);
            auto queue = std::make_shared<blob_queue_t>(std::filesystem::path{"blob_queue"} / std::format("{:02}", i),
                                                        account.get(), &close);
            if (!i)
            {
                session->account = account;
                session->queue = queue;
                session->address = session->root_account = account->address();
            }
            session->accounts[email] = account;
            session->queues[email] = queue;
            queues.push_back(queue);
        }
        session->storage_id = "bench";
        session->root_path = "roots/bench";
        session->root = "root-id";
        if (!live.empty())
        {
            if (std::filesystem::exists("root.json"))
            {
                const auto saved = nlohmann::json::parse(storage_read("root.json"));
                session->root = saved.at("id");
                session->root_account = saved.at("account");
            }
            else
            {
                google_easy_t request;
                request.m_account_context = session->accounts.at(session->root_account);
                session->root = folder_root_create(request);
                storage_atomic_write("root.json", nlohmann::json{{"account", session->root_account},
                                                                 {"id", session->root}}.dump());
            }
        }
        session->remember(session->root, session->root_account, "folder");

        load_state_t state;
        state.m_session = session;
        state.m_settings.batch_request = true;
        state.m_settings.batch_size = options.count("batch", 100);
        state.m_settings.worker_count = options.count("workers", 128);
        state.m_settings.content_zstd = options.number("zstd", 1) != 0;
        state.m_settings.network_retries = -1;
        state.m_request_slots = options.count("slots", transfer_slots(session.get(), state.m_settings));

        // The application keeps this reserve filled all the time.
        for (const auto limit = clock_type::now() + std::chrono::seconds{30};
             clock_type::now() < limit && options.number("warm", 1) != 0 &&
             std::ranges::any_of(queues, [](const auto& queue) { return queue->count() < 1000; });)
            std::this_thread::sleep_for(std::chrono::milliseconds{20});

        restore_tasks(&state, [&](const nlohmann::json&) { return session; });
        bool ok{true};
        if (!std::filesystem::exists("uploaded"))
        {
            if (state.m_task_list.empty())
                begin_task(&state, session, std::filesystem::is_directory(source) ? "upload-folder" : "upload-file",
                           lgo::path_utf8(source), session->root);
            const auto sent = pump(state, std::shared_ptr{state.m_task_list.back()}, options, state.m_upload_raw_bytes);
            show("upload", sent);
            ok = sent.completed;
            if (ok) std::ofstream{"uploaded"};
        }

        if (ok && options.number("download", 0) != 0)
        {
            google_easy_t request;
            std::string root{session->root};
            const auto entries = list_folder_content(request, &root, session.get());
            const auto id = entries.back().at("id").get<std::string>();
            const auto target = std::filesystem::absolute("downloaded");
            const bool folder = std::filesystem::is_directory(source);
            if (state.m_task_list.empty())
                begin_task(&state, session, folder ? "download-folder" : "download-file", lgo::path_utf8(target), id);
            const auto received = pump(state, std::shared_ptr{state.m_task_list.back()}, options, state.m_download_raw_bytes);
            show("download", received);
            ok = received.completed;
            if (ok)
            {
                const bool same = folder ? tree_digest(source) == tree_digest(target)
                    : storage_file_prefix_sha256(source, std::filesystem::file_size(source)) ==
                      storage_file_prefix_sha256(target, std::filesystem::file_size(target));
                std::println("VERIFY {}", same ? "identical" : "DIFFERENT");
                ok = same;
            }
        }
        if (live.empty()) std::println("SERVER {}", post(host, "/__stats", "{}"));
        for (const auto* list : {&state.m_task_list, &state.m_finished_tasks})
            for (const auto& task : *list) state.m_upload_prefetch->cancel_owner(task->m_control);
        state.m_task_list.clear();
        state.m_finished_tasks.clear();
        close = true;
        for (auto& queue : queues) queue->stop();
        for (auto& [unused, account] : session->accounts) account->stop();
        timeEndPeriod(1);
        return ok ? 0 : 1;
    }
    catch (const std::exception& error)
    {
        std::println("BENCH FAILED: {}", error.what());
        return 2;
    }
}
