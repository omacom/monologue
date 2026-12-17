#pragma once
#include <QDateTime>
#include <QObject>
#include <QFileSystemWatcher>
#include <QTimer>
#include <QProcess>

class Theme : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString accent READ accent NOTIFY changed)
    Q_PROPERTY(QString foreground READ foreground NOTIFY changed)
    Q_PROPERTY(int radius READ radius NOTIFY changed)
    Q_PROPERTY(bool light READ light NOTIFY changed)
    // fontconfig's monospace, which `omarchy font set` points at, and the
    // `[font] base-size` in shell.toml, in pixels.
    Q_PROPERTY(QString fontFamily READ fontFamily NOTIFY changed)
    Q_PROPERTY(int textSize READ textSize NOTIFY changed)
public:
    explicit Theme(const QString &currentDirectory = {}, QObject *parent = nullptr, const QString &hyprctl = {});
    ~Theme() override;
    int radius() const { return m_radius; }
    QString accent() const { return m_accent; }
    bool light() const { return m_light; }
    QString fontFamily() const { return m_fontFamily; }
    int textSize() const { return m_textSize; }
    QString foreground() const;
    static QString readAccent(const QString &path);
    static bool readLight(const QString &path);
    // `base-size` under `[font]` in a shell.toml, or 0 when it isn't set.
    static int readBaseSize(const QString &path);
    static QString contrastingColor(const QString &color);
signals:
    void changed();
private:
    void reload();
    void refreshRounding();
    QString m_hyprctl;
    int m_radius = 0;
    QProcess m_roundingProcess;
    QTimer m_roundingPoll, m_roundingTimeout;
    QString m_directory;
    QString m_shellConfig;
    QString m_accent = "#FFD60A";
    bool m_light = false;
    QString m_fontFamily;
    QDateTime m_fontsConf;
    int m_textSize = 0;
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
};
