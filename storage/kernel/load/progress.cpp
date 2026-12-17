module;
#include <nlohmann/json.hpp>
module storage.kernel.load;
import std;
import lgo.io.file;
import storage.encode;
import storage.state;

namespace
{
    using nlohmann::json;
    auto collect_chunk_load_retire(upload_chunk_t& chunk, journal_retire_t& retire) -> bool
    {
        if (!chunk.m_load_end)
            return false;
        bool changed{};
        if (!chunk.m_id.empty())
        {
            retire.create_intents.push_back(chunk.m_id);
            retire.confirmed_blobs.push_back(chunk.m_id);
            changed = true;
        }
        if (chunk.m_transfer_end && !chunk.m_content_id.empty())
        {
            for (const auto& cid : chunk.m_content_id)
            {
                retire.create_intents.push_back(cid);
                retire.confirmed_blobs.push_back(cid);
                retire.routing.push_back(cid);
            }
            retire.allocations.push_back("content:" + chunk.m_id);
            retire.fields.push_back("owner:content:" + chunk.m_id);
            chunk.m_content_id.clear();
            chunk.m_content_id.shrink_to_fit();
            changed = true;
        }
        return changed;
    }
    // All contents exist, the chunk that lists them does not yet.
    auto collect_chunk_transfer_retire(const upload_chunk_t& chunk, journal_retire_t& retire) -> void
    {
        retire.create_intents.append_range(chunk.m_content_id);
        retire.confirmed_blobs.append_range(chunk.m_content_id);
        retire.allocations.push_back("content:" + chunk.m_id);
        retire.fields.push_back("owner:content:" + chunk.m_id);
        // Keep chunk.m_content_id[0] in routing until chunk_load_begin finishes linking it.
        retire.routing.append_range(chunk.m_content_id | std::views::drop(1));
    }
    auto collect_finished_retire(upload_file_t& file, journal_retire_t& retire) -> void
    {
        for (std::size_t ci{}; ci < file.m_chunk_arr.size(); ++ci)
        {
            const auto& c = file.m_chunk_arr[ci];
            retire.create_intents.push_back(c.m_id);
            retire.confirmed_blobs.push_back(c.m_id);
            retire.routing.push_back(c.m_id);
            const auto offset = static_cast<std::uint64_t>(ci) * content_size_max_base64 * 100;
            retire.allocations.push_back("chunk:" + file.m_main_id + ":" + std::to_string(offset));
            if (ci % 100 == 0)
                retire.fields.push_back("owner:chunk-group:" + file.m_main_id + ":" + std::to_string(ci / 100));
            retire.allocations.push_back("content:" + c.m_id);
            retire.fields.push_back("owner:content:" + c.m_id);
            for (auto* list : {&retire.create_intents, &retire.confirmed_blobs, &retire.routing})
                list->append_range(c.m_content_id);
        }
        for (const auto& p : file.m_pages)
        {
            retire.create_intents.push_back(p.id);
            retire.confirmed_blobs.push_back(p.id);
            retire.allocations.push_back("file-page:" + p.id);
            retire.fields.push_back("owner:file-page:" + p.id);
            if (p.id != file.m_main_id)
                retire.routing.push_back(p.id);
        }
        file.m_retired = true;
        file.m_chunk_arr.clear();
        file.m_chunk_arr.shrink_to_fit();
        file.m_pages.clear();
        file.m_pages.shrink_to_fit();
        file.m_file_load_begin_progress = 0;
        file.m_file_load_end_progress = 0;
        file.m_chunk_load_begin_progress = 0;
        file.m_chunk_load_end_progress = 0;
        file.m_chunk_transfer_end_progress = 0;
    }
    auto collect_finished_retire(upload_folder_t& folder, journal_retire_t& retire) -> void
    {
        for (const auto& p : folder.m_pages)
        {
            retire.create_intents.push_back(p.id);
            retire.confirmed_blobs.push_back(p.id);
            retire.allocations.push_back("folder-page:" + p.id);
            retire.fields.push_back("owner:folder-page:" + p.id);
            if (p.id != folder.m_main_id)
                retire.routing.push_back(p.id);
        }
        folder.m_retired = true;
        folder.m_pages.clear();
        folder.m_pages.shrink_to_fit();
    }
    auto pages_save(const std::vector<upload_page_t>& pages) -> json
    {
        auto result=json::array();
        for (const auto& p:pages)
            result.push_back({{"id",p.id},{"next",p.next},{"begin",p.begin},{"count",p.count},{"complete",p.complete}});
        return result;
    }
    auto pages_restore(const json& saved) -> std::vector<upload_page_t>
    {
        std::vector<upload_page_t> result;
        for (const auto& p:saved)
            result.push_back({p.at("id"),p.at("next"),p.at("begin"),p.at("count"),p.at("complete"),false});
        return result;
    }
    auto prefix(const auto& entries, auto complete) -> std::size_t
    {
        std::size_t result{};
        while (result<entries.size() && complete(entries[result])) ++result;
        return result;
    }
}

auto upload_finished(const upload_entity_t& entity) -> bool
{
    if (const auto* file=dynamic_cast<const upload_file_t*>(&entity))
    {
        if (file->m_retired) return true;
        return file->m_load_end && file->m_chunk_cover_progress==file->m_size &&
            std::ranges::all_of(file->m_chunk_arr,[](const auto& c) { return c.m_transfer_end && c.m_load_end && c.m_link_end; });
    }
    const auto& folder=dynamic_cast<const upload_folder_t&>(entity);
    if (folder.m_retired) return true;
    return folder.m_load_end && folder.m_folder_load_end_progress==folder.m_entity_arr.size();
}
auto upload_mark_finished(upload_entity_t& entity) -> void
{
    if (auto* file=dynamic_cast<upload_file_t*>(&entity))
    {
        file->m_next_id = "null";
        file->m_chunk_cover_progress = file->m_size;
        file->m_file_load_begin_progress = 0;
        file->m_file_load_end_progress = 0;
        file->m_chunk_load_begin_progress = 0;
        file->m_chunk_load_end_progress = 0;
        file->m_chunk_transfer_end_progress = 0;
        file->m_load_end = true;
        file->m_retired = true;
        file->m_pages = {};
        file->m_chunk_arr = {};
        file->m_done_chunks = {};
        file->m_done_pages = {};
        return;
    }
    auto& folder=static_cast<upload_folder_t&>(entity);
    folder.m_next_id = "null";
    folder.m_folder_load_begin_progress = folder.m_entity_arr.size();
    folder.m_folder_load_end_progress = folder.m_entity_arr.size();
    folder.m_entity_load_end.assign(folder.m_entity_arr.size(), true);
    folder.m_load_end = true;
    folder.m_retired = true;
    folder.m_pages = {};
    folder.m_done_pages = {};
}
auto upload_progress_state(const upload_entity_t& entity) -> json
{
    auto saved=json{{"main_id",dynamic_cast<const upload_file_t*>(&entity) ?
        static_cast<const upload_file_t&>(entity).m_main_id : static_cast<const upload_folder_t&>(entity).m_main_id}};
    if (const auto* file=dynamic_cast<const upload_file_t*>(&entity))
    {
        const bool finished = upload_finished(*file);
        saved["finished"] = finished;
        saved["next_id"]=file->m_next_id;
        saved["chunk_cover_progress"]=file->m_chunk_cover_progress;
        saved["file_load_begin_progress"]=file->m_file_load_begin_progress;
        saved["file_load_end_progress"]=file->m_file_load_end_progress;
        saved["chunk_load_begin_progress"]=file->m_chunk_load_begin_progress;
        saved["chunk_load_end_progress"]=file->m_chunk_load_end_progress;
        saved["chunk_transfer_end_progress"]=file->m_chunk_transfer_end_progress;
        saved["load_end"]=file->m_load_end;
        saved["pages"] = finished ? json::array() : pages_save(file->m_pages);
        saved["chunks"] = json::array();
        if (!finished)
        {
            for (const auto& c:file->m_chunk_arr)
                saved["chunks"].push_back({{"id",c.m_id},{"content_id",c.m_content_id},{"size",c.m_size},
                    {"transfer_end",c.m_transfer_end},{"load_end",c.m_load_end},{"link_end",c.m_link_end}});
        }
    }
    else
    {
        const auto& folder=static_cast<const upload_folder_t&>(entity);
        const bool finished = upload_finished(folder);
        saved["finished"] = finished;
        saved["next_id"]=folder.m_next_id;
        saved["folder_load_begin_progress"]=folder.m_folder_load_begin_progress;
        saved["folder_load_end_progress"]=folder.m_folder_load_end_progress;
        saved["entity_load_end"]=folder.m_entity_load_end;
        saved["load_end"]=folder.m_load_end;
        saved["pages"] = finished ? json::array() : pages_save(folder.m_pages);
    }
    return saved;
}
auto upload_progress_save(upload_entity_t& entity, bool immediate) -> void
{
    if (!entity.m_task->m_journal) return;
    const auto saved=upload_progress_state(entity);
    if (immediate)
        entity.m_task->m_journal->progress("upload:"+entity.m_path_local,saved);
    else
        entity.m_task->m_journal->progress_coalesced("upload:"+entity.m_path_local,saved);
}
auto upload_progress_restore(upload_entity_t& entity) -> void
{
    if (!entity.m_task->m_journal) return;
    auto* as_file=dynamic_cast<upload_file_t*>(&entity);
    const auto& main_id=as_file ? as_file->m_main_id : static_cast<upload_folder_t&>(entity).m_main_id;
    if (const auto done=entity.m_task->m_journal->field("done:"+main_id))
    {
        // Written by the upload engine; it outranks an older progress file, which
        // still lists the blob IDs of chunks that were not finished then.
        if (done->is_string()) { upload_mark_finished(entity); return; }
        if (as_file)
        {
            as_file->m_done_chunks=done->at("c").get<index_ranges_t>();
            as_file->m_done_pages=done->at("p").get<index_ranges_t>();
        }
        else static_cast<upload_folder_t&>(entity).m_done_pages=done->at("p").get<index_ranges_t>();
    }
    const auto stored=entity.m_task->m_journal->progress("upload:"+entity.m_path_local);
    if (!stored) return;
    const auto& s=*stored;
    if (auto* file=as_file)
    {
        if (s.at("main_id")!=file->m_main_id) throw std::runtime_error{"Saved upload identity changed."};
        if (s.value("finished", false)) { upload_mark_finished(*file); return; }
        file->m_next_id=s.at("next_id");
        file->m_chunk_cover_progress=s.at("chunk_cover_progress");
        file->m_file_load_begin_progress=s.at("file_load_begin_progress");
        file->m_load_end=s.at("load_end");
        file->m_pages=pages_restore(s.at("pages"));
        for (const auto& c:s.at("chunks"))
            file->m_chunk_arr.push_back({.m_file=file,.m_id=c.at("id"),.m_content_id=c.at("content_id"),
                .m_size=c.at("size"),.m_transfer_end=c.at("transfer_end"),.m_load_end=c.at("load_end"),.m_link_end=c.at("link_end")});
        file->m_file_load_end_progress=prefix(file->m_chunk_arr,[](const auto& c) { return c.m_link_end; });
        file->m_chunk_load_end_progress=prefix(file->m_chunk_arr,[](const auto& c) { return c.m_load_end; });
        file->m_chunk_transfer_end_progress=prefix(file->m_chunk_arr,[](const auto& c) { return c.m_transfer_end; });
        // Begin counters describe dispatched work, not confirmed work. Rebuild
        // them from durable flags so all interrupted requests become runnable.
        file->m_chunk_load_begin_progress=file->m_chunk_load_end_progress;
    }
    else
    {
        auto& folder=static_cast<upload_folder_t&>(entity);
        if (s.at("main_id")!=folder.m_main_id) throw std::runtime_error{"Saved upload identity changed."};
        if (s.value("finished", false)) { upload_mark_finished(folder); return; }
        folder.m_next_id=s.at("next_id");
        folder.m_folder_load_begin_progress=s.at("folder_load_begin_progress");
        folder.m_entity_load_end=s.at("entity_load_end").get<std::vector<bool>>();
        if (folder.m_entity_load_end.size()!=folder.m_entity_arr.size())
            throw std::runtime_error{"Saved upload directory changed."};
        folder.m_folder_load_end_progress=prefix(folder.m_entity_load_end,[](bool done) { return done; });
        folder.m_load_end=s.at("load_end");
        folder.m_pages=pages_restore(s.at("pages"));
    }
}
auto upload_retire_chunk_after_transfer(upload_file_t& file, std::size_t chunk_index) -> bool
{
    if (chunk_index >= file.m_chunk_arr.size())
        return false;
    auto& chunk = file.m_chunk_arr[chunk_index];
    if (!chunk.m_transfer_end || chunk.m_content_id.empty())
        return false;
    journal_retire_t r;
    collect_chunk_transfer_retire(chunk, r);
    if (chunk.m_load_end)
    {
        r.routing.push_back(chunk.m_content_id.front());
        r.create_intents.push_back(chunk.m_id);
        r.confirmed_blobs.push_back(chunk.m_id);
        chunk.m_content_id.clear();
        chunk.m_content_id.shrink_to_fit();
        upload_progress_save(file);
    }
    if (file.m_task && file.m_task->m_journal && !r.empty())
        file.m_task->m_journal->retire_coalesced(r);
    if (file.m_task && file.m_task->m_session && !r.routing.empty())
        file.m_task->m_session->forget(r.routing);
    return true;
}
auto upload_retire_chunks_after_load(upload_file_t& file, std::size_t begin_index, std::size_t count) -> bool
{
    if (begin_index >= file.m_chunk_arr.size() || count == 0)
        return false;
    const auto end_index = (std::min)(file.m_chunk_arr.size(), begin_index + count);
    journal_retire_t r;
    bool mutated_content{};
    for (std::size_t i = begin_index; i < end_index; ++i)
    {
        auto& chunk = file.m_chunk_arr[i];
        const bool had_content = !chunk.m_content_id.empty();
        collect_chunk_load_retire(chunk, r);
        if (had_content && chunk.m_content_id.empty())
            mutated_content = true;
    }
    if (mutated_content)
        upload_progress_save(file);
    if (file.m_task && file.m_task->m_journal && !r.empty())
        file.m_task->m_journal->retire_coalesced(r);
    if (file.m_task && file.m_task->m_session && !r.routing.empty())
        file.m_task->m_session->forget(r.routing);
    return !r.empty();
}
auto upload_retire_chunk_after_load(upload_file_t& file, std::size_t chunk_index) -> bool
{
    return upload_retire_chunks_after_load(file, chunk_index, 1);
}
auto upload_retire_finished_file(upload_file_t& file) -> bool
{
    if (file.m_retired || !upload_finished(file))
        return false;
    journal_retire_t r;
    collect_finished_retire(file, r);
    upload_progress_save(file);
    if (file.m_task && file.m_task->m_journal && !r.empty())
        file.m_task->m_journal->retire_coalesced(r);
    if (file.m_task && file.m_task->m_session && !r.routing.empty())
        file.m_task->m_session->forget(r.routing);
    return true;
}
auto upload_retire_finished_folder(upload_folder_t& folder) -> bool
{
    if (folder.m_retired || !upload_finished(folder))
        return false;
    journal_retire_t r;
    collect_finished_retire(folder, r);
    upload_progress_save(folder, true);
    if (folder.m_task && folder.m_task->m_journal && !r.empty())
        folder.m_task->m_journal->retire_coalesced(r);
    if (folder.m_task && folder.m_task->m_session && !r.routing.empty())
        folder.m_task->m_session->forget(r.routing);
    return true;
}
auto upload_progress_ready(upload_task_t& task) -> void
{
    task.m_progress=0;
    for (const auto& entity:task.m_entity_arr)
        if (const auto* file=dynamic_cast<const upload_file_t*>(entity.get()))
        {
            if (upload_finished(*file)) { task.m_progress += file->m_size; continue; }
            constexpr auto span = content_size_max_base64 * 100;
            for (const auto& [first, last] : file->m_done_chunks)
                task.m_progress += std::min(file->m_size, last * span) - std::min(file->m_size, first * span);
            for (std::size_t i{}; i < file->m_chunk_arr.size(); ++i)
                if (file->m_chunk_arr[i].m_transfer_end && std::ranges::none_of(file->m_done_chunks,
                        [&](const auto& range) { return range.first <= i && i < range.second; }))
                    task.m_progress += file->m_chunk_arr[i].m_size;
        }
    if (task.m_journal)
    {
        // All of it in one write. An old task has thousands of finished files, and a
        // full disk needs a tenth of a second for each write that has to be durable.
        journal_change_t change;
        // The engine has marked what is finished as "done:" in the journal, which outranks
        // the progress files. They only have to become small.
        const bool marked{upload_engine_t::handles(task)};
        std::vector<const upload_entity_t*> finished;
        for (const auto& entity : task.m_entity_arr)
        {
            bool save{};
            auto* file = dynamic_cast<upload_file_t*>(entity.get());
            if (auto* folder = dynamic_cast<upload_folder_t*>(entity.get()))
            {
                if (folder->m_retired || !upload_finished(*folder)) continue;
                collect_finished_retire(*folder, change.retire);
                finished.push_back(folder);
                save = !marked;
            }
            else if (upload_finished(*file))
            {
                if (file->m_retired) continue;
                collect_finished_retire(*file, change.retire);
                finished.push_back(file);
                save = !marked;
            }
            else
                for (auto& chunk : file->m_chunk_arr)
                {
                    const bool listed{!chunk.m_content_id.empty()};
                    if (!chunk.m_transfer_end) continue;
                    if (chunk.m_load_end) collect_chunk_load_retire(chunk, change.retire);
                    else if (listed) collect_chunk_transfer_retire(chunk, change.retire);
                    save |= listed && chunk.m_content_id.empty();
                }
            if (save) change.progress.emplace_back("upload:" + entity->m_path_local, upload_progress_state(*entity));
        }
        if (!change.empty())
        {
            const auto routing = change.retire.routing;
            task.m_journal->apply(std::move(change));
            if (task.m_session) task.m_session->forget(routing);
            task.m_journal->compact_now();
            if (marked)
                for (const auto* entity : finished)
                    task.m_journal->progress_shrink("upload:" + entity->m_path_local, upload_progress_state(*entity));
        }
    }
    task.m_begin_progress=std::ranges::find_if(task.m_entity_arr,[](const auto& e) { return !upload_finished(*e); });
    task.m_end_progress=task.m_begin_progress;
}

auto download_progress_save(download_file_t& file, bool immediate) -> void
{
    if (!file.m_task->m_journal) return;
    auto s=json{{"size",file.m_size},{"source_id",file.m_source_id},{"next_id",file.m_next_id},
        {"written",file.m_written},{"prefix_sha256",file.m_prefix_sha256},
        {"filesystem_progress",file.m_filesystem_progress},{"complete",file.m_complete},
        {"chunk_load_begin_progress",file.m_chunk_load_begin_progress},
        {"chunk_load_end_progress",file.m_chunk_load_end_progress},
        {"chunk_transfer_begin_progress",file.m_chunk_transfer_begin_progress},{"chunks",json::array()}};
    for (const auto& c:file.m_chunk_arr)
    {
        auto entry=json{{"id",c.m_id},{"content_id",c.m_content_id},{"loaded",c.m_loaded},
                        {"received",c.m_received},{"response_key",c.m_response_key}};
        if (file.m_task->m_session)
        {
            entry["account"]=file.m_task->m_session->owner(c.m_id);
            if (!c.m_content_id.empty()) entry["content_account"]=file.m_task->m_session->owner(c.m_content_id.front());
        }
        s["chunks"].push_back(std::move(entry));
    }
    if (file.m_task->m_session) s["next_account"]=file.m_task->m_session->owner(file.m_next_id);
    if (immediate)
        file.m_task->m_journal->progress("download:"+file.m_path_local,s);
    else
        file.m_task->m_journal->progress_coalesced("download:"+file.m_path_local,s);
}
auto download_progress_restore(download_file_t& file) -> bool
{
    if (!file.m_task->m_journal) return false;
    const auto stored=file.m_task->m_journal->progress("download:"+file.m_path_local);
    if (!stored) return false;
    const auto& s=*stored;
    if (s.at("source_id")!=file.m_source_id) throw std::runtime_error{"Saved download identity changed."};
    file.m_size=s.at("size"); file.m_next_id=s.at("next_id");
    file.m_written=s.at("written");
    file.m_prefix_sha256=s.value("prefix_sha256",std::string{});
    file.m_prefix_verified=false;
    file.m_filesystem_progress=s.at("filesystem_progress"); file.m_complete=s.at("complete");
    for (const auto& c:s.at("chunks"))
    {
        file.m_chunk_arr.push_back({.m_id=c.at("id"),.m_content_id=c.at("content_id"),
            .m_loaded=c.at("loaded"),.m_received=c.at("received"),.m_response_key=c.at("response_key")});
        if (file.m_task->m_session)
        {
            file.m_task->m_session->remember(c.at("id"),c.at("account"),"chunk");
            for (const auto& id:c.at("content_id")) file.m_task->m_session->remember(id,c.at("content_account"),"data");
        }
    }
    if (file.m_task->m_session && file.m_next_id!="null")
        file.m_task->m_session->remember(file.m_next_id,s.at("next_account"),"file");
    if (file.m_filesystem_progress>file.m_chunk_arr.size() || file.m_written>file.m_size)
        throw std::runtime_error{"Invalid saved download progress."};
    for (std::size_t i=file.m_filesystem_progress;i<file.m_chunk_arr.size();++i)
    {
        auto& c=file.m_chunk_arr[i];
        if (!c.m_received) continue;
        const auto response=file.m_task->m_journal->response(c.m_response_key);
        if (!response) throw std::runtime_error{"Missing saved out-of-order download response."};
        const auto parts=json::parse(*response);
        for (std::size_t part{};part<c.m_content_id.size();++part)
            c.m_content.push_back(content_blob_decode(json::parse(parts.at(std::to_string(part)).get<std::string>())));
    }
    file.m_chunk_load_end_progress=prefix(file.m_chunk_arr,[](const auto& c) { return c.m_loaded; });
    file.m_chunk_load_begin_progress=file.m_chunk_load_end_progress;
    file.m_chunk_transfer_begin_progress=file.m_filesystem_progress;
    while (file.m_chunk_transfer_begin_progress<file.m_chunk_arr.size() &&
           file.m_chunk_arr[file.m_chunk_transfer_begin_progress].m_received) ++file.m_chunk_transfer_begin_progress;
    file.m_idle=!file.m_complete;
    return true;
}
auto download_manifest_save(download_task_t& task) -> void
{
    if (!task.m_journal) return;
    auto s=json{{"directories",task.m_directories},{"files",json::array()}};
    for (const auto& f:task.m_file_arr) s["files"].push_back({{"path",f.m_path_local},{"id",f.m_source_id}});
    if (task.m_session) s["routing"]=task.m_session->routing();
    task.m_journal->progress("download-manifest",s);
}
auto download_manifest_restore(google_easy_t& easy, download_task_t& task) -> bool
{
    if (!task.m_journal) return false;
    const auto s=task.m_journal->progress("download-manifest");
    if (!s) return false;
    if (task.m_session && s->contains("routing")) task.m_session->restore_routing(s->at("routing"));
    task.m_directories=s->at("directories").get<std::vector<std::string>>();
    for (const auto& path:task.m_directories) std::filesystem::create_directories(lgo::utf8_path(path));
    for (const auto& f:s->at("files")) file_download(&easy,&task,f.at("id"),lgo::utf8_path(f.at("path").get<std::string>()));
    return true;
}
auto task_progress_save(load_task_t& task, bool immediate) -> void
{
    if (!task.m_journal) return;
    if (const auto* upload=dynamic_cast<const upload_task_t*>(&task))
    {
        const auto payload=json{{"progress",upload->m_progress},{"size",upload->m_size},
            {"begin_progress",upload->m_begin_progress-upload->m_entity_arr.begin()},
            {"end_progress",upload->m_end_progress-upload->m_entity_arr.begin()}};
        if (immediate) task.m_journal->progress("task",payload);
        else task.m_journal->progress_coalesced("task",payload);
    }
    else if (const auto* download=dynamic_cast<const download_task_t*>(&task))
    {
        const auto payload=json{{"progress",download->m_progress},{"size",download->m_size},
            {"idle_first",download->m_idle_first-download->m_file_arr.begin()},
            {"files_remaining",download->m_files_remaining}};
        if (immediate) task.m_journal->progress("task",payload);
        else task.m_journal->progress_coalesced("task",payload);
    }
}
