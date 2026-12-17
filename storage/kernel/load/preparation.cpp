module;
#include <nlohmann/json.hpp>
module storage.kernel.load;
import std;
import lgo.io.file;

namespace
{
    auto prepare_id(upload_task_t& task, blob_queue_t* fallback, const std::string& path,
                    const std::string& type, const std::string& source_key,
                    const nlohmann::json& source) -> std::string
    {
        if (task.m_control->cancelled) throw std::runtime_error{"Task cancelled."};
        if (task.m_journal)
        {
            const auto saved=task.m_journal->field(source_key);
            if (saved && *saved!=source)
                throw std::runtime_error{"Upload source changed since the saved task: "+path};
        }
        const auto key=type+":"+path;
        std::string address;
        auto fields=nlohmann::json{{source_key,source}};
        if (task.m_session)
        {
            const auto field="owner:"+key;
            const auto saved=task.m_journal ? task.m_journal->field(field) : std::nullopt;
            address=saved ? saved->get<std::string>() : task.m_session->choose(drive_write_quota_units);
            fields[field]=address;
        }
        auto reserve=[&](std::size_t count)
        {
            std::shared_ptr<blob_queue_t> held_queue;
            blob_queue_t* queue = fallback;
            if (task.m_session)
            {
                const bool use_generated = task.m_write_mode == upload_write_mode_t::generated_post;
                held_queue = task.m_session->queue_for(address, use_generated);
                queue = held_queue.get();
            }
            if (!queue) throw std::runtime_error{"No account reserve is available."};
            return queue->get(count,&task.m_control->cancelled,task.m_control);
        };
        // One entity per durable record: source, owner, ID and routing commit
        // together. Until it succeeds, this entity cannot reach the scheduler.
        // The queue commits first; an interruption between the two commits can
        // orphan an unused reserve, but cannot reuse an uploaded ID.
        const auto id=(task.m_journal ? task.m_journal->allocate(key,1,reserve,fields,address,type) : reserve(1)).front();
        if (task.m_session) task.m_session->remember(id,address,type);
        return id;
    }
}

auto file_upload
(
	blob_queue_t* blob_queue,
	upload_task_t* task,
	std::filesystem::path path_local,
	upload_folder_t* parent
)
-> std::size_t
{
    {
        std::error_code ec;
        const bool reparse = lgo::is_reparse_or_symlink(path_local, ec);
        if (ec) throw std::runtime_error{"Cannot inspect upload file."};
        if (reparse) throw std::runtime_error{"Refusing to upload symlink or reparse point."};
        const bool is_reg = std::filesystem::is_regular_file(path_local, ec);
        if (ec || !is_reg) throw std::runtime_error{"Upload source is not a regular file."};
    }
	auto file{ std::make_shared<upload_file_t>() };
	file->m_task = task;
	file->m_parent = parent;
	file->m_type = "file";
	file->m_name = lgo::path_utf8(path_local.filename());
    file->m_path_local = lgo::path_utf8(path_local);
    file->m_size = std::filesystem::file_size(path_local);
    file->m_main_id=prepare_id(*task,blob_queue,file->m_path_local,"file","source:"+file->m_path_local,
        {{"size",file->m_size},{"mtime",std::filesystem::last_write_time(path_local).time_since_epoch().count()}});
    file->m_next_id=file->m_main_id;
    task->m_size += file->m_size;
    file->m_self_i = task->m_entity_arr.size();
    upload_progress_restore(*file);
    task->m_entity_arr.emplace_back(file);
    return file->m_self_i;
}

auto folder_upload
(
	blob_queue_t* blob_queue,
	upload_task_t* task,
	std::filesystem::path path_local,
	upload_folder_t* parent
)
-> std::size_t
{
    {
        std::error_code ec;
        const bool reparse = lgo::is_reparse_or_symlink(path_local, ec);
        if (ec) throw std::runtime_error{"Cannot inspect upload directory."};
        if (reparse) throw std::runtime_error{"Refusing to upload symlink or reparse point."};
        const bool is_dir = std::filesystem::is_directory(path_local, ec);
        if (ec || !is_dir) throw std::runtime_error{"Upload source is not a directory."};
    }
	auto folder{ std::make_shared<upload_folder_t>() };
	folder->m_task = task;
	folder->m_parent = parent;
	folder->m_type = "folder";
	folder->m_name = lgo::path_utf8(path_local.filename());
    folder->m_path_local = lgo::path_utf8(path_local);
	folder->m_self_i = task->m_entity_arr.size();
    task->m_entity_arr.emplace_back(folder);
    std::vector<std::filesystem::path> children;
    for (const auto& child : std::filesystem::directory_iterator{path_local})
    {
        if (task->m_control->cancelled) throw std::runtime_error{"Task cancelled."};
        std::error_code ec;
        const bool reparse = lgo::is_reparse_or_symlink(child.path(), ec);
        if (ec) throw std::runtime_error{"Cannot inspect upload entry."};
        if (reparse) continue;
        children.push_back(child.path());
    }
    std::ranges::sort(children);
    std::vector<std::string> names;
    for (const auto& child : children) names.push_back(lgo::path_utf8(child.filename()));
    folder->m_main_id=prepare_id(*task,blob_queue,folder->m_path_local,"folder","children:"+folder->m_path_local,names);
    folder->m_next_id=folder->m_main_id;
    for (const auto& child : children)
    {
        std::error_code ec;
        const bool reparse = lgo::is_reparse_or_symlink(child, ec);
        if (ec) throw std::runtime_error{"Cannot inspect upload entry."};
        if (reparse) continue;
        const bool is_reg = std::filesystem::is_regular_file(child, ec);
        if (ec) throw std::runtime_error{"Cannot inspect upload file."};
        if (is_reg)
        {
            folder->m_entity_arr.push_back(file_upload(blob_queue, task, child, folder.get()));
            continue;
        }
        const bool is_dir = std::filesystem::is_directory(child, ec);
        if (ec) throw std::runtime_error{"Cannot inspect upload directory."};
        if (is_dir)
            folder->m_entity_arr.push_back(folder_upload(blob_queue, task, child, folder.get()));
    }
    folder->m_entity_load_end.resize(folder->m_entity_arr.size());
    upload_progress_restore(*folder);
    return folder->m_self_i;
}
