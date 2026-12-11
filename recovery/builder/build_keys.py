"""В initramfs входит только пара среды. Сертификат ядра передаётся при установке."""

import base64
import json
import sys
from pathlib import Path

from cryptography.hazmat.primitives import serialization

from core.nodes.crypto import generate_keypair, private_key_from_base64, private_key_to_base64
from core.nodes.transport import node_certificate


def build(work: Path) -> None:
    """Повторная сборка в том же каталоге сохраняет доверие уже установленных образов."""
    ram = work / "root" / "ram"
    keys = work / "keys"
    keys.mkdir(mode=0o700, exist_ok=True)

    def key(name: str):
        path = keys / name
        if not path.exists():
            path.touch(mode=0o600, exist_ok=False)
            path.write_text(private_key_to_base64(generate_keypair()[0]), encoding="ascii")
        return private_key_from_base64(path.read_text(encoding="ascii"))

    agent = key("recovery-agent.key")
    cert = node_certificate(agent)
    pem = serialization.Encoding.PEM
    (ram / "core.crt").unlink(missing_ok=True)
    (ram / "agent.pem").write_bytes(agent.private_bytes(pem, serialization.PrivateFormat.PKCS8,
                                                        serialization.NoEncryption()) + cert.public_bytes(pem))
    public = dict(agent=base64.b64encode(cert.public_bytes(serialization.Encoding.DER)).decode("ascii"))
    (work / "root" / "recovery.pub").write_text(json.dumps(public) + "\n", encoding="ascii")


if __name__ == "__main__":
    if sys.argv[1] == "--test-profile":
        from core.hosts.clone.remote_clone import write_recovery_conf

        cert = node_certificate(generate_keypair()[0])
        public = base64.b64encode(cert.public_bytes(serialization.Encoding.DER)).decode("ascii")
        write_recovery_conf(sys.argv[2], dict(peer="", port=8810, public_key_cert=public))
    else:
        build(Path(sys.argv[1]))
