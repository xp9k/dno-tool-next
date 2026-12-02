#include "ui/tools/pinger.h"
#include "core/coreconnection.h"
#include "ui/tools/pingplot.h"
#include <QCheckBox>
#include <QColorDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTimer>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <cmath>

namespace dno {

namespace {

// Роли данных строки: имя хоста, текущая задержка и потери
constexpr int HostRole = Qt::UserRole + 1;
constexpr int DelayRole = Qt::UserRole + 2;
constexpr int LossRole = Qt::UserRole + 3;
constexpr size_t MaxSamples = 10000;

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

bool validHost(const QString &text)
{
    if (!QHostAddress(text).isNull())
        return true;
    static const QRegularExpression label(QStringLiteral("^[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?$"));
    if (text.size() > 253)
        return false;
    QString trimmed = text;
    while (trimmed.endsWith(QLatin1Char('.')))
        trimmed.chop(1);
    for (const QString &part : trimmed.split(QLatin1Char('.'))) {
        if (!label.match(part).hasMatch())
            return false;
    }
    return true;
}

} // namespace

PingerDialog::PingerDialog(CoreConnection *connection, QWidget *parent, const QString &target)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Ping-мониторинг"));
    resize(980, 620);
    m_clock.start();
    buildUi();
    loadHosts(target);
    openSession();
    m_plotTimer = new QTimer(this);
    m_plotTimer->setInterval(200);
    connect(m_plotTimer, &QTimer::timeout, this, &PingerDialog::refreshPlot);
    m_plotTimer->start();
}

double PingerDialog::now() const
{
    return m_clock.nsecsElapsed() / 1e9;
}

// --- Интерфейс ---------------------------------------------------------------------------

void PingerDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    auto *splitter = new QSplitter(Qt::Horizontal);

    // Слева - редактор хостов
    auto *hostsPanel = new QFrame();
    auto *hostsLayout = new QVBoxLayout(hostsPanel);
    hostsLayout->setContentsMargins(0, 0, 0, 0);
    m_hostsTree = new QTreeWidget();
    m_hostsTree->setColumnCount(3);
    m_hostsTree->setHeaderLabels({QStringLiteral("Хост"), QStringLiteral("Задержка"), QStringLiteral("Потери")});
    m_hostsTree->setRootIsDecorated(false);
    m_hostsTree->setUniformRowHeights(true);
    m_hostsTree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    connect(m_hostsTree, &QTreeWidget::itemChanged, this, &PingerDialog::itemChanged);
    m_hostsTree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_hostsTree, &QWidget::customContextMenuRequested, this, &PingerDialog::showContextMenu);
    QHeaderView *header = m_hostsTree->header();
    header->setStretchLastSection(false);
    header->setSectionResizeMode(0, QHeaderView::Stretch);
    header->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(2, QHeaderView::ResizeToContents);

    auto *addRow = new QHBoxLayout();
    m_newHostInput = new QLineEdit();
    m_newHostInput->setPlaceholderText(QStringLiteral("IP или имя хоста"));
    connect(m_newHostInput, &QLineEdit::returnPressed, this, &PingerDialog::addHost);
    m_addHostButton = new QPushButton(QStringLiteral("Добавить"));
    m_addHostButton->setAutoDefault(false);
    connect(m_addHostButton, &QPushButton::clicked, this, &PingerDialog::addHost);
    addRow->addWidget(m_newHostInput, 1);
    addRow->addWidget(m_addHostButton);
    hostsLayout->addWidget(m_hostsTree, 1);
    hostsLayout->addLayout(addRow);

    // Справа - график
    auto *plotPanel = new QFrame();
    auto *plotLayout = new QVBoxLayout(plotPanel);
    plotLayout->setContentsMargins(0, 0, 0, 0);
    m_plot = new PingPlot();
    m_plot->setYRange(0, 200);
    plotLayout->addWidget(m_plot, 1);

    // Кнопки внизу окна (под графиком и панелью хостов)
    m_pauseButton = new QPushButton(QStringLiteral("Пауза"));
    m_pauseButton->setAutoDefault(false);
    m_pauseButton->setToolTip(QStringLiteral("Заморозить опрос, сохранив данные и графики"));
    m_pauseButton->setCheckable(true);
    m_pauseButton->setChecked(false);
    m_pauseButton->setEnabled(false);
    connect(m_pauseButton, &QPushButton::toggled, this, &PingerDialog::togglePaused);
    m_toggleButton = new QPushButton(QStringLiteral("Старт"));
    m_toggleButton->setAutoDefault(false);
    m_toggleButton->setToolTip(QStringLiteral("Начать опрос отмеченных хостов / остановить все"));
    m_toggleButton->setCheckable(true);
    m_toggleButton->setChecked(false);
    connect(m_toggleButton, &QPushButton::toggled, this, &PingerDialog::toggleRunning);
    auto *bottomRow = new QHBoxLayout();
    m_statusLabel = new QLabel(QStringLiteral("Отметьте хосты и нажмите «Старт»"));
    m_statusLabel->setWordWrap(true);
    m_followCheckbox = new QCheckBox(QStringLiteral("Следить за графиком"));
    m_followCheckbox->setChecked(true);
    m_followCheckbox->setToolTip(QStringLiteral("Окно последних 5 минут; снимите отметку для просмотра истории"));
    auto *clearButton = new QPushButton(QStringLiteral("Очистить"));
    clearButton->setAutoDefault(false);
    connect(clearButton, &QPushButton::clicked, this, &PingerDialog::clearResults);
    m_plot->setToolTip(QStringLiteral("До 10 000 отсчетов на хост. Разрыв линии означает отсутствие ответа."));
    bottomRow->addWidget(m_statusLabel, 1);
    bottomRow->addWidget(m_followCheckbox);
    bottomRow->addWidget(clearButton);
    bottomRow->addWidget(m_pauseButton);
    bottomRow->addWidget(m_toggleButton);

    splitter->addWidget(hostsPanel);
    splitter->addWidget(plotPanel);
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({280, 700});
    layout->addWidget(splitter, 1);
    layout->addLayout(bottomRow);

    // Delete удаляет выбранные хосты из списка
    auto *deleteShortcut = new QShortcut(QKeySequence(Qt::Key_Delete), m_hostsTree);
    deleteShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(deleteShortcut, &QShortcut::activated, this, &PingerDialog::removeSelectedHosts);
}

// --- Сеанс ядра и события ----------------------------------------------------------------

void PingerDialog::openSession()
{
    m_connection->request("POST", QStringLiteral("/pinger/sessions"), QJsonObject(), {}, this, [this](const ApiResult &result) {
        if (!result.ok) {
            updateStatus(result.message);
            return;
        }
        m_sessionId = str(result.object(), "session_id");
        const QStringList pending = m_pendingStarts;
        m_pendingStarts.clear();
        for (const QString &host : pending) {
            const QString worker = m_workers.value(host);
            if (worker.isEmpty())
                continue;
            m_connection->request("POST", QStringLiteral("/pinger/sessions/%1/start").arg(m_sessionId),
                                  QJsonObject{{QStringLiteral("host"), host}, {QStringLiteral("worker"), worker}}, {}, this,
                                  [this, host, worker](const ApiResult &reply) {
                                      if (!reply.ok && m_workers.value(host) == worker)
                                          hostError(host, reply.message);
                                  });
        }
    });
}

void PingerDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_sessionId.isEmpty() || str(data, "client_id") != m_connection->clientId() || str(data, "session_id") != m_sessionId)
        return;
    const QString host = str(data, "host");
    // Результаты заменённого или остановленного опроса отбрасываются.
    if (m_workers.value(host) != str(data, "worker"))
        return;
    if (type == QLatin1String("pinger.result")) {
        updateHost(host, data.value(QStringLiteral("delay")).toDouble(), data.value(QStringLiteral("upper_bound")).toBool());
    } else if (type == QLatin1String("pinger.error")) {
        hostError(host, str(data, "message"));
    } else if (type == QLatin1String("pinger.finished")) {
        m_workers.remove(host);
    }
}

void PingerDialog::hostError(const QString &host, const QString &message)
{
    // Системная ошибка показывается отдельно от потери ответа.
    updateStatus(QStringLiteral("%1: %2").arg(host, message));
    if (QTreeWidgetItem *item = findHostItem(host)) {
        item->setText(1, QStringLiteral("ошибка"));
        item->setToolTip(1, message);
    }
}

// --- Список хостов -----------------------------------------------------------------------

void PingerDialog::loadHosts(const QString &target)
{
    m_connection->get(QStringLiteral("/pinger/settings"), this, [this, target](const ApiResult &result) {
        QStringList hosts;
        QSet<QString> checked;
        m_savedColors.clear();
        if (result.ok) {
            const QJsonObject settings = result.object();
            for (const QJsonValue &value : settings.value(QStringLiteral("hosts")).toArray()) {
                const QString host = value.toString().trimmed();
                if (!host.isEmpty())
                    hosts.append(host);
            }
            for (const QJsonValue &value : settings.value(QStringLiteral("checked")).toArray())
                checked.insert(value.toString().trimmed());
            const QJsonObject colors = settings.value(QStringLiteral("colors")).toObject();
            for (auto it = colors.begin(); it != colors.end(); ++it)
                m_savedColors.insert(it.key(), it.value().toString());
        }
        const QString trimmed = target.trimmed();
        if (!trimmed.isEmpty() && !hosts.contains(trimmed))
            hosts.append(trimmed);
        if (hosts.isEmpty())
            hosts.append(QStringLiteral("8.8.8.8"));
        for (const QString &host : std::as_const(hosts))
            appendHostItem(host, checked.contains(host));
        // Сохранённые цвета строк
        {
            QSignalBlocker blocker(m_hostsTree);
            for (auto it = m_savedColors.cbegin(); it != m_savedColors.cend(); ++it) {
                if (QTreeWidgetItem *item = findHostItem(it.key()))
                    item->setForeground(0, QBrush(QColor(it.value())));
            }
        }
        // Список пришёл после показа окна: текущая строка - первая, как при получении фокуса.
        if (m_hostsTree->hasFocus() && !m_hostsTree->currentIndex().isValid() && m_hostsTree->topLevelItemCount() > 0)
            m_hostsTree->selectionModel()->setCurrentIndex(m_hostsTree->model()->index(0, 0),
                                                            QItemSelectionModel::NoUpdate);
        m_loaded = true;
        emit loaded();
    });
}

void PingerDialog::appendHostItem(const QString &host, bool checked)
{
    if (findHostItem(host))
        return;
    auto *item = new QTreeWidgetItem({host, QString(), QString()});
    item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
    item->setCheckState(0, checked ? Qt::Checked : Qt::Unchecked);
    item->setData(0, HostRole, host);
    item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
    item->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    m_hostsTree->addTopLevelItem(item);
}

QTreeWidgetItem *PingerDialog::findHostItem(const QString &host) const
{
    for (int i = 0; i < m_hostsTree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_hostsTree->topLevelItem(i);
        if (item->data(0, HostRole).toString() == host)
            return item;
    }
    return nullptr;
}

QStringList PingerDialog::checkedHosts() const
{
    QStringList hosts;
    for (int i = 0; i < m_hostsTree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_hostsTree->topLevelItem(i);
        if (item->checkState(0) == Qt::Checked)
            hosts.append(item->data(0, HostRole).toString());
    }
    return hosts;
}

void PingerDialog::persistHosts()
{
    QJsonArray hosts;
    for (int i = 0; i < m_hostsTree->topLevelItemCount(); ++i)
        hosts.append(m_hostsTree->topLevelItem(i)->data(0, HostRole).toString());
    QJsonObject colors;
    for (auto it = m_savedColors.cbegin(); it != m_savedColors.cend(); ++it)
        colors.insert(it.key(), it.value());
    const QJsonObject body{{QStringLiteral("hosts"), hosts},
                           {QStringLiteral("checked"), QJsonArray::fromStringList(checkedHosts())},
                           {QStringLiteral("colors"), colors}};
    // Записи идут по одной (иначе запросы могли бы дойти до ядра не по порядку): пока запись
    // в пути, ждёт только последний список. Очередь живёт в соединении и переживает окно.
    if (m_persist->inFlight) {
        m_persist->next = body;
        return;
    }
    sendPersist(m_connection, m_persist, body);
}

void PingerDialog::sendPersist(CoreConnection *connection, const std::shared_ptr<PersistQueue> &queue,
                               const QJsonObject &body)
{
    queue->inFlight = true;
    // Ошибка сохранения не прерывает опрос.
    connection->request("PUT", QStringLiteral("/pinger/settings"), body, {}, connection,
                        [connection, queue](const ApiResult &) {
                            queue->inFlight = false;
                            if (queue->next) {
                                const QJsonObject next = *queue->next;
                                queue->next.reset();
                                sendPersist(connection, queue, next);
                            }
                        });
}

void PingerDialog::addHost()
{
    const QString text = m_newHostInput->text().trimmed();
    if (text.isEmpty())
        return;
    if (!validHost(text)) {
        updateStatus(QStringLiteral("Некорректный адрес: %1").arg(text));
        return;
    }
    if (QTreeWidgetItem *existing = findHostItem(text)) {
        existing->setCheckState(0, Qt::Checked);
        m_newHostInput->clear();
        return;
    }
    // Новый хост отмечен и, если опрос идёт, сразу опрашивается
    appendHostItem(text, true);
    m_newHostInput->clear();
    applyItemColor(findHostItem(text));
    persistHosts();
    if (m_running && !m_paused)
        startHost(text, true);
    else if (m_paused)
        updateStatus(QStringLiteral("Пауза"));
    else
        updateStatus();
}

void PingerDialog::removeSelectedHosts()
{
    const QList<QTreeWidgetItem *> items = m_hostsTree->selectedItems();
    for (QTreeWidgetItem *item : items) {
        const QString host = item->data(0, HostRole).toString();
        stopHost(host);
        delete m_hostsTree->takeTopLevelItem(m_hostsTree->indexOfTopLevelItem(item));
        m_savedColors.remove(host);
    }
    if (!items.isEmpty()) {
        persistHosts();
        updateStatus();
    }
}

void PingerDialog::showContextMenu(const QPoint &pos)
{
    QMenu menu(m_hostsTree);
    QTreeWidgetItem *item = m_hostsTree->itemAt(pos);
    QList<QTreeWidgetItem *> selected = m_hostsTree->selectedItems();
    if (item && !selected.contains(item)) {
        // Щелчок по невыделенной строке: целью становится она
        m_hostsTree->clearSelection();
        item->setSelected(true);
        selected = {item};
    }
    if (!selected.isEmpty()) {
        QAction *color = menu.addAction(QStringLiteral("Поменять цвет"));
        connect(color, &QAction::triggered, this, [this, selected] { changeColor(selected); });
    }
    menu.addSeparator();
    connect(menu.addAction(QStringLiteral("Отметить все")), &QAction::triggered, this, &PingerDialog::checkAllHosts);
    connect(menu.addAction(QStringLiteral("Снять отметки")), &QAction::triggered, this, &PingerDialog::uncheckAllHosts);
    menu.addSeparator();
    QAction *remove = menu.addAction(QStringLiteral("Удалить"));
    remove->setEnabled(!selected.isEmpty());
    connect(remove, &QAction::triggered, this, &PingerDialog::removeSelectedHosts);
    QAction *clear = menu.addAction(QStringLiteral("Очистить графики"));
    clear->setToolTip(QStringLiteral("Остановить опрос и сбросить графики"));
    connect(clear, &QAction::triggered, this, &PingerDialog::clearResults);
    menu.exec(m_hostsTree->viewport()->mapToGlobal(pos));
}

void PingerDialog::changeColor(const QList<QTreeWidgetItem *> &items)
{
    if (items.isEmpty())
        return;
    const QString firstHost = items.first()->data(0, HostRole).toString();
    QColor initial = m_savedColors.contains(firstHost) ? QColor(m_savedColors.value(firstHost)) : m_colors.value(firstHost);
    if (!initial.isValid())
        initial = QColor::fromHsv(QRandomGenerator::global()->bounded(360), 220, 255);
    const QColor color = QColorDialog::getColor(initial, this, QStringLiteral("Цвет кривой"),
                                                QColorDialog::ShowAlphaChannel);
    if (!color.isValid())
        return;
    {
        QSignalBlocker blocker(m_hostsTree);
        for (QTreeWidgetItem *item : items) {
            const QString host = item->data(0, HostRole).toString();
            m_savedColors.insert(host, color.name());
            m_colors.insert(host, color);
            // Кривая перекрашивается сразу, если хост на графике
            if (m_plot->hasCurve(host))
                m_plot->setCurve(host, color);
            for (int column = 0; column < 3; ++column)
                item->setForeground(column, QBrush(color));
        }
    }
    persistHosts();
}

void PingerDialog::checkAllHosts()
{
    for (int i = 0; i < m_hostsTree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_hostsTree->topLevelItem(i);
        if (item->checkState(0) != Qt::Checked)
            item->setCheckState(0, Qt::Checked);
    }
}

void PingerDialog::uncheckAllHosts()
{
    for (int i = 0; i < m_hostsTree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_hostsTree->topLevelItem(i);
        if (item->checkState(0) != Qt::Unchecked)
            item->setCheckState(0, Qt::Unchecked);
    }
    updateStatus();
}

void PingerDialog::clearResults()
{
    if (m_running)
        stopPing();
    m_dataTimes.clear();
    m_dataDelays.clear();
    m_lossCount.clear();
    m_yMax = 0.0;
    {
        QSignalBlocker blocker(m_hostsTree);
        for (int i = 0; i < m_hostsTree->topLevelItemCount(); ++i) {
            QTreeWidgetItem *item = m_hostsTree->topLevelItem(i);
            item->setText(1, QString());
            item->setText(2, QString());
            item->setData(1, DelayRole, QVariant());
            item->setData(2, LossRole, QVariant());
            item->setToolTip(1, QString());
        }
    }
    m_plot->clearCurves();
    m_dirtyHosts.clear();
    m_sampleCount.clear();
    m_elapsed = 0.0;
    m_plot->setXRange(0, 60);
    m_plot->setYRange(0, 200);
}

void PingerDialog::itemChanged(QTreeWidgetItem *item, int column)
{
    // Отметка строки включает или исключает хост на ходу.
    if (column != 0)
        return;
    const QString host = item->data(0, HostRole).toString();
    const bool checked = item->checkState(0) == Qt::Checked;
    persistHosts();
    if (m_running && !m_paused) {
        if (checked)
            startHost(host, true);
        else
            stopHost(host);
    } else if (m_paused) {
        // На паузе опрос остановлен: меняется только список
        updateStatus(QStringLiteral("Пауза"));
    } else {
        updateStatus();
    }
}

// --- Управление опросом ------------------------------------------------------------------

void PingerDialog::toggleRunning(bool checked)
{
    if (checked) {
        startPing();
        // Старт мог не состояться (нет отмеченных хостов): кнопка возвращается
        if (!m_running) {
            QSignalBlocker blocker(m_toggleButton);
            m_toggleButton->setChecked(false);
        }
    } else {
        stopPing();
    }
}

void PingerDialog::togglePaused(bool checked)
{
    if (checked) {
        pausePing();
        if (!m_paused) {
            QSignalBlocker blocker(m_pauseButton);
            m_pauseButton->setChecked(false);
        }
    } else {
        resumePing();
        if (m_paused) {
            QSignalBlocker blocker(m_pauseButton);
            m_pauseButton->setChecked(true);
        }
    }
}

void PingerDialog::pausePing()
{
    // Опрос замораживается: потоки остановлены, данные и кривые остаются.
    if (!m_running || m_paused)
        return;
    m_paused = true;
    m_pauseStarted = now();
    const QStringList hosts = m_workers.keys();
    for (const QString &host : hosts)
        stopHost(host, false);
    m_pauseButton->setText(QStringLiteral("Продолжить"));
    updateStatus(QStringLiteral("Пауза"));
}

void PingerDialog::resumePing()
{
    // Продолжение в ту же сессию: старт сдвигается на длительность паузы, без дыры на оси.
    if (!m_running || !m_paused)
        return;
    if (m_sessionStart >= 0 && m_pauseStarted >= 0)
        m_sessionStart += now() - m_pauseStarted;
    m_paused = false;
    m_pauseStarted = -1;
    m_pauseButton->setText(QStringLiteral("Пауза"));
    const QStringList hosts = checkedHosts();
    for (const QString &host : hosts)
        startHost(host, false);
    if (hosts.isEmpty())
        updateStatus(QStringLiteral("Отметьте хотя бы один хост"));
    else
        updateStatus();
}

QColor PingerDialog::pickColor(const QString &host)
{
    // Сохранённый цвет хоста или случайный яркий с шагом по золотому сечению.
    if (m_savedColors.contains(host))
        return QColor(m_savedColors.value(host));
    const int base = QRandomGenerator::global()->bounded(360);
    return QColor::fromHsv((base + 137 * int(m_colors.size())) % 360, 220, 255);
}

void PingerDialog::applyItemColor(QTreeWidgetItem *item)
{
    if (!item)
        return;
    QSignalBlocker blocker(m_hostsTree);
    const QColor color = m_colors.value(item->data(0, HostRole).toString());
    if (color.isValid()) {
        for (int column = 0; column < 3; ++column)
            item->setForeground(column, QBrush(color));
    }
}

void PingerDialog::resetHostData(const QString &host)
{
    m_dataTimes[host].clear();
    m_dataDelays[host].clear();
    m_lossCount[host] = 0;
    m_sampleCount[host] = 0;
}

void PingerDialog::recomputeYMax()
{
    m_yMax = 0.0;
    for (const std::deque<double> &delays : std::as_const(m_dataDelays)) {
        for (double value : delays) {
            if (std::isfinite(value))
                m_yMax = std::max(m_yMax, value);
        }
    }
}

void PingerDialog::startHost(const QString &host, bool resetData)
{
    if (m_workers.contains(host))
        return;
    QColor color = m_colors.value(host);
    if (!color.isValid()) {
        color = pickColor(host);
        m_colors.insert(host, color);
    }
    if (resetData || !m_dataTimes.contains(host)) {
        resetHostData(host);
    } else {
        m_dataTimes[host];
        m_dataDelays[host];
        if (!m_lossCount.contains(host))
            m_lossCount[host] = 0;
    }
    if (!m_plot->hasCurve(host))
        m_plot->setCurve(host, color);
    applyItemColor(findHostItem(host));
    const QString worker = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_workers.insert(host, worker);
    if (m_sessionId.isEmpty()) {
        m_pendingStarts.append(host);
    } else {
        m_connection->request("POST", QStringLiteral("/pinger/sessions/%1/start").arg(m_sessionId),
                              QJsonObject{{QStringLiteral("host"), host}, {QStringLiteral("worker"), worker}}, {}, this,
                              [this, host, worker](const ApiResult &result) {
                                  if (!result.ok && m_workers.value(host) == worker) {
                                      hostError(host, result.message);
                                      m_workers.remove(host);
                                  }
                              });
    }
    updateStatus();
}

void PingerDialog::stopHost(const QString &host, bool clearView)
{
    // clearView - убрать кривую и цвет (снятие отметки, удаление); иначе только остановить опрос (пауза).
    if (m_workers.remove(host) && !m_sessionId.isEmpty())
        m_connection->request("POST", QStringLiteral("/pinger/sessions/%1/stop").arg(m_sessionId),
                              QJsonObject{{QStringLiteral("host"), host}}, {}, m_connection, [](const ApiResult &) {});
    m_pendingStarts.removeAll(host);
    if (!clearView) {
        updateStatus(QStringLiteral("Пауза"));
        return;
    }
    m_plot->removeCurve(host);
    m_colors.remove(host);
    m_dataTimes.remove(host);
    m_dataDelays.remove(host);
    m_lossCount.remove(host);
    m_sampleCount.remove(host);
    m_dirtyHosts.remove(host);
    recomputeYMax();
    if (QTreeWidgetItem *item = findHostItem(host)) {
        // Возврат к сохранённому цвету хоста, иначе цвет по умолчанию
        QSignalBlocker blocker(m_hostsTree);
        const QBrush brush = m_savedColors.contains(host) ? QBrush(QColor(m_savedColors.value(host))) : QBrush();
        for (int column = 0; column < 3; ++column)
            item->setForeground(column, brush);
    }
    updateStatus();
}

void PingerDialog::startPing()
{
    if (m_running)
        return;
    const QStringList hosts = checkedHosts();
    if (hosts.isEmpty()) {
        updateStatus(QStringLiteral("Отметьте хотя бы один хост"));
        return;
    }
    clearResults();
    m_running = true;
    m_paused = false;
    m_pauseStarted = -1;
    m_sessionStart = now();
    m_yMax = 0.0;
    m_toggleButton->setText(QStringLiteral("Стоп"));
    m_pauseButton->setEnabled(true);
    {
        QSignalBlocker blocker(m_pauseButton);
        m_pauseButton->setChecked(false);
    }
    m_pauseButton->setText(QStringLiteral("Пауза"));
    for (const QString &host : hosts)
        startHost(host, true);
}

void PingerDialog::stopPing()
{
    // Опрос останавливается, графики остаются для анализа.
    if (!m_running)
        return;
    QSet<QString> hosts(m_workers.keyBegin(), m_workers.keyEnd());
    for (const QString &name : m_plot->curveNames())
        hosts.insert(name);
    for (const QString &host : std::as_const(hosts))
        stopHost(host, false);
    m_running = false;
    m_paused = false;
    m_pauseStarted = -1;
    {
        QSignalBlocker blocker(m_toggleButton);
        m_toggleButton->setChecked(false);
    }
    m_toggleButton->setText(QStringLiteral("Старт"));
    {
        QSignalBlocker blocker(m_pauseButton);
        m_pauseButton->setChecked(false);
    }
    m_pauseButton->setText(QStringLiteral("Пауза"));
    m_pauseButton->setEnabled(false);
    updateStatus(QStringLiteral("Остановлено"));
}

// --- Данные и отображение ----------------------------------------------------------------

void PingerDialog::updateHost(const QString &host, double delay, bool upperBound)
{
    // Отсчёт копится за O(1); рисует общий таймер.
    if (!m_workers.contains(host) || m_paused || m_sessionStart < 0)
        return;
    m_elapsed = std::max(0.0, now() - m_sessionStart);
    const int count = ++m_sampleCount[host];
    const bool lost = delay < 0;
    if (lost)
        ++m_lossCount[host];
    std::deque<double> &times = m_dataTimes[host];
    std::deque<double> &delays = m_dataDelays[host];
    times.push_back(m_elapsed);
    delays.push_back(lost ? std::nan("") : delay);
    while (times.size() > MaxSamples) {
        times.pop_front();
        delays.pop_front();
    }
    m_dirtyHosts.insert(host);
    if (!lost)
        m_yMax = std::max(m_yMax, delay);
    if (QTreeWidgetItem *item = findHostItem(host)) {
        const int losses = m_lossCount.value(host);
        const QString value = upperBound ? QStringLiteral("<%1 мс").arg(QString::number(delay, 'g', 6))
                                         : QStringLiteral("%1 мс").arg(QString::number(delay, 'f', 1));
        item->setText(1, lost ? QStringLiteral("нет ответа") : value);
        item->setToolTip(1, upperBound ? QStringLiteral("На графике показана верхняя граница задержки ответа") : QString());
        item->setData(1, DelayRole, lost ? QVariant() : QVariant(delay));
        item->setText(2, QStringLiteral("%1/%2 (%3%)").arg(losses).arg(count).arg(QString::number(100.0 * losses / count, 'f', 0)));
        item->setData(2, LossRole, losses);
        item->setToolTip(2, QStringLiteral("Потери / завершенные запросы за текущую сессию"));
    }
}

void PingerDialog::refreshPlot()
{
    // Все изменённые кривые и оси обновляются одним пакетом.
    if (m_dirtyHosts.isEmpty())
        return;
    for (const QString &host : std::as_const(m_dirtyHosts)) {
        if (m_plot->hasCurve(host))
            m_plot->setCurveData(host, m_dataTimes.value(host), m_dataDelays.value(host));
    }
    m_dirtyHosts.clear();
    if (m_followCheckbox->isChecked()) {
        m_plot->setYRange(0, std::max(100.0, m_yMax * 1.2));
        m_plot->setXRange(std::max(0.0, m_elapsed - m_viewWindow), std::max(60.0, m_elapsed));
    }
}

void PingerDialog::updateStatus(const QString &message)
{
    QString text = message;
    if (text.isEmpty())
        text = m_running ? QStringLiteral("Опрос: %1 хостов").arg(m_workers.size()) : QStringLiteral("Готово");
    m_statusLabel->setText(text);
}

// --- Закрытие -----------------------------------------------------------------------------

void PingerDialog::reject()
{
    done(QDialog::Rejected);
}

void PingerDialog::done(int result)
{
    stopPing();
    if (!m_sessionId.isEmpty()) {
        // Потоки опроса останавливает ядро; окно не ждёт их завершения.
        m_connection->request("DELETE", QStringLiteral("/pinger/sessions/%1").arg(m_sessionId), QJsonValue(), {},
                              m_connection, [](const ApiResult &) {});
        m_sessionId.clear();
    }
    QDialog::done(result);
}

} // namespace dno
