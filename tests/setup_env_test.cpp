/** @file setup_env_test.cpp
 * @brief Integration tests for sourcing setup without changing caller shell options.
 */
#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <string>
#include <utils/file_utils.hpp>
#include <utils/process.hpp>
#include <vector>

namespace {
    class SetupEnvironment : public testing::Test {
       protected:
        void SetUp() override {
            root_ = std::filesystem::temp_directory_path() /
                    ("kez-setup-test-" + std::to_string(getpid()) + "-" +
                     testing::UnitTest::GetInstance()->current_test_info()->name());
            std::filesystem::remove_all(root_);
            for (const std::string file :
                 {"setup-env.sh", "main.sh", "completion.bash", "scripts/colored_io.sh",
                  "scripts/external_compilers.sh", "configs/config.yaml", "manifest.yaml"})
                write_file(root_ / "home" / file,
                           read_file((std::filesystem::path(KEZ_SOURCE_DIR) / file).string()));
            write_file(root_ / "bin/yq", R"SH(#!/usr/bin/env bash
[[ ${KEZ_SETUP_TEST_FAIL:-} != yq ]] || exit 42
case $2 in
    .paths.environment) printf 'env\n' ;;
    .paths.system) printf 'env/system\n' ;;
    .paths.utilities) printf 'env/utilities\n' ;;
    .paths.modulefiles) printf 'modulefiles\n' ;;
    .settings.n_proc_for_build) printf '8\n' ;;
    .settings.max_n_jobs_for_build) printf '2\n' ;;
    *) exit 43 ;;
esac
)SH");
            std::filesystem::permissions(root_ / "bin/yq", std::filesystem::perms::owner_all);
        }

        void TearDown() override { std::filesystem::remove_all(root_); }

        ProcessResult run(const std::string& commands, const std::string& failure = "") const {
            return run_process(
                {"/usr/bin/env", "BASH_ENV=/dev/null", "KEZ_SETUP_TEST_FAIL=" + failure,
                 "KEZ_WORKDIR=" + (root_ / "work").string(),
                 "PATH=" + (root_ / "bin").string() + ":/usr/bin:/bin", "bash", "--noprofile",
                 "--norc", "-c", commands, "setup-test", (root_ / "home/setup-env.sh").string()});
        }

        std::filesystem::path root_;
    };

    TEST_F(SetupEnvironment, SuccessfulAndRepeatedSetupPreserveEveryCallerOptionCombination) {
        for (int combination = 0; combination < 16; ++combination) {
            SCOPED_TRACE(combination);
            std::string options;
            for (int bit = 0; bit < 4; ++bit)
                options += "set " + std::string(combination & (1 << bit) ? "-" : "+") +
                           std::vector<std::string> {"e", "u", "E", "o pipefail"}[bit] + "\n";
            const auto result = run(options + R"SH(
SCRIPT_DIR=preserved
before_flags=$-
before_options=$(set +o)
source "$1"
[[ $- == "$before_flags" && $(set +o) == "$before_options" ]] || exit 51
[[ $SCRIPT_DIR == preserved ]] || exit 52
[[ $KEZ_NPROC == 8 && $KEZ_NJOBS == 2 && -f $KEZ_WORKDIR/config.yaml ]] || exit 53
declare -F kez _kez_complete >/dev/null || exit 54
before_path=$PATH
source "$1"
[[ $PATH == "$before_path" && $- == "$before_flags" && $(set +o) == "$before_options" ]] || exit 55
if declare -F _kez_setup_environment >/dev/null; then exit 56; fi
)SH");
            EXPECT_EQ(result.status, 0) << result.output;
        }
    }

    TEST_F(SetupEnvironment, FailuresReturnNonzeroAndPreserveCallerOptions) {
        for (const std::string failure : {"missing-workdir", "yq", "config-copy", "preflight"}) {
            for (const bool strict : {false, true}) {
                SCOPED_TRACE(failure + (strict ? " strict" : " relaxed"));
                std::filesystem::remove_all(root_ / "work");
                std::string prepare;
                if (failure == "missing-workdir") prepare = "unset KEZ_WORKDIR\n";
                if (failure == "config-copy") {
                    std::filesystem::remove(root_ / "home/configs/config.yaml");
                } else if (failure == "preflight") {
                    write_file(root_ / "home/configs/config.yaml", "settings: {}\n");
                    write_file(root_ / "work/env/system/share/kez/compatibility.conf", "test");
                    write_file(root_ / "work/env/system/bin/kez_runtime", "#!/bin/sh\nexit 42\n");
                    std::filesystem::permissions(root_ / "work/env/system/bin/kez_runtime",
                                                 std::filesystem::perms::owner_all);
                }
                const auto result =
                    run(std::string(strict ? "set -Eeuo pipefail\n" : "set +Eeuo pipefail\n") +
                            prepare + R"SH(
before_flags=$-
before_options=$(set +o)
if source "$1"; then exit 61; else status=$?; fi
[[ $status == 1 ]] || exit 62
[[ $- == "$before_flags" && $(set +o) == "$before_options" ]] || exit 63
if declare -F _kez_setup_environment >/dev/null; then exit 64; fi
)SH",
                        failure);
                EXPECT_EQ(result.status, 0) << result.output;
                EXPECT_NE(result.output.find("[E]:"), std::string::npos);
            }
        }
    }
}  // namespace
