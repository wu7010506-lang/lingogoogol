module lgo.GUI.object.button;

import std;

import lgo.io.file;
import lgo.math.vec;
import lgo.GUI.misc;
import lgo.GUI.primitive;
import lgo.GUI.font;
import lgo.GUI.object.object;
import lgo.GUI.object.depth_tracker;
import lgo.GUI.object.rect_border;
import lgo.GUI.object.text;
import lgo.GUI.object.click_area;
import lgo.GUI.object.std;

namespace lgo
{
    button_classic_impl_t::button_classic_impl_t
    (
        engine_t* engine,
        depth_tracker_t* depth_tracker,
        depth_range_t depth_range,
        pos_2D pos,
        std::string display_text,
        size_2D size,
        color_t content_color,
        size_1D border_size,
        color_t border_color
    )
    :
        m_engine{ engine },
        m_rect
        {
            engine,
            depth_tracker,
            pos,
            size,
            content_color,
            border_size,
            border_color,
            depth_range_t{ (depth_range.near + depth_range.far) / 2, depth_range.far }
        },
        m_text
        {
            m_engine,
            depth_tracker,
            depth_range_t{ depth_range.near, (depth_range.near + depth_range.far) / 2 },
            m_rect.content_get_pos(),
            display_text,
            m_rect.content_get_size(),
            size_1D{ 0x10 },
            font_preference_t::default_get(),
            theme_text,
            alignment_2D{ alignment_x::center, alignment_y::center }
        }
    {
        apply_visual_state();
    }

    auto button_classic_impl_t::get_pos() const -> pos_2D
    {
        return m_rect.get_pos();
    }

    auto button_classic_impl_t::set_pos(pos_2D pos) -> void
    {
        std::unique_lock lock{ m_mutex };
        m_rect.set_pos(pos);
        m_text.set_pos(m_rect.content_get_pos());
        return;
    }

    auto button_classic_impl_t::get_size() const -> size_2D
    {
        return m_rect.get_size();
    }

    auto button_classic_impl_t::get_margin() const -> size_1D
    {
        return size_1D{ 0 };
    }

    auto button_classic_impl_t::log(std::uint32_t tab_count) const -> void
    {
        if constexpr (!gui_object_names_enabled) return;
        log_file(tab(tab_count) + "{\n");
        log_file(tab(tab_count + 1) + "type: button_classic_impl_t\n");
        GUI_object_t::log(tab_count + 1);
        log_file(tab(tab_count + 1) + "rect:\n");
        m_rect.log(tab_count + 1);
        log_file(tab(tab_count + 1) + "text:\n");
        m_text.log(tab_count + 1);
        log_file(tab(tab_count) + "}\n");
        return;
    }

    auto button_classic_impl_t::depth_range_get() const -> depth_range_t
    {
        return m_rect.depth_range_get();
    }

    auto button_classic_impl_t::apply_visual_state() -> void
    {
        struct style_palette_t
        {
            color_t rest_bg, rest_border, rest_text;
            color_t hover_bg, hover_border, hover_text;
            color_t press_bg, press_border, press_text;
            color_t dis_bg, dis_border, dis_text;
        };
        static const style_palette_t palettes[]
        {
            // secondary
            {
                theme_surface_elevated, theme_border, theme_text,
                theme_surface_hover, theme_accent_hover, theme_text,
                theme_primary_bg, theme_accent_hover, std_white,
                theme_surface, theme_border, theme_text_muted
            },
            // primary
            {
                theme_primary_bg, theme_primary_hover, std_white,
                theme_primary_hover, theme_accent_hover, std_white,
                theme_primary_active, theme_accent_hover, std_white,
                color_from_srgb(24, 48, 84), theme_border, theme_text_muted
            },
            // danger
            {
                theme_danger_bg, theme_danger, color_from_srgb(255, 161, 152),
                theme_danger_hover, color_from_srgb(255, 123, 114), std_white,
                color_from_srgb(182, 35, 36), std_white, std_white,
                theme_surface, theme_border, theme_text_muted
            }
        };
        const auto& p{ palettes[static_cast<std::size_t>(m_style)] };
        if (!m_button_enabled)
        {
            m_rect.content_set_color(p.dis_bg);
            m_rect.border_set_color(p.dis_border);
            m_text.set_color(p.dis_text);
        }
        else if (m_pressed)
        {
            m_rect.content_set_color(p.press_bg);
            m_rect.border_set_color(p.press_border);
            m_text.set_color(p.press_text);
        }
        else if (m_hovered)
        {
            m_rect.content_set_color(p.hover_bg);
            m_rect.border_set_color(p.hover_border);
            m_text.set_color(p.hover_text);
        }
        else
        {
            m_rect.content_set_color(p.rest_bg);
            m_rect.border_set_color(p.rest_border);
            m_text.set_color(p.rest_text);
        }
    }

    auto button_classic_impl_t::set_style(button_style_t style) -> void
    {
        std::unique_lock lock{ m_mutex };
        m_style = style;
        apply_visual_state();
    }

    auto button_classic_impl_t::set_text(std::string display_text) -> void
    {
        std::unique_lock lock{ m_mutex };
        m_text.set_text(std::move(display_text));
        m_text.set_pos(m_rect.content_get_pos());
    }

    auto button_classic_impl_t::button_enabled(bool enabled) -> void
    {
        std::unique_lock lock{ m_mutex };
        m_button_enabled = enabled;
        if (!enabled)
        {
            m_hovered = false;
            m_pressed = false;
        }
        apply_visual_state();
    }

    auto button_classic_impl_t::button_move(pos_2D) -> void
    {
        std::unique_lock lock{ m_mutex };
        m_hovered = true;
        apply_visual_state();
        return;
    }

    auto button_classic_impl_t::button_leave() -> void
    {
        std::unique_lock lock{ m_mutex };
        m_hovered = false;
        m_pressed = false;
        apply_visual_state();
        return;
    }

    auto button_classic_impl_t::button_left_click(pos_2D) -> void
    {
        std::unique_lock lock{ m_mutex };
        m_pressed = true;
        apply_visual_state();
        return;
    }

    auto button_classic_impl_t::button_left_release(pos_2D) -> void
    {
        std::unique_lock lock{ m_mutex };
        m_pressed = false;
        apply_visual_state();
        return;
    }

    auto button_classic_impl_t::show_impl(bool base) -> void
    {
        if (!show_begin(base)) { return; }
        std::unique_lock lock{ m_mutex };
        m_rect.show();
        m_text.show();
        show_end(base);
        return;
    }

    auto button_classic_impl_t::hide_impl(bool base) -> void
    {
        if (!hide_begin(base))
        {
            return;
        }
        std::unique_lock lock{ m_mutex };
        m_text.hide();
        m_rect.hide();
        hide_end(base);
        return;
    }

    size_2D button_classic_std_impl_t::size{ std_sideways.x, std_forward.x };
    color_t button_classic_std_impl_t::content_color{ theme_surface_elevated };
    size_1D button_classic_std_impl_t::border_size{ 0x1 };
    color_t button_classic_std_impl_t::border_color{ theme_border };
    size_1D button_classic_std_impl_t::margin{ std_margin };

    button_classic_std_impl_t::button_classic_std_impl_t
    (
        engine_t* engine,
        depth_tracker_t* depth_tracker,
        depth_range_t depth_range,
        pos_2D pos,
        std::string display_text
    )
    :
        button_classic_impl_t
        {
            engine,
            depth_tracker,
            depth_range,
            pos,
            display_text,
            size,
            content_color,
            size_1D{ border_size },
            border_color
        }
    {}

    auto button_classic_std_impl_t::get_margin() const -> size_1D
    {
        return margin;
    }
}
