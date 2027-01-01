#!/usr/bin/env python3
"""Pure, importable AppleUSBXHCI ABI & Mach-O object verification helpers.

Shared directly between scripts/build-gop-legacy-display-27.py and
scripts/test-usb-xhci-abi.py so host unit tests exercise the exact production
guards (no duplicated logic or source-string assertions).
"""
import struct

# Reviewed independent ground-truth pins for macOS 27.3 (26C5035r) AppleUSBXHCI.
EXPECTED_26C5035R_XHCI = {
    'kernelcache_sha256': 'd1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9',
    'collection_slide': 0x1f000000000,
    'vtable': 0xfffffe0008a0dc70,
    'vtable_sym': '__ZTV12AppleUSBXHCI',
    'vtable_sym_addr': 0xfffffe0008a0dc60,
    'iso_filter_slot': 390,
    'iso_filter_target': 0xfffffe000b45fd30,
    'iso_filter_div': 0x6a76,
    'iso_filter_sym': '__ZN12AppleUSBXHCI26isochronousFilterInterruptEP28IOFilterInterruptEventSource',
    'iso_filter_returns': 'bool',
    'iso_filter_params': 'IOFilterInterruptEventSource *',
}

# ARM64 Mach-O relocation types used for direct code calls or code address loads.
# Excludes ARM64_RELOC_AUTHENTICATED_POINTER (11), which is used by vtables in __const.
ARM64_CODE_RELOC_TYPES = frozenset({
    2,  # ARM64_RELOC_BRANCH26
    3,  # ARM64_RELOC_PAGE21
    4,  # ARM64_RELOC_PAGEOFF12
    5,  # ARM64_RELOC_GOT_LOAD_PAGE21
    6,  # ARM64_RELOC_GOT_LOAD_PAGEOFF12
})

# ARM64 relocation types that materialize the base address of an external symbol (e.g. __ZTV*).
ARM64_PAGEOFF_RELOC_TYPES = frozenset({
    4,  # ARM64_RELOC_PAGEOFF12
    6,  # ARM64_RELOC_GOT_LOAD_PAGEOFF12
})

# AArch64 return instructions (RET, RETAA, RETAB) that terminate a call path.
ARM64_RET_INSNS = frozenset({0xd65f03c0, 0xd65f0bff, 0xd65f0fff})

S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400


def _require(cond, why):
    if not cond:
        raise ValueError(why)


def pac_discriminator(name: str) -> int:
    """clang ptrauth_string_discriminator: SipHash-2-4 with fixed key, % 0xffff + 1."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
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

    data = name.encode('ascii')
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


def parse_macho_sections(data: bytes) -> dict:
    """Parse load commands, segments and section headers of an arm64/arm64e Mach-O object."""
    _require(len(data) >= 32, 'Mach-O object too short')
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    _require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                secname = data[at:at + 16].rstrip(b'\0').decode()
                segname = data[at + 16:at + 32].rstrip(b'\0').decode()
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                reloff, nreloc, flags = struct.unpack_from('<3I', data, at + 56)
                sections.append({
                    'name': secname,
                    'segname': segname,
                    'va': va,
                    'size': length,
                    'fileoff': fileoff,
                    'reloff': reloff,
                    'nreloc': nreloc,
                    'flags': flags,
                    'command_offset': at,
                })
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def _is_exec_text_section(sec: dict) -> bool:
    return (
        sec['segname'] == '__TEXT'
        and sec['size'] > 0
        and ((sec['flags'] & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0
             or sec['name'] == '__text')
    )


def object_code_symbol_refs(data: bytes, found: list) -> set:
    """Return external symbols referenced by ARM64 code relocations in executable __TEXT sections."""
    refs = set()
    image = parse_macho_sections(data)
    for segment in image['segments']:
        for sec in segment['sections']:
            if not _is_exec_text_section(sec):
                continue
            ro, rc = sec['reloff'], sec['nreloc']
            for i in range(rc):
                _rel_addr, bits = struct.unpack_from('<2I', data, ro + i * 8)
                r_extern = (bits >> 27) & 1
                r_type = (bits >> 28) & 0xf
                r_sym = bits & 0xffffff
                if r_extern == 1 and r_type in ARM64_CODE_RELOC_TYPES and r_sym < len(found):
                    refs.add(found[r_sym][0])
    return refs


def object_has_kext_vtable_supercall(data: bytes, found: list, vtable_sym: str,
                                     slot: int, expected_div: int) -> bool:
    """Check whether executable __TEXT contains an arm64e -mkernel qualified super-call.

    Under Apple's -mkernel / -fapple-kext C++ ABI, qualified calls to a base-class virtual
    method (e.g. host->AppleUSBXHCI::isochronousFilterInterrupt(source)) are lowered to an
    authenticated indirect call through the base class vtable symbol:
      1. ADRP + LDR/ADD (PAGEOFF12 / GOT_LOAD_PAGEOFF12) loading `vtable_sym` into `vt_reg`
      2. Slot address computation `vt_reg + (16 + slot * 8)` (ADD imm or pre-indexed LDR!)
      3. MOVK Xd, #<expected_div>, lsl #48 blending the unique PAC discriminator onto that slot address
      4. BLRAA / BRAA executing the authenticated call (including tail calls and loop-hoisted spills)
    """
    slot_byte_off = 16 + slot * 8
    image = parse_macho_sections(data)
    for segment in image['segments']:
        for sec in segment['sections']:
            if not _is_exec_text_section(sec):
                continue
            sec_va = sec['va']
            sec_size = sec['size']
            sec_fileoff = sec['fileoff']
            if sec_fileoff + sec_size > len(data):
                continue
            # Collect defined non-temporary symbol offsets in this section to bound function scans.
            func_offsets = sorted({
                va - sec_va
                for name, va, kind in found
                if (kind & 0x0e) == 0x0e
                and not name.startswith(('ltmp', 'L'))
                and sec_va <= va < sec_va + sec_size
            })
            ro, rc = sec['reloff'], sec['nreloc']
            for i in range(rc):
                rel_addr, bits = struct.unpack_from('<2I', data, ro + i * 8)
                r_extern = (bits >> 27) & 1
                r_type = (bits >> 28) & 0xf
                r_sym = bits & 0xffffff
                if (r_extern != 1 or r_type not in ARM64_PAGEOFF_RELOC_TYPES
                        or r_sym >= len(found) or found[r_sym][0] != vtable_sym):
                    continue
                if (rel_addr & 3) != 0 or rel_addr + 4 > sec_size:
                    continue
                load_insn = struct.unpack_from('<I', data, sec_fileoff + rel_addr)[0]
                is_ldr64 = (load_insn & 0xffc00000) == 0xf9400000
                is_add64 = (load_insn & 0xff800000) == 0x91000000
                if not (is_ldr64 or is_add64):
                    continue
                vt_reg = load_insn & 0x1f
                if vt_reg == 31:
                    continue
                # Bound scan to the enclosing function (or at most 256 instructions).
                next_func = sec_size
                for fo in func_offsets:
                    if fo > rel_addr:
                        next_func = fo
                        break
                scan_end = min(next_func, rel_addr + 256 * 4, sec_size)
                vt_offsets = {vt_reg: 0}
                saw_div_at = None
                for off in range(rel_addr + 4, scan_end, 4):
                    insn = struct.unpack_from('<I', data, sec_fileoff + off)[0]
                    if saw_div_at is not None:
                        if (insn & 0xfffffc00) in (0xd73f0800, 0xd71f0800):  # BLRAA / BRAA
                            return True
                        if insn in ARM64_RET_INSNS or (off - saw_div_at) > 64 * 4:
                            saw_div_at = None
                    # 1. ADD Xd, Xn, #imm12{, lsl #12}
                    if (insn & 0xff800000) == 0x91000000:
                        rd = insn & 0x1f
                        rn = (insn >> 5) & 0x1f
                        imm = ((insn >> 10) & 0xfff) << (12 if ((insn >> 22) & 1) else 0)
                        if rd != 31:
                            if rn != 31 and rn in vt_offsets:
                                vt_offsets[rd] = vt_offsets[rn] + imm
                            else:
                                vt_offsets.pop(rd, None)
                    # 2. LDR Xt, [Xn, #uimm12*8]
                    elif (insn & 0xffc00000) == 0xf9400000:
                        vt_offsets.pop(insn & 0x1f, None)
                    # 3. Pre-indexed LDR Xt, [Xn, #simm9]!
                    elif (insn & 0xffe00c00) == 0xf8400c00:
                        rt = insn & 0x1f
                        rn = (insn >> 5) & 0x1f
                        simm9 = (insn >> 12) & 0x1ff
                        if simm9 & 0x100:
                            simm9 -= 0x200
                        if rn != 31 and rn in vt_offsets:
                            vt_offsets[rn] = vt_offsets[rn] + simm9
                        if rt != rn:
                            vt_offsets.pop(rt, None)
                    # 4. MOV Xd, Xm (ORR Xd, XZR, Xm)
                    elif (insn & 0xffe0ffe0) == 0xaa0003e0:
                        rd = insn & 0x1f
                        rm = (insn >> 16) & 0x1f
                        if rd != 31:
                            if rm in vt_offsets:
                                vt_offsets[rd] = vt_offsets[rm]
                            else:
                                vt_offsets.pop(rd, None)
                    # 5. MOVK Xd, #imm16, lsl #48
                    elif (insn & 0xffe00000) == 0xf2e00000:
                        rd = insn & 0x1f
                        imm16 = (insn >> 5) & 0xffff
                        if vt_offsets.get(rd) == slot_byte_off and imm16 == expected_div:
                            saw_div_at = off
                        vt_offsets.pop(rd, None)
                    # 6. Calls (BL, BLR, BLRAA/BLRAB/BLRAAZ/BLRABZ): clobber caller-saved x0..x18
                    elif ((insn & 0xfc000000) == 0x94000000
                          or (insn & 0xfffffc1f) == 0xd63f0000
                          or (insn & 0xffdfec00) == 0xd71f0800
                          or (insn & 0xffdffc1f) == 0xd63f081f):
                        for reg in list(vt_offsets):
                            if reg <= 18:
                                del vt_offsets[reg]
                    # 7. ADRP / MOVZ / MOVN clobber Rd
                    elif (insn & 0x9f000000) == 0x90000000 or (insn & 0x1f800000) == 0x12800000:
                        vt_offsets.pop(insn & 0x1f, None)
                    # 8. LDP Xt1, Xt2 clobber both destination registers
                    elif (insn & 0xfe400000) == 0xa8400000:
                        vt_offsets.pop(insn & 0x1f, None)
                        vt_offsets.pop((insn >> 10) & 0x1f, None)
                    if not vt_offsets and saw_div_at is None:
                        break
    return False


def validate_xhci_abi_fixture(build: str, xhci_abi: dict, expected_kc_sha: str,
                              expected_slide: int, pure_target: int) -> dict:
    """Validate AppleUSBXHCI ABI fixture against collection identity and pinned 26C5035r invariants."""
    _require(xhci_abi.get('kernelcache_sha256') == expected_kc_sha,
             f'AppleUSBXHCI fixture kernelcache_sha256 mismatch: {xhci_abi.get("kernelcache_sha256")} != {expected_kc_sha}')
    fixture_slide = int(xhci_abi['collection_slide'], 16)
    _require(fixture_slide == expected_slide,
             f'AppleUSBXHCI fixture collection_slide mismatch: {fixture_slide:#x} != {expected_slide:#x}')
    vtable_sym = EXPECTED_26C5035R_XHCI['vtable_sym']
    vtable_addr = int(xhci_abi['vtable'], 16)
    _require(vtable_sym in xhci_abi.get('bindings', {}),
             f'AppleUSBXHCI fixture missing {vtable_sym} binding')
    vtable_sym_addr = int(xhci_abi['bindings'][vtable_sym], 16)
    _require(vtable_sym_addr + 16 == vtable_addr,
             f'AppleUSBXHCI fixture {vtable_sym} ({vtable_sym_addr:#x}) + 16 != vtable ({vtable_addr:#x})')

    xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi['slots']]
    xhci_methods = {int(k): v for k, v in xhci_abi['methods'].items()}
    xhci_names = ({int(k): v for k, v in xhci_abi['macros'].items()} if 'macros' in xhci_abi else
                  {188: 'XHCI_DESIRED_POWER', 315: 'XHCI_READ64', 317: 'XHCI_WRITE64'})
    xhci_method_names = {m['name'] for m in xhci_methods.values()}
    has_intr_hooks = {'isochronousInterrupt', 'ioInterrupt', 'ringDoorbell'} <= xhci_method_names
    has_iso_filter = has_intr_hooks and ('isochronousFilterInterrupt' in xhci_method_names)

    iso_flt_slot = None
    iso_flt_sym = EXPECTED_26C5035R_XHCI['iso_filter_sym']
    expected_iso_flt_div = pac_discriminator(iso_flt_sym[1:])

    if build == '26C5035r':
        pin = EXPECTED_26C5035R_XHCI
        _require(expected_kc_sha == pin['kernelcache_sha256'],
                 f'26C5035r collection kernelcache_sha256 {expected_kc_sha} != pinned {pin["kernelcache_sha256"]}')
        _require(expected_slide == pin['collection_slide'],
                 f'26C5035r collection_slide {expected_slide:#x} != pinned {pin["collection_slide"]:#x}')
        _require(vtable_addr == pin['vtable'],
                 f'26C5035r vtable {vtable_addr:#x} != pinned {pin["vtable"]:#x}')
        _require(vtable_sym_addr == pin['vtable_sym_addr'],
                 f'26C5035r {vtable_sym} {vtable_sym_addr:#x} != pinned {pin["vtable_sym_addr"]:#x}')
        _require(has_iso_filter,
                 '26C5035r AppleUSBXHCI fixture must name isochronousFilterInterrupt')

    if has_iso_filter:
        iso_flt_slots = [s for s, m in xhci_methods.items() if m['name'] == 'isochronousFilterInterrupt']
        _require(len(iso_flt_slots) == 1,
                 'AppleUSBXHCI::isochronousFilterInterrupt must appear in exactly one slot')
        iso_flt_slot = iso_flt_slots[0]
        iso_flt_m = xhci_methods[iso_flt_slot]
        _require(iso_flt_m['returns'] == EXPECTED_26C5035R_XHCI['iso_filter_returns']
                 and iso_flt_m['parameters'] == EXPECTED_26C5035R_XHCI['iso_filter_params'],
                 f'AppleUSBXHCI::isochronousFilterInterrupt slot {iso_flt_slot} signature mismatch: {iso_flt_m}')
        slot_target, slot_div = xhci_slots[iso_flt_slot]
        _require(slot_target != 0 and slot_target != pure_target,
                 f'AppleUSBXHCI::isochronousFilterInterrupt slot {iso_flt_slot} target {slot_target:#x} is null or pure-virtual')
        _require(slot_div == expected_iso_flt_div,
                 f'AppleUSBXHCI::isochronousFilterInterrupt slot {iso_flt_slot} diversity {slot_div:#x} != {expected_iso_flt_div:#x}')
        div_matches = [i for i, (_, d) in enumerate(xhci_slots) if d == expected_iso_flt_div]
        _require(div_matches == [iso_flt_slot],
                 f'AppleUSBXHCI::isochronousFilterInterrupt diversity {expected_iso_flt_div:#x} not unique: {div_matches}')
        if build == '26C5035r':
            pin = EXPECTED_26C5035R_XHCI
            _require(iso_flt_slot == pin['iso_filter_slot'],
                     f'26C5035r isochronousFilterInterrupt slot {iso_flt_slot} != pinned {pin["iso_filter_slot"]}')
            _require(slot_div == pin['iso_filter_div'],
                     f'26C5035r isochronousFilterInterrupt diversity {slot_div:#x} != pinned {pin["iso_filter_div"]:#x}')
            _require(slot_target == pin['iso_filter_target'],
                     f'26C5035r isochronousFilterInterrupt target {slot_target:#x} != pinned {pin["iso_filter_target"]:#x}')

    return {
        'slots': xhci_slots,
        'methods': xhci_methods,
        'macros': xhci_names,
        'vtable_sym': vtable_sym,
        'vtable_sym_addr': vtable_sym_addr,
        'has_intr_hooks': has_intr_hooks,
        'has_iso_filter': has_iso_filter,
        'iso_flt_slot': iso_flt_slot,
        'iso_flt_sym': iso_flt_sym,
    }


def generate_xhci_header(build: str, xhci_abi: dict, expected_kc_sha: str,
                         expected_slide: int, pure_target: int) -> tuple[str, dict]:
    """Validate xHCI fixture and emit OriginalUsbXhciABI.h."""
    info = validate_xhci_abi_fixture(build, xhci_abi, expected_kc_sha, expected_slide, pure_target)
    xhci_slots = info['slots']
    xhci_methods = info['methods']
    xhci_header = '''// Generated from the reviewed AppleUSBXHCI fixture; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
class IOInterruptEventSource;
class IOFilterInterruptEventSource;
'''
    if info['has_intr_hooks']:
        xhci_header += '#define QCOM_DWC3_HAS_XHCI_INTR_HOOKS 1\n'
    if info['has_iso_filter']:
        xhci_header += '#define QCOM_DWC3_HAS_XHCI_ISO_FILTER 1\n'
    for slot, macro in info['macros'].items():
        xhci_header += f'#define {macro} {xhci_methods[slot]["name"]}\n'
    xhci_header += f'''class AppleUSBXHCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXHCI)
 unsigned char originalPrivate[{xhci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool didTerminate(IOService *,IOOptionBits,bool *) override;
 void systemWillShutdown(IOOptionBits) override;
 void registerService(IOOptionBits options=0) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
 void close(IOService *,IOOptionBits options=0) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool terminate(IOOptionBits options=0) override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 bool attach(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
 void PMstop() override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
    for i in range(xhci_abi.get('base_slots', 168), len(xhci_slots)):
        m = xhci_methods[i]
        xhci_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
    xhci_header += f'}};\nstatic_assert(sizeof(AppleUSBXHCI)=={xhci_abi["instance_size"]},"Original controller instance size");\n'
    return xhci_header, info


def verify_xhci_iso_filter_object(build: str, xhci_abi: dict, expected_kc_sha: str,
                                  expected_slide: int, pure_target: int,
                                  usb_raw: bytes, usb_found: list,
                                  xhci_entries: list, xhci_bindings: dict) -> None:
    """Verify compiled QcomDwc3.o directly calls slot 390 from __TEXT and binds to the exact target."""
    info = validate_xhci_abi_fixture(build, xhci_abi, expected_kc_sha, expected_slide, pure_target)
    if not info['has_iso_filter']:
        return
    iso_flt_slot = info['iso_flt_slot']
    iso_flt_sym = info['iso_flt_sym']
    xhci_slots = info['slots']
    expected_target = xhci_slots[iso_flt_slot][0]
    expected_div = xhci_slots[iso_flt_slot][1]

    _require(iso_flt_slot < len(xhci_entries) and xhci_entries[iso_flt_slot] is not None,
             f'QcomDwc3Xhci vtable missing slot {iso_flt_slot}')
    vt_sym, vt_word = xhci_entries[iso_flt_slot]
    _require(vt_sym == iso_flt_sym,
             f'QcomDwc3Xhci vtable slot {iso_flt_slot} symbol {vt_sym} != {iso_flt_sym}')
    _require((vt_word >> 63) and ((vt_word >> 48) & 1) and (((vt_word >> 49) & 3) == 0)
             and (((vt_word >> 32) & 0xffff) == expected_div)
             and ((vt_word & 0xffffffff) == 0),
             f'QcomDwc3Xhci vtable slot {iso_flt_slot} PAC diversity or addend mismatch (word={vt_word:#x})')

    _require(any(n == iso_flt_sym and k == 1 for n, _, k in usb_found),
             f'{iso_flt_sym}: missing undefined external symbol in QcomDwc3.o')
    vtable_sym = info['vtable_sym']
    expected_vtable_bound = info['vtable_sym_addr'] + expected_slide
    bound_vtable = xhci_bindings.get(vtable_sym)
    _require(bound_vtable == expected_vtable_bound,
             f'{vtable_sym}: bound vtable address {bound_vtable} != expected {expected_vtable_bound:#x}')
    if build == '26C5035r':
        pin_vt_bound = EXPECTED_26C5035R_XHCI['vtable_sym_addr'] + EXPECTED_26C5035R_XHCI['collection_slide']
        _require(bound_vtable == pin_vt_bound,
                 f'{vtable_sym}: bound vtable address {bound_vtable:#x} != pinned 26C5035r vtable {pin_vt_bound:#x}')

    code_refs = object_code_symbol_refs(usb_raw, usb_found)
    has_direct_call = iso_flt_sym in code_refs
    has_kext_supercall = object_has_kext_vtable_supercall(
        usb_raw, usb_found, vtable_sym, iso_flt_slot, expected_div
    )
    _require(has_direct_call or has_kext_supercall,
             f'{iso_flt_sym}: QcomDwc3.o must invoke isochronousFilterInterrupt from executable __TEXT code '
             f'(direct call or arm64e -mkernel {vtable_sym}+0x{16 + iso_flt_slot * 8:x} PAC 0x{expected_div:x} super-call; '
             f'vtable-only reference is insufficient)')

    bound = xhci_bindings.get(iso_flt_sym)
    _require(bound is not None and bound != 0 and bound != pure_target + expected_slide,
             f'{iso_flt_sym}: invalid or pure-virtual bound target {bound}')
    _require(bound == expected_target + expected_slide,
             f'{iso_flt_sym}: bound target {bound:#x} != expected {(expected_target + expected_slide):#x}')
    if build == '26C5035r':
        pin_bound = EXPECTED_26C5035R_XHCI['iso_filter_target'] + EXPECTED_26C5035R_XHCI['collection_slide']
        _require(bound == pin_bound,
                 f'{iso_flt_sym}: bound target {bound:#x} != pinned 26C5035r target {pin_bound:#x}')
