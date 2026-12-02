"""Управление хостами без Veyon: питание, выход из сеанса, блокировка, вход, Wake-on-LAN.

Питание и сеансы идут по SSH (systemd, logind, DBus KDE), блокировка - скриптом
``remote_session_lock.py`` во временных службах systemd, вход - DBus ``org.mos.auth``
экрана входа SDDM, включение - magic packet по UDP. После операций, которые
завершают графический сеанс или службу Veyon хоста, соединения Veyon WebAPI с
этим хостом закрываются: их сокеты всё равно станут битыми.
"""

from __future__ import annotations

import base64
import logging
import re
import shlex
import socket
import sys
from pathlib import Path
from typing import Callable

from core.commands.device import Device
from core.commands.ssh import SSHWorker
from core.commands.sudo_utils import has_sudo, is_sudo_password_prompt, should_use_sudo
from core.net.broadcast import broadcast_addresses
from core.outcome import Outcome

log = logging.getLogger(__name__)

# Режимы скрипта блокировки.
SESSION_LOCK_MODES = ("lock-screen", "unlock-screen", "lock-input", "unlock-input")
SESSION_LOCK_SCRIPT = "remote_session_lock.py"

# Функции панели и меню «Управление»: токен -> режим скрипта блокировки.
LOCK_FEATURES = {
    "ssh_lock": "lock-screen",
    "ssh_unlock": "unlock-screen",
    "ssh_lock_input": "lock-input",
    "ssh_unlock_input": "unlock-input",
}


def resource_text(name: str) -> str:
    """Передаваемый на хост скрипт: рядом с модулем или внутри сборки PyInstaller."""
    for path in (
        Path(__file__).with_name(name),
        Path(getattr(sys, "_MEIPASS", ".")) / "core" / "hosts" / name,
    ):
        if path.is_file():
            return path.read_text(encoding="utf-8")
    raise FileNotFoundError(name)


def build_power_command(action: str) -> str:
    """Выключение или перезагрузка без ожидания.

    ``--no-block`` только ставит задание systemd и сразу возвращает код: отказ
    (права, polkit) виден, а SSH успевает закрыться до остановки sshd.
    """
    verb = {"reboot": "reboot", "powerdown": "poweroff"}[action]
    return f"systemctl --no-block {verb}"


def build_logoff_command() -> str:
    """Выход из пользовательских X11/Wayland-сеансов.

    Сначала проверяется полный список, включая неактивные сеансы; ошибка
    обнаружения запрещает завершение любых сеансов. SSH, TTY и greeter не
    затрагиваются, отсутствие целей - успех. KDE завершает сеанс через свой
    DBus: terminate-session убивает sddm-helper и обходит остановку
    пользовательских служб Plasma. При ошибке или отмене штатного выхода
    принудительного запасного пути нет. Явный sh -c нужен, чтобы внешний sudo
    охватил весь скрипт.
    """
    script = '''set -f
sessions=$(loginctl list-sessions --no-legend --no-pager --no-ask-password) || exit 1
targets=
while read -r sid rest; do
    [ -n "$sid" ] || continue
    case "$sid" in
        *[!a-zA-Z0-9_-]*) exit 1 ;;
    esac
    class=$(loginctl show-session "$sid" --property=Class --value --no-pager --no-ask-password) || exit 1
    type=$(loginctl show-session "$sid" --property=Type --value --no-pager --no-ask-password) || exit 1
    [ -n "$class" ] && [ -n "$type" ] || exit 1
    case "$class:$type" in
        user:x11|user:wayland|user-early:x11|user-early:wayland)
            desktop=$(loginctl show-session "$sid" --property=Desktop --value --no-pager --no-ask-password) || exit 1
            mode=logind
            uid=0
            name=-
            case "$desktop" in
                [Kk][Dd][Ee]*|[Pp][Ll][Aa][Ss][Mm][Aa]*)
                    mode=kde
                    uid=$(loginctl show-session "$sid" --property=User --value --no-pager --no-ask-password) || exit 1
                    name=$(loginctl show-session "$sid" --property=Name --value --no-pager --no-ask-password) || exit 1
                    case "$uid" in ''|*[!0-9]*) exit 1 ;; esac
                    [ -n "$name" ] || exit 1
                    command -v runuser >/dev/null && command -v busctl >/dev/null || exit 1
                    runuser -u "$name" -- busctl --address="unix:path=/run/user/$uid/bus" --timeout=5 introspect org.kde.Shutdown /Shutdown org.kde.Shutdown >/dev/null || exit 1
                    ;;
            esac
            targets="$targets
$sid $mode $uid $name" ;;
    esac
done <<EOF
$sessions
EOF
result=0
kde_users=
while read -r sid mode uid name; do
    [ -n "$sid" ] || continue
    if [ "$mode" = kde ]; then
        case " $kde_users " in *" $uid "*) continue ;; esac
        kde_users="$kde_users $uid"
        runuser -u "$name" -- busctl --address="unix:path=/run/user/$uid/bus" --timeout=5 call org.kde.Shutdown /Shutdown org.kde.Shutdown logout || result=1
    else
        loginctl terminate-session "$sid" --no-ask-password || result=1
    fi
done <<EOF
$targets
EOF
[ "$result" -eq 0 ] || exit "$result"
[ -n "$targets" ] || exit 0
attempt=0
while [ "$attempt" -lt 20 ]; do
    sessions=$(loginctl list-sessions --no-legend --no-pager --no-ask-password) || exit 1
    ids=
    while read -r sid rest; do
        [ -n "$sid" ] && ids="$ids $sid"
    done <<EOF
$sessions
EOF
    pending=0
    while read -r sid rest; do
        [ -n "$sid" ] || continue
        case " $ids " in *" $sid "*) pending=1 ;; esac
    done <<EOF
$targets
EOF
    [ "$pending" -eq 0 ] && exit 0
    sleep 1
    attempt=$((attempt + 1))
done
printf '%s\\n' 'Графический сеанс не завершился: выход отменён или ещё выполняется.' >&2
result=1
exit "$result"
'''
    return f"sh -c {shlex.quote(script)}"


def build_session_lock_command(mode: str) -> str:
    """Запуск скрипта блокировки в нужном режиме.

    Скрипт передаётся в base64 внутри аргумента ``python3 -c``: на хосте ничего не
    нужно заранее, скрипт сам копирует себя в ``/run/dno-tool`` для временной
    службы. sudo, если он нужен, добавляет ``HostControlService.exec_ssh``.
    """
    if mode not in SESSION_LOCK_MODES:
        raise ValueError(f"unknown session lock mode: {mode}")
    payload = base64.b64encode(resource_text(SESSION_LOCK_SCRIPT).encode("utf-8")).decode("ascii")
    loader = (
        "import base64;s=base64.b64decode('" + payload + "');"
        "exec(compile(s,'dno-session-lock','exec'),"
        "{'__name__':'__main__','SOURCE':s})"
    )
    return f"python3 -I -c {shlex.quote(loader)} {mode}"


def session_lock_message(output: str) -> tuple[str, str]:
    """Краткий текст ошибки блокировки и хвост вывода для подсказки."""
    lines = [line.strip() for line in (output or "").splitlines() if line.strip()]
    marked = [line[len("dno-lock:"):].strip() for line in lines if line.startswith("dno-lock:")]
    if marked:
        short = marked[-1]
    elif any("python3" in line and "not found" in line for line in lines):
        short = "На хосте нет python3"
    else:
        short = lines[-1] if lines else "нет ответа от хоста"
    return short, "\n".join(lines[-20:])


def format_login_error(output: str) -> tuple[str, str]:
    """Ошибка команды qdbus входа: краткая причина и подробный диагноз."""
    text = output.strip()
    lowered = text.lower()
    if "can't find" in lowered or "no such method" in lowered:
        return (
            "DBus-сервис org.mos.auth недоступен",
            "DBus-сервис org.mos.auth не предоставляет метод login.\n\n"
            "Проверьте:\n"
            "• На хосте никто не залогинен (SDDM greeter активен).\n"
            "• Выполнено `mos-auth-config enable`.\n"
            "• SDDM тема = mos-auth.\n"
            f"Вывод: {text[:300]}",
        )
    if "service 'org.mos.auth' does not exist" in lowered or "no such service" in lowered:
        return (
            "DBus-сервис org.mos.auth не зарегистрирован",
            "DBus-сервис org.mos.auth не зарегистрирован в системной шине.\n"
            "Сервис активен только пока SDDM greeter отображает экран входа "
            "(никто не залогинен).\n\n"
            "Также проверьте `mos-auth-config enable` "
            "и SDDM тему = mos-auth.\n"
            f"Вывод: {text[:300]}",
        )
    return f"Ошибка входа через DBus: {text[:120]}", f"Ошибка входа через DBus:\n{text}"


def without_sudo_prompt(output: str) -> str:
    """Вывод без строк приглашения пароля sudo.

    PTY объединяет приглашение с выводом команды: без очистки проверки по первой
    строке (пакет, состояние службы, список сеансов) видят его вместо ответа.
    """
    lines = output.splitlines(keepends=True)
    return "".join(line for line in lines if not is_sudo_password_prompt(line))


def magic_packet(mac_address: str) -> bytes | None:
    """Magic packet Wake-on-LAN; неверный MAC-адрес - None."""
    mac = re.sub(r"[:\-.]", "", mac_address or "").strip()
    if len(mac) != 12:
        return None
    try:
        return b"\xff" * 6 + bytes.fromhex(mac) * 16
    except ValueError:
        return None


class HostControlService:
    """SSH-, systemd- и UDP-операции управления хостами."""

    def __init__(self, close_connections: Callable[[str], None] | None = None,
                 broadcasts: Callable[[], list[str]] = broadcast_addresses) -> None:
        self._close_connections = close_connections
        self._broadcasts = broadcasts

    # --- SSH -------------------------------------------------------------------

    def exec_ssh(self, device: Device, command: str, timeout: int = 15, *,
                 worker: SSHWorker | None = None) -> tuple[str, bool]:
        """Команда на хосте; вход не под root без sudo в тексте - с префиксом sudo.

        ``worker`` - свой исполнитель, если после выполнения нужны его признаки
        (обрыв связи после отправки команды).
        """
        try:
            if should_use_sudo(device) and not has_sudo(command):
                command = f"sudo {command}"
            output, ok = (worker or SSHWorker()).execute(device, command, timeout=timeout)
            if not ok:
                log.debug("Управление %s: команда не выполнена: %s", device.host, output)
            return without_sudo_prompt(output or ""), ok
        except Exception as error:  # noqa: BLE001 - причина уходит в итог операции
            log.debug("Управление %s: ошибка SSH: %s", device.host, error)
            return str(error), False

    def _close_veyon(self, host: str) -> None:
        if not host or self._close_connections is None:
            return
        try:
            self._close_connections(host)
        except Exception as error:  # noqa: BLE001
            log.debug("Управление %s: закрытие соединений Veyon: %s", host, error)

    # --- Питание ---------------------------------------------------------------

    def send_power_command(self, device: Device, action: str) -> Outcome:
        """Выключение или перезагрузка; успех - команда отправлена.

        Хост сам рвёт SSH при выключении, поэтому обрыв связи после отправки
        команды ошибкой не считается.
        """
        if not device.host:
            return Outcome(False)
        worker = SSHWorker()
        _output, ok = self.exec_ssh(device, build_power_command(action), timeout=10, worker=worker)
        self._close_veyon(device.host)
        return Outcome(ok or worker.connection_lost_after_dispatch)

    def powerdown(self, device: Device) -> Outcome:
        return self.send_power_command(device, "powerdown")

    def reboot(self, device: Device) -> Outcome:
        return self.send_power_command(device, "reboot")

    def logoff_user(self, device: Device) -> Outcome:
        """Завершить графические сеансы без перезапуска экрана входа.

        Настройки автовхода не меняются: SDDM с Relogin=true может снова выполнить
        автовход даже после обычного завершения сеанса.
        """
        return Outcome(self.logoff_output(device)[1])

    def logoff_output(self, device: Device) -> tuple[str, bool]:
        """Выход пользователя с выводом команды (веб-интерфейс показывает причину сбоя)."""
        if not device.host:
            return "", False
        output, ok = self.exec_ssh(device, build_logoff_command(), timeout=45)
        self._close_veyon(device.host)
        return output, ok

    # --- Блокировка экрана и ввода -------------------------------------------

    def session_lock(self, device: Device, mode: str) -> Outcome:
        """Режим скрипта блокировки; итог хоста пишется в журнал."""
        if not device.host:
            return Outcome(False)
        output, ok = self.exec_ssh(device, build_session_lock_command(mode), timeout=45)
        short, detail = session_lock_message(output)
        if ok:
            log.info("Управление: %s %s: %s", mode, device.host, short)
            return Outcome(True)
        log.warning("Управление: %s %s не выполнено: %s", mode, device.host, short)
        return Outcome(False, short, detail)

    # --- Вход через DBus (org.mos.auth) ---------------------------------------

    def login_user_ssh(self, device: Device, username: str, password: str) -> Outcome:
        """Вход пользователя через DBus org.mos.auth экрана входа SDDM.

        Нужен пакет mos-auth-dbus-conf. Сервис регистрируется плагином SDDM только
        пока показан экран входа (никто не вошёл), при включённой подсистеме
        (`mos-auth-config enable`) и теме SDDM mos-auth. После входа служба Veyon
        перезапускается, иначе она не видит новый сеанс.
        """
        if not device.host:
            return Outcome(False)
        if not username:
            log.warning("Управление: вход на %s без имени пользователя", device.host)
            return Outcome(False, "Не указано имя пользователя для входа")
        out, ok = self.exec_ssh(device, "rpm -q mos-auth-dbus-conf", timeout=5)
        if not ok or not out.strip().startswith("mos-auth-dbus-conf"):
            log.warning("Управление: на %s нет mos-auth-dbus-conf", device.host)
            return Outcome(
                False,
                "На хосте не установлен пакет mos-auth-dbus-conf",
                "Удалённый вход через DBus недоступен - отсутствует пакет "
                "mos-auth-dbus-conf.\nУстановите: dnf install mos-auth-dbus-conf",
            )
        service_out, service_ok = self.exec_ssh(device, "qdbus --system org.mos.auth / 2>&1", timeout=5)
        if not service_ok or "login" not in service_out:
            short, detail = self._diagnose_mos_auth(device, service_out)
            log.warning("Управление: org.mos.auth недоступен на %s: %s", device.host, service_out.strip()[:200])
            return Outcome(False, short, detail)
        command = (
            f"qdbus --system org.mos.auth / login {shlex.quote(username)} {shlex.quote(password)} "
            f"&& sleep 5 && systemctl restart veyon.service"
        )
        if should_use_sudo(device):
            # Префикс sudo охватил бы только первую команду цепочки: оборачивается вся.
            escaped = command.replace("'", "'\\''")
            command = f"sudo bash -c '{escaped}'"
        output, ok = self.exec_ssh(device, command, timeout=30)
        if not ok:
            short, detail = format_login_error(output)
            log.debug("Управление: вход на %s не выполнен: %s", device.host, output)
            return Outcome(False, short, detail)
        self._close_veyon(device.host)
        log.info("Управление: вход на %s выполнен (%s)", device.host, username)
        return Outcome(True)

    def _diagnose_mos_auth(self, device: Device, service_out: str) -> tuple[str, str]:
        """Причина недоступности org.mos.auth: вход уже выполнен, подсистема, SDDM, тема."""
        reasons: list[str] = []
        sessions, _ = self.exec_ssh(device, "loginctl list-sessions --no-legend 2>/dev/null", timeout=5)
        local_users = []
        for line in (sessions or "").strip().splitlines():
            parts = line.split()
            # Колонки: SESSION UID USER SEAT TTY; непустой SEAT - локальный сеанс.
            if len(parts) >= 4 and parts[3] and parts[3] != "-":
                local_users.append(parts[2] if len(parts) > 2 else "?")
        if local_users:
            reasons.append(
                f"На хосте уже выполнен вход: {', '.join(local_users)}. "
                "Выйдите из сессии - DBus-сервис org.mos.auth доступен "
                "только на экране входа SDDM (пока sddm-greeter активен)."
            )
        config_out, _ = self.exec_ssh(
            device,
            "command -v mos-auth-config >/dev/null 2>&1 && "
            "mos-auth-config status 2>&1 || echo '__no_mos_auth_config__'",
            timeout=5,
        )
        config_text = config_out.strip() if config_out else ""
        if "__no_mos_auth_config__" not in config_text and config_text:
            lowered = config_text.lower()
            if "disabled" in lowered or "выключ" in lowered or "отключ" in lowered:
                reasons.append("Подсистема mos-auth отключена. Выполните на хосте: sudo mos-auth-config enable")
        elif "__no_mos_auth_config__" in config_text:
            reasons.append(
                "Утилита mos-auth-config не найдена - подсистема авторизации "
                "mos-auth не установлена. Установите пакет и выполните "
                "sudo mos-auth-config enable."
            )
        sddm_out, _ = self.exec_ssh(device, "systemctl is-active sddm 2>&1", timeout=5)
        sddm_state = sddm_out.strip().lower() if sddm_out else ""
        if sddm_state and sddm_state not in ("active", "activating"):
            reasons.append(
                f"SDDM не активен (состояние: {sddm_state}). "
                "Экран входа не отображается - DBus-сервис не загружен."
            )
        theme_out, _ = self.exec_ssh(
            device,
            "grep -rh '^[[:space:]]*Theme=' /etc/sddm.conf /etc/sddm.conf.d/ 2>/dev/null | head -1",
            timeout=5,
        )
        theme_text = theme_out.strip() if theme_out else ""
        if theme_text:
            theme = theme_text.split("=", 1)[-1].strip() if "=" in theme_text else ""
            if theme and "mos-auth" not in theme.lower():
                reasons.append(
                    f"SDDM тема не mos-auth (текущая: '{theme}'). "
                    "Плагин org.mos.auth загружается только с темой mos-auth."
                )
        elif not local_users and sddm_state in ("active", "activating"):
            reasons.append(
                "SDDM тема не определена (вероятно, тема по умолчанию). "
                "Плагин org.mos.auth требует тему mos-auth. "
                "Проверьте /etc/sddm.conf или /etc/sddm.conf.d/."
            )
        short = reasons[0].split(".")[0] + "." if reasons else "DBus-сервис org.mos.auth недоступен"
        header = "DBus-сервис org.mos.auth не предоставляет метод login (объект / без метода)."
        if reasons:
            detail = header + "\n\nВозможные причины:\n• " + "\n• ".join(reasons)
        else:
            detail = (
                header + "\n\nПроверьте:\n"
                "• На хосте никто не залогинен (SDDM greeter активен).\n"
                "• Выполнено `mos-auth-config enable`.\n"
                "• SDDM тема = mos-auth.\n"
                f"Вывод qdbus: {service_out.strip()[:200]}"
            )
        return short, detail

    # --- Wake-on-LAN -----------------------------------------------------------

    def power_on(self, mac_address: str) -> Outcome:
        """Magic packet на directed broadcast каждого IPv4-интерфейса (порт 9).

        Без найденных интерфейсов - на 255.255.255.255.
        """
        if not mac_address:
            return Outcome(False)
        packet = magic_packet(mac_address)
        if packet is None:
            log.error("Управление: неверный MAC-адрес для WoL: %s", mac_address)
            return Outcome(False)
        targets = self._broadcasts() or ["255.255.255.255"]
        sent = 0
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                for target in targets:
                    try:
                        sock.sendto(packet, (target, 9))
                        sent += 1
                        log.info("Управление: WoL на %s:9 для %s", target, mac_address)
                    except OSError as error:
                        log.warning("Управление: WoL на %s:9 не отправлен: %s", target, error)
        except OSError as error:
            log.error("Управление: ошибка WoL для %s: %s", mac_address, error)
            return Outcome(False)
        return Outcome(sent > 0)
