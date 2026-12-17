module;
#include <nlohmann/json.hpp>
module storage.kernel.load;
import std;
import storage.http;
import storage.google;

namespace
{
    struct request_group_t
    {
        std::unique_ptr<google_batch_t> request;
        std::function<void(std::unique_ptr<curl_easy_t>&)> complete;
        std::size_t remaining{};
        payload_budget_t::lease_t lease;
        std::size_t lease_bytes{};
        auto release_lease() -> void { lease.release(); }
        auto ensure_lease(load_state_t& state) -> bool
        {
            if (!lease_bytes || lease || !state.m_payload_budget) return true;
            if (auto acq = state.m_payload_budget->try_acquire_reserved(lease_bytes, true))
            {
                lease = std::move(*acq);
                return true;
            }
            return false;
        }
    };

    auto submit_part(load_state_t& state, curl_multi_worker_t& multi, curl_easy_t&& transport,
                     const std::shared_ptr<request_group_t>& group, std::size_t index,
                     std::size_t count, bool batched) -> void
    {
        google_batch_t request{std::move(transport)};
        request.clear();
        request.m_account_context = group->request->m_account_context;
        request.control_set(group->request->m_control);
        request.m_park_on_failure = true;
        request.m_throw_on_pause = false;
        request.m_journal = group->request->m_journal;
        request.host_set(group->request->host_get());
        for (std::size_t i{};i<count;++i)
            request.copy_part_from(*group->request, index+i);
        if (batched)
        {
            request.google_easy_t::path_set(group->request->path_get());
            request.boundary_set(group->request->boundary_get());
            request.method_post();
        }
        else request.method_single();
        const auto key = request.interface_get();
        state.m_end.emplace(key,[&state,group,index,count](auto& result)
        {
            auto& part = dynamic_cast<google_batch_t&>(*result);
            for (std::size_t i{};i<count;++i)
                group->request->response_get(index+i) = part.response_get(i);
            group->remaining -= count;
            if (group->remaining) return;
            // Keep the same grouped checkpoint and completion contract as batch
            // mode. Each successful envelope has its own durable response, so
            // rebuilding the same envelopes replays completed children.
            try
            {
                group->request->restore_response(group->request->saved_response());
                group->request->checkpoint();
                group->request->mark_checkpoint_pending(false);
            }
            catch (const std::exception& error)
            {
                group->request->mark_checkpoint_pending(true);
                group->request->m_suspended = true;
                group->release_lease();
                if (group->request->m_control)
                    group->request->m_control->fail(error.what());
                state.m_parked.push_back({std::move(group->request), std::move(group->complete)});
                return;
            }
            // A successful child parked during Pause already returned its
            // handle to the pool. Its deferred callback must stay handle-free.
            if (auto handle=result->take_transport()) group->request->bind_transport(handle);
            std::unique_ptr<curl_easy_t> completed{std::move(group->request)};
            group->complete(completed);
            result = std::move(completed);
        });
        state.m_end_leases.emplace(key, load_state_t::end_lease_t{
            {}, group->request->m_control, 0,
            [group] { group->release_lease(); },
            [&state, group] { return group->ensure_lease(state); }
        });
        multi.add(std::move(request));
    }
}

auto task_batch_submit(load_state_t& state, curl_multi_worker_t& multi, google_batch_t&& request) -> void
{
    const bool batched = state.m_settings.batch_request;
    const auto count = batched ? state.m_settings.batch_size : std::size_t{1};
    if (batched && request.part_count() <= count)
    {
        multi.add(std::move(request));
        return;
    }
    const auto orig_key = request.interface_get();
    auto callback = state.m_end.extract(orig_key);
    if (callback.empty()) throw std::logic_error{"Missing task request callback."};
    auto lease_node = state.m_end_leases.extract(orig_key);
    auto group = std::make_shared<request_group_t>();
    group->remaining = request.part_count();
    group->complete = std::move(callback.mapped());
    if (!lease_node.empty())
    {
        group->lease_bytes = lease_node.mapped().lease_bytes;
        group->lease = std::move(lease_node.mapped().lease);
    }
    group->request = std::make_unique<google_batch_t>(std::move(request));
    // Pending descriptions own no handles. The same GUI pool limits actual
    // HTTP concurrency, even when many content groups are split at once.
    for (std::size_t index=count; index<group->remaining; index+=count)
    {
        const auto size = std::min(count,group->remaining-index);
        state.m_pending_parts.push_back({group->request->m_control,
            [&state,group,index,size,batched](auto& worker, auto&& easy)
            { submit_part(state,worker,std::move(easy),group,index,size,batched); },
            [group] { group->release_lease(); },
            [&state, group] { return group->ensure_lease(state); }});
    }
    google_easy_t first{curl_easy_t{group->request->take_transport()}};
    submit_part(state,multi,std::move(first),group,0,std::min(count,group->remaining),batched);
}

auto task_part_begin(load_state_t& state, curl_multi_worker_t& multi, curl_easy_t&& easy) -> bool
{
    for (auto entry=state.m_pending_parts.begin(); entry!=state.m_pending_parts.end();)
    {
        const auto control = entry->control;
        if (control && control->cancelled)
        {
            if (entry->release_lease) entry->release_lease();
            entry = state.m_pending_parts.erase(entry);
            continue;
        }
        if (control && (control->paused || control->user_paused))
        {
            if (entry->release_lease) entry->release_lease();
            ++entry;
            continue;
        }
        if (entry->acquire_lease && !entry->acquire_lease())
        {
            ++entry;
            continue;
        }
        auto submit = std::move(entry->submit);
        state.m_pending_parts.erase(entry);
        submit(multi,std::move(easy));
        return true;
    }
    return false;
}
