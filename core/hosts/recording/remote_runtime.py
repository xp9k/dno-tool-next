"""Изолированный Linux-супервизор удалённой записи и трансляции; передаётся по SSH.

Сессия живёт в собственном каталоге (по умолчанию
`~/.local/state/dno-tool/recordings/<iid>`) и не зависит от SSH-соединения:
окно оператора можно закрыть, а затем подключиться к сессии снова по `list`.
Скрипт исполняется системным python3 хоста: только API Python 3.6.
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path


def write_json(path, data):
    """Публиковать состояние только целиком."""
    temporary = path.with_suffix(".new")
    temporary.write_text(json.dumps(data), encoding="utf-8")
    temporary.replace(path)


def process_identity(pid):
    """Проверить поколение PID и маркер среды перед отправкой сигнала."""
    try:
        proc = Path("/proc") / str(pid)
        fields = (proc / "stat").read_text().rsplit(")", 1)[1].split()
        if fields[0] == "Z":
            return None
        marker = (proc / "environ").read_bytes().split(b"\0")
        if ("DNO_RECORDING_SESSION=" + ROOT.name).encode() not in marker:
            return None
        return fields[19]
    except (OSError, IndexError):
        return None


# Завершённая сессия, результат которой оператор не видел, хранится столько же.
PRUNE_AFTER_SEC = 30 * 24 * 3600
# Перезапуск трансляции: пауза растёт до предела, после долгой работы сбрасывается.
RESTART_DELAY_MIN = 1.0
RESTART_DELAY_MAX = 30.0
RESTART_RESET_AFTER = 60.0


def read_json(path, default=None):
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError):
        return default


def alive(identity):
    """Процесс из записи process.json/supervisor.json ещё тот же самый."""
    return bool(
        identity
        and identity.get("start")
        and process_identity(identity["pid"]) == identity["start"]
    )


def status(with_log=True):
    """Размер, завершение и хвост лога возвращаются одним снимком."""
    result_path = ROOT / "result.json"
    identity = read_json(ROOT / "process.json", {})
    supervisor = read_json(ROOT / "supervisor.json", {})
    if result_path.exists():
        result = json.loads(result_path.read_text())
    elif alive(identity):
        result = {"state": "running"}
    elif alive(supervisor):
        # Дочерний процесс трансляции завершился, супервизор ждёт перезапуска.
        result = {"state": "restarting"}
    elif supervisor.get("start"):
        # Супервизор пишет result.json перед выходом при любой ошибке; его нет,
        # значит процесс убит извне (перезагрузка хоста, SIGKILL, выход из сеанса).
        result = {
            "state": "error",
            "interrupted": True,
            "error": "Сессия прервана: процесс на хосте завершён извне "
            "(перезагрузка, выход пользователя или принудительное завершение)",
        }
        write_json(result_path, result)
        result = dict(result)
    else:
        result = {"state": "unknown"}
    result["restarts"] = supervisor.get("restarts", 0)
    if supervisor.get("last_exit") is not None:
        result["last_exit"] = supervisor["last_exit"]
    cfg = json.loads((ROOT / "config.json").read_text())
    output = cfg.get("output", "")
    try:
        result["size"] = Path(output).stat().st_size if output else 0
    except OSError:
        result["size"] = 0
    try:
        with (ROOT / "output.log").open("rb") as log:
            log.seek(0, 2)
            log.seek(max(0, log.tell() - 32768))
            lines = log.read().decode("utf-8", "replace").splitlines()[-100:]
    except OSError:
        lines = []
    if with_log:
        result["log"] = lines
    if result["state"] == "running" and not (ROOT / "ready").exists():
        if output:
            ready = any(
                line.startswith("frame=")
                and line[6:].strip().isdigit()
                and int(line[6:].strip()) > 0
                for line in lines
            )
        else:
            ready = listening(identity["pid"], cfg["port"])
        if ready:
            (ROOT / "ready").touch(mode=0o600)
        else:
            result["state"] = "starting"
    if not output and result["state"] == "running":
        result["viewers"] = viewers(identity["pid"], cfg["port"])
    return result


def process_sockets(pid):
    """Инод-ссылки сокетов процесса; закрывшиеся дескрипторы пропускаются."""
    sockets = set()
    try:
        descriptors = list((Path("/proc") / str(pid) / "fd").iterdir())
    except OSError:
        return sockets
    for descriptor in descriptors:
        try:
            sockets.add(os.readlink(str(descriptor)))
        except OSError:
            # Дескриптор мог закрыться между перечислением и чтением.
            continue
    return sockets


def tcp_rows(port, state):
    """Строки /proc/net/tcp{,6} с локальным портом и состоянием."""
    for table in ("tcp", "tcp6"):
        try:
            rows = (Path("/proc/net") / table).read_text().splitlines()[1:]
        except OSError:
            continue
        for row in rows:
            fields = row.split()
            try:
                if int(fields[1].rsplit(":", 1)[1], 16) == port and fields[3] == state:
                    yield fields
            except (IndexError, ValueError):
                continue


def viewers(pid, port):
    """Число зрителей: установленные TCP-соединения процесса на порту потока.

    Для RTSP считается управляющее соединение клиента, для TCP/HTTP - поток.
    """
    sockets = process_sockets(pid)
    remote = set()
    for fields in tcp_rows(port, "01"):
        if "socket:[" + fields[9] + "]" in sockets:
            remote.add(fields[2])
    return len(remote)


def listening(pid, port):
    """Порт должен принадлежать именно дочернему процессу этой сессии.

    Скрипт исполняется системным python3 хоста, поэтому только API Python 3.6:
    Path.readlink появился лишь в 3.9.
    """
    sockets = process_sockets(pid)
    if not sockets:
        return False
    return any(
        "socket:[" + fields[9] + "]" in sockets for fields in tcp_rows(port, "0A")
    )


def safe_status():
    """Сбой чтения состояния не должен мешать запуску и остановке процесса."""
    try:
        return status()
    except Exception as error:  # noqa: BLE001 - ответ координатору обязателен
        return {
            "state": "unknown",
            "error": "Состояние не прочитано: " + repr(error),
            "log": [],
            "size": 0,
        }


def desktop_environment(display):
    """Найти авторизацию X11 до создания процесса захвата."""
    env = os.environ.copy()
    env["DISPLAY"] = display
    if not env.get("XAUTHORITY"):
        candidates = [Path.home() / ".Xauthority"]
        runtime = Path("/run/user") / str(os.getuid())
        candidates += list(runtime.glob("xauth_*")) + list(
            runtime.glob(".mutter-Xwaylandauth.*")
        )
        for proc in Path("/proc").iterdir():
            if not proc.name.isdigit():
                continue
            try:
                values = dict(
                    v.split(b"=", 1)
                    for v in (proc / "environ").read_bytes().split(b"\0")
                    if b"=" in v
                )
                if (
                    values.get(b"DISPLAY", b"").decode(errors="replace").split(".")[0]
                    == display.split(".")[0]
                    and b"XAUTHORITY" in values
                ):
                    candidates.insert(0, Path(os.fsdecode(values[b"XAUTHORITY"])))
            except OSError:
                pass
        for candidate in candidates:
            if candidate.is_file() and os.access(candidate, os.R_OK):
                env["XAUTHORITY"] = str(candidate)
                break
    return env


def child_argv(cfg):
    """Пути внутри каталога сессии задаются как {root}/...: каталог в домашнем."""
    return [
        str(ROOT) + item[len("{root}") :] if item.startswith("{root}/") else item
        for item in cfg["argv"]
    ]


def stop_requested():
    return (ROOT / "stop.requested").exists()


CHILD = {}


def run_child(argv, env, log):
    """Запустить и дождаться дочерний процесс; PID публикуется до ожидания."""
    child = subprocess.Popen(
        argv,
        stdin=subprocess.DEVNULL,
        stdout=log,
        stderr=subprocess.STDOUT,
        env=env,
        start_new_session=True,
    )
    CHILD["pid"] = child.pid
    write_json(
        ROOT / "process.json",
        {"pid": child.pid, "start": process_identity(child.pid)},
    )
    try:
        return child.wait()
    finally:
        CHILD.pop("pid", None)


def on_stop_signal(signum, frame):
    """SIGINT/SIGTERM супервизору (остановка службы, выключение хоста) = остановка.

    Дочернему процессу уходит SIGINT: ffmpeg и GStreamer закрывают файл.
    """
    try:
        (ROOT / "stop.signal").touch(mode=0o600)
        (ROOT / "stop.requested").touch(mode=0o600)
    except OSError:
        pass
    pid = CHILD.get("pid")
    if pid:
        try:
            os.kill(pid, signal.SIGINT)
        except OSError:
            pass


def supervise():
    """Удерживать дочерний процесс и сохранять результат после финализации.

    Трансляция (без файла записи) после неожиданного завершения процесса
    запускается снова: зритель TCP/HTTP-потока ffmpeg при отключении завершает
    сервер, а сбой GStreamer не должен оставлять хост без трансляции.
    """
    cfg = json.loads((ROOT / "config.json").read_text())
    # Служба systemd стартует с чистым окружением: вернуть окружение SSH-сеанса.
    os.environ.update(read_json(ROOT / "launch_env.json", {}))
    signal.signal(signal.SIGINT, on_stop_signal)
    signal.signal(signal.SIGTERM, on_stop_signal)
    supervisor = {
        "pid": os.getpid(),
        "start": process_identity(os.getpid()),
        "restarts": 0,
        "last_exit": None,
    }
    write_json(ROOT / "supervisor.json", supervisor)
    try:
        env = (
            desktop_environment(cfg.get("display", ":0"))
            if cfg.get("capture_type") == "x11grab"
            else os.environ.copy()
        )
        env.update(cfg.get("env", {}))
        env["DNO_RECORDING_SESSION"] = ROOT.name
        argv = child_argv(cfg)
        if not shutil.which(argv[0]):
            raise RuntimeError("Не найдена программа: " + argv[0])
        output = cfg.get("output")
        if output:
            target = Path(output)
            target.parent.mkdir(parents=True, exist_ok=True)
            if shutil.disk_usage(target.parent).free < 64 * 1024 * 1024:
                raise RuntimeError("Недостаточно свободного места (требуется 64 МиБ)")
            # Эксклюзивное создание сохраняет существующую запись при совпадении имени.
            fd = os.open(target, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            os.close(fd)
        restart = bool(cfg.get("restart")) and not output
        delay = RESTART_DELAY_MIN
        with (ROOT / "output.log").open("ab") as log:
            while True:
                started = time.monotonic()
                code = run_child(argv, env, log)
                if not restart or stop_requested():
                    break
                supervisor["restarts"] += 1
                supervisor["last_exit"] = code
                write_json(ROOT / "supervisor.json", supervisor)
                if time.monotonic() - started >= RESTART_RESET_AFTER:
                    delay = RESTART_DELAY_MIN
                # Готовность нового процесса проверяется заново.
                try:
                    (ROOT / "ready").unlink()
                except OSError:
                    pass
                message = "[dno-tool] процесс завершился с кодом {}, перезапуск через {:.0f} с\n"
                log.write(message.format(code, delay).encode("utf-8"))
                log.flush()
                deadline = time.monotonic() + delay
                while time.monotonic() < deadline and not stop_requested():
                    time.sleep(0.2)
                if stop_requested():
                    break
                delay = min(delay * 2, RESTART_DELAY_MAX)
        requested = stop_requested()
        valid = not output or (
            Path(output).is_file() and Path(output).stat().st_size > 0
        )
        # Трансляция без файла: запрошенная остановка - успех при любом коде (FFmpeg,
        # ждущий зрителя на порту, после SIGINT выходит с кодом 1).
        ok = valid and (
            code == 0
            or (requested and (not output or code in (255, -signal.SIGINT, -signal.SIGTERM)))
        )
        result = {"state": "completed" if ok else "error", "exit_code": code}
        if (ROOT / "stop.signal").exists():
            result["warning"] = (
                "Сессию остановила система: остановка службы, выключение хоста "
                "или выход пользователя из всех сеансов"
            )
        write_json(ROOT / "result.json", result)
    except Exception as error:  # noqa: BLE001 - результат обязателен при любой ошибке процесса
        write_json(ROOT / "result.json", {"state": "error", "error": str(error)})


def acknowledge(snap):
    """Итог, полученный оператором, больше не предлагается при подключении."""
    if snap.get("state") in ("completed", "error"):
        try:
            (ROOT / "acknowledged").touch(mode=0o600)
        except OSError:
            pass
    return snap


# Окружение SSH-сеанса, нужное захвату (звук, X11) и поиску программ.
PASS_ENV = (
    "PATH",
    "HOME",
    "USER",
    "LOGNAME",
    "SHELL",
    "LANG",
    "LANGUAGE",
    "XDG_RUNTIME_DIR",
    "DBUS_SESSION_BUS_ADDRESS",
    "PULSE_SERVER",
    "XAUTHORITY",
    "DISPLAY",
)


def kill_user_processes():
    """logind завершает процессы сеанса при выходе (KillUserProcesses=yes)."""
    try:
        out = subprocess.check_output(
            [
                "busctl",
                "get-property",
                "org.freedesktop.login1",
                "/org/freedesktop/login1",
                "org.freedesktop.login1.Manager",
                "KillUserProcesses",
            ],
            stderr=subprocess.DEVNULL,
            timeout=5,
        )
        return out.decode().strip() == "b true"
    except Exception:  # noqa: BLE001 (нет busctl или logind: проверить нельзя)
        return False


def lingering():
    try:
        import pwd

        name = pwd.getpwuid(os.getuid()).pw_name
    except (ImportError, KeyError):
        return False
    return Path("/var/lib/systemd/linger", name).exists()


def launch_supervisor(options=None):
    """Запустить супервизор вне SSH-сеанса; вернуть (способ, предупреждение).

    Процесс в области SSH-сеанса systemd завершает при отключении, если
    включён KillUserProcesses (так на МОС), и setsid от этого не спасает.
    Root запускает системную службу; остальные - системную службу от своего
    имени через sudo (если разрешено), иначе службу пользователя.
    """
    options = options or {}
    env = dict(
        (key, value)
        for key, value in os.environ.items()
        if key in PASS_ENV or key.startswith("LC_")
    )
    write_json(ROOT / "launch_env.json", env)
    argv = [sys.executable, os.path.abspath(__file__), str(ROOT), "supervise"]
    notes = []
    systemd_run = shutil.which("systemd-run")
    modes = []
    if systemd_run and os.getuid() == 0:
        modes.append(("systemd", [], [], None))
    elif systemd_run:
        if options.get("sudo"):
            password = options.get("password") or ""
            # Служба системная, но от имени пользователя входа: доступ к его
            # сеансу X11/звуку и файлам такой же, как при обычном запуске.
            modes.append(
                (
                    "systemd-sudo",
                    ["sudo", "-S", "-p", ""] if password else ["sudo", "-n"],
                    ["--uid", str(os.getuid()), "--gid", str(os.getgid())],
                    (password + "\n").encode() if password else None,
                )
            )
        if os.environ.get("XDG_RUNTIME_DIR"):
            modes.append(("systemd-user", [], ["--user"], None))
    for name, prefix, extra, stdin_data in modes:
        command = (
            prefix
            + [systemd_run]
            + extra
            + [
                "--unit",
                "dno-recording-" + ROOT.name,
                "--collect",
                "--quiet",
                # Сигнал только супервизору: он пересылает ffmpeg ровно один SIGINT.
                # Второй сигнал ffmpeg считает прерыванием и не дописывает файл.
                "-p",
                "KillMode=mixed",
                "-p",
                "KillSignal=SIGINT",
                "-p",
                "TimeoutStopSec=25",
                "--setenv=DNO_RECORDING_SESSION=" + ROOT.name,
            ]
            + argv
        )
        try:
            result = subprocess.run(
                command,
                input=stdin_data,
                stdin=None if stdin_data is not None else subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                timeout=15,
            )
        except (OSError, subprocess.SubprocessError) as error:
            notes.append(name + ": " + str(error))
            continue
        if result.returncode == 0:
            warning = ""
            if name == "systemd-user" and kill_user_processes() and not lingering():
                warning = (
                    "Служба пользователя завершится, когда пользователь выйдет из "
                    "всех сеансов (KillUserProcesses=yes, linger выключен). "
                    "Для работы без входа используйте вход под root или "
                    "loginctl enable-linger"
                )
            return name, warning
        notes.append(name + ": " + result.stdout.decode("utf-8", "replace").strip())
    environment = os.environ.copy()
    environment["DNO_RECORDING_SESSION"] = ROOT.name
    with (ROOT / "supervisor.log").open("ab") as log:
        subprocess.Popen(
            argv,
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=log,
            env=environment,
            start_new_session=True,
        )
    warning = ""
    if os.getuid() != 0 and kill_user_processes():
        warning = (
            "systemd-run недоступен, а KillUserProcesses=yes: процесс завершится "
            "после отключения SSH"
        )
    if notes:
        warning = (warning + ". " if warning else "") + "; ".join(notes)
    return "setsid", warning


def operate(action):
    """Запуск и остановка имеют ограниченное время подтверждения."""
    if action == "start":
        # Параметры запуска (sudo и пароль) приходят JSON-ом через stdin, не в argv.
        options = {}
        if sys.argv[3:4] == ["-"]:
            try:
                options = json.loads(sys.stdin.read() or "{}")
            except (OSError, ValueError):
                options = {}
        launcher, warning = launch_supervisor(options)
        (ROOT / "launcher").write_text(launcher)
        extra = {"launcher": launcher}
        if warning:
            extra["warning"] = warning
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            snap = safe_status()
            if snap["state"] in ("completed", "error"):
                return acknowledge(dict(snap, **extra))
            if snap["state"] == "running":
                return dict(snap, **extra)
            time.sleep(0.1)
        return dict(
            safe_status(),
            state="unknown",
            error="Запуск не подтверждён; проверьте состояние или остановите сессию",
        )
    if action == "stop":
        snap = safe_status()
        if snap["state"] in ("completed", "error"):
            return acknowledge(snap)
        identity = read_json(ROOT / "process.json", {})
        supervisor = read_json(ROOT / "supervisor.json", {})
        child_alive = alive(identity)
        if not child_alive and not alive(supervisor):
            if not identity:
                return dict(snap, state="unknown", error="Нет подтверждённого PID")
            return dict(
                snap, state="unknown", error="Принадлежность процесса не подтверждена"
            )
        # Флаг читает и супервизор: во время паузы перед перезапуском
        # сигнал отправлять некому, он завершится сам.
        (ROOT / "stop.requested").touch(mode=0o600)
        if child_alive:
            try:
                os.kill(identity["pid"], signal.SIGINT)
            except ProcessLookupError:
                pass
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            snap = safe_status()
            if snap["state"] in ("completed", "error"):
                return acknowledge(snap)
            time.sleep(0.1)
        return dict(safe_status(), state="unknown", error="Остановка не подтверждена")
    return acknowledge(safe_status())


def safe_directory(path):
    """Служебный каталог принадлежит пользователю и закрыт для остальных."""
    try:
        info = path.lstat()
    except OSError:
        return False
    return (
        not path.is_symlink()
        and info.st_uid == os.getuid()
        and not info.st_mode & 0o077
    )


def list_sessions(base):
    """Все сессии пользователя: активные и завершённые без подтверждения.

    Завершённые и уже показанные оператору каталоги (и забытые дольше
    PRUNE_AFTER_SEC) удаляются; файл записи вне каталога не трогается.
    """
    global ROOT
    sessions = []
    if not safe_directory(base):
        return sessions
    now = time.time()
    for entry in sorted(base.iterdir()):
        if not safe_directory(entry) or not (entry / "config.json").exists():
            continue
        ROOT = entry
        meta = read_json(entry / "meta.json", {})
        snap = safe_status_light()
        finished = snap["state"] in ("completed", "error")
        acknowledged = (entry / "acknowledged").exists()
        try:
            age = now - entry.stat().st_mtime
        except OSError:
            age = 0
        stale = snap["state"] == "unknown" and age > PRUNE_AFTER_SEC
        if (finished and (acknowledged or age > PRUNE_AFTER_SEC)) or stale:
            shutil.rmtree(str(entry), ignore_errors=True)
            continue
        snap.update(iid=entry.name, meta=meta, acknowledged=acknowledged)
        sessions.append(snap)
    return sessions


def safe_status_light():
    try:
        return status(with_log=False)
    except Exception as error:  # noqa: BLE001 (один битый каталог не скрывает остальные)
        return {"state": "unknown", "error": repr(error), "size": 0}


if __name__ == "__main__":
    # Относительный путь считается от домашнего каталога (так передаёт оператор).
    ROOT = Path(os.path.expanduser(sys.argv[1]))
    if not ROOT.is_absolute():
        ROOT = Path.home() / ROOT
    if sys.argv[2] == "list":
        print(json.dumps(list_sessions(ROOT), ensure_ascii=False), flush=True)
        raise SystemExit(0)
    if not safe_directory(ROOT):
        raise RuntimeError("Небезопасный служебный каталог")
    if sys.argv[2] == "supervise":
        supervise()
    else:
        print(json.dumps(operate(sys.argv[2]), ensure_ascii=False), flush=True)
