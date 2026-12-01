# Option Naming

An option's `name` is its stable Kez key. Use lowercase ASCII words separated by
hyphens, starting with a letter. Names appear in generated user configurations,
CLI overrides, condition templates, and interactive selectors. Keep the same
name for the same concept across versions and build toolchains.

Native build-system spellings belong in `enabled_format` and `disabled_format`.
For example, HDF5 uses `cxx` for both Autotools `enable-cxx` and CMake
`HDF5_BUILD_CPP_LIB`. Native flags, option values and recipe defaults remain
specific to the selected version.

## Common feature names

| Name | Meaning |
|---|---|
| `shared`, `static` | Build shared or static libraries |
| `shared-only` | Build exclusively shared libraries, when independently supported |
| `cxx`, `fortran`, `python` | Language interface or bindings |
| `mpi` | MPI support, including parallel HDF5 or netCDF I/O |
| `openmp`, `openacc` | OpenMP or OpenACC support |
| `cuda`, `rocm` | Support for a specific accelerator platform |
| `gpu-backend`, `device-backend` | A choice among multiple accelerator backends |
| `threads` | General threading support |
| `tests`, `examples`, `benchmarks`, `docs`, `tools` | Build the corresponding components |
| `debug`, `assertions`, `lto` | Debugging, assertions or link-time optimization |
| `zlib`, `hdf5`, `nccl`, etc. | Support for the named dependency |
| `single-precision`, `mixed-precision`, `quad-precision` | Precision features |

Use a descriptive qualifier for a distinct feature, such as `kokkos-openmp` or
`cuda-aware-mpi`. Do not collapse distinct controls into the same name.
Internal flag values driven by a separate selector can use a `-value` suffix,
such as MPAS's `openmp` selector and its generated `openmp-value` Make assignment.

Use positive names: `gui` rather than `disable-gui`. A disabled feature can still
emit a negative upstream flag:

```yaml
- name: gui
  description: Build the graphical user interface
  user_configurable: true
  enabled:
    default: false
  enabled_format: ""
  disabled_format: disable-gui
```

Here `enabled: false` emits `--disable-gui`; `enabled: true` emits no flag and
uses the upstream enabled default. An explicitly empty format represents an
intentionally omitted flag and must remain empty when a selector is virtual.

## Build settings and paths

| Stable key | Examples of native spellings |
|---|---|
| `install-prefix` | `prefix`, `PREFIX`, `CMAKE_INSTALL_PREFIX`, `INSTALL_TOP` |
| `build-type` | `CMAKE_BUILD_TYPE`, Meson `buildtype`, Boost `variant` |
| `c-compiler`, `cxx-compiler`, `fortran-compiler` | `CC`/`CXX`/`FC`, CMake compiler settings |
| `fortran77-compiler`, `fortran77-flags` | `F77`, `FFLAGS` |
| `mpi-c-compiler`, `mpi-cxx-compiler`, `mpi-fortran-compiler` | `MPICC`, `MPICXX`, `MPIFC` |
| `cuda-compiler` | `NVCC`, `CUDACXX`, `CMAKE_CUDA_COMPILER` |
| `c-flags`, `cxx-flags`, `fortran-flags`, `cuda-flags` | Compiler-specific flag variables |
| `cpp-flags` | C/C++ preprocessor flags, such as `CPPFLAGS` |
| `linker-flags`, `libraries` | Linker flags and library arguments |
| `executable-linker-flags`, `shared-linker-flags`, `module-linker-flags` | CMake linker flags by output type |
| `c-linker-flags`, `cxx-linker-flags`, `fortran-linker-flags` | Meson linker arguments by language |
| `cxx-standard` | `CMAKE_CXX_STANDARD`, Boost `cxxstd` |
| `build-rpath`, `install-rpath`, `prefix-path`, `pkg-config-path` | Runtime and dependency search paths |
| `<dependency>-prefix` | An installation prefix, such as `cuda-prefix` or `zlib-prefix` |
| `<dependency>-cmake-dir` | A CMake package-configuration directory |

Keep a feature and its separate dependency location distinct: `zlib` controls
support and `zlib-prefix` supplies a path. Some Autotools feature options carry
the prefix themselves; these still use the feature name, e.g. HDF5's `zlib`
emits `--with-zlib=<prefix>`.

Preserve distinctions in accepted values. For example, `cuda-architectures` can
be a CMake architecture list, `cuda-architecture` a single target, and
`cuda-architecture-flags` raw compiler flags. The names do not imply that their
values can be copied unchanged between packages.

Environment entries keep actual environment-variable names such as `PATH`,
`CC` and `PKG_CONFIG_PATH`; they are exported to subprocesses. This convention
applies to entries under `options`, not environment variables or properties.

## Conditions, overrides and existing configurations

Conditions refer to the stable key, for example `${hdf5.config.mpi} true`.
CLI overrides can select options by name:

```bash
kez install hdf5 --silence \
  --config hdf5.build.configurations.options.mpi.enabled=true
```

Generated standard toolchain settings follow this convention too. Explicit
recipe settings suppress equivalent generated defaults by stable key or native
format, so custom compiler settings retain precedence.

Saved configurations from before the naming migration must be regenerated:

```bash
kez uconf hdf5 --silence --save new-config.yaml
```

Reapply custom settings using the new names. For formerly negative options,
invert the boolean: old `disable-gui: enabled=true` becomes `gui: enabled=false`.
The repository's archived configurations have their option names migrated as
well. Renaming recipe inputs changes their recorded build identity, so an
existing installation can be rebuilt even when its emitted commands match.
