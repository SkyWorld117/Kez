# Building projects outside the database

After `kez init` or `kez image deploy`, sourcing `setup-env.sh` selects a
consistent compiler environment. Build projects with their usual commands:

```bash
source /path/to/Kez/setup-env.sh
cmake -S . -B build
cmake --build build --parallel
cmake --install build --prefix /path/to/install
# Ordinary make and configure builds use the same compiler defaults.
```

`settings.default_compiler` in `$KEZ_WORKDIR/config.yaml` selects the default.
`system` means Kez's bootstrap GCC. To select another installed compiler:

```bash
kez compiler load gcc-16.2.0
# Build as usual.
kez compiler unload
```

`CC`, `CXX` and available `FC` point directly to the selected compiler's
installed driver paths. Loading a compiler adds its bin directory to `PATH`;
unloading restores the previous selection. Those paths are Kez launchers, with
the original executable preserved beside each launcher. Absolute paths, PATH
lookups and calls through other build tools receive the same policy.
Vendor compiler suites can be selected through `kez compiler load`, for example
`nvhpc-26.5` or `intel-oneapi-2026.1.0.192`.

Load vendor SDKs independently:

```bash
kez vendor load cuda-13.3
# Build CUDA projects with the usual commands.
kez vendor unload
```

Vendor load/unload changes the SDK search paths and bindings without changing
the selected compiler. As with compiler and MPI loading, one vendor environment
can be loaded at a time. Compiler and CUDA modulefiles expose the same bindings.

MPI selection is independent:

```bash
kez mpi load openmpi-5.0.11-system
mpicxx main.cpp -o program
kez mpi unload
```

`MPICC`, `MPICXX` and available `MPIFC` point to the MPI installation's original
compiler drivers. They retain their recorded compilers when you change the
plain compiler selection. Select an MPI build compatible with your application's
language interfaces, especially Fortran modules. Explicit MPI compiler overrides
must also name compatible Kez compilers.

Each supported compiler carries native defaults for private headers, startup
objects, the linker, glibc loader and GNU libraries. Ordinary CMake and Make
builds use these defaults through the installed drivers. GNU, LLVM/AOCC, Intel
oneAPI, NVIDIA HPC and CUDA are supported. The launchers resolve GNU runtime
selection separately for each process, so concurrent builds can use different
installed GCC versions without rewriting shared compiler configuration.

The compiler's default runtime is selected automatically. Override it when
loading a compiler, or for an individual driver invocation:

```bash
kez compiler load llvm-21.1.8 --gcc-runtime gcc@16.2.0
/path/to/llvm/bin/clang++ --kez-gcc-runtime=system main.cpp -o program
```

Selections accept `auto`, `system`, `gcc@VERSION`, or an absolute installed GCC
prefix. `system` means Kez's bootstrap GCC. Install the full GCC compiler first;
selecting a runtime does not install it. A driver option overrides
`KEZ_CXX_RUNTIME`, which overrides the installation's default. The same selection
applies to CUDA host links. For database builds, set `gcc_runtime` on a package
in its generated user configuration. Packages in one application environment
share one GNU runtime provider; conflicting explicit choices are rejected.

Kez also supplies `CMAKE_PREFIX_PATH` and `PKG_CONFIG_PATH` hints for the private
system. Project dependencies still need to be installed and discoverable using
the project's normal options. Undeclared distro dependencies cause the link
audit to fail; configured host imports retain the usual compatibility policy.
This does not supply dependencies that a project has not requested.

Loading CUDA configures its existing `nvcc.profile` and sets `CUDACXX` to the
installed NVCC launcher. It also sets `CUDA_HOME` and `CUDAToolkit_ROOT`, and
clears `CUDAHOSTCXX` so the profile chooses bootstrap GCC. Setup does not select
a toolkit automatically. Compiler switching preserves the loaded toolkit, and
vendor unload restores the previous SDK bindings.

The default CUDA host is bootstrap GCC. You may select another compatible Kez
host using `-ccbin`; the private runtime remains mandatory. NVCC's host compiler
version restrictions still apply. Direct paths, PATH lookups and upstream
wrappers such as Kokkos's `nvcc_wrapper` enter the same installed launcher.

Kez recipes normalize and audit installed files automatically. External links
are not individually audited. Dependencies outside the usual relative library
layout need the build system's normal RPATH settings, or run
`kez runtime finalize` with the installation's dependency roots before deployment.
Disabling native configuration or selecting distro compilers is unsupported.

The launchers distinguish compiler queries, frontend phases, compile-only,
partial, static and dynamic links, including options in response files. Static
PIE works with GCC and the tested Clang-family drivers because dynamic RPATH
flags are omitted for that mode.

Use a fresh build directory when changing compilers or toolkits: build systems
cache compiler identification and feature checks.

Database package workers clear interactive compiler, MPI and CUDA selections.
Recipes establish their declared compiler and dependency paths, independently
of the calling shell.
