// Клиент dno-tool: окна поверх API ядра. Ядро запускается само, если не найдено.

#include "core/corelauncher.h"
#include "core/sessionuser.h"
#include "core/singleinstance.h"
#include "core/storagelocation.h"
#include "core/coreconnection.h"
#include "protocol/paths.h"
#include "ui/commands/ansibleimport.h"
#include "ui/common/assets.h"
#include "ui/common/clientsettings.h"
#include "ui/commands/commandeditdialogs.h"
#include "ui/commands/commandeditor.h"
#include "ui/commands/commandimport.h"
#include "ui/settings/configdialog.h"
#include "ui/commands/customcommand.h"
#include "ui/common/coredata.h"
#include "ui/hosts/sshkeysdialog.h"
#include "ui/main/devicetree.h"
#include "ui/main/hostinfo.h"
#include "ui/common/icons.h"
#include "ui/main/mainwindow.h"
#include "ui/main/trayhelper.h"
#include "ui/tools/pinger.h"
#include "ui/common/localization.h"
#include "ui/cameras/camerapreview.h"
#include "ui/cameras/cameras.h"
#include "ui/cameras/camerasettings.h"
#include "ui/cameras/ffmpegdialog.h"
#include "ui/tools/clonewizard.h"
#include "ui/tools/disktools.h"
#include "ui/tools/partitioneditor.h"
#include "ui/tools/snapshots.h"
#include "ui/tools/topologymap.h"
#include "ui/tools/resourcemonitor.h"
#include "ui/settings/webserverdialog.h"
#include "ui/settings/agentsdialog.h"

#include <QCheckBox>
#include "ui/common/viewstate.h"
#include <QTabWidget>
#include <QLineEdit>
#include <QPushButton>
#include "ui/commands/paramsdialog.h"
#include "ui/main/resultdialog.h"
#include "ui/commands/scripteditor.h"
#include "ui/commands/scriptdialogs.h"
#include "ui/commands/taskcombo.h"
#include "ui/common/theme.h"
#include "ui/main/toolbars.h"
#include "ui/scanner/ipscanner.h"
#include "ui/scanner/scannerduplicates.h"
#include "ui/sftp/filepanel.h"
#include "ui/sftp/sftpdialog.h"
#include "ui/sftp/remotefilepreview.h"
#include "ui/hosts/polkiteditor.h"
#include "ui/hosts/kdeconfig.h"
#include "ui/setup/setupwizard.h"
#include "ui/settings/veyonsettings.h"
#include "ui/settings/vncsettings.h"
#include "ui/vnc/vncviewer.h"
#include "ui/vnc/vncviewerpanel.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDialog>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QMessageBox>
#include <QToolButton>
#include <QSettings>
#include <QStandardItem>
#include <QTabWidget>
#include <QTreeView>
#include <QTimer>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QImage>
#include <QPainter>

#include <functional>
#include <memory>

namespace {

// Окно для снимка (scripts/snapshots.ps1 -Dialogs): то же, что открывает меню.
void openSnapshotDialog(dno::MainWindow &window, const QString &spec)
{
    const QString name = spec.section(QLatin1Char(':'), 0, 0);
    const QString arg = spec.section(QLatin1Char(':'), 1);
    if (name == QLatin1String("config")) {
        window.showConfig();
        if (auto *config = window.findChild<dno::ConfigDialog *>(); config && !arg.isEmpty())
            config->tabs()->setCurrentIndex(arg.toInt());
    } else if (name == QLatin1String("core")) {
        window.showCoreSettings(arg.isEmpty() ? 0 : arg.toInt());
    } else if (name == QLatin1String("credentials")) {
        window.showCredentials();
    } else if (name == QLatin1String("sshkeys")) {
        window.showSshKeys();
    } else if (name == QLatin1String("knownhosts")) {
        // Открывается из окна SSH-ключей; для снимка - сразу над главным окном.
        auto *dialog = new dno::KnownHostsDialog(window.coreData()->connection(), &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("iprange")) {
        window.addIpRange({});
    } else if (name == QLatin1String("result")) {
        // Те же данные, что SAMPLE_OUTPUT в scripts/snapshot_dno_tool.py.
        const QString output = QStringLiteral("Обновление пакетов\r\nЗагрузка: 100%\r\n"
                                              "пакет\tверсия\tрепозиторий\r\nkernel\t6.1.0\tmain\r\n") +
                               QStringLiteral("длинная строка ").repeated(12) + QStringLiteral("\r\nГотово.\r\n");
        auto *dialog = new dno::CommandResultDialog(QStringLiteral("Ученик 01"), output, QStringLiteral("Выполнение"),
                                                    nullptr, QStringLiteral("s1"));
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("params")) {
        auto *dialog = new dno::ParameterInputDialog(
            {QStringLiteral("Адрес"), QStringLiteral("Пароль root"), QStringLiteral("file:Архив")});
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("cmdimport")) {
        // Данные как SAMPLE_IMPORT_STATS в scripts/snapshot_dno_tool.py.
        const QJsonObject stats{{QStringLiteral("total_imported"), 5}, {QStringLiteral("updated"), 2},
                                {QStringLiteral("added"), 3},          {QStringLiteral("added_categories"), 1},
                                {QStringLiteral("duplicate_iids"), 1}};
        auto *dialog = new dno::CommandImportDialog(stats, 3, &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("cmdconflict")) {
        const QJsonArray conflicts = QJsonDocument::fromJson(QStringLiteral(
            R"([{"local_name": "Обновить", "imported_name": "Обновить систему", "local_path": ["Обслуживание"],
                 "imported_path": ["Сервис", "Пакеты"]},
                {"local_name": "Пинг", "imported_name": "Пинг", "local_path": [], "imported_path": ["Сеть"]}])").toUtf8()).array();
        auto *dialog = new dno::CommandConflictDialog(conflicts, &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("editor")) {
        // Модальное окно; задача с именем arg выбирается после открытия.
        QTimer::singleShot(0, &window, [&window, arg] {
            auto *editor = window.findChild<dno::CommandEditorDialog *>();
            if (!editor || arg.isEmpty())
                return;
            std::function<QModelIndex(const QModelIndex &)> find = [&](const QModelIndex &parent) -> QModelIndex {
                for (int row = 0; row < editor->model()->rowCount(parent); ++row) {
                    const QModelIndex index = editor->model()->index(row, 0, parent);
                    if (index.data().toString() == arg)
                        return index;
                    if (const QModelIndex found = find(index); found.isValid())
                        return found;
                }
                return {};
            };
            const QModelIndex index = find(QModelIndex());
            for (QModelIndex parent = index.parent(); parent.isValid(); parent = parent.parent())
                editor->treeView()->expand(parent);
            editor->treeView()->setCurrentIndex(index);
        });
        window.showCommandEditor();
    } else if (name == QLatin1String("bashedit")) {
        // Данные как SAMPLE_BASH в scripts/snapshot_dno_tool.py.
        auto *dialog = new dno::BashEditorDialog(&window, QStringLiteral("dnf -y upgrade\necho \"%param1%\""),
                                                 {QStringLiteral("Адрес"), QStringLiteral("Пароль root"), QStringLiteral("file:Архив")},
                                                 false, true);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("sftpedit")) {
        auto *dialog = new dno::SftpCommandEditorDialog(
            &window, QStringLiteral("%param3%::%login%@%hostname%:%active_home%/%param3:filename%"),
            {QStringLiteral("Адрес"), QStringLiteral("Пароль root"), QStringLiteral("file:Архив")});
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("paramsedit")) {
        auto *dialog = new dno::ParamsInputDialog({QStringLiteral("Адрес"), QStringLiteral("Пароль root"), QStringLiteral("file:Архив")},
                                                  &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("cmdexport")) {
        // Полная задача, как SAMPLE_EXPORT в scripts/snapshot_dno_tool.py.
        const QJsonObject task{
            {QStringLiteral("commands"), QJsonArray{QJsonObject{{QStringLiteral("text"), QStringLiteral("dnf -y upgrade")},
                                                                {QStringLiteral("type"), QStringLiteral("ssh")}}}},
            {QStringLiteral("description"), QStringLiteral("dnf upgrade")},
            {QStringLiteral("params"), QJsonArray()},
            {QStringLiteral("timeout"), 30}};
        auto *dialog = new dno::ExportCommandDialog(&window, task);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("cmdimportb64")) {
        auto *dialog = new dno::ImportCommandDialog(&window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("ansible")) {
        // Тот же текст, что SAMPLE_YAML в scripts/snapshot_dno_tool.py.
        auto *dialog = new dno::AnsibleImportDialog(window.coreData()->connection(), &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->input()->setPlainText(QStringLiteral("- hosts: all\n  become: true\n  tasks:\n"
                                                     "    - name: Установить nginx\n      dnf: {name: nginx, state: present}\n"
                                                     "    - name: Ядро\n      command: uname -r\n      register: kernel\n"
                                                     "    - name: Каталоги\n      file: {path: \"/srv/{{ item }}\", state: directory}\n"
                                                     "      loop: [www, logs]\n"
                                                     "    - name: Неизвестный\n      community.general.something: {x: 1}\n"));
        dialog->show();
    } else if (name == QLatin1String("thumbsettings")) {
        // Модальные окна со снимком настроек ядра, как из меню.
        window.showThumbnailSettings();
    } else if (name == QLatin1String("vncsettings") && arg == QLatin1String("thumbs")) {
        // Вкладка «Миниатюры» (лимиты подключений миниатюр VNC); только у клиента.
        dno::CoreConnection *connection = window.coreData()->connection();
        connection->get(QStringLiteral("/vnc/settings"), &window, [&window, connection](const dno::ApiResult &result) {
            auto *dialog = new dno::VncSettingsDialog(connection, result.object(), &window);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->showThumbnailsTab();
            dialog->show();
        });
    } else if (name == QLatin1String("vncsettings")) {
        window.showVncSettings();
    } else if (name == QLatin1String("veyonsettings")) {
        // Как пункт меню, но без ожидания закрытия окна; аргумент - номер вкладки окна dno-tool
        // (Установка, Ключи, WebAPI, Диагностика: снимки обеих программ снимаются с одним номером).
        auto *dialog = new dno::VeyonSettingsDialog(window.coreData()->connection(), &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        using Config = dno::VeyonConfigWidget;
        static const int pages[] = {Config::PageInstall, Config::PageKeys, Config::PageConnection, Config::PageDiagnostics};
        if (arg == QLatin1String("thumbs"))
            dialog->showThumbnailsTab();  // вкладка «Миниатюры», только у клиента
        else
            dialog->widget()->tabs()->setCurrentIndex(pages[qBound(0, arg.toInt(), 3)]);
        dialog->show();
    } else if (name == QLatin1String("toolbars")) {
        // Модальное окно: снимок и выход срабатывают внутри его цикла событий.
        window.showCustomToolbarsDialog();
    } else if (name == QLatin1String("paramshelp")) {
        auto *dialog = new dno::ParamsHelpDialog(&window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("info")) {
        // Как кнопка «Информация о задаче», но без ожидания закрытия окна.
        if (const std::optional<QJsonObject> task = window.taskCombo()->selectedTask()) {
            auto *dialog = new dno::BashViewerDialog(&window, dno::taskInfoText(*task, 0));
            dialog->setWindowTitle(QStringLiteral("Информация о выбранной команде"));
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->show();
        }
    } else if (name == QLatin1String("custom")) {
        // Хосты «Ученик 01» и «Ученик 02», как в scripts/snapshot_dno_tool.py.
        static dno::CustomCommandStore store;
        QList<dno::CommandHost> hosts;
        std::function<void(QStandardItem *)> collect = [&](QStandardItem *parent) {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                const QJsonObject host =
                    QJsonDocument::fromJson(child->data(dno::DeviceTreeView::HostJsonRole).toByteArray()).object();
                const QString hostName = host.value(QStringLiteral("name")).toString();
                if (hostName == QStringLiteral("Ученик 01") || hostName == QStringLiteral("Ученик 02"))
                    hosts.append({hostName, host.value(QStringLiteral("host")).toString()});
                collect(child);
            }
        };
        collect(window.tree()->treeModel()->invisibleRootItem());
        std::sort(hosts.begin(), hosts.end(),
                  [](const dno::CommandHost &a, const dno::CommandHost &b) { return a.name < b.name; });
        const int timeout = window.coreData()->section(QStringLiteral("ssh")).value(QStringLiteral("command_timeout")).toInt(30);
        auto *dialog = new dno::CustomCommandDialog(hosts, &store, timeout, &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    } else if (name == QLatin1String("device")) {
        std::function<QString(QStandardItem *)> find = [&](QStandardItem *parent) -> QString {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                if (child->text() == arg && !child->data(dno::DeviceTreeView::IidRole).toString().isEmpty())
                    return child->data(dno::DeviceTreeView::IidRole).toString();
                if (const QString found = find(child); !found.isEmpty())
                    return found;
            }
            return {};
        };
        const QString iid = find(window.tree()->treeModel()->invisibleRootItem());
        if (iid.isEmpty())
            window.addDevice({});
        else
            window.editHost(iid);
    } else if (name == QLatin1String("polkit")) {
        // «Редактор политик» хоста arg (политики - на тестовом SFTP-сервере снимков), выбрано первое действие.
        std::function<QString(QStandardItem *)> find = [&](QStandardItem *parent) -> QString {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                if (child->text() == arg && !child->data(dno::DeviceTreeView::IidRole).toString().isEmpty())
                    return child->data(dno::DeviceTreeView::IidRole).toString();
                if (const QString found = find(child); !found.isEmpty())
                    return found;
            }
            return {};
        };
        if (auto *editor = window.openPolkitEditor(find(window.tree()->treeModel()->invisibleRootItem()), false))
            QObject::connect(editor, &dno::PolkitEditorDialog::loaded, editor,
                             [editor] { editor->selectAction(QStringLiteral("org.mos.power.off")); });
    } else if (name == QLatin1String("kde")) {
        // «Настройки KDE» хоста arg (тестовый SSH-сервер снимков отвечает за KDE), выбран пользователь student.
        std::function<QString(QStandardItem *)> find = [&](QStandardItem *parent) -> QString {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                if (child->text() == arg && !child->data(dno::DeviceTreeView::IidRole).toString().isEmpty())
                    return child->data(dno::DeviceTreeView::IidRole).toString();
                if (const QString found = find(child); !found.isEmpty())
                    return found;
            }
            return {};
        };
        if (auto *dialog = window.openKdeConfig(find(window.tree()->treeModel()->invisibleRootItem()), false)) {
            auto selected = std::make_shared<bool>(false);
            QObject::connect(dialog, &dno::KdeConfigDialog::stateApplied, dialog, [dialog, selected] {
                if (!*selected && !dialog->busy() && dialog->userCombo()->count() > 1) {
                    *selected = true;
                    dialog->userCombo()->setCurrentIndex(1);
                }
            });
        }
    } else if (name == QLatin1String("cameras")) {
        // «Камеры ЕЦХД»; arg - режим вида (0 - список, 4 - сетка 2×2 и т. д.).
        dno::CamerasDialog *cameras = window.openCameras();
        const int mode = arg.toInt();
        QObject::connect(cameras, &dno::CamerasDialog::loaded, cameras, [cameras, mode] { cameras->setViewMode(mode); });
    } else if (name == QLatin1String("camerasettings")) {
        // «Настройки камер ЕЦХД» на вкладке arg.
        dno::CamerasDialog *cameras = window.openCameras();
        auto *settings = new dno::CameraSettingsDialog(window.connection(), cameras);
        const int tab = arg.toInt();
        QObject::connect(settings, &dno::CameraSettingsDialog::loaded, settings,
                         [settings, tab] { settings->tabs()->setCurrentIndex(tab); });
        settings->setWindowModality(Qt::NonModal);
        settings->show();
    } else if (name == QLatin1String("ffmpeg")) {
        window.openFFmpeg(false);
    } else if (name == QLatin1String("about")) {
        // «О программе» без музыки: снимки не играют звук.
        dno::ViewState().set(QStringLiteral("about_dialog"), QStringLiteral("music_muted"), true);
        window.openAbout(false);
    } else if (name == QLatin1String("nodes")) {
        // «Ноды (федерация)» с разделом nodes из настроек снимка.
        window.openNodeSettings(false);
    } else if (name == QLatin1String("agents")) {
        // «Агенты хостов» на вкладке arg.
        dno::AgentsDialog *agents = window.openAgents(false);
        const int tab = arg.toInt();
        QObject::connect(agents, &dno::AgentsDialog::loaded, agents, [agents, tab] {
            // В снимке видны все агенты, а не только ожидающие одобрения.
            agents->showAll()->setChecked(true);
            agents->tabs()->setCurrentIndex(tab);
        });
    } else if (name == QLatin1String("monitor")) {
        window.openResourceMonitor();
    } else if (name == QLatin1String("webserver")) {
        // «Веб-сервер управления» на вкладке arg.
        dno::WebServerDialog *web = window.openWebServer(false);
        const int tab = arg.toInt();
        QObject::connect(web, &dno::WebServerDialog::loaded, web, [web, tab] { web->tabs()->setCurrentIndex(tab); });
    } else if (name == QLatin1String("topology")) {
        // «Карта сети»; arg "run" - скан подсетей из настроек снимка (снимок позже, см. ниже).
        dno::TopologyMapDialog *map = window.openTopology();
        if (arg == QLatin1String("run"))
            QObject::connect(map, &dno::TopologyMapDialog::loaded, map, [map] { map->startScan(); });
    } else if (name == QLatin1String("disktools")) {
        // «Диски и резервные копии»: страница выбора инструмента.
        window.openDiskTools(false);
    } else if (name == QLatin1String("partitions")) {
        // «Редактор разделов» с разметкой-образцом первого хоста дерева и операцией в очереди.
        dno::DiskToolsDialog *tools = window.openDiskTools(false);
        dno::PartitionEditorDialog *editor = tools ? tools->openPartitionEditor() : nullptr;
        if (!editor)
            return;
        tools->resize(1220, 780);
        QString first;
        std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
            for (int row = 0; row < parent->rowCount() && first.isEmpty(); ++row) {
                QStandardItem *child = parent->child(row);
                const QString iid = child ? child->data(dno::DeviceTreeView::IidRole).toString() : QString();
                if (!iid.isEmpty())
                    first = iid;
                else if (child)
                    walk(child);
            }
        };
        walk(editor->hostTree()->treeModel()->invisibleRootItem());
        if (first.isEmpty())
            return;
        const QJsonObject preview = QJsonDocument::fromJson(R"json({"ok": true,
            "operations": [{"index": 0, "text": "Изменить размер /dev/sda3: 20,0 ГиБ -> 30,0 ГиБ", "error": "", "warnings": []}],
            "formats": ["ext4", "xfs", "btrfs", "vfat", "swap", ""],
            "types": {"gpt": [{"key": "linux", "code": "0FC63DAF-8483-4772-8E79-3D69D8477DE4", "text": "Данные Linux"}]},
            "flags": {"gpt": []},
            "disks": [{"path": "/dev/sda", "model": "Samsung SSD 870", "size": 128849018880, "table": "gpt", "reason": "",
              "table_reason": "Используются разделы: /dev/sda1, /dev/sda2",
              "free": [{"key": "free:/dev/sda:97341652992", "start": 97341652992, "size": 31507365888, "create": ""}],
              "partitions": [
                {"key": "/dev/sda1", "path": "/dev/sda1", "start": 1048576, "size": 629145600, "fstype": "vfat",
                 "label": "EFI", "mountpoints": ["/boot/efi"], "used": 25165824, "pending": [], "flags": [],
                 "type_name": "Системный раздел EFI", "type_key": "efi", "actions": {}},
                {"key": "/dev/sda2", "path": "/dev/sda2", "start": 630194176, "size": 64424509440, "fstype": "btrfs",
                 "label": "", "mountpoints": ["/", "/home"], "used": 21474836480, "pending": [], "flags": [],
                 "type_name": "Данные Linux", "type_key": "linux", "actions": {}},
                {"key": "/dev/sda3", "path": "/dev/sda3", "start": 65054703616, "size": 32212254720, "fstype": "ext4",
                 "label": "data", "mountpoints": [], "used": 5368709120, "flags": [], "fstab_mount": "/srv/data",
                 "pending": ["Изменить размер /dev/sda3: 20,0 ГиБ -> 30,0 ГиБ"],
                 "type_name": "Данные Linux", "type_key": "linux", "actions": {}}]}]})json")
                                        .object();
        editor->applyInspect(first, QJsonObject{{QStringLiteral("hostname"), QStringLiteral("teacher")}}, QStringLiteral("snapshot"));
        editor->addOperation({{QStringLiteral("op"), QStringLiteral("resize")}, {QStringLiteral("part"), QStringLiteral("/dev/sda3")},
                              {QStringLiteral("start"), qint64(65054703616)}, {QStringLiteral("size"), qint64(32212254720)}});
        editor->applyPreview(preview);
        editor->selectKey(QStringLiteral("/dev/sda3"));
    } else if (name == QLatin1String("clone")) {
        // «Клонирование разделов» с разметкой-образцом: первый хост дерева - источник (btrfs, EFI,
        // недоступный LVM), следующие два - цели. arg: plan - шаг «Цели и план» с планом-образцом.
        dno::CloneWizardDialog *dialog = window.openCloneWizard();
        if (!dialog)
            return;
        dialog->window()->resize(1180, 740);
        QStringList iids;
        std::function<void(QStandardItem *)> walk = [&](QStandardItem *parent) {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                const QString iid = child ? child->data(dno::DeviceTreeView::IidRole).toString() : QString();
                if (!iid.isEmpty())
                    iids.append(iid);
                else if (child)
                    walk(child);
            }
        };
        walk(dialog->sourceTree()->treeModel()->invisibleRootItem());
        if (iids.size() < 3)
            return;
        const QJsonObject source = QJsonDocument::fromJson(R"json({"hostname": "teacher", "disks": [{"path": "/dev/sda",
            "size": 128849018880, "table": "gpt", "model": "Samsung SSD 870", "usable": true,
            "free": [{"start": 118111600640, "size": 10736369664}], "partitions": [
            {"key": "/dev/sda1", "path": "/dev/sda1", "start": 1048576, "size": 629145600, "fstype": "vfat",
             "label": "EFI", "available": true, "method": "live", "mountpoints": ["/boot/efi"], "used": 25165824,
             "warnings": ["Раздел смонтирован на запись: копия снимается вживую"]},
            {"key": "/dev/sda2", "path": "/dev/sda2", "start": 630194176, "size": 4294967296, "fstype": "swap",
             "swap": true, "available": false, "reason": "swap не копируется"},
            {"key": "/dev/sda3", "path": "/dev/sda3", "start": 4925161472, "size": 85899345920, "fstype": "btrfs",
             "available": true, "method": "snapshot", "mountpoints": ["/", "/home"], "used": 23622320128, "system": true},
            {"key": "/dev/sda4", "path": "/dev/sda4", "start": 90824507392, "size": 21474836480, "fstype": "ext4",
             "label": "data", "available": true, "method": "ro-mount", "fstab_mount": "/srv/data", "used": 6442450944},
            {"key": "/dev/sda5", "path": "/dev/sda5", "start": 112299294720, "size": 5812305920,
             "fstype": "LVM2_member", "available": false, "reason": "Физический том LVM"}]}]})json")
                                       .object();
        const QJsonObject target = QJsonDocument::fromJson(R"json({"hostname": "pc", "disks": [{"path": "/dev/sda",
            "size": 256060514304, "table": "gpt", "model": "KINGSTON SA400", "usable": true,
            "free": [{"start": 128849018880, "size": 127210446848}], "partitions": [
            {"key": "/dev/sda1", "path": "/dev/sda1", "start": 1048576, "size": 629145600, "fstype": "vfat",
             "available": true, "mountpoints": ["/boot/efi"], "used": 25165824},
            {"key": "/dev/sda2", "path": "/dev/sda2", "start": 630194176, "size": 107374182400, "fstype": "btrfs",
             "available": true, "system": true, "mountpoints": ["/"], "used": 32212254720},
            {"key": "/dev/sda3", "path": "/dev/sda3", "start": 108004524032, "size": 20844494848, "fstype": "ext4",
             "label": "data", "available": true, "used": 1073741824}]}]})json")
                                       .object();
        dialog->sourceTree()->hostItem(iids.at(0))->setCheckState(Qt::Checked);
        dialog->applyInspect(iids.at(0), source);
        dialog->setPartitionSelected(QStringLiteral("/dev/sda3"), true);
        dialog->setPartitionSelected(QStringLiteral("/dev/sda4"), true);
        dialog->setPartitionSelected(QStringLiteral("/dev/sda2"), true);
        if (arg != QLatin1String("plan"))
            return;
        dialog->targetTree()->hostItem(iids.at(1))->setCheckState(Qt::Checked);
        dialog->targetTree()->hostItem(iids.at(2))->setCheckState(Qt::Checked);
        dialog->applyInspect(iids.at(1), target);
        dialog->applyInspect(iids.at(2), target);
        dialog->setPage(dno::CloneWizardDialog::TargetsPage);
        QString plan = QStringLiteral(R"json({"plan_hash": "sample", "targets": [%1, %2]})json");
        const QString rows = QStringLiteral(R"json({"iid": "%1", "ok_rows": 3, "reason": "", "rows": [
            {"key": "/dev/sda3", "kind": "fs", "fstype": "btrfs", "action": "free", "choice": "free:/dev/sda:128849018880",
             "disk": "/dev/sda", "start": 128849018880, "size": 85899345920, "min_size": 28890316800, "mount": "",
             "choices": [{"value": "free:/dev/sda:128849018880", "text": "Свободное место /dev/sda (118,5 ГБ)", "enabled": true},
                         {"value": "shrink:/dev/sda2", "text": "Взять у системного /dev/sda2 (btrfs, можно до 60 ГБ)", "enabled": true},
                         {"value": "skip", "text": "Не переносить", "enabled": true}]},
            {"key": "/dev/sda4", "kind": "fs", "fstype": "ext4", "label": "data", "action": "replace",
             "choice": "replace:/dev/sda3", "device": "/dev/sda3", "size": 20844494848, "min_size": 7354048512,
             "mount": "/srv/data", "warnings": ["Данные /dev/sda3 (ext4, data) будут уничтожены"],
             "choices": [{"value": "replace:/dev/sda3", "text": "Заменить /dev/sda3 (ext4, data)", "enabled": true},
                         {"value": "free:/dev/sda:214748364800", "text": "Свободное место /dev/sda", "enabled": true},
                         {"value": "skip", "text": "Не переносить", "enabled": true}]},
            {"key": "/dev/sda2", "kind": "swap", "swap": true, "action": "free", "choice": "free:/dev/sda:214748364800",
             "disk": "/dev/sda", "start": 214748364800, "size": 4294967296, "min_size": 4294967296,
             "choices": [{"value": "free:/dev/sda:214748364800", "text": "Свободное место /dev/sda", "enabled": true},
                         {"value": "skip", "text": "Не переносить", "enabled": true}]}]})json");
        plan = plan.arg(rows.arg(iids.at(1)), rows.arg(iids.at(2)));
        dialog->applyPlan(QJsonDocument::fromJson(plan.toUtf8()).object());
        dialog->showPlanFor(iids.at(1));
    } else if (name == QLatin1String("snapshots")) {
        // «Снимки ФС» с деревом хостов снимка. arg: scan - поиск на хостах папки «Лаборатория» и выбор снимков,
        // run - затем создание снимка (ход в строках), deploy - окно развёртывания папки пользователя
        // (архивы - каталог DNO_SNAPSHOT_ARCHIVES).
        dno::SnapshotsDialog *dialog = window.openSnapshots();
        if (!dialog || arg.isEmpty())
            return;
        dialog->window()->resize(1100, 660);
        QStandardItem *root = dialog->tree()->treeModel()->invisibleRootItem();
        for (int row = 0; row < root->rowCount(); ++row) {
            if (root->child(row)->text() == QStringLiteral("Лаборатория")) {
                root->child(row)->setCheckState(Qt::Checked);
                dialog->tree()->expand(root->child(row)->index());
            }
        }
        if (arg == QLatin1String("deploy")) {
            dialog->setArchiveDirectory(qEnvironmentVariable("DNO_SNAPSHOT_ARCHIVES"));
            dno::ProfileDeployDialog *deploy = dialog->createDeployDialog(nullptr);
            deploy->setAttribute(Qt::WA_DeleteOnClose);
            QObject::connect(deploy, &dno::ProfileDeployDialog::loaded, deploy, [deploy] {
                if (deploy->archives()->topLevelItemCount() > 1)
                    deploy->archives()->setCurrentItem(deploy->archives()->topLevelItem(1));
            });
            dialog->window()->hide();
            deploy->show();
            return;
        }
        // Снимок «run» снимается посреди операции: выход после снимка не спрашивает, закрывать ли окно.
        if (arg == QLatin1String("run"))
            qApp->setProperty("dnoQuitting", true);
        dialog->runAction(QStringLiteral("scan"));
        QTimer::singleShot(1500, dialog, [dialog, arg] {
            for (const dno::CheckedHost &host : dialog->tree()->checkedHosts()) {
                const QStringList root = dialog->snapshotIds(host.iid, QStringLiteral("root"));
                const QStringList home = dialog->snapshotIds(host.iid, QStringLiteral("home"));
                if (!root.isEmpty())
                    dialog->setChoice(host.iid, QStringLiteral("root"), root.first());
                if (!home.isEmpty() && host.host.value(QStringLiteral("name")).toString().endsWith(QLatin1Char('1')))
                    dialog->setChoice(host.iid, QStringLiteral("home"), home.first());
            }
            if (arg == QLatin1String("run"))
                dialog->runAction(QStringLiteral("create"),
                                  QJsonObject{{QStringLiteral("name"), QStringLiteral("Перед уроком")},
                                              {QStringLiteral("targets"), QJsonArray{QStringLiteral("root"), QStringLiteral("home")}}});
        });
    } else if (name == QLatin1String("diagnostics")) {
        // «Диагностика» с деревом хостов снимка.
        window.openDiagnostics(false);
    } else if (name == QLatin1String("pinger")) {
        // «Ping-мониторинг» со списком из настроек снимка; arg "run" - добавить 127.0.0.1 и начать опрос.
        if (dno::PingerDialog *pinger = window.openPinger(false); pinger && arg == QLatin1String("run")) {
            QObject::connect(pinger, &dno::PingerDialog::loaded, pinger, [pinger] {
                pinger->newHostInput()->setText(QStringLiteral("127.0.0.1"));
                pinger->addHostButton()->click();
                pinger->toggleButton()->click();
            });
        }
    } else if (name == QLatin1String("recording")) {
        // «Удалённая запись» хоста arg: окно сразу после открытия, без обращения к хосту.
        std::function<QString(QStandardItem *)> find = [&](QStandardItem *parent) -> QString {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                if (child->text() == arg && !child->data(dno::DeviceTreeView::IidRole).toString().isEmpty())
                    return child->data(dno::DeviceTreeView::IidRole).toString();
                if (const QString found = find(child); !found.isEmpty())
                    return found;
            }
            return {};
        };
        window.openRemoteRecording(find(window.tree()->treeModel()->invisibleRootItem()));
    } else if (name == QLatin1String("deviceinfo")) {
        // Карточка устройства хоста arg (сбор идёт к недоступному адресу снимка).
        std::function<QString(QStandardItem *)> find = [&](QStandardItem *parent) -> QString {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                if (child->text() == arg && !child->data(dno::DeviceTreeView::IidRole).toString().isEmpty())
                    return child->data(dno::DeviceTreeView::IidRole).toString();
                if (const QString found = find(child); !found.isEmpty())
                    return found;
            }
            return {};
        };
        window.openDeviceInfo(find(window.tree()->treeModel()->invisibleRootItem()));
    } else if (name == QLatin1String("vncviewer")) {
        // Окно VNC хоста «Учитель» (поддельный kmsvnc из scripts/snapshots.ps1), панель закреплена.
        std::function<QString(QStandardItem *)> find = [&](QStandardItem *parent) -> QString {
            for (int row = 0; row < parent->rowCount(); ++row) {
                QStandardItem *child = parent->child(row);
                if (child->text() == QStringLiteral("Учитель") &&
                    !child->data(dno::DeviceTreeView::IidRole).toString().isEmpty())
                    return child->data(dno::DeviceTreeView::IidRole).toString();
                if (const QString found = find(child); !found.isEmpty())
                    return found;
            }
            return {};
        };
        const QString iid = find(window.tree()->treeModel()->invisibleRootItem());
        if (QStandardItem *folder = window.tree()->folderByPath({QStringLiteral("Класс 101")}))
            folder->setCheckState(Qt::Checked);
        window.handleVncAction(iid, QStringLiteral("control"));
        if (dno::VncViewerWindow *viewer = dno::findVncViewer(iid))
            viewer->panel()->pinButton()->setChecked(true);
    } else if (name == QLatin1String("sftp")) {
        // Окно «Обмен файлами» хоста «Локальный» (тестовый SFTP-сервер scripts/snapshots.ps1);
        // локальная панель переходит в каталог local профиля, когда сеанс уже есть.
        if (QStandardItem *folder = window.tree()->folderByPath({QStringLiteral("Серверы")}))
            folder->setCheckState(Qt::Checked);
        QString iid;
        for (const dno::CheckedHost &host : window.tree()->checkedHosts()) {
            if (host.host.value(QStringLiteral("name")).toString() == QStringLiteral("Локальный"))
                iid = host.iid;
        }
        QTimer::singleShot(1500, &window, [] {
            for (QWidget *top : QApplication::topLevelWidgets()) {
                if (auto *sftp = qobject_cast<dno::SftpDialog *>(top))
                    sftp->localPanel()->navigate(dno::localChildPath(dno::localHomePath(), QStringLiteral("local")));
            }
        });
        if (arg == QLatin1String("term")) {
            // Встроенный терминал: приглашение тестовой оболочки.
            QTimer::singleShot(2000, &window, [] {
                for (QWidget *top : QApplication::topLevelWidgets()) {
                    if (auto *sftp = qobject_cast<dno::SftpDialog *>(top))
                        sftp->terminalAction()->setChecked(true);
                }
            });
        }
        window.openSftp(iid, false);
    } else if (name == QLatin1String("wizard")) {
        // Мастер настройки на шаге arg (переход без проверки текущего шага).
        auto *wizard = new dno::SetupWizardDialog(window.connection(), window.coreData(), &window);
        QObject::connect(wizard, &dno::SetupWizardDialog::ready, wizard,
                         [wizard, arg] { QTimer::singleShot(500, wizard, [wizard, arg] { wizard->showStep(arg); }); });
        wizard->show();
    } else if (name == QLatin1String("sftpinfo")) {
        (new dno::RemoteFileInfoDialog(QStringLiteral("/etc/notes.txt"), 0100644, &window))->show();
    } else if (name == QLatin1String("sftpview")) {
        // Редактор удалённого файла без соединения: содержимое уже загружено
        // (то же, что SAMPLE_REMOTE_FILE в scripts/snapshot_dno_tool.py).
        auto *editor = new dno::RemoteFilePreviewDialog(QStringLiteral("setup.sh"), QStringLiteral("/root/setup.sh"), nullptr,
                                                        QString(), &window);
        editor->loadContent(QStringLiteral("#!/bin/bash\n# Установка\nset -e\necho \"Привет\"\nfor host in a b; do\n"
                                            "  ping -c1 \"$host\"\ndone\n").toUtf8());
        editor->show();
    } else if (name == QLatin1String("scanner")) {
        // Аргумент: пусто - окно как из меню, adv - раскрыто «Дополнительно», results - итоги
        // как SAMPLE_SCAN в scripts/snapshot_dno_tool.py после завершённого скана.
        window.showScannerDialog();
        dno::IPScannerDialog *dialog = window.scannerDialog();
        if (arg == QLatin1String("adv")) {
            dialog->advancedToggle()->setChecked(true);
        } else if (arg == QLatin1String("results")) {
            const QJsonArray items = QJsonDocument::fromJson(QStringLiteral(R"json([
                {"host": "192.168.50.1", "hostname": "router.lan", "online": true, "ports": [22, 80, 443],
                 "mac_address": "aa:bb:cc:00:00:01", "device_type": "Роутер", "type_reason": "Порты 22/80/443",
                 "state": "done", "icon": "topo_router"},
                {"host": "192.168.50.10", "hostname": "pc-10", "online": true, "ports": [22],
                 "mac_address": "aa:bb:cc:00:00:10", "device_type": "Компьютер (Linux)", "type_reason": "TTL 64, OpenSSH",
                 "state": "done", "icon": "topo_linux"},
                {"host": "192.168.50.20", "hostname": "", "online": true, "ports": ["icmp"],
                 "mac_address": "aa:bb:cc:00:00:20", "device_type": "Принтер", "type_reason": "OUI HP",
                 "state": "done", "icon": "topo_printer"},
                {"host": "192.168.50.30", "hostname": "win-30", "online": true, "ports": [135, 445, 3389],
                 "mac_address": "", "device_type": "Компьютер (Windows)", "type_reason": "RPC/SMB/RDP",
                 "state": "done", "icon": "topo_pc"}])json").toUtf8()).array();
            dialog->ipInput()->setText(QStringLiteral("192.168.50.0/24"));
            dialog->simulateScan(items, 254, 254, static_cast<int>(items.size()));
            dialog->resultsTree()->hosts().value(QStringLiteral("192.168.50.10"))->setCheckState(Qt::Checked);
        }
    } else if (name == QLatin1String("scannerports")) {
        // Порты из настроек ядра, как у окна сканера.
        auto *scanner = new dno::IPScannerDialog(window.coreData()->connection(), &window);
        QObject::connect(scanner, &dno::IPScannerDialog::loaded, &window, [&window, scanner] {
            auto *dialog = new dno::PortsEditorDialog(scanner->ports(), &window);
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->show();
        });
    } else if (name == QLatin1String("scannerdups")) {
        // Как SAMPLE_DUPLICATES в scripts/snapshot_dno_tool.py.
        auto *dialog = new dno::ScannerDuplicatesDialog(
            {{0, QStringLiteral("pc-10"), QStringLiteral("192.168.50.10 : 22"), QStringLiteral("Класс 101")},
             {2, QStringLiteral("192.168.50.20"), QStringLiteral("192.168.50.20 : 22"),
              QStringLiteral("Корень; Класс 101 / Ряд 1")}},
            2, QStringLiteral("Корень"), &window);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->show();
    }
}

} // namespace

// Тело программы. В обычной сборке его вызывает main, в раскладке с загрузчиком
// (DNO_SPLIT_LAYOUT) - загрузчик через экспортируемую dnoRunApp.
static int runApp(int argc, char *argv[])
{
    QApplication app(argc, argv);
    // Кнопки стандартных диалогов Qt - по-русски.
    dno::installQtTranslation(app);
    QApplication::setOrganizationName(QStringLiteral("DNO"));
    QApplication::setApplicationName(QStringLiteral("DNOTool"));
    // applicationDisplayName не задаётся: Qt дописал бы его к заголовку окна.
    QApplication::setApplicationVersion(QStringLiteral(DNO_CLIENT_VERSION));
    QApplication::setQuitOnLastWindowClosed(false);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Клиент dno-tool"));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption noSpawn(QStringLiteral("no-spawn"), QStringLiteral("Не запускать ядро, только подключаться"));
    const QCommandLineOption snapshot(QStringLiteral("snapshot"),
                                      QStringLiteral("Сохранить снимок главного окна в файл и выйти (проверка вида)"),
                                      QStringLiteral("png"));
    const QCommandLineOption snapshotCheck(QStringLiteral("snapshot-check"),
                                           QStringLiteral("Перед снимком отметить папку верхнего уровня"),
                                           QStringLiteral("папка"));
    const QCommandLineOption snapshotDialog(
        QStringLiteral("snapshot-dialog"),
        QStringLiteral("Вместо главного окна снять окно: config[:вкладка], credentials, device:<имя хоста>, iprange, sshkeys, knownhosts"),
        QStringLiteral("окно"));
    // Перезапуск после смены места хранения: прежний процесс ещё держит блокировку.
    const QCommandLineOption waitLock(QStringLiteral("wait-lock"), QStringLiteral("Подождать завершения прежнего запуска"));
    // Служебный режим: значок трея для клиента с правами администратора (ui/main/tray.h).
    QCommandLineOption trayHelper(QStringLiteral("tray-helper"), QStringLiteral("Показывать значок в трее для родительского процесса"));
    trayHelper.setFlags(QCommandLineOption::HiddenFromHelp);
    parser.addOption(trayHelper);
    parser.addOption(waitLock);
    parser.addOption(noSpawn);
    parser.addOption(snapshot);
    parser.addOption(snapshotCheck);
    parser.addOption(snapshotDialog);
    parser.process(app);
    if (parser.isSet(trayHelper))
        return dno::runTrayHelper();

    // Запуск от root (pkexec, sudo): файлы программы создаются от имени пользователя сеанса.
    dno::sessionuser::adoptForThread();
    // Диалоги файлов от root - собственные Qt, а не платформенные: диалог KDE работает через KIO,
    // а его вспомогательным процессам нужен каталог XDG_RUNTIME_DIR и сессионная шина, которые
    // принадлежат пользователю и процессу root недоступны («Не удалось создать сокет для запуска
    // вспомогательного процесса ввода-вывода для протокола tags»). Диалог Qt читает файлы
    // в GUI-потоке, то есть правами пользователя сеанса.
    if (dno::sessionuser::elevated())
        QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);

    const QString base = dno::paths::dataDir();
    QDir().mkpath(base);
    if (parser.isSet(snapshot)) {
        // Снимок: вид окон из пустого файла, настоящий config.conf пользователя не трогается.
        dno::ViewState::setFileName(base + QStringLiteral("/core/view-state.conf"));
    }

    // Один запуск на пользователя: тот же QLockFile, что у прежней версии (общие настройки
    // вида окон QSettings).
    QLockFile lock(dno::paths::dnoToolLockFile(base));
    lock.setStaleLockTime(0);
    // Повторный запуск показывает окно работающего: оно могло быть спрятано в трей.
    dno::SingleInstance instance(dno::paths::dnoToolLockFile(base));
    if (!parser.isSet(snapshot)) {
        if (!dno::SingleInstance::acquire(lock, parser.isSet(waitLock) ? 15'000 : 0)) {
            if (instance.requestShow())
                return 0;
            qint64 pid = 0;
            QString host, appName;
            lock.getLockInfo(&pid, &host, &appName);
            QMessageBox::warning(nullptr, QStringLiteral("DNO Tool"),
                                 QStringLiteral("Программа уже запущена (PID %1), но не отвечает. "
                                                "Завершите этот процесс и запустите программу снова.").arg(pid));
            return 1;
        }
        instance.listen();
    }

    // Данные - пользовательские или системные (системные - только с правами администратора).
    const dno::StorageLocation storage = parser.isSet(snapshot) ? dno::StorageLocation{QStringLiteral("user"), base, {}}
                                                                 : dno::resolveStorage();
    dno::UiSettings settings = dno::readUiSettings();
    // Декодер и вывод видео камер - до первого QMediaPlayer или QAudioSink (музыка «О программе»):
    // Qt Multimedia читает типы устройств декодирования один раз, при загрузке плагина FFmpeg.
    {
        const QJsonObject cameraView = dno::cameraViewSettings();
        dno::preparePreviewDecoding(cameraView.value(QStringLiteral("preview_decoding")).toString());
        dno::setCameraGpuOutputPreferred(cameraView.value(QStringLiteral("preview_output")).toString() != QLatin1String("cpu"));
    }
    // Снимки окон мастер первого запуска не открывают.
    settings.firstRunWizard = !parser.isSet(QStringLiteral("snapshot"));
    dno::applyTheme(app, settings.theme);
    dno::icons::setTheme(settings.iconTheme);
    app.setWindowIcon(QIcon(dno::assetPath(QStringLiteral("icons/favicon.ico"))));

    std::optional<dno::CoreLauncher> launcher;
    if (!parser.isSet(noSpawn))
        launcher.emplace(storage.base);

    dno::CoreConnection connection(storage.base, launcher);
    dno::MainWindow window(&connection, settings);
    window.show();
    QObject::connect(&instance, &dno::SingleInstance::showRequested, &window, [&window] {
        window.setWindowState(window.windowState() & ~Qt::WindowMinimized);
        window.show();
        window.raise();
        window.activateWindow();
    });
    window.setStorageNotice(storage.reason);
    connection.start();

    if (parser.isSet(snapshot)) {
        // Снимок (scripts/snapshots.ps1): ждём данные и статусы.
        const QString path = parser.value(snapshot);
        const QString folder = parser.value(snapshotCheck);
        if (!folder.isEmpty()) {
            // Дерево приходит после подключения к ядру: ждать папку, проверяя раз в 200 мс.
            auto *poll = new QTimer(&window);
            QObject::connect(poll, &QTimer::timeout, &window, [&window, folder, poll] {
                if (QStandardItem *item = window.tree()->folderByPath({folder})) {
                    item->setCheckState(Qt::Checked);
                    poll->stop();
                }
            });
            poll->start(200);
        }
        const QString dialog = parser.value(snapshotDialog);
        if (dialog == QLatin1String("thumbnails") || dialog.startsWith(QLatin1String("thumbnails:"))) {
            // Главное окно с миниатюрами: режим включается кнопкой «Вида», снимок позже;
            // «thumbnails:N» задаёт размер плиток (ползунок «Размер»).
            const int size = dialog.section(QLatin1Char(':'), 1).toInt();
            QTimer::singleShot(3500, &window, [&window, size] {
                auto *view = window.viewToolbar();
                if (size > 0) {
                    view->setIconSizeValue(size);
                    emit view->iconSizeChanged(view->iconSize());
                }
                view->thumbnails->setChecked(true);
            });
            QTimer::singleShot(16000, &window, [&window, path] {
                window.grab().save(path);
                QApplication::quit();
            });
        } else if (dialog.startsWith(QLatin1String("recordingmark:"))) {
            // Главное окно, у хоста «recordingmark:<имя>» красный значок записи: показана запись
            // трансляции на этот компьютер (элемент события recording.local).
            const QString hostName = dialog.section(QLatin1Char(':'), 1);
            const auto mark = [&window, hostName] {
                std::function<QString(QStandardItem *)> find = [&](QStandardItem *parent) -> QString {
                    for (int row = 0; row < parent->rowCount(); ++row) {
                        QStandardItem *child = parent->child(row);
                        if (child->text() == hostName && !child->data(dno::DeviceTreeView::IidRole).toString().isEmpty())
                            return child->data(dno::DeviceTreeView::IidRole).toString();
                        if (const QString found = find(child); !found.isEmpty())
                            return found;
                    }
                    return {};
                };
                const QString iid = find(window.tree()->treeModel()->invisibleRootItem());
                if (auto *store = window.findChild<dno::HostInfoStore *>(); store && !iid.isEmpty())
                    store->setLocalRecordings(QJsonArray{QJsonObject{
                        {QStringLiteral("iid"), iid}, {QStringLiteral("active"), true},
                        {QStringLiteral("status"), QStringLiteral("recording")},
                        {QStringLiteral("path"), QStringLiteral("C:/Records/%1.mkv").arg(hostName)}}});
            };
            QTimer::singleShot(4000, &window, mark);
            QTimer::singleShot(8000, &window, mark);
            QTimer::singleShot(10000, &window, [&window, path] {
                window.grab().save(path);
                QApplication::quit();
            });
        } else if (!dialog.isEmpty()) {
            // Окно открывается, когда данные ядра уже пришли; снимок - через 3 с после этого.
            QTimer::singleShot(4000, &window, [&window, dialog] { openSnapshotDialog(window, dialog); });
            // Скан карты сети идёт дольше открытия окна: снимок через 1,5 с после завершения скана
            // (запасной срок - 10 минут).
            const bool topologyRun = dialog == QLatin1String("topology:run");
            if (topologyRun) {
                QTimer::singleShot(4500, &window, [&window, path] {
                    auto *map = window.findChild<dno::TopologyMapDialog *>();
                    if (!map)
                        return;
                    QObject::connect(map, &dno::TopologyMapDialog::scanFinished, map, [map, path] {
                        QTimer::singleShot(1500, map, [map, path] {
                            map->grab().save(path);
                            // Вся сцена карты крупно: в окне большая карта слишком мелкая.
                            const QString scenePath = qEnvironmentVariable("DNO_TOPOLOGY_SCENE_SHOT");
                            auto *view = map->findChild<QGraphicsView *>();
                            if (view && !scenePath.isEmpty()) {
                                const QRectF bounds = view->scene()->itemsBoundingRect().adjusted(-40, -40, 40, 40);
                                const double scale = std::min(1.0, 7000.0 / std::max(bounds.width(), bounds.height()));
                                QImage image((bounds.size() * scale).toSize(), QImage::Format_ARGB32_Premultiplied);
                                image.fill(view->palette().color(QPalette::Base));
                                QPainter painter(&image);
                                painter.setRenderHint(QPainter::Antialiasing);
                                view->scene()->render(&painter, QRectF(QPointF(), QSizeF(image.size())), bounds);
                                painter.end();
                                image.save(scenePath);
                            }
                            QApplication::quit();
                        });
                    });
                });
            }
            // Создание снимков в «Снимки ФС»: снимок окна посреди хода операции.
            const int grabDelay = topologyRun ? 600000 : dialog == QLatin1String("snapshots:run") ? 14000 : 7000;
            QTimer::singleShot(grabDelay, &window, [path] {
                // Выход без вопросов окон (очередь редактора разделов, идущие операции).
                qApp->setProperty("dnoQuitting", true);
                // Окна верхнего уровня: окно результата и параметров - без родителя.
                for (QWidget *top : QApplication::topLevelWidgets()) {
                    if (auto *viewer = qobject_cast<dno::VncViewerWindow *>(top); viewer && viewer->isVisible()) {
                        viewer->grab().save(path);
                        break;
                    }
                    auto *open = qobject_cast<QDialog *>(top);
                    if (open && open->isVisible()) {
                        open->grab().save(path);
                        QApplication::quit();
                        return;
                    }
                }
                // Окно-виджет (камеры, мониторинг) снимается, если диалога нет.
                for (QWidget *top : QApplication::topLevelWidgets()) {
                    if ((qobject_cast<dno::CamerasDialog *>(top) || qobject_cast<dno::ResourceMonitorDialog *>(top))
                        && top->isVisible()) {
                        top->grab().save(path);
                        break;
                    }
                }
                QApplication::quit();
            });
        } else {
            QTimer::singleShot(8000, &window, [&window, path] {
                window.grab().save(path);
                QApplication::quit();
            });
        }
    }
    const int code = QApplication::exec();
    connection.stop();
    return code;
}

#ifdef DNO_APP_LIBRARY
// Единственный экспорт библиотеки клиента: сигнатура на C, чтобы загрузчик не зависел
// от компилятора и библиотеки C++ клиента.
extern "C" Q_DECL_EXPORT int dnoRunApp(int argc, char *argv[])
{
    return runApp(argc, argv);
}
#else
int main(int argc, char *argv[])
{
    return runApp(argc, argv);
}
#endif
