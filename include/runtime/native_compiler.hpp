#pragma once

#include <filesystem>
#include <string>
#include <vector>

/** @brief Return the original C, C++ and Fortran driver names for a compiler family.
 * Unknown compiler families terminate through ERROR().
 * @param kind gnu, clang, intel or nvhpc.
 * @param include_aliases Include alternate drivers and NVHPC's NVCC dispatcher.
 */
std::vector<std::string> native_compiler_drivers(const std::string& kind,
                                                 bool include_aliases = false);

/** @brief Configure fixed private-system defaults and install compiler driver launchers.
 * GNU uses installed specs; LLVM/AOCC and Intel use automatically loaded
 * configuration files; NVIDIA HPC uses siterc. Every available language is
 * configured. Existing vendor settings are preserved outside a marked Kez block.
 * GNU support files come from bootstrap GCC, while cxx_runtime selects the GNU
 * shared library version. The common sysroot lives inside the relocatable system.
 * Writes are atomic and idempotent. Original executables are preserved beside
 * their public launchers; invocation-local GNU runtime choices use those launchers.
 * NVIDIA HPC omits dynamic defaults for fully static and partial links.
 * Its -static-nvidia mode retains them because system libraries remain shared.
 * @param kind gnu, clang, intel or nvhpc.
 * @param compiler Installation prefix containing bin/.
 * @param system Private base with bootstrap GCC and glibc.
 * @param cxx_runtime Initial GNU runtime default, empty for the private base.
 * Existing installation defaults remain unchanged on subsequent calls.
 */
void configure_native_compiler(const std::string& kind, const std::filesystem::path& compiler,
                               const std::filesystem::path& system,
                               const std::filesystem::path& cxx_runtime = {});

/** @brief Add private runtime link defaults to an installed Kez GNU compiler's specs.
 * Native dynamic links receive transitive RPATHs and NODEFLIB. Explicit library
 * search directories receive RPATHs during building. Installation finalization
 * removes scratch and stub paths. Private headers/startup objects remain under
 * the existing GCC specs policy. Static and compiler-only operations are preserved.
 * @param compiler GNU installation containing bin/gcc and installed specs.
 * @param system Private base used by this compiler.
 */
void configure_native_gnu(const std::filesystem::path& compiler,
                          const std::filesystem::path& system);

/** @brief Configure the original NVCC executable to use Kez's private GNU runtime.
 * Updates the toolkit's existing nvcc.profile and bootstrap GCC's native defaults.
 * KEZ_CXX_RUNTIME selects GNU shared libraries through an ordinary -L argument,
 * so CMake's separately invoked host linker inherits the same runtime selection.
 *
 * Writes are locked, atomic and idempotent. Vendor profile content is preserved.
 * The profile locates the private system relative to its own directory. Image
 * relocation handles the GNU specs' ordinary installation paths.
 * @param toolkit Kez-owned CUDA installation containing bin/nvcc.profile.
 * @param system Private system containing bootstrap GCC and its support files.
 * @warning Alternative hosts must be CUDA-compatible Kez compilers. Disabling
 * the required native profile is unsupported.
 */
void configure_native_cuda(const std::filesystem::path& toolkit,
                           const std::filesystem::path& system);
