export module lgo.GUI.object.std;

import lgo.math.vec;
import lgo.GUI.misc;

export namespace lgo
{
    inline constexpr size_1D std_margin{ 0x8 };
    inline constexpr size_1D std_forward{ 0x20 };
    inline constexpr size_1D std_sideways{ 0x60 };
    inline constexpr size_1D std_font_size{ 0x10 };
    inline constexpr size_1D std_line_size{ 0x2 };

    inline constexpr color_t std_black{ 0.0f, 0.0f, 0.0f };
    inline constexpr color_t std_dark_gray{ color_from_srgb(72, 79, 88) };
    inline constexpr color_t std_light_gray{ color_from_srgb(158, 167, 179) };
    inline constexpr color_t std_white{ color_from_srgb(240, 246, 252) };
    inline constexpr color_t std_red{ color_from_srgb(248, 81, 73) };
    inline constexpr color_t std_red_light{ color_from_srgb(255, 123, 114) };
    inline constexpr color_t std_brown_light{ color_from_srgb(210, 153, 34) };
    inline constexpr color_t std_yellow{ color_from_srgb(227, 179, 65) };
    inline constexpr color_t std_green{ color_from_srgb(63, 185, 80) };
    inline constexpr color_t std_green_light{ color_from_srgb(86, 211, 100) };
    inline constexpr color_t std_blue{ color_from_srgb(47, 129, 247) };
    inline constexpr color_t std_blue_light{ color_from_srgb(88, 166, 255) };

    // Modern GitHub/Linear-inspired slate dark theme palette.
    inline constexpr color_t theme_bg{ color_from_srgb(13, 17, 23) };               // #0D1117
    inline constexpr color_t theme_surface{ color_from_srgb(22, 27, 34) };          // #161B22
    inline constexpr color_t theme_surface_elevated{ color_from_srgb(33, 38, 45) }; // #21262D
    inline constexpr color_t theme_surface_hover{ color_from_srgb(48, 54, 61) };    // #30363D
    inline constexpr color_t theme_border{ color_from_srgb(48, 54, 61) };           // #30363D
    inline constexpr color_t theme_border_focus{ color_from_srgb(88, 166, 255) };   // #58A6FF
    inline constexpr color_t theme_text{ color_from_srgb(230, 237, 243) };          // #E6EDF3
    inline constexpr color_t theme_text_muted{ color_from_srgb(139, 148, 158) };    // #8B949E
    inline constexpr color_t theme_accent{ color_from_srgb(47, 129, 247) };         // #2F81F7
    inline constexpr color_t theme_accent_hover{ color_from_srgb(88, 166, 255) };   // #58A6FF
    inline constexpr color_t theme_primary_bg{ color_from_srgb(31, 111, 235) };     // #1F6FEB
    inline constexpr color_t theme_primary_hover{ color_from_srgb(56, 139, 253) };  // #388BFD
    inline constexpr color_t theme_primary_active{ color_from_srgb(17, 88, 199) };  // #1158C7
    inline constexpr color_t theme_success{ color_from_srgb(63, 185, 80) };         // #3FB950
    inline constexpr color_t theme_warning{ color_from_srgb(210, 153, 34) };        // #D29922
    inline constexpr color_t theme_danger{ color_from_srgb(248, 81, 73) };          // #F85149
    inline constexpr color_t theme_danger_bg{ color_from_srgb(73, 25, 29) };        // #49191D
    inline constexpr color_t theme_danger_hover{ color_from_srgb(218, 54, 51) };    // #DA3633
    inline constexpr color_t theme_track{ color_from_srgb(28, 33, 40) };            // #1C2128
    inline constexpr color_t theme_row_stripe{ color_from_srgb(17, 22, 29) };       // #11161D
}
