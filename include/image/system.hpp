#pragma once

#include <filesystem>
#include <string>
#include <vector>

/** @brief SHA-256 of a file using the selected system's coreutils.
 * Returns an empty string if hashing fails. The tool's interpreter must already
 * be usable; relocation calls this only after fixing ELF interpreters.
 */
std::string image_file_sha256(const std::filesystem::path& system,
                              const std::filesystem::path& file);

/** @brief Normalize and register a system for relocation without Python.
 * Records text templates, fixed-capacity ELF/archive strings, hardlinks,
 * platform requirements and runtime identities. Repeated preparation retains
 * existing slots and identities for objects without build IDs.
 * @param prefix Canonical installed system directory.
 * @param build_prefix Reserved path used when building the system.
 * @param runtime_tool Static helper to install in the image.
 * @param minimum_kernel Numeric major.minor[.patch] Linux requirement.
 * @param cpu_baseline Native CPU baseline; empty selects the generic baseline.
 * @warning Terminates through ERROR() on invalid input or failed I/O/audits.
 */
void prepare_system_image(const std::filesystem::path& prefix, const std::string& build_prefix,
                          const std::filesystem::path& runtime_tool,
                          const std::string& minimum_kernel = "4.18",
                          const std::string& cpu_baseline   = "");

/** @brief Relocate an extracted system before starting its dynamic programs.
 * Checks the platform and every recorded binary slot before patching, preserves
 * modes and hardlinks, fixes ELF interpreters, rebuilds the cache and audits
 * the resulting closure. Keeps the prefix-independent compatibility identity.
 * @warning Terminates through ERROR() on incompatible metadata or failures.
 */
void relocate_system_image(const std::filesystem::path& prefix);

/** @brief Dispatch image-prepare and image-relocate in the static runtime helper.
 * @return -1 for unrelated commands; otherwise the completed command's status.
 */
int run_image_runtime_cli(const std::vector<std::string>& arguments);
