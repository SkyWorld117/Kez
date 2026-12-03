# Recipe Schema

This document describes the YAML schema for package recipes in the database. Each package has a directory under `database/<package_name>/` containing a `latest.yaml` file.

```
database/
 ├── gcc/
 │   └── latest.yaml
 ├── openmpi/
 │   └── latest.yaml
 ├── zlib/
 │   └── latest.yaml
 ├── scotch/
 │   ├── latest.yaml
 │   ├── 6.1.3-6.1.3.yaml   # Version-specific recipe
 │   └── patches/
 │       ├── _rules.yaml
 │       └── fix-build.patch
 ...
```

Most packages contain a single `latest.yaml` file. A package may also hold
version-specific files named `<version>.yaml` alongside `latest.yaml`. Both
formats are parsed identically.

## Package Patches

Patches live beside their package recipes in `database/<package>/patches/`. A package with a
`patches` directory must include `_rules.yaml`, and every other regular file in the directory must
have exactly one rule:

```yaml
---
patches:
    - name: fix-build.patch
      enabled: true
      versions:
          - ">=1.2.0"
          - "<2.0.0"
    - name: optional-optimization.patch
      enabled: false
    - name: libc-compatibility.patch
      enabled:
          default: false
          conditions:
              - condition: "version ${glibc.version}>=2.41"
                value: true
```

Each rule has these fields:

| Field | Required | Description |
|---|---|---|
| `name` | Yes | Patch filename. Paths and `_rules.yaml` are not accepted. |
| `enabled` | Yes | Boolean, or a recipe-style map containing `default` and/or `conditions`. The evaluated boolean is written to generated user configuration. |
| `versions` | No | Sequence of `==`, `>=`, `>`, `<=`, or `<` constraints. All entries must match. Omission or an empty sequence applies to every version. |

Only rules matching the resolved package version appear in generated configuration. Users may
still override the generated `enabled` value. `kez dbcheck` validates rule syntax, duplicate and
missing entries, and the one-to-one relationship between rules and patch files.

Conditional `enabled` values use the same condition grammar and boolean value parser as build
options. The first matching condition wins; only the `set` action is permitted. If a conditional
map has no default and nothing matches, the patch is disabled. Conditions are evaluated once
after generating the package options, environment values and selected versions. System package
versions such as `${glibc.version}` come from the bootstrap's `state.yaml`.

The user configuration still contains only `name` and a boolean `enabled` for each patch.
Installation uses that boolean without reevaluating the default, so explicit user choices survive.

Patch paths should have one leading component, as produced by standard Git-style `a/` and `b/`
paths. Kez applies them with `git apply` in Git worktrees and with
`patch --batch --forward -p1` in other source directories.

For `type: vendor`, patches address files relative to the installation prefix and run after
postprocessing, when the proprietary installer has created them. A reused vendor dependency gets
only its enabled patches; applying the same patch again is a no-op. Reinstalling an explicit vendor
target, for example `kez install cuda --config cuda.version=12.9 --force --silence`, runs its
installer and reconciles the selected patches. To disable an already installed vendor patch, edit
its user configuration and rebuild that vendor with `--read --force`; disabled patches are reversed
even if the installer preserves existing files. Reused dependencies only apply enabled patches.
Vendor prefixes are shared by environments using that version.


## Concrete Package Format

All concrete (non-abstract) packages share this structure. Optional fields are marked
with _(optional)_.

```yaml
recipe:
  name: <package_name>
  description: <package_description>       # _(optional)_
  author: <author_name>                    # _(optional)_
  type: <package_type>
  toolchain: <toolchain_name>              # _(optional)_
  source: <source_definition>              # _(optional)_
  dependencies: <dependencies>             # _(optional)_
  overrides: <overrides>                   # _(optional)_
  build:                                   # _(optional)_
    preprocessing: <preprocessing_commands>
    postprocessing: <postprocessing_commands>
    configurations: <configuration_definition>
    stages: <build_stages>
  properties: <properties_definition>      # _(optional)_
```

### `type`

Determines where the package is installed:

| Type | Installation path | Notes |
|---|---|---|
| `package` | `env/applications/<env_name>` | Regular applications |
| `system` | `env/system` | Core toolchain libraries |
| `compiler` | `env/compilers/<name>-<version>` | Compiler installations |
| `mpi` | `env/mpis/<name>-<version>-<compiler>` | MPI implementations |
| `vendor` | `env/vendors/<name>-<version>` | Vendor SDKs |
| `external` | (configured in `config.yaml`) | System-provided packages |
| `abstract` | Not installed directly | Interface to concrete packages (see below) |

### `source`

Describes how Kez fetches the source code or prebuilt binaries.

| Source type | Description |
|---|---|
| `tarball` | `.tar.gz`, `.tar.xz`, `.tar.bz2`, `.tar.zst`, `.tgz`, `.tbz2`, `.tbz`, `.tar` archives |
| `git` | Git repository (uses `tag` field) |
| `script` | Self-contained installer script |
| `zip` | `.zip` archives |
| `pypi` | Python distribution release metadata; installation is handled by uv |

```yaml
source:
  type: git | tarball | zip | script | pypi
  url: <repository_or_download_url>          # Used for git repos, or as fallback URL
  cache_key: <source_cache_key>              # Optional template, without .tar.gz
  releases:
    - version: <release_version>
      url: <release_specific_url>            # Overrides top-level url for tarball/zip/script
      tag: <release_tag>                     # Used if type is `git`
```

For `script` type, `url` is optional — the script logic goes in `preprocessing`/`postprocessing`.
For `pypi`, omit all URLs and tags; each release contains only its `version`.

Downloaded source trees are cached as `<package>-<version>.tar.gz` by default.
For archives that vary by configuration, set `cache_key` to a filename template
including every relevant variant. For example, NVIDIA HPC Benchmarks uses
`nvidia-hpc-benchmarks-${nvidia-hpc-benchmarks.version}-${mpi.family}-${kez.arch.nvidia-hpc-benchmarks}`
to keep its MPI families and architectures separate. Both cache reads and writes
use the resolved key. It must be non-empty and contain no directory components.
This setting does not apply to Python distributions or local source directories.

For `git` sources, releases whose `version` is exactly `main` or `master` always
fetch fresh sources. Kez ignores existing source-cache archives and writes no
new archive for these versions, even when `cache_key` is set. These names refer
to moving development branches, so caching them could reuse an outdated source
snapshot. Other Git release versions keep the normal cache behavior.

### `dependencies`

A YAML list of package dependencies. Each entry is a scalar string.
To add version constraints, append an `@` followed by a comma-separated
list of constraint expressions after the package name.

The `@` character is reserved for this purpose and **must not** appear
in package names.

```yaml
dependencies:
  - zlib                          # No constraint — latest version is used
  - hdf5                          # No constraint
  - scotch@<7.0.0                 # Must be strictly below 7.0.0
  - boost@>=1.80,<1.86            # Multiple constraints are ANDed together
```

Supported constraint operators:

| Operator | Meaning |
|----------|---------|
| `>=`     | Greater than or equal |
| `>`      | Strictly greater |
| `<=`     | Less than or equal |
| `<`      | Strictly less |
| `==`     | Exactly equal |

When constraints are present, Kez automatically discovers the available
versions of the dependency (from version-range files and source releases
in its recipe), filters them against the constraints, and selects the
latest matching version as the default. Users can still override the
version in their `config.yaml` via the `kez` map.

### `toolchain`

| Toolchain | Behaviour |
|---|---|
| `autotools` | Generates `./configure` commands with `--`-prefixed options |
| `cmake` | Generates `cmake ..` commands with `-D`-prefixed options |
| `meson` | Generates `meson setup build` commands with `-D`-prefixed options |
| `make` | Plain `make`; options are injected as environment variables |
| `python` | Installs a PyPI distribution into the environment's shared virtual environment |
| _(none)_ | No standard build-system wrappers; use `preprocessing`/`postprocessing` |

Python distributions are ordinary Kez packages. Their recipe must use
`toolchain: python`, a `pypi` source, and must not contain a `build` section.
The Python interpreter is added as an implicit dependency, although recipes
should declare it explicitly when they need a version constraint:

```yaml
# database/numpy/latest.yaml
recipe:
  name: numpy
  type: package
  toolchain: python
  source:
    type: pypi
    releases:
      - version: 2.4.4
  dependencies:
    - python@>=3.11
```

Consumers use the normal dependency syntax:

```yaml
dependencies:
  - numpy
```

Kez converts the resolved Python package nodes to exact requirements such as
`numpy==2.4.4` and merges them with Python packages saved by earlier incremental
installs. uv compiles the complete transitive set into
`<environment>/.kez-python/resolved.txt`, then synchronizes a fresh
`<environment>/.venv` from that lock. Dependent native package builds start only
after synchronization succeeds.

After a Python-aware native package is installed, Kez detects
`<package>/lib{,64}/python*/site-packages` directories and registers them in
the venv with a managed `.pth` file. All Python-aware package commands run with
the venv at the front of `PATH` and `VIRTUAL_ENV` set. Recipes should prefer
`${python.executable}` over an unqualified `python` command.

The shared venv is owned by Kez and does not contain pip by default. Package
recipes must express PyPI dependencies through `toolchain: python` instead of
mutating the venv directly.

Abstract and external packages do not have a toolchain. Vendor packages using a
`script` source type also typically have no toolchain — their installation logic
goes in `preprocessing`/`postprocessing`.

For packages with no toolchain, configuration instructions are only generated
when `build.configurations.command` is explicitly set. If the `command` field
is absent, the configuration options and environment variables are still
available for **templating** (e.g. `${pkg.config.*}`, `${pkg.env.*}`), but no
shell commands are emitted for that configuration block. This is useful for
packages like `intel-oneapi-mkl` that declare configurable options exclusively
for dependent packages to reference via the template system.

> **Stages follow the same rule.** For packages with no toolchain, stages
> produce commands only when they carry their own `configurations.command`
> (see [`stages`](#stages) below). Stages without a `configurations` block
> — or with a `configurations` block that lacks an explicit `command` — are
> silently dropped because there is no toolchain default to fall back on.

### `overrides`

Modifies build parameters of dependencies. Defined in the schema but not currently
used by any package in the database. The `target` can be any template variable.

```yaml
overrides:
  - condition: <condition>
    target: <template_variable>
    action: append | prepend | set    # default: set
    value: <value>
```

### `build`

#### `configurations`

```yaml
configurations:
  command: <configuration_command>          # Overrides the default build command (rare)
  environment:
    - <environment_variable_definition>
  options:
    - <option_definition>
```

The `command` field overrides the build command for the toolchain entirely.
Used by a few packages with custom build systems (e.g., `boost` uses `./b2`,
`openfoam` sources a setup script before building).

If `configurations` is empty (`{}`), the toolchain default is used with no
custom options or environment variables.

For packages with **no** `toolchain` field, the `command` is **required** to
generate any configuration instructions. When absent, the configuration's
options and environment variables are still computed for template resolution
(e.g. `${pkg.config.*}`, `${pkg.env.*}`), but no shell commands are emitted.
This allows packages to expose configurable properties to dependents without
producing a configure step.

#### `stages`

```yaml
stages:
  - target: <make_target>
    multithreaded: true | false        # default: true
    configurations: <configurations_list>
  - ...
```

A `target` of `~` (null) means the default target.

##### Stage commands depend on the toolchain

For **toolchain-backed packages** (`autotools`, `cmake`, `make`), each stage
produces a command using the toolchain's default, optionally overridden by
the stage's `configurations.command`:

| Toolchain | Default for stage (null target) | Default for install target |
|---|---|---|
| `autotools` | `make -j{N}` | `make install` |
| `cmake` | `cmake --build build --parallel {N}` | `cmake --install build` |
| `make` | `make -j{N}` | `make install` |

For packages **with no toolchain** (generic), `default_stage_command()` returns
nothing — stages produce commands **only** when they carry an explicit
`configurations.command`:

```yaml
# Generic package: stage produces no command without explicit command
stages:
  - target:
  - target: install

# Generic package: stage works with explicit command
stages:
  - target:
    configurations:
      command: make -j${kez.arch.cores}
  - target: install
    configurations:
      command: make install
```

Stages that produce no commands are **silently dropped** during user-config
generation — they do not appear in the generated YAML and are never executed.
This applies to all packages, not just generic ones.

> **Rule of thumb:** If a stage has no `configurations` block at all, it is
> discarded. If it has a `configurations` block but no `command`, the
> configuration's options and environment variables are still computed for
> template resolution (e.g. `${pkg.config.*}`, `${pkg.env.*}`), but no shell
> command is emitted for the stage unless a toolchain default exists or the
> `command` is explicitly set.

Some packages have no `stages` at all, only `preprocessing`/`postprocessing`.
This is common for binary installers that copy prebuilt files rather than
compiling from source (e.g., `cmake`, `cuda`, `nodejs`), and for generic
packages that handle all the work through the top-level `configurations`
command or `preprocessing`/`postprocessing`.

#### `environment`

```yaml
environment:
  - name: <variable_name>
    description: <variable_description>
    user_configurable: true | false    # default: false
    default: <value>
    conditions: <conditions_block>
```

#### `options`

```yaml
options:
  - name: <option_name>                # stable lowercase-hyphenated key, e.g. shared
    description: <option_description>
    user_configurable: true | false    # default: false
    enabled:
      default: true | false
      conditions: <conditions_block>
    enabled_format: <format_string>    # e.g., "enable-feature" — default: <option_name>
    disabled_format: <format_string>   # e.g., "disable-feature" — default: empty (skip flag)
    requires: [<dependency_name>]
    enabled_value:
      default: <value>
      conditions: <conditions_block>
    disabled_value:
      default: <value>
      conditions: <conditions_block>
```

**Option names and native flags:**

Use stable, toolchain-independent names in `name`: `shared`, `cxx`, `fortran`,
`mpi`, `openmp`, `tests`, `c-flags`, etc. Equivalent features must use the same
name across recipe versions and packages. Put native flag names in
`enabled_format` and `disabled_format`; conditions and user overrides refer to
the stable name. See [Option Naming](option-names.md) for the convention and migration notes.

Toolchain prefixes are applied to the selected **format**, falling back to `name`
only when `enabled_format` is absent:

| Toolchain | Prefix added | Example |
|---|---|---|
| Autotools | `--` | `name: mpi`, `enabled_format: enable-mpi` → `--enable-mpi` |
| CMake | `-D` | `name: shared`, `enabled_format: BUILD_SHARED_LIBS` → `-DBUILD_SHARED_LIBS` |
| Meson | `-D` | `name: c-flags`, `enabled_format: c_args` → `-Dc_args=...` |
| Make / _(none)_ | (none) | `name: c-flags`, `enabled_format: CFLAGS` → `CFLAGS=...` |

Existing leading prefixes in option names are accepted for custom commands and
backward compatibility. The user-config generator supplies standard toolchain options
(install prefix, compilers, language flags, linker flags) when the database does not
declare them; a database option with the same logical name takes precedence.

#### `conditions`

```yaml
conditions:
  - condition: <condition_expression>
    action: append | prepend | set    # default: set
    value: <value>
```

Conditions are evaluated top-to-bottom. The value of the first `set` action whose
condition matches is used. Actions `append` and `prepend` modify the value from previous
matching conditions.

When a condition compares an option's selected value, templates in that value
are resolved before comparison. An internal option with default `${mpi.family}`
can therefore be tested with `<package>.config.mpi-family true mpich`.

**Condition syntax (EBNF):**

```ebnf
condition =
    "environment" <variable> |
    <option> <enabled> [<enabled_value>] |
    <option> <disabled> [<disabled_value>] |
    "version" <self.version><op><version>[,<op><version>] |
    <condition> && <condition> |
    <condition> || <condition> |
    "not" <condition> |
    "(" <condition> ")" |
    true | false
```

### `properties`

```yaml
properties:
  parent: <parent_package>              # For submodules of vendor packages
  prefix: <custom_prefix>               # Overrides the default package prefix
  c: <c_compiler>                       # For compiler or mpi types
  cxx: <cxx_compiler>                   # For compiler or mpi types
  fort: <fortran_compiler>              # For compiler or mpi types
  family: openmpi | mpich               # For mpi types
  mod: ${package.prefix}/lib            # MPI Fortran module directory; provider-specific
  runtime_kind: gnu | clang | nvhpc | intel  # Compiler providers; enables private wrappers
  runtime_policy: vendor               # Prebuilt compilers can retain host tools like vendor SDKs
  runtime_skip_foreign: true            # Vendor policy only; report/preserve optional foreign assets
  runtime_libraries: ${dependency.lib}/libexample.so.1  # Vendor-owned copies; semicolon-separated
  build_compiler: nvhpc-compilers       # Required compiler, also declared in dependencies
  fortran_modules: ${dependency.include}/example.mod  # Required module files; semicolon-separated
  omp_flags: <omp_flags>                # For compiler or mpi types
  include: ${package.prefix}/include
  lib: ${package.prefix}/lib
  libs:
    default: <default_libs>
    conditions:
      - condition: <condition>
        value: <libs_value>
```

`parent` marks a submodule of a vendor package: a component whose install prefix
lives inside the parent's tree and which carries no source of its own (for
example `intel-oneapi-compilers`, whose prefix is `${intel-oneapi.prefix}/compiler/latest`).
A submodule is never installed on its own: requesting it with `kez install`
installs the parent package instead, at the parent's version.

`build_compiler` selects a required compiler dependency instead of the global
default. The generated `compiler` field uses that dependency's resolved release
(or its vendor parent's release). Edited configurations must retain the required
compiler family. SPUMA uses this to require NVHPC for its NVIDIA backend.

`fortran_modules` declares the dependency module files a configuration consumes.
Before its build command, Kez compiles an import of each file with that
configuration's `fortran-compiler` option, including an MPI wrapper when selected.
The check runs after dependencies complete and reports missing or unreadable
modules. Conditional properties can disable it with an empty value. Custom build
commands can declare a hidden `fortran-compiler` option with `enabled_format: ''`.
Module checks do not prove calling conventions, integer sizes, or every ABI flag.

`runtime_kind: clang` supports LLVM and AOCC's `clang`, `clang++` and `flang`
drivers with bootstrap GCC support, the private sysroot and Kez's GNU linker.
Prebuilt compilers can set `runtime_policy: vendor` while retaining their
`compiler` package type and installation in `env/compilers`. Their standalone
tools are preserved and native exported libraries are normalized and audited.
`runtime_skip_foreign: true` additionally preserves and reports bundled foreign
assets, such as AOCC's optional 32-bit runtimes; native ABI errors remain fatal.

For vendor packages, `runtime_libraries` lists source-built dependency libraries
to copy into the shared SDK's `lib` directory during runtime finalization.
Separate paths with semicolons. Each file must be a native shared library with
a SONAME under a declared Kez root; glibc and GNU compiler runtimes are excluded.
The finalizer creates relative aliases and SDK-local RUNPATHs without changing
the source files or binding the SDK to an application environment. Declare the
source package in `dependencies` as usual. This also runs when another package
reuses an installed SDK. See the [runtime contract](../developer/system-stack.md#runtime-contract)
for the ABI boundaries between Kez and imported libraries.

`include` and `lib` contain paths, not compiler flags. The parser derives
`${package.incflags}` and `${package.ldflags}` from them. `${package.ldflags}`
uses the linker-driver syntax required by the package's selected compiler.
Explicit `incflags` or `ldflags` properties override the derived form.

MPI recipes declare `family` as `openmpi` or `mpich`. This describes the MPI
implementation family independently of the package name: `openmpi` declares
`family: openmpi`, while `mvapich` declares `family: mpich`. Dependents can use
`${mpi.family}` in build option values and source URLs to select a configuration
or binary archive automatically through the selected `mpi` implementation.
For example, `https://example.org/tool-${tool.version}-${mpi.family}.tar.gz`
selects the archive for the chosen family. Include `${mpi.family}` in
`source.cache_key` when those archives contain different sources or binaries.

MKL maps the `mpich` family to its `intelmpi` BLACS library suffix automatically;
its BLAS/LAPACK interface does not require an MPI selection. OpenFOAM and SPUMA
select `SYSTEMOPENMPI` for the `openmpi` family and the generic `SYSTEMMPI`
configuration with explicit include/link flags for the `mpich` family.

Vendor compilers use the bootstrap GCC for GNU headers and support files. A
package needing newer GNU shared libraries should depend on `gcc` with a version
constraint, for example `gcc@>=13.2.0`. The full compiler and its build dependencies
install in the `compilers` environment. Existing compiler installations are reused;
otherwise GCC is built with the bootstrap toolchain before its consumers run.
Consumers use that compiler's runtime libraries by default. The generated user
configuration exposes `gcc_runtime: auto` alongside `compiler`; users can select
`system`, `gcc@VERSION`, or an absolute installed GCC prefix for compilation.
This does not change SDK installation dependencies or install another compiler.
One application environment must use a single GNU runtime provider. The renderer
exports the resolved choice to installed compiler launchers without modifying
shared compiler configurations.

Version references support `${pkg.version}`, `${pkg.version.major}` and
`${pkg.version.minor}`. The latter two select the first and second dot-separated
components; requesting a minor component from an undotted version is an error.
For example, oneAPI release `2026.1.0.192` uses
`${intel-oneapi.version.major}.${intel-oneapi.version.minor}` to locate its
unified `2026.1/lib` directory.

For Autotools and CMake configurations, raw include/library paths from selected
dependencies are written to generated compile/link options automatically. Linker/RPATH
syntax is selected from the package's configured compiler (`-Wl,...` for GNU-compatible
drivers, `-Xlinker ...` for NVIDIA).


## Abstract Package Format

Abstract packages serve as interfaces that redirect to concrete implementations.
They live in the same database directory structure.

```yaml
recipe:
  name: <abstract_package_name>
  description: <abstract_package_description>
  type: abstract
  implementations:
    - <concrete_package_1>
    - <concrete_package_2>
```

Abstract packages typically have no `source`, `build`, `dependencies`, or `properties`
sections. The concrete packages define their properties under the abstract package name
to provide a unified interface.

### Property Namespace Sharing

Concrete implementations of an abstract package declare their properties under
simple names (e.g. `c`, `cxx`, `fort`), and the template system resolves
abstract-name references (e.g. `${mpi.c}`) by first mapping the abstract name
to its concrete implementation, then looking up the simple property on that
config. This convention provides a stable, unified property namespace for
dependents regardless of which implementation is selected.

For example, the abstract `mpi` package is implemented by `openmpi` and `mpich`.
Template resolution works as follows:

| Template reference | When `mpi→openmpi` | When `mpi→mpich` |
|---|---|---|
| `${mpi.c}` | `${openmpi.prefix}/bin/mpicc` | `${mpich.prefix}/bin/mpicc` |
| `${mpi.cxx}` | `${openmpi.prefix}/bin/mpicxx` | `${mpich.prefix}/bin/mpicxx` |
| `${mpi.family}` | `openmpi` | `mpich` |

A recipe that depends on `mpi` can reference `${mpi.cxx}` and the template
resolver will redirect to the selected concrete package's property —
no recipe needs to know whether `openmpi` or `mpich` was chosen.

This convention is not enforced by the parser but is critical for correct
template resolution across different implementations.

### The `.use-<concrete>` Mechanism

When a user configuration is parsed and an abstract package is resolved to a
concrete implementation, the system auto-generates boolean named option states
with the pattern `<abstract_name>.use-<concrete_name>` for every implementation
of each abstract package. These states are injected into the option state and
can be used in condition expressions.

For example, when `mpi` is resolved to `openmpi` via
`recipe.abstract_packages: { mpi: openmpi }`, the parser creates:

| Property | Value |
|---|---|
| `mpi.use-openmpi` | `true` |
| `mpi.use-mpich` | `false` |
| `mpi.use-intel-oneapi-mpi` | `false` |
| _(...and so on for each implementation)_ |

These properties enable conditional configuration based on the chosen
implementation:

```yaml
conditions:
  - condition: ${mpi.use-mpich} true
    action: set
    value: -DMPICH_FOUND
```

### Selection

When generating a user configuration interactively (the default for `kez uconf`
and package-based `kez install`), the system prompts the user to choose a
concrete implementation for each abstract package from its `implementations`
list.

When generating with `--silence`, both `kez uconf` and package-based
`kez install` use the advisor lookup table
(`src/dependency_resolver/advisor.cpp`) for automatic selection based on the
target architecture:

```yaml
# heuristics/advice.yaml
advice:
  blas:
    x86_64: intel-oneapi-mkl
    arm64: nvpl
  mpi:
    x86_64: openmpi
    arm64: openmpi
```

### Selection Validation

The parser validates the user's selections against the database. If
`recipe.abstract_packages` contains an entry where the value is not a valid
implementation of the abstract package, parsing terminates with:
`'<implementation>' does not implement abstract package '<abstract_name>'`

See [Abstract Package Resolution](user-config-format.md#abstract-package-resolution)
in the User Configuration Format for how this interacts with user-editable configs.


## Configuration Guidelines

1. **Use a field only if it is necessary.** Omit optional sections that are not needed.
2. **Use default values.** Skip `conditions` if the default value suffices.
3. **Use conditions wisely.** Within a package, conditions must only depend on entries
   defined earlier in the same package. Conditions in `build` must not depend on
   non-leaf `properties` entries.
4. **Keep it simple.** Avoid unnecessary complexity.
5. **Write descriptions.** Every description field helps users understand the purpose
   of a configuration item.

## Notes

- **YAML anchors** (`&name` / `*name`) may be used within a recipe to reuse the same
  configuration block across multiple stages. See `database/ascot5/latest.yaml` for an
  example.
- **The `recipe:` root key** distinguishes database files from user configuration files,
  which use a `kez:` root key. Archived example configurations in `archive/` use the
  `kez:` format — see [User Configuration Format](user-config-format.md) for details.
