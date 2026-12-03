#pragma once

#include <filesystem>
#include <string>
#include <vector>

/** @brief Check the image's CPU and minimum-kernel contract using only static code.
 * A missing contract is an error. This runs before any inflated image programs are started.
 */
void check_runtime_platform(const std::filesystem::path& system);

/** @brief Check or record an environment's immutable base/runtime selection.
 * An existing different identity requires explicit revalidation. Vendor SDKs
 * shared by environments do not acquire this binding.
 * @param profile Environment root containing the identity record.
 * @param system Private base image to compare against the record.
 * @param cxx_runtime GNU runtime root; empty checks the recorded selection.
 * @param record Write a successful binding instead of only checking it.
 * @param replace Allow replacement only after a complete successful audit.
 */
void runtime_profile_identity(const std::filesystem::path& profile,
                              const std::filesystem::path& system,
                              const std::filesystem::path& cxx_runtime, bool record,
                              bool replace = false);

/** @brief Dispatch preflight, check-profile and Fortran module checks.
 * @return -1 for an unrelated command, otherwise its exit status.
 */
int run_compatibility_cli(const std::vector<std::string>& arguments);

/** @brief Read an environment's recorded GNU runtime, or return empty for legacy installations. */
std::filesystem::path recorded_cxx_runtime(const std::filesystem::path& profile);

/** @brief Compile imports of the declared dependency modules with the actual Fortran driver.
 * Each .mod is checked separately with its directory first in the include search.
 * Temporary sources and objects are isolated from the application build directory.
 * Missing modules and compiler failures terminate with the module path and diagnostics.
 * This checks module readability, not every source-level ABI convention or compiler flag.
 */
void check_fortran_modules(const std::filesystem::path& compiler,
                           const std::vector<std::filesystem::path>& modules);
