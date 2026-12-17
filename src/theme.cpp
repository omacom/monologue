// Theme watching follows Omacut (MIT, David Heinemeier Hansson).
#include "theme.h"
#include <QColor>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <cmath>
#include <fontconfig/fontconfig.h>

// The family fontconfig's monospace names now, from its configuration loaded
// afresh: the one Qt read at startup predates any `omarchy font set` since.
static QString monospaceFamily() {
    QString family = "monospace";
    FcConfig *config = FcInitLoadConfigAndFonts();
    FcPattern *pattern = FcNameParse(reinterpret_cast<const FcChar8 *>("monospace"));
    if (config && pattern) {
        FcConfigSubstitute(config, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);
        FcResult result;
        if (FcPattern *match = FcFontMatch(config, pattern, &result)) {
            FcChar8 *name = nullptr;
            if (FcPatternGetString(match, FC_FAMILY, 0, &name) == FcResultMatch && name)
                family = QString::fromUtf8(reinterpret_cast<const char *>(name));
            FcPatternDestroy(match);
        }
    }
    if (pattern) FcPatternDestroy(pattern);
    if (config) FcConfigDestroy(config);
    return family;
}

Theme::Theme(const QString &directory, QObject *parent, const QString &hyprctl) : QObject(parent),
    m_directory(directory.isEmpty() ? QDir::homePath() + "/.local/state/omarchy/current" : directory),
    // `omarchy display text size` writes the user's override here; tests keep
    // theirs beside the theme directory.
    m_shellConfig(directory.isEmpty() ? QDir::homePath() + "/.config/omarchy/shell.toml" : directory + "/shell.toml") {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &Theme::reload);
    // Query the effective setting: themes and personal overrides can both set
    // rounding. Never execute or attempt to interpret Hyprland's Lua config.
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl : directory.isEmpty() && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE") ? QStandardPaths::findExecutable("hyprctl") : QString();
    m_roundingTimeout.setSingleShot(true);
    m_roundingTimeout.setInterval(500);
    connect(&m_roundingTimeout, &QTimer::timeout, &m_roundingProcess, &QProcess::kill);
    connect(&m_roundingProcess, &QProcess::errorOccurred, this, [this] { m_roundingTimeout.stop(); });
    connect(&m_roundingProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_roundingTimeout.stop();
        const auto value = QJsonDocument::fromJson(m_roundingProcess.readAllStandardOutput()).object().value("int");
        if(code != 0 || status != QProcess::NormalExit || !value.isDouble() || value.toInt(-1) < 0) return;
        const int radius = value.toInt();
        if(radius != m_radius) { m_radius = radius; emit changed(); }
    });
    m_roundingPoll.setInterval(1000);
    connect(&m_roundingPoll, &QTimer::timeout, this, &Theme::refreshRounding);
    if(!m_hyprctl.isEmpty()) m_roundingPoll.start();
    reload();
}
Theme::~Theme() {
    if(m_roundingProcess.state() != QProcess::NotRunning) { m_roundingProcess.kill(); m_roundingProcess.waitForFinished(1000); }
}
void Theme::refreshRounding() {
    if(m_hyprctl.isEmpty() || m_roundingProcess.state() != QProcess::NotRunning) return;
    m_roundingProcess.start(m_hyprctl, {"-j", "getoption", "decoration:rounding"});
    m_roundingTimeout.start();
}

QString Theme::readAccent(const QString &path) {
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression expression(R"re(^\s*accent\s*=\s*["'](#[0-9a-fA-F]{6})["']\s*(?:#.*)?$)re",
                                                   QRegularExpression::MultilineOption);
        const auto match = expression.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch()) return match.captured(1);
    }
    return "#FFD60A";
}

// Omarchy themes say whether they're light; anything else, or no Omarchy, is dark.
bool Theme::readLight(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    static const QRegularExpression expression(R"re(^\s*mode\s*=\s*["']light["']\s*(?:#.*)?$)re",
                                               QRegularExpression::MultilineOption);
    return expression.match(QString::fromUtf8(file.readAll())).hasMatch();
}

int Theme::readBaseSize(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return 0;
    bool inFont = false;
    static const QRegularExpression section(R"re(^\s*\[([^\]]*)\])re");
    static const QRegularExpression baseSize(R"re(^\s*base-size\s*=\s*([0-9]+))re");
    for (const QString &line : QString::fromUtf8(file.readAll()).split('\n')) {
        if (const auto match = section.match(line); match.hasMatch()) inFont = match.captured(1).trimmed() == "font";
        else if (const auto match = baseSize.match(line); inFont && match.hasMatch()) return match.captured(1).toInt();
    }
    return 0;
}

QString Theme::contrastingColor(const QString &color) {
    const QColor c(color);
    auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    const double luminance = .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
    return luminance > .179 ? "black" : "white";
}
QString Theme::foreground() const { return contrastingColor(m_accent); }

void Theme::reload() {
    refreshRounding();
    const auto paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty()) m_watcher.removePaths(paths);
    // Watch the parent too: the current or theme symlink can be replaced, and
    // installing Omarchy later should work without restarting this application.
    QString ancestor = m_directory;
    while (!QFileInfo::exists(ancestor) && ancestor != "/") ancestor = QFileInfo(ancestor).absolutePath();
    // `omarchy font set` rewrites fonts.conf and `omarchy display text size`
    // replaces shell.toml, so those are watched beside the theme. The
    // fontconfig directory is made if missing, so a first fonts.conf is seen.
    const QString fontconfig = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/fontconfig";
    QDir().mkpath(fontconfig);
    QStringList candidates{ancestor, QFileInfo(ancestor).absolutePath(), m_directory,
                           m_directory + "/theme", m_directory + "/theme/colors.toml", m_directory + "/theme/shell.toml",
                           QFileInfo(m_shellConfig).absolutePath(), m_shellConfig,
                           fontconfig, fontconfig + "/fonts.conf"};
    candidates.removeDuplicates();
    for (const auto &path : candidates)
        if (QFileInfo::exists(path)) m_watcher.addPath(path);
    // The user's override wins, then the theme's, then the shell's default,
    // the same order the Omarchy shell resolves it in.
    int textSize = readBaseSize(m_shellConfig);
    if (textSize <= 0) textSize = readBaseSize(m_directory + "/theme/shell.toml");
    if (textSize <= 0) textSize = 12;
    // At startup Qt resolves monospace itself; only a later change to
    // fonts.conf needs it resolved afresh.
    const QDateTime fontsConf = QFileInfo(fontconfig + "/fonts.conf").lastModified();
    const QString fontFamily = m_fontFamily.isEmpty() ? QStringLiteral("monospace")
                             : fontsConf != m_fontsConf ? monospaceFamily() : m_fontFamily;
    m_fontsConf = fontsConf;
    const bool fontChanged = fontFamily != m_fontFamily || textSize != m_textSize;
    if (fontChanged) {
        // Text outside the controls takes the application's font; the
        // window's controls follow fontFamily and textSize.
        QFont font(fontFamily);
        font.setStyleHint(QFont::Monospace);
        font.setPixelSize(textSize);
        QGuiApplication::setFont(font);
    }
    const auto accent = readAccent(m_directory + "/theme/colors.toml");
    const bool light = readLight(m_directory + "/theme/colors.toml");
    if (fontChanged || accent != m_accent || light != m_light) {
        m_accent = accent; m_light = light; m_fontFamily = fontFamily; m_textSize = textSize;
        emit changed();
    }
}
