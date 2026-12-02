#pragma once

#include <string>
#include <tui/presentation.hpp>
#include <vector>

namespace tui {
    /** @brief Decoded terminal input; printable characters retain their byte value. */
    enum Key {
        None      = 0,
        Escape    = 27,
        Enter     = 13,
        Tab       = 9,
        Backspace = 127,
        Up        = 256,
        Down,
        Left,
        Right,
        PageUp,
        PageDown,
        Home,
        End,
        ShiftTab,
        EndOfInput
    };
    /** @brief Enter the alternate screen and register process-owned terminal restoration. */
    void open_terminal();
    /** @brief Restore the original termios settings, cursor and screen; safe to call repeatedly. */
    void close_terminal();
    /** @brief Read one key with a bounded timeout, including CSI/SS3 arrows and Home/End keys.
     * Numeric cursor-key modifiers are accepted; standalone Escape remains available for cancellation.
     */
    int read_key(int timeout_ms = 200);
    /** @brief Return the current terminal size, including after SIGWINCH. */
    void terminal_size(int& rows, int& columns);
    /** @brief Paint the styled frame without scrolling or emitting control bytes from content. */
    void draw(const Frame& frame);
    /** @brief Return and clear a handled signal; signal handlers perform no terminal or filesystem work. */
    int take_signal();
}  // namespace tui
