/** @file elf_runtime.cpp
 * @brief ELF inspection, atomic runtime patching and private dependency audits.
 */
#include <elf.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <runtime/compatibility.hpp>
#include <runtime/compiler.hpp>
#include <runtime/elf_runtime.hpp>
#include <set>
#include <sstream>
#include <utility>
#include <utils/colored_io.hpp>
#include <utils/process.hpp>

namespace fs = std::filesystem;

namespace {
    [[noreturn]] void runtime_error(const std::string& message) {
        ERROR(message);
        exit(EXIT_FAILURE);
    }

    fs::path absolute_path(const fs::path& path) {
        if (path.empty()) runtime_error("Empty runtime path");
        std::error_code error;
        auto result = fs::absolute(path, error);
        if (!error) result = fs::weakly_canonical(result, error);
        if (error)
            runtime_error("Cannot resolve runtime path " + path.string() + ": " + error.message());
        return result;
    }

    bool within(const fs::path& path, const fs::path& root) {
        auto current = path.begin();
        for (const auto& part : root) {
            if (current == path.end() || *current++ != part) return false;
        }
        return true;
    }

    bool allowed(const fs::path& path, const std::vector<fs::path>& roots) {
        return std::any_of(roots.begin(), roots.end(),
                           [&](const auto& root) { return within(path, root); });
    }

    bool skipped_directory(const fs::path& path) {
        static const std::set<std::string> names = {".tmp", ".seed", ".bootstrap",
                                                    ".git", "logs",  "__pycache__"};
        return names.count(path.filename().string()) != 0;
    }

    bool temporary_file(const fs::path& path) {
        const auto name = path.filename().string();
        if (name.find(".kez-runtime.") != std::string::npos) return true;
        for (const std::string suffix : {".kez-runtime", ".kez-relocating"}) {
            if (name.size() >= suffix.size() &&
                name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
                return true;
        }
        return false;
    }

    std::vector<fs::path> walk_files(const fs::path& prefix, bool symlinks = false) {
        std::error_code error;
        if (fs::is_regular_file(prefix, error) && !fs::is_symlink(prefix, error)) return {prefix};
        if (!fs::is_directory(prefix, error))
            runtime_error("Runtime prefix is not a directory: " + prefix.string());
        std::vector<fs::path> paths;
        fs::recursive_directory_iterator iterator(prefix, error), end;
        if (error) runtime_error("Cannot scan " + prefix.string() + ": " + error.message());
        while (iterator != end) {
            const auto path   = iterator->path();
            const auto status = iterator->symlink_status(error);
            if (error) runtime_error("Cannot inspect " + path.string() + ": " + error.message());
            if (fs::is_directory(status) && skipped_directory(path))
                iterator.disable_recursion_pending();
            if (!temporary_file(path) &&
                (fs::is_regular_file(status) || (symlinks && fs::is_symlink(status))))
                paths.push_back(path);
            iterator.increment(error);
            if (error) runtime_error("Cannot scan " + prefix.string() + ": " + error.message());
        }
        std::sort(paths.begin(), paths.end());
        return paths;
    }

    void checked_execute(const std::vector<std::string>& arguments) {
        const auto result = run_process(arguments);
        if (result.status != 0)
            runtime_error(arguments.front() + " failed for " + arguments.back() + ":\n" +
                          result.output);
    }

    int lock_runtime_prefix(const fs::path& prefix) {
        const auto path = absolute_path(prefix);
        std::error_code error;
        const auto lock_path =
            fs::is_directory(path, error)
                ? path / ".kez-runtime.lock"
                : path.parent_path() / (path.filename().string() + ".kez-runtime.lock");
        const int descriptor = open(lock_path.c_str(), O_CREAT | O_RDWR, 0600);
        if (descriptor < 0 || flock(descriptor, LOCK_EX) != 0)
            runtime_error("Cannot lock runtime prefix: " + prefix.string());
        return descriptor;
    }

    template <typename T>
    T read_at(std::ifstream& stream, std::uint64_t offset, std::uint64_t file_size,
              const fs::path& path) {
        if (offset > file_size || sizeof(T) > file_size - offset)
            runtime_error("Truncated ELF metadata: " + path.string());
        stream.seekg(static_cast<std::streamoff>(offset));
        T value {};
        stream.read(reinterpret_cast<char*>(&value), sizeof(value));
        if (!stream) runtime_error("Cannot read ELF metadata: " + path.string());
        return value;
    }

    std::string read_bytes(std::ifstream& stream, std::uint64_t offset, std::uint64_t size,
                           std::uint64_t file_size, const fs::path& path) {
        if (offset > file_size || size > file_size - offset)
            runtime_error("ELF string table is outside file: " + path.string());
        std::string result(static_cast<std::size_t>(size), '\0');
        stream.seekg(static_cast<std::streamoff>(offset));
        stream.read(result.data(), static_cast<std::streamsize>(size));
        if (!stream) runtime_error("Cannot read ELF strings: " + path.string());
        return result;
    }

    template <typename Header, typename Program, typename Dynamic>
    RuntimeElfInfo inspect_elf(std::ifstream& stream, std::uint64_t size, const fs::path& path,
                               bool header_only) {
        const auto header = read_at<Header>(stream, 0, size, path);
        RuntimeElfInfo info;
        info.elf       = true;
        info.elf_class = header.e_ident[EI_CLASS];
        info.machine   = header.e_machine;
        info.type      = header.e_type;
        if (header_only) return info;
        if (header.e_phnum != 0 && header.e_phentsize < sizeof(Program))
            runtime_error("Invalid ELF program-header size: " + path.string());
        std::vector<Program> segments;
        std::vector<std::pair<std::int64_t, std::uint64_t>> dynamic;
        for (unsigned int index = 0; index < header.e_phnum; ++index) {
            const auto segment = read_at<Program>(
                stream, header.e_phoff + static_cast<std::uint64_t>(index) * header.e_phentsize,
                size, path);
            segments.push_back(segment);
            if (segment.p_type == PT_NOTE) {
                const auto notes =
                    read_bytes(stream, segment.p_offset, segment.p_filesz, size, path);
                std::size_t position = 0;
                while (position + sizeof(Elf64_Nhdr) <= notes.size()) {
                    Elf64_Nhdr note {};
                    std::memcpy(&note, notes.data() + position, sizeof(note));
                    position += sizeof(note);
                    const auto name_size = (std::uint64_t(note.n_namesz) + 3) & ~std::uint64_t(3);
                    const auto data_size = (std::uint64_t(note.n_descsz) + 3) & ~std::uint64_t(3);
                    if (name_size > notes.size() - position ||
                        data_size > notes.size() - position - name_size)
                        runtime_error("Invalid ELF note: " + path.string());
                    if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                        std::memcmp(notes.data() + position, "GNU\0", 4) == 0) {
                        constexpr char hex[] = "0123456789abcdef";
                        for (unsigned int i = 0; i < note.n_descsz; ++i) {
                            const auto byte =
                                static_cast<unsigned char>(notes[position + name_size + i]);
                            info.build_id += hex[byte >> 4];
                            info.build_id += hex[byte & 15];
                        }
                    }
                    if (note.n_namesz == 4 &&
                        std::memcmp(notes.data() + position, "GNU\0", 4) == 0) {
                        const auto data = notes.data() + position + name_size;
                        if (note.n_type == NT_GNU_ABI_TAG && note.n_descsz >= 16) {
                            std::uint32_t words[4];
                            std::memcpy(words, data, sizeof(words));
                            if (words[0] == 0)
                                info.minimum_kernel = std::to_string(words[1]) + "." +
                                                      std::to_string(words[2]) + "." +
                                                      std::to_string(words[3]);
                        }
                        if (note.n_type == NT_GNU_PROPERTY_TYPE_0) {
                            std::uint64_t offset         = 0;
                            const unsigned int alignment = info.elf_class == ELFCLASS64 ? 8 : 4;
                            while (offset + 8 <= note.n_descsz) {
                                std::uint32_t property[2];
                                std::memcpy(property, data + offset, sizeof(property));
                                offset += 8;
                                const auto length = (std::uint64_t(property[1]) + alignment - 1) &
                                                    ~std::uint64_t(alignment - 1);
                                if (length > note.n_descsz - offset)
                                    runtime_error("Invalid GNU ELF property: " + path.string());
                                if (property[0] == 0xc0008002 && property[1] >= 4) {
                                    std::uint32_t needed;
                                    std::memcpy(&needed, data + offset, 4);
                                    info.isa_needed |= needed;
                                }
                                offset += length;
                            }
                        }
                    }
                    position += name_size + data_size;
                }
            }
            if (segment.p_type == PT_INTERP) {
                info.interpreter =
                    read_bytes(stream, segment.p_offset, segment.p_filesz, size, path);
                const auto nul = info.interpreter.find('\0');
                if (nul == std::string::npos)
                    runtime_error("Unterminated ELF interpreter: " + path.string());
                info.interpreter.resize(nul);
            }
            if (segment.p_type == PT_DYNAMIC) {
                info.dynamic = true;
                if (segment.p_filesz % sizeof(Dynamic) != 0)
                    runtime_error("Invalid ELF dynamic table: " + path.string());
                for (std::uint64_t position = 0; position < segment.p_filesz;
                     position += sizeof(Dynamic)) {
                    const auto entry =
                        read_at<Dynamic>(stream, segment.p_offset + position, size, path);
                    if (entry.d_tag == DT_NULL) break;
                    dynamic.emplace_back(entry.d_tag, entry.d_un.d_val);
                }
            }
        }
        std::uint64_t address = 0, length = 0;
        for (const auto& [tag, value] : dynamic) {
            if (tag == DT_STRTAB) address = value;
            if (tag == DT_STRSZ) length = value;
            if (tag == DT_FLAGS_1) info.no_default_lib = (value & DF_1_NODEFLIB) != 0;
        }
        std::string strings;
        for (const auto& segment : segments) {
            if (segment.p_type == PT_LOAD && address >= segment.p_vaddr &&
                address - segment.p_vaddr < segment.p_filesz) {
                strings = read_bytes(stream, segment.p_offset + address - segment.p_vaddr, length,
                                     size, path);
                break;
            }
        }
        auto string_at = [&](std::uint64_t offset) {
            if (offset >= strings.size())
                runtime_error("Invalid ELF dynamic string: " + path.string());
            const auto end = strings.find('\0', static_cast<std::size_t>(offset));
            if (end == std::string::npos)
                runtime_error("Unterminated ELF dynamic string: " + path.string());
            return strings.substr(static_cast<std::size_t>(offset), end - offset);
        };
        bool have_rpath = false;
        for (const auto& [tag, value] : dynamic) {
            if (tag == DT_NEEDED) info.needed.push_back(string_at(value));
            if (tag == DT_SONAME) info.soname = string_at(value);
            if (tag == DT_RPATH) {
                info.rpath = string_at(value);
                have_rpath = true;
            }
        }
        if (!have_rpath)
            for (const auto& [tag, value] : dynamic)
                if (tag == DT_RUNPATH) info.rpath = string_at(value);
        return info;
    }

    bool native(const RuntimeElfInfo& info) {
#if defined(__x86_64__)
        return info.elf_class == ELFCLASS64 && info.machine == EM_X86_64;
#elif defined(__aarch64__)
        return info.elf_class == ELFCLASS64 && info.machine == EM_AARCH64;
#else
#error Unsupported runtime architecture
#endif
    }

    bool runtime_object(const RuntimeElfInfo& info) {
        // The glibc loader and static PIEs have PT_DYNAMIC but no dependencies
        // or interpreter. They must not acquire an RPATH.
        return info.elf && (!info.needed.empty() || !info.interpreter.empty());
    }

    std::vector<fs::path> vendor_library_roots(const RuntimeOptions& options) {
        std::vector<fs::path> roots;
        if (!options.vendor) return roots;
        for (const auto& directory : {options.prefix / "lib", options.prefix / "lib64"}) {
            const auto root = absolute_path(directory);
            if (!within(root, options.prefix))
                runtime_error("Vendor library directory escapes its prefix: " + directory.string());
            roots.push_back(root);
            roots.push_back(directory);
        }
        for (const auto& directory : options.library_directories)
            if (within(directory, options.prefix)) roots.push_back(directory);
        // Unified SDK layouts often export individual symlinks instead of
        // storing the DSO in the public directory. Select their owned targets
        // too; do not mutate a dependency outside this vendor installation.
        std::set<fs::path> exports;
        std::error_code error;
        for (const auto& path : walk_files(options.prefix, true)) {
            if (!allowed(path, roots) || !fs::is_symlink(path, error) ||
                !fs::is_regular_file(path, error))
                continue;
            const auto target = absolute_path(path);
            if (within(target, options.prefix)) exports.insert(target);
        }
        roots.insert(roots.end(), exports.begin(), exports.end());
        return roots;
    }

    bool selected_runtime_file(const fs::path& path, const RuntimeElfInfo& info,
                               const RuntimeOptions& options,
                               const std::vector<fs::path>& library_roots) {
        if (!options.vendor) return true;
        // A PIE executable and a shared library both use ET_DYN. PT_INTERP
        // distinguishes ordinary executables; a SONAME identifies dual-use DSOs.
        return info.elf && info.type == ET_DYN &&
               (info.interpreter.empty() || !info.soname.empty()) &&
               allowed(absolute_path(path), library_roots);
    }

    fs::path selected_group_path(const RuntimeFileGroup& group, const RuntimeOptions& options,
                                 const std::vector<fs::path>& library_roots) {
        for (const auto& path : group.paths)
            if (selected_runtime_file(path, group.info, options, library_roots)) return path;
        return {};
    }

    std::string foreign_message(const fs::path& path, const RuntimeElfInfo& info) {
        return path.string() + ": foreign dynamic ELF (class=" + std::to_string(info.elf_class) +
               ", machine=" + std::to_string(info.machine) + "); needs its matching runtime";
    }

    std::vector<std::string> runtime_split(const std::string& value, char separator = ':') {
        std::vector<std::string> result;
        std::istringstream stream(value);
        std::string item;
        while (std::getline(stream, item, separator))
            if (!item.empty()) result.push_back(item);
        return result;
    }

    std::string join_unique(const std::vector<std::string>& values) {
        std::set<std::string> seen;
        std::string result;
        for (const auto& value : values)
            if (!value.empty() && seen.insert(value).second) {
                if (!result.empty()) result += ':';
                result += value;
            }
        return result;
    }

    std::string origin_path(const fs::path& directory, const fs::path& object) {
        const auto relative = directory.lexically_relative(object.parent_path()).string();
        return relative == "." ? "$ORIGIN" : "$ORIGIN/" + relative;
    }

    fs::path temporary_path(const fs::path& path) {
        std::string name = path.string() + ".kez-runtime.XXXXXX";
        std::vector<char> bytes(name.begin(), name.end());
        bytes.push_back('\0');
        const int descriptor = mkstemp(bytes.data());
        if (descriptor < 0)
            runtime_error("Cannot create temporary runtime file beside " + path.string());
        close(descriptor);
        return fs::path(bytes.data());
    }

    void restore_aliases(const std::vector<fs::path>& group) {
        std::error_code error;
        for (std::size_t index = 1; index < group.size(); ++index) {
            fs::remove(group[index], error);
            if (error) runtime_error("Cannot replace hardlink: " + error.message());
            fs::create_hard_link(group[0], group[index], error);
            if (error) runtime_error("Cannot restore hardlink: " + error.message());
        }
    }

    void enable_default_libraries(const fs::path& path) {
        // Vendor DSOs also run inside host tools. Clear a previous Kez
        // DF_1_NODEFLIB bit without changing any other ELF flags or offsets.
        std::error_code error;
        const auto size = fs::file_size(path, error);
        if (error) runtime_error("Cannot size runtime file: " + path.string());
        std::ifstream input(path, std::ios::binary);
        const auto header = read_at<Elf64_Ehdr>(input, 0, size, path);
        std::fstream output(path, std::ios::binary | std::ios::in | std::ios::out);
        for (unsigned int index = 0; index < header.e_phnum; ++index) {
            const auto segment = read_at<Elf64_Phdr>(
                input, header.e_phoff + static_cast<std::uint64_t>(index) * header.e_phentsize,
                size, path);
            if (segment.p_type != PT_DYNAMIC) continue;
            for (std::uint64_t position = 0; position < segment.p_filesz;
                 position += sizeof(Elf64_Dyn)) {
                const auto offset = segment.p_offset + position;
                auto entry        = read_at<Elf64_Dyn>(input, offset, size, path);
                if (entry.d_tag == DT_NULL) break;
                if (entry.d_tag != DT_FLAGS_1 || !(entry.d_un.d_val & DF_1_NODEFLIB)) continue;
                entry.d_un.d_val &= ~static_cast<Elf64_Xword>(DF_1_NODEFLIB);
                output.seekp(static_cast<std::streamoff>(offset));
                output.write(reinterpret_cast<const char*>(&entry), sizeof(entry));
                if (!output) runtime_error("Cannot restore vendor ELF flags: " + path.string());
            }
        }
    }

    void patch_atomically(const std::vector<fs::path>& group, std::vector<std::string> command,
                          bool vendor = false) {
        const auto& path = group.front();
        struct stat status {};
        if (stat(path.c_str(), &status) != 0) runtime_error("Cannot stat " + path.string());
        const auto temporary = temporary_path(path);
        std::error_code error;
        fs::copy_file(path, temporary, fs::copy_options::overwrite_existing, error);
        if (error) runtime_error("Cannot copy runtime file: " + error.message());
        if (chmod(temporary.c_str(), status.st_mode | S_IWUSR) != 0)
            runtime_error("Cannot make runtime copy writable: " + temporary.string());
        command.push_back(temporary.string());
        const auto result = run_process(command);
        if (result.status != 0) {
            fs::remove(temporary, error);
            runtime_error("Runtime patch failed for " + path.string() + ":\n" + result.output);
        }
        if (vendor) enable_default_libraries(temporary);
        if (chmod(temporary.c_str(), status.st_mode & 07777) != 0)
            runtime_error("Cannot restore runtime file mode: " + temporary.string());
        fs::rename(temporary, path, error);
        if (error) runtime_error("Cannot replace runtime file: " + error.message());
        restore_aliases(group);
    }

    // Shell-free parsing of the limited interpreter forms accepted in shebangs.
    std::vector<std::string> interpreter_words(const std::string& line) {
        std::vector<std::string> words;
        std::string word;
        char quote  = 0;
        bool escape = false;
        for (const char value : line) {
            if (escape) {
                word += value;
                escape = false;
            } else if (value == '\\' && quote != '\'')
                escape = true;
            else if ((value == '\'' || value == '"') && (quote == 0 || quote == value))
                quote = quote == 0 ? value : 0;
            else if (!quote && (value == ' ' || value == '\t' || value == '\r' || value == '\n')) {
                if (!word.empty()) {
                    words.push_back(word);
                    word.clear();
                }
            } else
                word += value;
        }
        if (quote || escape) runtime_error("Malformed script interpreter: " + line);
        if (!word.empty()) words.push_back(word);
        return words;
    }

    std::string env_word(const std::string& word) {
        std::string result = "\"";
        for (char value : word) {
            if (value == '\\' || value == '"' || value == '$') result += '\\';
            result += value;
        }
        return result + '"';
    }

    /** @brief Match glibc's ldd loader list to the private native library layout. */
    void normalize_ldd(const RuntimeFileGroup& group, const fs::path& system) {
        const auto ldd = system / "bin/ldd";
        if (std::find(group.paths.begin(), group.paths.end(), ldd) == group.paths.end()) return;
        std::ifstream input(ldd, std::ios::binary);
        if (!input) runtime_error("Cannot read private ldd: " + ldd.string());
        std::string contents((std::istreambuf_iterator<char>(input)), {});
        const auto start = contents.find("\nRTLDLIST=");
        if (start == std::string::npos)
            runtime_error("Private ldd is missing its RTLDLIST assignment: " + ldd.string());
        const auto end        = contents.find('\n', start + 1);
        const auto assignment = "RTLDLIST=" + env_word(runtime_loader(system).string());
        if (contents.substr(start + 1, end - start - 1) == assignment) return;
        contents.replace(start + 1, end - start - 1, assignment);
        struct stat status {};
        if (stat(ldd.c_str(), &status) != 0) runtime_error("Cannot stat " + ldd.string());
        const auto temporary = temporary_path(ldd);
        {
            std::ofstream output(temporary, std::ios::binary);
            output << contents;
            output.close();
            if (!output) runtime_error("Cannot write private ldd: " + ldd.string());
        }
        if (chmod(temporary.c_str(), status.st_mode & 07777) != 0)
            runtime_error("Cannot restore script mode: " + ldd.string());
        std::error_code error;
        fs::rename(temporary, ldd, error);
        if (error) runtime_error("Cannot replace private ldd: " + error.message());
        restore_aliases(group.paths);
    }

    void normalize_script(const RuntimeFileGroup& group, const RuntimeOptions& options) {
        const auto& path = group.paths.front();
        struct stat status {};
        if (stat(path.c_str(), &status) != 0 || (status.st_mode & 0111) == 0) return;
        std::ifstream input(path, std::ios::binary);
        char marker[2] {};
        input.read(marker, 2);
        if (input.gcount() != 2 || marker[0] != '#' || marker[1] != '!') return;
        std::string line;
        std::getline(input, line);
        auto words = interpreter_words(line);
        if (!words.empty() && fs::path(words.front()).filename() == "env") {
            words.erase(words.begin());
            if (!words.empty() && words.front() == "-S") words.erase(words.begin());
        }
        if (words.empty()) return;
        const fs::path interpreter = words.front();
        if (interpreter.is_absolute() && allowed(absolute_path(interpreter), options.allowed_roots))
            return;
        const auto replacement = options.system / "bin" / interpreter.filename();
        std::error_code error;
        if (!fs::is_regular_file(replacement, error)) return;
        std::string header = "#!" + replacement.string();
        if (words.size() > 2) {
            const auto env = options.system / "bin/env";
            if (!fs::is_regular_file(env, error))
                runtime_error("Private env is required for multiple interpreter arguments: " +
                              path.string());
            // Linux passes everything after the interpreter as one argument.
            // GNU env -S restores the separate arguments without invoking a shell.
            header = "#!" + env.string() + " -S " + env_word(replacement.string());
            for (std::size_t index = 1; index < words.size(); ++index)
                header += " " + env_word(words[index]);
        } else if (words.size() == 2) {
            header += " " + words[1];
        }
        header += '\n';
        if (header.size() > 255)
            runtime_error("Script interpreter exceeds Linux limit: " + path.string());
        const auto temporary = temporary_path(path);
        {
            std::ofstream output(temporary, std::ios::binary);
            output << header;
            output << input.rdbuf();
            if (!output) runtime_error("Cannot write runtime script: " + path.string());
        }
        if (chmod(temporary.c_str(), status.st_mode & 07777) != 0)
            runtime_error("Cannot restore script mode: " + path.string());
        fs::rename(temporary, path, error);
        if (error) runtime_error("Cannot replace runtime script: " + error.message());
        restore_aliases(group.paths);
    }

    bool glibc_name(const std::string& name) {
        static const std::regex expression(
            R"(^(libc|libm|libmvec|libdl|libpthread|librt|libresolv|libutil|libanl|libthread_db|libnss_[A-Za-z0-9_]+)\.so(\.|$)|^ld-linux)");
        return std::regex_search(name, expression);
    }

    /** @brief Materialize declared source dependencies without binding the SDK to their prefix. */
    void stage_vendor_libraries(const RuntimeOptions& options) {
        if (options.vendor_libraries.empty()) return;
        const auto directory = options.prefix / "lib";
        if (!within(absolute_path(directory), options.prefix))
            runtime_error("Vendor dependency directory escapes its prefix: " + directory.string());
        std::error_code error;
        fs::create_directories(directory, error);
        if (error) runtime_error("Cannot create vendor dependency directory: " + error.message());
        for (const auto& source : options.vendor_libraries) {
            const auto info        = read_runtime_elf(source);
            const auto destination = directory / info.soname;
            const auto temporary   = temporary_path(destination);
            fs::copy_file(source, temporary, fs::copy_options::overwrite_existing, error);
            if (error) runtime_error("Cannot copy vendor dependency: " + error.message());
            fs::rename(temporary, destination, error);
            if (error) runtime_error("Cannot replace vendor dependency: " + error.message());
            const auto suffix = info.soname.find(".so.");
            if (suffix != std::string::npos) {
                const auto alias = directory / info.soname.substr(0, suffix + 3);
                fs::remove(alias, error);
                if (error)
                    runtime_error("Cannot replace vendor dependency alias: " + error.message());
                fs::create_symlink(info.soname, alias, error);
                if (error)
                    runtime_error("Cannot create vendor dependency alias: " + error.message());
            }
        }
    }

    std::string json_string(const std::string& value) {
        std::string result      = "\"";
        constexpr char digits[] = "0123456789abcdef";
        for (const unsigned char character : value) {
            if (character == '"' || character == '\\') {
                result += '\\';
                result += character;
            } else if (character < 32) {
                result += "\\u00";
                result += digits[character >> 4];
                result += digits[character & 15];
            } else
                result += character;
        }
        return result + '"';
    }

    std::string json_strings(const std::vector<std::string>& values) {
        std::string result = "[";
        for (std::size_t index = 0; index < values.size(); ++index) {
            if (index) result += ',';
            result += json_string(values[index]);
        }
        return result + ']';
    }

    std::string json_elf(const RuntimeElfInfo& info) {
        if (!info.elf) return "null";
        return "{\"machine\":" + std::to_string(info.machine) +
               ",\"elf_class\":" + std::to_string(info.elf_class) +
               ",\"dynamic\":" + (info.dynamic ? "true" : "false") + ",\"interpreter\":" +
               (info.interpreter.empty() ? "null" : json_string(info.interpreter)) +
               ",\"rpath\":" + json_string(info.rpath) + ",\"soname\":" + json_string(info.soname) +
               ",\"needed\":" + json_strings(info.needed) +
               ",\"build_id\":" + json_string(info.build_id) +
               ",\"minimum_kernel\":" + json_string(info.minimum_kernel) +
               ",\"isa_needed\":" + std::to_string(info.isa_needed) +
               ",\"no_default_lib\":" + (info.no_default_lib ? "true" : "false") + '}';
    }

    std::string json_audit(const RuntimeAudit& audit) {
        return "{\"elf_files\":" + std::to_string(audit.elf_files) +
               ",\"checked_files\":" + std::to_string(audit.checked_files) +
               ",\"violations\":" + json_strings(audit.violations) +
               ",\"foreign_files\":" + json_strings(audit.foreign_files) +
               ",\"preserved_files\":" + json_strings(audit.preserved_files) + "}";
    }
}  // namespace

RuntimeElfInfo read_runtime_elf(const fs::path& path, bool header_only) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) runtime_error("Cannot open runtime file: " + path.string());
    unsigned char magic[EI_NIDENT] {};
    stream.read(reinterpret_cast<char*>(magic), sizeof(magic));
    if (stream.gcount() < 4 || std::memcmp(magic, ELFMAG, SELFMAG) != 0) return {};
    if (stream.gcount() != EI_NIDENT || magic[EI_DATA] != ELFDATA2LSB)
        runtime_error("Unsupported or truncated ELF header: " + path.string());
    stream.clear();
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error) runtime_error("Cannot size runtime file: " + path.string());
    if (magic[EI_CLASS] == ELFCLASS64)
        return inspect_elf<Elf64_Ehdr, Elf64_Phdr, Elf64_Dyn>(stream, size, path, header_only);
    if (magic[EI_CLASS] == ELFCLASS32)
        return inspect_elf<Elf32_Ehdr, Elf32_Phdr, Elf32_Dyn>(stream, size, path, header_only);
    runtime_error("Unsupported ELF class: " + path.string());
}

std::vector<RuntimeFileGroup> scan_runtime_files(const fs::path& prefix) {
    std::vector<RuntimeFileGroup> groups;
    std::map<std::pair<dev_t, ino_t>, std::size_t> inodes;
    for (const auto& path : walk_files(prefix)) {
        struct stat status {};
        if (stat(path.c_str(), &status) != 0)
            runtime_error("Cannot stat runtime file: " + path.string());
        const auto key      = std::make_pair(status.st_dev, status.st_ino);
        const auto inserted = inodes.emplace(key, groups.size());
        if (inserted.second)
            groups.push_back({{path}, read_runtime_elf(path)});
        else
            groups[inserted.first->second].paths.push_back(path);
    }
    return groups;
}

fs::path runtime_loader(const fs::path& system) {
#if defined(__x86_64__)
    const auto loader = system / "lib/ld-linux-x86-64.so.2";
#else
    const auto loader = system / "lib/ld-linux-aarch64.so.1";
#endif
    std::error_code error;
    if (!fs::is_regular_file(loader, error))
        runtime_error("Private runtime loader is missing: " + loader.string());
    return loader;
}

RuntimeOptions prepare_runtime_options(RuntimeOptions options) {
    options.prefix = absolute_path(options.prefix);
    options.system = absolute_path(options.system);
    options.allowed_roots.push_back(options.prefix);
    options.allowed_roots.push_back(options.system);
    for (auto& root : options.allowed_roots) root = absolute_path(root);
    if (!options.vendor_libraries.empty() && !options.vendor)
        runtime_error("Vendor dependency staging requires --vendor");
    for (auto& source : options.vendor_libraries) {
        source = absolute_path(source);
        if (!allowed(source, options.allowed_roots))
            runtime_error("Vendor dependency library escapes Kez: " + source.string());
        const auto info = read_runtime_elf(source);
        if (!info.elf || !native(info) || info.type != ET_DYN || !info.interpreter.empty() ||
            info.soname.empty() || fs::path(info.soname).filename() != info.soname ||
            glibc_name(info.soname) || info.soname.rfind("libstdc++.", 0) == 0 ||
            info.soname.rfind("libgcc_s.", 0) == 0)
            runtime_error("Invalid vendor dependency library: " + source.string());
    }
    if (!options.cxx_runtime.empty()) {
        options.cxx_runtime = absolute_path(options.cxx_runtime);
        if (!allowed(options.cxx_runtime, options.allowed_roots))
            runtime_error("C++ runtime escapes Kez: " + options.cxx_runtime.string());
        options.library_directories.insert(options.library_directories.begin(),
                                           options.cxx_runtime / "lib64");
    }
    for (auto& directory : options.library_directories) {
        directory = absolute_path(directory);
        if (!allowed(directory, options.allowed_roots))
            runtime_error("Private library directory escapes Kez: " + directory.string());
    }
    for (auto& directory : options.external_directories) directory = absolute_path(directory);
    if (options.vendor) options.import_roots.push_back(options.prefix);
    for (auto& root : options.import_roots) {
        root = absolute_path(root);
        if (!allowed(root, options.allowed_roots))
            runtime_error("Vendor import root escapes Kez: " + root.string());
    }
    return options;
}

std::size_t normalize_runtime(const RuntimeOptions& raw_options, bool interpreters_only) {
    const auto options  = prepare_runtime_options(raw_options);
    const auto loader   = runtime_loader(options.system);
    const auto patchelf = (options.system / "bin/patchelf").string();
    if (!interpreters_only) stage_vendor_libraries(options);
    const auto groups        = scan_runtime_files(options.prefix);
    const auto library_roots = vendor_library_roots(options);
    // Never install an inappropriate loader into a cross-target or 32-bit tool.
    for (const auto& group : groups)
        if (!selected_group_path(group, options, library_roots).empty() &&
            (runtime_object(group.info) || (options.vendor && group.info.type == ET_DYN)) &&
            !native(group.info) && !options.skip_foreign)
            runtime_error(foreign_message(group.paths.front(), group.info));
    std::size_t count = 0;
    for (const auto& group : groups) {
        const auto path  = selected_group_path(group, options, library_roots);
        const auto& info = group.info;
        if (path.empty()) continue;
        if (!info.elf) {
            if (!interpreters_only) {
                if (options.prefix == options.system) normalize_ldd(group, options.system);
                normalize_script(group, options);
            }
            continue;
        }
        if (!runtime_object(info) || !native(info)) continue;
        if (interpreters_only) {
            if (!options.vendor && !info.interpreter.empty() &&
                info.interpreter != loader.string()) {
                patch_atomically(group.paths, {patchelf, "--set-interpreter", loader.string()});
                ++count;
            }
            continue;
        }
        std::vector<std::string> paths = {origin_path(options.prefix / "lib", path),
                                          origin_path(options.prefix / "lib64", path)};
        if (!options.vendor && !options.cxx_runtime.empty())
            paths.insert(paths.begin(), origin_path(options.cxx_runtime / "lib64", path));
        if (options.vendor) paths.push_back("$ORIGIN");
        for (const auto& entry : runtime_split(info.rpath)) {
            fs::path resolved;
            if (entry.rfind("$ORIGIN", 0) == 0)
                resolved = path.parent_path().string() + entry.substr(7);
            else if (entry.rfind("$"
                                 "{ORIGIN}",
                                 0) == 0)
                resolved = path.parent_path().string() + entry.substr(9);
            else if (fs::path(entry).is_absolute())
                resolved = entry;
            else
                continue;  // Includes unsafe CWD-dependent search entries.
            resolved     = absolute_path(resolved);
            bool scratch = false;
            for (const auto& part : resolved)
                if (part == ".tmp" || part == "stubs") scratch = true;
            if (!scratch && allowed(resolved, options.allowed_roots) &&
                (!options.vendor || within(resolved, options.prefix)))
                paths.push_back(origin_path(resolved, path));
        }
        for (const auto& directory : options.library_directories)
            if (!options.vendor || within(directory, options.prefix))
                paths.push_back(origin_path(directory, path));
        if (!options.vendor) {
            paths.push_back(origin_path(options.system / "lib", path));
            paths.push_back(origin_path(options.system / "lib64", path));
            for (const auto& directory : options.external_directories)
                paths.push_back(directory.string());
        }
        std::vector<std::string> command = {patchelf};
        if (!options.vendor) command.push_back("--force-rpath");
        command.insert(command.end(), {"--set-rpath", join_unique(paths)});
        if (!options.vendor) command.push_back("--no-default-lib");
        // RUNPATHs in dlopen'ed SDK plugins can suppress the executable's
        // inherited RPATH. Load the selected GNU ABI before any such plugin.
        if (!options.vendor && !options.cxx_runtime.empty() && !info.interpreter.empty() &&
            !glibc_name(info.soname))
            for (const std::string name : {"libstdc++.so.6", "libgcc_s.so.1"})
                if (std::find(info.needed.begin(), info.needed.end(), name) == info.needed.end())
                    command.insert(command.end(), {"--add-needed", name});
        if (!options.vendor && !info.interpreter.empty()) {
            command.push_back("--set-interpreter");
            command.push_back(loader.string());
        }
        patch_atomically(group.paths, command, options.vendor);
        ++count;
    }
    return count;
}

RuntimeAudit audit_runtime(const RuntimeOptions& raw_options) {
    const auto options       = prepare_runtime_options(raw_options);
    const auto loader        = runtime_loader(options.system);
    const auto library_roots = vendor_library_roots(options);
    RuntimeAudit audit;
    std::map<fs::path, RuntimeElfInfo> cache;
    std::error_code error;
    for (const auto& path : walk_files(options.prefix, true)) {
        if (fs::is_symlink(path, error) && fs::is_regular_file(path, error)) {
            if (options.vendor && !allowed(path, library_roots)) continue;
            const auto target = absolute_path(path);
            const auto info   = read_runtime_elf(target);
            if (!allowed(target, options.allowed_roots) && info.elf)
                audit.violations.push_back(path.string() +
                                           ": ELF symlink escapes Kez: " + target.string());
        }
    }
    const std::regex mapping_line(R"(^\s*(\S+)\s+=>\s+(/.*?)\s+\(0x[0-9a-fA-F]+\)\s*$)");
    for (const auto& group : scan_runtime_files(options.prefix)) {
        auto path        = selected_group_path(group, options, library_roots);
        const auto& info = group.info;
        if (!info.elf) continue;
        ++audit.elf_files;
        if (path.empty()) {
            audit.preserved_files.push_back(group.paths.front().string());
            if (runtime_object(info) && !native(info))
                audit.foreign_files.push_back(group.paths.front().string());
            continue;
        }
        ++audit.checked_files;
        if ((runtime_object(info) || (options.vendor && info.type == ET_DYN)) && !native(info)) {
            audit.foreign_files.push_back(path.string());
            if (!options.skip_foreign) audit.violations.push_back(foreign_message(path, info));
            continue;
        }
        if (!options.vendor && !info.interpreter.empty() &&
            absolute_path(info.interpreter) != absolute_path(loader))
            audit.violations.push_back(path.string() + ": foreign interpreter " + info.interpreter);
        const auto component = info.soname.empty() ? path.filename().string() : info.soname;
        if (glibc_name(component) && !within(path, options.system))
            audit.violations.push_back(path.string() + ": host glibc component");
        if (info.needed.empty()) continue;
        std::vector<std::string> command = {loader.string()};
        if (options.vendor) {
            // Probe against Kez without baking its runtime into an SDK library
            // that may also be loaded by a separate host executable.
            std::vector<std::string> directories;
            for (const auto& directory : options.library_directories)
                directories.push_back(directory.string());
            directories.push_back((options.system / "lib").string());
            directories.push_back((options.system / "lib64").string());
            for (const auto& directory : options.external_directories)
                directories.push_back(directory.string());
            command.insert(command.end(), {"--library-path", join_unique(directories)});
        }
        command.insert(command.end(), {"--list", path.string()});
        const auto result = run_process(command);
        // --list can return success after printing version errors. Its exit
        // status alone does not certify GLIBC/GLIBCXX/CXXABI compatibility.
        const bool version_error =
            result.output.find("no version information available") != std::string::npos ||
            (result.output.find("version `") != std::string::npos &&
             result.output.find("' not found") != std::string::npos);
        if (result.status != 0 || version_error) {
            audit.violations.push_back(path.string() + ": " + result.output);
            continue;
        }
        std::map<std::string, fs::path> mapping;
        std::istringstream lines(result.output);
        std::string line;
        while (std::getline(lines, line)) {
            std::smatch match;
            if (std::regex_search(line, match, mapping_line))
                mapping[match[1]] = absolute_path(match[2].str());
        }
        // Compiler families may expose several sonames as aliases of one host
        // OpenMP runtime. Distinct implementations in one closure are unsupported.
        std::set<fs::path> openmp_runtimes;
        const auto record_openmp = [&](const std::string& name, const fs::path& library) {
            for (const auto base : {"libgomp.so", "libomp.so", "libiomp5.so", "libiomp5_db.so",
                                    "libnvomp.so", "libpgmp.so"}) {
                if (name != base && name.rfind(std::string(base) + ".", 0) != 0) continue;
                const bool already_loaded = std::any_of(
                    openmp_runtimes.begin(), openmp_runtimes.end(), [&](const auto& existing) {
                        std::error_code status;
                        const bool same = fs::equivalent(existing, library, status);
                        if (status)
                            runtime_error("Cannot compare OpenMP runtimes: " + status.message());
                        return same;
                    });
                if (!already_loaded) openmp_runtimes.insert(absolute_path(library));
            }
        };
        record_openmp(component, path);
        for (const auto& [name, library] : mapping) record_openmp(name, library);
        if (openmp_runtimes.size() > 1) {
            std::string message = path.string() + ": multiple OpenMP runtimes in one closure:";
            for (const auto& library : openmp_runtimes) message += " " + library.string();
            audit.violations.push_back(std::move(message));
        }
        std::vector<std::pair<fs::path, bool>> pending = {
            {path, allowed(path, options.import_roots)}};
        std::set<std::pair<fs::path, bool>> visited;
        while (!pending.empty()) {
            const auto [current, imported] = pending.back();
            pending.pop_back();
            if (!visited.insert({current, imported}).second) continue;
            if (!cache.count(current)) cache[current] = read_runtime_elf(current);
            for (const auto& name : cache[current].needed) {
                auto found = mapping.find(name);
                fs::path dependency;
                if (found != mapping.end())
                    dependency = found->second;
                else if (name == loader.filename())
                    dependency = absolute_path(loader);
                else {
                    // The loader lists an inode only once, even when DT_NEEDED
                    // references it through several filename aliases. Recover
                    // aliases beside listed libraries without accepting a new
                    // object that the loader did not actually load.
                    for (const auto& [loaded_name, loaded] : mapping) {
                        const auto alias = loaded.parent_path() / name;
                        if (fs::equivalent(alias, loaded, error)) {
                            dependency = loaded;
                            break;
                        }
                        error.clear();
                    }
                }
                if (dependency.empty()) {
                    audit.violations.push_back(path.string() + ": unresolved " + name +
                                               " required by " + current.string());
                    continue;
                }
                const bool private_library = allowed(dependency, options.allowed_roots);
                if (!options.cxx_runtime.empty() &&
                    (name == "libstdc++.so.6" || name == "libgcc_s.so.1") &&
                    !within(dependency, options.cxx_runtime)) {
                    audit.violations.push_back(
                        path.string() +
                        ": incompatible GNU runtime selection: " + dependency.string());
                    continue;
                }
                const bool boundary =
                    allowed(dependency, options.import_roots) ||
                    std::any_of(options.external_libraries.begin(),
                                options.external_libraries.end(), [&](const auto& root) {
                                    return name == root || name.rfind(root + ".", 0) == 0;
                                });
                if (glibc_name(fs::path(name).filename().string()) &&
                    !within(dependency, options.system)) {
                    audit.violations.push_back(path.string() + ": host glibc component " +
                                               dependency.string());
                    continue;
                }
                if (!private_library && !imported && !boundary) {
                    audit.violations.push_back(path.string() + ": undeclared host dependency " +
                                               name + " from " + current.string() + ": " +
                                               dependency.string());
                    continue;
                }
                pending.emplace_back(dependency, imported || boundary);
            }
        }
    }
    std::sort(audit.violations.begin(), audit.violations.end());
    audit.violations.erase(std::unique(audit.violations.begin(), audit.violations.end()),
                           audit.violations.end());
    return audit;
}

void add_runtime_rpath(const fs::path& object, const fs::path& system,
                       const std::vector<std::string>& directories, bool prepend) {
    const auto path = absolute_path(object);
    const auto info = read_runtime_elf(path);
    if (!runtime_object(info) || !native(info))
        runtime_error("Not a native dynamic ELF: " + path.string());
    std::vector<std::string> paths;
    for (const auto& entry : runtime_split(info.rpath))
        if (entry.find("/.tmp/source") == std::string::npos) paths.push_back(entry);
    if (prepend)
        paths.insert(paths.begin(), directories.begin(), directories.end());
    else
        paths.insert(paths.end(), directories.begin(), directories.end());
    patch_atomically({path},
                     {(system / "bin/patchelf").string(), "--set-rpath", join_unique(paths)});
}

std::size_t drop_runtime_libtool_archives(const fs::path& prefix) {
    if (const char* keep = std::getenv("KEZ_KEEP_LIBTOOL_ARCHIVES"); keep && *keep) return 0;
    std::error_code error;
    if (!fs::is_directory(prefix, error)) return 0;
    std::size_t count = 0;
    for (const auto& path : walk_files(prefix))
        if (path.extension() == ".la") {
            if (!fs::remove(path, error) || error)
                runtime_error("Cannot remove libtool archive: " + path.string());
            ++count;
        }
    return count;
}

void configure_runtime_cache(const fs::path& system) {
    std::error_code error;
    fs::create_directories(system / "etc", error);
    if (error) runtime_error("Cannot create private loader configuration: " + error.message());
    fs::create_directories(system / "share", error);
    if (error) runtime_error("Cannot create private runtime data directory: " + error.message());
    for (const auto& entry :
         std::vector<std::pair<fs::path, fs::path>> {{"share/zoneinfo", "/usr/share/zoneinfo"},
                                                     {"etc/localtime", "/etc/localtime"},
                                                     {"lib/locale", "/usr/lib/locale"}}) {
        const auto target = system / entry.first;
        if (!fs::exists(target, error) && !fs::is_symlink(target, error)) {
            fs::create_symlink(entry.second, target, error);
            if (error) runtime_error("Cannot configure runtime data: " + error.message());
        }
    }
    {
        std::ofstream output(system / "etc/ld.so.conf");
        output << system.string() << "/lib\n"
               << system.string()
               << "/lib64\ninclude /etc/ld.so.conf\n/usr/lib64\n/lib64\n/usr/lib\n/lib\n";
        if (!output) runtime_error("Cannot write private loader configuration");
    }
    // Select the cache explicitly even while relocating a binary built for a
    // different prefix. Imported host directories are scanned without changing
    // their SONAME symlinks.
    checked_execute({(system / "sbin/ldconfig").string(), "-X", "-C",
                     (system / "etc/ld.so.cache").string(), "-f",
                     (system / "etc/ld.so.conf").string()});
}

std::vector<std::string> runtime_external_libraries(const std::string& name) {
    if (name == "rdma-core")
        return {"libibverbs.so", "librdmacm.so", "libmlx5.so",
                "libefa.so",     "libibumad.so", "libibmad.so"};
    if (name == "gdrcopy") return {"libgdrapi.so"};
    if (name == "slurm") return {"libslurm.so", "libpmi.so", "libpmi2.so"};
    if (name == "hcoll" || name == "hpcx-hcoll") return {"libhcoll.so"};
    runtime_error("Unknown external runtime boundary: " + name);
}

int run_runtime_cli(const std::vector<std::string>& arguments) {
    const int compiler = run_compiler_cli(arguments);
    if (compiler >= 0) return compiler;
    const int compatibility = run_compatibility_cli(arguments);
    if (compatibility >= 0) return compatibility;
    if (arguments.empty() || arguments[0] == "--help") {
        std::cout
            << "Usage: kez_runtime "
               "<finalize|normalize|audit|revalidate|preflight|check-profile|configure-compiler|"
               "materialize-python|check-fortran|configure-gnu|configure-cuda|compiler-env|"
               "interpreters|add-rpath|drop-libtool|cache|scan|inspect>"
               " <prefix> [--system ROOT] [--allow-root ROOT] [--library-directory DIR]"
               " [--external NAME] [--external-directory DIR] [--external-library SONAME]"
               " [--import-root ROOT] [--cxx-runtime-root ROOT] [--profile-root ROOT]"
               " [--vendor-library FILE]"
               " [--vendor] [--skip-foreign] [--json] [--report FILE]\n";
        return 0;
    }
    if (arguments.size() < 2) runtime_error("A runtime prefix or object is required");
    const auto action = arguments[0];
    RuntimeOptions options;
    options.prefix = arguments[1];
    if (const char* value = std::getenv("KEZ_SYSTEM")) options.system = value;
    bool json = false, prepend = false, drop = false;
    fs::path report;
    std::vector<std::string> rpath;
    for (std::size_t index = 2; index < arguments.size(); ++index) {
        const auto& argument = arguments[index];
        if (argument == "--json") {
            json = true;
            continue;
        }
        if (argument == "--no-default-externals") {
            options.external_libraries.clear();
            continue;
        }
        if (argument == "--skip-foreign") {
            options.skip_foreign = true;
            continue;
        }
        if (argument == "--vendor") {
            options.vendor = true;
            continue;
        }
        if (argument == "--prepend") {
            prepend = true;
            continue;
        }
        if (argument == "--drop-libtool-archives") {
            drop = true;
            continue;
        }
        if (++index >= arguments.size()) runtime_error("Missing value for " + argument);
        const auto& value = arguments[index];
        if (argument == "--system")
            options.system = value;
        else if (argument == "--allow-root")
            options.allowed_roots.push_back(value);
        else if (argument == "--library-directory")
            options.library_directories.push_back(value);
        else if (argument == "--vendor-library")
            options.vendor_libraries.push_back(value);
        else if (argument == "--cxx-runtime-root")
            options.cxx_runtime = value;
        else if (argument == "--profile-root")
            options.profile_root = value;
        else if (argument == "--external-directory")
            options.external_directories.push_back(value);
        else if (argument == "--import-root")
            options.import_roots.push_back(value);
        else if (argument == "--external-library")
            options.external_libraries.push_back(value);
        else if (argument == "--external") {
            const auto names = runtime_external_libraries(value);
            options.external_libraries.insert(options.external_libraries.end(), names.begin(),
                                              names.end());
        } else if (argument == "--report")
            report = value;
        else if (argument == "--rpath") {
            const auto names = runtime_split(value);
            rpath.insert(rpath.end(), names.begin(), names.end());
        } else
            runtime_error("Unknown runtime option: " + argument);
    }
    if (action == "inspect") {
        std::cout << json_elf(read_runtime_elf(options.prefix)) << '\n';
        return 0;
    }
    if (action == "loader") {
        std::cout << json_string(runtime_loader(absolute_path(options.prefix)).string()) << '\n';
        return 0;
    }
    if (action == "scan") {
        std::cout << '[';
        bool first = true;
        for (const auto& group : scan_runtime_files(absolute_path(options.prefix))) {
            if (!first) std::cout << ',';
            first = false;
            std::vector<std::string> paths;
            for (const auto& path : group.paths) paths.push_back(path.string());
            std::cout << "{\"paths\":" << json_strings(paths) << ",\"elf\":" << json_elf(group.info)
                      << '}';
        }
        std::cout << "]\n";
        return 0;
    }
    if (action == "drop-libtool") {
        const auto count = drop_runtime_libtool_archives(options.prefix);
        if (count) INFO("Removed " + std::to_string(count) + " libtool archives");
        return 0;
    }
    if (options.system.empty()) runtime_error("--system or KEZ_SYSTEM is required");
    options.system = absolute_path(options.system);
    if (action == "cache") {
        configure_runtime_cache(options.system);
        return 0;
    }
    if (action == "add-rpath") {
        const int lock = lock_runtime_prefix(options.prefix);
        add_runtime_rpath(options.prefix, options.system, rpath, prepend);
        close(lock);
        return 0;
    }
    if (action != "normalize" && action != "finalize" && action != "audit" &&
        action != "revalidate" && action != "interpreters")
        runtime_error("Unknown runtime action: " + action);
    const int lock = action == "audit" ? -1 : lock_runtime_prefix(options.prefix);
    if (action != "revalidate" && !options.profile_root.empty())
        runtime_profile_identity(options.profile_root, options.system, options.cxx_runtime, false);
    if (drop) {
        if (options.vendor) {
            // Tool-private libtool metadata may be used by upstream launchers.
            // Only remove archives exposed to downstream Kez links.
            const auto prepared = prepare_runtime_options(options);
            for (const auto& root : vendor_library_roots(prepared))
                drop_runtime_libtool_archives(root);
        } else {
            drop_runtime_libtool_archives(options.prefix);
        }
    }
    std::size_t patched = 0;
    if (action != "audit") patched = normalize_runtime(options, action == "interpreters");
    if (action == "normalize" || action == "interpreters") {
        if (json)
            std::cout << "{\"patched_files\":" << patched << "}\n";
        else
            INFO("Normalized " + std::to_string(patched) + " ELF objects under " +
                 options.prefix.string());
        if (lock >= 0) close(lock);
        return 0;
    }
    const auto result   = audit_runtime(options);
    const auto document = json_audit(result);
    if (!report.empty()) {
        std::ofstream output(report);
        output << document << '\n';
        if (!output) runtime_error("Cannot write runtime report: " + report.string());
    }
    if (json)
        std::cout << document << '\n';
    else {
        if (action == "finalize") INFO("Normalized " + std::to_string(patched) + " ELF objects");
        if (!result.preserved_files.empty())
            INFO("Preserved " + std::to_string(result.preserved_files.size()) +
                 " vendor tool/asset ELF objects (" + std::to_string(result.foreign_files.size()) +
                 " foreign targets)");
        if (!options.vendor)
            for (const auto& path : result.foreign_files)
                WARNING("Foreign dynamic object: " + path);
        for (const auto& violation : result.violations) ERROR(violation);
        if (result.violations.empty())
            SUCCESS("Runtime closure passed: " + std::to_string(result.checked_files) +
                    " checked ELF objects of " + std::to_string(result.elf_files));
    }
    if (result.violations.empty() && !options.vendor &&
        (!options.profile_root.empty() || action == "revalidate"))
        runtime_profile_identity(
            options.profile_root.empty() ? options.prefix : options.profile_root, options.system,
            options.cxx_runtime, true, action == "revalidate");
    if (lock >= 0) close(lock);
    return result.violations.empty() ? 0 : EXIT_FAILURE;
}
