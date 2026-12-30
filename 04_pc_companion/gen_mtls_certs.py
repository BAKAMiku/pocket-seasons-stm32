"""
桌面四季（Pocket Seasons）阶段 2 · 双向认证 mTLS 自签证书生成工具。

生成文件（全部输出到指定目录，切勿提交私钥到 Git）：
  - ca.crt / ca.key             : 私有根 CA
  - bridge_server.crt / .key    : ESP32-C3 无线桥服务端证书（含 IP SAN 与域名 SAN）
  - pc_client.crt / .key        : Windows PC 伴侣客户端证书
  - bridge_certs.h              : 可直接复制到 03_firmware/esp32c3_wifi_bridge/include/ 的 C 字符串头文件

用法示例：
  python gen_mtls_certs.py --out-dir ./certs --bridge-ip 192.168.1.88 --server-name pocket-seasons-bridge.local
"""

from __future__ import annotations

import argparse
import datetime
import ipaddress
import pathlib
from typing import Optional

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID


def _utc_now() -> datetime.datetime:
    return datetime.datetime.now(datetime.timezone.utc)


def generate_mtls_bundle(
    out_dir: pathlib.Path,
    bridge_ip: str = "127.0.0.1",
    server_name: str = "pocket-seasons-bridge.local",
    valid_days: int = 1825,
    write_c_header: bool = True,
) -> dict[str, pathlib.Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    now = _utc_now()
    not_before = now - datetime.timedelta(minutes=5)
    not_after = now + datetime.timedelta(days=valid_days)

    # 1. Root CA (ECDSA P-256: 体积小、ESP32-C3 握手极快)
    ca_key = ec.generate_private_key(ec.SECP256R1())
    ca_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "PocketSeasons-Local-CA")])
    ca_cert = (
        x509.CertificateBuilder()
        .subject_name(ca_name)
        .issuer_name(ca_name)
        .public_key(ca_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(not_before)
        .not_valid_after(not_after)
        .add_extension(x509.BasicConstraints(ca=True, path_length=0), critical=True)
        .add_extension(
            x509.KeyUsage(
                digital_signature=True,
                content_commitment=False,
                key_encipherment=False,
                data_encipherment=False,
                key_agreement=False,
                key_cert_sign=True,
                crl_sign=True,
                encipher_only=False,
                decipher_only=False,
            ),
            critical=True,
        )
        .sign(ca_key, hashes.SHA256())
    )

    # 2. Bridge Server Cert (ESP32-C3)
    srv_key = ec.generate_private_key(ec.SECP256R1())
    srv_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, server_name)])
    san_entries: list[x509.GeneralName] = [
        x509.DNSName(server_name),
        x509.DNSName("localhost"),
        x509.IPAddress(ipaddress.ip_address("127.0.0.1")),
    ]
    if bridge_ip and bridge_ip != "127.0.0.1":
        san_entries.append(x509.IPAddress(ipaddress.ip_address(bridge_ip)))

    srv_cert = (
        x509.CertificateBuilder()
        .subject_name(srv_name)
        .issuer_name(ca_name)
        .public_key(srv_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(not_before)
        .not_valid_after(not_after)
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .add_extension(x509.SubjectAlternativeName(san_entries), critical=False)
        .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
        .sign(ca_key, hashes.SHA256())
    )

    # 3. PC Client Cert
    cli_key = ec.generate_private_key(ec.SECP256R1())
    cli_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "PocketSeasons-PC-Companion")])
    cli_cert = (
        x509.CertificateBuilder()
        .subject_name(cli_name)
        .issuer_name(ca_name)
        .public_key(cli_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(not_before)
        .not_valid_after(not_after)
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.CLIENT_AUTH]), critical=False)
        .sign(ca_key, hashes.SHA256())
    )

    def _write_cert(path: pathlib.Path, cert: x509.Certificate) -> bytes:
        pem = cert.public_bytes(serialization.Encoding.PEM)
        path.write_bytes(pem)
        return pem

    def _write_key(path: pathlib.Path, key: ec.EllipticCurvePrivateKey) -> bytes:
        pem = key.private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption(),
        )
        path.write_bytes(pem)
        return pem

    paths: dict[str, pathlib.Path] = {
        "ca_cert": out_dir / "ca.crt",
        "ca_key": out_dir / "ca.key",
        "server_cert": out_dir / "bridge_server.crt",
        "server_key": out_dir / "bridge_server.key",
        "client_cert": out_dir / "pc_client.crt",
        "client_key": out_dir / "pc_client.key",
    }

    ca_pem = _write_cert(paths["ca_cert"], ca_cert)
    _write_key(paths["ca_key"], ca_key)
    srv_pem = _write_cert(paths["server_cert"], srv_cert)
    srv_key_pem = _write_key(paths["server_key"], srv_key)
    _write_cert(paths["client_cert"], cli_cert)
    _write_key(paths["client_key"], cli_key)

    if write_c_header:
        hdr = out_dir / "bridge_certs.h"
        hdr_text = (
            "#pragma once\n\n"
            "// Auto-generated by 04_pc_companion/gen_mtls_certs.py — DO NOT COMMIT PRIVATE KEYS\n\n"
            f'static const char BRIDGE_CA_CERT_PEM[] = R"PEM(\n{ca_pem.decode("ascii")})PEM";\n\n'
            f'static const char BRIDGE_SERVER_CERT_PEM[] = R"PEM(\n{srv_pem.decode("ascii")})PEM";\n\n'
            f'static const char BRIDGE_SERVER_KEY_PEM[] = R"PEM(\n{srv_key_pem.decode("ascii")})PEM";\n'
        )
        hdr.write_text(hdr_text, encoding="utf-8")
        paths["c_header"] = hdr

    return paths


def main(argv: Optional[list[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Generate local mTLS certificates for Pocket Seasons Wi-Fi bridge")
    ap.add_argument("--out-dir", type=pathlib.Path, default=pathlib.Path("certs"), help="输出目录（默认 ./certs）")
    ap.add_argument("--bridge-ip", type=str, default="192.168.1.88", help="ESP32-C3 路由器保留静态 IP")
    ap.add_argument("--server-name", type=str, default="pocket-seasons-bridge.local", help="服务端证书 CN/SAN 域名")
    ap.add_argument("--days", type=int, default=1825, help="有效期天数（默认 5 年）")
    args = ap.parse_args(argv)

    paths = generate_mtls_bundle(
        out_dir=args.out_dir,
        bridge_ip=args.bridge_ip,
        server_name=args.server_name,
        valid_days=args.days,
    )
    print(f"[OK] mTLS 证书套件已生成至: {args.out_dir.resolve()}")
    for k, p in paths.items():
        print(f"  - {k:12s}: {p.name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
