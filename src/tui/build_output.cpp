#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <sstream>
#include <tui/build_output.hpp>
#include <tui/model.hpp>

namespace tui {
    namespace {
        void append(Line& line, const std::string& text, Ink ink = Ink::Text) {
            line.spans.push_back({text, ink, Surface::Panel});
        }

        bool count(const std::string& value, std::size_t& result) {
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
            return parsed.ec == std::errc() && parsed.ptr == value.data() + value.size();
        }

        const std::array<const char*, 7> states {"queued", "running", "done",     "installed",
                                                 "failed", "blocked", "cancelled"};
        const std::array<Ink, 7> inks {Ink::Muted, Ink::Accent,  Ink::Success, Ink::Warning,
                                       Ink::Error, Ink::Warning, Ink::Warning};

        std::string repeated(const std::string& glyph, int width) {
            std::string result;
            for (int i = 0; i < width; ++i) result += glyph;
            return result;
        }
    }  // namespace

    std::vector<PackageProgress> read_build_progress(const Job& job) {
        std::ifstream input(job.progress, std::ios::binary);
        std::string header;
        if (!std::getline(input, header, '\0') || header != "kez-progress-v1") return {};
        std::vector<PackageProgress> result;
        std::string name, state, completed, total;
        while (std::getline(input, name, '\0')) {
            if (input.eof() || name.empty() || !std::getline(input, state, '\0') ||
                !std::getline(input, completed, '\0') || !std::getline(input, total, '\0') ||
                input.eof())
                return {};
            PackageProgress package;
            package.name = name;
            if (!count(completed, package.completed) || !count(total, package.total) ||
                package.completed > package.total)
                return {};
            if (state == "pending")
                package.state = PackageState::Pending;
            else if (state == "running")
                package.state = PackageState::Running;
            else if (state == "done" || state == "complete")
                package.state = PackageState::Done;
            else if (state == "skipped")
                package.state = PackageState::Skipped;
            else if (state == "failed")
                package.state = PackageState::Failed;
            else
                return {};
            if (package.state == PackageState::Pending || package.state == PackageState::Running) {
                if (job.cancelled)
                    package.state = PackageState::Cancelled;
                else if (job.status > 0)
                    package.state = package.state == PackageState::Running ? PackageState::Failed
                                                                           : PackageState::Blocked;
            }
            result.push_back(std::move(package));
        }
        return result;
    }

    std::string activity_frame(std::uint64_t tick) {
        static const std::array<const char*, 10> frames {"⠋", "⠙", "⠹", "⠸", "⠼",
                                                         "⠴", "⠦", "⠧", "⠇", "⠏"};
        return frames[tick % frames.size()];
    }

    std::vector<Line> compose_build_progress(const std::vector<PackageProgress>& packages,
                                             int width, std::uint64_t tick) {
        std::vector<Line> lines;
        if (width < 1) return lines;
        const auto done    = std::count_if(packages.begin(), packages.end(), [](const auto& p) {
            return p.state == PackageState::Done || p.state == PackageState::Skipped;
        });
        const auto running = std::count_if(packages.begin(), packages.end(), [](const auto& p) {
            return p.state == PackageState::Running;
        });
        lines.push_back({});
        append(lines.back(),
               "Packages " + std::to_string(done) + "/" + std::to_string(packages.size()) +
                   " complete · " + std::to_string(running) + " running",
               Ink::Muted);
        std::size_t longest = 1, digits = 3;
        for (const auto& p : packages) {
            longest = std::max(longest, text_width(p.name));
            digits  = std::max(
                digits, std::to_string(p.completed).size() + std::to_string(p.total).size() + 1);
        }
        const bool compact   = width < 52;
        const int name_width = std::min<int>(longest, std::clamp(width / 3, 8, 28));
        const int bar_width  = std::max(
            1, std::min(36, width - (compact ? 4 : name_width + 17) - static_cast<int>(digits)));
        for (const auto& p : packages) {
            const auto state  = static_cast<std::size_t>(p.state);
            const auto ink    = inks[state];
            const auto symbol = p.state == PackageState::Running     ? activity_frame(tick)
                                : p.state == PackageState::Done      ? "✓"
                                : p.state == PackageState::Skipped   ? "↷"
                                : p.state == PackageState::Failed    ? "✗"
                                : p.state == PackageState::Cancelled ? "■"
                                                                     : "○";
            lines.push_back({});
            auto* line = &lines.back();
            append(*line, symbol + " ", ink);
            const auto name = display_text(p.name, compact ? std::max(1, width - 14) : name_width);
            append(*line, name);
            if (compact) {
                append(*line, " · " + std::string(states[state]), ink);
                lines.push_back({});
                line = &lines.back();
                append(*line, "  ");
            } else
                append(*line,
                       std::string(std::max(0, name_width - static_cast<int>(text_width(name))) + 2,
                                   ' '));
            const int filled =
                p.total ? std::clamp<int>(static_cast<double>(p.completed) / p.total * bar_width, 0,
                                          bar_width)
                        : 0;
            append(*line, repeated("█", filled), ink);
            append(*line, repeated("░", bar_width - filled), Ink::Border);
            append(*line, "  " + std::to_string(p.completed) + "/" + std::to_string(p.total), ink);
            if (!compact) append(*line, "  " + std::string(states[state]), ink);
        }
        // Keep metadata and compact labels cell-bounded too, including tiny resized panes.
        for (auto& line : lines) {
            int remaining = width;
            for (auto& span : line.spans) {
                span.text = display_text(span.text, std::max(0, remaining));
                remaining -= text_width(span.text);
            }
        }
        return lines;
    }

    std::vector<Line> compose_build_log(const std::string& text, int width) {
        std::vector<Line> lines;
        std::istringstream input(text);
        for (std::string raw; std::getline(input, raw);) {
            const auto clean = display_text(raw, raw.size());
            auto ink         = Ink::Text;
            if (clean.compare(0, 4, "[I]:") == 0)
                ink = Ink::Accent;
            else if (clean.compare(0, 4, "[W]:") == 0)
                ink = Ink::Warning;
            else if (clean.compare(0, 4, "[E]:") == 0)
                ink = Ink::Error;
            else if (clean.compare(0, 4, "[S]:") == 0)
                ink = Ink::Success;
            else if (clean.compare(0, 4, "[D]:") == 0)
                ink = Ink::Muted;
            for (const auto& part : wrap_text(clean, std::max(1, width))) {
                lines.push_back({});
                append(lines.back(), part, ink);
            }
        }
        return lines;
    }
}  // namespace tui
