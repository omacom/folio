# Folio storage backend migration

## Goal

Remove Folio's dependency on GIO/GVfs while keeping the file manager's current
flows: remote browsing and transfers, removable-volume discovery and eject,
previews, undoable file operations, and Trash. Do not add a GNOME or KDE
dependency. Keep the existing app-owned bookmark and Recents stores.

## What the current code assumes

`FolderModel::Entry::path` and most of `FileOps` assume a local path. Remote
machines currently become ordinary local paths beneath GVfs' FUSE mount, so
the existing directory listing, thumbnails, and file operations work on those
paths. Removing GVfs means remote files need an explicit identity and access
layer; replacing only `Mounter` would leave those paths unusable.

GIO still supplies two independent services:

1. **Remote file access:** `Mounter` invokes GVfs for SFTP, SMB, FTP, and
   WebDAV-style addresses. The bundled SFTP upload example uses OpenSSH `scp`; third-party plugin commands may still invoke GIO tools.
2. **Trash:** `FileOps` uses GIO for some non-home trash operations. Home Trash
   and UDisks volume discovery/release already use app-owned code and QtDBus.

Default-app discovery, Open With, launch, and changing a default now read XDG
desktop entries and `mimeapps.list` directly through Qt. The implementation is
in place and Folio builds; desktop-entry and MIME-association behavior still
needs focused runtime coverage before this flow is considered verified.

These flows must be migrated separately. The shared protocols do not require
GIO: UDisks2 is a D-Bus service and Trash is a freedesktop file format.

## Backend comparison

| Flow | Candidate | Fit and limits |
| --- | --- | --- |
| SFTP and FTP | libcurl | One async-capable transfer library covers SFTP, FTP/FTPS and HTTP(S); its custom HTTP requests can support WebDAV methods. Its SFTP capabilities depend on how libcurl is built, so the package must declare and verify the backend it ships. |
| WebDAV | libcurl | WebDAV extends HTTP. libcurl documents custom methods and headers; Folio must implement and validate the required PROPFIND, MKCOL, MOVE, COPY, LOCK/UNLOCK (if supported), and property parsing behavior. |
| SMB | libsmbclient | Samba's client library exposes browsing and file operations. Do not use libcurl's SMB handler: it only supports SMB1 and has been removed from current libcurl. |
| Removable volumes | UDisks2 over QtDBus | The existing desktop service exposes block, drive, and filesystem objects, mount points, and eject operations. QtDBus avoids linking GLib/GIO while preserving the system authorization boundary. |
| Trash | Folio implementation of the freedesktop Trash specification | Home Trash and safe per-volume Trash directories are implemented. Unsupported mounts still use GIO; network trash needs an explicit capability and must never silently become permanent deletion. |
| Default app | XDG Desktop Entry and MIME association handling | Implemented in Folio through Qt; it reads `mimeapps.list`, resolves desktop IDs, and launches the declared `Exec` command or D-Bus application interface. Focused runtime coverage remains open. |

Sources: [libcurl protocol and WebDAV guidance](https://curl.se/docs/faq.html),
[libcurl protocol-removal note](https://curl.se/libcurl/c/CURLOPT_PROTOCOLS_STR.html),
[Samba `libsmbclient`](https://www.samba.org/samba/docs/current/man-html/libsmbclient.7.html),
[UDisks2 D-Bus API](https://storaged.org/doc/udisks2-api/latest/),
[freedesktop Trash specification](https://specifications.freedesktop.org/trash/latest/).

## Boundary to implement

Represent a file's identity as a URL, not as a presumed local path. Keep a
local-filesystem adapter for ordinary paths and define a storage interface for
the operations the UI and `FileOps` actually need:

- list a directory and query metadata;
- open a readable or writable stream;
- create directories, rename, delete, copy, and move;
- report capabilities (for example, whether rename or trash is supported);
- cancel and report progress/errors without blocking the UI thread.

The model keeps the URL as the stable item identity. Local-only consumers such
as installed thumbnailers receive a local temporary file or a materialized
cache entry; they must never be handed a fake filesystem path for a remote
URL. Authentication and host-key decisions stay in Folio's UI through a
backend prompt interface, not in command-line tools that have no terminal.

## Migration order

1. Extract the storage interface and route local operations through it without
   changing local-file behavior.
2. Replace volume discovery and eject with UDisks2 via QtDBus; retain the
   current mount-point presentation.
3. Implement SFTP as the first remote adapter and cover listing, read, write,
   rename, copy/move, preview materialization, cancellation, and host-key
   decisions.
4. Implement SMB with `libsmbclient`, then WebDAV/FTP with libcurl. Confirm the
   package build's actual protocol feature set rather than assuming it.
5. Implement desktop Trash behavior behind an explicit capability. Preserve
   `.trashinfo` metadata and interoperate with other desktop file managers.
6. Default-app lookup and launch have moved to XDG desktop entries and
   `mimeapps.list`. Remove `gio-2.0` only after remote access, Trash, and every
   plugin flow have equivalent replacements.

No step is complete based on compilation alone. Each backend needs protocol
round-trip checks and file-operation safety coverage before the old path is
removed. In particular, remote host-key verification, secret handling,
partial-transfer cleanup, and non-interactive failures must be explicit.

## Current implementation

The sidebar's local-volume discovery and release actions use the existing
UDisks2 client in `src/disks.{h,cpp}`. Folio joins UDisks mount points to
`QStorageInfo` for available space, groups mounted partitions by disk, and
keeps the UDisks identity plus filesystem and mount-point lists with each row.
Release rechecks that identity on a worker thread, unmounts every filesystem,
locks unlocked encrypted volumes before ejecting or powering off the drive,
and reports failures in Folio. An unmount-only action leaves encrypted volumes
unlocked, matching its narrower intent.

This completes the source migration for local-volume discovery and release.
Hardware verification remains open for disks with multiple mounted
filesystems, encrypted volumes, authorization prompts, and busy-device errors.

Home Trash and eligible local-volume trash now use Folio's freedesktop
implementation. Per-volume handling rejects symlinked `.Trash` directories,
requires the sticky bit on shared `.Trash`, uses private user-owned trash
directories, creates metadata before moving, and never overwrites an existing
trash item. GIO remains the fallback when the volume's trash directory cannot
be used or a same-filesystem move is unavailable; that fallback still needs a
replacement before `gio-2.0` can be removed.
Qt has exposed `QFile::moveToTrash` since Qt 6.3, but its Unix backend also follows the freedesktop rename-based rules and explicitly fails for some Btrfs subvolumes that are not separate mount points. It therefore does not replace this fallback for those paths. GVfs-backed remote paths also still rely on GIO for provider-aware trashing. Keep this fallback until Folio has local subvolume and remote trash handlers that preserve recoverability. See [QFile::moveToTrash](https://doc.qt.io/qt-6/qfile.html#moveToTrash).

Folio's default-app and Open With path reads desktop entries from XDG data
directories and associations from `mimeapps.list`, including MIME parents,
added and removed associations, desktop visibility keys, and `Exec` field
codes for a single local file. It writes default changes to the user's
`mimeapps.list`, launches D-Bus-activatable entries over the session bus, and
uses `xdg-terminal-exec` for terminal entries. The Folio target builds with
this path; focused runtime coverage for association precedence, field-code
expansion, D-Bus activation, and default changes remains open.
