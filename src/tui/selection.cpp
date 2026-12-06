#include <algorithm>
#include <cctype>
#include <database/database.hpp>
#include <rebuild/rebuild.hpp>
#include <tui/selection.hpp>
#include <utils/bash_utils.hpp>
#include <utils/file_utils.hpp>

namespace tui {
    namespace {
        void unique_value(std::vector<std::string>& values, const std::string& value) {
            if (!value.empty() && std::find(values.begin(), values.end(), value) == values.end())
                values.push_back(value);
        }

        std::vector<std::string> installed_compilers(const std::filesystem::path& compilers,
                                                     const std::filesystem::path& vendors) {
            std::vector<std::string> values;
            const auto database = get_env_var("KEZ_DB");
            for (const auto& name : directories(database)) {
                const auto config = get_db_config(name);
                if ((config->type != PackageType::Compiler &&
                     config->type != PackageType::Vendor) ||
                    !find_property(*config, "c") || !find_property(*config, "cxx"))
                    continue;
                std::string parent = name;
                if (const auto property = find_property(*config, "parent"))
                    if (const auto value = std::get_if<std::string>(&property->data))
                        parent = *value;
                const auto& root = config->type == PackageType::Compiler ? compilers : vendors;
                const auto stem  = parent + "-";
                for (const auto& directory : directories(root)) {
                    if (directory.rfind(stem, 0) != 0 || directory.size() == stem.size()) continue;
                    const auto installed = load_installed_packages(root / directory);
                    if (std::find(installed.begin(), installed.end(), name) == installed.end() &&
                        std::find(installed.begin(), installed.end(), parent) == installed.end())
                        continue;
                    unique_value(values, name + "@" + directory.substr(stem.size()));
                }
            }
            std::sort(values.begin(), values.end());
            return values;
        }

        std::string folded(std::string value) {
            for (char& c : value) c = std::tolower(static_cast<unsigned char>(c));
            return value;
        }
    }  // namespace

    std::vector<std::string> selection_values(const Field& field, const std::string& package,
                                              const std::filesystem::path& compilers,
                                              const std::filesystem::path& vendors) {
        std::vector<std::string> values;
        switch (field.kind) {
            case FieldKind::Version:
                for (const auto& config : get_all_db_configs(package))
                    if (config->source)
                        for (const auto& release : config->source->releases)
                            unique_value(values, release.version);
                break;
            case FieldKind::Compiler:
                values.push_back("system");
                for (const auto& compiler : installed_compilers(compilers, vendors))
                    unique_value(values, compiler);
                break;
            case FieldKind::Runtime:
                values = {"auto", "system"};
                for (const auto& directory : directories(compilers)) {
                    if (directory.rfind("gcc-", 0) != 0 || directory.size() == 4) continue;
                    const auto root      = compilers / directory;
                    const auto installed = load_installed_packages(root);
                    if (std::find(installed.begin(), installed.end(), "gcc") == installed.end() ||
                        !fs_regular_file(root / "gcc/bin/gcc") ||
                        !fs_regular_file(root / "gcc/lib64/libstdc++.so.6") ||
                        !fs_regular_file(root / "gcc/lib64/libgcc_s.so.1"))
                        continue;
                    unique_value(values, "gcc@" + directory.substr(4));
                }
                break;
            case FieldKind::Implementation:
                for (const auto& implementation : get_db_config(field.key)->implementations)
                    unique_value(values, implementation);
                break;
            default: return {};
        }
        const auto current = node_at(field.node, field.key);
        if (current.IsScalar()) unique_value(values, current.Scalar());
        return values;
    }

    std::vector<std::size_t> filter_selections(const std::vector<std::string>& values,
                                               const std::string& query) {
        std::vector<std::size_t> result;
        const auto match = folded(query);
        for (std::size_t i = 0; i < values.size(); ++i)
            if (folded(values[i]).find(match) != std::string::npos) result.push_back(i);
        return result;
    }
}  // namespace tui
