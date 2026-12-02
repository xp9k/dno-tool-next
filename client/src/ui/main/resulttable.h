#pragma once

#include "ui/commands/commandoutput.h"

#include <QElapsedTimer>
#include <QHash>
#include <QHeaderView>
#include <QIcon>
#include <QSet>
#include <QTableWidget>
#include <QTimer>

#include <deque>
#include <optional>
#include <tuple>

class QToolButton;

namespace dno {

// Заголовок с переключателем полного пути хоста в первой колонке.
class ResultHeaderView : public QHeaderView
{
    Q_OBJECT

public:
    explicit ResultHeaderView(QWidget *parent = nullptr);
    QSize sizeHint() const override;
    QToolButton *pathButton() const { return m_button; }
    // Иконка и подсказка кнопки по состоянию.
    void updateButton();
    // Значок и метрики кнопки для текущего оформления.
    void refreshIcons();
    // Кнопка у левого края видимой части первой секции.
    void layoutButton();

protected:
    void paintSection(QPainter *painter, const QRect &rect, int logicalIndex) const override;
    void resizeEvent(QResizeEvent *event) override;
    void scrollContentsBy(int dx, int dy) override;

private:
    QToolButton *m_button;
};

// Строка таблицы до запуска: хост, имя и полный путь в дереве.
struct ResultHost {
    QString iid;
    QString name;
    QString path;
};

// Таблица результатов выполнения.
class CommandResultTable : public QTableWidget
{
    Q_OBJECT

public:
    enum Column { HostColumn = 0, OutputColumn, TimeColumn, ResultColumn, IidColumn, ColumnCount };
    static constexpr int HostNameRole = Qt::UserRole + 1;
    static constexpr int HostPathRole = Qt::UserRole + 2;

    explicit CommandResultTable(QWidget *parent = nullptr);
    ResultHeaderView *resultHeader() const { return m_header; }

    bool showFullHostPath() const { return m_showFullHostPath; }
    void setShowFullHostPath(bool full);

    void addInitialEntries(const QList<ResultHost> &hosts);
    void setExecuting(const QString &iid);
    void setInputWaitChanged(const QString &iid, bool waiting);
    void updateProgress(const QString &iid, const QString &chunk);
    void setResult(const QString &iid, bool success, const QString &message);
    void markPendingAsCancelled();
    // (всего, успешно, неудачно, отменено) по статусам строк.
    std::tuple<int, int, int, int> countResults() const;
    void clearResults();
    void refreshIcons();

    // Полный вывод хоста: живой буфер до итога, затем итоговый текст.
    QString deviceOutput(const QString &iid) const;
    bool hasDevice(const QString &iid) const { return m_rows.contains(iid); }
    QString statusText(int row) const;
    QString iidAt(int row) const;

    void saveCurrentResult();
    void saveAllResults();

    static QString formatElapsed(double seconds);
    static QString makePreview(const QString &full);
    static QString makeTooltip(const QString &full);

signals:
    void fullHostPathChanged(bool full);

protected:
    void contextMenuEvent(QContextMenuEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    struct Output {
        BoundedOutput live;
        std::optional<QString> final;
    };

    void updateColumnWidths();
    void loadStatusIcons();
    void setStatusItem(int row, const QString &text, const QIcon &icon);
    void setElapsedItem(int row, const QString &text);
    void setTextItem(int row, const QString &full);
    void setOutputItem(int row, const CommandOutputText &output);
    void showFinalOutput(int row, const QString &iid, const QString &text);
    void ensureStarted(const QString &iid);
    void freeze(const QString &iid);
    void updateElapsed();
    void flushProgress();
    void renderProgress(const QString &iid, std::deque<QString> &pending);
    void dropPending(const QString &iid);
    bool isTerminal(int row) const;
    static QString tooltipFromOutput(const CommandOutputText &output);
    static QString formatTooltip(QStringList head, const QStringList *tail, qint64 skipped);

    ResultHeaderView *m_header;
    bool m_showFullHostPath = false;
    QHash<QString, int> m_rows;
    QHash<QString, Output> m_outputs;
    QHash<QString, CommandOutputText> m_outputText;
    // Отложенный вывод для отображения по таймеру; порядок обхода - очередь ключей.
    QHash<QString, std::deque<QString>> m_pending;
    QList<QString> m_pendingOrder;
    QHash<QString, qsizetype> m_pendingChars;
    QTimer m_progressTimer;
    QElapsedTimer m_clock;
    QHash<QString, qint64> m_startTimes;
    QHash<QString, double> m_elapsed;
    QSet<QString> m_finished;
    QTimer m_tickTimer;

    QIcon m_iconPending, m_iconExecuting, m_iconSuccess, m_iconFailure, m_iconCancelled, m_iconConnectionLost,
        m_iconWarning;
};

} // namespace dno
