// Theme watching follows Omacut (MIT, David Heinemeier Hansson).
#include "theme.h"
#include "pathwatch.h"

#include <QDir>
#include <QEvent>
#include <QFontDatabase>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>
#include <utility>
#include <fontconfig/fontconfig.h>

namespace {

// Used when Omarchy isn't installed: a neutral dark surface with Omarchy's
// fallback yellow accent, so the app still reads well on its own.
const QHash<QString, QColor> &fallbackColors() {
    static const QHash<QString, QColor> colors{
        {"accent", QColor("#FFD60A")},
        {"background", QColor("#16161a")},
        {"dark_background", QColor("#111114")},
        {"lighter_background", QColor("#232329")},
        {"foreground", QColor("#c8c8d0")},
        {"bright_foreground", QColor("#ececf1")},
        {"red", QColor("#f7768e")},
        {"yellow", QColor("#e0af68")},
        {"green", QColor("#9ece6a")},
        {"blue", QColor("#7aa2f7")},
        {"magenta", QColor("#bb9af7")},
        {"cyan", QColor("#7dcfff")},
        {"orange", QColor("#ff9e64")},
    };
    return colors;
}

double luminance(const QColor &c) {
    auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
}

QColor mix(const QColor &a, const QColor &b, double t) {
    return QColor::fromRgbF(a.redF() * (1 - t) + b.redF() * t, a.greenF() * (1 - t) + b.greenF() * t,
                            a.blueF() * (1 - t) + b.blueF() * t);
}

double ratio(const QColor &a, const QColor &b) {
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + .05) / (std::min(x, y) + .05);
}

// WCAG's minimum contrast for primary text, secondary metadata on themed
// surfaces, selected-row text (3:1 so saturated accents with white ink stay
// true to the theme while still blocking unreadable pairs), and surfaces.
constexpr double textFloor = 4.5;
constexpr double secondaryTextFloor = 3.0;
constexpr double selectedTextFloor = 3.0;
constexpr double surfaceFloor = 1.4;
// Default cap for small controls when Hyprland rounds windows and `[folio]`
// does not set `control-radius`.
constexpr int defaultControlRadiusCap = 4;
// The ground luminance where black and white read equally.
constexpr double midLuminance = .179;
// Bisection steps in ensureRatio, finer than one eight-bit level.
constexpr int bisectionSteps = 18;
// One eight-bit channel's range, so the rounding repair can never step further.
constexpr int channelRange = 255;

QColor compositeOver(const QColor &fg, double alpha, const QColor &bg) {
    if (alpha >= 1.0)
        return QColor(fg.red(), fg.green(), fg.blue());
    return mix(bg, fg, alpha);
}

// Pulls `surface` the least amount toward `bg` so both `fg` (at `fgNeed`) and
// `secondary` (at `secNeed`) remain readable on the same luminance side as
// `bg`, keeping the predicate monotonic and preserving the theme's polarity.
QColor ensureSurfaceReadable(const QColor &surface, const QColor &bg, const QColor &fg, const QColor &secondary) {
    const double fgLum = luminance(fg);
    const bool bgDarkerThanFg = luminance(bg) < fgLum;
    const double fgNeed = std::min(textFloor, ratio(fg, bg));
    const double secNeed = std::min(secondaryTextFloor, ratio(secondary, bg));
    const auto readable = [&](const QColor &c) {
        return ((luminance(c) < fgLum) == bgDarkerThanFg)
               && ratio(c, fg) >= fgNeed && ratio(c, secondary) >= secNeed;
    };
    if (readable(surface))
        return surface;
    double low = 0, high = 1;
    QColor best = bg;
    for (int i = 0; i < bisectionSteps; ++i) {
        const double middle = (low + high) / 2;
        const QColor candidate = mix(surface, bg, middle);
        if (readable(candidate)) {
            best = candidate;
            high = middle;
        } else {
            low = middle;
        }
    }
    best = QColor(best.red(), best.green(), best.blue());
    for (int i = 0; i < channelRange && !readable(best); ++i) {
        const auto stepToward = [](int from, int to) { return from < to ? from + 1 : from > to ? from - 1 : from; };
        const QColor next(stepToward(best.red(), bg.red()), stepToward(best.green(), bg.green()),
                          stepToward(best.blue(), bg.blue()));
        if (next == best)
            break;
        best = next;
    }
    return best;
}

double parseAlpha(const QString &value) {
    if (value.isEmpty())
        return 1.0;
    bool ok = false;
    const double parsed = value.toDouble(&ok);
    return ok && std::isfinite(parsed) ? std::clamp(parsed, 0.0, 1.0) : 1.0;
}

// Reads one `[section]` of an Omarchy `shell.toml` as key -> value. Quoted
// values and bare `#rrggbb` colors preserve `#` while stripping trailing `#`
// comments; empty values are ignored so they never clear a theme default.
QHash<QString, QString> readShellSection(const QString &path, QLatin1StringView section) {
    QHash<QString, QString> entries;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return entries;
    static const QRegularExpression bareHex(R"re(^(#[0-9a-fA-F]{6})(?:\s*(?:#.*)?)?$)re");
    bool inSection = false;
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith('#'))
            continue;
        if (line.startsWith('[')) {
            const qsizetype close = line.indexOf(']');
            const QString tail = close > 1 ? line.mid(close + 1).trimmed() : QString();
            inSection = close > 1 && (tail.isEmpty() || tail.startsWith('#'))
                        && line.mid(1, close - 1).trimmed() == section;
            continue;
        }
        if (!inSection)
            continue;
        const qsizetype eq = line.indexOf('=');
        if (eq <= 0)
            continue;
        const QString key = line.left(eq).trimmed();
        if (key.isEmpty() || key.startsWith('#'))
            continue;
        QString raw = line.mid(eq + 1).trimmed();
        QString value;
        if (raw.startsWith('"') || raw.startsWith('\'')) {
            const QChar quote = raw.at(0);
            const qsizetype close = raw.indexOf(quote, 1);
            if (close < 0)
                continue;
            const QString tail = raw.mid(close + 1).trimmed();
            if (!tail.isEmpty() && !tail.startsWith('#'))
                continue;
            value = raw.mid(1, close - 1).trimmed();
        } else if (const auto hex = bareHex.match(raw); hex.hasMatch()) {
            value = hex.captured(1);
        } else {
            if (const qsizetype comment = raw.indexOf('#'); comment >= 0)
                raw.truncate(comment);
            value = raw.trimmed();
        }
        if (!value.isEmpty())
            entries.insert(key, value);
    }
    return entries;
}

QString userShellConfigPath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
           + QStringLiteral("/omarchy/shell.toml");
}

// The ink when it already reads at need, else the least mix toward black or
// white that still does once rounded to eight-bit channels.
QColor ensureRatio(const QColor &ink, const QColor &ground, double need) {
    if (ratio(ink, ground) >= need)
        return ink;
    const QColor toward = luminance(ground) > midLuminance ? QColor(Qt::black) : QColor(Qt::white);
    double low = 0, high = 1;
    QColor best = toward;
    for (int i = 0; i < bisectionSteps; ++i) {
        const double middle = (low + high) / 2;
        const QColor candidate = mix(ink, toward, middle);
        if (ratio(candidate, ground) >= need) {
            best = candidate;
            high = middle;
        } else {
            low = middle;
        }
    }
    best = QColor(best.red(), best.green(), best.blue());
    const int step = toward == QColor(Qt::white) ? 1 : -1;
    for (int i = 0; i < channelRange && ratio(best, ground) < need; ++i) {
        const QColor next(qBound(0, best.red() + step, channelRange), qBound(0, best.green() + step, channelRange),
                          qBound(0, best.blue() + step, channelRange));
        if (next == best)
            break;
        best = next;
    }
    return best;
}

struct Palette {
    QHash<QString, QColor> colors;
    bool light = false;
};

Palette readPalette(const QString &path) {
    Palette palette;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return palette;
    const QString text = QString::fromUtf8(file.readAll());
    static const QRegularExpression colorLine(R"re(^\s*([a-z_]+)\s*=\s*["'](#[0-9a-fA-F]{6})["'])re",
                                              QRegularExpression::MultilineOption);
    for (auto it = colorLine.globalMatch(text); it.hasNext();) {
        const auto match = it.next();
        palette.colors.insert(match.captured(1), QColor(match.captured(2)));
    }
    static const QRegularExpression modeLine(R"re(^\s*mode\s*=\s*["']light["'])re",
                                             QRegularExpression::MultilineOption);
    palette.light = modeLine.match(text).hasMatch();
    return palette;
}

} // namespace

Theme::Theme(const QString &directory, QObject *parent, const QString &hyprctl, const QString &events)
    : QObject(parent),
      m_directory(directory.isEmpty() ? QDir::homePath() + "/.local/state/omarchy/current" : directory) {
    m_fontFamily = QGuiApplication::font().family();
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &Theme::reload);

    // User-level `~/.config/omarchy/shell.toml` overrides live apart from the
    // theme directory, so edits there update `[folio]` tokens and `[font]`
    // size without spawning `hyprctl` or reloading fontconfig.
    m_shellDebounce.setSingleShot(true);
    m_shellDebounce.setInterval(80);
    const auto onShellWatchChanged = [this] {
        watchShellConfig();
        m_shellDebounce.start();
    };
    connect(&m_shellWatcher, &QFileSystemWatcher::directoryChanged, this, onShellWatchChanged);
    connect(&m_shellWatcher, &QFileSystemWatcher::fileChanged, this, onShellWatchChanged);
    connect(&m_shellDebounce, &QTimer::timeout, this, &Theme::reloadShell);
    watchShellConfig();

    // Corners follow Hyprland's effective rounding, which themes and personal
    // overrides can both set, so ask hyprctl rather than reading its config.
    // Without Hyprland the corners stay sharp, like Omarchy's default.
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl
              : directory.isEmpty() && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE")
                  ? QStandardPaths::findExecutable("hyprctl") : QString();
    m_roundingTimeout.setSingleShot(true);
    m_roundingTimeout.setInterval(500);
    connect(&m_roundingTimeout, &QTimer::timeout, &m_roundingProcess, &QProcess::kill);
    connect(&m_roundingProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        m_roundingTimeout.stop();
        // No finished() follows a start that failed, and another try would
        // fail the same way.
        if (error == QProcess::FailedToStart)
            m_roundingAgain = false;
    });
    connect(&m_roundingProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_roundingTimeout.stop();
        // Asked again meanwhile: what this read says may already be old.
        if (std::exchange(m_roundingAgain, false)) {
            refreshRounding();
            return;
        }
        const auto value = QJsonDocument::fromJson(m_roundingProcess.readAllStandardOutput()).object().value("int");
        if (code != 0 || status != QProcess::NormalExit || !value.isDouble() || value.toInt(-1) < 0)
            return;
        if (value.toInt() != m_radius) {
            m_radius = value.toInt();
            recomputeControlRadius();
            emit changed();
        }
    });
    if (!m_hyprctl.isEmpty()) {
        // Read again when Hyprland has read its config again, which is how a
        // theme switch or an edit reaches the rounding, rather than asking
        // every second. A change made live (hyprctl eval) says nothing, so
        // it's read again when Folio is back too.
        const QString socket = !events.isEmpty() || !hyprctl.isEmpty()
                                   ? events
                                   : qEnvironmentVariable("XDG_RUNTIME_DIR") + "/hypr/"
                                         + qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE") + "/.socket2.sock";
        connect(&m_events, &QLocalSocket::readyRead, this, [this] {
            bool reloaded = false;
            while (m_events.canReadLine())
                reloaded |= m_events.readLine().startsWith("configreloaded>>");
            if (reloaded)
                refreshRounding();
        });
        m_events.connectToServer(socket, QIODevice::ReadOnly);
        connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive)
                refreshRounding();
        });
    }
    recomputeColors();
    reload();
}

Theme::~Theme() {
    // Ending a read here must not start another, nor reach members
    // already gone.
    disconnect(&m_roundingProcess, nullptr, this, nullptr);
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingProcess.kill();
        m_roundingProcess.waitForFinished(1000);
    }
}

void Theme::refreshRounding() {
    if (m_hyprctl.isEmpty())
        return;
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingAgain = true;
        return;
    }
    m_roundingProcess.start(m_hyprctl, {"-j", "getoption", "decoration:rounding"});
    m_roundingTimeout.start();
}

QColor Theme::color(const QString &key) const {
    if (const auto it = m_colors.constFind(key); it != m_colors.constEnd())
        return *it;
    // Older themes may lack the derived backgrounds; fall back to the base.
    if (key.endsWith("background") && m_colors.contains("background"))
        return m_colors.value("background");
    if (key.endsWith("foreground") && m_colors.contains("foreground"))
        return m_colors.value("foreground");
    return fallbackColors().value(key, QColor("#888888"));
}

QColor Theme::resolveStyleColor(const QString &value) const {
    if (value.isEmpty())
        return {};
    static const QRegularExpression hexRe(R"re(^#[0-9a-fA-F]{6}$)re");
    if (hexRe.match(value).hasMatch())
        return QColor(value);
    QString key = value.toLower();
    // Accept the shell's common role aliases alongside colors.toml keys.
    if (key == QLatin1String("text"))
        key = QStringLiteral("foreground");
    else if (key == QLatin1String("urgent"))
        key = QStringLiteral("red");
    if (key == QLatin1String("accent_foreground"))
        return m_accentForeground;
    if (key == QLatin1String("secondary_foreground"))
        return m_secondaryForeground;
    if (key == QLatin1String("lighter_background"))
        return m_lighterBackground;
    if (m_colors.contains(key) || fallbackColors().contains(key)
        || key == QLatin1String("darker_background") || key == QLatin1String("dark_foreground")
        || key == QLatin1String("light_foreground"))
        return color(key);
    return {};
}

QHash<QString, QString> Theme::readFolioStyle() const {
    QHash<QString, QString> merged = readShellSection(m_directory + QStringLiteral("/theme/shell.toml"),
                                                      QLatin1StringView("folio"));
    const QHash<QString, QString> user = readShellSection(userShellConfigPath(), QLatin1StringView("folio"));
    for (auto it = user.constBegin(); it != user.constEnd(); ++it)
        merged.insert(it.key(), it.value());
    return merged;
}

void Theme::recomputeControlRadius() {
    const QString raw = m_folioStyle.value(QStringLiteral("control-radius"));
    bool ok = false;
    const int parsed = raw.toInt(&ok);
    m_controlRadius = !raw.isEmpty() && ok && parsed >= 0 ? parsed : qMin(defaultControlRadiusCap, m_radius);
}

// Derived colors are computed once per palette load so QML bindings don't
// rerun luminance and WCAG contrast bisection on every tile or tooltip read.
void Theme::recomputeColors() {
    const QColor bg = background();
    const QColor fg = foreground();
    const QColor lighter = color("lighter_background");
    m_lighterBackground = qAbs(luminance(lighter) - luminance(bg)) > 0.004 ? lighter : mix(bg, fg, 0.08);
    // Black or white, whichever reads on the accent (WCAG relative luminance).
    m_accentForeground = luminance(accent()) > midLuminance ? QColor("black") : QColor("white");
    // Themes' own dim foregrounds are often too faint for small text, so derive a
    // secondary color by mixing the foreground toward the background, keeping
    // roughly a 4.5:1 contrast for metadata and labels.
    m_secondaryForeground = mix(bg, fg, 0.68);
    // A tooltip is a small surface over the pane: darker in light themes,
    // lighter in dark ones, lifted just enough to read as a card.
    const QColor tipBase = m_light ? darkBackground() : m_lighterBackground;
    m_tooltipBackground = ensureRatio(tipBase, bg, surfaceFloor);
    // Tooltip words: the theme's foreground, raised to textFloor on that surface.
    m_tooltipForeground = ensureRatio(fg, m_tooltipBackground, textFloor);
    // A folder card's fill: the lighter background, raised to surfaceFloor so the
    // card stands off the pane on themes where the two nearly match (#24).
    m_folderFill = ensureRatio(m_lighterBackground, bg, surfaceFloor);

    // Optional `[folio]` overrides from `shell.toml`. Unset values resolve to
    // Folio's exact defaults without passing through a floor.
    const auto resolveSurface = [&](const QString &key, const QString &alphaKey) {
        const QColor raw = resolveStyleColor(m_folioStyle.value(key));
        if (!raw.isValid())
            return bg;
        const QColor composited = compositeOver(raw, parseAlpha(m_folioStyle.value(alphaKey)), bg);
        return ensureSurfaceReadable(composited, bg, fg, m_secondaryForeground);
    };
    m_sidebarBackground = resolveSurface(QStringLiteral("sidebar-background"),
                                         QStringLiteral("sidebar-background-alpha"));
    m_toolbarBackground = resolveSurface(QStringLiteral("toolbar-background"),
                                         QStringLiteral("toolbar-background-alpha"));

    const QColor selBgRaw = resolveStyleColor(m_folioStyle.value(QStringLiteral("selected-background")));
    const QColor selFgRaw = resolveStyleColor(m_folioStyle.value(QStringLiteral("selected-foreground")));
    if (selBgRaw.isValid()) {
        const double selAlpha = parseAlpha(m_folioStyle.value(QStringLiteral("selected-background-alpha")));
        const QColor effectiveBg = compositeOver(selBgRaw, selAlpha, bg);
        // Switch row icons, metadata, arrows and menu shortcuts to
        // selectedForeground whenever the composited fill drops regular
        // foreground, secondary or accent inks below their readability floor.
        const double fgNeed = std::min(textFloor, ratio(fg, bg));
        const double secNeed = std::min(secondaryTextFloor, ratio(m_secondaryForeground, bg));
        const double accentNeed = std::min(secondaryTextFloor, ratio(accent(), bg));
        m_selectedFilled = ratio(fg, effectiveBg) < fgNeed
                           || ratio(m_secondaryForeground, effectiveBg) < secNeed
                           || ratio(accent(), effectiveBg) < accentNeed;
        m_hasSelectedForeground = true;
        m_selectedBackground = QColor(selBgRaw.red(), selBgRaw.green(), selBgRaw.blue());
        m_selectedBackground.setAlphaF(float(selAlpha));
        m_selectedForeground = selFgRaw.isValid()
                                   ? ensureRatio(selFgRaw, effectiveBg, selectedTextFloor)
                                   : (luminance(effectiveBg) > midLuminance ? QColor("black") : QColor("white"));
    } else {
        m_selectedFilled = false;
        m_hasSelectedForeground = selFgRaw.isValid();
        m_selectedBackground = accent();
        m_selectedBackground.setAlphaF(0.18f);
        const QColor effectiveBg = compositeOver(m_selectedBackground, 0.18, bg);
        m_selectedForeground = selFgRaw.isValid()
                                   ? ensureRatio(selFgRaw, effectiveBg, selectedTextFloor)
                                   : accent();
    }
    recomputeControlRadius();
}

void Theme::reload() {
    refreshRounding();
    // A theme switch replaces symlinks and files, so watch the parents too and
    // re-arm after every change. Watching the nearest existing ancestor means
    // installing Omarchy later works without restarting the app.
    armPathWatch(m_watcher, {m_directory, m_directory + "/theme", m_directory + "/theme/colors.toml",
                             m_directory + "/theme/shell.toml"}, true);

    const Palette palette = readPalette(m_directory + "/theme/colors.toml");
    const QHash<QString, QString> style = readFolioStyle();
    if (palette.colors != m_colors || palette.light != m_light || style != m_folioStyle) {
        m_colors = palette.colors;
        m_light = palette.light;
        m_folioStyle = style;
        recomputeColors();
        emit changed();
    }
    if (m_followingFont)
        readSystemFont(false);
}

void Theme::reloadShell() {
    const QHash<QString, QString> style = readFolioStyle();
    if (style != m_folioStyle) {
        m_folioStyle = style;
        recomputeColors();
        emit changed();
    }
    if (m_followingFont)
        readSystemFont(false);
}

// Folio's text sizes are drawn for Omarchy's default text size, 11pt, at
// which its base text is 13px; the system's size scales them from 0.75x up to
// 2.0x so every stop of `omarchy display text size` (9–20px) and accessibility
// scaling fits without clipping.
static constexpr qreal designPoints = 11;
static constexpr int designPixels = 13;
// Omarchy's shell text size (`omarchy display text size`) anchors 12px == 1.0.
static constexpr qreal shellDefaultPixels = 12;
static constexpr qreal minTextScale = 0.75;
static constexpr qreal maxTextScale = 2.0;

qreal Theme::textScaleFor(qreal points) {
    return points > 0 ? std::clamp(points / designPoints, minTextScale, maxTextScale) : 1.0;
}

qreal Theme::shellTextScale(const QString &shellConfig) {
    const QHash<QString, QString> font = readShellSection(shellConfig, QLatin1StringView("font"));
    bool ok = false;
    const qreal pixels = font.value(QStringLiteral("base-size")).toDouble(&ok);
    return ok && std::isfinite(pixels) && pixels > 0
               ? std::clamp(pixels / shellDefaultPixels, minTextScale, maxTextScale)
               : 0;
}

static QString matchFamily(FcConfig *config, const QString &family) {
    QString resolved = family;
    if (FcPattern *pattern = FcNameParse(reinterpret_cast<const FcChar8 *>(family.toUtf8().constData()))) {
        FcConfigSubstitute(config, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);
        FcResult result;
        if (FcPattern *match = FcFontMatch(config, pattern, &result)) {
            FcChar8 *name = nullptr;
            if (FcPatternGetString(match, FC_FAMILY, 0, &name) == FcResultMatch && name)
                resolved = QString::fromUtf8(reinterpret_cast<const char *>(name));
            FcPatternDestroy(match);
        }
        FcPatternDestroy(pattern);
    }
    return resolved;
}

QString Theme::resolveFamily(const QString &family) {
    // Asked of a configuration loaded afresh, rather than of the one Qt read
    // when Folio started, so a choice made since (omarchy-font-set) counts,
    // and Qt's own is left alone.
    FcConfig *config = FcInitLoadConfigAndFonts();
    if (!config)
        return family;
    const QString resolved = matchFamily(config, family);
    FcConfigDestroy(config);
    return resolved;
}

void Theme::watchShellConfig() {
    // omarchy-display-text-size replaces `~/.config/omarchy/shell.toml` via
    // atomic rename (mktemp + mv), so watch its directory (or nearest existing
    // ancestor when Omarchy's config dir isn't made yet) and re-arm on change.
    const QString config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    armPathWatch(m_shellWatcher, {config + "/omarchy", config + "/omarchy/shell.toml"}, false);
}

void Theme::watchFontConfig() {
    // omarchy-font-set rewrites `~/.config/fontconfig/fonts.conf`.
    const QString config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    armPathWatch(m_fontWatcher, {config + "/fontconfig", config + "/fontconfig/fonts.conf"}, false);
}

void Theme::followSystemFont() {
    m_followingFont = true;
    m_fontDebounce.setSingleShot(true);
    m_fontDebounce.setInterval(80);
    connect(&m_fontDebounce, &QTimer::timeout, this, [this] { readSystemFont(true); });
    const QString config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    QDir().mkpath(config + "/fontconfig");
    watchFontConfig();
    const auto onFontWatchChanged = [this] {
        watchFontConfig();
        m_fontDebounce.start();
    };
    connect(&m_fontWatcher, &QFileSystemWatcher::directoryChanged, this, onFontWatchChanged);
    connect(&m_fontWatcher, &QFileSystemWatcher::fileChanged, this, onFontWatchChanged);

    // The platform theme (qtengine) tells each window when its fonts change.
    qApp->installEventFilter(this);
    // At startup Qt has already loaded the current fontconfig; only live
    // changes need to parse fontconfig and all system fonts afresh.
    readSystemFont(false);
}

bool Theme::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::ThemeChange)
        m_fontDebounce.start();
    return QObject::eventFilter(watched, event);
}

qreal Theme::effectiveTextScale(qreal fixedPoints) const {
    if (const qreal scale = shellTextScale(userShellConfigPath()); scale > 0)
        return scale;
    if (const qreal scale = shellTextScale(m_directory + "/theme/shell.toml"); scale > 0)
        return scale;
    const qreal points = fixedPoints > 0 ? fixedPoints : designPoints;
    return textScaleFor(points);
}

void Theme::readSystemFont(bool reloadConfig) {
    const QFont fixed = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    // A size-only update keeps the family last resolved: the configuration
    // Qt started with may predate a fonts.conf change resolved since.
    QString family = !reloadConfig && fixed.family() == m_requestedFamily ? m_resolvedFamily : QString();
    if (family.isEmpty() && !reloadConfig) {
        if (FcConfig *current = FcConfigGetCurrent())
            family = matchFamily(current, fixed.family());
    }
    if (family.isEmpty())
        family = resolveFamily(fixed.family());
    m_requestedFamily = fixed.family();
    m_resolvedFamily = family;
    const qreal scale = effectiveTextScale(fixed.pointSizeF());
    QFont font(family);
    font.setStyleHint(QFont::Monospace);
    font.setPixelSize(qRound(designPixels * scale));
    // New controls and dialogs take the application's font; what's on screen
    // follows fontFamily and textScale.
    if (font != QGuiApplication::font())
        QGuiApplication::setFont(font);
    if (family != m_fontFamily || !qFuzzyCompare(scale, m_textScale)) {
        m_fontFamily = family;
        m_textScale = scale;
        emit fontChanged();
    }
}
