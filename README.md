# Files

![Files showing a folder of photos in the grid](docs/grid.png)

Files (`folio`) is Omarchy's file manager. It's one quiet window that follows your Omarchy theme and language, works from the keyboard, and never crawls your home folder in the background: folders are read when you open them, and thumbnails are made when a tile needs one. Privacy settings control whether Files reads or writes the shared thumbnail cache.

- **Three views**: Finder-style columns, a list that opens folders in place as a tree, and a grid with real previews. Ctrl+1/2/3 switches.
- **Space previews** pictures, video, audio, PDFs, text and Markdown at full size, and the names inside archives, in their own window.
- **The sidebar** holds everything in your home folder, Folio-pinned folders, Recents, Trash with restore, your drives, and the machines on your tailnet, which open over SFTP.
- **Right-click** (or Alt+Enter) to open with another app, rename, duplicate, compress, share by Dropbox link, Taildrop or LocalSend, and delete. Copy and paste work with other apps, and nothing is ever overwritten.
- **Split** the window in two with Ctrl+Alt+N to move things between folders.
- **Plugins** add sidebar sections, Share entries and views; Tailscale, Dropbox and LocalSend are plugins too. [docs/plugins.md](docs/plugins.md) shows how to write one.

| Columns | Preview |
| --- | --- |
| ![The column view, four folders deep](docs/columns.png) | ![A photo in the preview window](docs/preview.png) |

## Keys

| Key | Does |
| --- | --- |
| Arrows, ⏎ | Move, open |
| Space | Preview |
| Backspace, Alt+← / Alt+→ | Up, back, forward |
| Ctrl+L | Type a path |
| Type a name | Show only what matches here |
| / | Search here and below |
| Ctrl+C / X / V | Copy, cut, paste |
| F2, Delete | Rename, move to the trash |
| Ctrl+Shift+N | New folder |
| Ctrl+P | Pin the folder |
| Ctrl+N, Ctrl+Alt+N | New window, split |
| Tab, Shift+Tab | Sidebar, panes and details |
| Ctrl+, | Settings |
| ? | Every other shortcut |

## Settings

Click the gear at the bottom of the sidebar or press **Ctrl+,** in Files or the file chooser.

### General

- **Start in** sets the folder for launching Files without a path. Enter its path or choose **Use current folder**. Files opens Home if the folder is unavailable. This does not change Ctrl+N, Open/Save, or “Show in folder.”
- **New window view** chooses **Last used**, **Columns**, **List**, or **Grid** for new Files windows. It does not change open windows or the file chooser's view.
- **File thumbnails** switches between thumbnails and icons while browsing, including in the file chooser. Space still opens a preview, and this switch does not change disk-cache permissions under Privacy.
- **Show hidden files** and **Reset grid zoom** apply to the current pane. **Folders first** is in the Sort menu.

### Privacy

- **Show recent files** controls whether Files reads and shows its own Recents list. The × on the Recents row (or Delete with that row focused) only hides it. It doesn't delete history or change either recorder. Files leaves out private desktop bookmarks and respects the desktop's `remember-recent-files` setting when available.
- **Record opened files in Folio** controls saving successful file opens to `$XDG_DATA_HOME/folio/recently-used.xbel`. It's independent of hiding the view and doesn't control other apps. Without an explicit recording choice, Folio imports existing public desktop bookmarks on first use. Turning recording off skips that import and leaves any Folio history alone; turning it back on records new opens without importing earlier desktop activity. The Recents row's right-click **Clear Recents** empties only Folio's list without changing recording or shared desktop history.
- **Reuse previews from disk** controls whether Files reads existing thumbnails and previews. **Save previews to disk** separately controls whether it writes thumbnails, larger previews and failure markers to `$XDG_CACHE_HOME/thumbnails` and `$XDG_CACHE_HOME/folio/sharp`. Neither switch removes existing caches or stops Files from making previews on demand.
- **Remember folder sort orders** controls saving and reusing folder-specific sort choices; you can still sort the current folder. **Remember opened plugin items** controls saving and reusing the history that fills plugin sidebar sections such as Tailnet. Neither switch deletes what was already saved.
- **Clear Recents and stop recording…** asks before hiding the view, stopping Folio recording and turning off `remember-recent-files` in the default desktop dconf profile. Once desktop recording is confirmed off, Folio empties its own history and removes the shared `$XDG_DATA_HOME/recently-used.xbel`, reporting any partial failure. Its empty index prevents old desktop entries from being imported again. This needs the system desktop privacy schema and a setting that is writable or already off. A `DCONF_PROFILE` or `GSETTINGS_SCHEMA_DIR` override or a non-dconf backend disables only this combined action. Your documents aren't deleted, and apps that ignore the desktop setting can still keep history. Re-enable the desktop setting, Folio's recording switch and the view separately as needed.

New Recents and cache work stops when you turn it off. If a disk operation already started, the Privacy page can briefly show that it's finishing. A new profile uses the usual defaults only when both settings directories are writable. Folio may create those directories to check, without saving any preferences or a profile marker. For a known profile, unreadable or missing privacy preferences (`$XDG_CONFIG_HOME/folio/privacy.json`) keep the optional features off. If a background check stalls for a second, Folio pauses new optional disk work until a fresh check succeeds. Folio doesn't follow symlinks at the settings file itself. It checks for loss and return of the settings even when the filesystem doesn't send a change notification. Restored plugin settings still apply only to new processes.

An empty marker under `$XDG_STATE_HOME/folio-privacy-profiles` (in `~/.local/state` by default) identifies a known profile if its preferences directory goes offline. The marker contains no history. Its path must not go through the preferences directory, even through a chain of symlinks or another mount. If Folio can't record the marker for existing settings, optional features stay off until it can. If both locations lose all evidence of a profile, Folio can't distinguish it from a new one. Change preferences in Settings rather than deleting the file.

These controls aren't a private-browsing mode. They don't change bookmarks, Trash, the clipboard, or what applications, thumbnailers and network services keep themselves.

### Plugins

Stop all Folio plugins, turn off Dropbox, LocalSend, Tailscale or Transcode separately, or exclude custom plugins and development overrides. Background checks and details checks for selected files are independent. The page explains what each control affects. These choices apply to new Files and file chooser processes; they don't interrupt running commands or transfers. See [Plugins and privacy](docs/plugins.md#plugins-and-privacy) for details.

## Open and save dialogs

Files can also be the Open and Save dialog in other apps. `folio chooser` is a file chooser for xdg-desktop-portal, which apps like Firefox, Chromium and every Flatpak ask for their dialogs. To use it, put this in `~/.config/xdg-desktop-portal/hyprland-portals.conf`:

```ini
[preferred]
default=hyprland;gtk
org.freedesktop.impl.portal.FileChooser=folio
```

Then `systemctl --user restart xdg-desktop-portal`. A dialog is then a Files window, with a bar along the bottom for the name to save under, Cancel and the button that answers. When the app offers a choice of filters (Images, All files), they're under the funnel beside the view buttons, or Ctrl+F. ⏎ on a file or a double click picks it, Ctrl+⏎ answers, and Escape or closing the window cancels. When Settings is open, close it first to return to the chooser. Escape dismisses a confirmation before closing Settings.

Its windows have their own app id, `folio-chooser`, and open at 875×600, the size Omarchy gives its floating windows. To float and center them the way Omarchy does GTK's dialogs, add this to `~/.config/hypr/hyprland.lua`:

```lua
o.window("folio-chooser", { tag = "+floating-window" })
```

| Open | Save |
| --- | --- |
| ![Open, in Pictures with the app's Images filter](docs/chooser-open.png) | ![Save, with the name selected up to its extension](docs/chooser-save.png) |

Two things it leaves out. Some apps add their own choices to a dialog (an encoding, say); those aren't shown, and the app keeps its defaults. And the dialog isn't attached to the app's window: it opens as a window of its own, not over the app.


Files is C++ and Qt Quick. `bin/build` compiles it into `build/folio`, and `bin/test` runs the tests. Omarchy installs it from [omarchy-pkgs](https://github.com/omacom/omarchy-pkgs).

## License

Files is released under the [MIT License](LICENSE).
