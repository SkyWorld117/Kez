#pragma once

#include <cstddef>
#include <string>
#include <tui/theme.hpp>
#include <vector>

namespace tui {
    enum class ColorDepth { None, Ansi16, Ansi256, TrueColor };
    /** @brief One sanitized text run with a trusted presentation style. */
    struct Span {
        std::string text;
        Ink ink         = Ink::Text;
        Surface surface = Surface::Canvas;
        bool bold       = false;
    };
    /** @brief A complete terminal row and the background used for its remaining cells. */
    struct Line {
        std::vector<Span> spans;
        Surface surface = Surface::Canvas;
    };
    /** @brief Cell-bounded frame with an optional input cursor (zero-based coordinates). */
    struct Frame {
        Appearance appearance;
        std::vector<Line> lines;
        int columns       = 0;
        int cursor_row    = -1;
        int cursor_column = 0;
    };
    /** @brief Shared geometry for content wrapping and pane composition. */
    struct Geometry {
        int width, padding, available, left_box, right_box, body_height;
        int help_padding_x, help_padding_y;
        bool split;
    };
    /** @brief A compact picker with its highlighted value directly over the selected field.
     * A nonempty title opens the popup. Items include a two-cell current-value marker and are
     * already filtered; selected is their local index. Choices scroll above and below the field.
     */
    struct SelectionBox {
        std::string title;
        std::vector<std::string> items;
        std::size_t selected = 0;
        int value_column     = 0;
    };
    /** @brief Workspace data separated from terminal styling and layout. */
    struct Screen {
        Appearance appearance;
        std::string workspace, target, compiler, left_title, right_title;
        std::vector<std::string> left, right;
        std::vector<Line> help_content;
        std::vector<Line> right_content;
        SelectionBox selection;
        std::size_t left_selected  = std::string::npos;
        std::size_t right_selected = std::string::npos;
        int detail_tab             = -1;
        bool focus_details         = false;
        bool help                  = false;
        bool editing               = false;
        bool confirmation          = false;
        std::size_t jobs_running   = 0;
        std::string mode, state, message, prompt, placeholder, hints;
    };
    /** @brief Compute pane widths and body height, reserving room for the command composer. */
    Geometry geometry(int rows, int columns, bool help, bool settings = false);
    /** @brief Return the popup's visible choice count, capped at eight and reduced on short screens. */
    std::size_t selection_capacity(int rows);
    /** @brief Lay out help sections in independent columns with regular-weight body text.
     * Width excludes the outer frame's padding. Border and title cells use their parent's
     * background; only each box's interior is shaded.
     */
    std::vector<Line> compose_help(int width);
    /** @brief Compose panes, command chrome and an optional selection overlay.
     * Popups preserve the underlying configuration, fit inside the terminal, and leave the
     * command input and navigation hints visible. Wide and combining glyphs remain cell-aligned.
     */
    Frame compose_screen(const Screen& screen, int rows, int columns);
    /** @brief Detect color support, honoring nonempty NO_COLOR and truecolor advertisements. */
    ColorDepth terminal_colors();
    /** @brief Serialize a frame safely to ANSI; content cannot inject styles or cursor movement.
     * Selection bars retain their fills independently of the background preference. Sixteen-color
     * terminals use a contrasting selection fill when palette reduction merges pane colors.
     */
    std::string encode_frame(const Frame& frame, ColorDepth depth, int rows = 0, int columns = 0);
}  // namespace tui
