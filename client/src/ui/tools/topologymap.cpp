#include "ui/tools/topologymap.h"
#include "ui/common/clientsettings.h"
#include "core/coreconnection.h"
#include "ui/settings/configwidgets.h"
#include "ui/common/icons.h"
#include "ui/tools/topologyscene.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHostAddress>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSet>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace dno {

namespace {

const QString SharedUnknownId = QStringLiteral("unknown:shared");
const QString UnknownType = QStringLiteral("Неизвестно");
const QString ReadyText = QStringLiteral("Готов. Введите подсети и нажмите «Сканировать».");

const QHash<QString, QString> &phaseNames()
{
    static const QHash<QString, QString> names = {
        {QStringLiteral("idle"), QStringLiteral("Ожидание")},
        {QStringLiteral("ping"), QStringLiteral("Поиск хостов (1/2)")},
        {QStringLiteral("trace"), QStringLiteral("Трассировка маршрутов (2/2)")},
        {QStringLiteral("dns"), QStringLiteral("Уточнение имен")},
        {QStringLiteral("identify"), QStringLiteral("Определение типов устройств")},
    };
    return names;
}

QString formatElapsed(double seconds)
{
    // Длительность мм:сс или чч:мм:сс.
    const qint64 total = std::max<qint64>(0, qint64(seconds));
    const qint64 hours = total / 3600;
    const qint64 minutes = total / 60 % 60;
    const qint64 secs = total % 60;
    if (hours)
        return QStringLiteral("%1:%2:%3").arg(hours, 2, 10, QLatin1Char('0')).arg(minutes, 2, 10, QLatin1Char('0'))
            .arg(secs, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(minutes, 2, 10, QLatin1Char('0')).arg(secs, 2, 10, QLatin1Char('0'));
}

QString hopDisplay(const QString &id)
{
    // Строка хопа для сведений: IP либо «* (без ответа, хоп N)».
    if (id == SharedUnknownId)
        return QStringLiteral("* (без ответа)");
    if (id.startsWith(QLatin1String("unknown:")))
        return QStringLiteral("* (без ответа, хоп %1)").arg(id.section(QLatin1Char(':'), -1));
    return id;
}

struct Cidr {
    quint32 address = 0;  // адрес сети (биты хоста сброшены)
    int prefix = 32;
    quint32 mask() const { return prefix == 0 ? 0 : quint32(0xFFFFFFFFu << (32 - prefix)); }
    quint32 broadcast() const { return address | ~mask(); }
    QString toString() const { return QStringLiteral("%1/%2").arg(QHostAddress(address).toString()).arg(prefix); }
    bool contains(const Cidr &other) const { return prefix <= other.prefix && (other.address & mask()) == address; }
};

std::optional<quint32> parseIpv4(const QString &text)
{
    const QStringList parts = text.split(QLatin1Char('.'));
    if (parts.size() != 4)
        return std::nullopt;
    quint32 value = 0;
    for (const QString &part : parts) {
        bool ok = false;
        const int octet = part.toInt(&ok);
        if (!ok || part.isEmpty() || part.size() > 3 || octet < 0 || octet > 255
            || !std::all_of(part.begin(), part.end(), [](QChar c) { return c.isDigit(); }))
            return std::nullopt;
        value = (value << 8) | quint32(octet);
    }
    return value;
}

std::optional<Cidr> parseCidr(const QString &input)
{
    // IPv4-сеть без строгой проверки битов хоста: адрес, адрес/длина или адрес/маска.
    const QString text = input.trimmed();
    if (text.isEmpty())
        return std::nullopt;
    const QString addressText = text.section(QLatin1Char('/'), 0, 0);
    const std::optional<quint32> address = parseIpv4(addressText);
    if (!address)
        return std::nullopt;
    int prefix = 32;
    if (text.contains(QLatin1Char('/'))) {
        const QString suffix = text.section(QLatin1Char('/'), 1);
        bool ok = false;
        prefix = suffix.toInt(&ok);
        if (!ok || suffix.isEmpty() || !std::all_of(suffix.begin(), suffix.end(), [](QChar c) { return c.isDigit(); })) {
            const std::optional<quint32> mask = parseIpv4(suffix);
            if (!mask)
                return std::nullopt;
            prefix = 0;
            while (prefix < 32 && (*mask & (0x80000000u >> prefix)))
                ++prefix;
            const quint32 expected = prefix == 0 ? 0 : quint32(0xFFFFFFFFu << (32 - prefix));
            if (*mask != expected)
                return std::nullopt;
        } else if (prefix < 0 || prefix > 32) {
            return std::nullopt;
        }
    }
    Cidr cidr;
    cidr.prefix = prefix;
    cidr.address = *address & cidr.mask();
    return cidr;
}

QString jsonString(const QJsonObject &object, const QString &key)
{
    const QJsonValue value = object.value(key);
    return value.isString() ? value.toString() : QString();
}

} // namespace

QPair<QString, bool> updateSubnetsText(const QString &text, const QString &network)
{
    // Строка, равная новой подсети или содержащая её, - без изменений. Строки внутри новой
    // подсети удаляются, новая встаёт на место первой удалённой; комментарии и порядок остальных
    // сохраняются.
    const std::optional<Cidr> fresh = parseCidr(network);
    if (!fresh)
        return {text, false};
    // Строки как у splitlines: завершающий перевод строки не даёт пустой строки.
    QStringList lines = text.split(QLatin1Char('\n'));
    for (QString &line : lines) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
    }
    if (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();
    QStringList out;
    std::optional<int> insertAt;
    for (const QString &line : std::as_const(lines)) {
        const QString stripped = line.trimmed();
        if (!stripped.isEmpty() && !stripped.startsWith(QLatin1Char('#'))) {
            if (const std::optional<Cidr> old = parseCidr(stripped)) {
                if (old->contains(*fresh))
                    return {text, false};
                if (fresh->contains(*old)) {
                    if (!insertAt)
                        insertAt = int(out.size());
                    continue;
                }
            }
        }
        out.append(line);
    }
    out.insert(insertAt.value_or(int(out.size())), fresh->toString());
    return {out.join(QLatin1Char('\n')) + QLatin1Char('\n'), true};
}

QStringList parseNetworks(const QString &text)
{
    QStringList result;
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        if (const std::optional<Cidr> cidr = parseCidr(line)) {
            const QString value = cidr->toString();
            if (!result.contains(value))
                result.append(value);
        }
    }
    return result;
}

// --- Окно ----------------------------------------------------------------------------------

TopologyMapDialog::TopologyMapDialog(CoreConnection *connection, QWidget *parent)
    : QDialog(parent), m_connection(connection)
{
    setSizeGripEnabled(true);
    setWindowTitle(QStringLiteral("Карта сети"));
    // Полноценное окно: свернуть, развернуть, закрыть.
    setWindowFlags(Qt::Window | Qt::WindowMinimizeButtonHint | Qt::WindowMaximizeButtonHint | Qt::WindowCloseButtonHint);
    resize(1200, 800);
    setMinimumSize(900, 600);
    setModal(false);
    m_clock = new QTimer(this);
    m_clock->setInterval(500);
    connect(m_clock, &QTimer::timeout, this, &TopologyMapDialog::tickClock);
    buildUi();
    renderStatus(ReadyText);
    m_connection->get(QStringLiteral("/topology/settings"), this, [this](const ApiResult &result) {
        if (result.ok) {
            // Параметры скана и вид окна - у пользователя; ядро хранит размеры пулов скана и подписи узлов.
            QJsonObject settings = result.object();
            const QJsonObject local = topologySettings();
            for (auto it = local.begin(); it != local.end(); ++it)
                settings.insert(it.key(), it.value());
            loadSettings(settings);
        }
        m_loaded = true;
        emit loaded();
    });
}

void TopologyMapDialog::buildUi()
{
    auto *layout = new QVBoxLayout(this);
    // Шапка: кнопки всегда видны, настройки - в боковой панели.
    auto *header = new QHBoxLayout;
    m_scanButton = new QPushButton(QStringLiteral("Сканировать"));
    m_scanButton->setToolTip(QStringLiteral("Запустить поиск хостов и построение маршрутов."));
    connect(m_scanButton, &QPushButton::clicked, this, &TopologyMapDialog::startScan);
    header->addWidget(m_scanButton);
    m_stopButton = new QPushButton(QStringLiteral("Остановить"));
    m_stopButton->setToolTip(QStringLiteral("Прервать сканирование."));
    m_stopButton->setEnabled(false);
    connect(m_stopButton, &QPushButton::clicked, this, &TopologyMapDialog::stopScan);
    header->addWidget(m_stopButton);
    header->addStretch(1);
    layout->addLayout(header);

    m_paramsBody = new QWidget;
    m_paramsBody->setMinimumWidth(270);
    auto *paramsBodyLayout = new QVBoxLayout(m_paramsBody);
    paramsBodyLayout->setContentsMargins(0, 0, 0, 0);
    auto *paramsScroll = new QScrollArea;
    paramsScroll->setWidgetResizable(true);
    paramsScroll->setFrameShape(QFrame::NoFrame);
    m_mainSplitter = new QSplitter(Qt::Horizontal);
    layout->addWidget(m_mainSplitter, 1);
    auto *paramsPanel = new QWidget;
    auto *panelLayout = new QVBoxLayout(paramsPanel);
    panelLayout->setContentsMargins(0, 0, 0, 0);

    auto *subnetsBox = new QGroupBox(QStringLiteral("Подсети для сканирования"));
    auto *subnetsLayout = new QVBoxLayout(subnetsBox);
    m_subnets = new QPlainTextEdit;
    m_subnets->setPlaceholderText(QStringLiteral("192.168.1.0/24\n192.168.2.0/24\n10.0.0.0/24"));
    m_subnets->setToolTip(QStringLiteral("По одной подсети в формате CIDR на строку. Пустые строки и строки с # пропускаются."));
    subnetsLayout->addWidget(m_subnets, 1);
    panelLayout->addWidget(subnetsBox);

    auto narrow = [](QWidget *widget) {
        // Поле правой колонки формы: тянется до края, все поля одной ширины.
        widget->setMinimumWidth(120);
        widget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        return widget;
    };
    auto *form = new QFormLayout;
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    m_threads = new ThreadCountSlider(32);
    m_threads->setToolTip(QStringLiteral("Параллельных проверок ping на этапе поиска."));
    form->addRow(QStringLiteral("Потоки пинга:"), m_threads);
    m_discoveryMode = new QComboBox;
    m_discoveryMode->addItem(QStringLiteral("ICMP"), QStringLiteral("icmp"));
    m_discoveryMode->addItem(QStringLiteral("ICMP или TCP"), QStringLiteral("icmp_tcp"));
    form->addRow(QStringLiteral("Обнаружение:"), narrow(m_discoveryMode));
    m_tcpPorts = new QLineEdit(QStringLiteral("22, 80, 443"));
    m_tcpPorts->setToolTip(QStringLiteral("От 1 до 8 портов; TCP проверяется после отсутствия ICMP-ответа."));
    form->addRow(QStringLiteral("Порты TCP:"), narrow(m_tcpPorts));
    m_traceThreads = new ThreadCountSlider(8);
    m_traceThreads->setToolTip(
        QStringLiteral("Параллельных трассировок на этапе маршрутов. Большие значения нагружают сеть - 8 достаточно."));
    form->addRow(QStringLiteral("Потоки трассировки:"), m_traceThreads);
    m_maxHops = new QSpinBox;
    m_maxHops->setRange(1, 40);
    m_maxHops->setValue(20);
    m_maxHops->setToolTip(QStringLiteral("Сколько хопов искать до каждого хоста."));
    form->addRow(QStringLiteral("Макс. хопов:"), narrow(m_maxHops));
    m_traceTimeout = new QSpinBox;
    m_traceTimeout->setRange(200, 10000);
    m_traceTimeout->setSingleStep(100);
    m_traceTimeout->setValue(5000);
    m_traceTimeout->setSuffix(QStringLiteral(" мс"));
    m_traceTimeout->setToolTip(QStringLiteral(
        "Сколько ждать ответа каждого хопа. Медленные каналы и VPN - ставить 2000 и выше, иначе будут узлы «Без ответа»."));
    form->addRow(QStringLiteral("Таймаут хопа:"), narrow(m_traceTimeout));
    m_traceRetries = new QSpinBox;
    m_traceRetries->setRange(0, 3);
    m_traceRetries->setValue(1);
    m_traceRetries->setToolTip(QStringLiteral(
        "Сколько раз повторно опрашивать хосты с молчащими хопами. 0 - без повторов (быстрее, но больше узлов «Без ответа»)."));
    form->addRow(QStringLiteral("Ретраи:"), narrow(m_traceRetries));
    m_scanFound = new QCheckBox(QStringLiteral("Сканировать найденные подсети"));
    m_scanFound->setToolTip(QStringLiteral(
        "/24 каждого приватного хопа из трассировок добавляется в скан (пинг + маршруты, до 2 уровней и 16 подсетей). "
        "Публичные, loopback и link-local пропускаются. Скан дольше, карта полнее."));
    connect(m_scanFound, &QCheckBox::toggled, this, [this] { persistSettings(); });
    form->addRow(m_scanFound);
    m_exactRoutes = new QCheckBox(QStringLiteral("Точные маршруты (каждый хост)"));
    m_exactRoutes->setToolTip(QStringLiteral(
        "Трассировать каждый живой хост персонально вместо выборки до трех представителей подсети. Нужно при "
        "расходящихся путях внутри подсети, но скан заметно дольше."));
    connect(m_exactRoutes, &QCheckBox::toggled, this, [this] { persistSettings(); });
    form->addRow(m_exactRoutes);
    m_mergeUnknown = new QCheckBox(QStringLiteral("Объединить неизвестные"));
    m_mergeUnknown->setToolTip(QStringLiteral(
        "Показать одним узлом молчащие хопы на одном месте пути: после одного и того же ответившего узла "
        "и с тем же номером хопа. Измерения, узлы и связи маршрутов остаются независимыми."));
    connect(m_mergeUnknown, &QCheckBox::toggled, this, &TopologyMapDialog::layoutOptionChanged);
    form->addRow(m_mergeUnknown);
    m_layoutCombo = new QComboBox;
    m_layoutCombo->addItem(QStringLiteral("Круги"), QStringLiteral("circles"));
    m_layoutCombo->addItem(QStringLiteral("Кольца"), QStringLiteral("rings"));
    m_layoutCombo->setToolTip(QStringLiteral(
        "Как раскладывать хосты вокруг сети. Круги - один круг, кольца - несколько концентрических колец."));
    connect(m_layoutCombo, &QComboBox::currentIndexChanged, this, &TopologyMapDialog::layoutOptionChanged);
    form->addRow(QStringLiteral("Раскладка:"), narrow(m_layoutCombo));
    m_edgeStyleCombo = new QComboBox;
    m_edgeStyleCombo->addItem(QStringLiteral("Линия"), QStringLiteral("plain"));
    m_edgeStyleCombo->addItem(QStringLiteral("Муравьи"), QStringLiteral("ants"));
    m_edgeStyleCombo->setToolTip(QStringLiteral(
        "Стиль связей на графе. Линия - обычная линия со стрелкой направления. Муравьи - бегущие стрелки в сторону цели."));
    connect(m_edgeStyleCombo, &QComboBox::currentIndexChanged, this, [this] {
        persistSettings();
        m_view->networkScene()->setEdgeStyle(m_edgeStyleCombo->currentData().toString());
    });
    form->addRow(QStringLiteral("Линии:"), narrow(m_edgeStyleCombo));
    m_nodeStyleCombo = new QComboBox;
    m_nodeStyleCombo->addItem(QStringLiteral("Карточки"), QStringLiteral("scheme"));
    m_nodeStyleCombo->addItem(QStringLiteral("Иконки"), QStringLiteral("icons"));
    m_nodeStyleCombo->addItem(QStringLiteral("Неон"), QStringLiteral("neon"));
    m_nodeStyleCombo->addItem(QStringLiteral("Плоская схема"), QStringLiteral("flat"));
    m_nodeStyleCombo->setToolTip(QStringLiteral(
        "Вид карты. Карточки - карточки со значком типа, прямые линии. Иконки - крупный значок с подписью снизу, "
        "плавные линии. Неон - светящиеся капсулы, линии цветами узлов. Плоская схема - плоские блоки, "
        "прямоугольные соединители."));
    connect(m_nodeStyleCombo, &QComboBox::currentIndexChanged, this, [this] {
        persistSettings();
        m_view->networkScene()->setNodeStyle(nodeStyle());
        updateLegend();
    });
    form->addRow(QStringLiteral("Отображение:"), narrow(m_nodeStyleCombo));
    auto *spreadRow = new QHBoxLayout;
    spreadRow->setContentsMargins(0, 0, 0, 0);
    m_spreadSlider = new QSlider(Qt::Horizontal);
    m_spreadSlider->setRange(40, 150);
    m_spreadSlider->setValue(100);
    m_spreadSlider->setTickInterval(10);
    m_spreadSlider->setToolTip(QStringLiteral(
        "Множитель расстояний между узлами. 100% - без наложений, меньше - компактнее, больше - свободнее."));
    connect(m_spreadSlider, &QSlider::valueChanged, this, &TopologyMapDialog::updateSpreadLabel);
    connect(m_spreadSlider, &QSlider::sliderReleased, this, &TopologyMapDialog::layoutOptionChanged);
    spreadRow->addWidget(m_spreadSlider, 1);
    m_spreadLabel = new QLabel(QStringLiteral("100%"));
    m_spreadLabel->setMinimumWidth(42);
    spreadRow->addWidget(m_spreadLabel);
    auto *spreadBox = new QWidget;
    spreadBox->setLayout(spreadRow);
    form->addRow(QStringLiteral("Разброс:"), spreadBox);
    auto *paramsBox = new QGroupBox(QStringLiteral("Параметры"));
    auto *paramsBoxLayout = new QVBoxLayout(paramsBox);
    paramsBoxLayout->addLayout(form);
    panelLayout->addWidget(paramsBox);
    panelLayout->addStretch(1);
    paramsScroll->setWidget(paramsPanel);
    paramsBodyLayout->addWidget(paramsScroll);

    // Граф и правая колонка [сведения об узле | управление картой].
    auto *graphPanel = new QWidget;
    auto *graphLayout = new QVBoxLayout(graphPanel);
    graphLayout->setContentsMargins(0, 0, 0, 0);
    m_view = new NetworkView;
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view, &QWidget::customContextMenuRequested, this, &TopologyMapDialog::showGraphMenu);
    graphLayout->addWidget(m_view, 1);

    auto *infoBox = new QGroupBox(QStringLiteral("Сведения об узле"));
    auto *infoLayout = new QVBoxLayout(infoBox);
    m_info = new QPlainTextEdit;
    m_info->setReadOnly(true);
    m_info->setPlaceholderText(QStringLiteral("Кликните по узлу на графе."));
    infoLayout->addWidget(m_info, 1);
    m_retraceButton = new QPushButton(QStringLiteral("Проверить маршрут"));
    m_retraceButton->setToolTip(QStringLiteral(
        "Перетрассировать выбранный хост персонально. Реальный путь заменит общий маршрут подсети (помогает при разных путях)."));
    m_retraceButton->setEnabled(false);
    connect(m_retraceButton, &QPushButton::clicked, this, &TopologyMapDialog::retraceSelectedHost);
    infoLayout->addWidget(m_retraceButton);

    auto *toolsBox = new QWidget;
    auto *toolsLayout = new QVBoxLayout(toolsBox);
    auto *searchRow = new QHBoxLayout;
    searchRow->addWidget(new QLabel(QStringLiteral("Поиск:")));
    m_search = new QLineEdit;
    m_search->setPlaceholderText(QStringLiteral("IP или имя хоста…"));
    m_search->setClearButtonEnabled(true);
    m_search->setToolTip(QStringLiteral("Найти узел на графе по IP или имени."));
    connect(m_search, &QLineEdit::returnPressed, this, &TopologyMapDialog::findNode);
    searchRow->addWidget(m_search, 1);
    auto *findButton = new QPushButton(QStringLiteral("Найти"));
    findButton->setToolTip(QStringLiteral("Выделить найденный узел на графе."));
    connect(findButton, &QPushButton::clicked, this, &TopologyMapDialog::findNode);
    searchRow->addWidget(findButton);
    toolsLayout->addLayout(searchRow);
    auto *buttonsGrid = new QGridLayout;
    m_fitButton = new QPushButton(QStringLiteral("Вписать в окно"));
    m_fitButton->setToolTip(QStringLiteral("Показать весь граф целиком (без смены позиций)."));
    connect(m_fitButton, &QPushButton::clicked, this, &TopologyMapDialog::fitView);
    m_resetButton = new QPushButton(QStringLiteral("Разложить"));
    m_resetButton->setToolTip(QStringLiteral(
        "Вернуть стандартную раскладку (ручные перемещения узлов будут потеряны) и вписать граф в окно."));
    connect(m_resetButton, &QPushButton::clicked, this, &TopologyMapDialog::resetMap);
    m_clearButton = new QPushButton(QStringLiteral("Очистить"));
    m_clearButton->setToolTip(QStringLiteral("Убрать все узлы с графа."));
    connect(m_clearButton, &QPushButton::clicked, this, &TopologyMapDialog::clearGraph);
    buttonsGrid->addWidget(m_fitButton, 0, 0);
    buttonsGrid->addWidget(m_resetButton, 0, 1);
    buttonsGrid->addWidget(m_clearButton, 1, 0);
    toolsLayout->addLayout(buttonsGrid);
    // Легенда: значки типов узлов и образцы линий связей в текущем стиле отображения.
    auto *legendBox = new QGroupBox(QStringLiteral("Обозначения"));
    auto *legendGrid = new QGridLayout(legendBox);
    legendGrid->setHorizontalSpacing(8);
    legendGrid->setVerticalSpacing(4);
    int legendRow = 0;
    auto addLegendRow = [&](const char *property, const QString &value, const QString &text, const QString &tip) {
        auto *sample = new QLabel;
        sample->setFixedSize(32, 20);
        sample->setAlignment(Qt::AlignCenter);
        sample->setProperty(property, value);
        sample->setToolTip(tip);
        auto *label = new QLabel(text);
        label->setToolTip(tip);
        legendGrid->addWidget(sample, legendRow, 0);
        legendGrid->addWidget(label, legendRow, 1);
        ++legendRow;
        m_legendLabels.append(sample);
    };
    const QString nodeTip = QStringLiteral("Типы узлов на графе.");
    addLegendRow("dnoTopologyNode", QStringLiteral("network"), QStringLiteral("Сеть"), nodeTip);
    addLegendRow("dnoTopologyNode", QStringLiteral("router"), QStringLiteral("Маршрутизатор"), nodeTip);
    addLegendRow("dnoTopologyNode", QStringLiteral("host"), QStringLiteral("Хост"), nodeTip);
    addLegendRow("dnoTopologyNode", QStringLiteral("local"), QStringLiteral("Этот компьютер"), nodeTip);
    addLegendRow("dnoTopologyNode", QStringLiteral("unknown"), QStringLiteral("Без ответа"), nodeTip);
    const QString edgeTip = QStringLiteral("Виды связей на графе.");
    addLegendRow("dnoTopologyEdge", QStringLiteral("observed"), QStringLiteral("Наблюдаемый переход"), edgeTip);
    addLegendRow("dnoTopologyEdge", QStringLiteral("unknown"), QStringLiteral("Неизвестный участок"), edgeTip);
    addLegendRow("dnoTopologyEdge", QStringLiteral("hypothesis"), QStringLiteral("Гипотеза"), edgeTip);
    addLegendRow("dnoTopologyEdge", QStringLiteral("group"), QStringLiteral("Принадлежность CIDR"), edgeTip);
    legendGrid->setColumnStretch(1, 1);
    updateLegend();
    toolsLayout->addStretch(1);
    toolsLayout->addWidget(legendBox);

    auto *rightSplitter = new QSplitter(Qt::Vertical);
    rightSplitter->addWidget(infoBox);
    rightSplitter->addWidget(toolsBox);
    rightSplitter->setStretchFactor(0, 1);
    rightSplitter->setStretchFactor(1, 1);
    rightSplitter->setSizes({300, 300});
    rightSplitter->setMinimumWidth(230);
    rightSplitter->setMaximumWidth(360);
    m_mainSplitter->addWidget(m_paramsBody);
    m_mainSplitter->addWidget(graphPanel);
    m_mainSplitter->addWidget(rightSplitter);
    m_mainSplitter->setStretchFactor(0, 0);
    m_mainSplitter->setStretchFactor(1, 1);
    m_mainSplitter->setStretchFactor(2, 0);
    m_mainSplitter->setSizes({270, 580, 230});

    // Панель состояния - прижата к низу, подписи фиксированы по высоте.
    auto *counters = new QHBoxLayout;
    auto addCounter = [counters](const QString &tip) {
        auto *label = new QLabel;
        label->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        label->setToolTip(tip);
        counters->addWidget(label);
        return label;
    };
    m_phaseLabel = addCounter(QStringLiteral("Текущий этап сканирования."));
    m_checkedLabel = addCounter(QStringLiteral("Сколько адресов уже проверено на этапе."));
    m_foundLabel = addCounter(QStringLiteral("Сколько живых хостов найдено пингом."));
    m_routesLabel = addCounter(QStringLiteral("Для скольких хостов построены маршруты."));
    m_timeLabel = addCounter(QStringLiteral("Время с начала сканирования."));
    counters->addStretch(1);
    layout->addLayout(counters);
    m_progress = new QProgressBar;
    m_progress->setTextVisible(true);
    m_progress->setFixedHeight(18);
    // Виден только во время сканирования.
    m_progress->setVisible(false);
    layout->addWidget(m_progress);
    m_status = new QLabel;
    m_status->setWordWrap(true);
    m_status->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    layout->addWidget(m_status);
    connect(m_view->networkScene(), &QGraphicsScene::selectionChanged, this, &TopologyMapDialog::nodeSelected);
    connect(m_view, &NetworkView::deleteRequested, this, &TopologyMapDialog::deleteSelected);
}

// --- Настройки -----------------------------------------------------------------------------

void TopologyMapDialog::loadSettings(const QJsonObject &s)
{
    const QSignalBlocker blockers[] = {QSignalBlocker(m_scanFound), QSignalBlocker(m_exactRoutes),
                                       QSignalBlocker(m_mergeUnknown), QSignalBlocker(m_layoutCombo),
                                       QSignalBlocker(m_edgeStyleCombo), QSignalBlocker(m_nodeStyleCombo),
                                       QSignalBlocker(m_spreadSlider)};
    m_discoveryMode->setCurrentIndex(std::max(0, m_discoveryMode->findData(s.value(QStringLiteral("topology_discovery_mode")).toString())));
    QStringList ports;
    for (const QJsonValue &port : s.value(QStringLiteral("topology_tcp_ports")).toArray())
        ports.append(QString::number(port.toInt()));
    m_tcpPorts->setText(ports.join(QStringLiteral(", ")));
    const QString subnets = s.value(QStringLiteral("topology_subnets")).toString();
    if (!subnets.isEmpty())
        m_subnets->setPlainText(subnets);
    m_threads->setValue(s.value(QStringLiteral("topology_threads")).toInt(32));
    m_traceThreads->setValue(s.value(QStringLiteral("topology_trace_threads")).toInt(8));
    m_maxHops->setValue(s.value(QStringLiteral("topology_max_hops")).toInt(20));
    m_traceTimeout->setValue(s.value(QStringLiteral("topology_trace_timeout")).toInt(5000));
    m_traceRetries->setValue(s.value(QStringLiteral("topology_trace_retries")).toInt(1));
    m_scanFound->setChecked(s.value(QStringLiteral("topology_scan_found_subnets")).toBool());
    m_exactRoutes->setChecked(s.value(QStringLiteral("topology_exact_routes")).toBool());
    m_mergeUnknown->setChecked(s.value(QStringLiteral("topology_merge_unknown")).toBool());
    m_nodeNames.clear();
    const QJsonObject names = s.value(QStringLiteral("topology_node_names")).toObject();
    for (auto it = names.begin(); it != names.end(); ++it) {
        if (!it.value().toString().trimmed().isEmpty())
            m_nodeNames.insert(it.key(), it.value().toString());
    }
    const int layoutIndex = m_layoutCombo->findData(s.value(QStringLiteral("topology_layout")).toString());
    m_layoutCombo->setCurrentIndex(layoutIndex >= 0 ? layoutIndex : 0);
    const int edgeIndex = m_edgeStyleCombo->findData(s.value(QStringLiteral("topology_edge_style")).toString());
    m_edgeStyleCombo->setCurrentIndex(edgeIndex >= 0 ? edgeIndex : 1);
    m_view->networkScene()->setEdgeStyle(m_edgeStyleCombo->currentData().toString());
    const int nodeIndex = m_nodeStyleCombo->findData(s.value(QStringLiteral("topology_node_style")).toString());
    m_nodeStyleCombo->setCurrentIndex(nodeIndex >= 0 ? nodeIndex : 0);
    m_view->networkScene()->setNodeStyle(nodeStyle());
    updateLegend();
    m_spreadSlider->setValue(std::clamp(s.value(QStringLiteral("topology_spread")).toInt(100), 40, 150));
    updateSpreadLabel();
}

QList<int> TopologyMapDialog::tcpPortValues(QString *error) const
{
    // От 1 до 8 уникальных портов 1..65535 через запятую.
    QList<int> ports;
    for (const QString &part : m_tcpPorts->text().split(QLatin1Char(','))) {
        bool ok = false;
        const int port = part.trimmed().toInt(&ok);
        if (!ok) {
            *error = QStringLiteral("invalid literal for int() with base 10: '%1'").arg(part.trimmed());
            return {};
        }
        ports.append(port);
    }
    const QSet<int> unique(ports.begin(), ports.end());
    if (ports.isEmpty() || ports.size() > 8 || unique.size() != ports.size()
        || std::any_of(ports.begin(), ports.end(), [](int p) { return p < 1 || p > 65535; })) {
        *error = QStringLiteral("TCP: от 1 до 8 уникальных портов 1..65535");
        return {};
    }
    return ports;
}

void TopologyMapDialog::persistSettings()
{
    // До загрузки настроек из ядра запись затёрла бы их значениями по умолчанию.
    if (!m_loaded)
        return;
    QString error;
    const QList<int> ports = tcpPortValues(&error);
    if (!error.isEmpty()) {
        renderStatus(QStringLiteral("Ошибка настроек: %1").arg(error));
        return;
    }
    QJsonArray portArray;
    for (int port : ports)
        portArray.append(port);
    QJsonObject names;
    for (auto it = m_nodeNames.begin(); it != m_nodeNames.end(); ++it)
        names.insert(it.key(), it.value());
    saveTopologySettings(QJsonObject{
        {QStringLiteral("topology_subnets"), m_subnets->toPlainText()},
        {QStringLiteral("topology_discovery_mode"), m_discoveryMode->currentData().toString()},
        {QStringLiteral("topology_tcp_ports"), portArray},
        {QStringLiteral("topology_max_hops"), m_maxHops->value()},
        {QStringLiteral("topology_trace_timeout"), m_traceTimeout->value()},
        {QStringLiteral("topology_trace_retries"), m_traceRetries->value()},
        {QStringLiteral("topology_scan_found_subnets"), m_scanFound->isChecked()},
        {QStringLiteral("topology_exact_routes"), m_exactRoutes->isChecked()},
        {QStringLiteral("topology_merge_unknown"), m_mergeUnknown->isChecked()},
        {QStringLiteral("topology_layout"), m_layoutCombo->currentData().toString()},
        {QStringLiteral("topology_edge_style"), m_edgeStyleCombo->currentData().toString()},
        {QStringLiteral("topology_node_style"), nodeStyle()},
        {QStringLiteral("topology_spread"), m_spreadSlider->value()},
    });
    // В ядро идёт то, что определяет нагрузку на машину (размеры пулов скана) и общие подписи узлов.
    sendPersist(QJsonObject{{QStringLiteral("topology_threads"), m_threads->value()},
                            {QStringLiteral("topology_trace_threads"), m_traceThreads->value()},
                            {QStringLiteral("topology_node_names"), names}});
}

void TopologyMapDialog::sendPersist(const QJsonObject &body)
{
    // Записи идут по одной: следующая ждёт ответа на предыдущую, промежуточные схлопываются.
    if (m_persist->inFlight) {
        m_persist->next = body;
        return;
    }
    m_persist->inFlight = true;
    auto queue = m_persist;
    QPointer<TopologyMapDialog> self(this);
    m_connection->request("PUT", QStringLiteral("/topology/settings"), body, {}, m_connection,
                          [self, queue](const ApiResult &result) {
                              queue->inFlight = false;
                              if (!result.ok && self)
                                  self->renderStatus(QStringLiteral("Ошибка сохранения: %1").arg(result.message));
                              if (queue->next && self) {
                                  const QJsonObject next = *queue->next;
                                  queue->next.reset();
                                  self->sendPersist(next);
                              }
                          });
}

QString TopologyMapDialog::nodeStyle() const
{
    return topologyNodeStyle(m_nodeStyleCombo->currentData().toString());
}

void TopologyMapDialog::updateLegend()
{
    // Значки типов одинаковы во всех стилях, образцы связей - в текущем стиле.
    const qreal dpr = devicePixelRatioF();
    for (QLabel *label : std::as_const(m_legendLabels)) {
        const QString type = label->property("dnoTopologyNode").toString();
        if (!type.isEmpty())
            label->setPixmap(topologyBadge(type, 20, dpr));
        else
            label->setPixmap(topologyEdgeSample(label->property("dnoTopologyEdge").toString(), nodeStyle(), QSize(32, 12), dpr));
    }
}

void TopologyMapDialog::updateSpreadLabel()
{
    m_spreadLabel->setText(QStringLiteral("%1%").arg(m_spreadSlider->value()));
}

void TopologyMapDialog::layoutOptionChanged()
{
    // Раскладка или разброс изменены: сохранить и переразложить граф.
    updateSpreadLabel();
    persistSettings();
    if (!m_view->networkScene()->nodes.isEmpty())
        layoutGraph();
}

void TopologyMapDialog::refreshIcons()
{
    // Иконки узлов и легенды под текущую тему иконок.
    m_view->networkScene()->refreshTheme();
    updateLegend();
}

// --- Узлы ----------------------------------------------------------------------------------

QJsonObject TopologyMapDialog::device(const QString &ip) const
{
    if (m_devices.contains(ip))
        return m_devices.value(ip);
    return m_bareDevices.value(ip);
}

TopologyMapDialog::Presentation TopologyMapDialog::devicePresentation(const QString &ip, const QString &role) const
{
    // Единый выбор подписи, иконки, типа и основания для адресного узла.
    const QJsonObject dev = device(ip);
    const QString type = dev.isEmpty() ? UnknownType : dev.value(QStringLiteral("type")).toString();
    const QString reason = dev.value(QStringLiteral("reason")).toString();
    QString hostname = m_hostnames.value(ip).trimmed();
    if (hostname.isEmpty() || hostname == ip)
        hostname = dev.value(QStringLiteral("hostname")).toString().trimmed();
    if (hostname == ip)
        hostname.clear();
    QString name;
    QString key;
    if (role == QLatin1String("local")) {
        name = QStringLiteral("Этот компьютер");
        key = QStringLiteral("topo_local");
    } else {
        // Транзитный адрес трассы - маршрутизатор, даже если признаки дают лишь
        // обобщённый тип («Сетевое устройство», «Компьютер (Linux)» по TTL).
        static const QSet<QString> genericTypes = {
            QStringLiteral("Сетевое устройство"), QStringLiteral("Веб-устройство"), QStringLiteral("Компьютер"),
            QStringLiteral("Компьютер (Linux)"), QStringLiteral("Компьютер (Windows)")};
        const bool known = dev.value(QStringLiteral("known")).toBool()
                           && !(role == QLatin1String("router") && genericTypes.contains(type));
        const QString fallback = role == QLatin1String("router") ? QStringLiteral("Маршрутизатор") : QStringLiteral("Хост");
        name = !hostname.isEmpty() ? hostname : known ? type : fallback;
        key = known ? dev.value(QStringLiteral("icon")).toString() : QString();
        if (key.isEmpty())
            key = role == QLatin1String("router") ? QStringLiteral("topo_router") : QStringLiteral("topo_host");
    }
    return {savedNameFor(ip, name), key, type, reason};
}

void TopologyMapDialog::refreshDeviceNode(const QString &ip)
{
    // Подпись, иконка и подсказка без смены роли узла на карте.
    NetworkNode *node = m_view->networkScene()->nodes.value(ip);
    if (!node || !QStringList{QStringLiteral("host"), QStringLiteral("router"), QStringLiteral("local")}.contains(node->nodeType))
        return;
    const Presentation p = devicePresentation(ip, node->nodeType);
    if (node->name != p.name)
        node->updateLabel(p.name);
    node->setIconKey(p.iconKey);
    node->setToolTip(QStringLiteral("%1\nТип оборудования: %2\n%3").arg(ip, p.type, p.reason));
}

void TopologyMapDialog::setNodeName(NetworkNode *node, const QString &value)
{
    // Ручная подпись сохраняется; пустая возвращает автоматическую по текущим данным.
    const QString name = value.trimmed();
    if (!name.isEmpty())
        m_nodeNames.insert(node->nodeId, name);
    else
        m_nodeNames.remove(node->nodeId);
    if (QStringList{QStringLiteral("host"), QStringLiteral("router"), QStringLiteral("local")}.contains(node->nodeType))
        refreshDeviceNode(node->nodeId);
    else
        node->updateLabel(savedNameFor(node->nodeId, node->nodeType == QLatin1String("network") ? QStringLiteral("Сеть")
                                                                                                : QStringLiteral("Без ответа")));
}

QString TopologyMapDialog::savedNameFor(const QString &id, const QString &fallback) const
{
    const QString saved = m_nodeNames.value(id);
    return saved.isEmpty() ? fallback : saved;
}

QString TopologyMapDialog::hopNodeId(const QString &destination, const QJsonObject &hop, int index)
{
    // Узел хопа: реальный IP либо unknown:<измерение>:<хоп> - молчащий хоп живёт только в
    // своём маршруте, отождествить его с другими нельзя.
    const QString ip = jsonString(hop, QStringLiteral("ip"));
    if (!ip.isEmpty())
        return ip;
    const QString owner = hop.contains(QStringLiteral("measurement_id")) ? jsonString(hop, QStringLiteral("measurement_id"))
                                                                           : destination;
    const int number = hop.value(QStringLiteral("hop")).toInt();
    return QStringLiteral("unknown:%1:%2").arg(owner).arg(number ? number : index + 1);
}

QStringList TopologyMapDialog::chainIds(const QString &destination, const QJsonArray &hops) const
{
    QStringList chain;
    for (int i = 0; i < hops.size(); ++i)
        chain.append(hopNodeId(destination, hops.at(i).toObject(), i));
    return chain;
}

void TopologyMapDialog::rebuildUnknownNodes()
{
    // Визуальная группировка: маршруты, id и связи остаются прежними. В группе виден
    // первый узел, остальные скрыты на его месте (связи сходятся в нём).
    const bool grouped = m_mergeUnknown->isChecked();
    m_unknownShownAs.clear();
    const auto groups = unknownGroups();
    for (const QList<NetworkNode *> &members : groups) {
        NetworkNode *shown = members.first();
        shown->setVisible(true);
        shown->updateLabel(grouped && members.size() > 1 ? QStringLiteral("Без ответа (×%1)").arg(members.size())
                                                         : QStringLiteral("Без ответа"));
        for (qsizetype i = 1; i < members.size(); ++i) {
            NetworkNode *member = members.at(i);
            member->updateLabel(QStringLiteral("Без ответа"));
            member->setVisible(!grouped);
            if (grouped) {
                member->setPos(shown->pos());
                m_unknownShownAs.insert(member->nodeId, shown->nodeId);
            }
        }
    }
}

QString TopologyMapDialog::unknownGroupKey(NetworkNode *node) const
{
    // Предшественник молчащего хопа - единственный: узел живёт в одном измерении.
    const NetworkScene *scene = m_view->networkScene();
    NetworkNode *current = node;
    QSet<NetworkNode *> seen;
    while (current && current->nodeType == QLatin1String("unknown") && !seen.contains(current)) {
        seen.insert(current);
        NetworkNode *previous = nullptr;
        for (NetworkEdge *edge : scene->incident.value(current->nodeId)) {
            if (edge->target == current && edge->kind != QLatin1String("group")) {
                previous = edge->source;
                break;
            }
        }
        current = previous;
    }
    return (current ? current->nodeId : QString()) + QLatin1Char('|') + node->nodeId.section(QLatin1Char(':'), -1);
}

QHash<QString, QList<NetworkNode *>> TopologyMapDialog::unknownGroups() const
{
    QList<NetworkNode *> unknown;
    for (NetworkNode *node : std::as_const(m_view->networkScene()->nodes)) {
        if (node->nodeType == QLatin1String("unknown"))
            unknown.append(node);
    }
    std::sort(unknown.begin(), unknown.end(), [](NetworkNode *a, NetworkNode *b) { return a->creationIndex < b->creationIndex; });
    QHash<QString, QList<NetworkNode *>> groups;
    for (NetworkNode *node : std::as_const(unknown))
        groups[unknownGroupKey(node)].append(node);
    return groups;
}

// --- Скан ----------------------------------------------------------------------------------

void TopologyMapDialog::invalidateJobs()
{
    ++m_generation;
    if (!m_traceId.isEmpty()) {
        m_connection->request("POST", QStringLiteral("/topology/traces/%1/cancel").arg(m_traceId), QJsonValue(), {},
                              m_connection, [](const ApiResult &) {});
        m_traceId.clear();
    }
}

void TopologyMapDialog::setInputsEnabled(bool enabled)
{
    for (QWidget *widget : {static_cast<QWidget *>(m_discoveryMode), static_cast<QWidget *>(m_tcpPorts),
                            static_cast<QWidget *>(m_subnets), static_cast<QWidget *>(m_threads),
                            static_cast<QWidget *>(m_traceThreads), static_cast<QWidget *>(m_maxHops),
                            static_cast<QWidget *>(m_traceTimeout), static_cast<QWidget *>(m_traceRetries),
                            static_cast<QWidget *>(m_scanFound), static_cast<QWidget *>(m_exactRoutes),
                            static_cast<QWidget *>(m_mergeUnknown)})
        widget->setEnabled(enabled);
}

void TopologyMapDialog::setupRunState()
{
    // Состояние запуска (кнопки, счётчики, часы) без очистки графа.
    m_closed = false;
    invalidateJobs();
    m_scanGeneration = m_generation;
    m_scanError.clear();
    m_phase = QStringLiteral("ping");
    m_phaseDone = m_phaseTotal = m_routesDone = m_routesTotal = 0;
    m_started = true;
    m_startedAt.start();
    m_clock->start();
    m_progress->setValue(0);
    m_progress->setFormat(QStringLiteral("Подготовка…"));
    m_progress->setVisible(true);
    m_scanButton->setEnabled(false);
    m_stopButton->setEnabled(true);
    m_retraceButton->setEnabled(false);
    setInputsEnabled(false);
}

bool TopologyMapDialog::startEngine(const QStringList &networks, const QStringList &known)
{
    QString error;
    const QList<int> ports = tcpPortValues(&error);
    QJsonArray portArray;
    for (int port : ports)
        portArray.append(port);
    m_scanId = QUuid::createUuid().toString(QUuid::Id128);
    m_running = true;
    m_stopRequested = false;
    m_checkedHosts.clear();
    m_foundHosts.clear();
    m_planChecked = m_planAvailable = 0;
    QJsonObject body{
        {QStringLiteral("scan_id"), m_scanId},
        {QStringLiteral("networks"), QJsonArray::fromStringList(networks)},
        {QStringLiteral("known_networks"), QJsonArray::fromStringList(known)},
        {QStringLiteral("ping_workers"), m_threads->value()},
        {QStringLiteral("trace_workers"), m_traceThreads->value()},
        {QStringLiteral("max_hops"), m_maxHops->value()},
        {QStringLiteral("traceroute_timeout"), m_traceTimeout->value()},
        {QStringLiteral("trace_retries"), m_traceRetries->value()},
        {QStringLiteral("scan_found_subnets"), m_scanFound->isChecked()},
        {QStringLiteral("trace_exact_routes"), m_exactRoutes->isChecked()},
        {QStringLiteral("discovery_mode"), m_discoveryMode->currentData().toString()},
        {QStringLiteral("tcp_ports"), portArray},
    };
    const QString scanId = m_scanId;
    m_connection->request("POST", QStringLiteral("/topology/scans"), body, {}, this, [this, scanId](const ApiResult &result) {
        if (result.ok || scanId != m_scanId)
            return;
        // Скан не начался: окно возвращается в исходное состояние.
        m_running = false;
        m_scanButton->setEnabled(true);
        m_stopButton->setEnabled(false);
        setInputsEnabled(true);
        m_clock->stop();
        m_progress->setVisible(false);
        m_phase = QStringLiteral("idle");
        m_rescanNetwork.clear();
        renderStatus(QStringLiteral("Ошибка: %1").arg(result.message));
        emit scanFinished();
    });
    return true;
}

void TopologyMapDialog::startScan()
{
    QString error;
    tcpPortValues(&error);
    if (!error.isEmpty()) {
        renderStatus(QStringLiteral("Ошибка портов TCP: %1").arg(error));
        return;
    }
    const QStringList networks = parseNetworks(m_subnets->toPlainText());
    if (networks.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Не найдено корректных IPv4 подсетей."));
        return;
    }
    if (m_running)
        return;
    m_rescanNetwork.clear();
    m_probes.clear();
    m_devices.clear();
    m_bareDevices.clear();
    m_hostNetwork.clear();
    m_hostnames.clear();
    m_routes.clear();
    m_networkRoutes.clear();
    m_routeSource.clear();
    m_view->networkScene()->clearGraph();
    m_info->clear();
    m_retraceButton->setEnabled(false);
    setupRunState();
    persistSettings();
    startEngine(networks, {});
    renderStatus(QStringLiteral("Сканирование запущено."));
}

void TopologyMapDialog::stopScan()
{
    if (!m_scanId.isEmpty())
        m_connection->request("POST", QStringLiteral("/topology/scans/%1/cancel").arg(m_scanId), QJsonValue(), {},
                              m_connection, [](const ApiResult &) {});
    m_stopRequested = true;
    m_stopButton->setEnabled(false);
    renderStatus(QStringLiteral("Остановка - ждем завершения фоновых проверок…"));
}

void TopologyMapDialog::handleEvent(const QString &type, const QJsonObject &data)
{
    if (data.value(QStringLiteral("client_id")).toString() != m_connection->clientId())
        return;
    if (type == QLatin1String("topology.trace")) {
        onTrace(data);
        return;
    }
    if (type != QLatin1String("topology.batch") || data.value(QStringLiteral("scan_id")).toString() != m_scanId)
        return;
    for (const QJsonValue &value : data.value(QStringLiteral("items")).toArray())
        applyItem(value.toObject());
}

void TopologyMapDialog::applyItem(const QJsonObject &item)
{
    const QString kind = item.value(QStringLiteral("kind")).toString();
    // Учёт проверенных адресов нужен итогу досканирования при любом поколении.
    if (kind == QLatin1String("probe")) {
        m_checkedHosts.insert(item.value(QStringLiteral("ip")).toString());
        if (item.value(QStringLiteral("alive")).toBool())
            m_foundHosts.insert(item.value(QStringLiteral("ip")).toString());
    }
    if (kind == QLatin1String("finished"))
        m_running = false;
    const bool current = !m_closed && m_scanGeneration == m_generation;
    if (!current) {
        // Устаревший скан: только вернуть кнопки по его завершении.
        if (kind == QLatin1String("finished") && !m_closed) {
            m_scanButton->setEnabled(true);
            m_stopButton->setEnabled(false);
            setInputsEnabled(true);
            m_clock->stop();
            m_progress->setVisible(false);
            emit scanFinished();
        }
        return;
    }
    if (kind == QLatin1String("status")) {
        renderStatus(item.value(QStringLiteral("text")).toString());
    } else if (kind == QLatin1String("progress")) {
        const int currentValue = item.value(QStringLiteral("current")).toInt();
        const int total = item.value(QStringLiteral("total")).toInt();
        if (m_phase == QLatin1String("ping")) {
            m_planChecked = currentValue;
            m_planAvailable = total;
        }
        updateProgress(currentValue, total);
    } else if (kind == QLatin1String("phase")) {
        const QString phase = item.value(QStringLiteral("phase")).toString();
        m_phase = phaseNames().contains(phase) ? phase : QStringLiteral("idle");
        if (phase == QLatin1String("trace"))
            m_routesTotal = m_routesDone = 0;
        renderStatus();
    } else if (kind == QLatin1String("host")) {
        onHostFound(item.value(QStringLiteral("network")).toString(), item.value(QStringLiteral("ip")).toString(),
                    item.value(QStringLiteral("hostname")).toString());
    } else if (kind == QLatin1String("route")) {
        onRouteFound(item.value(QStringLiteral("network")).toString(), item.value(QStringLiteral("ip")).toString(),
                     item.value(QStringLiteral("route")).toObject(), item.value(QStringLiteral("shared")).toBool());
    } else if (kind == QLatin1String("probe")) {
        onProbe(item);
    } else if (kind == QLatin1String("name")) {
        onName(item.value(QStringLiteral("ip")).toString(), item.value(QStringLiteral("name")).toString(),
               item.value(QStringLiteral("device")).toObject());
    } else if (kind == QLatin1String("device")) {
        onDevice(item.value(QStringLiteral("ip")).toString(), item.value(QStringLiteral("device")).toObject());
    } else if (kind == QLatin1String("error")) {
        m_scanError = item.value(QStringLiteral("message")).toString();
        renderStatus(QStringLiteral("Ошибка: %1").arg(m_scanError));
    } else if (kind == QLatin1String("finished")) {
        onScanFinished();
    }
}

void TopologyMapDialog::onProbe(const QJsonObject &item)
{
    const QString ip = item.value(QStringLiteral("ip")).toString();
    if (item.value(QStringLiteral("alive")).toBool()) {
        const QJsonObject dev = item.value(QStringLiteral("device")).toObject();
        m_probes.insert(ip, dev.value(QStringLiteral("probes")).toArray());
        m_devices.insert(ip, dev);
    } else {
        m_probes.remove(ip);
    }
    if (!m_rescanNetwork.isEmpty() && m_hostNetwork.value(ip) == m_rescanNetwork) {
        // При отмене непроверенная часть карты сохраняет прежние измерения.
        NetworkScene *scene = m_view->networkScene();
        const QJsonObject previous = m_routes.take(ip);
        const QStringList oldNodes = chainIds(ip, previous.value(QStringLiteral("hops")).toArray());
        scene->removeOwners({QStringLiteral("route:") + ip, QStringLiteral("hypothesis:%1:%2").arg(m_rescanNetwork, ip)});
        m_routeSource.remove(ip);
        QSet<QString> orphaned;
        for (const QString &id : oldNodes) {
            if (!m_hostNetwork.contains(id) && scene->incident.value(id).isEmpty() && scene->nodes.contains(id)
                && scene->nodes.value(id)->nodeType != QLatin1String("local"))
                orphaned.insert(id);
        }
        scene->removeNodes(orphaned);
    }
}

void TopologyMapDialog::onName(const QString &ip, const QString &name, const QJsonObject &dev)
{
    NetworkScene *scene = m_view->networkScene();
    if (!scene->nodes.contains(ip))
        return;
    m_hostnames.insert(ip, name);
    if (m_devices.contains(ip))
        m_devices.insert(ip, dev);
    else
        m_bareDevices.insert(ip, dev);
    refreshDeviceNode(ip);
    if (scene->nodes.value(ip)->isSelected())
        nodeSelected();
}

void TopologyMapDialog::onDevice(const QString &ip, const QJsonObject &dev)
{
    // Признаки применяются только к существующему узлу.
    NetworkNode *node = m_view->networkScene()->nodes.value(ip);
    if (!node)
        return;
    m_devices.insert(ip, dev);
    m_probes.insert(ip, dev.value(QStringLiteral("probes")).toArray());
    refreshDeviceNode(ip);
    if (node->isSelected())
        nodeSelected();
}

void TopologyMapDialog::onHostFound(const QString &networkName, const QString &ip, QString hostname)
{
    if (hostname == ip)
        hostname.clear();
    if (hostname.isEmpty())
        hostname = m_hostnames.value(ip);
    QString network = networkName;
    const QString oldNetwork = m_hostNetwork.value(ip);
    if (!oldNetwork.isEmpty()) {
        const std::optional<Cidr> oldCidr = parseCidr(oldNetwork);
        const std::optional<Cidr> newCidr = parseCidr(network);
        if (oldCidr && newCidr && oldCidr->prefix > newCidr->prefix)
            network = oldNetwork;
    }
    m_hostNetwork.insert(ip, network);
    m_hostnames.insert(ip, hostname);
    NetworkScene *scene = m_view->networkScene();
    if (!scene->nodes.contains(network)) {
        int networkIndex = 0;
        for (NetworkNode *node : std::as_const(scene->nodes))
            networkIndex += node->nodeType == QLatin1String("network");
        scene->addNode(network, savedNameFor(network, QStringLiteral("Сеть")), network, QStringLiteral("network"),
                       QPointF((networkIndex % 3) * 450, (networkIndex / 3) * 350), QStringLiteral("topo_network"));
    }
    if (!scene->nodes.contains(ip)) {
        const Presentation p = devicePresentation(ip, QStringLiteral("host"));
        scene->addNode(ip, p.name, ip, QStringLiteral("host"), {}, p.iconKey);
    }
    scene->addEdge(network, ip);
    refreshDeviceNode(ip);
    if (m_routes.contains(ip))
        linkRouteEdges(ip);  // маршрут пришёл раньше хоста
    if (scene->nodes.value(ip)->isSelected())
        nodeSelected();
    renderStatus();
}

void TopologyMapDialog::linkChain(const QString &host, const QStringList &chain, const QString &src)
{
    // Связи принадлежат маршруту; неизвестный хвост не равен одному переходу.
    NetworkScene *scene = m_view->networkScene();
    const QString owner = QStringLiteral("route:") + host;
    QList<QPair<QString, QString>> pairs;
    for (int i = 0; i + 1 < chain.size(); ++i)
        pairs.append({chain.at(i), chain.at(i + 1)});
    if (!src.isEmpty() && !chain.isEmpty() && chain.first() != src)
        pairs.prepend({src, chain.first()});
    for (const auto &[first, second] : pairs) {
        const bool unknown = first.startsWith(QLatin1String("unknown:")) || second.startsWith(QLatin1String("unknown:"));
        scene->addEdge(first, second, unknown ? QStringLiteral("unknown") : QStringLiteral("observed"), owner);
    }
    if (!chain.isEmpty() && chain.last() != host)
        scene->addEdge(chain.last(), host, QStringLiteral("unknown"), owner);
}

void TopologyMapDialog::linkRouteEdges(const QString &destination)
{
    const QJsonArray hops = m_routes.value(destination).value(QStringLiteral("hops")).toArray();
    if (hops.isEmpty())
        return;
    linkChain(destination, chainIds(destination, hops), m_routeSource.value(destination));
}

void TopologyMapDialog::ensureLocal(const QString &src)
{
    NetworkScene *scene = m_view->networkScene();
    NetworkNode *existing = scene->nodes.value(src);
    if (!existing) {
        const Presentation p = devicePresentation(src, QStringLiteral("local"));
        scene->addNode(src, p.name, src, QStringLiteral("local"), {}, p.iconKey);
    } else if (existing->nodeType != QLatin1String("local")) {
        existing->nodeType = QStringLiteral("local");
        existing->refreshTheme();
    }
    refreshDeviceNode(src);
}

QStringList TopologyMapDialog::ensureRouteNodes(const QString &owner, const QJsonArray &hops)
{
    NetworkScene *scene = m_view->networkScene();
    QStringList chain;
    for (int index = 0; index < hops.size(); ++index) {
        const QJsonObject hop = hops.at(index).toObject();
        const QString hopIp = jsonString(hop, QStringLiteral("ip"));
        const QString nodeId = hopNodeId(owner, hop, index);
        QString type;
        QString name;
        QString iconKey;
        QString label;
        if (!hopIp.isEmpty()) {
            const QString hostname = jsonString(hop, QStringLiteral("hostname"));
            if (!hostname.isEmpty() && hostname != hopIp && m_hostnames.value(hopIp).isEmpty())
                m_hostnames.insert(hopIp, hostname);
            bool transit = false;
            if (hopIp != owner) {
                for (int later = index + 1; later < hops.size() && !transit; ++later)
                    transit = !jsonString(hops.at(later).toObject(), QStringLiteral("ip")).isEmpty();
            }
            type = transit ? QStringLiteral("router") : QStringLiteral("host");
            const Presentation p = devicePresentation(hopIp, type);
            name = p.name;
            iconKey = p.iconKey;
            label = hopIp;
        } else {
            type = QStringLiteral("unknown");
            name = QStringLiteral("Без ответа");
            iconKey = QStringLiteral("topo_unknown");
            label = QStringLiteral("Хоп %1").arg(nodeId.section(QLatin1Char(':'), -1));
        }
        NetworkNode *node = scene->nodes.value(nodeId);
        if (!node) {
            scene->addNode(nodeId, name, label, type, QPointF(index * 220, 0), iconKey);
        } else if (type == QLatin1String("router") && node->nodeType != QLatin1String("router")
                   && node->nodeType != QLatin1String("local")) {
            // Транзитный адрес становится маршрутизатором; роль «этот компьютер» сохраняется.
            node->nodeType = QStringLiteral("router");
            node->refreshTheme();
        }
        if (!hopIp.isEmpty())
            refreshDeviceNode(hopIp);
        chain.append(nodeId);
    }
    return chain;
}

void TopologyMapDialog::onRouteFound(const QString &network, const QString &representative, QJsonObject route, bool shared)
{
    // Измерения и гипотезы имеют разные типы связей и владельцев.
    NetworkScene *scene = m_view->networkScene();
    if (shared) {
        const QString owner = QStringLiteral("hypothesis:") + network;
        QStringList owners;
        for (auto it = scene->ownerEdges.begin(); it != scene->ownerEdges.end(); ++it) {
            if (it.key().startsWith(owner + QLatin1Char(':')))
                owners.append(it.key());
        }
        scene->removeOwners(owners);
        const QJsonArray hops = route.value(QStringLiteral("hops")).toArray();
        const QStringList chain = ensureRouteNodes(representative, hops);
        const QString source = jsonString(route, QStringLiteral("source"));
        m_networkRoutes.insert(network, QJsonObject{{QStringLiteral("representative"), representative},
                                                    {QStringLiteral("prefix"), QJsonArray::fromStringList(chain)},
                                                    {QStringLiteral("hops"), hops},
                                                    {QStringLiteral("src"), source},
                                                    {QStringLiteral("result"), route}});
        // Сеть рядом с этим компьютером: префикса нет, связь - от него к узлу сети.
        const bool direct = jsonString(route, QStringLiteral("reason")) == QLatin1String("direct");
        if (chain.isEmpty() && (!direct || source.isEmpty()))
            return;
        bool needed = false;
        for (auto it = m_hostNetwork.begin(); it != m_hostNetwork.end(); ++it) {
            if (it.value() != network || m_routes.contains(it.key()))
                continue;
            m_routeSource.insert(it.key(), source);
            needed = true;
        }
        if (!needed)
            return;
        if (!source.isEmpty())
            ensureLocal(source);
        // Общий префикс ведёт к узлу сети, а не к каждому хосту: за последним
        // ответившим хопом могут быть молчащие, соседями ему хосты не являются.
        // Участок, уже наблюдавшийся в трассе, второй линией не дублируется.
        QStringList full = source.isEmpty() ? QStringList() : QStringList{source};
        full << chain;
        if (scene->nodes.contains(network))
            full << network;
        for (int i = 0; i + 1 < full.size(); ++i) {
            if (!scene->edge(full.at(i), full.at(i + 1), QStringLiteral("observed")))
                scene->addEdge(full.at(i), full.at(i + 1), QStringLiteral("hypothesis"), owner + QStringLiteral(":prefix"));
        }
    } else {
        applyPersonalRoute(representative, route, network);
    }
    renderStatus();
}

void TopologyMapDialog::applyPersonalRoute(const QString &destination, QJsonObject route, const QString &network)
{
    // Владелец пути заменяется, связи остальных измерений сохраняются.
    NetworkScene *scene = m_view->networkScene();
    const QStringList oldNodes = chainIds(destination, m_routes.value(destination).value(QStringLiteral("hops")).toArray());
    scene->removeOwners({QStringLiteral("route:") + destination, QStringLiteral("hypothesis:%1:%2").arg(network, destination)});
    const QString measurement = jsonString(route, QStringLiteral("measurement_id"));
    QJsonArray hops = route.value(QStringLiteral("hops")).toArray();
    for (int i = 0; i < hops.size(); ++i) {
        QJsonObject hop = hops.at(i).toObject();
        hop.insert(QStringLiteral("measurement_id"), measurement);
        hops.replace(i, hop);
    }
    route.insert(QStringLiteral("hops"), hops);
    m_routes.insert(destination, route);
    const QString source = jsonString(route, QStringLiteral("source"));
    m_routeSource.insert(destination, source);
    const QStringList chain = ensureRouteNodes(destination, hops);
    if (!source.isEmpty())
        ensureLocal(source);
    linkChain(destination, chain, source);
    if (!network.isEmpty())
        scene->addEdge(network, destination);
    // Неиспользуемые узлы предыдущего измерения удаляются, найденные хосты остаются.
    QSet<QString> orphaned;
    for (const QString &id : oldNodes) {
        if (!m_hostNetwork.contains(id) && scene->incident.value(id).isEmpty() && scene->nodes.contains(id)
            && scene->nodes.value(id)->nodeType != QLatin1String("local"))
            orphaned.insert(id);
    }
    scene->removeNodes(orphaned);
    if (m_mergeUnknown->isChecked())
        rebuildUnknownNodes();
    QSet<QString> affected(chain.begin(), chain.end());
    affected << destination << source;
    for (NetworkNode *node : selectedNodes()) {
        if (affected.contains(node->nodeId)) {
            nodeSelected();
            break;
        }
    }
}

void TopologyMapDialog::updateProgress(int current, int total)
{
    if (total <= 0)
        return;
    if (m_phase == QLatin1String("trace")) {
        m_routesDone = current;
        m_routesTotal = total;
    } else {
        m_phaseDone = current;
        m_phaseTotal = total;
    }
    const int pct = int(double(current) / total * 100);
    m_progress->setValue(pct);
    m_progress->setFormat(QStringLiteral("%1/%2 (%3%)").arg(current).arg(total).arg(pct));
    renderStatus();
}

double TopologyMapDialog::elapsedSeconds() const
{
    return m_started ? m_startedAt.elapsed() / 1000.0 : 0.0;
}

void TopologyMapDialog::renderStatus(const std::optional<QString> &text)
{
    if (text)
        m_status->setText(*text);
    m_phaseLabel->setText(QStringLiteral("Этап: %1").arg(phaseNames().value(m_phase, QStringLiteral("Ожидание"))));
    if (m_phase == QLatin1String("trace")) {
        m_checkedLabel->setText(QString());
        m_routesLabel->setText(QStringLiteral("Маршруты: %1/%2").arg(m_routesDone).arg(m_routesTotal));
    } else if (m_phaseTotal) {
        m_checkedLabel->setText(QStringLiteral("Проверено: %1/%2").arg(m_phaseDone).arg(m_phaseTotal));
        m_routesLabel->setText(QString());
    } else {
        m_checkedLabel->setText(QString());
        m_routesLabel->setText(QString());
    }
    m_foundLabel->setText(QStringLiteral("Найдено хостов: %1").arg(m_hostNetwork.size()));
    m_timeLabel->setText(m_started ? QStringLiteral("Время: %1").arg(formatElapsed(elapsedSeconds())) : QString());
}

void TopologyMapDialog::tickClock()
{
    if (m_running)
        m_timeLabel->setText(QStringLiteral("Время: %1").arg(formatElapsed(elapsedSeconds())));
}

void TopologyMapDialog::onScanFinished()
{
    m_clock->stop();
    m_phase = QStringLiteral("idle");
    m_scanButton->setEnabled(true);
    m_stopButton->setEnabled(false);
    setInputsEnabled(true);
    m_progress->setVisible(false);
    if (m_rescanNetwork.isEmpty()) {
        layoutGraph();
        fitView();
    } else {
        // Досканирование: хосты подсети, проверенные и не найденные, убираются с карты.
        QSet<QString> stale;
        for (auto it = m_hostNetwork.begin(); it != m_hostNetwork.end(); ++it) {
            if (it.value() == m_rescanNetwork && m_checkedHosts.contains(it.key()) && !m_foundHosts.contains(it.key()))
                stale.insert(it.key());
        }
        if (!m_stopRequested && m_scanError.isEmpty())
            removeDataNodes(stale);
        m_rescanNetwork.clear();
    }
    QHash<QString, int> counts;
    for (NetworkNode *node : std::as_const(m_view->networkScene()->nodes))
        ++counts[node->nodeType];
    QString status = QStringLiteral("Готово за %1 | Сети: %2 | Маршрутизаторы: %3 | Хосты: %4")
                         .arg(formatElapsed(elapsedSeconds()))
                         .arg(counts.value(QStringLiteral("network")))
                         .arg(counts.value(QStringLiteral("router")))
                         .arg(counts.value(QStringLiteral("host")));
    if (counts.value(QStringLiteral("unknown")))
        status += QStringLiteral(" | Без ответа: %1").arg(counts.value(QStringLiteral("unknown")));
    int failures = 0;
    for (const QJsonObject &route : std::as_const(m_routes)) {
        const QString reason = route.value(QStringLiteral("reason")).toString();
        failures += reason == QLatin1String("missing_utility") || reason == QLatin1String("launch_error")
                    || reason == QLatin1String("utility_error") || reason == QLatin1String("parse_error");
    }
    if (failures)
        status += QStringLiteral(" | Ошибки измерения маршрутов: %1 (см. детали узла)").arg(failures);
    status += QStringLiteral(" | Проверено %1 из %2 адресов").arg(m_planChecked).arg(m_planAvailable);
    if (m_stopRequested)
        status = QStringLiteral("Отменено | ") + status;
    if (!m_scanError.isEmpty())
        status = QStringLiteral("Ошибка: %1 | ").arg(m_scanError) + status;
    renderStatus(status);
    refreshRetraceButton();
    emit scanFinished();
}

// --- Трассировка одного хоста --------------------------------------------------------------

void TopologyMapDialog::retraceSelectedHost()
{
    const QList<NetworkNode *> selected = selectedNodes();
    if (!m_traceId.isEmpty() || m_running || selected.size() != 1
        || (selected.first()->nodeType != QLatin1String("host") && selected.first()->nodeType != QLatin1String("router")))
        return;
    const QString host = selected.first()->ip;
    m_retraceButton->setEnabled(false);
    renderStatus(QStringLiteral("Трассировка %1…").arg(host));
    m_traceId = QUuid::createUuid().toString(QUuid::Id128);
    m_traceGeneration = m_generation;
    const QString traceId = m_traceId;
    m_connection->request("POST", QStringLiteral("/topology/traces"),
                          QJsonObject{{QStringLiteral("trace_id"), traceId}, {QStringLiteral("host"), host},
                                      {QStringLiteral("max_hops"), m_maxHops->value()},
                                      {QStringLiteral("traceroute_timeout"), m_traceTimeout->value()},
                                      {QStringLiteral("trace_retries"), m_traceRetries->value()}},
                          {}, this, [this, traceId](const ApiResult &result) {
                              if (result.ok || traceId != m_traceId)
                                  return;
                              m_traceId.clear();
                              renderStatus(QStringLiteral("Ошибка: %1").arg(result.message));
                              refreshRetraceButton();
                          });
}

void TopologyMapDialog::onTrace(const QJsonObject &data)
{
    // Позднее завершение не сбрасывает ссылку на новое задание.
    const QString traceId = data.value(QStringLiteral("trace_id")).toString();
    if (traceId != m_traceId)
        return;
    m_traceId.clear();
    const QString host = data.value(QStringLiteral("host")).toString();
    const QJsonObject route = data.value(QStringLiteral("route")).toObject();
    if (m_traceGeneration == m_generation && !m_closed && m_view->networkScene()->nodes.contains(host)) {
        applyPersonalRoute(host, route, m_hostNetwork.value(host));
        nodeSelected();
        renderStatus(QStringLiteral("%1: %2, %3").arg(host, route.value(QStringLiteral("method")).toString(),
                                                      route.value(QStringLiteral("reason")).toString()));
    }
    refreshRetraceButton();
    emit traceFinished();
}

// --- Граф ----------------------------------------------------------------------------------

QList<NetworkNode *> TopologyMapDialog::selectedNodes() const
{
    QList<NetworkNode *> result;
    for (QGraphicsItem *item : m_view->networkScene()->selectedItems()) {
        if (auto *node = dynamic_cast<NetworkNode *>(item))
            result.append(node);
    }
    return result;
}

void TopologyMapDialog::layoutGraph()
{
    // Круги (один круг на сеть) или кольца (6 углов без востока и запада); разброс - множитель.
    static const QList<int> slotAngles = {45, 90, 135, 225, 270, 315};
    constexpr double ringBase = 190.0;
    constexpr double ringStep = 80.0;
    constexpr double pi = 3.14159265358979323846;
    NetworkScene *scene = m_view->networkScene();
    QList<NetworkNode *> networks;
    QList<NetworkNode *> routers;
    QList<NetworkNode *> locals;
    QList<NetworkNode *> hosts;
    for (NetworkNode *node : std::as_const(scene->nodes)) {
        if (node->nodeType == QLatin1String("network"))
            networks.append(node);
        else if (node->nodeType == QLatin1String("router") || node->nodeType == QLatin1String("unknown"))
            routers.append(node);
        else if (node->nodeType == QLatin1String("local"))
            locals.append(node);
        else if (node->nodeType == QLatin1String("host"))
            hosts.append(node);
    }
    // Порядок узлов сцены - порядок появления (словарь Python); здесь - порядок добавления на сцену.
    auto byZ = [](NetworkNode *a, NetworkNode *b) { return a->creationIndex < b->creationIndex; };
    std::sort(networks.begin(), networks.end(), byZ);
    std::sort(routers.begin(), routers.end(), byZ);
    if (m_mergeUnknown->isChecked()) {
        // Группа молчащих хопов занимает одно место в слое.
        QSet<NetworkNode *> hidden;
        for (const QList<NetworkNode *> &members : unknownGroups())
            hidden.unite(QSet<NetworkNode *>(members.begin() + 1, members.end()));
        routers.removeIf([&hidden](NetworkNode *node) { return hidden.contains(node); });
    }
    std::sort(locals.begin(), locals.end(), byZ);
    std::sort(hosts.begin(), hosts.end(), byZ);
    QList<QPair<QString, QList<NetworkNode *>>> hostsByNetwork;
    QList<NetworkNode *> orphans;
    for (NetworkNode *host : std::as_const(hosts)) {
        const QString network = m_hostNetwork.value(host->ip);
        if (network.isEmpty()) {
            orphans.append(host);
            continue;
        }
        auto it = std::find_if(hostsByNetwork.begin(), hostsByNetwork.end(), [&](const auto &entry) { return entry.first == network; });
        if (it == hostsByNetwork.end())
            hostsByNetwork.append({network, {host}});
        else
            it->second.append(host);
    }
    const bool circles = m_layoutCombo->currentData().toString() != QLatin1String("rings");
    const double spread = std::clamp(m_spreadSlider->value(), 40, 150) / 100.0;
    auto circleRadius = [spread, pi](int count) {
        return count <= 0 ? 0.0 : std::max(160.0, count * 180.0 / (2 * pi)) * spread;
    };
    auto ringsOuter = [spread](int count) {
        if (count <= 0)
            return 0.0;
        const int rings = (count + int(slotAngles.size()) - 1) / int(slotAngles.size());
        return (ringBase + (rings - 1) * ringStep) * spread;
    };
    // Круг - одна окружность на сеть; большая сеть - несколько концентрических: иначе радиус
    // растёт с числом хостов, и сеть на сотню адресов раздувает всю карту.
    constexpr int singleCircleMax = 40;
    auto circleRings = [pi](int count) {
        QList<int> rings;  // хостов на окружности, изнутри наружу
        if (count <= singleCircleMax) {
            if (count > 0)
                rings << count;
            return rings;
        }
        for (int k = 0, left = count; left > 0; ++k) {
            const int capacity = std::max(1, int(2 * pi * (400.0 + k * 110.0) / 180.0));
            rings << std::min(capacity, left);
            left -= rings.last();
        }
        return rings;
    };
    auto ringRadius = [&](int count, int ring) {
        return count <= singleCircleMax ? circleRadius(count) : (400.0 + ring * 110.0) * spread;
    };
    auto outerRadius = [&](int count) {
        if (!circles)
            return ringsOuter(count);
        const qsizetype rings = circleRings(count).size();
        return rings ? ringRadius(count, int(rings) - 1) : 0.0;
    };
    auto hostOffset = [&](int i, int count) {
        double radius;
        double angle;
        if (circles) {
            const QList<int> rings = circleRings(count);
            int ring = 0;
            int index = i;
            while (ring + 1 < rings.size() && index >= rings.at(ring)) {
                index -= rings.at(ring);
                ++ring;
            }
            radius = ringRadius(count, ring);
            angle = 2 * pi * (index + (ring % 2) * 0.5) / std::max(1, rings.at(ring));
        } else {
            const int ring = i / int(slotAngles.size());
            const int slot = i % int(slotAngles.size());
            radius = (ringBase + ring * ringStep) * spread;
            angle = slotAngles.at(slot) * pi / 180.0;
        }
        return QPointF(std::cos(angle) * radius, std::sin(angle) * radius);
    };
    // Сети - строками по три, место каждой - по её собственному радиусу.
    QHash<QString, double> radiusOf;
    for (const auto &entry : std::as_const(hostsByNetwork))
        radiusOf.insert(entry.first, outerRadius(int(entry.second.size())));
    struct NetworkRow {
        QList<NetworkNode *> nodes;
        double width = 0;
        double maxRadius = 0;
    };
    QList<NetworkRow> networkRows;
    for (int i = 0; i < networks.size(); ++i) {
        if (i % 3 == 0)
            networkRows.append(NetworkRow());
        const double radius = std::max(80.0, radiusOf.value(networks.at(i)->nodeId));
        networkRows.last().nodes.append(networks.at(i));
        networkRows.last().width += 2 * radius + 210;
        networkRows.last().maxRadius = std::max(networkRows.last().maxRadius, radius);
    }
    scene->setEdgeUpdatesSuspended(true);
    // Сверху вниз: этот компьютер, маршрутизаторы и молчащие хопы слоями по числу
    // переходов от него, затем сети с хостами. Линии трасс идут сверху вниз.
    constexpr double layerStep = 110.0;
    constexpr double layerRowStep = 84.0;
    constexpr double layerColumn = 200.0;
    constexpr int layerWidth = 6;
    constexpr double centerX = 0.0;
    for (int i = 0; i < locals.size(); ++i)
        locals.at(i)->setPos(centerX + i * 190 - (locals.size() - 1) * 95, 0);
    // Слой - кратчайшее число переходов по связям трасс (направленным от этого компьютера).
    QHash<QString, int> depth;
    QList<NetworkNode *> queue;
    QSet<NetworkNode *> placed;
    for (NetworkNode *local : std::as_const(locals)) {
        depth.insert(local->nodeId, 0);
        queue.append(local);
        placed.insert(local);
    }
    for (qsizetype head = 0; head < queue.size(); ++head) {
        NetworkNode *current = queue.at(head);
        const int next = depth.value(current->nodeId) + 1;
        for (NetworkEdge *edge : scene->incident.value(current->nodeId)) {
            NetworkNode *target = edge->target;
            if (edge->kind == QLatin1String("group") || edge->source != current || depth.contains(target->nodeId)
                || (target->nodeType != QLatin1String("router") && target->nodeType != QLatin1String("unknown")))
                continue;
            depth.insert(target->nodeId, next);
            queue.append(target);
        }
    }
    int deepest = 0;
    for (NetworkNode *router : std::as_const(routers))
        deepest = std::max(deepest, depth.value(router->nodeId, 0));
    QMap<int, QList<NetworkNode *>> layers;
    for (NetworkNode *router : std::as_const(routers))
        layers[depth.value(router->nodeId, deepest + 1)].append(router);
    // В слое - по средней позиции предшественников (меньше пересечений), затем по появлению.
    double layerY = 0;
    for (auto it = layers.begin(); it != layers.end(); ++it) {
        QList<NetworkNode *> &layer = it.value();
        QHash<NetworkNode *, double> barycenter;
        for (NetworkNode *node : std::as_const(layer)) {
            double sum = 0;
            int count = 0;
            for (NetworkEdge *edge : scene->incident.value(node->nodeId)) {
                if (edge->target == node && edge->kind != QLatin1String("group") && placed.contains(edge->source)) {
                    sum += edge->source->pos().x();
                    ++count;
                }
            }
            barycenter.insert(node, count ? sum / count : centerX);
        }
        std::stable_sort(layer.begin(), layer.end(), [&barycenter](NetworkNode *a, NetworkNode *b) {
            return barycenter.value(a) < barycenter.value(b);
        });
        const int rows = int(layer.size() + layerWidth - 1) / layerWidth;
        for (int row = 0; row < rows; ++row) {
            const int first = row * layerWidth;
            const int count = std::min<int>(layerWidth, int(layer.size()) - first);
            for (int i = 0; i < count; ++i)
                layer.at(first + i)->setPos(centerX + (i - (count - 1) / 2.0) * layerColumn, layerY + layerStep + row * layerRowStep);
        }
        layerY += layerStep + (rows - 1) * layerRowStep;
        placed.unite(QSet<NetworkNode *>(layer.begin(), layer.end()));
    }
    double rowY = layerY + 140;
    for (const NetworkRow &row : std::as_const(networkRows)) {
        const double y = rowY + row.maxRadius;
        double x = centerX - row.width / 2;
        for (NetworkNode *node : row.nodes) {
            const double radius = std::max(80.0, radiusOf.value(node->nodeId));
            node->setPos(x + radius + 105, y);
            x += 2 * radius + 210;
        }
        rowY = y + row.maxRadius + 150;
    }
    for (const auto &[networkName, hostNodes] : std::as_const(hostsByNetwork)) {
        NetworkNode *networkNode = scene->nodes.value(networkName);
        if (!networkNode)
            continue;
        const QPointF center = networkNode->scenePos();
        const int count = int(hostNodes.size());
        for (int i = 0; i < count; ++i)
            hostNodes.at(i)->setPos(center + hostOffset(i, count));
    }
    // Хосты вне сканированных сетей (конечные хопы) - строками под сетями.
    const double orphanY0 = networks.isEmpty() ? layerY + layerStep : rowY;
    for (int i = 0; i < orphans.size(); ++i)
        orphans.at(i)->setPos(centerX + ((i % 8) - (std::min<qsizetype>(8, orphans.size()) - 1) / 2.0) * 175, (i / 8) * 82 + orphanY0);
    scene->setEdgeUpdatesSuspended(false);
    rebuildUnknownNodes();
    scene->setSceneRect(scene->itemsBoundingRect().adjusted(-300, -300, 300, 300));
}

void TopologyMapDialog::resetMap()
{
    // Стандартная раскладка и вписать в окно; ручные перемещения теряются, данные остаются.
    layoutGraph();
    fitView();
    renderStatus(QStringLiteral("Карта разложена по стандартной раскладке."));
}

void TopologyMapDialog::fitView()
{
    m_view->fitView();
}

void TopologyMapDialog::findNode()
{
    const QString query = m_search->text().trimmed().toLower();
    if (query.isEmpty())
        return;
    NetworkScene *scene = m_view->networkScene();
    QList<NetworkNode *> ordered(scene->nodes.begin(), scene->nodes.end());
    std::sort(ordered.begin(), ordered.end(), [](NetworkNode *a, NetworkNode *b) { return a->creationIndex < b->creationIndex; });
    for (NetworkNode *node : std::as_const(ordered)) {
        if (node->nodeId.toLower().contains(query) || node->name.toLower().contains(query)) {
            scene->clearSelection();
            node->setSelected(true);
            m_view->centerOn(node);
            return;
        }
    }
    renderStatus(QStringLiteral("Не найдено: %1").arg(query));
}

void TopologyMapDialog::showGraphMenu(const QPoint &pos)
{
    // Правый клик: свойства узла, удаление выделенного. Узел вне выделения выделяется один.
    QGraphicsItem *item = m_view->itemAt(pos);
    NetworkNode *node = nullptr;
    for (; item; item = item->parentItem()) {
        if ((node = dynamic_cast<NetworkNode *>(item)))
            break;
    }
    if (!node)
        return;
    NetworkScene *scene = m_view->networkScene();
    if (!node->isSelected()) {
        scene->clearSelection();
        node->setSelected(true);
    }
    QList<NetworkNode *> targets = selectedNodes();
    if (!targets.contains(node))
        targets = {node};
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    QAction *rename = nullptr;
    if (targets.size() == 1) {
        node = targets.first();
        if (node->nodeType == QLatin1String("host") || node->nodeType == QLatin1String("router"))
            rename = menu.addAction(QStringLiteral("Свойства устройства…"));
        else if (node->nodeType == QLatin1String("network"))
            rename = menu.addAction(QStringLiteral("Свойства Подсети…"));
    }
    QList<NetworkNode *> deletable;
    for (NetworkNode *target : std::as_const(targets)) {
        if (target->nodeType != QLatin1String("local"))
            deletable.append(target);
    }
    QAction *remove = nullptr;
    if (!deletable.isEmpty()) {
        menu.addSeparator();
        remove = menu.addAction(deletable.size() == 1 && deletable.first() == targets.first()
                                    ? QStringLiteral("Удалить")
                                    : QStringLiteral("Удалить выделенное (%1)").arg(deletable.size()));
        remove->setToolTip(QStringLiteral("Убрать узел(-ы) с карты после подтверждения. Узел «Этот компьютер» не удаляется."));
    }
    if (!rename && !remove)
        return;
    QAction *chosen = menu.exec(m_view->mapToGlobal(pos));
    if (!chosen)
        return;
    if (chosen == rename)
        nodeProperties(node);
    else if (chosen == remove)
        deleteNodes(deletable);
}

void TopologyMapDialog::nodeProperties(NetworkNode *node)
{
    // Подпись и досканирование подсети в одном окне; «Применить» не закрывает окно.
    const QString nodeType = node->nodeType;
    const bool isNetwork = nodeType == QLatin1String("network");
    QString scanTarget;
    if (nodeType == QLatin1String("router")) {
        if (const std::optional<Cidr> cidr = parseCidr(node->nodeId + QStringLiteral("/24")))
            scanTarget = cidr->toString();
    } else if (isNetwork) {
        if (const std::optional<Cidr> cidr = parseCidr(node->nodeId))
            scanTarget = cidr->toString();
    }
    QString currentCidr = isNetwork ? node->nodeId : scanTarget;
    QString nodeId = node->nodeId;

    QDialog dialog(this);
    dialog.setWindowTitle(nodeType == QLatin1String("network") ? QStringLiteral("Свойства Подсети")
                          : (nodeType == QLatin1String("host") || nodeType == QLatin1String("router"))
                              ? QStringLiteral("Свойства устройства")
                              : QStringLiteral("Свойства узла"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    QLineEdit *cidrEdit = nullptr;
    QCheckBox *scanCheck = nullptr;
    if (isNetwork) {
        cidrEdit = new QLineEdit(currentCidr);
        cidrEdit->setToolTip(QStringLiteral(
            "Адрес подсети (CIDR, размер на выбор): например 192.168.250.0/24, /25 для половины, /23 для двойной. "
            "Изменение переносит подпись и досканирует новую подсеть."));
        form->addRow(QStringLiteral("Подсеть (CIDR):"), cidrEdit);
    } else if (!scanTarget.isEmpty()) {
        scanCheck = new QCheckBox(QStringLiteral("Досканировать подсети %1").arg(scanTarget));
        scanCheck->setToolTip(QStringLiteral("Запустить досканирование этой подсети при нажатии «Применить» (одна подсеть за раз)."));
        form->addRow(QString(), scanCheck);
    }
    auto *nameEdit = new QLineEdit(node->name);
    nameEdit->setPlaceholderText(QStringLiteral("Пусто - вернуть автоматическую подпись"));
    nameEdit->selectAll();
    form->addRow(QStringLiteral("Подпись на карте:"), nameEdit);
    layout->addLayout(form);
    if (isNetwork) {
        auto *hint = new QLabel(QStringLiteral("Изменение CIDR переносит подпись на новую подсеть."));
        hint->setWordWrap(true);
        layout->addWidget(hint);
    }
    // Кнопки вручную: нужен порядок [Применить][Закрыть] на всех платформах.
    auto *buttonsRow = new QHBoxLayout;
    buttonsRow->addStretch(1);
    auto *applyButton = new QPushButton(QStringLiteral("Применить"));
    applyButton->setToolTip(QStringLiteral("Сохранить изменения, не закрывая окно."));
    auto *closeButton = new QPushButton(QStringLiteral("Закрыть"));
    closeButton->setToolTip(QStringLiteral("Закрыть окно без сохранения."));
    buttonsRow->addWidget(applyButton);
    buttonsRow->addWidget(closeButton);
    closeButton->setDefault(true);
    layout->addLayout(buttonsRow);
    connect(applyButton, &QPushButton::clicked, &dialog, [&] {
        NetworkScene *scene = m_view->networkScene();
        NetworkNode *target = scene->nodes.value(nodeId);
        if (!target)
            return;
        if (cidrEdit) {
            const QStringList networks = parseNetworks(cidrEdit->text());
            if (networks.size() != 1) {
                QMessageBox::warning(this, QStringLiteral("Ошибка"), QStringLiteral("Нужна ровно одна корректная IPv4 подсеть."));
                return;
            }
            const QString corrected = networks.first();
            const bool changed = corrected != currentCidr;
            if (changed) {
                // CIDR исправлен: сохранённая подпись переносится на новую подсеть.
                const QString oldName = m_nodeNames.take(currentCidr);
                if (!oldName.isEmpty())
                    m_nodeNames.insert(corrected, oldName);
                NetworkNode *oldNode = scene->nodes.value(currentCidr);
                if (oldNode && oldNode->nodeType == QLatin1String("network")) {
                    scene->renameNode(currentCidr, corrected);
                    oldNode->ip = corrected;
                    oldNode->updateLabel(oldName.isEmpty() ? oldNode->name : oldName, corrected);
                    for (auto it = m_hostNetwork.begin(); it != m_hostNetwork.end(); ++it) {
                        if (it.value() == currentCidr)
                            it.value() = corrected;
                    }
                    QStringList owners;
                    for (auto it = scene->ownerEdges.begin(); it != scene->ownerEdges.end(); ++it) {
                        if (it.key().startsWith(QStringLiteral("hypothesis:%1:").arg(currentCidr)))
                            owners.append(it.key());
                    }
                    scene->removeOwners(owners);
                    m_networkRoutes.remove(currentCidr);
                }
                if (scene->nodes.contains(corrected)) {
                    nodeId = corrected;
                    target = scene->nodes.value(corrected);
                }
            }
            // Подпись применяется, только если поле правилось: иначе текст затёр бы перенос.
            if (nameEdit->isModified())
                setNodeName(target, nameEdit->text());
            persistSettings();
            nodeSelected();
            if (changed) {
                currentCidr = corrected;
                rescanSubnet(corrected);
            }
            return;
        }
        if (nameEdit->isModified()) {
            setNodeName(target, nameEdit->text());
            persistSettings();
            nodeSelected();
        }
        if (scanCheck && scanCheck->isChecked()) {
            scanCheck->setChecked(false);
            rescanSubnet(scanTarget);
        }
    });
    connect(closeButton, &QPushButton::clicked, &dialog, &QDialog::reject);
    dialog.exec();
}

bool TopologyMapDialog::rescanSubnet(const QString &network)
{
    // Досканировать подсеть поверх текущей карты; false - занято или ошибка ввода.
    if (m_running) {
        QMessageBox::information(this, QStringLiteral("Карта сети"), QStringLiteral("Дождитесь конца сканирования."));
        return false;
    }
    QString error;
    tcpPortValues(&error);
    if (!error.isEmpty()) {
        renderStatus(QStringLiteral("Ошибка портов TCP: %1").arg(error));
        return false;
    }
    const std::optional<Cidr> cidr = parseCidr(network);
    if (!cidr)
        return false;
    m_rescanNetwork = cidr->toString();
    const auto [text, changed] = updateSubnetsText(m_subnets->toPlainText(), m_rescanNetwork);
    if (changed)
        m_subnets->setPlainText(text);
    persistSettings();
    setupRunState();
    startEngine({m_rescanNetwork}, parseNetworks(m_subnets->toPlainText()));
    renderStatus(QStringLiteral("Досканирование %1…").arg(m_rescanNetwork));
    return true;
}

void TopologyMapDialog::deleteSelected()
{
    deleteNodes(selectedNodes());
}

void TopologyMapDialog::deleteNodes(QList<NetworkNode *> nodes, bool confirm)
{
    // Удаление с подтверждением; маршрутизаторы и подсети - с предупреждением о последствиях.
    if (nodes.isEmpty())
        return;
    if (m_running) {
        QMessageBox::information(this, QStringLiteral("Карта сети"), QStringLiteral("Дождитесь конца сканирования."));
        return;
    }
    nodes.removeIf([](NetworkNode *node) { return node->nodeType == QLatin1String("local"); });
    if (nodes.isEmpty())
        return;
    NetworkScene *scene = m_view->networkScene();
    QList<NetworkNode *> routers;
    QList<NetworkNode *> networks;
    for (NetworkNode *node : std::as_const(nodes)) {
        if (node->nodeType == QLatin1String("router"))
            routers.append(node);
        else if (node->nodeType == QLatin1String("network"))
            networks.append(node);
    }
    QHash<QString, QStringList> networkHosts;
    int hostsTotal = 0;
    for (NetworkNode *networkNode : std::as_const(networks)) {
        QStringList hosts;
        for (auto it = m_hostNetwork.begin(); it != m_hostNetwork.end(); ++it) {
            if (it.value() == networkNode->nodeId)
                hosts.append(it.key());
        }
        hostsTotal += int(hosts.size());
        networkHosts.insert(networkNode->nodeId, hosts);
    }
    bool removeHosts = false;
    if (confirm) {
        QString header;
        if (nodes.size() == 1) {
            NetworkNode *node = nodes.first();
            if (node->nodeType == QLatin1String("network"))
                header = QStringLiteral("Удалить подсеть %1 с карты?").arg(node->nodeId);
            else if (node->nodeType == QLatin1String("router"))
                header = QStringLiteral("Удалить маршрутизатор %1 с карты?").arg(node->ip);
            else if (node->nodeType == QLatin1String("unknown"))
                header = QStringLiteral("Удалить узел «Без ответа» с карты?");
            else
                header = QStringLiteral("Удалить хост %1 с карты?").arg(node->ip);
        } else {
            header = QStringLiteral("Удалить выделенные узлы (%1) с карты?").arg(nodes.size());
        }
        QStringList lines = {header};
        if (!routers.isEmpty())
            lines.append(QStringLiteral("Маршрутизатор - транзитный узел: вместе с ним с карты пропадут построенные через него "
                                        "маршруты. При повторном сканировании узел появится снова."));
        if (!networks.isEmpty())
            lines.append(QStringLiteral("Подсеть удаляется вместе со связями: её хосты останутся на карте, но потеряют связь со "
                                        "своей сетью."));
        QMessageBox box(QMessageBox::Question, QStringLiteral("Удаление узлов"), lines.join(QStringLiteral("\n\n")),
                        QMessageBox::NoButton, this);
        QPushButton *confirmButton = box.addButton(QStringLiteral("Удалить"), QMessageBox::AcceptRole);
        box.addButton(QStringLiteral("Отмена"), QMessageBox::RejectRole);
        QCheckBox *removeHostsCheck = nullptr;
        if (!networks.isEmpty() && hostsTotal) {
            removeHostsCheck = new QCheckBox(QStringLiteral("Также удалить хосты подсетей (%1)").arg(hostsTotal));
            removeHostsCheck->setToolTip(QStringLiteral("Иначе хосты подсети останутся на карте без связи с сетью."));
            box.setCheckBox(removeHostsCheck);
        }
        box.setDefaultButton(confirmButton);
        box.exec();
        if (box.clickedButton() != confirmButton)
            return;
        removeHosts = removeHostsCheck && removeHostsCheck->isChecked();
    }
    QSet<QString> removed;
    for (NetworkNode *node : std::as_const(nodes))
        removed.insert(node->nodeId);
    if (removeHosts) {
        for (const QStringList &hosts : std::as_const(networkHosts)) {
            for (const QString &ip : hosts) {
                if (scene->nodes.contains(ip))
                    removed.insert(ip);
            }
        }
    }
    const int count = int(removed.size());
    invalidateJobs();
    removeDataNodes(removed);
    scene->clearSelection();
    scene->clearHighlights();
    scene->updateEdges();
    nodeSelected();
    refreshRetraceButton();
    renderStatus(QStringLiteral("Удалено узлов: %1.").arg(count));
}

void TopologyMapDialog::removeDataNodes(const QSet<QString> &removed)
{
    // Данные скана удалённых узлов чистятся, иначе «Объединить неизвестные» и ресканы
    // вернули бы их. Сохранённые подписи остаются.
    NetworkScene *scene = m_view->networkScene();
    QStringList affected;
    for (auto it = m_routes.begin(); it != m_routes.end(); ++it) {
        const QJsonArray hops = it.value().value(QStringLiteral("hops")).toArray();
        bool hit = removed.contains(it.key());
        for (int i = 0; i < hops.size() && !hit; ++i) {
            const QJsonObject hop = hops.at(i).toObject();
            hit = removed.contains(jsonString(hop, QStringLiteral("ip"))) || removed.contains(hopNodeId(it.key(), hop, i));
        }
        if (hit)
            affected.append(it.key());
    }
    for (const QString &destination : std::as_const(affected)) {
        scene->removeOwners({QStringLiteral("route:") + destination});
        m_routes.remove(destination);
        m_routeSource.remove(destination);
    }
    for (const QString &network : m_networkRoutes.keys()) {
        const QJsonArray hops = m_networkRoutes.value(network).value(QStringLiteral("hops")).toArray();
        bool hit = removed.contains(network);
        for (const QJsonValue &hop : hops)
            hit = hit || removed.contains(jsonString(hop.toObject(), QStringLiteral("ip")));
        if (!hit)
            continue;
        QStringList owners;
        for (auto it = scene->ownerEdges.begin(); it != scene->ownerEdges.end(); ++it) {
            if (it.key().startsWith(QStringLiteral("hypothesis:%1:").arg(network)))
                owners.append(it.key());
        }
        scene->removeOwners(owners);
        m_networkRoutes.remove(network);
    }
    for (const QString &key : removed) {
        scene->removeOwners({QStringLiteral("hypothesis:%1:%2").arg(m_hostNetwork.value(key), key)});
        m_hostNetwork.remove(key);
        m_hostnames.remove(key);
        m_probes.remove(key);
        m_devices.remove(key);
        m_bareDevices.remove(key);
    }
    for (auto it = m_hostNetwork.begin(); it != m_hostNetwork.end();) {
        if (removed.contains(it.value()))
            it = m_hostNetwork.erase(it);
        else
            ++it;
    }
    scene->removeNodes(removed);
}

void TopologyMapDialog::clearGraph()
{
    if (m_running)
        stopScan();
    invalidateJobs();
    m_rescanNetwork.clear();
    m_probes.clear();
    m_devices.clear();
    m_bareDevices.clear();
    m_hostNetwork.clear();
    m_hostnames.clear();
    m_routes.clear();
    m_networkRoutes.clear();
    m_routeSource.clear();
    m_view->networkScene()->clearGraph();
    m_info->clear();
    m_phaseDone = m_phaseTotal = m_routesDone = m_routesTotal = 0;
    refreshRetraceButton();
    renderStatus(ReadyText);
}

void TopologyMapDialog::closeEvent(QCloseEvent *event)
{
    m_closed = true;
    invalidateJobs();
    persistSettings();
    if (m_running)
        stopScan();
    m_clock->stop();
    QDialog::closeEvent(event);
}

std::tuple<QStringList, QString, QStringList> TopologyMapDialog::chainForHost(const QString &ip) const
{
    // Полная цепочка [этот компьютер, ...хопы, хост], источник и цепочка хопов.
    QStringList chain;
    if (m_routes.contains(ip)) {
        chain = chainIds(ip, m_routes.value(ip).value(QStringLiteral("hops")).toArray());
    } else {
        const QString network = m_hostNetwork.value(ip);
        const QJsonObject info = network.isEmpty() ? QJsonObject() : m_networkRoutes.value(network);
        const QJsonArray prefix = info.value(QStringLiteral("prefix")).toArray();
        const bool direct = info.value(QStringLiteral("result")).toObject().value(QStringLiteral("reason")).toString()
                            == QLatin1String("direct");
        if (prefix.isEmpty() && !direct)
            return {{}, {}, {}};
        for (const QJsonValue &value : prefix)
            chain.append(value.toString());
    }
    const QString src = m_routeSource.value(ip);
    if (src.isEmpty()) {
        QStringList full = chain;
        if (!chain.isEmpty() && chain.last() != ip)
            full.append(ip);
        return {full, {}, chain};
    }
    QStringList full = QStringList{src} + chain;
    if (chain.isEmpty() || chain.last() != ip)
        full.append(ip);  // прямой сосед: путь только [этот компьютер, хост]
    return {full, src, chain};
}

QStringList TopologyMapDialog::routePrefixTo(const QString &routerIp) const
{
    // Путь [этот компьютер, ...узлы до маршрутизатора] из первого маршрута, где он есть.
    for (auto it = m_routes.begin(); it != m_routes.end(); ++it) {
        const QJsonArray hops = it.value().value(QStringLiteral("hops")).toArray();
        QStringList chain;
        bool found = false;
        for (int i = 0; i < hops.size(); ++i) {
            const QJsonObject hop = hops.at(i).toObject();
            chain.append(hopNodeId(it.key(), hop, i));
            if (jsonString(hop, QStringLiteral("ip")) == routerIp) {
                found = true;
                break;
            }
        }
        if (found) {
            const QString src = m_routeSource.value(it.key());
            if (src.isEmpty())
                continue;
            return QStringList{src} + chain;
        }
    }
    auto prefixOf = [](const QJsonObject &info) {
        QStringList prefix;
        for (const QJsonValue &value : info.value(QStringLiteral("prefix")).toArray())
            prefix.append(value.toString());
        return prefix;
    };
    for (const QJsonObject &info : m_networkRoutes) {
        if (info.value(QStringLiteral("representative")).toString() == routerIp) {
            const QString src = info.value(QStringLiteral("src")).toString();
            if (!src.isEmpty())
                return QStringList{src} + prefixOf(info) + QStringList{routerIp};
        }
    }
    for (const QJsonObject &info : m_networkRoutes) {
        const QStringList chain = prefixOf(info);
        if (chain.contains(routerIp)) {
            const QString src = info.value(QStringLiteral("src")).toString();
            if (src.isEmpty())
                continue;
            return QStringList{src} + chain.mid(0, chain.indexOf(routerIp) + 1);
        }
    }
    return {};
}

int TopologyMapDialog::highlightPathTo(NetworkNode *node)
{
    // Путь от этого компьютера до выделенного узла; без данных - примыкающие связи.
    NetworkScene *scene = m_view->networkScene();
    scene->clearHighlights();
    QStringList nodeIds = {node->nodeId};
    QList<QPair<QString, QString>> pairs;
    auto addPath = [&](const QStringList &path) {
        nodeIds << path;
        for (int i = 0; i + 1 < path.size(); ++i)
            pairs.append({path.at(i), path.at(i + 1)});
    };
    auto addIncident = [&] {
        for (NetworkEdge *edge : std::as_const(scene->edges)) {
            if (edge->source == node || edge->target == node) {
                pairs.append({edge->source->nodeId, edge->target->nodeId});
                nodeIds << edge->source->nodeId << edge->target->nodeId;
            }
        }
    };
    if (node->nodeType == QLatin1String("host")) {
        const auto [full, src, chain] = chainForHost(node->ip);
        const QString hostNetwork = m_hostNetwork.value(node->ip);
        if (!full.isEmpty() && !m_routes.contains(node->ip) && !hostNetwork.isEmpty()) {
            // Путь по гипотезе сети: префикс, узел сети, хост.
            QStringList path = full.mid(0, full.size() - 1);
            path << hostNetwork << node->ip;
            addPath(path);
        } else if (!full.isEmpty()) {
            addPath(full);
        } else {
            addPath(chain);
            const QString network = m_hostNetwork.value(node->ip);
            if (!network.isEmpty()) {
                nodeIds.append(network);
                pairs.append({network, node->nodeId});
            }
        }
    } else if (node->nodeType == QLatin1String("network")) {
        QString representative = m_networkRoutes.value(node->nodeId).value(QStringLiteral("representative")).toString();
        if (representative.isEmpty()) {
            for (auto it = m_hostNetwork.begin(); it != m_hostNetwork.end(); ++it) {
                if (it.value() == node->nodeId && m_routes.contains(it.key())) {
                    representative = it.key();
                    break;
                }
            }
        }
        if (!representative.isEmpty()) {
            const auto [full, src, chain] = chainForHost(representative);
            if (!full.isEmpty())
                addPath(full);
        }
        nodeIds.append(node->nodeId);
        addIncident();
    } else if (node->nodeType == QLatin1String("router")) {
        const QStringList prefix = routePrefixTo(node->ip);
        if (!prefix.isEmpty())
            addPath(prefix);
        else
            addIncident();
    } else {
        addIncident();
    }
    for (const QString &id : QStringList(nodeIds)) {
        if (m_unknownShownAs.contains(id))
            nodeIds.append(m_unknownShownAs.value(id));
    }
    return scene->highlightPath(nodeIds, pairs);
}

void TopologyMapDialog::refreshRetraceButton()
{
    // Активна только на единственном выделенном хосте или маршрутизаторе.
    if (!m_traceId.isEmpty() || m_running) {
        m_retraceButton->setEnabled(false);
        return;
    }
    const QList<NetworkNode *> selected = selectedNodes();
    m_retraceButton->setEnabled(selected.size() == 1 && (selected.first()->nodeType == QLatin1String("host")
                                                         || selected.first()->nodeType == QLatin1String("router")));
}

namespace {

QString hopLine(const QJsonObject &hop, int index)
{
    const QString ip = jsonString(hop, QStringLiteral("ip"));
    const QString hostname = jsonString(hop, QStringLiteral("hostname"));
    const QString number = QStringLiteral("%1").arg(index, 2);
    if (ip.isEmpty()) {
        const int hopNumber = hop.value(QStringLiteral("hop")).toInt();
        return QStringLiteral("%1. * (без ответа, TTL %2)").arg(number).arg(hopNumber ? hopNumber : index);
    }
    if (!hostname.isEmpty())
        return QStringLiteral("%1. %2 (%3)").arg(number, hostname, ip);
    return QStringLiteral("%1. %2").arg(number, ip);
}

QString pyBool(bool value)
{
    return value ? QStringLiteral("True") : QStringLiteral("False");
}

} // namespace

void TopologyMapDialog::nodeSelected()
{
    NetworkScene *scene = m_view->networkScene();
    const QList<QGraphicsItem *> selected = scene->selectedItems();
    if (selected.isEmpty()) {
        m_info->clear();
        scene->clearHighlights();
        refreshRetraceButton();
        return;
    }
    const QList<NetworkNode *> nodes = selectedNodes();
    if (nodes.size() > 1) {
        // Несколько узлов: сводка вместо сведений, подсветка пути снята.
        scene->clearHighlights();
        static const QHash<QString, QString> typeNames = {
            {QStringLiteral("network"), QStringLiteral("сетей")}, {QStringLiteral("router"), QStringLiteral("маршрутизаторов")},
            {QStringLiteral("host"), QStringLiteral("хостов")},   {QStringLiteral("local"), QStringLiteral("локальных")},
            {QStringLiteral("unknown"), QStringLiteral("без ответа")},
        };
        QStringList order;
        QHash<QString, int> counts;
        for (NetworkNode *node : nodes) {
            if (!counts.contains(node->nodeType))
                order.append(node->nodeType);
            ++counts[node->nodeType];
        }
        QStringList lines = {QStringLiteral("Выделено узлов: %1").arg(nodes.size())};
        for (const QString &key : std::as_const(order))
            lines.append(QStringLiteral("  %1: %2").arg(typeNames.value(key, key)).arg(counts.value(key)));
        lines << QString() << QStringLiteral("Удалить выделенное - правый клик или клавиша Delete.");
        m_info->setPlainText(lines.join(QLatin1Char('\n')));
        refreshRetraceButton();
        return;
    }
    if (nodes.isEmpty())
        return;
    NetworkNode *node = nodes.first();
    const int lit = highlightPathTo(node);
    static const QHash<QString, QString> roleNames = {
        {QStringLiteral("network"), QStringLiteral("Сеть")}, {QStringLiteral("router"), QStringLiteral("Маршрутизатор")},
        {QStringLiteral("host"), QStringLiteral("Хост")},    {QStringLiteral("local"), QStringLiteral("Этот компьютер")},
        {QStringLiteral("unknown"), QStringLiteral("Без ответа")},
    };
    QStringList lines = {QStringLiteral("Роль на карте: %1").arg(roleNames.value(node->nodeType, node->nodeType)),
                         QStringLiteral("Имя: %1").arg(node->name), QStringLiteral("IP: %1").arg(node->ip)};
    if (QStringList{QStringLiteral("host"), QStringLiteral("router"), QStringLiteral("local")}.contains(node->nodeType)) {
        const QJsonObject dev = device(node->ip);
        lines.append(QStringLiteral("Тип оборудования: %1").arg(dev.isEmpty() ? UnknownType : dev.value(QStringLiteral("type")).toString()));
        const QString reason = dev.value(QStringLiteral("reason")).toString();
        if (!reason.isEmpty())
            lines.append(QStringLiteral("Основание: %1").arg(reason));
        const QString mac = dev.value(QStringLiteral("mac")).toString();
        if (!mac.isEmpty())
            lines.append(QStringLiteral("MAC: %1").arg(mac));
        if (dev.value(QStringLiteral("ttl")).isDouble())
            lines.append(QStringLiteral("TTL ответа: %1").arg(dev.value(QStringLiteral("ttl")).toInt()));
        QStringList ports;
        for (const QJsonValue &port : dev.value(QStringLiteral("open_ports")).toArray())
            ports.append(QString::number(port.toInt()));
        if (!ports.isEmpty())
            lines.append(QStringLiteral("Открытые TCP-порты: ") + ports.join(QStringLiteral(", ")));
    }
    if (lit)
        lines.append(QStringLiteral("Путь подсвечен: ребер %1").arg(lit));
    if (node->nodeType == QLatin1String("host")) {
        const QString network = m_hostNetwork.value(node->ip);
        if (!network.isEmpty())
            lines.append(QStringLiteral("Сеть: %1").arg(network));
        if (m_routes.contains(node->ip)) {
            const QJsonArray hops = m_routes.value(node->ip).value(QStringLiteral("hops")).toArray();
            lines << QString() << QStringLiteral("Маршрут (персональный):");
            const QString src = m_routeSource.value(node->ip);
            if (!src.isEmpty())
                lines.append(QStringLiteral(" 0. Этот компьютер (%1)").arg(src));
            for (int i = 0; i < hops.size(); ++i)
                lines.append(hopLine(hops.at(i).toObject(), i + 1));
            const QStringList chain = chainIds(node->ip, hops);
            if (!chain.isEmpty() && chain.last() != node->ip) {
                lines.append(QStringLiteral("Дальше %1 маршрут неизвестен,").arg(hopDisplay(chain.last())));
                lines.append(QStringLiteral("адрес обнаружен отдельной пробой."));
            }
        } else if (!network.isEmpty() && m_networkRoutes.contains(network)) {
            const QJsonObject info = m_networkRoutes.value(network);
            const QString representative = info.value(QStringLiteral("representative")).toString();
            lines << QString() << QStringLiteral("Гипотеза общего префикса, представитель %1):").arg(representative);
            const QString src = m_routeSource.value(node->ip);
            if (!src.isEmpty())
                lines.append(QStringLiteral(" 0. Этот компьютер (%1)").arg(src));
            const QJsonArray hops = info.value(QStringLiteral("hops")).toArray();
            for (int i = 0; i < hops.size(); ++i)
                lines.append(hopLine(hops.at(i).toObject(), i + 1));
            const QJsonArray prefix = info.value(QStringLiteral("prefix")).toArray();
            if (!prefix.isEmpty() && prefix.last().toString() != node->ip && node->ip != representative) {
                // Общий путь не дотянулся до хоста: честно указан конец маршрута.
                lines.append(QStringLiteral("Общий маршрут заканчивается на %1,").arg(hopDisplay(prefix.last().toString())));
                lines.append(QStringLiteral("дальше путь неизвестен, адрес обнаружен отдельной пробой."));
            } else {
                lines.append(QStringLiteral("%1. %2").arg(hops.size() + 1, 2).arg(node->ip));
            }
        }
    } else if (node->nodeType == QLatin1String("router")) {
        const QStringList prefix = routePrefixTo(node->ip);
        if (!prefix.isEmpty()) {
            lines << QString() << QStringLiteral("Маршрут:") << QStringLiteral(" 0. Этот компьютер (%1)").arg(prefix.first());
            for (int i = 1; i < prefix.size(); ++i)
                lines.append(QStringLiteral("%1. %2").arg(i, 2).arg(hopDisplay(prefix.at(i))));
        }
    }
    const bool hasResult = m_routes.contains(node->ip);
    if (node->nodeType == QLatin1String("network")) {
        lines.append(QStringLiteral("CIDR - группа поиска; членство не подтверждает сетевое соединение."));
        if (m_networkRoutes.contains(node->nodeId)) {
            const QJsonObject summary = m_networkRoutes.value(node->nodeId);
            const QJsonArray attempts = summary.value(QStringLiteral("result")).toObject().value(QStringLiteral("attempts")).toArray();
            lines.append(QStringLiteral("Представителей: %1; ").arg(attempts.size())
                         + (summary.value(QStringLiteral("prefix")).toArray().isEmpty()
                                ? QStringLiteral("недостаточная выборка / частичные или разные пути")
                                : QStringLiteral("общий префикс - гипотеза")));
            for (const QJsonValue &value : attempts) {
                const QJsonObject sample = value.toObject();
                const QString source = jsonString(sample, QStringLiteral("source"));
                lines.append(QStringLiteral("%1: %2, источник %3, %4")
                                 .arg(sample.value(QStringLiteral("destination")).toString(),
                                      sample.value(QStringLiteral("method")).toString(),
                                      source.isEmpty() ? QStringLiteral("не установлен") : source,
                                      sample.value(QStringLiteral("reason")).toString()));
            }
        }
    }
    if ((node->nodeType == QLatin1String("host") || node->nodeType == QLatin1String("router")) && !hasResult)
        lines.append(QStringLiteral("Персональный путь не измерен. Доступна точная проверка маршрута."));
    if (hasResult) {
        const QJsonObject result = m_routes.value(node->ip);
        const QString source = jsonString(result, QStringLiteral("source"));
        lines << QString() << QStringLiteral("Метод: %1").arg(result.value(QStringLiteral("method")).toString())
              << QStringLiteral("Источник: %1").arg(source.isEmpty() ? QStringLiteral("не установлен") : source)
              << QStringLiteral("Завершение: %1; цель достигнута: %2")
                     .arg(result.value(QStringLiteral("reason")).toString(), pyBool(result.value(QStringLiteral("reached")).toBool()))
              << QStringLiteral("Измерение: %1").arg(result.value(QStringLiteral("measurement_id")).toString());
        const QString diagnostic = result.value(QStringLiteral("diagnostic")).toString();
        if (!diagnostic.isEmpty())
            lines.append(QStringLiteral("Диагностика утилиты: %1").arg(diagnostic));
        QJsonArray attempts = result.value(QStringLiteral("attempts")).toArray();
        if (attempts.isEmpty())
            attempts.append(result);
        for (int number = 0; number < attempts.size(); ++number) {
            const QJsonObject attempt = attempts.at(number).toObject();
            lines.append(QStringLiteral("Попытка %1: %2, %3, время %4")
                             .arg(number + 1)
                             .arg(attempt.value(QStringLiteral("reason")).toString(), attempt.value(QStringLiteral("method")).toString())
                             .arg(attempt.value(QStringLiteral("started_at")).toDouble(), 0, 'f', 3));
            const QJsonArray hops = attempt.value(QStringLiteral("hops")).toArray();
            for (int i = 0; i < hops.size(); ++i)
                lines.append(hopLine(hops.at(i).toObject(), i + 1) + QLatin1Char(' ')
                             + hops.at(i).toObject().value(QStringLiteral("terminal")).toString());
        }
    }
    for (const QJsonValue &value : m_probes.value(node->ip)) {
        const QJsonObject probe = value.toObject();
        lines.append(QStringLiteral("Проба %1/%2: %3")
                         .arg(probe.value(QStringLiteral("protocol")).toString())
                         .arg(probe.value(QStringLiteral("port")).toInt())
                         .arg(probe.value(QStringLiteral("state")).toString()));
    }
    m_info->setPlainText(lines.join(QLatin1Char('\n')));
    refreshRetraceButton();
}

} // namespace dno
