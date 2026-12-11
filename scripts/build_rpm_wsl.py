"""Передаёт ключ текущего сборщика на локальный стенд через stdin без записи в архив."""

from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from core.setup import recovery_keys  # noqa: E402


def main(args: list[str]) -> int:
    """Запускать только штатный локальный сценарий RPM, без командной строки с секретом."""
    distribution, archive, target, qt, dest, *flags = args
    runner = ROOT / ".cache/linux-build/run-wsl-build.sh"
    if runner.read_bytes() != (ROOT / "packaging/linux/run-wsl-build.sh").read_bytes().replace(b"\r\n", b"\n"):
        raise ValueError("Копия сценария RPM на стенде не соответствует исходникам")
    linux = f"/mnt/{runner.drive[0].lower()}/{runner.as_posix()[3:]}"
    command = [
        "wsl.exe", "-d", distribution, "-u", "root", "--exec", "bash",
        linux, archive, target, qt, dest, "--builder=" + recovery_keys.fingerprint(), *flags,
    ]
    return subprocess.run(command, input=recovery_keys.private_key().private_bytes_raw()).returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
