---
name: folio
description: Headless CLI for the Folio file manager (list, info, thumbnail, trash, restore) for coding agents.
---
# Folio agent skill

Folio is Omarchy's file manager: one window, keyboard-first, following the theme and language. It lists folders when you open them, makes thumbnails on demand, and never crawls your home folder in the background.

This skill teaches coding agents how to drive Folio headlessly through its CLI: `folio list|info|thumbnail|trash|restore --json`.

## CLI commands

All commands exit 0 on success and 1 on failure, with errors on stderr. Add `--json` to print structured output.

### `folio list <folder> [--json] [--hidden] [--sort name|kind|newest|oldest|size]`

Lists a folder's contents. Each entry has `name`, `path`, `isDir`, `size`, `modified`, `kind`, `mime`, `extension`, `icon`, `itemCount`, `depth`, `details`, and `peek`.

### `folio info <path> [--json]`

Reports a file or folder's details: kind, size, modified time, MIME type, and path.

### `folio thumbnail <file> [--json] [--size 128|256|512|1024]`

Reports whether a cached thumbnail exists, its dimensions, and the source file's modification time.

### `folio trash <path>…`

Moves files or folders to the trash, per the freedesktop Trash spec.

### `folio restore <path>…`

Restores trashed items to where they came from (recreating the folder if it's gone, never overwriting what's there now).

### `folio skill [install]`

Prints this skill, or installs it for coding agents with `folio skill install`.

## Programmatic use

Each command runs without a display (`QT_QPA_PLATFORM=offscreen` not needed; it never opens a window). Scripts can parse `--json` output and act on `name`, `path`, `isDir`, `size`, `modified`, `kind`, `mime`.

Errors are printed to stderr and the exit code is 1. A missing file, an unreadable folder, or a trash that refuses all produce exit 1.

## Examples

```sh
folio list ~/Documents --json
folio info ~/.config/hypr/hyprland.conf
folio thumbnail ~/Pictures/Screenshots/shot.png --size 512 --json
folio trash ~/Downloads/old.iso
folio restore ~/.local/share/Trash/files/old.iso
folio skill install
```

## What Folio does beyond the CLI

Folio's window (opened with `folio [PATH]`) offers three views (columns, list, grid), split panes, previews (`folio preview FILE`), trash with restore, rename, duplicate, compress, extract, and plugins for Dropbox, LocalSend, Taildrop, transcode, and more. It follows Omarchy's theme, language, and window rules live.
