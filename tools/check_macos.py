#!/usr/bin/env python3
"""Check the Apple Silicon launcher on any host without executing the file."""
import argparse
from pathlib import Path
import struct

# mach-o/loader.h and mach/machine.h. A thin arm64 executable could also
# target iOS, so the CPU type alone cannot identify a macOS build.
MH_MAGIC_64, CPU_TYPE_ARM64, MH_EXECUTE = 0xfeedfacf, 0x0100000c, 2
LC_BUILD_VERSION, PLATFORM_MACOS = 0x32, 1
LC_MAIN = 0x80000028
MIN_STACK = 64 * 1024 * 1024  # -stack_size in cmake/Game.cmake


def check_macos_binary(source):
    invalid = f'Expected a macOS arm64 executable: {source}'
    size = source.stat().st_size
    with source.open('rb') as stream:
        header = stream.read(32)
        if len(header) != 32:
            raise SystemExit(invalid)
        magic, cpu, _, kind, count, length, _, _ = struct.unpack('<8I', header)
        if (magic, cpu, kind) != (MH_MAGIC_64, CPU_TYPE_ARM64, MH_EXECUTE):
            raise SystemExit(invalid)
        end = 32 + length
        if end > size or count > length // 8:
            raise SystemExit(invalid)

        platform = minimum = entry = stack = 0
        for _ in range(count):
            offset = stream.tell()
            if offset + 8 > end:
                raise SystemExit(invalid)
            command, length = struct.unpack('<II', stream.read(8))
            if length < 8 or length % 8 or offset + length > end:
                raise SystemExit(invalid)
            if command == LC_BUILD_VERSION and length >= 24:
                platform, minimum = struct.unpack('<II', stream.read(8))
            elif command == LC_MAIN and length == 24:
                entry, stack = struct.unpack('<QQ', stream.read(16))
            stream.seek(offset + length)
        if stream.tell() != end or platform != PLATFORM_MACOS or not end <= entry < size:
            raise SystemExit(invalid)
        if stack < MIN_STACK:
            raise SystemExit(f'VCSNative needs a 64 MiB main stack. Rebuild with tools/build.sh: {source}')
    version = f'{minimum >> 16}.{minimum >> 8 & 255}.{minimum & 255}'
    return f'Mach-O arm64, macOS {version} or later, main stack {stack // (1024 * 1024)} MiB'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path, help='Path to the VCSNative Mach-O file')
    args = parser.parse_args()
    try:
        print(check_macos_binary(args.executable))
    except OSError as error:
        parser.error(str(error))
