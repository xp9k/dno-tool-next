#include "ui/about/aboutdialog.h"
#include "core/sessionuser.h"

#include "audio/xmmodule.h"
#include "core/coreconnection.h"
#include "ui/common/assets.h"
#include "ui/common/icons.h"
#include "ui/about/moduleplayer.h"
#include "ui/common/viewstate.h"
#include "ui/about/wavebackdrop.h"

#include <QDesktopServices>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

namespace dno {

namespace {

const QString MusicFile = QStringLiteral("music/about.xm");
const QString ViewStateId = QStringLiteral("about_dialog");

void openLink(const QString &link)
{
    sessionuser::openUrl(QUrl(link));
}

QString latestText(const QString &current)
{
    return QStringLiteral("<font color='green'>Установлена последняя версия (%1)</font>").arg(current.toHtmlEscaped());
}

} // namespace

AboutDialog::AboutDialog(CoreConnection *connection, QWidget *parent) : QDialog(parent), m_connection(connection)
{
    setWindowTitle(QStringLiteral("О программе"));
    setFixedSize(440, 330);

    std::shared_ptr<const xm::Module> module;
    if (std::optional<xm::Module> loaded = xm::load(assetPath(MusicFile)))
        module = std::make_shared<const xm::Module>(std::move(*loaded));
    if (module)
        m_music = new ModuleMusicPlayer(module, this);
    m_backdrop = new WaveBackdrop(this, m_music ? std::function<double()>([this] { return m_music->level(); })
                                                : std::function<double()>());
    m_backdrop->setGeometry(rect());
    m_backdrop->lower();

    auto *layout = new QVBoxLayout(this);
    auto *title = new QLabel(QStringLiteral("DNO Tool v%1").arg(QStringLiteral(DNO_CLIENT_VERSION)));
    title->setFont(QFont(QStringLiteral("Arial"), 16, QFont::Bold));
    title->setAlignment(Qt::AlignCenter);

    auto *description = new QLabel(QStringLiteral("Программа для управления парком машин под управлением семейства ОС Linux."));
    description->setAlignment(Qt::AlignCenter);
    description->setWordWrap(true);

    m_versionLabel = new QLabel(QStringLiteral("Проверка обновлений..."));
    m_versionLabel->setAlignment(Qt::AlignCenter);
    m_versionLabel->setWordWrap(true);
    m_versionLabel->setTextInteractionFlags(Qt::TextBrowserInteraction);
    m_versionLabel->setOpenExternalLinks(false);
    connect(m_versionLabel, &QLabel::linkActivated, this, &openLink);

    m_updateButton = new QPushButton;
    m_updateButton->setFixedHeight(32);
    connect(m_updateButton, &QPushButton::clicked, this, &AboutDialog::startUpdate);
    m_updateButton->hide();

    auto *author = new QLabel(QStringLiteral("Разработчик: <a href='https://t.me/x_p_9_k'>Yar</a>"));
    author->setAlignment(Qt::AlignCenter);
    author->setOpenExternalLinks(false);
    author->setCursor(Qt::PointingHandCursor);
    connect(author, &QLabel::linkActivated, this, &openLink);

    auto *link = new QLabel(QStringLiteral("<a href=\"https://wiki.dno-it.ru/\">wiki.dno-it.ru</a>"));
    link->setOpenExternalLinks(false);
    link->setAlignment(Qt::AlignCenter);
    link->setCursor(Qt::PointingHandCursor);
    connect(link, &QLabel::linkActivated, this, &openLink);

    layout->addWidget(title);
    layout->addWidget(description);
    layout->addWidget(m_versionLabel);
    layout->addWidget(m_updateButton);
    layout->addWidget(author);
    layout->addWidget(link);
    layout->addStretch(1);
    buildMusicRow(layout, module.get());

    connect(m_connection, &CoreConnection::eventReceived, this, &AboutDialog::onEvent);
    checkUpdates();
}

AboutDialog::~AboutDialog() = default;

void AboutDialog::buildMusicRow(QVBoxLayout *layout, const xm::Module *module)
{
    // Строка внизу: авторы музыки из файла модуля слева, кнопка звука справа.
    auto *row = new QHBoxLayout;
    row->setContentsMargins(0, 0, 0, 0);
    m_creditsLabel = new QLabel;
    m_muteButton = new QToolButton;
    m_muteButton->setAutoRaise(true);
    m_muteButton->setCheckable(true);
    m_muteButton->setIconSize(QSize(18, 18));
    m_muteButton->setCursor(Qt::PointingHandCursor);
    connect(m_muteButton, &QToolButton::toggled, this, [this](bool muted) {
        ViewState().set(ViewStateId, QStringLiteral("music_muted"), muted);
        applyMute(muted);
    });
    row->addWidget(m_creditsLabel, 1, Qt::AlignBottom);
    row->addWidget(m_muteButton, 0, Qt::AlignBottom);
    layout->addLayout(row);
    if (!module) {
        m_creditsLabel->hide();
        m_muteButton->hide();
        return;
    }
    const QStringList credits = module->credits();
    QFont font = m_creditsLabel->font();
    font.setPointSizeF(std::max(7.0, font.pointSizeF() - 1.0));
    m_creditsLabel->setFont(font);
    QPalette palette = m_creditsLabel->palette();
    palette.setColor(QPalette::WindowText, palette.color(QPalette::PlaceholderText));
    m_creditsLabel->setPalette(palette);
    m_creditsLabel->setText(QStringLiteral("♪ ") + credits.join(QStringLiteral(" · ")));
    m_creditsLabel->setToolTip(QStringLiteral("Музыка в окне (модуль XM):\n") + credits.join(QLatin1Char('\n')));
    m_creditsLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);

    const bool muted = ViewState().get(ViewStateId, QStringLiteral("music_muted"), false).toBool();
    {
        const QSignalBlocker blocker(m_muteButton);
        m_muteButton->setChecked(muted);
    }
    applyMute(muted);
}

void AboutDialog::applyMute(bool muted)
{
    const QString key = muted ? QStringLiteral("ve_mute") : QStringLiteral("ve_volume");
    m_muteButton->setIcon(icons::icon(key));
    m_muteButton->setProperty("dnoIconKey", key);
    m_muteButton->setToolTip(muted ? QStringLiteral("Включить музыку") : QStringLiteral("Выключить музыку"));
    if (!m_music)
        return;
    if (muted)
        m_music->stop();
    else if (isVisible())
        m_music->start();
}

void AboutDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    if (m_music && !m_muteButton->isChecked())
        m_music->start();
}

void AboutDialog::resizeEvent(QResizeEvent *event)
{
    QDialog::resizeEvent(event);
    if (m_backdrop)
        m_backdrop->setGeometry(rect());
}

void AboutDialog::done(int result)
{
    // Окно закрывается без ожидания сети: загрузку ядро отменяет и удаляет неполный файл.
    m_closed = true;
    if (m_downloading) {
        m_downloading = false;
        m_connection->request(QByteArrayLiteral("DELETE"), QStringLiteral("/updates/download"), {}, {}, nullptr,
                              [](const ApiResult &) {});
    }
    if (m_music)
        m_music->stop();
    m_backdrop->stop();
    QDialog::done(result);
}

void AboutDialog::checkUpdates()
{
    m_connection->get(QStringLiteral("/updates"), this, [this](const ApiResult &result) {
        // Ядро недоступно: молчание, как при недоступной сети.
        onCheckResult(result.ok ? result.object()
                                : QJsonObject{{QStringLiteral("current_version"), QStringLiteral(DNO_CLIENT_VERSION)},
                                              {QStringLiteral("error"), result.message}});
    });
}

void AboutDialog::onCheckResult(const QJsonObject &result)
{
    if (m_closed)
        return;
    m_checked = true;
    const QString current = result.value(QStringLiteral("current_version")).toString(QStringLiteral("?"));
    const QString latest = result.value(QStringLiteral("latest_version")).toString(QStringLiteral("?"));
    const QString fallback = result.value(QStringLiteral("fallback_url")).toString();
    const bool available = result.value(QStringLiteral("update_available")).toBool();
    if (!fallback.isEmpty() && !available) {
        // GitHub недоступен, есть резервная страница загрузки.
        m_versionLabel->setText(QStringLiteral("<font color='#1976D2'>Проверка обновлений на GitHub недоступна.<br>"
                                               "Проверьте обновления вручную: "
                                               "<a href='%1'>открыть страницу загрузки</a></font>")
                                    .arg(fallback.toHtmlEscaped()));
    } else if (result.value(QStringLiteral("error")).isString()) {
        // Тихий режим: недоступна и резервная страница.
        m_versionLabel->setText(latestText(current));
    } else if (available) {
        // Сборка для этой системы (у копии из пакета на МОС - пакет RPM) скачивается в «Загрузки».
        m_versionLabel->setText(QStringLiteral("<font color='red'>Доступна новая версия: %1 (текущая %2)</font>")
                                    .arg(latest.toHtmlEscaped(), current.toHtmlEscaped()));
        m_updateButton->setText(QStringLiteral("Обновить до v%1").arg(latest));
        m_updateButton->show();
    } else {
        m_versionLabel->setText(latestText(current));
    }
    emit checkFinished();
}

void AboutDialog::startUpdate()
{
    m_updateButton->hide();
    m_versionLabel->setText(QStringLiteral("Загрузка обновления..."));
    m_downloading = true;
    m_connection->request(QByteArrayLiteral("POST"), QStringLiteral("/updates/download"), QJsonObject(), {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok)
                                  onDownloadFinished(QJsonObject{{QStringLiteral("success"), false},
                                                                 {QStringLiteral("message"), result.message}});
                          });
}

void AboutDialog::onEvent(const QJsonObject &event)
{
    const QString type = event.value(QStringLiteral("type")).toString();
    if (!type.startsWith(QLatin1String("updates.")))
        return;
    const QJsonObject data = event.value(QStringLiteral("data")).toObject();
    if (data.value(QStringLiteral("client_id")).toString() != m_connection->clientId() || m_closed || !m_downloading)
        return;
    if (type == QLatin1String("updates.progress"))
        m_versionLabel->setText(data.value(QStringLiteral("text")).toString());
    else if (type == QLatin1String("updates.finished"))
        onDownloadFinished(data);
}

void AboutDialog::onDownloadFinished(const QJsonObject &data)
{
    m_downloading = false;
    if (m_closed)
        return;
    const QString message = data.value(QStringLiteral("message")).toString();
    if (data.value(QStringLiteral("success")).toBool()) {
        const QString folder = data.value(QStringLiteral("download_dir")).toString();
        const bool package = data.value(QStringLiteral("kind")).toString() == QLatin1String("rpm");
        if (!m_quiet) {
            QMessageBox::information(this, QStringLiteral("Обновление загружено"),
                                     package ? QStringLiteral("Пакет обновления сохранён в:\n%1\n\n"
                                                              "Установите его вместо текущей версии.")
                                                   .arg(folder)
                                             : QStringLiteral("Архив обновления сохранён в:\n%1\n\n"
                                                              "Распакуйте его и замените бинарный файл.")
                                                   .arg(folder));
        }
        m_versionLabel->setText(QStringLiteral("<font color='green'>Загружено v%1</font>")
                                    .arg(data.value(QStringLiteral("new_version")).toString().toHtmlEscaped()));
        m_updateButton->hide();
        if (!m_quiet)
            sessionuser::openUrl(QUrl::fromLocalFile(folder));
    } else {
        if (!m_quiet) {
            QMessageBox::critical(this, QStringLiteral("Ошибка обновления"),
                                  QStringLiteral("Не удалось загрузить обновление:\n%1")
                                      .arg(message.isEmpty() ? QStringLiteral("Unknown error") : message));
        }
        m_versionLabel->setText(QStringLiteral("<font color='red'>Ошибка обновления</font>"));
        m_updateButton->show();
        m_updateButton->setText(QStringLiteral("Повторить"));
    }
    emit downloadFinished(data.value(QStringLiteral("success")).toBool(), message);
}

} // namespace dno
