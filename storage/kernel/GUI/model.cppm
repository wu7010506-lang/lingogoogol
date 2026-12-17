export module storage.kernel.GUI.model;

import std;

import storage.google;
import storage.kernel.load;

export
{
    struct upload_drop_plan_t
    {
        std::vector<std::string> accepted_paths;
        std::size_t skipped_nonexistent{};
        std::size_t skipped_symlinks{};
        std::size_t skipped_unsupported{};
        std::size_t skipped_duplicates{};
    };

    auto plan_upload_drop(const std::vector<std::string>& dropped_paths) -> upload_drop_plan_t;

    struct directory_entry_info_t
    {
        std::size_t source_index{};
        std::string id;
        std::string name;
        std::string type;
        std::uint64_t size{};
    };

    auto filter_directory_entries(const std::vector<directory_entry_info_t>& entries,
                                std::string_view query) -> std::vector<directory_entry_info_t>;

    enum class shortcut_action_t
    {
        none,
        close_modal_or_menu,
        refresh,
        focus_search,
        upload_prompt,
        new_folder_prompt,
        paste_items,
        delete_selected,
        navigate_back,
        move_selection_up,
        move_selection_down,
        activate_selected
    };

    struct shortcut_context_t
    {
        bool modal_open{};
        bool account_menu_open{};
        bool diagnostics_open{};
        bool text_input_focused{};
        bool ctrl{};
        bool shift{};
        bool is_repeat{};
        int key{};
    };

    struct shortcut_keycodes_t
    {
        int escape{};
        int f5{};
        int f_key{};
        int u_key{};
        int v_key{};
        int del_key{};
        int backspace{};
        int up{};
        int down{};
        int enter{};
        int kp_enter{};
    };

    auto dispatch_shortcut(const shortcut_context_t& ctx,
                           const shortcut_keycodes_t& keys) -> shortcut_action_t;

    auto sa_preset_counts() -> std::array<std::size_t, 3>;
    auto sa_preset_project_counts(std::size_t total_sas, std::size_t max_per_project = 5,
                                  std::size_t max_projects = 20) -> std::vector<std::size_t>;
    auto sa_preset_target(std::size_t current_count, std::size_t add_count,
                          std::size_t max_total = 100) -> std::size_t;

    auto batch_pause_all(load_state_t& state) -> std::size_t;
    auto batch_resume_all(load_state_t& state) -> std::size_t;
    auto batch_clear_completed(load_state_t& state) -> std::size_t;
    auto batch_cancel_all(load_state_t& state) -> std::size_t;

    struct telemetry_input_t
    {
        std::uint64_t upload_bytes_total{};
        std::uint64_t download_bytes_total{};
        std::size_t active_tasks{};
        std::size_t paused_tasks{};
        std::size_t failed_tasks{};
        std::size_t pending_parts{};
        std::size_t active_workers{};
        std::size_t worker_limit{};
        std::size_t healthy_accounts{};
        std::size_t total_accounts{};
        std::size_t cooldown_accounts{};
        std::size_t exhausted_accounts{};
        std::size_t queue_size{};
    };

    struct telemetry_sample_t
    {
        double upload_mb_s{};
        double download_mb_s{};
        telemetry_input_t snapshot{};
    };

    class telemetry_sampler_t
    {
        double m_alpha{ 0.35 };
        bool m_initialized{};
        std::chrono::steady_clock::time_point m_prev_time{};
        std::uint64_t m_prev_up{};
        std::uint64_t m_prev_down{};
        double m_up_ema_mb_s{};
        double m_down_ema_mb_s{};

      public:
        explicit telemetry_sampler_t(double ema_alpha = 0.35);
        auto sample(std::chrono::steady_clock::time_point now,
                    const telemetry_input_t& in) -> telemetry_sample_t;
    };

    auto collect_telemetry_input(const load_state_t& state,
                                 const storage_session_t* session,
                                 std::size_t active_workers,
                                 std::size_t worker_limit,
                                 std::size_t queue_size) -> telemetry_input_t;
    auto format_telemetry_strip(const telemetry_sample_t& sample) -> std::string;
    auto redact_sensitive_text(std::string_view input) -> std::string;
}
