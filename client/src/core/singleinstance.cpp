#include "core/singleinstance.h"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace dno {

namespace {

const QByteArray ShowRequest = QByteArrayLiteral("show\n");
const QByteArray ShowReply = QByteArrayLiteral("ok\n");

// Имя сокета: в Linux - файл рядом с блокировкой, в Windows - канал с хэшем её пути.
QString serverName(const QString &lockFile)
{
#ifdef Q_OS_WIN
    const QByteArray hash = QCryptographicHash::hash(lockFile.toLower().toUtf8(), QCryptographicHash::Sha1);
    return QStringLiteral("dno-tool-") + QString::fromLatin1(hash.toHex().left(16));
#else
    return lockFile + QStringLiteral(".sock");
#endif
}

// PID из брошенной блокировки мог достаться чужому процессу. Qt сверяет программу по
// /proc/<pid>/exe, а у процесса другого пользователя она не читается, и он считается
// владельцем. Имя процесса (comm) читается у любого.
bool heldByForeignProcess(const QLockFile &lock)
{
#ifdef Q_OS_LINUX
    qint64 pid = 0;
    QString host;
    QString application;
    if (!lock.getLockInfo(&pid, &host, &application))
        return false;
    QFile comm(QStringLiteral("/proc/%1/comm").arg(pid));
    if (!comm.open(QIODevice::ReadOnly))
        return false;
    const QByteArray name = comm.readAll().trimmed();
    // python - прежняя программа, запущенная из исходников (блокировка общая).
    return !name.startsWith("dno-tool") && !name.startsWith("python") && !name.startsWith("tst_");
#else
    Q_UNUSED(lock)
    return false;
#endif
}

} // namespace

SingleInstance::SingleInstance(const QString &lockFile, QObject *parent) : QObject(parent), m_name(serverName(lockFile))
{
}

bool SingleInstance::acquire(QLockFile &lock, int timeoutMs)
{
    if (lock.tryLock(timeoutMs))
        return true;
    // Живой владелец держит на файле ещё и flock: тогда removeStaleLockFile откажет.
    return heldByForeignProcess(lock) && lock.removeStaleLockFile() && lock.tryLock(0);
}

bool SingleInstance::listen()
{
    // Блокировка у нас, значит сокет прежнего запуска брошен.
    QLocalServer::removeServer(m_name);
    m_server = new QLocalServer(this);
    connect(m_server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *socket = m_server->nextPendingConnection()) {
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            const auto read = [this, socket] {
                if (!socket->canReadLine() || socket->readLine() != ShowRequest)
                    return;
                socket->write(ShowReply);
                socket->flush();
                emit showRequested();
            };
            connect(socket, &QLocalSocket::readyRead, this, read);
            read();
        }
    });
    return m_server->listen(m_name);
}

bool SingleInstance::requestShow(int timeoutMs) const
{
#ifdef Q_OS_WIN
    // Иначе Windows не даст прежнему запуску вывести окно вперёд.
    AllowSetForegroundWindow(ASFW_ANY);
#endif
    QElapsedTimer timer;
    timer.start();
    QLocalSocket socket;
    socket.connectToServer(m_name);
    if (!socket.waitForConnected(timeoutMs))
        return false;
    socket.write(ShowRequest);
    socket.flush();
    while (!socket.canReadLine()) {
        const int left = timeoutMs - static_cast<int>(timer.elapsed());
        if (left <= 0 || !socket.waitForReadyRead(left))
            break;
    }
    return socket.readLine() == ShowReply;
}

} // namespace dno
