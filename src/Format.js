.pragma library
.import QtQml as QtQml

// Sizes, dates, counts and thumbnail URLs as the views show them, in one
// copy that every tile and row shares. A library can't see context
// properties, so callers pass translator.dateLocale for dates to follow
// a language switch; whatever goes through qsTr here is
// refreshed with the rest of the strings.

var _locales = {}
function localeFor(name) {
    const key = name || ""
    let locale = _locales[key]
    if (!locale) {
        locale = Qt.locale(key)
        _locales[key] = locale
    }
    return locale
}

// A whole number in the language's digits.
function integer(n) {
    return n.toLocaleString(Qt.locale(), "f", 0)
}

// Each unit is whole with its number, so a language can place and space it
// its own way ("1,5 Mo"). Only the chosen unit is translated.
function size(bytes) {
    if (bytes < 0)
        return ""
    let i = 0
    let value = bytes
    while (value >= 1000 && i < 4) { value /= 1000; ++i }
    const formatted = value.toLocaleString(Qt.locale(), "f", i === 0 ? 0 : 1)
    if (i === 0) return qsTr("%1 B").arg(formatted)
    if (i === 1) return qsTr("%1 KB").arg(formatted)
    if (i === 2) return qsTr("%1 MB").arg(formatted)
    if (i === 3) return qsTr("%1 GB").arg(formatted)
    return qsTr("%1 TB").arg(formatted)
}

// An audio sample rate in Hz or kHz, dropping trailing decimal zeros
// (48000 -> "48 kHz", 44100 -> "44.1 kHz", 22050 -> "22.05 kHz").
function sampleRate(hz) {
    if (hz < 1000)
        return qsTr("%1 Hz").arg(integer(hz))
    const rem = hz % 1000
    const decimals = rem === 0 ? 0 : rem % 100 === 0 ? 1 : rem % 10 === 0 ? 2 : 3
    return qsTr("%1 kHz").arg((hz / 1000).toLocaleString(Qt.locale(), "f", decimals))
}

// An audio channel count: Mono, Stereo, or the localized integer for more.
function channels(count) {
    if (count === 1)
        return qsTr("Mono")
    if (count === 2)
        return qsTr("Stereo")
    return integer(count)
}

// How much room is left on a drive, as its row in the sidebar says it.
function free(bytes) {
    return qsTr("%1 free").arg(size(bytes))
}

// When it changed: the time for today, the date before that. A plugin's
// items have no date.
function when(date, localeName) {
    if (!date || isNaN(date.getTime()))
        return ""
    const locale = localeFor(localeName)
    const now = new Date()
    const today = date.getFullYear() === now.getFullYear() && date.getMonth() === now.getMonth() && date.getDate() === now.getDate()
    return spaced(today ? date.toLocaleTimeString(locale, QtQml.Locale.ShortFormat) : date.toLocaleDateString(locale, QtQml.Locale.ShortFormat))
}

// A date and time in the language's short form, as in the details.
function stamp(date, localeName) {
    return spaced(date.toLocaleString(localeFor(localeName), QtQml.Locale.ShortFormat))
}

// Dates and times come with no-break spaces ("1:42 PM" with a narrow one)
// that many monospaced fonts lack: drawn by a fallback font, the space
// goes missing and the text sits higher than its neighbors. Plain spaces
// read the same.
function spaced(text) {
    return text.replace(/[\u00a0\u202f]/g, " ")
}

// A folder's contents; nothing until they've been counted.
function count(n) {
    return n === 0 ? qsTr("Empty") : n > 0 ? qsTr("%Ln items", "", n) : ""
}

// What an item is and how big, under its name in the details and the
// preview; for a plugin's item, its subtitle.
function summary(item, type, kind) {
    if (!item || !item.path)
        return ""
    const k = kind || item.kind
    if (k === "item")
        return item.extension
    if (k === "broken")
        return qsTr("Broken link")
    if (k === "loop")
        return qsTr("Link loop")
    if (k === "unreadable")
        return qsTr("Unreadable link")
    if (k === "folder" || (!kind && item.isDir))
        return item.itemCount === 0 ? qsTr("Folder · Empty") : item.itemCount > 0 ? qsTr("Folder · %Ln items", "", item.itemCount) : qsTr("Folder")
    return qsTr("%1 · %2").arg(type || item.mime).arg(size(item.size))
}

// The file's modified time is part of the URL: Qt keeps the images it has
// shown by their URL, so a picture saved over would otherwise come back
// with its old pixels.
function thumb(path, mime, px, modified) {
    if (mime === "inode/symlink")
        return ""
    const changed = modified ? modified.getTime() : 0
    return "image://thumb/" + px + "/" + changed + "/" + encodeURIComponent(mime) + "/" + encodeURIComponent(path)
}

function cachedPreview(path, modified, width, height) {
    const changed = modified ? modified.getTime() : 0
    return "image://thumb/cached/" + Math.floor(width) + "/" + Math.floor(height) + "/" + changed + "/" + encodeURIComponent(path)
}

// A picture as sharp as `px` pixels on its longest side, for the details.
function sharp(path, mime, px, modified) {
    const changed = modified ? modified.getTime() : 0
    return "image://thumb/sharp/" + px + "/" + changed + "/" + encodeURIComponent(mime) + "/" + encodeURIComponent(path)
}

// A text file's first lines on a page in the theme's colors.
function page(path, px, modified, paper, ink) {
    const changed = modified ? modified.getTime() : 0
    const hex = (color) => String(color).slice(1)
    return "image://thumb/page/" + px + "/" + changed + "/" + hex(paper) + "/" + hex(ink) + "/" + encodeURIComponent(path)
}

// The glyph name for a file's kind, shared across list, columns, grid and details.
function kindGlyph(kind) {
    switch (kind) {
    case "folder": return "folder"
    case "image": return "pictures"
    case "video": return "videos"
    case "audio": return "music"
    case "pdf":
    case "text":
    case "document": return "documents"
    case "code": return "code"
    case "archive": return "archive"
    case "disc": return "disc"
    case "spreadsheet": return "spreadsheet"
    case "presentation": return "presentation"
    case "font": return "font"
    case "database": return "database"
    case "package": return "package"
    case "executable": return "executable"
    default: return "file"
    }
}

// The glyph name for an item (a folder, a plugin's item, or a file by its kind).
function itemGlyph(item, kind) {
    if (!item)
        return "file"
    const k = kind || item.kind
    if (k === "folder" || (!kind && item.isDir))
        return "folder"
    if (k === "item")
        return item.icon || "file"
    return kindGlyph(k)
}

// A key combination as people read it: "Ctrl + C", not "Ctrl+C".
function keys(text) {
    return text.replace(/(\S)\+(?=\S)/g, "$1 + ")
}

// Replaces a leading home folder with "~", matching PreviewPane.
function homeless(path, home) {
    return home && path && path.startsWith(home + "/") ? "~" + path.slice(home.length) : (path || "")
}
