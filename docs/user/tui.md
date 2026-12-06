# Terminal Interface

Launch the C++ interface after sourcing `setup-env.sh`:

```bash
kez tui
kez tui --env my-simulation
```

The initial target is the named environment or a valid active shell environment.
Otherwise, the TUI starts with `Target: (none)`, even when application environments
exist. Use `:unuse` or `:use` without arguments to clear the target. Compiler, MPI
and vendor packages can be planned and installed without an application target.
For application packages, select one with `:use NAME`; create one first with
`:env create NAME` if needed. Changing or clearing the target clears the current
configuration. Selecting or clearing a target leaves the calling shell unchanged.
In the environment view, Enter selects the highlighted environment; pressing Enter
on the current target again clears it.

The default Kez Dark theme uses charcoal backgrounds, shaded panes, thin Unicode borders
and a cheese-yellow accent for the active workspace and focused selection. Kez Light
uses warm light surfaces and red highlights. The command
bar stays at the bottom; its cursor follows long input as it scrolls. A UTF-8
locale and a terminal font with box-drawing characters give the intended layout.
Truecolor is used when `COLORTERM=truecolor` or `24bit` is advertised; other terminals
use a 256- or 16-color palette. A nonempty `NO_COLOR` disables colors, keeping
selection visible through emphasis. Unset it to enable the shaded backgrounds.

## Workspaces and commands

| Command | Action |
|---|---|
| `:env [NAME]` | Inspect environments, installed package names and shared stacks |
| `:use NAME` | Select the build target; changing targets clears the current configuration |
| `:unuse`, `:use` | Clear the target and current configuration |
| `:pkg [PACKAGE...]` | Browse packages or generate a configuration for the named roots |
| `:config PACKAGE` | Edit a root or dependency package in the current configuration |
| `:provider INTERFACE [IMPLEMENTATION]` | Open an implementation list, or select one directly, and regenerate |
| `:plan` | Resolve and display the actual shell commands for the current configuration |
| `:yaml` | Inspect the complete generated configuration |
| `:write PATH` | Save the full YAML configuration; `:write!` replaces an existing file |
| `:read PATH` | Load and validate an explicitly saved YAML configuration |
| `:install` | Confirm and start a local installation of the reviewed configuration |
| `:builds` | Inspect operations and live per-package progress |
| `:settings`, `:set` | Choose a theme and toggle backgrounds |
| `:log PACKAGE` | View the selected build's package log; `:log` restores job output |
| `:stop` | Cancel the selected job and its local subprocesses |
| `:env create NAME` | Create an application environment |
| `:env remove NAME` | Confirm removal of the environment and its installed packages |
| `:refresh` | Reload the database and installed environments |
| `:reset` | Clear the current configuration and its version/provider selections |
| `:help` | Open the keyboard and command guide |
| `:q`, `:q!` | Exit, cancel unfinished operations and remove temporary files |
| `:wq PATH`, `:wq! PATH` | Write configuration and exit; `!` permits overwriting |

Command arguments support quotes and backslash escaping, for example
`:write "my simulation.yaml"`. They are parsed as arguments and never evaluated
as a shell command. Tab completes commands, environment names and package names;
Up/Down recalls command history.

Vim command aliases use the same arguments and behavior as their long forms:

| Aliases | Operation |
|---|---|
| `:q`, `:quit`, `:qa`, `:qall` | Quit; each also accepts `!` |
| `:w PATH`, `:write PATH` | Save configuration |
| `:w! PATH`, `:write! PATH` | Save and overwrite an existing file |
| `:r PATH`, `:read PATH`, `:e PATH`, `:edit PATH` | Load configuration |
| `:h`, `:help`, `?` | Open help |
| `:set`, `:settings` | Open appearance settings |

`:wq PATH` saves before quitting. It requires an explicit path, just like
`:write`; if an existing file requires `!`, the interface stays open. Aliases
participate in Tab completion, including their overwrite forms.

Help groups navigation, workspaces, configuration, files, operations and
lifecycle commands into boxes with bold titles and regular-weight content. Command/key labels
and descriptions use aligned columns; narrow layouts wrap descriptions beneath
their labels. Wide terminals show two independently stacked columns, so a short
box does not leave a gap before the next box in its column. Extra padding around
the guide separates the inner boxes from the outer frame. Borders and titles
use the surrounding background; shading stays inside the box lines. Scroll the guide with
Up/Down, `j`/`k`, or the paging bindings below.

## Appearance settings

Open `:settings` (or `:set`, or Space then `s`). Use Up/Down or `j`/`k` to
choose a theme and press Enter to apply it immediately to every workspace.
Press `x` to toggle backgrounds, or select the Background row and press Enter.
With backgrounds off, Kez uses the terminal's default background for panes and
chrome. Selection bars keep their theme's shaded fill, including the dimmer
selection in an unfocused pane. The focused selection also keeps its accent edge.

The catalog includes Kez Dark and Light; GitHub Dark, Dark Dimmed, Dark High Contrast,
Light and Light High Contrast; all four Catppuccin flavors; Dracula; and
Tokyo Night's Night, Storm, Moon and Day variants. Themes are bundled with the
binary and work offline. The default is Kez Dark (`kez`) with backgrounds on.
The templates in `configs/` include these appearance settings.

Commands are also available, with Tab completion for theme names:

```text
:settings theme kez
:settings theme kez-light
:settings theme github-dark
:settings theme catppuccin-mocha
:settings theme dracula
:settings theme tokyo-night-storm
:settings background off
:settings background on
:settings background
:settings reset
```

`background` without a value toggles the setting. `reset` restores the default
appearance. Applied preferences are saved atomically in the existing
`$KEZ_WORKDIR/config.yaml`, preserving other settings:

```yaml
settings:
    tui:
        theme: catppuccin-mocha
        background: false
```

These display preferences are independent of the current installation input.
Opening settings leaves its options intact. Background-off keeps the selected
theme's foreground colors, so choose a light or dark palette that suits your
terminal. `NO_COLOR` continues to disable colors; the settings view indicates
when it is active. See [Theme reference](../developer/tui-themes.md) for all IDs
and upstream palette sources.

## Editing and reviewing an installation

Start with `:pkg hdf5`, or browse the package list and mark roots with `x`.
Press Enter to generate their configuration. The TUI is a visual frontend for
Kez's commands, with one configuration for the operation in progress. It does
not maintain environment-specific drafts or save session state. Changing the
target or running a new `:pkg PACKAGE...` command starts a fresh configuration;
switching views lets you inspect the same operation. Environment and package
views reload their data from disk when opened, including changes made through
the CLI. Settings are also reread, including the default compiler.

Use Tab/Shift-Tab, Left/Right or `h`/`l` to move between the package list and
details. Use Up/Down or `k`/`j` to move. These arrow bindings support both normal
and application cursor-key sequences, including modifier forms. In the options pane,
`x` toggles an enabled state. Enter opens a compact selection box over the current
field for versions, compilers, GCC runtimes and `implementation/NAME` fields.
The highlighted choice sits directly over the field's value, like a timer picker.
Other choices appear above and below it while the configuration stays visible.
The box shows up to eight choices and scrolls around the highlighted row, reducing
the visible list near the screen or list edges.
Use Up/Down or `j`/`k` to choose,
Enter to apply, and Esc to cancel. Home/End, `gg`/`G` and the paging bindings work
in lists. Press `/` to filter; type a substring, use arrows to choose a match,
and press Enter to select it. Ctrl-U clears the filter. An empty result cannot
be applied, and cancelling or reselecting the current value preserves a reviewed plan.

Version lists include releases from every recipe, including historical version ranges.
Compiler lists include `system`, recorded compiler installations, and compiler interfaces
from installed vendor bundles. Runtime lists include `auto`, `system`, and installed
GCC versions with their driver and runtime libraries. Imported custom values, such as
an absolute GCC runtime prefix or a local source version, remain in their lists.
Implementation lists show the abstract package's declared providers and apply to the
current dependency graph. Version and provider changes regenerate the configuration
while preserving matching choices, including `gcc_runtime`.

Other scalar values remain text edits: Ctrl-U clears the input, Enter applies it,
and Esc discards it. Patch booleans can also be toggled with Enter. When native option value
encodings change across recipes, the new recipe's encoding is retained.
If a version or provider choice cannot be resolved, inspect its job log and use
`:reset` to start a fresh configuration. Returning to a previous environment
starts with recipe defaults; no earlier choices are restored.

`[` and `]` cycle through Options, Dependencies, Plan and YAML. Use
`:config zlib` to edit a dependency. Dependencies shows resolved packages and
abstract providers; for example, `:provider mpi` opens the implementation list,
while `:provider mpi openmpi` selects one directly without altering global advice.
The same lists are available through `implementation/mpi` and other provider fields
in Options. Optional dependencies are
included during generation so their recipe-default options remain editable.

Run `:plan` after editing. Application packages require a selected environment;
create one with `:env create NAME` and select it with `:use NAME` before choosing
packages. Compiler, MPI and vendor targets can be planned and installed without an
application environment. Use `:unuse` to clear an existing target before configuring
a shared package. Commands wrap to the available detail-pane width;
Up/Down or `k`/`j` scroll them. PageUp/PageDown and Ctrl-b/Ctrl-f move one page;
Ctrl-u/Ctrl-d move half a page in normal mode. `gg`/Home jumps to the first item
or top of output, while `G`/End jumps to the last item or newest output. Ctrl-u
still clears input when editing a value or command. `:install` displays the package roots and
actual destination prefix, then requires Enter to start. Esc cancels. Any edit
invalidates the reviewed plan, as does refreshing filesystem data through
`:refresh` or reopening an environment/package view. Compiler, MPI and vendor
targets continue to use their shared prefixes, as in the CLI.

## Monitoring and terminal behavior

Builds run in background child processes, so `:env` and `:pkg` remain available.
Each build consumes its own configuration snapshot. The builds workspace lists
operations on the left and live package progress on the right. Bars track completed
shell commands, rather than estimated build time; a running command keeps an animated
indicator even if it takes a long time. Queued, running, installed, completed,
failed, blocked and cancelled packages have explicit labels and theme colors.
Narrow panes show each package across two lines. `NO_COLOR` preserves the labels
and bars without colors.

`:builds` focuses the operation list, with the latest active failure selected.
Use `j`/`k` to select an operation and Tab to scroll its package list. `:log`
shows the selected operation's output; `:log PACKAGE` opens its package log.
In logs, `k` scrolls backward and `j` returns toward the newest output. `:builds`
returns to package progress. Operations without package snapshots show their log
directly. Kez's log severity prefixes use the current theme's colors. Backend failures
are reported in the job log and leave the TUI usable. Failed plan diagnostics
also appear in the Plan view.

Space opens a shortcut guide: `e` opens environments, `p` packages, `b` builds,
`s` settings, and `?` help. `/` searches the package database. Below 76 columns, Tab switches
between full-width list and detail views. The terminal must be at least 40x12.

Operations belong to the running TUI process. Quitting, hangup and termination
cancel unfinished local process groups and restore the terminal. Use `:stop`
to cancel an individual operation. Builds do not detach across SSH
disconnects. Use `kez install --with-slurm` for scheduler-managed installations.

Internal operation inputs and captured output use a private temporary directory
(honoring `TMPDIR`) and are removed on exit. The TUI creates no session directory
under `KEZ_WORKDIR`. Installed packages, their normal build logs, and files
explicitly written with `:write` remain in their usual locations.
Only `:write PATH` saves an installation configuration for reuse with `:read PATH` or
`kez install --read`. `:read` replaces the current configuration without an
unsaved-state prompt. Quitting does not autosave or ask to save edits.
