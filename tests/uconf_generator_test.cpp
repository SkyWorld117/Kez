/**
 * @file    uconf_generator_test.cpp
 * @brief   Unit tests for the user-config generation pipeline.
 *
 * Tests cover the individual filter components (`configurations_filter`,
 * `options_filter`, `stages_filter`) as well as the top-level
 * `gen_user_config` entry point.  The test fixture `TemporaryGeneratorDatabase`
 * sets up an ephemeral KEZ environment with a minimal database, heuristics
 * tree, and manifest so that tests can exercise real YAML parsing and
 * filtering.
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <database/database.hpp>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <uconf_generator/configurations_filter.hpp>
#include <uconf_generator/options_filter.hpp>
#include <uconf_generator/stages_filter.hpp>
#include <uconf_generator/uconf_generator.hpp>
#include <uconf_parser/user_config_parser.hpp>
#include <unordered_set>
#include <vector>

namespace {

    /**
     * Test fixture that creates a temporary KEZ environment for user-config
     * generation tests.
     *
     * On SetUp the fixture:
     *   - Saves the current `KEZ_DB`, `KEZ_HOME`, `KEZ_WORKDIR`, and
     *     `KEZ_ARCH` environment variables for later restoration.
     *   - Creates a temporary directory with subdirectories for `database`,
     *     `heuristics`, `mpis`, and `vendors`.
     *   - Sets those environment variables to point into the temp directory
     *     and forces `KEZ_ARCH` to `x86_64`.
     *   - Writes a minimal `manifest.yaml`.
     *   - Clears the database cache so that tests start from a clean slate.
     *
     * On TearDown it removes the temporary directory and restores the original
     * environment variables.
     *
     * Helper methods `write_package` and `write_file` let derived code quickly
     * populate the temporary database and filesystem.
     */
    class TemporaryGeneratorDatabase : public ::testing::Test {
       protected:
        void SetUp() override {
            remember_environment("KEZ_DB", previous_database_);
            remember_environment("KEZ_HOME", previous_home_);
            remember_environment("KEZ_WORKDIR", previous_work_directory_);
            remember_environment("KEZ_ARCH", previous_architecture_);

            path_ = std::filesystem::temp_directory_path() /
                    ("kez-user-config-generator-test-" + std::to_string(getpid()) + "-" +
                     ::testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::remove_all(path_);
            std::filesystem::create_directories(path_ / "database");
            std::filesystem::create_directories(path_ / "heuristics");
            std::filesystem::create_directories(path_ / "mpis");
            std::filesystem::create_directories(path_ / "vendors");
            setenv("KEZ_DB", (path_ / "database").c_str(), 1);
            setenv("KEZ_HOME", path_.c_str(), 1);
            setenv("KEZ_WORKDIR", path_.c_str(), 1);
            setenv("KEZ_ARCH", "x86_64", 1);
            write_file(path_ / "manifest.yaml", R"(
paths:
  mpis: mpis
  vendors: vendors
system-stack:
  gcc: 11.5.0
)");
            clear_db_cache();
        }

        void TearDown() override {
            clear_db_cache();
            std::filesystem::remove_all(path_);
            restore_environment("KEZ_DB", previous_database_);
            restore_environment("KEZ_HOME", previous_home_);
            restore_environment("KEZ_WORKDIR", previous_work_directory_);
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

        void write_file(const std::filesystem::path& path, const std::string& contents) const {
            std::filesystem::create_directories(path.parent_path());
            std::ofstream output(path);
            ASSERT_TRUE(output.good());
            output << contents;
        }

        std::filesystem::path path_;
        std::optional<std::string> previous_database_;
        std::optional<std::string> previous_home_;
        std::optional<std::string> previous_work_directory_;
        std::optional<std::string> previous_architecture_;
    };

    std::unordered_set<std::string> as_set(const YAML::Node& sequence) {
        const std::vector<std::string> values = sequence.as<std::vector<std::string>>();
        return {values.begin(), values.end()};
    }

    YAML::Node find_option(const YAML::Node& options, const std::string& name) {
        for (YAML::Node option : options) {
            if (option["name"].as<std::string>() == name) {
                return option;
            }
        }
        ADD_FAILURE() << "Missing option: " << name;
        return YAML::Node();
    }

    bool has_option(const YAML::Node& options, const std::string& name) {
        for (YAML::Node option : options) {
            if (option["name"].as<std::string>() == name) {
                return true;
            }
        }
        return false;
    }

    TEST(UserConfigFilters, ConvertTypedUserConfigurableFieldsAndResolveAbstractRequirements) {
        BuildConfiguration configuration;

        EnvironmentVariable environment;
        environment.name              = "MPICC";
        environment.description       = "MPI C compiler";
        environment.user_configurable = true;
        environment.
            requires
        = {"mpi"};
        environment.value.default_value = "${mpi.c}";
        configuration.environment.push_back(environment);

        EnvironmentVariable unavailable;
        unavailable.name              = "MISSING";
        unavailable.user_configurable = true;
        unavailable.
            requires
        = {"not-selected"};
        unavailable.value.default_value = "unused";
        configuration.environment.push_back(unavailable);

        BuildOption feature;
        feature.name                         = "feature";
        feature.description                  = "Optional feature";
        feature.user_configurable            = true;
        feature.enabled                      = ConfigurableValue<bool> {};
        feature.enabled->default_value       = false;
        feature.enabled_value                = ConfigurableValue<std::string> {};
        feature.enabled_value->default_value = "enabled-value";
        feature.disabled_format              = "--without-feature";
        feature.
            requires
        = {"mpi"};
        configuration.options.push_back(feature);

        BuildOption default_enabled;
        default_enabled.name              = "default-enabled";
        default_enabled.user_configurable = true;
        configuration.options.push_back(default_enabled);

        BuildOption hidden;
        hidden.name              = "hidden";
        hidden.user_configurable = false;
        configuration.options.push_back(hidden);

        const std::vector<std::string> dependencies       = {"openmpi"};
        const AbstractPackageSelections abstract_packages = {{"mpi", "openmpi"}};
        const YAML::Node result =
            filtered_configurations(configuration, dependencies, abstract_packages);

        ASSERT_EQ(result["environment"].size(), 1U);
        EXPECT_EQ(result["environment"][0]["name"].as<std::string>(), "MPICC");
        EXPECT_EQ(result["environment"][0]["value"].as<std::string>(), "${mpi.c}");
        EXPECT_EQ(result["environment"][0]["requires"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"mpi"}));

        ASSERT_EQ(result["options"].size(), 2U);
        const YAML::Node feature_output = result["options"][0];
        EXPECT_FALSE(feature_output["enabled"].as<bool>());
        EXPECT_EQ(feature_output["enabled_value"].as<std::string>(), "enabled-value");
        EXPECT_TRUE(feature_output["disabled_value"].IsNull());
        EXPECT_EQ(feature_output["requires"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"mpi"}));

        const YAML::Node default_output = result["options"][1];
        EXPECT_TRUE(default_output["enabled"].as<bool>());
        EXPECT_TRUE(default_output["enabled_value"].IsNull());

        BuildStage stage;
        stage.target            = std::nullopt;
        stage.configurations    = configuration;
        const YAML::Node stages = filtered_stages({stage}, dependencies, abstract_packages);
        ASSERT_EQ(stages.size(), 1U);
        EXPECT_TRUE(stages[0]["target"].IsNull());
        EXPECT_EQ(stages[0]["configurations"]["options"].size(), 2U);
    }

    TEST_F(TemporaryGeneratorDatabase, ResolvesPatchConditionsWithoutChangingUserYamlShape) {
        write_file(path_ / "manifest.yaml", R"(
paths:
  system: system
  compilers: compilers
  mpis: mpis
  vendors: vendors
  cache: cache
system-stack:
  gcc: 11.5.0
  glibc: '2.44'
)");
        write_file(path_ / "config.yaml", "settings: {default_compiler: system}\n");
        write_file(path_ / "system/state.yaml", "state: {glibc: '2.44', gcc: '11.5.0'}\n");
        write_package("glibc", "recipe: {name: glibc, type: system}\n");
        write_package("gcc", "recipe: {name: gcc, type: system}\n");
        write_package("application", R"(
recipe:
  name: application
  type: package
  source:
    type: tarball
    releases:
      - version: '1.0'
        url: https://example.invalid/application.tar.gz
  build:
    postprocessing: echo complete
    configurations:
      options:
        - name: with-feature
          user_configurable: true
)");
        for (const std::string name : {"compat.patch", "ordered.patch", "fallback.patch"}) {
            write_file(path_ / "database/application/patches" / name, "patch\n");
        }
        write_file(path_ / "database/application/patches/_rules.yaml", R"(
patches:
  - name: compat.patch
    enabled:
      default: false
      conditions:
        - condition: "${application.config.with-feature} enabled && version ${glibc.version}>=2.41"
          value: true
  - name: fallback.patch
    enabled:
      conditions:
        - condition: false
          value: true
  - name: ordered.patch
    enabled:
      default: true
      conditions:
        - condition: true
          value: false
        - condition: true
          value: true
)");
        YAML::Node result  = gen_user_config({"application"}, false, "system");
        YAML::Node patches = result["kez"]["application"]["patches"];
        ASSERT_EQ(patches.size(), 3U);
        for (const YAML::Node patch : patches) {
            ASSERT_EQ(patch.size(), 2U);
            EXPECT_TRUE(patch["enabled"].IsScalar());
        }
        EXPECT_TRUE(patches[0]["enabled"].as<bool>());
        EXPECT_FALSE(patches[1]["enabled"].as<bool>());
        EXPECT_FALSE(patches[2]["enabled"].as<bool>());

        // An explicit user choice must survive installation-time evaluation.
        patches[0]["enabled"] = false;
        const auto plan =
            parse_user_config(result, load_user_config_parser_settings(path_ / "install"));
        for (const auto& package : plan) {
            for (const std::string& command : package.commands) {
                EXPECT_EQ(command.find("compat.patch"), std::string::npos);
            }
        }
        write_file(path_ / "system/state.yaml", "state: {glibc: '2.39', gcc: '11.5.0'}\n");
        const YAML::Node old = gen_user_config({"application"}, false, "system");
        EXPECT_FALSE(old["kez"]["application"]["patches"][0]["enabled"].as<bool>());
    }

    TEST_F(TemporaryGeneratorDatabase, GeneratesUserYamlFromResolvedTypedPackageData) {
        write_file(path_ / "config.yaml", R"(
settings:
  default_compiler: gcc@13.4.0
)");
        write_file(path_ / "database" / "application" / "patches" / "z-last.patch", "last");
        write_file(path_ / "database" / "application" / "patches" / "a-first.patch", "first");
        write_file(path_ / "database" / "application" / "patches" / "_rules.yaml", R"(
patches:
  - name: z-last.patch
    enabled: false
    versions: ["<2.0.0"]
  - name: a-first.patch
    enabled: true
    versions: [">=2.0.0", "<3.0.0"]
)");

        write_package("application", R"(
recipe:
  name: application
  description: Test application
  type: package
  source:
    type: tarball
    releases:
      - version: 2.0.0
        url: https://example.invalid/application-2.0.0.tar.gz
      - version: 1.0.0
        url: https://example.invalid/application-1.0.0.tar.gz
  dependencies: [library, system-library, external-tool]
  build:
    configurations:
      environment:
        - name: CFLAGS
          description: Compiler flags
          user_configurable: true
          requires: [library]
          default: -O3
      options:
        - name: feature
          description: Build the feature
          user_configurable: true
          enabled:
            default: false
          enabled_value:
            default: enabled-value
          disabled_format: --without-feature
          disabled_value:
            default: disabled-value
          requires: [library]
    stages:
      - target: build
        configurations:
          environment:
            - name: STAGE_FLAGS
              user_configurable: true
              default: -g
)");
        write_package("library", R"(
recipe:
  name: library
  description: Test library
  type: package
  source:
    type: git
    url: https://example.invalid/library.git
    releases:
      - version: main
        tag: main
)");
        write_package("system-library", R"(
recipe:
  name: system-library
  type: system
)");
        write_package("external-tool", R"(
recipe:
  name: external-tool
  description: Externally managed tool
  type: external
)");

        const YAML::Node result = gen_user_config({"application"}, false);

        EXPECT_EQ(as_set(result["recipe"]["dependencies"]),
                  std::unordered_set<std::string>(
                      {"application", "library", "system-library", "external-tool"}));
        EXPECT_EQ(result["recipe"]["targets"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"application"}));
        EXPECT_TRUE(result["recipe"]["abstract_packages"].IsMap());
        EXPECT_EQ(result["recipe"]["abstract_packages"].size(), 0U);

        ASSERT_EQ(result["kez"].size(), 3U);
        EXPECT_FALSE(result["kez"]["system-library"].IsDefined());

        const YAML::Node application = result["kez"]["application"];
        EXPECT_EQ(application["description"].as<std::string>(), "Test application");
        EXPECT_EQ(application["version"].as<std::string>(), "2.0.0");
        EXPECT_EQ(application["compiler"].as<std::string>(), "gcc@13.4.0");
        ASSERT_EQ(application["patches"].size(), 1U);
        EXPECT_EQ(application["patches"][0]["name"].as<std::string>(), "a-first.patch");
        EXPECT_TRUE(application["patches"][0]["enabled"].as<bool>());

        const YAML::Node old_result =
            gen_user_config({"application"}, false, "system", {{"application", "1.0.0"}});
        const YAML::Node old_patches = old_result["kez"]["application"]["patches"];
        ASSERT_EQ(old_patches.size(), 1U);
        EXPECT_EQ(old_patches[0]["name"].as<std::string>(), "z-last.patch");
        EXPECT_FALSE(old_patches[0]["enabled"].as<bool>());

        const YAML::Node configurations = application["build"]["configurations"];
        ASSERT_EQ(configurations["environment"].size(), 1U);
        EXPECT_EQ(configurations["environment"][0]["value"].as<std::string>(), "-O3");
        ASSERT_EQ(configurations["options"].size(), 1U);
        EXPECT_FALSE(configurations["options"][0]["enabled"].as<bool>());
        EXPECT_EQ(configurations["options"][0]["enabled_value"].as<std::string>(), "enabled-value");
        EXPECT_EQ(configurations["options"][0]["disabled_value"].as<std::string>(),
                  "disabled-value");

        ASSERT_EQ(application["build"]["stages"].size(), 1U);
        EXPECT_EQ(application["build"]["stages"][0]["target"].as<std::string>(), "build");
        EXPECT_EQ(application["build"]["stages"][0]["configurations"]["environment"][0]["value"]
                      .as<std::string>(),
                  "-g");

        EXPECT_EQ(result["kez"]["library"]["version"].as<std::string>(), "main");
        EXPECT_EQ(result["kez"]["library"]["compiler"].as<std::string>(), "gcc@13.4.0");
        EXPECT_FALSE(result["kez"]["external-tool"]["compiler"].IsDefined());
    }

    TEST_F(TemporaryGeneratorDatabase, GeneratesSharedDependencyFromGloballyConstrainedRecipe) {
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
  description: Modern library recipe
  type: package
  source:
    type: tarball
    releases:
      - version: 2.1.0
        url: https://example.invalid/library-2.1.0.tar.gz
  build:
    configurations:
      options:
        - name: modern-only
          user_configurable: true
)");
        write_package_config("library", "1.5.0-1.5.0.yaml", R"(
recipe:
  name: library
  description: Legacy library recipe
  type: package
  source:
    type: tarball
    releases:
      - version: 1.5.0
        url: https://example.invalid/library-1.5.0.tar.gz
  build:
    configurations:
      options:
        - name: legacy-only
          user_configurable: true
)");

        const YAML::Node result  = gen_user_config({"application"}, false, "system");
        const YAML::Node library = result["kez"]["library"];
        const YAML::Node options = library["build"]["configurations"]["options"];

        EXPECT_EQ(library["version"].as<std::string>(), "1.5.0");
        EXPECT_EQ(library["description"].as<std::string>(), "Legacy library recipe");
        EXPECT_TRUE(has_option(options, "legacy-only"));
        EXPECT_FALSE(has_option(options, "modern-only"));
    }

    TEST_F(TemporaryGeneratorDatabase, ExposesToolchainGeneratedOptionsAsEditableTemplates) {
        write_package("gcc", R"(
recipe:
  name: gcc
  type: compiler
  properties:
    c: /usr/bin/gcc
    cxx: /usr/bin/g++
    fort: /usr/bin/gfortran
)");
        write_package("library", R"(
recipe:
  name: library
  type: package
  properties:
    include: ${library.prefix}/include
    lib: ${library.prefix}/lib
    libs: -lexample
)");
        write_package("cmake-application", R"(
recipe:
  name: cmake-application
  type: package
  toolchain: cmake
  dependencies: [library]
  build:
    configurations: {}
)");
        write_package("autotools-application", R"(
recipe:
  name: autotools-application
  type: package
  toolchain: autotools
  dependencies: [library]
  build:
    configurations: {}
)");

        const YAML::Node cmake = gen_user_config({"cmake-application"}, false, "system");
        const YAML::Node cmake_options =
            cmake["kez"]["cmake-application"]["build"]["configurations"]["options"];
        EXPECT_EQ(find_option(cmake_options, "install-prefix")["enabled_value"].as<std::string>(),
                  "${cmake-application.prefix}");
        EXPECT_EQ(find_option(cmake_options, "c-flags")["enabled_value"].as<std::string>(),
                  "-O3 -march=native -mtune=native ${library.incflags}");
        EXPECT_EQ(find_option(cmake_options, "executable-linker-flags")["enabled_value"]
                      .as<std::string>(),
                  "${library.ldflags} ${library.libs}");
        EXPECT_EQ(find_option(cmake_options, "prefix-path")["enabled_value"].as<std::string>(),
                  "${library.prefix}");

        const YAML::Node autotools = gen_user_config({"autotools-application"}, false, "system");
        const YAML::Node autotools_options =
            autotools["kez"]["autotools-application"]["build"]["configurations"]["options"];
        EXPECT_EQ(
            find_option(autotools_options, "install-prefix")["enabled_value"].as<std::string>(),
            "${autotools-application.prefix}");
        EXPECT_EQ(find_option(autotools_options, "c-flags")["enabled_value"].as<std::string>(),
                  "-O3 -march=native -mtune=native ${library.incflags}");
        EXPECT_EQ(find_option(autotools_options, "linker-flags")["enabled_value"].as<std::string>(),
                  "${library.ldflags}");
        EXPECT_FALSE(has_option(autotools_options, "libraries"));

        write_package("meson-application", R"(
recipe:
  name: meson-application
  type: package
  toolchain: meson
  dependencies: [library]
  build:
    configurations: {}
)");

        const YAML::Node meson = gen_user_config({"meson-application"}, false, "system");
        const YAML::Node meson_options =
            meson["kez"]["meson-application"]["build"]["configurations"]["options"];
        EXPECT_EQ(find_option(meson_options, "install-prefix")["enabled_value"].as<std::string>(),
                  "${meson-application.prefix}");
        EXPECT_EQ(find_option(meson_options, "c-flags")["enabled_value"].as<std::string>(),
                  "-O3 -march=native -mtune=native ${library.incflags}");
        EXPECT_EQ(find_option(meson_options, "c-linker-flags")["enabled_value"].as<std::string>(),
                  "${library.ldflags} ${library.libs}");
        EXPECT_EQ(find_option(meson_options, "pkg-config-path")["enabled_value"].as<std::string>(),
                  "${library.prefix}");
        EXPECT_FALSE(has_option(meson_options, "libraries"));
    }

    TEST_F(TemporaryGeneratorDatabase, RecordsAbstractSelectionAndConfiguresItsConcreteTarget) {
        write_file(path_ / "heuristics" / "advice.yaml", R"(
advice:
  mpi:
    x86_64: implementation
)");
        write_package("mpi", R"(
recipe:
  name: mpi
  type: abstract
  implementations: [implementation]
)");
        write_package("implementation", R"(
recipe:
  name: implementation
  type: mpi
  source:
    type: tarball
    releases:
      - version: 5.0.0
        url: https://example.invalid/implementation-5.0.0.tar.gz
  build:
    configurations:
      options:
        - name: feature
          user_configurable: true
          enabled:
            default: true
)");
        std::filesystem::remove_all(path_ / "mpis");

        testing::internal::CaptureStdout();
        const YAML::Node result = gen_user_config({"mpi"}, false, "system");
        testing::internal::GetCapturedStdout();

        EXPECT_EQ(result["recipe"]["abstract_packages"]["mpi"].as<std::string>(), "implementation");
        EXPECT_EQ(result["recipe"]["dependencies"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"implementation"}));
        EXPECT_EQ(result["recipe"]["targets"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"mpi"}));
        EXPECT_EQ(result["kez"]["implementation"]["version"].as<std::string>(), "5.0.0");
        EXPECT_EQ(result["kez"]["implementation"]["build"]["configurations"]["options"].size(), 1U);
    }

    TEST_F(TemporaryGeneratorDatabase, RedirectsSubmoduleTargetToItsParentPackage) {
        write_package("parent", R"(
recipe:
  name: parent
  type: vendor
  source:
    type: tarball
    releases:
      - version: 3.1.4
        url: https://example.invalid/parent-3.1.4.tar.gz
      - version: 2.0.0
        url: https://example.invalid/parent-2.0.0.tar.gz
  build:
    postprocessing: echo install
)");
        write_package("parent-compilers", R"(
recipe:
  name: parent-compilers
  type: vendor
  dependencies: [parent]
  properties:
    parent: parent
    prefix: ${parent.prefix}/compilers
)");
        write_package("parent-libs", R"(
recipe:
  name: parent-libs
  type: vendor
  dependencies: [parent]
  properties:
    parent: parent
    prefix: ${parent.prefix}/libs
)");

        const YAML::Node result = gen_user_config({"parent-compilers"}, false, "system");

        // The submodule target is replaced by the parent, which becomes the
        // only dependency carrying a version.
        EXPECT_EQ(result["recipe"]["targets"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"parent"}));
        EXPECT_EQ(result["recipe"]["dependencies"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"parent"}));
        EXPECT_EQ(result["kez"]["parent"]["version"].as<std::string>(), "3.1.4");
        EXPECT_FALSE(result["kez"]["parent-compilers"].IsDefined());

        // A version override named after the submodule follows onto the parent.
        const YAML::Node pinned =
            gen_user_config({"parent-compilers"}, false, "system", {{"parent-compilers", "2.0.0"}});
        EXPECT_EQ(pinned["recipe"]["targets"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"parent"}));
        EXPECT_EQ(pinned["kez"]["parent"]["version"].as<std::string>(), "2.0.0");

        // Several submodules of one parent collapse onto a single target.
        const YAML::Node both =
            gen_user_config({"parent-compilers", "parent-libs"}, false, "system");
        EXPECT_EQ(both["recipe"]["targets"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"parent"}));
        EXPECT_EQ(both["recipe"]["dependencies"].as<std::vector<std::string>>(),
                  std::vector<std::string>({"parent"}));
    }

    TEST_F(TemporaryGeneratorDatabase,
           InteractiveGenerationGroupsSharedOptionsAndAppliesTheirSelections) {
        write_file(path_ / "heuristics" / "advice.yaml", R"(
advice:
  mpi:
    x86_64: implementation
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [child, mpi]
  build:
    configurations:
      options:
        - name: application-feature
          user_configurable: true
          enabled:
            default: false
          requires: [optional-library, second-library]
)");
        write_package("child", R"(
recipe:
  name: child
  type: package
  build:
    stages:
      - target: build
        configurations:
          options:
            - name: child-feature
              user_configurable: true
              enabled:
                default: true
              requires: [optional-library]
)");
        write_package("mpi", R"(
recipe:
  name: mpi
  type: abstract
  implementations: [implementation]
)");
        write_package("implementation", "recipe: {name: implementation, type: package}\n");
        write_package("optional-library", "recipe: {name: optional-library, type: package}\n");
        write_package("second-library", "recipe: {name: second-library, type: package}\n");

        std::istringstream input("y\nn\n\n\n");
        std::streambuf* previous_input = std::cin.rdbuf(input.rdbuf());
        testing::internal::CaptureStdout();
        const YAML::Node result  = gen_user_config({"application"}, true, "system");
        const std::string output = testing::internal::GetCapturedStdout();
        std::cin.rdbuf(previous_input);

        const YAML::Node application_options =
            result["kez"]["application"]["build"]["configurations"]["options"];
        const YAML::Node child_options =
            result["kez"]["child"]["build"]["stages"][0]["configurations"]["options"];
        EXPECT_TRUE(find_option(application_options, "application-feature")["enabled"].as<bool>());
        EXPECT_FALSE(find_option(child_options, "child-feature")["enabled"].as<bool>());
        EXPECT_EQ(result["recipe"]["abstract_packages"]["mpi"].as<std::string>(), "implementation");
        EXPECT_EQ(as_set(result["recipe"]["dependencies"]),
                  std::unordered_set<std::string>({"application", "child", "implementation",
                                                   "optional-library", "second-library"}));

        const std::size_t optional_heading =
            output.find("Optional package optional-library is required by the following options:");
        const std::size_t abstract_heading =
            output.find("Abstract package mpi has the following implementations:");
        ASSERT_NE(optional_heading, std::string::npos);
        ASSERT_NE(abstract_heading, std::string::npos);
        EXPECT_LT(optional_heading, abstract_heading);
        EXPECT_EQ(output.find("Include optional package 'optional-library'?"), std::string::npos);
    }

    TEST_F(TemporaryGeneratorDatabase,
           SilentGenerationIncludesAvailableOptionsWithoutChangingDefaults) {
        write_file(path_ / "heuristics" / "advice.yaml", R"(
advice:
  mpi:
    x86_64: implementation
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      options:
        - name: disabled-feature
          user_configurable: true
          enabled:
            default: false
          requires: [optional-library]
        - name: enabled-abstract-feature
          user_configurable: true
          enabled:
            default: true
          requires: [mpi]
        - name: unavailable-feature
          user_configurable: true
          enabled:
            default: false
          requires: [missing-library]
)");
        write_package("optional-library", "recipe: {name: optional-library, type: package}\n");
        write_package("mpi", R"(
recipe:
  name: mpi
  type: abstract
  implementations: [implementation]
)");
        write_package("implementation", "recipe: {name: implementation, type: package}\n");

        testing::internal::CaptureStdout();
        const YAML::Node result  = gen_user_config({"application"}, false, "system");
        const std::string output = testing::internal::GetCapturedStdout();

        EXPECT_EQ(
            as_set(result["recipe"]["dependencies"]),
            std::unordered_set<std::string>({"application", "optional-library", "implementation"}));
        EXPECT_EQ(result["recipe"]["abstract_packages"]["mpi"].as<std::string>(), "implementation");

        const YAML::Node options =
            result["kez"]["application"]["build"]["configurations"]["options"];
        EXPECT_FALSE(find_option(options, "disabled-feature")["enabled"].as<bool>());
        EXPECT_TRUE(find_option(options, "enabled-abstract-feature")["enabled"].as<bool>());
        EXPECT_FALSE(has_option(options, "unavailable-feature"));
        EXPECT_NE(output.find("Include optional dependency: optional-library"), std::string::npos);
        EXPECT_NE(output.find("Include optional dependency: mpi"), std::string::npos);
        EXPECT_NE(output.find("Skip unavailable optional dependency: missing-library"),
                  std::string::npos);
    }

    TEST_F(TemporaryGeneratorDatabase, UsesLatestInstalledMPIAndVendorVersions) {
        write_package("implementation", R"(
recipe:
  name: implementation
  type: mpi
  source:
    type: tarball
    releases:
      - version: 5.0.0
        url: https://example.invalid/implementation-5.0.0.tar.gz
)");
        std::filesystem::create_directories(path_ / "mpis" / "implementation-4.1.0-system");
        std::filesystem::create_directories(path_ / "mpis" / "implementation-5.2.0-system");

        const YAML::Node mpi = gen_user_config({"implementation"}, false, "system");
        EXPECT_EQ(mpi["kez"]["implementation"]["version"].as<std::string>(), "5.2.0");

        write_package("vendor-tool", R"(
recipe:
  name: vendor-tool
  type: vendor
  source:
    type: tarball
    releases:
      - version: 2025.1
        url: https://example.invalid/vendor-tool-2025.1.tar.gz
)");
        std::filesystem::create_directories(path_ / "vendors" / "vendor-tool-2024.2");
        std::filesystem::create_directories(path_ / "vendors" / "vendor-tool-2025.3");

        const YAML::Node vendor = gen_user_config({"vendor-tool"}, false, "system");
        EXPECT_EQ(vendor["kez"]["vendor-tool"]["version"].as<std::string>(), "2025.3");
    }

}  // namespace
