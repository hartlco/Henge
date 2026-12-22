# Light build: one clang call per file, no parallel jobs needed.
CC = clang
CFLAGS = -std=c11 -Wall -Wextra -O3 -g -Icore -Ihost -Idevices
B = build

CORE = $(B)/classify.o $(B)/operands.o $(B)/translate.o $(B)/dispatch.o $(B)/mmu.o $(B)/memop.o \
       $(B)/exception.o $(B)/sysreg.o $(B)/machine.o $(B)/scroll_trace.o $(B)/native_calls.o
HOST = $(B)/jit_region.o $(B)/enter.o $(B)/disk.o $(B)/csr.o $(B)/legacy_vmm.o $(B)/legacy_vmm_policy.o
DEV = $(B)/pvg_lite.o $(B)/pvg_metal.o $(B)/wayland_metal.o $(B)/arch_video.o $(B)/pvg_hash.o $(B)/platform.o $(B)/serial.o $(B)/gicv3.o $(B)/timer.o $(B)/pl011.o $(B)/pl031.o $(B)/cfg.o $(B)/bdif.o $(B)/pcie.o \
      $(B)/virtio.o $(B)/virtio_blk.o $(B)/virtio_net.o $(B)/virtio_input.o $(B)/virtio_snd.o $(B)/virtio_usb.o $(B)/virtio_balloon.o $(B)/virtio_vt.o $(B)/vt_bench.o $(B)/vt_api.o $(B)/vt_host.o $(B)/vt_encoder.o $(B)/vt_direct.o $(B)/virtio_fs.o $(B)/virtio_power.o $(B)/xhci.o $(B)/vmapple.o $(B)/aes.o $(B)/pl061.o $(B)/metallib.o
DEV += $(B)/arch_link.o $(B)/arch_fdt.o
ENGINE = $(CORE) $(HOST)
VIDEO_LIBS = -framework VideoToolbox -framework CoreVideo -framework CoreMedia
METAL_LIBS = $(VIDEO_LIBS) -framework Foundation -framework QuartzCore -framework Metal -framework IOSurface -framework CoreGraphics -framework ImageIO -framework Vision -framework UniformTypeIdentifiers

# No downloads or extra linked frameworks for a Mac-only build. The guest
# builder installs this marker with the Omarchy display overlay.
HENGE_VULKAN ?= $(if $(wildcard build/omarchy/payload/graphics-v1),1,0)
VK_SRC = tools/arch/vulkan
VK_BUILD = build/arch-gpu
MVK_MAC = $(VK_BUILD)/native-macos/MoltenVK/MoltenVK
MVK_IOS = $(VK_BUILD)/native-ios/MoltenVK/MoltenVK
MVK_SIM = $(VK_BUILD)/native-simulator/MoltenVK/MoltenVK
MVK_MAC_LIB = $(MVK_MAC)/static/MoltenVK.xcframework/macos-arm64_x86_64/libMoltenVK.a
MVK_IOS_LIB = $(MVK_IOS)/static/MoltenVK.xcframework/ios-arm64/libMoltenVK.a
MVK_SIM_LIB = $(MVK_SIM)/static/MoltenVK.xcframework/ios-arm64_x86_64-simulator/libMoltenVK.a
VK_HEADERS = $(VK_SRC)/codec.h $(VK_SRC)/protocol.h devices/arch_vulkan.h devices/wayland_metal.h tools/arch/metal-wire.h
VK_GENERATED = $(VK_BUILD)/generated/.registry
VK_FLAGS = -I$(VK_BUILD)/generated -I$(VK_SRC)
ifeq ($(HENGE_VULKAN),1)
CFLAGS += -DHENGE_VULKAN
DEV += $(B)/arch_vulkan.o
VK_LIBS = $(MVK_MAC_LIB) -framework AppKit -framework IOKit -lc++
METAL_LIBS += $(VK_LIBS)
endif

TESTS = $(B)/test_classify $(B)/test_jit_region $(B)/test_operands $(B)/test_jit $(B)/test_mem $(B)/test_stream $(B)/test_native_calls \
        $(B)/test_mmu $(B)/test_exc $(B)/test_devices $(B)/test_dt_fixup $(B)/test_csr $(B)/test_shutdown $(B)/test_guest_clock $(B)/test_net_wait $(B)/test_share $(B)/test_preview \
        $(B)/test_vt_encoder $(B)/test_vt_host $(B)/test_pvg_hash $(B)/test_platform $(B)/test_serial $(B)/test_legacy_vmm \
        $(B)/test_guest_sleep $(B)/test_guest_assertions $(B)/test_saved_session $(B)/test_app_switch $(B)/test_session_start \
        $(B)/test_hvsparse $(B)/test_machine_files $(B)/test_photo_export $(B)/test_session_memory $(B)/test_arch_display \
        $(B)/test_arch_resources

all: $(TESTS) $(B)/hengevm $(B)/hengevm-ref $(B)/hvsparse

$(VK_GENERATED): $(VK_SRC)/generate.py $(VK_SRC)/protocol.h $(VK_SRC)/codec.h $(VK_SRC)/deps.sh
	bash $(VK_SRC)/deps.sh registry
	touch $@
$(MVK_MAC_LIB): $(VK_SRC)/deps.sh
	bash $(VK_SRC)/deps.sh macos
	touch $@
$(MVK_IOS_LIB): $(VK_SRC)/deps.sh
	bash $(VK_SRC)/deps.sh ios
	touch $@
$(MVK_SIM_LIB): $(VK_SRC)/deps.sh
	bash $(VK_SRC)/deps.sh simulator
	touch $@
$(B)/arch_vulkan.o: devices/arch_vulkan.m $(VK_HEADERS) $(VK_GENERATED) $(MVK_MAC_LIB) | $(B)
	$(CC) $(CFLAGS) $(VK_FLAGS) -I$(MVK_MAC)/include -fobjc-arc -c $< -o $@

# Explicit hardware test. Requires an Apple Silicon Mac with Metal.
$(B)/test_arch_vulkan: tests/test_arch_vulkan.c $(B)/arch_vulkan.o $(B)/wayland_metal.o
	$(CC) $(CFLAGS) $(VK_FLAGS) -I$(MVK_MAC)/include $^ $(MVK_MAC_LIB) -lc++ \
	    -framework Metal -framework IOSurface -framework IOKit -framework CoreGraphics \
	    -framework AppKit -framework QuartzCore -framework Foundation -o $@
test-arch-vulkan: $(B)/test_arch_vulkan
	$(B)/test_arch_vulkan
.PHONY: test-arch-vulkan

# Test the iOS Metal implementation separately, including the simulator's
# restrictions on linear textures. This target never builds a guest image.
SIMULATOR_UDID ?= booted
$(VK_BUILD)/test_arch_vulkan_sim: tests/test_arch_vulkan.c devices/arch_vulkan.m devices/wayland_metal.m $(VK_HEADERS) $(VK_GENERATED) $(MVK_SIM_LIB)
	xcrun --sdk iphonesimulator clang -target arm64-apple-ios17.0-simulator -Icore -Idevices -Ihost \
	    -O2 -Wall -Wextra -fobjc-arc $(VK_FLAGS) -I$(MVK_SIM)/include $(filter %.c %.m,$^) \
	    $(MVK_SIM_LIB) -lc++ -framework Metal -framework IOSurface -framework UIKit \
	    -framework CoreGraphics -framework QuartzCore -framework Foundation -o $@
	codesign --force -s - $@
test-arch-vulkan-simulator: $(VK_BUILD)/test_arch_vulkan_sim
	xcrun simctl spawn "$(SIMULATOR_UDID)" "$(abspath $<)"
.PHONY: test-arch-vulkan-simulator

# Mac-only test tool: the same machine with the CPU on Hypervisor.framework, for comparing runs.
$(B)/hengevm-ref: host/hvf_ref.c host/hvf_ref.entitlements $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) host/hvf_ref.c $(ENGINE) $(DEV) -framework Hypervisor $(METAL_LIBS) -lz -o $@
	codesign -s - -f --entitlements host/hvf_ref.entitlements $@

# Mac-only graphics device (ParavirtualizedGraphics.framework, as QEMU uses it).
# Built for an older deployment target: the framework's memory callbacks are
# marked obsolete in macOS 27 without a documented replacement.
$(B)/pvg_hash.o: devices/pvg_hash.c devices/pvg_hash.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/vt_direct.o: devices/vt_direct.m devices/*.h | $(B)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
$(B)/arch_link.o: tools/arch/helper-wire.h
$(B)/test_wayland_metal: tests/test_wayland_metal.c $(B)/wayland_metal.o
	$(CC) $(CFLAGS) $^ -framework Foundation -framework QuartzCore -framework Metal -o $@
$(B)/test_arch_video: tests/test_arch_video.c $(B)/arch_video.o
	$(CC) $(CFLAGS) $^ -framework Foundation -framework Metal -framework IOSurface $(VIDEO_LIBS) -o $@
$(B)/wayland_metal.o: devices/wayland_metal.m devices/wayland_metal.h tools/arch/metal-wire.h | $(B)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
$(B)/arch_video.o: devices/arch_video.m devices/arch_video.h devices/vt_hardware.h tools/arch/video-wire.h | $(B)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
$(B)/pvg_metal.o: devices/pvg_metal.m devices/*.h core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -fobjc-arc -Wno-unused-parameter -Wno-deprecated-declarations -c $< -o $@
$(B)/pvg_mac.o: devices/pvg_mac.m devices/*.h core/*.h host/*.h | $(B)
	$(CC) -fobjc-arc -O3 -g -Wall -mmacosx-version-min=15.2 -Icore -Ihost -Idevices -c $< -o $@

# User-mode NAT for the NIC: Homebrew's libslirp (brew install libslirp).
SLIRP_CFLAGS = $(shell pkg-config --cflags slirp)
SLIRP_LIBS = $(shell pkg-config --libs slirp)
$(B)/net_slirp.o: host/net_slirp.c host/*.h devices/*.h core/*.h | $(B)
	$(CC) $(CFLAGS) $(SLIRP_CFLAGS) -c $< -o $@
$(B)/dns_proxy.o: host/dns_proxy.c host/dns_proxy.h core/machine.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/guest_clock.o: host/guest_clock.c host/*.h core/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

RB = $(B)/restore
RESTORE_PKGS = libplist-2.0 libusbmuxd-2.0 libimobiledevice-1.0 libimobiledevice-glue-1.0 libtatsu-1.0 libzip libcurl
RESTORE_CFLAGS = -O3 -w -DHAVE_CONFIG_H -Ithird_party/restore_config -Ithird_party -Ithird_party/libusb-1.0 \
                 -Ithird_party/libirecovery/include $(shell pkg-config --cflags $(RESTORE_PKGS) 2>/dev/null)
RESTORE_LIBS = $(shell pkg-config --libs $(RESTORE_PKGS) 2>/dev/null) -lz
IRECV_SRC = third_party/libirecovery/src/libirecovery.c
MUXD_SRC = $(wildcard third_party/usbmuxd/src/*.c)
IDR_SRC = $(wildcard third_party/idevicerestore/src/*.c)
RESTORE_OBJ = $(patsubst third_party/%.c,$(RB)/%.o,$(IRECV_SRC) $(MUXD_SRC) $(IDR_SRC))

# The helper that runs inside macOS on a virtual Mac (share.c serves it to the guest).
$(B)/henge-agent: tools/henge-agent.m
	@mkdir -p $(B)
	env -u SDKROOT -u IPHONEOS_DEPLOYMENT_TARGET xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=12.0 -fobjc-arc -Wall -Wextra -O3 -framework AppKit $< -o $@
	codesign -f -s - $@

# Compressed in the app: tools that sign an IPA would try to sign a bare Mach-O too.
$(B)/henge-agent.gz: $(B)/henge-agent
	gzip -9 -n -c $< > $@

# Henge Helper, the menu bar app inside macOS (tools/henge-helper.m), as share.c serves it: Henge Helper.app in a
# .tar.gz, ad hoc signed. Its version is a hash of its sources, so any change reaches each Mac (it updates itself).
PREVIEW_LIBS = -framework Foundation -framework ImageIO -framework Vision -framework CoreGraphics -framework UniformTypeIdentifiers
HELPER_SRC = tools/henge-helper.m tools/guest-preview.m tools/guest-preview.h tools/guest-request.h host/preview.m host/preview.h host/share.h tools/guest-photo-disk.h tools/guest-sleep.h tools/henge-helper-Info.plist tools/guest-quiet-mac.sh tools/check-services.sh
HELPER_VERSION = 1.$(shell cat $(HELPER_SRC) | shasum | cut -c1-8)
$(B)/henge-helper.tar.gz: $(HELPER_SRC)
	@rm -rf $(B)/helper && mkdir -p "$(B)/helper/Henge Helper.app/Contents/MacOS" "$(B)/helper/Henge Helper.app/Contents/Resources"
	env -u SDKROOT -u IPHONEOS_DEPLOYMENT_TARGET xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=13.0 -fobjc-arc -Wall -Wextra -O2 \
		-DHENGE_HELPER_VERSION='"$(HELPER_VERSION)"' -framework AppKit -framework IOKit $(PREVIEW_LIBS) -Ihost tools/henge-helper.m tools/guest-preview.m host/preview.m -o "$(B)/helper/Henge Helper.app/Contents/MacOS/Henge Helper"
	sed 's/@VERSION@/$(HELPER_VERSION)/g' tools/henge-helper-Info.plist > "$(B)/helper/Henge Helper.app/Contents/Info.plist"
	cp tools/guest-quiet-mac.sh "$(B)/helper/Henge Helper.app/Contents/Resources/quiet-mac.sh"
	cp tools/check-services.sh "$(B)/helper/Henge Helper.app/Contents/Resources/check-services.sh"
	codesign -f -s - "$(B)/helper/Henge Helper.app"
	COPYFILE_DISABLE=1 tar -czf $@ --uid 0 --gid 0 -C $(B)/helper "Henge Helper.app"
	printf '%s' "$(HELPER_VERSION)" > $(B)/henge-helper.version

$(B)/kwindow_probe.o: host/kwindow_probe.c host/kwindow_probe.h
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/preview.o: host/preview.m host/preview.h | $(B)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@

$(B)/share.o: host/share.c host/share.h host/preview.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/hengevm: host/main.c $(ENGINE) $(DEV) $(B)/pvg_mac.o $(B)/net_slirp.o $(B)/net_wait.o $(B)/dns_proxy.o $(B)/guest_clock.o $(B)/share.o $(B)/preview.o $(B)/kwindow_probe.o $(B)/audio_mac.o $(B)/vm.o $(B)/snapshot.o $(B)/dt_fixup.o $(B)/usb_host.o $(B)/mac-restore/libhengerestore.a
	$(CC) $(CFLAGS) host/main.c $(ENGINE) $(DEV) $(B)/pvg_mac.o $(B)/net_slirp.o $(B)/net_wait.o $(B)/dns_proxy.o $(B)/guest_clock.o $(B)/share.o $(B)/preview.o $(B)/kwindow_probe.o $(B)/audio_mac.o $(B)/vm.o $(B)/snapshot.o $(B)/dt_fixup.o $(B)/usb_host.o $(B)/mac-restore/libhengerestore.a -lz -lcompression -framework Foundation -framework CFNetwork -framework Security -framework SystemConfiguration -framework IOKit $(SLIRP_LIBS) -framework AudioToolbox -framework ParavirtualizedGraphics -framework Metal -framework IOSurface \
	    -framework Foundation -framework CoreGraphics -framework ImageIO -framework Vision -framework UniformTypeIdentifiers -framework CoreFoundation \
	    -framework AppKit -framework QuartzCore $(VIDEO_LIBS) $(VK_LIBS) -o $@

# mmu.c: no SIMD (hv_tlb_refill runs with the guest's SIMD registers live).
$(B)/mmu.o: core/mmu.c core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -mgeneral-regs-only -c $< -o $@
$(B)/%.o: core/%.c core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/%.o: host/%.c host/*.h core/*.h devices/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/enter.o: host/enter.S core/chain_layout.h
$(B)/%.o: host/%.S | $(B)
	$(CC) -c $< -o $@
$(B)/%.o: devices/%.c devices/*.h core/*.h host/*.h | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/test_classify: tests/test_classify.c tests/classify_cases.s $(B)/classify.o
	$(CC) $(CFLAGS) $^ -o $@
$(B)/test_jit_region: tests/test_jit_region.c $(B)/jit_region.o
	$(CC) $(CFLAGS) $^ -o $@
$(B)/test_operands: tests/test_operands.c tests/operand_cases.s $(B)/operands.o
	$(CC) $(CFLAGS) $^ -o $@
$(B)/test_mmu: tests/test_mmu.c $(ENGINE)
	$(CC) $(CFLAGS) tests/test_mmu.c $(ENGINE) -lz -o $@

# Interpose only in this test to change guest mappings while host zlib runs.
$(B)/test_native_calls: tests/test_native_calls.c core/native_calls.c $(filter-out $(B)/native_calls.o,$(ENGINE))
	$(CC) $(CFLAGS) -Duncompress=test_uncompress -c core/native_calls.c -o $(B)/native_calls_test.o
	$(CC) $(CFLAGS) $< $(B)/native_calls_test.o $(filter %.o,$^) -lz -o $@

$(B)/test_shutdown: tests/test_shutdown.c $(ENGINE)
	$(CC) $(CFLAGS) $^ -lz -o $@

# Native app lifecycle with real devices and networking; no restore assets.
$(B)/test_dns_lifecycle: tests/test_dns_lifecycle.c $(B)/dns_proxy.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_guest_clock: tests/test_guest_clock.c $(ENGINE) $(B)/guest_clock.o $(B)/dns_proxy.o
	$(CC) $(CFLAGS) $^ -lz -o $@

$(B)/test_net_wait: tests/test_net_wait.c $(B)/net_wait.o
	$(CC) $(CFLAGS) $^ -o $@

$(B)/test_share: tests/test_share.c $(B)/share.o $(B)/preview.o
	$(CC) $(CFLAGS) $^ $(PREVIEW_LIBS) -o $@

$(B)/test_vt_encoder: tests/test_vt_encoder.c $(B)/vt_encoder.o
	$(CC) $(CFLAGS) $^ -framework CoreFoundation -o $@

# A decoded picture into the Mac's surface: every plane is checked before any is copied.
$(B)/test_vt_host: tests/test_vt_host.c devices/vt_api.c | $(B)
	$(CC) $(CFLAGS) -Itests tests/test_vt_host.c devices/vt_api.c -framework CoreVideo -framework CoreFoundation -framework IOSurface -o $@

# Separate hardware test: both H.264 and HEVC encoders are required.
$(B)/test_vt_direct: tests/test_vt_direct.m $(B)/vt_encoder.o $(B)/vt_direct.o
	$(CC) $(CFLAGS) -fobjc-arc $^ $(VIDEO_LIBS) -framework Foundation -framework IOSurface -o $@

$(B)/test_preview: tests/test_preview.m $(B)/preview.o
	$(CC) $(CFLAGS) -fobjc-arc $^ $(PREVIEW_LIBS) -o $@

# Opens real windows. Run separately in a graphical Mac session.
$(B)/test_guest_previews: tests/test_guest_previews.m tools/guest-preview.m tools/guest-preview.h tools/guest-request.h host/preview.m host/preview.h | $(B)
	$(CC) $(CFLAGS) -mmacosx-version-min=13.0 -Itools -fobjc-arc $(filter %.m,$^) $(PREVIEW_LIBS) -framework AppKit -o $@
	codesign -f -s - $@

$(B)/test_guest_sleep: ios/Henge/GuestSleep.swift tests/test_guest_sleep.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_machine_files: ios/Henge/MachineFiles.swift tests/test_machine_files.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_photo_export: ios/Henge/PhotoExportBatch.swift ios/Henge/ExportJob.swift tests/test_photo_export.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_app_switch: ios/Henge/AppSwitch.swift tests/test_app_switch.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_session_start: ios/Henge/SessionStart.swift tests/test_session_start.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_session_memory: ios/Henge/SessionMemory.swift tests/test_session_memory.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_saved_session: ios/Henge/SavedSession.swift tests/test_saved_session.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_guest_assertions: tests/test_guest_assertions.m tools/guest-sleep.h | $(B)
	$(CC) -fobjc-arc -framework Foundation -framework IOKit $< -o $@

$(B)/test_vm_lifecycle: tests/test_vm_lifecycle.c ios/Henge/Native/henge-vm.c $(ENGINE) $(DEV) $(B)/vm.o $(B)/dt_fixup.o $(B)/snapshot.o $(B)/audio_mac.o $(B)/net_slirp.o $(B)/net_wait.o $(B)/dns_proxy.o $(B)/guest_clock.o $(B)/share.o $(B)/preview.o $(B)/usb_host.o
	$(CC) $(CFLAGS) -Iios/Henge/Native $^ $(SLIRP_LIBS) $(METAL_LIBS) -framework AudioToolbox -lcompression -lz -o $@

test-vm-lifecycle: $(B)/test_vm_lifecycle
	$(B)/test_vm_lifecycle
.PHONY: test-vm-lifecycle

$(B)/test_pvg_lifecycle: tests/test_pvg_lifecycle.m $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) -fobjc-arc $^ $(METAL_LIBS) -lz -o $@

# Saved Metal pipelines across sessions (needs a GPU, so not in TESTS): make build/test_pvg_archive && build/test_pvg_archive
$(B)/test_pvg_archive: tests/test_pvg_archive.m $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) -fobjc-arc $^ $(METAL_LIBS) -lz -o $@

$(B)/test_hvsparse: tests/test_hvsparse.c host/hvsparse.c host/hvsparse.h | $(B)
	$(CC) $(CFLAGS) -Dlseek=test_sparse_seek -c host/hvsparse.c -o $(B)/sparse_test.o
	$(CC) $(CFLAGS) $< $(B)/sparse_test.o -lz -lcompression -o $@

$(B)/hvsparse: tools/hvsparse_main.c host/hvsparse.c host/hvsparse.h | $(B)
	$(CC) $(CFLAGS) tools/hvsparse_main.c host/hvsparse.c -lz -lcompression -o $@

# Block-level tests: test_X.c plus X_programs.S, run natively and through the JIT.
$(B)/test_devices: tests/test_devices.c tests/devices_programs.S tests/harness.S tests/harness.h $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) -Itests tests/test_devices.c tests/devices_programs.S tests/harness.S $(ENGINE) $(DEV) $(METAL_LIBS) -lz -o $@
# The device-tree identity rewrite, on crafted blobs (no machine needed).
$(B)/test_pvg_hash: tests/test_pvg_hash.c $(B)/pvg_hash.o | $(B)
	$(CC) $(CFLAGS) tests/test_pvg_hash.c $(B)/pvg_hash.o -o $@
$(B)/test_dt_fixup: tests/test_dt_fixup.c host/dt_fixup.c host/dt_fixup.h devices/platform.c devices/platform.h devices/serial.c devices/serial.h | $(B)
	$(CC) $(CFLAGS) tests/test_dt_fixup.c host/dt_fixup.c devices/platform.c devices/serial.c -o $@
$(B)/test_csr: tests/test_csr.c host/csr.c host/csr.h | $(B)
	$(CC) $(CFLAGS) tests/test_csr.c host/csr.c -o $@

$(B)/test_platform: tests/test_platform.c devices/platform.c devices/platform.h devices/serial.c devices/serial.h | $(B)
	$(CC) $(CFLAGS) tests/test_platform.c devices/platform.c devices/serial.c -o $@

$(B)/test_serial: tests/test_serial.c devices/serial.c devices/serial.h | $(B)
	$(CC) $(CFLAGS) tests/test_serial.c devices/serial.c -o $@

$(B)/test_legacy_vmm: tests/test_legacy_vmm.c host/legacy_vmm.h $(ENGINE) | $(B)
	$(CC) $(CFLAGS) tests/test_legacy_vmm.c $(ENGINE) -lz -o $@
$(B)/test_%: tests/test_%.c tests/%_programs.S tests/harness.S tests/harness.h $(ENGINE)
	$(CC) $(CFLAGS) -Itests tests/test_$*.c tests/$*_programs.S tests/harness.S $(ENGINE) -lz -o $@

# Standalone client for measuring the translator inside a macOS guest.
$(B)/bench_stream: tests/bench_stream.c | $(B)
	$(CC) $(CFLAGS) -arch arm64 -mmacosx-version-min=13 -fno-builtin-memcpy $< -framework Accelerate -lz -o $@

$(B)/bench_native_calls: tests/bench_native_calls.c | $(B)
	$(CC) $(CFLAGS) -arch arm64 -mmacosx-version-min=13 $< -lz -o $@

$(B)/bench_zstream: tests/bench_zstream.c | $(B)
	$(CC) $(CFLAGS) -arch arm64 -mmacosx-version-min=13 $< -lz -o $@

$(B)/bench_daily: tests/bench_daily.m | $(B)
	$(CC) -Wall -Wextra -O2 -arch arm64 -mmacosx-version-min=13 -fobjc-arc $< -o $@ \
	    -framework AppKit -framework ImageIO -framework PDFKit -framework WebKit -framework Accelerate

$(B)/bench_jpeg: tests/bench_jpeg.m | $(B)
	$(CC) -Wall -Wextra -O2 -arch arm64 -mmacosx-version-min=13 -fobjc-arc $< -o $@ \
	    -framework Foundation -framework ImageIO -framework CoreGraphics -framework Accelerate

$(B)/bench_frameworks: tests/bench_frameworks.m | $(B)
	$(CC) -Wall -Wextra -O2 -arch arm64 -mmacosx-version-min=13 -fobjc-arc $< -o $@ \
	    -framework AppKit -framework ImageIO -framework Accelerate -framework CoreML -framework Vision -lz

$(B)/bench_small_calls: tests/bench_small_calls.c | $(B)
	$(CC) $(CFLAGS) -arch arm64 -mmacosx-version-min=13 $< -o $@ -framework Accelerate

$(B)/bench_vimage_rows: tests/bench_vimage_rows.c | $(B)
	$(CC) $(CFLAGS) -arch arm64 -mmacosx-version-min=13 $< -o $@ \
	    -framework Accelerate -framework CoreGraphics -framework CoreFoundation

test: all
	@ulimit -s 65520; for t in $(TESTS); do echo "== $$t"; $$t || exit 1; done # a test keeps a whole HvCpu (2 MB of TLB and more) on its stack

$(B):
	mkdir -p $(B)

clean:
	rm -rf $(B)

.PHONY: all test clean

# ---- iOS: the engine as a static library for the Henge app (ios/) ----
# make ios-lib -> build/ios/libhengevm.a. Networking links the arm64 iOS builds
# of libslirp and glib from Husk's sysroot (scripts there make them); see ios/README.md.
IOS_SDK = $(shell xcrun --sdk iphoneos --show-sdk-path)
IOS_CC = xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0 -isysroot $(IOS_SDK)
# ios/deps/include/slirp first when it holds libslirp's headers (they are all the engine takes from there).
IOS_DEPS ?= $(if $(wildcard ios/deps/include/slirp/libslirp.h),$(CURDIR)/ios/deps,$(HOME)/Documents/Coding/Husk/build/ios-arm64/sysroot)
IOS_CFLAGS = -std=c11 -Wall -Wextra -O3 -g -Icore -Ihost -Idevices -I$(IOS_DEPS)/include/slirp
IB = build/ios
$(IB)/devices/arch_link.o: tools/arch/helper-wire.h
IOS_SRC = $(wildcard core/*.c) host/prof_ios.c host/jit_region.c host/disk.c host/vm.c host/snapshot.c host/dt_fixup.c host/csr.c host/legacy_vmm.c host/legacy_vmm_policy.c host/net_slirp.c host/net_wait.c host/dns_proxy.c host/guest_clock.c host/share.c host/audio_mac.c host/hvsparse.c host/usb_host.c \
          $(filter-out devices/pvg_mac.m,$(wildcard devices/*.c))
IOS_OBJ = $(patsubst %.c,$(IB)/%.o,$(IOS_SRC)) $(IB)/host/enter.o $(IB)/host/preview.o $(IB)/devices/pvg_metal.o $(IB)/devices/wayland_metal.o $(IB)/devices/arch_video.o $(IB)/devices/vt_direct.o
ifeq ($(HENGE_VULKAN),1)
IOS_CFLAGS += -DHENGE_VULKAN
IOS_OBJ += $(IB)/devices/arch_vulkan.o
IOS_VK_LIB = $(MVK_IOS_LIB)
endif

# Switching the Arch payload must recompile both users of the feature flag.
$(B)/.arch-vulkan-$(HENGE_VULKAN) $(IB)/.arch-vulkan-$(HENGE_VULKAN):
	@mkdir -p $(dir $@)
	@rm -f $(dir $@).arch-vulkan-0 $(dir $@).arch-vulkan-1
	@touch $@
$(B)/vm.o $(B)/vmapple.o: $(B)/.arch-vulkan-$(HENGE_VULKAN) $(VK_SRC)/protocol.h
$(IB)/host/vm.o $(IB)/devices/vmapple.o: $(IB)/.arch-vulkan-$(HENGE_VULKAN) $(VK_SRC)/protocol.h
$(IB)/devices/arch_vulkan.o: devices/arch_vulkan.m $(VK_HEADERS) $(VK_GENERATED) $(MVK_IOS_LIB)
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) $(VK_FLAGS) -I$(MVK_IOS)/include -fobjc-arc -c $< -o $@

$(IB)/core/mmu.o: core/mmu.c core/*.h host/*.h devices/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -mgeneral-regs-only -c $< -o $@
$(IB)/%.o: %.c core/*.h host/*.h devices/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -c $< -o $@
$(IB)/host/preview.o: host/preview.m host/preview.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -fobjc-arc -c $< -o $@
$(IB)/devices/vt_direct.o: devices/vt_direct.m devices/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -fobjc-arc -c $< -o $@
$(IB)/devices/wayland_metal.o: devices/wayland_metal.m devices/wayland_metal.h tools/arch/metal-wire.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -fobjc-arc -c $< -o $@
$(IB)/devices/arch_video.o: devices/arch_video.m devices/arch_video.h devices/vt_hardware.h tools/arch/video-wire.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -fobjc-arc -c $< -o $@
$(IB)/devices/pvg_metal.o: devices/pvg_metal.m devices/*.h core/*.h host/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) $(IOS_CFLAGS) -fobjc-arc -Wno-unused-parameter -Wno-deprecated-declarations -c $< -o $@
$(IB)/host/enter.o: host/enter.S core/chain_layout.h
	@mkdir -p $(dir $@)
	$(IOS_CC) -c $< -o $@
$(IB)/libhengevm.a: $(IOS_OBJ) $(IOS_VK_LIB)
	rm -f $@
	xcrun --sdk iphoneos libtool -static -o $@ $(IOS_OBJ) $(IOS_VK_LIB)
# The translation layer (tl/) for the app's experimental Mac apps: its loader and disk-image reader, not the toy AppKit.
TL_SRC = tl/loader/tl_loader.c tl/loader/tl_bundle.m tl/loader/tl_stubs.m tl/loader/tl_tlv.S tl/dmg/udif.c tl/dmg/volume.c tl/dmg/hfsplus.c tl/dmg/apfs.c tl/dmg/appinfo.c
TL_IOS_OBJ = $(patsubst %,$(IB)/%.o,$(TL_SRC))
# Henge's AppKit, for Mac apps with windows, and the table of its C symbols (made from these objects).
TL_SHIM = $(wildcard tl/shim/appkit/*.m)
TL_SHIM_IOS_OBJ = $(patsubst %,$(IB)/%.o,$(TL_SHIM))
$(IB)/tl/%.o: tl/% tl/loader/*.h tl/dmg/*.h tl/shim/appkit/*.h
	@mkdir -p $(dir $@)
	$(IOS_CC) -O3 -g -Wall -Wno-unused-parameter -fblocks $(if $(filter %.m,$<),-fobjc-arc) -c $< -o $@
$(IB)/tl/shim/hk_symbols.c: $(TL_SHIM_IOS_OBJ) tl/shim/tools/hk_symbols.sh
	@mkdir -p $(dir $@)
	tl/shim/tools/hk_symbols.sh $@ $(TL_SHIM_IOS_OBJ)
$(IB)/tl/shim/hk_symbols.o: $(IB)/tl/shim/hk_symbols.c
	$(IOS_CC) -c $< -o $@
$(IB)/libhengetl.a: $(TL_IOS_OBJ) $(TL_SHIM_IOS_OBJ) $(IB)/tl/shim/hk_symbols.o
	rm -f $@
	xcrun --sdk iphoneos libtool -static -o $@ $(TL_IOS_OBJ) $(TL_SHIM_IOS_OBJ) $(IB)/tl/shim/hk_symbols.o
ios-lib: $(IB)/libhengevm.a $(IB)/libhengetl.a
.PHONY: ios-lib

# The app's glue to it (ios/Henge/Native/henge-tl.c) on the Mac: import a disk image, describe what it holds, run a program.
$(B)/test_tl_glue: tests/test_tl_glue.c ios/Henge/Native/henge-tl.c $(TL_SRC) host/jit_region.c | $(B)
	$(CC) $(CFLAGS) -fblocks -Iios/Henge/Native tests/test_tl_glue.c ios/Henge/Native/henge-tl.c $(filter-out %.m,$(TL_SRC)) host/jit_region.c \
	  -x objective-c -fobjc-arc tl/loader/tl_bundle.m tl/loader/tl_stubs.m -framework Foundation -lz -lbz2 -lcompression -o $@
# The glue for Mac apps with windows (ios/Henge/Native/henge-tl-app.m) on the Mac, against Henge's AppKit as tl/
# builds it: test_tl_app APP SNAPDIR [SECONDS] runs the app and draws its windows to PNG files.
$(B)/test_tl_app: tests/test_tl_app.m ios/Henge/Native/henge-tl-app.m ios/Henge/Native/henge-tl.c $(TL_SRC) host/jit_region.c tl/shim/appkit/*.m tl/shim/appkit/*.h | $(B)
	$(MAKE) -C tl build/tlios
	$(CC) $(CFLAGS) -fblocks -Iios/Henge/Native tests/test_tl_app.m -x objective-c -fobjc-arc ios/Henge/Native/henge-tl-app.m -x none \
	  ios/Henge/Native/henge-tl.c $(filter-out %.m,$(TL_SRC)) host/jit_region.c -x objective-c -fobjc-arc tl/loader/tl_bundle.m tl/loader/tl_stubs.m -x none \
	  tl/build/shim/*.o tl/build/shim/hk_symbols.c -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics \
	  -framework CoreText -framework ImageIO -framework IOSurface -framework CoreVideo -framework UniformTypeIdentifiers \
	  -lz -lbz2 -lcompression -o $@
# Sample Mac programs for the app's Mac apps screen, as a disk image (read by the same import path as anyone's).
$(B)/tl-samples.dmg: tests/tl/exit3.c tl/tests/hello.c tl/tests/fnd.m tl/tests/swifty.swift tl/tests/cxx.cpp tl/tests/fw.m tl/tests/fwapp.m | $(B)
	make -C tl build/hello build/fnd build/swifty build/cxx build/FW.app/Contents/MacOS/fwapp
	rm -rf $(B)/tl-samples $@ && mkdir -p $(B)/tl-samples
	cp tl/build/hello "$(B)/tl-samples/Hello (C)"
	cp tl/build/fnd "$(B)/tl-samples/Foundation sample"
	cp tl/build/swifty "$(B)/tl-samples/Swift sample"
	cp tl/build/cxx "$(B)/tl-samples/C++ sample"
	ditto tl/build/FW.app "$(B)/tl-samples/Framework sample.app"
	hdiutil create -quiet -srcfolder $(B)/tl-samples -volname "Henge Samples" -fs HFS+ -format UDZO $@
	xattr -c $@ # codesign refuses an app holding a file with Finder information

$(B)/tl-exit3: tests/tl/exit3.c | $(B)
	$(CC) -target arm64-apple-macos13 -O1 $< -o $@
test-tl-glue: $(B)/test_tl_glue $(B)/tl-exit3
	make -C tl all test-dmg >/dev/null
	$(B)/test_tl_glue
	$(B)/test_tl_glue exit3
.PHONY: test-tl-glue

# The restore stack, built from the same sources and with the same stand-ins as iOS.
$(B)/mac-restore/libhengerestore.a: tools/build_ios_restore.sh host/libusb_shim.c host/install.c host/arch_archive.c host/arch_archive.h host/curl_shim.m $(wildcard third_party/*/src/*.c) $(wildcard third_party/libirecovery/src/*.c)
	nice -n 10 tools/build_ios_restore.sh mac

# Test the iOS setup code with the same libzip and XZ decoder as the app.
$(B)/test_arch_installer: ios/Henge/OmarchyInstaller.swift ios/Henge/RangedDownload.swift tests/test_arch_installer.swift \
                         host/hvsparse.c host/hvsparse.h host/arch_archive.h $(B)/mac-restore/libhengerestore.a
	$(CC) $(CFLAGS) -c host/hvsparse.c -o $(B)/arch_sparse_test.o
	printf '#include "hvsparse.h"\n#include "arch_archive.h"\n' >$(B)/arch_installer_bridge.h
	xcrun --sdk macosx swiftc -O -Ihost -import-objc-header $(B)/arch_installer_bridge.h $(filter %.swift,$^) \
	    $(B)/arch_sparse_test.o $(B)/mac-restore/libhengerestore.a -lz -lcompression -o $@

test-arch-installer: $(B)/test_arch_installer
	bash tests/test_omarchy_bundle.sh
	python3 -B tests/test_arch_installer.py $(B)/test_arch_installer
.PHONY: test-arch-installer

# The installer: libirecovery, usbmuxd and idevicerestore (third_party, vendored
# sources) linked against host/libusb_shim.c, so they restore the virtual Mac
# through its USB port the way Virtualization.framework's installer does.
# Mac build: the libraries they need come from Homebrew (libimobiledevice,
# libtatsu, libplist, libzip).
$(RB)/libirecovery/%.o: third_party/libirecovery/%.c
	@mkdir -p $(dir $@)
	$(CC) $(RESTORE_CFLAGS) -DPACKAGE_VERSION='"1.3.1-henge"' -c $< -o $@
$(RB)/usbmuxd/%.o: third_party/usbmuxd/%.c
	@mkdir -p $(dir $@)
	$(CC) $(RESTORE_CFLAGS) -DPACKAGE_NAME='"usbmuxd"' -DPACKAGE_VERSION='"1.1.1-henge"' -Dmain=usbmuxd_main -Dlog_level=usbmuxd_log_level -c $< -o $@
$(RB)/idevicerestore/%.o: third_party/idevicerestore/%.c
	@mkdir -p $(dir $@)
	$(CC) $(RESTORE_CFLAGS) -Ithird_party/idevicerestore/src -DIDEVICERESTORE_NOMAIN -DPACKAGE_NAME='"idevicerestore"' -DPACKAGE_VERSION='"1.0.0-henge"' -c $< -o $@
$(B)/libusb_shim.o: host/libusb_shim.c host/*.h devices/*.h | $(B)
	$(CC) $(CFLAGS) -Ithird_party -c $< -o $@
$(B)/install.o: host/install.c host/*.h devices/*.h | $(B)
	$(CC) $(CFLAGS) $(RESTORE_CFLAGS) -c $< -o $@
restore-objs: $(RESTORE_OBJ)
.PHONY: restore-objs

$(B)/test_scroll_fingers: ios/Henge/ScrollFingers.swift ios/Henge/ScrollWheel.swift tests/test_scroll_fingers.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-scroll: $(B)/test_scroll_fingers
	$(B)/test_scroll_fingers
.PHONY: test-scroll

$(B)/test_arch_display: ios/Henge/ArchDisplayLayout.swift tests/test_arch_display.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-arch-display: $(B)/test_arch_display $(B)/test_wayland_metal
	$(B)/test_arch_display
	$(B)/test_wayland_metal
.PHONY: test-arch-display

$(B)/test_arch_resources: ios/Henge/OmarchyResources.swift tests/test_arch_resources.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-arch-resources: $(B)/test_arch_resources $(B)/test_vm_lifecycle
	$(B)/test_arch_resources
	$(B)/test_vm_lifecycle
.PHONY: test-arch-resources

$(B)/test_arch_pointer: ios/Henge/ArchPointer.swift ios/Henge/PhysicalMouseMotion.swift tests/test_arch_pointer.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

$(B)/test_physical_mouse_buttons: ios/Henge/PhysicalMouseButtons.swift tests/test_physical_mouse_buttons.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-arch-pointer: $(B)/test_arch_pointer $(B)/test_physical_mouse_buttons
	$(B)/test_arch_pointer
	$(B)/test_physical_mouse_buttons
.PHONY: test-arch-pointer

# Session-owned display routing, independent of JIT, Metal and a connected monitor.
$(B)/test_display_targets: ios/Henge/DisplayTargetSelection.swift tests/test_display_targets.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

# The router's hand-off to the engine, with the engine call recorded instead of made.
$(B)/test_display_router: ios/Henge/DisplayRouter.swift ios/Henge/DisplayTargetSelection.swift tests/test_display_router.swift tests/display_engine_stub.h | $(B)
	xcrun --sdk macosx swiftc -import-objc-header tests/display_engine_stub.h $(filter %.swift,$^) -o $@

# Which external screen shows the Mac before iOS 27, for any order of session and plug events.
$(B)/test_external_screen_plan: ios/Henge/ExternalScreenPlan.swift tests/test_external_screen_plan.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

# The glue: fake screens and a real router, to check what each screen is told and what the engine draws.
$(B)/test_legacy_external_display: ios/Henge/LegacyExternalDisplay.swift ios/Henge/ExternalScreenPlan.swift ios/Henge/MacPresentation.swift ios/Henge/DisplayRouter.swift ios/Henge/DisplayTargetSelection.swift tests/test_legacy_external_display.swift tests/display_engine_stub.h | $(B)
	xcrun --sdk macosx swiftc -import-objc-header tests/display_engine_stub.h $(filter %.swift,$^) -o $@

# Info.plist must declare the external display scene role with ExternalDisplaySceneDelegate, or iOS 17-26 never offer the display.
$(B)/test_scene_manifest: tests/test_scene_manifest.swift | $(B)
	xcrun --sdk macosx swiftc -parse-as-library $^ -o $@

test-display-routing: $(B)/test_display_targets $(B)/test_display_router $(B)/test_external_screen_plan $(B)/test_legacy_external_display $(B)/test_scene_manifest
	$(B)/test_display_targets
	$(B)/test_display_router
	$(B)/test_external_screen_plan
	$(B)/test_legacy_external_display
	$(B)/test_scene_manifest ios/Henge/Info.plist ios/Henge/ExternalDisplaySceneDelegate.swift
.PHONY: test-display-routing

# What the JIT setup tells the user and when it retries by itself, for each kind of network path and helper error.
$(B)/test_jit_advice: ios/Henge/JIT/JITNetworkAdvice.swift tests/test_jit_advice.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-jit-advice: $(B)/test_jit_advice
	$(B)/test_jit_advice
.PHONY: test-jit-advice

# The host identity table and the icon-snapping for the guest's About This Mac.
$(B)/test_device_identity: ios/Henge/DeviceIdentity.swift tests/test_device_identity.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-identity: $(B)/test_device_identity
	$(B)/test_device_identity
.PHONY: test-identity

# Physical keyboard shortcut mapping and focus-loss cleanup, without an iOS device.
$(B)/test_hardware_shortcuts: ios/Henge/HardwareShortcutMapper.swift tests/test_hardware_shortcuts.swift | $(B)
	xcrun --sdk macosx swiftc $^ -o $@

test-hardware-shortcuts: $(B)/test_hardware_shortcuts
	$(B)/test_hardware_shortcuts
.PHONY: test-hardware-shortcuts

# What one replay submit costs, with no guest: hand-built execs, timed. Needs a
# GPU, so not in `make test` (as test_pvg_lifecycle is not).
$(B)/test_pvg_replay_cost: tests/test_pvg_replay_cost.m $(ENGINE) $(DEV)
	$(CC) $(CFLAGS) -fobjc-arc $^ $(METAL_LIBS) -lz -o $@
