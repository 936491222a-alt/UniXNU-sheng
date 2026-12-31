#!/usr/bin/env python3
"""Host unit tests for AppleUSBXHCI macOS 26C5035r ISO filter ABI wiring (MAC-007)."""
import json
import struct
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def pac_discriminator(symbol: str) -> int:
    """Compute Apple ARM64e ptrauth method discriminator (SipHash-2-4 % 0xffff + 1)."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
    key = bytes([
        0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79,
        0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4,
    ])
    k0, k1 = struct.unpack('<2Q', key)
    v = [
        0x736f6d6570736575 ^ k0,
        0x646f72616e646f6d ^ k1,
        0x6c7967656e657261 ^ k0,
        0x7465646279746573 ^ k1,
    ]

    def rounds(n: int) -> None:
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask
            v[1] = rotl(v[1], 13) ^ v[0]
            v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask
            v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask
            v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask
            v[1] = rotl(v[1], 17) ^ v[2]
            v[2] = rotl(v[2], 32)

    data = symbol.encode('ascii')
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m
        rounds(2)
        v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b
    rounds(2)
    v[0] ^= b
    v[2] ^= 0xff
    rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def generate_xhci_header(abi_path: Path) -> tuple[str, bool, bool]:
    """Mirror build-gop-legacy-display-27.py header generation for a given xHCI fixture."""
    abi = json.loads(abi_path.read_text(encoding='utf-8'))
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    methods = {int(k): v for k, v in abi['methods'].items()}
    names = {m['name'] for m in methods.values()}
    has_intr = {'isochronousInterrupt', 'ioInterrupt', 'ringDoorbell'} <= names
    has_iso_flt = has_intr and ('isochronousFilterInterrupt' in names)
    hdr = '#pragma once\n#include <IOKit/IOService.h>\nclass IOInterruptEventSource;\nclass IOFilterInterruptEventSource;\n'
    if has_intr:
        hdr += '#define QCOM_DWC3_HAS_XHCI_INTR_HOOKS 1\n'
    if has_iso_flt:
        hdr += '#define QCOM_DWC3_HAS_XHCI_ISO_FILTER 1\n'
    for i in range(abi.get('base_slots', 168), len(slots)):
        m = methods[i]
        hdr += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
    return hdr, has_intr, has_iso_flt


class TestUsbXhciIsoAbi(unittest.TestCase):
    def test_26c5035r_slot390_targets_and_bindings(self) -> None:
        abi = json.loads((ROOT / 'scripts/usb-xhci-26C5035r.json').read_text(encoding='utf-8'))
        slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
        methods = {int(k): v for k, v in abi['methods'].items()}
        slide = int(abi['collection_slide'], 16)
        base_slots = abi.get('base_slots', 168)

        expected = {
            390: ('isochronousFilterInterrupt', 'bool', 'IOFilterInterruptEventSource *',
                  '_ZN12AppleUSBXHCI26isochronousFilterInterruptEP28IOFilterInterruptEventSource',
                  0x6a76, 0xfffffe000b45fd30),
            391: ('isochronousInterrupt', 'void', 'IOInterruptEventSource *,int',
                  '_ZN12AppleUSBXHCI20isochronousInterruptEP22IOInterruptEventSourcei',
                  0x6921, 0xfffffe000b46010c),
            393: ('ioInterrupt', 'void', 'IOInterruptEventSource *,int',
                  '_ZN12AppleUSBXHCI11ioInterruptEP22IOInterruptEventSourcei',
                  0xcc70, 0xfffffe000b4606ac),
            398: ('ringDoorbell', 'IOReturn', 'uint32_t,uint32_t',
                  '_ZN12AppleUSBXHCI12ringDoorbellEjj',
                  0x0ed5, 0xfffffe000b462a5c),
        }
        slot_by_div = {d: i for i, (_, d) in enumerate(slots)}
        for slot, (name, ret, params, sym, expected_div, expected_target) in expected.items():
            m = methods[slot]
            self.assertEqual(m['name'], name)
            self.assertEqual(m['returns'], ret)
            self.assertEqual(m['parameters'], params)
            computed = pac_discriminator(sym)
            self.assertEqual(computed, expected_div)
            self.assertEqual(slots[slot][1], expected_div)
            self.assertEqual(slots[slot][0], expected_target)
            # Confirm direct non-virtual qualified call symbol resolves uniquely via slot_by_div.
            self.assertEqual(slot_by_div[computed], slot)
            self.assertEqual(slots[slot_by_div[computed]][0] + slide, expected_target + slide)
            matches = [i for i in range(base_slots, len(slots)) if slots[i][1] == expected_div]
            self.assertEqual(matches, [slot])

    def test_header_generation_26c5035r_and_24a446(self) -> None:
        hdr26, intr26, iso26 = generate_xhci_header(ROOT / 'scripts/usb-xhci-26C5035r.json')
        self.assertTrue(intr26)
        self.assertTrue(iso26)
        self.assertIn('#define QCOM_DWC3_HAS_XHCI_INTR_HOOKS 1', hdr26)
        self.assertIn('#define QCOM_DWC3_HAS_XHCI_ISO_FILTER 1', hdr26)
        self.assertIn('virtual bool isochronousFilterInterrupt(IOFilterInterruptEventSource *);', hdr26)

        hdr24, intr24, iso24 = generate_xhci_header(ROOT / 'scripts/usb-xhci-24A446.json')
        self.assertFalse(iso24)
        self.assertNotIn('#define QCOM_DWC3_HAS_XHCI_ISO_FILTER 1', hdr24)

    def test_build_script_strict_guards_and_source_tracking(self) -> None:
        src = (ROOT / 'scripts/build-gop-legacy-display-27.py').read_text(encoding='utf-8')
        self.assertIn("xhci_has_iso_filter = xhci_has_intr_hooks and ('isochronousFilterInterrupt' in xhci_method_names)", src)
        self.assertIn("if BUILD == '26C5035r':", src)
        self.assertIn("require(xhci_has_iso_filter, '26C5035r AppleUSBXHCI fixture must name isochronousFilterInterrupt')", src)
        self.assertIn("iso_flt_m['returns'] == 'bool' and iso_flt_m['parameters'] == 'IOFilterInterruptEventSource *'", src)
        self.assertIn("discriminator('_ZN12AppleUSBXHCI26isochronousFilterInterruptEP28IOFilterInterruptEventSource')", src)
        self.assertIn("iso_flt_sym = '__ZN12AppleUSBXHCI26isochronousFilterInterruptEP28IOFilterInterruptEventSource'", src)
        self.assertIn("require(any(n == iso_flt_sym and k == 1 for n, _, k in usb_found)", src)
        self.assertIn("require(xhci_bindings.get(iso_flt_sym) == xhci_slots[iso_flt_slot][0] + slide", src)
        self.assertIn('class IOFilterInterruptEventSource;', src)
        self.assertIn('#define QCOM_DWC3_HAS_XHCI_ISO_FILTER 1', src)
        self.assertIn("USB / 'QcomDwc3XhciHelpers.h'", src)
        self.assertIn('Path(__file__).resolve()', src)

    def test_porting_toml_valid(self) -> None:
        data = tomllib.loads((ROOT / 'porting.toml').read_text(encoding='utf-8'))
        self.assertIsInstance(data, dict)
        txt = (ROOT / 'porting.toml').read_text(encoding='utf-8')
        self.assertIn('QCOM_DWC3_HAS_XHCI_ISO_FILTER', txt)
        self.assertIn('isochronousFilterInterrupt', txt)


if __name__ == '__main__':
    unittest.main(verbosity=2)
