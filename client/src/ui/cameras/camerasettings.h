#pragma once

// «Настройки камер ЕЦХД»: вкладки «Камеры» (адрес - кабинет - камера, учётные данные
// камеры), «Подключение», «Просмотр», «Запись», «Кодирование». Проверка и запись настроек -
// в ядре (`PUT /cameras/settings`), учётные данные камер сохраняются сразу
// (`PUT /credentials?scope=cameras`), выбор по умолчанию - по «Сохранить».

#include "ui/cameras/camerapreview.h"
#include "ui/common/credentialselector.h"
#include "ui/common/mediaplayers.h"

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QTreeWidget>

class QComboBox;
class QDialogButtonBox;
class QDoubleSpinBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QSlider;
class QSpinBox;
class QTabWidget;
class QToolButton;

namespace dno {

class CoreConnection;

// Учётные данные камер из ядра (`/credentials?scope=cameras`).
class CameraCredentialSource : public CredentialSource
{
    Q_OBJECT

public:
    explicit CameraCredentialSource(CoreConnection *connection, QObject *parent = nullptr);

    QJsonArray items() const override { return m_items; }
    QString defaultIid() const { return m_defaultIid; }
    // Набор {scope, default_iid, items}.
    void setCredentials(const QJsonObject &set);
    void reload(QObject *context, std::function<void(bool, const QString &)> done);
    void save(const QJsonArray &items, QObject *context, std::function<void(bool, const QString &)> done) override;
    void saveDefault(const QString &iid, QObject *context, std::function<void(bool, const QString &)> done);
    QString title() const override;
    QString hint() const override;
    QString savedMessage() const override;

private:
    CoreConnection *m_connection;
    QJsonArray m_items;
    QString m_defaultIid;
};

// Ползунок с подписью значения; special - текст для нуля.
class LabeledSlider : public QWidget
{
    Q_OBJECT

public:
    LabeledSlider(int low, int high, int value, const QString &suffix = QString(), const QString &special = QString(),
                  int step = 1, QWidget *parent = nullptr);
    int value() const;
    void setValue(int value);
    void setHint(const QString &text);
    QSlider *slider() const { return m_slider; }

private:
    void refresh(int value);

    QString m_suffix;
    QString m_special;
    QSlider *m_slider;
    QLabel *m_label;
};

// Дерево камер: перетаскивание адресов между адресами, кабинетов в адреса, камер в кабинеты.
class CamerasTree : public QTreeWidget
{
    Q_OBJECT

public:
    explicit CamerasTree(QWidget *parent = nullptr);
    // Уровень узла: 0 - адрес, 1 - кабинет, 2 - камера.
    static int kind(const QTreeWidgetItem *item);
    // Переместить узел по правилам дерева (открыто для тестов); false - перенос запрещён.
    bool moveItem(QTreeWidgetItem *source, QTreeWidgetItem *target);

protected:
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void dropEvent(QDropEvent *event) override;
};

class CameraSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit CameraSettingsDialog(CoreConnection *connection, QWidget *parent = nullptr);

    void handleEvent(const QString &type, const QJsonObject &data);
    bool isLoaded() const { return m_loaded; }
    CamerasTree *camerasTree() const { return m_camTree; }
    QTabWidget *tabs() const { return m_tabs; }
    QLabel *noticeLabel() const { return m_noticeLabel; }
    QLabel *previewLabel() const { return m_previewLabel; }
    QLabel *testResult() const { return m_testResult; }
    QPushButton *testButton() const { return m_testButton; }
    CredentialSelector *credentialSelector() const { return m_credentialSelector; }
    CameraCredentialSource *credentialSource() const { return m_credentialSource; }
    QLineEdit *outputEdit() const { return m_outputEdit; }
    QComboBox *previewDecodingCombo() const { return m_previewDecodingCombo; }
    QComboBox *previewOutputCombo() const { return m_previewOutputCombo; }
    QComboBox *playerCombo() const { return m_playerCombo; }
    QLineEdit *playerArgsEdit() const { return m_playerArgsEdit; }
    QToolButton *playerInsertButton() const { return m_playerInsertButton; }
    QPushButton *playerResetButton() const { return m_playerResetButton; }
    QLabel *playerHint() const { return m_playerHint; }
    // Выбрать плеер по значению настройки: имя или путь к программе (в списке её может ещё не быть).
    void selectPlayer(const QString &value);
    QComboBox *recordEncoderCombo() const { return m_recordEncoderCombo; }
    QComboBox *recordVideoCombo() const { return m_recordVideoCombo; }
    QWidget *extraField(const QString &key) const { return m_extraFields.value(key); }
    void addAddress();
    void addCabinet();
    void addCamera();
    void removeSelected();
    // Отмеченные устройства сканера: адрес потока (stream_address), иначе адрес хоста.
    void importDevices(const QList<QJsonObject> &devices);
    // Узлы камер списка (без схемы, порта и пути): сканер не предлагает добавить их ещё раз.
    QStringList cameraHosts() const;
    void testConnection();
    // Поиск путей RTSP по известным камерам (ядро, `POST /cameras/discover`): найденный адрес встаёт в колонку
    // «Адрес потока» до «Сохранить»; всё нашлось - окно молчит, при ошибках в конце открывается журнал.
    void discoverStreams(const QList<QTreeWidgetItem *> &items);
    void discoverAll();
    void stopDiscovery();
    bool discovering() const { return !m_discoverId.isEmpty(); }
    QString discoverId() const { return m_discoverId; }
    QPushButton *discoverButton() const { return m_discoverButton; }
    QDialog *discoveryLog() const { return m_discoveryLog; }
    // Камеры строки дерева: сама камера, камеры кабинета или адреса.
    QList<QTreeWidgetItem *> camerasOf(QTreeWidgetItem *item) const;
    // Меню строки дерева (item пустой - щелчок мимо строк); удаляет вызывающий.
    QMenu *treeMenu(QTreeWidgetItem *item, QWidget *parent = nullptr);
    // Собрать настройки окна; ошибка проверки дерева - в error.
    QJsonObject collectSettings(QString *error);
    // Плеер и параметры просмотра: хранятся у пользователя (ClientSettings), в collectSettings их нет.
    QJsonObject viewValues() const;
    void applyDecoderProbe(const QList<PreviewDecoder> &decoders);
    void updatePreviewHint();
    void save();

signals:
    void loaded();
    void saved();
    void hardwareLoaded();

public slots:
    void done(int result) override;

private:
    void setupUi();
    QWidget *buildCamerasTab();
    QWidget *buildConnectionTab();
    QWidget *buildViewTab();
    QWidget *buildPlayerGroup();
    MediaPlayer currentPlayer() const;
    void playerChanged();
    void updatePlayerHint();
    QWidget *buildRecordTab();
    QWidget *buildEncodingTab();
    QWidget *scroll(QWidget *widget);
    void addSliderField(QFormLayout *form, const QString &key, const QString &label, int low, int high,
                        const QString &suffix = QString(), const QString &special = QString(), int step = 1);
    void addIntegerField(QFormLayout *form, const QString &key, const QString &label, int low, int high,
                         const QString &suffix = QString());
    void load();
    void loadSettings();
    void loadData();
    void buildCamerasTree();
    QList<QTreeWidgetItem *> cameraItems() const;
    void refreshCredentialLabels();
    QString defaultCredentialIid() const;
    void updatePreview();
    void syncRecordVideo();
    void syncRecordAudio();
    QTreeWidgetItem *selectedAddressItem() const;
    QTreeWidgetItem *selectedCabinetItem() const;
    QTreeWidgetItem *newAddress(const QString &name);
    QTreeWidgetItem *newCabinet(QTreeWidgetItem *address, const QString &name);
    QTreeWidgetItem *newCamera(QTreeWidgetItem *cabinet, const QString &name, const QString &ip);
    int nextAddressIndex() const;
    int nextCabinetIndex(QTreeWidgetItem *address) const;
    int nextCameraIndex(QTreeWidgetItem *cabinet) const;
    void openScanner();
    void addDiscoverActions(QMenu *menu, QTreeWidgetItem *item);
    void showTreeMenu(const QPoint &pos);
    void applyDiscovery(const QJsonObject &data);
    void finishDiscovery(const QJsonObject &data);
    void updateDiscoverButton();
    void showDiscoveryLog(const QString &summary, const QStringList &lines);

    CoreConnection *m_connection;
    CameraCredentialSource *m_credentialSource;
    QJsonObject m_cfg;
    QString m_loadError;
    bool m_loaded = false;
    QString m_probeId;
    QString m_discoverId;
    int m_discoverTotal = 0;
    int m_discoverDone = 0;
    int m_discoverFound = 0;
    QStringList m_discoverProblems;
    QStringList m_discoverPassed;
    QPushButton *m_discoverButton = nullptr;
    QPointer<QDialog> m_discoveryLog;
    int m_previewGeneration = 0;
    QHash<QString, QWidget *> m_extraFields;

    QLabel *m_errorLabel;
    QLabel *m_noticeLabel;
    QTabWidget *m_tabs;
    QDialogButtonBox *m_buttonBox;
    CredentialSelector *m_credentialSelector;
    QSpinBox *m_timeoutSpin;
    QSpinBox *m_pingIntervalSpin;
    QPushButton *m_testButton;
    QLabel *m_testResult;
    QComboBox *m_previewDecodingCombo;
    QComboBox *m_previewOutputCombo;
    QLabel *m_previewRestartHint = nullptr;
    QList<PreviewDecoder> m_decoderProbe;
    QComboBox *m_previewFpsCombo;
    QComboBox *m_previewResolutionCombo;
    QComboBox *m_previewTransportCombo;
    QComboBox *m_playerCombo;
    QLineEdit *m_playerArgsEdit;
    QToolButton *m_playerInsertButton;
    QPushButton *m_playerResetButton;
    QLabel *m_playerHint;
    QList<MediaPlayer> m_players;          // пункты списка плееров по порядку
    QHash<QString, QString> m_playerArgs;  // параметры, введённые в этом окне: id плеера -> шаблон
    QComboBox *m_recordVideoCombo;
    QComboBox *m_recordEncoderCombo;
    QComboBox *m_recordPresetCombo;
    QComboBox *m_recordResolutionCombo;
    QComboBox *m_recordAudioCombo;
    QComboBox *m_recordAudioRateCombo;
    QComboBox *m_recordAudioChannelsCombo;
    QLineEdit *m_outputEdit;
    QLineEdit *m_pathMaskEdit;
    QLineEdit *m_fileMaskEdit;
    QDoubleSpinBox *m_maxHoursSpin;
    QDoubleSpinBox *m_minFreeSpin;
    QDoubleSpinBox *m_emergencyFreeSpin;
    QLabel *m_previewLabel;
    CamerasTree *m_camTree;
};

} // namespace dno
