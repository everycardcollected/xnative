# Minimal unified Makefile for xnative (macOS arm64, Metal 4).
CC         := clang
CFLAGS     := -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -MMD -MP -Iinclude
OBJC_NOARC := -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O2 -Wall -Wextra -Werror -MMD -MP -Iinclude
OBJC_ARC   := -arch arm64 -mmacosx-version-min=26.4 -fobjc-arc -O2 -Wall -Wextra -Werror -MMD -MP -Iinclude
FRAMEWORKS := -framework Foundation -framework Metal -framework MetalFX -framework QuartzCore
BUILD      := build
# Tests that make temporary files keep them in this checkout, never in the system's folder.
XN_TEST_TMP_FLAGS := -DXN_TEST_TMP='"$(CURDIR)/build/tmp"' -include tests/xn_test_tmp.h
OBJ        := $(BUILD)/obj

MEM_OBJ  := $(OBJ)/mem.o $(OBJ)/xn_ledger.o $(OBJ)/xn_tm_guard.o
TEX_OBJ  := $(OBJ)/tex_format.o $(OBJ)/tex_layout.o $(OBJ)/tex_store.o $(OBJ)/xn_tm_tex.o
EXEC_OBJ := $(OBJ)/xn_alarm.o $(OBJ)/xn_tm_check.o $(OBJ)/exec.o $(OBJ)/exec_check.o $(OBJ)/exec_metal.o $(OBJ)/xn_stand_in.o $(OBJ)/xn_places.o $(OBJ)/xn_tm_direct.o $(OBJ)/xn_tm_direct_check.o $(OBJ)/exec_fsr4_stub.o $(OBJ)/exec_nss.o $(OBJ)/nss_upscaler.o $(OBJ)/exec_redstone.o $(OBJ)/xn_runtime_metal.o $(OBJ)/exec_anr_stub.o $(OBJ)/exec_native_bind.o $(OBJ)/exec_rt.o $(OBJ)/cache.o $(OBJ)/shader_pack.o $(OBJ)/xn_prof.o $(OBJ)/xn_tm_cost.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_observer.o $(OBJ)/xn_pass_prof_obs.o $(OBJ)/xn_pass_trace.o $(OBJ)/xn_bc.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/xn_rt.o
CORE_OBJ := $(MEM_OBJ) $(TEX_OBJ) $(EXEC_OBJ)
GFX_SRCS := gfx_device gfx_queue gfx_cmdlist gfx_resource gfx_desc gfx_pso gfx_blob gfx_native_bind gfx_fence gfx_prio_lock fssm_reflect gfx_console_vtables gfx_fssm_adapter
# xn_tm_game is reached only through g_xn_tm_ops: the tests that build GFX_SRCS themselves do without it.
GFX_OBJ  := $(GFX_SRCS:%=$(OBJ)/%.o) $(OBJ)/xn_tm_game.o $(OBJ)/xn_tm_free.o $(OBJ)/xn_tm_again.o $(OBJ)/xn_tm_late.o $(OBJ)/xn_alarm.o
GFX_LIB  := $(BUILD)/libxnative_gfx.a
APP_C_SRCS := xn_waketrace xn_title_patch xn_config dstorage gameinput audio_ring xnative_scale xnative_memguard xnative_gpustat xnative_gpustall xma_context xma_ffmpeg xapu_opus kid_mode
# xma_ffmpeg.c loads libavcodec at run time (headers only here; GPL-3 as Homebrew builds it); libopus (BSD-3) is linked in.
FFMPEG_INC := -I/opt/homebrew/opt/ffmpeg/include
OPUS_INC   := -I/opt/homebrew/opt/opus/include/opus
OPUS_LIB   := /opt/homebrew/opt/opus/lib/libopus.a
APP_M_SRCS := gameinput_macos gameinput_hid_macos
APP_OBJ  := $(APP_C_SRCS:%=$(OBJ)/app_%.o) $(APP_M_SRCS:%=$(OBJ)/app_%.o)
APP_LIB  := $(BUILD)/libxnative_app.a
OS_SRCS  := os_pe os_reloc os_import os_tls os_seh os_mem_xn os_eh os_tls_grow os_win32_io os_win32_thread
OS_OBJ   := $(OS_SRCS:%=$(OBJ)/%.o)
OS_LIB   := $(BUILD)/libxnative_os.a
CPU_SRCS := x86_dec arm64_emit aot_gpr aot_vec aot_region aot_slab aot_fault direct_copy cpu_aot
CPU_OBJ  := $(CPU_SRCS:%=$(OBJ)/cpu_%.o)
CPU_LIB  := $(BUILD)/libxnative_cpu.a
HOST_SRCS := crt_msvcp140 crt_stdio crt_ucrt crt_vcruntime host_census host_mem host_registry win32_core win32_sync xbox_stubs xbox_xg xbox_xmem m30_glue
HOST_OBJ  := $(HOST_SRCS:%=$(OBJ)/host_%.o)
HOST_LIB  := $(BUILD)/libxnative_host.a
SHADER_LIB := $(BUILD)/libxnative_shader.a
RA_SRCS    := $(filter-out src/core_rs/rust_bundle.rs,$(wildcard src/core_rs/*.rs src/core_rs/texmem/*.rs src/core_rs/places/*.rs))
RA_LIB     := $(BUILD)/libxnative_ra.a
RUST_LIB   := $(BUILD)/libxnative_rust.a
GPUC_DIR   := src/gpuc
GPUC_SRCS  := $(GPUC_DIR)/decode.c $(GPUC_DIR)/shader_bridge.c $(wildcard $(GPUC_DIR)/compile/*.c)
GPUC_V2_SRCS := $(wildcard $(GPUC_DIR)/v2/*.c)
GPUC_BE_SRCS := $(wildcard $(GPUC_DIR)/backend/*.c)
GPUC_MSL_ALL := $(sort $(GPUC_SRCS) $(GPUC_V2_SRCS) $(wildcard $(GPUC_DIR)/*.h $(GPUC_DIR)/compile/*.h $(GPUC_DIR)/compile/*.inc $(GPUC_DIR)/compile/*.metal $(GPUC_DIR)/v2/*.h $(GPUC_DIR)/v2/*.metal $(GPUC_DIR)/isa/*.h) include/shader.h include/gpu_abi.h include/xn_rt.h include/xn_repo_paths.h)
GPUC_MSC_ALL := $(sort $(GPUC_BE_SRCS) $(wildcard $(GPUC_DIR)/backend/*.h) include/xn_repo_paths.h)
GPUC_ALL   := $(sort $(GPUC_MSL_ALL) $(GPUC_MSC_ALL))
GPUC_OBJ   := $(patsubst %.c,$(OBJ)/gpuc_%.o,$(notdir $(GPUC_SRCS))) $(patsubst %.c,$(OBJ)/gpuc2_%.o,$(notdir $(GPUC_V2_SRCS))) $(patsubst %.c,$(OBJ)/gpuc_be_%.o,$(notdir $(GPUC_BE_SRCS))) $(OBJ)/gpuc_text.o
GPUC_FLAGS := -arch arm64 -mmacosx-version-min=26.4 -std=c2x -O2 -Wall -Wextra -Werror -Wno-format-nonliteral -MMD -MP -Iinclude -I$(GPUC_DIR)
# An object from before the line above got -MMD has no list of its headers: it is built once more.
$(foreach o,$(GPUC_OBJ),$(if $(wildcard $(o)),$(if $(wildcard $(o:.o=.d)),,$(eval $(o): gpuc_no_list))))
# These rules stand above "all": a bare make still builds "all".
.DEFAULT_GOAL := all
.PHONY: gpuc_no_list
gpuc_no_list:

.PHONY: test_xcap xcap_replay fcap test_fcap replay test_capture storm test_storm scan_descwords cache_isolation test_cache_isolation shader_determinism test_shader_determinism shader_gate l0 slot_manifest pso_msl_key test_pso_msl_key test_gfx_blob test_exec_handle_pool

.PHONY: flt_hist audit p2_fuse_math p2_tiled_math
.PHONY: test_bind_memo test_rt_over test_rt_keep
$(BUILD)/test_rt_over: tests/unit/test_rt_over.c src/exec/exec_rt_over.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc tests/unit/test_rt_over.c -o $@
test_rt_over: $(BUILD)/test_rt_over
	$<
# What of a ray object may be let go, and when (CPU): the rules before have to fail in it.
$(BUILD)/test_rt_keep: tests/unit/test_rt_keep.c src/exec/exec_rt_prebuild.h src/exec/exec_rt_over.h src/exec/exec_rt_direct.h include/exec.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_rt_keep.c -o $@
test_rt_keep: $(BUILD)/test_rt_keep
	$<
.PHONY: all clean abi ra core shader gfx app os cpu host defined j1 j2 j3 j4 unit_p3 unit_p4 unit_p5 \
        phase5c ring_pool x10_residency exec_p2_demat exec_clock_stress coh_stress coh_litmus coh_trace_replay h_min defer_show agx_gate memtex_model xn_ledger xn_ledger_san xn_observer xn_observer_san xn_config kid_mode kid_mode_san exit_drain mc2rec rt_bvh exec_async_compute exec_cull_overlap rp_keep_open exec_bar_defer bar_defer_cull exec_ind_1d rt_batch rt_inst_diag exec_msc_typeview msc_fmtview pack_spec_pref exec_mtl4_recover cache_repack pso_gate cpu_hot_opt cpu_repair os_waits rt_bvh_ref rt_bench run launcher \
        test_kid_mode test_exec_cull_overlap test_rp_keep_open test_exec_bar_defer test_exec_bd_tex test_exec_bar_war test_bar_defer_cull test_exec_ind_1d test_rt_batch test_rt_copy_batch test_rt_inst_diag test_exec_msc_typeview test_msc_fmtview test_msc_atom64_sink test_pack_spec_pref test_exec_mtl4_recover test_cache_repack test_rt_bvh test_exec_async_compute test_map_busy_deadlock test_conv_merge test_bc_exact_rect test_linear_binding test_mem_decouple test_gfx_raw_export test_prof_detail test_p2_sched test_pso_gate test_xn_ledger test_xn_observer

# `all` builds runtime, launcher, and self-contained test binaries.
all: abi ra core shader gfx app os cpu host defined j1 j2 j3 j4 unit_p3 unit_p4 unit_p5 \
     phase5c ring_pool x10_residency exec_p2_demat exec_clock_stress coh_stress coh_litmus coh_trace_replay h_min defer_show agx_gate memtex_model xn_ledger xn_ledger_san xn_observer xn_observer_san xn_config kid_mode kid_mode_san exit_drain mc2rec rt_bvh exec_async_compute exec_cull_overlap rp_keep_open exec_bar_defer bar_defer_cull exec_ind_1d rt_batch rt_inst_diag exec_msc_typeview msc_fmtview pack_spec_pref exec_mtl4_recover cache_repack pso_gate cpu_hot_opt cpu_repair os_waits rt_bvh_ref rt_bench \
     fcap replay $(BUILD)/test_capture_tsan storm scan_descwords cache_isolation shader_determinism shader_gate slot_manifest \
     $(BUILD)/test_slot_manifest_tsan run launcher

# Fast non-sanitizer build target (zero ASan/UBSan/TSan binaries).
l0: abi ra core shader gfx app os cpu host defined j1 j2 j3 j4 unit_p3 unit_p4 unit_p5 \
    phase5c ring_pool x10_residency exec_p2_demat exec_clock_stress agx_gate xn_ledger xn_observer xn_config kid_mode exit_drain mc2rec rawpages rawpages_gpuc readthrough pso_msl_key cpu_hot_opt cpu_repair os_waits rt_bench run launcher $(BUILD)/test_codec $(BUILD)/test_apu_blocks $(OBJ)/fcap.o $(OBJ)/fcap_cmp.o $(OBJ)/capture.o $(BUILD)/xn_replay $(BUILD)/scan_descwords $(BUILD)/test_cache_isolation $(BUILD)/test_shader_determinism $(BUILD)/shader_gate slot_manifest

$(BUILD) $(OBJ):
	@mkdir -p $@

$(OBJ)/gpuc_text.c: $(GPUC_DIR)/compile/approx.metal $(GPUC_DIR)/compile/prelude.metal $(GPUC_DIR)/compile/memory.metal $(GPUC_DIR)/compile/formats.metal $(GPUC_DIR)/compile/images.metal $(GPUC_DIR)/v2/native2.metal | $(OBJ)
	@bash -c 'text() { echo "const char $$1[] ="; sed -e "s/\\\\/\\\\\\\\/g" -e "s/\"/\\\\\"/g" -e "s/^/\"/" -e "s/$$/\\\\n\"/" "$$2"; echo ";"; }; \
	{ text gpucApprox $(GPUC_DIR)/compile/approx.metal; text gpucPrelude $(GPUC_DIR)/compile/prelude.metal; text gpucMemory $(GPUC_DIR)/compile/memory.metal; text gpucFormats $(GPUC_DIR)/compile/formats.metal; text gpucImages $(GPUC_DIR)/compile/images.metal; text gpucNative2 $(GPUC_DIR)/v2/native2.metal; } > $@'

$(OBJ)/gpuc_text.o: $(OBJ)/gpuc_text.c | $(OBJ)
	$(CC) $(GPUC_FLAGS) -c $< -o $@

$(OBJ)/gpuc_decode.o: $(GPUC_DIR)/decode.c $(GPUC_DIR)/decode.h $(GPUC_DIR)/gpu.h | $(OBJ)
	$(CC) $(GPUC_FLAGS) -c $< -o $@

$(OBJ)/gpuc_shader_bridge.o: $(GPUC_DIR)/shader_bridge.c include/shader.h include/gpu_abi.h $(GPUC_DIR)/gpu.h | $(OBJ)
	$(CC) $(GPUC_FLAGS) -c $< -o $@

$(OBJ)/gpuc_metal.o: $(GPUC_DIR)/compile/metal.c $(GPUC_DIR)/compile/cut.h $(GPUC_DIR)/compile/constmem.h $(GPUC_DIR)/compile/aircut.h $(GPUC_DIR)/compile/airconst.h $(GPUC_DIR)/compile/airfence.h $(GPUC_DIR)/compile/airlib.h $(GPUC_DIR)/compile/airmesh.h $(GPUC_DIR)/compile/airreads.h $(GPUC_DIR)/compile/gpuc.h $(GPUC_DIR)/gpu.h include/shader.h include/xn_repo_paths.h $(BUILD)/gpuc_build_id.h | $(OBJ)
	$(CC) $(GPUC_FLAGS) -I$(BUILD) -c $< -o $@

$(OBJ)/gpuc_%.o: $(GPUC_DIR)/compile/%.c $(GPUC_DIR)/compile/gpuc.h $(GPUC_DIR)/gpu.h include/shader.h include/xn_rt.h | $(OBJ)
	$(CC) $(GPUC_FLAGS) -c $< -o $@

$(OBJ)/gpuc2_%.o: $(GPUC_DIR)/v2/%.c $(GPUC_DIR)/v2/v2.h $(GPUC_DIR)/v2/access2.h $(GPUC_DIR)/v2/tables2.h $(wildcard $(GPUC_DIR)/backend/*.h) $(GPUC_DIR)/compile/gpuc.h $(GPUC_DIR)/gpu.h | $(OBJ)
	$(CC) $(GPUC_FLAGS) -c $< -o $@

$(OBJ)/gpuc_be_%.o: $(GPUC_DIR)/backend/%.c $(wildcard $(GPUC_DIR)/backend/*.h) $(GPUC_DIR)/v2/v2.h $(GPUC_DIR)/v2/access2.h $(GPUC_DIR)/compile/gpuc.h $(GPUC_DIR)/gpu.h include/xn_repo_paths.h | $(OBJ)
	$(CC) $(GPUC_FLAGS) -c $< -o $@

$(SHADER_LIB): $(GPUC_OBJ) | $(BUILD)
	rm -f $@ && ar rcs $@ $(GPUC_OBJ)

shader: $(SHADER_LIB)

$(RA_LIB): $(RA_SRCS) src/tex/tex_equations.inc | $(BUILD)
	rustc +1.100.0 --edition 2024 --crate-type staticlib -D warnings -C opt-level=3 -C lto=fat -C panic=abort src/core_rs/lib.rs -o $@

$(RUST_LIB): src/core_rs/rust_bundle.rs $(RA_SRCS) src/tex/tex_equations.inc src/app/bcpack/lib.rs src/app/bcpack/bcpack.rs src/app/bcpack/bcpack-tables.bin | $(BUILD)
	rustc +1.100.0 --edition 2024 --crate-type staticlib -D warnings -C opt-level=3 -C lto=fat -C panic=abort src/core_rs/rust_bundle.rs -o $@

$(BUILD)/test_xn_ra: $(RA_SRCS) src/tex/tex_equations.inc | $(BUILD)
	rustc +1.100.0 --edition 2024 --test -D warnings -O -C debug-assertions=yes src/core_rs/lib.rs -o $@

ra: $(RA_LIB) $(RUST_LIB) $(BUILD)/test_xn_ra

.PHONY: rawpages_gpuc rawpages readthrough readthrough_corpus wset_gpu wsop_gpu gt1_alias

$(BUILD)/test_abi: tests/unit/test_abi.c $(SHADER_LIB) $(RA_LIB) include/gpu_abi.h include/mem.h include/tex.h include/shader.h include/exec.h include/xn_ra.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror tests/unit/test_abi.c $(SHADER_LIB) $(RA_LIB) -lz -lpthread -o $@

abi: $(BUILD)/test_abi
	@$(BUILD)/test_abi

$(OBJ)/mem.o: src/mem/mem.m src/mem/xn_release.h src/mem/mem_list.h include/xn_pool_view.h src/mem/xn_ledger.h src/mem/mem_extent.h src/mem/mem_runs.h src/mem/mem_linear.h include/mem.h include/xn_prof.h src/exec/exec_exit_drain.h | $(OBJ)
	$(CC) $(OBJC_NOARC) -Isrc/mem -c $< -o $@

$(OBJ)/xn_ledger.o: src/mem/xn_ledger.c src/mem/xn_ledger.h | $(OBJ)
	$(CC) $(CFLAGS) -Isrc/mem -c $< -o $@

# The guard: write protection shared by the touch hook and the texture memory owner (mem.h memSetGuard, src/mem/xn_tm_guard.c).
$(OBJ)/xn_tm_guard.o: src/mem/xn_tm_guard.c src/mem/xn_tm_guard.h include/mem.h include/xn_tm.h | $(OBJ)
	$(CC) $(CFLAGS) -Isrc/mem -c $< -o $@
TMG_SRC := tests/unit/test_xn_tm_guard.m src/mem/xn_ledger.c src/exec/xn_prof.c
TMG_CC   = $(CC) $(filter-out -MMD -MP,$(OBJC_NOARC)) -g -I. -Isrc/mem $(TMG_SRC) $(FRAMEWORKS) -lpthread
$(BUILD)/test_xn_tm_guard $(BUILD)/test_xn_tm_guard_tsan: $(TMG_SRC) src/mem/mem.m src/mem/xn_tm_guard.c src/mem/xn_tm_guard.h src/mem/mem_extent.h src/mem/mem_runs.h src/mem/mem_linear.h include/mem.h include/xn_tm.h | $(BUILD)
	$(TMG_CC) $(if $(filter %_tsan,$@),-O1 -fsanitize=thread) -o $@
xn_tm_guard: $(BUILD)/test_xn_tm_guard $(BUILD)/test_xn_tm_guard_tsan
	@$(BUILD)/test_xn_tm_guard
	@$(BUILD)/test_xn_tm_guard --stress 5
	@TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_xn_tm_guard_tsan --stress 5
	@$(BUILD)/test_xn_tm_guard --neg $(BUILD) '$(TMG_CC) -O0'
.PHONY: xn_tm_guard

$(OBJ)/tex_format.o: src/tex/tex_format.c src/tex/tex_internal.h include/tex.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/tex_layout.o: src/tex/tex_layout.c src/tex/tex_equations.inc src/tex/tex_internal.h include/tex.h include/gpu_abi.h include/tex_rt.h include/xn_rt.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/xn_tm_tex.o: src/tex/xn_tm_tex.c src/tex/xn_tm_tex.h src/tex/tex_internal.h include/tex.h include/gpu_abi.h include/xn_tm.h include/xn_ra.h | $(OBJ)
	$(CC) $(CFLAGS) -Isrc/exec -c $< -o $@

$(OBJ)/xn_tm_check.o: src/exec/xn_tm_check.c src/exec/xn_tm_check.h include/xn_h.h include/xn_tm.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/xn_tm_game.o: src/gfx/xn_tm_game.c src/gfx/xn_tm_late.h src/gfx/xn_tm_game.h src/gfx/xn_tm_free.h src/gfx/xn_tm_again.h src/gfx/gfx_internal.h include/xn_ra.h include/xn_prof.h src/tex/xn_tm_tex.h src/mem/xn_tm_guard.h src/exec/exec_dev.h src/exec/exec_upload.h include/exec.h include/mem.h include/tex.h include/xn_tm.h | $(OBJ)
	$(CC) $(CFLAGS) -Isrc/exec -Isrc/mem -Isrc/tex -c $< -o $@

$(OBJ)/tex_store.o: src/tex/tex_store.c src/tex/tex_internal.h src/tex/tex_twins.h include/tex.h include/mem.h include/gpu_abi.h include/xn_ra.h include/xn_prof.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

# The note that ranges written by address exist is not lost to a tidy on another thread. CPU only.
$(OBJ)/tex_store.o: src/tex/tex_raw_note.h
$(BUILD)/test_raw_note: tests/unit/test_raw_note.c src/tex/tex_raw_note.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/tex $< -o $@
.PHONY: test_raw_note
test_raw_note: $(BUILD)/test_raw_note
	@$<

$(OBJ)/exec.o: src/exec/exec.c src/exec/xn_conv_index.h src/exec/xn_tk_pages.h src/exec/xn_gone_order.h include/xn_pool_view.h src/exec/exec_dev.h src/exec/exec_upload.h include/xn_rawpages.h src/exec/exec_exit_drain.h src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h include/xn_observer.h include/exec.h include/mem.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/xn_observer.o: src/exec/xn_observer.c src/exec/xn_observer_hub.h include/xn_observer.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/xn_pass_trace.o: src/exec/xn_pass_trace.c src/exec/xn_pass_trace.h src/exec/xn_observer_hub.h include/xn_observer.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/test_pass_trace: tests/unit/test_pass_trace.c src/exec/xn_pass_trace.c src/exec/xn_pass_trace.h src/exec/xn_observer.c src/exec/xn_observer_hub.h include/xn_observer.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_pass_trace.c src/exec/xn_pass_trace.c src/exec/xn_observer.c -lpthread -o $@

$(OBJ)/xn_pass_prof_obs.o: src/exec/xn_pass_prof_obs.c src/exec/xn_pass_prof_obs.h src/exec/exec_dev.h include/xn_observer.h include/exec.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/xn_bc.o: src/exec/xn_bc.c src/exec/xn_bc.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/xn_mc2rec.o: src/exec/xn_mc2rec.c include/xn_mc2rec.h include/exec.h include/gpu_abi.h include/mem.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/exec_check.o: src/exec/exec_check.c src/exec/exec_dev.h include/exec.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

# The core archive supplies the stub to every ordinary consumer. The optional
# adapter is linked before the archive so only xnative_run needs libc++.
FSR4_ROOT := $(if $(strip $(XNATIVE_FSR4_ROOT)),$(XNATIVE_FSR4_ROOT),$(CURDIR)/data/fsr4)
ifneq ($(filter 1,$(XNATIVE_BUILD_FSR4))$(strip $(XNATIVE_FSR4_ROOT)),)
ANR_OBJ := $(OBJ)/exec_anr.o $(OBJ)/anr_live.o $(OBJ)/anr_runtime.o
FSR4_OBJ := $(OBJ)/exec_fsr4.o $(ANR_OBJ)
FSR4_LIBS := -lc++
endif

.PHONY: fsr4_force
# Relink when switching back to the stub without requiring a clean build.
$(OBJ)/fsr4.config: fsr4_force | $(OBJ)
	@printf '%s\n' "$(if $(FSR4_OBJ),$(FSR4_ROOT))" > $@.tmp
	@if cmp -s $@ $@.tmp; then rm -f $@.tmp; else mv $@.tmp $@; fi

# ANR frame generation (exec_anr.h): the host code of the FSR 4 package. Like FSR 4 a stub without XNATIVE_BUILD_FSR4=1.
ANR_CXX := clang++ -arch arm64 -mmacosx-version-min=26.4 -std=c++17 -fobjc-arc -O2 -Iinclude -Isrc/exec -isystem $(FSR4_ROOT)/src/anr -isystem $(FSR4_ROOT)/src/common
$(OBJ)/exec_anr_stub.o: src/exec/exec_anr_stub.c src/exec/exec_anr.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ)/exec_anr.o: src/exec/exec_anr.mm src/exec/exec_anr.h include/xn_repo_paths.h | $(OBJ)
	$(ANR_CXX) -Wall -Wextra -Werror -c $< -o $@
$(OBJ)/anr_live.o $(OBJ)/anr_runtime.o: $(OBJ)/%.o: $(FSR4_ROOT)/src/anr/%.mm | $(OBJ)
	$(ANR_CXX) -w -c $< -o $@
$(BUILD)/test_anr_gpu: tests/unit/test_anr_gpu.m src/exec/exec_anr.h $(ANR_OBJ) | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< $(ANR_OBJ) $(FRAMEWORKS) -lc++ -o $@
# AMD's frame generation network: our side only, the network itself is made by tools/redstone/make.sh.
$(OBJ)/xn_runtime_metal.o: src/exec/xn_runtime_metal.m src/exec/xn_runtime_metal.h | $(OBJ)
	$(CC) $(OBJC_ARC) -c $< -o $@
$(OBJ)/exec_redstone.o: src/exec/exec_redstone.m src/exec/exec_redstone.h src/exec/exec_fg_cam.h include/xn_repo_paths.h | $(OBJ)
	$(CC) $(OBJC_ARC) -c $< -o $@
$(BUILD)/test_redstone_gpu: tests/unit/test_redstone_gpu.m src/exec/exec_redstone.h $(OBJ)/exec_redstone.o | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< $(OBJ)/exec_redstone.o $(FRAMEWORKS) -o $@
# Arm's upscaler: our side, and the code it comes from (src/nss, Apache 2.0, not held to our warnings).
$(OBJ)/exec_nss.o: src/exec/exec_nss.m src/exec/exec_nss.h src/exec/exec_fsr4.h src/nss/NSSMetal.h include/xn_repo_paths.h | $(OBJ)
	$(CC) $(OBJC_ARC) -c $< -o $@
$(OBJ)/nss_upscaler.o: src/nss/NSSUpscaler.m src/nss/NSSMetal.h | $(OBJ)
	$(CC) $(OBJC_ARC) -w -c $< -o $@
$(BUILD)/test_nss_gpu: tests/unit/test_nss_gpu.m src/exec/exec_nss.h $(OBJ)/exec_nss.o $(OBJ)/nss_upscaler.o | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< $(OBJ)/exec_nss.o $(OBJ)/nss_upscaler.o $(FRAMEWORKS) -o $@

$(OBJ)/exec_fsr4_stub.o: src/exec/exec_fsr4_stub.c src/exec/exec_fsr4.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/exec_fsr4.o: src/exec/exec_fsr4.mm src/exec/exec_fsr4.h include/xn_repo_paths.h tools/build_fsr4_adapter.sh $(OBJ)/fsr4.config fsr4_force | $(OBJ)
	tools/build_fsr4_adapter.sh "$(FSR4_ROOT)" "$@"

$(BUILD)/test_fsr4_gpu: tests/unit/test_fsr4_gpu.m src/exec/exec_fsr4.h $(OBJ)/exec_fsr4.o | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< $(OBJ)/exec_fsr4.o $(FRAMEWORKS) -lc++ -o $@

$(BUILD)/test_fsr4_lamp_gpu: tests/unit/test_fsr4_lamp_gpu.m src/exec/exec_fsr4.h $(OBJ)/exec_fsr4.o | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec $< $(OBJ)/exec_fsr4.o $(FRAMEWORKS) -lc++ -o $@

$(OBJ)/exec_metal.o: src/exec/exec_metal.m src/exec/xn_plain_targets.inc src/exec/exec_dark_watch.h src/exec/exec_flash_watch.h src/exec/xn_wait_check.inc src/exec/exec_dark_watch.inc src/exec/exec_nss.h src/exec/exec_anr.h src/exec/exec_redstone.h src/exec/exec_quick_bind.inc include/xn_rt_shaders.h src/exec/xn_pass_trace.h src/exec/exec_rb_slots.h src/exec/exec_p2_sched.h src/exec/exec_prof_detail.h src/exec/exec_upload.h src/exec/exec_fsr4.h src/exec/shader_pack.h src/exec/xn_bc.h src/exec/exec_dev.h src/exec/exec_native_bind.h $(GPUC_DIR)/v2/access2.h $(GPUC_DIR)/backend/dxil_abi.h include/xn_rawpages.h include/xn_rt.h include/xn_rt_retire.h include/xn_rt_exec.h src/exec/exec_exit_drain.h src/exec/exec_rt.h src/exec/exec_rt_alias.h src/exec/cache.h src/exec/exec_kernels.inc src/exec/exec_fg.inc src/exec/exec_fg_guard_core.h src/exec/exec_p2_fuse_core.h src/exec/exec_p2_fuse.h src/exec/exec_fg_math.h src/exec/exec_fg_motion_gate.h src/exec/exec_fg_dump.h src/exec/xn_observer_hub.h src/exec/xn_plan_digest.h src/exec/exec_bar_defer.h src/exec/exec_bd_co.h src/exec/exec_msc_typeview.h src/exec/exec_msc_fmtview.h src/exec/exec_pack_pref.h src/exec/exec_mtl4_recover.h src/mem/xn_ledger.h include/xn_observer.h include/exec.h include/mem.h include/gpu_abi.h | $(OBJ)
	$(CC) $(OBJC_ARC) -Isrc/mem -I$(GPUC_DIR) -c $< -o $@

$(OBJ)/exec_native_bind.o: src/exec/exec_native_bind.c src/exec/exec_native_bind.h $(GPUC_DIR)/v2/access2.h include/exec.h include/mem.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -I$(GPUC_DIR) -c $< -o $@

$(OBJ)/xn_places.o: src/exec/xn_places.m src/exec/xn_places.h src/exec/xn_places_core.h src/mem/xn_ledger.h | $(OBJ)
	$(CC) $(OBJC_ARC) -Werror -Isrc/mem -c $< -o $@
$(OBJ)/exec_metal.o $(OBJ)/xn_places.o $(OBJ)/xn_tm_direct.o: include/xn_tm_direct.h
$(OBJ)/xn_stand_in.o: src/exec/xn_stand_in.m src/exec/xn_stand_in.h | $(OBJ)
	$(CC) $(OBJC_ARC) -Werror -c src/exec/xn_stand_in.m -o $@
$(OBJ)/exec_metal.o: src/exec/xn_stand_in.h src/exec/xn_places.h src/exec/xn_places_core.h
$(OBJ)/exec.o $(OBJ)/exec_metal.o $(OBJ)/gfx_queue.o $(OBJ)/gfx_device.o $(OBJ)/gfx_pso.o $(OBJ)/gfx_cmdlist.o $(OBJ)/gfx_desc.o $(OBJ)/gfx_resource.o $(OBJ)/gfx_console_vtables.o $(OBJ)/exec_rt.o $(BUILD)/xnative_run: include/xn_alarm.h
$(OBJ)/xn_tm_direct.o: src/tex/xn_tm_direct.c | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@
$(OBJ)/xn_tm_direct_check.o: src/exec/xn_tm_direct_check.m include/xn_tm_direct.h | $(OBJ)
	$(CC) $(OBJC_ARC) -c $< -o $@

$(OBJ)/exec_rt.o: src/exec/exec_rt.m src/exec/exec_rt.h src/exec/exec_rt_bvh.h src/exec/exec_rt_prebuild.h src/exec/exec_rt_direct.h src/exec/exec_rt_direct.inc src/exec/exec_rt_instances.h src/exec/exec_rt_instances.inc src/exec/exec_rt_places.h src/mem/xn_ledger.h include/exec.h include/mem.h include/gpu_abi.h | $(OBJ)
	$(CC) $(OBJC_ARC) -Isrc/mem -c $< -o $@

$(OBJ)/shader_pack.o: src/exec/shader_pack.m src/exec/shader_pack.h src/exec/cache.h $(GPUC_DIR)/backend/dxil_abi.h | $(OBJ)
	$(CC) $(OBJC_ARC) -c $< -o $@

$(OBJ)/cache.o: src/exec/cache.m src/exec/cache.h src/exec/cache_repack.h src/exec/cache_heavy.h | $(OBJ)
	$(CC) $(OBJC_ARC) -c $< -o $@

$(OBJ)/xn_tm_cost.o: src/exec/xn_tm_cost.c include/xn_tm_cost.h include/xn_tm.h include/mem.h include/xn_prof.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

# What texture memory costs the CPU (src/exec/xn_tm_cost.c).
TM_COST_CC = $(CC) $(filter-out -MMD -MP,$(CFLAGS)) -g tests/unit/test_xn_tm_cost.c src/exec/xn_tm_cost.c -lpthread
$(BUILD)/test_xn_tm_cost $(BUILD)/test_xn_tm_cost_tsan: tests/unit/test_xn_tm_cost.c src/exec/xn_tm_cost.c include/xn_tm_cost.h include/xn_tm.h | $(BUILD)
	$(TM_COST_CC) $(if $(filter %_tsan,$@),-fsanitize=thread,-fsanitize=address -fsanitize=undefined) -o $@
xn_tm_cost: $(BUILD)/test_xn_tm_cost $(BUILD)/test_xn_tm_cost_tsan
	$(BUILD)/test_xn_tm_cost
	TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_xn_tm_cost_tsan
.PHONY: xn_tm_cost

$(OBJ)/xn_prof.o: src/exec/xn_prof.c include/xn_prof.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -c $< -o $@

# R86-45: --audit / XNATIVE_AUDIT red-flag audit tables + [AUDIT_SUMMARY].
$(OBJ)/xn_alarm.o: src/exec/xn_alarm.c include/xn_alarm.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -c $< -o $@

$(BUILD)/test_alarm: tests/unit/test_alarm.c $(OBJ)/xn_alarm.o include/xn_alarm.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror tests/unit/test_alarm.c $(OBJ)/xn_alarm.o -lpthread -o $@

$(OBJ)/xn_audit.o: src/exec/xn_audit.c include/xn_audit.h include/xn_prof.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -c $< -o $@

$(OBJ)/xn_h.o: src/exec/xn_h.c include/xn_h.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -c $< -o $@

$(BUILD)/libxnative_core.a: $(CORE_OBJ) | $(BUILD)
	rm -f $@ && ar rcs $@ $(CORE_OBJ)

core: $(BUILD)/libxnative_core.a

# GPUC_SAME_OUTPUT_AS=<id> keeps a shader cache warm across a compiler change shown to leave every existing shader alone.
# src/gpuc/same_output.txt does the same for one exact state of the sources; any further change to them ends it.
# A line that starts with "converter:<hash>" keeps the id of the converter route's own sources (GPUC_MSC_ALL) in the same way.
$(BUILD)/gpuc_build_id.h: $(GPUC_ALL) src/gpuc/same_output.txt | $(BUILD)
	@bash -c 'h=$(GPUC_SAME_OUTPUT_AS); [ -n "$$h" ] || { h=$$(cat $(GPUC_MSL_ALL) | shasum -a 256 | awk "{print \$$1}"); o=$$(awk -v h=$$h "\$$1==h {print \$$2}" src/gpuc/same_output.txt); h=$${o:-$$h}; }; m=$$(cat $(GPUC_MSC_ALL) | shasum -a 256 | awk "{print \$$1}"); o=$$(awk -v h=converter:$$m "\$$1==h {print \$$2}" src/gpuc/same_output.txt); m=$${o:-$$m}; printf "#define XN_GPUC_BUILD_ID \"%s\"\n#define XN_MSC_BUILD_ID \"%s\"\n" "$$h" "$$m" > $@.tmp && (cmp -s $@.tmp $@ || mv $@.tmp $@) && rm -f $@.tmp'

$(OBJ)/%.o: src/gfx/%.c $(wildcard include/gfx*.h include/fssm_reflect.h src/gfx/gfx_internal.h src/gfx/gfx_front.h src/gfx/gfx_blob.h src/exec/exec_dev.h) $(BUILD)/gpuc_build_id.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -Isrc/gfx -Isrc/exec -I$(BUILD) -c $< -o $@

$(GFX_LIB): $(GFX_OBJ) | $(BUILD)
	rm -f $@ && ar rcs $@ $(GFX_OBJ)

gfx: $(GFX_LIB)

$(OBJ)/app_xma_ffmpeg.o: CFLAGS += $(FFMPEG_INC)
$(OBJ)/app_xapu_opus.o: CFLAGS += $(OPUS_INC)
# Kid Mode: the codecs call into kid_mode.o (gated on a non-NULL KidMode); the pattern rule only tracks xnative_*.h.
$(OBJ)/app_kid_mode.o: include/kid_mode.h src/app/kid_mode_words.inc
$(OBJ)/app_xma_context.o $(OBJ)/app_xapu_opus.o: include/kid_mode.h

$(OBJ)/app_%.o: src/app/%.c $(wildcard include/xnative_*.h) | $(OBJ)
	$(CC) $(CFLAGS) -Werror -c $< -o $@

$(OBJ)/app_%.o: src/app/%.m $(wildcard include/xnative_*.h) | $(OBJ)
	$(CC) $(OBJC_ARC) -Werror -c $< -o $@

$(APP_LIB): $(APP_OBJ) | $(BUILD)
	rm -f $@ && ar rcs $@ $(APP_OBJ)

app: $(APP_LIB)

$(OBJ)/os_%.o: src/os/os_%.c $(wildcard include/os_*.h src/os/*.h) | $(OBJ)
	$(CC) $(CFLAGS) -Werror -Isrc/os -I$(OBJ) -c $< -o $@

$(OS_LIB): $(OS_OBJ) | $(BUILD)
	rm -f $@ && ar rcs $@ $(OS_OBJ)

os: $(OS_LIB)

$(OBJ)/cpu_%.o: src/cpu/%.c include/xn_direct_copy.h $(wildcard include/cpu_*.h src/cpu/*.h) | $(OBJ)
	$(CC) $(CFLAGS) -Werror -Isrc/cpu -c $< -o $@

$(CPU_LIB): $(CPU_OBJ) | $(BUILD)
	rm -f $@ && ar rcs $@ $(CPU_OBJ)

cpu: $(CPU_LIB)

$(OBJ)/host_%.o: src/host/%.c $(wildcard include/host_*.h include/m30_glue.h include/os_*.h include/xnative_*.h src/host/*.h) | $(OBJ)
	$(CC) $(CFLAGS) -Werror -Isrc/host -c $< -o $@

$(HOST_LIB): $(HOST_OBJ) | $(BUILD)
	rm -f $@ && ar rcs $@ $(HOST_OBJ)

host: $(HOST_LIB)

defined: $(CORE_OBJ) $(RA_LIB) $(SHADER_LIB) $(GFX_LIB) $(APP_LIB) $(OS_LIB) $(CPU_LIB) $(HOST_LIB)
	@bash tools/defined.sh include/mem.h $(MEM_OBJ)
	@bash tools/defined.sh include/tex.h $(TEX_OBJ)
	@bash tools/defined.sh include/exec.h $(EXEC_OBJ)
	@bash tools/defined.sh include/xn_observer.h $(EXEC_OBJ)
	@bash tools/defined.sh include/xn_ra.h $(RA_LIB)
	@bash tools/defined.sh include/shader.h $(SHADER_LIB)
	@bash tools/defined.sh include/gfx.h $(GFX_LIB)
	@bash tools/defined.sh include/fssm_reflect.h $(GFX_LIB)
	@bash tools/defined.sh include/os_pe.h $(OS_LIB)
	@bash tools/defined.sh include/cpu_aot.h $(CPU_LIB)
	@bash tools/defined.sh include/host_rt.h $(HOST_LIB)

$(BUILD)/j3_real_vs.metallib: tests/joins/j3/j3_real_vs.metal | $(BUILD)
	xcrun --sdk macosx metal -std=metal4.0 -O1 -Werror $< -o $@

$(BUILD)/j3_real_ps.metallib: tests/joins/j3/j3_real_ps.metal | $(BUILD)
	xcrun --sdk macosx metal -std=metal4.0 -O1 -Werror $< -o $@

$(BUILD)/test_j3_real: tests/joins/j3/test_j3_real.m $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(BUILD)/j3_real_vs.metallib $(BUILD)/j3_real_ps.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx $< $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

$(BUILD)/test_j3_console_real: tests/joins/j3/test_j3_console_real.m $(GFX_LIB) $(APP_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx $< $(GFX_LIB) $(APP_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -framework GameController -framework IOKit -lz -lpthread -o $@

j3: $(BUILD)/test_j3_real $(BUILD)/test_j3_console_real $(BUILD)/test_list_waits

$(BUILD)/test_list_waits: tests/joins/j3/test_list_waits.m $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx $< $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

# xn_rawpages.o: gfx_device's mc2 row sink (WP3 xnRpSetRowSink, WP3b xnRpSetEpochFn / xnRpRebind) lives there.
# auto-precompile freshness check + stamp roundtrip (CPU-only; mock backend stands in for exec/mem).
$(BUILD)/test_runtime_metal: tests/unit/test_runtime_metal.m $(OBJ)/xn_runtime_metal.o $(GPUC_DIR)/compile/airlib.h $(GPUC_DIR)/compile/airmesh.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Wno-unused-function -Isrc/exec -I$(GPUC_DIR)/compile $< $(OBJ)/xn_runtime_metal.o $(FRAMEWORKS) -o $@
.PHONY: test_runtime_metal
test_runtime_metal: $(BUILD)/test_runtime_metal
	@$<
$(BUILD)/airlib1.metallib: tests/unit/airlib.metal | $(BUILD)
	xcrun metal -std=metal4.0 -DPART=1 $< -o $@
$(BUILD)/airlib0.metallib: tests/unit/airlib.metal | $(BUILD)
	xcrun metal -std=metal4.0 -DPART=0 $< -o $@
$(BUILD)/test_airlib: tests/unit/test_airlib.c $(GPUC_DIR)/compile/airlib.h $(GPUC_DIR)/compile/airmesh.h | $(BUILD)
	$(CC) -std=c2x -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -I$(GPUC_DIR)/compile $< -o $@
# The cut on the bitcode: the kernel of aircut_ll.py whole and cut must fill a buffer with the same bits; then broken input. Uses the GPU for some milliseconds.
$(BUILD)/aircut.metallib: tests/unit/aircut_ll.py | $(BUILD)
	python3 $< > $(BUILD)/aircut.ll && xcrun metal-as $(BUILD)/aircut.ll -o $(BUILD)/aircut.air && xcrun metallib $(BUILD)/aircut.air -o $@
$(BUILD)/test_aircut: tests/unit/test_aircut.m $(GPUC_DIR)/compile/aircut.h $(GPUC_DIR)/compile/airlib.h | $(BUILD)
	$(CC) -arch arm64 $(MINOS) -fobjc-arc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Wno-unused-function -I$(GPUC_DIR)/compile $< -framework Foundation -framework Metal -o $@
.PHONY: test_aircut
test_aircut: $(BUILD)/test_aircut $(BUILD)/aircut.metallib
	$(BUILD)/test_aircut $(BUILD)/aircut.metallib
.PHONY: test_airlib
test_airlib: $(BUILD)/test_airlib $(BUILD)/airlib1.metallib $(BUILD)/airlib0.metallib
	@$< $(BUILD)/airlib1.metallib $(BUILD)/airlib0.metallib

$(BUILD)/test_stage_ask: tests/unit/test_stage_ask.c tests/unit/gfx_mock_backend.c $(wildcard src/gfx/gfx_front.h) $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx tests/unit/test_stage_ask.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@
.PHONY: test_stage_ask
test_stage_ask: $(BUILD)/test_stage_ask
	@$<
	@out=$$($< --neg); printf '%s\n' "$$out" | grep -q "NEG CONTROL DETECTED"

$(BUILD)/test_auto_precompile: tests/unit/test_auto_precompile.c tests/unit/gfx_mock_backend.c $(wildcard src/gfx/gfx_front.h) $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx tests/unit/test_auto_precompile.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@

$(BUILD)/test_gfx_console: tests/unit/test_gfx_console.c tests/unit/gfx_mock_backend.c $(wildcard src/gfx/gfx_front.h) $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx tests/unit/test_gfx_console.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@
# What gfx tells the texture memory owner when a texture of the old engine starts and ends.
$(BUILD)/test_own_row_heaps: tests/unit/test_own_row_heaps.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx -Isrc/exec tests/unit/test_own_row_heaps.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@
$(BUILD)/xnative_run: src/app/xn_refill.h src/app/xn_gamesave.h src/app/xn_xasync.h
$(BUILD)/test_gamesave: tests/unit/test_gamesave.c src/app/xn_gamesave.h | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/app tests/unit/test_gamesave.c -o $@
$(BUILD)/test_xasync: tests/unit/test_xasync.c src/app/xn_xasync.h | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -g -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/app tests/unit/test_xasync.c -o $@
$(BUILD)/test_xn_refill: tests/unit/test_xn_refill.c src/app/xn_refill.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/app tests/unit/test_xn_refill.c -o $@
$(BUILD)/test_row_join: tests/unit/test_row_join.c src/exec/row_join.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/exec tests/unit/test_row_join.c -o $@
$(BUILD)/test_own_row: tests/unit/test_own_row.c src/exec/xn_same_staged.h tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx -Isrc/exec tests/unit/test_own_row.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@
own_row: $(BUILD)/test_gamesave $(BUILD)/test_xasync $(BUILD)/test_own_row $(BUILD)/test_own_row_heaps $(BUILD)/test_row_join $(BUILD)/test_xn_refill
	$(BUILD)/test_gamesave
	$(BUILD)/test_xasync
	$(BUILD)/test_xn_refill
	$(BUILD)/test_row_join
	$(BUILD)/test_own_row
	$(BUILD)/test_own_row_heaps
own_row_neg: $(BUILD)/test_own_row
	python3 tests/unit/own_row_mutants.py $(BUILD)/own_row_mutants '$(CC) $(CFLAGS) -Werror -Isrc/gfx -Isrc/exec -I$(BUILD)' '$(CC) $(CFLAGS) -Itests/unit -Isrc/gfx -Isrc/exec tests/unit/test_own_row.c {obj} $(GFX_LIB) $(RA_LIB) $(foreach o,xn_prof xn_audit xn_h xn_mc2rec xn_rawpages gpuc_metal gpuc_decode gpuc_open gpuc_inputs,$(OBJ)/$(o).o) -lz -lpthread -o {out}'
	python3 tests/unit/same_staged_mutants.py $(BUILD)/same_staged_mutants '$(CC) $(CFLAGS) -Werror {inc} -Itests/unit -Isrc/gfx -Isrc/exec tests/unit/test_own_row.c $(GFX_LIB) $(RA_LIB) $(foreach o,xn_prof xn_audit xn_h xn_mc2rec xn_rawpages gpuc_metal gpuc_decode gpuc_open gpuc_inputs,$(OBJ)/$(o).o) -lz -lpthread -o {out}'
.PHONY: own_row own_row_neg

$(BUILD)/test_tm_surface_end: tests/unit/test_tm_surface_end.c tests/unit/gfx_mock_backend.c $(wildcard src/gfx/gfx_front.h) $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx -Isrc/exec tests/unit/test_tm_surface_end.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@
tm_surface_end: $(BUILD)/test_tm_surface_end
	$(BUILD)/test_tm_surface_end
.PHONY: tm_surface_end

# A texture with more than one sample gives its Metal textures back when it ends.
$(BUILD)/test_ms_release: tests/unit/test_ms_release.c tests/unit/gfx_mock_backend.c $(wildcard src/gfx/gfx_front.h) $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx -Isrc/exec tests/unit/test_ms_release.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@
ms_release: $(BUILD)/test_ms_release
	$(BUILD)/test_ms_release
.PHONY: ms_release

$(BUILD)/test_app_io: tests/unit/test_app_io.c $(APP_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror tests/unit/test_app_io.c $(APP_LIB) $(FRAMEWORKS) -framework GameController -framework IOKit -lz -lpthread -o $@

$(BUILD)/test_com_slot $(BUILD)/test_com_slot_tsan: tests/unit/test_com_slot.c src/app/xnative_com_slot.h | $(BUILD)
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=$(if $(filter %_tsan,$@),thread,address,undefined) $< -lpthread -o $@

$(BUILD)/test_scale: tests/unit/test_scale.c $(OBJ)/app_xnative_scale.o include/xnative_scale.h include/xnative_window.h include/exec.h src/exec/exec_sampler.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/exec tests/unit/test_scale.c $(OBJ)/app_xnative_scale.o -o $@

$(BUILD)/test_memguard: tests/unit/test_memguard.c $(OBJ)/app_xnative_memguard.o include/xnative_memguard.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror tests/unit/test_memguard.c $(OBJ)/app_xnative_memguard.o -o $@

# Needs streams taken from a game's files: see the head of the test.
$(BUILD)/test_codec: tests/unit/test_codec.c $(OBJ)/app_xma_context.o $(OBJ)/app_xma_ffmpeg.o $(OBJ)/app_xapu_opus.o $(OBJ)/app_kid_mode.o include/xnative_codec.h include/kid_mode.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror $< $(OBJ)/app_xma_context.o $(OBJ)/app_xma_ffmpeg.o $(OBJ)/app_xapu_opus.o $(OBJ)/app_kid_mode.o $(OPUS_LIB) -lpthread -o $@

# ApuAlloc / ApuFree: the table of blocks, and the decoder's word that nothing reads one any more. Needs no streams and no libavcodec.
$(BUILD)/test_apu_blocks: tests/unit/test_apu_blocks.c include/xn_apu_blocks.h $(OBJ)/app_xma_context.o $(OBJ)/app_xma_ffmpeg.o $(OBJ)/app_kid_mode.o include/xnative_codec.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror $< $(OBJ)/app_xma_context.o $(OBJ)/app_xma_ffmpeg.o $(OBJ)/app_kid_mode.o -lpthread -o $@

# Kid Mode (spec §7): text sanitiser, A1/A2 audio envelope, capture writer. CPU only; the _san build runs T15 under
# ASan/UBSan (the capture writer thread joins at destroy).
KID_MODE_DEPS := tests/unit/test_kid_mode.c src/app/kid_mode.c src/app/kid_mode_words.inc include/kid_mode.h tests/unit/kid_mode_vectors.txt
$(BUILD)/test_kid_mode: $(KID_MODE_DEPS) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude tests/unit/test_kid_mode.c -lpthread -lm -o $@

$(BUILD)/test_kid_mode_san: $(KID_MODE_DEPS) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude tests/unit/test_kid_mode.c -lpthread -lm -o $@

kid_mode: $(BUILD)/test_kid_mode

kid_mode_san: $(BUILD)/test_kid_mode_san

test_kid_mode: $(BUILD)/test_kid_mode $(BUILD)/test_kid_mode_san
	@$(BUILD)/test_kid_mode
	@$(BUILD)/test_kid_mode_san
	@sh -c 'out=$$($(BUILD)/test_kid_mode --neg 2>&1); rc=$$?; echo "$$out"; test $$rc -eq 1 && echo "$$out" | grep -q "test_kid_mode --neg: ALL 9/9 caught" && echo "$$out" | grep -q "test_kid_mode --neg R86-65: ALL 4/4 caught"'
	@sh -c 'out=$$($(BUILD)/test_kid_mode_san --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_kid_mode --neg: ALL 9/9 caught" && echo "$$out" | grep -q "test_kid_mode --neg R86-65: ALL 4/4 caught"'
	@python3 -I tools/kidmode_index.py --self-test

$(BUILD)/xnative_run: src/app/xn_sampler_filter.h
$(BUILD)/test_sampler_filter: tests/unit/test_sampler_filter.c src/app/xn_sampler_filter.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_xn_config: tests/unit/test_xn_config.c src/app/xn_config.c src/app/xn_config.h include/xn_prod_defaults.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/app tests/unit/test_xn_config.c src/app/xn_config.c -o $@

# The launch path shared by the launcher window and `xnative_launcher --run` (play and benchmarks).
LAUNCH_SRC  := src/app/xn_launch.m src/app/xn_launch_cli.m src/app/xn_version_file.m src/app/xn_slot.m
LAUNCH_DEPS := src/app/xn_launch.h src/app/xn_slot.h src/app/xn_version_file.h include/xn_player_file.h include/xn_pack_file.h include/xn_repo_paths.h $(OBJ)/app_xnative_scale.o include/xnative_scale.h include/xn_prod_defaults.h $(BUILD)/gpuc_build_id.h $(BUILD)/xn_env_names.h | $(BUILD)

$(BUILD)/fake_xnative_run: tests/unit/fake_xnative_run.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

$(BUILD)/test_launch: tests/unit/test_launch.m tools/play/play-best.sh tools/play/start_over.py $(LAUNCH_SRC) $(BUILD)/xnative_launcher $(BUILD)/fake_xnative_run $(LAUNCH_DEPS)
	$(CC) $(OBJC_ARC) -I$(BUILD) -Isrc/app $< $(LAUNCH_SRC) $(OBJ)/app_xnative_scale.o -framework Foundation -o $@

# The window itself, with real events: every control reached by the mouse, and dragging. Shows it for some seconds, fully transparent.
$(BUILD)/test_launcher_window: tests/unit/test_launcher_window.m src/app/xnative_launcher.m src/app/xn_launcher_look.inc src/app/xn_look.h include/xn_gfx_menu.h $(LAUNCH_SRC) $(LAUNCH_DEPS)
	$(CC) $(OBJC_ARC) -I$(BUILD) -Isrc/app $< $(LAUNCH_SRC) $(OBJ)/app_xnative_scale.o -framework AppKit -framework QuartzCore -framework Foundation -o $@

$(BUILD)/test_xn_sound_watch: tests/unit/test_xn_sound_watch.c src/app/xn_sound_watch.h src/app/audio_ring.c include/xnative_audio.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/app $< src/app/audio_ring.c -o $@

$(BUILD)/test_xn_hidden: tests/unit/test_xn_hidden.c src/app/xn_hidden.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/app $< -o $@

$(BUILD)/test_xn_copy_tree: tests/unit/test_xn_copy_tree.c src/app/xn_copy_tree.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/app $< -o $@

$(BUILD)/test_xn_player_file: tests/unit/test_xn_player_file.c include/xn_player_file.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

xn_config: $(BUILD)/test_xn_config $(BUILD)/test_launch $(BUILD)/test_xn_player_file $(BUILD)/test_xn_copy_tree $(BUILD)/test_xn_sound_watch $(BUILD)/test_xn_hidden

# EXIT-DRAIN: the exit-drain helpers (max-wanted tracking, run-once, the crash-signal handshake).
$(BUILD)/test_exit_drain: tests/unit/test_exit_drain.c src/exec/exec_exit_drain.h | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_exit_drain.c -lpthread -o $@

exit_drain: $(BUILD)/test_exit_drain

$(OBJ)/xn_rawpages.o: src/exec/xn_rawpages.c include/xn_rawpages.h include/xn_mc2rec.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ)/xn_rt.o: src/exec/xn_rt.c include/xn_rt.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/test_rt_decode: tests/unit/test_rt_decode.c $(OBJ)/xn_rt.o $(OBJ)/tex_format.o $(OBJ)/tex_layout.o include/xn_rt.h include/tex_rt.h | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_rt_decode.c $(OBJ)/xn_rt.o $(OBJ)/tex_format.o $(OBJ)/tex_layout.o -o $@

$(BUILD)/test_readthrough_gpuc: tests/unit/test_readthrough_gpuc.c include/xn_cache_guard.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/gpuc tests/unit/test_readthrough_gpuc.c $(SHADER_LIB) -lz -o $@

# MC2-WP9 (MC2-RT-LIVE): GPU-ordered retire, flushed state, poison footprint, PX4 check (pure C, no Metal).
$(BUILD)/test_rt_live: tests/unit/test_rt_live.c $(OBJ)/xn_rt.o include/xn_rt.h include/gpu_abi.h | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_rt_live.c $(OBJ)/xn_rt.o -o $@

# MC2-RTTAB: the executor's view retire sweep (Foundation only, stand-in views; no Metal device).
$(BUILD)/test_rt_retire: tests/unit/test_rt_retire.m include/xn_rt_retire.h | $(BUILD)
	$(CC) $(OBJC_ARC) tests/unit/test_rt_retire.m -framework Foundation -o $@

readthrough: $(BUILD)/test_rt_decode $(BUILD)/test_readthrough_gpuc $(BUILD)/test_rt_live $(BUILD)/test_rt_retire

readthrough_corpus: $(BUILD)/test_readthrough_gpuc
	$(BUILD)/test_readthrough_gpuc --corpus $(RAWPAGES_GOLDEN) --dir $(SHCLASS_CORPUS)

$(BUILD)/test_rawpages: tests/unit/test_rawpages.c $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o include/xn_rawpages.h | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_rawpages.c $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o -lpthread -o $@

$(BUILD)/test_rawpages_stress: tests/unit/test_rawpages_stress.c $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o include/xn_rawpages.h | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_rawpages_stress.c $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o -lpthread -o $@

rawpages: $(BUILD)/test_rawpages $(BUILD)/test_rawpages_stress

$(BUILD)/test_mc2rec: tests/unit/test_mc2rec.c $(OBJ)/xn_mc2rec.o include/xn_mc2rec.h | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_mc2rec.c $(OBJ)/xn_mc2rec.o -lpthread -o $@

mc2rec: $(BUILD)/test_mc2rec

# The texture memory tests that need C: is a recording read as it was written (test_rec.c writes one with the real recorder
# and the runtime's own DirectStorage taps, replay_rec.rs reads it), and the texture shapes and live check of texmem.
TM_TEST   := $(BUILD)/texmem
TM_ASAN   := -arch arm64 -mmacosx-version-min=26.4 -std=c11 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/tex
TM_RUSTC  := rustc +1.100.0 --edition 2024 -D warnings -O -C debug-assertions=yes
texmem_replay: | $(BUILD)
	@mkdir -p $(TM_TEST)
	$(CC) $(TM_ASAN) -O1 tests/texmem/test_rec.c src/exec/xn_mc2rec.c -lpthread -o $(TM_TEST)/test_rec
	$(TM_RUSTC) tests/texmem/replay_rec.rs -o $(TM_TEST)/replay_rec
	$(TM_TEST)/test_rec $(TM_TEST)
	$(TM_TEST)/replay_rec $(TM_TEST)
texmem_replay_neg: | $(BUILD)
	python3 tests/texmem/replay_mutants.py $(TM_TEST)/mutants
texmem_tex: | $(BUILD)
	@mkdir -p $(TM_TEST)
	$(TM_RUSTC) --crate-type staticlib -C panic=abort tests/texmem/jobs_lib.rs -o $(TM_TEST)/libjobs.a
	$(CC) $(TM_ASAN) -O2 tests/texmem/test_tm_tex.c src/tex/xn_tm_tex.c src/tex/tex_layout.c src/tex/tex_format.c src/exec/xn_bc.c src/exec/exec_check.c $(TM_TEST)/libjobs.a -lpthread -o $(TM_TEST)/test_tm_tex
	cd $(TM_TEST) && rm -f tex?.log && { printf '%s\n' 0 1 2 3 4 5 6 7 | xargs -P4 -I% sh -c './test_tm_tex % 8 > tex%.log 2>&1'; r=$$?; tail -n 8 tex?.log; exit $$r; }
texmem_check: | $(BUILD)
	@mkdir -p $(TM_TEST)
	$(CC) $(TM_ASAN) -O1 tests/texmem/test_tm_check.c src/exec/xn_tm_check.c src/exec/xn_h.c -lpthread -o $(TM_TEST)/test_tm_check
	$(TM_TEST)/test_tm_check 2> $(TM_TEST)/check.log || { cat $(TM_TEST)/check.log; exit 1; }
# Direct writing (include/xn_tm_direct.h): the layout against the GPU's records, and the shader's own text run on the CPU.
TM_CXX := clang++ -arch arm64 -mmacosx-version-min=26.4 -std=c++20 -g -O2 -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-unknown-attributes -Wno-ignored-attributes -Wno-unknown-pragmas -Iinclude -Isrc/tex
texmem_direct: | $(BUILD)
	@mkdir -p $(TM_TEST)
	$(TM_RUSTC) tests/texmem/direct.rs -o $(TM_TEST)/direct
	$(TM_TEST)/direct tools/memory_runs/directfill/run1.txt
	$(CC) $(TM_ASAN) tests/texmem/direct_text.c src/tex/xn_tm_direct.c src/tex/tex_layout.c src/tex/tex_format.c -o $(TM_TEST)/direct_text
	ASAN_OPTIONS=symbolize=0 $(TM_TEST)/direct_text > $(TM_TEST)/tm_direct.inc
	$(TM_RUSTC) --crate-type staticlib -C panic=abort tests/texmem/jobs_lib.rs -o $(TM_TEST)/libjobs_direct.a
	for f in tex/xn_tm_direct tex/xn_tm_tex tex/tex_layout tex/tex_format; do $(CC) $(TM_ASAN) -O2 -c src/$$f.c -o $(TM_TEST)/direct_$$(basename $$f).o || exit 1; done
	$(TM_CXX) -I$(TM_TEST) tests/texmem/test_direct.cpp $(TM_TEST)/direct_xn_tm_direct.o $(TM_TEST)/direct_xn_tm_tex.o $(TM_TEST)/direct_tex_layout.o $(TM_TEST)/direct_tex_format.o $(TM_TEST)/libjobs_direct.a -lpthread -o $(TM_TEST)/test_direct
	ASAN_OPTIONS=symbolize=0 UBSAN_OPTIONS=symbolize=0 $(TM_TEST)/test_direct
texmem_direct_neg: texmem_direct
	python3 tests/texmem/direct_mutants.py $(TM_TEST)/direct_mutants
texmem_ended: | $(BUILD)
	mkdir -p $(TM_TEST)
	$(TM_RUSTC) --test tests/texmem/ended.rs -o $(TM_TEST)/ended
	$(TM_TEST)/ended
.PHONY: texmem_direct texmem_direct_neg
# Places for small read-only textures in shared heaps: random runs against a plain GPU; every rule taken out once; how much
# of the heaps stays free after a flight (sizes prints, it judges nothing).
places: | $(BUILD)
	@mkdir -p $(BUILD)/places
	$(TM_RUSTC) tests/places/model.rs -o $(BUILD)/places/model
	$(BUILD)/places/model --seeds 200000
	$(TM_RUSTC) tests/places/load.rs -o $(BUILD)/places/load
	$(BUILD)/places/load --check
	$(TM_RUSTC) tests/places/search.rs -o $(BUILD)/places/search
	$(BUILD)/places/search
places_neg: | $(BUILD)
	python3 tests/places/mutants.py $(BUILD)/places/mutants
places_sizes: | $(BUILD)
	@mkdir -p $(BUILD)/places
	$(TM_RUSTC) tests/places/sizes.rs -o $(BUILD)/places/sizes
	$(BUILD)/places/sizes
.PHONY: places places_neg places_sizes
# The counts of the [TM_LEVELS] line: known numbers, against a plain count, planted faults, and the time with 85,000 records.
texmem_levels: | $(BUILD)
	mkdir -p $(TM_TEST)
	rustc +1.100.0 --edition 2024 -D warnings -O --test tests/texmem/levels.rs -o $(TM_TEST)/levels
	$(TM_TEST)/levels --test-threads=1 --nocapture
	python3 tests/texmem/levels_mutants.py $(TM_TEST)/levels_mutants
.PHONY: texmem_replay texmem_replay_neg texmem_tex texmem_check texmem_ended texmem_levels

$(BUILD)/test_rawpages_gpuc: tests/unit/test_rawpages_gpuc.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/gpuc tests/unit/test_rawpages_gpuc.c $(SHADER_LIB) -lz -o $@

rawpages_gpuc: $(BUILD)/test_rawpages_gpuc

# R86-20b-1: 64-bit (RG32) image atomics through gpuc (MSL ulong atomic_max, fail-closed glc, MSC LEGACY_ONLY ABI),
# CPU only. Needs the worklist: make atom64_gpuc ATOM64_CORPUS=<scratch/cache/worklist.xnw>.
$(BUILD)/test_atom64_gpuc: tests/unit/test_atom64_gpuc.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/test_atom64_gpuc.c $(SHADER_LIB) -lz -lpthread -o $@

# R86-47a: gpuc correctness cases (LDS d16 / pk inline ints / get_lod 2D-array / tg64 block-0 constants / interp_f16) on
# synthetic programs through gpuc1, gpuc2 (strict) and MSC; CPU only, no corpus.
$(BUILD)/test_gpuc_r86_47a: tests/unit/test_gpuc_r86_47a.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/test_gpuc_r86_47a.c $(SHADER_LIB) -lz -lpthread -o $@

.PHONY: gpuc_r86_47a
gpuc_r86_47a: $(BUILD)/test_gpuc_r86_47a
	@$(BUILD)/test_gpuc_r86_47a

# R86-47b: gpuc despill passes (DXIL per-block value numbering, PHI predecessor-edge demand, v_mul_legacy zero-sign
# fixpoint) on synthetic DXIL / V2 IR, CPU only, no corpus: make gpuc_despill.
# A branch in a jump table tests the lane's own mask where the question to the wave is not written (e2FmtCond, emit2.c). A second build has the old fault back: both programs must notice it. CPU only.
$(BUILD)/test_branch_mask: tests/unit/test_branch_mask.c src/gpuc/v2/emit2.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc $< $(SHADER_LIB) -lz -lpthread -o $@
	sed 's/^              e2FmtCond(e, u, ut, ucb);/              e2FmtVal(e, e->fn->args[ut->arg_off], ucb);/' src/gpuc/v2/emit2.c > $(BUILD)/branch_mask_old.c
	! cmp -s src/gpuc/v2/emit2.c $(BUILD)/branch_mask_old.c
	$(CC) $(GPUC_FLAGS) -Isrc/gpuc/v2 -c $(BUILD)/branch_mask_old.c -o $(BUILD)/branch_mask_old.o
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc $< $(BUILD)/branch_mask_old.o $(SHADER_LIB) -lz -lpthread -o $@_old
# SHADER_FORM_VIEW: every read has its own picture's handle, fetched behind its own row (test_view_once.c), and four planted faults: never fetched, another row's, without the question for row 0, a read with another handle.
$(BUILD)/test_view_once: tests/unit/test_view_once.c src/gpuc/v2/emit2.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc $< $(SHADER_LIB) -lz -lpthread -o $@
	sed 's/if (e2ViewOnce(e, in->dst, 2u))/if (0)/' src/gpuc/v2/emit2.c > $(BUILD)/view_once_neg1.c
	sed 's/!= 0u ? VIEWS_U\[%s\]\.read : 0ul/!= 0u ? VIEWS_U[%s ^ 1u].read : 0ul/' src/gpuc/v2/emit2.c > $(BUILD)/view_once_neg2.c
	sed 's/"_vh%u = %s != 0u ? VIEWS_U/"_vh%u = %s != 1u ? VIEWS_U/' src/gpuc/v2/emit2.c > $(BUILD)/view_once_neg3.c
	sed 's/"_vh%u != 0ul", view_v)/"_vh%u != 0ul", view_v + 7u)/' src/gpuc/v2/emit2.c > $(BUILD)/view_once_neg4.c
	for k in 1 2 3 4; do ! cmp -s src/gpuc/v2/emit2.c $(BUILD)/view_once_neg$$k.c && $(CC) $(GPUC_FLAGS) -Wno-error -Isrc/gpuc/v2 -c $(BUILD)/view_once_neg$$k.c -o $(BUILD)/view_once_neg$$k.o && \
	  $(CC) $(CFLAGS) -Werror -Isrc/gpuc $< $(BUILD)/view_once_neg$$k.o $(SHADER_LIB) -lz -lpthread -o $@_neg$$k || exit 1; done
.PHONY: view_once
view_once: $(BUILD)/test_view_once
	@$(BUILD)/test_view_once
	@for k in 1 2 3 4; do $(BUILD)/test_view_once_neg$$k | grep "WRONG$$" | head -1 | grep . || { echo "FAIL planted fault $$k is not noticed"; exit 1; }; echo "PASS planted fault $$k is noticed"; done
# SHADER_FORM_OWN on our Metal text: which questions go, which have to stay (test_own_text.c), and three planted faults. CPU only.
$(BUILD)/test_own_text: tests/unit/test_own_text.c src/gpuc/v2/emit2.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc $< $(SHADER_LIB) -lz -lpthread -o $@
	sed 's/^  if (e->promote_blk && e->promote_blk\[blk\] && e->skip_any .*$$/  (void)blk;/' src/gpuc/v2/emit2.c > $(BUILD)/own_text_neg1.c
	sed 's/^    if (own\[id\]) promote_blk\[b\] = skip_any\[id\] = 1u;/    if (own[id]) skip_any[id] = 1u;/' src/gpuc/v2/emit2.c > $(BUILD)/own_text_neg2.c
	sed 's/^    if (own\[id\]) promote_blk/    if (fn->insts[id].kind == V2_OP_ANY) promote_blk/' src/gpuc/v2/emit2.c > $(BUILD)/own_text_neg3.c
	for k in 1 2 3; do ! cmp -s src/gpuc/v2/emit2.c $(BUILD)/own_text_neg$$k.c && $(CC) $(GPUC_FLAGS) -Wno-error -Isrc/gpuc/v2 -c $(BUILD)/own_text_neg$$k.c -o $(BUILD)/own_text_neg$$k.o && \
	  $(CC) $(CFLAGS) -Werror -Isrc/gpuc $< $(BUILD)/own_text_neg$$k.o $(SHADER_LIB) -lz -lpthread -o $@_neg$$k || exit 1; done
.PHONY: own_text
own_text: $(BUILD)/test_own_text
	@$(BUILD)/test_own_text
	@for k in 1 2 3; do $(BUILD)/test_own_text_neg$$k | grep "WRONG$$" | head -1 | grep . || { echo "FAIL planted fault $$k is not noticed"; exit 1; }; echo "PASS planted fault $$k is noticed"; done
.PHONY: branch_mask
branch_mask: $(BUILD)/test_branch_mask
	@$(BUILD)/test_branch_mask
	@for p in one two; do $(BUILD)/test_branch_mask_old | grep -q "^FAIL $$p" || { echo "FAIL the planted fault is not noticed in program $$p"; exit 1; }; done; echo "PASS the planted fault is noticed in both programs"
$(BUILD)/test_gpuc_despill: tests/unit/test_gpuc_despill.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/test_gpuc_despill.c $(SHADER_LIB) -lz -lpthread -o $@

.PHONY: gpuc_despill
gpuc_despill: $(BUILD)/test_gpuc_despill
	@$(BUILD)/test_gpuc_despill

# R86-61: EXEC demand through PSEL (+ cross-lane / loop / returning-atomic negatives), component-level CB_LOAD reuse,
# late interpolation-plane placement (gpuc2LateIpSplice), on synthetic V2 IR / MSL text; CPU only: make gpuc_r86_61.
$(BUILD)/test_gpuc_r86_61: tests/unit/test_gpuc_r86_61.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/test_gpuc_r86_61.c $(SHADER_LIB) -lz -lpthread -o $@

# The light beam shader's faster text (gpucLightBeamsText); CPU only. The blob of the shader comes from the game, so it is an argument: make light_beams [BLOB=<file>]
$(BUILD)/test_light_beams: tests/unit/test_light_beams.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/test_light_beams.c $(SHADER_LIB) -lz -lpthread -o $@

.PHONY: light_beams
light_beams: $(BUILD)/test_light_beams
	@$(BUILD)/test_light_beams $(BLOB)

.PHONY: gpuc_r86_61
gpuc_r86_61: $(BUILD)/test_gpuc_r86_61
	@$(BUILD)/test_gpuc_r86_61

# R86-69: single bundled compiler + exec wave (GLOBAL_HEAP split, min_bytes, optMulLegacy UNORM/SNORM,
# DX_ATOM_U32_ONLY, Bug 3A atom64 & Bug 3B vertex 1-lane wave), ASan/UBSan + --neg; CPU only: make gpuc_r86_69.
# Reads of a buffer whose data format is known only at run time (LEAN_TABLE, dxil_emit.c), and stores: the lookup in a table against the code for all formats, bit for bit, with planted faults. CPU only.
# xn_heavy.h, the table of single shaders. HEAVY_CODE=<folder>: also with the game's code recorded there. CPU only.
$(BUILD)/test_cut: tests/unit/test_cut.c src/gpuc/compile/cut.h | $(BUILD)
	$(CC) $(XN_TEST_TMP_FLAGS) -arch arm64 -mmacosx-version-min=26.4 -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror tests/unit/test_cut.c -o $@
.PHONY: test_cut
test_cut: $(BUILD)/test_cut
	@$<

# Does the GPU number a group's threads as the compute shaders need it (exec_lane_order.h)? The decision, CPU only; "build/test_lane_order gpu" also asks this GPU (through the queue).
$(BUILD)/test_lane_order: tests/unit/test_lane_order.m src/exec/exec_lane_order.h src/exec/exec_lane_order.inc | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(OBJC_ARC)) tests/unit/test_lane_order.m -framework Foundation -framework Metal -o $@
.PHONY: test_lane_order
test_lane_order: $(BUILD)/test_lane_order
	@$<
	@$< text > $(BUILD)/lane_order.metal && $< text plant > $(BUILD)/lane_order_plant.metal && for k in lane_order lane_order_plant; do xcrun metal -Wall -Werror -c $(BUILD)/$$k.metal -o $(BUILD)/$$k.air || exit 1; done && echo "the question compiles"

# The game's constant buffers in Metal's constant memory (compile/constmem.h): the change of a library's text. CPU only.
$(BUILD)/test_constmem: tests/unit/test_constmem.c src/gpuc/compile/constmem.h | $(BUILD)
	$(CC) $(XN_TEST_TMP_FLAGS) -arch arm64 -mmacosx-version-min=26.4 -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror tests/unit/test_constmem.c -o $@
.PHONY: test_constmem
test_constmem: $(BUILD)/test_constmem
	@$<

$(BUILD)/test_heavy: tests/unit/test_heavy.c include/xn_heavy.h include/shader.h src/gpuc/compile/stated.h src/gfx/form_facts.tsv | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_heavy.c -o $@
.PHONY: test_heavy
# What a game without XNATIVE_HEAVY=1 takes from the lists of facts is still version 73's.
.PHONY: test_facts_mark
test_facts_mark:
	@python3 -B tests/unit/test_facts_mark.py
test_heavy: $(BUILD)/test_heavy
	@XNATIVE_HEAVY=1 $(BUILD)/test_heavy $(HEAVY_CODE)
$(BUILD)/test_format_table: tests/unit/test_format_table.c $(GPUC_DIR)/backend/dxil_emit.c $(GPUC_DIR)/backend/dxil_bc.c $(GPUC_DIR)/backend/dxil_fmt.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(filter-out -std=c11,$(CFLAGS)) -std=c2x -Wno-format-nonliteral -ffp-contract=off -Isrc/gpuc tests/unit/test_format_table.c $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_format_table
test_format_table: $(BUILD)/test_format_table
	@$(BUILD)/test_format_table
	@out=$$($(BUILD)/test_format_table --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'format_table --neg: ALL '

$(BUILD)/test_gpuc_r86_69: tests/unit/test_gpuc_r86_69.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Werror -Isrc/gpuc -Isrc/exec tests/unit/test_gpuc_r86_69.c $(SHADER_LIB) -lz -lpthread -o $@

# Waves that end while others of their group still meet at barriers (dxilCountRetiredWaves): random programs run thread by thread, and planted faults. CPU only.
$(BUILD)/test_barrier_rounds: tests/unit/test_barrier_rounds.c tests/unit/dxil_threads.h include/xn_rounds.h $(GPUC_DIR)/backend/dxil_bc.c $(GPUC_DIR)/backend/dxil_bc.h | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Werror -I$(GPUC_DIR)/backend tests/unit/test_barrier_rounds.c -o $@
.PHONY: test_barrier_rounds
test_barrier_rounds: $(BUILD)/test_barrier_rounds
	@$(BUILD)/test_barrier_rounds
# Selects and phis of 32 bits that only carry two 16-bit halves (dxilSplitHalves): random programs run as they were and after the pass, and planted faults. CPU only.
$(BUILD)/test_half_pairs: tests/unit/test_half_pairs.c tests/unit/dxil_threads.h $(GPUC_DIR)/backend/dxil_bc.c $(GPUC_DIR)/backend/dxil_bc.h | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Werror -I$(GPUC_DIR)/backend tests/unit/test_half_pairs.c -o $@
.PHONY: test_half_pairs
test_half_pairs: $(BUILD)/test_half_pairs
	@$(BUILD)/test_half_pairs
# Questions between the two halves of a 64-lane wave that meet once instead of twice (dxilAskOnce): random programs run as they were and after the pass, and planted faults. CPU only.
$(BUILD)/test_ask_once: tests/unit/test_ask_once.c tests/unit/dxil_threads.h $(GPUC_DIR)/backend/dxil_bc.c $(GPUC_DIR)/backend/dxil_bc.h | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Werror -I$(GPUC_DIR)/backend tests/unit/test_ask_once.c -o $@
.PHONY: test_ask_once
test_ask_once: $(BUILD)/test_ask_once
	@$(BUILD)/test_ask_once
# Two lanes in one thread: no step may be shared by them that depends on a lane's own value. CPU only. LANE_PAIRS_BLOBS=<folder of <hash>.<g|c>.bin> adds the game's own programs.
$(BUILD)/test_tex_fence: tests/unit/test_tex_fence.c $(GPUC_DIR)/backend/dxil_emit.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/gpuc -DshaderCompileMetalWithFingerprint=lanePairsNoText -c $(GPUC_DIR)/compile/compile.c -o $(BUILD)/test_tex_fence_compile.o
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc tests/unit/test_tex_fence.c $(BUILD)/test_tex_fence_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_tex_fence
test_tex_fence: $(BUILD)/test_tex_fence
	@$(BUILD)/test_tex_fence
$(BUILD)/test_lane_pairs: tests/unit/test_lane_pairs.c $(GPUC_DIR)/backend/dxil_emit.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/gpuc -DshaderCompileMetalWithFingerprint=lanePairsNoText -c $(GPUC_DIR)/compile/compile.c -o $(BUILD)/test_lane_pairs_compile.o
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc tests/unit/test_lane_pairs.c $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_lane_pairs
test_lane_pairs: $(BUILD)/test_lane_pairs
	@$(BUILD)/test_lane_pairs $(if $(LANE_PAIRS_BLOBS),--blobs $(LANE_PAIRS_BLOBS))
	@$(BUILD)/test_lane_pairs --neg

# The halves of a 64-lane wave may run apart (halves2.c). Seven builds against a copy with a planted fault. HALVES_BLOBS: a file with paths of <hash>.c.bin.
$(BUILD)/test_halves: tests/unit/test_halves.c tests/unit/lane_sim.h tests/unit/plant_halves.sh $(GPUC_DIR)/v2/halves2.c $(BUILD)/test_lane_pairs $(SHADER_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc/gpuc -Isrc/gpuc/v2 $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@
	for k in 1 2 3 4 5 6 7; do ./tests/unit/plant_halves.sh $$k $(BUILD)/plant_halves$$k && $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -I$(BUILD)/plant_halves$$k -Iinclude -Isrc/gpuc -Isrc/gpuc/v2 $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@_neg$$k || exit 1; done
halves: $(BUILD)/test_halves
	$(BUILD)/test_halves $(if $(HALVES_BLOBS),--blobs $(HALVES_BLOBS))
	for k in 1 2 3 4 5 6 7; do $(BUILD)/test_halves_neg$$k --neg || exit 1; done
.PHONY: halves
# Questions for the first lane that is on, answered beforehand (SHADER_FORM_FIRST, first2.c), on random small programs, lane by lane; --neg leaves one check out at a time. CPU only.
$(BUILD)/test_first: tests/unit/test_first.c $(GPUC_DIR)/v2/first2.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc -Isrc/gpuc/v2 $< $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_first
test_first: $(BUILD)/test_first
	@$(BUILD)/test_first
	@$(BUILD)/test_first --neg
# One console lane a thread: which questions to the wave may go (v2Alone, alone2.c), on small programs with known answers; --neg leaves one check of the proof out at a time. CPU only.
$(BUILD)/test_alone: tests/unit/test_alone.c $(GPUC_DIR)/backend/dxil_emit.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/gpuc -DshaderCompileMetalWithFingerprint=alonePairsNoText -c $(GPUC_DIR)/compile/compile.c -o $(BUILD)/test_alone_compile.o
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc tests/unit/test_alone.c $(BUILD)/test_alone_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_alone
# A form whose output changed while its number in the cache key (gfx_pso.c) did not; after raising a number: make form_versions. CPU only.
$(BUILD)/test_form_versions: tests/unit/test_form_versions.c tests/unit/test_alone.c $(BUILD)/test_alone $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc $< $(BUILD)/test_alone_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_form_versions form_versions
test_form_versions: $(BUILD)/test_form_versions
	@$(BUILD)/test_form_versions src/gfx/gfx_pso.c tests/unit/form_versions.txt
	@$(BUILD)/test_form_versions src/gfx/gfx_pso.c tests/unit/form_versions.txt --neg
form_versions: $(BUILD)/test_form_versions
	@$(BUILD)/test_form_versions src/gfx/gfx_pso.c tests/unit/form_versions.txt --write
# The old multiply without its test for 0 where only a picture's coordinate sees the sign of zero (optZeroSignUse, opt2.c). CPU only.
$(BUILD)/test_zero_sign: tests/unit/test_zero_sign.c tests/unit/test_alone.c $(BUILD)/test_alone $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc $< $(BUILD)/test_alone_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_zero_sign
test_zero_sign: $(BUILD)/test_zero_sign
	@$(BUILD)/test_zero_sign
# Which plain waits become a fence with proven forms on (waitsForLoadsOnly, compile.c); --neg leaves one check out at a time. CPU only.
$(BUILD)/test_load_waits: tests/unit/test_load_waits.c $(BUILD)/test_alone $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc $< $(BUILD)/test_alone_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_load_waits
test_load_waits: $(BUILD)/test_load_waits
	@$(BUILD)/test_load_waits
	@$(BUILD)/test_load_waits --neg
# Loops written out (programUnroll, unroll.c); --neg plants a fault in the count of turns. CPU only.
$(BUILD)/test_unroll: tests/unit/test_unroll.c $(BUILD)/test_alone $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc $< $(BUILD)/test_alone_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_unroll
test_unroll: $(BUILD)/test_unroll
	@$(BUILD)/test_unroll
	@$(BUILD)/test_unroll --neg
test_alone: $(BUILD)/test_alone
	@$(BUILD)/test_alone
	@$(BUILD)/test_alone --neg

# Pixel programs: where "is my quad alive" may go (v2QuadsDead, quads2.c), on small programs with known answers; --neg leaves one check of the proof out at a time. CPU only.
$(BUILD)/test_quads: tests/unit/test_quads.c $(GPUC_DIR)/backend/dxil_emit.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/gpuc -DshaderCompileMetalWithFingerprint=quadsNoText -c $(GPUC_DIR)/compile/compile.c -o $(BUILD)/test_quads_compile.o
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc tests/unit/test_quads.c $(BUILD)/test_quads_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_quads
test_quads: $(BUILD)/test_quads
	@$(BUILD)/test_quads
	@$(BUILD)/test_quads --neg
# A row of a texture table is read once in the proven pixel form (v2RowsOnce, opt2.c); --neg leaves one condition out at a time. CPU only.
$(BUILD)/test_rows: tests/unit/test_rows.c $(GPUC_DIR)/backend/dxil_emit.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/gpuc -DshaderCompileMetalWithFingerprint=rowsNoText -c $(GPUC_DIR)/compile/compile.c -o $(BUILD)/test_rows_compile.o
	$(CC) $(CFLAGS) -O1 -g -Werror -Isrc/gpuc tests/unit/test_rows.c $(BUILD)/test_rows_compile.o $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_rows
test_rows: $(BUILD)/test_rows
	@$(BUILD)/test_rows
	@$(BUILD)/test_rows --neg

.PHONY: gpuc_r86_69
gpuc_r86_69: $(BUILD)/test_gpuc_r86_69
	@$(BUILD)/test_gpuc_r86_69
	@$(BUILD)/test_gpuc_r86_69 --neg

# R86-24b (WP-B L2 / L5): img_wr_static proof vs slot tables / MSC ABI UAVs, and the RB-1b slot mark at every legacy image
# write, over a worklist, CPU only (`xcrun metal` for --real N). make rb_ls_gpuc RB_LS_CORPUS=<worklist_r85_prewarm.xnw>.
$(BUILD)/test_rb_ls_gpuc: tests/unit/test_rb_ls_gpuc.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/test_rb_ls_gpuc.c $(SHADER_LIB) -lz -lpthread -o $@

rb_ls_gpuc: $(BUILD)/test_rb_ls_gpuc
	@$(BUILD)/test_rb_ls_gpuc --corpus $(RB_LS_CORPUS) --real 3
	@out=$$($(BUILD)/test_rb_ls_gpuc --corpus $(RB_LS_CORPUS) --neg --limit 400 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'rb_ls_gpuc --neg: ALL '

# GPU probes U-GPU-1/2/3 (run only through `xn gpu`, MTL_DEBUG_LAYER=1; it refuses Metal without the lease). Not L0.
$(BUILD)/test_conservative: tests/unit/test_conservative.m $(SHADER_LIB) src/gpuc/compile/gpuc.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Iinclude -Isrc/gpuc -Isrc/gpuc/compile $< $(SHADER_LIB) -lz -framework Foundation -framework Metal -o $@

# The layers of the light grid passes (vertex.c gridLayersText, src/exec/xn_grid_layers.inc): the generator's text, CPU only (`xcrun metal` is the offline compiler; no GPU).
# GRID_LAYERS_BLOBS=<folder with the game's <hash>.g.bin> adds the game's own light and fog volume programs.
# Shader versions with fixed formats: which facts are taken, what may come out, the check at the bind, giving up. No GPU, no shaders of the game.
$(BUILD)/test_class_facts: tests/unit/test_class_facts.c src/gfx/gfx_class_facts.h src/exec/exec_class_facts.h $(GPUC_DIR)/v2/access2.h $(GPUC_DIR)/backend/dxil_abi.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Iinclude -Isrc/gpuc -Isrc/gfx -Isrc/exec tests/unit/test_class_facts.c -o $@
.PHONY: test_class_facts
test_class_facts: $(BUILD)/test_class_facts
	@$(BUILD)/test_class_facts
	@for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do $(BUILD)/test_class_facts --fault $$k > /dev/null 2>&1; [ $$? -eq 1 ] || { echo "test_class_facts: the planted fault $$k was NOT noticed"; exit 1; }; done; echo "test_class_facts: the fourteen planted faults were noticed"

# READY_AT_FRAME: a version of a pipeline that becomes ready counts from the start of a picture, and what WAIT_CHECK then excuses. No GPU.
$(BUILD)/test_ready_at_frame: tests/unit/test_ready_at_frame.c src/exec/exec_ready_at_frame.h src/exec/exec_class_facts.h src/exec/exec_native_bind.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_ready_at_frame.c -o $@
.PHONY: test_ready_at_frame
test_ready_at_frame: $(BUILD)/test_ready_at_frame
	@$(BUILD)/test_ready_at_frame
	@for k in 1 2 3 4 5 6 7 8 9 10 11 12; do $(BUILD)/test_ready_at_frame --fault $$k > /dev/null 2>&1; [ $$? -eq 1 ] || { echo "test_ready_at_frame: the planted fault $$k was NOT noticed"; exit 1; }; done; echo "test_ready_at_frame: the twelve planted faults were noticed"

# XNATIVE_LEARN_FACTS: the list of facts a computer learns from its own games. No GPU.
$(BUILD)/test_learn_facts: tests/unit/test_learn_facts.c src/exec/exec_native_bind.c src/exec/exec_native_bind.h src/exec/exec_class_facts.h $(GPUC_DIR)/v2/access2.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_learn_facts.c src/exec/exec_native_bind.c -lpthread -o $@
# The step from what a game learned into src/gfx/slot_facts.tsv (tools/learned_facts.py), on made-up lists.
.PHONY: test_learned_facts
test_learned_facts:
	@python3 -B tests/unit/test_learned_facts.py
.PHONY: test_learn_facts
test_learn_facts: $(BUILD)/test_learn_facts
	@$(BUILD)/test_learn_facts
	@for k in 1 2 3 4; do $(BUILD)/test_learn_facts --fault $$k > /dev/null 2>&1; [ $$? -eq 1 ] || { echo "test_learn_facts: the planted fault $$k was NOT noticed"; exit 1; }; done; echo "test_learn_facts: the four planted faults were noticed"

$(BUILD)/test_grid_layers: tests/unit/test_grid_layers.c $(SHADER_LIB) src/gpuc/compile/gpuc.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c2x -O2 -Wall -Wextra -Werror -Wno-format-nonliteral -Iinclude -I$(GPUC_DIR) -I$(GPUC_DIR)/compile $< $(SHADER_LIB) -lz -lpthread -o $@

.PHONY: test_grid_layers
test_grid_layers: $(BUILD)/test_grid_layers
	@mkdir -p $(BUILD)/test_grid_layers.tmp
	@$(BUILD)/test_grid_layers --keep $(BUILD)/test_grid_layers.tmp $(if $(GRID_LAYERS_BLOBS),--blobs $(GRID_LAYERS_BLOBS))
	@for k in 1 2 3 4; do $(BUILD)/test_grid_layers --fault $$k > /dev/null 2>&1; [ $$? -eq 1 ] || { echo "test_grid_layers: the planted fault $$k was NOT noticed"; exit 1; }; done; echo "test_grid_layers: the four planted faults were noticed"

$(BUILD)/test_atom64_gpu: tests/unit/test_atom64_gpu.m | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror $< -framework Foundation -framework Metal -o $@

# R86-26: the MSC metallib AIR is counted with air-objdump (Metal toolchain cryptex, CPU only) when present;
# ATOM64_MSC_CORPUS="<worklist> ..." adds the full-corpus --msc-corpus check of every atom64 stage through MSC 4.0.4.
ATOM64_OBJDUMP ?= $(lastword $(wildcard /var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain*/Metal.xctoolchain/usr/bin/air-objdump))
ATOM64_OD = $(if $(ATOM64_OBJDUMP),--objdump $(ATOM64_OBJDUMP))
atom64_gpuc: $(BUILD)/test_atom64_gpuc
	@$(BUILD)/test_atom64_gpuc --corpus $(ATOM64_CORPUS) $(ATOM64_OD)
	@out=$$($(BUILD)/test_atom64_gpuc --corpus $(ATOM64_CORPUS) $(ATOM64_OD) --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'atom64_gpuc --neg: ALL '
	@for w in $(ATOM64_MSC_CORPUS); do $(BUILD)/test_atom64_gpuc --corpus $$w $(ATOM64_OD) --msc-corpus > $(BUILD)/atom64_msc_corpus.txt; rc=$$?; tail -2 $(BUILD)/atom64_msc_corpus.txt; test "$$rc" -eq 0 || exit 1; done

# R86-24a T1-1: DXIL typed-buffer formats (MTBUF all 78 GFX10 formats vs formats.metal, fail closed > 77, dynamic V#
# DST_SEL / packed / scaled, R65 meshes through MSC). CPU only. The model runs alone; TYPED_FMT_CORPUS=<worklist.xnw>
# adds the named meshes (MSC + air-opt) and 7bf0cb2d patched to every format; TYPED_FMT_DIFF="<base> <new>" (stage
# files from `test_typed_fmt_dxil --corpus W --stages OUT`) adds the full-corpus diff.
.PHONY: typed_fmt_dxil
TYPED_FMT_ARGS = $(if $(TYPED_FMT_CORPUS),--corpus $(TYPED_FMT_CORPUS)) $(if $(TYPED_FMT_DIFF),--diff $(TYPED_FMT_DIFF))
$(BUILD)/test_typed_fmt_dxil: tests/unit/test_typed_fmt_dxil.c $(GPUC_DIR)/backend/dxil_fmt.h $(GPUC_DIR)/backend/dxil_emit.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/test_typed_fmt_dxil.c $(SHADER_LIB) -lz -lpthread -o $@

typed_fmt_dxil: $(BUILD)/test_typed_fmt_dxil
	@$(BUILD)/test_typed_fmt_dxil $(TYPED_FMT_ARGS)
	@out=$$($(BUILD)/test_typed_fmt_dxil $(TYPED_FMT_ARGS) --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'typed_fmt_dxil --neg: ALL '

# MC2-CUTOVER WP3 GPU fixture A-WRITESET (run only through `xn gpu`; it refuses Metal without the lease). Not L0.
$(BUILD)/test_wset_gpu: tests/unit/test_wset_gpu.m $(SHADER_LIB) $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o include/xn_rawpages.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Iinclude tests/unit/test_wset_gpu.m $(SHADER_LIB) $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o -lz -framework Foundation -framework Metal -framework QuartzCore -o $@

wset_gpu: $(BUILD)/test_wset_gpu

# Use ./xn test gt1_alias to check dense buffer aliases and conditional exports under the GPU lease.
$(BUILD)/test_gt1_alias: tests/unit/test_gt1_alias.m | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror tests/unit/test_gt1_alias.m -framework Foundation -framework Metal -o $@

gt1_alias: $(BUILD)/test_gt1_alias

# MC2-WP3b GPU fixture A-WSOP (op masks under GPU contention); `xn check --only wsop_gpu` (gpu tier) runs it.
$(BUILD)/test_wsop_gpu: tests/unit/test_wsop_gpu.m $(SHADER_LIB) $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o include/xn_rawpages.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Iinclude tests/unit/test_wsop_gpu.m $(SHADER_LIB) $(OBJ)/xn_rawpages.o $(OBJ)/xn_mc2rec.o -lz -framework Foundation -framework Metal -o $@
wsop_gpu: $(BUILD)/test_wsop_gpu

# The slot manifest test must detect changes to the generated header.
SLOT_MANIFEST_DEPS := tests/unit/test_slot_manifest.c include/xn_slot_manifest.h

$(BUILD)/test_slot_manifest: $(SLOT_MANIFEST_DEPS) | $(BUILD)
	$(CC) $(CFLAGS) tests/unit/test_slot_manifest.c -o $@

$(BUILD)/test_slot_manifest_TruncateWait64: $(SLOT_MANIFEST_DEPS) | $(BUILD)
	$(CC) $(CFLAGS) -DXN_MUTANT_TruncateWait64 tests/unit/test_slot_manifest.c -o $@

$(BUILD)/test_slot_manifest_DecodeSyncAsFlush: $(SLOT_MANIFEST_DEPS) | $(BUILD)
	$(CC) $(CFLAGS) -DXN_MUTANT_DecodeSyncAsFlush tests/unit/test_slot_manifest.c -o $@

slot_manifest: $(BUILD)/test_slot_manifest $(BUILD)/test_slot_manifest_TruncateWait64 $(BUILD)/test_slot_manifest_DecodeSyncAsFlush

$(BUILD)/test_slot_manifest_tsan: $(SLOT_MANIFEST_DEPS) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude tests/unit/test_slot_manifest.c -lpthread -o $@

unit_p3: $(BUILD)/test_gfx_console $(BUILD)/test_auto_precompile $(BUILD)/test_app_io $(BUILD)/test_scale $(BUILD)/test_fg_guard $(BUILD)/test_fg_dump $(BUILD)/test_dark_watch $(BUILD)/test_flash_watch $(BUILD)/test_fg_motion_gate $(BUILD)/test_fg_cam $(BUILD)/test_p2_fuse_math $(BUILD)/test_hdr $(BUILD)/test_p2_tiled_math $(BUILD)/test_memguard $(BUILD)/test_flt_hist $(BUILD)/test_audit $(BUILD)/test_pso_conv_prio $(BUILD)/test_pso_conv_prio_tsan

# Giving way at the shader converter (gfxPrioLockGiveWay, gfx_pso.c convBetween, include/xn_between.h): a background
# translation in progress lets an urgent build in between two of its steps (CPU only, no Metal device).
# --neg: without the points the urgent build must wait for the whole translation (exit 1 + NEG CONTROL DETECTED). _tsan: lock module only.
$(BUILD)/test_pso_conv_giveway: tests/unit/test_pso_conv_giveway.c tests/unit/gfx_mock_backend.c src/gfx/gfx_prio_lock.h include/xn_between.h $(wildcard src/gfx/gfx_internal.h) $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx -Isrc/exec -I$(BUILD) tests/unit/test_pso_conv_giveway.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@

$(BUILD)/test_pso_conv_giveway_tsan: tests/unit/test_pso_conv_giveway.c src/gfx/gfx_prio_lock.c src/gfx/gfx_prio_lock.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -DCONV_PRIO_LOCK_ONLY -Isrc/gfx tests/unit/test_pso_conv_giveway.c src/gfx/gfx_prio_lock.c -lpthread -o $@

pso_conv_giveway: $(BUILD)/test_pso_conv_giveway $(BUILD)/test_pso_conv_giveway_tsan
	@$(BUILD)/test_pso_conv_giveway
	@$(BUILD)/test_pso_conv_giveway_tsan
	@out=$$($(BUILD)/test_pso_conv_giveway --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED URGENT WAITED BEHIND BACKGROUND'

# R86-41: shader-converter priority lock (gfx_prio_lock.c) + its gfx_pso.c wiring (CPU only, no Metal device).
# --neg: the pre-R86-41 arrival order must starve the urgent job (exit 1 + NEG CONTROL DETECTED). _tsan: lock module only.
$(BUILD)/test_pso_conv_prio: tests/unit/test_pso_conv_prio.c tests/unit/gfx_mock_backend.c src/gfx/gfx_prio_lock.h $(wildcard src/gfx/gfx_internal.h) $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Itests/unit -Isrc/gfx -Isrc/exec -I$(BUILD) tests/unit/test_pso_conv_prio.c tests/unit/gfx_mock_backend.c $(GFX_LIB) $(RA_LIB) $(OBJ)/xn_prof.o $(OBJ)/xn_audit.o $(OBJ)/xn_h.o $(OBJ)/xn_mc2rec.o $(OBJ)/xn_rawpages.o $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o -lz -lpthread -o $@

$(BUILD)/test_pso_conv_prio_tsan: tests/unit/test_pso_conv_prio.c src/gfx/gfx_prio_lock.c src/gfx/gfx_prio_lock.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -DCONV_PRIO_LOCK_ONLY -Isrc/gfx tests/unit/test_pso_conv_prio.c src/gfx/gfx_prio_lock.c -lpthread -o $@

pso_conv_prio: $(BUILD)/test_pso_conv_prio $(BUILD)/test_pso_conv_prio_tsan
	@$(BUILD)/test_pso_conv_prio
	@$(BUILD)/test_pso_conv_prio_tsan
	@out=$$($(BUILD)/test_pso_conv_prio --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED URGENT STARVATION'
	@out=$$($(BUILD)/test_pso_conv_prio --neg-r86-68b 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED R86-68B PROMOTE STARVATION'

# R86-37: XNATIVE_FLT_HIST aggregator + XNATIVE_RB_DIAG formatting (xn_prof.c alone; CPU only).
$(BUILD)/test_flt_hist: tests/unit/test_flt_hist.c src/exec/xn_prof.c include/xn_prof.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude tests/unit/test_flt_hist.c src/exec/xn_prof.c -lpthread -o $@

# R86-45: --audit tables, ranking, threads, [AUDIT_SUMMARY] format + verdict (xn_audit.c + xn_prof.c; CPU only).
$(BUILD)/test_audit: tests/unit/test_audit.c src/exec/xn_audit.c src/exec/xn_prof.c include/xn_audit.h include/xn_prof.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude tests/unit/test_audit.c src/exec/xn_audit.c src/exec/xn_prof.c -lpthread -o $@

# R86-63E: the raw-read export collector never drops a job / written id (raw_export_over_64_jobs; --neg = the old fixed arrays).
$(BUILD)/test_gfx_raw_export: tests/unit/test_gfx_raw_export.c src/gfx/gfx_raw_export.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/gfx tests/unit/test_gfx_raw_export.c -o $@

test_gfx_raw_export: $(BUILD)/test_gfx_raw_export
	@$(BUILD)/test_gfx_raw_export
	@out=$$($(BUILD)/test_gfx_raw_export --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 6/6'

audit: $(BUILD)/test_audit
	@env -u XNATIVE_AUDIT -u XNATIVE_FLT_HIST -u XNATIVE_RB_DIAG $(BUILD)/test_audit

flt_hist: $(BUILD)/test_flt_hist
	@env -u XNATIVE_FLT_HIST -u XNATIVE_RB_DIAG $(BUILD)/test_flt_hist 2>/dev/null

$(BUILD)/test_os_runtime: tests/unit/test_os_runtime.c $(OS_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -I$(OBJ) $< $(OS_LIB) -lpthread -o $@

$(BUILD)/test_os_waits: tests/unit/test_os_waits.c src/os/os_win32_internal.h $(OS_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror $< $(OS_LIB) -lpthread -o $@

$(BUILD)/test_os_waits_plant: tests/unit/test_os_waits.c src/os/os_win32_thread.c src/os/os_win32_internal.h $(OS_LIB) | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -Werror -DOS_WAIT_PLANT $< src/os/os_win32_thread.c $(OS_LIB) -lpthread -o $@

os_waits: $(BUILD)/test_os_waits $(BUILD)/test_os_waits_plant
	$(BUILD)/test_os_waits
	@for n in 1 2 3 4 6 7 12; do if $(BUILD)/test_os_waits_plant $$n > $(BUILD)/os_waits_plant.txt 2>&1; then echo "fault $$n was not caught"; exit 1; else grep -m1 FAIL $(BUILD)/os_waits_plant.txt; fi; done

.PHONY: os_pool
$(BUILD)/test_os_pool: tests/unit/test_os_pool.c src/os/os_win32_internal.h $(OS_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror $< $(OS_LIB) -lpthread -o $@

$(BUILD)/test_os_pool_plant: tests/unit/test_os_pool.c src/os/os_win32_thread.c src/os/os_win32_internal.h $(OS_LIB) | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -Werror -DOS_WAIT_PLANT $< src/os/os_win32_thread.c $(OS_LIB) -lpthread -o $@

os_pool: $(BUILD)/test_os_pool $(BUILD)/test_os_pool_plant
	$(BUILD)/test_os_pool
	@for n in 8 9 10 11; do if $(BUILD)/test_os_pool_plant $$n > $(BUILD)/os_pool_plant.txt 2>&1; then echo "fault $$n was not caught"; exit 1; else grep -m1 FAIL $(BUILD)/os_pool_plant.txt; fi; done

$(BUILD)/test_cpu_i2: tests/unit/test_i2.c tests/unit/i2_blobs.h $(CPU_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -ffp-contract=off -fwrapv -Itests/unit $< $(CPU_LIB) -lpthread -o $@

unit_p4: $(BUILD)/test_os_runtime $(BUILD)/test_cpu_i2

$(BUILD)/test_j4_os_cpu: tests/joins/j4/test_j4_os_cpu.m $(OS_LIB) $(CPU_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror $< $(OS_LIB) $(CPU_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

j4: $(BUILD)/test_j4_os_cpu

$(BUILD)/test_m30_glue: tests/unit/test_m30_glue.c $(HOST_LIB) $(OS_LIB) $(APP_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror $< $(HOST_LIB) $(OS_LIB) $(APP_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o $(FRAMEWORKS) -framework GameController -framework IOKit -lz -lpthread -o $@

unit_p5: $(BUILD)/test_m30_glue

$(BUILD)/xnative_run: $(OBJ)/fsr4.config include/xn_player_file.h include/xn_gfx_menu.h include/kid_mode.h include/xnative_codec.h include/xn_alloc_info.h include/xn_apu_blocks.h $(FSR4_OBJ) src/app/xnative_run.m src/app/second_form_try.c src/exec/xn_pass_trace.h src/app/xnative_title.inc include/xn_title_patch.h src/app/xnative_precompile_ui.m src/app/xnative_precompile_ui.h src/app/xnative_com_slot.h src/app/xnative_window.m src/app/xnative_audio_macos.m src/app/xnative_d3d12_bridge.inc src/app/xnative_control.inc include/xn_control.h include/xn_scene.h include/xn_slot_manifest.h src/app/xnative_xgr.inc src/app/xnative_wasapi.inc $(wildcard src/gfx/gfx_front.h) src/gfx/xn_tm_game.h src/exec/xn_tm_check.h src/exec/capture.h src/exec/exec_dev.h src/exec/exec_exit_drain.h src/exec/exec_maps_hold.h src/exec/exec_fg_motion_gate.h src/tex/tex_internal.h src/mem/xn_ledger.h $(OBJ)/xcap.o $(OBJ)/xcap_extract.o $(OBJ)/capture.o $(OBJ)/fcap.o $(HOST_LIB) $(OS_LIB) $(CPU_LIB) $(GFX_LIB) $(APP_LIB) $(BUILD)/libxnative_core.a $(SHADER_LIB) $(RUST_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx -Isrc/exec -Isrc/mem -Isrc/replay src/app/xnative_run.m src/app/second_form_try.c src/app/xnative_precompile_ui.m src/app/xnative_window.m src/app/xnative_audio_macos.m $(FSR4_OBJ) $(FSR4_LIBS) $(OBJ)/xcap.o $(OBJ)/xcap_extract.o $(OBJ)/capture.o $(OBJ)/fcap.o $(HOST_LIB) $(OS_LIB) $(CPU_LIB) $(GFX_LIB) $(APP_LIB) $(BUILD)/libxnative_core.a $(SHADER_LIB) $(RUST_LIB) $(FRAMEWORKS) -framework AppKit -framework AudioToolbox -framework GameController -framework IOKit -framework MetalFX -framework ImageIO -framework CoreGraphics $(OPUS_LIB) -lz -lpthread -o $@

run: $(BUILD)/xnative_run

# R86-4: standalone AppKit settings launcher (no GPU, no runtime libs). Links only the scale parser so its render-height
# labels round exactly like the runtime; `Launch Game` execve()s the sibling xnative_run.
$(BUILD)/xnative_launcher: tools/play/build_shaders.py src/app/xnative_launcher.m src/app/xn_launcher_look.inc src/app/xn_look.h include/xn_gfx_menu.h $(LAUNCH_SRC) $(LAUNCH_DEPS)
	$(CC) $(OBJC_ARC) -I$(BUILD) -Isrc/app src/app/xnative_launcher.m $(LAUNCH_SRC) $(OBJ)/app_xnative_scale.o -framework AppKit -framework QuartzCore -framework Foundation -o $@
	cp tools/play/build_shaders.py $(BUILD)/build_shaders.py   # its "Build All Shaders" looks for it beside itself

# Every XNATIVE_* name the source reads, so --env can refuse a misspelt or deleted one.
$(BUILD)/xn_env_names.h: $(wildcard include/*.h src/*/*.c src/*/*.h src/*/*.m src/*/*.mm src/*/*.inc src/*/*/*.c src/*/*/*.h src/*/*/*.rs src/*/*/*/*.rs) | $(BUILD)
	@{ echo '// Generated by the Makefile from src and include.'; echo 'static const char *const kXnEnvNames[] = {'; \
	  grep -rhoE --include='*.c' --include='*.h' --include='*.m' --include='*.mm' --include='*.inc' --include='*.rs' '"XNATIVE_[A-Z0-9_]*[A-Z0-9]"' src include | sort -u | sed 's/$$/,/'; \
	  echo '};'; } > $@.tmp && mv $@.tmp $@

launcher: $(BUILD)/xnative_launcher

$(BUILD)/j1_sample.metallib: tests/joins/j1/sample.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/j1_sample.air
	xcrun --sdk macosx metallib $(BUILD)/j1_sample.air -o $@

$(BUILD)/j1_mem_tex_exec: tests/joins/j1/j1_mem_tex_exec.m $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/j1_sample.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/j1_lifetime: tests/joins/j1/j1_lifetime.m $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

j1: $(BUILD)/j1_mem_tex_exec $(BUILD)/j1_lifetime

$(BUILD)/j2_mem_shader_exec: tests/joins/j2/j2_mem_shader_exec.m $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) $< $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

$(BUILD)/test_phase5c: tests/unit/test_phase5c.m src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/gpuc -Isrc/gpuc/compile tests/unit/test_phase5c.m $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

phase5c: $(BUILD)/test_phase5c

$(BUILD)/test_ring_pool: tests/unit/test_ring_pool.m src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec tests/unit/test_ring_pool.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

ring_pool: $(BUILD)/test_ring_pool

$(BUILD)/test_x10_residency: tests/unit/test_x10_residency.m | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror tests/unit/test_x10_residency.m -framework Foundation -framework Metal -o $@

x10_residency: $(BUILD)/test_x10_residency

$(BUILD)/views_sample.metallib: tests/unit/views_sample.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/views_sample.air
	xcrun --sdk macosx metallib $(BUILD)/views_sample.air -o $@

$(BUILD)/test_exec_p2_demat: tests/unit/test_exec_p2_demat.m src/exec/exec_dev.h src/mem/xn_ledger.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/mem tests/unit/test_exec_p2_demat.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

exec_p2_demat: $(BUILD)/test_exec_p2_demat

# The storage of a texture stays while an export from it is queued. See test_export_hold_gpu.m; GPU, under xn_lock.py gpu.
$(BUILD)/test_export_hold_gpu: tests/unit/test_export_hold_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h src/tex/xn_tm_tex.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_export_hold_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# The memory of the tickets' commands goes back, never while the GPU may still read it: test_command_memory.m; GPU, under xn_lock.py gpu.
$(BUILD)/test_command_memory: tests/unit/test_command_memory.m src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec tests/unit/test_command_memory.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@
# The same with a planted fault, early, young or unpooled: see command_mutant.py. All must fail.
$(BUILD)/test_command_memory_%: tests/unit/test_command_memory.m tests/unit/command_mutant.py src/exec/exec_dev.h $(OBJ)/exec_metal.o $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	python3 tests/unit/command_mutant.py $* $(BUILD)/exec_metal_$*.m
	$(CC) $(OBJC_ARC) -Wno-unused -Isrc/mem -Isrc/gpuc -Isrc/exec -c $(BUILD)/exec_metal_$*.m -o $(BUILD)/exec_metal_$*.o
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec tests/unit/test_command_memory.m $(BUILD)/exec_metal_$*.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@
# Thrown-out ring chunks: does their memory come back, and if not, who holds it? See test_ring_gone_gpu.m; GPU, under xn_lock.py gpu.
$(BUILD)/test_ring_gone_gpu: tests/unit/test_ring_gone_gpu.m tests/unit/mem_limit.h src/mem/xn_ledger.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_ring_gone_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# The same load, longer, below the pools' limit together: `keep shared` and `keep private`. The _neg program has a limit for each kind again and must fail.
$(BUILD)/test_ring_keep_gpu_neg: tests/unit/test_ring_gone_gpu.m tests/unit/mem_limit.h tests/unit/ring_keep_mutant.py $(OBJ)/exec_metal.o $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	python3 tests/unit/ring_keep_mutant.py $(BUILD)/exec_metal_ring_mutant.m
	$(CC) $(OBJC_ARC) -Wno-unused -Isrc/mem -Isrc/gpuc -Isrc/exec -c $(BUILD)/exec_metal_ring_mutant.m -o $(BUILD)/exec_metal_ring_mutant.o
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_ring_gone_gpu.m $(BUILD)/exec_metal_ring_mutant.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# Usage flags that come while a lazy texture gets its storage: the Metal texture must have them all (GPU lock). The _neg program looks for them only once and must fail.
$(BUILD)/test_usage_loop_gpu: tests/unit/test_usage_loop_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_usage_loop_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
$(BUILD)/test_usage_loop_gpu_neg: tests/unit/test_usage_loop_gpu.m tests/unit/mem_limit.h tests/unit/usage_loop_mutant.py $(OBJ)/exec_metal.o $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	python3 tests/unit/usage_loop_mutant.py $(BUILD)/exec_metal_usage_mutant.m
	$(CC) $(OBJC_ARC) -Wno-unused -Isrc/mem -Isrc/gpuc -Isrc/exec -c $(BUILD)/exec_metal_usage_mutant.m -o $(BUILD)/exec_metal_usage_mutant.o
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_usage_loop_gpu.m $(BUILD)/exec_metal_usage_mutant.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# Plain targets and TILES 9, under xn_lock.py gpu. The nocopy, norows, late, format and tiles variants must fail.
$(BUILD)/plain_targets_%.metallib: tests/unit/plain_targets.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -DKIND=$* -c $< -o $(BUILD)/plain_targets_$*.air
	xcrun --sdk macosx metallib $(BUILD)/plain_targets_$*.air -o $@
PLAIN_TARGETS_DEPS := tests/unit/test_plain_targets_gpu.m tests/unit/mem_limit.h include/mem.h include/exec.h include/gpu_abi.h \
                      src/exec/exec_dev.h src/exec/xn_ahead.h src/exec/xn_ticket_count.h src/exec/xn_fill_whole.h src/exec/xn_plain_targets.inc \
                      $(BUILD)/plain_targets_0.metallib $(BUILD)/plain_targets_1.metallib $(BUILD)/plain_targets_2.metallib $(BUILD)/libxnative_core.a $(RA_LIB)
$(BUILD)/test_plain_targets_gpu: $(PLAIN_TARGETS_DEPS) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
$(BUILD)/test_plain_targets_gpu_%: $(PLAIN_TARGETS_DEPS) tests/unit/plain_targets_mutant.py src/exec/exec_metal.m $(OBJ)/exec_metal.o | $(BUILD)
	python3 tests/unit/plain_targets_mutant.py $* $(BUILD)/exec_metal_plain_$*.m
	$(CC) $(OBJC_ARC) -Wno-unused -Isrc/mem -Isrc/gpuc -Isrc/exec -c $(BUILD)/exec_metal_plain_$*.m -o $(BUILD)/exec_metal_plain_$*.o
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem $< $(BUILD)/exec_metal_plain_$*.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# Textures that start at the finest named level (execTextureLazyByLevel). Run it through xn_lock.py gpu, with XNATIVE_TM_DIRECT=1 and without; --neg too.
# Does any frame show an empty or wrong level while a texture is made anew? See test_tm_frames.m; GPU, under xn_lock.py gpu.
$(BUILD)/tm_frames.metallib: tests/unit/tm_frames.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/tm_frames.air
	xcrun --sdk macosx metallib $(BUILD)/tm_frames.air -o $@
$(BUILD)/tm_frames_v.metallib $(BUILD)/tm_frames_f.metallib: $(BUILD)/tm_frames_%.metallib: tests/unit/tm_frames.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -D$(if $(filter v,$*),TM_VERTEX -Wno-unused-function,TM_FRAGMENT) -c $< -o $(BUILD)/tm_frames_$*.air
	xcrun --sdk macosx metallib $(BUILD)/tm_frames_$*.air -o $@
$(BUILD)/test_tm_frames: tests/unit/test_tm_frames.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/tm_frames.metallib $(BUILD)/tm_frames_v.metallib $(BUILD)/tm_frames_f.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_tm_frames.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
# Of an engine that leaves out early uploads although a row shows them (no_rule, below): the test also leaves out the call that the game makes
# before it writes a slot. early-upload-running must fail with this one and be right with no_rule.
$(BUILD)/test_tm_frames_no_promote: $(BUILD)/test_tm_frames_no_rule
	$(CC) $(OBJC_ARC) -Werror -DFRAMES_NO_PROMOTE -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_tm_frames.m $(BUILD)/exec_no_rule.o $(BUILD)/exec_metal_no_rule.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
# The same orders with one of the GPU's waits taken out, no_uploads, no_edits, no_moves and so on: see frames_mutant.py, which own-row order must fail with which.
$(BUILD)/test_tm_frames_no_%: tests/unit/test_tm_frames.m tests/unit/mem_limit.h tests/unit/frames_mutant.py src/exec/exec_dev.h $(OBJ)/exec.o $(OBJ)/exec_metal.o $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/tm_frames.metallib | $(BUILD)
	python3 tests/unit/frames_mutant.py $* $(BUILD)/exec_no_$*.c $(BUILD)/exec_metal_no_$*.m
	$(CC) $(CFLAGS) -Isrc/exec -c $(BUILD)/exec_no_$*.c -o $(BUILD)/exec_no_$*.o
	$(CC) $(OBJC_ARC) -Wno-unused -Isrc/mem -Isrc/gpuc -Isrc/exec -c $(BUILD)/exec_metal_no_$*.m -o $(BUILD)/exec_metal_no_$*.o
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_tm_frames.m $(BUILD)/exec_no_$*.o $(BUILD)/exec_metal_no_$*.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# Does a texture ever show another one's bytes? See test_tm_foreign.m; GPU, under xn_lock.py gpu.
$(BUILD)/tm_foreign.metallib: tests/unit/tm_foreign.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/tm_foreign.air
	xcrun --sdk macosx metallib $(BUILD)/tm_foreign.air -o $@
$(BUILD)/test_tm_foreign: tests/unit/test_tm_foreign.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/tm_foreign.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_tm_foreign.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/run_labels.metallib: tests/unit/run_labels.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/run_labels.air
	xcrun --sdk macosx metallib $(BUILD)/run_labels.air -o $@
$(BUILD)/test_run_labels_gpu: tests/unit/test_run_labels_gpu.m tests/unit/mem_limit.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/run_labels.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/mem tests/unit/test_run_labels_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
$(BUILD)/way4_check.metallib: tests/unit/way4_check.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/way4_check.air
	xcrun --sdk macosx metallib $(BUILD)/way4_check.air -o $@
$(BUILD)/test_way4_gpu: tests/unit/test_way4_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/way4_check.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_way4_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_tex_levels: tests/unit/test_tex_levels.c src/exec/xn_tex_levels.h | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@
tex_levels: $(BUILD)/test_tex_levels
	$<
	@for f in 1 2 3; do if XN_FAULT=$$f $< >/dev/null 2>&1; then echo "planted fault $$f not found"; exit 1; fi; done
# The 3D frame with the most clearing, for [TM_CLEAR]; clear_top_neg takes one piece out at a time.
$(BUILD)/test_clear_top: tests/unit/test_clear_top.c src/exec/xn_clear_top.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/exec tests/unit/test_clear_top.c -lpthread -o $@
clear_top: $(BUILD)/test_clear_top
	$(BUILD)/test_clear_top
	python3 tests/unit/test_clear_top.py $(BUILD) '$(CC) $(CFLAGS)'
.PHONY: clear_top
$(BUILD)/test_hang_names: tests/unit/test_hang_names.c src/exec/xn_hang_names.h src/exec/exec_native_bind.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/exec -Isrc/gpuc -o $@ $<
$(BUILD)/test_hang_marks: tests/unit/test_hang_marks.c src/exec/xn_hang_marks.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/exec -o $@ $<
$(BUILD)/test_hang_marks_gpu: tests/unit/test_hang_marks_gpu.m src/exec/xn_hang_marks.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -framework Foundation -framework Metal -o $@ $<
.PHONY: test_hang_marks
test_hang_marks: $(BUILD)/test_hang_marks
	$(BUILD)/test_hang_marks
.PHONY: test_hang_names
test_hang_names: $(BUILD)/test_hang_names
	$(BUILD)/test_hang_names
# [HUNT]: the line, the count of cases, the look at a ring that starts over.
$(BUILD)/test_xn_hunt: tests/unit/test_xn_hunt.c include/xn_hunt.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -o $@ $<
.PHONY: test_xn_hunt
test_xn_hunt: $(BUILD)/test_xn_hunt
	$(BUILD)/test_xn_hunt
$(OBJ)/exec.o $(OBJ)/exec_metal.o $(OBJ)/exec_rt.o $(OBJ)/exec_native_bind.o $(OBJ)/gfx_cmdlist.o $(OBJ)/gfx_queue.o $(OBJ)/gfx_resource.o $(OBJ)/xn_tm_game.o $(OBJ)/tex_store.o $(OBJ)/host_win32_core.o $(BUILD)/xnative_run: include/xn_hunt.h
$(OBJ)/exec_metal.o: src/exec/exec_hang_marks.inc src/exec/xn_hang_marks.h src/exec/exec_rt_steps.inc src/exec/exec_stall_look.inc src/exec/exec_hang_names.inc src/exec/exec_size_net.inc src/exec/xn_hang_names.h src/exec/exec_boom_jobs.inc src/exec/exec_lamp_turns.inc src/exec/exec_boom_skip.inc src/exec/xn_boom_twin.h src/exec/xn_boom_box.h src/exec/exec_waves.inc src/exec/exec_fixed_check.inc src/exec/xn_wait_count.h src/exec/xn_clear_top.h src/exec/xn_left_bound.h src/exec/row_join.h src/exec/xn_same_staged.h
# [AHEAD_F]: textures a helper would have had ready, and levels that their own conversion call fills completely; each with planted faults.
$(BUILD)/test_ahead: tests/unit/test_ahead.c src/exec/xn_ahead.h src/exec/xn_fill_whole.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/exec tests/unit/test_ahead.c -o $@
ahead: $(BUILD)/test_ahead
	$(BUILD)/test_ahead
	python3 tests/unit/test_ahead.py $(BUILD) '$(CC) $(CFLAGS)'
.PHONY: ahead
$(OBJ)/exec.o $(OBJ)/exec_metal.o: src/exec/xn_ahead.h src/exec/xn_fill_whole.h
# XN_TEXMEM_SKIP_ZERO: no level may show old memory, whatever the call that should fill it does; with planted faults. No GPU.
$(BUILD)/test_skip_zero: tests/unit/test_skip_zero.c src/exec/xn_fill_whole.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/exec tests/unit/test_skip_zero.c -o $@
skip_zero: $(BUILD)/test_skip_zero $(BUILD)/test_skip_zero_gpu
	$(BUILD)/test_skip_zero_gpu plans
	$(BUILD)/test_skip_zero
	python3 tests/unit/test_skip_zero.py $(BUILD) '$(CC) $(CFLAGS)'
.PHONY: skip_zero
# The same on the real GPU, every block read back (GPU lock). Faults: skip_zero_mutants, then `tests/places/skip_zero_mutants.py run build`.
$(BUILD)/test_skip_zero_gpu: tests/unit/test_skip_zero_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/no_storage_0.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_skip_zero_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
skip_zero_mutants: $(BUILD)/test_skip_zero_gpu
	python3 tests/places/skip_zero_mutants.py build $(BUILD) '$(CC) $(OBJC_ARC)' '$(RA_LIB) $(FRAMEWORKS)'
.PHONY: skip_zero_mutants
$(OBJ)/exec_metal.o: include/xn_texmem_parts.h
# What a pass needs of its depth picture, and which pictures a copy reads.
$(OBJ)/exec_metal.o: src/exec/xn_pass_needs.h
$(BUILD)/test_pass_needs: tests/unit/test_pass_needs.c src/exec/xn_pass_needs.h include/exec.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/exec tests/unit/test_pass_needs.c -o $@
.PHONY: test_pass_needs
test_pass_needs: $(BUILD)/test_pass_needs
	$(BUILD)/test_pass_needs
# Textures bound without a part that was left out ([TM_BOUND]); left_bound plants a fault at a time.
$(BUILD)/test_left_bound: tests/unit/test_left_bound.c src/exec/xn_left_bound.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/exec tests/unit/test_left_bound.c -o $@
left_bound: $(BUILD)/test_left_bound
	$(BUILD)/test_left_bound
	python3 tests/unit/test_left_bound.py $(BUILD) '$(CC) $(CFLAGS)'
.PHONY: left_bound
$(OBJ)/exec_metal.o: src/exec/xn_no_storage.h
$(OBJ)/xn_tm_game.o: src/gfx/xn_tm_behind.h
# Textures bound while they show a stand-in ([NO_STORAGE]), or while a surface has newer bytes in their memory ([TM_BEHIND]); faults planted one at a time.
$(BUILD)/test_bound_counts: tests/unit/test_bound_counts.c src/exec/xn_no_storage.h src/gfx/xn_tm_behind.h include/xn_tm.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/exec -Isrc/gfx tests/unit/test_bound_counts.c -lpthread -o $@
bound_counts: $(BUILD)/test_bound_counts
	$(BUILD)/test_bound_counts
	python3 tests/unit/test_bound_counts.py $(BUILD) '$(CC) $(CFLAGS)'
.PHONY: bound_counts
# What a draw reads of a texture whose storage is not there yet. See test_no_storage_gpu.m; GPU, under xn_lock.py gpu.
$(BUILD)/no_storage_%.metallib: tests/unit/no_storage.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -DKIND=$* -c $< -o $(BUILD)/no_storage_$*.air
	xcrun --sdk macosx metallib $(BUILD)/no_storage_$*.air -o $@
$(BUILD)/test_no_storage_gpu: tests/unit/test_no_storage_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h src/exec/xn_no_storage.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/no_storage_0.metallib $(BUILD)/no_storage_1.metallib $(BUILD)/no_storage_2.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_no_storage_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
# Which version of a shader plays when a line of text_facts.tsv is wrong. See test_text_facts_gpu.m; GPU, through the queue.
$(BUILD)/text_facts_%.metallib: tests/unit/text_facts.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -DKIND=$* -c $< -o $(BUILD)/text_facts_$*.air
	xcrun --sdk macosx metallib $(BUILD)/text_facts_$*.air -o $@
$(BUILD)/test_text_facts_gpu: tests/unit/test_text_facts_gpu.m tests/unit/mem_limit.h src/exec/exec_native_bind.h src/gpuc/v2/access2.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/text_facts_1.metallib $(BUILD)/text_facts_2.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/mem -Isrc/gpuc tests/unit/test_text_facts_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
# The stand-ins for textures that have nothing to show are zero; built with another fill, that is found in every one.
$(BUILD)/test_stand_in_gpu $(BUILD)/test_stand_in_neg_gpu: tests/unit/test_stand_in_gpu.m src/exec/xn_stand_in.m src/exec/xn_stand_in.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec $(if $(findstring _neg_,$@),-DXN_STAND_IN_BYTE=0x5a) tests/unit/test_stand_in_gpu.m src/exec/xn_stand_in.m $(FRAMEWORKS) -o $@
$(BUILD)/test_exec_places_gpu: tests/unit/test_exec_places_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h src/tex/tex_internal.h src/mem/xn_ledger.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/views_sample.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_exec_places_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# XNATIVE_RESID_ATTACH=1 on the GPU, with the game's mem and ledger; then the executor in the three residency modes. Needs the GPU lock.
$(BUILD)/test_resid_attach: tests/unit/test_resid_attach.m tests/unit/mem_limit.h include/mem.h src/mem/xn_ledger.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Iinclude -Isrc/mem tests/unit/test_resid_attach.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
resid_attach: $(BUILD)/test_resid_attach $(BUILD)/test_exec_places_gpu
	$(BUILD)/test_resid_attach
	@$(BUILD)/test_resid_attach --neg; [ $$? = 1 ] && echo "planted fault detected" || { echo "NOT DETECTED: planted fault"; exit 1; }
	$(BUILD)/test_exec_places_gpu
	XN_TEST_DETACHED=1 $(BUILD)/test_exec_places_gpu
	XN_TEST_DETACHED=1 XNATIVE_RESID_ATTACH=1 $(BUILD)/test_exec_places_gpu

$(BUILD)/test_exec_clock_label_stress: tests/unit/test_exec_clock_label_stress.m src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec tests/unit/test_exec_clock_label_stress.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

# An upload against older queued work that writes its bytes, on the GPU. _neg --neg: exec.c without the check for such work.
$(BUILD)/test_upload_order_gpu: tests/unit/test_upload_order_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h src/exec/exec_upload.h src/tex/xn_tm_tex.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex tests/unit/test_upload_order_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@
$(BUILD)/test_upload_order_gpu_neg: tests/unit/test_upload_order_gpu.m tests/unit/mem_limit.h tests/unit/upload_order_mutant.py $(OBJ)/exec.o $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	python3 tests/unit/upload_order_mutant.py $(BUILD)/exec_upload_order_mutant.c
	$(CC) $(CFLAGS) -Isrc/exec -c $(BUILD)/exec_upload_order_mutant.c -o $(BUILD)/exec_upload_order_mutant.o
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex tests/unit/test_upload_order_gpu.m $(BUILD)/exec_upload_order_mutant.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@
upload_order_gpu: $(BUILD)/test_upload_order_gpu $(BUILD)/test_upload_order_gpu_neg
	$(BUILD)/test_upload_order_gpu
	$(BUILD)/test_upload_order_gpu_neg --neg
.PHONY: upload_order_gpu
# A ray scene keeps its objects while others are replaced, freed or thrown out of our cache.
$(BUILD)/ray_scene_held.metallib: tests/unit/ray_scene_held.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/ray_scene_held.air
	xcrun --sdk macosx metallib $(BUILD)/ray_scene_held.air -o $@
$(BUILD)/test_ray_scene_held_gpu: tests/unit/test_ray_scene_held_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h src/exec/exec_rt.h include/xn_alarm.h $(BUILD)/ray_scene_held.metallib $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/mem tests/unit/test_ray_scene_held_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@
ray_scene_held: $(BUILD)/test_ray_scene_held_gpu
	$(BUILD)/test_ray_scene_held_gpu
.PHONY: ray_scene_held
# Page edits against conversions on the GPU. map_order_gpu --neg: with exec.c as it was before an edit looked past the head of a queue.
$(BUILD)/test_map_order_gpu: tests/unit/test_map_order_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h src/exec/exec_upload.h src/tex/xn_tm_tex.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex tests/unit/test_map_order_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@
$(BUILD)/test_map_order_gpu_neg: tests/unit/test_map_order_gpu.m tests/unit/mem_limit.h tests/unit/map_order_mutant.py $(OBJ)/exec.o $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	python3 tests/unit/map_order_mutant.py $(BUILD)/exec_map_order_mutant.c
	$(CC) $(CFLAGS) -Isrc/exec -c $(BUILD)/exec_map_order_mutant.c -o $(BUILD)/exec_map_order_mutant.o
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex tests/unit/test_map_order_gpu.m $(BUILD)/exec_map_order_mutant.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@
map_order_gpu: $(BUILD)/test_map_order_gpu $(BUILD)/test_map_order_gpu_neg
	$(BUILD)/test_map_order_gpu
	$(BUILD)/test_map_order_gpu_neg --neg

exec_clock_stress: $(BUILD)/test_exec_clock_label_stress

# MC2-WP9: the LIVE read-through GPU fixtures (A-RT-FILL, A-FILL-ORDER + PX1, A-RT-RETIRE); the lead runs them (lease).
$(BUILD)/test_rt_live_gpu: tests/unit/test_rt_live_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror tests/unit/test_rt_live_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

rt_live_gpu: $(BUILD)/test_rt_live_gpu

# MC2-H-MIN step 5: the H check's CPU gate (fake claim source, fake exec).
$(BUILD)/test_h_min: tests/unit/test_h_min.c src/exec/xn_h.c include/xn_h.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude tests/unit/test_h_min.c src/exec/xn_h.c -lpthread -o $@

h_min: $(BUILD)/test_h_min

$(BUILD)/test_memtex_model: tests/unit/test_memtex_model.c src/tex/tex_store.c src/tex/tex_format.c src/tex/tex_layout.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c $(RA_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/tex $^ -lpthread -o $@

$(BUILD)/test_memtex_model_tsan: tests/unit/test_memtex_model.c src/tex/tex_store.c src/tex/tex_format.c src/tex/tex_layout.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c $(RA_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/tex $^ -lpthread -o $@

memtex_model: $(BUILD)/test_memtex_model $(BUILD)/test_memtex_model_tsan

$(BUILD)/test_xn_ledger: tests/unit/test_xn_ledger.c src/mem/xn_ledger.c src/mem/xn_ledger.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/mem tests/unit/test_xn_ledger.c src/mem/xn_ledger.c -lpthread -o $@

# The queue that lets go of what the ledger committed out, with planted faults, each of which must be found.
XN_RELEASE_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -Wall -Wextra -Werror
$(BUILD)/test_xn_release $(BUILD)/test_xn_release_tsan: tests/unit/test_xn_release.c src/mem/xn_release.h src/mem/xn_ledger.h | $(BUILD)
	$(XN_RELEASE_CC) -fsanitize=$(if $(filter %_tsan,$@),thread,undefined) -Isrc/mem $< -o $@
.PHONY: xn_release
xn_release: $(BUILD)/test_xn_release $(BUILD)/test_xn_release_tsan
	@$(BUILD)/test_xn_release
	@TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_xn_release_tsan
	@python3 tests/unit/xn_release_mutants.py $(BUILD)/xn_release_mutants $(XN_RELEASE_CC)

$(BUILD)/test_xn_ledger_asan: tests/unit/test_xn_ledger.c src/mem/xn_ledger.c src/mem/xn_ledger.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/mem tests/unit/test_xn_ledger.c src/mem/xn_ledger.c -lpthread -o $@

$(BUILD)/test_xn_ledger_tsan: tests/unit/test_xn_ledger.c src/mem/xn_ledger.c src/mem/xn_ledger.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/mem tests/unit/test_xn_ledger.c src/mem/xn_ledger.c -lpthread -o $@

xn_ledger: $(BUILD)/test_xn_ledger

xn_ledger_san: $(BUILD)/test_xn_ledger_asan $(BUILD)/test_xn_ledger_tsan

test_xn_ledger: $(BUILD)/test_xn_ledger $(BUILD)/test_xn_ledger_asan $(BUILD)/test_xn_ledger_tsan
	@$(BUILD)/test_xn_ledger
	@sh -c 'out=$$($(BUILD)/test_xn_ledger --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_xn_ledger --neg: ALL 6/6"'
	@$(BUILD)/test_xn_ledger_asan
	@sh -c 'out=$$($(BUILD)/test_xn_ledger_asan --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_xn_ledger --neg: ALL 6/6"'
	@$(BUILD)/test_xn_ledger_tsan
	@sh -c 'out=$$($(BUILD)/test_xn_ledger_tsan --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_xn_ledger --neg: ALL 6/6"'

$(BUILD)/test_observer: tests/unit/test_observer.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h src/exec/xn_plan_digest.h include/xn_observer.h src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/exec tests/unit/test_observer.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c -lpthread -o $@

$(BUILD)/test_observer_asan: tests/unit/test_observer.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h src/exec/xn_plan_digest.h include/xn_observer.h src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_observer.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c -lpthread -o $@

$(BUILD)/test_observer_tsan: tests/unit/test_observer.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h src/exec/xn_plan_digest.h include/xn_observer.h src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_observer.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c -lpthread -o $@

xn_observer: $(BUILD)/test_observer

xn_observer_san: $(BUILD)/test_observer_asan $(BUILD)/test_observer_tsan

test_xn_observer: $(BUILD)/test_observer $(BUILD)/test_observer_asan $(BUILD)/test_observer_tsan
	@$(BUILD)/test_observer
	@sh -c 'out=$$($(BUILD)/test_observer --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_observer --neg: ALL 8/8"'
	@$(BUILD)/test_observer_asan
	@sh -c 'out=$$($(BUILD)/test_observer_asan --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_observer --neg: ALL 8/8"'
	@$(BUILD)/test_observer_tsan
	@sh -c 'out=$$($(BUILD)/test_observer_tsan --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_observer --neg: ALL 8/8"'

# R86-2A: guest shader blob interning (plain, ASan+UBSan with leak check, TSan).
$(BUILD)/test_gfx_blob: tests/unit/test_gfx_blob.c src/gfx/gfx_blob.c src/gfx/gfx_blob.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gfx tests/unit/test_gfx_blob.c src/gfx/gfx_blob.c -lpthread -o $@
$(BUILD)/test_gfx_blob_asan: tests/unit/test_gfx_blob.c src/gfx/gfx_blob.c src/gfx/gfx_blob.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/gfx tests/unit/test_gfx_blob.c src/gfx/gfx_blob.c -lpthread -o $@
$(BUILD)/test_gfx_blob_tsan: tests/unit/test_gfx_blob.c src/gfx/gfx_blob.c src/gfx/gfx_blob.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/gfx tests/unit/test_gfx_blob.c src/gfx/gfx_blob.c -lpthread -o $@
test_gfx_blob: $(BUILD)/test_gfx_blob $(BUILD)/test_gfx_blob_asan $(BUILD)/test_gfx_blob_tsan
	@$(BUILD)/test_gfx_blob
	@$(BUILD)/test_gfx_blob_asan
	@$(BUILD)/test_gfx_blob_tsan

$(BUILD)/test_mem_host_touch $(BUILD)/test_mem_host_touch_tsan: tests/unit/test_mem_host_touch.m src/mem/mem.m src/mem/xn_ledger.c src/tex/tex_store.c src/tex/tex_format.c src/tex/tex_layout.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_NOARC) -O1 -g -fsanitize=$(if $(filter %_tsan,$@),thread,address,undefined) -Isrc/mem -Isrc/tex $(filter-out src/mem/mem.m,$^) $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_coh_stress: tests/unit/test_coh_tsan.m src/mem/mem.m src/mem/xn_ledger.c src/tex/tex_store.c src/tex/tex_format.c src/tex/tex_layout.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c $(RA_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O2 -g -Wall -Wextra -Werror -Iinclude -Isrc/mem -Isrc/tex $^ $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_coh_tsan: tests/unit/test_coh_tsan.m src/mem/mem.m src/mem/xn_ledger.c src/tex/tex_store.c src/tex/tex_format.c src/tex/tex_layout.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c $(RA_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/mem -Isrc/tex $^ $(FRAMEWORKS) -lpthread -o $@

coh_stress: $(BUILD)/test_coh_stress $(BUILD)/test_coh_tsan

$(BUILD)/coh_litmus.metallib: tests/unit/coh_litmus.metal | $(BUILD)
	DEVELOPER_DIR=$${DEVELOPER_DIR:-$$(ls -d /Applications/Xcode*.app/Contents/Developer 2>/dev/null | tail -n 1)} xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/coh_litmus.air
	DEVELOPER_DIR=$${DEVELOPER_DIR:-$$(ls -d /Applications/Xcode*.app/Contents/Developer 2>/dev/null | tail -n 1)} xcrun --sdk macosx metallib $(BUILD)/coh_litmus.air -o $@

$(BUILD)/test_coh_litmus: tests/unit/test_coh_litmus.m tests/unit/mem_limit.h $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(BUILD)/coh_litmus.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx -Isrc/exec -Isrc/mem $< $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

# The old texture store: a GPU write into one level, and new bytes in the others. GPU, under xn_lock.py gpu.
$(BUILD)/old_levels_%.metallib: tests/unit/old_levels_%.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/old_levels_$*.air
	xcrun --sdk macosx metallib $(BUILD)/old_levels_$*.air -o $@
$(BUILD)/test_old_levels_gpu: tests/unit/test_old_levels_gpu.m tests/unit/mem_limit.h $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(BUILD)/old_levels_vs.metallib $(BUILD)/old_levels_ps.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx -Isrc/exec -Isrc/mem $< $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

coh_litmus: $(BUILD)/test_coh_litmus

# Conservative rasterisation: pixels worked out exactly from the corners. Needs the game's light tile shaders (argument 1) and the GPU lock.
$(BUILD)/test_conservative_gpu: tests/unit/test_conservative_gpu.m tests/unit/car_light_time.inc tests/unit/mem_limit.h $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx -Isrc/exec -Isrc/mem $< $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

# Visibility queries: counts worked out by hand from the geometry. Needs the game's two box shaders (argument 1) and the GPU lock.
# What a clear leaves in a depth target of 16 and 32 bits, on all four ways (EXC-63). GPU, under xn_lock.py gpu.
$(BUILD)/test_d16_clear_gpu: tests/unit/test_d16_clear_gpu.m tests/unit/mem_limit.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/mem tests/unit/test_d16_clear_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_query_area_gpu: tests/unit/test_query_area_gpu.m tests/unit/mem_limit.h $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx -Isrc/exec -Isrc/mem $< $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

$(BUILD)/test_coh_trace_replay: tests/unit/test_coh_trace_replay.m $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gfx -Isrc/exec $< $(GFX_LIB) $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

coh_trace_replay: $(BUILD)/test_coh_trace_replay

$(BUILD)/test_mem_defer_show: tests/unit/test_mem_defer_show.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O2 -g -Wall -Wextra -Werror -Iinclude -Isrc/mem $^ $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_mem_defer_show_tsan: tests/unit/test_mem_defer_show.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/mem $^ $(FRAMEWORKS) -lpthread -o $@

defer_show: $(BUILD)/test_mem_defer_show $(BUILD)/test_mem_defer_show_tsan

# R86-71C: CPU-only UBSan and TSan unit test for mem.m unlanded edit retention, pruning & replay
# (ASan shadow overlaps mem.m's fixed [MEM_LO, MEM_HI) reservation, matching test_mem_defer_show).
$(BUILD)/test_mem_replay_unlanded: tests/unit/test_mem_replay_unlanded.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O1 -g -fsanitize=undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/mem $^ $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_mem_replay_unlanded_tsan: tests/unit/test_mem_replay_unlanded.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/mem $^ $(FRAMEWORKS) -lpthread -o $@

mem_replay_unlanded: $(BUILD)/test_mem_replay_unlanded $(BUILD)/test_mem_replay_unlanded_tsan
	@MallocScribble=1 MallocGuardEdges=1 $(BUILD)/test_mem_replay_unlanded
	@$(BUILD)/test_mem_replay_unlanded_tsan

# R86-75B: CPU-only UBSan and TSan unit test for memGpuSubmitEx precise_hw0, and the newest HW0 ticket without a failure before it.
$(BUILD)/test_precise_hw0: tests/unit/test_precise_hw0.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c src/exec/exec_hw_contig.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O1 -g -fsanitize=undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/mem -Isrc/exec tests/unit/test_precise_hw0.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_precise_hw0_tsan: tests/unit/test_precise_hw0.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c src/exec/exec_hw_contig.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/mem -Isrc/exec tests/unit/test_precise_hw0.m src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c $(FRAMEWORKS) -lpthread -o $@

precise_hw0: $(BUILD)/test_precise_hw0 $(BUILD)/test_precise_hw0_tsan
	@MallocScribble=1 MallocGuardEdges=1 $(BUILD)/test_precise_hw0
	@$(BUILD)/test_precise_hw0_tsan

$(BUILD)/test_agx_gate: tests/unit/test_agx_gate.m $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/gpuc $< $(BUILD)/libxnative_core.a $(RA_LIB) $(SHADER_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

agx_gate: $(BUILD)/test_agx_gate

j2: $(BUILD)/j2_mem_shader_exec

# The Metal test runs standalone on GPU. Build both tests here, run only the CPU one.
.PHONY: rt_direct test_rt_direct
RT_DIRECT_HDRS := src/exec/exec_rt_prebuild.h src/exec/exec_rt_instances.h src/exec/exec_rt_direct.h include/exec.h include/gpu_abi.h
$(BUILD)/test_rt_direct: tests/unit/test_rt_direct.c $(RT_DIRECT_HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/exec $< -o $@

# What a read-only texture costs kept by itself, placed in a listed heap, or as a slice of a sparse array. Raw Metal, no engine.
$(BUILD)/test_placed_tex_gpu: tests/unit/test_placed_tex_gpu.m tests/unit/mem_limit.h | $(BUILD)
	$(CC) $(OBJC_ARC) $< $(FRAMEWORKS) -o $@

# Can a compute pass write BC blocks straight into a texture's heap memory? Raw Metal, with the engine's converting shader. Built, never run, by make.
$(BUILD)/test_direct_fill_gpu: tests/unit/test_direct_fill_gpu.m tests/unit/mem_limit.h src/tex/tex_equations.inc $(OBJ)/tex_layout.o $(OBJ)/tex_format.o | $(BUILD)
	$(CC) $(OBJC_ARC) $< $(OBJ)/tex_layout.o $(OBJ)/tex_format.o $(FRAMEWORKS) -o $@

# Direct writing with the engine's own pieces, and the barrier for the drawing stages. Built, never run, by make.
DIRECT_SRCS := src/exec/xn_tm_direct_check.m src/tex/xn_tm_direct.c src/tex/xn_tm_tex.c src/tex/tex_layout.c src/tex/tex_format.c
$(BUILD)/test_direct_stage_gpu: tests/unit/test_direct_stage_gpu.m tests/unit/mem_limit.h tests/texmem/jobs_lib.rs $(DIRECT_SRCS) $(RA_SRCS) include/xn_tm_direct.h src/tex/tex_equations.inc | $(BUILD)
	@mkdir -p $(BUILD)/direct_stage
	rustc +1.100.0 --edition 2024 -D warnings -O --crate-type staticlib -C panic=abort tests/texmem/jobs_lib.rs -o $(BUILD)/direct_stage/libjobs.a
	for f in $(filter %.c,$(DIRECT_SRCS)); do $(CC) $(CFLAGS) -Isrc/tex -c $$f -o $(BUILD)/direct_stage/$$(basename $$f .c).o || exit 1; done
	$(CC) $(OBJC_ARC) -Isrc/tex -c src/exec/xn_tm_direct_check.m -o $(BUILD)/direct_stage/xn_tm_direct_check.o
	$(CC) $(OBJC_ARC) -Isrc/tex $< $(BUILD)/direct_stage/*.o $(BUILD)/direct_stage/libjobs.a $(FRAMEWORKS) -o $@
# xn_places.m with a pretended GPU; test_xn_places_gpu is the same with real Metal heaps, sends no command and has a memory limit.
XN_PLACES_IN := tests/unit/test_xn_places.m $(OBJ)/xn_places.o $(OBJ)/xn_tm_direct.o $(OBJ)/xn_ledger.o $(RA_LIB)
$(BUILD)/test_xn_places: $(XN_PLACES_IN) | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/mem -Isrc/exec $(XN_PLACES_IN) $(FRAMEWORKS) -o $@
$(BUILD)/test_xn_places_gpu: $(XN_PLACES_IN) tests/unit/mem_limit.h | $(BUILD)
	$(CC) $(OBJC_ARC) -DREAL_DEVICE -Isrc/mem -Isrc/exec $(XN_PLACES_IN) $(FRAMEWORKS) -o $@
.PHONY: xn_places xn_places_neg xn_release_neg
# Builds the planted faults of execStorageRelease; `tests/places/release_mutants.py run build` runs them on the GPU, under its lock.
xn_release_neg: $(BUILD)/test_exec_places_gpu
	python3 tests/places/release_mutants.py build $(BUILD) '$(CC) $(OBJC_ARC)' '$(RA_LIB) $(FRAMEWORKS)'
# Views of another type for shaders show the levels their row shows (GPU lock). Faults: type_view_mutants, then `tests/places/type_view_mutants.py run build`.
$(BUILD)/test_type_view_gpu: tests/unit/test_type_view_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_type_view_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
type_view_gpu: $(BUILD)/test_type_view_gpu
	$(BUILD)/test_type_view_gpu
type_view_mutants: $(BUILD)/test_type_view_gpu
	python3 tests/places/type_view_mutants.py build $(BUILD) '$(CC) $(OBJC_ARC)' '$(RA_LIB) $(FRAMEWORKS)'
.PHONY: type_view_gpu type_view_mutants
# A texture of which only a part is loaded: what a shader reads, also through another array kind (GPU lock). Faults: part_level_mutants, then
# `tests/places/part_level_mutants.py run build`.
$(BUILD)/test_part_level_gpu: tests/unit/test_part_level_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/no_storage_0.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem tests/unit/test_part_level_gpu.m $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
part_level_mutants: $(BUILD)/test_part_level_gpu
	python3 tests/places/part_level_mutants.py build $(BUILD) '$(CC) $(OBJC_ARC)' '$(RA_LIB) $(FRAMEWORKS)'
.PHONY: part_level_mutants
# The same for textures that move out of a heap: `tests/places/move_mutants.py run build`.
move_mutants: $(BUILD)/test_way4_gpu
	python3 tests/places/move_mutants.py build $(BUILD) '$(CC) $(OBJC_ARC)' '$(RA_LIB) $(FRAMEWORKS)'
xn_places: $(BUILD)/test_xn_places
	$(BUILD)/test_xn_places
xn_places_neg: $(BUILD)/test_xn_places
	python3 tests/places/glue_mutants.py $(BUILD) '$(CC) $(OBJC_ARC) -Isrc/mem -Isrc/exec' '$(OBJ)/xn_tm_direct.o $(OBJ)/xn_ledger.o $(RA_LIB) $(FRAMEWORKS)'

$(BUILD)/test_metal_order_gpu: tests/unit/test_metal_order_gpu.m src/exec/exec_metal_order.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_metal_reduction_gpu: tests/unit/test_metal_reduction_gpu.m src/exec/exec_sampler.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_rt_direct_gpu: tests/unit/test_rt_direct_gpu.m $(RT_DIRECT_HDRS) src/exec/exec_rt_direct.inc src/exec/exec_rt_direct_metal.h src/exec/exec_rt_instances.inc src/exec/exec_rt_instances_metal.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_ray_region: tests/unit/test_ray_region.c $(GPUC_DIR)/v2/ray_region.h $(GPUC_DIR)/v2/v2.h $(GPUC_DIR)/v2/tables2.h $(GPUC_DIR)/compile/vector.inc $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -std=c2x -I$(GPUC_DIR) $< $(SHADER_LIB) -o $@

$(BUILD)/test_metal_iq_gpu: tests/unit/test_metal_iq_gpu.m src/exec/exec_kernels.inc src/exec/exec_fg.inc src/exec/exec_fg_guard_core.h src/exec/exec_p2_fuse_core.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_size_net_gpu: tests/unit/test_size_net_gpu.m src/exec/exec_kernels.inc | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_colour_alarm_gpu: tests/unit/test_colour_alarm_gpu.m src/exec/exec_kernels.inc | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_comp_rcas_gpu: tests/unit/test_comp_rcas_gpu.m src/exec/exec_kernels.inc | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_msc_lodbias_gpu: tests/unit/test_msc_lodbias_gpu.m $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -I$(GPUC_DIR) $< $(SHADER_LIB) -framework Foundation -framework Metal -lz -lpthread -o $@

# Optional MSC differential. Run build/test_ray_query_gpu under ./xn gpu.
$(BUILD)/test_ray_query_gpu: tests/unit/test_rt_direct_gpu.m tests/unit/rt_query_msc.h $(BUILD)/test_rt_direct_gpu $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -DXN_TEST_RAY_QUERY -Isrc/exec -I$(GPUC_DIR) $< $(SHADER_LIB) -framework Foundation -framework Metal -lz -lpthread -o $@

# Every ray-tracing shader in the title's own pipeline worklist, and which of them the ray-query lowering covers.
$(BUILD)/rt_census: tools/rt/rt_census.c src/gfx/gfx_internal.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -I$(GPUC_DIR) -Isrc/gfx -Isrc/exec $< $(SHADER_LIB) -framework Foundation -framework Metal -lz -lpthread -o $@

# What the native ray text rewrites by form and what it leaves alone. CPU only.
$(BUILD)/test_rt_rules: tests/unit/test_rt_rules.c $(GPUC_DIR)/compile/gpuc.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I$(GPUC_DIR) $< $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_rt_rules
test_rt_rules: $(BUILD)/test_rt_rules
	@$(BUILD)/test_rt_rules

# Group memory nobody reads leaves the native ray text (rtlds.c): the shapes it takes and each reason to leave a text as it is. CPU only.
$(BUILD)/test_rt_lds: tests/unit/test_rt_lds.c $(GPUC_DIR)/compile/gpuc.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -I$(GPUC_DIR) $< $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_rt_lds
test_rt_lds: $(BUILD)/test_rt_lds
	@$(BUILD)/test_rt_lds

# Which register's companion a read of a hit's node asks (rt_words.c). CPU only.
$(BUILD)/test_rt_words: tests/unit/test_rt_words.c $(GPUC_DIR)/compile/gpuc.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -I$(GPUC_DIR) $< $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_rt_words
test_rt_words: $(BUILD)/test_rt_words
	@$(BUILD)/test_rt_words

# The turns of a ray walk one after the other (rt_more.c). CPU only.
$(BUILD)/test_rt_more: tests/unit/test_rt_more.c $(GPUC_DIR)/compile/gpuc.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -I$(GPUC_DIR) $< $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_rt_more
test_rt_more: $(BUILD)/test_rt_more
	@$(BUILD)/test_rt_more

# Sums over the wave worked out by swapping lanes (wave_sum.c). CPU only.
$(BUILD)/test_wave_sum: tests/unit/test_wave_sum.c $(GPUC_DIR)/compile/gpuc.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -I$(GPUC_DIR) $< $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_wave_sum
test_wave_sum: $(BUILD)/test_wave_sum
	@$(BUILD)/test_wave_sum

# Which pixel shaders may have it: only those that write pictures and no memory of their own. CPU only.
$(BUILD)/test_const_reads: tests/unit/test_const_reads.c $(GPUC_DIR)/compile/gpuc.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(GPUC_FLAGS) -O1 -g tests/unit/test_const_reads.c $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_const_reads
test_const_reads: $(BUILD)/test_const_reads
	@$(BUILD)/test_const_reads

# Branches a lane may take for itself in the native ray text (flow.c, computeLaneExecBranches): random programs run both ways, refused branches as planted faults. CPU only.
$(BUILD)/test_rt_branch: tests/unit/test_rt_branch.c $(GPUC_DIR)/compile/gpuc.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -O1 -I$(GPUC_DIR) $< $(SHADER_LIB) -lz -lpthread -o $@
.PHONY: test_rt_branch
test_rt_branch: $(BUILD)/test_rt_branch
	@$(BUILD)/test_rt_branch

# SHADER_OPT_RT_NATIVE. Run under the GPU lock with XN_GPU_LEASE_HELD=1.
$(BUILD)/test_rt_native_gpu: tests/unit/test_rt_native_gpu.m $(GPUC_DIR)/compile/gpuc.h $(GPUC_DIR)/gpu.h include/shader.h include/gpu_abi.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -I$(GPUC_DIR) $< $(SHADER_LIB) -framework Foundation -framework Metal -lz -lpthread -o $@

# Typed stores of the native ray text (rt.c gpucPutQ) against g_put. Run under the GPU lock with XN_GPU_LEASE_HELD=1.
$(BUILD)/test_put_direct_gpu: tests/unit/test_put_direct_gpu.m $(GPUC_DIR)/compile/gpuc.h $(GPUC_DIR)/gpu.h include/shader.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -I$(GPUC_DIR) $< $(SHADER_LIB) -framework Foundation -framework Metal -lz -lpthread -o $@

# The shadow mark of CS_RaytraceShadows_Mixed. Run under the GPU lock with the shader's container (a file of the game, not in the repository).
$(BUILD)/test_ray_shadow_bit_gpu: tests/unit/test_ray_shadow_bit_gpu.m $(GPUC_DIR)/gpu.h include/shader.h $(SHADER_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -I$(GPUC_DIR) $< $(SHADER_LIB) -framework Foundation -framework Metal -lz -lpthread -o $@

# Our own version of a ray shader where the pack's does not fit. Run under the GPU lock with XN_GPU_LEASE_HELD=1.
$(BUILD)/ray_fallback%.metallib: tests/unit/ray_fallback.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -DVERSION=$* -c $< -o $(BUILD)/ray_fallback$*.air
	xcrun --sdk macosx metallib $(BUILD)/ray_fallback$*.air -o $@
$(BUILD)/test_ray_fallback: tests/unit/test_ray_fallback.m tests/unit/mem_limit.h include/xn_rt_shaders.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/ray_fallback0.metallib $(BUILD)/ray_fallback1.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/gpuc -Isrc/tex -Isrc/mem $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# The counting behind XNATIVE_RT_PLACES_LOG (CPU).
# XN_RF_PLANT=1 and 2 are planted faults: the test must fail with them.
$(BUILD)/test_rt_freed: tests/unit/test_rt_freed.c src/exec/exec_rt_freed.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -fsanitize=address,undefined tests/unit/test_rt_freed.c -lpthread -o $@
# RT_HEALTH (CPU only): the rules of the count, its three planted faults, and the kernel's text through the Metal compiler (no device).
$(BUILD)/test_rt_health: tests/unit/test_rt_health.c src/exec/exec_rt_health.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -fsanitize=address,undefined tests/unit/test_rt_health.c -o $@
test_rt_health: $(BUILD)/test_rt_health
	@$(BUILD)/test_rt_health
	@for k in 1 2 3; do if XN_RTH_PLANT=$$k $(BUILD)/test_rt_health > $(BUILD)/test_rt_health.plant$$k 2>&1; then echo "test_rt_health: planted fault $$k was NOT found"; exit 1; fi; done; echo "test_rt_health: the three planted faults are found"
	@$(BUILD)/test_rt_health --emit-msl > $(BUILD)/rt_health.metal
	@xcrun --sdk macosx metal -std=metal4.0 -Wall -Werror -c $(BUILD)/rt_health.metal -o $(BUILD)/rt_health.air > $(BUILD)/rt_health.log 2>&1; rc=$$?; cat $(BUILD)/rt_health.log; test "$$rc" -eq 0 && test ! -s $(BUILD)/rt_health.log && echo "rt_health: the kernel compiles, metal -std=metal4.0 -Wall -Werror: 0 warnings"
$(OBJ)/exec_rt.o: src/exec/exec_rt_health.h
$(BUILD)/test_rt_places: tests/unit/test_rt_places.c src/exec/exec_rt_places.h include/gpu_abi.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -fsanitize=address,undefined tests/unit/test_rt_places.c -o $@
# The log itself in the engine, on the GPU: run under its lock with XN_GPU_LEASE_HELD=1.
$(BUILD)/test_rt_places_gpu: tests/unit/test_rt_places_gpu.m tests/unit/mem_limit.h $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# What the ray scenes were like when a ray shader started, with every fault made to happen (CPU).
$(BUILD)/test_ray_scene_log: tests/unit/test_ray_scene_log.c src/exec/exec_rt_scene_log.h $(OBJ)/xn_alarm.o include/xn_alarm.h include/xn_rt_shaders.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror tests/unit/test_ray_scene_log.c $(OBJ)/xn_alarm.o -lpthread -o $@
# The same in the engine, on the GPU: run under its lock with XN_GPU_LEASE_HELD=1.
$(BUILD)/rt_spots%.metallib: tests/unit/rt_spots.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -DBY_PLACE=$* -c $< -o $(BUILD)/rt_spots$*.air
	xcrun --sdk macosx metallib $(BUILD)/rt_spots$*.air -o $@
# RT_PLACES in the engine, with real rays; rt_spots1 takes an object's place for its number and must fail.
$(BUILD)/test_rt_spots_gpu: tests/unit/test_rt_spots_gpu.m tests/unit/mem_limit.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/rt_spots0.metallib $(BUILD)/rt_spots1.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

$(BUILD)/test_ray_scene: tests/unit/test_ray_scene.m tests/unit/mem_limit.h src/exec/exec_rt_scene_log.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/ray_fallback0.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
$(OBJ)/exec_rt.o: src/exec/exec_rt_scene_log.h include/xn_rt_scene_slots.h include/xn_rt_shaders.h

.PHONY: rt_census
rt_census: $(BUILD)/rt_census

rt_direct: $(BUILD)/test_rt_direct $(BUILD)/test_rt_direct_gpu $(BUILD)/test_ray_region

test_rt_direct: rt_direct
	@$(BUILD)/test_rt_direct
	@$(BUILD)/test_ray_region

$(BUILD)/test_rt_bvh: tests/unit/test_rt_bvh.c src/exec/exec_rt_bvh.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Isrc/exec $< -lm -o $@

rt_bvh: $(BUILD)/test_rt_bvh

test_rt_bvh: $(BUILD)/test_rt_bvh
	@$(BUILD)/test_rt_bvh
	@! $(BUILD)/test_rt_bvh --neg

# main holds the inlined tests: with the checkers its frame is 7.3 of the usual 8 MiB, so the program asks for 64
$(BUILD)/test_exec_async_compute: tests/unit/test_exec_async_compute.c src/exec/exec_rb_slots.h src/exec/exec_progressive.h src/exec/exec_upload.h $(RA_LIB) include/xn_ra.h src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec_dev.h src/exec/exec_exit_drain.h src/exec/exec_maps_hold.h src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h include/xn_observer.h include/exec.h include/mem.h src/exec/exec_bar_vis.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec -Wl,-stack_size,0x4000000 tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread -o $@

exec_async_compute: $(BUILD)/test_exec_async_compute

test_exec_async_compute: $(BUILD)/test_exec_async_compute
	@$(BUILD)/test_exec_async_compute

# A priority upload keeps its place behind queued work that writes the bytes it reads (CPU, mock device).
BW_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit tests/unit/test_exec_boost_writes.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_exec_boost_writes: tests/unit/test_exec_boost_writes.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(BW_CC) src/exec/exec.c -o $@
exec_boost_writes: $(BUILD)/test_exec_boost_writes
	@$(BUILD)/test_exec_boost_writes
	@$(BUILD)/test_exec_boost_writes --neg $(BUILD) '$(BW_CC)'
.PHONY: exec_boost_writes

# RT_LATE: the ray structure builds wait for the sun shadow map (CPU, mock device).
RL_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit
RL_SRC = tests/unit/test_exec_rt_late.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_exec_rt_late: tests/unit/test_exec_rt_late.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_rt_late.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(RL_CC) -fsanitize=address,undefined src/exec/exec.c $(RL_SRC) -o $@
exec_rt_late: $(BUILD)/test_exec_rt_late
	@$(BUILD)/test_exec_rt_late
	@$(BUILD)/test_exec_rt_late --mut $(BUILD) '$(RL_CC)' '$(RL_SRC)'
.PHONY: exec_rt_late

# What a burst of uploads costs exec's thread, and how much of it is looking for conversions to wait for (CPU, mock device).
BURST_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -g -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit
BURST_SRC = tests/unit/test_exec_burst.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_exec_burst: tests/unit/test_exec_burst.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/xn_conv_index.h src/exec/xn_tk_pages.h src/exec/xn_gone_order.h src/exec/exec_upload.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(BURST_CC) src/exec/exec.c $(BURST_SRC) -o $@
exec_burst: $(BUILD)/test_exec_burst
	@$(BUILD)/test_exec_burst
	@$(BUILD)/test_exec_burst --neg $(BUILD) '$(BURST_CC)' '$(BURST_SRC)'
.PHONY: exec_burst

# [TICK_F], [TICKETS]: as many reasons as tickets handed over, the right reason for each, and the walked list; with planted faults (CPU, mock device).
TK_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit
TK_SRC = src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
ticket_count: tests/unit/test_ticket_count.c src/exec/xn_ticket_count.h $(RA_LIB) | $(BUILD)
	python3 tests/unit/test_ticket_count.py $(BUILD) '$(TK_CC)' '$(TK_SRC)'
ticket_cost: tests/unit/test_ticket_count.c src/exec/xn_ticket_count.h $(RA_LIB) | $(BUILD)   # what the counters cost, at -O2
	$(TK_CC) -O2 $< src/exec/exec.c $(TK_SRC) -o $(BUILD)/test_ticket_cost
	$(BUILD)/test_ticket_cost --cost
.PHONY: ticket_count ticket_cost
$(OBJ)/exec.o $(OBJ)/exec_metal.o: src/exec/xn_ticket_count.h
# What waits to be let go: the sorted lists of xn_retire.h against the one list they replace, with planted faults (CPU).
$(BUILD)/test_retire: tests/unit/test_retire.c src/exec/xn_retire.h | $(BUILD)
	$(CC) $(CFLAGS) -g -fsanitize=address,undefined -Isrc/exec tests/unit/test_retire.c -o $@
retire: $(BUILD)/test_retire
	$(BUILD)/test_retire
	python3 tests/unit/test_retire.py $(BUILD) '$(CC) $(CFLAGS) -Isrc/exec'
.PHONY: retire
$(OBJ)/exec.o: src/exec/xn_retire.h src/exec/exec_rt_late.h

# The conversions an upload must wait for: the index's answer against the walk's, on random lists, with planted faults (CPU, mock device).
CX_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit
CX_SRC = tests/unit/test_exec_conv_index.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_exec_conv_index: tests/unit/test_exec_conv_index.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/xn_conv_index.h src/exec/xn_tk_pages.h src/exec/xn_gone_order.h src/exec/exec_upload.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(CX_CC) -fsanitize=address,undefined src/exec/exec.c $(CX_SRC) -o $@
exec_conv_index: $(BUILD)/test_exec_conv_index
	@$(BUILD)/test_exec_conv_index
	@$(BUILD)/test_exec_conv_index --neg $(BUILD) '$(CX_CC)' '$(CX_SRC)'
.PHONY: exec_conv_index

# Whatever way an item leaves its queue, the uploads that waited for it are free again: page edits that go out as a group (CPU, mock device).
QE_SRC = tests/unit/test_exec_queue_exits.c $(wordlist 2,99,$(CX_SRC))
$(BUILD)/test_exec_queue_exits: tests/unit/test_exec_queue_exits.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/xn_conv_index.h src/exec/xn_tk_pages.h src/exec/xn_gone_order.h src/exec/exec_upload.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(CX_CC) -fsanitize=address,undefined src/exec/exec.c $(QE_SRC) -o $@
exec_queue_exits: $(BUILD)/test_exec_queue_exits
	@$(BUILD)/test_exec_queue_exits
.PHONY: exec_queue_exits

# The pages an unfinished ticket writes: kept ones give the answer that translating them anew gives, with planted faults (CPU, mock device).
TP_SRC = tests/unit/test_exec_tk_pages.c $(wordlist 2,99,$(CX_SRC))
$(BUILD)/test_exec_tk_pages: tests/unit/test_exec_tk_pages.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/xn_conv_index.h src/exec/xn_tk_pages.h src/exec/xn_gone_order.h src/exec/exec_upload.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(CX_CC) -fsanitize=address,undefined src/exec/exec.c $(TP_SRC) -o $@
exec_tk_pages: $(BUILD)/test_exec_tk_pages
	@$(BUILD)/test_exec_tk_pages
	@$(BUILD)/test_exec_tk_pages --neg $(BUILD) '$(CX_CC)' '$(TP_SRC)'
.PHONY: exec_tk_pages

# Which older work on the same address a title's page mapping overtakes, and that an order the game gave holds (CPU, mock device).
MO_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit tests/unit/test_exec_map_order.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_exec_map_order: tests/unit/test_exec_map_order.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(MO_CC) src/exec/exec.c -o $@
exec_map_order: $(BUILD)/test_exec_map_order
	@$(BUILD)/test_exec_map_order
	@$(BUILD)/test_exec_map_order --neg $(BUILD) '$(MO_CC)'
.PHONY: exec_map_order

# No conversion is left out for an edit that was put behind it, and the counter of that ([TM_GONE]) is right: random queues, planted faults (CPU, mock device).
GO_CC = $(subst test_exec_map_order.c,test_exec_gone_order.c,$(MO_CC))
$(BUILD)/test_exec_gone_order: tests/unit/test_exec_gone_order.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/xn_gone_order.h src/exec/exec_upload.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(GO_CC) src/exec/exec.c -o $@
exec_gone_order: $(BUILD)/test_exec_gone_order
	@$(if $(GO_FROM),,$(BUILD)/test_exec_gone_order)
	@$(BUILD)/test_exec_gone_order --neg $(BUILD) '$(GO_CC)' $(GO_FROM) $(GO_TO)
.PHONY: exec_gone_order

# An upload carried into the next ticket stays the running one across the commit before it (CPU, mock device), with the old commit planted.
CA_CC = $(subst test_exec_map_order.c,test_exec_carried.c,$(MO_CC))
$(BUILD)/test_exec_carried: tests/unit/test_exec_carried.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_upload.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(CA_CC) src/exec/exec.c -o $@
exec_carried: $(BUILD)/test_exec_carried
	@$(BUILD)/test_exec_carried
	@$(BUILD)/test_exec_carried --neg $(BUILD) '$(CA_CC)'
.PHONY: exec_carried
# What that count costs exec for each page that an edit unmaps. GONE_PAGES: pages a frame, from [TEXMEM] exit "pages unmapped=" and f3d.
gone_cost: tests/unit/test_gone_cost.c src/exec/xn_gone_order.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=gnu11 -O2 -Wall -Wextra -Werror -Isrc/exec tests/unit/test_gone_cost.c -o $(BUILD)/test_gone_cost
	@$(BUILD)/test_gone_cost $(GONE_PAGES)
.PHONY: gone_cost

# [WAIT_HIDDEN]: which waits only uploads into hidden levels asked for, and what they cost queue 0 (CPU, mock device), with planted faults.
WC_CC = $(subst test_exec_map_order.c,test_wait_count.c,$(MO_CC))
$(BUILD)/test_wait_count: tests/unit/test_wait_count.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/xn_wait_count.h src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(WC_CC) src/exec/exec.c -o $@
wait_count: $(BUILD)/test_wait_count
	$(BUILD)/test_wait_count
	@for f in 1 2 3; do if XN_FAULT=$$f $(BUILD)/test_wait_count >/dev/null 2>&1; then echo "planted fault $$f not found"; exit 1; fi; done
	python3 tests/unit/test_wait_count.py $(BUILD) '$(WC_CC)'
.PHONY: wait_count

# [MAPS_EARLY]: what a conflict flush sends early, counted (CPU, no exec); then faults planted in copies of the header, one by one.
HC_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror
HC_IN = -Iinclude -Isrc/exec tests/unit/test_exec_hold_count.c -lpthread
$(BUILD)/test_exec_hold_count: tests/unit/test_exec_hold_count.c src/exec/exec_maps_hold.h src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(HC_CC) $(HC_IN) -o $@
exec_hold_count: $(BUILD)/test_exec_hold_count
	@$(BUILD)/test_exec_hold_count
	@n=0; d=$(BUILD)/hold_count_neg; mkdir -p $$d; while IFS= read -r f; do n=$$((n+1)); \
	  sed "$$f" src/exec/exec_maps_hold.h > $$d/exec_maps_hold.h; \
	  if cmp -s src/exec/exec_maps_hold.h $$d/exec_maps_hold.h; then echo "fault $$n changes nothing"; exit 1; fi; \
	  $(HC_CC) -w -I$$d $(HC_IN) -o $$d/t || exit 1; \
	  if $$d/t > $$d/log 2>&1; then echo "fault $$n NOT found: $$f"; exit 1; fi; \
	  /usr/bin/grep -q 'differs' $$d/log || { echo "fault $$n: ended otherwise"; head -5 $$d/log; exit 1; }; echo "fault $$n found"; \
	done < tests/unit/exec_hold_count_faults.txt
.PHONY: exec_hold_count

# A thread that waits for exec with a lock, while another one has a batch open and wants that lock (CPU, mock device; ends by itself).
# [PUB_WHY]: why a descriptor write waited for a texture (CPU, mock device).
WY_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit tests/unit/test_pub_why.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_pub_why: tests/unit/test_pub_why.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(WY_CC) src/exec/exec.c -o $@
pub_why: $(BUILD)/test_pub_why
	@$(BUILD)/test_pub_why
	@$(BUILD)/test_pub_why --neg $(BUILD) '$(WY_CC)'
.PHONY: pub_why
# Work behind a descriptor's write waits on the GPU for the texture's upload (CPU, mock device).
SO_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit tests/unit/test_slot_order.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_slot_order: tests/unit/test_slot_order.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(SO_CC) src/exec/exec.c -o $@
slot_order: $(BUILD)/test_slot_order
	@$(BUILD)/test_slot_order
	@$(BUILD)/test_slot_order --neg $(BUILD) '$(SO_CC)'
.PHONY: slot_order

BL_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-unused-function -Iinclude -Isrc/exec -Itests/unit tests/unit/test_exec_batch_lock.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c $(RA_LIB) -lpthread
$(BUILD)/test_exec_batch_lock: tests/unit/test_exec_batch_lock.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(BL_CC) src/exec/exec.c -o $@
$(BUILD)/test_exec_batch_lock_neg: $(BUILD)/test_exec_batch_lock tests/unit/exec_batch_lock_neg.py
	python3 tests/unit/exec_batch_lock_neg.py src/exec/exec.c $(BUILD)/exec_batch_lock_neg.c
	$(BL_CC) $(BUILD)/exec_batch_lock_neg.c -o $@
exec_batch_lock: $(BUILD)/test_exec_batch_lock $(BUILD)/test_exec_batch_lock_neg
	@$(BUILD)/test_exec_batch_lock
	@$(BUILD)/test_exec_batch_lock_neg --neg
.PHONY: exec_batch_lock

# R86-86A (Wave V4): CPU-only ASan+UBSan + TSan test for early idle-hw0 TicketBatch flush & execNbResolveEx raw V# cache.
WAVE_V4_SRCS := src/exec/exec.c src/exec/exec_check.c src/exec/exec_native_bind.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c
$(BUILD)/test_wave_v4_exec: tests/unit/test_wave_v4_exec.c $(WAVE_V4_SRCS) $(RA_LIB) src/exec/exec_dev.h src/exec/exec_batch_idle.h src/exec/exec_native_bind.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_wave_v4_exec.c $(WAVE_V4_SRCS) $(RA_LIB) -lpthread -o $@
$(BUILD)/test_wave_v4_exec_tsan: tests/unit/test_wave_v4_exec.c $(WAVE_V4_SRCS) $(RA_LIB) src/exec/exec_dev.h src/exec/exec_batch_idle.h src/exec/exec_native_bind.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_wave_v4_exec.c $(WAVE_V4_SRCS) $(RA_LIB) -lpthread -o $@
test_wave_v4_exec: $(BUILD)/test_wave_v4_exec $(BUILD)/test_wave_v4_exec_tsan
	@$(BUILD)/test_wave_v4_exec
	@TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_wave_v4_exec_tsan

# The [BATCH_DRY_WAKE] log, CPU only: ASan+UBSan, TSan, planted faults, and the reader of the log.
DRY_WAKE_SRCS := $(filter-out src/exec/exec.c src/exec/exec_native_bind.c,$(WAVE_V4_SRCS))
DRY_WAKE_CC := $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -Wall -Wextra -Werror -Iinclude -Isrc/exec -I.
$(BUILD)/test_batch_dry_wake: tests/unit/test_batch_dry_wake.c src/exec/exec.c $(DRY_WAKE_SRCS) src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(DRY_WAKE_CC) -fsanitize=address,undefined -fno-sanitize-recover=all $< $(DRY_WAKE_SRCS) -lpthread -o $@
$(BUILD)/test_batch_dry_wake_tsan: tests/unit/test_batch_dry_wake.c src/exec/exec.c $(DRY_WAKE_SRCS) src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(DRY_WAKE_CC) -fsanitize=thread $< $(DRY_WAKE_SRCS) -lpthread -o $@
.PHONY: test_batch_dry_wake
test_batch_dry_wake: $(BUILD)/test_batch_dry_wake $(BUILD)/test_batch_dry_wake_tsan
	@$(BUILD)/test_batch_dry_wake
	@TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_batch_dry_wake_tsan
	@CC="$(DRY_WAKE_CC)" python3 -B tests/unit/batch_dry_wake_faults.py $(BUILD) $(DRY_WAKE_SRCS)
	@python3 -B tools/bench/test_dry_wake.py
	@python3 -B tools/bench/test_start_split.py

# CPU-only ASan+UBSan + TSan test for the stage bind memo (exec_bind_memo.h) and the native-bind resolver
# (page-pin coalescing, CPU slot tables, dependency capture, CB re-resolve decode, descriptor decode cache).
BIND_MEMO_DEPS := tests/unit/test_bind_memo.c src/exec/exec_native_bind.c src/exec/exec_bind_memo.h src/exec/exec_native_bind.h include/exec.h include/mem.h include/gpu_abi.h src/gpuc/v2/access2.h
$(BUILD)/test_bind_memo: $(BIND_MEMO_DEPS) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_bind_memo.c src/exec/exec_native_bind.c -lpthread -o $@
$(BUILD)/test_bind_memo_tsan: $(BIND_MEMO_DEPS) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_bind_memo.c src/exec/exec_native_bind.c -lpthread -o $@
test_bind_memo: $(BUILD)/test_bind_memo $(BUILD)/test_bind_memo_tsan
	@$(BUILD)/test_bind_memo
	@TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_bind_memo_tsan


# The real path, submit to use, on the GPU: XN_GPU_LEASE_HELD=1 (the GPU lock).
$(BUILD)/ahead_gpu.metallib: tests/unit/ahead_gpu.metal | $(BUILD)
	xcrun --sdk macosx metal -mmacosx-version-min=26.0 -Werror -c $< -o $(BUILD)/ahead_gpu.air
	xcrun --sdk macosx metallib $(BUILD)/ahead_gpu.air -o $@
$(BUILD)/test_bind_ahead_gpu: tests/unit/test_bind_ahead_gpu.m tests/unit/mem_limit.h src/exec/exec_dev.h $(BUILD)/libxnative_core.a $(RA_LIB) $(BUILD)/ahead_gpu.metallib | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/tex -Isrc/mem $< $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
test_bind_ahead_gpu: $(BUILD)/test_bind_ahead_gpu
	$(BUILD)/test_bind_ahead_gpu
.PHONY: test_bind_ahead_gpu

# R86-70A: AB-BA deadlock regression test (touch()/current() slot.busy vs exec map_run + execProducerWait Phase 1).
MAP_DEADLOCK_SRCS := src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/tex/tex_store.c src/tex/tex_format.c src/tex/tex_layout.c
$(BUILD)/test_map_busy_deadlock: tests/unit/test_map_busy_deadlock.c $(MAP_DEADLOCK_SRCS) $(RA_LIB) src/exec/exec_dev.h include/exec.h include/tex.h include/mem.h include/xn_ra.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/tex tests/unit/test_map_busy_deadlock.c $(MAP_DEADLOCK_SRCS) $(RA_LIB) -lpthread -o $@
$(BUILD)/test_map_busy_deadlock_tsan: tests/unit/test_map_busy_deadlock.c $(MAP_DEADLOCK_SRCS) $(RA_LIB) src/exec/exec_dev.h include/exec.h include/tex.h include/mem.h include/xn_ra.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/tex tests/unit/test_map_busy_deadlock.c $(MAP_DEADLOCK_SRCS) $(RA_LIB) -lpthread -o $@
test_map_busy_deadlock: $(BUILD)/test_map_busy_deadlock $(BUILD)/test_map_busy_deadlock_tsan
	@$(BUILD)/test_map_busy_deadlock
	@$(BUILD)/test_map_busy_deadlock --neg
	@TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_map_busy_deadlock_tsan

# A draw waits for an early DirectStorage upload that the game has been told of: the game's own calls on the real dstorage, gfx, owner and
# executor (CPU, mock device). No sanitizers: they lie where the title's memory is.
EARLY_SEEN_CC = $(CC) $(filter-out -MMD -MP,$(CFLAGS)) -g -Wno-unused-function -Isrc/exec -Isrc/tex -Isrc/mem -Isrc/gfx -Itests/unit
EARLY_SEEN_OBJ := $(OBJ)/gpuc_metal.o $(OBJ)/gpuc_decode.o $(OBJ)/gpuc_open.o $(OBJ)/gpuc_inputs.o
EARLY_SEEN_IN := tests/unit/test_early_seen.c $(filter-out src/exec/exec.c,$(MAP_DEADLOCK_SRCS)) src/exec/xn_tm_cost.c src/tex/xn_tm_tex.c src/exec/xn_bc.c src/mem/xn_tm_guard.c src/app/dstorage.c
$(BUILD)/test_early_seen: $(EARLY_SEEN_IN) src/exec/exec.c tests/unit/test_map_busy_deadlock.c tests/unit/gfx_mock.h src/exec/exec_dev.h include/exec.h include/tex.h include/mem.h include/xnative_dstorage.h $(GFX_LIB) $(RA_LIB) $(EARLY_SEEN_OBJ) | $(BUILD)
	$(EARLY_SEEN_CC) $(EARLY_SEEN_IN) src/exec/exec.c $(GFX_LIB) $(RA_LIB) $(EARLY_SEEN_OBJ) -lz -lpthread -o $@
$(BUILD)/test_early_seen_neg: $(BUILD)/test_early_seen
	sed 's/else if (shown_by_row(ci)) {/else if (0 \&\& shown_by_row(ci)) {/' src/exec/exec.c >$(BUILD)/exec_early_seen_neg.c
	! cmp -s src/exec/exec.c $(BUILD)/exec_early_seen_neg.c
	$(EARLY_SEEN_CC) $(EARLY_SEEN_IN) $(BUILD)/exec_early_seen_neg.c $(GFX_LIB) $(RA_LIB) $(EARLY_SEEN_OBJ) -lz -lpthread -o $@
early_seen: $(BUILD)/test_early_seen $(BUILD)/test_early_seen_neg
	$(BUILD)/test_early_seen
	$(BUILD)/test_early_seen_neg --neg
.PHONY: early_seen

# R86-2B: exec handle storage pool (ids never reused, slots recycled behind a quarantine): O2, ASan+UBSan, TSan.
EXEC_HPOOL_SRCS := src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c
$(BUILD)/test_exec_handle_pool: tests/unit/test_exec_handle_pool.c $(EXEC_HPOOL_SRCS) $(RA_LIB) src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_handle_pool.c $(EXEC_HPOOL_SRCS) $(RA_LIB) -lpthread -o $@
$(BUILD)/test_exec_handle_pool_asan: tests/unit/test_exec_handle_pool.c $(EXEC_HPOOL_SRCS) $(RA_LIB) src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_handle_pool.c $(EXEC_HPOOL_SRCS) $(RA_LIB) -lpthread -o $@
$(BUILD)/test_exec_handle_pool_tsan: tests/unit/test_exec_handle_pool.c $(EXEC_HPOOL_SRCS) $(RA_LIB) src/exec/exec_dev.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_handle_pool.c $(EXEC_HPOOL_SRCS) $(RA_LIB) -lpthread -o $@
test_exec_handle_pool: $(BUILD)/test_exec_handle_pool $(BUILD)/test_exec_handle_pool_asan $(BUILD)/test_exec_handle_pool_tsan
	@$(BUILD)/test_exec_handle_pool
	@$(BUILD)/test_exec_handle_pool_asan
	@TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_exec_handle_pool_tsan

# The textures of a dispatch in the barrier bookkeeping, looked up once (src/exec/exec_bd_tex.h). bd_tex_time: ns per texture, on a quiet Mac.
BD_TEX_DEPS = tests/unit/test_exec_bd_tex.c tests/unit/mem_pin_mock.h src/exec/exec_bd_tex.h src/exec/exec_bar_defer.h $(EXEC_HPOOL_SRCS) $(RA_LIB) src/exec/exec_dev.h include/exec.h include/mem.h
BD_TEX_CC = $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_bd_tex.c $(EXEC_HPOOL_SRCS) $(RA_LIB) -lpthread
$(BUILD)/test_exec_bd_tex: $(BD_TEX_DEPS) | $(BUILD)
	$(BD_TEX_CC) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $@
$(BUILD)/test_exec_bd_tex_time: $(BD_TEX_DEPS) | $(BUILD)
	$(BD_TEX_CC) -O2 -o $@
.PHONY: bd_tex_time
test_exec_bd_tex: $(BUILD)/test_exec_bd_tex
	@$(BUILD)/test_exec_bd_tex
	@$(BUILD)/test_exec_bd_tex --neg
bd_tex_time: $(BUILD)/test_exec_bd_tex_time
	@$(BUILD)/test_exec_bd_tex_time --time

# R85-5 (P3): XNATIVE_CONV_MERGE upload planner (src/exec/exec_conv_merge.h) under a hazard-checking GPU model.
$(BUILD)/test_conv_merge: tests/unit/test_conv_merge.c src/exec/exec_conv_merge.h src/exec/exec_upload.h src/tex/tex_layout.c src/tex/tex_format.c src/tex/tex_equations.inc include/tex.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/tex tests/unit/test_conv_merge.c src/tex/tex_layout.c src/tex/tex_format.c -o $@

conv_merge: $(BUILD)/test_conv_merge

test_conv_merge: $(BUILD)/test_conv_merge
	@$(BUILD)/test_conv_merge
	@out=$$($(BUILD)/test_conv_merge --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 11/11'

# R86-59B: [MSC_PS_MISS] helpers (src/exec/exec_prof_detail.h) vs brute-force oracles.
$(BUILD)/test_prof_detail: tests/unit/test_prof_detail.c src/exec/exec_prof_detail.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_prof_detail.c -o $@

test_prof_detail: $(BUILD)/test_prof_detail
	@$(BUILD)/test_prof_detail
	@out=$$($(BUILD)/test_prof_detail --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED 2/2'

# R86-60D: XNATIVE_P2_SCHED state machine + XNATIVE_P2_TIMELINE math (src/exec/exec_p2_sched.h) vs a GPU queue model.
$(BUILD)/test_p2_sched: tests/unit/test_p2_sched.c src/exec/exec_p2_sched.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_p2_sched.c -o $@

test_p2_sched: $(BUILD)/test_p2_sched
	@$(BUILD)/test_p2_sched
	@out=$$($(BUILD)/test_p2_sched --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED 6/6'

# The mark in image descriptors: our writers, our shader texts and the pack's rows must agree. Reads a few rows of the pack with metal-objdump.
.PHONY: test_pack_marks
test_pack_marks:
	@python3 -B tests/unit/test_pack_marks.py

# Refused pack shaders by name and reason. --limits compiles every compute row (minutes of CPU): run it under the build lock.
$(BUILD)/test_pack_refused: tests/unit/test_pack_refused.m src/exec/shader_pack.h src/exec/cache.h $(OBJ)/cache.o $(OBJ)/shader_pack.o $(OBJ)/xn_audit.o $(OBJ)/xn_prof.o | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec tests/unit/test_pack_refused.m $(OBJ)/cache.o $(OBJ)/shader_pack.o $(OBJ)/xn_audit.o $(OBJ)/xn_prof.o -framework Foundation -framework Metal -o $@

# R85-9 Stage A (XNATIVE_CULL_OVERLAP) proof / routing model (src/exec/exec_cull_ovl.h) against a brute-force oracle.
$(BUILD)/test_exec_cull_overlap: tests/unit/test_exec_cull_overlap.c src/exec/exec_cull_ovl.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_cull_overlap.c -o $@

exec_cull_overlap: $(BUILD)/test_exec_cull_overlap

test_exec_cull_overlap: $(BUILD)/test_exec_cull_overlap
	@$(BUILD)/test_exec_cull_overlap
	@out=$$($(BUILD)/test_exec_cull_overlap --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 6/6'

# R86-67B Rank #6a: per-texture peer-queue sync in flush_pending_tex_upgrades (src/exec/exec_tex_upg_peer.h).
.PHONY: tex_upg_peer test_tex_upg_peer
$(BUILD)/test_tex_upg_peer: tests/unit/test_tex_upg_peer.c src/exec/exec_tex_upg_peer.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_tex_upg_peer.c -o $@

tex_upg_peer: $(BUILD)/test_tex_upg_peer

test_tex_upg_peer: $(BUILD)/test_tex_upg_peer
	@$(BUILD)/test_tex_upg_peer
	@out=$$($(BUILD)/test_tex_upg_peer --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 5/5'

# R86-51 (XNATIVE_RP_KEEP_OPEN) cross-stream render-encoder keep-open model (src/exec/exec_rp_keep.h) against a
# history oracle; --neg: all 5 negative controls must be caught.
$(BUILD)/test_rp_keep_open: tests/unit/test_rp_keep_open.c src/exec/exec_rp_keep.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_rp_keep_open.c -o $@

rp_keep_open: $(BUILD)/test_rp_keep_open

test_rp_keep_open: $(BUILD)/test_rp_keep_open
	@$(BUILD)/test_rp_keep_open
	@out=$$($(BUILD)/test_rp_keep_open --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 6/6'

# R86-13 (12A-3, XNATIVE_BAR_DEFER) exact-access Bernstein barrier deferral model (src/exec/exec_bar_defer.h) against a
# brute-force execution oracle; --neg: all 7 negative controls must be caught.
$(BUILD)/test_exec_bar_defer: tests/unit/test_exec_bar_defer.c src/exec/exec_bar_defer.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_bar_defer.c -o $@

exec_bar_defer: $(BUILD)/test_exec_bar_defer

test_exec_bar_defer: $(BUILD)/test_exec_bar_defer
	@$(BUILD)/test_exec_bar_defer
	@out=$$($(BUILD)/test_exec_bar_defer --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 10/10'

# R86-53 XNATIVE_BAR_DEFER x XNATIVE_CULL_OVERLAP composition (src/exec/exec_bd_co.h): a combined engine model (cull
# routing + compute deferral + queue / encoder barriers) against a transitive guest-order vs hardware-order oracle;
# --neg: every negative control must be caught.
$(BUILD)/test_bar_defer_cull: tests/unit/test_bar_defer_cull.c src/exec/exec_bd_co.h src/exec/exec_bar_defer.h src/exec/exec_cull_ovl.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_bar_defer_cull.c -o $@

bar_defer_cull: $(BUILD)/test_bar_defer_cull

test_bar_defer_cull: $(BUILD)/test_bar_defer_cull
	@$(BUILD)/test_bar_defer_cull
	@out=$$($(BUILD)/test_bar_defer_cull --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 7/7'

# R86-17 console 1-D indirect DispatchMesh normalization (src/exec/exec_ind_plan.h): routing truth tables, the CPU
# reference of exec_kernels.inc `over`, end-to-end launch model; --neg: all 9 negative controls must be caught.
$(BUILD)/test_exec_ind_1d: tests/unit/test_exec_ind_1d.c src/exec/exec_ind_plan.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_ind_1d.c -o $@

exec_ind_1d: $(BUILD)/test_exec_ind_1d

test_exec_ind_1d: $(BUILD)/test_exec_ind_1d
	@$(BUILD)/test_exec_ind_1d
	@out=$$($(BUILD)/test_exec_ind_1d --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 11/11'

# Check when to split BLAS and TLAS batches and when to defer compact size queries.
$(BUILD)/test_rt_batch: tests/unit/test_rt_batch.c src/exec/exec_rt_batch.h include/exec.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_rt_batch.c -o $@

rt_batch: $(BUILD)/test_rt_batch

test_rt_batch: $(BUILD)/test_rt_batch
	@$(BUILD)/test_rt_batch
	@out=$$($(BUILD)/test_rt_batch --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 21/21'

# Waits that reach their job through a step in between (src/exec/exec_bar_chain.h); --neg: all 9 faults found. On the GPU: test_run_labels_gpu --chain.
$(BUILD)/test_exec_bar_chain: tests/unit/test_exec_bar_chain.c src/exec/exec_bar_chain.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_exec_bar_chain.c -o $@

test_exec_bar_chain: $(BUILD)/test_exec_bar_chain
	@$(BUILD)/test_exec_bar_chain
	@out=$$($(BUILD)/test_exec_bar_chain --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 11/11'

# Which waits for other queues a ticket marks for its cache barriers, with presents in between (xnBarPeerMarks, src/exec/exec_bar_vis.h).
# Through the real exec.c: test_exec_async_compute, test_present_keeps_the_mark.
.PHONY: bar_peer_marks test_bar_peer_marks
$(BUILD)/test_bar_peer_marks: tests/unit/test_bar_peer_marks.c src/exec/exec_bar_vis.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_bar_peer_marks.c -o $@

bar_peer_marks: $(BUILD)/test_bar_peer_marks

test_bar_peer_marks: $(BUILD)/test_bar_peer_marks
	@$(BUILD)/test_bar_peer_marks

$(BUILD)/test_exec_bar_war: tests/unit/test_exec_bar_war.c src/exec/exec_bar_war.h src/exec/exec_bar_vis.h include/exec.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_bar_war.c -o $@

exec_bar_war: $(BUILD)/test_exec_bar_war

test_exec_bar_war: $(BUILD)/test_exec_bar_war
	@$(BUILD)/test_exec_bar_war
	@out=$$($(BUILD)/test_exec_bar_war --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 9/9'

$(BUILD)/test_rt_copy_batch: tests/unit/test_rt_copy_batch.c src/exec/exec_rt_copy_batch.h include/exec.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_rt_copy_batch.c -o $@

rt_copy_batch: $(BUILD)/test_rt_copy_batch

test_rt_copy_batch: $(BUILD)/test_rt_copy_batch
	@$(BUILD)/test_rt_copy_batch
	@out=$$($(BUILD)/test_rt_copy_batch --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 7/7'

# R86-66A only-mode TLAS instance verdicts (src/exec/exec_rt_instances.inc, shared C/MSL classifier): transform
# predicate, verdict table, resolved/dropped counters, MSL embedding; --neg: all 7 mutants caught (incl. old counter).
# gnu11: the .inc carries the MSL source as a raw string literal.
$(BUILD)/test_rt_inst_diag: tests/unit/test_rt_inst_diag.c src/exec/exec_rt_instances.inc | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_rt_inst_diag.c -o $@

rt_inst_diag: $(BUILD)/test_rt_inst_diag

test_rt_inst_diag: $(BUILD)/test_rt_inst_diag
	@$(BUILD)/test_rt_inst_diag
	@out=$$($(BUILD)/test_rt_inst_diag --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 10/10'

# R86-67B native TLAS refit eligibility (src/exec/exec_rt_prebuild.h) and the overlapped
# direct finish predicate (src/exec/exec_rt_direct.h): exhaustive flag/count/age matrix vs an
# independent oracle, wide=0 == pre-R86-67B baseline, refit-usage invariant; --neg: all 16 mutants caught. CPU only.
.PHONY: rt_tlas_refit test_rt_tlas_refit
$(BUILD)/test_rt_tlas_refit: tests/unit/test_rt_tlas_refit.c src/exec/exec_rt_prebuild.h src/exec/exec_rt_direct.h include/exec.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_rt_tlas_refit.c -o $@

rt_tlas_refit: $(BUILD)/test_rt_tlas_refit

test_rt_tlas_refit: $(BUILD)/test_rt_tlas_refit
	@$(BUILD)/test_rt_tlas_refit
	@out=$$($(BUILD)/test_rt_tlas_refit --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 16/16'

# The CPU model checks when to replace a failed Metal command queue and how to advance its events.
$(BUILD)/test_exec_mtl4_recover: tests/unit/test_exec_mtl4_recover.c src/exec/exec_mtl4_recover.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_mtl4_recover.c -o $@

exec_mtl4_recover: $(BUILD)/test_exec_mtl4_recover

test_exec_mtl4_recover: $(BUILD)/test_exec_mtl4_recover
	@$(BUILD)/test_exec_mtl4_recover
	@out=$$($(BUILD)/test_exec_mtl4_recover --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 14/14'

# R86-16d MSC fallback helpers (src/exec/exec_msc_typeview.h): F1 view-type matrix, view-row UAV descriptor decode,
# env.tag slot field, MSC atomic parity / 64-bit atomic gates. `--neg` must catch every planted mismatch.
$(BUILD)/test_exec_msc_typeview: tests/unit/test_exec_msc_typeview.c src/exec/exec_msc_typeview.h src/exec/exec_rb_slots.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_exec_msc_typeview.c -o $@

exec_msc_typeview: $(BUILD)/test_exec_msc_typeview

test_exec_msc_typeview: $(BUILD)/test_exec_msc_typeview
	@$(BUILD)/test_exec_msc_typeview
	@out=$$($(BUILD)/test_exec_msc_typeview --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 32/32'

# R86-48 MSC UAV class pixel-format views (src/exec/exec_msc_fmtview.h): plan matrix + per-row cache ways.
# `--neg` must catch every planted wrong oracle / cache model.
$(BUILD)/test_msc_fmtview: tests/unit/test_msc_fmtview.c src/exec/exec_msc_fmtview.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_msc_fmtview.c -o $@

msc_fmtview: $(BUILD)/test_msc_fmtview

test_msc_fmtview: $(BUILD)/test_msc_fmtview
	@$(BUILD)/test_msc_fmtview
	@out=$$($(BUILD)/test_msc_fmtview --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 4/4'

# R86-60B XNATIVE_MSC_ATOM64_SINK route (src/exec/exec_msc_typeview.h xnMscAtom64Route) vs the legacy atom64 guard.
# `--neg` must catch every planted broken model.
$(BUILD)/test_msc_atom64_sink: tests/unit/test_msc_atom64_sink.c src/exec/exec_msc_typeview.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_msc_atom64_sink.c -o $@

msc_atom64_sink: $(BUILD)/test_msc_atom64_sink

test_msc_atom64_sink: $(BUILD)/test_msc_atom64_sink
	@$(BUILD)/test_msc_atom64_sink
	@out=$$($(BUILD)/test_msc_atom64_sink --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 6/6'

# R86-28 shader-pack vs optional specialization preference (src/exec/exec_pack_pref.h). `--neg` must catch every mutant.
$(BUILD)/test_pack_spec_pref: tests/unit/test_pack_spec_pref.c src/exec/exec_pack_pref.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_pack_spec_pref.c -o $@

pack_spec_pref: $(BUILD)/test_pack_spec_pref

test_pack_spec_pref: $(BUILD)/test_pack_spec_pref
	@$(BUILD)/test_pack_spec_pref
	@out=$$($(BUILD)/test_pack_spec_pref --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 22/22'

# Who may begin a big compile (src/exec/cache_heavy.h). CPU only.
$(BUILD)/test_cache_heavy: tests/unit/test_cache_heavy.c src/exec/cache_heavy.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Isrc/exec tests/unit/test_cache_heavy.c -lpthread -o $@
.PHONY: test_cache_heavy
test_cache_heavy: $(BUILD)/test_cache_heavy
	@$(BUILD)/test_cache_heavy

# R86-25 compact archive re-pack (src/exec/cache_repack.h): manifest v1 compatibility + compact flag, newest-shard-wins
# routing, re-pack verdict/dedup/batching/exit bounds, and a two-session model. `--neg` must catch every planted bug.
$(BUILD)/test_cache_repack: tests/unit/test_cache_repack.c src/exec/cache_repack.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_cache_repack.c -o $@

cache_repack: $(BUILD)/test_cache_repack

test_cache_repack: $(BUILD)/test_cache_repack
	@$(BUILD)/test_cache_repack
	@out=$$($(BUILD)/test_cache_repack --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 14/14'

# R86-43 ring chunk pool policy (src/exec/exec_chunk_pool.h): units + r86_40 workload model; --neg reproduces the churn.
# R86-54: exact BC import rectangles -- CPU differential (real layouts, texJobs oracle, Rust exact jobs, kernel / quad
# byte simulation). CPU only.
$(BUILD)/test_bc_exact_rect: tests/unit/test_bc_exact_rect.c src/tex/tex_layout.c src/tex/tex_format.c src/tex/tex_equations.inc src/exec/exec_upload.h src/exec/exec_conv_merge.h include/xn_ra.h $(RA_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/tex -Isrc/exec tests/unit/test_bc_exact_rect.c src/tex/tex_layout.c src/tex/tex_format.c $(RA_LIB) -lpthread -o $@

test_bc_exact_rect: $(BUILD)/test_bc_exact_rect
	@$(BUILD)/test_bc_exact_rect
	@out=$$($(BUILD)/test_bc_exact_rect --neg 2>&1); rc=$$?; printf '%s\n' "$$out" | tail -3; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED 2/2'

$(BUILD)/test_exec_chunk_pool: tests/unit/test_exec_chunk_pool.c src/exec/exec_chunk_pool.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/exec tests/unit/test_exec_chunk_pool.c -o $@

test_exec_chunk_pool: $(BUILD)/test_exec_chunk_pool
	@$(BUILD)/test_exec_chunk_pool
	@out=$$($(BUILD)/test_exec_chunk_pool --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED'


# 64-bit float addition in whole numbers (src/gpuc/backend/dxil_f64.h) against the processor's doubles. The second build plants a wrong rounding.
$(BUILD)/test_dxil_f64: tests/unit/test_dxil_f64.c src/gpuc/backend/dxil_f64.h | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror tests/unit/test_dxil_f64.c -o $@
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -DFAULT=1 tests/unit/test_dxil_f64.c -o $@_neg
dxil_f64: $(BUILD)/test_dxil_f64
	$(BUILD)/test_dxil_f64
	! $(BUILD)/test_dxil_f64_neg
.PHONY: dxil_f64

# The kind of a float (v_cmp_class) as ranges on its bits, src/gpuc/backend/dxil_class.h. Four builds with a planted fault.
$(BUILD)/test_dxil_class: tests/unit/test_dxil_class.c src/gpuc/backend/dxil_class.h | $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Wno-undef $< -o $@
	for k in 1 2 3 4; do $(CC) -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-variable -DFAULT=$$k $< -o $@_neg$$k || exit 1; done
dxil_class: $(BUILD)/test_dxil_class
	$(BUILD)/test_dxil_class
	for k in 1 2 3 4; do ! $(BUILD)/test_dxil_class_neg$$k || exit 1; done
.PHONY: dxil_class

# A stretch that only sorts one small number is read from a table (dxil_table.h). Twenty builds against a header with a planted fault. DXIL_TABLE_BLOBS: a file with paths of <hash>.c.bin.
$(BUILD)/test_dxil_table: tests/unit/test_dxil_table.c tests/unit/lane_sim.h tests/unit/plant_table.sh $(GPUC_DIR)/backend/dxil_table.h $(GPUC_DIR)/backend/dxil_alone.h $(GPUC_DIR)/backend/dxil_range.h $(BUILD)/test_lane_pairs $(SHADER_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc/gpuc $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do ./tests/unit/plant_table.sh $$k $(BUILD)/plant_table$$k && $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -I$(BUILD)/plant_table$$k -Iinclude -Isrc/gpuc -Isrc/gpuc/backend $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@_neg$$k || exit 1; done
dxil_table: $(BUILD)/test_dxil_table
	$(BUILD)/test_dxil_table $(if $(DXIL_TABLE_BLOBS),--blobs $(DXIL_TABLE_BLOBS))
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do $(BUILD)/test_dxil_table_neg$$k --neg || exit 1; done
.PHONY: dxil_table

# A console lane that runs alone is the same lane (dxil_alone.h), numbers stay in their range (dxil_range.h). Forty-five builds against headers with a planted fault. DXIL_ALONE_BLOBS: a file with paths of <hash>.c.bin.
$(BUILD)/test_dxil_alone: tests/unit/test_dxil_alone.c tests/unit/lane_sim.h tests/unit/plant_alone.sh $(GPUC_DIR)/backend/dxil_alone.h $(GPUC_DIR)/backend/dxil_range.h $(BUILD)/test_lane_pairs $(SHADER_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc/gpuc $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45; do ./tests/unit/plant_alone.sh $$k $(BUILD)/plant$$k && $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -I$(BUILD)/plant$$k -Iinclude -Isrc/gpuc $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@_neg$$k || exit 1; done
dxil_alone: $(BUILD)/test_dxil_alone
	$(BUILD)/test_dxil_alone $(if $(DXIL_ALONE_BLOBS),--blobs $(DXIL_ALONE_BLOBS))
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45; do $(BUILD)/test_dxil_alone_neg$$k --neg || exit 1; done
.PHONY: dxil_alone

# A stretch of code that stands twice runs once for both sets of lanes (compile/join.h), held against the program as it was. Thirteen builds with a planted fault. JOIN_ROW: <hash>.c.bin of the shader whose row asks for it. CPU only.
$(BUILD)/test_join: tests/unit/test_join.c tests/unit/lane_sim.h tests/unit/plant_join.sh $(GPUC_DIR)/compile/join.h $(BUILD)/test_lane_pairs $(SHADER_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc/gpuc $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13; do ./tests/unit/plant_join.sh $$k $(BUILD)/pj$$k && $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-variable -Wno-unused-but-set-variable -I$(BUILD)/pj$$k -Iinclude -Isrc/gpuc $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@_neg$$k || exit 1; done
join: $(BUILD)/test_join
	$(BUILD)/test_join $(if $(JOIN_ROW),--row $(JOIN_ROW))
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13; do $(BUILD)/test_join_neg$$k --neg || exit 1; done
.PHONY: join

# A stretch the program holds many times over runs once at its end (compile/join_many.h), held against the program as it was. Thirteen builds with a planted fault. JOIN_MANY_ROW: <hash>.p.bin of the shader with the row,
# JOIN_MANY_PATCH: words that let more made-up lanes into its copies. CPU only.
$(BUILD)/test_join_many: tests/unit/test_join_many.c tests/unit/lane_sim.h tests/unit/plant_join_many.sh $(GPUC_DIR)/compile/join_many.h $(BUILD)/test_lane_pairs $(SHADER_LIB) | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc/gpuc $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13; do ./tests/unit/plant_join_many.sh $$k $(BUILD)/pjm$$k && $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-variable -I$(BUILD)/pjm$$k -Iinclude -Isrc/gpuc $< $(BUILD)/test_lane_pairs_compile.o $(SHADER_LIB) -lz -lpthread -o $@_neg$$k || exit 1; done
join_many: $(BUILD)/test_join_many
	$(BUILD)/test_join_many $(if $(JOIN_MANY_ROW),--row $(JOIN_MANY_ROW) $(if $(JOIN_MANY_PATCH),--patch $(JOIN_MANY_PATCH)))
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13; do $(BUILD)/test_join_many_neg$$k --neg || exit 1; done
.PHONY: join_many

# A descriptor out of memory worked out once for all its reads (dxil_once.h) against today's way for each read, cut out of dxil_emit.c. Nineteen builds with a planted fault. CPU only.
$(BUILD)/test_dxil_once: tests/unit/test_dxil_once.c tests/unit/plant_once.sh $(GPUC_DIR)/backend/dxil_once.h $(GPUC_DIR)/backend/dxil_emit.c | $(BUILD)
	for k in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19; do ./tests/unit/plant_once.sh $$k $(BUILD)/once$$k && $(CC) -std=c2x -O2 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -I$(BUILD)/once$$k -Iinclude -Isrc/gpuc $< -o $@_$$k || exit 1; done
	cp $@_0 $@
dxil_once: $(BUILD)/test_dxil_once
	$(BUILD)/test_dxil_once
	for k in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19; do $(BUILD)/test_dxil_once_$$k --neg || exit 1; done
.PHONY: dxil_once

# A loop-free piece of the control flow as nested ifs (src/gpuc/v2/nest.h) against a walk through the graph. Eight builds with a planted fault. CPU only.
$(BUILD)/test_nest: tests/unit/test_nest.c tests/unit/plant_nest.sh $(GPUC_DIR)/v2/nest.h $(GPUC_DIR)/v2/v2.h | $(BUILD)
	for k in 0 1 2 3 4 5 6 7 8; do ./tests/unit/plant_nest.sh $$k $(BUILD)/nest$$k.h && $(CC) -std=c2x -O2 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -Iinclude -Isrc/gpuc -DNEST_H='"../../$(BUILD)/nest'$$k'.h"' $< -o $@_$$k || exit 1; done
	cp $@_0 $@
nest: $(BUILD)/test_nest
	$(BUILD)/test_nest
	for k in 1 2 3 4 5 6 7 8; do $(BUILD)/test_nest_$$k --neg || exit 1; done
.PHONY: nest

# A gather at a level of its own on Apple's converter (dxGatherAt, dxil_emit.c) against g_gather of our Metal text. About a second of GPU for each of the four; three have a planted fault.
$(BUILD)/test_gather_level_gpu: tests/unit/test_gather_level_gpu.m src/gpuc/compile/images.metal | $(BUILD)
	for k in 0 1 2 3; do $(CC) -arch arm64 -mmacosx-version-min=26.4 -fobjc-arc -O2 -Wall -Wextra -Werror -DFAULT=$$k $< -framework Foundation -framework Metal -o $@_$$k || exit 1; done
	cp $@_0 $@
gather_level_gpu: $(BUILD)/test_gather_level_gpu
	$(BUILD)/test_gather_level_gpu src/gpuc/compile/images.metal
	for k in 1 2 3; do ! $(BUILD)/test_gather_level_gpu_$$k src/gpuc/compile/images.metal || exit 1; done
.PHONY: gather_level_gpu

# The driver that frees texture copies nothing can reach (src/gfx/xn_tm_free.c) on the real owner, with a fake game. The
# second build looks for data races.
TM_FREE_CC := $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -Wall -Wextra -Werror -Iinclude -Isrc/gfx -DXN_TM_FREE_TEST
TM_FREE_IN := tests/unit/test_xn_tm_free.c src/gfx/xn_tm_free.c $(BUILD)/libxn_tm_owner.a -lpthread
$(BUILD)/libxn_tm_owner.a: tests/texmem/owner_lib.rs $(wildcard src/core_rs/texmem/*.rs) | $(BUILD)
	rustc +1.100.0 --edition 2024 -O -C debug-assertions=yes -C panic=abort --crate-type staticlib $< -o $@
$(BUILD)/test_xn_tm_free: tests/unit/test_xn_tm_free.c src/gfx/xn_tm_free.c src/gfx/xn_tm_free.h include/xn_tm.h $(BUILD)/libxn_tm_owner.a
	$(TM_FREE_CC) -fsanitize=address,undefined -fno-sanitize-recover=all $(TM_FREE_IN) -o $@
	$(TM_FREE_CC) -fsanitize=thread $(TM_FREE_IN) -o $@_tsan
# Page edits told in runs (XN_TEXMEM_MAPS): the owner alone, then with the real executor and the real old engine. _neg plants the faults.
TM_RUN_IN := tests/unit/test_tm_map_run.c
$(BUILD)/test_tm_map_run: $(TM_RUN_IN) include/xn_tm.h $(BUILD)/libxn_tm_owner.a
	$(TM_FREE_CC) -fsanitize=address,undefined -fno-sanitize-recover=all $(TM_RUN_IN) $(BUILD)/libxn_tm_owner.a -lpthread -o $@
	$(TM_FREE_CC) -fsanitize=thread $(TM_RUN_IN) $(BUILD)/libxn_tm_owner.a -lpthread -o $@_tsan
.PHONY: tm_map_run tm_map_run_neg
tm_map_run: $(BUILD)/test_tm_map_run $(BUILD)/test_exec_map_run
	$(BUILD)/test_tm_map_run
	TSAN_OPTIONS=halt_on_error=1 $(BUILD)/test_tm_map_run_tsan
	$(BUILD)/test_exec_map_run
tm_map_run_neg: $(BUILD)/test_tm_map_run $(BUILD)/test_exec_map_run
	python3 tests/unit/tm_map_run_mutants.py $(BUILD)/tm_map_run_mutants '$(TM_FREE_CC) $(TM_RUN_IN) {lib} -lpthread -o {out}' '$(TM_HOME_CC) tests/unit/test_exec_map_run.c {srcs} $(RA_LIB) -lpthread -o {out}' '$(MAP_DEADLOCK_SRCS)' $(MUT)
# Bytes converted again after the game read them again (src/gfx/xn_tm_again.c).
TM_AGAIN_IN := tests/unit/test_xn_tm_again.c src/gfx/xn_tm_again.c src/app/dstorage.c src/exec/xn_prof.c $(BUILD)/libxn_tm_owner.a
$(BUILD)/test_xn_tm_again: $(TM_AGAIN_IN) include/xn_tm.h src/gfx/xn_tm_again.h include/xn_prof.h include/xnative_dstorage.h | $(BUILD)
	$(TM_FREE_CC) -fsanitize=address,undefined -fno-sanitize-recover=all -Iinclude -Isrc/gfx -Isrc/exec $(TM_AGAIN_IN) -lz -lpthread -o $@
# The new texture memory writes guest memory only where the old path does (src/gfx/xn_tm_game.c on the real owner).
TM_SAFE_IN := tests/unit/test_tm_safe.c src/gfx/xn_tm_again.c src/gfx/xn_tm_late.c src/tex/xn_tm_tex.c src/tex/tex_layout.c src/tex/tex_format.c src/exec/xn_bc.c src/exec/exec_check.c src/exec/xn_prof.c
TM_SAFE_CC := $(TM_FREE_CC) -Isrc/exec -Isrc/tex -Isrc/mem $(TM_SAFE_IN)
$(BUILD)/test_tm_safe: $(TM_SAFE_IN) src/gfx/xn_tm_game.c src/gfx/xn_tm_game.h $(RA_LIB) | $(BUILD)
	$(TM_SAFE_CC) src/gfx/xn_tm_game.c -fsanitize=address,undefined -fno-sanitize-recover=all $(RA_LIB) -lpthread -o $@
tm_safe: $(BUILD)/test_tm_safe
	$(BUILD)/test_tm_safe
# What xn_tm_game.c gives to the [TM_LEVELS] counts.
$(BUILD)/test_tm_levels: tests/unit/test_tm_levels.c $(TM_SAFE_IN) src/gfx/xn_tm_game.c src/gfx/xn_tm_game.h $(RA_LIB) | $(BUILD)
	$(subst tests/unit/test_tm_safe.c,tests/unit/test_tm_levels.c,$(TM_SAFE_CC)) -Itests/unit -Wno-unused-function -Wno-format src/gfx/xn_tm_game.c -fsanitize=address,undefined -fno-sanitize-recover=all $(RA_LIB) -lpthread -o $@
# Descriptors whose words do not fit (MEM-26).
TM_WORDS_CC := $(subst tests/unit/test_tm_safe.c,tests/unit/test_tm_words.c,$(TM_SAFE_CC)) -Itests/unit -Wno-unused-function
$(BUILD)/test_tm_words: tests/unit/test_tm_words.c $(TM_SAFE_IN) src/gfx/xn_tm_game.c src/gfx/xn_tm_game.h src/gfx/xn_tm_free.h $(RA_LIB) | $(BUILD)
	$(TM_WORDS_CC) src/gfx/xn_tm_game.c -fsanitize=address,undefined -fno-sanitize-recover=all $(RA_LIB) -lpthread -o $@
.PHONY: tm_words tm_words_neg
tm_words: $(BUILD)/test_tm_words
	$(BUILD)/test_tm_words
tm_words_neg: $(BUILD)/test_tm_words
	python3 tests/unit/tm_words_mutants.py $(BUILD)/tm_words_mutants '$(TM_WORDS_CC) {src} $(RA_LIB) -lpthread -o {out}'
# Shader stores behind a conversion that nobody reported (MEM-20, src/gfx/xn_tm_late.c).
TM_LATE_CC := $(subst src/gfx/xn_tm_late.c,,$(subst tests/unit/test_tm_safe.c,tests/unit/test_tm_late.c,$(TM_SAFE_CC))) -Itests/unit -Wno-unused-function src/gfx/xn_tm_game.c
$(BUILD)/test_tm_late: tests/unit/test_tm_late.c $(TM_SAFE_IN) src/gfx/xn_tm_late.h src/gfx/xn_tm_game.c src/gfx/xn_tm_game.h $(RA_LIB) | $(BUILD)
	$(TM_LATE_CC) src/gfx/xn_tm_late.c -fsanitize=address,undefined -fno-sanitize-recover=all $(RA_LIB) -lpthread -o $@
	$(TM_LATE_CC) src/gfx/xn_tm_late.c -fsanitize=thread $(RA_LIB) -lpthread -o $@_tsan
	$(TM_LATE_CC) src/gfx/xn_tm_late.c -O2 $(RA_LIB) -lpthread -o $@_fast
.PHONY: tm_late tm_late_neg
tm_late: $(BUILD)/test_tm_late
	$(BUILD)/test_tm_late
	$(BUILD)/test_tm_late_tsan
	$(BUILD)/test_tm_late_fast cost
tm_late_neg: $(BUILD)/test_tm_late
	python3 tests/unit/tm_late_mutants.py $(BUILD)/tm_late_mutants '$(TM_LATE_CC) {src} $(RA_LIB) -lpthread -o {out}'
tm_safe_neg: $(BUILD)/test_tm_safe
	python3 tests/unit/tm_safe_mutants.py $(BUILD)/tm_safe_mutants '$(TM_SAFE_CC) -Wno-unused-function {src} $(RA_LIB) -lpthread -o {out}'
# Every wait for a surface's bytes in xn_tm_game.c, on the real executor and the real old engine (CPU, mock device; ends by itself).
TM_HOME_IN := tests/unit/test_tm_home.c $(MAP_DEADLOCK_SRCS) src/gfx/xn_tm_game.c src/gfx/xn_tm_again.c src/gfx/xn_tm_late.c src/exec/xn_tm_cost.c src/tex/xn_tm_tex.c src/exec/xn_bc.c
TM_HOME_CC := $(TM_FREE_CC) -Wno-unused-function -Isrc/exec -Isrc/tex -Isrc/mem -Itests/unit
$(BUILD)/test_exec_map_run: tests/unit/test_exec_map_run.c $(MAP_DEADLOCK_SRCS) tests/unit/test_map_busy_deadlock.c src/exec/exec_dev.h include/exec.h include/tex.h include/xn_tm.h $(RA_LIB) | $(BUILD)
	$(TM_HOME_CC) tests/unit/test_exec_map_run.c $(MAP_DEADLOCK_SRCS) -fsanitize=address,undefined -fno-sanitize-recover=undefined $(RA_LIB) -lpthread -o $@
$(BUILD)/test_tm_home: $(TM_HOME_IN) tests/unit/test_map_busy_deadlock.c src/gfx/xn_tm_game.h src/exec/exec_dev.h include/exec.h include/tex.h include/mem.h $(RA_LIB) | $(BUILD)
	$(TM_HOME_CC) $(TM_HOME_IN) -fsanitize=address,undefined -fno-sanitize-recover=undefined $(RA_LIB) -lpthread -o $@
$(BUILD)/test_tm_home_neg: $(BUILD)/test_tm_home
	sed 's/else if (i->ahead) {/else if (0 \&\& i->ahead) {/' src/exec/exec.c >$(BUILD)/exec_tm_home_neg.c
	! cmp -s src/exec/exec.c $(BUILD)/exec_tm_home_neg.c
	$(TM_HOME_CC) $(filter-out src/exec/exec.c,$(TM_HOME_IN)) $(BUILD)/exec_tm_home_neg.c $(RA_LIB) -lpthread -o $@
$(BUILD)/test_tm_older: tests/unit/test_tm_older.c $(TM_HOME_IN) tests/unit/test_map_busy_deadlock.c src/gfx/xn_tm_behind.h src/gfx/xn_tm_game.h src/exec/exec_dev.h include/exec.h include/tex.h include/mem.h $(RA_LIB) | $(BUILD)
	$(TM_HOME_CC) tests/unit/test_tm_older.c $(filter-out tests/unit/test_tm_home.c,$(TM_HOME_IN)) -fsanitize=address,undefined -fno-sanitize-recover=undefined $(RA_LIB) -lpthread -o $@
tm_older: $(BUILD)/test_tm_older
	$(BUILD)/test_tm_older
.PHONY: tm_older
$(BUILD)/test_tm_released: tests/unit/test_tm_released.c $(TM_HOME_IN) tests/unit/test_map_busy_deadlock.c src/gfx/xn_tm_game.h src/exec/exec_dev.h include/exec.h include/tex.h include/mem.h $(RA_LIB) | $(BUILD)
	$(TM_HOME_CC) tests/unit/test_tm_released.c $(filter-out tests/unit/test_tm_home.c,$(TM_HOME_IN)) -fsanitize=address,undefined -fno-sanitize-recover=undefined $(RA_LIB) -lpthread -o $@
tm_released: $(BUILD)/test_tm_released
	$(BUILD)/test_tm_released
tm_released_neg: tests/unit/test_tm_released.c $(TM_HOME_IN) $(RA_LIB) | $(BUILD)
	sed 's/if (atomic_load_explicit(&g->readers, memory_order_seq_cst)) {/if (0) {/' src/gfx/xn_tm_game.c >$(BUILD)/xn_tm_game_released_neg.c
	! cmp -s src/gfx/xn_tm_game.c $(BUILD)/xn_tm_game_released_neg.c
	$(TM_HOME_CC) -Isrc/gfx tests/unit/test_tm_released.c $(filter-out tests/unit/test_tm_home.c src/gfx/xn_tm_game.c,$(TM_HOME_IN)) $(BUILD)/xn_tm_game_released_neg.c -fsanitize=address,undefined -fno-sanitize-recover=undefined $(RA_LIB) -lpthread -o $(BUILD)/test_tm_released_neg
	! $(BUILD)/test_tm_released_neg 2>$(BUILD)/test_tm_released_neg.log
	grep -q 'heap-use-after-free' $(BUILD)/test_tm_released_neg.log && grep -q ' in home ' $(BUILD)/test_tm_released_neg.log
.PHONY: tm_released tm_released_neg
tm_home: $(BUILD)/test_tm_home $(BUILD)/test_tm_home_neg
	$(BUILD)/test_tm_home
	$(BUILD)/test_tm_home_neg --neg
tm_cut_neg: $(BUILD)/test_gfx_console
	python3 tests/unit/tm_cut_mutants.py $(BUILD)/tm_cut_mutants '$(CC) $(CFLAGS) -Werror -Isrc/gfx -Isrc/exec -I$(BUILD)' '$(CC) $(CFLAGS) -Itests/unit -Isrc/gfx tests/unit/test_gfx_console.c tests/unit/gfx_mock_backend.c {obj} $(GFX_LIB) $(RA_LIB) $(foreach o,xn_prof xn_audit xn_h xn_mc2rec xn_rawpages gpuc_metal gpuc_decode gpuc_open gpuc_inputs,$(OBJ)/$(o).o) -lz -lpthread -o {out}'
# Random orders of copies, draws, CPU writes, page edits and fences, with a version in every four bytes of game memory: no write-back
# puts older bytes over newer ones (research/writes_to_game_memory.md). The same sources as test_tm_home.
TM_WRITES_IN := tests/unit/test_tm_writes.c $(filter-out tests/unit/test_tm_home.c,$(TM_HOME_IN))
$(BUILD)/test_tm_writes: $(TM_WRITES_IN) tests/unit/test_map_busy_deadlock.c src/gfx/xn_tm_game.h src/exec/exec_dev.h include/exec.h include/tex.h include/mem.h $(RA_LIB) | $(BUILD)
	$(TM_HOME_CC) -include tests/unit/tm_halfway.h '-DXN_TM_HALFWAY=xn_tm_halfway' $(TM_WRITES_IN) -fsanitize=address,undefined -fno-sanitize-recover=undefined $(RA_LIB) -lpthread -o $@
tm_writes: $(BUILD)/test_tm_writes
	$(BUILD)/test_tm_writes 2>$(BUILD)/test_tm_writes.log
# Plants faults in the rule for writes by address over a surface's bytes and looks whether test_tm_writes finds each.
tm_writes_neg: | $(BUILD)
	python3 tests/unit/tm_writes_mutants.py $(BUILD)/tm_writes_mutants
.PHONY: tm_safe tm_safe_neg tm_home tm_cut_neg tm_writes tm_writes_neg
STALL_IN := tests/unit/test_gpustall.c src/app/xnative_gpustall.c src/mem/xn_ledger.c
$(BUILD)/test_gpustall: $(STALL_IN) include/xnative_gpustall.h src/mem/xn_ledger.h | $(BUILD)
	$(TM_FREE_CC) -fsanitize=address,undefined -fno-sanitize-recover=all -Iinclude -Isrc/mem $(STALL_IN) -lpthread -o $@
	$(TM_FREE_CC) -fsanitize=thread -Iinclude -Isrc/mem $(STALL_IN) -lpthread -o $@_tsan
	$(TM_FREE_CC) -DGPUSTALL_COST -Iinclude -Isrc/mem $(STALL_IN) src/app/xnative_memguard.c -lpthread -o $@_cost
	for p in 1 2; do $(TM_FREE_CC) -DGPUSTALL_PLANT=$$p -Iinclude -Isrc/mem $(STALL_IN) -lpthread -o $@_plant$$p || exit 1; done
$(BUILD)/test_gpustat: tests/unit/test_gpustat.c src/app/xnative_gpustat.c include/xnative_gpustat.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror tests/unit/test_gpustat.c src/app/xnative_gpustat.c -framework IOKit -framework CoreFoundation -o $@
.PHONY: xn_tm_free xn_tm_again gpustall
gpustall: $(BUILD)/test_gpustall
	$(BUILD)/test_gpustall
	$(BUILD)/test_gpustall_tsan
	$(BUILD)/test_gpustall_cost
	@for p in 1 2; do if $(BUILD)/test_gpustall_plant$$p 2>/dev/null; then echo "NOT DETECTED: planted fault $$p"; exit 1; else echo "planted fault $$p detected"; fi; done
xn_tm_again: $(BUILD)/test_xn_tm_again
	$(BUILD)/test_xn_tm_again
xn_tm_free: $(BUILD)/test_xn_tm_free
	$(BUILD)/test_xn_tm_free
	$(BUILD)/test_xn_tm_free_tsan

# R86-63AB: exact dense linear binding core (src/mem/mem_linear.h, as mem.m uses it) + texLinearElig; CPU only.
$(BUILD)/test_linear_binding: tests/unit/test_linear_binding.c src/mem/mem_linear.h include/mem.h include/tex.h src/tex/tex_layout.c src/tex/tex_format.c src/tex/tex_internal.h src/tex/tex_equations.inc | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/mem -Isrc/tex tests/unit/test_linear_binding.c src/tex/tex_layout.c src/tex/tex_format.c -lm -o $@

test_linear_binding: $(BUILD)/test_linear_binding
	@$(BUILD)/test_linear_binding

# Wave W12-B: Decoupled 2-tier GPU slab pool + R1 reclamation + Mach VM alias migration + Rust RO demotion (CPU-only).
$(BUILD)/test_mem_decouple: tests/unit/test_mem_decouple.c $(OBJ)/mem.o $(OBJ)/xn_ledger.o $(OBJ)/xn_prof.o $(RA_LIB) include/mem.h include/xn_ra.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Iinclude tests/unit/test_mem_decouple.c $(OBJ)/mem.o $(OBJ)/xn_ledger.o $(OBJ)/xn_prof.o $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

# Copies without locks: results, order of bytes, and pages that close in the middle of a copy. CPU only.
$(BUILD)/test_direct_copy: tests/unit/test_direct_copy.c src/cpu/direct_copy.c include/xn_direct_copy.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -g -Wall -Wextra -Werror -Iinclude tests/unit/test_direct_copy.c src/cpu/direct_copy.c -lpthread -o $@
.PHONY: test_direct_copy
test_direct_copy: $(BUILD)/test_direct_copy
	@$(BUILD)/test_direct_copy

# The gate for short copies (tests/unit/mem_gate.sh): one program per planted fault, 0 is the real thing. CPU only.
$(BUILD)/test_mem_gate%: tests/unit/test_mem_gate.c src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c src/cpu/direct_copy.c include/xn_direct_copy.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O2 -g -Wall -Wextra -Werror -Iinclude -Isrc/mem -DXN_GATE_FAULT=$* -DXN_GATE_TEST -c src/mem/mem.m -o $(BUILD)/mem_gate$*.o
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O2 -g -Wall -Wextra -Werror -Iinclude -Isrc/mem tests/unit/test_mem_gate.c $(BUILD)/mem_gate$*.o src/mem/xn_ledger.c src/exec/xn_prof.c src/cpu/direct_copy.c $(FRAMEWORKS) -lpthread -o $@
.PHONY: test_mem_gate
test_mem_gate: $(foreach f,0 1 2 3 4 5 6 7 8 9,$(BUILD)/test_mem_gate$(f))
	@bash tests/unit/mem_gate.sh $(BUILD)

$(BUILD)/test_mem_decouple_san: tests/unit/test_mem_decouple.c src/mem/mem.m src/mem/xn_ledger.c src/exec/xn_prof.c $(RA_LIB) include/mem.h include/xn_ra.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -fno-objc-arc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/mem -c src/mem/mem.m -o $(OBJ)/mem_san.o
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/mem tests/unit/test_mem_decouple.c $(OBJ)/mem_san.o src/mem/xn_ledger.c src/exec/xn_prof.c $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@

test_mem_decouple: $(BUILD)/test_mem_decouple $(BUILD)/test_mem_decouple_san
	@$(BUILD)/test_mem_decouple
	@$(BUILD)/test_mem_decouple_san

$(BUILD)/test_stream_pace: tests/unit/test_stream_pace.c include/xn_stream_pace.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude tests/unit/test_stream_pace.c -o $@

test_stream_pace: $(BUILD)/test_stream_pace
	@$(BUILD)/test_stream_pace

$(BUILD)/test_stream_gov: tests/unit/test_stream_gov.c src/app/xn_stream_gov.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/app tests/unit/test_stream_gov.c -o $@

test_stream_gov: $(BUILD)/test_stream_gov
	@$(BUILD)/test_stream_gov

# Wave W10-2: generic RT/DS placement-heap aliasing core (src/exec/exec_rt_alias.h); CPU only.
$(BUILD)/test_rt_alias: tests/unit/test_rt_alias.c src/exec/exec_rt_alias.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_rt_alias.c -o $@

test_rt_alias: $(BUILD)/test_rt_alias
	@$(BUILD)/test_rt_alias

# The mock backends still use the real RDNA instruction decoder for cold-draw eligibility.
GFX_DECODE_SRCS := src/gpuc/decode.c src/gpuc/compile/open.c src/gpuc/compile/inputs.c
EXACT_SAMP_IN := tests/unit/test_exact_samp.c $(GFX_DECODE_SRCS) src/gfx/gfx_exact_samp.h src/exec/exec_sampler.h include/exec.h
EXACT_SAMP_CC := $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c2x -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Wno-format-nonliteral -Iinclude -Isrc/gfx -Isrc/exec -Isrc/gpuc -Isrc/gpuc/compile tests/unit/test_exact_samp.c $(GFX_DECODE_SRCS)
$(BUILD)/test_exact_samp: $(EXACT_SAMP_IN) | $(BUILD)
	$(EXACT_SAMP_CC) -lz -o $@
$(BUILD)/test_exact_samp_neg: $(EXACT_SAMP_IN) | $(BUILD)
	$(EXACT_SAMP_CC) -DEXACT_SAMP_PLANT -lz -o $@
.PHONY: exact_samp
exact_samp: $(BUILD)/test_exact_samp $(BUILD)/test_exact_samp_neg
	$(BUILD)/test_exact_samp
	! $(BUILD)/test_exact_samp_neg > $(BUILD)/test_exact_samp_neg.txt && grep '^FAIL' $(BUILD)/test_exact_samp_neg.txt
PSO_GATE_SRCS := $(GFX_DECODE_SRCS) $(GFX_SRCS:%=src/gfx/%.c) src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/gpuc/compile/metal.c

$(BUILD)/test_pso_gate: tests/unit/test_pso_gate.c $(PSO_GATE_SRCS) $(RA_LIB) $(BUILD)/gpuc_build_id.h src/gfx/gfx_internal.h src/gfx/xn_worklist.h src/exec/exec_dev.h include/exec.h include/gfx.h include/mem.h include/xn_rt_shaders.h | $(BUILD)
	$(CC) $(XN_TEST_TMP_FLAGS) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/gfx -Isrc/exec -Isrc/gpuc -Isrc/gpuc/compile -I$(BUILD) tests/unit/test_pso_gate.c $(PSO_GATE_SRCS) $(RA_LIB) -lz -lpthread -o $@

$(BUILD)/test_pso_gate_tsan: tests/unit/test_pso_gate.c $(PSO_GATE_SRCS) $(RA_LIB) $(BUILD)/gpuc_build_id.h src/gfx/gfx_internal.h src/gfx/xn_worklist.h src/exec/exec_dev.h include/exec.h include/gfx.h include/mem.h include/xn_rt_shaders.h | $(BUILD)
	$(CC) $(XN_TEST_TMP_FLAGS) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/gfx -Isrc/exec -Isrc/gpuc -Isrc/gpuc/compile -I$(BUILD) tests/unit/test_pso_gate.c $(PSO_GATE_SRCS) $(RA_LIB) -lz -lpthread -o $@

pso_gate: $(BUILD)/test_pso_gate $(BUILD)/test_pso_gate_tsan

test_pso_gate: $(BUILD)/test_pso_gate $(BUILD)/test_pso_gate_tsan
	@$(BUILD)/test_pso_gate
	@$(BUILD)/test_pso_gate --live-fallback
	@out=$$($(BUILD)/test_pso_gate --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED REAL BYPASSED-GATE/TIMEOUT VIOLATIONS (exec=1 order=1 timeout=1'
	@out=$$($(BUILD)/test_pso_gate --neg-r86-68b 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 4 R86-68B REGRESSIONS'
	@$(BUILD)/test_pso_gate_tsan
	@$(BUILD)/test_pso_gate_tsan --live-fallback
	@out=$$($(BUILD)/test_pso_gate_tsan --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED REAL BYPASSED-GATE/TIMEOUT VIOLATIONS (exec=1 order=1 timeout=1'
	@out=$$($(BUILD)/test_pso_gate_tsan --neg-r86-68b 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED ALL 4 R86-68B REGRESSIONS'

# test_title_patch.c: the title patch on the title's real bytes, stock against patched (CPU only, needs data/game).
# The file is in git. git gives files no order in time, so without the game (data/game) it is taken as it is.
src/app/xn_title_patch_code.inc: tools/title/patches.s tools/title/gen.py
	@if [ -f data/game/game_scarlett_master.exe ]; then python3 tools/title/gen.py; else touch $@; fi
$(OBJ)/app_xn_title_patch.o: src/app/xn_title_patch_code.inc
$(BUILD)/test_title_patch: tests/unit/test_title_patch.c src/app/xn_title_patch.c src/app/xn_title_patch_code.inc include/xn_title_patch.h $(CPU_LIB) | $(BUILD)
	$(CC) $(CFLAGS) $< src/app/xn_title_patch.c $(CPU_LIB) -lpthread -lm -o $@
test_title_patch: $(BUILD)/test_title_patch
	@$(BUILD)/test_title_patch
	@python3 tools/title/gen.py --check

$(BUILD)/xnative_run: src/app/xnative_waketrace.inc src/app/xnative_skip.inc src/app/xnative_pool.inc src/app/xnative_stay.inc src/app/xn_stay.h src/app/xn_pool.h include/xn_pool_view.h

# The record of a memory block when the block is given back (src/mem/mem_extent.h). CPU only.
$(BUILD)/test_mem_extent: tests/unit/test_mem_extent.c src/mem/mem_extent.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -Wall -Wextra -Werror -Isrc/mem tests/unit/test_mem_extent.c -o $@
.PHONY: test_mem_extent
test_mem_extent: $(BUILD)/test_mem_extent
	@$(BUILD)/test_mem_extent

# The game's page pool, listed as it is used (src/app/xn_pool.h, src/mem/mem_list.h). CPU only.
POOL_TEST_SRC := tests/unit/test_pool_on_demand.c src/mem/xn_ledger.c
POOL_TEST_CC  := $(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -g -Wall -Wextra -Werror -Iinclude -Isrc/mem -Isrc/app
$(BUILD)/test_pool_on_demand%: $(POOL_TEST_SRC) src/app/xn_pool.h src/mem/mem_list.h src/mem/xn_ledger.h | $(BUILD)
	$(POOL_TEST_CC) -O2 -DXN_POOL_PLANT=$* $(POOL_TEST_SRC) -lpthread -o $@
$(BUILD)/test_pool_on_demand_asan: $(POOL_TEST_SRC) src/app/xn_pool.h src/mem/mem_list.h src/mem/xn_ledger.h | $(BUILD)
	$(POOL_TEST_CC) -O1 -fsanitize=address,undefined $(POOL_TEST_SRC) -lpthread -o $@
$(BUILD)/test_pool_on_demand_tsan: $(POOL_TEST_SRC) src/app/xn_pool.h src/mem/mem_list.h src/mem/xn_ledger.h | $(BUILD)
	$(POOL_TEST_CC) -O1 -fsanitize=thread $(POOL_TEST_SRC) -lpthread -o $@
.PHONY: test_pool_on_demand
test_pool_on_demand: $(foreach f,0 1 2 3 4 5 6 _asan _tsan,$(BUILD)/test_pool_on_demand$(f))
	@bash tests/unit/pool_on_demand.sh $(BUILD)

# Pages of that pool keep their address (src/app/xn_stay.h). CPU only.
$(BUILD)/test_stay_put%: tests/unit/test_stay_put.c src/app/xn_stay.h | $(BUILD)
	$(POOL_TEST_CC) -O2 -DXN_STAY_PLANT=$* tests/unit/test_stay_put.c -o $@
$(BUILD)/test_stay_put_asan: tests/unit/test_stay_put.c src/app/xn_stay.h | $(BUILD)
	$(POOL_TEST_CC) -O1 -fsanitize=address,undefined tests/unit/test_stay_put.c -o $@
.PHONY: test_stay_put
test_stay_put: $(foreach f,0 1 2 3 4 5 6 7 8 _asan,$(BUILD)/test_stay_put$(f))
	@bash tests/unit/stay_put.sh $(BUILD)

# Who waits for a pending page edit (src/app/xn_edit_runs.h). CPU only.
$(BUILD)/xnative_run: src/app/xn_edit_runs.h
$(BUILD)/test_edit_runs: tests/unit/test_edit_runs.c src/app/xn_edit_runs.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/app $< -o $@
.PHONY: test_edit_runs
test_edit_runs: $(BUILD)/test_edit_runs
	@$<

# Leaving GPU work out on purpose (include/xn_skip.h). CPU only.
$(OBJ)/exec_metal.o $(BUILD)/xnative_run: include/xn_skip.h
$(BUILD)/test_xn_skip: tests/unit/test_xn_skip.c include/xn_skip.h include/xn_control.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_skip
test_xn_skip: $(BUILD)/test_xn_skip
	@$< tools/trace/no_gpu.txt

# XNATIVE_FASTER_LOOKS (include/xn_looks.h): the flag gives each look switch a start value, its own variable wins. CPU only.
$(OBJ)/exec_metal.o $(BUILD)/xnative_run: include/xn_looks.h include/xn_look_marks.h
$(BUILD)/xnative_run: src/app/xnative_looks.inc
# GetResourceAllocationInfo answers for all descriptions; _1 is the old cut at 16, which must fail.
$(BUILD)/test_xn_alloc_info_%: tests/unit/test_xn_alloc_info.c include/xn_alloc_info.h | $(BUILD)
	$(CC) -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -DPLANT=$* -Iinclude tests/unit/test_xn_alloc_info.c -o $@
.PHONY: test_xn_alloc_info
test_xn_alloc_info: $(BUILD)/test_xn_alloc_info_0 $(BUILD)/test_xn_alloc_info_1
	$(BUILD)/test_xn_alloc_info_0
	@if $(BUILD)/test_xn_alloc_info_1 > /dev/null 2>&1; then echo "the old cut was not found"; exit 1; fi; echo "the old cut: found"

$(BUILD)/test_xn_boom_twin: tests/unit/test_xn_boom_twin.c src/exec/xn_boom_twin.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<
.PHONY: test_xn_boom_twin
test_xn_boom_twin: $(BUILD)/test_xn_boom_twin
	$(BUILD)/test_xn_boom_twin

	@$<
$(BUILD)/test_xn_load_looks%: tests/unit/test_xn_load_looks.c include/xn_load_looks.h | $(BUILD)
	$(CC) -std=c11 -O1 -fsanitize=address,undefined -Wall -Wextra -Werror -DXN_LOAD_LOOKS_PLANT=$* -Iinclude tests/unit/test_xn_load_looks.c -o $@
# Several such steps in order (include/xn_load_steps.h). CPU only.
$(BUILD)/test_xn_load_steps: tests/unit/test_xn_load_steps.c include/xn_load_steps.h include/xn_load_looks.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_load_steps
test_xn_load_steps: $(BUILD)/test_xn_load_steps
	@$<
# The rule of "Automatic: 30 FPS" (include/xn_load_30.h), once more per planted fault. CPU only.
$(BUILD)/test_xn_load_30_%: tests/unit/test_xn_load_30.c include/xn_load_30.h | $(BUILD)
	$(CC) -std=c11 -O1 -fsanitize=address,undefined -Wall -Wextra -Werror -DXN_LOAD_30_PLANT=$* -Iinclude tests/unit/test_xn_load_30.c -o $@
.PHONY: test_xn_load_30
test_xn_load_30: $(foreach f,0 1 2 3 4 5 6 7,$(BUILD)/test_xn_load_30_$(f))
	$(BUILD)/test_xn_load_30_0
	@for f in 1 2 3 4 5 6 7; do if $(BUILD)/test_xn_load_30_$$f > /dev/null 2>&1; then echo "planted fault $$f was not found"; exit 1; fi; done; echo "planted faults: all 7 found"

.PHONY: test_xn_load_looks
test_xn_load_looks: $(foreach f,0 1 2 3 4 5 6 7,$(BUILD)/test_xn_load_looks$(f))
	$(BUILD)/test_xn_load_looks0
	@for f in 1 2 3 4 5 6 7; do if $(BUILD)/test_xn_load_looks$$f > /dev/null 2>&1; then echo "planted fault $$f was not found"; exit 1; fi; done; echo "planted faults: all 7 found"
$(BUILD)/test_xn_looks: tests/unit/test_xn_looks.c include/xn_looks.h include/xn_look_marks.h include/xn_match.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_looks
test_xn_looks: $(BUILD)/test_xn_looks
	@$<
# The in-game graphics menu (include/xn_gfx_menu.h): its list, profiles, file and pad rules. CPU only.
$(BUILD)/xnative_run: src/app/xnative_gfxmenu.inc include/xn_load_looks.h include/xn_load_steps.h include/xn_load_30.h
$(OBJ)/app_xnative_window.o $(BUILD)/test_window_fg: include/xn_gfx_menu.h include/xn_hud.h src/app/xn_hud_look.inc
# Frame generation and the upscaler while the game runs.
$(BUILD)/xnative_run $(OBJ)/app_xnative_window.o $(OBJ)/exec_metal.o $(BUILD)/test_window_fg: include/xn_picture.h src/gfx/gfx_show_even.h
$(BUILD)/xnative_run $(OBJ)/app_xnative_window.o: src/app/xn_fg_pace.h
# The stall dump's walk over the stack of a running thread (src/app/xn_host_walk.h). CPU only.
$(BUILD)/xnative_run: src/app/xn_host_walk.h
$(BUILD)/test_host_walk: tests/unit/test_host_walk.c src/app/xn_host_walk.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/app $< -o $@
.PHONY: test_host_walk
test_host_walk: $(BUILD)/test_host_walk
	@$<
# When the controller is sampled (src/app/xn_input_fresh.h). CPU only.
$(BUILD)/xnative_run: src/app/xn_input_fresh.h
$(BUILD)/xnative_run $(OBJ)/app_gameinput_macos.o $(OBJ)/app_gameinput_hid_macos.o $(OBJ)/app_xnative_window.o $(BUILD)/test_window_fg: include/xn_input_tap.h
$(BUILD)/test_input_fresh: tests/unit/test_input_fresh.c src/app/xn_input_fresh.h include/xn_input_tap.h include/xn_gfx_menu.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/app $< -lpthread -o $@
.PHONY: test_input_fresh
test_input_fresh: $(BUILD)/test_input_fresh
	@$<
# The wait before the controller is read (src/gfx/gfx_read_hold.h). CPU only; each planted fault must be found.
$(BUILD)/xnative_run $(OBJ)/gfx_queue.o $(OBJ)/exec_metal.o: src/gfx/gfx_read_hold.h
$(BUILD)/test_read_hold: tests/unit/test_read_hold.c src/gfx/gfx_read_hold.h | $(BUILD)
	$(CC) -arch arm64 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Isrc/gfx $< -o $@
.PHONY: test_read_hold
test_read_hold: tests/unit/test_read_hold.c src/gfx/gfx_read_hold.h $(BUILD)/test_read_hold | $(BUILD)
	@for p in 1 2 3 4; do $(CC) -arch arm64 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -DGFX_RH_PLANT=$$p -Isrc/gfx $< -o $(BUILD)/test_read_hold$$p || exit 1; done
	@$(BUILD)/test_read_hold
	@for p in 1 2 3 4; do if $(BUILD)/test_read_hold$$p >/dev/null 2>&1; then echo "planted fault $$p was not found"; exit 1; fi; done; echo "planted faults: all 4 found"
# The FPS overlay: sums, lines and report (include/xn_hud.h). CPU only.
$(BUILD)/xnative_run: src/app/xnative_hud.inc include/xn_hud.h
$(BUILD)/test_xn_hud: tests/unit/test_xn_hud.c include/xn_hud.h include/xn_gfx_menu.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_hud
test_xn_hud: $(BUILD)/test_xn_hud
	@$<
# The menu's work with every picture (src/app/xnative_gfxmenu.inc) with the game stood in for. CPU only.
$(BUILD)/test_gfx_menu_tick: tests/unit/test_gfx_menu_tick.m src/app/xnative_gfxmenu.inc include/xn_gfx_menu.h include/xn_load_looks.h include/xn_load_steps.h include/xn_load_30.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Wno-unused-function -Isrc/gfx $< -framework Foundation -o $@
.PHONY: test_gfx_menu_tick
test_gfx_menu_tick: $(BUILD)/test_gfx_menu_tick
	@$<
$(BUILD)/test_xn_look_detail: tests/unit/test_xn_look_detail.c include/xn_look_detail.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_look_detail
test_xn_look_detail: $(BUILD)/test_xn_look_detail
	@$<
$(BUILD)/test_xn_gfx_menu: tests/unit/test_xn_gfx_menu.c include/xn_gfx_menu.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
$(BUILD)/test_xn_gfx_menu_f%: tests/unit/test_xn_gfx_menu.c include/xn_gfx_menu.h | $(BUILD)
	$(CC) $(CFLAGS) -DXN_GM_PLANT=$* $< -o $@
.PHONY: test_xn_gfx_menu
test_xn_gfx_menu: $(BUILD)/test_xn_gfx_menu $(foreach f,1 2 3 4 5 6,$(BUILD)/test_xn_gfx_menu_f$(f))
	@$<
	@for f in 1 2 3 4 5 6; do if $(BUILD)/test_xn_gfx_menu_f$$f > /dev/null 2>&1; then echo "planted fault $$f was not found"; exit 1; fi; done; echo "planted faults: all 6 found"
# LAMP_TURNS (include/xn_lamp_turns.h): which lamp shadow maps are left out; no map may end up with doubled or missing shadows. CPU only.
$(OBJ)/exec_metal.o: include/xn_lamp_turns.h
$(BUILD)/test_xn_lamp_turns: tests/unit/test_xn_lamp_turns.c include/xn_lamp_turns.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_lamp_turns
test_xn_lamp_turns: $(BUILD)/test_xn_lamp_turns
	@$<
# LOOK_NO_MARKS (include/xn_look_marks.h): which passes and draws the switch leaves out, its list and its lines for the log. CPU only.
$(BUILD)/test_xn_look_marks: tests/unit/test_xn_look_marks.c include/xn_look_marks.h include/xn_looks.h include/exec.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_look_marks
test_xn_look_marks: $(BUILD)/test_xn_look_marks
	@$<
# XNATIVE_LOOK_S_GRAPHICS (include/xn_look_xbs.h): the table of the places that ask "is this a Series S", the built-in list (one place) and its rewriting.
# CPU only.
$(BUILD)/xnative_run: include/xn_look_xbs.h include/xn_look_xbs_sites.inc include/xn_look_s_graphics.inc
$(BUILD)/test_xn_look_xbs: tests/unit/test_xn_look_xbs.c include/xn_look_xbs.h include/xn_look_xbs_sites.inc include/xn_look_s_graphics.inc | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_look_xbs
test_xn_look_xbs: $(BUILD)/test_xn_look_xbs
	@$<
# The pieces of the game's code around its graphics preset load (include/xn_look_preset.h), where the in-game menu's thunk stands. CPU only.
$(BUILD)/xnative_run: include/xn_look_preset.h
$(BUILD)/test_xn_look_preset: tests/unit/test_xn_look_preset.c include/xn_look_preset.h include/xn_look_xbs.h include/xn_look_xbs_sites.inc include/xn_look_s_graphics.inc | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@
.PHONY: test_xn_look_preset
test_xn_look_preset: $(BUILD)/test_xn_look_preset
	@$<

# Wake trace (include/xn_waketrace.h): the recorder on the real lock and event code, and the walk back. CPU only.
$(OBJ)/exec_metal.o: src/gfx/form_facts.tsv src/exec/exec_form_facts.h src/exec/exec_form_facts.inc   # compiled in
$(OBJ)/exec_native_bind.o: src/gfx/text_facts.tsv   # compiled in
# Every line of the list is a comment or a shader's facts; anything else stops the build. The reader itself skips such a line without a word.
$(OBJ)/slot_facts.ok: src/gfx/slot_facts.tsv | $(OBJ)
	@awk -F'\t' '!/^#/ && !/^$$/ && !(/^0\t[0-9a-f][0-9a-f]*\t[0-9]/ && NF >= 29) { print FILENAME ":" NR ": not a line of facts: " substr($$0, 1, 60); bad = 1 } END { exit bad }' $< && touch $@
$(OBJ)/gfx_pso.o: $(OBJ)/slot_facts.ok
$(OBJ)/gfx_pso.o: include/xn_heavy.h include/xn_one_lane.h src/gfx/gfx_class_facts.h src/gfx/gfx_spare_pairs.h src/gfx/slot_facts.tsv src/gfx/gfx_pso_live.inc src/gfx/gfx_exact_samp.h src/gfx/xn_worklist.h   # compiled in
# A pipeline list whose last write was cut short (src/gfx/xn_worklist.h). CPU only.
$(BUILD)/test_worklist: tests/unit/test_worklist.c src/gfx/xn_worklist.h | $(BUILD)
	$(CC) $(XN_TEST_TMP_FLAGS) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/gfx tests/unit/test_worklist.c -o $@
.PHONY: test_worklist
test_worklist: $(BUILD)/test_worklist
	@$(BUILD)/test_worklist

# The lock counters and the short try before sleeping (LOCK_METER, LOCK_SPIN), and that three planted faults are seen.
$(BUILD)/test_lockmeter: tests/unit/test_lockmeter.c include/xn_lockmeter.h | $(BUILD)
	clang -arch arm64 -mmacosx-version-min=26.4 -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-format -Iinclude $< -lpthread -o $@
.PHONY: test_lockmeter
test_lockmeter: $(BUILD)/test_lockmeter
	./$<
	python3 tests/unit/lockmeter_mutants.py $(BUILD)/lockmeter_mutants
$(OBJ)/mem.o $(OBJ)/tex_store.o $(CPU_OBJ) $(OBJ)/app_xn_waketrace.o $(OBJ)/exec.o $(OBJ)/exec_metal.o $(OBJ)/gfx_queue.o $(OBJ)/gfx_fence.o $(OBJ)/gfx_pso.o $(HOST_OBJ) $(OS_OBJ) $(BUILD)/xnative_run: include/xn_waketrace.h
$(BUILD)/test_waketrace: tests/unit/test_waketrace.c src/app/xn_waketrace.c include/xn_waketrace.h $(HOST_LIB) $(OS_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o | $(BUILD)
	$(CC) $(CFLAGS) -Isrc/host -Isrc/os $< src/app/xn_waketrace.c $(HOST_LIB) $(OS_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o $(FRAMEWORKS) -lz -lpthread -o $@
.PHONY: test_waketrace
WAKE_OURS := src/app/xn_waketrace.c src/mem/xn_ledger.c src/tex/tex_format.c src/tex/tex_layout.c src/exec/xn_prof.c src/exec/xn_audit.c src/exec/xn_mc2rec.c
$(BUILD)/test_wake_ours: tests/unit/test_wake_ours.m tests/unit/test_wake_tex.c src/mem/mem.m src/tex/tex_store.c $(WAKE_OURS) include/xn_waketrace.h $(CPU_LIB) $(RA_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Wno-unused-function -Isrc/tex -Isrc/mem -c tests/unit/test_wake_tex.c -o $(OBJ)/test_wake_tex.o
	$(CC) $(filter-out -MMD -MP,$(OBJC_NOARC)) -Wno-unused-function -Isrc/mem -Isrc/tex tests/unit/test_wake_ours.m $(OBJ)/test_wake_tex.o $(WAKE_OURS) $(CPU_LIB) $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
$(BUILD)/test_wake_scene: tests/unit/test_wake_scene.c src/app/xn_waketrace.c src/app/xnative_waketrace.inc include/xn_waketrace.h include/xn_control.h | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -Wno-unused-function $< src/app/xn_waketrace.c -lpthread -o $@
$(BUILD)/test_wake_poll: tests/unit/test_wake_poll.c src/app/xn_waketrace.c include/xn_waketrace.h $(HOST_LIB) $(OS_LIB) $(CPU_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(CFLAGS)) -Isrc/host -Isrc/os $< src/app/xn_waketrace.c $(HOST_LIB) $(OS_LIB) $(CPU_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o $(FRAMEWORKS) -lz -lpthread -o $@
$(BUILD)/test_wake_peek: tests/unit/test_wake_peek.m src/app/xnative_waketrace.inc src/mem/mem.m src/tex/tex_store.c $(WAKE_OURS) include/xn_waketrace.h $(RA_LIB) | $(BUILD)
	$(CC) $(filter-out -MMD -MP,$(OBJC_NOARC)) -O1 -g -Wno-unused-function -Isrc/mem -Isrc/tex $< src/tex/tex_store.c $(WAKE_OURS) $(RA_LIB) $(FRAMEWORKS) -lpthread -o $@
test_waketrace: $(BUILD)/test_waketrace $(BUILD)/test_wake_ours $(BUILD)/test_wake_scene $(BUILD)/test_wake_poll $(BUILD)/test_wake_peek
	@$(BUILD)/test_wake_peek
	@python3 -B tools/trace/test_wake_report.py

# test_cpu_hot_opt.c: bit-exactness tests + microbenchmarks for the CPU AOT hot paths (CPU only, no Metal).
$(BUILD)/test_cpu_hot_opt: tests/unit/test_cpu_hot_opt.c $(CPU_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -ffp-contract=off -fwrapv $< $(CPU_LIB) -lpthread -lm -o $@

cpu_hot_opt: $(BUILD)/test_cpu_hot_opt

# test_cpu_repair.c: loads and stores that cross a 16-byte line, moved out of line (aot_fault.c, repairs): values, order between threads,
# nothing half done, page edges, LOCK operations.
$(BUILD)/test_cpu_repair: tests/unit/test_cpu_repair.c $(CPU_LIB) include/cpu_aot.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror -ffp-contract=off -fwrapv $< $(CPU_LIB) -lpthread -lm -o $@

cpu_repair: $(BUILD)/test_cpu_repair

$(BUILD)/test_cpu_entry: tests/unit/test_cpu_entry.c $(CPU_LIB) include/cpu_aot.h | $(BUILD)
	$(CC) $(CFLAGS) -Werror $< $(CPU_LIB) -lpthread -lm -o $@

cpu_entry: $(BUILD)/test_cpu_entry
	@$(BUILD)/test_cpu_entry

# test_fast_thunks.c: R86-73A direct ARM64 fast math/mem thunks + m30_glue fast dispatch (CPU only, no Metal).
$(BUILD)/test_fast_thunks: tests/unit/test_fast_thunks.c $(CPU_LIB) $(HOST_LIB) $(OS_LIB) $(APP_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o | $(BUILD)
	$(CC) $(CFLAGS) -Werror -ffp-contract=off -fwrapv $< $(CPU_LIB) $(HOST_LIB) $(OS_LIB) $(APP_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o -framework Foundation -framework Metal -framework MetalFX -framework QuartzCore -framework GameController -framework IOKit -lz -lpthread -lm -o $@

$(BUILD)/test_fast_thunks_san: tests/unit/test_fast_thunks.c $(CPU_LIB) $(HOST_LIB) $(OS_LIB) $(APP_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -ffp-contract=off -fwrapv -Iinclude $< $(CPU_LIB) $(HOST_LIB) $(OS_LIB) $(APP_LIB) $(OBJ)/tex_format.o $(OBJ)/tex_layout.o -framework Foundation -framework Metal -framework MetalFX -framework QuartzCore -framework GameController -framework IOKit -lz -lpthread -lm -o $@

fast_thunks: $(BUILD)/test_fast_thunks $(BUILD)/test_fast_thunks_san

# tests/rt: BVH reference tests (CPU, ASan/UBSan) and the Metal bench (GPU tier). Built through tests/rt/Makefile.
RT_OUT := $(CURDIR)/$(BUILD)/rt
RT_SRCS := $(wildcard tests/rt/*.c tests/rt/*.h tests/rt/*.m tests/rt/*.metal)

$(BUILD)/rt/bvh_test: $(RT_SRCS) tests/rt/Makefile | $(BUILD)
	$(MAKE) -C tests/rt OUT=$(RT_OUT) $(RT_OUT)/bvh_test

$(BUILD)/rt/bvh_bench: $(RT_SRCS) tests/rt/Makefile | $(BUILD)
	$(MAKE) -C tests/rt OUT=$(RT_OUT) $(RT_OUT)/bvh_bench

$(BUILD)/rt/bvh.metallib: $(RT_SRCS) tests/rt/Makefile | $(BUILD)
	$(MAKE) -C tests/rt OUT=$(RT_OUT) $(RT_OUT)/bvh.metallib

rt_bvh_ref: $(BUILD)/rt/bvh_test

rt_bench: $(BUILD)/rt/bvh_bench $(BUILD)/rt/bvh.metallib

# Stage-1 capture fixtures (package C, task C-1): format library, CPU test, standalone replay.
$(OBJ)/xcap.o: src/replay/xcap.c src/replay/xcap.h include/exec.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -c $< -o $@

$(OBJ)/xcap_extract.o: src/replay/xcap_extract.c src/replay/xcap_extract.h src/replay/xcap.h include/exec.h include/mem.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -c $< -o $@

$(BUILD)/test_xcap: tests/unit/test_xcap.c src/replay/xcap.c src/replay/xcap.h include/exec.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude tests/unit/test_xcap.c src/replay/xcap.c -o $@

$(BUILD)/test_xcap_extract: tests/unit/test_xcap_extract.c src/replay/xcap_extract.c src/replay/xcap_extract.h src/replay/xcap.c src/replay/xcap.h src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec_dev.h src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h include/xn_observer.h include/exec.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/replay tests/unit/test_xcap_extract.c src/replay/xcap_extract.c src/replay/xcap.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c -lpthread -o $@

$(BUILD)/xcap_replay: src/replay/xcap_replay.m $(OBJ)/xcap.o $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/replay $< $(OBJ)/xcap.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -lz -lpthread -o $@

xcap_replay: $(BUILD)/xcap_replay

test_xcap: $(BUILD)/test_xcap $(BUILD)/test_xcap_extract
	@$(BUILD)/test_xcap
	@out=$$($(BUILD)/test_xcap --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "XCAP_E_BLOB_MISSING"
	@$(BUILD)/test_xcap_extract
	@out=$$($(BUILD)/test_xcap_extract --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "XCAP_E_BLOB_MISSING"

# Versioned fcap v2 capture format & fail-closed comparator (T3-1, F9/F10).
$(OBJ)/fcap.o: src/replay/fcap.c src/replay/fcap.h include/exec.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -Isrc/replay -c $< -o $@

$(OBJ)/fcap_cmp.o: src/replay/fcap_cmp.c src/replay/fcap_cmp.h src/replay/fcap.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -Isrc/replay -c $< -o $@

$(BUILD)/test_fcap: tools/replay/test_fcap.c src/replay/fcap.c src/replay/fcap.h src/replay/fcap_cmp.c src/replay/fcap_cmp.h include/exec.h include/gpu_abi.h include/mem.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/replay tools/replay/test_fcap.c src/replay/fcap.c src/replay/fcap_cmp.c -o $@

fcap: $(OBJ)/fcap.o $(OBJ)/fcap_cmp.o $(BUILD)/test_fcap

test_fcap: $(BUILD)/test_fcap
	@$(BUILD)/test_fcap
	@$(BUILD)/test_fcap --neg --synthetic

# Versioned v2 live frame capture driver & fail-closed Metal 4 replay runner (T3-2/T3-3, F9/F10).
$(OBJ)/capture.o: src/exec/capture.c src/exec/capture.h src/tex/tex_twins.h src/replay/fcap.h src/exec/exec_dev.h include/exec.h include/mem.h include/gpu_abi.h | $(OBJ)
	$(CC) $(CFLAGS) -Werror -Isrc/exec -Isrc/replay -c $< -o $@

$(BUILD)/test_capture: tools/replay/test_capture.c src/exec/capture.c src/exec/capture.h src/tex/tex_twins.h src/replay/fcap.c src/replay/fcap.h src/replay/fcap_cmp.c src/replay/fcap_cmp.h src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec_dev.h src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h include/xn_observer.h include/exec.h include/mem.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/replay tools/replay/test_capture.c src/exec/capture.c src/replay/fcap.c src/replay/fcap_cmp.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c -lpthread -o $@

$(BUILD)/test_capture_tsan: tools/replay/test_capture.c src/exec/capture.c src/exec/capture.h src/tex/tex_twins.h src/replay/fcap.c src/replay/fcap.h src/replay/fcap_cmp.c src/replay/fcap_cmp.h src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/exec/exec_dev.h src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h include/xn_observer.h include/exec.h include/mem.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/replay tools/replay/test_capture.c src/exec/capture.c src/replay/fcap.c src/replay/fcap_cmp.c src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c -lpthread -o $@

$(BUILD)/xn_replay: tools/replay/replay.m $(OBJ)/capture.o $(OBJ)/fcap.o $(OBJ)/fcap_cmp.o $(BUILD)/libxnative_core.a $(RA_LIB) | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec -Isrc/replay tools/replay/replay.m $(OBJ)/capture.o $(OBJ)/fcap.o $(OBJ)/fcap_cmp.o $(BUILD)/libxnative_core.a $(RA_LIB) $(FRAMEWORKS) -framework ImageIO -framework CoreGraphics -lz -lpthread -o $@

replay: $(OBJ)/capture.o $(BUILD)/xn_replay $(BUILD)/test_capture

test_capture: $(BUILD)/test_capture $(BUILD)/test_capture_tsan
	@$(BUILD)/test_capture
	@sh -c 'out=$$($(BUILD)/test_capture --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "TEST_CAPTURE_NEG_CAUGHT"'
	@$(BUILD)/test_capture_tsan
	@sh -c 'out=$$($(BUILD)/test_capture_tsan --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "TEST_CAPTURE_NEG_CAUGHT"'

# CPU-only RDNA2 image-descriptor dword 4-7 static scanner (T4-4).
$(BUILD)/scan_descwords: tests/shaders/scan_descwords.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc -Isrc/gpuc/isa tests/shaders/scan_descwords.c $(SHADER_LIB) -lz -o $@

scan_descwords: $(BUILD)/scan_descwords

# Frame-generation filters require a GPU lease. The presentation mock is CPU-only.
$(BUILD)/test_frame_gen: tests/shaders/test_frame_gen.m src/exec/exec_fg.inc src/exec/exec_fg_guard_core.h src/exec/exec_p2_fuse_core.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/exec $< -framework Metal -framework Foundation -o $@

# R86-42: CPU-only. The fg_guard per-pixel core (the exact MSL source) through a C++ MSL shim, plus FG host scale math.
$(BUILD)/test_fg_guard: tests/unit/test_fg_guard.cpp tests/unit/fg_msl_shim.h src/exec/exec_fg_guard_core.h src/exec/exec_fg_math.h | $(BUILD)
	$(CC) -x c++ -std=c++17 -arch arm64 -mmacosx-version-min=26.4 -O2 -Wall -Wextra -Werror -Isrc/exec $< -lc++ -o $@

# R86-62B: CPU-only. Half floats and pixel formats (src/exec/exec_fg_dump.h).
$(BUILD)/test_fg_dump: tests/unit/test_fg_dump.c src/exec/exec_fg_dump.h | $(BUILD)
	$(CC) -std=c11 -arch arm64 -mmacosx-version-min=26.4 -O2 -Wall -Wextra -Werror -Isrc/exec $< -o $@

# CPU-only. XNATIVE_FLASH_WATCH: what counts as content that is there for one to three pictures only.
$(BUILD)/test_flash_watch: tests/unit/test_flash_watch.c src/exec/exec_flash_watch.h | $(BUILD)
	$(CC) -std=c11 -arch arm64 -mmacosx-version-min=26.4 -O2 -fsanitize=address,undefined -Wall -Wextra -Werror -Isrc/exec $< -o $@

# CPU-only. XNATIVE_DARK_WATCH: what counts as a road that goes black for a moment.
$(BUILD)/test_dark_watch: tests/unit/test_dark_watch.c src/exec/exec_dark_watch.h | $(BUILD)
	$(CC) -std=c11 -arch arm64 -mmacosx-version-min=26.4 -O2 -Wall -Wextra -Werror -Isrc/exec $< -o $@

# R86-66B: CPU-only. Whole-frame FG motion gate (src/exec/exec_fg_motion_gate.h): the six
# recorded live motion dumps when present (skipped otherwise), synthetic grids, hysteresis, FFX descriptor layout,
# --neg mutants; then the fg_motion_stats MSL compiled offline (metal -std=metal4.0 -Wall -Werror, no device).
$(BUILD)/test_fg_motion_gate: tests/unit/test_fg_motion_gate.c src/exec/exec_fg_motion_gate.h src/exec/exec_fg_math.h src/exec/exec_fg_dump.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -ffp-contract=off -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_fg_motion_gate.c -o $@

test_fg_motion_gate: $(BUILD)/test_fg_motion_gate
	@$(BUILD)/test_fg_motion_gate
	@out=$$($(BUILD)/test_fg_motion_gate --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED 9/9'
	@$(BUILD)/test_fg_motion_gate --emit-msl > $(BUILD)/fg_motion_stats.metal
	@xcrun -sdk macosx metal -std=metal4.0 -Wall -Werror -c $(BUILD)/fg_motion_stats.metal -o $(BUILD)/fg_motion_stats.air > $(BUILD)/fg_motion_stats.log 2>&1; rc=$$?; cat $(BUILD)/fg_motion_stats.log; test "$$rc" -eq 0 && test ! -s $(BUILD)/fg_motion_stats.log && echo "fg_motion_stats: metal -std=metal4.0 -Wall -Werror: 0 warnings"

# R86-67A: CPU-only. gCameraCB -> MetalFX worldToView / viewToClip validator + FFX frameTimeDelta packing
# (src/exec/exec_fg_cam.h): synthetic cameras like the game's over 32 m tile crossings, Criteria 1-7, --neg mutants.
$(BUILD)/test_fg_cam: tests/unit/test_fg_cam.c src/exec/exec_fg_cam.h src/exec/exec_fg_math.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -ffp-contract=off -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec tests/unit/test_fg_cam.c -o $@

test_fg_cam: $(BUILD)/test_fg_cam
	@$(BUILD)/test_fg_cam
	@out=$$($(BUILD)/test_fg_cam --neg 2>&1); rc=$$?; printf '%s\n' "$$out"; test "$$rc" -eq 1 && printf '%s\n' "$$out" | grep -q 'NEG CONTROL DETECTED 17/17'

$(OBJ)/exec_metal.o $(BUILD)/xnative_run: src/exec/exec_fg_cam.h

# R86-56: CPU-only. fg_guard_comp (fused present2 FG pass) vs fg_guard -> 'guarded' -> comp2d, through the MSL shim.
# Run from the repo root (it text-checks src/exec/exec_kernels.inc / exec_fg.inc). -ffp-contract=off: no host fma
# contraction in either model.
$(BUILD)/test_p2_fuse_math: tests/unit/test_p2_fuse_math.cpp tests/unit/fg_msl_shim.h src/exec/exec_fg_guard_core.h src/exec/exec_p2_fuse_core.h src/exec/exec_p2_fuse.h include/xn_gap_diag.h | $(BUILD)
	$(CC) -x c++ -std=c++17 -arch arm64 -mmacosx-version-min=26.4 -O2 -ffp-contract=off -Wall -Wextra -Werror -Iinclude -Isrc/exec $< -lc++ -o $@

# HDR output (include/xn_hdr.h): the colour maths, the decisions and the kernel source, CPU only. Run from the repo root.
$(OBJ)/exec_metal.o $(OBJ)/app_xnative_run.o $(OBJ)/app_xnative_window.o: include/xn_hdr.h src/exec/exec_hdr_core.h
$(BUILD)/test_hdr: tests/unit/test_hdr.c include/xn_hdr.h src/exec/exec_hdr_core.h src/exec/exec_kernels.inc | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=gnu11 -O1 -Wall -Wextra -Werror -Iinclude -Isrc/exec $< -o $@

.PHONY: hdr
hdr: $(BUILD)/test_hdr
	$(BUILD)/test_hdr
	! $(BUILD)/test_hdr --neg >/dev/null
	! $(BUILD)/test_hdr --neg-dark >/dev/null
	! $(BUILD)/test_hdr --neg-answer >/dev/null

p2_fuse_math: $(BUILD)/test_p2_fuse_math
	$(BUILD)/test_p2_fuse_math

# R86-58: CPU-only. Tiled present2 FG guard (exec_p2_tiled_core.h) vs the per-pixel guard over whole simulated 16x16
# groups, text guards for comp2d_pair / the tiled kernels, host gates (exec_p2_tiled.h). Run from the repo root.
$(BUILD)/test_p2_tiled_math: tests/unit/test_p2_tiled_math.cpp tests/unit/fg_msl_shim.h src/exec/exec_fg_guard_core.h src/exec/exec_p2_tiled_core.h src/exec/exec_p2_fuse.h src/exec/exec_p2_tiled.h | $(BUILD)
	$(CC) -x c++ -std=c++17 -arch arm64 -mmacosx-version-min=26.4 -O2 -ffp-contract=off -Wall -Wextra -Werror -Iinclude -Isrc/exec $< -lc++ -o $@

p2_tiled_math: $(BUILD)/test_p2_tiled_math
	$(BUILD)/test_p2_tiled_math

# synthetic MTL4FXFrameInterpolator motionVectorScale probe (GPU lease only, through `xn gpu`).
$(BUILD)/test_fg_mv_scale: tests/shaders/test_fg_mv_scale.m | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror $< -framework Foundation -framework Metal -framework MetalFX -o $@

# standalone Metal 4 buffer-backed linear texture capability qualification (GPU lease only, with
# MTL_DEBUG_LAYER=1, through `xn gpu`). Never run in CPU-only sessions.
$(BUILD)/test_shared_linear_tex: tests/shaders/test_shared_linear_tex.m | $(BUILD)
	$(CC) $(OBJC_ARC) -Wall -Wextra -Werror $< -framework Foundation -framework Metal -o $@

$(BUILD)/test_window_fg: tests/unit/test_window_fg.m src/app/xnative_window.m src/app/xn_fg_pace.h include/xnative_window.h | $(BUILD)
	$(CC) $(OBJC_ARC) -Isrc/app -Isrc/gfx -Isrc/exec -Wl,-dead_strip $< $(FRAMEWORKS) -framework AppKit -framework ImageIO -framework CoreGraphics -o $@

# Pure-C ASan+UBSan unit test for display-side FG pair pacing & input-side EMA frame pacer.
$(BUILD)/test_fg_pace: tests/unit/test_fg_pace.c src/app/xn_fg_pace.h src/gfx/gfx_show_even.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/app -Isrc/gfx tests/unit/test_fg_pace.c -lm -o $@

test_fg_pace: $(BUILD)/test_fg_pace
	@$(BUILD)/test_fg_pace

# Pure-CPU shader validation cache isolation test.
$(BUILD)/test_cache_isolation: tests/shaders/test_cache_isolation.m src/exec/cache.h $(OBJ)/cache.o $(OBJ)/shader_pack.o $(OBJ)/xn_audit.o $(OBJ)/xn_prof.o | $(BUILD)
	$(CC) $(OBJC_ARC) -Werror -Isrc/exec tests/shaders/test_cache_isolation.m $(OBJ)/cache.o $(OBJ)/shader_pack.o $(OBJ)/xn_audit.o $(OBJ)/xn_prof.o -framework Foundation -framework Metal -o $@

cache_isolation: $(BUILD)/test_cache_isolation

test_cache_isolation: $(BUILD)/test_cache_isolation
	@$(BUILD)/test_cache_isolation
	@sh -c '$(BUILD)/test_cache_isolation --neg; rc=$$?; test $$rc -eq 1'

# Pure-CPU shader fingerprint & metallib byte-determinism test (T4-2; zero GPU).
$(BUILD)/test_shader_determinism: tests/shaders/test_shader_determinism.c $(GFX_LIB) $(SHADER_LIB) $(OBJ)/xn_mc2rec.o $(BUILD)/gpuc_build_id.h | $(BUILD)
	$(CC) $(XN_TEST_TMP_FLAGS) -arch arm64 -mmacosx-version-min=26.4 -std=c2x -O2 -Wall -Wextra -Werror -Iinclude -Isrc/gpuc -Isrc/gfx -I$(BUILD) tests/shaders/test_shader_determinism.c $(GFX_LIB) $(SHADER_LIB) $(OBJ)/xn_mc2rec.o -lz -lpthread -o $@

shader_determinism: $(BUILD)/test_shader_determinism

test_shader_determinism: $(BUILD)/test_shader_determinism
	@$(BUILD)/test_shader_determinism
	@sh -c '$(BUILD)/test_shader_determinism --neg; rc=$$?; test $$rc -eq 1'

# PSO-CACHE-MSL-KEY: the metallib key is what `metal` receives (no gpuc build id), the archive key the library bytes and the
# pipeline state. CPU only: a stand-in `metal` (the test binary itself), no Metal device.
$(BUILD)/test_pso_msl_key: tests/unit/test_pso_msl_key.c $(SHADER_LIB) $(OBJ)/cache.o src/exec/cache.h include/shader.h $(GPUC_DIR)/gpu.h $(BUILD)/gpuc_build_id.h | $(BUILD)
	$(CC) $(GPUC_FLAGS) -g -I$(GPUC_DIR) -Isrc/exec -I$(BUILD) tests/unit/test_pso_msl_key.c $(SHADER_LIB) $(OBJ)/cache.o -framework Foundation -framework Metal -lz -lpthread -o $@

pso_msl_key: $(BUILD)/test_pso_msl_key

test_pso_msl_key: $(BUILD)/test_pso_msl_key
	@$(BUILD)/test_pso_msl_key
	@sh -c '$(BUILD)/test_pso_msl_key --neg; rc=$$?; test $$rc -eq 1'

# Pure-CPU shader corpus gate binary (T4-3; zero Metal framework, zero sanitizers).
$(BUILD)/shader_gate: tests/shaders/shader_gate.c $(SHADER_LIB) include/shader.h $(GPUC_DIR)/gpu.h $(BUILD)/gpuc_build_id.h | $(BUILD)
	$(CC) $(GPUC_FLAGS) -I$(GPUC_DIR) -I$(BUILD) tests/shaders/shader_gate.c $(SHADER_LIB) -lz -lpthread -o $@

shader_gate: $(BUILD)/shader_gate

# L0 CPU-only API trace storm suite (T6-1; hermetic, no gpuc_metal link).
STORM_SRCS := $(GFX_DECODE_SRCS) tests/storm/test_storm.c tests/storm/storm_trace.c tests/storm/storm_mock_dev.c tests/storm/storm_runner.c \
              $(GFX_SRCS:%=src/gfx/%.c) src/tex/tex_store.c src/tex/tex_format.c src/tex/tex_layout.c \
              src/exec/exec.c src/exec/exec_check.c src/exec/xn_prof.c src/exec/xn_alarm.c src/exec/xn_audit.c src/exec/xn_h.c src/exec/xn_mc2rec.c src/exec/xn_rawpages.c src/exec/xn_observer.c src/exec/xn_pass_prof_obs.c src/mem/xn_ledger.c
STORM_HDRS := tests/storm/storm_trace.h tests/storm/storm_mock_dev.h tests/storm/storm_runner.h \
              $(wildcard src/gfx/gfx_internal.h src/gfx/gfx_front.h) src/tex/tex_internal.h src/exec/exec_dev.h src/exec/exec_maps_hold.h \
              src/exec/xn_observer_hub.h src/exec/xn_pass_prof_obs.h include/xn_observer.h \
              src/mem/xn_ledger.h include/exec.h include/gfx.h include/mem.h include/shader.h include/gpu_abi.h include/tex.h

$(BUILD)/test_storm: $(STORM_SRCS) $(STORM_HDRS) $(RA_LIB) $(BUILD)/gpuc_build_id.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Werror -Iinclude -Isrc/gfx -Isrc/exec -Isrc/tex -Isrc/mem -I$(BUILD) -Itests/storm $(STORM_SRCS) $(RA_LIB) -lz -lpthread -o $@

$(BUILD)/test_storm_tsan: $(STORM_SRCS) $(STORM_HDRS) $(RA_LIB) $(BUILD)/gpuc_build_id.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -Iinclude -Isrc/gfx -Isrc/exec -Isrc/tex -Isrc/mem -I$(BUILD) -Itests/storm $(STORM_SRCS) $(RA_LIB) -lz -lpthread -o $@

storm: $(BUILD)/test_storm $(BUILD)/test_storm_tsan

test_storm: $(BUILD)/test_storm $(BUILD)/test_storm_tsan
	@$(BUILD)/test_storm
	@sh -c 'out=$$($(BUILD)/test_storm --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_storm --neg: ALL 16/16"'
	@$(BUILD)/test_storm_tsan
	@sh -c 'out=$$($(BUILD)/test_storm_tsan --neg 2>&1); rc=$$?; test $$rc -eq 1 && echo "$$out" | grep -q "test_storm --neg: ALL 16/16"'

clean:
	rm -rf $(BUILD)

-include $(wildcard $(OBJ)/*.d)

# Run these Metal tests only under the GPU lease.
# The visibility test draws with two shaders of the game; GAME_SHADERS is the folder that holds them.
GAME_SHADERS ?= $(shell git rev-parse --path-format=absolute --git-common-dir)/../runs/ideas/shader/blobs
.PHONY: gpu_tests
gpu_tests: $(BUILD)/test_query_area_gpu $(BUILD)/test_colour_alarm_gpu
	$(BUILD)/test_query_area_gpu $(GAME_SHADERS)
	$(BUILD)/test_colour_alarm_gpu
# More orders behind a descriptor's write: an open ticket, page edit and work in one list, a new row (CPU, mock device).
SM_CC = $(subst test_pub_why.c,test_slot_order_more.c,$(WY_CC))
$(BUILD)/test_slot_order_more: tests/unit/test_slot_order_more.c tests/unit/test_exec_async_compute.c src/exec/exec.c src/exec/exec_dev.h include/exec.h include/mem.h $(RA_LIB) | $(BUILD)
	$(SM_CC) src/exec/exec.c -o $@
slot_order_more: $(BUILD)/test_slot_order_more
	@$(BUILD)/test_slot_order_more
	@$(BUILD)/test_slot_order_more --neg $(BUILD) '$(SM_CC)'
.PHONY: slot_order_more

# Our own Metal text of a shader without and with facts (src/gfx/text_facts.tsv): build/tool_text_facts <blob> <out folder> [<line>]
$(BUILD)/tool_text_facts: tests/unit/tool_text_facts.c $(SHADER_LIB) | $(BUILD)
	$(CC) $(CFLAGS) -Werror -Isrc/gpuc tests/unit/tool_text_facts.c $(SHADER_LIB) -lz -lpthread -o $@

# Buffers whose format is stated for a ray shader (stated.h): how registers are followed, and each row against its line in form_facts.tsv.
$(BUILD)/test_stated: tests/unit/test_stated.c src/gpuc/compile/stated.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Isrc/gpuc/compile tests/unit/test_stated.c -o $@
test_stated: $(BUILD)/test_stated
	@$(BUILD)/test_stated src/gfx/form_facts.tsv
.PHONY: test_stated

# Set FORM_BINDS to a file of recorded bindings to check them against the compute shader requirements on the CPU.
$(BUILD)/test_form_facts: tests/unit/test_form_facts.c src/exec/exec_form_facts.h src/exec/exec_native_bind.c src/exec/exec_native_bind.h src/gpuc/v2/access2.h include/exec.h include/mem.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_form_facts.c src/exec/exec_native_bind.c -lpthread -o $@
test_form_facts: $(BUILD)/test_form_facts
	@$(BUILD)/test_form_facts $(FORM_BINDS)
.PHONY: test_form_facts

# Which data a bind takes for the version of our own text that is made with facts; CPU only.
$(BUILD)/test_text_facts: tests/unit/test_text_facts.c src/exec/exec_native_bind.c src/exec/exec_native_bind.h src/gfx/text_facts.tsv src/gpuc/v2/access2.h include/exec.h include/mem.h include/gpu_abi.h | $(BUILD)
	$(CC) -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror -Iinclude -Isrc/exec -Isrc/gpuc tests/unit/test_text_facts.c src/exec/exec_native_bind.c -lpthread -o $@
test_text_facts: $(BUILD)/test_text_facts
	@$(BUILD)/test_text_facts
.PHONY: test_text_facts
# The game's constant buffers in constant memory without Apple's tools (airconst.h) against constmem.h, on libraries of this test; then planted faults. CPU only; needs the tools itself.
.PHONY: test_airconst
test_airconst:
	@python3 -B tests/unit/test_airconst.py

# The barrier within the group (airfence.h) on a library of this test; then the same with planted faults, each must be noticed. CPU only.
.PHONY: test_airfence
test_airfence:
	@bash tests/unit/test_airfence.sh

# A pixel shader's reads of device memory in constant memory (airreads.h) on shaders of this test; then planted faults, each must be noticed. CPU only; needs the tools itself.
.PHONY: test_airreads
test_airreads:
	@python3 -B tests/unit/test_airreads.py
