"""Удалённая запись: параметры сеанса, команда процесса и отменяемые SSH-операции.

Процесс захвата (FFmpeg или GStreamer) запускает на хосте супервизор
`remote_runtime.py`: он передаётся вместе с параметрами в служебный каталог
`~/.local/state/dno-tool/recordings/<id>` и отвечает JSON-снимком состояния на
`start`, `status`, `stop`. Сессия от SSH и окна не зависит: `list` находит её снова.
"""

from __future__ import annotations

import base64
import copy
import json
import re
import secrets
import shlex
import sys
import threading
from core.context import CtxThread
import time
import zlib
from dataclasses import dataclass, field
from fractions import Fraction
from pathlib import Path
from typing import Any
from uuid import uuid4

from core.commands.device import Device

RUNTIME_SCRIPT = "remote_runtime.py"
RTSP_SCRIPT = "gst_rtsp_server.py"
# Каталог сессий относительно домашнего каталога пользователя входа: переживает
# перезагрузку и закрытие окна; путь передаётся без раскрытия ~ на стороне ядра.
RECORDINGS_DIR = ".local/state/dno-tool/recordings"
RTSP_USER = "dno"


def resource_text(name: str) -> str:
    """Передаваемый скрипт: рядом с модулем или внутри сборки PyInstaller."""
    for path in (
        Path(__file__).with_name(name),
        Path(getattr(sys, "_MEIPASS", ".")) / "core" / "hosts" / "recording" / name,
    ):
        if path.is_file():
            return path.read_text(encoding="utf-8")
    raise FileNotFoundError(name)


def desktop_command(command: str) -> str:
    """Команда в окружении X11 сеанса: тот же поиск XAUTHORITY, что и у захвата."""
    runtime = resource_text(RUNTIME_SCRIPT)
    definition = runtime[runtime.index("def desktop_environment("): runtime.index("def supervise(")]
    code = "import os; from pathlib import Path; import subprocess\n" + definition
    code += "\nraise SystemExit(subprocess.call(" + repr(shlex.split(command)) + ", env=desktop_environment(':0.0')))"
    return "python3 -c " + shlex.quote(code)


def bitrate(value: str) -> int:
    """Битрейт в записи FFmpeg («2M», «128k») в биты в секунду."""
    suffix = value[-1:].lower()
    factor = {"k": 1000, "m": 1000000, "g": 1000000000}.get(suffix, 1)
    return int(float(value[:-1] if factor != 1 else value) * factor)


def stream_url(host: str, transport: str, port: int) -> str:
    if transport == "http":
        return f"http://{host}:{port}/stream.ts"
    if transport == "rtsp":
        return f"rtsp://{host}:{port}/stream"
    return f"tcp://{host}:{port}"


def supports_password(settings: dict) -> bool:
    """Пароль умеет только RTSP-сервер GStreamer; у FFmpeg TCP/HTTP его нет."""
    return settings.get("engine") == "gstreamer" and settings.get("transport") == "rtsp"


@dataclass(frozen=True)
class RecordingSession:
    iid: str
    device: Device = field(compare=False)
    settings_json: str
    mode: str
    output: str
    url: str
    password: str = ""
    created: float = 0.0

    @classmethod
    def create(cls, device: Device, settings: dict, mode: str, output: str = "",
               protect: bool = False) -> "RecordingSession":
        # Устройство копируется: правка хоста во время сеанса его не меняет.
        url = stream_url(device.host, settings["transport"], settings["port"])
        password = secrets.token_urlsafe(9) if protect and mode == "stream" and supports_password(settings) else ""
        return cls(uuid4().hex, copy.deepcopy(device), json.dumps(settings), mode, output, url, password, time.time())

    @classmethod
    def from_remote(cls, device: Device, entry: dict) -> "RecordingSession":
        """Сессия по ответу `list`: окно открыто заново или ядро перезапущено."""
        meta = entry.get("meta") or {}
        settings = meta.get("settings") or {}
        mode = meta.get("mode") if meta.get("mode") in ("stream", "record") else "stream"
        iid = str(entry.get("iid", ""))
        if not iid.isalnum():
            raise ValueError("Неверный идентификатор сессии")
        url = stream_url(device.host, str(settings.get("transport") or "tcp"), int(settings.get("port") or 0))
        return cls(iid, copy.deepcopy(device), json.dumps(settings), mode, str(meta.get("output") or ""), url,
                   str(meta.get("password") or ""), float(meta.get("created") or 0.0))

    @property
    def settings(self) -> dict:
        return json.loads(self.settings_json)

    @property
    def directory(self) -> str:
        return RECORDINGS_DIR + "/" + self.iid

    @property
    def player_url(self) -> str:
        """URL для плеера и копирования: с логином и паролем, если они заданы."""
        if not self.password:
            return self.url
        scheme, rest = self.url.split("://", 1)
        return f"{scheme}://{RTSP_USER}:{self.password}@{rest}"

    def meta(self) -> dict:
        """Описание сессии на хосте: по нему окно подключается к ней снова."""
        return {"iid": self.iid, "mode": self.mode, "output": self.output, "settings": self.settings,
                "password": self.password, "created": self.created}


def prepare_settings(settings: dict[str, Any], device_entry: dict | None = None,
                     monitor: dict | None = None) -> dict[str, Any]:
    """Итоговые параметры захвата: формат камеры по сканированию, обрезка монитора.

    `device_entry` - запись сканирования выбранной камеры, `monitor` - выбранный монитор.
    """
    result = dict(settings)
    if result.get("capture_type") == "v4l2":
        if device_entry is not None:
            choices = []
            formats = device_entry.get("formats") or {}
            order = [fmt for fmt in device_entry.get("format_order") or [] if fmt in formats]
            for fmt in order + [fmt for fmt in formats if fmt not in order]:
                rates = formats[fmt].get(result["resolution"])
                if rates is not None and (not rates or result["fps"] in rates):
                    choices.append(fmt)
            if not result.get("input_format"):
                if not choices:
                    raise ValueError("Камера не поддерживает выбранные разрешение и FPS")
                result["input_format"] = "mjpeg" if "mjpeg" in choices else choices[0]
            elif result["input_format"] not in choices:
                raise ValueError("Формат камеры не поддерживает выбранные разрешение и FPS")
    elif monitor is not None:
        result.update(
            monitor_x_offset=monitor["x_offset"],
            monitor_y_offset=monitor["y_offset"],
            monitor_width=monitor["width"],
            monitor_height=monitor["height"],
            crop_left=monitor["x_offset"],
            crop_top=monitor["y_offset"],
            crop_right=monitor.get("screen_width", monitor["width"] + monitor["x_offset"])
            - monitor["x_offset"] - monitor["width"],
            crop_bottom=monitor.get("screen_height", monitor["height"] + monitor["y_offset"])
            - monitor["y_offset"] - monitor["height"],
        )
    return result


def build_config(session: RecordingSession) -> dict:
    """Аргументы процесса без оболочки: argv для супервизора на хосте."""
    s = session.settings
    source, capture = s["capture_type"], s["capture_input"]
    width, height = map(int, s["resolution"].split("x"))
    fps = s["fps"]
    cfg: dict[str, Any] = {
        "capture_type": source,
        "display": capture,
        "port": s["port"],
        "output": session.output,
    }
    if s.get("engine") == "gstreamer" and session.mode == "stream":
        if s["transport"] not in ("rtsp", "tcp"):
            raise ValueError("GStreamer поддерживает RTSP и TCP")
        if s["transport"] == "rtsp":
            gst = dict(
                s,
                width=width,
                height=height,
                audio=s["enable_audio"],
                bitrate_kbps=bitrate(s["bitrate"]) // 1000,
                audio_bitrate=bitrate(s["audio_bitrate"]),
            )
            # Путь внутри каталога сессии подставляет супервизор: каталог в домашнем.
            cfg["argv"] = ["python3", "{root}/" + RTSP_SCRIPT, str(s["port"]), "/stream", json.dumps(gst)]
            cfg["rtsp_script"] = resource_text(RTSP_SCRIPT)
            cfg["restart"] = True
            if session.password:
                # Пароль - через окружение: командную строку видят все пользователи хоста.
                cfg["env"] = {"DNO_RTSP_USER": RTSP_USER, "DNO_RTSP_PASSWORD": session.password}
            return cfg
        parts = ["gst-launch-1.0", "-e"]
        rate = Fraction(str(fps)).limit_denominator(1001)
        gst_fps = f"{rate.numerator}/{rate.denominator}"
        if source == "x11grab":
            parts += ["ximagesrc", "display-name=" + capture, "use-damage=false", "!",
                      f"video/x-raw,framerate={gst_fps}"]
            if "crop_left" in s:
                parts += ["!", "videocrop"] + [f"{key}={s['crop_' + key]}" for key in ("left", "top", "right", "bottom")]
            parts += ["!", "videoscale", "!", f"video/x-raw,width={width},height={height}"]
        else:
            parts += ["v4l2src", "device=" + capture, "!"]
            fmt = s.get("input_format")
            raw_formats = {
                "yuyv422": "YUY2",
                "nv12": "NV12",
                "uyvy422": "UYVY",
                "yuv420p": "I420",
                "rgb24": "RGB",
                "bgr24": "BGR",
            }
            if fmt and fmt not in ("mjpeg", "h264") and fmt not in raw_formats:
                raise ValueError("Неподдерживаемый формат камеры GStreamer: " + fmt)
            caps = ("image/jpeg" if fmt == "mjpeg" else "video/x-h264" if fmt == "h264"
                    else "video/x-raw" + (",format=" + raw_formats[fmt] if fmt else ""))
            parts += [f"{caps},width={width},height={height},framerate={gst_fps}"]
            if fmt == "mjpeg":
                parts += ["!", "jpegdec"]
            elif fmt == "h264":
                parts += ["!", "h264parse", "!", "avdec_h264"]
        parts += ["!", "videoconvert", "!", "video/x-raw,format=I420", "!", "queue", "max-size-buffers=3",
                  "max-size-bytes=0", "max-size-time=0", "leaky=downstream", "!"]
        codec = s["codec"]
        if codec in ("libx264", "libx265"):
            parts += ["x264enc" if codec == "libx264" else "x265enc", "tune=zerolatency", "speed-preset=ultrafast",
                      f"bitrate={bitrate(s['bitrate']) // 1000}"]
        elif codec in ("mpeg2video", "mpeg4"):
            parts += ["avenc_" + codec, f"bitrate={bitrate(s['bitrate'])}"]
        else:
            raise ValueError("Неподдерживаемый видеокодек GStreamer")
        parts += ["!", "mux."]
        if s["enable_audio"]:
            parts += ["pulsesrc" if s["audio_source"] == "pulse" else "alsasrc", "device=" + s["audio_input"], "!",
                      "audioconvert", "!", "audioresample", "!"]
            enc = {"aac": "avenc_aac", "libmp3lame": "lamemp3enc", "libopus": "opusenc"}.get(s["audio_codec"])
            if not enc:
                raise ValueError("Неподдерживаемый аудиокодек GStreamer")
            parts += [enc, f"bitrate={bitrate(s['audio_bitrate']) // (1000 if enc == 'lamemp3enc' else 1)}"]
            if enc == "lamemp3enc":
                parts += ["target=bitrate"]
            parts += ["!", "mux."]
        parts += ["mpegtsmux", "name=mux", "!", "tcpserversink", "host=0.0.0.0", f"port={s['port']}"]
        cfg["argv"] = parts
        cfg["restart"] = True
        return cfg
    args = [s.get("ffmpeg_path") or "ffmpeg", "-nostdin", "-hide_banner", "-progress", "pipe:1", "-nostats",
            "-f", source, "-framerate", str(fps)]
    if source == "v4l2":
        if s.get("input_format"):
            args += ["-input_format", s["input_format"]]
        args += ["-video_size", s["resolution"]]
    elif s.get("monitor_width"):
        args += ["-video_size", f"{s['monitor_width']}x{s['monitor_height']}"]
        capture += f"+{s['monitor_x_offset']},{s['monitor_y_offset']}"
    args += ["-i", capture]
    if s["enable_audio"]:
        audio_input = s["audio_input"]
        if s["audio_source"] == "alsa" and audio_input.startswith("hw:"):
            audio_input = "plug" + audio_input
        args += ["-f", s["audio_source"], "-ar", "48000", "-i", audio_input]
    args += ["-c:v", s["codec"]]
    if s["codec"] in ("libx264", "libx265"):
        args += ["-preset", "veryfast" if session.mode == "record" else "ultrafast"]
        if session.mode == "stream":
            args += ["-tune", "zerolatency"]
    args += ["-pix_fmt", "yuv420p", "-vf", f"scale={width}:{height}", "-b:v", s["bitrate"], "-r", str(fps)]
    args += ["-c:a", s["audio_codec"], "-b:a", s["audio_bitrate"]] if s["enable_audio"] else ["-an"]
    if session.mode == "record":
        args += ["-y", session.output]
    elif s["transport"] == "tcp":
        args += ["-f", "mpegts", f"tcp://0.0.0.0:{s['port']}?listen=1"]
    elif s["transport"] == "http":
        args += ["-listen", "1", "-f", "mpegts", f"http://0.0.0.0:{s['port']}/stream.ts"]
    else:
        raise ValueError("FFmpeg поддерживает TCP и HTTP")
    # Трансляция переживает отключение зрителя: FFmpeg с listen=1 после него
    # завершается, супервизор запускает его снова.
    cfg["restart"] = session.mode == "stream"
    cfg["argv"] = args
    return cfg


# --- SSH-операции -----------------------------------------------------------------


class RecordingSSH:
    """Свои SSH-клиент и каналы с отменой и общим сроком операции.

    `run()` выполняется в рабочем потоке; ошибка остаётся в `error`, итог - в `result`.
    """

    def __init__(self, device: Device, timeout: float = 40) -> None:
        self.device = copy.deepcopy(device)
        self.cancelled = threading.Event()
        self.timeout = timeout
        self.client = None
        self.result: Any = None
        self.error = ""
        self.deadline = time.monotonic() + timeout

    def cancel(self) -> None:
        self.cancelled.set()

    def connect_ssh(self) -> None:
        import paramiko

        from core.commands.executor_base import create_ssh_client

        self.deadline = time.monotonic() + self.timeout
        self.check()
        self.client = paramiko.SSHClient()
        connection_done = threading.Event()

        def interrupt() -> None:
            while not connection_done.wait(0.05):
                if self.cancelled.is_set() or time.monotonic() >= self.deadline:
                    self.client.close()
                    return

        watcher = CtxThread(target=interrupt, name="recording-connect", daemon=True)
        watcher.start()
        try:
            create_ssh_client(self.device, client=self.client, connect_timeout=5)
        finally:
            connection_done.set()
            watcher.join(1)
        self.check()

    def check(self) -> None:
        if self.cancelled.is_set():
            raise InterruptedError("Операция отменена")
        if time.monotonic() >= self.deadline:
            raise TimeoutError("Истекло время SSH-операции")

    def execute(self, command: str, input_text: str = "") -> tuple[str, str, int]:
        self.check()
        channel = self.client.get_transport().open_session(timeout=5)
        # Сторож закрывает только свой канал, в том числе зависший запрос exec.
        done = threading.Event()

        def watchdog() -> None:
            while not done.wait(0.05):
                if self.cancelled.is_set() or time.monotonic() >= self.deadline:
                    channel.close()
                    return

        watcher = CtxThread(target=watchdog, name="recording-channel", daemon=True)
        watcher.start()
        output, errors = bytearray(), bytearray()
        try:
            channel.settimeout(1)
            channel.exec_command(command)
            if input_text:
                channel.sendall(input_text.encode())
            channel.shutdown_write()
            while True:
                self.check()
                for ready, receive, buffer in (
                    (channel.recv_ready, channel.recv, output),
                    (channel.recv_stderr_ready, channel.recv_stderr, errors),
                ):
                    if ready():
                        buffer.extend(receive(65536))
                        if len(buffer) > 2 * 1024 * 1024:
                            raise ValueError("Слишком большой ответ SSH")
                if channel.exit_status_ready() and not channel.recv_ready() and not channel.recv_stderr_ready():
                    return (output.decode("utf-8", "replace"), errors.decode("utf-8", "replace"),
                            channel.recv_exit_status())
                if channel.closed:
                    raise ConnectionError("SSH-канал закрыт без результата")
                self.cancelled.wait(0.02)
        finally:
            done.set()
            channel.close()
            watcher.join(1)

    def perform(self) -> None:
        raise NotImplementedError

    def run(self) -> None:
        try:
            self.connect_ssh()
            self.perform()
        except Exception as error:  # noqa: BLE001 - ошибка передаётся координатору после завершения потока
            self.error = str(error)
        finally:
            if self.client is not None:
                self.client.close()


class SessionOperation(RecordingSSH):
    """Запуск, опрос или остановка процесса сеанса через супервизор на хосте."""

    def __init__(self, session: RecordingSession, action: str) -> None:
        super().__init__(session.device)
        self.session, self.action = session, action
        self.dispatched = False

    def perform(self) -> None:
        root = self.session.directory
        if self.action == "start":
            config = build_config(self.session)
            if "rtsp_script" in config:
                # Без привязок Gst сервер падает трейсбеком в журнале: говорим причину сразу.
                out, err, code = self.execute(gst_check_command())
                if code:
                    raise RuntimeError(
                        "На хосте не установлен GStreamer для RTSP ("
                        + (out.strip() or err.strip() or f"проверка завершилась с кодом {code}")
                        + "). Нажмите «Установить» рядом с выбором движка и повторите запуск")
            # Супервизор на хосте лежит под именем runtime.py.
            files = {"runtime.py": resource_text(RUNTIME_SCRIPT),
                     "meta.json": json.dumps(self.session.meta(), ensure_ascii=False)}
            if "rtsp_script" in config:
                files[RTSP_SCRIPT] = config.pop("rtsp_script")
            files["config.json"] = json.dumps(config)
            payload = base64.b64encode(zlib.compress(json.dumps(files, ensure_ascii=False).encode())).decode()
            # config.json пишется последним: list считает сессией только каталог с ним.
            bootstrap = (
                "import os,json,base64,zlib; from pathlib import Path; "
                f"os.umask(0o077); base=Path.home()/{RECORDINGS_DIR!r}; "
                "base.mkdir(mode=0o700,parents=True,exist_ok=True); base.chmod(0o700); "
                f"p=base/{self.session.iid!r}; p.mkdir(mode=0o700); "
                f"files=json.loads(zlib.decompress(base64.b64decode({payload!r}))); "
                "[(p/name).write_text(files[name],encoding='utf-8') "
                "for name in sorted(files, key=lambda n: n=='config.json')]"
            )
            out, err, code = self.execute("python3 -c " + shlex.quote(bootstrap))
            if code:
                raise RuntimeError(err or out)
        options = self._launch_options() if self.action == "start" else None
        self.dispatched = True
        # Путь сессии относительный: cd без аргументов переходит в домашний каталог.
        out, err, code = self.execute(
            "cd && python3 " + shlex.quote(root + "/runtime.py") + " " + shlex.quote(root) + " " + self.action
            + (" -" if options else ""),
            json.dumps(options) if options else "")
        if code:
            raise RuntimeError(err or out)
        self.result = json.loads(out)

    def _launch_options(self) -> dict:
        """Разрешение sudo для запуска системной службы не под root.

        Вход не под root повышает права через sudo, кроме хоста с исключением
        «не повышать права»; пароль учётных данных уходит только в stdin.
        """
        from core.commands.executor_base import get_credentials
        from core.commands.sudo_utils import should_use_sudo

        try:
            creds = get_credentials(self.device, use_key=False)
        except Exception:  # noqa: BLE001 - без учётных данных остаётся служба пользователя
            return {}
        if creds.username == "root" or not should_use_sudo(self.device, creds.username):
            return {}
        return {"sudo": True, "password": creds.password or ""}


class ListSessions(RecordingSSH):
    """Сессии хоста, запущенные раньше (окно закрывали): `result` - список снимков.

    Скрипт передаётся через stdin: сессий может не быть, а с ними и копии супервизора.
    """

    def __init__(self, device: Device) -> None:
        super().__init__(device, timeout=30)
        self.result: list[dict] = []

    def perform(self) -> None:
        out, err, code = self.execute("cd && python3 - " + shlex.quote(RECORDINGS_DIR) + " list",
                                      resource_text(RUNTIME_SCRIPT))
        if code:
            raise RuntimeError(err or out)
        self.result = [entry for entry in json.loads(out) if isinstance(entry, dict)]


# Проверка на хосте: python3 видит привязки Gst, GstRtsp и GstRtspServer (их ставят пакеты
# *-gir1.0). Код ответа 0 - всё есть; иначе в stdout причина одной строкой. Только Python 3.6.
GST_CHECK_SCRIPT = """import os, sys
paths = "/usr/lib64/girepository-1.0:/usr/lib/girepository-1.0"
if os.environ.get("GI_TYPELIB_PATH"):
    paths += ":" + os.environ["GI_TYPELIB_PATH"]
os.environ["GI_TYPELIB_PATH"] = paths
try:
    import gi
except ImportError:
    print("у python3 нет модуля gi (пакет python3-gobject)")
    sys.exit(1)
missing = []
for name in ("Gst", "GstRtsp", "GstRtspServer"):
    try:
        gi.require_version(name, "1.0")
    except (ValueError, ImportError):
        missing.append(name)
if missing:
    print("нет привязок GStreamer: " + ", ".join(missing))
    sys.exit(1)
"""


def gst_check_command() -> str:
    """Команда проверки GStreamer для RTSP на хосте."""
    return "python3 -c " + shlex.quote(GST_CHECK_SCRIPT)


GST_PACKAGES = [
    "gstreamer1.0-tools",
    "gstreamer1.0-plugins-base",
    "gstreamer1.0-plugins-good",
    "gstreamer1.0-plugins-bad",
    "gstreamer1.0-plugins-ugly",
    "gstreamer1.0-rtsp-server",
    "gstreamer1.0-libav",
    "gstreamer1.0-pulse",
    "gstreamer1.0-vaapi",
    "lib64gstrtspserver-gir1.0",
    "python3-gobject",
]


class InstallGStreamer(RecordingSSH):
    """Установка зависимостей GStreamer через dnf с общим сроком и отменой."""

    def __init__(self, device: Device) -> None:
        super().__init__(device, timeout=300)

    def perform(self) -> None:
        from core.commands.executor_base import get_credentials
        from core.commands.sudo_utils import should_use_sudo, wrap_sudo_cmd

        packages = list(GST_PACKAGES)
        for typelib in ("Gst-1.0", "GstRtsp-1.0", "GstRtspServer-1.0"):
            found, _, _ = self.execute(
                f"find /usr/lib64/girepository-1.0 /usr/lib/girepository-1.0 -name '{typelib}.typelib' "
                "2>/dev/null | head -1")
            if not found.strip():
                # Пакет архитектуры хоста: зеркало отдаёт и i686, а его привязки python3 не загрузит.
                found, _, _ = self.execute(
                    f"dnf repoquery --whatprovides '*/{typelib}.typelib' --qf '%{{name}} %{{arch}}' 2>/dev/null"
                    " | awk -v a=\"$(uname -m)\" '$2==a || $2==\"noarch\" {print $1; exit}'")
                if found.strip():
                    packages.append(found.strip().splitlines()[0])
        command = "dnf install -y " + " ".join(shlex.quote(p) for p in packages)
        sudo = should_use_sudo(self.device)
        password = get_credentials(self.device, use_key=False).password if sudo else None
        out, err, code = self.execute(wrap_sudo_cmd(command, sudo),
                                      (password + "\n") if password is not None else "")
        if code:
            raise RuntimeError(err or out or f"dnf завершился с кодом {code}")
        # Установка пакетов не гарантирует, что python3 хоста увидит GStreamer: проверяем сами.
        out, err, code = self.execute(gst_check_command())
        if code:
            raise RuntimeError("Пакеты установлены, но GStreamer недоступен для python3 хоста: "
                               + (out.strip() or err.strip() or f"код {code}"))
        self.result = "GStreamer установлен"


class SSHCheck(RecordingSSH):
    """Проверка SSH-соединения: `result` = (успех, текст)."""

    def __init__(self, device: Device) -> None:
        super().__init__(device, timeout=12)

    def perform(self) -> None:
        started = time.monotonic()
        out, err, code = self.execute("echo OK")
        self.result = (code == 0 and out.strip() == "OK",
                       err or f"SSH OK ({(time.monotonic() - started) * 1000:.0f} мс)")


VIDEO_SCAN_COMMAND = (
    'for dev in /dev/video*; do [ -c "$dev" ] || continue; '
    'echo "DEVICE:$dev"; '
    "if command -v v4l2-ctl >/dev/null 2>&1; then "
    'v4l2-ctl --device="$dev" --list-formats-ext 2>&1; '
    'elif command -v ffmpeg >/dev/null 2>&1; then ffmpeg -f v4l2 -list_formats all -i "$dev" 2>&1 || true; '
    'else echo "Для сканирования камеры нужен v4l2-ctl или ffmpeg" >&2; exit 1; fi; '
    "echo END_DEVICE; done"
)
AUDIO_SCAN_COMMAND = (
    "if command -v pactl >/dev/null 2>&1; then pactl list short sources 2>/dev/null; fi; "
    "if command -v arecord >/dev/null 2>&1; then arecord -l 2>/dev/null; fi; true"
)


class Scan(RecordingSSH):
    """Камеры, источники звука и (для экрана) мониторы X11: `result` = (видео, звук, мониторы)."""

    def __init__(self, device: Device, scan_monitors: bool = False) -> None:
        super().__init__(device, timeout=35)
        self.scan_monitors = scan_monitors

    def perform(self) -> None:
        video, err, code = self.execute(VIDEO_SCAN_COMMAND)
        if code:
            raise RuntimeError(err or video)
        audio, _, _ = self.execute(AUDIO_SCAN_COMMAND)
        monitors = []
        if self.scan_monitors:
            monitor, err, code = self.execute(desktop_command("xrandr --listmonitors"))
            if code:
                raise RuntimeError(err or monitor or "Не удалось получить список мониторов X11")
            monitors = parse_monitors(monitor)
        self.result = (parse_video(video), parse_audio(audio), monitors)


_V4L2_FORMATS = {
    "MJPG": "mjpeg",
    "JPEG": "mjpeg",
    "MJPEG": "mjpeg",
    "YUYV": "yuyv422",
    "YUY2": "yuyv422",
    "NV12": "nv12",
    "UYVY": "uyvy422",
    "YU12": "yuv420p",
    "RGB3": "rgb24",
    "BGR3": "bgr24",
    "H264": "h264",
}


def parse_video(output: str) -> list:
    """Камеры из `v4l2-ctl --list-formats-ext` (или `ffmpeg -list_formats`)."""
    devices: list[dict] = []
    current = None
    fmt = None
    sizes: list[str] = []
    for line in output.splitlines():
        line = line.strip()
        if line.startswith("DEVICE:"):
            current = {"device": line[7:], "capabilities": {}, "mjpeg_caps": {}, "formats": {}}
            devices.append(current)
            fmt, sizes = None, []
        elif line == "END_DEVICE":
            current = None
        elif current is not None:
            match = re.match(r"\[\d+\]:\s*'([^']+)'", line)
            if match:
                fmt = _V4L2_FORMATS.get(match[1].upper())
                sizes = []
            elif line.startswith("Size: Discrete"):
                sizes = re.findall(r"\d+x\d+", line)
            elif line.startswith("Size: Stepwise"):
                match = re.search(r"(\d+)x(\d+) - (\d+)x(\d+) with step (\d+)/(\d+)", line)
                sizes = []
                if match:
                    lo_w, lo_h, hi_w, hi_h, step_w, step_h = map(int, match.groups())
                    for w, h in ((1920, 1080), (1280, 720), (1024, 768), (800, 600), (640, 480)):
                        if (lo_w <= w <= hi_w and lo_h <= h <= hi_h and (w - lo_w) % max(1, step_w) == 0
                                and (h - lo_h) % max(1, step_h) == 0):
                            sizes.append(f"{w}x{h}")
            elif line.startswith("Interval:") and fmt:
                match = re.search(r"\((\d+(?:\.\d+)?) fps\)", line)
                if match:
                    fps: float | int = float(match[1])
                    fps = int(fps) if float(fps).is_integer() else fps
                    for size in sizes:
                        for caps in (current["capabilities"], current["formats"].setdefault(fmt, {})):
                            if fps not in caps.setdefault(size, []):
                                caps[size].append(fps)
                        if fmt == "mjpeg":
                            current["mjpeg_caps"] = current["formats"][fmt]
            elif "[video4linux2" in line:
                match = re.search(r"(?:Raw|Compressed)\s*:\s*(\w+)\s*:.*?:\s*(.*)", line)
                if match:
                    fallback_fmt = match[1].lower()
                    for size in re.findall(r"\d+x\d+", match[2]):
                        current["capabilities"].setdefault(size, [])
                        current["formats"].setdefault(fallback_fmt, {}).setdefault(size, [])
    # Порядок форматов камеры (JSON-объект клиента его не хранит): по нему выбирается формат «Авто».
    for device in devices:
        device["format_order"] = list(device["formats"])
    return devices


def parse_audio(output: str) -> list:
    """Источники звука из `pactl list short sources` и `arecord -l`."""
    devices = []
    for line in output.splitlines():
        line = line.strip()
        if not line:
            continue
        # pactl list short sources: ID, имя, модуль, формат, каналы, состояние (через табуляцию)
        if re.match(r"^\d+\s+\S+", line):
            parts = line.split("\t")
            if len(parts) >= 2:
                name = parts[1].strip()
                devices.append({"name": name, "description": name, "driver": "pulse"})
        # arecord -l: card 0: PCH [Intel PCH], device 0: ALC256 Analog [ALC256 Analog]
        elif line.lower().startswith("card "):
            match = re.search(r"card\s+(\d+)[^,]+,\s*device\s+(\d+):\s+(.+)", line, re.IGNORECASE)
            if match:
                devices.append({"name": f"hw:{match.group(1)},{match.group(2)}",
                                "description": match.group(3).strip(), "driver": "alsa"})
    return devices


def parse_monitors(output: str) -> list:
    """Мониторы из `xrandr --listmonitors` (запасной вариант - строки `connected`)."""
    monitors: list[dict] = []
    if not output:
        return monitors
    # 0: +*HDMI-1 1920/527x1080/296+0+0  HDMI-1
    for line in output.splitlines():
        match = re.match(r"^(\d+):\s+\+?\*?(\S+)\s+(\d+)/\d+x(\d+)/\d+\+(\d+)\+(\d+)\s+(\S+)", line.strip())
        if match:
            name = match.group(2)
            monitors.append({
                "index": int(match.group(1)),
                "name": name,
                "display_name": match.group(7) if match.group(7) != name else name,
                "width": int(match.group(3)),
                "height": int(match.group(4)),
                "x_offset": int(match.group(5)),
                "y_offset": int(match.group(6)),
                "x11_input": ":0.0",
            })
    # HDMI-1 connected primary 1920x1080+0+0 (normal left...)
    if not monitors:
        for line in output.splitlines():
            match = re.match(r"^(\S+)\s+connected\s+(?:primary\s+)?(\d+)x(\d+)\+(\d+)\+(\d+)", line.strip())
            if match:
                name = match.group(1)
                monitors.append({
                    "index": len(monitors),
                    "name": name,
                    "display_name": name,
                    "width": int(match.group(2)),
                    "height": int(match.group(3)),
                    "x_offset": int(match.group(4)),
                    "y_offset": int(match.group(5)),
                    "x11_input": ":0.0",
                })
    # Общий размер виртуального экрана нужен обрезке монитора.
    if monitors:
        screen_w = max(m["x_offset"] + m["width"] for m in monitors)
        screen_h = max(m["y_offset"] + m["height"] for m in monitors)
        for monitor in monitors:
            monitor["screen_width"] = screen_w
            monitor["screen_height"] = screen_h
    return monitors
