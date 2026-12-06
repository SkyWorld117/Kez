#include <cstdlib>
#include <tui/model.hpp>
#include <tui/theme.hpp>
#include <utils/colored_io.hpp>
#include <utils/file_utils.hpp>
#include <utils/yaml_utils.hpp>

namespace tui {
    const std::vector<Theme>& themes() {
        // Palette sources and semantic adaptations are documented in docs/developer/tui-themes.md.
        static const std::vector<Theme> catalog {
            {"kez",
             "Kez Dark",
             "Kez",
             false,
             {0xe5e4df, 0x969e9a, 0xf2cc60, 0x9dbb9b, 0xd8b077, 0xe58a85, 0x414746},
             {0x17191b, 0x1c1f20, 0x212425, 0x2a2e2f, 0x51452b, 0x2c2921}},
            {"kez-light",
             "Kez Light",
             "Kez",
             true,
             {0x352f2c, 0x736b64, 0xb4232c, 0x356c3e, 0x8a600f, 0xac2030, 0xcbbcaf},
             {0xfffaf3, 0xf5eee3, 0xfffcf7, 0xede5da, 0xf7d9d3, 0xefe5dd}},
            {"github-dark",
             "GitHub Dark",
             "GitHub",
             false,
             {0xf0f6fc, 0x9198a1, 0x58a6ff, 0x3fb950, 0xd29922, 0xf85149, 0x3d444d},
             {0x0d1117, 0x010409, 0x151b23, 0x212830, 0x262c36, 0x151b23}},
            {"github-dark-dimmed",
             "GitHub Dark Dimmed",
             "GitHub",
             false,
             {0xadbac7, 0x909dab, 0x539bf5, 0x57ab5a, 0xc69026, 0xe5534b, 0x444c56},
             {0x22272e, 0x1c2128, 0x22272e, 0x2d333b, 0x373e47, 0x2d333b}},
            {"github-dark-high-contrast",
             "GitHub Dark High Contrast",
             "GitHub",
             false,
             {0xffffff, 0xbdc4cc, 0x71b7ff, 0x28d751, 0xf0b72f, 0xff6a69, 0x9ea7b3},
             {0x010409, 0x010409, 0x010409, 0x212830, 0x194fb1, 0x212830}},
            {"github-light",
             "GitHub Light",
             "GitHub",
             true,
             {0x1f2328, 0x59636e, 0x0969da, 0x1a7f37, 0x9a6700, 0xcf222e, 0xc8d1da},
             {0xffffff, 0xf6f8fa, 0xffffff, 0xeff2f5, 0xddf4ff, 0xeff2f5}},
            {"github-light-high-contrast",
             "GitHub Light High Contrast",
             "GitHub",
             true,
             {0x010409, 0x454c54, 0x0349b4, 0x055d20, 0x744500, 0xa0111f, 0x454c54},
             {0xffffff, 0xf6f8fa, 0xffffff, 0xe6eaef, 0x9cd7ff, 0xeff2f5}},
            {"catppuccin-latte",
             "Catppuccin Latte",
             "Catppuccin",
             true,
             {0x4c4f69, 0x6c6f85, 0x8839ef, 0x40a02b, 0xdf8e1d, 0xd20f39, 0xacb0be},
             {0xeff1f5, 0xe6e9ef, 0xeff1f5, 0xccd0da, 0xccd0da, 0xe6e9ef}},
            {"catppuccin-frappe",
             "Catppuccin Frappe",
             "Catppuccin",
             false,
             {0xc6d0f5, 0xa5adce, 0xca9ee6, 0xa6d189, 0xe5c890, 0xe78284, 0x626880},
             {0x303446, 0x292c3c, 0x303446, 0x414559, 0x51576d, 0x414559}},
            {"catppuccin-macchiato",
             "Catppuccin Macchiato",
             "Catppuccin",
             false,
             {0xcad3f5, 0xa5adcb, 0xc6a0f6, 0xa6da95, 0xeed49f, 0xed8796, 0x5b6078},
             {0x24273a, 0x1e2030, 0x24273a, 0x363a4f, 0x494d64, 0x363a4f}},
            {"catppuccin-mocha",
             "Catppuccin Mocha",
             "Catppuccin",
             false,
             {0xcdd6f4, 0xa6adc8, 0xcba6f7, 0xa6e3a1, 0xf9e2af, 0xf38ba8, 0x585b70},
             {0x1e1e2e, 0x181825, 0x1e1e2e, 0x313244, 0x45475a, 0x313244}},
            {"dracula",
             "Dracula",
             "Dracula",
             false,
             {0xf8f8f2, 0x939dc4, 0xbd93f9, 0x50fa7b, 0xf1fa8c, 0xff5555, 0x6272a4},
             {0x282a36, 0x21222c, 0x282a36, 0x44475a, 0x44475a, 0x343746}},
            {"tokyo-night",
             "Tokyo Night",
             "Tokyo Night",
             false,
             {0xc0caf5, 0xa9b1d6, 0x7aa2f7, 0x9ece6a, 0xe0af68, 0xf7768e, 0x414868},
             {0x1a1b26, 0x16161e, 0x1a1b26, 0x292e42, 0x283457, 0x292e42}},
            {"tokyo-night-storm",
             "Tokyo Night Storm",
             "Tokyo Night",
             false,
             {0xc0caf5, 0xa9b1d6, 0x7aa2f7, 0x9ece6a, 0xe0af68, 0xf7768e, 0x565f89},
             {0x24283b, 0x1f2335, 0x24283b, 0x292e42, 0x2e3c64, 0x292e42}},
            {"tokyo-night-moon",
             "Tokyo Night Moon",
             "Tokyo Night",
             false,
             {0xc8d3f5, 0x828bb8, 0x82aaff, 0xc3e88d, 0xffc777, 0xff757f, 0x444a73},
             {0x222436, 0x1e2030, 0x222436, 0x2f334d, 0x2d3f76, 0x2f334d}},
            {"tokyo-night-day",
             "Tokyo Night Day",
             "Tokyo Night",
             true,
             {0x2c468a, 0x6172b0, 0x2e7de9, 0x587539, 0x8c6c3e, 0xc64343, 0x8990b3},
             {0xe1e2e7, 0xd0d5e3, 0xe1e2e7, 0xc4c8da, 0xb7c1e3, 0xc4c8da}}};
        return catalog;
    }

    const Theme* find_theme(const std::string& id) {
        for (const auto& theme : themes())
            if (id == theme.id) return &theme;
        return nullptr;
    }

    Appearance load_appearance(const std::filesystem::path& path) {
        Appearance appearance;
        if (!fs_exists(path)) return appearance;
        const auto document = load_yaml_file(path);
        const auto settings = node_at(node_at(document, "settings"), "tui");
        if (!settings.IsDefined() || settings.IsNull()) return appearance;
        if (!settings.IsMap()) {
            ERROR("settings.tui must be a mapping");
            exit(EXIT_FAILURE);
        }
        const auto theme = node_at(settings, "theme");
        if (theme.IsDefined()) {
            appearance.theme = yaml_scalar(theme, "settings.tui.theme");
            if (!find_theme(appearance.theme)) {
                ERROR("Unknown TUI theme: " + appearance.theme);
                exit(EXIT_FAILURE);
            }
        }
        const auto background = node_at(settings, "background");
        if (background.IsDefined())
            appearance.background = yaml_boolean(background, "settings.tui.background");
        return appearance;
    }

    void save_appearance(const Appearance& appearance, const std::filesystem::path& path) {
        if (!find_theme(appearance.theme)) {
            ERROR("Unknown TUI theme: " + appearance.theme);
            exit(EXIT_FAILURE);
        }
        auto document = fs_exists(path) ? load_yaml_file(path) : YAML::Node(YAML::NodeType::Map);
        if (document.IsNull()) document = YAML::Node(YAML::NodeType::Map);
        const auto settings = node_at(document, "settings");
        const auto tui      = node_at(settings, "tui");
        if (!document.IsMap() ||
            (settings.IsDefined() && !settings.IsNull() && !settings.IsMap()) ||
            (tui.IsDefined() && !tui.IsNull() && !tui.IsMap())) {
            ERROR("Cannot save TUI preferences: configuration sections must be mappings");
            exit(EXIT_FAILURE);
        }
        document["settings"]["tui"]["theme"]      = appearance.theme;
        document["settings"]["tui"]["background"] = appearance.background;
        write_yaml_atomic(document, path.string());
    }
}  // namespace tui
