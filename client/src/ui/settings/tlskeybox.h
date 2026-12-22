#pragma once

#include <QGroupBox>
#include <QJsonObject>

class QLabel;
class QPushButton;

namespace dno {

class CoreConnection;

// Группа «Ключ TLS ядра» (вкладка «Ключ TLS» настроек ядра и шаг мастера настройки): каким ключом ядро подтверждает
// себя kmsvnc, DNO Recovery и установщику ISO (встроенный или свой), его отпечаток, создание, импорт, экспорт,
// возврат встроенного и профиль recovery.conf для флешки. Ключ ведёт ядро (/tls-key), в окне его содержимого нет;
// менять его могут только с правами машины.
class TlsKeyBox : public QGroupBox
{
    Q_OBJECT

public:
    explicit TlsKeyBox(CoreConnection *connection, QWidget *parent = nullptr);

    void reload();
    // Состояние из ответа GET /tls-key.
    void showInfo(const QJsonObject &info);
    // Какой ключ действует, одной строкой (сводка мастера).
    QString summary() const;
    // Итог последнего действия под кнопками; при новом показе окна он уже не нужен.
    QLabel *statusLabel() const { return m_status; }
    void clearStatus() { showStatus(QString(), false); }
    // Записать действующий ключ в файл PEM под паролем и сделать действующим ключ из файла.
    void exportTo(const QString &path, const QString &password);
    void importText(const QString &content, const QString &password);
    void saveProfile(const QString &path);

    // Чем грозит смена ключа (вопрос перед созданием, импортом и возвратом встроенного).
    static QString changeWarning(bool custom);

signals:
    void status(const QString &text, bool error);

private:
    void change(const QString &title, const QByteArray &path, const QJsonObject &body, const QString &done);
    bool confirmChange(const QString &title);
    void chooseImport();
    void chooseExport();
    void chooseProfile();
    void updateButtons();
    void showStatus(const QString &text, bool error);

    CoreConnection *m_connection;
    QLabel *m_state = nullptr;
    QLabel *m_fingerprint = nullptr;
    QPushButton *m_generate = nullptr;
    QPushButton *m_import = nullptr;
    QPushButton *m_export = nullptr;
    QPushButton *m_reset = nullptr;
    QPushButton *m_profile = nullptr;
    QLabel *m_status = nullptr;
    bool m_loaded = false;
    bool m_custom = false;
    bool m_broken = false;
};

} // namespace dno
