"""Things the server and the client must agree on."""

from __future__ import annotations

import base64
import hashlib
import json
import os
import re
import secrets
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import (
    Ed25519PrivateKey,
    Ed25519PublicKey,
)

PROTOCOL_VERSION = 1
DEFAULT_PORT = 8765
AUTH_CONTEXT = b"ckcollab-auth-v1\x00"

# Limits (the server enforces them, the client stays under them)
MAX_MESSAGE_BYTES = 16 * 1024 * 1024
MAX_PREAUTH_BYTES = 4096
BATCH_ENTITIES = 400
BATCH_BYTES = 512 * 1024

USER_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.\-]{0,31}$")


def home_dir() -> Path:
    """~/.ckcollab, overridable for tests."""
    return Path(os.environ.get("CKCOLLAB_HOME") or Path.home() / ".ckcollab")


def auth_payload(cert_sha256: bytes, nonce: bytes, public_raw: bytes) -> bytes:
    """What the client signs. Binding the server certificate stops a rogue
    server from replaying our signature against the real one."""
    return AUTH_CONTEXT + cert_sha256 + nonce + public_raw


def public_raw(key: Ed25519PublicKey) -> bytes:
    return key.public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def public_openssh(key: Ed25519PublicKey) -> str:
    return key.public_bytes(serialization.Encoding.OpenSSH, serialization.PublicFormat.OpenSSH).decode()


def parse_public_openssh(text: str) -> Ed25519PublicKey:
    """Accepts 'ssh-ed25519 AAAA... [comment]'."""
    parts = text.split()
    if len(parts) < 2 or parts[0] != "ssh-ed25519":
        raise ValueError("expected an 'ssh-ed25519 AAAA...' public key")
    key = serialization.load_ssh_public_key(f"{parts[0]} {parts[1]}".encode())
    if not isinstance(key, Ed25519PublicKey):
        raise ValueError("not an Ed25519 key")
    return key


def load_or_create_key(path: Path) -> Ed25519PrivateKey:
    if path.exists():
        key = serialization.load_ssh_private_key(path.read_bytes(), password=None)
        if not isinstance(key, Ed25519PrivateKey):
            raise ValueError(f"{path} is not an Ed25519 private key")
        return key
    key = Ed25519PrivateKey.generate()
    write_private(path, key.private_bytes(
        serialization.Encoding.PEM,
        serialization.PrivateFormat.OpenSSH,
        serialization.NoEncryption(),
    ))
    path.with_suffix(".pub").write_text(public_openssh(key.public_key()) + "\n", encoding="utf-8")
    return key


def write_private(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "wb") as handle:
        handle.write(data)


def fingerprint(der_certificate: bytes) -> str:
    return hashlib.sha256(der_certificate).hexdigest()


def b64(data: bytes) -> str:
    return base64.b64encode(data).decode("ascii")


def unb64(text: str) -> bytes:
    return base64.b64decode(text.encode("ascii"), validate=True)


def dumps(message: dict) -> str:
    return json.dumps(message, separators=(",", ":"), ensure_ascii=False)


def layers_overlap(a: str, b: str) -> bool:
    """A lock covers a layer and its sub-layers (that is how the editor locks)."""
    return a == b or a.startswith(b + "/") or b.startswith(a + "/")


def covers(locked: str, layer: str) -> bool:
    return layer == locked or layer.startswith(locked + "/")


# Session IDs are read out and typed by hand: no I, L, O, U, 0 or 1.
SESSION_ID_ALPHABET = "ABCDEFGHJKMNPQRSTVWXYZ23456789"
SESSION_ID_LENGTH = 6


def new_session_id() -> str:
    return "".join(secrets.choice(SESSION_ID_ALPHABET) for _ in range(SESSION_ID_LENGTH))


def parse_session_id(text: str) -> str:
    """Canonical form of a typed ID (any case), or '' if it cannot be one."""
    text = text.strip().upper()
    if len(text) != SESSION_ID_LENGTH or any(c not in SESSION_ID_ALPHABET for c in text):
        return ""
    return text
