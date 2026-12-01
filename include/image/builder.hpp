#pragma once

#include <filesystem>

/**
 * @brief Validate and pack the configured private system into a self-extracting image.
 *
 * Resolves paths through the manifest, checks completed bootstrap state and
 * relocation metadata, reuses the runtime platform/closure checks, then appends
 * a gzip tar archive using the private tools. Bootstrap scratch and transient
 * runtime files are excluded. Writes @p output and an adjacent SHA-256 manifest
 * using temporary files; a failed pack leaves existing outputs intact.
 *
 * @param output Image filename, relative to the current directory or absolute.
 * @warning Terminates through ERROR() on invalid input, filesystem or tool failure.
 */
void build_system_image(const std::filesystem::path& output);
