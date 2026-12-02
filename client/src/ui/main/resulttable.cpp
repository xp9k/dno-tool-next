#include "ui/main/resulttable.h"

#include "ui/common/icons.h"
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QMessageBox>

#include <QContextMenuEvent>
#include <QMenu>
#include <QPainter>
#include <QResizeEvent>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOptionHeader>
#include <QStyleOptionViewItem>
#include <QToolButton>

#include <charconv>
#include <cstdio>

namespace dno {

// --- ResultHeaderView ------------------------------------------------------------------

ResultHeaderView::ResultHeaderView(QWidget *parent) : QHeaderView(Qt::Horizontal, parent)
{
    m_button = new QToolButton(viewport());
    m_button->setAutoRaise(true);
    m_button->setCheckable(true);
    m_button->setFocusPolicy(Qt::StrongFocus);
    m_button->setAccessibleName(QStringLiteral("Полный путь хоста"));
    connect(m_button, &QToolButton::toggled, this, &ResultHeaderView::updateButton);
    connect(this, &QHeaderView::sectionResized, this, &ResultHeaderView::layoutButton);
    connect(this, &QHeaderView::sectionMoved, this, &ResultHeaderView::layoutButton);
    connect(this, &QHeaderView::geometriesChanged, this, &ResultHeaderView::layoutButton);
    refreshIcons();
}

void ResultHeaderView::refreshIcons()
{
    const int size = style()->pixelMetric(QStyle::PM_SmallIconSize);
    m_button->setIconSize(QSize(size, size));
    updateButton();
    layoutButton();
    updateGeometry();
}

QSize ResultHeaderView::sizeHint() const
{
    QSize size = QHeaderView::sizeHint();
    size.setHeight(qMax(size.height(), m_button->sizeHint().height() + 4));
    return size;
}

void ResultHeaderView::updateButton()
{
    // Подсказка описывает действие следующего нажатия.
    const bool full = m_button->isChecked();
    m_button->setIcon(icons::icon(full ? QStringLiteral("result_host_path") : QStringLiteral("result_host_name")));
    m_button->setToolTip(full ? QStringLiteral("Показывать только имя хоста")
                              : QStringLiteral("Показывать полный путь хоста"));
}

void ResultHeaderView::layoutButton()
{
    // Кнопка в первой секции: поля grip слева и справа, по центру по вертикали.
    const int start = count() ? sectionViewportPosition(0) : 0;
    const int end = qMin(viewport()->width(), start + sectionSize(0));
    const int grip = style()->pixelMetric(QStyle::PM_HeaderGripMargin) + 2;
    const QSize hint = m_button->sizeHint();
    const bool visible = count() > 0 && !isSectionHidden(0) && end - qMax(0, start) >= hint.width() + 2 * grip;
    m_button->setVisible(visible);
    m_button->setGeometry(qMax(0, start) + grip, qMax(0, (viewport()->height() - hint.height()) / 2), hint.width(),
                          hint.height());
    viewport()->update();
}

void ResultHeaderView::paintSection(QPainter *painter, const QRect &rect, int logicalIndex) const
{
    // Подпись первой колонки - правее кнопки пути.
    if (logicalIndex != 0 || m_button->isHidden()) {
        QHeaderView::paintSection(painter, rect, logicalIndex);
        return;
    }
    QStyleOptionHeader option;
    initStyleOptionForIndex(&option, logicalIndex);
    option.rect = rect;
    painter->save();
    style()->drawControl(QStyle::CE_HeaderSection, &option, painter, this);
    option.rect.setLeft(m_button->geometry().right() + 2);
    style()->drawControl(QStyle::CE_HeaderLabel, &option, painter, this);
    painter->restore();
}

void ResultHeaderView::resizeEvent(QResizeEvent *event)
{
    QHeaderView::resizeEvent(event);
    layoutButton();
}

void ResultHeaderView::scrollContentsBy(int dx, int dy)
{
    QHeaderView::scrollContentsBy(dx, dy);
    layoutButton();
}

// --- CommandResultTable ---------------------------------------------------------------

namespace {

// Интервал обновления столбца «Время», мс.
constexpr int ElapsedTickMs = 200;
// Превью в ячейке и подсказка при наведении.
constexpr int PreviewChars = 200;
constexpr int TooltipLines = 20;
constexpr int TooltipHeadLines = 10;
constexpr int TooltipTailLines = 10;
constexpr int TooltipChars = 2000;
constexpr int TooltipLineChars = 160;
// Живой вывод отображается по таймеру с бюджетом времени на тик.
constexpr int ProgressFlushIntervalMs = 100;
constexpr int ProgressFlushRetryMs = 16;
constexpr int ProgressFlushBudgetMs = 8;
constexpr qsizetype ProgressKeySliceChars = 16 * 1024;
constexpr qsizetype ProgressPendingMaxChars = 256 * 1024;
// Итог длиннее лимита разбирается только по началу и концу.
constexpr qsizetype ResultRenderMaxChars = 2 * 1024 * 1024;
// Для ячейки и подсказки нужны лишь первые и последние строки.
const std::pair<int, int> PreviewRetainLines{PreviewChars + 56, TooltipTailLines + 6};

const QStringList TerminalStatuses{QStringLiteral("Отменено"), QStringLiteral("Потеря связи"), QStringLiteral("Успех"),
                                   QStringLiteral("Неудача")};

QString boundedForDisplay(const QString &text)
{
    if (text.size() <= ResultRenderMaxChars)
        return text;
    const qsizetype half = ResultRenderMaxChars / 2;
    return text.left(half) + QLatin1Char('\n') + text.right(half);
}

QString pluralLines(qint64 n)
{
    if (n % 10 == 1 && n % 100 != 11)
        return QStringLiteral("строка");
    if (n % 10 >= 2 && n % 10 <= 4 && (n % 100 < 12 || n % 100 > 14))
        return QStringLiteral("строки");
    return QStringLiteral("строк");
}

QString cleanTooltipLine(QString line)
{
    // Прогресс-бар перерисовывается через \r: виден только текст после последнего.
    while (line.endsWith(QLatin1Char('\r')))
        line.chop(1);
    const qsizetype cr = line.lastIndexOf(QLatin1Char('\r'));
    if (cr >= 0)
        line = line.mid(cr + 1);
    if (line.size() > TooltipLineChars)
        line = line.left(TooltipLineChars) + QStringLiteral("...");
    return line;
}

// Имя файла из имени хоста: недопустимые символы заменяются «_».
QString safeFileName(const QString &name)
{
    QString out;
    for (const QChar ch : name) {
        const ushort c = ch.unicode();
        out += (c < 0x20 || QStringLiteral("<>:\"/\\|?*").contains(ch)) ? QLatin1Char('_') : ch;
    }
    while (!out.isEmpty() && (out.front() == QLatin1Char(' ') || out.front() == QLatin1Char('.')))
        out.remove(0, 1);
    while (!out.isEmpty() && (out.back() == QLatin1Char(' ') || out.back() == QLatin1Char('.')))
        out.chop(1);
    return out;
}

} // namespace

CommandResultTable::CommandResultTable(QWidget *parent) : QTableWidget(0, ColumnCount, parent)
{
    m_clock.start();
    m_progressTimer.setSingleShot(true);
    connect(&m_progressTimer, &QTimer::timeout, this, &CommandResultTable::flushProgress);
    m_tickTimer.setInterval(ElapsedTickMs);
    connect(&m_tickTimer, &QTimer::timeout, this, &CommandResultTable::updateElapsed);
    loadStatusIcons();

    setHorizontalHeaderLabels({QStringLiteral("Имя хоста"), QStringLiteral("Текст выполнения"), QStringLiteral("Время"),
                               QStringLiteral("Результат"), QStringLiteral("iid")});
    m_header = new ResultHeaderView(this);
    setHorizontalHeader(m_header);
    connect(m_header->pathButton(), &QToolButton::toggled, this, &CommandResultTable::setShowFullHostPath);
    connect(horizontalScrollBar(), &QScrollBar::valueChanged, m_header, &ResultHeaderView::layoutButton);
    m_header->setStretchLastSection(false);
    m_header->setSectionResizeMode(HostColumn, QHeaderView::Interactive);
    m_header->setSectionResizeMode(OutputColumn, QHeaderView::Stretch);
    m_header->setSectionResizeMode(TimeColumn, QHeaderView::Fixed);
    m_header->setSectionResizeMode(ResultColumn, QHeaderView::Fixed);
    m_header->setSectionResizeMode(IidColumn, QHeaderView::Fixed);
    m_header->setSectionHidden(IidColumn, true);
    setColumnWidth(HostColumn, 150);
    updateColumnWidths();
    connect(this, &QAbstractItemView::iconSizeChanged, this, &CommandResultTable::updateColumnWidths);
    setColumnWidth(IidColumn, 0);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setSelectionMode(QAbstractItemView::SingleSelection);
}

void CommandResultTable::loadStatusIcons()
{
    m_iconPending = icons::icon(QStringLiteral("result_pending"));
    m_iconExecuting = icons::icon(QStringLiteral("result_executing"));
    m_iconSuccess = icons::icon(QStringLiteral("result_success"));
    m_iconFailure = icons::icon(QStringLiteral("result_failure"));
    m_iconCancelled = icons::icon(QStringLiteral("result_cancelled"));
    m_iconConnectionLost = icons::icon(QStringLiteral("result_connection_lost"));
    m_iconWarning = icons::icon(QStringLiteral("result_warning"));
}

void CommandResultTable::refreshIcons()
{
    loadStatusIcons();
    m_header->refreshIcons();
    const QHash<QString, QIcon> byText{
        {QStringLiteral("Ожидание"), m_iconPending},     {QStringLiteral("Выполнение"), m_iconExecuting},
        {QStringLiteral("Ожидание ввода"), m_iconWarning}, {QStringLiteral("Успех"), m_iconSuccess},
        {QStringLiteral("Отменено"), m_iconCancelled},   {QStringLiteral("Потеря связи"), m_iconConnectionLost},
        {QStringLiteral("Неудача"), m_iconFailure},
    };
    for (int row = 0; row < rowCount(); ++row) {
        QTableWidgetItem *it = item(row, ResultColumn);
        if (it && byText.contains(it->text()))
            it->setIcon(byText.value(it->text()));
    }
}

void CommandResultTable::updateColumnWidths()
{
    // Постоянные ширины по образцам текста.
    QStyleOptionViewItem option;
    initViewItemOption(&option);
    option.features = QStyleOptionViewItem::HasDisplay;
    auto sampleWidth = [this, &option](const QString &text) {
        option.text = text;
        return style()->sizeFromContents(QStyle::CT_ItemViewItem, &option, QSize(), this).width() + 1;
    };
    const int elapsed = qMax(sampleWidth(QStringLiteral("99:99")), sampleWidth(QStringLiteral("99,9 с")));
    option.features |= QStyleOptionViewItem::HasDecoration;
    int status = 0;
    for (const char *text : {"Ожидание", "Выполнение", "Ожидание ввода", "Успех", "Отменено", "Потеря связи", "Неудача"})
        status = qMax(status, sampleWidth(QString::fromUtf8(text)));
    setColumnWidth(TimeColumn, qMax(m_header->sectionSizeHint(TimeColumn), elapsed));
    setColumnWidth(ResultColumn, qMax(m_header->sectionSizeHint(ResultColumn), status));
}

void CommandResultTable::changeEvent(QEvent *event)
{
    QTableWidget::changeEvent(event);
    if ((event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) && columnCount() == ColumnCount) {
        m_header->refreshIcons();
        updateColumnWidths();
    }
}

void CommandResultTable::setShowFullHostPath(bool full)
{
    if (m_showFullHostPath == full)
        return;
    m_showFullHostPath = full;
    m_header->pathButton()->setChecked(full);
    const int role = full ? HostPathRole : HostNameRole;
    for (int row = 0; row < rowCount(); ++row) {
        if (QTableWidgetItem *it = item(row, HostColumn)) {
            const QVariant text = it->data(role);
            if (text.isValid())
                it->setText(text.toString());
        }
    }
    emit fullHostPathChanged(full);
}

void CommandResultTable::contextMenuEvent(QContextMenuEvent *event)
{
    QMenu menu;
    QAction *saveCurrent = menu.addAction(icons::icon(QStringLiteral("menu_save")), QStringLiteral("Сохранить текущий результат"));
    connect(saveCurrent, &QAction::triggered, this, &CommandResultTable::saveCurrentResult);
    QAction *saveAll = menu.addAction(icons::icon(QStringLiteral("menu_export")), QStringLiteral("Сохранить все результаты"));
    connect(saveAll, &QAction::triggered, this, &CommandResultTable::saveAllResults);
    QAction *clearAll = menu.addAction(icons::icon(QStringLiteral("menu_delete")), QStringLiteral("Очистить все"));
    connect(clearAll, &QAction::triggered, this, &CommandResultTable::clearResults);
    menu.exec(event->globalPos());
}

QString CommandResultTable::statusText(int row) const
{
    const QTableWidgetItem *it = item(row, ResultColumn);
    return it ? it->text() : QString();
}

QString CommandResultTable::iidAt(int row) const
{
    const QTableWidgetItem *it = item(row, IidColumn);
    return it ? it->text() : QString();
}

bool CommandResultTable::isTerminal(int row) const
{
    return TerminalStatuses.contains(statusText(row));
}

QString CommandResultTable::deviceOutput(const QString &iid) const
{
    const auto it = m_outputs.constFind(iid);
    if (it == m_outputs.constEnd())
        return {};
    return it->final ? *it->final : it->live.text();
}

void CommandResultTable::saveCurrentResult()
{
    const QList<QTableWidgetItem *> selected = selectedItems();
    if (selected.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Предупреждение"),
                             QStringLiteral("Пожалуйста, выберите строку для сохранения."));
        return;
    }
    const int row = selected.first()->row();
    const QTableWidgetItem *hostItem = item(row, HostColumn);
    const QString hostname = hostItem ? hostItem->text() : QString();
    QString shortName;
    if (hostItem) {
        shortName = hostItem->data(HostNameRole).toString();
        if (shortName.isEmpty())
            shortName = hostname;
    }
    const QString fileHost = safeFileName(shortName);
    const QString output = item(row, OutputColumn) ? item(row, OutputColumn)->text() : QString();
    const QString result = statusText(row);
    const QString elapsed = item(row, TimeColumn) ? item(row, TimeColumn)->text() : QString();
    QString iid;
    for (auto it = m_rows.constBegin(); it != m_rows.constEnd(); ++it) {
        if (it.value() == row) {
            iid = it.key();
            break;
        }
    }
    const QString fullOutput = !iid.isEmpty() && m_outputs.contains(iid) ? deviceOutput(iid) : output;

    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Сохранить результат"),
        QStringLiteral("Результат_%1.txt").arg(fileHost.isEmpty() ? QStringLiteral("хост") : fileHost),
        QStringLiteral("Текстовые файлы (*.txt);;Все файлы (*)"));
    if (path.isEmpty())
        return;
    // Текстовый режим: в Windows переводы строк - CRLF.
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        QMessageBox::critical(this, QStringLiteral("Ошибка"),
                              QStringLiteral("Не удалось сохранить файл:\n%1").arg(file.errorString()));
        return;
    }
    QString text = QStringLiteral("Hostname: %1\nResult: %2\nВремя: %3\n").arg(hostname, result, elapsed);
    text += QString(50, QLatin1Char('-')) + QLatin1Char('\n') + fullOutput;
    file.write(text.toUtf8());
    file.close();
    QMessageBox::information(this, QStringLiteral("Успех"), QStringLiteral("Результат сохранен в %1").arg(path));
}

void CommandResultTable::saveAllResults()
{
    if (rowCount() == 0) {
        QMessageBox::warning(this, QStringLiteral("Предупреждение"), QStringLiteral("Нет результатов для сохранения."));
        return;
    }
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Сохранить все результаты"),
        QStringLiteral("Все_результаты_") + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")) +
            QStringLiteral(".txt"),
        QStringLiteral("Текстовый файл с разделителем Tab (*.txt);;All Files (*)"));
    if (path.isEmpty())
        return;
    // Переводы строк без преобразования.
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QMessageBox::critical(this, QStringLiteral("Ошибка"),
                              QStringLiteral("Не удалось сохранить файл:\n%1").arg(file.errorString()));
        return;
    }
    QStringList headers;
    for (int col = 0; col < columnCount() - 1; ++col) {
        const QTableWidgetItem *it = horizontalHeaderItem(col);
        headers.append(it ? it->text() : QStringLiteral("Column %1").arg(col));
    }
    QString text = headers.join(QLatin1Char('\t')) + QLatin1Char('\n');
    for (int row = 0; row < rowCount(); ++row) {
        QStringList values;
        for (int col = 0; col < columnCount() - 1; ++col) {
            const QTableWidgetItem *it = item(row, col);
            values.append(it ? it->text() : QString());
        }
        text += values.join(QLatin1Char('\t')) + QLatin1Char('\n');
    }
    file.write(text.toUtf8());
    file.close();
    QMessageBox::information(this, QStringLiteral("Успех"), QStringLiteral("Все результаты сохранены в %1").arg(path));
}

void CommandResultTable::clearResults()
{
    m_tickTimer.stop();
    m_progressTimer.stop();
    setRowCount(0);
    m_rows.clear();
    m_outputs.clear();
    m_outputText.clear();
    m_pending.clear();
    m_pendingOrder.clear();
    m_pendingChars.clear();
    m_startTimes.clear();
    m_elapsed.clear();
    m_finished.clear();
}

QString CommandResultTable::formatElapsed(double seconds)
{
    // До минуты - «12,3 с», иначе «мм:сс» или «ч:мм:сс».
    if (seconds < 0)
        seconds = 0.0;
    if (seconds < 60) {
        // Округление как f"{seconds:.1f}" в Python: точное значение, половина - к чётному.
        char buffer[32];
#ifdef __cpp_lib_to_chars
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), seconds, std::chars_format::fixed, 1);
        const int length = static_cast<int>(result.ptr - buffer);
#else
        // libstdc++ до gcc 11 не умеет to_chars для double; printf в glibc округляет точное
        // значение так же (половина - к чётному).
        const int length = std::snprintf(buffer, sizeof(buffer), "%.1f", seconds);
#endif
        return QString::fromLatin1(buffer, length).replace(QLatin1Char('.'), QLatin1Char(',')) + QStringLiteral(" с");
    }
    const qint64 total = static_cast<qint64>(seconds);
    if (total >= 3600)
        return QStringLiteral("%1:%2:%3")
            .arg(total / 3600)
            .arg((total % 3600) / 60, 2, 10, QLatin1Char('0'))
            .arg(total % 60, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(total / 60, 2, 10, QLatin1Char('0')).arg(total % 60, 2, 10, QLatin1Char('0'));
}

void CommandResultTable::setElapsedItem(int row, const QString &text)
{
    QTableWidgetItem *it = item(row, TimeColumn);
    if (!it) {
        it = new QTableWidgetItem(text);
        it->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        setItem(row, TimeColumn, it);
    } else {
        it->setText(text);
        it->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    }
}

void CommandResultTable::ensureStarted(const QString &iid)
{
    if (!m_startTimes.contains(iid))
        m_startTimes.insert(iid, m_clock.elapsed());
    if (!m_tickTimer.isActive())
        m_tickTimer.start();
}

void CommandResultTable::freeze(const QString &iid)
{
    if (!m_startTimes.contains(iid))
        m_startTimes.insert(iid, m_clock.elapsed());
    if (!m_elapsed.contains(iid))
        m_elapsed.insert(iid, (m_clock.elapsed() - m_startTimes.value(iid)) / 1000.0);
    m_finished.insert(iid);
    const auto row = m_rows.constFind(iid);
    if (row != m_rows.constEnd())
        setElapsedItem(*row, formatElapsed(m_elapsed.value(iid)));
    if (m_finished.size() >= m_rows.size())
        m_tickTimer.stop();
}

void CommandResultTable::updateElapsed()
{
    const qint64 now = m_clock.elapsed();
    for (auto it = m_rows.constBegin(); it != m_rows.constEnd(); ++it) {
        if (m_finished.contains(it.key()) || !m_startTimes.contains(it.key()))
            continue;
        setElapsedItem(it.value(), formatElapsed((now - m_startTimes.value(it.key())) / 1000.0));
    }
}

void CommandResultTable::addInitialEntries(const QList<ResultHost> &hosts)
{
    // Время не запускается: у каждого хоста свой отсчёт с фактического начала.
    for (const ResultHost &host : hosts) {
        const int row = rowCount();
        insertRow(row);
        const QString fullPath = host.path.isEmpty() ? host.name : host.path;
        auto *hostItem = new QTableWidgetItem(m_showFullHostPath ? fullPath : host.name);
        hostItem->setData(HostNameRole, host.name);
        hostItem->setData(HostPathRole, fullPath);
        hostItem->setToolTip(QStringLiteral("<qt>%1</qt>").arg(fullPath.toHtmlEscaped()));
        setItem(row, HostColumn, hostItem);
        setTextItem(row, QString());
        setStatusItem(row, QStringLiteral("Ожидание"), m_iconPending);
        setElapsedItem(row, formatElapsed(0.0));
        auto *iidItem = new QTableWidgetItem(host.iid);
        iidItem->setData(Qt::UserRole, host.iid);
        setItem(row, IidColumn, iidItem);
        m_rows.insert(host.iid, row);
        m_outputs.insert(host.iid, Output());
        m_outputText.insert(host.iid, CommandOutputText({}, PreviewRetainLines));
        dropPending(host.iid);
        m_startTimes.remove(host.iid);
        m_finished.remove(host.iid);
        m_elapsed.remove(host.iid);
    }
}

void CommandResultTable::setExecuting(const QString &iid)
{
    const auto row = m_rows.constFind(iid);
    if (row == m_rows.constEnd() || isTerminal(*row))
        return;
    ensureStarted(iid);
    setStatusItem(*row, QStringLiteral("Выполнение"), m_iconExecuting);
}

void CommandResultTable::setInputWaitChanged(const QString &iid, bool waiting)
{
    const auto row = m_rows.constFind(iid);
    if (row == m_rows.constEnd() || isTerminal(*row))
        return;
    ensureStarted(iid);
    if (waiting)
        setStatusItem(*row, QStringLiteral("Ожидание ввода"), m_iconWarning);
    else
        setStatusItem(*row, QStringLiteral("Выполнение"), m_iconExecuting);
}

void CommandResultTable::updateProgress(const QString &iid, const QString &chunk)
{
    // Сырой текст сохраняется сразу, разбор и отображение - по таймеру.
    const auto row = m_rows.constFind(iid);
    if (row == m_rows.constEnd() || isTerminal(*row))
        return;
    m_outputs[iid].live.append(chunk);
    if (!m_pending.contains(iid))
        m_pendingOrder.append(iid);
    std::deque<QString> &pending = m_pending[iid];
    pending.push_back(chunk);
    qsizetype total = m_pendingChars.value(iid) + chunk.size();
    // Отображение отстаёт: старое вытесняется, полный текст уже сохранён.
    while (total > ProgressPendingMaxChars && pending.size() > 1) {
        total -= pending.front().size();
        pending.pop_front();
    }
    m_pendingChars.insert(iid, total);
    if (!m_progressTimer.isActive())
        m_progressTimer.start(ProgressFlushIntervalMs);
}

void CommandResultTable::dropPending(const QString &iid)
{
    m_pending.remove(iid);
    m_pendingOrder.removeAll(iid);
    m_pendingChars.remove(iid);
}

void CommandResultTable::flushProgress()
{
    QElapsedTimer budget;
    budget.start();
    const QList<QString> keys = m_pendingOrder;
    for (const QString &iid : keys) {
        if (budget.elapsed() >= ProgressFlushBudgetMs)
            break;
        // Обработанный ключ уходит в конец: следующий тик начнёт с других.
        std::deque<QString> pending = m_pending.take(iid);
        m_pendingOrder.removeAll(iid);
        renderProgress(iid, pending);
        if (!pending.empty()) {
            m_pending.insert(iid, std::move(pending));
            m_pendingOrder.append(iid);
        } else {
            m_pendingChars.remove(iid);
        }
    }
    if (!m_pendingOrder.isEmpty())
        m_progressTimer.start(ProgressFlushRetryMs);
}

void CommandResultTable::renderProgress(const QString &iid, std::deque<QString> &pending)
{
    const auto row = m_rows.constFind(iid);
    if (row == m_rows.constEnd() || isTerminal(*row)) {
        pending.clear();
        return;
    }
    ensureStarted(iid);
    QString pieces;
    qsizetype taken = 0;
    while (!pending.empty() && taken < ProgressKeySliceChars) {
        QString piece = pending.front();
        pending.pop_front();
        const qsizetype room = ProgressKeySliceChars - taken;
        if (piece.size() > room) {
            pending.push_front(piece.mid(room));
            piece = piece.left(room);
        }
        pieces += piece;
        taken += piece.size();
    }
    m_pendingChars.insert(iid, qMax<qsizetype>(0, m_pendingChars.value(iid) - taken));
    CommandOutputText &output = m_outputText[iid];
    output.feed(pieces);
    setOutputItem(*row, output);
    const QString current = statusText(*row);
    if (current != QStringLiteral("Ожидание ввода") && current != QStringLiteral("Выполнение"))
        setStatusItem(*row, QStringLiteral("Выполнение"), m_iconExecuting);
}

void CommandResultTable::setStatusItem(int row, const QString &text, const QIcon &icon)
{
    setItem(row, ResultColumn, new QTableWidgetItem(icon, text));
}

QString CommandResultTable::makePreview(const QString &full)
{
    // Одна строка, первые PreviewChars символов.
    QString line = full;
    line.replace(QStringLiteral("\r\n"), QStringLiteral(" "));
    line.replace(QLatin1Char('\n'), QLatin1Char(' '));
    line.replace(QLatin1Char('\r'), QLatin1Char(' '));
    line.replace(QLatin1Char('\t'), QLatin1Char(' '));
    if (line.size() > PreviewChars)
        return line.left(PreviewChars) + QStringLiteral("...");
    return line;
}

QString CommandResultTable::makeTooltip(const QString &full)
{
    // До 20 строк целиком, иначе первые 10, пропуск и последние 10.
    if (full.isEmpty())
        return {};
    const qsizetype newlines = full.count(QLatin1Char('\n'));
    if (newlines >= TooltipLines) {
        QStringList head;
        qsizetype pos = 0;
        for (int i = 0; i < TooltipHeadLines; ++i) {
            const qsizetype next = full.indexOf(QLatin1Char('\n'), pos);
            head.append(full.mid(pos, next - pos));
            pos = next + 1;
        }
        QStringList tail;
        qsizetype end = full.size();
        for (int i = 0; i < TooltipTailLines; ++i) {
            const qsizetype prev = full.lastIndexOf(QLatin1Char('\n'), end - 1);
            tail.prepend(full.mid(prev + 1, end - prev - 1));
            end = prev;
        }
        return formatTooltip(head, &tail, newlines + 1 - TooltipHeadLines - TooltipTailLines);
    }
    return formatTooltip(full.split(QLatin1Char('\n')), nullptr, 0);
}

QString CommandResultTable::tooltipFromOutput(const CommandOutputText &output)
{
    // То же, что makeTooltip, без сборки всего текста.
    const CommandOutputText::Preview preview = output.previewParts(TooltipLines, TooltipTailLines, TooltipLineChars + 1);
    if (preview.empty)
        return {};
    if (preview.newlines >= TooltipLines) {
        return formatTooltip(preview.head.mid(0, TooltipHeadLines), &preview.tail,
                             preview.newlines + 1 - TooltipHeadLines - TooltipTailLines);
    }
    return formatTooltip(preview.head, nullptr, 0);
}

QString CommandResultTable::formatTooltip(QStringList headLines, const QStringList *tailLines, qint64 skipped)
{
    QStringList lines;
    if (tailLines) {
        const QString sep = QStringLiteral("... пропущено %1 %2 ...").arg(skipped).arg(pluralLines(skipped));
        for (const QString &line : headLines)
            lines.append(cleanTooltipLine(line));
        QStringList tail;
        for (const QString &line : *tailLines)
            tail.append(cleanTooltipLine(line));
        if (!lines.last().trimmed().isEmpty())
            lines.append(QString());
        lines.append(sep);
        if (!tail.first().trimmed().isEmpty())
            lines.append(QString());
        lines.append(tail);
    } else {
        for (const QString &line : headLines)
            lines.append(cleanTooltipLine(line));
    }
    QString head = lines.join(QLatin1Char('\n'));
    if (head.size() > TooltipChars)
        head = head.left(TooltipChars) + QStringLiteral("...");
    return QStringLiteral("<pre style=\"font-family: Consolas, 'DejaVu Sans Mono', monospace; white-space: pre;\">%1</pre>")
        .arg(head.toHtmlEscaped());
}

void CommandResultTable::setTextItem(int row, const QString &full)
{
    auto *it = new QTableWidgetItem(makePreview(full));
    const QString tooltip = makeTooltip(full);
    if (!tooltip.isEmpty())
        it->setToolTip(tooltip);
    setItem(row, OutputColumn, it);
}

void CommandResultTable::setOutputItem(int row, const CommandOutputText &output)
{
    const QString preview = makePreview(output.headText(PreviewChars + 1));
    const QString tooltip = tooltipFromOutput(output);
    QTableWidgetItem *it = item(row, OutputColumn);
    if (!it) {
        it = new QTableWidgetItem(preview);
        setItem(row, OutputColumn, it);
    } else {
        it->setText(preview);
    }
    it->setToolTip(tooltip);
}

void CommandResultTable::showFinalOutput(int row, const QString &iid, const QString &text)
{
    CommandOutputText &output = m_outputText[iid];
    output.reset(boundedForDisplay(text));
    setOutputItem(row, output);
}

void CommandResultTable::setResult(const QString &iid, bool success, const QString &message)
{
    const auto rowIt = m_rows.constFind(iid);
    if (rowIt == m_rows.constEnd())
        return;
    const int row = *rowIt;
    const QString status = statusText(row);
    if (status == QStringLiteral("Отменено") || status == QStringLiteral("Потеря связи"))
        return;
    // Итог авторитетен: отложенные фрагменты больше не отображаются.
    dropPending(iid);
    if (success) {
        if (!message.isEmpty())
            m_outputs[iid].final = message;
        showFinalOutput(row, iid, deviceOutput(iid));
        setStatusItem(row, QStringLiteral("Успех"), m_iconSuccess);
    } else {
        const QString errorText = message.isEmpty() ? QStringLiteral("Неизвестная ошибка") : message;
        m_outputs[iid].final = errorText;
        showFinalOutput(row, iid, errorText);
        const QString lower = errorText.toLower();
        if (lower.contains(QStringLiteral("aborted")) || lower.contains(QStringLiteral("прервано")))
            setStatusItem(row, QStringLiteral("Отменено"), m_iconCancelled);
        else if (lower.contains(QStringLiteral("connection lost")) || lower.contains(QStringLiteral("потеря связи")))
            setStatusItem(row, QStringLiteral("Потеря связи"), m_iconConnectionLost);
        else
            setStatusItem(row, QStringLiteral("Неудача"), m_iconFailure);
    }
    freeze(iid);
}

void CommandResultTable::markPendingAsCancelled()
{
    for (auto it = m_rows.constBegin(); it != m_rows.constEnd(); ++it) {
        const QString status = statusText(it.value());
        if (status == QStringLiteral("Ожидание") || status == QStringLiteral("Выполнение") ||
            status == QStringLiteral("Ожидание ввода")) {
            setStatusItem(it.value(), QStringLiteral("Отменено"), m_iconCancelled);
            freeze(it.key());
        }
    }
}

std::tuple<int, int, int, int> CommandResultTable::countResults() const
{
    int success = 0, fail = 0, cancelled = 0;
    for (int row = 0; row < rowCount(); ++row) {
        const QString text = statusText(row);
        if (text == QStringLiteral("Успех"))
            ++success;
        else if (text == QStringLiteral("Неудача"))
            ++fail;
        else if (text == QStringLiteral("Отменено") || text == QStringLiteral("Потеря связи"))
            ++cancelled;
    }
    return {rowCount(), success, fail, cancelled};
}

} // namespace dno
