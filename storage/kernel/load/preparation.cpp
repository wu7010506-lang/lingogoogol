module;
#include <nlohmann/json.hpp>
module storage.kernel.load;
import std;
import lgo.io.file;

// Preparation walks the sources, gives every file and folder its final blob ID and
// restores what an earlier session finished. Nothing is sent to Google here, and IDs
// are recorded in bulk, so even a large tree is ready within seconds.
//
// The tree is recorded when a task starts, and later sessions go on from that record.
// What has been uploaded stays part of the task, even if it has been deleted from the
// disk since. Only files that still have to be read are compared with the disk.
namespace
{
    using nlohmann::json;

    struct source_t
    {
        std::filesystem::path path;
        disk_entry_t entry;
        bool recorded{};
    };

    struct preparation_t
    {
        upload_task_t& task;
        blob_queue_t* fallback{};
        std::size_t first{task.m_entity_arr.size()};
        // Uploads of the scheduler that came before the engine only go on while nothing
        // has changed on the disk.
        bool engine{upload_engine_t::handles(task)};
        // One entry per new entity: what has to be recorded about it, and whether that
        // has been done by an earlier session.
        std::vector<json> sources{};
        std::vector<bool> recorded{};
        // What the user has decided to leave out.
        std::set<std::string> skipped{};
        // Folders whose entries are not the same as in the last session.
        std::set<upload_folder_t*> changed{};
        std::set<std::string> progress_files{};
        std::size_t links{};

        auto check_cancelled() const -> void
        {
            if (task.m_control->cancelled) throw std::runtime_error{"Task cancelled."};
        }

        auto field(const std::string& key) const -> std::optional<json>
        {
            return engine ? task.m_journal->field(key) : std::nullopt;
        }

        auto problem(const std::string& path, unsigned long error) -> void
        {
            const source_error_t reason{error};
            if (!engine) throw std::runtime_error{std::format("無法讀取 {}（{}）", path, reason.what())};
            task.m_problems.push_back({path, reason.what(), reason.missing()});
        }

        auto look(const std::filesystem::path& path) -> std::optional<source_t>
        {
            const auto text = lgo::path_utf8(path);
            if (field("children:" + text)) return source_t{path, {.directory = true}, true};
            if (const auto saved = field("source:" + text))
                return source_t{path, {.size = saved->at("size"), .write_time = saved->at("mtime")}, true};
            if (const auto entry = disk_entry(path)) return source_t{path, *entry};
            else problem(text, entry.error());
            return std::nullopt;
        }

        auto add(const source_t& source, upload_folder_t* parent) -> std::size_t
        {
            check_cancelled();
            return source.entry.directory ? add_folder(source.path, parent) : add_file(source, parent);
        }

        auto add_file(const source_t& source, upload_folder_t* parent) -> std::size_t
        {
            auto file{std::make_shared<upload_file_t>()};
            file->m_task = &task;
            file->m_parent = parent;
            file->m_type = "file";
            file->m_name = lgo::path_utf8(source.path.filename());
            file->m_path_local = lgo::path_utf8(source.path);
            file->m_size = source.entry.size;
            file->m_write_time = source.entry.write_time;
            file->m_self_i = task.m_entity_arr.size();
            sources.push_back(source.recorded ? json{} : signature(source.entry));
            recorded.push_back(source.recorded);
            const auto index = file->m_self_i;
            task.m_entity_arr.push_back(std::move(file));
            return index;
        }

        auto add_folder(const std::filesystem::path& path, upload_folder_t* parent) -> std::size_t
        {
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
            recorded.push_back(true);

            std::vector<std::filesystem::path> names;
            if (const auto saved = field("children:" + folder->m_path_local))
                for (const auto& name : *saved) names.push_back(lgo::utf8_path(name.get<std::string>()));
            else if (auto found = disk_list(path))
            {
                names = std::move(*found);
                recorded[position] = false;
            }
            else problem(folder->m_path_local, found.error());

            std::vector<source_t> children;
            auto list = json::array();
            for (const auto& name : names)
            {
                const auto child = path / name;
                const auto text = lgo::path_utf8(child);
                if (skipped.contains(text))
                {
                    if (task.m_skip.contains(text)) changed.insert(folder.get());
                    continue;
                }
                auto source = look(child);
                if (source && source->entry.reparse) { ++links; continue; }
                list.push_back(lgo::path_utf8(name));
                if (source) children.push_back(std::move(*source));
            }
            if (!recorded[position]) sources[position] = std::move(list);
            for (const auto& child : children) folder->m_entity_arr.push_back(add(child, folder.get()));
            folder->m_entity_load_end.resize(folder->m_entity_arr.size());
            return folder->m_self_i;
        }

        static auto signature(const disk_entry_t& entry) -> json
        {
            return {{"size", entry.size}, {"mtime", entry.write_time}};
        }

        static auto id_of(const upload_entity_t& entity) -> const std::string&
        {
            if (const auto* file = dynamic_cast<const upload_file_t*>(&entity)) return file->m_main_id;
            return static_cast<const upload_folder_t&>(entity).m_main_id;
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
            if (!file || !file->m_size || file->m_size > small || !engine) return drive_write_quota_units;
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
                        const auto saved_source = engine ? std::nullopt : journal->field(source_key);
                        if (saved_source && *saved_source != source)
                            throw std::runtime_error{"Upload source changed since the saved task: " + entity.m_path_local};
                        if (!saved_source && !recorded[i - first]) change.fields.emplace_back(source_key, std::move(source));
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

        auto has_progress_file(const upload_entity_t& entity) const -> bool
        {
            return progress_files.contains(storage_digest("upload:" + entity.m_path_local));
        }

        auto restore() -> void
        {
            const auto& journal = task.m_journal;
            if (!journal) return;
            progress_files = journal->saved_progress();
            journal_change_t change;
            for (auto i = first; i < task.m_entity_arr.size(); ++i)
            {
                auto& entity = *task.m_entity_arr[i];
                if (changed.contains(dynamic_cast<upload_folder_t*>(&entity))) continue;
                const bool known = journal->field("done:" + id_of(entity)).has_value();
                if (!known && !has_progress_file(entity)) continue;
                check_cancelled();
                upload_progress_restore(entity);
                // One record instead of one small file per finished entity makes the
                // next start of an old task fast.
                if (!known && engine && upload_finished(entity))
                    change.fields.emplace_back("done:" + id_of(entity), "*");
            }
            journal->apply_deferred(std::move(change));
        }

        // A file that has changed starts over. Parts of its old version may exist already,
        // so the new one gets a new ID, and with it new IDs for everything inside.
        auto replace(std::size_t index, const disk_entry_t& now, const std::string& id, const std::string& address,
                     journal_change_t& change) -> void
        {
            auto& old = static_cast<upload_file_t&>(*task.m_entity_arr[index]);
            auto file{std::make_shared<upload_file_t>()};
            file->m_task = &task;
            file->m_parent = old.m_parent;
            file->m_type = old.m_type;
            file->m_name = old.m_name;
            file->m_path_local = old.m_path_local;
            file->m_size = now.size;
            file->m_write_time = now.write_time;
            file->m_self_i = index;
            set_id(*file, id);
            task.m_session->remember(id, address, "file");
            change.allocations.push_back({"file:" + file->m_path_local, {id}});
            change.fields.emplace_back("source:" + file->m_path_local, signature(now));
            change.retire.fields.push_back("done:" + old.m_main_id);
            if (has_progress_file(*file))
                change.progress.emplace_back("upload:" + file->m_path_local, upload_progress_state(*file));
            if (file->m_parent != &task.m_pos) changed.insert(file->m_parent);
            task.m_entity_arr[index] = std::move(file);
        }

        // The pages of a folder are written again when its entries have changed. Its ID
        // stays, because finished files refer to it.
        auto reopen(upload_folder_t& folder, journal_change_t& change) -> void
        {
            folder.m_next_id = folder.m_main_id;
            folder.m_folder_load_begin_progress = folder.m_folder_load_end_progress = 0;
            folder.m_entity_load_end.assign(folder.m_entity_arr.size(), false);
            folder.m_load_end = folder.m_retired = false;
            folder.m_pages.clear();
            folder.m_done_pages.clear();
            change.fields.emplace_back("done:" + folder.m_main_id, json{{"c", json::array()}, {"p", json::array()}});
            if (has_progress_file(folder))
                change.progress.emplace_back("upload:" + folder.m_path_local, upload_progress_state(folder));
        }

        auto compare() -> void
        {
            if (!engine) return;
            std::map<std::string, std::vector<std::pair<std::size_t, disk_entry_t>>> outdated;
            for (auto i = first; i < task.m_entity_arr.size(); ++i)
            {
                const auto* file = dynamic_cast<const upload_file_t*>(task.m_entity_arr[i].get());
                if (!file || !recorded[i - first] || upload_finished(*file)) continue;
                check_cancelled();
                // Missing files are reported by the engine when it wants to read them.
                const auto now = disk_entry(lgo::utf8_path(file->m_path_local));
                if (now && !now->directory && (now->size != file->m_size || now->write_time != file->m_write_time))
                    outdated[task.m_session->owner(file->m_main_id)].emplace_back(i, *now);
            }
            journal_change_t change;
            for (const auto& [address, files] : outdated)
            {
                const auto ids = reserve(address, files.size());
                for (std::size_t n{}; n < files.size(); ++n)
                    replace(files[n].first, files[n].second, ids.at(n), address, change);
            }
            for (auto* folder : changed) reopen(*folder, change);
            if (!task.m_skip.empty()) change.fields.emplace_back("skipped", skipped);
            if (!change.empty()) task.m_journal->apply(std::move(change));
            task.m_skip.clear();
        }
    };
}

auto upload_prepare(blob_queue_t* blob_queue, upload_task_t* task,
                    const std::vector<std::filesystem::path>& roots, upload_folder_t* parent)
    -> std::vector<std::size_t>
{
    preparation_t preparation{*task, blob_queue};
    if (preparation.engine)
    {
        // The results of an attempt that has just ended may still be on their way.
        task->m_journal->flush();
        if (const auto saved = task->m_journal->field("skipped")) preparation.skipped = saved->get<std::set<std::string>>();
        preparation.skipped.insert_range(task->m_skip);
        task->m_skipped = preparation.skipped.size();
    }
    std::vector<std::size_t> result;
    result.reserve(roots.size());
    for (const auto& root : roots)
    {
        if (preparation.skipped.contains(lgo::path_utf8(root))) continue;
        const auto source = preparation.look(root);
        if (!source) continue;
        if (source->entry.reparse) throw std::runtime_error{"不支援上傳符號連結或聯結點（symlink or reparse point）"};
        result.push_back(preparation.add(*source, parent));
    }
    if (result.empty())
    {
        if (task->m_problems.empty()) throw std::runtime_error{"沒有可以上傳的項目"};
        const auto& [path, reason, missing] = task->m_problems.front();
        throw std::runtime_error{std::format("無法讀取 {}（{}）", path, reason)};
    }
    preparation.identify();
    preparation.restore();
    preparation.compare();
    for (auto i = preparation.first; i < task->m_entity_arr.size(); ++i)
        if (const auto* file = dynamic_cast<const upload_file_t*>(task->m_entity_arr[i].get()))
            task->m_size += file->m_size;
    if (preparation.links)
        lgo::log_file(std::format("Upload leaves out {} links: {}\n", preparation.links, task->m_name));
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
    return upload_prepare(blob_queue, task, {std::move(path_local)}, parent).front();
}
