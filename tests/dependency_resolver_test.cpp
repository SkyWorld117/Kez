/**
 * @file dependency_resolver_test.cpp
 * @brief Tests for the dependency resolution pipeline.
 *
 * This test suite covers the core components of dependency resolution:
 *   - Extraction of essential and optional dependencies from typed database fields.
 *   - Topological sorting of dependency graphs, including cycle detection.
 *   - Resolution of abstract packages (via advice/heuristics), compiler build
 *     prerequisites and system-package boundaries.
 *   - Interactive (stdin-driven) build-option selection, derived optional
 *     dependencies, and abstract-package implementations.
 *   - An integration test that exercises the full resolver against the real
 *     database to verify shared-implementation deduplication and ordering.
 *
 * Each test constructs isolated temporary directories for database and
 * heuristics files, and restores the original environment on teardown.
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <database/database.hpp>
#include <dependency_resolver/optional_dependencies.hpp>
#include <dependency_resolver/requirements.hpp>
#include <dependency_resolver/resolve_dependencies.hpp>
#include <dependency_resolver/toposort.hpp>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>

namespace {

    /**
     * @brief RAII helper that saves environment-variable state and restores it
     *        on destruction.
     *
     * Restores happen in reverse order of `set()` calls (stack order). A
     * variable that was unset before the first `set()` call is unset again
     * on restore; one that had a previous value is restored to that value.
     *
     * Edge cases handled:
     *   - Variables that did not previously exist are correctly unset.
     *   - Multiple overlapping saves of the same variable: each `set()`
     *     snapshots the *current* value, so the outermost restore wins.
     */
    class ScopedEnvironment {
       public:
        ~ScopedEnvironment() {
            for (auto current = previous_.rbegin(); current != previous_.rend(); ++current) {
                if (current->second.has_value()) {
                    setenv(current->first.c_str(), current->second->c_str(), 1);
                } else {
                    unsetenv(current->first.c_str());
                }
            }
        }

        void set(const std::string& name, const std::string& value) {
            const char* current = std::getenv(name.c_str());
            previous_.emplace_back(
                name, current == nullptr ? std::nullopt : std::optional<std::string>(current));
            setenv(name.c_str(), value.c_str(), 1);
        }

       private:
        std::vector<std::pair<std::string, std::optional<std::string>>> previous_;
    };

    class TemporaryResolverDatabase : public ::testing::Test {
       protected:
        void SetUp() override {
            remember_environment("KEZ_DB", previous_database_);
            remember_environment("KEZ_HOME", previous_home_);
            remember_environment("KEZ_ARCH", previous_architecture_);

            path_ = std::filesystem::temp_directory_path() /
                    ("kez-dependency-resolver-test-" + std::to_string(getpid()) + "-" +
                     ::testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::remove_all(path_);
            std::filesystem::create_directories(path_ / "database");
            std::filesystem::create_directories(path_ / "heuristics");
            setenv("KEZ_DB", (path_ / "database").c_str(), 1);
            setenv("KEZ_HOME", path_.c_str(), 1);
            setenv("KEZ_ARCH", "x86_64", 1);
            clear_db_cache();
        }

        void TearDown() override {
            clear_db_cache();
            std::filesystem::remove_all(path_);
            restore_environment("KEZ_DB", previous_database_);
            restore_environment("KEZ_HOME", previous_home_);
            restore_environment("KEZ_ARCH", previous_architecture_);
        }

        static void remember_environment(const char* name, std::optional<std::string>& previous) {
            const char* value = std::getenv(name);
            if (value != nullptr) {
                previous = value;
            }
        }

        static void restore_environment(const char* name,
                                        const std::optional<std::string>& previous) {
            if (previous.has_value()) {
                setenv(name, previous->c_str(), 1);
            } else {
                unsetenv(name);
            }
        }

        void write_package(const std::string& package, const std::string& contents) const {
            write_package_config(package, "latest.yaml", contents);
        }

        void write_package_config(const std::string& package, const std::string& filename,
                                  const std::string& contents) const {
            const std::filesystem::path directory = path_ / "database" / package;
            std::filesystem::create_directories(directory);
            std::ofstream output(directory / filename);
            ASSERT_TRUE(output.good());
            output << contents;
        }

        void write_advice(const std::string& contents) const {
            std::ofstream output(path_ / "heuristics" / "advice.yaml");
            ASSERT_TRUE(output.good());
            output << contents;
        }

        std::filesystem::path path_;
        std::optional<std::string> previous_database_;
        std::optional<std::string> previous_home_;
        std::optional<std::string> previous_architecture_;
    };

    std::unordered_set<std::string> as_set(const std::vector<std::string>& values) {
        return {values.begin(), values.end()};
    }

    bool appears_before(const std::vector<std::string>& values, const std::string& first,
                        const std::string& second) {
        return std::find(values.begin(), values.end(), first) <
               std::find(values.begin(), values.end(), second);
    }

    TEST_F(TemporaryResolverDatabase, ExplicitProvidersAreValidatedAndDoNotChangeAdvice) {
        write_package("application",
                      "recipe: {name: application, type: package, dependencies: [mpi]}\n");
        write_package("mpi",
                      "recipe: {name: mpi, type: abstract, implementations: [first, second]}\n");
        write_package("first", "recipe: {name: first, type: mpi}\n");
        write_package("second", "recipe: {name: second, type: mpi}\n");
        write_advice("advice: {mpi: {x86_64: first}}\n");
        EXPECT_EQ(resolve_dependencies({"application"}, false, nullptr, {}, {{"mpi", "second"}})
                      .abstract_packages.at("mpi"),
                  "second");
        EXPECT_EQ(resolve_dependencies({"application"}, false).abstract_packages.at("mpi"),
                  "first");
        EXPECT_EXIT(static_cast<void>(resolve_dependencies({"application"}, false, nullptr, {},
                                                           {{"mpi", "application"}})),
                    ::testing::ExitedWithCode(EXIT_FAILURE), "does not implement");
    }

    TEST_F(TemporaryResolverDatabase, ExtractsDependenciesFromTypedDatabaseFields) {
        write_package("root", R"(
recipe:
  name: root
  type: package
  dependencies: [required]
  build:
    configurations:
      environment:
        - name: ROOT_ENV
          requires: [environment-optional, shared]
          default: value
      options:
        - name: root-option
          requires: [option-optional, shared]
    stages:
      - target: build
        configurations:
          options:
            - name: stage-option
              requires: [stage-optional]
)");

        EXPECT_EQ(get_db_config("root")->dependencies,
                  std::vector<Dependency>({Dependency {"required", {}}}));
        EXPECT_EQ(get_optional_dependencies("root"),
                  std::vector<std::string>(
                      {"environment-optional", "shared", "option-optional", "stage-optional"}));
    }

    TEST_F(TemporaryResolverDatabase, ExtractsOptionalDependenciesWithoutDatabaseLookup) {
        GenericPackageConfig config;
        config.name = "not-present-in-database";

        EnvironmentVariable environment;
        environment.name = "PATHS";
        environment.
            requires
        = {"environment-optional", "shared"};

        BuildOption option;
        option.name = "feature";
        option.
            requires
        = {"shared", "option-optional"};

        BuildConfiguration common;
        common.environment.push_back(environment);
        common.options.push_back(option);

        BuildOption stage_option;
        stage_option.name = "stage-feature";
        stage_option.
            requires
        = {"stage-optional"};
        BuildConfiguration stage_configuration;
        stage_configuration.options.push_back(stage_option);

        Build build;
        build.configurations = common;
        build.stages.push_back(BuildStage {"build", true, stage_configuration});
        config.build = build;

        EXPECT_EQ(get_optional_dependencies(config),
                  (std::vector<std::string> {"environment-optional", "shared", "option-optional",
                                             "stage-optional"}));
    }

    TEST(DependencyTopologicalSort, OrdersDependenciesFirstAndDetectsCycles) {
        const DependencyGraph linear = {
            {"application", {"library"}}, {"library", {"runtime"}}, {"runtime", {}}};
        EXPECT_EQ(topological_sort(linear),
                  std::vector<std::string>({"runtime", "library", "application"}));

        const DependencyGraph referenced_only = {{"application", {"library"}}};
        EXPECT_EQ(topological_sort(referenced_only),
                  std::vector<std::string>({"library", "application"}));

        const DependencyGraph cyclic = {{"a", {"b"}}, {"b", {"c"}}, {"c", {"a"}}};
        EXPECT_EXIT(static_cast<void>(topological_sort(cyclic)),
                    ::testing::ExitedWithCode(EXIT_FAILURE),
                    "Dependency cycle detected: a -> b -> c -> a");
    }

    TEST(DependencyRequirements, AcceptsConcreteAndSelectedAbstractDependencies) {
        const AbstractPackageSelections selections             = {{"blas", "openblas"}};
        const std::vector<std::string> vector_dependencies     = {"compiler", "openblas"};
        const std::unordered_set<std::string> set_dependencies = {"compiler", "openblas"};

        EXPECT_TRUE(requirements_satisfied({}, vector_dependencies, selections));
        EXPECT_TRUE(requirements_satisfied({"compiler", "blas"}, vector_dependencies, selections));
        EXPECT_TRUE(requirements_satisfied({"compiler", "blas"}, set_dependencies, selections));
        EXPECT_FALSE(requirements_satisfied({"missing"}, vector_dependencies, selections));
        EXPECT_FALSE(
            requirements_satisfied({"blas"}, std::vector<std::string> {"compiler"}, selections));
        EXPECT_FALSE(requirements_satisfied({"lapack"}, set_dependencies, selections));
    }

    TEST_F(TemporaryResolverDatabase, ResolvesAbstractAndBoundaryPackagesWithoutLeakingState) {
        write_advice(R"(
advice:
  abstract-api:
    x86_64: implementation
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [required, abstract-api, system-library, compiler]
  build:
    configurations:
      options:
        - name: optional-feature
          user_configurable: true
          requires: [optional-library]
        - name: unavailable-feature
          user_configurable: true
          requires: [missing-library]
)");
        write_package("required", R"(
recipe:
  name: required
  type: package
  dependencies: [transitive]
)");
        write_package("transitive", "recipe: {name: transitive, type: package}\n");
        write_package("abstract-api", R"(
recipe:
  name: abstract-api
  type: abstract
  implementations: [implementation]
)");
        write_package("implementation", R"(
recipe:
  name: implementation
  type: package
  dependencies: [implementation-child]
)");
        write_package("implementation-child",
                      "recipe: {name: implementation-child, type: package}\n");
        write_package("optional-library", "recipe: {name: optional-library, type: package}\n");
        write_package("system-library", R"(
recipe:
  name: system-library
  type: system
  dependencies: [ignored-system-child]
)");
        write_package("compiler", R"(
recipe:
  name: compiler
  type: compiler
  dependencies: [compiler-core]
)");
        write_package("compiler-core", "recipe: {name: compiler-core, type: package}\n");
        write_package("standalone", "recipe: {name: standalone, type: package}\n");

        testing::internal::CaptureStdout();
        const DependencyResolution result = resolve_dependencies({"application"}, false);
        const std::string output          = testing::internal::GetCapturedStdout();

        const std::unordered_set<std::string> expected_all = {
            "application",          "required",       "transitive", "implementation",
            "implementation-child", "system-library", "compiler",   "optional-library",
            "compiler-core"};
        EXPECT_EQ(as_set(result.all_packages), expected_all);
        EXPECT_EQ(as_set(result.buildable_packages),
                  std::unordered_set<std::string>(
                      {"application", "required", "transitive", "implementation",
                       "implementation-child", "compiler", "compiler-core", "optional-library"}));
        EXPECT_EQ(result.abstract_packages.at("abstract-api"), "implementation");
        EXPECT_TRUE(appears_before(result.all_packages, "application", "required"));
        EXPECT_TRUE(appears_before(result.all_packages, "required", "transitive"));
        EXPECT_TRUE(appears_before(result.all_packages, "implementation", "implementation-child"));
        EXPECT_NE(
            result.all_packages.end(),
            std::find(result.all_packages.begin(), result.all_packages.end(), "optional-library"));
        EXPECT_EQ(
            result.all_packages.end(),
            std::find(result.all_packages.begin(), result.all_packages.end(), "missing-library"));
        EXPECT_EQ(result.all_packages.end(),
                  std::find(result.all_packages.begin(), result.all_packages.end(),
                            "ignored-system-child"));
        EXPECT_TRUE(appears_before(result.all_packages, "compiler", "compiler-core"));
        EXPECT_NE(output.find("Selected implementation for 'abstract-api': implementation"),
                  std::string::npos);
        EXPECT_NE(output.find("Include optional dependency: optional-library"), std::string::npos);
        EXPECT_NE(output.find("Skip unavailable optional dependency: missing-library"),
                  std::string::npos);

        const DependencyResolution second = resolve_dependencies({"standalone"}, false);
        EXPECT_EQ(second.all_packages, std::vector<std::string>({"standalone"}));
        EXPECT_TRUE(second.abstract_packages.empty());

        const DependencyResolution compiler = resolve_dependencies({"compiler"}, false);
        EXPECT_EQ(compiler.all_packages, std::vector<std::string>({"compiler", "compiler-core"}));
    }

    TEST_F(TemporaryResolverDatabase, CombinesConstraintsBeforeBuildingSharedDependencyGraph) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [facade, library@<2.0.0]
)");
        write_package("facade", R"(
recipe:
  name: facade
  type: package
  dependencies: [library]
)");
        write_package("library", R"(
recipe:
  name: library
  type: package
  source:
    type: tarball
    releases:
      - version: 2.1.0
        url: https://example.invalid/library-2.1.0.tar.gz
  dependencies: [latest-child]
)");
        write_package_config("library", "1.5.0-1.5.0.yaml", R"(
recipe:
  name: library
  type: package
  source:
    type: tarball
    releases:
      - version: 1.5.0
        url: https://example.invalid/library-1.5.0.tar.gz
  dependencies: [legacy-child]
)");
        write_package("latest-child", "recipe: {name: latest-child, type: package}\n");
        write_package("legacy-child", "recipe: {name: legacy-child, type: package}\n");

        const DependencyResolution result = resolve_dependencies({"application"}, false);

        EXPECT_EQ(result.package_versions.at("library"), "1.5.0");
        EXPECT_EQ(
            as_set(result.all_packages),
            std::unordered_set<std::string>({"application", "facade", "library", "legacy-child"}));
        EXPECT_EQ(result.all_packages.end(), std::find(result.all_packages.begin(),
                                                       result.all_packages.end(), "latest-child"));
    }

    TEST_F(TemporaryResolverDatabase, AbstractMpiTargetsTraverseTheirBuildDependencies) {
        write_advice("advice: {mpi: {x86_64: implementation}}\n");
        write_package("mpi",
                      "recipe: {name: mpi, type: abstract, implementations: [implementation]}\n");
        write_package("implementation",
                      "recipe: {name: implementation, type: mpi, dependencies: [helper]}\n");
        write_package("helper", "recipe: {name: helper, type: package}\n");
        EXPECT_EQ(as_set(resolve_dependencies({"mpi"}, false).all_packages),
                  (std::unordered_set<std::string> {"implementation", "helper"}));
        EXPECT_EQ(resolve_dependencies({"implementation"}, false).all_packages,
                  (std::vector<std::string> {"implementation", "helper"}));
    }

    TEST_F(TemporaryResolverDatabase, ResolvesLongGraphsWithSharedConstrainedDependencies) {
        write_package("shared", R"(
recipe:
  name: shared
  type: package
  source:
    type: script
    releases: [{version: '2.0'}, {version: '1.0'}]
)");
        constexpr int length = 200;
        for (int index = 0; index < length; ++index) {
            const auto name = "chain" + std::to_string(index);
            write_package(
                name,
                "recipe:\n  name: " + name + "\n  type: package\n  dependencies: [shared@>=2.0" +
                    (index + 1 < length ? ", chain" + std::to_string(index + 1) : "") + "]\n");
        }
        const auto resolved = resolve_dependencies({"chain0"}, false);
        EXPECT_EQ(resolved.all_packages.size(), length + 1U);
        EXPECT_EQ(as_set(resolved.all_packages).size(), length + 1U);
        EXPECT_TRUE(appears_before(resolved.all_packages, "chain0", "chain199"));
        EXPECT_TRUE(appears_before(resolved.all_packages, "chain199", "shared"));
        ASSERT_EQ(resolved.package_versions.size(), 1U);
        EXPECT_EQ(resolved.package_versions.at("shared"), "2.0");
    }

    TEST_F(TemporaryResolverDatabase, KeepsHighestCompatibleReleasePreferenceForUnsortedRecipes) {
        write_package("root", "recipe: {name: root, type: package, dependencies: [library@>=1.0]}");
        write_package("library", R"(
recipe:
  name: library
  type: package
  source:
    type: script
    releases: [{version: '2.0'}, {version: '3.0'}, {version: '1.0'}]
)");
        const auto resolved = resolve_dependencies({"root"}, false);
        EXPECT_EQ(resolved.package_versions.at("library"), "3.0");
    }

    TEST_F(TemporaryResolverDatabase, DoesNotInspectDependenciesOfAKnownIncompatibleDefault) {
        write_package("root", "recipe: {name: root, type: package, dependencies: [library@<=1.0]}");
        write_package("library", R"(
recipe:
  name: library
  type: package
  dependencies: [not-in-this-database]
  source:
    type: script
    releases: [{version: '2.0'}]
)");
        write_package_config("library", "1.0-1.0.yaml", R"(
recipe:
  name: library
  type: package
  source:
    type: script
    releases: [{version: '1.0'}]
)");
        const auto resolved = resolve_dependencies({"root"}, false);
        EXPECT_EQ(resolved.package_versions.at("library"), "1.0");
        EXPECT_EQ(as_set(resolved.all_packages),
                  (std::unordered_set<std::string> {"root", "library"}));
    }

    TEST_F(TemporaryResolverDatabase, DiscardsConstraintsFromUnselectedLatestRecipes) {
        write_package("root", "recipe: {name: root, type: package, "
                              "dependencies: [library@<=1.0, helper@<=1.0]}\n");
        write_package("library", R"(
recipe:
  name: library
  type: package
  dependencies: [helper@>=2.0]
  source:
    type: script
    releases: [{version: '2.0'}]
)");
        write_package_config("library", "1.0-1.0.yaml", R"(
recipe:
  name: library
  type: package
  dependencies: [helper@<=1.0]
  source:
    type: script
    releases: [{version: '1.0'}]
)");
        write_package("helper", R"(
recipe:
  name: helper
  type: package
  source:
    type: script
    releases: [{version: '2.0'}, {version: '1.0'}]
)");
        const auto result = resolve_dependencies({"root"}, false);
        EXPECT_EQ(result.package_versions.at("library"), "1.0");
        EXPECT_EQ(result.package_versions.at("helper"), "1.0");
    }

    TEST_F(TemporaryResolverDatabase, BacktracksWhenOnlyAnOlderRecipeHasCompatibleDependencies) {
        write_package("root", "recipe: {name: root, type: package, "
                              "dependencies: [library, helper@<=1.0]}\n");
        write_package("library", R"(
recipe:
  name: library
  type: package
  dependencies: [helper@>=2.0, latest-only]
  source:
    type: script
    releases: [{version: '2.0'}]
)");
        write_package_config("library", "1.0-1.0.yaml", R"(
recipe:
  name: library
  type: package
  dependencies: [helper@<=1.0, legacy-only]
  source:
    type: script
    releases: [{version: '1.0'}]
)");
        write_package("helper", R"(
recipe:
  name: helper
  type: package
  source:
    type: script
    releases: [{version: '2.0'}, {version: '1.0'}]
)");
        write_package("latest-only", "recipe: {name: latest-only, type: package}\n");
        write_package("legacy-only", "recipe: {name: legacy-only, type: package}\n");
        const auto result = resolve_dependencies({"root"}, false);
        EXPECT_EQ(result.package_versions.at("library"), "1.0");
        EXPECT_EQ(as_set(result.all_packages),
                  std::unordered_set<std::string>({"root", "library", "helper", "legacy-only"}));
    }

    TEST_F(TemporaryResolverDatabase, AppliesAndValidatesTransitiveAndLatestVersionOverrides) {
        write_package("root",
                      "recipe: {name: root, type: package, dependencies: [library@<2.0]}\n");
        write_package("library", R"(
recipe:
  name: library
  type: package
  source:
    type: script
    releases: [{version: '2.0'}, {version: '1.0'}]
)");
        const auto pinned = resolve_dependencies({"root"}, false, nullptr, {{"library", "1.0"}});
        EXPECT_EQ(pinned.package_versions.at("library"), "1.0");
        const auto local =
            resolve_dependencies({"root"}, false, nullptr, {{"library", "1.0@/local/source"}});
        EXPECT_EQ(local.package_versions.at("library"), "1.0@/local/source");
        EXPECT_EXIT(resolve_dependencies({"root"}, false, nullptr, {{"library", "2.0"}}),
                    testing::ExitedWithCode(EXIT_FAILURE), "No available version of 'library'");
        EXPECT_EXIT(resolve_dependencies({"root"}, false, nullptr, {{"library", "latest"}}),
                    testing::ExitedWithCode(EXIT_FAILURE), "No available version of 'library'");
    }

    TEST_F(TemporaryResolverDatabase, BacktracksFromCyclesIntroducedByLatestRecipes) {
        write_package("root", "recipe: {name: root, type: package, dependencies: [library]}\n");
        write_package("library", R"(
recipe:
  name: library
  type: package
  dependencies: [root]
  source:
    type: script
    releases: [{version: '2.0'}]
)");
        write_package_config("library", "1.0-1.0.yaml", R"(
recipe:
  name: library
  type: package
  source:
    type: script
    releases: [{version: '1.0'}]
)");
        EXPECT_EQ(resolve_dependencies({"root"}, false).package_versions.at("library"), "1.0");
        EXPECT_EXIT(resolve_dependencies({"root"}, false, nullptr, {{"library", "2.0"}}),
                    testing::ExitedWithCode(EXIT_FAILURE), "Dependency cycle detected");
    }

    TEST_F(TemporaryResolverDatabase, RejectsConflictingConstraintsFromDifferentParents) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [left, right]
)");
        write_package("left", R"(
recipe:
  name: left
  type: package
  dependencies: [library@<2.0.0]
)");
        write_package("right", R"(
recipe:
  name: right
  type: package
  dependencies: [library@>=2.0.0]
)");
        write_package("library", R"(
recipe:
  name: library
  type: package
  source:
    type: tarball
    releases:
      - version: 2.1.0
        url: https://example.invalid/library-2.1.0.tar.gz
)");
        write_package_config("library", "1.5.0-1.5.0.yaml", R"(
recipe:
  name: library
  type: package
  source:
    type: tarball
    releases:
      - version: 1.5.0
        url: https://example.invalid/library-1.5.0.tar.gz
)");

        EXPECT_EXIT(static_cast<void>(resolve_dependencies({"application"}, false)),
                    ::testing::ExitedWithCode(EXIT_FAILURE),
                    "No available version of 'library' satisfies");
    }

    TEST_F(TemporaryResolverDatabase, InteractiveModeDerivesOptionalAndSelectsAbstractPackages) {
        write_advice(R"(
advice:
  abstract-api:
    x86_64: implementation
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [abstract-api]
  build:
    configurations:
      options:
        - name: optional-feature
          user_configurable: true
          requires: [optional-library]
)");
        write_package("abstract-api", R"(
recipe:
  name: abstract-api
  type: abstract
  implementations: [implementation]
)");
        write_package("implementation", "recipe: {name: implementation, type: package}\n");
        write_package("optional-library", "recipe: {name: optional-library, type: package}\n");

        std::istringstream input("y\n implementation \n");
        std::streambuf* previous_input = std::cin.rdbuf(input.rdbuf());
        testing::internal::CaptureStdout();
        const DependencyResolution result = resolve_dependencies({"application"}, true);
        static_cast<void>(testing::internal::GetCapturedStdout());
        std::cin.rdbuf(previous_input);

        EXPECT_EQ(
            as_set(result.all_packages),
            std::unordered_set<std::string>({"application", "implementation", "optional-library"}));
        EXPECT_EQ(result.abstract_packages.at("abstract-api"), "implementation");

        std::istringstream excluded_input("n\n implementation \n");
        previous_input = std::cin.rdbuf(excluded_input.rdbuf());
        testing::internal::CaptureStdout();
        const DependencyResolution excluded = resolve_dependencies({"application"}, true);
        static_cast<void>(testing::internal::GetCapturedStdout());
        std::cin.rdbuf(previous_input);

        EXPECT_EQ(as_set(excluded.all_packages),
                  std::unordered_set<std::string>({"application", "implementation"}));
        EXPECT_EQ(excluded.abstract_packages.at("abstract-api"), "implementation");
    }

    TEST(DependencyResolverIntegration, ResolvesARepositoryPackageWithSharedImplementations) {
        ScopedEnvironment environment;
        environment.set("KEZ_DB", (std::filesystem::path(KEZ_SOURCE_DIR) / "database").string());
        environment.set("KEZ_HOME", KEZ_SOURCE_DIR);
        environment.set("KEZ_ARCH", "x86_64");
        clear_db_cache();

        testing::internal::CaptureStdout();
        const DependencyResolution result = resolve_dependencies({"conquest"}, false);
        static_cast<void>(testing::internal::GetCapturedStdout());
        clear_db_cache();

        EXPECT_EQ(result.abstract_packages.at("blas"), "intel-oneapi-mkl");
        EXPECT_EQ(result.abstract_packages.at("lapack"), "intel-oneapi-mkl");
        EXPECT_EQ(result.abstract_packages.at("fftw3-api"), "intel-oneapi-mkl");
        EXPECT_EQ(result.abstract_packages.at("scalapack"), "intel-oneapi-mkl");
        EXPECT_EQ(result.abstract_packages.at("mpi"), "openmpi");
        EXPECT_EQ(
            std::count(result.all_packages.begin(), result.all_packages.end(), "intel-oneapi-mkl"),
            1);
        EXPECT_TRUE(appears_before(result.all_packages, "conquest", "intel-oneapi-mkl"));
    }

}  // namespace
