#ifndef STEAM_HPP
#define STEAM_HPP

#include <QDateTime>
#include <QFile>
#include <QNetworkAccessManager>
#include <QObject>
#include <QStringList>
#include <QTimer>

namespace steam
{

struct App {
    QString appid;
    QString name;

    void clear()
    {
        appid.clear();
        name.clear();
    }
};

class Steam : public QObject
{
    Q_OBJECT

  public:
    explicit Steam(QObject *parent = nullptr);

    QString steamDir();
    QString currentUser(bool account_name = false);
    QString currentUserId();
    QString steamVersion();
    QVariantMap libraryFolders();

    int installedAppCount();
    double appPlaytimeMinutes(const QString &appid);
    // returns {unlocked, total}, {-1, -1} when not (yet) known
    QPair<int, int> achievements(const QString &appid);

    QVariantMap appManifest(const QString &appid);
    QString appName(const QString &appid);
    QString appDir(const QString &appid);

    QVariantMap loadVDF(const QString &path);
    QString parseVDF(const QByteArray &data, QVariantMap &output);

    // the app Steam currently has running, read authoritatively from
    // registry.vdf; returns "0" when nothing is running and a null QString
    // when the registry can't be read/parsed (so callers can fall back)
    QString runningAppId();

    const App &runningApp() const { return m_runningApp; }

  public slots:
    void watchConsoleLog(bool start = false);
    void getAppDetails(QString appid, bool emit_start = false, bool emit_stop = false);
    void fetchAchievements(const QString &appid);

  signals:
    void appStarted(steam::App details);
    void appStopped(steam::App details);
    void appDetails(steam::App details);
    void achievementsUpdated(QString appid);

  private slots:
    void appDetailsReply(QString appid, bool emit_start = false, bool emit_stop = false);
    void achievementsReply(QString appid);

  private:
    QNetworkAccessManager *m_netman = nullptr;
    QTimer *m_consoleTimer = nullptr;
    QFile *m_consoleLog = nullptr;
    QMap<QString, App> m_appCache;
    QMap<QString, QPair<int, int>> m_achievementCache;

    App m_runningApp;
    // one entry per game process the console log says is running, in the order
    // the games were started; the last one is the game we show
    QStringList m_liveApps;
    // time of the last console log line that changed m_liveApps
    QDateTime m_lastLogEvent;
    // the last RunningAppID seen in registry.vdf, and whether it changed after
    // the console log did. Steam can leave an old value there for a long time
    // (e.g. after a suspend), so it only gets a say while it is the newer one
    QString m_regApp;
    bool m_regIsNewer = false;
    // consecutive polls where registry.vdf disagreed with m_liveApps; we
    // only trust the registry after a few in a row to avoid launch-time races
    int m_regDisagreeStreak = 0;

    static QString registryPath();
    bool openConsoleLog();
    void appProcessStarted(const QString &appid);
    void setRunningApp(const QString &appid);

    // walks nested QVariantMaps by key, matching keys case-insensitively
    // since valve's VDF files are inconsistent about casing
    static QVariant vdfGet(const QVariantMap &map, const QStringList &path);
};

}; /* namespace steam */

#endif /* STEAM_HPP */
