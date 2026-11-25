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

PPC_BINS  := build/ppc/smoke build/ppc/cpubench build/ppc/glbench build/ppc/netbench build/ppc/client build/ppc/inputsynth build/ppc/winlist build/ppc/jpegbench build/ppc/rectbench build/ppc/gammaq
HOST_BINS := build/host/netbench build/host/G4Bridge.app build/host/G4BridgeMenu.app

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
build/ppc/client: client/client.c client/alert.h proto/bridge_proto.h build/ppc/lz4.o build/ljt/libturbojpeg.a | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -Iproto -Ithird_party/libjpeg-turbo/src -Ibuild/ljt -o $@ $< build/ppc/lz4.o build/ljt/libturbojpeg.a \
	  -framework OpenGL -framework ApplicationServices -framework AudioToolbox -framework AudioUnit -framework CoreServices -framework Carbon -framework CoreAudio

# libjpeg-turbo for the iMac (AltiVec SIMD), built with CMake: third_party/libjpeg-turbo
LJT := build/ljt
$(LJT)/libturbojpeg.a: third_party/libjpeg-turbo/src/jdcolor.c third_party/libjpeg-turbo/src/jdmerge.c | build/ppc
	cmake -S third_party/libjpeg-turbo -B $(LJT) -DCMAKE_TOOLCHAIN_FILE=$(CURDIR)/toolchain/ppc-darwin9.cmake \
	  -DENABLE_SHARED=OFF -DWITH_TOOLS=OFF -DWITH_TESTS=OFF -DCMAKE_BUILD_TYPE=Release \
	  -DG4_EXTRA_CFLAGS=-DG4BRIDGE_NATIVE_RGB565 >/dev/null   # see third_party/libjpeg-turbo/G4BRIDGE-PATCHES.md
	cmake --build $(LJT) -j8 >/dev/null

build/ppc/jpegbench: bench/jpegbench.c $(LJT)/libturbojpeg.a | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -Ithird_party/libjpeg-turbo/src -I$(LJT) -o $@ $< $(LJT)/libturbojpeg.a -framework ApplicationServices

build/ppc/gammaq: bench/gammaq.c | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $< -framework ApplicationServices

build/ppc/rectbench: bench/rectbench.c | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $< -framework OpenGL -framework ApplicationServices

build/ppc/winlist: bench/winlist.c | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $< -framework ApplicationServices

build/ppc/inputsynth: bench/inputsynth.c | build/ppc
	$(PPC_CC) $(PPC_CFLAGS) -o $@ $< -framework ApplicationServices

build/host/lz4.o: third_party/lz4/lz4.c | build/host
	$(HOST_CC) -O3 -c -o $@ $<

# The host is a small app bundle so macOS asks for Local Network access for G4Bridge
# alone (not for everything run from this terminal). It is signed with the self-signed
# "G4Bridge Local Signing" certificate in the login keychain (tools/make-signing-cert.sh),
# which gives it a stable identity so the Local Network approval survives rebuilds.
# Ad-hoc signatures change with every build, and macOS can forget the approval.
SIGN_ID := $(shell security find-identity -p codesigning 2>/dev/null | awk '/"G4Bridge Local Signing"/ {print $$2; exit}')
build/host/aa.o: host/aa.c host/aa.h | build/host
	$(HOST_CC) -O3 -Wall -c -o $@ $<

build/host/capture.o: host/capture.m host/capture.h host/aa.h | build/host
	$(HOST_CC) -fobjc-arc -O2 -Wall -Iproto -c -o $@ $<

build/host/audiotap.o: host/audiotap.m host/audiotap.h | build/host
	$(HOST_CC) -fobjc-arc -O2 -Wall -c -o $@ $<

build/host/jpeg.o: host/jpeg.m host/jpeg.h | build/host
	$(HOST_CC) -fobjc-arc -O2 -Wall -c -o $@ $<

build/host/G4Bridge.app: host/host.c host/capture.h host/aa.h host/jpeg.h host/audiotap.h proto/bridge_proto.h host/bundle/Info.plist build/host/lz4.o build/host/capture.o build/host/aa.o build/host/jpeg.o build/host/audiotap.o bench/data/code.argb bench/data/photo.argb | build/host
	rm -rf $@ && mkdir -p $@/Contents/MacOS $@/Contents/Resources
	cp host/bundle/Info.plist $@/Contents/
	$(HOST_CC) $(HOST_CFLAGS) -Iproto -Ithird_party/lz4 -Ihost -o $@/Contents/MacOS/G4Bridge $< build/host/lz4.o build/host/capture.o build/host/aa.o build/host/jpeg.o build/host/audiotap.o -framework ImageIO -framework Accelerate -framework CoreAudio -framework AudioToolbox \
	  -framework ApplicationServices -framework CoreText -framework AppKit -framework ScreenCaptureKit \
	  -framework CoreMedia -framework CoreVideo -framework QuartzCore -framework Foundation
	cp bench/data/code.argb bench/data/photo.argb $@/Contents/Resources/
	codesign --force --sign $(if $(SIGN_ID),$(SIGN_ID),-) --identifier local.g4bridge.host $@
	@test -n "$(SIGN_ID)" || echo "warning: ad-hoc signed; run tools/make-signing-cert.sh for a stable identity"

# Menu-bar app: start/stop the bridge, status, video mode, dashboard (runs tools/run-screen.sh).
build/host/G4BridgeMenu.app: host/menubar.m host/bundle/MenuInfo.plist | build/host
	rm -rf $@ && mkdir -p $@/Contents/MacOS
	cp host/bundle/MenuInfo.plist $@/Contents/Info.plist
	$(HOST_CC) -fobjc-arc -O2 -Wall -DREPO_DIR='"$(CURDIR)"' -o $@/Contents/MacOS/G4BridgeMenu $< -framework Cocoa
	codesign --force --sign $(if $(SIGN_ID),$(SIGN_ID),-) --identifier local.g4bridge.menu $@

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
