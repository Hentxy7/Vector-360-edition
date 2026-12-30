# Build do Vector360 teste1 (default.xex) com o xsdk ja presente no workspace.
# Uso: make            -> runtime/default.xex
#      make host-test  -> valida LZMA+loader no PC contra o Vector.s3e real
# Toolchain completa (com libstdc++, que o link do xsdk pede) e a do Xpotify;
# a de katana-zero-x360/probe-work/xsdk-gcc e so C e nao linka titulo xsdk.
XSDK ?= $(HOME)/workspace/goals/player-de-m-sica-original-para-xbox-360/hidden_files/toolchains/xsdk
TOOLCHAIN ?= $(HOME)/workspace/goals/player-de-m-sica-original-para-xbox-360/hidden_files/toolchains/xsdk-gcc

all: default.xex

$(XSDK)/build/libxsdk.a:
	$(MAKE) -C $(XSDK) -j4 TOOLCHAIN=$(TOOLCHAIN)/bin/powerpc-xsdk-elf- build/libxsdk.a

build/default.xex: main.c lzma_alone.c lzma_alone.h s3e_loader360.c s3e_loader360.h s3e360.c s3e360.h gl360.c gl360.h gl360.vert gl360.frag recomp_support.c recomp_support.h CMakeLists.txt $(XSDK)/build/libxsdk.a
	cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=$(XSDK)/cmake/xsdk.cmake \
		-DXSDK_TOOLCHAIN=$(TOOLCHAIN) -DCMAKE_BUILD_TYPE=RelWithDebInfo
	cmake --build build -j4

default.xex: build/default.xex
	cp build/default.xex default.xex
	ls -l default.xex
	sha256sum default.xex

host-test:
	gcc -O2 -Wall -Wextra -I. host_test/host_check.c lzma_alone.c s3e_loader360.c -o /tmp/vector360_host_check
	/tmp/vector360_host_check ../probe/Vector.s3e

clean:
	rm -rf build default.xex

.PHONY: all host-test clean
