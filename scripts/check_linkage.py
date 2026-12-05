#!/usr/bin/env python3
"""Fail when a built extension needs a shared library beyond the platform runtime.

anofox_optimize ships dependency free: HiGHS (the LP/MIP backend, #37) is
compiled into the extension, and OpenSSL (telemetry) comes from vcpkg's static
triplets in CI. Every DuckDB extension links the C/C++ runtime, which is
present wherever DuckDB itself runs; anything else - libhighs.so, libz,
libgomp, libopenblas, libssl - would be a dependency the user has to install,
and LOAD would fail without it.

Usage: check_linkage.py EXTENSION [--allow NAME ...]
  --allow   extra library-name prefixes to accept, e.g. --allow libssl libcrypto
            for a LOCAL build that linked the system OpenSSL instead of vcpkg's.

ELF (Linux) and Mach-O (macOS) are checked; any other format is reported and
skipped (exit 0), so the script can run in every matrix job.
"""
import argparse
import re
import subprocess
import sys

# Library-name prefixes of the platform runtime.
ELF_RUNTIME = ("libc.so", "libm.so", "libdl.so", "libpthread.so", "librt.so", "libstdc++.so", "libgcc_s.so",
               "ld-linux", "libc++.so", "libc++abi.so")
MACHO_RUNTIME = ("/usr/lib/libSystem", "/usr/lib/libc++", "/System/Library/Frameworks/")


def needed_elf(path):
    out = subprocess.run(["readelf", "-d", path], capture_output=True, text=True, check=True).stdout
    return re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", out)


def needed_macho(path):
    out = subprocess.run(["otool", "-L", path], capture_output=True, text=True, check=True).stdout
    return [line.split(" (")[0].strip() for line in out.splitlines()[1:] if line.strip()]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("extension")
    parser.add_argument("--allow", nargs="*", default=[])
    args = parser.parse_args()
    with open(args.extension, "rb") as f:
        magic = f.read(4)
    if magic == b"\x7fELF":
        needed, runtime = needed_elf(args.extension), ELF_RUNTIME
    elif magic in (b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"\xca\xfe\xba\xbe"):
        needed, runtime = needed_macho(args.extension), MACHO_RUNTIME
    else:
        print(f"check_linkage: {args.extension}: not ELF or Mach-O, skipped")
        return 0
    allowed = tuple(runtime) + tuple(args.allow)
    extra = [lib for lib in needed if not lib.startswith(allowed) and not lib.split("/")[-1].startswith(allowed)]
    for lib in needed:
        print(("  ok    " if lib not in extra else "  EXTRA ") + lib)
    if extra:
        print(f"check_linkage: FAIL — {args.extension} needs {len(extra)} shared "
              f"librar{'y' if len(extra) == 1 else 'ies'} beyond the platform runtime: {', '.join(extra)}. "
              "Link it statically (or compile its objects into the extension, as HiGHS is).")
        return 1
    print("check_linkage: OK — only the platform runtime")
    return 0


if __name__ == "__main__":
    sys.exit(main())
