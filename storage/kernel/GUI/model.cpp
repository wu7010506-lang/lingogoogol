module storage.kernel.GUI.model;

import std;
import lgo.io.file;
import storage.google;
import storage.kernel.load;

namespace
{
    auto ascii_lower_copy(std::string_view text) -> std::string
    {
        std::string out;
        out.reserve(text.size());
        for (const unsigned char ch : text)
        {
            if (ch >= 'A' && ch <= 'Z')
                out.push_back(static_cast<char>(ch - 'A' + 'a'));
            else
                out.push_back(static_cast<char>(ch));
        }
        return out;
    }
} // namespace

auto plan_upload_drop(const std::vector<std::string>& dropped_paths) -> upload_drop_plan_t
{
    upload_drop_plan_t plan;
    struct candidate_t
    {
        std::size_t order{};
        std::string utf8;
        std::string norm_key;
    };
    std::vector<candidate_t> candidates;
    candidates.reserve(dropped_paths.size());

    for (std::size_t i{}; i < dropped_paths.size(); ++i)
    {
        if (dropped_paths[i].empty())
        {
            ++plan.skipped_nonexistent;
            continue;
        }
        const auto path{ lgo::utf8_path(dropped_paths[i]) };
        std::error_code ec;
        const bool reparse{ lgo::is_reparse_or_symlink(path, ec) };
        if (ec)
        {
            if (ec == std::errc::no_such_file_or_directory || ec.value() == 2 || ec.value() == 3)
                ++plan.skipped_nonexistent;
            else
                ++plan.skipped_unsupported;
            continue;
        }
        if (reparse)
        {
            ++plan.skipped_symlinks;
            continue;
        }
        const auto status{ std::filesystem::status(path, ec) };
        if (ec || (!std::filesystem::is_regular_file(status) && !std::filesystem::is_directory(status)))
        {
            ++plan.skipped_unsupported;
            continue;
        }
        candidates.push_back({ i, dropped_paths[i], normalize_destination_key(path) });
    }

    // Evaluate shorter (parent) paths before longer (nested) paths so parent
    // directories win deterministically over children dropped together.
    std::vector<std::size_t> by_depth(candidates.size());
    std::iota(by_depth.begin(), by_depth.end(), std::size_t{ 0 });
    std::ranges::stable_sort(by_depth, [&](std::size_t a, std::size_t b)
    {
        return candidates[a].norm_key.size() < candidates[b].norm_key.size();
    });

    std::vector<std::string> accepted_norms;
    std::vector<bool> keep(candidates.size(), false);
    for (const auto idx : by_depth)
    {
        const auto& norm{ candidates[idx].norm_key };
        const bool overlaps{ std::ranges::any_of(accepted_norms, [&](const std::string& prev)
        {
            return prev == norm || destinations_overlap(prev, norm);
        }) };
        if (overlaps)
        {
            ++plan.skipped_duplicates;
            continue;
        }
        accepted_norms.push_back(norm);
        keep[idx] = true;
    }

    for (std::size_t i{}; i < candidates.size(); ++i)
    {
        if (keep[i]) plan.accepted_paths.push_back(candidates[i].utf8);
    }
    return plan;
}

auto filter_directory_entries(const std::vector<directory_entry_info_t>& entries,
                            std::string_view query) -> std::vector<directory_entry_info_t>
{
    const auto needle{ ascii_lower_copy(query) };
    std::vector<directory_entry_info_t> filtered;
    filtered.reserve(entries.size());
    for (const auto& entry : entries)
    {
        if (!needle.empty() && ascii_lower_copy(entry.name).find(needle) == std::string::npos)
            continue;
        filtered.push_back(entry);
    }
    std::ranges::stable_sort(filtered, [](const auto& a, const auto& b)
    {
        const bool a_dir{ a.type == "folder" };
        const bool b_dir{ b.type == "folder" };
        if (a_dir != b_dir) return a_dir > b_dir;
        return a.source_index < b.source_index;
    });
    return filtered;
}

auto dispatch_shortcut(const shortcut_context_t& ctx,
                       const shortcut_keycodes_t& keys) -> shortcut_action_t
{
    if (ctx.key == keys.escape)
        return ctx.is_repeat ? shortcut_action_t::none : shortcut_action_t::close_modal_or_menu;

    if (ctx.modal_open)
        return shortcut_action_t::none;

    if (ctx.key == keys.f5 && !ctx.ctrl && !ctx.is_repeat)
        return shortcut_action_t::refresh;

    if (ctx.account_menu_open)
        return shortcut_action_t::none;

    if (ctx.ctrl && ctx.key == keys.f_key && !ctx.is_repeat)
        return shortcut_action_t::focus_search;

    if (ctx.ctrl && ctx.key == keys.v_key && !ctx.text_input_focused && !ctx.is_repeat)
        return shortcut_action_t::paste_items;

    if (ctx.ctrl && ctx.key == keys.u_key && !ctx.is_repeat)
        return shortcut_action_t::upload_prompt;

    if (ctx.text_input_focused)
        return shortcut_action_t::none;

    if (!ctx.ctrl && !ctx.is_repeat)
    {
        if (ctx.key == keys.u_key) return shortcut_action_t::upload_prompt;
        if (ctx.key == keys.f_key) return shortcut_action_t::new_folder_prompt;
        if (ctx.key == keys.del_key) return shortcut_action_t::delete_selected;
        if (ctx.key == keys.backspace) return shortcut_action_t::navigate_back;
        if (ctx.key == keys.enter || ctx.key == keys.kp_enter) return shortcut_action_t::activate_selected;
    }

    if (!ctx.ctrl)
    {
        if (ctx.key == keys.up) return shortcut_action_t::move_selection_up;
        if (ctx.key == keys.down) return shortcut_action_t::move_selection_down;
    }

    return shortcut_action_t::none;
}

auto sa_preset_counts() -> std::array<std::size_t, 3>
{
    return { 5, 10, 25 };
}

auto sa_preset_project_counts(std::size_t total_sas, std::size_t max_per_project,
                              std::size_t max_projects) -> std::vector<std::size_t>
{
    if (total_sas == 0 || max_per_project == 0 || max_projects == 0)
        return {};
    const std::size_t capped_per_proj{ std::min<std::size_t>(100, std::max<std::size_t>(1, max_per_project)) };
    std::size_t remaining{ std::min(total_sas, max_projects * capped_per_proj) };
    std::vector<std::size_t> counts;
    while (remaining > 0)
    {
        const std::size_t batch{ std::min(remaining, capped_per_proj) };
        counts.push_back(batch);
        remaining -= batch;
    }
    return counts;
}

auto sa_preset_target(std::size_t current_count, std::size_t add_count,
                      std::size_t max_total) -> std::size_t
{
    if (current_count >= max_total) return max_total;
    const auto room{ max_total - current_count };
    return current_count + std::min(room, add_count);
}

auto batch_pause_all(load_state_t& state) -> std::size_t
{
    std::size_t paused{};
    for (const auto& task : state.m_task_list)
    {
        if (!task || task->m_result != task_result_t::active || !task->m_control ||
            task->m_control->cancelled || task->m_control->user_paused)
            continue;
        task->pause(true);
        ++paused;
    }
    return paused;
}

auto batch_resume_all(load_state_t& state) -> std::size_t
{
    std::size_t resumed{};
    for (const auto& task : state.m_task_list)
    {
        if (!task || task->m_result != task_result_t::active || !task->m_control ||
            task->m_control->cancelled || !task->m_control->user_paused)
            continue;
        task->pause(false);
        ++resumed;
    }
    return resumed;
}

auto batch_clear_completed(load_state_t& state) -> std::size_t
{
    std::size_t cleared{};
    for (const auto& task : state.m_finished_tasks)
    {
        if (!task || task->m_dismissed) continue;
        if (task->m_result == task_result_t::completed ||
            task->m_result == task_result_t::cancelled)
        {
            task->m_dismissed = true;
            ++cleared;
        }
    }
    return cleared;
}

auto batch_cancel_all(load_state_t& state) -> std::size_t
{
    std::size_t cancelled{};
    for (const auto& task : state.m_task_list)
    {
        if (!task || task->m_result != task_result_t::active || !task->m_control)
            continue;
        task->m_control->cancel();
        task->m_dismissed = true;
        ++cancelled;
    }
    batch_clear_completed(state);
    return cancelled;
}

telemetry_sampler_t::telemetry_sampler_t(double ema_alpha)
    : m_alpha{ std::clamp(std::isfinite(ema_alpha) ? ema_alpha : 0.35, 0.01, 1.0) }
{}

auto telemetry_sampler_t::sample(std::chrono::steady_clock::time_point now,
                                 const telemetry_input_t& in) -> telemetry_sample_t
{
    if (!m_initialized)
    {
        m_initialized = true;
        m_prev_time = now;
        m_prev_up = in.upload_bytes_total;
        m_prev_down = in.download_bytes_total;
        return { 0.0, 0.0, in };
    }
    const double dt{ std::chrono::duration<double>(now - m_prev_time).count() };
    if (dt <= 1e-6)
        return { m_up_ema_mb_s, m_down_ema_mb_s, in };

    const auto up_delta{ in.upload_bytes_total >= m_prev_up ? (in.upload_bytes_total - m_prev_up) : std::uint64_t{} };
    const auto down_delta{ in.download_bytes_total >= m_prev_down ? (in.download_bytes_total - m_prev_down) : std::uint64_t{} };
    const double inst_up{ static_cast<double>(up_delta) / (1'000'000.0 * dt) };
    const double inst_down{ static_cast<double>(down_delta) / (1'000'000.0 * dt) };

    m_up_ema_mb_s = m_alpha * inst_up + (1.0 - m_alpha) * m_up_ema_mb_s;
    m_down_ema_mb_s = m_alpha * inst_down + (1.0 - m_alpha) * m_down_ema_mb_s;
    m_prev_time = now;
    m_prev_up = in.upload_bytes_total;
    m_prev_down = in.download_bytes_total;

    return { m_up_ema_mb_s, m_down_ema_mb_s, in };
}

auto collect_telemetry_input(const load_state_t& state,
                             const storage_session_t* session,
                             std::size_t active_workers,
                             std::size_t worker_limit,
                             std::size_t queue_size) -> telemetry_input_t
{
    telemetry_input_t in;
    in.upload_bytes_total = state.m_upload_raw_bytes.load(std::memory_order_relaxed);
    in.download_bytes_total = state.m_download_raw_bytes.load(std::memory_order_relaxed);
    in.pending_parts = state.m_pending_parts.size() + state.m_parked.size();
    in.active_workers = active_workers;
    in.worker_limit = worker_limit;
    in.queue_size = queue_size;

    for (const auto& task : state.m_task_list)
    {
        if (!task) continue;
        if (task->m_result == task_result_t::active)
        {
            if (task->m_control && task->m_control->user_paused)
                ++in.paused_tasks;
            else
                ++in.active_tasks;
        }
    }
    for (const auto& task : state.m_finished_tasks)
    {
        if (!task) continue;
        if (task->m_result == task_result_t::failed)
            ++in.failed_tasks;
    }

    if (session)
    {
        const auto& limiter{ google_rate_limiter_t::instance() };
        for (const auto& [addr, acct] : session->accounts)
        {
            (void)acct;
            ++in.total_accounts;
            const auto at{ addr.find('@') };
            const auto project{ at == std::string::npos ? addr : addr.substr(at + 1) };
            const auto h{ limiter.health(project, addr) };
            if (h.quota_exhausted)
                ++in.exhausted_accounts;
            else if (h.in_cooldown || h.auth_degraded)
                ++in.cooldown_accounts;
            else
                ++in.healthy_accounts;
        }
    }
    return in;
}

auto format_telemetry_strip(const telemetry_sample_t& sample) -> std::string
{
    const auto& s{ sample.snapshot };
    std::string sa_extra;
    if (s.cooldown_accounts > 0)
        sa_extra += std::format(" {} 冷卻", s.cooldown_accounts);
    if (s.exhausted_accounts > 0)
        sa_extra += std::format(" {} 耗盡", s.exhausted_accounts);
    if (!sa_extra.empty())
        sa_extra = " (" + sa_extra.substr(1) + ")";

    return std::format(
        "上傳 {:.1f} MB/s  下載 {:.1f} MB/s  |  任務: {} 執行 / {} 暫停 / {} 失敗  |  Worker: {}/{} (待傳 {})  |  SA: {}/{} 健康{}  |  Reserve: {}",
        sample.upload_mb_s,
        sample.download_mb_s,
        s.active_tasks,
        s.paused_tasks,
        s.failed_tasks,
        s.active_workers,
        s.worker_limit,
        s.pending_parts,
        s.healthy_accounts,
        s.total_accounts,
        sa_extra,
        s.queue_size);
}

auto redact_sensitive_text(std::string_view input) -> std::string
{
    auto is_token_delim = [](unsigned char ch)
    {
        return ch <= 32 || ch == '"' || ch == '\'' || ch == '(' || ch == ')' ||
               ch == '[' || ch == ']' || ch == '{' || ch == '}' || ch == '<' ||
               ch == '>' || ch == ',' || ch == ';' || ch == '=' || ch == '&' ||
               ch == '?' || ch == ':' || ch == '|';
    };
    auto is_path_stop = [](unsigned char ch)
    {
        return ch == '\r' || ch == '\n' || ch == '"' || ch == '(' ||
               ch == ')' || ch == '[' || ch == ']' || ch == '{' || ch == '}' ||
               ch == '<' || ch == '>' || ch == ',' || ch == ';' || ch == '|';
    };
    auto is_alpha = [](unsigned char ch)
    {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    };
    auto ascii_iequals = [](std::string_view a, std::string_view b)
    {
        if (a.size() != b.size()) return false;
        for (std::size_t idx{}; idx < a.size(); ++idx)
        {
            unsigned char ca{ static_cast<unsigned char>(a[idx]) };
            unsigned char cb{ static_cast<unsigned char>(b[idx]) };
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };

    std::string out;
    out.reserve(input.size());
    for (std::size_t i{}; i < input.size();)
    {
        const std::string_view rem{ input.substr(i) };
        // Complete multi-line PEM blocks
        if (rem.starts_with("-----BEGIN"))
        {
            out += "[redacted-pem]";
            const auto end_tag{ input.find("-----END", i + 10) };
            if (end_tag == std::string_view::npos)
            {
                i = input.size();
            }
            else
            {
                const auto close_dash{ input.find("-----", end_tag + 8) };
                i = (close_dash == std::string_view::npos) ? input.size() : (close_dash + 5);
            }
            continue;
        }
        // Bearer authorization headers
        if (rem.size() >= 7 && ascii_iequals(rem.substr(0, 7), "bearer ") &&
            (i == 0 || is_token_delim(static_cast<unsigned char>(input[i - 1]))))
        {
            out += "Bearer [redacted]";
            i += 7;
            while (i < input.size() && input[i] == ' ') ++i;
            while (i < input.size() && !is_token_delim(static_cast<unsigned char>(input[i]))) ++i;
            continue;
        }
        // Embedded OAuth access/refresh tokens (including URL paths and query params)
        if (rem.starts_with("ya29.") || rem.starts_with("1//"))
        {
            out += "[redacted]";
            i += rem.starts_with("ya29.") ? 5 : 3;
            while (i < input.size() &&
                   !is_token_delim(static_cast<unsigned char>(input[i])) &&
                   input[i] != '/')
            {
                ++i;
            }
            continue;
        }
        // Windows drive paths, UNC paths, or sensitive app subfolders (including spaces & balanced parens)
        const bool is_drive{
            i + 2 < input.size() &&
            is_alpha(static_cast<unsigned char>(input[i])) &&
            input[i + 1] == ':' &&
            (input[i + 2] == '\\' || input[i + 2] == '/')
        };
        const bool is_unc{ i + 1 < input.size() && input[i] == '\\' && input[i + 1] == '\\' };
        const bool is_at_tok_start{ i == 0 || is_token_delim(static_cast<unsigned char>(input[i - 1])) };
        const bool is_rel_secret{
            is_at_tok_start &&
            (rem.starts_with("key/") || rem.starts_with("key\\") ||
             rem.starts_with("cloud_project/") || rem.starts_with("cloud_project\\") ||
             rem.starts_with("root/") || rem.starts_with("root\\") ||
             rem.starts_with("task/") || rem.starts_with("task\\"))
        };
        if (is_drive || is_unc || is_rel_secret)
        {
            out += "[redacted-path]";
            const std::size_t start{ i };
            const char quote_char{
                (i > 0 && (input[i - 1] == '"' || input[i - 1] == '\'')) ? input[i - 1] : '\0'
            };
            i += is_drive ? 3 : 2;
            if (quote_char != '\0')
            {
                while (i < input.size() &&
                       input[i] != quote_char &&
                       input[i] != '\r' &&
                       input[i] != '\n')
                {
                    ++i;
                }
            }
            else
            {
                auto is_unquoted_hard_stop = [](unsigned char ch)
                {
                    return ch == '\r' || ch == '\n' || ch == '"' ||
                           ch == '<' || ch == '>' || ch == '|';
                };
                int paren_depth{};
                int bracket_depth{};
                while (i < input.size())
                {
                    const unsigned char ch{ static_cast<unsigned char>(input[i]) };
                    if (ch == '(')
                    {
                        ++paren_depth;
                        ++i;
                        continue;
                    }
                    if (ch == ')')
                    {
                        if (paren_depth == 0) break;
                        --paren_depth;
                        ++i;
                        continue;
                    }
                    if (ch == '[')
                    {
                        ++bracket_depth;
                        ++i;
                        continue;
                    }
                    if (ch == ']')
                    {
                        if (bracket_depth == 0) break;
                        --bracket_depth;
                        ++i;
                        continue;
                    }
                    if (is_unquoted_hard_stop(ch)) break;
                    if (paren_depth > 0 || bracket_depth > 0)
                    {
                        ++i;
                        continue;
                    }
                    if (ch == ',')
                    {
                        bool has_sep_ahead{};
                        int la_paren{ paren_depth };
                        int la_bracket{ bracket_depth };
                        for (std::size_t k{ i + 1 }; k < input.size(); ++k)
                        {
                            const unsigned char ck{ static_cast<unsigned char>(input[k]) };
                            if (ck == '\\' || ck == '/')
                            {
                                has_sep_ahead = true;
                                break;
                            }
                            if (ck == '(') { ++la_paren; continue; }
                            if (ck == ')')
                            {
                                if (la_paren == 0) break;
                                --la_paren;
                                continue;
                            }
                            if (ck == '[') { ++la_bracket; continue; }
                            if (ck == ']')
                            {
                                if (la_bracket == 0) break;
                                --la_bracket;
                                continue;
                            }
                            if (is_unquoted_hard_stop(ck)) break;
                            if (la_paren > 0 || la_bracket > 0) continue;
                            if (ck == ';') break;
                            if (ck == ':' &&
                                (k + 1 >= input.size() || static_cast<unsigned char>(input[k + 1]) <= 32))
                                break;
                        }
                        if (has_sep_ahead)
                        {
                            ++i;
                            continue;
                        }
                        break;
                    }
                    if (is_path_stop(ch)) break;
                    if (ch == ':' && i > start + 1 &&
                        (i + 1 >= input.size() || static_cast<unsigned char>(input[i + 1]) <= 32))
                    {
                        break;
                    }
                    ++i;
                }
            }
            continue;
        }
        if (is_token_delim(static_cast<unsigned char>(input[i])))
        {
            out.push_back(input[i++]);
            continue;
        }
        // Scan one token for embedded OAuth tokens or email addresses (@ with non-empty sides)
        std::size_t end{ i };
        while (end < input.size() && !is_token_delim(static_cast<unsigned char>(input[end])))
            ++end;
        const std::string_view tok{ input.substr(i, end - i) };
        const auto pos_ya29{ tok.find("ya29.") };
        const auto pos_1sl{ tok.find("1//") };
        const auto secret_pos{
            (pos_ya29 == std::string_view::npos) ? pos_1sl :
            (pos_1sl == std::string_view::npos) ? pos_ya29 :
            std::min(pos_ya29, pos_1sl)
        };
        if (secret_pos != std::string_view::npos && secret_pos > 0)
        {
            const std::string_view prefix{ tok.substr(0, secret_pos) };
            const auto at_in_prefix{ prefix.find('@') };
            if (at_in_prefix != std::string_view::npos && at_in_prefix > 0 && at_in_prefix + 1 < prefix.size())
                out += "[redacted-account]";
            else
                out.append(prefix);
            i += secret_pos;
            continue;
        }
        const auto at_pos{ tok.find('@') };
        if (at_pos != std::string_view::npos && at_pos > 0 && at_pos + 1 < tok.size())
        {
            out += "[redacted-account]";
            i = end;
            continue;
        }
        out.append(tok);
        i = end;
    }
    return out;
}
