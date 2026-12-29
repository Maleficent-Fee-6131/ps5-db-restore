#!/usr/bin/env python3
"""Build dist/fpkg_db_restore.elf for PS5 with LLVM + the ps5-payload-dev SDK.

Environment variables:
  LLVM_BIN   directory with clang / ld.lld   (default: C:\\Program Files\\LLVM\\bin on Windows, /usr/bin otherwise)
  PS5_SDK    ps5-payload-dev SDK root (contains target/, ldscripts/)   (required)
  PS5_CRT1   crt1.o for your firmware   (default: <PS5_SDK>/target/user/homebrew/lib/crt1.o)
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "src", "fpkg_db_restore.c")
OUT = os.path.join(HERE, "dist", "fpkg_db_restore.elf")
OBJ = os.path.join(HERE, "dist", "fpkg_db_restore.o")

IS_WIN = os.name == "nt"
llvm = os.environ.get("LLVM_BIN", r"C:\Program Files\LLVM\bin" if IS_WIN else "/usr/bin")
exe = ".exe" if IS_WIN else ""
clang = os.path.join(llvm, "clang" + exe)
lld = os.path.join(llvm, "ld.lld" + exe)
sdk = os.environ.get("PS5_SDK")
if not sdk:
    sys.exit("PS5_SDK is not set (path to the ps5-payload-dev SDK root)")
crt = os.environ.get("PS5_CRT1", os.path.join(sdk, "target", "user", "homebrew", "lib", "crt1.o"))

os.makedirs(os.path.dirname(OUT), exist_ok=True)

cc = [
    clang, "--no-default-config", "--target=x86_64-sie-ps5",
    "-fvisibility-nodllstorageclass=default",
    "-isystem", os.path.join(sdk, "target", "include"),
    "-isystem", os.path.join(sdk, "target", "user", "homebrew", "include"),
    "-fno-stack-protector", "-fno-plt", "-femulated-tls", "-fPIC",
    "-Wall", "-Wextra", "-O2",
    "-I", os.path.join(HERE, "src"),
    "-c", SRC, "-o", OBJ,
]
subprocess.run(cc, check=True)

ld = [
    lld, "-m", "elf_x86_64", "-pie", "-e", "_start",
    "-T", os.path.join(sdk, "ldscripts", "elf_x86_64.x"),
    "--eh-frame-hdr", "-z", "max-page-size=0x4000", "-mllvm", "-emulated-tls",
    "--hash-style=gnu",
    "-L", os.path.join(sdk, "target", "lib"),
    "-L", os.path.join(sdk, "target", "user", "homebrew", "lib"),
    "-o", OUT, crt, OBJ,
    "-lc", "-lkernel_sys", "-lSceLibcInternal", "-lsqlite3", "-lm",
]
subprocess.run(ld, check=True)
print("built", OUT, os.path.getsize(OUT), "bytes")
