#!/usr/bin/env python3
"""ArmPlay's changes to xemu (izzy2lost's Android port) before building it as a libretro core.

Run from the root of the xemu checkout:  python3 <this repo>/armplay/apply_patch.py <this repo>
Each change fails loudly if the code it expects has moved.
"""
import pathlib, shutil, sys

ours = pathlib.Path(sys.argv[1]).resolve()
root = pathlib.Path('.').resolve()
CPP = 'android/app/src/main/cpp'

def edit(rel, old, new, count=1):
    p = root / rel
    s = p.read_text()
    n = s.count(old)
    if n < count:
        sys.exit(f'apply_patch: {rel}: expected text not found:\n{old}')
    p.write_text(s.replace(old, new))
    print(f'patched {rel} ({n}x)')

# 1. The port's adrenotools patch (for its second, hakuX core) isn't in its repository: build adrenotools as it is
edit(f'{CPP}/CMakeLists.txt',
     '    PATCH_COMMAND git reset -q --hard && git clean -fdq && git apply\n'
     '      "${CMAKE_CURRENT_SOURCE_DIR}/../../../../hakux/patches/adrenotools-kgsl-context-priority.patch"\n',
     '')

# 2. The libretro front end, built beside the port's own library when ARMPLAY_LIBRETRO is on
lib = ours / 'armplay' / 'libretro'
if lib.exists():
    shutil.copytree(lib, root / CPP / 'armplay_libretro', dirs_exist_ok=True)
    p = root / CPP / 'CMakeLists.txt'
    p.write_text(p.read_text() + '\nif(ARMPLAY_LIBRETRO AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/armplay_libretro/CMakeLists.txt")\n'
                 '  include("${CMAKE_CURRENT_LIST_DIR}/armplay_libretro/CMakeLists.txt")\nendif()\n')
    print('added armplay_libretro')

if (ours / 'armplay' / 'libretro').exists():
    # 3. SDL3 inside the core (there is no SDL Java side in ArmPlay, and a second .so wouldn't be found beside the core)
    edit(f'{CPP}/CMakeLists.txt', 'set(SDL_SHARED ON CACHE BOOL "" FORCE)\nset(SDL_STATIC OFF CACHE BOOL "" FORCE)',
         'set(SDL_SHARED OFF CACHE BOOL "" FORCE)\nset(SDL_STATIC ON CACHE BOOL "" FORCE)')

    # 4. Display: no SDL window. The Vulkan renderer presents straight into the core's window (armplay_vulkan_*)
    edit('ui/xemu.c', 'static void sdl2_display_very_early_init(DisplayOptions *o)\n{\n',
         'static void sdl2_display_very_early_init(DisplayOptions *o)\n{\n'
         '#ifdef ARMPLAY_LIBRETRO\n'
         '    g_android_direct_vulkan = true;          /* ArmPlay: Vulkan into the libretro core\'s window, no SDL video */\n'
         '    m_window = NULL;\n'
         '    m_context = NULL;\n'
         '    return;\n'
         '#endif\n')
    edit('ui/xemu.c', 'bool xemu_android_vulkan_create_surface(VkInstance instance,\n                                        VkSurfaceKHR *surface)\n{\n',
         'bool xemu_android_vulkan_create_surface(VkInstance instance,\n                                        VkSurfaceKHR *surface)\n{\n'
         '#ifdef ARMPLAY_LIBRETRO\n'
         '    extern bool armplay_vulkan_create_surface(VkInstance instance, VkSurfaceKHR *surface);\n'
         '    return armplay_vulkan_create_surface(instance, surface);\n'
         '#endif\n')
    edit('ui/xemu.c', 'void xemu_android_vulkan_get_drawable_size(int *width, int *height)\n{\n',
         'void xemu_android_vulkan_get_drawable_size(int *width, int *height)\n{\n'
         '#ifdef ARMPLAY_LIBRETRO\n'
         '    extern void armplay_vulkan_drawable_size(int *width, int *height);\n'
         '    armplay_vulkan_drawable_size(width, height);\n'
         '    return;\n'
         '#endif\n')

    # 5. Controllers: the frontend's players instead of SDL gamepads (armplay_input_*), rumble back to it
    edit('ui/xemu-input.c', 'void xemu_input_init(void)\n{\n',
         'void xemu_input_init(void)\n{\n'
         '#ifdef ARMPLAY_LIBRETRO\n'
         '    {\n'
         '        extern int armplay_input_players(void);\n'
         '        for (int i = 0; i < 4; i++) {\n'
         '            bound_drivers[i] = get_bound_driver(i);\n'
         '        }\n'
         '        for (int i = 0; i < armplay_input_players(); i++) {\n'
         '            ControllerState *c = g_malloc0(sizeof(ControllerState));\n'
         '            c->type = INPUT_DEVICE_SDL_KEYBOARD;          /* (filled by ArmPlay: xemu_input_update_controller) */\n'
         '            c->name = "ArmPlay";\n'
         '            c->bound = -1;\n'
         '            c->lg.scaleX = 1.0f;\n'
         '            c->lg.scaleY = 1.0f;\n'
         '            QTAILQ_INSERT_TAIL(&available_controllers, c, entry);\n'
         '            xemu_input_bind(i, c, 0);\n'
         '        }\n'
         '        return;\n'
         '    }\n'
         '#endif\n')
    edit('ui/xemu-input.c', 'void xemu_input_update_controller(ControllerState *state)\n{\n',
         'void xemu_input_update_controller(ControllerState *state)\n{\n'
         '#ifdef ARMPLAY_LIBRETRO\n'
         '    {\n'
         '        extern void armplay_input_fill(int port, uint16_t *buttons, int16_t *axis);\n'
         '        if (state->bound >= 0) {\n'
         '            armplay_input_fill(state->bound, &state->gp.buttons, state->gp.axis);\n'
         '        }\n'
         '        state->last_input_updated_ts = qemu_clock_get_us(QEMU_CLOCK_REALTIME);\n'
         '        return;\n'
         '    }\n'
         '#endif\n')
    edit('ui/xemu-input.c', 'void xemu_input_update_rumble(ControllerState *state)\n{\n',
         'void xemu_input_update_rumble(ControllerState *state)\n{\n'
         '#ifdef ARMPLAY_LIBRETRO\n'
         '    {\n'
         '        extern void armplay_rumble(int port, uint16_t l, uint16_t r);\n'
         '        if (state->bound >= 0) {\n'
         '            armplay_rumble(state->bound, state->gp.rumble_l, state->gp.rumble_r);\n'
         '        }\n'
         '        return;\n'
         '    }\n'
         '#endif\n')

    # 6. Sound: no SDL audio device. The frontend pulls it (armplay_apu_pull), as a device's callback would
    edit('hw/xbox/mcpx/apu/apu.c', 'static void monitor_init(MCPXAPUState *d)\n{\n',
         '#ifdef ARMPLAY_LIBRETRO\n'
         'static MCPXAPUState *armplay_apu;\n'
         'void armplay_apu_pull(uint8_t *buf, int bytes)\n'
         '{\n'
         '    if (armplay_apu) {\n'
         '        monitor_sink_fill(armplay_apu, buf, bytes);\n'
         '    } else {\n'
         '        memset(buf, 0, bytes);\n'
         '    }\n'
         '}\n'
         '#endif\n\n'
         'static void monitor_init(MCPXAPUState *d)\n{\n')
    edit('hw/xbox/mcpx/apu/apu.c', '    if (!SDL_Init(SDL_INIT_AUDIO))  {\n',
         '#ifdef ARMPLAY_LIBRETRO\n'
         '    {\n'
         '        int frame_bytes = sizeof(d->monitor.frame_buf);\n'
         '        int drain_bytes = MAX(800 * 4, frame_bytes);          /* one 60 Hz frame of 48 kHz stereo */\n'
         '        int max_high = MAX(fifo_capacity_bytes - frame_bytes, frame_bytes);\n'
         '        d->monitor.fifo_capacity_bytes = fifo_capacity_bytes;\n'
         '        d->monitor.device_buffer_bytes = 800 * 4;\n'
         '        d->monitor.queued_bytes_high = MIN(3 * drain_bytes, max_high);\n'
         '        d->monitor.queued_bytes_low = MIN(drain_bytes, d->monitor.queued_bytes_high);\n'
         '        armplay_apu = d;\n'
         '        return;\n'
         '    }\n'
         '#endif\n'
         '    if (!SDL_Init(SDL_INIT_AUDIO))  {\n')

    # 7. Save states: xemu's own snapshots (kept inside the hard drive image), asked for from the core instead of the port's Java
    #    menu. The request is carried out on the display thread with the big QEMU lock held, like the menu's
    edit(f'{CPP}/xemu_snapshots_stub.c', 'static jboolean dispatch_snapshot(JNIEnv *env, jstring jname, SnapOpType type)\n',
         '#ifdef ARMPLAY_LIBRETRO\n'
         'bool armplay_snapshot(int save, const char *name, char *error, int error_len)\n'
         '{\n'
         '    pthread_mutex_lock(&g_snap_req.lock);\n'
         '    g_snap_req.type = save ? SNAP_SAVE : SNAP_LOAD;\n'
         '    g_snap_req.pending = true;\n'
         '    SDL_SetAtomicInt(&g_snapshot_pending, 1);\n'
         '    g_snap_req.done = false;\n'
         '    strncpy(g_snap_req.name, name, sizeof(g_snap_req.name) - 1);\n'
         '    g_snap_req.name[sizeof(g_snap_req.name) - 1] = \'\\0\';\n'
         '    while (!g_snap_req.done) {\n'
         '        pthread_cond_wait(&g_snap_req.cond, &g_snap_req.lock);\n'
         '    }\n'
         '    bool ok = g_snap_req.success;\n'
         '    if (error && error_len > 0) {\n'
         '        g_strlcpy(error, g_snap_req.error, error_len);\n'
         '    }\n'
         '    g_snap_req.type = SNAP_NONE;\n'
         '    pthread_mutex_unlock(&g_snap_req.lock);\n'
         '    return ok;\n'
         '}\n'
         '#endif\n\n'
         'static jboolean dispatch_snapshot(JNIEnv *env, jstring jname, SnapOpType type)\n')

# 8. Where xemu keeps its own files (shader caches and the like): the port asks SDL, which needs the app's Java side, which isn't
#    there in a core (it crashed on the first frame, in the Vulkan renderer's setup). ArmPlay's xemu folder instead.
edit(f'{CPP}/xemu_settings_android.cc',
     'const char *xemu_settings_get_base_path(void)\n{\n    static const char *base_path = NULL;\n',
     'extern "C" const char *armplay_base_path __attribute__((weak));\n'
     'const char *xemu_settings_get_base_path(void)\n{\n'
     '    if (&armplay_base_path && armplay_base_path) return armplay_base_path;\n'
     '    static const char *base_path = NULL;\n')

# 9. No SDL events in a core: SDL's Android side was never started (no Java activity of its own), so its event pump waited
#    for the app to come back to the foreground, forever, while holding QEMU's main lock. The Xbox's processor needs that
#    lock for its first hardware access and stopped there: a black screen. ArmPlay brings the controllers itself.
edit('ui/xemu.c', 'void sdl2_poll_events(struct sdl2_console *scon)\n{\n',
     'extern int armplay_core_marker __attribute__((weak));\n'
     'void sdl2_poll_events(struct sdl2_console *scon)\n{\n'
     '    if (&armplay_core_marker) {\n'
     '        return;\n'
     '    }\n')

# 10. Flicker (Halo's menu showed a whole frame and a half-drawn one in turn): the display is redrawn when the guest's picture
#     may have changed, and the scanout address counts as a change, but the Xbox programs the next address before the graphics
#     chip has finished that frame. In the core a new picture is a finished frame (a flip) or a video overlay write; and the
#     redraw that happens anyway when nothing changed comes every 250 ms instead of 33 (it was the other half-drawn picture).
edit('hw/xbox/nv2a/nv2a.c',
     '    const uint64_t k = 0x9e3779b97f4a7c15ull;\n    uint64_t h = qatomic_read(&g_nv2a_stats.frame_count);\n',
     '    const uint64_t k = 0x9e3779b97f4a7c15ull;\n    uint64_t h = qatomic_read(&g_nv2a_stats.frame_count);\n'
     '    {\n        extern int armplay_core_marker __attribute__((weak));\n'
     '        if (&armplay_core_marker) {\n            return h * k ^ qatomic_read(&d->pvideo.write_seq);\n        }\n    }\n')
edit('ui/xemu.c',
     '    if (shown_at && generation == shown_generation &&\n        now - shown_at < 33000) {\n',
     '    extern int armplay_core_marker __attribute__((weak));\n'
     '    if (shown_at && generation == shown_generation &&\n        now - shown_at < (&armplay_core_marker ? 250000 : 33000)) {\n')

# 11. Save states (and the list of them) asked SDL for the app's internal folder, which needs the app's Java side: it crashed the
#     game. ArmPlay's xemu folder instead (states then go in <xemu>/x1box/states for the arcade board; the Xbox's own go in its
#     hard drive image as before). And xemu's on-screen messages ("toasts") are left out: they need the Java side too.
edit(f'{CPP}/xemu_snapshots_stub.c', 'const char *base = SDL_GetAndroidInternalStoragePath();',
     'extern const char *armplay_base_path __attribute__((weak));\n'
     '    const char *base = (&armplay_base_path && armplay_base_path) ? armplay_base_path : SDL_GetAndroidInternalStoragePath();')
edit(f'{CPP}/xemu_notifications_stub.c', '    if (!msg || !msg[0]) {\n        return;\n    }\n\n    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();',
     '    extern int armplay_core_marker __attribute__((weak));\n'
     '    if (!msg || !msg[0] || &armplay_core_marker) {\n        return;\n    }\n\n    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();')
