# Baldur Doctor

Run from the repository root on macOS. No installation or elevated privileges are required.

```sh
bash tools/baldur-doctor/baldur-doctor.sh
bash tools/baldur-doctor/baldur-doctor.sh --bundle ./baldur-report.tar.gz
```

Omit the path after `--bundle` to save a timestamped archive in `/tmp`.
The only archive member is `report.txt`. It contains the same observations
printed by that invocation. Check the report before attaching the archive to an issue.
The tool replaces an existing regular file only after verifying the new archive.

## Reading the report

Each service is sampled at most once. `unknown` means the reading is unavailable,
has the wrong type or range, or lacks the evidence needed to interpret it.
Doctor checks each XML property list with the system Perl `XML::Parser` module
before reading its typed values with Foundation. Multiple documents, duplicate
keys in one dictionary, or a failed read make that service's fields unknown.
Other services can still report their observations.

* **GPU** — `gpu.ifpc` is the enable setting. Residency and busy percentages can
  both be zero while IFPC is enabled. `gpu.gx_driver=off` can also mean the
  driver could not read the GMU. The cached frequency request is shown as
  active only when the driver reports both the GPU and GX on.
  `gpu.cb0_fsr` reports nonzero SMMU fault bits within the driver's
  `0xc00001fe` mask when the GPU is up. A reported zero is `unknown`
  because the driver also publishes zero when it cannot read the SMMU.
* **Power** — `power.timestamp_screen=passed` means BaldurPower marked the sample
  valid and its two uptime timestamps agree and are at most ten seconds old.
  A failed clock read, embedded NUL, or extra clock record prevents a pass.
  This check screens out known stale data. AppleSmartBattery has no shared sample ID
  with BaldurPower, so Apple freshness and combined claims stay unknown.
  The two external power observations may differ from Apple's connection policy,
  for example when an attached supply cannot carry the load.
* **Wi-Fi** — `wifi.ps_requested` records the requested power-saving mode.
  The actual radio state may differ.

## Host regressions

On macOS, run the tests with synthetic registry data and a temporary output directory.

```sh
uv run --offline --no-project --managed-python --python 3.12 python -B -m unittest discover -s tools/baldur-doctor -v
```
