#include "ui/tools/diagnostics.h"
#include "protocol/configfile.h"
#include "ui/common/viewstate.h"
#include "core/coreconnection.h"
#include "ui/main/devicetree.h"
#include "ui/common/groupedheader.h"
#include "ui/common/icons.h"
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>

namespace dno {

namespace {

const QString IconOk = QStringLiteral("result_success");
const QString IconErr = QStringLiteral("result_failure");
const QString IconWarn = QStringLiteral("result_warning");
const QString IconSkip = QStringLiteral("result_skip");
const QString IconAbort = QStringLiteral("result_cancelled");
const QString IconPending = QStringLiteral("result_pending");
const QString IconExecuting = QStringLiteral("result_executing");
const QString GroupHeader = QStringLiteral("Итог");
constexpr int HostAddressRole = Qt::UserRole + 1;
constexpr int DetailIcon = 16;

const QStringList &componentOrder()
{
    static const QStringList order = {QStringLiteral("ssh"), QStringLiteral("veyon"), QStringLiteral("vnc")};
    return order;
}

// Колонки компонента: (ключ проверки, подзаголовок).
const QList<QPair<QString, QString>> &componentCols(const QString &component)
{
    static const QHash<QString, QList<QPair<QString, QString>>> cols = {
        {QStringLiteral("ssh"),
         {{QStringLiteral("ssh.ping"), QStringLiteral("TCP-задержка")},
          {QStringLiteral("ssh.port"), QStringLiteral("Порт")},
          {QStringLiteral("ssh.auth"), QStringLiteral("Авторизация")},
          {QStringLiteral("ssh.echo"), QStringLiteral("Echo")},
          {QStringLiteral("ssh.sudo"), QStringLiteral("Sudo")}}},
        {QStringLiteral("veyon"),
         {{QStringLiteral("veyon.server_port"), QStringLiteral("Порт")},
          {QStringLiteral("veyon.service"), QStringLiteral("Сервис")},
          {QStringLiteral("veyon.autostart"), QStringLiteral("Автозапуск")},
          {QStringLiteral("veyon.handshake"), QStringLiteral("Рукопожатие")}}},
        {QStringLiteral("vnc"),
         {{QStringLiteral("vnc.backend"), QStringLiteral("Бекенд")},
          {QStringLiteral("vnc.port"), QStringLiteral("Порт")},
          {QStringLiteral("vnc.rfb"), QStringLiteral("RFB")},
          {QStringLiteral("vnc.activity"), QStringLiteral("Активность")},
          {QStringLiteral("vnc.autostart"), QStringLiteral("Автозапуск")},
          {QStringLiteral("vnc.auth"), QStringLiteral("Авторизация")}}},
    };
    static const QList<QPair<QString, QString>> none;
    const auto it = cols.find(component);
    return it == cols.end() ? none : *it;
}

QString componentLabel(const QString &component)
{
    return component == QLatin1String("ssh") ? QStringLiteral("SSH")
           : component == QLatin1String("veyon") ? QStringLiteral("Veyon")
                                                 : QStringLiteral("VNC");
}

QString shortLabel(const QString &key)
{
    const QString component = key.section(QLatin1Char('.'), 0, 0);
    for (const auto &[check, label] : componentCols(component)) {
        if (check == key)
            return label;
    }
    return key;
}

QString checkLabel(const QString &key)
{
    return componentLabel(key.section(QLatin1Char('.'), 0, 0)) + QStringLiteral(" / ") + shortLabel(key);
}

// Короткие заголовки относятся только к таблице, не к отчёту.
QString compactHeader(const QString &key)
{
    static const QHash<QString, QString> compact = {
        {QStringLiteral("ssh.ping"), QStringLiteral("TCP, мс")},   {QStringLiteral("ssh.auth"), QStringLiteral("Вход")},
        {QStringLiteral("veyon.autostart"), QStringLiteral("Авто")}, {QStringLiteral("veyon.handshake"), QStringLiteral("RFB")},
        {QStringLiteral("vnc.activity"), QStringLiteral("Работа")}, {QStringLiteral("vnc.autostart"), QStringLiteral("Авто")},
        {QStringLiteral("vnc.auth"), QStringLiteral("Вход")},
    };
    return compact.value(key, shortLabel(key));
}

const QSet<QString> &textChecks()
{
    static const QSet<QString> checks = {QStringLiteral("ssh.ping"), QStringLiteral("ssh.sudo"),
                                         QStringLiteral("vnc.backend")};
    return checks;
}

// Значение, которое колонка «Итог» показывает при успехе группы.
QString groupValueKey(const QString &component)
{
    return component == QLatin1String("ssh") ? QStringLiteral("ssh.ping")
           : component == QLatin1String("vnc") ? QStringLiteral("vnc.backend")
                                               : QString();
}

// Фильтры: (подпись, значок).
const QList<QPair<QString, QString>> &filters()
{
    static const QList<QPair<QString, QString>> list = {
        {QStringLiteral("Все"), QString()},          {QStringLiteral("Проблемы"), QString()},
        {QStringLiteral("Ошибки"), IconErr},         {QStringLiteral("Предупреждения"), IconWarn},
        {QStringLiteral("Неполные"), IconSkip},      {QStringLiteral("Без проблем"), IconOk},
    };
    return list;
}

QString filterStatus(int index)
{
    switch (index) {
    case 2: return QStringLiteral("Ошибки");
    case 3: return QStringLiteral("Предупреждения");
    case 4: return QStringLiteral("Неполные");
    case 5: return QStringLiteral("Без проблем");
    default: return QString();
    }
}

const QString FilterTooltip = QStringLiteral("Приоритет итога хоста: ошибка, предупреждение, неполная проверка, успех.\n"
                                             "Пропуски и отмена относятся к неполным.");

QString groupStateText(const QString &icon)
{
    static const QHash<QString, QString> texts = {
        {IconErr, QStringLiteral("есть ошибки")},     {IconWarn, QStringLiteral("есть предупреждения")},
        {IconExecuting, QStringLiteral("выполняется")}, {IconAbort, QStringLiteral("отменено")},
        {IconSkip, QStringLiteral("проверено не всё")}, {IconPending, QStringLiteral("ожидание")},
        {IconOk, QStringLiteral("без проблем")},
    };
    return texts.value(icon);
}

// Приоритет проблем (меньше - важнее); у остальных состояний приоритета нет.
int problemPriority(const QString &state)
{
    if (state == QLatin1String("error")) return 0;
    if (state == QLatin1String("warning")) return 1;
    if (state == QLatin1String("unavailable")) return 2;
    if (state == QLatin1String("skipped")) return 3;
    if (state == QLatin1String("cancelled")) return 4;
    return -1;
}

QString nextStepHint(const QString &key, const QString &state)
{
    if (state != QLatin1String("error") && state != QLatin1String("unavailable"))
        return {};
    if (key.endsWith(QLatin1String("port")) || key.endsWith(QLatin1String("ping")))
        return QStringLiteral("Проверьте адрес, порт, firewall и доступность службы.");
    if (key.startsWith(QLatin1String("ssh")))
        return QStringLiteral("Проверьте учётную запись и ключ SSH.");
    return QStringLiteral("Проверьте настройки выбранного сервиса и права доступа.");
}

QString plural(int count, const QString &one, const QString &few, const QString &many)
{
    if (count % 10 == 1 && count % 100 != 11)
        return one;
    if (count % 10 >= 2 && count % 10 <= 4 && (count % 100 < 12 || count % 100 > 14))
        return few;
    return many;
}

// Список из значения QSettings: строка через запятую или список.
QStringList splitSetting(const QVariant &value)
{
    if (!value.isValid())
        return {};
    QStringList items = value.typeId() == QMetaType::QStringList ? value.toStringList()
                                                                 : value.toString().split(QLatin1Char(','));
    items.removeAll(QString());
    return items;
}

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

QString hostIid(const QJsonObject &host)
{
    const QString iid = str(host, "iid");
    return iid.isEmpty() ? str(host, "host") : iid;
}

QString formatTime(double timestamp)
{
    return QDateTime::fromMSecsSinceEpoch(qint64(timestamp * 1000)).toString(QStringLiteral("dd.MM.yyyy HH:mm:ss"));
}

// Ячейки проверок: значок и текст по центру вместе; ячейка только с текстом - стандартно.
class CenteredIconDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        if (opt.icon.isNull()) {
            QStyledItemDelegate::paint(painter, option, index);
            return;
        }
        const QIcon icon = opt.icon;
        const QString text = opt.text;
        opt.icon = QIcon();
        opt.text.clear();
        opt.features &= ~QStyleOptionViewItem::HasDecoration;
        QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
        // Стиль рисует фон, выделение и фокус всей ячейки до содержимого.
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);
        const bool selected = opt.state & QStyle::State_Selected;
        const QIcon::Mode mode = !(opt.state & QStyle::State_Enabled) ? QIcon::Disabled
                                 : selected                         ? QIcon::Selected
                                                                    : QIcon::Normal;
        const QSize size = opt.decorationSize;
        const int spacing = text.isEmpty() ? 0 : 4;
        const int textWidth = text.isEmpty() ? 0 : opt.fontMetrics.horizontalAdvance(text);
        const int width = std::min(opt.rect.width(), size.width() + spacing + textWidth);
        const int left = opt.rect.left() + std::max(0, (opt.rect.width() - width) / 2);
        const QRect iconRect(left, opt.rect.top() + (opt.rect.height() - size.height()) / 2, size.width(), size.height());
        icon.paint(painter, iconRect, Qt::AlignCenter, mode);
        if (text.isEmpty())
            return;
        painter->save();
        painter->setFont(opt.font);
        painter->setPen(opt.palette.color(selected ? QPalette::HighlightedText : QPalette::Text));
        const QRect textRect(iconRect.right() + 1 + spacing, opt.rect.top(), opt.rect.right() - iconRect.right() - spacing,
                             opt.rect.height());
        painter->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft,
                          opt.fontMetrics.elidedText(text, Qt::ElideRight, textRect.width()));
        painter->restore();
    }
};

// Колонка «Хост»: значок итога, имя и серый адрес в одну строку.
class HostDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt(option);
        initStyleOption(&opt, index);
        QStyle *style = opt.widget ? opt.widget->style() : QApplication::style();
        const QRect textRect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, opt.widget);
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);
        const QString address = index.data(HostAddressRole).toString();
        if (address.isEmpty())
            return;
        const QFontMetrics &metrics = opt.fontMetrics;
        const int margin = style->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, opt.widget) + 1;
        const int left = textRect.left() + margin + metrics.horizontalAdvance(opt.text) + metrics.horizontalAdvance(QStringLiteral("  "));
        const int available = textRect.right() - margin - left;
        if (available < metrics.horizontalAdvance(QStringLiteral("0.0…")))
            return;
        const bool selected = opt.state & QStyle::State_Selected;
        painter->save();
        painter->setFont(opt.font);
        painter->setPen(opt.palette.color(selected ? QPalette::HighlightedText : QPalette::PlaceholderText));
        painter->drawText(QRect(left, textRect.top(), available, textRect.height()), Qt::AlignVCenter | Qt::AlignLeft,
                          metrics.elidedText(address, Qt::ElideRight, available));
        painter->restore();
    }
};

QFrame *separator()
{
    auto *line = new QFrame();
    line->setFrameShape(QFrame::VLine);
    line->setFrameShadow(QFrame::Sunken);
    return line;
}

} // namespace

QVariant DiagnosticsDetailsView::loadResource(int type, const QUrl &name)
{
    if (name.scheme() == QLatin1String("icon")) {
        const QString key = name.path().section(QLatin1Char('/'), -1);
        return icons::icon(key).pixmap(QSize(DetailIcon, DetailIcon), devicePixelRatioF());
    }
    return QTextBrowser::loadResource(type, name);
}

DiagnosticsDialog::DiagnosticsDialog(CoreConnection *connection, const QJsonArray &tree, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Диагностика - удалённое управление"));
    setMinimumSize(640, 480);
    resize(1100, 780);
    auto *layout = new QVBoxLayout(this);
    auto *content = new QWidget(this);
    layout->addWidget(content);
    buildUi(content);
    auto *buttons = new QDialogButtonBox();
    QPushButton *close = buttons->addButton(QStringLiteral("Закрыть"), QDialogButtonBox::RejectRole);
    connect(close, &QPushButton::clicked, this, &DiagnosticsDialog::reject);
    layout->addWidget(buttons);
    // Хосты из главного окна; заголовок дерева как у списков.
    m_tree->loadSnapshot(tree);
    m_tree->treeModel()->setHorizontalHeaderLabels({QStringLiteral("Списки")});
    connect(m_tree, &DeviceTreeView::checkedChanged, this, &DiagnosticsDialog::updateRunButton);
    m_timer = new QTimer(this);
    m_timer->setInterval(50);
    connect(m_timer, &QTimer::timeout, this, &DiagnosticsDialog::flushResults);
    m_timer->start();
    updateRunButton();
    // Вид окна - тот же файл config.conf, что у остальных окон, раздел [ui.diagnostics].
    m_settings = new QSettings(ViewState::fileName(), configfile::settingsFormat(), this);
    m_settings->beginGroup(QStringLiteral("diagnostics"));
    restoreState();
}

// --- Интерфейс ---------------------------------------------------------------------------

void DiagnosticsDialog::buildUi(QWidget *content)
{
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    // Панель действий: компоненты, запуск, повтор, отчёт, прогресс
    auto *bar = new QHBoxLayout();
    bar->setSpacing(6);
    bar->addWidget(new QLabel(QStringLiteral("Проверять:")));
    for (const QString &component : componentOrder()) {
        auto *check = new QCheckBox(componentLabel(component));
        check->setChecked(true);
        connect(check, &QCheckBox::toggled, this, &DiagnosticsDialog::componentsChanged);
        bar->addWidget(check);
        m_compChecks.insert(component, check);
    }
    bar->addWidget(separator());

    m_runButton = new QPushButton(QStringLiteral("Проверить"));
    m_runButton->setIcon(icons::icon(IconExecuting));
    m_runButton->setIconSize(QSize(18, 18));
    m_runButton->setToolTip(QStringLiteral("Проверить хосты, отмеченные галочками в дереве"));
    connect(m_runButton, &QPushButton::clicked, this, [this] { run(); });
    bar->addWidget(m_runButton);
    m_abortButton = new QPushButton(QStringLiteral("Прервать"));
    m_abortButton->setIcon(icons::icon(QStringLiteral("menu_abort")));
    m_abortButton->setIconSize(QSize(18, 18));
    connect(m_abortButton, &QPushButton::clicked, this, &DiagnosticsDialog::abortRun);
    m_abortButton->setVisible(false);
    bar->addWidget(m_abortButton);

    m_retryButton = new QPushButton(QStringLiteral("Повторить"));
    auto *retryMenu = new QMenu(m_retryButton);
    m_retryProblemsAction = retryMenu->addAction(QStringLiteral("Хосты с проблемами"), this, &DiagnosticsDialog::retryProblems);
    m_retryHostAction = retryMenu->addAction(QStringLiteral("Выбранный хост"), this, &DiagnosticsDialog::retrySelected);
    connect(retryMenu, &QMenu::aboutToShow, this, &DiagnosticsDialog::updateMenuActions);
    m_retryButton->setMenu(retryMenu);
    bar->addWidget(m_retryButton);

    m_reportButton = new QPushButton(QStringLiteral("Отчёт"));
    auto *reportMenu = new QMenu(m_reportButton);
    m_copyHostAction = reportMenu->addAction(QStringLiteral("Копировать выбранный хост"), this, &DiagnosticsDialog::copyHost);
    reportMenu->addAction(QStringLiteral("Копировать всё"), this, [this] { QApplication::clipboard()->setText(report()); });
    reportMenu->addAction(QStringLiteral("Сохранить всё…"), this, &DiagnosticsDialog::saveReport);
    connect(reportMenu, &QMenu::aboutToShow, this, &DiagnosticsDialog::updateMenuActions);
    m_reportButton->setMenu(reportMenu);
    m_reportButton->setToolTip(QStringLiteral("Отчёт включает хосты, скрытые фильтром"));
    bar->addWidget(m_reportButton);

    m_progress = new QProgressBar();
    m_progress->setMinimumWidth(120);
    m_progress->setRange(0, 1);
    m_progress->setValue(0);
    m_progress->setFormat(QStringLiteral("Результатов пока нет"));
    bar->addWidget(m_progress, 1);
    layout->addLayout(bar);

    // Сплиттер: дерево | (фильтры, таблица, вкладки)
    m_splitter = new QSplitter(Qt::Horizontal);
    m_splitter->setChildrenCollapsible(true);
    layout->addWidget(m_splitter, 1);

    m_tree = new DeviceTreeView();
    m_tree->setReadOnly(true);
    m_tree->setHeaderHidden(false);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tree->setMinimumWidth(100);
    m_treePanel = new QWidget();
    auto *treeLayout = new QVBoxLayout(m_treePanel);
    treeLayout->setContentsMargins(0, 0, 0, 0);
    treeLayout->setSpacing(4);
    auto *searchRow = new QHBoxLayout();
    searchRow->setSpacing(4);
    m_treeSearch = new QLineEdit();
    m_treeSearch->setPlaceholderText(QStringLiteral("Поиск хостов"));
    m_treeSearch->setToolTip(QStringLiteral("Поиск только скрывает хосты; галочки задают состав проверки"));
    connect(m_treeSearch, &QLineEdit::textChanged, m_tree, &DeviceTreeView::applyFilter);
    searchRow->addWidget(m_treeSearch, 1);
    treeLayout->addLayout(searchRow);
    treeLayout->addWidget(m_tree);
    m_splitter->addWidget(m_treePanel);

    auto *right = new QWidget();
    auto *rightLayout = new QVBoxLayout(right);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(4);

    // Фильтры со счётчиками заменяют и сводку, и выбор фильтра.
    auto *filterRow = new QHBoxLayout();
    filterRow->setSpacing(2);
    m_filterGroup = new QButtonGroup(this);
    m_filterGroup->setExclusive(true);
    for (int index = 0; index < filters().size(); ++index) {
        auto *button = new QToolButton();
        button->setText(filters()[index].first);
        button->setCheckable(true);
        button->setAutoRaise(true);
        button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        if (!filters()[index].second.isEmpty())
            button->setIcon(icons::icon(filters()[index].second));
        button->setToolTip(FilterTooltip);
        m_filterGroup->addButton(button, index);
        filterRow->addWidget(button);
    }
    m_filterGroup->button(0)->setChecked(true);
    connect(m_filterGroup, &QButtonGroup::idClicked, this, &DiagnosticsDialog::applyFilters);
    filterRow->addSpacing(8);
    m_search = new QLineEdit();
    m_search->setPlaceholderText(QStringLiteral("Имя или адрес в результатах"));
    m_search->setMinimumWidth(140);
    connect(m_search, &QLineEdit::textChanged, this, &DiagnosticsDialog::applyFilters);
    filterRow->addWidget(m_search, 1);
    rightLayout->addLayout(filterRow);

    // Таблица результатов
    m_table = new QTableWidget(0, 1);
    m_table->setMinimumHeight(110);
    m_table->setHorizontalHeaderLabels({QStringLiteral("Хост")});
    m_table->verticalHeader()->setVisible(false);
    m_table->setIconSize(QSize(18, 18));
    m_table->verticalHeader()->setDefaultSectionSize(std::max(26, fontMetrics().height() + 10));
    m_table->setWordWrap(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_table, &QWidget::customContextMenuRequested, this, &DiagnosticsDialog::showTableMenu);
    connect(m_table, &QTableWidget::cellDoubleClicked, this, &DiagnosticsDialog::tableDoubleClicked);
    connect(m_table, &QTableWidget::currentCellChanged, this,
            [this](int row, int column, int, int) { currentCellChanged(row, column); });
    // Заголовок создаётся один раз и переиспользуется при перестройке таблицы.
    m_header = new GroupedHeaderView(Qt::Horizontal, m_table);
    m_table->setHorizontalHeader(m_header);
    connect(m_header, &GroupedHeaderView::groupClicked, this, [this](int index) {
        if (index >= 0 && index < m_groupKeys.size())
            toggleGroup(m_groupKeys[index]);
    });
    m_table->setItemDelegate(new CenteredIconDelegate(m_table));
    m_table->setItemDelegateForColumn(0, new HostDelegate(m_table));
    connect(m_table, &QTableWidget::itemSelectionChanged, this, &DiagnosticsDialog::showDetails);

    m_details = new DiagnosticsDetailsView();
    m_details->setMinimumHeight(60);
    m_details->setOpenLinks(false);
    connect(m_details, &QTextBrowser::anchorClicked, this, [this](const QUrl &url) {
        if (url.toString() == QLatin1String("toggle:successes")) {
            m_showSuccesses = !m_showSuccesses;
            showDetails();
        }
    });
    m_details->setPlaceholderText(QStringLiteral("Выберите хост в таблице: здесь появятся результаты его проверок, "
                                                 "сначала проблемы."));
    m_log = new QPlainTextEdit();
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(1000);
    m_log->setPlaceholderText(QStringLiteral("Краткие сообщения о ходе диагностики появятся здесь."));
    m_bottomTabs = new QTabWidget();
    m_bottomTabs->setDocumentMode(true);
    m_bottomTabs->addTab(m_details, QStringLiteral("Подробности"));
    m_bottomTabs->addTab(m_log, QStringLiteral("Журнал"));
    connect(m_bottomTabs, &QTabWidget::currentChanged, this, [this](int index) {
        if (index == 1)
            m_bottomTabs->setTabIcon(1, QIcon());
    });

    m_detailsSplitter = new QSplitter(Qt::Vertical);
    m_detailsSplitter->addWidget(m_table);
    m_detailsSplitter->addWidget(m_bottomTabs);
    m_detailsSplitter->setSizes({450, 180});
    rightLayout->addWidget(m_detailsSplitter, 1);

    m_splitter->addWidget(right);
    m_splitter->setStretchFactor(0, 2);
    m_splitter->setStretchFactor(1, 5);
    m_splitter->setSizes({200, 800});

    rebuildTable();
}

// --- Вид окна ----------------------------------------------------------------------------

void DiagnosticsDialog::restoreState()
{
    const QByteArray geometry = m_settings->value(QStringLiteral("geometry")).toByteArray();
    if (!geometry.isEmpty())
        restoreGeometry(geometry);
    const QByteArray treeState = m_settings->value(QStringLiteral("tree")).toByteArray();
    if (!treeState.isEmpty())
        m_splitter->restoreState(treeState);
    const QByteArray detailsState = m_settings->value(QStringLiteral("details")).toByteArray();
    if (!detailsState.isEmpty())
        m_detailsSplitter->restoreState(detailsState);
    // Выбор компонентов, развёрнутые группы, фильтр; неверные значения - по умолчанию.
    QSet<QString> chosen;
    for (const QString &component : splitSetting(m_settings->value(QStringLiteral("components")))) {
        if (componentOrder().contains(component))
            chosen.insert(component);
    }
    for (auto it = m_compChecks.begin(); it != m_compChecks.end(); ++it) {
        QSignalBlocker blocker(it.value());
        it.value()->setChecked(chosen.isEmpty() || chosen.contains(it.key()));
    }
    m_expanded.clear();
    for (const QString &component : splitSetting(m_settings->value(QStringLiteral("expanded")))) {
        if (componentOrder().contains(component))
            m_expanded.insert(component);
    }
    bool ok = false;
    int index = m_settings->value(QStringLiteral("filter")).toString().toInt(&ok);
    if (!ok || index < 0 || index >= filters().size())
        index = 0;
    m_filterGroup->button(index)->setChecked(true);
    m_results.clear();
    rebuildTable();
    updateRunButton();
    // Окно целиком на экране.
    if (QScreen *screen = this->screen()) {
        const QRect available = screen->availableGeometry();
        resize(std::min(width(), available.width()), std::min(height(), available.height()));
        QRect frame = frameGeometry();
        frame.moveLeft(std::max(available.left(), std::min(frame.left(), available.right() - frame.width() + 1)));
        frame.moveTop(std::max(available.top(), std::min(frame.top(), available.bottom() - frame.height() + 1)));
        move(frame.topLeft());
    }
}

void DiagnosticsDialog::saveState()
{
    m_settings->setValue(QStringLiteral("geometry"), saveGeometry());
    m_settings->setValue(QStringLiteral("tree"), m_splitter->saveState());
    m_settings->setValue(QStringLiteral("details"), m_detailsSplitter->saveState());
    m_settings->setValue(QStringLiteral("components"), selectedComponents().join(QLatin1Char(',')));
    QStringList expanded;
    for (const QString &component : componentOrder()) {
        if (m_expanded.contains(component))
            expanded.append(component);
    }
    m_settings->setValue(QStringLiteral("expanded"), expanded.join(QLatin1Char(',')));
    m_settings->setValue(QStringLiteral("filter"), QString::number(std::max(0, m_filterGroup->checkedId())));
}

// --- Компоненты и таблица -----------------------------------------------------------------

QStringList DiagnosticsDialog::selectedComponents() const
{
    QStringList components;
    for (const QString &component : componentOrder()) {
        if (m_compChecks.value(component)->isChecked())
            components.append(component);
    }
    return components;
}

void DiagnosticsDialog::componentsChanged()
{
    if (m_running)
        return;
    m_results.clear();
    rebuildTable();
    updateRunButton();
}

void DiagnosticsDialog::rebuildTable()
{
    const QStringList components = selectedComponents();
    m_table->setRowCount(0);
    m_checkCol.clear();
    m_colCheck.clear();
    m_groupCol.clear();
    m_colGroup.clear();
    int column = 1;
    QStringList headers{QStringLiteral("Хост")};
    QList<GroupedHeaderView::Group> groups;
    for (const QString &component : components) {
        m_groupCol.insert(component, column);
        m_colGroup.insert(column, component);
        headers.append(GroupHeader);
        GroupedHeaderView::Group group;
        group.key = component;
        group.label = componentLabel(component);
        group.columns.append(column);
        ++column;
        for (const auto &[key, label] : componentCols(component)) {
            m_checkCol.insert(key, column);
            m_colCheck.insert(column, key);
            headers.append(compactHeader(key));
            group.columns.append(column);
            ++column;
        }
        groups.append(group);
    }
    m_groupKeys = components;
    m_table->setColumnCount(column);
    m_table->setHorizontalHeaderLabels(headers);
    // Ширины зависят от шрифта и коротких значений, ручной ресайз доступен.
    const QFontMetrics metrics(m_header->font());
    const int padding = metrics.horizontalAdvance(QStringLiteral("  ")) + 4;
    const int icon = m_table->iconSize().width();
    const QHash<QString, QString> samples = {{QStringLiteral("ssh.ping"), QStringLiteral("9999 мс")},
                                             {QStringLiteral("ssh.sudo"), QStringLiteral("NOPASSWD")},
                                             {QStringLiteral("vnc.backend"), QStringLiteral("x11vnc + krfb")}};
    m_header->setMinimumSectionSize(icon + 8);
    for (int c = 0; c < column; ++c)
        m_header->setSectionResizeMode(c, QHeaderView::Interactive);
    for (auto it = m_colCheck.cbegin(); it != m_colCheck.cend(); ++it) {
        const int width = std::max({metrics.horizontalAdvance(headers[it.key()]),
                                    metrics.horizontalAdvance(samples.value(it.value())), icon});
        m_table->setColumnWidth(it.key(), width + padding);
    }
    for (auto it = m_groupCol.cbegin(); it != m_groupCol.cend(); ++it) {
        int longest = 0;
        for (const auto &[key, label] : componentCols(it.key()))
            longest = std::max(longest, metrics.horizontalAdvance(label + QStringLiteral(" +9")));
        const QString valueKey = groupValueKey(it.key());
        if (!valueKey.isEmpty())
            longest = std::max(longest, metrics.horizontalAdvance(samples.value(valueKey)));
        const int width = std::max({metrics.horizontalAdvance(GroupHeader) + padding, icon + 4 + longest + padding,
                                    m_header->groupMinimumWidth(componentLabel(it.key()), true)});
        m_table->setColumnWidth(it.value(), width);
    }
    m_table->setColumnWidth(0, metrics.horizontalAdvance(QStringLiteral("Имя компьютера  000.000.000.000")) + icon + padding);
    // Имя хоста занимает свободное место, проверки сохраняют компактную ширину.
    m_header->setSectionResizeMode(0, QHeaderView::Stretch);
    for (const QString &component : components) {
        m_table->horizontalHeaderItem(m_groupCol.value(component))
            ->setToolTip(QStringLiteral("%1: худшее состояние проверок группы.\n"
                                        "Щелчок по заголовку группы показывает проверки по отдельности.")
                             .arg(componentLabel(component)));
        for (const auto &[key, label] : componentCols(component))
            m_table->horizontalHeaderItem(m_checkCol.value(key))
                ->setToolTip(QStringLiteral("%1 / %2").arg(componentLabel(component), label));
    }

    m_hostRow.clear();
    m_rowHost.clear();
    m_rowHostName.clear();
    m_hostLogs.clear();
    for (int row = 0; row < m_deviceOrder.size(); ++row) {
        const QJsonObject device = m_devices.value(m_deviceOrder[row]);
        const QString name = str(device, "name");
        const QString host = str(device, "host");
        m_table->insertRow(row);
        auto *hostItem = new QTableWidgetItem(name.isEmpty() ? host : name);
        hostItem->setData(HostAddressRole, !name.isEmpty() && name != host ? host : QString());
        m_table->setItem(row, 0, hostItem);
        QString iid = hostIid(device);
        if (iid.isEmpty())
            iid = QStringLiteral("row%1").arg(row);
        m_hostRow.insert(iid, row);
        m_rowHost.insert(row, iid);
        m_rowHostName.insert(iid, host.isEmpty() ? QStringLiteral("?") : host);
        QList<int> cells = m_colCheck.keys();
        cells.append(m_colGroup.keys());
        for (int c : std::as_const(cells)) {
            auto *item = new QTableWidgetItem();
            item->setData(Qt::UserRole, IconPending);
            item->setToolTip(QStringLiteral("Ожидание"));
            item->setTextAlignment(Qt::AlignCenter);
            m_table->setItem(row, c, item);
        }
        m_hostLogs.insert(iid, {});
        for (const DiagnosticsResult &result : m_results.value(iid))
            applyResult(result);
        updateGroupCells(iid);
    }
    m_header->setGroupedHeaders(groups);
    applyGroupVisibility();
    refreshSummary();
}

void DiagnosticsDialog::applyGroupVisibility()
{
    // Свёрнутая группа показывает «Итог», развёрнутая - отдельные проверки.
    QList<GroupedHeaderView::Group> groups = m_header->groups();
    for (GroupedHeaderView::Group &group : groups) {
        const bool expanded = m_expanded.contains(group.key);
        m_table->setColumnHidden(m_groupCol.value(group.key), expanded);
        for (const auto &[key, label] : componentCols(group.key))
            m_table->setColumnHidden(m_checkCol.value(key), !expanded);
        group.collapsed = expanded ? 0 : 1;
        group.tooltip = expanded ? QStringLiteral("%1: щелчок сворачивает проверки в колонку «Итог»").arg(group.label)
                                 : QStringLiteral("%1: щелчок показывает проверки по отдельности").arg(group.label);
    }
    m_header->setGroupedHeaders(groups);
}

void DiagnosticsDialog::toggleGroup(const QString &component, int expand)
{
    if (!m_groupCol.contains(component))
        return;
    const bool open = expand < 0 ? !m_expanded.contains(component) : expand > 0;
    if (open)
        m_expanded.insert(component);
    else
        m_expanded.remove(component);
    applyGroupVisibility();
}

QString DiagnosticsDialog::componentOfColumn(int column) const
{
    if (m_colGroup.contains(column))
        return m_colGroup.value(column);
    const QString key = m_colCheck.value(column);
    return key.isEmpty() ? QString() : key.section(QLatin1Char('.'), 0, 0);
}

void DiagnosticsDialog::groupSummary(const QString &iid, const QString &component, QString *icon, QString *text,
                                     QString *tooltip) const
{
    const QHash<QString, DiagnosticsResult> results = m_results.value(iid);
    QStringList states;
    int known = 0;
    for (const auto &[key, label] : componentCols(component)) {
        if (results.contains(key)) {
            states.append(results.value(key).state);
            ++known;
        }
    }
    const bool waiting = known < componentCols(component).size() || states.contains(QStringLiteral("pending"));
    if (states.contains(QStringLiteral("error")))
        *icon = IconErr;
    else if (states.contains(QStringLiteral("warning")))
        *icon = IconWarn;
    else if (states.contains(QStringLiteral("running")) || (m_activeIids.contains(iid) && !states.isEmpty() && waiting))
        *icon = IconExecuting;
    else if (states.contains(QStringLiteral("cancelled")))
        *icon = IconAbort;
    else if (states.contains(QStringLiteral("unavailable")) || states.contains(QStringLiteral("skipped")))
        *icon = IconSkip;
    else if (waiting)
        *icon = IconPending;
    else
        *icon = IconOk;
    text->clear();
    QList<DiagnosticsResult> problems;
    for (const auto &[key, label] : componentCols(component)) {
        if (results.contains(key) && problemPriority(results.value(key).state) >= 0)
            problems.append(results.value(key));
    }
    std::stable_sort(problems.begin(), problems.end(), [](const DiagnosticsResult &a, const DiagnosticsResult &b) {
        return problemPriority(a.state) < problemPriority(b.state);
    });
    if (*icon == IconAbort) {
        *text = QStringLiteral("отменено");
    } else if (!problems.isEmpty() && *icon != IconExecuting) {
        // Свёрнутая группа называет худшую проверку и число остальных проблем.
        *text = shortLabel(problems.first().key)
                + (problems.size() > 1 ? QStringLiteral(" +%1").arg(problems.size() - 1) : QString());
    } else if (*icon == IconOk && !groupValueKey(component).isEmpty()) {
        *text = results.value(groupValueKey(component)).text;
    }
    QStringList lines{QStringLiteral("%1: %2").arg(componentLabel(component), groupStateText(*icon))};
    for (const auto &[key, label] : componentCols(component)) {
        if (results.contains(key)) {
            const DiagnosticsResult &result = results[key];
            lines.append(QStringLiteral("%1: %2 · %3").arg(label, result.stateText, result.text));
        } else {
            lines.append(QStringLiteral("%1: ожидание").arg(label));
        }
    }
    *tooltip = lines.join(QLatin1Char('\n'));
}

void DiagnosticsDialog::updateGroupCells(const QString &iid, const QStringList &components)
{
    const int row = m_hostRow.value(iid, -1);
    if (row < 0)
        return;
    const QStringList list = components.isEmpty() ? m_groupCol.keys() : components;
    for (const QString &component : list) {
        const int column = m_groupCol.value(component, -1);
        QTableWidgetItem *item = column >= 0 ? m_table->item(row, column) : nullptr;
        if (!item)
            continue;
        QString icon, text, tooltip;
        groupSummary(iid, component, &icon, &text, &tooltip);
        item->setData(Qt::UserRole, icon);
        item->setText(text);
        item->setIcon(icon == IconPending ? QIcon() : icons::icon(icon));
        item->setToolTip(tooltip);
    }
}

void DiagnosticsDialog::setCheckIcon(QTableWidgetItem *item)
{
    // Текстовые значения и ожидание без значка: меньше шума в таблице.
    QString key = item->data(Qt::UserRole).toString();
    if (key.isEmpty())
        key = IconPending;
    item->setIcon(!item->text().isEmpty() || key == IconPending ? QIcon() : icons::icon(key));
}

// --- Запуск и результаты ------------------------------------------------------------------

void DiagnosticsDialog::run(const QList<QJsonObject> &requested, bool retry)
{
    if (m_running)
        return;
    QList<QJsonObject> devices = requested;
    if (!retry) {
        devices.clear();
        for (const CheckedHost &checked : m_tree->checkedHosts()) {
            QJsonObject host = checked.host;
            host.insert(QStringLiteral("iid"), checked.iid);
            devices.append(host);
        }
    }
    const QStringList components = selectedComponents();
    if (devices.isEmpty() || components.isEmpty())
        return;
    if (!retry) {
        m_results.clear();
        m_devices.clear();
        m_deviceOrder.clear();
    }
    QJsonArray iids;
    m_activeIids.clear();
    for (const QJsonObject &device : std::as_const(devices)) {
        const QString iid = hostIid(device);
        if (!m_devices.contains(iid))
            m_deviceOrder.append(iid);
        m_devices.insert(iid, device);
        m_results.insert(iid, {});
        m_activeIids.insert(iid);
        iids.append(str(device, "iid"));
    }
    m_runDevices = devices;
    m_progressCounts[0] = 0;
    m_progressCounts[1] = 0;
    m_progressCounts[2] = int(devices.size());
    rebuildTable();
    m_log->clear();
    m_bottomTabs->setTabIcon(1, QIcon());
    m_runId = QUuid::createUuid().toString(QUuid::Id128);
    m_resultQueue.clear();
    m_running = true;
    m_aborting = false;
    m_lastOutcome = QStringLiteral("Выполняется");
    setStatus(m_lastOutcome, 0, int(devices.size()));
    setRunning(true);
    const QString runId = m_runId;
    m_connection->request("POST", QStringLiteral("/diagnostics/runs"),
                          QJsonObject{{QStringLiteral("iids"), iids},
                                      {QStringLiteral("components"), QJsonArray::fromStringList(components)},
                                      {QStringLiteral("run_id"), runId}},
                          {}, this, [this, runId](const ApiResult &result) {
                              if (result.ok || runId != m_runId || !m_running)
                                  return;
                              m_log->appendPlainText(QStringLiteral("Ошибка запуска: %1").arg(result.message));
                              m_running = false;
                              m_activeIids.clear();
                              m_lastOutcome = QStringLiteral("Ошибка запуска");
                              setStatus(m_lastOutcome);
                              setRunning(false);
                          });
}

void DiagnosticsDialog::setStatus(const QString &text, int value, int maximum)
{
    m_statusText = text;
    if (maximum >= 0)
        m_progress->setRange(0, std::max(1, maximum));
    if (value >= 0)
        m_progress->setValue(std::min(value, m_progress->maximum()));
    // «%» в формате QProgressBar - подстановка, экранируется.
    m_progress->setFormat(QString(text).replace(QLatin1Char('%'), QStringLiteral("%%")));
    m_progress->setToolTip(text);
}

void DiagnosticsDialog::setRunning(bool running)
{
    m_treePanel->setEnabled(!running);
    for (QCheckBox *check : std::as_const(m_compChecks))
        check->setEnabled(!running);
    m_runButton->setVisible(!running);
    m_abortButton->setVisible(running);
    m_abortButton->setEnabled(running);
    m_abortButton->setText(QStringLiteral("Прервать"));
    updateRunButton();
}

void DiagnosticsDialog::updateRunButton()
{
    const int count = int(m_tree->checkedHosts().size());
    m_runButton->setText(QStringLiteral("Проверить %1 %2")
                             .arg(count)
                             .arg(plural(count, QStringLiteral("хост"), QStringLiteral("хоста"), QStringLiteral("хостов"))));
    m_runButton->setEnabled(!m_running && count > 0 && !selectedComponents().isEmpty());
    m_retryButton->setEnabled(!m_running && !m_devices.isEmpty());
    m_reportButton->setEnabled(!m_devices.isEmpty());
}

void DiagnosticsDialog::updateMenuActions()
{
    // Состояние пунктов считается при открытии меню, а не на каждом результате.
    const bool selected = !selectedIid().isEmpty();
    bool problems = false;
    for (const QString &iid : std::as_const(m_deviceOrder))
        problems = problems || hostStatus(iid) != QStringLiteral("Без проблем");
    m_retryProblemsAction->setEnabled(!m_running && problems);
    m_retryHostAction->setEnabled(!m_running && selected);
    m_copyHostAction->setEnabled(selected);
}

void DiagnosticsDialog::abortRun()
{
    if (!m_running)
        return;
    m_lastOutcome = QStringLiteral("Остановлено");
    m_aborting = true;
    m_connection->request("POST", QStringLiteral("/diagnostics/runs/%1/cancel").arg(m_runId), QJsonObject(), {},
                          m_connection, [](const ApiResult &) {});
    m_abortButton->setText(QStringLiteral("Остановка…"));
    m_abortButton->setEnabled(false);
    m_log->appendPlainText(QStringLiteral("Отмена очереди и активных сетевых операций…"));
}

void DiagnosticsDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_runId.isEmpty() || str(data, "client_id") != m_connection->clientId() || str(data, "run_id") != m_runId)
        return;
    if (type == QLatin1String("diagnostics.results")) {
        for (const QJsonValue &value : data.value(QStringLiteral("results")).toArray()) {
            const QJsonObject item = value.toObject();
            m_resultQueue.push_back({str(item, "iid"), str(item, "key"), str(item, "state"), str(item, "state_text"),
                                     str(item, "icon"), str(item, "text"), str(item, "detail"),
                                     item.value(QStringLiteral("duration")).toDouble(),
                                     item.value(QStringLiteral("timestamp")).toDouble()});
        }
    } else if (type == QLatin1String("diagnostics.progress")) {
        onProgress(data.value(QStringLiteral("completed")).toInt(), data.value(QStringLiteral("active")).toInt(),
                   data.value(QStringLiteral("waiting")).toInt());
    } else if (type == QLatin1String("diagnostics.message")) {
        const QString component = str(data, "component");
        m_log->appendPlainText(QStringLiteral("[%1] %2: %3")
                                   .arg(str(data, "host"),
                                        componentOrder().contains(component) ? componentLabel(component) : component,
                                        str(data, "message")));
    } else if (type == QLatin1String("diagnostics.error")) {
        m_log->appendPlainText(QStringLiteral("❌ ") + str(data, "message"));
        if (m_bottomTabs->currentIndex() != 1)
            m_bottomTabs->setTabIcon(1, icons::icon(IconWarn));
    } else if (type == QLatin1String("diagnostics.finished")) {
        onFinished();
    }
}

void DiagnosticsDialog::flushResults()
{
    bool changed = false;
    for (int i = 0; i < 64 && !m_resultQueue.empty(); ++i) {
        const DiagnosticsResult result = m_resultQueue.front();
        m_resultQueue.pop_front();
        changed = true;
        m_results[result.iid].insert(result.key, result);
        applyResult(result);
    }
    if (changed) {
        refreshSummary();
        applyFilters();
        showDetails();
    }
}

void DiagnosticsDialog::onProgress(int completed, int active, int waiting)
{
    m_progressCounts[0] = completed;
    m_progressCounts[1] = active;
    m_progressCounts[2] = waiting;
    const int total = int(m_runDevices.size());
    setStatus(QStringLiteral("%1 · завершено %2 из %3 · выполняется %4 · ожидает %5")
                  .arg(m_lastOutcome)
                  .arg(completed)
                  .arg(total)
                  .arg(active)
                  .arg(waiting),
              completed, total);
}

void DiagnosticsDialog::applyResult(const DiagnosticsResult &result)
{
    const int row = m_hostRow.value(result.iid, -1);
    const int column = m_checkCol.value(result.key, -1);
    if (row < 0 || column < 0)
        return;
    QTableWidgetItem *item = m_table->item(row, column);
    if (!item) {
        item = new QTableWidgetItem();
        m_table->setItem(row, column, item);
    }
    item->setData(Qt::UserRole, result.icon);
    const bool transient = result.state == QLatin1String("pending") || result.state == QLatin1String("running");
    const bool showText = textChecks().contains(result.key) && !transient && result.icon != IconPending
                          && result.icon != IconExecuting && (result.key != QLatin1String("ssh.ping") || result.icon != IconErr);
    item->setText(showText ? result.text : QString());
    setCheckIcon(item);
    item->setToolTip(result.detail.isEmpty() ? result.text : result.text + QStringLiteral("\n\n") + result.detail);
    item->setTextAlignment(Qt::AlignCenter);
    const QString logEntry = result.detail.isEmpty() ? result.text : result.detail;
    if (!logEntry.isEmpty())
        m_hostLogs[result.iid].insert(result.key, logEntry);
    updateGroupCells(result.iid, {result.key.section(QLatin1Char('.'), 0, 0)});
}

void DiagnosticsDialog::onFinished()
{
    // Окно разблокируется после того, как ядро завершило все задачи запуска.
    while (!m_resultQueue.empty())
        flushResults();
    if (m_lastOutcome != QStringLiteral("Остановлено")) {
        bool incomplete = false;
        for (const QJsonObject &device : std::as_const(m_runDevices))
            incomplete = incomplete || hostStatus(hostIid(device)) == QStringLiteral("Неполные");
        m_lastOutcome = incomplete ? QStringLiteral("Завершено с ошибками запуска") : QStringLiteral("Завершено");
    }
    m_running = false;
    m_activeIids.clear();
    setRunning(false);
    int checked = 0;
    for (const QJsonObject &device : std::as_const(m_runDevices)) {
        const QHash<QString, DiagnosticsResult> results = m_results.value(hostIid(device));
        const bool complete = !results.isEmpty() && std::all_of(results.begin(), results.end(), [](const DiagnosticsResult &r) {
            return r.state != QLatin1String("cancelled") && r.state != QLatin1String("pending")
                   && r.state != QLatin1String("running");
        });
        checked += complete ? 1 : 0;
    }
    const int total = int(m_runDevices.size());
    setStatus(QStringLiteral("%1 · проверено %2 из %3").arg(m_lastOutcome).arg(checked).arg(total),
              m_lastOutcome == QStringLiteral("Остановлено") ? m_progressCounts[0] : total);
    m_log->appendPlainText(m_statusText);
    for (auto it = m_hostRow.cbegin(); it != m_hostRow.cend(); ++it)
        updateGroupCells(it.key());
    refreshSummary();
    showDetails();
}

QString DiagnosticsDialog::hostStatus(const QString &iid) const
{
    const QHash<QString, DiagnosticsResult> results = m_results.value(iid);
    QStringList states;
    for (const DiagnosticsResult &result : results)
        states.append(result.state);
    if (states.contains(QStringLiteral("error")))
        return QStringLiteral("Ошибки");
    if (states.contains(QStringLiteral("warning")))
        return QStringLiteral("Предупреждения");
    int expected = 0;
    for (const QString &component : selectedComponents())
        expected += int(componentCols(component).size());
    if (states.size() < expected
        || std::any_of(states.begin(), states.end(), [](const QString &s) { return s != QLatin1String("success"); }))
        return QStringLiteral("Неполные");
    return QStringLiteral("Без проблем");
}

void DiagnosticsDialog::refreshSummary()
{
    QHash<QString, int> counts{{QStringLiteral("Без проблем"), 0}, {QStringLiteral("Предупреждения"), 0},
                               {QStringLiteral("Ошибки"), 0}, {QStringLiteral("Неполные"), 0}};
    for (auto it = m_hostRow.cbegin(); it != m_hostRow.cend(); ++it) {
        const QString status = hostStatus(it.key());
        ++counts[status];
        QTableWidgetItem *item = m_table->item(it.value(), 0);
        QStringList states;
        for (const DiagnosticsResult &result : m_results.value(it.key()))
            states.append(result.state);
        QString icon = status == QStringLiteral("Без проблем")      ? IconOk
                       : status == QStringLiteral("Предупреждения") ? IconWarn
                       : status == QStringLiteral("Ошибки")         ? IconErr
                                                                   : QString();
        if (icon.isEmpty()) {
            const bool allPending = std::all_of(states.begin(), states.end(), [](const QString &s) { return s == QLatin1String("pending"); });
            icon = states.contains(QStringLiteral("running")) ? IconExecuting
                   : states.isEmpty() || allPending           ? IconPending
                                                              : IconSkip;
        }
        item->setIcon(icons::icon(icon));
        item->setToolTip(QStringLiteral("%1\n%2\nИтог: %3").arg(deviceName(it.key()), m_rowHostName.value(it.key()), status));
    }
    const int total = int(m_hostRow.size());
    const QList<int> values = {total, total - counts.value(QStringLiteral("Без проблем")), counts.value(QStringLiteral("Ошибки")),
                               counts.value(QStringLiteral("Предупреждения")), counts.value(QStringLiteral("Неполные")),
                               counts.value(QStringLiteral("Без проблем"))};
    for (int index = 0; index < filters().size(); ++index)
        m_filterGroup->button(index)->setText(QStringLiteral("%1 %2").arg(filters()[index].first).arg(values[index]));
}

void DiagnosticsDialog::applyFilters()
{
    const QString query = m_search->text().trimmed().toCaseFolded();
    const int choice = m_filterGroup->checkedId();
    for (auto it = m_hostRow.cbegin(); it != m_hostRow.cend(); ++it) {
        const QJsonObject device = m_devices.value(it.key());
        const QString status = hostStatus(it.key());
        const bool matches = choice <= 0 || (choice == 1 && status != QStringLiteral("Без проблем"))
                             || status == filterStatus(choice);
        const QString haystack = (str(device, "name") + QLatin1Char(' ') + str(device, "host")).toCaseFolded();
        m_table->setRowHidden(it.value(), !matches || !haystack.contains(query));
    }
}

QString DiagnosticsDialog::selectedIid() const
{
    return m_rowHost.value(m_table->currentRow());
}

QString DiagnosticsDialog::deviceName(const QString &iid) const
{
    if (!m_devices.contains(iid))
        return iid;
    const QJsonObject device = m_devices.value(iid);
    return str(device, "name").isEmpty() ? str(device, "host") : str(device, "name");
}

QString DiagnosticsDialog::deviceHost(const QString &iid) const
{
    return str(m_devices.value(iid), "host");
}

QString DiagnosticsDialog::report(const QStringList &iids) const
{
    QStringList lines = {QStringLiteral("Диагностика SSH / Veyon / VNC"),
                         QStringLiteral("Экспорт: ") + QDateTime::currentDateTime().toString(QStringLiteral("dd.MM.yyyy HH:mm:ss")),
                         QStringLiteral("Область: ") + (iids.isEmpty() ? QStringLiteral("все результаты, включая скрытые фильтром")
                                                                       : QStringLiteral("выбранный хост")),
                         m_statusText};
    for (const QString &iid : iids.isEmpty() ? m_deviceOrder : iids) {
        lines.append(QString());
        lines.append(QStringLiteral("%1 (%2) - %3").arg(deviceName(iid), deviceHost(iid), hostStatus(iid)));
        for (const QString &component : selectedComponents()) {
            lines.append(QStringLiteral("[%1]").arg(componentLabel(component)));
            for (const auto &[key, label] : componentCols(component)) {
                const auto results = m_results.value(iid);
                if (results.contains(key)) {
                    const DiagnosticsResult &result = results[key];
                    lines.append(QStringLiteral("%1: %2 · %3 · %4 с · %5\n%6")
                                     .arg(label, result.stateText, result.text, QString::number(result.duration, 'f', 2),
                                          formatTime(result.timestamp), result.detail));
                    const QString hint = nextStepHint(key, result.state);
                    if (!hint.isEmpty())
                        lines.append(QStringLiteral("Далее: ") + hint);
                } else {
                    lines.append(QStringLiteral("%1: ожидание").arg(label));
                }
            }
        }
    }
    return lines.join(QLatin1Char('\n'));
}

// --- Подробности --------------------------------------------------------------------------

QString DiagnosticsDialog::iconUrl(const QString &key) const
{
    // Тема в адресе: документ кэширует картинки по URL.
    const QString theme = icons::theme().isEmpty() ? QStringLiteral("default") : icons::theme();
    return QStringLiteral("icon:%1/%2").arg(theme.toHtmlEscaped(), key.toHtmlEscaped());
}

QString DiagnosticsDialog::resultHtml(const DiagnosticsResult &result) const
{
    QString html = QStringLiteral("<a name=\"%1\"></a><p style=\"margin-top:8px; margin-bottom:0\">"
                                  "<img src=\"%2\" width=\"%3\" height=\"%3\"> <b>%4</b> - %5 · %6 · %7 с</p>")
                       .arg(result.key.toHtmlEscaped(), iconUrl(result.icon))
                       .arg(DetailIcon)
                       .arg(checkLabel(result.key).toHtmlEscaped(), result.stateText.toHtmlEscaped(),
                            result.text.toHtmlEscaped(), QString::number(result.duration, 'f', 2));
    const QString indent = QStringLiteral("<p style=\"margin-left:22px; margin-top:2px; margin-bottom:0;");
    if (!result.detail.isEmpty() && result.detail != result.text)
        html += indent + QStringLiteral(" white-space:pre-wrap\">") + result.detail.toHtmlEscaped() + QStringLiteral("</p>");
    const QString hint = nextStepHint(result.key, result.state);
    if (!hint.isEmpty())
        html += indent + QStringLiteral("\"><i>Далее:</i> ") + hint.toHtmlEscaped() + QStringLiteral("</p>");
    return html;
}

QString DiagnosticsDialog::detailsDocument(const QString &iid) const
{
    // Сначала проблемы, затем ожидающие проверки, успешные свёрнуты в одну строку.
    const QJsonObject device = m_devices.value(iid);
    const QHash<QString, DiagnosticsResult> results = m_results.value(iid);
    const QString name = deviceName(iid);
    const QString host = str(device, "host");
    const QString address = name != host ? QStringLiteral(" <span style=\"color:gray\">%1</span>").arg(host.toHtmlEscaped())
                                         : QString();
    QString html = QStringLiteral("<p><b>%1</b>%2 - %3</p>").arg(name.toHtmlEscaped(), address, hostStatus(iid).toHtmlEscaped());
    QList<DiagnosticsResult> problems;
    QList<DiagnosticsResult> successes;
    QStringList waiting;
    for (const QString &component : selectedComponents()) {
        for (const auto &[key, label] : componentCols(component)) {
            if (!results.contains(key) || results[key].state == QLatin1String("pending")
                || results[key].state == QLatin1String("running"))
                waiting.append(checkLabel(key));
            else if (results[key].state == QLatin1String("success"))
                successes.append(results[key]);
            else
                problems.append(results[key]);
        }
    }
    std::stable_sort(problems.begin(), problems.end(), [](const DiagnosticsResult &a, const DiagnosticsResult &b) {
        const int pa = problemPriority(a.state) < 0 ? 9 : problemPriority(a.state);
        const int pb = problemPriority(b.state) < 0 ? 9 : problemPriority(b.state);
        return pa < pb;
    });
    for (const DiagnosticsResult &result : std::as_const(problems))
        html += resultHtml(result);
    if (!waiting.isEmpty())
        html += QStringLiteral("<p style=\"margin-top:8px; color:gray\">Ожидают результата: %1</p>")
                    .arg(waiting.join(QStringLiteral(", ")).toHtmlEscaped());
    if (!successes.isEmpty()) {
        const int count = int(successes.size());
        html += QStringLiteral("<p style=\"margin-top:8px; margin-bottom:0\"><img src=\"%1\" width=\"%2\" height=\"%2\"> "
                               "Успешно: %3 %4 - <a href=\"toggle:successes\">%5</a></p>")
                    .arg(iconUrl(IconOk))
                    .arg(DetailIcon)
                    .arg(count)
                    .arg(plural(count, QStringLiteral("проверка"), QStringLiteral("проверки"), QStringLiteral("проверок")),
                         m_showSuccesses ? QStringLiteral("свернуть") : QStringLiteral("показать"));
        if (m_showSuccesses) {
            for (const DiagnosticsResult &result : std::as_const(successes))
                html += resultHtml(result);
        }
    }
    return html;
}

void DiagnosticsDialog::showDetails()
{
    const QString iid = selectedIid();
    const QString text = m_devices.contains(iid) ? detailsDocument(iid) : QString();
    if (text == m_detailsHtml)
        return;
    m_detailsHtml = text;
    QScrollBar *bar = m_details->verticalScrollBar();
    const int position = bar->value();
    m_details->setHtml(text);
    if (iid == m_detailsIid)
        bar->setValue(position);
    m_detailsIid = iid;
}

void DiagnosticsDialog::currentCellChanged(int row, int column)
{
    // Щелчок по ячейке проверки прокручивает подробности к её записи.
    const QString iid = m_rowHost.value(row);
    const QString component = componentOfColumn(column);
    if (iid.isEmpty() || component.isEmpty())
        return;
    const QHash<QString, DiagnosticsResult> results = m_results.value(iid);
    QString key = m_colCheck.value(column);
    if (key.isEmpty()) {
        // Колонка «Итог»: к первой проблеме группы.
        for (const auto &[check, label] : componentCols(component)) {
            if (results.contains(check)) {
                const QString state = results[check].state;
                if (state != QLatin1String("success") && state != QLatin1String("pending") && state != QLatin1String("running")) {
                    key = check;
                    break;
                }
            }
        }
    }
    if (key.isEmpty() || !results.contains(key))
        return;
    if (results[key].state == QLatin1String("success") && !m_showSuccesses)
        m_showSuccesses = true;
    showDetails();
    m_bottomTabs->setCurrentIndex(0);
    m_details->scrollToAnchor(key);
}

// --- Действия с хостом --------------------------------------------------------------------

void DiagnosticsDialog::showTableMenu(const QPoint &pos)
{
    const QModelIndex index = m_table->indexAt(pos);
    if (!index.isValid())
        return;
    m_table->setCurrentCell(index.row(), index.column());
    QMenu menu(this);
    QAction *retry = menu.addAction(QStringLiteral("Проверить этот хост"), this, &DiagnosticsDialog::retrySelected);
    retry->setEnabled(!m_running);
    const int row = index.row();
    menu.addAction(QStringLiteral("Открыть отчёт в окне"), this, [this, row] { openHostReport(row); });
    menu.addAction(QStringLiteral("Копировать отчёт хоста"), this, &DiagnosticsDialog::copyHost);
    const QString component = componentOfColumn(index.column());
    if (!component.isEmpty()) {
        menu.addSeparator();
        const QString label = componentLabel(component);
        menu.addAction(m_expanded.contains(component) ? QStringLiteral("Свернуть %1 в колонку «Итог»").arg(label)
                                                      : QStringLiteral("Показать проверки %1 по отдельности").arg(label),
                       this, [this, component] { toggleGroup(component); });
    }
    menu.exec(m_table->viewport()->mapToGlobal(pos));
}

void DiagnosticsDialog::copyHost()
{
    const QString iid = selectedIid();
    if (!iid.isEmpty())
        QApplication::clipboard()->setText(report({iid}));
}

void DiagnosticsDialog::saveReport()
{
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Сохранить все результаты (включая скрытые)"),
                                                      QStringLiteral("diagnostics.txt"), QStringLiteral("Текст (*.txt)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(report().toUtf8()) < 0)
        QMessageBox::warning(this, QStringLiteral("Отчёт"), QStringLiteral("Не удалось сохранить: %1").arg(file.errorString()));
}

void DiagnosticsDialog::retryProblems()
{
    QList<QJsonObject> devices;
    for (const QString &iid : std::as_const(m_deviceOrder)) {
        if (hostStatus(iid) != QStringLiteral("Без проблем"))
            devices.append(m_devices.value(iid));
    }
    run(devices, true);
}

void DiagnosticsDialog::retrySelected()
{
    const QString iid = selectedIid();
    if (!iid.isEmpty())
        run({m_devices.value(iid)}, true);
}

void DiagnosticsDialog::tableDoubleClicked(int row, int column)
{
    // Колонка «Итог» разворачивает группу, остальные - отчёт по хосту.
    if (m_colGroup.contains(column)) {
        toggleGroup(m_colGroup.value(column), 1);
        return;
    }
    openHostReport(row);
}

void DiagnosticsDialog::openHostReport(int row)
{
    const QString iid = m_rowHost.value(row);
    if (iid.isEmpty() || m_hostLogs.value(iid).isEmpty())
        return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Диагностика - %1").arg(m_rowHostName.value(iid, QStringLiteral("?"))));
    dialog.resize(720, 500);
    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(8, 8, 8, 8);
    auto *edit = new QPlainTextEdit();
    edit->setReadOnly(true);
    edit->setPlainText(report({iid}));
    layout->addWidget(edit);
    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    connect(close, &QPushButton::clicked, &dialog, &QDialog::accept);
    layout->addWidget(close);
    dialog.exec();
}

// --- Закрытие -----------------------------------------------------------------------------

bool DiagnosticsDialog::confirmClose()
{
    // Во время проверки закрытие спрашивает подтверждение.
    if (m_closing)
        return false;
    if (!m_running)
        return true;
    return QMessageBox::question(this, QStringLiteral("Диагностика"),
                                 QStringLiteral("Диагностика ещё выполняется. Прервать и закрыть?"),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}

void DiagnosticsDialog::shutdownRun()
{
    // Отмену доводит ядро: окно закрывается, не дожидаясь задач запуска.
    if (m_running)
        abortRun();
    m_running = false;
    m_runId.clear();
}

void DiagnosticsDialog::closeEvent(QCloseEvent *event)
{
    if (!confirmClose()) {
        event->ignore();
        return;
    }
    m_closing = true;
    shutdownRun();
    saveState();
    m_closing = false;
    event->accept();
}

void DiagnosticsDialog::reject()
{
    if (!confirmClose())
        return;
    m_closing = true;
    shutdownRun();
    saveState();
    m_closing = false;
    QDialog::reject();
}

} // namespace dno
