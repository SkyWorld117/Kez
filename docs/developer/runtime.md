# Runtime

Kez's runtime consists of the private system stack in `$KEZ_SYSTEM` and the C++
code that makes packages use it consistently. The stack supplies glibc, its ELF
loader, bootstrap GCC and core libraries.

`kez_runtime` is a statically linked maintenance tool. It prepares and checks
installations, including images whose dynamic programs cannot start yet.
Applications execute directly through Linux and the private glibc loader.
The backend and helper share the runtime and image modules.

## Installation flow

```mermaid
flowchart LR
    A[Select runtime] --> B[Configure compilers]
    B --> C[Build and install]
    C --> D[Normalize installed files]
    D --> E[Audit dependencies]
    E --> F[Record environment identity]
```

1. **Select the runtime.** The command renderer determines the private system,
   compiler and GNU shared libraries to use. Packages requiring newer GNU
   libraries declare a constrained `gcc` dependency, installed in
   `env/compilers`. Its prerequisites and completion state belong to that
   environment, independently of whether the consuming application succeeds.

2. **Prepare installed compiler drivers.** Original compiler executables consume
   the private headers, startup objects, linker, loader and GNU runtime settings
   from their own configuration mechanism:

   | Compiler | Native configuration |
   |---|---|
   | GCC | Installed `specs` |
   | LLVM and AOCC | `clang.cfg`, `clang++.cfg`, `flang.cfg` |
   | Intel oneAPI | `icx.cfg`, `icpx.cfg`, `ifx.cfg` |
   | NVIDIA HPC | `siterc` |
   | CUDA | Existing `nvcc.profile`, with bootstrap GCC as the default host |

   The [native compiler module](../../src/runtime/native_compiler.cpp) preserves
   vendor settings and replaces only its marked block, atomically and
   idempotently. The shared sysroot is `$KEZ_SYSTEM/share/kez/sysroot`, with
   relative links into the flat system. GNU support files come from bootstrap
   GCC; shared GNU libraries can come from a constrained GCC dependency.
   Native link defaults supply private RPATHs, generic `$ORIGIN` paths and
   `NODEFLIB`. The compiler entry points are thin launchers into the shared
   [compiler wrapper module](../../src/runtime/compiler_wrapper.cpp). Original
   executables are preserved as `bin/.kez-real-<driver>`. Each installation has
   one `bin/.kez-compiler.conf` descriptor whose paths are relative to its prefix.
   No per-compiler/CUDA profile combinations are generated.

3. **Normalize the installation.** The runtime module scans native ELF files
   and uses `patchelf` to apply the selected runtime:

   - Executables receive the private loader in `PT_INTERP`.
   - Library paths use `$ORIGIN` relative to each object.
   - Temporary build and CUDA stub search paths are removed.
   - Kez-built objects receive transitive `RPATH` entries and `NODEFLIB`, which
     suppresses implicit default-directory fallback.
   - Executables load the selected GNU shared libraries at startup, before
     plugins can select another version.

   The module also adjusts known script interpreters, fixes the system `ldd`
   loader list and removes installed libtool archives. Atomic replacements
   preserve file modes and hardlinked aliases.

4. **Audit the result.** Kez invokes the private loader with `--list`, without
   running the application's `main`. It clears `LD_LIBRARY_PATH`, `LD_PRELOAD`
   and `LD_AUDIT` in inspection subprocesses. The audit follows the linked
   dependency chain and rejects missing libraries, symbol-version errors,
   unexpected host dependencies and incorrect GNU runtime selection. All
   glibc components in a Kez process must resolve under `$KEZ_SYSTEM`.

   A linked closure may contain one host OpenMP runtime. Multiple sonames that
   resolve to the same object are accepted; distinct runtime objects are rejected.
   This check includes transitive dependencies and excludes offload plugins.

Fortran consumers can declare required `.mod` files through `fortran_modules`.
The renderer adds compile-only import probes using the configuration's actual
Fortran driver before its build command. This catches incompatible module formats
without treating C interfaces to Fortran libraries as module dependencies.

The renderer appends finalization automatically; individual recipes do not
need to implement their own ELF processing. See
[`command_renderer.cpp`](../../src/uconf_parser/command_renderer.cpp) and
[`elf_runtime.cpp`](../../src/runtime/elf_runtime.cpp).

## Builds outside recipes

`setup-env.sh` exposes bootstrap GCC through `CC`, `CXX` and available `FC`.
Compiler loading changes these variables to the selected installation's public
driver paths and adds its bin directory to PATH. Loading and unloading preserve
previous selections. No universal compiler proxies or generated compiler/SDK
combinations are needed.

Vendor loading is independent. CUDA exposes its intercepted `bin/nvcc` through
`CUDACXX`, `CUDA_HOME` and `CUDAToolkit_ROOT`. Its profile chooses bootstrap GCC
unless the user supplies a compatible Kez host through `-ccbin`. Compiler loading
updates the GNU runtime selection used by CUDA without selecting another toolkit.
Disabling native defaults or selecting distro compilers is unsupported.

MPI loading exposes the installation's original `mpicc`, `mpicxx` and
`mpifort` through `MPICC`, `MPICXX` and `MPIFC`. Its recorded compiler choice
is independent of the plain compiler selection. MPI's own compiler overrides
remain subject to the same Kez toolchain and ABI requirements.

```mermaid
flowchart LR
    A[Install or reuse compiler] --> B[Configure native defaults]
    B --> C[Installed launcher resolves runtime]
    C --> G[Original driver compiles and links]
    D[Shell selection or recipe] --> C
    G --> E[Install project]
    E --> F[Recipe normalization and dependency audit]
```

Every installed compiler driver is intercepted, including aliases and NVCC.
The launcher finds the shared static helper through `KEZ_HOME`, falling back to
its private system. It preserves installed aliases in the driver's `argv[0]` for
language and vendor dispatch. External symlinks use the installed driver path
so SDK resource discovery still works. Real drivers remain in the same `bin`
directory.

GNU runtime selection follows `--kez-gcc-runtime`, then `KEZ_CXX_RUNTIME`, then
the installation default. `kez compiler load --gcc-runtime` sets the process
selection. Generated user configurations expose `gcc_runtime: auto`; an explicit
choice selects one common provider for the application environment. SDK compiler
dependencies remain installation requirements, independently of this choice.

Configuration files contain fixed headers, startup objects and linker defaults.
GNU specs and NVHPC's `siterc` read the selected runtime from the process
environment. Clang-family launchers add runtime library and dynamic link flags
per invocation, after checking compile-only, frontend, partial and static modes.
Clang-family response files are inspected for classification and forwarded
unchanged; GNU, NVHPC and NVCC handle link phases through their native defaults.
Architecture checks read ELF headers only; installation audits inspect the full
dependency metadata. No configuration file is rewritten during compilation, and no output audit runs
after each link. Builds using different GNU runtimes can run concurrently.

NVHPC keeps its conditional `LDARGS` expression: fully static and partial links
omit dynamic flags, while `-static-nvidia` retains them because system libraries
remain shared. NVCC's fixed profile uses bootstrap GCC as the default host;
`-ccbin` may select another compatible Kez compiler. Both direct NVCC calls and
calls through tools such as Kokkos reach the same launcher. GCC and Clang static
PIE omit dynamic RPATH flags.

Preparing NVHPC also intercepts its NVCC dispatcher and each bundled versioned
CUDA toolkit. NVHPC's implicit GNU library path and RPATH follow the selected
provider, independently of the bootstrap GCC used for headers and startup files.

Database installations still normalize and audit the complete installed tree.
External builds receive the private runtime defaults; dependencies outside the
usual `$ORIGIN` layouts need normal build-system RPATH settings or explicit
`kez runtime finalize` when preparing the installation. Use a fresh build
directory when changing compilers because build systems cache their identification.

Database workers clear interactive compiler/MPI/SDK variables and selected bin
directories before running package commands. Recipes reference installed driver
paths and export the resolved GNU runtime before configuration probes. Installing
or reusing a compiler prepares its launchers and fixed defaults; building a
consumer does not rewrite that shared installation. Recipe settings remain
scoped to the corresponding configuration.

## Vendor and host libraries

| Object | Policy |
|---|---|
| Kez-built executables and libraries | Private loader and library paths; no implicit default-directory fallback |
| Exported vendor SDK libraries | SDK-local `RUNPATH`; audited for compatibility inside Kez processes |
| Standalone vendor tools | Preserve their upstream execution environment and private assets |
| Declared host imports, such as RDMA or NVIDIA drivers | Permit their host dependency chains while retaining private glibc inside Kez processes |

A library built against distro glibc can resolve against Kez glibc when loaded
into a Kez application. Its standalone host tools can use distro glibc in
separate processes. Exported SDK libraries retain ordinary fallback so they
can also load in host programs; the audit checks their compatibility with the
selected Kez runtime without binding a shared SDK to an application prefix.

Optional foreign assets, such as bundled 32-bit runtimes, can be preserved by
explicit recipe policy. Every audited native export still requires a complete
dependency chain. Optional SDK features belong in recipe selection rather than
missing-library exceptions.

The host supplies the kernel, devices and declared driver libraries. Libraries
selected later through `dlopen`, and hardware behavior, require execution tests
in addition to the linked-dependency audit.

## Environment identity

The [compatibility module](../../src/runtime/compatibility.cpp) records the base
image identity, installation path, selected GNU runtime and GNU library
identities in `.kez-runtime-identity`. Later installs and generated modulefiles
check that record. A changed selection requires explicit `kez runtime revalidate`
with the environment's dependency and import options; revalidation updates the
record only after a successful audit.

## Image relocation

The shared [image module](../../src/image/system.cpp) records text templates,
embedded paths in ELF files and static archives, and hardlinks. Bootstrap
reserves space for replacing binary prefixes; equivalent `/./` path components
preserve string sizes and offsets when relocating.

After extraction, the static helper checks architecture, CPU and kernel
requirements and validates the recorded binary slots. It rewrites paths and
ELF interpreters, restores hardlinks, refreshes runtime checksums, regenerates
the private loader cache and audits the result. The compatibility identity is
preserved across relocation. Neither Python nor an existing Kez installation
is needed to start this process.

See [System Stack](system-stack.md) for the bootstrap graph and
[System Images](../user/system-images.md) for packing and deployment commands.
