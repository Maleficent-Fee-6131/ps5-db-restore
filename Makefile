# Build fpkg_db_restore.elf with LLVM + ps5-payload-dev SDK.
# Usage: make PS5_SDK=/path/to/ps5-payload-sdk [PS5_CRT1=/path/to/crt1.o]

LLVM_BIN ?= /usr/bin
CLANG    ?= $(LLVM_BIN)/clang
LD       ?= $(LLVM_BIN)/ld.lld
PS5_SDK  ?= $(error set PS5_SDK to the ps5-payload-dev sdk root)
PS5_CRT1 ?= $(PS5_SDK)/target/user/homebrew/lib/crt1.o

OUT = dist/fpkg_db_restore.elf
OBJ = dist/fpkg_db_restore.o

CFLAGS = --no-default-config --target=x86_64-sie-ps5 \
  -fvisibility-nodllstorageclass=default \
  -isystem $(PS5_SDK)/target/include \
  -isystem $(PS5_SDK)/target/user/homebrew/include \
  -fno-stack-protector -fno-plt -femulated-tls -fPIC -Wall -Wextra -O2 -Isrc

LDFLAGS = -m elf_x86_64 -pie -e _start -T $(PS5_SDK)/ldscripts/elf_x86_64.x \
  --eh-frame-hdr -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
  -L $(PS5_SDK)/target/lib -L $(PS5_SDK)/target/user/homebrew/lib
LIBS = -lc -lkernel_sys -lSceLibcInternal -lsqlite3 -lm

all: $(OUT)

$(OUT): src/fpkg_db_restore.c src/pkg_reader.h src/mini_json.h
	mkdir -p dist
	$(CLANG) $(CFLAGS) -c src/fpkg_db_restore.c -o $(OBJ)
	$(LD) $(LDFLAGS) -o $(OUT) $(PS5_CRT1) $(OBJ) $(LIBS)
	@ls -l $(OUT)

clean:
	rm -f $(OBJ) $(OUT)

.PHONY: all clean
