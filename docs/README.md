# Kez Documentation

Kez is an HPC-focused package manager for GNU/Linux systems. Choose your path:

---

## 👤 User — I want to install and use packages

| Guide | Description |
|---|---|
| [Getting Started](user/getting-started.md) | Install, configure, initialize, and uninstall Kez |
| [System Images](user/system-images.md) | Pack, share, and deploy a bootstrapped system stack |
| [External Builds](user/external-builds.md) | Use compiler defaults and automatic runtime policy in ordinary projects |
| [CLI Reference](user/cli-reference.md) | All commands with options and examples |
| [Terminal Interface](user/tui.md) | Environment and package workspaces, configuration editing and builds |
| [Environments](user/getting-started.md#usage) | Application environments, compilers, MPI, utilities |

## 📦 Packager — I want to add or maintain package recipes

| Guide | Description |
|---|---|
| [Recipe Schema](packager/recipe-schema.md) | Full YAML format for database entries |
| [Option Naming](packager/option-names.md) | Stable option keys across packages and toolchains |
| [User Configuration Format](packager/user-config-format.md) | Format of the generated YAML that users edit |
| [Templating](packager/templating.md) | `${}` template syntax reference |
| [Adding a Package](packager/adding-a-package.md) | Step-by-step walkthrough for new packages |

## 🔧 Developer — I want to work on Kez itself

| Guide | Description |
|---|---|
| [Architecture](developer/architecture.md) | Pipeline, component map, code layout, `manifest.yaml` |
| [Build System](developer/build-system.md) | Makefile targets, test suite, formatting, contributing |
| [TUI Themes](developer/tui-themes.md) | Bundled palettes, appearance preferences and rendering |
| [System Stack](developer/system-stack.md) | Bootstrap flow and where to change the private toolchain |
| [Runtime](developer/runtime.md) | Compiler wrappers, ELF policy, vendor compatibility and relocation |
| [Factories](developer/factories.md) | Batch build and profiling system |

---

See also: [README](../README.md) (project overview), [AGENTS.md](../AGENTS.md) (AI coding guidelines).
