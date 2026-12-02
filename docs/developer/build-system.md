# Build System

Kez uses GNU Make as its build system.

## Building Kez

### Prerequisites

Set up the build environment before compiling:

```bash
source setup-env.sh
```

Set `KEZ_WORKDIR` before sourcing the script. It loads `KEZ_HOME`, `KEZ_NPROC`
and `KEZ_NJOBS`, and adds the installed system toolchain to `PATH`.

### System toolchain

Kez builds against the private toolchain installed by `kez init` or
`kez image deploy`. See [System Stack](system-stack.md) for the bootstrap
flow and the files to modify. See the [image user guide](../user/system-images.md)
for packing and deployment commands.

```bash
make -j "$KEZ_NPROC"
```

### Make Targets

| Target | Description |
|---|---|
| `all` (default) | Build `libkez.a`, `kez`, `kez_runtime`, `kez_completion`, and print helpers |
| `bin/kez` | Build only the `kez` CLI binary |
| `runtime-tool` | Build the static C++ ELF runtime helper |
| `test` | Build and run the test suite |
| `clean` | Remove build artifacts (`obj/`, `bin/`, `lib/`) |

### Build Artifacts

| Artifact | Path | Description |
|---|---|---|
| Static library | `lib/libkez.a` | Core library (parser, resolver, database, utils) |
| CLI binary | `bin/kez` | Main `kez` command |
| Runtime binary | `bin/kez_runtime` | Static ELF inspection, patching and audit tool |
| Completion binary | `bin/kez_completion` | Bash completion helper |
| Test binary | `bin/kez_tests` | Unit test runner |
| Print helper | `bin/kez_print` | Colored output tool (takes type: info/warning/error/success) |

### Compile Options

The Makefile respects the standard variables:

```bash
make CXX=g++ CXXFLAGS="-O3 -flto"   # Production build (default)
make CXXFLAGS="-g -O0 -DDEBUG"      # Debug build
make -j$(nproc)                      # Parallel build
```

## Test Suite

Kez uses [Google Test](https://github.com/google/googletest) for C++ unit tests.

```bash
# Build and run all tests
make test

# Run tests manually (after building)
./bin/kez_tests
```

### Test Files

| Test | What it covers |
|---|---|
| `uconf_parser_test.cpp` | User config YAML parsing and BashCommandPlan generation |
| `uconf_generator_test.cpp` | User config YAML generation from resolved dependencies |
| `dependency_resolver_test.cpp` | Dependency DAG construction and topological sort |
| `database_test.cpp` | Database caching and config parsing |
| `cmdline_parser_test.cpp` | Command-line override parsing |
| `bash_completion_test.cpp` | Bash completion logic |
| `rebuild_test.cpp` | Rebuild set computation and plan filtering |
| `factory_test.cpp` | Factory config parsing |
| `utils_test.cpp` | Utility functions |
| `cli_argparse_test.cpp` | Argument parsing for CLI commands |
| `cli_commands_test.cpp` | Install, factory, and packages command logic |
| `cli_utils_test.cpp` | CLI utility functions |
| `tui_test.cpp` | Commands, transient configuration, scratch cleanup, and pseudoterminal workflows |
| `runtime_test.cpp` | ELF metadata, runtime policy and environment identity |
| `runtime_integration_test.cpp` | Runtime closure enforcement and vendor ABI boundaries |
| `image_test.cpp` | System preparation and relocation with the static helper |
| `image_command_test.cpp` | Image command validation and bootstrap-independent dispatch |

## Code Formatting

Kez uses `clang-format` (Google style with customizations) and `pre-commit` hooks
to enforce consistent formatting.

```bash
# Install pre-commit as an isolated tool
uv tool install pre-commit

# Install the git hooks
pre-commit install

# (Optional) Run on all files
pre-commit run --all-files
```

The configuration is in `.clang-format` and `.pre-commit-config.yaml`.

Formatting is checked automatically before each commit. If your code doesn't match,
the hook will reformat it. Stage the changes and commit again.

## LSP Support

A helper script generates `compile_commands.json` for clangd and other LSP clients:

```bash
python generate_compile_commands.py
```

This parses `make --dry-run` output to produce the compilation database.

## Coding Style

- Use a **function-heavy C-style** approach in C++ code. Avoid complex classes unless
  there is a clear benefit.
- Standard C++ containers (`std::vector`, `std::map`, etc.) are acceptable.
- **No exceptions.** The program terminates immediately with `exit(EXIT_FAILURE)` on
  any error. Use `ERROR()` from `colored_io.hpp` for error reporting.
- Generic utilities go in `include/utils/` and `src/utils/`. Component-specific
  utilities stay in the component's directory.
- Tests go in `tests/` following the naming convention `<component>_test.cpp`.
