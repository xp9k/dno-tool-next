#include "ui/settings/thumbnailsettings.h"

#include "ui/settings/veyonsettings.h"
#include "ui/settings/vncsettings.h"

#include "core/coreconnection.h"
#include "ui/settings/configwidgets.h"
#include "ui/common/hintlabel.h"
#include "ui/common/pending.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGuiApplication>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QToolButton>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <set>
#include <tuple>

namespace dno {

namespace {

constexpr double Mib = 1024.0 * 1024.0;
const QStringList Seconds{QStringLiteral("секунда"), QStringLiteral("секунды"), QStringLiteral("секунд")};

// Диапазоны настроек ресурсов (THUMBNAIL_RESOURCE_RANGES и THUMBNAIL_VNC_RANGES ядра).
constexpr qint64 CacheBytesMax = 1024LL * 1024 * 1024;
constexpr int CacheEntriesMax = 16384;
constexpr int SessionRecordsMax = 4096;
constexpr int MaxDimensionMax = 4096;
constexpr int VncSessionsMax = 256;
constexpr qint64 VncMemoryMax = 4LL * 1024 * 1024 * 1024;
constexpr double CaptureTimeoutMin = 0.1, CaptureTimeoutMax = 120.0;
constexpr double PollTimeoutMin = 0.01, PollTimeoutMax = 120.0;
constexpr double AuthBackoffMin = 0.1, AuthBackoffMax = 300.0;
constexpr int VariantsMax = 32;
constexpr qint64 ScreenPixelsMax = 64'000'000;

struct ScreenPreset {
    const char *label;
    qint64 pixels;
};
const ScreenPreset ScreenPresets[] = {
    {"Full HD 1920 x 1080", 2'073'600},
    {"4K UHD 3840 x 2160", 8'294'400},
    {"2 x 4K (два монитора)", 16'588'800},
    {"8K UHD 7680 x 4320", 33'177'600},
};
constexpr int ManualScreenIndex = 4;

QString pluralRu(double value, const QStringList &forms)
{
    // Дробное число - родительный падеж единственного числа.
    value = std::abs(value);
    if (value != std::floor(value))
        return forms.at(1);
    const qint64 number = qint64(value);
    if (number % 10 == 1 && number % 100 != 11)
        return forms.at(0);
    if (number % 10 >= 2 && number % 10 <= 4 && !(number % 100 >= 12 && number % 100 <= 14))
        return forms.at(1);
    return forms.at(2);
}

QString memoryMaximumHint(qint64 maximumBytes)
{
    return QStringLiteral("Максимум: %1 ГБ (%2 МБ). 1 МБ = 1024 x 1024 Б.")
        .arg(QString::number(maximumBytes / (1024.0 * 1024 * 1024), 'g', 6), QString::number(maximumBytes / Mib, 'g', 6));
}

QFormLayout *wrappedForm(QGroupBox *group)
{
    // Длинные подписи строк переносятся, а не расширяют строку.
    auto *form = new QFormLayout(group);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    return form;
}

// Переносимая надпись ровно по высоте текста при своей ширине: QLabel отдаёт раскладке высоту для
// ширины по умолчанию, и в окне шире или со шрифтом крупнее под текстом оставалась пустая строка.
class FitLabel : public QLabel
{
public:
    using QLabel::QLabel;

    QSize sizeHint() const override
    {
        QSize hint = QLabel::sizeHint();
        // До показа ширина ещё не своя (640 по умолчанию): обычная подсказка QLabel.
        if (isVisible() && width() > 0)
            hint.setHeight(heightForWidth(width()));
        return hint;
    }

    QSize minimumSizeHint() const override
    {
        QSize hint = QLabel::minimumSizeHint();
        if (isVisible() && width() > 0)
            hint.setHeight(heightForWidth(width()));
        return hint;
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QLabel::resizeEvent(event);
        if (event->size().width() != event->oldSize().width())
            updateGeometry();
    }
};

QLabel *wrappedLabel(const QString &text)
{
    auto *label = new FitLabel(text);
    label->setWordWrap(true);
    // Текст у верхнего края: высота переносимой надписи может оказаться больше текста, и по центру
    // над ним появлялась пустота.
    label->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    label->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    return label;
}

} // namespace

// --- SliderField ---------------------------------------------------------------------------

SliderField::SliderField(double minimum, double maximum, double step, Options options, QWidget *parent)
    : QWidget(parent), m_minimum(minimum), m_maximum(maximum), m_step(step), m_options(std::move(options)), m_value(minimum)
{
    m_slider = new QSlider(Qt::Horizontal);
    m_slider->setMinimumWidth(100);
    m_label = new QLabel;
    m_label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(m_slider, 1);
    layout->addWidget(m_label);
    setFocusProxy(m_slider);
    rebuildPoints();
    connect(m_slider, &QSlider::valueChanged, this, [this](int position) { setValue(m_points.value(position)); });
}

QString SliderField::format(double value) const
{
    if (!m_options.special.isEmpty() && value == m_minimum)
        return m_options.special;
    QString number;
    if (m_options.decimals) {
        number = locale().toString(value, 'f', m_options.decimals);
        // Незначащие нули и десятичный разделитель в конце убираются.
        const QString point = locale().decimalPoint();
        while (number.endsWith(QLatin1Char('0')))
            number.chop(1);
        while (number.endsWith(point))
            number.chop(point.size());
    } else {
        number = locale().toString(qint64(value));
    }
    if (!m_options.forms.isEmpty()) {
        const double rounded = std::round(value * std::pow(10, m_options.decimals)) / std::pow(10, m_options.decimals);
        return number + QLatin1Char(' ') + pluralRu(rounded, m_options.forms);
    }
    return number + m_options.suffix;
}

void SliderField::rebuildPoints()
{
    std::set<double> unique{m_minimum, m_maximum};
    if (!m_options.points.isEmpty()) {
        for (double point : std::as_const(m_options.points))
            if (m_minimum < point && point < m_maximum)
                unique.insert(point);
    } else {
        const qint64 first = qint64(std::floor(m_minimum / m_step)) + 1;
        const qint64 last = qint64(std::ceil(m_maximum / m_step));
        for (qint64 i = first; i < last; ++i)
            unique.insert(std::round(i * m_step * 1e6) / 1e6);
    }
    m_points = QList<double>(unique.begin(), unique.end());
    {
        const QSignalBlocker blocker(m_slider);
        m_slider->setRange(0, int(m_points.size()) - 1);
        m_slider->setSingleStep(1);
        m_slider->setPageStep(std::max(1, std::min(10, int(m_points.size()) / 10)));
    }
    int widest = 0;
    for (double point : std::as_const(m_points))
        widest = std::max(widest, fontMetrics().horizontalAdvance(format(point)));
    m_label->setMinimumWidth(widest + 4);
    sync();
}

void SliderField::sync()
{
    int nearest = 0;
    for (int i = 1; i < m_points.size(); ++i)
        if (std::abs(m_points.at(i) - m_value) < std::abs(m_points.at(nearest) - m_value))
            nearest = i;
    {
        const QSignalBlocker blocker(m_slider);
        m_slider->setValue(nearest);
    }
    const QString text = format(m_value);
    m_label->setText(text);
    m_slider->setAccessibleDescription(QStringLiteral("Текущее значение: %1").arg(text));
}

void SliderField::setValue(double value)
{
    value = std::max(m_minimum, std::min(m_maximum, value));
    if (!m_options.decimals)
        value = std::trunc(value);
    const bool changed = value != m_value;
    m_value = value;
    sync();
    if (changed)
        emit valueChanged(value);
}

void SliderField::setMaximum(double maximum)
{
    m_maximum = std::max(m_minimum, maximum);
    rebuildPoints();
    setValue(m_value);
}

void SliderField::setToolTipText(const QString &text)
{
    const QString step = m_options.stepDescription.isEmpty() ? format(m_step) : m_options.stepDescription;
    const QString full = QStringLiteral("%1\nШаг ползунка: %2.").arg(text, step).trimmed();
    setToolTip(full);
    m_slider->setToolTip(full);
    m_label->setToolTip(full);
}

// --- MegabyteField -------------------------------------------------------------------------

MegabyteField::MegabyteField(qint64 maximumBytes, int stepMb)
{
    const double maximumMb = maximumBytes / Mib;
    struct Band {
        int start;
        double end;
        int step;
    };
    QList<Band> bands;
    QList<double> points;
    QString description;
    if (stepMb == 8) {
        bands = {{8, 64, 8}, {80, 128, 16}, {160, 512, 32}, {640, maximumMb, 128}};
        points = {1.0, 2.0, 4.0};
        description = QStringLiteral("8 МБ до 64 МБ; 16 МБ до 128 МБ; 32 МБ до 512 МБ; 128 МБ выше");
    } else {
        bands = {{16, 512, 16}, {576, 1024, 64}, {1280, maximumMb, 256}};
        points = {1.0};
        description = QStringLiteral("16 МБ до 512 МБ; 64 МБ до 1024 МБ; 256 МБ выше");
    }
    for (const Band &band : std::as_const(bands))
        for (int value = band.start; value <= int(band.end); value += band.step)
            points.append(value);
    SliderField::Options options;
    options.decimals = 3;
    options.suffix = QStringLiteral(" МБ");
    options.points = points;
    options.stepDescription = description;
    m_control = new SliderField(1.0, maximumMb, stepMb, options);
    m_control->setToolTipText(QStringLiteral("1 МБ = 1024 x 1024 Б."));
    QObject::connect(m_control, &SliderField::valueChanged, m_control, [this] { m_dirty = true; });
}

void MegabyteField::setBytes(qint64 value)
{
    m_original = value;
    m_control->setValue(value / Mib);
    m_dirty = false;
}

qint64 MegabyteField::bytes() const
{
    return m_dirty ? qRound64(m_control->value() * Mib) : m_original;
}

// --- CollapsibleSection --------------------------------------------------------------------

CollapsibleSection::CollapsibleSection(QGroupBox *group, bool expanded, QWidget *parent) : QWidget(parent), m_group(group)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(2);
    m_toggle = new QToolButton;
    m_toggle->setCheckable(true);
    m_toggle->setChecked(expanded);
    m_toggle->setText(group->title());
    m_toggle->setAccessibleName(QStringLiteral("Секция %1").arg(group->title()));
    m_toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    connect(m_toggle, &QToolButton::toggled, this, &CollapsibleSection::apply);
    layout->addWidget(m_toggle);
    layout->addWidget(group);
    apply(expanded);
}

void CollapsibleSection::apply(bool expanded)
{
    // Сворачивание только скрывает поля: значения и доступность остаются.
    m_group->setVisible(expanded);
    m_toggle->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
}

void CollapsibleSection::setExpanded(bool expanded)
{
    m_toggle->setChecked(expanded);
}

bool CollapsibleSection::isExpanded() const
{
    return m_toggle->isChecked();
}

// --- ThumbnailConnectionWidget -------------------------------------------------------------

ThumbnailConnectionWidget::ThumbnailConnectionWidget(const QString &source, QWidget *parent) : QWidget(parent), m_source(source)
{
    const bool veyon = source == QLatin1String("veyon");
    // Пояснение и предупреждение - над формой, а не её строками: в форме переносимая надпись получает
    // высоту на строку больше текста, и под ней остаётся пустота.
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto *form = new QFormLayout;
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    form->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(wrappedLabel(
        (veyon ? QStringLiteral("Лимиты миниатюр Veyon при способе связи «Напрямую»: программа держит подключение к Veyon "
                                "Server каждого хоста. ")
               : QStringLiteral("Лимиты миниатюр VNC: программа держит подключение к серверу VNC каждого хоста. "))
        + QStringLiteral("Подключение хранит полный экран хоста между обновлениями, поэтому память зависит от числа "
                         "компьютеров и разрешения их мониторов, а не от размера карточки.")));
    m_warning = new QLabel;
    m_warning->setWordWrap(true);
    QFont bold = m_warning->font();
    bold.setBold(true);
    m_warning->setFont(bold);
    m_warning->setVisible(false);
    outer->addWidget(m_warning);
    outer->addSpacing(6);
    outer->addLayout(form);

    const auto slider = [this, form](const QString &title, const QString &key, double minimum, double maximum, double step,
                                     SliderField::Options options) {
        auto *control = new SliderField(minimum, maximum, step, std::move(options));
        QString name = title;
        while (name.endsWith(QLatin1Char(':')))
            name.chop(1);
        control->slider()->setAccessibleName(name);
        control->setToolTipText(QString());
        m_fields.insert(key, control);
        form->addRow(title, control);
        return control;
    };
    SliderField::Options sessionOptions;
    sessionOptions.forms = {QStringLiteral("сеанс"), QStringLiteral("сеанса"), QStringLiteral("сеансов")};
    SliderField *sessions = slider(QStringLiteral("Число сеансов:"), QStringLiteral("sessions"), 1, VncSessionsMax, 1, sessionOptions);
    sessions->setToolTipText(QStringLiteral(
        "Сколько подключений можно держать готовыми для обновления экранов.\nЕсли компьютеров больше, часть подключений "
        "придется создавать заново на каждом обновлении: миниатюры обновляются медленнее, а компьютеры получают лишнюю "
        "нагрузку. Ставьте не меньше числа компьютеров с этим источником и увеличивайте вместе с бюджетом памяти. Само "
        "это число не выделяет память заранее."));
    connect(sessions, &SliderField::valueChanged, this, &ThumbnailConnectionWidget::updateWarning);
    m_memory = new MegabyteField(VncMemoryMax, 16);
    m_fields.insert(QStringLiteral("memory"), m_memory->control());
    m_memory->control()->slider()->setAccessibleName(QStringLiteral("Бюджет памяти подключений"));
    m_memory->control()->setToolTipText(
        QStringLiteral("Память для экранов, которые хранят подключения: полные экраны всех компьютеров вместе, а не "
                       "маленькие миниатюры.\nЭкран Full HD занимает около 8 МБ, два монитора Full HD - около 16 МБ, экран "
                       "4K - около 32 МБ на компьютер. Нужно: размер экрана x число компьютеров, например для 30 "
                       "компьютеров Full HD - около 250 МБ, для 30 панелей 4K - около 1 ГБ.\nЕсли экраны не помещаются, "
                       "подключения закрываются и создаются заново на каждом обновлении, миниатюры приходят с задержкой.")
        + (veyon ? QString() : QStringLiteral(" Сервер kmsvnc присылает уменьшенный кадр, и его подключение занимает намного меньше."))
        + QStringLiteral("\nВо время обновления каждый поток захвата дополнительно использует рабочую память, в бюджет она "
                         "не входит. Память не выделяется заранее.\n")
        + memoryMaximumHint(VncMemoryMax));
    form->addRow(QStringLiteral("Бюджет памяти:"), m_memory->control());
    SliderField::Options timeoutOptions;
    timeoutOptions.decimals = 1;
    timeoutOptions.forms = Seconds;
    SliderField *captureTimeout = slider(QStringLiteral("Ожидание кадра:"), QStringLiteral("capture_timeout"), CaptureTimeoutMin,
                                         CaptureTimeoutMax, 0.5, timeoutOptions);
    captureTimeout->setToolTipText(QStringLiteral(
        "Сколько времени дать на подключение к компьютеру, получение экрана и подготовку одной миниатюры.\nЕсли кадр не "
        "удалось получить вовремя, вместо старой картинки показывается статусная иконка. Увеличьте время для медленных "
        "компьютеров или сети; слишком большое значение задерживает обработку недоступных компьютеров."));
    SliderField *authBackoff = slider(QStringLiteral("Пауза после ошибки доступа:"), QStringLiteral("auth_backoff"), AuthBackoffMin,
                                      AuthBackoffMax, 5, timeoutOptions);
    authBackoff->setToolTipText(
        (veyon ? QStringLiteral("Сколько ждать перед повторной попыткой после ошибки доступа, например если Veyon Server не "
                                "принял ключ.\n")
               : QStringLiteral("Сколько ждать перед повторной попыткой после ошибки доступа, например неверного пароля VNC.\n"))
        + QStringLiteral("Пауза защищает удаленный компьютер от частых неудачных входов; при повторных ошибках она "
                         "увеличивается автоматически."));
    SliderField::Options variantOptions;
    variantOptions.forms = {QStringLiteral("вариант"), QStringLiteral("варианта"), QStringLiteral("вариантов")};
    SliderField *variants = slider(QStringLiteral("Вариантов на сеанс:"), QStringLiteral("variants"), 1, VariantsMax, 1, variantOptions);
    variants->setToolTipText(QStringLiteral(
        "Сколько версий одной миниатюры хранить для одного подключения, например для разных размеров карточек в "
        "приложении и браузере.\nБольше версий уменьшает повторную подготовку картинок, но занимает больше памяти. Это "
        "разные размеры одного экрана, а не история снимков."));
    SliderField::Options pollOptions;
    pollOptions.decimals = 3;
    pollOptions.forms = Seconds;
    for (int i = 1; i <= 20; ++i)
        pollOptions.points.append(i / 20.0);
    for (int i = 3; i <= 20; ++i)
        pollOptions.points.append(i / 2.0);
    for (int i = 15; i <= 120; i += 5)
        pollOptions.points.append(i);
    pollOptions.stepDescription = QStringLiteral("0,05 с до 1 с; 0,5 с до 10 с; 5 с выше");
    SliderField *poll = slider(QStringLiteral("Ожидание обновления экрана:"), QStringLiteral("poll_timeout"), PollTimeoutMin,
                               PollTimeoutMax, 0.05, pollOptions);
    poll->setToolTipText(QStringLiteral(
        "Как долго ждать изменений экрана, когда первый кадр уже получен (сервер kmsvnc отвечает сразу).\nНеподвижный "
        "экран не считается ошибкой: при живом соединении сохраняется текущая картинка. Долгое ожидание может задерживать "
        "обработку других компьютеров. Не может быть больше времени из настройки «Ожидание кадра»."));
    connect(captureTimeout, &SliderField::valueChanged, this,
            [poll](double maximum) { poll->setMaximum(std::min(maximum, PollTimeoutMax)); });
    m_screen = new QComboBox;
    for (const ScreenPreset &preset : ScreenPresets)
        m_screen->addItem(QString::fromUtf8(preset.label), preset.pixels);
    m_screen->addItem(QStringLiteral("Другая площадь (МП)"), QVariant());
    m_screen->setToolTip(QStringLiteral(
        "Самый большой полный экран, который разрешено получать. Все мониторы одного компьютера считаются вместе.\nFull HD "
        "- около 2,1 МП, 4K - 8,3 МП, два монитора 4K - 16,6 МП. Если экран больше лимита, миниатюра не получится. "
        "Увеличение разрешает большие экраны, но требует больше памяти."));
    connect(m_screen, &QComboBox::currentIndexChanged, this, &ThumbnailConnectionWidget::updateScreenControls);
    form->addRow(QStringLiteral("Площадь исходного экрана:"), m_screen);
    SliderField::Options mpOptions;
    mpOptions.decimals = 3;
    mpOptions.suffix = QStringLiteral(" МП");
    SliderField *screenMp = slider(QStringLiteral("Площадь, МП:"), QStringLiteral("screen_mp"), 1.0, ScreenPixelsMax / 1'000'000.0, 1,
                                   mpOptions);
    screenMp->setToolTipText(QStringLiteral(
        "Свой предел суммарной площади всех мониторов одного компьютера. Доступен при выборе «Другая площадь». 1 МП - "
        "миллион пикселей.\nНапример, для двух мониторов 4K нужно не меньше 16,6 МП."));
    setValues(QJsonObject(), SessionRecordsMax);
}

void ThumbnailConnectionWidget::setValues(const QJsonObject &group, int sessionRecords)
{
    SliderField *sessions = m_fields.value(QStringLiteral("sessions"));
    sessions->setMaximum(std::min(sessionRecords, VncSessionsMax));
    sessions->setValue(group.value(QStringLiteral("max_sessions")).toDouble(32));
    m_memory->setBytes(group.value(QStringLiteral("memory_budget_bytes")).toInteger(512LL * 1024 * 1024));
    SliderField *capture = m_fields.value(QStringLiteral("capture_timeout"));
    capture->setValue(group.value(QStringLiteral("capture_timeout_sec")).toDouble(10));
    SliderField *poll = m_fields.value(QStringLiteral("poll_timeout"));
    poll->setMaximum(std::min(capture->value(), PollTimeoutMax));
    poll->setValue(group.value(QStringLiteral("poll_timeout_sec")).toDouble(0.2));
    m_fields.value(QStringLiteral("auth_backoff"))->setValue(group.value(QStringLiteral("auth_backoff_sec")).toDouble(30));
    m_fields.value(QStringLiteral("variants"))->setValue(group.value(QStringLiteral("max_image_variants")).toDouble(4));
    setScreenPixels(group.value(QStringLiteral("max_screen_pixels")).toInteger(33'177'600));
    updateWarning();
}

void ThumbnailConnectionWidget::setHostCount(int hosts)
{
    m_hosts = hosts;
    updateWarning();
}

void ThumbnailConnectionWidget::updateWarning()
{
    const int sessions = int(m_fields.value(QStringLiteral("sessions"))->value());
    const bool short_ = m_hosts > sessions;
    m_warning->setText(short_ ? QStringLiteral("Хостов с этим источником: %1, сеансов: %2. Подключения не помещаются и "
                                               "пересоздаются на каждом обновлении: поставьте сеансов не меньше числа хостов "
                                               "и увеличьте бюджет памяти.")
                                    .arg(m_hosts)
                                    .arg(sessions)
                              : QString());
    m_warning->setVisible(short_);
}

void ThumbnailConnectionWidget::setMachineLocked(bool locked)
{
    m_machineLocked = locked;
    const QString reason = locked ? QStringLiteral("Параметр принадлежит службе: изменить его может администратор.") : QString();
    for (SliderField *field : std::as_const(m_fields)) {
        field->setEnabled(!locked);
        if (locked)
            field->setToolTip(reason);
    }
    m_screen->setEnabled(!locked);
    if (locked)
        m_screen->setToolTip(reason);
    updateScreenControls();
}

void ThumbnailConnectionWidget::setScreenPixels(qint64 pixels)
{
    const int index = m_screen->findData(pixels);
    if (index >= 0) {
        m_screen->setCurrentIndex(index);
    } else {
        m_screen->setCurrentIndex(ManualScreenIndex);
        m_fields.value(QStringLiteral("screen_mp"))->setValue(pixels / 1'000'000.0);
    }
    updateScreenControls();
}

void ThumbnailConnectionWidget::updateScreenControls()
{
    m_fields.value(QStringLiteral("screen_mp"))->setEnabled(!m_machineLocked && m_screen->currentIndex() == ManualScreenIndex);
}

qint64 ThumbnailConnectionWidget::screenPixels() const
{
    if (m_screen->currentIndex() == ManualScreenIndex)
        return qRound64(m_fields.value(QStringLiteral("screen_mp"))->value() * 1'000'000);
    const QVariant pixels = m_screen->currentData();
    return pixels.isValid() ? pixels.toLongLong() : 33'177'600;
}

QJsonObject ThumbnailConnectionWidget::values() const
{
    const auto value = [this](const char *key) { return m_fields.value(QLatin1String(key))->value(); };
    return QJsonObject{{QStringLiteral("max_sessions"), qint64(value("sessions"))},
                       {QStringLiteral("memory_budget_bytes"), m_memory->bytes()},
                       {QStringLiteral("capture_timeout_sec"), value("capture_timeout")},
                       {QStringLiteral("poll_timeout_sec"), value("poll_timeout")},
                       {QStringLiteral("auth_backoff_sec"), value("auth_backoff")},
                       {QStringLiteral("max_image_variants"), qint64(value("variants"))},
                       {QStringLiteral("max_screen_pixels"), screenPixels()}};
}

// --- ThumbnailConfigWidget -----------------------------------------------------------------

SliderField *ThumbnailConfigWidget::sliderRow(QFormLayout *form, const QString &title, const QString &key, double minimum,
                                              double maximum, double step, SliderField::Options options)
{
    auto *control = new SliderField(minimum, maximum, step, std::move(options));
    QString name = title;
    while (name.endsWith(QLatin1Char(':')))
        name.chop(1);
    control->slider()->setAccessibleName(name);
    control->setToolTipText(QString());
    m_fields.insert(key, control);
    form->addRow(title, control);
    return control;
}

ThumbnailConfigWidget::ThumbnailConfigWidget(const QJsonObject &settings, QWidget *parent) : QWidget(parent)
{
    const QJsonObject resources = settings.value(QStringLiteral("resources")).toObject();
    auto *layout = new QVBoxLayout(this);
    // Поля задаёт окно (или вкладка), иначе содержимое сдвинуто от краёв вдвое.
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(wrappedLabel(QStringLiteral(
        "Общие настройки миниатюр для приложения и веб-интерфейса. Они не меняют команды и удаленное управление. "
        "Источник и сжатие кадров хостов нод задаются на ноде-владельце.")));
    layout->addSpacing(6);

    auto *captureGroup = new QGroupBox(QStringLiteral("Источник и обновление"));
    QFormLayout *captureForm = wrappedForm(captureGroup);
    m_backend = new QComboBox;
    m_backend->addItem(QStringLiteral("Veyon"), QStringLiteral("veyon"));
    m_backend->addItem(QStringLiteral("VNC"), QStringLiteral("vnc"));
    m_backend->setToolTip(QStringLiteral(
        "Откуда получать снимки экранов: через Veyon или напрямую через VNC.\n"
        "Выбирайте службу, которая настроена на удаленных компьютерах. Для отдельного компьютера источник можно "
        "выбрать в его свойствах.\nПри ошибке программа не переключается на другой источник сама."));
    // Кнопка настроек и строка состояния - только выбранного источника: связь и лимиты подключений
    // у каждого источника свои и правятся в окне его настроек.
    auto *sourceRow = new QWidget;
    auto *sourceLayout = new QHBoxLayout(sourceRow);
    sourceLayout->setContentsMargins(0, 0, 0, 0);
    sourceLayout->addWidget(m_backend, 1);
    m_settingsButton = new QPushButton;
    connect(m_settingsButton, &QPushButton::clicked, this,
            [this] { emit sourceSettingsRequested(m_backend->currentData().toString()); });
    sourceLayout->addWidget(m_settingsButton);
    captureForm->addRow(QStringLiteral("Источник по умолчанию:"), sourceRow);
    m_sourceStatus = new HintLabel;
    captureForm->addRow(QString(), m_sourceStatus);
    m_sourceWarning = new QLabel;
    m_sourceWarning->setWordWrap(true);
    QFont bold = m_sourceWarning->font();
    bold.setBold(true);
    m_sourceWarning->setFont(bold);
    captureForm->addRow(QString(), m_sourceWarning);
    m_captureForm = captureForm;
    SliderField::Options secondsOptions;
    secondsOptions.forms = Seconds;
    SliderField *interval = sliderRow(captureForm, QStringLiteral("Интервал обновления:"), QStringLiteral("interval"), 1, 60, 1,
                                      secondsOptions);
    interval->setToolTipText(QStringLiteral(
        "Как часто запрашивать новую миниатюру каждого компьютера.\nМеньший интервал дает более свежую картинку, но "
        "увеличивает нагрузку на сеть и процессор. Для большого списка компьютеров выбирайте больший интервал."));
    SliderField::Options staggerOptions;
    staggerOptions.decimals = 1;
    staggerOptions.forms = Seconds;
    staggerOptions.special = QStringLiteral("Выключен");
    SliderField *stagger = sliderRow(captureForm, QStringLiteral("Разброс старта:"), QStringLiteral("stagger"), 0.0, 30.0, 0.5,
                                     staggerOptions);
    stagger->setToolTipText(QStringLiteral(
        "Распределяет первые запросы по времени, чтобы все компьютеры не начинали передавать экраны одновременно.\n"
        "Полезно для большого списка: снижает начальную нагрузку, но первые картинки появляются не сразу. Ноль - "
        "начинать без задержки. Интервал последующих обновлений не меняется."));
    m_requireOnline = new QCheckBox(QStringLiteral("Получать кадры только от онлайн-хостов"));
    m_requireOnline->setToolTip(QStringLiteral(
        "Включено: получать миниатюры только от компьютеров, которые отвечают на проверку доступности SSH.\n"
        "Выключите, если VNC работает, а SSH отключен или заблокирован: программа все равно попробует получить экран. "
        "Обычный статус компьютера от этого не меняется."));
    captureForm->addRow(m_requireOnline);
    layout->addWidget(captureGroup);

    auto *cacheGroup = new QGroupBox(QStringLiteral("Общий кэш"));
    QFormLayout *cacheForm = wrappedForm(cacheGroup);
    m_cacheBytes = new MegabyteField(CacheBytesMax, 8);
    m_fields.insert(QStringLiteral("cache_memory"), m_cacheBytes->control());
    m_cacheBytes->control()->slider()->setAccessibleName(QStringLiteral("Бюджет общего кэша"));
    m_cacheBytes->control()->setToolTipText(
        QStringLiteral("Сколько оперативной памяти можно использовать для временных готовых миниатюр всех компьютеров вместе.\n"
                       "Один кадр могут использовать приложение, браузер и ноды без повторного получения и подготовки картинки.\n"
                       "Это не история: изображения не сохраняются на диск и не показываются после потери связи.\n"
                       "Память не выделяется заранее. При заполнении убираются давно неиспользуемые картинки; маленький "
                       "бюджет означает больше повторных запросов, а не худшее качество.\n")
        + memoryMaximumHint(CacheBytesMax));
    cacheForm->addRow(QStringLiteral("Бюджет памяти:"), m_cacheBytes->control());
    layout->addWidget(cacheGroup);

    auto *imageGroup = new QGroupBox(QStringLiteral("Изображение"));
    QFormLayout *imageForm = wrappedForm(imageGroup);
    const int maxDimension = std::min(resources.value(QStringLiteral("max_thumbnail_dimension")).toInt(2048), MaxDimensionMax);
    SliderField::Options pxOptions;
    pxOptions.suffix = QStringLiteral(" px");
    SliderField *width = sliderRow(imageForm, QStringLiteral("Ширина по умолчанию:"), QStringLiteral("width"), 1, maxDimension, 16,
                                   pxOptions);
    width->setToolTipText(QStringLiteral(
        "Базовая ширина миниатюры в пикселях и ширина карточки в браузере.\nБольше - крупнее и подробнее картинка, но "
        "больше расход сети и памяти. Размер карточек в самом приложении меняется на панели списка.\nФактический размер "
        "получаемого кадра также зависит от множителя разрешения и максимальной стороны в разделе «Дополнительно»."));
    SliderField::Options scaleOptions;
    scaleOptions.suffix = QStringLiteral("x");
    SliderField *scale = sliderRow(imageForm, QStringLiteral("Множитель разрешения:"), QStringLiteral("scale"), 1, 4, 1, scaleOptions);
    scale->setToolTipText(QStringLiteral(
        "Насколько крупнее получать изображение относительно карточки. Например, для ширины 128 px множитель 2x "
        "запрашивает 256 px.\nБольший множитель делает текст четче, но увеличивает расход памяти и сети. Для экономии "
        "ресурсов выбирайте 1x или 2x."));
    m_format = new QComboBox;
    m_format->addItem(QStringLiteral("PNG (без потерь)"), QStringLiteral("png"));
    m_format->addItem(QStringLiteral("JPEG"), QStringLiteral("jpeg"));
    m_format->setToolTip(QStringLiteral(
        "PNG сохраняет четкие буквы и линии без потери качества, но картинки могут занимать больше места.\nJPEG обычно "
        "уменьшает расход сети, но может размывать мелкий текст. Выбирайте его, если скорость передачи важнее идеальной "
        "четкости."));
    imageForm->addRow(QStringLiteral("Формат кадра:"), m_format);
    SliderField::Options percentOptions;
    percentOptions.suffix = QStringLiteral("%");
    SliderField *quality = sliderRow(imageForm, QStringLiteral("Качество JPEG:"), QStringLiteral("quality"), 0, 100, 5, percentOptions);
    quality->setToolTipText(QStringLiteral(
        "Качество картинки при выбранном JPEG. Больше - четче изображение, но больше передаваемых данных; меньше - "
        "меньше трафик и больше искажений.\nНачните с 70-85. Даже 100 не делает JPEG форматом без потерь. На картинки PNG "
        "эта настройка не влияет."));
    SliderField *compression = sliderRow(imageForm, QStringLiteral("Сжатие PNG:"), QStringLiteral("compression"), 0, 9, 1);
    compression->setToolTipText(QStringLiteral(
        "Насколько сильно уменьшать размер файлов PNG перед передачей.\nКачество не меняется: буквы и детали сохраняются "
        "при любом значении. Большее сжатие экономит сеть, но сильнее нагружает процессор и может замедлять подготовку "
        "кадров. На JPEG не влияет."));
    m_imageSection = new CollapsibleSection(imageGroup, false);
    layout->addWidget(m_imageSection);

    auto *advancedGroup = new QGroupBox(QStringLiteral("Дополнительно"));
    QFormLayout *advancedForm = wrappedForm(advancedGroup);
    SliderField::Options entryOptions;
    entryOptions.forms = {QStringLiteral("запись"), QStringLiteral("записи"), QStringLiteral("записей")};
    SliderField *cacheEntries = sliderRow(advancedForm, QStringLiteral("Записей общего кэша:"), QStringLiteral("cache_entries"), 1,
                                          CacheEntriesMax, 64, entryOptions);
    cacheEntries->setToolTipText(QStringLiteral(
        "Сколько готовых картинок можно временно оставить в памяти. У одного компьютера их может быть несколько: для "
        "разных размеров карточек.\nПри достижении лимита старые неиспользуемые картинки удаляются. Ограничение действует "
        "вместе с бюджетом памяти: останавливает рост кэша по количеству, а не по размеру в МБ."));
    SliderField *sessionRecords = sliderRow(advancedForm, QStringLiteral("Записей реестра сеансов:"), QStringLiteral("session_records"),
                                            1, SessionRecordsMax, 16, entryOptions);
    sessionRecords->setToolTipText(QStringLiteral(
        "Сколько разных подключений миниатюр приложение может учитывать одновременно для Veyon и VNC вместе.\nЕсли все "
        "места заняты, сбор для новых компьютеров откладывается. Не может быть меньше числа сеансов источника (настройки "
        "VNC и Veyon). Это не число рабочих потоков; обычно настройку менять не требуется."));
    SliderField *maxSide = sliderRow(advancedForm, QStringLiteral("Макс. сторона миниатюры:"), QStringLiteral("max_dimension"), 1,
                                     MaxDimensionMax, 64, pxOptions);
    maxSide->setToolTipText(QStringLiteral(
        "Наибольшая допустимая ширина или высота готовой миниатюры. Это не разрешение удаленного монитора.\nОграничение "
        "защищает программу от слишком крупных картинок. Обычные запросы с большим множителем вписываются в этот размер; "
        "меньший предел экономит сеть и память, но снижает детализацию."));
    connect(maxSide, &SliderField::valueChanged, width, &SliderField::setMaximum);
    m_advancedSection = new CollapsibleSection(advancedGroup, false);
    layout->addWidget(m_advancedSection);

    auto *displayGroup = new QGroupBox(QStringLiteral("Отображение в списке"));
    // Переносимая надпись - под формой, а не строкой формы: в форме она получает высоту на строку
    // больше текста, и под ней остаётся пустота.
    auto *displayLayout = new QVBoxLayout(displayGroup);
    auto *displayForm = new QFormLayout;
    displayForm->setRowWrapPolicy(QFormLayout::WrapLongRows);
    displayForm->setContentsMargins(0, 0, 0, 0);
    displayLayout->addLayout(displayForm);
    m_style = new QComboBox;
    m_style->addItem(QStringLiteral("В рамке монитора"), QStringLiteral("monitor"));
    m_style->addItem(QStringLiteral("Одна картинка"), QStringLiteral("plain"));
    m_style->setToolTip(QStringLiteral(
        "Показывать экран в рамке монитора или без рамки. Меняется только внешний вид карточки: качество получаемых "
        "кадров и расход сети от этого не меняются. Кнопка рамки на панели списка переключает эту же настройку."));
    displayForm->addRow(QStringLiteral("Стиль:"), m_style);
    displayLayout->addWidget(wrappedLabel(QStringLiteral(
        "Показ миниатюр и размер карточек переключаются на панели списка. Кнопка рамки на панели меняет этот же параметр "
        "стиля.")));
    layout->addWidget(displayGroup);
    layout->addStretch(1);

    for (const auto &[key, combo] : {std::pair{"backend", m_backend}, std::pair{"format", m_format}, std::pair{"style", m_style}})
        combo->setCurrentIndex(std::max(0, combo->findData(settings.value(QLatin1String(key)).toString())));
    interval->setValue(settings.value(QStringLiteral("interval_sec")).toDouble(5));
    stagger->setValue(settings.value(QStringLiteral("stagger_sec")).toDouble(3));
    width->setValue(settings.value(QStringLiteral("width")).toDouble(128));
    quality->setValue(settings.value(QStringLiteral("quality")).toDouble(75));
    compression->setValue(settings.value(QStringLiteral("compression")).toDouble(3));
    scale->setValue(settings.value(QStringLiteral("scale")).toDouble(2));
    m_requireOnline->setChecked(settings.value(QStringLiteral("require_online")).toBool(true));
    m_cacheBytes->setBytes(resources.value(QStringLiteral("cache_bytes")).toInteger(33'554'432));
    cacheEntries->setValue(resources.value(QStringLiteral("cache_entries")).toDouble(512));
    sessionRecords->setValue(resources.value(QStringLiteral("max_session_records")).toDouble(256));
    maxSide->setValue(resources.value(QStringLiteral("max_thumbnail_dimension")).toDouble(2048));
    connect(m_format, &QComboBox::currentIndexChanged, this, &ThumbnailConfigWidget::updateFormatControls);
    connect(m_backend, &QComboBox::currentIndexChanged, this, &ThumbnailConfigWidget::updateSourceView);
    updateFormatControls();
    updateSourceView();
}

void ThumbnailConfigWidget::setMachineLocked(bool locked)
{
    m_machineLocked = locked;
    const QString reason = locked ? QStringLiteral("Параметр принадлежит службе: изменить его может администратор.") : QString();
    for (const QString &key : {QStringLiteral("cache_memory"), QStringLiteral("cache_entries"), QStringLiteral("session_records"),
                               QStringLiteral("max_dimension")}) {
        if (SliderField *field = m_fields.value(key)) {
            field->setEnabled(!locked);
            if (locked)
                field->setToolTip(reason);
        }
    }
}

bool ThumbnailConfigWidget::isSourceRowVisible(QWidget *field) const
{
    return m_captureForm->isRowVisible(field);
}

void ThumbnailConfigWidget::setSourceState(const QJsonObject &state)
{
    m_state = state;
    updateSourceView();
}

void ThumbnailConfigWidget::updateSourceView()
{
    const QString source = m_backend->currentData().toString();
    const bool veyon = source == QLatin1String("veyon");
    m_settingsButton->setText(veyon ? QStringLiteral("Настройки Veyon…") : QStringLiteral("Настройки VNC…"));
    m_settingsButton->setToolTip(veyon ? QStringLiteral("Способ связи, ключи и лимиты подключений миниатюр Veyon (вкладка «Миниатюры»).")
                                       : QStringLiteral("Порт, пароль и лимиты подключений миниатюр VNC (вкладка «Миниатюры»)."));
    if (m_state.isEmpty()) {
        m_captureForm->setRowVisible(m_sourceStatus, false);
        m_captureForm->setRowVisible(m_sourceWarning, false);
        return;
    }
    const QJsonObject settings = m_state.value(QStringLiteral("settings")).toObject();
    const QJsonObject hosts = m_state.value(QStringLiteral("hosts")).toObject();
    const QString transport = m_state.value(QStringLiteral("veyon_transport")).toString(QStringLiteral("native"));
    const int count = hosts.value(source).toInt();
    const int sessions = settings.value(source).toObject().value(QStringLiteral("max_sessions")).toInt(32);
    const bool available = m_state.value(QStringLiteral("backends")).toObject().value(source).toBool(true);
    // Veyon через WebAPI или командную строку: подключения держит служба Veyon, лимит - её.
    const bool connections = !veyon || transport == QLatin1String("native");
    QString text;
    if (veyon && transport == QLatin1String("webapi"))
        text = QStringLiteral("Через WebAPI локальной службы Veyon. Хостов: %1. Действует лимит соединений WebAPI из "
                              "настроек Veyon.").arg(count);
    else if (veyon && transport == QLatin1String("cli"))
        text = QStringLiteral("Через командную строку Veyon, миниатюры через WebAPI. Хостов: %1. Действует лимит "
                              "соединений WebAPI из настроек Veyon.").arg(count);
    else
        text = QStringLiteral("%1Хостов: %2, сеансов: %3.")
                   .arg(veyon ? QStringLiteral("Напрямую к Veyon Server хостов. ") : QString())
                   .arg(count)
                   .arg(sessions);
    if (!available)
        text += veyon && transport == QLatin1String("native") ? QStringLiteral(" Закрытый ключ Veyon не найден: миниатюры Veyon не придут.")
                                                               : QStringLiteral(" Источник сейчас недоступен.");
    // Хосты со своим источником в свойствах: его настройки открываются при выборе этого источника.
    const QString other = veyon ? QStringLiteral("vnc") : QStringLiteral("veyon");
    const int others = hosts.value(other).toInt();
    if (others > 0)
        text += QStringLiteral(" Ещё у %1 %2 свой источник %3 (задан в свойствах хоста).")
                    .arg(others)
                    .arg(others % 10 == 1 && others % 100 != 11 ? QStringLiteral("хоста") : QStringLiteral("хостов"))
                    .arg(veyon ? QStringLiteral("VNC") : QStringLiteral("Veyon"));
    m_sourceStatus->setText(text);
    m_captureForm->setRowVisible(m_sourceStatus, true);
    const bool short_ = connections && count > sessions;
    m_sourceWarning->setText(short_ ? QStringLiteral("Хостов больше, чем сеансов: подключения пересоздаются на каждом обновлении, "
                                                     "миниатюры приходят с задержкой. Увеличьте число сеансов и бюджет памяти в "
                                                     "настройках %1.")
                                          .arg(veyon ? QStringLiteral("Veyon") : QStringLiteral("VNC"))
                                    : QString());
    m_captureForm->setRowVisible(m_sourceWarning, short_);
}

void ThumbnailConfigWidget::updateFormatControls()
{
    const bool jpeg = m_format->currentData().toString() == QLatin1String("jpeg");
    m_fields.value(QStringLiteral("quality"))->setEnabled(jpeg);
    m_fields.value(QStringLiteral("compression"))->setEnabled(!jpeg);
}

QJsonObject ThumbnailConfigWidget::values() const
{
    const auto integer = [this](const char *key) { return qint64(m_fields.value(QLatin1String(key))->value()); };
    const auto real = [this](const char *key) { return m_fields.value(QLatin1String(key))->value(); };
    // Лимиты подключений источников (группы vnc, veyon) сохраняют окна настроек источников.
    return QJsonObject{
        {QStringLiteral("backend"), m_backend->currentData().toString()},
        {QStringLiteral("interval_sec"), integer("interval")},
        {QStringLiteral("stagger_sec"), real("stagger")},
        {QStringLiteral("width"), integer("width")},
        {QStringLiteral("format"), m_format->currentData().toString()},
        {QStringLiteral("quality"), integer("quality")},
        {QStringLiteral("compression"), integer("compression")},
        {QStringLiteral("scale"), integer("scale")},
        {QStringLiteral("style"), m_style->currentData().toString()},
        {QStringLiteral("require_online"), m_requireOnline->isChecked()},
        {QStringLiteral("resources"),
         QJsonObject{{QStringLiteral("cache_bytes"), m_cacheBytes->bytes()},
                     {QStringLiteral("cache_entries"), integer("cache_entries")},
                     {QStringLiteral("max_session_records"), integer("session_records")},
                     {QStringLiteral("max_thumbnail_dimension"), integer("max_dimension")}}},
    };
}

// --- ThumbnailSettingsDialog ---------------------------------------------------------------

ThumbnailSettingsDialog::ThumbnailSettingsDialog(CoreConnection *connection, const QJsonObject &settings, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Миниатюры экранов"));
    setMinimumWidth(520);
    auto *layout = new QVBoxLayout(this);
    // Окно растёт вместе с группами: прокрутка вместо растяжения, кнопки внизу всегда.
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    m_widget = new ThumbnailConfigWidget(settings);
    m_widget->setMachineLocked(connection && !connection->canManageMachine());
    // Связь и лимиты подключений источника - в окне его настроек.
    connect(m_widget, &ThumbnailConfigWidget::sourceSettingsRequested, this, &ThumbnailSettingsDialog::openSourceSettings);
    scroll->setWidget(m_widget);
    layout->addWidget(scroll, 1);
    m_buttons = new QDialogButtonBox;
    m_buttons->addButton(QStringLiteral("Сохранить"), QDialogButtonBox::AcceptRole);
    m_buttons->addButton(QStringLiteral("Отмена"), QDialogButtonBox::RejectRole);
    connect(m_buttons, &QDialogButtonBox::accepted, this, &ThumbnailSettingsDialog::accept);
    connect(m_buttons, &QDialogButtonBox::rejected, this, &ThumbnailSettingsDialog::reject);
    layout->addWidget(m_buttons);

    // QScrollArea ограничивает свой sizeHint десятком строк текста, и без явного размера окно
    // открывается маленьким (шрифт и стиль МОС): размер берётся у самих виджетов.
    fitToContent();
    // Раскрытая или свёрнутая группа меняет высоту содержимого, окно следует за ней.
    for (CollapsibleSection *section : {m_widget->imageSection(), m_widget->advancedSection()}) {
        if (section == nullptr)
            continue;
        connect(section->toggle(), &QToolButton::toggled, this, [this] {
            QTimer::singleShot(0, this, [this] {
                m_widget->updateGeometry();
                fitToContent();
            });
        });
    }
}

void ThumbnailSettingsDialog::openSourceSettings(const QString &source)
{
    if (!m_connection)
        return;
    if (source == QLatin1String("veyon")) {
        VeyonSettingsDialog dialog(m_connection, this);
        dialog.showThumbnailsTab();
        dialog.exec();
        refreshSourceState();
        return;
    }
    m_connection->get(QStringLiteral("/vnc/settings"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::warning(this, QStringLiteral("Настройки VNC"), result.message);
            return;
        }
        VncSettingsDialog dialog(m_connection, result.object(), this);
        dialog.showThumbnailsTab();
        dialog.exec();
        refreshSourceState();
    });
}

void ThumbnailSettingsDialog::refreshSourceState()
{
    if (!m_connection)
        return;
    m_connection->get(QStringLiteral("/thumbnails/settings"), this, [this](const ApiResult &result) {
        if (result.ok)
            m_widget->setSourceState(result.object());
    });
}

void ThumbnailSettingsDialog::fitToContent()
{
    const QScreen *screen = this->screen() ? this->screen() : QGuiApplication::primaryScreen();
    const QRect available = screen ? screen->availableGeometry() : QRect(0, 0, 1280, 800);
    const QSize content = m_widget->sizeHint();
    const QMargins margins = layout()->contentsMargins();
    const int scrollBar = style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, this);
    const int width = qMax(minimumWidth(), content.width() + scrollBar + margins.left() + margins.right());
    const int height = content.height() + layout()->spacing() + m_buttons->sizeHint().height() + margins.top() + margins.bottom();
    resize(qMin(width, available.width() * 9 / 10), qMin(height, available.height() * 85 / 100));
}

void ThumbnailSettingsDialog::accept()
{
    if (m_saving)
        return;
    m_saving = true;
    m_connection->request(QByteArrayLiteral("PUT"), QStringLiteral("/thumbnails/settings"),
                          QJsonObject{{QStringLiteral("changes"), m_widget->values()}}, {}, this, [this](const ApiResult &result) {
                              m_saving = false;
                              if (result.ok) {
                                  QDialog::accept();
                                  return;
                              }
                              // Неверные значения - общий текст; ошибка записи файла - как есть.
                              QMessageBox::warning(this, QStringLiteral("Миниатюры"),
                                                   result.code == QLatin1String("storage") || result.status == 403
                                                       ? result.message
                                                       : QStringLiteral("Неверные настройки миниатюр"));
                          });
}

} // namespace dno
