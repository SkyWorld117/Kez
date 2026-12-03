#pragma once

#include <sys/types.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <string>

namespace tui {
    /** @brief Backend work is isolated from the terminal and its fatal-error policy. */
    enum class JobKind { Configure, Read, Plan, Install, Environment };
    /** @brief Process group and immutable inputs for work in this invocation. */
    struct Job {
        pid_t pid    = -1;
        JobKind kind = JobKind::Configure;
        std::string target;
        std::string label;
        std::filesystem::path log;
        std::filesystem::path progress;
        std::filesystem::path config;
        std::filesystem::path prefix_file;
        std::filesystem::path prefix;
        std::size_t revision = 0;
        int status           = -1;
        bool cancelled       = false;
        bool review_after    = false;
        std::chrono::steady_clock::time_point cancellation_time;
    };
    /** @brief Create private scratch storage under the system temporary directory (honoring TMPDIR).
     * Files are removed on exit, including fatal exit; forked workers cannot remove the owner's files.
     */
    std::filesystem::path create_job_directory();
    /** @brief Remove owned scratch files after all operations have stopped; safe to call repeatedly. */
    void remove_job_directory();
    /** @brief Fork a process group with stdin disconnected and both output streams captured.
     * Install jobs receive a private KEZ_TUI_PROGRESS snapshot path beside their log.
     */
    void start_job(Job& job, const std::function<void()>& operation);
    /** @brief Reap a finished child without blocking; return true only on a state change. */
    bool poll_job(Job& job);
    /** @brief Terminate the entire operation process group, including build subprocesses. */
    void stop_job(Job& job);
    /** @brief Cancel and reap a child during terminal shutdown, escalating after a bounded grace period. */
    void finish_job(Job& job);
}  // namespace tui
