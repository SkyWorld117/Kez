#include <sys/wait.h>

#include <algorithm>
#include <future>
#include <utils/bash_utils.hpp>

#include "runtime_fixture.hpp"

namespace runtime_tests {
    using RuntimeIntegration = RuntimeFixture;

    TEST_F(RuntimeIntegration, InstallationRemovesBuildAndCudaStubSearchPaths) {
        fs::create_directories(prefix / "lib/stubs");
        fs::create_directories(prefix / ".tmp/build");
        compile("int main(void) { return 0; }\n", prefix / "bin/probe",
                {"-Wl,-rpath," + (prefix / "lib/stubs").string(),
                 "-Wl,-rpath," + (prefix / ".tmp/build").string()});
        EXPECT_NE(read_runtime_elf(prefix / "bin/probe").rpath.find("stubs"), std::string::npos);
        normalize_runtime(options());
        const auto info = read_runtime_elf(prefix / "bin/probe");
        EXPECT_EQ(info.rpath.find("stubs"), std::string::npos);
        EXPECT_EQ(info.rpath.find(".tmp"), std::string::npos);
        EXPECT_TRUE(audit_runtime(options()).violations.empty());
    }

    TEST_F(RuntimeIntegration, RejectsDistinctOpenMpRuntimesInTransitiveClosures) {
        compile("int gnu_thread(void) { return 1; }\n", prefix / "lib/libgomp.so.1",
                {"-shared", "-fPIC", "-Wl,-soname,libgomp.so.1"});
        compile("int llvm_thread(void) { return 2; }\n", prefix / "lib/libomp.so",
                {"-shared", "-fPIC", "-Wl,-soname,libomp.so"});
        compile("extern int gnu_thread(void), llvm_thread(void); "
                "int mixed(void) { return gnu_thread() + llvm_thread(); }\n",
                prefix / "lib/libmixed.so",
                {"-shared", "-fPIC", "-L" + (prefix / "lib").string(), "-l:libgomp.so.1", "-lomp",
                 "-Wl,-soname,libmixed.so"});
        compile("extern int mixed(void); int main(void) { return mixed(); }\n",
                prefix / "bin/mixed",
                {"-L" + (prefix / "lib").string(), "-lmixed",
                 "-Wl,-rpath-link," + (prefix / "lib").string()});
        auto settings = options();
        normalize_runtime(settings);
        const auto report = audit_runtime(settings);
        EXPECT_TRUE(std::any_of(
            report.violations.begin(), report.violations.end(), [](const auto& message) {
                return message.find("multiple OpenMP runtimes") != std::string::npos;
            }));
        for (const auto name : {"lib/libmixed.so", "lib/libomp.so", "bin/mixed"})
            fs::remove(prefix / name);
        EXPECT_TRUE(audit_runtime(settings).violations.empty());
    }

    TEST_F(RuntimeIntegration, AcceptsOpenMpSonamesThatAliasTheSameRuntime) {
        compile("int thread_count(void) { return 1; }\n", prefix / "lib/libcommon.so",
                {"-shared", "-fPIC"});
        fs::create_symlink("libcommon.so", prefix / "lib/libgomp.so.1");
        fs::create_hard_link(prefix / "lib/libcommon.so", prefix / "lib/libomp.so");
        compile(
            "extern int thread_count(void); int main(void) { return thread_count(); }\n",
            prefix / "bin/aliases",
            {"-L" + (prefix / "lib").string(), "-Wl,--no-as-needed", "-l:libgomp.so.1", "-lomp"});
        auto settings = options();
        normalize_runtime(settings);
        const auto report = audit_runtime(settings);
        EXPECT_TRUE(report.violations.empty())
            << (report.violations.empty() ? "" : report.violations.front());
    }

    TEST_F(RuntimeIntegration, DeclaredExternalClosureDoesNotAllowDirectHostLeaks) {
        const auto external = directory / "host-libraries";
        compile("int helper(void) { return 0; }\n", external / "libhelper.so",
                {"-shared", "-fPIC", "-Wl,-soname,libhelper.so"});
        compile("extern int helper(void); int foreign(void) { return helper(); }\n",
                external / "libforeign.so",
                {"-shared", "-fPIC", "-L" + external.string(), "-lhelper",
                 "-Wl,-rpath," + external.string(), "-Wl,-soname,libforeign.so"});
        compile("extern int foreign(void); int main(void) { return foreign(); }\n",
                prefix / "bin/probe",
                {"-L" + external.string(), "-lforeign", "-Wl,-rpath," + external.string()});
        auto settings                 = options();
        settings.external_directories = {external};
        normalize_runtime(settings);
        EXPECT_FALSE(audit_runtime(settings).violations.empty());
        settings.external_libraries = {"libforeign.so"};
        EXPECT_TRUE(audit_runtime(settings).violations.empty());
        compile("extern int helper(void); int main(void) { return helper(); }\n",
                prefix / "bin/leak",
                {"-L" + external.string(), "-lhelper", "-Wl,-rpath," + external.string()});
        normalize_runtime(settings);
        const auto report = audit_runtime(settings);
        ASSERT_FALSE(report.violations.empty());
        EXPECT_NE(report.violations[0].find("undeclared host dependency libhelper.so"),
                  std::string::npos);
    }

    TEST_F(RuntimeIntegration, RejectsForeignElfSymlinks) {
        fs::copy_file(prefix / "bin/patchelf", directory / "outside-elf");
        fs::create_symlink(directory / "outside-elf", prefix / "bin/foreign");
        const auto report = audit_runtime(options());
        ASSERT_FALSE(report.violations.empty());
        EXPECT_NE(report.violations[0].find("ELF symlink escapes Kez"), std::string::npos);
    }

    TEST_F(RuntimeIntegration, PrivateDependencyDirectoryRepairsMissingRpath) {
        const auto dependency = directory / "dependency/lib";
        compile("int prerequisite(void) { return 0; }\n", dependency / "libprerequisite.so",
                {"-shared", "-fPIC", "-Wl,-soname,libprerequisite.so"});
        compile("extern int prerequisite(void); int main(void) { return prerequisite(); }\n",
                prefix / "bin/probe", {"-L" + dependency.string(), "-lprerequisite"});
        auto settings = options();
        settings.allowed_roots.push_back(dependency.parent_path());
        settings.library_directories.push_back(dependency);
        normalize_runtime(settings);
        EXPECT_TRUE(audit_runtime(settings).violations.empty());
        EXPECT_EQ(execute(prefix / "bin/probe").status, 0);
    }

    TEST_F(RuntimeIntegration, ScriptInterpretersPreserveSplitArguments) {
        compile("#include <stdio.h>\nint main(int argc,char **argv) { "
                "puts(\"private-interpreter\"); for(int i=1;i<argc-1;++i) puts(argv[i]); }\n",
                prefix / "bin/perl");
        fs::copy_file("/usr/bin/env", prefix / "bin/env");
        const auto script = prefix / "bin/script";
        put(script, "#!/usr/bin/env -S perl -w\nignored\n", 0755);
        normalize_runtime(options());
        EXPECT_EQ(read_file(script), "#!" + (prefix / "bin/perl").string() + " -w\nignored\n");
        EXPECT_EQ(execute(script).output, "private-interpreter\n-w\n");
        put(script, "#!/usr/bin/env -S perl -w \"two words\"\nignored\n", 0755);
        normalize_runtime(options());
        EXPECT_EQ(execute(script).output, "private-interpreter\n-w\ntwo words\n");
    }

    TEST_F(RuntimeIntegration, NormalizingARunningExecutablePreservesItsProcess) {
        const auto actor = prefix / "bin/actor";
        compile("#include <unistd.h>\nint main(void) { char c; write(1,\"ready\\n\",6); return "
                "read(0,&c,1)!=1 || write(1,\"alive\\n\",6)!=6; }\n",
                actor);
        int incoming[2], outgoing[2];
        ASSERT_EQ(pipe(incoming), 0);
        ASSERT_EQ(pipe(outgoing), 0);
        const auto child = fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            dup2(incoming[0], STDIN_FILENO);
            dup2(outgoing[1], STDOUT_FILENO);
            close(incoming[0]);
            close(incoming[1]);
            close(outgoing[0]);
            close(outgoing[1]);
            execl(actor.c_str(), actor.c_str(), nullptr);
            _exit(127);
        }
        close(incoming[0]);
        close(outgoing[1]);
        char buffer[6] {};
        EXPECT_EQ(read(outgoing[0], buffer, 6), 6);
        EXPECT_EQ(std::string(buffer, 6), "ready\n");
        normalize_runtime(options());
        EXPECT_EQ(write(incoming[1], "x", 1), 1);
        close(incoming[1]);
        EXPECT_EQ(read(outgoing[0], buffer, 6), 6);
        EXPECT_EQ(std::string(buffer, 6), "alive\n");
        close(outgoing[0]);
        int status = 0;
        ASSERT_EQ(waitpid(child, &status, 0), child);
        EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    TEST_F(RuntimeIntegration, ConcurrentFinalizersPreserveHardlinks) {
        compile("int main(void) { return 0; }\n", prefix / "bin/probe");
        fs::create_hard_link(prefix / "bin/probe", prefix / "bin/probe-alias");
        const std::vector<std::string> args = {helper.string(), "finalize", prefix.string(),
                                               "--system", prefix.string()};
        auto first   = std::async(std::launch::async, [&] { return run_process(args); });
        auto second  = std::async(std::launch::async, [&] { return run_process(args); });
        const auto a = first.get(), b = second.get();
        EXPECT_EQ(a.status, 0) << a.output;
        EXPECT_EQ(b.status, 0) << b.output;
        EXPECT_TRUE(fs::equivalent(prefix / "bin/probe", prefix / "bin/probe-alias"));
        EXPECT_EQ(execute(prefix / "bin/probe").status, 0);
    }

    TEST_F(RuntimeIntegration, VendorPolicyPreservesToolsAndPrivateAssets) {
        const auto vendor = directory / "vendor", public_lib = vendor / "targets/native/lib",
                   private_lib = vendor / "a-tools";
        fs::create_directories(private_lib);
        fs::copy_file("/usr/bin/true", private_lib / "helper");
        compile("#include <stdio.h>\nint public_api(void) { return puts(\"public\"); }\n",
                public_lib / "libpublic.so", {"-shared", "-fPIC", "-Wl,-soname,libpublic.so"});
        fs::create_directory_symlink("targets/native/lib", vendor / "lib64");
        fs::create_hard_link(public_lib / "libpublic.so", private_lib / "public-alias.so");
        compile("int tool_api(void) { return 0; }\n", private_lib / "libtool.so",
                {"-shared", "-fPIC", "-Wl,-soname,libtool.so"});
        put(private_lib / "script", "#!/usr/bin/env bash\nexit 0\n", 0755);
        put(private_lib / "tool.la", "private metadata\n");
        put(public_lib / "public.la", "linker metadata\n");
        std::map<fs::path, std::string> preserved;
        for (const auto name : {"helper", "libtool.so", "script", "tool.la"})
            preserved[private_lib / name] = read_file(private_lib / name);
        const auto result =
            execute(helper, {"finalize", vendor.string(), "--system", prefix.string(), "--vendor",
                             "--drop-libtool-archives"});
        EXPECT_EQ(result.status, 0) << result.output;
        for (const auto& item : preserved) EXPECT_EQ(read_file(item.first), item.second);
        EXPECT_FALSE(fs::exists(public_lib / "public.la"));
        const auto info = read_runtime_elf(public_lib / "libpublic.so");
        EXPECT_FALSE(info.no_default_lib);
        EXPECT_EQ(info.rpath.rfind("$ORIGIN", 0), 0U);
        EXPECT_TRUE(fs::equivalent(public_lib / "libpublic.so", private_lib / "public-alias.so"));
    }

    TEST_F(RuntimeIntegration, VendorExportsCheckTheirOwnedSymlinkTargets) {
        const auto vendor = directory / "vendor", library = vendor / "component/lib/libvendor.so";
        compile("#include <stdio.h>\nint vendor_api(void) { return puts(\"hello\"); }\n", library,
                {"-shared", "-fPIC", "-Wl,-soname,libvendor.so"});
        fs::create_directories(vendor / "lib");
        fs::create_symlink("../component/lib/libvendor.so", vendor / "lib/libvendor.so");
        auto settings   = options(vendor);
        settings.vendor = true;
        normalize_runtime(settings);
        const auto report = audit_runtime(settings);
        EXPECT_TRUE(report.violations.empty());
        EXPECT_EQ(report.checked_files, 1U);
        EXPECT_TRUE(report.preserved_files.empty());
        EXPECT_EQ(read_runtime_elf(library).rpath.rfind("$ORIGIN", 0), 0U);
    }

    TEST_F(RuntimeIntegration, VendorLibraryLoadsInBothHostAndKezProcesses) {
        const auto vendor = directory / "vendor", library = vendor / "lib/libvendor.so";
        compile("#include <math.h>\nint vendor_api(void) { volatile double x=0.5; return "
                "cos(x)>0.0 ? 0 : 1; }\n",
                library, {"-shared", "-fPIC", "-Wl,-soname,libvendor.so", "-lm"});
        ASSERT_EQ(execute(prefix / "bin/patchelf", {"--no-default-lib", library.string()}).status,
                  0);
        auto settings   = options(vendor);
        settings.vendor = true;
        normalize_runtime(settings);
        const auto source = directory / "host.c", host = directory / "host";
        put(source, "#include <dlfcn.h>\n#include <stdio.h>\nint main(int argc,char **argv) { void "
                    "*p=dlopen(argv[1],RTLD_NOW); if(!p){puts(dlerror());return 1;} int "
                    "(*f)(void)=dlsym(p,\"vendor_api\"); return f?f():2; }\n");
        ASSERT_EQ(
            run_process({"/usr/bin/gcc", source.string(), "-ldl", "-o", host.string()}).status, 0);
        auto result = execute(host, {library.string()});
        EXPECT_EQ(result.status, 0) << result.output;
        compile("extern int vendor_api(void); int main(void) { return vendor_api(); }\n",
                prefix / "bin/probe", {"-L" + (vendor / "lib").string(), "-lvendor"});
        settings        = options();
        settings.system = system;
        settings.allowed_roots.push_back(vendor);
        settings.import_roots        = {vendor};
        settings.library_directories = {vendor / "lib"};
        normalize_runtime(settings);
        result = execute(prefix / "bin/probe");
        EXPECT_EQ(result.status, 0) << result.output;
    }

    TEST_F(RuntimeIntegration, VendorImportClosureDoesNotAllowDirectHostDependencies) {
        const auto vendor = directory / "vendor", host = directory / "host";
        compile("int host_api(void) { return 0; }\n", host / "libhost.so",
                {"-shared", "-fPIC", "-Wl,-soname,libhost.so"});
        compile("extern int host_api(void); int vendor_api(void) { return host_api(); }\n",
                vendor / "libvendor.so",
                {"-shared", "-fPIC", "-L" + host.string(), "-lhost", "-Wl,-rpath," + host.string(),
                 "-Wl,-soname,libvendor.so"});
        compile("extern int vendor_api(void); int main(void) { return vendor_api(); }\n",
                prefix / "bin/probe", {"-L" + vendor.string(), "-lvendor"});
        auto settings = options();
        settings.allowed_roots.push_back(vendor);
        settings.external_directories = {host};
        settings.library_directories  = {vendor};
        normalize_runtime(settings);
        EXPECT_FALSE(audit_runtime(settings).violations.empty());
        settings.import_roots = {vendor};
        EXPECT_TRUE(audit_runtime(settings).violations.empty());
        compile("extern int host_api(void); int main(void) { return host_api(); }\n",
                prefix / "bin/leak",
                {"-L" + host.string(), "-lhost", "-Wl,-rpath," + host.string()});
        normalize_runtime(settings);
        EXPECT_FALSE(audit_runtime(settings).violations.empty());
    }

    TEST_F(RuntimeIntegration, VendorLibrarySymbolVersionsAreChecked) {
        const auto vendor = directory / "vendor", library = vendor / "lib/libvendor.so";
        compile("#include <stdio.h>\nint vendor_api(void) { return puts(\"hello\"); }\n", library,
                {"-shared", "-fPIC", "-Wl,-soname,libvendor.so"});
        auto data = read_file(library);
#if defined(__x86_64__)
        const std::string old = "GLIBC_2.2.5", bad = "GLIBC_9.9.9";
#else
        const std::string old = "GLIBC_2.17", bad = "GLIBC_9.99";
#endif
        const auto position = data.find(old);
        ASSERT_NE(position, std::string::npos);
        data.replace(position, old.size(), bad);
        put(library, data, 0755);
        auto settings   = options(vendor);
        settings.vendor = true;
        normalize_runtime(settings);
        EXPECT_FALSE(audit_runtime(settings).violations.empty());
    }

    TEST_F(RuntimeIntegration, VendorExportsRequireCompleteDependencyClosures) {
        const auto vendor = directory / "vendor", library = vendor / "lib/libgpu.so",
                   driver = vendor / "lib/libkez_test_hardware.so";
        compile("int hardware(void) { return 7; }\n", driver,
                {"-shared", "-fPIC", "-Wl,-soname,libkez_test_hardware.so"});
        compile("extern int hardware(void); int gpu(void) { return hardware(); }\n", library,
                {"-shared", "-fPIC", "-L" + driver.parent_path().string(), "-lkez_test_hardware",
                 "-Wl,-rpath," + driver.parent_path().string(), "-Wl,-soname,libgpu.so"});
        compile("extern int gpu(void); int main(void) { return gpu()!=7; }\n", prefix / "bin/probe",
                {"-L" + driver.parent_path().string(), "-lgpu",
                 "-Wl,-rpath," + driver.parent_path().string()});
        fs::rename(driver, directory / "saved-driver");
        const auto args = std::vector<std::string> {"finalize", vendor.string(), "--system",
                                                    prefix.string(), "--vendor"};
        auto result     = execute(helper, args);
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("libkez_test_hardware.so"), std::string::npos);
        auto rejected = args;
        rejected.insert(rejected.end(),
                        {"--optional-dependency", "gpu:libgpu.so:libkez_test_hardware.so"});
        result = execute(helper, rejected);
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("Unknown runtime option"), std::string::npos);
        auto settings = options();
        settings.allowed_roots.push_back(vendor);
        settings.import_roots        = {vendor};
        settings.library_directories = {driver.parent_path()};
        normalize_runtime(settings);
        EXPECT_FALSE(audit_runtime(settings).violations.empty());
        fs::rename(directory / "saved-driver", driver);
        EXPECT_EQ(execute(helper, args).status, 0);
        EXPECT_TRUE(audit_runtime(settings).violations.empty());
    }

    TEST_F(RuntimeIntegration, LoaderCacheUsesSelectedPrefixWithAnUnrelocatedTool) {
        const fs::path ldconfig =
            fs::exists("/usr/sbin/ldconfig") ? "/usr/sbin/ldconfig" : "/sbin/ldconfig";
        if (!fs::exists(ldconfig)) GTEST_SKIP();
        fs::copy_file(ldconfig, prefix / "sbin/ldconfig", fs::copy_options::overwrite_existing);
        configure_runtime_cache(prefix);
        EXPECT_NE(read_file(prefix / "etc/ld.so.cache").find("libc.so.6"), std::string::npos);
    }

    TEST_F(RuntimeIntegration, SelectedGnuRuntimeLoadsBeforePluginsWithTheirOwnRunpath) {
        const auto old = directory / "old/lib64", current = directory / "new/lib64",
                   vendor = directory / "vendor/lib";
        for (const auto& location : {old, current}) {
            compile("int kez_gnu_marker(void) { return " +
                        std::string(location == old ? "1" : "2") + "; }\n",
                    location / "libgcc_s.so.1", {"-shared", "-fPIC", "-Wl,-soname,libgcc_s.so.1"});
            compile("int unused(void) { return 0; }\n", location / "libstdc++.so.6",
                    {"-shared", "-fPIC", "-Wl,-soname,libstdc++.so.6"});
        }
        compile("extern int kez_gnu_marker(void); int plugin(void) { return kez_gnu_marker(); }\n",
                vendor / "libplugin.so",
                {"-shared", "-fPIC", "-L" + old.string(), "-l:libgcc_s.so.1",
                 "-Wl,--enable-new-dtags,-rpath," + old.string()});
        ASSERT_EQ(execute(prefix / "bin/patchelf",
                          {"--set-rpath", old.string(), (vendor / "libplugin.so").string()})
                      .status,
                  0);
        compile("#include <dlfcn.h>\n#include <stdio.h>\nint main(void) { void *p=dlopen(\"" +
                    (vendor / "libplugin.so").string() +
                    "\",RTLD_NOW); if(!p){puts(dlerror());return 2;} int "
                    "(*f)(void)=dlsym(p,\"plugin\"); return !f || f()!=2; }\n",
                prefix / "bin/client", {"-ldl"});
        EXPECT_EQ(execute(prefix / "bin/client").status, 1);
        auto settings = options();
        settings.allowed_roots.push_back(current.parent_path());
        settings.cxx_runtime = current.parent_path();
        normalize_runtime(settings);
        EXPECT_EQ(execute(prefix / "bin/client").status, 0);
    }

    TEST_F(RuntimeIntegration, VendorMaterializesDependenciesWithoutRetainingSourcePaths) {
        const auto source = directory / "source-package", library = source / "libsupport.so.1",
                   vendor = directory / "sdk";
        compile("int support(void) { return 42; }\n", library,
                {"-shared", "-fPIC", "-Wl,-soname,libsupport.so.1"});
        fs::create_symlink(library.filename(), source / "libsupport.so");
        normalize_runtime(options(source));
        const auto original = read_file(library);
        const auto hook     = vendor / "component/lib/libhook.so.1";
        compile("extern int support(void); int hook(void) { return support(); }\n", hook,
                {"-shared", "-fPIC", "-Wl,-soname,libhook.so.1", "-L" + source.string(),
                 "-lsupport", "-Wl,-rpath," + source.string()});
        auto settings   = options(vendor);
        settings.vendor = true;
        settings.allowed_roots.push_back(source);
        settings.library_directories = {hook.parent_path()};
        settings.vendor_libraries    = {library};
        normalize_runtime(settings);
        EXPECT_TRUE(audit_runtime(settings).violations.empty());
        EXPECT_EQ(read_file(library), original);
        const auto copied = vendor / "lib/libsupport.so.1";
        EXPECT_TRUE(fs::equivalent(copied, vendor / "lib/libsupport.so"));
        EXPECT_FALSE(read_runtime_elf(copied).no_default_lib);
        EXPECT_EQ(read_runtime_elf(copied).rpath.find(source.string()), std::string::npos);
        EXPECT_EQ(read_runtime_elf(copied).rpath.find(prefix.string()), std::string::npos);
        fs::remove_all(source);
        compile("#include <dlfcn.h>\nint main(void) { void *p=dlopen(\"" + hook.string() +
                    "\",RTLD_NOW); if(!p)return 1; int (*f)(void)=dlsym(p,\"hook\"); return !f || "
                    "f()!=42; }\n",
                prefix / "bin/client", {"-ldl"});
        EXPECT_EQ(execute(prefix / "bin/client").status, 0);
    }

    TEST_F(RuntimeIntegration, RuntimeCliUsesSystemEnvironmentAndRejectsMissingSelection) {
        fs::create_directory(directory / "empty");
        EXPECT_EQ(execute(helper, {"audit", (directory / "empty").string()}).status, 0);
        const auto result = run_process({"/usr/bin/env", "-u", "KEZ_SYSTEM", helper.string(),
                                         "audit", (directory / "empty").string()});
        EXPECT_NE(result.status, 0);
        EXPECT_NE(result.output.find("--system or KEZ_SYSTEM is required"), std::string::npos);
    }

    TEST_F(RuntimeIntegration, VendorPolicyRejectsASecondGlibc) {
        const auto vendor = directory / "vendor";
        fs::create_directories(vendor / "lib");
        fs::copy_file(prefix / "lib/libc.so.6", vendor / "lib/libc.so.6");
        auto settings   = options(vendor);
        settings.vendor = true;
        normalize_runtime(settings);
        EXPECT_FALSE(audit_runtime(settings).violations.empty());
    }

    TEST_F(RuntimeIntegration, VenvPythonIsCopiedBeforePatchingWithoutChangingItsBase) {
        compile("int main(void) { return 0; }\n", prefix / "bin/base-python");
        const auto original = read_file(prefix / "bin/base-python"),
                   venv     = (directory / "venv").string();
        fs::create_directories(fs::path(venv) / "bin");
        fs::create_symlink(prefix / "bin/base-python", fs::path(venv) / "bin/python");
        fs::create_symlink(prefix / "bin/base-python", fs::path(venv) / "bin/python3");
        fs::create_symlink("python", fs::path(venv) / "bin/python3.15");
        EXPECT_EQ(execute(helper, {"materialize-python", venv}).status, 0);
        EXPECT_FALSE(fs::is_symlink(fs::path(venv) / "bin/python"));
        EXPECT_EQ(fs::canonical(fs::path(venv) / "bin/python3"), fs::path(venv) / "bin/python");
        EXPECT_EQ(read_file(prefix / "bin/base-python"), original);
        EXPECT_EQ(execute(fs::path(venv) / "bin/python").status, 0);
    }
}  // namespace runtime_tests
