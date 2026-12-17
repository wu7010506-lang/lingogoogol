module;

#include <nlohmann/json.hpp>

module storage.kernel.load;

import std;

import external.curl;

import lgo.dev;
import lgo.io;
import lgo.GUI;

import storage.encode;
import storage.http;
import storage.google;

namespace
{
    auto task_ids(load_task_t* task, blob_queue_t* queue, std::string key, std::size_t count = 1)
        -> std::vector<std::string>
    {
        if (task->m_control->cancelled) throw std::runtime_error{"Task cancelled."};
        if (task->m_session)
        {
            const auto type = key.starts_with("folder") ? "folder" : key.starts_with("file") ? "file" : "";
            return task_reserve(*task,key,count,{},type);
        }
        return task->m_journal ? task->m_journal->allocate(std::move(key),count,
            [queue,task](std::size_t size) { return queue->get(size,&task->m_control->cancelled,task->m_control); }) :
            queue->get(count,&task->m_control->cancelled,task->m_control);
    }

    auto entity_dispatch_done(const upload_task_t& task, std::size_t idx) -> bool
    {
        const auto* entity = task.m_entity_arr[idx].get();
        if (upload_finished(*entity)) return true;
        if (const auto* file = dynamic_cast<const upload_file_t*>(entity))
        {
            return file->m_chunk_cover_progress == file->m_size &&
                std::ranges::all_of(file->m_chunk_arr, [](const auto& c) { return c.m_transfer_end || c.m_transfer_started; }) &&
                std::ranges::all_of(file->m_chunk_arr, [](const auto& c) { return c.m_load_end || c.m_load_started; }) &&
                file->m_next_id == "null" &&
                std::ranges::all_of(file->m_pages, [](const auto& p) { return p.complete || p.started; });
        }
        const auto* folder = dynamic_cast<const upload_folder_t*>(entity);
        return folder->m_next_id == "null" &&
            std::ranges::all_of(folder->m_pages, [](const auto& p) { return p.complete || p.started; });
    }

    auto task_progress(load_task_t& task, std::uint64_t completed, std::uint64_t size,
                       const std::string& name) -> void
    {
        if (task.m_progress_bar)
            task.m_progress_bar->set_fraction(size ? double(std::max(task.m_saved_progress, completed)) / size : 0.);
        if (!task.m_progress_text)
            return; // Scheduler-only callers may have no GUI progress row.
        task.m_progress_text->set_text(
            std::format("{}：{}B/{}B {}", task.m_type == "upload" ? "上傳" : "下載",
                        std::max(task.m_saved_progress, completed), size, name), false);
    }
} // namespace

auto upload_progress_show(upload_task_t& task) -> void
{
    task_progress(task, task.m_progress, task.m_size, task.m_name);
}

auto download_progress_show(download_task_t& task) -> void
{
    task_progress(task, task.m_progress, task.m_size, task.m_name + task.m_note);
}

auto task_failure_text(const load_task_t& task) -> std::string
{
    if (task.m_error.empty()) return "網路失敗：" + task.m_label + "（" + task.m_control->reason() + "）";
    if (const auto* download = dynamic_cast<const download_task_t*>(&task))
        return "下載失敗：" + download->m_name + "（" + task.m_error + "）";
    return "未完成：" + task.m_label + "（" + task.m_error + "）";
}

auto upload_can_skip(const upload_task_t& task) -> bool
{
    if (task.m_problems.empty() || task.m_entity_arr.empty()) return false;
    // Without any of the selected files nothing would be left to upload.
    const auto roots = task.m_is_batch ? task.m_batch_paths : std::vector{task.m_entity_arr.front()->m_path_local};
    return std::ranges::any_of(roots, [&](const auto& root)
        { return !task.m_skip.contains(root) && !std::ranges::contains(task.m_problems, root, &upload_problem_t::path); });
}

auto transfer_slots(const storage_session_t* session, const storage_settings_t& settings) -> std::size_t
{
    constexpr std::size_t per_account{16}, connections_limit{512};
    const auto useful = session ? session->accounts.size() * per_account : std::size_t{};
    return std::max(settings.worker_count, std::min(useful, connections_limit));
}

auto plan_folder_page(const upload_folder_t& folder, std::size_t begin, std::size_t end, bool replay)
    -> folder_page_plan_t
{
    folder_page_plan_t plan;
    plan.next_cursor = begin;
    std::size_t length{1}; // of plan.content.dump(), without its last bracket
    while (plan.next_cursor < end)
    {
        const std::size_t element_entity_i{ folder.m_entity_arr[plan.next_cursor] };
        const upload_entity_t* element_entity{ folder.m_task->m_entity_arr[element_entity_i].get() };
        const auto account_of = [&](const std::string& id) -> std::string
        {
            return folder.m_task->m_session ? folder.m_task->m_session->owner(id) : "null";
        };
        if (element_entity->m_type == "file")
        {
            const auto* element_file{ dynamic_cast<const upload_file_t*>(element_entity) };
            plan.content.push_back(nlohmann::json{
                { "id", element_file->m_main_id },
                { "account", account_of(element_file->m_main_id) },
                { "type", "file" },
                { "name", element_file->m_name },
                { "size", element_file->m_size }
            });
        }
        else if (element_entity->m_type == "folder")
        {
            const auto* element_folder{ dynamic_cast<const upload_folder_t*>(element_entity) };
            plan.content.push_back(nlohmann::json{
                { "id", element_folder->m_main_id },
                { "account", account_of(element_folder->m_main_id) },
                { "type", "folder" },
                { "name", element_folder->m_name }
            });
        }
        else
        {
            throw std::runtime_error{"Unknown upload entity type."};
        }
        length += plan.content.back().dump().size() + 1;
        if (!replay && (plan.content.size() == 100 || length > content_size_max))
        {
            plan.content.erase(plan.content.end() - 1);
            plan.needs_next = true;
            break;
        }
        ++plan.next_cursor;
    }
    return plan;
}

auto finish_task(load_task_t& task, task_result_t result, std::string text) -> void
{
    if (task.m_result != task_result_t::active) return;
    if (result != task_result_t::completed) task.m_control->cancel();
    if (task.m_state && task.m_state->m_upload_prefetch)
        task.m_state->m_upload_prefetch->cancel_owner(task.m_control);
    if (auto* upload = dynamic_cast<upload_task_t*>(&task))
    {
        upload_run_checkpoint(*upload);
        if (task.m_state && task.m_state->m_upload_engine)
            task.m_state->m_upload_engine->cancel(task.m_control);
    }
    if (auto* download = dynamic_cast<download_task_t*>(&task); download && download->m_engine)
    {
        const bool discard = result == task_result_t::cancelled;
        if (!download->m_run && discard && task.m_journal) download_discard_saved(*task.m_journal);
        else if (task.m_state && task.m_state->m_download_engine)
            task.m_state->m_download_engine->cancel(task.m_control, discard);
    }
    // Sign-out interrupts work like process shutdown: keep its last durable
    // checkpoint, including the user's explicit pause state, for next login.
    if (task.m_journal && result != task_result_t::signed_out) task.m_journal->finish();
    else if (task.m_journal) task.m_journal->flush();
    if (result == task_result_t::signed_out) task.m_dismissed = true;
    task.m_result = result == task_result_t::cancelled ? task_result_t::cancelling : result;
    if (result == task_result_t::cancelled && text.starts_with("已取消："))
        text.replace(0, std::string_view{"已取消："}.size(), "取消中：");
    if (task.m_progress_text) task.m_progress_text->set_text(std::move(text), false);
    if (task.m_progress_bar && result == task_result_t::completed)
        task.m_progress_bar->set_fraction(1.);
    for (const auto& button : {task.m_pause_button, task.m_resume_button, task.m_retry_button, task.m_cancel_button})
        if (button) button->hide();
    if (task.m_action_separator) task.m_action_separator->hide();
    if (task.m_confirm_button && task.m_result != task_result_t::cancelling)
        task.m_confirm_button->show();
    auto& state{*task.m_state};
    state.m_finished_tasks.splice(state.m_finished_tasks.end(), state.m_task_list, task.m_self_i);
}

auto collect_finished_tasks(load_state_t& state, curl_multi_worker_t& multi) -> void
{
    using namespace std::chrono_literals;
    for (auto entry{state.m_finished_tasks.begin()}; entry != state.m_finished_tasks.end();)
    {
        auto& task{**entry};
        if (task.m_result != task_result_t::cancelling && !task.m_dismissed)
        {
            ++entry;
            continue;
        }
        // Upload callbacks contain raw entity pointers. Removing a row must not
        // free their owner before the worker, parked callbacks and futures drain.
        const auto ready = [](const auto& future)
            { return !future.valid() || future.wait_for(0s) == std::future_status::ready; };
        bool busy{multi.pending(task.m_control)};
        if (const auto upload{std::dynamic_pointer_cast<upload_task_t>(*entry)})
            busy = busy || !ready(upload->m_prepared) || upload->has_pending_allocations() ||
                   upload_run_busy(*upload) || !ready(upload->m_linked);
        if (const auto download{std::dynamic_pointer_cast<download_task_t>(*entry)})
            busy = busy || !ready(download->m_prepared) || download_run_busy(*download) ||
                   (download->m_writer && download->m_writer->has_pending_work());
        if (const auto operation{std::dynamic_pointer_cast<directory_task_t>(*entry)})
            busy = busy || !ready(operation->m_operation);
        std::erase_if(state.m_pending_parts, [&](const auto& part)
            { return part.control == task.m_control; });
        std::erase_if(state.m_parked, [&](const auto& parked)
            { return parked.request->m_control == task.m_control; });
        if (task.m_result == task_result_t::cancelling && !busy)
        {
            task.m_result = task_result_t::cancelled;
            if (task.m_progress_text)
                task.m_progress_text->set_text("已取消：" + task.m_label, false);
            if (task.m_confirm_button) task.m_confirm_button->show();
        }
        if (task.m_result != task_result_t::active && task.m_result != task_result_t::cancelling && !busy)
        {
            if (const auto download{std::dynamic_pointer_cast<download_task_t>(*entry)})
                release_download_destination(*download);
        }
        if (task.m_dismissed && task.m_result != task_result_t::cancelling)
        {
            if (!task.m_row_removed)
            {
                if (state.m_progress_column && task.m_has_row)
                    state.m_progress_column->remove_object(task.m_progress_div);
                task.m_has_row = false;
                task.m_row_removed = true;
            }
            if (!busy) { entry = state.m_finished_tasks.erase(entry); continue; }
        }
        ++entry;
    }
}

auto download_fail(download_task_t& task, const std::exception& error) -> void
{
    if (!task.m_error.empty())
        return;
    task.m_error = error.what();
    if (task.m_error.empty()) task.m_error = "未知下載錯誤";
    if (task.m_writer) task.m_writer->close_all_handles_async();
    const bool recoverable_io{ dynamic_cast<const download_io_error_t*>(&error) != nullptr };
    lgo::log_file("Download failed: recoverable=" + std::string{recoverable_io ? "1" : "0"} +
                  " files_remaining=" + std::to_string(task.m_files_remaining) + "\n");
    const auto text{task_failure_text(task)};
    if (task.m_preparation_failed)
    {
        if (task.m_progress_text) task.m_progress_text->set_text(text, false);
    }
    else if (recoverable_io)
    {
        task.m_io_paused = true;
        if (task.m_progress_text) task.m_progress_text->set_text(text, false);
        task.m_control->fail(task.m_error);
    }
    else finish_task(task, task_result_t::failed, text);
}

auto download_on_end(download_task_t& task, CURL* key,
    std::function<void(std::unique_ptr<curl_easy_t>&)> callback) -> void
{
    // Keep task/file storage alive through the last callback, even when completion
    // removes the task from the list. Recoverable I/O pauses defer finished
    // callbacks so retrying never loses in-flight chunks.
    auto owner{ std::static_pointer_cast<download_task_t>(*task.m_self_i) };
    task.m_state->m_end.emplace(key,
        [owner = std::move(owner), callback = std::move(callback)](std::unique_ptr<curl_easy_t>& easy) mutable
        {
            if (!owner->m_error.empty())
            {
                if (owner->m_io_paused && owner->m_result == task_result_t::active)
                {
                    if (easy && easy->nonempty())
                    {
                        auto idle{ std::make_unique<google_easy_t>(curl_easy_t{ easy->take_transport() }) };
                        owner->m_deferred_callbacks.emplace_back(std::move(easy), std::move(callback));
                        easy = std::move(idle);
                    }
                    else
                    {
                        owner->m_deferred_callbacks.emplace_back(std::move(easy), std::move(callback));
                    }
                }
                return;
            }
            try { callback(easy); }
            catch (const std::exception& error) { download_fail(*owner, error); }
        });
}

auto list_folder_content(google_easy_t& easy, std::string* pos, storage_session_t* session) -> nlohmann::json
{
    std::string next{ *pos };
	//Use `=` instead of `{}` when initializing `nlohmann::json` from a single `nlohmann::json` expression:
	//brace-initialization `nlohmann::json{ expr }` selects the `std::initializer_list` constructor and
	//wraps `expr` into a 1-element JSON array `[expr]`, causing runtime `type_error.305` on key lookup.
	nlohmann::json entity_arr = nlohmann::json::array();
	while (next != "null")
	{
		if (session) session->bind(easy,next);
        nlohmann::json response_data = blob_get_run(easy, next, "name,description");
		nlohmann::json response_content = nlohmann::json::parse(response_data["description"].get<std::string>());
		if (session) session->observe(next,nlohmann::json::parse(response_data["name"].get<std::string>()),response_content);
        entity_arr.insert(entity_arr.end(), response_content.begin(), response_content.end());
		next = nlohmann::json::parse(response_data["name"].get<std::string>())["next"];
	}
	return entity_arr;
}

auto file_download
(
	google_easy_t* easy,
	download_task_t* task,
	std::string pos,
	std::filesystem::path path_local
)
-> void
{
	download_file_t file{};
	file.m_task = task;
	file.m_name = lgo::path_utf8(path_local);
    file.m_path_local = lgo::path_utf8(path_local);
    file.m_source_id=pos;
    const bool restored=download_progress_restore(file);
    if (!restored)
    {
        if (task->m_session) task->m_session->bind(*easy,pos);
        file.m_size = nlohmann::json::parse(blob_get_name_run(*easy, pos))["size"];
        file.m_next_id = pos;
    }
    if (restored && file.m_complete)
    {
        if (std::filesystem::file_size(path_local)!=file.m_size)
            throw std::runtime_error{"Completed download size differs from its checkpoint."};
        if (!file.m_prefix_sha256.empty() && file.m_size > 0 &&
            storage_file_prefix_sha256(path_local, file.m_size) != file.m_prefix_sha256)
            throw std::runtime_error{"Completed download checksum differs from its checkpoint."};
    }
    else if (file.m_written)
    {
        if (std::filesystem::file_size(path_local) < file.m_written)
            throw std::runtime_error{"Saved download is shorter than its checkpoint."};
        std::filesystem::resize_file(path_local, file.m_written);
    }
    else
    {
        auto output{lgo::create_ofstream_destroy(file.m_path_local)};
        if (!output)
            throw download_io_error_t{"Cannot create download file: " + file.m_path_local};
    }
    task->m_size += file.m_size;
    task->m_progress += file.m_written;
    task->m_file_arr.emplace_back(std::move(file));
    return;
}

auto folder_download
(
	google_easy_t* easy,
	download_task_t* task,
	std::string pos,
	std::filesystem::path path_local
)
-> void
{
    // json's initializer_list constructor would wrap the returned array in another array.
    nlohmann::json obj_list = list_folder_content(*easy, &pos, task->m_session.get());
	std::filesystem::create_directories(path_local);
    task->m_directories.push_back(lgo::path_utf8(path_local));
	for (auto i : obj_list)
	{
		if (i["type"] == "folder")
		{
			folder_download
			(
				easy,
				task,
				i["id"],
				path_local / lgo::utf8_path(i["name"].get<std::string>())
			);
		}
		else if (i["type"] == "file")
		{
			file_download
			(
				easy,
				task,
				i["id"],
				path_local / lgo::utf8_path(i["name"].get<std::string>())
			);
		}
		else
		{
			throw lgo::internal_error_t{ "obj type" };
		}
	}
	return;
}

auto folder_data_add
(
    google_easy_t& easy,
    std::string last_id,
    std::string name,
    std::string parent,
    nlohmann::json content
)
-> std::string
{
	std::string id
	{
		blob_upload_run
		(
			easy,
			nlohmann::json
			{
				{ "name", name },
				{ "parent", parent },
				{ "next", "null" }
			}
			.dump(),
			content.dump()
		)
	};
	if (last_id != "null")
	{
		nlohmann::json last_json = nlohmann::json::parse(blob_get_name_run(easy, last_id));
		last_json["next"] = id;
		blob_update_name_run(easy, last_id, last_json.dump());
	}
	return id;
}

auto folder_add_many
(
    google_easy_t& easy,
    std::string pos,
    const std::vector<nlohmann::json>& entities,
    storage_session_t* session
)
-> void
{
    if (entities.empty()) return;
	nlohmann::json folder{};
	nlohmann::json folder_name{};
    std::set<std::string> existing_ids;
	while (true)
	{
        if (session) session->bind(easy,pos);
        folder = blob_get_run(easy, pos, "name,description");
        folder_name = nlohmann::json::parse(folder["name"].get<std::string>());
        const auto existing = nlohmann::json::parse(folder["description"].get<std::string>());
        if (session) session->observe(pos,folder_name,existing);
        for (const auto& entry : existing)
            existing_ids.insert(entry.at("id").get<std::string>());
        if (folder_name["next"] == "null")
        {
            break;
        }
        pos = folder_name["next"];
	}
    std::vector<nlohmann::json> pending;
    pending.reserve(entities.size());
    for (const auto& entity : entities)
    {
        const auto id = entity.at("id").get<std::string>();
        if (existing_ids.insert(id).second)
            pending.push_back(entity);
    }
    if (pending.empty()) return;

	nlohmann::json folder_content = nlohmann::json::parse(folder["description"].get<std::string>());
    std::size_t idx{};
    bool tail_dirty{};
    while (idx < pending.size())
    {
        if (folder_content.size() >= 100) break;
        folder_content.emplace_back(pending[idx]);
        if (folder_content.dump().size() > content_size_max)
        {
            folder_content.erase(folder_content.end() - 1);
            break;
        }
        tail_dirty = true;
        ++idx;
    }
    if (tail_dirty)
    {
        if (session) session->bind(easy, pos);
        blob_update_content_run(easy, pos, folder_content.dump());
    }
    while (idx < pending.size())
    {
        nlohmann::json page_content = nlohmann::json::array();
        page_content.push_back(pending[idx++]);
        while (idx < pending.size() && page_content.size() < 100)
        {
            page_content.push_back(pending[idx]);
            if (page_content.dump().size() > content_size_max)
            {
                page_content.erase(page_content.end() - 1);
                break;
            }
            ++idx;
        }
        std::string data_id;
        if (session)
        {
            const auto owner = session->choose(drive_write_quota_units);
            easy.m_account_context = session->accounts.at(owner);
            auto name = folder_name;
            name["next"] = "null";
            name["next_account"] = "null";
            data_id = blob_upload_run(easy, name.dump(), page_content.dump());
            session->remember(data_id, owner, "folder");
            folder_name["next_account"] = owner;
            session->bind(easy, pos);
        }
        else
        {
            auto name = nlohmann::json{
                {"name", folder_name["name"]},
                {"parent", folder_name["parent"]},
                {"next", "null"}
            };
            data_id = blob_upload_run(easy, name.dump(), page_content.dump());
        }
        folder_name["next"] = data_id;
        blob_update_name_run(easy, pos, folder_name.dump());
        pos = std::move(data_id);
        folder_name["next"] = "null";
        if (session) folder_name["next_account"] = "null";
    }
	return;
}

auto folder_add
(
    google_easy_t& easy,
    std::string pos,
    nlohmann::json entity,
    storage_session_t* session
)
-> void
{
    folder_add_many(easy, std::move(pos), std::vector<nlohmann::json>{std::move(entity)}, session);
}

auto folder_root_create(google_easy_t& easy) -> std::string
{
	return blob_upload_run
	(
		easy,
		nlohmann::json
		{
			{ "name", folder_root_name },
			{ "parent", "null" },
            { "parent_account", "null" },
            { "next_account", "null" },
			{ "next", "null" }
		}
		.dump(),
		nlohmann::json::array().dump()
	);
}

//This function looks for a task that has idle file and attempts to start a transfer
// and returns a boolean indicating whether it successfully started a transfer.
//If it returns false, it means that there are no transfers to start for now
// either because we must wait for other transfers to end to start a transfer
// or there is simply no tasks to run.
//This function does not modify the easy object if there are no transfers to run.
auto release_paused_task_resources(load_state_t& state,
                                   const std::shared_ptr<request_control_t>& control) -> void
{
    if (!control) return;
    if (state.m_upload_prefetch)
        state.m_upload_prefetch->cancel_owner(control);
    if (state.m_upload_engine)
        state.m_upload_engine->suspend(control);
    if (state.m_download_engine)
        state.m_download_engine->suspend(control);
    for (auto& [key, entry] : state.m_end_leases)
    {
        if (entry.control == control)
        {
            entry.lease.release();
            if (entry.on_pause_release) entry.on_pause_release();
        }
    }
    for (auto& part : state.m_pending_parts)
    {
        if (part.control == control && part.release_lease)
            part.release_lease();
    }
    for (auto& parked : state.m_parked)
    {
        if (parked.request && parked.request->m_control == control && parked.release_lease)
            parked.release_lease();
    }
}

auto transfer_begin(load_state_t* state, curl_multi_worker_t& multi, curl_easy_t&& easy, blob_queue_t* blob_queue) -> bool
{
    using namespace std::chrono_literals;

    state->m_lanes->slots_set(state->m_request_slots.load(std::memory_order_relaxed));
    for (auto entry{state->m_parked.begin()}; entry != state->m_parked.end();)
    {
        auto& request{entry->request};
        const auto owner{std::ranges::find_if(state->m_task_list,
            [&](const auto& task) { return task->m_control == request->m_control; })};
        const auto download{owner == state->m_task_list.end() ? nullptr :
                            std::dynamic_pointer_cast<download_task_t>(*owner)};
        if (request->cancelled() || (download && !download->m_error.empty() && !download->m_io_paused))
        {
            // Failed downloads drain old callbacks without scheduling more I/O.
            entry = state->m_parked.erase(entry);
            continue;
        }
        if (request->m_control && (request->m_control->user_paused || request->m_control->paused))
        {
            ++entry;
            continue;
        }
        // A completed result must survive a manual network retry unchanged.
        if (request->m_suspended && !request->has_pending_checkpoint() && !request->runnable())
        {
            ++entry;
            continue;
        }
        std::optional<payload_budget_t::lease_t> reacquired_lease;
        const bool needs_transport = !entry->request->has_pending_checkpoint() && entry->request->m_suspended;
        if (needs_transport)
        {
            if (entry->acquire_lease)
            {
                if (!entry->acquire_lease())
                {
                    ++entry;
                    continue;
                }
            }
            else if (entry->lease_bytes > 0 && state->m_payload_budget)
            {
                reacquired_lease = state->m_payload_budget->try_acquire_reserved(entry->lease_bytes, true);
                if (!reacquired_lease)
                {
                    ++entry;
                    continue;
                }
            }
        }
        auto parked{std::move(*entry)};
        state->m_parked.erase(entry);
        if (parked.request->has_pending_checkpoint())
        {
            try
            {
                parked.request->flush_confirmed();
                parked.request->checkpoint();
                parked.request->mark_checkpoint_pending(false);
                parked.request->m_suspended = false;
                parked.complete(parked.request);
                return false;
            }
            catch (const std::exception& error)
            {
                if (parked.request->m_control)
                    parked.request->m_control->fail(error.what());
                state->m_parked.push_front(std::move(parked));
                return false;
            }
        }
        if (!parked.request->m_suspended)
        {
            // A fully successful response raced with Pause. Apply it once,
            // after Continue, without issuing the remote mutation again.
            parked.complete(parked.request);
            return false;
        }
        auto* key{easy.take_transport()};
        parked.request->bind_transport(key);
        if (!parked.request->runnable())
        {
            auto* returned{parked.request->take_transport()};
            easy.bind_transport(returned);
            if (parked.release_lease) parked.release_lease();
            reacquired_lease.reset();
            state->m_parked.push_front(std::move(parked));
            return false;
        }
        parked.request->m_park_on_failure = true;
        if (reacquired_lease || parked.release_lease || parked.acquire_lease)
        {
            state->m_end_leases.emplace(key, load_state_t::end_lease_t{
                reacquired_lease ? std::move(*reacquired_lease) : payload_budget_t::lease_t{},
                parked.request->m_control,
                parked.lease_bytes,
                parked.release_lease,
                parked.acquire_lease
            });
        }
        state->m_end.emplace(key, std::move(parked.complete));
        multi.add(std::move(parked.request));
        return true;
    }

    if (task_part_begin(*state, multi, std::move(easy))) return true;

    // Rotate runnable jobs so a large copy/delete cannot monopolize all newly
    // available slots while an upload or download is also waiting for one.
    auto entry{std::ranges::find(state->m_task_list,state->m_next_transfer.lock())};
    if (entry==state->m_task_list.end()) entry=state->m_task_list.begin();
    for (auto remaining{state->m_task_list.size()}; remaining; --remaining)
    {
        auto task_ptr{*entry};
        if (++entry==state->m_task_list.end()) entry=state->m_task_list.begin();
        state->m_next_transfer=*entry;
        if (task_ptr->m_control->cancelled || task_ptr->m_control->paused || task_ptr->m_control->user_paused ||
            (task_ptr->m_session && task_ptr->m_session->clearing))
        {
            if (task_ptr->m_control->cancelled || task_ptr->m_control->paused || task_ptr->m_control->user_paused)
                release_paused_task_resources(*state, task_ptr->m_control);
            continue;
        }
        easy.clear();
        easy.m_park_on_failure = false;
        easy.m_throw_on_pause = false;
        std::shared_ptr<blob_queue_t> held_queue;
        if (task_ptr->m_session)
        {
            held_queue = task_ptr->m_session->primary_queue();
            blob_queue = held_queue.get();
            easy.m_account_context = task_ptr->m_session->account;
        }
        else
            easy.m_account_context.reset();
        easy.control_set(task_ptr->m_control);
        easy.m_park_on_failure = true;
        easy.m_journal = task_ptr->m_journal;
        if (task_ptr->m_type == "directory")
        {
            auto task{std::static_pointer_cast<directory_task_t>(task_ptr)};
            const auto total{task->m_total.load()}, completed{task->m_completed.load()};
            if (task->m_progress_bar)
                task->m_progress_bar->set_fraction(total ? double(completed) / total : 0.);
            if (task->m_progress_text)
                task->m_progress_text->set_text(task->m_label + (total ? std::format("（{}/{}）", completed, total) : "（等待中）"), false);
            if (task->m_operation.wait_for(0s) != std::future_status::ready)
            {
                if (directory_transfer_begin(*task, multi, std::move(easy))) return true;
                continue;
            }
            try
            {
                task->m_operation.get();
                if (state->m_on_directory_changed && task->m_session == state->m_session)
                    state->m_on_directory_changed(*task);
                finish_task(*task, task_result_t::completed, "已完成：" + task->m_label);
            }
            catch (const std::exception& error)
            {
                lgo::log_file("Directory operation failed: " + std::string{error.what()} + "\n");
                finish_task(*task, task_result_t::failed, "操作失敗：" + task->m_label + "（" + error.what() + "）");
            }
            return false;
        }
        if (task_ptr->m_type == "upload")
        {
            auto upload_task_ptr{ std::dynamic_pointer_cast<upload_task_t>(task_ptr) };
            if (upload_task_ptr->m_prep_queued) continue;
            if (upload_task_ptr->m_link_failed)
            {
                upload_task_ptr->m_link_failed = false;
                if (!upload_task_ptr->m_entity_arr.empty())
                    upload_complete(upload_task_ptr->m_entity_arr.front().get());
                continue;
            }
            if (upload_task_ptr->m_linked.valid())
            {
                if (upload_task_ptr->m_linked.wait_for(0s) == std::future_status::ready)
                {
                    // Keep the progress entry until publication succeeds, and propagate errors.
                    try
                    {
                        upload_task_ptr->m_linked.get();
                    }
                    catch (const std::exception& error)
                    {
                        upload_task_ptr->m_linked = {};
                        upload_task_ptr->m_link_failed = true;
                        upload_task_ptr->m_control->fail(error.what());
                        continue;
                    }
                    if (state->m_on_upload_linked &&
                        (!upload_task_ptr->m_session || !state->m_session ||
                         upload_task_ptr->m_session->storage_id == state->m_session->storage_id))
                    {
                        state->m_on_upload_linked(upload_task_ptr->m_pos.m_main_id);
                    }
                    finish_task(*upload_task_ptr, task_result_t::completed, "已完成：上傳 " + upload_task_ptr->m_name +
                        (upload_task_ptr->m_skipped ? std::format("（略過 {} 個項目）", upload_task_ptr->m_skipped) : ""));
                    return false;
                }
                continue;
            }
            if (upload_task_ptr->m_prepared.valid())
            {
                if (upload_task_ptr->m_prepared.wait_for(0s) != std::future_status::ready)
                {
                    continue;
                }
                // Consume the future so preparation failures cannot be mistaken for success.
                try
                {
                    upload_task_ptr->m_prepared.get();
                }
                catch (const std::exception& error)
                {
                    upload_task_ptr->m_preparation_failed = true;
                    upload_task_ptr->m_error = error.what();
                    upload_task_ptr->m_control->fail(error.what());
                    continue;
                }
                // Preparation has computed the complete file/folder size. Show
                // 0B/size now, before waiting for the first successful chunk.
                task_progress(*upload_task_ptr, upload_task_ptr->m_progress,
                              upload_task_ptr->m_size, upload_task_ptr->m_name);
                if (upload_task_ptr->m_end_progress==upload_task_ptr->m_entity_arr.end() &&
                    upload_task_ptr->m_problems.empty())
                {
                    upload_complete(upload_task_ptr->m_entity_arr.front().get());
                    continue;
                }
            }
            if (state->m_upload_engine && upload_engine_t::handles(*upload_task_ptr))
            {
                if (state->m_upload_engine->begin(*state, multi, easy, *upload_task_ptr)) return true;
                continue;
            }
            // Only tasks saved before pre-generated IDs existed get here: their blobs
            // were created empty beforehand and are now patched in a fixed order.

            auto entity_i{ upload_task_ptr->m_begin_progress };
            if (entity_i == upload_task_ptr->m_entity_arr.end())
            {
                continue;
            }
            if (upload_finished(**entity_i))
            { ++upload_task_ptr->m_begin_progress; continue; }
            // Multi-entity sliding window scheduler: keep up to upload_entity_window
            // active entities dispatching and pre-allocating concurrently.
            auto* task{ upload_task_ptr.get() };
            if (!task->m_scheduler_initialized)
            {
                task->m_scan_index = static_cast<std::size_t>(task->m_begin_progress - task->m_entity_arr.begin());
                task->m_scheduler_initialized = true;
            }
            for (auto it = task->m_alloc_futures.begin(); it != task->m_alloc_futures.end();)
            {
                if (it->valid() && it->wait_for(0s) == std::future_status::ready)
                {
                    try { it->get(); }
                    catch (...) {}
                    it = task->m_alloc_futures.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            std::deque<upload_alloc_result_t> ready_allocs;
            std::set<std::size_t> alloc_busy;
            {
                std::lock_guard lock{ task->m_alloc_mutex };
                ready_allocs.swap(task->m_alloc_ready);
                alloc_busy = task->m_alloc_entities_inflight;
            }
            bool alloc_failed{};
            for (auto& res : ready_allocs)
            {
                if (res.generation != task->m_alloc_generation || res.entity_index >= task->m_entity_arr.size())
                    continue;
                if (!res.error.empty())
                {
                    if (!task->m_control->cancelled)
                    {
                        task->m_control->fail(res.error);
                        alloc_failed = true;
                    }
                    continue;
                }
                auto* ent = task->m_entity_arr[res.entity_index].get();
                if (res.kind == upload_alloc_result_t::kind_t::chunk)
                {
                    auto* file = dynamic_cast<upload_file_t*>(ent);
                    if (file && file->m_chunk_cover_progress == res.expected_cover_progress &&
                        file->m_chunk_cover_progress < file->m_size)
                    {
                        file->m_chunk_arr.push_back({
                            .m_file = file,
                            .m_id = std::move(res.chunk_id),
                            .m_content_id = std::move(res.content_ids),
                            .m_size = res.batch_size
                        });
                        file->m_chunk_cover_progress += res.batch_size;
                        upload_progress_save(*file);
                    }
                }
                else if (res.kind == upload_alloc_result_t::kind_t::file_page)
                {
                    auto* file = dynamic_cast<upload_file_t*>(ent);
                    if (file && file->m_next_id == res.expected_next_id)
                        task->m_prepared_page_next[res.entity_index] = { res.expected_next_id, std::move(res.page_next_id) };
                }
                else if (res.kind == upload_alloc_result_t::kind_t::folder_page)
                {
                    auto* folder = dynamic_cast<upload_folder_t*>(ent);
                    if (folder && folder->m_next_id == res.expected_next_id)
                        task->m_prepared_page_next[res.entity_index] = { res.expected_next_id, std::move(res.page_next_id) };
                }
            }
            if (alloc_failed || task->m_control->paused || task->m_control->cancelled)
            {
                release_paused_task_resources(*state, task->m_control);
                continue;
            }

            auto dispatch_done = [&](std::size_t idx) -> bool
            {
                if (alloc_busy.contains(idx)) return false;
                return entity_dispatch_done(*task, idx);
            };
            std::erase_if(task->m_active_entities, dispatch_done);
            auto advance_begin_prefix = [&]
            {
                while (task->m_begin_progress != task->m_entity_arr.end())
                {
                    const auto head_idx = static_cast<std::size_t>(task->m_begin_progress - task->m_entity_arr.begin());
                    if (!dispatch_done(head_idx)) break;
                    task->m_prepared_page_next.erase(head_idx);
                    ++task->m_begin_progress;
                }
                const auto begin_idx = static_cast<std::size_t>(task->m_begin_progress - task->m_entity_arr.begin());
                if (task->m_scan_index < begin_idx) task->m_scan_index = begin_idx;
            };
            advance_begin_prefix();
            while (task->m_active_entities.size() < upload_entity_window && task->m_scan_index < task->m_entity_arr.size())
            {
                const auto idx = task->m_scan_index++;
                if (!dispatch_done(idx))
                    task->m_active_entities.push_back(idx);
            }
            if (task->m_active_entities.empty())
                continue;

            if (state->m_upload_prefetch)
            {
                std::size_t prefetch_budget{ upload_entity_window };
                for (const auto idx : task->m_active_entities)
                {
                    if (prefetch_budget == 0) break;
                    auto* file = dynamic_cast<upload_file_t*>(task->m_entity_arr[idx].get());
                    if (!file) continue;
                    std::size_t queued{};
                    for (std::size_t ci{}; ci < file->m_chunk_arr.size() && queued < 2 && prefetch_budget > 0; ++ci)
                    {
                        auto& c = file->m_chunk_arr[ci];
                        if (c.m_transfer_end || c.m_transfer_started) continue;
                        ++queued;
                        if (c.m_content_id.empty())
                        {
                            const auto content_count = (c.m_size + content_size_max_base64 - 1) / content_size_max_base64;
                            c.m_content_id = task_reserve(*task, "content:" + c.m_id, content_count, {}, "data");
                        }
                        if (!state->m_upload_prefetch->has_job(c.m_id))
                        {
                            if (state->m_upload_prefetch->submit({
                                    .chunk_id = c.m_id,
                                    .path_local = file->m_path_local,
                                    .offset = static_cast<std::uint64_t>(ci) * content_size_max_base64 * 100,
                                    .batch_size = c.m_size,
                                    .content_ids = c.m_content_id,
                                    .chunk_owner = task->m_session ? task->m_session->owner(c.m_id) : std::string{},
                                    .content_zstd = task->m_content_zstd,
                                    .control = task->m_control
                                }))
                            {
                                --prefetch_budget;
                            }
                        }
                    }
                }
            }

            auto launch_alloc = [&](std::size_t idx, auto&& work) -> bool
            {
                try
                {
                    task->m_alloc_futures.reserve(task->m_alloc_futures.size() + 1);
                }
                catch (const std::exception& error)
                {
                    if (!task->m_control->cancelled)
                        task->m_control->fail(error.what());
                    return false;
                }
                catch (...)
                {
                    if (!task->m_control->cancelled)
                        task->m_control->fail("Failed to reserve allocation future slot.");
                    return false;
                }

                bool inserted_busy{};
                bool registered_inflight{};
                try
                {
                    inserted_busy = alloc_busy.insert(idx).second;
                    {
                        std::lock_guard lock{ task->m_alloc_mutex };
                        task->m_alloc_entities_inflight.insert(idx);
                        ++task->m_alloc_inflight;
                        registered_inflight = true;
                    }
                }
                catch (const std::exception& error)
                {
                    if (registered_inflight)
                    {
                        std::lock_guard lock{ task->m_alloc_mutex };
                        task->m_alloc_entities_inflight.erase(idx);
                        if (task->m_alloc_inflight > 0) --task->m_alloc_inflight;
                        task->m_alloc_cv.notify_all();
                    }
                    if (inserted_busy) alloc_busy.erase(idx);
                    if (!task->m_control->cancelled)
                        task->m_control->fail(error.what());
                    return false;
                }
                catch (...)
                {
                    if (registered_inflight)
                    {
                        std::lock_guard lock{ task->m_alloc_mutex };
                        task->m_alloc_entities_inflight.erase(idx);
                        if (task->m_alloc_inflight > 0) --task->m_alloc_inflight;
                        task->m_alloc_cv.notify_all();
                    }
                    if (inserted_busy) alloc_busy.erase(idx);
                    if (!task->m_control->cancelled)
                        task->m_control->fail("Failed to register allocation.");
                    return false;
                }

                const auto generation = task->m_alloc_generation;
                std::future<void> fut;
                try
                {
                    fut = std::async(std::launch::async,
                        [task, idx, generation, work = std::forward<decltype(work)>(work)]() mutable
                        {
                            upload_alloc_result_t res;
                            res.entity_index = idx;
                            res.generation = generation;
                            bool work_failed{};
                            struct alloc_finish_guard_t
                            {
                                upload_task_t* task;
                                std::size_t idx;
                                upload_alloc_result_t* res;
                                bool* work_failed;
                                ~alloc_finish_guard_t() noexcept
                                {
                                    bool queue_failed{};
                                    const bool missing_error = *work_failed && res->error.empty();
                                    {
                                        std::lock_guard lock{ task->m_alloc_mutex };
                                        try
                                        {
                                            task->m_alloc_ready.push_back(std::move(*res));
                                        }
                                        catch (...)
                                        {
                                            queue_failed = true;
                                        }
                                        task->m_alloc_entities_inflight.erase(idx);
                                        if (task->m_alloc_inflight > 0) --task->m_alloc_inflight;
                                    }
                                    if ((queue_failed || missing_error) && !task->m_control->cancelled)
                                    {
                                        try
                                        {
                                            task->m_control->fail(queue_failed
                                                ? "Allocation result queue out of memory."
                                                : "Allocation worker failed.");
                                        }
                                        catch (...) {}
                                    }
                                    task->m_alloc_cv.notify_all();
                                }
                            } finish_guard{ task, idx, &res, &work_failed };
                            try
                            {
                                work(res);
                            }
                            catch (const std::exception& error)
                            {
                                work_failed = true;
                                try { res.error = error.what(); }
                                catch (...) {}
                            }
                            catch (...)
                            {
                                work_failed = true;
                                try { res.error = "Unknown allocation error."; }
                                catch (...) {}
                            }
                        });
                }
                catch (const std::exception& error)
                {
                    {
                        std::lock_guard lock{ task->m_alloc_mutex };
                        task->m_alloc_entities_inflight.erase(idx);
                        if (task->m_alloc_inflight > 0) --task->m_alloc_inflight;
                    }
                    task->m_alloc_cv.notify_all();
                    if (inserted_busy) alloc_busy.erase(idx);
                    if (!task->m_control->cancelled)
                        task->m_control->fail(error.what());
                    return false;
                }
                catch (...)
                {
                    {
                        std::lock_guard lock{ task->m_alloc_mutex };
                        task->m_alloc_entities_inflight.erase(idx);
                        if (task->m_alloc_inflight > 0) --task->m_alloc_inflight;
                    }
                    task->m_alloc_cv.notify_all();
                    if (inserted_busy) alloc_busy.erase(idx);
                    if (!task->m_control->cancelled)
                        task->m_control->fail("Failed to launch allocation worker.");
                    return false;
                }
                task->m_alloc_futures.push_back(std::move(fut));
                return true;
            };

            for (const auto idx : task->m_active_entities)
            {
                if (alloc_busy.size() >= upload_alloc_concurrency) break;
                if (alloc_busy.contains(idx)) continue;
                auto* ent = task->m_entity_arr[idx].get();
                if (auto* file = dynamic_cast<upload_file_t*>(ent))
                {
                    const auto unstarted_count = static_cast<std::size_t>(std::ranges::count_if(file->m_chunk_arr,
                        [](const auto& c) { return !c.m_transfer_end && !c.m_transfer_started; }));
                    if (unstarted_count < 2 && file->m_chunk_cover_progress < file->m_size)
                    {
                        if (!launch_alloc(idx,
                            [task, fallback_queue = blob_queue, main_id = file->m_main_id,
                             chunk_idx = file->m_chunk_arr.size(), cover = file->m_chunk_cover_progress,
                             file_size = file->m_size](upload_alloc_result_t& res)
                            {
                                res.kind = upload_alloc_result_t::kind_t::chunk;
                                res.expected_cover_progress = cover;
                                const auto group = "chunk-group:" + main_id + ":" + std::to_string(chunk_idx / 100);
                                const auto key = "chunk:" + main_id + ":" + std::to_string(cover);
                                const auto batch_size = (std::min)(file_size - cover, content_size_max_base64 * 100);
                                const auto content_count = (batch_size + content_size_max_base64 - 1) / content_size_max_base64;
                                const auto chunk_span = content_size_max_base64 * 100;
                                const auto remaining_group_chunks = (std::min<std::size_t>)(100,
                                    static_cast<std::size_t>((file_size - cover + chunk_span - 1) / chunk_span));
                                const auto group_units = (std::max<std::uint64_t>)(1, remaining_group_chunks) * drive_write_quota_units;
                                std::string chunk_id;
                                if (task->m_session)
                                {
                                    const auto owner_field = "owner:" + group;
                                    std::string owner;
                                    if (task->m_journal)
                                    {
                                        if (const auto saved = task->m_journal->field(owner_field))
                                            owner = saved->get<std::string>();
                                    }
                                    if (owner.empty())
                                        owner = task->m_session->choose(group_units);
                                    chunk_id = task_reserve(*task, key, 1, owner, "chunk", owner_field).front();
                                }
                                else
                                {
                                    if (!fallback_queue) throw std::runtime_error{"No account reserve is available."};
                                    chunk_id = (task->m_journal
                                        ? task->m_journal->allocate(key, 1,
                                            [fallback_queue, task](std::size_t sz) { return fallback_queue->get(sz, &task->m_control->cancelled, task->m_control); })
                                        : fallback_queue->get(1, &task->m_control->cancelled, task->m_control)).front();
                                }
                                const auto content_key = "content:" + chunk_id;
                                std::vector<std::string> content_ids;
                                if (task->m_session)
                                {
                                    content_ids = task_reserve(*task, content_key, content_count, {}, "data");
                                }
                                else
                                {
                                    content_ids = task->m_journal
                                        ? task->m_journal->allocate(content_key, content_count,
                                            [fallback_queue, task](std::size_t sz) { return fallback_queue->get(sz, &task->m_control->cancelled, task->m_control); })
                                        : fallback_queue->get(content_count, &task->m_control->cancelled, task->m_control);
                                }
                                res.chunk_id = std::move(chunk_id);
                                res.content_ids = std::move(content_ids);
                                res.batch_size = batch_size;
                            }))
                        {
                            break;
                        }
                    }
                    else if (file->m_chunk_cover_progress == file->m_size &&
                             std::ranges::all_of(file->m_chunk_arr, [](const auto& c) { return c.m_transfer_end || c.m_transfer_started; }) &&
                             std::ranges::all_of(file->m_chunk_arr, [](const auto& c) { return c.m_load_end || c.m_load_started; }) &&
                             std::ranges::none_of(file->m_pages, [](const auto& p) { return !p.complete && !p.started; }) &&
                             file->m_next_id != "null" &&
                             file->m_chunk_arr.size() - file->m_file_load_begin_progress > 100 &&
                             (!task->m_prepared_page_next.contains(idx) || task->m_prepared_page_next.at(idx).first != file->m_next_id))
                    {
                        if (!launch_alloc(idx,
                            [task, fallback_queue = blob_queue, expected_next = file->m_next_id](upload_alloc_result_t& res)
                            {
                                res.kind = upload_alloc_result_t::kind_t::file_page;
                                res.expected_next_id = expected_next;
                                res.page_next_id = task_ids(task, fallback_queue, "file-page:" + expected_next).front();
                            }))
                        {
                            break;
                        }
                    }
                }
                else if (auto* folder = dynamic_cast<upload_folder_t*>(ent))
                {
                    if (std::ranges::none_of(folder->m_pages, [](const auto& p) { return !p.complete && !p.started; }) &&
                        folder->m_next_id != "null" &&
                        plan_folder_page(*folder, folder->m_folder_load_begin_progress, folder->m_entity_arr.size(), false).needs_next &&
                        (!task->m_prepared_page_next.contains(idx) || task->m_prepared_page_next.at(idx).first != folder->m_next_id))
                    {
                        if (!launch_alloc(idx,
                            [task, fallback_queue = blob_queue, expected_next = folder->m_next_id](upload_alloc_result_t& res)
                            {
                                res.kind = upload_alloc_result_t::kind_t::folder_page;
                                res.expected_next_id = expected_next;
                                res.page_next_id = task_ids(task, fallback_queue, "folder-page:" + expected_next).front();
                            }))
                        {
                            break;
                        }
                    }
                }
            }
            if (task->m_control->paused || task->m_control->cancelled)
            {
                release_paused_task_resources(*state, task->m_control);
                continue;
            }

            const auto active_count = task->m_active_entities.size();
            const auto start_slot = task->m_dispatch_cursor % active_count;
            for (std::size_t step{}; step < active_count; ++step)
            {
                const auto slot = (start_slot + step) % active_count;
                const auto idx = task->m_active_entities[slot];
                auto* ent = task->m_entity_arr[idx].get();
                bool dispatched{};
                if (ent->m_type == "file")
                {
                    auto* file_ptr = dynamic_cast<upload_file_t*>(ent);
                    auto has_full_transferred_chunk_group = [](const upload_file_t& f) -> bool
                    {
                        const auto first = std::ranges::find_if(f.m_chunk_arr, [](const auto& c)
                        {
                            return !c.m_load_end && !c.m_load_started;
                        });
                        if (first == f.m_chunk_arr.end()) return false;
                        const auto begin = static_cast<std::size_t>(first - f.m_chunk_arr.begin());
                        const auto group_len = 100 - (begin % 100);
                        if (begin + group_len > f.m_chunk_arr.size()) return false;
                        for (std::size_t i{}; i < group_len; ++i)
                        {
                            const auto& c = f.m_chunk_arr[begin + i];
                            if (!c.m_transfer_end || c.m_load_end || c.m_load_started) return false;
                        }
                        return true;
                    };
                    const auto ready_chunk = std::ranges::find_if(file_ptr->m_chunk_arr, [&](const auto& c)
                    {
                        return !c.m_transfer_end && !c.m_transfer_started &&
                            (!state->m_upload_prefetch || state->m_upload_prefetch->is_ready(c.m_id));
                    });
                    if (has_full_transferred_chunk_group(*file_ptr))
                    {
                        upload_chunk_load_begin(multi, std::move(easy), file_ptr);
                        dispatched = true;
                    }
                    else if (ready_chunk != file_ptr->m_chunk_arr.end())
                    {
                        const auto ci = static_cast<std::size_t>(ready_chunk - file_ptr->m_chunk_arr.begin());
                        upload_chunk_transfer_begin(multi, std::move(easy), blob_queue, file_ptr, ci);
                        dispatched = true;
                    }
                    else if (file_ptr->m_chunk_cover_progress < file_ptr->m_size ||
                             std::ranges::any_of(file_ptr->m_chunk_arr, [](const auto& c) { return !c.m_transfer_end && !c.m_transfer_started; }))
                    {
                    }
                    else if (std::ranges::any_of(file_ptr->m_chunk_arr, [](const auto& c) { return !c.m_load_end && !c.m_load_started; }))
                    {
                        upload_chunk_load_begin(multi, std::move(easy), file_ptr);
                        dispatched = true;
                    }
                    else if (std::ranges::any_of(file_ptr->m_pages, [](const auto& p) { return !p.complete && !p.started; }))
                    {
                        upload_file_load_begin(multi, std::move(easy), blob_queue, file_ptr);
                        dispatched = true;
                    }
                    else if (file_ptr->m_next_id != "null")
                    {
                        const bool needs_cont = (file_ptr->m_chunk_arr.size() - file_ptr->m_file_load_begin_progress > 100);
                        if (!needs_cont)
                        {
                            upload_file_load_begin(multi, std::move(easy), blob_queue, file_ptr);
                            dispatched = true;
                        }
                        else if (const auto prep = task->m_prepared_page_next.find(idx);
                                 prep != task->m_prepared_page_next.end() && prep->second.first == file_ptr->m_next_id)
                        {
                            std::string next_id = prep->second.second;
                            upload_file_load_begin(multi, std::move(easy), blob_queue, file_ptr, std::move(next_id));
                            task->m_prepared_page_next.erase(idx);
                            dispatched = true;
                        }
                    }
                }
                else if (ent->m_type == "folder")
                {
                    auto* folder_ptr = dynamic_cast<upload_folder_t*>(ent);
                    if (std::ranges::any_of(folder_ptr->m_pages, [](const auto& p) { return !p.complete && !p.started; }))
                    {
                        upload_folder_load_begin(multi, std::move(easy), blob_queue, folder_ptr);
                        dispatched = true;
                    }
                    else if (folder_ptr->m_next_id != "null")
                    {
                        const auto plan = plan_folder_page(*folder_ptr, folder_ptr->m_folder_load_begin_progress,
                                                           folder_ptr->m_entity_arr.size(), false);
                        if (!plan.needs_next)
                        {
                            upload_folder_load_begin(multi, std::move(easy), blob_queue, folder_ptr);
                            dispatched = true;
                        }
                        else if (const auto prep = task->m_prepared_page_next.find(idx);
                                 prep != task->m_prepared_page_next.end() && prep->second.first == folder_ptr->m_next_id)
                        {
                            std::string next_id = prep->second.second;
                            upload_folder_load_begin(multi, std::move(easy), blob_queue, folder_ptr, std::move(next_id));
                            task->m_prepared_page_next.erase(idx);
                            dispatched = true;
                        }
                    }
                }
                else
                {
                    throw std::runtime_error{"Unknown upload entity type."};
                }
                if (dispatched)
                {
                    if (dispatch_done(idx))
                    {
                        task->m_active_entities.erase(task->m_active_entities.begin() + static_cast<std::ptrdiff_t>(slot));
                        task->m_dispatch_cursor = task->m_active_entities.empty() ? 0 : (slot % task->m_active_entities.size());
                    }
                    else
                    {
                        task->m_dispatch_cursor = (slot + 1) % task->m_active_entities.size();
                    }
                    advance_begin_prefix();
                    return true;
                }
            }
            continue;
        }
        else if (task_ptr->m_type == "download")
        {
            auto download_task_ptr{ std::dynamic_pointer_cast<download_task_t>(task_ptr) };
            if (download_task_ptr->m_prep_queued) continue;
            if (download_task_ptr->m_prepared.valid())
            {
                if (download_task_ptr->m_prepared.wait_for(0s) != std::future_status::ready)
                {
                    continue;
                }
                // A ready future can contain a preparation error. Consume it before
                // inspecting containers/iterators that the worker may not have initialized.
                if (!download_task_ptr->m_error.empty()) continue;
                try { download_task_ptr->m_prepared.get(); }
                catch (const std::exception& error)
                {
                    download_task_ptr->m_preparation_failed = true;
                    download_task_ptr->m_control->fail(error.what());
                    download_fail(*download_task_ptr, error);
                    continue;
                }
                if (download_task_ptr->m_engine) continue;
                download_task_ptr->m_idle_first = download_task_ptr->m_file_arr.begin();
                download_task_ptr->m_files_remaining=std::ranges::count_if(download_task_ptr->m_file_arr,[](const auto& f) { return !f.m_complete; });
                for (auto& f:download_task_ptr->m_file_arr)
                    for (auto& c:f.m_chunk_arr) c.m_file=&f;
                task_progress(*download_task_ptr, download_task_ptr->m_progress,
                              download_task_ptr->m_size, download_task_ptr->m_name);
                if (!download_task_ptr->m_files_remaining)
                {
                    // An empty directory tree is complete once its directories exist.
                    finish_task(*download_task_ptr, task_result_t::completed, "已完成：下載 " + download_task_ptr->m_name);
                    return false;
                }
                if (!download_task_ptr->m_writer)
                    download_task_ptr->m_writer = std::make_shared<download_writer_t>(state->m_payload_budget);
                for (std::size_t fi{}; fi < download_task_ptr->m_file_arr.size(); ++fi)
                {
                    auto& f = download_task_ptr->m_file_arr[fi];
                    if (f.m_complete) continue;
                    for (std::size_t ci = f.m_filesystem_progress; ci < f.m_chunk_arr.size(); ++ci)
                    {
                        auto& c = f.m_chunk_arr[ci];
                        if (!c.m_received || c.m_content.empty()) continue;
                        std::size_t raw_bytes{};
                        for (const auto& part : c.m_content) raw_bytes += part.size();
                        payload_budget_t::lease_t lease;
                        if (state->m_payload_budget)
                        {
                            if (auto acq = state->m_payload_budget->try_acquire_reserved(
                                    std::max<std::size_t>(1, raw_bytes), ci == f.m_filesystem_progress))
                                lease = std::move(*acq);
                        }
                        download_task_ptr->m_writer->enqueue_decoded_chunk(
                            fi, f.m_writer_generation, ci, f.m_path_local,
                            f.m_written, f.m_prefix_sha256, f.m_filesystem_progress,
                            download_task_ptr->m_journal != nullptr,
                            std::move(c.m_content), std::move(lease));
                        c.m_content.clear();
                    }
                }
                if (download_task_ptr->m_result!=task_result_t::active) return false;
                download_idle_update(download_task_ptr->m_file_arr.begin());
            }
            if (!download_task_ptr->m_error.empty()) continue;
            if (download_task_ptr->m_engine)
            {
                if (state->m_download_engine->begin(*state, multi, easy, *download_task_ptr)) return true;
                if (download_task_ptr->m_result != task_result_t::active) return false;
                continue;
            }
            download_writer_poll(*download_task_ptr);
            if (!download_task_ptr->m_error.empty()) continue;
            try
            {
                while (!download_task_ptr->m_deferred_callbacks.empty())
                {
                    auto next{ std::move(download_task_ptr->m_deferred_callbacks.front()) };
                    download_task_ptr->m_deferred_callbacks.pop_front();
                    try
                    {
                        next.second(next.first);
                    }
                    catch (const download_io_error_t&)
                    {
                        if (!next.second) throw;
                        download_task_ptr->m_deferred_callbacks.push_front(std::move(next));
                        throw;
                    }
                }
                if (!download_task_ptr->m_writer)
                {
                    for (auto& f : download_task_ptr->m_file_arr)
                    {
                        if (!f.m_complete && f.m_filesystem_progress < f.m_chunk_arr.size() &&
                            !f.m_chunk_arr[f.m_filesystem_progress].m_content.empty())
                        {
                            download_write_ready(f);
                            download_complete(f);
                        }
                    }
                }
            }
            catch (const std::exception& error)
            {
                download_fail(*download_task_ptr, error);
                continue;
            }
            if (download_task_ptr->m_result != task_result_t::active) return false;
            download_writer_poll(*download_task_ptr);
            if (!download_task_ptr->m_error.empty() || download_task_ptr->m_result != task_result_t::active)
                continue;
            auto file_i{ download_task_ptr->m_idle_first };
            if (file_i == download_task_ptr->m_file_arr.end())
            {
                continue;
            }
            if (file_i->m_next_id != "null" && !file_i->m_file_loading)
            {
                download_file_load_begin(multi, std::move(easy), file_i);
            }
            else if (file_i->m_chunk_load_begin_progress < file_i->m_chunk_arr.size())
            {
                download_chunk_load_begin(multi, std::move(easy), file_i);
            }
            else if (file_i->m_chunk_transfer_begin_progress < file_i->m_chunk_load_end_progress &&
                     (file_i->m_chunk_transfer_begin_progress - file_i->m_filesystem_progress) < download_prefetch_window)
            {
                if (!download_task_ptr->m_writer)
                    download_task_ptr->m_writer = std::make_shared<download_writer_t>(state->m_payload_budget);
                if (!download_chunk_transfer_begin(
                        multi, std::move(easy),
                        file_i->m_chunk_arr[file_i->m_chunk_transfer_begin_progress]))
                {
                    continue;
                }
            }
            else
            {
                // A response can complete out of order while earlier requests
                // remain in flight. Waiting is a normal scheduler state.
                download_idle_update(file_i);
                continue;
            }
            return true;
        }
        else
        {
            throw;
        }
    }
    return false;
}

//Completes other tasks that depends on the network transfer
// and updates the loading state.
auto transfer_end(load_state_t* state, std::unique_ptr<curl_easy_t>& easy) -> void
{
    auto* key{easy->interface_get()};
    auto callback{state->m_end.extract(key)};
    auto lease_node{state->m_end_leases.extract(key)};
    if (callback.empty()) throw std::logic_error{"Missing transfer completion callback."};
    if (!easy->cancelled() && (easy->m_suspended || (easy->m_control && (easy->m_control->user_paused || (easy->m_park_on_failure && easy->m_control->paused)))))
    {
        std::size_t lease_bytes{};
        std::function<void()> release_fn;
        std::function<bool()> acquire_fn;
        if (!lease_node.empty())
        {
            lease_bytes = lease_node.mapped().lease_bytes;
            lease_node.mapped().lease.release();
            if (lease_node.mapped().on_pause_release)
            {
                lease_node.mapped().on_pause_release();
                release_fn = std::move(lease_node.mapped().on_pause_release);
            }
            if (lease_node.mapped().on_unpark_acquire)
                acquire_fn = std::move(lease_node.mapped().on_unpark_acquire);
        }
        // Transfer the detached physical handle back to the foreground pool. The
        // parked object retains batch state, account, IDs, retries and callback.
        auto idle{std::make_unique<google_easy_t>(curl_easy_t{easy->take_transport()})};
        state->m_parked.push_back({std::move(easy), std::move(callback.mapped()),
                                   lease_bytes, std::move(release_fn), std::move(acquire_fn)});
        easy = std::move(idle);
    }
    else if (!easy->cancelled()) callback.mapped()(easy);
    if (easy)
    {
        easy->clear();
        easy->m_park_on_failure = false;
        easy->m_throw_on_pause = false;
    }
	return;
}

//Publish the root only after all content and metadata requests have succeeded.
auto upload_complete(upload_entity_t* entity) -> void
{
    upload_task_t* task{ entity->m_task };

    //Update task progress.
    if (task->m_end_progress!=task->m_entity_arr.end() && entity != task->m_end_progress->get())
    {
        return;
    }
    while (task->m_end_progress != task->m_entity_arr.end())
    {
        entity = task->m_end_progress->get();
        if (entity->m_type == "file")
        {
            auto file{ dynamic_cast<upload_file_t*>(entity) };
            if
            (
                file->m_load_end &&
                file->m_chunk_cover_progress == file->m_size &&
                file->m_file_load_end_progress == file->m_chunk_arr.size() &&
                file->m_chunk_load_end_progress == file->m_chunk_arr.size() &&
                file->m_chunk_transfer_end_progress == file->m_chunk_arr.size()
            )
            {
                ++task->m_end_progress;
            }
            else
            {
                break;
            }
        }
        else if (entity->m_type == "folder")
        {
            auto folder{ dynamic_cast<upload_folder_t*>(entity) };
            if (folder->m_load_end && folder->m_folder_load_end_progress == folder->m_entity_arr.size())
            {
                ++task->m_end_progress;
            }
            else
            {
                break;
            }
        }
        else
        {
            throw;
        }
    }

    if (!task->m_run) task_progress_save(*task, false);
    if (task->m_end_progress == task->m_entity_arr.end())
    {
        if (task->m_linked.valid()) return;
        if (task->m_run) upload_run_checkpoint(*task);
        if (task->m_entity_arr.empty()) return;
        std::vector<nlohmann::json> links;
        auto make_link = [&](upload_entity_t* target)
        {
            nlohmann::json link
            {
                { "type", target->m_type },
                { "name", target->m_name }
            };
            if (target->m_type == "file")
            {
                auto file{ dynamic_cast<upload_file_t*>(target) };
                link["id"] = file->m_main_id;
                link["size"] = file->m_size;
            }
            else
            {
                link["id"] = dynamic_cast<upload_folder_t*>(target)->m_main_id;
            }
            if (task->m_session) link["account"] = task->m_session->owner(link.at("id"));
            return link;
        };
        if (task->m_is_batch)
        {
            if (!task->m_top_level_indices.empty())
            {
                links.reserve(task->m_top_level_indices.size());
                for (const auto idx : task->m_top_level_indices)
                {
                    if (idx < task->m_entity_arr.size())
                        links.push_back(make_link(task->m_entity_arr[idx].get()));
                }
            }
            else
            {
                links.reserve(task->m_entity_arr.size());
                for (const auto& item : task->m_entity_arr)
                    links.push_back(make_link(item.get()));
            }
        }
        else
        {
            links.push_back(make_link(task->m_entity_arr.front().get()));
        }
        if (task->m_progress_text)
            task->m_progress_text->set_text("上傳：更新目錄 " + task->m_name, false);
        //Each worker owns its easy handle. Waiting for the previous publication prevents
        //concurrent folder_add read/modify/write operations from overwriting each other.
        //Copy the inputs so the worker never accesses task or GUI state.
        task->m_linked =
            std::async(std::launch::async,
                       [previous = task->m_state->m_upload_linked, pos = task->m_pos.m_main_id,
                        links = std::move(links), session = task->m_session, control = task->m_control,
                        journal = task->m_journal]
                       {
                           // The disk must know that everything exists before it becomes visible.
                           if (journal) journal->flush();
                           if (previous.valid())
                           {
                               previous.wait();
                           }
                           google_easy_t request;
                           if (session)
                               request.m_account_context = session->account;
                           request.control_set(control);
                           // Publication rereads the current directory. Cached GETs here could
                           // overwrite links published by other tasks after a restored upload.
                           folder_add_many(request, pos, links, session.get());
                       })
                .share();
        task->m_state->m_upload_linked = task->m_linked;
    }
    return;
}

auto upload_file_load_begin
(
    curl_multi_worker_t& multi,
    curl_easy_t&& easy,
    blob_queue_t* blob_queue,
    upload_file_t* file,
    std::string prepared_next_id
)
-> void
{
	auto pending=std::ranges::find_if(file->m_pages,[](const auto& p) { return !p.complete && !p.started; });
    const bool replay=pending!=file->m_pages.end();
    const auto begin=replay ? pending->begin : file->m_file_load_begin_progress;
	blob_opt_t blob
    {
		.m_id{ replay ? pending->id : file->m_next_id }
    };
    std::size_t chunk_count{};
    std::string next;
    if (replay) { chunk_count=pending->count; next=pending->next; }
    else if (file->m_chunk_arr.size() - begin > 100)
    {
        next = !prepared_next_id.empty()
            ? std::move(prepared_next_id)
            : task_ids(file->m_task, blob_queue, "file-page:" + blob.m_id).front();
        chunk_count = 100;
    }
    else
    {
        next = "null";
        chunk_count = file->m_chunk_arr.size() - begin;
    }
	blob.m_name =
		nlohmann::json
		{
			{ "name", lgo::path_utf8(lgo::utf8_path(file->m_path_local).filename()) },
			{ "size", file->m_size },
			{ "parent", file->m_parent->m_main_id },
			{ "next", next }
		};
	blob.m_content = nlohmann::json::array();
    for (std::size_t i{ 0 }; i < chunk_count; ++i)
    {
        blob.m_content->push_back(file->m_chunk_arr[begin + i].m_id);
    }
    if (auto session = file->m_task->m_session)
    {
        (*blob.m_name)["parent_account"] = session->owner(file->m_parent->m_main_id);
        (*blob.m_name)["next_account"] = session->owner(next);
        (*blob.m_name)["account"] = chunk_count ? session->owner(file->m_chunk_arr[begin].m_id) : "null";
        session->bind(easy,blob.m_id);
    }
    google_easy_t easy_google{ std::move(easy) };
    if (file->m_task->m_write_mode == upload_write_mode_t::generated_post)
        blob_create_prepare(easy_google, blob);
    else
    {
        easy_google.path_set("/drive/v3");
        blob_update(easy_google, blob);
    }
    //Get the key to `m_state->m_end` first before `easy_google` is moved.
    CURL* key{ easy_google.interface_get() };
    const auto prev_next = file->m_next_id;
    const auto prev_begin = file->m_file_load_begin_progress;
    if (replay) pending->started=true;
    else
    {
        file->m_pages.push_back({blob.m_id,next,begin,chunk_count,false,true});
        file->m_next_id=next;
        file->m_file_load_begin_progress+=chunk_count;
    }
    try
    {
        upload_progress_save(*file, true); // Durable page identity before remote mutation.
        multi.add(std::move(easy_google));
    }
    catch (...)
    {
        if (replay) pending->started=false;
        else
        {
            file->m_pages.pop_back();
            file->m_next_id=prev_next;
            file->m_file_load_begin_progress=prev_begin;
        }
        throw;
    }
    file->m_task->m_state->m_end.emplace
    (
        key,
        std::bind
        (
            upload_file_load_end,
            std::placeholders::_1,
            file,
            begin,
            chunk_count
        )
    );
    return;
}

auto upload_file_load_end
(
    std::unique_ptr<curl_easy_t>&,
    upload_file_t* file,
    std::uint64_t begin_i,
    std::uint64_t chunk_count
)
-> void
{
    for (std::uint64_t i{ 0 }; i < chunk_count; ++i)
    {
        file->m_chunk_arr[begin_i + i].m_link_end = true;
    }
    while
    (
        file->m_file_load_end_progress < file->m_chunk_arr.size() &&
        file->m_chunk_arr[file->m_file_load_end_progress].m_link_end
    )
    {
        ++file->m_file_load_end_progress;
    }
    if (begin_i + chunk_count == file->m_chunk_arr.size())
    {
        file->m_load_end = true;
    }
    for (auto& p:file->m_pages) if (p.begin==begin_i) p.complete=true;
    if (upload_finished(*file))
        upload_retire_finished_file(*file);
    else
        upload_progress_save(*file);
    task_progress_save(*file->m_task);
    upload_complete(file);
    return;
}

auto upload_chunk_load_begin(curl_multi_worker_t& multi, curl_easy_t&& easy, upload_file_t* file) -> void
{
    const auto first=std::ranges::find_if(file->m_chunk_arr,[](const auto& c) { return !c.m_load_end && !c.m_load_started; });
    const auto begin=static_cast<std::size_t>(first-file->m_chunk_arr.begin());
    file->m_task->m_session->bind(easy,first->m_id);
    google_batch_t batch{ std::move(easy) };
    batch.path_set("/drive/v3");
    std::size_t chunk_count{};
    while (begin+chunk_count<file->m_chunk_arr.size() && chunk_count<100-begin%100 &&
           !file->m_chunk_arr[begin+chunk_count].m_load_end && !file->m_chunk_arr[begin+chunk_count].m_load_started)
        ++chunk_count;
    for (std::uint64_t i{ 0 }; i < chunk_count; ++i)
    {
        upload_chunk_t& chunk{ file->m_chunk_arr[begin + i] };
        nlohmann::json id_array = nlohmann::json::array();
        for (std::uint64_t j{ 0 }; j < chunk.m_content_id.size(); ++j)
        {
            id_array.push_back(chunk.m_content_id[j]);
        }
        blob_opt_t blob
        {
            .m_id{ chunk.m_id },
            .m_name
            {
                nlohmann::json
                {
                    { "parent", file->m_main_id },
                    { "parent_account", file->m_task->m_session->owner(file->m_main_id) },
                    { "account", file->m_task->m_session->owner(chunk.m_content_id.front()) }
                }
            },
            .m_content{ id_array }
        };
        if (file->m_task->m_write_mode == upload_write_mode_t::generated_post)
            blob_create_prepare(batch, blob);
        else
            blob_update(batch, blob);
        chunk.m_load_started=true;
    }
    batch.method_post();
    //Get the key to `m_state->m_end` first before `batch` is moved.
    CURL* key{ batch.interface_get() };

    file->m_task->m_state->m_end.emplace
    (
        key,
        std::bind
        (
            upload_chunk_load_end,
            std::placeholders::_1,
            file,
            begin,
            chunk_count
        )
    );
    file->m_chunk_load_begin_progress = begin+chunk_count;
    task_batch_submit(*file->m_task->m_state,multi,std::move(batch));
    return;
}

auto upload_chunk_load_end
(
    std::unique_ptr<curl_easy_t>&,
    upload_file_t* file,
    std::uint64_t begin_i,
    std::uint64_t chunk_count
)
-> void
{
    for (std::uint64_t i{ 0 }; i < chunk_count; ++i)
    {
        file->m_chunk_arr[begin_i + i].m_load_end = true;
    }
    while
    (
        file->m_chunk_load_end_progress < file->m_chunk_arr.size() &&
        file->m_chunk_arr[file->m_chunk_load_end_progress].m_load_end
    )
    {
        ++file->m_chunk_load_end_progress;
    }
    if (upload_finished(*file))
    {
        upload_retire_finished_file(*file);
    }
    else
    {
        upload_progress_save(*file);
        upload_retire_chunks_after_load(*file, static_cast<std::size_t>(begin_i), static_cast<std::size_t>(chunk_count));
    }
    task_progress_save(*file->m_task);
    upload_complete(file);
    return;
}

auto upload_chunk_transfer_begin
(
    curl_multi_worker_t& multi,
    curl_easy_t&& easy,
    blob_queue_t*,
    upload_file_t* file,
    std::size_t chunk_index
)
-> void
{
    auto first = chunk_index < file->m_chunk_arr.size()
        ? file->m_chunk_arr.begin() + static_cast<std::ptrdiff_t>(chunk_index)
        : std::ranges::find_if(file->m_chunk_arr,[](const auto& c) { return !c.m_transfer_end && !c.m_transfer_started; });
    const bool existing=first!=file->m_chunk_arr.end();
    const auto index=static_cast<std::size_t>(first-file->m_chunk_arr.begin());
    if (!existing)
    {
        const auto group="chunk-group:"+file->m_main_id+":"+std::to_string(index/100);
        const auto key="chunk:"+file->m_main_id+":"+std::to_string(file->m_chunk_cover_progress);
        const auto chunk_span = content_size_max_base64 * 100;
        const auto remaining_group_chunks = std::min<std::size_t>(100,
            static_cast<std::size_t>((file->m_size - file->m_chunk_cover_progress + chunk_span - 1) / chunk_span));
        const auto owner=task_owner(*file->m_task,group,
            std::max<std::uint64_t>(1, remaining_group_chunks) * drive_write_quota_units);
        file->m_chunk_arr.push_back({.m_file=file,.m_id=task_reserve(*file->m_task,key,1,owner,"chunk").front()});
    }
    auto& chunk=file->m_chunk_arr[index];
    std::uint64_t batch_size{ existing ? chunk.m_size : std::min(file->m_size - file->m_chunk_cover_progress, content_size_max_base64 * 100) };
    //Divide and round up.
    std::uint64_t content_count{ (batch_size + content_size_max_base64 - 1) / content_size_max_base64 };
    if (chunk.m_content_id.empty()) chunk.m_content_id = task_reserve(*file->m_task,"content:"+chunk.m_id,content_count,{},"data");
    file->m_task->m_session->bind(easy,chunk.m_content_id.front());
    chunk.m_size = batch_size;
    google_batch_t batch{ std::move(easy) };
    batch.path_set("/drive/v3");
    payload_budget_t::lease_t budget_lease;
    auto prepared = (file->m_task->m_state && file->m_task->m_state->m_upload_prefetch)
        ? file->m_task->m_state->m_upload_prefetch->try_take(chunk.m_id)
        : std::nullopt;
    if (prepared)
    {
        if (!prepared->error.empty())
            throw lgo::error_t{ prepared->error };
        budget_lease = std::move(prepared->lease);
        for (const auto& blob : prepared->blobs)
        {
            if (file->m_task->m_write_mode == upload_write_mode_t::generated_post)
                blob_create_prepare(batch, blob);
            else
                blob_update(batch, blob);
        }
    }
    else
    {
        std::ifstream stream{ lgo::create_ifstream(file->m_path_local) };
        stream.seekg(static_cast<std::uint64_t>(index*content_size_max_base64*100));
        for (std::uint64_t i{ 0 }; i < content_count; ++i)
        {
            std::uint64_t size{};
            if (i == content_count - 1)
            {
                size = batch_size - (content_count - 1) * content_size_max_base64;
            }
            else
            {
                size = content_size_max_base64;
            }
            blob_str_opt_t blob
            {
                .m_id{ chunk.m_content_id[i] },
                .m_name
                {
                    nlohmann::json
                    {
                        { "parent", chunk.m_id },
                        { "parent_account", file->m_task->m_session->owner(chunk.m_id) }
                    }
                    .dump()
                }
            };
            std::string content( size, 0 );
            stream.read(content.data(), size);
            if (stream.gcount() != static_cast<std::streamsize>(size))
            {
                throw lgo::error_t{ "The upload source could not be read completely: " + file->m_path_local };
            }
            auto name = nlohmann::json::parse(*blob.m_name);
            blob.m_content = content_blob_encode(std::move(content), file->m_task->m_content_zstd, name);
            blob.m_name = name.dump();
            if (file->m_task->m_write_mode == upload_write_mode_t::generated_post)
                blob_create_prepare(batch, blob);
            else
                blob_update(batch, blob);
        }
    }
    batch.method_post();
    //Get the key to `m_state->m_end` first before `batch` is moved.
    CURL* key{ batch.interface_get() };
    chunk.m_transfer_started=true;
    if (!existing) file->m_chunk_cover_progress += batch_size;
    upload_progress_save(*file);

    const auto lease_bytes = budget_lease.bytes();
    if (budget_lease)
    {
        file->m_task->m_state->m_end_leases.emplace(
            key,
            load_state_t::end_lease_t{ std::move(budget_lease), file->m_task->m_control, lease_bytes }
        );
    }
    file->m_task->m_state->m_end.emplace
    (
        key,
        [file, index]
        (std::unique_ptr<curl_easy_t>& easy_arg)
        {
            upload_chunk_transfer_end(easy_arg, file, index);
        }
    );
    task_batch_submit(*file->m_task->m_state,multi,std::move(batch));
    return;
}

auto upload_chunk_transfer_end(std::unique_ptr<curl_easy_t>&, upload_file_t* file, std::size_t chunk_i) -> void
{
    upload_chunk_t& chunk{ file->m_chunk_arr[chunk_i] };
    chunk.m_transfer_end = true;
    const auto chunk_size = chunk.m_size;
    upload_task_t* task{ file->m_task };
    while
    (
        file->m_chunk_transfer_end_progress < file->m_chunk_arr.size() &&
        file->m_chunk_arr[file->m_chunk_transfer_end_progress].m_transfer_end
    )
    {
        ++file->m_chunk_transfer_end_progress;
    }
    task->m_progress += chunk_size;
    if (task->m_state && chunk_size > 0)
        task->m_state->m_upload_raw_bytes.fetch_add(chunk_size, std::memory_order_relaxed);
    if (upload_finished(*file))
    {
        upload_retire_finished_file(*file);
    }
    else
    {
        upload_progress_save(*file);
        upload_retire_chunk_after_transfer(*file, chunk_i);
    }
    task_progress_save(*task);
    task_progress(*task, task->m_progress, task->m_size, task->m_name);
    upload_complete(file);
    return;
}

auto upload_folder_load_begin
(
    curl_multi_worker_t& multi,
    curl_easy_t&& easy,
    blob_queue_t* blob_queue,
    upload_folder_t* folder,
    std::string prepared_next_id
)
-> void
{
	auto pending=std::ranges::find_if(folder->m_pages,[](const auto& p) { return !p.complete && !p.started; });
    const bool replay=pending!=folder->m_pages.end();
    const auto begin=replay ? pending->begin : folder->m_folder_load_begin_progress;
    const auto end=replay ? begin+pending->count : folder->m_entity_arr.size();
    std::string next=replay ? pending->next : "null";
	blob_opt_t blob
    {
        .m_id{ replay ? pending->id : folder->m_next_id }
    };
    auto plan = plan_folder_page(*folder, begin, end, replay);
    auto cursor = plan.next_cursor;
    blob.m_content = std::move(plan.content);
    if (!replay && plan.needs_next)
    {
        next = !prepared_next_id.empty()
            ? std::move(prepared_next_id)
            : task_ids(folder->m_task, blob_queue, "folder-page:" + blob.m_id).front();
    }
    //Modify `m_name` after `m_content` here because it needs `folder->m_next_id`,
    // which get updated during the evaluation of `m_content`.
	blob.m_name =
		nlohmann::json
		{
			{ "name", folder->m_name },
			{ "parent", folder->m_parent->m_main_id },
			{ "next", next }
		};
    if (auto session = folder->m_task->m_session)
    {
        (*blob.m_name)["parent_account"] = session->owner(folder->m_parent->m_main_id);
        (*blob.m_name)["next_account"] = session->owner(next);
        session->bind(easy,blob.m_id);
    }
    google_easy_t easy_google{ std::move(easy) };
    if (folder->m_task->m_write_mode == upload_write_mode_t::generated_post)
        blob_create_prepare(easy_google, blob);
    else
    {
        easy_google.path_set("/drive/v3");
        blob_update(easy_google, blob);
    }
    //Get the key to `m_state->m_end` first before `easy_google` is moved.
    CURL* key{ easy_google.interface_get() };
    const auto prev_next = folder->m_next_id;
    const auto prev_begin = folder->m_folder_load_begin_progress;
    if (replay) pending->started=true;
    else
    {
        folder->m_pages.push_back({blob.m_id,next,begin,cursor-begin,false,true});
        folder->m_folder_load_begin_progress=cursor;
        folder->m_next_id=next;
    }
    try
    {
        upload_progress_save(*folder, true);
        multi.add(std::move(easy_google));
    }
    catch (...)
    {
        if (replay) pending->started=false;
        else
        {
            folder->m_pages.pop_back();
            folder->m_folder_load_begin_progress=prev_begin;
            folder->m_next_id=prev_next;
        }
        throw;
    }
    const std::uint64_t entry_count = cursor - begin;
    folder->m_task->m_state->m_end.emplace
    (
        key,
        std::bind
        (
            upload_folder_load_end,
            std::placeholders::_1,
            folder,
            begin,
            entry_count
        )
    );
    return;
}

auto upload_folder_load_end
(
    std::unique_ptr<curl_easy_t>&,
    upload_folder_t* folder,
    std::uint64_t begin_i,
    std::uint64_t entity_count
)
-> void
{
    for (std::uint64_t i{ 0 }; i < entity_count; ++i)
    {
        folder->m_entity_load_end[begin_i + i] = true;
    }
    while
    (
        folder->m_folder_load_end_progress < folder->m_entity_arr.size() &&
        folder->m_entity_load_end[folder->m_folder_load_end_progress]
    )
    {
        ++folder->m_folder_load_end_progress;
    }
    if (begin_i + entity_count == folder->m_entity_arr.size())
    {
        folder->m_load_end = true;
    }
    for (auto& p:folder->m_pages) if (p.begin==begin_i) p.complete=true;
    if (upload_finished(*folder))
        upload_retire_finished_folder(*folder);
    else
        upload_progress_save(*folder, true);
    task_progress_save(*folder->m_task);
    upload_complete(folder);
    return;
}

// Byte totals alone cannot prove a folder is complete: empty files may still
// have metadata requests in flight. Keep their task alive until every file finishes.
auto download_complete(download_file_t& file) -> void
{
    if (file.m_complete || file.m_file_loading || file.m_next_id != "null" ||
        file.m_filesystem_progress != file.m_chunk_arr.size())
    {
        return;
    }
    if (file.m_written != file.m_size)
        throw std::runtime_error{ "Downloaded size differs from the declared size." };
    auto& task{ *file.m_task };
    if (task.m_writer)
        task.m_writer->close_file_async(static_cast<std::size_t>(&file - task.m_file_arr.data()));
    if (task.m_journal)
    {
        try
        {
            file.m_complete = true;
            download_progress_save(file, true);
            if (task.m_files_remaining <= 1)
                task.m_journal->flush();
        }
        catch (const std::exception& error)
        {
            file.m_complete = false;
            throw download_io_error_t{ std::string{"Cannot persist file completion: "} + error.what() };
        }
    }
    else
    {
        file.m_complete = true;
    }
    if (--task.m_files_remaining == 0)
    {
        if (task.m_progress != task.m_size)
            throw std::runtime_error{ "Downloaded size differs from the declared size." };
        finish_task(task, task_result_t::completed, "已完成：下載 " + task.m_name);
    }
}

//Update the idle status of the file and its task after beginning a load or transfer.
//This function only moves the `m_idle_first` pointer forward.
//Moving it backward is the task of the `_end` functions.
auto download_idle_update(std::vector<download_file_t>::iterator file_i) -> void
{
    download_task_t* task{ file_i->m_task };
    while (file_i != task->m_file_arr.end())
    {
        if
        (
            !file_i->m_complete && ((!file_i->m_file_loading && file_i->m_next_id != "null") ||
            file_i->m_chunk_load_begin_progress < file_i->m_chunk_arr.size() ||
            (file_i->m_chunk_transfer_begin_progress < file_i->m_chunk_load_end_progress &&
             (file_i->m_chunk_transfer_begin_progress - file_i->m_filesystem_progress) < download_prefetch_window))
        )
        {
            file_i->m_idle = true;
            file_i->m_task->m_idle_first = file_i;
            return;
        }
        file_i->m_idle = false;
        ++file_i;
    }
    task->m_idle_first = file_i;
    return;
}

auto download_file_load_begin
(
    curl_multi_worker_t& multi,
    curl_easy_t&& easy,
    std::vector<download_file_t>::iterator file_i
)
-> void
{
    if (file_i->m_task->m_session) file_i->m_task->m_session->bind(easy,file_i->m_next_id);
    google_easy_t easy_google{ std::move(easy) };
    blob_get(easy_google, file_i->m_next_id, "name,description");
    //Get the key to `m_state->m_end` first before `easy_google` is moved.
    CURL* key{ easy_google.interface_get() };
    multi.add(std::move(easy_google));

    file_i->m_file_loading = true;
    download_on_end
    (
        *file_i->m_task,
        key,
        std::bind(download_file_load_end, std::placeholders::_1, file_i)
    );
    download_idle_update(file_i);
    return;
}

auto download_file_load_end(std::unique_ptr<curl_easy_t>& easy, std::vector<download_file_t>::iterator file_i) -> void
{
    nlohmann::json payload = nlohmann::json::parse(easy->payload());
    nlohmann::json blob_name = nlohmann::json::parse(payload["name"].get<std::string>());
    nlohmann::json blob_content = nlohmann::json::parse(payload["description"].get<std::string>());
    if (!blob_content.is_array() || blob_content.size() > 100)
        throw std::runtime_error{ "File chunk index must be an array of at most 100 IDs." };
    if (file_i->m_task->m_session)
        file_i->m_task->m_session->observe(file_i->m_next_id,blob_name,blob_content);
    file_i->m_next_id = blob_name["next"];
    for (const auto& i : blob_content)
    {
        download_chunk_t chunk;
        chunk.m_file = &*file_i;
        chunk.m_id = i.get<std::string>();
        file_i->m_chunk_arr.push_back(std::move(chunk));
    }
    while (file_i->m_chunk_load_begin_progress<file_i->m_chunk_arr.size() && file_i->m_chunk_arr[file_i->m_chunk_load_begin_progress].m_loaded)
        ++file_i->m_chunk_load_begin_progress;
    file_i->m_chunk_load_end_progress=std::max(file_i->m_chunk_load_end_progress,file_i->m_filesystem_progress);
    file_i->m_chunk_transfer_begin_progress=std::max(file_i->m_chunk_transfer_begin_progress,file_i->m_filesystem_progress);
    file_i->m_file_loading = false;
    download_progress_save(*file_i);

    // An empty file has no chunk work to schedule. Skip it while preserving
    // earlier files whose responses may also have made them runnable.
    download_idle_update(std::min(file_i, file_i->m_task->m_idle_first));
    download_complete(*file_i);
    return;
}

auto download_chunk_load_begin
(
    curl_multi_worker_t& multi,
    curl_easy_t&& easy,
    std::vector<download_file_t>::iterator file_i
)
-> void
{
    if (file_i->m_task->m_session)
        file_i->m_task->m_session->bind(easy,file_i->m_chunk_arr[file_i->m_chunk_load_begin_progress].m_id);
    google_batch_t batch{ std::move(easy) };
    batch.path_set("/drive/v3");
    std::size_t i_begin{ file_i->m_chunk_load_begin_progress };
    std::size_t i_end{ std::min(i_begin + 100, file_i->m_chunk_arr.size()) };
    if (auto session = file_i->m_task->m_session)
        for (auto i=i_begin+1;i<i_end;++i)
            if (file_i->m_chunk_arr[i].m_loaded ||
                session->owner(file_i->m_chunk_arr[i].m_id)!=session->owner(file_i->m_chunk_arr[i_begin].m_id))
            { i_end=i; break; }
    for (auto i=i_begin+1;i<i_end;++i)
        if (file_i->m_chunk_arr[i].m_loaded) { i_end=i; break; }
    for (std::size_t i{ i_begin }; i < i_end; ++i)
    {
        blob_get(batch, file_i->m_chunk_arr[i].m_id, "name,description");
    }
    batch.method_post();
    //Get the key to `m_state->m_end` first before `batch` is moved.
    CURL* key{ batch.interface_get() };

    file_i->m_chunk_load_begin_progress = i_end;
    while (file_i->m_chunk_load_begin_progress<file_i->m_chunk_arr.size() &&
           file_i->m_chunk_arr[file_i->m_chunk_load_begin_progress].m_loaded)
        ++file_i->m_chunk_load_begin_progress;
    download_on_end
    (
        *file_i->m_task,
        key,
        std::bind(download_chunk_load_end, std::placeholders::_1, file_i, i_begin)
    );
    download_idle_update(file_i);
    task_batch_submit(*file_i->m_task->m_state,multi,std::move(batch));
    return;
}

auto download_chunk_load_end
(
    std::unique_ptr<curl_easy_t>& easy,
    std::vector<download_file_t>::iterator file_i,
    std::size_t i_begin
)
-> void
{
    auto& batch{ dynamic_cast<google_batch_t&>(*easy) };
    for (std::uint64_t i{ 0 }; i < batch.part_count(); ++i)
    {
        download_chunk_t& chunk{ file_i->m_chunk_arr[i_begin + i] };
        nlohmann::json payload = nlohmann::json::parse(batch.response_get(i).body_get());
        nlohmann::json content_id_arr = nlohmann::json::parse(payload["description"].get<std::string>());
        if (!content_id_arr.is_array() || content_id_arr.empty() || content_id_arr.size() > 100)
            throw std::runtime_error{ "Chunk content index must contain 1 to 100 IDs." };
        if (file_i->m_task->m_session)
            file_i->m_task->m_session->observe(chunk.m_id,
                nlohmann::json::parse(payload.at("name").get<std::string>()),content_id_arr);
        chunk.m_content_id.resize(content_id_arr.size());
        std::ranges::copy(content_id_arr, chunk.m_content_id.begin());
        chunk.m_loaded = true;
    }

    //Update m_chunk_load_end_progress.
    //Some previous chunks can be loading while these chunks finish loading,
    // so first check if all of the previous chunks have finished loading (file_i->m_chunk_load_end_progress == i_begin).
    if (file_i->m_chunk_load_end_progress == i_begin)
    {
        file_i->m_chunk_load_end_progress += batch.part_count();
        while
        (
            file_i->m_chunk_load_end_progress < file_i->m_chunk_arr.size() &&
            file_i->m_chunk_arr[file_i->m_chunk_load_end_progress].m_loaded
        )
        {
            ++file_i->m_chunk_load_end_progress;
        }
    }
    download_progress_save(*file_i);

    // A later index batch may finish before the first pending batch. It does
    // not make content runnable until the contiguous loaded prefix advances.
    // Recompute from the earliest candidate so other runnable files stay visible.
    download_idle_update(std::min(file_i, file_i->m_task->m_idle_first));
    return;
}

auto download_chunk_transfer_begin(curl_multi_worker_t& multi, curl_easy_t&& easy, download_chunk_t& chunk) -> bool
{
    auto& file = *chunk.m_file;
    auto& task = *file.m_task;
    const auto chunk_i = static_cast<std::size_t>(&chunk - file.m_chunk_arr.data());
    std::shared_ptr<payload_budget_t::lease_t> shared_lease;
    if (task.m_state && task.m_state->m_payload_budget)
    {
        const bool is_head = (chunk_i == file.m_filesystem_progress);
        const std::size_t est_bytes = std::max<std::size_t>(
            1, chunk.m_content_id.size() * content_size_max_base64 * 2);
        auto acquired = task.m_state->m_payload_budget->try_acquire_reserved(est_bytes, is_head);
        if (!acquired)
            return false;
        shared_lease = std::make_shared<payload_budget_t::lease_t>(std::move(*acquired));
    }

    std::size_t request_count{ chunk.m_content_id.size() };
    if (task.m_session) task.m_session->bind(easy, chunk.m_content_id.front());
    google_batch_t batch{ std::move(easy) };
    batch.path_set("/drive/v3");
    for (std::size_t i{ 0 }; i < request_count; ++i)
    {
        blob_get(batch, chunk.m_content_id[i], "name,description");
    }
    batch.method_post();
    //Get the key to `m_state->m_end` first before `batch` is moved.
    CURL* key{ batch.interface_get() };

    ++file.m_chunk_transfer_begin_progress;
    while (file.m_chunk_transfer_begin_progress < file.m_chunk_arr.size() &&
           file.m_chunk_arr[file.m_chunk_transfer_begin_progress].m_received)
        ++file.m_chunk_transfer_begin_progress;
    download_on_end
    (
        task,
        key,
        [file_ptr = &file, chunk_i, shared_lease = std::move(shared_lease)](std::unique_ptr<curl_easy_t>& res)
        {
            download_chunk_transfer_end(res, file_ptr, chunk_i, shared_lease);
        }
    );
    download_idle_update
    (
        task.m_file_arr.begin() + (&file - task.m_file_arr.data())
    );
    task_batch_submit(*task.m_state, multi, std::move(batch));
    return true;
}

//We can't use an iterator nor an address for `chunk` because this file may still be loading,
// so m_chunk_arr may be modified, invalidating the iterator.
auto download_chunk_transfer_end(std::unique_ptr<curl_easy_t>& easy, download_file_t* file, std::size_t chunk_i,
                                 std::shared_ptr<payload_budget_t::lease_t> shared_lease) -> void
{
    google_batch_t& batch{ dynamic_cast<google_batch_t&>(*easy) };
    download_chunk_t& chunk{ file->m_chunk_arr[chunk_i] };
    chunk.m_received = true;
    chunk.m_response_key = easy->checkpoint_key();
    auto& task = *file->m_task;
    if (task.m_writer)
    {
        std::vector<std::string> raw_parts;
        raw_parts.reserve(batch.part_count());
        std::size_t raw_bytes{};
        for (std::uint64_t i{ 0 }; i < batch.part_count(); ++i)
        {
            raw_parts.push_back(batch.response_get(i).body_get());
            raw_bytes += raw_parts.back().size();
        }
        payload_budget_t::lease_t lease;
        if (shared_lease && *shared_lease)
        {
            lease = std::move(*shared_lease);
        }
        else if (task.m_state && task.m_state->m_payload_budget)
        {
            if (auto acquired = task.m_state->m_payload_budget->try_acquire_reserved(
                    std::max<std::size_t>(1, raw_bytes), chunk_i == file->m_filesystem_progress))
                lease = std::move(*acquired);
        }
        try
        {
            download_progress_save(*file, false);
        }
        catch (const std::exception& error)
        {
            throw download_io_error_t{ std::string{"Cannot persist chunk progress: "} + error.what() };
        }
        const auto file_index = static_cast<std::size_t>(file - task.m_file_arr.data());
        task.m_writer->enqueue_chunk(
            file_index, file->m_writer_generation, chunk_i, file->m_path_local,
            file->m_written, file->m_prefix_sha256,
            file->m_filesystem_progress, task.m_journal != nullptr,
            std::move(raw_parts), std::move(lease));
        return;
    }
    chunk.m_content.resize(batch.part_count());
    for (std::uint64_t i{ 0 }; i < batch.part_count(); ++i)
    {
        chunk.m_content[i] = content_blob_decode(nlohmann::json::parse(batch.response_get(i).body_get()));
    }
    try
    {
        download_progress_save(*file);
    }
    catch (const std::exception& error)
    {
        throw download_io_error_t{ std::string{"Cannot persist chunk progress: "} + error.what() };
    }
    download_write_ready(*file);
    download_complete(*file);
}

auto download_writer_poll(download_task_t& task) -> void
{
    if (!task.m_writer || !task.m_error.empty() || task.m_result != task_result_t::active)
        return;
    const auto events = task.m_writer->poll_events();
    if (events.empty())
        return;
    try
    {
        bool any_file_progressed{};
        std::size_t earliest_file{task.m_file_arr.size()};
        std::optional<download_write_event_t> first_error;
        for (const auto& ev : events)
        {
            if (ev.file_index >= task.m_file_arr.size())
                continue;
            auto& file = task.m_file_arr[ev.file_index];
            if (ev.generation != file.m_writer_generation)
                continue;
            if (!ev.error.empty())
            {
                if (!first_error) first_error = ev;
                continue;
            }
            if (file.m_complete)
                continue;
            const auto old_fs_progress = file.m_filesystem_progress;
            const auto old_written = file.m_written;
            const auto old_sha = file.m_prefix_sha256;
            file.m_filesystem_progress = ev.next_filesystem_progress;
            file.m_written = ev.total_written;
            file.m_prefix_sha256 = ev.prefix_sha256;
            if (task.m_journal)
            {
                try
                {
                    download_progress_save(file, true);
                }
                catch (const std::exception& error)
                {
                    file.m_filesystem_progress = old_fs_progress;
                    file.m_written = old_written;
                    file.m_prefix_sha256 = old_sha;
                    if (!first_error)
                    {
                        download_write_event_t err_ev;
                        err_ev.file_index = ev.file_index;
                        err_ev.generation = ev.generation;
                        err_ev.error = std::string{"Cannot checkpoint download progress: "} + error.what();
                        err_ev.is_io_error = true;
                        first_error = std::move(err_ev);
                    }
                    continue;
                }
            }
            // Recompute task total from authoritative per-file progress; sidecar summary failure
            // cannot roll back committed per-file progress.
            std::uint64_t total_written{};
            for (const auto& f : task.m_file_arr) total_written += f.m_written;
            task.m_progress = total_written;
            if (task.m_journal)
            {
                try { task_progress_save(task, false); }
                catch (...) {}
            }
            const auto delta = ev.total_written > old_written ? (ev.total_written - old_written) : std::uint64_t{};
            if (task.m_state && delta > 0)
                task.m_state->m_download_raw_bytes.fetch_add(delta, std::memory_order_relaxed);
            file.m_prefix_verified = true;
            task_progress(task, task.m_progress, task.m_size, task.m_name);
            earliest_file = std::min(earliest_file, ev.file_index);
            any_file_progressed = true;
            download_complete(file);
            if (task.m_result != task_result_t::active)
                return;
        }
        if (any_file_progressed && earliest_file < task.m_file_arr.size())
            download_idle_update(std::min(task.m_file_arr.begin() + earliest_file, task.m_idle_first));
        if (first_error)
        {
            if (first_error->is_io_error)
                throw download_io_error_t{first_error->error};
            throw std::runtime_error{first_error->error};
        }
    }
    catch (const std::exception& error)
    {
        download_fail(task, error);
    }
}

auto download_retry_files(download_task_t& task) -> void
{
    task.m_error.clear();
    task.m_io_paused = false;
    for (std::size_t fi{}; fi < task.m_file_arr.size(); ++fi)
    {
        auto& file = task.m_file_arr[fi];
        if (file.m_complete) continue;
        ++file.m_writer_generation;
        if (task.m_writer)
            task.m_writer->reset_file(fi, file.m_writer_generation,
                file.m_written, file.m_prefix_sha256, file.m_filesystem_progress);
        for (std::size_t ci = file.m_filesystem_progress; ci < file.m_chunk_arr.size(); ++ci)
        {
            auto& c = file.m_chunk_arr[ci];
            if (!c.m_received) continue;
            bool re_enqueued{};
            if (task.m_journal && !c.m_response_key.empty())
            {
                if (const auto resp = task.m_journal->response(c.m_response_key))
                {
                    if (!task.m_writer)
                        task.m_writer = std::make_shared<download_writer_t>(
                            task.m_state ? task.m_state->m_payload_budget : nullptr);
                    const auto parts = nlohmann::json::parse(*resp);
                    std::vector<std::string> raw_parts;
                    raw_parts.reserve(c.m_content_id.size());
                    std::size_t raw_bytes{};
                    for (std::size_t p{}; p < c.m_content_id.size(); ++p)
                    {
                        raw_parts.push_back(parts.at(std::to_string(p)).get<std::string>());
                        raw_bytes += raw_parts.back().size();
                    }
                    payload_budget_t::lease_t lease;
                    if (task.m_state && task.m_state->m_payload_budget)
                    {
                        if (auto acq = task.m_state->m_payload_budget->try_acquire_reserved(
                                std::max<std::size_t>(1, raw_bytes), ci == file.m_filesystem_progress))
                            lease = std::move(*acq);
                    }
                    task.m_writer->enqueue_chunk(fi, file.m_writer_generation, ci, file.m_path_local,
                        file.m_written, file.m_prefix_sha256, file.m_filesystem_progress,
                        task.m_journal != nullptr, std::move(raw_parts), std::move(lease));
                    c.m_content.clear();
                    re_enqueued = true;
                }
            }
            if (!re_enqueued && !c.m_content.empty())
            {
                if (!task.m_writer)
                    task.m_writer = std::make_shared<download_writer_t>(
                        task.m_state ? task.m_state->m_payload_budget : nullptr);
                std::size_t raw_bytes{};
                for (const auto& part : c.m_content) raw_bytes += part.size();
                payload_budget_t::lease_t lease;
                if (task.m_state && task.m_state->m_payload_budget)
                {
                    if (auto acq = task.m_state->m_payload_budget->try_acquire_reserved(
                            std::max<std::size_t>(1, raw_bytes), ci == file.m_filesystem_progress))
                        lease = std::move(*acq);
                }
                task.m_writer->enqueue_decoded_chunk(fi, file.m_writer_generation, ci, file.m_path_local,
                    file.m_written, file.m_prefix_sha256, file.m_filesystem_progress,
                    task.m_journal != nullptr, std::move(c.m_content), std::move(lease));
                c.m_content.clear();
                re_enqueued = true;
            }
            if (!re_enqueued)
            {
                c.m_received = false;
                file.m_chunk_transfer_begin_progress =
                    std::min<std::uint64_t>(file.m_chunk_transfer_begin_progress, ci);
            }
        }
    }
    if (!task.m_file_arr.empty())
        download_idle_update(task.m_file_arr.begin());
}

auto normalize_destination_key(const std::filesystem::path& path) -> std::string
{
    std::error_code ec;
    auto abs = std::filesystem::weakly_canonical(path, ec);
    if (ec)
    {
        abs = std::filesystem::absolute(path, ec);
        if (ec) abs = path;
        abs = abs.lexically_normal();
    }
    auto utf8 = lgo::path_generic_utf8(abs);
    while (utf8.size() > 1 && utf8.back() == '/')
    {
        if (utf8.size() == 3 && utf8[1] == ':') break;
        utf8.pop_back();
    }
    for (auto& ch : utf8)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return utf8;
}

auto destinations_overlap(std::string_view a, std::string_view b) -> bool
{
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    auto is_ancestor = [](std::string_view parent, std::string_view child)
    {
        if (child.size() <= parent.size() || !child.starts_with(parent)) return false;
        if (parent.back() == '/') return true;
        return child[parent.size()] == '/';
    };
    return is_ancestor(a, b) || is_ancestor(b, a);
}

auto acquire_download_destination(load_state_t& state, const std::string& path_utf8,
                                const std::shared_ptr<load_task_t>& owner) -> std::optional<std::string>
{
    if (!state.m_dest_registry) return std::nullopt;
    const auto key = normalize_destination_key(lgo::utf8_path(path_utf8));
    std::lock_guard lock{ state.m_dest_registry->mutex };
    for (auto it = state.m_dest_registry->entries.begin(); it != state.m_dest_registry->entries.end();)
    {
        auto existing = it->second.lock();
        if (!existing)
        {
            it = state.m_dest_registry->entries.erase(it);
            continue;
        }
        const bool terminal = existing->m_result == task_result_t::completed ||
            existing->m_result == task_result_t::cancelled ||
            existing->m_result == task_result_t::failed ||
            existing->m_result == task_result_t::signed_out;
        if (terminal)
        {
            if (auto dl = std::dynamic_pointer_cast<download_task_t>(existing))
            {
                if (!download_run_busy(*dl) && (!dl->m_writer || !dl->m_writer->has_pending_work()))
                {
                    it = state.m_dest_registry->entries.erase(it);
                    continue;
                }
            }
        }
        if (existing != owner && destinations_overlap(key, it->first))
            return std::nullopt;
        ++it;
    }
    state.m_dest_registry->entries[key] = owner;
    return key;
}

auto release_download_destination(download_task_t& task) -> void
{
    if (!task.m_dest_registry || task.m_dest_lock_key.empty()) return;
    std::lock_guard lock{ task.m_dest_registry->mutex };
    task.m_dest_registry->entries.erase(task.m_dest_lock_key);
    task.m_dest_lock_key.clear();
}

auto load_pipeline_poll(load_state_t* state) -> void
{
    if (!state) return;
    for (auto entry = state->m_task_list.begin(); entry != state->m_task_list.end();)
    {
        auto task = *entry++;
        if (auto download = std::dynamic_pointer_cast<download_task_t>(task))
        {
            if (download->m_engine) download_run_poll(*download);
            else download_writer_poll(*download);
        }
    }
}

auto download_write_ready(download_file_t& target) -> void
{
    auto* file=&target;
    if (file->m_filesystem_progress>=file->m_chunk_arr.size() ||
        file->m_chunk_arr[file->m_filesystem_progress].m_content.empty()) return;

    const auto local_path{ lgo::utf8_path(file->m_path_local) };
    std::uint64_t filesystem_size{};
    auto next_progress{ file->m_filesystem_progress };
    storage_sha256_t next_hasher{};
    try
    {
        std::error_code size_error;
        const bool exists = std::filesystem::exists(local_path, size_error);
        if (size_error)
            throw download_io_error_t{ "Cannot inspect download file: " + file->m_path_local };
        if (file->m_written > 0)
        {
            if (!exists)
                throw download_io_error_t{ "Download prefix missing before resume: " + file->m_path_local };
            const auto current_size = std::filesystem::file_size(local_path, size_error);
            if (size_error || current_size < file->m_written)
                throw download_io_error_t{ "Download prefix truncated before resume: " + file->m_path_local };
            if (current_size > file->m_written)
                std::filesystem::resize_file(local_path, file->m_written);
            if (!file->m_prefix_verified)
            {
                next_hasher.update_file_prefix(local_path, file->m_written);
                if (!file->m_prefix_sha256.empty() && next_hasher.hex() != file->m_prefix_sha256)
                    throw download_io_error_t{ "Download prefix checksum mismatch before resume: " + file->m_path_local };
            }
            else
            {
                next_hasher = file->m_prefix_hasher;
            }
        }
        else if (exists)
        {
            const auto current_size = std::filesystem::file_size(local_path, size_error);
            if (!size_error && current_size > 0)
                std::filesystem::resize_file(local_path, 0);
        }
        std::ofstream content_stream{ lgo::create_ofstream_preserve(file->m_path_local) };
        if (!content_stream) throw download_io_error_t{ "Cannot write download file: " + file->m_path_local };
        content_stream.seekp(static_cast<std::streamoff>(file->m_written), std::ios_base::beg);
        if (!content_stream) throw download_io_error_t{ "Cannot write download file: " + file->m_path_local };
        while (next_progress < file->m_chunk_arr.size())
        {
            download_chunk_t& chunk_filesystem{ file->m_chunk_arr[next_progress] };
            if (chunk_filesystem.m_content.empty())
            {
                break;
            }
            for (std::uint64_t i{ 0 }; i < chunk_filesystem.m_content.size(); ++i)
            {
                content_stream.write(chunk_filesystem.m_content[i].data(),
                                     chunk_filesystem.m_content[i].size());
                if (!content_stream)
                    throw download_io_error_t{ "Cannot write download file: " + file->m_path_local };
                next_hasher.update(chunk_filesystem.m_content[i]);
                filesystem_size += chunk_filesystem.m_content[i].size();
            }
            ++next_progress;
        }

        // Finish the write before publishing progress, clearing buffers, or removing the last task owner.
        content_stream.close();
        if (!content_stream) throw download_io_error_t{ "Cannot finish writing download file: " + file->m_path_local };
        if (file->m_task->m_journal)
        {
            // FlushFileBuffers is also needed for the output, before publishing its
            // prefix in task state. Atomic checkpoint writes alone cannot flush it.
            storage_flush_file(local_path);
        }
    }
    catch (const download_io_error_t&)
    {
        throw;
    }
    catch (const std::exception& error)
    {
        throw download_io_error_t{ "Cannot write download file: " + file->m_path_local + " (" + error.what() + ")" };
    }
    download_task_t& task{*file->m_task};
    const auto new_written = file->m_written + filesystem_size;
    const auto new_prefix_sha256 = new_written > 0 ? next_hasher.hex() : std::string{};
    const auto old_fs_progress = file->m_filesystem_progress;
    const auto old_written = file->m_written;
    const auto old_prefix_sha256 = file->m_prefix_sha256;
    try
    {
        file->m_filesystem_progress = next_progress;
        file->m_written = new_written;
        file->m_prefix_sha256 = new_prefix_sha256;
        if (file->m_task->m_journal)
        {
            download_progress_save(*file, true);
        }
    }
    catch (const std::exception& error)
    {
        file->m_filesystem_progress = old_fs_progress;
        file->m_written = old_written;
        file->m_prefix_sha256 = old_prefix_sha256;
        throw download_io_error_t{
            std::string{"Cannot checkpoint download progress: "} + error.what()
        };
    }
    std::uint64_t total_written{};
    for (const auto& f : task.m_file_arr) total_written += f.m_written;
    task.m_progress = total_written;
    if (task.m_state && filesystem_size > 0)
        task.m_state->m_download_raw_bytes.fetch_add(filesystem_size, std::memory_order_relaxed);
    if (file->m_task->m_journal)
    {
        try { task_progress_save(task, true); }
        catch (...) {}
    }
    file->m_prefix_hasher = std::move(next_hasher);
    file->m_prefix_verified = true;
    for (auto i{ old_fs_progress }; i < next_progress; ++i)
    {
        for (auto& part : file->m_chunk_arr[i].m_content)
        {
            part.clear();
            part.shrink_to_fit();
        }
    }
    task_progress(task, task.m_progress, task.m_size, task.m_name);

    return;
}
