# Files

![Files showing a folder of photos in the grid](docs/grid.png)

Files (`folio`) is Omarchy's file manager. It's one quiet window that follows your Omarchy theme and language, works from the keyboard, and never crawls your home folder in the background: folders are read when you open them, and thumbnails are made when a tile needs one, shared with every other app through `~/.cache/thumbnails`.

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
| ? | Every other shortcut |

### Your own keys

To change a shortcut, add a `[shortcuts]` section to `~/.config/folio/folio.conf` and restart Files:

```ini
[shortcuts]
reload=R
showHidden=H
editPath=Ctrl+K
viewGrid=Ctrl+Shift+G
undo=Ctrl+Z, Ctrl+U
```

- Join the keys of a combination with `+`, as in `Ctrl+Shift+G`. A last `+` is the plus key, as in `Ctrl++`.
- Separate two or more ways to do the same thing with commas, as in `reload=R, F5`. Quote a key that is itself a comma: `filter="Ctrl+,"`.
- An empty value (`reload=`) brings back the built-in key. Files ignores a name it doesn't know.
- Give each key to one action only. Two actions on one key both stop working.
- Files reads this section and never writes it, so your edits stay as you made them.
- Your keys stand aside while you type in the search, path or rename fields. Over the files, a single letter acts as its shortcut and doesn't start a filter.
- `?` and the right-click menu show the keys you set.

| Name | Built-in key |
| --- | --- |
| `open` | ⏎ |
| `goUp` | Backspace, Alt+↑ |
| `back`, `forward` | Alt+←, Alt+→ |
| `home` | Alt+Home |
| `editPath` | Ctrl+L, Alt+D |
| `search` | / |
| `selectAll` | Ctrl+A |
| `copy`, `cut`, `paste` | Ctrl+C, Ctrl+X, Ctrl+V |
| `copyPath` | Ctrl+Shift+C |
| `rename` | F2 |
| `duplicate` | Ctrl+Shift+D |
| `newFolder` | Ctrl+Shift+N |
| `preview` | Space |
| `trash` | Delete |
| `deletePermanently` | Shift+Delete |
| `undo`, `redo` | Ctrl+Z, Ctrl+Shift+Z or Ctrl+Y |
| `pin` | Ctrl+P |
| `contextMenu` | Alt+⏎, Menu |
| `viewColumns`, `viewList`, `viewGrid` | Ctrl+1, Ctrl+2, Ctrl+3 |
| `zoomIn`, `zoomOut`, `zoomReset` | Ctrl+=, Ctrl+-, Ctrl+0 |
| `sortNext`, `sortPrevious` | Ctrl+S, Ctrl+Shift+S |
| `foldersFirst` | Ctrl+Alt+S |
| `showHidden` | Ctrl+H |
| `reload` | F5 |
| `filter` | Ctrl+F, in an Open or Save dialog |
| `newWindow` | Ctrl+N |
| `split`, `closeSplit` | Ctrl+Alt+N, Ctrl+W |
| `help` | ? |

The arrows, Page Up and Down, Home and End, Tab, Escape and Shift+F10 keep their keys.

## Open and save dialogs

Files can also be the Open and Save dialog in other apps. `folio chooser` is a file chooser for xdg-desktop-portal, which apps like Firefox, Chromium and every Flatpak ask for their dialogs. To use it, put this in `~/.config/xdg-desktop-portal/hyprland-portals.conf`:

```ini
[preferred]
default=hyprland;gtk
org.freedesktop.impl.portal.FileChooser=folio
```

Then `systemctl --user restart xdg-desktop-portal`. A dialog is then a Files window, with a bar along the bottom for the name to save under, Cancel and the button that answers. When the app offers a choice of filters (Images, All files), they're under the funnel beside the view buttons, or Ctrl+F. ⏎ on a file or a double click picks it, Ctrl+⏎ answers from anywhere, and Escape or closing the window cancels.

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
