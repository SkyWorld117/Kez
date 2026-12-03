#pragma once

#include <cstdint>
#include <tui/jobs.hpp>
#include <tui/presentation.hpp>
#include <vector>

namespace tui {
    /** @brief Scheduler states, including unfinished work after cancellation or failure. */
    enum class PackageState { Pending, Running, Done, Skipped, Failed, Blocked, Cancelled };
    /** @brief Completed shell-command count for one package; not an elapsed-time estimate. */
    struct PackageProgress {
        std::string name;
        PackageState state    = PackageState::Pending;
        std::size_t completed = 0, total = 0;
    };
    /** @brief Read an atomic installer snapshot and reconcile unfinished states with job exit.
     * The version header and four fields per package are NUL-delimited. Missing, incomplete or
     * invalid snapshots return an empty list so the frontend can continue showing the job log.
     */
    std::vector<PackageProgress> read_build_progress(const Job& job);
    /** @brief Return a width-one activity glyph for a 100-ms animation tick. */
    std::string activity_frame(std::uint64_t tick);
    /** @brief Compose themed package bars, counts and explicit states, fitting the available width.
     * Narrow panes use two lines per package. Only running packages animate; completed command
     * counts determine bar fill. The first line summarizes completed and running packages.
     */
    std::vector<Line> compose_build_progress(const std::vector<PackageProgress>& packages,
                                             int width, std::uint64_t tick);
    /** @brief Wrap plain worker output and color Kez's severity prefixes using the active theme. */
    std::vector<Line> compose_build_log(const std::string& text, int width);
}  // namespace tui
