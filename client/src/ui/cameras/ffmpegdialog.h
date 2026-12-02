#pragma once

// «Медиадвижок PyAV / FFmpeg»: версия комплекта, списки кодировщиков, фильтров и форматов,
// пробное кодирование CPU / GPU. Проверку ведёт ядро (`/media/diagnostics`, события `media.*`).

#include <QDialog>
#include <QHash>
#include <QJsonObject>

class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;

namespace dno {

class CoreConnection;

class FFmpegDialog : public QDialog
{
    Q_OBJECT

public:
    explicit FFmpegDialog(CoreConnection *connection, QWidget *parent = nullptr, const QString &reason = QString());

    void handleEvent(const QString &type, const QJsonObject &data);
    void start(bool checkGpu);
    bool isAvailable() const { return m_available; }
    bool isRunning() const { return !m_runId.isEmpty() || m_starting; }
    QLabel *statusLabel() const { return m_status; }
    QLabel *versionLabel() const { return m_version; }
    QTabWidget *capabilityTabs() const { return m_tabs; }
    QPlainTextEdit *listing(const QString &key) const { return m_lists.value(key); }
    QPushButton *refreshButton() const { return m_refresh; }
    QPushButton *gpuButton() const { return m_gpu; }

signals:
    void finished();

public slots:
    void done(int result) override;

private:
    void finish(const QString &error);

    CoreConnection *m_connection;
    QString m_runId;
    bool m_starting = false;
    bool m_available = false;
    QLabel *m_status;
    QLabel *m_version;
    QTabWidget *m_tabs;
    QHash<QString, QPlainTextEdit *> m_lists;
    QPushButton *m_refresh;
    QPushButton *m_gpu;
};

} // namespace dno
