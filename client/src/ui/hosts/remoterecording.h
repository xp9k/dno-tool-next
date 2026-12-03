#pragma once

// «Удалённая запись»: трансляция и запись экрана или камеры хоста. Процессом на хосте
// управляет сеанс ядра (`/hosts/{iid}/recording/sessions`): запуск, опрос, остановка,
// сканирование устройств, установка GStreamer и скачивание записи. Окно собирает
// параметры, показывает состояние (события `recording.*`) и запускает плееры. Идущую
// трансляцию ядро может записывать на этот компьютер (`local_start`, событие `recording.local`).

#include <QDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QStringList>

#include <functional>

class QCheckBox;
class QComboBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QProcess;
class QSpinBox;
class QTabWidget;
class QToolButton;
class QWidget;

namespace dno {

class CoreConnection;
struct ApiResult;

class RemoteRecordingDialog : public QDialog
{
    Q_OBJECT

public:
    RemoteRecordingDialog(CoreConnection *connection, const QJsonObject &host, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);

    QString sessionId() const { return m_sessionId; }
    QJsonObject state() const { return m_state; }
    // Строка состояния внизу окна: сеанс на хосте, итог поиска устройств.
    QLabel *statusLabel() const { return m_statusLabel; }
    QComboBox *captureTypeCombo() const { return m_captureTypeCombo; }
    QComboBox *captureInputCombo() const { return m_captureInputCombo; }
    QComboBox *engineCombo() const { return m_engineCombo; }
    QComboBox *resolutionCombo() const { return m_resolutionCombo; }
    QComboBox *fpsCombo() const { return m_fpsCombo; }
    QComboBox *audioDeviceCombo() const { return m_audioDeviceCombo; }
    QSpinBox *portSpin() const { return m_portSpin; }
    QToolButton *scanButton() const { return m_scanButton; }
    // Запуск и остановка трансляции и записи: одна кнопка на режим, подпись показывает состояние.
    QToolButton *startButton() const { return m_startButton; }
    QToolButton *recStartButton() const { return m_recStartButton; }
    QToolButton *downloadButton() const { return m_recDownloadButton; }
    QToolButton *closeButton() const { return m_closeButton; }
    QLineEdit *urlEdit() const { return m_urlEdit; }
    QLineEdit *recPathEdit() const { return m_recPathEdit; }
    QLineEdit *recFilenameEdit() const { return m_recFilenameEdit; }
    QLabel *recFileLabel() const { return m_recFileLabel; }
    QLabel *recSizeLabel() const { return m_recSizeLabel; }
    QLabel *downloadStatus() const { return m_downloadStatus; }
    QTabWidget *modeTabs() const { return m_modeTabs; }
    QCheckBox *passwordCheck() const { return m_passwordCheck; }
    // Запись трансляции на этот компьютер: папка, кнопка запуска и остановки, строка хода.
    QLineEdit *localDirEdit() const { return m_localDirEdit; }
    QToolButton *localRecordButton() const { return m_localRecButton; }
    QLabel *localStatusLabel() const { return m_localStatus; }
    QJsonObject localRecording() const { return m_local; }
    QStringList logLines(bool recording) const;

    // Ответ на вопрос при закрытии работающей сессии: "detach", "stop" или "cancel".
    // По умолчанию - окно с вопросом; тесты подставляют ответ.
    void setCloseAsker(std::function<QString()> asker) { m_closeAsker = std::move(asker); }

    // Скачать завершённую запись в файл без диалога выбора (окно и тесты).
    void downloadTo(const QString &path);

signals:
    void changed();

public slots:
    void reject() override;
    void done(int result) override;

protected:
    void showEvent(QShowEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    struct LogLine {
        QString text;
        QString kind;
    };

    void buildUi();
    void openSession();
    void sendAction(const QString &name, const QJsonObject &body = {},
                    std::function<void(const ApiResult &)> done = nullptr);
    void applyState(const QJsonObject &state);

    void loadSettings();
    void saveSettings();
    QList<QWidget *> captureWidgets() const;
    static QStringList captureWidgetNames();
    void updateTmpWarning();
    bool validateBinaryField(QLineEdit *edit, const QString &name);
    void validateAllBinaries();

    void profileChanged(int index);
    void captureTypeChanged();
    void populateAudioCombo(const QString &driver = QString());
    void audioDriverChanged(int index);
    void populateMonitorCombo(const QJsonArray &monitors);
    void scanDevices();
    void scanResult(const QJsonArray &video, const QJsonArray &audio, const QJsonArray &monitors, const QString &error);
    void deviceSelected(int index);
    void resolutionChanged(int index);
    void resetResolutionDefaults();
    void fillVideoDevices(const QJsonArray &devices);
    QString captureInput() const;
    QString streamUrl() const;
    void updateConnectionUrl();
    void engineChanged(int index);
    void transportChanged(int index);
    void installGstreamer();
    void gstInstallFinished(bool success, const QString &message);
    void copyUrl();
    void browsePath(const QString &name, QLineEdit *edit);
    QJsonObject captureSettings(QJsonObject *deviceEntry, QJsonObject *monitor) const;
    void beginSession(const QString &mode);
    void toggleSession(const QString &mode);
    QString sessionStatus() const;
    void openInPlayer(const QString &player);
    void playerDone(QProcess *process);
    void playerError(const QString &player, int error);
    void appendLog(const QString &line, const QString &kind = QString());
    void appendRecLog(const QString &line);
    void setLocalRecording(const QJsonObject &item);
    void loadLocalRecording();
    void toggleLocalRecording();
    void updateLocalStatus();
    void updateButtons();
    void sessionChanged();
    void sessionSnapshot(qint64 size);
    void finishClose();
    void killPlayers();
    void updateRecFilename();
    void filenameEdited();
    QString recFilepath() const;
    void downloadRecording(bool openEditor = false);
    void downloadFinished(const QString &output, const QString &error);
    void showLogDialog(bool recording);
    void forgetSession();
    void sessionAttached(const QJsonObject &data);
    QString askCloseAction();

    bool active() const;
    QString mode() const;
    QString code() const;
    bool busy() const;
    bool closing() const;

    CoreConnection *m_connection;
    QString m_iid;
    QString m_name;
    QString m_host;
    QString m_sessionId;
    bool m_opening = false;
    QJsonObject m_state;
    qint64 m_revision = 0;

    bool m_closing = false;
    bool m_shutdownSent = false;
    bool m_closeReady = false;
    int m_completionCode = QDialog::Rejected;
    QString m_generatedFilename;
    QString m_deviceStateId;
    QList<QProcess *> m_players;
    bool m_scanning = false;
    bool m_installing = false;
    bool m_downloading = false;
    QJsonArray m_scanResults;
    QJsonArray m_scanAudioResults;
    QJsonArray m_scanMonitorResults;
    QString m_recFilepath;
    qint64 m_recStartTime = 0;
    QString m_recDuration;
    // Последний показанный текст состояния сеанса: строку внизу он меняет только при
    // изменении, поэтому итог поиска устройств не затирается повторами состояния.
    QString m_sessionStatus;
    QList<LogLine> m_logLines;
    QList<LogLine> m_recLogLines;

    QLabel *m_statusLabel;
    QComboBox *m_captureTypeCombo;
    QComboBox *m_captureInputCombo;
    QToolButton *m_scanButton;
    QComboBox *m_profileCombo;
    QComboBox *m_inputFormatCombo;
    QComboBox *m_codecCombo;
    QComboBox *m_resolutionCombo;
    QComboBox *m_fpsCombo;
    QLineEdit *m_bitrateEdit;
    QGroupBox *m_audioGroup;
    QComboBox *m_audioSourceCombo;
    QComboBox *m_audioDeviceCombo;
    QComboBox *m_audioCodecCombo;
    QLineEdit *m_audioBitrateEdit;
    QTabWidget *m_modeTabs;
    QComboBox *m_engineCombo;
    QToolButton *m_gstInstallButton;
    QLabel *m_gstStatusLabel;
    QComboBox *m_transportCombo;
    QSpinBox *m_portSpin;
    QLineEdit *m_urlEdit;
    QToolButton *m_copyUrlButton;
    QLineEdit *m_ffplayPathEdit;
    QLineEdit *m_vlcPathEdit;
    QToolButton *m_startButton;
    QToolButton *m_ffplayButton;
    QToolButton *m_vlcButton;
    QToolButton *m_streamLogButton;
    QLineEdit *m_recPathEdit;
    QComboBox *m_recFormatCombo;
    QLineEdit *m_recFilenameEdit;
    QLabel *m_tmpWarning;
    QLabel *m_recFileLabel;
    QLabel *m_recSizeLabel;
    QLabel *m_recDurationLabel;
    QToolButton *m_recStartButton;
    QToolButton *m_recEditorButton;
    QToolButton *m_recDownloadButton;
    QToolButton *m_downloadCancelButton;
    QLabel *m_downloadStatus;
    QToolButton *m_recLogButton;
    QTabWidget *m_tabs;
    QToolButton *m_closeButton;
    QToolButton *m_retryButton;
    QCheckBox *m_passwordCheck;
    std::function<QString()> m_closeAsker;
    // Отметка записи на хосте в списке уже запрошена для работающей сессии.
    bool m_hostMarked = false;
    QLineEdit *m_localDirEdit;
    QToolButton *m_localRecButton;
    QToolButton *m_localFolderButton;
    QLabel *m_localStatus;
    // Элемент `/recording/local` этого хоста (пусто - записи нет), запрос в пути, последний файл.
    QJsonObject m_local;
    bool m_localPending = false;
    QString m_localLastFile;
    QString m_localError;
};

} // namespace dno
