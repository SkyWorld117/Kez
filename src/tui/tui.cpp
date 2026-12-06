#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cli/cli_utils.hpp>
#include <cli/commands.hpp>
#include <cstdlib>
#include <database/database.hpp>
#include <fstream>
#include <iostream>
#include <map>
#include <rebuild/rebuild.hpp>
#include <sstream>
#include <tui/build_output.hpp>
#include <tui/jobs.hpp>
#include <tui/model.hpp>
#include <tui/selection.hpp>
#include <tui/terminal.hpp>
#include <tui/tui.hpp>
#include <uconf_generator/uconf_generator.hpp>
#include <utils/bash_utils.hpp>
#include <utils/colored_io.hpp>
#include <utils/file_utils.hpp>
#include <utils/string_utils.hpp>
#include <utils/yaml_utils.hpp>

namespace tui { namespace {
    enum class Input { Normal, Command, Search, Edit, Confirm, Choice };
    struct Interface {
        Workspace workspace = Workspace::Environments;
        Input input         = Input::Normal;
        std::filesystem::path applications, directory, settings_file;
        Appearance appearance;
        std::vector<std::string> environments, packages, history;
        std::map<std::string, std::vector<std::string>> installed, stacks;
        std::map<std::string, PackageConfigPtr> metadata;
        Configuration configuration;
        std::vector<Job> jobs;
        std::string target, compiler = "system", search, buffer, completion_prefix;
        std::string message = "Press : for commands, Space for workspace shortcuts, ? for help.";
        std::string log_package;
        std::vector<std::string> pending;
        std::size_t env_cursor = 0, pkg_cursor = 0, job_cursor = 0, history_cursor = 0;
        std::size_t settings_cursor = 1;
        std::size_t offset = 0, max_scroll = 0;
        std::size_t completion_cursor = 0;
        int focus                     = 0;
        bool leader = false, quit = false, completing = false, pending_g = false;
        bool build_log = false, progress_view = false;
        Field editing;
        std::vector<std::string> choices;
        std::string choice_filter;
        std::size_t choice_cursor = 0;
        bool choice_search        = false;
    };

    Interface* active_interface = nullptr;
    pid_t interface_owner       = -1;

    /** @brief Cancel work before removing scratch files, including on a fatal frontend exit. */
    void close_interface() {
        if (!active_interface || interface_owner != getpid()) return;
        auto* interface  = active_interface;
        active_interface = nullptr;
        for (auto& job : interface->jobs) finish_job(job);
        close_terminal();
        remove_job_directory();
    }

    bool contains(const std::vector<std::string>& values, const std::string& value) {
        return std::find(values.begin(), values.end(), value) != values.end();
    }

    Configuration& current(Interface& interface) { return interface.configuration; }
    /** @brief Rebind the editor's YAML handle without assigning into the referenced configuration. */
    void set_editing(Interface& s, const Field& field) {
        s.editing.name        = field.name;
        s.editing.description = field.description;
        s.editing.node.reset(field.node);
        s.editing.key  = field.key;
        s.editing.kind = field.kind;
    }
    std::size_t& scroll(Interface& interface) {
        return interface.workspace == Workspace::Packages ? current(interface).scroll
                                                          : interface.offset;
    }

    void reset_current(Interface& s) {
        for (auto& job : s.jobs) {
            if (job.target == s.target && job.revision == current(s).revision &&
                (job.kind == JobKind::Configure || job.kind == JobKind::Read ||
                 job.kind == JobKind::Plan))
                stop_job(job);
        }
        reset_configuration(current(s));
        set_editing(s, Field {});
    }

    void refresh(Interface& s) {
        s.environments = directories(s.applications);
        if (!s.target.empty() && !contains(s.environments, s.target)) {
            reset_current(s);
            s.target.clear();
        }
        const auto settings = std::filesystem::path(get_env_var("KEZ_WORKDIR")) / "config.yaml";
        s.compiler          = "system";
        if (fs_regular_file(settings)) {
            const auto document = load_yaml_file(settings);
            const auto compiler = node_at(node_at(document, "settings"), "default_compiler");
            if (compiler.IsScalar()) s.compiler = compiler.Scalar();
        }
        s.installed.clear();
        for (const auto& env : s.environments)
            s.installed[env] = load_installed_packages(s.applications / env);
        for (const std::string category : {"compilers", "mpis", "vendors"})
            s.stacks[category] = directories(configured_work_path(category));
        s.stacks["utilities"] = load_installed_packages(configured_work_path("utilities"));
        s.packages            = directories(get_env_var("KEZ_DB"));
        s.metadata.clear();
        clear_db_cache();
        for (const auto& name : s.packages) s.metadata[name] = get_db_config(name);
        if (s.env_cursor >= s.environments.size()) s.env_cursor = 0;
        if (s.pkg_cursor >= s.packages.size()) s.pkg_cursor = 0;
        current(s).planned_revision = 0;
    }

    std::vector<std::string> visible_packages(const Interface& s) {
        std::vector<std::string> result;
        for (const auto& name : s.packages) {
            const auto& config = s.metadata.at(name);
            if (name.find(s.search) != std::string::npos ||
                config->description.value_or("").find(s.search) != std::string::npos)
                result.push_back(name);
        }
        return result;
    }

    bool running(const Interface& s, const std::string& target = "") {
        return std::any_of(s.jobs.begin(), s.jobs.end(), [&](const Job& job) {
            return job.status < 0 && (target.empty() || job.target == target);
        });
    }

    Job new_job(Interface& s, JobKind kind, const std::string& target, const std::string& label) {
        Job job;
        job.kind        = kind;
        job.target      = target;
        job.label       = label;
        const auto stem = s.directory / std::to_string(s.jobs.size() + 1);
        job.log         = stem.string() + ".log";
        job.config      = stem.string() + ".yaml";
        job.prefix_file = stem.string() + ".prefix";
        job.revision    = current(s).revision;
        return job;
    }

    void generate(Interface& s, const std::string& target, bool review = false) {
        auto& configuration = current(s);
        if (configuration.busy) {
            s.message = "This configuration is being prepared; other workspaces remain available.";
            return;
        }
        if (configuration.roots.empty()) {
            s.message = "Select packages with x or :pkg NAME first.";
            return;
        }
        Job job              = new_job(s, JobKind::Configure, target, "Generate configuration");
        job.review_after     = review;
        const auto roots     = configuration.roots;
        const auto versions  = configuration.versions;
        const auto providers = configuration.providers;
        const auto previous  = YAML::Clone(configuration.config);
        const auto compiler  = s.compiler;
        const auto output    = job.config;
        start_job(job, [=] {
            clear_db_cache();
            YAML::Node config = gen_user_config(roots, false, compiler, versions, providers);
            preserve_values(config, previous);
            write_yaml_atomic(config, output.string());
        });
        s.jobs.push_back(job);
        configuration.busy = true;
        s.message = "Resolving configuration in job " + std::to_string(s.jobs.size()) + ".";
    }

    void plan(Interface& s, const std::string& target) {
        auto& configuration = current(s);
        configuration.panel = 2;
        if (configuration.busy) {
            s.message = "Preparation is already running; see :builds.";
            return;
        }
        if (configuration.needs_generation || !configuration.config.IsMap()) {
            generate(s, target, true);
            return;
        }
        configuration.planned_revision = 0;
        configuration.plan.clear();
        if (target.empty()) {
            const auto providers =
                node_at(node_at(configuration.config, "recipe"), "abstract_packages");
            for (const auto& name : user_config_targets(configuration.config)) {
                const auto selected = node_at(providers, name);
                if (get_db_config(selected.IsScalar() ? selected.Scalar() : name)->type !=
                    PackageType::Package)
                    continue;
                s.message =
                    "Select a target environment with :use NAME; create one with :env create NAME.";
                configuration.plan = s.message;
                return;
            }
        }
        Job job                = new_job(s, JobKind::Plan, target, "Review installation plan");
        const auto config      = YAML::Clone(configuration.config);
        const auto snapshot    = job.config;
        const auto prefix_file = job.prefix_file;
        start_job(job, [=] {
            clear_db_cache();
            write_yaml_atomic(config, snapshot.string());
            const auto prefix = installation_prefix(config, target, false);
            write_file(prefix_file, prefix.string());
            execute_install({"--read", snapshot.string(), "--env", target, "--dry-run"});
        });
        s.jobs.push_back(job);
        configuration.busy = true;
        s.message = "Preparing the command plan in job " + std::to_string(s.jobs.size()) + ".";
    }

    bool poll_jobs(Interface& s) {
        std::vector<std::string> review;
        bool refresh_needed = false;
        bool updated        = false;
        for (std::size_t index = 0; index < s.jobs.size(); ++index) {
            auto& job = s.jobs[index];
            if (!poll_job(job)) continue;
            updated             = true;
            auto& configuration = current(s);
            const bool active   = job.target == s.target && job.revision == configuration.revision;
            if (active && (job.kind == JobKind::Configure || job.kind == JobKind::Read ||
                           job.kind == JobKind::Plan))
                configuration.busy = false;
            s.message = "Job " + std::to_string(index + 1) +
                        (job.cancelled ? " cancelled."
                         : job.status  ? " failed; see :builds for the error log."
                                       : " completed.");
            if (job.kind == JobKind::Install || job.kind == JobKind::Environment) {
                refresh_needed                 = true;
                configuration.planned_revision = 0;
            }
            if (job.status && !job.cancelled && active) {
                if (s.workspace != Workspace::Builds) {
                    s.job_cursor = index;
                    s.log_package.clear();
                    s.offset = 0;
                }
                if (job.kind == JobKind::Plan) {
                    configuration.plan             = read_file(job.log.string());
                    configuration.planned_revision = 0;
                }
            }
            if (job.status || !active) continue;
            if (job.kind == JobKind::Configure || job.kind == JobKind::Read) {
                configuration.config = cached_yaml_load(job.config);
                configuration.roots =
                    configuration.config["recipe"]["targets"].as<std::vector<std::string>>();
                const YAML::Node packages = configuration.config["kez"];
                if (!node_at(packages, configuration.package).IsMap()) {
                    configuration.package = packages.begin()->first.Scalar();
                    for (const auto& root : configuration.roots) {
                        if (node_at(packages, root).IsMap()) {
                            configuration.package = root;
                            break;
                        }
                    }
                }
                if (job.kind == JobKind::Read) {
                    configuration.versions.clear();
                    configuration.providers.clear();
                    for (const auto& package : packages) {
                        if (package.second["version"].IsScalar())
                            configuration.versions[package.first.Scalar()] =
                                package.second["version"].Scalar();
                    }
                    for (const auto& provider : configuration.config["recipe"]["abstract_packages"])
                        configuration.providers[provider.first.Scalar()] = provider.second.Scalar();
                }
                configuration.needs_generation = false;
                if (job.review_after) review.push_back(job.target);
            } else if (job.kind == JobKind::Plan) {
                configuration.plan             = read_file(job.log.string());
                configuration.prefix           = read_file(job.prefix_file.string());
                configuration.planned_revision = job.revision;
                s.message = "Plan ready. Inspect with j/k; :install requests confirmation.";
            }
        }
        if (refresh_needed) refresh(s);
        for (const auto& target : review) plan(s, target);
        return updated;
    }

    void confirm(Interface& s, const std::vector<std::string>& action,
                 const std::string& description) {
        s.pending = action;
        s.input   = Input::Confirm;
        s.message = description;
    }

    void install(Interface& s) {
        auto& configuration = current(s);
        if (configuration.busy || !configuration.config.IsMap() || configuration.needs_generation ||
            configuration.planned_revision != configuration.revision) {
            s.message = "Review a current :plan before installation.";
            return;
        }
        if (running(s, s.target)) {
            s.message = "A job is already running for this target.";
            return;
        }
        const auto target = s.target;
        const auto config = YAML::Clone(configuration.config);
        Job job = new_job(s, JobKind::Install, target, "Install " + join(configuration.roots));
        const auto snapshot = job.config;
        start_job(job, [=] {
            clear_db_cache();
            write_yaml_atomic(config, snapshot.string());
            execute_install({"--read", snapshot.string(), "--env", target});
        });
        job.prefix = configuration.prefix;
        s.jobs.push_back(job);
        configuration.planned_revision = 0;
        s.workspace                    = Workspace::Builds;
        s.build_log                    = false;
        s.focus                        = 0;
        s.job_cursor                   = s.jobs.size() - 1;
        scroll(s)                      = 0;
        s.message = "Build started. :env and :pkg remain available; :stop cancels this job.";
    }

    /** @brief Select or clear the application target, discarding inputs when it changes. */
    void change_target(Interface& s, std::string target) {
        if (!target.empty()) {
            refresh(s);
            if (!contains(s.environments, target) || !valid_environment_name(target)) {
                s.message = "Unknown application environment: " + target;
                return;
            }
        }
        if (s.target != target) reset_current(s);
        s.target = target;
        s.message =
            target.empty()
                ? "Build target cleared. Compiler, MPI and vendor packages need no environment."
                : "Build target: " + target + ". Use :pkg NAME to configure an installation.";
    }

    void switch_workspace(Interface& s, Workspace workspace) {
        if (workspace == Workspace::Environments || workspace == Workspace::Packages) refresh(s);
        s.workspace = workspace;
        if (workspace == Workspace::Builds) s.build_log = false;
        s.focus     = 0;
        scroll(s)   = 0;
        s.leader    = false;
        s.pending_g = false;
        s.message   = "Press : for commands, Space for workspace shortcuts, ? for help.";
    }

    void open_settings(Interface& s) {
        s.appearance         = load_appearance(s.settings_file);
        const auto* selected = find_theme(s.appearance.theme);
        s.settings_cursor    = 1 + static_cast<std::size_t>(selected - themes().data());
        switch_workspace(s, Workspace::Settings);
        s.focus = 0;
        s.message.clear();
    }

    void apply_appearance(Interface& s, const Appearance& appearance) {
        save_appearance(appearance, s.settings_file);
        if (s.workspace == Workspace::Settings && appearance.theme != s.appearance.theme)
            s.settings_cursor =
                1 + static_cast<std::size_t>(find_theme(appearance.theme) - themes().data());
        s.appearance = appearance;
        s.message    = "Appearance saved: " + std::string(find_theme(appearance.theme)->name) +
                       "; background " + (appearance.background ? "on." : "off.");
    }

    void toggle_background(Interface& s) {
        auto appearance       = s.appearance;
        appearance.background = !appearance.background;
        apply_appearance(s, appearance);
    }

    void open_choice(Interface& s, const Field& field) {
        s.choices = selection_values(field, current(s).package, configured_work_path("compilers"),
                                     configured_work_path("vendors"));
        if (s.choices.empty()) {
            s.message = "No available choices for " + field.name + ".";
            return;
        }
        set_editing(s, field);
        s.choice_filter.clear();
        s.choice_cursor     = 0;
        const auto selected = node_at(field.node, field.key);
        if (selected.IsScalar()) {
            const auto found = std::find(s.choices.begin(), s.choices.end(), selected.Scalar());
            if (found != s.choices.end()) s.choice_cursor = found - s.choices.begin();
        }
        s.choice_search    = false;
        s.pending_g        = false;
        s.input            = Input::Choice;
        s.focus            = 1;
        current(s).panel   = 0;
        const auto entries = fields(current(s).config, current(s).package);
        for (std::size_t i = 0; i < entries.size(); ++i)
            if (entries[i].kind == field.kind && entries[i].key == field.key) {
                current(s).cursor = i;
                break;
            }
        s.buffer.clear();
        s.message.clear();
    }

    void command(Interface& s, const std::string& input) {
        std::vector<std::string> words;
        if (!split_command(input, words, s.message) || words.empty()) return;
        const auto name  = canonical_command(words[0]);
        const auto count = words.size();
        if (name == "settings") {
            if (count == 1)
                open_settings(s);
            else if (count == 3 && words[1] == "theme") {
                if (!find_theme(words[2])) {
                    s.message = "Unknown theme. Open :settings to choose a bundled theme.";
                    return;
                }
                auto appearance  = s.appearance;
                appearance.theme = words[2];
                apply_appearance(s, appearance);
            } else if (count == 3 && words[1] == "background" &&
                       (words[2] == "on" || words[2] == "off")) {
                auto appearance       = s.appearance;
                appearance.background = words[2] == "on";
                apply_appearance(s, appearance);
            } else if (count == 2 && words[1] == "background")
                toggle_background(s);
            else if (count == 2 && words[1] == "reset")
                apply_appearance(s, Appearance {});
            else
                s.message = "Usage: :settings [theme NAME | background on/off | reset]";
            return;
        }
        if ((name == "env" && count <= 2) || (name == "pkg" && count == 1) ||
            (name == "builds" && count == 1) || (name == "help" && count == 1)) {
            switch_workspace(s, name == "env"      ? Workspace::Environments
                                : name == "pkg"    ? Workspace::Packages
                                : name == "builds" ? Workspace::Builds
                                                   : Workspace::Help);
            if (name == "env" && count == 2) {
                auto found = std::find(s.environments.begin(), s.environments.end(), words[1]);
                if (found == s.environments.end()) {
                    s.message = "Unknown environment: " + words[1];
                    return;
                }
                s.env_cursor = found - s.environments.begin();
            }
        } else if (name == "use" && count <= 2)
            change_target(s, count == 2 ? words[1] : "");
        else if (name == "unuse" && count == 1)
            change_target(s, "");
        else if (name == "pkg" && count > 1) {
            refresh(s);
            for (std::size_t i = 1; i < count; ++i) {
                if (!contains(s.packages, words[i])) {
                    s.message = "Unknown package: " + words[i];
                    return;
                }
            }
            reset_current(s);
            auto& configuration = current(s);
            configuration.roots.assign(words.begin() + 1, words.end());
            std::sort(configuration.roots.begin(), configuration.roots.end());
            configuration.roots.erase(
                std::unique(configuration.roots.begin(), configuration.roots.end()),
                configuration.roots.end());
            configuration.package = words[1];
            s.search.clear();
            s.pkg_cursor =
                std::find(s.packages.begin(), s.packages.end(), words[1]) - s.packages.begin();
            changed(configuration);
            configuration.needs_generation = true;
            switch_workspace(s, Workspace::Packages);
            generate(s, s.target);
        } else if (name == "plan" && count == 1) {
            switch_workspace(s, Workspace::Packages);
            s.focus   = 1;
            scroll(s) = 0;
            plan(s, s.target);
        } else if (name == "yaml" && count == 1) {
            switch_workspace(s, Workspace::Packages);
            current(s).panel = 3;
            s.focus          = 1;
            scroll(s)        = 0;
        } else if (name == "config" && count == 2) {
            auto& configuration     = current(s);
            const YAML::Node config = configuration.config;
            if (!config.IsMap() || !node_at(node_at(config, "kez"), words[1]).IsMap()) {
                s.message = "That package is absent from this configuration.";
                return;
            }
            configuration.package = words[1];
            configuration.cursor  = 0;
            configuration.panel   = 0;
            s.workspace           = Workspace::Packages;
            s.focus               = 1;
        } else if (name == "provider" && (count == 2 || count == 3)) {
            auto& configuration = current(s);
            if (configuration.busy) {
                s.message = "Wait for this configuration's preparation job.";
                return;
            }
            if (!s.metadata.count(words[1]) ||
                s.metadata[words[1]]->type != PackageType::Abstract ||
                (count == 3 && !contains(s.metadata[words[1]]->implementations, words[2]))) {
                s.message = "Choose an implementation declared by the abstract package.";
                return;
            }
            if (count == 2) {
                if (configuration.roots.empty()) {
                    s.message = "Select package roots with :pkg NAME before selecting a provider.";
                    return;
                }
                s.workspace = Workspace::Packages;
                open_choice(s,
                            {"implementation/" + words[1], "Choose a declared implementation.",
                             node_at(node_at(configuration.config, "recipe"), "abstract_packages"),
                             words[1], FieldKind::Implementation});
                return;
            }
            configuration.providers[words[1]] = words[2];
            changed(configuration);
            configuration.needs_generation = true;
            generate(s, s.target);
        } else if (name == "write" || name == "write!" || name == "wq" || name == "wq!") {
            if (count != 2) {
                s.message = "Usage: :" + words[0] + " PATH";
                return;
            }
            auto& configuration = current(s);
            if (!configuration.config.IsMap() || configuration.needs_generation ||
                configuration.busy) {
                s.message = "Generate this configuration before saving it.";
                return;
            }
            if (fs_exists(words[1]) && name.back() != '!') {
                s.message = "File exists; :write! PATH explicitly replaces it.";
                return;
            }
            write_yaml_atomic(configuration.config, words[1]);
            s.message = "Configuration written to " + words[1] + ".";
            if (name == "wq" || name == "wq!") s.quit = true;
        } else if (name == "read" && count == 2) {
            auto& configuration = current(s);
            if (configuration.busy) {
                s.message = "Wait for this configuration's preparation job.";
                return;
            }
            Job job         = new_job(s, JobKind::Read, s.target, "Read configuration");
            const auto path = words[1], target = s.target;
            const auto output = job.config;
            start_job(job, [=] {
                clear_db_cache();
                const auto config = load_yaml_file(path);
                const auto prefix = installation_prefix(config, target, false);
                static_cast<void>(
                    parse_user_config(config, load_user_config_parser_settings(prefix)));
                write_yaml_atomic(config, output.string());
            });
            changed(configuration);
            job.revision = configuration.revision;
            s.jobs.push_back(job);
            configuration.busy = true;
        } else if (name == "install" && count == 1) {
            const auto& configuration = current(s);
            if (configuration.planned_revision != configuration.revision || configuration.busy ||
                configuration.needs_generation) {
                s.message = "Review a current :plan before installation.";
                return;
            }
            confirm(s, {"install"},
                    "Install " + join(configuration.roots) + " into " +
                        configuration.prefix.string() + "?");
        } else if (name == "env" && count == 3 && (words[1] == "create" || words[1] == "remove")) {
            if (!valid_environment_name(words[2])) {
                s.message = "Invalid environment name.";
                return;
            }
            if (running(s, words[2])) {
                s.message = "This environment has an active job.";
                return;
            }
            if (words[1] == "remove") {
                if (!contains(s.environments, words[2])) {
                    s.message = "Unknown environment.";
                    return;
                }
                confirm(s, words,
                        "Remove environment " + words[2] + " and all installed packages?");
            } else {
                Job job = new_job(s, JobKind::Environment, words[2], "Create environment");
                start_job(job, [=] { execute_environment({"create", words[2]}); });
                s.jobs.push_back(job);
            }
        } else if (name == "stop" && count == 1) {
            if (s.jobs.empty()) {
                s.message = "No job selected.";
                return;
            }
            stop_job(s.jobs[s.job_cursor]);
            s.message = "Cancellation requested for the selected job.";
        } else if (name == "log" && count <= 2) {
            if (count == 2 && !contains(s.packages, words[1])) {
                s.message = "Unknown package.";
                return;
            }
            s.log_package = count == 2 ? words[1] : "";
            s.build_log   = true;
            s.workspace   = Workspace::Builds;
            s.focus       = 1;
            scroll(s)     = 0;
        } else if ((name == "q" || name == "q!") && count == 1) {
            s.quit = true;
        } else if (name == "reset" && count == 1) {
            reset_current(s);
            s.message = "Configuration cleared. Use :pkg NAME or :read PATH to start again.";
        } else if (name == "refresh" && count == 1) {
            refresh(s);
            s.message = "Database and environments refreshed.";
        } else
            s.message = "Unknown command or arguments. Use :help.";
    }

    std::vector<std::string> text_lines(const std::string& text) {
        std::vector<std::string> result;
        std::istringstream input(text);
        for (std::string line; std::getline(input, line);) result.push_back(line);
        return result;
    }

    std::vector<std::string> wrapped(const std::vector<std::string>& lines, std::size_t width) {
        std::vector<std::string> result;
        width = std::max<std::size_t>(1, width);
        for (const auto& line : lines) {
            const auto parts = wrap_text(line, width);
            result.insert(result.end(), parts.begin(), parts.end());
        }
        return result;
    }

    std::vector<std::string> window(const std::vector<std::string>& lines, std::size_t cursor,
                                    std::size_t height) {
        const auto start = cursor >= height && height ? cursor - height + 1 : 0;
        std::vector<std::string> result;
        for (std::size_t i = start; i < lines.size() && result.size() < height; ++i)
            result.push_back(lines[i]);
        return result;
    }

    std::vector<std::string> slice(const std::vector<std::string>& lines, std::size_t offset,
                                   std::size_t height) {
        offset         = std::min(offset, lines.empty() ? 0 : lines.size() - 1);
        const auto end = std::min(lines.size(), offset + height);
        return {lines.begin() + offset, lines.begin() + end};
    }

    std::vector<std::string> viewport(Interface& s, const std::vector<std::string>& lines,
                                      std::size_t height) {
        s.max_scroll = lines.size() > height ? lines.size() - height : 0;
        scroll(s)    = std::min(scroll(s), s.max_scroll);
        return slice(lines, scroll(s), height);
    }

    Frame render(Interface& s, int rows, int columns) {
        auto& configuration      = current(s);
        const auto layout        = geometry(rows, columns, s.workspace == Workspace::Help,
                                            s.workspace == Workspace::Settings);
        const std::size_t height = layout.body_height;
        const auto detail_width  = std::max(1, layout.right_box - 4);
        Screen screen;
        s.max_scroll    = 0;
        s.progress_view = false;
        const auto tick = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count() /
                          100;
        std::vector<std::string> left, right;
        if (s.workspace == Workspace::Environments) {
            screen.left_title  = "Environments";
            screen.right_title = "Environment";
            std::vector<std::string> names;
            for (const auto& name : s.environments)
                names.push_back((name == s.target ? "● " : "  ") + name);
            left = window(names, s.env_cursor, height);
            if (!left.empty()) screen.left_selected = std::min(s.env_cursor, height - 1);
            if (s.environments.empty())
                right = {"No application environments.", "Create one with :env create NAME."};
            else {
                const auto& env    = s.environments[s.env_cursor];
                screen.right_title = "ENVIRONMENT / " + env;
                right              = {(s.applications / env).string(), "", "Installed packages:"};
                for (const auto& package : s.installed[env]) right.push_back("  " + package);
                if (s.installed[env].empty()) right.push_back("  (empty)");
                right.push_back("");
                right.push_back(env == s.target ? "Enter clears this target (:unuse)."
                                                : "Enter selects this target (:use " + env + ").");
            }
            right.push_back("");
            right.push_back("SHARED STACKS");
            for (const auto& category : s.stacks) {
                right.push_back(
                    category.first + ": " +
                    (category.second.empty() ? "(empty)" : join(category.second, ", ")));
            }
            right = viewport(s, right, height);
        } else if (s.workspace == Workspace::Packages) {
            screen.left_title   = "Packages";
            screen.right_title  = "Package browser";
            screen.detail_tab   = height >= 7 ? configuration.panel : -1;
            const auto packages = visible_packages(s);
            if (s.pkg_cursor >= packages.size()) s.pkg_cursor = 0;
            std::vector<std::string> names;
            for (const auto& name : packages)
                names.push_back((contains(configuration.roots, name) ? "✓ " : "  ") + name);
            left = window(names, s.pkg_cursor, height);
            if (!left.empty()) screen.left_selected = std::min(s.pkg_cursor, height - 1);
            if (height >= 7)
                right = {"Roots  " + (configuration.roots.empty() ? "none selected"
                                                                  : join(configuration.roots)),
                         "", ""};
            if (configuration.busy)
                right.push_back("Preparing configuration; :builds shows details.");
            if (configuration.config.IsMap() && !configuration.needs_generation) {
                screen.right_title = "CONFIG / " + configuration.package;
                if (configuration.panel == 0) {
                    auto entries = fields(configuration.config, configuration.package);
                    if (configuration.cursor >= entries.size()) configuration.cursor = 0;
                    std::vector<std::string> labels;
                    for (const auto& field : entries) {
                        const auto value  = node_at(field.node, field.key);
                        std::string label = field.name;
                        if (field.kind == FieldKind::Option) {
                            const auto enabled = node_at(field.node, "enabled");
                            label = (enabled.IsScalar() ? enabled.Scalar() == "true" ? "✓ " : "○ "
                                                        : "· ") +
                                    label;
                        }
                        if (value.IsScalar()) label += " = " + value.Scalar();
                        labels.push_back(label);
                    }
                    const auto capacity = height > 6 ? height - 6 : height;
                    if (!labels.empty())
                        screen.right_selected =
                            right.size() + std::min(configuration.cursor, capacity - 1);
                    const auto visible = window(labels, configuration.cursor, capacity);
                    right.insert(right.end(), visible.begin(), visible.end());
                    if (!entries.empty()) {
                        right.push_back("");
                        const auto description =
                            wrap_text(entries[configuration.cursor].description, detail_width);
                        right.insert(right.end(), description.begin(), description.end());
                    }
                } else {
                    std::vector<std::string> detail;
                    if (configuration.panel == 1) {
                        detail.push_back("Resolved packages (selected recipe order):");
                        for (const auto& package : configuration.config["recipe"]["dependencies"])
                            detail.push_back("  " + package.Scalar());
                        detail.push_back("Providers (:provider INTERFACE IMPLEMENTATION):");
                        for (const auto& provider :
                             configuration.config["recipe"]["abstract_packages"])
                            detail.push_back("  " + provider.first.Scalar() + " → " +
                                             provider.second.Scalar());
                    } else if (configuration.panel == 2) {
                        detail = text_lines(configuration.plan);
                        if (configuration.planned_revision != configuration.revision)
                            detail.insert(detail.begin(),
                                          "PLAN OUTDATED / use :plan before installation");
                    } else
                        detail = text_lines(YAML::Dump(configuration.config));
                    const auto visible = viewport(s, wrapped(detail, detail_width),
                                                  std::max<std::size_t>(1, height - right.size()));
                    right.insert(right.end(), visible.begin(), visible.end());
                }
            } else if (!packages.empty()) {
                const auto& metadata = s.metadata.at(packages[s.pkg_cursor]);
                right.push_back(packages[s.pkg_cursor]);
                right.push_back(metadata->description.value_or(""));
                right.push_back("");
                right.push_back("x marks roots; Enter prepares their configuration.");
            } else
                right.push_back("No packages match this search.");
        } else if (s.workspace == Workspace::Builds) {
            screen.left_title  = "Operations";
            screen.right_title = "Build output";
            std::vector<std::string> labels;
            for (std::size_t i = 0; i < s.jobs.size(); ++i) {
                const auto& job = s.jobs[i];
                labels.push_back(std::to_string(i + 1) + " " +
                                 (job.status < 0  ? activity_frame(tick) + " RUN "
                                  : job.cancelled ? "STOP "
                                  : job.status    ? "FAIL "
                                                  : "DONE ") +
                                 job.label);
            }
            left = window(labels, s.job_cursor, height);
            if (!left.empty()) screen.left_selected = std::min(s.job_cursor, height - 1);
            if (s.jobs.empty())
                right = {"No operations started."};
            else {
                const auto& job = s.jobs[s.job_cursor];
                auto log        = job.log;
                if (!s.log_package.empty() && job.kind == JobKind::Install)
                    log = job.prefix / "logs" / (s.log_package + ".log");
                const auto packages =
                    s.build_log ? std::vector<PackageProgress>() : read_build_progress(job);
                s.progress_view    = !packages.empty();
                screen.right_title = s.progress_view ? "Package progress" : "Build output";
                for (const auto& text :
                     {job.label + " / target " + job.target, "Log: " + log.string()})
                    screen.right_content.push_back({{{text, Ink::Muted, Surface::Panel}}});
                const auto detail   = s.progress_view
                                          ? compose_build_progress(packages, detail_width, tick)
                                          : compose_build_log(tail_file(log), detail_width);
                const auto capacity = height > 2 ? height - 2 : 1;
                s.max_scroll        = detail.size() > capacity ? detail.size() - capacity : 0;
                scroll(s)           = std::min(scroll(s), s.max_scroll);
                const auto end   = s.progress_view ? std::min(detail.size(), scroll(s) + capacity)
                                                   : detail.size() - scroll(s);
                const auto start = s.progress_view  ? scroll(s)
                                   : end > capacity ? end - capacity
                                                    : 0;
                screen.right_content.insert(screen.right_content.end(), detail.begin() + start,
                                            detail.begin() + end);
            }
        } else if (s.workspace == Workspace::Settings) {
            const auto& catalog = themes();
            s.settings_cursor   = std::min(s.settings_cursor, catalog.size());
            screen.left_title   = "Appearance settings";
            screen.right_title  = "Background & themes";
            std::vector<std::string> names {std::string(s.appearance.background ? "✓ " : "○ ") +
                                            "Background"};
            for (const auto& theme : catalog)
                names.push_back(std::string(s.appearance.theme == theme.id ? "● " : "  ") +
                                theme.name);
            left                 = window(names, s.settings_cursor, height);
            screen.left_selected = std::min(s.settings_cursor, height - 1);
            const auto* active   = find_theme(s.appearance.theme);
            right = {"Current theme: " + std::string(active->name),
                     "Background: " + std::string(s.appearance.background ? "on" : "off"), ""};
            if (s.settings_cursor == 0) {
                right.push_back("BACKGROUND");
                right.push_back("On uses the selected theme's background colors.");
                right.push_back("Off uses your terminal's default background.");
                right.push_back("Selection bars keep their highlight with either setting.");
            } else {
                const auto& selected = catalog[s.settings_cursor - 1];
                right.push_back(selected.name);
                right.push_back(std::string(selected.family) +
                                (selected.light ? " · light palette" : " · dark palette"));
                right.push_back("");
                right.push_back(std::string("Theme ID: ") + selected.id);
            }
            right.push_back("");
            right.push_back("Appearance preferences are saved when applied.");
            if (terminal_colors() == ColorDepth::None) {
                right.push_back("");
                right.push_back("NO_COLOR disables theme colors. Unset it to enable colors.");
            }
            right = viewport(s, wrapped(right, detail_width), height);
        } else {
            screen.right_title  = "Keyboard & commands";
            const auto content  = compose_help(detail_width - 2 * layout.help_padding_x);
            const auto capacity = height - 2 * layout.help_padding_y;
            s.max_scroll        = content.size() > capacity ? content.size() - capacity : 0;
            scroll(s)           = std::min(scroll(s), s.max_scroll);
            const auto end      = std::min(content.size(), scroll(s) + capacity);
            screen.help_content.assign(content.begin() + scroll(s), content.begin() + end);
        }
        if (s.input == Input::Choice) {
            const auto matches = filter_selections(s.choices, s.choice_filter);
            s.choice_cursor = matches.empty() ? 0 : std::min(s.choice_cursor, matches.size() - 1);
            const auto selected           = node_at(s.editing.node, s.editing.key);
            const auto value              = selected.IsScalar() ? selected.Scalar() : "(none)";
            screen.selection.title        = "Choose " + s.editing.name;
            screen.selection.selected     = s.choice_cursor;
            screen.selection.value_column = text_width(s.editing.name) + 3;
            for (const auto index : matches)
                screen.selection.items.push_back(
                    std::string(s.choices[index] == value ? "● " : "  ") + s.choices[index]);
            screen.placeholder = s.editing.name + " · " + std::to_string(matches.size()) + "/" +
                                 std::to_string(s.choices.size()) + " choices";
        }
        const auto active    = s.workspace == Workspace::Environments ? "env"
                               : s.workspace == Workspace::Packages   ? "pkg"
                               : s.workspace == Workspace::Builds     ? "builds"
                               : s.workspace == Workspace::Settings   ? "settings"
                                                                      : "help";
        screen.workspace     = active;
        screen.appearance    = s.appearance;
        screen.target        = s.target;
        screen.compiler      = s.compiler;
        screen.left          = std::move(left);
        screen.right         = std::move(right);
        screen.focus_details = s.focus;
        screen.help          = s.workspace == Workspace::Help;
        screen.editing = s.input == Input::Command || s.input == Input::Edit ||
                         s.input == Input::Search || (s.input == Input::Choice && s.choice_search);
        screen.confirmation = s.input == Input::Confirm;
        screen.jobs_running = std::count_if(s.jobs.begin(), s.jobs.end(),
                                            [](const Job& job) { return job.status < 0; });
        screen.mode         = s.input == Input::Command   ? "COMMAND"
                              : s.input == Input::Edit    ? "EDIT"
                              : s.input == Input::Search  ? "SEARCH"
                              : s.input == Input::Confirm ? "CONFIRM"
                              : s.input == Input::Choice  ? "SELECT"
                                                          : "NORMAL";
        screen.state        = configuration.busy               ? "preparing"
                              : configuration.needs_generation ? "no configuration"
                              : configuration.planned_revision == configuration.revision
                                  ? "plan reviewed"
                                  : "configuration ready";
        screen.message      = s.message;
        screen.prompt       = s.input == Input::Choice
                                  ? "/" + s.choice_filter
                                  : (s.input == Input::Search ? "/"
                                     : s.input == Input::Edit ? s.editing.name + " = "
                                                              : ":") +
                                        s.buffer;
        screen.hints = columns >= 100 ? "j/k ↑/↓ move   Tab focus   x toggle   Enter edit   [ ] "
                                        "views   : commands   ? help"
                                      : "j/k ↑/↓ move   Tab focus   : commands";
        if (screen.help)
            screen.hints = "↑/↓ j/k scroll   PgUp/PgDn page   gg/G first/last   :q quit";
        if (s.workspace == Workspace::Builds)
            screen.hints = "↑/↓ j/k scroll   Tab focus   :builds progress   :log [PACKAGE] output  "
                           " :stop cancel";
        if (s.workspace == Workspace::Settings) {
            screen.hints = "↑/↓ j/k choose   Enter apply   x background   Tab focus   :q quit";
            screen.state = "appearance";
        }
        if (s.input == Input::Choice)
            screen.hints =
                s.choice_search
                    ? "Type to filter   ↑/↓ choose   Enter select   Ctrl-U clear   Esc cancel"
                    : "↑/↓ j/k choose   PgUp/PgDn page   gg/G first/last   / filter   Enter select "
                      "  Esc cancel";
        if (s.input == Input::Choice && columns < 76)
            screen.hints = columns < 52 ? "j/k ↑/↓  Enter select  Esc cancel"
                                        : "j/k ↑/↓ choose  Enter select  / filter  Esc cancel";
        if (s.input == Input::Choice && s.choice_search && columns < 76)
            screen.hints = "↑/↓ choose  Enter select  Esc cancel";
        return compose_screen(screen, rows, columns);
    }

    void apply_edit(Interface& s) {
        auto& configuration           = current(s);
        s.editing.node[s.editing.key] = s.buffer;
        changed(configuration);
        s.message = "Value updated. Review :plan before installing.";
    }

    void normal_key(Interface& s, int key) {
        auto& configuration = current(s);
        if (key == Escape) {
            s.leader    = false;
            s.pending_g = false;
            s.message.clear();
            return;
        }
        if (s.leader) {
            s.leader = false;
            if (key == 'e')
                switch_workspace(s, Workspace::Environments);
            else if (key == 'p')
                switch_workspace(s, Workspace::Packages);
            else if (key == 'b')
                switch_workspace(s, Workspace::Builds);
            else if (key == 's')
                open_settings(s);
            else if (key == '?')
                switch_workspace(s, Workspace::Help);
            return;
        }
        if (key == ' ') {
            s.leader    = true;
            s.pending_g = false;
            s.message   = "Space: e environments | p packages | b builds | s settings | ? help";
            return;
        }
        const bool first = s.pending_g && key == 'g';
        s.pending_g      = false;
        if (key == 'g' && !first) {
            s.pending_g = true;
            return;
        }
        if (key == ':') {
            s.input = Input::Command;
            s.buffer.clear();
            s.history_cursor = s.history.size();
            return;
        }
        if (key == '?') {
            switch_workspace(s, Workspace::Help);
            return;
        }
        if (key == 'q') {
            command(s, "q");
            return;
        }
        if (key == Tab || key == ShiftTab || key == 'h' || key == 'l' || key == Left ||
            key == Right) {
            s.focus = (key == 'h' || key == Left) ? 0 : (key == 'l' || key == Right) ? 1 : !s.focus;
            return;
        }
        if (key == '/' && s.workspace == Workspace::Packages) {
            s.input  = Input::Search;
            s.buffer = s.search;
            return;
        }
        if (key == '[' || key == ']') {
            configuration.panel = (configuration.panel + (key == ']' ? 1 : 3)) % 4;
            scroll(s)           = 0;
            return;
        }
        const bool page_down = key == PageDown || key == 6;
        const bool page_up   = key == PageUp || key == 2;
        const bool half_down = key == 4, half_up = key == 21;
        const bool last  = key == 'G' || key == End;
        const bool start = first || key == Home;
        if (key == Up || key == Down || key == 'j' || key == 'k' || page_up || page_down ||
            half_up || half_down || start || last) {
            const bool down    = key == Down || key == 'j' || page_down || half_down;
            std::size_t amount = 1;
            if (page_up || page_down || half_up || half_down) {
                int rows, columns;
                terminal_size(rows, columns);
                const auto layout = geometry(rows, columns, s.workspace == Workspace::Help,
                                             s.workspace == Workspace::Settings);
                const auto height = layout.body_height - 2 * layout.help_padding_y;
                amount            = std::max(1, (half_up || half_down) ? height / 2 : height);
            }
            std::size_t* cursor = &scroll(s);
            std::size_t count   = 0;
            if (!s.focus && s.workspace == Workspace::Environments) {
                cursor = &s.env_cursor;
                count  = s.environments.size();
            }
            if (!s.focus && s.workspace == Workspace::Packages) {
                cursor = &s.pkg_cursor;
                count  = visible_packages(s).size();
            }
            if (!s.focus && s.workspace == Workspace::Builds) {
                cursor = &s.job_cursor;
                count  = s.jobs.size();
            }
            if (!s.focus && s.workspace == Workspace::Settings) {
                cursor = &s.settings_cursor;
                count  = themes().size() + 1;
            }
            if (s.focus && s.workspace == Workspace::Packages && configuration.panel == 0) {
                cursor = &configuration.cursor;
                count  = fields(configuration.config, configuration.package).size();
            }
            if (cursor == &scroll(s)) count = s.max_scroll + 1;
            if (!count) return;
            const bool reversed = s.workspace == Workspace::Builds && s.focus && !s.progress_view;
            const bool forward  = reversed ? !down : down;
            if (start || last)
                *cursor = (last != reversed) ? count - 1 : 0;
            else if (forward)
                *cursor = std::min(*cursor + amount, count - 1);
            else
                *cursor = *cursor > amount ? *cursor - amount : 0;
            if (cursor == &s.job_cursor) {
                s.offset = 0;
                s.log_package.clear();
                s.build_log = false;
            }
            return;
        }
        if (key != Enter && key != 'x') return;
        if (s.workspace == Workspace::Settings) {
            if (key == 'x' || s.settings_cursor == 0)
                toggle_background(s);
            else {
                auto appearance  = s.appearance;
                appearance.theme = themes()[s.settings_cursor - 1].id;
                apply_appearance(s, appearance);
            }
            return;
        }
        if (s.workspace == Workspace::Environments && key == Enter && !s.environments.empty()) {
            const auto environment = s.environments[s.env_cursor];
            change_target(s, environment == s.target ? "" : environment);
            return;
        }
        if (s.workspace != Workspace::Packages) return;
        if (configuration.busy) {
            s.message = "Wait for this configuration's preparation job.";
            return;
        }
        if (!s.focus) {
            const auto packages = visible_packages(s);
            if (packages.empty()) return;
            const auto name = packages[s.pkg_cursor];
            auto found = std::find(configuration.roots.begin(), configuration.roots.end(), name);
            if (key == 'x' && found != configuration.roots.end())
                configuration.roots.erase(found);
            else if (found == configuration.roots.end())
                configuration.roots.push_back(name);
            changed(configuration);
            configuration.needs_generation = true;
            if (key == Enter) {
                configuration.package = name;
                generate(s, s.target);
                s.focus             = 1;
                configuration.panel = 0;
            }
        } else if (configuration.panel == 0 && configuration.config.IsMap() &&
                   !configuration.needs_generation) {
            auto entries = fields(configuration.config, configuration.package);
            if (configuration.cursor >= entries.size()) return;
            auto field = entries[configuration.cursor];
            if ((key == 'x' && field.kind == FieldKind::Option) || field.key == "enabled" ||
                (key == Enter && field.kind == FieldKind::Option &&
                 !field.node[field.key].IsScalar())) {
                const auto enabled    = node_at(field.node, "enabled");
                field.node["enabled"] = !(enabled.IsScalar() && enabled.Scalar() == "true");
                changed(configuration);
            } else if (key == Enter) {
                if (field.kind == FieldKind::Version || field.kind == FieldKind::Compiler ||
                    field.kind == FieldKind::Runtime || field.kind == FieldKind::Implementation) {
                    open_choice(s, field);
                    return;
                }
                set_editing(s, field);
                s.input   = Input::Edit;
                s.buffer  = field.node[field.key].IsScalar() ? field.node[field.key].Scalar() : "";
                s.message = "Ctrl-U clears; Enter applies; Esc discards this edit.";
            }
        }
    }

    void choice_key(Interface& s, int key) {
        if (key == Escape) {
            s.input = Input::Normal;
            s.choices.clear();
            s.choice_filter.clear();
            set_editing(s, Field {});
            s.pending_g = false;
            s.message   = "Selection cancelled.";
            return;
        }
        const auto matches = filter_selections(s.choices, s.choice_filter);
        if (key == Enter) {
            if (matches.empty()) return;
            s.choice_cursor     = std::min(s.choice_cursor, matches.size() - 1);
            const auto value    = s.choices[matches[s.choice_cursor]];
            const auto selected = node_at(s.editing.node, s.editing.key);
            s.input             = Input::Normal;
            if (selected.IsScalar() && selected.Scalar() == value)
                s.message = "Selection unchanged.";
            else if (s.editing.kind == FieldKind::Implementation) {
                current(s).providers[s.editing.key] = value;
                changed(current(s));
                current(s).needs_generation = true;
                generate(s, s.target);
            } else if (s.editing.kind == FieldKind::Version) {
                current(s).versions[current(s).package] = value;
                changed(current(s));
                current(s).needs_generation = true;
                generate(s, s.target);
            } else {
                s.editing.node[s.editing.key] = value;
                changed(current(s));
                s.message = "Selected " + s.editing.name + " = " + value +
                            ". Review :plan before installing.";
            }
            s.choices.clear();
            s.choice_filter.clear();
            set_editing(s, Field {});
            s.pending_g = false;
            return;
        }
        if (key == '/' && !s.choice_search) {
            s.choice_search = true;
            s.pending_g     = false;
            return;
        }
        if (s.choice_search && (key == Backspace || key == 21 || (key >= 32 && key < 127))) {
            if (key == Backspace && !s.choice_filter.empty())
                s.choice_filter.pop_back();
            else if (key == 21)
                s.choice_filter.clear();
            else if (key >= 32 && key < 127)
                s.choice_filter += static_cast<char>(key);
            s.choice_cursor = 0;
            return;
        }
        const bool first = s.pending_g && key == 'g';
        s.pending_g      = false;
        if (key == 'g' && !first) {
            s.pending_g = true;
            return;
        }
        if (matches.empty()) return;
        const bool down  = key == Down || key == 'j' || key == PageDown || key == 6 || key == 4;
        const bool up    = key == Up || key == 'k' || key == PageUp || key == 2 || key == 21;
        const bool start = first || key == Home, last = key == 'G' || key == End;
        std::size_t amount = 1;
        if (key == PageDown || key == PageUp || key == 6 || key == 2 || key == 4 || key == 21) {
            int rows, columns;
            terminal_size(rows, columns);
            amount = selection_capacity(rows);
            if (key == 4 || key == 21) amount = std::max<std::size_t>(1, amount / 2);
        }
        if (start)
            s.choice_cursor = 0;
        else if (last)
            s.choice_cursor = matches.size() - 1;
        else if (down)
            s.choice_cursor = std::min(s.choice_cursor + amount, matches.size() - 1);
        else if (up)
            s.choice_cursor = s.choice_cursor > amount ? s.choice_cursor - amount : 0;
    }

    void input_key(Interface& s, int key) {
        if (s.input == Input::Choice) {
            choice_key(s, key);
            return;
        }
        if (key == Escape) {
            s.input = Input::Normal;
            s.buffer.clear();
            s.completing = false;
            s.pending.clear();
            return;
        }
        if (s.input == Input::Confirm) {
            if (key != Enter) return;
            s.input           = Input::Normal;
            const auto action = s.pending;
            s.pending.clear();
            if (action[0] == "install")
                install(s);
            else {
                Job job = new_job(s, JobKind::Environment, action[2], "Remove environment");
                start_job(job, [=] { execute_environment({"remove", action[2]}); });
                s.jobs.push_back(job);
            }
            return;
        }
        if (key == Enter) {
            const auto mode = s.input;
            s.input         = Input::Normal;
            if (mode == Input::Command) {
                const auto text = s.buffer;
                s.history.push_back(text);
                s.buffer.clear();
                s.completing = false;
                command(s, text);
            } else if (mode == Input::Edit) {
                apply_edit(s);
                s.buffer.clear();
            } else
                s.buffer.clear();
            return;
        }
        if (s.input == Input::Command && (key == Up || key == Down)) {
            if (key == Up && s.history_cursor) --s.history_cursor;
            if (key == Down && s.history_cursor < s.history.size()) ++s.history_cursor;
            s.buffer     = s.history_cursor < s.history.size() ? s.history[s.history_cursor] : "";
            s.completing = false;
            return;
        }
        if (s.input == Input::Command && (key == Tab || key == ShiftTab)) {
            if (!s.completing) {
                s.completion_prefix = s.buffer;
                s.completion_cursor = 0;
            }
            const auto matches = completions(s.completion_prefix, s.environments, s.packages);
            if (!matches.empty()) {
                if (s.completing)
                    s.completion_cursor =
                        (s.completion_cursor + (key == ShiftTab ? matches.size() - 1 : 1)) %
                        matches.size();
                else if (key == ShiftTab)
                    s.completion_cursor = matches.size() - 1;
                s.buffer     = matches[s.completion_cursor];
                s.message    = join(matches, " | ");
                s.completing = true;
            }
            return;
        }
        s.completing = false;
        if (key == Backspace && !s.buffer.empty())
            s.buffer.pop_back();
        else if (key == 21)
            s.buffer.clear();
        else if (key >= 32 && key < 127)
            s.buffer += static_cast<char>(key);
        if (s.input == Input::Search) {
            s.search     = s.buffer;
            s.pkg_cursor = 0;
        }
    }
}}  // namespace tui

void run_tui(const std::vector<std::string>& arguments) {
    std::string initial;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] == "--help" || arguments[i] == "-h") {
            std::cout << "Usage: kez tui [--env NAME]\n\n"
                         "Workspaces: :env, :pkg [PACKAGE...], :builds, :settings, :help\n"
                         "Select an application target with :use NAME; :unuse or :use clears it.\n"
                         "Compiler, MPI and vendor packages need no environment target.\n"
                         "Review :plan before :install.\n"
                         "Save YAML with :write PATH; exit with :q. Requires a terminal.\n";
            return;
        }
        if (arguments[i] != "--env" || i + 1 == arguments.size() || !initial.empty()) {
            ERROR("Usage: kez tui [--env NAME]");
            exit(EXIT_FAILURE);
        }
        initial = arguments[++i];
        if (!tui::valid_environment_name(initial)) {
            ERROR("Invalid TUI environment name");
            exit(EXIT_FAILURE);
        }
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || get_env_var_noerr("TERM") == "dumb") {
        ERROR("kez tui requires terminal input and output (TERM must support ANSI)");
        exit(EXIT_FAILURE);
    }
    tui::Interface interface;
    interface.applications  = configured_work_path("applications");
    interface.settings_file = std::filesystem::path(get_env_var("KEZ_WORKDIR")) / "config.yaml";
    interface.appearance    = tui::load_appearance(interface.settings_file);
    tui::refresh(interface);
    if (!initial.empty() && !tui::contains(interface.environments, initial)) {
        ERROR("Unknown TUI environment: " + initial);
        exit(EXIT_FAILURE);
    }
    interface.target = initial.empty() ? get_env_var_noerr("KEZ_ACTIVE_ENV") : initial;
    if (!tui::contains(interface.environments, interface.target)) interface.target.clear();
    interface.directory = tui::create_job_directory();
    tui::open_terminal();
    tui::active_interface = &interface;
    tui::interface_owner  = getpid();
    std::atexit(tui::close_interface);
    bool redraw    = true;
    auto last_draw = std::chrono::steady_clock::now();
    while (!interface.quit) {
        redraw         = tui::poll_jobs(interface) || redraw;
        const auto now = std::chrono::steady_clock::now();
        if (redraw ||
            (tui::running(interface) && now - last_draw >= std::chrono::milliseconds(100))) {
            int rows, columns;
            tui::terminal_size(rows, columns);
            tui::draw(tui::render(interface, rows, columns));
            last_draw = now;
            redraw    = false;
        }
        const int key    = tui::read_key(100);
        const int signal = tui::take_signal();
        if (signal == SIGTERM || signal == SIGHUP || key == tui::EndOfInput) break;
        if (signal == SIGINT) {
            interface.input = tui::Input::Normal;
            tui::command(interface, "q");
        }
        if (signal || key != tui::None) redraw = true;
        if (key == tui::None) continue;
        if (interface.input == tui::Input::Normal)
            tui::normal_key(interface, key);
        else
            tui::input_key(interface, key);
    }
    tui::close_interface();
}
