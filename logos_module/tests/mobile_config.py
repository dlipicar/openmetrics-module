#!/usr/bin/env python3
"""Write a deterministic CBOR logos-core-nim.app-config.v1 document for
openmetrics_mobile_host (mobile plan M2.4).

Registers four direct_static instances:
  - driver      (openmetrics_test_driver, orchestration role, G921 interim)
  - mock_data   (mock_data_module, implements lcn.metrics_source)
  - mock_text   (mock_text_module, implements lcn.metrics_source)
  - openmetrics (openmetrics_module, port 0 on 127.0.0.1, targets mock_data + mock_text)
"""

import argparse
import struct
from pathlib import Path


def head(major: int, n: int) -> bytes:
    if n < 24:
        return bytes([(major << 5) | n])
    for ai, fmt in ((24, ">B"), (25, ">H"), (26, ">I"), (27, ">Q")):
        if n < (1 << (8 * struct.calcsize(fmt))):
            return bytes([(major << 5) | ai]) + struct.pack(fmt, n)
    raise ValueError(n)


def enc(v) -> bytes:
    if isinstance(v, bool):
        return b"\xf5" if v else b"\xf4"
    if isinstance(v, int):
        if v < 0:
            return head(1, -1 - v)
        return head(0, v)
    if isinstance(v, str):
        b = v.encode("utf-8")
        return head(3, len(b)) + b
    if isinstance(v, (bytes, bytearray)):
        b = bytes(v)
        return head(2, len(b)) + b
    if isinstance(v, list):
        return head(4, len(v)) + b"".join(enc(x) for x in v)
    if isinstance(v, dict):
        items = sorted((enc(k), enc(x)) for k, x in v.items())
        return head(5, len(items)) + b"".join(k + x for k, x in items)
    raise TypeError(type(v))


def commitment(root_hex: str) -> dict:
    return {
        "commitment_model": "logos.commitment-model.2026-10",
        "hash_profile": "logos.hash-profile.2026-08.choice-index",
        "hash_suite": "logos.hash-suite.blake3-256",
        "schema_root": bytes.fromhex(root_hex.strip()),
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--base", required=True)
    ap.add_argument("--openmetrics-root", required=True)
    ap.add_argument("--openmetrics-cfg-decl", required=True)
    ap.add_argument("--mock-data-root", required=True)
    ap.add_argument("--mock-text-root", required=True)
    ap.add_argument("--metrics-source-root", required=True)
    args = ap.parse_args()

    cfg_decl = Path(args.openmetrics_cfg_decl).read_bytes()
    ms_commit = commitment(args.metrics_source_root)

    om_value = enc(
        {
            "listen_host": "127.0.0.1",
            "port": 0,
            "auto_start": True,
            "scrape_timeout_ms": 20000,
            "targets": [
                {"name": "mock_data_module", "label": "storage", "format": "data"},
                {"name": "mock_text_module", "label": "blockchain", "format": "text"},
            ],
        }
    )

    doc = {
        "runtime": {
            "work_dir": args.base + "/work",
            "store_dir": args.base + "/store",
            "state_root": args.base + "/state",
        },
        "policy": {"kind": "allow-all"},
        "orchestration": "driver",
        "modules": [
            {
                "instance": "driver",
                "module": "openmetrics_test_driver",
                "implementation": {"strategy": "direct_static", "binding": "openmetrics_test_driver"},
                "state_assignment": "driver",
            },
            {
                "instance": "mock_data",
                "module": "mock_data_module",
                "implementation": {"strategy": "direct_static", "binding": "mock_data_module"},
                "primary_contract": commitment(args.mock_data_root),
                "implements": [ms_commit],
            },
            {
                "instance": "mock_text",
                "module": "mock_text_module",
                "implementation": {"strategy": "direct_static", "binding": "mock_text_module"},
                "primary_contract": commitment(args.mock_text_root),
                "implements": [ms_commit],
            },
            {
                "instance": "openmetrics",
                "module": "openmetrics_module",
                "implementation": {"strategy": "direct_static", "binding": "openmetrics_module"},
                "primary_contract": commitment(args.openmetrics_root),
                "state_assignment": "openmetrics",
                "configuration": cfg_decl,
                "provisioned_configuration": om_value,
            },
        ],
    }

    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(enc(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
