#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace tui {
    /** @brief Semantic foreground and background roles shared by every bundled theme. */
    enum class Ink { Text, Muted, Accent, Success, Warning, Error, Border };
    enum class Surface { Canvas, Sidebar, Panel, Raised, Selected, Inactive };

    /** @brief Bundled theme metadata and RGB colors in Ink/Surface enumeration order. */
    struct Theme {
        const char* id;
        const char* name;
        const char* family;
        bool light;
        std::array<std::uint32_t, 7> inks;
        std::array<std::uint32_t, 6> surfaces;
    };

    /** @brief Display preferences, defaulting to Kez Dark with backgrounds enabled.
     * The background toggle controls pane and chrome fills; selection bars remain shaded.
     * Preferences are independent of installation inputs and workspace state.
     */
    struct Appearance {
        std::string theme = "kez";
        bool background   = true;
    };

    /** @brief Return the stable, offline catalog of bundled theme variants. */
    const std::vector<Theme>& themes();
    /** @brief Find a theme by its stable configuration ID; return nullptr for an unknown ID. */
    const Theme* find_theme(const std::string& id);
    /** @brief Read settings.tui from Kez's configuration, using defaults when absent.
     * Invalid appearance settings terminate with a diagnostic, like other configuration errors.
     */
    Appearance load_appearance(const std::filesystem::path& path);
    /** @brief Atomically save appearance preferences while preserving unrelated configuration.
     * The latest file is reread before writing, so edits made through the CLI are preserved.
     */
    void save_appearance(const Appearance& appearance, const std::filesystem::path& path);
}  // namespace tui
