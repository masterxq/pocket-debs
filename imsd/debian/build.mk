# Builds imsd and the unit tests with a plain clang and its libc++ (import std).
# Usage: make -f debian/build.mk SRC=<source> [all|check]; output in the current directory.
# The C++ library is linked statically: its package changes with every LLVM release.

LLVM ?= /usr/lib/llvm-23
SRC ?= ..
CXX := $(LLVM)/bin/clang++
AR := $(LLVM)/bin/llvm-ar
CXXFLAGS ?= -O2
STD := -std=c++26 -stdlib=libc++
MODULES := -fmodule-file=std=std.pcm -fprebuilt-module-path=.
COMPILE = $(CXX) $(STD) $(CPPFLAGS) $(CXXFLAGS)
LINK = $(COMPILE) $(MODULES) $(LDFLAGS) -fuse-ld=lld -static-libstdc++
GIO_CFLAGS := $(filter -I% -D%,$(shell pkg-config --cflags gio-2.0))
GIO_LIBS := $(shell pkg-config --libs gio-2.0)

PARTS := Util Aka Ipsec Qmi Sip Sdp Sms Messages Engine Guard Link Media
TESTS := $(PARTS)
CORE := $(PARTS:%=Imsd-%.o) Imsd.o

all: imsd imsd-epdg $(TESTS:%=test-%) test-Ike

std.pcm:
	$(COMPILE) -Wno-reserved-module-identifier --precompile $(LLVM)/share/libc++/v1/std.cppm -o $@

I%.pcm: $(SRC)/interfaces/I%.cppm std.pcm
	$(COMPILE) $(GIO_CFLAGS) $(MODULES) --precompile $< -o $@

# The units a module imports have to be there before it.
Imsd-Aka.pcm Imsd-Ipsec.pcm Imsd-Qmi.pcm: Imsd-Util.pcm
Imsd-Link.pcm: Imsd-Util.pcm Imsd-Aka.pcm
Imsd-Media.pcm: Imsd-Util.pcm Imsd-Sdp.pcm Imsd-Link.pcm
Imsd-Messages.pcm: Imsd-Util.pcm Imsd-Aka.pcm Imsd-Ipsec.pcm Imsd-Sip.pcm
Imsd-Engine.pcm: Imsd-Util.pcm Imsd-Sip.pcm Imsd-Sdp.pcm Imsd-Sms.pcm Imsd-Messages.pcm
Imsd.pcm: $(PARTS:%=Imsd-%.pcm)
ImsdHost.pcm ImsdXfrm.pcm: Imsd.pcm
ImsdIke.pcm: std.pcm

%.o: %.pcm
	$(CXX) $(MODULES) $(filter-out -D% -I%,$(CXXFLAGS)) -Wno-unused-command-line-argument -c $< -o $@

libimsd-core.a: std.o $(CORE)
	rm -f $@
	$(AR) rcs $@ $^

imsd: $(SRC)/implementations/main.cpp ImsdBus.o ImsdHost.o ImsdXfrm.o libimsd-core.a
	$(LINK) $(GIO_CFLAGS) $^ $(GIO_LIBS) -o $@

test-%: $(SRC)/tests/%/main.cpp libimsd-core.a
	$(LINK) $^ -o $@

# libcrypto is a library of the system: security updates of it have to reach the tunnel.
imsd-epdg: $(SRC)/implementations/epdg.cpp ImsdIke.o ImsdXfrm.o libimsd-core.a
	$(LINK) $^ -lcrypto -o $@

test-Ike: $(SRC)/tests/Ike/main.cpp ImsdIke.o libimsd-core.a
	$(LINK) $^ -lcrypto -o $@

check: $(TESTS:%=test-%) test-Ike
	@for t in $^; do ./$$t || exit 1; done

.SECONDARY:
.PHONY: all check
