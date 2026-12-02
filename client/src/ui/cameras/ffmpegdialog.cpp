#include "ui/cameras/ffmpegdialog.h"
#include "core/coreconnection.h"

#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace dno {

namespace {

const QList<QPair<QString, QString>> &tabTitles()
{
    static const QList<QPair<QString, QString>> titles = {
        {QStringLiteral("encoders"), QStringLiteral("Кодировщики")},
        {QStringLiteral("filters"), QStringLiteral("Фильтры")},
        {QStringLiteral("formats"), QStringLiteral("Форматы файлов")},
        {QStringLiteral("gpu"), QStringLiteral("Пробное кодирование")},
    };
    return titles;
}

} // namespace

FFmpegDialog::FFmpegDialog(CoreConnection *connection, QWidget *parent, const QString &reason)
    : QDialog(parent), m_connection(connection)
{
    setWindowTitle(QStringLiteral("Медиадвижок PyAV / FFmpeg"));
    resize(820, 650);
    setMinimumSize(620, 460);
    setSizeGripEnabled(true);
    auto *layout = new QVBoxLayout(this);
    m_status = new QLabel(reason.isEmpty() ? QStringLiteral("Проверка встроенного медиадвижка…") : reason);
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText);
    layout->addWidget(m_status);
    auto *summary = new QGroupBox(QStringLiteral("Установленный комплект"));
    auto *summaryLayout = new QVBoxLayout(summary);
    m_version = new QLabel(QStringLiteral("Ожидание результата проверки…"));
    m_version->setTextInteractionFlags(Qt::TextSelectableByMouse);
    summaryLayout->addWidget(m_version);
    auto *purpose = new QLabel(QStringLiteral(
        "PyAV и FFmpeg выполняют анализ, фильтры и экспорт видео. Видеоредактор использует Qt Multimedia для "
        "предпросмотра; способ просмотра RTSP-камер настраивается отдельно."));
    purpose->setWordWrap(true);
    summaryLayout->addWidget(purpose);
    layout->addWidget(summary);
    m_tabs = new QTabWidget;
    for (const auto &[key, title] : tabTitles()) {
        auto *listing = new QPlainTextEdit;
        listing->setReadOnly(true);
        listing->setLineWrapMode(QPlainTextEdit::NoWrap);
        m_lists.insert(key, listing);
        m_tabs->addTab(listing, title);
    }
    layout->addWidget(m_tabs, 1);
    auto *row = new QHBoxLayout;
    m_refresh = new QPushButton(QStringLiteral("Проверить комплект"));
    connect(m_refresh, &QPushButton::clicked, this, [this] { start(false); });
    row->addWidget(m_refresh);
    m_gpu = new QPushButton(QStringLiteral("Проверить кодирование CPU / GPU"));
    connect(m_gpu, &QPushButton::clicked, this, [this] { start(true); });
    row->addWidget(m_gpu);
    row->addStretch(1);
    auto *close = new QPushButton(QStringLiteral("Закрыть"));
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    row->addWidget(close);
    layout->addLayout(row);
    QTimer::singleShot(0, this, [this] { start(false); });
}

void FFmpegDialog::start(bool checkGpu)
{
    if (isRunning())
        return;
    m_status->setText(checkGpu ? QStringLiteral("Проверка кодировщиков CPU / GPU…")
                               : QStringLiteral("Проверка библиотек и возможностей…"));
    if (checkGpu) {
        m_lists.value(QStringLiteral("gpu"))->clear();
        m_tabs->setCurrentWidget(m_lists.value(QStringLiteral("gpu")));
    }
    m_refresh->setEnabled(false);
    m_gpu->setEnabled(false);
    m_starting = true;
    m_connection->request("POST", QStringLiteral("/media/diagnostics"), QJsonObject{{QStringLiteral("check_gpu"), checkGpu}},
                          {}, this, [this](const ApiResult &result) {
                              m_starting = false;
                              if (!result.ok) {
                                  finish(result.message);
                                  return;
                              }
                              m_runId = result.object().value(QStringLiteral("run_id")).toString();
                          });
}

void FFmpegDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (data.value(QStringLiteral("client_id")).toString() != m_connection->clientId()
        || data.value(QStringLiteral("run_id")).toString() != m_runId || m_runId.isEmpty())
        return;
    if (type == QLatin1String("media.report")) {
        m_available = true;
        m_status->setText(QStringLiteral("Встроенный комплект PyAV / FFmpeg загружен и проверен."));
        const QString version = data.value(QStringLiteral("version")).toString();
        m_version->setText(version);
        m_version->setToolTip(version);
        for (int i = 0; i < 3; ++i) {
            const auto &[key, title] = tabTitles().at(i);
            QStringList values;
            for (const QJsonValue &value : data.value(key).toArray())
                values.append(value.toString());
            values.sort();
            QPlainTextEdit *listing = m_lists.value(key);
            listing->setPlainText(values.join(QLatin1Char('\n')));
            m_tabs->setTabText(m_tabs->indexOf(listing), QStringLiteral("%1 (%2)").arg(title).arg(values.size()));
        }
    } else if (type == QLatin1String("media.encoder")) {
        const QString codec = data.value(QStringLiteral("codec")).toString();
        const QString error = data.value(QStringLiteral("error")).toString();
        m_lists.value(QStringLiteral("gpu"))
            ->appendPlainText(codec == QLatin1String("GPU")
                                  ? error
                                  : QStringLiteral("%1 - %2: %3")
                                        .arg(codec, data.value(QStringLiteral("device")).toString(),
                                             error.isEmpty() ? QStringLiteral("кодирование выполнено") : error));
    } else if (type == QLatin1String("media.finished")) {
        m_runId.clear();
        finish(data.value(QStringLiteral("error")).toString());
    }
}

void FFmpegDialog::finish(const QString &error)
{
    if (!error.isEmpty())
        m_status->setText(QStringLiteral("Проверка не пройдена: ") + error);
    else if (m_available)
        m_status->setText(QStringLiteral("Проверка завершена. Результат пробного кодирования показан на отдельной вкладке."));
    else
        m_status->setText(QStringLiteral("Проверка завершена."));
    m_refresh->setEnabled(true);
    m_gpu->setEnabled(true);
    emit finished();
}

void FFmpegDialog::done(int result)
{
    // Проверку ведёт ядро: при закрытии она отменяется, ждать её не нужно.
    if (!m_runId.isEmpty()) {
        m_connection->request("POST", QStringLiteral("/media/diagnostics/%1/cancel").arg(m_runId), QJsonValue(), {},
                              m_connection, [](const ApiResult &) {});
        m_runId.clear();
    }
    QDialog::done(result);
}

} // namespace dno
