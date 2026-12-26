#include "ui/common/mediaplayers.h"

#include "core/sessionuser.h"
#include "ui/common/icons.h"

#include <QDir>
#include <QFileIconProvider>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#include <utility>

namespace dno {

namespace {

const QString SystemId = QStringLiteral("системный");

struct Known {
    QString id;
    QString title;
    QString arguments;
    QStringList programs;    // имена исполняемого файла
    QStringList locations;   // путь внутри Program Files или идентификатор Flatpak
};

// Известные плееры, умеющие открывать адрес потока из командной строки.
const QList<Known> &knownPlayers()
{
    // Передача по TCP: по UDP кадры камер рассыпаются при потерях, а через маршрутизатор часто не идут вовсе.
    static const QString vlc = QStringLiteral("--rtsp-tcp \"--meta-title=%title%\" %url%");
    static const QString mpv = QStringLiteral("--rtsp-transport=%transport% \"--title=%title%\" %url%");
    static const QString ffplay = QStringLiteral("-rtsp_transport %transport% -window_title \"%title%\" %url%");
    static const QString plain = QStringLiteral("%url%");
    static const QList<Known> list = {
#ifdef Q_OS_WIN
        {QStringLiteral("vlc"), QStringLiteral("VLC"), vlc, {QStringLiteral("vlc.exe")},
         {QStringLiteral("VideoLAN/VLC/vlc.exe")}},
        {QStringLiteral("mpv"), QStringLiteral("mpv"), mpv, {QStringLiteral("mpv.exe")},
         {QStringLiteral("mpv/mpv.exe"), QStringLiteral("MPV Player/mpv.exe")}},
        {QStringLiteral("mpvnet"), QStringLiteral("mpv.net"), mpv, {QStringLiteral("mpvnet.exe")},
         {QStringLiteral("mpv.net/mpvnet.exe")}},
        {QStringLiteral("ffplay"), QStringLiteral("ffplay"), ffplay, {QStringLiteral("ffplay.exe")},
         {QStringLiteral("ffmpeg/bin/ffplay.exe")}},
        {QStringLiteral("mpc-hc"), QStringLiteral("MPC-HC"), plain,
         {QStringLiteral("mpc-hc64.exe"), QStringLiteral("mpc-hc.exe")},
         {QStringLiteral("MPC-HC/mpc-hc64.exe"), QStringLiteral("MPC-HC/mpc-hc.exe"),
          QStringLiteral("K-Lite Codec Pack/MPC-HC64/mpc-hc64.exe"), QStringLiteral("K-Lite Codec Pack/MPC-HC/mpc-hc.exe")}},
        {QStringLiteral("mpc-be"), QStringLiteral("MPC-BE"), plain,
         {QStringLiteral("mpc-be64.exe"), QStringLiteral("mpc-be.exe")},
         {QStringLiteral("MPC-BE x64/mpc-be64.exe"), QStringLiteral("MPC-BE/mpc-be64.exe"),
          QStringLiteral("MPC-BE/mpc-be.exe")}},
        {QStringLiteral("potplayer"), QStringLiteral("PotPlayer"), plain,
         {QStringLiteral("PotPlayerMini64.exe"), QStringLiteral("PotPlayerMini.exe")},
         {QStringLiteral("DAUM/PotPlayer/PotPlayerMini64.exe"), QStringLiteral("DAUM/PotPlayer/PotPlayerMini.exe")}},
        {QStringLiteral("smplayer"), QStringLiteral("SMPlayer"), plain, {QStringLiteral("smplayer.exe")},
         {QStringLiteral("SMPlayer/smplayer.exe")}},
#else
        {QStringLiteral("vlc"), QStringLiteral("VLC"), vlc, {QStringLiteral("vlc")}, {QStringLiteral("org.videolan.VLC")}},
        {QStringLiteral("mpv"), QStringLiteral("mpv"), mpv, {QStringLiteral("mpv")}, {QStringLiteral("io.mpv.Mpv")}},
        {QStringLiteral("ffplay"), QStringLiteral("ffplay"), ffplay, {QStringLiteral("ffplay")}, {}},
        {QStringLiteral("smplayer"), QStringLiteral("SMPlayer"), plain, {QStringLiteral("smplayer")},
         {QStringLiteral("info.smplayer.SMPlayer")}},
        {QStringLiteral("haruna"), QStringLiteral("Haruna"), plain, {QStringLiteral("haruna")},
         {QStringLiteral("org.kde.haruna")}},
        {QStringLiteral("dragon"), QStringLiteral("Dragon Player"), plain, {QStringLiteral("dragon")},
         {QStringLiteral("org.kde.dragonplayer")}},
        {QStringLiteral("celluloid"), QStringLiteral("Celluloid"), plain, {QStringLiteral("celluloid")},
         {QStringLiteral("io.github.celluloid_player.Celluloid")}},
        {QStringLiteral("totem"), QStringLiteral("Totem"), plain, {QStringLiteral("totem")},
         {QStringLiteral("org.gnome.Totem")}},
        {QStringLiteral("mplayer"), QStringLiteral("MPlayer"), plain, {QStringLiteral("mplayer")}, {}},
#endif
    };
    return list;
}

const Known *knownById(const QString &id)
{
    for (const Known &known : knownPlayers())
        if (known.id == id)
            return &known;
    return nullptr;
}

// Известный плеер по имени файла программы: своя сборка VLC получает параметры VLC.
const Known *knownByProgram(const QString &program)
{
    const QString file = QFileInfo(program).fileName().toLower();
    for (const Known &known : knownPlayers()) {
        for (const QString &name : known.programs)
            if (file == name.toLower())
                return &known;
        for (const QString &location : known.locations)
            if (file == QFileInfo(location).fileName().toLower() || file == location.toLower())
                return &known;
    }
    // Обёртки и сборки с другим именем: vlc-portable, mpv.com.
    for (const QString &id : {QStringLiteral("vlc"), QStringLiteral("ffplay"), QStringLiteral("mpv")})
        if (file.contains(id))
            return knownById(id);
    return nullptr;
}

// Каталоги поиска тестов (через разделитель PATH): настоящие программы машины на итог не влияют.
bool testDirs(QStringList *dirs)
{
    if (!qEnvironmentVariableIsSet("DNO_PLAYER_DIRS"))
        return false;
    *dirs = qEnvironmentVariable("DNO_PLAYER_DIRS").split(QDir::listSeparator(), Qt::SkipEmptyParts);
    return true;
}

#ifdef Q_OS_WIN
bool hasExtension(const QString &path)
{
    return QFileInfo(path).fileName().lastIndexOf(QLatin1Char('.')) > 0;
}

// Путь программы из App Paths. Реестр читается напрямую: QSettings создал бы отсутствующий раздел.
QString appPath(const QString &file)
{
    const QString key = QStringLiteral("SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + file;
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        wchar_t buffer[1024];
        DWORD size = sizeof(buffer);
        if (RegGetValueW(root, reinterpret_cast<const wchar_t *>(key.utf16()), nullptr, RRF_RT_REG_SZ, nullptr, buffer, &size)
            != ERROR_SUCCESS)
            continue;
        QString path = QString::fromWCharArray(buffer).trimmed();
        path.remove(QLatin1Char('"'));
        if (!path.isEmpty())
            return path;
    }
    return {};
}
#endif

mediaplayers::Launcher &launcher()
{
    static mediaplayers::Launcher value;
    return value;
}

} // namespace

bool MediaPlayer::isSystem() const
{
    return id == SystemId;
}

QString PlayerStream::caption() const
{
    QStringList parts{address, cabinet, camera};
    parts.removeAll(QString());
    return parts.join(QStringLiteral(", "));
}

namespace mediaplayers {

MediaPlayer systemPlayer()
{
    return {SystemId, QStringLiteral("Системный плеер"), {}, {}};
}

QString findProgram(const QString &name)
{
    if (name.isEmpty())
        return {};
    const QFileInfo info(name);
    if (info.isAbsolute())
        return info.isFile() && info.isExecutable() ? QDir::toNativeSeparators(info.absoluteFilePath()) : QString();
    QStringList dirs;
    QString found = QDir::toNativeSeparators(testDirs(&dirs) ? dirs.isEmpty() ? QString() : QStandardPaths::findExecutable(name, dirs)
                                                             : QStandardPaths::findExecutable(name));
#ifdef Q_OS_WIN
    // Расширение пишется как в PATHEXT («vlc.EXE»), как его показывает поиск в PATH системы.
    if (!found.isEmpty() && !hasExtension(name)) {
        const QString suffix = found.mid(found.lastIndexOf(QLatin1Char('.')));
        for (const QString &ext : qEnvironmentVariable("PATHEXT").split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            if (ext.compare(suffix, Qt::CaseInsensitive) == 0) {
                found = found.left(found.size() - suffix.size()) + ext;
                break;
            }
        }
    }
#endif
    return found;
}

QString findPlayer(const QString &id)
{
    const Known *known = knownById(id);
    if (!known)
        return findProgram(id);
    QString found = findProgram(id);
    for (const QString &name : known->programs)
        if (found.isEmpty())
            found = findProgram(name);
    QStringList dirs;
    if (!found.isEmpty() || testDirs(&dirs))
        return found;
    QStringList candidates;
#ifdef Q_OS_WIN
    for (const QString &name : known->programs)
        candidates << appPath(name);
    QStringList roots;
    for (const char *variable : {"ProgramFiles", "ProgramW6432", "ProgramFiles(x86)"})
        roots << qEnvironmentVariable(variable);
    if (const QString local = qEnvironmentVariable("LOCALAPPDATA"); !local.isEmpty())
        roots << local + QStringLiteral("/Programs");
    for (const QString &root : std::as_const(roots))
        for (const QString &location : known->locations)
            if (!root.isEmpty())
                candidates << root + QLatin1Char('/') + location;
#else
    for (const QString &dir : {QStringLiteral("/usr/bin"), QStringLiteral("/usr/local/bin"), QStringLiteral("/snap/bin"),
                               QStringLiteral("/opt/bin")})
        for (const QString &name : known->programs)
            candidates << dir + QLatin1Char('/') + name;
    for (const QString &dir : {QStringLiteral("/var/lib/flatpak"), QDir::homePath() + QStringLiteral("/.local/share/flatpak")})
        for (const QString &location : known->locations)
            candidates << dir + QStringLiteral("/exports/bin/") + location;
#endif
    for (const QString &candidate : std::as_const(candidates)) {
        found = findProgram(candidate);
        if (!found.isEmpty())
            return found;
    }
    return {};
}

QList<MediaPlayer> installed()
{
    QList<MediaPlayer> result;
    for (const Known &known : knownPlayers()) {
        const QString program = findPlayer(known.id);
        if (!program.isEmpty())
            result.append({known.id, known.title, program, known.arguments});
    }
    return result;
}

MediaPlayer resolve(const QString &value)
{
    const QString name = value.trimmed();
    const QString lower = name.toLower();
    if (lower.isEmpty() || lower == SystemId || lower == QLatin1String("system") || lower == QLatin1String("default"))
        return systemPlayer();
    if (const Known *known = knownById(lower))
        return {known->id, known->title, findPlayer(known->id), known->arguments};
    // Своя программа: путь или имя в PATH.
    const Known *known = knownByProgram(name);
    return {name, QFileInfo(name).completeBaseName(), findProgram(name), known ? known->arguments : QStringLiteral("%url%")};
}

QList<Placeholder> placeholders()
{
    return {
        {QStringLiteral("%url%"), QStringLiteral("адрес потока с логином и паролем")},
        {QStringLiteral("%title%"), QStringLiteral("адрес, кабинет и камера одной строкой")},
        {QStringLiteral("%addr%"), QStringLiteral("адрес из списка камер")},
        {QStringLiteral("%cabinet%"), QStringLiteral("кабинет")},
        {QStringLiteral("%camera%"), QStringLiteral("название камеры")},
        {QStringLiteral("%host%"), QStringLiteral("IP или имя камеры")},
        {QStringLiteral("%port%"), QStringLiteral("порт потока")},
        {QStringLiteral("%path%"), QStringLiteral("путь потока")},
        {QStringLiteral("%login%"), QStringLiteral("логин")},
        {QStringLiteral("%password%"), QStringLiteral("пароль")},
        {QStringLiteral("%transport%"), QStringLiteral("передача RTSP: tcp или udp")},
    };
}

QStringList arguments(const QString &pattern, const PlayerStream &stream)
{
    const QUrl url(stream.url);
    QString path = url.path(QUrl::FullyEncoded);
    if (url.hasQuery())
        path += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
    const QHash<QString, QString> values = {
        {QStringLiteral("url"), stream.url},
        {QStringLiteral("title"), stream.caption()},
        {QStringLiteral("addr"), stream.address},
        {QStringLiteral("cabinet"), stream.cabinet},
        {QStringLiteral("camera"), stream.camera},
        {QStringLiteral("host"), url.host()},
        {QStringLiteral("port"), url.port() < 0 ? QString() : QString::number(url.port())},
        {QStringLiteral("path"), path},
        {QStringLiteral("login"), url.userName(QUrl::FullyDecoded)},
        {QStringLiteral("password"), url.password(QUrl::FullyDecoded)},
        {QStringLiteral("transport"), stream.transport},
    };
    const bool rtsp = url.scheme().startsWith(QLatin1String("rtsp"));
    static const QRegularExpression token(QStringLiteral("%([a-z]+)%"));
    QStringList result;
    for (const QString &part : QProcess::splitCommand(pattern)) {
        if (!rtsp && part.contains(QLatin1String("%transport%"))) {
            // «-rtsp_transport %transport%»: вместе со значением уходит и сам ключ, иначе ffplay не запустится.
            if (part == QLatin1String("%transport%") && !result.isEmpty() && result.last().startsWith(QLatin1Char('-')))
                result.removeLast();
            continue;
        }
        // Один проход: значение, похожее на подстановку, второй раз не раскрывается.
        QString value;
        qsizetype position = 0;
        for (auto it = token.globalMatch(part); it.hasNext();) {
            const QRegularExpressionMatch match = it.next();
            value += part.mid(position, match.capturedStart() - position);
            value += values.value(match.captured(1), match.captured());
            position = match.capturedEnd();
        }
        result.append(value + part.mid(position));
    }
    return result;
}

QString patternProblem(const QString &pattern)
{
    QSet<QString> known;
    for (const Placeholder &item : placeholders())
        known.insert(item.token);
    static const QRegularExpression token(QStringLiteral("%[a-z]+%"));
    for (auto it = token.globalMatch(pattern); it.hasNext();) {
        const QString found = it.next().captured();
        if (!known.contains(found))
            return QStringLiteral("Неизвестная подстановка %1: она будет передана плееру как есть.").arg(found);
    }
    if (!pattern.contains(QLatin1String("%url%")) && !pattern.contains(QLatin1String("%host%")))
        return QStringLiteral("В параметрах нет %url%: плеер не получит адрес потока.");
    return {};
}

QString commandLine(const QString &program, const QStringList &arguments)
{
    QStringList parts;
    for (const QString &part : QStringList{program} + arguments)
        parts.append(part.isEmpty() || part.contains(QLatin1Char(' ')) ? QLatin1Char('"') + part + QLatin1Char('"') : part);
    return parts.join(QLatin1Char(' '));
}

QIcon icon(const MediaPlayer &player)
{
    if (player.id == QLatin1String("vlc") || player.id == QLatin1String("ffplay"))
        return icons::icon(QStringLiteral("player_") + player.id);
#ifdef Q_OS_WIN
    if (!player.program.isEmpty()) {
        const QIcon own = QFileIconProvider().icon(QFileInfo(player.program));
        if (!own.isNull())
            return own;
    }
#else
    if (!player.isSystem() && QIcon::hasThemeIcon(player.id))
        return QIcon::fromTheme(player.id);
#endif
    return icons::icon(QStringLiteral("menu_camera_view"));
}

bool open(const MediaPlayer &player, const QString &pattern, const PlayerStream &stream)
{
    const Launcher &replaced = launcher();
    if (player.isSystem())
        return replaced ? replaced(QString(), {stream.url}) : sessionuser::openUrl(QUrl(stream.url));
    if (player.program.isEmpty())
        return false;
    const QStringList values = arguments(pattern.trimmed().isEmpty() ? player.arguments : pattern, stream);
    return replaced ? replaced(player.program, values) : sessionuser::startDetached(player.program, values);
}

void setLauncher(Launcher value)
{
    launcher() = std::move(value);
}

} // namespace mediaplayers
} // namespace dno
