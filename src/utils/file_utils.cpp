#include <unistd.h>
#include <yaml-cpp/yaml.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utils/colored_io.hpp>
#include <utils/file_utils.hpp>
#include <vector>

std::string read_file(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs) {
        return "";
    }
    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    return buffer.str();
}

void write_file(const std::filesystem::path& path, std::string_view content) {
    if (path.has_parent_path()) fs_create_dirs(path.parent_path());
    std::ofstream file(path);
    file << content;
    file.close();
    if (!file) {
        ERROR("Failed to write file: " + path.string());
        exit(EXIT_FAILURE);
    }
}

void write_yaml(const YAML::Node& node, const std::string& path) {
    YAML::Emitter out;
    out << node;
    if (!out.good()) {
        ERROR("Failed to serialize YAML for '" + path + "': " + out.GetLastError());
        exit(EXIT_FAILURE);
    }
    write_file(path, std::string(out.c_str(), out.size()) + '\n');
}

void write_yaml(const YAML::Node& node, const std::string& path,
                const std::string& success_message) {
    write_yaml(node, path);
    SUCCESS(success_message);
}

void write_yaml_atomic(const YAML::Node& node, const std::string& path) {
    const std::filesystem::path target(path);
    const std::filesystem::path dir = target.has_parent_path() ? target.parent_path() : ".";
    fs_create_dirs(dir);

    YAML::Emitter out;
    out << node;
    if (!out.good()) {
        ERROR("Failed to serialize YAML for '" + path + "': " + out.GetLastError());
        exit(EXIT_FAILURE);
    }
    const std::string content = std::string(out.c_str(), out.size()) + '\n';
    const std::string pattern = (dir / (".tmp_" + target.filename().string() + ".XXXXXX")).string();
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const int fd = mkstemp(temporary.data());
    if (fd == -1) {
        ERROR("Failed to create temporary file for '" + path + "': " + std::strerror(errno));
        exit(EXIT_FAILURE);
    }
    const std::filesystem::path tmp_path(temporary.data());
    const auto fail = [&](const std::string& operation, int error) {
        std::error_code cleanup_error;
        std::filesystem::remove(tmp_path, cleanup_error);
        ERROR("Failed to " + operation + " temporary file for '" + path +
              "': " + std::strerror(error));
        exit(EXIT_FAILURE);
    };

    std::size_t written = 0;
    while (written < content.size()) {
        const ssize_t count = ::write(fd, content.data() + written, content.size() - written);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            const int error = count == 0 ? EIO : errno;
            close(fd);
            fail("write", error);
        }
        written += static_cast<std::size_t>(count);
    }
    // Detect delayed write errors before publishing the replacement.
    if (fsync(fd) != 0) {
        const int error = errno;
        close(fd);
        fail("sync", error);
    }
    if (close(fd) != 0) fail("close", errno);

    std::error_code ec;
    std::filesystem::rename(tmp_path, target, ec);
    if (ec) {
        ERROR("Failed to rename temporary file to '" + path + "': " + ec.message());
        // Try to clean up the temp file.
        std::filesystem::remove(tmp_path, ec);
        exit(EXIT_FAILURE);
    }
}

void fs_create_dirs(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::create_directories(path, ec) && ec) {
        ERROR("Failed to create directory '" + path.string() + "': " + ec.message());
        exit(EXIT_FAILURE);
    }
}

void fs_remove_all(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    if (ec) {
        ERROR("Failed to remove '" + path.string() + "': " + ec.message());
        exit(EXIT_FAILURE);
    }
}
