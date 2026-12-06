# TUI themes and appearance preferences

`src/tui/theme.cpp` bundles sixteen palettes and maps their colors to the
`Ink` and `Surface` roles declared in `include/tui/theme.hpp`. `Appearance`
contains the selected stable theme ID and the background toggle. Every rendered
`Frame` carries these preferences, so settings affect headers, panes, help,
selections and the command bar together.

## Theme catalog

| ID | Display name | Mode |
|---|---|---|
| `kez` | Kez Dark | Dark |
| `kez-light` | Kez Light | Light |
| `github-dark` | GitHub Dark | Dark |
| `github-dark-dimmed` | GitHub Dark Dimmed | Dark |
| `github-dark-high-contrast` | GitHub Dark High Contrast | Dark |
| `github-light` | GitHub Light | Light |
| `github-light-high-contrast` | GitHub Light High Contrast | Light |
| `catppuccin-latte` | Catppuccin Latte | Light |
| `catppuccin-frappe` | Catppuccin Frappe | Dark |
| `catppuccin-macchiato` | Catppuccin Macchiato | Dark |
| `catppuccin-mocha` | Catppuccin Mocha | Dark |
| `dracula` | Dracula | Dark |
| `tokyo-night` | Tokyo Night | Dark |
| `tokyo-night-storm` | Tokyo Night Storm | Dark |
| `tokyo-night-moon` | Tokyo Night Moon | Dark |
| `tokyo-night-day` | Tokyo Night Day | Light |

## Palette sources and adaptation

The themes use color values from these upstream projects:

- **GitHub**, by GitHub and Primer contributors:
  [Primer color primitives](https://github.com/primer/primitives/tree/main/src/tokens/base/color)
  and [GitHub theme variants](https://github.com/primer/github-vscode-theme/blob/main/src/index.js).
  Sources use the [MIT license](https://github.com/primer/primitives/blob/main/LICENSE).
- **Catppuccin**, by Catppuccin Org:
  [canonical palettes](https://github.com/catppuccin/palette/blob/main/palette.json)
  and [style guide](https://github.com/catppuccin/catppuccin/blob/main/docs/style-guide.md).
  Source uses the [MIT license](https://github.com/catppuccin/catppuccin/blob/main/LICENSE).
- **Dracula**, by Dracula Theme contributors:
  [official palette](https://draculatheme.com/contribute)
  and [specification](https://spec.draculatheme.com/).
- **Tokyo Night**, by Folke Lemaitre and contributors:
  [exported palettes](https://github.com/folke/tokyonight.nvim/tree/main/extras/lua).
  Source uses the [Apache-2.0 license](https://github.com/folke/tokyonight.nvim/blob/main/LICENSE).

Color roles are adapted to Kez's interface. Text, muted text, accent, success,
warning, error and border occupy the seven `inks` entries. Canvas, sidebar,
panel, raised, selected and inactive occupy the six `surfaces` entries. Dracula's
secondary text is lightened for legibility. Latte uses a lighter selection
surface, and Tokyo Night Day uses darker body text, maintaining at least 4.5:1
RGB contrast for body text across these surfaces. Palette tests cover this
mapping. Kez Dark is the default and retains the stable `kez` ID, with yellow
highlights inspired by the cheese behind Kez's name. Kez Light uses red highlights
on warm light surfaces. Both are original Kez palettes.

## Rendering and storage

Truecolor emits RGB values directly. The 256-color renderer chooses the nearest
xterm color; the 16-color renderer approximates the palette and keeps light-mode
body text dark. If palette reduction merges a selected row with a pane color,
the 16-color renderer uses a contrasting selection fill and matching text instead.
Picker choices use the panel surface so their selection bar remains distinct in
every theme, including themes whose raised and selected surfaces share a color.
Kez Dark uses a stronger yellow-tinted selection fill for visibility with backgrounds enabled.
With backgrounds off, pane and chrome styles reset to the
terminal's default background. `Selected` and `Inactive` surfaces retain their
theme fills independently of this preference, keeping full-row selection bars
visible without shading the rest of the interface. Each following span or row
resets its style so the highlight does not spill into borders or empty space.
`NO_COLOR` remains authoritative: the focused selection uses reverse video
without emitting any color codes.

`load_appearance()` reads optional `settings.tui.theme` and
`settings.tui.background` keys from `$KEZ_WORKDIR/config.yaml`. Applying a choice
rereads the latest file, updates these two keys and uses the existing atomic
YAML writer. Unrelated settings and unknown fields are preserved. Missing keys
use defaults; invalid preference types and unknown stored theme IDs produce a
fatal configuration error. Invalid interactive commands leave the view and
saved preferences intact.

All templates in `configs/` explicitly select `theme: kez` and `background: true`.
These match `Appearance` defaults and the values restored by `:settings reset`.

The preferences file holds display choices. Package selections, worker inputs
and workspace navigation retain their transient lifetimes. A restart loads the
saved appearance and starts a fresh operation.
