#pragma once

#include <QJsonObject>
#include <QWidget>

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;

namespace dno {

class CoreConnection;

// Вкладка «Хранение данных» окна «Настройки»: пользовательские или системные данные,
// экспорт и импорт архива данных. Системные данные - только с правами администратора.
class StorageTab : public QWidget
{
    Q_OBJECT

public:
    explicit StorageTab(CoreConnection *connection, QWidget *parent = nullptr);

    void reload();
    // Переключить место хранения: transfer - none, copy или replace (PUT /storage/mode).
    void switchStorage(const QString &kind, const QString &transfer);
    // Экспорт в файл (пустой пароль - без паролей) и импорт из файла.
    void exportTo(const QString &path, const QString &password);
    void importFrom(const QString &path, const QString &password);

    QJsonObject info() const { return m_info; }
    QRadioButton *userRadio() const { return m_user; }
    QRadioButton *systemRadio() const { return m_system; }
    QPushButton *applyButton() const { return m_apply; }
    QLabel *statusLabel() const { return m_status; }
    QLabel *currentLabel() const { return m_current; }

signals:
    // Данные экспортированы или импортированы: текст итога.
    void finished(bool ok, const QString &text);
    // Выбор места хранения записан самой программой (ядро права не имеет): нужен перезапуск.
    void restartRequested();

private:
    // Системные данные при правах администратора у программы, а не у ядра (оно без прав или это runtime
    // пользователя в службе): перенос и запись выбора выполняет программа.
    void switchToSystemLocally(const QString &transfer);
    void updateButtons();
    void askAndSwitch();
    void chooseExport();
    void chooseImport();
    void showStatus(const QString &text, bool error);
    // Папка хранилища образов (параметр ядра images.directory) и образов ISO (images.iso_directory).
    void reloadImageDir();
    void saveImageDir();
    // Приём подключений DNO Recovery (раздел ядра recovery: listen_enabled, listen_port).
    void saveRecoveryListener();
    void showRecoveryListener(const QJsonObject &listener);

    CoreConnection *m_connection;
    QJsonObject m_info;
    QLineEdit *m_imageDir = nullptr;
    QLineEdit *m_isoDir = nullptr;
    QPushButton *m_imageSave = nullptr;
    QCheckBox *m_recoveryListen = nullptr;
    QSpinBox *m_recoveryPort = nullptr;
    QPushButton *m_recoverySave = nullptr;
    QLabel *m_recoveryNote = nullptr;
    QLabel *m_imageNote = nullptr;
    QLabel *m_current = nullptr;
    QRadioButton *m_user = nullptr;
    QRadioButton *m_system = nullptr;
    QLabel *m_rights = nullptr;
    QPushButton *m_apply = nullptr;
    QLabel *m_status = nullptr;
};

// Вкладка «Служба»: установка, запуск, остановка и автозапуск ядра-службы, ключи ядра.
class DaemonTab : public QWidget
{
    Q_OBJECT

public:
    explicit DaemonTab(CoreConnection *connection, QWidget *parent = nullptr);

    void reload();
    void run(const QString &action);
    bool m_busy = false;
    void setBusy(bool busy);
    void setAutostart(bool enabled);

    QJsonObject state() const { return m_state; }
    QLabel *statusLabel() const { return m_status; }
    QLabel *keysLabel() const { return m_keys; }
    QLabel *coreLabel() const { return m_core; }
    QLabel *errorLabel() const { return m_error; }
    QPushButton *installButton() const { return m_install; }
    QPushButton *startButton() const { return m_start; }
    QCheckBox *autostartCheck() const { return m_autostart; }

signals:
    void openKeys();

private:
    void apply(const QJsonObject &state);
    void loadKeys();
    void showCoreMode();

    CoreConnection *m_connection;
    QJsonObject m_state;
    QLabel *m_status = nullptr;
    QLabel *m_path = nullptr;
    QLabel *m_warning = nullptr;
    QLabel *m_keys = nullptr;
    QLabel *m_core = nullptr;
    QLabel *m_error = nullptr;
    QPushButton *m_install = nullptr;
    QPushButton *m_uninstall = nullptr;
    QPushButton *m_start = nullptr;
    QPushButton *m_stop = nullptr;
    QCheckBox *m_autostart = nullptr;
    bool m_loading = false;
};

} // namespace dno
