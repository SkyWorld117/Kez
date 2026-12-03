#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

/** @brief ELF metadata needed to select and verify a Linux dynamic runtime. */
struct RuntimeElfInfo {
    bool elf               = false;  ///< False for scripts, archives and ordinary data.
    bool dynamic           = false;  ///< A PT_DYNAMIC segment is present.
    unsigned int elf_class = 0;      ///< ELFCLASS32 or ELFCLASS64.
    unsigned int machine   = 0;      ///< ELF e_machine architecture.
    unsigned int type      = 0;      ///< ELF e_type.
    bool no_default_lib    = false;  ///< DF_1_NODEFLIB is set.
    std::string interpreter;         ///< Kernel PT_INTERP path, empty for DSOs/static files.
    std::string rpath;               ///< DT_RPATH, or DT_RUNPATH if RPATH is absent.
    std::string soname;              ///< DT_SONAME, if provided.
    std::string build_id;            ///< GNU build ID, unchanged by path relocation.
    std::string minimum_kernel;      ///< Linux NT_GNU_ABI_TAG requirement, if present.
    unsigned int isa_needed = 0;     ///< GNU x86 ISA_1_NEEDED mask, excluding dispatched ISA usage.
    std::vector<std::string> needed;  ///< Ordered DT_NEEDED sonames.
};

/** @brief Paths sharing one regular-file inode, plus their ELF metadata. */
struct RuntimeFileGroup {
    std::vector<std::filesystem::path> paths;
    RuntimeElfInfo info;
};

/** @brief Inputs to runtime patching and dependency-closure verification.
 *
 * The prefix is Kez-owned; external directories are searched but never mutated.
 * All glibc components must resolve under system, even inside a declared host
 * dependency closure. Foreign in-process objects fail unless explicitly skipped.
 * Vendor mode preserves standalone tools and their private assets; exported
 * library directories, their owned file-symlink targets and resolved closures
 * retain ABI checks. Every audited native export requires a complete dependency
 * closure; optional features must be selected through package recipes.
 */
struct RuntimeOptions {
    std::filesystem::path prefix;
    std::filesystem::path system;
    std::filesystem::path
        cxx_runtime;  ///< GNU runtime to pin; empty preserves the existing ELF selection.
    std::filesystem::path profile_root;  ///< Environment identity, absent for shared vendor SDKs.
    /** @brief Owned source-built dependencies to copy into a vendor's public lib directory.
     * Copies receive SDK-local RUNPATHs; original packages are never modified.
     * This keeps shared SDK plugins independent of an application's lifetime.
     */
    std::vector<std::filesystem::path> vendor_libraries;
    std::vector<std::filesystem::path> allowed_roots;
    std::vector<std::filesystem::path> library_directories;
    std::vector<std::filesystem::path> external_directories;
    std::vector<std::filesystem::path>
        import_roots;  ///< Vendor ABI boundaries, within owned roots.
    std::vector<std::string> external_libraries = {"libcuda.so.1", "libnvidia-ml.so.1"};
    bool skip_foreign = false;  ///< Explicit cross-target opt-out, reported in results.
    bool vendor = false;  ///< Preserve tools; check libraries in lib/lib64 and declared lib dirs.
};

/** @brief Counts and diagnostics from an ELF closure audit. */
struct RuntimeAudit {
    std::size_t elf_files     = 0;
    std::size_t checked_files = 0;  ///< ELF roots checked under the Kez runtime.
    std::vector<std::string> violations;
    std::vector<std::string> foreign_files;
    std::vector<std::string> preserved_files;  ///< Vendor tools/assets kept byte-for-byte.
};

/** @brief Read checked ELF32/ELF64 little-endian headers without executing the file.
 * @param path Object to inspect.
 * @param header_only Read only architecture and object type, skipping dynamic tables and notes.
 * @warning Malformed metadata requested by this mode terminates through ERROR().
 */
RuntimeElfInfo read_runtime_elf(const std::filesystem::path& path, bool header_only = false);

/** @brief Scan regular files and preserve hardlink groups, excluding build scratch.
 * Directory symlinks are not followed. The result is deterministic.
 */
std::vector<RuntimeFileGroup> scan_runtime_files(const std::filesystem::path& prefix);

/** @brief Return the native private glibc loader; fail if it is missing. */
std::filesystem::path runtime_loader(const std::filesystem::path& system);

/** @brief Canonicalize and validate roots and private search directories. */
RuntimeOptions prepare_runtime_options(RuntimeOptions options);

/** @brief Atomically patch native dynamic ELF objects and known script interpreters.
 * Kez-built objects use relative, transitive RPATHs and DF_1_NODEFLIB. Exported
 * vendor libraries use SDK-local RUNPATHs with ordinary fallback, so they can
 * also load in host tools. Static executables and
 * device code are preserved. Vendor mode also preserves tool executables and
 * private tool assets outside exported library directories. Read-only modes
 * and hardlinked aliases survive. The system's ldd script selects the same
 * native private loader used for ELF normalization.
 * @param options Kez-owned prefix, private system and declared dependency roots.
 * @param interpreters_only Patch only PT_INTERP (bootstrap/image relocation).
 * @return Number of patched ELF objects.
 */
std::size_t normalize_runtime(const RuntimeOptions& options, bool interpreters_only = false);

/** @brief Resolve each dynamic closure with the private loader, without running main.
 * Inherited LD_LIBRARY_PATH/LD_PRELOAD/LD_AUDIT are removed in child processes.
 * External sonames and vendor import roots permit only their own transitive
 * host dependency closure. Every glibc component must remain private.
 * Distinct host OpenMP runtime objects in the same closure are rejected; several
 * sonames resolving to the same runtime object are accepted.
 */
RuntimeAudit audit_runtime(const RuntimeOptions& options);

/** @brief Add RPATH directories to a single build/install ELF file atomically.
 * This narrow operation retains build paths; final normalization removes them.
 */
void add_runtime_rpath(const std::filesystem::path& object, const std::filesystem::path& system,
                       const std::vector<std::string>& directories, bool prepend);

/** @brief Remove installed libtool archives, honoring KEZ_KEEP_LIBTOOL_ARCHIVES.
 * Active .tmp/.seed/.bootstrap directories are never traversed.
 */
std::size_t drop_runtime_libtool_archives(const std::filesystem::path& prefix);

/** @brief Write and refresh a private loader cache, retaining host hardware lookup. */
void configure_runtime_cache(const std::filesystem::path& system);

/** @brief Expand a named site import to its allowed ELF sonames.
 * Unknown names terminate, rather than silently broadening the host boundary.
 */
std::vector<std::string> runtime_external_libraries(const std::string& name);

/** @brief Standalone command dispatch used by the statically linked kez_runtime tool.
 * Supports normalize/audit/finalize, interpreters, add-rpath, drop-libtool, cache,
 * scan and inspect. JSON output is available to the image-packaging bridge.
 */
int run_runtime_cli(const std::vector<std::string>& arguments);
