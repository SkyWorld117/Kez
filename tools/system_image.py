#!/usr/bin/env python3
"""Prepare and relocate a private Kez system without repeating its bootstrap.

Builds reserve prefix space using /./ components. Relocation registers text
templates and NUL-terminated binary strings, preserves binary string lengths
with equivalent /./ path components, and keeps suffix offsets unchanged. ELF metadata is handled
separately with patchelf. Inflation uses the image's own loader and Python.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess

from elf_runtime import audit, elf_info, fail, file_groups, invoke, normalize, runtime_tool


TOKEN = '@KEZ_SYSTEM@'
METADATA = Path('share/kez/relocation.json')
SKIP = {'logs', '.tmp', '.seed', '.bootstrap', '.git', '__pycache__'}


def atomic_write(path, data):
    temporary = path.with_name(path.name + '.kez-relocating')
    temporary.write_bytes(data)
    temporary.chmod(stat.S_IMODE(path.stat().st_mode))
    os.replace(temporary, path)


def render(template, prefix):
    return template.replace(TOKEN, str(prefix)).encode()


def reserved_prefix(prefix, capacity):
    """Keep C sizeof constants and suffix-pooled string references valid."""
    value = str(prefix)
    remaining = capacity - len(value.encode())
    if remaining < 0:
        fail('Destination prefix exceeds the reserved binary prefix space')
    if remaining == 1:
        return value + '/'
    if remaining % 2:
        value += '/./'
    return value + '/.' * ((capacity - len(value)) // 2)


def slots_in(data, old):
    """Find printable C strings containing the reserved build prefix.

    Opaque formats (notably Python marshal bytecode) must never be rewritten as
    C strings. Debug/source filenames are not runtime paths and are excluded.
    """
    result = []
    starts = set()
    position = 0
    needle = old.encode()
    while True:
        match = data.find(needle, position)
        if match < 0:
            break
        position = match + len(needle)
        start = data.rfind(b'\0', 0, match) + 1
        end = data.find(b'\0', position)
        if end < 0 or start in starts:
            continue
        starts.add(start)
        value = data[start:end]
        if b'/.tmp/' in value or any(c < 32 and c not in (9, 10, 13) or c > 126 for c in value):
            continue
        result.append({'offset': start, 'capacity': end - start,
                       'template': value.decode().replace(old, TOKEN)})
    return result


def archive_slots(data, old):
    """Register ELF members of ordinary ar archives, preserving member sizes."""
    result = []
    position = 8
    while position + 60 <= len(data):
        header = data[position:position + 60]
        if header[58:60] != b'`\n':
            fail('Invalid static archive member header')
        size = int(header[48:58].strip())
        start = position + 60
        member = data[start:start + size]
        if member.startswith(b'\x7fELF'):
            result += [dict(slot, offset=slot['offset'] + start)
                       for slot in slots_in(member, old)]
        position = start + size + size % 2
    return result


def refresh_slots(path, slots, prefix, required=True):
    if not slots:
        return []
    data = path.read_bytes()
    result = []
    used = set()
    for slot in slots:
        expected = render(slot['template'], prefix).ljust(slot['capacity'], b'\0')
        offset = slot['offset']
        if data[offset:offset + len(expected)] != expected or offset in used:
            offset = data.find(expected)
            while offset in used and offset >= 0:
                offset = data.find(expected, offset + 1)
        if offset < 0:
            if required:
                fail(f'Relocation record does not match {path}; recreate the image')
            continue
        used.add(offset)
        result.append(dict(slot, offset=offset))
    return result


def apply_slots(path, slots, prefix):
    data = bytearray(path.read_bytes())
    for slot in slots:
        value = render(slot['template'], prefix)
        if len(value) > slot['capacity']:
            fail(f'Destination prefix is too long for {path}')
        start = slot['offset']
        data[start:start + slot['capacity']] = value.ljust(slot['capacity'], b'\0')
    atomic_write(path, data)


def write_metadata(prefix, metadata):
    target = prefix / METADATA
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(metadata, indent=2) + '\n')


def relative_symlinks(prefix):
    for directory, names, files in os.walk(prefix):
        names[:] = [name for name in names if name not in SKIP]
        for name in names + files:
            path = Path(directory) / name
            if not path.is_symlink():
                continue
            target = os.readlink(path)
            if not target.startswith('/'):
                continue
            target = Path(os.path.normpath(target))
            if target == prefix or prefix in target.parents:
                path.unlink()
                path.symlink_to(os.path.relpath(target, path.parent))


def cache_configuration(prefix):
    """Private libraries win; host paths remain available for hardware imports."""
    invoke(['cache', prefix, '--system', prefix], prefix)


def install_relocator(prefix):
    executable = prefix / 'bin/kez_runtime'
    executable.parent.mkdir(parents=True, exist_ok=True)
    source_tool = runtime_tool()
    if source_tool.resolve() != executable.resolve():
        shutil.copyfile(source_tool, executable)
        executable.chmod(0o755)
    directory = prefix / 'share/kez'
    directory.mkdir(parents=True, exist_ok=True)
    for name in ['system_image.py', 'elf_runtime.py']:
        source = Path(__file__).parent / name
        if source.resolve() != (directory / name).resolve():
            shutil.copyfile(source, directory / name)
    script = prefix / 'relocate.sh'
    script.write_text('''#!/bin/sh
set -eu
PATH=/usr/bin:/bin
export PATH
unset LD_LIBRARY_PATH LD_PRELOAD
prefix=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
case $(uname -m) in
  x86_64) loader=ld-linux-x86-64.so.2 ;;
  aarch64) loader=ld-linux-aarch64.so.1 ;;
  *) printf '%s\\n' 'Unsupported system-image architecture' >&2; exit 1 ;;
esac
export PYTHONHOME="$prefix"
unset PYTHONPATH
"$prefix/bin/kez_runtime" preflight "$prefix" >/dev/null
"$prefix/bin/kez_runtime" interpreters "$prefix" --system "$prefix" --json >/dev/null
exec "$prefix/lib/$loader" --inhibit-cache --library-path "$prefix/lib:$prefix/lib64" \\
  "$prefix/bin/python3" -S "$prefix/share/kez/system_image.py" relocate "$prefix"
''')
    script.chmod(0o755)


def compatibility_contract(prefix, minimum_kernel, cpu_baseline):
    """Record a prefix-independent identity and executable host requirements."""
    machine = os.uname().machine
    baseline = cpu_baseline or ('x86-64' if machine == 'x86_64' else 'armv8-a')
    if not re.fullmatch(r'[0-9]+\.[0-9]+(?:\.[0-9]+)?', minimum_kernel):
        fail('Minimum kernel must be a numeric major.minor[.patch] version')
    if baseline not in ('x86-64', 'x86-64-v2', 'x86-64-v3', 'x86-64-v4', 'armv8-a'):
        fail('Unsupported CPU baseline')
    previous_path = prefix / 'share/kez/compatibility.json'
    previous = json.loads(previous_path.read_text()) if previous_path.is_file() else {}
    identities, checksums = {}, {}
    for name in ['lib/libc.so.6', 'lib/ld-linux-x86-64.so.2', 'lib/ld-linux-aarch64.so.1',
                 'lib64/libstdc++.so.6', 'lib64/libgcc_s.so.1']:
        path = prefix / name
        if path.is_file():
            info = elf_info(path)
            checksums[name] = hashlib.sha256(path.read_bytes()).hexdigest()
            identity = info.get('build_id')
            if not identity and previous.get('runtime_checksums', {}).get(name) == checksums[name]:
                identity = previous.get('runtime_build_ids', {}).get(name)
            identities[name] = identity or checksums[name]
    def kernel_parts(value):
        parts = [int(part) for part in value.split('.')]
        return tuple((parts + [0, 0, 0])[:3])
    required_kernel = kernel_parts(minimum_kernel)
    levels = ['x86-64', 'x86-64-v2', 'x86-64-v3', 'x86-64-v4']
    for group in file_groups(prefix):
        info = elf_info(group[0])
        if not info:
            continue
        if info.get('minimum_kernel'):
            required_kernel = max(required_kernel, kernel_parts(info['minimum_kernel']))
        needed = info.get('isa_needed', 0)
        if machine == 'x86_64' and needed:
            if needed & ~15:
                fail('Unknown required x86 ISA level in ' + str(group[0]))
            baseline = levels[max(levels.index(baseline), needed.bit_length() - 1)]
    minimum_kernel = '.'.join(map(str, required_kernel))
    versions = {}
    features = prefix / 'include/features.h'
    if features.is_file():
        text = features.read_text()
        for macro in ['__GLIBC__', '__GLIBC_MINOR__']:
            match = re.search(r'^#\s*define\s+' + macro + r'\s+(\d+)', text, re.MULTILINE)
            if match:
                versions[macro] = match.group(1)
    compiler = prefix / 'bin/gcc'
    if compiler.is_file():
        environment = {k: v for k, v in os.environ.items() if k not in ('LD_LIBRARY_PATH', 'LD_PRELOAD', 'LD_AUDIT')}
        versions['gcc'] = subprocess.check_output([compiler, '-dumpfullversion'], env=environment,
                                                   text=True).strip()
    state = (prefix / 'state.yaml').read_text() if (prefix / 'state.yaml').is_file() else ''
    contract = {'format': '1', 'machine': machine, 'minimum_kernel': minimum_kernel,
                'cpu_baseline': baseline, 'runtime_build_ids': identities, 'versions': versions,
                'packages_sha256': hashlib.sha256(state.encode()).hexdigest()}
    contract['image_id'] = hashlib.sha256(json.dumps(contract, sort_keys=True).encode()).hexdigest()
    contract['runtime_checksums'] = checksums
    directory = prefix / 'share/kez'
    (directory / 'compatibility.json').write_text(json.dumps(contract, indent=2) + '\n')
    (directory / 'compatibility.conf').write_text(''.join(
        f'{name}={contract[name]}\n' for name in ('format', 'machine', 'minimum_kernel', 'cpu_baseline', 'image_id')))
    invoke(['preflight', prefix], prefix)
    return contract


def refresh_runtime_checksums(prefix):
    """Retain ABI identities after relocation changes runtime library bytes."""
    path = prefix / 'share/kez/compatibility.json'
    contract = json.loads(path.read_text())
    contract['runtime_checksums'] = {
        name: hashlib.sha256((prefix / name).read_bytes()).hexdigest()
        for name in contract['runtime_build_ids']}
    path.write_text(json.dumps(contract, indent=2) + '\n')


def prepare(prefix, build_prefix, minimum_kernel='4.18', cpu_baseline=None):
    install_relocator(prefix)
    previous = json.loads((prefix / METADATA).read_text()) if (prefix / METADATA).exists() else {}
    retained = {}
    for name, slots in previous.get('binary', {}).items():
        if (prefix / name).is_file():
            retained[name] = refresh_slots(prefix / name, slots,
                                          previous.get('binary_prefix', previous['prefix']),
                                          required=False)
    normalize(prefix, prefix, [prefix])
    contract = compatibility_contract(prefix, minimum_kernel, cpu_baseline)
    # Snapshot portable configuration data instead of retaining symlinks into
    # another distribution's filesystem. No host shared objects are copied.
    for name in ['share/zoneinfo', 'lib/locale', 'etc/localtime']:
        target = prefix / name
        if target.is_symlink():
            source = target.resolve()
            target.unlink()
            if source.is_dir():
                shutil.copytree(source, target, symlinks=False)
            elif source.is_file():
                shutil.copyfile(source, target)
    metadata = {'format': 1, 'prefix': str(prefix), 'machine': os.uname().machine,
                'max_prefix_length': len(build_prefix), 'binary': {}, 'text': {}, 'hardlinks': []}
    metadata['image_id'] = contract['image_id']
    metadata['binary_prefix'] = reserved_prefix(prefix, metadata['max_prefix_length'])
    for group in file_groups(prefix):
        path = group[0]
        relative = str(path.relative_to(prefix))
        if relative.startswith('share/kez/') or path.name == 'ld.so.cache':
            continue
        if len(group) > 1:
            metadata['hardlinks'].append([str(p.relative_to(prefix)) for p in group])
        data = path.read_bytes()
        if b'\0' not in data:
            if build_prefix.encode() not in data and str(prefix).encode() not in data:
                continue
            # Compiler specs and generated configs can contain both reserved
            # build paths and canonical install paths. Replace the longer
            # reserved form first, then every canonical path in the same file.
            template = data.decode().replace(build_prefix, TOKEN).replace(str(prefix), TOKEN)
            metadata['text'][relative] = template
            atomic_write(path, render(template, prefix))
        elif data.startswith((b'\x7fELF', b'!<arch>\n')):
            slots = (archive_slots(data, build_prefix) if data.startswith(b'!<arch>\n')
                     else slots_in(data, build_prefix))
            slots += refresh_slots(path, retained.get(relative, []),
                                   previous.get('binary_prefix', previous.get('prefix', '')),
                                   required=False)
            # Multiple aliases or repeated preparation must not duplicate slots.
            slots = list({slot['offset']: slot for slot in slots}.values())
            if slots:
                metadata['binary'][relative] = slots
                apply_slots(path, slots, metadata['binary_prefix'])
    restore_hardlinks(prefix, metadata)
    relative_symlinks(prefix)
    cache_configuration(prefix)
    refresh_runtime_checksums(prefix)
    write_metadata(prefix, metadata)
    result = audit(prefix, prefix, [prefix])
    (prefix / 'share/kez/runtime-audit.json').write_text(json.dumps(result, indent=2) + '\n')
    if result['violations']:
        fail('\n'.join(result['violations']))
    print(f'[S]: Prepared relocatable system: {result["elf_files"]} private ELF objects; '
          f'prefix capacity {metadata["max_prefix_length"]} bytes')


def restore_hardlinks(prefix, metadata):
    for group in metadata['hardlinks']:
        primary = prefix / group[0]
        for name in group[1:]:
            alias = prefix / name
            if alias.stat().st_ino != primary.stat().st_ino:
                alias.unlink()
                os.link(primary, alias)


def relocate(prefix):
    invoke(['preflight', prefix], prefix)
    metadata = json.loads((prefix / METADATA).read_text())
    if metadata['format'] != 1 or metadata['machine'] != os.uname().machine:
        fail('System image format or CPU architecture does not match this machine')
    if not str(prefix).isascii() or re.search(r'[\s:]', str(prefix)):
        fail('System-image prefixes must be ASCII paths without whitespace or colons')
    if len(str(prefix).encode()) > metadata['max_prefix_length']:
        fail(f'Destination prefix exceeds {metadata["max_prefix_length"]} bytes')
    binary_prefix = reserved_prefix(prefix, metadata['max_prefix_length'])
    for name, slots in metadata['binary'].items():
        metadata['binary'][name] = refresh_slots(
            prefix / name, slots, metadata.get('binary_prefix', metadata['prefix']))
        for slot in slots:
            if len(render(slot['template'], binary_prefix)) > slot['capacity']:
                fail(f'Destination prefix is too long for {name}')
    for name, slots in metadata['binary'].items():
        apply_slots(prefix / name, slots, binary_prefix)
    for name, template in metadata['text'].items():
        atomic_write(prefix / name, render(template, prefix))
    restore_hardlinks(prefix, metadata)
    # RPATHs are already relative; only the kernel's absolute interpreter path
    # needs updating. Static patchelf runs before any relocated executable.
    invoke(['interpreters', prefix, '--system', prefix], prefix)
    for name, slots in metadata['binary'].items():
        metadata['binary'][name] = refresh_slots(prefix / name, slots, binary_prefix)
    metadata['prefix'] = str(prefix)
    metadata['binary_prefix'] = binary_prefix
    write_metadata(prefix, metadata)
    refresh_runtime_checksums(prefix)
    cache_configuration(prefix)
    result = audit(prefix, prefix, [prefix])
    if result['violations']:
        fail('\n'.join(result['violations']))
    print(f'[S]: System image ready at {prefix}: {result["elf_files"]} private ELF objects')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=['prepare', 'relocate'])
    parser.add_argument('prefix', type=Path)
    parser.add_argument('--build-prefix')
    parser.add_argument('--minimum-kernel', default='4.18')
    parser.add_argument('--cpu-baseline')
    arguments = parser.parse_args()
    prefix = arguments.prefix.resolve()
    if arguments.action == 'prepare':
        if not arguments.build_prefix:
            fail('prepare requires --build-prefix')
        prepare(prefix, arguments.build_prefix, arguments.minimum_kernel, arguments.cpu_baseline)
    else:
        relocate(prefix)


if __name__ == '__main__':
    main()
