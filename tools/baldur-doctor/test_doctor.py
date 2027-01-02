# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host regressions for the report and the verified diagnostic archive."""

from collections import Counter
import gzip
import io
from pathlib import Path
import plistlib
import stat
import subprocess
import tarfile
import tempfile
import unittest


SCRIPT = Path(__file__).with_name("baldur-doctor.sh").resolve()
MARKERS = {
    "IPv4Address": "192.0.2.247",
    "IPv6Address": "2001:db8:ca11::f00d",
    "SSID": "BALDUR_FIXTURE_SSID_G9",
    "IOPlatformSerialNumber": "BALDUR_FIXTURE_SERIAL_G9",
    "Home": "/Users/BALDUR_FIXTURE_PERSON_G9",
    "Token": "BALDUR_FIXTURE_TOKEN_G9",
    "Path": "/fixture/BALDUR_FIXTURE_PATH_G9",
    "Diagnostic": "synthetic free text G9",
    "Registry <identity> & opaque data": "fixture & <opaque> data G9",
}
MARKER = MARKERS["Token"]
SUCCESS = b"Sanitized diagnostic bundle saved."
HELP = b"Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n"
GPU = {
    "BaldurGpuUp": 1,
    "BaldurGpuGxOn": 1,
    "BaldurGpuIfpc": 1,
    "BaldurGpuIfpcPct": 0,
    "BaldurGpuBusyPct": 0,
    "BaldurGpuFreqMhz": 578,
    "BaldurGpuMaxFreqMhz": 1100,
    "BaldurGpuCb0Fsr": 16,
    "BaldurGpuIfpcOn": 0,
}
POWER = {
    "TelemetryValid": True,
    "LastRefreshUptimeMS": 40_000,
    "LastValidSampleUptimeMS": 40_000,
    "ExternalOnline": 1,
    "ChargeLimitPercent": 80,
    "InputSuspended": False,
    "BatteryTemperature": -9876,
    "PackTemperatureCentiC": -736,
    "VBUSVoltageMV": 7654,
    "NetChargeCurrentUA": -234567,
}
APPLE = {
    "TelemetryValid": True,
    "UpdateTime": 1_700_000_000,
    "AppleRawExternalConnected": True,
    "ExternalConnected": False,
    "CurrentCapacity": 37,
    "CycleCount": 10,
    "Temperature": -1234,
    "Amperage": -987,
    "AdapterDetails": {"Watts": 456},
    "BatteryData": {"Temperature": -1234, "VirtualTemperature": -1234},
    "PowerTelemetryData": {
        "BatteryPower": -6123,
        "SystemPowerIn": 8_217,
        "SystemLoad": 14_340,
        "SystemVoltageIn": 5_013,
        "SystemCurrentIn": 1_639,
    },
    "AppleRawCurrentCapacity": 37_654,
    "AppleRawMaxCapacity": 32_198,
}
FIXTURES = {
    "AGXAccelerator": GPU,
    "BaldurPower": POWER,
    "AppleSmartBattery": APPLE,
    "BaldurPanel": {
        "BaldurPanelAsleep": True,
        "BaldurPanelSleeps": 13,
        "BaldurPanelState": MARKER,
    },
    "Sm8750Thermal": {"thermal-throttle-state": "nominal", "skin-mC": 14321},
    "Sm8750Dp": {"BaldurDpState": "streaming-dpu", "BaldurDpActiveBpc": 10},
}
REPORT = b"""gpu.up=1
gpu.gx_driver=on
gpu.ifpc=enabled
gpu.ifpc_residency_pct=0
gpu.busy_pct=0
gpu.cached_request_mhz=578
gpu.active_mhz=578
gpu.cb0_fsr=16
gpu.recoveries=unknown
power.telemetry_valid=true
power.timestamp_screen=passed
power.external_online_observed=1
power.charge_limit_pct=80
power.input_suspended=false
apple.telemetry_valid=true
apple.raw_external_connected_observed=true
apple.external_connected_policy=false
apple.capacity_pct_observed=37
apple.cycles_observed=10
apple.freshness=unknown
combined.health=unknown
combined.supply=unknown
combined.battery=unknown
panel.asleep=true
panel.sleeps=13
wifi.ps_requested=1
thermal.throttle_state=nominal
dp.state=streaming-dpu
dp.active_bpc=10
"""
REPORT_KEYS = tuple(line.split("=", 1)[0] for line in REPORT.decode().splitlines())
GPU_DERIVED = (
    "gpu.ifpc", "gpu.ifpc_residency_pct", "gpu.busy_pct", "gpu.cached_request_mhz",
    "gpu.active_mhz", "gpu.cb0_fsr", "gpu.recoveries",
)
POWER_OBSERVATIONS = ("power.external_online_observed", "power.charge_limit_pct", "power.input_suspended")
APPLE_OBSERVATIONS = ("apple.raw_external_connected_observed", "apple.external_connected_policy",
                      "apple.capacity_pct_observed", "apple.cycles_observed")
UNVERIFIED_CLAIMS = dict.fromkeys(("apple.freshness", "combined.health", "combined.supply", "combined.battery"), "unknown")


def report_with_unknown(*keys):
    return "".join(
        (key + "=unknown" if key in keys else line) + "\n"
        for key, line in zip(REPORT_KEYS, REPORT.decode().splitlines(), strict=True)
    ).encode()


HARNESS = r"""
source "$1"
fixture_dir=$2
failure=$3
shift 3
read_service() {
    local name=$1
    printf '%s\n' 'BALDUR_FIXTURE_TOKEN_G9' >&2
    printf '%s\n' "$name" >> "$fixture_dir/reads"
    if [ -f "$fixture_dir/$name.next.plist" ] &&
       [ "$(/usr/bin/grep -Fxc "$name" "$fixture_dir/reads")" -gt 1 ]; then
        /bin/cat "$fixture_dir/$name.next.plist"
    else
        /bin/cat "$fixture_dir/$name.plist"
    fi
    [ ! -e "$fixture_dir/$name.denied" ]
}
read_wifi_ps() {
    printf '%s\n' 'BALDUR_FIXTURE_TOKEN_G9' >&2
    printf '%s\n' wifi >> "$fixture_dir/reads"
    /bin/cat "$fixture_dir/wifi"
    [ "$failure" != wifi ]
}
uptime_ms() {
    printf '%s\n' 'BALDUR_FIXTURE_TOKEN_G9' >&2
    printf '%s\n' clock >> "$fixture_dir/reads"
    /bin/cat "$fixture_dir/clock"
    [ "$failure" != clock ]
}
default_bundle_path() { printf '%s/default.tar.gz\n' "$fixture_dir"; }
case $failure in
    archive)
        create_archive() {
            printf '%s\n' 'BALDUR_FIXTURE_TOKEN_G9' >&2
            printf '%s\n' archive >> "$fixture_dir/actions"
            printf '%s' 'BALDUR_FIXTURE_TOKEN_G9' > "$2"
            return 1
        }
        ;;
    mutated-report)
        create_archive() {
            printf '%s\n' mutated-report >> "$fixture_dir/actions"
            /usr/bin/sed 's/^gpu.busy_pct=0$/gpu.busy_pct=1/' "$1" > "$1.changed"
            /bin/mv "$1.changed" "$1"
            canonical_archive < "$1" > "$2"
        }
        ;;
    tampered)
        create_archive() {
            printf '%s\n' tampered >> "$fixture_dir/actions"
            /bin/cat "$fixture_dir/tampered.tar.gz" > "$2"
        }
        ;;
    publish)
        publish_archive() {
            printf '%s\n' 'BALDUR_FIXTURE_TOKEN_G9' >&2
            printf '%s\n' publish >> "$fixture_dir/actions"
            return 1
        }
        ;;
esac
main "$@"
"""


class DoctorTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="baldur-test-")))
        self.artifacts = self.root / "artifacts"
        self.artifacts.mkdir()
        self.write_inputs()

    def write_inputs(self):
        for service, properties in FIXTURES.items():
            self.write_plist(service, properties)
        (self.root / "wifi").write_text("1\n")
        (self.root / "clock").write_text("45000\n")

    def write_plist(self, name, properties):
        (self.root / f"{name}.plist").write_bytes(plistlib.dumps([{**MARKERS, **properties}]))

    def assert_clean(self, *outputs):
        for output in outputs:
            for marker in MARKERS.values():
                self.assertNotIn(marker.encode(), output)

    def run_doctor(self, *args, failure="", reads=True, success=True):
        count_path = self.root / "reads"
        action_path = self.root / "actions"
        count_path.unlink(missing_ok=True)
        action_path.unlink(missing_ok=True)
        proc = subprocess.run(
            ["/bin/bash", "-c", HARNESS, "doctor-test", SCRIPT, self.root, failure, *args],
            cwd=self.root,
            capture_output=True,
            timeout=20,
        )
        self.assert_clean(proc.stdout, proc.stderr)
        counts = Counter(count_path.read_text().splitlines()) if count_path.exists() else Counter()
        self.assertTrue(set(counts) <= {*FIXTURES, "wifi", "clock"}, counts)
        self.assertTrue(all(count == 1 for count in counts.values()), counts)
        if reads:
            self.assertTrue(set(counts) >= {*FIXTURES, "wifi"}, counts)
        if failure in ("archive", "publish", "mutated-report", "tampered"):
            self.assertTrue(action_path.exists(), f"{failure} hook did not run")
            self.assertEqual(action_path.read_text().splitlines(), [failure])
        if success:
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(proc.stderr, b"")
        else:
            self.assertNotEqual(proc.returncode, 0)
            self.assertNotIn(SUCCESS, proc.stdout + proc.stderr)
        return proc

    def report(self, **run_options):
        raw = self.run_doctor(**run_options).stdout
        pairs = [line.split("=", 1) for line in raw.decode("ascii").splitlines()]
        self.assertEqual(tuple(pair[0] for pair in pairs), REPORT_KEYS)
        return dict(pairs)

    def assert_fields(self, report, expected):
        self.assertEqual({key: report[key] for key in expected}, expected)

    def test_cli_help_and_invalid_args_do_not_echo_paths(self):
        for option in ("-h", "--help"):
            with self.subTest(option=option):
                proc = subprocess.run(["/bin/bash", SCRIPT, option], capture_output=True, timeout=10)
                self.assertEqual((proc.returncode, proc.stdout, proc.stderr), (0, HELP, b""))
        for args in ((MARKER,), ("--bundle", MARKER, "extra"), ("--bundle", "--bundle")):
            with self.subTest(args=args):
                proc = self.run_doctor(*args, success=False, reads=False)
                self.assertEqual(proc.returncode, 2)
                self.assertFalse((self.root / "reads").exists())

    def test_full_report_uses_only_typed_fields(self):
        report = self.run_doctor().stdout
        self.assertEqual(report, REPORT)
        for measurement in (
            POWER["BatteryTemperature"], POWER["PackTemperatureCentiC"], POWER["VBUSVoltageMV"],
            POWER["NetChargeCurrentUA"], APPLE["Temperature"], APPLE["AdapterDetails"]["Watts"],
            *APPLE["BatteryData"].values(), *APPLE["PowerTelemetryData"].values(),
        ):
            self.assertNotIn(f"={measurement}\n".encode(), report)

    def test_gpu_driver_off_missing_and_invalid_preserve_enabled_ifpc_and_zero(self):
        cases = [(None, "unknown"), (0, "off"), (1, "on"), (2, "unknown"),
                 ("1", "unknown"), (True, "unknown"), (1.0, "unknown"), (MARKER, "unknown")]
        for value, state in cases:
            with self.subTest(value=value, property_type=type(value).__name__):
                gpu = dict(GPU)
                if value is None:
                    del gpu["BaldurGpuGxOn"]
                else:
                    gpu["BaldurGpuGxOn"] = value
                self.write_plist("AGXAccelerator", gpu)
                self.assert_fields(self.report(), {
                    "gpu.gx_driver": state,
                    "gpu.ifpc": "enabled",
                    "gpu.ifpc_residency_pct": "0",
                    "gpu.busy_pct": "0",
                    "gpu.cached_request_mhz": "578",
                    "gpu.active_mhz": "578" if state == "on" else "unknown",
                    "gpu.cb0_fsr": "16",
                    "gpu.recoveries": "unknown",
                })

    def test_gpu_explicit_disable_recoveries_and_down_gate(self):
        gpu = {**GPU, "BaldurGpuIfpc": 0, "BaldurGpuRecoveries": 5}
        self.write_plist("AGXAccelerator", gpu)
        self.assert_fields(self.report(), {
            "gpu.ifpc": "disabled", "gpu.recoveries": "5",
        })
        unavailable = report_with_unknown("gpu.up", "gpu.gx_driver", *GPU_DERIVED)
        for up, expected in ((0, "0"), ("1", "unknown"), (True, "unknown"), (1.0, "unknown"),
                             (None, "unknown")):
            with self.subTest(up=up, property_type=type(up).__name__):
                properties = dict(gpu)
                if up is None:
                    del properties["BaldurGpuUp"]
                else:
                    properties["BaldurGpuUp"] = up
                self.write_plist("AGXAccelerator", properties)
                report = unavailable.replace(b"gpu.up=unknown\n", f"gpu.up={expected}\n".encode())
                self.assert_report_and_bundle(report)

    def test_gpu_cb0_fsr_only_exports_nonzero_driver_bits(self):
        for value, expected in (
            (None, "unknown"), (0, "unknown"), (17, "unknown"), (0xffffffff, "unknown"),
            (-1, "unknown"), ("16", "unknown"), (16.0, "unknown"), (True, "unknown"),
            (0x10, "16"), (0x40000000, "1073741824"), (0x80000102, "2147483906"),
            (0xc00001fe, "3221225982"),
        ):
            with self.subTest(value=value, property_type=type(value).__name__):
                gpu = dict(GPU)
                if value is None:
                    del gpu["BaldurGpuCb0Fsr"]
                else:
                    gpu["BaldurGpuCb0Fsr"] = value
                self.write_plist("AGXAccelerator", gpu)
                report = REPORT.replace(b"gpu.cb0_fsr=16\n", f"gpu.cb0_fsr={expected}\n".encode())
                self.assert_report_and_bundle(report)

    def test_thermal_throttle_state_exports_typed_enum(self):
        for value, expected in (("nominal", "nominal"), ("skin-gear", "skin-gear"), (1, "unknown")):
            with self.subTest(value=value):
                self.write_plist("Sm8750Thermal", {"thermal-throttle-state": value})
                self.assert_report_and_bundle(REPORT.replace(
                    b"thermal.throttle_state=nominal\n", f"thermal.throttle_state={expected}\n".encode(),
                ))

    def test_out_of_range_and_wrong_type_values_are_unknown(self):
        self.write_plist("AGXAccelerator", {
            **GPU, "BaldurGpuFreqMhz": 1101, "BaldurGpuIfpcPct": -1, "BaldurGpuBusyPct": 101,
            "BaldurGpuCb0Fsr": 2**32, "BaldurGpuRecoveries": -1, "BaldurGpuIfpc": "0",
        })
        self.write_plist("BaldurPower", {**POWER, "ChargeLimitPercent": 54, "ExternalOnline": True})
        self.write_plist("AppleSmartBattery", {**APPLE, "CycleCount": 2**31, "CurrentCapacity": 101,
                                               "AppleRawExternalConnected": 1})
        self.write_plist("BaldurPanel", {"BaldurPanelAsleep": 1, "BaldurPanelSleeps": 2**32})
        self.write_plist("Sm8750Thermal", {"thermal-throttle-state": MARKER})
        self.write_plist("Sm8750Dp", {"BaldurDpState": MARKER, "BaldurDpActiveBpc": 12})
        (self.root / "wifi").write_text(MARKERS["IPv6Address"] + "\n")
        self.assert_fields(self.report(), dict.fromkeys((
            *GPU_DERIVED, "power.external_online_observed", "power.charge_limit_pct",
            "apple.raw_external_connected_observed", "apple.capacity_pct_observed",
            "apple.cycles_observed", "panel.asleep", "panel.sleeps", "wifi.ps_requested",
            "thermal.throttle_state", "dp.state", "dp.active_bpc",
        ), "unknown"))

    def test_power_bookends_cannot_make_apple_data_fresh(self):
        self.write_plist("BaldurPower.next", POWER)
        newer_apple = {**APPLE, "CurrentCapacity": 38, "AppleRawExternalConnected": False,
                       "Temperature": 2**32 + APPLE["Temperature"]}
        self.write_plist("AppleSmartBattery.next", newer_apple)
        for properties in (APPLE, newer_apple):
            self.write_plist("AppleSmartBattery", properties)
            report = self.report()
            self.assertNotIn(str(properties["Temperature"]), report.values())
            self.assert_fields(report, {
                "power.timestamp_screen": "passed",
                "power.external_online_observed": "1",
                "apple.capacity_pct_observed": str(properties["CurrentCapacity"]),
                "apple.raw_external_connected_observed": str(properties["AppleRawExternalConnected"]).lower(),
                "apple.external_connected_policy": "false",
                **UNVERIFIED_CLAIMS,
            })

        # If input current is indeterminate, a zero input estimate and clamped
        # load cannot establish that the device has no external supply.
        indeterminate_apple = {**APPLE, "PowerTelemetryData": {
            "SystemVoltageIn": 5000, "SystemCurrentIn": 0, "SystemPowerIn": 0,
            "BatteryPower": 2300, "SystemLoad": 0,
        }}
        del indeterminate_apple["AppleRawExternalConnected"]
        self.write_plist("AppleSmartBattery", indeterminate_apple)
        indeterminate_power = dict(POWER)
        del indeterminate_power["ExternalOnline"]
        self.write_plist("BaldurPower", indeterminate_power)
        self.assert_fields(self.report(), {
            "power.external_online_observed": "unknown",
            "apple.raw_external_connected_observed": "unknown",
            "apple.external_connected_policy": "false",
            **UNVERIFIED_CLAIMS,
        })

    def test_power_timestamp_boundaries_failure_and_missing(self):
        for properties, expected in (
            ({**POWER, "LastRefreshUptimeMS": 45_000, "LastValidSampleUptimeMS": 45_000}, "passed"),
            ({**POWER, "LastRefreshUptimeMS": 35_000, "LastValidSampleUptimeMS": 35_000}, "passed"),
            ({**POWER, "LastRefreshUptimeMS": 34_999, "LastValidSampleUptimeMS": 34_999}, "failed"),
            ({**POWER, "LastRefreshUptimeMS": 45_001, "LastValidSampleUptimeMS": 45_001}, "failed"),
            ({**POWER, "LastRefreshUptimeMS": 44_999}, "failed"),
            ({**POWER, "LastRefreshUptimeMS": 44_999, "TelemetryValid": False}, "failed"),
            ({**POWER, "TelemetryValid": "true"}, "unknown"),
            ({"TelemetryValid": True, "LastValidSampleUptimeMS": 40_000}, "unknown"),
        ):
            with self.subTest(properties=properties):
                self.write_plist("BaldurPower", properties)
                report = self.report()
                self.assertEqual(report["power.timestamp_screen"], expected)
                self.assert_fields(report, UNVERIFIED_CLAIMS)
                if expected != "passed":
                    self.assert_fields(report, dict.fromkeys(POWER_OBSERVATIONS, "unknown"))

    def test_sleep_wifi_policy_and_failed_reads(self):
        self.write_plist("BaldurPanel", {"BaldurPanelAsleep": False, "BaldurPanelSleeps": 0})
        (self.root / "wifi").write_text("0\n")
        self.assert_fields(self.report(), {"panel.asleep": "false", "panel.sleeps": "0", "wifi.ps_requested": "0"})
        self.write_plist("AppleSmartBattery", {**APPLE, "TelemetryValid": False})
        (self.root / "AGXAccelerator.denied").touch()
        self.assert_fields(self.report(failure="clock"), {
            **dict.fromkeys(REPORT_KEYS[:9], "unknown"),
            **dict.fromkeys(("power.timestamp_screen", *POWER_OBSERVATIONS), "unknown"),
            "apple.telemetry_valid": "false",
            **dict.fromkeys(APPLE_OBSERVATIONS, "unknown"),
            **UNVERIFIED_CLAIMS,
        })
        self.assertEqual(self.report(failure="wifi")["wifi.ps_requested"], "unknown")

    def test_plist_denies_unstructured_multiple_and_child_nodes(self):
        for payload in (MARKER.encode(), plistlib.dumps(GPU), plistlib.dumps([GPU, GPU])):
            with self.subTest(payload_type=payload[:12]):
                (self.root / "AGXAccelerator.plist").write_bytes(payload)
                self.assert_fields(self.report(), dict.fromkeys(REPORT_KEYS[:9], "unknown"))
        self.write_plist("AGXAccelerator", {"IORegistryEntryChildren": [GPU]})
        self.assert_fields(self.report(), dict.fromkeys(REPORT_KEYS[:9], "unknown"))

    def test_plist_rejects_ambiguous_or_trailing_input(self):
        path = self.root / "AGXAccelerator.plist"
        original = path.read_bytes()
        conflicting = plistlib.dumps([{**MARKERS, **GPU, "BaldurGpuUp": 0}])
        end_of_dictionary = b"\t</dict>"
        cases = {"concatenated": original + conflicting, "trailing data": original + MARKER.encode()}
        for label, key in (("duplicate key", b"BaldurGpuUp"), ("entity alias", b"BaldurGpuU&#x70;")):
            duplicate = b"\t\t<key>" + key + b"</key>\n\t\t<integer>0</integer>\n"
            cases[label] = original.replace(end_of_dictionary, duplicate + end_of_dictionary, 1)
        expected = report_with_unknown(*REPORT_KEYS[:9])
        for label, payload in cases.items():
            with self.subTest(input=label):
                path.write_bytes(payload)
                self.assert_report_and_bundle(expected)

    def test_plist_accepts_repeated_keys_in_separate_nested_dictionaries(self):
        self.write_plist("AGXAccelerator", {
            **GPU,
            "FirstChild": {"BaldurGpuUp": 0},
            "SecondChild": {"BaldurGpuUp": 0},
        })
        self.assert_report_and_bundle(REPORT)

    def test_clock_requires_one_complete_decimal_record(self):
        rejected = report_with_unknown("power.timestamp_screen", *POWER_OBSERVATIONS)
        cases = (
            ("with LF", b"45000\n", "", REPORT),
            ("without LF", b"45000", "", REPORT),
            ("NUL in digits", b"45\x00000\n", "", rejected),
            ("trailing blank line", b"45000\n\n", "", rejected),
            ("additional record", b"45000\n45001\n", "", rejected),
            ("producer failure", b"45000\n", "clock", rejected),
        )
        for label, payload, failure, expected in cases:
            with self.subTest(input=label):
                (self.root / "clock").write_bytes(payload)
                self.assert_report_and_bundle(expected, failure=failure)

    def assert_report_and_bundle(self, expected, *, failure=""):
        report = self.run_doctor(failure=failure).stdout
        self.assertEqual(report, expected)
        path = self.artifacts / "report.tar.gz"
        result = self.run_doctor("--bundle", path, failure=failure)
        self.assert_bundle(path, result.stdout, report)

    def assert_bundle(self, path, stdout, report):
        self.assertEqual(stdout, report + SUCCESS + b"\n")
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        archive = path.read_bytes()
        self.assertEqual(archive[:8], b"\x1f\x8b\x08\x00\x00\x00\x00\x00")
        raw_tar = gzip.decompress(archive)
        self.assert_clean(archive, raw_tar)
        self.assertEqual(raw_tar[257:265], b"ustar\x0000")
        with tarfile.open(fileobj=io.BytesIO(raw_tar), mode="r:") as parsed:
            member, = parsed.getmembers()
            self.assertEqual((member.name, member.type, member.mode), ("report.txt", tarfile.REGTYPE, 0o600))
            self.assertEqual((member.uid, member.gid, member.mtime), (0, 0, 0))
            self.assertEqual((member.uname, member.gname, member.linkname, member.pax_headers), ("", "", "", {}))
            with parsed.extractfile(member) as payload:
                self.assertEqual(payload.read(), report)

    def test_default_and_explicit_bundles_match_report(self):
        report = self.run_doctor().stdout
        explicit_path = self.artifacts / f"{MARKER} fixture.tar.gz"
        explicit_path.write_bytes(b"previous diagnostic fixture")
        default_path = self.root / "default.tar.gz"
        for args, path in ((["--bundle"], default_path),
                           (["--bundle", explicit_path], explicit_path)):
            with self.subTest(mode=len(args)):
                self.assert_bundle(path, self.run_doctor(*args).stdout, report)
        self.assertEqual(default_path.read_bytes(), explicit_path.read_bytes())

    def test_failed_readers_cannot_publish_partial_data(self):
        # Each reader produces a valid-looking value before returning an error.
        for service in FIXTURES:
            (self.root / f"{service}.denied").touch()
        destination = self.artifacts / "failed-reads.tar.gz"
        result = self.run_doctor("--bundle", destination, failure="wifi")
        expected = "".join(f"{key}=unknown\n" for key in REPORT_KEYS).encode()
        self.assert_bundle(destination, result.stdout, expected)

    def test_scalar_readers_reject_markers_after_valid_prefix(self):
        markers = "\n".join(MARKERS.values())
        (self.root / "clock").write_text("45000\n" + markers)
        (self.root / "wifi").write_text("1\n" + markers)
        destination = self.artifacts / "untrusted-scalars.tar.gz"
        result = self.run_doctor("--bundle", destination)
        expected = report_with_unknown("wifi.ps_requested", "power.timestamp_screen", *POWER_OBSERVATIONS)
        self.assert_bundle(destination, result.stdout, expected)

    def test_partial_write_and_publish_failure_preserve_previous_bundle(self):
        dest = self.artifacts / f"{MARKER}.tar.gz"
        for failure in ("archive", "publish"):
            for existing in (True, False):
                with self.subTest(failure=failure, existing=existing):
                    if existing:
                        dest.write_bytes(b"previous diagnostic fixture")
                    else:
                        dest.unlink(missing_ok=True)
                    self.run_doctor("--bundle", dest, failure=failure, success=False)
                    self.assertEqual(list(self.artifacts.iterdir()), [dest] if existing else [])
                    if existing:
                        self.assertEqual(dest.read_bytes(), b"previous diagnostic fixture")

    def make_tampered_archive(self, canonical, variant):
        raw_tar = gzip.decompress(canonical)
        if variant == "truncated":
            encoded = canonical[:-1]
        elif variant == "gzip-name":
            encoded = canonical[:3] + b"\x08" + canonical[4:10] + MARKER.encode() + b"\0" + canonical[10:]
        else:
            with tarfile.open(fileobj=io.BytesIO(raw_tar), mode="r:") as original:
                member, = original.getmembers()
            if variant == "content":
                raw_tar = raw_tar.replace(b"gpu.busy_pct=0", b"gpu.busy_pct=1", 1)
            elif variant == "unexpected-member":
                raw_tar = raw_tar[:-1024] + tarfile.TarInfo(MARKER).tobuf() + raw_tar[-1024:]
            elif variant in ("symlink", "hardlink"):
                member.type = tarfile.LNKTYPE if variant == "hardlink" else tarfile.SYMTYPE
                member.linkname = MARKER
                member.size = 0
                raw_tar = member.tobuf(tarfile.USTAR_FORMAT) + raw_tar[-1024:]
            elif variant == "pax":
                member.pax_headers = {"SCHILY.xattr.user.fixture": MARKER}
                raw_tar = member.tobuf(tarfile.PAX_FORMAT) + raw_tar[512:]
            elif variant == "owner":
                member.uname = MARKER
                raw_tar = member.tobuf(tarfile.USTAR_FORMAT) + raw_tar[512:]
            encoded = subprocess.run(
                ["/usr/bin/gzip", "-n", "-c"], input=raw_tar, capture_output=True, check=True, timeout=10
            ).stdout
        (self.root / "tampered.tar.gz").write_bytes(encoded)

    def test_tampered_archive_is_never_published(self):
        dest = self.artifacts / "original.tar.gz"
        self.run_doctor("--bundle", dest)
        canonical = dest.read_bytes()
        dest.unlink()
        dest = self.artifacts / "existing.tar.gz"
        dest.write_bytes(b"previous diagnostic fixture")
        for variant in ("unexpected-member", "hardlink", "symlink", "owner", "pax", "gzip-name", "content", "truncated"):
            with self.subTest(variant=variant):
                self.make_tampered_archive(canonical, variant)
                self.run_doctor("--bundle", dest, failure="tampered", success=False)
                self.assertEqual(list(self.artifacts.iterdir()), [dest])
                self.assertEqual(dest.read_bytes(), b"previous diagnostic fixture")

    def test_archiver_cannot_replace_the_staged_report(self):
        dest = self.artifacts / "existing.tar.gz"
        dest.write_bytes(b"previous diagnostic fixture")
        self.run_doctor("--bundle", dest, failure="mutated-report", success=False)
        self.assertEqual(list(self.artifacts.iterdir()), [dest])
        self.assertEqual(dest.read_bytes(), b"previous diagnostic fixture")

    def test_destination_links_do_not_change_target(self):
        target = self.root / "protected-fixture"
        target.write_bytes(b"original fixture")
        dest = self.artifacts / f"{MARKER}.tar.gz"
        for link in (dest.symlink_to, dest.hardlink_to):
            with self.subTest(kind=link.__name__):
                link(target)
                self.run_doctor("--bundle", dest, reads=False, success=False)
                self.assertTrue(dest.samefile(target))
                self.assertEqual(target.read_bytes(), b"original fixture")
                self.assertEqual(list(self.artifacts.iterdir()), [dest])
                dest.unlink()
