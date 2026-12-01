.pragma library

// Annulus geometry, format conversion matrix, and action dispatch for
// ActionWheel.qml. A library can't see context properties, so callers pass
// `pane`, `backend`, and `fileOps`.
var GEOMETRY = {
    inner: 48.64,
    outer: 119.52,
    backdrop: 125.92,
    gap: 4,
    corner: 20.16,
    labelInner: 40
}

// ImageMagick handles images and PDF; FFmpeg handles audio, video, and GIF.
var IMAGES = ["jpg", "jpeg", "png", "webp", "heic", "tiff", "svg", "avif", "bmp"]
var IMAGE_TARGETS = ["jpg", "png", "webp", "heic", "tiff", "avif", "bmp", "pdf"]
var AUDIO = ["mp3", "m4a", "wav", "flac", "ogg", "opus", "aiff", "wma"]
var VIDEO = ["mp4", "mov", "mkv", "webm", "avi", "wmv"]
var INPUT_ONLY = ["rar", "ppt", "xls", "rtf", "rtfd", "textClipping"]

var LABELS = {
    jpg: "JPEG", png: "PNG", webp: "WebP", heic: "HEIC", tiff: "TIFF",
    avif: "AVIF", bmp: "BMP", pdf: "PDF", mp3: "MP3", m4a: "M4A",
    wav: "WAV", flac: "FLAC", ogg: "OGG", opus: "Opus", aiff: "AIFF",
    wma: "WMA", mp4: "MP4", mov: "MOV", mkv: "MKV", webm: "WebM",
    avi: "AVI", wmv: "WMV", gif: "GIF"
}

function normalizeExt(ext) {
    var e = String(ext || "").toLowerCase().replace(/^\./, "")
    return e === "jpeg" ? "jpg" : e
}

function extensionOf(name) {
    var s = String(name || "")
    var slash = s.lastIndexOf("/")
    var dot = s.lastIndexOf(".")
    return dot > slash + 1 ? s.substring(dot + 1).toLowerCase() : ""
}

function conversionFormats(ext) {
    var e = normalizeExt(ext)
    var targets = []
    if (IMAGES.indexOf(e) >= 0) targets = IMAGE_TARGETS
    else if (AUDIO.indexOf(e) >= 0) targets = AUDIO
    else if (VIDEO.indexOf(e) >= 0) targets = VIDEO.concat(["gif", "mp3"])
    else if (e === "gif") targets = VIDEO
    else if (e === "pdf") targets = ["jpg", "png"]
    else return []

    var out = []
    for (var i = 0; i < targets.length; ++i) {
        var fmt = targets[i]
        if (fmt !== e && INPUT_ONLY.indexOf(fmt) < 0 && out.indexOf(fmt) < 0)
            out.push(fmt)
    }
    return out
}

function formatLabel(fmt) {
    return LABELS[fmt] || String(fmt).toUpperCase()
}

function formatGlyph(fmt) {
    if (IMAGES.indexOf(fmt) >= 0) return "pictures"
    if (AUDIO.indexOf(fmt) >= 0) return "music"
    if (VIDEO.indexOf(fmt) >= 0 || fmt === "gif") return "videos"
    return "documents"
}

function singleItem(pane, backend) {
    if (!pane || !backend || !backend.folder) return null
    var selCount = backend.folder.selectedCount
    if (selCount > 1) return null
    if (selCount === 1) {
        var selPaths = backend.folder.selectedPaths()
        if (selPaths.length !== 1) return null
        var idx = backend.folder.indexOfPath(selPaths[0])
        return idx >= 0 ? backend.folder.get(idx) : null
    }
    return pane.current && pane.current.path ? pane.current : null
}

function conversionTarget(pane, backend) {
    if (!pane || pane.inTrash || pane.inView) return null
    var row = singleItem(pane, backend)
    if (!row || !row.path || row.isDir || row.kind === "item") return null
    if (row.path.indexOf("/") !== 0) return null
    return row
}

function canConvert(pane, backend) {
    var target = conversionTarget(pane, backend)
    if (!target) return false
    var ext = target.extension || extensionOf(target.name || target.path)
    return conversionFormats(ext).length > 0
}

function terminalFolder(pane, backend) {
    if (!pane || !backend || pane.inTrash || pane.inView) return ""
    var single = singleItem(pane, backend)
    if (single && single.isDir && single.path && single.path.indexOf("/") === 0)
        return single.path
    if (backend.path && backend.path.indexOf("/") === 0)
        return backend.path
    if (single && single.path && single.path.indexOf("/") === 0) {
        var slash = single.path.lastIndexOf("/")
        return slash > 0 ? single.path.substring(0, slash) : "/"
    }
    return ""
}

function itemsFor(mode, pane, backend, fileOps) {
    if (mode === "convert") {
        var target = conversionTarget(pane, backend)
        if (!target) return []
        var ext = target.extension || extensionOf(target.name || target.path)
        var fmts = conversionFormats(ext)
        var sub = []
        for (var i = 0; i < fmts.length; ++i) {
            var f = fmts[i]
            sub.push({
                id: "convert:" + f,
                format: f,
                label: formatLabel(f),
                glyph: formatGlyph(f)
            })
        }
        return sub
    }

    var inTrash = !!(pane && pane.inTrash)
    var inView = !!(pane && pane.inView)
    var paths = pane && pane.selectedPaths ? pane.selectedPaths() : []
    var single = singleItem(pane, backend)
    var archives = !inTrash && !inView && paths.length > 0 && fileOps && fileOps.canExtract
                   ? fileOps.canExtract(paths) : false
    var actions = []

    if (!inView)
        actions.push({ id: "copy", label: qsTr("Copy"), glyph: "copy" })
    if (!inTrash && !inView)
        actions.push({ id: "cut", label: qsTr("Cut"), glyph: "cut" })
    if (!inView)
        actions.push({ id: "copyPath", label: qsTr("Copy Path"), glyph: "file-text" })
    if (!inView && single && single.path)
        actions.push({ id: "preview", label: qsTr("Preview"), glyph: "eye" })
    if (!inTrash && !inView && paths.length > 0) {
        actions.push(archives
            ? { id: "extract", label: qsTr("Extract"), glyph: "archive" }
            : { id: "compress", label: qsTr("Compress"), glyph: "archive" })
    }
    if (canConvert(pane, backend))
        actions.push({ id: "convert", label: qsTr("Convert"), glyph: "sliders", sub: "convert" })
    if (terminalFolder(pane, backend).length > 0)
        actions.push({ id: "terminal", label: qsTr("Terminal"), glyph: "terminal" })

    return actions
}

// Middle of sector `index` out of `count`: sector 0 sits at the top (or left
// for 3 sectors), running clockwise in screen coordinates.
function angleFor(index, count) {
    return (count === 3 ? Math.PI : Math.PI / 2) - (Math.PI * 2 * index) / count
}

function pointAt(radius, angle) {
    return { x: Math.cos(angle) * radius, y: -Math.sin(angle) * radius }
}

function sectorPath(index, count, cx, cy) {
    var geometry = GEOMETRY
    var middle = angleFor(index, count)
    var step = (Math.PI * 2) / count
    var left = middle - step / 2
    var right = middle + step / 2
    function corner(radius) {
        return Math.asin(Math.min(0.95, geometry.gap / 2 / Math.max(radius, geometry.gap / 2 + 0.01)))
    }
    var outerLeft = left + corner(geometry.outer)
    var outerRight = right - corner(geometry.outer)
    var innerLeft = left + corner(geometry.inner)
    var innerRight = right - corner(geometry.inner)
    var outerFillet = Math.min(0.15, (outerRight - outerLeft) * 0.24)
    var innerFillet = Math.min(0.18, (innerRight - innerLeft) * 0.18)
    var innerWide = geometry.inner / Math.max(0.01, Math.cos(innerFillet))
    var innerEdge = innerWide + geometry.inner * Math.tan(innerFillet)
    var outerInset = geometry.outer - geometry.corner
    function at(radius, angle) {
        var point = pointAt(radius, angle)
        return (point.x + cx).toFixed(4) + " " + (point.y + cy).toFixed(4)
    }
    var outerArc = outerRight - outerFillet - (outerLeft + outerFillet) > Math.PI ? 1 : 0
    var innerArc = innerRight - innerFillet - (innerLeft + innerFillet) > Math.PI ? 1 : 0
    return "M " + at(innerEdge, left + corner(innerEdge))
        + " L " + at(outerInset, left + corner(outerInset))
        + " Q " + at(geometry.outer, outerLeft) + " " + at(geometry.outer, outerLeft + outerFillet)
        + " A " + geometry.outer + " " + geometry.outer + " 0 " + outerArc + " 0 "
        + at(geometry.outer, outerRight - outerFillet)
        + " Q " + at(geometry.outer, outerRight) + " " + at(outerInset, right - corner(outerInset))
        + " L " + at(innerEdge, right - corner(innerEdge))
        + " Q " + at(innerWide, right - corner(innerWide)) + " " + at(geometry.inner, innerRight - innerFillet)
        + " A " + geometry.inner + " " + geometry.inner + " 0 " + innerArc + " 1 "
        + at(geometry.inner, innerLeft + innerFillet)
        + " Q " + at(innerWide, left + corner(innerWide)) + " " + at(innerEdge, left + corner(innerEdge))
        + " Z"
}

function indexAt(x, y, count) {
    if (!count || count < 1) return -1
    var radius = Math.hypot(x, y)
    if (radius < GEOMETRY.inner || radius > GEOMETRY.outer)
        return -1
    var angle = Math.atan2(-y, x)
    var step = (Math.PI * 2) / count
    var turned = (((angleFor(0, count) - angle) % (Math.PI * 2)) + Math.PI * 2) % (Math.PI * 2)
    var index = Math.round(turned / step) % count
    var middle = angleFor(index, count)
    var off = Math.abs(Math.atan2(Math.sin(angle - middle), Math.cos(angle - middle)))
    return off > step / 2 - Math.asin(GEOMETRY.gap / 2 / radius) ? -1 : index
}

function labelPoint(index, count) {
    var radius = GEOMETRY.labelInner + (GEOMETRY.outer - GEOMETRY.labelInner) * 0.56
    return pointAt(radius, angleFor(index, count))
}

function centerText(index, mode, items) {
    var list = items || []
    if (index >= 0 && index < list.length)
        return list[index].label
    return mode === "convert" ? qsTr("Convert") : qsTr("Actions")
}

function centerSubText(index, mode, items) {
    var list = items || []
    if (index >= 0 && index < list.length) {
        if (mode === "convert") return qsTr("Enter to convert")
        return list[index].sub ? qsTr("Enter for options") : qsTr("Enter to run")
    }
    if (mode === "convert") return qsTr("Esc to go back")
    return qsTr("%Ln actions", "", list.length)
}

function run(action, pane, backend, fileOps) {
    if (!action || !pane || !backend || !fileOps) return ""
    if (action.id === "convert" || action.sub === "convert")
        return "convert"
    if (action.id && action.id.indexOf("convert:") === 0) {
        var fmt = action.format || action.id.substring(8)
        var target = conversionTarget(pane, backend)
        if (!target || !target.path) return ""
        fileOps.convert(target.path, fmt, false)
        return "convert:" + fmt
    }
    var paths = pane.selectedPaths ? pane.selectedPaths() : []
    if (action.id === "copy") {
        fileOps.copy(paths)
        return "copy"
    }
    if (action.id === "cut") {
        fileOps.cut(paths)
        return "cut"
    }
    if (action.id === "copyPath") {
        fileOps.yank(paths.length > 0 ? paths : [backend.path])
        return "copyPath"
    }
    if (action.id === "preview") {
        var single = singleItem(pane, backend)
        if (single && single.path)
            backend.togglePreview(single.path)
        return "preview"
    }
    if (action.id === "compress") {
        fileOps.compress(paths)
        return "compress"
    }
    if (action.id === "extract") {
        fileOps.extract(paths)
        return "extract"
    }
    if (action.id === "terminal") {
        var folder = terminalFolder(pane, backend)
        if (folder.length > 0)
            fileOps.openTerminal(folder)
        return "terminal"
    }
    return ""
}
