#pragma once

#include <filesystem>
#include <string>

/** @brief Configure and expose the selected installation's public compiler drivers.
 * Saves compiler settings for unload. Does not change vendor or CUDA variables.
 * @param gcc_runtime Invocation runtime override; empty/auto follows compiler defaults.
 */
void emit_compiler_activation(const std::filesystem::path& environment, const std::string& name,
                              const std::string& gcc_runtime = {});

/** @brief Restore compiler settings saved by the last compiler activation. */
void emit_compiler_deactivation();

/** @brief Select vendor SDK bindings independently of the loaded compiler. */
void emit_vendor_activation(const std::filesystem::path& environment);

/** @brief Restore vendor SDK settings without changing the compiler selection. */
void emit_vendor_deactivation();

/** @brief Expose native MPI drivers without changing the compiler or CUDA selection. */
void emit_mpi_activation(const std::filesystem::path& environment);

/** @brief Restore the MPI bindings saved by the last MPI activation. */
void emit_mpi_deactivation();
