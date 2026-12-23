#include "steam.hpp"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QSettings>
#include <QXmlStreamReader>

using namespace Qt::Literals::StringLiterals;

namespace steam
{

Steam::Steam(QObject *parent)
    : QObject(parent)
    , m_netman(new QNetworkAccessManager(this))
{
}

QString Steam::steamDir()
{
    QString result;
#if defined(Q_OS_MACOS)
    result = QDir::homePath() + u"/Library/Application Support/Steam"_s;
#elif defined(Q_OS_WIN)
    QSettings reg(u"HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Valve\\Steam"_s,
                  QSettings::Registry64Format);
    result = reg.value(u"InstallPath"_s).toString();
#else
    result = QDir::homePath() + u"/.steam/steam"_s;
#endif
    return result;
}

QString Steam::currentUserId()
{
    // Pick the account most likely to be the active one. Steam dropped the
    // "MostRecent" flag from loginusers.vdf in a mid-2026 client update (which
    // silently broke playtime + achievements here), so we can't rely on it:
    // prefer MostRecent when present for older clients, then AutoLogin, then the
    // newest Timestamp, and fall back to the sole account when there's only one.
    const QVariantMap loginusers = loadVDF(steamDir() + "/config/loginusers.vdf");
    const QVariantMap users = vdfGet(loginusers, {u"users"_s}).toMap();

    QString bestId;
    int bestRank = -1;
    qint64 bestTs = -1;
    for (auto it = users.cbegin(), end = users.cend(); it != end; ++it) {
        const QVariantMap u = it.value().toMap();
        int rank = 0;
        if (vdfGet(u, {u"MostRecent"_s}).toString() == u"1"_s) {
            rank = 2;
        } else if (vdfGet(u, {u"AutoLogin"_s}).toString() == u"1"_s) {
            rank = 1;
        }
        const qint64 ts = vdfGet(u, {u"Timestamp"_s}).toString().toLongLong();
        if (rank > bestRank || (rank == bestRank && ts > bestTs)) {
            bestRank = rank;
            bestTs = ts;
            bestId = it.key();
        }
    }
    return bestId;
}

QString Steam::currentUser(bool account_name)
{
    const QString id = currentUserId();
    if (id.isEmpty()) {
        return {};
    }
    const QVariantMap loginusers = loadVDF(steamDir() + "/config/loginusers.vdf");
    const QVariantMap u = vdfGet(loginusers, {u"users"_s, id}).toMap();
    return vdfGet(u, {account_name ? u"AccountName"_s : u"PersonaName"_s}).toString();
}

QVariant Steam::vdfGet(const QVariantMap &map, const QStringList &path)
{
    QVariant node = map;
    for (const auto &key : path) {
        const auto sub = node.toMap();
        auto it = sub.cbegin();
        const auto end = sub.cend();
        for (; it != end; ++it) {
            if (it.key().compare(key, Qt::CaseInsensitive) == 0) {
                break;
            }
        }
        if (it == end) {
            return {};
        }
        node = it.value();
    }
    return node;
}

double Steam::appPlaytimeMinutes(const QString &appid)
{
    const QString steam64 = currentUserId();
    if (steam64.isEmpty() || appid.isEmpty()) {
        return -1;
    }
    // account id is the low 32 bits of the steam64 id
    const quint32 accountid = quint32(steam64.toULongLong() & 0xFFFFFFFFULL);
    const QString path =
        u"%1/userdata/%2/config/localconfig.vdf"_s.arg(steamDir(), QString::number(accountid));
    const QVariantMap config = loadVDF(path);
    const QVariant playtime =
        vdfGet(config, {u"UserLocalConfigStore"_s, u"Software"_s, u"Valve"_s, u"Steam"_s,
                        u"apps"_s, appid, u"Playtime"_s});
    if (!playtime.isValid()) {
        return -1;
    }
    return playtime.toDouble();
}

QPair<int, int> Steam::achievements(const QString &appid)
{
    return m_achievementCache.value(appid, {-1, -1});
}

void Steam::fetchAchievements(const QString &appid)
{
    const QString steam64 = currentUserId();
    if (steam64.isEmpty() || appid.isEmpty()) {
        return;
    }
    // the community endpoint needs no API key, it just requires the user's
    // profile (and game details) to be public; when it isn't we cache a miss
    // and the readout stays at "--"
    auto req = QNetworkRequest(u"https://steamcommunity.com/profiles/%1/stats/%2/achievements/"
                               u"?xml=1"_s.arg(steam64, appid));
    auto reply = m_netman->get(req);
    QTimer::singleShot(10000, reply, &QNetworkReply::abort);
    connect(reply, &QNetworkReply::finished, this, [this, appid]() { achievementsReply(appid); });
}

void Steam::achievementsReply(QString appid)
{
    QNetworkReply *reply = qobject_cast<QNetworkReply *>(QObject::sender());
    reply->deleteLater();
    if (!reply->isOpen() || reply->error() != QNetworkReply::NoError) {
        qWarning() << "Getting achievements failed:" << reply->errorString();
        return;
    }
    int unlocked = 0;
    int total = 0;
    QXmlStreamReader xml(reply->readAll());
    while (!xml.atEnd()) {
        if (xml.readNext() != QXmlStreamReader::StartElement) {
            continue;
        }
        if (xml.name() == u"achievement"_s) {
            total += 1;
            if (xml.attributes().value(u"closed"_s) == u"1"_s) {
                unlocked += 1;
            }
        }
    }
    if (total == 0) {
        qDebug() << "no achievements visible for" << appid << "(none, or private profile)";
        return;
    }
    qDebug() << "achievements for" << appid << ":" << unlocked << "/" << total;
    m_achievementCache[appid] = {unlocked, total};
    emit achievementsUpdated(appid);
}

QString Steam::steamVersion()
{
    QDir d(steamDir() + "/package");
    QFile f;
    QByteArray ba;
    const auto entries = d.entryList({{"*.manifest"}});
    for (auto &entry : entries) {
        f.setFileName(d.absoluteFilePath(entry));
        if (f.exists() && f.open(QFile::ReadOnly)) {
            while (true) {
                ba = f.readLine();
                if (ba.contains("version")) {
                    break;
                }
            }
            f.close();
            ba = ba.trimmed().last(14);
            ba.replace('"', ' ');
            return QString::fromUtf8(ba).trimmed();
        }
        break;
    }
    return {};
}

QVariantMap Steam::appManifest(const QString &appid)
{
    QVariantMap result;
    const QVariantMap libFolders = libraryFolders();
    for (const auto &folder : libFolders) {
        const auto &path = folder.toMap().value(u"path"_s);
        const auto &apps = folder.toMap().value(u"apps"_s);
        if (apps.toMap().contains(appid)) {
            result = loadVDF(u"%1/steamapps/appmanifest_%2.acf"_s.arg(path.toString(), appid))
                         .value(u"AppState"_s)
                         .toMap();
            // NOTE: we inject this as it is useful context when interacting
            //       with an app
            result[u"librarydir"_s] = path;
            break;
        }
    }
    return result;
}

int Steam::installedAppCount()
{
    int result = 0;
    const auto libFolders = libraryFolders();
    for (const auto &folder : libFolders) {
        const auto &libPath = folder.toMap().value(u"path"_s).toString();
        auto libDir = QDir(u"%1/steamapps"_s.arg(libPath));
        auto manifests = libDir.entryList({u"appmanifest_*.acf"_s});
        for (auto it = manifests.cbegin(), end = manifests.cend(); it != end; ++it) {
            const auto manifestPath = u"%1/steamapps/%2"_s.arg(libPath, *it);
            if (!QFile::exists(manifestPath)) {
                continue;
            }
            auto manifest = loadVDF(manifestPath).value(u"AppState"_s).toMap();
            if (manifest.value(u"InstalledDepots"_s).toMap().isEmpty()) {
                continue;
            }
            result += 1;
        }
    }
    return result;
}

QString Steam::appName(const QString &appid)
{
    QVariantMap manifest = appManifest(appid);
    return manifest.value("name").toString();
}

QString Steam::appDir(const QString &appid)
{
    QString result;
    QVariantMap manifest = appManifest(appid);
    const auto libDir = manifest.value(u"librarydir"_s).toString();
    const auto installDir = manifest.value(u"installdir"_s).toString();
    if (!installDir.isEmpty()) {
        result = u"%1/steamapps/common/%2"_s.arg(libDir, installDir);
    }
    return result;
}

QVariantMap Steam::libraryFolders()
{
    QVariantMap result = loadVDF(u"%1/config/libraryfolders.vdf"_s.arg(steamDir()));
    return result.value(u"libraryfolders"_s).toMap();
}

QVariantMap Steam::loadVDF(const QString &path)
{
    QVariantMap result;
    QFile f(path);
    if (!f.open(QFile::ReadOnly)) {
        qWarning() << "Failed to open:" << f.fileName();
        return result;
    }
    const QString error = parseVDF(f.readAll(), result);
    if (!error.isEmpty()) {
        qWarning() << "Failed to parse:" << f.fileName() << error;
    }
    f.close();
    return result;
}

QString Steam::parseVDF(const QByteArray &data, QVariantMap &output)
{
    QByteArray token;
    QList<QVariantMap> stack;
    QList<QByteArray> tokens;
    bool inEscape = false;
    bool inToken = false;
    bool haveKey = false;
    for (qsizetype i = 0; i < data.size(); ++i) {
        const auto c = data[i];
        if (inEscape) {
            token.append(c);
            inEscape = false;
            continue;
        } else if (c == '\\') {
            inEscape = true;
            continue;
        }
        if (inToken && c != '"') {
            token.append(c);
            continue;
        }
        switch (c) {
        // handle start/end of token (key or value)
        case '"': {
            if (inToken && haveKey) {
                if (stack.isEmpty()) {
                    return u"No stack frames to insert kv pair at %1"_s.arg(i);
                }
                stack.last().insert(tokens.takeLast(), token);
                token.clear();
                haveKey = false;
            } else if (inToken) {
                tokens.append(token);
                token.clear();
                haveKey = true;
            }
            inToken = !inToken;
            break;
        }
        case '{': {
            if (!haveKey) {
                return u"Missing key for scope starting at %1"_s.arg(i);
            }
            stack.append(QVariantMap());
            haveKey = false;
            break;
        }
        case '}': {
            if (tokens.isEmpty()) {
                return u"Missing key for scope ending at %1"_s.arg(i);
            }
            if (stack.isEmpty()) {
                return u"Missing stack frame for scope ending at %1"_s.arg(i);
            }
            if (stack.count() > 1) {
                QVariantMap frame = stack.takeLast();
                stack.last().insert(tokens.takeLast(), frame);
            } else {
                output.insert(tokens.takeLast(), stack.takeLast());
            }
            break;
        }
        default: {
            break;
        }
        }
    }
    if (!tokens.isEmpty()) {
        return u"Leftover tokens at EOF: %1"_s.arg(tokens.count());
    }
    if (!stack.isEmpty()) {
        return u"Leftover stack at EOF: %1"_s.arg(stack.count());
    }
    return {};
}

QString Steam::registryPath()
{
    // This lives alongside the .steam dir, not inside the steam install dir.
    return QDir::homePath() + u"/.steam/registry.vdf"_s;
}

QString Steam::runningAppId()
{
    // Steam records the currently running app under
    // HKCU/Software/Valve/Steam/RunningAppID in registry.vdf ("0" when idle).
    const QString path = registryPath();
    if (!QFile::exists(path)) {
        return {};
    }
    const QVariantMap reg = loadVDF(path);
    if (reg.isEmpty()) {
        return {};
    }
    const QVariant v = vdfGet(reg, {u"Registry"_s, u"HKCU"_s, u"Software"_s, u"Valve"_s,
                                    u"Steam"_s, u"RunningAppID"_s});
    if (!v.isValid()) {
        return {};
    }
    return v.toString();
}

// pulls the app id out of a "Game process added : AppID 736260 ..." line
static QString loggedAppId(const QByteArray &line)
{
    const qsizetype start = line.indexOf(": AppID ") + 8;
    return QString::fromLatin1(line.mid(start, line.indexOf(' ', start) - start)).trimmed();
}

bool Steam::openConsoleLog()
{
    auto log = new QFile(steamDir() + "/logs/console_log.txt", this);
    if (!log->open(QFile::ReadOnly)) {
        qDebug() << "Failed to open console_log.txt!";
        log->deleteLater();
        return false;
    }
    if (m_consoleLog) {
        m_consoleLog->deleteLater();
    }
    m_consoleLog = log;
    return true;
}

void Steam::appProcessStarted(const QString &appid)
{
    const qsizetype last = m_liveApps.lastIndexOf(appid);
    if (last >= 0) {
        // another process of a game that's already running, it keeps its place
        m_liveApps.insert(last, appid);
    } else if (appid == u"250820"_s) {
        // SteamVR often starts after the game that needs it, never let it take over
        m_liveApps.prepend(appid);
    } else {
        m_liveApps.append(appid);
    }
}

void Steam::setRunningApp(const QString &appid)
{
    if (appid == m_runningApp.appid) {
        return;
    }
    const QString previous = m_runningApp.appid;
    qDebug() << "running app changed from" << previous << "to" << appid;
    m_runningApp.clear();
    m_runningApp.appid = appid;
    if (appid.isEmpty()) {
        getAppDetails(previous, false, true);
    } else {
        getAppDetails(appid, true, false);
    }
}

void Steam::watchConsoleLog(bool start)
{
    if (!start && (m_consoleLog == nullptr || !m_consoleLog->isOpen())) {
        if (m_consoleTimer) {
            m_consoleTimer->stop();
        }
        return;
    } else if (m_consoleLog == nullptr || !m_consoleLog->isOpen()) {
        if (!openConsoleLog()) {
            return;
        }
        if (!m_consoleTimer) {
            m_consoleTimer = new QTimer(this);
            m_consoleTimer->setSingleShot(false);
            m_consoleTimer->setInterval(1000);
            connect(m_consoleTimer, &QTimer::timeout, this, [&]() { watchConsoleLog(); });
        }
        m_consoleTimer->start();
    }

    // Count processes rather than matching their ids: a game can have several,
    // and the id often changes between its "added" and "removed" lines.
    QByteArray lastEvent;
    while (!m_consoleLog->atEnd()) {
        const qint64 lineStart = m_consoleLog->pos();
        const QByteArray line = m_consoleLog->readLine();
        if (!line.endsWith('\n')) {
            // Steam is still writing this line, read it again on the next poll
            m_consoleLog->seek(lineStart);
            break;
        }
        if (line.contains("] Game process added")) {
            appProcessStarted(loggedAppId(line));
        } else if (line.contains("] Game process removed")) {
            const qsizetype last = m_liveApps.lastIndexOf(loggedAppId(line));
            if (last < 0) {
                continue;
            }
            m_liveApps.removeAt(last);
        } else if (line.contains("] Client version: ")) {
            // Steam just started, nothing it launched earlier is still running
            m_liveApps.clear();
        } else {
            continue;
        }
        lastEvent = line;
    }
    if (!lastEvent.isEmpty()) {
        m_lastLogEvent = QDateTime::fromString(QString::fromLatin1(lastEvent.mid(1, 19)),
                                               u"yyyy-MM-dd HH:mm:ss"_s);
        m_regIsNewer = false;
    }

    // Steam moves on to a new console_log.txt now and then, even mid-session,
    // while we would keep reading the old one. The new one starts out shorter
    // than what we've already read.
    if (QFileInfo(m_consoleLog->fileName()).size() < m_consoleLog->pos()) {
        qDebug() << "console_log.txt was replaced, opening the new one";
        openConsoleLog();
    }

    // Cross-check against registry.vdf so a missed console-log line (e.g. a
    // SteamOS format change) can't leave us stuck believing a game is running -
    // the symptom behind the box-art-stuck-after-quit bug.
    const QString regRaw = runningAppId();
    if (!regRaw.isNull()) {
        const QString reg = regRaw.isEmpty() ? u"0"_s : regRaw;
        if (m_regApp.isNull()) {
            // first look, all we can go on is which of the two was written last
            m_regIsNewer = !m_lastLogEvent.isValid() ||
                           QFileInfo(registryPath()).lastModified() > m_lastLogEvent.addSecs(1);
        } else if (reg != m_regApp && lastEvent.isEmpty()) {
            m_regIsNewer = true;
        }
        m_regApp = reg;

        const bool agrees = reg == u"0"_s ? m_liveApps.isEmpty() : m_liveApps.contains(reg);
        if (agrees || !m_regIsNewer) {
            m_regDisagreeStreak = 0;
        } else if (++m_regDisagreeStreak >= 3) {
            m_regDisagreeStreak = 0;
            if (reg == u"0"_s) {
                qDebug() << "registry.vdf shows no running app, clearing stuck" << m_liveApps;
                m_liveApps.clear();
            } else {
                qDebug() << "registry.vdf shows running app" << reg << "adopting over"
                         << m_liveApps;
                appProcessStarted(reg);
            }
        }
    }

    setRunningApp(m_liveApps.isEmpty() ? QString() : m_liveApps.last());

    // "[2025-10-06 12:19:18] CAPIJobRequestUserStats - Server response failed 2\r\n"
    // "[2025-10-06 12:19:35] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to RunningInstallScript with \"\"\r\n"
    // "[2025-10-06 12:19:35] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to SynchronizingCloud with \"\"\r\n"
    // "[2025-10-06 12:19:35] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to SynchronizingStats with \"\"\r\n"
    // "[2025-10-06 12:19:35] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to ShowInterstitials with \"\"\r\n"
    // "[2025-10-06 12:19:35] GameAction [AppID 736260, ActionID 1] : LaunchApp waiting for user response to ShowInterstitials \"\"\r\n"
    // "[2025-10-06 12:19:35] GameAction [AppID 736260, ActionID 1] : LaunchApp continues with user response \"ShowInterstitials\"\r\n"
    // "[2025-10-06 12:19:35] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to SynchronizingControllerConfig with \"\"\r\n"
    // "[2025-10-06 12:19:36] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to SiteLicenseSeatCheckout with \"\"\r\n"
    // "[2025-10-06 12:19:36] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to WaitForStreamingEncoderConfig with \"\"\r\n"
    // "[2025-10-06 12:19:36] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to CreatingProcess with \"\"\r\n"
    // "[2025-10-06 12:19:36] GameAction [AppID 736260, ActionID 1] : LaunchApp waiting for user response to CreatingProcess \"\"\r\n"
    // "[2025-10-06 12:19:37] GameAction [AppID 736260, ActionID 1] : LaunchApp continues with user response \"CreatingProcess\"\r\n"
    // "[2025-10-06 12:19:37] Game process added : AppID 736260 \"'/Users/nakyle/Library/Application Support/Steam/steamapps/common/Baba Is You/Baba Is You.app/Contents/MacOS/Chowdren'\", ProcID 14392, IP 0.0.0.0:0\r\n"
    // "[2025-10-06 12:19:37] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to WaitingGameWindow with \"\"\r\n"
    // "[2025-10-06 12:19:37] GameAction [AppID 736260, ActionID 1] : LaunchApp changed task to Completed with \"\"\r\n"
    // "[2025-10-06 12:19:37] Game process updated : AppID 736260 \"'/Users/nakyle/Library/Application Support/Steam/steamapps/common/Baba Is You/Baba Is You.app/Contents/MacOS/Chowdren'\", ProcID 14392, IP 0.0.0.0:0\r\n"
    // "[2025-10-06 12:19:40] GameOverlay: started '/Users/nakyle/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/gameoverlayui' (pid 14406) for game process 14392\r\n"
    // "[2025-10-06 12:19:42] CAPIJobRequestUserStats - Server response failed 2\r\n"
    // "[2025-10-06 12:19:57] Game process removed: AppID 736260 \"'/Users/nakyle/Library/Application Support/Steam/steamapps/common/Baba Is You/Baba Is You.app/Contents/MacOS/Chowdren'\", ProcID 14392 \r\n"
    /*
	 * open {steam dir}/logs/console_log.txt, seek to it's end
	 * call {steam exe} steam:+apps_running
	 * read back from console log
	 * 	looking for lines like so:
	 * 	[2025-10-03 01:22:09] ExecCommandLine: "'~/.steam/root/ubuntu12_32/steam' '-steamdeck' 'steam:+apps_running'"
	 *      [2025-10-03 01:22:09]  - AppID 431730, GameID 431730, ProcessID 625807, IP:Port 0.0.0.0:0
         *         commandline "/home/deck/.local/share/Steam/ubuntu12_32/steam-launch-wrapper -- /home/deck/.local/share/Steam/ubuntu12_32/reaper SteamLaunch AppId=431730 -- '/home/deck/.local/share/Steam/steamapps/common/SteamLinuxRuntime_sniper'/_v2-entry-point --verb=waitforexitandrun -- '/home/deck/.local/share/Steam/steamapps/common/Proton 9.0 (Beta)'/proton waitforexitandrun  '/home/deck/.local/share/Steam/steamapps/common/Aseprite/Aseprite.exe'"
         *         extra info ""
         *         associated PIDs (  625624,625732,625807, )
         *         dwLastIsRunningCheck 269542573
         *      [2025-10-03 01:22:09]  - AppID 413150, GameID 413150, ProcessID 630431, IP:Port 0.0.0.0:0
         *         commandline "/home/deck/.local/share/Steam/ubuntu12_32/steam-launch-wrapper -- /home/deck/.local/share/Steam/ubuntu12_32/reaper SteamLaunch AppId=413150 -- '/home/deck/.local/share/Steam/steamapps/common/SteamLinuxRuntime_sniper'/_v2-entry-point --verb=waitforexitandrun -- '/home/deck/.local/share/Steam/steamapps/common/Proton - Experimental'/proton waitforexitandrun  '/home/deck/.local/share/Steam/steamapps/common/Stardew Valley/Stardew Valley.exe'"
         *         extra info ""
         *         associated PIDs (  630220,630221,630354,630356,630362,630365,630374,630379,630386,630413,630431, )
         *         dwLastIsRunningCheck 269542524
	 * as we see each app info section, add it to a list of running apps.
	 * there is no indicator that the list is complete other than just no more output to console.
	 * we should start a timer and bump it each time we see a new entry, then when it expires we
	 * emit the list of running apps.
	 */
}

void Steam::getAppDetails(QString appid, bool emit_start, bool emit_stop)
{
    // try and quickly load app details from manifest before falling back to
    // loading them from the steam api
    if (!m_appCache.contains(appid)) {
        auto name = appName(appid);
        if (!name.isEmpty()) {
            qDebug() << "loaded appid" << appid << "name from manifest:" << name;
            m_appCache[appid] = {
                .appid = appid,
                .name = name,
            };
        }
    }

    if (m_appCache.contains(appid)) {
        if (emit_start) {
            m_runningApp.appid = appid;
            m_runningApp.name = m_appCache[appid].name;
            emit appStarted(m_appCache[appid]);
        } else if (emit_stop) {
            m_runningApp.clear();
            emit appStopped(m_appCache[appid]);
        } else {
            emit appDetails(m_appCache[appid]);
        }
        return;
    }

    auto req =
        QNetworkRequest(u"https://store.steampowered.com/api/appdetails/?appids=%1"_s.arg(appid));
    auto reply = m_netman->get(req);
    QTimer::singleShot(5000, reply, &QNetworkReply::abort);
    connect(reply, &QNetworkReply::finished, this,
            [&, appid, emit_start, emit_stop]() { appDetailsReply(appid, emit_start, emit_stop); });
}

void Steam::appDetailsReply(QString appid, bool emit_start, bool emit_stop)
{
    QNetworkReply *reply = qobject_cast<QNetworkReply *>(QObject::sender());
    // starts and stops still get announced without a name, otherwise the panel
    // would stay on the previous game
    App details = {.appid = appid, .name = {}};
    if (!reply->isOpen() || reply->error() != QNetworkReply::NoError) {
        QString message = reply->errorString();
        qWarning() << "Getting app details failed:" << message;
    } else {
        QJsonObject response = QJsonDocument::fromJson(reply->readAll()).object();
        response = response.value(appid).toObject();
        if (response.value("success").toBool()) {
            details.name = response.value("data").toObject().value("name").toString();
            m_appCache[appid] = details;
        } else {
            qWarning() << "Steam rejected app details query:" << response;
        }
    }

    // the user may have quit or switched games while we waited for this
    if (emit_start && m_runningApp.appid == appid) {
        m_runningApp.name = details.name;
        emit appStarted(details);
    } else if (emit_stop && m_runningApp.appid.isEmpty()) {
        emit appStopped(details);
    } else if (!emit_start && !emit_stop && !details.name.isEmpty()) {
        emit appDetails(details);
    }
}

}; /* namespace steam */
