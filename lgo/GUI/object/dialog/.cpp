module lgo.GUI.object.dialog;
import std;
import lgo.math.vec;
import lgo.GUI.primitive;
import lgo.GUI.object.state;
import lgo.GUI.object.focus;
import lgo.GUI.object.object;
import lgo.GUI.object.depth_tracker;
import lgo.GUI.misc;
import lgo.GUI.object.rect;
import lgo.GUI.object.rect_border;
import lgo.GUI.object.scroll;
import lgo.GUI.object.div;
import lgo.GUI.object.text;
import lgo.GUI.object.text_input;
import lgo.GUI.object.button;
import lgo.GUI.object.std;
namespace lgo
{
    namespace
    {
        class framed_input_t : public GUI_object_t
        {
            rect_border_t m_frame;
            std::shared_ptr<text_line_std_input_t> m_input;
            pos_2D m_pos{};
            size_2D m_size{};

          public:
            framed_input_t(engine_t* engine, depth_tracker_t* depth, depth_range_t, pos_2D pos,
                           std::string value, focus_t* focus, size_1D width)
                : GUI_object_t{},
                  m_frame{ engine, depth, pos, size_2D{ width.x, 32 }, theme_bg, size_1D{ 1 },
                           theme_border, depth_range_t{ .06f, .07f } },
                  m_input{ std::make_shared<text_line_std_input_t>(
                      engine, depth, depth_range_t{ .02f, .03f }, pos, std::move(value), focus,
                      theme_text, width) },
                  m_pos{ pos },
                  m_size{ width.x, 32 }
            {}

            ~framed_input_t() override { hide(); }

            auto input() const -> const std::shared_ptr<text_line_std_input_t>& { return m_input; }
            auto get_pos() const -> pos_2D override { return m_pos; }
            auto get_size() const -> size_2D override { return m_size; }
            auto get_margin() const -> size_1D override { return size_1D{ 8 }; }
            auto log(std::uint32_t) const -> void override {}
            auto set_pos(pos_2D pos) -> void override
            {
                m_pos = pos;
                m_frame.set_pos(pos);
                m_input->set_pos(pos);
            }
            auto visit_children(const child_visitor_t& visit) -> void override
            {
                visit(m_frame);
                visit(*m_input);
            }
            auto show_impl(bool base) -> void override
            {
                if (!show_begin(base)) return;
                m_frame.show();
                m_input->show();
                show_end(base);
            }
            auto hide_impl(bool base) -> void override
            {
                if (!hide_begin(base)) return;
                m_input->hide();
                m_frame.hide();
                hide_end(base);
            }
        };
    } // namespace

    modal_dialog_t::modal_dialog_t(engine_t* engine, depth_tracker_t* depth, std::string title,
                                   std::vector<std::string> lines,
                                   std::vector<std::pair<std::string, std::string>> fields,
                                   std::string accept,
                                   std::vector<std::pair<std::string, bool>> checkboxes)
        : m_state{engine, depth}
    {
        m_backdrop = m_state.add_object_shared<rect_t>(
            depth_range_t{.12f, .13f}, pos_2D{}, engine->get_window_size(), color_from_srgb(7, 9, 13));
        m_panel = m_state.add_object_shared<rect_t>(depth_range_t{.10f, .11f}, pos_2D{},
                                                    size_2D{720, 260}, theme_surface);
        m_panel_border = m_state.add_object_shared<rect_border_t>(
            pos_2D{}, size_2D{720, 260}, theme_surface, size_1D{1},
            theme_border, depth_range_t{.08f, .09f});
        m_title = m_state.add_object_shared<text_line_std_t>(
            depth_range_t{.04f, .05f}, pos_2D{}, std::move(title), theme_text, size_1D{672});

        auto body{std::make_shared<divy_flex_soft_t>(
            engine, depth, depth_range_t{.02f, .07f}, pos_2D{}, size_1D{664}, size_1D{6},
            alignment_2D{alignment_x::left, alignment_y::top})};
        for (auto& line : lines)
        {
            body->add_object<text_line_std_t>(
                depth_range_t{.04f, .05f}, std::move(line), theme_text_muted, size_1D{664});
        }
        for (auto& [name, value] : fields)
        {
            body->add_object<text_line_std_t>(
                depth_range_t{.04f, .05f}, std::move(name), theme_text, size_1D{664});
            auto field{body->add_object_shared<framed_input_t>(
                depth_range_t{.02f, .07f}, std::move(value), m_state.get_focus(), size_1D{664})};
            m_inputs.push_back(field->input());
        }
        for (const auto& [name, checked] : checkboxes)
        {
            const auto index = m_checkboxes.size();
            auto button = body->add_object_shared<button_text_t<text_line_std_t>>(
                depth_range_t{.02f, .03f},
                [this, index]
                {
                    auto& checkbox = m_checkboxes[index];
                    checkbox.checked = !checkbox.checked;
                    checkbox.button->set_text(std::string{checkbox.checked ? "[x] " : "[ ] "} + checkbox.label);
                },
                std::string{checked ? "[x] " : "[ ] "} + name, theme_text, size_1D{664});
            m_checkboxes.push_back({name, checked, button});
        }
        m_body_height = std::max<std::int64_t>(24, body->get_size().y);
        m_scroll = m_state.add_object_shared<scroll_t>(
            depth_range_t{.02f, .07f}, pos_2D{}, size_2D{672, m_body_height},
            scroll_axes_t::y, size_1D{8});
        m_scroll->set_scrollbar_colors(theme_surface_hover, theme_track);
        m_scroll->set_content(std::move(body));

        m_error = m_state.add_object_shared<text_line_std_t>(
            depth_range_t{.04f, .05f}, pos_2D{}, "", theme_danger, size_1D{672});
        m_cancel_btn = m_state.add_object_shared<button_classic_std_t>(
            depth_range_t{.02f, .03f}, pos_2D{}, [this] { m_decision = false; }, "取消");
        m_confirm_btn = m_state.add_object_shared<button_classic_std_t>(
            depth_range_t{.02f, .03f}, pos_2D{}, [this] { m_decision = true; }, accept);
        m_confirm_btn->set_style(button_style_t::primary);
        resize(engine->get_window_size());
    }
    auto modal_dialog_t::resize(size_2D size) -> void
    {
        if (size == m_last_window_size) return;
        m_last_window_size = size;
        m_backdrop->set_size(size);
        const auto avail_h{std::max<std::int64_t>(260, size.y - 32)};
        m_height = std::min<std::int64_t>(52 + m_body_height + 92, avail_h);
        const auto viewport_h{std::max<std::int64_t>(80, m_height - 52 - 92)};
        const pos_2D origin{std::max<std::int64_t>(0, (size.x - 720) / 2),
                            std::max<std::int64_t>(0, (size.y - m_height) / 2)};
        m_panel->set_size({720, m_height});
        m_panel->set_pos(origin);
        m_panel_border->set_size({720, m_height});
        m_panel_border->set_pos(origin);
        m_title->set_pos({origin.x + 24, origin.y + 16});
        m_scroll->set_pos({origin.x + 24, origin.y + 52});
        m_scroll->set_size({672, viewport_h});
        m_error->set_pos({origin.x + 24, origin.y + m_height - 84});
        m_cancel_btn->set_pos({origin.x + 480, origin.y + m_height - 48});
        m_confirm_btn->set_pos({origin.x + 600, origin.y + m_height - 48});
    }
    auto modal_dialog_t::values() const -> std::vector<std::string>
    {
        std::vector<std::string> result;
        for (const auto& input : m_inputs)
            result.push_back(input->get_text());
        for (const auto& checkbox : m_checkboxes)
            result.push_back(checkbox.checked ? "true" : "false");
        return result;
    }
} // namespace lgo
