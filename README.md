# cog-tui

A terminal toolkit for Cog. Cog owns application state and layout; a small C
plugin owns one ncursesw session, up to 32 drawing windows, and terminal input.
The `tui` Cog module adds typed colors, keys, events, styles, and geometry above
the scalar C ABI.

## Requirements

- Linux on x86-64 (`x86_64-unknown-linux-gnu`) with glibc. No other target is
  declared.
- A Cog compiler with C ABI v3 plugins and the `<<`/`>>` shift operators (array
  elements are added with `.append`). This release was checked with
  `cog 0.1.0-beta.1`. The package format has no minimum-compiler field, and
  older builds that report the same version string may not work.
- A terminfo database that describes your terminal (see
  [Native library](#native-library)).

The repository ships a prebuilt plugin with ncursesw linked in, so a C compiler
and ncurses development files are not needed.

## Install

```sh
cog install --git Cog-Programming-Language/cog-tui --rev v0.1.0
```

Or, from a local checkout of this repository:

```sh
cog install --path .
```

Installed releases are immutable: if a different build of `cog-tui` 0.1.0 is
already in your store (`~/.cog`, or `$COG_HOME`), installation is rejected.

The plugin is trusted native code that runs inside the Cog process.

## Quick start

```sh
cog init hello-tui
```

Add the installed library to `hello-tui/dependencies.kdl`:

```kdl
tui_lib package="cog-tui" version="0.1.0"
```

Replace `hello-tui/src/main.cog` with:

```cog
@!include("std")
@!include("tui_lib")

use time;
use tui from tui_lib;
use tui_ffi;

fn main() {
    tui_ffi::open()!!;
    defer { tui_ffi::close()!!; }

    var running: bool = true;
    while running {
        tui_ffi::clear()!!;
        tui_ffi::text(0, 0, "Hello from cog-tui. Press q to exit.",
            tui::color_code(tui::Color::Cyan()))!!;
        tui_ffi::present()!!;
        if tui_ffi::poll_key()!! == 113 {
            running = false;
        } else {
            time::sleep(0.03)!!;
        }
    }
}
```

```sh
cog run hello-tui
```

To depend on a checkout instead of an installed release, use
`tui_lib path="../cog-tui"` (relative to `dependencies.kdl`).

## Examples

The examples depend on this checkout (`tui_lib path="../.."`). From the
repository root:

```sh
cog run examples/hello
cog run examples/dashboard
cog run examples/taskboard
cog run examples/notepad
```

- `hello` draws a bordered screen and exits on `q` or Escape.
- `dashboard` needs at least 44 columns by 14 rows. Use arrow keys or `j`/`k` to
  move, click a list item when mouse input is available, Enter to select, and `q`
  or Escape to exit. It recomputes its layout after a terminal resize.
- [`taskboard`](examples/taskboard/README.md) is a task manager that saves to
  `~/.cog-tui-tasks.txt`.
- [`notepad`](examples/notepad/README.md) is a two-pane note editor that saves to
  `~/.cog-tui-note.txt`.

## Cog frontend

The `tui` module exports `Color`, `Attribute`, `Key`, `Event`, `MouseButton`, `Modifier`, `Rect`, `Style`, `TextInput`, `TextArea`, `ListState`, and `FocusState`. Enum values remain in Cog and are explicitly converted at the C boundary:

- `color_code(Color) -> int` maps the eight colors to `-1` (terminal default) and `0..7`.
- `attribute_code(Attribute) -> int` returns a normalized C mask bit; `style_with_attributes` builds a typed `Style`, and `style_flags` converts it to an integer mask.
- `key_from_code(int) -> Key` maps Unicode scalar values and stable special-key codes. Unsupported ncurses keys become `Key::Unknown(code)`.
- `codepoint_text(int) -> str` encodes a Unicode scalar as UTF-8 and rejects values outside the scalar range. Apps can pass `Key::Character` payloads to it before editing text.
- Match enum variants with Cog's `when value is Enum::Variant { ... }` syntax.
- `event_from_code(raw, width, height) -> Event` adapts legacy `poll_key` results. `event_from_native(...) -> Event` adapts the richer snapshot and returns `Idle`, `Key`, `Resize`, or `Mouse`.
- `mouse_button_from_code(int) -> MouseButton`, `modifier_code(Modifier) -> int`, and `has_modifier(mask, Modifier) -> bool` keep ncurses values out of app logic.
- `Rect` helpers include `contains`, `is_empty`, `inset`, `center`, `split_horizontal`, and `split_vertical`. Split helpers clamp negative and oversized lengths and return two rectangles.
- `TextInput` keeps its cursor in Unicode scalar positions. `text_input_insert(input, value)` inserts text at the cursor; the other helpers provide backspace, delete, left/right movement, value extraction, and a display string with a cursor marker. The Taskboard converts native key codepoints to UTF-8 before insertion.
- `ListState` stores `selected` and `scroll` for a selectable list. `list_state_move(state, delta, item_count, page_size)` moves with bounds and keeps the selection visible; `list_state_select` applies the same rules to a requested index. Empty lists reset both fields to zero, and page sizes below one are treated as one. The dashboard and Taskboard examples use this shared state while keeping their own input and rendering policy.
- `TextArea` stores Unicode scalars in one buffer with newline separators. It supports insertion, newline, backspace/delete across line boundaries, left/right/up/down and page movement, Home/End, cursor positioning, line/value access, and a cursor-marked visible line slice. Vertical movement retains its preferred column. `text_area_line_display_window` slices by Unicode scalar count; the native renderer clips the result to terminal-cell width.
- `FocusState` clamps an explicit pane index and wraps with `focus_state_next`/`focus_state_previous`; applications decide which keys move focus and what each pane does.
- `grid_layout(area, columns, rows, horizontal_gap, vertical_gap)` returns row-major `Rect` cells. It clamps gaps to the area and assigns leftover cells from the top and left.

The `tui` module is pure Cog. An application imports it together with the native
`tui_ffi` functions and keeps a small adapter:

```cog
@!include("tui_lib")
use tui from tui_lib;
use tui_ffi;

fn poll_event() -> tui::Event {
    const kind = tui_ffi::poll_event()!!;
    tui::event_from_native(
        kind,
        tui_ffi::event_code()!!,
        tui_ffi::event_x()!!,
        tui_ffi::event_y()!!,
        tui_ffi::event_button()!!,
        tui_ffi::event_modifiers()!!,
        tui_ffi::width()!!,
        tui_ffi::height()!!,
    )
}
```

## Native API

The original `open`, `close`, `width`, `height`, `clear`, `text`, `border`, `present`, and `poll_key` functions remain available with their scalar signatures. `poll_key` is nonblocking, returns `-1` when idle, Unicode scalar values for characters, and stable integers for supported special keys. Escape-sequence recognition uses ncurses' 25 ms delay.

`poll_event()` returns a scalar kind: `0` idle, `1` key, `2` resize, or `3` mouse. Read `event_code`, `event_x`, `event_y`, `event_button`, and `event_modifiers` immediately afterward; the snapshot is replaced by the next `poll_event` or `poll_key`. `mouse_available()` reports whether the terminal exposes any requested mouse events. `poll_key` remains compatible and consumes mouse input without returning it.

Additive calls provide styled drawing and windows:

| Call | Behavior |
| --- | --- |
| `styled_text(x, y, text, fg, bg, flags)` | Draw styled text on the base screen. |
| `styled_border(x, y, width, height, fg, bg, flags)` | Draw a styled rectangle on the base screen. |
| `window_create(x, y, width, height) -> int` | Create a terminal-bounded window of at least 2 by 2 cells; returns an opaque integer handle. |
| `window_destroy(id)` | Release a window; stale handles are rejected. |
| `window_move(id, x, y)` / `window_resize(id, width, height)` | Move or resize a window while it remains inside the terminal. |
| `window_clear(id)` | Erase a window. |
| `window_raise(id)` | Move it to the top of the drawing stack. |
| `window_text(id, x, y, text, fg, bg, flags)` | Draw at coordinates relative to that window. |
| `window_border(id, fg, bg, flags)` | Draw a border around the full window. |
| `poll_event()` and `event_*()` | Poll typed-event data through a scalar kind and snapshot getters. |
| `mouse_available()` | Return `1` when ncurses reports mouse event support, otherwise `0`. |

The C side receives only integers and strings; it never receives Cog enum or struct values. The normalized attribute bits are `Bold=1`, `Dim=2`, `Underline=4`, `Reverse=8`, and `Blink=16`; mouse modifier bits are `Shift=1`, `Control=2`, and `Alt=4`. Mouse reporting is optional: ncurses returns the event mask the terminal can report, and `mouse_available()` reflects that capability. Unknown mask bits and invalid colors fail through the Cog ABI error channel. Color pairs are initialized as needed; terminals with too few colors or pairs fall back to the default pair while preserving text attributes.

One session is allowed per process, with at most 32 windows. The plugin owns all `WINDOW*` pointers and frees them before restoring terminal state on `close` or plugin destruction. `present` batches the base screen and windows in stack order, then commits one frame. UTF-8 text is limited to 4096 bytes; embedded NULs, invalid UTF-8, and control characters are rejected. Existing coordinates and all window bounds are validated before drawing.

## Terminal settings

`open` disables XON/XOFF flow control (`IXON`), so Ctrl-S and Ctrl-Q are
delivered to the application as the character codes 19 and 17. The terminal
settings from before `open` are restored by `close`, when the plugin is
destroyed after a runtime error, on process exit, and on the signals below.
Ctrl-C and Ctrl-Z behave as before.

- `SIGINT` and `SIGTERM` are handled by ncurses, which restores the terminal and
  ends the process.
- `SIGHUP`, `SIGQUIT`, `SIGABRT`, `SIGALRM`, `SIGUSR1`, `SIGUSR2`, `SIGILL`,
  `SIGFPE`, `SIGBUS`, and `SIGSEGV` restore the terminal settings and then take
  their previous action. The screen contents and cursor are not restored on this
  path. A signal that is ignored, or (except for fault signals) already has a
  handler, is left alone.
- `SIGKILL` and `SIGSTOP` cannot be handled. After `SIGKILL`, run `stty sane` or
  `reset`.

## Errors and cleanup

Native failures use the Cog ABI error channel. Keep
`defer { tui_ffi::close()!!; }` in the application entry point so that windows
and terminal state are restored while an error propagates. If `TERM` names a
terminal that has no terminfo entry, ncurses prints a message and ends the
process from inside `open`; this cannot be caught in Cog.

## Native library

`build/libcog_tui.so` is committed to the repository. It is built from
`native/tui.c` and the ncurses 6.6 release from
`https://ftp.gnu.org/gnu/ncurses/ncurses-6.6.tar.gz` (SHA-256
`355b4cbbed880b0381a04c46617b7656e362585d52e9cf84a67e2009b749ff11`), with
ncursesw linked statically. It targets baseline x86-64, needs only the system C
library (`libc.so.6` and `libpthread.so.0`), and references no glibc symbol
version newer than 2.17. The oldest system it was run on has glibc 2.31.

### Terminfo

Terminal descriptions are not embedded. The library reads the system database,
honoring `TERMINFO`, `~/.terminfo`, and `TERMINFO_DIRS`, with these compiled-in
directories: `/etc/terminfo`, `/lib/terminfo`, `/usr/share/terminfo`,
`/usr/lib/terminfo`, and `/run/current-system/sw/share/terminfo`.

The release binary was exercised in a pseudo-terminal in containers of Debian 11
and 13, Ubuntu 22.04 and 24.04, Fedora 45, Rocky Linux 9, Arch Linux, and
openSUSE Tumbleweed with `TERM` set to `xterm`, `xterm-256color`, `linux`,
`vt100`, `screen-256color`, and `tmux-256color`. All combinations worked except
`tmux-256color` on the openSUSE image, whose installed database has no such
entry. The NixOS directory has not been tested. If your terminal is reported as
unknown, install your distribution's terminfo package or point `TERMINFO` at a
directory that contains the entry.

### Rebuilding

The build needs `podman`, `curl`, and network access to `ftp.gnu.org`,
`docker.io`, and `snapshot.debian.org`:

```sh
scripts/build-native.sh
```

It verifies the source archive checksum and compiles in a Debian 11 container
pinned by digest, with packages from a fixed Debian snapshot. Two consecutive
builds produced identical files. The source archive and build tree go to
`target/native`, or to `$NATIVE_CACHE`.

## Development

From the repository root:

```sh
cog check .
cog check examples/hello
cog package build .
```

`cog package build` writes `target/package-cog-tui.cogpkg` with the library
sources, the manifests, the native library, and the license files.

## License

cog-tui is under [0BSD](LICENSE), including the copy of the Cog plugin header in
`include/cog_plugin.h`. The prebuilt library also contains ncurses, which keeps
its own license: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
