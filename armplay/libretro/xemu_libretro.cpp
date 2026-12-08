// SPDX-License-Identifier: GPL-2.0-or-later
//
// xemu (the original Xbox emulator) as a libretro core, made for ArmPlay. Built on izzy2lost's Android port of xemu.
//
// The port runs xemu on two threads of its own: QEMU (the console) and a display thread that presents the Xbox's picture with
// Vulkan straight into a window. Here that window belongs to an AImageReader, and each retro_run draws the newest of its buffers
// into the frontend's GLES framebuffer through an EGLImage (the same path as ArmPlay's Eden core). The port's SDL app is not used:
// apply_patch.py turns off its window, gamepad and audio parts when ARMPLAY_LIBRETRO is set, and they come through here instead.

#include <algorithm>
#include <atomic>
#include <sys/system_properties.h>
#include <sys/syscall.h>
#include <pthread.h>
#include <dirent.h>
#include <cctype>
#include <cstdarg>
#include <deque>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <adrenotools/driver.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <unwind.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <unistd.h>

#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <volk.h>

#include "libretro.h"

#define ALOG(...) __android_log_print(ANDROID_LOG_INFO, "ArmPlayXemu", __VA_ARGS__)

extern "C" {
// xemu / the port (ui/xemu.c, system/main)
void qemu_init(int argc, char **argv);
extern int (*qemu_main)(void);
void xemu_android_display_preinit(void);
void xemu_android_display_wait_ready(void);
void xemu_android_display_loop(void);
void xemu_android_set_qemu_thread_finished(bool finished);
void xemu_android_pause_emulation(void);
void xemu_android_resume_emulation(void);
void xemu_android_request_exit(void);
void xemu_android_set_display_mode_setting(int mode);
bool xemu_get_widescreen(void);
uint64_t nv2a_get_display_generation(void);
bool runstate_is_running(void);
// armplay_glue.c
void armplay_xemu_settings(const char *toml, const char *mcpx, const char *flash, const char *hdd, const char *eeprom,
                           const char *dvd, int surface_scale);
void armplay_xemu_settings_save(void);
extern const char *armplay_base_path;
uint64_t armplay_guest_pc(int kick);
void armplay_guest_regs(char *out, int len);
void qemu_thread_naming(bool enable);
// hw/xbox/mcpx/apu/apu.c (ArmPlay's patch): one stretch of sound, pulled the way a device's callback would
void armplay_apu_pull(uint8_t *buf, int bytes);
// android/app/src/main/cpp/xemu_snapshots_stub.c (ArmPlay's patch): xemu's own snapshot, saved into or loaded from the hard drive image
bool armplay_snapshot(int save, const char *name, char *error, int error_len);
}

namespace {

retro_environment_t env_cb;
retro_video_refresh_t video_cb;
retro_audio_sample_batch_t audio_batch_cb;
retro_input_poll_t input_poll_cb;
retro_input_state_t input_state_cb;
retro_hw_render_callback hw_render{};
retro_rumble_interface rumble_if{};

std::string system_dir, xemu_dir, status_path, status_note;

// The window xemu presents into: 4:3 at 960 lines (the frontend is told 16:9 when the game is widescreen)
constexpr uint32_t kW = 1280, kH = 960;
AImageReader *reader = nullptr;
ANativeWindow *window = nullptr;
std::mutex reader_mutex;

std::thread qemu_thread, display_thread, drain_thread;
std::atomic<bool> running{false}, drain_stop{false}, paused{false};
std::atomic<int64_t> last_run_ms{0};
bool widescreen = false;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------- input, rumble (called from xemu's threads)

std::atomic<uint16_t> pad_buttons[4];
std::atomic<int16_t> pad_axis[4][6];
std::atomic<uint16_t> rumble_l[4], rumble_r[4];
int num_players = 1;

// ---------------------------------------------------------------- status file for ArmPlay's Party log

uint64_t images_taken = 0, frames_drawn = 0, run_calls = 0;
std::mutex pending_load_mutex;
std::string pending_load;          // a state to load once the game is a few seconds in (see retro_unserialize)
int import_fails = 0;

// ---------------------------------------------------------------- where another thread is: a signal to it, which notes its stack

constexpr int kSampleSig = 44;          // (a real-time signal nothing else here uses: SIGRTMIN is 34 on Android, bionic keeps a few)
char sample_buf[1600];
std::atomic<int> sample_done{0};
struct SampleState { char *p; size_t left; int n; };
_Unwind_Reason_Code SampleOne(struct _Unwind_Context *ctx, void *arg) {
    auto *st = static_cast<SampleState *>(arg);
    const uintptr_t pc = _Unwind_GetIP(ctx);
    if (!pc || st->n >= 14 || st->left < 80) return _URC_END_OF_STACK;
    Dl_info info{};
    int w;
    if (dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_fname) {
        const char *lib = std::strrchr(info.dli_fname, '/'); lib = lib ? lib + 1 : info.dli_fname;
        w = std::snprintf(st->p, st->left, " %s+%lx%s%s", lib, (unsigned long)(pc - (uintptr_t)info.dli_fbase), info.dli_sname ? ":" : "", info.dli_sname ? info.dli_sname : "");
    } else {
        w = std::snprintf(st->p, st->left, " %p", (void *)pc);
    }
    if (w > 0 && (size_t)w < st->left) { st->p += w; st->left -= w; }
    st->n++;
    return _URC_NO_REASON;
}
void SampleHandler(int, siginfo_t *, void *) {
    SampleState st{sample_buf, sizeof(sample_buf), 0};
    sample_buf[0] = 0;
    _Unwind_Backtrace(SampleOne, &st);
    sample_done = 1;
}
std::string SampleThread(pid_t tid) {
    static bool installed = false;
    if (!installed) {
        struct sigaction sa{};
        sa.sa_sigaction = SampleHandler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(kSampleSig, &sa, nullptr);
        installed = true;
    }
    sample_done = 0;
    if (syscall(SYS_tgkill, getpid(), tid, kSampleSig) != 0) return "(no signal)";
    for (int i = 0; i < 100 && !sample_done.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return sample_done.load() ? std::string(sample_buf) : "(no answer)";
}
// the thread of this process with that name, or 0
pid_t ThreadNamed(const char *want) {
    pid_t found = 0;
    if (DIR *d = opendir("/proc/self/task")) {
        while (dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            char path[96], name[64] = {};
            std::snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
            if (FILE *f = std::fopen(path, "r")) { if (std::fgets(name, sizeof(name), f)) { name[std::strcspn(name, "\n")] = 0; if (std::strcmp(name, want) == 0) found = std::atoi(e->d_name); } std::fclose(f); }
        }
        closedir(d);
    }
    return found;
}

// xemu's own log (its Android log lines and what it prints): into <xemu>/log.txt, and the last lines into the status file
std::mutex log_mutex;
std::deque<std::string> log_tail;
std::vector<std::string> log_errors;          // the first lines that say something failed, kept for good
FILE *log_file = nullptr;
size_t log_bytes = 0;
void LogLine(const char *tag, const char *text) {
    std::lock_guard<std::mutex> lock(log_mutex);
    std::string line = std::string(tag ? tag : "") + ": " + text;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
    // the status keeps what says something: not the processor trace of the first blocks, nor the empty pieces of a split message
    const std::string body = std::string(text ? text : "");
    const bool keep = body.find("[CPU-") == std::string::npos && line.size() > std::string(tag ? tag : "").size() + 8;
    if (line.size() > 220) line.resize(220);
    if (keep) { log_tail.push_back(line); while (log_tail.size() > 14) log_tail.pop_front(); }
    if (keep && log_errors.size() < 10) {
        std::string low = line; for (auto &c : low) c = (char)std::tolower((unsigned char)c);
        for (const char *w : {"fail", "error", "invalid", "disabled", "missing", "cannot", "can't", "unable"})
            if (low.find(w) != std::string::npos) { log_errors.push_back(line); break; }
    }
    if (log_file && log_bytes < 4u * 1024 * 1024) { log_bytes += std::fprintf(log_file, "%s\n", line.c_str()); std::fflush(log_file); }
}

void WriteStatus(const char *note = nullptr) {
    if (status_path.empty()) return;
    FILE *f = std::fopen(status_path.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "window %ux%u, images taken %llu, drawn %llu, retro_run %llu, import failures %d, display generation %llu\n", kW, kH,
                 (unsigned long long)images_taken, (unsigned long long)frames_drawn, (unsigned long long)run_calls, import_fails,
                 (unsigned long long)(running ? nv2a_get_display_generation() : 0));
    std::fprintf(f, "%s, paused %d\n", widescreen ? "widescreen" : "4:3", paused ? 1 : 0);
    if (!status_note.empty()) std::fprintf(f, "%s\n", status_note.c_str());
    if (note) std::fprintf(f, "%s\n", note);
    if (FILE *pf = std::fopen((xemu_dir + "/props.txt").c_str(), "r")) {          // the test switches in use (ArmPlay's game menu)
        std::string all; char line[256];
        while (std::fgets(line, sizeof(line), pf)) { std::string l(line); while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back(); if (!l.empty()) all += " " + l; }
        std::fclose(pf);
        if (!all.empty()) std::fprintf(f, "test switches:%s\n", all.c_str());
    }
    // this process's threads: name, state (R running, S sleeping, D waiting on the system) and CPU time so far, the busiest first
    {
        struct T { std::string name; char st; long ticks; };
        std::vector<T> ts;
        if (DIR *d = opendir("/proc/self/task")) {
            while (dirent *e = readdir(d)) {
                if (e->d_name[0] == '.') continue;
                char path[96], buf[512] = {};
                std::snprintf(path, sizeof(path), "/proc/self/task/%s/stat", e->d_name);
                FILE *sf = std::fopen(path, "r");
                if (!sf) continue;
                const size_t n = std::fread(buf, 1, sizeof(buf) - 1, sf);
                std::fclose(sf);
                buf[n] = 0;
                char *l = std::strchr(buf, '('), *r = std::strrchr(buf, ')');
                if (!l || !r) continue;
                T t{std::string(l + 1, r), r[2], 0};
                long v[14] = {};
                std::sscanf(r + 4, "%ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld %ld", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12]);
                t.ticks = v[10] + v[11];          // utime + stime
                ts.push_back(t);
            }
            closedir(d);
        }
        std::sort(ts.begin(), ts.end(), [](const T &a, const T &b) { return a.ticks > b.ticks; });
        std::string line = "threads:";
        for (size_t i = 0; i < ts.size() && i < 10; i++) line += " [" + ts[i].name + " " + ts[i].st + " " + std::to_string(ts[i].ticks / 100) + "s]";
        std::fprintf(f, "%s\n", line.c_str());
        // where the busiest and the Xbox processor's threads are, twice each (the same places both times: stuck there)
        const bool stuck = nv2a_get_display_generation() == 0 && run_calls > 900;          // (nothing on the Xbox's screen after 15 s)
        if (stuck) for (const char *who : {"xemu display", "CPU 0/TCG"}) {
            if (pid_t tid = ThreadNamed(who)) {
                for (int k = 0; k < 2; k++) {
                    std::fprintf(f, "stack of %s:%s\n", who, SampleThread(tid).c_str());
                    std::this_thread::sleep_for(std::chrono::milliseconds(7));
                }
            } else {
                std::fprintf(f, "no thread named %s\n", who);
            }
        }
    }
    if (running) {
        // the Xbox processor's place, sampled a few times: one address over and over = stuck in a loop there
        char pcs[160] = {}; size_t o = 0;
        for (int i = 0; i < 6; i++) {
            armplay_guest_pc(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            o += std::snprintf(pcs + o, sizeof(pcs) - o, " %08llx", (unsigned long long)armplay_guest_pc(0));
        }
        std::fprintf(f, "Xbox running %d, processor at%s\n", runstate_is_running() ? 1 : 0, pcs);
        // its registers (once a minute is plenty: the lines are long)
        static int reg_turn = 0;
        if (nv2a_get_display_generation() == 0 && reg_turn++ % 4 == 0) {
            armplay_guest_pc(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            char regs[2048];
            armplay_guest_regs(regs, sizeof(regs));
            std::fprintf(f, "%s", regs);
        }
    }
    {
        std::lock_guard<std::mutex> lock(log_mutex);
        for (const auto &l : log_errors) std::fprintf(f, "log (problem): %s\n", l.c_str());
        for (const auto &l : log_tail) std::fprintf(f, "log: %s\n", l.c_str());
    }
    std::fclose(f);
}

// ---------------------------------------------------------------- a crash: where it was, into <xemu>/crash.txt for ArmPlay's Party log

char crash_path[512];
struct sigaction old_actions[NSIG];
std::atomic<bool> crash_written{false};

struct UnwindState { int n; int fd; };
_Unwind_Reason_Code UnwindOne(struct _Unwind_Context *ctx, void *arg) {
    auto *st = static_cast<UnwindState *>(arg);
    const uintptr_t pc = _Unwind_GetIP(ctx);
    if (!pc || st->n >= 28) return _URC_END_OF_STACK;
    Dl_info info{};
    char line[400];
    if (dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_fname) {
        const char *lib = std::strrchr(info.dli_fname, '/'); lib = lib ? lib + 1 : info.dli_fname;
        std::snprintf(line, sizeof(line), "  #%02d %s+0x%lx %s\n", st->n, lib, (unsigned long)(pc - (uintptr_t)info.dli_fbase),
                      info.dli_sname ? info.dli_sname : "");
    } else {
        std::snprintf(line, sizeof(line), "  #%02d %p\n", st->n, (void *)pc);
    }
    write(st->fd, line, std::strlen(line));
    st->n++;
    return _URC_NO_REASON;
}

void Where(int fd, const char *what, uintptr_t pc) {
    Dl_info info{};
    char line[400];
    if (pc && dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_fname) {
        const char *lib = std::strrchr(info.dli_fname, '/'); lib = lib ? lib + 1 : info.dli_fname;
        std::snprintf(line, sizeof(line), "%s %s+0x%lx %s\n", what, lib, (unsigned long)(pc - (uintptr_t)info.dli_fbase), info.dli_sname ? info.dli_sname : "");
    } else {
        std::snprintf(line, sizeof(line), "%s %p\n", what, (void *)pc);
    }
    write(fd, line, std::strlen(line));
}

void CrashHandler(int sig, siginfo_t *si, void *ucv) {
    // a fault in the Xbox's translated code (in no library) is xemu's fast memory at work, handled by its own handler next:
    // not a crash (they were reported as crashes when leaving a game)
    bool in_jit = false;
#if defined(__aarch64__)
    if ((sig == SIGSEGV || sig == SIGBUS) && ucv) {
        Dl_info info{};
        in_jit = !dladdr(reinterpret_cast<void *>(static_cast<ucontext_t *>(ucv)->uc_mcontext.pc), &info);
    }
#endif
    if (!in_jit && !crash_written.exchange(true) && crash_path[0]) {
        const int fd = open(crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            char name[32] = {};
            prctl(PR_GET_NAME, name);
            char line[200];
            std::snprintf(line, sizeof(line), "crash: signal %d (code %d), address %p, thread %s\n", sig, si ? si->si_code : 0,
                          si ? si->si_addr : nullptr, name);
            write(fd, line, std::strlen(line));
#if defined(__aarch64__)
            if (auto *uc = static_cast<ucontext_t *>(ucv)) {
                Where(fd, "at", uc->uc_mcontext.pc);
                Where(fd, "called from", uc->uc_mcontext.regs[30]);
            }
#endif
            UnwindState st{0, fd};
            _Unwind_Backtrace(UnwindOne, &st);
            close(fd);
        }
    }
    // then what was there before (QEMU's own handler, or Android's crash report)
    const struct sigaction &old = old_actions[sig];
    if ((old.sa_flags & SA_SIGINFO) && old.sa_sigaction) { old.sa_sigaction(sig, si, ucv); return; }
    if (old.sa_handler != SIG_IGN && old.sa_handler != SIG_DFL && old.sa_handler) { old.sa_handler(sig); return; }
    sigaction(sig, &old, nullptr);          // the default: the fault happens again and ends the process as before
}

void InstallCrashHandler() {
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE}) {
        struct sigaction cur{};
        sigaction(sig, nullptr, &cur);
        if ((cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == CrashHandler) continue;
        struct sigaction sa{};
        sa.sa_sigaction = CrashHandler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(sig, &sa, &old_actions[sig]);
    }
}

// ---------------------------------------------------------------- GLES: the newest frame from the image reader

GLuint prog = 0, vbo = 0, vao = 0, tex = 0;
EGLImageKHR egl_image = EGL_NO_IMAGE_KHR;
AImage *held = nullptr;
PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC pGetNativeClientBuffer = nullptr;
PFNEGLCREATEIMAGEKHRPROC pCreateImage = nullptr;
PFNEGLDESTROYIMAGEKHRPROC pDestroyImage = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pImageTargetTexture = nullptr;

const char *kVs = R"(#version 300 es
layout(location = 0) in vec2 pos;
out vec2 uv;
void main() {
    uv = vec2((pos.x + 1.0) * 0.5, (1.0 - pos.y) * 0.5);
    gl_Position = vec4(pos, 0.0, 1.0);
})";
const char *kFs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
uniform samplerExternalOES img;
in vec2 uv;
out vec4 color;
void main() { color = vec4(texture(img, uv).rgb, 1.0); })";

GLuint Compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    return s;
}

void ContextReset() {
    pGetNativeClientBuffer = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    pCreateImage = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    pDestroyImage = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    pImageTargetTexture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    prog = glCreateProgram();
    GLuint vs = Compile(GL_VERTEX_SHADER, kVs), fs = Compile(GL_FRAGMENT_SHADER, kFs);
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glGenBuffers(1, &vbo);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);          // (the frontend draws from its own memory: nothing of ours may stay bound)
    glGenTextures(1, &tex);
}

void DropImage() {
    if (egl_image != EGL_NO_IMAGE_KHR && pDestroyImage) pDestroyImage(eglGetCurrentDisplay(), egl_image);
    egl_image = EGL_NO_IMAGE_KHR;
    if (held) { AImage_delete(held); held = nullptr; }
}

void ContextDestroy() {
    DropImage();
    if (tex) glDeleteTextures(1, &tex);
    if (vbo) glDeleteBuffers(1, &vbo);
    if (vao) glDeleteVertexArrays(1, &vao);
    if (prog) glDeleteProgram(prog);
    tex = vbo = vao = prog = 0;
}

void TakeNewestFrame() {
    if (!reader || !pGetNativeClientBuffer || !pCreateImage || !pImageTargetTexture) return;
    AImage *img = nullptr;
    std::scoped_lock lock(reader_mutex);
    if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;
    AHardwareBuffer *ahb = nullptr;
    if (AImage_getHardwareBuffer(img, &ahb) != AMEDIA_OK || !ahb) { AImage_delete(img); return; }
    images_taken++;
    const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR image = pCreateImage(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, pGetNativeClientBuffer(ahb), attrs);
    if (image == EGL_NO_IMAGE_KHR) { import_fails++; AImage_delete(img); return; }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    pImageTargetTexture(GL_TEXTURE_EXTERNAL_OES, image);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    DropImage();
    egl_image = image;
    held = img;
}

void Present() {
    TakeNewestFrame();
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(hw_render.get_current_framebuffer()));
    glViewport(0, 0, kW, kH);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (held && prog) {
        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        glUniform1i(glGetUniformLocation(prog, "img"), 0);
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        glUseProgram(0);
        frames_drawn++;
    }
    video_cb(RETRO_HW_FRAME_BUFFER_VALID, kW, kH, 0);
}

// While retro_run isn't coming (pause menu, closing) xemu's frames are taken and given straight back, so its display thread
// never waits for a free buffer
std::mutex pause_mutex;

void DrainLoop() {
    pthread_setname_np(pthread_self(), "xemu drain");
    while (!drain_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
        if (NowMs() - last_run_ms.load() < 100) continue;
        std::scoped_lock lock(reader_mutex);
        if (!reader) continue;
        AImage *img = nullptr;
        while (AImageReader_acquireNextImage(reader, &img) == AMEDIA_OK && img) { AImage_delete(img); img = nullptr; }
        // and the console pauses (resumed by the next retro_run)
        if (running && NowMs() - last_run_ms.load() > 300) {
            std::lock_guard<std::mutex> pl(pause_mutex);          // (with retro_run's resume: a resume in between left the Xbox stopped for good)
            if (!paused && NowMs() - last_run_ms.load() > 300) { xemu_android_pause_emulation(); paused = true; }
        }
    }
}

const char *GetVar(const char *key) {
    retro_variable v{key, nullptr};
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value) return v.value;
    return nullptr;
}

// The Xbox's files in <system>/xemu, told apart by size and type whatever they are called
struct XboxFiles { std::string mcpx, flash, hdd; };
XboxFiles FindFiles() {
    XboxFiles f;
    std::error_code ec;
    for (const auto &e : std::filesystem::directory_iterator(xemu_dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        const auto size = e.file_size(ec);
        std::string ext = e.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (size == 512 && f.mcpx.empty()) f.mcpx = e.path().string();
        else if ((size == 256 * 1024 || size == 1024 * 1024) && f.flash.empty()) f.flash = e.path().string();
        else if ((ext == ".qcow2" || ext == ".img") && f.hdd.empty()) f.hdd = e.path().string();
    }
    return f;
}

} // namespace

// ---------------------------------------------------------------- called by xemu (the port's hooks, ArmPlay's patch)

extern "C" {

int armplay_input_players(void) { return num_players; }

void armplay_input_fill(int port, uint16_t *buttons, int16_t *axis) {
    if (port < 0 || port > 3) return;
    *buttons = pad_buttons[port];
    for (int i = 0; i < 6; i++) axis[i] = pad_axis[port][i];
}

void armplay_rumble(int port, uint16_t l, uint16_t r) {
    if (port < 0 || port > 3) return;
    rumble_l[port] = l;
    rumble_r[port] = r;
}

bool armplay_vulkan_create_surface(VkInstance instance, VkSurfaceKHR *surface) {
    if (!window || !surface) return false;
    auto create = (PFN_vkCreateAndroidSurfaceKHR)vkGetInstanceProcAddr(instance, "vkCreateAndroidSurfaceKHR");
    if (!create) return false;
    VkAndroidSurfaceCreateInfoKHR ci{};
    ci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    ci.window = window;
    return create(instance, &ci, nullptr, surface) == VK_SUCCESS;
}

void armplay_vulkan_drawable_size(int *w, int *h) {
    if (w) *w = int(kW);
    if (h) *h = int(kH);
}

// The port's own hooks that its app (xemu_android.cpp, not built here) provides
bool xemu_android_is_debug_logging_enabled(void) { return false; }
bool nv2a_android_copy_readback(uint8_t **, size_t *, int *, int *) { return false; }
// A custom graphics driver (Turnip, from ArmPlay's driver setting), loaded with libadrenotools as the port's app does
void *custom_vulkan = nullptr;
PFN_vkGetInstanceProcAddr xemu_android_get_vk_proc_addr(void) {
    return custom_vulkan ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(custom_vulkan, "vkGetInstanceProcAddr")) : nullptr;
}
bool xemu_android_vulkan_custom_driver_zip_loaded(void) { return custom_vulkan != nullptr; }
int xemu_android_dvd_fd_is_readonly(void) { return 1; }
void xemu_android_persist_tb_cache(void) {}
bool xemu_android_lightgun_get(float *, float *, bool *) { return false; }
bool xemu_android_remap_get(int *) { return false; }

// ---------------------------------------------------------------- libretro

RETRO_API unsigned retro_api_version() { return RETRO_API_VERSION; }

RETRO_API void retro_set_environment(retro_environment_t cb) {
    env_cb = cb;
    static const retro_variable vars[] = {
        {"xemu_resolution", "Resolution; 1x|2x|3x"},
        {"xemu_players", "Players; 1|2|3|4"},
        {nullptr, nullptr},
    };
    cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void *)vars);
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_get_system_info(retro_system_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->library_name = "xemu";
    info->library_version = "armplay";
    info->valid_extensions = "iso|xiso";
    info->need_fullpath = true;
    info->block_extract = true;
}

RETRO_API void retro_get_system_av_info(retro_system_av_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->geometry.base_width = kW;
    info->geometry.base_height = kH;
    info->geometry.max_width = kW;
    info->geometry.max_height = kH;
    info->geometry.aspect_ratio = widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    info->timing.fps = 60.0;
    info->timing.sample_rate = 48000.0;
}

RETRO_API void retro_init() {
    const char *dir = nullptr;
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir) system_dir = dir;
    xemu_dir = (std::filesystem::path(system_dir) / "xemu").string();
    std::error_code ec;
    std::filesystem::create_directories(xemu_dir, ec);
    status_path = (std::filesystem::path(xemu_dir) / "armplay.txt").string();
    std::snprintf(crash_path, sizeof(crash_path), "%s/crash.txt", xemu_dir.c_str());
}

RETRO_API void retro_deinit() {}

RETRO_API bool retro_load_game(const retro_game_info *game) {
    if (!game || !game->path) return false;
    InstallCrashHandler();
    if (!log_file) {
        log_file = std::fopen((xemu_dir + "/log.txt").c_str(), "w");
        if (log_file) {          // what xemu prints goes there too
            dup2(fileno(log_file), 2);
            setvbuf(stderr, nullptr, _IOLBF, 0);
        }
    }
    WriteStatus("loading: looking for the Xbox files");
    const XboxFiles files = FindFiles();
    if (files.mcpx.empty() || files.flash.empty() || files.hdd.empty()) {
        WriteStatus(("missing in " + xemu_dir + ":" + (files.mcpx.empty() ? " MCPX boot ROM (512 bytes)" : "") +
                     (files.flash.empty() ? " BIOS (256 KB or 1 MB)" : "") + (files.hdd.empty() ? " hard drive image (.qcow2)" : "")).c_str());
        return false;
    }
    const char *res = GetVar("xemu_resolution");
    const int scale = res ? std::max(1, std::atoi(res)) : 1;
    const char *np = GetVar("xemu_players");
    num_players = np ? std::clamp(std::atoi(np), 1, 4) : 1;

    hw_render.context_type = RETRO_HW_CONTEXT_OPENGLES3;
    hw_render.version_major = 3;
    hw_render.context_reset = ContextReset;
    hw_render.context_destroy = ContextDestroy;
    hw_render.bottom_left_origin = true;
    if (!env_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render)) return false;
    env_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble_if);

    if (AImageReader_newWithUsage(kW, kH, AIMAGE_FORMAT_RGBA_8888,
                                  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT, 4, &reader) != AMEDIA_OK)
        return false;
    AImageReader_getWindow(reader, &window);

    WriteStatus("loading: settings");
    static std::string base = xemu_dir + "/";
    armplay_base_path = base.c_str();
    const std::string eeprom = (std::filesystem::path(xemu_dir) / "eeprom.bin").string();
    armplay_xemu_settings((std::filesystem::path(xemu_dir) / "xemu.toml").string().c_str(), files.mcpx.c_str(), files.flash.c_str(),
                          files.hdd.c_str(), eeprom.c_str(), game->path, scale);
    xemu_android_set_display_mode_setting(0);          // (stretched to the window: ArmPlay keeps the shape)
    status_note = "files: " + files.mcpx + " | " + files.flash + " | " + files.hdd;

    // The same order as the port's app: the display first, then QEMU on its own thread, then the display loop on another
    // the graphics driver: a custom one from ArmPlay's setting, its hook libraries beside this core (they come in its zip)
    std::string driver_note = "driver: the phone's own";
    if (const char *d = GetVar("xemu_gpu_driver"); d && *d && std::filesystem::exists(d) && !custom_vulkan) {
        Dl_info info{};
        dladdr(reinterpret_cast<void *>(&retro_load_game), &info);
        const std::string hook_dir = info.dli_fname ? std::filesystem::path(info.dli_fname).parent_path().string() + "/" : "";
        const std::filesystem::path dp(d);
        const std::string ddir = dp.parent_path().string() + "/", dname = dp.filename().string();
        custom_vulkan = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr, hook_dir.c_str(), ddir.c_str(), dname.c_str(), nullptr, nullptr);
        driver_note = custom_vulkan ? "driver: " + dname : "driver: " + dname + " didn't load, the phone's own";
        // a driver that loads but can't start Vulkan on this phone (built for another Adreno, or a newer system) made xemu end
        // at once: tried here first, and the phone's own is used instead
        if (custom_vulkan) {
            auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(custom_vulkan, "vkGetInstanceProcAddr"));
            auto create = gipa ? reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance")) : nullptr;
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            ci.pApplicationInfo = &app;
            VkInstance inst = VK_NULL_HANDLE;
            VkResult vr = create ? create(&ci, nullptr, &inst) : VK_ERROR_INITIALIZATION_FAILED;
            uint32_t gpus = 0;
            if (vr == VK_SUCCESS) {
                auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
                if (enumerate) enumerate(inst, &gpus, nullptr);
                auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
                if (destroy) destroy(inst, nullptr);
            }
            if (vr != VK_SUCCESS || gpus == 0) {
                custom_vulkan = nullptr;          // (left loaded: unloading a driver half way is worse)
                driver_note = "driver: " + dname + " can't start Vulkan on this phone (" + std::to_string(int(vr)) + ", " + std::to_string(gpus) + " GPUs), the phone's own instead";
            }
        }
    }
    status_note += "\n" + driver_note;
    WriteStatus("loading: display");
    xemu_android_display_preinit();
    WriteStatus("loading: starting QEMU");
    running = true;
    qemu_thread = std::thread([] {
        // the processor settings the port's app passes (its "TCG tuning": several threads, a 256 MB code cache; 128 MB on a 4 GB phone)
        static char arg0[] = "xemu", arg1[] = "-accel";
        static char arg2[64];
        {
            const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
            const unsigned long long mem = (pages > 0 && page > 0) ? (unsigned long long)pages * (unsigned long long)page : 0;
            std::snprintf(arg2, sizeof(arg2), "tcg,thread=multi,tb-size=%d", mem && mem <= 4ULL * 1024 * 1024 * 1024 ? 128 : 256);
        }
        static char *argv[] = {arg0, arg1, arg2, nullptr};
        pthread_setname_np(pthread_self(), "xemu main");
        qemu_thread_naming(true);          // (QEMU's own threads by name, "CPU 0/TCG" and so on: they all said "GLThread")
        xemu_android_set_qemu_thread_finished(false);
        qemu_init(3, argv);
        InstallCrashHandler();          // (again: QEMU may have put its own in; it runs after ours)
        WriteStatus("running: QEMU set up");
        const int rc = qemu_main ? qemu_main() : 1;
        ALOG("qemu_main returned %d", rc);
        xemu_android_set_qemu_thread_finished(true);
    });
    display_thread = std::thread([] {
        pthread_setname_np(pthread_self(), "xemu display");
        xemu_android_display_wait_ready();
        xemu_android_display_loop();
    });
    last_run_ms = NowMs();
    drain_stop = false;
    drain_thread = std::thread(DrainLoop);
    WriteStatus("started");
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info *, size_t) { return false; }

RETRO_API void retro_unload_game() {
    WriteStatus("closing");
    armplay_xemu_settings_save();
    xemu_android_request_exit();
    // QEMU can't be started twice in one process, and its threads don't all come back: like the port's own app, the game's
    // process ends here, once the hard drive is written out (the request above flushes it)
    for (int i = 0; i < 40 && running; i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    _exit(0);
}

RETRO_API void retro_run() {
    last_run_ms = NowMs();
    run_calls++;
    if (run_calls >= 240) {          // a state asked for right at the start (see retro_unserialize): loaded now, beside the game
        std::string name;
        { std::lock_guard<std::mutex> lock(pending_load_mutex); name.swap(pending_load); }
        if (!name.empty()) std::thread([name] {
            char err[256] = {};
            if (!armplay_snapshot(0, name.c_str(), err, sizeof(err))) WriteStatus(("load state failed: " + std::string(err)).c_str());
        }).detach();
    }
    if (paused.load()) {
        std::lock_guard<std::mutex> pl(pause_mutex);
        if (paused.exchange(false)) xemu_android_resume_emulation();
    }
    if (input_poll_cb) input_poll_cb();

    // Controllers: the frontend's ports 0-3 as the Xbox's four controller ports
    static const struct { unsigned retro; uint16_t mask; } kMap[] = {
        {RETRO_DEVICE_ID_JOYPAD_B, 1 << 0},  {RETRO_DEVICE_ID_JOYPAD_A, 1 << 1},  {RETRO_DEVICE_ID_JOYPAD_Y, 1 << 2},
        {RETRO_DEVICE_ID_JOYPAD_X, 1 << 3},  {RETRO_DEVICE_ID_JOYPAD_LEFT, 1 << 4}, {RETRO_DEVICE_ID_JOYPAD_UP, 1 << 5},
        {RETRO_DEVICE_ID_JOYPAD_RIGHT, 1 << 6}, {RETRO_DEVICE_ID_JOYPAD_DOWN, 1 << 7}, {RETRO_DEVICE_ID_JOYPAD_SELECT, 1 << 8},
        {RETRO_DEVICE_ID_JOYPAD_START, 1 << 9}, {RETRO_DEVICE_ID_JOYPAD_L, 1 << 10}, {RETRO_DEVICE_ID_JOYPAD_R, 1 << 11},
        {RETRO_DEVICE_ID_JOYPAD_L3, 1 << 12}, {RETRO_DEVICE_ID_JOYPAD_R3, 1 << 13},
    };
    for (int p = 0; p < num_players && input_state_cb; p++) {
        uint16_t b = 0;
        for (const auto &m : kMap)
            if (input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, m.retro)) b |= m.mask;
        pad_buttons[p] = b;
        auto analog = [&](unsigned idx, unsigned id) { return int(input_state_cb(p, RETRO_DEVICE_ANALOG, idx, id)); };
        pad_axis[p][0] = input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2) ? 32767 : 0;
        pad_axis[p][1] = input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2) ? 32767 : 0;
        pad_axis[p][2] = int16_t(analog(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X));
        pad_axis[p][3] = int16_t(-1 - analog(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y));
        pad_axis[p][4] = int16_t(analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X));
        pad_axis[p][5] = int16_t(-1 - analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y));
        if (rumble_if.set_rumble_state) {
            rumble_if.set_rumble_state(p, RETRO_RUMBLE_STRONG, rumble_l[p]);
            rumble_if.set_rumble_state(p, RETRO_RUMBLE_WEAK, rumble_r[p]);
        }
    }

    // The picture's shape follows the game (widescreen or 4:3)
    const bool ws = running && xemu_get_widescreen();
    if (ws != widescreen) {
        widescreen = ws;
        retro_game_geometry g{kW, kH, kW, kH, ws ? 16.0f / 9.0f : 4.0f / 3.0f};
        env_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &g);
    }

    Present();

    // Sound: one frame's worth from the APU (48000 / 60 stereo frames)
    if (audio_batch_cb) {
        static int16_t sound[800 * 2];
        armplay_apu_pull(reinterpret_cast<uint8_t *>(sound), sizeof(sound));
        audio_batch_cb(sound, 800);
    }
    if (run_calls % 300 == 0) WriteStatus();
}

RETRO_API void retro_reset() {}
RETRO_API void retro_set_controller_port_device(unsigned, unsigned) {}
// Save states are xemu's snapshots, kept inside the hard drive image under a name: the state the frontend keeps is that name.
// ArmPlay says which slot it is saving to in <xemu>/slot.txt just before (so each slot has one snapshot, replaced when saved
// again); any other save (where you left off) is "resume"
constexpr size_t kStateSize = 64;
constexpr char kStateMagic[8] = {'X', 'E', 'M', 'U', 'S', 'N', 'A', 'P'};

RETRO_API size_t retro_serialize_size() { return running ? kStateSize : 0; }

RETRO_API bool retro_serialize(void *data, size_t size) {
    if (!running || size < kStateSize) return false;
    std::string slot = "resume";
    const auto slot_file = std::filesystem::path(xemu_dir) / "slot.txt";
    std::error_code ec;
    if (std::filesystem::exists(slot_file, ec)) {
        const auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(slot_file, ec);
        if (age < std::chrono::seconds(10)) {
            if (FILE *f = std::fopen(slot_file.string().c_str(), "r")) {
                char buf[24] = {};
                if (std::fgets(buf, sizeof(buf), f)) slot = std::string(buf).substr(0, std::string(buf).find_first_of("\r\n"));
                std::fclose(f);
            }
            std::filesystem::remove(slot_file, ec);
        }
    }
    const std::string name = "armplay-" + slot;
    char err[256] = {};
    if (!armplay_snapshot(1, name.c_str(), err, sizeof(err))) {
        WriteStatus(("save state failed: " + std::string(err)).c_str());
        return false;
    }
    std::memset(data, 0, kStateSize);
    std::memcpy(data, kStateMagic, sizeof(kStateMagic));
    std::strncpy(static_cast<char *>(data) + 8, name.c_str(), kStateSize - 9);
    return true;
}

RETRO_API bool retro_unserialize(const void *data, size_t size) {
    if (!running || size < kStateSize || std::memcmp(data, kStateMagic, sizeof(kStateMagic)) != 0) return false;
    char name[kStateSize] = {};
    std::strncpy(name, static_cast<const char *>(data) + 8, kStateSize - 9);
    // right as the game starts (where you left off), the Xbox isn't far enough along to load into: it waited there with the game
    // screen frozen. Loaded a few seconds in instead, beside the game (the screen keeps going while xemu loads)
    if (run_calls < 240) {
        std::lock_guard<std::mutex> lock(pending_load_mutex);
        pending_load = name;
        return true;
    }
    char err[256] = {};
    if (!armplay_snapshot(0, name, err, sizeof(err))) {
        WriteStatus(("load state failed: " + std::string(err)).c_str());
        return false;
    }
    return true;
}
RETRO_API void retro_cheat_reset() {}
RETRO_API void retro_cheat_set(unsigned, bool, const char *) {}
RETRO_API unsigned retro_get_region() { return RETRO_REGION_NTSC; }
RETRO_API void *retro_get_memory_data(unsigned) { return nullptr; }
RETRO_API size_t retro_get_memory_size(unsigned) { return 0; }

} // extern "C"

// xemu's Android log lines: kept (see LogLine) and passed on to Android's log. This core's own definition: with -Bsymbolic the
// calls inside it come here first
extern "C" int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    LogLine(tag, buf);
    return __android_log_write(prio, tag, buf);
}
extern "C" int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int r = __android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}

// xemu's switches that the port reads from Android system properties ("debug.xemu.…", set with adb): here they can come from
// <xemu>/props.txt too ("debug.xemu.tcg.fastmem=0", one a line; ArmPlay writes it from the game menu). This core's own
// definition: the calls inside it come here first (-Bsymbolic)
extern "C" int __system_property_get(const char *name, char *value) {
    static std::mutex m;
    static std::vector<std::pair<std::string, std::string>> props;
    static int64_t read_at = -1;
    {
        std::lock_guard<std::mutex> lock(m);
        if (read_at < 0 || NowMs() - read_at > 2000) {
            read_at = NowMs();
            props.clear();
            if (FILE *f = std::fopen((xemu_dir + "/props.txt").c_str(), "r")) {
                char line[256];
                while (std::fgets(line, sizeof(line), f)) {
                    std::string l(line);
                    while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
                    const size_t eq = l.find('=');
                    if (eq != std::string::npos && eq > 0) props.emplace_back(l.substr(0, eq), l.substr(eq + 1));
                }
                std::fclose(f);
            }
        }
        if (name) for (const auto &kv : props) if (kv.first == name) {
            const size_t n = std::min<size_t>(kv.second.size(), PROP_VALUE_MAX - 1);
            std::memcpy(value, kv.second.data(), n);
            value[n] = 0;
            return int(n);
        }
    }
    using Fn = int (*)(const char *, char *);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "__system_property_get"));
    if (real) return real(name, value);
    if (value) value[0] = 0;
    return 0;
}
