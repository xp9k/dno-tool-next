#include "ui/cameras/cameras.h"
#include "ui/common/clientsettings.h"
#include "core/sessionuser.h"
#include "core/coreconnection.h"
#include "ui/cameras/camerapreview.h"
#include "ui/cameras/camerasettings.h"
#include "ui/common/icons.h"
#include "ui/common/pending.h"

#include <QButtonGroup>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHideEvent>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QProcess>
#include <QPushButton>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace dno {

namespace {

const QString FlatToolButtonQss = QStringLiteral(
    "QToolButton { padding: 0; margin: 0; border: 1px solid transparent; border-radius: 4px; background: transparent; }"
    "QToolButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
    "QToolButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:checked { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:disabled { background: transparent; border: 1px solid transparent; }");

enum Column { ColAddress, ColCamera, ColOnline, ColStatus, ColTime, ColSize };
constexpr int KeyRole = Qt::UserRole;      // iid камеры или ключ группы
constexpr int GroupRole = Qt::UserRole + 1; // true у групп

QString stateText(const QString &status)
{
    static const QHash<QString, QString> texts = {
        {QStringLiteral("idle"), QStringLiteral("Ожидание")},
        {QStringLiteral("starting"), QStringLiteral("Подключение…")},
        {QStringLiteral("recording"), QStringLiteral("Запись")},
        {QStringLiteral("stopping"), QStringLiteral("Останавливается…")},
        {QStringLiteral("reconnecting"), QStringLiteral("Повтор подключения")},
        {QStringLiteral("error"), QStringLiteral("Ошибка")},
    };
    return texts.value(status, texts.value(QStringLiteral("idle")));
}

QString recordingElapsed(const QJsonObject &record)
{
    // Одинаковая длительность записи в списке и на видеостене.
    const double elapsed = record.value(QStringLiteral("elapsed")).toDouble(-1);
    if (elapsed < 0)
        return {};
    const qint64 seconds = qint64(elapsed);
    return QStringLiteral("%1:%2:%3")
        .arg(seconds / 3600, 2, 10, QLatin1Char('0'))
        .arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
        .arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

QIcon stateIcon(const QColor &color, int size = 12)
{
    // Цветной индикатор состояния записи в строке камеры.
    if (!color.isValid())
        return {};
    QPixmap pixmap(size, size);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawEllipse(1, 1, size - 2, size - 2);
    painter.end();
    return QIcon(pixmap);
}

QString humanSize(double value)
{
    const QStringList suffixes = {QStringLiteral("Б"), QStringLiteral("КиБ"), QStringLiteral("МиБ"),
                                  QStringLiteral("ГиБ"), QStringLiteral("ТиБ")};
    for (const QString &suffix : suffixes) {
        if (value < 1024 || suffix == suffixes.last())
            return QStringLiteral("%1 %2").arg(value, 0, 'f', 1).arg(suffix);
        value /= 1024;
    }
    return {};
}

QString statusColor(const QString &status)
{
    if (status == QLatin1String("recording"))
        return QStringLiteral("#198754");
    if (status == QLatin1String("error"))
        return QStringLiteral("#dc3545");
    if (status == QLatin1String("starting") || status == QLatin1String("reconnecting") || status == QLatin1String("stopping"))
        return QStringLiteral("#b07800");
    return {};
}

bool isRecordActive(const QJsonObject &record)
{
    return record.value(QStringLiteral("active")).toBool();
}

bool launchPlayer(const QString &player, const QString &url, const QString &caption)
{
    // Внешний плеер: системная ассоциация или программа из настроек (vlc, mpv, ffplay...).
    const QString name = player.trimmed();
    const QString lower = name.toLower();
    if (lower.isEmpty() || lower == QStringLiteral("системный") || lower == QLatin1String("system")
        || lower == QLatin1String("default"))
        return sessionuser::openUrl(QUrl(url));
    const QString exe = QFileInfo(name).isAbsolute() ? name : QStandardPaths::findExecutable(name);
    if (exe.isEmpty() || !QFileInfo(exe).isExecutable())
        return false;
    const QString base = QFileInfo(exe).fileName().toLower();
    QStringList args;
    if (base.contains(QLatin1String("vlc")))
        args = {url, QStringLiteral("--meta-title=%1").arg(caption)};
    else if (base.contains(QLatin1String("mpv")))
        args = {QStringLiteral("--title=%1").arg(caption), url};
    else
        args = {url};
    return sessionuser::startDetached(exe, args);
}

} // namespace

// --- Выбор камеры ------------------------------------------------------------------------

CameraSelectionDialog::CameraSelectionDialog(const QList<CameraInfo> &cameras, const QString &iid, QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("Выбор камеры ЕЦХД"));
    resize(600, 480);
    setMinimumSize(440, 320);
    setSizeGripEnabled(true);
    auto *layout = new QVBoxLayout(this);
    m_filter = new QLineEdit(this);
    m_filter->setPlaceholderText(QStringLiteral("Фильтр: адрес, кабинет, камера или IP"));
    m_filter->setClearButtonEnabled(true);
    m_filter->setAccessibleName(QStringLiteral("Фильтр камер"));
    layout->addWidget(m_filter);
    m_tree = new QTreeWidget(this);
    m_tree->setHeaderLabels({QStringLiteral("Камера"), QStringLiteral("Адрес RTSP")});
    m_tree->setUniformRowHeights(true);
    m_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    layout->addWidget(m_tree, 1);
    m_empty = new QLabel(QStringLiteral("Камеры не найдены"), this);
    m_empty->hide();
    layout->addWidget(m_empty);
    m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Выбрать"));
    m_buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Отмена"));
    connect(m_buttons, &QDialogButtonBox::accepted, this, &CameraSelectionDialog::accept);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(m_buttons);
    for (const CameraInfo &camera : cameras) {
        const QString address = camera.address;
        const QString cabinet = camera.address + QLatin1Char('\n') + camera.cabinet;
        if (!m_groups.contains(address)) {
            auto *node = new QTreeWidgetItem(m_tree, {camera.address});
            node->setIcon(0, icons::icon(QStringLiteral("folder")));
            m_groups.insert(address, node);
        }
        if (!m_groups.contains(cabinet)) {
            auto *node = new QTreeWidgetItem(m_groups.value(address), {camera.cabinet});
            node->setIcon(0, icons::icon(QStringLiteral("folder")));
            m_groups.insert(cabinet, node);
        }
        auto *item = new QTreeWidgetItem(m_groups.value(cabinet), {camera.camera, camera.ipAddress});
        item->setIcon(0, icons::icon(QStringLiteral("camera")));
        item->setToolTip(0, camera.caption);
        item->setData(0, Qt::UserRole, camera.iid);
        m_items.insert(camera.iid, item);
        m_search.insert(camera.iid, (camera.caption + QLatin1Char(' ') + camera.ipAddress).toCaseFolded());
    }
    connect(m_tree, &QTreeWidget::currentItemChanged, this, &CameraSelectionDialog::selectionChanged);
    connect(m_tree, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem *item) {
        if (!item->data(0, Qt::UserRole).isNull()) {
            m_tree->setCurrentItem(item);
            accept();
        }
    });
    connect(m_filter, &QLineEdit::textChanged, this, &CameraSelectionDialog::applyFilter);
    if (QTreeWidgetItem *selected = m_items.value(iid)) {
        for (QTreeWidgetItem *ancestor = selected->parent(); ancestor; ancestor = ancestor->parent())
            ancestor->setExpanded(true);
        m_tree->setCurrentItem(selected);
        m_tree->scrollToItem(selected);
    } else {
        for (auto it = m_groups.begin(); it != m_groups.end(); ++it)
            it.value()->setExpanded(!it.key().contains(QLatin1Char('\n')));
    }
    m_empty->setVisible(cameras.isEmpty());
    selectionChanged();
    m_filter->setFocus();
}

QString CameraSelectionDialog::selectedIid() const
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item || item->isHidden())
        return {};
    return item->data(0, Qt::UserRole).toString();
}

void CameraSelectionDialog::selectionChanged()
{
    m_buttons->button(QDialogButtonBox::Ok)->setEnabled(!selectedIid().isEmpty());
}

void CameraSelectionDialog::accept()
{
    if (!selectedIid().isEmpty())
        QDialog::accept();
}

void CameraSelectionDialog::applyFilter(const QString &text)
{
    const QStringList terms = text.toCaseFolded().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (!terms.isEmpty() && !m_filtering) {
        m_filtering = true;
        m_expanded.clear();
        for (auto it = m_groups.begin(); it != m_groups.end(); ++it)
            m_expanded.insert(it.key(), it.value()->isExpanded());
    }
    QList<QTreeWidgetItem *> visible;
    for (auto it = m_items.begin(); it != m_items.end(); ++it) {
        const QString &haystack = m_search.value(it.key());
        const bool matches = std::all_of(terms.begin(), terms.end(), [&](const QString &t) { return haystack.contains(t); });
        it.value()->setHidden(!matches);
        if (matches)
            visible.append(it.value());
    }
    // Сначала кабинеты, затем адреса: группа скрыта, если скрыты все дети.
    QStringList keys = m_groups.keys();
    std::sort(keys.begin(), keys.end(), [](const QString &a, const QString &b) { return a.count(QLatin1Char('\n')) > b.count(QLatin1Char('\n')); });
    for (const QString &key : keys) {
        QTreeWidgetItem *group = m_groups.value(key);
        bool allHidden = true;
        for (int i = 0; i < group->childCount(); ++i)
            allHidden = allHidden && group->child(i)->isHidden();
        group->setHidden(allHidden);
        if (!terms.isEmpty() && !group->isHidden())
            group->setExpanded(true);
        else if (terms.isEmpty() && m_filtering)
            group->setExpanded(m_expanded.value(key, false));
    }
    if (terms.isEmpty())
        m_filtering = false;
    if (selectedIid().isEmpty() && !visible.isEmpty()) {
        std::sort(visible.begin(), visible.end(), [this](QTreeWidgetItem *a, QTreeWidgetItem *b) {
            return m_tree->indexFromItem(a) < m_tree->indexFromItem(b) || (a->parent() != b->parent() && a->parent() < b->parent());
        });
        m_tree->setCurrentItem(visible.first());
    }
    m_empty->setVisible(visible.isEmpty());
    selectionChanged();
}

// --- Окно камер --------------------------------------------------------------------------

CamerasDialog::CamerasDialog(CoreConnection *connection, QWidget *parent) : QWidget(parent), m_connection(connection)
{
    setWindowTitle(QStringLiteral("Камеры ЕЦХД"));
    setWindowFlag(Qt::Window, true);
    // Своё системное окно до виджетов Qt Quick стены: без него Qt, встретив виджет Qt Quick, переводит
    // на QRhi ближайшее созданное окно, то есть главное, и пересоздаёт его (главное окно мигало).
    winId();
    resize(700, 520);
    const QVariant savedMode = m_viewState.get(QStringLiteral("cameras_view"), QStringLiteral("mode"), 0);
    const QVariant previous = m_viewState.get(QStringLiteral("cameras_view"), QStringLiteral("previous_grid"), 4);
    m_previousGrid = cameraGridModes().contains(previous.toInt()) ? previous.toInt() : 4;
    m_preview = new CameraPreviewController(this);
    buildUi();
    m_wall->restorePresets(m_viewState.get(QStringLiteral("cameras_view"), QStringLiteral("presets"), QVariantMap()),
                           m_viewState.get(QStringLiteral("cameras_view"), QStringLiteral("pages"), QVariantMap()));
    // Режим стены включается после первого списка камер от ядра: стена без камер сочла бы
    // сохранённые ячейки устаревшими и стёрла раскладку.
    m_pendingMode = cameraViewModes().contains(savedMode.toInt()) ? savedMode.toInt() : 0;
    m_modeButtons->button(m_pendingMode)->setChecked(true);
    load();
}

CamerasDialog::~CamerasDialog()
{
    m_preview->stop();
}

void CamerasDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    setMinimumSize(600, 400);
    m_errorLabel = new QLabel(this);
    m_errorLabel->setWordWrap(true);
    m_errorLabel->hide();
    layout->addWidget(m_errorLabel);
    // Напоминание о камерах, чьи учётные данные не прошли проверку.
    m_credentialsLabel = new QLabel(this);
    m_credentialsLabel->setWordWrap(true);
    m_credentialsLabel->setStyleSheet(QStringLiteral("color: #dc3545;"));
    m_credentialsLabel->hide();
    layout->addWidget(m_credentialsLabel);

    auto *toolbarWidget = new QWidget(this);
    toolbarWidget->setFixedHeight(36);
    toolbarWidget->setStyleSheet(FlatToolButtonQss);
    auto *toolbar = new QHBoxLayout(toolbarWidget);
    toolbar->setContentsMargins(0, 0, 0, 0);
    toolbar->setSpacing(2);
    QList<QToolButton *> buttons;
    auto *settings = new QToolButton(this);
    settings->setIcon(icons::icon(QStringLiteral("menu_settings")));
    settings->setToolTip(QStringLiteral("Настройки"));
    settings->setAccessibleName(QStringLiteral("Настройки"));
    connect(settings, &QToolButton::clicked, this, &CamerasDialog::openSettings);
    toolbar->addWidget(settings);
    buttons.append(settings);
    m_modeButtons = new QButtonGroup(this);
    for (int count : cameraViewModes()) {
        auto *button = new QToolButton(this);
        const QString suffix = count == CameraFocusLayout ? QStringLiteral("6_focus")
                               : count == 0             ? QStringLiteral("list")
                                                        : QString::number(count);
        button->setIcon(icons::toggleIcon(QStringLiteral("camera_view_") + suffix));
        button->setCheckable(true);
        QString tip;
        if (count == CameraFocusLayout)
            tip = QStringLiteral("Наблюдение: 6 камер - большая справа внизу, малые сверху и слева");
        else if (count == 6)
            tip = QStringLiteral("Наблюдение: 6 камер - сетка 3×2");
        else if (count == 0)
            tip = QStringLiteral("Список камер");
        else
            tip = QStringLiteral("Наблюдение: %1 %2").arg(count).arg(count == 1   ? QStringLiteral("камера")
                                                                       : count == 4 ? QStringLiteral("камеры")
                                                                                    : QStringLiteral("камер"));
        button->setToolTip(tip);
        button->setAccessibleName(tip);
        m_modeButtons->addButton(button, count);
        toolbar->addWidget(button);
        buttons.append(button);
    }
    m_recordWallButton = new QToolButton(this);
    m_recordWallButton->setIcon(icons::icon(QStringLiteral("menu_camera_record")));
    m_recordWallButton->setText(QStringLiteral("Записать доску"));
    m_recordWallButton->setToolTip(
        QStringLiteral("Начать запись всех камер на текущей доске. Уже запущенные записи продолжаются."));
    m_recordWallButton->setEnabled(false);
    connect(m_recordWallButton, &QToolButton::clicked, this, &CamerasDialog::startWallRecording);
    toolbar->addWidget(m_recordWallButton);
    buttons.append(m_recordWallButton);
    auto *stop = new QToolButton(this);
    stop->setIcon(icons::icon(QStringLiteral("menu_camera_stop")));
    stop->setToolTip(QStringLiteral("Остановить все"));
    stop->setAccessibleName(QStringLiteral("Остановить все"));
    connect(stop, &QToolButton::clicked, this, &CamerasDialog::stopAll);
    toolbar->addWidget(stop);
    buttons.append(stop);
    m_summaryLabel = new QLabel(this);
    m_summaryLabel->setWordWrap(true);
    m_summaryLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_summaryLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    toolbar->addWidget(m_summaryLabel, 1);
    m_previousPageButton = new QToolButton(this);
    m_nextPageButton = new QToolButton(this);
    const QList<std::tuple<QToolButton *, QString, QString>> pageButtons = {
        {m_previousPageButton, QStringLiteral("menu_back"), QStringLiteral("Предыдущая страница камер")},
        {m_nextPageButton, QStringLiteral("menu_forward"), QStringLiteral("Следующая страница камер")}};
    for (const auto &[button, key, text] : pageButtons) {
        button->setIcon(icons::icon(key));
        button->setToolTip(text);
        button->setAccessibleName(text);
        button->setVisible(false);
        toolbar->addWidget(button);
        buttons.append(button);
    }
    connect(m_previousPageButton, &QToolButton::clicked, this, [this] { m_wall->move(-1); });
    connect(m_nextPageButton, &QToolButton::clicked, this, [this] { m_wall->move(1); });
    m_modeButtons->button(0)->setChecked(true);
    connect(m_modeButtons, &QButtonGroup::idClicked, this, [this](int id) { setViewMode(id); });
    for (QToolButton *button : std::as_const(buttons)) {
        button->setAutoRaise(true);
        button->setIconSize(QSize(32, 32));
        button->setFixedSize(32, 32);
        button->setToolButtonStyle(Qt::ToolButtonIconOnly);
    }
    m_recordWallButton->setAccessibleName(QStringLiteral("Записать доску"));
    layout->addWidget(toolbarWidget);

    m_tree = new QTreeWidget(this);
    m_tree->setHeaderLabels({QStringLiteral("Адрес"), QStringLiteral("Камера"), QStringLiteral("Онлайн"),
                             QStringLiteral("Статус"), QStringLiteral("Время"), QStringLiteral("Размер")});
    m_tree->header()->setSectionResizeMode(QHeaderView::Interactive);
    m_tree->header()->setSectionsMovable(true);
    const QList<int> widths = {175, 100, 60, 125, 80, 90};
    for (int col = 0; col < widths.size(); ++col)
        m_tree->setColumnWidth(col, widths[col]);
    m_tree->header()->setSectionResizeMode(ColSize, QHeaderView::Stretch);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QWidget::customContextMenuRequested, this, &CamerasDialog::showPopup);
    m_pages = new QStackedWidget(this);
    m_pages->addWidget(m_tree);
    m_wall = new CameraWall(this);
    m_pages->addWidget(m_wall);
    connect(m_wall, &CameraWall::visibleChanged, this, &CamerasDialog::syncPreview);
    connect(m_wall, &CameraWall::visibleChanged, this, &CamerasDialog::saveWallState);
    connect(m_wall, &CameraWall::presetsChanged, this, &CamerasDialog::saveWallState);
    connect(m_tree, &QTreeWidget::currentItemChanged, this, &CamerasDialog::treeCameraSelected);
    connect(m_wall, &CameraWall::focusRequested, this, &CamerasDialog::focusCamera);
    connect(m_wall, &CameraWall::chooseRequested, this, &CamerasDialog::selectWallCamera);
    connect(m_wall, &CameraWall::menuRequested, this, &CamerasDialog::showWallPopup);
    connect(m_preview, &CameraPreviewController::updated, m_wall, &CameraWall::updateFrame);
    // QRhi вывода появляется после первой отрисовки плиток: декодер получает его с ближайшим кадром.
    connect(m_preview, &CameraPreviewController::updated, this, [this] { m_preview->setOutputRhi(m_wall->videoRhi()); });
    layout->addWidget(m_pages, 1);
    m_statusLabel = new QLabel(this);
    m_statusLabel->setWordWrap(true);
    m_statusLabel->hide();
    layout->addWidget(m_statusLabel);
}

void CamerasDialog::load()
{
    m_connection->get(QStringLiteral("/cameras"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            showStatusMessage(result.message);
            return;
        }
        const QJsonObject data = result.object();
        m_settings = data.value(QStringLiteral("settings")).toObject();
        // Плеер и параметры просмотра нужны только приложению: хранятся у пользователя, не в ядре.
        const QJsonObject view = cameraViewSettings();
        for (auto it = view.begin(); it != view.end(); ++it)
            m_settings.insert(it.key(), it.value());
        const QString error = data.value(QStringLiteral("load_error")).toString();
        m_errorLabel->setText(error);
        m_errorLabel->setVisible(!error.isEmpty());
        m_urls.clear();
        ++m_urlGeneration;
        const bool first = !m_loaded;
        m_loaded = true;
        applyState(data.value(QStringLiteral("state")).toObject());
        if (first) {
            if (m_pendingMode)
                setViewMode(m_pendingMode);
            m_restoringWall = false;
        }
        syncPreview();
        emit loaded();
    });
}

void CamerasDialog::settingsChanged()
{
    load();
}

void CamerasDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (type == QLatin1String("cameras.state") && m_loaded)
        applyState(data);
    else if ((type == QLatin1String("cameras.probe") || type == QLatin1String("cameras.discover")
              || type == QLatin1String("cameras.discover_done"))
             && m_settingsDialog)
        m_settingsDialog->handleEvent(type, data);
}

void CamerasDialog::applyState(const QJsonObject &state)
{
    m_order.clear();
    m_records.clear();
    for (const QJsonValue &value : state.value(QStringLiteral("records")).toArray()) {
        const QJsonObject record = value.toObject();
        const QString iid = record.value(QStringLiteral("iid")).toString();
        m_order.append(iid);
        m_records.insert(iid, record);
    }
    const QString notice = state.value(QStringLiteral("notice")).toString();
    if (m_credentialsLabel->text() != notice)
        m_credentialsLabel->setText(notice);
    m_credentialsLabel->setVisible(!notice.isEmpty());
    refreshTree();
}

QList<CameraInfo> CamerasDialog::cameras() const
{
    QList<CameraInfo> result;
    for (const QString &iid : m_order) {
        const QJsonObject r = m_records.value(iid);
        if (r.value(QStringLiteral("removed")).toBool())
            continue;
        result.append({iid, r.value(QStringLiteral("address")).toString(), r.value(QStringLiteral("cabinet")).toString(),
                       r.value(QStringLiteral("camera")).toString(), r.value(QStringLiteral("caption")).toString(),
                       r.value(QStringLiteral("ip_address")).toString(),
                       r.value(QStringLiteral("credential_error")).toString()});
    }
    return result;
}

void CamerasDialog::refreshTree()
{
    QString structure;
    for (const QString &iid : std::as_const(m_order)) {
        const QJsonObject r = m_records.value(iid);
        structure += iid + QLatin1Char('\t') + r.value(QStringLiteral("address")).toString() + QLatin1Char('\t')
                     + r.value(QStringLiteral("cabinet")).toString() + QLatin1Char('\t')
                     + r.value(QStringLiteral("camera")).toString() + QLatin1Char('\t')
                     + (r.value(QStringLiteral("removed")).toBool() ? QLatin1Char('1') : QLatin1Char('0')) + QLatin1Char('\n');
    }
    if (structure != m_structure) {
        QTreeWidgetItem *selected = m_tree->currentItem();
        const QString selectedId = selected && !selected->data(0, GroupRole).toBool() ? selected->data(0, KeyRole).toString()
                                                                                       : QString();
        QHash<QString, bool> expanded;
        std::function<void(QTreeWidgetItem *)> remember = [&](QTreeWidgetItem *item) {
            expanded.insert(item->data(0, KeyRole).toString(), item->isExpanded());
            for (int i = 0; i < item->childCount(); ++i)
                remember(item->child(i));
        };
        for (int i = 0; i < m_tree->topLevelItemCount(); ++i)
            remember(m_tree->topLevelItem(i));
        const QSignalBlocker blocker(m_tree);
        m_tree->clear();
        m_itemMap.clear();
        QHash<QString, QTreeWidgetItem *> groups;
        for (const QString &iid : std::as_const(m_order)) {
            const QJsonObject r = m_records.value(iid);
            const QString address = r.value(QStringLiteral("address")).toString();
            const QString cabinet = r.value(QStringLiteral("cabinet")).toString();
            const QString addressKey = address;
            const QString cabinetKey = address + QLatin1Char('\n') + cabinet;
            for (const auto &[key, label, isAddress] :
                 {std::tuple{addressKey, address, true}, std::tuple{cabinetKey, cabinet, false}}) {
                if (groups.contains(key))
                    continue;
                auto *node = isAddress ? new QTreeWidgetItem(m_tree, {label})
                                       : new QTreeWidgetItem(groups.value(addressKey), {label});
                node->setIcon(ColAddress, icons::icon(isAddress ? QStringLiteral("folder") : QStringLiteral("menu_folder")));
                QFont font = node->font(ColAddress);
                font.setBold(true);
                node->setFont(ColAddress, font);
                node->setData(0, KeyRole, key);
                node->setData(0, GroupRole, true);
                node->setExpanded(expanded.value(key, true));
                groups.insert(key, node);
            }
            auto *item = new QTreeWidgetItem(groups.value(cabinetKey));
            item->setIcon(ColCamera, icons::icon(QStringLiteral("camera")));
            item->setText(ColCamera, r.value(QStringLiteral("camera")).toString()
                                         + (r.value(QStringLiteral("removed")).toBool() ? QStringLiteral(" (удалена)") : QString()));
            item->setData(0, KeyRole, iid);
            m_itemMap.insert(iid, item);
            if (iid == selectedId)
                m_tree->setCurrentItem(item);
        }
        m_structure = structure;
    }
    int total = 0;
    int active = 0;
    int waiting = 0;
    for (const QString &iid : std::as_const(m_order)) {
        const QJsonObject r = m_records.value(iid);
        QTreeWidgetItem *item = m_itemMap.value(iid);
        if (!item)
            continue;
        const QString status = r.value(QStringLiteral("status")).toString();
        const QString path = r.value(QStringLiteral("path")).toString();
        const QHash<int, QString> values = {
            {ColOnline, r.value(QStringLiteral("online")).toBool() ? QStringLiteral("Онлайн") : QStringLiteral("Оффлайн")},
            {ColStatus, stateText(status)},
            {ColTime, recordingElapsed(r)},
            {ColSize, path.isEmpty() ? QString() : humanSize(r.value(QStringLiteral("size")).toDouble())},
        };
        for (auto it = values.begin(); it != values.end(); ++it) {
            if (item->text(it.key()) != it.value())
                item->setText(it.key(), it.value());
        }
        const QString error = r.value(QStringLiteral("error")).toString();
        item->setToolTip(ColStatus, error.isEmpty() ? stateText(status) : error);
        item->setToolTip(ColSize, QDir::toNativeSeparators(path));
        const QString color = statusColor(status);
        item->setForeground(ColStatus, color.isEmpty() ? palette().text() : QBrush(QColor(color)));
        item->setIcon(ColStatus, stateIcon(color.isEmpty() ? QColor() : QColor(color)));
        total += !r.value(QStringLiteral("removed")).toBool();
        active += status == QLatin1String("recording");
        waiting += status == QLatin1String("starting") || status == QLatin1String("reconnecting");
    }
    m_summaryLabel->setText(QStringLiteral("Камер: %1 • Запись: %2 • Подключение: %3").arg(total).arg(active).arg(waiting));
    refreshWall();
}

void CamerasDialog::saveWallState()
{
    if (m_restoringWall)
        return;
    QVariantMap map = m_viewState.map(QStringLiteral("cameras_view"));
    map.insert(QStringLiteral("presets"), m_wall->presets());
    map.insert(QStringLiteral("pages"), m_wall->pages());
    map.insert(QStringLiteral("mode"), m_viewMode);
    map.insert(QStringLiteral("previous_grid"), m_previousGrid);
    m_viewState.setMap(QStringLiteral("cameras_view"), map);
}

void CamerasDialog::treeCameraSelected()
{
    if (m_viewMode)
        return;
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item || item->data(0, GroupRole).toBool())
        return;
    const QString iid = item->data(0, KeyRole).toString();
    if (m_records.contains(iid) && !m_records.value(iid).value(QStringLiteral("removed")).toBool())
        m_wall->setSingleCamera(iid);
}

void CamerasDialog::showStatusMessage(const QString &message)
{
    m_statusLabel->setText(message);
    m_statusLabel->setVisible(!message.isEmpty());
}

void CamerasDialog::setViewMode(int count, const QString &anchor)
{
    if (!cameraViewModes().contains(count))
        return;
    if (!m_loaded) {
        // До списка камер режим только запоминается (см. конструктор).
        m_pendingMode = count;
        m_modeButtons->button(count)->setChecked(true);
        return;
    }
    const int oldCount = m_viewMode;
    if (count == 1 && cameraGridModes().contains(oldCount))
        m_previousGrid = oldCount;
    if (count == 1) {
        if (oldCount == 0 && anchor.isEmpty())
            treeCameraSelected();
        if (!anchor.isEmpty())
            m_wall->setSingleCamera(anchor);
    }
    m_viewMode = count;
    m_modeButtons->button(count)->setChecked(true);
    m_pages->setCurrentIndex(count ? 1 : 0);
    m_wallSignature.clear();
    refreshWall(anchor);
    syncPreview();
    saveWallState();
}

void CamerasDialog::refreshWall(const QString &anchor)
{
    if (!m_viewMode)
        return;
    const QList<CameraInfo> list = cameras();
    QString signature = QString::number(m_viewMode);
    for (const CameraInfo &c : list)
        signature += QLatin1Char('\n') + c.iid + QLatin1Char('\t') + c.caption + QLatin1Char('\t') + c.ipAddress
                     + QLatin1Char('\t') + c.credentialError;
    if (signature != m_wallSignature) {
        m_wallSignature = signature;
        m_wall->configure(list, m_viewMode, anchor);
    }
    for (const QString &iid : std::as_const(m_order)) {
        const QJsonObject r = m_records.value(iid);
        m_wall->updateRecording(iid, stateText(r.value(QStringLiteral("status")).toString()), recordingElapsed(r));
    }
}

void CamerasDialog::syncPreview()
{
    m_previousPageButton->setVisible(m_viewMode != 0);
    m_nextPageButton->setVisible(m_viewMode != 0);
    m_previousPageButton->setEnabled(m_wall->canMove(-1));
    m_nextPageButton->setEnabled(m_wall->canMove(1));
    m_recordWallButton->setEnabled(m_viewMode && !m_wall->visibleCameras().isEmpty());
    if (!m_viewMode || !isVisible() || !m_loaded) {
        m_preview->stop();
        return;
    }
    const QStringList resolution = m_settings.value(QStringLiteral("preview_resolution")).toString(QStringLiteral("1920x1080"))
                                       .split(QLatin1Char('x'));
    const QSize maximum(resolution.value(0).toInt(), resolution.value(1).toInt());
    const QHash<QString, QSize> sizes = m_wall->previewSizes(maximum.isValid() ? maximum : QSize(1920, 1080));
    QHash<QString, CameraPreviewController::Target> targets;
    QStringList missing;
    for (const CameraInfo &camera : m_wall->visibleCameras()) {
        if (!camera.credentialError.isEmpty()) {
            m_wall->updateFrame(camera.iid, QImage(), QSize(), 0, camera.credentialError);
            continue;
        }
        if (!m_urls.contains(camera.iid)) {
            missing.append(camera.iid);
            continue;
        }
        targets.insert(camera.iid, {m_urls.value(camera.iid), sizes.value(camera.iid, maximum)});
    }
    m_preview->setCameras(targets, m_settings.value(QStringLiteral("preview_transport")).toString(QStringLiteral("tcp")),
                          m_settings.value(QStringLiteral("preview_fps")).toInt(25));
    // Адрес RTSP с учётными данными приходит от ядра по запросу и хранится только в памяти окна.
    const int generation = m_urlGeneration;
    for (const QString &iid : std::as_const(missing)) {
        m_connection->get(QStringLiteral("/cameras/%1/stream").arg(iid), this, [this, iid, generation](const ApiResult &result) {
            if (generation != m_urlGeneration)
                return;
            if (!result.ok) {
                m_wall->updateFrame(iid, QImage(), QSize(), 0, result.message);
                return;
            }
            m_urls.insert(iid, result.object().value(QStringLiteral("url")).toString());
            syncPreview();
        });
    }
}

void CamerasDialog::focusCamera(const QString &iid)
{
    if (!iid.isEmpty())
        setViewMode(m_viewMode == 1 ? m_previousGrid : 1, iid);
}

void CamerasDialog::selectWallCamera(int index)
{
    if (!m_viewMode || index < 0 || index >= m_wall->tiles().size())
        return;
    QPointer<CameraTile> tile = m_wall->tiles()[index];
    CameraSelectionDialog dialog(m_wall->availableCameras(index), tile->iid(), this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QString iid = dialog.selectedIid();
    if (m_records.contains(iid) && !m_records.value(iid).value(QStringLiteral("removed")).toBool() && m_viewMode && tile
        && index < m_wall->tiles().size() && m_wall->tiles()[index] == tile)
        m_wall->choose(index, iid);
}

void CamerasDialog::showWallPopup(int index, const QPoint &pos)
{
    if (index < 0 || index >= m_wall->tiles().size())
        return;
    const QString iid = m_wall->tiles()[index]->iid();
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    menu.addAction(icons::icon(QStringLiteral("camera")), QStringLiteral("Выбрать камеру…"), this,
                   [this, index] { selectWallCamera(index); });
    if (m_records.contains(iid) && !m_records.value(iid).value(QStringLiteral("removed")).toBool()) {
        const bool active = isRecordActive(m_records.value(iid));
        QAction *start = menu.addAction(icons::icon(QStringLiteral("menu_camera_record")), QStringLiteral("Записать"), this,
                                        [this, iid] { startRecordings({iid}); });
        start->setEnabled(!active);
        QAction *stop = menu.addAction(icons::icon(QStringLiteral("menu_camera_stop")), QStringLiteral("Остановить запись"),
                                       this, [this, iid] { stopRecording(iid); });
        stop->setEnabled(active);
        menu.addSeparator();
        QAction *clear = menu.addAction(icons::icon(QStringLiteral("menu_delete")), QStringLiteral("Очистить ячейку"), this,
                                        [this, index] { m_wall->choose(index, QString()); });
        clear->setToolTip(QStringLiteral("Отключить просмотр камеры в этой ячейке"));
        if (QTreeWidgetItem *item = m_itemMap.value(iid)) {
            m_tree->setCurrentItem(item);
            menu.addSeparator();
            menu.addAction(icons::icon(QStringLiteral("menu_camera_view")), QStringLiteral("Открыть во внешнем плеере"), this,
                           &CamerasDialog::viewCamera);
            menu.addAction(icons::icon(QStringLiteral("menu_folder")), QStringLiteral("Открыть папку"), this,
                           &CamerasDialog::openFolder);
            markPending(menu.addAction(icons::icon(QStringLiteral("menu_video_editor")),
                                       QStringLiteral("Готовые записи в видеоредакторе…")),
                        "I");
        }
    }
    menu.exec(pos);
}

void CamerasDialog::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    syncPreview();
}

void CamerasDialog::hideEvent(QHideEvent *event)
{
    m_preview->stop();
    QWidget::hideEvent(event);
}

QStringList CamerasDialog::selectedIds() const
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item)
        return {};
    const QString key = item->data(0, KeyRole).toString();
    if (!item->data(0, GroupRole).toBool())
        return m_records.contains(key) ? QStringList{key} : QStringList{};
    // Группа: все камеры адреса или кабинета.
    QStringList result;
    for (const QString &iid : m_order) {
        const QJsonObject r = m_records.value(iid);
        const QString address = r.value(QStringLiteral("address")).toString();
        const QString cabinetKey = address + QLatin1Char('\n') + r.value(QStringLiteral("cabinet")).toString();
        if (key == address || key == cabinetKey)
            result.append(iid);
    }
    return result;
}

void CamerasDialog::viewCamera()
{
    const QStringList ids = selectedIds();
    if (ids.size() != 1)
        return;
    const QJsonObject r = m_records.value(ids.first());
    const QString credentialError = r.value(QStringLiteral("credential_error")).toString();
    if (!credentialError.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Плеер"), credentialError);
        return;
    }
    m_connection->get(QStringLiteral("/cameras/%1/stream").arg(ids.first()), this, [this](const ApiResult &result) {
        const QJsonObject data = result.object();
        if (!result.ok || !launchPlayer(cameraViewSettings().value(QStringLiteral("player")).toString(),
                                        data.value(QStringLiteral("url")).toString(),
                                        data.value(QStringLiteral("caption")).toString()))
            QMessageBox::warning(this, QStringLiteral("Плеер"),
                                 result.ok ? QStringLiteral("Не удалось открыть плеер. Проверьте путь в настройках") : result.message);
    });
}

void CamerasDialog::startRecordings(const QStringList &ids)
{
    if (ids.isEmpty())
        return;
    // Ответы собираются в одно сообщение об ошибках.
    auto errors = std::make_shared<QStringList>();
    auto remaining = std::make_shared<int>(int(ids.size()));
    QStringList unique;
    for (const QString &iid : ids) {
        if (!unique.contains(iid))
            unique.append(iid);
    }
    *remaining = int(unique.size());
    for (const QString &iid : std::as_const(unique)) {
        const QString caption = m_records.value(iid).value(QStringLiteral("caption")).toString();
        m_connection->request("POST", QStringLiteral("/cameras/%1/start").arg(iid), QJsonValue(), {}, this,
                              [this, errors, remaining, caption](const ApiResult &result) {
                                  if (!result.ok) {
                                      const QString line = caption + QStringLiteral(": ") + result.message;
                                      if (!errors->contains(line))
                                          errors->append(line);
                                  } else {
                                      applyState(result.object());
                                  }
                                  if (--*remaining == 0 && !errors->isEmpty())
                                      QMessageBox::warning(this, QStringLiteral("Запись"), errors->join(QLatin1Char('\n')));
                              });
    }
}

void CamerasDialog::stopRecording(const QString &iid)
{
    m_connection->request("POST", QStringLiteral("/cameras/%1/stop").arg(iid), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              if (result.ok)
                                  applyState(result.object());
                          });
}

void CamerasDialog::stopSelected()
{
    for (const QString &iid : selectedIds())
        stopRecording(iid);
}

void CamerasDialog::stopAll()
{
    m_connection->request("POST", QStringLiteral("/cameras/stop_all"), QJsonValue(), {}, this,
                          [this](const ApiResult &result) {
                              if (result.ok)
                                  applyState(result.object());
                          });
}

void CamerasDialog::startWallRecording()
{
    QStringList ids;
    if (m_viewMode) {
        for (const CameraInfo &camera : m_wall->visibleCameras()) {
            const QJsonObject r = m_records.value(camera.iid);
            if (!r.isEmpty() && !r.value(QStringLiteral("removed")).toBool() && !isRecordActive(r))
                ids.append(camera.iid);
        }
    }
    startRecordings(ids);
}

void CamerasDialog::openFolder()
{
    const QStringList ids = selectedIds();
    if (ids.isEmpty())
        return;
    m_connection->get(QStringLiteral("/cameras/%1/record_dir").arg(ids.first()), this, [this](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::warning(this, QStringLiteral("Папка"), result.message);
            return;
        }
        const QString path = result.object().value(QStringLiteral("path")).toString();
        if (!QFileInfo(path).isDir() || !sessionuser::openUrl(QUrl::fromLocalFile(path)))
            QMessageBox::warning(this, QStringLiteral("Папка"), QStringLiteral("Каталог записи недоступен"));
    });
}

void CamerasDialog::showPopup(const QPoint &pos)
{
    QTreeWidgetItem *item = m_tree->itemAt(pos);
    if (!item)
        return;
    m_tree->setCurrentItem(item);
    selectionPopup(m_tree->viewport()->mapToGlobal(pos));
}

void CamerasDialog::selectionPopup(const QPoint &pos)
{
    QTreeWidgetItem *item = m_tree->currentItem();
    if (!item)
        return;
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    if (!item->data(0, GroupRole).toBool())
        menu.addAction(icons::icon(QStringLiteral("menu_camera_view")), QStringLiteral("Посмотреть"), this,
                       &CamerasDialog::viewCamera);
    menu.addAction(icons::icon(QStringLiteral("menu_camera_record")), QStringLiteral("Записать"), this,
                   [this] { startRecordings(selectedIds()); });
    menu.addAction(icons::icon(QStringLiteral("menu_camera_stop")), QStringLiteral("Остановить"), this,
                   &CamerasDialog::stopSelected);
    menu.addAction(icons::icon(QStringLiteral("menu_folder")), QStringLiteral("Открыть папку"), this,
                   &CamerasDialog::openFolder);
    markPending(menu.addAction(icons::icon(QStringLiteral("menu_video_editor")),
                               QStringLiteral("Готовые записи в видеоредакторе…")),
                "I");
    menu.addSeparator();
    menu.addAction(icons::icon(QStringLiteral("menu_camera_stop")), QStringLiteral("Остановить все"), this,
                   &CamerasDialog::stopAll);
    menu.exec(pos);
}

void CamerasDialog::openSettings()
{
    CameraSettingsDialog dialog(m_connection, this);
    m_settingsDialog = &dialog;
    if (dialog.exec() == QDialog::Accepted)
        load();
}

} // namespace dno
