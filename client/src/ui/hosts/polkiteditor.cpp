#include "ui/hosts/polkiteditor.h"

#include "core/coreconnection.h"
#include "ui/common/icons.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSortFilterProxyModel>
#include <QSplitter>
#include <QStandardItemModel>
#include <QTextEdit>
#include <QTimer>
#include <QTreeView>
#include <QVBoxLayout>

namespace dno {

namespace {

const QList<QPair<QString, QString>> &permissionKeys()
{
    static const QList<QPair<QString, QString>> keys{
        {QStringLiteral("allow_any"), QStringLiteral("allow_any (любой клиент)")},
        {QStringLiteral("allow_inactive"), QStringLiteral("allow_inactive (неактивная локальная сессия)")},
        {QStringLiteral("allow_active"), QStringLiteral("allow_active (активная локальная сессия)")},
    };
    return keys;
}

QLabel *plainLabel(const QString &text)
{
    auto *label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    return label;
}

} // namespace

PolkitEditorDialog::PolkitEditorDialog(CoreConnection *connection, const QString &iid, const QString &name, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_iid(iid)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Редактор политик Polkit - %1").arg(name));
    resize(900, 600);
    buildUi();
    // Подписи значений прав - из ядра (тот же список, что проверяет скрипт записи).
    m_connection->get(QStringLiteral("/polkit/permissions"), this, [this](const ApiResult &result) {
        for (const QJsonValue &value : result.object().value(QStringLiteral("values")).toArray())
            m_values.append({value.toArray().at(0).toString(), value.toArray().at(1).toString()});
        loadPolicies();
    });
}

void PolkitEditorDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    layout->setSpacing(6);
    layout->setContentsMargins(8, 8, 8, 8);
    auto *top = new QHBoxLayout;
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Фильтр по имени политики..."));
    m_search->setClearButtonEnabled(true);
    m_refresh = new QPushButton(QStringLiteral("Обновить"));
    m_refresh->setIcon(icons::icon(QStringLiteral("menu_refresh")));
    connect(m_refresh, &QPushButton::clicked, this, &PolkitEditorDialog::loadPolicies);
    top->addWidget(new QLabel(QStringLiteral("🔍 Поиск:")));
    top->addWidget(m_search, 1);
    top->addWidget(m_refresh);
    layout->addLayout(top);

    m_splitter = new QSplitter(Qt::Horizontal);
    auto *policyWidget = new QWidget;
    auto *policyLayout = new QVBoxLayout(policyWidget);
    policyLayout->setContentsMargins(0, 0, 0, 0);
    policyLayout->addWidget(new QLabel(QStringLiteral("<b>Политики</b>")));
    m_model = new QStandardItemModel(this);
    m_model->setHorizontalHeaderLabels({QStringLiteral("Политика")});
    m_proxy = new QSortFilterProxyModel(this);
    m_proxy->setSourceModel(m_model);
    m_proxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    m_proxy->setFilterKeyColumn(0);
    connect(m_search, &QLineEdit::textChanged, m_proxy, &QSortFilterProxyModel::setFilterFixedString);
    m_view = new QTreeView;
    m_view->setModel(m_proxy);
    m_view->setSortingEnabled(true);
    m_view->sortByColumn(0, Qt::AscendingOrder);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setSelectionMode(QAbstractItemView::SingleSelection);
    m_view->setUniformRowHeights(true);
    m_view->header()->setStretchLastSection(true);
    m_view->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    connect(m_view->selectionModel(), &QItemSelectionModel::currentChanged, this,
            [this](const QModelIndex &current) { onPolicySelected(current); });
    policyLayout->addWidget(m_view);
    m_splitter->addWidget(policyWidget);

    auto *right = new QWidget;
    auto *rightLayout = new QVBoxLayout(right);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(0);
    auto *rightSplitter = new QSplitter(Qt::Vertical);
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_detailContainer = new QWidget;
    m_detailLayout = new QVBoxLayout(m_detailContainer);
    m_detailLayout->setContentsMargins(4, 4, 4, 4);
    m_detailLayout->setSpacing(8);
    m_detailLayout->setAlignment(Qt::AlignTop);
    m_placeholder = new QLabel(QStringLiteral("Выберите политику из списка слева"));
    m_placeholder->setAlignment(Qt::AlignCenter);
    m_detailLayout->addWidget(m_placeholder);
    scroll->setWidget(m_detailContainer);
    rightSplitter->addWidget(scroll);
    // Команда использует тот же механизм записи, что и кнопка сохранения.
    auto *commandContainer = new QWidget;
    auto *commandLayout = new QVBoxLayout(commandContainer);
    commandLayout->setContentsMargins(0, 10, 0, 0);
    commandLayout->setSpacing(4);
    commandLayout->addWidget(new QLabel(QStringLiteral("Команда для выбранного действия (на хосте нужен python3):")));
    auto *commandRow = new QHBoxLayout;
    m_command = new QTextEdit;
    m_command->setReadOnly(true);
    m_command->setPlaceholderText(QStringLiteral("Измените права доступа для формирования команды"));
    commandRow->addWidget(m_command, 1);
    m_copy = new QPushButton(QStringLiteral("📋"));
    m_copy->setToolTip(QStringLiteral("Копировать команду в буфер обмена"));
    m_copy->setFixedWidth(36);
    m_copyTimer = new QTimer(this);
    m_copyTimer->setSingleShot(true);
    connect(m_copyTimer, &QTimer::timeout, this, [this] { m_copy->setText(QStringLiteral("📋")); });
    connect(m_copy, &QPushButton::clicked, this, [this] {
        if (m_command->toPlainText().isEmpty())
            return;
        QApplication::clipboard()->setText(m_command->toPlainText());
        m_copy->setText(QStringLiteral("✓"));
        m_copyTimer->start(1200);
    });
    commandRow->addWidget(m_copy);
    commandLayout->addLayout(commandRow);
    rightSplitter->addWidget(commandContainer);
    rightSplitter->setStretchFactor(0, 1);
    rightSplitter->setStretchFactor(1, 0);
    rightSplitter->setSizes({500, 120});
    rightLayout->addWidget(rightSplitter);
    m_splitter->addWidget(right);
    m_splitter->setSizes({380, 720});
    m_splitter->setStretchFactor(0, 1);
    m_splitter->setStretchFactor(1, 2);
    layout->addWidget(m_splitter, 1);

    auto *bottom = new QHBoxLayout;
    m_progress = new QProgressBar;
    m_progress->setRange(0, 100);
    m_progress->setFixedWidth(200);
    m_progress->setTextVisible(false);
    m_progress->setVisible(false);
    bottom->addWidget(m_progress);
    m_status = new QLabel;
    m_status->setMinimumWidth(200);
    m_status->setWordWrap(true);
    bottom->addWidget(m_status, 1);
    m_save = new QPushButton(QStringLiteral("Сохранить"));
    m_save->setIcon(icons::icon(QStringLiteral("menu_save")));
    connect(m_save, &QPushButton::clicked, this, &PolkitEditorDialog::saveCurrentPolicy);
    m_save->setMinimumHeight(28);
    m_save->setVisible(false);
    bottom->addWidget(m_save);
    auto *box = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);
    bottom->addWidget(box);
    layout->addLayout(bottom);
    auto *notice = new QLabel(QStringLiteral(
        "Редактируются значения defaults в пакетных .policy. Обновление пакета может их заменить. Правила .rules могут менять "
        "итоговое решение Polkit. При записи создаётся резервная копия."));
    notice->setWordWrap(true);
    layout->addWidget(notice);
}

void PolkitEditorDialog::clearDetails()
{
    while (QLayoutItem *item = m_detailLayout->takeAt(0)) {
        if (QWidget *widget = item->widget(); widget && widget != m_placeholder)
            widget->deleteLater();
        delete item;
    }
    m_detailLayout->setSpacing(8);
    m_combos.clear();
}

void PolkitEditorDialog::showDetails(const QString &actionId)
{
    const QJsonObject data = m_policies.value(actionId).toObject();
    m_current = actionId;
    clearDetails();
    m_placeholder->setVisible(false);
    auto *title = new QLabel(QStringLiteral("<h3>%1</h3>").arg(actionId.toHtmlEscaped()));
    title->setWordWrap(true);
    m_detailLayout->addWidget(title);
    const QString description = data.value(QStringLiteral("description")).toString();
    const QString message = data.value(QStringLiteral("message")).toString();
    if (!description.isEmpty()) {
        auto *label = new QLabel(QStringLiteral("<b>Описание:</b> %1").arg(description.toHtmlEscaped()));
        label->setWordWrap(true);
        m_detailLayout->addWidget(label);
    }
    if (!message.isEmpty()) {
        auto *label = new QLabel(QStringLiteral("<b>Сообщение:</b> %1").arg(message.toHtmlEscaped()));
        label->setWordWrap(true);
        m_detailLayout->addWidget(label);
    }
    auto *id = new QLabel(QStringLiteral("<b>Идентификатор:</b> <code>%1</code>").arg(actionId.toHtmlEscaped()));
    id->setWordWrap(true);
    m_detailLayout->addWidget(id);
    const QString vendor = data.value(QStringLiteral("vendor")).toString();
    const QString vendorUrl = data.value(QStringLiteral("vendor_url")).toString();
    if (!vendor.isEmpty() || !vendorUrl.isEmpty()) {
        auto *info = new QGroupBox(QStringLiteral("Информация"));
        auto *form = new QFormLayout(info);
        if (!vendor.isEmpty())
            form->addRow(QStringLiteral("Поставщик:"), plainLabel(vendor));
        if (!vendorUrl.isEmpty()) {
            QLabel *url = plainLabel(vendorUrl);
            url->setTextInteractionFlags(Qt::TextSelectableByMouse);
            form->addRow(QStringLiteral("URL:"), url);
        }
        m_detailLayout->addWidget(info);
    }
    QLabel *source = plainLabel(QStringLiteral("Файл: %1").arg(data.value(QStringLiteral("_source_file")).toString()));
    source->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_detailLayout->addWidget(source);
    const QJsonObject defaults = m_drafts.contains(actionId) ? m_drafts.value(actionId) : data.value(QStringLiteral("defaults")).toObject();
    auto *permissions = new QGroupBox(QStringLiteral("Права доступа"));
    auto *form = new QFormLayout(permissions);
    form->setSpacing(8);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    for (const auto &[key, label] : permissionKeys()) {
        auto *combo = new QComboBox;
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setMinimumContentsLength(20);
        combo->addItem(QStringLiteral("Не задано в XML"), QVariant());
        for (const auto &[value, display] : std::as_const(m_values))
            combo->addItem(display, value);
        if (defaults.contains(key)) {
            const QString current = defaults.value(key).toString();
            int index = combo->findData(current);
            if (index < 0) {
                combo->addItem(current, current);
                index = combo->count() - 1;
            }
            combo->setCurrentIndex(index);
        }
        m_combos.insert(key, combo);
        form->addRow(label, combo);
    }
    m_detailLayout->addWidget(permissions);
    const QJsonObject annotations = data.value(QStringLiteral("annotations")).toObject();
    if (!annotations.isEmpty()) {
        auto *group = new QGroupBox(QStringLiteral("Аннотации"));
        auto *annotationForm = new QFormLayout(group);
        for (auto it = annotations.begin(); it != annotations.end(); ++it) {
            auto *key = new QLabel(it.key());
            key->setTextFormat(Qt::PlainText);
            annotationForm->addRow(key, plainLabel(it.value().toString()));
        }
        m_detailLayout->addWidget(group);
    }
    m_save->setVisible(true);
    for (QComboBox *combo : std::as_const(m_combos))
        connect(combo, &QComboBox::currentIndexChanged, this, &PolkitEditorDialog::updateCommand);
    updateCommand();
}

QJsonObject PolkitEditorDialog::currentDefaults() const
{
    QJsonObject defaults;
    for (auto it = m_combos.cbegin(); it != m_combos.cend(); ++it) {
        const QVariant value = it.value()->currentData();
        if (value.isValid() && !value.isNull())
            defaults.insert(it.key(), value.toString());
    }
    return defaults;
}

void PolkitEditorDialog::updateCommand()
{
    if (m_policies.contains(m_current)) {
        const QJsonObject defaults = currentDefaults();
        if (defaults != m_policies.value(m_current).toObject().value(QStringLiteral("defaults")).toObject())
            m_drafts.insert(m_current, defaults);
        else
            m_drafts.remove(m_current);
    }
    if (!m_drafts.contains(m_current)) {
        m_command->clear();
        syncBusy();
        return;
    }
    const QJsonObject data = m_policies.value(m_current).toObject();
    const QString action = m_current;
    m_connection->request("POST", QStringLiteral("/polkit/command"),
                          QJsonObject{{QStringLiteral("source_file"), data.value(QStringLiteral("_source_file"))},
                                      {QStringLiteral("action"), action},
                                      {QStringLiteral("defaults"), m_drafts.value(action)},
                                      {QStringLiteral("expected"), data.value(QStringLiteral("defaults"))}},
                          {}, this, [this, action](const ApiResult &result) {
                              if (result.ok && action == m_current && m_drafts.contains(action))
                                  m_command->setPlainText(result.object().value(QStringLiteral("command")).toString());
                              syncBusy();
                          });
    syncBusy();
}

void PolkitEditorDialog::syncBusy()
{
    const bool busy = m_loading || !m_savingAction.isEmpty() || m_closing;
    m_refresh->setEnabled(!busy);
    m_splitter->setEnabled(!busy);
    m_search->setEnabled(!busy);
    m_save->setEnabled(!busy && m_drafts.contains(m_current));
    m_copy->setEnabled(!busy && !m_command->toPlainText().isEmpty());
    m_save->setText(!m_savingAction.isEmpty() ? QStringLiteral("Сохранение...") : QStringLiteral("Сохранить"));
}

bool PolkitEditorDialog::confirmDiscard(const QString &ignored)
{
    int count = 0;
    for (auto it = m_drafts.cbegin(); it != m_drafts.cend(); ++it)
        count += it.key() != ignored;
    if (!count)
        return true;
    return QMessageBox::warning(this, QStringLiteral("Несохранённые изменения"),
                                QStringLiteral("Есть изменения в %1 политик(ах). Отбросить их?").arg(count),
                                QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Cancel)
           == QMessageBox::Discard;
}

void PolkitEditorDialog::loadPolicies()
{
    if (m_loading || !m_savingAction.isEmpty() || m_closing || !confirmDiscard())
        return;
    m_drafts.clear();
    m_policies = {};
    m_current.clear();
    m_progress->setValue(0);
    m_progress->setVisible(true);
    m_status->setText(QStringLiteral("Подключение..."));
    m_model->clear();
    m_model->setHorizontalHeaderLabels({QStringLiteral("Политика")});
    clearDetails();
    m_detailLayout->addWidget(m_placeholder);
    m_placeholder->setVisible(true);
    m_save->setVisible(false);
    m_command->clear();
    m_loading = true;
    m_loadId.clear();
    syncBusy();
    m_connection->request("POST", QStringLiteral("/hosts/%1/polkit/load").arg(m_iid), QJsonObject(), {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  m_loading = false;
                                  m_progress->setVisible(false);
                                  m_status->setText(QStringLiteral("Политик: 0. Есть ошибки загрузки"));
                                  syncBusy();
                                  QMessageBox::critical(this, QStringLiteral("Ошибка загрузки"), result.message);
                                  return;
                              }
                              if (m_loadId.isEmpty())
                                  m_loadId = result.object().value(QStringLiteral("load_id")).toString();
                          });
}

void PolkitEditorDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (!m_loading || data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
        return;
    const QString loadId = data.value(QStringLiteral("load_id")).toString();
    if (m_loadId.isEmpty())
        m_loadId = loadId;  // событие пришло раньше ответа на запуск
    if (loadId != m_loadId)
        return;
    if (type == QLatin1String("polkit.progress")) {
        m_progress->setValue(data.value(QStringLiteral("percent")).toInt());
        m_status->setText(data.value(QStringLiteral("message")).toString());
    } else if (type == QLatin1String("polkit.loaded")) {
        m_loading = false;
        m_progress->setVisible(false);
        m_policies = data.value(QStringLiteral("policies")).toObject();
        populateList();
        const QString warning = data.value(QStringLiteral("warning")).toString();
        m_status->setText(QStringLiteral("Политик: %1").arg(m_policies.size())
                          + (warning.isEmpty() ? QString() : QStringLiteral(". Есть ошибки загрузки")));
        syncBusy();
        emit loaded();
        if (!warning.isEmpty()) {
            if (!m_policies.isEmpty())
                QMessageBox::warning(this, QStringLiteral("Часть политик не загружена"), warning);
            else
                QMessageBox::critical(this, QStringLiteral("Ошибка загрузки"), warning);
        }
        finishClose();
    }
}

void PolkitEditorDialog::populateList()
{
    m_model->clear();
    m_model->setHorizontalHeaderLabels({QStringLiteral("Политика")});
    const QIcon icon = icons::icon(QStringLiteral("menu_polkit"));
    QStringList ids = m_policies.keys();
    std::sort(ids.begin(), ids.end());
    for (const QString &actionId : std::as_const(ids)) {
        auto *item = new QStandardItem(icon, actionId);
        item->setData(actionId, Qt::UserRole);
        item->setEditable(false);
        item->setToolTip(m_policies.value(actionId).toObject().value(QStringLiteral("description")).toString());
        m_model->appendRow(item);
    }
}

void PolkitEditorDialog::onPolicySelected(const QModelIndex &current)
{
    if (!current.isValid())
        return;
    const QString actionId = m_proxy->mapToSource(current).data(Qt::UserRole).toString();
    if (m_policies.contains(actionId) && actionId != m_current)
        showDetails(actionId);
}

bool PolkitEditorDialog::selectAction(const QString &actionId)
{
    for (int row = 0; row < m_proxy->rowCount(); ++row) {
        const QModelIndex index = m_proxy->index(row, 0);
        if (index.data(Qt::UserRole).toString() == actionId) {
            m_view->setCurrentIndex(index);
            return true;
        }
    }
    return false;
}

void PolkitEditorDialog::saveCurrentPolicy()
{
    const QString action = m_current;
    if (!m_drafts.contains(action) || m_loading || !m_savingAction.isEmpty() || m_closing)
        return;
    const QJsonObject data = m_policies.value(action).toObject();
    const QJsonObject defaults = m_drafts.value(action);
    m_status->setText(QStringLiteral("Сохранение политики %1...").arg(action));
    m_savingAction = action;
    syncBusy();
    m_connection->request("POST", QStringLiteral("/hosts/%1/polkit/save").arg(m_iid),
                          QJsonObject{{QStringLiteral("action"), action},
                                      {QStringLiteral("source_file"), data.value(QStringLiteral("_source_file"))},
                                      {QStringLiteral("defaults"), defaults},
                                      {QStringLiteral("expected"), data.value(QStringLiteral("defaults"))}},
                          {}, this, [this, action, data, defaults](const ApiResult &result) {
                              m_savingAction.clear();
                              const bool ok = result.ok && result.object().value(QStringLiteral("ok")).toBool();
                              const QString message = result.ok ? result.object().value(QStringLiteral("message")).toString() : result.message;
                              if (ok) {
                                  QJsonObject updated = data;
                                  updated.insert(QStringLiteral("defaults"), defaults);
                                  m_policies.insert(action, updated);
                                  m_drafts.remove(action);
                                  if (!m_closing) {
                                      if (action == m_current) {
                                          m_current.clear();
                                          showDetails(action);
                                      }
                                      m_status->setText(message);
                                  }
                              } else {
                                  // Ошибка записи отменяет отложенное закрытие: черновик не теряется.
                                  m_closing = false;
                                  m_status->setText(QStringLiteral("Ошибка: %1").arg(message));
                              }
                              syncBusy();
                              emit saved(ok, message);
                              if (ok && !m_closing)
                                  QMessageBox::information(this, QStringLiteral("Успешно"), message);
                              else if (!ok)
                                  QMessageBox::critical(this, QStringLiteral("Ошибка сохранения"), message);
                              finishClose();
                          });
}

void PolkitEditorDialog::done(int result)
{
    if (!m_closing) {
        if (!confirmDiscard(m_savingAction))
            return;
        m_closing = true;
        m_closeResult = result;
        m_copyTimer->stop();
        if (m_loading) {
            // Чтение отменяет ядро, окно его не ждёт.
            if (!m_loadId.isEmpty())
                m_connection->request("POST", QStringLiteral("/polkit/%1/cancel").arg(m_loadId), QJsonObject(), {}, m_connection,
                                      [](const ApiResult &) {});
            m_loading = false;
        }
        if (!m_savingAction.isEmpty())
            m_status->setText(QStringLiteral("Ожидание завершения операции перед закрытием..."));
        syncBusy();
    }
    finishClose();
}

void PolkitEditorDialog::finishClose()
{
    // Запись не прерывается: окно закрывается после ответа на неё.
    if (m_closing && m_savingAction.isEmpty()) {
        QDialog::done(m_closeResult);
        deleteLater();
    }
}

} // namespace dno
