#include "ui/settings/recoverytab.h"
#include "ui/common/hintlabel.h"
#include "ui/settings/tlskeybox.h"

#include "core/coreconnection.h"

#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

namespace dno {

namespace {

// Порт приёма по умолчанию (как у ядра).
constexpr int DefaultPort = 8810;

} // namespace

RecoveryTab::RecoveryTab(CoreConnection *connection, QWidget *parent) : QWidget(parent), m_connection(connection)
{
    const bool editable = connection->canManageMachine();
    // Группы не сжимаются под высоту окна (крупный шрифт, маленький экран), а прокручиваются; строка итога - под ними.
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget;
    auto *layout = new QVBoxLayout(content);

    auto *images = new QGroupBox(QStringLiteral("Хранилище образов"));
    auto *imagesLayout = new QVBoxLayout(images);
    auto *folders = new QFormLayout;
    folders->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    const auto folderRow = [this, folders, editable](const QString &label, const QString &title, const char *name) {
        auto *edit = new QLineEdit;
        edit->setObjectName(QLatin1String(name));
        edit->setReadOnly(!editable);
        auto *browse = new QPushButton(QStringLiteral("Обзор…"));
        browse->setEnabled(editable);
        auto *row = new QHBoxLayout;
        row->addWidget(edit, 1);
        row->addWidget(browse);
        folders->addRow(label, row);
        connect(browse, &QPushButton::clicked, this, [this, edit, title] {
            const QString dir = QFileDialog::getExistingDirectory(
                this, title, edit->text().isEmpty() ? edit->placeholderText() : edit->text());
            if (!dir.isEmpty())
                edit->setText(QDir::toNativeSeparators(dir));
        });
        return edit;
    };
    m_imageDir = folderRow(QStringLiteral("Образы разделов и дисков:"), QStringLiteral("Папка хранилища образов"),
                           "imageStoreDir");
    m_isoDir = folderRow(QStringLiteral("Образы ISO:"), QStringLiteral("Папка образов ISO"), "isoStoreDir");
    imagesLayout->addLayout(folders);
    m_imageNote = new HintLabel(QString());
    imagesLayout->addWidget(m_imageNote);
    auto *saveFoldersButton = new QPushButton(QStringLiteral("Сохранить папки"));
    saveFoldersButton->setEnabled(editable);
    auto *foldersButtons = new QHBoxLayout;
    foldersButtons->addStretch(1);
    foldersButtons->addWidget(saveFoldersButton);
    imagesLayout->addLayout(foldersButtons);
    layout->addWidget(images);

    auto *listen = new QGroupBox(QStringLiteral("Подключения DNO Recovery"));
    auto *listenLayout = new QVBoxLayout(listen);
    auto *listenRow = new QHBoxLayout;
    m_listen = new QCheckBox(QStringLiteral("Принимать подключения"));
    m_listen->setObjectName(QStringLiteral("recoveryListen"));
    m_listen->setEnabled(editable);
    listenRow->addWidget(m_listen);
    listenRow->addSpacing(16);
    m_port = new QSpinBox;
    m_port->setObjectName(QStringLiteral("recoveryPort"));
    m_port->setRange(1, 65535);
    m_port->setValue(DefaultPort);
    m_port->setEnabled(editable);
    m_port->setMaximumWidth(120);
    auto *portLabel = new QLabel(QStringLiteral("Порт:"));
    portLabel->setBuddy(m_port);
    listenRow->addWidget(portLabel);
    listenRow->addWidget(m_port);
    listenRow->addStretch(1);
    auto *saveListenerButton = new QPushButton(QStringLiteral("Сохранить приём"));
    saveListenerButton->setEnabled(editable);
    listenRow->addWidget(saveListenerButton);
    listenLayout->addLayout(listenRow);
    auto *form = new QFormLayout;
    m_listenState = new QLabel;
    m_listenState->setWordWrap(true);
    form->addRow(QStringLiteral("Состояние:"), m_listenState);
    listenLayout->addLayout(form);
    listenLayout->addWidget(new HintLabel(QStringLiteral(
        "Recovery, загруженный на хосте вручную, сам подключается к ядру по адресу и порту из своего профиля и "
        "берёт образы из хранилища. Порт должен совпадать с портом профиля: после смены обновите профиль массовой "
        "установкой.")));
    layout->addWidget(listen);

    m_tlsKey = new TlsKeyBox(connection);
    connect(m_tlsKey, &TlsKeyBox::status, this, &RecoveryTab::showStatus);
    layout->addWidget(m_tlsKey);

    layout->addStretch(1);
    scroll->setWidget(content);
    // Фон вкладки, а не окна: у страницы вкладок в темах он свой.
    scroll->viewport()->setAutoFillBackground(false);
    content->setAutoFillBackground(false);
    outer->addWidget(scroll, 1);

    m_status = new QLabel;
    m_status->setWordWrap(true);
    m_status->setContentsMargins(12, 0, 12, 8);
    m_status->hide();
    outer->addWidget(m_status);

    connect(saveFoldersButton, &QPushButton::clicked, this, &RecoveryTab::saveFolders);
    connect(saveListenerButton, &QPushButton::clicked, this, &RecoveryTab::saveListener);
    // Окно могли открыть до подключения к ядру: данные читаются заново, когда связь появилась.
    connect(connection, &CoreConnection::stateChanged, this, [this] {
        if (m_connection->isConnected())
            reload();
    });
    reload();
}

void RecoveryTab::reload()
{
    m_tlsKey->reload();
    m_connection->get(QStringLiteral("/settings"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        const QJsonObject images = result.object().value(QStringLiteral("images")).toObject();
        m_imageDir->setText(images.value(QStringLiteral("directory")).toString());
        m_isoDir->setText(images.value(QStringLiteral("iso_directory")).toString());
    });
    m_connection->get(QStringLiteral("/partitions/agents"), this, [this](const ApiResult &result) {
        if (result.ok)
            showListener(result.object().value(QStringLiteral("listener")).toObject());
    });
    m_connection->request("GET", QStringLiteral("/clone/images/store"), QJsonValue(),
                          {{QStringLiteral("items"), QStringLiteral("false")}}, this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        const QString dir = QDir::toNativeSeparators(result.object().value(QStringLiteral("directory")).toString());
        if (m_imageDir->text().isEmpty())
            m_imageDir->setPlaceholderText(dir);
        m_isoDir->setPlaceholderText(
            QDir::toNativeSeparators(result.object().value(QStringLiteral("iso_directory")).toString()));
        m_imageNote->setText(QStringLiteral(
            "Сейчас образы лежат в %1. Пустое поле - папка по умолчанию (images в каталоге данных ядра, для ISO - "
            "вложенная папка iso). Сюда сохраняют образы окна программы и консоль Recovery; из этих папок консоль "
            "берёт образы для восстановления и установки.%2")
                                 .arg(dir, m_connection->canManageMachine()
                                               ? QString()
                                               : QStringLiteral(" Менять папки может только администратор.")));
    });
}

void RecoveryTab::saveFolders()
{
    const QJsonObject body{{QStringLiteral("images"),
                            QJsonObject{{QStringLiteral("directory"), m_imageDir->text().trimmed()},
                                        {QStringLiteral("iso_directory"), m_isoDir->text().trimmed()}}}};
    m_connection->request("PATCH", QStringLiteral("/settings"), body, {}, this, [this](const ApiResult &result) {
        showStatus(result.ok ? QStringLiteral("Папки образов сохранены") : result.message, !result.ok);
        if (result.ok)
            reload();
    });
}

void RecoveryTab::showListener(const QJsonObject &listener)
{
    if (listener.isEmpty()) {
        m_listenState->setText(QStringLiteral("Ядро не сообщило состояние приёма."));
        return;
    }
    m_listen->setChecked(listener.value(QStringLiteral("enabled")).toBool(true));
    m_port->setValue(listener.value(QStringLiteral("listen_port")).toInt(DefaultPort));
    QString state;
    if (listener.value(QStringLiteral("running")).toBool())
        state = QStringLiteral("Принимает подключения на порту %1.").arg(listener.value(QStringLiteral("port")).toInt());
    else if (!listener.value(QStringLiteral("error")).toString().isEmpty())
        state = listener.value(QStringLiteral("error")).toString();
    else
        state = QStringLiteral("Не принимает подключения.");
    const int suggested = listener.value(QStringLiteral("suggested_port")).toInt();
    if (suggested > 0)
        state += QStringLiteral(" Свободен порт %1.").arg(suggested);
    if (!m_connection->canManageMachine())
        state += QStringLiteral(" Менять приём может только администратор.");
    m_listenState->setText(state);
}

void RecoveryTab::saveListener()
{
    const QJsonObject body{{QStringLiteral("recovery"),
                            QJsonObject{{QStringLiteral("listen_enabled"), m_listen->isChecked()},
                                        {QStringLiteral("listen_port"), m_port->value()}}}};
    m_connection->request("PATCH", QStringLiteral("/settings"), body, {}, this, [this](const ApiResult &result) {
        showStatus(result.ok ? QStringLiteral("Приём подключений DNO Recovery сохранён") : result.message, !result.ok);
        if (!result.ok)
            return;
        // Слушатель перезапускается в фоне: состояние читается чуть позже.
        QTimer::singleShot(1500, this, [this] {
            m_connection->get(QStringLiteral("/partitions/agents"), this, [this](const ApiResult &state) {
                if (state.ok)
                    showListener(state.object().value(QStringLiteral("listener")).toObject());
            });
        });
    });
}

void RecoveryTab::showStatus(const QString &text, bool error)
{
    m_status->setStyleSheet(error ? QStringLiteral("color: #d9534f;") : QString());
    m_status->setText(text);
    m_status->setVisible(!text.isEmpty());
}

} // namespace dno
