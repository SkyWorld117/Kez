#include <algorithm>
#include <array>
#include <cstdlib>
#include <sstream>
#include <tui/model.hpp>
#include <tui/presentation.hpp>
#include <utils/colored_io.hpp>

namespace tui {
    namespace {
        struct RGB {
            int r, g, b;
        };
        RGB rgb(std::uint32_t value) {
            return {static_cast<int>((value >> 16) & 255), static_cast<int>((value >> 8) & 255),
                    static_cast<int>(value & 255)};
        }

        void add(Line& line, const std::string& text, Ink ink = Ink::Text,
                 Surface surface = Surface::Canvas, bool bold = false) {
            line.spans.push_back({text, ink, surface, bold});
        }

        std::string repeat(const std::string& glyph, int count) {
            std::string result;
            for (int i = 0; i < count; ++i) result += glyph;
            return result;
        }

        std::string padded(const std::string& text, int width) {
            const auto clean = display_text(text, std::max(0, width));
            return clean +
                   std::string(std::max(0, width - static_cast<int>(text_width(clean))), ' ');
        }

        void rule(Line& line, int width, const std::string& title, bool top, bool focused,
                  Surface surface) {
            const auto label = display_text(" " + title + " ", std::max(0, width - 4));
            add(line, top ? "╭─" : "╰─", Ink::Border, surface);
            if (top) add(line, label, focused ? Ink::Accent : Ink::Muted, surface, true);
            add(line,
                repeat("─", width - 3 - (top ? static_cast<int>(text_width(label)) : 0)) +
                    (top ? "╮" : "╯"),
                Ink::Border, surface);
        }

        void panel_row(Line& line, const std::vector<std::string>& content, std::size_t row,
                       std::size_t selected, int width, bool focused, Surface surface, int tab = -1,
                       const Line* styled = nullptr) {
            const bool marked = row == selected;
            const auto fill = marked ? (focused ? Surface::Selected : Surface::Inactive) : surface;
            add(line, marked && focused ? "▎" : "│", marked && focused ? Ink::Accent : Ink::Border,
                Surface::Canvas);
            add(line, " ", Ink::Text, fill);
            const int available = width - 4;
            if (styled) {
                int remaining = available;
                for (const auto& span : styled->spans) {
                    const auto text = display_text(span.text, std::max(0, remaining));
                    add(line, text, span.ink, span.surface, span.bold);
                    remaining -= text_width(text);
                }
                add(line, std::string(std::max(0, remaining), ' '), Ink::Text, fill);
            } else if (tab >= 0 && row == 1) {
                const std::array<std::string, 4> labels {"Options", "Deps", "Plan", "YAML"};
                int used = 0;
                for (int i = 0; i < 4; ++i) {
                    const auto label =
                        display_text((i ? "  " : "") + labels[i], std::max(0, available - used));
                    add(line, label, i == tab ? Ink::Accent : Ink::Muted, fill);
                    used += text_width(label);
                }
                add(line, std::string(std::max(0, available - used), ' '), Ink::Text, fill);
            } else {
                add(line, padded(row < content.size() ? content[row] : "", available), Ink::Text,
                    fill);
            }
            add(line, " ", Ink::Text, fill);
            add(line, "│", Ink::Border, Surface::Canvas);
        }

        /** @brief Expand only overlaid rows into terminal cells, retaining continuation cells. */
        std::vector<Span> line_cells(const Line& line, int width) {
            std::vector<Span> cells(width, {" ", Ink::Text, line.surface});
            int column = 0;
            for (const auto& span : line.spans) {
                const auto clean = display_text(span.text, std::max(0, width - column));
                for (std::size_t i = 0; i < clean.size();) {
                    const auto first = static_cast<unsigned char>(clean[i]);
                    const auto bytes = first < 128 ? 1 : first < 224 ? 2 : first < 240 ? 3 : 4;
                    const auto glyph = clean.substr(i, bytes);
                    i += bytes;
                    const int size = text_width(glyph);
                    if (!size) {
                        if (column) {
                            int previous = column - 1;
                            while (previous > 0 && cells[previous].text.empty()) --previous;
                            cells[previous].text += glyph;
                        }
                        continue;
                    }
                    if (column + size > width) break;
                    cells[column] = {glyph, span.ink, span.surface, span.bold};
                    for (int j = 1; j < size; ++j)
                        cells[column + j] = {"", span.ink, span.surface, span.bold};
                    column += size;
                }
            }
            return cells;
        }

        /** @brief Replace a rectangular row segment without cutting a UTF-8 or wide glyph in half. */
        void overlay_row(Line& destination, const Line& source, int column, int width, int total) {
            auto cells             = line_cells(destination, total);
            const auto replacement = line_cells(source, width);
            if (column > 0 && cells[column].text.empty()) cells[column - 1].text = " ";
            if (column + width < total && cells[column + width].text.empty())
                cells[column + width].text = " ";
            std::copy(replacement.begin(), replacement.end(), cells.begin() + column);
            destination.spans.clear();
            for (const auto& cell : cells) {
                if (cell.text.empty()) continue;
                if (!destination.spans.empty() && destination.spans.back().ink == cell.ink &&
                    destination.spans.back().surface == cell.surface &&
                    destination.spans.back().bold == cell.bold)
                    destination.spans.back().text += cell.text;
                else
                    destination.spans.push_back(cell);
            }
        }

        void overlay_selection(Frame& frame, const Screen& screen, const Geometry& g, int rows) {
            const auto& box = screen.selection;
            if (box.title.empty()) return;
            const auto selected =
                box.items.empty() ? 0 : std::min(box.selected, box.items.size() - 1);
            const auto capacity = selection_capacity(rows);
            const int bottom    = rows - 5;
            const int anchor    = std::clamp(screen.right_selected == std::string::npos
                                                 ? 4
                                                 : 4 + static_cast<int>(screen.right_selected),
                                             3, bottom - 2);
            const auto above    = std::min(selected, static_cast<std::size_t>(anchor - 3));
            const auto below    = box.items.empty()
                                      ? 0
                                      : std::min(box.items.size() - selected - 1,
                                                 static_cast<std::size_t>(bottom - anchor - 2));
            auto before         = std::min(above, capacity / 2);
            const auto after    = std::min(below, capacity - before - 1);
            before              = std::min(above, capacity - after - 1);
            const auto start    = selected - before;
            const auto count    = before + after + 1;
            const auto title    = box.title + " · " +
                                  std::to_string(box.items.empty() ? 0 : selected + 1) + "/" +
                                  std::to_string(box.items.size());
            int width           = std::max(24, static_cast<int>(text_width(title)) + 6);
            for (const auto& item : box.items)
                width = std::max(width, static_cast<int>(text_width(item)) + 3);
            const int left = g.padding + (g.split ? g.left_box + 2 : 0);
            // Border plus the two-cell current-value marker replace the field's separator.
            const int column = std::clamp(left + box.value_column - 1, left + 1,
                                          left + g.right_box - std::min(24, g.right_box - 2) - 1);
            width            = std::min({width, 64, left + g.right_box - column - 1});
            const int top    = anchor - static_cast<int>(before) - 1;
            std::vector<Line> popup(1);
            rule(popup.back(), width, title, true, true, Surface::Panel);
            for (std::size_t row = 0; row < count; ++row) {
                const bool marked = !box.items.empty() && start + row == selected;
                const auto fill   = marked ? Surface::Selected : Surface::Panel;
                popup.push_back({});
                auto& line = popup.back();
                add(line, marked ? "▎" : "│", marked ? Ink::Accent : Ink::Border, Surface::Panel);
                add(line,
                    padded(box.items.empty() ? "No matching choices." : box.items[start + row],
                           width - 3) +
                        " ",
                    Ink::Text, fill);
                add(line, "│", Ink::Border, Surface::Panel);
            }
            popup.push_back({});
            rule(popup.back(), width, "", false, false, Surface::Panel);
            for (std::size_t row = 0; row < popup.size(); ++row)
                overlay_row(frame.lines[top + row], popup[row], column, width, g.width);
        }

        struct HelpEntry {
            std::string keys, description;
        };
        struct HelpSection {
            std::string title;
            std::vector<HelpEntry> entries;
        };

        /** @brief Keep help text word-wrapped without changing the cell-based log wrapper. */
        std::vector<std::string> help_wrap(const std::string& text, int width) {
            width = std::max(1, width);
            std::vector<std::string> lines;
            std::istringstream words(text);
            std::string line;
            for (std::string word; words >> word;) {
                if (!line.empty() &&
                    text_width(line) + 1 + text_width(word) <= static_cast<std::size_t>(width))
                    line += " " + word;
                else {
                    if (!line.empty()) lines.push_back(line);
                    auto parts = wrap_text(word, width);
                    lines.insert(lines.end(), parts.begin(), parts.end() - 1);
                    line = parts.back();
                }
            }
            if (!line.empty() || lines.empty()) lines.push_back(line);
            return lines;
        }

        std::vector<Line> help_box(const HelpSection& section, int width) {
            std::vector<Line> result(1);
            constexpr auto surface = Surface::Sidebar;
            rule(result.back(), width, section.title, true, true, Surface::Panel);
            const int inner = width - 4;
            const int keys  = std::min(24, inner / 2);
            for (const auto& entry : section.entries) {
                const auto labels = help_wrap(entry.keys, inner < 42 ? inner : keys);
                const auto descriptions =
                    help_wrap(entry.description, inner < 42 ? inner - 2 : inner - keys - 2);
                const auto height = inner < 42 ? labels.size() + descriptions.size()
                                               : std::max(labels.size(), descriptions.size());
                for (std::size_t row = 0; row < height; ++row) {
                    Line line;
                    add(line, "│", Ink::Border, Surface::Panel);
                    add(line, " ", Ink::Text, surface);
                    if (inner < 42) {
                        const bool label = row < labels.size();
                        add(line,
                            padded(label ? labels[row] : "  " + descriptions[row - labels.size()],
                                   inner),
                            label ? Ink::Accent : Ink::Text, surface);
                    } else {
                        add(line, padded(row < labels.size() ? labels[row] : "", keys), Ink::Accent,
                            surface);
                        add(line, "  ", Ink::Text, surface);
                        add(line,
                            padded(row < descriptions.size() ? descriptions[row] : "",
                                   inner - keys - 2),
                            Ink::Text, surface);
                    }
                    add(line, " ", Ink::Text, surface);
                    add(line, "│", Ink::Border, Surface::Panel);
                    result.push_back(std::move(line));
                }
            }
            result.push_back({});
            rule(result.back(), width, "", false, false, Surface::Panel);
            return result;
        }

        int indexed(RGB color) {
            const std::array<int, 6> levels {0, 95, 135, 175, 215, 255};
            int best = 0, distance = 1000000;
            for (int i = 16; i < 256; ++i) {
                const RGB candidate =
                    i < 232 ? RGB {levels[(i - 16) / 36], levels[(i - 16) / 6 % 6],
                                   levels[(i - 16) % 6]}
                            : RGB {8 + (i - 232) * 10, 8 + (i - 232) * 10, 8 + (i - 232) * 10};
                const int d = (color.r - candidate.r) * (color.r - candidate.r) +
                              (color.g - candidate.g) * (color.g - candidate.g) +
                              (color.b - candidate.b) * (color.b - candidate.b);
                if (d < distance) {
                    best     = i;
                    distance = d;
                }
            }
            return best;
        }

        int ansi16(RGB color) {
            constexpr std::array<RGB, 16> palette {{{0, 0, 0},
                                                    {128, 0, 0},
                                                    {0, 128, 0},
                                                    {128, 128, 0},
                                                    {0, 0, 128},
                                                    {128, 0, 128},
                                                    {0, 128, 128},
                                                    {192, 192, 192},
                                                    {128, 128, 128},
                                                    {255, 0, 0},
                                                    {0, 255, 0},
                                                    {255, 255, 0},
                                                    {0, 0, 255},
                                                    {255, 0, 255},
                                                    {0, 255, 255},
                                                    {255, 255, 255}}};
            int best = 0, distance = 1000000;
            for (int i = 0; i < 16; ++i) {
                const auto candidate = palette[i];
                const int d          = (color.r - candidate.r) * (color.r - candidate.r) +
                                       (color.g - candidate.g) * (color.g - candidate.g) +
                                       (color.b - candidate.b) * (color.b - candidate.b);
                if (d < distance) {
                    best     = i;
                    distance = d;
                }
            }
            return best;
        }

        std::string style(Ink ink, Surface surface, bool bold, ColorDepth depth, const Theme& theme,
                          bool background) {
            std::string result = "\033[0";
            if (bold) result += ";1";
            const bool selection = surface == Surface::Selected || surface == Surface::Inactive;
            const bool filled    = background || selection;
            if (depth == ColorDepth::None) {
                if (surface == Surface::Selected) result += ";7";
            } else {
                const auto fg = rgb(theme.inks[static_cast<int>(ink)]);
                const auto bg = rgb(theme.surfaces[static_cast<int>(surface)]);
                if (depth == ColorDepth::Ansi16) {
                    auto foreground = ansi16(fg);
                    auto fill       = ansi16(bg);
                    // Keep body text legible when a light palette is reduced to sixteen colors.
                    if (theme.light && ink == Ink::Text) foreground = 0;
                    if (surface == Surface::Selected) {
                        for (const auto neighbor :
                             {Surface::Canvas, Surface::Sidebar, Surface::Panel, Surface::Raised}) {
                            if (fill != ansi16(rgb(theme.surfaces[static_cast<int>(neighbor)])))
                                continue;
                            // Several muted theme fills map to the same ANSI color. Keep a
                            // full selection bar even when the terminal has only sixteen colors.
                            fill       = theme.light ? 0 : 7;
                            foreground = theme.light ? 15 : 0;
                            break;
                        }
                    }
                    result += ";" + std::to_string(foreground < 8 ? 30 + foreground
                                                                  : 90 + foreground - 8);
                    if (filled) {
                        result += ";" + std::to_string(fill < 8 ? 40 + fill : 100 + fill - 8);
                    }
                } else if (depth == ColorDepth::TrueColor) {
                    result += ";38;2;" + std::to_string(fg.r) + ";" + std::to_string(fg.g) + ";" +
                              std::to_string(fg.b);
                    if (filled)
                        result += ";48;2;" + std::to_string(bg.r) + ";" + std::to_string(bg.g) +
                                  ";" + std::to_string(bg.b);
                } else {
                    result += ";38;5;" + std::to_string(indexed(fg));
                    if (filled) result += ";48;5;" + std::to_string(indexed(bg));
                }
            }
            return result + "m";
        }
    }  // namespace

    Geometry geometry(int rows, int columns, bool help, bool settings) {
        Geometry g {};
        g.width     = std::max(1, columns - 1);
        g.padding   = columns >= 76 ? 2 : 1;
        g.available = std::max(4, g.width - 2 * g.padding);
        g.split     = columns >= 76 && !help;
        g.left_box  = g.split ? std::clamp(columns / 4, 22, 30) : g.available;
        if (g.split && settings) g.left_box = std::clamp(columns / 3, 32, 38);
        g.right_box      = g.split ? g.available - g.left_box - 2 : g.available;
        g.body_height    = std::max(1, rows - 10);
        g.help_padding_x = help ? 2 : 0;
        g.help_padding_y = help && g.body_height >= 3 ? 1 : 0;
        return g;
    }

    std::vector<Line> compose_help(int width) {
        static const std::vector<HelpSection> sections {
            {"Navigation",
             {{"↑/↓ or j/k", "Move / scroll."},
              {"←/→ or h/l", "Focus list / details."},
              {"Tab / Shift-Tab", "Switch panes."},
              {"gg / Home", "First item / top."},
              {"G / End", "Last item / newest."},
              {"Ctrl-d / Ctrl-u", "Half page down / up."},
              {"Ctrl-f / Ctrl-b", "Page down / up."},
              {"PgDn / PgUp", "Page down / up."},
              {"/", "Search packages."}}},
            {"Workspaces",
             {{":env [NAME]", "Inspect environments."},
              {":use NAME", "Select target; reset."},
              {":unuse / :use", "Clear target; reset."},
              {":pkg [NAME...]", "Browse / configure."},
              {":builds", "Operations and logs."},
              {":settings / :set", "Theme and background."},
              {"Space e/p/b/s", "Switch workspaces."},
              {":help / :h / ?", "Open help."}}},
            {"Configuration",
             {{"x / Enter", "Toggle / edit value."},
              {"[ / ]", "Switch detail tabs."},
              {":config NAME", "Edit package fields."},
              {":provider TYPE IMPL", "Choose a provider."},
              {":plan", "Review build commands."},
              {":yaml", "Show generated YAML."},
              {":reset", "Clear configuration."}}},
            {"Files & commands",
             {{":write / :w PATH", "Save; ! to overwrite."},
              {":read / :r PATH", "Load configuration."},
              {":edit / :e PATH", "Also load YAML."},
              {":wq[!] PATH", "Save, then quit."},
              {"Tab / Shift-Tab", "Complete commands."},
              {"↑ / ↓", "Recall command history."},
              {"Ctrl-u / Esc", "Clear / cancel input."}}},
            {"Operations",
             {{":install", "Confirm local install."},
              {"Enter / Esc", "Confirm / cancel."},
              {":stop", "Cancel selected job."},
              {":log [NAME]", "Package / job output."},
              {":env create NAME", "Create environment."},
              {":env remove NAME", "Confirm removal."}}},
            {"Lifecycle",
             {{":refresh", "Reload filesystem."},
              {":q / :quit", "Quit; cancel jobs."},
              {":qa / :qall", "Aliases; ! accepted."},
              {"Temporary input", "Only :write saves. Scratch is cleared on exit."},
              {"Cluster builds", "CLI --with-slurm."}}}};
        const bool split      = width >= 96;
        const int left_width  = split ? (width - 2) / 2 : width;
        const int right_width = width - left_width - 2;
        std::array<std::vector<Line>, 2> columns;
        for (std::size_t i = 0; i < sections.size(); ++i) {
            const auto index        = split ? i % 2 : 0;
            const auto column_width = index ? right_width : left_width;
            auto& column            = columns[index];
            if (!column.empty())
                column.push_back({{{std::string(column_width, ' '), Ink::Text, Surface::Panel}},
                                  Surface::Panel});
            const auto box = help_box(sections[i], column_width);
            column.insert(column.end(), box.begin(), box.end());
        }
        std::vector<Line> result;
        for (std::size_t row = 0; row < std::max(columns[0].size(), columns[1].size()); ++row) {
            Line line;
            line.surface = Surface::Panel;
            if (row < columns[0].size())
                line.spans = columns[0][row].spans;
            else
                add(line, std::string(left_width, ' '), Ink::Text, Surface::Panel);
            if (split) {
                add(line, "  ", Ink::Text, Surface::Panel);
                if (row < columns[1].size())
                    line.spans.insert(line.spans.end(), columns[1][row].spans.begin(),
                                      columns[1][row].spans.end());
                else
                    add(line, std::string(right_width, ' '), Ink::Text, Surface::Panel);
            }
            result.push_back(std::move(line));
        }
        return result;
    }

    std::size_t selection_capacity(int rows) { return std::clamp((rows - 8) / 2, 1, 8); }

    Frame compose_screen(const Screen& screen, int rows, int columns) {
        const auto g = geometry(rows, columns, screen.help, screen.workspace == "settings");
        Frame frame;
        frame.columns    = g.width;
        frame.appearance = screen.appearance;
        auto line        = [&]() -> Line& {
            frame.lines.push_back({});
            return frame.lines.back();
        };
        if (rows < 12 || columns < 40) {
            add(line(), " Kez · enlarge terminal to 40×12", Ink::Accent);
            add(line(), " :q exits · :help opens help", Ink::Muted);
            return frame;
        }
        auto& header            = line();
        const std::string brand = "  KEZ";
        add(header, brand, Ink::Accent, Surface::Canvas, true);
        const std::array<std::string, 4> names {"env", "pkg", "builds", "settings"};
        const std::array<std::string, 4> labels =
            columns >= 100 ? std::array<std::string, 4> {" Environments ", " Packages ", " Builds ",
                                                         " Settings "}
                           : std::array<std::string, 4> {" :env ", " :pkg ", " :builds ", " :set "};
        int tabs_width = 2;
        for (const auto& label : labels) tabs_width += text_width(label) + 1;
        add(header,
            std::string(std::max(1, g.width - static_cast<int>(text_width(brand)) - tabs_width),
                        ' '));
        for (std::size_t i = 0; i < names.size(); ++i) {
            const bool active = names[i] == screen.workspace;
            add(header, labels[i], active ? Ink::Accent : Ink::Muted,
                active ? Surface::Raised : Surface::Canvas, active);
            add(header, " ");
        }
        auto& context     = line();
        const auto target = "  Target: " + (screen.target.empty() ? "(none)" : screen.target);
        add(context, target, Ink::Text);
        add(context, "   ·   " + screen.compiler, Ink::Muted);
        const auto jobs =
            screen.jobs_running ? std::to_string(screen.jobs_running) + " running" : "idle";
        const auto used = text_width(target) + text_width("   ·   " + screen.compiler);
        add(context,
            std::string(std::max(1, g.width - static_cast<int>(used + jobs.size()) - 2), ' '));
        add(context, jobs, screen.jobs_running ? Ink::Success : Ink::Muted);
        line();

        const bool details       = screen.focus_details || screen.help;
        const bool picking       = !screen.selection.title.empty();
        const auto left_surface  = Surface::Sidebar;
        const auto right_surface = Surface::Panel;
        auto& top                = line();
        add(top, std::string(g.padding, ' '));
        if (g.split) {
            rule(top, g.left_box, screen.left_title, true, !details, Surface::Canvas);
            add(top, "  ");
        }
        rule(top, g.right_box, g.split || details ? screen.right_title : screen.left_title, true,
             (g.split ? details : true) && !picking, Surface::Canvas);
        for (int i = 0; i < g.body_height; ++i) {
            Line help_row;
            const Line* styled    = nullptr;
            const int content_row = i - g.help_padding_y;
            if (screen.help && content_row >= 0 &&
                content_row < g.body_height - 2 * g.help_padding_y &&
                static_cast<std::size_t>(content_row) < screen.help_content.size()) {
                add(help_row, std::string(g.help_padding_x, ' '), Ink::Text, Surface::Panel);
                const auto& content = screen.help_content[content_row];
                help_row.spans.insert(help_row.spans.end(), content.spans.begin(),
                                      content.spans.end());
                add(help_row, std::string(g.help_padding_x, ' '), Ink::Text, Surface::Panel);
                styled = &help_row;
            }
            if (!screen.help && (g.split || details) &&
                static_cast<std::size_t>(i) < screen.right_content.size())
                styled = &screen.right_content[i];
            auto& body = line();
            add(body, std::string(g.padding, ' '));
            if (g.split) {
                panel_row(body, screen.left, i, screen.left_selected, g.left_box, !details,
                          left_surface);
                add(body, "  ");
            }
            panel_row(body, g.split || details ? screen.right : screen.left, i,
                      g.split || details ? screen.right_selected : screen.left_selected,
                      g.right_box, (g.split ? details : true) && !picking,
                      g.split || details ? right_surface : left_surface,
                      g.split || details ? screen.detail_tab : -1, styled);
        }
        auto& bottom = line();
        add(bottom, std::string(g.padding, ' '));
        if (g.split) {
            rule(bottom, g.left_box, "", false, false, Surface::Canvas);
            add(bottom, "  ");
        }
        rule(bottom, g.right_box, "", false, false, Surface::Canvas);
        add(line(), "  " + screen.hints, Ink::Muted);
        add(line(), "  " + screen.message, screen.confirmation ? Ink::Warning : Ink::Muted);
        auto& command_rule = line();
        add(command_rule, "  " + repeat("─", g.width - 4),
            screen.confirmation ? Ink::Warning : Ink::Border);
        auto& composer   = line();
        composer.surface = Surface::Raised;
        add(composer, screen.editing || screen.confirmation ? " ▎ " : " › ",
            screen.confirmation ? Ink::Warning : Ink::Accent, Surface::Raised, true);
        const auto prompt =
            screen.editing
                ? input_tail(screen.prompt, g.width - 5)
                : display_text(screen.confirmation ? "Enter to confirm   ·   Esc to cancel"
                               : !screen.placeholder.empty() ? screen.placeholder
                                                             : "Type : for commands",
                               g.width - 5);
        add(composer, prompt, screen.editing ? Ink::Text : Ink::Muted, Surface::Raised);
        if (screen.editing) {
            frame.cursor_row    = frame.lines.size() - 1;
            frame.cursor_column = 3 + text_width(prompt);
        }
        auto& status = line();
        add(status, "  " + screen.mode, screen.confirmation ? Ink::Warning : Ink::Accent,
            Surface::Canvas, true);
        add(status, "   " + std::string(details ? "details" : "list") + "   ·   " + screen.state,
            Ink::Muted);
        overlay_selection(frame, screen, g, rows);
        return frame;
    }

    ColorDepth terminal_colors() {
        const auto no_color = std::getenv("NO_COLOR");
        if (no_color && *no_color) return ColorDepth::None;
        const std::string color = std::getenv("COLORTERM") ? std::getenv("COLORTERM") : "";
        const std::string term  = std::getenv("TERM") ? std::getenv("TERM") : "";
        if (color == "truecolor" || color == "24bit" || term.find("direct") != std::string::npos)
            return ColorDepth::TrueColor;
        if (term.find("256color") != std::string::npos) return ColorDepth::Ansi256;
        return ColorDepth::Ansi16;
    }

    std::string encode_frame(const Frame& frame, ColorDepth depth, int rows, int columns) {
        rows               = rows > 0 ? rows : frame.lines.size();
        const int width    = columns > 0 ? std::min(frame.columns, columns - 1) : frame.columns;
        std::string result = "\033[?25l\033[H";
        const auto* theme  = find_theme(frame.appearance.theme);
        if (!theme) {
            ERROR("Unknown TUI theme: " + frame.appearance.theme);
            exit(EXIT_FAILURE);
        }
        std::string previous;
        auto set_style = [&](Ink ink, Surface surface, bool bold = false) {
            const auto next = style(ink, surface, bold, depth, *theme, frame.appearance.background);
            if (next != previous) {
                result += next;
                previous = next;
            }
        };
        for (int row = 0; row < rows; ++row) {
            if (row) result += "\r\n";
            int used = 0;
            if (static_cast<std::size_t>(row) < frame.lines.size()) {
                const auto& current = frame.lines[row];
                for (const auto& span : current.spans) {
                    const auto clean = display_text(span.text, std::max(0, width - used));
                    if (clean.empty()) continue;
                    set_style(span.ink, span.surface, span.bold);
                    result += clean;
                    used += text_width(clean);
                }
                set_style(Ink::Text, current.surface);
            } else
                set_style(Ink::Text, Surface::Canvas);
            result += "\033[K";
        }
        result += "\033[0m";
        if (frame.cursor_row >= 0 && frame.cursor_row < rows) {
            result +=
                "\033[" + std::to_string(frame.cursor_row + 1) + ";" +
                std::to_string(std::clamp(frame.cursor_column, 0, std::max(0, width - 1)) + 1) +
                "H\033[?25h";
        }
        return result;
    }
}  // namespace tui
