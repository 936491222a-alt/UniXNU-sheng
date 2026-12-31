#!/usr/bin/env python3
"""Host unit tests for AppleUSBXHCI macOS 26C5035r ISO filter ABI wiring (MAC-007).

Imports and executes the exact production verification functions in
scripts/usb_xhci_abi_check.py against both real fixtures and synthetic
arm64e Mach-O negative counterexamples.
"""
import copy
import json
import struct
import sys
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))

from usb_xhci_abi_check import (  # noqa: E402
    EXPECTED_26C5035R_XHCI,
    generate_xhci_header,
    object_code_symbol_refs,
    pac_discriminator,
    validate_xhci_abi_fixture,
    verify_xhci_iso_filter_object,
)


def make_synthetic_macho(symbols: list[tuple[str, int, int]],
                         text_relocs: list[tuple[int, int, int]] | None = None,
                         const_relocs: list[tuple[int, int, int]] | None = None,
                         include_text: bool = True) -> bytes:
    """Build a minimal valid 64-bit arm64 Mach-O relocatable object with __TEXT/__text and __DATA_CONST/__const.

    Each reloc tuple is (addr, sym_index, r_type).
    """
    text_relocs = text_relocs or []
    const_relocs = const_relocs or []
    sections = []
    if include_text:
        sections.append(('__text', '__TEXT', b'\x1f\x20\x03\xd5' * 4, 0x80000400, text_relocs))
    sections.append(('__const', '__DATA_CONST', b'\x00' * 32, 0x0, const_relocs))

    seg_cmd_size = 72 + 80 * len(sections)
    symtab_cmd_size = 24
    header_size = 32
    load_cmds_size = seg_cmd_size + symtab_cmd_size

    sec_data_off = header_size + load_cmds_size
    sec_layouts = []
    cur = sec_data_off
    for name, seg, payload, flags, relocs in sections:
        sec_layouts.append((name, seg, payload, flags, relocs, cur))
        cur += len(payload)

    reloc_offsets = []
    for _name, _seg, _payload, _flags, relocs, _off in sec_layouts:
        if relocs:
            reloc_offsets.append((cur, len(relocs)))
            cur += len(relocs) * 8
        else:
            reloc_offsets.append((0, 0))

    symoff = cur
    strtab = bytearray(b'\x00')
    sym_entries = bytearray()
    for name, va, kind in symbols:
        strx = len(strtab)
        strtab.extend(name.encode('ascii') + b'\x00')
        sym_entries.extend(struct.pack('<IBBHQ', strx, kind, 0, 0, va))
    stroff = symoff + len(sym_entries)

    out = bytearray()
    # mach_header_64: magic, cputype(ARM64), cpusubtype, filetype(MH_OBJECT=1), ncmds=2, sizeofcmds, flags, reserved
    out.extend(struct.pack('<8I', 0xfeedfacf, 0x100000c, 0, 1, 2, load_cmds_size, 0, 0))
    # LC_SEGMENT_64 (0x19)
    out.extend(struct.pack('<2I16s4Q4I', 0x19, seg_cmd_size, b'', 0, 0x1000, sec_data_off,
                           symoff - sec_data_off, 7, 7, len(sections), 0))
    va_cursor = 0
    for (name, seg, payload, flags, _relocs, off), (ro, rc) in zip(sec_layouts, reloc_offsets):
        out.extend(struct.pack('<16s16s2Q8I',
                               name.encode('ascii').ljust(16, b'\0'),
                               seg.encode('ascii').ljust(16, b'\0'),
                               va_cursor, len(payload), off, 2, ro, rc, flags, 0, 0, 0))
        va_cursor += 0x100
    # LC_SYMTAB (2)
    out.extend(struct.pack('<6I', 2, symtab_cmd_size, symoff, len(symbols), stroff, len(strtab)))
    # Section payloads
    for _name, _seg, payload, _flags, _relocs, _off in sec_layouts:
        out.extend(payload)
    # Relocations
    for _name, _seg, _payload, _flags, relocs, _off in sec_layouts:
        for addr, sym_idx, r_type in relocs:
            bits = (sym_idx & 0xffffff) | (1 << 24) | (2 << 25) | (1 << 27) | ((r_type & 0xf) << 28)
            out.extend(struct.pack('<2I', addr, bits))
    # Symtab + strtab
    out.extend(sym_entries)
    out.extend(strtab)
    return bytes(out)


def signed_vtable_word(div: int) -> int:
    """Encode an authenticated IA + addr-div vtable pointer word matching build script check."""
    return (1 << 63) | (1 << 48) | ((div & 0xffff) << 32)


class TestUsbXhciIsoAbi(unittest.TestCase):
    def setUp(self) -> None:
        self.abi26 = json.loads((ROOT / 'scripts/usb-xhci-26C5035r.json').read_text(encoding='utf-8'))
        self.legacy26 = json.loads((ROOT / 'scripts/legacy-display-26C5035r.json').read_text(encoding='utf-8'))
        self.abi24 = json.loads((ROOT / 'scripts/usb-xhci-24A446.json').read_text(encoding='utf-8'))
        self.legacy24 = json.loads((ROOT / 'scripts/legacy-display-24A446.json').read_text(encoding='utf-8'))
        self.kc26 = self.legacy26['kernelcache_sha256']
        self.slide26 = int(self.legacy26['collection_slide'], 16)
        self.pure26 = int(self.legacy26['pure_target'], 16)

    def _valid_object_inputs(self):
        sym = EXPECTED_26C5035R_XHCI['iso_filter_sym']
        div = EXPECTED_26C5035R_XHCI['iso_filter_div']
        target = EXPECTED_26C5035R_XHCI['iso_filter_target']
        symbols = [(sym, 0, 1)]
        raw = make_synthetic_macho(
            symbols,
            text_relocs=[(0, 0, 2)],   # ARM64_RELOC_BRANCH26 in __TEXT,__text
            const_relocs=[(0, 0, 11)],  # ARM64_RELOC_AUTHENTICATED_POINTER in __DATA_CONST,__const
            include_text=True,
        )
        slots = [(int(t, 16), int(d, 16)) for t, d in self.abi26['slots']]
        entries = [(f'__dummy_{i}', signed_vtable_word(d)) for i, (_, d) in enumerate(slots)]
        entries[390] = (sym, signed_vtable_word(div))
        bindings = {sym: target + self.slide26}
        return raw, symbols, entries, bindings

    def test_26c5035r_and_24a446_production_header_generation(self) -> None:
        hdr26, info26 = generate_xhci_header('26C5035r', self.abi26, self.kc26, self.slide26, self.pure26)
        self.assertTrue(info26['has_intr_hooks'])
        self.assertTrue(info26['has_iso_filter'])
        self.assertEqual(info26['iso_flt_slot'], 390)
        self.assertIn('#define QCOM_DWC3_HAS_XHCI_INTR_HOOKS 1', hdr26)
        self.assertIn('#define QCOM_DWC3_HAS_XHCI_ISO_FILTER 1', hdr26)
        self.assertIn('void close(IOService *,IOOptionBits options=0) override;', hdr26)
        self.assertIn('virtual bool isochronousFilterInterrupt(IOFilterInterruptEventSource *);', hdr26)
        self.assertEqual(pac_discriminator(EXPECTED_26C5035R_XHCI['iso_filter_sym'][1:]), 0x6a76)

        kc24 = self.legacy24['kernelcache_sha256']
        slide24 = int(self.legacy24['collection_slide'], 16)
        pure24 = int(self.legacy24['slots'][214][0], 16)
        hdr24, info24 = generate_xhci_header('24A446', self.abi24, kc24, slide24, pure24)
        self.assertFalse(info24['has_iso_filter'])
        self.assertNotIn('#define QCOM_DWC3_HAS_XHCI_ISO_FILTER 1', hdr24)

    def test_valid_object_passes_production_verifier(self) -> None:
        raw, symbols, entries, bindings = self._valid_object_inputs()
        self.assertIn(EXPECTED_26C5035R_XHCI['iso_filter_sym'], object_code_symbol_refs(raw, symbols))
        verify_xhci_iso_filter_object(
            '26C5035r', self.abi26, self.kc26, self.slide26, self.pure26,
            raw, symbols, entries, bindings,
        )

    def test_negative_counterexamples_all_rejected(self) -> None:
        sym = EXPECTED_26C5035R_XHCI['iso_filter_sym']
        raw_ok, symbols_ok, entries_ok, bindings_ok = self._valid_object_inputs()

        # 1. Vtable-only Mach-O (no __TEXT call relocation, even with k==1 external symbol).
        raw_vtable_only = make_synthetic_macho(
            symbols_ok, text_relocs=[], const_relocs=[(0, 0, 11)], include_text=False,
        )
        with self.assertRaisesRegex(ValueError, 'executable __TEXT code'):
            verify_xhci_iso_filter_object(
                '26C5035r', self.abi26, self.kc26, self.slide26, self.pure26,
                raw_vtable_only, symbols_ok, entries_ok, bindings_ok,
            )

        # 1b. __TEXT exists, but only vtable in __const references iso_flt_sym (call deleted).
        raw_no_call = make_synthetic_macho(
            symbols_ok, text_relocs=[], const_relocs=[(0, 0, 11)], include_text=True,
        )
        with self.assertRaisesRegex(ValueError, 'executable __TEXT code'):
            verify_xhci_iso_filter_object(
                '26C5035r', self.abi26, self.kc26, self.slide26, self.pure26,
                raw_no_call, symbols_ok, entries_ok, bindings_ok,
            )

        # 2. Slot 390 target replaced with slot 391's address.
        abi_swap_target = copy.deepcopy(self.abi26)
        abi_swap_target['slots'][390][0] = abi_swap_target['slots'][391][0]
        with self.assertRaisesRegex(ValueError, 'target'):
            validate_xhci_abi_fixture('26C5035r', abi_swap_target, self.kc26, self.slide26, self.pure26)

        # 3. Method and slot swapped wholesale to slot 392.
        abi_moved = copy.deepcopy(self.abi26)
        abi_moved['slots'][390], abi_moved['slots'][392] = abi_moved['slots'][392], abi_moved['slots'][390]
        abi_moved['methods']['390'], abi_moved['methods']['392'] = abi_moved['methods']['392'], abi_moved['methods']['390']
        with self.assertRaisesRegex(ValueError, 'slot 392 != pinned 390'):
            validate_xhci_abi_fixture('26C5035r', abi_moved, self.kc26, self.slide26, self.pure26)

        # 4. Mutated kernelcache SHA.
        abi_bad_kc = copy.deepcopy(self.abi26)
        abi_bad_kc['kernelcache_sha256'] = '0' * 64
        with self.assertRaisesRegex(ValueError, 'kernelcache_sha256'):
            validate_xhci_abi_fixture('26C5035r', abi_bad_kc, self.kc26, self.slide26, self.pure26)

        # 5. Mutated collection_slide.
        abi_bad_slide = copy.deepcopy(self.abi26)
        abi_bad_slide['collection_slide'] = '0x20000000000'
        with self.assertRaisesRegex(ValueError, 'collection_slide'):
            validate_xhci_abi_fixture('26C5035r', abi_bad_slide, self.kc26, self.slide26, self.pure26)

        # 6. Return type mutated to void.
        abi_void = copy.deepcopy(self.abi26)
        abi_void['methods']['390']['returns'] = 'void'
        with self.assertRaisesRegex(ValueError, 'signature mismatch'):
            validate_xhci_abi_fixture('26C5035r', abi_void, self.kc26, self.slide26, self.pure26)

        # 7. Pure-virtual target at slot 390.
        abi_pure = copy.deepcopy(self.abi26)
        abi_pure['slots'][390][0] = hex(self.pure26)
        with self.assertRaisesRegex(ValueError, 'pure-virtual'):
            validate_xhci_abi_fixture('26C5035r', abi_pure, self.kc26, self.slide26, self.pure26)

        # 8. Wrong compiled vtable PAC diversity at slot 390.
        bad_entries = list(entries_ok)
        bad_entries[390] = (sym, signed_vtable_word(0x1234))
        with self.assertRaisesRegex(ValueError, 'PAC diversity'):
            verify_xhci_iso_filter_object(
                '26C5035r', self.abi26, self.kc26, self.slide26, self.pure26,
                raw_ok, symbols_ok, bad_entries, bindings_ok,
            )

        # 8b. Non-zero addend (+8 / -8) on slot 390 authenticated vtable pointer.
        for bad_addend in (8, 0xfffffff8):
            bad_addend_entries = list(entries_ok)
            bad_addend_entries[390] = (sym, signed_vtable_word(EXPECTED_26C5035R_XHCI['iso_filter_div']) | bad_addend)
            with self.assertRaisesRegex(ValueError, 'addend'):
                verify_xhci_iso_filter_object(
                    '26C5035r', self.abi26, self.kc26, self.slide26, self.pure26,
                    raw_ok, symbols_ok, bad_addend_entries, bindings_ok,
                )

        # 9. Wrong bound address in xhci_bindings.
        with self.assertRaisesRegex(ValueError, 'bound target'):
            verify_xhci_iso_filter_object(
                '26C5035r', self.abi26, self.kc26, self.slide26, self.pure26,
                raw_ok, symbols_ok, entries_ok, {sym: 0xfffffff00b46010c},
            )

    def test_build_script_imports_production_checker_and_porting_toml_valid(self) -> None:
        src = (ROOT / 'scripts/build-gop-legacy-display-27.py').read_text(encoding='utf-8')
        self.assertIn('from usb_xhci_abi_check import generate_xhci_header, verify_xhci_iso_filter_object', src)
        self.assertIn("verify_xhci_iso_filter_object(", src)
        self.assertIn("'usb_xhci_abi_check.py'", src)
        data = tomllib.loads((ROOT / 'porting.toml').read_text(encoding='utf-8'))
        self.assertIsInstance(data, dict)
        txt = (ROOT / 'porting.toml').read_text(encoding='utf-8')
        self.assertIn('QCOM_DWC3_HAS_XHCI_ISO_FILTER', txt)
        self.assertIn('isochronousFilterInterrupt', txt)


if __name__ == '__main__':
    unittest.main(verbosity=2)
