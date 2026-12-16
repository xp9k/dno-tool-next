#include "vnc/clipfiles.h"

#include "vnc/rfb.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTemporaryDir>

namespace dno::vnc {

namespace {

constexpr int MaxNameBytes = 255;
constexpr int MaxRelativeBytes = 3800;

int unixMode(const QFileInfo &info)
{
#ifdef Q_OS_WIN
    return info.isDir() ? 0755 : 0644;
#else
    const QFile::Permissions p = info.permissions();
    int mode = 0;
    if (p & QFile::ReadOwner) mode |= 0400;
    if (p & QFile::WriteOwner) mode |= 0200;
    if (p & QFile::ExeOwner) mode |= 0100;
    if (p & QFile::ReadGroup) mode |= 040;
    if (p & QFile::WriteGroup) mode |= 020;
    if (p & QFile::ExeGroup) mode |= 010;
    if (p & QFile::ReadOther) mode |= 04;
    if (p & QFile::WriteOther) mode |= 02;
    if (p & QFile::ExeOther) mode |= 01;
    return mode;
#endif
}

// Путь хоста: относительный, без пустых частей, «.» и «..».
bool validRemotePath(const QString &path)
{
    if (path.isEmpty() || path.startsWith(QLatin1Char('/')) || path.toUtf8().size() > MaxRelativeBytes ||
        path.contains(QChar(0)))
        return false;
    const QStringList parts = path.split(QLatin1Char('/'));
    if (parts.size() > ClipboardFiles::MaxDepth + 1)
        return false;
    for (const QString &part : parts) {
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String(".."))
            return false;
    }
    return true;
}

QString uniquePath(const QString &directory, const QString &relative)
{
    if (!QFileInfo::exists(directory + QLatin1Char('/') + relative))
        return relative;
    const int slash = relative.lastIndexOf(QLatin1Char('/'));
    const QString parent = slash < 0 ? QString() : relative.left(slash + 1);
    const QString name = relative.mid(slash + 1);
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    const QString stem = dot > 0 ? name.left(dot) : name;
    const QString suffix = dot > 0 ? name.mid(dot) : QString();
    for (int n = 2;; ++n) {
        const QString candidate = parent + QStringLiteral("%1 (%2)%3").arg(stem).arg(n).arg(suffix);
        if (!QFileInfo::exists(directory + QLatin1Char('/') + candidate))
            return candidate;
    }
}

} // namespace

QString filesErrorText(const QString &code, const QString &path, const QString &detail)
{
    const QString where = path.isEmpty() ? QString() : QStringLiteral(": %1").arg(path);
    const QString why = detail.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(detail);
    if (code == QLatin1String("busy"))
        return QStringLiteral("На хосте уже идёт другая передача файлов");
    if (code == QLatin1String("session"))
        return QStringLiteral("На хосте нет графического сеанса пользователя или он сменился");
    if (code == QLatin1String("changed"))
        return QStringLiteral("Содержимое буфера обмена на хосте изменилось") + where;
    if (code == QLatin1String("read"))
        return QStringLiteral("Не удалось прочитать файл на хосте") + where + why;
    if (code == QLatin1String("write"))
        return QStringLiteral("Не удалось записать файл на хосте") + where + why;
    if (code == QLatin1String("space"))
        return QStringLiteral("На хосте недостаточно места");
    if (code == QLatin1String("cancelled"))
        return QStringLiteral("Передача отменена");
    if (code == QLatin1String("too_many"))
        return QStringLiteral("Слишком много файлов");
    if (code == QLatin1String("too_deep") || code == QLatin1String("long_path"))
        return QStringLiteral("Слишком длинный путь") + where;
    if (code == QLatin1String("memory"))
        return QStringLiteral("На хосте не хватило памяти");
    if (code == QLatin1String("protocol"))
        return QStringLiteral("Ошибка протокола передачи файлов") + where;
    return QStringLiteral("Ошибка передачи файлов (%1)").arg(code) + where + why;
}

QString safeFileName(const QString &name)
{
    QString out;
    out.reserve(name.size());
    for (const QChar ch : name) {
        const bool bad = ch.unicode() < 0x20 || ch == QLatin1Char('/') || ch == QChar(0)
#ifdef Q_OS_WIN
                         || QStringLiteral("<>:\"\\|?*").contains(ch)
#endif
            ;
        out.append(bad ? QChar('_') : ch);
    }
#ifdef Q_OS_WIN
    // Windows отбрасывает точки и пробелы в конце имени; зарезервированные имена устройств
    // недоступны с любым расширением.
    while (out.endsWith(QLatin1Char('.')) || out.endsWith(QLatin1Char(' ')))
        out.chop(1);
    const QString base = out.section(QLatin1Char('.'), 0, 0).trimmed().toUpper();
    static const QStringList reserved{QStringLiteral("CON"), QStringLiteral("PRN"), QStringLiteral("AUX"),
                                      QStringLiteral("NUL"), QStringLiteral("CONIN$"), QStringLiteral("CONOUT$")};
    const bool device = reserved.contains(base) ||
                        (base.size() == 4 && (base.startsWith(QLatin1String("COM")) || base.startsWith(QLatin1String("LPT"))) &&
                         base.at(3).isDigit());
    if (device)
        out.prepend(QLatin1Char('_'));
#endif
    if (out.isEmpty() || out == QLatin1String(".") || out == QLatin1String(".."))
        out = QStringLiteral("_");
    return out;
}

QString clipboardFilesRoot()
{
    return QStandardPaths::writableLocation(QStandardPaths::TempLocation) + QStringLiteral("/dno-tool-clipboard");
}

void removeOldTransfers(const QString &root, qint64 maxAgeSecs)
{
    const QDateTime limit = QDateTime::currentDateTime().addSecs(-maxAgeSecs);
    QDir dir(root);
    const QFileInfoList items = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QFileInfo &item : items) {
        if (item.isSymLink() || item.lastModified() > limit)
            continue;
        QDir(item.absoluteFilePath()).removeRecursively();
    }
}

ClipboardFiles::ClipboardFiles()
{
    m_clock.start();
}

ClipboardFiles::~ClipboardFiles() = default;

void ClipboardFiles::sendJson(const QJsonObject &object)
{
    if (send)
        send(msgFilesJson(QJsonDocument(object).toJson(QJsonDocument::Compact)));
}

void ClipboardFiles::report(TransferStatus &status, bool force)
{
    const qint64 now = m_clock.elapsed();
    if (!force && now - m_lastReport < ProgressMs)
        return;
    m_lastReport = now;
    if (progress)
        progress(status);
}

// --- На хост --------------------------------------------------------------------------------

bool ClipboardFiles::walk(Push &push, const QString &abs, const QString &rel, int depth, QString *error)
{
    if (depth > MaxDepth) {
        *error = QStringLiteral("Слишком глубокая вложенность папок: %1").arg(QDir::toNativeSeparators(abs));
        return false;
    }
    QDir dir(abs);
    const QFileInfoList items =
        dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::Name);
    for (const QFileInfo &item : items) {
        // Ссылки на папки внутри не обходятся (петли); ссылка на файл копируется как файл.
        if ((item.isSymLink() || item.isJunction()) && item.isDir())
            continue;
        if (!item.isDir() && !item.isFile())
            continue;
        const QString name = item.fileName();
        if (name.toUtf8().size() > MaxNameBytes) {
            *error = QStringLiteral("Слишком длинное имя: %1").arg(QDir::toNativeSeparators(item.absoluteFilePath()));
            return false;
        }
        const QString childRel = rel + QLatin1Char('/') + name;
        if (childRel.toUtf8().size() > MaxRelativeBytes) {
            *error = QStringLiteral("Слишком длинный путь: %1").arg(QDir::toNativeSeparators(item.absoluteFilePath()));
            return false;
        }
        if (push.entries.size() >= MaxEntries) {
            *error = QStringLiteral("Слишком много файлов (больше %1)").arg(MaxEntries);
            return false;
        }
        PushEntry entry;
        entry.abs = item.absoluteFilePath();
        entry.rel = childRel;
        entry.dir = item.isDir();
        entry.size = entry.dir ? 0 : QFile(entry.abs).size();
        entry.mtime = item.lastModified().toSecsSinceEpoch();
        entry.mode = unixMode(item);
        push.entries.append(entry);
        if (entry.dir) {
            ++push.status.dirs;
            if (!walk(push, entry.abs, childRel, depth + 1, error))
                return false;
        } else {
            ++push.status.files;
            push.status.bytes += entry.size;
        }
    }
    return true;
}

void ClipboardFiles::push(int id, const QStringList &paths)
{
    TransferStatus failed;
    failed.id = id;
    failed.push = true;
    failed.state = TransferStatus::Failed;
    if (m_push) {
        failed.error = QStringLiteral("Уже идёт передача файлов на хост");
        report(failed, true);
        return;
    }
    if (!m_available) {
        failed.error = QStringLiteral("Передача файлов недоступна: на хосте нет сеанса пользователя");
        report(failed, true);
        return;
    }
    auto push = std::make_unique<Push>();
    push->status.id = id;
    push->status.push = true;
    report(push->status, true);
    QString error;
    for (const QString &path : paths) {
        const QFileInfo info(path);
        const QString name = info.fileName();
        if (name.isEmpty() || !info.exists() || (!info.isDir() && !info.isFile()))
            continue;
        if (name.toUtf8().size() > MaxNameBytes) {
            error = QStringLiteral("Слишком длинное имя: %1").arg(QDir::toNativeSeparators(path));
            break;
        }
        PushEntry entry;
        entry.abs = info.absoluteFilePath();
        entry.rel = name;
        entry.dir = info.isDir();
        entry.size = entry.dir ? 0 : QFile(entry.abs).size();
        entry.mtime = info.lastModified().toSecsSinceEpoch();
        entry.mode = unixMode(info);
        push->entries.append(entry);
        if (entry.dir) {
            ++push->status.dirs;
            if (!walk(*push, entry.abs, name, 1, &error))
                break;
        } else {
            ++push->status.files;
            push->status.bytes += entry.size;
        }
    }
    if (error.isEmpty() && push->entries.isEmpty())
        error = QStringLiteral("В буфере обмена нет файлов, которые можно передать");
    if (!error.isEmpty()) {
        push->status.state = TransferStatus::Failed;
        push->status.error = error;
        report(push->status, true);
        return;
    }
    m_push = std::move(push);
    m_push->status.state = TransferStatus::Running;
    QJsonObject object{{QStringLiteral("t"), QStringLiteral("push")},
                       {QStringLiteral("x"), id},
                       {QStringLiteral("files"), m_push->status.files},
                       {QStringLiteral("dirs"), m_push->status.dirs},
                       {QStringLiteral("bytes"), m_push->status.bytes}};
    sendJson(object);
    report(m_push->status, true);
    pump();
}

void ClipboardFiles::pump()
{
    while (m_push && !m_push->doneSent) {
        Push &push = *m_push;
        if (push.file.isOpen()) {
            const qint64 want = qMin<qint64>(Chunk, push.left);
            if (push.status.done - push.acked + want > Window)
                return;
            const QByteArray chunk = push.file.read(want);
            if (chunk.isEmpty()) {
                const QString path = QDir::toNativeSeparators(push.file.fileName());
                const QString reason = push.file.error() != QFile::NoError ? push.file.errorString()
                                                                         : QStringLiteral("файл стал короче");
                sendCancel(push.status.id);
                finishPush(TransferStatus::Failed, QStringLiteral("Не удалось прочитать %1: %2").arg(path, reason));
                return;
            }
            if (send)
                send(msgFilesData(quint32(push.status.id), chunk));
            push.left -= chunk.size();
            push.status.done += chunk.size();
            if (push.left <= 0)
                push.file.close();
            report(push.status, false);
            continue;
        }
        if (push.next < push.entries.size()) {
            const PushEntry &entry = push.entries.at(push.next++);
            if (!entry.dir) {
                push.file.setFileName(entry.abs);
                if (!push.file.open(QIODevice::ReadOnly)) {
                    const QString reason = push.file.errorString();
                    sendCancel(push.status.id);
                    finishPush(TransferStatus::Failed, QStringLiteral("Не удалось открыть %1: %2")
                                                           .arg(QDir::toNativeSeparators(entry.abs), reason));
                    return;
                }
                push.left = entry.size;
                ++push.status.fileIndex;
                push.status.name = entry.rel;
            }
            sendJson(QJsonObject{{QStringLiteral("t"), QStringLiteral("entry")},
                                 {QStringLiteral("x"), push.status.id},
                                 {QStringLiteral("path"), entry.rel},
                                 {QStringLiteral("dir"), entry.dir},
                                 {QStringLiteral("size"), entry.size},
                                 {QStringLiteral("mode"), entry.mode},
                                 {QStringLiteral("mtime"), entry.mtime}});
            if (!entry.dir && push.left <= 0)
                push.file.close();
            continue;
        }
        sendJson(QJsonObject{{QStringLiteral("t"), QStringLiteral("done")}, {QStringLiteral("x"), push.status.id}});
        push.doneSent = true;
        report(push.status, true);
    }
}

void ClipboardFiles::finishPush(TransferStatus::State state, const QString &error)
{
    if (!m_push)
        return;
    std::unique_ptr<Push> push = std::move(m_push);
    push->file.close();
    push->status.state = state;
    push->status.error = error;
    report(push->status, true);
}

// --- С хоста --------------------------------------------------------------------------------

void ClipboardFiles::fetch(int id, quint32 offer, const QString &root)
{
    TransferStatus status;
    status.id = id;
    status.push = false;
    if (m_fetch || !m_available) {
        status.state = TransferStatus::Failed;
        status.error = m_fetch ? QStringLiteral("Уже идёт копирование файлов с хоста")
                               : QStringLiteral("Передача файлов недоступна: на хосте нет сеанса пользователя");
        report(status, true);
        return;
    }
    QDir().mkpath(root);
    QTemporaryDir directory(root + QStringLiteral("/XXXXXX"));
    if (!directory.isValid()) {
        status.state = TransferStatus::Failed;
        status.error = QStringLiteral("Не удалось создать папку %1").arg(QDir::toNativeSeparators(root));
        report(status, true);
        return;
    }
    directory.setAutoRemove(false);
    m_fetch = std::make_unique<Fetch>();
    m_fetch->status = status;
    m_fetch->directory = directory.path();
    sendJson(QJsonObject{{QStringLiteral("t"), QStringLiteral("fetch")},
                         {QStringLiteral("x"), id},
                         {QStringLiteral("id"), qint64(offer)}});
    report(m_fetch->status, true);
}

bool ClipboardFiles::closeFetchFile(QString *error)
{
    Fetch &fetch = *m_fetch;
    if (!fetch.file.isOpen())
        return true;
    bool ok = fetch.file.flush();
    if (ok && fetch.mtime > 0)
        fetch.file.setFileTime(QDateTime::fromSecsSinceEpoch(fetch.mtime), QFileDevice::FileModificationTime);
#ifndef Q_OS_WIN
    if (ok && (fetch.mode & 0100))
        fetch.file.setPermissions(fetch.file.permissions() | QFile::ExeOwner | QFile::ExeUser);
#endif
    if (!ok)
        *error = QStringLiteral("Не удалось записать %1: %2")
                     .arg(QDir::toNativeSeparators(fetch.file.fileName()), fetch.file.errorString());
    fetch.file.close();
    return ok;
}

void ClipboardFiles::fetchEntry(const QJsonObject &object)
{
    Fetch &fetch = *m_fetch;
    const QString path = object.value(QStringLiteral("path")).toString();
    const bool dir = object.value(QStringLiteral("dir")).toBool();
    const qint64 size = object.value(QStringLiteral("size")).toInteger(dir ? 0 : -1);
    if (fetch.file.isOpen() || !validRemotePath(path) || size < 0) {
        sendCancel(fetch.status.id);
        finishFetch(TransferStatus::Failed, filesErrorText(QStringLiteral("protocol"), path, {}));
        return;
    }
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    QString parent;
    if (slash >= 0) {
        const auto found = fetch.dirs.constFind(path.left(slash));
        if (found == fetch.dirs.constEnd()) {
            sendCancel(fetch.status.id);
            finishFetch(TransferStatus::Failed, filesErrorText(QStringLiteral("protocol"), path, {}));
            return;
        }
        parent = *found + QLatin1Char('/');
    }
    const QString local = uniquePath(fetch.directory, parent + safeFileName(path.mid(slash + 1)));
    const QString full = fetch.directory + QLatin1Char('/') + local;
    if (slash < 0)
        fetch.status.paths.append(QDir::toNativeSeparators(full));
    if (dir) {
        if (!QDir().mkpath(full)) {
            sendCancel(fetch.status.id);
            finishFetch(TransferStatus::Failed,
                        QStringLiteral("Не удалось создать папку %1").arg(QDir::toNativeSeparators(full)));
            return;
        }
        fetch.dirs.insert(path, local);
        return;
    }
    fetch.file.setFileName(full);
    if (!fetch.file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        const QString reason = fetch.file.errorString();
        sendCancel(fetch.status.id);
        finishFetch(TransferStatus::Failed,
                    QStringLiteral("Не удалось создать %1: %2").arg(QDir::toNativeSeparators(full), reason));
        return;
    }
    fetch.left = size;
    fetch.mtime = object.value(QStringLiteral("mtime")).toInteger(0);
    fetch.mode = object.value(QStringLiteral("mode")).toInt(0644);
    ++fetch.status.fileIndex;
    fetch.status.name = path;
    if (!size) {
        QString error;
        if (!closeFetchFile(&error)) {
            sendCancel(fetch.status.id);
            finishFetch(TransferStatus::Failed, error);
            return;
        }
    }
    report(fetch.status, false);
}

void ClipboardFiles::finishFetch(TransferStatus::State state, const QString &error)
{
    if (!m_fetch)
        return;
    std::unique_ptr<Fetch> fetch = std::move(m_fetch);
    fetch->file.close();
    fetch->status.state = state;
    fetch->status.error = error;
    if (state != TransferStatus::Done) {
        fetch->status.paths.clear();
        QDir(fetch->directory).removeRecursively();
    }
    report(fetch->status, true);
}

// --- Сообщения сервера ---------------------------------------------------------------------

void ClipboardFiles::onJson(const QByteArray &json)
{
    const QJsonObject object = QJsonDocument::fromJson(json).object();
    const QString type = object.value(QStringLiteral("t")).toString();
    const int x = object.value(QStringLiteral("x")).toInt(0);
    if (type == QLatin1String("hello")) {
        m_available = object.value(QStringLiteral("session")).toBool();
        if (availability)
            availability(m_available, object.value(QStringLiteral("user")).toString());
        return;
    }
    if (type == QLatin1String("offer")) {
        FilesOffer offer;
        offer.id = quint32(object.value(QStringLiteral("id")).toInteger(0));
        offer.files = object.value(QStringLiteral("files")).toInteger(0);
        offer.dirs = object.value(QStringLiteral("dirs")).toInteger(0);
        offer.bytes = object.value(QStringLiteral("bytes")).toInteger(0);
        offer.items = object.value(QStringLiteral("items")).toInt(0);
        offer.name = object.value(QStringLiteral("name")).toString();
        offer.error = object.value(QStringLiteral("error")).toString();
        if (offered)
            offered(offer);
        return;
    }
    const bool forPush = m_push && m_push->status.id == x;
    const bool forFetch = m_fetch && m_fetch->status.id == x;
    if (type == QLatin1String("error")) {
        const QString text = filesErrorText(object.value(QStringLiteral("code")).toString(),
                                            object.value(QStringLiteral("path")).toString(),
                                            object.value(QStringLiteral("detail")).toString());
        if (forPush)
            finishPush(TransferStatus::Failed, text);
        else if (forFetch)
            finishFetch(TransferStatus::Failed, text);
        return;
    }
    if (forPush && type == QLatin1String("ack")) {
        m_push->acked = qMax(m_push->acked, object.value(QStringLiteral("bytes")).toInteger(0));
        report(m_push->status, false);
        pump();
        return;
    }
    if (forPush && type == QLatin1String("pushed")) {
        m_push->status.done = m_push->status.bytes;
        finishPush(TransferStatus::Done);
        return;
    }
    if (!forFetch)
        return;
    if (type == QLatin1String("start")) {
        Fetch &fetch = *m_fetch;
        fetch.started = true;
        fetch.status.state = TransferStatus::Running;
        fetch.status.files = object.value(QStringLiteral("files")).toInteger(0);
        fetch.status.dirs = object.value(QStringLiteral("dirs")).toInteger(0);
        fetch.status.bytes = object.value(QStringLiteral("bytes")).toInteger(0);
        const QStorageInfo storage(fetch.directory);
        if (storage.isValid() && storage.bytesAvailable() >= 0 &&
            storage.bytesAvailable() < fetch.status.bytes + SpaceReserve) {
            sendCancel(fetch.status.id);
            finishFetch(TransferStatus::Failed, QStringLiteral("Недостаточно места на диске %1")
                                                    .arg(QDir::toNativeSeparators(storage.rootPath())));
            return;
        }
        report(fetch.status, true);
    } else if (type == QLatin1String("entry")) {
        fetchEntry(object);
    } else if (type == QLatin1String("done")) {
        QString error;
        if (m_fetch->file.isOpen() && m_fetch->left > 0)
            error = filesErrorText(QStringLiteral("protocol"), m_fetch->status.name, {});
        else
            closeFetchFile(&error);
        if (!error.isEmpty()) {
            finishFetch(TransferStatus::Failed, error);
            return;
        }
        m_fetch->status.done = m_fetch->status.bytes;
        finishFetch(TransferStatus::Done);
    }
}

void ClipboardFiles::onData(quint32 transfer, const QByteArray &data)
{
    if (!m_fetch || quint32(m_fetch->status.id) != transfer)
        return;
    Fetch &fetch = *m_fetch;
    if (!fetch.file.isOpen() || data.size() > fetch.left) {
        sendCancel(fetch.status.id);
        finishFetch(TransferStatus::Failed, filesErrorText(QStringLiteral("protocol"), fetch.status.name, {}));
        return;
    }
    if (fetch.file.write(data) != data.size()) {
        const QString text = QStringLiteral("Не удалось записать %1: %2")
                                 .arg(QDir::toNativeSeparators(fetch.file.fileName()), fetch.file.errorString());
        sendCancel(fetch.status.id);
        finishFetch(TransferStatus::Failed, text);
        return;
    }
    fetch.left -= data.size();
    fetch.status.done += data.size();
    if (fetch.left <= 0) {
        QString error;
        if (!closeFetchFile(&error)) {
            sendCancel(fetch.status.id);
            finishFetch(TransferStatus::Failed, error);
            return;
        }
    }
    report(fetch.status, false);
}

void ClipboardFiles::sendCancel(int id)
{
    sendJson(QJsonObject{{QStringLiteral("t"), QStringLiteral("cancel")}, {QStringLiteral("x"), id}});
}

void ClipboardFiles::cancel(int id)
{
    const bool push = m_push && m_push->status.id == id;
    const bool fetch = m_fetch && m_fetch->status.id == id;
    if (!push && !fetch)
        return;
    sendCancel(id);
    if (push)
        finishPush(TransferStatus::Cancelled);
    if (fetch)
        finishFetch(TransferStatus::Cancelled);
}

void ClipboardFiles::connectionLost()
{
    const QString text = QStringLiteral("Соединение с хостом прервано");
    finishPush(TransferStatus::Failed, text);
    finishFetch(TransferStatus::Failed, text);
    m_available = false;
}

} // namespace dno::vnc
