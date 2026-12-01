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

/** @brief Dispatch preflight, check-profile and create-toolchain commands.
 * Compiler wrappers support GNU, Clang (including AOCC), NVIDIA and Intel
 * drivers. Clang-family drivers use bootstrap GCC support, the private sysroot
 * and private GNU linker; their output runtime can come from a GCC dependency.
 * Native shared libraries in target-specific compiler subdirectories also
 * receive runtime search paths; foreign target libraries are excluded.
 * @return -1 for an unrelated command, otherwise its exit status.
 */
int run_compatibility_cli(const std::vector<std::string>& arguments);
