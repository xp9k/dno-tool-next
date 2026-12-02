"""Снимок главного окна dno-tool для сравнения с dno-tool (scripts/snapshots.ps1).

Запускается интерпретатором dno-tool:
`python snapshot_dno_tool.py <корень dno-tool> <png> [папка] [окно]`.
Профиль (USERPROFILE/HOME) задаёт вызывающий скрипт; вид окон пишется во временный INI,
реестр пользователя не трогается. Через 3 с отмечается папка верхнего уровня, через 8 с
сохраняется снимок. С аргументом «окно» (config[:вкладка], credentials, device:<имя хоста>,
iprange, sshkeys, knownhosts, result, params - как --snapshot-dialog клиента) через 4 с открывается это окно и через 7 с
снимается оно.
"""

from __future__ import annotations

import os
import sys

# Данные окон результата и параметров - те же, что у --snapshot-dialog клиента (main.cpp).
SAMPLE_OUTPUT = (
    "Обновление пакетов\r\n"
    "Загрузка: 100%\r\n"
    "пакет\tверсия\tрепозиторий\r\n"
    "kernel\t6.1.0\tmain\r\n"
    + "длинная строка " * 12
    + "\r\nГотово.\r\n"
)
SAMPLE_PARAMS = ["Адрес", "Пароль root", "file:Архив"]
SAMPLE_IMPORT_STATS = {"total_imported": 5, "updated": 2, "added": 3, "added_categories": 1, "duplicate_iids": 1}
SAMPLE_CONFLICTS = [
    {"local_name": "Обновить", "imported_name": "Обновить систему", "local_path": ["Обслуживание"],
     "imported_path": ["Сервис", "Пакеты"]},
    {"local_name": "Пинг", "imported_name": "Пинг", "local_path": [], "imported_path": ["Сеть"]},
]
SAMPLE_BASH = 'dnf -y upgrade\necho "%param1%"'
SAMPLE_SFTP = "%param3%::%login%@%hostname%:%active_home%/%param3:filename%"
SAMPLE_EXPORT = {"commands": [{"text": "dnf -y upgrade", "type": "ssh"}], "description": "dnf upgrade",
                 "params": [], "timeout": 30}
SAMPLE_YAML = (
    "- hosts: all\n"
    "  become: true\n"
    "  tasks:\n"
    "    - name: Установить nginx\n"
    "      dnf: {name: nginx, state: present}\n"
    "    - name: Ядро\n"
    "      command: uname -r\n"
    "      register: kernel\n"
    "    - name: Каталоги\n"
    "      file: {path: \"/srv/{{ item }}\", state: directory}\n"
    "      loop: [www, logs]\n"
    "    - name: Неизвестный\n"
    "      community.general.something: {x: 1}\n"
)
# Итоги скана для окна сканера (как SAMPLE_SCAN в main.cpp клиента).
SAMPLE_SCAN = [
    {"host": "192.168.50.1", "hostname": "router.lan", "ports": [22, 80, 443], "mac_address": "aa:bb:cc:00:00:01",
     "device_type": "Роутер", "type_reason": "Порты 22/80/443"},
    {"host": "192.168.50.10", "hostname": "pc-10", "ports": [22], "mac_address": "aa:bb:cc:00:00:10",
     "device_type": "Компьютер (Linux)", "type_reason": "TTL 64, OpenSSH"},
    {"host": "192.168.50.20", "hostname": "", "ports": ["icmp"], "mac_address": "aa:bb:cc:00:00:20",
     "device_type": "Принтер", "type_reason": "OUI HP"},
    {"host": "192.168.50.30", "hostname": "win-30", "ports": [135, 445, 3389], "mac_address": "",
     "device_type": "Компьютер (Windows)", "type_reason": "RPC/SMB/RDP"},
]
SAMPLE_DUPLICATES = [
    (0, "pc-10", "192.168.50.10 : 22", "Класс 101"),
    (2, "192.168.50.20", "192.168.50.20 : 22", "Корень; Класс 101 / Ряд 1"),
]


# Содержимое удалённого файла для снимка редактора (то же в client/src/main.cpp).
SAMPLE_REMOTE_FILE = "#!/bin/bash\n# Установка\nset -e\necho \"Привет\"\nfor host in a b; do\n  ping -c1 \"$host\"\ndone\n"


def main() -> int:
    root, out = sys.argv[1], sys.argv[2]
    # «-» вместо пустой строки: PowerShell 5.1 не передаёт программам пустые аргументы.
    folder = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] != "-" else ""
    dialog_spec = sys.argv[4] if len(sys.argv) > 4 else ""
    sys.path.insert(0, root)
    os.chdir(root)

    from PySide6 import QtCore
    from PySide6.QtCore import QTimer, Qt

    # ViewState dno-tool создаёт QSettings(org, app), а этот конструктор всегда пишет в
    # реестр и не видит setDefaultFormat. Подмена класса до импорта dno-tool направляет
    # его во временный INI: реестр пользователя не меняется.
    original = QtCore.QSettings
    ini_dir = os.path.join(os.path.expanduser("~"), "qsettings")
    original.setPath(original.Format.IniFormat, original.Scope.UserScope, ini_dir)

    class IniSettings(original):
        def __init__(self, *args, **kwargs):
            if len(args) >= 2 and all(isinstance(a, str) for a in args[:2]) and not kwargs:
                super().__init__(original.Format.IniFormat, original.Scope.UserScope, args[0], args[1])
            else:
                super().__init__(*args, **kwargs)

    QtCore.QSettings = IniSettings
    # У клиента секции нод по умолчанию скрыты, у dno-tool показаны: снимки сравниваются без них.
    IniSettings("DNO", "DNOTool").setValue("ViewState/main_window", {"tree_show_nodes": False})
    from PySide6.QtWidgets import QApplication

    from src import __version__
    from src.di import get_container
    from src.services import initialize_services

    initialize_services(get_container())
    app = QApplication([])
    # Платформа offscreen нужна только этому процессу. Программы Veyon в Windows с ней
    # ничего не выводят (veyon-cli) или зависают (veyon-wcli): без этого у dno-tool в
    # снимке пропадали бы панель Veyon и данные окна «Настройки Veyon».
    if sys.platform == "win32":
        os.environ.pop("QT_QPA_PLATFORM", None)
    from src.config import config
    from src.ui.theme_manager import FALLBACK_THEME_ID, apply_theme
    from src.views.main_window import MainWindow

    apply_theme(app, config.app.theme or FALLBACK_THEME_ID)
    window = MainWindow()
    window.setWindowTitle(f"DNO Tool v{__version__}")
    window.resize(1000, 800)
    window.show()

    def check() -> None:
        model = window.treeview._model
        stack = [model.invisibleRootItem()]
        while stack:
            item = stack.pop()
            for row in range(item.rowCount()):
                child = item.child(row)
                if child is None:
                    continue
                if child.text() == folder and child.isCheckable():
                    # Как щелчок по флажку: каскад и наполнение списка dno-tool идут из
                    # CustomTreeItemModel.setData, item.setCheckState их обходит.
                    model.setData(child.index(), Qt.CheckState.Checked, Qt.ItemDataRole.CheckStateRole)
                    return
                stack.append(child)

    opened: list = []

    def open_dialog() -> None:
        from PySide6.QtWidgets import QTabWidget

        name, _, arg = dialog_spec.partition(":")
        if name == "config":
            from src.ui.dialogs.common.common import ConfigDialog

            dialog = ConfigDialog(window)
            if arg:
                dialog.findChild(QTabWidget).setCurrentIndex(int(arg))
        elif name == "credentials":
            from src.ui.dialogs.tools.credentials import CredentialsDialog

            dialog = CredentialsDialog(window)
        elif name == "sshkeys":
            from src.ui.dialogs.common.ssh_manage import SSHManageDialog

            dialog = SSHManageDialog(window)
        elif name == "knownhosts":
            from src.ui.dialogs.tools.known_hosts import KnownHostsDialog

            dialog = KnownHostsDialog(os.path.join(os.path.expanduser("~"), ".ssh", "known_hosts"), window)
        elif name == "iprange":
            from src.ui.dialogs.common.ip_range import IpRangeDialog

            dialog = IpRangeDialog(window)
        elif name == "result":
            from src.ui.dialogs.command.result import CommandResultDialog

            dialog = CommandResultDialog("Ученик 01", SAMPLE_OUTPUT, "Выполнение", window, None, device_iid="s1")
        elif name == "params":
            from src.ui.dialogs.common.params import ParameterInputDialog

            dialog = ParameterInputDialog(SAMPLE_PARAMS)
        elif name == "cmdimport":
            from src.ui.dialogs.command.import_dialog import CommandImportDialog

            dialog = CommandImportDialog(window, preview_stats=SAMPLE_IMPORT_STATS, local_count=3)
        elif name == "cmdconflict":
            from src.ui.dialogs.command.conflict_dialog import CommandConflictDialog

            dialog = CommandConflictDialog(window, conflicts=SAMPLE_CONFLICTS)
        elif name == "editor":
            from src.ui.dialogs.command.edit import CommandEditorDialog

            dialog = CommandEditorDialog(window)
            if arg:
                stack = [dialog.model.invisibleRootItem()]
                while stack:
                    item = stack.pop(0)
                    found = None
                    for row in range(item.rowCount()):
                        child = item.child(row)
                        if child is None:
                            continue
                        if child.text() == arg:
                            found = child
                            break
                        stack.append(child)
                    if found is not None:
                        parent = found.index().parent()
                        while parent.isValid():
                            dialog.treeView.expand(parent)
                            parent = parent.parent()
                        dialog.treeView.setCurrentIndex(found.index())
                        break
        elif name == "bashedit":
            from src.ui.dialogs.editors.bash_edit import BashEditorDialog

            dialog = BashEditorDialog(window, SAMPLE_BASH, SAMPLE_PARAMS, background=False, desktop_session=True)
        elif name == "sftpedit":
            from src.ui.dialogs.command.sftp_edit import SFTPCommandEditorDialog

            dialog = SFTPCommandEditorDialog(window, SAMPLE_SFTP, SAMPLE_PARAMS)
        elif name == "paramsedit":
            from src.ui.dialogs.common.params import ParamsInputDialog

            dialog = ParamsInputDialog(SAMPLE_PARAMS, window)
        elif name == "cmdexport":
            from src.ui.dialogs.common.common import ExportCommandDlg

            dialog = ExportCommandDlg(window, SAMPLE_EXPORT)
        elif name == "cmdimportb64":
            from src.ui.dialogs.common.common import ImportCommandDlg

            dialog = ImportCommandDlg(window)
        elif name == "ansible":
            from src.ui.dialogs.command.ansible_import_dialog import AnsibleImportDialog

            from PySide6.QtWidgets import QStyledItemDelegate

            dialog = AnsibleImportDialog(window)
            # Делегат превью dno-tool падает на этом окне (словарь в ключе кэша): без замены
            # снимок не получается. Столбец «Задача / шаг» рисуется обычным делегатом и в
            # сравнении отличается.
            dialog._preview.setItemDelegateForColumn(1, QStyledItemDelegate(dialog._preview))
            dialog._input.setPlainText(SAMPLE_YAML)
        elif name == "thumbsettings":
            from src.ui.dialogs.common.thumbnail_settings import ThumbnailSettingsDialog

            dialog = ThumbnailSettingsDialog(window)
        elif name == "vncsettings":
            from src.ui.dialogs.common.vnc_settings import VncSettingsDialog

            dialog = VncSettingsDialog(window)
        elif name == "veyonsettings":
            from src.ui.dialogs.common.veyon_settings import VeyonSettingsDialog

            dialog = VeyonSettingsDialog(window)
            dialog.widget._tabs.setCurrentIndex(int(arg or 0))
        elif name == "toolbars":
            from src.ui.dialogs.custom_toolbar import CustomToolbarsDialog

            dialog = CustomToolbarsDialog(window)
        elif name == "paramshelp":
            from src.ui.dialogs.editors.bash_edit import ParamsHelpDialog

            dialog = ParamsHelpDialog(window)
        elif name == "info":
            # Окно открывает обработчик кнопки (exec): здесь - без ожидания.
            from src.ui.dialogs.common.common import BashViewerDialog

            shown: list = []
            BashViewerDialog.exec_ = lambda self: (self.show(), shown.append(self))
            window.on_command_info_clicked()
            dialog = shown[0]
        elif name == "custom":
            from src.config import config
            from src.ui.dialogs.command.custom_command import CustomCommandDialog, CustomCommandStore

            devices = []
            stack = [window.treeview._model.invisibleRootItem()]
            while stack:
                item = stack.pop(0)
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() in ("Ученик 01", "Ученик 02") and hasattr(child, "device"):
                        devices.append(child.device)
                    stack.append(child)
            devices.sort(key=lambda d: d.name)
            dialog = CustomCommandDialog(
                devices, CustomCommandStore(window.view_state),
                default_timeout=config.app.ssh.command_timeout, parent=window,
            )
        elif name == "polkit":
            # «Редактор политик» хоста arg (политики - на тестовом SFTP-сервере снимков), выбрано первое действие.
            from src.ui.dialogs.tools.polkit_editor import PolkitEditorDialog

            device = None
            stack = [window.treeview._model.invisibleRootItem()]
            while stack and device is None:
                item = stack.pop()
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() == arg and hasattr(child, "device"):
                        device = child.device
                        break
                    stack.append(child)
            dialog = PolkitEditorDialog(device, window)

            def select_first(policies, _error, dialog=dialog):
                index = dialog.policy_proxy.index(0, 0)
                if index.isValid():
                    dialog.policy_view.setCurrentIndex(index)

            dialog._load_thread.result.connect(select_first)
        elif name == "kde":
            # «Настройки KDE» хоста arg (тестовый SSH-сервер снимков отвечает за KDE), выбран пользователь student.
            from src.ui.dialogs.kde import KDEConfigDialog

            device = None
            stack = [window.treeview._model.invisibleRootItem()]
            while stack and device is None:
                item = stack.pop()
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() == arg and hasattr(child, "device"):
                        device = child.device
                        break
                    stack.append(child)
            dialog = KDEConfigDialog(device, window)
            selected = []

            def select_user(dialog=dialog):
                if not selected and not dialog.controller.busy and dialog.user_combo.count() > 1:
                    selected.append(True)
                    dialog.user_combo.setCurrentIndex(1)

            dialog.controller.idle.connect(select_user)
        elif name == "cameras":
            # «Камеры ЕЦХД»; arg - режим вида.
            window.show_cameras_dialog()
            dialog = window._cameras_dialog
            if int(arg or 0):
                dialog._set_view_mode(int(arg))
        elif name == "camerasettings":
            # «Настройки камер ЕЦХД» на вкладке arg.
            from src.ui.dialogs.tools.camera_settings import CameraSettingsDialog

            dialog = CameraSettingsDialog(window._resolve_camera_service(), window)
            dialog.setWindowModality(Qt.WindowModality.NonModal)
            dialog._tabs.setCurrentIndex(int(arg or 0))
        elif name == "ffmpeg":
            from src.ui.dialogs.tools.ffmpeg import FFmpegDialog

            dialog = FFmpegDialog(window)
        elif name == "monitor":
            window.show_pool_monitor()
            dialog = window._pool_monitor
        elif name == "about":
            # «О программе» без музыки: снимки не играют звук.
            IniSettings("DNO", "DNOTool").setValue("ViewState/about_dialog", {"music_muted": True})
            from src.ui.dialogs.common.about import AboutDialog

            dialog = AboutDialog(window)
        elif name == "nodes":
            # «Ноды (федерация)» с разделом nodes из настроек снимка.
            from src.ui.dialogs.tools.node_settings import NodeSettingsDialog

            dialog = NodeSettingsDialog(window)
        elif name == "webserver":
            # «Веб-сервер управления» на вкладке arg.
            from src.ui.dialogs.tools.web_server import WebServerDialog

            dialog = WebServerDialog(window)
            dialog._tabs.setCurrentIndex(int(arg or 0))
        elif name == "topology":
            # «Карта сети»; arg "run" - скан подсетей из настроек снимка.
            window.show_topology_dialog()
            dialog = window._topology_dialog
            if arg == "run":
                dialog.start_scan()
        elif name == "diagnostics":
            # «Диагностика» с деревом хостов снимка.
            from src.ui.dialogs import DiagnosticsDialog

            dialog = DiagnosticsDialog(window)
        elif name == "pinger":
            # «Ping-мониторинг» со списком из настроек снимка.
            from src.ui.dialogs.tools.pinger import PingMonitorDialog

            dialog = PingMonitorDialog(window)
            if arg == "run":
                # Добавить 127.0.0.1 и начать опрос (цвет кривой случайный).
                dialog.new_host_input.setText("127.0.0.1")
                dialog._add_host()
                dialog.toggle_button.setChecked(True)
        elif name == "recording":
            # «Удалённая запись» хоста arg: окно сразу после открытия, без обращения к хосту.
            from src.ui.dialogs import RemoteRecordingDialog

            device = None
            stack = [window.treeview._model.invisibleRootItem()]
            while stack and device is None:
                item = stack.pop()
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() == arg and hasattr(child, "device"):
                        device = child.device
                        break
                    stack.append(child)
            dialog = RemoteRecordingDialog(device, window)
        elif name == "deviceinfo":
            # Карточка устройства хоста arg (сбор идёт к недоступному адресу снимка).
            from src.services.hosts.device_info import get_device_info_service

            device = None
            stack = [window.treeview._model.invisibleRootItem()]
            while stack and device is None:
                item = stack.pop()
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() == arg and hasattr(child, "device"):
                        device = child.device
                        break
                    stack.append(child)
            dialog = get_device_info_service().open_dialog(device, window)
        elif name == "vncviewer":
            from src.ui.dialogs.tools.vnc_viewer import open_vnc_viewer

            device = None
            stack = [window.treeview._model.invisibleRootItem()]
            while stack and device is None:
                item = stack.pop()
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() == "Учитель" and hasattr(child, "device"):
                        device = child.device
                        break
                    stack.append(child)
            dialog = open_vnc_viewer(device, "control", window.view_state)
            dialog.panel.pin_button.setChecked(True)
        elif name == "scanner":
            # Аргумент: пусто - окно как из меню, adv - раскрыто «Дополнительно»,
            # results - итоги SAMPLE_SCAN как после завершённого скана.
            dialog = window._create_scanner_dialog(window)
            if arg == "adv":
                dialog.advanced_toggle.setChecked(True)
            elif arg == "results":
                dialog.ip_input.setText("192.168.50.0/24")
                dialog.scan_in_progress = True
                dialog._clear_pending = False
                for r in SAMPLE_SCAN:
                    dialog.update_results(r["host"], r["hostname"], True, r["ports"], r["mac_address"],
                                          r["device_type"], r["type_reason"], "done")
                dialog.total_hosts = dialog.hosts_scanned = 254
                dialog._found = len(SAMPLE_SCAN)
                dialog._outcome = "success"
                dialog._finish_scan_ui()
                dialog.results_tree._hosts["192.168.50.10"].setCheckState(Qt.CheckState.Checked)
        elif name == "scannerports":
            from src.ui.dialogs.tools.ip_scanner import PortsEditorDialog

            dialog = PortsEditorDialog(window)
        elif name == "sftp":
            # Окно «Обмен файлами» хоста «Локальный» (тестовый SFTP-сервер scripts/snapshots.ps1);
            # локальная панель переходит в каталог local профиля, когда сеанс уже есть.
            from src.ui.dialogs.tools.sftp import SFTPDialog

            device = None
            stack = [window.treeview._model.invisibleRootItem()]
            while stack and device is None:
                item = stack.pop()
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() == "Локальный" and hasattr(child, "device"):
                        device = child.device
                        break
                    stack.append(child)
            dialog = SFTPDialog(device, None)
            local = os.path.join(os.path.expanduser("~"), "local")
            QTimer.singleShot(1500, lambda: dialog.local_panel.navigate(local))
            if arg == "term":
                # Встроенный терминал: приглашение тестовой оболочки.
                QTimer.singleShot(2000, lambda: dialog.terminal_action.setChecked(True))
        elif name == "wizard":
            # Мастер настройки на шаге arg (переход без проверки текущего шага).
            from src.ui.dialogs.wizard import SetupWizardDialog

            dialog = SetupWizardDialog(window, main_window=window)
            QTimer.singleShot(500, lambda: dialog._show_step(dialog._active_steps.index(arg)))
        elif name == "sftpinfo":
            from src.ui.dialogs.editors.remote_file_info import RemoteFileInfoDialog

            dialog = RemoteFileInfoDialog("/etc/notes.txt", 0o100644, window)
        elif name == "sftpview":
            # Редактор удалённого файла без соединения: содержимое уже загружено.
            from src.ui.dialogs.editors.remote_file_preview import RemoteFilePreviewDialog

            dialog = RemoteFilePreviewDialog("setup.sh", file_content=SAMPLE_REMOTE_FILE,
                                             remote_path="/root/setup.sh", parent=window)
        elif name == "scannerdups":
            from src.ui.dialogs.common.scanner_duplicates import ScannerDuplicatesDialog

            dialog = ScannerDuplicatesDialog(SAMPLE_DUPLICATES, 2, "Корень", window)
        else:
            from src.ui.dialogs.common.common import DeviceEditDialog

            device = None
            stack = [window.treeview._model.invisibleRootItem()]
            while stack and device is None:
                item = stack.pop()
                for row in range(item.rowCount()):
                    child = item.child(row)
                    if child is None:
                        continue
                    if child.text() == arg and hasattr(child, "device"):
                        device = child.device
                        break
                    stack.append(child)
            dialog = DeviceEditDialog(device, window)
        dialog.show()
        opened.append(dialog)

    def grab() -> None:
        # Исключение при отрисовке не должно оставить процесс висеть: выход в любом случае.
        try:
            (opened[0] if opened else window).grab().save(out)
        finally:
            os._exit(0)

    if folder:
        QTimer.singleShot(3000, check)
    if dialog_spec == "thumbnails":
        # Главное окно с миниатюрами: режим включается кнопкой «Вида», снимок позже.
        QTimer.singleShot(3500, lambda: window.list_toolbar._thumb_action.setChecked(True))
        QTimer.singleShot(16000, grab)
    elif dialog_spec:
        QTimer.singleShot(4000, open_dialog)
        # Скан карты сети идёт дольше открытия окна: снимок через 30 с.
        QTimer.singleShot(30000 if dialog_spec == "topology:run" else 7000, grab)
    else:
        QTimer.singleShot(8000, grab)
    app.exec()
    return 0


if __name__ == "__main__":
    sys.exit(main())
