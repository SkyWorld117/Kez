#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>

/**
 * @brief Read Linux distribution metadata without executing shell code.
 *
 * Reads @c etc/os-release below @p root, falling back to @c usr/lib/os-release
 * only when the former is absent. Values support shell-style quoting and escaping;
 * variable expansion and command substitution are never performed. Later duplicate
 * assignments replace earlier ones. The two files are never combined.
 *
 * @param root Filesystem root containing the distribution metadata; defaults to the host.
 * @return Field names mapped to their unquoted values, such as @c ID, @c ID_LIKE,
 *         and @c VERSION_ID. Optional fields may be absent.
 * @warning Terminates with EXIT_FAILURE if no file is readable or its assignments
 *          are malformed.
 */
std::unordered_map<std::string, std::string> read_os_release(
    const std::filesystem::path& root = "/");
