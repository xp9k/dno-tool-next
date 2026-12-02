"""VNC-сервер хоста по SSH: определение, смена пароля, перезапуск, мониторы.

Сервер определяется на хосте, а не по настройке мастера: настройка могла
смениться после установки, а хосты ставились в разное время. Порядок:
включённая служба kmsvnc, затем x11vnc (обе ставит мастер, включённой бывает
только одна), затем KRFB - служба мастера krfb-dno включена или процесс krfb
запущен. Пакет KRFB есть в МОС всегда, поэтому сам бинарник признаком не
считается. Ничего не найдено - отказ: KRFB вручную не запускается.

kmsvnc и x11vnc - файл /etc/<сервер>/passwd в формате сервера и перезапуск
системной службы. KRFB - настоящий пароль в ~/.config/krfbrc пользователя
графического сеанса ([Security] unattendedPassword, тихий доступ без
подтверждения; шифрование KStringHandler::obscure), в desktopPassword -
случайный пароль: окно KRFB показывает его открытым текстом, и он не должен
давать тихое подключение.

Раскладка мониторов нужна окну VNC, если сервер её не сообщает (x11vnc):
сначала ``xrandr --listmonitors`` (X11, точные пиксели), затем
``kscreen-doctor -j`` (KDE, в том числе Wayland). Раскладка принимается,
только если мониторов больше одного и они целиком покрывают кадр VNC.
"""

from __future__ import annotations

import base64
import json
import logging
import re
import secrets
import string
import struct

from cryptography.hazmat.primitives.ciphers import Cipher, modes

try:
    from cryptography.hazmat.decrepit.ciphers.algorithms import TripleDES
except ImportError:  # pragma: no cover - старые версии cryptography
    from cryptography.hazmat.primitives.ciphers.algorithms import TripleDES

from core.commands.device import Device
from core.commands.ssh import SSHWorker
from core.commands.sudo_utils import has_sudo, should_use_sudo
from core.outcome import Outcome

log = logging.getLogger(__name__)

SERVERS = ("kmsvnc", "x11vnc", "krfb")

# Формула KStringHandler::obscure (KDE Frameworks, kstringhandler.cpp):
# символ заменяется на chr(0x1001F - ord(c)), значения <= 0x21 не меняются.
OBSCURE_BASE = 0x1001F

KRFB_GROUP_SECURITY = "Security"
KRFB_GROUP_MAINWINDOW = "MainWindow"
KRFB_KEY_START_MINIMIZED = "startMinimized"

# Пути к утилитам KConfig на хосте: KF6, иначе KF5 (в Plasma 6 пакета KF5 может не быть).
_KCONFIG_VARS = (
    "KW=$(command -v kwriteconfig6 || command -v kwriteconfig5) "
    "|| { echo 'kwriteconfig not found'; exit 4; }; "
    "KR=$(command -v kreadconfig6 || command -v kreadconfig5) "
    "|| { echo 'kreadconfig not found'; exit 4; }; "
)

# Смена пользователя без PAM: setpriv (util-linux), иначе runuser. runuser проходит
# PAM-сессию и падает на учётках с лимитами (pam_limits maxlogins): "There were too
# many logins". Ожидает переменные $XU (пользователь) и $XUID (его uid), команда -
# аргументы "$@" в обеих ветках.
_AS_USER = (
    "if command -v setpriv >/dev/null 2>&1; then "
    'setpriv --reuid="$XUID" --regid="$(id -g "$XU")" --init-groups '
    'env PATH="/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin" '
    'HOME="$(getent passwd "$XU" | cut -d: -f6)" '
    "XDG_RUNTIME_DIR=/run/user/$XUID "
    "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "
    '"$@"; '
    "else "
    'runuser -u "$XU" -- env XDG_RUNTIME_DIR=/run/user/$XUID '
    "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "
    '"$@"; fi'
)

# То же для запуска krfb после остановки: с DISPLAY=:0.
_KRFB_START = (
    "if command -v setpriv >/dev/null 2>&1; then "
    'setpriv --reuid="$XUID" --regid="$(id -g "$XU")" --init-groups '
    'env PATH="/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin" '
    'HOME="$(getent passwd "$XU" | cut -d: -f6)" '
    "XDG_RUNTIME_DIR=/run/user/$XUID DISPLAY=:0 "
    "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "
    '"$@"; '
    "else "
    'runuser -u "$XU" -- env XDG_RUNTIME_DIR=/run/user/$XUID DISPLAY=:0 '
    "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$XUID/bus "
    '"$@"; fi'
)

# Пользователь графического сеанса: сеанс на seat0, иначе первый сеанс не root.
_FIND_XUSER = (
    "XU=$(loginctl list-sessions --no-legend 2>/dev/null "
    "| awk '$4==\"seat0\" {print $3; exit}'); "
    '[ -z "$XU" ] && XU=$(loginctl list-sessions --no-legend '
    "2>/dev/null | awk '$2!=\"root\" && $1!~ /^c/ && NF>2 {print $3}' "
    "| sort -u | head -1); "
)

# Выполняется от пользователя графического сеанса. Маркеры разбиты пустыми
# кавычками: эхо PTY повторяет текст команды, а в выводе должны найтись только
# напечатанные echo маркеры. Окружение сеанса берётся у plasmashell/kwin: без
# XAUTHORITY xrandr не подключится.
DETECT_SCREENS_SCRIPT = (
    'P=$(pgrep -u "$(id -u)" -x plasmashell | head -1); '
    '[ -z "$P" ] && P=$(pgrep -u "$(id -u)" -f "kwin_(x11|wayland)" | head -1); '
    'if [ -n "$P" ] && [ -r /proc/$P/environ ]; then '
    "for v in DISPLAY WAYLAND_DISPLAY XAUTHORITY; do "
    "val=$(tr '\\0' '\\n' < /proc/$P/environ | sed -n \"s/^$v=//p\" | head -1); "
    '[ -n "$val" ] && export "$v=$val"; '
    "done; fi; "
    '[ -z "$DISPLAY" ] && [ -z "$WAYLAND_DISPLAY" ] && export DISPLAY=:0; '
    "echo DNO_\"\"XRANDR_BEGIN; "
    '[ -n "$DISPLAY" ] && command -v xrandr >/dev/null && xrandr --listmonitors 2>/dev/null; '
    "echo DNO_\"\"XRANDR_END; "
    "echo DNO_\"\"KSCREEN_BEGIN; "
    "command -v kscreen-doctor >/dev/null && timeout 10 kscreen-doctor -j 2>/dev/null; "
    "echo DNO_\"\"KSCREEN_END"
)

Rect = tuple[int, int, int, int]

_XRANDR_LINE = re.compile(r"^\s*\d+:\s+\S+\s+(\d+)/\d+x(\d+)/\d+([+-]\d+)([+-]\d+)")


def shell_quote(text: str) -> str:
    return "'" + text.replace("'", "'\\''") + "'"


def kstring_obscure(text: str) -> str:
    """KStringHandler::obscure в единицах UTF-16, как в KDE."""
    raw = text.encode("utf-16-le")
    units = struct.unpack("<" + "H" * (len(raw) // 2), raw)
    transformed = [unit if unit <= 0x21 else OBSCURE_BASE - unit for unit in units]
    return struct.pack("<" + "H" * len(transformed), *transformed).decode(
        "utf-16-le", "surrogatepass"
    )


def encode_vnc_password_file(password: str) -> bytes:
    """Файл пароля x11vnc/LibVNCServer (rfbEncryptAndStorePasswd, порядок битов DES RFB).

    Формат: libvncserver src/common/vncauth.c, порядок битов - crypto_openssl.c.
    Это обратимое кодирование, а не защита секрета.
    """
    fixed = bytes((23, 82, 107, 6, 35, 78, 88, 7))
    key = bytes(int(f"{value:08b}"[::-1], 2) for value in fixed)
    data = password.encode("utf-8").split(b"\0", 1)[0][:8].ljust(8, b"\0")
    encryptor = Cipher(TripleDES(key * 3), modes.ECB()).encryptor()
    return encryptor.update(data) + encryptor.finalize()


def generate_password(length: int = 12) -> str:
    alphabet = string.ascii_letters + string.digits
    return "".join(secrets.choice(alphabet) for _ in range(length))


def host_vnc_endpoint(host: dict, vnc: dict) -> dict:
    """Куда подключается окно VNC: адрес хоста, его порт `vnc_port` или общий, общий пароль.

    `vnc` - раздел `SettingsStore.vnc()`.
    """
    port = host.get("vnc_port")
    if type(port) is not int or not 1 <= port <= 65535:
        port = vnc["vnc_port"]
    return {"host": str(host.get("host") or ""), "port": port, "password": vnc["vnc_password"]}


def _has_line(output: str | None, marker: str) -> bool:
    return any(line.strip() == marker for line in (output or "").splitlines())


class VncHostService:
    """Операции с VNC-сервером хоста. Вызовы блокирующие (SSH), из потока запроса."""

    def exec_ssh(self, device: Device, command: str, timeout: int = 20) -> tuple[str, bool]:
        """SSH-команда с sudo, если вход не под root и в команде его нет."""
        try:
            if should_use_sudo(device) and not has_sudo(command):
                command = f"sudo {command}"
            output, ok = SSHWorker().execute(device, command, timeout=timeout)
            if not ok:
                log.debug("VNC хоста %s: команда не выполнена: %s", device.host, output)
            return output or "", ok
        except Exception as error:  # noqa: BLE001 - причина уходит в итог операции
            log.debug("VNC хоста %s: ошибка SSH: %s", device.host, error)
            return str(error), False

    def exec_as_xuser(self, device: Device, script: str, timeout: int = 20) -> tuple[str, bool]:
        """Скрипт от пользователя графического сеанса хоста."""
        full = (
            _FIND_XUSER
            + 'if [ -z "$XU" ]; then echo no-x-user; exit 3; fi; '
            'XUID=$(id -u "$XU" 2>/dev/null) || exit 3; '
            "CMD=" + shell_quote(script) + "; "
            "ASU() { " + _AS_USER + "; }; "
            'if [ "$(id -un)" = "$XU" ]; then '
            "export XDG_RUNTIME_DIR=/run/user/$XUID; "
            "export DBUS_SESSION_BUS_ADDRESS=unix:path=$XDG_RUNTIME_DIR/bus; "
            'bash -c "$CMD"; '
            'else ASU bash -c "$CMD"; '
            "fi"
        )
        return self.exec_ssh(device, full, timeout=timeout)

    # --- Какой сервер на хосте ------------------------------------------------

    def host_server(self, device: Device) -> tuple[str | None, Outcome]:
        script = (
            "for s in kmsvnc x11vnc; do "
            'echo "SYS $s $(systemctl is-enabled $s.service 2>/dev/null)"; done; '
            'echo "KRFB $(systemctl --global is-enabled krfb-dno.service 2>/dev/null)"; '
            "ls /home/*/.config/systemd/user/*.wants/krfb-dno.service "
            ">/dev/null 2>&1 && echo 'KRFB enabled'; "
            "pgrep -x krfb >/dev/null 2>&1 && echo 'KRFB running'; "
            "echo DETECT_OK"
        )
        out, ok = self.exec_ssh(device, "sh -c " + shell_quote(script), timeout=15)
        if not ok or not _has_line(out, "DETECT_OK"):
            return None, Outcome(False, "Не удалось определить VNC-сервер на хосте", out)
        found = set()
        for line in out.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[0] == "SYS" and parts[2] == "enabled":
                found.add(parts[1])
            elif len(parts) >= 2 and parts[0] == "KRFB" and parts[1] in ("enabled", "running"):
                found.add("krfb")
        for server in SERVERS:
            if server in found:
                return server, Outcome(True)
        return None, Outcome(
            False,
            "На хосте не найдена служба VNC (kmsvnc, x11vnc или KRFB): "
            "установите VNC мастером настройки",
        )

    # --- Смена пароля и перезапуск ---------------------------------------------

    def change_password(self, device: Device, password: str) -> Outcome:
        if not device.host:
            return Outcome(False, "Не указан хост")
        if not password:
            return Outcome(False, "Пустой пароль VNC недопустим")
        server, found = self.host_server(device)
        if server is None:
            return found
        if server == "kmsvnc":
            return self._change_kmsvnc_password(device, password)
        if server == "x11vnc":
            return self._change_x11vnc_password(device, password)
        return self._change_krfb_password(device, password)

    def restart(self, device: Device) -> Outcome:
        if not device.host:
            return Outcome(False, "Не указан хост")
        server, found = self.host_server(device)
        if server is None:
            return found
        if server in ("kmsvnc", "x11vnc"):
            return self._restart_system_server(device, server)
        return self._restart_krfb(device)

    def _change_kmsvnc_password(self, device: Device, password: str) -> Outcome:
        script = (
            "umask 077; install -d -m 700 /etc/kmsvnc && "
            f"printf '%s\\n' {shell_quote(password)} > /etc/kmsvnc/passwd && "
            "chmod 600 /etc/kmsvnc/passwd && echo PASSWORD_OK"
        )
        out, ok = self.exec_ssh(device, "sh -c " + shell_quote(script), timeout=30)
        if not ok or "PASSWORD_OK" not in out:
            log.warning("VNC хоста %s: пароль kmsvnc не записан", device.host)
            return Outcome(False, "Смена пароля kmsvnc не удалась", out)
        log.info("VNC хоста %s: пароль kmsvnc записан", device.host)
        return self._restart_system_server(device, "kmsvnc")

    def _change_x11vnc_password(self, device: Device, password: str) -> Outcome:
        # Файл тот же, что пишет мастер: скрипт запуска передаёт его x11vnc через
        # -rfbauth. Классический VNC Auth учитывает первые 8 байтов.
        encoded = base64.b64encode(encode_vnc_password_file(password)).decode("ascii")
        script = (
            "umask 077; install -d -m 700 /etc/x11vnc && "
            f"printf '%s' {encoded} | base64 -d > /etc/x11vnc/passwd && "
            "chmod 600 /etc/x11vnc/passwd && test -s /etc/x11vnc/passwd && "
            "echo PASSWORD_OK"
        )
        out, ok = self.exec_ssh(device, "sh -c " + shell_quote(script), timeout=30)
        if not ok or not _has_line(out, "PASSWORD_OK"):
            log.warning("VNC хоста %s: пароль x11vnc не записан", device.host)
            return Outcome(False, "Смена пароля x11vnc не удалась", out)
        log.info("VNC хоста %s: пароль x11vnc записан", device.host)
        return self._restart_system_server(device, "x11vnc")

    def _restart_system_server(self, device: Device, name: str) -> Outcome:
        command = (
            f"systemctl restart {name}.service && sleep 2 && "
            f"systemctl is-active {name}.service"
        )
        out, ok = self.exec_ssh(device, "sh -c " + shell_quote(command), timeout=30)
        if not ok or "active" not in out.split():
            return Outcome(False, f"{name} не запущен после перезапуска", out)
        log.info("VNC хоста %s: %s перезапущен", device.host, name)
        return Outcome(True)

    def _change_krfb_password(self, device: Device, password: str) -> Outcome:
        dummy = generate_password(16)
        esc = kstring_obscure(password).replace("'", "'\\''")
        esc_dummy = kstring_obscure(dummy).replace("'", "'\\''")
        pw_esc = password.replace("'", "'\\''")
        # Проверка записи: обратное преобразование должно вернуть исходный пароль.
        # Через python3 -c и printf: heredoc ломается эхом PTY (эхо повторяет текст).
        verify_py = (
            "import sys;v=sys.stdin.buffer.read().decode('utf-8');"
            "print(''.join(chr(0x1001F-ord(c)) for c in v))"
        )
        script = (
            "RC=$HOME/.config/krfbrc; "
            "mkdir -p $HOME/.config; "
            + _KCONFIG_VARS
            + f'"$KW" --file $RC --group {KRFB_GROUP_SECURITY} --key desktopPassword \'{esc_dummy}\' || exit 4; '
            f'"$KW" --file $RC --group {KRFB_GROUP_SECURITY} --key unattendedPassword \'{esc}\' || exit 4; '
            f'"$KW" --file $RC --group {KRFB_GROUP_SECURITY} --key allowUnattendedAccess true --type bool; '
            f'"$KW" --file $RC --group {KRFB_GROUP_MAINWINDOW} --key {KRFB_KEY_START_MINIMIZED} true --type bool || exit 4; '
            'RB=$("$KR" --file $RC --group '
            + KRFB_GROUP_SECURITY
            + " --key unattendedPassword | tr -d '\\n\\r'); "
            'DEC=$(printf \'%s\' "$RB" | python3 -c "' + verify_py + '"); '
            f"if [ \"$DEC\" = '{pw_esc}' ]; then echo PASSWORD_OK; else echo 'PASSWORD_MISMATCH'; exit 5; fi; "
            "echo PASSWORD_OK"
        )
        out, ok = self.exec_as_xuser(device, script, timeout=30)
        if not ok or "PASSWORD_OK" not in out:
            log.warning("VNC хоста %s: пароль krfb не записан: %s", device.host, out)
            return Outcome(False, f"Смена пароля krfb не удалась: {out or 'нет вывода'}", out)
        log.info("VNC хоста %s: пароль krfb записан", device.host)
        return self._restart_krfb(device)

    def _restart_krfb(self, device: Device) -> Outcome:
        """Служба krfb пользователя, иначе остановка процесса и ``krfb --nodialog``.

        Штатный юнит krfb.service не перезапускается: он стартует без --nodialog
        и показывает окно. Скрипт выполняется от входа SSH (обычно root) и сам
        переходит к пользователю сеанса: двойная смена пользователя ломает runuser.
        """
        script = (
            _FIND_XUSER
            + 'XUID=$(id -u "$XU" 2>/dev/null); '
            "ASU() { " + _AS_USER + "; }; "
            'if [ -n "$XU" ] && [ "$(id -un)" != "$XU" ]; then USE_ASU=1; else USE_ASU=0; fi; '
            'ucmd() { if [ "$USE_ASU" = 1 ]; then ASU "$@"; else "$@"; fi; }; '
            # Окно не должно восстанавливаться из сеанса KDE; $HOME раскрывается
            # уже у пользователя сеанса.
            'if [ -n "$XU" ]; then '
            "ucmd bash -c 'K=$(command -v kwriteconfig6 || command -v kwriteconfig5) "
            '&& "$K" --file $HOME/.config/krfbrc --group '
            + KRFB_GROUP_MAINWINDOW
            + " --key "
            + KRFB_KEY_START_MINIMIZED
            + " true --type bool' 2>/dev/null || true; fi; "
            "if ucmd systemctl --user list-unit-files 2>/dev/null | grep -q app-org.kde.krfb; then "
            "ucmd systemctl --user restart app-org.kde.krfb.service && echo RESTART_UNIT; "
            "elif ucmd systemctl --user list-unit-files 2>/dev/null | grep -q krfb-dno; then "
            "ucmd systemctl --user restart krfb-dno.service && echo RESTART_UNIT; "
            "else "
            "ucmd systemctl --user stop krfb.service 2>/dev/null; "
            "ucmd systemctl --user disable krfb.service 2>/dev/null; "
            'pkill -u "$XU" -x krfb 2>/dev/null; pkill -x krfb 2>/dev/null; sleep 1; '
            'if [ -n "$XUID" ]; then '
            # setsid и </dev/null отсоединяют krfb от PTY: иначе SIGHUP при закрытии
            # канала завершит процесс.
            "setsid bash -c "
            + shell_quote(_KRFB_START)
            + ' "$@" '
            + shell_quote("krfb --nodialog")
            + " </dev/null >/dev/null 2>&1 & "
            "echo RESTART_PKILL; "
            "else "
            "echo NO_DISPLAY; "
            "fi; "
            "fi; sleep 3; "
            "pgrep -x krfb >/dev/null && echo KRFB_RUNNING || echo KRFB_NOT_RUNNING"
        )
        out, ok = self.exec_ssh(device, script, timeout=30)
        if not ok:
            return Outcome(False, f"Перезапуск krfb не удался: {out or 'нет вывода'}", out)
        if "NO_DISPLAY" in out and "KRFB_RUNNING" not in out:
            # Пароль записан, krfb запустится при следующем входе пользователя.
            log.info("VNC хоста %s: krfb остановлен, сеанса нет", device.host)
            return Outcome(True)
        if "KRFB_RUNNING" not in out:
            return Outcome(False, "krfb не запущен после перезапуска", out)
        log.info("VNC хоста %s: krfb перезапущен", device.host)
        return Outcome(True)

    # --- Мониторы ------------------------------------------------------------

    def detect_screens(self, device: Device, width: int, height: int) -> list[Rect]:
        """Мониторы хоста по SSH; пустой список - определить не удалось."""
        output, ok = self.exec_as_xuser(device, DETECT_SCREENS_SCRIPT, timeout=25)
        if not ok and "DNO_XRANDR_BEGIN" not in output:
            log.debug("VNC хоста %s: раскладка мониторов не получена", device.host)
            return []
        return parse_screens(output, width, height)


def _section(output: str, name: str) -> str:
    begin, end = f"DNO_{name}_BEGIN", f"DNO_{name}_END"
    if begin not in output:
        return ""
    return output.split(begin, 1)[1].split(end, 1)[0]


def parse_xrandr(text: str) -> list[Rect]:
    rects = []
    for line in text.splitlines():
        match = _XRANDR_LINE.match(line)
        if match:
            w, h, x, y = (int(value) for value in match.groups())
            rects.append((x, y, w, h))
    return rects


def parse_kscreen(text: str) -> list[list[Rect]]:
    """Варианты раскладки из JSON kscreen: в пикселях режима и в логических единицах."""
    start = text.find("{")
    if start < 0:
        return []
    try:
        data = json.loads(text[start:])
    except ValueError:
        return []
    physical: list[Rect] = []
    logical: list[Rect] = []
    for output in data.get("outputs") or []:
        if not isinstance(output, dict) or not output.get("enabled") or not output.get("connected"):
            continue
        pos = output.get("pos") or {}
        size = output.get("size") or {}
        width, height = int(size.get("width") or 0), int(size.get("height") or 0)
        for mode in output.get("modes") or []:
            if isinstance(mode, dict) and str(mode.get("id")) == str(output.get("currentModeId")):
                mode_size = mode.get("size") or {}
                width = int(mode_size.get("width") or width)
                height = int(mode_size.get("height") or height)
        if int(output.get("rotation") or 1) in (2, 8):  # Left / Right
            width, height = height, width
        if width <= 0 or height <= 0:
            continue
        x, y = int(pos.get("x") or 0), int(pos.get("y") or 0)
        scale = float(output.get("scale") or 1.0) or 1.0
        physical.append((x, y, width, height))
        logical.append((x, y, round(width / scale), round(height / scale)))
    return [physical, logical]


def fits_framebuffer(rects: list[Rect], width: int, height: int) -> bool:
    """Мониторов больше одного, все внутри кадра, вместе покрывают его по габаритам."""
    if len(rects) < 2:
        return False
    if any(x < 0 or y < 0 or w <= 0 or h <= 0 or x + w > width or y + h > height for x, y, w, h in rects):
        return False
    return (
        min(x for x, _, _, _ in rects) == 0
        and min(y for _, y, _, _ in rects) == 0
        and max(x + w for x, _, w, _ in rects) == width
        and max(y + h for _, y, _, h in rects) == height
    )


def parse_screens(output: str, width: int, height: int) -> list[Rect]:
    candidates = [parse_xrandr(_section(output, "XRANDR"))]
    candidates.extend(parse_kscreen(_section(output, "KSCREEN")))
    for rects in candidates:
        if fits_framebuffer(rects, width, height):
            return sorted(rects, key=lambda rect: (rect[0], rect[1]))
    return []
