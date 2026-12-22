#pragma once

#include <QJsonObject>
#include <QWidget>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;

namespace dno {

class CoreConnection;
class TlsKeyBox;

// Вкладка «Recovery» настроек ядра: папки образов, которые видит консоль DNO Recovery, приём её подключений и ключ
// TLS, которым ядро подтверждает себя Recovery и экранам хостов.
class RecoveryTab : public QWidget
{
    Q_OBJECT

public:
    explicit RecoveryTab(CoreConnection *connection, QWidget *parent = nullptr);

    void reload();

private:
    // Папки образов (параметры ядра images.directory и images.iso_directory).
    void saveFolders();
    // Приём подключений (раздел ядра recovery: listen_enabled, listen_port).
    void saveListener();
    void showListener(const QJsonObject &listener);
    void showStatus(const QString &text, bool error);

    CoreConnection *m_connection;
    QLineEdit *m_imageDir = nullptr;
    QLineEdit *m_isoDir = nullptr;
    QLabel *m_imageNote = nullptr;
    QCheckBox *m_listen = nullptr;
    QSpinBox *m_port = nullptr;
    QLabel *m_listenState = nullptr;
    TlsKeyBox *m_tlsKey = nullptr;
    QLabel *m_status = nullptr;
};

} // namespace dno
