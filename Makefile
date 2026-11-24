# iMac G4 display bridge: cross-build on this Mac, deploy and run on the iMac.
#   make            build everything (ppc + host)
#   make deploy     copy ppc binaries + bench data to imac:bridge/
#   make cpu|gl|net run a benchmark on the iMac (net also runs the host side)

PPC_CC  := toolchain/prefix/bin/powerpc-apple-darwin9-gcc
PPC_CFLAGS := -std=gnu99 -O2 -mcpu=7450 -maltivec -mmacosx-version-min=10.5 -static-libgcc \
              -Wall -Wno-unused-function -Ithird_party/lz4 -Ibench
HOST_CC := clang
HOST_CFLAGS := -std=gnu99 -O2 -Wall -Wno-unused-function -Ibench

IMAC    := imac
REMOTE  := bridge

PPC_BINS  := build/ppc/smoke build/ppc/cpubench build/ppc/glbench build/ppc/netbench build/ppc/client
HOST_BINS := build/host/netbench build/host/G4Bridge.app

all: $(PPC_BINS) $(HOST_BINS)

build/ppc build/host:
	mkdir -p $@

build/ppc/lz4.o: third_party/lz4/lz4.c | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -O3 -c -o $@ $<

build/ppc/smoke: bench/smoke.c | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $< -framework OpenGL -framework ApplicationServices

build/ppc/cpubench: bench/cpubench.c bench/common.h build/ppc/lz4.o | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $< build/ppc/lz4.o

build/ppc/glbench: bench/glbench.c bench/common.h | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $< -framework OpenGL -framework ApplicationServices

build/ppc/netbench: bench/netbench.c bench/common.h | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $<

# ---- Milestone 1: client (iMac) and host (Mac) ----
build/ppc/client: client/client.c proto/bridge_proto.h build/ppc/lz4.o | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -Iproto -o $@ $< build/ppc/lz4.o -framework OpenGL -framework ApplicationServices

build/host/lz4.o: third_party/lz4/lz4.c | build/host
	$(HOST_CC) -O3 -c -o $@ $<

# The host is a small app bundle so macOS asks for Local Network access for G4Bridge
# alone (not for everything run from this terminal). Ad-hoc signed.
build/host/G4Bridge.app: host/host.c proto/bridge_proto.h host/bundle/Info.plist build/host/lz4.o bench/data/code.argb bench/data/photo.argb | build/host
	rm -rf $@ && mkdir -p $@/Contents/MacOS $@/Contents/Resources
	cp host/bundle/Info.plist $@/Contents/
	$(HOST_CC) $(HOST_CFLAGS) -Iproto -Ithird_party/lz4 -o $@/Contents/MacOS/G4Bridge $< build/host/lz4.o
	cp bench/data/code.argb bench/data/photo.argb $@/Contents/Resources/
	codesign --force --sign - --identifier local.g4bridge.host $@

build/host/netbench: bench/netbench.c bench/common.h | build/host
	$(HOST_CC) $(HOST_CFLAGS) -o $@ $<

deploy: $(PPC_BINS)
	ssh $(IMAC) 'mkdir -p $(REMOTE)/data'
	rsync -t $(PPC_BINS) $(IMAC):$(REMOTE)/
	rsync -t bench/data/code.argb bench/data/photo.argb $(IMAC):$(REMOTE)/data/

cpu: deploy
	ssh $(IMAC) 'cd $(REMOTE) && ./cpubench data'

gl: deploy
	ssh $(IMAC) 'cd $(REMOTE) && ./glbench data'

net: deploy build/host/netbench
	tools/netbench.sh

# make m1 DEMO=ui|static|video SECS=20
DEMO ?= ui
SECS ?= 20
m1: deploy build/host/G4Bridge.app
	tools/run-m1.sh $(DEMO) $(SECS)

clean:
	rm -rf build

.PHONY: all deploy cpu gl net m1 clean
