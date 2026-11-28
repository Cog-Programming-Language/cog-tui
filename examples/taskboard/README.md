# Cog TUI Taskboard

A persistent, keyboard-first task manager built with the local `cog-tui` package.

## Run

From the `cog-tui` repository root:

```sh
cog run examples/taskboard/
```

The app stores tasks in `~/.cog-tui-tasks.txt`, one UTF-8 record per line in the compatible `[ ] task` / `[x] task` format. Every change is saved immediately. The file is ordinary text and can be backed up or edited outside the app.

## Controls

- `a`: add a task; `e`: edit the selected task.
- `Enter`, `Space`, or `x`: toggle completion.
- `d` or `Delete`: ask before deleting; `y` confirms and `n`/`Esc` cancels.
- `/`: search titles; `Tab`: cycle All, Open, and Done filters; `Esc` clears a search.
- Arrow keys or `j`/`k`: move; `Home`/`End` and `PageUp`/`PageDown`: jump through long lists.
- In a text prompt, use left/right, Backspace, and Delete. `Enter` saves; `Esc` cancels.
- `q` quits from the board. `Esc` cancels an active prompt/confirmation, clears an applied search, or quits from the board when no search is active. Completed changes autosave immediately.
- Mouse clicks select a row when the terminal reports mouse support.

The terminal should be at least 60 columns by 16 rows. The layout is rebuilt after resize. File access uses Cog's standard I/O and filesystem APIs; there are no extra packages or system dependencies.
