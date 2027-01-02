#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Portable inventory tests. Set BALDUR_PROBE_OUT on Darwin to also build and test the VT probe."""
import os
from pathlib import Path
import plistlib
import re
import runpy
import sys
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]
BUILD = runpy.run_path(str(SOURCE / 'build.py'))


class BaldurVideoServiceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as work:
            cls.inventory = BUILD['host_inventory'](Path(work))
        cls.generated = BUILD['info_plist'](cls.inventory)
        cls.entries = cls.generated['CMClassImplementations']

    def test_one_entry_per_host_decoder(self):
        self.assertEqual(len(self.inventory), 4)
        ids = [e['CMClassImplementationID'] for e in self.entries]
        self.assertEqual(ids, ['org.baldur.video.service.' + c for c in ('avc', 'hevc', 'vp9', 'av1')])
        codecs = [e['CMMatchingInfo']['VTCodecType'] for e in self.entries]
        self.assertEqual(codecs, [['avc1'], ['hvc1'], ['vp09'], ['av01']])
        for entry, host in zip(self.entries, self.inventory):
            self.assertEqual(entry['CMMatchingInfo']['VTCodecType'], host['Entry']['VTCodecType'])
            self.assertEqual(entry['CMMatchingInfo']['VTDecoderCapabilities'], host['Entry']['VTDecoderCapabilities'])

    def test_rating_below_kernel_paravirt(self):
        for entry, host in zip(self.entries, self.inventory):
            self.assertEqual(entry['CMMatchingInfo']['VTRating'], 300)
            self.assertLess(entry['CMMatchingInfo']['VTRating'], host['Entry']['VTRating'])

    def test_sandbox_service_selectable(self):
        # VTDecoderXPCService skips entries with VTAllowSandboxedDecode=false or incompatible CMDependencies.
        for entry in self.entries:
            self.assertEqual(entry['CMClassID'], 'com.apple.videotoolbox.videodecoder')
            self.assertEqual(entry['CMExecutableArchitectures'], ['arm64e'])
            self.assertNotIn('VTAllowSandboxedDecode', entry['CMMatchingInfo'])
            self.assertNotIn('CMDependencies', entry)
            self.assertIs(entry['CMMatchingInfo']['VTIsHardwareAccelerated'], True)

    def test_factory_symbol_and_ids_match_driver(self):
        src = (SOURCE / 'BaldurVideoService.c').read_text(encoding='utf-8')
        self.assertIn('__attribute__((visibility("default")))', src)
        for entry in self.entries:
            self.assertRegex(src, r'\bOSStatus\s+' + re.escape(entry['CMFactoryFunction']) + r'\s*\(')
        named = BUILD['service_codec_map']()
        known = {item['Entry']['VTCodecType'][0]: item['Entry']['CMClassImplementationID'] for item in self.inventory}
        self.assertEqual(named, known)

    def test_checked_in_info_plist_matches_generated(self):
        checked_in = plistlib.loads((SOURCE / 'Info.plist').read_bytes())
        self.assertEqual(checked_in, self.generated)


# The Linux CI caller and ordinary local runs only need the five inventory cases.
if sys.platform == 'darwin' and os.environ.get('BALDUR_PROBE_OUT'):
    import json
    import subprocess

    class BaldurVTProbeTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls):
            out = Path(os.environ['BALDUR_PROBE_OUT']).resolve()
            out.mkdir(parents=True, exist_ok=True)
            tests = SOURCE / 'tests'
            cls.helper = out / 'baldur-vt-self-test'
            common = [
                'xcrun', 'clang++', '-std=c++17', '-fobjc-arc', '-mmacosx-version-min=14.0',
                '-Wall', '-Wextra', '-Wshadow', '-Werror',
                tests / 'BaldurVTSession.mm', tests / 'BaldurVTMedia.mm',
                '-framework', 'Foundation', '-framework', 'VideoToolbox', '-framework', 'CoreMedia',
                '-framework', 'CoreVideo', '-framework', 'AVFoundation', '-framework', 'IOKit',
            ]
            subprocess.run(common + [
                '-O1', '-DBALDUR_VT_SELF_TEST', '-fsanitize=address,undefined',
                '-fno-sanitize-recover=all', tests / 'BaldurVTSelfTest.mm', tests / 'BaldurVTProbe.mm',
                '-o', cls.helper,
            ], check=True)
            subprocess.run(common + [
                '-O2', '-arch', 'arm64', tests / 'BaldurVTProbe.mm', '-o', out / 'baldur-vt-probe',
            ], check=True)

        def test_report_independent_results(self):
            for case, status, error, ac2, ac3 in (
                ('report_pass', 0, 'none', (True, 'none'), (True, 'none')),
                ('report_ac2_failed', 1, 'output', (False, 'output'), (False, 'not_run')),
                ('report_ac3_failed', 1, 'hardware', (True, 'none'), (False, 'hardware')),
                ('report_recovery_failed', 1, 'arena_not_reacquired', (True, 'none'), (False, 'arena_not_reacquired')),
            ):
                with self.subTest(case=case):
                    run = subprocess.run([self.helper, case], text=True, capture_output=True, timeout=10)
                    self.assertEqual(run.returncode, status, run.stderr)
                    report = json.loads(run.stdout)
                    self.assertEqual(report['error'], error)
                    for name, (passed, label) in (('AC2', ac2), ('AC3', ac3)):
                        actual = report['observations'][name]
                        self.assertIs(actual['pass'], passed)
                        self.assertEqual(actual['error'], label)

    def native_case(case):
        def check(self):
            run = subprocess.run([self.helper, case], text=True, capture_output=True, timeout=10)
            if case.startswith('timeout_'):
                phase = case.removeprefix('timeout_')
                self.assertEqual(run.returncode, 124, run.stderr)
                expected = {'error': 'timeout', 'phase': 'submit' if phase in ('cycle', 'ac3') else phase}
                if phase == 'ac3':
                    expected['observations'] = {
                        'AC2': {'pass': True, 'error': 'none'},
                        'AC3': {'pass': False, 'error': 'timeout'},
                    }
                self.assertEqual(json.loads(run.stdout), expected)
            else:
                self.assertEqual(run.returncode, 0, run.stderr)
        return check

    for case in (
        'healthy', 'hardware', 'owner', 'competing', 'secondary_owner', 'format', 'output', 'stats',
        'recovered', 'power_pll', 'power_rpmh', 'close', 'post_close', 'stale', 'replayed_open',
        'log_reader', 'cursor', 'malformed',
        'early_input', 'early_malformed', 'submission_records', 'malformed_sample',
        'missing_native_open', 'missing_arena_lease', 'missing_input_ready', 'missing_caller_input',
        'resident_arena', 'resident_warmup', 'resident_after_malformed', 'reopen',
        'headers', 'pts', 'pixels', 'deadlines',
        'timeout_encode', 'timeout_open', 'timeout_submit', 'timeout_drain', 'timeout_close',
        'timeout_malformed', 'timeout_cycle', 'timeout_ac3',
    ):
        setattr(BaldurVTProbeTests, 'test_' + case, native_case(case))


if __name__ == '__main__':
    unittest.main()
