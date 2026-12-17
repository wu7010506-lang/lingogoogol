module;
#include <nlohmann/json.hpp>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
module storage.kernel.load;
import std;
import lgo.io.file;

// Preparation walks the sources, gives every file and folder its final blob ID and
// restores what an earlier session finished. Nothing is sent to Google here, and IDs
// are recorded in bulk, so even a large tree is ready within seconds.
namespace
{
    using nlohmann::json;

    struct source_info_t
    {
        bool reparse{}, directory{};
        std::uint64_t size{};
        std::int64_t write_time{};
    };

    // One query answers everything that is needed about an entry.
    auto inspect(const std::filesystem::path& path) -> std::optional<source_info_t>
    {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return std::nullopt;
        const auto wide = [](DWORD high, DWORD low)
            { return (static_cast<std::uint64_t>(high) << 32) | low; };
        // Saved tasks contain std::filesystem::last_write_time(), in nanoseconds
        // since 1970, while Windows counts 100 ns since 1601.
        constexpr std::int64_t epoch{116444736000000000};
        return source_info_t{
            (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0,
            (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
            wide(data.nFileSizeHigh, data.nFileSizeLow),
            (static_cast<std::int64_t>(wide(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime)) -
             epoch) * 100};
    }

    struct preparation_t
    {
        upload_task_t& task;
        blob_queue_t* fallback{};
        std::size_t first{task.m_entity_arr.size()};
        // What each new entity looked like, to notice a changed source on resume.
        std::vector<json> sources{};

        auto check_cancelled() const -> void
        {
            if (task.m_control->cancelled) throw std::runtime_error{"Task cancelled."};
        }

        auto add_file(const std::filesystem::path& path, const source_info_t& info, upload_folder_t* parent) -> std::size_t
        {
            check_cancelled();
            auto file{std::make_shared<upload_file_t>()};
            file->m_task = &task;
            file->m_parent = parent;
            file->m_type = "file";
            file->m_name = lgo::path_utf8(path.filename());
            file->m_path_local = lgo::path_utf8(path);
            file->m_size = info.size;
            file->m_self_i = task.m_entity_arr.size();
            sources.push_back({{"size", info.size}, {"mtime", info.write_time}});
            const auto index = file->m_self_i;
            task.m_entity_arr.push_back(std::move(file));
            return index;
        }

        auto add_folder(const std::filesystem::path& path, upload_folder_t* parent) -> std::size_t
        {
            check_cancelled();
            auto folder{std::make_shared<upload_folder_t>()};
            folder->m_task = &task;
            folder->m_parent = parent;
            folder->m_type = "folder";
            folder->m_name = lgo::path_utf8(path.filename());
            folder->m_path_local = lgo::path_utf8(path);
            folder->m_self_i = task.m_entity_arr.size();
            task.m_entity_arr.push_back(folder);
            const auto position = sources.size();
            sources.emplace_back();

            std::vector<std::pair<std::filesystem::path, source_info_t>> children;
            for (const auto& child : std::filesystem::directory_iterator{path})
            {
                const auto info = inspect(child.path());
                if (!info) throw std::runtime_error{"Cannot inspect upload entry."};
                if (!info->reparse) children.emplace_back(child.path(), *info);
            }
            std::ranges::sort(children, {}, [](const auto& child) -> const auto& { return child.first; });
            auto names = json::array();
            for (const auto& [child, unused] : children) names.push_back(lgo::path_utf8(child.filename()));
            sources[position] = std::move(names);
            for (const auto& [child, info] : children)
                folder->m_entity_arr.push_back(info.directory ? add_folder(child, folder.get())
                                                              : add_file(child, info, folder.get()));
            folder->m_entity_load_end.resize(folder->m_entity_arr.size());
            return folder->m_self_i;
        }

        static auto set_id(upload_entity_t& entity, const std::string& id) -> void
        {
            if (auto* file = dynamic_cast<upload_file_t*>(&entity)) file->m_main_id = file->m_next_id = id;
            else
            {
                auto& folder = static_cast<upload_folder_t&>(entity);
                folder.m_main_id = folder.m_next_id = id;
            }
        }

        auto reserve(const std::string& address, std::size_t count) -> std::vector<std::string>
        {
            std::shared_ptr<blob_queue_t> held;
            auto* queue = fallback;
            if (task.m_session)
            {
                held = task.m_session->queue_for(address, task.m_write_mode == upload_write_mode_t::generated_post);
                queue = held.get();
            }
            if (!queue) throw std::runtime_error{"No account reserve is available."};
            return queue->get(count, &task.m_control->cancelled, task.m_control);
        }

        // Quota that the blobs stored next to the entity's own blob will use.
        auto units(const upload_entity_t& entity) const -> std::uint64_t
        {
            constexpr std::uint64_t small{10 * content_size_max_base64};
            const auto* file = dynamic_cast<const upload_file_t*>(&entity);
            if (!file || !file->m_size || file->m_size > small || !upload_engine_t::handles(task))
                return drive_write_quota_units;
            return (2 + (file->m_size + content_size_max_base64 - 1) / content_size_max_base64) * drive_write_quota_units;
        }

        auto identify() -> void
        {
            constexpr std::size_t slice{2000};
            const auto& journal = task.m_journal;
            const auto& session = task.m_session;
            for (auto begin = first; begin < task.m_entity_arr.size(); begin += slice)
            {
                check_cancelled();
                const auto end = std::min(task.m_entity_arr.size(), begin + slice);
                journal_change_t change;
                std::vector<std::size_t> missing;
                std::vector<std::uint64_t> amounts;
                struct identity_t { std::string id, address; };
                std::vector<identity_t> identities(end - begin);
                for (auto i = begin; i < end; ++i)
                {
                    const auto& entity = *task.m_entity_arr[i];
                    const auto key = entity.m_type + ":" + entity.m_path_local;
                    auto& identity = identities[i - begin];
                    if (journal)
                    {
                        const auto source_key = (entity.m_type == "file" ? "source:" : "children:") + entity.m_path_local;
                        auto& source = sources[i - first];
                        if (const auto saved = journal->field(source_key))
                        {
                            if (*saved != source)
                                throw std::runtime_error{"Upload source changed since the saved task: " + entity.m_path_local};
                        }
                        else change.fields.emplace_back(source_key, std::move(source));
                        if (const auto saved = journal->allocation(key))
                        {
                            if (saved->size() != 1) throw std::runtime_error{"Upload source changed since the saved task."};
                            identity.id = saved->front();
                        }
                        if (const auto saved = journal->field("owner:" + key)) identity.address = saved->get<std::string>();
                    }
                    if (session && identity.address.empty())
                    {
                        missing.push_back(i);
                        amounts.push_back(units(entity));
                    }
                }
                if (!missing.empty())
                {
                    auto addresses = session->choose_many(amounts);
                    for (std::size_t n{}; n < missing.size(); ++n)
                    {
                        const auto& entity = *task.m_entity_arr[missing[n]];
                        change.fields.emplace_back("owner:" + entity.m_type + ":" + entity.m_path_local, addresses[n]);
                        identities[missing[n] - begin].address = std::move(addresses[n]);
                    }
                }
                std::map<std::string, std::vector<std::size_t>> wanted;
                for (auto i = begin; i < end; ++i)
                    if (identities[i - begin].id.empty()) wanted[identities[i - begin].address].push_back(i);
                for (const auto& [address, entities] : wanted)
                {
                    const auto ids = reserve(address, entities.size());
                    for (std::size_t n{}; n < entities.size(); ++n)
                    {
                        const auto& entity = *task.m_entity_arr[entities[n]];
                        identities[entities[n] - begin].id = ids.at(n);
                        change.allocations.push_back({entity.m_type + ":" + entity.m_path_local, {ids[n]}});
                    }
                }
                // No entity of this slice can reach the scheduler before its identity is
                // on disk. An interruption can waste reserved IDs but never reuses one.
                if (journal && !change.empty()) journal->apply(std::move(change));
                for (auto i = begin; i < end; ++i)
                {
                    auto& entity = *task.m_entity_arr[i];
                    const auto& identity = identities[i - begin];
                    set_id(entity, identity.id);
                    if (session) session->remember(identity.id, identity.address, entity.m_type);
                }
            }
            sources.clear();
        }

        auto restore() -> void
        {
            const auto& journal = task.m_journal;
            const auto saved = journal ? journal->saved_progress() : std::set<std::string>{};
            journal_change_t change;
            for (auto i = first; i < task.m_entity_arr.size(); ++i)
            {
                auto& entity = *task.m_entity_arr[i];
                auto* file = dynamic_cast<upload_file_t*>(&entity);
                if (file) task.m_size += file->m_size;
                if (!journal) continue;
                const auto& id = file ? file->m_main_id : static_cast<upload_folder_t&>(entity).m_main_id;
                const bool engine = journal->field("done:" + id).has_value();
                if (!engine && !saved.contains(storage_digest("upload:" + entity.m_path_local))) continue;
                check_cancelled();
                upload_progress_restore(entity);
                // One record instead of one small file per finished entity makes the
                // next start of an old task fast.
                if (!engine && upload_engine_t::handles(task) && upload_finished(entity))
                    change.fields.emplace_back("done:" + id, "*");
            }
            if (journal) journal->apply_deferred(std::move(change));
        }
    };
}

auto upload_prepare(blob_queue_t* blob_queue, upload_task_t* task,
                    const std::vector<std::filesystem::path>& roots, upload_folder_t* parent)
    -> std::vector<std::size_t>
{
    preparation_t preparation{*task, blob_queue};
    std::vector<std::size_t> result;
    result.reserve(roots.size());
    for (const auto& root : roots)
    {
        const auto info = inspect(root);
        if (!info) throw std::runtime_error{"Cannot inspect upload source."};
        if (info->reparse) throw std::runtime_error{"不支援上傳符號連結或聯結點"};
        result.push_back(info->directory ? preparation.add_folder(root, parent)
                                         : preparation.add_file(root, *info, parent));
    }
    preparation.identify();
    preparation.restore();
    return result;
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
    const auto info = inspect(path_local);
    if (!info) throw std::runtime_error{"Cannot inspect upload file."};
    if (info->reparse) throw std::runtime_error{"Refusing to upload symlink or reparse point."};
    if (info->directory) throw std::runtime_error{"Upload source is not a regular file."};
    return upload_prepare(blob_queue, task, {std::move(path_local)}, parent).front();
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
    const auto info = inspect(path_local);
    if (!info) throw std::runtime_error{"Cannot inspect upload directory."};
    if (info->reparse) throw std::runtime_error{"Refusing to upload symlink or reparse point."};
    if (!info->directory) throw std::runtime_error{"Upload source is not a directory."};
    return upload_prepare(blob_queue, task, {std::move(path_local)}, parent).front();
}
