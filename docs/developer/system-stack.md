# System Stack

The bootstrap installs glibc, GCC, libraries and tools into one prefix:
`$KEZ_WORKDIR/env/system`, exported as `KEZ_SYSTEM`. It uses the host toolchain
until the private compiler is ready.

## Bootstrap flow

```mermaid
flowchart TD
    A["1. kez init: read manifest and create installation plan"]
    B["2. Build temporary ELF runtime helper with host G++"]
    C["3. Build seed GCC and binutils against host glibc in .seed"]
    D["4. Copy Linux UAPI headers and build private glibc with seed tools"]
    E["5. Use host compiler, seed binutils and private glibc specs<br/>to build compiler prerequisites and final GCC/binutils"]
    F["6. Build remaining libraries and tools with private GCC"]
    G["7. Build static kez_runtime; normalize and audit system<br/>Record relocation metadata and compatibility identity"]
    H["8. Build the Kez backend with the private toolchain"]
    P["Build static patchelf"]
    Q["Stage prebuilt CMake, Rust and Ninja<br/>Patch ELF interpreters before merging into system"]

    A --> B --> C --> D --> E --> F --> G --> H
    B --> P
    D --> Q
    P --> Q
    Q --> F
```

`scripts/init.sh::write_init_plan` defines the actual dependency graph;
`scripts/install.sh` runs independent packages concurrently and records completed
packages in `system/state.yaml`. Bootstrap-only `.seed` and `.bootstrap` tools
are excluded from images.

## Where to make changes

| Area | Files |
|---|---|
| Bootstrap versions and dependency order | `manifest.yaml`, `scripts/init.sh` |
| Essential package build functions | `scripts/init_system_packages.sh` |
| ELF policy, compiler wrappers and compatibility checks | `src/runtime/` |
| Image packing | `src/image/builder.cpp` |
| Preparation, metadata and relocation | `src/image/system.cpp` |

The image module is shared by the backend and statically linked `kez_runtime`.
The Bash deployment frontend extracts the archive and invokes that helper;
relocation does not depend on Python or the image's dynamic interpreters.
Image, deployment and runtime regression tests use GoogleTest.

## Runtime contract

- Kez builds select private headers, startup files and the loader before
  configuration probes run. Installation then patches and audits the library
  closure. ELF policy belongs in the C++ runtime module.
- Vendor tools may retain their upstream runtime. SDK libraries and declared
  hardware imports must be ABI-compatible inside a Kez process, with all glibc
  components resolving to Kez. Host driver/kernel compatibility remains a site
  requirement. Every audited native export requires all of its dependencies;
  optional SDK features belong in recipe selection rather than audit exceptions.
- Vendor compilers always use bootstrap GCC's GNU support files. Recipes that
  need newer C++ libraries depend on `gcc` with a version constraint. GCC installs
  in `env/compilers`; consumers wait for it and use its runtime libraries.
  The executor records compiler prerequisites and completion in that environment,
  including when a consumer fails. Only complete compiler installations are reused.
  Environment identities retain the runtime selection for incremental installs.
- LLVM and AOCC use `runtime_kind: clang`. AOCC also selects vendor ELF policy
  because it ships prebuilt tools and optional 32-bit libraries. Use
  `tests/private_glibc_clang_smoke.sh` to check a Clang-family installation's
  C/C++/Fortran, OpenMP, private headers and GCC C++ ABI interoperability.

For image commands and destination requirements, see [System Images](../user/system-images.md).
