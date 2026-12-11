"""Штатный образ DNO Recovery из комплекта программы."""

import json
import sys
from pathlib import Path

from core.setup.resources import asset_path

FILE_NAME = "recovery.efi"
AGENT_CERT_DER = "MIH/MIGyoAMCAQICEHqJUgLEm50gZcXJDvHUHy0wBQYDK2VwMBgxFjAUBgNVBAMMDWRuby10b29sIG5vZGUwIBcNMjAwMTAxMDAwMDAwWhgPOTk5OTEyMzEyMzU5NTlaMBgxFjAUBgNVBAMMDWRuby10b29sIG5vZGUwKjAFBgMrZXADIQCUh6BiQ6+PHC6bx6MOErNhmpj5RW8MBk4Qp12I439nS6MQMA4wDAYDVR0TAQH/BAIwADAFBgMrZXADQQCiTnR1XhWD9iU+cHa42XyVq1Nqo/aM86hbOKyYrNAP9IXtnzq11GwSOUvzPc08cwYpdAMEezOG44yoAqUXMV0G"
SHA256 = "88531180996af5655431680255d7294436f2d2f6149c08cae0182a15949e1f83"
IMAGE = asset_path(FILE_NAME)

# Проверенный штатный образ в исходниках остаётся резервом для чистого checkout.
# В готовом ядре эталон хранится внутри бинарника, отдельно от внешнего EFI.
BUILDER = ""
if getattr(sys, "frozen", False):
    from _recovery_identity import AGENT_CERT_DER, SHA256
else:
    _bundle = Path(__file__).resolve().parents[2] / "dist/recovery"
    _manifest = _bundle / "manifest.json"
    if _manifest.is_file():
        _meta = json.loads(_manifest.read_text(encoding="utf-8"))
        if _meta["schema"] != 1 or _meta["architecture"] != "x86_64":
            raise ValueError("Неподдерживаемый манифест Recovery")
        IMAGE = _bundle / FILE_NAME
        SHA256 = _meta["files"][FILE_NAME]
        AGENT_CERT_DER = _meta["agent"]
        BUILDER = _meta["builder"]
