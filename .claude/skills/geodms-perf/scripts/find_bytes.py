"""Find a byte pattern in the code sections of a DLL or EXE and print where each match lies.

Usage: python -I find_bytes.py <dll> <pattern>

The pattern is hex bytes separated by spaces, with ?? for a byte that may be anything, for example the
head of the Float32 loop of proximity since 0839fb9eb (#1399), a movss load, a mulss and a maxss with a
four-byte instruction after each of the first two: "f3 0f 10 ?? ?? ?? ?? ?? f3 0f 59 ?? ?? ?? ?? ?? f3 0f 5f".
It matches once in the Geo.dll of 20.30.0.m and of 20.30.0.g, and not in the DmGeo.dll of 20.30.0.c.
For each match the script prints the section, the RVA, the virtual address at the preferred image base,
and the RVA mod 64, the place in a 64-byte block that decides how fast a short loop runs. Use the
virtual address with dumpbin /disasm:nobytes /range:<va>,<va + length> to see the code around it.
"""
import re
import struct
import sys

IMAGE_SCN_MEM_EXECUTE = 0x20000000


def code_sections(data):
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    optsize = struct.unpack_from("<H", data, pe + 20)[0]
    image_base = struct.unpack_from("<Q", data, pe + 24 + 24)[0]
    sec = pe + 24 + optsize
    for _ in range(nsec):
        name = data[sec:sec + 8].rstrip(b"\0").decode()
        vsize, va, rawsize, rawptr = struct.unpack_from("<IIII", data, sec + 8)
        flags = struct.unpack_from("<I", data, sec + 36)[0]
        if flags & IMAGE_SCN_MEM_EXECUTE:
            yield name, va, rawptr, min(rawsize, vsize), image_base
        sec += 40


def compile_pattern(text):
    parts = text.split()
    return re.compile(b"".join(b"." if p == "??" else re.escape(bytes([int(p, 16)])) for p in parts), re.DOTALL)


def main(path, pattern_text):
    data = open(path, "rb").read()
    pattern = compile_pattern(pattern_text)
    found = 0
    for name, va, rawptr, size, image_base in code_sections(data):
        for m in pattern.finditer(data, rawptr, rawptr + size):
            rva = va + m.start() - rawptr
            print(f"{name:8} rva 0x{rva:x} va 0x{image_base + rva:x} mod64={rva % 64}")
            found += 1
    if not found:
        print("no match")
    return 0 if found else 1


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1], sys.argv[2]))
