"""Image-packaging bridge to Kez's C++ runtime module.

ELF inspection, traversal, patching and dependency policy live exclusively in
kez_runtime. This adapter keeps the prefix/archive packaging code and its
integration tests independent of a Python ELF implementation.
"""

import json
import os
from pathlib import Path
import subprocess
import sys


_metadata = {}


def fail(message):
    print(f'[E]: {message}', file=sys.stderr)
    sys.exit(1)


def runtime_tool(system=None):
    """Locate the static helper in a checkout or an inflated system."""
    candidates = []
    if os.environ.get('KEZ_RUNTIME'):
        candidates.append(Path(os.environ['KEZ_RUNTIME']))
    if system is not None:
        candidates.append(Path(system) / 'bin/kez_runtime')
    location = Path(__file__).resolve()
    candidates += [location.parents[1] / 'bin/kez_runtime',
                   location.parents[2] / 'bin/kez_runtime']
    for candidate in candidates:
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return candidate
    fail('kez_runtime is missing; build it with make runtime-tool')


def invoke(arguments, system=None, allow_failure=False):
    result = subprocess.run([str(runtime_tool(system)), *map(str, arguments)],
                            capture_output=True, text=True)
    if result.returncode and not allow_failure:
        fail(result.stderr.strip() or result.stdout.strip())
    return result


def loader_path(system):
    return Path(json.loads(invoke(['loader', system], system).stdout))


def file_groups(prefix):
    records = json.loads(invoke(['scan', prefix]).stdout)
    groups = []
    for record in records:
        paths = [Path(name) for name in record['paths']]
        for path in paths:
            status = path.stat()
            _metadata[str(path)] = ((status.st_ino, status.st_size, status.st_mtime_ns),
                                    record['elf'])
        groups.append(paths)
    return groups


def elf_info(path):
    path = Path(path)
    status = path.stat()
    key = (status.st_ino, status.st_size, status.st_mtime_ns)
    cached = _metadata.get(str(path))
    if cached and cached[0] == key:
        return cached[1]
    value = json.loads(invoke(['inspect', path]).stdout)
    _metadata[str(path)] = (key, value)
    return value


def normalize(prefix, system, allowed_roots, external_directories=(), library_directories=()):
    arguments = ['normalize', prefix, '--system', system, '--json']
    for root in allowed_roots:
        arguments += ['--allow-root', root]
    for directory in external_directories:
        arguments += ['--external-directory', directory]
    for directory in library_directories:
        arguments += ['--library-directory', directory]
    return json.loads(invoke(arguments, system).stdout)['patched_files']


def audit(prefix, system, allowed_roots, external_names=()):
    arguments = ['audit', prefix, '--system', system, '--json', '--no-default-externals']
    for root in allowed_roots:
        arguments += ['--allow-root', root]
    for name in external_names:
        arguments += ['--external-library', name]
    result = invoke(arguments, system, allow_failure=True)
    if not result.stdout.strip():
        fail(result.stderr.strip())
    return json.loads(result.stdout)
