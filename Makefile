# GB-VGPU - build system
# Author: Ferran Duarri
#
# Targets: all backend tools tests check clean qemu-patch qemu-build
#
# Build policy: -O3 -march=native -mtune=native everywhere
# in this Makefile (backend/tools/tests are plain userspace C, no guest-FP-
# emulation correctness concern). QEMU itself is built separately by
# `qemu-build` with its own flags, deliberately WITHOUT -ffast-math - see
# qemu-patch/qemu-build below and README.md ("Building") for why.

CC      := gcc
CFLAGS  := -O3 -march=native -mtune=native -std=gnu11 -Wall -Wextra
LDFLAGS :=

VULKAN_CFLAGS := $(shell pkg-config --cflags vulkan 2>/dev/null)
VULKAN_LIBS   := $(shell pkg-config --libs vulkan 2>/dev/null || echo -lvulkan)

BACKEND_BIN := greenboost-vgpud
TRIANGLE_BIN := gbvgpu-triangle
REPLAY_BIN := gbvgpu-replay
REPLAY_PVG_BIN := gbpvg-replay
REPLAY_PVG_ASAN_BIN := gbpvg-replay-asan
TEST_RING_BIN := test_ring
FUZZ_DISPATCH_BIN := fuzz_dispatch
FUZZ_GBPVG_BIN := fuzz_gbpvg
DESCDUMP_BIN := gbpvg-descdump
TEST_PIPELINE_CACHE_BIN := test_pipeline_cache
TEST_RES_HANDLES_BIN := test_res_handles
TEST_DIRTY_BIN := test_dirty
TEST_ICB_BIN := test_icb
TEST_DECODE_LONG_BIN := test_decode_long
UFFD_PROBE_BIN := uffd_wp_probe

BACKEND_SRC := backend/main.c backend/ring.c backend/vk_backend.c backend/stats.c
BACKEND_HDR := backend/ring.h backend/vk_backend.h backend/stats.h backend/ipc_handshake.h \
               protocol/gb_vgpu_proto.h

CLIENT_SRC := backend/gbv_client.c backend/replay_log.c backend/ring.c
CLIENT_HDR := backend/gbv_client.h backend/replay_log.h backend/ring.h \
              backend/ipc_handshake.h protocol/gb_vgpu_proto.h

.PHONY: all backend tools tests check clean qemu-patch qemu-build uffd-probe dmabuf-probe

all: backend tools tests

backend: $(BACKEND_BIN)

$(BACKEND_BIN): $(BACKEND_SRC) $(BACKEND_HDR)
	$(CC) $(CFLAGS) $(VULKAN_CFLAGS) -o $@ $(BACKEND_SRC) $(VULKAN_LIBS) $(LDFLAGS)
	@echo "[GB-VGPU] Built $(BACKEND_BIN)"

tools: $(TRIANGLE_BIN) $(REPLAY_BIN) $(REPLAY_PVG_BIN)

$(TRIANGLE_BIN): tools/gbvgpu-triangle.c $(CLIENT_SRC) $(CLIENT_HDR)
	$(CC) $(CFLAGS) -o $@ tools/gbvgpu-triangle.c $(CLIENT_SRC) $(LDFLAGS)
	@echo "[GB-VGPU] Built $(TRIANGLE_BIN)"

$(REPLAY_BIN): tools/gbvgpu-replay.c $(CLIENT_SRC) $(CLIENT_HDR)
	$(CC) $(CFLAGS) -o $@ tools/gbvgpu-replay.c $(CLIENT_SRC) $(LDFLAGS)
	@echo "[GB-VGPU] Built $(REPLAY_BIN)"

# gb-pvg's replay harness is a standalone regression test for
# protocol/gb_pvg_decode.h - no daemon/socket, no VULKAN deps, just the
# decode core against a flat host memory buffer. See tools/gbpvg-replay.c's
# header comment for what it covers.
$(REPLAY_PVG_BIN): tools/gbpvg-replay.c protocol/gb_pvg_decode.h protocol/gb_pvg_exec.h protocol/gb_pvg_proto.h
	$(CC) $(CFLAGS) -o $@ tools/gbpvg-replay.c $(LDFLAGS)
	@echo "[GB-VGPU] Built $(REPLAY_PVG_BIN)"

# ASan build of the same harness (2026-08-01) - found a real, guest-
# triggerable stack buffer overflow in gbpvg_decode_handle_child_
# exec_indirect2()'s record_ids accumulation on its first real use (see
# gb_pvg_proto.md's dated section on this fix), which -O3 without
# instrumentation would never have surfaced. -O0 -g deliberately (ASan
# wants unoptimized, symbol-rich code for accurate stack-frame reporting,
# not this Makefile's usual -O3 policy); runs in milliseconds like the
# plain build, no VM boot involved, so cheap enough to run every time.
$(REPLAY_PVG_ASAN_BIN): tools/gbpvg-replay.c protocol/gb_pvg_decode.h protocol/gb_pvg_exec.h protocol/gb_pvg_proto.h
	$(CC) -O0 -g -fsanitize=address -std=gnu11 -Wall -Wextra -o $@ tools/gbpvg-replay.c
	@echo "[GB-VGPU] Built $(REPLAY_PVG_ASAN_BIN)"

tests: $(TEST_RING_BIN) $(FUZZ_DISPATCH_BIN) $(TEST_PIPELINE_CACHE_BIN) $(TEST_RES_HANDLES_BIN)

$(TEST_RING_BIN): tests/test_ring.c backend/ring.c backend/ring.h protocol/gb_vgpu_proto.h
	$(CC) $(CFLAGS) -o $@ tests/test_ring.c backend/ring.c $(LDFLAGS)
	@echo "[GB-VGPU] Built $(TEST_RING_BIN)"

$(FUZZ_DISPATCH_BIN): tests/fuzz_dispatch.c backend/vk_backend.c $(BACKEND_HDR)
	$(CC) $(CFLAGS) $(VULKAN_CFLAGS) -o $@ tests/fuzz_dispatch.c backend/vk_backend.c $(VULKAN_LIBS) $(LDFLAGS)
	@echo "[GB-VGPU] Built $(FUZZ_DISPATCH_BIN)"

$(TEST_PIPELINE_CACHE_BIN): tests/test_pipeline_cache.c backend/vk_backend.c $(BACKEND_HDR)
	$(CC) $(CFLAGS) $(VULKAN_CFLAGS) -o $@ tests/test_pipeline_cache.c backend/vk_backend.c $(VULKAN_LIBS) $(LDFLAGS)
	@echo "[GB-VGPU] Built $(TEST_PIPELINE_CACHE_BIN)"

$(TEST_RES_HANDLES_BIN): tests/test_res_handles.c backend/vk_backend.c $(BACKEND_HDR)
	$(CC) $(CFLAGS) $(VULKAN_CFLAGS) -o $@ tests/test_res_handles.c backend/vk_backend.c $(VULKAN_LIBS) $(LDFLAGS)
	@echo "[GB-VGPU] Built $(TEST_RES_HANDLES_BIN)"

$(TEST_DECODE_LONG_BIN): tests/test_decode_long.c protocol/gb_pvg_decode.h
	$(CC) $(CFLAGS) -o $@ tests/test_decode_long.c $(LDFLAGS)

$(TEST_DIRTY_BIN): tests/test_dirty.c protocol/gb_pvg_dirty.h protocol/gb_pvg_hostrange.h
	$(CC) $(CFLAGS) -pthread -o $@ tests/test_dirty.c
	@echo "[GB-VGPU] Built $(TEST_DIRTY_BIN)"

$(TEST_ICB_BIN): tests/test_icb.c protocol/gb_pvg_icb.h
	$(CC) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -std=gnu11 -Wall -Wextra -o $@ tests/test_icb.c
	@echo "[GB-VGPU] Built $(TEST_ICB_BIN)"

# Standalone host probe, not part of this project's runtime. Deliberately
# OUT of `check`: it exits 77 (skip)
# wherever unprivileged userfaultfd is denied,
# and a check target that always skips teaches nobody anything.
#   make uffd-probe && sudo ./uffd_wp_probe 256 8
dmabuf-probe: tools/dmabuf_probe.c
	$(CC) $(CFLAGS) -o dmabuf_probe tools/dmabuf_probe.c -lvulkan -lEGL -lGLESv2 -ldl
	./dmabuf_probe

uffd-probe: $(UFFD_PROBE_BIN)

$(UFFD_PROBE_BIN): tools/uffd_wp_probe.c
	$(CC) $(CFLAGS) -pthread -o $@ tools/uffd_wp_probe.c
	@echo "[GB-VGPU] Built $(UFFD_PROBE_BIN)"

# gb-pvg's own fuzzer (2026-08-01) - the sibling fuzz_dispatch above only
# ever covered gb-vgpu's protocol; gb-pvg had none until the record_ids
# overflow (found by manual review, not fuzzing) made the gap obvious.
# ASan+UBSan, same reasoning as REPLAY_PVG_ASAN_BIN above - a plain -O3
# build wouldn't catch anything here either.
$(FUZZ_GBPVG_BIN): tests/fuzz_gbpvg.c protocol/gb_pvg_decode.h protocol/gb_pvg_exec.h protocol/gb_pvg_proto.h
	$(CC) -O0 -g -fsanitize=address,undefined -std=gnu11 -Wall -Wextra -o $@ tests/fuzz_gbpvg.c
	@echo "[GB-VGPU] Built $(FUZZ_GBPVG_BIN)"

# Runs the host-only test binaries. fuzz_dispatch needs a working Vulkan
# device (it exercises real gbv_vk_dispatch()), everything else does not.
# The ASan builds run last and are what actually catch real bugs (the
# record_ids overflow was found this way) - cheap enough (milliseconds to
# low seconds, no VM boot) to run every time rather than being opt-in.
# fuzz_gbpvg's default 20000 iterations here is deliberately smaller than
# the 200000 this project's own no-boot session ran manually before
# trusting it - fast enough for routine `make check`, not a substitute for
# an occasional longer manual run when touching decode-core parsing code.
$(DESCDUMP_BIN): tools/gbpvg-descdump.c protocol/gb_pvg_res.h
	$(CC) -O1 -g -std=gnu11 -Wall -Wextra -o $@ tools/gbpvg-descdump.c

check: tests $(TEST_ICB_BIN) $(TEST_DECODE_LONG_BIN) $(TEST_DIRTY_BIN) $(REPLAY_PVG_BIN) $(REPLAY_PVG_ASAN_BIN) $(FUZZ_GBPVG_BIN) $(DESCDUMP_BIN)
	./$(TEST_RING_BIN)
	./$(TEST_DECODE_LONG_BIN)
	./$(TEST_ICB_BIN)
	./$(FUZZ_DISPATCH_BIN)
	./$(REPLAY_PVG_BIN)
	./$(REPLAY_PVG_ASAN_BIN)
	./$(FUZZ_GBPVG_BIN) 0xC0FFEE 20000
	@if [ -d tests/data-local/descs ]; then ./$(DESCDUMP_BIN) tests/data-local/descs; else echo "SKIP descdump (local fixtures absent)"; fi
	@# Pipeline cache: needs a real Vulkan device and the real SPIR-V under
	@# tools/shaders, so it self-skips (exit 0) where neither is available.
	@# Cache path is forced into a temp dir so a developer's own warm cache
	@# is neither read nor clobbered by the test run.
	GB_VGPU_PIPELINE_CACHE=$$(mktemp -d)/pipeline_cache.bin ./$(TEST_PIPELINE_CACHE_BIN)
	./$(TEST_RES_HANDLES_BIN)
	tests/wizard_test.sh
	@./$(TEST_DIRTY_BIN); r=$$?; [ $$r -eq 0 -o $$r -eq 77 ] || exit $$r
	ASAN_OPTIONS=detect_leaks=0 sh tests/spv_fold_test.sh
	@echo "[GB-VGPU] check passed"

clean:
	rm -f $(BACKEND_BIN) $(TRIANGLE_BIN) $(REPLAY_BIN) $(REPLAY_PVG_BIN) $(REPLAY_PVG_ASAN_BIN) $(TEST_RING_BIN) $(FUZZ_DISPATCH_BIN) $(FUZZ_GBPVG_BIN) $(TEST_PIPELINE_CACHE_BIN) $(TEST_RES_HANDLES_BIN) $(TEST_DIRTY_BIN) $(TEST_DECODE_LONG_BIN) $(TEST_ICB_BIN) $(DESCDUMP_BIN) $(UFFD_PROBE_BIN) dmabuf_probe

# ── QEMU device (out-of-tree, separate build) ─────────────────────────────
# See qemu/README.md for the full recipe and its documented workarounds
# (missing libtinfow.so.6, optionrom Makefile not meson-wired). These two
# targets automate that recipe; they do not replace the README, which
# explains the *why* behind each step.
QEMU_VER  ?= 10.2.1+ds
QEMU_JOBS ?= $(shell nproc)
QEMU_SRC  := qemu-src/qemu-$(QEMU_VER)

qemu-patch:
	@test -d $(QEMU_SRC) || (echo "[GB-VGPU] $(QEMU_SRC) missing - run 'cd qemu-src && apt-get source qemu' first (see qemu/README.md)"; exit 1)
	mkdir -p $(QEMU_SRC)/include/hw/display
	cp qemu/hw_display_gb-vgpu.c $(QEMU_SRC)/hw/display/gb-vgpu.c
	cp qemu/include_hw_display_gb_vgpu_proto.h $(QEMU_SRC)/include/hw/display/gb_vgpu_proto.h
	cp qemu/include_hw_display_gbv_ipc_handshake.h $(QEMU_SRC)/include/hw/display/gbv_ipc_handshake.h
	@if ! grep -q "config GB_VGPU" $(QEMU_SRC)/hw/display/Kconfig 2>/dev/null; then \
		cd $(QEMU_SRC) && patch -p1 --forward < ../../qemu/0001-hw-display-add-gb-vgpu.patch || true; \
		grep -q "config GB_VGPU" hw/display/Kconfig || { echo "[GB-VGPU] 0001 Kconfig hunk failed"; exit 1; }; \
	else \
		echo "[GB-VGPU] Kconfig/meson.build hunks already applied, skipping patch"; \
	fi
	cp qemu/hw_display_gb-pvg.c $(QEMU_SRC)/hw/display/gb-pvg.c
	cp protocol/gb_pvg_proto.h $(QEMU_SRC)/include/hw/display/gb_pvg_proto.h
	cp protocol/gb_pvg_decode.h $(QEMU_SRC)/include/hw/display/gb_pvg_decode.h
	cp protocol/gb_pvg_exec.h $(QEMU_SRC)/include/hw/display/gb_pvg_exec.h
	cp protocol/gb_pvg_pass.h $(QEMU_SRC)/include/hw/display/gb_pvg_pass.h
	cp protocol/gb_pvg_res.h $(QEMU_SRC)/include/hw/display/gb_pvg_res.h
	cp protocol/gb_pvg_spvfix.h $(QEMU_SRC)/include/hw/display/gb_pvg_spvfix.h
	cp protocol/gb_pvg_hostrange.h $(QEMU_SRC)/include/hw/display/gb_pvg_hostrange.h
	cp protocol/gb_pvg_dirty.h $(QEMU_SRC)/include/hw/display/gb_pvg_dirty.h
	cp qemu/hw_display_gb-pvg-log.inc.c $(QEMU_SRC)/hw/display/gb-pvg-log.inc.c
	cp qemu/hw_display_gb-pvg-vk.inc.c $(QEMU_SRC)/hw/display/gb-pvg-vk.inc.c
	cp qemu/hw_display_gb-pvg-shader.inc.c $(QEMU_SRC)/hw/display/gb-pvg-shader.inc.c
	cp qemu/hw_display_gb-pvg-scanout.inc.c $(QEMU_SRC)/hw/display/gb-pvg-scanout.inc.c
	python3 tools/qemu-wire-pvg.py $(QEMU_SRC)
	@echo "[GB-VGPU] Patched $(QEMU_SRC)"

# -ffast-math deliberately omitted: QEMU's softfloat/TCG guest-FP emulation
# needs bit-exact IEEE-754, see README.md ("Building").
qemu-build: qemu-patch
	@test -x $(QEMU_SRC)/build/qemu-system-x86_64 && cp -p $(QEMU_SRC)/build/qemu-system-x86_64 $(QEMU_SRC)/build/qemu-system-x86_64.last-good || true
	cd $(QEMU_SRC) && \
		{ test -f build/build.ninja || ./configure --target-list=x86_64-softmmu --disable-werror --enable-kvm -Dinstall_blobs=false \
			--extra-cflags="-O3 -march=native -mtune=native" \
			--extra-cxxflags="-O3 -march=native -mtune=native"; } && \
		nice -n 10 ninja -C build -j$(QEMU_JOBS) qemu-system-x86_64 && \
		make -C build/pc-bios/optionrom
	@echo "[GB-VGPU] Built $(QEMU_SRC)/build/qemu-system-x86_64"
