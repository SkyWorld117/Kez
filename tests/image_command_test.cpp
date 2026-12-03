#include <map>
#include <utils/bash_utils.hpp>

#include "runtime_fixture.hpp"

namespace runtime_tests {
    struct ImageCommand : RuntimeFixture {
        fs::path home, work, target, image;
        std::map<std::string, std::string> environment;

        void SetUp() override {
            RuntimeFixture::SetUp();
            home   = directory / "checkout";
            work   = directory / "work";
            target = work / "env/system";
            image  = directory / "image with spaces.sh";
            put(home / "manifest.yaml", "paths:\n  system: env/system\n");
            put(home / "Makefile", "all:\n\t@true\n");
            fs::create_directories(home / "scripts");
            for (const auto name : {"image_deploy.sh", "colored_io.sh", "external_compilers.sh"})
                fs::create_symlink(fs::path(KEZ_SOURCE_DIR) / "scripts" / name,
                                   home / "scripts" / name);
            put(home / "setup-env.sh", "touch \"$KEZ_HOME/refreshed\"\n");
            put(work / "config.yaml", "settings: {}\n");
            environment = {
                {"KEZ_HOME", home.string()},
                {"KEZ_WORKDIR", work.string()},
                {"KEZ_SYSTEM", target.string()},
                {"KEZ_NPROC", "2"},
                {"PATH", std::string(std::getenv("KEZ_WORKDIR")) + "/bin:/usr/bin:/bin"}};
        }

        ProcessResult child(std::vector<std::string> command) {
            std::vector<std::string> args = {"/usr/bin/env", "-u", "KEZ_HOME",  "-u",
                                             "KEZ_WORKDIR",  "-u", "KEZ_SYSTEM"};
            for (const auto& entry : environment) args.push_back(entry.first + '=' + entry.second);
            args.insert(args.end(), command.begin(), command.end());
            return run_process(args);
        }

        ProcessResult run(std::vector<std::string> args, bool frontend = false) {
            std::vector<std::string> command;
            if (frontend)
                command = {"/bin/bash", "-c", "source \"$1\"; shift; kez image \"$@\"",
                           "image-test", std::string(KEZ_SOURCE_DIR) + "/main.sh"};
            else if (!args.empty() && args[0] == "deploy") {
                command = {"/bin/bash", std::string(KEZ_SOURCE_DIR) + "/scripts/image_deploy.sh"};
                args.erase(args.begin());
            } else
                command = {std::string(KEZ_SOURCE_DIR) + "/bin/kez", "image"};
            command.insert(command.end(), args.begin(), args.end());
            return child(command);
        }

        void initialize() {
            fs::create_directories(target.parent_path());
            fs::copy(prefix, target, fs::copy_options::recursive);
            put(target / "state.yaml", "state:\n  glibc: 2.44\n  gcc: 11.5\n  binutils: 2.47\n");
            put(target / "share/kez/relocation.json",
                "{\"prefix\": " + shell_double_quote(target.string()) +
                    ", \"image_id\": \"test\"}\n");
#if defined(__x86_64__)
            const std::string machine = "x86_64", baseline = "x86-64";
#else
            const std::string machine = "aarch64", baseline = "armv8-a";
#endif
            put(target / "share/kez/compatibility.conf",
                "format=1\nmachine=" + machine + "\nminimum_kernel=4.18\ncpu_baseline=" + baseline +
                    "\nimage_id=test\n");
            put(target / "share/kez/compatibility.json",
                "{\"image_id\": \"test\", \"packages_sha256\": \"" +
                    image_file_sha256(system, target / "state.yaml") + "\"}\n");
            for (const auto name :
                 {"gcc", "g++", "make", "patchelf", "kez_runtime", "tar", "gzip", "sha256sum"}) {
                const std::string tool = name;
                put(target / "bin" / name,
                    "#!/bin/sh\n" + (tool == "tar" || tool == "gzip" || tool == "sha256sum"
                                         ? "exec /usr/bin/" + tool + " \"$@\"\n"
                                         : "exit 0\n"),
                    0755);
            }
            const auto result = execute(system / "bin/patchelf",
                                        {"--set-interpreter", runtime_loader(target).string(),
                                         (target / "lib/libc.so.6").string()});
            ASSERT_EQ(result.status, 0) << result.output;
        }

        void write_image() {
            put(image, R"SH(#!/bin/sh
mkdir -p "$1/bin"
cat > "$1/bin/make" <<'MAKE'
#!/bin/sh
printf '%s\n' "$@" > "$KEZ_HOME/make-arguments"
MAKE
chmod +x "$1/bin/make"
exit 0
__KEZ_SYSTEM_ARCHIVE__
)SH");
        }
    };

    TEST_F(ImageCommand, RejectsInvalidArgumentsAndMissingEnvironment) {
        for (const std::vector<std::string>& args :
             std::vector<std::vector<std::string>> {{"build"},
                                                    {"build", "--output"},
                                                    {"build", "--bad"},
                                                    {"build", "--output", "one", "--output", "two"},
                                                    {"deploy"},
                                                    {"deploy", "one", "two"},
                                                    {"unknown"}})
            EXPECT_NE(run(args).status, 0);
        environment.erase("KEZ_WORKDIR");
        auto result = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("KEZ_WORKDIR"), std::string::npos);
        environment["KEZ_WORKDIR"] = work.string();
        environment["KEZ_HOME"]    = "";
        result                     = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("KEZ_HOME"), std::string::npos);
    }

    TEST_F(ImageCommand, BuildRequiresCompletedBootstrapAndPrivateCompiler) {
        auto result = run({"build", "--output", image.string()});
        EXPECT_NE(result.output.find("run kez init first"), std::string::npos);
        EXPECT_FALSE(fs::exists(image));
        initialize();
        put(target / "state.yaml", "state:\n  glibc: 2.44\n  gcc: distro\n");
        result = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("without --use-distro-compiler"), std::string::npos);
    }

    TEST_F(ImageCommand, BuildRejectsOutputsInsideSystemAndNonfiles) {
        initialize();
        auto result = run({"build", "--output", (target / "inside.sh").string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("outside the system"), std::string::npos);
        fs::create_directory(image);
        result = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("not a regular file"), std::string::npos);
    }

    TEST_F(ImageCommand, FailedPackPreservesPreviousOutputsAndRemovesTemporaryFiles) {
        initialize();
        put(target / "bin/tar", "#!/bin/sh\nexit 23\n", 0755);
        put(image, "previous image");
        put(image.string() + ".sha256", "previous checksum");
        const auto result = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("archive creation failed"), std::string::npos);
        EXPECT_EQ(read_file(image), "previous image");
        EXPECT_EQ(read_file(image.string() + ".sha256"), "previous checksum");
        for (const auto& entry : fs::directory_iterator(directory))
            EXPECT_EQ(entry.path().filename().string().find(".tmp."), std::string::npos);
    }

    TEST_F(ImageCommand, PacksWithoutPythonAndPreservesArchiveSemantics) {
        initialize();
        fs::create_directories(home / "bin");
        fs::create_symlink(fs::path(KEZ_SOURCE_DIR) / "bin/kez", home / "bin/kez");
        EXPECT_FALSE(fs::exists(target / "bin/python3"));
        for (const auto name : {".seed", ".bootstrap", "nested/logs", "nested/__pycache__"})
            put(target / name / "omit", "scratch");
        put(target / "lib/ld.so.cache", "cache");
        put(target / "lib/.kez-runtime", "temporary");
        put(target / "data", "payload", 0444);
        fs::create_hard_link(target / "data", target / "hardlink");
        fs::create_symlink("data", target / "alias");
        image             = directory / "image 'with spaces' $(touch injected).sh";
        const auto result = run({"build", "--output", image.string()}, true);
        ASSERT_EQ(result.status, 0) << result.output;
        EXPECT_EQ(read_file(image.string() + ".sha256").substr(0, 64),
                  image_file_sha256(system, image));
        EXPECT_FALSE(fs::exists(directory / "injected"));
        const auto content = read_file(image), marker = std::string("\n__KEZ_SYSTEM_ARCHIVE__\n");
        const auto offset = content.find(marker);
        ASSERT_NE(offset, std::string::npos);
        put(directory / "payload.tar.gz", content.substr(offset + marker.size()));
        fs::create_directory(directory / "extracted");
        ASSERT_EQ(run_process({"/usr/bin/tar", "-xzf", (directory / "payload.tar.gz").string(),
                               "-C", (directory / "extracted").string()})
                      .status,
                  0);
        const auto extracted = directory / "extracted";
        EXPECT_TRUE(fs::is_symlink(extracted / "alias"));
        EXPECT_TRUE(fs::equivalent(extracted / "data", extracted / "hardlink"));
        EXPECT_EQ(read_file(extracted / "data"), "payload");
        EXPECT_EQ(fs::status(extracted / "data").permissions() & fs::perms::all,
                  fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
        EXPECT_FALSE(fs::exists(extracted / ".seed"));
        EXPECT_FALSE(fs::exists(extracted / "nested/logs"));
        EXPECT_FALSE(fs::exists(extracted / "lib/ld.so.cache"));
        EXPECT_FALSE(fs::exists(extracted / "lib/.kez-runtime"));
    }

    TEST_F(ImageCommand, BuildRejectsStaleBootstrapMetadataBeforeWriting) {
        initialize();
        put(target / "state.yaml", read_file(target / "state.yaml") + "  extra-package: 1\n");
        const auto result = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("Bootstrap state changed"), std::string::npos);
        EXPECT_FALSE(fs::exists(image));
    }

    TEST_F(ImageCommand, DeployRejectsNonemptyDestinationsAndBadChecksumsBeforeExtraction) {
        write_image();
        put(target / "keep", "keep");
        auto result = run({"deploy", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("must be empty"), std::string::npos);
        EXPECT_EQ(read_file(target / "keep"), "keep");
        fs::remove(target / "keep");
        put(image.string() + ".sha256", std::string(64, '0') + "  ignored-name.sh\n");
        result = run({"deploy", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("checksum mismatch"), std::string::npos);
        EXPECT_FALSE(fs::exists(target / "bin"));
    }

    TEST_F(ImageCommand, FrontendDeployBypassesCliAndRefreshesShell) {
        write_image();
        put(home / "bin/kez", "#!/bin/sh\nexit 99\n", 0755);
        for (bool present : {true, false}) {
            if (!present) {
                fs::remove(home / "bin/kez");
                fs::remove_all(target);
            }
            const auto result = run({"deploy", image.string()}, true);
            EXPECT_EQ(result.status, 0) << result.output;
            EXPECT_TRUE(fs::exists(home / "refreshed"));
            const auto args = read_file(home / "make-arguments");
            EXPECT_NE(args.find("-B\n"), std::string::npos);
            EXPECT_NE(args.find("CXX=" + (target / "bin/g++").string()), std::string::npos);
        }
    }

    TEST_F(ImageCommand, RejectsEscapingSystemPathsAndStaleRuntimeEnvironment) {
        put(home / "manifest.yaml", "paths:\n  system: ../../outside\n");
        auto result = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("inside KEZ_WORKDIR"), std::string::npos);
        put(home / "manifest.yaml", "paths:\n  system: env/system\n");
        environment["KEZ_SYSTEM"] = (work / "wrong").string();
        result                    = run({"build", "--output", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("KEZ_SYSTEM does not match"), std::string::npos);
    }

    TEST_F(ImageCommand, RejectsWrongImageFormatAndInvalidParallelism) {
        put(image, "#!/bin/sh\ntouch \"$KEZ_HOME/should-not-run\"\n");
        auto result = run({"deploy", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("Not a Kez system image"), std::string::npos);
        EXPECT_FALSE(fs::exists(home / "should-not-run"));
        write_image();
        environment["KEZ_NPROC"] = "0";
        result                   = run({"deploy", image.string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("KEZ_NPROC"), std::string::npos);
    }

    TEST_F(ImageCommand, FirstSetupCreatesConfigAndExposesImageCommandWithoutCli) {
        fs::create_directories(home / "configs");
        fs::copy_file(fs::path(KEZ_SOURCE_DIR) / "configs/config.yaml",
                      home / "configs/config.yaml");
        for (const auto name : {"setup-env.sh", "main.sh", "completion.bash", "manifest.yaml"})
            fs::copy_file(fs::path(KEZ_SOURCE_DIR) / name, home / name,
                          fs::copy_options::overwrite_existing);
        fs::remove(work / "config.yaml");
        environment.erase("KEZ_SYSTEM");
        const auto result = child(
            {"/bin/bash", "-c",
             "source \"$KEZ_HOME/setup-env.sh\"; set -e; kez image --help; test \"$KEZ_NPROC\" = "
             "4; bash -c 'test \"$KEZ_SYSTEM\" = \"$KEZ_WORKDIR/env/system\"'"});
        EXPECT_EQ(result.status, 0) << result.output;
        EXPECT_TRUE(fs::exists(work / "config.yaml"));
        EXPECT_NE(result.output.find("kez image deploy FILE"), std::string::npos);
    }
}  // namespace runtime_tests
