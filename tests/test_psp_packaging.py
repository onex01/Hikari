"""Check the PSP memory policy and compare a packaging-only PBP change."""

from pathlib import Path
import re
import struct
import sys
import unittest


ROOT = Path(__file__).resolve().parent.parent


def pbp_sections(data):
    if len(data) < 40 or data[:4] != b"\x00PBP":
        raise ValueError("Invalid PBP header")
    offsets = struct.unpack_from("<8I", data, 8)
    if offsets[0] < 40 or list(offsets) != sorted(offsets) or offsets[-1] > len(data):
        raise ValueError("Invalid PBP offsets")
    return [data[start:end] for start, end in zip(offsets, (*offsets[1:], len(data)))]


def sfo_memory_field(data):
    if len(data) < 20 or data[:4] != b"\x00PSF":
        raise ValueError("Invalid SFO header")
    _, _, keys, values, count = struct.unpack_from("<5I", data)
    if 20 + count * 16 > keys or not keys <= values <= len(data):
        raise ValueError("Invalid SFO tables")
    found = []
    for index in range(count):
        key, kind, length, maximum, value = struct.unpack_from("<HHIII", data, 20 + index * 16)
        if keys + key >= values or values + value + maximum > len(data):
            raise ValueError("Invalid SFO entry")
        name = data[keys + key:values].split(b"\x00", 1)[0]
        if name == b"MEMSIZE":
            if kind != 0x0404 or length != 4 or maximum != 4:
                raise ValueError("Invalid MEMSIZE type")
            found.append(values + value)
    if len(found) != 1:
        raise ValueError("Expected one MEMSIZE entry")
    offset = found[0]
    return offset, struct.unpack_from("<I", data, offset)[0]


def compare_memory_packaging(before, after):
    old, new = pbp_sections(before), pbp_sections(after)
    if old[1:] != new[1:] or not old[6]:
        raise ValueError("PBP payload or another non-SFO section changed")
    old_offset, old_mode = sfo_memory_field(old[0])
    new_offset, new_mode = sfo_memory_field(new[0])
    if (old_mode, new_mode) != (0, 2) or old_offset != new_offset:
        raise ValueError("Expected MEMSIZE change from 0 to 2")
    expected = bytearray(old[0])
    struct.pack_into("<I", expected, old_offset, 2)
    if bytes(expected) != new[0]:
        raise ValueError("Another SFO field changed")
    expected_pbp = bytearray(before)
    sfo_start = struct.unpack_from("<I", before, 8)[0]
    struct.pack_into("<I", expected_pbp, sfo_start + old_offset, 2)
    if bytes(expected_pbp) != after:
        raise ValueError("PBP bytes outside MEMSIZE changed")


def sample_pbp(mode, payload=b"test-prx"):
    sfo = struct.pack("<5I", 0x46535000, 0x101, 36, 44, 1)
    sfo += struct.pack("<HHIII", 0, 0x0404, 4, 4, 0) + b"MEMSIZE\x00"
    sfo += struct.pack("<I", mode)
    sections = [sfo, b"icon", b"", b"", b"", b"", payload, b""]
    offsets, offset = [], 40
    for section in sections:
        offsets.append(offset)
        offset += len(section)
    return struct.pack("<10I", 0x50425000, 0x10000, *offsets) + b"".join(sections)


class PspPackagingTests(unittest.TestCase):
    def test_sdk_expanded_memory_policy(self):
        source = (ROOT / "mk/psp.mk").read_text()
        values = re.findall(r"^PSP_LARGE_MEMORY\s*:=\s*(\d+)\s*$", source, re.MULTILINE)
        self.assertEqual(values, ["2"])

    def test_only_memory_mode_changes(self):
        compare_memory_packaging(sample_pbp(0), sample_pbp(2))

    def test_changed_prx_is_rejected(self):
        with self.assertRaises(ValueError):
            compare_memory_packaging(sample_pbp(0), sample_pbp(2, b"different-prx"))

    def test_wrong_memory_mode_is_rejected(self):
        with self.assertRaises(ValueError):
            compare_memory_packaging(sample_pbp(0), sample_pbp(1))

    def test_invalid_offsets_are_rejected(self):
        data = bytearray(sample_pbp(0))
        struct.pack_into("<I", data, 8, len(data) + 1)
        with self.assertRaises(ValueError):
            pbp_sections(data)


if __name__ == "__main__":
    if len(sys.argv) == 3 and not sys.argv[1].startswith("-"):
        compare_memory_packaging(Path(sys.argv[1]).read_bytes(), Path(sys.argv[2]).read_bytes())
        print("PBP comparison passed. PRX and assets match, only MEMSIZE changed from 0 to 2.")
    else:
        unittest.main()
