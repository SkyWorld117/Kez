#pragma once

#include <tui/model.hpp>

namespace tui {
    /** @brief List database releases, installed compilers/runtimes or declared implementations.
     * Releases include all version-range recipes and are deduplicated in database order.
     * Compiler choices use installation ledgers in the supplied compiler/vendor roots, including
     * compiler interfaces supplied by vendor bundles. Runtime choices require a recorded GCC
     * installation with its driver and runtime libraries. Existing scalar values are retained
     * so imported configurations with custom versions or runtime prefixes remain editable.
     * Returns no choices for ordinary values and options; does not change configuration or disk.
     */
    std::vector<std::string> selection_values(const Field& field, const std::string& package,
                                              const std::filesystem::path& compilers,
                                              const std::filesystem::path& vendors);
    /** @brief Return indices matching a case-insensitive substring, preserving choice order. */
    std::vector<std::size_t> filter_selections(const std::vector<std::string>& values,
                                               const std::string& query);
}  // namespace tui
