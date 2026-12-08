/*
 * ArmPlay xemu core: the part that talks to xemu's own C headers (its settings), called from xemu_libretro.cpp.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "xemu-settings.h"
#include "hw/core/cpu.h"

void xemu_set_fp_safe(bool enable);
void xemu_set_submit_frames(int count);
void xemu_set_tier1_threshold(int value);

/* xemu's own folder for its caches, ending in "/" (see apply_patch.py, part 8); set by the core */
const char *armplay_base_path = 0;

/* present in the core only: xemu's SDL event pump is skipped there (see apply_patch.py, part 9) */
int armplay_core_marker = 1;

void armplay_xemu_settings(const char *toml, const char *mcpx, const char *flash, const char *hdd,
                           const char *eeprom, const char *dvd, int surface_scale)
{
    xemu_settings_set_path(toml);
    xemu_settings_load();
    xemu_settings_set_string(&g_config.sys.files.bootrom_path, mcpx);
    xemu_settings_set_string(&g_config.sys.files.flashrom_path, flash);
    xemu_settings_set_string(&g_config.sys.files.hdd_path, hdd);
    xemu_settings_set_string(&g_config.sys.files.eeprom_path, eeprom);
    xemu_settings_set_string(&g_config.sys.files.dvd_path, dvd);
    g_config.general.show_welcome = false;
    g_config.general.skip_boot_anim = true;
    g_config.display.renderer = CONFIG_DISPLAY_RENDERER_VULKAN;
    g_config.display.quality.surface_scale = surface_scale < 1 ? 1 : surface_scale;
    /* The settings the port's own app writes for every game (its WriteConfigToml and the switches it sets at start): without
     * them some came from xemu's defaults instead, and Halo's menu flickered here while it was clean in the app */
    g_config.display.filtering = CONFIG_DISPLAY_FILTERING_NEAREST;
    g_config.display.window.vsync = false;
    g_config.perf.unlock_framerate = true;
    g_config.perf.fp_jit = true;
    g_config.perf.cache_shaders = true;
    g_config.audio.use_dsp = false;
    g_config.audio.use_dsp_jit = true;
    xemu_set_fp_safe(true);
    /* GPU frames in flight: the app's choice by the phone's memory (2, or 1 on a 4 GB phone); xemu's own default is 3 */
    long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    unsigned long long mem = (pages > 0 && page > 0) ? (unsigned long long)pages * (unsigned long long)page : 0;
    xemu_set_submit_frames(mem && mem <= 4ULL * 1024 * 1024 * 1024 ? 1 : 2);
    xemu_set_tier1_threshold(64);
}

void armplay_xemu_settings_save(void)
{
    xemu_settings_save();
}

/* Where the Xbox's processor is (its program counter), for the status file: a start that hangs shows where.
 * kick: make it stop at the end of its current block first (blocks chained together don't note where they are, so without
 * that the place read is where it last stopped, which can be long ago) */
uint64_t armplay_guest_pc(int kick)
{
    CPUState *cs = first_cpu;
    if (!cs || !cs->cc || !cs->cc->get_pc) {
        return 0;
    }
    if (kick) {
        cpu_exit(cs);
        return 0;
    }
    return cs->cc->get_pc(cs);
}

/* The Xbox processor's registers and the 32 bytes at ESI (in the boot ROM, ESI walks the BIOS's start-up instructions,
 * so those bytes are the one it is on): into [out], for the status file. Called after armplay_guest_pc(1) has made it stop
 * at a block's end, so the registers are current */
void armplay_guest_regs(char *out, int len)
{
    CPUState *cs = first_cpu;
    out[0] = 0;
    if (!cs) {
        return;
    }
    char *buf = NULL;
    size_t size = 0;
    FILE *f = open_memstream(&buf, &size);
    if (!f) {
        return;
    }
    cpu_dump_state(cs, f, 0);
    fclose(f);
    int o = snprintf(out, len, "%s", buf ? buf : "");
    free(buf);
    /* ESI is the 7th general register in the dump's order; read it back from the text ("ESI=xxxxxxxx") */
    const char *e = strstr(out, "ESI=");
    if (e && o < len - 120) {
        unsigned long esi = strtoul(e + 4, NULL, 16);
        uint8_t mem[32];
        if (cpu_memory_rw_debug(cs, esi, mem, sizeof(mem), false) == 0) {
            o += snprintf(out + o, len - o, "at ESI:");
            for (int i = 0; i < 32 && o < len - 4; i++) {
                o += snprintf(out + o, len - o, " %02x", mem[i]);
            }
            snprintf(out + o, len - o, "\n");
        }
    }
}
