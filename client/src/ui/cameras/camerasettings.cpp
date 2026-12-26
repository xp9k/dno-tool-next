#include "ui/cameras/camerasettings.h"
#include "ui/common/combodelegate.h"
#include "ui/common/clientsettings.h"
#include "ui/cameras/camerapreview.h"

#include "ui/common/coredata.h"
#include "core/coreconnection.h"
#include "ui/common/hintlabel.h"
#include "ui/common/icons.h"
#include "ui/scanner/ipscanner.h"

#include <QApplication>
#include <QComboBox>
#include <QPointer>
#include <QThread>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QRegularExpression>
#include <QStandardItemModel>
#include <QScrollArea>
#include <QSet>
#include <QSlider>
#include <QSpinBox>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>

namespace dno {

namespace {

enum Column { ColAddr, ColCam, ColIp, ColCredential };
constexpr int CameraIidRole = Qt::UserRole + 1;
constexpr int CredentialRole = Qt::UserRole + 2;
// Ключ строки на время поиска потоков: по нему приходит итог камеры.
constexpr int DiscoverKeyRole = Qt::UserRole + 3;
const QString CredentialDefaultLabel = QStringLiteral("(по умолчанию)");
const QString CredentialNoneLabel = QStringLiteral("(без авторизации)");
const QString CredentialsRequired = QStringLiteral(
    "Заполните данные для входа камеры: выбранные данные для входа не найдены. Выберите или создайте их в "
    "настройках камер (вкладка «Подключение»).");
constexpr int DefaultPingInterval = 20;

QString credentialsNotice(int count)
{
    if (count <= 0)
        return {};
    return QStringLiteral("Заполните данные для входа камер (не прошли проверку: %1): выбранные данные для входа не "
                          "найдены. Выберите или создайте их в настройках камер (вкладка «Подключение», колонка "
                          "«Авторизация»).")
        .arg(count);
}

QString credentialLabel(const QJsonObject &item)
{
    return CoreData::credentialLabel(item, QStringLiteral("(без имени)"));
}

QString newIid()
{
    return QUuid::createUuid().toString(QUuid::Id128);
}

const QString OutputHint = QStringLiteral("Каталог записи. Пусто = домашняя папка. Доступны те же подстановки, что в шаблоне пути.");
const QString PathMaskHint = QStringLiteral(
    "Шаблон пути и каталога. Единые подстановки:\n"
    "  %addr% - адрес, %cabinet% - кабинет, %camera% - имя камеры,\n"
    "  %year% - год, %month% - месяц, %day% - день,\n"
    "  %hour% - час, %min% - минуты, %sec% - секунды.\n"
    "Значения адреса, кабинета и камеры очищаются от недопустимых символов.\n"
    "Путь должен оставаться внутри каталога записи. Пусто = адрес/год/месяц/день/кабинет.");
const QString FileMaskHint = QStringLiteral(
    "Шаблон имени файла. Те же подстановки, что в шаблоне пути,\n"
    "плюс формат даты/времени strftime. Например: %camera%_%Y-%m-%d_%H-%M-%S\n"
    "Расширение .mkv добавляется автоматически. К имени добавляется уникальный суффикс для защиты от перезаписи. "
    "Пусто = имя камеры и дата/время. Разделители каталогов в имени запрещены.");

const QHash<QString, QString> &settingHints()
{
    static const QHash<QString, QString> hints = {
        {QStringLiteral("network_timeout"),
         QStringLiteral("Сколько секунд ждать сетевых операций RTSP при записи и проверке потока. Увеличьте при "
                        "медленной сети; при большом значении сбой обнаруживается позже.")},
        {QStringLiteral("stale_timeout"),
         QStringLiteral("Сколько секунд запись может оставаться без прогресса. По истечении этого времени зависшая "
                        "запись останавливается и выполняется переподключение.")},
        {QStringLiteral("record_crf"),
         QStringLiteral("Качество при перекодировании видео: чем меньше число, тем лучше качество и больше файл. 23 - "
                        "обычное значение. Для записи «Из потока» не используется.")},
        {QStringLiteral("record_gop"),
         QStringLiteral("Интервал между ключевыми кадрами, в секундах. Меньше - точнее перемотка и быстрее "
                        "восстановление после обрыва, но файл больше.")},
        {QStringLiteral("record_max_fps"),
         QStringLiteral("Потолок частоты кадров при перекодировании. Лишние кадры отбрасываются, что снижает нагрузку и "
                        "размер файла. «Как в потоке» - без ограничения.")},
        {QStringLiteral("record_video_bitrate"),
         QStringLiteral("Целевой битрейт видео, кбит/с. «По CRF» - качество задаётся ползунком CRF, размер файла "
                        "зависит от сцены. Фиксированный битрейт даёт предсказуемый размер.")},
        {QStringLiteral("record_audio_bitrate"),
         QStringLiteral("Битрейт звука для AAC и Opus, кбит/с. Для PCM и FLAC не используется.")},
        {QStringLiteral("reconnect_grace"),
         QStringLiteral("Сколько секунд при обрыве потока переподключаться и продолжать запись в тот же файл. Если связь "
                        "не вернулась за это время, файл закрывается и запись продолжается в новом. 0 отключает такое "
                        "переподключение.")},
        {QStringLiteral("offline_failures"),
         QStringLiteral("Сколько последовательных неудачных проверок доступности нужно для статуса «Оффлайн». Успешная "
                        "проверка сбрасывает счётчик. Большее значение сглаживает краткие сбои, но задерживает смену "
                        "статуса.")},
        {QStringLiteral("retry_max"),
         QStringLiteral("Верхний предел паузы между повторными подключениями, в секундах. После временного сбоя пауза "
                        "постепенно увеличивается до этого значения. Это не количество попыток.")},
        {QStringLiteral("max_simultaneous"),
         QStringLiteral("Максимальное число одновременно запущенных записей всех камер. Камеры, ожидающие "
                        "переподключения, тоже занимают место. При достижении лимита новую запись запустить нельзя.")},
        {QStringLiteral("segment_minutes"),
         QStringLiteral("Через сколько минут закрыть текущий файл и продолжить запись в новом. 0 отключает деление по "
                        "времени. Если задан и размер части, новая часть начинается при достижении любого из двух "
                        "лимитов.")},
        {QStringLiteral("segment_mb"),
         QStringLiteral("При каком размере текущего файла начинать новую часть, в МиБ (1 МиБ = 1 048 576 байт). 0 "
                        "отключает деление по размеру. Размер проверяется периодически, поэтому файл может немного "
                        "превысить лимит.")},
    };
    return hints;
}

void selectData(QComboBox *combo, const QJsonValue &value)
{
    const int index = combo->findData(value.toVariant());
    if (index >= 0)
        combo->setCurrentIndex(index);
}

int fieldValue(QWidget *widget)
{
    if (auto *spin = qobject_cast<QSpinBox *>(widget))
        return spin->value();
    if (auto *slider = qobject_cast<LabeledSlider *>(widget))
        return slider->value();
    return 0;
}

} // namespace

// --- Данные для входа камер ---------------------------------------------------------------

CameraCredentialSource::CameraCredentialSource(CoreConnection *connection, QObject *parent)
    : CredentialSource(parent), m_connection(connection)
{
}

void CameraCredentialSource::setCredentials(const QJsonObject &set)
{
    m_items = set.value(QStringLiteral("items")).toArray();
    m_defaultIid = set.value(QStringLiteral("default_iid")).toString();
    emit changed();
}

void CameraCredentialSource::reload(QObject *context, std::function<void(bool, const QString &)> done)
{
    m_connection->request("GET", QStringLiteral("/credentials"), QJsonValue(), {{QStringLiteral("scope"), CoreData::CamerasScope}},
                          context, [this, done](const ApiResult &result) {
                              if (result.ok)
                                  setCredentials(result.object());
                              done(result.ok, result.message);
                          });
}

void CameraCredentialSource::save(const QJsonArray &items, QObject *context, std::function<void(bool, const QString &)> done)
{
    m_connection->request("PUT", QStringLiteral("/credentials"), QJsonObject{{QStringLiteral("items"), items}},
                          {{QStringLiteral("scope"), CoreData::CamerasScope}}, context, [this, done](const ApiResult &result) {
                              if (result.ok)
                                  setCredentials(result.object());
                              done(result.ok, result.message);
                          });
}

void CameraCredentialSource::saveDefault(const QString &iid, QObject *context, std::function<void(bool, const QString &)> done)
{
    // Пустая строка снимает учётные данные по умолчанию.
    m_connection->request("PUT", QStringLiteral("/credentials"), QJsonObject{{QStringLiteral("default_iid"), iid}},
                          {{QStringLiteral("scope"), CoreData::CamerasScope}}, context, [this, done](const ApiResult &result) {
                              if (result.ok)
                                  setCredentials(result.object());
                              done(result.ok, result.message);
                          });
}

QString CameraCredentialSource::title() const
{
    return QStringLiteral("Данные для входа камер");
}

QString CameraCredentialSource::hint() const
{
    return QStringLiteral("Учётные данные (логин/пароль) для RTSP-потоков камер.\n"
                          "Дважды кликните по ячейке для редактирования. Пароль хранится в базе ядра в "
                          "зашифрованном виде.");
}

QString CameraCredentialSource::savedMessage() const
{
    return QStringLiteral("Данные для входа камер сохранены.");
}

// --- Ползунок с подписью -----------------------------------------------------------------

LabeledSlider::LabeledSlider(int low, int high, int value, const QString &suffix, const QString &special, int step,
                             QWidget *parent)
    : QWidget(parent), m_suffix(suffix), m_special(special)
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_slider = new QSlider(Qt::Horizontal);
    m_slider->setRange(low, high);
    m_slider->setSingleStep(step);
    m_slider->setPageStep(step * 5);
    m_slider->setValue(value);
    m_label = new QLabel;
    m_label->setMinimumWidth(96);
    m_label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    layout->addWidget(m_slider, 1);
    layout->addWidget(m_label);
    connect(m_slider, &QSlider::valueChanged, this, &LabeledSlider::refresh);
    refresh(value);
}

void LabeledSlider::refresh(int value)
{
    m_label->setText(value == 0 && !m_special.isEmpty() ? m_special : QString::number(value) + m_suffix);
}

int LabeledSlider::value() const
{
    return m_slider->value();
}

void LabeledSlider::setValue(int value)
{
    m_slider->setValue(value);
}

void LabeledSlider::setHint(const QString &text)
{
    setToolTip(text);
    m_slider->setToolTip(text);
    m_label->setToolTip(text);
}

// --- Дерево камер ------------------------------------------------------------------------

CamerasTree::CamerasTree(QWidget *parent) : QTreeWidget(parent)
{
    setDragEnabled(true);
    setAcceptDrops(true);
    setDragDropMode(QAbstractItemView::InternalMove);
    setDefaultDropAction(Qt::MoveAction);
    setDropIndicatorShown(true);
}

int CamerasTree::kind(const QTreeWidgetItem *item)
{
    int depth = 0;
    for (const QTreeWidgetItem *node = item ? item->parent() : nullptr; node; node = node->parent())
        ++depth;
    return item ? depth : -1;
}

void CamerasTree::mouseDoubleClickEvent(QMouseEvent *event)
{
    // Адрес и кабинет - правка колонки «Адрес», камера - колонки под курсором.
    QTreeWidgetItem *item = itemAt(event->pos());
    const int itemKind = kind(item);
    if (itemKind == 0 || itemKind == 1) {
        editItem(item, ColAddr);
        event->accept();
        return;
    }
    if (itemKind == 2) {
        const int column = columnAt(event->pos().x());
        if (column == ColCam || column == ColIp || column == ColCredential) {
            editItem(item, column);
            event->accept();
            return;
        }
    }
    QTreeWidget::mouseDoubleClickEvent(event);
}

bool CamerasTree::moveItem(QTreeWidgetItem *source, QTreeWidgetItem *target)
{
    const int sourceKind = kind(source);
    if (sourceKind < 0)
        return false;
    QTreeWidgetItem *root = invisibleRootItem();
    QTreeWidgetItem *parent = nullptr;
    int index = 0;
    if (!target) {
        if (sourceKind != 0)
            return false;
        parent = root;
        index = root->childCount();
    } else {
        if (target == source)
            return false;
        for (const QTreeWidgetItem *node = target; node; node = node->parent()) {
            if (node == source)
                return false;  // в собственного потомка
        }
        const int targetKind = kind(target);
        if (sourceKind == 0) {
            if (targetKind != 0)
                return false;
            parent = root;
            index = root->indexOfChild(target);
        } else if (sourceKind == 1) {
            parent = targetKind == 0 ? target : targetKind == 1 ? target->parent() : target->parent()->parent();
            index = targetKind == 1 ? parent->indexOfChild(target) : parent->childCount();
        } else {
            if (targetKind == 0)
                return false;
            parent = targetKind == 1 ? target : target->parent();
            index = targetKind == 2 ? parent->indexOfChild(target) : parent->childCount();
        }
    }
    // Узел переносится вручную: стандартный перенос может вложить камеру в камеру.
    QTreeWidgetItem *oldParent = source->parent() ? source->parent() : root;
    const int oldIndex = oldParent->indexOfChild(source);
    const QSignalBlocker blocker(this);
    oldParent->takeChild(oldIndex);
    if (oldParent == parent && oldIndex < index)
        --index;
    parent->insertChild(std::max(0, index), source);
    parent->setExpanded(true);
    setCurrentItem(source);
    return true;
}

void CamerasTree::dropEvent(QDropEvent *event)
{
    QTreeWidgetItem *source = currentItem();
    if (!source || !moveItem(source, itemAt(event->position().toPoint()))) {
        event->ignore();
        return;
    }
    // Узел уже перенесён. С действием «Перенос» QAbstractItemView::startDrag после сброса удалил
    // бы выделенные строки, то есть сам перенесённый узел.
    event->setDropAction(Qt::IgnoreAction);
    event->accept();
}

// --- Окно настроек -----------------------------------------------------------------------

CameraSettingsDialog::CameraSettingsDialog(CoreConnection *connection, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setWindowTitle(QStringLiteral("Настройки камер ЕЦХД"));
    setWindowModality(Qt::ApplicationModal);
    resize(780, 480);
    setMinimumSize(640, 360);
    setSizeGripEnabled(true);
    m_credentialSource = new CameraCredentialSource(connection, this);
    setupUi();
    load();
    m_connection->get(QStringLiteral("/cameras/hardware"), this, [this](const ApiResult &result) {
        if (!result.ok)
            return;
        const QString gpu = result.object().value(QStringLiteral("gpu")).toString();
        const QString cpu = result.object().value(QStringLiteral("cpu")).toString();
        m_previewDecodingCombo->setItemText(m_previewDecodingCombo->findData(QStringLiteral("gpu")),
                                            QStringLiteral("Авто (%1)").arg(gpu));
        m_previewDecodingCombo->setItemText(m_previewDecodingCombo->findData(QStringLiteral("cpu")),
                                            QStringLiteral("Программное (%1)").arg(cpu));
        m_recordEncoderCombo->setItemText(m_recordEncoderCombo->findData(QStringLiteral("cpu")),
                                          QStringLiteral("Процессор (%1)").arg(cpu));
        m_recordEncoderCombo->setItemText(m_recordEncoderCombo->findData(QStringLiteral("gpu")),
                                          QStringLiteral("Видеокарта (%1)").arg(gpu));
        emit hardwareLoaded();
    });
}

void CameraSettingsDialog::setupUi()
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(8);
    m_errorLabel = new QLabel(this);
    m_errorLabel->setWordWrap(true);
    m_errorLabel->hide();
    layout->addWidget(m_errorLabel);
    m_noticeLabel = new QLabel(this);
    m_noticeLabel->setWordWrap(true);
    m_noticeLabel->setStyleSheet(QStringLiteral("color: #dc3545;"));
    m_noticeLabel->hide();
    layout->addWidget(m_noticeLabel);
    m_tabs = new QTabWidget(this);
    layout->addWidget(m_tabs, 1);
    m_tabs->addTab(buildCamerasTab(), QStringLiteral("Камеры"));
    m_tabs->addTab(buildConnectionTab(), QStringLiteral("Подключение"));
    m_tabs->addTab(buildViewTab(), QStringLiteral("Просмотр"));
    m_tabs->addTab(buildRecordTab(), QStringLiteral("Запись"));
    m_tabs->addTab(buildEncodingTab(), QStringLiteral("Кодирование"));
    m_buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_buttonBox->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Сохранить"));
    m_buttonBox->button(QDialogButtonBox::Ok)->setEnabled(false);
    m_buttonBox->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Закрыть"));
    connect(m_buttonBox, &QDialogButtonBox::accepted, this, &CameraSettingsDialog::save);
    connect(m_buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(m_buttonBox);
}

QWidget *CameraSettingsDialog::buildConnectionTab()
{
    auto *widget = new QWidget;
    auto *form = new QFormLayout(widget);
    form->setContentsMargins(12, 12, 12, 12);
    form->setSpacing(8);
    m_credentialSelector = new CredentialSelector(m_credentialSource, true, CredentialNoneLabel, this);
    m_credentialSelector->setToolTip(QStringLiteral(
        "Данные для входа (логин/пароль RTSP) для камер, у которых в колонке «Авторизация» выбрано «(по умолчанию)». "
        "Кнопка справа открывает список данных для входа камер; изменения сохраняются сразу."));
    m_credentialSelector->manageButton()->setToolTip(QStringLiteral("Данные для входа камер"));
    connect(m_credentialSelector, &CredentialSelector::changed, this, [this] { refreshCredentialLabels(); });
    form->addRow(QStringLiteral("Данные для входа по умолчанию:"), m_credentialSelector);
    m_timeoutSpin = new QSpinBox;
    m_timeoutSpin->setRange(1, 10);
    m_timeoutSpin->setSuffix(QStringLiteral(" сек"));
    m_timeoutSpin->setToolTip(QStringLiteral(
        "Сколько секунд ждать ответа TCP-порта RTSP (554) при проверке доступности. Статус «Онлайн» означает, что порт "
        "отвечает; правильность пароля и наличие видео проверяются отдельной кнопкой."));
    form->addRow(QStringLiteral("Таймаут пинга:"), m_timeoutSpin);
    m_pingIntervalSpin = new QSpinBox;
    m_pingIntervalSpin->setRange(5, 300);
    m_pingIntervalSpin->setSuffix(QStringLiteral(" сек"));
    m_pingIntervalSpin->setToolTip(QStringLiteral(
        "Через сколько секунд повторять проверку доступности камер. Меньший интервал быстрее обновляет статус, но "
        "создаёт больше сетевых запросов."));
    form->addRow(QStringLiteral("Интервал опроса:"), m_pingIntervalSpin);
    addIntegerField(form, QStringLiteral("network_timeout"), QStringLiteral("Таймаут RTSP:"), 1, 120, QStringLiteral(" сек"));
    addIntegerField(form, QStringLiteral("stale_timeout"), QStringLiteral("Ожидание прогресса записи:"), 5, 600,
                    QStringLiteral(" сек"));
    addIntegerField(form, QStringLiteral("reconnect_grace"), QStringLiteral("Переподключение в тот же файл:"), 0, 3600,
                    QStringLiteral(" сек"));
    addIntegerField(form, QStringLiteral("offline_failures"), QStringLiteral("Ошибок до статуса «Оффлайн»:"), 1, 10);
    addIntegerField(form, QStringLiteral("retry_max"), QStringLiteral("Макс. пауза переподключения:"), 3, 600,
                    QStringLiteral(" сек"));
    m_testButton = new QPushButton(QStringLiteral("Проверить выбранную камеру"));
    m_testButton->setToolTip(QStringLiteral(
        "Сначала выберите камеру на вкладке «Камеры». Проверка использует выбранные данные для входа и таймаут RTSP "
        "без сохранения настроек. Поток открывается встроенными медиабиблиотеками."));
    connect(m_testButton, &QPushButton::clicked, this, &CameraSettingsDialog::testConnection);
    form->addRow(m_testButton);
    m_testResult = new QLabel;
    m_testResult->setWordWrap(true);
    form->addRow(m_testResult);
    auto *hint = new QLabel(QStringLiteral("Данные для входа по умолчанию применяются ко всем камерам; отдельной камере их "
                                           "можно выбрать в колонке «Авторизация» на вкладке «Камеры»."));
    hint->setWordWrap(true);
    form->addRow(hint);
    return scroll(widget);
}

QWidget *CameraSettingsDialog::scroll(QWidget *widget)
{
    // Подписи в одну строку, поля занимают всю оставшуюся ширину; подсказка поля дублируется
    // на подписи. Прокрутка сохраняет доступ к полям на небольших экранах.
    if (auto *form = qobject_cast<QFormLayout *>(widget->layout())) {
        form->setRowWrapPolicy(QFormLayout::DontWrapRows);
        form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        for (int row = 0; row < form->rowCount(); ++row) {
            QLayoutItem *labelItem = form->itemAt(row, QFormLayout::LabelRole);
            auto *label = labelItem ? qobject_cast<QLabel *>(labelItem->widget()) : nullptr;
            if (!label)
                continue;
            label->setWordWrap(false);
            QLayoutItem *fieldItem = form->itemAt(row, QFormLayout::FieldRole);
            QWidget *field = fieldItem ? fieldItem->widget() : nullptr;
            if (!field)
                continue;
            QString hint = field->toolTip();
            if (hint.isEmpty()) {
                for (QWidget *child : field->findChildren<QWidget *>()) {
                    if (!child->toolTip().isEmpty()) {
                        hint = child->toolTip();
                        break;
                    }
                }
            }
            label->setToolTip(hint);
        }
    }
    auto *area = new QScrollArea;
    area->setWidgetResizable(true);
    area->setWidget(widget);
    return area;
}

void CameraSettingsDialog::addSliderField(QFormLayout *form, const QString &key, const QString &label, int low, int high,
                                          const QString &suffix, const QString &special, int step)
{
    auto *slider = new LabeledSlider(low, high, low, suffix, special, step);
    slider->setHint(settingHints().value(key));
    m_extraFields.insert(key, slider);
    form->addRow(label, slider);
}

void CameraSettingsDialog::addIntegerField(QFormLayout *form, const QString &key, const QString &label, int low, int high,
                                           const QString &suffix)
{
    auto *spin = new QSpinBox;
    spin->setRange(low, high);
    spin->setSuffix(suffix);
    spin->setToolTip(settingHints().value(key));
    m_extraFields.insert(key, spin);
    form->addRow(label, spin);
}


QWidget *CameraSettingsDialog::buildViewTab()
{
    auto *widget = new QWidget;
    auto *form = new QFormLayout(widget);
    form->setContentsMargins(12, 12, 12, 12);
    form->setSpacing(8);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignTop);
    // Просмотр в клиенте всегда идёт через Qt Multimedia: выбора способа нет, поле
    // preview_backend в settings.json сохраняется без изменений.
    // Варианты - только поддерживаемые этой машиной; пояснение варианта - подсказка пункта.
    m_previewDecodingCombo = new QComboBox;
    for (const PreviewDecoder &decoder : previewDecoders()) {
        m_previewDecodingCombo->addItem(decoder.title, decoder.value);
        m_previewDecodingCombo->setItemData(m_previewDecodingCombo->count() - 1, decoder.hint, Qt::ToolTipRole);
    }
    m_previewDecodingCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_previewDecodingCombo->setMinimumContentsLength(20);
    m_previewDecodingCombo->setToolTip(QStringLiteral(
        "Декодер видео встроенного просмотра. Запись и внешний плеер настраиваются отдельно."));
    form->addRow(QStringLiteral("Декодирование:"), m_previewDecodingCombo);
    connect(m_previewDecodingCombo, &QComboBox::currentIndexChanged, this, [this] {
        if (m_previewRestartHint)
            updatePreviewHint();
    });
    m_previewOutputCombo = new QComboBox;
    m_previewOutputCombo->addItem(QStringLiteral("Видеокарта (GPU)"), QStringLiteral("gpu"));
    m_previewOutputCombo->setItemData(0, QStringLiteral("Кадр выводится видеокартой без копирования в память процессора."),
                                      Qt::ToolTipRole);
    m_previewOutputCombo->addItem(QStringLiteral("Процессор (CPU)"), QStringLiteral("cpu"));
    m_previewOutputCombo->setItemData(1, QStringLiteral("Кадр переводится в изображение процессором: для машин без "
                                                        "ускорения графики или при сбоях вывода."),
                                      Qt::ToolTipRole);
    m_previewOutputCombo->setToolTip(QStringLiteral("Как кадры попадают на экран."));
    form->addRow(QStringLiteral("Вывод видео:"), m_previewOutputCombo);
    m_previewRestartHint = new HintLabel;
    m_previewRestartHint->setWordWrap(true);
    form->addRow(QString(), m_previewRestartHint);
    updatePreviewHint();
    // Проверка устройств - в фоне (инициализация драйверов видеокарты), результат общий на время работы программы.
    QPointer<CameraSettingsDialog> self(this);
    QThread *probe = QThread::create([self] {
        const QList<PreviewDecoder> decoders = probePreviewDecoders();
        QMetaObject::invokeMethod(qApp, [self, decoders] {
            if (self)
                self->applyDecoderProbe(decoders);
        });
    });
    connect(probe, &QThread::finished, probe, &QObject::deleteLater);
    probe->start();
    m_previewFpsCombo = new QComboBox;
    for (int fps : {1, 3, 12, 25})
        m_previewFpsCombo->addItem(QStringLiteral("%1 кадр/с").arg(fps), fps);
    m_previewFpsCombo->setToolTip(QStringLiteral(
        "Применяется после сохранения без переподключения камеры. Если источник медленнее, дополнительные кадры не "
        "создаются. Запись сохраняет исходный поток."));
    form->addRow(QStringLiteral("Частота показа:"), m_previewFpsCombo);
    m_previewResolutionCombo = new QComboBox;
    for (const QSize &size : {QSize(320, 180), QSize(640, 360), QSize(1280, 720), QSize(1920, 1080)})
        m_previewResolutionCombo->addItem(QStringLiteral("%1×%2").arg(size.width()).arg(size.height()),
                                          QStringLiteral("%1x%2").arg(size.width()).arg(size.height()));
    m_previewResolutionCombo->setToolTip(QStringLiteral(
        "Максимальный размер кадра просмотра. Фактический размер выбирается отдельно для каждой плитки с учётом масштаба "
        "экрана и пропорций. Исходник не увеличивается."));
    form->addRow(QStringLiteral("Потолок размера:"), m_previewResolutionCombo);
    m_previewTransportCombo = new QComboBox;
    m_previewTransportCombo->addItem(QStringLiteral("TCP - надёжная передача"), QStringLiteral("tcp"));
    m_previewTransportCombo->addItem(QStringLiteral("UDP - возможны потери пакетов"), QStringLiteral("udp"));
    m_previewTransportCombo->setToolTip(QStringLiteral(
        "Транспорт RTSP встроенного просмотра. TCP восстанавливает потерянные пакеты, UDP быстрее, но кадры могут "
        "рассыпаться при потерях. Запись всегда использует TCP."));
    form->addRow(QStringLiteral("Передача RTSP:"), m_previewTransportCombo);
    form->addRow(buildPlayerGroup());
    return scroll(widget);
}

QWidget *CameraSettingsDialog::buildPlayerGroup()
{
    auto *group = new QGroupBox(QStringLiteral("Внешний плеер"));
    auto *form = new QFormLayout(group);
    form->setSpacing(8);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_playerCombo = new QComboBox;
    m_playerCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_playerCombo->setMinimumContentsLength(20);
    m_playerCombo->setToolTip(QStringLiteral(
        "Плеер для пункта «Открыть во внешнем плеере» контекстного меню списка камер и видеостены. В списке - плееры, "
        "найденные на этом компьютере."));
    m_players = mediaplayers::installed();
    m_players.append(mediaplayers::systemPlayer());
    for (const MediaPlayer &player : std::as_const(m_players)) {
        m_playerCombo->addItem(mediaplayers::icon(player), player.title, player.id);
        m_playerCombo->setItemData(m_playerCombo->count() - 1,
                                   player.isSystem() ? QStringLiteral("Программа, назначенная в системе для адресов потоков")
                                                     : player.program,
                                   Qt::ToolTipRole);
    }
    auto *playerRow = new QHBoxLayout;
    playerRow->addWidget(m_playerCombo, 1);
    auto *browse = new QPushButton(QStringLiteral("Обзор…"));
    browse->setToolTip(QStringLiteral("Указать программу, которой нет в списке"));
    connect(browse, &QPushButton::clicked, this, [this] {
#ifdef Q_OS_WIN
        const QString filter = QStringLiteral("Программы (*.exe);;Все файлы (*)");
#else
        const QString filter;
#endif
        const QString program = currentPlayer().program;
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Исполняемый файл плеера"),
                                                          program.isEmpty() ? QString() : QFileInfo(program).absolutePath(), filter);
        if (!path.isEmpty())
            selectPlayer(QDir::toNativeSeparators(path));
    });
    playerRow->addWidget(browse);
    form->addRow(QStringLiteral("Плеер:"), playerRow);

    m_playerArgsEdit = new QLineEdit;
    QString tip = QStringLiteral("Параметры командной строки плеера. Подстановки заменяются данными камеры:");
    for (const mediaplayers::Placeholder &item : mediaplayers::placeholders())
        tip += QStringLiteral("\n%1 - %2").arg(item.token, item.description);
    m_playerArgsEdit->setToolTip(tip);
    m_playerInsertButton = new QToolButton;
    m_playerInsertButton->setText(QStringLiteral("Подставить"));
    m_playerInsertButton->setToolTip(QStringLiteral("Вставить данные камеры в параметры запуска"));
    m_playerInsertButton->setPopupMode(QToolButton::InstantPopup);
    m_playerInsertButton->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    auto *insertMenu = new QMenu(m_playerInsertButton);
    for (const mediaplayers::Placeholder &item : mediaplayers::placeholders())
        insertMenu->addAction(QStringLiteral("%1 - %2").arg(item.token, item.description), this, [this, token = item.token] {
            m_playerArgsEdit->insert(token);
            m_playerArgsEdit->setFocus();
        });
    m_playerInsertButton->setMenu(insertMenu);
    m_playerResetButton = new QPushButton(QStringLiteral("По умолчанию"));
    m_playerResetButton->setToolTip(QStringLiteral("Вернуть обычные параметры запуска этого плеера"));
    connect(m_playerResetButton, &QPushButton::clicked, this, [this] { m_playerArgsEdit->setText(currentPlayer().arguments); });
    auto *argsRow = new QHBoxLayout;
    argsRow->addWidget(m_playerArgsEdit, 1);
    argsRow->addWidget(m_playerInsertButton);
    argsRow->addWidget(m_playerResetButton);
    form->addRow(QStringLiteral("Параметры запуска:"), argsRow);
    m_playerHint = new HintLabel;
    m_playerHint->setWordWrap(true);
    m_playerHint->setTextFormat(Qt::PlainText);
    form->addRow(QString(), m_playerHint);
    connect(m_playerCombo, &QComboBox::currentIndexChanged, this, &CameraSettingsDialog::playerChanged);
    connect(m_playerArgsEdit, &QLineEdit::textChanged, this, [this](const QString &text) {
        if (!currentPlayer().isSystem())
            m_playerArgs.insert(currentPlayer().id, text);
        updatePlayerHint();
    });
    connect(m_previewTransportCombo, &QComboBox::currentIndexChanged, this, &CameraSettingsDialog::updatePlayerHint);
    playerChanged();
    return group;
}

MediaPlayer CameraSettingsDialog::currentPlayer() const
{
    return m_players.value(m_playerCombo->currentIndex(), mediaplayers::systemPlayer());
}

void CameraSettingsDialog::selectPlayer(const QString &value)
{
    const MediaPlayer player = mediaplayers::resolve(value);
    for (int index = 0; index < m_players.size(); ++index) {
        // Своя программа может оказаться уже найденным плеером: пути Windows регистр не различают.
        if (m_players[index].id == player.id
            || (!player.program.isEmpty() && m_players[index].program.compare(player.program, Qt::CaseInsensitive) == 0)) {
            m_playerCombo->setCurrentIndex(index);
            return;
        }
    }
    m_players.append(player);
    m_playerCombo->addItem(mediaplayers::icon(player),
                           player.isAvailable() ? player.title : QStringLiteral("%1 (не найден)").arg(player.title), player.id);
    m_playerCombo->setItemData(m_playerCombo->count() - 1, player.isAvailable() ? player.program : player.id, Qt::ToolTipRole);
    m_playerCombo->setCurrentIndex(m_playerCombo->count() - 1);
}

void CameraSettingsDialog::playerChanged()
{
    const MediaPlayer player = currentPlayer();
    m_playerArgsEdit->setText(player.isSystem() ? QString() : m_playerArgs.value(player.id, player.arguments));
    for (QWidget *widget : std::initializer_list<QWidget *>{m_playerArgsEdit, m_playerInsertButton, m_playerResetButton})
        widget->setEnabled(!player.isSystem());
    updatePlayerHint();
}

void CameraSettingsDialog::updatePlayerHint()
{
    const MediaPlayer player = currentPlayer();
    if (player.isSystem()) {
        m_playerHint->setText(QStringLiteral("Адрес потока откроет программа, назначенная в системе. Параметры запуска ей не "
                                             "передаются."));
        return;
    }
    if (!player.isAvailable()) {
        m_playerHint->setText(QStringLiteral("Программа не найдена на этом компьютере. Выберите другой плеер или укажите файл "
                                             "кнопкой «Обзор…»."));
        return;
    }
    // Образец: пароль камеры на экран не выводится.
    PlayerStream sample{QStringLiteral("rtsp://admin:***@192.0.2.1:554/onvif1"), QStringLiteral("Адрес"), QStringLiteral("Кабинет 1"),
                        QStringLiteral("Камера 1"), m_previewTransportCombo->currentData().toString()};
    const QString pattern = m_playerArgsEdit->text().trimmed().isEmpty() ? player.arguments : m_playerArgsEdit->text();
    const QString problem = mediaplayers::patternProblem(pattern);
    m_playerHint->setText((problem.isEmpty() ? QString() : problem + QLatin1Char('\n'))
                          + QStringLiteral("Пример: %1").arg(mediaplayers::commandLine(player.program,
                                                                                      mediaplayers::arguments(pattern, sample))));
}

QWidget *CameraSettingsDialog::buildEncodingTab()
{
    auto *widget = new QWidget;
    auto *form = new QFormLayout(widget);
    form->setContentsMargins(12, 12, 12, 12);
    form->setSpacing(8);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignTop);
    auto combo = [](const QList<QPair<QString, QVariant>> &items, const QString &tip) {
        auto *box = new QComboBox;
        for (const auto &[text, data] : items)
            box->addItem(text, data);
        box->setToolTip(tip);
        return box;
    };
    m_recordVideoCombo = combo({{QStringLiteral("Из потока (без перекодирования)"), QStringLiteral("copy")},
                                {QStringLiteral("H.264 (перекодировать)"), QStringLiteral("h264")},
                                {QStringLiteral("H.265 / HEVC (перекодировать)"), QStringLiteral("h265")}},
                               QStringLiteral("Как записывать видео. «Из потока» сохраняет кодек камеры как есть - "
                                              "минимальная нагрузка на процессор и без потерь качества. H.264 и H.265 "
                                              "перекодируют поток: файлы обычно меньше, но нужна вычислительная мощность."));
    form->addRow(QStringLiteral("Видео при записи:"), m_recordVideoCombo);
    m_recordEncoderCombo = combo({{QStringLiteral("Процессор (программный)"), QStringLiteral("cpu")},
                                  {QStringLiteral("Видеокарта (если доступна)"), QStringLiteral("gpu")}},
                                 QStringLiteral("Какой кодер использовать при перекодировании. Аппаратный кодер (NVENC, "
                                                "Quick Sync, AMF) разгружает процессор. Он не мешает аппаратному "
                                                "декодированию просмотра: у видеокарты это отдельные блоки. У видеокарт "
                                                "есть предел числа одновременных сессий кодирования; камеры сверх него "
                                                "автоматически пишутся программным кодером."));
    form->addRow(QStringLiteral("Кодер:"), m_recordEncoderCombo);
    m_recordPresetCombo = combo({{QStringLiteral("Быстрый (меньше нагрузка)"), QStringLiteral("fast")},
                                 {QStringLiteral("Сбалансированный"), QStringLiteral("balanced")},
                                 {QStringLiteral("Качественный (больше нагрузка)"), QStringLiteral("quality")}},
                                QStringLiteral("Скорость кодера. Медленные режимы дают меньший файл при том же качестве, "
                                               "но сильнее нагружают процессор или видеокарту."));
    form->addRow(QStringLiteral("Режим кодера:"), m_recordPresetCombo);
    m_recordResolutionCombo = combo({{QStringLiteral("Как в потоке"), QStringLiteral("source")},
                                     {QStringLiteral("4K (3840×2160)"), QStringLiteral("3840x2160")},
                                     {QStringLiteral("2K (2560×1440)"), QStringLiteral("2560x1440")},
                                     {QStringLiteral("Full HD (1920×1080)"), QStringLiteral("1920x1080")},
                                     {QStringLiteral("HD (1280×720)"), QStringLiteral("1280x720")},
                                     {QStringLiteral("SD (854×480)"), QStringLiteral("854x480")},
                                     {QStringLiteral("360p (640×360)"), QStringLiteral("640x360")}},
                                    QStringLiteral("Потолок размера кадра при перекодировании. Кадр вписывается в "
                                                   "выбранный размер с сохранением пропорций и никогда не увеличивается. "
                                                   "Меньшее разрешение снижает нагрузку и размер файла."));
    form->addRow(QStringLiteral("Разрешение:"), m_recordResolutionCombo);
    addSliderField(form, QStringLiteral("record_crf"), QStringLiteral("Качество (CRF):"), 15, 40);
    addSliderField(form, QStringLiteral("record_video_bitrate"), QStringLiteral("Битрейт видео:"), 0, 20000,
                   QStringLiteral(" кбит/с"), QStringLiteral("По CRF"), 250);
    addSliderField(form, QStringLiteral("record_max_fps"), QStringLiteral("Частота кадров:"), 0, 60, QStringLiteral(" к/с"),
                   QStringLiteral("Как в потоке"));
    addSliderField(form, QStringLiteral("record_gop"), QStringLiteral("Ключевой кадр каждые:"), 1, 10, QStringLiteral(" с"));
    m_recordAudioCombo = combo({{QStringLiteral("Из потока (G.711 → PCM)"), QStringLiteral("auto")},
                                {QStringLiteral("AAC"), QStringLiteral("aac")},
                                {QStringLiteral("Opus"), QStringLiteral("opus")},
                                {QStringLiteral("FLAC (без потерь)"), QStringLiteral("flac")},
                                {QStringLiteral("PCM без сжатия"), QStringLiteral("pcm")},
                                {QStringLiteral("Без звука"), QStringLiteral("none")}},
                               QStringLiteral("Как записывать звук. «Из потока» копирует звук камеры, если его принимает "
                                              "контейнер MKV; G.711 автоматически преобразуется в PCM. AAC сжимает звук, "
                                              "PCM сохраняет без потерь, «Без звука» не записывает звуковую дорожку."));
    form->addRow(QStringLiteral("Звук при записи:"), m_recordAudioCombo);
    addSliderField(form, QStringLiteral("record_audio_bitrate"), QStringLiteral("Битрейт звука:"), 32, 320,
                   QStringLiteral(" кбит/с"), QString(), 16);
    QList<QPair<QString, QVariant>> rates = {{QStringLiteral("Как в потоке"), 0}};
    for (int rate : {16000, 24000, 32000, 44100, 48000})
        rates.append({QStringLiteral("%1 Гц").arg(rate), rate});
    m_recordAudioRateCombo = combo(rates, QStringLiteral("Частота дискретизации звука. Любое значение, кроме «Как в "
                                                         "потоке», заставляет перекодировать звук."));
    form->addRow(QStringLiteral("Частота звука:"), m_recordAudioRateCombo);
    m_recordAudioChannelsCombo = combo({{QStringLiteral("Как в потоке"), 0}, {QStringLiteral("Моно"), 1}, {QStringLiteral("Стерео"), 2}},
                                       QStringLiteral("Число каналов звука. Любое значение, кроме «Как в потоке», "
                                                      "заставляет перекодировать звук."));
    form->addRow(QStringLiteral("Каналы звука:"), m_recordAudioChannelsCombo);
    connect(m_recordVideoCombo, &QComboBox::currentIndexChanged, this, &CameraSettingsDialog::syncRecordVideo);
    connect(static_cast<LabeledSlider *>(m_extraFields.value(QStringLiteral("record_video_bitrate")))->slider(),
            &QSlider::valueChanged, this, &CameraSettingsDialog::syncRecordVideo);
    connect(m_recordAudioCombo, &QComboBox::currentIndexChanged, this, &CameraSettingsDialog::syncRecordAudio);
    return scroll(widget);
}

void CameraSettingsDialog::syncRecordVideo()
{
    const bool transcode = m_recordVideoCombo->currentData().toString() != QLatin1String("copy");
    for (QWidget *widget : {static_cast<QWidget *>(m_recordEncoderCombo), static_cast<QWidget *>(m_recordPresetCombo),
                            static_cast<QWidget *>(m_recordResolutionCombo), m_extraFields.value(QStringLiteral("record_crf")),
                            m_extraFields.value(QStringLiteral("record_video_bitrate")),
                            m_extraFields.value(QStringLiteral("record_max_fps")), m_extraFields.value(QStringLiteral("record_gop"))})
        widget->setEnabled(transcode);
    m_extraFields.value(QStringLiteral("record_crf"))
        ->setEnabled(transcode && fieldValue(m_extraFields.value(QStringLiteral("record_video_bitrate"))) == 0);
}

void CameraSettingsDialog::syncRecordAudio()
{
    const QString mode = m_recordAudioCombo->currentData().toString();
    m_extraFields.value(QStringLiteral("record_audio_bitrate"))
        ->setEnabled(mode == QLatin1String("aac") || mode == QLatin1String("opus"));
    const bool enabled = mode != QLatin1String("none");
    m_recordAudioRateCombo->setEnabled(enabled);
    m_recordAudioChannelsCombo->setEnabled(enabled);
}

QWidget *CameraSettingsDialog::buildRecordTab()
{
    auto *widget = new QWidget;
    auto *form = new QFormLayout(widget);
    form->setContentsMargins(12, 12, 12, 12);
    form->setSpacing(8);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignTop);
    auto *outRow = new QHBoxLayout;
    outRow->setContentsMargins(0, 0, 0, 0);
    m_outputEdit = new QLineEdit;
    m_outputEdit->setPlaceholderText(QStringLiteral("Пусто = домашняя папка (можно %токены%)"));
    m_outputEdit->setToolTip(OutputHint);
    outRow->addWidget(m_outputEdit, 1);
    auto *browse = new QPushButton(QStringLiteral("Обзор…"));
    connect(browse, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getExistingDirectory(this, QStringLiteral("Каталог для записи"), m_outputEdit->text());
        if (!path.isEmpty())
            m_outputEdit->setText(path);
    });
    outRow->addWidget(browse);
    auto *outWidget = new QWidget;
    outWidget->setLayout(outRow);
    form->addRow(QStringLiteral("Каталог записи:"), outWidget);
    m_pathMaskEdit = new QLineEdit;
    m_pathMaskEdit->setToolTip(PathMaskHint);
    m_pathMaskEdit->setPlaceholderText(QStringLiteral("%addr%/%year%/%month%/%day%/%cabinet%"));
    form->addRow(QStringLiteral("Шаблон пути:"), m_pathMaskEdit);
    m_fileMaskEdit = new QLineEdit;
    m_fileMaskEdit->setToolTip(FileMaskHint);
    m_fileMaskEdit->setPlaceholderText(QStringLiteral("%camera%_%Y_%m_%d__%H_%M_%S"));
    form->addRow(QStringLiteral("Шаблон имени файла:"), m_fileMaskEdit);
    m_maxHoursSpin = new QDoubleSpinBox;
    m_maxHoursSpin->setRange(0.0, 720.0);
    m_maxHoursSpin->setDecimals(1);
    m_maxHoursSpin->setSingleStep(0.5);
    m_maxHoursSpin->setSuffix(QStringLiteral(" ч"));
    m_maxHoursSpin->setSpecialValueText(QStringLiteral("без лимита"));
    m_maxHoursSpin->setToolTip(QStringLiteral(
        "Общая длительность записи одной камеры с момента запуска, в часах, включая ожидание переподключений. Смена файла "
        "не сбрасывает отсчёт. После лимита запись останавливается. 0 = без ограничения длительности."));
    form->addRow(QStringLiteral("Макс. длительность записи:"), m_maxHoursSpin);
    m_minFreeSpin = new QDoubleSpinBox;
    m_minFreeSpin->setRange(0, 100000);
    m_minFreeSpin->setSingleStep(0.5);
    m_minFreeSpin->setSuffix(QStringLiteral(" ГиБ"));
    m_minFreeSpin->setToolTip(QStringLiteral(
        "Минимум свободного места на диске назначения перед началом записи, в ГиБ (1 ГиБ = 1 073 741 824 байт). Если "
        "места меньше, запись не начнётся. 0 отключает эту проверку; аварийный порог настраивается отдельно."));
    form->addRow(QStringLiteral("Мин. свободно на диске:"), m_minFreeSpin);
    m_emergencyFreeSpin = new QDoubleSpinBox;
    m_emergencyFreeSpin->setRange(0, 100000);
    m_emergencyFreeSpin->setDecimals(2);
    m_emergencyFreeSpin->setSuffix(QStringLiteral(" ГиБ"));
    m_emergencyFreeSpin->setToolTip(QStringLiteral(
        "Остановить текущую запись, если свободное место на диске назначения опустится ниже этого значения в ГиБ. "
        "Проверяется во время записи, чтобы не заполнить диск. 0 отключает аварийную остановку."));
    form->addRow(QStringLiteral("Остановить, если свободно менее:"), m_emergencyFreeSpin);
    addIntegerField(form, QStringLiteral("max_simultaneous"), QStringLiteral("Одновременных записей:"), 1, 256);
    addIntegerField(form, QStringLiteral("segment_minutes"), QStringLiteral("Длительность части (0 = без лимита):"), 0, 1440,
                    QStringLiteral(" мин"));
    addIntegerField(form, QStringLiteral("segment_mb"), QStringLiteral("Размер части (0 = без лимита):"), 0, 1048576,
                    QStringLiteral(" МиБ"));
    m_previewLabel = new QLabel;
    m_previewLabel->setWordWrap(true);
    m_previewLabel->setMinimumWidth(0);
    m_previewLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    form->addRow(QStringLiteral("Превью:"), m_previewLabel);
    for (QLineEdit *edit : {m_outputEdit, m_pathMaskEdit, m_fileMaskEdit})
        connect(edit, &QLineEdit::textChanged, this, &CameraSettingsDialog::updatePreview);
    return scroll(widget);
}

QWidget *CameraSettingsDialog::buildCamerasTab()
{
    auto *widget = new QWidget;
    auto *layout = new QVBoxLayout(widget);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);
    m_camTree = new CamerasTree;
    m_camTree->setColumnCount(4);
    m_camTree->setHeaderLabels({QStringLiteral("Адрес"), QStringLiteral("Камера"), QStringLiteral("Адрес потока"),
                                QStringLiteral("Авторизация")});
    // «Авторизация» камеры: данные для входа (iid в CredentialRole), выбор сразу записывается.
    auto *credentials = new ComboBoxDelegate(CredentialRole, [this](const QModelIndex &index) {
        QList<ComboBoxDelegate::Choice> choices{{QString(), CredentialDefaultLabel}};
        for (const QJsonValue &value : m_credentialSource->items())
            choices.append({value.toObject().value(QStringLiteral("iid")).toString(), credentialLabel(value.toObject())});
        const QString current = index.data(CredentialRole).toString();
        bool known = current.isEmpty();
        for (const ComboBoxDelegate::Choice &choice : std::as_const(choices))
            known = known || choice.value.toString() == current;
        if (!known)
            choices.append({current, QStringLiteral("Данные не найдены")});
        return choices;
    }, m_camTree);
    // Выбор есть только у камер (третий уровень дерева: адрес, кабинет, камера).
    credentials->setCellFilter([](const QModelIndex &index) {
        return index.parent().isValid() && index.parent().parent().isValid();
    });
    credentials->setCommitted([this](const QModelIndex &) { refreshCredentialLabels(); });
    credentials->openOnClick(m_camTree);
    m_camTree->setItemDelegateForColumn(ColCredential, credentials);
    QTreeWidgetItem *header = m_camTree->headerItem();
    header->setToolTip(ColAddr, QStringLiteral("Группировка камер: адрес объекта, внутри него - кабинет. Это названия для "
                                               "организации списка и подстановки в путь записи."));
    header->setToolTip(ColCam, QStringLiteral("Название камеры. Используется в списке, заголовке плеера и шаблонах файлов "
                                              "записи."));
    header->setToolTip(ColIp, QStringLiteral(
        "IP или имя камеры, необязательные порт и путь. Например: 192.0.2.1/onvif1 или "
        "camera.example:8554/onvif/profile1?channel=1. Без схемы это RTSP, порт по умолчанию 554. Можно указать полный "
        "адрес: rtsp://, rtsps://, http:// или https:// (MJPEG, HLS), rtmp://. "
        "Логин и пароль задаются в колонке «Авторизация». Путь зависит от модели камеры: «Найти потоки» подбирает "
        "его по известным камерам (Dahua, Hikvision, Uniview и др.)."));
    header->setToolTip(ColCredential, QStringLiteral("Данные для входа камеры. «(по умолчанию)» - данные, выбранные на вкладке "
                                                 "«Подключение»."));
    m_camTree->header()->setSectionsMovable(true);
    for (int col = ColAddr; col <= ColCredential; ++col)
        m_camTree->header()->setSectionResizeMode(col, QHeaderView::Interactive);
    m_camTree->header()->setStretchLastSection(false);
    m_camTree->setColumnWidth(ColAddr, 260);
    m_camTree->setColumnWidth(ColCam, 140);
    m_camTree->setColumnWidth(ColIp, 150);
    m_camTree->setColumnWidth(ColCredential, 130);
    m_camTree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_camTree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_camTree, &QWidget::customContextMenuRequested, this, &CameraSettingsDialog::showTreeMenu);
    m_camTree->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed
                               | QAbstractItemView::AnyKeyPressed);
    layout->addWidget(m_camTree, 1);
    auto *buttons = new QHBoxLayout;
    auto *addAddressButton = new QPushButton(QStringLiteral("Добавить адрес"));
    auto *addCabinetButton = new QPushButton(QStringLiteral("Добавить кабинет"));
    auto *addCameraButton = new QPushButton(QStringLiteral("Добавить камеру"));
    auto *scannerButton = new QPushButton(QStringLiteral("Сканер…"));
    // Выбор: текущая строка (камера, кабинет, адрес) или все камеры; во время поиска - остановка.
    m_discoverButton = new QPushButton;
    auto *discoverMenu = new QMenu(m_discoverButton);
    connect(discoverMenu, &QMenu::aboutToShow, this, [this, discoverMenu] {
        discoverMenu->clear();
        addDiscoverActions(discoverMenu, m_camTree->currentItem());
    });
    m_discoverButton->setMenu(discoverMenu);
    updateDiscoverButton();
    auto *removeButton = new QPushButton(QStringLiteral("Удалить"));
    connect(addAddressButton, &QPushButton::clicked, this, &CameraSettingsDialog::addAddress);
    connect(addCabinetButton, &QPushButton::clicked, this, &CameraSettingsDialog::addCabinet);
    connect(addCameraButton, &QPushButton::clicked, this, &CameraSettingsDialog::addCamera);
    connect(scannerButton, &QPushButton::clicked, this, &CameraSettingsDialog::openScanner);
    connect(removeButton, &QPushButton::clicked, this, &CameraSettingsDialog::removeSelected);
    buttons->addWidget(addAddressButton);
    buttons->addWidget(addCabinetButton);
    buttons->addWidget(addCameraButton);
    buttons->addWidget(scannerButton);
    buttons->addWidget(m_discoverButton);
    buttons->addStretch(1);
    buttons->addWidget(removeButton);
    layout->addLayout(buttons);
    auto *hint = new QLabel(QStringLiteral("Двойной клик по ячейке - редактировать, правый - поиск потока.<br>Перетаскивайте узлы мышью для "
                                           "перемещения камер и кабинетов.<br>Адрес потока: IP[:порт][/путь] камеры RTSP, например "
                                           "192.0.2.1/onvif1, или полный адрес http://, https://, rtmp://."));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    return widget;
}

void CameraSettingsDialog::load()
{
    // Сначала учётные данные камер: подписи дерева строятся по ним.
    m_credentialSource->reload(this, [this](bool ok, const QString &message) {
        if (!ok) {
            m_errorLabel->setText(message);
            m_errorLabel->show();
            return;
        }
        loadSettings();
    });
}

void CameraSettingsDialog::loadSettings()
{
    m_connection->get(QStringLiteral("/cameras"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            m_errorLabel->setText(result.message);
            m_errorLabel->show();
            return;
        }
        m_cfg = result.object().value(QStringLiteral("settings")).toObject();
        // Плеер и параметры просмотра - у пользователя, а не в ядре.
        const QJsonObject view = cameraViewSettings();
        for (auto it = view.begin(); it != view.end(); ++it)
            m_cfg.insert(it.key(), it.value());
        m_loadError = result.object().value(QStringLiteral("load_error")).toString();
        m_errorLabel->setText(m_loadError);
        m_errorLabel->setVisible(!m_loadError.isEmpty());
        m_buttonBox->button(QDialogButtonBox::Ok)->setEnabled(m_loadError.isEmpty());
        loadData();
        m_loaded = true;
        emit loaded();
    });
}

void CameraSettingsDialog::loadData()
{
    m_credentialSelector->setCurrentIid(m_credentialSource->defaultIid());
    m_timeoutSpin->setValue(m_cfg.value(QStringLiteral("timeout")).toInt(2));
    m_pingIntervalSpin->setValue(m_cfg.value(QStringLiteral("ping_interval")).toInt(DefaultPingInterval));
    m_outputEdit->setText(m_cfg.value(QStringLiteral("output")).toString());
    selectData(m_previewTransportCombo, m_cfg.value(QStringLiteral("preview_transport")));
    const QString player = m_cfg.value(QStringLiteral("player")).toString();
    selectPlayer(player.isEmpty() ? QStringLiteral("vlc") : player);
    if (const QString args = m_cfg.value(QStringLiteral("player_args")).toString(); !args.isEmpty())
        m_playerArgsEdit->setText(args);
    const QList<QPair<QComboBox *, QString>> combos = {
        {m_previewDecodingCombo, QStringLiteral("preview_decoding")},
        {m_previewOutputCombo, QStringLiteral("preview_output")},
        {m_previewFpsCombo, QStringLiteral("preview_fps")},
        {m_previewResolutionCombo, QStringLiteral("preview_resolution")},
        {m_recordVideoCombo, QStringLiteral("record_video")},
        {m_recordEncoderCombo, QStringLiteral("record_encoder")},
        {m_recordAudioCombo, QStringLiteral("record_audio")},
        {m_recordPresetCombo, QStringLiteral("record_preset")},
        {m_recordResolutionCombo, QStringLiteral("record_resolution")},
        {m_recordAudioRateCombo, QStringLiteral("record_audio_rate")},
        {m_recordAudioChannelsCombo, QStringLiteral("record_audio_channels")},
    };
    for (const auto &[combo, key] : combos) {
        const QJsonValue value = m_cfg.value(key);
        // Числа из JSON приходят double: ищем по int, если в списке целые.
        const int index = value.isDouble() ? combo->findData(value.toInt()) : combo->findData(value.toString());
        if (index >= 0)
            combo->setCurrentIndex(index);
    }
    for (auto it = m_extraFields.begin(); it != m_extraFields.end(); ++it) {
        const int value = m_cfg.value(it.key()).toInt();
        if (auto *spin = qobject_cast<QSpinBox *>(it.value()))
            spin->setValue(value);
        else if (auto *slider = qobject_cast<LabeledSlider *>(it.value()))
            slider->setValue(value);
    }
    syncRecordVideo();
    syncRecordAudio();
    m_pathMaskEdit->setText(m_cfg.value(QStringLiteral("path_mask")).toString());
    m_fileMaskEdit->setText(m_cfg.value(QStringLiteral("file_mask")).toString());
    m_maxHoursSpin->setValue(m_cfg.value(QStringLiteral("max_record_hours")).toDouble());
    m_minFreeSpin->setValue(m_cfg.value(QStringLiteral("min_free_gb")).toDouble());
    m_emergencyFreeSpin->setValue(m_cfg.value(QStringLiteral("emergency_free_gb")).toDouble());
    buildCamerasTree();
    updatePreview();
}

QTreeWidgetItem *CameraSettingsDialog::newAddress(const QString &name)
{
    auto *item = new QTreeWidgetItem(m_camTree);
    item->setText(ColAddr, name);
    item->setIcon(ColAddr, icons::icon(QStringLiteral("folder")));
    item->setFlags(item->flags() | Qt::ItemIsEditable);
    return item;
}

QTreeWidgetItem *CameraSettingsDialog::newCabinet(QTreeWidgetItem *address, const QString &name)
{
    auto *item = new QTreeWidgetItem(address);
    item->setText(ColAddr, name);
    item->setIcon(ColAddr, icons::icon(QStringLiteral("menu_folder")));
    item->setFlags(item->flags() | Qt::ItemIsEditable);
    return item;
}

QTreeWidgetItem *CameraSettingsDialog::newCamera(QTreeWidgetItem *cabinet, const QString &name, const QString &ip)
{
    auto *item = new QTreeWidgetItem(cabinet);
    item->setText(ColCam, name);
    item->setText(ColIp, ip);
    item->setText(ColCredential, CredentialDefaultLabel);
    item->setIcon(ColCam, icons::icon(QStringLiteral("camera")));
    item->setFlags(item->flags() | Qt::ItemIsEditable);
    return item;
}

void CameraSettingsDialog::buildCamerasTree()
{
    const QSignalBlocker blocker(m_camTree);
    m_camTree->clear();
    const QJsonObject ids = m_cfg.value(QStringLiteral("camera_ids")).toObject();
    const QJsonObject links = m_cfg.value(QStringLiteral("camera_credentials")).toObject();
    // QJsonObject не хранит порядок ключей: дерево приходит от ядра упорядоченным списком пар.
    for (const QJsonValue &addressValue : m_cfg.value(QStringLiteral("camera_tree")).toArray()) {
        const QString address = addressValue.toArray().at(0).toString();
        QTreeWidgetItem *addressItem = newAddress(address);
        for (const QJsonValue &cabinetValue : addressValue.toArray().at(1).toArray()) {
            const QString cabinet = cabinetValue.toArray().at(0).toString();
            QTreeWidgetItem *cabinetItem = newCabinet(addressItem, cabinet);
            for (const QJsonValue &cameraValue : cabinetValue.toArray().at(1).toArray()) {
                const QString name = cameraValue.toArray().at(0).toString();
                QTreeWidgetItem *item = newCamera(cabinetItem, name, cameraValue.toArray().at(1).toString());
                const QString key = address + QStringLiteral("::") + cabinet + QStringLiteral("::") + name;
                QString iid = ids.value(key).toString();
                if (iid.isEmpty())
                    iid = newIid();
                item->setData(0, CameraIidRole, iid);
                item->setData(ColCredential, CredentialRole, links.value(iid).toString());
            }
        }
    }
    m_camTree->expandAll();
    refreshCredentialLabels();
}

QList<QTreeWidgetItem *> CameraSettingsDialog::cameraItems() const
{
    QList<QTreeWidgetItem *> result;
    for (int a = 0; a < m_camTree->topLevelItemCount(); ++a) {
        QTreeWidgetItem *address = m_camTree->topLevelItem(a);
        for (int c = 0; c < address->childCount(); ++c) {
            QTreeWidgetItem *cabinet = address->child(c);
            for (int k = 0; k < cabinet->childCount(); ++k)
                result.append(cabinet->child(k));
        }
    }
    return result;
}

QString CameraSettingsDialog::defaultCredentialIid() const
{
    return m_credentialSelector->currentIid();
}

void CameraSettingsDialog::refreshCredentialLabels()
{
    // Подписи колонки «Авторизация» и общее напоминание по текущему выбору.
    QHash<QString, QJsonObject> known;
    for (const QJsonValue &value : m_credentialSource->items())
        known.insert(value.toObject().value(QStringLiteral("iid")).toString(), value.toObject());
    const QString defaultIid = defaultCredentialIid();
    const bool defaultFailed = !defaultIid.isEmpty() && !known.contains(defaultIid);
    int failed = 0;
    const QSignalBlocker blocker(m_camTree);
    for (QTreeWidgetItem *item : cameraItems()) {
        const QString iid = item->data(ColCredential, CredentialRole).toString();
        const bool found = known.contains(iid);
        const bool broken = (iid.isEmpty() && defaultFailed) || (!iid.isEmpty() && !found);
        QString text;
        QString tip;
        if (iid.isEmpty()) {
            text = CredentialDefaultLabel;
            tip = defaultFailed ? CredentialsRequired : QStringLiteral("Используются данные для входа по умолчанию (вкладка «Подключение»)");
        } else if (!found) {
            text = QStringLiteral("Данные не найдены");
            tip = CredentialsRequired;
        } else {
            text = tip = credentialLabel(known.value(iid));
        }
        item->setText(ColCredential, text);
        item->setToolTip(ColCredential, tip);
        failed += broken;
        item->setForeground(ColCredential, broken ? QBrush(QColor(QStringLiteral("#dc3545"))) : palette().text());
    }
    QString notice = credentialsNotice(failed);
    if (defaultFailed)
        notice = notice.isEmpty() ? QStringLiteral("Данные для входа по умолчанию не найдены.")
                                  : QStringLiteral("Данные для входа по умолчанию не найдены. ") + notice;
    m_noticeLabel->setText(notice);
    m_noticeLabel->setVisible(!notice.isEmpty());
}

void CameraSettingsDialog::updatePreview()
{
    // Путь считает ядро тем же кодом шаблонов, что и запись; ответ старого запроса отбрасывается.
    const int generation = ++m_previewGeneration;
    m_connection->request("POST", QStringLiteral("/cameras/preview_path"),
                          QJsonObject{{QStringLiteral("output"), m_outputEdit->text().trimmed()},
                                      {QStringLiteral("path_mask"), m_pathMaskEdit->text().trimmed()},
                                      {QStringLiteral("file_mask"), m_fileMaskEdit->text().trimmed()}},
                          {}, this, [this, generation](const ApiResult &result) {
                              if (generation != m_previewGeneration)
                                  return;
                              m_previewLabel->setText(result.ok ? QDir::toNativeSeparators(
                                                                      result.object().value(QStringLiteral("path")).toString())
                                                                : QStringLiteral("<ошибка шаблона>"));
                          });
}

void CameraSettingsDialog::testConnection()
{
    // Проверка текущих полей подключения без сохранения настроек.
    QTreeWidgetItem *item = m_camTree->currentItem();
    if (!item || CamerasTree::kind(item) != 2) {
        m_testResult->setText(QStringLiteral("Выберите камеру на вкладке «Камеры»"));
        return;
    }
    if (!m_probeId.isEmpty() || !m_testButton->isEnabled())
        return;
    m_testButton->setEnabled(false);
    m_testResult->setText(QStringLiteral("Проверка получения кадра…"));
    m_connection->request(
        "POST", QStringLiteral("/cameras/probe"),
        QJsonObject{{QStringLiteral("name"), item->text(ColCam)},
                    {QStringLiteral("ip_address"), item->text(ColIp).trimmed()},
                    {QStringLiteral("credential_iid"), item->data(ColCredential, CredentialRole).toString()},
                    {QStringLiteral("default_iid"), defaultCredentialIid()},
                    {QStringLiteral("timeout"), fieldValue(m_extraFields.value(QStringLiteral("network_timeout")))}},
        {}, this, [this](const ApiResult &result) {
            if (!result.ok) {
                m_testResult->setText(result.message);
                m_testButton->setEnabled(true);
                return;
            }
            m_probeId = result.object().value(QStringLiteral("probe_id")).toString();
        });
}

void CameraSettingsDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (type == QLatin1String("cameras.discover") || type == QLatin1String("cameras.discover_done")) {
        if (data.value(QStringLiteral("client_id")).toString() != m_connection->clientId() || m_discoverId.isEmpty()
            || data.value(QStringLiteral("discover_id")).toString() != m_discoverId)
            return;
        if (type == QLatin1String("cameras.discover"))
            applyDiscovery(data);
        else
            finishDiscovery(data);
        return;
    }
    if (type != QLatin1String("cameras.probe") || data.value(QStringLiteral("client_id")).toString() != m_connection->clientId()
        || data.value(QStringLiteral("probe_id")).toString() != m_probeId)
        return;
    m_probeId.clear();
    m_testResult->setText(data.value(QStringLiteral("message")).toString());
    m_testButton->setEnabled(true);
}

void CameraSettingsDialog::done(int result)
{
    // Проверку и поиск ведёт ядро: при закрытии окна они отменяются, ждать их не нужно.
    if (!m_discoverId.isEmpty()) {
        m_connection->request("POST", QStringLiteral("/cameras/discover/%1/cancel").arg(m_discoverId), QJsonValue(), {},
                              m_connection, [](const ApiResult &) {});
        m_discoverId.clear();
    }
    if (!m_probeId.isEmpty()) {
        m_connection->request("POST", QStringLiteral("/cameras/probe/%1/cancel").arg(m_probeId), QJsonValue(), {},
                              m_connection, [](const ApiResult &) {});
        m_probeId.clear();
    }
    QDialog::done(result);
}

QList<QTreeWidgetItem *> CameraSettingsDialog::camerasOf(QTreeWidgetItem *item) const
{
    QList<QTreeWidgetItem *> result;
    switch (CamerasTree::kind(item)) {
    case 2:
        result.append(item);
        break;
    case 1:
        for (int k = 0; k < item->childCount(); ++k)
            result.append(item->child(k));
        break;
    case 0:
        for (int c = 0; c < item->childCount(); ++c)
            for (int k = 0; k < item->child(c)->childCount(); ++k)
                result.append(item->child(c)->child(k));
        break;
    default:
        break;
    }
    return result;
}

void CameraSettingsDialog::addDiscoverActions(QMenu *menu, QTreeWidgetItem *item)
{
    // Два пункта: текущая строка и все камеры; во время поиска - только его остановка.
    if (discovering()) {
        menu->addAction(icons::icon(QStringLiteral("menu_camera_stop")), QStringLiteral("Остановить поиск потоков"), this,
                        &CameraSettingsDialog::stopDiscovery);
        return;
    }
    // Пункт текущей строки есть всегда: без выбранной строки он неактивен и подсказывает, что выбрать.
    const int itemKind = CamerasTree::kind(item);
    const QString text = itemKind == 2   ? QStringLiteral("Найти поток камеры")
                         : itemKind == 1 ? QStringLiteral("Найти потоки камер кабинета")
                         : itemKind == 0 ? QStringLiteral("Найти потоки камер адреса")
                                         : QStringLiteral("Найти поток выбранной камеры");
    QAction *own = menu->addAction(icons::icon(QStringLiteral("snapshot_find")), text, this,
                                   [this, item] { discoverStreams(camerasOf(item)); });
    own->setEnabled(!camerasOf(item).isEmpty());
    if (itemKind < 0)
        own->setToolTip(QStringLiteral("Выберите камеру, кабинет или адрес в списке"));
    else if (!own->isEnabled())
        own->setToolTip(QStringLiteral("В этой строке нет камер"));
    menu->setToolTipsVisible(true);
    QAction *all = menu->addAction(icons::icon(QStringLiteral("snapshot_find")), QStringLiteral("Найти потоки всех камер"),
                                   this, &CameraSettingsDialog::discoverAll);
    all->setEnabled(!cameraItems().isEmpty());
}

QMenu *CameraSettingsDialog::treeMenu(QTreeWidgetItem *item, QWidget *parent)
{
    auto *menu = new QMenu(parent);
    addDiscoverActions(menu, item);
    return menu;
}

void CameraSettingsDialog::showTreeMenu(const QPoint &pos)
{
    QTreeWidgetItem *item = m_camTree->itemAt(pos);
    if (item)
        m_camTree->setCurrentItem(item);
    QMenu *menu = treeMenu(item, this);
    menu->exec(m_camTree->viewport()->mapToGlobal(pos));
    delete menu;
}

void CameraSettingsDialog::updateDiscoverButton()
{
    m_discoverButton->setText(discovering() ? QStringLiteral("Поиск потоков: %1 из %2").arg(m_discoverDone).arg(m_discoverTotal)
                                            : QStringLiteral("Найти потоки"));
    m_discoverButton->setToolTip(QStringLiteral("Подобрать адрес потока по известным камерам (Dahua, Hikvision, Uniview, "
                                                "Axis, Reolink и др.): текущей строки или всех камер. Камеры проверяются с "
                                                "данными для входа из колонки «Авторизация»."));
}

void CameraSettingsDialog::discoverAll()
{
    discoverStreams(cameraItems());
}

void CameraSettingsDialog::discoverStreams(const QList<QTreeWidgetItem *> &items)
{
    if (discovering())
        return;
    QJsonArray cameras;
    for (QTreeWidgetItem *item : items) {
        const QString ip = item->text(ColIp).trimmed();
        if (CamerasTree::kind(item) != 2 || ip.isEmpty())
            continue;
        const QString key = newIid();
        item->setData(0, DiscoverKeyRole, key);
        // Отметки прошлого поиска снимаются.
        QFont font = item->font(ColIp);
        font.setBold(false);
        item->setFont(ColIp, font);
        item->setData(ColIp, Qt::ForegroundRole, QVariant());
        item->setToolTip(ColIp, QStringLiteral("Поиск потока…"));
        cameras.append(QJsonObject{{QStringLiteral("iid"), key},
                                   {QStringLiteral("ip_address"), ip},
                                   {QStringLiteral("credential_iid"), item->data(ColCredential, CredentialRole).toString()}});
    }
    if (cameras.isEmpty())
        return;
    // Номер задаёт окно: итоги первых камер приходят раньше ответа ядра.
    const QString id = newIid();
    m_discoverId = id;
    m_discoverTotal = int(cameras.size());
    m_discoverDone = m_discoverFound = 0;
    m_discoverProblems.clear();
    m_discoverPassed.clear();
    updateDiscoverButton();
    const int timeout = qBound(1, fieldValue(m_extraFields.value(QStringLiteral("network_timeout"))), 5);
    m_connection->request("POST", QStringLiteral("/cameras/discover"),
                          QJsonObject{{QStringLiteral("discover_id"), id},
                                      {QStringLiteral("cameras"), cameras},
                                      {QStringLiteral("default_iid"), defaultCredentialIid()},
                                      {QStringLiteral("timeout"), timeout}},
                          {}, this, [this, id](const ApiResult &result) {
                              if (result.ok || id != m_discoverId)
                                  return;
                              m_discoverId.clear();
                              updateDiscoverButton();
                              for (QTreeWidgetItem *item : cameraItems())
                                  if (!item->data(0, DiscoverKeyRole).toString().isEmpty())
                                      item->setToolTip(ColIp, QString());
                              showDiscoveryLog(QStringLiteral("Поиск потоков не запущен: %1").arg(result.message), {});
                          });
}

void CameraSettingsDialog::stopDiscovery()
{
    if (!discovering())
        return;
    // Итоги уже проверенных камер ещё придут, окончание - событие cameras.discover_done.
    m_connection->request("POST", QStringLiteral("/cameras/discover/%1/cancel").arg(m_discoverId), QJsonValue(), {},
                          this, [](const ApiResult &) {});
}

void CameraSettingsDialog::applyDiscovery(const QJsonObject &data)
{
    const QString key = data.value(QStringLiteral("iid")).toString();
    QTreeWidgetItem *item = nullptr;
    for (QTreeWidgetItem *candidate : cameraItems()) {
        if (candidate->data(0, DiscoverKeyRole).toString() == key) {
            item = candidate;
            break;
        }
    }
    ++m_discoverDone;
    updateDiscoverButton();
    const QString status = data.value(QStringLiteral("status")).toString();
    const QString message = data.value(QStringLiteral("message")).toString();
    // Камеру могли удалить во время поиска: её итог не нужен.
    if (!item)
        return;
    const QString caption = QStringLiteral("%1, %2, %3 (%4)")
                                .arg(item->parent()->parent()->text(ColAddr), item->parent()->text(ColAddr),
                                     item->text(ColCam), item->text(ColIp).trimmed());
    const QString line = caption + QStringLiteral(": ") + message;
    if (status == QLatin1String("found")) {
        const QString previous = item->text(ColIp);
        item->setText(ColIp, data.value(QStringLiteral("address")).toString());
        QFont font = item->font(ColIp);
        font.setBold(true);
        item->setFont(ColIp, font);
        item->setToolTip(ColIp, QStringLiteral("%1\nБыло: %2\nНажмите «Сохранить», чтобы применить.").arg(message, previous));
        ++m_discoverFound;
        m_discoverPassed.append(line);
    } else if (status == QLatin1String("unchanged")) {
        item->setToolTip(ColIp, message);
        m_discoverPassed.append(line);
    } else {
        item->setForeground(ColIp, QBrush(QColor(QStringLiteral("#dc3545"))));
        item->setToolTip(ColIp, message);
        m_discoverProblems.append(line);
    }
}

void CameraSettingsDialog::finishDiscovery(const QJsonObject &data)
{
    m_discoverId.clear();
    updateDiscoverButton();
    // Всё нашлось или работает - окно ничего не показывает: новые адреса уже в колонке.
    if (m_discoverProblems.isEmpty())
        return;
    QString summary = QStringLiteral("Поток не найден у камер: %1 из %2.").arg(m_discoverProblems.size()).arg(m_discoverTotal);
    if (data.value(QStringLiteral("cancelled")).toBool())
        summary += QStringLiteral(" Поиск остановлен.");
    if (m_discoverFound > 0)
        summary += QStringLiteral(" Найденные адреса (%1) подставлены в колонку «Адрес потока» и выделены, нажмите "
                                  "«Сохранить», чтобы применить их.")
                       .arg(m_discoverFound);
    QStringList lines = m_discoverProblems;
    if (!m_discoverPassed.isEmpty())
        lines << QString() << m_discoverPassed;
    showDiscoveryLog(summary, lines);
}

void CameraSettingsDialog::showDiscoveryLog(const QString &summary, const QStringList &lines)
{
    if (m_discoveryLog)
        m_discoveryLog->close();
    auto *dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Поиск потоков камер"));
    auto *layout = new QVBoxLayout(dialog);
    auto *label = new QLabel(summary);
    label->setWordWrap(true);
    layout->addWidget(label);
    if (!lines.isEmpty()) {
        auto *log = new QPlainTextEdit(lines.join(QLatin1Char('\n')));
        log->setReadOnly(true);
        log->setLineWrapMode(QPlainTextEdit::WidgetWidth);
        layout->addWidget(log, 1);
    }
    auto *box = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(box, &QDialogButtonBox::rejected, dialog, &QDialog::close);
    layout->addWidget(box);
    dialog->resize(680, lines.isEmpty() ? 160 : 380);
    m_discoveryLog = dialog;
    dialog->open();
}

QTreeWidgetItem *CameraSettingsDialog::selectedAddressItem() const
{
    QTreeWidgetItem *item = m_camTree->currentItem();
    while (item && item->parent())
        item = item->parent();
    return item;
}

QTreeWidgetItem *CameraSettingsDialog::selectedCabinetItem() const
{
    QTreeWidgetItem *item = m_camTree->currentItem();
    const int itemKind = CamerasTree::kind(item);
    if (itemKind == 1)
        return item;
    if (itemKind == 2)
        return item->parent();
    return nullptr;
}

int CameraSettingsDialog::nextAddressIndex() const
{
    // Наибольший N у «Адрес N» + 1: дубликат имени перезаписал бы адрес вместе с кабинетами.
    static const QRegularExpression pattern(QStringLiteral("^Адрес\\s+(\\d+)$"));
    int existing = 0;
    for (int i = 0; i < m_camTree->topLevelItemCount(); ++i) {
        const QRegularExpressionMatch match = pattern.match(m_camTree->topLevelItem(i)->text(ColAddr).trimmed());
        if (match.hasMatch())
            existing = std::max(existing, match.captured(1).toInt());
    }
    return existing + 1;
}

int CameraSettingsDialog::nextCabinetIndex(QTreeWidgetItem *address) const
{
    static const QRegularExpression pattern(QStringLiteral("^Кабинет\\s+(\\d+)$"));
    int existing = 0;
    for (int i = 0; i < address->childCount(); ++i) {
        const QRegularExpressionMatch match = pattern.match(address->child(i)->text(ColAddr).trimmed());
        if (match.hasMatch())
            existing = std::max(existing, match.captured(1).toInt());
    }
    return existing + 1;
}

int CameraSettingsDialog::nextCameraIndex(QTreeWidgetItem *cabinet) const
{
    int existing = 0;
    for (int i = 0; i < cabinet->childCount(); ++i) {
        const QString name = cabinet->child(i)->text(ColCam).trimmed();
        if (name.startsWith(QStringLiteral("Камера "))) {
            bool ok = false;
            const int number = name.section(QLatin1Char(' '), 1).trimmed().toInt(&ok);
            if (ok)
                existing = std::max(existing, number);
        }
    }
    return existing + 1;
}

void CameraSettingsDialog::addAddress()
{
    QTreeWidgetItem *item = nullptr;
    {
        const QSignalBlocker blocker(m_camTree);
        item = newAddress(QStringLiteral("Адрес %1").arg(nextAddressIndex()));
    }
    m_camTree->expandItem(item);
    m_camTree->setCurrentItem(item);
    m_camTree->editItem(item, ColAddr);
}

void CameraSettingsDialog::addCabinet()
{
    QTreeWidgetItem *parent = selectedAddressItem();
    if (!parent) {
        QMessageBox::information(this, QStringLiteral("Кабинет"), QStringLiteral("Сначала выберите адрес."));
        return;
    }
    QTreeWidgetItem *item = newCabinet(parent, QStringLiteral("Кабинет %1").arg(nextCabinetIndex(parent)));
    m_camTree->expandItem(parent);
    m_camTree->setCurrentItem(item);
    m_camTree->editItem(item, ColAddr);
}

void CameraSettingsDialog::addCamera()
{
    QTreeWidgetItem *parent = selectedCabinetItem();
    if (!parent) {
        QMessageBox::information(this, QStringLiteral("Камера"), QStringLiteral("Сначала выберите кабинет."));
        return;
    }
    QTreeWidgetItem *item = newCamera(parent, QStringLiteral("Камера %1").arg(nextCameraIndex(parent)), QStringLiteral("0.0.0.0"));
    m_camTree->expandItem(parent);
    m_camTree->setCurrentItem(item);
    m_camTree->editItem(item, ColCam);
}

void CameraSettingsDialog::removeSelected()
{
    QTreeWidgetItem *item = m_camTree->currentItem();
    if (!item)
        return;
    (item->parent() ? item->parent() : m_camTree->invisibleRootItem())->removeChild(item);
    delete item;
    refreshCredentialLabels();
}

void CameraSettingsDialog::openScanner()
{
    IPScannerDialog dialog(m_connection, this);
    dialog.setCameraMode(m_credentialSource, defaultCredentialIid(), cameraHosts());
    connect(&dialog, &IPScannerDialog::devicesExported, this, [this, &dialog](const QList<QJsonObject> &devices) {
        importDevices(devices);
        // Добавленное второй раз не предлагается: отметки сняты, при новом скане эти хосты уже известны.
        QStringList hosts;
        for (const QJsonObject &device : devices)
            hosts.append(device.value(QStringLiteral("host")).toString());
        dialog.addKnownHosts(hosts);
        dialog.uncheckHosts(hosts);
        dialog.statusLabel()->setText(QStringLiteral("Добавлено в список камер: %1").arg(hosts.size()));
    });
    dialog.exec();
}

QStringList CameraSettingsDialog::cameraHosts() const
{
    QStringList hosts;
    for (const QTreeWidgetItem *item : cameraItems()) {
        QString address = item->text(ColIp).trimmed();
        if (const qsizetype scheme = address.indexOf(QLatin1String("://")); scheme >= 0)
            address.remove(0, scheme + 3);
        address = address.section(QLatin1Char('/'), 0, 0).section(QLatin1Char(':'), 0, 0);
        if (!address.isEmpty())
            hosts.append(address);
    }
    return hosts;
}

void CameraSettingsDialog::importDevices(const QList<QJsonObject> &devices)
{
    // Найденные устройства - камеры выбранного кабинета; без кабинета создаётся новый,
    // без адреса - «Адрес N» с кабинетом.
    if (devices.isEmpty())
        return;
    QTreeWidgetItem *address = selectedAddressItem();
    QTreeWidgetItem *cabinet = address ? selectedCabinetItem() : nullptr;
    if (!address)
        address = newAddress(QStringLiteral("Адрес %1").arg(nextAddressIndex()));
    if (!cabinet)
        cabinet = newCabinet(address, QStringLiteral("Кабинет %1").arg(nextCabinetIndex(address)));
    const QSignalBlocker blocker(m_camTree);
    int index = nextCameraIndex(cabinet);
    for (const QJsonObject &device : devices) {
        const QString stream = device.value(QStringLiteral("stream_address")).toString();
        QTreeWidgetItem *camera = newCamera(cabinet, QStringLiteral("Камера %1").arg(index++),
                                            stream.isEmpty() ? device.value(QStringLiteral("host")).toString() : stream);
        // Поток найден с другими данными для входа, чем выбраны по умолчанию: камера получает их сразу.
        const QString credential = device.value(QStringLiteral("stream_credential_iid")).toString();
        if (!credential.isEmpty() && credential != defaultCredentialIid())
            camera->setData(ColCredential, CredentialRole, credential);
    }
    m_camTree->expandItem(address);
    m_camTree->expandItem(cabinet);
    refreshCredentialLabels();
}

QJsonObject CameraSettingsDialog::collectSettings(QString *error)
{
    QJsonArray tree;
    QSet<QString> addressNames;
    QJsonObject ids;
    QJsonObject cameraCredentials;
    auto fail = [error](const QString &message) {
        *error = message;
        return QJsonObject();
    };
    for (int a = 0; a < m_camTree->topLevelItemCount(); ++a) {
        QTreeWidgetItem *addressItem = m_camTree->topLevelItem(a);
        const QString address = addressItem->text(ColAddr).trimmed();
        if (address.isEmpty())
            return fail(QStringLiteral("Укажите имя адреса"));
        if (addressNames.contains(address))
            return fail(QStringLiteral("Адрес «%1» повторяется").arg(address));
        addressNames.insert(address);
        QJsonArray cabinets;
        QSet<QString> cabinetNames;
        for (int c = 0; c < addressItem->childCount(); ++c) {
            QTreeWidgetItem *cabinetItem = addressItem->child(c);
            const QString cabinet = cabinetItem->text(ColAddr).trimmed();
            if (cabinet.isEmpty())
                return fail(QStringLiteral("Укажите кабинет в адресе «%1»").arg(address));
            if (cabinetNames.contains(cabinet))
                return fail(QStringLiteral("Кабинет «%1 / %2» повторяется").arg(address, cabinet));
            cabinetNames.insert(cabinet);
            QJsonArray cams;
            QSet<QString> cameraNames;
            for (int k = 0; k < cabinetItem->childCount(); ++k) {
                QTreeWidgetItem *item = cabinetItem->child(k);
                const QString name = item->text(ColCam).trimmed();
                const QString ip = item->text(ColIp).trimmed();
                if (name.isEmpty() || ip.isEmpty())
                    return fail(QStringLiteral("У каждой камеры должны быть имя и адрес потока"));
                if (cameraNames.contains(name))
                    return fail(QStringLiteral("Камера «%1 / %2 / %3» повторяется").arg(address, cabinet, name));
                cameraNames.insert(name);
                QString iid = item->data(0, CameraIidRole).toString();
                if (iid.isEmpty()) {
                    iid = newIid();
                    item->setData(0, CameraIidRole, iid);
                }
                ids.insert(address + QStringLiteral("::") + cabinet + QStringLiteral("::") + name, iid);
                const QString credential = item->data(ColCredential, CredentialRole).toString();
                if (!credential.isEmpty())
                    cameraCredentials.insert(iid, credential);
                cams.append(QJsonArray{name, ip});
            }
            if (!cams.isEmpty())
                cabinets.append(QJsonArray{cabinet, cams});
        }
        if (!cabinets.isEmpty())
            tree.append(QJsonArray{address, cabinets});
    }
    QJsonObject result{
        {QStringLiteral("camera_credentials"), cameraCredentials},
        {QStringLiteral("record_video"), m_recordVideoCombo->currentData().toString()},
        {QStringLiteral("record_encoder"), m_recordEncoderCombo->currentData().toString()},
        {QStringLiteral("record_audio"), m_recordAudioCombo->currentData().toString()},
        {QStringLiteral("record_preset"), m_recordPresetCombo->currentData().toString()},
        {QStringLiteral("record_resolution"), m_recordResolutionCombo->currentData().toString()},
        {QStringLiteral("record_audio_rate"), m_recordAudioRateCombo->currentData().toInt()},
        {QStringLiteral("record_audio_channels"), m_recordAudioChannelsCombo->currentData().toInt()},
        {QStringLiteral("timeout"), m_timeoutSpin->value()},
        {QStringLiteral("ping_interval"), m_pingIntervalSpin->value()},
        {QStringLiteral("output"), m_outputEdit->text().trimmed()},
        {QStringLiteral("path_mask"), m_pathMaskEdit->text().trimmed()},
        {QStringLiteral("file_mask"), m_fileMaskEdit->text().trimmed()},
        {QStringLiteral("max_record_hours"), m_maxHoursSpin->value()},
        {QStringLiteral("min_free_gb"), m_minFreeSpin->value()},
        {QStringLiteral("emergency_free_gb"), m_emergencyFreeSpin->value()},
        {QStringLiteral("camera_tree"), tree},
        {QStringLiteral("camera_ids"), ids},
    };
    for (auto it = m_extraFields.begin(); it != m_extraFields.end(); ++it)
        result.insert(it.key(), fieldValue(it.value()));
    // Размер пула проверок задаётся в окне «Настройки ядра»: здесь остаётся прочитанное значение.
    if (m_cfg.contains(QStringLiteral("ping_workers")))
        result.insert(QStringLiteral("ping_workers"), m_cfg.value(QStringLiteral("ping_workers")));
    return result;
}

void CameraSettingsDialog::applyDecoderProbe(const QList<PreviewDecoder> &decoders)
{
    m_decoderProbe = decoders;
    auto *model = qobject_cast<QStandardItemModel *>(m_previewDecodingCombo->model());
    for (const PreviewDecoder &decoder : decoders) {
        const int index = m_previewDecodingCombo->findData(decoder.value);
        if (index < 0 || !model)
            continue;
        QStandardItem *item = model->item(index);
        QString tip = decoder.hint;
        if (!decoder.available) {
            // Недоступный вариант виден, но не выбирается; сохранённый прежде остаётся выбранным, пояснение ниже.
            item->setEnabled(false);
            item->setText(QStringLiteral("%1 (недоступно)").arg(decoder.title));
            tip += QStringLiteral("\nНедоступно: %1.").arg(decoder.reason);
        } else if (!decoder.reason.isEmpty()) {
            tip += decoder.value == QLatin1String("gpu") ? QStringLiteral("\nНа этой машине: %1.").arg(decoder.reason)
                                                         : QStringLiteral("\nНайдено: %1.").arg(decoder.reason);
        }
        item->setToolTip(tip);
    }
    updatePreviewHint();
}

void CameraSettingsDialog::updatePreviewHint()
{
    // Qt Multimedia выбирает декодер один раз, при запуске программы; вывод - тоже при запуске.
    const QString active = activePreviewDecoding();
    QString current = active;
    for (const PreviewDecoder &decoder : previewDecoders()) {
        if (decoder.value == active)
            current = decoder.title;
    }
    for (const PreviewDecoder &decoder : std::as_const(m_decoderProbe)) {
        if (decoder.value != active)
            continue;
        if (!decoder.available)
            current = QStringLiteral("%1 недоступно (%2), декодирует процессор").arg(decoder.title, decoder.reason);
        else if (decoder.value == QLatin1String("gpu") && !decoder.reason.isEmpty())
            current = QStringLiteral("%1: %2").arg(decoder.title, decoder.reason);
    }
    QString text = QStringLiteral("Декодирование и вывод применяются после перезапуска программы. Сейчас: %1; вывод %2.")
                       .arg(current, cameraGpuOutputAvailable() ? QStringLiteral("GPU") : QStringLiteral("CPU"));
    const QString chosen = m_previewDecodingCombo->currentData().toString();
    for (const PreviewDecoder &decoder : std::as_const(m_decoderProbe)) {
        if (decoder.value == chosen && !decoder.available)
            text += QStringLiteral("\nВыбранный вариант недоступен на этой машине: %1.").arg(decoder.reason);
    }
    m_previewRestartHint->setText(text);
}

QJsonObject CameraSettingsDialog::viewValues() const
{
    // Плеер и просмотр нужны только приложению: сохраняются у пользователя, ядру не уходят. Обычные параметры
    // плеера не записываются: пусто - по умолчанию.
    const MediaPlayer player = currentPlayer();
    const QString args = m_playerArgsEdit->text().trimmed();
    return QJsonObject{
        {QStringLiteral("player"), player.id},
        {QStringLiteral("player_args"), args == player.arguments ? QString() : args},
        {QStringLiteral("preview_transport"), m_previewTransportCombo->currentData().toString()},
        {QStringLiteral("preview_decoding"), m_previewDecodingCombo->currentData().toString()},
        {QStringLiteral("preview_output"), m_previewOutputCombo->currentData().toString()},
        {QStringLiteral("preview_fps"), m_previewFpsCombo->currentData().toInt()},
        {QStringLiteral("preview_resolution"), m_previewResolutionCombo->currentData().toString()},
    };
}

void CameraSettingsDialog::save()
{
    QString error;
    const QJsonObject settings = collectSettings(&error);
    if (!error.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Настройки камер"), error);
        return;
    }
    if (settings.value(QStringLiteral("camera_tree")).toArray().isEmpty()
        && QMessageBox::question(this, QStringLiteral("Сохранение"),
                                 QStringLiteral("Список камер пуст. Сохранить настройки без камер?"),
                                 QMessageBox::Yes | QMessageBox::No)
               != QMessageBox::Yes)
        return;
    m_buttonBox->button(QDialogButtonBox::Ok)->setEnabled(false);
    m_connection->request("PUT", QStringLiteral("/cameras/settings"), QJsonObject{{QStringLiteral("settings"), settings}}, {},
                          this, [this](const ApiResult &result) {
                              m_buttonBox->button(QDialogButtonBox::Ok)->setEnabled(m_loadError.isEmpty());
                              if (!result.ok) {
                                  // Отказ проверки ядра - предупреждение, остальное - ошибка записи.
                                  if (result.status == 400 || result.status == 422)
                                      QMessageBox::warning(this, QStringLiteral("Настройки камер"), result.message);
                                  else
                                      QMessageBox::critical(this, QStringLiteral("Ошибка"),
                                                            QStringLiteral("Не удалось сохранить настройки камер."));
                                  return;
                              }
                              saveCameraViewSettings(viewValues());
                              // Учётные данные по умолчанию хранятся вместе с учётными данными камер.
                              const QString defaultIid = defaultCredentialIid();
                              if (defaultIid == m_credentialSource->defaultIid()) {
                                  emit saved();
                                  accept();
                                  return;
                              }
                              m_buttonBox->button(QDialogButtonBox::Ok)->setEnabled(false);
                              m_credentialSource->saveDefault(defaultIid, this, [this](bool ok, const QString &message) {
                                  m_buttonBox->button(QDialogButtonBox::Ok)->setEnabled(m_loadError.isEmpty());
                                  if (!ok) {
                                      QMessageBox::warning(this, QStringLiteral("Настройки камер"), message);
                                      return;
                                  }
                                  emit saved();
                                  accept();
                              });
                          });
}

} // namespace dno
