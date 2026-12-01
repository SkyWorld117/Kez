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
    A[Select runtime] --> B[Prepare compiler wrappers]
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

2. **Prepare the compiler.** Wrappers select private headers, startup objects,
   linker and loader before configuration probes run. Vendor and Clang-family
   compiler wrappers use bootstrap GCC's GNU support files. Their output can
   use newer `libstdc++` and `libgcc_s` from a selected GCC dependency.

3. **Normalize the installation.** The runtime module scans native ELF files
   and uses `patchelf` to apply the selected runtime:

   - Executables receive the private loader in `PT_INTERP`.
   - Library paths use `$ORIGIN` relative to each object.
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

The renderer appends finalization automatically; individual recipes do not
need to implement their own ELF processing. See
[`command_renderer.cpp`](../../src/uconf_parser/command_renderer.cpp) and
[`elf_runtime.cpp`](../../src/runtime/elf_runtime.cpp).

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
