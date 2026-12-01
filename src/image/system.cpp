/** @file system.cpp
 * @brief Shared system preparation and relocation, usable from a static helper.
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <image/system.hpp>
#include <limits>
#include <map>
#include <regex>
#include <runtime/compatibility.hpp>
#include <runtime/elf_runtime.hpp>
#include <set>
#include <utils/colored_io.hpp>
#include <utils/process.hpp>

namespace fs = std::filesystem;
namespace {
    constexpr char token[]         = "@KEZ_SYSTEM@";
    constexpr char metadata_name[] = "share/kez/relocation.json";
    constexpr char contract_name[] = "share/kez/compatibility.json";

    [[noreturn]] void fail(const std::string& message) {
        ERROR(message);
        exit(EXIT_FAILURE);
    }

    fs::path image_path(const fs::path& path) {
        std::error_code error;
        const auto result = fs::canonical(path, error);
        if (error) fail("Cannot resolve image path " + path.string() + ": " + error.message());
        return result;
    }

    std::string read(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) fail("Cannot read image file: " + path.string());
        std::string contents((std::istreambuf_iterator<char>(input)), {});
        if (input.bad()) fail("Cannot read image file: " + path.string());
        return contents;
    }

    void atomic_write(const fs::path& path, const std::string& contents) {
        std::string name     = path.string() + ".kez-relocating.XXXXXX";
        const int descriptor = mkstemp(name.data());
        if (descriptor < 0) fail("Cannot create image file: " + path.string());
        struct stat status {};
        const mode_t mode    = stat(path.c_str(), &status) == 0 ? status.st_mode & 07777 : 0644;
        std::size_t position = 0;
        while (position < contents.size()) {
            const auto count =
                write(descriptor, contents.data() + position, contents.size() - position);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) fail("Cannot write image file: " + path.string());
            position += static_cast<std::size_t>(count);
        }
        if (fchmod(descriptor, mode) != 0 || close(descriptor) != 0)
            fail("Cannot finalize image file: " + path.string());
        std::error_code error;
        fs::rename(name, path, error);
        if (error) fail("Cannot replace image file: " + error.message());
    }

    std::string scalar(const YAML::Node& node, const std::string& name) {
        if (!node.IsMap() || !node[name] || !node[name].IsScalar())
            fail("Missing or invalid image metadata: " + name);
        return node[name].Scalar();
    }

    std::size_t integer(const YAML::Node& node, const std::string& name) {
        const auto text   = scalar(node, name);
        std::size_t value = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        if (result.ec != std::errc() || result.ptr != text.data() + text.size())
            fail("Invalid image integer: " + name);
        return value;
    }

    YAML::Node number(std::size_t value) {
        YAML::Node node(std::to_string(value));
        node.SetTag("tag:yaml.org,2002:int");
        return node;
    }

    std::string quote_json(const std::string& value) {
        const char hex[]   = "0123456789abcdef";
        std::string result = "\"";
        for (unsigned char c : value) {
            if (c == '"' || c == '\\') result += '\\';
            if (c < 32) {
                result += "\\u00";
                result += hex[c >> 4];
                result += hex[c & 15];
            } else {
                result += static_cast<char>(c);
            }
        }
        return result + '"';
    }

    // Match Python's sorted JSON representation when calculating existing image IDs.
    std::string json(const YAML::Node& node) {
        if (!node || node.IsNull()) return "null";
        if (node.IsScalar())
            return node.Tag() == "tag:yaml.org,2002:int" ? node.Scalar()
                                                         : quote_json(node.Scalar());
        std::string result;
        if (node.IsSequence()) {
            result = "[";
            for (const auto& item : node) {
                if (result.size() > 1) result += ", ";
                result += json(item);
            }
            return result + ']';
        }
        if (!node.IsMap()) fail("Invalid image metadata node");
        std::map<std::string, YAML::Node> entries;
        for (const auto& item : node) entries.emplace(item.first.Scalar(), item.second);
        result = "{";
        for (const auto& item : entries) {
            if (result.size() > 1) result += ", ";
            result += quote_json(item.first) + ": " + json(item.second);
        }
        return result + '}';
    }

    void replace(std::string& text, const std::string& from, const std::string& to) {
        if (from.empty()) fail("Empty image build prefix");
        std::size_t position = 0;
        while ((position = text.find(from, position)) != std::string::npos) {
            text.replace(position, from.size(), to);
            position += to.size();
        }
    }

    std::string render(std::string text, const std::string& prefix) {
        replace(text, token, prefix);
        return text;
    }

    std::string reserved_prefix(std::string prefix, std::size_t capacity) {
        if (prefix.size() > capacity)
            fail("Destination prefix exceeds reserved binary prefix space");
        const auto remaining = capacity - prefix.size();
        if (remaining == 1) return prefix + '/';
        if (remaining % 2) prefix += "/./";
        while (prefix.size() < capacity) prefix += "/.";
        return prefix;
    }

    fs::path member_path(const fs::path& prefix, const std::string& relative) {
        const fs::path path(relative);
        if (path.empty() || path.is_absolute()) fail("Invalid image member: " + relative);
        for (const auto& part : path)
            if (part == "..") fail("Invalid image member: " + relative);
        return prefix / path;
    }

    struct Slot {
        std::size_t offset;
        std::size_t capacity;
        std::string text;
    };

    std::vector<Slot> slots_in(const std::string& data, const std::string& old,
                               std::size_t base = 0) {
        std::vector<Slot> slots;
        std::set<std::size_t> starts;
        std::size_t position = 0;
        while ((position = data.find(old, position)) != std::string::npos) {
            const auto match = position;
            position += old.size();
            const auto zero  = data.rfind('\0', match);
            const auto start = zero == std::string::npos ? 0 : zero + 1;
            const auto end   = data.find('\0', position);
            if (end == std::string::npos || !starts.insert(start).second) continue;
            auto value = data.substr(start, end - start);
            if (value.find("/.tmp/") != std::string::npos ||
                std::any_of(value.begin(), value.end(), [](unsigned char c) {
                    return (c < 32 && c != 9 && c != 10 && c != 13) || c > 126;
                }))
                continue;
            replace(value, old, token);
            slots.push_back({base + start, end - start, value});
        }
        return slots;
    }

    std::vector<Slot> archive_slots(const std::string& data, const std::string& old) {
        std::vector<Slot> result;
        std::size_t position = 8;
        while (position + 60 <= data.size()) {
            if (data.compare(position + 58, 2, "`\n") != 0)
                fail("Invalid static archive member header");
            const auto field  = data.substr(position + 48, 10);
            std::size_t size  = 0;
            const auto parsed = std::from_chars(field.data(), field.data() + field.size(), size);
            if (parsed.ec != std::errc() || std::any_of(parsed.ptr, field.data() + field.size(),
                                                        [](char c) { return c != ' '; }))
                fail("Invalid static archive member size");
            const auto start = position + 60;
            if (size > data.size() - start) fail("Truncated static archive member");
            if (data.compare(start, 4, "\177ELF") == 0) {
                auto slots = slots_in(data.substr(start, size), old, start);
                result.insert(result.end(), slots.begin(), slots.end());
            }
            position = start + size + size % 2;
        }
        return result;
    }

    std::vector<Slot> read_slots(const YAML::Node& entries) {
        std::vector<Slot> slots;
        if (!entries) return slots;
        if (!entries.IsSequence()) fail("Invalid image relocation slots");
        for (const auto& slot : entries)
            slots.push_back(
                {integer(slot, "offset"), integer(slot, "capacity"), scalar(slot, "template")});
        return slots;
    }

    YAML::Node slot_nodes(const std::vector<Slot>& slots) {
        YAML::Node entries(YAML::NodeType::Sequence);
        for (const auto& slot : slots) {
            YAML::Node node;
            node["offset"]   = number(slot.offset);
            node["capacity"] = number(slot.capacity);
            node["template"] = slot.text;
            entries.push_back(node);
        }
        return entries;
    }

    std::vector<Slot> refresh_slots(const fs::path& path, const std::vector<Slot>& slots,
                                    const std::string& prefix, bool required) {
        if (slots.empty()) return {};
        const auto data = read(path);
        std::set<std::size_t> used;
        std::vector<Slot> result;
        for (auto slot : slots) {
            auto expected = render(slot.text, prefix);
            if (expected.size() > slot.capacity)
                fail("Invalid relocation slot capacity: " + path.string());
            expected.resize(slot.capacity, '\0');
            if (slot.offset > data.size() || expected.size() > data.size() - slot.offset ||
                data.compare(slot.offset, expected.size(), expected) != 0 ||
                used.count(slot.offset)) {
                slot.offset = data.find(expected);
                while (slot.offset != std::string::npos && used.count(slot.offset))
                    slot.offset = data.find(expected, slot.offset + 1);
            }
            if (slot.offset == std::string::npos) {
                if (required)
                    fail("Relocation record does not match " + path.string() +
                         "; recreate the image");
                continue;
            }
            used.insert(slot.offset);
            result.push_back(slot);
        }
        return result;
    }

    void apply_slots(const fs::path& path, const std::vector<Slot>& slots,
                     const std::string& prefix) {
        auto data = read(path);
        for (const auto& slot : slots) {
            auto value = render(slot.text, prefix);
            if (value.size() > slot.capacity || slot.offset > data.size() ||
                slot.capacity > data.size() - slot.offset)
                fail("Destination prefix is too long for " + path.string());
            value.resize(slot.capacity, '\0');
            data.replace(slot.offset, slot.capacity, value);
        }
        atomic_write(path, data);
    }

    void restore_hardlinks(const fs::path& prefix, const YAML::Node& metadata) {
        if (!metadata["hardlinks"].IsSequence()) fail("Missing image hardlinks");
        for (const auto& group : metadata["hardlinks"]) {
            if (!group.IsSequence() || group.size() < 2) fail("Invalid image hardlinks");
            const auto primary = member_path(prefix, group[0].Scalar());
            for (std::size_t i = 1; i < group.size(); ++i) {
                const auto alias = member_path(prefix, group[i].Scalar());
                std::error_code error;
                if (fs::equivalent(primary, alias, error) && !error) continue;
                fs::remove(alias, error);
                if (!error) fs::create_hard_link(primary, alias, error);
                if (error) fail("Cannot restore image hardlink: " + error.message());
            }
        }
    }

    void relative_symlinks(const fs::path& prefix) {
        static const std::set<std::string> skip = {"logs",       ".tmp", ".seed",
                                                   ".bootstrap", ".git", "__pycache__"};
        std::error_code error;
        fs::recursive_directory_iterator iterator(prefix, error), end;
        if (error) fail("Cannot scan image symlinks: " + error.message());
        while (iterator != end) {
            const auto path = iterator->path();
            if (skip.count(path.filename().string())) iterator.disable_recursion_pending();
            if (iterator->is_symlink(error)) {
                const auto target   = fs::read_symlink(path, error).lexically_normal();
                const auto relative = target.lexically_relative(prefix);
                if (target.is_absolute() && !relative.empty() && *relative.begin() != "..") {
                    fs::remove(path, error);
                    if (!error)
                        fs::create_symlink(target.lexically_relative(path.parent_path()), path,
                                           error);
                }
            }
            if (error) fail("Cannot relocate image symlink: " + error.message());
            iterator.increment(error);
            if (error) fail("Cannot scan image symlinks: " + error.message());
        }
    }

    std::string hash_text(const fs::path& prefix, const std::string& text) {
        const auto temporary = prefix / "share/kez/.image-identity";
        atomic_write(temporary, text);
        const auto digest = image_file_sha256(prefix, temporary);
        std::error_code error;
        fs::remove(temporary, error);
        if (digest.empty() || error) fail("Cannot hash image identity");
        return digest;
    }

    std::string hash_file(const fs::path& prefix, const fs::path& file) {
        const auto digest = image_file_sha256(prefix, file);
        if (digest.empty()) fail("Cannot hash image file: " + file.string());
        return digest;
    }

    std::array<unsigned int, 3> kernel_parts(const std::string& value) {
        if (!std::regex_match(value, std::regex("[0-9]+\\.[0-9]+(\\.[0-9]+)?")))
            fail("Minimum kernel must be a numeric major.minor[.patch] version");
        std::array<unsigned int, 3> parts {};
        std::size_t start = 0;
        for (unsigned int i = 0; start < value.size(); ++i) {
            const auto end   = value.find('.', start);
            const auto count = (end == std::string::npos ? value.size() : end) - start;
            if (std::from_chars(value.data() + start, value.data() + start + count, parts[i]).ec !=
                std::errc())
                fail("Invalid minimum kernel: " + value);
            start += count + 1;
        }
        return parts;
    }

    YAML::Node compatibility_contract(const fs::path& prefix, const std::string& minimum_kernel,
                                      std::string baseline) {
        struct utsname host {};
        if (uname(&host) != 0) fail("Cannot determine image architecture");
        const std::string machine = host.machine;
        if (baseline.empty()) baseline = machine == "x86_64" ? "x86-64" : "armv8-a";
        const std::vector<std::string> levels = {"x86-64", "x86-64-v2", "x86-64-v3", "x86-64-v4"};
        if ((machine == "x86_64" &&
             std::find(levels.begin(), levels.end(), baseline) == levels.end()) ||
            (machine == "aarch64" && baseline != "armv8-a"))
            fail("Unsupported CPU baseline");
        auto required = kernel_parts(minimum_kernel);
        auto level    = std::find(levels.begin(), levels.end(), baseline) - levels.begin();
        for (const auto& group : scan_runtime_files(prefix)) {
            const auto& info = group.info;
            if (!info.minimum_kernel.empty())
                required = std::max(required, kernel_parts(info.minimum_kernel));
            if (machine == "x86_64" && info.isa_needed) {
                if (info.isa_needed & ~15u)
                    fail("Unknown required x86 ISA level in " + group.paths.front().string());
                for (unsigned int bit = 0; bit < 4; ++bit)
                    if (info.isa_needed & (1u << bit))
                        level = std::max(level, static_cast<decltype(level)>(bit));
            }
        }
        if (machine == "x86_64") baseline = levels[level];
        YAML::Node previous;
        if (fs::is_regular_file(prefix / contract_name))
            previous = YAML::LoadFile((prefix / contract_name).string());
        YAML::Node identities(YAML::NodeType::Map), checksums(YAML::NodeType::Map);
        for (const auto name :
             {"lib/libc.so.6", "lib/ld-linux-x86-64.so.2", "lib/ld-linux-aarch64.so.1",
              "lib64/libstdc++.so.6", "lib64/libgcc_s.so.1"}) {
            const auto path = prefix / name;
            if (!fs::is_regular_file(path)) continue;
            const auto digest = hash_file(prefix, path);
            auto identity     = read_runtime_elf(path).build_id;
            if (identity.empty() && previous["runtime_checksums"] &&
                previous["runtime_checksums"][name] &&
                previous["runtime_checksums"][name].Scalar() == digest &&
                previous["runtime_build_ids"][name])
                identity = previous["runtime_build_ids"][name].Scalar();
            identities[name] = identity.empty() ? digest : identity;
            checksums[name]  = digest;
        }
        YAML::Node versions(YAML::NodeType::Map);
        if (fs::is_regular_file(prefix / "include/features.h")) {
            const auto text = read(prefix / "include/features.h");
            for (const std::string macro : {"__GLIBC__", "__GLIBC_MINOR__"}) {
                std::smatch match;
                if (std::regex_search(text, match,
                                      std::regex("(^|\n)#\\s*define\\s+" + macro + "\\s+(\\d+)")))
                    versions[macro] = match[2].str();
            }
        }
        if (fs::is_regular_file(prefix / "bin/gcc")) {
            auto result = run_process({(prefix / "bin/gcc").string(), "-dumpfullversion"});
            if (result.status != 0) fail("Cannot inspect the image compiler: " + result.output);
            while (!result.output.empty() &&
                   (result.output.back() == '\n' || result.output.back() == '\r'))
                result.output.pop_back();
            versions["gcc"] = result.output;
        }
        YAML::Node contract;
        contract["format"]            = "1";
        contract["machine"]           = machine;
        contract["minimum_kernel"]    = std::to_string(required[0]) + '.' +
                                        std::to_string(required[1]) + '.' +
                                        std::to_string(required[2]);
        contract["cpu_baseline"]      = baseline;
        contract["runtime_build_ids"] = identities;
        contract["versions"]          = versions;
        contract["packages_sha256"]   = fs::is_regular_file(prefix / "state.yaml")
                                            ? hash_file(prefix, prefix / "state.yaml")
                                            : hash_text(prefix, "");
        contract["image_id"]          = hash_text(prefix, json(contract));
        contract["runtime_checksums"] = checksums;
        atomic_write(prefix / contract_name, json(contract) + '\n');
        std::string configuration;
        for (const auto name : {"format", "machine", "minimum_kernel", "cpu_baseline", "image_id"})
            configuration += std::string(name) + '=' + scalar(contract, name) + '\n';
        atomic_write(prefix / "share/kez/compatibility.conf", configuration);
        check_runtime_platform(prefix);
        return contract;
    }

    void refresh_runtime_checksums(const fs::path& prefix) {
        auto contract = YAML::LoadFile((prefix / contract_name).string());
        YAML::Node checksums(YAML::NodeType::Map);
        for (const auto& entry : contract["runtime_build_ids"])
            checksums[entry.first.Scalar()] =
                hash_file(prefix, member_path(prefix, entry.first.Scalar()));
        contract["runtime_checksums"] = checksums;
        atomic_write(prefix / contract_name, json(contract) + '\n');
    }

    RuntimeOptions runtime_options(const fs::path& prefix) {
        RuntimeOptions options;
        options.prefix = options.system = prefix;
        options.allowed_roots           = {prefix};
        options.external_libraries.clear();
        return options;
    }

    void audit_image(const fs::path& prefix) {
        const auto audit = audit_runtime(runtime_options(prefix));
        YAML::Node document;
        document["elf_files"]     = number(audit.elf_files);
        document["checked_files"] = number(audit.checked_files);
        for (const auto name : {"violations", "foreign_files", "preserved_files"})
            document[name] = YAML::Node(YAML::NodeType::Sequence);
        for (const auto& value : audit.violations) document["violations"].push_back(value);
        for (const auto& value : audit.foreign_files) document["foreign_files"].push_back(value);
        for (const auto& value : audit.preserved_files)
            document["preserved_files"].push_back(value);
        atomic_write(prefix / "share/kez/runtime-audit.json", json(document) + '\n');
        if (!audit.violations.empty()) {
            for (const auto& message : audit.violations) ERROR(message);
            exit(EXIT_FAILURE);
        }
        SUCCESS("System image ready at " + prefix.string() + ": " +
                std::to_string(audit.elf_files) + " private ELF objects");
    }

    void write_metadata(const fs::path& prefix, YAML::Node metadata) {
        metadata["format"]            = number(integer(metadata, "format"));
        metadata["max_prefix_length"] = number(integer(metadata, "max_prefix_length"));
        for (const auto& entry : metadata["binary"])
            metadata["binary"][entry.first.Scalar()] = slot_nodes(read_slots(entry.second));
        atomic_write(prefix / metadata_name, json(metadata) + '\n');
    }

    void install_relocator(const fs::path& prefix, const fs::path& helper) {
        const auto source     = image_path(helper);
        const auto executable = prefix / "bin/kez_runtime";
        const auto info       = read_runtime_elf(source);
        if (!info.elf || info.dynamic || !info.interpreter.empty())
            fail("Image runtime helper must be static");
        std::error_code error;
        fs::create_directories(prefix / "share/kez", error);
        if (error) fail("Cannot create image metadata directory: " + error.message());
        if (!fs::exists(executable) || image_path(executable) != source) {
            atomic_write(executable, read(source));
            if (chmod(executable.c_str(), 0755) != 0) fail("Cannot chmod image runtime helper");
        }
        // These were production code in development images; the static helper replaces both.
        for (const auto name : {"system_image.py", "elf_runtime.py"}) {
            fs::remove(prefix / "share/kez" / name, error);
            if (error) fail("Cannot remove obsolete image adapter: " + error.message());
        }
        atomic_write(prefix / "relocate.sh", R"SH(#!/bin/sh
set -eu
PATH=/usr/bin:/bin
export PATH
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT
prefix=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
exec "$prefix/bin/kez_runtime" image-relocate "$prefix"
)SH");
        if (chmod((prefix / "relocate.sh").c_str(), 0755) != 0)
            fail("Cannot chmod image relocator");
    }
}  // namespace

std::string image_file_sha256(const fs::path& system, const fs::path& file) {
    auto result = run_process({(system / "bin/sha256sum").string(), "--", file.string()});
    if (result.status != 0) return {};
    if (!result.output.empty() && result.output.front() == '\\') result.output.erase(0, 1);
    if (result.output.size() < 65 || result.output[64] != ' ' ||
        result.output.substr(0, 64).find_first_not_of("0123456789abcdef") != std::string::npos)
        return {};
    return result.output.substr(0, 64);
}

void prepare_system_image(const fs::path& directory, const std::string& build_prefix,
                          const fs::path& helper, const std::string& minimum_kernel,
                          const std::string& cpu_baseline) {
    if (build_prefix.empty()) fail("Image preparation requires a build prefix");
    const auto prefix        = image_path(directory);
    const auto binary_prefix = reserved_prefix(prefix.string(), build_prefix.size());
    install_relocator(prefix, helper);
    YAML::Node previous;
    if (fs::is_regular_file(prefix / metadata_name))
        previous = YAML::LoadFile((prefix / metadata_name).string());
    const auto previous_prefix = previous["binary_prefix"] ? previous["binary_prefix"].Scalar()
                                 : previous["prefix"]      ? previous["prefix"].Scalar()
                                                           : "";
    std::map<std::string, std::vector<Slot>> retained;
    if (previous["binary"])
        for (const auto& item : previous["binary"]) {
            const auto path = member_path(prefix, item.first.Scalar());
            if (fs::is_regular_file(path))
                retained[item.first.Scalar()] =
                    refresh_slots(path, read_slots(item.second), previous_prefix, false);
        }
    normalize_runtime(runtime_options(prefix));
    const auto contract = compatibility_contract(prefix, minimum_kernel, cpu_baseline);
    for (const auto name : {"share/zoneinfo", "lib/locale", "etc/localtime"}) {
        const auto target = prefix / name;
        if (!fs::is_symlink(target)) continue;
        const auto source = image_path(target);
        std::error_code error;
        fs::remove(target, error);
        if (!error) fs::copy(source, target, fs::copy_options::recursive, error);
        if (error) fail("Cannot snapshot system runtime data: " + error.message());
    }
    YAML::Node metadata;
    metadata["format"]            = number(1);
    metadata["prefix"]            = prefix.string();
    metadata["machine"]           = scalar(contract, "machine");
    metadata["max_prefix_length"] = number(build_prefix.size());
    metadata["image_id"]          = scalar(contract, "image_id");
    metadata["binary_prefix"]     = binary_prefix;
    metadata["binary"]            = YAML::Node(YAML::NodeType::Map);
    metadata["text"]              = YAML::Node(YAML::NodeType::Map);
    metadata["hardlinks"]         = YAML::Node(YAML::NodeType::Sequence);
    for (const auto& group : scan_runtime_files(prefix)) {
        const auto path     = group.paths.front();
        const auto relative = path.lexically_relative(prefix).string();
        if (relative.rfind("share/kez/", 0) == 0 || path.filename() == "ld.so.cache") continue;
        if (group.paths.size() > 1) {
            YAML::Node aliases(YAML::NodeType::Sequence);
            for (const auto& alias : group.paths)
                aliases.push_back(alias.lexically_relative(prefix).string());
            metadata["hardlinks"].push_back(aliases);
        }
        auto data = read(path);
        if (data.find('\0') == std::string::npos) {
            if (data.find(build_prefix) == std::string::npos &&
                data.find(prefix.string()) == std::string::npos)
                continue;
            replace(data, build_prefix, token);
            replace(data, prefix.string(), token);
            metadata["text"][relative] = data;
            atomic_write(path, render(data, prefix.string()));
        } else if (data.compare(0, 4, "\177ELF") == 0 || data.compare(0, 8, "!<arch>\n") == 0) {
            auto slots = data.compare(0, 8, "!<arch>\n") == 0 ? archive_slots(data, build_prefix)
                                                              : slots_in(data, build_prefix);
            auto old   = refresh_slots(path, retained[relative], previous_prefix, false);
            slots.insert(slots.end(), old.begin(), old.end());
            std::map<std::size_t, Slot> unique;
            for (const auto& slot : slots) unique[slot.offset] = slot;
            slots.clear();
            for (const auto& slot : unique) slots.push_back(slot.second);
            if (!slots.empty()) {
                metadata["binary"][relative] = slot_nodes(slots);
                apply_slots(path, slots, binary_prefix);
            }
        }
    }
    restore_hardlinks(prefix, metadata);
    relative_symlinks(prefix);
    configure_runtime_cache(prefix);
    refresh_runtime_checksums(prefix);
    write_metadata(prefix, metadata);
    audit_image(prefix);
}

void relocate_system_image(const fs::path& directory) {
    const auto prefix = image_path(directory);
    check_runtime_platform(prefix);
    auto metadata = YAML::LoadFile((prefix / metadata_name).string());
    struct utsname host {};
    if (uname(&host) != 0) fail("Cannot determine image architecture");
    if (integer(metadata, "format") != 1 || scalar(metadata, "machine") != host.machine)
        fail("System image format or CPU architecture does not match this machine");
    const auto prefix_text = prefix.string();
    if (std::any_of(prefix_text.begin(), prefix_text.end(),
                    [](unsigned char c) { return c < 33 || c > 126 || c == ':'; }))
        fail("System-image prefixes must be ASCII paths without whitespace or colons");
    const auto capacity      = integer(metadata, "max_prefix_length");
    const auto binary_prefix = reserved_prefix(prefix.string(), capacity);
    const auto previous_prefix =
        metadata["binary_prefix"] ? metadata["binary_prefix"].Scalar() : scalar(metadata, "prefix");
    std::map<std::string, std::vector<Slot>> binary;
    for (const auto& item : metadata["binary"]) {
        const auto name = item.first.Scalar();
        auto slots      = refresh_slots(member_path(prefix, name), read_slots(item.second),
                                        previous_prefix, true);
        for (const auto& slot : slots)
            if (render(slot.text, binary_prefix).size() > slot.capacity)
                fail("Destination prefix is too long for " + name);
        binary[name] = std::move(slots);
    }
    for (const auto& item : metadata["text"]) member_path(prefix, item.first.Scalar());
    for (const auto& item : binary)
        apply_slots(member_path(prefix, item.first), item.second, binary_prefix);
    for (const auto& item : metadata["text"])
        atomic_write(member_path(prefix, item.first.Scalar()),
                     render(item.second.Scalar(), prefix.string()));
    restore_hardlinks(prefix, metadata);
    normalize_runtime(runtime_options(prefix), true);
    for (const auto& item : binary)
        metadata["binary"][item.first] = slot_nodes(
            refresh_slots(member_path(prefix, item.first), item.second, binary_prefix, true));
    metadata["prefix"]        = prefix.string();
    metadata["binary_prefix"] = binary_prefix;
    write_metadata(prefix, metadata);
    refresh_runtime_checksums(prefix);
    configure_runtime_cache(prefix);
    audit_image(prefix);
}

int run_image_runtime_cli(const std::vector<std::string>& arguments) {
    if (arguments.empty() || (arguments[0] != "image-prepare" && arguments[0] != "image-relocate"))
        return -1;
    if (arguments.size() < 2) fail("Image runtime command requires a system prefix");
    if (arguments[0] == "image-relocate") {
        if (arguments.size() != 2) fail("Usage: kez_runtime image-relocate PREFIX");
        relocate_system_image(arguments[1]);
        return 0;
    }
    std::map<std::string, std::string> options;
    for (std::size_t index = 2; index < arguments.size(); index += 2) {
        const auto& key = arguments[index];
        if ((key != "--build-prefix" && key != "--minimum-kernel" && key != "--cpu-baseline") ||
            index + 1 == arguments.size() || !options.emplace(key, arguments[index + 1]).second)
            fail("Invalid image preparation option: " + key);
    }
    prepare_system_image(arguments[1], options["--build-prefix"], "/proc/self/exe",
                         options.count("--minimum-kernel") ? options["--minimum-kernel"] : "4.18",
                         options["--cpu-baseline"]);
    return 0;
}
