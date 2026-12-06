#include <wchar.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <limits>
#include <set>
#include <tui/model.hpp>
#include <tui/theme.hpp>
#include <utility>

namespace tui {
    namespace {
        constexpr std::pair<const char*, const char*> aliases[] = {
            {"quit", "q"},    {"quit!", "q!"}, {"qa", "q"},        {"qa!", "q!"}, {"qall", "q"},
            {"qall!", "q!"},  {"w", "write"},  {"w!", "write!"},   {"r", "read"}, {"e", "read"},
            {"edit", "read"}, {"h", "help"},   {"set", "settings"}};
    }

    std::string canonical_command(const std::string& name) {
        for (const auto& alias : aliases)
            if (name == alias.first) return alias.second;
        return name;
    }

    YAML::Node node_at(const YAML::Node& node, const std::string& key) {
        if (node.IsDefined() && node.IsMap()) {
            for (const auto& item : node)
                if (item.first.Scalar() == key) return item.second;
        }
        return YAML::Node(YAML::NodeType::Undefined);
    }

    bool split_command(const std::string& input, std::vector<std::string>& words,
                       std::string& error) {
        words.clear();
        error.clear();
        std::string word;
        char quote   = 0;
        bool escaped = false, started = false;
        for (char c : input) {
            if (escaped) {
                word += c;
                escaped = false;
                started = true;
            } else if (c == '\\' && quote != '\'') {
                escaped = true;
                started = true;
            } else if (quote) {
                if (c == quote)
                    quote = 0;
                else
                    word += c;
            } else if (c == '\'' || c == '"') {
                quote   = c;
                started = true;
            } else if (std::isspace(static_cast<unsigned char>(c))) {
                if (started) {
                    words.push_back(word);
                    word.clear();
                    started = false;
                }
            } else {
                word += c;
                started = true;
            }
        }
        if (quote || escaped) {
            error = "Unfinished quote or escape";
            return false;
        }
        if (started) words.push_back(word);
        if (!words.empty() && !words[0].empty() && words[0].front() == ':') words[0].erase(0, 1);
        return true;
    }

    bool valid_environment_name(const std::string& name) {
        return !name.empty() && name[0] != '.' &&
               std::all_of(name.begin(), name.end(), [](unsigned char c) {
                   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
               });
    }

    std::vector<std::string> directories(const std::filesystem::path& root) {
        std::vector<std::string> result;
        std::error_code error;
        for (std::filesystem::directory_iterator it(root, error), end; !error && it != end;
             it.increment(error)) {
            const auto name = it->path().filename().string();
            if (!name.empty() && name[0] != '.' && it->is_directory(error)) result.push_back(name);
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    namespace {
        int boolean_value(const YAML::Node& node) {
            if (!node.IsScalar()) return -1;
            std::string value = node.Scalar();
            for (auto& c : value)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (value == "on" || value == "yes" || value == "true") return 1;
            if (value == "off" || value == "no" || value == "false") return 0;
            return -1;
        }

        void preserve_option_value(YAML::Node entry, const YAML::Node& previous,
                                   const std::string& key) {
            const auto before      = previous[key];
            const YAML::Node after = entry[key];
            // A stable feature key can switch from a flag to a CMake boolean or from a
            // prefix-valued configure flag to a separate prefix option. Keep the new
            // recipe's value encoding while retaining its selected enabled state.
            if (before.IsNull() != after.IsNull()) return;
            const int old_bool = boolean_value(before), new_bool = boolean_value(after);
            if ((old_bool < 0) != (new_bool < 0)) return;
            if (old_bool >= 0 && new_bool >= 0) {
                auto value = after.Scalar();
                if (value == "ON" || value == "OFF")
                    value = old_bool ? "ON" : "OFF";
                else if (value == "on" || value == "off")
                    value = old_bool ? "on" : "off";
                else if (value == "YES" || value == "NO")
                    value = old_bool ? "YES" : "NO";
                else if (value == "yes" || value == "no")
                    value = old_bool ? "yes" : "no";
                else
                    value = old_bool ? "true" : "false";
                entry[key] = value;
            } else
                entry[key] = YAML::Clone(before);
        }

        void configuration_fields(YAML::Node configuration, const std::string& scope,
                                  std::vector<Field>& result) {
            if (!configuration.IsMap()) return;
            for (const std::string key : {"options", "environment"}) {
                YAML::Node entries = configuration[key];
                if (!entries.IsSequence()) continue;
                for (YAML::Node entry : entries) {
                    const std::string name = entry["name"].Scalar();
                    const std::string description =
                        entry["description"].IsScalar() ? entry["description"].Scalar() : "";
                    result.push_back({scope + name, description, entry,
                                      key == "options" ? "enabled_value" : "value",
                                      key == "options" ? FieldKind::Option : FieldKind::Value});
                    if (entry["disabled_value"].IsScalar())
                        result.push_back({scope + name + " (disabled)", description, entry,
                                          "disabled_value", FieldKind::Value});
                }
            }
        }

        void merge_configuration(YAML::Node generated, const YAML::Node& previous) {
            if (!generated.IsMap() || !previous.IsMap()) return;
            for (const std::string category : {"options", "environment", "patches"}) {
                YAML::Node entries   = generated[category];
                const YAML::Node old = node_at(previous, category);
                if (!entries.IsSequence() || !old.IsSequence()) continue;
                for (YAML::Node entry : entries) {
                    for (const auto& existing : old) {
                        if (entry["name"].Scalar() != existing["name"].Scalar()) continue;
                        for (const std::string key :
                             {"enabled", "enabled_value", "disabled_value", "value"}) {
                            if (entry[key].IsDefined() && existing[key].IsDefined()) {
                                if (category == "options" && key != "enabled")
                                    preserve_option_value(entry, existing, key);
                                else
                                    entry[key] = YAML::Clone(existing[key]);
                            }
                        }
                        break;
                    }
                }
            }
        }
    }  // namespace

    std::vector<Field> fields(YAML::Node config, const std::string& package) {
        std::vector<Field> result;
        if (!config.IsMap() || !config["kez"].IsMap() || !config["kez"][package].IsMap())
            return result;
        YAML::Node node = config["kez"][package];
        for (const std::string key : {"version", "compiler"}) {
            if (node[key].IsScalar())
                result.push_back(
                    {key,
                     key == "version"
                         ? "Changing versions regenerates the configuration and "
                           "preserves matching edits."
                         : "Choose the private system compiler or an installed toolchain.",
                     node, key, key == "version" ? FieldKind::Version : FieldKind::Compiler});
        }
        if (node["gcc_runtime"].IsScalar())
            result.push_back({"gcc_runtime", "Choose auto, system, or an installed GCC runtime.",
                              node, "gcc_runtime", FieldKind::Runtime});
        const auto implementations = node_at(node_at(config, "recipe"), "abstract_packages");
        if (implementations.IsMap())
            for (const auto& item : implementations)
                if (item.second.IsScalar()) {
                    const auto name = item.first.Scalar();
                    result.push_back({"implementation/" + name,
                                      "Choose an implementation for " + name +
                                          "; this regenerates the current dependency graph.",
                                      implementations, name, FieldKind::Implementation});
                }
        if (node["patches"].IsSequence()) {
            for (YAML::Node patch : node["patches"])
                result.push_back({"patch/" + patch["name"].Scalar(), "Apply this source patch",
                                  patch, "enabled", FieldKind::Value});
        }
        const YAML::Node build = node["build"];
        if (!build.IsMap()) return result;
        configuration_fields(node_at(build, "configurations"), "", result);
        if (node_at(build, "stages").IsSequence()) {
            std::size_t index = 0;
            for (const auto& stage : build["stages"]) {
                const auto target = stage["target"];
                const std::string scope =
                    target.IsScalar() ? target.Scalar() : std::to_string(index);
                configuration_fields(stage["configurations"], scope + "/", result);
                ++index;
            }
        }
        return result;
    }

    void preserve_values(YAML::Node generated, const YAML::Node& previous) {
        if (!previous.IsMap() || !node_at(previous, "kez").IsMap()) return;
        for (const auto& item : generated["kez"]) {
            const auto name      = item.first.Scalar();
            YAML::Node current   = item.second;
            const YAML::Node old = node_at(node_at(previous, "kez"), name);
            if (!old.IsMap()) continue;
            for (const std::string key : {"compiler", "gcc_runtime"})
                if (current[key].IsDefined() && old[key].IsDefined())
                    current[key] = YAML::Clone(old[key]);
            merge_configuration(current, old);
            const auto old_build = node_at(old, "build");
            YAML::Node build     = current["build"];
            if (!build.IsMap() || !old_build.IsMap()) continue;
            merge_configuration(build["configurations"], node_at(old_build, "configurations"));
            const auto old_stages = node_at(old_build, "stages");
            if (node_at(build, "stages").IsSequence() && old_stages.IsSequence()) {
                for (std::size_t i = 0; i < std::min(build["stages"].size(), old_stages.size());
                     ++i) {
                    if (YAML::Dump(build["stages"][i]["target"]) ==
                        YAML::Dump(old_stages[i]["target"]))
                        merge_configuration(build["stages"][i]["configurations"],
                                            old_stages[i]["configurations"]);
                }
            }
        }
    }

    void changed(Configuration& configuration) {
        ++configuration.revision;
        configuration.planned_revision = 0;
    }

    void reset_configuration(Configuration& configuration) {
        const auto revision    = configuration.revision + 1;
        configuration          = Configuration {};
        configuration.revision = revision;
    }

    std::vector<std::string> completions(const std::string& input,
                                         const std::vector<std::string>& environments,
                                         const std::vector<std::string>& packages) {
        std::set<std::string> candidates = {
            "env",     "pkg",     "builds",  "help",        "plan",        "yaml",
            "install", "write ",  "read ",   "config ",     "provider ",   "stop",
            "q",       "q!",      "refresh", "env create ", "env remove ", "log ",
            "reset",   "write! ", "wq ",     "wq! ",        "use",         "unuse"};
        for (const auto& alias : aliases) {
            const std::string name = alias.second;
            candidates.insert(std::string(alias.first) +
                              (name == "write" || name == "write!" || name == "read" ? " " : ""));
        }
        for (const auto& name : environments) {
            candidates.insert("env " + name);
            candidates.insert("use " + name);
        }
        for (const auto& name : packages) candidates.insert("pkg " + name);
        for (const std::string command : {"settings", "set"}) {
            candidates.insert(command);
            candidates.insert(command + " reset");
            candidates.insert(command + " theme ");
            candidates.insert(command + " background on");
            candidates.insert(command + " background off");
            for (const auto& theme : themes()) candidates.insert(command + " theme " + theme.id);
        }
        std::vector<std::string> result;
        for (const auto& candidate : candidates)
            if (candidate.rfind(input, 0) == 0) result.push_back(candidate);
        return result;
    }

    std::string tail_file(const std::filesystem::path& file, std::size_t limit) {
        std::ifstream input(file, std::ios::binary);
        if (!input) return {};
        input.seekg(0, std::ios::end);
        const auto size = input.tellg();
        if (size <= 0) return {};
        const auto count = std::min<std::size_t>(static_cast<std::size_t>(size), limit);
        input.seekg(size - static_cast<std::streamoff>(count));
        std::string result(count, '\0');
        input.read(result.data(), count);
        result.resize(static_cast<std::size_t>(input.gcount()));
        return result;
    }

    namespace {
        struct Rune {
            std::uint32_t code;
            std::size_t bytes;
        };

        Rune rune(const std::string& text, std::size_t offset) {
            const auto first = static_cast<unsigned char>(text[offset]);
            if (first < 128) return {first, 1};
            const std::size_t length = first >= 0xc2 && first <= 0xdf   ? 2
                                       : first >= 0xe0 && first <= 0xef ? 3
                                       : first >= 0xf0 && first <= 0xf4 ? 4
                                                                        : 0;
            if (!length || text.size() - offset < length) return {'?', 1};
            std::uint32_t value = first & (length == 2 ? 31 : length == 3 ? 15 : 7);
            for (std::size_t j = 1; j < length; ++j) {
                const auto next = static_cast<unsigned char>(text[offset + j]);
                if ((next & 0xc0) != 0x80) return {'?', 1};
                value = (value << 6) | (next & 63);
            }
            if (value < (length == 2   ? 128U
                         : length == 3 ? 2048U
                                       : 65536U) ||
                value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
                return {'?', 1};
            return {value, length};
        }

        std::size_t cells(std::uint32_t code) {
            const auto width = wcwidth(static_cast<wchar_t>(code));
            return width < 0 ? 1 : static_cast<std::size_t>(width);
        }
    }  // namespace

    std::string display_text(const std::string& text, std::size_t width) {
        std::string result;
        std::size_t used = 0;
        for (std::size_t i = 0; i < text.size();) {
            const auto c = static_cast<unsigned char>(text[i]);
            if (c == 27) {
                ++i;
                if (i < text.size() && text[i] == '[') {
                    ++i;
                    while (i < text.size() && !(text[i] >= '@' && text[i] <= '~')) ++i;
                    if (i < text.size()) ++i;
                } else if (i < text.size() &&
                           (text[i] == ']' || text[i] == 'P' || text[i] == '^' || text[i] == '_')) {
                    ++i;
                    while (i < text.size() && text[i] != '\a' &&
                           !(text[i] == 27 && i + 1 < text.size() && text[i + 1] == '\\'))
                        ++i;
                    if (i < text.size()) i += text[i] == '\a' ? 1 : 2;
                }
                continue;
            }
            const auto value = rune(text, i);
            i += value.bytes;
            if (value.code == '\t') {
                if (used == width) break;
                result += ' ';
                ++used;
            } else if (value.code >= 32 && value.code != 127 &&
                       !(value.code >= 128 && value.code < 160)) {
                const auto size = cells(value.code);
                if (size > width - used) break;
                used += size;
                if (value.code == '?' && c >= 128)
                    result += '?';
                else
                    result.append(text, i - value.bytes, value.bytes);
            }
        }
        return result;
    }

    std::size_t text_width(const std::string& text) {
        const auto clean   = display_text(text, std::numeric_limits<std::size_t>::max());
        std::size_t result = 0;
        for (std::size_t i = 0; i < clean.size();) {
            const auto value = rune(clean, i);
            result += cells(value.code);
            i += value.bytes;
        }
        return result;
    }

    std::vector<std::string> wrap_text(const std::string& text, std::size_t width) {
        const auto clean = display_text(text, std::numeric_limits<std::size_t>::max());
        width            = std::max<std::size_t>(1, width);
        std::vector<std::string> result;
        std::string line;
        std::size_t used = 0;
        for (std::size_t i = 0; i < clean.size();) {
            const auto value = rune(clean, i);
            const auto size  = cells(value.code);
            if (used + size > width && !line.empty()) {
                result.push_back(line);
                line.clear();
                used = 0;
            }
            if (size > width) {
                line += '?';
                ++used;
            } else {
                line.append(clean, i, value.bytes);
                used += size;
            }
            i += value.bytes;
        }
        if (!line.empty() || result.empty()) result.push_back(line);
        return result;
    }

    std::string input_tail(const std::string& text, std::size_t width) {
        const auto clean = display_text(text, std::numeric_limits<std::size_t>::max());
        auto size        = text_width(clean);
        if (size <= width) return clean;
        if (!width) return {};
        std::size_t i = 0;
        while (i < clean.size() && size > width - 1) {
            const auto value = rune(clean, i);
            size -= cells(value.code);
            i += value.bytes;
        }
        while (i < clean.size() && cells(rune(clean, i).code) == 0) i += rune(clean, i).bytes;
        return "…" + clean.substr(i);
    }

}  // namespace tui
