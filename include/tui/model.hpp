#pragma once

#include <yaml-cpp/yaml.h>

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace tui {

    /** @brief Views over Kez's existing commands and filesystem state. */
    enum class Workspace { Environments, Packages, Builds, Help, Settings };
    /** @brief Values editable in a generated configuration; nodes refer to that configuration. */
    enum class FieldKind { Value, Option, Version, Compiler, Runtime, Implementation };
    /** @brief One displayed configuration field, including its help text. */
    struct Field {
        std::string name;
        std::string description;
        YAML::Node node;
        std::string key;
        FieldKind kind = FieldKind::Value;
    };
    /** @brief The current operation's transient input; never saved or restored automatically. */
    struct Configuration {
        std::vector<std::string> roots;
        YAML::Node config;
        std::unordered_map<std::string, std::string> versions;
        std::unordered_map<std::string, std::string> providers;
        std::string package;
        std::string plan;
        std::filesystem::path prefix;
        std::size_t revision         = 1;
        std::size_t planned_revision = 0;
        bool busy                    = false;
        bool needs_generation        = true;
        int panel                    = 0;
        std::size_t cursor           = 0;
        std::size_t scroll           = 0;
    };

    /** @brief Split commands with quoted arguments and backslash escaping; never invoke a shell. */
    bool split_command(const std::string& input, std::vector<std::string>& words,
                       std::string& error);
    /** @brief Resolve documented Vim command aliases while preserving force/overwrite semantics. */
    std::string canonical_command(const std::string& name);
    /** @brief Validate an environment name as a single non-hidden path component. */
    bool valid_environment_name(const std::string& name);
    /** @brief Return sorted visible subdirectory names; missing roots return an empty list. */
    std::vector<std::string> directories(const std::filesystem::path& root);
    /** @brief Collect version, compiler, runtime, implementation, patch and option fields.
     * Implementation fields refer to the current graph's shared abstract-package selections.
     */
    std::vector<Field> fields(YAML::Node config, const std::string& package);
    /** @brief Read an optional child without creating keys or invalid YAML proxy nodes. */
    YAML::Node node_at(const YAML::Node& node, const std::string& key);
    /** @brief Preserve matching edits when regenerating a graph or changing recipe versions. */
    void preserve_values(YAML::Node generated, const YAML::Node& previous);
    /** @brief Invalidate a reviewed plan after editing the configuration. */
    void changed(Configuration& configuration);
    /** @brief Clear the current operation and invalidate results from earlier background work. */
    void reset_configuration(Configuration& configuration);
    /** @brief Return command candidates matching the current input, without side effects. */
    std::vector<std::string> completions(const std::string& input,
                                         const std::vector<std::string>& environments,
                                         const std::vector<std::string>& packages);
    /** @brief Return bounded log text; control sequences are stripped before terminal rendering. */
    std::string tail_file(const std::filesystem::path& file, std::size_t limit = 32768);
    /** @brief Strip terminal controls and invalid UTF-8; clip without splitting a terminal glyph. */
    std::string display_text(const std::string& text, std::size_t width);
    /** @brief Count terminal cells in sanitized UTF-8 text (including wide and combining characters). */
    std::size_t text_width(const std::string& text);
    /** @brief Wrap text by terminal cells, preserving complete UTF-8 characters. */
    std::vector<std::string> wrap_text(const std::string& text, std::size_t width);
    /** @brief Keep the visible end of a long input line, with a leading ellipsis when clipped. */
    std::string input_tail(const std::string& text, std::size_t width);

}  // namespace tui
