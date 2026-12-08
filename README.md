# FastTerm

A terminal for Windows that is its own console server. Programs (cmd, PowerShell, Python, ssh, WSL...)
connect straight to it through the kernel console driver: no ConPTY, no OpenConsole and no conhost in
between. Escape sequences are parsed once, and the screen is drawn with Direct3D 11.

![YouTube in FastTerm with a 1 px font](docs/youtube-1px.gif)

*YouTube in [TermBrowser](https://github.com/GSG2604/TermBrowser), running in FastTerm with a 1 px font:
1478x407 cells of 24-bit color at 60 fps, about 86 MB/s of text. Every pixel is a half-block
character.*

![Tearing a tab off, docking it back and joining it as a pane](docs/tabs.gif)

*Tabs and windows: tear a tab off into its own window and dock it back. To make a pane, hold a tab
still over a terminal; the circle fills, the tab unfolds into the slot it would take, and you drop it.
The chevron on a group tab shows the panes as live thumbnails.*

## Why

Measured on one laptop (Windows 11). With per-cell color output:

| Path | MB/s |
| --- | --- |
| ConPTY (Windows Terminal 1.24 / 1.25) | 15-40 |
| Console driver directly, Python prototype server (`proto/condrv_server.py`) | 860-1,200 |

In termbench, FastTerm is 3-5x Windows Terminal with color.

- With ConPTY, everything is parsed twice: once by ConPTY for its own screen buffer, then again by
  the terminal.
- The classic console buffer stores colors as runs, so a different color in each cell costs about 1 µs
  per cell, and that grows with the row width.
- FastTerm stores color per cell in the visible rows, and scrolling only moves row indices.

## Features

- **Window**
  - Windows 11 style: tabs in the title bar, snap layouts on the maximize button.
  - Dark mode.
  - Opaque, Mica, acrylic or glass background, plus an optional background image.
- **Tabs**
  - Drag to reorder.
  - Drop outside the bar for a new window, or on another window's bar to merge.
  - Tab menu: new window, close, close others.
- **Panes**
  - Split right or down.
  - Drag a tab onto a window to join it.
  - Alt+arrows to move focus; a dropdown with live thumbnails.
- **Profiles**
  - Detected automatically: PowerShell, cmd, WSL distributions, Git Bash.
  - Your own profiles, each with its own font, size, color scheme, cursor and history.
- **Text**
  - Reflow on resize.
  - Keyboard and mouse selection.
  - Word selection with double click.
  - 24-bit color, alternate screen, scrollback.
  - Synchronized output (`?2026`).
  - Half blocks and sextants drawn in the shader, so pixel art and video stay sharp.
- **cmd-style line editing**, conhost-like, for programs that read lines.
- **Clipboard**
  - OSC 52 writes, and can be turned off.
  - Bracketed paste.
  - A warning when pasting several lines or large text.
- **Settings**
  - Ctrl+, opens a settings window.
  - The JSON file is `%LOCALAPPDATA%\FastTerm\settings.json`, reloaded when edited by hand.

The interface text is in Spanish for now.

## Download

Get the zip from [Releases](https://github.com/GSG2604/FastTerm/releases), unzip it anywhere and run
`fastterm.exe`. Nothing is installed.

The exe is not code-signed, so Windows SmartScreen may warn the first time: "More info" ->
"Run anyway". Release builds are made by GitHub Actions from the tagged source
(`.github/workflows/release.yml`).

## Command line

```
fastterm.exe                                  default profile
fastterm.exe -p "Git Bash"                    that profile
fastterm.exe --settings                       open the settings
fastterm.exe powershell                       any command
fastterm.exe --font "Cascadia Mono" --size 9 python app.py
```

## Keys

| Key / mouse | Action |
| --- | --- |
| Ctrl+Shift+T, + button | new tab |
| arrow next to +, Ctrl+Shift+1...9 | open a profile |
| Ctrl+Shift+N | new window |
| Ctrl+, | settings |
| Ctrl+Shift+W, tab ×, middle click | close tab (or the focused pane) |
| Ctrl+Tab / Ctrl+Shift+Tab | next / previous tab |
| Alt+arrows | focus the pane next to this one |
| drag, double click | select text / a word (Shift forces selection when the program uses the mouse) |
| Ctrl+C or right click with a selection | copy |
| Ctrl+Shift+V, right click without a selection | paste |
| Ctrl+V | paste when the program uses VT (ssh, docker, tmux) or reads lines (cmd); otherwise the key goes to the program |
| Ctrl+C without a selection | Ctrl+C to the program |
| Ctrl + / Ctrl - / Ctrl 0, Ctrl+wheel | font size |
| wheel | scrollback |

## Building

You need MSVC (C++20) and the Windows SDK. There are two ways:

- From a Visual Studio "x64 Native Tools Command Prompt", run `build.bat`.
- Without installing Visual Studio, use a portable MSVC in `tools\msvc` (with `setup_x64.bat`),
  for example made with mmozeiko's
  [portable-msvc.py](https://gist.github.com/mmozeiko/7f3162ec2988e81e56d5c4e22cde9977) run inside
  `tools\`. Then run `build.bat`.

The output is `build\fastterm.exe`. `build.bat other-name` builds under another name, which is useful
while `fastterm.exe` is running.

## Tests

None of these open a window. Each `.bat` builds its own small exe in `build\tests`.

| Script | What it checks |
| --- | --- |
| `tests\reflow_test.bat` | reflow on resize |
| `tests\vt_features_test.bat` | VT features and query replies |
| `tests\snapshot_test.bat` | partial screen copies against full copies on real frames |
| `tests\fuzz_vt.bat [seconds]` | random and mutated VT with AddressSanitizer |
| `tests\parse_bench.bat`, `tests\plain_bench.bat` | parser speed |

`snapshot_test.bat`, `parse_bench.bat` and `plain_bench.bat` need frames from `bench\make_frames.py`,
which uses [TermRender](https://github.com/GSG2604/TermRender).

Inside FastTerm (or any terminal) you can also run `python tests\vt_compat.py`, a probe of supported
VT queries and a visual sheet.

## Debugging

- `FASTTERM_STATS=path` writes one line per second with what arrived and how long parsing and drawing
  took.
- `FASTTERM_LOG=path` logs every console driver message.
- `tools\stacks.py PID` prints the call stacks of a hung process.

## Code

| File | Role |
| --- | --- |
| `src\condrv.*` | Console server: opens `\Device\ConDrv\Server`, starts the program attached to it and answers the driver's messages. These include writes, keyboard reads with line editing, modes, size, title and the legacy cell APIs. |
| `src\terminal.*` | Screen buffer and VT parser: UTF-8, a fast path for ASCII and TermRender-style cells, scroll regions, scrollback, reflow. |
| `src\renderer.*` | Direct3D 11: the whole grid in one draw call, glyph atlas rasterized with GDI, block elements and sextants in the shader. |
| `src\main.cpp` | Window, tabs, panes, keyboard and mouse input, selection, clipboard. |
| `src\settings*`, `src\json.*` | Settings file and the settings window. |
| `proto\condrv_server.py` | The first prototype: a console server in Python with ctypes. |

## Related

- [TermRender](https://github.com/GSG2604/TermRender): frames to ANSI text.
- [TermBrowser](https://github.com/GSG2604/TermBrowser): a Chromium browser in the terminal.

## License

MIT, see [LICENSE](LICENSE). Third-party notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
