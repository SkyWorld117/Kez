#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cmdline_parser/cmdline_parser.hpp>
#include <cstdlib>
#include <database/database.hpp>
#include <filesystem>
#include <fstream>
#include <set>
#include <tui/build_output.hpp>
#include <tui/jobs.hpp>
#include <tui/model.hpp>
#include <tui/presentation.hpp>
#include <tui/selection.hpp>
#include <tui/theme.hpp>
#include <utility>
#include <utils/bash_utils.hpp>
#include <utils/file_utils.hpp>
#include <utils/process.hpp>

namespace {
    tui::Field selection_field(tui::FieldKind kind, const std::string& key,
                               const std::string& value) {
        YAML::Node node(YAML::NodeType::Map);
        node[key] = value;
        return {key, "", node, key, kind};
    }

    class TuiSelections : public ::testing::Test {
       protected:
        void SetUp() override {
            const char* existing = std::getenv("KEZ_DB");
            had_database         = existing != nullptr;
            old_database         = existing ? existing : "";
            root = std::filesystem::temp_directory_path() /
                   ("kez-tui-selections-" + std::to_string(getpid()) + "-" +
                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::create_directories(root / "database");
            setenv("KEZ_DB", (root / "database").c_str(), 1);
            clear_db_cache();
        }
        void TearDown() override {
            clear_db_cache();
            if (had_database)
                setenv("KEZ_DB", old_database.c_str(), 1);
            else
                unsetenv("KEZ_DB");
            std::filesystem::remove_all(root);
        }
        void put(const std::string& path, const std::string& contents) {
            std::filesystem::create_directories((root / path).parent_path());
            write_file(root / path, contents);
        }
        std::filesystem::path root;
        bool had_database = false;
        std::string old_database;
    };

    TEST_F(TuiSelections, VersionsIncludeHistoricalRecipesWithoutDuplicatesOrConfigurationChanges) {
        put("database/tool/latest.yaml", R"(
recipe:
  name: tool
  type: package
  source:
    type: tarball
    releases:
      - {version: '2.0', url: 'https://example.invalid/tool-2.tar.gz'}
      - {version: '1.8', url: 'https://example.invalid/tool-1.8.tar.gz'}
)");
        put("database/tool/1.0-1.8.yaml", R"(
recipe:
  name: tool
  type: package
  source:
    type: tarball
    releases:
      - {version: '1.8', url: 'https://example.invalid/tool-1.8.tar.gz'}
      - {version: '1.2', url: 'https://example.invalid/tool-1.2.tar.gz'}
)");
        auto field = selection_field(tui::FieldKind::Version, "version", "1.1@/local/source");
        const auto before = YAML::Dump(field.node);
        EXPECT_EQ(tui::selection_values(field, "tool", root / "compilers", root / "vendors"),
                  std::vector<std::string>({"2.0", "1.8", "1.2", "1.1@/local/source"}));
        EXPECT_EQ(YAML::Dump(field.node), before);
    }

    TEST_F(TuiSelections, CompilersUseInstalledLedgersAndRuntimeRequiresCompleteGccFiles) {
        put("database/gcc/latest.yaml",
            "recipe: {name: gcc, type: compiler, properties: {c: gcc, cxx: g++}}\n");
        put("database/llvm/latest.yaml",
            "recipe: {name: llvm, type: compiler, properties: {c: clang, cxx: clang++}}\n");
        put("database/sdk-cc/latest.yaml",
            "recipe: {name: sdk-cc, type: vendor, properties: {parent: sdk, c: cc, cxx: c++}}\n");
        put("compilers/gcc-16.2.0/state.yaml", "state: [gcc]\n");
        put("compilers/gcc-16.2.0/gcc/bin/gcc", "");
        put("compilers/gcc-16.2.0/gcc/lib64/libstdc++.so.6", "");
        put("compilers/gcc-16.2.0/gcc/lib64/libgcc_s.so.1", "");
        put("compilers/gcc-14.0/state.yaml", "state: [gcc]\n");
        put("compilers/gcc-14.0/gcc/bin/gcc", "");
        put("compilers/gcc-99.0/gcc/bin/gcc", "");
        put("compilers/llvm-22.0/state.yaml", "state: [llvm]\n");
        put("vendors/sdk-2026/state.yaml", "state: [sdk]\n");
        auto field = selection_field(tui::FieldKind::Compiler, "compiler", "system");
        EXPECT_EQ(tui::selection_values(field, "tool", root / "compilers", root / "vendors"),
                  std::vector<std::string>(
                      {"system", "gcc@14.0", "gcc@16.2.0", "llvm@22.0", "sdk-cc@2026"}));
        field = selection_field(tui::FieldKind::Runtime, "gcc_runtime", "/custom/gcc");
        EXPECT_EQ(tui::selection_values(field, "tool", root / "compilers", root / "vendors"),
                  std::vector<std::string>({"auto", "system", "gcc@16.2.0", "/custom/gcc"}));
    }

    TEST_F(TuiSelections, ImplementationChoicesAndFilteringPreserveDeclaredOrder) {
        put("database/blas/latest.yaml",
            "recipe: {name: blas, type: abstract, implementations: [openblas, mkl]}\n");
        const auto field = selection_field(tui::FieldKind::Implementation, "blas", "mkl");
        EXPECT_EQ(tui::selection_values(field, "tool", root / "compilers", root / "vendors"),
                  std::vector<std::string>({"openblas", "mkl"}));
        const std::vector<std::string> values {"system", "gcc@16.2.0", "llvm@22.0"};
        EXPECT_EQ(tui::filter_selections(values, ""), std::vector<std::size_t>({0, 1, 2}));
        EXPECT_EQ(tui::filter_selections(values, "GCC"), std::vector<std::size_t>({1}));
        EXPECT_TRUE(tui::filter_selections(values, "missing").empty());
    }

    std::string progress_snapshot(const std::vector<std::array<std::string, 4>>& packages) {
        std::string text = "kez-progress-v1";
        text.push_back('\0');
        for (const auto& package : packages)
            for (const auto& field : package) {
                text += field;
                text.push_back('\0');
            }
        return text;
    }

    std::string output_text(const std::vector<tui::Line>& lines) {
        std::string result;
        for (const auto& line : lines) {
            for (const auto& span : line.spans) result += span.text;
            result += '\n';
        }
        return result;
    }

    class TuiProgress : public ::testing::Test {
       protected:
        void SetUp() override {
            root = std::filesystem::temp_directory_path() /
                   ("kez-tui-progress-" + std::to_string(getpid()) + "-" +
                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::create_directories(root);
            job.progress = root / "progress";
        }
        void TearDown() override { std::filesystem::remove_all(root); }
        tui::Job job;
        std::filesystem::path root;
    };

    TEST_F(TuiProgress, ReadsSchedulerStatesAndReconcilesFailureAndCancellation) {
        write_file(job.progress, progress_snapshot({{"queued", "pending", "0", "2"},
                                                    {"running\tname", "running", "1", "3"},
                                                    {"done", "done", "2", "2"},
                                                    {"installed", "skipped", "1", "1"},
                                                    {"failed", "failed", "1", "2"}}));
        auto packages = tui::read_build_progress(job);
        ASSERT_EQ(packages.size(), 5U);
        EXPECT_EQ(packages[1].name, "running\tname");
        EXPECT_EQ(packages[1].state, tui::PackageState::Running);
        EXPECT_EQ(packages[1].completed, 1U);
        EXPECT_EQ(packages[1].total, 3U);
        EXPECT_EQ(packages[2].state, tui::PackageState::Done);
        EXPECT_EQ(packages[3].state, tui::PackageState::Skipped);
        EXPECT_EQ(packages[4].state, tui::PackageState::Failed);
        job.status = 1;
        packages   = tui::read_build_progress(job);
        EXPECT_EQ(packages[0].state, tui::PackageState::Blocked);
        EXPECT_EQ(packages[1].state, tui::PackageState::Failed);
        job.cancelled = true;
        packages      = tui::read_build_progress(job);
        EXPECT_EQ(packages[0].state, tui::PackageState::Cancelled);
        EXPECT_EQ(packages[1].state, tui::PackageState::Cancelled);
        EXPECT_EQ(packages[2].state, tui::PackageState::Done);
        EXPECT_EQ(packages[4].state, tui::PackageState::Failed);
    }

    TEST_F(TuiProgress, MissingTruncatedAndInvalidSnapshotsHaveNoPartialRows) {
        EXPECT_TRUE(tui::read_build_progress(job).empty());
        const auto valid = progress_snapshot({{"ok", "running", "1", "3"}});
        for (const auto& text :
             {std::string("future-version"), valid.substr(0, valid.size() - 1),
              valid + "unfinished", progress_snapshot({{"bad", "unknown", "0", "1"}}),
              progress_snapshot({{"bad", "running", "-1", "3"}}),
              progress_snapshot({{"bad", "running", "4", "3"}}),
              progress_snapshot({{"bad", "running", "999999999999999999999999", "3"}})}) {
            write_file(job.progress, text);
            EXPECT_TRUE(tui::read_build_progress(job).empty());
        }
    }

    TEST(TuiBuildOutput, BarsFitNarrowPanesAndOnlyRunningPackagesAnimate) {
        const std::string locale = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        const std::vector<tui::PackageProgress> packages {
            {"running-package", tui::PackageState::Running, 4, 12},
            {"done", tui::PackageState::Done, 10, 10},
            {"failed", tui::PackageState::Failed, 1, 3},
            {"queued", tui::PackageState::Pending, 0, 0},
            {"cancelled", tui::PackageState::Cancelled, 2, 7},
            {"界\033[2J", tui::PackageState::Blocked, 0, 2}};
        for (const int width : {1, 17, 31, 48, 52, 76, 120}) {
            const auto lines = tui::compose_build_progress(packages, width, 0);
            for (const auto& line : lines) {
                std::size_t cells = 0;
                for (const auto& span : line.spans) cells += tui::text_width(span.text);
                EXPECT_LE(cells, static_cast<std::size_t>(width));
            }
            const auto text = output_text(lines);
            EXPECT_EQ(text.find('\033'), std::string::npos);
            if (width >= 31) {
                EXPECT_NE(text.find("4/12"), std::string::npos);
                EXPECT_NE(text.find("running"), std::string::npos);
                EXPECT_NE(text.find("cancelled"), std::string::npos);
            }
        }
        const auto first = tui::compose_build_progress(packages, 76, 0);
        const auto next  = tui::compose_build_progress(packages, 76, 1);
        EXPECT_NE(output_text(first), output_text(next));
        EXPECT_EQ(output_text({first[2]}), output_text({next[2]}));
        bool success = false, error = false;
        for (const auto& line : first)
            for (const auto& span : line.spans) {
                success = success || span.ink == tui::Ink::Success;
                error   = error || span.ink == tui::Ink::Error;
            }
        EXPECT_TRUE(success);
        EXPECT_TRUE(error);
        tui::Frame frame;
        frame.columns         = 76;
        frame.lines           = first;
        const auto monochrome = tui::encode_frame(frame, tui::ColorDepth::None);
        EXPECT_EQ(monochrome.find("38;"), std::string::npos);
        EXPECT_NE(monochrome.find("failed"), std::string::npos);
        std::setlocale(LC_CTYPE, locale.c_str());
    }

    TEST(TuiBuildOutput, WrappedLogLinesRetainSeverityAndStripExternalEscapeCodes) {
        const auto lines = tui::compose_build_log(
            "\033[31m[E]: failure that wraps\033[0m\n[W]: warning\n[S]: ready\nplain\n", 12);
        ASSERT_GT(lines.size(), 4U);
        EXPECT_EQ(lines[0].spans[0].ink, tui::Ink::Error);
        EXPECT_EQ(lines[1].spans[0].ink, tui::Ink::Error);
        EXPECT_EQ(output_text(lines).find('\033'), std::string::npos);
        EXPECT_EQ(lines[lines.size() - 3].spans[0].ink, tui::Ink::Warning);
        EXPECT_EQ(lines[lines.size() - 2].spans[0].ink, tui::Ink::Success);
        EXPECT_EQ(lines.back().spans[0].ink, tui::Ink::Text);
    }

    TEST(TuiModel, ParsesQuotedCommandsWithoutShellExpansion) {
        std::vector<std::string> words;
        std::string error;
        ASSERT_TRUE(tui::split_command(":write 'a file.yaml'", words, error));
        EXPECT_EQ(words, std::vector<std::string>({"write", "a file.yaml"}));
        ASSERT_TRUE(tui::split_command("pkg $(touch marker);", words, error));
        EXPECT_EQ(words, std::vector<std::string>({"pkg", "$(touch", "marker);"}));
        EXPECT_FALSE(tui::split_command("write 'unfinished", words, error));
        EXPECT_FALSE(error.empty());
        ASSERT_TRUE(tui::split_command("\"\"", words, error));
        EXPECT_EQ(words, std::vector<std::string>({""}));
    }

    TEST(TuiModel, ValidatesTargetsAndCompletesCommands) {
        for (const std::string name : {"..", ".", "../escape", "a/b", "a b", "", ".hidden"})
            EXPECT_FALSE(tui::valid_environment_name(name)) << name;
        EXPECT_TRUE(tui::valid_environment_name("test-hdf5.1"));
        EXPECT_EQ(tui::completions("use s", {"simulation", "test"}, {}),
                  std::vector<std::string>({"use simulation"}));
        EXPECT_EQ(tui::completions("pkg hd", {}, {"hdf5", "zlib"}),
                  std::vector<std::string>({"pkg hdf5"}));
        EXPECT_EQ(tui::completions("unu", {"simulation"}, {}), std::vector<std::string>({"unuse"}));
        EXPECT_EQ(tui::completions("use", {"simulation"}, {}),
                  std::vector<std::string>({"use", "use simulation"}));
    }

    TEST(TuiModel, ResolvesVimAliasesAndIncludesThemInCompletion) {
        for (const auto& alias :
             std::vector<std::pair<std::string, std::string>> {{"quit", "q"},
                                                               {"quit!", "q!"},
                                                               {"qa", "q"},
                                                               {"qall!", "q!"},
                                                               {"w", "write"},
                                                               {"w!", "write!"},
                                                               {"r", "read"},
                                                               {"e", "read"},
                                                               {"edit", "read"},
                                                               {"h", "help"},
                                                               {"wq", "wq"},
                                                               {"wq!", "wq!"},
                                                               {"write!", "write!"},
                                                               {"unknown", "unknown"}})
            EXPECT_EQ(tui::canonical_command(alias.first), alias.second);
        EXPECT_EQ(tui::completions("qu", {}, {}), std::vector<std::string>({"quit", "quit!"}));
        EXPECT_EQ(tui::completions("w", {}, {}),
                  std::vector<std::string>({"w ", "w! ", "wq ", "wq! ", "write ", "write! "}));
        EXPECT_EQ(tui::completions("ed", {}, {}), std::vector<std::string>({"edit "}));
        EXPECT_EQ(tui::canonical_command("set"), "settings");
        EXPECT_EQ(tui::completions("settings theme kez", {}, {}),
                  std::vector<std::string>({"settings theme kez", "settings theme kez-light"}));
        EXPECT_EQ(tui::completions("settings theme github-d", {}, {}),
                  std::vector<std::string>({"settings theme github-dark",
                                            "settings theme github-dark-dimmed",
                                            "settings theme github-dark-high-contrast"}));
        EXPECT_EQ(tui::completions("set background o", {}, {}),
                  std::vector<std::string>({"set background off", "set background on"}));
    }

    TEST(TuiThemes, CatalogHasDistinctStableIdsAndReadableLightAndDarkPalettes) {
        std::set<std::string> ids;
        std::size_t light = 0, dark = 0;
        auto luminance = [](std::uint32_t color) {
            double result          = 0;
            const double weights[] = {0.0722, 0.7152, 0.2126};
            for (int i = 0; i < 3; ++i) {
                const double channel = ((color >> (8 * i)) & 255) / 255.0;
                result +=
                    weights[i] * (channel <= 0.04045 ? channel / 12.92
                                                     : std::pow((channel + 0.055) / 1.055, 2.4));
            }
            return result;
        };
        for (const auto& theme : tui::themes()) {
            EXPECT_TRUE(ids.insert(theme.id).second);
            EXPECT_EQ(tui::find_theme(theme.id), &theme);
            theme.light ? ++light : ++dark;
            const auto foreground = luminance(theme.inks[static_cast<int>(tui::Ink::Text)]);
            for (const auto surface : theme.surfaces) {
                const auto background = luminance(surface);
                EXPECT_GE((std::max(foreground, background) + .05) /
                              (std::min(foreground, background) + .05),
                          4.5)
                    << theme.id;
            }
        }
        EXPECT_EQ(ids.size(), 16U);
        EXPECT_GE(light, 5U);
        EXPECT_GE(dark, 10U);
        EXPECT_EQ(tui::find_theme("not-a-theme"), nullptr);
        for (const std::string id :
             {"kez", "kez-light", "github-dark-dimmed", "github-light-high-contrast",
              "catppuccin-latte", "catppuccin-frappe", "catppuccin-macchiato", "catppuccin-mocha",
              "dracula", "tokyo-night", "tokyo-night-storm", "tokyo-night-moon", "tokyo-night-day"})
            EXPECT_NE(tui::find_theme(id), nullptr);
    }

    class TuiAppearance : public ::testing::Test {
       protected:
        void SetUp() override {
            root = std::filesystem::temp_directory_path() /
                   ("kez-tui-appearance-" + std::to_string(getpid()) + "-" +
                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::create_directories(root);
            config = root / "config.yaml";
        }
        void TearDown() override { std::filesystem::remove_all(root); }
        std::filesystem::path root, config;
    };

    TEST_F(TuiAppearance, MissingPreferencesUseDefaultsWithoutWritingFiles) {
        const auto missing = tui::load_appearance(config);
        EXPECT_EQ(missing.theme, "kez");
        EXPECT_TRUE(missing.background);
        EXPECT_FALSE(std::filesystem::exists(config));
        write_file(config, "settings: {default_compiler: system}\n");
        const auto before   = read_file(config.string());
        const auto defaults = tui::load_appearance(config);
        EXPECT_EQ(defaults.theme, "kez");
        EXPECT_TRUE(defaults.background);
        EXPECT_EQ(read_file(config.string()), before);
    }

    TEST_F(TuiAppearance, SavePreservesLatestCompilerExternalAndUnknownSettings) {
        write_file(config, "future: keep\nsettings:\n  default_compiler: system\n"
                           "  external: {mpi: {prefix: /opt/mpi}}\n  tui: {future: retained}\n");
        tui::save_appearance({"catppuccin-mocha", false}, config);
        auto appearance = tui::load_appearance(config);
        EXPECT_EQ(appearance.theme, "catppuccin-mocha");
        EXPECT_FALSE(appearance.background);
        auto document                            = YAML::LoadFile(config.string());
        document["settings"]["default_compiler"] = "gcc@13.4.0";
        write_yaml(document, config.string());
        tui::save_appearance({"github-light", true}, config);
        document = YAML::LoadFile(config.string());
        EXPECT_EQ(document["future"].Scalar(), "keep");
        EXPECT_EQ(document["settings"]["default_compiler"].Scalar(), "gcc@13.4.0");
        EXPECT_EQ(document["settings"]["external"]["mpi"]["prefix"].Scalar(), "/opt/mpi");
        EXPECT_EQ(document["settings"]["tui"]["future"].Scalar(), "retained");
        EXPECT_EQ(tui::load_appearance(config).theme, "github-light");
    }

    TEST_F(TuiAppearance, RejectsInvalidPreferencesAndLeavesConfigurationIntact) {
        write_file(config, "settings: {tui: {theme: missing-theme}}\n");
        EXPECT_EXIT(tui::load_appearance(config), ::testing::ExitedWithCode(EXIT_FAILURE),
                    "Unknown TUI theme");
        write_file(config, "settings: {tui: {background: invalid}}\n");
        EXPECT_EXIT(tui::load_appearance(config), ::testing::ExitedWithCode(EXIT_FAILURE),
                    "settings.tui.background");
        write_file(config, "settings: {tui: []}\n");
        const auto before = read_file(config.string());
        EXPECT_EXIT(tui::load_appearance(config), ::testing::ExitedWithCode(EXIT_FAILURE),
                    "must be a mapping");
        EXPECT_EXIT(tui::save_appearance({}, config), ::testing::ExitedWithCode(EXIT_FAILURE),
                    "must be mappings");
        EXPECT_EQ(read_file(config.string()), before);
    }

    TEST(TuiModel, PreservesNamedEditsAcrossVersionsAndStageScopes) {
        YAML::Node before = YAML::Load(R"(
kez:
  hdf5:
    version: '1.13.0'
    compiler: gcc@13.4.0
    build:
      configurations:
        options: [{name: fortran, enabled: true, enabled_value: ~}]
      stages:
        - target: install
          configurations:
            options: [{name: fortran, enabled: false}]
)");
        YAML::Node after  = YAML::Load(R"(
kez:
  hdf5:
    version: '2.1.1'
    compiler: system
    build:
      configurations:
        options: [{name: shared, enabled: true}, {name: fortran, enabled: false, enabled_value: ON}]
      stages:
        - target: install
          configurations:
            options: [{name: fortran, enabled: true}]
)");
        tui::preserve_values(after, before);
        EXPECT_EQ(after["kez"]["hdf5"]["version"].Scalar(), "2.1.1");
        EXPECT_EQ(after["kez"]["hdf5"]["compiler"].Scalar(), "gcc@13.4.0");
        const auto entries = tui::fields(after, "hdf5");
        ASSERT_EQ(entries.size(), 5U);
        EXPECT_TRUE(entries[3].node["enabled"].as<bool>());
        EXPECT_EQ(entries[3].node["enabled_value"].Scalar(), "ON");
        EXPECT_EQ(entries[4].name, "install/fortran");
        EXPECT_FALSE(entries[4].node["enabled"].as<bool>());
        tui::Configuration configuration;
        configuration.config           = after;
        configuration.roots            = {"hdf5"};
        configuration.planned_revision = configuration.revision;
        tui::changed(configuration);
        EXPECT_EQ(configuration.planned_revision, 0U);
        configuration.versions["hdf5"] = "2.1.1";
        configuration.providers["mpi"] = "openmpi";
        const auto previous_revision   = configuration.revision;
        tui::reset_configuration(configuration);
        EXPECT_GT(configuration.revision, previous_revision);
        EXPECT_FALSE(configuration.config.IsMap());
        EXPECT_TRUE(configuration.roots.empty());
        EXPECT_TRUE(configuration.versions.empty());
        EXPECT_TRUE(configuration.providers.empty());
        EXPECT_TRUE(configuration.needs_generation);
        EXPECT_FALSE(configuration.busy);
    }

    TEST(TuiModel, ExposesAndPreservesTheGccRuntimeSelection) {
        auto before =
            YAML::Load("kez: {tool: {version: '1', compiler: system, gcc_runtime: gcc@16.2.0}}\n");
        auto after =
            YAML::Load("kez: {tool: {version: '2', compiler: system, gcc_runtime: auto}}\n");
        tui::preserve_values(after, before);
        const auto entries = tui::fields(after, "tool");
        ASSERT_EQ(entries.size(), 3U);
        auto runtime = entries[2];
        EXPECT_EQ(runtime.name, "gcc_runtime");
        EXPECT_EQ(runtime.kind, tui::FieldKind::Runtime);
        EXPECT_EQ(runtime.node[runtime.key].Scalar(), "gcc@16.2.0");
        EXPECT_NE(runtime.description.find("system"), std::string::npos);
        runtime.node[runtime.key] = "system";
        EXPECT_EQ(after["kez"]["tool"]["gcc_runtime"].Scalar(), "system");
        EXPECT_EQ(after["kez"]["tool"]["version"].Scalar(), "2");
        after["recipe"]["abstract_packages"]["mpi"] = "mpich";
        const auto providers                        = tui::fields(after, "tool");
        ASSERT_EQ(providers.size(), 4U);
        EXPECT_EQ(providers[3].kind, tui::FieldKind::Implementation);
        EXPECT_EQ(providers[3].name, "implementation/mpi");
        EXPECT_EQ(providers[3].node[providers[3].key].Scalar(), "mpich");
    }

    TEST(TuiModel, BoundsAndSanitizesTerminalOutput) {
        EXPECT_EQ(tui::display_text("\033[31merror\033[0m", 20), "error");
        EXPECT_EQ(tui::display_text("\033]0;hostile title\ahello", 3), "hel");
        EXPECT_EQ(tui::display_text("abc\rdef", 5), "abcde");
    }

    TEST(TuiPresentation, ClipsAndWrapsUnicodeByTerminalCells) {
        const std::string previous = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        EXPECT_EQ(tui::text_width("╭─│✓"), 4U);
        EXPECT_EQ(tui::text_width("界é"), 3U);
        EXPECT_EQ(tui::display_text("界界x", 3), "界");
        EXPECT_EQ(tui::display_text("éx", 1), "é");
        EXPECT_EQ(tui::display_text(std::string("x\xffy"), 5), "x?y");
        EXPECT_EQ(tui::wrap_text("界界xy", 3), std::vector<std::string>({"界", "界x", "y"}));
        EXPECT_EQ(tui::input_tail("界界abcd", 5), "…abcd");
        EXPECT_EQ(tui::input_tail("long", 1), "…");
        std::setlocale(LC_CTYPE, previous.c_str());
    }

    TEST(TuiPresentation, SelectionBoxOverlaysOnlyACompactPartOfTheConfiguration) {
        const std::string previous = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        tui::Screen screen;
        screen.workspace     = "pkg";
        screen.left_title    = "Packages";
        screen.right_title   = "CONFIG / tool";
        screen.left          = {"tool", "dependency"};
        screen.left_selected = 0;
        screen.focus_details = true;
        screen.right         = {"Roots tool",    "Options  Deps  Plan  YAML", "",
                                "version = 2.0", "compiler = system",         "gcc_runtime = auto"};
        for (int i = 6; i < 22; ++i)
            screen.right.push_back("background field " + std::to_string(i));
        screen.right_selected = 4;
        screen.hints          = "Persistent navigation hints";
        const auto original   = tui::compose_screen(screen, 32, 110);
        screen.selection      = {
            "Choose compiler", {"● system", "  gcc@13.4.0", "  llvm@22.1.0"}, 1, 11};
        auto popup      = tui::compose_screen(screen, 32, 110);
        const auto text = output_text(popup.lines);
        EXPECT_NE(text.find("CONFIG / tool"), std::string::npos);
        EXPECT_NE(text.find("version"), std::string::npos);
        EXPECT_NE(text.find("compiler"), std::string::npos);
        EXPECT_NE(text.find("background field 21"), std::string::npos);
        EXPECT_NE(text.find("Choose compiler"), std::string::npos);
        EXPECT_NE(text.find("2/3"), std::string::npos);
        EXPECT_NE(text.find("gcc@13.4.0"), std::string::npos);
        int changed       = 0;
        const auto layout = tui::geometry(32, 110, false);
        for (std::size_t row = 0; row < popup.lines.size(); ++row) {
            const auto before = output_text({original.lines[row]});
            const auto after  = output_text({popup.lines[row]});
            changed += before != after;
            EXPECT_EQ(tui::display_text(before, layout.padding + layout.left_box),
                      tui::display_text(after, layout.padding + layout.left_box));
        }
        EXPECT_LE(changed, 6);
        popup.appearance.background = false;
        const auto monochrome       = tui::encode_frame(popup, tui::ColorDepth::None);
        EXPECT_EQ(monochrome.find("38;"), std::string::npos);
        EXPECT_NE(monochrome.find(";7m"), std::string::npos);
        screen.selection.items.clear();
        for (int i = 0; i < 20; ++i)
            screen.selection.items.push_back("release-" + std::to_string(i));
        screen.selection.selected = 19;
        const auto last           = output_text(tui::compose_screen(screen, 32, 110).lines);
        EXPECT_NE(last.find("release-19"), std::string::npos);
        EXPECT_EQ(last.find("release-0"), std::string::npos);
        screen.selection.items.clear();
        EXPECT_NE(
            output_text(tui::compose_screen(screen, 32, 110).lines).find("No matching choices."),
            std::string::npos);
        std::setlocale(LC_CTYPE, previous.c_str());
    }

    TEST(TuiPresentation, PickerKeepsItsHighlightedValueOnTheFieldWhileScrolling) {
        const std::string previous = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        tui::Screen screen;
        screen.workspace     = "pkg";
        screen.focus_details = true;
        screen.right.assign(22, "compiler = system");
        screen.selection.title        = "Choose compiler";
        screen.selection.value_column = 11;
        for (int i = 0; i < 20; ++i)
            screen.selection.items.push_back("  choice-" + std::to_string(i));
        const auto layout       = tui::geometry(32, 110, false);
        const auto value_column = layout.padding + layout.left_box + 2 + 2 + 11;
        for (const auto field : {0U, 4U, 21U})
            for (const auto selected : {0U, 1U, 9U, 19U}) {
                screen.right_selected     = field;
                screen.selection.selected = selected;
                const auto frame          = tui::compose_screen(screen, 32, 110);
                const auto text           = output_text({frame.lines[4 + field]});
                const auto value          = text.find("choice-" + std::to_string(selected));
                ASSERT_NE(value, std::string::npos);
                EXPECT_EQ(tui::text_width(text.substr(0, value)), value_column);
                EXPECT_NE(text.find("compiler"), std::string::npos);
                std::size_t highlighted = 0;
                for (std::size_t row = 0; row < frame.lines.size(); ++row)
                    for (const auto& span : frame.lines[row].spans)
                        if (span.surface == tui::Surface::Selected) {
                            EXPECT_EQ(row, 4 + field);
                            highlighted += tui::text_width(span.text);
                        }
                EXPECT_GE(highlighted, 22U);
            }
        std::setlocale(LC_CTYPE, previous.c_str());
    }

    TEST(TuiPresentation, PickerSelectionFillIsVisibleWithEveryThemeAndColorDepth) {
        const std::string previous = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        tui::Screen screen;
        screen.workspace     = "pkg";
        screen.focus_details = true;
        screen.right.assign(12, "compiler = system");
        screen.right_selected = 4;
        screen.selection      = {"Choose compiler", {"  alpha", "  beta", "  gamma"}, 1, 11};
        for (const auto& theme : tui::themes())
            for (const auto depth :
                 {tui::ColorDepth::Ansi16, tui::ColorDepth::Ansi256, tui::ColorDepth::TrueColor})
                for (const auto background : {false, true}) {
                    SCOPED_TRACE(std::string(theme.id) +
                                 " depth=" + std::to_string(static_cast<int>(depth)) +
                                 " background=" + std::to_string(background));
                    screen.appearance = {theme.id, background};
                    const auto frame  = tui::compose_screen(screen, 32, 110);
                    const auto output = tui::encode_frame(frame, depth);
                    auto fill         = [&](const std::string& label) {
                        const auto word = output.find(label);
                        if (word == std::string::npos) return std::string();
                        const auto start = output.rfind("\033[", word);
                        const auto end   = output.find('m', start);
                        const auto color = depth == tui::ColorDepth::Ansi16
                                               ? output.rfind(';', end)
                                               : output.find(";48;", start);
                        return color >= end ? std::string() : output.substr(color, end - color);
                    };
                    const auto selected = fill("beta");
                    EXPECT_FALSE(selected.empty());
                    EXPECT_NE(selected, fill("alpha"));
                    EXPECT_NE(selected, fill("gamma"));
                }
        std::setlocale(LC_CTYPE, previous.c_str());
    }

    TEST(TuiPresentation, SelectionOverlaysPreserveUnicodeAndLeaveInputVisibleAtEverySize) {
        const std::string previous = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        tui::Screen screen;
        screen.workspace     = "pkg";
        screen.left_title    = "Packages";
        screen.right_title   = "CONFIG / tool";
        screen.left          = {"tool"};
        screen.focus_details = true;
        screen.editing       = true;
        screen.prompt        = "/filter界";
        screen.hints         = "Enter select · Esc cancel";
        for (int i = 0; i < 50; ++i) {
            std::string text;
            for (int j = 0; j < 35; ++j) text += "界é";
            screen.right.push_back(text);
        }
        for (const int columns : {40, 52, 76, 110, 160})
            for (const int rows : {12, 18, 32, 48})
                for (const bool low : {false, true}) {
                    screen.right_selected =
                        low ? tui::geometry(rows, columns, false).body_height - 1 : 0;
                    screen.selection.title.clear();
                    const auto before = tui::compose_screen(screen, rows, columns);
                    screen.selection  = {"Choose implementation/mpi",
                                         {"  界é", "  " + std::string(160, 'x'), "  mpich\033[2J"},
                                         99,
                                         low ? 1000 : 5};
                    const auto frame  = tui::compose_screen(screen, rows, columns);
                    EXPECT_EQ(frame.lines.size(), static_cast<std::size_t>(rows));
                    for (const auto& line : frame.lines) {
                        std::size_t cells = 0;
                        for (const auto& span : line.spans) {
                            EXPECT_EQ(tui::display_text(span.text, columns), span.text);
                            cells += tui::text_width(span.text);
                        }
                        EXPECT_LE(cells, static_cast<std::size_t>(columns - 1));
                    }
                    for (int row = rows - 5; row < rows; ++row)
                        EXPECT_EQ(output_text({frame.lines[row]}),
                                  output_text({before.lines[row]}));
                    EXPECT_EQ(frame.cursor_row, before.cursor_row);
                    EXPECT_EQ(frame.cursor_column, before.cursor_column);
                    EXPECT_EQ(tui::encode_frame(frame, tui::ColorDepth::TrueColor).find("\033[2J"),
                              std::string::npos);
                }
        std::setlocale(LC_CTYPE, previous.c_str());
    }

    TEST(TuiPresentation, KeepsPanesAndInputInsideResizedFrames) {
        const std::string previous = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        tui::Screen screen;
        screen.workspace      = "pkg";
        screen.left_title     = "Packages";
        screen.right_title    = "CONFIG / hdf5";
        screen.left           = {"hdf5", "zlib"};
        screen.right          = {"界界", "", "✓ shared = ON"};
        screen.left_selected  = 0;
        screen.right_selected = 2;
        screen.editing        = true;
        screen.prompt         = ":write /a/very/long/path/" + std::string(140, 'x');
        for (const int columns : {40, 52, 76, 110, 160}) {
            for (const int rows : {12, 18, 32}) {
                for (const bool focused : {false, true}) {
                    screen.focus_details = focused;
                    const auto frame     = tui::compose_screen(screen, rows, columns);
                    EXPECT_EQ(frame.lines.size(), rows);
                    for (const auto& line : frame.lines) {
                        std::size_t width = 0;
                        for (const auto& span : line.spans) width += tui::text_width(span.text);
                        EXPECT_LE(width, columns - 1) << columns << "x" << rows;
                    }
                    EXPECT_GE(frame.cursor_row, 0);
                    EXPECT_LT(frame.cursor_row, rows);
                    EXPECT_LT(frame.cursor_column, columns - 1);
                    EXPECT_EQ(frame.lines[frame.cursor_row].surface, tui::Surface::Raised);
                }
            }
        }
        screen.help = true;
        screen.right.clear();
        screen.right_selected = std::string::npos;
        const auto layout     = tui::geometry(24, 110, true);
        const auto content    = tui::compose_help(layout.right_box - 4 - 2 * layout.help_padding_x);
        screen.help_content.assign(
            content.begin(),
            content.begin() + std::min<std::size_t>(
                                  content.size(), layout.body_height - 2 * layout.help_padding_y));
        const auto help = tui::compose_screen(screen, 24, 110);
        EXPECT_FALSE(tui::geometry(24, 110, true).split);
        EXPECT_EQ(help.lines.size(), 24U);
        // Padding belongs to the viewport, so it remains clear while the guide scrolls.
        for (const auto row : {4U, static_cast<unsigned>(4 + layout.body_height - 1)}) {
            std::string text;
            for (const auto& span : help.lines[row].spans) text += span.text;
            EXPECT_EQ(text.find("╭"), std::string::npos);
            EXPECT_EQ(text.find("Navigation"), std::string::npos);
        }
        for (const auto row : {3U, static_cast<unsigned>(4 + layout.body_height)})
            for (const auto& span : help.lines[row].spans)
                EXPECT_EQ(span.surface, tui::Surface::Canvas);
        const auto small = tui::compose_screen(screen, 5, 20);
        EXPECT_LT(small.lines.size(), 5U);
        std::setlocale(LC_CTYPE, previous.c_str());
    }

    TEST(TuiPresentation, EmitsTrustedStylesAndSanitizesContentForEveryPalette) {
        tui::Frame frame;
        frame.columns = 30;
        frame.lines   = {
            {{{"\033[2J\033]0;hostile\aHello", tui::Ink::Accent, tui::Surface::Selected, true}},
             tui::Surface::Panel}};
        frame.cursor_row    = 0;
        frame.cursor_column = 99;
        for (const auto depth : {tui::ColorDepth::None, tui::ColorDepth::Ansi16,
                                 tui::ColorDepth::Ansi256, tui::ColorDepth::TrueColor}) {
            const auto output = tui::encode_frame(frame, depth, 2, 20);
            EXPECT_EQ(output.find("\033[2J"), std::string::npos);
            EXPECT_EQ(output.find("hostile"), std::string::npos);
            EXPECT_NE(output.find("Hello"), std::string::npos);
            EXPECT_NE(output.find("\033[1;19H\033[?25h"), std::string::npos);
            EXPECT_EQ(output.find("38;2;") != std::string::npos,
                      depth == tui::ColorDepth::TrueColor);
            EXPECT_EQ(output.find("38;5;") != std::string::npos, depth == tui::ColorDepth::Ansi256);
            if (depth == tui::ColorDepth::None) {
                EXPECT_NE(output.find(";7m"), std::string::npos);
                EXPECT_EQ(output.find("48;"), std::string::npos);
            }
        }
    }

    TEST(TuiPresentation, ThemesChangeTextAndSurfacesAndBackgroundOffRetainsSelectionBars) {
        tui::Frame frame;
        frame.columns = 30;
        frame.lines   = {
            {{{"selected", tui::Ink::Text, tui::Surface::Selected}}, tui::Surface::Canvas}};
        for (const auto& theme : tui::themes()) {
            frame.appearance.theme = theme.id;
            auto channels          = [](std::uint32_t color) {
                return std::to_string((color >> 16) & 255) + ";" +
                       std::to_string((color >> 8) & 255) + ";" + std::to_string(color & 255);
            };
            const auto output = tui::encode_frame(frame, tui::ColorDepth::TrueColor);
            EXPECT_NE(output.find("38;2;" + channels(theme.inks[0])), std::string::npos);
            EXPECT_NE(output.find("48;2;" + channels(theme.surfaces[0])), std::string::npos);
        }
        for (const auto depth : {tui::ColorDepth::None, tui::ColorDepth::Ansi16,
                                 tui::ColorDepth::Ansi256, tui::ColorDepth::TrueColor}) {
            auto has_fill = [depth](const std::string& encoded) {
                if (depth != tui::ColorDepth::Ansi16)
                    return encoded.find(";48;") != std::string::npos;
                for (const int bg :
                     {40, 41, 42, 43, 44, 45, 46, 47, 100, 101, 102, 103, 104, 105, 106, 107})
                    if (encoded.find(";" + std::to_string(bg) + "m") != std::string::npos)
                        return true;
                return false;
            };
            for (const auto surface :
                 {tui::Surface::Canvas, tui::Surface::Sidebar, tui::Surface::Panel,
                  tui::Surface::Raised, tui::Surface::Selected, tui::Surface::Inactive}) {
                frame.lines = {
                    {{{"  row with padding  ", tui::Ink::Text, surface}}, tui::Surface::Canvas}};
                frame.appearance.background = true;
                const auto opaque           = tui::encode_frame(frame, depth);
                frame.appearance.background = false;
                const auto transparent      = tui::encode_frame(frame, depth);
                const bool selection =
                    surface == tui::Surface::Selected || surface == tui::Surface::Inactive;
                EXPECT_EQ(has_fill(transparent), selection && depth != tui::ColorDepth::None);
                EXPECT_EQ(transparent.find(";7m") != std::string::npos,
                          surface == tui::Surface::Selected && depth == tui::ColorDepth::None);
                EXPECT_EQ(transparent.find("\033[0;4"), std::string::npos);
                if (selection) {
                    EXPECT_EQ(transparent.substr(0, transparent.find("  row")),
                              opaque.substr(0, opaque.find("  row")));
                }
                const auto erase = transparent.rfind("\033[K");
                const auto reset = transparent.rfind("\033[0", erase);
                EXPECT_FALSE(has_fill(transparent.substr(reset, erase - reset)));
            }
        }
    }

    TEST(TuiPresentation, HelpBoxesKeepAlignedColumnsAndAllContentAtEveryWidth) {
        const std::string previous = std::setlocale(LC_CTYPE, nullptr);
        ASSERT_NE(std::setlocale(LC_CTYPE, "C.UTF-8"), nullptr);
        for (const int width : {33, 45, 67, 101, 151}) {
            const auto help = tui::compose_help(width);
            std::string text;
            std::size_t headings   = 0;
            std::size_t workspaces = std::string::npos, configuration = std::string::npos;
            std::size_t files = std::string::npos, last_right_border = std::string::npos;
            for (std::size_t row = 0; row < help.size(); ++row) {
                const auto& line  = help[row];
                std::size_t cells = 0;
                for (const auto& span : line.spans) {
                    text += span.text;
                    if (span.text == "╰─" && cells > static_cast<std::size_t>(width / 2))
                        last_right_border = row;
                    if (span.text == " Workspaces ") workspaces = row;
                    if (span.text == " Configuration ") configuration = row;
                    if (span.text == " Files & commands ") {
                        files = row;
                        if (width >= 96) {
                            // Keep one blank row between boxes in this column, independent of its neighbor.
                            EXPECT_EQ(files, last_right_border + 2);
                        }
                    }
                    cells += tui::text_width(span.text);
                    const bool title = span.text == " Navigation " || span.text == " Workspaces " ||
                                       span.text == " Configuration " ||
                                       span.text == " Files & commands " ||
                                       span.text == " Operations " || span.text == " Lifecycle ";
                    EXPECT_EQ(span.bold, title);
                    if (title) {
                        EXPECT_EQ(span.ink, tui::Ink::Accent);
                        EXPECT_EQ(span.surface, tui::Surface::Panel);
                        ++headings;
                    }
                    if (span.ink == tui::Ink::Border) {
                        EXPECT_EQ(span.surface, tui::Surface::Panel);
                    }
                }
                EXPECT_EQ(cells, width);
            }
            EXPECT_EQ(headings, 6U);
            if (width >= 96) {
                EXPECT_EQ(workspaces, 0U);
                EXPECT_LT(files, configuration);
            }
            for (const std::string token : {":quit", ":wq[!]", "Ctrl-d", "gg", "--with-slurm"})
                EXPECT_NE(text.find(token), std::string::npos) << width << ": " << token;
            if (width >= 67) {
                std::size_t aligned      = std::string::npos;
                std::size_t descriptions = 0;
                for (const auto& line : help) {
                    std::size_t column = 0;
                    for (const auto& span : line.spans) {
                        if (span.text.find("Move / scroll") == 0 ||
                            span.text.find("Focus list") == 0 ||
                            span.text.find("Switch panes") == 0) {
                            if (aligned == std::string::npos) aligned = column;
                            EXPECT_EQ(column, aligned);
                            ++descriptions;
                        }
                        column += tui::text_width(span.text);
                    }
                }
                EXPECT_EQ(descriptions, 3U);
            }
        }
        std::setlocale(LC_CTYPE, previous.c_str());
    }

    TEST(TuiJobs, CapturesFatalFailuresAndCancelsProcessGroups) {
        const auto root =
            std::filesystem::temp_directory_path() / ("kez-tui-jobs-" + std::to_string(getpid()));
        std::filesystem::create_directories(root);
        tui::Job failed;
        failed.log = root / "failed.log";
        tui::start_job(failed, [] {
            std::cout << "backend error\n";
            exit(7);
        });
        for (int i = 0; i < 2000 && !tui::poll_job(failed); ++i) usleep(1000);
        ASSERT_EQ(failed.status, 7);
        EXPECT_NE(tui::tail_file(failed.log).find("backend error"), std::string::npos);
        tui::Job cancelled;
        cancelled.log = root / "cancelled.log";
        tui::start_job(cancelled, [] {
            while (true) pause();
        });
        tui::finish_job(cancelled);
        EXPECT_TRUE(cancelled.cancelled);
        EXPECT_GE(cancelled.status, 128);
        tui::Job stubborn;
        stubborn.log = root / "stubborn.log";
        tui::start_job(stubborn, [] {
            signal(SIGTERM, SIG_IGN);
            std::cout << "ready" << std::flush;
            while (true) pause();
        });
        for (int i = 0; i < 1000 && tui::tail_file(stubborn.log).empty(); ++i) usleep(1000);
        tui::stop_job(stubborn);
        for (int i = 0; i < 1500 && !tui::poll_job(stubborn); ++i) usleep(1000);
        EXPECT_EQ(stubborn.status, 128 + SIGKILL);
        tui::finish_job(stubborn);
        std::filesystem::remove_all(root);
    }

    TEST(TuiJobs, ScratchFilesAreRemovedAtExitAndOwnedByTheCreatingProcess) {
        const auto root = std::filesystem::temp_directory_path() /
                          ("kez-tui-scratch-" + std::to_string(getpid()));
        std::filesystem::create_directories(root / "tmp");
        const auto pid = fork();
        ASSERT_GE(pid, 0);
        if (pid == 0) {
            setenv("TMPDIR", (root / "tmp").c_str(), 1);
            const auto scratch = tui::create_job_directory();
            write_file(scratch / "snapshot.yaml", "temporary\n");
            const auto worker = fork();
            if (worker < 0) _exit(2);
            if (worker == 0) exit(EXIT_SUCCESS);
            int status = 0;
            if (waitpid(worker, &status, 0) != worker || status != 0 ||
                !std::filesystem::exists(scratch / "snapshot.yaml"))
                _exit(3);
            write_file(root / "owned", "yes");
            // Fatal-error exits must perform the same cleanup as successful exits.
            exit(7);
        }
        int status = 0;
        ASSERT_EQ(waitpid(pid, &status, 0), pid);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 7);
        EXPECT_TRUE(std::filesystem::exists(root / "owned"));
        EXPECT_TRUE(std::filesystem::is_empty(root / "tmp"));
        std::filesystem::remove_all(root);
    }

    TEST(TuiEntry, HelpWorksWithoutATerminalAndPipesAreRejected) {
        const auto binary = std::filesystem::path(KEZ_SOURCE_DIR) / "bin/kez";
        const auto help   = run_process({binary.string(), "tui", "--help"});
        EXPECT_EQ(help.status, 0);
        EXPECT_NE(help.output.find(":pkg"), std::string::npos);
        EXPECT_NE(help.output.find(":unuse"), std::string::npos);
        const auto pipe = run_process({binary.string(), "tui"});
        EXPECT_NE(pipe.status, 0);
        EXPECT_NE(pipe.output.find("requires terminal"), std::string::npos);
    }

    /** @brief Exercise real termios, command dispatch and asynchronous jobs through a pseudoterminal. */
    class TuiTerminal : public ::testing::Test {
       protected:
        void SetUp() override {
            root = std::filesystem::temp_directory_path() /
                   ("kez-tui-terminal-" + std::to_string(getpid()) + "-" +
                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::remove_all(root);
            std::filesystem::create_directories(root / "work/applications/alpha");
            std::filesystem::create_directories(root / "work/applications/beta");
            std::filesystem::create_directories(root / "scripts");
            std::filesystem::create_directories(root / "tmp");
            std::filesystem::create_directories(root / "database/toy");
            std::filesystem::create_directories(root / "database/gcc");
            std::filesystem::create_directories(root / "database/broken");
            YAML::Node manifest = YAML::LoadFile(std::string(KEZ_SOURCE_DIR) + "/manifest.yaml");
            for (const std::string key : {"applications", "compilers", "mpis", "vendors",
                                          "utilities", "modulefiles", "cache"})
                manifest["paths"][key] = key;
            const char* system          = std::getenv("KEZ_SYSTEM");
            manifest["paths"]["system"] = system ? system : (root / "work/system").string();
            write_yaml(manifest, (root / "manifest.yaml").string());
            write_file(root / "work/config.yaml", "settings: {default_compiler: system}\n");
            write_file(root / "database/gcc/latest.yaml", R"(
recipe:
  name: gcc
  type: compiler
  properties: {c: /usr/bin/gcc, cxx: /usr/bin/g++, fort: /usr/bin/gfortran}
)");
            write_file(root / "database/toy/latest.yaml", R"(
recipe:
  name: toy
  description: Terminal integration fixture
  type: package
  source:
    type: tarball
    releases:
      - {version: '1.0', url: 'https://example.invalid/toy.tar.gz'}
      - {version: '1.1', url: 'https://example.invalid/toy-1.1.tar.gz'}
  build:
    configurations:
      command: configure
      options:
        - name: feature
          enabled_format: FEATURE
          user_configurable: true
          enabled: {default: false}
          enabled_value: {default: '1'}
)");
            write_file(root / "database/broken/latest.yaml",
                       "recipe: {name: broken, type: package, dependencies: [missing]}\n");
            // The executor boundary is already tested separately; this fixture tests
            // TUI snapshot routing, progress capture and workspace independence.
            write_file(root / "scripts/install.sh",
                       "#!/usr/bin/env bash\n"
                       "echo 'backend starting'\nsleep 1\nprintf done > \"$1/tui-installed\"\necho "
                       "'backend finished'\n");
            master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
            ASSERT_GE(master, 0);
            ASSERT_EQ(grantpt(master), 0);
            ASSERT_EQ(unlockpt(master), 0);
            slave = open(ptsname(master), O_RDWR | O_NOCTTY);
            ASSERT_GE(slave, 0);
            ASSERT_EQ(tcgetattr(slave, &original), 0);
            winsize size {32, 110, 0, 0};
            ASSERT_EQ(ioctl(slave, TIOCSWINSZ, &size), 0);
            launch();
        }
        void launch(const std::string& environment        = "alpha",
                    const std::string& active_environment = "") {
            output.clear();
            pid = fork();
            ASSERT_GE(pid, 0);
            if (pid == 0) {
                setsid();
                ioctl(slave, TIOCSCTTY, 0);
                dup2(slave, STDIN_FILENO);
                dup2(slave, STDOUT_FILENO);
                dup2(slave, STDERR_FILENO);
                close(master);
                close(slave);
                setenv("KEZ_HOME", root.c_str(), 1);
                setenv("KEZ_WORKDIR", (root / "work").c_str(), 1);
                setenv("KEZ_DB", (root / "database").c_str(), 1);
                setenv("KEZ_NPROC", "2", 1);
                setenv("KEZ_NJOBS", "2", 1);
                setenv("TERM", "xterm-256color", 1);
                setenv("LC_ALL", "C.UTF-8", 1);
                setenv("COLORTERM", "truecolor", 1);
                unsetenv("NO_COLOR");
                if (active_environment.empty())
                    unsetenv("KEZ_ACTIVE_ENV");
                else
                    setenv("KEZ_ACTIVE_ENV", active_environment.c_str(), 1);
                setenv("TMPDIR", (root / "tmp").c_str(), 1);
                const auto binary = std::string(KEZ_SOURCE_DIR) + "/bin/kez";
                if (environment.empty())
                    execl(binary.c_str(), binary.c_str(), "tui", nullptr);
                else
                    execl(binary.c_str(), binary.c_str(), "tui", "--env", environment.c_str(),
                          nullptr);
                _exit(127);
            }
            ASSERT_TRUE(until("KEZ")) << output;
        }
        void TearDown() override {
            if (pid > 0) {
                kill(pid, SIGTERM);
                for (int i = 0; i < 200 && waitpid(pid, nullptr, WNOHANG) == 0; ++i) usleep(10000);
                if (waitpid(pid, nullptr, WNOHANG) == 0) {
                    kill(pid, SIGKILL);
                    waitpid(pid, nullptr, 0);
                }
            }
            if (slave >= 0) close(slave);
            if (master >= 0) close(master);
            std::filesystem::remove_all(root);
        }
        void send(const std::string& value) {
            output.clear();
            ASSERT_EQ(write(master, value.data(), value.size()),
                      static_cast<ssize_t>(value.size()));
        }
        bool until(const std::string& text) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (std::chrono::steady_clock::now() < deadline) {
                const auto found = output.find(text);
                if (found != std::string::npos) {
                    output.erase(0, found + text.size());
                    return true;
                }
                pollfd fd {master, POLLIN, 0};
                if (poll(&fd, 1, 50) <= 0) continue;
                char buffer[16384];
                const auto count = read(master, buffer, sizeof(buffer));
                if (count > 0) output.append(buffer, count);
            }
            return false;
        }
        bool saved(const std::string& file) {
            send(":write '" + (root / file).string() + "'\r");
            for (int i = 0; i < 800 && !std::filesystem::exists(root / file); ++i) {
                // Drain frames so a busy PTY cannot block the controller.
                pollfd fd {master, POLLIN, 0};
                if (poll(&fd, 1, 10) > 0) {
                    char data[16384];
                    const auto count = read(master, data, sizeof(data));
                    if (count > 0) output.append(data, count);
                }
            }
            return std::filesystem::exists(root / file);
        }
        void exited(int expected_status = EXIT_SUCCESS) {
            ASSERT_TRUE(until("\033[?1049l")) << output;
            int status = 0;
            ASSERT_EQ(waitpid(pid, &status, 0), pid);
            pid = -1;
            ASSERT_TRUE(WIFEXITED(status));
            EXPECT_EQ(WEXITSTATUS(status), expected_status);
            EXPECT_TRUE(std::filesystem::is_empty(root / "tmp"));
            EXPECT_FALSE(std::filesystem::exists(root / "work/.tui"));
            termios restored {};
            ASSERT_EQ(tcgetattr(slave, &restored), 0);
            EXPECT_EQ(restored.c_lflag, original.c_lflag);
            EXPECT_EQ(restored.c_iflag, original.c_iflag);
        }
        void quit() {
            send(":q\r");
            exited();
        }
        std::filesystem::path root;
        pid_t pid  = -1;
        int master = -1, slave = -1;
        termios original {};
        std::string output;
    };

    TEST_F(TuiTerminal, UsesFreshConfigurationPerTargetAndBuildsWhileSwitchingViews) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send("ljjjx");
        ASSERT_TRUE(until("✓ feature")) << output;
        ASSERT_TRUE(saved("alpha config.yaml")) << output;
        auto config = YAML::LoadFile((root / "alpha config.yaml").string());
        EXPECT_TRUE(
            config["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
        send(":use beta\r:pkg toy\r");
        ASSERT_TRUE(until("Target: beta")) << output;
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        ASSERT_TRUE(saved("beta.yaml")) << output;
        config = YAML::LoadFile((root / "beta.yaml").string());
        EXPECT_FALSE(
            config["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
        send(":use alpha\r:write '" + (root / "stale.yaml").string() + "'\r");
        ASSERT_TRUE(until("Generate this configuration before saving it")) << output;
        EXPECT_FALSE(std::filesystem::exists(root / "stale.yaml"));
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":refresh\r:install\r");
        ASSERT_TRUE(until("Review a current :plan")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Enter to confirm")) << output;
        send("\033");
        ASSERT_FALSE(std::filesystem::exists(root / "work/applications/alpha/tui-installed"));
        send(":install\r");
        ASSERT_TRUE(until("Enter to confirm")) << output;
        send("\r:env beta\r");
        ASSERT_TRUE(until("ENVIRONMENT / beta")) << output;
        send(":builds\r");
        ASSERT_TRUE(until("backend finished")) << output;
        EXPECT_TRUE(std::filesystem::exists(root / "work/applications/alpha/tui-installed"));
        EXPECT_FALSE(std::filesystem::exists(root / "work/applications/beta/tui-installed"));
        ASSERT_TRUE(saved("alpha after.yaml")) << output;
        config = YAML::LoadFile((root / "alpha after.yaml").string());
        EXPECT_FALSE(
            config["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
        quit();
    }

    TEST_F(TuiTerminal, LivePackageBarsUpdateAndRemainAccessibleAlongsideLogs) {
        const auto plan = root / "progress-plan.sh";
        write_install_plan({{"toy", {"true", "sleep 0.8", "sleep 0.8"}, {}},
                            {"gcc", {"sleep 1.8"}, {}},
                            {"broken", {"true"}, {"toy"}}},
                           plan);
        write_file(root / "scripts/install.sh",
                   "#!/usr/bin/env bash\nexec env -u KEZ_HOME -u KEZ_WORKDIR bash " +
                       shell_single_quote(std::string(KEZ_SOURCE_DIR) + "/scripts/install.sh") +
                       " \"$1\" " + shell_single_quote(plan.string()) + "\n");
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Enter to confirm")) << output;
        send("\r");
        ASSERT_TRUE(until("Package progress")) << output;
        ASSERT_TRUE(until("1/3")) << output;
        ASSERT_TRUE(until("█")) << output;
        send(":log\r");
        ASSERT_TRUE(until("Build output")) << output;
        ASSERT_TRUE(until("Logs are available")) << output;
        send(":builds\r\t");
        ASSERT_TRUE(until("Package progress")) << output;
        winsize size {16, 52, 0, 0};
        ASSERT_EQ(ioctl(slave, TIOCSWINSZ, &size), 0);
        kill(pid, SIGWINCH);
        send("G");
        ASSERT_TRUE(until("broken")) << output;
        send("gg");
        ASSERT_TRUE(until("Packages")) << output;
        ASSERT_TRUE(until("Packages 3/3 complete")) << output;
        quit();
    }

    TEST_F(TuiTerminal, VersionListsFilterResizeAndPreserveThePlanUntilAChoiceChanges) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":config toy\r\r");
        ASSERT_TRUE(until("Choose version")) << output;
        winsize small {12, 40, 0, 0};
        ASSERT_EQ(ioctl(slave, TIOCSWINSZ, &small), 0);
        kill(pid, SIGWINCH);
        send("\033[B");
        ASSERT_TRUE(until("1.1")) << output;
        send("\033");
        ASSERT_TRUE(until("Selection cancelled")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Enter to confirm")) << output;
        send("\033");
        winsize normal {32, 110, 0, 0};
        ASSERT_EQ(ioctl(slave, TIOCSWINSZ, &normal), 0);
        kill(pid, SIGWINCH);
        send("\r");
        ASSERT_TRUE(until("Choose version")) << output;
        send("\r");
        ASSERT_TRUE(until("Selection unchanged")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Enter to confirm")) << output;
        send("\033\r");
        ASSERT_TRUE(until("Choose version")) << output;
        send("/not-a-version");
        ASSERT_TRUE(until("No matching choices")) << output;
        send("\r");
        ASSERT_TRUE(until("No matching choices")) << output;
        send("\0251.1\r");
        ASSERT_TRUE(until("completed.")) << output;
        ASSERT_TRUE(saved("selected.yaml")) << output;
        EXPECT_EQ(
            YAML::LoadFile((root / "selected.yaml").string())["kez"]["toy"]["version"].Scalar(),
            "1.1");
        send(":install\r");
        ASSERT_TRUE(until("Review a current :plan")) << output;
        quit();
    }

    TEST_F(TuiTerminal, CompilerRuntimeAndImplementationListsUseAvailableSelections) {
        quit();
        std::filesystem::create_directories(root / "database/math");
        std::filesystem::create_directories(root / "database/first");
        std::filesystem::create_directories(root / "database/second");
        std::filesystem::create_directories(root / "work/compilers/gcc-13.4.0/gcc/bin");
        std::filesystem::create_directories(root / "work/compilers/gcc-13.4.0/gcc/lib64");
        write_file(root / "work/compilers/gcc-13.4.0/state.yaml", "state: [gcc]\n");
        for (const auto file : {"bin/gcc", "lib64/libstdc++.so.6", "lib64/libgcc_s.so.1"})
            write_file(root / "work/compilers/gcc-13.4.0/gcc" / file, "");
        write_file(root / "database/math/latest.yaml",
                   "recipe: {name: math, type: abstract, implementations: [first, second]}\n");
        write_file(root / "database/first/latest.yaml", "recipe: {name: first, type: package}\n");
        write_file(root / "database/second/latest.yaml", "recipe: {name: second, type: package}\n");
        auto recipe = YAML::LoadFile((root / "database/toy/latest.yaml").string());
        recipe["recipe"]["dependencies"].push_back("math");
        write_yaml(recipe, (root / "database/toy/latest.yaml").string());
        launch();
        send(":pkg toy\r");
        ASSERT_TRUE(until("failed; see :builds")) << output;
        // A missing default advisor must still allow choosing a declared provider.
        send(":provider math\r");
        ASSERT_TRUE(until("Choose implementation/math")) << output;
        send("\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send("lj\r");
        ASSERT_TRUE(until("Choose compiler")) << output;
        ASSERT_TRUE(until("gcc@13.4.0")) << output;
        send("\033[B\r");
        ASSERT_TRUE(until("Selected compiler = gcc@13.4.0")) << output;
        send("j\r");
        ASSERT_TRUE(until("Choose gcc_runtime")) << output;
        send("G\r");
        ASSERT_TRUE(until("Selected gcc_runtime = gcc@13.4.0")) << output;
        send("j\r");
        ASSERT_TRUE(until("Choose implementation/math")) << output;
        send("j\r");
        ASSERT_TRUE(until("completed.")) << output;
        ASSERT_TRUE(saved("lists.yaml")) << output;
        const auto config = YAML::LoadFile((root / "lists.yaml").string());
        EXPECT_EQ(config["kez"]["toy"]["compiler"].Scalar(), "gcc@13.4.0");
        EXPECT_EQ(config["kez"]["toy"]["gcc_runtime"].Scalar(), "gcc@13.4.0");
        EXPECT_EQ(config["recipe"]["abstract_packages"]["math"].Scalar(), "second");
        EXPECT_TRUE(tui::node_at(config["kez"], "second").IsMap());
        EXPECT_FALSE(tui::node_at(config["kez"], "first").IsDefined());
        send(":provider math\r");
        ASSERT_TRUE(until("Choose implementation/math")) << output;
        send("gg\r");
        ASSERT_TRUE(until("completed.")) << output;
        ASSERT_TRUE(saved("provider.yaml")) << output;
        EXPECT_EQ(
            YAML::LoadFile((root / "provider.yaml").string())["recipe"]["abstract_packages"]["math"]
                .Scalar(),
            "first");
        quit();
    }

    TEST_F(TuiTerminal, RuntimeSelectionsSurviveVersionChangesAndFailedPlansRemainNavigable) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        ASSERT_TRUE(until("gcc_runtime = auto")) << output;
        send("ljj\r");
        ASSERT_TRUE(until("Choose gcc_runtime")) << output;
        send("j\r");
        ASSERT_TRUE(until("Selected gcc_runtime = system")) << output;
        send("gg\r");
        ASSERT_TRUE(until("Choose version")) << output;
        send("j\r");
        ASSERT_TRUE(until("completed.")) << output;
        ASSERT_TRUE(saved("runtime.yaml")) << output;
        const auto config = YAML::LoadFile((root / "runtime.yaml").string());
        EXPECT_EQ(config["kez"]["toy"]["version"].Scalar(), "1.1");
        EXPECT_EQ(config["kez"]["toy"]["gcc_runtime"].Scalar(), "system");
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":config toy\rjjjx\r\025${missing.prefix}\r:plan\r");
        ASSERT_TRUE(until("failed; see :builds")) << output;
        // :plan focused the details; :builds must focus the operation list.
        // Move to the preceding successful plan, then back to the failed one.
        send(":builds\rk\tgg");
        ASSERT_TRUE(until("Instructions for toy")) << output;
        send("hj\tgg");
        ASSERT_TRUE(until("Package config directory not found")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Review a current :plan")) << output;
        quit();
    }

    TEST_F(TuiTerminal, StartupOnlyTargetsExplicitOrValidActiveEnvironments) {
        quit();
        launch("");
        ASSERT_TRUE(until("Target: (none)")) << output;
        send(":env beta\r");
        ASSERT_TRUE(until("ENVIRONMENT / beta")) << output;
        send(":refresh\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        quit();
        launch("", "beta");
        ASSERT_TRUE(until("Target: beta")) << output;
        send(":unuse\r:env alpha\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        ASSERT_TRUE(until("ENVIRONMENT / alpha")) << output;
        quit();
        launch("", "missing");
        ASSERT_TRUE(until("Target: (none)")) << output;
        quit();
        launch("alpha", "beta");
        ASSERT_TRUE(until("Target: alpha")) << output;
        quit();
    }

    TEST_F(TuiTerminal, EnterTogglesEnvironmentTargetsAndClearsReviewedConfiguration) {
        send("\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        ASSERT_TRUE(until("Enter selects this target")) << output;
        send("\r");
        ASSERT_TRUE(until("Target: alpha")) << output;
        ASSERT_TRUE(until("Enter clears this target")) << output;
        send("j\r");
        ASSERT_TRUE(until("Target: beta")) << output;
        send("\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        send("\r");
        ASSERT_TRUE(until("Target: beta")) << output;
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":env beta\r");
        ASSERT_TRUE(until("ENVIRONMENT / beta")) << output;
        send("\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Review a current :plan")) << output;
        send(":write '" + (root / "stale.yaml").string() + "'\r");
        ASSERT_TRUE(until("Generate this configuration before saving it")) << output;
        EXPECT_FALSE(std::filesystem::exists(root / "stale.yaml"));
        // The named command always selects; only Enter toggles a selected environment off.
        for (int i = 0; i < 2; ++i) {
            send(":use beta\r");
            ASSERT_TRUE(until("Target: beta")) << output;
            ASSERT_TRUE(until("Enter clears this target")) << output;
        }
        send("\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        quit();
    }

    TEST_F(TuiTerminal, ClearingTargetResetsConfigurationAndApplicationPlansNeedASelectedTarget) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":unuse\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        ASSERT_TRUE(until("Build target cleared")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Review a current :plan")) << output;
        send(":write '" + (root / "stale.yaml").string() + "'\r");
        ASSERT_TRUE(until("Generate this configuration before saving it")) << output;
        EXPECT_FALSE(std::filesystem::exists(root / "stale.yaml"));
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Select a target environment with :use NAME")) << output;
        send(":use beta\r");
        ASSERT_TRUE(until("Build target: beta")) << output;
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":use\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        send(":refresh\r:use missing\r");
        ASSERT_TRUE(until("Unknown application environment: missing")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Review a current :plan")) << output;
        EXPECT_FALSE(std::filesystem::exists(root / "work/applications/alpha/tui-installed"));
        EXPECT_FALSE(std::filesystem::exists(root / "work/applications/beta/tui-installed"));
        quit();
    }

    TEST_F(TuiTerminal, UntargetedCompilerMpiAndVendorInstallsUseTheirSharedPrefixes) {
        const std::vector<std::pair<std::string, std::string>> packages {
            {"testcc", "compiler"}, {"testmpi", "mpi"}, {"sdk", "vendor"}};
        for (const auto& [name, type] : packages) {
            std::filesystem::create_directories(root / "database" / name);
            write_file(root / "database" / name / "latest.yaml",
                       "recipe:\n  name: " + name + "\n  type: " + type +
                           "\n  dependencies: [toy]\n"
                           "  source:\n    type: tarball\n"
                           "    releases: [{version: '1.0', url: "
                           "'https://example.invalid/stack.tar.gz'}]\n"
                           "  build:\n    postprocessing: echo shared-stack\n");
        }
        // Clearing an inherited shell target must also stay effective through worker refreshes.
        quit();
        launch("", "beta");
        ASSERT_TRUE(until("Target: beta")) << output;
        send(":unuse\r");
        ASSERT_TRUE(until("Target: (none)")) << output;
        for (const auto& [name, type] : packages) {
            send(":pkg " + name + "\r");
            ASSERT_TRUE(until("CONFIG / " + name)) << output;
            send(":plan\r");
            ASSERT_TRUE(until("Plan ready")) << output;
            // Clearing an already empty target leaves this reviewed plan intact.
            send(":unuse\r:install\r");
            ASSERT_TRUE(until("Enter to confirm")) << output;
            send("\r");
            ASSERT_TRUE(until("backend finished")) << output;
            const auto category = type == "compiler" ? "compilers"
                                  : type == "mpi"    ? "mpis"
                                                     : "vendors";
            const auto prefix   = name + (type == "mpi" ? "-1.0-system" : "-1.0");
            EXPECT_TRUE(
                std::filesystem::exists(root / "work" / category / prefix / "tui-installed"));
            EXPECT_FALSE(std::filesystem::exists(root / "work/applications/alpha/tui-installed"));
            EXPECT_FALSE(std::filesystem::exists(root / "work/applications/beta/tui-installed"));
            send(":builds\r");
            ASSERT_TRUE(until("Target: (none)")) << output;
        }
        quit();
    }

    TEST_F(TuiTerminal, PlansRequireAnEnvironmentForApplicationsAndAllowSharedTargets) {
        quit();
        std::filesystem::remove_all(root / "work/applications/alpha");
        std::filesystem::remove_all(root / "work/applications/beta");
        write_file(root / "database/sdk/latest.yaml", R"(
recipe:
  name: sdk
  type: vendor
  source:
    type: tarball
    releases: [{version: '1.0', url: 'https://example.invalid/sdk.tar.gz'}]
  build:
    postprocessing: echo sdk
)");
        launch("");
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Select a target environment with :use NAME")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Review a current :plan")) << output;
        send(":pkg sdk\r");
        ASSERT_TRUE(until("CONFIG / sdk")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":env create gamma\r");
        ASSERT_TRUE(until("completed.")) << output;
        send(":use gamma\r:pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        quit();
    }

    TEST_F(TuiTerminal, BackendFailureLeavesTheTerminalAndOtherWorkspacesUsable) {
        send(":builds\rjjj:pkg broken\r");
        ASSERT_TRUE(until("failed; see :builds")) << output;
        send(":builds\r");
        ASSERT_TRUE(until("FAIL")) << output;
        send(":reset\r");
        ASSERT_TRUE(until("Configuration cleared")) << output;
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":env\r");
        ASSERT_TRUE(until("ENVIRONMENT / alpha")) << output;
        winsize size {18, 52, 0, 0};
        ioctl(slave, TIOCSWINSZ, &size);
        kill(pid, SIGWINCH);
        send(":help\r");
        ASSERT_TRUE(until("Keyboard & commands")) << output;
        quit();
    }

    TEST_F(TuiTerminal, NewPackageCommandsStartFreshAndReadExplicitFilesOnDemand) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send("ljjjx");
        ASSERT_TRUE(until("✓ feature")) << output;
        ASSERT_TRUE(saved("explicit.yaml")) << output;
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        ASSERT_TRUE(saved("fresh.yaml")) << output;
        const auto fresh = YAML::LoadFile((root / "fresh.yaml").string());
        EXPECT_FALSE(
            fresh["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
        // Replace the active input without any unsaved-state prompt.
        send(":read '" + (root / "explicit.yaml").string() + "'\r");
        ASSERT_TRUE(until("completed.")) << output;
        ASSERT_TRUE(saved("read-back.yaml")) << output;
        const auto loaded = YAML::LoadFile((root / "read-back.yaml").string());
        EXPECT_TRUE(
            loaded["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
        quit();
        EXPECT_TRUE(std::filesystem::exists(root / "explicit.yaml"));
    }

    TEST_F(TuiTerminal, OpeningViewsReadsExternalEnvironmentAndDatabaseChanges) {
        std::filesystem::create_directories(root / "work/applications/gamma");
        write_file(root / "work/applications/gamma/state.yaml", "state: [externally-installed]\n");
        write_file(root / "work/config.yaml", "settings: {default_compiler: gcc@13.4.0}\n");
        send(":env gamma\r");
        ASSERT_TRUE(until("gcc@13.4.0")) << output;
        ASSERT_TRUE(until("ENVIRONMENT / gamma")) << output;
        ASSERT_TRUE(until("externally-installed")) << output;
        write_file(root / "database/fresh/latest.yaml",
                   "recipe: {name: fresh, type: package, description: Externally added package}\n");
        send(":pkg\r/fresh\r");
        ASSERT_TRUE(until("Externally added package")) << output;
        quit();
    }

    TEST_F(TuiTerminal, QuitCancelsUnfinishedOperationsAndRemovesScratchFiles) {
        write_file(root / "scripts/install.sh",
                   "#!/usr/bin/env bash\n"
                   "echo 'backend starting'\nsleep 30\nprintf done > \"$1/tui-installed\"\n");
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Enter to confirm")) << output;
        send("\r:builds\r");
        ASSERT_TRUE(until("backend starting")) << output;
        quit();
        EXPECT_FALSE(std::filesystem::exists(root / "work/applications/alpha/tui-installed"));
    }

    TEST_F(TuiTerminal, TerminationRemovesScratchFilesAndKeepsExplicitOutput) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        ASSERT_TRUE(saved("explicit.yaml")) << output;
        ASSERT_EQ(kill(pid, SIGTERM), 0);
        exited();
        EXPECT_TRUE(std::filesystem::exists(root / "explicit.yaml"));
    }

    TEST_F(TuiTerminal, FatalFrontendErrorsCancelWorkBeforeCleaningTemporaryFiles) {
        write_file(root / "scripts/install.sh",
                   "#!/usr/bin/env bash\n"
                   "echo 'backend starting'\nsleep 30\nprintf done > \"$1/tui-installed\"\n");
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":plan\r");
        ASSERT_TRUE(until("Plan ready")) << output;
        send(":install\r");
        ASSERT_TRUE(until("Enter to confirm")) << output;
        send("\r:builds\r");
        ASSERT_TRUE(until("backend starting")) << output;
        write_file(root / "not-a-directory", "fixture\n");
        send(":write '" + (root / "not-a-directory/config.yaml").string() + "'\r");
        exited(EXIT_FAILURE);
        EXPECT_FALSE(std::filesystem::exists(root / "work/applications/alpha/tui-installed"));
    }

    TEST_F(TuiTerminal, ArrowVariantsAndVimMotionsNavigateEnvironmentsAndOptions) {
        send("\033[B\r");
        ASSERT_TRUE(until("Target: beta")) << output;
        send("\033OA\r");
        ASSERT_TRUE(until("Target: alpha")) << output;
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send("\033[C\033[B\033[B\033[Bx");
        ASSERT_TRUE(until("✓ feature")) << output;
        send("\033OA\033OBx");
        ASSERT_TRUE(until("○ feature")) << output;
        send("\033[1;5A\033[1;5Bx");
        ASSERT_TRUE(until("✓ feature")) << output;
        send("ggGx");
        ASSERT_TRUE(until("○ feature")) << output;
        send("\033[H\033[Fx");
        ASSERT_TRUE(until("✓ feature")) << output;
        // Left must focus the package list, where x removes the root rather than toggling an option.
        send("\033[Dx:w '" + (root / "incomplete.yaml").string() + "'\r");
        ASSERT_TRUE(until("Generate this configuration before saving it")) << output;
        EXPECT_FALSE(std::filesystem::exists(root / "incomplete.yaml"));
        send(":quit\r");
        exited();
    }

    TEST_F(TuiTerminal, FileAliasesRespectOverwriteAndWriteQuitOnlyAfterSaving) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send(":w '" + (root / "alias config.yaml").string() + "'\r");
        ASSERT_TRUE(until("Configuration written to")) << output;
        ASSERT_TRUE(std::filesystem::exists(root / "alias config.yaml"));
        send("ljjjx:wq '" + (root / "alias config.yaml").string() + "'\r");
        ASSERT_TRUE(until("File exists")) << output;
        auto config = YAML::LoadFile((root / "alias config.yaml").string());
        EXPECT_FALSE(
            config["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
        send(":w! '" + (root / "alias config.yaml").string() + "'\r");
        ASSERT_TRUE(until("Configuration written to")) << output;
        send(":reset\r:r '" + (root / "alias config.yaml").string() + "'\r");
        ASSERT_TRUE(until("completed.")) << output;
        send(":wq\r");
        ASSERT_TRUE(until("Usage: :wq PATH")) << output;
        send(":wq! '" + (root / "alias config.yaml").string() + "'\r");
        exited();
        config = YAML::LoadFile((root / "alias config.yaml").string());
        EXPECT_TRUE(
            config["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
    }

    TEST_F(TuiTerminal, HelpScrollsWithArrowsPagesAndFirstLastMotions) {
        send(":h\r");
        ASSERT_TRUE(until("Navigation")) << output;
        send("\033[F");
        ASSERT_TRUE(until("Lifecycle")) << output;
        send("gg");
        ASSERT_TRUE(until("Navigation")) << output;
        send("\033[6~");
        ASSERT_TRUE(until("Lifecycle")) << output;
        send("\033[5~");
        ASSERT_TRUE(until("Navigation")) << output;
        send("G\033[A\033[B");
        ASSERT_TRUE(until("Lifecycle")) << output;
        send(":quit!\r");
        exited();
    }

    TEST_F(TuiTerminal, AppearanceSettingsApplyImmediatelyAndPersistAcrossInvocations) {
        send(":settings\r");
        ASSERT_TRUE(until("Background & themes")) << output;
        send("\033[H\r");
        ASSERT_TRUE(until("background off.")) << output;
        auto preferences = tui::load_appearance(root / "work/config.yaml");
        EXPECT_FALSE(preferences.background);
        send("jjj\r");
        ASSERT_TRUE(until("Appearance saved: GitHub Dark;")) << output;
        send("x");
        ASSERT_TRUE(until("background on.")) << output;
        send(":set theme kez-light\r");
        ASSERT_TRUE(until("Appearance saved: Kez Light; background on.")) << output;
        EXPECT_EQ(tui::load_appearance(root / "work/config.yaml").theme, "kez-light");
        send(":set theme catppuccin-mocha\r:settings background off\r");
        ASSERT_TRUE(until("Appearance saved: Catppuccin Mocha; background off.")) << output;
        preferences = tui::load_appearance(root / "work/config.yaml");
        EXPECT_EQ(preferences.theme, "catppuccin-mocha");
        EXPECT_FALSE(preferences.background);
        EXPECT_EQ(
            YAML::LoadFile((root / "work/config.yaml").string())["settings"]["default_compiler"]
                .Scalar(),
            "system");
        quit();
        launch();
        send(":set\r");
        ASSERT_TRUE(until("Current theme: Catppuccin Mocha")) << output;
        ASSERT_TRUE(until("Background: off")) << output;
        send(":settings reset\r");
        ASSERT_TRUE(until("Appearance saved: Kez Dark; background on.")) << output;
        quit();
    }

    TEST_F(TuiTerminal, InvalidAppearanceCommandsPreservePreferencesAndActiveConfiguration) {
        send(":pkg toy\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        send("ljjjx");
        ASSERT_TRUE(until("✓ feature")) << output;
        send(":settings theme dracula\r");
        ASSERT_TRUE(until("Appearance saved: Dracula;")) << output;
        const auto before = read_file((root / "work/config.yaml").string());
        send(":settings theme missing\r");
        ASSERT_TRUE(until("Unknown theme")) << output;
        send(":settings background maybe\r");
        ASSERT_TRUE(until("Usage: :settings")) << output;
        EXPECT_EQ(read_file((root / "work/config.yaml").string()), before);
        send(":settings\r");
        ASSERT_TRUE(until("Background & themes")) << output;
        send(":pkg\r");
        ASSERT_TRUE(until("CONFIG / toy")) << output;
        ASSERT_TRUE(saved("preserved.yaml")) << output;
        const auto config = YAML::LoadFile((root / "preserved.yaml").string());
        EXPECT_TRUE(
            config["kez"]["toy"]["build"]["configurations"]["options"][0]["enabled"].as<bool>());
        quit();
    }
}  // namespace
