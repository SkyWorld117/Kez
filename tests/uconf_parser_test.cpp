/**
 * @file user_config_parser_test.cpp
 * @brief Tests for the user configuration parser that translates user-editable
 *        YAML configs into executable BashCommandPlans.
 *
 * Each test creates a temporary database with minimal synthetic recipes and
 * verifies that parse_user_config() produces the correct commands, dependency
 * ordering, template resolution, condition evaluation, and error handling.
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <database/database.hpp>
#include <filesystem>
#include <fstream>
#include <optional>
#include <rebuild/rebuild.hpp>
#include <runtime/elf_runtime.hpp>
#include <string>
#include <uconf_generator/uconf_generator.hpp>
#include <uconf_parser/user_config_parser.hpp>
#include <unordered_set>
#include <utility>
#include <utils/bash_utils.hpp>
#include <utils/file_utils.hpp>
#include <utils/process.hpp>
#include <utils/string_utils.hpp>
#include <vector>

namespace {

    /**
     * @brief Test fixture that provisions a temporary, isolated database
     *        environment for user-config-parser tests.
     *
     * SetUp() creates a temporary directory with a minimal database (one
     * synthetic `gcc` compiler recipe) and sets the KEZ_DB, KEZ_HOME,
     * KEZ_ARCH, and CFLAGS environment variables to point into it.  It
     * saves any pre-existing values for those variables and restores them
     * in TearDown().
     *
     * The fixture provides convenience methods:
     *   - write_package()    – write a recipe YAML into the temp database.
     *   - write_file()       – write an arbitrary file under the temp root.
     *   - settings()         – return a fully populated UserConfigParserSettings
     *                          struct pointing into the temp directory.
     *
     * Every test starts with a clean temp directory and a known compiler
     * ("gcc") so that `gen_user_config()` can resolve the compiler property
     * used during command generation.
     */
    class TemporaryUserConfigParserDatabase : public ::testing::Test {
       protected:
        void SetUp() override {
            const char* database = std::getenv("KEZ_DB");
            const char* home     = std::getenv("KEZ_HOME");
            const char* arch     = std::getenv("KEZ_ARCH");
            const char* flags    = std::getenv("CFLAGS");
            if (database != nullptr) {
                previous_database_ = database;
            }
            if (home != nullptr) {
                previous_home_ = home;
            }
            if (arch != nullptr) {
                previous_architecture_ = arch;
            }
            if (flags != nullptr) {
                previous_cflags_ = flags;
            }

            path_ = std::filesystem::temp_directory_path() /
                    ("kez-user-config-parser-test-" + std::to_string(getpid()));
            std::filesystem::remove_all(path_);
            std::filesystem::create_directories(path_ / "database");
            setenv("KEZ_DB", (path_ / "database").c_str(), 1);
            setenv("KEZ_HOME", path_.c_str(), 1);
            setenv("KEZ_ARCH", "x86_64", 1);
            setenv("CFLAGS", "host flags", 1);

            const std::string gcc_recipe = R"(
recipe:
  name: gcc
  type: compiler
  properties:
    c: /usr/bin/gcc
    cxx: /usr/bin/g++
    fort: /usr/bin/gfortran
)";

            // Provide a manifest.yaml so that parse_compiler("system") can
            // look up the system gcc version.  The version "11.5.0" will
            // not match any version-range file, so select_config_path falls
            // back to latest.yaml — no extra recipe file is needed.
            write_file(path_ / "manifest.yaml", "system-stack:\n  gcc: 11.5.0\n");
            write_package("gcc", gcc_recipe);
            clear_db_cache();
        }

        void TearDown() override {
            clear_db_cache();
            std::filesystem::remove_all(path_);
            restore("KEZ_DB", previous_database_);
            restore("KEZ_HOME", previous_home_);
            restore("KEZ_ARCH", previous_architecture_);
            restore("CFLAGS", previous_cflags_);
        }

        static void restore(const char* name, const std::optional<std::string>& value) {
            if (value.has_value()) {
                setenv(name, value->c_str(), 1);
            } else {
                unsetenv(name);
            }
        }

        void write_package(const std::string& package, const std::string& contents) const {
            write_package(package, "latest.yaml", contents);
        }

        void write_package(const std::string& package, const std::string& filename,
                           const std::string& contents) const {
            const std::filesystem::path directory = path_ / "database" / package;
            std::filesystem::create_directories(directory);
            std::ofstream output(directory / filename);
            ASSERT_TRUE(output.good());
            output << contents;
        }

        /** @brief Copy a repository recipe into the isolated test database. */
        void write_repository_package(const std::string& package) const {
            const auto recipe =
                std::filesystem::path(KEZ_SOURCE_DIR) / "database" / package / "latest.yaml";
            const std::string contents = read_file(recipe.string());
            ASSERT_FALSE(contents.empty());
            write_package(package, contents);
        }

        /** @brief Select one real MPI recipe without installing its build dependencies. */
        void select_repository_mpi(const std::string& implementation) const {
            configure_repository_advice(implementation);
            write_repository_package(implementation);
            write_package("mpi", "recipe:\n  name: mpi\n  type: abstract\n  implementations: [" +
                                     implementation + "]\n");
            clear_db_cache();
        }

        /** @brief Isolate architecture advice and managed prefixes for repository recipe tests. */
        void configure_repository_advice(const std::string& implementation) const {
            const auto home = path_ /
                              ::testing::UnitTest::GetInstance()->current_test_info()->name() /
                              implementation;
            write_file(home / "heuristics/advice.yaml",
                       "advice:\n  mpi: {x86_64: " + implementation +
                           "}\n  scalapack: {x86_64: intel-oneapi-mkl}\n"
                           "  blas: {x86_64: intel-oneapi-mkl}\n"
                           "  lapack: {x86_64: intel-oneapi-mkl}\n");
            YAML::Node manifest          = YAML::Load("system-stack: {gcc: 11.5.0}\n");
            manifest["paths"]["mpis"]    = (path_ / "mpis").string();
            manifest["paths"]["vendors"] = (path_ / "vendors").string();
            write_file(home / "manifest.yaml", YAML::Dump(manifest));
            setenv("KEZ_HOME", home.c_str(), 1);
        }

        void write_file(const std::filesystem::path& path, const std::string& contents) const {
            std::filesystem::create_directories(path.parent_path());
            std::ofstream output(path);
            ASSERT_TRUE(output.good());
            output << contents;
        }

        UserConfigParserSettings settings() const {
            UserConfigParserSettings result;
            result.finalize_runtime = false;
            result.install_prefix   = "/opt/env";
            result.kez_home         = path_;
            result.system_prefix    = "/opt/system";
            result.compilers_prefix = "/opt/compilers";
            result.mpis_prefix      = "/opt/mpis";
            result.vendors_prefix   = "/opt/vendors";
            result.cache_prefix     = "/opt/.cache";
            result.parallel_jobs    = 8;
            result.architecture     = "x86_64";
            return result;
        }

        /** @brief Expected cache identity for resolved source metadata. */
        std::filesystem::path source_cache(
            const std::string& name, SourceType type, const std::string& url,
            const std::string& tag              = "",
            const std::filesystem::path& prefix = "/opt/.cache") const {
            return prefix / (name + "-" +
                             content_fingerprint(std::to_string(static_cast<int>(type)) + "\n" +
                                                 url + "\n" + tag) +
                             ".tar.gz");
        }

        std::string store_source(const std::filesystem::path& cache) const {
            return "bash " + shell_single_quote((path_ / "tools/source_cache.sh").string()) +
                   " store " + shell_single_quote(cache.string());
        }

        std::string stored_source(const PackageCommands& package) const {
            const std::string marker = "source_cache.sh' store '";
            for (const auto& command : package.commands) {
                const auto position = command.find(marker);
                if (position != std::string::npos)
                    return command.substr(position + marker.size(),
                                          command.size() - position - marker.size() - 1);
            }
            ADD_FAILURE() << "Missing source cache store command";
            return {};
        }

        /** @brief Isolate host metadata and distro mappings from process-wide YAML caches. */
        UserConfigParserSettings distribution_settings() const {
            auto result            = settings();
            result.os_release_root = path_ / "host";
            result.kez_home =
                path_ / ::testing::UnitTest::GetInstance()->current_test_info()->name();
            write_file(result.kez_home / "manifest.yaml",
                       read_file((path_ / "manifest.yaml").string()));
            write_file(
                result.kez_home / "heuristics/distribution.yaml",
                read_file((std::filesystem::path(KEZ_SOURCE_DIR) / "heuristics/distribution.yaml")
                              .string()));
            return result;
        }

        /// @brief The command every buildable plan ends with.
        ///
        /// Removing the libtool archives from the installed prefix keeps them
        /// from splicing their dependency_libs into whatever links the package
        /// later.
        ///
        /// @param package The package whose prefix is cleaned.
        /// @return The rendered command appended to that package's plan.
        std::string drop_libtool_archives(const std::string& package) const {
            return "'" + (path_ / "bin" / "kez_runtime").string() + "' drop-libtool '/opt/env/" +
                   package + "'";
        }

        std::filesystem::path path_;
        std::optional<std::string> previous_database_;
        std::optional<std::string> previous_home_;
        std::optional<std::string> previous_architecture_;
        std::optional<std::string> previous_cflags_;
    };

    YAML::Node find_option(YAML::Node options, const std::string& name) {
        for (YAML::Node option : options) {
            if (option["name"].as<std::string>() == name) {
                return option;
            }
        }
        ADD_FAILURE() << "Missing option: " << name;
        return YAML::Node();
    }

    TEST_F(TemporaryUserConfigParserDatabase, RendersDatabaseBuildsWithoutUserBuildSections) {
        write_file(path_ / "manifest.yaml", R"(
paths:
  mpis: mpis
  vendors: vendors
system-stack:
  gcc: 11.5.0
)");
        for (const std::string type : {"package", "compiler", "mpi", "vendor"}) {
            SCOPED_TRACE(type);
            const std::string package = "prebuilt-" + type;
            write_package(package, "recipe:\n  name: " + package + "\n  type: " + type + R"(
  source:
    type: script
    releases:
      - version: 1.0
  build:
    postprocessing: install-prebuilt
)");
            const YAML::Node config = gen_user_config({package}, false, "system");
            EXPECT_FALSE(config["kez"][package]["build"].IsDefined());
            const BashCommandPlan plan = parse_user_config(config, settings());
            ASSERT_EQ(plan.size(), 1U);
            EXPECT_NE(
                std::find(plan[0].commands.begin(), plan[0].commands.end(), "install-prebuilt"),
                plan[0].commands.end());

            if (type == "mpi") {
                write_package("mpi", R"(
recipe:
  name: mpi
  type: abstract
  implementations: [prebuilt-mpi]
)");
                YAML::Node abstract_config                            = YAML::Clone(config);
                abstract_config["recipe"]["targets"][0]               = "mpi";
                abstract_config["recipe"]["abstract_packages"]["mpi"] = package;
                const BashCommandPlan abstract_plan =
                    parse_user_config(abstract_config, settings());
                ASSERT_EQ(abstract_plan.size(), 1U);
                EXPECT_EQ(abstract_plan[0].package, package);
            }
            if (type != "compiler" && type != "mpi") {
                continue;
            }

            // Dependencies still reuse managed installations instead of rebuilding them.
            write_package("consumer-" + type, "recipe:\n  name: consumer-" + type + R"(
  type: package
  dependencies: [)" + package + R"(]
  build:
    postprocessing: install-consumer
)");
            const YAML::Node consumer = gen_user_config({"consumer-" + type}, false, "system");
            EXPECT_FALSE(consumer["kez"][package]["build"].IsDefined());
            const BashCommandPlan consumer_plan = parse_user_config(consumer, settings());
            ASSERT_EQ(consumer_plan.size(), 1U);
            EXPECT_EQ(consumer_plan[0].package, "consumer-" + type);
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, RendersFixedConfigurationAndStagesWithoutUserBuild) {
        write_package("prebuilt", R"(
recipe:
  name: prebuilt
  type: compiler
  source:
    type: script
    releases:
      - version: 1.0
  build:
    preprocessing: prepare
    configurations:
      command: configure-fixed
      options:
        - name: fixed
          enabled_value:
            default: yes
    stages:
      - target: install
        configurations:
          command: install-fixed
    postprocessing: finish
)");
        const YAML::Node config = gen_user_config({"prebuilt"}, false, "system");
        EXPECT_FALSE(config["kez"]["prebuilt"]["build"].IsDefined());
        const BashCommandPlan plan = parse_user_config(config, settings());
        ASSERT_EQ(plan.size(), 1U);
        ASSERT_EQ(plan[0].commands.size(), 5U);
        EXPECT_EQ(plan[0].commands[0], "prepare");
        EXPECT_EQ(plan[0].commands[1], "configure-fixed fixed=\"yes\"");
        EXPECT_EQ(plan[0].commands[2], "install-fixed");
        EXPECT_EQ(plan[0].commands[3], "finish");
    }

    TEST_F(TemporaryUserConfigParserDatabase, SkipsMissingAndEmptyDatabaseBuildSections) {
        for (const std::string type : {"package", "compiler"}) {
            for (const std::string variant : {"absent", "empty"}) {
                const std::string name = variant + "-" + type;
                SCOPED_TRACE(name);
                std::string recipe = "recipe:\n  name: " + name + "\n  type: " + type + R"(
  source:
    type: tarball
    releases:
      - version: 1.0
        url: https://example.invalid/prebuilt.tar.gz
)";
                if (variant == "empty") {
                    recipe += "  build: {}\n";
                }
                write_package(name, recipe);
                YAML::Node config            = gen_user_config({name}, false, "system");
                config["kez"][name]["build"] = YAML::Node(YAML::NodeType::Map);
                EXPECT_TRUE(parse_user_config(config, settings()).empty());
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           GeneratesDependencyOrderedCommandsFromTypedRecipesAndUserValues) {
        write_file(path_ / "database" / "application" / "patches" / "fix.patch", "patch");
        write_file(path_ / "database" / "application" / "patches" / "_rules.yaml", R"(
patches:
  - name: fix.patch
    enabled: false
    versions: ["==2.0"]
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  toolchain: cmake
  source:
    type: tarball
    releases:
      - version: 2.0
        url: https://example.invalid/application-${kez.arch}.tar.gz
  dependencies: [library]
  overrides:
    - condition: ${application.config.feature} true
      target: ${library.libs}
      action: append
      value: -loverride
  build:
    preprocessing: prepare ${source}
    postprocessing: finish ${application.prefix}
    configurations:
      environment:
        - name: CFLAGS
          user_configurable: true
          default: -O3
      options:
        - name: feature
          user_configurable: true
          enabled:
            default: false
          enabled_format: FEATURE=ON
          disabled_format: FEATURE=OFF
        - name: LINK_FLAGS
          enabled_value:
            default: ${library.libs}
    stages:
      - target: build
      - target: install
)");
        write_package("library", R"(
recipe:
  name: library
  type: package
  toolchain: make
  source:

    type: git
    url: https://example.invalid/library.git
    releases:
      - version: v1
        tag: v1
  build:
    stages:
      - target:
      - target: install
  properties:
    libs:
      default: -lbase
      conditions:
        - condition: ${application.config.feature} true
          action: append
          value: -lfeature
)");

        YAML::Node user_config               = gen_user_config({"application"}, false, "system");
        YAML::Node application               = user_config["kez"]["application"];
        application["patches"][0]["enabled"] = true;
        application["build"]["configurations"]["environment"][0]["value"] = "-O2 ${PATH}";
        application["build"]["configurations"]["options"][0]["enabled"]   = true;

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 2U);
        EXPECT_EQ(plan[0].package, "library");
        EXPECT_TRUE(plan[0].dependencies.empty());
        EXPECT_EQ(
            plan[0].commands,
            std::vector<std::string>(
                {"bash '" + (path_ / "tools" / "shallow_clone.sh").string() +
                     "' 'https://example.invalid/library.git' 'v1' source",
                 "mkdir -p '/opt/.cache'",
                 store_source(source_cache("library-v1", SourceType::Git,
                                           "https://example.invalid/library.git", "v1")),
                 "cd source", "make -j8", "make -j8 install", drop_libtool_archives("library")}));

        EXPECT_EQ(plan[1].package, "application");
        EXPECT_EQ(plan[1].dependencies, std::vector<std::string>({"library"}));
        const std::vector<std::string>& commands = plan[1].commands;
        ASSERT_EQ(commands.size(), 15U);
        EXPECT_EQ(commands[0], "wget --quiet --show-progress --no-check-certificate "
                               "--output-document='source.tar.gz' "
                               "'https://example.invalid/application-x86_64.tar.gz'");
        EXPECT_EQ(commands[1],
                  "bash '" + (path_ / "tools" / "unpack.sh").string() + "' 'source.tar.gz' source");
        EXPECT_EQ(commands[2], "rm 'source.tar.gz'");
        EXPECT_EQ(commands[3], "mkdir -p '/opt/.cache'");
        EXPECT_EQ(commands[4],
                  store_source(source_cache("application-2.0", SourceType::Tarball,
                                            "https://example.invalid/application-x86_64.tar.gz")));
        EXPECT_EQ(commands[5], "cd source");
        EXPECT_EQ(commands[6],
                  "if [[ -e .git ]]; then git apply '" +
                      (path_ / "database" / "application" / "patches" / "fix.patch").string() +
                      "'; else patch --batch --forward -p1 --input='" +
                      (path_ / "database" / "application" / "patches" / "fix.patch").string() +
                      "'; fi");
        EXPECT_EQ(commands[7], "prepare /opt/env/.tmp/application/source");
        EXPECT_NE(commands[8].find("export CFLAGS=\"-O2 ${PATH}\""), std::string::npos);
        EXPECT_EQ(commands[9], "cmake -B build -DFEATURE=ON "
                               "-DLINK_FLAGS=\"-lbase -lfeature -loverride\" "
                               "-DCMAKE_INSTALL_PREFIX=\"/opt/env/application\" "
                               "-DCMAKE_BUILD_TYPE=\"Release\" -DCMAKE_C_COMPILER=\"/usr/bin/gcc\" "
                               "-DCMAKE_CXX_COMPILER=\"/usr/bin/g++\" "
                               "-DCMAKE_Fortran_COMPILER=\"/usr/bin/gfortran\" "
                               "-DCMAKE_C_FLAGS=\"-O3 -march=native -mtune=native\" "
                               "-DCMAKE_CXX_FLAGS=\"-O3 -march=native -mtune=native\" "
                               "-DCMAKE_Fortran_FLAGS=\"-O3 -march=native -mtune=native\" "
                               "-DCMAKE_CUDA_FLAGS=\"-O3 -Xptxas -O3\" "
                               "-DCMAKE_EXE_LINKER_FLAGS=\"-lbase -lfeature -loverride\" "
                               "-DCMAKE_SHARED_LINKER_FLAGS=\"-lbase -lfeature -loverride\" "
                               "-DCMAKE_MODULE_LINKER_FLAGS=\"-lbase -lfeature -loverride\" "
                               "-DCMAKE_PREFIX_PATH=\"/opt/env/library\"");
        EXPECT_NE(commands[10].find("else unset CFLAGS"), std::string::npos);
        EXPECT_EQ(commands[10].find("host flags"), std::string::npos);
        EXPECT_EQ(commands[11], "cmake --build build --parallel 8 --target build");
        EXPECT_EQ(commands[12], "cmake --install build");
        EXPECT_EQ(commands[13], "finish /opt/env/application");
        EXPECT_EQ(commands[14], drop_libtool_archives("application"));

        const std::filesystem::path local_source = path_ / "local source";
        std::filesystem::create_directories(local_source);
        user_config["kez"]["application"]["version"] = "dev@" + local_source.string();
        const BashCommandPlan local_plan             = parse_user_config(user_config, settings());
        ASSERT_EQ(local_plan.size(), 2U);
        ASSERT_FALSE(local_plan[1].commands.empty());
        EXPECT_EQ(local_plan[1].commands[0], "cp -a '" + local_source.string() + "' source");
    }

    TEST_F(TemporaryUserConfigParserDatabase, GitMainAndMasterAlwaysFetchWithoutCaching) {
        for (const bool custom_key : {false, true}) {
            SCOPED_TRACE(custom_key);
            YAML::Node recipe = YAML::Load(R"(
recipe:
  name: application
  type: package
  source:
    type: git
    url: https://example.invalid/application.git
    releases:
      - version: main
        tag: main
      - version: master
        tag: master
  build:
    postprocessing: echo built
)");
            if (custom_key) {
                recipe["recipe"]["source"]["cache_key"] = "custom-${application.version}";
            }
            write_package("application", YAML::Dump(recipe));
            clear_db_cache();
            YAML::Node user_config = gen_user_config({"application"}, false, "system");
            for (const std::string branch : {"main", "master"}) {
                SCOPED_TRACE(branch);
                user_config["kez"]["application"]["version"] = branch;
                UserConfigParserSettings parser_settings     = settings();
                parser_settings.cache_prefix =
                    path_ / (custom_key ? "custom-cache" : "cache") / branch;
                const auto cache_file =
                    parser_settings.cache_prefix /
                    ((custom_key ? "custom-" : "application-") + branch + ".tar.gz");
                const std::vector<std::string> expected = {
                    "bash '" + (path_ / "tools/shallow_clone.sh").string() +
                        "' 'https://example.invalid/application.git' '" + branch + "' source",
                    "cd source", "echo built", drop_libtool_archives("application")};
                for (const bool existing_cache : {false, true}) {
                    SCOPED_TRACE(existing_cache);
                    if (existing_cache) {
                        write_file(cache_file, "stale branch snapshot");
                    }
                    const BashCommandPlan plan = parse_user_config(user_config, parser_settings);
                    ASSERT_EQ(plan.size(), 1U);
                    EXPECT_EQ(plan[0].commands, expected);
                }
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, CachesPinnedGitAndNonGitMainAndMasterVersions) {
        for (const std::string type : {"git", "tarball"}) {
            SCOPED_TRACE(type);
            for (const bool custom_key : {false, true}) {
                SCOPED_TRACE(custom_key);
                YAML::Node recipe                  = YAML::Load(R"(
recipe:
  name: application
  type: package
  source:
    url: https://example.invalid/application.git
    releases:
      - version: '1.0'
        tag: v1.0
        url: https://example.invalid/application.tar.gz
      - version: main
        url: https://example.invalid/application-main.tar.gz
      - version: master
        url: https://example.invalid/application-master.tar.gz
  build:
    postprocessing: echo built
)");
                recipe["recipe"]["source"]["type"] = type;
                if (type == "git") {
                    recipe["recipe"]["source"]["releases"].remove(2);
                    recipe["recipe"]["source"]["releases"].remove(1);
                }
                if (custom_key) {
                    recipe["recipe"]["source"]["cache_key"] = "custom-${application.version}";
                }
                write_package("application", YAML::Dump(recipe));
                clear_db_cache();
                YAML::Node user_config = gen_user_config({"application"}, false, "system");
                for (const YAML::Node& release : recipe["recipe"]["source"]["releases"]) {
                    const std::string version = release["version"].as<std::string>();
                    SCOPED_TRACE(version);
                    user_config["kez"]["application"]["version"] = version;
                    UserConfigParserSettings parser_settings     = settings();
                    parser_settings.cache_prefix =
                        path_ / type / (custom_key ? "custom-cache" : "cache") / version;
                    const auto cache_file =
                        source_cache((custom_key ? "custom-" : "application-") + version,
                                     type == "git" ? SourceType::Git : SourceType::Tarball,
                                     type == "git" ? "https://example.invalid/application.git"
                                                   : release["url"].as<std::string>(),
                                     type == "git" ? release["tag"].as<std::string>() : "",
                                     parser_settings.cache_prefix);
                    const BashCommandPlan plan = parse_user_config(user_config, parser_settings);
                    ASSERT_EQ(plan.size(), 1U);
                    EXPECT_NE(std::find(plan[0].commands.begin(), plan[0].commands.end(),
                                        store_source(cache_file)),
                              plan[0].commands.end());
                    write_file(cache_file, "cached source snapshot");
                    const BashCommandPlan cached_plan =
                        parse_user_config(user_config, parser_settings);
                    ASSERT_EQ(cached_plan.size(), 1U);
                    ASSERT_EQ(cached_plan[0].commands.size(), 4U);
                    EXPECT_NE(cached_plan[0].commands[0].find("restore '" + cache_file.string() +
                                                              "' directory; then"),
                              std::string::npos);
                    EXPECT_NE(cached_plan[0].commands[0].find(store_source(cache_file)),
                              std::string::npos);
                    EXPECT_EQ(cached_plan[0].commands[1], "cd source");
                }
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           SeparatesResolvedSourceIdentitiesAndRepairsCorruptCaches) {
        write_package("tool", R"(
recipe:
  name: tool
  type: package
  source:
    type: tarball
    releases:
      - version: '1.0'
        url: https://example.invalid/tool-${kez.arch}.tar.gz
  build:
    postprocessing: echo built
)");
        const auto config     = gen_user_config({"tool"}, false, "system");
        auto selected         = settings();
        selected.kez_home     = KEZ_SOURCE_DIR;
        selected.cache_prefix = path_ / "cache";
        const auto first      = parse_user_config(config, selected);
        const auto cache      = stored_source(first[0]);
        selected.architecture = "arm64";
        EXPECT_NE(stored_source(parse_user_config(config, selected)[0]), cache);
        selected.architecture = "x86_64";
        write_file(cache, "broken gzip stream");
        const auto cached = parse_user_config(config, selected);
        ASSERT_NE(cached[0].commands[0].find("restore"), std::string::npos);

        write_file(path_ / "payload/source/.hidden", "source payload\n");
        const auto archive = path_ / "download.tar.gz";
        ASSERT_EQ(std::system(("tar -czf " + shell_single_quote(archive.string()) + " -C " +
                               shell_single_quote((path_ / "payload").string()) + " source")
                                  .c_str()),
                  0);
        write_file(path_ / "fake-bin/wget",
                   "#!/bin/bash\nset -eu\n"
                   "for argument; do case $argument in --output-document=*) "
                   "output=${argument#*=};; esac; done\n"
                   "cp -- " +
                       shell_single_quote(archive.string()) +
                       " \"$output\"\n"
                       "printf x >> " +
                       shell_single_quote((path_ / "fetches").string()) + "\n");
        std::filesystem::permissions(path_ / "fake-bin/wget", std::filesystem::perms::owner_exec,
                                     std::filesystem::perm_options::add);
        auto commands = cached[0].commands;
        commands.pop_back();  // Test source commands without finalizing an artificial prefix.
        const auto script = "export KEZ_HOME=" + shell_single_quote(KEZ_SOURCE_DIR) +
                            "\nexport PATH=" + shell_single_quote((path_ / "fake-bin").string()) +
                            ":\"$PATH\"\n" + join(commands, "\n");
        const auto work   = path_ / "work";
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::filesystem::remove_all(work);
            std::filesystem::create_directories(work);
            EXPECT_EQ(std::system(("cd " + shell_single_quote(work.string()) + " && bash -e -c " +
                                   shell_single_quote(script))
                                      .c_str()),
                      0);
            EXPECT_EQ(read_file((work / "source/.hidden").string()), "source payload\n");
        }
        EXPECT_EQ(read_file((path_ / "fetches").string()), "x");
    }

    TEST_F(TemporaryUserConfigParserDatabase, AppliesPatchToNonGitLocalSource) {
        const std::filesystem::path local_source = path_ / "local source";
        const std::filesystem::path build_dir    = path_ / "build directory";
        std::filesystem::create_directories(local_source);
        std::filesystem::create_directories(build_dir);
        write_file(local_source / "message.txt", "before\n");
        write_file(path_ / "database" / "application" / "patches" / "fix.patch",
                   R"(--- a/message.txt
+++ b/message.txt
@@ -1 +1 @@
-before
+after
)");
        write_file(path_ / "database" / "application" / "patches" / "_rules.yaml", R"(
patches:
  - name: fix.patch
    enabled: false
    versions: ["==1.0"]
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  source:
    type: tarball
    releases:
      - version: 1.0
        url: https://example.invalid/application.tar.gz
  build:
    preprocessing: "true"
)");

        YAML::Node user_config = gen_user_config({"application"}, false, "system");
        user_config["kez"]["application"]["version"]               = "dev@" + local_source.string();
        user_config["kez"]["application"]["patches"][0]["enabled"] = true;
        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        ASSERT_GE(plan[0].commands.size(), 3U);
        const std::string apply_patch = "cd " + shell_single_quote(build_dir.string()) + " && " +
                                        plan[0].commands[0] + " && " + plan[0].commands[1] +
                                        " && " + plan[0].commands[2];
        ASSERT_EQ(std::system(apply_patch.c_str()), 0);
        EXPECT_EQ(read_file((build_dir / "source" / "message.txt").string()), "after\n");
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           AppliesVendorPatchesAfterInstallAndPreservesUserChoice) {
        write_file(path_ / "manifest.yaml", "paths:\n  vendors: " + (path_ / "vendors").string() +
                                                "\nsystem-stack:\n  gcc: 11.5.0\n");
        const auto local_source = path_ / "local vendor";
        write_file(local_source / "message.txt", "before\n");
        write_package("vendor", R"(
recipe:
  name: vendor
  type: vendor
  source:
    type: script
    releases:
      - version: '1.0'
        url: https://example.invalid/vendor.run
  build:
    postprocessing: |-
      mkdir -p ${vendor.prefix}/targets/test/include
      mkdir -p ${vendor.prefix}/bin
      cp /usr/bin/true ${vendor.prefix}/bin/probe
      if [ ! -f ${vendor.prefix}/targets/test/include/message.txt ]; then
        cp message.txt ${vendor.prefix}/targets/test/include/message.txt
      fi
      ln -sfn targets/test/include ${vendor.prefix}/include
)");
        write_file(path_ / "database/vendor/patches/fix.patch", R"(--- a/include/message.txt
+++ b/include/message.txt
@@ -1 +1 @@
-before
+after
)");
        write_file(path_ / "database/vendor/patches/_rules.yaml", R"(
patches:
  - name: fix.patch
    enabled: true
)");
        write_file(path_ / "vendors/vendor-2.0/existing", "installed\n");
        YAML::Node config = gen_user_config({"vendor"}, false, "system", {{"vendor", "1.0"}});
        EXPECT_EQ(config["kez"]["vendor"]["version"].as<std::string>(), "1.0");
        config["kez"]["vendor"]["version"] = "1.0@" + local_source.string();
        auto parser_settings               = settings();
        parser_settings.finalize_runtime   = true;
        parser_settings.kez_home           = KEZ_SOURCE_DIR;
        parser_settings.system_prefix      = std::getenv("KEZ_SYSTEM");
        parser_settings.vendors_prefix     = path_ / "vendors";
        const auto message                 = path_ / "vendors/vendor-1.0/include/message.txt";
        auto execute                       = [&](const YAML::Node& selected, int attempt) {
            const auto plan = parse_user_config(selected, parser_settings);
            EXPECT_EQ(plan.size(), 1U);
            const auto work = path_ / ("vendor-work-" + std::to_string(attempt));
            std::filesystem::create_directories(work);
            std::string script = "set -e; cd " + shell_single_quote(work.string()) + "\n";
            for (const auto& package : plan) {
                for (const auto& command : package.commands) script += command + "\n";
            }
            EXPECT_EQ(std::system(("bash -c " + shell_single_quote(script)).c_str()), 0);
        };
        execute(config, 0);
        EXPECT_EQ(read_file(message.string()), "after\n");
        const auto probe    = path_ / "vendors/vendor-1.0/bin/probe";
        const auto binary   = read_runtime_elf(probe);
        const auto original = read_runtime_elf("/usr/bin/true");
        EXPECT_EQ(binary.interpreter, original.interpreter);
        EXPECT_EQ(binary.no_default_lib, original.no_default_lib);
        EXPECT_EQ(binary.rpath, original.rpath);
        EXPECT_EQ(std::system(shell_single_quote(probe.string()).c_str()), 0);

        // Reusing a dependency must not reinstall it or fail on the same patch.
        YAML::Node dependency           = YAML::Clone(config);
        dependency["recipe"]["targets"] = YAML::Node(YAML::NodeType::Sequence);
        execute(dependency, 1);
        EXPECT_EQ(read_file(message.string()), "after\n");

        // Some proprietary installers retain existing headers on reinstall.
        // An explicit rebuild must reverse a disabled patch even in that case.
        config["kez"]["vendor"]["patches"][0]["enabled"] = false;
        execute(config, 2);
        EXPECT_EQ(read_file(message.string()), "before\n");
        execute(config, 3);
        EXPECT_EQ(read_file(message.string()), "before\n");
        config["kez"]["vendor"]["patches"][0]["enabled"] = true;
        execute(config, 4);
        EXPECT_EQ(read_file(message.string()), "after\n");
    }

    TEST_F(TemporaryUserConfigParserDatabase, FinalizesOwnedRuntimeAndDeclaresHardwareImports) {
        write_package("rdma-core", "recipe: {name: rdma-core, type: external}\n");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [rdma-core]
  build:
    postprocessing: echo installed
  properties:
    lib: ${application.prefix}/lib64
)");
        auto parser_settings                           = settings();
        parser_settings.finalize_runtime               = true;
        parser_settings.external_packages["rdma-core"] = {"/usr", "51.0"};
        const auto plan =
            parse_user_config(gen_user_config({"application"}, false, "system"), parser_settings);
        ASSERT_EQ(plan.size(), 1U);
        const std::string& finalize = plan[0].commands.back();
        EXPECT_NE(finalize.find("bin/kez_runtime' finalize"), std::string::npos);
        EXPECT_EQ(finalize.find("elf_runtime.py"), std::string::npos);
        EXPECT_NE(finalize.find("--library-directory '/opt/env/application/lib64'"),
                  std::string::npos);
        EXPECT_NE(finalize.find("--external 'rdma-core'"), std::string::npos);
        EXPECT_NE(finalize.find("--external-directory '/usr/lib64'"), std::string::npos);
        EXPECT_EQ(finalize.find("--vendor"), std::string::npos);
        EXPECT_NE(finalize.find("--import-root '"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, PreservesSiteImportsForReusedToolchains) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    postprocessing: echo installed
)");
        auto parser_settings                           = settings();
        parser_settings.finalize_runtime               = true;
        parser_settings.external_packages["rdma-core"] = {"/site/rdma", "51.0"};
        parser_settings.external_packages["gdrcopy"]   = {"", ""};
        const auto plan =
            parse_user_config(gen_user_config({"application"}, false, "system"), parser_settings);
        ASSERT_EQ(plan.size(), 1U);
        const auto& finalize = plan[0].commands.back();
        EXPECT_NE(finalize.find("--external 'rdma-core'"), std::string::npos);
        EXPECT_NE(finalize.find("--external-directory '/site/rdma/lib64'"), std::string::npos);
        EXPECT_EQ(finalize.find("--external 'gdrcopy'"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, ConfiguresNativeCudaForNewAndReusedInstallations) {
        write_package("cuda", R"(
recipe:
  name: cuda
  type: vendor
  source:
    type: script
    releases: [{version: '12.9'}]
  build:
    postprocessing: echo install-cuda
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [cuda]
  build:
    postprocessing: echo application
)");
        auto options             = settings();
        options.finalize_runtime = true;
        options.vendors_prefix   = path_ / "vendors";
        const auto config        = gen_user_config({"application"}, false, "system");
        for (const bool installed : {false, true}) {
            if (installed)
                std::filesystem::create_directories(options.vendors_prefix / "cuda-12.9");
            const auto plan = parse_user_config(config, options);
            const auto cuda = std::find_if(plan.begin(), plan.end(),
                                           [](const auto& p) { return p.package == "cuda"; });
            ASSERT_NE(cuda, plan.end());
            const auto prepare =
                std::find_if(cuda->commands.begin(), cuda->commands.end(),
                             [](const auto& c) { return c.find(" configure-cuda ") != c.npos; });
            ASSERT_NE(prepare, cuda->commands.end());
            EXPECT_NE(prepare->find("--system '/opt/system'"), std::string::npos);
            EXPECT_LT(prepare, cuda->commands.end() - 1);
            EXPECT_NE(cuda->commands.back().find(" finalize "), std::string::npos);
            EXPECT_EQ(std::find(cuda->commands.begin(), cuda->commands.end(),
                                "echo install-cuda") == cuda->commands.end(),
                      installed);
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesPythonEnvironmentTemplatesAndPlanMetadata) {
        write_package("python", R"(
recipe:
  name: python
  type: package
  build:
    configurations:
      command: build-python ${python.prefix}
)");
        write_package("demo", R"(
recipe:
  name: demo
  type: package
  toolchain: python
  source:
    type: pypi
    releases:
      - version: 1.2.3
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [demo]
  build:
    configurations:
      command: use-python ${python.executable} ${python.venv}
)");

        const YAML::Node user_config = gen_user_config({"application"}, false, "system");
        const BashCommandPlan plan   = parse_user_config(user_config, settings());

        const auto application = std::find_if(
            plan.begin(), plan.end(),
            [](const PackageCommands& package) { return package.package == "application"; });
        ASSERT_NE(application, plan.end());
        EXPECT_TRUE(application->requires_python_environment);
        EXPECT_TRUE(application->python_distribution.empty());
        EXPECT_NE(
            std::find(application->dependencies.begin(), application->dependencies.end(), "demo"),
            application->dependencies.end());
        EXPECT_NE(std::find(application->commands.begin(), application->commands.end(),
                            "use-python /opt/env/.venv/bin/python /opt/env/.venv"),
                  application->commands.end());

        const auto demo =
            std::find_if(plan.begin(), plan.end(),
                         [](const PackageCommands& package) { return package.package == "demo"; });
        ASSERT_NE(demo, plan.end());
        EXPECT_EQ(demo->python_distribution, "demo==1.2.3");
        EXPECT_TRUE(demo->requires_python_environment);
        EXPECT_NE(std::find(demo->dependencies.begin(), demo->dependencies.end(), "python"),
                  demo->dependencies.end());
        EXPECT_EQ(demo->commands, std::vector<std::string>({"mkdir -p '/opt/env/demo'"}));
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           ResolvesIndexedValuesForTopLevelAndOutOfOrderStageConfigurations) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: top-configure
      environment:
        - name: KEZ_INDEX_TOP_A
          user_configurable: true
          default: default-a
        - name: KEZ_INDEX_TOP_B
          user_configurable: true
          default: default-b
      options:
        - name: TOP_A
          user_configurable: true
          enabled_value:
            default: default-a
        - name: TOP_B
          user_configurable: true
          enabled_value:
            default: default-b
    stages:
      - target: build
        configurations:
          command: build-stage
          options:
            - name: BUILD_VALUE
              user_configurable: true
              enabled_value:
                default: default-build
      - target:
        configurations:
          command: default-stage
          environment:
            - name: KEZ_INDEX_STAGE_ENV
              user_configurable: true
              default: default-stage
)");

        const YAML::Node user_config = YAML::Load(R"(
kez:
  application:
    compiler: system
    build:
      configurations:
        environment:
          - name: KEZ_INDEX_TOP_B
            value: user-b
          - name: KEZ_INDEX_TOP_A
            value: user-a
        options:
          - name: TOP_B
            enabled: true
            enabled_value: user-b
            disabled_value: ~
          - name: TOP_A
            enabled: true
            enabled_value: user-a
            disabled_value: ~
      stages:
        - target:
          configurations:
            environment:
              - name: KEZ_INDEX_STAGE_ENV
                value: user-stage
        - target: build
          configurations:
            options:
              - name: BUILD_VALUE
                enabled: true
                enabled_value: user-build
                disabled_value: ~
recipe:
  abstract_packages: {}
  dependencies: [application]
  targets: [application]
)");

        unsetenv("KEZ_INDEX_TOP_A");
        unsetenv("KEZ_INDEX_TOP_B");
        unsetenv("KEZ_INDEX_STAGE_ENV");
        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        const auto& commands = plan[0].commands;
        ASSERT_EQ(commands.size(), 10U);
        EXPECT_NE(commands[0].find("export KEZ_INDEX_TOP_A=\"user-a\""), std::string::npos);
        EXPECT_NE(commands[1].find("export KEZ_INDEX_TOP_B=\"user-b\""), std::string::npos);
        EXPECT_EQ(commands[2], "top-configure TOP_A=\"user-a\" TOP_B=\"user-b\"");
        EXPECT_NE(commands[3].find("else unset KEZ_INDEX_TOP_A"), std::string::npos);
        EXPECT_NE(commands[4].find("else unset KEZ_INDEX_TOP_B"), std::string::npos);
        EXPECT_EQ(commands[5], "build-stage BUILD_VALUE=\"user-build\"");
        EXPECT_NE(commands[6].find("export KEZ_INDEX_STAGE_ENV=\"user-stage\""), std::string::npos);
        EXPECT_EQ(commands[7], "default-stage");
        EXPECT_NE(commands[8].find("else unset KEZ_INDEX_STAGE_ENV"), std::string::npos);
        EXPECT_EQ(commands[9], drop_libtool_archives("application"));
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesAbstractPropertiesAndSelectionConditions) {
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
  properties:
    c: /opt/mpi/bin/mpicc
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: configure
      options:
        - name: CC
          enabled_value:
            default: ${mpi.c}
        - name: --with-mpi
          enabled:
            conditions:
              - condition: ${mpi.use-implementation} true
                value: true
)");

        const YAML::Node user_config = YAML::Load(R"(
kez:
  application:
    compiler: system
  implementation: {}
recipe:
  abstract_packages:
    mpi: implementation
  dependencies: [application, implementation]
  targets: [application]
)");

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        EXPECT_EQ(plan[0].package, "application");
        ASSERT_EQ(plan[0].commands.size(), 2U);
        EXPECT_EQ(plan[0].commands[0], "configure CC=\"/opt/mpi/bin/mpicc\" --with-mpi");
        EXPECT_EQ(plan[0].commands[1], drop_libtool_archives("application"));
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesMpiFamiliesInBuildOptionsAndSourceUrls) {
        write_package("mpi", R"(
recipe:
  name: mpi
  type: abstract
  implementations: [openmpi, mvapich]
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [mpi]
  source:
    type: tarball
    releases:
      - version: 1.0
        url: https://example.invalid/application-1.0-${mpi.family}.tar.gz
  build:
    configurations:
      command: configure
      options:
        - name: MPI_FAMILY
          enabled_value:
            default: ${mpi.family}
        - name: MODULE_DIR
          enabled_value:
            default: ${mpi.mod}
)");

        const std::filesystem::path database = std::filesystem::path(KEZ_SOURCE_DIR) / "database";
        for (const std::string implementation : {"openmpi", "mvapich"}) {
            SCOPED_TRACE(implementation);
            write_package(implementation,
                          read_file((database / implementation / "latest.yaml").string()));
            const std::string family = implementation == "openmpi" ? "openmpi" : "mpich";
            YAML::Node user_config   = YAML::Load(R"(
kez:
  application:
    version: '1.0'
    compiler: system
recipe:
  targets: [application]
)");
            user_config["kez"][implementation]["compiler"]    = "system";
            user_config["recipe"]["abstract_packages"]["mpi"] = implementation;
            user_config["recipe"]["dependencies"].push_back("application");
            user_config["recipe"]["dependencies"].push_back(implementation);

            const BashCommandPlan plan = parse_user_config(user_config, settings());

            ASSERT_EQ(plan.size(), 1U);
            EXPECT_EQ(plan[0].package, "application");
            EXPECT_TRUE(std::any_of(plan[0].commands.begin(), plan[0].commands.end(),
                                    [&family](const std::string& command) {
                                        return command.find(
                                                   "https://example.invalid/application-1.0-" +
                                                   family + ".tar.gz") != std::string::npos;
                                    }));
            const auto directory = implementation == "openmpi" ? "lib" : "include";
            EXPECT_TRUE(std::any_of(
                plan[0].commands.begin(), plan[0].commands.end(), [&](const auto& command) {
                    return command.find("configure MPI_FAMILY=\"" + family + "\" MODULE_DIR=") ==
                               0 &&
                           command.find("/" + implementation + "/" + directory + "\"") !=
                               std::string::npos;
                }));
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, SelectsMklBlacsLibraryFromMpiFamily) {
        for (const std::string package :
             {"intel-oneapi-mkl", "blas", "lapack", "scalapack", "fftw3-api"}) {
            write_repository_package(package);
        }
        write_package("intel-oneapi", R"(
recipe:
  name: intel-oneapi
  type: vendor
  source:
    type: script
    releases: [{version: '2026.1'}]
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [scalapack, mpi]
  build:
    configurations:
      command: echo ${scalapack.libs}
)");

        for (const std::string implementation : {"openmpi", "mvapich"}) {
            SCOPED_TRACE(implementation);
            select_repository_mpi(implementation);
            YAML::Node user_config = gen_user_config({"application"}, false, "system");
            YAML::Node options =
                user_config["kez"]["intel-oneapi-mkl"]["build"]["configurations"]["options"];
            for (const YAML::Node& option : options) {
                EXPECT_NE(option["name"].as<std::string>(), "mpi-family");
            }
            const std::string blacs_family = implementation == "openmpi" ? "openmpi" : "intelmpi";
            for (const std::string integer_size : {"lp64", "ilp64"}) {
                SCOPED_TRACE(integer_size);
                find_option(options, "integer-size")["enabled_value"] = integer_size;
                const BashCommandPlan plan = parse_user_config(user_config, settings());
                const auto application =
                    std::find_if(plan.begin(), plan.end(),
                                 [](const auto& entry) { return entry.package == "application"; });
                ASSERT_NE(application, plan.end());
                const std::string& command = application->commands.front();
                EXPECT_NE(command.find("-lmkl_scalapack_" + integer_size), std::string::npos);
                EXPECT_NE(command.find("-lmkl_blacs_" + blacs_family + "_" + integer_size),
                          std::string::npos);
                EXPECT_EQ(command.find("-lmkl_blacs_mpich_"), std::string::npos);
                EXPECT_EQ(command.find("${"), std::string::npos);
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, UsesMklInterfaceWithoutAnMpiSelection) {
        configure_repository_advice("openmpi");
        for (const std::string package :
             {"intel-oneapi-mkl", "blas", "lapack", "scalapack", "fftw3-api"}) {
            write_repository_package(package);
        }
        write_package("intel-oneapi", R"(
recipe:
  name: intel-oneapi
  type: vendor
  source:
    type: script
    releases: [{version: '2026.1'}]
)");
        for (const std::string dependency : {"blas", "lapack", "blas, lapack"}) {
            SCOPED_TRACE(dependency);
            const std::string interface = dependency == "lapack" ? "lapack" : "blas";
            write_package("application",
                          "recipe:\n  name: application\n  type: package\n  dependencies: [" +
                              dependency +
                              "]\n  build:\n    configurations:\n      command: echo ${" +
                              interface + ".libs}\n");
            const YAML::Node user_config = gen_user_config({"application"}, false, "system");
            const BashCommandPlan plan   = parse_user_config(user_config, settings());
            const auto application = std::find_if(plan.begin(), plan.end(), [](const auto& entry) {
                return entry.package == "application";
            });
            ASSERT_NE(application, plan.end());
            EXPECT_NE(application->commands.front().find("-lmkl_gf_lp64"), std::string::npos);
            EXPECT_EQ(application->commands.front().find("blacs"), std::string::npos);
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesDistributionFieldsAndMappedVariants) {
        auto parser_settings = distribution_settings();
        write_file(parser_settings.kez_home / "heuristics/distribution.yaml", R"(
distribution:
  example:
    rocky:
      '9.4': rocky-exact
      '9': rocky-major
    rhel:
      '9': redhat9
      '10': redhat10
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    postprocessing: echo ${kez.distro} ${kez.distro.id} ${kez.distro.version} ${kez.distro.version.major} ${kez.distro.example}
)");
        const YAML::Node user_config = gen_user_config({"application"}, false, "system");
        for (const auto& entry : std::vector<std::pair<std::string, std::string>> {
                 {"ID=rocky\nID_LIKE='rhel centos fedora'\nVERSION_ID=9.4\n",
                  "echo rocky rocky 9.4 9 rocky-exact"},
                 {"ID=rocky\nID_LIKE=rhel\nVERSION_ID=9.5\n", "echo rocky rocky 9.5 9 rocky-major"},
                 {"ID=almalinux\nID_LIKE='rhel centos fedora'\nVERSION_ID=9.4\n",
                  "echo almalinux almalinux 9.4 9 redhat9"},
                 {"ID=rhel\nVERSION_ID=10.1\n", "echo rhel rhel 10.1 10 redhat10"}}) {
            SCOPED_TRACE(entry.first);
            write_file(parser_settings.os_release_root / "etc/os-release", entry.first);
            const auto plan = parse_user_config(user_config, parser_settings);
            ASSERT_EQ(plan.size(), 1U);
            EXPECT_EQ(plan[0].commands.front(), entry.second);
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, SelectsHpcxArchiveFromHostDistribution) {
        configure_repository_advice("openmpi");
        write_repository_package("hpcx");
        write_package("cuda", "recipe: {name: cuda, type: package}\n");
        YAML::Node user_config = gen_user_config({"hpcx"}, false, "system");
        EXPECT_EQ(user_config["kez"]["hpcx"]["version"].as<std::string>(), "2.50");
        user_config["kez"]["cuda"]["version"] = "13.3";
        auto parser_settings                  = distribution_settings();
        parser_settings.cache_prefix          = path_ / "cache";
        for (const std::string version : {"9.4", "10.1"}) {
            SCOPED_TRACE(version);
            write_file(parser_settings.os_release_root / "etc/os-release",
                       "ID=rocky\nID_LIKE='rhel centos fedora'\nVERSION_ID=" + version + "\n");
            const std::string distribution = "redhat" + version.substr(0, version.find('.'));
            for (const std::string architecture : {"x86_64", "arm64"}) {
                SCOPED_TRACE(architecture);
                parser_settings.architecture = architecture;
                const std::string archive_architecture =
                    architecture == "arm64" ? "aarch64" : "x86_64";
                parser_settings.architecture_variants["default"] = archive_architecture;
                const auto plan = parse_user_config(user_config, parser_settings);
                ASSERT_EQ(plan.size(), 1U);
                const std::string url_suffix = "hpcx-v2.50-gcc-doca_ofed-" + distribution +
                                               "-cuda13-" + archive_architecture + ".tbz";
                EXPECT_TRUE(std::any_of(plan[0].commands.begin(), plan[0].commands.end(),
                                        [&url_suffix](const auto& command) {
                                            return command.find(url_suffix) != std::string::npos;
                                        }));
                const std::string cache_file =
                    "hpcx-2.50-" + distribution + "-cuda13-" + archive_architecture + "-";
                EXPECT_TRUE(std::any_of(plan[0].commands.begin(), plan[0].commands.end(),
                                        [&cache_file](const auto& command) {
                                            return command.find(cache_file) != std::string::npos;
                                        }));
            }
        }
        write_file(parser_settings.os_release_root / "etc/os-release",
                   "ID=ubuntu\nVERSION_ID=24.04\n");
        EXPECT_EXIT(static_cast<void>(parse_user_config(user_config, parser_settings)),
                    ::testing::ExitedWithCode(EXIT_FAILURE),
                    "no distribution mapping for 'hpcx' on 'ubuntu 24.04'");

        // An explicit archive override does not require host distribution metadata.
        std::filesystem::remove_all(parser_settings.os_release_root);
        find_option(user_config["kez"]["hpcx"]["build"]["configurations"]["options"],
                    "distribution")["enabled_value"] = "redhat9";
        const auto plan = parse_user_config(user_config, parser_settings);
        ASSERT_EQ(plan.size(), 1U);
        EXPECT_TRUE(
            std::any_of(plan[0].commands.begin(), plan[0].commands.end(), [](const auto& command) {
                return command.find("doca_ofed-redhat9-cuda13-") != std::string::npos;
            }));
    }

    TEST_F(TemporaryUserConfigParserDatabase, RejectsMissingDistributionVersion) {
        const auto parser_settings = distribution_settings();
        write_file(parser_settings.os_release_root / "etc/os-release", "ID=rocky\n");
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    postprocessing: echo ${kez.distro.version}
)");
        const auto user_config = gen_user_config({"application"}, false, "system");
        EXPECT_EXIT(static_cast<void>(parse_user_config(user_config, parser_settings)),
                    ::testing::ExitedWithCode(EXIT_FAILURE), "os-release is missing 'VERSION_ID'");
    }

    TEST_F(TemporaryUserConfigParserDatabase, SelectsHpcBenchmarkArchivesAndSeparatesSourceCaches) {
        write_repository_package("nvidia-hpc-benchmarks");
        write_package("libfabric", R"(
recipe:
  name: libfabric
  type: package
  properties:
    lib: ${libfabric.prefix}/lib
)");
        write_package("cuda", R"(
recipe:
  name: cuda
  type: package
  properties:
    lib: ${cuda.prefix}/lib64
)");
        UserConfigParserSettings parser_settings = settings();
        parser_settings.cache_prefix             = path_ / "cache";
        write_file(parser_settings.cache_prefix / "nvidia-hpc-benchmarks-26.11.tar.gz",
                   "obsolete cache without an MPI family");

        for (const std::string implementation : {"openmpi", "mvapich"}) {
            SCOPED_TRACE(implementation);
            select_repository_mpi(implementation);
            YAML::Node user_config = gen_user_config({"nvidia-hpc-benchmarks"}, false, "system");
            user_config["kez"]["cuda"]["version"] = "13.2";
            EXPECT_EQ(user_config["kez"]["nvidia-hpc-benchmarks"]["version"].as<std::string>(),
                      "26.11");
            const std::string family = implementation == "openmpi" ? "openmpi" : "mpich";
            for (const std::string architecture : {"x86_64", "arm64"}) {
                SCOPED_TRACE(architecture);
                parser_settings.architecture = architecture;
                const std::string archive_architecture =
                    architecture == "arm64" ? "sbsa" : "x86_64";
                parser_settings.architecture_variants["nvidia-hpc-benchmarks"] =
                    archive_architecture;
                const BashCommandPlan plan = parse_user_config(user_config, parser_settings);
                ASSERT_EQ(plan.size(), 1U);
                EXPECT_NE(plan[0].commands.front().find("nvidia_hpc_benchmarks_" + family +
                                                        "/linux-" + archive_architecture + "/"),
                          std::string::npos);
                const auto install = join(plan[0].commands, "\n");
                EXPECT_NE(install.find("/cuda13/."), std::string::npos) << install;
                EXPECT_NE(install.find("$libs/nvshmem"), std::string::npos);
                const std::string cache_file = stored_source(plan[0]);
                EXPECT_NE(cache_file.find("nvidia-hpc-benchmarks-26.11-" + family + "-" +
                                          archive_architecture + "-"),
                          std::string::npos);

                write_file(cache_file, "cached archive for this MPI family and architecture");
                const BashCommandPlan cached_plan = parse_user_config(user_config, parser_settings);
                ASSERT_EQ(cached_plan.size(), 1U);
                EXPECT_NE(cached_plan[0].commands.front().find("restore '" + cache_file + "'"),
                          std::string::npos);
                EXPECT_NE(cached_plan[0].commands.front().find("wget "), std::string::npos);
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, RejectsSourceCacheKeysContainingDirectories) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  source:
    type: tarball
    cache_key: ../another-package
    releases:
      - version: '1.0'
        url: https://example.invalid/application.tar.gz
  build:
    postprocessing: echo installed
)");
        const YAML::Node user_config = gen_user_config({"application"}, false, "system");
        const auto parser_settings   = settings();
        EXPECT_EXIT(static_cast<void>(parse_user_config(user_config, parser_settings)),
                    ::testing::ExitedWithCode(EXIT_FAILURE),
                    "source cache_key.*must resolve to a non-empty filename without directories");
    }

    TEST_F(TemporaryUserConfigParserDatabase, SelectsOpenFoamMpiConfigurationFromFamily) {
        const auto repository_database = std::filesystem::path(KEZ_SOURCE_DIR) / "database";
        for (const std::string package : {"openfoam", "spuma"}) {
            SCOPED_TRACE(package);
            const YAML::Node recipe =
                YAML::LoadFile((repository_database / package / "latest.yaml").string());
            for (const YAML::Node& dependency : recipe["recipe"]["dependencies"]) {
                std::string name = dependency.as<std::string>();
                name             = name.substr(0, name.find('@'));
                if (name == "mpi") continue;
                YAML::Node stub        = YAML::Load(R"(
recipe:
  type: package
  source:
    type: script
    releases: [{version: '1.0'}]
  properties:
    lib: /opt/dependency/lib
    include: /opt/dependency/include
    libs: -ldependency
)");
                stub["recipe"]["name"] = name;
                if (name == "nvhpc-compilers") {
                    stub["recipe"]["type"]               = "compiler";
                    stub["recipe"]["properties"]["cxx"]  = "/opt/nvhpc/bin/nvc++";
                    stub["recipe"]["properties"]["fort"] = "/opt/nvhpc/bin/nvfortran";
                }
                write_package(name, YAML::Dump(stub));
            }
            write_repository_package(package);
            for (const std::string implementation : {"openmpi", "mvapich"}) {
                SCOPED_TRACE(implementation);
                select_repository_mpi(implementation);
                const YAML::Node user_config = gen_user_config({package}, false, "system");
                const BashCommandPlan plan   = parse_user_config(user_config, settings());
                const auto target            = std::find_if(
                    plan.begin(), plan.end(),
                    [&package](const auto& entry) { return entry.package == package; });
                ASSERT_NE(target, plan.end());
                const std::string mpi_configuration =
                    implementation == "openmpi" ? "SYSTEMOPENMPI" : "SYSTEMMPI";
                const std::string mpi_directory =
                    implementation == "openmpi" ? "sys-openmpi" : "sys-mpi";
                EXPECT_TRUE(std::any_of(target->commands.begin(), target->commands.end(),
                                        [&mpi_configuration](const auto& command) {
                                            return command.find("export WM_MPLIB=\"" +
                                                                mpi_configuration + "\"") !=
                                                   std::string::npos;
                                        }));
                EXPECT_TRUE(std::any_of(target->commands.begin(), target->commands.end(),
                                        [&mpi_directory](const std::string& command) {
                                            return command.find("/lib/" + mpi_directory) !=
                                                   std::string::npos;
                                        }));
                EXPECT_TRUE(std::any_of(target->commands.begin(), target->commands.end(),
                                        [&implementation](const std::string& command) {
                                            return command.find("export MPI_ROOT=\"/opt/mpis/" +
                                                                implementation + "-") !=
                                                   std::string::npos;
                                        }));
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, HonorsExplicitIncludeAndLinkFlagProperties) {
        write_package("library", R"(
recipe:
  name: library
  type: package
  properties:
    lib: /opt/derived/lib
    include: /opt/derived/include
    incflags: -isystem /opt/explicit/include
    ldflags: -L/opt/explicit/lib -Wl,-rpath,/opt/explicit/lib
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [library]
  build:
    configurations:
      command: echo ${library.incflags} ${library.ldflags}
)");
        const YAML::Node user_config = gen_user_config({"application"}, false, "system");
        const BashCommandPlan plan   = parse_user_config(user_config, settings());
        ASSERT_EQ(plan.size(), 1U);
        EXPECT_EQ(plan[0].commands.front(),
                  "echo -isystem /opt/explicit/include -L/opt/explicit/lib "
                  "-Wl,-rpath,/opt/explicit/lib");
    }

    TEST_F(TemporaryUserConfigParserDatabase, ConvergesWhenBuildAndStageReuseAnEnvironmentName) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: configure
      environment:
        - name: KEZ_DUPLICATE_SCOPE
          default: build-value
    stages:
      - target: build
        configurations:
          command: build-stage
          environment:
            - name: KEZ_DUPLICATE_SCOPE
              default: stage-value
)");

        unsetenv("KEZ_DUPLICATE_SCOPE");
        const YAML::Node user_config = gen_user_config({"application"}, false, "system");
        const BashCommandPlan plan   = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        const auto& commands = plan[0].commands;
        ASSERT_EQ(commands.size(), 7U);
        EXPECT_NE(commands[0].find("export KEZ_DUPLICATE_SCOPE=\"build-value\""),
                  std::string::npos);
        EXPECT_EQ(commands[1], "configure");
        EXPECT_NE(commands[2].find("else unset KEZ_DUPLICATE_SCOPE"), std::string::npos);
        EXPECT_NE(commands[3].find("export KEZ_DUPLICATE_SCOPE=\"stage-value\""),
                  std::string::npos);
        EXPECT_EQ(commands[4], "build-stage");
        EXPECT_NE(commands[5].find("else unset KEZ_DUPLICATE_SCOPE"), std::string::npos);
        EXPECT_EQ(commands[6], drop_libtool_archives("application"));
    }

    TEST_F(TemporaryUserConfigParserDatabase, RestoresWorkerEnvironmentAfterConfiguration) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    preprocessing: export CFLAGS=preprocessing
    configurations:
      command: '[[ $CFLAGS == stage && $CUDACXX == stage-cuda ]]'
      environment:
        - name: CFLAGS
          default: stage
        - name: CUDACXX
          default: stage-cuda
    postprocessing: '[[ $CFLAGS == preprocessing && ! ${CUDACXX+x} ]]'
)");
        const auto config = gen_user_config({"application"}, false, "system");
        const auto plan   = parse_user_config(config, settings());
        ASSERT_EQ(plan.size(), 1U);
        std::string script = "set -Eeuo pipefail\nunset CFLAGS CUDACXX\n";
        for (const auto& command : plan[0].commands) {
            if (command == drop_libtool_archives("application")) continue;
            script += command + '\n';
        }
        const auto result = run_process({"/bin/bash", "--noprofile", "--norc", "-c", script});
        EXPECT_EQ(result.status, 0) << result.output;
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           ExpandsRawDependencyPathsAndLetsExplicitOptionsOverrideDefaults) {
        write_package("library", R"(
recipe:
  name: library
  type: package
  properties:
    include: ${library.prefix}/include
    lib: ${library.prefix}/lib64
    libs: -lexample
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  toolchain: cmake
  dependencies: [library]
  build:
    preprocessing: echo ${library.incflags} ${library.ldflags}
    configurations:
      command: cmake -B build
      options:
        - name: FEATURE
          enabled_format: FEATURE=ON
        - name: CMAKE_C_FLAGS
          enabled_value:
            default: -O2
)");

        YAML::Node user_config = gen_user_config({"application"}, false, "system");
        find_option(user_config["kez"]["application"]["build"]["configurations"]["options"],
                    "cxx-flags")["enabled_value"] = "-Og ${library.incflags}";

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        ASSERT_EQ(plan[0].commands.size(), 3U);
        EXPECT_EQ(plan[0].commands[0], "echo -I/opt/env/library/include -L/opt/env/library/lib64 "
                                       "-Wl,-rpath,/opt/env/library/lib64");
        EXPECT_EQ(plan[0].commands[2], drop_libtool_archives("application"));
        const std::string& command = plan[0].commands[1];
        EXPECT_NE(command.find("-DFEATURE=ON"), std::string::npos);
        EXPECT_NE(command.find("-DCMAKE_INSTALL_PREFIX=\"/opt/env/application\""),
                  std::string::npos);
        EXPECT_NE(command.find("-DCMAKE_C_FLAGS=\"-O2\""), std::string::npos);
        EXPECT_EQ(command.find("-DCMAKE_C_FLAGS=\"-I/opt/env/include\""), std::string::npos);
        EXPECT_NE(command.find("-DCMAKE_CXX_FLAGS=\"-Og -I/opt/env/library/include\""),
                  std::string::npos);
        EXPECT_NE(command.find("-DCMAKE_EXE_LINKER_FLAGS=\"-L/opt/env/library/lib64 "
                               "-Wl,-rpath,/opt/env/library/lib64 -lexample\""),
                  std::string::npos);
        EXPECT_NE(command.find("-DCMAKE_BUILD_RPATH=\"/opt/env/library/lib64\""),
                  std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, UsesCompilerSpecificAutotoolsLinkerFlags) {
        write_package("nvhpc-compilers", R"(
recipe:
  name: nvhpc-compilers
  type: compiler
  properties:
    c: ${compiler.prefix}/bin/nvc
    cxx: ${compiler.prefix}/bin/nvc++
    fort: ${compiler.prefix}/bin/nvfortran
    lib: ${compiler.prefix}/lib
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
        write_package("application", R"(
recipe:
  name: application
  type: package
  toolchain: autotools
  dependencies: [library]
  build:
    configurations:
      options:
        - name: enable-feature
)");

        const YAML::Node user_config =
            gen_user_config({"application"}, false, "nvhpc-compilers@1.0");

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        ASSERT_EQ(plan[0].commands.size(), 2U);
        const std::string& command = plan[0].commands[0];
        EXPECT_NE(command.find("./configure --enable-feature"), std::string::npos);
        EXPECT_NE(command.find("CC=\"/opt/compilers/nvhpc-compilers-1.0/nvhpc-compilers/bin/nvc\""),
                  std::string::npos);
        EXPECT_NE(
            command.find("CXXFLAGS=\"-O3 -march=native -mtune=native -I/opt/env/library/include\""),
            std::string::npos);
        EXPECT_NE(
            command.find("LDFLAGS=\"-L/opt/compilers/nvhpc-compilers-1.0/nvhpc-compilers/lib "
                         "-Xlinker -rpath,/opt/compilers/nvhpc-compilers-1.0/nvhpc-compilers/lib "
                         "-L/opt/env/library/lib -Xlinker -rpath,/opt/env/library/lib\""),
            std::string::npos);
        EXPECT_EQ(command.find("LIBS="), std::string::npos);
        EXPECT_EQ(plan[0].commands[1], drop_libtool_archives("application"));
    }

    TEST_F(TemporaryUserConfigParserDatabase, DropsLibtoolArchivesAfterPostprocessing) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  toolchain: autotools
  build:
    postprocessing: echo post-install
    stages:
      - target: install
)");

        const YAML::Node user_config = gen_user_config({"application"}, false, "system");
        const BashCommandPlan plan   = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        const std::vector<std::string>& commands = plan[0].commands;
        ASSERT_GE(commands.size(), 2U);
        // The recipe's own post-installation hook keeps its position, and the
        // archive removal runs after it, so a package that installs files there
        // still has them cleaned.
        EXPECT_EQ(commands[commands.size() - 2], "echo post-install");
        EXPECT_EQ(commands.back(), drop_libtool_archives("application"));
    }

    TEST_F(TemporaryUserConfigParserDatabase, WarnsWhenConfiguredCompilerIsNotInstalled) {
        const std::string application = R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: echo ${application.prefix}
)";
        write_package("application", application);

        // Point the compiler root inside the temp directory so the assertion
        // cannot be satisfied or broken by the host's /opt layout.
        UserConfigParserSettings parser_settings = settings();
        parser_settings.compilers_prefix         = path_ / "compilers";
        const YAML::Node user_config             = YAML::Load(R"(
kez:
  application:
    version: 1.0
    compiler: gcc@13.4.0
recipe:
  abstract_packages: {}
  dependencies: [application]
  targets: [application]
)");

        testing::internal::CaptureStdout();
        parse_user_config(user_config, parser_settings);
        const std::string output = testing::internal::GetCapturedStdout();

        EXPECT_NE(output.find("[W]:"), std::string::npos);
        EXPECT_NE(output.find("compiler 'gcc@13.4.0' is not installed"), std::string::npos);
        EXPECT_NE(output.find((parser_settings.compilers_prefix / "gcc-13.4.0" / "gcc").string()),
                  std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, KeepsQuietWhenConfiguredCompilerIsInstalled) {
        const std::string application = R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: echo ${application.prefix}
)";
        write_package("application", application);
        const std::filesystem::path compilers = path_ / "compilers";
        std::filesystem::create_directories(compilers / "gcc-13.4.0" / "gcc");

        UserConfigParserSettings parser_settings = settings();
        parser_settings.compilers_prefix         = compilers;
        const YAML::Node user_config             = YAML::Load(R"(
kez:
  application:
    version: 1.0
    compiler: gcc@13.4.0
recipe:
  abstract_packages: {}
  dependencies: [application]
  targets: [application]
)");

        testing::internal::CaptureStdout();
        parse_user_config(user_config, parser_settings);
        const std::string output = testing::internal::GetCapturedStdout();

        EXPECT_EQ(output.find("is not installed"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, KeepsQuietForSystemCompiler) {
        const std::string application = R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: echo ${application.prefix}
)";
        write_package("application", application);
        const YAML::Node user_config = YAML::Load(R"(
kez:
  application:
    version: 1.0
    compiler: system
recipe:
  abstract_packages: {}
  dependencies: [application]
  targets: [application]
)");

        testing::internal::CaptureStdout();
        parse_user_config(user_config, settings());
        const std::string output = testing::internal::GetCapturedStdout();

        EXPECT_EQ(output.find("is not installed"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, WarnsWhenConfiguredMpiIsNotInstalled) {
        const std::string application = R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: echo ${application.prefix}
)";
        write_package("application", application);
        write_package("openmpi", R"(
recipe:
  name: openmpi
  type: mpi
  source:
    type: tarball
    releases:
      - version: 5.0.10
        url: https://example.invalid/openmpi.tar.gz
)");
        UserConfigParserSettings parser_settings = settings();
        parser_settings.mpis_prefix              = path_ / "mpis";
        const YAML::Node user_config             = YAML::Load(R"(
kez:
  application:
    version: 1.0
    compiler: system
  openmpi:
    version: 5.0.10
    compiler: system
recipe:
  abstract_packages: {}
  dependencies: [application, openmpi]
  targets: [application]
)");

        testing::internal::CaptureStdout();
        parse_user_config(user_config, parser_settings);
        const std::string output = testing::internal::GetCapturedStdout();

        EXPECT_NE(output.find("MPI 'openmpi@5.0.10' is not installed"), std::string::npos);
        EXPECT_NE(output.find(
                      (parser_settings.mpis_prefix / "openmpi-5.0.10-system" / "openmpi").string()),
                  std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, KeepsQuietForToolchainsThePlanInstalls) {
        write_package("gcc", R"(
recipe:
  name: gcc
  type: compiler
  source:
    type: tarball
    releases:
      - version: 13.4.0
        url: https://example.invalid/gcc.tar.gz
  build:
    configurations:
      command: echo ${gcc.prefix}
  properties:
    c: ${gcc.prefix}/bin/gcc
)");
        write_package("openmpi", R"(
recipe:
  name: openmpi
  type: mpi
  source:
    type: tarball
    releases:
      - version: 5.0.10
        url: https://example.invalid/openmpi.tar.gz
  build:
    configurations:
      command: echo ${openmpi.prefix}
)");
        clear_db_cache();

        // Both toolchains are targets carrying a build section, so the plan
        // installs them itself and their absence at parse time must not be
        // reported.
        const YAML::Node user_config = YAML::Load(R"(
kez:
  gcc:
    version: 13.4.0
    compiler: system
    build: {}
  openmpi:
    version: 5.0.10
    compiler: gcc@13.4.0
    build: {}
recipe:
  abstract_packages: {}
  dependencies: [openmpi, gcc]
  targets: [gcc, openmpi]
)");

        testing::internal::CaptureStdout();
        parse_user_config(user_config, settings());
        const std::string output = testing::internal::GetCapturedStdout();

        EXPECT_EQ(output.find("is not installed"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, KeepsQuietForToolchainBuiltByPlannedParentVendor) {
        write_package("nvhpc", R"(
recipe:
  name: nvhpc
  type: vendor
  source:
    type: tarball
    releases:
      - version: 1.0
        url: https://example.invalid/nvhpc.tar.gz
  build:
    configurations:
      command: echo ${nvhpc.prefix}
)");
        // A vendor toolchain whose prefix lives inside its parent's tree, as the
        // real nvhpc-compilers recipe does.
        write_package("nvhpc-compilers", R"(
recipe:
  name: nvhpc-compilers
  type: vendor
  dependencies: [nvhpc]
  properties:
    parent: nvhpc
    prefix: ${nvhpc.prefix}/compilers
    c: ${nvhpc-compilers.prefix}/bin/nvc
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: echo ${application.prefix}
)");
        clear_db_cache();

        UserConfigParserSettings parser_settings = settings();
        parser_settings.vendors_prefix           = path_ / "vendors";
        const YAML::Node user_config             = YAML::Load(R"(
kez:
  application:
    version: 1.0
    compiler: nvhpc-compilers@1.0
  nvhpc-compilers:
    version: 1.0
    compiler: system
  nvhpc:
    version: 1.0
    compiler: system
recipe:
  abstract_packages: {}
  dependencies: [application, nvhpc-compilers, nvhpc]
  targets: [application]
)");

        testing::internal::CaptureStdout();
        const BashCommandPlan plan = parse_user_config(user_config, parser_settings);
        const std::string output   = testing::internal::GetCapturedStdout();

        // nvhpc is a non-target dependency the plan builds, and its prefix
        // contains the nvhpc-compilers prefix, so the toolchain must not be
        // reported missing.
        EXPECT_TRUE(std::any_of(plan.begin(), plan.end(), [](const PackageCommands& package) {
            return package.package == "nvhpc";
        }));
        EXPECT_EQ(output.find("is not installed"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, WarnsWhenBuildCompilerVersionDiffersFromTarget) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  build:
    configurations:
      command: echo ${application.prefix}
)");
        write_package("gcc", R"(
recipe:
  name: gcc
  type: compiler
  source:
    type: tarball
    releases:
      - version: 16.0
        url: https://example.invalid/gcc.tar.gz
  build:
    configurations:
      command: echo ${gcc.prefix}
  properties:
    c: ${gcc.prefix}/bin/gcc
)");
        clear_db_cache();

        // gcc is a target at 16.0 and carries a build section, so the plan
        // installs compilers/gcc-16.0/gcc.  The build compiler asked for is
        // gcc@15.0, a sibling under the same root: the plan does not produce it,
        // so it must already exist.
        const YAML::Node user_config = YAML::Load(R"(
kez:
  gcc:
    version: 16.0
    compiler: system
    build: {}
  application:
    version: 1.0
    compiler: gcc@15.0
recipe:
  abstract_packages: {}
  dependencies: [application, gcc]
  targets: [gcc]
)");

        UserConfigParserSettings parser_settings = settings();
        parser_settings.compilers_prefix         = path_ / "compilers";

        testing::internal::CaptureStdout();
        const BashCommandPlan plan = parse_user_config(user_config, parser_settings);
        const std::string output   = testing::internal::GetCapturedStdout();

        // Positive control: gcc@16.0 really is a planned prefix, so the warning
        // below must come from the sibling prefix not being contained in it.
        EXPECT_TRUE(std::any_of(plan.begin(), plan.end(), [](const PackageCommands& package) {
            return package.package == "gcc";
        }));
        EXPECT_NE(output.find("compiler 'gcc@15.0' is not installed"), std::string::npos);
        EXPECT_NE(output.find((parser_settings.compilers_prefix / "gcc-15.0" / "gcc").string()),
                  std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           KeepsSystemBuildCompilerSeparateFromSameNamedCompilerTarget) {
        write_package("gcc", R"(
recipe:
  name: gcc
  type: compiler
  toolchain: autotools
  source:
    type: tarball
    releases:
      - version: 16.0
        url: https://example.invalid/gcc-16.0.tar.gz
  build:
    configurations: {}
  properties:
    c: ${gcc.prefix}/bin/gcc
    cxx: ${gcc.prefix}/bin/g++
    fort: ${gcc.prefix}/bin/gfortran
    lib: ${gcc.prefix}/lib64
)");
        clear_db_cache();

        const YAML::Node user_config = gen_user_config({"gcc"}, false, "system", {{"gcc", "16.0"}});
        const BashCommandPlan plan   = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        const auto configure = std::find_if(
            plan[0].commands.begin(), plan[0].commands.end(),
            [](const std::string& command) { return command.rfind("./configure", 0) == 0; });
        ASSERT_NE(configure, plan[0].commands.end());
        EXPECT_NE(configure->find("--prefix=\"/opt/compilers/gcc-16.0/gcc\""), std::string::npos);
        EXPECT_NE(configure->find("CC=\"/opt/system/bin/gcc\""), std::string::npos);
        EXPECT_EQ(configure->find("CC=\"/opt/compilers/gcc-16.0/gcc/bin/gcc\""), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           KeepsOlderBuildCompilerSeparateFromSameNamedCompilerTarget) {
        write_package("gcc", R"(
recipe:
  name: gcc
  type: compiler
  toolchain: autotools
  source:
    type: tarball
    releases:
      - version: 16.0
        url: https://example.invalid/gcc-16.0.tar.gz
      - version: 15.0
        url: https://example.invalid/gcc-15.0.tar.gz
  build:
    configurations: {}
  properties:
    c: ${gcc.prefix}/bin/gcc
    cxx: ${gcc.prefix}/bin/g++
    fort: ${gcc.prefix}/bin/gfortran
    lib: ${gcc.prefix}/lib64
)");
        clear_db_cache();

        const YAML::Node user_config =
            gen_user_config({"gcc"}, false, "gcc@15.0", {{"gcc", "16.0"}});
        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        const auto configure = std::find_if(
            plan[0].commands.begin(), plan[0].commands.end(),
            [](const std::string& command) { return command.rfind("./configure", 0) == 0; });
        ASSERT_NE(configure, plan[0].commands.end());
        EXPECT_NE(configure->find("--prefix=\"/opt/compilers/gcc-16.0/gcc\""), std::string::npos);
        EXPECT_NE(configure->find("CC=\"/opt/compilers/gcc-15.0/gcc/bin/gcc\""), std::string::npos);
        EXPECT_EQ(configure->find("CC=\"/opt/compilers/gcc-16.0/gcc/bin/gcc\""), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, SelectsVersionedRecipeAndResolvesItsCanonicalName) {
        write_package("demo", R"(
recipe:
  name: demo
  type: package
)");
        write_package("demo", "1.0-1.9.yaml", R"(
recipe:
  name: demo-v1
  type: package
  build:
    configurations:
      command: echo ${demo-v1.prefix}
)");
        const YAML::Node user_config = YAML::Load(R"(
kez:
  demo:
    version: 1.5
    compiler: system
recipe:
  abstract_packages: {}
  dependencies: [demo]
  targets: [demo]
)");

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        EXPECT_EQ(plan[0].package, "demo");
        EXPECT_EQ(plan[0].commands,
                  std::vector<std::string>({"echo /opt/env/demo", drop_libtool_archives("demo")}));
    }

    TEST_F(TemporaryUserConfigParserDatabase, PlansGzipSourceDownloadAndDecompression) {
        write_package("tool", R"(
recipe:
  name: tool
  type: package
  source:
    type: gzip
    releases:
      - version: 1.2.3
        url: https://example.invalid/tool-linux-${kez.arch}.gz
  build:
    postprocessing: install -m 755 source ${tool.prefix}/bin/tool
)");
        clear_db_cache();

        const YAML::Node user_config = gen_user_config({"tool"}, false, "system");
        const BashCommandPlan plan   = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        const std::vector<std::string>& commands = plan[0].commands;
        ASSERT_EQ(commands.size(), 8U);

        EXPECT_EQ(commands[0], "wget --quiet --show-progress --no-check-certificate "
                               "--output-document=source.gz "
                               "'https://example.invalid/tool-linux-x86_64.gz'");
        EXPECT_EQ(commands[1],
                  "bash '" + (path_ / "tools" / "unpack.sh").string() + "' source.gz source");
        // The archive is removed and cached before entering the unpack directory, so
        // the cached tarball holds the source tree rather than the payload file.
        EXPECT_EQ(commands[2], "rm source.gz");
        EXPECT_EQ(commands[3], "mkdir -p '/opt/.cache'");
        EXPECT_EQ(commands[4],
                  store_source(source_cache("tool-1.2.3", SourceType::GZip,
                                            "https://example.invalid/tool-linux-x86_64.gz")));
        EXPECT_EQ(commands[5], "cd source");
        // The unpack directory and the decompressed payload share the name "source",
        // so the recipe renames it on install. gzip restores no file mode, hence the
        // explicit 755 that a plain copy would not provide.
        EXPECT_EQ(commands[6], "install -m 755 source /opt/env/tool/bin/tool");
        EXPECT_EQ(commands[7], drop_libtool_archives("tool"));
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           UsesRenamedInstallRootForManagedTargetButKeepsPackageVersion) {
        write_package("openmpi", R"(
recipe:
  name: openmpi
  type: mpi
  source:
    type: tarball
    releases:
      - version: 5.0.10
        url: https://example.invalid/openmpi.tar.gz
  build:
    configurations:
      command: echo ${openmpi.prefix} ${openmpi.version}
)");
        const YAML::Node user_config                          = YAML::Load(R"(
kez:
  openmpi:
    version: 5.0.10
    compiler: system
    build: {}
recipe:
  abstract_packages: {}
  dependencies: [openmpi]
  targets: [openmpi]
)");
        UserConfigParserSettings parser_settings              = settings();
        parser_settings.install_prefix                        = "/opt/mpis/openmpi-nohcoll-system";
        parser_settings.use_install_prefix_for_managed_target = true;

        const BashCommandPlan plan = parse_user_config(user_config, parser_settings);

        ASSERT_EQ(plan.size(), 1U);
        EXPECT_NE(std::find(plan[0].commands.begin(), plan[0].commands.end(),
                            "echo /opt/mpis/openmpi-nohcoll-system/openmpi 5.0.10"),
                  plan[0].commands.end());
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesForwardConditionReferencesToOptionStates) {
        write_package("helper", R"(
recipe:
  name: helper
  type: package
  build:
    configurations:
      options:
        - name: use_cuda
          user_configurable: true
          enabled:
            default: false
          enabled_format: ""
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [helper]
  build:
    configurations:
      command: configure
      options:
        - name: FLAGS
          enabled_value:
            default: base
            conditions:
              - condition: ${helper.config.use_cuda} true
                action: append
                value: cuda
)");

        const YAML::Node user_config = YAML::Load(R"(
kez:
  application:
    compiler: system
  helper:
    compiler: system
    build:
      configurations:
        options:
          - name: use_cuda
            enabled: true
            enabled_value: ~
            disabled_value: ~
recipe:
  abstract_packages: {}
  dependencies: [application, helper]
  targets: [application]
)");

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        EXPECT_EQ(plan[0].package, "application");
        ASSERT_EQ(plan[0].commands.size(), 2U);
        EXPECT_EQ(plan[0].commands[0], "configure FLAGS=\"base cuda\"");
        EXPECT_EQ(plan[0].commands[1], drop_libtool_archives("application"));
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           EvaluatesLogicalEnvironmentVersionAndRequirementConditionsAfterComponentSplit) {
        write_package("helper", R"(
recipe:
  name: helper
  type: package
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [helper]
  build:
    configurations:
      command: configure
      environment:
        - name: KEZ_CONDITION_MARK
          user_configurable: true
          default: ~
      options:
        - name: feature
          user_configurable: true
          enabled:
            default: false
          enabled_format: ""
        - name: FLAGS
          enabled_value:
            default: base
            conditions:
              - condition: environment ${application.env.KEZ_CONDITION_MARK}
                action: append
                value: environment
              - condition: version ${application.version}>=2.0,<3.0
                action: append
                value: version
              - condition: not (${application.config.feature} false || false)
                action: append
                value: logical
              - condition: required helper && true
                action: append
                value: required
)");

        const YAML::Node user_config = YAML::Load(R"(
kez:
  application:
    version: 2.5
    compiler: system
    build:
      configurations:
        environment:
          - name: KEZ_CONDITION_MARK
            value: present
        options:
          - name: feature
            enabled: true
            enabled_value: ~
            disabled_value: ~
  helper:
    compiler: system
recipe:
  abstract_packages: {}
  dependencies: [application, helper]
  targets: [application]
)");

        unsetenv("KEZ_CONDITION_MARK");
        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        ASSERT_EQ(plan[0].commands.size(), 4U);
        EXPECT_NE(plan[0].commands[0].find("export KEZ_CONDITION_MARK=\"present\""),
                  std::string::npos);
        EXPECT_EQ(plan[0].commands[1],
                  "configure FLAGS=\"base environment version logical required\"");
        EXPECT_NE(plan[0].commands[2].find("else unset KEZ_CONDITION_MARK"), std::string::npos);
        EXPECT_EQ(plan[0].commands[3], drop_libtool_archives("application"));
    }

    TEST_F(TemporaryUserConfigParserDatabase, RejectsInvalidConfigOptionConditionNames) {
        write_package("helper", R"(
recipe:
  name: helper
  type: package
  build:
    configurations:
      options:
        - name: use_feature
          user_configurable: true
          enabled:
            default: false
          enabled_format: ""
)");
        write_package("application", R"(
recipe:
  name: application
  type: package
  dependencies: [helper]
  build:
    configurations:
      command: configure
      options:
        - name: FLAGS
          enabled_value:
            default: base
            conditions:
              - condition: ${helper.config.use-feature} true
                action: append
                value: typo
)");

        const YAML::Node user_config                   = YAML::Load(R"(
kez:
  application:
    compiler: system
  helper:
    compiler: system
    build:
      configurations:
        options:
          - name: use_feature
            enabled: true
            enabled_value: ~
            disabled_value: ~
recipe:
  abstract_packages: {}
  dependencies: [application, helper]
  targets: [application]
)");
        const UserConfigParserSettings parser_settings = settings();

        EXPECT_EXIT(static_cast<void>(parse_user_config(user_config, parser_settings)),
                    ::testing::ExitedWithCode(EXIT_FAILURE),
                    "condition references unresolved option 'helper.config.use-feature'");
    }

    TEST_F(TemporaryUserConfigParserDatabase, Hdf5UsesTheSameFeatureNamesAcrossToolchains) {
        write_repository_package("hdf5");
        for (const std::string range : {"1.10.0-1.13.0.yaml", "1.14.0-1.14.6.yaml"}) {
            write_package(
                "hdf5", range,
                read_file(
                    (std::filesystem::path(KEZ_SOURCE_DIR) / "database/hdf5" / range).string()));
        }
        write_package("zlib", R"(
recipe:
  name: zlib
  type: package
)");
        write_package("mpi", R"(
recipe:
  name: mpi
  type: package
  properties:
    c: /usr/bin/mpicc
    cxx: /usr/bin/mpicxx
    fort: /usr/bin/mpifort
)");
        for (const std::string version : {"1.13.0", "1.14.6", "2.1.1"}) {
            SCOPED_TRACE(version);
            YAML::Node config  = gen_user_config({"hdf5"}, false, "system", {{"hdf5", version}});
            YAML::Node options = config["kez"]["hdf5"]["build"]["configurations"]["options"];
            for (const std::string name : {"cxx", "fortran", "high-level", "mpi", "zlib"}) {
                find_option(options, name)["enabled"] = true;
            }
            auto hdf5_commands = [&]() {
                std::string result;
                for (const auto& package : parse_user_config(config, settings())) {
                    if (package.package != "hdf5") continue;
                    for (const auto& command : package.commands) result += command + "\n";
                }
                return result;
            };
            const std::string enabled = hdf5_commands();
            const bool autotools      = version == "1.13.0";
            const std::string cxx     = autotools ? "--enable-cxx" : "-DHDF5_BUILD_CPP_LIB=\"ON\"";
            const std::string fortran =
                autotools ? "--enable-fortran" : "-DHDF5_BUILD_FORTRAN=\"ON\"";
            const std::string mpi =
                autotools ? "--enable-parallel" : "-DHDF5_ENABLE_PARALLEL=\"ON\"";
            const std::string zlib = autotools             ? "--with-zlib=\"/opt/env/zlib\""
                                     : version == "1.14.6" ? "-DHDF5_ENABLE_Z_LIB_SUPPORT=\"ON\""
                                                           : "-DHDF5_ENABLE_ZLIB_SUPPORT=\"ON\"";
            for (const auto& flag : {cxx, fortran, mpi, zlib}) {
                EXPECT_NE(enabled.find(flag), std::string::npos) << flag;
            }
            for (const std::string name : {"cxx", "fortran", "mpi", "zlib"}) {
                find_option(options, name)["enabled"] = false;
            }
            const std::string disabled = hdf5_commands();
            for (const auto& flag : {cxx, fortran, mpi, zlib}) {
                EXPECT_EQ(disabled.find(flag), std::string::npos) << flag;
            }
            if (autotools) {
                EXPECT_NE(disabled.find("--disable-parallel"), std::string::npos);
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase, PositiveOptionNamesPreserveNegativeConfigureFlags) {
        write_package("application", R"(
recipe:
  name: application
  type: package
  toolchain: autotools
  build:
    configurations:
      options:
        - name: gui
          enabled_format: ""
          disabled_format: disable-gui
          user_configurable: true
          enabled: {default: false}
)");
        YAML::Node config = gen_user_config({"application"}, false, "system");
        YAML::Node gui =
            find_option(config["kez"]["application"]["build"]["configurations"]["options"], "gui");
        EXPECT_FALSE(gui["enabled"].as<bool>());
        auto command = [&]() {
            return parse_user_config(config, settings()).back().commands.front();
        };
        EXPECT_NE(command().find("--disable-gui"), std::string::npos);
        gui["enabled"] = true;
        EXPECT_EQ(command().find("--disable-gui"), std::string::npos);
        EXPECT_EQ(command().find("--gui"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, CanonicalPythiaSettingsSuppressGeneratedDuplicates) {
        write_repository_package("pythia");
        write_package("hepmc3", "recipe: {name: hepmc3, type: package}\n");
        YAML::Node config  = gen_user_config({"pythia"}, false, "system");
        YAML::Node options = config["kez"]["pythia"]["build"]["configurations"]["options"];
        std::unordered_set<std::string> names;
        for (const auto& option : options) {
            EXPECT_TRUE(names.insert(option["name"].as<std::string>()).second);
        }
        find_option(options, "cxx-flags")["enabled_value"] = "-O2 -fPIC";
        const BashCommandPlan plan                         = parse_user_config(config, settings());
        const auto pythia = std::find_if(plan.begin(), plan.end(), [](const auto& package) {
            return package.package == "pythia";
        });
        ASSERT_NE(pythia, plan.end());
        const auto configure = std::find_if(
            pythia->commands.begin(), pythia->commands.end(),
            [](const std::string& command) { return command.rfind("./configure", 0) == 0; });
        ASSERT_NE(configure, pythia->commands.end());
        EXPECT_NE(configure->find("--cxx=\"/usr/bin/g++\""), std::string::npos);
        EXPECT_NE(configure->find("--cxx-common=\"-O2 -fPIC\""), std::string::npos);
        EXPECT_EQ(configure->find(" CXX="), std::string::npos);
        EXPECT_EQ(configure->find(" CXXFLAGS="), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, ParsesARepositoryRecipeEndToEnd) {
        const std::filesystem::path source = KEZ_SOURCE_DIR;
        setenv("KEZ_DB", (source / "database").c_str(), 1);
        setenv("KEZ_HOME", source.c_str(), 1);
        clear_db_cache();

        const YAML::Node user_config             = gen_user_config({"fio"}, false, "system");
        UserConfigParserSettings parser_settings = settings();
        parser_settings.kez_home                 = source;
        const BashCommandPlan plan               = parse_user_config(user_config, parser_settings);

        ASSERT_EQ(plan.size(), 2U);
        EXPECT_EQ(plan[0].package, "libaio");
        EXPECT_EQ(plan[1].package, "fio");
        for (const PackageCommands& package : plan) {
            for (const std::string& command : package.commands) {
                EXPECT_EQ(command.find("${fio."), std::string::npos);
                EXPECT_EQ(command.find("${libaio."), std::string::npos);
            }
        }

        testing::internal::CaptureStdout();
        const YAML::Node complex_user_config = gen_user_config({"dftbplus"}, false, "system");
        testing::internal::GetCapturedStdout();
        parser_settings.external_packages["rdma-core"] = {"/usr", "1"};
        const BashCommandPlan complex_plan =
            parse_user_config(complex_user_config, parser_settings);
        EXPECT_GE(complex_plan.size(), 3U);
        for (const PackageCommands& package : complex_plan) {
            for (const std::string& command : package.commands) {
                std::size_t position = 0;
                while ((position = command.find("${", position)) != std::string::npos) {
                    const std::size_t closing = command.find('}', position + 2);
                    ASSERT_NE(closing, std::string::npos);
                    EXPECT_EQ(command.substr(position + 2, closing - position - 2).find('.'),
                              std::string::npos)
                        << command;
                    position = closing + 1;
                }
            }
        }
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           SchedulesBuildableDependenciesReachableThroughPropertyOnlyFacade) {
        const std::filesystem::path source = KEZ_SOURCE_DIR;
        setenv("KEZ_DB", (source / "database").c_str(), 1);
        setenv("KEZ_HOME", source.c_str(), 1);
        clear_db_cache();

        // llamacpp -> {cuda, nvhpc-nccl}, and nvhpc-nccl -> nvhpc. nvhpc-nccl is a
        // property-only facade (no source/build) so it emits no commands and is absent
        // from the plan; llamacpp must still wait on nvhpc, the buildable package the
        // facade depends on, so that parallel installation orders nvhpc before llamacpp.
        const YAML::Node user_config             = gen_user_config({"llamacpp"}, false, "system");
        UserConfigParserSettings parser_settings = settings();
        parser_settings.kez_home                 = source;
        const BashCommandPlan plan               = parse_user_config(user_config, parser_settings);

        std::vector<std::string> plan_packages;
        std::vector<std::string> llamacpp_dependencies;
        for (const PackageCommands& package : plan) {
            plan_packages.push_back(package.package);
            if (package.package == "llamacpp") {
                llamacpp_dependencies = package.dependencies;
            }
        }

        ASSERT_NE(std::find(plan_packages.begin(), plan_packages.end(), "nvhpc"),
                  plan_packages.end())
            << "nvhpc must be built as part of the llamacpp plan";
        ASSERT_NE(std::find(plan_packages.begin(), plan_packages.end(), "llamacpp"),
                  plan_packages.end())
            << "llamacpp must be built as part of the plan";
        // The facade itself produces no commands and must not appear as a plan package.
        EXPECT_EQ(std::find(plan_packages.begin(), plan_packages.end(), "nvhpc-nccl"),
                  plan_packages.end())
            << "nvhpc-nccl is a property-only facade and should not be a plan package";
        EXPECT_NE(std::find(llamacpp_dependencies.begin(), llamacpp_dependencies.end(), "cuda"),
                  llamacpp_dependencies.end())
            << "llamacpp must depend on cuda";
        EXPECT_NE(std::find(llamacpp_dependencies.begin(), llamacpp_dependencies.end(), "nvhpc"),
                  llamacpp_dependencies.end())
            << "llamacpp must depend on nvhpc transitively via the nvhpc-nccl facade";
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           RebuildSetIncludesDependentsReachedThroughPropertyOnlyFacade) {
        const std::filesystem::path source = KEZ_SOURCE_DIR;
        setenv("KEZ_DB", (source / "database").c_str(), 1);
        setenv("KEZ_HOME", source.c_str(), 1);
        clear_db_cache();

        const YAML::Node user_config             = gen_user_config({"llamacpp"}, false, "system");
        UserConfigParserSettings parser_settings = settings();
        parser_settings.kez_home                 = source;
        const BashCommandPlan plan               = parse_user_config(user_config, parser_settings);

        // Rebuilding nvhpc must rebuild llamacpp, which reaches nvhpc only through the
        // nvhpc-nccl facade. Without the transitive scheduling edge, nvhpc would have no
        // dependents in the plan and llamacpp would be wrongly omitted from the rebuild set.
        const std::vector<std::string> rebuild_set = compute_rebuild_set(plan, "nvhpc");
        EXPECT_NE(std::find(rebuild_set.begin(), rebuild_set.end(), "nvhpc"), rebuild_set.end())
            << "the rebuilt package must be in its own rebuild set";
        EXPECT_NE(std::find(rebuild_set.begin(), rebuild_set.end(), "llamacpp"), rebuild_set.end())
            << "llamacpp must be rebuilt when nvhpc changes";
        EXPECT_EQ(std::find(rebuild_set.begin(), rebuild_set.end(), "cuda"), rebuild_set.end())
            << "cuda is independent of nvhpc and must not be rebuilt";
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesVersionMajorFromSourceRelease) {
        write_package("mypkg", R"(
recipe:
  name: mypkg
  type: package
  source:
    type: tarball
    releases:
      - version: 2.0.0
        url: https://example.invalid/mypkg.tar.gz
  build:
    configurations:
      command: echo ${mypkg.version.major}
)");
        const YAML::Node user_config = YAML::Load(R"(
kez:
  mypkg:
    version: 2.0.0
    compiler: system
    build: {}
recipe:
  abstract_packages: {}
  dependencies: [mypkg]
  targets: [mypkg]
)");

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        EXPECT_NE(std::find(plan[0].commands.begin(), plan[0].commands.end(), "echo 2"),
                  plan[0].commands.end());
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesMinorVersionInVendorLibraryDirectory) {
        write_package("vendor", R"(
recipe:
  name: vendor
  type: vendor
  source:
    type: tarball
    releases:
      - version: 2026.1.0.192
        url: https://example.invalid/vendor.tar.gz
  build:
    postprocessing: echo ${vendor.lib}
  properties:
    lib: ${vendor.prefix}/${vendor.version.major}.${vendor.version.minor}/lib
)");
        const auto config = gen_user_config({"vendor"}, false, "system");
        const auto plan   = parse_user_config(config, settings());
        ASSERT_EQ(plan.size(), 1U);
        const std::string expected =
            "echo " + (settings().vendors_prefix / "vendor-2026.1.0.192/2026.1/lib").string();
        EXPECT_NE(std::find(plan[0].commands.begin(), plan[0].commands.end(), expected),
                  plan[0].commands.end());
    }

    TEST_F(TemporaryUserConfigParserDatabase, RendersNativeVendorCompilerDefaultsAndRuntimePolicy) {
        write_package("vendor", R"(
recipe:
  name: vendor
  type: vendor
  properties:
    runtime_kind: nvhpc
    c: ${vendor.prefix}/bin/nvc
    cxx: ${vendor.prefix}/bin/nvc++
    fort: ${vendor.prefix}/bin/nvfortran
)");
        write_package("probe", R"(
recipe:
  name: probe
  type: package
  build:
    postprocessing: ${compiler.c} source.c -o ${probe.prefix}/probe
)");
        auto config                        = gen_user_config({"probe"}, false, "system");
        config["kez"]["probe"]["compiler"] = "vendor@1.0";
        auto selected                      = settings();
        selected.finalize_runtime          = true;
        const auto plan                    = parse_user_config(config, selected);
        ASSERT_EQ(plan.size(), 1U);
        std::string all;
        for (const auto& command : plan[0].commands) all += command + "\n";
        EXPECT_EQ(all.find(" configure-compiler "), std::string::npos);
        EXPECT_NE(all.find("export KEZ_CXX_RUNTIME='/opt/system'"), std::string::npos);
        EXPECT_NE(all.find("/opt/vendors/vendor-1.0/bin/nvc source.c"), std::string::npos);
        EXPECT_NE(all.find("--cxx-runtime-root '/opt/system'"), std::string::npos);
        EXPECT_NE(all.find("--profile-root '/opt/env'"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase, PrebuiltClangCompilerUsesVendorPolicyInCompilers) {
        write_package("aocc", R"(
recipe:
  name: aocc
  type: compiler
  source:
    type: script
    releases:
      - version: '6.0'
  build:
    postprocessing: echo installed
  properties:
    runtime_kind: clang
    runtime_policy: vendor
    runtime_skip_foreign: true
    c: ${aocc.prefix}/bin/clang
    cxx: ${aocc.prefix}/bin/clang++
    fort: ${aocc.prefix}/bin/flang
)");
        auto selected             = settings();
        selected.finalize_runtime = true;
        const auto plan = parse_user_config(gen_user_config({"aocc"}, false, "system"), selected);
        ASSERT_EQ(plan.size(), 1U);
        const auto& finalize = plan[0].commands.back();
        EXPECT_NE(finalize.find("finalize '/opt/compilers/aocc-6.0/aocc'"), std::string::npos);
        EXPECT_NE(finalize.find("--vendor --skip-foreign"), std::string::npos);
        EXPECT_EQ(finalize.find("--profile-root"), std::string::npos);

        write_package("probe", R"(
recipe:
  name: probe
  type: package
  build:
    postprocessing: ${compiler.c} probe.c
)");
        auto config                        = gen_user_config({"probe"}, false, "system");
        config["kez"]["probe"]["compiler"] = "aocc@6.0";
        const auto consumer                = parse_user_config(config, selected);
        ASSERT_EQ(consumer.size(), 1U);
        EXPECT_EQ(consumer[0].commands[1], "export KEZ_CXX_RUNTIME='/opt/system'");
    }

    TEST_F(TemporaryUserConfigParserDatabase, ForeignAssetOptOutRequiresVendorPolicy) {
        write_package("probe", R"(
recipe:
  name: probe
  type: package
  build:
    postprocessing: echo installed
  properties:
    runtime_skip_foreign: true
)");
        auto selected             = settings();
        selected.finalize_runtime = true;
        const auto config         = gen_user_config({"probe"}, false, "system");
        EXPECT_EXIT(parse_user_config(config, selected), testing::ExitedWithCode(EXIT_FAILURE),
                    "runtime_skip_foreign requires vendor policy");
    }

    TEST_F(TemporaryUserConfigParserDatabase, CompilerDependencyBuildsInCompilersBeforeConsumers) {
        write_package("helper", R"(
recipe:
  name: helper
  type: package
  build:
    postprocessing: echo helper ${helper.prefix}
)");
        write_package("gcc", R"(
recipe:
  name: gcc
  type: compiler
  dependencies: [helper]
  source:
    type: script
    releases:
      - version: 16.2.0
      - version: 12.4.0
  build:
    postprocessing: echo compiler ${gcc.prefix}
  properties:
    runtime_kind: gnu
    lib: ${gcc.prefix}/lib64
)");
        write_package("sdk", R"(
recipe:
  name: sdk
  type: vendor
  dependencies: [gcc@>=13.2.0]
  source:
    type: script
    releases:
      - version: '1.0'
  build:
    postprocessing: echo sdk
)");
        write_package("probe", R"(
recipe:
  name: probe
  type: package
  dependencies: [sdk]
  build:
    postprocessing: echo probe
)");
        write_file(path_ / "manifest.yaml", "system-stack:\n  gcc: 11.5.0\npaths:\n  vendors: " +
                                                (path_ / "vendors").string() + "\n");
        const auto config = gen_user_config({"probe"}, false, "system");
        EXPECT_EQ(config["kez"]["gcc"]["version"].Scalar(), "16.2.0");
        EXPECT_EQ(config["kez"]["gcc"]["compiler"].Scalar(), "system");
        auto selected             = settings();
        selected.finalize_runtime = true;
        const auto plan           = parse_user_config(config, selected);
        const auto provider = std::find_if(plan.begin(), plan.end(),
                                           [](const auto& item) { return item.package == "gcc"; });
        const auto helper = std::find_if(plan.begin(), plan.end(),
                                         [](const auto& item) { return item.package == "helper"; });
        const auto probe  = std::find_if(plan.begin(), plan.end(),
                                         [](const auto& item) { return item.package == "probe"; });
        ASSERT_NE(provider, plan.end());
        ASSERT_NE(helper, plan.end());
        ASSERT_NE(probe, plan.end());
        EXPECT_NE(std::find(provider->dependencies.begin(), provider->dependencies.end(), "helper"),
                  provider->dependencies.end());
        EXPECT_TRUE(helper->dependencies.empty());
        EXPECT_EQ(helper->state_prefix, "/opt/compilers/gcc-16.2.0");
        EXPECT_EQ(provider->state_prefix, helper->state_prefix);
        EXPECT_TRUE(probe->state_prefix.empty());
        EXPECT_NE(std::find(probe->dependencies.begin(), probe->dependencies.end(), "gcc"),
                  probe->dependencies.end());
        std::string helper_commands, probe_commands, provider_commands;
        for (const auto& command : helper->commands) helper_commands += command + "\n";
        for (const auto& command : probe->commands) probe_commands += command + "\n";
        for (const auto& command : provider->commands) provider_commands += command + "\n";
        EXPECT_NE(helper_commands.find("--cxx-runtime-root '/opt/system'"), std::string::npos);
        EXPECT_EQ(helper_commands.find("--profile-root"), std::string::npos);
        EXPECT_NE(probe_commands.find("--cxx-runtime-root '/opt/compilers/gcc-16.2.0/gcc'"),
                  std::string::npos);
        EXPECT_NE(provider_commands.find("--cxx-runtime-root '/opt/compilers/gcc-16.2.0/gcc'"),
                  std::string::npos);
        EXPECT_NE(provider_commands.find("echo compiler /opt/compilers/gcc-16.2.0/gcc"),
                  std::string::npos);
        EXPECT_EQ(provider_commands.find("--allow-root '/opt/env'"), std::string::npos);
        EXPECT_NE(helper_commands.find("echo helper /opt/compilers/gcc-16.2.0/helper"),
                  std::string::npos);

        // Reusing the compiler audits it without rebuilding it or its prerequisites.
        selected.compilers_prefix = path_ / "compilers";
        const auto installed      = selected.compilers_prefix / "gcc-16.2.0";
        write_file(installed / "gcc/bin/gcc", "installed\n");
        // A driver left behind by a failed installation is not reusable.
        const auto partial = parse_user_config(config, selected);
        EXPECT_TRUE(std::any_of(partial.begin(), partial.end(),
                                [](const auto& item) { return item.package == "helper"; }));
        write_file(installed / "gcc/lib64/libstdc++.so.6", "");
        write_file(installed / "gcc/lib64/libgcc_s.so.1", "");
        write_file(installed / "state.yaml", "state:\n  - gcc\n");
        const auto reused = parse_user_config(config, selected);
        EXPECT_EQ(std::count_if(reused.begin(), reused.end(),
                                [](const auto& item) { return item.package == "helper"; }),
                  0);
        const auto compiler = std::find_if(reused.begin(), reused.end(),
                                           [](const auto& item) { return item.package == "gcc"; });
        ASSERT_NE(compiler, reused.end());
        ASSERT_EQ(compiler->commands.size(), 2U);
        EXPECT_NE(compiler->commands.front().find(" configure-compiler "), std::string::npos);
        EXPECT_NE(compiler->commands.back().find("bin/kez_runtime' finalize"), std::string::npos);
        EXPECT_EXIT(gen_user_config({"probe", "gcc"}, false, "system", {{"gcc", "12.4.0"}}),
                    testing::ExitedWithCode(EXIT_FAILURE), ".*");
    }

    TEST_F(TemporaryUserConfigParserDatabase, ExplicitGccRuntimeIsAnInvocationSetting) {
        for (const auto name : {"first", "second"})
            write_package(name,
                          "recipe:\n  name: " + std::string(name) +
                              "\n  type: package\n  build:\n    postprocessing: echo build\n");
        auto config = gen_user_config({"first", "second"}, false, "system");
        EXPECT_EQ(config["kez"]["first"]["gcc_runtime"].Scalar(), "auto");
        auto selected             = settings();
        selected.finalize_runtime = true;
        for (const auto choice : {"system", "gcc@16.2.0", "/custom/gcc"}) {
            config["kez"]["first"]["gcc_runtime"] = choice;
            const auto expected = std::string(choice) == "system" ? selected.system_prefix
                                  : std::string(choice) == "gcc@16.2.0"
                                      ? selected.compilers_prefix / "gcc-16.2.0/gcc"
                                      : std::filesystem::path(choice);
            const auto plan     = parse_user_config(config, selected);
            ASSERT_EQ(plan.size(), 2U);
            for (const auto& package : plan) {
                const auto command =
                    "export KEZ_CXX_RUNTIME=" + shell_single_quote(expected.string());
                EXPECT_NE(std::find(package.commands.begin(), package.commands.end(), command),
                          package.commands.end());
                for (const auto& step : package.commands)
                    EXPECT_EQ(step.find(" configure-compiler "), std::string::npos);
            }
        }
        config["kez"]["second"]["gcc_runtime"] = "system";
        EXPECT_EXIT(parse_user_config(config, selected), testing::ExitedWithCode(EXIT_FAILURE),
                    "Conflicting gcc_runtime");
        config["kez"]["second"]["gcc_runtime"] = "auto";
        config["kez"]["first"]["gcc_runtime"]  = "bad-relative-path";
        EXPECT_EXIT(parse_user_config(config, selected), testing::ExitedWithCode(EXIT_FAILURE),
                    "GCC runtime must be");
    }

    TEST_F(TemporaryUserConfigParserDatabase, IncrementalBuildRetainsRecordedRuntime) {
        write_package("probe", R"(
recipe:
  name: probe
  type: package
  build:
    postprocessing: echo probe
)");
        auto selected             = settings();
        selected.finalize_runtime = true;
        selected.install_prefix   = path_ / "consumer";
        std::filesystem::create_directories(selected.install_prefix);
        write_file(selected.install_prefix / ".kez-runtime-identity",
                   "cxx_runtime=/opt/compilers/gcc-16.2.0/gcc\n");
        const auto plan = parse_user_config(gen_user_config({"probe"}, false, "system"), selected);
        ASSERT_EQ(plan.size(), 1U);
        std::string commands;
        for (const auto& command : plan[0].commands) commands += command + "\n";
        EXPECT_NE(commands.find("--cxx-runtime-root '/opt/compilers/gcc-16.2.0/gcc'"),
                  std::string::npos);
        write_file(selected.install_prefix / ".kez-runtime-identity",
                   "cxx_runtime=/opt/compilers/gcc-16.2.0/gcc\n"
                   "cxx_runtime=/opt/compilers/gcc-14.3.0/gcc\n");
        EXPECT_EXIT(parse_user_config(gen_user_config({"probe"}, false, "system"), selected),
                    testing::ExitedWithCode(EXIT_FAILURE), "Invalid compatibility contract");
    }

    TEST_F(TemporaryUserConfigParserDatabase, ReusedCompilerCombinesTransitiveGccConstraints) {
        write_package("gcc", R"(
recipe:
  name: gcc
  type: compiler
  source:
    type: script
    releases:
      - version: 16.2.0
      - version: 14.3.0
      - version: 12.4.0
  properties:
    runtime_kind: gnu
)");
        write_package("sdk", R"(
recipe:
  name: sdk
  type: vendor
  dependencies: [gcc@>=13.2.0, upper-bound]
)");
        write_package("upper-bound", R"(
recipe:
  name: upper-bound
  type: package
  dependencies: [gcc@<16.0.0]
)");
        write_package("vendor-compiler", R"(
recipe:
  name: vendor-compiler
  type: vendor
  dependencies: [sdk]
  properties:
    parent: sdk
    prefix: ${sdk.prefix}/compiler
    runtime_kind: intel
    c: ${vendor-compiler.prefix}/bin/icx
)");
        write_package("probe", R"(
recipe:
  name: probe
  type: package
  build:
    postprocessing: ${compiler.c} source.c
)");
        auto config                        = gen_user_config({"probe"}, false, "system");
        config["kez"]["probe"]["compiler"] = "vendor-compiler@1.0";
        auto selected                      = settings();
        selected.finalize_runtime          = true;
        selected.compilers_prefix          = path_ / "installed-compilers";
        const auto runtime                 = selected.compilers_prefix / "gcc-14.3.0/gcc";
        for (const auto& version : {"12.4.0", "14.3.0", "16.2.0"}) {
            const auto lib =
                selected.compilers_prefix / (std::string("gcc-") + version) / "gcc/lib64";
            std::filesystem::create_directories(lib);
            write_file(lib / "libstdc++.so.6", "");
            write_file(lib / "libgcc_s.so.1", "");
            write_file(lib.parent_path() / "bin/gcc", "");
            write_file(lib.parent_path().parent_path() / "state.yaml", "state:\n  - gcc\n");
        }
        const auto plan = parse_user_config(config, selected);
        ASSERT_EQ(plan.size(), 1U);
        std::string commands;
        for (const auto& command : plan[0].commands) commands += command + "\n";
        EXPECT_NE(commands.find("--cxx-runtime-root '" + runtime.string() + "'"),
                  std::string::npos);
        std::filesystem::remove_all(runtime);
        EXPECT_EXIT(parse_user_config(config, selected), testing::ExitedWithCode(EXIT_FAILURE),
                    "Required GNU runtime for compiler is missing");
    }

    TEST_F(TemporaryUserConfigParserDatabase, ReusedVendorStagesItsSourceDependencyLibraries) {
        write_package("loader", R"(
recipe:
  name: loader
  type: package
  build:
    postprocessing: echo build-loader
  properties:
    lib: ${loader.prefix}/lib
)");
        write_package("sdk", R"(
recipe:
  name: sdk
  type: vendor
  dependencies: [loader]
  source:
    type: tarball
    releases:
      - version: '1.0'
        url: https://example.invalid/sdk.tar.gz
  build:
    postprocessing: echo install-sdk
  properties:
    runtime_libraries: ${loader.lib}/libloader.so.1
)");
        auto selected             = settings();
        selected.finalize_runtime = true;
        selected.vendors_prefix   = path_ / "vendors";
        std::filesystem::create_directories(selected.vendors_prefix / "sdk-1.0");
        auto config                 = gen_user_config({"sdk"}, false, "system");
        config["recipe"]["targets"] = YAML::Node(YAML::NodeType::Sequence);
        const auto plan             = parse_user_config(config, selected);
        ASSERT_EQ(plan.size(), 2U);
        EXPECT_EQ(plan.back().dependencies, std::vector<std::string> {"loader"});
        ASSERT_EQ(plan.back().commands.size(), 1U);
        EXPECT_NE(
            plan.back().commands[0].find("--vendor-library '/opt/env/loader/lib/libloader.so.1'"),
            std::string::npos);
        EXPECT_EQ(plan.back().commands[0].find("install-sdk"), std::string::npos);
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           BuildFingerprintsTrackInputsAndDependenciesButNotCachePresence) {
        write_package("root", R"(
recipe:
  name: root
  type: package
  dependencies: [library]
  build:
    preprocessing: echo root
)");
        write_package("library", R"(
recipe:
  name: library
  type: package
  source:
    type: tarball
    releases:
      - version: '2.0'
        url: https://example.invalid/library-2.tar.gz
      - version: '1.0'
        url: https://example.invalid/library-1.tar.gz
  build:
    configurations:
      command: configure
      options:
        - name: feature
          user_configurable: true
          enabled_value: {default: enabled}
)");
        auto config           = gen_user_config({"root"}, false, "system");
        auto selected         = settings();
        selected.cache_prefix = path_ / "cache";
        const auto original   = parse_user_config(config, selected);
        ASSERT_EQ(original.size(), 2U);
        write_file(stored_source(original[0]), "cached archive");
        const auto cached = parse_user_config(config, selected);
        EXPECT_EQ(original[0].fingerprint, cached[0].fingerprint);
        EXPECT_EQ(original[1].fingerprint, cached[1].fingerprint);
        config["kez"]["library"]["version"] = "1.0";
        const auto changed                  = parse_user_config(config, selected);
        EXPECT_NE(original[0].fingerprint, changed[0].fingerprint);
        EXPECT_NE(original[1].fingerprint, changed[1].fingerprint);
        config["kez"]["library"]["version"]                                          = "2.0";
        config["kez"]["library"]["build"]["configurations"]["options"][0]["enabled"] = false;
        const auto options = parse_user_config(config, selected);
        EXPECT_NE(original[0].fingerprint, options[0].fingerprint);
        EXPECT_NE(original[1].fingerprint, options[1].fingerprint);
        selected.architecture = "arm64";
        EXPECT_NE(options[0].fingerprint, parse_user_config(config, selected)[0].fingerprint);
    }

    TEST_F(TemporaryUserConfigParserDatabase,
           ProvenanceKeepsBuildCommandsIdenticalToSourceCommands) {
        write_package("demo", R"(
recipe:
  name: demo
  type: package
  source:
    type: tarball
    releases:
      - version: '1.0'
        url: https://example.invalid/demo.tar.gz
  build:
    preprocessing: cd source
)");
        const auto config     = gen_user_config({"demo"}, false, "system");
        auto selected         = settings();
        selected.cache_prefix = path_ / "cache";
        const auto original   = parse_user_config(config, selected);
        ASSERT_EQ(original.size(), 1U);
        EXPECT_EQ(std::count(original[0].commands.begin(), original[0].commands.end(), "cd source"),
                  2);
        const auto inputs = original[0].build_inputs["commands"].as<std::vector<std::string>>();
        EXPECT_EQ(std::count(inputs.begin(), inputs.end(), "cd source"), 1);
        for (const auto& command : inputs) EXPECT_EQ(command.find("wget "), std::string::npos);
        write_file(stored_source(original[0]), "cached archive");
        const auto cached = parse_user_config(config, selected);
        EXPECT_EQ(original[0].fingerprint, cached[0].fingerprint);
        EXPECT_EQ(YAML::Dump(original[0].build_inputs), YAML::Dump(cached[0].build_inputs));
    }

    TEST_F(TemporaryUserConfigParserDatabase, ProvenanceUsesTheSameRecipeSnapshotAsCommands) {
        write_package("demo", R"(
recipe:
  name: demo
  type: package
  build:
    preprocessing: echo original
)");
        const auto config   = gen_user_config({"demo"}, false, "system");
        const auto original = parse_user_config(config, settings());
        ASSERT_EQ(original.size(), 1U);
        // Editing a file cannot change the recipe underlying an already-cached
        // typed configuration. Its provenance must use that same snapshot.
        write_package("demo", R"(
recipe:
  name: demo
  type: package
  build:
    preprocessing: echo changed
)");
        const auto cached = parse_user_config(config, settings());
        EXPECT_EQ(cached[0].fingerprint, original[0].fingerprint);
        EXPECT_EQ(cached[0].commands, original[0].commands);
        EXPECT_EQ(cached[0].build_inputs["recipe"]["recipe"]["build"]["preprocessing"].Scalar(),
                  "echo original");
        YAML::Node mutable_inputs                                    = cached[0].build_inputs;
        mutable_inputs["recipe"]["recipe"]["build"]["preprocessing"] = "tampered";
        EXPECT_EQ(parse_user_config(config, settings())[0].fingerprint, original[0].fingerprint);
        std::filesystem::remove(path_ / "database/demo/latest.yaml");
        EXPECT_EQ(parse_user_config(config, settings())[0].fingerprint, original[0].fingerprint);
        write_package("demo",
                      "recipe: {name: demo, type: package, build: {preprocessing: echo changed}}");
        clear_db_cache();
        const auto changed = parse_user_config(config, settings());
        EXPECT_NE(changed[0].fingerprint, original[0].fingerprint);
        EXPECT_NE(changed[0].commands, original[0].commands);
        EXPECT_EQ(changed[0].build_inputs["recipe"]["recipe"]["build"]["preprocessing"].Scalar(),
                  "echo changed");
    }

    TEST_F(TemporaryUserConfigParserDatabase, RejectsEditedDependencyVersionsAndMissingEdges) {
        write_package("root", R"(
recipe:
  name: root
  type: package
  dependencies: [library@>=2.0]
  build:
    preprocessing: echo root
)");
        write_package("library", R"(
recipe:
  name: library
  type: package
  source:
    type: script
    releases: [{version: '2.0'}, {version: '1.0'}]
  build:
    preprocessing: echo library
)");
        const auto base = gen_user_config({"root"}, false, "system");
        EXPECT_EQ(parse_user_config(base, settings()).size(), 2U);
        auto incompatible                         = YAML::Clone(base);
        incompatible["kez"]["library"]["version"] = "1.0";
        EXPECT_EXIT(parse_user_config(incompatible, settings()),
                    testing::ExitedWithCode(EXIT_FAILURE), "does not satisfy >=2.0");
        auto missing = YAML::Clone(base);
        missing["kez"].remove("library");
        missing["recipe"]["dependencies"] = std::vector<std::string> {"root"};
        EXPECT_EXIT(parse_user_config(missing, settings()), testing::ExitedWithCode(EXIT_FAILURE),
                    "missing required dependency 'library'");
    }

    TEST_F(TemporaryUserConfigParserDatabase, RejectsCyclicOptionAndEnvironmentTemplates) {
        write_package("root", R"(
recipe:
  name: root
  type: package
  build:
    configurations:
      command: echo root
      environment:
        - name: A
          user_configurable: true
          default: initial
        - name: B
          user_configurable: true
          default: initial
      options:
        - name: feature
          user_configurable: true
          enabled_value:
            default: resolved
)");
        const auto base = gen_user_config({"root"}, false, "system");
        for (const std::string reference :
             {"${root.env.A}", "${root.env.B}", "${root.config.feature}"}) {
            auto config                       = YAML::Clone(base);
            auto values                       = config["kez"]["root"]["build"]["configurations"];
            values["environment"][0]["value"] = reference;
            values["environment"][1]["value"] = "${root.env.A}";
            values["options"][0]["enabled_value"] = "${root.env.A}";
            EXPECT_EXIT(parse_user_config(config, settings()),
                        testing::ExitedWithCode(EXIT_FAILURE), "cyclic template reference");
        }
        auto self_option = YAML::Clone(base);
        self_option["kez"]["root"]["build"]["configurations"]["options"][0]["enabled_value"] =
            "${root.config.feature}";
        EXPECT_EXIT(parse_user_config(self_option, settings()),
                    testing::ExitedWithCode(EXIT_FAILURE), "cyclic template reference");

        auto chain                        = YAML::Clone(base);
        auto values                       = chain["kez"]["root"]["build"]["configurations"];
        values["environment"][0]["value"] = "${root.env.B}";
        values["environment"][1]["value"] = "${root.config.feature}";
        const auto plan                   = parse_user_config(chain, settings());
        ASSERT_EQ(plan.size(), 1U);
        EXPECT_TRUE(
            std::any_of(plan[0].commands.begin(), plan[0].commands.end(), [](const auto& command) {
                return command.find("export A=\"resolved\"") != std::string::npos;
            }));
    }

    TEST_F(TemporaryUserConfigParserDatabase, RejectsMissingMinorVersionComponent) {
        write_package("mypkg", R"(
recipe:
  name: mypkg
  type: package
  source:
    type: tarball
    releases:
      - version: latest
        url: https://example.invalid/mypkg.tar.gz
  build:
    postprocessing: echo ${mypkg.version.minor}
)");
        const auto config = gen_user_config({"mypkg"}, false, "system");
        EXPECT_EXIT(parse_user_config(config, settings()), testing::ExitedWithCode(EXIT_FAILURE),
                    "has no minor version component");
    }

    TEST_F(TemporaryUserConfigParserDatabase, ResolvesVersionMajorWithSingleComponentVersion) {
        write_package("mypkg", R"(
recipe:
  name: mypkg
  type: package
  source:
    type: tarball
    releases:
      - version: latest
        url: https://example.invalid/mypkg.tar.gz
  build:
    configurations:
      command: echo ${mypkg.version.major}
)");
        const YAML::Node user_config = YAML::Load(R"(
kez:
  mypkg:
    version: latest
    compiler: system
    build: {}
recipe:
  abstract_packages: {}
  dependencies: [mypkg]
  targets: [mypkg]
)");

        const BashCommandPlan plan = parse_user_config(user_config, settings());

        ASSERT_EQ(plan.size(), 1U);
        EXPECT_NE(std::find(plan[0].commands.begin(), plan[0].commands.end(), "echo latest"),
                  plan[0].commands.end());
    }

    TEST_F(TemporaryUserConfigParserDatabase, RequiredBuildCompilerOverridesTheDefaultSuite) {
        write_package("vendor-compiler", R"(
recipe:
  name: vendor-compiler
  type: compiler
  source:
    type: script
    releases: [{version: '2.0'}]
  properties:
    c: /opt/vendor/bin/cc
    cxx: /opt/vendor/bin/c++
    fort: /opt/vendor/bin/fc
)");
        write_package("application", R"(
recipe:
  name: application
  dependencies: [vendor-compiler]
  type: package
  properties:
    build_compiler: vendor-compiler
  build:
    postprocessing: echo ${compiler.name} ${compiler.cxx}
)");
        auto config = gen_user_config({"application"}, false, "system");
        EXPECT_EQ(config["kez"]["application"]["compiler"].as<std::string>(),
                  "vendor-compiler@2.0");
        const auto plan = parse_user_config(config, settings());
        ASSERT_EQ(plan.size(), 1U);
        EXPECT_EQ(plan[0].commands[0], "echo vendor-compiler /opt/vendor/bin/c++");
        config["kez"]["application"]["compiler"] = "system";
        EXPECT_EXIT(parse_user_config(config, settings()), testing::ExitedWithCode(EXIT_FAILURE),
                    "requires build compiler 'vendor-compiler'");
    }

    TEST_F(TemporaryUserConfigParserDatabase, ChecksFortranModulesWithTheConfiguredMpiDriver) {
        write_package("provider", R"(
recipe:
  name: provider
  type: package
  build:
    postprocessing: echo provider
  properties:
    include: /opt/module files
)");
        write_package("application", R"(
recipe:
  name: application
  dependencies: [provider]
  type: package
  properties:
    fortran_modules:
      default: ${provider.include}/provider.mod
      conditions:
        - condition: ${application.config.fortran-compiler} false
          value: ''
  build:
    configurations:
      options:
        - name: fortran-compiler
          enabled_format: ''
          user_configurable: true
          enabled_value:
            default: /opt/mpi/bin/mpifort
      command: echo build
)");
        auto config       = gen_user_config({"application"}, false, "system");
        auto plan         = parse_user_config(config, settings());
        const auto target = std::find_if(plan.begin(), plan.end(),
                                         [](const auto& p) { return p.package == "application"; });
        ASSERT_NE(target, plan.end());
        ASSERT_GE(target->commands.size(), 2U);
        EXPECT_NE(target->commands[0].find("check-fortran '/opt/mpi/bin/mpifort'"),
                  std::string::npos);
        EXPECT_NE(target->commands[0].find("--module '/opt/module files/provider.mod'"),
                  std::string::npos);
        EXPECT_EQ(target->commands[1], "echo build");
        EXPECT_EQ(target->dependencies, std::vector<std::string> {"provider"});
        config["kez"]["application"]["build"]["configurations"]["options"][0]["enabled"] = false;
        plan = parse_user_config(config, settings());
        EXPECT_TRUE(std::none_of(plan.front().commands.begin(), plan.front().commands.end(),
                                 [](const auto& c) { return c.find("check-fortran") != c.npos; }));
        write_package("no-driver", R"(
recipe:
  name: no-driver
  type: package
  properties:
    fortran_modules: /opt/dependency/provider.mod
  build:
    configurations:
      command: echo build
)");
        const auto invalid = gen_user_config({"no-driver"}, false, "system");
        EXPECT_EXIT(parse_user_config(invalid, settings()), testing::ExitedWithCode(EXIT_FAILURE),
                    "fortran_modules requires a nonempty fortran-compiler");
    }

    TEST_F(TemporaryUserConfigParserDatabase, WrfSelectsItsStanzaFromMetadataWithOriginalDrivers) {
        write_repository_package("wrf");
        for (const auto name : {"netcdf", "hdf5", "pnetcdf", "mpi", "zlib"}) {
            write_package(name, "recipe:\n  name: " + std::string(name) + R"(
  type: package
  source:
    type: script
    releases: [{version: '1.0'}]
  properties:
    lib: /opt/dependency/lib
    include: /opt/dependency/include
    libs: -ldependency
    fort: /opt/mpi/bin/mpifort
    c: /opt/mpi/bin/mpicc
)");
        }
        const std::vector<std::pair<std::string, int>> suites = {{"gcc", 35},
                                                                 {"intel-oneapi-compilers", 79},
                                                                 {"aocc", 75},
                                                                 {"llvm", 75},
                                                                 {"nvhpc-compilers", 4}};
        for (const auto& [compiler, selection] : suites) {
            write_package(compiler, "recipe:\n  name: " + compiler + R"(
  type: compiler
  properties:
    runtime_kind: gnu
    fort: /opt/compiler/bin/real-fortran
    c: /opt/compiler/bin/real-c
    lib: /opt/compiler/lib
)");
            clear_db_cache();
            const auto config        = gen_user_config({"wrf"}, false, compiler + "@1.0");
            auto options             = settings();
            options.finalize_runtime = true;
            const auto plan          = parse_user_config(config, options);
            const auto wrf = std::find_if(plan.begin(), plan.end(),
                                          [](const auto& p) { return p.package == "wrf"; });
            ASSERT_NE(wrf, plan.end());
            const auto command = std::find_if(
                wrf->commands.begin(), wrf->commands.end(),
                [](const auto& c) { return c.find("# Compiler-appropriate") != c.npos; });
            ASSERT_NE(command, wrf->commands.end());
            const auto end    = command->find("# Compiler-appropriate");
            const auto script = path_ / "wrf-selection.sh";
            write_file(script, command->substr(0, end) +
                                   "test \"$selection\" = " + std::to_string(selection));
            const auto result = run_process({"/bin/bash", script.string()});
            EXPECT_EQ(result.status, 0) << compiler << ": " << result.output;
            EXPECT_NE(command->find("/opt/compiler/bin/real-fortran"), std::string::npos);
        }
    }

}  // namespace
