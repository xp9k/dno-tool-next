#include "ui/hosts/remoterecording.h"
#include "core/sessionuser.h"
#include "core/coreconnection.h"
#include "ui/common/icons.h"
#include "ui/common/viewstate.h"
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTextEdit>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace dno {

namespace {

struct Profile {
    const char16_t *name;
    const char *codec;
    const char *resolution;
    int fps;
    const char *bitrate;
};

// Профили качества (ключ - индекс).
const Profile kProfiles[] = {
    {u"Минимальная задержка", "mpeg2video", "1280x720", 15, "1M"},
    {u"Баланс", "libx264", "1280x720", 25, "2M"},
    {u"Максимальное качество", "libx264", "1920x1080", 30, "4M"},
};

const QStringList kResolutions = {QStringLiteral("1920x1080"), QStringLiteral("1280x720"), QStringLiteral("1024x768"),
                                  QStringLiteral("800x600")};
const int kDefaultFps[] = {15, 20, 25, 30, 60};

QString str(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString();
}

// Плоские кнопки-значки, как на панелях главного окна.
const QString FlatToolButtonQss = QStringLiteral(
    "QToolButton { padding: 0 4px 0 0; margin: 0; border: 1px solid transparent; border-radius: 4px; "
    "background: transparent; }"
    "QToolButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
    "QToolButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"
    "QToolButton:disabled { background: transparent; border: 1px solid transparent; }");

// Иконка темы; по ключу MainWindow::refreshIcons перерисует её при смене темы иконок.
void setButtonIcon(QToolButton *button, const QString &key)
{
    button->setIcon(icons::icon(key));
    button->setProperty("dnoIconKey", key);
}

// Кнопка с иконкой и подписью; iconOnly - только иконка (подпись уходит в подсказку).
QToolButton *toolButton(const QString &iconKey, const QString &text, const QString &tip = QString(),
                        bool iconOnly = false)
{
    auto *button = new QToolButton;
    button->setText(text);
    button->setAccessibleName(text);
    button->setToolTip(!tip.isEmpty() ? tip : iconOnly ? text : QString());
    button->setAutoRaise(true);
    button->setStyleSheet(FlatToolButtonQss);
    button->setToolButtonStyle(iconOnly ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextBesideIcon);
    button->setIconSize(iconOnly ? QSize(20, 20) : QSize(24, 24));
    setButtonIcon(button, iconKey);
    return button;
}

// Число с согласованным словом: 1 камера, 2 камеры, 5 камер.
QString counted(int n, const QString &one, const QString &few, const QString &many)
{
    const int mod10 = n % 10, mod100 = n % 100;
    const QString &word = mod10 == 1 && mod100 != 11                              ? one
                          : mod10 >= 2 && mod10 <= 4 && (mod100 < 10 || mod100 >= 20) ? few
                                                                                      : many;
    return QStringLiteral("%1 %2").arg(n).arg(word);
}

bool hasExtension(const QString &path);

QString findInPath(const QString &name)
{
    if (name.isEmpty())
        return {};
    const QFileInfo info(name);
    if (info.isAbsolute())
        return info.isFile() && info.isExecutable() ? QDir::toNativeSeparators(info.absoluteFilePath()) : QString();
    QString found = QDir::toNativeSeparators(QStandardPaths::findExecutable(name));
#ifdef Q_OS_WIN
    // Расширение пишется как в PATHEXT («vlc.EXE»), как его показывает поиск в PATH системы.
    if (!found.isEmpty() && !hasExtension(name)) {
        const QString suffix = found.mid(found.lastIndexOf(QLatin1Char('.')));
        for (const QString &ext : qEnvironmentVariable("PATHEXT").split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            if (ext.compare(suffix, Qt::CaseInsensitive) == 0) {
                found = found.left(found.size() - suffix.size()) + ext;
                break;
            }
        }
    }
#endif
    return found;
}

// Плеер по имени: сначала PATH, затем обычные места установки (VLC на Windows в PATH не попадает).
QString findPlayer(const QString &name)
{
    QString found = findInPath(name);
    if (!found.isEmpty())
        return found;
    QStringList candidates;
#ifdef Q_OS_WIN
    QStringList roots;
    for (const char *variable : {"ProgramFiles", "ProgramW6432", "ProgramFiles(x86)"})
        roots << qEnvironmentVariable(variable);
    roots << qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("/Programs");
    for (const QString &root : std::as_const(roots)) {
        if (root.isEmpty() || root == QStringLiteral("/Programs"))
            continue;
        if (name == QLatin1String("vlc"))
            candidates << root + QStringLiteral("/VideoLAN/VLC/vlc.exe");
        else if (name == QLatin1String("ffplay"))
            candidates << root + QStringLiteral("/ffmpeg/bin/ffplay.exe");
    }
#else
    for (const QString &dir : {QStringLiteral("/usr/bin"), QStringLiteral("/usr/local/bin"), QStringLiteral("/snap/bin"),
                               QStringLiteral("/opt/bin")})
        candidates << dir + QLatin1Char('/') + name;
    if (name == QLatin1String("vlc"))
        candidates << QStringLiteral("/var/lib/flatpak/exports/bin/org.videolan.VLC");
#endif
    for (const QString &candidate : std::as_const(candidates)) {
        found = findInPath(candidate);
        if (!found.isEmpty())
            return found;
    }
    return {};
}

int area(const QString &resolution)
{
    const QStringList parts = resolution.split(QLatin1Char('x'));
    return parts.size() == 2 ? parts[0].toInt() * parts[1].toInt() : 0;
}

QStringList byAreaDesc(QStringList resolutions)
{
    std::stable_sort(resolutions.begin(), resolutions.end(),
                     [](const QString &a, const QString &b) { return area(a) > area(b); });
    return resolutions;
}

// Данные пункта FPS: целое число как int, дробное как double (так их хранит вид окна).
QVariant fpsData(double fps)
{
    return std::floor(fps) == fps ? QVariant(int(fps)) : QVariant(fps);
}

// У имени файла есть расширение: точка в имени после ведущих точек.
bool hasExtension(const QString &path)
{
    QString base = path.mid(std::max(path.lastIndexOf(QLatin1Char('/')), path.lastIndexOf(QLatin1Char('\\'))) + 1);
    while (base.startsWith(QLatin1Char('.')))
        base.remove(0, 1);
    return base.contains(QLatin1Char('.'));
}

} // namespace

RemoteRecordingDialog::RemoteRecordingDialog(CoreConnection *connection, const QJsonObject &host, QWidget *parent)
    : QDialog(parent), m_connection(connection), m_iid(str(host, "iid")), m_name(str(host, "name")),
      m_host(str(host, "host"))
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Удалённая запись - %1").arg(m_name));
    resize(820, 650);
    setWindowModality(Qt::NonModal);
    setAttribute(Qt::WA_DeleteOnClose);
    buildUi();
    loadSettings();
    updateConnectionUrl();
    updateButtons();
    updateLocalStatus();
}

// --- Интерфейс ---------------------------------------------------------------------------

void RemoteRecordingDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(6);

    // Вкладка «Источник»
    auto *sourceTab = new QWidget();
    auto *sourceLayout = new QVBoxLayout(sourceTab);
    sourceLayout->setSpacing(6);

    auto *captureRow = new QFormLayout();
    captureRow->setSpacing(4);
    m_captureTypeCombo = new QComboBox();
    m_captureTypeCombo->addItem(QStringLiteral("Экран (x11grab)"), QStringLiteral("x11grab"));
    m_captureTypeCombo->addItem(QStringLiteral("Камера (v4l2)"), QStringLiteral("v4l2"));
    connect(m_captureTypeCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::captureTypeChanged);

    m_captureInputCombo = new QComboBox();
    m_captureInputCombo->setEditable(false);
    m_captureInputCombo->setPlaceholderText(QStringLiteral(":0.0"));
    connect(m_captureInputCombo, &QComboBox::currentTextChanged, this, &RemoteRecordingDialog::updateConnectionUrl);
    connect(m_captureInputCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::deviceSelected);

    m_scanButton = toolButton(QStringLiteral("info_devices"), QStringLiteral("Найти устройства"),
                              QStringLiteral("Опросить хост: мониторы (экран) или камеры (v4l2) и звуковые устройства"));
    connect(m_scanButton, &QToolButton::clicked, this, &RemoteRecordingDialog::scanDevices);

    auto *captureInputRow = new QHBoxLayout();
    captureInputRow->setSpacing(4);
    captureInputRow->addWidget(m_captureInputCombo, 1);
    captureInputRow->addWidget(m_scanButton);
    captureRow->addRow(QStringLiteral("Тип захвата:"), m_captureTypeCombo);
    captureRow->addRow(QStringLiteral("Источник:"), captureInputRow);
    sourceLayout->addLayout(captureRow);

    // Видео
    auto *videoGroup = new QGroupBox(QStringLiteral("Видео"));
    videoGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    auto *videoLayout = new QFormLayout(videoGroup);
    videoLayout->setSpacing(4);

    m_profileCombo = new QComboBox();
    for (int i = 0; i < 3; ++i)
        m_profileCombo->addItem(QString::fromUtf16(kProfiles[i].name), i);
    connect(m_profileCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::profileChanged);

    m_inputFormatCombo = new QComboBox();
    m_inputFormatCombo->addItem(QStringLiteral("Авто"), QString());
    m_inputFormatCombo->addItem(QStringLiteral("MJPEG (высокий FPS)"), QStringLiteral("mjpeg"));
    m_inputFormatCombo->addItem(QStringLiteral("YUYV (raw)"), QStringLiteral("yuyv422"));
    m_inputFormatCombo->addItem(QStringLiteral("NV12"), QStringLiteral("nv12"));
    m_inputFormatCombo->addItem(QStringLiteral("UYVY"), QStringLiteral("uyvy422"));

    m_codecCombo = new QComboBox();
    m_codecCombo->addItem(QStringLiteral("MPEG-2 (лёгкий)"), QStringLiteral("mpeg2video"));
    m_codecCombo->addItem(QStringLiteral("MPEG-4"), QStringLiteral("mpeg4"));
    m_codecCombo->addItem(QStringLiteral("H.264"), QStringLiteral("libx264"));
    m_codecCombo->addItem(QStringLiteral("H.265"), QStringLiteral("libx265"));

    m_resolutionCombo = new QComboBox();
    for (const QString &resolution : kResolutions)
        m_resolutionCombo->addItem(resolution, resolution);
    connect(m_resolutionCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::resolutionChanged);

    m_fpsCombo = new QComboBox();
    m_fpsCombo->addItem(QStringLiteral("25"), 25);

    const QRegularExpression bitrateRx(QStringLiteral("^\\d+[kKmMgG]?$"));
    m_bitrateEdit = new QLineEdit();
    m_bitrateEdit->setPlaceholderText(QStringLiteral("2M"));
    m_bitrateEdit->setText(QStringLiteral("2M"));
    m_bitrateEdit->setValidator(new QRegularExpressionValidator(bitrateRx, this));

    videoLayout->addRow(QStringLiteral("Профиль:"), m_profileCombo);
    videoLayout->addRow(QStringLiteral("Формат ввода:"), m_inputFormatCombo);
    videoLayout->addRow(QStringLiteral("Кодек:"), m_codecCombo);
    videoLayout->addRow(QStringLiteral("Разрешение:"), m_resolutionCombo);
    videoLayout->addRow(QStringLiteral("FPS:"), m_fpsCombo);
    videoLayout->addRow(QStringLiteral("Битрейт видео:"), m_bitrateEdit);

    // Аудио
    m_audioGroup = new QGroupBox(QStringLiteral("Аудио"));
    m_audioGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    m_audioGroup->setCheckable(true);
    m_audioGroup->setChecked(false);
    auto *audioLayout = new QFormLayout(m_audioGroup);
    audioLayout->setSpacing(4);

    m_audioSourceCombo = new QComboBox();
    m_audioSourceCombo->addItem(QStringLiteral("PulseAudio"), QStringLiteral("pulse"));
    m_audioSourceCombo->addItem(QStringLiteral("ALSA"), QStringLiteral("alsa"));
    connect(m_audioSourceCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::audioDriverChanged);

    m_audioDeviceCombo = new QComboBox();
    m_audioDeviceCombo->setEditable(true);
    m_audioDeviceCombo->setPlaceholderText(QStringLiteral("Нажмите «Найти устройства»"));

    m_audioCodecCombo = new QComboBox();
    m_audioCodecCombo->addItem(QStringLiteral("AAC"), QStringLiteral("aac"));
    m_audioCodecCombo->addItem(QStringLiteral("MP3"), QStringLiteral("libmp3lame"));
    m_audioCodecCombo->addItem(QStringLiteral("PCM 16-bit"), QStringLiteral("pcm_s16le"));
    m_audioCodecCombo->addItem(QStringLiteral("Opus"), QStringLiteral("libopus"));

    m_audioBitrateEdit = new QLineEdit();
    m_audioBitrateEdit->setPlaceholderText(QStringLiteral("128k"));
    m_audioBitrateEdit->setText(QStringLiteral("128k"));
    m_audioBitrateEdit->setValidator(new QRegularExpressionValidator(bitrateRx, this));

    audioLayout->addRow(QStringLiteral("Драйвер:"), m_audioSourceCombo);
    audioLayout->addRow(QStringLiteral("Устройство:"), m_audioDeviceCombo);
    audioLayout->addRow(QStringLiteral("Кодек:"), m_audioCodecCombo);
    audioLayout->addRow(QStringLiteral("Битрейт:"), m_audioBitrateEdit);

    auto *paramsRow = new QHBoxLayout();
    paramsRow->setSpacing(8);
    paramsRow->addWidget(videoGroup, 1);
    paramsRow->addWidget(m_audioGroup, 1);
    sourceLayout->addLayout(paramsRow);

    // Вложенные вкладки «Стрим» и «Запись»
    m_modeTabs = new QTabWidget();

    auto *streamTab = new QWidget();
    auto *streamLayout = new QVBoxLayout(streamTab);
    streamLayout->setSpacing(6);

    m_engineCombo = new QComboBox();
    m_engineCombo->addItem(QStringLiteral("GStreamer (RTSP)"), QStringLiteral("gstreamer"));
    m_engineCombo->addItem(QStringLiteral("FFmpeg"), QStringLiteral("ffmpeg"));
    connect(m_engineCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::engineChanged);

    m_gstInstallButton = toolButton(QStringLiteral("menu_archive"), QStringLiteral("Установить"),
                                    QStringLiteral("Установить GStreamer на удалённый хост через dnf"));
    connect(m_gstInstallButton, &QToolButton::clicked, this, &RemoteRecordingDialog::installGstreamer);
    m_gstStatusLabel = new QLabel(QString());

    m_transportCombo = new QComboBox();
    m_transportCombo->addItem(QStringLiteral("TCP (listen)"), QStringLiteral("tcp"));
    m_transportCombo->addItem(QStringLiteral("HTTP (listen)"), QStringLiteral("http"));
    connect(m_transportCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::transportChanged);

    m_portSpin = new QSpinBox();
    m_portSpin->setRange(1024, 65535);
    m_portSpin->setValue(8080);
    connect(m_portSpin, &QSpinBox::valueChanged, this, &RemoteRecordingDialog::updateConnectionUrl);

    auto *engineRow = new QHBoxLayout();
    engineRow->setSpacing(4);
    engineRow->addWidget(m_engineCombo, 1);
    engineRow->addWidget(m_gstInstallButton);
    engineRow->addWidget(m_gstStatusLabel);

    auto *protoRow = new QHBoxLayout();
    protoRow->setSpacing(6);
    auto *protoLabel = new QLabel(QStringLiteral("Протокол:"));
    protoLabel->setBuddy(m_transportCombo);
    protoRow->addWidget(protoLabel);
    protoRow->addWidget(m_transportCombo, 1);
    auto *portLabel = new QLabel(QStringLiteral("Порт:"));
    portLabel->setBuddy(m_portSpin);
    protoRow->addWidget(portLabel);
    protoRow->addWidget(m_portSpin, 1);
    m_passwordCheck = new QCheckBox(QStringLiteral("Пароль на поток"));
    m_passwordCheck->setToolTip(QStringLiteral("Создать пароль для подключения к RTSP-потоку на время трансляции.\n"
                                               "Логин и пароль входят в URL потока внизу окна.\n"
                                               "Доступно только для GStreamer (RTSP)."));
    protoRow->addWidget(m_passwordCheck);

    auto *protoForm = new QFormLayout();
    protoForm->setSpacing(6);
    protoForm->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    protoForm->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    protoForm->addRow(QStringLiteral("Движок:"), engineRow);
    protoForm->addRow(protoRow);
    streamLayout->addLayout(protoForm);

    // Пути к плеерам
    auto *pathsGroup = new QGroupBox(QStringLiteral("Пути к плеерам"));
    pathsGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto *pathsForm = new QFormLayout(pathsGroup);
    pathsForm->setSpacing(4);
    m_ffplayPathEdit = new QLineEdit();
    m_vlcPathEdit = new QLineEdit();
    const QList<QPair<QLineEdit *, QString>> players = {{m_ffplayPathEdit, QStringLiteral("ffplay")},
                                                         {m_vlcPathEdit, QStringLiteral("vlc")}};
    for (const auto &[edit, name] : players) {
        connect(edit, &QLineEdit::editingFinished, this, [this, edit, name] { validateBinaryField(edit, name); });
        auto *row = new QHBoxLayout();
        row->setSpacing(4);
        row->addWidget(edit);
        auto *browse = toolButton(QStringLiteral("menu_folder"), QStringLiteral("Обзор…"),
                                  QStringLiteral("Выбрать исполняемый файл %1").arg(name), true);
        connect(browse, &QToolButton::clicked, this, [this, edit, name] { browsePath(name, edit); });
        row->addWidget(browse);
        pathsForm->addRow(name.left(1).toUpper() + name.mid(1) + QLatin1Char(':'), row);
    }
    streamLayout->addWidget(pathsGroup);

    // Кнопки управления потоком
    auto *streamButtons = new QHBoxLayout();
    streamButtons->setSpacing(4);
    // Подпись и иконку кнопки запуска задаёт updateButtons по состоянию сеанса.
    m_startButton = toolButton(QStringLiteral("ve_play"), QString());
    m_ffplayButton = toolButton(QStringLiteral("player_ffplay"), QStringLiteral("ffplay"),
                                QStringLiteral("Открыть поток в ffplay"));
    m_vlcButton = toolButton(QStringLiteral("player_vlc"), QStringLiteral("VLC"),
                             QStringLiteral("Открыть поток в VLC"));
    connect(m_startButton, &QToolButton::clicked, this, [this] { toggleSession(QStringLiteral("stream")); });
    connect(m_ffplayButton, &QToolButton::clicked, this, [this] { openInPlayer(QStringLiteral("ffplay")); });
    connect(m_vlcButton, &QToolButton::clicked, this, [this] { openInPlayer(QStringLiteral("vlc")); });
    streamButtons->addWidget(m_startButton);
    streamButtons->addStretch();
    m_streamLogButton = toolButton(QStringLiteral("menu_results"), QStringLiteral("Лог"),
                                   QStringLiteral("Просмотреть лог трансляции"));
    connect(m_streamLogButton, &QToolButton::clicked, this, [this] { showLogDialog(false); });
    streamButtons->addWidget(m_streamLogButton);
    streamButtons->addWidget(m_ffplayButton);
    streamButtons->addWidget(m_vlcButton);
    streamLayout->addLayout(streamButtons);

    // Запись идущей трансляции на этот компьютер: поток принимает ядро (та же библиотека, что у записи камер).
    auto *localGroup = new QGroupBox(QStringLiteral("Запись трансляции на этот компьютер"));
    localGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto *localLayout = new QVBoxLayout(localGroup);
    localLayout->setSpacing(4);
    auto *localDirRow = new QHBoxLayout();
    localDirRow->setSpacing(4);
    auto *localDirLabel = new QLabel(QStringLiteral("Папка:"));
    m_localDirEdit = new QLineEdit();
    m_localDirEdit->setPlaceholderText(QStringLiteral("Папка для файлов записи"));
    localDirLabel->setBuddy(m_localDirEdit);
    auto *localBrowse = toolButton(QStringLiteral("menu_folder"), QStringLiteral("Обзор…"),
                                   QStringLiteral("Выбрать папку для записи"), true);
    connect(localBrowse, &QToolButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Папка для записи трансляции"),
                                                              m_localDirEdit->text());
        if (!dir.isEmpty())
            m_localDirEdit->setText(QDir::toNativeSeparators(dir));
    });
    localDirRow->addWidget(localDirLabel);
    localDirRow->addWidget(m_localDirEdit, 1);
    localDirRow->addWidget(localBrowse);
    localLayout->addLayout(localDirRow);
    auto *localButtons = new QHBoxLayout();
    localButtons->setSpacing(4);
    // Подпись и иконку задаёт updateButtons по состоянию записи.
    m_localRecButton = toolButton(QStringLiteral("menu_camera_record"), QString());
    connect(m_localRecButton, &QToolButton::clicked, this, &RemoteRecordingDialog::toggleLocalRecording);
    m_localFolderButton = toolButton(QStringLiteral("menu_folder"), QStringLiteral("Открыть папку"),
                                     QStringLiteral("Открыть папку с записями"));
    connect(m_localFolderButton, &QToolButton::clicked, this, [this] {
        const QString dir = m_localDirEdit->text().trimmed();
        if (!dir.isEmpty() && QFileInfo(dir).isDir())
            sessionuser::openUrl(QUrl::fromLocalFile(dir));
    });
    localButtons->addWidget(m_localRecButton);
    localButtons->addStretch();
    localButtons->addWidget(m_localFolderButton);
    localLayout->addLayout(localButtons);
    m_localStatus = new QLabel(QString());
    m_localStatus->setWordWrap(true);
    m_localStatus->setTextInteractionFlags(Qt::TextSelectableByMouse);
    localLayout->addWidget(m_localStatus);
    streamLayout->addWidget(localGroup);
    streamLayout->addStretch();

    // URL потока: известен только после запуска, поэтому внизу вкладки.
    auto *urlRow = new QHBoxLayout();
    urlRow->setSpacing(4);
    auto *urlLabel = new QLabel(QStringLiteral("URL потока:"));
    m_urlEdit = new QLineEdit();
    m_urlEdit->setReadOnly(true);
    m_urlEdit->setPlaceholderText(QStringLiteral("URL появится после запуска сервера"));
    urlLabel->setBuddy(m_urlEdit);
    urlRow->addWidget(urlLabel);
    urlRow->addWidget(m_urlEdit, 1);
    m_copyUrlButton = toolButton(QStringLiteral("menu_copy_path"), QStringLiteral("Копировать URL"),
                                 QStringLiteral("Копировать URL в буфер обмена"), true);
    connect(m_copyUrlButton, &QToolButton::clicked, this, &RemoteRecordingDialog::copyUrl);
    urlRow->addWidget(m_copyUrlButton);
    streamLayout->addLayout(urlRow);
    m_modeTabs->addTab(streamTab, QStringLiteral("Стрим"));

    // Вкладка «Запись»
    auto *recTab = new QWidget();
    auto *recLayout = new QVBoxLayout(recTab);
    recLayout->setSpacing(6);

    auto *recSettingsGroup = new QGroupBox(QStringLiteral("Настройки записи"));
    recSettingsGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto *recSettingsLayout = new QVBoxLayout(recSettingsGroup);
    recSettingsLayout->setSpacing(4);
    m_recPathEdit = new QLineEdit();
    m_recPathEdit->setPlaceholderText(QStringLiteral("/home/user/recordings"));
    auto *recPathsForm = new QFormLayout();
    recPathsForm->setSpacing(4);
    recPathsForm->addRow(QStringLiteral("Путь на сервере:"), m_recPathEdit);
    m_recFormatCombo = new QComboBox();
    m_recFormatCombo->addItem(QStringLiteral("MKV (рекомендуется)"), QStringLiteral("mkv"));
    m_recFormatCombo->addItem(QStringLiteral("MP4"), QStringLiteral("mp4"));
    m_recFormatCombo->addItem(QStringLiteral("TS"), QStringLiteral("ts"));
    m_recFormatCombo->addItem(QStringLiteral("AVI"), QStringLiteral("avi"));
    recPathsForm->addRow(QStringLiteral("Формат:"), m_recFormatCombo);
    m_recFilenameEdit = new QLineEdit();
    connect(m_recFilenameEdit, &QLineEdit::editingFinished, this, &RemoteRecordingDialog::filenameEdited);
    recPathsForm->addRow(QStringLiteral("Файл записи:"), m_recFilenameEdit);
    recSettingsLayout->addLayout(recPathsForm);
    m_tmpWarning = new QLabel(QStringLiteral("/tmp - временное хранилище: записи могут удаляться при перезагрузке."));
    m_tmpWarning->setWordWrap(true);
    recSettingsLayout->addWidget(m_tmpWarning);
    connect(m_recPathEdit, &QLineEdit::textChanged, this, &RemoteRecordingDialog::updateTmpWarning);
    recLayout->addWidget(recSettingsGroup);

    auto *recInfoGroup = new QGroupBox(QStringLiteral("Информация"));
    recInfoGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto *recInfoLayout = new QFormLayout(recInfoGroup);
    recInfoLayout->setSpacing(2);
    m_recFileLabel = new QLabel(QStringLiteral("-"));
    m_recSizeLabel = new QLabel(QStringLiteral("-"));
    m_recDurationLabel = new QLabel(QStringLiteral("-"));
    recInfoLayout->addRow(QStringLiteral("Файл:"), m_recFileLabel);
    recInfoLayout->addRow(QStringLiteral("Размер:"), m_recSizeLabel);
    recInfoLayout->addRow(QStringLiteral("Длительность:"), m_recDurationLabel);
    recLayout->addWidget(recInfoGroup);

    auto *recButtons = new QHBoxLayout();
    recButtons->setSpacing(4);
    m_recStartButton = toolButton(QStringLiteral("menu_camera_record"), QString());
    connect(m_recStartButton, &QToolButton::clicked, this, [this] { toggleSession(QStringLiteral("record")); });
    recButtons->addWidget(m_recStartButton);
    m_recDownloadButton = toolButton(QStringLiteral("menu_download"), QStringLiteral("Скачать…"),
                                     QStringLiteral("Скачать завершённую запись с хоста"));
    connect(m_recDownloadButton, &QToolButton::clicked, this, [this] { downloadRecording(); });
    recButtons->addWidget(m_recDownloadButton);
    // Видна только во время загрузки.
    m_downloadCancelButton = toolButton(QStringLiteral("menu_abort"), QStringLiteral("Отменить загрузку"));
    connect(m_downloadCancelButton, &QToolButton::clicked, this, [this] {
        if (m_downloading)
            sendAction(QStringLiteral("cancel_download"));
    });
    recButtons->addWidget(m_downloadCancelButton);
    // Видеоредактор переносится на этапе I: кнопка видна, но недоступна.
    m_recEditorButton = toolButton(QStringLiteral("menu_video_editor"), QStringLiteral("Открыть в редакторе…"),
                                   QStringLiteral("Переносится на этапе I"));
    recButtons->addWidget(m_recEditorButton);
    recButtons->addStretch();
    m_recLogButton = toolButton(QStringLiteral("menu_results"), QStringLiteral("Лог"),
                                QStringLiteral("Просмотреть лог записи"));
    connect(m_recLogButton, &QToolButton::clicked, this, [this] { showLogDialog(true); });
    recButtons->addWidget(m_recLogButton);
    m_downloadStatus = new QLabel(QString());
    m_downloadStatus->setWordWrap(true);
    recLayout->addLayout(recButtons);
    recLayout->addWidget(m_downloadStatus);
    recLayout->addStretch();
    m_modeTabs->addTab(recTab, QStringLiteral("Запись"));

    sourceLayout->addWidget(m_modeTabs, 1);

    m_tabs = new QTabWidget();
    m_tabs->addTab(sourceTab, QStringLiteral("Источник"));
    layout->addWidget(m_tabs, 1);

    // Строка состояния и закрытие
    auto *closeLayout = new QHBoxLayout();
    m_sessionStatus = QStringLiteral("Не запущено");
    m_statusLabel = new QLabel(m_sessionStatus);
    m_statusLabel->setWordWrap(true);
    m_statusLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    closeLayout->addWidget(m_statusLabel, 1);
    // Видна, пока связь с процессом на хосте потеряна.
    m_retryButton = toolButton(QStringLiteral("menu_refresh"), QStringLiteral("Повторить проверку"),
                               QStringLiteral("Снова опросить процесс на хосте"));
    connect(m_retryButton, &QToolButton::clicked, this, [this] { sendAction(QStringLiteral("poll")); });
    m_closeButton = toolButton(QStringLiteral("menu_exit"), QStringLiteral("Закрыть"));
    connect(m_closeButton, &QToolButton::clicked, this, &QWidget::close);
    closeLayout->addWidget(m_retryButton);
    closeLayout->addWidget(m_closeButton);
    layout->addLayout(closeLayout);

    // Имя файла обновляется при смене формата
    connect(m_recFormatCombo, &QComboBox::currentIndexChanged, this, &RemoteRecordingDialog::updateRecFilename);
    updateRecFilename();

    // Начальное состояние движка
    engineChanged(0);
}

// --- Сеанс ядра -------------------------------------------------------------------------

void RemoteRecordingDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    if (m_sessionId.isEmpty() && !m_opening && !m_closeReady)
        openSession();
}

void RemoteRecordingDialog::openSession()
{
    m_opening = true;
    QPointer<RemoteRecordingDialog> self(this);
    CoreConnection *connection = m_connection;
    // Ответ ждёт соединение: сеанс окна, закрытого раньше ответа, закрывается сразу.
    connection->request("POST", QStringLiteral("/hosts/%1/recording/sessions").arg(m_iid), QJsonObject(), {}, connection,
                        [self, connection](const ApiResult &result) {
                            const QString id = result.object().value(QStringLiteral("session_id")).toString();
                            if (!self || self->m_closeReady) {
                                if (result.ok && !id.isEmpty())
                                    connection->request("DELETE", QStringLiteral("/recording/sessions/%1").arg(id),
                                                        QJsonValue(), {}, connection, [](const ApiResult &) {});
                                return;
                            }
                            self->m_opening = false;
                            if (!result.ok) {
                                self->m_statusLabel->setText(result.message);
                                return;
                            }
                            self->m_sessionId = id;
                            self->applyState(result.object().value(QStringLiteral("state")).toObject());
                            self->loadLocalRecording();
                            self->updateButtons();
                            // Сессия могла остаться работать после закрытия окна: найти её.
                            self->sendAction(QStringLiteral("discover"));
                        });
}

void RemoteRecordingDialog::sendAction(const QString &name, const QJsonObject &body,
                                       std::function<void(const ApiResult &)> done)
{
    if (m_sessionId.isEmpty()) {
        if (done) {
            ApiResult result;
            result.message = QStringLiteral("Нет сеанса ядра");
            done(result);
        }
        return;
    }
    m_connection->request("POST", QStringLiteral("/recording/sessions/%1/%2").arg(m_sessionId, name), body, {}, this,
                          [this, done](const ApiResult &result) {
                              if (result.ok) {
                                  applyState(result.object().value(QStringLiteral("state")).toObject());
                                  updateButtons();
                              }
                              if (done)
                                  done(result);
                          });
}

void RemoteRecordingDialog::applyState(const QJsonObject &state)
{
    // Ответы и события приходят разными путями: старый вид не заменяет новый.
    const qint64 revision = state.value(QStringLiteral("revision")).toInteger();
    if (state.isEmpty() || revision <= m_revision)
        return;
    m_revision = revision;
    m_state = state;
}

void RemoteRecordingDialog::forgetSession()
{
    if (m_sessionId.isEmpty())
        return;
    // Сеанс закрывается в ядре без ожидания ответа: окно уже закрыто.
    m_connection->request("DELETE", QStringLiteral("/recording/sessions/%1").arg(m_sessionId), QJsonValue(), {},
                          m_connection, [](const ApiResult &) {});
    m_sessionId.clear();
}

void RemoteRecordingDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    // Записи трансляций - общее событие ядра для всех программ: окно берёт элемент своего хоста.
    if (type == QLatin1String("recording.local")) {
        QJsonObject own;
        for (const QJsonValue &value : data.value(QStringLiteral("items")).toArray())
            if (str(value.toObject(), "iid") == m_iid)
                own = value.toObject();
        setLocalRecording(own);
        return;
    }
    if (m_sessionId.isEmpty() || str(data, "client_id") != m_connection->clientId() || str(data, "session_id") != m_sessionId)
        return;
    if (type == QLatin1String("recording.state")) {
        applyState(data.value(QStringLiteral("state")).toObject());
        sessionChanged();
    } else if (type == QLatin1String("recording.log")) {
        if (str(data, "mode") == QLatin1String("record"))
            appendRecLog(str(data, "line"));
        else
            appendLog(str(data, "line"));
    } else if (type == QLatin1String("recording.snapshot")) {
        sessionSnapshot(data.value(QStringLiteral("size")).toInteger());
    } else if (type == QLatin1String("recording.scanned")) {
        m_scanning = false;
        if (!m_closing)
            scanResult(data.value(QStringLiteral("video")).toArray(), data.value(QStringLiteral("audio")).toArray(),
                       data.value(QStringLiteral("monitors")).toArray(), str(data, "error"));
    } else if (type == QLatin1String("recording.gst_installed")) {
        gstInstallFinished(data.value(QStringLiteral("ok")).toBool(), str(data, "message"));
    } else if (type == QLatin1String("recording.download")) {
        m_downloadStatus->setText(QStringLiteral("Загрузка: %1%").arg(data.value(QStringLiteral("percent")).toInt()));
    } else if (type == QLatin1String("recording.downloaded")) {
        downloadFinished(str(data, "output"), str(data, "error"));
    } else if (type == QLatin1String("recording.attached")) {
        sessionAttached(data);
    } else if (type == QLatin1String("recording.drained")) {
        m_state.insert(QStringLiteral("drained"), true);
        finishClose();
    }
}

bool RemoteRecordingDialog::active() const
{
    return m_state.value(QStringLiteral("active")).toBool();
}

QString RemoteRecordingDialog::mode() const
{
    return str(m_state, "mode");
}

QString RemoteRecordingDialog::code() const
{
    return str(m_state, "code");
}

bool RemoteRecordingDialog::closing() const
{
    return m_closing || m_shutdownSent || m_state.value(QStringLiteral("closing")).toBool();
}

bool RemoteRecordingDialog::busy() const
{
    return active() || m_downloading || closing() || m_scanning || m_installing
           || m_state.value(QStringLiteral("discovering")).toBool();
}

// --- Настройки окна ----------------------------------------------------------------------

QStringList RemoteRecordingDialog::captureWidgetNames()
{
    return {QStringLiteral("capture_type_combo"), QStringLiteral("engine_combo"), QStringLiteral("transport_combo"),
            QStringLiteral("capture_input_combo"), QStringLiteral("profile_combo"), QStringLiteral("input_format_combo"),
            QStringLiteral("codec_combo"), QStringLiteral("resolution_combo"), QStringLiteral("fps_combo"),
            QStringLiteral("bitrate_edit"), QStringLiteral("port_spin"), QStringLiteral("stream_password_check"),
            QStringLiteral("_audio_group"),
            QStringLiteral("audio_source_combo"), QStringLiteral("audio_device_combo"),
            QStringLiteral("audio_codec_combo"), QStringLiteral("audio_bitrate_edit"), QStringLiteral("rec_path_edit"),
            QStringLiteral("rec_format_combo"), QStringLiteral("rec_filename_edit")};
}

QList<QWidget *> RemoteRecordingDialog::captureWidgets() const
{
    return {m_captureTypeCombo, m_engineCombo, m_transportCombo, m_captureInputCombo, m_profileCombo,
            m_inputFormatCombo, m_codecCombo, m_resolutionCombo, m_fpsCombo, m_bitrateEdit, m_portSpin, m_passwordCheck,
            m_audioGroup,
            m_audioSourceCombo, m_audioDeviceCombo, m_audioCodecCombo, m_audioBitrateEdit, m_recPathEdit,
            m_recFormatCombo, m_recFilenameEdit};
}

void RemoteRecordingDialog::loadSettings()
{
    ViewState viewState;
    m_deviceStateId = QStringLiteral("remote_recording.") + m_iid;
    const QVariantMap players = viewState.map(QStringLiteral("remote_recording.players"));
    const QList<QPair<QString, QLineEdit *>> paths = {{QStringLiteral("ffplay"), m_ffplayPathEdit},
                                                       {QStringLiteral("vlc"), m_vlcPathEdit}};
    for (const auto &[fallback, edit] : paths) {
        QString value = players.value(fallback + QStringLiteral("_path")).toString();
        // Прежнее «vlc» без пути, сохранённое, когда плеер не нашёлся, ищется заново.
        if (value.isEmpty() || (QFileInfo(value).isRelative() && findInPath(value).isEmpty()))
            value = findPlayer(fallback);
        edit->setText(value.isEmpty() ? fallback : value);
    }
    const QString localDir = players.value(QStringLiteral("local_dir")).toString();
    m_localDirEdit->setText(!localDir.isEmpty() ? localDir
                                                : QDir::toNativeSeparators(
                                                      QStandardPaths::writableLocation(QStandardPaths::MoviesLocation)
                                                      + QStringLiteral("/dno-tool")));
    const QVariantMap saved = viewState.map(m_deviceStateId);
    m_scanResults = QJsonArray::fromVariantList(saved.value(QStringLiteral("video")).toList());
    m_scanAudioResults = QJsonArray::fromVariantList(saved.value(QStringLiteral("audio")).toList());
    m_scanMonitorResults = QJsonArray::fromVariantList(saved.value(QStringLiteral("monitors")).toList());
    const QStringList names = captureWidgetNames();
    const QList<QWidget *> widgets = captureWidgets();
    for (int i = 0; i < names.size(); ++i) {
        if (!saved.contains(names[i]))
            continue;
        const QVariant value = saved.value(names[i]);
        if (auto *combo = qobject_cast<QComboBox *>(widgets[i])) {
            const QVariantMap item = value.toMap();
            int index = combo->findData(item.value(QStringLiteral("data")));
            if (index < 0) {
                combo->addItem(item.value(QStringLiteral("text")).toString(), item.value(QStringLiteral("data")));
                index = combo->count() - 1;
            }
            combo->setCurrentIndex(index);
        } else if (auto *edit = qobject_cast<QLineEdit *>(widgets[i])) {
            edit->setText(value.toString());
        } else if (auto *spin = qobject_cast<QSpinBox *>(widgets[i])) {
            spin->setValue(value.toInt());
        } else if (auto *group = qobject_cast<QGroupBox *>(widgets[i])) {
            group->setChecked(value.toBool());
        } else if (auto *check = qobject_cast<QCheckBox *>(widgets[i])) {
            check->setChecked(value.toBool());
        }
    }
    if (m_recPathEdit->text().isEmpty())
        m_recPathEdit->setText(QStringLiteral("/tmp/recordings"));
    m_generatedFilename = saved.value(QStringLiteral("generated_filename"), m_generatedFilename).toString();
    updateRecFilename();
    validateAllBinaries();
    updateTmpWarning();
}

void RemoteRecordingDialog::saveSettings()
{
    ViewState viewState;
    QVariantMap players;
    players.insert(QStringLiteral("ffplay_path"), m_ffplayPathEdit->text());
    players.insert(QStringLiteral("vlc_path"), m_vlcPathEdit->text());
    players.insert(QStringLiteral("local_dir"), m_localDirEdit->text());
    QVariantMap settings;
    settings.insert(QStringLiteral("generated_filename"), m_generatedFilename);
    settings.insert(QStringLiteral("video"), m_scanResults.toVariantList());
    settings.insert(QStringLiteral("audio"), m_scanAudioResults.toVariantList());
    settings.insert(QStringLiteral("monitors"), m_scanMonitorResults.toVariantList());
    const QStringList names = captureWidgetNames();
    const QList<QWidget *> widgets = captureWidgets();
    for (int i = 0; i < names.size(); ++i) {
        QVariant value;
        if (auto *combo = qobject_cast<QComboBox *>(widgets[i])) {
            QVariantMap item;
            item.insert(QStringLiteral("data"), combo->currentData());
            item.insert(QStringLiteral("text"), combo->currentText());
            value = item;
        } else if (auto *edit = qobject_cast<QLineEdit *>(widgets[i])) {
            value = edit->text();
        } else if (auto *spin = qobject_cast<QSpinBox *>(widgets[i])) {
            value = spin->value();
        } else if (auto *group = qobject_cast<QGroupBox *>(widgets[i])) {
            value = group->isChecked();
        } else if (auto *check = qobject_cast<QCheckBox *>(widgets[i])) {
            value = check->isChecked();
        }
        settings.insert(names[i], value);
    }
    viewState.setMap(QStringLiteral("remote_recording.players"), players);
    viewState.setMap(m_deviceStateId, settings);
}

void RemoteRecordingDialog::updateTmpWarning()
{
    QString path = m_recPathEdit->text();
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    m_tmpWarning->setVisible(path == QLatin1String("/tmp") || path.startsWith(QLatin1String("/tmp/")));
}

bool RemoteRecordingDialog::validateBinaryField(QLineEdit *edit, const QString &name)
{
    const QString text = edit->text().isEmpty() ? name : edit->text();
    const bool ok = !findInPath(text.trimmed()).isEmpty();
    edit->setToolTip(ok ? QString() : QStringLiteral("Не найден в PATH: %1").arg(text));
    return ok;
}

void RemoteRecordingDialog::validateAllBinaries()
{
    validateBinaryField(m_ffplayPathEdit, QStringLiteral("ffplay"));
    validateBinaryField(m_vlcPathEdit, QStringLiteral("vlc"));
}

// --- Профили и источник ------------------------------------------------------------------

void RemoteRecordingDialog::profileChanged(int index)
{
    // Кодек и разрешение из профиля; FPS ставит смена разрешения (наибольший поддерживаемый).
    if (index < 0)
        return;
    bool ok = false;
    const int key = m_profileCombo->currentData().toInt(&ok);
    if (!ok || key < 0 || key > 2)
        return;
    const Profile &profile = kProfiles[key];
    m_codecCombo->setCurrentIndex(m_codecCombo->findData(QString::fromLatin1(profile.codec)));
    const int resolutionIndex = m_resolutionCombo->findData(QString::fromLatin1(profile.resolution));
    if (resolutionIndex >= 0) {
        m_resolutionCombo->setCurrentIndex(resolutionIndex);
        resolutionChanged(resolutionIndex);
    }
    m_bitrateEdit->setText(QString::fromLatin1(profile.bitrate));
}

void RemoteRecordingDialog::captureTypeChanged()
{
    const QString type = m_captureTypeCombo->currentData().toString();
    m_captureInputCombo->setPlaceholderText(type == QLatin1String("x11grab") ? QStringLiteral(":0.0")
                                            : type == QLatin1String("v4l2")  ? QStringLiteral("/dev/video0")
                                                                             : QString());
    {
        QSignalBlocker blocker(m_captureInputCombo);
        m_captureInputCombo->clear();
    }
    // Устройства - из последнего поиска на этом хосте (он сохраняется в виде окна).
    if (type == QLatin1String("v4l2")) {
        {
            QSignalBlocker blocker(m_captureInputCombo);
            fillVideoDevices(m_scanResults);
            if (m_captureInputCombo->count() > 0)
                m_captureInputCombo->setCurrentIndex(0);
        }
        if (m_captureInputCombo->count() > 0)
            deviceSelected(0);
    } else if (type == QLatin1String("x11grab") && !m_scanMonitorResults.isEmpty()) {
        populateMonitorCombo(m_scanMonitorResults);
    }
    populateAudioCombo(m_audioSourceCombo->currentData().toString());
    if (type != QLatin1String("v4l2") || m_scanResults.isEmpty())
        resetResolutionDefaults();
}

void RemoteRecordingDialog::populateAudioCombo(const QString &driver)
{
    if (m_scanAudioResults.isEmpty())
        return;
    QSignalBlocker blocker(m_audioDeviceCombo);
    m_audioDeviceCombo->clear();
    for (const QJsonValue &value : m_scanAudioResults) {
        const QJsonObject item = value.toObject();
        const QString itemDriver = item.contains(QStringLiteral("driver")) ? str(item, "driver") : QStringLiteral("pulse");
        if (!driver.isEmpty() && itemDriver != driver)
            continue;
        const QString label = str(item, "description").isEmpty() ? str(item, "name") : str(item, "description");
        m_audioDeviceCombo->addItem(QStringLiteral("[%1] %2").arg(itemDriver, label), str(item, "name"));
    }
    if (m_audioDeviceCombo->count() > 0)
        m_audioDeviceCombo->setCurrentIndex(0);
}

void RemoteRecordingDialog::audioDriverChanged(int index)
{
    populateAudioCombo(m_audioSourceCombo->itemData(index).toString());
}

void RemoteRecordingDialog::populateMonitorCombo(const QJsonArray &monitors)
{
    QSignalBlocker blocker(m_captureInputCombo);
    m_captureInputCombo->clear();
    if (!monitors.isEmpty()) {
        int totalWidth = 0;
        int maxHeight = 0;
        for (const QJsonValue &value : monitors) {
            const QJsonObject monitor = value.toObject();
            totalWidth += monitor.value(QStringLiteral("width")).toInt();
            maxHeight = std::max(maxHeight, monitor.value(QStringLiteral("height")).toInt()
                                                + monitor.value(QStringLiteral("y_offset")).toInt());
        }
        m_captureInputCombo->addItem(QStringLiteral("Все мониторы (%1x%2)").arg(totalWidth).arg(maxHeight),
                                     QStringLiteral("all"));
        for (const QJsonValue &value : monitors) {
            const QJsonObject monitor = value.toObject();
            m_captureInputCombo->addItem(QStringLiteral("%1 (%2x%3+%4+%5)")
                                             .arg(str(monitor, "name"))
                                             .arg(monitor.value(QStringLiteral("width")).toInt())
                                             .arg(monitor.value(QStringLiteral("height")).toInt())
                                             .arg(monitor.value(QStringLiteral("x_offset")).toInt())
                                             .arg(monitor.value(QStringLiteral("y_offset")).toInt()),
                                         QStringLiteral("mon_%1").arg(monitor.value(QStringLiteral("index")).toInt()));
        }
        m_captureInputCombo->setCurrentIndex(0);
    } else {
        m_captureInputCombo->setPlaceholderText(QStringLiteral(":0.0"));
    }
}

void RemoteRecordingDialog::scanDevices()
{
    // Всегда свежий опрос хоста: кнопку нажимают, когда устройства могли измениться.
    if (m_scanning || closing())
        return;
    const bool scanMonitors = m_captureTypeCombo->currentData().toString() == QLatin1String("x11grab");
    m_statusLabel->setText(QStringLiteral("Поиск устройств на хосте…"));
    m_scanning = true;
    sendAction(QStringLiteral("scan"), QJsonObject{{QStringLiteral("monitors"), scanMonitors}},
               [this](const ApiResult &result) {
                   if (!result.ok) {
                       m_scanning = false;
                       scanResult({}, {}, {}, result.message);
                       updateButtons();
                   }
               });
    updateButtons();
}

void RemoteRecordingDialog::fillVideoDevices(const QJsonArray &devices)
{
    for (const QJsonValue &value : devices) {
        const QJsonObject item = value.toObject();
        QString label = str(item, "device");
        const QJsonObject caps = item.value(QStringLiteral("capabilities")).toObject();
        if (!caps.isEmpty())
            label += QStringLiteral(" (%1)").arg(byAreaDesc(caps.keys()).mid(0, 3).join(QStringLiteral(", ")));
        m_captureInputCombo->addItem(label, str(item, "device"));
    }
}

void RemoteRecordingDialog::scanResult(const QJsonArray &video, const QJsonArray &audio, const QJsonArray &monitors,
                                       const QString &error)
{
    updateButtons();
    if (!error.isEmpty()) {
        m_statusLabel->setText(QStringLiteral("Ошибка поиска устройств: ") + error);
        appendLog(QStringLiteral("[ERROR] ") + error);
        return;
    }
    const bool camera = m_captureTypeCombo->currentData().toString() == QLatin1String("v4l2");
    m_statusLabel->setText(
        QStringLiteral("Найдено: %1, %2")
            .arg(camera ? counted(int(video.size()), QStringLiteral("камера"), QStringLiteral("камеры"),
                                  QStringLiteral("камер"))
                        : counted(int(monitors.size()), QStringLiteral("монитор"), QStringLiteral("монитора"),
                                  QStringLiteral("мониторов")),
                 counted(int(audio.size()), QStringLiteral("звуковое устройство"),
                         QStringLiteral("звуковых устройства"), QStringLiteral("звуковых устройств"))));
    m_scanResults = video;
    m_scanAudioResults = audio;
    // Мониторы опрашиваются только для захвата экрана: поиск камер их не стирает.
    if (!camera)
        m_scanMonitorResults = monitors;

    const QString type = m_captureTypeCombo->currentData().toString();
    if (type == QLatin1String("v4l2")) {
        {
            QSignalBlocker blocker(m_captureInputCombo);
            m_captureInputCombo->clear();
            if (!video.isEmpty()) {
                fillVideoDevices(video);
                if (m_captureInputCombo->count() > 0)
                    m_captureInputCombo->setCurrentIndex(0);
            }
        }
        if (!video.isEmpty())
            deviceSelected(0);
    } else if (type == QLatin1String("x11grab")) {
        populateMonitorCombo(monitors);
    }
    updateConnectionUrl();
    populateAudioCombo(m_audioSourceCombo->currentData().toString());
}

void RemoteRecordingDialog::deviceSelected(int index)
{
    if (index < 0)
        return;
    const QString devicePath = m_captureInputCombo->itemData(index).toString();
    if (devicePath.isEmpty())
        return;
    if (m_captureTypeCombo->currentData().toString() == QLatin1String("x11grab")) {
        if (devicePath == QLatin1String("all")) {
            // Все мониторы: без обрезки
            resetResolutionDefaults();
            updateConnectionUrl();
            return;
        }
        for (const QJsonValue &value : m_scanMonitorResults) {
            const QJsonObject monitor = value.toObject();
            if (QStringLiteral("mon_%1").arg(monitor.value(QStringLiteral("index")).toInt()) != devicePath)
                continue;
            const QString native = QStringLiteral("%1x%2")
                                       .arg(monitor.value(QStringLiteral("width")).toInt())
                                       .arg(monitor.value(QStringLiteral("height")).toInt());
            {
                QSignalBlocker blocker(m_resolutionCombo);
                m_resolutionCombo->clear();
                m_resolutionCombo->addItem(native, native);
                for (const QString &resolution : kResolutions) {
                    if (resolution != native)
                        m_resolutionCombo->addItem(resolution, resolution);
                }
                m_resolutionCombo->setCurrentIndex(0);
            }
            resolutionChanged(0);
            updateConnectionUrl();
            return;
        }
        updateConnectionUrl();
        return;
    }
    QJsonObject caps;
    for (const QJsonValue &value : m_scanResults) {
        if (str(value.toObject(), "device") == devicePath) {
            caps = value.toObject().value(QStringLiteral("capabilities")).toObject();
            break;
        }
    }
    updateConnectionUrl();
    if (!caps.isEmpty()) {
        {
            QSignalBlocker blocker(m_resolutionCombo);
            m_resolutionCombo->clear();
            for (const QString &resolution : byAreaDesc(caps.keys()))
                m_resolutionCombo->addItem(resolution, resolution);
            if (m_resolutionCombo->count() > 0)
                m_resolutionCombo->setCurrentIndex(0);
        }
        resolutionChanged(0);
    }
}

void RemoteRecordingDialog::resolutionChanged(int index)
{
    if (index < 0)
        return;
    const QString resolution = m_resolutionCombo->itemData(index).toString();
    if (resolution.isEmpty())
        return;
    const QString devicePath = m_captureInputCombo->currentData().toString();
    QList<double> supported;
    for (const QJsonValue &value : m_scanResults) {
        const QJsonObject item = value.toObject();
        if (str(item, "device") != devicePath)
            continue;
        for (const QJsonValue &fps : item.value(QStringLiteral("capabilities")).toObject().value(resolution).toArray()) {
            if (!supported.contains(fps.toDouble()))
                supported.append(fps.toDouble());
        }
        break;
    }
    QSignalBlocker blocker(m_fpsCombo);
    m_fpsCombo->clear();
    if (!supported.isEmpty()) {
        std::sort(supported.begin(), supported.end());
        for (double fps : supported)
            m_fpsCombo->addItem(QString::number(fps), fpsData(fps));
        m_fpsCombo->setCurrentIndex(m_fpsCombo->count() - 1);
    } else {
        for (int fps : kDefaultFps)
            m_fpsCombo->addItem(QString::number(fps), fps);
        m_fpsCombo->setCurrentIndex(2);
    }
}

void RemoteRecordingDialog::resetResolutionDefaults()
{
    {
        QSignalBlocker blocker(m_resolutionCombo);
        m_resolutionCombo->clear();
        for (const QString &resolution : kResolutions)
            m_resolutionCombo->addItem(resolution, resolution);
        m_resolutionCombo->setCurrentIndex(0);
    }
    {
        QSignalBlocker blocker(m_fpsCombo);
        m_fpsCombo->clear();
        for (int fps : kDefaultFps)
            m_fpsCombo->addItem(QString::number(fps), fps);
        m_fpsCombo->setCurrentIndex(2);
    }
    m_inputFormatCombo->setCurrentIndex(0);
}

QString RemoteRecordingDialog::captureInput() const
{
    const QVariant data = m_captureInputCombo->currentData();
    const QString text = m_captureInputCombo->currentText().trimmed();
    if (m_captureInputCombo->isEditable()
        && m_captureInputCombo->currentText() != m_captureInputCombo->itemText(m_captureInputCombo->currentIndex()))
        return text;
    if (!data.isValid() && !text.isEmpty())
        return text;
    const QString value = data.toString();
    if (value == QLatin1String("all") || value.startsWith(QLatin1String("mon_")))
        return QStringLiteral(":0.0");
    if (!value.isEmpty())
        return value;
    const QString type = m_captureTypeCombo->currentData().toString();
    return type == QLatin1String("x11grab") ? QStringLiteral(":0.0")
           : type == QLatin1String("v4l2")  ? QStringLiteral("/dev/video0")
                                            : QString();
}

QString RemoteRecordingDialog::streamUrl() const
{
    const QString transport = m_transportCombo->currentData().toString();
    const int port = m_portSpin->value();
    if (transport == QLatin1String("http"))
        return QStringLiteral("http://%1:%2/stream.ts").arg(m_host).arg(port);
    if (transport == QLatin1String("rtsp"))
        return QStringLiteral("rtsp://%1:%2/stream").arg(m_host).arg(port);
    return QStringLiteral("tcp://%1:%2").arg(m_host).arg(port);
}

void RemoteRecordingDialog::updateConnectionUrl()
{
    const QString url = active() ? str(m_state, "url") : streamUrl();
    m_urlEdit->setPlaceholderText(QStringLiteral("URL: ") + url);
}

// --- Движок и установка GStreamer ---------------------------------------------------------

void RemoteRecordingDialog::engineChanged(int index)
{
    const QString engine = index >= 0 ? m_engineCombo->currentData().toString() : QStringLiteral("gstreamer");
    const bool gst = engine == QLatin1String("gstreamer");
    m_gstInstallButton->setVisible(gst);
    m_gstStatusLabel->setVisible(gst);
    // Пароль поддерживает только RTSP-сервер GStreamer.
    m_passwordCheck->setVisible(gst);
    {
        QSignalBlocker blocker(m_transportCombo);
        m_transportCombo->clear();
        if (!gst) {
            // FFmpeg: TCP и HTTP
            m_transportCombo->addItem(QStringLiteral("TCP (listen)"), QStringLiteral("tcp"));
            m_transportCombo->addItem(QStringLiteral("HTTP (listen)"), QStringLiteral("http"));
            m_portSpin->setValue(8080);
        } else {
            // GStreamer: только RTSP
            m_transportCombo->addItem(QStringLiteral("RTSP"), QStringLiteral("rtsp"));
            m_portSpin->setValue(8554);
        }
    }
    updateConnectionUrl();
    updateButtons();
}

void RemoteRecordingDialog::transportChanged(int)
{
    const QString transport = m_transportCombo->currentData().toString();
    if (transport == QLatin1String("rtsp"))
        m_portSpin->setValue(8554);
    else if (m_portSpin->value() == 8554)
        m_portSpin->setValue(8080);
    updateConnectionUrl();
}

void RemoteRecordingDialog::installGstreamer()
{
    if (active() || closing() || m_installing)
        return;
    m_installing = true;
    m_gstInstallButton->setEnabled(false);
    m_gstStatusLabel->setText(QStringLiteral("Установка GStreamer..."));
    sendAction(QStringLiteral("install_gstreamer"), {}, [this](const ApiResult &result) {
        if (!result.ok)
            gstInstallFinished(false, result.message);
    });
    updateButtons();
}

void RemoteRecordingDialog::gstInstallFinished(bool success, const QString &message)
{
    m_installing = false;
    m_gstInstallButton->setEnabled(true);
    if (success) {
        m_gstStatusLabel->setStyleSheet(QStringLiteral("color: green;"));
        m_gstStatusLabel->setText(QStringLiteral("✅ ") + message);
    } else {
        m_gstStatusLabel->setStyleSheet(QStringLiteral("color: red;"));
        m_gstStatusLabel->setText(QStringLiteral("❌ ") + message);
    }
}

void RemoteRecordingDialog::copyUrl()
{
    QString url = m_urlEdit->text();
    if (url.isEmpty()) {
        const QString placeholder = m_urlEdit->placeholderText();
        if (placeholder.startsWith(QLatin1String("URL: ")))
            url = placeholder.mid(5).split(QLatin1Char(' ')).value(0);
    }
    if (url.isEmpty())
        return;
    QApplication::clipboard()->setText(url);
    // Галочка на время: ключ иконки не меняется, смена темы вернёт обычную иконку.
    m_copyUrlButton->setIcon(icons::icon(QStringLiteral("result_success")));
    QToolButton *button = m_copyUrlButton;
    QTimer::singleShot(1200, button, [button] { button->setIcon(icons::icon(QStringLiteral("menu_copy_path"))); });
}

void RemoteRecordingDialog::browsePath(const QString &name, QLineEdit *edit)
{
#ifdef Q_OS_WIN
    const QString filter = QStringLiteral("Исполняемые файлы (*.exe);;Все файлы (*)");
#else
    const QString filter = QStringLiteral("Все файлы (*)");
#endif
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Выберите %1").arg(name), QString(), filter);
    if (path.isEmpty())
        return;
    edit->setText(path);
    validateBinaryField(edit, name);
    saveSettings();
}

// --- Запуск и остановка -------------------------------------------------------------------

QJsonObject RemoteRecordingDialog::captureSettings(QJsonObject *deviceEntry, QJsonObject *monitor) const
{
    QVariant fps = m_fpsCombo->currentData();
    if (!fps.isValid() || fps.toDouble() == 0)
        fps = 25;
    QString resolution = m_resolutionCombo->currentData().toString();
    if (resolution.isEmpty())
        resolution = m_resolutionCombo->currentText();
    QString audioInput = m_audioDeviceCombo->currentData().toString();
    if (audioInput.isEmpty())
        audioInput = m_audioDeviceCombo->currentText();
    if (audioInput.isEmpty())
        audioInput = QStringLiteral("default");
    const auto orDefault = [](const QString &value, const QString &fallback) {
        return value.isEmpty() ? fallback : value;
    };
    QJsonObject settings{
        {QStringLiteral("engine"), m_engineCombo->currentData().toString()},
        {QStringLiteral("capture_type"), m_captureTypeCombo->currentData().toString()},
        {QStringLiteral("capture_input"), captureInput()},
        {QStringLiteral("input_format"), m_inputFormatCombo->currentData().toString()},
        {QStringLiteral("transport"), m_transportCombo->currentData().toString()},
        {QStringLiteral("codec"), m_codecCombo->currentData().toString()},
        {QStringLiteral("resolution"), resolution},
        {QStringLiteral("bitrate"), orDefault(m_bitrateEdit->text(), QStringLiteral("2M"))},
        {QStringLiteral("fps"), QJsonValue::fromVariant(fps)},
        {QStringLiteral("port"), m_portSpin->value()},
        {QStringLiteral("enable_audio"), m_audioGroup->isChecked()},
        {QStringLiteral("audio_source"), orDefault(m_audioSourceCombo->currentData().toString(), QStringLiteral("pulse"))},
        {QStringLiteral("audio_input"), audioInput},
        {QStringLiteral("audio_codec"), orDefault(m_audioCodecCombo->currentData().toString(), QStringLiteral("aac"))},
        {QStringLiteral("audio_bitrate"), orDefault(m_audioBitrateEdit->text(), QStringLiteral("128k"))},
    };
    // Формат камеры и обрезку монитора по результатам сканирования выбирает ядро.
    if (settings.value(QStringLiteral("capture_type")).toString() == QLatin1String("v4l2")) {
        for (const QJsonValue &value : m_scanResults) {
            if (str(value.toObject(), "device") == settings.value(QStringLiteral("capture_input")).toString()) {
                *deviceEntry = value.toObject();
                break;
            }
        }
    } else {
        const QString selected = m_captureInputCombo->currentData().toString();
        for (const QJsonValue &value : m_scanMonitorResults) {
            if (selected == QStringLiteral("mon_%1").arg(value.toObject().value(QStringLiteral("index")).toInt())) {
                *monitor = value.toObject();
                break;
            }
        }
    }
    return settings;
}

void RemoteRecordingDialog::beginSession(const QString &sessionMode)
{
    if (busy())
        return;
    saveSettings();
    QJsonObject entry;
    QJsonObject monitor;
    QJsonObject body{{QStringLiteral("mode"), sessionMode},
                     {QStringLiteral("settings"), captureSettings(&entry, &monitor)}};
    if (!entry.isEmpty())
        body.insert(QStringLiteral("device_entry"), entry);
    if (!monitor.isEmpty())
        body.insert(QStringLiteral("monitor"), monitor);
    if (sessionMode == QLatin1String("record")) {
        updateRecFilename();
        filenameEdited();
        body.insert(QStringLiteral("directory"), m_recPathEdit->text());
        body.insert(QStringLiteral("filename"), m_recFilenameEdit->text());
    } else if (m_passwordCheck->isChecked() && m_engineCombo->currentData().toString() == QLatin1String("gstreamer")) {
        body.insert(QStringLiteral("protect"), true);
    }
    m_recStartTime = QDateTime::currentMSecsSinceEpoch();
    sendAction(QStringLiteral("start"), body, [this, sessionMode](const ApiResult &result) {
        if (!result.ok) {
            QMessageBox::warning(this, QStringLiteral("Удалённая запись"), result.message);
            return;
        }
        if (sessionMode == QLatin1String("record")) {
            m_recFilepath = str(result.object(), "output");
            m_recFileLabel->setText(m_recFilepath);
        }
    });
}

void RemoteRecordingDialog::toggleSession(const QString &sessionMode)
{
    // Кнопка режима: запуск, а у работающей сессии этого режима - остановка.
    if (active() && mode() == sessionMode) {
        if (code() != QLatin1String("stopping"))
            sendAction(QStringLiteral("stop"));
        return;
    }
    beginSession(sessionMode);
}

void RemoteRecordingDialog::openInPlayer(const QString &player)
{
    if (m_sessionId.isEmpty() || code() != QLatin1String("running"))
        return;
    const QString url = str(m_state, "url");
    const bool rtsp = url.startsWith(QLatin1String("rtsp://"));
    QStringList args{url};
    const bool isFfplay = player == QLatin1String("ffplay");
    QLineEdit *pathEdit = isFfplay ? m_ffplayPathEdit : m_vlcPathEdit;
    if (isFfplay) {
        if (rtsp)
            args = {QStringLiteral("-rtsp_transport"), QStringLiteral("tcp"), url};
    } else if (rtsp) {
        args = {QStringLiteral("--rtsp-tcp"), url};
    }
    // Путь из поля, иначе поиск по PATH и обычным местам установки.
    const QString typed = pathEdit->text().trimmed();
    QString path = findInPath(typed.isEmpty() ? player : typed);
    if (path.isEmpty() && (typed.isEmpty() || QFileInfo(typed).isRelative()))
        path = findPlayer(player);
    if (path.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"),
                             QStringLiteral("%1 не найден. Установите плеер или укажите путь к нему в разделе "
                                            "«Пути к плеерам».")
                                 .arg(isFfplay ? QStringLiteral("ffplay") : QStringLiteral("VLC")));
        return;
    }
    if (path != typed) {
        pathEdit->setText(path);
        saveSettings();
    }
    auto *process = new QProcess(this);
    // Вывод плеера не копится в канале; хвост нужен, чтобы показать причину быстрого сбоя.
    process->setProcessChannelMode(QProcess::MergedChannels);
    connect(process, &QProcess::readyRead, process, [process] {
        QByteArray tail = process->property("outputTail").toByteArray() + process->readAll();
        process->setProperty("outputTail", tail.right(2048));
    });
    process->setProperty("startedAt", QDateTime::currentMSecsSinceEpoch());
    connect(process, &QProcess::finished, this, [this, process, player](int exitCode, QProcess::ExitStatus status) {
        const bool quick = QDateTime::currentMSecsSinceEpoch() - process->property("startedAt").toLongLong() < 15000;
        if (quick && status == QProcess::NormalExit && exitCode != 0 && isVisible() && !closing()) {
            const QString output = QString::fromLocal8Bit(process->property("outputTail").toByteArray() + process->readAll()).trimmed();
            QMessageBox::warning(this, QStringLiteral("Ошибка"),
                                 QStringLiteral("%1 завершился с кодом %2.%3")
                                     .arg(player)
                                     .arg(exitCode)
                                     .arg(output.isEmpty() ? QString() : QStringLiteral("\n\n") + output));
        }
        playerDone(process);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process, player](QProcess::ProcessError error) {
        if (!closing())
            playerError(player, error);
        if (error == QProcess::FailedToStart)
            playerDone(process);
    });
    m_players.append(process);
    sessionuser::runAsUser(*process);
    process->start(path, args);
}

void RemoteRecordingDialog::playerDone(QProcess *process)
{
    if (m_players.removeAll(process))
        process->deleteLater();
    if (closing() && m_state.value(QStringLiteral("drained")).toBool())
        finishClose();
}

void RemoteRecordingDialog::playerError(const QString &player, int error)
{
    if (!isVisible())
        return;
    QString text;
    switch (error) {
    case QProcess::FailedToStart:
        text = QStringLiteral("%1 не может быть запущен. Проверьте путь.").arg(player);
        break;
    case QProcess::Crashed:
        text = QStringLiteral("%1 завершился аварийно.").arg(player);
        break;
    case QProcess::Timedout:
        text = QStringLiteral("%1 не ответил вовремя.").arg(player);
        break;
    case QProcess::ReadError:
        text = QStringLiteral("Ошибка чтения из %1.").arg(player);
        break;
    case QProcess::WriteError:
        text = QStringLiteral("Ошибка записи в %1.").arg(player);
        break;
    default:
        text = QStringLiteral("Неизвестная ошибка %1").arg(player);
    }
    QMessageBox::warning(this, QStringLiteral("Ошибка"), text);
}

// --- Журналы, состояние и кнопки ----------------------------------------------------------

void RemoteRecordingDialog::appendLog(const QString &line, const QString &kind)
{
    m_logLines.append({line, kind});
    if (m_logLines.size() > 2000)
        m_logLines.erase(m_logLines.begin(), m_logLines.end() - 2000);
}

void RemoteRecordingDialog::appendRecLog(const QString &line)
{
    QString kind;
    if (line.startsWith(QLatin1String("[ERROR]")))
        kind = QStringLiteral("error");
    else if (line.startsWith(QLatin1String("[WARN]")))
        kind = QStringLiteral("warning");
    else if (line.startsWith(QLatin1String("[INFO]")))
        kind = QStringLiteral("info");
    m_recLogLines.append({line, kind});
    if (m_recLogLines.size() > 2000)
        m_recLogLines.erase(m_recLogLines.begin(), m_recLogLines.end() - 2000);
}

QStringList RemoteRecordingDialog::logLines(bool recording) const
{
    QStringList lines;
    for (const LogLine &line : recording ? m_recLogLines : m_logLines)
        lines.append(line.text);
    return lines;
}

void RemoteRecordingDialog::updateButtons()
{
    const bool isBusy = busy();
    const bool running = active() && mode() == QLatin1String("stream");
    const bool stopping = code() == QLatin1String("stopping");
    // Кнопка режима показывает состояние своей сессии: запуск, работу, остановку.
    const auto syncToggle = [&](QToolButton *button, bool record) {
        const bool own = active() && mode() == (record ? QLatin1String("record") : QLatin1String("stream"));
        QString text;
        if (!own) {
            text = record ? QStringLiteral("Начать запись") : QStringLiteral("Запустить трансляцию");
            setButtonIcon(button, record ? QStringLiteral("menu_camera_record") : QStringLiteral("ve_play"));
            button->setEnabled(!isBusy);
            button->setToolTip(QString());
        } else {
            text = record ? QStringLiteral("Остановить запись") : QStringLiteral("Остановить трансляцию");
            QString detail;
            if (stopping)
                text = QStringLiteral("Остановка…");
            else if (code() == QLatin1String("running"))
                detail = record ? m_recDuration
                         : m_state.value(QStringLiteral("viewers")).isDouble()
                             ? QStringLiteral("зрителей: %1").arg(m_state.value(QStringLiteral("viewers")).toInt())
                             : QString();
            else
                detail = str(m_state, "state").toLower() + QStringLiteral("…");
            if (!detail.isEmpty())
                text += QStringLiteral(" · ") + detail;
            setButtonIcon(button, record ? QStringLiteral("menu_camera_stop") : QStringLiteral("ve_stop"));
            button->setEnabled(!stopping);
            button->setToolTip(m_sessionStatus);
        }
        button->setText(text);
        button->setAccessibleName(text);
    };
    syncToggle(m_startButton, false);
    syncToggle(m_recStartButton, true);
    const bool playing = running && code() == QLatin1String("running");
    m_ffplayButton->setEnabled(playing);
    m_vlcButton->setEnabled(playing);
    m_recEditorButton->setEnabled(false);
    const bool downloadable = m_state.value(QStringLiteral("downloadable")).toBool();
    m_recDownloadButton->setEnabled(downloadable && !isBusy);
    m_downloadCancelButton->setVisible(m_downloading);
    m_retryButton->setVisible(code() == QLatin1String("lost"));
    m_retryButton->setEnabled(!m_state.value(QStringLiteral("operation")).toBool());
    for (QWidget *widget : captureWidgets())
        widget->setEnabled(!isBusy);
    m_gstInstallButton->setEnabled(!isBusy && !m_installing);
    m_scanButton->setEnabled(!isBusy && !m_scanning);

    // Запись трансляции на этот компьютер: начать можно, пока трансляция идёт, остановить - всегда.
    const bool localActive = m_local.value(QStringLiteral("active")).toBool();
    const bool localStopping = str(m_local, "status") == QLatin1String("stopping");
    const bool streamLive = running && (code() == QLatin1String("running") || code() == QLatin1String("restarting"));
    QString localText;
    if (localStopping) {
        localText = QStringLiteral("Остановка записи…");
        setButtonIcon(m_localRecButton, QStringLiteral("menu_camera_stop"));
        m_localRecButton->setEnabled(false);
    } else if (localActive) {
        localText = QStringLiteral("Остановить запись");
        const double elapsed = m_local.value(QStringLiteral("elapsed")).toDouble();
        if (str(m_local, "status") == QLatin1String("recording") && elapsed > 0) {
            const qint64 seconds = qint64(elapsed);
            localText += QStringLiteral(" · ") + (seconds >= 3600 ? QStringLiteral("%1:%2:%3")
                                                                        .arg(seconds / 3600)
                                                                        .arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
                                                                        .arg(seconds % 60, 2, 10, QLatin1Char('0'))
                                                                  : QStringLiteral("%1:%2")
                                                                        .arg(seconds / 60)
                                                                        .arg(seconds % 60, 2, 10, QLatin1Char('0')));
        }
        setButtonIcon(m_localRecButton, QStringLiteral("menu_camera_stop"));
        m_localRecButton->setEnabled(!m_localPending);
    } else {
        localText = QStringLiteral("Записать трансляцию");
        setButtonIcon(m_localRecButton, QStringLiteral("menu_camera_record"));
        m_localRecButton->setEnabled(streamLive && !closing() && !m_localPending);
    }
    m_localRecButton->setText(localText);
    m_localRecButton->setAccessibleName(localText);
    m_localRecButton->setToolTip(localActive || streamLive
                                     ? QStringLiteral("Поток FFmpeg (TCP, HTTP) принимает одного зрителя: пока идёт "
                                                      "запись, плеер к нему не подключится. RTSP GStreamer - без ограничения.")
                                     : QStringLiteral("Сначала запустите трансляцию"));
    m_localDirEdit->setEnabled(!localActive);
}

// --- Запись трансляции на этот компьютер ---------------------------------------------------

void RemoteRecordingDialog::loadLocalRecording()
{
    m_connection->get(QStringLiteral("/recording/local"), this, [this](const ApiResult &result) {
        if (result.ok)
            handleEvent(QStringLiteral("recording.local"), result.object());
    });
}

void RemoteRecordingDialog::setLocalRecording(const QJsonObject &item)
{
    // Запись кончилась (элемент пропал): строка показывает последний записанный файл.
    const QJsonArray files = (item.isEmpty() ? m_local : item).value(QStringLiteral("files")).toArray();
    if (!files.isEmpty())
        m_localLastFile = files.last().toString();
    m_local = item;
    if (!item.isEmpty())
        m_localError.clear();
    updateLocalStatus();
    updateButtons();
    emit changed();
}

void RemoteRecordingDialog::updateLocalStatus()
{
    const QString status = str(m_local, "status");
    const QString file = QFileInfo(str(m_local, "path")).fileName();
    const QString error = str(m_local, "error");
    QString text;
    if (!m_localError.isEmpty())
        text = m_localError;
    else if (status == QLatin1String("starting"))
        text = QStringLiteral("Подключение к трансляции…");
    else if (status == QLatin1String("recording"))
        text = QStringLiteral("Идёт запись: %1, %2 МиБ")
                   .arg(file, QString::number(m_local.value(QStringLiteral("size")).toDouble() / 1048576.0, 'f', 1));
    else if (status == QLatin1String("reconnecting"))
        text = QStringLiteral("Переподключение к трансляции…") + (error.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(error));
    else if (status == QLatin1String("stopping"))
        text = QStringLiteral("Остановка записи…");
    else if (status == QLatin1String("error"))
        text = QStringLiteral("Запись остановлена: %1").arg(error);
    else if (!m_localLastFile.isEmpty())
        text = QStringLiteral("Записано: %1").arg(QDir::toNativeSeparators(m_localLastFile));
    m_localStatus->setText(text);
    m_localStatus->setVisible(!text.isEmpty());
}

void RemoteRecordingDialog::toggleLocalRecording()
{
    if (m_localPending)
        return;
    const auto finished = [this](const ApiResult &result) {
        m_localPending = false;
        m_localError = result.ok ? QString() : result.message;
        updateLocalStatus();
        updateButtons();
    };
    if (m_local.value(QStringLiteral("active")).toBool()) {
        m_localPending = true;
        m_connection->request("DELETE", QStringLiteral("/hosts/%1/recording/local").arg(m_iid), QJsonValue(), {}, this,
                              finished);
    } else {
        const QString dir = m_localDirEdit->text().trimmed();
        if (dir.isEmpty() || QFileInfo(dir).isRelative()) {
            m_localError = QStringLiteral("Укажите полный путь к папке записи");
            updateLocalStatus();
            return;
        }
        m_localPending = true;
        sendAction(QStringLiteral("local_start"), QJsonObject{{QStringLiteral("directory"), QDir::toNativeSeparators(dir)}},
                   finished);
    }
    updateButtons();
}

void RemoteRecordingDialog::sessionChanged()
{
    m_closing = m_state.value(QStringLiteral("closing")).toBool();
    const QString label = sessionStatus();
    if (label != m_sessionStatus) {
        m_sessionStatus = label;
        m_statusLabel->setText(label);
    }
    if (mode() == QLatin1String("stream"))
        m_urlEdit->setText(code() == QLatin1String("running") || code() == QLatin1String("restarting")
                               ? str(m_state, "url")
                               : QString());
    // Отметка записи на хосте в списке: свежие сведения сразу после запуска и
    // завершения; промежуточные состояния (запуск, остановка, перезапуск) её не меняют.
    const bool marked = active() && code() == QLatin1String("running");
    if (marked != m_hostMarked && (marked || !active())) {
        m_hostMarked = marked;
        m_connection->request("POST", QStringLiteral("/hosts/%1/info/request").arg(m_iid),
                              QJsonObject{{QStringLiteral("force"), true}}, {}, m_connection, [](const ApiResult &) {});
    }
    m_closeButton->setText(closing() ? QStringLiteral("Завершение…")
                           : m_state.value(QStringLiteral("stop_unconfirmed")).toBool()
                               ? QStringLiteral("Закрыть без остановки…")
                               : QStringLiteral("Закрыть"));
    updateButtons();
    emit changed();
}

QString RemoteRecordingDialog::sessionStatus() const
{
    if (m_state.value(QStringLiteral("discovering")).toBool())
        return QStringLiteral("Поиск запущенных сессий на хосте…");
    if (mode().isEmpty() && !active())
        return QStringLiteral("Не запущено");
    QString label = (mode() == QLatin1String("record") ? QStringLiteral("Запись: ") : QStringLiteral("Трансляция: "))
                    + str(m_state, "state");
    if (mode() == QLatin1String("stream") && active()) {
        const QJsonValue viewers = m_state.value(QStringLiteral("viewers"));
        if (viewers.isDouble() && code() == QLatin1String("running"))
            label += QStringLiteral(", зрителей: %1").arg(viewers.toInt());
        const int restarts = m_state.value(QStringLiteral("restarts")).toInt();
        if (restarts > 0)
            label += QStringLiteral(", перезапусков: %1").arg(restarts);
    }
    return label;
}

void RemoteRecordingDialog::sessionSnapshot(qint64 size)
{
    m_recSizeLabel->setText(QStringLiteral("%1 МиБ").arg(QString::number(size / 1048576.0, 'f', 1)));
    const qint64 seconds = (QDateTime::currentMSecsSinceEpoch() - m_recStartTime) / 1000;
    m_recDuration = QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
    m_recDurationLabel->setText(m_recDuration);
    if (active() && mode() == QLatin1String("record"))
        updateButtons();
}

// --- Закрытие -----------------------------------------------------------------------------

void RemoteRecordingDialog::closeEvent(QCloseEvent *event)
{
    if (m_closeReady) {
        event->accept();
        return;
    }
    if (qApp->property("dnoQuitting").toBool() || m_sessionId.isEmpty()) {
        // Выход из программы (или сеанса ядра нет): окно закрывается сразу, сеанс ядра
        // отсоединяется, процесс на хосте продолжает работу.
        saveSettings();
        killPlayers();
        forgetSession();
        m_closeReady = true;
        event->accept();
        return;
    }
    event->ignore();
    if (closing())
        return;
    QString action = QStringLiteral("shutdown");
    if (active() && !m_state.value(QStringLiteral("stop_unconfirmed")).toBool()) {
        // Сессия может работать на хосте без окна: остановить или оставить.
        const QString answer = m_closeAsker ? m_closeAsker() : askCloseAction();
        if (answer == QLatin1String("cancel"))
            return;
        saveSettings();
        killPlayers();
        if (answer == QLatin1String("detach"))
            action = QStringLiteral("detach");
    } else if (m_state.value(QStringLiteral("stop_unconfirmed")).toBool()) {
        // Повторная остановка не подтвердилась: окно не должно стать ловушкой.
        const QMessageBox::StandardButton answer = QMessageBox::question(
            this, QStringLiteral("Остановка не подтверждена"),
            QStringLiteral("Не удалось подтвердить остановку процесса на удалённом хосте.\n\n"
                           "«Повторить» - ещё раз попытаться остановить.\n"
                           "«Закрыть» - закрыть окно; процесс на хосте может продолжить работу."),
            QMessageBox::Retry | QMessageBox::Close | QMessageBox::Cancel, QMessageBox::Retry);
        if (answer == QMessageBox::Cancel)
            return;
        if (answer == QMessageBox::Close) {
            saveSettings();
            killPlayers();
            action = QStringLiteral("abandon");
        }
    } else {
        saveSettings();
        killPlayers();
    }
    m_shutdownSent = true;
    sendAction(action, {}, [this](const ApiResult &result) {
        m_shutdownSent = false;
        if (!result.ok) {
            // Ядро не ответило: окно закрывается, сеанс ядро закроет вместе с клиентом.
            m_state.insert(QStringLiteral("drained"), true);
            finishClose();
            return;
        }
        sessionChanged();
    });
    sessionChanged();
}

QString RemoteRecordingDialog::askCloseAction()
{
    const QString what = mode() == QLatin1String("record") ? QStringLiteral("Запись") : QStringLiteral("Трансляция");
    QMessageBox box(QMessageBox::Question, QStringLiteral("Закрытие окна"),
                    QStringLiteral("%1 работает на хосте %2.").arg(what, m_name.isEmpty() ? m_host : m_name),
                    QMessageBox::NoButton, this);
    QString informative = QStringLiteral("Её можно оставить работать без этого окна. Чтобы снова управлять ею, "
                                         "откройте удалённую запись для этого хоста: окно подключится само.");
    if (m_local.value(QStringLiteral("active")).toBool())
        informative += QStringLiteral("\n\nТрансляция записывается на этот компьютер: «Остановить» остановит и запись.");
    box.setInformativeText(informative);
    QPushButton *leave = box.addButton(QStringLiteral("Оставить работать"), QMessageBox::AcceptRole);
    QPushButton *stop = box.addButton(QStringLiteral("Остановить"), QMessageBox::DestructiveRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(leave);
    box.exec();
    if (box.clickedButton() == leave)
        return QStringLiteral("detach");
    if (box.clickedButton() == stop)
        return QStringLiteral("stop");
    return QStringLiteral("cancel");
}

void RemoteRecordingDialog::sessionAttached(const QJsonObject &data)
{
    const QString sessionMode = str(data, "mode");
    const double created = data.value(QStringLiteral("created")).toDouble();
    m_recStartTime = created > 0 ? qint64(created * 1000) : QDateTime::currentMSecsSinceEpoch();
    const QString started = created > 0
                                ? QDateTime::fromMSecsSinceEpoch(m_recStartTime).toString(QStringLiteral("dd.MM.yyyy HH:mm:ss"))
                                : QStringLiteral("неизвестно");
    const QString what = sessionMode == QLatin1String("record") ? QStringLiteral("запись") : QStringLiteral("трансляция");
    const QString remote = str(data, "remote_state");
    const QString line = remote == QLatin1String("completed") || remote == QLatin1String("error")
                             ? QStringLiteral("[INFO] Найдена завершённая %1 (запуск %2)").arg(what, started)
                             : QStringLiteral("[INFO] Подключено к работающей сессии: %1, запуск %2").arg(what, started);
    if (sessionMode == QLatin1String("record")) {
        m_recFilepath = str(data, "output");
        m_recFileLabel->setText(m_recFilepath);
        m_modeTabs->setCurrentIndex(1);
        appendRecLog(line);
    } else {
        m_modeTabs->setCurrentIndex(0);
        appendLog(line);
    }
}

void RemoteRecordingDialog::finishClose()
{
    if (!m_players.isEmpty() || m_closeReady)
        return;
    m_closeReady = true;
    QTimer::singleShot(0, this, [this] { done(m_completionCode); });
}

void RemoteRecordingDialog::killPlayers()
{
    for (QProcess *process : std::as_const(m_players)) {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    }
}

void RemoteRecordingDialog::reject()
{
    done(QDialog::Rejected);
}

void RemoteRecordingDialog::done(int result)
{
    if (m_closeReady) {
        forgetSession();
        QDialog::done(result);
        return;
    }
    m_completionCode = result;
    close();
}

// --- Файл записи и загрузка ---------------------------------------------------------------

void RemoteRecordingDialog::updateRecFilename()
{
    const QString previous = m_generatedFilename;
    if (!m_recFilenameEdit->text().isEmpty() && m_recFilenameEdit->text() != previous)
        return;
    QString host = m_host;
    host.replace(QLatin1Char(':'), QLatin1Char('_')).replace(QLatin1Char('/'), QLatin1Char('_'));
    QString format = m_recFormatCombo->currentData().toString();
    if (format.isEmpty())
        format = QStringLiteral("mkv");
    m_generatedFilename = QStringLiteral("%1_%2.%3")
                              .arg(host, QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")), format);
    m_recFilenameEdit->setText(m_generatedFilename);
}

void RemoteRecordingDialog::filenameEdited()
{
    const QString text = m_recFilenameEdit->text();
    if (text.trimmed().isEmpty()) {
        updateRecFilename();
    } else if (!hasExtension(text)) {
        QString format = m_recFormatCombo->currentData().toString();
        m_recFilenameEdit->setText(text + QLatin1Char('.') + (format.isEmpty() ? QStringLiteral("mkv") : format));
    }
}

QString RemoteRecordingDialog::recFilepath() const
{
    QString directory = m_recPathEdit->text().trimmed();
    while (directory.endsWith(QLatin1Char('/')))
        directory.chop(1);
    if (directory.isEmpty())
        directory = QStringLiteral("/tmp");
    return directory + QLatin1Char('/') + m_recFilenameEdit->text().trimmed();
}

void RemoteRecordingDialog::downloadRecording(bool)
{
    if (!m_state.value(QStringLiteral("downloadable")).toBool() || m_downloading || closing())
        return;
    const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Скачать завершённую запись"),
                                                      QFileInfo(m_recFilepath).fileName(),
                                                      QStringLiteral("Медиа (*.mkv *.mp4 *.ts *.avi)"));
    if (path.isEmpty())
        return;
    if (QFileInfo::exists(path)) {
        QMessageBox::warning(this, QStringLiteral("Загрузка записи"),
                             QStringLiteral("Файл уже существует. Выберите другое имя."));
        return;
    }
    downloadTo(path);
}

void RemoteRecordingDialog::downloadTo(const QString &path)
{
    if (!m_state.value(QStringLiteral("downloadable")).toBool() || m_downloading || closing())
        return;
    m_downloading = true;
    sendAction(QStringLiteral("download"), QJsonObject{{QStringLiteral("target"), QDir::toNativeSeparators(path)}},
               [this](const ApiResult &result) {
                   if (!result.ok)
                       downloadFinished(QString(), result.message);
               });
    updateButtons();
}

void RemoteRecordingDialog::downloadFinished(const QString &output, const QString &error)
{
    m_downloading = false;
    updateButtons();
    m_downloadStatus->setText(error.isEmpty() ? QStringLiteral("Сохранено: ") + output : error);
}

void RemoteRecordingDialog::showLogDialog(bool recording)
{
    QDialog dialog(this);
    dialog.setWindowTitle(recording ? QStringLiteral("Лог записи") : QStringLiteral("Лог трансляции"));
    dialog.resize(700, 400);
    auto *layout = new QVBoxLayout(&dialog);
    auto *text = new QTextEdit(&dialog);
    text->setReadOnly(true);
    text->setLineWrapMode(QTextEdit::NoWrap);
    text->document()->setMaximumBlockCount(2000);
    layout->addWidget(text);

    const auto render = [this, text, recording] {
        QStringList rendered;
        for (const LogLine &line : recording ? m_recLogLines : m_logLines) {
            const QString color = line.kind == QLatin1String("error")     ? QStringLiteral("#d32f2f")
                                  : line.kind == QLatin1String("warning") ? QStringLiteral("#f57c00")
                                  : line.kind == QLatin1String("info")    ? QStringLiteral("#388e3c")
                                                                          : QString();
            const QString safe = line.text.toHtmlEscaped();
            rendered.append(color.isEmpty() ? safe : QStringLiteral("<span style=\"color:%1\">%2</span>").arg(color, safe));
        }
        text->setHtml(QStringLiteral("<pre>") + rendered.join(QStringLiteral("<br>")) + QStringLiteral("</pre>"));
        text->verticalScrollBar()->setValue(text->verticalScrollBar()->maximum());
    };

    auto *buttons = new QHBoxLayout();
    auto *refresh = toolButton(QStringLiteral("menu_refresh"), QStringLiteral("Обновить с сервера"));
    connect(refresh, &QToolButton::clicked, this, [this] { sendAction(QStringLiteral("poll")); });
    auto *close = toolButton(QStringLiteral("menu_exit"), QStringLiteral("Закрыть"));
    connect(close, &QToolButton::clicked, &dialog, &QDialog::accept);
    buttons->addStretch();
    buttons->addWidget(refresh);
    buttons->addWidget(close);
    layout->addLayout(buttons);
    render();
    const QMetaObject::Connection connection = connect(this, &RemoteRecordingDialog::changed, &dialog, render);
    sendAction(QStringLiteral("poll"));
    dialog.exec();
    disconnect(connection);
}

} // namespace dno
