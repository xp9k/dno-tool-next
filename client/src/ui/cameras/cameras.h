#pragma once

// «Камеры ЕЦХД»: список камер с состоянием записи и видеостена. Записью владеет ядро
// (`/cameras/...`, событие `cameras.state`): окно можно закрыть, запись продолжится.
// Вид стены (режим, пресеты, страницы) - ViewState `cameras_view`.

#include "ui/cameras/camerawall.h"
#include "ui/common/viewstate.h"

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QWidget>

class QButtonGroup;
class QLabel;
class QLineEdit;
class QStackedWidget;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;
class QDialogButtonBox;

namespace dno {

class CoreConnection;
class CameraPreviewController;
class CameraSettingsDialog;

// Выбор камеры для ячейки стены: дерево «адрес - кабинет - камера» с фильтром.
class CameraSelectionDialog : public QDialog
{
    Q_OBJECT

public:
    CameraSelectionDialog(const QList<CameraInfo> &cameras, const QString &iid, QWidget *parent = nullptr);

    QString selectedIid() const;
    QLineEdit *filterInput() const { return m_filter; }
    QTreeWidget *tree() const { return m_tree; }

public slots:
    void accept() override;

private:
    void selectionChanged();
    void applyFilter(const QString &text);

    QLineEdit *m_filter;
    QTreeWidget *m_tree;
    QLabel *m_empty;
    QDialogButtonBox *m_buttons;
    QHash<QString, QTreeWidgetItem *> m_items;
    QHash<QString, QString> m_search;
    QHash<QString, QTreeWidgetItem *> m_groups;  // "адрес" или "адрес\nкабинет"
    QHash<QString, bool> m_expanded;
    bool m_filtering = false;
};

class CamerasDialog : public QWidget
{
    Q_OBJECT

public:
    explicit CamerasDialog(CoreConnection *connection, QWidget *parent = nullptr);
    ~CamerasDialog() override;

    void handleEvent(const QString &type, const QJsonObject &data);
    // Изменены настройки камер (событие settings с ключом camera).
    void settingsChanged();

    QTreeWidget *tree() const { return m_tree; }
    CameraWall *wall() const { return m_wall; }
    QLabel *summaryLabel() const { return m_summaryLabel; }
    QLabel *credentialsLabel() const { return m_credentialsLabel; }
    QButtonGroup *modeButtons() const { return m_modeButtons; }
    QToolButton *recordWallButton() const { return m_recordWallButton; }
    CameraPreviewController *preview() const { return m_preview; }
    int viewMode() const { return m_viewMode; }
    CameraSettingsDialog *settingsDialog() const { return m_settingsDialog; }
    bool isLoaded() const { return m_loaded; }
    QJsonObject settings() const { return m_settings; }
    QStringList selectedIds() const;
    void setViewMode(int mode, const QString &anchor = QString());
    void startRecordings(const QStringList &ids);
    void stopRecording(const QString &iid);
    void openSettings();
    // Открыть поток выбранной камеры во внешнем плеере из настроек.
    void viewCamera();

signals:
    void loaded();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    void buildUi();
    void load();
    void applyState(const QJsonObject &state);
    void refreshTree();
    void refreshWall(const QString &anchor = QString());
    void syncPreview();
    void saveWallState();
    void treeCameraSelected();
    void focusCamera(const QString &iid);
    void selectWallCamera(int index);
    void showWallPopup(int index, const QPoint &pos);
    void showPopup(const QPoint &pos);
    void selectionPopup(const QPoint &pos);
    void openFolder();
    void startWallRecording();
    void stopSelected();
    void stopAll();
    void showStatusMessage(const QString &message);
    QList<CameraInfo> cameras() const;
    QJsonObject record(const QString &iid) const { return m_records.value(iid); }

    CoreConnection *m_connection;
    ViewState m_viewState;
    bool m_loaded = false;
    bool m_restoringWall = true;
    int m_viewMode = 0;
    int m_pendingMode = 0;  // режим стены до первого списка камер
    int m_previousGrid = 4;
    QString m_wallSignature;
    QString m_structure;
    QJsonObject m_settings;
    QStringList m_order;                      // порядок камер из ядра
    QHash<QString, QJsonObject> m_records;    // iid -> запись состояния
    QHash<QString, QString> m_urls;           // iid -> адрес потока для просмотра
    QHash<QString, QTreeWidgetItem *> m_itemMap;
    int m_urlGeneration = 0;

    QLabel *m_errorLabel;
    QLabel *m_credentialsLabel;
    QButtonGroup *m_modeButtons;
    QToolButton *m_recordWallButton;
    QToolButton *m_previousPageButton;
    QToolButton *m_nextPageButton;
    QLabel *m_summaryLabel;
    QTreeWidget *m_tree;
    QStackedWidget *m_pages;
    CameraWall *m_wall;
    QLabel *m_statusLabel;
    CameraPreviewController *m_preview;
    QPointer<CameraSettingsDialog> m_settingsDialog;
};

} // namespace dno
