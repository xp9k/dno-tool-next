#pragma once

#include <QObject>
#include <QString>

class QLocalServer;
class QLockFile;

namespace dno {

// Один запуск на пользователя. Первый экземпляр держит блокировку (QLockFile) и слушает
// локальный сокет рядом с ней. Повторный запуск просит его показать окно: значка в трее
// может не быть видно, а окно спрятано.
class SingleInstance : public QObject
{
    Q_OBJECT

public:
    explicit SingleInstance(const QString &lockFile, QObject *parent = nullptr);

    // Занять блокировку; брошенную прежним запуском - снять.
    static bool acquire(QLockFile &lock, int timeoutMs);
    // Принимать просьбы повторных запусков (только у владельца блокировки).
    bool listen();
    // Просьба владельцу блокировки показать окно. false - он не ответил.
    bool requestShow(int timeoutMs = 5000) const;

signals:
    void showRequested();

private:
    QString m_name;
    QLocalServer *m_server = nullptr;
};

} // namespace dno
