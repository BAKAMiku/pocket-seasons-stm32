"""Windows DPAPI secure storage for cloud READ_TOKEN (zero external dependencies, v1.3 §6.1)."""
from __future__ import annotations

import base64
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
from typing import Optional

from env_store import default_app_data_dir


class _DATA_BLOB(ctypes.Structure):
    _fields_ = [("cbData", wintypes.DWORD), ("pbData", ctypes.POINTER(ctypes.c_char))]


def _dpapi_available() -> bool:
    return os.name == "nt" and hasattr(ctypes, "windll") and hasattr(ctypes.windll, "crypt32")


def protect_secret(plaintext: str) -> bytes:
    raw = plaintext.encode("utf-8")
    if not _dpapi_available():
        return base64.b64encode(raw)
    crypt32 = ctypes.windll.crypt32
    kernel32 = ctypes.windll.kernel32
    buf = ctypes.create_string_buffer(raw, len(raw))
    blob_in = _DATA_BLOB(len(raw), buf)
    blob_out = _DATA_BLOB()
    if not crypt32.CryptProtectData(
        ctypes.byref(blob_in),
        "PocketSeasonsCloudToken",
        None,
        None,
        None,
        0,
        ctypes.byref(blob_out),
    ):
        raise OSError("Windows DPAPI CryptProtectData failed")
    try:
        return ctypes.string_at(blob_out.pbData, blob_out.cbData)
    finally:
        kernel32.LocalFree(blob_out.pbData)


def unprotect_secret(blob: bytes) -> str:
    if not blob:
        return ""
    if not _dpapi_available():
        return base64.b64decode(blob).decode("utf-8")
    crypt32 = ctypes.windll.crypt32
    kernel32 = ctypes.windll.kernel32
    buf = ctypes.create_string_buffer(blob, len(blob))
    blob_in = _DATA_BLOB(len(blob), buf)
    blob_out = _DATA_BLOB()
    if not crypt32.CryptUnprotectData(
        ctypes.byref(blob_in),
        None,
        None,
        None,
        None,
        0,
        ctypes.byref(blob_out),
    ):
        raise OSError("Windows DPAPI CryptUnprotectData failed")
    try:
        return ctypes.string_at(blob_out.pbData, blob_out.cbData).decode("utf-8")
    finally:
        kernel32.LocalFree(blob_out.pbData)


def default_token_path() -> Path:
    return default_app_data_dir() / "cloud_read_token.dpapi"


def save_cloud_read_token(token: str, path: Optional[Path] = None) -> Path:
    target = path or default_token_path()
    target.parent.mkdir(parents=True, exist_ok=True)
    if not token:
        target.unlink(missing_ok=True)
        return target
    protected = protect_secret(token)
    target.write_bytes(protected)
    return target


def load_cloud_read_token(path: Optional[Path] = None) -> str:
    target = path or default_token_path()
    if not target.is_file():
        return ""
    try:
        return unprotect_secret(target.read_bytes())
    except Exception:
        return ""
