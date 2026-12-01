#pragma once

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yaml-cpp/yaml.h>

#include <cstdlib>
#include <filesystem>
#include <image/system.hpp>
#include <runtime/elf_runtime.hpp>
#include <string>
#include <utils/file_utils.hpp>
#include <utils/process.hpp>
#include <vector>

namespace runtime_tests {
    namespace fs = std::filesystem;

    /** @brief Minimal private system with real loaders/tools and isolated source builds. */
    struct RuntimeFixture : testing::Test {
        fs::path directory, prefix, system, helper;
        unsigned int source_index = 0;

        void SetUp() override {
            system    = std::getenv("KEZ_SYSTEM");
            helper    = fs::path(KEZ_SOURCE_DIR) / "bin/kez_runtime";
            directory = fs::temp_directory_path() /
                        ("kez-image-gtest-" + std::to_string(getpid()) + "-" +
                         testing::UnitTest::GetInstance()->current_test_info()->name());
            fs::remove_all(directory);
            prefix = directory / "system";
            for (const auto name : {"bin", "lib", "sbin"}) fs::create_directories(prefix / name);
            for (const auto& name :
                 {std::string("libc.so.6"), std::string("libm.so.6"), std::string("libcrypto.so.3"),
                  runtime_loader(system).filename().string()})
                fs::copy_file(system / "lib" / name, prefix / "lib" / name);
            for (const auto name : {"patchelf", "sha256sum"})
                fs::copy_file(system / "bin" / name, prefix / "bin" / name);
            put(prefix / "sbin/ldconfig", "#!/bin/sh\nexit 0\n", 0755);
        }

        void TearDown() override { fs::remove_all(directory); }

        void put(const fs::path& path, const std::string& contents, mode_t mode = 0644) {
            write_file(path, contents);
            ASSERT_EQ(chmod(path.c_str(), mode), 0);
        }

        void compile(const std::string& contents, const fs::path& output,
                     const std::vector<std::string>& extra = {}) {
            const auto source = directory / ("source-" + std::to_string(source_index++) + ".c");
            put(source, contents);
            fs::create_directories(output.parent_path());
            std::vector<std::string> args = {
                (system / "bin/gcc").string(),
                source.string(),
                "-o",
                output.string(),
                "-Wl,--dynamic-linker," + runtime_loader(prefix).string(),
                "-Wl,-rpath," + (prefix / "lib").string()};
            args.insert(args.end(), extra.begin(), extra.end());
            const auto result = run_process(args);
            ASSERT_EQ(result.status, 0) << result.output;
        }

        RuntimeOptions options(const fs::path& owned = {}) const {
            RuntimeOptions value;
            value.prefix        = owned.empty() ? prefix : owned;
            value.system        = prefix;
            value.allowed_roots = {prefix, value.prefix};
            value.external_libraries.clear();
            return value;
        }

        void prepare(const std::string& build = "") {
            prepare_system_image(
                prefix, build.empty() ? prefix.string() + std::string(160, '/') : build, helper);
        }

        ProcessResult execute(const fs::path& executable, std::vector<std::string> args = {}) {
            args.insert(args.begin(), executable.string());
            return run_process(args);
        }

        YAML::Node metadata(const std::string& name = "relocation") const {
            return YAML::LoadFile((prefix / "share/kez" / (name + ".json")).string());
        }
    };
}  // namespace runtime_tests
