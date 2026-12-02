#pragma once

// «О программе»: версия, проверка и загрузка обновлений через ядро (/updates, события
// updates.*), ссылки, волновой фон и музыка из модуля XM (assets/music/about.xm) с кнопкой
// звука; выключенный звук помнит ViewState about_dialog.music_muted.

#include <QDialog>
#include <QJsonObject>

#include <memory>

class QLabel;
class QPushButton;
class QToolButton;
class QVBoxLayout;

namespace dno {

class CoreConnection;
class ModuleMusicPlayer;
class WaveBackdrop;
namespace xm {
struct Module;
}

class AboutDialog : public QDialog
{
    Q_OBJECT

public:
    explicit AboutDialog(CoreConnection *connection, QWidget *parent = nullptr);
    ~AboutDialog() override;

    QLabel *versionLabel() const { return m_versionLabel; }
    QPushButton *updateButton() const { return m_updateButton; }
    QToolButton *muteButton() const { return m_muteButton; }
    QLabel *creditsLabel() const { return m_creditsLabel; }
    ModuleMusicPlayer *musicPlayer() const { return m_music; }
    WaveBackdrop *backdrop() const { return m_backdrop; }
    bool isChecked() const { return m_checked; }
    // Без окон сообщений и открытия папки (тесты): итог загрузки - сигнал downloadFinished.
    void setQuiet(bool quiet) { m_quiet = quiet; }
    void startUpdate();
    void done(int result) override;

signals:
    void checkFinished();
    void downloadFinished(bool success, const QString &message);

protected:
    void showEvent(QShowEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    void buildMusicRow(QVBoxLayout *layout, const xm::Module *module);
    void applyMute(bool muted);
    void checkUpdates();
    void onCheckResult(const QJsonObject &result);
    void onEvent(const QJsonObject &event);
    void onDownloadFinished(const QJsonObject &data);

    CoreConnection *m_connection;
    ModuleMusicPlayer *m_music = nullptr;
    WaveBackdrop *m_backdrop = nullptr;
    QLabel *m_versionLabel = nullptr;
    QPushButton *m_updateButton = nullptr;
    QLabel *m_creditsLabel = nullptr;
    QToolButton *m_muteButton = nullptr;
    bool m_closed = false;
    bool m_downloading = false;
    bool m_checked = false;
    bool m_quiet = false;
};

} // namespace dno
