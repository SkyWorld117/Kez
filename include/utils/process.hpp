#pragma once

#include <filesystem>
#include <string>
#include <vector>

/** @brief Exit status and combined stdout/stderr from a child process. */
struct ProcessResult {
    int status;
    std::string output;
};

/** @brief Execute an argument vector without a shell and collect its output.
 * Uses the C locale. By default, clears loader environment overrides in the
 * child so inspecting a runtime cannot inherit another library selection.
 * @param arguments Executable path followed by its arguments; no shell expansion.
 * @param clean Remove inherited loader override variables in the child.
 * @param directory Optional working directory for the child process.
 * @warning Terminates through ERROR() on pipe, fork, read or wait failure.
 */
ProcessResult run_process(const std::vector<std::string>& arguments, bool clean = true,
                          const std::filesystem::path& directory = {});
