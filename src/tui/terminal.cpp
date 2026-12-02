#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <clocale>
#include <cstdlib>
#include <iostream>
#include <tui/model.hpp>
#include <tui/terminal.hpp>
#include <utils/colored_io.hpp>

namespace tui {
    namespace {
        termios previous {};
        pid_t owner                          = -1;
        bool active                          = false;
        volatile sig_atomic_t pending_signal = 0;
        int buffered_byte                    = None;
        const int signals[]                  = {SIGINT, SIGTERM, SIGHUP, SIGWINCH};
        struct sigaction previous_handlers[4] {};
        void emit(const std::string& text) {
            std::size_t offset = 0;
            while (offset < text.size()) {
                const auto count = write(STDOUT_FILENO, text.data() + offset, text.size() - offset);
                if (count > 0)
                    offset += static_cast<std::size_t>(count);
                else if (count < 0 && errno == EINTR)
                    continue;
                else {
                    pending_signal = SIGHUP;
                    return;
                }
            }
        }
        void signal_handler(int sig) {
            if (sig != SIGWINCH || pending_signal == 0) pending_signal = sig;
        }
        int byte(int timeout) {
            if (buffered_byte != None) {
                const int result = buffered_byte;
                buffered_byte    = None;
                return result;
            }
            pollfd fd {STDIN_FILENO, POLLIN, 0};
            const int ready = poll(&fd, 1, timeout);
            if (ready < 0 && errno == EINTR) return None;
            if (ready < 0) return EndOfInput;
            if (!ready) return None;
            unsigned char c  = 0;
            const auto count = read(STDIN_FILENO, &c, 1);
            return count == 1                    ? static_cast<int>(c)
                   : count < 0 && errno == EINTR ? None
                                                 : EndOfInput;
        }
    }  // namespace

    void close_terminal() {
        if (!active || getpid() != owner) return;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &previous);
        emit("\033[0m\033[?7h\033[?25h\033[?1049l");
        for (std::size_t i = 0; i < 4; ++i) sigaction(signals[i], &previous_handlers[i], nullptr);
        active = false;
    }

    void open_terminal() {
        if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || tcgetattr(STDIN_FILENO, &previous)) {
            ERROR("kez tui requires terminal input and output");
            exit(EXIT_FAILURE);
        }
        std::setlocale(LC_CTYPE, "");
        termios raw = previous;
        raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO | IEXTEN));
        raw.c_iflag &= static_cast<tcflag_t>(~(IXON | ICRNL));
        raw.c_cc[VMIN]  = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw)) {
            ERROR("Cannot configure terminal input");
            exit(EXIT_FAILURE);
        }
        owner  = getpid();
        active = true;
        std::atexit(close_terminal);
        struct sigaction handler {};
        handler.sa_handler = signal_handler;
        handler.sa_flags   = SA_RESTART;
        sigemptyset(&handler.sa_mask);
        for (std::size_t i = 0; i < 4; ++i) sigaction(signals[i], &handler, &previous_handlers[i]);
        emit("\033[?1049h\033[?25l\033[?7l\033[2J");
    }

    int take_signal() {
        const int result = pending_signal;
        pending_signal   = 0;
        return result;
    }

    void terminal_size(int& rows, int& columns) {
        winsize size {};
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
        rows    = size.ws_row ? size.ws_row : 24;
        columns = size.ws_col ? size.ws_col : 80;
    }

    int read_key(int timeout_ms) {
        const int key = byte(timeout_ms);
        if (key == '\n') return Enter;
        if (key == 8) return Backspace;
        if (key != Escape) return key;
        const int next = byte(25);
        if (next != '[' && next != 'O') {
            if (next > 0 && next < 256) buffered_byte = next;
            return Escape;
        }
        std::string sequence;
        for (int i = 0; i < 8; ++i) {
            const int c = byte(25);
            if (c <= 0 || c == EndOfInput) break;
            sequence += static_cast<char>(c);
            if (c >= '@' && c <= '~') break;
        }
        // CSI and SS3 cursor keys may include numeric modifier parameters.
        if (!sequence.empty() &&
            std::all_of(sequence.begin(), sequence.end() - 1,
                        [](unsigned char c) { return (c >= '0' && c <= '9') || c == ';'; })) {
            switch (sequence.back()) {
                case 'A': return Up;
                case 'B': return Down;
                case 'C': return Right;
                case 'D': return Left;
                case 'H': return Home;
                case 'F': return End;
            }
        }
        if (sequence == "Z") return ShiftTab;
        if (sequence == "5~") return PageUp;
        if (sequence == "6~") return PageDown;
        if (sequence == "1~" || sequence == "7~") return Home;
        if (sequence == "4~" || sequence == "8~") return End;
        return Escape;
    }

    void draw(const Frame& frame) {
        int rows, columns;
        terminal_size(rows, columns);
        emit(encode_frame(frame, terminal_colors(), rows, columns));
    }
}  // namespace tui
