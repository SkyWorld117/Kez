#pragma once

#include <filesystem>
#include <string>
#include <vector>

/** @brief Install driver launchers once, preserving the vendor executables beside them.
 * Each compiler installation has one relative-path descriptor. Runtime overrides
 * belong to the invoking process and never rewrite this descriptor or native files.
 * Repeated calls preserve the installed default. Installed aliases retain their argv[0];
 * external symlinks use the installed driver path for SDK resource discovery.
 */
void install_compiler_wrappers(const std::string& kind, const std::filesystem::path& compiler,
                               const std::filesystem::path& system,
                               const std::filesystem::path& default_runtime,
                               const std::vector<std::filesystem::path>& libraries = {});

/** @brief Select a GNU runtime prefix without requiring it to be installed yet.
 * Accepts auto, system, gcc\@VERSION, gcc-VERSION or an absolute prefix. Paths
 * and existing GCC environment roots are normalized consistently across YAML,
 * shell activation and installed launchers.
 * @param selection Provider selector or absolute installation/environment prefix.
 * @param system Private system used by the bootstrap compiler.
 * @param compilers Configured compiler storage; empty uses the standard system sibling.
 * @param fallback Provider for auto; empty uses the private system.
 */
std::filesystem::path gcc_runtime_prefix(const std::string& selection,
                                         const std::filesystem::path& system,
                                         const std::filesystem::path& compilers = {},
                                         const std::filesystem::path& fallback  = {});

/** @brief Resolve and validate an installed GNU runtime provider.
 * The provider must contain GCC and native libstdc++/libgcc_s libraries.
 * An empty/default auto selection uses fallback. No packages are installed here.
 * @param selection Provider selector accepted by gcc_runtime_prefix().
 * @param system Private system whose architecture the provider must match.
 * @param fallback Provider for auto; empty uses the private system.
 * @param compilers Configured compiler storage; empty uses the standard system sibling.
 */
std::filesystem::path resolve_gcc_runtime(const std::string& selection,
                                          const std::filesystem::path& system,
                                          const std::filesystem::path& fallback  = {},
                                          const std::filesystem::path& compilers = {});

/** @brief Execute a public compiler launcher through the shared wrapper backend.
 * Resolves --kez-gcc-runtime, then KEZ_CXX_RUNTIME, then its installation default.
 * Queries and non-linking phases do not acquire dynamic linker flags. The real
 * executable receives its public installation path, preserving installed aliases,
 * exit status and signals.
 * @return -1 for unrelated commands; successful execution replaces this process.
 */
int run_compiler_wrapper_cli(const std::vector<std::string>& arguments);
