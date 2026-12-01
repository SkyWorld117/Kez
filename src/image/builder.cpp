#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <image/builder.hpp>
#include <runtime/compatibility.hpp>
#include <runtime/elf_runtime.hpp>
#include <ui/ui_utils.hpp>
#include <utils/bash_utils.hpp>
#include <utils/colored_io.hpp>
#include <utils/file_utils.hpp>
#include <utils/yaml_utils.hpp>

namespace fs = std::filesystem;
namespace {
    [[noreturn]] void fail(const std::string& message) {
        ERROR(message);
        exit(EXIT_FAILURE);
    }

    fs::path canonical_path(const fs::path& path) {
        std::error_code error;
        const auto absolute = fs::absolute(path, error);
        if (error) fail("Cannot resolve image path: " + path.string());
        const auto result = fs::weakly_canonical(absolute, error);
        if (error) fail("Cannot resolve image path: " + path.string());
        return result;
    }

    bool within(const fs::path& path, const fs::path& root) {
        const auto relative = path.lexically_relative(root);
        return !relative.empty() && *relative.begin() != "..";
    }

    std::string scalar(const YAML::Node& node, const std::string& key) {
        if (!yaml_has(node, key)) fail("Missing image metadata: " + key);
        return yaml_scalar(node[key], key);
    }

    /** @brief Hash file bytes via the private coreutils without filename escaping. */
    std::string sha256(const fs::path& tool, const fs::path& path) {
        const auto command =
            shell_single_quote(tool.string()) + " < " + shell_single_quote(path.string());
        FILE* stream = popen(command.c_str(), "r");
        if (!stream) return {};
        char digest[65] {};
        const auto size   = fread(digest, 1, 64, stream);
        const auto status = pclose(stream);
        if (size != 64 || status != 0 ||
            std::string(digest).find_first_not_of("0123456789abcdef") != std::string::npos)
            return {};
        return digest;
    }

    fs::path temporary_file(const fs::path& output) {
        std::string name     = output.string() + ".tmp.XXXXXX";
        const int descriptor = mkstemp(name.data());
        if (descriptor < 0) fail("Cannot create image temporary file: " + output.string());
        close(descriptor);
        return name;
    }

    void cleanup(const fs::path& image, const fs::path& checksum) {
        std::error_code ignored;
        fs::remove(image, ignored);
        fs::remove(checksum, ignored);
    }

    /** @brief Shared extraction header; relocation uses only tools inside the archive. */
    constexpr char header[] = R"IMAGE(#!/bin/sh
set -eu
PATH=/usr/bin:/bin
export PATH
if [ "$#" -ne 1 ]; then printf 'Usage: %s <empty-system-prefix>\n' "$0" >&2; exit 2; fi
destination=$1
if [ -e "$destination" ] && [ -n "$(ls -A "$destination")" ]; then
  printf '%s\n' 'Destination must be empty' >&2; exit 1
fi
mkdir -p "$destination"
line=$(awk '/^__KEZ_SYSTEM_ARCHIVE__$/ { print NR + 1; exit }' "$0")
tail -n +"$line" "$0" | tar -xz -C "$destination"
exec /bin/sh "$destination/relocate.sh"
__KEZ_SYSTEM_ARCHIVE__
)IMAGE";
}  // namespace

void build_system_image(const fs::path& output) {
    const fs::path requested_home = get_env_var("KEZ_HOME");
    if (requested_home.empty()) fail("KEZ_HOME must point to a Kez checkout");
    const auto home               = canonical_path(requested_home);
    const fs::path requested_work = get_env_var("KEZ_WORKDIR");
    if (!requested_work.is_absolute() || canonical_path(requested_work) == "/")
        fail("KEZ_WORKDIR must be an absolute work-directory path");
    const auto work = canonical_path(requested_work);
    if (!fs_regular_file(home / "manifest.yaml") || !fs_regular_file(home / "Makefile"))
        fail("KEZ_HOME must point to a Kez checkout; source setup-env.sh first");
    if (!fs_regular_file(work / "config.yaml"))
        fail("Missing work-directory config.yaml; source setup-env.sh first");
    const auto manifest = cached_yaml_load(home / "manifest.yaml");
    if (!yaml_has(manifest, "paths") || fs::path(scalar(manifest["paths"], "system")).is_absolute())
        fail("manifest.yaml paths.system must be relative to KEZ_WORKDIR");
    const auto system = canonical_path(configured_work_path("system"));
    if (system == work || !within(system, work))
        fail("The system directory must be inside KEZ_WORKDIR");
    const auto exported_system = get_env_var_noerr("KEZ_SYSTEM");
    if (!exported_system.empty() && canonical_path(exported_system) != system)
        fail(
            "KEZ_SYSTEM does not match the configured system directory; source setup-env.sh again");

    for (const char* name : {"state.yaml", "share/kez/relocation.json",
                             "share/kez/compatibility.json", "share/kez/compatibility.conf"})
        if (!fs_regular_file(system / name))
            fail("System bootstrap is incomplete; run kez init first");
    for (const char* name :
         {"gcc", "g++", "make", "tar", "gzip", "sha256sum", "patchelf", "python3", "kez_runtime"})
        if (!fs_regular_file(system / "bin" / name) ||
            access((system / "bin" / name).c_str(), X_OK) != 0)
            fail("Missing system tool " + std::string(name) + "; run kez init first");
    const auto state = cached_yaml_load(system / "state.yaml");
    for (const char* name : {"glibc", "gcc", "binutils"}) {
        if (!yaml_has(state, "state") || !yaml_has(state["state"], name))
            fail("Missing bootstrap state for " + std::string(name) + "; run kez init first");
        if (scalar(state["state"], name) == "distro")
            fail("Portable images require kez init without --use-distro-compiler");
    }
    const auto metadata = cached_yaml_load(system / "share/kez/relocation.json");
    const auto contract = cached_yaml_load(system / "share/kez/compatibility.json");
    if (scalar(metadata, "prefix") != system.string() ||
        scalar(metadata, "image_id") != scalar(contract, "image_id"))
        fail("System relocation metadata does not match this installation; run kez init first");
    const auto hash_tool  = system / "bin/sha256sum";
    const auto state_hash = sha256(hash_tool, system / "state.yaml");
    if (state_hash.empty() || state_hash != scalar(contract, "packages_sha256"))
        fail("Bootstrap state changed after image preparation; run kez init first");

    if (output.empty()) fail("Image output path is empty");
    std::error_code error;
    if (fs::is_symlink(output, error)) fail("Image output must not be a symlink");
    const auto image = canonical_path(output);
    if (within(image, system)) fail("Image output must be outside the system directory");
    const fs::path checksum = image.string() + ".sha256";
    for (const auto& path : {image, checksum})
        if (fs_exists(path) && !fs_regular_file(path))
            fail("Image output is not a regular file: " + path.string());
    check_runtime_platform(system);
    RuntimeOptions options;
    options.prefix = options.system = system;
    options.allowed_roots           = {system};
    options.external_libraries.clear();
    const auto audit = audit_runtime(options);
    if (!audit.violations.empty()) {
        for (const auto& message : audit.violations) ERROR(message);
        exit(EXIT_FAILURE);
    }

    fs_create_dirs(image.parent_path());
    const auto temporary = temporary_file(image);
    // Allocate both files together so allocation failure cannot leave the old image changed.
    std::string checksum_name = checksum.string() + ".tmp.XXXXXX";
    const int descriptor      = mkstemp(checksum_name.data());
    if (descriptor < 0) {
        cleanup(temporary, {});
        fail("Cannot create image checksum temporary file");
    }
    close(descriptor);
    const fs::path temporary_checksum = checksum_name;
    std::ofstream script(temporary, std::ios::binary);
    script << header;
    script.close();
    if (!script) {
        cleanup(temporary, temporary_checksum);
        fail("Cannot write image extraction header");
    }
    INFO("Packing system image from " + system.string());
    std::string command =
        "TAR_OPTIONS= PATH=" + shell_single_quote((system / "bin").string() + ":/usr/bin:/bin") +
        " " + shell_single_quote((system / "bin/tar").string()) +
        " --sort=name --use-compress-program='gzip -1' -cf -";
    for (const char* pattern :
         {"logs", ".tmp", ".seed", ".bootstrap", ".git", "__pycache__", "*ld.so.cache",
          "*.kez-runtime", "*.kez-relocating", "*.kez-runtime.lock"})
        command += " --exclude=" + shell_single_quote(pattern);
    command += " -C " + shell_single_quote(system.string()) + " . >> " +
               shell_single_quote(temporary.string());
    if (std::system(command.c_str()) != 0) {
        cleanup(temporary, temporary_checksum);
        fail("System image archive creation failed");
    }
    const auto digest = sha256(hash_tool, temporary);
    std::ofstream manifest_output(temporary_checksum);
    const auto filename = image.filename().string();
    // GNU checksum manifests escape backslashes and newlines in filenames.
    const bool escaped = filename.find_first_of("\\\n") != std::string::npos;
    if (escaped) manifest_output << '\\';
    manifest_output << digest << "  ";
    for (const char character : filename) {
        if (character == '\\')
            manifest_output << "\\\\";
        else if (character == '\n')
            manifest_output << "\\n";
        else
            manifest_output << character;
    }
    manifest_output << '\n';
    manifest_output.close();
    if (digest.empty() || !manifest_output || chmod(temporary.c_str(), 0755) != 0 ||
        chmod(temporary_checksum.c_str(), 0644) != 0) {
        cleanup(temporary, temporary_checksum);
        fail("Cannot finalize image checksum or permissions");
    }
    fs::rename(temporary, image, error);
    if (!error) fs::rename(temporary_checksum, checksum, error);
    if (error) {
        cleanup(temporary, temporary_checksum);
        fail("Cannot publish system image: " + error.message());
    }
    SUCCESS("System image: " + image.string());
    SUCCESS("SHA-256 checksum: " + checksum.string());
}
