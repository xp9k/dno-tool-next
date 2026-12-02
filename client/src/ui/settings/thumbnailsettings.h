#pragma once

#include <QDialog>
#include <QJsonObject>
#include <QStringList>
#include <QWidget>

#include <optional>

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QFormLayout;
class QGroupBox;
class QLabel;
class QPushButton;
class QSlider;
class QToolButton;

namespace dno {

class CoreConnection;
class ThreadCountSlider;

// Ползунок с точками-остановками и подписью значения. Загруженное значение хранится
// точно, остановку выбирает только движение ползунка. Суффикс - строка или три формы
// слова после числа («секунда», «секунды», «секунд»).
struct SliderOptions {
    int decimals = 0;
    QString suffix;
    QStringList forms;
    QString special;  // подпись минимального значения («Выключен»)
    QList<double> points;
    QString stepDescription;
};

class SliderField : public QWidget
{
    Q_OBJECT

public:
    using Options = SliderOptions;

    SliderField(double minimum, double maximum, double step, SliderOptions options = SliderOptions(), QWidget *parent = nullptr);
    void setValue(double value);
    double value() const { return m_value; }
    double maximum() const { return m_maximum; }
    void setMaximum(double maximum);
    void setToolTipText(const QString &text);
    QSlider *slider() const { return m_slider; }
    QLabel *label() const { return m_label; }
    QString format(double value) const;

signals:
    void valueChanged(double value);

private:
    void rebuildPoints();
    void sync();

    double m_minimum;
    double m_maximum;
    double m_step;
    Options m_options;
    double m_value;
    QList<double> m_points;
    QSlider *m_slider;
    QLabel *m_label;
};

// Память в МиБ, сохраняющая исходные байты до правки поля (256 000 000 Б без правки
// остаются ровно 256 000 000, а не 244,141 МиБ после округления).
class MegabyteField
{
public:
    MegabyteField(qint64 maximumBytes, int stepMb);
    SliderField *control() const { return m_control; }
    void setBytes(qint64 value);
    qint64 bytes() const;

private:
    SliderField *m_control;
    qint64 m_original = 0;
    bool m_dirty = false;
};

// Заголовок-кнопка, показывающий и скрывающий группу (значения не сбрасываются).
class CollapsibleSection : public QWidget
{
    Q_OBJECT

public:
    CollapsibleSection(QGroupBox *group, bool expanded = false, QWidget *parent = nullptr);
    void setExpanded(bool expanded);
    bool isExpanded() const;
    QToolButton *toggle() const { return m_toggle; }

private:
    void apply(bool expanded);

    QGroupBox *m_group;
    QToolButton *m_toggle;
};

// Лимиты подключений одного источника миниатюр, который держит полный экран хоста: группа `vnc`
// (окно «Настройки VNC») или `veyon` (Veyon напрямую, вкладка «Миниатюры» окна «Настройки Veyon»).
class ThumbnailConnectionWidget : public QWidget
{
    Q_OBJECT

public:
    // source - "vnc" или "veyon".
    explicit ThumbnailConnectionWidget(const QString &source, QWidget *parent = nullptr);
    // group - значения группы источника, sessionRecords - записи реестра сеансов (верхняя граница сеансов).
    void setValues(const QJsonObject &group, int sessionRecords);
    // Хостов с этим источником: больше, чем сеансов, - предупреждение.
    void setHostCount(int hosts);
    QJsonObject values() const;
    // Лимиты определяют нагрузку на машину: без прав только для просмотра.
    void setMachineLocked(bool locked);

    SliderField *field(const QString &key) const { return m_fields.value(key); }
    QComboBox *screenCombo() const { return m_screen; }
    QLabel *warningLabel() const { return m_warning; }

private:
    void updateWarning();
    void updateScreenControls();
    void setScreenPixels(qint64 pixels);
    qint64 screenPixels() const;

    QString m_source;
    QHash<QString, SliderField *> m_fields;
    MegabyteField *m_memory;
    QComboBox *m_screen;
    QLabel *m_warning;
    int m_hosts = -1;
    bool m_machineLocked = false;
};

// Настройки миниатюр экранов: правится копия, сохраняет только окно. Здесь общее для источников
// (выбор источника, обновление, изображение, кэш, вид); лимиты подключений каждого источника - в
// окне его настроек, здесь - кнопка этого окна и строка состояния только выбранного источника.
class ThumbnailConfigWidget : public QWidget
{
    Q_OBJECT

public:
    explicit ThumbnailConfigWidget(const QJsonObject &settings, QWidget *parent = nullptr);
    QJsonObject values() const;

    QComboBox *backendCombo() const { return m_backend; }
    QComboBox *formatCombo() const { return m_format; }
    QComboBox *styleCombo() const { return m_style; }
    QCheckBox *requireOnlineCheck() const { return m_requireOnline; }
    SliderField *field(const QString &key) const { return m_fields.value(key); }
    CollapsibleSection *imageSection() const { return m_imageSection; }
    CollapsibleSection *advancedSection() const { return m_advancedSection; }
    // Кнопка настроек и строка состояния выбранного источника.
    QPushButton *settingsButton() const { return m_settingsButton; }
    QLabel *sourceStatus() const { return m_sourceStatus; }
    QLabel *sourceWarning() const { return m_sourceWarning; }
    bool isSourceRowVisible(QWidget *field) const;
    // Параметры, которые определяют нагрузку на машину (кэш, записи реестра), принадлежат службе:
    // без прав они только для просмотра, остальное (источник, интервал, стиль, размер, формат) меняется.
    void setMachineLocked(bool locked);
    // Ответ GET /thumbnails/settings: готовность источников, число хостов, способ связи Veyon и
    // лимиты сеансов - для строк состояния источников.
    void setSourceState(const QJsonObject &state);

signals:
    // Кнопка настроек выбранного источника (source - "vnc" или "veyon").
    void sourceSettingsRequested(const QString &source);

private:
    SliderField *sliderRow(QFormLayout *form, const QString &title, const QString &key, double minimum,
                           double maximum, double step, SliderOptions options = SliderOptions());
    void updateFormatControls();
    void updateSourceView();
    bool m_machineLocked = false;

    QHash<QString, SliderField *> m_fields;
    QJsonObject m_state;
    QFormLayout *m_captureForm;
    QPushButton *m_settingsButton;
    QLabel *m_sourceStatus;
    QLabel *m_sourceWarning;
    QComboBox *m_backend;
    QCheckBox *m_requireOnline;
    QComboBox *m_format;
    QComboBox *m_style;
    MegabyteField *m_cacheBytes;
    CollapsibleSection *m_imageSection;
    CollapsibleSection *m_advancedSection;
};

// Окно «Миниатюры экранов» (Настройки > Миниатюры экранов).
class ThumbnailSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    ThumbnailSettingsDialog(CoreConnection *connection, const QJsonObject &settings, QWidget *parent = nullptr);
    ThumbnailConfigWidget *widget() const { return m_widget; }
    void accept() override;

private:
    // Размер окна по содержимому, но не больше экрана: выше этого работает прокрутка.
    void fitToContent();
    // Окно настроек источника, после него - строки состояния заново (GET /thumbnails/settings).
    void openSourceSettings(const QString &source);
    void refreshSourceState();

    CoreConnection *m_connection;
    ThumbnailConfigWidget *m_widget;
    QDialogButtonBox *m_buttons = nullptr;
    bool m_saving = false;
};

} // namespace dno
