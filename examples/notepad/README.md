# Cog Notepad

A keyboard-first multiline note editor built with the local `cog-tui` package.

From the `cog-tui` repository root:

```sh
cog run examples/notepad/
```

The app reads and writes `~/.cog-tui-note.txt` as UTF-8 text. Ctrl-S writes a sibling temporary file and atomically renames it over the note. Ctrl-Q quits from either pane. Escape switches from Help back to Edit; in Edit it quits, prompting first when there are unsaved changes. At the prompt, `y` saves and exits, `n` discards, and Escape returns to editing. Tab and Shift-Tab switch focus between the editor and help pane. Arrow keys, Home/End, Page Up/Down, Backspace, Delete, and Enter edit the note. Mouse clicks switch panes and select a line or help row when mouse input is available.

Input is limited to 256 KiB, 8,192 lines, and 700 Unicode scalars per line so the file and drawn rows stay within the framework's bounds. A failed save keeps the previous note; a failed rename can leave the `.tmp` file for the next save to replace.
