#include "ui/sftp/filepanel.h"

#include "core/coreconnection.h"
#include "ui/common/icons.h"
#include "ui/sftp/sftpdialog.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <cmath>

namespace dno {

namespace {

#ifdef Q_OS_WIN
constexpr bool WindowsPaths = true;
#else
constexpr bool WindowsPaths = false;
#endif

const QStringList ArchiveTarFormats{QStringLiteral(".tar.gz"), QStringLiteral(".tgz"), QStringLiteral(".tar"),
                                    QStringLiteral(".tar.bz2"), QStringLiteral(".tar.xz")};

QStringList localArchiveFormats()
{
    QStringList formats = ArchiveTarFormats;
    formats << QStringLiteral(".zip");
    return formats;
}

QStringList remoteArchiveFormats()
{
    QStringList formats = localArchiveFormats();
    formats << QStringLiteral(".7z") << QStringLiteral(".rar");
    return formats;
}

bool endsWithAny(const QString &name, const QStringList &suffixes)
{
    for (const QString &suffix : suffixes) {
        if (name.endsWith(suffix))
            return true;
    }
    return false;
}

bool isSeparator(QChar c)
{
    return c == QLatin1Char('/') || (WindowsPaths && c == QLatin1Char('\\'));
}

// Корень локального пути Windows: «C:\», «C:», «\\сервер\ресурс\» или «\».
QString windowsAnchor(const QString &path)
{
    if (path.size() >= 2 && isSeparator(path[0]) && isSeparator(path[1])) {
        // UNC: \\сервер\ресурс\ - две части после двойной черты.
        int first = -1;
        for (int i = 2; i < path.size(); ++i) {
            if (isSeparator(path[i])) {
                first = i;
                break;
            }
        }
        if (first < 0)
            return path;
        int second = -1;
        for (int i = first + 1; i < path.size(); ++i) {
            if (isSeparator(path[i])) {
                second = i;
                break;
            }
        }
        return second < 0 ? path + QLatin1Char('\\') : path.left(second + 1);
    }
    if (path.size() >= 2 && path[1] == QLatin1Char(':') && path[0].isLetter()) {
        if (path.size() >= 3 && isSeparator(path[2]))
            return path.left(3);
        return path.left(2);
    }
    if (!path.isEmpty() && isSeparator(path[0]))
        return path.left(1);
    return {};
}

// os.path.dirname для локальных путей.
QString localDirname(const QString &path)
{
    const QString anchor = WindowsPaths ? windowsAnchor(path) : (path.startsWith(QLatin1Char('/')) ? QStringLiteral("/") : QString());
    QString rest = path.mid(anchor.size());
    int index = -1;
    for (int i = rest.size() - 1; i >= 0; --i) {
        if (isSeparator(rest[i])) {
            index = i;
            break;
        }
    }
    QString head = index < 0 ? QString() : rest.left(index + 1);
    while (!head.isEmpty() && isSeparator(head.back()))
        head.chop(1);
    return anchor + head;
}

QString pureposix(const QString &path)
{
    if (path.isEmpty())
        return QStringLiteral(".");
    QString root;
    if (path.startsWith(QLatin1String("//")) && !path.startsWith(QLatin1String("///")))
        root = QStringLiteral("//");
    else if (path.startsWith(QLatin1Char('/')))
        root = QStringLiteral("/");
    QStringList parts;
    for (const QString &part : path.split(QLatin1Char('/'))) {
        if (!part.isEmpty() && part != QLatin1String("."))
            parts.append(part);
    }
    const QString joined = root + parts.join(QLatin1Char('/'));
    return joined.isEmpty() ? QStringLiteral(".") : joined;
}

} // namespace

QString formatFileSize(qint64 bytes)
{
    static const QStringList units{QStringLiteral("Б"), QStringLiteral("КБ"), QStringLiteral("МБ"),
                                   QStringLiteral("ГБ"), QStringLiteral("ТБ"), QStringLiteral("ПБ")};
    double size = double(bytes);
    for (int i = 0; i < units.size(); ++i) {
        if (size < 1024) {
            if (i == 0)
                return QStringLiteral("%1 %2").arg(bytes).arg(units[i]);
            if (size != std::floor(size))
                return QStringLiteral("%1 %2").arg(QString::number(size, 'f', 1), units[i]);
            return QStringLiteral("%1 %2").arg(qint64(size)).arg(units[i]);
        }
        size /= 1024;
    }
    return QStringLiteral("%1 ЭБ").arg(QString::number(size, 'f', 1));
}

QString permissionsText(qint64 mode)
{
    const QString text = QStringLiteral("0o") + QString::number(mode & 07777, 8);
    return text.right(3);
}

QString modifiedText(double mtime)
{
    if (!std::isfinite(mtime))
        return {};
    const QDateTime time = QDateTime::fromSecsSinceEpoch(qint64(std::floor(mtime)));
    return time.isValid() ? time.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")) : QString();
}

QString pythonRepr(const QString &text)
{
    QChar quote = QLatin1Char('\'');
    if (text.contains(QLatin1Char('\'')) && !text.contains(QLatin1Char('"')))
        quote = QLatin1Char('"');
    QString out(quote);
    for (const QChar c : text) {
        const ushort code = c.unicode();
        if (c == quote || c == QLatin1Char('\\')) {
            out += QLatin1Char('\\');
            out += c;
        } else if (c == QLatin1Char('\t')) {
            out += QStringLiteral("\\t");
        } else if (c == QLatin1Char('\n')) {
            out += QStringLiteral("\\n");
        } else if (c == QLatin1Char('\r')) {
            out += QStringLiteral("\\r");
        } else if (code < 0x20 || (code >= 0x7f && code <= 0xa0)) {
            out += QStringLiteral("\\x%1").arg(code, 2, 16, QLatin1Char('0'));
        } else {
            out += c;
        }
    }
    out += quote;
    return out;
}

QString validateFileName(const QString &name, bool local)
{
    if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String("..") || name.contains(QLatin1Char('/'))
        || name.contains(QChar(0)))
        return QStringLiteral("Недопустимое имя: %1").arg(pythonRepr(name));
    if (local && WindowsPaths) {
        static const QString forbidden = QStringLiteral("\\:<>\"|?*");
        bool bad = name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' '));
        for (const QChar c : name) {
            if (forbidden.contains(c) || c.unicode() < 32)
                bad = true;
        }
        // Имена устройств DOS: часть до первой точки без хвостовых пробелов.
        static const QStringList reserved = [] {
            QStringList names{QStringLiteral("CON"), QStringLiteral("PRN"), QStringLiteral("AUX"), QStringLiteral("NUL"),
                              QStringLiteral("CONIN$"), QStringLiteral("CONOUT$")};
            for (const QString &prefix : {QStringLiteral("COM"), QStringLiteral("LPT")}) {
                for (const QChar suffix : QStringLiteral("123456789\u00b9\u00b2\u00b3"))
                    names.append(prefix + suffix);
            }
            return names;
        }();
        QString stem = name.section(QLatin1Char('.'), 0, 0);
        while (stem.endsWith(QLatin1Char(' ')))
            stem.chop(1);
        if (reserved.contains(stem.toUpper()))
            bad = true;
        if (bad)
            return QStringLiteral("Имя не поддерживается в Windows: %1").arg(pythonRepr(name));
    }
    return {};
}

QString localHomePath()
{
#ifdef Q_OS_WIN
    const QString profile = qEnvironmentVariable("USERPROFILE");
    if (!profile.isEmpty())
        return profile;
    const QString drive = qEnvironmentVariable("HOMEDRIVE");
    const QString path = qEnvironmentVariable("HOMEPATH");
    if (!path.isEmpty())
        return drive + path;
#else
    const QString home = qEnvironmentVariable("HOME");
    if (!home.isEmpty())
        return home;
#endif
    return QDir::toNativeSeparators(QDir::homePath());
}

QString remoteChildPath(const QString &directory, const QString &name)
{
    const QString base = pureposix(directory);
    if (base == QLatin1String("."))
        return name;
    if (base.endsWith(QLatin1Char('/')))
        return base + name;
    return base + QLatin1Char('/') + name;
}

QString localChildPath(const QString &directory, const QString &name)
{
    if (directory.isEmpty())
        return name;
    if (isSeparator(directory.back()) || (WindowsPaths && directory.size() == 2 && directory[1] == QLatin1Char(':')))
        return directory + name;
    return directory + (WindowsPaths ? QLatin1Char('\\') : QLatin1Char('/')) + name;
}

QString posixNormPath(const QString &path)
{
    if (path.isEmpty())
        return QStringLiteral(".");
    int initial = path.startsWith(QLatin1Char('/')) ? 1 : 0;
    if (initial && path.startsWith(QLatin1String("//")) && !path.startsWith(QLatin1String("///")))
        initial = 2;
    QStringList parts;
    for (const QString &part : path.split(QLatin1Char('/'))) {
        if (part.isEmpty() || part == QLatin1String("."))
            continue;
        if (part != QLatin1String("..") || (!initial && parts.isEmpty()) || (!parts.isEmpty() && parts.last() == QLatin1String("..")))
            parts.append(part);
        else if (!parts.isEmpty())
            parts.removeLast();
    }
    const QString result = QString(initial, QLatin1Char('/')) + parts.join(QLatin1Char('/'));
    return result.isEmpty() ? QStringLiteral(".") : result;
}

QString posixParent(const QString &path)
{
    const QString pure = pureposix(path);
    if (pure == QLatin1String(".") || pure == QLatin1String("/") || pure == QLatin1String("//"))
        return pure;
    const int index = pure.lastIndexOf(QLatin1Char('/'));
    if (index < 0)
        return QStringLiteral(".");
    const QString head = pure.left(index);
    if (head.isEmpty() || head == QLatin1String("/"))
        return pure.startsWith(QLatin1String("//")) && index == 1 ? QStringLiteral("//") : QStringLiteral("/");
    return head;
}

// --- NavigationHistory ----------------------------------------------------------------

NavigationHistory::NavigationHistory(const QString &initial)
{
    if (!initial.isNull())
        navigate(initial);
}

void NavigationHistory::navigate(const QString &path)
{
    if (!m_items.isEmpty() && m_index >= 0 && m_items[m_index] == path)
        return;
    if (m_index < int(m_items.size()) - 1)
        m_items = m_items.mid(0, m_index + 1);
    m_items.append(path);
    m_index = int(m_items.size()) - 1;
}

QString NavigationHistory::back()
{
    if (!canBack())
        return {};
    --m_index;
    return m_items[m_index];
}

QString NavigationHistory::forward()
{
    if (!canForward())
        return {};
    ++m_index;
    return m_items[m_index];
}

QString NavigationHistory::current() const
{
    return m_index >= 0 && m_index < m_items.size() ? m_items[m_index] : QString();
}

QString NavigationHistory::item(int offset) const
{
    const int index = m_index + offset;
    return index >= 0 && index < m_items.size() ? m_items[index] : QString();
}

// --- NameSortProxyModel ---------------------------------------------------------------

void NameSortProxyModel::sort(int column, Qt::SortOrder order)
{
    m_order = order;
    QSortFilterProxyModel::sort(column, order);
}

bool NameSortProxyModel::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    const QAbstractItemModel *src = sourceModel();
    const QModelIndex leftName = src->index(left.row(), 0);
    const QModelIndex rightName = src->index(right.row(), 0);
    const bool leftParent = leftName.data(ParentDirRole).toBool();
    const bool rightParent = rightName.data(ParentDirRole).toBool();
    if (leftParent && !rightParent)
        return m_order == Qt::AscendingOrder;
    if (rightParent && !leftParent)
        return m_order != Qt::AscendingOrder;
    const bool leftDir = leftName.data(IsDirRole).toBool();
    const bool rightDir = rightName.data(IsDirRole).toBool();
    if (leftDir && !rightDir)
        return true;
    if (rightDir && !leftDir)
        return false;
    const int column = left.column();
    if (column == 1) {
        const QVariant ls = leftName.data(FileSizeRole);
        const QVariant rs = rightName.data(FileSizeRole);
        if (ls.isValid() && rs.isValid())
            return ls.toDouble() < rs.toDouble();
    }
    const QString l = src->index(left.row(), column).data(Qt::DisplayRole).toString().toLower();
    const QString r = src->index(right.row(), column).data(Qt::DisplayRole).toString().toLower();
    return l < r;
}

// --- BreadcrumbBar ----------------------------------------------------------------------

BreadcrumbBar::BreadcrumbBar(bool remote, QWidget *parent) : QWidget(parent), m_remote(remote)
{
    auto *outer = new QHBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(2);
    m_crumbLayout = new QHBoxLayout;
    m_crumbLayout->setContentsMargins(0, 0, 0, 0);
    m_crumbLayout->setSpacing(0);
    m_crumbWidget = new QWidget(this);
    m_crumbWidget->setLayout(m_crumbLayout);
    m_scroll = new QScrollArea(this);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setMinimumWidth(0);
    m_scroll->setWidget(m_crumbWidget);
    m_edit = new QLineEdit(this);
    m_edit->setPlaceholderText(QStringLiteral("Путь..."));
    connect(m_edit, &QLineEdit::returnPressed, this, [this] {
        const QString path = m_edit->text().trimmed();
        exitEdit();
        if (!path.isEmpty())
            emit pathRequested(path);
    });
    m_edit->installEventFilter(this);
    m_editButton = new QPushButton(QStringLiteral("✏"), this);
    m_editButton->setFixedWidth(28);
    m_editButton->setToolTip(QStringLiteral("Редактировать путь (Ctrl+L)"));
    m_editButton->setFocusPolicy(Qt::NoFocus);
    connect(m_editButton, &QPushButton::clicked, this, &BreadcrumbBar::enterEdit);
    m_scroll->setFixedHeight(m_edit->sizeHint().height() + 4);
    outer->addWidget(m_scroll, 1);
    outer->addWidget(m_edit);
    outer->addWidget(m_editButton);
    m_edit->hide();
    setPath(m_path);
}

QStringList BreadcrumbBar::parts(const QString &path) const
{
    QStringList result;
    if (m_remote || !WindowsPaths) {
        const QString pure = pureposix(path);
        if (pure == QLatin1String("."))
            return result;
        QString rest = pure;
        if (pure.startsWith(QLatin1String("//")) && !pure.startsWith(QLatin1String("///"))) {
            result << QStringLiteral("//");
            rest = pure.mid(2);
        } else if (pure.startsWith(QLatin1Char('/'))) {
            result << QStringLiteral("/");
            rest = pure.mid(1);
        }
        for (const QString &part : rest.split(QLatin1Char('/'), Qt::SkipEmptyParts))
            result << part;
        return result;
    }
    // Windows: корень «C:\» одной частью, остальные - по разделителям.
    const QString anchor = windowsAnchor(path);
    if (!anchor.isEmpty()) {
        QString normalized = anchor;
        normalized.replace(QLatin1Char('/'), QLatin1Char('\\'));
        result << normalized;
    }
    static const QRegularExpression separators(QStringLiteral("[\\\\/]"));
    for (const QString &part : path.mid(anchor.size()).split(separators, Qt::SkipEmptyParts)) {
        if (part != QLatin1String("."))
            result << part;
    }
    return result;
}

QString BreadcrumbBar::joinParts(const QStringList &parts, int upto) const
{
    const QStringList sub = parts.mid(0, upto);
    if (m_remote) {
        if (sub.isEmpty())
            return QStringLiteral("/");
        QString path;
        for (const QString &part : sub)
            path = path.isEmpty() ? part : remoteChildPath(path, part);
        return path;
    }
    if (sub.isEmpty())
        return WindowsPaths ? QStringLiteral("\\") : QStringLiteral("/");
    QString path;
    for (const QString &part : sub)
        path = path.isEmpty() ? part : localChildPath(path, part);
    return path;
}

void BreadcrumbBar::setPath(const QString &path)
{
    m_path = path;
    m_edit->setText(path);
    rebuild();
}

void BreadcrumbBar::rebuild()
{
    while (m_crumbLayout->count()) {
        QLayoutItem *item = m_crumbLayout->takeAt(0);
        if (QWidget *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
    const QStringList segments = parts(m_path);
    if (segments.isEmpty()) {
        m_crumbLayout->addWidget(makeCrumb(QStringLiteral("/"), QStringLiteral("/")));
        m_crumbLayout->addStretch(1);
        return;
    }
    const QString sep = WindowsPaths && !m_remote ? QStringLiteral("\\") : QStringLiteral("/");
    for (int i = 0; i < segments.size(); ++i) {
        const QString &part = segments[i];
        const QString target = joinParts(segments, i + 1);
        if (i > 0 && part == sep)
            continue;
        if (i > 0) {
            auto *separator = new QPushButton(QStringLiteral("›"), this);
            separator->setFixedWidth(14);
            separator->setEnabled(false);
            separator->setStyleSheet(QStringLiteral("QPushButton{border:none;background:transparent;}"));
            m_crumbLayout->addWidget(separator);
        }
        const QString label = part.isEmpty() ? (m_remote ? QStringLiteral("/") : sep) : part;
        m_crumbLayout->addWidget(makeCrumb(label, target));
    }
    m_crumbLayout->addStretch(1);
    // Длинный путь прокручивается к последнему сегменту, ширина панелей не меняется.
    QTimer::singleShot(0, this, [this] {
        QScrollBar *bar = m_scroll->horizontalScrollBar();
        bar->setValue(bar->maximum());
    });
}

QPushButton *BreadcrumbBar::makeCrumb(const QString &label, const QString &target)
{
    auto *button = new QPushButton(label, this);
    button->setFlat(true);
    button->setCursor(Qt::PointingHandCursor);
    button->setStyleSheet(QStringLiteral(
        "QPushButton { border: 1px solid transparent; padding: 2px 6px; background: transparent; border-radius: 4px; }"
        "QPushButton:hover { background: palette(midlight); border: 1px solid palette(mid); }"
        "QPushButton:pressed { background: palette(midlight); border: 1px solid palette(highlight); }"));
    button->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    connect(button, &QPushButton::clicked, this, [this, target] { emit pathRequested(target); });
    return button;
}

QStringList BreadcrumbBar::crumbLabels() const
{
    QStringList labels;
    for (int i = 0; i < m_crumbLayout->count(); ++i) {
        if (auto *button = qobject_cast<QPushButton *>(m_crumbLayout->itemAt(i)->widget())) {
            if (button->isEnabled())
                labels << button->text();
        }
    }
    return labels;
}

void BreadcrumbBar::enterEdit()
{
    m_scroll->hide();
    m_editButton->hide();
    m_edit->setText(m_path);
    m_edit->show();
    m_edit->setFocus();
    m_edit->selectAll();
}

void BreadcrumbBar::exitEdit()
{
    m_edit->hide();
    m_scroll->show();
    m_editButton->show();
}

bool BreadcrumbBar::editing() const
{
    return m_edit->isVisible();
}

bool BreadcrumbBar::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_edit && event->type() == QEvent::KeyPress
        && static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
        exitEdit();
        return true;
    }
    return QWidget::eventFilter(watched, event);
}

void BreadcrumbBar::focusOutEvent(QFocusEvent *event)
{
    QWidget::focusOutEvent(event);
    if (m_edit->isVisible())
        exitEdit();
}

// --- FileTreeView ------------------------------------------------------------------------

FileTreeView::FileTreeView(bool remote, FilePanel *panel) : QTreeView(panel), m_remote(remote), m_panel(panel)
{
    setAcceptDrops(true);
    setDragEnabled(true);
    setDropIndicatorShown(true);
    setDragDropMode(QAbstractItemView::DragDrop);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setUniformRowHeights(true);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setDefaultDropAction(Qt::CopyAction);
}

void FileTreeView::startDrag(Qt::DropActions)
{
    auto *proxy = qobject_cast<QSortFilterProxyModel *>(model());
    if (!proxy)
        return;
    const QModelIndexList rows = selectionModel()->selectedRows(0);
    if (rows.isEmpty())
        return;
    QJsonArray items;
    for (const QModelIndex &index : rows) {
        const QModelIndex source = proxy->mapToSource(index);
        const QString name = source.data(Qt::DisplayRole).toString();
        if (name == QLatin1String(".."))
            continue;
        QString error;
        const QString path = m_panel->joinPath(name, &error);
        if (path.isEmpty())
            continue;
        items.append(QJsonObject{{QStringLiteral("name"), name},
                                 {QStringLiteral("is_dir"), source.data(IsDirRole).toBool()},
                                 {QStringLiteral("path"), path}});
    }
    const QJsonObject payload{{QStringLiteral("is_remote"), m_remote},
                              {QStringLiteral("session_id"), m_panel->dragSessionId()},
                              {QStringLiteral("items"), items}};
    auto *mime = new QMimeData;
    mime->setData(QString::fromLatin1(MimeType), QJsonDocument(payload).toJson(QJsonDocument::Compact));
    auto *drag = new QDrag(this);
    drag->setMimeData(mime);
    drag->exec(Qt::CopyAction);
}

void FileTreeView::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasFormat(QString::fromLatin1(MimeType)) || event->mimeData()->hasUrls())
        event->acceptProposedAction();
    else
        QTreeView::dragEnterEvent(event);
}

void FileTreeView::dragMoveEvent(QDragMoveEvent *event)
{
    if (event->mimeData()->hasFormat(QString::fromLatin1(MimeType)) || event->mimeData()->hasUrls())
        event->acceptProposedAction();
    else
        QTreeView::dragMoveEvent(event);
}

void FileTreeView::dropEvent(QDropEvent *event)
{
    const QMimeData *mime = event->mimeData();
    const QString target = dropTargetPath(event->position().toPoint());
    const QString format = QString::fromLatin1(MimeType);
    if (mime->hasUrls() && !mime->hasFormat(format)) {
        QStringList paths;
        for (const QUrl &url : mime->urls()) {
            if (url.isLocalFile())
                paths << QDir::toNativeSeparators(url.toLocalFile());
        }
        if (!paths.isEmpty()) {
            event->acceptProposedAction();
            emit externalDrop(paths, target);
            return;
        }
    }
    if (mime->hasFormat(format)) {
        const QString payload = QString::fromUtf8(mime->data(format));
        const QJsonDocument document = QJsonDocument::fromJson(payload.toUtf8());
        if (!document.isObject())
            return;
        event->acceptProposedAction();
        emit internalDrop(document.object().value(QStringLiteral("is_remote")).toBool(), payload, target);
        return;
    }
    QTreeView::dropEvent(event);
}

QString FileTreeView::dropTargetPath(const QPoint &pos) const
{
    const QModelIndex index = indexAt(pos);
    if (index.isValid()) {
        if (auto *proxy = qobject_cast<QSortFilterProxyModel *>(model())) {
            const QModelIndex source = proxy->mapToSource(index.siblingAtColumn(0));
            const QString name = source.data(Qt::DisplayRole).toString();
            if (name != QLatin1String("..") && source.data(IsDirRole).toBool()) {
                const QString path = m_panel->joinPath(name);
                if (!path.isEmpty())
                    return path;
            }
        }
    }
    return m_panel->currentPath();
}

void FileTreeView::mousePressEvent(QMouseEvent *event)
{
    QTreeView::mousePressEvent(event);
    if (event->button() == Qt::LeftButton)
        emit m_panel->activated();
}

// --- FilePanel ------------------------------------------------------------------------------

FilePanel::FilePanel(bool remote, SftpDialog *dialog, QWidget *parent) : QWidget(parent), m_remote(remote), m_dialog(dialog)
{
    setMinimumWidth(260);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(2);
    m_toolbar = new FilePanelToolbar(this);
    layout->addWidget(m_toolbar);
    buildToolbar();

    auto *pathRow = new QHBoxLayout;
    pathRow->setContentsMargins(0, 0, 0, 0);
    pathRow->setSpacing(4);
    if (!remote && WindowsPaths) {
        pathRow->addWidget(new QLabel(QStringLiteral("Диск:")));
        m_driveCombo = new QComboBox;
        m_driveCombo->setMinimumWidth(80);
        connect(m_driveCombo, &QComboBox::currentIndexChanged, this, &FilePanel::onDriveChanged);
        pathRow->addWidget(m_driveCombo);
        populateDrives();
    }
    m_breadcrumb = new BreadcrumbBar(remote, this);
    connect(m_breadcrumb, &BreadcrumbBar::pathRequested, this, &FilePanel::navigate);
    pathRow->addWidget(m_breadcrumb, 1);
    layout->addLayout(pathRow);

    m_model = newModel();
    m_proxy = new NameSortProxyModel(this);
    m_proxy->setSourceModel(m_model);
    m_view = new FileTreeView(remote, this);
    m_view->setModel(m_proxy);
    m_view->setSortingEnabled(true);
    m_view->sortByColumn(0, Qt::AscendingOrder);
    connect(m_view, &QTreeView::doubleClicked, this, &FilePanel::onMouseDoubleClicked);
    connect(m_view, &QTreeView::activated, this, &FilePanel::onItemActivated);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view, &QWidget::customContextMenuRequested, this, &FilePanel::onContextMenu);
    // Сброс обрабатывается после перетаскивания: обработчики показывают окна (подтверждение,
    // предупреждение), а модальное окно внутри сброса держит перетаскивание источника.
    connect(m_view, &FileTreeView::externalDrop, this, &FilePanel::onExternalDrop, Qt::QueuedConnection);
    connect(m_view, &FileTreeView::internalDrop, this, &FilePanel::onInternalDrop, Qt::QueuedConnection);
    connect(m_view->selectionModel(), &QItemSelectionModel::selectionChanged, this, &FilePanel::onSelectionChanged);
    layout->addWidget(m_view, 1);
    setupHeader();
}

QStandardItemModel *FilePanel::newModel()
{
    auto *model = new QStandardItemModel(this);
    model->setHorizontalHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Размер"), QStringLiteral("Дата"),
                                      QStringLiteral("Права")});
    return model;
}

void FilePanel::buildToolbar()
{
    auto add = [this](const QString &iconKey, const QString &text, auto slot) {
        QAction *action = m_toolbar->addIconAction(text, iconKey, text);
        connect(action, &QAction::triggered, this, slot);
        m_toolbarActions.append(action);
        return action;
    };
    add(QStringLiteral("menu_home"), QStringLiteral("Домой"), [this] { goHome(); });
    add(QStringLiteral("menu_back"), QStringLiteral("Назад"), [this] { goBack(); });
    add(QStringLiteral("menu_forward"), QStringLiteral("Вперёд"), [this] { goForward(); });
    add(QStringLiteral("menu_up"), QStringLiteral("Вверх (Alt+↑)"), [this] { goUp(); });
    m_toolbar->addSeparator();
    add(QStringLiteral("menu_refresh"), QStringLiteral("Обновить (Ctrl+R)"), [this] { refresh(); });
    add(QStringLiteral("menu_add_folder"), QStringLiteral("Новая папка (F7)"), [this] { createFolder(); });
    add(QStringLiteral("menu_new_file"), QStringLiteral("Новый файл"), [this] { createFile(); });
    m_toolbar->addSeparator();
    if (m_remote)
        add(QStringLiteral("menu_download"), QStringLiteral("Скачать (F5)"), [this] { transferToOther(); });
    else
        add(QStringLiteral("menu_upload"), QStringLiteral("Загрузить (F5)"), [this] { transferToOther(); });
    add(QStringLiteral("menu_delete"), QStringLiteral("Удалить (F8/Del)"), [this] { deleteSelected(); });
    add(QStringLiteral("menu_rename"), QStringLiteral("Переименовать (F2)"), [this] { renameSelected(); });
    m_toolbar->addSeparator();
    add(QStringLiteral("menu_copy_path"), QStringLiteral("Копировать путь"), [this] { copyPath(); });
}

void FilePanel::setupHeader()
{
    QHeaderView *header = m_view->header();
    header->setStretchLastSection(false);
    header->setSectionResizeMode(0, QHeaderView::Stretch);
    header->setSectionResizeMode(1, QHeaderView::Fixed);
    header->setSectionResizeMode(2, QHeaderView::Fixed);
    header->setSectionResizeMode(3, QHeaderView::Fixed);
    header->resizeSection(1, 100);
    header->resizeSection(2, 140);
    header->resizeSection(3, 60);
}

QString FilePanel::dragSessionId() const
{
    return m_dialog->sessionId();
}

void FilePanel::setCurrentPathText(const QString &path)
{
    m_currentPath = path;
}

void FilePanel::setInitialPath(const QString &path)
{
    requestListing(path, QStringLiteral("initial"));
}

void FilePanel::navigate(const QString &path)
{
    if (m_dialog->isClosing())
        return;
    QString normalized;
    if (m_remote)
        normalized = posixNormPath(path.isEmpty() ? QStringLiteral(".") : path);
    else
        normalized = !path.isEmpty() ? path : (!m_currentPath.isEmpty() ? m_currentPath : localHomePath());
    requestListing(normalized, QStringLiteral("navigate"));
}

void FilePanel::goUp()
{
    const QString parent = m_remote ? posixParent(m_currentPath) : localDirname(m_currentPath);
    if (parent == m_currentPath)
        return;
    navigate(parent);
}

void FilePanel::goBack()
{
    if (m_history.canBack())
        requestListing(m_history.item(-1), QStringLiteral("back"));
}

void FilePanel::goForward()
{
    if (m_history.canForward())
        requestListing(m_history.item(1), QStringLiteral("forward"));
}

void FilePanel::goHome()
{
    if (m_remote)
        requestListing(QStringLiteral("."), QStringLiteral("navigate"));
    else
        navigate(localHomePath());
}

void FilePanel::refresh()
{
    if (m_dialog->isClosing())
        return;
    QString path = m_currentPath;
    if (path.isEmpty())
        path = m_remote ? QStringLiteral(".") : localHomePath();
    requestListing(path, QStringLiteral("refresh"));
}

void FilePanel::cancelListing()
{
    ++m_generation;
    if (m_renderModel)
        m_renderModel->deleteLater();
    m_renderModel = nullptr;
}

void FilePanel::requestListing(const QString &path, const QString &mode)
{
    if (m_dialog->isClosing() || (m_remote && !m_dialog->isConnected()))
        return;
    const int generation = ++m_generation;
    if (m_renderModel)
        m_renderModel->deleteLater();
    m_renderModel = nullptr;
    // Новый листинг той же панели ядро отменяет само; запоздалый ответ отбрасывается.
    m_dialog->listDirectory(this, path, [this, path, mode, generation](bool ok, bool cancelled, const QString &normalized,
                                                                         const QJsonArray &entries, const QString &error) {
        if (generation != m_generation || m_dialog->isClosing())
            return;
        if (ok) {
            applyListing(normalized, entries, mode);
        } else if (!cancelled) {
            m_dialog->logOperation(QStringLiteral("Не удалось открыть %1: %2").arg(path, error));
            m_breadcrumb->setPath(m_currentPath);
        }
    });
}

void FilePanel::applyListing(const QString &path, const QJsonArray &entries, const QString &mode)
{
    QStandardItemModel *model = newModel();
    auto *parent = new QStandardItem(QStringLiteral(".."));
    parent->setData(true, IsDirRole);
    parent->setData(true, ParentDirRole);
    parent->setData(false, AttrsMissingRole);
    parent->setData(0, FileSizeRole);
    parent->setEditable(false);
    parent->setIcon(icons::icon(QStringLiteral("folder")));
    model->appendRow({parent, new QStandardItem, new QStandardItem, new QStandardItem});
    m_renderModel = model;
    m_renderEntries = entries;
    m_renderIndex = 0;
    m_renderPath = path;
    m_renderMode = mode;
    m_renderGeneration = m_generation;
    renderBatch();
}

void FilePanel::renderBatch()
{
    QStandardItemModel *model = m_renderModel;
    if (!model || m_dialog->isClosing() || m_renderGeneration != m_generation)
        return;
    for (int i = 0; i < 128; ++i) {
        if (m_renderIndex >= m_renderEntries.size()) {
            finishRender();
            return;
        }
        appendEntry(model, m_renderEntries.at(m_renderIndex++).toObject());
    }
    QTimer::singleShot(0, this, &FilePanel::renderBatch);
}

void FilePanel::finishRender()
{
    QStandardItemModel *old = m_model;
    m_model = m_renderModel;
    m_renderModel = nullptr;
    m_renderEntries = {};
    m_proxy->setDynamicSortFilter(false);
    m_proxy->setSourceModel(m_model);
    m_proxy->setDynamicSortFilter(true);
    old->deleteLater();
    m_currentPath = m_renderPath;
    if (m_driveCombo) {
        const QString drive = windowsAnchor(m_currentPath).left(2).toUpper() + QLatin1Char('\\');
        const int index = m_driveCombo->findText(drive);
        if (index >= 0) {
            const QSignalBlocker blocker(m_driveCombo);
            m_driveCombo->setCurrentIndex(index);
        }
    }
    if (m_renderMode == QLatin1String("initial"))
        m_history = NavigationHistory(m_currentPath);
    else if (m_renderMode == QLatin1String("back"))
        m_history.back();
    else if (m_renderMode == QLatin1String("forward"))
        m_history.forward();
    else if (m_renderMode == QLatin1String("navigate"))
        m_history.navigate(m_currentPath);
    m_breadcrumb->setPath(m_currentPath);
    onSelectionChanged();
    emit pathChanged(m_currentPath);
}

void FilePanel::appendEntry(QStandardItemModel *model, const QJsonObject &entry)
{
    const QString name = entry.value(QStringLiteral("name")).toString();
    const QJsonValue modeValue = entry.value(QStringLiteral("mode"));
    const bool attrsMissing = modeValue.isNull() || modeValue.isUndefined();
    const qint64 mode = attrsMissing ? 0 : qint64(modeValue.toDouble());
    const bool directory = (mode & 0170000) == 0040000;
    const qint64 size = qint64(entry.value(QStringLiteral("size")).toDouble());
    const QJsonValue mtime = entry.value(QStringLiteral("mtime"));
    const QString date = mtime.isDouble() ? modifiedText(mtime.toDouble()) : QString();
    // Права без атрибутов - дефис.
    const QString permissions = attrsMissing ? QStringLiteral("-") : permissionsText(mode);
    auto *item = new QStandardItem(name);
    item->setData(directory, IsDirRole);
    item->setData(false, ParentDirRole);
    item->setData(attrsMissing, AttrsMissingRole);
    item->setData(directory ? qint64(0) : size, FileSizeRole);
    item->setData(attrsMissing ? QVariant() : QVariant(mode), FileModeRole);
    item->setData(mtime.isDouble() ? QVariant(mtime.toDouble()) : QVariant(), FileMtimeRole);
    item->setEditable(false);
    item->setToolTip(name);
    if (directory)
        item->setIcon(icons::icon(QStringLiteral("folder")));
    auto *sizeItem = new QStandardItem(directory ? QString() : formatFileSize(size));
    sizeItem->setTextAlignment(Qt::AlignRight);
    auto *modified = new QStandardItem(date);
    modified->setTextAlignment(Qt::AlignRight);
    model->appendRow({item, sizeItem, modified, new QStandardItem(permissions)});
}

void FilePanel::onDoubleClicked(const QModelIndex &index)
{
    if (!index.isValid())
        return;
    QStandardItem *item = m_model->itemFromIndex(m_proxy->mapToSource(index.siblingAtColumn(0)));
    if (!item)
        return;
    if (item->text() == QLatin1String("..")) {
        goUp();
    } else if (item->data(IsDirRole).toBool() || (m_remote && item->data(AttrsMissingRole).toBool())) {
        const QString path = joinPath(item->text());
        if (!path.isEmpty())
            navigate(path);
    } else if (m_remote) {
        m_dialog->previewRemoteFile(item);
    }
}

void FilePanel::onMouseDoubleClicked(const QModelIndex &index)
{
    onDoubleClicked(index);
    // Окно просмотра файла открывается вложенным циклом событий: после его закрытия Qt
    // посылает activated от того же двойного щелчка, и файл открылся бы второй раз.
    // Флаг сбрасывается на следующем обороте цикла, когда activated уже прошёл.
    m_swallowActivated = true;
    QTimer::singleShot(0, this, [this] { m_swallowActivated = false; });
}

void FilePanel::onItemActivated(const QModelIndex &index)
{
    if (!m_swallowActivated)
        onDoubleClicked(index);
}

QList<QStandardItem *> FilePanel::selectedItems() const
{
    QList<QStandardItem *> items;
    for (const QModelIndex &index : m_view->selectionModel()->selectedRows(0)) {
        QStandardItem *item = m_model->itemFromIndex(m_proxy->mapToSource(index));
        if (item && item->text() != QLatin1String(".."))
            items.append(item);
    }
    return items;
}

void FilePanel::onSelectionChanged()
{
    const QList<QStandardItem *> items = selectedItems();
    qint64 size = 0;
    for (QStandardItem *item : items)
        size += item->data(FileSizeRole).toLongLong();
    emit selectionChanged(int(items.size()), size);
}

QString FilePanel::joinPath(const QString &name, QString *error) const
{
    return joinPathForTarget(m_currentPath, name, error);
}

QString FilePanel::joinPathForTarget(const QString &target, const QString &name, QString *error) const
{
    const QString problem = validateFileName(name, !m_remote);
    if (!problem.isEmpty()) {
        if (error)
            *error = problem;
        return {};
    }
    return m_remote ? remoteChildPath(target, name) : localChildPath(target, name);
}

void FilePanel::createFolder()
{
    createObject(QStringLiteral("mkdir"), QStringLiteral("Создание папки"), QStringLiteral("Имя новой папки:"));
}

void FilePanel::createFile()
{
    createObject(QStringLiteral("create"), QStringLiteral("Создание файла"), QStringLiteral("Имя нового файла:"));
}

void FilePanel::createObject(const QString &operation, const QString &title, const QString &prompt)
{
    if (m_dialog->operationBusy())
        return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, title, prompt, QLineEdit::Normal, QString(), &ok);
    if (!ok || name.isEmpty())
        return;
    QString error;
    const QString destination = joinPath(name, &error);
    if (destination.isEmpty()) {
        QMessageBox::critical(this, QStringLiteral("Ошибка имени"), error);
        return;
    }
    m_dialog->runFileAction(m_remote, operation, {{QString(), destination}});
}

void FilePanel::deleteSelected()
{
    const QList<QStandardItem *> items = selectedItems();
    if (items.isEmpty())
        return;
    if (m_remote)
        m_dialog->deleteRemoteItems(items);
    else
        m_dialog->deleteLocalItems(items);
}

void FilePanel::renameSelected()
{
    const QList<QStandardItem *> items = selectedItems();
    if (items.size() != 1 || m_dialog->operationBusy())
        return;
    const QString oldName = items.first()->text();
    bool ok = false;
    const QString newName = QInputDialog::getText(this, QStringLiteral("Переименование"), QStringLiteral("Новое имя:"),
                                                  QLineEdit::Normal, oldName, &ok);
    if (!ok || newName.isEmpty() || newName == oldName)
        return;
    QString error;
    const QString source = joinPath(oldName, &error);
    const QString destination = source.isEmpty() ? QString() : joinPath(newName, &error);
    if (source.isEmpty() || destination.isEmpty()) {
        QMessageBox::critical(this, QStringLiteral("Ошибка имени"), error);
        return;
    }
    m_dialog->runFileAction(m_remote, QStringLiteral("rename"), {{source, destination}});
}

void FilePanel::copyPath()
{
    const QList<QStandardItem *> items = selectedItems();
    QString text = m_currentPath;
    if (items.size() == 1) {
        const QString path = joinPath(items.first()->text());
        if (!path.isEmpty())
            text = path;
    }
    QApplication::clipboard()->setText(text);
    m_dialog->logOperation(QStringLiteral("Путь скопирован: %1").arg(text));
}

void FilePanel::transferToOther()
{
    const QList<QStandardItem *> items = selectedItems();
    if (!items.isEmpty())
        m_dialog->transferItems(this, items);
}

void FilePanel::archiveSelected()
{
    if (m_dialog->operationBusy())
        return;
    const QList<QStandardItem *> items = selectedItems();
    if (items.size() != 1) {
        QMessageBox::information(this, QStringLiteral("Архивация"), QStringLiteral("Выберите один объект для упаковки."));
        return;
    }
    QStandardItem *item = items.first();
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Упаковка в архив"), QStringLiteral("Имя архива:"),
                                               QLineEdit::Normal, item->text() + QStringLiteral(".tar.gz"), &ok);
    if (!ok || name.isEmpty())
        return;
    const QString problem = validateFileName(name, !m_remote);
    if (!problem.isEmpty()) {
        QMessageBox::critical(this, QStringLiteral("Ошибка имени"), problem);
        return;
    }
    QString error;
    const QString itemPath = joinPath(item->text(), &error);
    if (itemPath.isEmpty()) {
        QMessageBox::critical(this, QStringLiteral("Ошибка имени"), error);
        return;
    }
    const QString archive = m_remote ? remoteChildPath(m_currentPath, name) : localChildPath(m_currentPath, name);
    m_dialog->runArchive(QStringLiteral("pack"), m_remote, itemPath, archive);
}

void FilePanel::extractSelected()
{
    if (m_dialog->operationBusy())
        return;
    const QList<QStandardItem *> items = selectedItems();
    if (items.size() != 1) {
        QMessageBox::information(this, QStringLiteral("Распаковка"), QStringLiteral("Выберите один архив для распаковки."));
        return;
    }
    QStandardItem *item = items.first();
    const QStringList supported = m_remote ? remoteArchiveFormats() : localArchiveFormats();
    if (!endsWithAny(item->text().toLower(), supported)) {
        QMessageBox::warning(this, QStringLiteral("Не архив"), QStringLiteral("Поддерживаются: ") + supported.join(QStringLiteral(", ")));
        return;
    }
    const QString archive = joinPath(item->text());
    if (archive.isEmpty())
        return;
    m_dialog->runArchive(QStringLiteral("unpack"), m_remote, archive, m_currentPath);
}

void FilePanel::onExternalDrop(const QStringList &paths, const QString &target)
{
    // Файлы из проводника: на сервер - загрузкой, в локальную панель - копированием.
    if (m_remote)
        m_dialog->uploadExternalToRemote(paths, target);
    else
        importLocal(paths, target);
}

void FilePanel::importLocal(const QStringList &paths, const QString &target)
{
    if (m_dialog->operationBusy())
        return;
    QJsonArray items;
    for (const QString &path : paths) {
        const QString name = QFileInfo(path).fileName();
        const QString problem = validateFileName(name, true);
        if (!problem.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("Ошибка пути"), problem);
            return;
        }
        items.append(QJsonObject{{QStringLiteral("source"), path},
                                 {QStringLiteral("destination"), localChildPath(target, name)}});
    }
    m_dialog->startTransfer(items, false, true);
}

void FilePanel::onInternalDrop(bool sourceRemote, const QString &payload, const QString &target)
{
    const QJsonObject data = QJsonDocument::fromJson(payload.toUtf8()).object();
    if (data.value(QStringLiteral("session_id")).toString() != m_dialog->sessionId()) {
        QMessageBox::warning(this, QStringLiteral("Другое подключение"),
                             QStringLiteral("Перенос между разными окнами SFTP не поддерживается."));
        return;
    }
    const QJsonValue itemsValue = data.value(QStringLiteral("items"));
    if (!itemsValue.isArray())
        return;
    const QJsonArray items = itemsValue.toArray();
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        if (!validateFileName(item.value(QStringLiteral("name")).toString(), !sourceRemote).isEmpty()
            || !item.value(QStringLiteral("path")).isString())
            return;
    }
    if (sourceRemote == m_remote)
        moveItems(items, target);
    else if (sourceRemote)
        m_dialog->transferDrop(items, target, false);
    else
        m_dialog->transferDrop(items, target, true);
}

void FilePanel::moveItems(const QJsonArray &items, const QString &target)
{
    if (m_dialog->operationBusy())
        return;
    QList<QPair<QString, QString>> paths;
    for (const QJsonValue &value : items) {
        const QJsonObject item = value.toObject();
        QString error;
        const QString destination = joinPathForTarget(target, item.value(QStringLiteral("name")).toString(), &error);
        if (destination.isEmpty()) {
            QMessageBox::critical(this, QStringLiteral("Ошибка переноса"), error);
            return;
        }
        const QString source = item.value(QStringLiteral("path")).toString();
        if (source != destination)
            paths.append({source, destination});
    }
    if (!paths.isEmpty())
        m_dialog->runFileAction(m_remote, QStringLiteral("move"), paths);
}

void FilePanel::populateDrives()
{
    if (!m_driveCombo)
        return;
    const QSignalBlocker blocker(m_driveCombo);
    m_driveCombo->clear();
    for (const QFileInfo &drive : QDir::drives()) {
        if (drive.exists())
            m_driveCombo->addItem(QDir::toNativeSeparators(drive.absoluteFilePath()));
    }
    const int index = m_driveCombo->findText(windowsAnchor(m_currentPath).left(2) + QLatin1Char('\\'));
    if (index >= 0)
        m_driveCombo->setCurrentIndex(index);
}

void FilePanel::onDriveChanged(int index)
{
    if (!m_driveCombo || index < 0)
        return;
    navigate(m_driveCombo->currentText());
}

QMenu *FilePanel::buildContextMenu()
{
    auto *menu = new QMenu(this);
    const QList<QStandardItem *> items = selectedItems();
    if (!items.isEmpty()) {
        if (items.size() == 1) {
            if (items.first()->data(IsDirRole).toBool()) {
                menu->addAction(QStringLiteral("Открыть"), this, [this] { onDoubleClicked(m_view->currentIndex()); });
            } else {
                QStandardItem *item = items.first();
                QAction *view = menu->addAction(icons::icon(QStringLiteral("menu_edit_file")), QStringLiteral("Просмотр"));
                connect(view, &QAction::triggered, this, [this, item] {
                    if (m_remote)
                        m_dialog->previewRemoteFile(item);
                });
                if (!m_remote)
                    view->setEnabled(false);
            }
            menu->addSeparator();
        }
        if (m_remote)
            menu->addAction(icons::icon(QStringLiteral("menu_download")), QStringLiteral("Скачать"), this, [this] { transferToOther(); });
        else
            menu->addAction(icons::icon(QStringLiteral("menu_upload")), QStringLiteral("Загрузить"), this, [this] { transferToOther(); });
        menu->addAction(icons::icon(QStringLiteral("menu_rename")), QStringLiteral("Переименовать"), this, [this] { renameSelected(); });
        menu->addAction(icons::icon(QStringLiteral("menu_delete")), QStringLiteral("Удалить"), this, [this] { deleteSelected(); });
        menu->addSeparator();
        if (items.size() == 1) {
            QStandardItem *item = items.first();
            menu->addAction(icons::icon(QStringLiteral("menu_archive")), QStringLiteral("Упаковать в tar.gz"), this,
                            [this] { archiveSelected(); });
            if (endsWithAny(item->text().toLower(), m_remote ? remoteArchiveFormats() : localArchiveFormats()))
                menu->addAction(icons::icon(QStringLiteral("menu_extract")), QStringLiteral("Распаковать"), this,
                                [this] { extractSelected(); });
            menu->addSeparator();
            const QString name = item->text();
            menu->addAction(icons::icon(QStringLiteral("menu_copy_name")), QStringLiteral("Копировать имя"), this,
                            [name] { QApplication::clipboard()->setText(name); });
            menu->addAction(icons::icon(QStringLiteral("menu_copy_path")), QStringLiteral("Копировать путь"), this,
                            [this] { copyPath(); });
            menu->addSeparator();
            if (m_remote)
                menu->addAction(icons::icon(QStringLiteral("shield")), QStringLiteral("Права доступа"), this,
                                [this, item] { m_dialog->showRemoteInfo(item); });
            else
                menu->addAction(icons::icon(QStringLiteral("menu_info")), QStringLiteral("Свойства"), this,
                                [this, item] { m_dialog->showLocalInfo(item); });
        }
    } else {
        menu->addAction(icons::icon(QStringLiteral("menu_add_folder")), QStringLiteral("Создать папку"), this, [this] { createFolder(); });
        menu->addAction(icons::icon(QStringLiteral("menu_new_file")), QStringLiteral("Создать файл"), this, [this] { createFile(); });
        menu->addAction(icons::icon(QStringLiteral("menu_refresh")), QStringLiteral("Обновить"), this, [this] { refresh(); });
        menu->addSeparator();
        menu->addAction(QStringLiteral("Копировать путь текущей папки"), this, [this] { copyPath(); });
    }
    return menu;
}

void FilePanel::onContextMenu(const QPoint &pos)
{
    QMenu *menu = buildContextMenu();
    menu->exec(m_view->viewport()->mapToGlobal(pos));
    menu->deleteLater();
}

} // namespace dno
