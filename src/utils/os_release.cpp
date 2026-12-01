#include <cstdlib>
#include <fstream>
#include <system_error>
#include <utils/colored_io.hpp>
#include <utils/os_release.hpp>
#include <utils/string_utils.hpp>

namespace {

    /** @brief Report malformed OS metadata and terminate. */
    [[noreturn]] void os_release_error(const std::filesystem::path& path,
                                       const std::string& message) {
        ERROR("Invalid os-release file '" + path.string() + "': " + message);
        exit(EXIT_FAILURE);
    }

    /** @brief Decode one shell-compatible assignment value without evaluating it. */
    std::string assignment_value(std::string value, const std::filesystem::path& path) {
        char quote = '\0';
        if (!value.empty() && (value.front() == '\'' || value.front() == '"')) {
            quote = value.front();
            if (value.size() < 2 || value.back() != quote) {
                os_release_error(path, "unterminated quoted value");
            }
            value = value.substr(1, value.size() - 2);
        }

        std::string result;
        result.reserve(value.size());
        for (std::size_t index = 0; index < value.size(); ++index) {
            const char character = value[index];
            if (character == '\\' && quote != '\'') {
                if (index + 1 == value.size()) os_release_error(path, "trailing escape");
                const char next = value[index + 1];
                if (quote == '"' && next != '$' && next != '`' && next != '"' && next != '\\') {
                    result += character;
                } else {
                    result += next;
                    ++index;
                }
            } else if (character == '\'' || character == '"') {
                if (quote != '\0' && character != quote) {
                    result += character;
                } else {
                    os_release_error(path, "unexpected quote in value");
                }
            } else {
                result += character;
            }
        }
        return result;
    }

}  // namespace

std::unordered_map<std::string, std::string> read_os_release(const std::filesystem::path& root) {
    std::filesystem::path path = root / "etc/os-release";
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error) os_release_error(path, error.message());
    if (!exists) path = root / "usr/lib/os-release";
    std::ifstream input(path);
    if (!input) os_release_error(path, "cannot open file");

    std::unordered_map<std::string, std::string> result;
    std::string line;
    while (std::getline(input, line)) {
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        const auto separator = line.find('=');
        if (separator == std::string::npos) os_release_error(path, "expected a field assignment");
        const std::string key = trim(line.substr(0, separator));
        if (!is_shell_assignment(key)) os_release_error(path, "invalid field name '" + key + "'");
        result[key] = assignment_value(trim(line.substr(separator + 1)), path);
    }
    if (input.bad()) os_release_error(path, "cannot read file");
    return result;
}
