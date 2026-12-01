#include <fstream>
#include <utils/bash_utils.hpp>

#include "runtime_fixture.hpp"

namespace runtime_tests {
    using Image = RuntimeFixture;

    TEST_F(Image, RelocatesLongerPrefixesAndPreservesTextModesAndHardlinks) {
        const auto reserved = prefix.string() + std::string(160, '/');
        compile("#include <stdio.h>\n#include <string.h>\n#include <stdlib.h>\n"
                "static const char prefix[] = \"" +
                    reserved +
                    "\";\n"
                    "int main(void) { char resolved[4096]; if (strlen(prefix)!=sizeof(prefix)-1 || "
                    "!realpath(prefix,resolved)) return 1; puts(resolved); }\n",
                prefix / "bin/probe", {"-fno-builtin-strlen"});
        ASSERT_EQ(chmod((prefix / "bin/probe").c_str(), 0555), 0);
        fs::create_hard_link(prefix / "bin/probe", prefix / "bin/probe-alias");
        put(prefix / "compiler.conf",
            "prefix=" + reserved + "\nheaders=" + (prefix / "include").string() + '\n');
        fs::create_symlink(prefix / "bin/probe", prefix / "alias");
        prepare(reserved);
        EXPECT_EQ(execute(prefix / "bin/probe").output, prefix.string() + '\n');
        EXPECT_FALSE(fs::read_symlink(prefix / "alias").is_absolute());
        const auto id = metadata("compatibility")["image_id"].Scalar();
        for (const auto name : {"a-different-user-with-a-longer-prefix/system", "second-system"}) {
            const auto next = directory / name;
            fs::create_directories(next.parent_path());
            const auto old = prefix;
            fs::rename(prefix, next);
            prefix = next;
            EXPECT_FALSE(fs::exists(old));
            relocate_system_image(prefix);
            const auto result = execute(prefix / "bin/probe");
            EXPECT_EQ(result.status, 0) << result.output;
            EXPECT_EQ(result.output, prefix.string() + '\n');
            EXPECT_EQ(
                read_file(prefix / "compiler.conf"),
                "prefix=" + prefix.string() + "\nheaders=" + (prefix / "include").string() + '\n');
            EXPECT_TRUE(fs::equivalent(prefix / "bin/probe", prefix / "bin/probe-alias"));
            EXPECT_EQ(fs::status(prefix / "bin/probe").permissions() & fs::perms::all,
                      fs::perms::owner_read | fs::perms::owner_exec | fs::perms::group_read |
                          fs::perms::group_exec | fs::perms::others_read | fs::perms::others_exec);
            EXPECT_EQ(metadata("compatibility")["image_id"].Scalar(), id);
            relocate_system_image(prefix);
        }
    }

    TEST_F(Image, StartsRelocationWithoutPythonOrAnyImageInterpreter) {
        compile("int main(void) { return 0; }\n", prefix / "bin/probe");
        // None of these programs is needed to relocate; PATH is reset by relocate.sh.
        for (const auto name : {"python3", "uname", "dirname"})
            put(prefix / "bin" / name, "#!/missing-interpreter\n", 0755);
        put(prefix / "share/kez/system_image.py", "obsolete\n");
        put(prefix / "share/kez/elf_runtime.py", "obsolete\n");
        prepare();
        EXPECT_FALSE(fs::exists(prefix / "share/kez/system_image.py"));
        EXPECT_FALSE(fs::exists(prefix / "share/kez/elf_runtime.py"));
        EXPECT_TRUE(read_runtime_elf(prefix / "bin/kez_runtime").interpreter.empty());
        const auto next = directory / "inflated-system";
        fs::rename(prefix, next);
        prefix = next;
        const auto result =
            run_process({"/usr/bin/env", "PATH=" + (prefix / "bin").string() + ":/usr/bin:/bin",
                         "PYTHONHOME=/nonexistent", "/bin/sh", (prefix / "relocate.sh").string()});
        EXPECT_EQ(result.status, 0) << result.output;
        EXPECT_EQ(execute(prefix / "bin/probe").status, 0);
    }

    TEST_F(Image, RelocatesElfMembersOfStaticArchivesWithoutChangingMemberSizes) {
        const auto reserved = prefix.string() + std::string(160, '/');
        const auto object   = directory / "member.o";
        compile("const char *image_prefix(void) { return \"" + reserved + "\"; }\n", object,
                {"-c"});
        ASSERT_EQ(run_process({(system / "bin/ar").string(), "rcs",
                               (prefix / "lib/libprefix.a").string(), object.string()})
                      .status,
                  0);
        const auto size = fs::file_size(prefix / "lib/libprefix.a");
        prepare(reserved);
        const auto next = directory / "moved-system";
        fs::rename(prefix, next);
        prefix = next;
        relocate_system_image(prefix);
        EXPECT_EQ(fs::file_size(prefix / "lib/libprefix.a"), size);
        compile("#include <stdio.h>\nextern const char *image_prefix(void);\n"
                "int main(void) { puts(image_prefix()); }\n",
                prefix / "bin/probe", {(prefix / "lib/libprefix.a").string()});
        auto result = execute(prefix / "bin/probe");
        EXPECT_EQ(result.status, 0) << result.output;
        if (!result.output.empty()) result.output.pop_back();
        EXPECT_EQ(fs::canonical(result.output), prefix);
    }

    TEST_F(Image, LeavesOpaqueBinaryAssetsUnchanged) {
        const std::string contents =
            std::string("\0", 1) + prefix.string() + std::string("\0\377\020", 3);
        put(prefix / "opaque.dat", contents);
        prepare(prefix.string());
        EXPECT_EQ(read_file(prefix / "opaque.dat"), contents);
    }

    TEST_F(Image, RetainsIdentitiesWithoutBuildIdsOnRepeatedPreparation) {
        const auto reserved = (directory / "build-system").string() + std::string(160, '/');
        compile("const char *runtime_prefix(void) { return \"" + reserved + "\"; }\n",
                prefix / "lib64/libgcc_s.so.1",
                {"-shared", "-fPIC", "-Wl,--build-id=none", "-Wl,-soname,libgcc_s.so.1"});
        EXPECT_TRUE(read_runtime_elf(prefix / "lib64/libgcc_s.so.1").build_id.empty());
        prepare(reserved);
        const auto contract = metadata("compatibility");
        EXPECT_EQ(contract["runtime_checksums"]["lib64/libgcc_s.so.1"].Scalar(),
                  image_file_sha256(prefix, prefix / "lib64/libgcc_s.so.1"));
        prepare(reserved);
        EXPECT_EQ(metadata("compatibility")["image_id"].Scalar(), contract["image_id"].Scalar());
    }

    TEST_F(Image, RejectsIncompatibleContractsAndDamagedSlotsBeforeChanges) {
        const auto reserved = prefix.string() + std::string(160, '/');
        compile("const char prefix[] = \"" + reserved +
                    "\"; int main(void) { return prefix[0]!='/'; }\n",
                prefix / "bin/probe");
        prepare(reserved);
        const auto before = read_file(prefix / "bin/probe");
        auto contract     = read_file(prefix / "share/kez/compatibility.conf");
        auto bad          = contract;
        const auto start  = bad.find("minimum_kernel=");
        bad.replace(start, bad.find('\n', start) - start, "minimum_kernel=9999.0");
        put(prefix / "share/kez/compatibility.conf", bad);
        EXPECT_EXIT(relocate_system_image(prefix), testing::ExitedWithCode(EXIT_FAILURE),
                    "requires Linux");
        EXPECT_EQ(read_file(prefix / "bin/probe"), before);
        put(prefix / "share/kez/compatibility.conf", contract);
        auto entries = metadata();
        ASSERT_GT(entries["binary"]["bin/probe"].size(), 0U);
        entries["binary"]["bin/probe"][0]["template"] = "unmatched string";
        put(prefix / "share/kez/relocation.json", YAML::Dump(entries));
        EXPECT_EXIT(relocate_system_image(prefix), testing::ExitedWithCode(EXIT_FAILURE),
                    "Relocation record does not match");
        EXPECT_EQ(read_file(prefix / "bin/probe"), before);
    }

    TEST_F(Image, RejectsInvalidPreparationOptionsAndOversizedDestinations) {
        EXPECT_EXIT(prepare_system_image(prefix, "", helper), testing::ExitedWithCode(EXIT_FAILURE),
                    "build prefix");
        EXPECT_EXIT(prepare_system_image(prefix, "short", helper),
                    testing::ExitedWithCode(EXIT_FAILURE), "exceeds");
        EXPECT_EXIT(prepare_system_image(prefix, prefix.string(), helper, "invalid"),
                    testing::ExitedWithCode(EXIT_FAILURE), "Minimum kernel");
        EXPECT_EXIT(prepare_system_image(prefix, prefix.string(), helper, "4.18", "invalid"),
                    testing::ExitedWithCode(EXIT_FAILURE), "CPU baseline");
        prepare(prefix.string());
        const auto next = directory / "a-much-longer-than-reserved-system-prefix";
        fs::rename(prefix, next);
        prefix = next;
        EXPECT_EXIT(relocate_system_image(prefix), testing::ExitedWithCode(EXIT_FAILURE),
                    "exceeds");
    }

    TEST_F(Image, PrivateLddUsesNativeLoaderAfterRelocationAndRepeatedNormalization) {
        compile("int main(void) { return 0; }\n", prefix / "bin/probe");
        auto script      = read_file("/usr/bin/ldd");
        const auto start = script.find("RTLDLIST=");
        ASSERT_NE(start, std::string::npos);
        script.replace(start, script.find('\n', start) - start, "RTLDLIST=\"/missing-loader\"");
        put(prefix / "bin/ldd", script, 0555);
        fs::create_hard_link(prefix / "bin/ldd", prefix / "bin/ldd-alias");
        EXPECT_NE(execute(prefix / "bin/ldd", {(prefix / "bin/probe").string()}).status, 0);
        prepare();
        for (const auto name : {"system", "relocated-system"}) {
            const auto next = directory / name;
            if (next != prefix) {
                fs::rename(prefix, next);
                prefix = next;
                relocate_system_image(prefix);
            }
            const auto result = execute(prefix / "bin/ldd", {(prefix / "bin/probe").string()});
            EXPECT_EQ(result.status, 0) << result.output;
            EXPECT_NE(result.output.find("libc.so.6 =>"), std::string::npos);
            EXPECT_EQ(result.output.find("not found"), std::string::npos);
            EXPECT_TRUE(fs::equivalent(prefix / "bin/ldd", prefix / "bin/ldd-alias"));
        }
        const auto contents = read_file(prefix / "bin/ldd");
        normalize_runtime(options());
        EXPECT_EQ(read_file(prefix / "bin/ldd"), contents);
    }
}  // namespace runtime_tests
