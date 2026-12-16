#pragma once

// Файлы через буфер обмена kmsvnc: передача на хост (push) и с хоста (fetch).
//
// Работает в потоке соединения (VncViewerWorker): сообщения сервера приходят в onJson и
// onData, свои сообщения уходят через send. Файлы читаются и пишутся порциями: в сети
// не больше Window неподтверждённых байт (kmsvnc сообщает записанное на хосте сообщением
// ack), поэтому большой файл не копится в памяти и не задерживает кадры.
//
// Сервер: hello {session, user} - есть ли графический сеанс; offer {id, files, dirs, bytes,
// items, name} - на хосте скопированы файлы (files 0 - больше нет); start, entry, done,
// error, ack, pushed - ход передачи. Клиент: push, entry, done, cancel, fetch {id}.

#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QList>
#include <QMetaType>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QJsonObject;

namespace dno::vnc {

// Предложение файлов с хоста.
struct FilesOffer {
    quint32 id = 0;
    qint64 files = 0;
    qint64 dirs = 0;
    qint64 bytes = 0;
    int items = 0;   // верхних элементов в буфере
    QString name;    // имя первого из них
    QString error;   // хост не смог обойти файлы (код ошибки)
};

// Состояние передачи для окна.
struct TransferStatus {
    enum State { Preparing, Running, Done, Failed, Cancelled };
    int id = 0;
    bool push = true;      // на хост
    State state = Preparing;
    qint64 files = 0;      // всего
    qint64 dirs = 0;
    qint64 bytes = 0;
    qint64 fileIndex = 0;  // номер текущего файла с 1
    QString name;          // текущий файл: путь внутри передачи
    qint64 done = 0;       // передано байт
    QString error;
    QStringList paths;     // с хоста: верхние элементы на этом компьютере
    bool finished() const { return state == Done || state == Failed || state == Cancelled; }
};

class ClipboardFiles
{
public:
    static constexpr qint64 Window = 2 * 1024 * 1024;
    static constexpr int Chunk = 64 * 1024;
    static constexpr int ProgressMs = 100;
    static constexpr int MaxEntries = 200'000;
    static constexpr int MaxDepth = 64;
    // Запас свободного места сверх размера передачи.
    static constexpr qint64 SpaceReserve = 64 * 1024 * 1024;

    ClipboardFiles();
    ~ClipboardFiles();
    ClipboardFiles(const ClipboardFiles &) = delete;
    ClipboardFiles &operator=(const ClipboardFiles &) = delete;

    std::function<void(const QByteArray &)> send;
    std::function<void(const TransferStatus &)> progress;
    std::function<void(const FilesOffer &)> offered;
    std::function<void(bool available, const QString &user)> availability;

    // Есть ли на хосте сеанс, куда можно положить файлы (после hello).
    bool available() const { return m_available; }
    void onJson(const QByteArray &json);
    void onData(quint32 transfer, const QByteArray &data);

    // Передать на хост файлы и папки (пути этого компьютера).
    void push(int id, const QStringList &paths);
    // Принять файлы предложения offer в новую папку внутри root.
    void fetch(int id, quint32 offer, const QString &root);
    void cancel(int id);
    // Соединение закрыто: идущие передачи завершаются ошибкой.
    void connectionLost();

private:
    struct PushEntry {
        QString abs;
        QString rel;
        bool dir = false;
        qint64 size = 0;
        qint64 mtime = 0;
        int mode = 0;
    };
    struct Push {
        TransferStatus status;
        QList<PushEntry> entries;
        int next = 0;
        QFile file;
        qint64 left = 0;
        qint64 acked = 0;
        bool doneSent = false;
    };
    struct Fetch {
        TransferStatus status;
        QString directory;
        QHash<QString, QString> dirs;  // путь хоста -> путь внутри папки
        QFile file;
        qint64 left = 0;
        qint64 mtime = 0;
        int mode = 0;
        bool started = false;
    };

    void sendJson(const QJsonObject &object);
    // Сообщить серверу об отмене; состояние передачи меняет вызывающий.
    void sendCancel(int id);
    void report(TransferStatus &status, bool force);
    void pump();
    bool walk(Push &push, const QString &abs, const QString &rel, int depth, QString *error);
    void finishPush(TransferStatus::State state, const QString &error = {});
    void finishFetch(TransferStatus::State state, const QString &error = {});
    void fetchEntry(const QJsonObject &object);
    bool closeFetchFile(QString *error);

    bool m_available = false;
    std::unique_ptr<Push> m_push;
    std::unique_ptr<Fetch> m_fetch;
    QElapsedTimer m_clock;
    qint64 m_lastReport = 0;
};

// Текст ошибки сервера для окна.
QString filesErrorText(const QString &code, const QString &path, const QString &detail);
// Имя с хоста, допустимое на этом компьютере (в Windows - без запрещённых знаков и имён).
QString safeFileName(const QString &name);
// Папка файлов с хостов: <временная папка>/dno-tool-clipboard.
QString clipboardFilesRoot();
// Удалить передачи старше maxAgeSecs (вставка из них уже закончена).
void removeOldTransfers(const QString &root, qint64 maxAgeSecs);

} // namespace dno::vnc

Q_DECLARE_METATYPE(dno::vnc::FilesOffer)
Q_DECLARE_METATYPE(dno::vnc::TransferStatus)
