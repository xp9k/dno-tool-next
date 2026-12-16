#include "ui/vnc/transfertoast.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

namespace dno {

namespace {

// Русское склонение: 1 файл, 2 файла, 5 файлов.
QString plural(qint64 n, const QString &one, const QString &few, const QString &many)
{
    const qint64 mod100 = n % 100;
    const qint64 mod10 = n % 10;
    const QString &word = (mod10 == 1 && mod100 != 11)                                   ? one
                          : (mod10 >= 2 && mod10 <= 4 && (mod100 < 12 || mod100 > 14)) ? few
                                                                                       : many;
    return QStringLiteral("%1 %2").arg(n).arg(word);
}

QString lastName(const QString &path)
{
    return path.section(QLatin1Char('/'), -1);
}

} // namespace

QString formatTransferBytes(qint64 bytes)
{
    static const QStringList units{QStringLiteral("Б"), QStringLiteral("КиБ"), QStringLiteral("МиБ"),
                                   QStringLiteral("ГиБ"), QStringLiteral("ТиБ")};
    double value = double(qMax<qint64>(0, bytes));
    int unit = 0;
    while (value >= 1024 && unit < units.size() - 1) {
        value /= 1024;
        ++unit;
    }
    const QLocale locale(QLocale::Russian);
    const QString number = unit == 0 || value >= 100 ? locale.toString(qint64(value + 0.5))
                                                     : locale.toString(value, 'f', 1);
    return number + QLatin1Char(' ') + units.at(unit);
}

QString formatTransferCount(qint64 files, qint64 dirs)
{
    const QString fileText = plural(files, QStringLiteral("файл"), QStringLiteral("файла"), QStringLiteral("файлов"));
    if (!dirs)
        return fileText;
    const QString dirText = plural(dirs, QStringLiteral("папка"), QStringLiteral("папки"), QStringLiteral("папок"));
    return files ? QStringLiteral("%1 и %2").arg(fileText, dirText) : dirText;
}

TransferToast::TransferToast(QWidget *parent) : QFrame(parent)
{
    setObjectName(QStringLiteral("vncTransferToast"));
    setAttribute(Qt::WA_StyledBackground);
    setFixedWidth(340);
    m_title = new QLabel(this);
    m_title->setTextFormat(Qt::PlainText);
    QFont bold = m_title->font();
    bold.setBold(true);
    m_title->setFont(bold);
    m_close = new QToolButton(this);
    m_close->setObjectName(QStringLiteral("vncTransferClose"));
    m_close->setText(QStringLiteral("✕"));
    m_close->setAutoRaise(true);
    m_close->setCursor(Qt::ArrowCursor);
    m_detail = new QLabel(this);
    m_detail->setTextFormat(Qt::PlainText);
    m_detail->setWordWrap(true);
    m_progress = new QProgressBar(this);
    m_progress->setTextVisible(false);
    m_progress->setFixedHeight(6);
    m_bytes = new QLabel(this);
    m_bytes->setTextFormat(Qt::PlainText);
    m_action = new QPushButton(this);
    m_action->hide();

    auto *head = new QHBoxLayout;
    head->setContentsMargins(0, 0, 0, 0);
    head->addWidget(m_title, 1);
    head->addWidget(m_close, 0, Qt::AlignTop);
    auto *foot = new QHBoxLayout;
    foot->setContentsMargins(0, 0, 0, 0);
    foot->addWidget(m_bytes, 1);
    foot->addWidget(m_action);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 8, 8, 10);
    layout->setSpacing(4);
    layout->addLayout(head);
    layout->addWidget(m_detail);
    layout->addWidget(m_progress);
    layout->addLayout(foot);

    m_hide = new QTimer(this);
    m_hide->setSingleShot(true);
    connect(m_hide, &QTimer::timeout, this, [this] {
        hide();
        emit dismissed();
    });
    connect(m_close, &QToolButton::clicked, this, [this] {
        emit closeClicked(m_running);
        if (!m_running) {
            hide();
            emit dismissed();
        }
    });
    connect(m_action, &QPushButton::clicked, this, &TransferToast::actionClicked);
    setTone(QStringLiteral("busy"));
}

void TransferToast::setTone(const QString &state)
{
    // Тёмный полупрозрачный фон, как у плашки итога функций окна: изображение под ней любое.
    const QString border = state == QLatin1String("ok")      ? QStringLiteral("#3fb950")
                           : state == QLatin1String("error") ? QStringLiteral("#f85149")
                                                             : QStringLiteral("#8b949e");
    setStyleSheet(QStringLiteral("#vncTransferToast { background: rgba(20, 20, 20, 225); border: 1px solid %1;"
                                 " border-radius: 8px; }"
                                 " #vncTransferToast QLabel { color: white; background: transparent; }"
                                 " #vncTransferClose { color: white; border: none; padding: 0 4px; }"
                                 " #vncTransferClose:hover { color: #f85149; }"
                                 " #vncTransferToast QProgressBar { background: rgba(255, 255, 255, 40); border: none;"
                                 " border-radius: 3px; }"
                                 " #vncTransferToast QProgressBar::chunk { background: %2; border-radius: 3px; }")
                      .arg(border, state == QLatin1String("error") ? QStringLiteral("#f85149")
                                                                    : QStringLiteral("#58a6ff")));
}

void TransferToast::setTexts(const QString &title, const QString &detail, const QString &bytes)
{
    m_title->setText(title);
    m_detail->setText(detail);
    m_detail->setVisible(!detail.isEmpty());
    m_bytes->setText(bytes);
    m_bytes->setVisible(!bytes.isEmpty());
    adjustSize();
}

void TransferToast::setDetail(const QString &detail)
{
    m_detail->setText(detail);
    m_detail->setVisible(!detail.isEmpty());
    adjustSize();
}

QString TransferToast::title() const
{
    return m_title->text();
}

QString TransferToast::detail() const
{
    return m_detail->text();
}

QString TransferToast::bytes() const
{
    return m_bytes->text();
}

void TransferToast::showStatus(const vnc::TransferStatus &status)
{
    using vnc::TransferStatus;
    m_id = status.id;
    m_offer = false;
    m_running = !status.finished();
    m_action->hide();
    m_hide->stop();
    m_close->setToolTip(m_running ? QStringLiteral("Отменить передачу") : QStringLiteral("Закрыть"));
    const QString where = status.push ? QStringLiteral("на хост") : QStringLiteral("с хоста");
    const QString count = formatTransferCount(status.files, status.dirs);
    switch (status.state) {
    case TransferStatus::Preparing:
        setTone(QStringLiteral("busy"));
        m_progress->setRange(0, 0);
        m_progress->show();
        setTexts(QStringLiteral("Копирование %1").arg(where),
                 status.push ? QStringLiteral("Подготовка списка файлов...") : QStringLiteral("Ожидание ответа хоста..."),
                 {});
        break;
    case TransferStatus::Running: {
        setTone(QStringLiteral("busy"));
        m_progress->show();
        if (status.bytes > 0) {
            // Полоса в тысячных долях: байты не помещаются в int.
            m_progress->setRange(0, 1000);
            m_progress->setValue(int(qBound(qint64(0), status.done * 1000 / status.bytes, qint64(1000))));
        } else {
            m_progress->setRange(0, 0);
        }
        QString detail;
        if (status.fileIndex <= 0)
            detail = count;
        else if (status.files > 1)
            detail = QStringLiteral("Файл %1 из %2: %3").arg(status.fileIndex).arg(status.files).arg(lastName(status.name));
        else
            detail = lastName(status.name);
        setTexts(QStringLiteral("Копирование %1").arg(where), detail,
                 QStringLiteral("%1 из %2").arg(formatTransferBytes(status.done), formatTransferBytes(status.bytes)));
        m_detail->setToolTip(status.name);
        break;
    }
    case TransferStatus::Done:
        setTone(QStringLiteral("ok"));
        m_progress->setRange(0, 1000);
        m_progress->setValue(1000);
        m_progress->hide();
        setTexts(status.push ? QStringLiteral("Файлы переданы на хост") : QStringLiteral("Файлы скопированы с хоста"),
                 status.push ? QStringLiteral("%1, %2. Они в буфере обмена хоста: вставьте их (Ctrl+V) в нужную папку.")
                                   .arg(count, formatTransferBytes(status.bytes))
                             : QStringLiteral("%1, %2. Можно вставлять на этом компьютере.")
                                   .arg(count, formatTransferBytes(status.bytes)),
                 {});
        m_hide->start(HideAfterMs);
        break;
    case TransferStatus::Failed:
        setTone(QStringLiteral("error"));
        m_progress->hide();
        setTexts(status.push ? QStringLiteral("Не удалось передать файлы на хост")
                             : QStringLiteral("Не удалось скопировать файлы с хоста"),
                 status.error, {});
        break;
    case TransferStatus::Cancelled:
        setTone(QStringLiteral("busy"));
        m_progress->hide();
        setTexts(QStringLiteral("Копирование %1 отменено").arg(where), {}, {});
        m_hide->start(HideAfterMs);
        break;
    }
    show();
}

void TransferToast::showOffer(const vnc::FilesOffer &offer)
{
    m_id = 0;
    m_offer = true;
    m_running = false;
    m_hide->stop();
    setTone(QStringLiteral("busy"));
    m_progress->hide();
    m_close->setToolTip(QStringLiteral("Закрыть"));
    const QString what = offer.items == 1 && !offer.name.isEmpty()
                             ? QStringLiteral("«%1»: %2").arg(offer.name, formatTransferCount(offer.files, offer.dirs))
                             : formatTransferCount(offer.files, offer.dirs);
    m_action->setText(QStringLiteral("Скопировать"));
    m_action->show();
    setTexts(QStringLiteral("На хосте скопированы файлы"), what, formatTransferBytes(offer.bytes));
    show();
}

} // namespace dno
