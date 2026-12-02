#include <gtest/gtest.h>
#include <unistd.h>

#include <cli/commands.hpp>
#include <cstdlib>
#include <database/database.hpp>
#include <filesystem>
#include <fstream>
#include <optional>
#include <rebuild/rebuild.hpp>
#include <string>
#include <uconf_generator/uconf_generator.hpp>
#include <unordered_map>
#include <utils/file_utils.hpp>
#include <vector>

namespace {

    /**
     * @brief Constructs a minimal PackageCommands object for testing.
     *
     * Creates a PackageCommands entry with the given package name and a
     * list of dependency package names. A single placeholder command
     * ("echo <package>") is added so the result is a valid, non-empty
     * BashCommandPlan entry.
     *
     * @param package      The name of the package.
     * @param dependencies  The package names this package depends on.
     * @return A fully populated PackageCommands struct.
     */
    PackageCommands make_commands(const std::string& package,
                                  const std::vector<std::string>& dependencies) {
        PackageCommands commands;
        commands.package      = package;
        commands.dependencies = dependencies;
        commands.commands.push_back("echo " + package);
        return commands;
    }

    class RebuildStateFileTest : public ::testing::Test {
       protected:
        void SetUp() override {
            if (const auto home = std::getenv("KEZ_HOME")) previous_home_ = home;
            if (const auto database = std::getenv("KEZ_DB")) previous_database_ = database;
            path_ = std::filesystem::temp_directory_path() /
                    ("kez-rebuild-test-" + std::to_string(getpid()) + "-" +
                     ::testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::remove_all(path_);
            std::filesystem::create_directories(path_);
        }

        void TearDown() override {
            clear_db_cache();
            std::filesystem::remove_all(path_);
            if (previous_home_)
                setenv("KEZ_HOME", previous_home_->c_str(), 1);
            else
                unsetenv("KEZ_HOME");
            if (previous_database_)
                setenv("KEZ_DB", previous_database_->c_str(), 1);
            else
                unsetenv("KEZ_DB");
        }

        void write_state(const std::string& contents) {
            std::ofstream output(path_ / "state.yaml");
            output << contents;
        }

        std::filesystem::path path_;
        std::optional<std::string> previous_home_;
        std::optional<std::string> previous_database_;
    };

    TEST_F(RebuildStateFileTest, RebuildRegeneratesConfigurationAndAcceptsChangesInBothModes) {
        const auto target   = path_ / "applications/configurable";
        const auto home     = path_ / "home";
        const auto database = path_ / "database";
        const auto counter  = path_ / "consumer-builds";
        const auto system   = std::getenv("KEZ_SYSTEM");
        ASSERT_NE(system, nullptr);
        YAML::Node manifest;
        manifest["paths"]["system"] = system;
        for (const std::string name :
             {"applications", "compilers", "mpis", "vendors", "cache", "modulefiles"})
            manifest["paths"][name] = (path_ / name).string();
        manifest["system-stack"]["gcc"] = "11.5.0";
        write_file(home / "manifest.yaml", YAML::Dump(manifest));
        std::filesystem::create_directory_symlink(std::filesystem::path(KEZ_SOURCE_DIR) / "scripts",
                                                  home / "scripts");
        std::filesystem::create_directory_symlink(std::filesystem::path(KEZ_SOURCE_DIR) / "bin",
                                                  home / "bin");
        write_file(database / "gcc/latest.yaml", "recipe: {name: gcc, type: compiler}\n");
        write_file(database / "library/latest.yaml", R"(
recipe:
  name: library
  type: package
  source:
    type: script
    releases: [{version: '2.0'}, {version: '1.0'}]
  build:
    preprocessing: mkdir -p ${library.prefix}
    configurations:
      command: echo version-${library.version}
      options:
        - name: feature
          user_configurable: true
          enabled_format: FEATURE
          enabled_value: {default: new-default}
    postprocessing: test "${library.config.feature}" != fail
)");
        write_file(database / "consumer/latest.yaml",
                   "recipe:\n  name: consumer\n  type: package\n  dependencies: [library]\n"
                   "  build:\n    preprocessing: |-\n      mkdir -p ${consumer.prefix}\n"
                   "      printf 'consumer-${library.version}\\n' >> " +
                       counter.string() + "\n");
        write_file(target / "state.yaml", "state:\n  - library\n  - consumer\n");
        setenv("KEZ_HOME", home.c_str(), 1);
        setenv("KEZ_DB", database.c_str(), 1);
        clear_db_cache();
        const auto preview = [&](CommandArguments arguments) {
            testing::internal::CaptureStdout();
            execute_install(arguments);
            return testing::internal::GetCapturedStdout();
        };
        const auto defaults =
            preview({"--env", "configurable", "--rebuild", "library", "--silence", "--dry-run"});
        EXPECT_NE(defaults.find(R"(echo version-2.0 FEATURE="new-default")"), std::string::npos);
        EXPECT_NE(defaults.find("Instructions for consumer"), std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(target / ".kez/installed"));
        CommandArguments changed = {
            "--env",
            "configurable",
            "--rebuild",
            "library",
            "--silence",
            "--config",
            "library.version=1.0",
            "--config",
            "library.build.configurations.options.feature.enabled_value=chosen"};
        auto dry = changed;
        dry.push_back("--dry-run");
        const auto modified = preview(dry);
        EXPECT_NE(modified.find(R"(echo version-1.0 FEATURE="chosen")"), std::string::npos);
        EXPECT_NE(modified.find("Instructions for consumer"), std::string::npos);
        // Previous recorded commands must not control the regenerated build.
        write_file(target / ".kez/installed/library.yaml",
                   "package: library\ncommands: [echo obsolete]\n");
        EXPECT_EQ(preview(dry).find("obsolete"), std::string::npos);
        EXPECT_EXIT(
            execute_install({"--env", "configurable", "--rebuild", "library", "--silence",
                             "--config", "library.version=1.0", "--config",
                             "library.build.configurations.options.feature.enabled_value=fail"}),
            testing::ExitedWithCode(EXIT_FAILURE), "Command failed");
        EXPECT_TRUE(load_installed_packages(target).empty());
        EXPECT_EQ(load_rebuild_packages(target).size(), 2U);
        execute_install(changed);
        EXPECT_EQ(read_file(counter.string()), "consumer-1.0\n");
        const auto config = gen_user_config({"consumer"}, false, "system");
        write_file(path_ / "custom.yaml", YAML::Dump(config));
        const auto read = preview(
            {"--env", "configurable", "--rebuild", "library", "--silence", "--dry-run", "--read",
             (path_ / "custom.yaml").string(), "--config", "library.version=1.0", "--config",
             "library.build.configurations.options.feature.enabled_value=read-change"});
        EXPECT_NE(read.find(R"(echo version-1.0 FEATURE="read-change")"), std::string::npos);
        EXPECT_NE(read.find("Instructions for consumer"), std::string::npos);
        EXPECT_EXIT(
            execute_install({"--env", "configurable", "--rebuild", "library", "--silence",
                             "--config", "library.version=1.0", "--config",
                             "library.build.configurations.options.feature.enabled_value=fail"}),
            testing::ExitedWithCode(EXIT_FAILURE), "Command failed");
        EXPECT_TRUE(load_installed_packages(target).empty());
        execute_install({"--env", "configurable", "--rebuild", "library", "--silence", "--config",
                         "library.version=1.0", "--config",
                         "library.build.configurations.options.feature.enabled_value=recovered"});
        EXPECT_EQ(read_file(counter.string()), "consumer-1.0\nconsumer-1.0\n");
        EXPECT_NE(read_file((target / "logs/library.log").string()).find("recovered"),
                  std::string::npos);
    }

    TEST_F(RebuildStateFileTest, RebuildPackageNamesUseStateAndRecordsWithoutLoadingSavedCommands) {
        write_state("state:\n  - existing\n");
        EXPECT_EQ(load_rebuild_packages(path_), (std::vector<std::string> {"existing"}));
        write_file(path_ / ".kez/installed/existing.yaml",
                   "package: existing\ncommands: obsolete\n");
        write_file(path_ / ".kez/installed/retry.yaml", "package: retry\ncommands: [echo old]\n");
        EXPECT_EQ(load_rebuild_packages(path_), (std::vector<std::string> {"existing", "retry"}));
        write_state("state:\n");
        EXPECT_EQ(load_rebuild_packages(path_), (std::vector<std::string> {"existing", "retry"}));
        write_file(path_ / ".kez/installed/bad.yaml", "commands: [true]\n");
        EXPECT_EXIT(load_rebuild_packages(path_), testing::ExitedWithCode(EXIT_FAILURE),
                    "missing its package name");
        write_file(path_ / ".kez/installed/bad.yaml", "package: ../outside\n");
        EXPECT_EXIT(load_rebuild_packages(path_), testing::ExitedWithCode(EXIT_FAILURE),
                    "Invalid package name");
    }

    TEST_F(RebuildStateFileTest, LoadsInstalledSequence) {
        write_state("state:\n  - hdf5\n  - h5hut\n  - mpi\n");
        const std::vector<std::string> installed = load_installed_packages(path_);
        EXPECT_EQ(installed, (std::vector<std::string> {"hdf5", "h5hut", "mpi"}));
    }

    TEST_F(RebuildStateFileTest, MissingFileReturnsEmpty) {
        const std::vector<std::string> installed = load_installed_packages(path_);
        EXPECT_TRUE(installed.empty());
    }

    TEST_F(RebuildStateFileTest, EmptyStateReturnsEmpty) {
        write_state("state:\n");
        const std::vector<std::string> installed = load_installed_packages(path_);
        EXPECT_TRUE(installed.empty());
    }

    TEST_F(RebuildStateFileTest, MissingStateKeyReturnsEmpty) {
        write_state("metadata: initialized\n");
        EXPECT_TRUE(load_installed_packages(path_).empty());
    }

    TEST_F(RebuildStateFileTest, RejectsMalformedStateDocuments) {
        write_state("state: installed\n");
        EXPECT_EXIT(static_cast<void>(load_installed_packages(path_)),
                    ::testing::ExitedWithCode(EXIT_FAILURE), "state.*must be a sequence");

        write_state("state:\n  - valid\n  - {package: invalid}\n");
        EXPECT_EXIT(static_cast<void>(load_installed_packages(path_)),
                    ::testing::ExitedWithCode(EXIT_FAILURE), "non-scalar package entry");

        write_state("state: [unterminated\n");
        EXPECT_EXIT(static_cast<void>(load_installed_packages(path_)),
                    ::testing::ExitedWithCode(EXIT_FAILURE), "Failed to parse YAML file");
    }

    TEST(BuildDependentsMap, InvertsEdges) {
        BashCommandPlan plan;
        plan.push_back(make_commands("a", {"b"}));
        plan.push_back(make_commands("b", {"c"}));
        plan.push_back(make_commands("c", {}));

        const std::unordered_map<std::string, std::vector<std::string>> dependents =
            build_dependents_map(plan);
        ASSERT_EQ(dependents.count("b"), 1u);
        EXPECT_EQ(dependents.at("b"), (std::vector<std::string> {"a"}));
        ASSERT_EQ(dependents.count("c"), 1u);
        EXPECT_EQ(dependents.at("c"), (std::vector<std::string> {"b"}));
        EXPECT_EQ(dependents.count("a"), 0u);
    }

    TEST(BuildDependentsMap, DeduplicatesRepeatedEdges) {
        const BashCommandPlan plan = {make_commands("application", {"library", "library"}),
                                      make_commands("library", {})};
        const auto dependents      = build_dependents_map(plan);
        ASSERT_EQ(dependents.count("library"), 1u);
        EXPECT_EQ(dependents.at("library"), (std::vector<std::string> {"application"}));
    }

    TEST(ComputeRebuildSet, TransitiveClosureFromLeaf) {
        // c is the leaf; b depends on c; a depends on b. Rebuilding c rebuilds all three.
        BashCommandPlan plan;
        plan.push_back(make_commands("a", {"b"}));
        plan.push_back(make_commands("b", {"c"}));
        plan.push_back(make_commands("c", {}));

        const std::vector<std::string> rebuild_set = compute_rebuild_set(plan, "c");
        // Emitted in plan order: a, b, c.
        EXPECT_EQ(rebuild_set, (std::vector<std::string> {"a", "b", "c"}));
    }

    TEST(ComputeRebuildSet, RebuildingTopKeepsOnlyItself) {
        BashCommandPlan plan;
        plan.push_back(make_commands("a", {"b"}));
        plan.push_back(make_commands("b", {"c"}));
        plan.push_back(make_commands("c", {}));

        const std::vector<std::string> rebuild_set = compute_rebuild_set(plan, "a");
        EXPECT_EQ(rebuild_set, (std::vector<std::string> {"a"}));
    }

    TEST(ComputeRebuildSet, DiamondClosureHasNoDuplicates) {
        // d depends on b and c; both depend on a. Rebuilding a rebuilds b, c, d once each.
        BashCommandPlan plan;
        plan.push_back(make_commands("d", {"b", "c"}));
        plan.push_back(make_commands("b", {"a"}));
        plan.push_back(make_commands("c", {"a"}));
        plan.push_back(make_commands("a", {}));

        const std::vector<std::string> rebuild_set = compute_rebuild_set(plan, "a");
        EXPECT_EQ(rebuild_set, (std::vector<std::string> {"d", "b", "c", "a"}));
    }

    TEST(ComputeRebuildSet, TerminatesOnCyclesAndIgnoresUnknownTargets) {
        const BashCommandPlan cyclic = {make_commands("a", {"b"}), make_commands("b", {"a"})};
        EXPECT_EQ(compute_rebuild_set(cyclic, "a"), (std::vector<std::string> {"a", "b"}));
        EXPECT_TRUE(compute_rebuild_set(cyclic, "missing").empty());
    }

    TEST(FilterPlan, KeepsOnlyListedPackagesInOrder) {
        BashCommandPlan plan;
        plan.push_back(make_commands("a", {"b"}));
        plan.push_back(make_commands("b", {"c"}));
        plan.push_back(make_commands("c", {"mpi"}));

        const BashCommandPlan filtered = filter_plan(plan, {"b", "c"});
        ASSERT_EQ(filtered.size(), 2u);
        EXPECT_EQ(filtered[0].package, "b");
        EXPECT_EQ(filtered[1].package, "c");
        // Edges are preserved untouched (install.sh ignores edges to absent packages).
        EXPECT_EQ(filtered[1].dependencies, (std::vector<std::string> {"mpi"}));
    }

    TEST(FilterPlan, IgnoresDuplicateAndUnknownKeepEntries) {
        const BashCommandPlan plan     = {make_commands("a", {}), make_commands("b", {})};
        const BashCommandPlan filtered = filter_plan(plan, {"b", "b", "missing"});
        ASSERT_EQ(filtered.size(), 1u);
        EXPECT_EQ(filtered.front().package, "b");
        EXPECT_TRUE(filter_plan(plan, {}).empty());
    }

}  // namespace
