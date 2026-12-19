"""Временный HTTPS-источник трёх файлов LiveOS без распаковки образа на диск."""

from __future__ import annotations

import hashlib
import ipaddress
import re
import secrets
import ssl
import tempfile
import threading
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from typing import Any, BinaryIO, Callable

from cryptography import x509
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from core.hosts.clone.remote import RemoteError
from core.hosts.install.iso import IsoInfo, IsoReader

STAGES = {
    "ram": "Сеть dracut готова. Выделение памяти для LiveOS",
    "download": "Загрузка squashfs.img по HTTPS",
    "size": "Проверка размера полученного образа",
    "verify": "Проверка SHA-256 LiveOS на хосте",
    "marker": "SHA-256 совпала. Создание отметки загрузки",
    "mount": "Подготовка корневой ФС LiveOS (dmsquash-live-root)",
    "root": "Корневая ФС подготовлена. Ожидание монтирования",
    "screen": "Настройка защищённого экрана LiveOS",
    "pivot": "Корневая ФС смонтирована. Ожидание запуска экрана LiveOS",
    "desktop": "Xvnc запущен. Проверка сети после перехода в LiveOS",
    "network": "Связь с ядром из LiveOS подтверждена",
    "restored": "Связь с ядром восстановлена после перезапуска сетевой карты",
    "listening": "LiveOS запущена. Xvnc готов, служба экрана слушает порт VNC хоста",
    "emergency": "Аварийный режим dracut. На хосте проверьте /run/initramfs/rdsosreport.txt",
}


def certificate(address: str) -> tuple[ssl.SSLContext, str]:
    """Доверие на одну установку. Сертификат передаётся по каналу Recovery."""
    key = Ed25519PrivateKey.generate()
    name = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, "DNO LiveOS")])
    now = datetime.now(timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number(x509.random_serial_number()).not_valid_before(now - timedelta(days=1))
            .not_valid_after(now + timedelta(days=1))
            .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ipaddress.IPv4Address(address))]), False)
            .sign(key, None)).public_bytes(serialization.Encoding.PEM)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    with tempfile.TemporaryDirectory() as folder:
        pem = Path(folder) / "source.pem"
        pem.touch(mode=0o600)
        pem.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                          serialization.NoEncryption()) + cert)
        context.load_cert_chain(pem)
    return context, cert.decode()


Meter = Callable[[str, int, int], None]


def catalog(handle: BinaryIO, info: IsoInfo, report: Callable[[str], None] | None = None,
            meter: Meter | None = None) -> dict[str, tuple[int, int, str]]:
    """Проверить диапазоны ISO и посчитать SHA-256 перед сменой ядра."""
    item = info.installer
    if info.error or not item or len(item.initrd) != 1 or "root=live:" not in item.args:
        raise RemoteError(info.error or "Нужен образ МОС LiveOS с одним initrd")
    reader = IsoReader(handle)
    result = {}
    for key, path in (("kernel", item.kernel), ("initrd", item.initrd[0]), ("squashfs.img", "LiveOS/squashfs.img")):
        entry = reader.find(path)
        if not entry or entry.is_dir or not entry.size or entry.lba * reader.block + entry.size > info.size:
            raise RemoteError("Не найден файл в образе: " + path)
        offset = entry.lba * reader.block
        if report:
            report(f"Расчёт SHA-256 {key} ({entry.size / 1048576:.1f} МиБ)")
        handle.seek(offset)
        digest = hashlib.sha256()
        left = entry.size
        percent = -1
        while left:
            data = handle.read(min(left, 1024 ** 2))
            if not data:
                raise RemoteError("Файл ISO оборвался")
            digest.update(data)
            left -= len(data)
            value = (entry.size - left) * 100 // entry.size
            if meter and value != percent:
                percent = value
                meter(f"Расчёт SHA-256 {key}", entry.size - left, entry.size)
        result[key] = (offset, entry.size, digest.hexdigest())
    return result


class LiveSource(HTTPServer):
    """Один получатель, ограниченное время жизни, доступ по случайному пути."""

    def __init__(self, address: str, handle: BinaryIO, info: IsoInfo,
                 report: Callable[[str], None] | None = None, meter: Meter | None = None) -> None:
        files = catalog(handle, info, report, meter)
        context, cert = certificate(address)
        prefix = "/" + secrets.token_hex(24) + "/"
        self.sent = threading.Event()
        self.failure = ""
        self.last = "Ожидание запроса от Recovery"
        self.report = report
        source = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, format: str, *args: Any) -> None:
                pass

            def do_GET(self) -> None:
                if not self.path.startswith(prefix):
                    self.send_error(404)
                    return
                key = self.path[len(prefix):]
                if key.startswith("stage/") and source.stage(key[6:]):
                    self.send_response(204)
                    self.end_headers()
                    return
                if key not in files:
                    self.send_error(404)
                    return
                offset, left, _ = files[key]
                total = left
                source.progress(f"Передача {key} на хост ({total / 1048576:.1f} МиБ)")
                handle.seek(offset)
                self.send_response(200)
                self.send_header("Content-Length", str(left))
                self.end_headers()
                step = -1
                while left:
                    data = handle.read(min(left, 1024 ** 2))
                    if not data:
                        source.failure = f"Не удалось дочитать {key} из ISO"
                        return
                    try:
                        self.wfile.write(data)
                    except OSError:
                        source.progress(f"Передача {key} прервана на {(total - left) * 100 // total}%")
                        return
                    left -= len(data)
                    percent = (total - left) * 100 // total
                    if meter and percent != step:
                        source.last = f"Передача {key}: {percent}%"
                        meter(f"Передача {key}", total - left, total)
                    elif not meter and key == "squashfs.img" and percent // 10 > max(0, step) // 10 and left:
                        source.progress(f"LiveOS: отправлено {percent}% ({(total - left) // 1048576} МиБ)")
                    step = percent
                source.progress(f"{key} отправлен полностью ({total / 1048576:.1f} МиБ)")
                if key == "squashfs.img":
                    source.sent.set()

        super().__init__((address, 0), Handler)
        self.context = context
        self.params = dict(url=f"https://{address}:{self.server_port}{prefix}", cert=cert,
                           size=files["squashfs.img"][1], digest=files["squashfs.img"][2],
                           kernel=files["kernel"][2], initrd=files["initrd"][2])

    def progress(self, text: str) -> None:
        self.last = text
        if self.report:
            self.report(text)

    def stage(self, code: str) -> bool:
        # Принимаем только известные этапы, не произвольный текст из сети.
        error = re.fullmatch(r"fail-([a-z]+)-([0-9]{1,3})", code)
        name = error[1] if error else code
        if name not in STAGES:
            return False
        text = STAGES[name]
        if error:
            text = f"Ошибка на этапе «{text}», код {error[2]}. Журнал хоста: /run/initramfs/dno-live.log"
        if error or name == "emergency":
            self.failure = text
        self.progress("Хост: " + text)
        return True

    def get_request(self) -> tuple[Any, Any]:
        raw, address = super().get_request()
        with raw:
            raw.settimeout(30)
            return self.context.wrap_socket(raw, server_side=True), address
