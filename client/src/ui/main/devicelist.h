#pragma once

#include "ui/main/devicetree.h"
#include "ui/main/hostinfo.h"

#include <QHash>
#include <QJsonArray>
#include <QListView>
#include <QPixmap>
#include <QScrollArea>
#include <QSet>
#include "ui/common/filterproxy.h"
#include <QSortFilterProxyModel>
#include <QStringList>

class QLabel;
class QMenu;
class QStandardItem;
class QStandardItemModel;
class QVBoxLayout;

namespace dno {

class HostInfoStore;

// QListView с высотой по содержимому.
class SectionListView : public QListView
{
    Q_OBJECT

public:
    explicit SectionListView(QWidget *parent = nullptr);
    void setGrid(const QSize &grid);
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

signals:
    void selectionPressed(SectionListView *view, bool keep);

protected:
    void resizeEvent(QResizeEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;

private:
    QSize m_grid;
};

class OnlineFilterProxy : public FilterProxyModel
{
    Q_OBJECT

public:
    using FilterProxyModel::FilterProxyModel;
    void setOnlineOnly(bool on);

protected:
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override;

private:
    bool m_onlineOnly = false;
};

// Список устройств: секции по папкам (« -> »),
// плитки IconMode, размер 32-512, «Только онлайн», подписи.
class DeviceListView : public QScrollArea
{
    Q_OBJECT

public:
    // RecordingRole - отметка записи перед подписью (hostinfo::Recording), RecoveryRole - отметка
    // DNO Recovery (recoverystate::Mark).
    enum Role { IidRole = Qt::UserRole + 1, OnlineRole, RecordingRole, RecoveryRole };

    explicit DeviceListView(QWidget *parent = nullptr);

    void setHosts(const QList<CheckedHost> &hosts);
    void setStatuses(const QHash<QString, bool> &statuses);
    void setIconSize(int size);
    void setOnlineOnly(bool on);
    void setCaptionFields(const QStringList &fields);
    // Порядок групп: "added" - по добавлению (новая группа в конец), "name" - по алфавиту.
    void setGroupOrder(const QString &order);
    QString groupOrder() const { return m_groupOrder; }
    // Сведения о хостах для подписей (имя компьютера, пользователь) и подсказки.
    void setHostInfo(HostInfoStore *store);
    // Подсказка: включённые поля (меню кнопки), живые поля - только при liveTooltip;
    // userMode - вид пользователя в подписи (login, full, both); sshPort - порт по умолчанию.
    void setInfoDisplay(const QStringList &tooltipFields, bool liveTooltip, const QString &userMode, int sshPort);
    QString itemText(const QString &iid) const;
    QStringList categories() const { return m_order; }
    QStringList selectedIids() const;
    // Все хосты списка по секциям, включая скрытые фильтром.
    QStringList allIids() const;
    int sectionCount(const QString &category) const;
    QString headerCountText(const QString &category) const;
    // Дерево задач для подменю «Выполнить команду».
    void setTasks(const QJsonArray &tasks) { m_tasks = tasks; }
    // Меню хоста или выделенных хостов в позиции pos вида (для тестов; удаляет вызывающий).
    QMenu *buildMenu(SectionListView *view, const QPoint &pos);
    SectionListView *sectionView(const QString &category) const;

    // Миниатюры экранов вместо иконок: режим, стиль (plain - без рамки), правило «только в сети».
    void setThumbnailMode(bool on);
    bool thumbnailMode() const { return m_thumbnailMode; }
    void setThumbnailStyle(bool plain);
    void setThumbnailRequireOnline(bool on) { m_thumbnailRequireOnline = on; }
    // Подменю «Veyon» в меню хоста - только при доступном Veyon оператора.
    void setVeyonFeaturesAvailable(bool available) { m_veyonAvailable = available; }
    // Удалённые ноды на связи: у их хостов в меню есть подменю «Veyon» (функции идут через ноду).
    void setReachableNodes(const QSet<QString> &nodes) { m_reachableNodes = nodes; }
    bool veyonFeaturesAvailable() const { return m_veyonAvailable; }
    // Ответ источника для хоста: кадр (status ok) или ошибка; cancelled не меняет плитку.
    void applyThumbnail(const QString &iid, const QString &status, const QString &backend, const QByteArray &data);
    // Перерисовать кадры под текущие размер, стиль и тему иконок без нового захвата.
    void refreshThumbnails();
    bool hasThumbnail(const QString &iid) const;
    QString thumbnailError(const QString &iid) const;
    QIcon itemIcon(const QString &iid) const;
    QString itemToolTip(const QString &iid) const;
    // Отметка перед подписью: трансляция на хосте (цвет текста) или запись (красная): удалённая
    // запись на хосте или запись трансляции на этот компьютер.
    hostinfo::Recording recordingMark(const QString &iid) const;
    int recoveryMark(const QString &iid) const;
    // Отметки записи и Recovery элемента (роли делегата).
    void setMarkRoles(QStandardItem *item, const QString &iid) const;

signals:
    void hostDoubleClicked(const QString &iid);
    // Задача из подменю «Выполнить команду» на хостах.
    void taskRequested(const QStringList &iids, const QJsonObject &task);
    // «Своя команда…» в подменю «Выполнить команду».
    void customCommandRequested(const QStringList &iids);
    // «Открыть в терминале»: системный терминал с ssh к хосту.
    void terminalRequested(const QString &iid);
    // «Обмен файлами»: окно SFTP-командера хоста.
    void sftpRequested(const QString &iid);
    // «Информация об устройстве»: карточка устройства.
    void deviceInfoRequested(const QString &iid);
    // «Редактор политик»: значения defaults .policy на хосте.
    void polkitRequested(const QString &iid);
    void kdeRequested(const QString &iid);
    void recordingRequested(const QString &iid);
    // Подменю «VNC»: view, control, password, restart.
    void vncRequested(const QString &iid, const QString &action);
    // Подменю «Veyon»: функция на одном хосте и окно Veyon (view, control).
    void featureRequested(const QString &iid, const QString &token);
    // Подменю «Управление» группового меню: функция на выделенных хостах со сводкой.
    void groupFeatureRequested(const QStringList &iids, const QString &token);
    void veyonAccessRequested(const QString &iid, const QString &mode);

private:
    struct Section {
        QWidget *widget = nullptr;
        QLabel *chevron = nullptr;
        QLabel *count = nullptr;
        SectionListView *view = nullptr;
        QStandardItemModel *model = nullptr;
        OnlineFilterProxy *proxy = nullptr;
    };

    Section &section(const QString &name);
    void applyGroupOrder();
    void updateGrid(Section &section);
    void updateCount(const QString &name);
    void toggleCollapse(const QString &name);
    void setCollapsed(const QString &name, bool collapsed, bool automatic);
    QString captionFor(const QString &iid) const;
    QIcon iconFor(const QString &iid) const;
    QStandardItem *itemFor(const QString &iid) const;
    void updateItem(const QString &iid);
    QString toolTipFor(const QString &iid) const;
    void onHostInfoUpdated(const QString &iid);

    struct Thumbnail {
        QPixmap frame;     // кадр источника
        QPixmap composed;  // плитка текущего размера и стиля
        QString error;     // текст ошибки источника для подсказки
        bool down = false; // значок «источник недоступен» (хост в сети)
    };
    int pad() const;
    void showMenu(SectionListView *view, const QPoint &pos);
    void addTaskActions(QMenu *menu, const QJsonArray &items, const QStringList &iids);

    QJsonArray m_tasks;
    QWidget *m_container;
    QVBoxLayout *m_layout;
    QHash<QString, Section> m_sections;
    // Группы в порядке добавления (m_order - порядок показа).
    QStringList m_added;
    QString m_groupOrder = QStringLiteral("added");
    QStringList m_order;
    QHash<QString, bool> m_statuses;
    QSet<QString> m_collapsed;
    QSet<QString> m_autoCollapsed;
    QStringList m_captionFields{QStringLiteral("name")};
    HostInfoStore *m_info = nullptr;
    QHash<QString, QJsonObject> m_hostData;  // запись хоста по iid
    QStringList m_tooltipFields = hostinfo::defaultTooltipFields();
    bool m_liveTooltip = false;
    QString m_userMode = QStringLiteral("login");
    int m_sshPort = 22;
    int m_iconSize = 64;
    bool m_onlineOnly = false;
    bool m_thumbnailMode = false;
    bool m_veyonAvailable = false;
    QSet<QString> m_reachableNodes;
    bool m_thumbnailPlain = false;
    bool m_thumbnailRequireOnline = true;
    QHash<QString, Thumbnail> m_thumbnails;
};

} // namespace dno
