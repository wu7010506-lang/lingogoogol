module;
#include <nlohmann/json.hpp>
module storage.kernel.load;
import std;
import external.curl;
import lgo.io;
import storage.encode;
import storage.http;
import storage.google;
import storage.state;

// How an upload reaches the speed of the line
//
// Google runs the requests of one batch one after another, about half a second each,
// so a batch of 100 keeps its slot busy for a minute, and sending one file after
// another can never fill the line. An account creates about 30 blobs per second, no
// matter how many requests it has. The engine keeps a window of finished requests in
// memory, spreads it over all accounts and sends it in many small batches at once:
//
//   planner (one per task)   reserves IDs, hundreds per durable record
//   builders (shared)        read, compress and encode content; most of the time they wait
//                            for the disk and for the virus scanner, which looks at every file
//   GUI thread               hands finished requests to idle slots, counts results
//
// What is saved: IDs before they are used, and which chunks and pages of a file exist.
// Everything that was in flight during a crash is sent again with the same ID. Google
// answers 409 for a blob that already exists, which is then compared, and overwritten if
// it belongs to an earlier version.
//
// A file that cannot be read, or that changes meanwhile, does not stop the others. Folders
// are written after all files have been read. If there were problems, the task stops before
// that and asks the user, who can repair them or leave these files out.
namespace
{
    using nlohmann::json;
    using clock_type = std::chrono::steady_clock;

    constexpr std::uint64_t content_span{content_size_max_base64};
    constexpr std::uint64_t chunk_span{content_span * 100};
    constexpr std::uint64_t page_chunks{100};
    // Larger batches only wait longer; smaller ones pay the fixed cost more often.
    constexpr std::size_t batch_parts{account_contents};
    constexpr std::size_t window_bytes{128ULL * 1024 * 1024};
    constexpr std::size_t window_objects{9000};
    // One durable record per this much work.
    constexpr std::size_t commit_objects{500};
    constexpr std::size_t commit_bytes{8ULL * 1024 * 1024};
    // Memory of one encoded request besides its content.
    constexpr std::size_t object_overhead{1200};
    // What may wait for the line. A queue in front of a slow line only makes every request
    // older: Google needs its time after the last byte has arrived, and all of it is sent
    // again if the connection breaks. This is enough for the next second of a fast one.
    constexpr std::uint64_t line_bytes{16ULL * 1024 * 1024};

    auto divide_up(std::uint64_t value, std::uint64_t by) -> std::uint64_t { return (value + by - 1) / by; }
    auto page_count(std::uint64_t chunks) -> std::uint64_t
    { return std::max<std::uint64_t>(1, divide_up(chunks, page_chunks)); }

    auto append(std::vector<std::string>& to, std::vector<std::string>& from) -> void
    {
        std::ranges::move(from, std::back_inserter(to));
        from.clear();
    }
    auto append(journal_retire_t& to, journal_retire_t& from) -> void
    {
        append(to.create_intents, from.create_intents);
        append(to.confirmed_blobs, from.confirmed_blobs);
        append(to.allocations, from.allocations);
        append(to.routing, from.routing);
        append(to.fields, from.fields);
    }

    auto same_data(const json& a, const json& b) -> bool
    {
        // Lists of IDs or entries are plain text, unlike the contents of a file.
        const auto& text = b.at("description").get_ref<const std::string&>();
        if (text.starts_with('[')) return a.value("description", "") == text;
        try { return content_blob_decode(a) == content_blob_decode(b); }
        catch (const std::exception&) { return false; }
    }

    // A blob that has been created before an interruption. Its ID was reserved for the same
    // place in the same file or folder, or it is not ours.
    auto compare_existing(std::string_view response, std::string_view request) -> existing_blob_t
    {
        try
        {
            const auto remote = json::parse(response), local = json::parse(request);
            if (remote.at("id") != local.at("id") || remote.value("trashed", false)) return existing_blob_t::foreign;
            const std::string space = local.contains("parents") ? "appDataFolder" : "drive";
            if (std::ranges::none_of(remote.at("spaces"), [&](const json& entry) { return entry == space; }))
                return existing_blob_t::foreign;
            const auto name_of = [](const json& blob) { return json::parse(blob.at("name").get<std::string>()); };
            auto there = name_of(remote), here = name_of(local);
            if (there.at("parent") != here.at("parent") || there.value("name", "") != here.value("name", ""))
                return existing_blob_t::foreign;
            // The encoding may have changed since, so compare what is inside.
            for (auto* name : {&there, &here})
                for (const auto* key : {"c", "r", "e", "t"}) name->erase(key);
            return there == here && same_data(remote, local) ? existing_blob_t::same : existing_blob_t::outdated;
        }
        catch (const std::exception&) { return existing_blob_t::foreign; }
    }

    // Progress of one file or folder. The planner creates it and collects `retire`
    // until it has handed over the last blob; everything else belongs to the GUI thread.
    struct entity_work_t
    {
        upload_entity_t* entity{};
        std::string id;                 // main blob
        std::string source;             // what the user has selected: this file or a folder above
        std::atomic_bool failed{};      // cannot be read, so nothing else of it is needed
        std::uint64_t left{};           // chunks and pages that are not finished
        index_ranges_t chunks, pages;   // finished ones
        bool dirty{};
        journal_retire_t retire;        // obsolete once the whole entity is finished
    };
    struct chunk_work_t
    {
        std::shared_ptr<entity_work_t> file;
        std::uint64_t index{}, size{};
        std::string path, id, address;  // source file; chunk blob and its account
        std::uint64_t file_size{};
        std::int64_t write_time{};      // of the source file when the task started
        std::vector<std::string> ids;   // content blobs
        std::size_t left{};             // blobs that do not exist yet
        journal_retire_t retire;        // obsolete once the chunk is finished
    };
    // One blob that has to be created.
    struct object_t
    {
        std::shared_ptr<chunk_work_t> chunk{};    // content blob or chunk blob ...
        std::shared_ptr<entity_work_t> entity{};  // ... or page blob
        std::uint64_t index{};                    // content or page
        std::uint32_t raw{};                      // file bytes inside
        std::size_t cost{};
        std::shared_ptr<const google_batch_part_t> part{};
    };
    struct build_t
    {
        std::shared_ptr<chunk_work_t> chunk;
        std::string address;  // of these contents
        std::vector<std::uint16_t> contents;
    };
    struct bin_t
    {
        std::deque<object_t> ready;
        std::size_t building{};
    };
    // Planner and builder must agree, or the window would slowly shrink or grow.
    auto content_cost(std::uint64_t raw) -> std::size_t
    { return static_cast<std::size_t>(raw + raw / 32) + object_overhead; }
    auto chunk_cost(std::uint64_t size) -> std::size_t
    {
        const auto rest = size % content_span;
        return static_cast<std::size_t>(size / content_span) * content_cost(content_span) + (rest ? content_cost(rest) : 0);
    }
}

struct upload_engine_state_t
{
    std::mutex mutex;
    std::condition_variable_any work, room;
    std::vector<std::shared_ptr<upload_run_t>> runs;
    std::size_t next_run{};
    std::size_t bytes{}, objects{};  // planned but not created yet, without suspended runs
    std::map<std::string, std::size_t> outstanding;  // the same objects by account
    std::map<std::string, std::uint64_t> assigned;   // contents each account has been given
    std::shared_ptr<request_lanes_t> lanes;
    std::vector<std::jthread> builders;

    explicit upload_engine_state_t(std::shared_ptr<request_lanes_t> pool) : lanes{std::move(pool)} {}
    auto window() const -> std::size_t
    { return std::clamp<std::size_t>(lanes->slots() * batch_parts * 3 / 2, 1500, window_objects); }
    auto build_loop(std::stop_token stop) -> void;
    auto start_locked() -> void
    {
        if (!builders.empty()) return;
        const auto count = std::clamp(std::thread::hardware_concurrency() * 2 / 3, 4U, 12U);
        for (unsigned i{}; i < count; ++i)
            builders.emplace_back([this](std::stop_token stop) { build_loop(stop); });
    }
};

struct upload_run_t
{
    std::shared_ptr<upload_engine_state_t> engine;
    upload_task_t& task;  // planner and GUI thread only
    std::shared_ptr<storage_session_t> session;
    std::shared_ptr<task_journal_t> journal;
    std::shared_ptr<request_control_t> control;
    bool zstd{};
    bool legacy{};  // may contain reservations of the scheduler that came before

    // Guarded by engine->mutex.
    std::map<std::string, bin_t> bins;  // by account
    std::deque<build_t> builds;
    std::size_t ready{}, bytes{}, objects{};
    std::size_t building{};  // contents that have not been read
    std::map<std::string, std::size_t> outstanding;
    std::vector<std::shared_ptr<entity_work_t>> complete_already;
    std::vector<upload_problem_t> problems;
    std::uint64_t undispatched{};
    bool suspended{};
    std::string error;

    std::atomic_bool cancelled{}, planning{true};

    // GUI thread only.
    flights_t<object_t> flights;
    std::vector<std::shared_ptr<entity_work_t>> dirty;
    journal_change_t change;
    bool unsaved{}, unshown{};
    clock_type::time_point next_checkpoint{}, next_show{};

    std::jthread planner;  // last: joined before anything it uses is destroyed

    // Where planning continues. Copied before every step, so that a failed step
    // can be repeated from the last durable position.
    struct resumed_t { index_ranges_t chunks, pages; };
    struct cursor_t
    {
        std::size_t entity{};
        std::shared_ptr<entity_work_t> file;  // set while a file is being planned
        std::shared_ptr<const resumed_t> done;
        std::uint64_t page{}, chunk{};
        bool page_open{};
        std::string page_id, next_id;
        std::string chunk_address;
        std::vector<std::string> chunk_ids;
    };
    struct plan_t
    {
        journal_change_t change;
        std::vector<std::pair<std::string, object_t>> objects;
        std::vector<build_t> builds;
        std::vector<std::shared_ptr<entity_work_t>> complete_already;
        std::map<std::string, std::size_t> claimed;
        std::size_t bytes{}, count{};
        auto full() const -> bool { return count >= commit_objects || bytes >= commit_bytes; }
    };

    upload_run_t(std::shared_ptr<upload_engine_state_t> state, upload_task_t& owner)
    : engine{std::move(state)}, task{owner}, session{owner.m_session}, journal{owner.m_journal},
      control{owner.m_control}, zstd{owner.m_content_zstd}, legacy{!owner.m_journal->field("upload_engine")}
    {}

    // Planner
    auto plan_loop() -> void;
    auto plan_entities(bool folders) -> bool;
    auto files_read() -> bool;
    auto plan_next(cursor_t& at, plan_t& plan) -> void;
    auto plan_folder(upload_folder_t& folder, plan_t& plan) -> void;
    auto plan_page(cursor_t& at, upload_file_t& file, plan_t& plan) -> void;
    auto plan_chunk(cursor_t& at, upload_file_t& file, plan_t& plan) -> void;
    auto next_page_id(const std::string& prefix, const std::string& page_id, const std::string& address,
                      const std::string& kind, entity_work_t& work, plan_t& plan) -> std::string;
    auto reserve(const std::string& address, std::size_t count) -> std::vector<std::string>;
    auto saved_owner(const std::string& field, const std::vector<std::string>& ids,
                     const std::string& fallback) const -> std::string;
    auto data_account(std::size_t count, plan_t& plan) -> std::string;
    auto add_object(const std::string& address, object_t object, const std::string& id, const std::string& name,
                    const std::string& content, plan_t& plan) -> void;
    auto commit(plan_t& plan) -> void;
    auto discard(plan_t& plan) noexcept -> void;
    auto count_objects() const -> std::uint64_t;

    // Builders
    auto build(build_t& job) -> void;

    // With engine->mutex held
    auto claim_locked(const std::string& address, std::size_t count) -> void
    {
        engine->outstanding[address] += count;
        outstanding[address] += count;
    }
    auto release_locked(const std::string& address, std::size_t count) -> void
    {
        for (auto* counts : {&engine->outstanding, &outstanding})
            if (const auto found = counts->find(address); found != counts->end())
                found->second -= std::min(found->second, count);
    }
    // Objects that have been created, or never will be.
    auto settle_locked(const std::string& address, std::size_t count, std::size_t cost) -> void;
    auto give_up_locked(const build_t& job, std::size_t first) -> void;
    auto suspend_locked() -> void;
    auto resume_locked() -> void;
    auto stop_locked() -> void;

    // GUI thread
    auto complete(std::vector<object_t>& done, const std::string& address) -> void;
    auto finish_entity(entity_work_t& work) -> void;
    auto checkpoint() -> void;
    auto poll() -> void;
    auto report() -> void;

    auto account(const std::string& address) const -> const std::shared_ptr<google_account_t>&
    {
        const auto found = session->accounts.find(address);
        if (found == session->accounts.end()) throw std::runtime_error{"此 blob 的服務帳戶未關聯到空間"};
        return found->second;
    }
};

auto upload_run_t::count_objects() const -> std::uint64_t
{
    std::uint64_t total{};
    for (const auto& entity : task.m_entity_arr)
    {
        if (upload_finished(*entity)) continue;
        if (const auto* file = dynamic_cast<const upload_file_t*>(entity.get()))
        {
            const auto chunks = divide_up(file->m_size, chunk_span);
            const auto all = divide_up(file->m_size, content_span) + chunks + page_count(chunks);
            total += all - std::min(all, ranges_count(file->m_done_chunks) * 101 + ranges_count(file->m_done_pages));
        }
        else total += page_count(static_cast<const upload_folder_t&>(*entity).m_entity_arr.size());
    }
    return total;
}

auto upload_run_t::reserve(const std::string& address, std::size_t count) -> std::vector<std::string>
{
    const auto queue = session->queue_for(address, true);
    if (!queue) throw std::runtime_error{"No account reserve is available."};
    return queue->get(count, &cancelled, control);
}

// A blob without a recorded owner belongs to the account of the file.
auto upload_run_t::saved_owner(const std::string& field, const std::vector<std::string>& ids,
                               const std::string& fallback) const -> std::string
{
    if (const auto saved = journal->field(field)) return saved->get<std::string>();
    if (legacy && !ids.empty())
        if (auto known = session->find_owner(ids.front())) return std::move(*known);
    return fallback;
}

// The account that is least behind. An account that Google slows down falls behind
// and gets less new work, so it cannot hold up the others.
auto upload_run_t::data_account(std::size_t count, plan_t& plan) -> std::string
{
    const auto& limiter = google_rate_limiter_t::instance();
    const std::string* best{};
    std::tuple<int, std::size_t, std::uint64_t> best_key;
    std::lock_guard lock{engine->mutex};
    for (const auto& [address, unused] : session->accounts)
    {
        const auto health = limiter.health(account_project(address), address);
        if (health.quota_exhausted) continue;
        const std::tuple key{health.auth_degraded ? 2 : health.in_cooldown ? 1 : 0,
                             engine->outstanding[address], engine->assigned[address]};
        if (best && key >= best_key) continue;
        best = &address;
        best_key = key;
    }
    if (!best) throw std::runtime_error{"所有服務帳戶均已達配額上限，請稍後重試或新增服務帳戶"};
    claim_locked(*best, count);
    engine->assigned[*best] += count;
    plan.claimed[*best] += count;
    return *best;
}

auto upload_run_t::add_object(const std::string& address, object_t object, const std::string& id,
                              const std::string& name, const std::string& content, plan_t& plan) -> void
{
    object.part = blob_create_part(id, name, content, account(address)->appdata(), compare_existing);
    object.cost = object.part->wire->size() + object_overhead;
    plan.bytes += object.cost;
    ++plan.count;
    plan.objects.emplace_back(address, std::move(object));
}

auto upload_run_t::next_page_id(const std::string& prefix, const std::string& page_id, const std::string& address,
                                const std::string& kind, entity_work_t& work, plan_t& plan) -> std::string
{
    const auto key = prefix + page_id, field = "owner:" + key;
    work.retire.allocations.push_back(key);
    if (legacy) work.retire.fields.push_back(field);
    std::string id, owner{address};
    if (const auto saved = journal->allocation(key))
    {
        id = saved->at(0);
        owner = saved_owner(field, *saved, address);
    }
    else
    {
        id = reserve(address, 1).front();
        plan.change.allocations.push_back({key, {id}});
    }
    session->remember(id, owner, kind);
    work.retire.routing.push_back(id);
    return id;
}

auto upload_run_t::plan_folder(upload_folder_t& folder, plan_t& plan) -> void
{
    if (upload_finished(folder)) return;
    auto work = std::make_shared<entity_work_t>();
    work->entity = &folder;
    work->id = folder.m_main_id;
    work->pages = folder.m_done_pages;
    const auto address = session->owner(folder.m_main_id);
    const auto& parent = folder.m_parent->m_main_id;

    // Pages of an earlier session keep the entries they had.
    struct page_t { std::string id, next; json content; };
    std::vector<page_t> pages;
    std::string id = folder.m_main_id;
    std::size_t begin{};
    do
    {
        const auto saved = std::ranges::find_if(folder.m_pages, [&](const auto& page) { return page.id == id; });
        const bool replay = saved != folder.m_pages.end();
        auto content = plan_folder_page(folder, begin, replay ? begin + saved->count : folder.m_entity_arr.size(), replay);
        if (replay && saved->complete) ranges_add(work->pages, pages.size());
        std::string next{"null"};
        if (replay ? saved->next != "null" : content.needs_next)
            next = next_page_id("folder-page:", id, address, "folder", *work, plan);
        if (replay && next != saved->next)
            throw std::runtime_error{"Saved upload directory changed."};
        begin = content.next_cursor;
        pages.push_back({std::exchange(id, next), next, std::move(content.content)});
    } while (id != "null");

    const auto finished = ranges_count(work->pages);
    work->left = pages.size() - std::min<std::uint64_t>(pages.size(), finished);
    if (legacy)
        for (const auto& page : pages)
        {
            work->retire.create_intents.push_back(page.id);
            work->retire.confirmed_blobs.push_back(page.id);
        }
    if (!work->left)
    {
        plan.complete_already.push_back(std::move(work));
        return;
    }
    for (std::size_t index{}; index < pages.size(); ++index)
    {
        if (ranges_contain(work->pages, index)) continue;
        const auto& page = pages[index];
        const json name{{"name", folder.m_name}, {"parent", parent}, {"next", page.next},
                        {"parent_account", session->owner(parent)}, {"next_account", session->owner(page.next)}};
        add_object(session->owner(page.id), {.entity = work, .index = index}, page.id,
                   name.dump(), page.content.dump(), plan);
    }
}

auto upload_run_t::plan_page(cursor_t& at, upload_file_t& file, plan_t& plan) -> void
{
    auto& work = *at.file;
    const auto chunks = divide_up(file.m_size, chunk_span);
    const auto first = at.page * page_chunks, last = std::min(first + page_chunks, chunks);
    const auto address = session->owner(file.m_main_id);
    at.next_id = at.page + 1 < page_count(chunks)
        ? next_page_id("file-page:", at.page_id, address, "file", work, plan) : "null";
    at.chunk = first;
    at.page_open = true;
    at.chunk_ids.clear();
    at.chunk_address = "null";

    if (first < last)
    {
        const auto group = work.id + ":" + std::to_string(at.page);
        const auto key = "chunk-ids:" + group, field = "owner:chunk-group:" + group;
        work.retire.allocations.push_back(key);
        work.retire.fields.push_back(field);
        auto saved = journal->allocation(key);
        std::vector<std::string> old;
        if (legacy)
        {
            // The previous scheduler reserved chunks one by one, in order.
            for (auto chunk = first; chunk < last; ++chunk)
            {
                const auto old_key = "chunk:" + work.id + ":" + std::to_string(chunk * chunk_span);
                work.retire.allocations.push_back(old_key);
                if (saved || old.size() != chunk - first) continue;
                if (chunk < file.m_chunk_arr.size()) old.push_back(file.m_chunk_arr[chunk].m_id);
                else if (const auto known = journal->allocation(old_key)) old.push_back(known->at(0));
            }
        }
        if (saved)
        {
            at.chunk_ids = std::move(*saved);
            at.chunk_address = saved_owner(field, at.chunk_ids, address);
        }
        else
        {
            if (!old.empty()) at.chunk_address = saved_owner(field, old, address);
            else if (chunks == 1) at.chunk_address = address;
            else
            {
                at.chunk_address = session->choose((last - first) * drive_write_quota_units);
                plan.change.fields.emplace_back(field, at.chunk_address);
            }
            at.chunk_ids = std::move(old);
            if (const auto missing = last - first - at.chunk_ids.size())
                at.chunk_ids.append_range(reserve(at.chunk_address, missing));
            plan.change.allocations.emplace_back(key, at.chunk_ids);
        }
        if (at.chunk_ids.size() != last - first)
            throw std::runtime_error{"Upload source changed since the saved task: " + file.m_path_local};
        if (legacy)
            for (auto* list : {&work.retire.create_intents, &work.retire.confirmed_blobs, &work.retire.routing})
                list->append_range(at.chunk_ids);
    }
    if (legacy)
    {
        work.retire.create_intents.push_back(at.page_id);
        work.retire.confirmed_blobs.push_back(at.page_id);
    }
    if (ranges_contain(at.done->pages, at.page)) return;
    const auto& parent = file.m_parent->m_main_id;
    const json name{{"name", file.m_name}, {"size", file.m_size}, {"parent", parent}, {"next", at.next_id},
                    {"parent_account", session->owner(parent)}, {"next_account", session->owner(at.next_id)},
                    {"account", at.chunk_address}};
    add_object(session->owner(at.page_id), {.entity = at.file, .index = at.page}, at.page_id,
               name.dump(), json(at.chunk_ids).dump(), plan);
}

auto upload_run_t::plan_chunk(cursor_t& at, upload_file_t& file, plan_t& plan) -> void
{
    const auto address = session->owner(file.m_main_id);
    auto chunk = std::make_shared<chunk_work_t>();
    chunk->file = at.file;
    chunk->index = at.chunk;
    chunk->path = file.m_path_local;
    chunk->file_size = file.m_size;
    chunk->write_time = file.m_write_time;
    chunk->size = std::min(chunk_span, file.m_size - at.chunk * chunk_span);
    chunk->id = at.chunk_ids[at.chunk - at.page * page_chunks];
    chunk->address = at.chunk_address;
    const auto count = static_cast<std::size_t>(divide_up(chunk->size, content_span));
    const auto key = "content:" + chunk->id, field = "owner:" + key;
    chunk->retire.allocations.push_back(key);
    chunk->retire.fields.push_back(field);

    bool uploaded{};
    json owners = address;
    if (legacy && at.chunk < file.m_chunk_arr.size() && !file.m_chunk_arr[at.chunk].m_content_id.empty())
    {
        chunk->ids = file.m_chunk_arr[at.chunk].m_content_id;
        uploaded = file.m_chunk_arr[at.chunk].m_transfer_end;
    }
    else if (auto saved = journal->allocation(key)) chunk->ids = std::move(*saved);
    if (!chunk->ids.empty())
    {
        if (chunk->ids.size() != count)
            throw std::runtime_error{"Upload source changed since the saved task: " + file.m_path_local};
        if (auto saved = journal->field(field)) owners = std::move(*saved);
        else owners = saved_owner(field, chunk->ids, address);
    }
    else
    {
        // A small file stays with one account, so that its blobs can share a batch. The
        // chunks of others are divided up: one account would need seconds for a whole one.
        if (file.m_size <= account_contents * content_span) chunk->ids = reserve(address, count);
        else
        {
            owners = json::array();
            for (std::size_t first{}; first < count; first += account_contents)
            {
                const auto part = std::min(account_contents, count - first);
                const auto owner = data_account(part, plan);
                chunk->ids.append_range(reserve(owner, part));
                owners.push_back(owner);
            }
            plan.change.fields.emplace_back(field, owners);
        }
        plan.change.allocations.emplace_back(key, chunk->ids);
    }
    if (legacy)
        for (auto* list : {&chunk->retire.create_intents, &chunk->retire.confirmed_blobs, &chunk->retire.routing})
            list->append_range(chunk->ids);
    chunk->left = 1 + (uploaded ? 0 : count);
    const json name{{"parent", at.file->id}, {"parent_account", address}, {"account", owners}};
    add_object(chunk->address, {.chunk = chunk}, chunk->id, name.dump(), json(chunk->ids).dump(), plan);
    if (uploaded) return;
    for (std::size_t first{}; first < count; first += account_contents)
    {
        build_t job{.chunk = chunk, .address = content_owner(owners, first),
                    .contents = std::vector<std::uint16_t>(std::min(account_contents, count - first))};
        std::ranges::iota(job.contents, static_cast<std::uint16_t>(first));
        plan.builds.push_back(std::move(job));
    }
    plan.count += count;
    plan.bytes += chunk_cost(chunk->size);
}

// One folder, or one chunk of a file together with the page it starts.
auto upload_run_t::plan_next(cursor_t& at, plan_t& plan) -> void
{
    if (at.file && at.file->failed)
    {
        const auto& file = static_cast<const upload_file_t&>(*task.m_entity_arr[at.entity]);
        const auto rest = (divide_up(file.m_size, chunk_span) - at.chunk) * (page_chunks + 1);
        at.file.reset();
        at.done.reset();
        ++at.entity;
        std::lock_guard lock{engine->mutex};
        undispatched -= std::min(undispatched, rest);
        return;
    }

    auto& entity = *task.m_entity_arr[at.entity];
    if (auto* folder = dynamic_cast<upload_folder_t*>(&entity))
    {
        plan_folder(*folder, plan);
        ++at.entity;
        return;
    }
    auto& file = static_cast<upload_file_t&>(entity);
    const auto chunks = divide_up(file.m_size, chunk_span), pages = page_count(chunks);
    if (!at.file)
    {
        if (upload_finished(file)) { ++at.entity; return; }
        auto done = std::make_shared<resumed_t>(file.m_done_chunks, file.m_done_pages);
        for (std::size_t i{}; i < file.m_chunk_arr.size(); ++i)
            if (file.m_chunk_arr[i].m_transfer_end && file.m_chunk_arr[i].m_load_end) ranges_add(done->chunks, i);
        for (const auto& page : file.m_pages)
            if (page.complete) ranges_add(done->pages, page.begin / page_chunks);
        at.file = std::make_shared<entity_work_t>();
        at.file->entity = &file;
        at.file->id = file.m_main_id;
        at.file->source = lgo::path_utf8(lgo::utf8_path(file.m_path_local).parent_path());
        for (const auto* folder = file.m_parent; folder && folder != &task.m_pos; folder = folder->m_parent)
            at.file->source = folder->m_path_local;
        at.file->chunks = done->chunks;
        at.file->pages = done->pages;
        at.file->left = chunks + pages - std::min(chunks + pages, ranges_count(done->chunks) + ranges_count(done->pages));
        at.done = std::move(done);
        at.page = 0;
        at.page_open = false;
        at.page_id = file.m_main_id;
    }
    const auto last = std::min((at.page + 1) * page_chunks, chunks);
    if (!at.page_open) plan_page(at, file, plan);
    while (at.chunk < last && ranges_contain(at.done->chunks, at.chunk)) ++at.chunk;
    if (at.chunk < last)
    {
        plan_chunk(at, file, plan);
        ++at.chunk;
    }
    if (at.chunk < last) return;
    at.page_open = false;
    at.page_id = at.next_id;
    if (++at.page < pages) return;
    // Nothing of it was missing, only the note that it is finished.
    if (ranges_count(at.done->chunks) + ranges_count(at.done->pages) >= chunks + pages)
        plan.complete_already.push_back(at.file);
    at.file.reset();
    at.done.reset();
    ++at.entity;
}

auto upload_run_t::commit(plan_t& plan) -> void
{
    // Every ID is on disk before the first request that uses it can start.
    if (!plan.change.empty()) journal->apply(std::move(plan.change));
    {
        std::lock_guard lock{engine->mutex};
        if (cancelled) throw std::runtime_error{"Task cancelled."};
        for (auto& [address, object] : plan.objects)
        {
            claim_locked(address, 1);
            bins[address].ready.push_back(std::move(object));
            ++ready;
        }
        for (auto& job : plan.builds)
        {
            const auto address = job.address;
            const auto count = job.contents.size();
            auto& claimed = plan.claimed[address];
            const auto covered = std::min(claimed, count);
            claimed -= covered;
            if (covered < count) claim_locked(address, count - covered);
            bins[address].building += count;
            building += count;
            builds.push_back(std::move(job));
        }
        for (const auto& [address, rest] : plan.claimed)
            if (rest) release_locked(address, rest);
        bytes += plan.bytes;
        objects += plan.count;
        if (!suspended)
        {
            engine->bytes += plan.bytes;
            engine->objects += plan.count;
        }
        std::ranges::move(plan.complete_already, std::back_inserter(complete_already));
    }
    engine->work.notify_all();
}

auto upload_run_t::discard(plan_t& plan) noexcept -> void
{
    std::lock_guard lock{engine->mutex};
    for (const auto& [address, count] : plan.claimed) release_locked(address, count);
}

auto upload_run_t::plan_loop() -> void
{
    struct finished_t { std::atomic_bool& planning; ~finished_t() { planning = false; } } finished{planning};
    {
        const auto total = count_objects();
        std::lock_guard lock{engine->mutex};
        undispatched = total;
    }
    // Until every file has been read, it is not certain what the folders contain.
    if (plan_entities(false) && files_read()) plan_entities(true);
}

// Returns whether all of them are or could be read.
auto upload_run_t::files_read() -> bool
{
    std::unique_lock lock{engine->mutex};
    engine->room.wait(lock, [&] { return cancelled || !building; });
    return !cancelled && problems.empty() && task.m_problems.empty();
}

// Plans all files or all folders. Returns false after a cancellation.
auto upload_run_t::plan_entities(bool folders) -> bool
{
    for (cursor_t cursor; cursor.entity < task.m_entity_arr.size();)
    {
        {
            std::unique_lock lock{engine->mutex};
            engine->room.wait(lock, [&]
            {
                if (cancelled) return true;
                if (suspended || !error.empty()) return false;
                // A small share is always granted, so one task cannot starve another.
                return (engine->bytes < window_bytes && engine->objects < engine->window()) ||
                       (objects < commit_objects && bytes < commit_bytes);
            });
            if (cancelled) return false;
        }
        auto next = cursor;
        plan_t plan;
        try
        {
            while (!plan.full() && next.entity < task.m_entity_arr.size())
            {
                if (cancelled || control->cancelled) { discard(plan); return false; }
                const bool folder = dynamic_cast<const upload_folder_t*>(task.m_entity_arr[next.entity].get()) != nullptr;
                if (folder == folders) plan_next(next, plan);
                else ++next.entity;
            }
            commit(plan);
            cursor = std::move(next);
        }
        catch (const std::exception& failure)
        {
            discard(plan);
            if (cancelled || control->cancelled) return false;
            // The GUI thread pauses the task with this text. After a retry the
            // same step runs again from the last durable position.
            std::lock_guard lock{engine->mutex};
            error = *failure.what() ? failure.what() : "Upload planning failed.";
        }
    }
    return true;
}

auto upload_run_t::settle_locked(const std::string& address, std::size_t count, std::size_t cost) -> void
{
    release_locked(address, count);
    bytes -= std::min(bytes, cost);
    objects -= std::min(objects, count);
    if (!suspended)
    {
        engine->bytes -= std::min(engine->bytes, cost);
        engine->objects -= std::min(engine->objects, count);
    }
    engine->room.notify_all();
}

auto upload_run_t::give_up_locked(const build_t& job, std::size_t first) -> void
{
    const auto contents = std::span{job.contents}.subspan(first);
    std::size_t cost{};
    for (const std::uint64_t index : contents)
        cost += content_cost(std::min(content_span, job.chunk->size - index * content_span));
    bins[job.address].building -= contents.size();
    building -= contents.size();
    undispatched -= std::min<std::uint64_t>(undispatched, contents.size());
    settle_locked(job.address, contents.size(), cost);
}

auto upload_run_t::build(build_t& job) -> void
{
    const auto shared = job.chunk;
    const auto& chunk = *shared;
    std::vector<object_t> done;
    std::size_t next{};
    std::string failure;
    std::optional<upload_problem_t> problem;
    // Returns whether the rest of the job is still wanted.
    auto deliver = [&]() -> bool
    {
        std::lock_guard lock{engine->mutex};
        if (cancelled) return false;
        if (problem || chunk.file->failed)
        {
            // Whoever takes the remaining jobs of this file will find that it has failed.
            if (problem && !chunk.file->failed.exchange(true)) problems.push_back(std::move(*problem));
            give_up_locked(job, next - done.size());
            return false;
        }
        if (suspended || !failure.empty())
        {
            next -= done.size();
            job.contents.erase(job.contents.begin(), job.contents.begin() + static_cast<std::ptrdiff_t>(next));
            builds.push_front(std::move(job));
            if (!failure.empty() && error.empty()) error = std::move(failure);
            return false;
        }
        auto& bin = bins[job.address];
        bin.building -= done.size();
        building -= done.size();
        if (!building) engine->room.notify_all();
        ready += done.size();
        std::ranges::move(done, std::back_inserter(bin.ready));
        done.clear();
        return true;
    };
    try
    {
        if (chunk.file->failed) { deliver(); return; }
        const bool appdata = account(job.address)->appdata();
        const source_file_t source{lgo::utf8_path(chunk.path)};
        // A file that changes while it is read would become a mixture of two versions.
        const auto verify = [&]
        {
            const auto now = source.entry();
            if (now.size != chunk.file_size || (chunk.write_time && now.write_time != chunk.write_time))
                throw source_error_t{source_changed};
        };
        verify();
        const json base{{"parent", chunk.id}, {"parent_account", chunk.address}};
        // One read for all contents, which lie close together: each read may have to wait.
        const auto [low, high] = std::ranges::minmax(job.contents);  // a resumed job is not sorted
        const auto begin = low * content_span;
        const auto block = source.read(chunk.index * chunk_span + begin,
            std::min((high + 1) * content_span, chunk.size) - begin);
        while (next < job.contents.size())
        {
            if (cancelled) return;
            // The last ones are delivered after the file has been verified again.
            if (done.size() == 2 * batch_parts && !deliver()) return;
            const std::uint64_t index{job.contents[next]};
            const auto size = std::min(content_span, chunk.size - index * content_span);
            auto raw = block.substr(index * content_span - begin, size);
            auto name = base;
            const auto content = content_blob_encode(std::move(raw), zstd, name);
            object_t object{.chunk = shared, .index = index, .raw = static_cast<std::uint32_t>(size),
                            .cost = content_cost(size)};
            object.part = blob_create_part(chunk.ids[index], name.dump(), content, appdata, compare_existing);
            done.push_back(std::move(object));
            ++next;
        }
        verify();
    }
    catch (const source_error_t& error)
    {
        // Without its disk no other file can be read either. Then the task waits for it.
        const auto& root = chunk.file->source;
        if (const auto there = disk_entry(lgo::utf8_path(root)); there || error.code == source_changed)
            problem = upload_problem_t{chunk.path, error.what(), error.missing()};
        else failure = std::format("無法讀取 {}（{}）", root, system_message(there.error()));
    }
    catch (const std::exception& error)
    {
        failure = *error.what() ? error.what() : "Cannot read upload source.";
    }
    if (!done.empty() || !failure.empty() || problem) deliver();
}

auto upload_engine_state_t::build_loop(std::stop_token stop) -> void
{
    while (true)
    {
        std::shared_ptr<upload_run_t> run;
        build_t job;
        {
            std::unique_lock lock{mutex};
            const bool found = work.wait(lock, stop, [&]
            {
                for (std::size_t i{}; i < runs.size(); ++i)
                {
                    const auto index = (next_run + i) % runs.size();
                    auto& candidate = *runs[index];
                    if (candidate.suspended || candidate.cancelled || !candidate.error.empty() ||
                        candidate.builds.empty()) continue;
                    run = runs[index];
                    job = std::move(candidate.builds.front());
                    candidate.builds.pop_front();
                    next_run = index + 1;
                    return true;
                }
                return false;
            });
            if (!found) return;
        }
        run->build(job);
    }
}

auto upload_run_t::suspend_locked() -> void
{
    if (suspended) return;
    suspended = true;
    engine->bytes -= std::min(engine->bytes, bytes);
    engine->objects -= std::min(engine->objects, objects);
    // Encoded content can be rebuilt from the file at any time; do not keep it.
    std::map<std::pair<std::shared_ptr<chunk_work_t>, std::string>, std::vector<std::uint16_t>> dropped;
    for (auto& [address, bin] : bins)
    {
        std::deque<object_t> kept;
        for (auto& object : bin.ready)
        {
            if (!object.raw) { kept.push_back(std::move(object)); continue; }
            dropped[{object.chunk, address}].push_back(static_cast<std::uint16_t>(object.index));
            ++bin.building;
            ++building;
            --ready;
        }
        bin.ready = std::move(kept);
    }
    for (auto& [owner, contents] : dropped) builds.push_front({owner.first, owner.second, std::move(contents)});
    engine->room.notify_all();
}

auto upload_run_t::resume_locked() -> void
{
    if (!suspended) return;
    suspended = false;
    engine->bytes += bytes;
    engine->objects += objects;
    engine->room.notify_all();
    engine->work.notify_all();
}

auto upload_run_t::stop_locked() -> void
{
    cancelled = true;
    suspend_locked();
    builds.clear();
    bins.clear();
    ready = building = 0;
    for (const auto& [address, count] : std::exchange(outstanding, {}))
        if (const auto found = engine->outstanding.find(address); found != engine->outstanding.end())
            found->second -= std::min(found->second, count);
}

auto upload_run_t::finish_entity(entity_work_t& work) -> void
{
    work.dirty = false;
    change.fields.emplace_back("done:" + work.id, "*");
    append(change.retire, work.retire);
    upload_mark_finished(*work.entity);
}

auto upload_run_t::complete(std::vector<object_t>& done, const std::string& address) -> void
{
    if (cancelled) return;
    std::size_t released{};
    std::uint64_t raw{};
    bool finished{};
    auto advance = [&](const std::shared_ptr<entity_work_t>& work, index_ranges_t& ranges, std::uint64_t index)
    {
        if (work->failed) return;
        ranges_add(ranges, index);
        if (--work->left == 0)
        {
            finish_entity(*work);
            finished = true;
        }
        else if (!std::exchange(work->dirty, true)) dirty.push_back(work);
    };
    for (auto& object : done)
    {
        released += object.cost;
        raw += object.raw;
        if (object.entity) advance(object.entity, object.entity->pages, object.index);
        else if (--object.chunk->left == 0)
        {
            append(change.retire, object.chunk->retire);
            advance(object.chunk->file, object.chunk->file->chunks, object.chunk->index);
        }
    }
    {
        std::lock_guard lock{engine->mutex};
        settle_locked(address, done.size(), released);
    }
    done.clear();
    unsaved = unshown = true;
    task.m_progress += raw;
    if (task.m_state) task.m_state->m_upload_raw_bytes.fetch_add(raw, std::memory_order_relaxed);
    poll();
    if (finished && task.m_end_progress != task.m_entity_arr.end())
        upload_complete(task.m_end_progress->get());
}

// Reports finished work to the journal, which writes it in the background.
auto upload_run_t::checkpoint() -> void
{
    using namespace std::chrono_literals;
    if (!std::exchange(unsaved, false)) return;
    next_checkpoint = clock_type::now() + 500ms;
    for (const auto& work : dirty)
        if (std::exchange(work->dirty, false))  // otherwise finished in the meantime
            change.fields.emplace_back("done:" + work->id, json{{"c", work->chunks}, {"p", work->pages}});
    dirty.clear();
    const auto position = task.m_end_progress - task.m_entity_arr.begin();
    change.progress.emplace_back("task", json{{"progress", task.m_progress}, {"size", task.m_size},
                                              {"begin_progress", position}, {"end_progress", position}});
    session->forget(change.retire.routing);
    journal->apply_deferred(std::exchange(change, {}));
}

auto upload_run_t::poll() -> void
{
    using namespace std::chrono_literals;
    const auto now = clock_type::now();
    if (unshown && now >= next_show)
    {
        unshown = false;
        next_show = now + 100ms;
        upload_progress_show(task);
    }
    if (now >= next_checkpoint) checkpoint();
}

// Everything that could be read has been uploaded. The user decides about the rest.
auto upload_run_t::report() -> void
{
    checkpoint();
    {
        std::lock_guard lock{engine->mutex};
        std::ranges::move(std::exchange(problems, {}), std::back_inserter(task.m_problems));
    }
    auto& all = task.m_problems;
    std::ranges::sort(all, {}, &upload_problem_t::path);
    std::string log;
    for (const auto& [path, reason, missing] : all | std::views::take(1000))
        log += std::format("Upload problem: {} ({})\n", path, reason);
    lgo::log_file(log + std::format("Upload problems: {}\n", all.size()));
    // Many files are free again after a while, and a file that has changed is complete now.
    const bool hopeful = std::ranges::any_of(all, [](const auto& problem) { return !problem.missing; });
    if (hopeful && task.m_retry_prepare && !std::exchange(task.m_tried_again, true))
        return task.m_retry_prepare();
    task.m_preparation_failed = true;  // retry starts by looking at the files again
    task.m_error = std::format("{} 個項目無法上傳，其他都已上傳：{}（{}）", all.size(), all.front().path, all.front().reason);
    task.m_control->fail(task.m_error);
}

upload_engine_t::upload_engine_t(std::shared_ptr<request_lanes_t> lanes)
: m_state{std::make_shared<upload_engine_state_t>(std::move(lanes))} {}

upload_engine_t::~upload_engine_t()
{
    // Tasks may outlive the engine, but nothing builds for them any more.
    for (auto& builder : m_state->builders) builder.request_stop();
    m_state->builders.clear();
}

auto upload_engine_t::handles(const upload_task_t& task) -> bool
{
    return task.m_session && task.m_journal && task.m_write_mode == upload_write_mode_t::generated_post;
}

auto upload_engine_t::suspend(const std::shared_ptr<request_control_t>& control) -> void
{
    std::vector<std::shared_ptr<upload_run_t>> stopped;
    {
        std::lock_guard lock{m_state->mutex};
        for (const auto& run : m_state->runs)
            if (run->control == control && !run->suspended)
            {
                run->suspend_locked();
                stopped.push_back(run);
            }
    }
    for (const auto& run : stopped) run->checkpoint();
}

auto upload_engine_t::cancel(const std::shared_ptr<request_control_t>& control) -> void
{
    {
        std::lock_guard lock{m_state->mutex};
        for (const auto& run : m_state->runs)
            if (run->control == control) run->stop_locked();
    }
    m_state->room.notify_all();
}

auto upload_run_busy(const upload_task_t& task) -> bool
{
    return task.m_run && task.m_run->planning;
}

auto upload_run_checkpoint(upload_task_t& task) -> void
{
    if (task.m_run) task.m_run->checkpoint();
}

auto upload_run_stop(upload_task_t& task) noexcept -> void
{
    const auto run = std::exchange(task.m_run, nullptr);
    if (!run) return;
    {
        std::lock_guard lock{run->engine->mutex};
        run->stop_locked();
        std::erase(run->engine->runs, run);
        run->engine->next_run = 0;
    }
    run->engine->room.notify_all();
    if (run->planner.joinable()) run->planner.join();
    try { run->checkpoint(); } catch (...) {}
}

auto upload_engine_t::begin(load_state_t& state, curl_multi_worker_t& multi, curl_easy_t& easy,
                            upload_task_t& task) -> bool
{
    if (!task.m_run)
    {
        task.m_run = std::make_shared<upload_run_t>(m_state, task);
        {
            std::lock_guard lock{m_state->mutex};
            m_state->start_locked();
            m_state->runs.push_back(task.m_run);
        }
        task.m_run->planner = std::jthread{[run = task.m_run.get()] { run->plan_loop(); }};
    }
    const auto run = task.m_run;
    run->poll();

    std::vector<std::shared_ptr<entity_work_t>> complete_already;
    std::shared_ptr<flights_t<object_t>::flight_t> flight;
    std::string failure;
    bool incomplete{};
    std::shared_ptr<request_lanes_t::lane_t> lane;
    const auto limit = state.m_settings.batch_request
        ? std::clamp<std::size_t>(state.m_settings.batch_size, 1, batch_parts) : std::size_t{1};
    {
        auto& engine = *m_state;
        std::lock_guard lock{engine.mutex};
        if (!run->error.empty())
        {
            failure = std::exchange(run->error, {});
            run->suspend_locked();
        }
        else
        {
            if (run->suspended) run->flights.restart();
            run->resume_locked();
            complete_already.swap(run->complete_already);
        }
        incomplete = !run->planning && !run->objects && !(run->problems.empty() && task.m_problems.empty());
        if (run->ready && failure.empty() && curl_easy_t::read_t::unsent() < line_bytes)
        {
            // Full batches while there is enough for all slots, then smaller and smaller
            // ones. A batch takes as long as its parts together, so the end of a task
            // would otherwise wait for the last ones that are full.
            const auto waiting = std::max<std::uint64_t>(run->undispatched, run->ready);
            const auto target = static_cast<std::size_t>(
                std::clamp<std::uint64_t>(divide_up(waiting, engine.lanes->slots()), 1, limit));
            std::tuple<bool, std::size_t, std::size_t> best_key;
            const std::string* address{};
            bin_t* best{};
            for (auto& [candidate, bin] : run->bins)
            {
                if (bin.ready.empty()) continue;
                const bool partial = bin.ready.size() < target;
                if (partial && bin.building) continue;  // the rest is about to arrive
                const auto used = engine.lanes->used(candidate);
                if (!used) continue;
                const std::tuple<bool, std::size_t, std::size_t> key{
                    partial, *used, std::numeric_limits<std::size_t>::max() - bin.ready.size()};
                if (best && key >= best_key) continue;
                best = &bin;
                best_key = key;
                address = &candidate;
            }
            if (best)
            {
                const auto count = std::min(target, best->ready.size());
                const auto end = best->ready.begin() + static_cast<std::ptrdiff_t>(count);
                flight = run->flights.add(*address, {std::make_move_iterator(best->ready.begin()), std::make_move_iterator(end)});
                best->ready.erase(best->ready.begin(), end);
                run->ready -= count;
                run->undispatched -= std::min<std::uint64_t>(run->undispatched, count);
            }
        }
        else if (failure.empty() && !run->ready && !run->building && !run->planning)
            flight = run->flights.overdue(*engine.lanes);
        if (flight) lane = engine.lanes->take(flight->address);
    }
    if (!failure.empty())
    {
        run->checkpoint();
        task.m_error = failure;
        task.m_control->fail(failure);
        return false;
    }
    if (!complete_already.empty())
    {
        for (const auto& work : complete_already) run->finish_entity(*work);
        run->unsaved = true;
        if (task.m_end_progress != task.m_entity_arr.end()) upload_complete(task.m_end_progress->get());
    }
    if (incomplete) run->report();
    if (!flight) return false;

    easy.m_account_context = run->account(flight->address);
    // Saved responses are not needed: IDs are durable, and creating a blob with a
    // known ID can be repeated.
    easy.m_journal.reset();
    google_batch_t batch{std::move(easy)};
    batch.set_external_cancel(&flight->done);
    for (const auto& object : flight->objects) batch.part_add(object.part);
    if (flight->objects.size() == 1) batch.method_single();
    else
    {
        batch.path_set("/drive/v3");
        batch.method_post();
    }
    auto* key{batch.interface_get()};
    state.m_end_leases.emplace(key, load_state_t::end_lease_t{
        {}, run->control, 0, [lane] { lane->hold(false); }, [lane] { lane->hold(true); return true; }});
    state.m_end.emplace(key, [run, lane, flight](std::unique_ptr<curl_easy_t>&)
        {
            lane->hold(false);
            if (run->flights.finish(flight)) run->complete(flight->objects, flight->address);
        });
    multi.add(std::move(batch));
    return true;
}
