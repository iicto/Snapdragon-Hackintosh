#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Contract verification for X1EVideoService.bundle Info.plist and factory symbol."""
from pathlib import Path
import plistlib
import re
import unittest

HERE = Path(__file__).resolve().parent
PLIST = HERE / "Info.plist"
CPP = HERE / "X1EVideoService.cpp"
DECODER_H = HERE.parent / "daemon/X1EVtDecoder.h"


class X1EVideoServiceContractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.info = plistlib.loads(PLIST.read_bytes())
        cls.entries = cls.info["CMClassImplementations"]
        cls.cpp = CPP.read_text(encoding="utf-8")
        cls.dec_h = DECODER_H.read_text(encoding="utf-8")

    def test_four_codecs_present_and_rating_below_host(self):
        self.assertEqual(len(self.entries), 4)
        codecs = [e["CMMatchingInfo"]["VTCodecType"][0] for e in self.entries]
        self.assertEqual(codecs, ["hvc1", "avc1", "vp09", "av01"])
        self.assertEqual(self.entries[0]["CMMatchingInfo"]["VTCodecType"], ["hvc1", "hev1"])
        self.assertIn("'hev1'", self.cpp)
        self.assertIn('@"hev1"', self.dec_h)
        for entry in self.entries:
            mi = entry["CMMatchingInfo"]
            # Must stay strictly below X1EVtDecoder.h VTRating=400 so non-sandboxed clients stay in-process.
            self.assertLess(mi["VTRating"], 400)
            self.assertIs(mi["VTIsHardwareAccelerated"], True)
            # VTDecoderXPCService drops entries with VTAllowSandboxedDecode=false or hidden CMDependencies.
            self.assertNotIn("VTAllowSandboxedDecode", mi)
            self.assertNotIn("CMDependencies", entry)
            self.assertIn("arm64e", entry["CMExecutableArchitectures"])

    def test_factory_symbol_and_vt_ids_match_daemon(self):
        body = self.cpp[self.cpp.index('extern "C" {'):]
        for entry in self.entries:
            fn = entry["CMFactoryFunction"]
            self.assertRegex(body, r"\nOSStatus\s+" + re.escape(fn) + r"\(")
        for suffix in ("avc", "hevc", "vp9", "av1"):
            vt_id = f"com.x1e.videotoolbox.videodecoder.{suffix}"
            self.assertIn(f'"{vt_id}"', self.cpp)
            self.assertIn(f'@"{vt_id}"', self.dec_h)


if __name__ == "__main__":
    unittest.main()
