"""In-place ARMv8.0 zero-PAC and LDAR patches for libswiftCore.dylib (24B119)."""

_SWIFT_CORE = "/usr/lib/swift/libswiftCore.dylib"
_NOP = 0xD503201F

def _hex32(v):
    return ("00000000" + ("%x" % (v & 0xFFFFFFFF)))[-8:]

def _row(sym, va, off, stock, patch):
    return "%s %s %x %x %s %s" % (
        _SWIFT_CORE,
        sym,
        va,
        off,
        ",".join([_hex32(w) for w in stock]),
        ",".join([_hex32(w) for w in patch]),
    )

def swift_conformance_24b119_inplace():
    """Return P-spec rows removing PAC chains and RCPC ldapr in Swift witness lookup."""
    return [
        # _swift_getAssociatedTypeWitness+0xc: ldar + tbnz -> fast return (8 insns total)
        _row(
            "_swift_getAssociatedTypeWitness",
            0,
            0xC,
            [
                0xF8BFC230,
                0x79400488,
                0xB3503D11,
                0xDAC11A30,
                0xAA1003F1,
                0xDAC147F1,
                0xEB11021F,
                0x54000040,
                0xD4388E40,
                0x37000090,
                0xAA1003E0,
                0xD2800001,
                0xD65F03C0,
            ],
            [
                0xC8DFFE30,
                0x37000190,
                0xAA1003E0,
                0xD2800001,
                0xD65F03C0,
            ] + [_NOP] * 8,
        ),
        # _swift_getAssociatedConformanceWitness+0xc: ldar + tbnz -> fast return (7 insns total)
        _row(
            "_swift_getAssociatedConformanceWitness",
            0,
            0xC,
            [
                0xF8BFC230,
                0x79400488,
                0xB3503D11,
                0xDAC11A30,
                0xAA1003F1,
                0xDAC147F1,
                0xEB11021F,
                0x54000040,
                0xD4388E40,
                0x37000070,
                0xAA1003E0,
                0xD65F03C0,
            ],
            [
                0xC8DFFE30,
                0x37000170,
                0xAA1003E0,
                0xD65F03C0,
            ] + [_NOP] * 8,
        ),
        # _swift_getWitnessTable: non-generic/non-resilient leaf fast path, falls into b 0x181c84cf0
        _row(
            "_swift_getWitnessTable",
            0,
            0,
            [
                0xB4000140,
                0xAA0003F0,
                0xD298DD71,
                0xDAC11A30,
                0xAA1003F1,
                0xDAC147F1,
                0xEB11021F,
                0x54000040,
                0xD4388E40,
                0xAA1003E0,
            ],
            [
                0xB4000140,
                0xB9400C08,
                0x37880108,
                0x373800E8,
                0x91002009,
                0xB9800128,
                0x8B080129,
                0x7100011F,
                0x9A8903E0,
                0xD65F03C0,
            ],
        ),
        # ConformanceCacheEntry::getProtocol(): direct or indirect box dereference without PAC
        _row(
            "-",
            0x181E56BB4,
            0,
            [
                0xF8408C10,
                0xAA0003F1,
                0xF2E0D451,
                0xDAC11E30,
                0xAA1003F1,
                0xDAC147F1,
                0xEB11021F,
                0x54000040,
                0xD4388E60,
                0x92400208,
                0xF100021F,
                0xFA401900,
                0x54000240,
                0xD2800000,
                0x36000290,
                0x927FFA11,
                0xB4000251,
                0xF9400230,
                0xB4000230,
                0xF2E48CB1,
                0xDAC11E30,
                0xAA1003F1,
                0xDAC147F1,
                0xEB11021F,
                0x54000040,
                0xD4388E60,
                0xD29D2131,
                0xDAC10E30,
                0xAA1003E0,
                0xD65F03C0,
                0xAA1003F1,
                0x529D2130,
                0xDAC10E11,
                0xAA1103E0,
                0xD65F03C0,
                0xD2800000,
                0xD65F03C0,
            ],
            [
                0xF9400400,
                0x36000080,
                0xF27FF800,
                0x54000040,
                0xF9400000,
                0xD65F03C0,
            ] + [_NOP] * 31,
        ),
    ]
