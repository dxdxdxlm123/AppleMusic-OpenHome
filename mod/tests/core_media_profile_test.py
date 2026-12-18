"""Check a local x64 CoreMedia file without loading it or running Apple code."""
import hashlib
from pathlib import Path
import re
import struct
import sys


def verify(path):
    data = Path(path).read_bytes()
    header = (Path(__file__).resolve().parents[1] / 'src/ApplePrivateOffsets.h').read_text(
        encoding='utf-8')
    profiles = re.findall(r'\{L"(CoreMedia [^"]+)", (0x\w+), (0x\w+)\}', header)
    profiles = {name: (int(a, 16), int(b, 16)) for name, a, b in profiles}
    assert (0x6CA8E0, 0x6E2F10) in profiles.values(), 'missing 3310.2'
    assert (0x7DC3A0, 0x7F4A60) in profiles.values(), 'missing 3365.13'

    def digest(name):
        block = header.split(name + '{', 1)[1].split('}', 1)[0]
        return bytes(int(x, 16) for x in re.findall(r'0x[\da-fA-F]{2}', block))

    def read(fmt, offset):
        return struct.unpack_from('<' + fmt, data, offset)[0]

    nt = read('I', 60)
    assert data[nt:nt + 4] == b'PE\0\0' and read('H', nt + 4) == 0x8664
    optional = nt + 24
    assert read('H', optional) == 0x20B
    base = read('Q', optional + 24)
    start = optional + read('H', nt + 20)
    sections = [struct.unpack_from('<III', data, start + 40 * i + 12)
                for i in range(read('H', nt + 6))]

    def offset(rva):
        return next(ptr + rva - addr for addr, size, ptr in sections if addr <= rva < addr + size)

    pdata = offset(read('I', optional + 136))
    starts = {read('I', i) for i in range(pdata, pdata + read('I', optional + 140), 12)}

    def matches(rva, expected):
        if rva not in starts:
            return False
        p = offset(rva)
        return hashlib.sha256(data[p:p + 16]).digest() == expected

    found = [(name, a, b) for name, (a, b) in profiles.items()
             if matches(a, digest('kSimpleApplyDigest')) and matches(b, digest('kTreeApplyDigest'))]
    assert len(found) == 1, f'expected one verified profile, got {found}'
    name, simple, tree = found[0]
    for rva, slot in ((simple, 0x18), (tree, 0x20)):
        entry = struct.pack('<Q', base + rva)
        assert data.count(entry) == 1
        index = data.index(entry)
        table = next(addr + index - ptr - slot for addr, size, ptr in sections
                     if ptr <= index < ptr + size)
        assert struct.pack('<Q', base + table) in data
    print('PASS', name, hex(simple), hex(tree), hashlib.sha256(data).hexdigest())


if __name__ == '__main__':
    if len(sys.argv) < 2:
        raise SystemExit('usage: core_media_profile_test.py CoreMedia.dll [...]')
    for file in sys.argv[1:]:
        verify(file)
