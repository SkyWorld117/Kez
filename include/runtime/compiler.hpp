#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

/** @brief Installed compiler selection exposed to shells and build systems.
 * Native defaults and installed launchers apply runtime flags independently of activation.
 */
struct CompilerEnvironment {
    std::filesystem::path system;
    std::filesystem::path compiler;
    std::filesystem::path cxx_runtime;
    std::string kind = "gnu";
};

/** @brief Return CC/CXX/FC pointing at the compiler installation's public drivers.
 * CUDA selection is independent and is not changed here. This function does not
 * mutate installations; configure_native_compiler prepares their defaults.
 */
std::map<std::string, std::string> compiler_environment_values(CompilerEnvironment environment);

/** @brief Bind MPICC/MPICXX/MPIFC to the MPI installation's original drivers.
 * These bindings are independent of CC/CXX/FC. MPI retains its configured compiler.
 */
std::map<std::string, std::string> mpi_environment_values(const std::filesystem::path& prefix);

/** @brief Return vendor bindings; CUDA selects its installed NVCC launcher.
 * Other vendor packages only need their ordinary environment search paths.
 */
std::map<std::string, std::string> vendor_environment_values(const std::filesystem::path& prefix);

/** @brief Emit Bash exports and prioritize the original compiler directory on PATH. */
void emit_compiler_environment(const std::map<std::string, std::string>& values,
                               const std::filesystem::path& bin_directory);

/** @brief Dispatch native compiler configuration and shell-binding commands.
 * @return -1 for unrelated commands, otherwise the completed command status.
 */
int run_compiler_cli(const std::vector<std::string>& arguments);
