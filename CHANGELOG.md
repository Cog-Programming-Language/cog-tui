# Changelog

## 0.1.0

First public release, under the 0BSD license.

- C ABI v3 plugin for one ncursesw session: styled text and borders, up to 32
  windows, keyboard, resize, and mouse events.
- Pure Cog `tui` module with typed colors, keys, events, styles, rectangles,
  grid layout, and text input, text area, list, and focus state.
- `hello`, `dashboard`, `taskboard`, and `notepad` examples.
- Prebuilt `x86_64-unknown-linux-gnu` plugin with ncurses 6.6 linked statically,
  and a container-based build script.
- Terminal flow control is disabled while the screen is open, so Ctrl-S and
  Ctrl-Q reach the program. Previous terminal settings are restored on close,
  exit, and handled signals.
- Arrays are appended with `.append`, as current Cog requires.
