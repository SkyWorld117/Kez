# Architecture

This document describes Kez's internal architecture from a developer's perspective.

## Pipeline Overview

Kez processes packages through a five-stage pipeline:

```
1. Parse       →  2. Resolve    →  3. Generate    →  4. Parse      →  5. Execute
Database YAML      Dependencies     User Config        User Config      Shell Plan
                                       YAML               YAML
```

1. **Parse**: Read package metadata from the `database/` YAML files.
2. **Resolve**: Build a dependency DAG and determine build order (reversed topological sort).
3. **Generate**: Produce a user-configurable YAML file from the resolved dependencies.
4. **Parse**: Read the user YAML and produce a dependency-ordered `BashCommandPlan`.
5. **Execute**: Run the generated bash commands via `scripts/install.sh`.

The executor holds exclusive locks on the target environment and every shared
state prefix in its plan. A competing installer exits before modifying package
state or working files. Forced rebuilds remove success markers for the entire
rebuild plan before execution, so failed prerequisites cannot leave dependent
packages marked as successfully rebuilt.

Version overrides apply to roots and transitive dependencies. Edited user configurations
are checked against selected recipes' required edges and version constraints before
commands are generated. Rebuilds regenerate their configuration and apply --config
overrides; --read supplies an editable configuration explicitly.

Version selection searches candidate recipes and backtracks when their transitive
requirements conflict. Only selected recipes contribute constraints, so an older
compatible recipe is not rejected because of its latest recipe's dependencies.

Source cache filenames include the resolved source type, URL and Git reference
in addition to any recipe cache key. `tools/source_cache.sh` locks each cache
entry, publishes complete archives by atomic rename, and discards invalid entries
before the generated plan fetches a replacement. Cache identities are metadata
fingerprints, not download authentication checksums.

Successful package nodes record build inputs, commands and dependency edges under
`.kez/installed/`. Build identities include dependency identities and exclude
transient cache choices. Normal installations rebuild changed identities and
invalidate stale success markers before execution. Failed rebuilds retain package
names in these records so a retry can regenerate configuration and apply new
settings even after its success markers have been cleared. Legacy package names
are captured before invalidation as well. Saved commands and configuration values
remain diagnostic metadata.

Parsed database configurations retain an independent YAML document snapshot.
Build provenance uses that snapshot, keeping recorded inputs consistent with the
typed recipe used to render commands. The command renderer records the source
command range during its first pass; provenance excludes that range by position.
It does not regenerate source commands or remove build commands by string matching.

When any plan entry requires Python, the executor inserts one internal
`.kez-python-environment` node. It depends on the plan's `python` package and
uses `scripts/python_env.sh` to turn every `Toolchain::Python` plan node into an
exact distribution requirement. Requirements from the current plan are merged
with Python package nodes saved by earlier incremental installs. The complete
set is installed in one fresh-venv transaction before those nodes and their
native dependents are released. uv first compiles the transitive requirements
into a lock, then synchronizes the fresh venv from that lock. This prevents
concurrent environment writers and keeps removed distributions from lingering.
Downloads are cached in `<environment>/.tmp/uv-cache`. Native package
`site-packages` directories are registered through managed `.pth` files after
each package finishes.

Steps 1–4 are handled by the C++ backend. Step 5 is handled by the bash frontend.

## Component Map

### `src/cmdline_parser/`

Parses command-line configuration overrides (`-c` flags). Two files:
- `cmdline_parser.cpp` — parses `KEY=VALUE` pairs into an internal structure
- `traverse.cpp` — walks a YAML node tree and applies the parsed overrides

### `src/database/`

The database subsystem parses and caches the package YAML files. It is the entry point
for all metadata about packages.

| File | Responsibility |
|---|---|
| `build_parser.cpp` | Parses `build` section (configurations, stages, environment, options, conditions) |
| `condition_parser.cpp` | Parses condition expressions using EBNF grammar |
| `config.cpp` | Configuration data structures and in-memory cache |
| `config_parser.cpp` | Orchestrates all sub-parsers for a single recipe |
| `config_selector.cpp` | Selects the best-matching configuration variant |
| `database.cpp` | Top-level database caching layer |
| `parser_utils.cpp` | Shared parsing helpers |
| `source_parser.cpp` | Parses `source` definitions (git, tarball, script, PyPI) |

### `src/dependency_resolver/`

Builds a dependency graph and determines the installation order.

| File | Responsibility |
|---|---|
| `advisor.cpp` | Lookup table for default implementations (e.g., `blas` → `intel-oneapi-mkl` on x86_64) |
| `optional_dependencies.cpp` | Handles optional dependency selection |
| `requirements.cpp` | Evaluates dependency requirements |
| `resolve_dependencies.cpp` | Dependency DAG construction and resolution |
| `toposort.cpp` | Reversed topological sort for build ordering |

### `src/uconf_generator/`

Transforms resolved dependencies into a user-editable YAML file.

| File | Responsibility |
|---|---|
| `config_transformer.cpp` | Transforms parsed database configs into user-configurable YAML |
| `configurations_filter.cpp` | Filters configurations by toolchain |
| `environment_filter.cpp` | Filters environment variables for the user config |
| `options_filter.cpp` | Filters build options for the user config |
| `stages_filter.cpp` | Filters build stages for the user config |
| `uconf_generator.cpp` | Orchestrates the full generation process |

### `src/uconf_parser/`

Parses user configuration YAML into an executable bash command plan.

| File | Responsibility |
|---|---|
| `source_commands.cpp` | Generates bash commands for source download and unpack |
| `command_renderer.cpp` | Renders package commands and captures source-command boundaries |
| `build_provenance.cpp` | Records recipe inputs, build commands, and dependency identities |
| `template_resolver.cpp` | Multi-pass `${}` template variable resolver |
| `user_config_parser.cpp` | Main parser: user YAML → `BashCommandPlan` |

### `src/factory/`

Batch build and profiling for multiple configurations.

| File | Responsibility |
|---|---|
| `factory.cpp` | Parses factory config, wraps targets with launchers/schedulers |

### `src/rebuild/`

Computes the transitive closure of dependents for targeted rebuilds.

| File | Responsibility |
|---|---|
| `rebuild.cpp` | Loads installed packages, builds dependents map, computes rebuild sets, filters plans |

### `src/cli/`

Command-line interface, implemented with lightweight manual argument parsing.

| File | Responsibility |
|---|---|
| `cli.cpp` | Command dispatcher, including `kez tui` |
| `environment.cpp` | `env`, `compiler`, `mpi`, `vendor` commands |
| `factory.cpp` | `factory` commands |
| `init.cpp` | `init` and `update` commands |
| `install.cpp` | `install` and `utilities` commands |
| `packages.cpp` | `info`, `uconf`, `dbcheck` commands |
| `cli_utils.cpp` | Shared utilities: path resolution, environment activation, etc. |
| `bash_completion.cpp` | Bash completion logic (used by `kez_completion` binary) |

### `src/tui/`

The C++ terminal interface shares the configuration generator, resolver and CLI
command handlers. `tui.cpp` renders the `:env`, `:pkg`, `:builds` and
`:settings` workspaces. `model.cpp` provides command parsing, shared Vim alias
resolution and completion, editable YAML fields,
configuration field edits and Unicode cell measurement. It keeps one transient
configuration for the current operation; changing targets or issuing a new
package command clears it. Environment/package commands reread the filesystem
and default compiler settings. The optional application target starts from `--env`
or a valid `KEZ_ACTIVE_ENV`; startup otherwise leaves it empty.
`:unuse` or `:use` without arguments clears the target and current configuration.
Compiler, MPI and vendor roots use shared prefixes with no application target;
regular application roots still require one before planning. There is no per-environment
draft store or session persistence. `presentation.cpp` composes
shaded surfaces, Unicode rules, selections and the command bar, then encodes
trusted semantic styles for truecolor, 256-color, 16-color or monochrome output.
`theme.cpp` provides the bundled light/dark palettes and atomic appearance
preferences under `settings.tui` in the existing Kez configuration. `:settings`
applies these independently of installation inputs. See [TUI themes](tui-themes.md).
`selection.cpp` enumerates releases across all recipes, recorded compiler and vendor
installations, complete GNU runtime installations, and abstract-package implementations.
The controller presents these in a compact selection picker over the current
field, with navigation, paging and substring filtering. The highlighted value shares
the field's row and value column; other choices scroll above and below it. The renderer
preserves the configuration behind it, caps the popup at eight choices, reduces its
height near screen and list edges, and preserves terminal-cell boundaries for wide
or combining glyphs. Command input and navigation hints remain outside the popup. Selecting a
version or provider regenerates the graph;
selecting a compiler or runtime updates the current configuration and invalidates its
reviewed plan. Cancellation and unchanged selections preserve the plan. Imported scalar
values remain available as current choices, and ordinary options retain text editing.
The help guide uses semantic text runs with boxed sections and word-wrapped,
aligned key/description columns. Wide layouts stack each column independently;
outer padding stays fixed as content scrolls. Only box titles use bold text.
Border and title cells inherit the parent's surface, while interior cells carry
the pane fill. This separates the styles of the frame, title and content, as in
[Ratatui's block styling](https://docs.rs/ratatui/latest/ratatui/widgets/struct.Block.html#styling)
and [Textual's inner/outer border styles](https://github.com/Textualize/textual/blob/main/src/textual/_border.py).
Content is sanitized before encoding. `terminal.cpp` owns termios, the
alternate screen, key decoding and signal-safe shutdown notifications.

`jobs.cpp` isolates backend operations in child process groups with redirected
output. Backend errors retain the normal fatal-error policy while the parent
terminal remains usable. Builds use immutable operation inputs; review
is invalidated when configuration changes or filesystem data is refreshed.
Monotonic revision numbers prevent an old worker's result from populating a new
configuration. Work remains attached to the TUI process and is cancelled on
quit, hangup or termination. Internal files live in a private temporary directory
and are removed on exit, including fatal exits; cleanup belongs to the parent
PID so forked workers cannot remove its files. Only an explicit `:write` exports
a configuration. There are no additional terminal-library dependencies.

Install jobs provide `KEZ_TUI_PROGRESS`, a private snapshot file beside the job
log. The Bash executor atomically publishes scheduler states and completed
command counts when work starts, periodically while it runs, and after scheduling
finishes. Its format is `kez-progress-v1` followed by package name, state, completed
count and total count for each package; every field, including the header, ends
with NUL. This handles names independently of whitespace and keeps animation
frames out of logs. Normal CLI output is unchanged when the variable is absent.
`build_output.cpp` validates snapshots, reconciles unfinished states after job
failure or cancellation, and composes themed bars and wrapped severity-colored
logs. The parent refreshes active jobs at 100-ms intervals and owns all animation.

Explicit provider selections are passed to the resolver for each generation;
they are validated against the abstract recipe and never rewrite architecture advice.

### `src/utils/`

Shared utility functions.

| File | Responsibility |
|---|---|
| `bash_utils.cpp` | Shell quoting, env var helpers |
| `file_utils.cpp` | Filesystem operations |
| `string_utils.cpp` | String splitting, trimming, joining |
| `terminal_ui.cpp` | Raw-terminal single/multiple selection controls |
| `yaml_utils.cpp` | YAML serialization helpers |
| `colored_io/` | Colored terminal output (info/success/warning/error) |

### `bash_completion_main.cpp`

Entry point for the `kez_completion` binary that provides bash completion.

## Code Layout

```
include/          # C++ headers, mirroring src/ structure
src/              # C++ source files
tests/            # Googletest-based unit tests
scripts/          # Bash scripts (init.sh, install.sh, python_env.sh, gen_modulefile.sh)
main.sh           # Bash wrapper — intercepts env/compiler/mpi/factory commands
setup-env.sh      # Environment setup — sources main.sh, configures PATH
completion.bash   # Bash completion registration
manifest.yaml     # Project metadata, dependency versions, system stack, paths
```

## `KEZ_WORKDIR` Layout

```
$KEZ_WORKDIR
├── config.yaml
├── env
    ├── system           # Core toolchain (built by kez init)
    ├── utilities        # Shared utility packages
    ├── compilers        # Compiler installations (gcc-x.x.x, llvm-x.x.x)
    ├── mpis             # MPI installations (openmpi-x.x.x-gcc-x.x.x)
    ├── vendors          # Vendor SDKs (nvhpc-x.x, oneapi-x.x.x.x)
    └── applications     # User application environments
├── factories            # Factory directories
├── modulefiles          # Tcl modulefiles for environment-modules integration
└── .cache               # Cache directory
```

Paths are configured in `manifest.yaml` under the `paths` key and resolved relative to
`$KEZ_WORKDIR`. The `config.yaml` at the root controls build settings and external
package locations.

An application environment that uses Python additionally contains `.venv/`
and `.kez-python/`. The former is the runtime virtual environment; the latter
stores the base-interpreter signature, per-package declarations, the combined
requirements, and the transitive lock generated by `uv pip compile`.

## `manifest.yaml`

The `manifest.yaml` file at the project root centralizes key metadata:

```yaml
project:
    name: Kez
    abbrev: kez
    version: dev

dependencies:
    patchelf: latest
    googletest: latest
    yaml-cpp: latest
    yq: latest

system-stack:
    gmp: latest
    mpfr: latest
    mpc: latest
    isl: latest
    zlib: latest
    xz: latest
    lz4: latest
    zstd: latest
    binutils: latest
    gcc: 11.5.0
    elfutils: latest
    m4: latest
    autoconf: latest
    automake: latest
    libtool: latest
    make: latest
    rust: latest
    cmake: latest
    perl: latest
    git: latest

paths:
    environment: env
    system: env/system
    utilities: env/utilities
    compilers: env/compilers
    mpis: env/mpis
    vendors: env/vendors
    applications: env/applications
    cache: .cache
    factories: factories
    modulefiles: modulefiles
```

This manifest drives `setup-env.sh` path resolution and `scripts/init.sh` package ordering.
