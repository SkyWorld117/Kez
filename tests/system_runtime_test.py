#!/usr/bin/env python3
"""Integration tests for ELF closure enforcement and installation relocation."""

import os
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import elf_runtime
import system_image


class SystemRuntime(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='kez-runtime-')
        self.directory = Path(self.temporary.name)
        self.prefix = self.directory / 'system'
        for name in ['bin', 'lib', 'sbin']:
            (self.prefix / name).mkdir(parents=True)
        work = Path(os.environ.get('KEZ_WORKDIR', '/nonexistent'))
        system = work / 'env/system'
        self.compiler = os.environ.get('KEZ_TEST_CC', str(system / 'bin/gcc'))
        if not Path(self.compiler).exists():
            self.compiler = '/usr/bin/gcc'
        libc = subprocess.check_output([self.compiler, '-print-file-name=libc.so.6'], text=True).strip()
        loader = subprocess.check_output([self.compiler, '-print-file-name=ld-linux-x86-64.so.2'], text=True).strip()
        if os.uname().machine == 'aarch64':
            loader = subprocess.check_output([self.compiler, '-print-file-name=ld-linux-aarch64.so.1'], text=True).strip()
        shutil.copyfile(libc, self.prefix / 'lib/libc.so.6')
        shutil.copyfile(loader, self.prefix / 'lib' / Path(loader).name)
        libm = subprocess.check_output([self.compiler, '-print-file-name=libm.so.6'], text=True).strip()
        shutil.copyfile(libm, self.prefix / 'lib/libm.so.6')
        for name in ['libc.so.6', 'libm.so.6', Path(loader).name]:
            (self.prefix / 'lib' / name).chmod(0o755)
        patchelf = os.environ.get('KEZ_TEST_PATCHELF', str(system / 'bin/patchelf'))
        shutil.copyfile(patchelf, self.prefix / 'bin/patchelf')
        (self.prefix / 'bin/patchelf').chmod(0o755)
        (self.prefix / 'sbin/ldconfig').write_text('#!/bin/sh\nexit 0\n')
        (self.prefix / 'sbin/ldconfig').chmod(0o755)

    def tearDown(self):
        self.temporary.cleanup()

    def compile(self, source, output, extra=()):
        path = self.directory / (output.name + '.c')
        path.write_text(source)
        subprocess.run([self.compiler, str(path), '-o', str(output),
                        '-Wl,--dynamic-linker,' + str(elf_runtime.loader_path(self.prefix)),
                        '-Wl,-rpath,' + str(self.prefix / 'lib'), *extra], check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_relocation_to_longer_prefix_without_original_tree(self):
        reserved = str(self.prefix) + '/.' * 80
        program = self.prefix / 'bin/probe'
        self.compile('#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n'
                     'static const char prefix[] = "' + reserved + '";\n'
                     'int main(void) { char resolved[4096]; '
                     'if (strlen(prefix) != sizeof(prefix)-1 || !realpath(prefix, resolved)) return 1; '
                     'puts(resolved); }\n', program, ['-fno-builtin-strlen'])
        program.chmod(0o555)
        (self.prefix / 'lib/libc.so.6').chmod(0o555)
        os.link(program, self.prefix / 'bin/probe-alias')
        (self.prefix / 'compiler.conf').write_text(
            'prefix=' + reserved + '\nheaders=' + str(self.prefix / 'include') + '\n')
        system_image.prepare(self.prefix, reserved)
        self.assertEqual(subprocess.check_output([program], text=True).strip(), str(self.prefix))
        destination = self.directory / 'another-user-with-a-longer-installation-prefix' / 'system'
        destination.parent.mkdir()
        shutil.move(self.prefix, destination)
        self.assertFalse(self.prefix.exists())
        system_image.relocate(destination)
        self.assertEqual(subprocess.check_output([destination / 'bin/probe'], text=True).strip(), str(destination))
        self.assertEqual((destination / 'compiler.conf').read_text(),
                         'prefix=' + str(destination) + '\nheaders=' + str(destination / 'include') + '\n')
        self.assertEqual((destination / 'bin/probe').stat().st_ino,
                         (destination / 'bin/probe-alias').stat().st_ino)
        self.assertEqual((destination / 'bin/probe').stat().st_mode & 0o777, 0o555)
        self.assertFalse(elf_runtime.audit(destination, destination, [destination])['violations'])
        # Repeated activation and another move must use the refreshed records.
        system_image.relocate(destination)
        second = self.directory / 'second-system'
        shutil.move(destination, second)
        system_image.relocate(second)
        self.assertEqual(subprocess.check_output([second / 'bin/probe'], text=True).strip(), str(second))

    def test_declared_external_closure_does_not_allow_unrelated_host_leaks(self):
        external = self.directory / 'host-libraries'
        external.mkdir()
        self.compile('int helper(void) { return 0; }\n', external / 'libhelper.so',
                     ['-shared', '-fPIC', '-Wl,-soname,libhelper.so'])
        self.compile('extern int helper(void); int foreign(void) { return helper(); }\n',
                     external / 'libforeign.so', ['-shared', '-fPIC', '-L' + str(external),
                     '-lhelper', '-Wl,-rpath,' + str(external), '-Wl,-soname,libforeign.so'])
        program = self.prefix / 'bin/probe'
        self.compile('extern int foreign(void); int main(void) { return foreign(); }\n',
                     program, ['-L' + str(external), '-lforeign', '-Wl,-rpath,' + str(external)])
        elf_runtime.normalize(self.prefix, self.prefix, [self.prefix], [external])
        self.assertTrue(elf_runtime.audit(self.prefix, self.prefix, [self.prefix])['violations'])
        self.assertFalse(elf_runtime.audit(self.prefix, self.prefix, [self.prefix],
                                          ['libforeign.so'])['violations'])
        # The same helper may not be imported directly by an owned executable.
        self.compile('extern int helper(void); int main(void) { return helper(); }\n',
                     self.prefix / 'bin/leak', ['-L' + str(external), '-lhelper',
                     '-Wl,-rpath,' + str(external)])
        elf_runtime.normalize(self.prefix, self.prefix, [self.prefix], [external])
        errors = elf_runtime.audit(self.prefix, self.prefix, [self.prefix], ['libforeign.so'])['violations']
        self.assertTrue(any('undeclared host dependency libhelper.so' in error for error in errors))

    def test_private_ldd_uses_native_loader_before_and_after_relocation(self):
        program = self.prefix / 'bin/probe'
        self.compile('int main(void) { return 0; }\n', program)
        ldd = self.prefix / 'bin/ldd'
        # glibc's x86 loader list keeps lib64 even with --libdir=<prefix>/lib.
        script = Path('/usr/bin/ldd').read_text()
        script = re.sub(r'^RTLDLIST=.*$',
                        'RTLDLIST="' + str(self.prefix / 'lib64/missing-loader') + '"',
                        script, flags=re.MULTILINE)
        ldd.write_text(script)
        ldd.chmod(0o555)
        os.link(ldd, self.prefix / 'bin/ldd-alias')
        before = subprocess.run([ldd, program], capture_output=True, text=True)
        self.assertNotEqual(before.returncode, 0)
        self.assertIn('not a dynamic executable', before.stderr)

        system_image.prepare(self.prefix, str(self.prefix) + '/.' * 80)
        for prefix in (self.prefix, self.directory / 'relocated-system'):
            if prefix != self.prefix:
                shutil.move(self.prefix, prefix)
                system_image.relocate(prefix)
            ldd = prefix / 'bin/ldd'
            result = subprocess.run([ldd, prefix / 'bin/probe'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('libc.so.6 =>', result.stdout)
            self.assertNotIn('not found', result.stdout)
            self.assertIn('RTLDLIST="' + str(elf_runtime.loader_path(prefix)) + '"',
                          ldd.read_text())
            self.assertEqual(ldd.stat().st_mode & 0o777, 0o555)
            self.assertEqual(ldd.stat().st_ino, (prefix / 'bin/ldd-alias').stat().st_ino)

        contents = ldd.read_bytes()
        elf_runtime.normalize(prefix, prefix, [prefix])
        self.assertEqual(ldd.read_bytes(), contents)

    def test_opaque_binary_assets_are_not_prefix_patched(self):
        opaque = self.prefix / 'opaque.dat'
        opaque.write_bytes(b'\0' + str(self.prefix).encode() + b'\0\xff\x10')
        original = opaque.read_bytes()
        system_image.prepare(self.prefix, str(self.prefix))
        self.assertEqual(opaque.read_bytes(), original)

    def test_static_archive_members_relocate_before_linking(self):
        reserved = str(self.prefix) + '/.' * 80
        source = self.directory / 'prefix.c'
        source.write_text('const char *image_prefix(void) { return "' + reserved + '"; }\n')
        object_file = self.directory / 'prefix.o'
        subprocess.run([self.compiler, '-c', str(source), '-o', str(object_file)], check=True)
        archive = self.prefix / 'lib/libprefix.a'
        subprocess.run(['ar', 'rcs', str(archive), str(object_file)], check=True)
        system_image.prepare(self.prefix, reserved)
        destination = self.directory / 'moved-system'
        shutil.move(self.prefix, destination)
        system_image.relocate(destination)
        self.prefix = destination
        program = destination / 'bin/archive-probe'
        # The test compiler remains external to the moved fixture.
        self.compile('#include <stdio.h>\nextern const char *image_prefix(void);\n'
                     'int main(void) { puts(image_prefix()); }\n', program,
                     [str(destination / 'lib/libprefix.a'),
                      '-Wl,--dynamic-linker,' + str(elf_runtime.loader_path(destination)),
                      '-Wl,-rpath,' + str(destination / 'lib')])
        self.assertEqual(Path(subprocess.check_output([program], text=True).strip()).resolve(),
                         destination)

    def test_foreign_elf_symlink_is_rejected(self):
        foreign = self.directory / 'outside-elf'
        shutil.copyfile(self.prefix / 'bin/patchelf', foreign)
        (self.prefix / 'bin/foreign').symlink_to(foreign)
        self.assertTrue(any('ELF symlink escapes Kez' in value for value in
                            elf_runtime.audit(self.prefix, self.prefix, [self.prefix])['violations']))

    def test_private_dependency_directory_repairs_missing_rpath(self):
        dependency = self.directory / 'dependency/lib'
        dependency.mkdir(parents=True)
        self.compile('int prerequisite(void) { return 0; }\n', dependency / 'libprerequisite.so',
                     ['-shared', '-fPIC', '-Wl,-soname,libprerequisite.so'])
        program = self.prefix / 'bin/probe'
        self.compile('extern int prerequisite(void); int main(void) { return prerequisite(); }\n',
                     program, ['-L' + str(dependency), '-lprerequisite'])
        roots = [self.prefix, dependency.parent]
        elf_runtime.normalize(self.prefix, self.prefix, roots,
                              library_directories=[dependency])
        self.assertFalse(elf_runtime.audit(self.prefix, self.prefix, roots)['violations'])
        self.assertEqual(subprocess.run([program]).returncode, 0)

    def test_script_interpreters_use_private_tools(self):
        self.compile('#include <stdio.h>\nint main(int argc, char **argv) { '
                     'puts("private-interpreter"); '
                     'for (int i=1; i<argc-1; ++i) puts(argv[i]); }\n',
                     self.prefix / 'bin/perl')
        shutil.copyfile('/usr/bin/env', self.prefix / 'bin/env')
        (self.prefix / 'bin/env').chmod(0o755)
        script = self.prefix / 'bin/script'
        script.write_text('#!/usr/bin/env -S perl -w\nignored by the test interpreter\n')
        script.chmod(0o755)
        elf_runtime.normalize(self.prefix, self.prefix, [self.prefix])
        self.assertEqual(script.read_text().splitlines()[0], '#!' + str(self.prefix / 'bin/perl') + ' -w')
        self.assertEqual(subprocess.check_output([script], text=True).splitlines(),
                         ['private-interpreter', '-w'])
        script.write_text('#!/usr/bin/env -S perl -w "two words"\nignored\n')
        elf_runtime.normalize(self.prefix, self.prefix, [self.prefix])
        self.assertEqual(subprocess.check_output([script], text=True).splitlines(),
                         ['private-interpreter', '-w', 'two words'])

    def test_relocator_starts_with_unrelocated_tools_on_path(self):
        self.compile('#include <stdio.h>\n#include <stdlib.h>\n'
                     'int main(void) { puts(getenv("PYTHONHOME")); }\n',
                     self.prefix / 'bin/python3')
        for name in ('uname', 'dirname'):
            shutil.copyfile(self.prefix / 'bin/python3', self.prefix / 'bin' / name)
            (self.prefix / 'bin' / name).chmod(0o755)
        system_image.install_relocator(self.prefix)
        system_image.compatibility_contract(self.prefix, '4.18', None)
        destination = self.directory / 'inflated-system'
        shutil.move(self.prefix, destination)
        environment = dict(os.environ, PATH=str(destination / 'bin') + ':/usr/bin:/bin')
        output = subprocess.check_output(['/bin/sh', str(destination / 'relocate.sh')],
                                         env=environment, text=True)
        self.assertEqual(output.strip(), str(destination))

    def test_normalization_preserves_running_executables(self):
        actor = self.prefix / 'bin/actor'
        self.compile('#include <stdio.h>\n#include <unistd.h>\n'
                     'int main(void) { char byte; puts("ready"); fflush(stdout); '
                     'while (read(0, &byte, 1) > 0) { puts("alive"); fflush(stdout); } }\n', actor)
        process = subprocess.Popen([actor], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(lambda: process.poll() is None and process.kill())
        self.assertEqual(process.stdout.readline(), 'ready\n')
        elf_runtime.normalize(self.prefix, self.prefix, [self.prefix])
        output, _ = process.communicate('x', timeout=10)
        self.assertEqual(process.returncode, 0)
        self.assertEqual(output, 'alive\n')

    def test_concurrent_finalizers_preserve_hardlinks(self):
        actor = self.prefix / 'bin/probe'
        self.compile('int main(void) { return 0; }\n', actor)
        os.link(actor, self.prefix / 'bin/probe-alias')
        command = [str(elf_runtime.runtime_tool()), 'finalize', str(self.prefix),
                   '--system', str(self.prefix)]
        processes = [subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                     for _ in range(2)]
        for process in processes:
            output, errors = process.communicate(timeout=20)
            self.assertEqual(process.returncode, 0, errors.decode())
        self.assertEqual(actor.stat().st_ino, (self.prefix / 'bin/probe-alias').stat().st_ino)
        self.assertEqual(subprocess.run([actor]).returncode, 0)

    def test_vendor_mode_preserves_host_tools_and_patches_exported_libraries(self):
        vendor = self.directory / 'vendor'
        public = vendor / 'targets/native/lib'
        private = vendor / 'a-tools'
        public.mkdir(parents=True)
        private.mkdir()
        (vendor / 'lib64').symlink_to('targets/native/lib')
        shutil.copyfile('/usr/bin/true', private / 'helper')
        self.compile('#include <stdio.h>\nint public_api(void) { return puts("public"); }\n',
                     public / 'libpublic.so', ['-shared', '-fPIC', '-Wl,-soname,libpublic.so'])
        # An alias sorted before the export path must not hide an exported DSO.
        os.link(public / 'libpublic.so', private / 'public-alias.so')
        self.compile('int tool_api(void) { return 0; }\n', private / 'libtool.so',
                     ['-shared', '-fPIC', '-Wl,-soname,libtool.so'])
        script = private / 'script'
        script.write_text('#!/usr/bin/env bash\nexit 0\n')
        script.chmod(0o755)
        (private / 'tool.la').write_text('tool-private metadata\n')
        (public / 'public.la').write_text('downstream linker metadata\n')
        preserved = {path: path.read_bytes() for path in
                     (private / 'helper', private / 'libtool.so', script, private / 'tool.la')}
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', vendor,
                                 '--system', self.prefix, '--vendor', '--json',
                                 '--drop-libtool-archives'],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        report = json.loads(result.stdout)
        self.assertEqual(report['checked_files'], 1)
        self.assertEqual(len(report['preserved_files']), 2)
        for path, contents in preserved.items():
            self.assertEqual(path.read_bytes(), contents)
        self.assertFalse((public / 'public.la').exists())
        self.assertFalse(elf_runtime.elf_info(public / 'libpublic.so')['no_default_lib'])
        self.assertTrue(elf_runtime.elf_info(public / 'libpublic.so')['rpath'].startswith('$ORIGIN'))
        self.assertEqual((public / 'libpublic.so').stat().st_ino,
                         (private / 'public-alias.so').stat().st_ino)

    def test_vendor_exported_file_symlink_checks_its_owned_target(self):
        vendor = self.directory / 'vendor'
        (vendor / 'lib').mkdir(parents=True)
        (vendor / 'component/lib').mkdir(parents=True)
        library = vendor / 'component/lib/libvendor.so'
        self.compile('#include <stdio.h>\nint vendor_api(void) { return puts("hello"); }\n',
                     library, ['-shared', '-fPIC', '-Wl,-soname,libvendor.so'])
        (vendor / 'lib/libvendor.so').symlink_to('../component/lib/libvendor.so')
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', vendor,
                                 '--system', self.prefix, '--vendor', '--json'],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(report['checked_files'], 1)
        self.assertNotIn(str(library), report['preserved_files'])
        info = elf_runtime.elf_info(library)
        self.assertTrue(info['rpath'].startswith('$ORIGIN'))
        self.assertFalse(info['no_default_lib'])

    def test_vendor_library_is_shared_by_host_and_kez_processes(self):
        vendor = self.directory / 'vendor'
        (vendor / 'lib').mkdir(parents=True)
        library = vendor / 'lib/libvendor.so'
        self.compile('#include <math.h>\nint vendor_api(void) { volatile double x=0.5; '
                     'return cos(x)>0.0 ? 0 : 1; }\n', library,
                     ['-shared', '-fPIC', '-Wl,-soname,libvendor.so', '-lm'])
        # Exercise migration from the former private-only DSO policy as well.
        subprocess.run([self.prefix / 'bin/patchelf', '--no-default-lib', library], check=True)
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', vendor,
                                 '--system', self.prefix, '--vendor', '--json'],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        host_source = self.directory / 'host.c'
        host_source.write_text('#include <dlfcn.h>\n#include <stdio.h>\n'
                               'int main(int argc, char **argv) { '
                               'void *lib=dlopen(argv[1], RTLD_NOW); '
                               'if (!lib) { puts(dlerror()); return 1; } '
                               'int (*fn)(void)=dlsym(lib, "vendor_api"); '
                               'return fn ? fn() : 2; }\n')
        host_program = self.directory / 'host'
        subprocess.run(['/usr/bin/gcc', host_source, '-ldl', '-o', host_program], check=True)
        environment = dict(os.environ)
        for name in ('LD_LIBRARY_PATH', 'LD_PRELOAD', 'LD_AUDIT'):
            environment.pop(name, None)
        result = subprocess.run([host_program, library], env=environment, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        application = self.directory / 'application'
        application.mkdir()
        self.compile('extern int vendor_api(void); int main(void) { return vendor_api(); }\n',
                     application / 'probe', ['-L' + str(vendor / 'lib'), '-lvendor'])
        # Use the installed Kez loader/cache here: the minimal copied fixture
        # loader still embeds the producer's cache path until image relocation.
        private_system = Path(os.environ['KEZ_SYSTEM'])
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', application,
                                 '--system', private_system, '--allow-root', vendor,
                                 '--import-root', vendor, '--library-directory', vendor / 'lib',
                                 '--json'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(subprocess.run([application / 'probe'], env=environment).returncode, 0)

    def test_vendor_import_closure_does_not_allow_direct_host_dependencies(self):
        vendor = self.directory / 'vendor'
        vendor.mkdir()
        host = self.directory / 'host'
        host.mkdir()
        self.compile('int host_api(void) { return 0; }\n', host / 'libhost.so',
                     ['-shared', '-fPIC', '-Wl,-soname,libhost.so'])
        self.compile('extern int host_api(void); int vendor_api(void) { return host_api(); }\n',
                     vendor / 'libvendor.so', ['-shared', '-fPIC', '-L' + str(host),
                                              '-lhost', '-Wl,-rpath,' + str(host),
                                              '-Wl,-soname,libvendor.so'])
        program = self.prefix / 'bin/probe'
        self.compile('extern int vendor_api(void); int main(void) { return vendor_api(); }\n',
                     program, ['-L' + str(vendor), '-lvendor'])
        roots = [self.prefix, vendor]
        elf_runtime.normalize(self.prefix, self.prefix, roots, [host], [vendor])
        self.assertTrue(elf_runtime.audit(self.prefix, self.prefix, roots)['violations'])
        arguments = [str(elf_runtime.runtime_tool()), 'audit', str(self.prefix), '--system',
                     str(self.prefix), '--allow-root', str(vendor), '--import-root', str(vendor),
                     '--json']
        result = subprocess.run(arguments, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.compile('extern int host_api(void); int main(void) { return host_api(); }\n',
                     self.prefix / 'bin/leak', ['-L' + str(host), '-lhost',
                                               '-Wl,-rpath,' + str(host)])
        elf_runtime.normalize(self.prefix, self.prefix, roots, [host], [vendor])
        result = subprocess.run(arguments, capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('undeclared host dependency libhost.so', result.stdout)

    def test_vendor_library_symbol_versions_are_still_checked(self):
        vendor = self.directory / 'vendor'
        (vendor / 'lib').mkdir(parents=True)
        library = vendor / 'lib/libvendor.so'
        self.compile('#include <stdio.h>\nint vendor_api(void) { return puts("hello"); }\n',
                     library, ['-shared', '-fPIC', '-Wl,-soname,libvendor.so'])
        data = library.read_bytes()
        old_version = b'GLIBC_2.2.5' if os.uname().machine == 'x86_64' else b'GLIBC_2.17'
        bad_version = b'GLIBC_9.9.9' if os.uname().machine == 'x86_64' else b'GLIBC_9.99'
        self.assertIn(old_version, data)
        library.write_bytes(data.replace(old_version, bad_version))
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', vendor,
                                 '--system', self.prefix, '--vendor', '--json'],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(bad_version.decode(), result.stdout)
        self.assertTrue(json.loads(result.stdout)['violations'])

    def test_vendor_exports_require_a_complete_dependency_closure(self):
        vendor = self.directory / 'vendor'
        (vendor / 'lib').mkdir(parents=True)
        driver = vendor / 'lib/libkez_test_hardware.so'
        self.compile('int hardware(void) { return 7; }\n', driver,
                     ['-shared', '-fPIC', '-Wl,-soname,libkez_test_hardware.so'])
        library = vendor / 'lib/libgpu.so'
        self.compile('extern int hardware(void); int gpu(void) { return hardware(); }\n', library,
                     ['-shared', '-fPIC', '-L' + str(vendor / 'lib'), '-lkez_test_hardware',
                      '-Wl,-rpath,' + str(vendor / 'lib'), '-Wl,-soname,libgpu.so'])
        program = self.prefix / 'bin/gpu-client'
        self.compile('extern int gpu(void); int main(void) { return gpu()!=7; }\n', program,
                     ['-L' + str(vendor / 'lib'), '-lgpu', '-Wl,-rpath,' + str(vendor / 'lib')])
        saved = self.directory / 'driver-saved'
        driver.rename(saved)
        arguments = [elf_runtime.runtime_tool(), 'finalize', vendor, '--system', self.prefix,
                     '--vendor', '--json']
        result = subprocess.run(arguments, capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('libkez_test_hardware.so', result.stdout)
        rejected = subprocess.run(arguments + ['--optional-dependency',
                                 'gpu:libgpu.so:libkez_test_hardware.so'],
                                 capture_output=True, text=True)
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn('Unknown runtime option: --optional-dependency', rejected.stderr)
        application = subprocess.run([elf_runtime.runtime_tool(), 'finalize', self.prefix,
                    '--system', self.prefix, '--allow-root', vendor, '--import-root', vendor,
                    '--library-directory', vendor / 'lib', '--json'], capture_output=True, text=True)
        self.assertNotEqual(application.returncode, 0)
        saved.rename(driver)
        result = subprocess.run(arguments, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(json.loads(result.stdout)['violations'])
        application = subprocess.run([elf_runtime.runtime_tool(), 'finalize', self.prefix,
                    '--system', self.prefix, '--allow-root', vendor, '--import-root', vendor,
                    '--library-directory', vendor / 'lib', '--json'], capture_output=True, text=True)
        self.assertEqual(application.returncode, 0, application.stdout + application.stderr)

    def test_loader_cache_uses_the_selected_prefix_with_an_unrelocated_tool(self):
        tool = shutil.which('ldconfig', path='/usr/sbin:/sbin')
        if not tool:
            self.skipTest('Host ldconfig is unavailable')
        shutil.copyfile(tool, self.prefix / 'sbin/ldconfig')
        result = elf_runtime.invoke(['cache', self.prefix, '--system', self.prefix],
                                    allow_failure=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        cache = self.prefix / 'etc/ld.so.cache'
        self.assertTrue(cache.is_file())
        self.assertIn(b'libc.so.6', cache.read_bytes())

    def test_repeated_preparation_retains_identity_without_elf_build_ids(self):
        (self.prefix / 'lib64').mkdir()
        reserved = str(self.directory / 'build-system') + '/.' * 50
        library = self.prefix / 'lib64/libgcc_s.so.1'
        self.compile('const char *runtime_prefix(void) { return "' + reserved + '"; }\n',
                     library, ['-shared', '-fPIC', '-Wl,--build-id=none',
                               '-Wl,-soname,libgcc_s.so.1'])
        self.assertFalse(elf_runtime.elf_info(library)['build_id'])
        system_image.prepare(self.prefix, reserved)
        path = self.prefix / 'share/kez/compatibility.json'
        original = json.loads(path.read_text())
        self.assertEqual(original['runtime_checksums']['lib64/libgcc_s.so.1'],
                         hashlib.sha256(library.read_bytes()).hexdigest())
        system_image.prepare(self.prefix, reserved)
        self.assertEqual(json.loads(path.read_text())['image_id'], original['image_id'])

    def test_image_identity_survives_relocation_and_contract_is_checked_before_changes(self):
        self.compile('int main(void) { return 0; }\n', self.prefix / 'bin/probe')
        system_image.prepare(self.prefix, str(self.prefix) + '/.' * 40)
        contract = self.prefix / 'share/kez/compatibility.conf'
        original = contract.read_text()
        original_id = json.loads((self.prefix / 'share/kez/compatibility.json').read_text())['image_id']
        contract.write_text(original.replace('minimum_kernel=4.18.0', 'minimum_kernel=9999.0'))
        before = (self.prefix / 'bin/probe').read_bytes()
        result = subprocess.run([elf_runtime.runtime_tool(), 'preflight', self.prefix],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('requires Linux', result.stderr)
        self.assertEqual((self.prefix / 'bin/probe').read_bytes(), before)
        contract.write_text(original)
        destination = self.directory / 'image-moved'
        shutil.move(self.prefix, destination)
        system_image.relocate(destination)
        self.assertIn('image_id=' + original_id, (destination / 'share/kez/compatibility.conf').read_text())
        system_image.prepare(destination, str(destination) + '/.' * 40)
        self.assertIn('image_id=' + original_id, (destination / 'share/kez/compatibility.conf').read_text())

    def test_selected_gnu_runtime_is_loaded_before_a_plugin_with_its_own_runpath(self):
        old = self.directory / 'old/lib64'
        new = self.directory / 'new/lib64'
        vendor = self.directory / 'vendor/lib'
        for directory in (old, new, vendor):
            directory.mkdir(parents=True)
        for directory, marker in ((old, 1), (new, 2)):
            self.compile(f'int kez_gnu_marker(void) {{ return {marker}; }}\n',
                         directory / 'libgcc_s.so.1', ['-shared', '-fPIC', '-Wl,-soname,libgcc_s.so.1'])
            self.compile('int unused(void) { return 0; }\n', directory / 'libstdc++.so.6',
                         ['-shared', '-fPIC', '-Wl,-soname,libstdc++.so.6'])
        plugin = vendor / 'libplugin.so'
        self.compile('extern int kez_gnu_marker(void); int plugin(void) { return kez_gnu_marker(); }\n',
                     plugin, ['-shared', '-fPIC', '-L' + str(old), '-l:libgcc_s.so.1',
                              '-Wl,--enable-new-dtags,-rpath,' + str(old)])
        subprocess.run([self.prefix / 'bin/patchelf', '--set-rpath', old, plugin], check=True)
        program = self.prefix / 'bin/client'
        self.compile('#include <dlfcn.h>\n#include <stdio.h>\nint main(void) { void *p=dlopen("' + str(plugin) +
                     '",RTLD_NOW); if (!p) { puts(dlerror()); return 2; } int (*f)(void)=dlsym(p,"plugin"); '
                     'return !f || f()!=2; }\n', program, ['-ldl'])
        self.assertEqual(subprocess.run([program]).returncode, 1)
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', self.prefix,
                        '--system', self.prefix, '--allow-root', new.parent,
                        '--cxx-runtime-root', new.parent, '--json'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(subprocess.run([program]).returncode, 0)

    def test_vendor_materializes_owned_dependencies_without_source_environment_paths(self):
        source = self.directory / 'source-package'
        source.mkdir()
        library = source / 'libsupport.so.1'
        self.compile('int support(void) { return 42; }\n', library,
                     ['-shared', '-fPIC', '-Wl,-soname,libsupport.so.1'])
        (source / 'libsupport.so').symlink_to(library.name)
        elf_runtime.normalize(source, self.prefix, [source, self.prefix])
        original = library.read_bytes()
        vendor = self.directory / 'sdk'
        public = vendor / 'component/lib'
        public.mkdir(parents=True)
        hook = public / 'libhook.so.1'
        self.compile('extern int support(void); int hook(void) { return support(); }\n', hook,
                     ['-shared', '-fPIC', '-Wl,-soname,libhook.so.1', '-L' + str(source),
                      '-lsupport', '-Wl,-rpath,' + str(source)])
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', vendor,
            '--system', self.prefix, '--vendor', '--allow-root', source,
            '--library-directory', public, '--vendor-library', library, '--json'],
            capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(library.read_bytes(), original)
        copied = vendor / 'lib/libsupport.so.1'
        self.assertTrue(copied.is_file())
        self.assertEqual((vendor / 'lib/libsupport.so').resolve(), copied)
        info = elf_runtime.elf_info(copied)
        self.assertFalse(info['no_default_lib'])
        self.assertNotIn(str(source), info['rpath'])
        self.assertNotIn(str(self.prefix), info['rpath'])
        shutil.rmtree(source)
        program = self.prefix / 'bin/client'
        self.compile('#include <dlfcn.h>\nint main(void) { void *p=dlopen("' + str(hook) +
                     '",RTLD_NOW); if (!p) return 1; int (*f)(void)=dlsym(p,"hook"); '
                     'return !f || f()!=42; }\n', program, ['-ldl'])
        self.assertEqual(subprocess.run([program]).returncode, 0)

    def test_runtime_cli_defaults_to_system_environment(self):
        application = self.directory / 'empty-application'
        application.mkdir()
        environment = dict(os.environ, KEZ_SYSTEM=str(Path(os.environ['KEZ_SYSTEM'])))
        command = [elf_runtime.runtime_tool(), 'audit', application, '--json']
        result = subprocess.run(command, env=environment, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        environment.pop('KEZ_SYSTEM')
        result = subprocess.run(command, env=environment, capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('--system or KEZ_SYSTEM is required', result.stderr)

    def test_vendor_mode_rejects_a_second_glibc(self):
        vendor = self.directory / 'vendor'
        (vendor / 'lib').mkdir(parents=True)
        shutil.copyfile(self.prefix / 'lib/libc.so.6', vendor / 'lib/libc.so.6')
        result = subprocess.run([elf_runtime.runtime_tool(), 'finalize', vendor,
                                 '--system', self.prefix, '--vendor', '--json'],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('host glibc component', result.stdout)

    def test_venv_python_is_copied_before_runtime_patching_without_changing_its_base(self):
        original = self.prefix / 'bin/base-python'
        self.compile('int main(void) { return 0; }\n', original)
        contents = original.read_bytes()
        venv = self.directory / 'venv'
        (venv / 'bin').mkdir(parents=True)
        (venv / 'bin/python').symlink_to(original)
        (venv / 'bin/python3').symlink_to(original)
        (venv / 'bin/python3.15').symlink_to('python')
        result = subprocess.run([elf_runtime.runtime_tool(), 'materialize-python', venv],
                                 capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((venv / 'bin/python').is_symlink())
        self.assertEqual((venv / 'bin/python3').resolve(), venv / 'bin/python')
        self.assertEqual(original.read_bytes(), contents)
        self.assertEqual(subprocess.run([venv / 'bin/python']).returncode, 0)


if __name__ == '__main__':
    unittest.main()
