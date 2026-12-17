#include <nlohmann/json.hpp>

import std;

import external.Windows;
import external.Vulkan;
import external.GLFW;
import lgo.container.str;
import external.processenv;
import external.shellapi;

import lgo.math;
import lgo.io;
import lgo.GUI;

import storage.http;
import storage.encode;
import storage.google;
import storage.kernel;

std::atomic_bool close_app{false};

auto app() -> void
{
    // Explorer may start with bin as CWD. Packaged GUI resources and state
    // always belong beside bin; command-line helper tools retain their CWD.
    std::vector<wchar_t> executable_name(32768);
    const auto length = GetModuleFileNameW(nullptr,executable_name.data(),
        static_cast<DWORD>(executable_name.size()));
    if (!length || length==executable_name.size())
        throw std::runtime_error{"Cannot determine the executable path."};
    const std::filesystem::path executable{std::wstring{executable_name.data(),length}};
    auto directory = executable.parent_path().filename().wstring();
    std::ranges::transform(directory,directory.begin(),[](wchar_t c)
        { return c>=L'A' && c<=L'Z' ? c-L'A'+L'a' : c; });
    if (directory==L"bin") std::filesystem::current_path(executable.parent_path().parent_path());
    auto settings{storage_settings_t::load()};
    // Keep one filename for this process; ordinary settings/space operations
    // must not split the session log. A directory change retains this name.
    const auto log_filename = std::to_string(std::time(nullptr)) + ".txt";
    auto log_path = [&log_filename](const storage_settings_t& value)
    {
        return (std::filesystem::path{value.logfile_path} / log_filename).lexically_normal().string();
    };
    lgo::init_logfile(log_path(settings));
    std::vector<std::string> auto_upload_paths;
    bool auto_upload_dispatched{};
    {
        const std::wstring cmdline{GetCommandLineW() ? GetCommandLineW() : L""};
        std::vector<std::wstring> args;
        for (std::size_t i{}; i < cmdline.size();)
        {
            while (i < cmdline.size() && (cmdline[i] == L' ' || cmdline[i] == L'\t')) ++i;
            if (i >= cmdline.size()) break;
            std::wstring token;
            bool in_quotes{};
            while (i < cmdline.size())
            {
                const wchar_t c{cmdline[i]};
                if (!in_quotes && (c == L' ' || c == L'\t')) break;
                if (c == L'"') { in_quotes = !in_quotes; ++i; continue; }
                token.push_back(c);
                ++i;
            }
            if (!token.empty()) args.push_back(std::move(token));
        }
        for (std::size_t i{}; i + 1 < args.size(); ++i)
        {
            if (args[i] == L"--auto-upload-list")
            {
                try
                {
                    auto content = storage_read(std::filesystem::path{args[i + 1]});
                    if (content.starts_with("\xEF\xBB\xBF"))
                        content.erase(0, 3);
                    std::size_t pos_line{};
                    while (pos_line <= content.size())
                    {
                        const auto nl = content.find('\n', pos_line);
                        std::string line = (nl == std::string::npos)
                            ? content.substr(pos_line)
                            : content.substr(pos_line, nl - pos_line);
                        pos_line = (nl == std::string::npos) ? (content.size() + 1) : (nl + 1);
                        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                            line.pop_back();
                        std::size_t first{};
                        while (first < line.size() && (line[first] == ' ' || line[first] == '\t'))
                            ++first;
                        if (first > 0) line.erase(0, first);
                        if (line.empty() || line.front() == '#') continue;
                        auto_upload_paths.push_back(std::move(line));
                    }
                }
                catch (const std::exception& error)
                {
                    lgo::log_file("Failed to read auto-upload list: " + redact_sensitive_text(error.what()) + "\n");
                }
                break;
            }
        }
    }
    http_error_log_codes_set(storage_settings_t::parse_http_log_codes(settings.http_log_codes));
    google_batch_t::gzip_enabled_set(settings.batch_gzip);
    if (settings.content_zstd && !content_zstd_available())
        lgo::log_file("content_zstd ignored: this build has no zstd.\n");
    google_account_t::token_retry_limit_set(settings.network_retries);
    network_avoid_phone_set(settings.avoid_phone_network);
    lgo::log_file("CWD: " + std::filesystem::current_path().string() + "\n");
    lgo::FreeType_t freetype;
    lgo::font_face_t::freetype_set(&freetype);
    // Visible glyphs and the GPU cache retain face pointers across live changes.
    std::vector<std::unique_ptr<lgo::font_face_t>> fonts;
    fonts.push_back(std::make_unique<lgo::font_face_t>(settings.font_path, lgo::std_font_size.x));
    lgo::font_preference_t::default_get().assign(1, fonts.back().get());
    lgo::engine_t engine{lgo::size_2D{1536, 1024}, "lingogoogol Drive"};
    struct font_cleanup_t
    {
        lgo::engine_t& engine;
        ~font_cleanup_t()
        {
            try
            {
                engine.flush();
            }
            catch (...)
            {
            }
            lgo::text_line_t::free();
        }
    } font_cleanup{engine};
    lgo::depth_tracker_t depth;
    lgo::state_t state{&engine, &depth};
    storage_runtime_t runtime{&close_app};
    runtime.sync_spaces(settings.spaces);
    runtime.batch_request = settings.batch_request;
    runtime.batch_size = settings.batch_size;
    // Defer network space initialization until after home() opens the window so
    // first paint stays instant and never blocks on OAuth/network refresh.
    std::shared_ptr<storage_session_t> session;
    load_state_t load_state;
    load_state.m_session = session;
    load_state.m_settings = settings;
    curl_multi_worker_t multi;
    std::string pos{};
    std::shared_ptr<lgo::divy_soft_t> progress_column;
    GUI_persistent_t persistent;
    const std::filesystem::path parallel_checkpoint{"cloud_project/parallel-setup.json"};
    struct startup_event_t
    {
        std::string space_id;
        std::string settings_root_path;
        std::vector<std::string> accounts;
        std::shared_ptr<storage_session_t> session;
        std::string error;
    };
    struct startup_shared_t
    {
        std::mutex mutex;
        std::deque<startup_event_t> ready;
        std::set<std::string> overridden_spaces;
        std::vector<std::shared_ptr<request_control_t>> space_controls;
        bool cancelled{};
        auto cancel_all() -> void
        {
            std::vector<std::shared_ptr<request_control_t>> snapshot;
            {
                std::lock_guard lock{mutex};
                cancelled = true;
                snapshot = space_controls;
            }
            for (const auto& control : snapshot)
                if (control) control->cancel();
        }
    };
    auto startup_shared{std::make_shared<startup_shared_t>()};
    std::future<void> startup_job;
    auto startup_control{std::make_shared<request_control_t>()};
    std::deque<std::string> pending_auto_clears;
    struct settings_result_t
    {
        storage_settings_t settings;
        std::shared_ptr<storage_session_t> session;
        bool reopen_space_menu{true};
        std::string finished_setup;
    };
    std::future<settings_result_t> settings_job;
    struct cloud_result_t
    {
        enum class kind_t { login, projects, accounts, created_project, created_account, remove,
                            parallel_login, parallel_ready } kind;
        std::shared_ptr<google_oauth_user_t> user;
        std::string project;
        std::vector<cloud_project_t> projects;
        std::vector<cloud_service_account_t> accounts;
        nlohmann::json setup;
        std::vector<std::string> addresses;
        cloud_result_t(kind_t value, std::shared_ptr<google_oauth_user_t> identity = {}, std::string id = {})
            : kind{value}, user{std::move(identity)}, project{std::move(id)} {}
    };
    std::future<cloud_result_t> cloud_job;
    auto settings_control{std::make_shared<request_control_t>()};
    auto parallel_completed = std::make_shared<std::atomic_size_t>(0);
    std::size_t parallel_total{}, parallel_displayed{};
    std::shared_ptr<lgo::text_line_scroll_std_t> settings_text;
    std::shared_ptr<progress_button_t> settings_retry, settings_cancel, settings_confirm;
    std::shared_ptr<lgo::std_liney_t> settings_separator;
    std::future<std::string> clear_job;
    auto clear_control{std::make_shared<request_control_t>()};
    std::shared_ptr<storage_session_t> clearing_session;
    std::atomic_uint64_t clear_progress{}, clear_total{};
    struct active_clear_ui_t
    {
        std::string space_id;
        std::string clear_id;
        std::shared_ptr<lgo::text_line_scroll_std_t> text;
        std::shared_ptr<progress_button_t> retry, cancel, confirm;
        std::shared_ptr<lgo::std_liney_t> separator;
        std::shared_ptr<bool> dismissed;
    };
    std::optional<active_clear_ui_t> active_clear;
    auto clear_user_cancelled{std::make_shared<std::atomic_bool>(false)};
    auto clear_cancel_persisted{std::make_shared<std::atomic_bool>(false)};
    auto clear_cancel_err_mutex{std::make_shared<std::mutex>()};
    auto clear_cancel_marker_err{std::make_shared<std::string>()};
    auto clear_target_space_id{std::make_shared<std::string>()};
    auto clear_target_clear_id{std::make_shared<std::string>()};
    auto clear_target_accounts{std::make_shared<std::set<std::string>>()};
    auto clear_cancel_write_mutex{std::make_shared<std::mutex>()};
    auto finalize_clear_user_cancel = [&runtime,
                                       user_cancelled = clear_user_cancelled,
                                       persisted = clear_cancel_persisted,
                                       err_mutex = clear_cancel_err_mutex,
                                       cancel_err = clear_cancel_marker_err,
                                       space_id_ptr = clear_target_space_id,
                                       clear_id_ptr = clear_target_clear_id,
                                       accounts_ptr = clear_target_accounts,
                                       write_mutex = clear_cancel_write_mutex]() noexcept
    {
        std::lock_guard write_lock{*write_mutex};
        if (!user_cancelled->load() || persisted->load()) return;
        std::string sid, cid;
        std::set<std::string> accs;
        {
            std::lock_guard err_lock{*err_mutex};
            sid = *space_id_ptr;
            cid = *clear_id_ptr;
            accs = *accounts_ptr;
        }
        if (sid.empty() || cid.empty()) return;
        std::string raw_err;
        if (runtime.mark_clear_user_cancelled(sid, cid, accs, raw_err))
        {
            persisted->store(true);
            std::lock_guard err_lock{*err_mutex};
            cancel_err->clear();
        }
        else
        {
            const auto safe_err{redact_sensitive_text(raw_err)};
            lgo::log_file("Clear cancel marker write failed: " + safe_err + "\n");
            std::lock_guard err_lock{*err_mutex};
            *cancel_err = safe_err;
        }
    };
    // Completed clear rows remain independent of later clears. Input callbacks
    // only mark rows; removing their controls during input dispatch is unsafe.
    struct clear_row_entry_t
    {
        std::uint64_t row_id{};
        std::string space_id;
        std::string clear_id;
        std::shared_ptr<bool> dismissed;
        std::shared_ptr<lgo::text_line_scroll_std_t> text;
        std::shared_ptr<progress_button_t> retry;
    };
    std::vector<clear_row_entry_t> clear_rows;
    struct clear_retry_request_t
    {
        std::string space_id;
        std::string clear_id;
        std::vector<std::string> accounts;
        std::shared_ptr<bool> row_dismissed;
        std::shared_ptr<lgo::text_line_scroll_std_t> row_text;
        std::shared_ptr<progress_button_t> row_retry;
    };
    std::optional<clear_retry_request_t> clear_retry_request;
    struct shutdown_t
    {
        storage_runtime_t& runtime;
        load_state_t& tasks;
        curl_multi_worker_t& multi;
        GUI_persistent_t& gui;
        std::shared_ptr<request_control_t> settings, clear, startup;
        std::shared_ptr<startup_shared_t> startup_shared;
        std::function<void()> on_clear_shutdown;
        std::future<void>* startup_job{};
        std::future<settings_result_t>* settings_job{};
        std::future<cloud_result_t>* cloud_job{};
        std::future<std::string>* clear_job{};
        ~shutdown_t()
        {
            close_app = true;
            if (settings) settings->cancel();
            if (clear) clear->cancel();
            if (startup) startup->cancel();
            if (startup_shared) startup_shared->cancel_all();
            for (auto& listing : gui.m_listings)
                listing.control->cancel();
            // Shutdown cancellation is deliberately not saved as user cancellation.
            // Every task's last durable checkpoint stays available for next launch.
            for (auto& task : tasks.m_task_list)
                task->m_control->cancel();
            for (auto& task : tasks.m_finished_tasks)
                task->m_control->cancel();
            runtime.stop();
            multi.stop();
            // Drain background jobs before local controls and runtime unwind.
            if (startup_job && startup_job->valid()) try { startup_job->wait(); } catch (...) {}
            if (settings_job && settings_job->valid()) try { settings_job->wait(); } catch (...) {}
            if (cloud_job && cloud_job->valid()) try { cloud_job->wait(); } catch (...) {}
            if (clear_job && clear_job->valid()) try { clear_job->wait(); } catch (...) {}
            if (on_clear_shutdown) on_clear_shutdown();
        }
    } shutdown{runtime, load_state, multi, persistent, settings_control, clear_control, startup_control,
               startup_shared, finalize_clear_user_cancel, &startup_job, &settings_job, &cloud_job, &clear_job};
    auto initial_queue{session ? session->primary_queue() : nullptr};
    home(&engine, &state, &persistent, &progress_column, &load_state, &multi, initial_queue.get(), &pos);
    std::string settings_task_name;
    std::vector<std::pair<std::uint64_t,std::shared_ptr<bool>>> settings_rows;
    bool restore_after_login{};
    auto begin_settings_row = [&](std::string name, bool cancellable)
    {
        settings_task_name = std::move(name);
        const auto row_id = progress_column->add_object<lgo::divy_flex_soft_t>(
            storage_content_depth,progress_column->space_x(lgo::std_margin),lgo::std_margin,
            lgo::alignment_2D{lgo::alignment_x::left,lgo::alignment_y::top});
        auto row = progress_column->get_object_shared<lgo::divy_flex_soft_t>(row_id);
        auto dismissed = std::make_shared<bool>(false);
        settings_rows.emplace_back(row_id,dismissed);
        settings_text = row->add_object_shared<lgo::text_line_scroll_std_t>(
            storage_content_depth, settings_task_name+"（處理中）", lgo::std_red_light, lgo::size_1D{256}, false);
        auto settings_actions{row->add_object_shared<lgo::divx_soft_t>(
            storage_content_depth, lgo::div_create_from_member{},
            lgo::size_1D{lgo::font_preference_t::default_get()[0]->leading_get()}, lgo::std_margin,
            row->space_x(lgo::std_margin),
            lgo::alignment_2D{lgo::alignment_x::left, lgo::alignment_y::top})};
        settings_retry = settings_actions->add_object_shared<progress_button_t>(
            storage_content_depth,
            [&]
            {
                runtime.retry_accounts();
                settings_control->retry();
            },
            "重試", lgo::std_white, lgo::size_1D{32});
        settings_retry->hide();
        settings_separator = settings_actions->add_object_shared<lgo::std_liney_t>(
            storage_content_depth, lgo::size_1D{lgo::font_preference_t::default_get()[0]->leading_get()}, lgo::std_white);
        settings_separator->hide();
        settings_cancel = settings_actions->add_object_shared<progress_button_t>(
            storage_content_depth, [&] { settings_control->cancel(); }, "取消", lgo::std_white, lgo::size_1D{32});
        settings_confirm = settings_actions->add_object_ghost_shared<progress_button_t>(
            storage_content_depth, [dismissed] { *dismissed = true; }, "確定", lgo::std_white, lgo::size_1D{32});
        settings_confirm->hide();
        // Hidden children retain slots; terminal confirmation replaces retry/cancel.
        settings_cancel->set_pos(settings_retry->get_pos());
        settings_confirm->set_pos(settings_retry->get_pos());
        if (!cancellable) settings_cancel->hide();
    };
    enum class menu_page_t { spaces, links, users, projects, services };
    auto menu_page = menu_page_t::spaces;
    std::string editing_space, selected_project;
    std::shared_ptr<google_oauth_user_t> cloud_user;
    std::vector<cloud_project_t> projects;
    std::vector<cloud_service_account_t> services;
    auto show_menu = [&] { persistent.m_open_accounts(false); };
    auto space_by_id = [&](const std::string& id) -> storage_space_t&
    {
        const auto found = std::ranges::find(settings.spaces,id,&storage_space_t::id);
        if (found==settings.spaces.end()) throw std::runtime_error{"空間已移除"};
        return *found;
    };
    auto sync_settings = [&]
    {
        settings.save();
        load_state.m_settings = settings;
        runtime.sync_spaces(settings.spaces);
    };
    auto suspend_space = [&](const std::string& id)
    {
        auto tasks = load_state.m_task_list;
        for (auto& task : tasks)
            if (task->m_session && task->m_session->storage_id==id)
                finish_task(*task,task_result_t::signed_out,"等待空間登入："+task->m_label);
        for (auto& listing : persistent.m_listings)
            if (listing.session && listing.session->storage_id==id) listing.control->cancel();
        if (persistent.m_clipboard && persistent.m_clipboard->session->storage_id==id)
            persistent.m_clipboard.reset();
    };
    auto start_settings = [&](storage_settings_t candidate, std::string name,
                              std::function<std::shared_ptr<storage_session_t>()> work,
                               bool reopen_space_menu = true, std::string finished_setup = {})
    {
        if (settings_job.valid() || cloud_job.valid() || clearing_session)
            throw std::runtime_error{"另一個操作仍在執行"};
        settings_control->retry();
        settings_control->cancelled=false;
        settings_control->retry_limit=candidate.network_retries;
        begin_settings_row(std::move(name),true);
        persistent.m_switching=true;
        settings_job=std::async(std::launch::async,
            [candidate=std::move(candidate),work=std::move(work),reopen_space_menu,finished_setup=std::move(finished_setup)]
            { return settings_result_t{candidate,work(),reopen_space_menu,finished_setup}; });
    };
    persistent.m_apply_settings = [&](storage_settings_t candidate)
    {
        auto next_font=std::make_unique<lgo::font_face_t>(candidate.font_path,lgo::std_font_size.x);
        std::filesystem::create_directories(candidate.logfile_path);
        const auto probe_path=std::filesystem::path{candidate.logfile_path}/
            (".storage-write-test."+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::ofstream probe{probe_path,std::ios::binary};
        if (!probe) throw std::runtime_error{"無法寫入日誌資料夾"};
        probe.close();
        std::filesystem::remove(probe_path);
        start_settings(candidate,"更新設定",[&runtime, prior_root = settings.root_path, candidate, current=load_state.m_session, control=settings_control]
        {
            if (current && candidate.root_path!=prior_root)
                return runtime.open_space(candidate,*std::ranges::find(candidate.spaces,current->storage_id,&storage_space_t::id),control);
            return current;
        }, false);
    };
    auto sign_in = [&](std::string id)
    {
        {
            std::lock_guard lock{startup_shared->mutex};
            startup_shared->overridden_spaces.insert(id);
        }
        auto candidate=settings;
        auto& space=*std::ranges::find(candidate.spaces,id,&storage_space_t::id);
        space.signed_in=true;
        candidate.selected_space=id;
        start_settings(candidate,"登入空間："+space.name,[&runtime, candidate, space, control=settings_control]
        {
            return runtime.open_space(candidate,space,control);
        });
    };
    auto sign_out = [&](std::string id, bool remove_space, std::string remove_account)
    {
        if (settings_job.valid() || cloud_job.valid() || clearing_session) return;
        {
            std::lock_guard lock{startup_shared->mutex};
            startup_shared->overridden_spaces.insert(id);
        }
        auto candidate=settings;
        auto found=std::ranges::find(candidate.spaces,id,&storage_space_t::id);
        if (found==candidate.spaces.end()) return;
        found->signed_in=false;
        if (!remove_account.empty()) std::erase(found->accounts,remove_account);
        const auto name=found->name;
        if (remove_space) candidate.spaces.erase(found);
        auto current=load_state.m_session;
        if (current && current->storage_id==id) current.reset();
        if (candidate.selected_space==id) candidate.selected_space.clear();
        suspend_space(id);
        start_settings(candidate,remove_space ? "移除空間："+name : remove_account.empty() ? "登出空間："+name : "移除服務帳戶關聯",
            [&runtime, candidate, current, id, remove_space]
        {
            runtime.sign_out(id);
            if (remove_space) std::filesystem::remove(std::filesystem::path{candidate.root_path}/id);
            return current;
        });
    };
    auto name_dialog = [&](std::string title, std::string label, std::function<void(std::string)> accept)
    {
        persistent.m_dialog_queue.push_back([&,title=std::move(title),label=std::move(label),accept=std::move(accept)]
        {
            persistent.m_dialog=std::make_unique<lgo::modal_dialog_t>(&engine,&depth,title,
                std::vector<std::string>{},std::vector<std::pair<std::string,std::string>>{{label,""}});
            persistent.m_dialog_done=[&,accept](bool ok,const auto& values)
            {
                if (!ok) { persistent.m_deferred.push_back(show_menu); return true; }
                try
                {
                    if (values.at(0).empty() || std::ranges::all_of(values.at(0),[](unsigned char c) { return c<=32; }))
                        throw std::runtime_error{"請輸入名稱"};
                    accept(values.at(0));
                    return true;
                }
                catch (const std::exception& error) { persistent.m_dialog->error(error.what()); return false; }
            };
        });
    };
    auto typed_removal = [&](std::string title,std::vector<std::string> consequences,std::string phrase,std::function<void()> apply)
    {
        consequences.push_back("請輸入「"+phrase+"」以確認。");
        persistent.m_dialog_queue.push_back([&,title=std::move(title),consequences=std::move(consequences),phrase=std::move(phrase),apply=std::move(apply)]
        {
            persistent.m_dialog=std::make_unique<lgo::modal_dialog_t>(&engine,&depth,title,consequences,
                std::vector<std::pair<std::string,std::string>>{{"確認文字",""}},"移除");
            persistent.m_dialog_done=[&,phrase,apply](bool ok,const auto& values)
            {
                if (!ok) { persistent.m_deferred.push_back(show_menu); return true; }
                if (values.at(0)!=phrase) { persistent.m_dialog->error("確認文字不符"); return false; }
                apply();
                return true;
            };
        });
    };
    auto begin_cloud = [&](std::string name,std::function<cloud_result_t()> work)
    {
        if (settings_job.valid() || cloud_job.valid() || clearing_session)
            throw std::runtime_error{"另一個操作仍在執行"};
        settings_control->retry();
        settings_control->cancelled=false;
        begin_settings_row(std::move(name),true);
        persistent.m_switching=true;
        cloud_job=std::async(std::launch::async,std::move(work));
    };
    auto run_parallel = [&](nlohmann::json setup, std::shared_ptr<google_oauth_user_t> user,
                            bool reauthorize = false)
    {
        const auto counts = setup.at("counts").get<std::vector<std::size_t>>();
        parallel_completed->store(0);
        begin_cloud("建立並行配置",
            [setup=std::move(setup),counts,user=std::move(user),path=settings.account_path,reauthorize,
             control=settings_control,completed=parallel_completed]() mutable
        {
            if (!user)
                user = reauthorize ? google_oauth_user_t::login(path,control,oauth_purpose_t::cloud)
                    : google_oauth_user_t::restore(path,setup.at("email"),oauth_purpose_t::cloud);
            if (setup.at("user")!=user->storage_id())
                throw std::runtime_error{"請使用原先配置的 Google 帳戶："+setup.at("email").get<std::string>()};
            cloud_result_t result{cloud_result_t::kind_t::parallel_ready,user};
            result.addresses=google_cloud_provision(user,control,setup.at("id"),counts,*completed);
            result.setup=std::move(setup);
            return result;
        });
        parallel_total=std::accumulate(counts.begin(),counts.end(),std::size_t{});
        parallel_displayed=std::numeric_limits<std::size_t>::max();
    };
    auto confirm_parallel = [&](const std::shared_ptr<google_oauth_user_t>& user, std::string target,
                                std::vector<std::size_t> counts)
    {
        const auto name = target.empty() ? "預設空間" : space_by_id(target).name;
        const auto total = std::accumulate(counts.begin(), counts.end(), std::size_t{});
        persistent.m_dialog_queue.push_back([&, user, target = std::move(target), name, counts = std::move(counts), total]
        {
            persistent.m_dialog = std::make_unique<lgo::modal_dialog_t>(&engine, &depth, "確認並行配置",
                std::vector<std::string>{name + " · " + user->address(),
                    "將建立 " + std::to_string(counts.size()) + " 個專案、" + std::to_string(total) + " 個服務帳戶。"},
                std::vector<std::pair<std::string, std::string>>{}, "建立並開啟");
            persistent.m_dialog_done = [&, user, target, counts](bool accepted, const auto&)
            {
                if (!accepted) return true;
                try
                {
                    if (std::filesystem::exists(parallel_checkpoint))
                        throw std::runtime_error{"已有未完成的並行配置"};
                    std::random_device random;
                    const auto id = storage_digest(user->storage_id() + std::to_string(random()) +
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
                    auto setup = nlohmann::json{{"id", id}, {"space", target}, {"user", user->storage_id()},
                        {"email", user->address()}, {"counts", counts}};
                    storage_atomic_write(parallel_checkpoint, setup.dump());
                    run_parallel(std::move(setup), user);
                    return true;
                }
                catch (const std::exception& error) { persistent.m_dialog->error(error.what()); return false; }
            };
        });
    };
    auto configure_parallel = [&](const std::shared_ptr<google_oauth_user_t>& user, std::string target)
    {
        const auto name = target.empty() ? "預設空間" : space_by_id(target).name;
        persistent.m_dialog_queue.push_back([&,user,target=std::move(target),name]
        {
            persistent.m_dialog=std::make_unique<lgo::modal_dialog_t>(&engine,&depth,"設定並行上傳",
                std::vector<std::string>{user->address()+"  ·  "+name,"輸入一個帳戶數套用全部，或以逗號逐一指定。"},
                std::vector<std::pair<std::string,std::string>>{{"新增專案數","2"},{"每個專案的服務帳戶數","2"}},"下一步");
            persistent.m_dialog_done=[&,user,target,name](bool ok,const auto& values)
            {
                if (!ok) return true;
                try
                {
                    const auto count = [](std::string_view value, std::size_t limit)
                    {
                        const auto first=value.find_first_not_of(" \t");
                        if (first!=value.npos) value=value.substr(first,value.find_last_not_of(" \t")-first+1);
                        std::size_t number{};
                        const auto [end,error]=std::from_chars(value.data(),value.data()+value.size(),number);
                        if (error!=std::errc{} || end!=value.data()+value.size() || !number || number>limit)
                            throw std::runtime_error{"請輸入 1–"+std::to_string(limit)+" 的整數"};
                        return number;
                    };
                    const auto projects_to_create=count(values.at(0),20);
                    std::vector<std::size_t> counts;
                    for (const auto part : values.at(1) | std::views::split(','))
                        counts.push_back(count(std::string_view{part.data(),part.size()},100));
                    if (counts.size()==1) counts.resize(projects_to_create,counts.front());
                    if (counts.size()!=projects_to_create)
                        throw std::runtime_error{"請輸入一個帳戶數，或為每個專案各輸入一個"};
                    confirm_parallel(user, target, std::move(counts));
                    return true;
                }
                catch (const std::exception& error) { persistent.m_dialog->error(error.what()); return false; }
            };
        });
    };
    std::optional<std::vector<std::size_t>> pending_parallel_counts;
    auto start_parallel = [&](std::string target,
                              std::optional<std::vector<std::size_t>> preset_counts = std::nullopt)
    {
        if (settings_job.valid() || cloud_job.valid() || clearing_session)
            throw std::runtime_error{"另一個操作仍在執行"};
        pending_parallel_counts = std::move(preset_counts);
        begin_cloud("登入 Google",[path=settings.account_path,target=std::move(target),control=settings_control]
        {
            const auto users=google_oauth_user_t::saved_accounts(path,oauth_purpose_t::cloud);
            auto user=users.size()==1 ? google_oauth_user_t::restore(path,users.front().address,oauth_purpose_t::cloud)
                : google_oauth_user_t::login(path,control,oauth_purpose_t::cloud);
            cloud_result_t result{cloud_result_t::kind_t::parallel_login,std::move(user)};
            result.setup=target;
            return result;
        });
    };
    auto resume_parallel = [&](bool reauthorize)
    {
        auto setup=nlohmann::json::parse(storage_read(parallel_checkpoint));
        const auto target=setup.at("space").get<std::string>();
        if (!target.empty()) space_by_id(target);
        run_parallel(std::move(setup),{},reauthorize);
    };
    auto select_project = [&](std::string project)
    {
        selected_project=project;
        begin_cloud("讀取服務帳戶",[user=cloud_user,project,control=settings_control]
        {
            cloud_result_t result{cloud_result_t::kind_t::accounts,user,project};
            result.accounts=google_cloud_accounts(user,control,project);
            return result;
        });
    };
    persistent.m_space_menu_rows = [&]
    {
        std::vector<GUI_persistent_t::menu_row_t> rows;
        if (menu_page==menu_page_t::spaces)
            for (const auto& space : settings.spaces)
                rows.push_back({space.name,{},false,{
                    {"登入",[&,id=space.id] { sign_in(id); }},
                    {"登出",[&,id=space.id] { sign_out(id,false,{}); }},
                    {"編輯",[&,id=space.id] { editing_space=id; menu_page=menu_page_t::links; show_menu(); }},
                    {"移除",[&,space]
                    {
                        if (std::filesystem::exists(parallel_checkpoint))
                        {
                            const auto pending=nlohmann::json::parse(storage_read(parallel_checkpoint));
                            if (pending.at("space")==space.id || pending.at("id")==space.id)
                                throw std::runtime_error{"請先完成此空間的並行配置"};
                        }
                        typed_removal("移除空間",{"空間："+space.name,"將移除本機空間設定與 root 紀錄，並登出此空間、暫停傳輸。",
                            "所有雲端 blob 與服務帳戶金鑰都會保留。","失去 root 紀錄後，新建同名空間也不會自動找回原資料。"},
                            "移除空間",[&,id=space.id] { menu_page=menu_page_t::spaces; sign_out(id,true,{}); });
                    }}}});
        else if (menu_page==menu_page_t::links)
            for (const auto& address : space_by_id(editing_space).accounts)
                rows.push_back({address.substr(0,address.find('@')),{},false,{{"移除",[&,address]
                {
                    typed_removal("移除服務帳戶關聯",{"服務帳戶："+address,"只解除此空間的關聯，雲端 blob 與私鑰都會保留。",
                        "將登出此空間並暫停傳輸。存在此帳戶的資料及依賴其索引的內容可能無法存取。",
                        "重新關聯同一服務帳戶後可恢復存取。"},"移除關聯",[&,address] { sign_out(editing_space,false,address); });
                }}}});
        else if (menu_page==menu_page_t::users)
        {
            if (!std::filesystem::exists(settings.account_path)) return rows;
            for (const auto& user : google_oauth_user_t::saved_accounts(settings.account_path,oauth_purpose_t::cloud))
                rows.push_back({user.address,user.portrait,true,{
                    {"使用",[&,email=user.address]
                    {
                        begin_cloud("讀取專案",[path=settings.account_path,email,control=settings_control]
                        {
                            auto user=google_oauth_user_t::restore(path,email,oauth_purpose_t::cloud);
                            cloud_result_t result{cloud_result_t::kind_t::projects,user};
                            result.projects=google_cloud_projects(user,control);
                            return result;
                        });
                    }},
                    {"移除",[&,email=user.address]
                    {
                        begin_cloud("移除 Google 使用者",[path=settings.account_path,email]
                        { google_oauth_user_t::remove(path,email,oauth_purpose_t::cloud); return cloud_result_t{cloud_result_t::kind_t::remove}; });
                    }}}});
        }
        else if (menu_page==menu_page_t::projects)
            for (const auto& project : projects)
                rows.push_back({project.name,{},false,{{"使用",[&,id=project.id] { select_project(id); }}}});
        else
            for (const auto& account : services)
                rows.push_back({account.address.substr(0,account.address.find('@')),{},false,{{"使用",[&,address=account.address]
                {
                    auto& space=space_by_id(editing_space);
                    if (std::ranges::find(space.accounts,address)==space.accounts.end()) space.accounts.push_back(address);
                    sync_settings();
                    menu_page=menu_page_t::links;
                    if (space.signed_in)
                    {
                        {
                            std::lock_guard lock{startup_shared->mutex};
                            startup_shared->overridden_spaces.insert(editing_space);
                        }
                        auto candidate=settings;
                        start_settings(candidate,"更新空間服務帳戶",[&runtime, candidate, space, control=settings_control]
                        { return runtime.open_space(candidate,space,control); });
                    }
                    else show_menu();
                }}}});
        return rows;
    };
    persistent.m_space_menu_actions = [&]
    {
        using action_t=std::pair<std::string,std::function<void()>>;
        std::vector<action_t> actions;
        if (menu_page==menu_page_t::spaces)
        {
            if (std::filesystem::exists(parallel_checkpoint))
            {
                actions.emplace_back("繼續配置",[&] { resume_parallel(false); });
                actions.emplace_back("重新授權",[&] { resume_parallel(true); });
            }
            else
            {
                const auto target_id = load_state.m_session ? load_state.m_session->storage_id : std::string{};
                for (const auto n : sa_preset_counts())
                    actions.emplace_back("+" + std::to_string(n) + " SA", [&, target_id, n]
                    { start_parallel(target_id, sa_preset_project_counts(n)); });
                if (load_state.m_session)
                    actions.emplace_back("自訂並行",[&,id=target_id] { start_parallel(id); });
                else if (settings.spaces.empty())
                    actions.emplace_back("自訂並行",[&] { start_parallel({}); });
            }
            actions.emplace_back("新增空間",[&]
            {
                name_dialog("新增空間","空間名稱",[&](std::string name)
                {
                    std::random_device random;
                    const auto id=storage_digest(name+std::to_string(random())+
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
                    settings.spaces.push_back({id,std::move(name),{},false});
                    sync_settings();
                    persistent.m_deferred.push_back(show_menu);
                });
            });
        }
        else
        {
            actions.emplace_back("返回",[&]
            {
                menu_page=menu_page==menu_page_t::links ? menu_page_t::spaces :
                    menu_page==menu_page_t::users ? menu_page_t::links :
                    menu_page==menu_page_t::projects ? menu_page_t::users : menu_page_t::projects;
                show_menu();
            });
            if (menu_page==menu_page_t::links)
            {
                if (!std::filesystem::exists(parallel_checkpoint))
                {
                    for (const auto n : sa_preset_counts())
                        actions.emplace_back("+" + std::to_string(n) + " SA", [&, n]
                        { start_parallel(editing_space, sa_preset_project_counts(n)); });
                    actions.emplace_back("自訂並行",[&] { start_parallel(editing_space); });
                }
                actions.emplace_back("新增帳戶",[&] { menu_page=menu_page_t::users; show_menu(); });
            }
            else if (menu_page==menu_page_t::users)
                actions.emplace_back("新增使用者",[&]
                {
                    begin_cloud("新增 Google 使用者",[path=settings.account_path,control=settings_control]
                    {
                        auto user=google_oauth_user_t::login(path,control,oauth_purpose_t::cloud);
                        user->download_picture(control);
                        return cloud_result_t{cloud_result_t::kind_t::login,user};
                    });
                });
            else if (menu_page==menu_page_t::projects)
                actions.emplace_back("新增專案",[&]
                {
                    name_dialog("新增專案","專案名稱",[&](std::string name)
                    {
                        begin_cloud("新增專案："+name,[user=cloud_user,name,control=settings_control]
                        { return cloud_result_t{cloud_result_t::kind_t::created_project,user,google_cloud_create_project(user,control,name)}; });
                    });
                });
            else
                actions.emplace_back("新增帳戶",[&]
                {
                    name_dialog("新增服務帳戶","服務帳戶名稱",[&](std::string name)
                    {
                        google_cloud_validate_account(name);
                        begin_cloud("新增服務帳戶："+name,[user=cloud_user,project=selected_project,name,control=settings_control]
                        {
                            google_cloud_create_account(user,control,project,name);
                            return cloud_result_t{cloud_result_t::kind_t::created_account,user,project};
                        });
                    });
                });
        }
        return actions;
    };
    // Opening the toolbar always starts at the space list; nested pages retain
    // their selection only while navigating within this dropdown workflow.
    persistent.m_toggle_accounts = [&]
    {
        if (persistent.m_account_menu) persistent.m_close_accounts();
        else { menu_page=menu_page_t::spaces; show_menu(); }
    };
    auto update_account_status = [&] { persistent.m_account_status(bool(load_state.m_session)); };
    update_account_status();
    auto begin_clear = [&](std::shared_ptr<storage_session_t> target_session,
                           std::optional<std::string> expected_clear_id = std::nullopt,
                           std::string* reject_reason = nullptr,
                           bool require_existing = false) -> bool
    {
        if (!target_session || clear_job.valid() || settings_job.valid() || cloud_job.valid())
        {
            if (reject_reason) *reject_reason = "另一個操作仍在執行，請稍後再試";
            return false;
        }
        std::set<std::string> session_accounts;
        for (const auto& [addr, unused] : target_session->accounts)
            session_accounts.insert(addr);
        std::string clear_id, prepare_err;
        if (!runtime.prepare_clear_checkpoint(
                target_session->storage_id, session_accounts, expected_clear_id, clear_id, prepare_err,
                require_existing))
        {
            const auto safe_err{redact_sensitive_text(prepare_err)};
            if (reject_reason) *reject_reason = safe_err;
            lgo::log_file("Rejected clear start: " + safe_err + "\n");
            if (persistent.m_directory_status)
                persistent.m_directory_status->set_text(safe_err);
            return false;
        }
        std::vector<std::string> target_accounts(session_accounts.begin(), session_accounts.end());
        clear_control->cancelled = false;
        clear_control->retry();
        *clear_user_cancelled = false;
        *clear_cancel_persisted = false;
        clearing_session = target_session;
        const auto target_space_id = target_session->storage_id;
        {
            std::lock_guard err_lock{*clear_cancel_err_mutex};
            clear_cancel_marker_err->clear();
            *clear_target_space_id = target_space_id;
            *clear_target_clear_id = clear_id;
            *clear_target_accounts = session_accounts;
        }
        runtime.mark_clearing(target_session, true);
        if (load_state.m_session == clearing_session)
            persistent.m_reset_view();
        clear_progress = 0;
        clear_total = 0;
        clear_control->retry_limit = load_state.m_settings.network_retries;
        for (auto& listing : persistent.m_listings)
            if (listing.session == clearing_session) listing.control->cancel();
        std::vector<std::shared_ptr<load_task_t>> cancelled;
        auto account_tasks{load_state.m_task_list};
        account_tasks.insert(account_tasks.end(), load_state.m_finished_tasks.begin(), load_state.m_finished_tasks.end());
        for (auto& task : account_tasks)
            if (task->m_session && std::ranges::any_of(task->m_session->accounts,[&](const auto& entry)
                { return clearing_session->accounts.contains(entry.first); }))
            {
                task->m_control->cancel();
                cancelled.push_back(task);
            }
        multi.interrupt();
        const auto row_id{progress_column->add_object<lgo::divy_flex_soft_t>(
            storage_content_depth, progress_column->space_x(lgo::std_margin), lgo::std_margin,
            lgo::alignment_2D{lgo::alignment_x::left, lgo::alignment_y::top})};
        auto row{progress_column->get_object_shared<lgo::divy_flex_soft_t>(row_id)};
        active_clear_ui_t ui;
        ui.space_id = target_space_id;
        ui.clear_id = clear_id;
        ui.dismissed = std::make_shared<bool>(false);
        ui.text = row->add_object_shared<lgo::text_line_scroll_std_t>(
            storage_content_depth, "清除：列出關聯帳戶全部 Drive 檔案", lgo::std_red_light, lgo::size_1D{256}, false);
        auto clear_actions{row->add_object_shared<lgo::divx_soft_t>(
            storage_content_depth, lgo::div_create_from_member{},
            lgo::size_1D{lgo::font_preference_t::default_get()[0]->leading_get()}, lgo::std_margin,
            row->space_x(lgo::std_margin),
            lgo::alignment_2D{lgo::alignment_x::left, lgo::alignment_y::top})};
        auto row_retry_holder = std::make_shared<std::weak_ptr<progress_button_t>>();
        ui.retry = clear_actions->add_object_shared<progress_button_t>(
            storage_content_depth,
            [&, space_id = target_space_id, cid = clear_id, accounts = std::move(target_accounts),
             row_dismissed = ui.dismissed, row_text = ui.text, row_retry_holder]
            {
                runtime.retry_accounts();
                if (clear_job.valid() && active_clear &&
                    active_clear->space_id == space_id && active_clear->clear_id == cid)
                    clear_control->retry();
                else
                    clear_retry_request = clear_retry_request_t{
                        space_id, cid, accounts, row_dismissed, row_text, row_retry_holder->lock()};
            },
            "重試", lgo::std_white, lgo::size_1D{32});
        *row_retry_holder = ui.retry;
        ui.retry->hide();
        clear_rows.push_back({row_id, target_space_id, clear_id, ui.dismissed, ui.text, ui.retry});
        ui.separator = clear_actions->add_object_shared<lgo::std_liney_t>(
            storage_content_depth, lgo::size_1D{lgo::font_preference_t::default_get()[0]->leading_get()}, lgo::std_white);
        ui.separator->hide();
        ui.cancel = clear_actions->add_object_shared<progress_button_t>(
            storage_content_depth,
            [user_cancelled = clear_user_cancelled, control = clear_control]
            {
                *user_cancelled = true;
                control->cancel();
            },
            "取消", lgo::std_white, lgo::size_1D{32});
        ui.confirm = clear_actions->add_object_ghost_shared<progress_button_t>(
            storage_content_depth, [dismissed = ui.dismissed] { *dismissed = true; },
            "確定", lgo::std_white, lgo::size_1D{32});
        ui.confirm->hide();
        // Hidden ordinary children still reserve their layout slots. Running
        // cancel and terminal confirm share the first slot with retry; network
        // failure moves cancel to the second slot beside the separator.
        ui.cancel->set_pos(ui.retry->get_pos());
        ui.confirm->set_pos(ui.retry->get_pos());
        active_clear = std::move(ui);
        clear_job = std::async(std::launch::async,
                               [&runtime, &multi, target = std::move(target_session),
                                control = clear_control, finalize_clear_user_cancel,
                                cancelled = std::move(cancelled), clear_id,
                                &clear_progress, &clear_total]
                               {
                                   try
                                   {
                                       // Do not delete while an old upload/publication can still mutate Drive.
                                       for (const auto& task : cancelled)
                                       {
                                           if (auto upload = std::dynamic_pointer_cast<upload_task_t>(task))
                                           {
                                               if (upload->m_prepared.valid())
                                                   upload->m_prepared.wait();
                                               upload->wait_allocations();
                                               if (upload->m_linked.valid())
                                                   upload->m_linked.wait();
                                           }
                                           if (auto download = std::dynamic_pointer_cast<download_task_t>(task))
                                               if (download->m_prepared.valid())
                                                   download->m_prepared.wait();
                                           if (auto operation = std::dynamic_pointer_cast<directory_task_t>(task))
                                               if (operation->m_operation.valid()) operation->m_operation.wait();
                                           while (multi.pending(task->m_control))
                                           {
                                               if (control->cancelled)
                                                   throw std::runtime_error{"Clear cancelled."};
                                               std::this_thread::sleep_for(std::chrono::milliseconds{5});
                                           }
                                       }
                                       return runtime.clear(target, control, clear_progress, clear_total, clear_id);
                                   }
                                   catch (...)
                                   {
                                       finalize_clear_user_cancel();
                                       throw;
                                   }
                               });
        return true;
    };
    persistent.m_clear_account = [&] { begin_clear(load_state.m_session); };
    auto restore_available_tasks = [&]
    {
        restore_tasks(&load_state,[&](const nlohmann::json& intent) -> std::shared_ptr<storage_session_t>
        {
            for (const auto& active : runtime.signed_in_sessions())
                if (!active->clearing && active->storage_id==intent.at("account_namespace").get<std::string>()) return active;
            return {};
        });
    };
    if (std::ranges::any_of(settings.spaces, &storage_space_t::signed_in))
    {
        persistent.m_directory_status->set_text("開啟空間中");
        startup_job = std::async(std::launch::async,
            [&runtime, startup_settings = settings, control = startup_control, shared = startup_shared]() mutable
            {
                std::vector<storage_space_t> ordered;
                for (const auto& space : startup_settings.spaces)
                    if (space.signed_in && space.id == startup_settings.selected_space)
                        ordered.push_back(space);
                for (const auto& space : startup_settings.spaces)
                    if (space.signed_in && space.id != startup_settings.selected_space)
                        ordered.push_back(space);
                const std::size_t worker_count = std::min<std::size_t>(ordered.size(), 4);
                std::atomic_size_t next_index{0};
                auto worker_fn = [&]
                {
                    while (!control->cancelled)
                    {
                        const auto idx = next_index.fetch_add(1);
                        if (idx >= ordered.size()) break;
                        const auto& space = ordered[idx];
                        std::shared_ptr<request_control_t> space_control;
                        {
                            std::lock_guard lock{shared->mutex};
                            if (shared->cancelled || shared->overridden_spaces.contains(space.id))
                                continue;
                            space_control = std::make_shared<request_control_t>();
                            shared->space_controls.push_back(space_control);
                        }
                        space_control->retry_limit = (startup_settings.network_retries >= 0)
                            ? std::min(startup_settings.network_retries, 1)
                            : 1;
                        startup_event_t ev{space.id, startup_settings.root_path, space.accounts, {}, {}};
                        try
                        {
                            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
                            ev.session = runtime.open_space(startup_settings, space, space_control, false, deadline);
                        }
                        catch (const std::exception& error)
                        {
                            ev.error = redact_sensitive_text(error.what());
                        }
                        std::lock_guard lock{shared->mutex};
                        shared->ready.push_back(std::move(ev));
                    }
                };
                std::vector<std::thread> workers;
                workers.reserve(worker_count);
                for (std::size_t w = 0; w < worker_count; ++w)
                    workers.emplace_back(worker_fn);
                for (auto& t : workers)
                    if (t.joinable()) t.join();
            });
    }
    while ([&]
    {
        auto frame_queue{load_state.m_session ? load_state.m_session->primary_queue() : nullptr};
        return !message_loop(&engine, &persistent, &multi, &load_state, frame_queue.get());
    }())
    {
        using namespace std::chrono_literals;
        {
            std::deque<startup_event_t> events;
            {
                std::lock_guard lock{startup_shared->mutex};
                events.swap(startup_shared->ready);
            }
            for (auto& ev : events)
            {
                bool overridden{};
                {
                    std::lock_guard lock{startup_shared->mutex};
                    overridden = startup_shared->overridden_spaces.contains(ev.space_id);
                }
                const auto space_it = std::ranges::find(settings.spaces, ev.space_id, &storage_space_t::id);
                const auto existing = runtime.signed_in_sessions();
                const bool stale_or_overridden{
                    overridden || space_it == settings.spaces.end() || !space_it->signed_in ||
                    ev.settings_root_path != settings.root_path || space_it->accounts != ev.accounts ||
                    std::ranges::any_of(existing, [&](const auto& s) { return s->storage_id == ev.space_id; })
                };
                if (stale_or_overridden)
                {
                    if (ev.session) runtime.discard_pending_session(ev.session);
                    continue;
                }
                if (ev.session)
                {
                    if (!runtime.register_session(ev.session))
                    {
                        runtime.discard_pending_session(ev.session);
                        continue;
                    }
                    if (!load_state.m_session && !persistent.m_switching && ev.space_id == settings.selected_space)
                    {
                        load_state.m_session = ev.session;
                        pos = ev.session->root;
                        google_account_t::default_shared_set(ev.session->account);
                        update_account_status();
                        persistent.m_refresh();
                        if (persistent.m_directory_status &&
                            persistent.m_directory_status->get_text() == "開啟空間中")
                            persistent.m_directory_status->set_text("");
                    }
                    restore_available_tasks();
                    const auto marker_path{ std::filesystem::path{"clear." + storage_digest(ev.space_id)} };
                    if (std::filesystem::exists(marker_path))
                    {
                        bool user_cancelled{};
                        try
                        {
                            const auto marker = nlohmann::json::parse(storage_read(marker_path), nullptr, false);
                            user_cancelled = marker.is_object() && marker.value("user_cancelled", false);
                        }
                        catch (...) {}
                        if (!user_cancelled)
                            pending_auto_clears.push_back(ev.space_id);
                    }
                }
                else if (!ev.error.empty())
                {
                    lgo::log_file("Startup space open failed: " + ev.error + "\n");
                    if (ev.space_id == settings.selected_space && !load_state.m_session)
                        persistent.m_directory_status->set_text("空間登入失敗：" + ev.error);
                }
            }
        }
        if (startup_job.valid() && startup_job.wait_for(0s) == std::future_status::ready)
        {
            try
            {
                startup_job.get();
                if (persistent.m_directory_status &&
                    persistent.m_directory_status->get_text() == "開啟空間中")
                    persistent.m_directory_status->set_text("");
            }
            catch (const std::exception& error)
            {
                const auto safe_err{ redact_sensitive_text(error.what()) };
                lgo::log_file("Startup task failed: " + safe_err + "\n");
                if (!load_state.m_session)
                    persistent.m_directory_status->set_text("空間登入失敗：" + safe_err);
            }
        }
        while (!clearing_session && !clear_job.valid() && !settings_job.valid() && !cloud_job.valid() &&
               !pending_auto_clears.empty())
        {
            const auto next_space_id = std::move(pending_auto_clears.front());
            pending_auto_clears.pop_front();
            const auto space_it = std::ranges::find(settings.spaces, next_space_id, &storage_space_t::id);
            if (space_it == settings.spaces.end() || !space_it->signed_in) continue;
            std::shared_ptr<storage_session_t> active_target;
            for (const auto& active : runtime.signed_in_sessions())
                if (active->storage_id == next_space_id) { active_target = active; break; }
            if (!active_target) continue;
            std::set<std::string> session_accounts;
            for (const auto& [addr, unused] : active_target->accounts) session_accounts.insert(addr);
            const auto ck = storage_inspect_clear_checkpoint(next_space_id, session_accounts);
            if (!ck.exists || ck.user_cancelled) continue;
            if (!ck.valid || !ck.accounts_match)
            {
                lgo::log_file("Skipping auto-clear resume: " + ck.error + "\n");
                if (persistent.m_directory_status)
                    persistent.m_directory_status->set_text(ck.error);
                continue;
            }
            const auto auto_cid = ck.clear_id.empty() ? std::nullopt : std::optional<std::string>{ck.clear_id};
            if (begin_clear(active_target, auto_cid, nullptr, true))
                break;
        }
        if (!auto_upload_dispatched && !auto_upload_paths.empty() &&
            load_state.m_session && !load_state.m_session->clearing &&
            !persistent.m_switching && !clear_job.valid() &&
            !settings_job.valid() && !cloud_job.valid() && pending_auto_clears.empty() &&
            !std::filesystem::exists("clear." + storage_digest(load_state.m_session->storage_id)))
        {
            auto_upload_dispatched = true;
            const std::string target_root{load_state.m_session->root};
            std::size_t dispatched{};
            for (const auto& upload_path : auto_upload_paths)
            {
                try
                {
                    begin_upload_batch(&load_state, load_state.m_session,
                                       std::vector<std::string>{upload_path}, target_root);
                    ++dispatched;
                }
                catch (const std::exception& error)
                {
                    lgo::log_file("Auto-upload queue failed: " + redact_sensitive_text(error.what()) + "\n");
                }
            }
            lgo::log_file("Auto-upload dispatched " + std::to_string(dispatched) + " task(s).\n");
            if (persistent.m_directory_status && dispatched > 0)
                persistent.m_directory_status->set_text("已自動排入 " + std::to_string(dispatched) + " 項備份上傳");
        }
        if (cloud_job.valid() && parallel_total && parallel_displayed!=parallel_completed->load())
        {
            parallel_displayed=parallel_completed->load();
            settings_text->set_text("建立並行配置（服務帳戶 "+std::to_string(parallel_displayed)+
                "/"+std::to_string(parallel_total)+"）",false);
        }
        if (cloud_job.valid() && cloud_job.wait_for(0s)==std::future_status::ready)
        {
            parallel_total=0;
            persistent.m_switching = false;
            settings_retry->hide();
            settings_cancel->hide();
            settings_separator->hide();
            settings_confirm->set_pos(settings_retry->get_pos());
            settings_confirm->show();
            try
            {
                auto result = cloud_job.get();
                settings_text->set_text("已完成："+settings_task_name,false);
                persistent.m_directory_status->set_text("");
                if (result.user) cloud_user=result.user;
                if (result.kind==cloud_result_t::kind_t::parallel_login)
                {
                    if (pending_parallel_counts)
                    {
                        auto counts = std::move(*pending_parallel_counts);
                        pending_parallel_counts.reset();
                        confirm_parallel(result.user, result.setup.get<std::string>(), std::move(counts));
                    }
                    else
                    {
                        configure_parallel(result.user, result.setup.get<std::string>());
                    }
                }
                else if (result.kind==cloud_result_t::kind_t::parallel_ready)
                {
                    if (settings_control->cancelled) throw std::runtime_error{"操作已取消"};
                    const auto id=result.setup.at("id").get<std::string>();
                    const auto target=result.setup.at("space").get<std::string>();
                    auto candidate=settings;
                    auto found=std::ranges::find(candidate.spaces,target.empty() ? id : target,&storage_space_t::id);
                    if (found==candidate.spaces.end())
                    {
                        if (!target.empty()) throw std::runtime_error{"空間已移除"};
                        candidate.spaces.push_back({id,"預設空間",{},false});
                        found=std::prev(candidate.spaces.end());
                    }
                    for (const auto& address : result.addresses)
                        if (std::ranges::find(found->accounts,address)==found->accounts.end())
                            found->accounts.push_back(address);
                    found->signed_in=true;
                    candidate.selected_space=found->id;
                    start_settings(candidate,"開啟空間："+found->name,[&runtime, candidate, space=*found, control=settings_control]
                    { return runtime.open_space(candidate,space,control); },false,id);
                }
                else if (result.kind==cloud_result_t::kind_t::projects)
                { projects=std::move(result.projects); menu_page=menu_page_t::projects; show_menu(); }
                else if (result.kind==cloud_result_t::kind_t::accounts)
                { services=std::move(result.accounts); menu_page=menu_page_t::services; show_menu(); }
                else if (result.kind==cloud_result_t::kind_t::created_project)
                {
                    begin_cloud("讀取專案",[user=cloud_user,control=settings_control]
                    {
                        cloud_result_t next{cloud_result_t::kind_t::projects,user};
                        next.projects=google_cloud_projects(user,control);
                        return next;
                    });
                }
                else if (result.kind==cloud_result_t::kind_t::created_account)
                    select_project(result.project);
                else
                { menu_page=menu_page_t::users; glfwFocusWindow(engine.window_get()); show_menu(); }
            }
            catch (const std::exception& error)
            {
                pending_parallel_counts.reset();
                const auto safe_err{redact_sensitive_text(error.what())};
                settings_text->set_text(settings_control->cancelled ? "已取消："+settings_task_name :
                    "失敗："+settings_task_name+"（"+safe_err+"）",false);
                persistent.m_directory_status->set_text(settings_control->cancelled ? "操作已取消" : "帳戶操作失敗");
                if (std::filesystem::exists(parallel_checkpoint)) menu_page=menu_page_t::spaces;
                show_menu();
            }
        }
        if (settings_job.valid() && settings_job.wait_for(0s) == std::future_status::ready)
        {
            try
            {
                auto result{settings_job.get()};
                const bool font_changed{fonts.empty() || result.settings.font_path != settings.font_path};
                std::unique_ptr<lgo::font_face_t> next_font;
                if (font_changed)
                    next_font = std::make_unique<lgo::font_face_t>(result.settings.font_path, lgo::std_font_size.x);
                result.settings.save();
                const auto next_log_path = log_path(result.settings);
                if (next_log_path!=lgo::get_logfile_path()) lgo::init_logfile(next_log_path);
                http_error_log_codes_set(storage_settings_t::parse_http_log_codes(result.settings.http_log_codes));
                google_batch_t::gzip_enabled_set(result.settings.batch_gzip);
                if (result.settings.content_zstd && !content_zstd_available())
                    lgo::log_file("content_zstd ignored: this build has no zstd.\n");
                google_account_t::token_retry_limit_set(result.settings.network_retries);
                network_avoid_phone_set(result.settings.avoid_phone_network);
                const bool changed_location{!result.session || !load_state.m_session ||
                    result.session->storage_id != load_state.m_session->storage_id ||
                    result.settings.root_path != settings.root_path ||
                    result.session->root != load_state.m_session->root};
                if (changed_location)
                {
                    persistent.m_reset_view();
                    pos = result.session ? result.session->root : "";
                }
                if (result.settings.root_path != settings.root_path)
                    runtime.invalidate_stale_root_sessions(result.settings.root_path);
                settings = result.settings;
                load_state.m_settings = settings;
                runtime.sync_spaces(settings.spaces);
                if (!result.finished_setup.empty())
                {
                    std::error_code error;
                    if (std::filesystem::remove(parallel_checkpoint,error))
                        std::filesystem::remove_all(std::filesystem::path{"cloud_project/parallel"}/result.finished_setup,error);
                    if (error) lgo::log_file("Parallel setup checkpoint cleanup failed: "+error.message()+"\n");
                }
                runtime.batch_request = settings.batch_request;
                runtime.batch_size = settings.batch_size;
                load_state.m_session = result.session;
                google_account_t::default_shared_set(result.session ? result.session->account : nullptr);
                update_account_status();
                restore_after_login = bool(result.session);
                if (font_changed)
                {
                    fonts.push_back(std::move(next_font));
                    lgo::font_preference_t::default_get().assign(1, fonts.back().get());
                    persistent.set_directory_header_font(settings.font_path);
                    lgo::text_line_t::reload_fonts();
                }
                settings_text->set_text("已完成："+settings_task_name,false);
                persistent.m_refresh();
                // Only operations started from the space menu return to it.
                // Closing the independent settings dialog leaves it closed.
                if (result.reopen_space_menu) persistent.m_deferred.push_back(show_menu);
            }
            catch (const std::exception& error)
            {
                const auto safe_err{redact_sensitive_text(error.what())};
                persistent.m_directory_status->set_text("空間或設定操作失敗");
                settings_text->set_text(settings_control->cancelled ?
                    "已取消："+settings_task_name : "失敗："+settings_task_name+"（"+safe_err+"）",false);
                lgo::log_file(std::string{"Space/settings operation failed: "} + safe_err + "\n");
                if (std::filesystem::exists(parallel_checkpoint))
                {
                    menu_page=menu_page_t::spaces;
                    persistent.m_deferred.push_back(show_menu);
                }
            }
            settings_retry->hide();
            settings_cancel->hide();
            settings_separator->hide();
            settings_confirm->set_pos(settings_retry->get_pos());
            settings_confirm->show();
            persistent.m_switching = false;
        }
        if (restore_after_login && !std::ranges::any_of(load_state.m_finished_tasks,
            [](const auto& task){ return task->m_result==task_result_t::signed_out; }))
        {
            restore_available_tasks();
            restore_after_login = false;
        }
        if (settings_job.valid())
        {
            if (settings_control->paused)
            {
                persistent.m_directory_status->set_text("設定更新失敗");
                settings_text->set_text("網路失敗："+settings_task_name+"（"+settings_control->reason()+"）",false);
                settings_cancel->set_pos(settings_separator->get_pos()+
                    lgo::size_2D{settings_separator->get_size().x+lgo::std_margin.x,0});
                settings_retry->show();
                settings_separator->show();
            }
            else
            {
                settings_text->set_text(settings_task_name+"（處理中）",false);
                settings_retry->hide();
                settings_separator->hide();
                settings_cancel->set_pos(settings_retry->get_pos());
            }
        }
        std::erase_if(settings_rows,[&](const auto& row)
        {
            if (!*row.second) return false;
            progress_column->remove_object(row.first);
            return true;
        });
        if (clear_retry_request)
        {
            auto req{std::exchange(clear_retry_request, std::nullopt)};
            if (clear_job.valid() || settings_job.valid() || cloud_job.valid())
            {
                if (req->row_text)
                    req->row_text->set_text("清除重試失敗：另一個操作仍在執行，請稍後再試", false);
            }
            else
            {
                std::shared_ptr<storage_session_t> matched;
                for (const auto& active : runtime.signed_in_sessions())
                    if (active->storage_id == req->space_id) { matched = active; break; }
                if (!matched)
                {
                    if (req->row_text)
                        req->row_text->set_text("清除重試失敗：空間已登出或移除", false);
                }
                else
                {
                    std::vector<std::string> current_accounts;
                    for (const auto& [addr, unused] : matched->accounts)
                        current_accounts.push_back(addr);
                    if (current_accounts != req->accounts)
                    {
                        if (req->row_retry) req->row_retry->hide();
                        if (req->row_text)
                            req->row_text->set_text("清除重試失敗：空間關聯帳戶已變更，請重新發起清除", false);
                    }
                    else
                    {
                        std::string reject_reason;
                        if (begin_clear(matched, req->clear_id, &reject_reason))
                        {
                            if (req->row_retry) req->row_retry->hide();
                            if (req->row_text)
                                req->row_text->set_text("清除重試已於新列進行中", false);
                        }
                        else
                        {
                            if (reject_reason.find("原清除作業已結束") != std::string::npos ||
                                reject_reason.find("紀錄") != std::string::npos)
                            {
                                if (req->row_retry) req->row_retry->hide();
                            }
                            if (req->row_text)
                                req->row_text->set_text(
                                    "清除重試失敗：" + (reject_reason.empty() ? std::string{"無法重新啟動清除"} : reject_reason),
                                    false);
                        }
                    }
                }
            }
        }
        std::erase_if(clear_rows, [&](const auto& row)
        {
            if (!row.dismissed || !*row.dismissed) return false;
            progress_column->remove_object(row.row_id);
            return true;
        });
        if (clear_job.valid() && active_clear)
        {
            auto& ui = *active_clear;
            const auto second_slot{ui.separator->get_pos() +
                lgo::size_2D{ui.separator->get_size().x + lgo::std_margin.x, 0}};
            if (clear_control->cancelled)
            {
                ui.text->set_text("清除：取消中", false);
                ui.retry->hide();
                ui.cancel->hide();
                ui.separator->hide();
            }
            else if (clear_control->paused)
            {
                ui.text->set_text("清除失敗：" + redact_sensitive_text(clear_control->reason()), false);
                ui.retry->show();
                ui.separator->show();
                ui.cancel->set_pos(second_slot);
            }
            else
            {
                ui.retry->hide();
                ui.separator->hide();
                ui.cancel->set_pos(ui.retry->get_pos());
                ui.text->set_text("清除：" + std::to_string(clear_progress.load()) + "/" +
                                         std::to_string(clear_total.load()), false);
            }
            if (clear_job.wait_for(0s) == std::future_status::ready)
            {
                bool failed{};
                try
                {
                    auto root{clear_job.get()};
                    runtime.cleared(clearing_session, root, ui.clear_id);
                    if (load_state.m_session == clearing_session)
                        pos = root;
                    ui.text->set_text("清除完成", false);
                    for (auto& old_row : clear_rows)
                    {
                        if (old_row.space_id == ui.space_id && old_row.dismissed != ui.dismissed)
                        {
                            if (old_row.retry) old_row.retry->hide();
                            if (old_row.text) old_row.text->set_text("清除已完成", false);
                        }
                    }
                    persistent.m_refresh();
                }
                catch (const std::exception& error)
                {
                    runtime.mark_clearing(clearing_session, false);
                    const bool user_cancelled_now = *clear_user_cancelled;
                    failed = !clear_control->cancelled && !user_cancelled_now;
                    const auto safe_err{redact_sensitive_text(error.what())};
                    if (user_cancelled_now)
                    {
                        finalize_clear_user_cancel();
                        std::string marker_err;
                        {
                            std::lock_guard err_lock{*clear_cancel_err_mutex};
                            marker_err = *clear_cancel_marker_err;
                        }
                        ui.text->set_text(marker_err.empty()
                            ? std::string{"清除：已取消"}
                            : std::string{"清除：已取消（無法寫入取消標記："} + marker_err + "）", false);
                    }
                    else
                    {
                        ui.text->set_text(clear_control->cancelled ? "清除：已取消" :
                            std::string{"清除未完成："} + safe_err, false);
                    }
                }
                {
                    std::lock_guard err_lock{*clear_cancel_err_mutex};
                    clear_target_space_id->clear();
                    clear_target_clear_id->clear();
                    clear_target_accounts->clear();
                }
                ui.cancel->hide();
                ui.retry->hide();
                ui.separator->hide();
                ui.confirm->set_pos(ui.retry->get_pos());
                if (failed)
                {
                    ui.retry->show();
                    ui.separator->show();
                    ui.confirm->set_pos(second_slot);
                }
                ui.confirm->show();
                clearing_session.reset();
                active_clear.reset();
            }
        }
        lgo::text_line_t::pending_load();
    }
    // Space membership and sign-in state are durable independently of tasks.
    settings.save();
    engine.flush();
    state.clear_state();
    if (!engine.gpu_failure_reason().empty())
        throw lgo::vulkan_unsupported_t{std::string{engine.gpu_failure_reason()}};
}

// Report fatal graphics failures after stack unwinding has stopped transfers,
// saved the unused blob queue and destroyed the window/GPU resources.
auto report_error(std::string_view title, const std::exception& error) noexcept -> void
{
    try
    {
        const std::string safe_err{redact_sensitive_text(error.what())};
        const std::string message{std::string{title} + ": " + safe_err +
                                  "\nSee the configured logfile directory for details."};
        lgo::log_file(message + "\n");
        MessageBoxW(nullptr, lgo::to_wstring(message).c_str(), L"Storage", MB_OK | MB_ICONERROR);
    }
    catch (...)
    {
    }
}

auto __stdcall wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) -> int
{
    int result{};
    try
    {
        app();
    }
    catch (const vk::SystemError& error)
    {
        report_error("Vulkan error", error);
        result = 1;
    }
    catch (const lgo::vulkan_unsupported_t& error)
    {
        report_error("Unsupported Vulkan configuration or unrecoverable GPU failure", error);
        result = 1;
    }
    catch (const std::exception& error)
    {
        report_error("Application error", error);
        result = 1;
    }
    catch (...)
    {
        try
        {
            lgo::log_file("uncaught exception: non-std exception reached wWinMain.\n");
        }
        catch (...)
        {
        }
        MessageBoxW(nullptr, L"Unknown application error. See the configured logfile directory.", L"Storage",
                    MB_OK | MB_ICONERROR);
        result = 1;
    }
    lgo::log_file("finished_all!\n");
    return result;
}
