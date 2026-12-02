#include "ui/hosts/kdeconfig.h"

#include "core/coreconnection.h"
#include "ui/common/icons.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCloseEvent>
#include <QColorDialog>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace dno {

namespace {

const QStringList &navigationTitles()
{
    static const QStringList titles = {
        QStringLiteral("Обзор"),
        QStringLiteral("Ограничения доступа"),
        QStringLiteral("Оформление"),
        QStringLiteral("Приложения"),
        QStringLiteral("Экспертные параметры"),
        QStringLiteral("Изменения"),
        QStringLiteral("Восстановление"),
    };
    return titles;
}

QLabel *plainLabel(const QString &text = {})
{
    auto *widget = new QLabel(text);
    widget->setTextFormat(Qt::PlainText);
    widget->setWordWrap(true);
    widget->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return widget;
}

QPlainTextEdit *plainView(const QString &text = {})
{
    auto *widget = new QPlainTextEdit;
    widget->setReadOnly(true);
    widget->setPlainText(text);
    widget->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    return widget;
}

// Текст карточки: переносится и никогда не разбирается как HTML.
QLabel *textLabel(const QString &text, bool bold = false)
{
    auto *label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    QFont font = label->font();
    font.setBold(bold);
    label->setFont(font);
    return label;
}

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

// Значение строки KConfig в списке: null - «наследовать» (пустые данные элемента).
QVariant comboData(const QJsonValue &value)
{
    return value.isString() ? QVariant(value.toString()) : QVariant();
}

QJsonValue comboValue(const QComboBox *combo, int index)
{
    const QVariant data = combo->itemData(index);
    return data.isValid() ? QJsonValue(data.toString()) : QJsonValue(QJsonValue::Null);
}

int comboIndex(const QComboBox *combo, const QJsonValue &value)
{
    for (int index = 0; index < combo->count(); ++index) {
        if (comboValue(combo, index) == (value.isString() ? value : QJsonValue(QJsonValue::Null)))
            return index;
    }
    return -1;
}

double luminance(const QColor &color)
{
    auto linear = [](double value) {
        return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) + 0.0722 * linear(color.blueF());
}

double contrast(const QColor &first, const QColor &second)
{
    const double a = luminance(first);
    const double b = luminance(second);
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

// Читаемый текст выделения в действующей палитре темы.
class KdeItemDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem *option, const QModelIndex &index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        QPalette palette = option->palette;
        for (QPalette::ColorGroup group : {QPalette::Active, QPalette::Inactive}) {
            const QColor background = palette.color(group, QPalette::Highlight);
            QColor readable;
            double best = -1;
            for (QPalette::ColorRole role : {QPalette::Text, QPalette::Base, QPalette::WindowText, QPalette::BrightText}) {
                const QColor candidate = palette.color(group, role);
                const double value = contrast(background, candidate);
                if (value > best) {
                    best = value;
                    readable = candidate;
                }
            }
            for (int step = 0; step < 20 && contrast(background, readable) < 4.5; ++step)
                readable = luminance(background) > luminance(readable) ? readable.darker(110) : readable.lighter(110);
            palette.setColor(group, QPalette::HighlightedText, readable);
        }
        option->palette = palette;
    }
};

} // namespace

// --- Поля ------------------------------------------------------------------------------

KdeColorField::KdeColorField(const QString &value, QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_edit = new QLineEdit(value, this);
    m_edit->setPlaceholderText(QStringLiteral("R,G,B или R,G,B,A"));
    m_edit->setAccessibleName(QStringLiteral("Значение цвета KDE"));
    m_choose = new QPushButton(QStringLiteral("Выбрать…"), this);
    m_choose->setAccessibleName(QStringLiteral("Открыть выбор цвета"));
    layout->addWidget(m_edit, 1);
    layout->addWidget(m_choose);
    connect(m_edit, &QLineEdit::textEdited, this, &KdeColorField::valueChanged);
    connect(m_choose, &QPushButton::clicked, this, &KdeColorField::choose);
}

QString KdeColorField::value() const
{
    return m_edit->text();
}

void KdeColorField::choose()
{
    const QStringList parts = value().split(QLatin1Char(','));
    QColor current;
    if (parts.size() == 3 || parts.size() == 4) {
        QList<int> numbers;
        bool valid = true;
        for (const QString &part : parts) {
            bool ok = false;
            numbers.append(part.trimmed().toInt(&ok));
            valid = valid && ok;
        }
        if (valid)
            current = QColor(numbers[0], numbers[1], numbers[2], parts.size() == 4 ? numbers[3] : 255);
    } else {
        current = QColor(value());
    }
    QColorDialog dialog(current.isValid() ? current : QColor(Qt::white), this);
    dialog.setWindowTitle(QStringLiteral("Цвет KDE"));
    dialog.setOption(QColorDialog::ShowAlphaChannel, parts.size() == 4);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QColor color = dialog.selectedColor();
    QStringList values = {QString::number(color.red()), QString::number(color.green()), QString::number(color.blue())};
    if (parts.size() == 4)
        values.append(QString::number(color.alpha()));
    const QString text = values.join(QLatin1Char(','));
    m_edit->setText(text);
    emit valueChanged(text);
}

KdeFontField::KdeFontField(const QString &value, const QStringList &families, int qtMajor, QWidget *parent)
    : QWidget(parent), m_parts(value.split(QLatin1Char(','))), m_raw(value)
{
    if (value.isEmpty()) {
        m_parts = {QString(), QStringLiteral("10"), QStringLiteral("-1"), QStringLiteral("5"),
                   qtMajor == 5 ? QStringLiteral("50") : QStringLiteral("400"), QStringLiteral("0"),
                   QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0")};
    }
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto *layout = new QHBoxLayout;
    outer->addLayout(layout);
    layout->setContentsMargins(0, 0, 0, 0);
    m_family = new QComboBox(this);
    m_family->setEditable(true);
    if (QLineEdit *familyEdit = m_family->lineEdit())
        familyEdit->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[^,\\r\\n]*")), m_family));
    m_family->setAccessibleName(QStringLiteral("Семейство шрифта на удалённом хосте"));
    m_family->addItems(families);
    m_family->setCurrentText(m_parts.value(0));
    m_size = new QDoubleSpinBox(this);
    m_size->setRange(1.0, 512.0);
    m_size->setDecimals(3);
    m_size->setSuffix(QStringLiteral(" пт"));
    m_size->setAccessibleName(QStringLiteral("Размер шрифта в пунктах"));
    bool ok = false;
    const double size = m_parts.value(1).toDouble(&ok);
    bool supported = false;
    if (m_parts.size() >= 2 && ok) {
        m_size->setValue(size);
        supported = m_parts.size() >= 10 && size >= 1 && size <= 512;
    }
    layout->addWidget(m_family, 1);
    layout->addWidget(m_size);
    auto *style = new QHBoxLayout;
    m_weight = new QComboBox(this);
    m_weight->setAccessibleName(QStringLiteral("Начертание шрифта"));
    const QString fourth = m_parts.value(4);
    bool digits = m_parts.size() >= 5 && !fourth.isEmpty()
                  && std::all_of(fourth.begin(), fourth.end(), [](QChar c) { return c.isDigit(); });
    const bool oldScale = digits && fourth.toInt() < 100;
    const QList<QPair<QString, QString>> weights = {
        {QStringLiteral("Тонкий"), oldScale ? QStringLiteral("25") : QStringLiteral("300")},
        {QStringLiteral("Обычный"), oldScale ? QStringLiteral("50") : QStringLiteral("400")},
        {QStringLiteral("Полужирный"), oldScale ? QStringLiteral("63") : QStringLiteral("600")},
        {QStringLiteral("Жирный"), oldScale ? QStringLiteral("75") : QStringLiteral("700")},
    };
    for (const auto &weight : weights)
        m_weight->addItem(weight.first, weight.second);
    const QString originalWeight = m_parts.size() >= 5 ? fourth : QString();
    if (m_weight->findData(originalWeight) < 0)
        m_weight->addItem(QStringLiteral("Исходное: ") + originalWeight, originalWeight);
    m_weight->setCurrentIndex(m_weight->findData(originalWeight));
    m_italic = new QCheckBox(QStringLiteral("Курсив"), this);
    m_italic->setChecked(m_parts.size() >= 6 && m_parts[5] == QLatin1String("1"));
    style->addWidget(m_weight, 1);
    style->addWidget(m_italic);
    outer->addLayout(style);
    for (QWidget *widget : {static_cast<QWidget *>(m_family), static_cast<QWidget *>(m_size),
                            static_cast<QWidget *>(m_weight), static_cast<QWidget *>(m_italic)})
        widget->setEnabled(supported);
    if (!supported)
        setToolTip(QStringLiteral("Исходная строка шрифта не распознана. Она сохранится без преобразования."));
    connect(m_family, &QComboBox::currentTextChanged, this, [this] { emit valueChanged(this->value()); });
    connect(m_size, &QDoubleSpinBox::valueChanged, this, [this] {
        m_sizeChanged = true;
        emit valueChanged(this->value());
    });
    connect(m_weight, &QComboBox::currentIndexChanged, this, [this] {
        m_weightChanged = true;
        emit valueChanged(this->value());
    });
    connect(m_italic, &QCheckBox::toggled, this, [this] {
        m_italicChanged = true;
        emit valueChanged(this->value());
    });
}

QString KdeFontField::value() const
{
    if (m_parts.size() < 10)
        return m_raw;
    QStringList parts = m_parts;
    parts[0] = m_family->currentText();
    if (m_sizeChanged)
        parts[1] = QString::number(m_size->value(), 'g', 12);
    if (m_weightChanged)
        parts[4] = m_weight->currentData().toString();
    if (m_italicChanged)
        parts[5] = m_italic->isChecked() ? QStringLiteral("1") : QStringLiteral("0");
    return parts.join(QLatin1Char(','));
}

KdeDescriptionLabel::KdeDescriptionLabel(const QString &text, QWidget *parent)
    : QLabel(parent), m_full(text)
{
    setTextFormat(Qt::PlainText);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    setAlignment(Qt::AlignLeft | Qt::AlignTop);
    setToolTip(text);
    setAccessibleDescription(text);
    updateText();
}

void KdeDescriptionLabel::updateText()
{
    const QFontMetrics metrics = fontMetrics();
    const int width = std::max(20, contentsRect().width());
    QStringList words = m_full.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QStringList first;
    while (!words.isEmpty() && metrics.horizontalAdvance((first + QStringList{words.first()}).join(QLatin1Char(' '))) <= width)
        first.append(words.takeFirst());
    if (first.isEmpty() && !words.isEmpty())
        first.append(words.takeFirst());
    QStringList lines = {metrics.elidedText(first.join(QLatin1Char(' ')), Qt::ElideRight, width)};
    if (!words.isEmpty())
        lines.append(metrics.elidedText(words.join(QLatin1Char(' ')), Qt::ElideRight, width));
    setText(lines.join(QLatin1Char('\n')));
    setFixedHeight(metrics.lineSpacing() * 2 + 2);
}

void KdeDescriptionLabel::resizeEvent(QResizeEvent *event)
{
    QLabel::resizeEvent(event);
    updateText();
}

// --- Карточка параметра ------------------------------------------------------------------

KdeSettingRow::KdeSettingRow(const QJsonObject &row, KdeConfigDialog *dialog)
    : m_dialog(dialog), m_row(row),
      m_key(KdeConfigDialog::rowKey(str(row, "group"), str(row, "name")))
{
    setObjectName(QStringLiteral("kdeSettingRow"));
    m_lastValue = row.value(QStringLiteral("local"));
    m_layout = new QVBoxLayout(this);
    m_layout->setContentsMargins(18, 16, 18, 16);
    m_layout->setSpacing(8);
    m_grid = new QGridLayout;
    m_grid->setHorizontalSpacing(20);
    m_grid->setVerticalSpacing(10);
    m_identity = new QWidget;
    auto *identity = new QVBoxLayout(m_identity);
    identity->setContentsMargins(0, 0, 0, 0);
    identity->setSpacing(4);
    const QString title = str(row, "title");
    identity->addWidget(textLabel(title, true));
    identity->addWidget(new KdeDescriptionLabel(str(row, "description")));
    QLabel *keyLabel = textLabel(str(row, "name"));
    keyLabel->setObjectName(QStringLiteral("kdeSecondary"));
    if (title.startsWith(QStringLiteral("Дополнительн"))) {
        identity->addWidget(keyLabel);
    } else {
        keyLabel->setParent(m_identity);
        keyLabel->hide();
    }
    m_identity->setToolTip(str(row, "label"));
    m_editorHost = new QWidget;
    m_editorHost->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_editorLayout = new QVBoxLayout(m_editorHost);
    m_editorLayout->setContentsMargins(0, 0, 0, 0);
    m_statusHost = new QWidget;
    auto *status = new QVBoxLayout(m_statusHost);
    status->setContentsMargins(0, 0, 0, 0);
    status->setSpacing(4);
    m_stateLabel = textLabel(QString());
    m_stateLabel->setAlignment(Qt::AlignCenter);
    status->addWidget(m_stateLabel);
    m_detailsButton = new QPushButton(QStringLiteral("Подробности"));
    m_detailsButton->setFlat(true);
    m_detailsButton->setCheckable(true);
    m_detailsButton->setAccessibleName(QStringLiteral("Подробности: ") + title);
    status->addWidget(m_detailsButton);
    m_layout->addLayout(m_grid);
    m_details = new QWidget;
    auto *details = new QVBoxLayout(m_details);
    details->setContentsMargins(0, 8, 0, 0);
    details->addWidget(textLabel(QStringLiteral("Идентификатор: ") + str(row, "label")));
    details->addWidget(textLabel(str(row, "description")));
    m_sourceLabel = textLabel(QString());
    details->addWidget(m_sourceLabel);
    details->addWidget(textLabel(QStringLiteral("Применение: ") + str(row, "apply_hint")));
    details->addWidget(textLabel(QStringLiteral("Файл: ") + str(row, "filename") + QStringLiteral(" · Группа: ")
                                 + str(row, "group")));
    m_revert = new QPushButton(QStringLiteral("Вернуть исходное значение"));
    connect(m_revert, &QPushButton::clicked, this, &KdeSettingRow::revertRequested);
    details->addWidget(m_revert, 0, Qt::AlignLeft);
    m_layout->addWidget(m_details);
    m_details->hide();
    connect(m_detailsButton, &QPushButton::toggled, m_details, &QWidget::setVisible);
    m_errorLabel = textLabel(QString());
    m_layout->addWidget(m_errorLabel);
    m_errorLabel->hide();
    buildEditor();
    sync(row);
    arrange(false);
}

void KdeSettingRow::emitValue(const QJsonValue &value)
{
    m_lastValue = value;
    emit edited(value);
}

void KdeSettingRow::buildEditor()
{
    while (QLayoutItem *item = m_editorLayout->takeAt(0)) {
        if (QWidget *widget = item->widget()) {
            widget->hide();
            widget->setParent(nullptr);
            widget->deleteLater();
        }
        delete item;
    }
    m_override = nullptr;
    m_editorSeq = m_dialog->snapshotSeq();
    m_editable = false;
    const QJsonValue local = m_row.value(QStringLiteral("local"));
    m_lastValue = local;
    const QString title = str(m_row, "title");
    if (!m_dialog->hasSnapshot()) {
        auto *field = new QLineEdit(QStringLiteral("Не прочитано"));
        field->setAccessibleName(title);
        field->setEnabled(false);
        m_editor = field;
        m_editorLayout->addWidget(field);
        return;
    }
    const QJsonObject snapshot = m_dialog->snapshot();
    const QString kind = str(m_row, "kind");
    const bool locked = m_row.value(QStringLiteral("locked")).toBool();
    m_editable = m_row.value(QStringLiteral("editable")).toBool();
    if (!m_editable) {
        auto *field = new QLineEdit(locked ? QStringLiteral("Задано политикой")
                                           : (local.toString().isEmpty() ? QStringLiteral("Не задано") : local.toString()));
        field->setReadOnly(true);
        m_editor = field;
    } else if (kind == QLatin1String("bool") || kind == QLatin1String("restriction")) {
        auto *combo = new QComboBox;
        const bool restriction = kind == QLatin1String("restriction");
        combo->addItem(QStringLiteral("Наследовать"), QVariant());
        combo->addItem(restriction ? QStringLiteral("Разрешить") : QStringLiteral("Да"), QStringLiteral("true"));
        combo->addItem(restriction ? QStringLiteral("Запретить") : QStringLiteral("Нет"), QStringLiteral("false"));
        if (local.isString() && local.toString() != QLatin1String("true") && local.toString() != QLatin1String("false"))
            combo->addItem(QStringLiteral("Исходное: ") + local.toString(), local.toString());
        combo->setCurrentIndex(std::max(0, comboIndex(combo, local)));
        connect(combo, &QComboBox::currentIndexChanged, this, [this, combo](int index) { emitValue(comboValue(combo, index)); });
        m_editor = combo;
    } else {
        m_override = new QCheckBox(QStringLiteral("Задать в личном файле"));
        m_override->setChecked(local.isString());
        m_override->setAccessibleName(QStringLiteral("Личное значение: ") + title);
        m_editorLayout->addWidget(m_override);
        const QJsonValue inherited = m_row.value(QStringLiteral("effective"));
        const QString initial = local.isString() ? local.toString() : inherited.toString();
        if (kind == QLatin1String("color")) {
            auto *color = new KdeColorField(initial);
            connect(color, &KdeColorField::valueChanged, this, [this](const QString &value) { emitValue(value); });
            m_editor = color;
        } else if (kind == QLatin1String("font")) {
            QStringList families;
            for (const QJsonValue &family : snapshot.value(QStringLiteral("resources")).toObject().value(QStringLiteral("fonts")).toArray())
                families.append(family.toString());
            static const QRegularExpression qt5(QStringLiteral("\\b5\\."));
            auto *font = new KdeFontField(initial, families, qt5.match(str(snapshot, "version")).hasMatch() ? 5 : 6);
            connect(font, &KdeFontField::valueChanged, this, [this](const QString &value) { emitValue(value); });
            m_editor = font;
        } else {
            auto *choice = new QComboBox;
            if (kind == QLatin1String("enum")) {
                choice->setProperty("kdeEnum", true);
                for (const QJsonValue &item : m_row.value(QStringLiteral("choices")).toArray()) {
                    const QJsonArray pair = item.toArray();
                    choice->addItem(pair.at(0).toString(), pair.at(1).toString());
                }
                const QJsonValue wanted = initial.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(initial);
                if (choice->findData(initial) < 0)
                    choice->addItem(initial.isEmpty() ? QStringLiteral("Выберите значение…") : QStringLiteral("Исходное: ") + initial,
                                    comboData(wanted));
                choice->setCurrentIndex(comboIndex(choice, wanted));
                connect(choice, &QComboBox::currentIndexChanged, this,
                        [this, choice](int index) { emitValue(comboValue(choice, index)); });
            } else {
                choice->setEditable(true);
                QStringList items;
                const QString resource = str(m_row, "resource");
                for (const QJsonValue &item : snapshot.value(QStringLiteral("resources")).toObject().value(resource).toArray())
                    items.append(item.toString());
                choice->addItems(items);
                choice->setCurrentText(initial);
                connect(choice, &QComboBox::currentTextChanged, this, [this](const QString &text) { emitValue(text); });
            }
            m_editor = choice;
        }
        connect(m_override, &QCheckBox::toggled, this, &KdeSettingRow::overrideChanged);
    }
    m_editor->setAccessibleName(title);
    m_editorLayout->addWidget(m_editor);
}

void KdeSettingRow::overrideChanged(bool checked)
{
    QJsonValue value;
    if (auto *color = qobject_cast<KdeColorField *>(m_editor))
        value = color->value();
    else if (auto *font = qobject_cast<KdeFontField *>(m_editor))
        value = font->value();
    else if (auto *combo = qobject_cast<QComboBox *>(m_editor))
        value = combo->property("kdeEnum").toBool() ? comboValue(combo, combo->currentIndex()) : QJsonValue(combo->currentText());
    else
        value = QString();
    emitValue(checked ? value : QJsonValue(QJsonValue::Null));
}

void KdeSettingRow::sync(const QJsonObject &row)
{
    m_row = row;
    const QJsonValue local = row.value(QStringLiteral("local"));
    const bool pending = m_dialog->hasPendingEdit(m_key);
    // Поле не пересоздаётся, пока правка этого параметра не дошла до ядра: иначе набор теряется.
    if ((!pending && local != m_lastValue) || m_dialog->snapshotSeq() != m_editorSeq)
        buildEditor();
    const bool changed = row.value(QStringLiteral("changed")).toBool();
    const bool snapshot = m_dialog->hasSnapshot();
    QString status;
    if (snapshot) {
        const bool locked = row.value(QStringLiteral("locked")).toBool();
        const QString display = str(row, "effective_display");
        m_sourceLabel->setText(QStringLiteral("Прочитанное значение: ") + display + QStringLiteral("\nИсточник: ")
                               + str(row, "policy_source"));
        if (locked)
            status = QStringLiteral("Системная блокировка");
        else if (changed)
            status = QStringLiteral("Изменено");
        else if (local.isString())
            status = QStringLiteral("Личный файл");
        else if (row.value(QStringLiteral("effective")).isString())
            status = QStringLiteral("Наследуется");
        else
            status = QStringLiteral("Значение не задано");
        if (locked)
            status += QLatin1Char('\n') + display;
        else if (!m_editable)
            status = QStringLiteral("Только просмотр");
    } else {
        status = QStringLiteral("Значение не загружено");
        m_sourceLabel->setText(QStringLiteral("Выберите пользователя и загрузите профиль, чтобы прочитать личные значения."));
    }
    const QString invalid = str(row, "invalid");
    m_stateLabel->setText(invalid.isEmpty() ? status : QStringLiteral("Ошибка значения"));
    const QString explanation = invalid.isEmpty() && status == QStringLiteral("Значение не задано")
        ? QStringLiteral("В личном файле пользователя значение не задано. KDE использует системные настройки "
                         "или встроенные значения приложения. Фактическое значение здесь не определено.")
        : QString();
    m_stateLabel->setToolTip(explanation);
    m_stateLabel->setAccessibleDescription(explanation);
    m_errorLabel->setText(invalid.isEmpty() ? QString() : QStringLiteral("Ошибка: ") + invalid);
    m_errorLabel->setVisible(!invalid.isEmpty());
    const bool enabled = snapshot && m_dialog->ready() && !m_dialog->busy();
    m_editor->setEnabled(enabled && m_editable);
    if (m_override) {
        if (!pending) {
            QSignalBlocker blocker(m_override);
            m_override->setChecked(local.isString());
        }
        m_override->setEnabled(enabled);
    }
    m_revert->setVisible(snapshot && m_editable);
    m_revert->setEnabled(enabled && (changed || !invalid.isEmpty()));
}

void KdeSettingRow::arrange(bool compact)
{
    if (int(compact) == m_compact)
        return;
    m_compact = int(compact);
    for (QWidget *widget : {m_identity, m_editorHost, m_statusHost})
        m_grid->removeWidget(widget);
    for (int column = 0; column < 3; ++column)
        m_grid->setColumnStretch(column, 0);
    if (compact) {
        m_grid->addWidget(m_identity, 0, 0, 1, 2);
        m_grid->addWidget(m_editorHost, 1, 0, 1, 2);
        m_grid->addWidget(m_statusHost, 2, 0, 1, 2);
        m_grid->setColumnStretch(0, 1);
    } else {
        m_grid->addWidget(m_identity, 0, 0);
        m_grid->addWidget(m_editorHost, 0, 1);
        m_grid->addWidget(m_statusHost, 0, 2);
        const QString kind = str(m_row, "kind");
        const bool toggle = kind == QLatin1String("bool") || kind == QLatin1String("restriction");
        const int stretches[3] = {toggle ? 59 : 50, toggle ? 21 : 30, 20};
        for (int column = 0; column < 3; ++column)
            m_grid->setColumnStretch(column, stretches[column]);
    }
}

void KdeSettingRow::resizeEvent(QResizeEvent *event)
{
    QFrame::resizeEvent(event);
    arrange(width() < 660);
}

void KdeSettingRow::paintEvent(QPaintEvent *)
{
    // Карточка берёт цвета действующей темы при каждой отрисовке.
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setBrush(palette().brush(QPalette::Base));
    painter.setPen(palette().color(QPalette::Midlight));
    painter.drawRoundedRect(rect().adjusted(0, 0, -1, -1), 8, 8);
}

// --- Окно -------------------------------------------------------------------------------

KdeConfigDialog::KdeConfigDialog(CoreConnection *connection, const QString &iid, const QString &name, const QString &host,
                                 QWidget *parent)
    : QDialog(parent), m_connection(connection), m_iid(iid), m_name(name), m_host(host)
{
    for (int index = 0; index < navigationTitles().size(); ++index)
        m_visibleSections.append(index);
    m_navigationLabels = navigationTitles();
    setWindowTitle(QStringLiteral("Настройки KDE - %1").arg(name.isEmpty() ? host : name));
    setWindowIcon(icons::icon(QStringLiteral("menu_kde")));
    setSizeGripEnabled(true);
    const QScreen *screen = this->screen();
    const QRect area = screen ? screen->availableGeometry() : QRect();
    setMinimumSize(1040, 700);
    resize(screen ? std::min(1180, area.width() - 32) : 1180, screen ? std::min(800, area.height() - 48) : 800);
    buildUi();
    setMinimumWidth(std::max(1040, m_sidebar->minimumWidth() + m_pages->minimumWidth() + 65));
    connectUi();
    refresh();
    m_navigation->setCurrentRow(1);
}

KdeSettingRow *KdeConfigDialog::settingRow(const QString &group, const QString &name) const
{
    return m_settingRows.value(rowKey(group, name));
}

void KdeConfigDialog::buildUi()
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(10, 10, 10, 12);
    auto *content = new QWidget;
    m_contentScroll = new QScrollArea(this);
    m_contentScroll->setFrameShape(QFrame::NoFrame);
    m_contentScroll->setWidgetResizable(true);
    m_contentScroll->setWidget(content);
    outer->addWidget(m_contentScroll, 1);
    auto *root = new QVBoxLayout(content);
    root->setContentsMargins(14, 10, 14, 6);
    root->setSpacing(12);
    auto *heading = new QHBoxLayout;
    QLabel *title = plainLabel(QStringLiteral("Настройки KDE"));
    QFont titleFont = font();
    titleFont.setPointSizeF(std::max(titleFont.pointSizeF(), 10.0) * 1.5);
    titleFont.setBold(true);
    title->setFont(titleFont);
    heading->addWidget(title, 1);
    m_refreshButton = new QPushButton(QStringLiteral("Обновить"));
    m_actionsButton = new QPushButton(QStringLiteral("Действия"));
    auto *menu = new QMenu(m_actionsButton);
    m_exportBaseline = menu->addAction(QStringLiteral("Экспорт исходного снимка…"));
    m_exportDraft = menu->addAction(QStringLiteral("Экспорт текущего черновика…"));
    menu->addSeparator();
    m_catalogAction = menu->addAction(QStringLiteral("Совместимость каталога…"));
    m_helpAction = menu->addAction(QStringLiteral("Сохранение и применение"));
    m_actionsButton->setMenu(menu);
    heading->addWidget(m_refreshButton);
    heading->addWidget(m_actionsButton);
    root->addLayout(heading);
    m_contextLabel = plainLabel();
    m_contextLabel->setWordWrap(false);
    m_contextLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_sidebar = new QWidget;
    m_sidebar->setMinimumWidth(260);
    auto *side = new QVBoxLayout(m_sidebar);
    side->setContentsMargins(0, 0, 0, 0);
    side->setSpacing(10);
    side->addWidget(m_contextLabel);
    m_userCombo = new QComboBox;
    m_userCombo->setMinimumContentsLength(14);
    m_userCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_userCombo->setAccessibleName(QStringLiteral("Целевой пользователь KDE"));
    m_userCombo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_userCombo->addItem(QStringLiteral("Выберите пользователя…"), QVariant());
    m_usersButton = new QPushButton;
    m_usersButton->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
    m_usersButton->setToolTip(QStringLiteral("Обновить список пользователей"));
    m_usersButton->setAccessibleName(QStringLiteral("Обновить список пользователей"));
    m_fileCombo = new QComboBox;
    m_fileCombo->setMinimumContentsLength(12);
    m_fileCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_fileCombo->setAccessibleName(QStringLiteral("Конфигурационный файл пользователя"));
    m_fileCombo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    // Файлы каталога: подписи совпадают с KDE_FILES ядра (список нужен до открытия сеанса).
    const QList<QPair<QString, QString>> files = {
        {QStringLiteral("kdeglobals"), QStringLiteral("Общие настройки KDE")},
        {QStringLiteral("dolphinrc"), QStringLiteral("Файлы и папки · Dolphin")},
        {QStringLiteral("kwinrc"), QStringLiteral("Управление окнами · KWin")},
        {QStringLiteral("konsolerc"), QStringLiteral("Терминал · Konsole")},
        {QStringLiteral("plasmarc"), QStringLiteral("Тема рабочего стола · Plasma")},
        {QStringLiteral("krunnerrc"), QStringLiteral("Поиск и команды · KRunner")},
    };
    for (const auto &file : files) {
        m_fileCombo->addItem(file.second, file.first);
        m_fileCombo->setItemData(m_fileCombo->count() - 1, file.first, Qt::ToolTipRole);
    }
    auto *selectors = new QGridLayout;
    auto *userLabel = new QLabel(QStringLiteral("Пользователь:"));
    userLabel->setBuddy(m_userCombo);
    selectors->addWidget(userLabel, 0, 0);
    selectors->addWidget(m_userCombo, 0, 1);
    selectors->addWidget(m_usersButton, 0, 2);
    auto *fileLabel = new QLabel(QStringLiteral("Файл:"));
    fileLabel->setBuddy(m_fileCombo);
    selectors->addWidget(fileLabel, 1, 0);
    selectors->addWidget(m_fileCombo, 1, 1, 1, 2);
    selectors->setColumnStretch(1, 1);
    side->addLayout(selectors);
    m_fileIdLabel = plainLabel();
    m_fileIdLabel->setWordWrap(false);
    side->addWidget(m_fileIdLabel);
    m_columns = new QSplitter(Qt::Horizontal);
    m_columns->setChildrenCollapsible(false);
    m_columns->setHandleWidth(12);
    m_columns->setAccessibleName(QStringLiteral("Ширина панели выбора и области настроек"));
    m_navigation = new QListWidget;
    m_navigation->addItems(navigationTitles());
    for (int index = 0; index < m_navigation->count(); ++index)
        m_navigation->item(index)->setSizeHint(QSize(170, 42));
    m_navigation->setMinimumWidth(175);
    m_navigation->setWordWrap(true);
    m_navigation->setAccessibleName(QStringLiteral("Разделы настроек"));
    m_navigation->setFrameShape(QFrame::NoFrame);
    m_navigation->setSpacing(4);
    m_navigation->setCurrentRow(0);
    side->addWidget(m_navigation, 1);
    m_columns->addWidget(m_sidebar);
    m_pages = new QStackedWidget;
    m_overview = plainView();
    m_overview->setFont(font());
    m_pages->addWidget(m_overview);
    m_pages->addWidget(settingsPage());
    side->addWidget(m_policyNote);
    m_pages->addWidget(reviewPage());
    m_pages->addWidget(recoveryPage());
    m_pages->setMinimumWidth(std::max(680, m_filtersLayout->minimumSize().width()));
    m_profilePages = new QStackedWidget;
    m_profilePages->setMinimumWidth(m_pages->minimumWidth());
    m_emptyProfile = new QWidget;
    auto *empty = new QVBoxLayout(m_emptyProfile);
    empty->addStretch(1);
    m_emptyProfileLabel = plainLabel(QStringLiteral("Выберите пользователя, чтобы загрузить настройки KDE."));
    m_emptyProfileLabel->setAlignment(Qt::AlignCenter);
    empty->addWidget(m_emptyProfileLabel);
    empty->addStretch(1);
    m_profilePages->addWidget(m_emptyProfile);
    m_profilePages->addWidget(m_pages);
    m_columns->addWidget(m_profilePages);
    m_columns->setStretchFactor(0, 0);
    m_columns->setStretchFactor(1, 1);
    m_columns->setSizes({300, 850});
    m_columns->handle(1)->setToolTip(QStringLiteral("Перетащите, чтобы изменить ширину колонок"));
    root->addWidget(m_columns, 1);
    m_statusLabel = plainLabel();
    m_statusLabel->setWordWrap(false);
    m_statusLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    m_statusLabel->setAccessibleName(QStringLiteral("Результат операции KDE"));
    root->addWidget(m_statusLabel);
    m_operationRow = new QWidget;
    auto *progress = new QHBoxLayout(m_operationRow);
    progress->setContentsMargins(0, 0, 0, 0);
    m_progress = new QProgressBar;
    m_progress->setRange(0, 0);
    m_progress->setMaximumHeight(8);
    m_cancelButton = new QPushButton(QStringLiteral("Остановить операцию"));
    m_compareButton = new QPushButton(QStringLiteral("Сравнить с хостом"));
    m_detailsButton = new QPushButton(QStringLiteral("Подробности ошибки…"));
    progress->addWidget(m_progress, 1);
    progress->addStretch(1);
    progress->addWidget(m_compareButton);
    progress->addWidget(m_detailsButton);
    progress->addWidget(m_cancelButton);
    root->addWidget(m_operationRow);
    auto *footer = new QHBoxLayout;
    m_changeLabel = plainLabel();
    footer->addWidget(m_changeLabel, 1);
    m_buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Close | QDialogButtonBox::Reset, this);
    m_saveButton = m_buttons->button(QDialogButtonBox::Save);
    m_closeButton = m_buttons->button(QDialogButtonBox::Close);
    m_discardButton = m_buttons->button(QDialogButtonBox::Reset);
    m_saveButton->setText(QStringLiteral("Сохранить на хост"));
    m_saveButton->setDefault(true);
    m_closeButton->setText(QStringLiteral("Закрыть"));
    m_discardButton->setText(QStringLiteral("Отменить правки"));
    m_reviewButton = m_buttons->addButton(QStringLiteral("Проверить изменения"), QDialogButtonBox::ActionRole);
    for (QPushButton *button : {m_discardButton, m_reviewButton, m_saveButton, m_closeButton})
        button->setAutoDefault(false);
    footer->addWidget(m_buttons);
    outer->addLayout(footer);
    for (QAbstractItemView *view : {static_cast<QAbstractItemView *>(m_navigation), static_cast<QAbstractItemView *>(m_reviewTable),
                                    static_cast<QAbstractItemView *>(m_backupList)})
        view->setItemDelegate(new KdeItemDelegate(view));
}

QWidget *KdeConfigDialog::settingsPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);
    m_sectionLabel = plainLabel(QStringLiteral("Ограничения доступа"));
    QFont sectionFont = font();
    sectionFont.setPointSizeF(std::max(sectionFont.pointSizeF(), 10.0) * 1.3);
    sectionFont.setBold(true);
    m_sectionLabel->setFont(sectionFont);
    layout->addWidget(m_sectionLabel);
    m_sectionDescription = plainLabel();
    layout->addWidget(m_sectionDescription);
    m_policyNote = plainLabel(QStringLiteral("Личный файл не является защищённой административной политикой. Системные правила "
                                             "показаны для справки; изменить их здесь нельзя."));
    m_policyNote->setObjectName(QStringLiteral("kdePolicyNote"));
    m_policyNote->setAutoFillBackground(true);
    m_policyNote->setBackgroundRole(QPalette::AlternateBase);
    m_policyNote->setContentsMargins(8, 8, 8, 8);
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("Поиск по названию, описанию или ключу…  Ctrl+F"));
    m_search->setClearButtonEnabled(true);
    m_search->setAccessibleName(QStringLiteral("Поиск параметра в текущем файле"));
    layout->addWidget(m_search);
    m_restrictionGroup = new QComboBox;
    m_restrictionGroup->setAccessibleName(QStringLiteral("Группа параметров KDE"));
    m_restrictionGroup->addItem(QStringLiteral("Все категории"), QString());
    m_restrictionGroup->addItem(QStringLiteral("Действия и запуск"), QStringLiteral("KDE Action Restrictions"));
    m_restrictionGroup->addItem(QStringLiteral("Модули системных настроек"), QStringLiteral("KDE Control Module Restrictions"));
    m_restrictionGroup->addItem(QStringLiteral("Ресурсы"), QStringLiteral("KDE Resource Restrictions"));
    m_restrictionGroup->hide();
    QSizePolicy groupPolicy = m_restrictionGroup->sizePolicy();
    groupPolicy.setRetainSizeWhenHidden(true);
    m_restrictionGroup->setSizePolicy(groupPolicy);
    m_filtersLayout = new QHBoxLayout;
    m_filtersLayout->setContentsMargins(0, 0, 0, 0);
    m_filtersLayout->addWidget(m_restrictionGroup, 1);
    m_changedFilter = new QCheckBox(QStringLiteral("Только изменённые"));
    m_localFilter = new QCheckBox(QStringLiteral("Заданные локально"));
    m_lockedFilter = new QCheckBox(QStringLiteral("Системные ограничения"));
    m_filtersLayout->addWidget(m_changedFilter);
    m_filtersLayout->addWidget(m_localFilter);
    m_filtersLayout->addWidget(m_lockedFilter);
    layout->addLayout(m_filtersLayout);
    m_rowsScroll = new QScrollArea;
    m_rowsScroll->setFrameShape(QFrame::NoFrame);
    m_rowsScroll->setWidgetResizable(true);
    m_rowsScroll->setMinimumHeight(140);
    m_rowsScroll->setAccessibleName(QStringLiteral("Параметры KDE: название, значение и источник"));
    m_rowsContent = new QWidget;
    m_rowsContent->setObjectName(QStringLiteral("kdeRows"));
    m_rowsLayout = new QVBoxLayout(m_rowsContent);
    m_rowsLayout->setContentsMargins(0, 0, 4, 0);
    m_rowsLayout->setSpacing(6);
    m_rowsScroll->setWidget(m_rowsContent);
    layout->addWidget(m_rowsScroll, 1);
    m_resultsLabel = plainLabel();
    layout->addWidget(m_resultsLabel);
    m_inheritNote = plainLabel(QStringLiteral("Наследовать - удалить личное переопределение и использовать правила выше. "
                                              "Действие ограничения зависит от поддержки соответствующим приложением KDE."));
    layout->addWidget(m_inheritNote);
    return page;
}

QWidget *KdeConfigDialog::reviewPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(plainLabel(QStringLiteral("Проверка изменений перед записью")));
    m_reviewContext = plainLabel();
    layout->addWidget(m_reviewContext);
    layout->addWidget(plainLabel(QStringLiteral("Запись файла и применение к сеансу - разные этапы. Для части настроек потребуется "
                                                "повторный вход. Сеанс не будет прерван автоматически.")));
    m_reviewTable = new QTableWidget(0, 4);
    m_reviewTable->setHorizontalHeaderLabels({QStringLiteral("Параметр"), QStringLiteral("Было"), QStringLiteral("Станет"),
                                              QStringLiteral("Применение")});
    m_reviewTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_reviewTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    m_reviewTable->verticalHeader()->hide();
    layout->addWidget(m_reviewTable, 1);
    m_diffView = plainView();
    m_diffView->setAccessibleName(QStringLiteral("Изменения исходного текста KConfig"));
    m_diffToggle = new QCheckBox(QStringLiteral("Показать технические различия"));
    connect(m_diffToggle, &QCheckBox::toggled, m_diffView, &QWidget::setVisible);
    layout->addWidget(m_diffToggle);
    m_diffView->hide();
    layout->addWidget(m_diffView, 1);
    layout->addWidget(plainLabel(QStringLiteral("Перед заменой проверяется версия, создаётся копия, выполняется атомарная замена "
                                                "и повторное чтение. Другие приложения могут изменять файл независимо от dno-tool.")));
    return page;
}

QWidget *KdeConfigDialog::recoveryPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(plainLabel(QStringLiteral("Резервные копии текущего пользователя и файла")));
    layout->addWidget(plainLabel(QStringLiteral("На хосте хранятся до 10 копий на файл. Восстановление показывает различия и "
                                                "создаёт копию текущего состояния. Старый kdeglobals.backup не изменяется.")));
    m_backupList = new QListWidget;
    m_backupList->setAccessibleName(QStringLiteral("Версии для восстановления"));
    layout->addWidget(m_backupList, 1);
    auto *row = new QHBoxLayout;
    m_loadBackupsButton = new QPushButton(QStringLiteral("Обновить копии"));
    m_previewBackupButton = new QPushButton(QStringLiteral("Сравнить выбранную копию…"));
    row->addWidget(m_loadBackupsButton);
    row->addWidget(m_previewBackupButton);
    row->addStretch(1);
    layout->addLayout(row);
    return page;
}

void KdeConfigDialog::connectUi()
{
    connect(m_navigation, &QListWidget::currentRowChanged, this, [this](int index) { navigate(index); });
    connect(m_userCombo, &QComboBox::currentIndexChanged, this, &KdeConfigDialog::userSelected);
    connect(m_fileCombo, &QComboBox::currentIndexChanged, this, &KdeConfigDialog::fileSelected);
    connect(m_usersButton, &QPushButton::clicked, this, [this] { guard([this] { sendAction(QStringLiteral("discover")); }); });
    connect(m_refreshButton, &QPushButton::clicked, this, &KdeConfigDialog::reloadProfile);
    connect(m_cancelButton, &QPushButton::clicked, this, [this] { sendAction(QStringLiteral("cancel")); });
    connect(m_compareButton, &QPushButton::clicked, this, [this] { sendAction(QStringLiteral("compare")); });
    connect(m_detailsButton, &QPushButton::clicked, this, &KdeConfigDialog::showErrorDetails);
    connect(m_reviewButton, &QPushButton::clicked, this, [this] { m_navigation->setCurrentRow(5); });
    connect(m_saveButton, &QPushButton::clicked, this, [this] {
        sendAction(QStringLiteral("save"), {}, [this](const ApiResult &result) {
            const QString error = result.ok ? result.object().value(QStringLiteral("error")).toString() : result.message;
            if (!error.isEmpty())
                operationError(error);
        });
    });
    connect(m_discardButton, &QPushButton::clicked, this, &KdeConfigDialog::discard);
    connect(m_closeButton, &QPushButton::clicked, this, &KdeConfigDialog::reject);
    connect(m_exportBaseline, &QAction::triggered, this, [this] { exportRaw(false); });
    connect(m_exportDraft, &QAction::triggered, this, [this] { exportRaw(true); });
    connect(m_catalogAction, &QAction::triggered, this, &KdeConfigDialog::showCatalog);
    connect(m_helpAction, &QAction::triggered, this, &KdeConfigDialog::showHelp);
    connect(m_search, &QLineEdit::textChanged, this, &KdeConfigDialog::filter);
    connect(m_restrictionGroup, &QComboBox::currentIndexChanged, this, &KdeConfigDialog::filter);
    for (QCheckBox *checkbox : {m_changedFilter, m_localFilter, m_lockedFilter})
        connect(checkbox, &QCheckBox::toggled, this, &KdeConfigDialog::filter);
    connect(m_loadBackupsButton, &QPushButton::clicked, this, [this] { sendAction(QStringLiteral("backups")); });
    connect(m_previewBackupButton, &QPushButton::clicked, this, &KdeConfigDialog::previewBackup);
    auto *find = new QShortcut(QKeySequence(QStringLiteral("Ctrl+F")), this);
    connect(find, &QShortcut::activated, this, &KdeConfigDialog::focusSearch);
    auto *review = new QShortcut(QKeySequence(QStringLiteral("Ctrl+S")), this);
    connect(review, &QShortcut::activated, this, [this] { m_navigation->setCurrentRow(5); });
}

// --- Сеанс ядра --------------------------------------------------------------------------

void KdeConfigDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    if (!m_started) {
        m_started = true;
        QTimer::singleShot(0, this, &KdeConfigDialog::openSession);
    }
}

void KdeConfigDialog::openSession()
{
    m_connection->request("POST", QStringLiteral("/hosts/%1/kde/sessions").arg(m_iid), QJsonObject(), {}, this,
                          [this](const ApiResult &result) {
                              if (!result.ok) {
                                  setStatus(result.message);
                                  return;
                              }
                              m_sessionId = result.object().value(QStringLiteral("session_id")).toString();
                              applyState(result.object().value(QStringLiteral("state")).toObject());
                              if (m_closing) {
                                  closeClean();
                                  return;
                              }
                              sendAction(QStringLiteral("discover"));
                          });
}

void KdeConfigDialog::sendAction(const QString &name, const QJsonObject &body, std::function<void(const ApiResult &)> done)
{
    if (m_sessionId.isEmpty())
        return;
    PendingAction action{name, body, std::move(done), {}};
    if (name == QLatin1String("set")) {
        action.key = rowKey(str(body, "group"), str(body, "name"));
        // Неотправленная правка того же параметра заменяется последним значением.
        for (PendingAction &queued : m_queue) {
            if (queued.key == action.key) {
                queued.body = action.body;
                queued.done = action.done;
                return;
            }
        }
        ++m_pendingSets[action.key];
    }
    m_queue.append(action);
    pump();
}

void KdeConfigDialog::pump()
{
    // Действия идут по одному: порядок правок, отмены и загрузки сохраняется.
    if (m_inFlight || m_queue.isEmpty())
        return;
    const PendingAction action = m_queue.takeFirst();
    m_inFlight = true;
    m_connection->request("POST", QStringLiteral("/kde/sessions/%1/%2").arg(m_sessionId, action.name), action.body, {}, this,
                          [this, action](const ApiResult &result) {
                              m_inFlight = false;
                              if (!action.key.isEmpty() && --m_pendingSets[action.key] <= 0)
                                  m_pendingSets.remove(action.key);
                              if (result.ok && result.object().value(QStringLiteral("state")).isObject())
                                  applyState(result.object().value(QStringLiteral("state")).toObject());
                              if (action.done)
                                  action.done(result);
                              else if (!result.ok)
                                  setStatus(result.message);
                              pump();
                          });
}

void KdeConfigDialog::applyState(const QJsonObject &state)
{
    const qint64 revision = state.value(QStringLiteral("revision")).toInteger();
    if (revision <= m_revision)
        return;
    m_revision = revision;
    const bool wasBusy = busy();
    m_state = state;
    m_rows.clear();
    m_rowByKey.clear();
    for (const QJsonValue &value : state.value(QStringLiteral("rows")).toArray()) {
        const QJsonObject row = value.toObject();
        m_rows.append(row);
        m_rowByKey.insert(rowKey(str(row, "group"), str(row, "name")), row);
    }
    refresh();
    if (wasBusy && !busy())
        idle();
    emit stateApplied();
}

void KdeConfigDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (m_sessionId.isEmpty() || str(data, "client_id") != m_connection->clientId()
        || str(data, "session_id") != m_sessionId)
        return;
    if (type == QLatin1String("kde.state")) {
        applyState(data.value(QStringLiteral("state")).toObject());
    } else if (type == QLatin1String("kde.error")) {
        operationError(str(data, "message"));
    } else if (type == QLatin1String("kde.saved")) {
        saved();
    } else if (type == QLatin1String("kde.conflict")) {
        QTimer::singleShot(0, this, [this, data] { resolveConflict(data); });
    } else if (type == QLatin1String("kde.preview")) {
        QTimer::singleShot(0, this, [this, data] { showBackup(data); });
    }
}

// --- Разделы и параметры -----------------------------------------------------------------

void KdeConfigDialog::navigate(int index, bool loadBackups)
{
    if (!m_visibleSections.contains(index)) {
        m_navigation->setCurrentRow(defaultSection());
        return;
    }
    if (index != 5)
        m_afterSave = nullptr;
    m_pages->setCurrentIndex(index == 0 ? 0 : index == 5 ? 2 : index == 6 ? 3 : 1);
    if (index >= 1 && index <= 4) {
        m_restrictionGroup->show();
        static const QStringList categories = {QString(), QStringLiteral("restrictions"), QStringLiteral("appearance"),
                                               QStringLiteral("applications"), QStringLiteral("expert")};
        m_category = categories[index];
        QStringList groups;
        QHash<QString, QString> titles;
        for (const QJsonObject &row : std::as_const(m_rows)) {
            if (index == 4 || str(row, "category") == m_category) {
                const QString group = str(row, "group");
                if (!groups.contains(group))
                    groups.append(group);
                titles.insert(group, str(row, "group_title"));
            }
        }
        groups.sort();
        const QString selected = m_restrictionGroup->currentData().toString();
        {
            QSignalBlocker blocker(m_restrictionGroup);
            m_restrictionGroup->clear();
            m_restrictionGroup->addItem(QStringLiteral("Все группы"), QString());
            for (const QString &group : std::as_const(groups))
                m_restrictionGroup->addItem(titles.value(group), group);
            m_restrictionGroup->setCurrentIndex(std::max(0, m_restrictionGroup->findData(selected)));
        }
        m_restrictionGroup->setEnabled(groups.size() > 1);
        m_sectionLabel->setText(m_navigationLabels.value(index));
        m_inheritNote->setText(QStringLiteral("Наследовать - удалить личное переопределение и использовать правила выше. ")
                               + (index == 1 ? QStringLiteral("Действие ограничения зависит от поддержки соответствующим приложением KDE.")
                                             : QStringLiteral("Применение настройки зависит от приложения и версии KDE.")));
        static const QStringList descriptions = {
            QString(),
            QStringLiteral("Управляйте возможностями пользователя и смотрите источник каждого правила."),
            QStringLiteral("Настройте цвета, шрифты и темы на выбранном компьютере."),
            QStringLiteral("Изменяйте поведение приложений и компонентов KDE."),
            QStringLiteral("Все параметры текущего файла. Непроверенные записи доступны только для просмотра."),
        };
        m_sectionDescription->setText(descriptions[index]);
        filter();
    }
    if (index == 5)
        updateReview();
    if (index == 6 && loadBackups && ready() && !busy())
        sendAction(QStringLiteral("backups"));
    refreshActions();
}

int KdeConfigDialog::defaultSection() const
{
    if (!ready())
        return 0;
    for (int index : {1, 2, 3, 4}) {
        if (m_visibleSections.contains(index))
            return index;
    }
    return 0;
}

void KdeConfigDialog::syncNavigation(const QString &filename, bool reset)
{
    // Файл определяет задачи; номера общих страниц остаются стабильными.
    QSet<QString> categories;
    for (const QJsonObject &row : std::as_const(m_rows))
        categories.insert(str(row, "category"));
    QList<int> visible = {0};
    if (categories.contains(QStringLiteral("restrictions")))
        visible.append(1);
    if (categories.contains(QStringLiteral("appearance")))
        visible.append(2);
    if (categories.contains(QStringLiteral("applications")))
        visible.append(3);
    visible << 4 << 5 << 6;
    QStringList labels = navigationTitles();
    labels[2] = filename == QLatin1String("plasmarc") ? QStringLiteral("Тема рабочего стола") : QStringLiteral("Цвета, шрифты и темы");
    static const QHash<QString, QString> applications = {
        {QStringLiteral("dolphinrc"), QStringLiteral("Поведение Dolphin")},
        {QStringLiteral("kwinrc"), QStringLiteral("Поведение окон")},
        {QStringLiteral("konsolerc"), QStringLiteral("Окна и вкладки")},
        {QStringLiteral("krunnerrc"), QStringLiteral("Поиск и окно")},
    };
    labels[3] = applications.value(filename, QStringLiteral("Параметры приложения"));
    m_visibleSections = visible;
    m_navigationLabels = labels;
    const int current = m_navigation->currentRow();
    const int selected = reset || !visible.contains(current) ? defaultSection() : current;
    {
        QSignalBlocker blocker(m_navigation);
        for (int index = 0; index < labels.size(); ++index) {
            m_navigation->item(index)->setHidden(!visible.contains(index));
            m_navigation->item(index)->setText(labels[index]);
        }
        m_navigation->setCurrentRow(selected);
    }
    m_fileIdLabel->setText(filename);
    m_fileIdLabel->setToolTip(filename);
    navigate(selected, false);
}

QList<QJsonObject> KdeConfigDialog::filteredRows() const
{
    const QString query = m_search->text().trimmed();
    const QString group = m_restrictionGroup->currentData().toString();
    const QStringList parts = query.toCaseFolded().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QList<QJsonObject> result;
    for (const QJsonObject &row : m_rows) {
        if (query.isEmpty() && m_category != QLatin1String("expert") && str(row, "category") != m_category)
            continue;
        if (query.isEmpty() && !group.isEmpty() && str(row, "group") != group)
            continue;
        if (m_changedFilter->isChecked() && !row.value(QStringLiteral("changed")).toBool() && str(row, "invalid").isEmpty())
            continue;
        if (m_localFilter->isChecked() && !row.value(QStringLiteral("local")).isString())
            continue;
        if (m_lockedFilter->isChecked() && !(hasSnapshot() && row.value(QStringLiteral("locked")).toBool()))
            continue;
        const QString haystack = QStringList{str(row, "title"), str(row, "description"), str(row, "label"), str(row, "filename")}
                                     .join(QLatin1Char(' '))
                                     .toCaseFolded();
        if (std::all_of(parts.begin(), parts.end(), [&](const QString &part) { return haystack.contains(part); }))
            result.append(row);
    }
    return result;
}

void KdeConfigDialog::filter()
{
    const int count = int(filteredRows().size());
    QString summary = QStringLiteral("Найдено: %1.").arg(count);
    if (!m_search->text().trimmed().isEmpty())
        summary += QStringLiteral(" Поиск по всем разделам текущего файла.");
    else if (m_category != QLatin1String("expert"))
        summary += QStringLiteral(" Другие параметры доступны в экспертном просмотре.");
    m_resultsLabel->setText(summary);
    if (!ready())
        m_resultsLabel->clear();
    m_rowLimit = 40;
    syncRows();
}

void KdeConfigDialog::syncRows(bool force)
{
    const QList<QJsonObject> definitions = ready() ? filteredRows() : QList<QJsonObject>();
    const QList<QJsonObject> visible = definitions.mid(0, m_rowLimit);
    QStringList signature;
    for (const QJsonObject &row : visible)
        signature.append(rowKey(str(row, "group"), str(row, "name")));
    if (force || signature != m_rowSignature) {
        const int scroll = m_rowsScroll->verticalScrollBar()->value();
        m_rowSignature = signature;
        while (QLayoutItem *item = m_rowsLayout->takeAt(0)) {
            if (QWidget *widget = item->widget()) {
                widget->hide();
                widget->setParent(nullptr);
                widget->deleteLater();
            }
            delete item;
        }
        m_settingRows.clear();
        for (const QJsonObject &definition : visible) {
            auto *row = new KdeSettingRow(definition, this);
            const QString key = row->key();
            connect(row, &KdeSettingRow::edited, this, [this, key](const QJsonValue &value) { edit(key, value); });
            connect(row, &KdeSettingRow::revertRequested, this, [this, key] { revertKey(key); });
            m_settingRows.insert(key, row);
            m_rowsLayout->addWidget(row);
        }
        if (visible.isEmpty())
            m_rowsLayout->addWidget(plainLabel(QStringLiteral("Нет параметров по выбранным условиям. Измените поиск, фильтр или файл.")));
        if (definitions.size() > visible.size()) {
            auto *more = new QPushButton(QStringLiteral("Показать ещё (%1)").arg(definitions.size() - visible.size()));
            connect(more, &QPushButton::clicked, this, &KdeConfigDialog::moreRows);
            m_rowsLayout->addWidget(more);
        }
        m_rowsLayout->addStretch(1);
        m_rowsScroll->verticalScrollBar()->setValue(scroll);
    }
    for (KdeSettingRow *row : std::as_const(m_settingRows))
        row->sync(m_rowByKey.value(row->key()));
}

void KdeConfigDialog::moreRows()
{
    m_rowLimit += 40;
    syncRows();
}

void KdeConfigDialog::edit(const QString &key, const QJsonValue &value)
{
    const int separator = key.indexOf(QChar(0x1f));
    QJsonObject body{{QStringLiteral("group"), key.left(separator)}, {QStringLiteral("name"), key.mid(separator + 1)},
                     {QStringLiteral("value"), value}};
    sendAction(QStringLiteral("set"), body, [this](const ApiResult &result) {
        if (!result.ok)
            setStatus(result.message);
    });
}

void KdeConfigDialog::revertKey(const QString &key)
{
    if (hasSnapshot() && m_rowByKey.contains(key))
        edit(key, m_rowByKey.value(key).value(QStringLiteral("original")));
}

// --- Состояние окна ------------------------------------------------------------------------

void KdeConfigDialog::refresh()
{
    const QJsonArray profiles = m_state.value(QStringLiteral("profiles")).toArray();
    if (profiles != m_profiles || !m_profilesShown) {
        m_profiles = profiles;
        m_profilesShown = true;
        QSignalBlocker blocker(m_userCombo);
        m_userCombo->clear();
        m_userCombo->addItem(QStringLiteral("Выберите пользователя…"), QVariant());
        for (const QJsonValue &value : profiles) {
            const QJsonObject profile = value.toObject();
            QStringList sessions;
            for (const QJsonValue &session : profile.value(QStringLiteral("sessions")).toArray())
                sessions.append(session.toString());
            const QString suffix = sessions.isEmpty() ? QString() : QStringLiteral(" · ") + sessions.join(QStringLiteral(", "));
            QVariantMap data{{QStringLiteral("username"), str(profile, "username")},
                             {QStringLiteral("uid"), profile.value(QStringLiteral("uid")).toInt()}};
            m_userCombo->addItem(QStringLiteral("%1 (UID %2)%3")
                                     .arg(str(profile, "username"))
                                     .arg(profile.value(QStringLiteral("uid")).toInt())
                                     .arg(suffix),
                                 data);
        }
        if (hasSnapshot())
            setProfileCombo(str(snapshot(), "username"), snapshot().value(QStringLiteral("uid")).toInt());
    }
    const int seq = snapshotSeq();
    const bool hasSnap = hasSnapshot();
    const bool changedSnapshot = seq != m_appliedSeq;
    if (changedSnapshot || (!hasSnap && m_catalogFile != m_shownCatalog)) {
        const QString filename = hasSnap ? str(snapshot(), "filename") : m_catalogFile;
        const bool changedFile = !m_hadSnapshot || !hasSnap || m_shownFile != filename;
        m_appliedSeq = seq;
        m_shownCatalog = m_catalogFile;
        m_hadSnapshot = hasSnap;
        m_shownFile = hasSnap ? filename : QString();
        if (hasSnap)
            restoreSelectors();
        syncNavigation(filename, changedFile);
    }
    setStatus(str(m_state, "message").isEmpty() && m_sessionId.isEmpty() ? QStringLiteral("Подключение ещё не выполнено.")
                                                                         : str(m_state, "message"));
    updateContext();
    updateOverview();
    syncRows(changedSnapshot);
    refreshActions();
    if (m_navigation->currentRow() == 5)
        updateReview();
    QListWidgetItem *selected = m_backupList->currentItem();
    const QString selectedId = selected ? selected->data(Qt::UserRole).toString() : QString();
    m_backupList->clear();
    for (const QJsonValue &value : m_state.value(QStringLiteral("backups")).toArray()) {
        const QJsonObject backup = value.toObject();
        const QJsonObject meta = backup.value(QStringLiteral("meta")).toObject();
        m_backupList->addItem(str(backup, "created_at") + QStringLiteral(" · ")
                              + (meta.value(QStringLiteral("exists")).toBool() ? str(meta, "fingerprint").left(12)
                                                                              : QStringLiteral("исходный файл отсутствовал")));
        QListWidgetItem *item = m_backupList->item(m_backupList->count() - 1);
        item->setData(Qt::UserRole, str(backup, "id"));
        if (str(backup, "id") == selectedId)
            m_backupList->setCurrentItem(item);
    }
}

void KdeConfigDialog::refreshActions()
{
    const bool loaded = ready() && hasSnapshot();
    const bool isBusy = busy();
    m_profilePages->setCurrentWidget(loaded ? static_cast<QWidget *>(m_pages) : m_emptyProfile);
    m_navigation->setEnabled(loaded);
    m_policyNote->setVisible(loaded);
    m_fileIdLabel->setVisible(loaded);
    m_catalogAction->setEnabled(loaded);
    m_changeLabel->setVisible(loaded);
    m_discardButton->setVisible(loaded);
    const bool userChosen = m_userCombo->currentData().isValid();
    if (!loaded) {
        m_resultsLabel->clear();
        m_emptyProfileLabel->setText(
            isBusy && userChosen
                ? QStringLiteral("Загрузка настроек пользователя…")
                : (userChosen ? QStringLiteral("Не удалось загрузить настройки. Повторите загрузку или выберите другого пользователя.")
                              : QStringLiteral("Выберите пользователя, чтобы загрузить настройки KDE.")));
    }
    QSet<QString> changed;
    for (const QJsonValue &value : snapshot().value(QStringLiteral("changes")).toArray())
        changed.insert(str(value.toObject(), "label"));
    const QJsonArray invalid = m_state.value(QStringLiteral("invalid")).toArray();
    for (const QJsonValue &value : invalid)
        changed.insert(str(value.toObject(), "label"));
    const int count = int(changed.size());
    m_changeLabel->setText(count ? QStringLiteral("Несохранённых изменений: %1").arg(count) : QStringLiteral("Нет несохранённых изменений"));
    m_navigation->item(5)->setText(loaded ? QStringLiteral("Изменения (%1)").arg(count) : QStringLiteral("Изменения"));
    const bool reviewing = m_navigation->currentRow() == 5;
    m_saveButton->setVisible(loaded && reviewing);
    m_saveButton->setEnabled(ready() && !isBusy && dirty() && invalid.isEmpty());
    m_reviewButton->setText(count ? QStringLiteral("Проверить изменения (%1)").arg(count) : QStringLiteral("Проверить изменения"));
    m_reviewButton->setVisible(loaded && !reviewing);
    m_reviewButton->setEnabled(hasSnapshot() && !isBusy);
    m_discardButton->setEnabled(dirty() && !isBusy);
    m_userCombo->setEnabled(!isBusy && !m_profiles.isEmpty());
    m_fileCombo->setEnabled(!isBusy);
    m_usersButton->setEnabled(!isBusy);
    m_refreshButton->setEnabled(!isBusy);
    m_cancelButton->setVisible(isBusy);
    m_progress->setVisible(isBusy);
    const QString errorCode = str(m_state, "error_code");
    m_detailsButton->setVisible(!str(m_state, "error_details").isEmpty() || !errorCode.isEmpty());
    m_compareButton->setVisible(errorCode == QLatin1String("conflict") || errorCode == QLatin1String("unknown"));
    m_compareButton->setEnabled(!isBusy && hasSnapshot());
    m_exportBaseline->setEnabled(hasSnapshot() && !isBusy);
    m_exportDraft->setEnabled(hasSnapshot() && invalid.isEmpty() && !isBusy);
    m_loadBackupsButton->setEnabled(ready() && !isBusy);
    m_previewBackupButton->setEnabled(ready() && !isBusy && !m_state.value(QStringLiteral("backups")).toArray().isEmpty());
}

void KdeConfigDialog::updateOverview()
{
    if (!ready()) {
        m_overview->clear();
        return;
    }
    const QString ssh = str(m_state, "ssh_username");
    const QString version = str(m_state, "version");
    QStringList paragraphs = {
        QStringLiteral("НАСТРОЙКИ KDE"),
        QStringLiteral("Хост: ") + m_host,
        QStringLiteral("SSH: ") + (ssh.isEmpty() ? QStringLiteral("не определён") : ssh),
        QStringLiteral("Plasma: ") + (version.isEmpty() ? QStringLiteral("не обнаружена или версия недоступна") : version),
    };
    if (hasSnapshot()) {
        const QJsonObject snap = snapshot();
        QStringList sessions;
        for (const QJsonValue &session : snap.value(QStringLiteral("sessions")).toArray())
            sessions.append(session.toString());
        paragraphs << QString()
                   << QStringLiteral("Профиль: %1, UID %2, GID %3")
                          .arg(str(snap, "username"))
                          .arg(snap.value(QStringLiteral("uid")).toInt())
                          .arg(snap.value(QStringLiteral("gid")).toInt())
                   << QStringLiteral("Домашний каталог: ") + str(snap, "home") << QStringLiteral("Файл: ") + str(snap, "path")
                   << QStringLiteral("Прочитан: ") + str(snap, "loaded_at")
                   << QStringLiteral("Сеансы: ") + (sessions.isEmpty() ? QStringLiteral("не обнаружены") : sessions.join(QStringLiteral("; ")))
                   << QString() << str(snap, "environment_note");
        const QJsonArray issues = snap.value(QStringLiteral("issues")).toArray();
        if (!issues.isEmpty()) {
            paragraphs << QString() << QStringLiteral("ДОСТУПЕН ТОЛЬКО ПРОСМОТР");
            for (const QJsonValue &issue : issues)
                paragraphs << issue.toString();
        }
        if (!snap.value(QStringLiteral("exists")).toBool())
            paragraphs << QStringLiteral("Личный файл отсутствует. Он появится только после явной правки.");
        paragraphs << QString() << QStringLiteral("ИСТОЧНИКИ СИСТЕМНЫХ ЗНАЧЕНИЙ");
        for (const QJsonValue &value : snap.value(QStringLiteral("sources")).toArray()) {
            const QJsonObject source = value.toObject();
            const QString error = str(source, "error");
            paragraphs << str(source, "path") + QStringLiteral(": ")
                              + (!error.isEmpty() ? error
                                                  : (str(source, "fingerprint") == QLatin1String("missing") ? QStringLiteral("отсутствует")
                                                                                                           : QStringLiteral("прочитан")));
        }
    }
    paragraphs << QString() << QStringLiteral("СОХРАНЕНИЕ И ПРИМЕНЕНИЕ")
               << QStringLiteral("Черновик не отправляется на хост до сохранения. Записываются только явные изменения текущего файла.")
               << QStringLiteral("Личный файл не является защищённой политикой организации. Системные immutable-правила не переопределяются.")
               << QStringLiteral("После записи файл проверяется повторно. Действие настройки зависит от приложения и версии KDE; текущий "
                                 "сеанс автоматически не перезапускается.")
               << QStringLiteral("Поддержанные параметры доступны и без личного файла: это каталог возможностей, а не список записей на "
                                 "диске. Файл создаётся после явной правки. Непроверенные ключи каталога не добавляются автоматически.");
    const QString text = paragraphs.join(QLatin1Char('\n'));
    if (m_overview->toPlainText() != text)
        m_overview->setPlainText(text);
}

void KdeConfigDialog::updateContext()
{
    // Две постоянные строки: загрузка не добавляет новые строки в шапку.
    const QString ssh = str(m_state, "ssh_username");
    const QString host = QStringLiteral("%1 · %2 · SSH: %3")
                             .arg(m_name.isEmpty() ? m_host : m_name, m_host, ssh.isEmpty() ? QStringLiteral("не определён") : ssh);
    QString profile;
    if (!(hasSnapshot() && ready())) {
        profile = m_userCombo->currentData().isValid() ? QStringLiteral("Настройки пользователя ещё не загружены")
                                                       : QStringLiteral("Выберите пользователя · личные значения не загружены");
    } else {
        const QJsonObject snap = snapshot();
        profile = QStringLiteral("%1 · Снимок · UID %2 · %3")
                      .arg(str(snap, "username"))
                      .arg(snap.value(QStringLiteral("uid")).toInt())
                      .arg(str(snap, "path"));
    }
    const QFontMetrics metrics = m_contextLabel->fontMetrics();
    m_contextLabel->setFixedHeight(metrics.lineSpacing() * 2 + 4);
    const int width = std::max(40, m_contextLabel->width());
    m_contextLabel->setText(metrics.elidedText(host, Qt::ElideRight, width) + QLatin1Char('\n')
                            + metrics.elidedText(profile, Qt::ElideRight, width));
    m_contextLabel->setToolTip(host + QLatin1Char('\n') + profile);
    m_contextLabel->setAccessibleDescription(host + QLatin1Char('\n') + profile);
    m_operationRow->setFixedHeight(std::max({m_cancelButton->sizeHint().height(), m_compareButton->sizeHint().height(),
                                             m_detailsButton->sizeHint().height()}));
}

void KdeConfigDialog::setStatus(const QString &message)
{
    // Длинная ошибка доступна в подробностях, но не меняет высоту окна.
    m_statusText = message;
    const QFontMetrics metrics = m_statusLabel->fontMetrics();
    m_statusLabel->setFixedHeight(metrics.lineSpacing() + 4);
    QString line = message;
    line.replace(QLatin1Char('\n'), QLatin1Char(' '));
    m_statusLabel->setText(metrics.elidedText(line, Qt::ElideRight, std::max(40, m_statusLabel->width())));
    m_statusLabel->setToolTip(message);
    m_statusLabel->setAccessibleDescription(message);
}

void KdeConfigDialog::updateReview()
{
    if (!hasSnapshot()) {
        m_reviewContext->setText(QStringLiteral("Сначала загрузите профиль."));
        m_reviewTable->setRowCount(0);
        m_diffView->clear();
        return;
    }
    const QJsonObject snap = snapshot();
    m_reviewContext->setText(QStringLiteral("%1 · %2 (UID %3)\n%4")
                                 .arg(m_host, str(snap, "username"))
                                 .arg(snap.value(QStringLiteral("uid")).toInt())
                                 .arg(str(snap, "path")));
    const QJsonArray changes = snap.value(QStringLiteral("changes")).toArray();
    m_reviewTable->setRowCount(int(changes.size()));
    for (int row = 0; row < changes.size(); ++row) {
        const QJsonObject change = changes.at(row).toObject();
        const QStringList texts = {str(change, "title"), str(change, "before_display"), str(change, "after_display"),
                                   str(change, "apply_hint")};
        for (int column = 0; column < texts.size(); ++column) {
            auto *item = new QTableWidgetItem(texts[column]);
            item->setToolTip(str(change, "label"));
            m_reviewTable->setItem(row, column, item);
        }
    }
    const QJsonArray invalid = m_state.value(QStringLiteral("invalid")).toArray();
    if (!invalid.isEmpty()) {
        QStringList lines = {QStringLiteral("Исправьте ошибки:")};
        for (const QJsonValue &value : invalid)
            lines.append(str(value.toObject(), "label") + QStringLiteral(": ") + str(value.toObject(), "error"));
        m_diffView->setPlainText(lines.join(QLatin1Char('\n')));
    } else if (!str(snap, "render_error").isEmpty()) {
        m_diffView->setPlainText(str(snap, "render_error"));
    } else {
        const QString diff = str(snap, "diff");
        m_diffView->setPlainText(diff.isEmpty() ? QStringLiteral("Нет изменений для записи.") : diff);
    }
}

void KdeConfigDialog::setProfileCombo(const QString &username, int uid)
{
    for (int index = 1; index < m_userCombo->count(); ++index) {
        const QVariantMap item = m_userCombo->itemData(index).toMap();
        if (item.value(QStringLiteral("username")).toString() == username && item.value(QStringLiteral("uid")).toInt() == uid) {
            m_userCombo->setCurrentIndex(index);
            return;
        }
    }
}

void KdeConfigDialog::restoreSelectors()
{
    if (!hasSnapshot())
        return;
    {
        QSignalBlocker blocker(m_userCombo);
        setProfileCombo(str(snapshot(), "username"), snapshot().value(QStringLiteral("uid")).toInt());
    }
    QSignalBlocker blocker(m_fileCombo);
    m_fileCombo->setCurrentIndex(std::max(0, m_fileCombo->findData(str(snapshot(), "filename"))));
}

void KdeConfigDialog::load(const QVariantMap &profile, const QString &filename)
{
    m_catalogFile = filename;
    sendAction(QStringLiteral("load"), {{QStringLiteral("username"), profile.value(QStringLiteral("username")).toString()},
                                        {QStringLiteral("uid"), profile.value(QStringLiteral("uid")).toInt()},
                                        {QStringLiteral("filename"), filename}});
}

void KdeConfigDialog::userSelected(int index)
{
    const QVariant data = m_userCombo->itemData(index);
    if (data.isValid()) {
        const QVariantMap profile = data.toMap();
        const QString filename = m_fileCombo->currentData().toString();
        guard([this, profile, filename] { load(profile, filename); }, [this] { restoreSelectors(); });
    } else {
        guard([this] { sendAction(QStringLiteral("clear")); }, [this] { restoreSelectors(); });
    }
}

void KdeConfigDialog::fileSelected(int index)
{
    const QVariant profile = m_userCombo->currentData();
    const QString filename = m_fileCombo->itemData(index).toString();
    if (profile.isValid()) {
        guard([this, profile, filename] { load(profile.toMap(), filename); }, [this] { restoreSelectors(); });
    } else if (!hasSnapshot()) {
        m_catalogFile = filename;
        refresh();
        m_navigation->setCurrentRow(filename == QLatin1String("kdeglobals") ? 1 : filename == QLatin1String("plasmarc") ? 2 : 3);
        filter();
    }
}

void KdeConfigDialog::reloadProfile()
{
    const QVariant profile = m_userCombo->currentData();
    if (profile.isValid()) {
        const QString filename = m_fileCombo->currentData().toString();
        guard([this, profile, filename] { load(profile.toMap(), filename); });
    } else {
        guard([this] { sendAction(QStringLiteral("discover")); });
    }
}

void KdeConfigDialog::guard(const std::function<void()> &action, const std::function<void()> &cancelled)
{
    if (busy()) {
        if (cancelled)
            cancelled();
        return;
    }
    if (!dirty()) {
        action();
        return;
    }
    QMessageBox box(this);
    box.setWindowTitle(QStringLiteral("Несохранённые изменения"));
    box.setText(QStringLiteral("Сохранить черновик перед переходом?"));
    box.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    box.setDefaultButton(QMessageBox::Cancel);
    if (!m_state.value(QStringLiteral("invalid")).toArray().isEmpty() || !ready())
        box.button(QMessageBox::Save)->setEnabled(false);
    const int result = box.exec();
    if (result == QMessageBox::Save) {
        if (cancelled)
            cancelled();
        m_afterSave = action;
        m_navigation->setCurrentRow(5);
    } else if (result == QMessageBox::Discard) {
        sendAction(QStringLiteral("discard"));
        action();
    } else if (cancelled) {
        cancelled();
    }
}

void KdeConfigDialog::discard()
{
    if (QMessageBox::question(this, QStringLiteral("Отменить правки"), QStringLiteral("Вернуть черновик к исходному снимку?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    sendAction(QStringLiteral("discard"));
    m_afterSave = nullptr;
}

void KdeConfigDialog::saved()
{
    std::function<void()> action = std::move(m_afterSave);
    m_afterSave = nullptr;
    if (action)
        QTimer::singleShot(0, this, action);
}

void KdeConfigDialog::operationError(const QString &message)
{
    m_afterSave = nullptr;
    setStatus(message);
}

void KdeConfigDialog::resolveConflict(const QJsonObject &data)
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Сравнение с текущим файлом хоста"));
    dialog.resize(950, 650);
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(plainLabel(str(data, "username") + QStringLiteral(" · ") + str(data, "path")
                                 + QStringLiteral("\nНезависимые правки объединятся. Для конфликтующих ключей выберите источник.")));
    auto *tabs = new QTabWidget;
    tabs->addTab(plainView(str(data, "original")), QStringLiteral("Исходный снимок"));
    tabs->addTab(plainView(str(data, "remote")), QStringLiteral("Сейчас на хосте"));
    tabs->addTab(plainView(str(data, "draft")), QStringLiteral("Ваш черновик"));
    layout->addWidget(tabs, 1);
    QList<QPair<QJsonObject, QComboBox *>> choices;
    auto *formWidget = new QWidget;
    auto *form = new QFormLayout(formWidget);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    const QJsonArray conflicts = data.value(QStringLiteral("conflicts")).toArray();
    for (const QJsonValue &value : conflicts) {
        const QJsonObject conflict = value.toObject();
        auto *choice = new QComboBox;
        choice->addItem(QStringLiteral("Использовать хост"), false);
        if (!conflict.value(QStringLiteral("remote_locked")).toBool())
            choice->addItem(QStringLiteral("Оставить мой черновик"), true);
        form->addRow(str(conflict, "label"), choice);
        choices.append({conflict, choice});
    }
    if (!conflicts.isEmpty()) {
        auto *scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setWidget(formWidget);
        layout->addWidget(scroll, 1);
    } else {
        delete formWidget;
    }
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Объединить в черновик"));
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return;
    QJsonArray keep;
    for (const auto &choice : choices) {
        if (choice.second->currentData().toBool())
            keep.append(QJsonObject{{QStringLiteral("group"), str(choice.first, "group")}, {QStringLiteral("name"), str(choice.first, "name")}});
    }
    sendAction(QStringLiteral("resolve"), {{QStringLiteral("keep_local"), keep}});
}

void KdeConfigDialog::previewBackup()
{
    QListWidgetItem *item = m_backupList->currentItem();
    if (!item)
        return;
    const QString backupId = item->data(Qt::UserRole).toString();
    guard([this, backupId] { sendAction(QStringLiteral("preview"), {{QStringLiteral("backup_id"), backupId}}); });
}

void KdeConfigDialog::showBackup(const QJsonObject &data)
{
    if (!hasSnapshot())
        return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Проверка восстановления"));
    dialog.resize(900, 620);
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(plainLabel(str(data, "host") + QStringLiteral(" · ") + str(data, "username") + QLatin1Char('\n') + str(data, "path")
                                 + QLatin1Char('\n')
                                 + (data.value(QStringLiteral("exists")).toBool()
                                        ? QStringLiteral("Восстановить содержимое копии.")
                                        : QStringLiteral("Изначально файла не было. Он будет удалён после проверки текущей версии."))));
    const QString diff = str(data, "diff");
    layout->addWidget(plainView(diff.isEmpty() ? QStringLiteral("Содержимое совпадает; могут отличаться метаданные или наличие файла.") : diff), 1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Cancel);
    QPushButton *restore = buttons->button(QDialogButtonBox::RestoreDefaults);
    restore->setText(QStringLiteral("Восстановить эту версию"));
    connect(restore, &QPushButton::clicked, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    if (dialog.exec() == QDialog::Accepted)
        sendAction(QStringLiteral("restore"), {{QStringLiteral("backup_id"), str(data, "backup_id")}});
}

void KdeConfigDialog::exportRaw(bool draft)
{
    if (!hasSnapshot())
        return;
    sendAction(QStringLiteral("export"), {{QStringLiteral("draft"), draft}}, [this, draft](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::warning(this, QStringLiteral("Экспорт не выполнен"), result.message);
            return;
        }
        const QByteArray raw = QByteArray::fromBase64(result.object().value(QStringLiteral("raw")).toString().toLatin1());
        const QJsonObject snap = snapshot();
        const QString name = QStringLiteral("%1_%2_%3.conf")
                                 .arg(str(snap, "filename"), str(snap, "username"), draft ? QStringLiteral("draft") : QStringLiteral("snapshot"));
        const QString filename = QFileDialog::getSaveFileName(
            this, draft ? QStringLiteral("Экспорт черновика") : QStringLiteral("Экспорт исходного снимка"), name,
            QStringLiteral("Конфигурация (*.conf);;Все файлы (*)"));
        if (filename.isEmpty())
            return;
        QFile file(filename);
        if (!file.open(QIODevice::WriteOnly) || file.write(raw) != raw.size()) {
            QMessageBox::warning(this, QStringLiteral("Экспорт не выполнен"), file.errorString());
            return;
        }
        setStatus(QStringLiteral("Экспортирован %1 пользователя %2.")
                      .arg(draft ? QStringLiteral("черновик") : QStringLiteral("снимок"), str(snap, "username")));
    });
}

void KdeConfigDialog::showCatalog()
{
    m_connection->get(QStringLiteral("/kde/catalog"), this, [this](const ApiResult &result) {
        if (!result.ok) {
            setStatus(result.message);
            return;
        }
        const QJsonArray entries = result.object().value(QStringLiteral("entries")).toArray();
        QDialog dialog(this);
        dialog.setWindowTitle(QStringLiteral("Совместимость исторического каталога"));
        dialog.resize(920, 620);
        auto *layout = new QVBoxLayout(&dialog);
        layout->addWidget(plainLabel(QStringLiteral("Все 587 записей сверены 26.10.2026 с исходниками Plasma 6.8.1, Frameworks 6.31.0 "
                                                    "и Gear 26.08.2. Совпадение имени ещё не подтверждает маршрут. Выберите строку "
                                                    "для описания и источников.")));
        auto *search = new QLineEdit;
        search->setPlaceholderText(QStringLiteral("Поиск среди всех записей: название, описание, ключ или статус…"));
        search->setAccessibleName(QStringLiteral("Поиск по результатам сверки каталога KDE"));
        layout->addWidget(search);
        auto *table = new QTableWidget(int(entries.size()), 5);
        table->setHorizontalHeaderLabels({QStringLiteral("Название"), QStringLiteral("Группа KDE"), QStringLiteral("Ключ KDE"),
                                          QStringLiteral("Сверка"), QStringLiteral("Редактор")});
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::SingleSelection);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        for (int row = 0; row < entries.size(); ++row) {
            const QJsonObject entry = entries.at(row).toObject();
            const QStringList values = {str(entry, "title"), str(entry, "group"), str(entry, "key"), str(entry, "audit_status"),
                                        str(entry, "status") == QLatin1String("route_checked") ? QStringLiteral("Редактирование")
                                                                                               : QStringLiteral("Только просмотр")};
            for (int column = 0; column < values.size(); ++column) {
                auto *item = new QTableWidgetItem(values[column]);
                item->setToolTip(str(entry, "description"));
                table->setItem(row, column, item);
            }
        }
        layout->addWidget(table, 1);
        QPlainTextEdit *explanation = plainView();
        explanation->setAccessibleName(QStringLiteral("Назначение настройки, актуальность и источники KDE"));
        explanation->setMaximumHeight(200);
        layout->addWidget(explanation);
        connect(table, &QTableWidget::currentCellChanged, &dialog, [table, explanation, entries] {
            const int row = table->currentRow();
            if (row < 0)
                return;
            const QJsonObject entry = entries.at(row).toObject();
            const QString routes = str(entry, "routes");
            const QString source = str(entry, "source");
            explanation->setPlainText(str(entry, "title") + QLatin1Char('\n') + str(entry, "description")
                                      + QStringLiteral("\n\nСверка: ") + str(entry, "audit_status")
                                      + QStringLiteral("\nНайденные маршруты: ") + (routes.isEmpty() ? QStringLiteral("Не подтверждены") : routes)
                                      + QStringLiteral("\nИсточники:\n")
                                      + (source.isEmpty() ? QStringLiteral("Совпадений в проверенных исходниках нет.") : source));
        });
        connect(search, &QLineEdit::textChanged, &dialog, [table, entries](const QString &query) {
            const QStringList parts = query.toCaseFolded().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
            for (int row = 0; row < entries.size(); ++row) {
                QStringList values;
                const QJsonObject entry = entries.at(row).toObject();
                for (auto it = entry.begin(); it != entry.end(); ++it)
                    values.append(it.value().toString());
                const QString haystack = values.join(QLatin1Char(' ')).toCaseFolded();
                table->setRowHidden(row, !std::all_of(parts.begin(), parts.end(), [&](const QString &part) { return haystack.contains(part); }));
            }
        });
        table->selectRow(0);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        dialog.exec();
    });
}

void KdeConfigDialog::showHelp()
{
    QMessageBox::information(
        this, QStringLiteral("Настройки KDE"),
        QStringLiteral("Выберите пользователя и файл, проверьте UID и путь. Найдите параметр и измените его в правой панели.\n\n"
                       "В разделе «Изменения» проверьте будущую запись и сохраните её. Редактор создаст копию и проверит файл после "
                       "замены.\n\n«Наследовать» убирает личное переопределение. Системная политика может запрещать изменение.\n\n"
                       "Применение зависит от приложения KDE. Оболочка и сеанс автоматически не перезапускаются. Если нужен повторный "
                       "вход, сначала сохраните открытые документы.\n\nПри конфликте или неизвестном результате выберите «Сравнить с "
                       "хостом». Предыдущие версии находятся в разделе «Восстановление»."));
}

void KdeConfigDialog::showErrorDetails()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Подробности ошибки KDE"));
    dialog.resize(760, 440);
    auto *layout = new QVBoxLayout(&dialog);
    const QString message = str(m_state, "message");
    const QString details = str(m_state, "error_details");
    layout->addWidget(plainLabel(message));
    layout->addWidget(plainView(details.isEmpty() ? message : details), 1);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

void KdeConfigDialog::focusSearch()
{
    const int row = m_navigation->currentRow();
    if (row < 1 || row > 4)
        m_navigation->setCurrentRow(4);
    m_search->setFocus();
    m_search->selectAll();
}

void KdeConfigDialog::idle()
{
    if (m_closeWhenIdle && !busy()) {
        m_closeWhenIdle = false;
        QTimer::singleShot(0, this, &KdeConfigDialog::reject);
    }
}

void KdeConfigDialog::resizeEvent(QResizeEvent *event)
{
    QDialog::resizeEvent(event);
    updateContext();
    setStatus(m_statusText);
}

void KdeConfigDialog::reject()
{
    if (m_closing) {
        if (!busy())
            QDialog::reject();
    } else if (busy()) {
        m_closeWhenIdle = true;
        sendAction(QStringLiteral("cancel"));
        setStatus(QStringLiteral("Закрываем окно после остановки операции…"));
    } else {
        guard([this] { closeClean(); });
    }
}

void KdeConfigDialog::closeClean()
{
    m_closing = true;
    if (!m_sessionId.isEmpty()) {
        // Сеанс закрывается в ядре и без ответа: окно уже не ждёт.
        m_connection->request("DELETE", QStringLiteral("/kde/sessions/%1").arg(m_sessionId), QJsonValue(), {}, m_connection,
                              [](const ApiResult &) {});
        m_sessionId.clear();
    }
    QDialog::reject();
}

void KdeConfigDialog::closeEvent(QCloseEvent *event)
{
    // Закрытие откладывается только на время операции или вопроса о черновике:
    // отклонённое событие отменило бы и выход из приложения.
    reject();
    if (isVisible())
        event->ignore();
    else
        event->accept();
}

} // namespace dno
