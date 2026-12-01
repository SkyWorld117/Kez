#!/usr/bin/env python3
"""Exercise image CLI validation and the bootstrap-independent Bash dispatch."""

import os
import hashlib
import io
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import tarfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class ImageCommand(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='kez-image-command-')
        self.directory = Path(self.temporary.name)
        self.home = self.directory / 'checkout'
        self.work = self.directory / 'work'
        self.system = self.work / 'env/system'
        (self.home / 'scripts').mkdir(parents=True)
        self.work.mkdir()
        (self.home / 'manifest.yaml').write_text('paths:\n  system: env/system\n')
        (self.home / 'Makefile').write_text('all:\n\t@true\n')
        (self.home / 'scripts/image_deploy.sh').symlink_to(ROOT / 'scripts/image_deploy.sh')
        (self.home / 'scripts/colored_io.sh').symlink_to(ROOT / 'scripts/colored_io.sh')
        (self.home / 'setup-env.sh').write_text('touch "$KEZ_HOME/refreshed"\n')
        (self.work / 'config.yaml').write_text('settings: {}\n')
        yq = shutil.which('yq') or str(Path(os.environ['KEZ_WORKDIR']) / 'bin/yq')
        self.environment = dict(os.environ, KEZ_HOME=str(self.home), KEZ_WORKDIR=str(self.work),
                                KEZ_SYSTEM=str(self.system), KEZ_NPROC='2',
                                PATH=str(Path(yq).parent) + ':/usr/bin:/bin')
        self.image = self.directory / 'image with spaces.sh'

    def tearDown(self):
        self.temporary.cleanup()

    def run_image(self, *arguments, frontend=False):
        if frontend:
            command = ['bash', '-c', 'source "$1"; shift; kez image "$@"',
                       'image-test', str(ROOT / 'main.sh'), *map(str, arguments)]
        elif arguments and arguments[0] == 'deploy':
            command = ['bash', str(ROOT / 'scripts/image_deploy.sh'), *map(str, arguments[1:])]
        else:
            command = [str(ROOT / 'bin/kez'), 'image', *map(str, arguments)]
        return subprocess.run(command, env=self.environment, text=True, capture_output=True)

    def initialize(self):
        (self.system / 'bin').mkdir(parents=True)
        (self.system / 'share/kez').mkdir(parents=True)
        (self.system / 'share/kez/relocation.json').write_text(json.dumps({
            'prefix': str(self.system), 'image_id': 'test'}))
        baseline = 'x86-64' if os.uname().machine == 'x86_64' else 'armv8-a'
        (self.system / 'share/kez/compatibility.conf').write_text(
            f'format=1\nmachine={os.uname().machine}\nminimum_kernel=4.18\n'
            f'cpu_baseline={baseline}\nimage_id=test\n')
        (self.system / 'state.yaml').write_text('state:\n  glibc: 2.44\n  gcc: 11.5\n  binutils: 2.47\n')
        (self.system / 'share/kez/compatibility.json').write_text(json.dumps({
            'image_id': 'test', 'packages_sha256': hashlib.sha256(
                (self.system / 'state.yaml').read_bytes()).hexdigest()}))
        for tool in ('python3', 'gcc', 'g++', 'make', 'patchelf', 'kez_runtime', 'tar', 'gzip', 'sha256sum'):
            path = self.system / 'bin' / tool
            path.write_text('#!/bin/sh\n' + (
                f'exec /usr/bin/{tool} "$@"\n' if tool in ('tar', 'gzip', 'sha256sum') else 'exit 0\n'))
            path.chmod(0o755)
        (self.system / 'lib').mkdir()
        base = Path(os.environ['KEZ_WORKDIR']) / 'env/system'
        loader = 'ld-linux-x86-64.so.2' if os.uname().machine == 'x86_64' else 'ld-linux-aarch64.so.1'
        for name in ('libc.so.6', loader):
            shutil.copy2(base / 'lib' / name, self.system / 'lib' / name)
        subprocess.run([ROOT / 'bin/kez_runtime', 'interpreters', self.system,
                        '--system', self.system], check=True, capture_output=True)
        subprocess.run([base / 'bin/patchelf', '--set-interpreter',
                        self.system / 'lib' / loader, self.system / 'lib/libc.so.6'],
                       check=True, capture_output=True)

    def write_image(self):
        # Simulate extraction; the real pack/extract/relocate path has separate
        # integration coverage. Record whether deploy invokes the extracted make.
        self.image.write_text('''#!/bin/sh
mkdir -p "$1/bin"
cat > "$1/bin/make" <<'MAKE'
#!/bin/sh
printf '%s\\n' "$@" > "$KEZ_HOME/make-arguments"
MAKE
chmod +x "$1/bin/make"
exit 0
__KEZ_SYSTEM_ARCHIVE__
''')

    def test_rejects_invalid_arguments_and_missing_environment(self):
        for arguments in [('build',), ('build', '--output'), ('build', '--bad'),
                          ('build', '--output', 'one', '--output', 'two'),
                          ('deploy',), ('deploy', 'one', 'two'), ('unknown',)]:
            with self.subTest(arguments=arguments):
                self.assertNotEqual(self.run_image(*arguments).returncode, 0)
        self.environment.pop('KEZ_WORKDIR')
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('KEZ_WORKDIR', result.stderr)
        self.environment['KEZ_WORKDIR'] = str(self.work)
        self.environment['KEZ_HOME'] = ''
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('KEZ_HOME', result.stderr)

    def test_build_requires_completed_bootstrap_and_private_compiler(self):
        result = self.run_image('build', '--output', self.image)
        self.assertIn('run kez init first', result.stderr)
        self.assertFalse(self.image.exists())
        self.initialize()
        (self.system / 'state.yaml').write_text('state:\n  glibc: 2.44\n  gcc: distro\n')
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('without --use-distro-compiler', result.stderr)

    def test_build_rejects_outputs_inside_system_and_nonfiles(self):
        self.initialize()
        result = self.run_image('build', '--output', self.system / 'inside.sh')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('outside the system', result.stderr)
        self.image.mkdir()
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('not a regular file', result.stderr)

    def test_failed_pack_preserves_previous_image_and_cleans_temporary_files(self):
        self.initialize()
        (self.system / 'bin/tar').write_text('#!/bin/sh\nexit 23\n')
        self.image.write_text('previous image')
        checksum = Path(str(self.image) + '.sha256')
        checksum.write_text('previous checksum')
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('archive creation failed', result.stderr)
        self.assertEqual(self.image.read_text(), 'previous image')
        self.assertEqual(checksum.read_text(), 'previous checksum')
        self.assertFalse(list(self.directory.glob('*.tmp.*')))

    def test_cpp_build_packs_without_python_and_preserves_archive_semantics(self):
        self.initialize()
        (self.home / 'bin').mkdir()
        (self.home / 'bin/kez').symlink_to(ROOT / 'bin/kez')
        (self.system / 'bin/python3').write_text('#!/bin/sh\nexit 23\n')
        for name in ('.seed', '.bootstrap', 'nested/logs', 'nested/__pycache__'):
            directory = self.system / name
            directory.mkdir(parents=True)
            (directory / 'omit').write_text('scratch')
        (self.system / 'lib/ld.so.cache').write_text('cache')
        (self.system / 'lib/.kez-runtime').write_text('temporary')
        content = self.system / 'data'
        content.write_text('payload')
        content.chmod(0o444)
        os.link(content, self.system / 'hardlink')
        (self.system / 'alias').symlink_to('data')
        self.image = self.directory / "image 'with spaces' $(touch injected).sh"
        result = self.run_image('build', '--output', self.image, frontend=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        checksum = Path(str(self.image) + '.sha256').read_text().split()[0]
        self.assertEqual(checksum, hashlib.sha256(self.image.read_bytes()).hexdigest())
        self.assertFalse((self.directory / 'injected').exists())
        payload = self.image.read_bytes().split(b'\n__KEZ_SYSTEM_ARCHIVE__\n', 1)[1]
        with tarfile.open(fileobj=io.BytesIO(payload), mode='r:gz') as archive:
            members = {x.name.removeprefix('./'): x for x in archive.getmembers()}
            self.assertTrue(members['alias'].issym())
            self.assertTrue(members['hardlink'].islnk())
            self.assertEqual(members['data'].mode, 0o444)
            self.assertEqual(archive.extractfile(members['data']).read(), b'payload')
            self.assertFalse(any('omit' in name or 'ld.so.cache' in name or
                                 '.kez-runtime' in name for name in members))

    def test_cpp_build_rejects_stale_bootstrap_metadata_before_writing(self):
        self.initialize()
        with (self.system / 'state.yaml').open('a') as state:
            state.write('  extra-package: 1\n')
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Bootstrap state changed', result.stderr)
        self.assertFalse(self.image.exists())

    def test_deploy_rejects_nonempty_prefix_and_bad_checksums_before_extraction(self):
        self.write_image()
        self.system.mkdir(parents=True)
        preserved = self.system / 'keep'
        preserved.write_text('keep')
        result = self.run_image('deploy', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('must be empty', result.stderr)
        self.assertEqual(preserved.read_text(), 'keep')
        preserved.unlink()
        Path(str(self.image) + '.sha256').write_text('0' * 64 + '  ignored-name.sh\n')
        result = self.run_image('deploy', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('checksum mismatch', result.stderr)
        self.assertFalse((self.system / 'bin').exists())

    def test_frontend_deploy_bypasses_existing_or_missing_cli_and_refreshes_shell(self):
        self.write_image()
        Path(str(self.image) + '.sha256').write_text(
            hashlib.sha256(self.image.read_bytes()).hexdigest() + '  renamed-image.sh\n')
        (self.home / 'bin').mkdir()
        cli = self.home / 'bin/kez'
        cli.write_text('#!/bin/sh\nexit 99\n')
        cli.chmod(0o755)
        for present in (True, False):
            with self.subTest(cli_present=present):
                if not present:
                    cli.unlink()
                    shutil.rmtree(self.system)
                result = self.run_image('deploy', self.image, frontend=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertTrue((self.home / 'refreshed').exists())
                arguments = (self.home / 'make-arguments').read_text().splitlines()
                self.assertIn('-B', arguments)
                self.assertIn('CXX=' + str(self.system / 'bin/g++'), arguments)

    def test_rejects_escaping_system_path_and_stale_runtime_environment(self):
        (self.home / 'manifest.yaml').write_text('paths:\n  system: ../../outside\n')
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('inside KEZ_WORKDIR', result.stderr)
        (self.home / 'manifest.yaml').write_text('paths:\n  system: env/system\n')
        self.environment['KEZ_SYSTEM'] = str(self.work / 'wrong')
        result = self.run_image('build', '--output', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('KEZ_SYSTEM does not match', result.stderr)

    def test_deploy_rejects_wrong_format_and_invalid_build_parallelism(self):
        self.image.write_text('#!/bin/sh\ntouch "$KEZ_HOME/should-not-run"\n')
        result = self.run_image('deploy', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Not a Kez system image', result.stderr)
        self.assertFalse((self.home / 'should-not-run').exists())
        self.write_image()
        self.environment['KEZ_NPROC'] = '0'
        result = self.run_image('deploy', self.image)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('KEZ_NPROC', result.stderr)

    def test_first_setup_creates_config_and_exposes_image_command_without_cli(self):
        (self.home / 'configs').mkdir()
        shutil.copyfile(ROOT / 'configs/config.yaml', self.home / 'configs/config.yaml')
        for name in ('setup-env.sh', 'main.sh', 'completion.bash'):
            shutil.copyfile(ROOT / name, self.home / name)
        shutil.copyfile(ROOT / 'manifest.yaml', self.home / 'manifest.yaml')
        (self.work / 'config.yaml').unlink()
        self.environment.pop('KEZ_SYSTEM', None)
        result = subprocess.run(['bash', '-c', 'source "$KEZ_HOME/setup-env.sh"; '
            'set -e; kez image --help; test "$KEZ_NPROC" = 4; '
            'bash -c \'test "$KEZ_SYSTEM" = "$KEZ_WORKDIR/env/system"\''], env=self.environment,
            text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((self.work / 'config.yaml').is_file())
        self.assertIn('kez image deploy FILE', result.stdout)


if __name__ == '__main__':
    unittest.main()
