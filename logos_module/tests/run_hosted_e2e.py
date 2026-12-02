#!/usr/bin/env python3
"""End-to-end hosted scrape test for `openmetrics_module` under `logosd`.

Spins up a real `logosd` daemon hosting three C++20 modules in `hosted_dynamic`
(process placement):
  1. `mock_data`   (`mock_data_module`)   implementing `lcn.metrics_source` (structured `data`)
  2. `mock_text`   (`mock_text_module`)   implementing `lcn.metrics_source` (raw `text`)
  3. `openmetrics` (`openmetrics_module`) configured to bind `127.0.0.1:0` and scrape both

Verifies:
  - `openmetrics.get_info` returns running=true, listen_host="127.0.0.1", ephemeral port > 0, and targets
  - `openmetrics.scrape` via `logosctl call` merges both providers with authoritative `module="..."` labels + `# EOF`
  - Real HTTP `GET http://127.0.0.1:<port>/health` -> 200 `ok\n`
  - Real HTTP `GET http://127.0.0.1:<port>/metrics` -> 200 OpenMetrics 1.0.0 with both providers' metrics
  - Real HTTP `GET http://127.0.0.1:<port>/not-found` -> 404
  - `openmetrics.stop` stops the HTTP server (port refuses connections; second `stop` is idempotent for W3-S)
  - `openmetrics.start` restarts on a new ephemeral port and HTTP `/health` + `/metrics` serve again
  - `openmetrics.stop` returns while a scrape still waits for a slow provider
  - A metric whose value would add a series is dropped
  - `logosctl daemon stop --wait` exits cleanly with code 0
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path


def run(cmd: list[str], *, check: bool = True, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if check and proc.returncode != 0:
        raise RuntimeError(
            f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}"
        )
    return proc


def blake3_hex(b3sum: str, path: Path) -> str:
    out = run([b3sum, "--no-names", str(path)]).stdout.strip()
    if len(out) != 64:
        raise RuntimeError(f"unexpected blake3 digest for {path}: {out!r}")
    return out


def commitment_diag(root_hex: str) -> str:
    return (
        '{'
        '"commitment_model": "logos.commitment-model.2026-10", '
        '"hash_profile": "logos.hash-profile.2026-08.choice-index", '
        '"hash_suite": "logos.hash-suite.blake3-256", '
        f'"schema_root": h\'{root_hex}\''
        '}'
    )


def http_get(url: str, timeout: float = 10.0) -> tuple[int, str, str]:
    req = urllib.request.Request(url, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            ctype = resp.headers.get("Content-Type", "")
            body = resp.read().decode("utf-8")
            return resp.status, ctype, body
    except urllib.error.HTTPError as e:
        ctype = e.headers.get("Content-Type", "") if e.headers else ""
        body = e.read().decode("utf-8", errors="replace")
        return e.code, ctype, body


def verify_metrics_doc(doc: str, source: str) -> None:
    expected_snippets = [
        "# HELP storage_blocks_stored Total blocks stored\n",
        "# TYPE storage_blocks_stored counter\n",
        'storage_blocks_stored_total{module="storage",tier="hot"} 42\n',
        "# HELP storage_peers_connected Connected peers\n",
        "# TYPE storage_peers_connected gauge\n",
        'storage_peers_connected{module="storage"} 7\n',
        "# HELP blockchain_head_slot Current head slot\n",
        "# TYPE blockchain_head_slot gauge\n",
        'blockchain_head_slot{module="blockchain",network="devnet"} 1234\n',
        "# HELP up Service up indicator\n",
        "# TYPE up gauge\n",
        'up{module="blockchain"} 1\n',
    ]
    for snippet in expected_snippets:
        if snippet not in doc:
            raise AssertionError(f"[{source}] missing expected snippet {snippet!r} in:\n{doc}")
    for forbidden in ("spoofed", "stale_bc", "injected_series", "storage_bad"):
        if forbidden in doc:
            raise AssertionError(f"[{source}] leaked {forbidden!r} in:\n{doc}")
    if not doc.endswith("# EOF\n"):
        raise AssertionError(f"[{source}] document does not end with '# EOF\\n':\n{doc}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--logosd", required=True)
    ap.add_argument("--logosctl", required=True)
    ap.add_argument("--module-host", required=True)
    ap.add_argument("--b3sum", required=True)
    ap.add_argument("--openmetrics-lib", required=True)
    ap.add_argument("--openmetrics-root", required=True)
    ap.add_argument("--openmetrics-cfg-decl", required=True)
    ap.add_argument("--mock-data-lib", required=True)
    ap.add_argument("--mock-data-root", required=True)
    ap.add_argument("--mock-text-lib", required=True)
    ap.add_argument("--mock-text-root", required=True)
    ap.add_argument("--metrics-source-root", required=True)
    args = ap.parse_args()

    # Keep session dir short (<= 75 bytes on macOS, <= 79 bytes on Linux).
    work = Path(tempfile.mkdtemp(prefix="om-e2e-", dir="/tmp"))
    session_dir = work / "s"
    cfg_dir = work / "cfg"
    host_dir = work / "host"
    cfg_dir.mkdir()
    host_dir.mkdir()

    # Copy logos-module-host into a user-owned directory so G272 accepts it inside Nix sandbox.
    host_bin = host_dir / "logos-module-host"
    shutil.copy2(args.module_host, host_bin)
    host_bin.chmod(0o755)

    om_hash = blake3_hex(args.b3sum, Path(args.openmetrics_lib))
    data_hash = blake3_hex(args.b3sum, Path(args.mock_data_lib))
    text_hash = blake3_hex(args.b3sum, Path(args.mock_text_lib))
    cfg_decl_hex = Path(args.openmetrics_cfg_decl).read_bytes().hex()

    daemon_cfg = f"""{{
  "format": "logos-core-nim.daemon-config.v1",
  "runtime": {{
    "runtime_instance_id": "assigned-by-init",
    "module_host": "{host_bin}",
    "stop_deadline_ms": 15000,
    "shutdown_grace_ms": 20000
  }},
  "transport": {{
    "write_stall_timeout_ms": 10000
  }},
  "policy": {{
    "kind": "capability-authority",
    "source": "openmetrics-e2e",
    "recovery": true,
    "rules": []
  }},
  "modules": [
    {{
      "instance": "mock_data",
      "module": "mock_data_module",
      "implementation": {{
        "strategy": "hosted_dynamic",
        "placement": "process",
        "artifact": {{
          "id": "mock_data_module",
          "local_path": "{args.mock_data_lib}",
          "hash": h'{data_hash}',
          "hash_suite": "logos.hash-suite.blake3-256"
        }}
      }},
      "primary_contract": {commitment_diag(args.mock_data_root)},
      "implements": [{commitment_diag(args.metrics_source_root)}]
    }},
    {{
      "instance": "mock_text",
      "module": "mock_text_module",
      "implementation": {{
        "strategy": "hosted_dynamic",
        "placement": "process",
        "artifact": {{
          "id": "mock_text_module",
          "local_path": "{args.mock_text_lib}",
          "hash": h'{text_hash}',
          "hash_suite": "logos.hash-suite.blake3-256"
        }}
      }},
      "primary_contract": {commitment_diag(args.mock_text_root)},
      "implements": [{commitment_diag(args.metrics_source_root)}]
    }},
    {{
      "instance": "openmetrics",
      "module": "openmetrics_module",
      "implementation": {{
        "strategy": "hosted_dynamic",
        "placement": "process",
        "artifact": {{
          "id": "openmetrics_module",
          "local_path": "{args.openmetrics_lib}",
          "hash": h'{om_hash}',
          "hash_suite": "logos.hash-suite.blake3-256"
        }}
      }},
      "primary_contract": {commitment_diag(args.openmetrics_root)},
      "state_assignment": "openmetrics",
      "configuration": h'{cfg_decl_hex}'
    }}
  ],
  "ordering": [
    {{"prerequisite": "mock_data", "dependent": "openmetrics"}},
    {{"prerequisite": "mock_text", "dependent": "openmetrics"}}
  ],
  "orchestration": {{
    "start": ["mock_data", "mock_text", "openmetrics"],
    "preparations": [
      {{
        "instance": "openmetrics",
        "method": "stop",
        "deadline_ms": 5000
      }}
    ]
  }}
}}
"""
    (cfg_dir / "daemon-config.diag").write_text(daemon_cfg, encoding="utf-8")

    policy_diag = f"""[
  {{
    "kind": "allow",
    "subject": {{"instances": ["openmetrics"]}},
    "scopes": [
      {{
        "kind": "runtime-control",
        "methods": ["close_route", "establish_route", "renew_route"]
      }},
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.metrics_source_root)},
        "actions": ["discover"]
      }},
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.metrics_source_root)},
        "actions": ["call", "establish-route", "renew-route"],
        "providers": {{"instances": ["mock_data", "mock_text"]}}
      }}
    ]
  }},
  {{
    "kind": "allow",
    "subject": {{"instances": ["lcn_call"]}},
    "scopes": [
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.openmetrics_root)},
        "actions": ["discover"]
      }},
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.openmetrics_root)},
        "actions": ["call", "establish-route", "renew-route"],
        "providers": {{"instances": ["openmetrics"]}}
      }},
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.mock_data_root)},
        "actions": ["discover"]
      }},
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.mock_data_root)},
        "actions": ["call", "establish-route", "renew-route"],
        "providers": {{"instances": ["mock_data"]}}
      }},
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.metrics_source_root)},
        "actions": ["discover"]
      }}
    ]
  }}
]
"""
    (cfg_dir / "policy.diag").write_text(policy_diag, encoding="utf-8")

    openmetrics_cfg_diag = """{
  "listen_host": "127.0.0.1",
  "port": 0,
  "auto_start": true,
  "scrape_timeout_ms": 20000,
  "targets": [
    {"name": "mock_data_module", "label": "storage", "format": "data"},
    {"name": "mock_text_module", "label": "blockchain", "format": "text"}
  ]
}
"""
    (cfg_dir / "openmetrics.diag").write_text(openmetrics_cfg_diag, encoding="utf-8")

    def ctl(*ctl_args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
        return run([args.logosctl, "--session-dir", str(session_dir), *ctl_args], check=check)

    def ctl_call(method: str, module: str = "openmetrics_module") -> dict:
        out = ctl("--json", "call", module, method).stdout
        parsed = json.loads(out)
        if parsed.get("status") != "ok":
            raise RuntimeError(f"call {method} failed: {parsed}")
        return parsed["result"]

    logosd_err = work / "logosd.err"
    proc: subprocess.Popen[str] | None = None
    try:
        print("=== 1. logosctl init ===")
        ctl(
            "init",
            "--config", f"@{cfg_dir / 'daemon-config.diag'}",
            "--policy", f"@{cfg_dir / 'policy.diag'}",
            "--module-config", f"openmetrics=@{cfg_dir / 'openmetrics.diag'}",
        )

        print("=== 2. Start logosd ===")
        err_fh = logosd_err.open("w", encoding="utf-8")
        proc = subprocess.Popen([args.logosd, "--session-dir", str(session_dir)], stderr=err_fh)

        deadline = time.monotonic() + 60.0
        ready = False
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                err_fh.flush()
                raise RuntimeError(f"logosd exited early ({proc.returncode}):\n{logosd_err.read_text()}")
            res = ctl("--text", "module", "ls", check=False)
            if res.returncode == 0:
                lines = res.stdout
                if (
                    "mock_data " in lines
                    and "mock_text " in lines
                    and "openmetrics " in lines
                    and all(
                        any(line.startswith(inst + " ") and " ready" in line for line in lines.splitlines())
                        for inst in ("mock_data", "mock_text", "openmetrics")
                    )
                ):
                    ready = True
                    break
            time.sleep(0.2)
        if not ready:
            err_fh.flush()
            raise RuntimeError(f"modules did not reach ready:\n{logosd_err.read_text()}")

        print("=== 3. Verify openmetrics.get_info ===")
        info = ctl_call("get_info")
        print("get_info:", json.dumps(info))
        assert info["running"] is True, f"expected running=True, got {info}"
        assert info["listen_host"] == "127.0.0.1", f"unexpected listen_host: {info}"
        port = int(info["port"])
        assert 1 <= port <= 65535, f"expected ephemeral port > 0, got {port}"
        assert len(info["targets"]) == 2, f"expected 2 targets, got {info}"
        assert info["targets"][0] == {"name": "mock_data_module", "label": "storage", "format": "data"}
        assert info["targets"][1] == {"name": "mock_text_module", "label": "blockchain", "format": "text"}

        print("=== 4. Verify openmetrics.scrape via Runtime ===")
        scrape_res = ctl_call("scrape")
        verify_metrics_doc(scrape_res["text"], "runtime scrape")
        print("ok   runtime scrape verified")

        print(f"=== 5. Verify HTTP /health, /metrics, and /404 on 127.0.0.1:{port} ===")
        st, ctype, body = http_get(f"http://127.0.0.1:{port}/health")
        assert st == 200 and body == "ok\n", f"/health unexpected: {st} {ctype!r} {body!r}"

        st, ctype, body = http_get(f"http://127.0.0.1:{port}/metrics")
        assert st == 200, f"/metrics unexpected status {st}: {body!r}"
        assert "application/openmetrics-text" in ctype and "version=1.0.0" in ctype, f"unexpected content-type: {ctype!r}"
        verify_metrics_doc(body, "http /metrics")

        st, _, _ = http_get(f"http://127.0.0.1:{port}/does-not-exist")
        assert st == 404, f"expected 404, got {st}"
        print("ok   HTTP /health, /metrics, /404 verified")

        print("=== 6. Verify openmetrics.stop (and idempotency for W3-S) ===")
        stop_res = ctl_call("stop")
        assert stop_res == {"status": "ok"}, f"stop failed: {stop_res}"
        info_stopped = ctl_call("get_info")
        assert info_stopped["running"] is False, f"expected running=False after stop: {info_stopped}"
        try:
            http_get(f"http://127.0.0.1:{port}/health", timeout=2.0)
            raise AssertionError("HTTP server still answered after stop!")
        except (urllib.error.URLError, OSError):
            pass
        # Second stop must stay idempotent ok (W3-S safe).
        stop_res2 = ctl_call("stop")
        assert stop_res2 == {"status": "ok"}, f"idempotent stop failed: {stop_res2}"
        print("ok   stop + idempotency verified")

        print("=== 7. Verify openmetrics.start restart ===")
        start_res = ctl_call("start")
        print("start:", json.dumps(start_res))
        assert start_res["status"] == "ok", f"start failed: {start_res}"
        assert start_res["listen_host"] == "127.0.0.1"
        new_port = int(start_res["port"])
        assert 1 <= new_port <= 65535

        st, _, body = http_get(f"http://127.0.0.1:{new_port}/health")
        assert st == 200 and body == "ok\n", f"restarted /health failed: {st} {body!r}"
        st, _, body = http_get(f"http://127.0.0.1:{new_port}/metrics")
        assert st == 200
        verify_metrics_doc(body, "restarted http /metrics")
        print("ok   restart + HTTP /health & /metrics verified")

        print("=== 8. Verify that stop does not wait for a scrape in progress ===")
        ctl_call("ping", "mock_data_module")  # slow mode on
        scraped: list[object] = []

        def slow_scrape() -> None:
            try:
                scraped.append(http_get(f"http://127.0.0.1:{new_port}/metrics", timeout=30.0)[0])
            except (urllib.error.URLError, OSError) as e:
                scraped.append(e)

        scraper = threading.Thread(target=slow_scrape)
        scraper.start()
        time.sleep(1.5)
        assert not scraped, f"the scrape was not slow: {scraped}"
        begun = time.monotonic()
        assert ctl_call("stop") == {"status": "ok"}
        took = time.monotonic() - begun
        scraper.join(timeout=30)
        assert not scraper.is_alive(), "the scrape outlived the server"
        assert took < 5.0, f"stop waited {took:.1f} s for the scrape in progress"
        ctl_call("ping", "mock_data_module")  # slow mode off
        assert ctl_call("start")["status"] == "ok"
        print(f"ok   stop returned in {took:.1f} s during a scrape")

        print("=== 9. Clean logosd shutdown ===")
        ctl("daemon", "stop", "--wait")
        rc = proc.wait(timeout=30)
        if rc != 0:
            err_fh.flush()
            raise RuntimeError(f"logosd exited with {rc}:\n{logosd_err.read_text()}")
        proc = None
        print("PASSED hosted openmetrics_module end-to-end scrape test")
        return 0
    except Exception:
        if logosd_err.exists():
            print("=== logosd.err ===", file=sys.stderr)
            print(logosd_err.read_text(errors="replace"), file=sys.stderr)
        logs_dir = session_dir / "logs"
        if logs_dir.exists():
            for p in sorted(logs_dir.iterdir()):
                print(f"=== {p.name} ===", file=sys.stderr)
                print(p.read_text(errors="replace"), file=sys.stderr)
        raise
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
