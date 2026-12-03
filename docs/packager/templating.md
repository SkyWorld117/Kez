# Templating

Templates allow you to define placeholders in configuration files that are replaced
with actual values at build time.

## Syntax

Template variables use `${variable_name}` syntax (brackets are mandatory, unlike bash).

`${compiler.name}` gives the selected compiler package name, such as `gcc` or
`nvhpc-compilers`. Use this identity for compiler-specific choices; compiler
executables retain their original driver names. `${compiler.c}`, `${compiler.cxx}`
and `${compiler.fort}` name those drivers directly. `${compiler.bindir}` gives
their directory for build tools that select compilers through `PATH`.

```yaml
some_option: ${zlib.prefix}/lib
```

### Package Properties

Access any property declared by another package:

| Template | Resolves to |
|---|---|
| `${foo.lib}` | Raw library directory of package `foo` |
| `${foo.include}` | Raw include directory of package `foo` |
| `${foo.ldflags}` | Linker flags derived from `lib`, formatted for the selected compiler |
| `${foo.incflags}` | Compiler `-I` flags derived from `include` |
| `${foo.prefix}` | Installation prefix of package `foo` |
| `${foo.version}` | Version of package `foo` |
| `${foo.version.major}` | Major version number (part before the first `.`), or the whole version if no dot is present |
| `${foo.libs}` | Link libraries of package `foo` |

Python provides two additional built-in paths:

| Template | Resolves to |
|---|---|
| `${python.venv}` | Shared virtual-environment prefix for the target Kez environment |
| `${python.executable}` | `${python.venv}/bin/python` |

`${python.prefix}` continues to mean the real CPython installation and should
be used for development headers and `libpython`. Use `${python.executable}` for
running Python or configuring a build-system interpreter.

### Predefined Variables

| Template | Description |
|---|---|
| `${kez.prefix}` | Root prefix for the current installation environment |
| `${kez.arch}` | Active architecture string (e.g., `x86_64`, `arm64`) |
| `${kez.arch.<variant>}` | Architecture mapped through heuristics (`heuristics/architecture.yaml`) |
| `${kez.distro}` / `${kez.distro.id}` | Host Linux distribution ID, such as `rocky` |
| `${kez.distro.version}` | Host distribution `VERSION_ID`, such as `9.4` |
| `${kez.distro.version.major}` | First dot-separated component, such as `9` |
| `${kez.distro.<variant>}` | Vendor identifier mapped through `heuristics/distribution.yaml` |
| `${package.prefix}` | Prefix where the current package is installed |
| `${package.version}` | Version of the package being built |
| `${package.version.major}` | Major version number (part before the first `.`), or the whole version if no dot is present |
| `${source}` | Source directory of the current package |

### Distribution-Specific Downloads

Distribution templates read the host's `/etc/os-release`, falling back to
`/usr/lib/os-release` only when the first file is absent. The files are never
combined or executed as shell code. Detection is independent of Kez's private
system stack and is performed only when a distribution template is used.
See the [os-release specification](https://www.freedesktop.org/software/systemd/man/latest/os-release.html)
for the meanings of `ID`, `ID_LIKE`, and `VERSION_ID`.

Vendor-specific mappings belong in `heuristics/distribution.yaml`:

```yaml
distribution:
  hpcx:
    rhel:
      '9': redhat9
      '10': redhat10
```

The resolver first tries `ID`, then the identifiers in `ID_LIKE` in order. For
each identifier, it tries the complete `VERSION_ID`, then its major component.
Thus Rocky Linux 9.4 with `ID_LIKE="rhel centos fedora"` resolves
`${kez.distro.hpcx}` to `redhat9`. Unmapped distributions or versions terminate
with a clear error; no unrelated distribution is selected as a fallback.

The HPC-X recipe uses a single software version, `2.50`, and selects its download
through an automatically populated `distribution` option. Its current mappings
cover RHEL-compatible versions 9 and 10. The source cache key also includes the
mapped distribution, architecture, and CUDA major version to separate the binary
archives. This matches NVIDIA's distribution-specific
[HPC-X platform support](https://networking-docs.nvidia.com/hpcxum/2.50/hpc-x-general-support).

Detection describes the machine running Kez. When targeting a different machine,
override the recipe's archive selection explicitly, for example:

```bash
kez install hpcx --silence --dry-run \
  --config hpcx.build.configurations.options.distribution.enabled_value=redhat9
```

Packagers should add further mappings only after verifying the corresponding
vendor download; `ID_LIKE` alone does not guarantee compatibility with every
binary package.

### Configuration Values

Access option and environment variable values:

| Template | Description |
|---|---|
| `${package.config.<option_name>}` | Resolves to the enabled/disabled value of an option |
| `${package.env.<variable_name>}` | Resolves to the value of an environment variable |

### Conditions and Templates

Template substitution is **not** performed inside `condition` strings due to syntax
ambiguity. In conditions, `package.config.variable_name` refers to the boolean state
of the option (enabled or disabled), optionally followed by a value to check against.

## Resolution Order

The template resolver (`src/uconf_parser/template_resolver.cpp`) performs substitution in
multiple passes:

1. Resolve Kez predefined variables (`kez.prefix`, `kez.arch`, etc.)
2. Resolve package properties (`package.prefix`, `package.libs`, etc.)
3. Resolve derived properties (`package.includes`, `package.ldflags`)
4. Resolve configuration option values (`package.config.<option_name>`)
5. Resolve environment variable values (`package.env.<variable_name>`)

Substitutions are iterative, so nested templates are resolved inside-out.
