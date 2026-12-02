# openmetrics_module for Logos Core

The Logos Core port of the OpenMetrics exporter. It collects metrics from the modules you list, over
Runtime routes to their `lcn.metrics_source` interface, and serves one document at `GET /metrics`. It is
built with the C++ SDK. Upstream's formatter (`../src/openmetrics_format.cpp`) is used as it is.

## Build and test

```sh
nix build ./logos_module
nix flake check ./logos_module
```

`nix flake check` runs the module checks, the formatter's unit tests and a hosted test under `logosd`.

## Contract

`openmetrics_module.cddl`:

| Method | What it does |
|---|---|
| `start` | Starts the HTTP server and returns its address and port. `failed` when it already runs or cannot bind. |
| `stop` | Stops the HTTP server. A scrape in progress ends early. OK when the server is not running. |
| `get_info` | Whether the server runs, where, and the configured targets. |
| `scrape` | The document `GET /metrics` would return, without HTTP. |

## Configuration

`openmetrics_module_configuration.cddl`:

| Field | Meaning | Default |
|---|---|---|
| `port` | TCP port; `0` picks a free one, which `get_info` reports | required |
| `listen_host` | IPv4 or IPv6 address, not a name | `127.0.0.1` |
| `auto_start` | Start the server when the module starts | `true` |
| `scrape_timeout_ms` | Time limit for each target | `5000` |
| `targets[].name` | Module name of the provider | required |
| `targets[].provider` | One provider instance, when several run the module | none |
| `targets[].label` | Value of the `module` label on its series | `name` |
| `targets[].format` | `data` calls `collect_metrics`, `text` calls `collect_open_metrics_text` | `data` |

The HTTP server has no authentication and no TLS. Keep it on a loopback address, or put your own proxy
in front of it.

## Permissions

The instance needs a Runtime Control grant for `establish_route`, `renew_route` and `close_route`, and
for the `lcn.metrics_source` contract: `discover`, and `call`, `establish-route` and `renew-route` on
the providers it scrapes. `tests/run_hosted_e2e.py` has a complete policy.

## What reaches the document

- Every series carries `module="<label>"`. A `module` label from the provider is dropped.
- A metric is dropped, and the count logged, when its name, a label name or its value is not valid
  OpenMetrics. Without this a provider could add series of its own choice.
- A provider that fails, or times out, is left out of that scrape.
- A document over 2 MiB is not returned: `scrape` fails with MODULE_ERROR and `GET /metrics` with
  status 500.
