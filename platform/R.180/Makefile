MODEL = R
FW_VERSION = 180

TOP_DIR = ../..

AUTOEXEC_BASE = 0x800000
FIR_BASE = 0x800120

#CANON_FIR  = EOSR0180.FIR   # not good
#UPDATE_NAME_FIR = LOG_R180.FIR
FIRMWARE_ID = 0x00000424
MAIN_FIRMWARE_ADDR = 0xE0040000

# user_mem_start from cstart struct. Align to 0x10 up
RESTARTSTART = 0xb0080 # 0xb0078 in ROM

# Cortex A9, binaries loaded as Thumb
# v5.87 (Canon heap: every KB of ML is a KB less of Canon's malloc heap, see docs/eos-r/building.md):
#  - no -mlong-calls: ML is one ~0.5 MB block, a plain BL reaches all of it; calls into Canon's ROM go through
#    the linker's veneers (one per ROM function called) instead of a 10-byte sequence at every call site
#  - one section per function / variable, so the link below can drop the ones nothing uses (ML_GC_SECTIONS
#    switches the section patterns in src/magiclantern.lds.S)
# v5.91a (bisect) put -mlong-calls back and still froze at random after power-on (camera 2026-12-06), so the call
# setting is not the cause; v5.91b drops it again and is built WITHOUT BOOT_CRUMBS to test the boot log itself.
# v5.91a-d bisect (camera 2026-12-06): long calls, unused-code removal, the boot log and ML's size were each ruled out.
# The cause was the module loader (tcc/tccelf.c, fixed in v5.92): Lua's bundled ARM printf/fputs call strlen, which is
# Thumb since v5.89, and an out-of-range ARM->Thumb call got no veneer, so its BLX offset wrapped. v5.92 is back to the
# full v5.87 settings.
CFLAGS_PLATFORM = -mthumb -ffunction-sections -fdata-sections -DML_GC_SECTIONS
#CFLAGS_PLATFORM += -DR_BSS_PAD=0x6400   # v5.91d size test (function_overrides.c)
ifdef R_TESTS
CFLAGS_PLATFORM += -DRR_P2   # v5.36: romremap gets the FUN_e06c2842 page (FHD fast fps test)
CFLAGS_PLATFORM += -DRT_RESEARCH   # v5.60: research menu entries / probes inside product files (rectest_r, hfrtall_r)
endif
ifdef BOOT_CRUMBS
CFLAGS_PLATFORM += -DML_BOOT_CRUMBS   # v5.88 diagnostic: init stages to ML/LOGS/BOOT.TXT (src/init.c)
endif
PLATFORM_ARCH = armv7-a

ML_BOOT_OBJ = boot-d678.o
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/function_overrides.o
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/rectest_r.o $(BUILD_DIR)/silenttest_r.o
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/silentlv_r.o   # v5.151 Shoot > Silent burst > No live view
ifdef R_REMAPTEST
CFLAGS_PLATFORM += -DR_REMAPTEST   # v5.153 test: Shoot > Test: lose changes, ML/LOGS/REMAP.TXT
endif
ifdef R_BURSTLOG
CFLAGS_PLATFORM += -DR_BURSTLOG
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/burstlog_r.o   # v5.151 test: freeze log for full-buffer bursts (lowest heap, stuck step)
endif
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/heapext_r.o   # v5.151 lend Canon's malloc heap 256 KB of the AllocateMemory pool (full-buffer RAW bursts)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/logtext.o     # v5.151 text of the log messages on the card, not in ML's memory (logtext.h)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/hfrtall_r.o   # v5.43 taller HFR readout (Movie > RAW video (R) > HFR rows 3-5; dormant unless chosen)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/hfrsolo_r.o   # v5.103 HFR raw (R) > Canon recording: Raw only (ML does Canon's HFR mode change)
# v5.18 release cleanup: research-only Debug tools are built only with `make R_TESTS=y` (and #define R_TESTS in the
# sources for their test code): test_features.o (Debug > EOS R Test features: Canon highlight toggle, raw temp
# readouts), lvlog_r.o (Debug > LV log capture, Canon DbgMgr), sensreg_r.o (Debug > Sensor regs log, below)
ifdef R_TESTS
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/test_features.o $(BUILD_DIR)/lvlog_r.o
endif
# v4.80: lvjob_r.o (Debug > LV job dump, v3 research, finished) left out: Canon heap (v4.79 boot Err 70 at 476 KB free)
# v4.9: RAW histogram / RAW zebras in movie mode (LV raw tap)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/rawlv_r.o
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/crxtest_r.o   # v4.17 lossless 4K step 2
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/romremap_r.o   # v4.51 shared ROM remap (silent burst fps patch)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/rackfocus_r.o  # v4.56 Focus > Rack focus (stored points, lens-distance loop)
ifdef R_TESTS
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/sensreg_r.o    # v4.58 Debug > Sensor regs log (read-only); back in v4.88 for the wider-4K stage
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/hfrprobe_r.o   # v5.28 Debug > HFR tap probe (raw tap + IRQ log during Canon HFR REC)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/proplog_r.o   # v5.57 Debug > Canon settings log (find the HFR property; read-only)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/afoff4k_r.o   # v5.108 Debug > 4K AF-off stage / test: 4K with dual-pixel AF data off (card t_6215ae9b stage C; research)
# v5.108: finished / parked research tools out of the default research kit (heap: the kit with them reached _bss_end
# 0x141900, 16 KB past the largest research kit run on the camera, 0x13DB00). Sources kept; `make R_TESTS=y R_OLD=y`
# links them again: hfrp1_r (P1, done v5.41), p1b_r (P1b, done), fhdfast_r (P2, superseded by afoff4k_r; shares its
# flag-function page), dualiso_r (Dual ISO stills, parked 2026-12-09), hfrc1_r (HFR C1, now HFR raw > Raw only),
# v5.130: crxdec_r + crxmem_r (CRX decode / mem tests, done: v5.128 decoded the full raw bit-exact into Mem1Place;
# M-Film's darkroom carries its own copy on branch mfilm-hwdec-core).
ifdef R_OLD
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/crxdec_r.o    # v5.126 Debug > CRX decode test: Canon's hardware CR3 decoder (done v5.128; ghidra/notes/crxdec-desk.md)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/crxmem_r.o    # v5.127 Debug > CRX mem test: Canon's Mem1Place develop buffer (done v5.127; crxdec-mem-desk.md)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/hfrp1_r.o     # v5.35 Debug > HFR row pattern (P1 test): FHD row pattern words in Canon HFR (research)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/fhdfast_r.o   # v5.36 Debug > FHD fast fps (P2 test): FHD with the HFR line set (research)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/p1b_r.o       # v5.41 Debug > Photo row pattern (P1b): FHD's 3/3 words in photo LV (research)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/dualiso_r.o   # v5.97 Shoot > Dual ISO (test): reopened, stills (research; was out since v4.55)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/hfrc1_r.o     # v5.101 Debug > HFR C1 stage / run: Canon's HFR readout without Canon REC (desk C1 proof; research)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/d8_colour_probe.o   # v5.100 Debug > DIGIC 8 colour probe (done 2026-12-10; to R_OLD v5.127 for the CRX mem test's room)
endif
endif
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/caf_r.o        # v5.146 Movie > 4K raw uncropped > Autofocus in REC (contrast AF)
ifdef R_LENS
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/lenstest_r.o   # v5.145 Debug > Lens test in REC (step 1 of ML contrast AF; test build only)
endif
ifdef R_STAGEA
CFLAGS_PLATFORM += -DRR_STAGEA   # v5.149 test build: 4K uncropped 25p / 23.976, 3:2 at 50 / 60 fps, audio memory log (rectest_r)
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/eyelog_r.o     # v5.149 Debug > Eye AF log (read-only)
endif
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/tall4k_r.o     # v4.61 taller 4K: Movie > RAW video (R) > 4K frame height + Debug > Taller 4K tests
ML_SRC_EXTRA_OBJS += $(BUILD_DIR)/fastro_r.o     # v5.119 Movie > RAW video (R) / 4K tall/wide (R) > Fast readout (4K AF-off line HD 1270, card t_6215ae9b stage E)
# v4.88: test-only code in crxtest_r / silenttest_r / rectest_r / tall4k_r sits under #ifdef R_TESTS (not built)
# v4.55: dualiso_r.o (Shoot > Dual ISO (test)) left out of the product build: no per-line ISO control found on the R
# in stills (parked 2026-11-11). v5.97: back in research kits only (R_TESTS list above; skill references/dual-iso.md)
# v3.16: audprobe_r.o (Debug > Audio probe) and memsurvey_r.o (Debug > Memory survey) left out: finished test
# tools; ML footprint is Canon heap (silent-burst lock-up when the buffer clears)

include ../Makefile
.DEFAULT_GOAL := $(BUILD_DIR)/cam_complete

# v5.87: drop unused functions and data at link time. Modules link against the core at load time (R_180.sym), so
# every symbol a built module imports is kept with -u: the list is read from modules/build/*.mo when the core is
# linked, which is why the modules are built first. A symbol no object defines stays undefined and is left out of
# the .sym file as before. A module built later that needs something else: rebuild the core after it.
ML_MODULE_IMPORTS = $(sort $(shell $(CROSS_COMPILE)nm -u $(MODULES_DIR)/$(BUILD_DIR)/*.mo 2>/dev/null | $(AWK) '$$1 == "U" {print $$2}'))
LFLAGS_LINK = --gc-sections $(addprefix -u ,$(ML_MODULE_IMPORTS))   # off only in v5.91c/d (bisect)
$(BUILD_DIR)/magiclantern: | $(MODULES_DIR)/$(BUILD_DIR)/default_modules_complete

# v5.89: the autoexec.bin loader (reboot.o + friends, runs once at 0x800000, not part of ML's footprint) keeps
# -mlong-calls: it links dietlibc's strlen.o directly, ARM code behind an untyped label that a plain Thumb `bl`
# cannot enter (see function_overrides.c). cache.o is also linked into the core; long calls there are harmless.
$(BUILD_DIR)/reboot.o $(BUILD_DIR)/disp_direct.o $(BUILD_DIR)/font_direct.o $(BUILD_DIR)/cache.o $(BUILD_DIR)/footer.o: private CFLAGS += -mlong-calls
# v5.91b: `private`, or make passes the flag on to the prerequisites: reboot.o embeds magiclantern.bin, so a clean
# build compiled the WHOLE core with -mlong-calls (v5.89/v5.90 were incremental builds: probably only the objects
# rebuilt after v5.89 got long calls, which fits their _bss_end being 0x600 above the clean no-long-calls 0x127C00).

# v4.11: Lua scripts not suited to the R: api_test.lua (photos, 10 s bulb, LV pause), recdelay.lua (movie.start,
# no route on the R), copy2m.lua (writes raw property values; R byte-1 encodings unchecked). Runs after the copies.
zip_contents:: | $(BUILD_DIR)
	rm -f $(ZIP_DIR)/ML/scripts/api_test.lua $(ZIP_DIR)/ML/scripts/recdelay.lua $(ZIP_DIR)/ML/scripts/copy2m.lua

# v5.151: the log text (src/logtext.h) leaves the core image and goes to the card as its own file. logtext.o is compiled
# after every other object, so its time stamp ties the file to this link.
$(BUILD_DIR)/logtext.o: $(filter-out %/logtext.o,$(ML_OBJS))
$(BUILD_DIR)/magiclantern.bin: private OBJCOPY += -R .logtext
$(BUILD_DIR)/logtext.bin: $(BUILD_DIR)/magiclantern
	$(OBJCOPY) -O binary -j .logtext $< $@
zip_contents:: $(BUILD_DIR)/logtext.bin | $(ZIP_DIR)
	$(CP) $(BUILD_DIR)/logtext.bin $(ZIP_DIR)/ML/data/
