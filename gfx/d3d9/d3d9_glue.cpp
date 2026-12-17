/*
 * d3d9_glue.cpp - connects the D3D9 guest COM bridge (d3d9_bridge.cpp, DXVK native) to the
 * recompiled game: d3d9.dll!Direct3DCreate9 and one runtime shim per (interface, method)
 * that the guest vtables point at. A guest `call [vtbl+N]` lands in thunk<K,M>, which reads
 * the stdcall frame from the guest stack and pops it after the bridge returns.
 */
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <utility>
#include <string>
#include <array>
#include <map>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#ifdef __ANDROID__
#include <dlfcn.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include "d3d9_bridge.h"
extern "C" {
#include "tmrt.h"
}

static constexpr uint32_t kMethodBase = 0x7e000000u;
static constexpr uint32_t kKinds = 16, kMaxMethods = 119;
static constexpr uint32_t kSizes[kKinds] = {0, 17, 119, 22, 22, 17, 14, 14, 5, 5, 5, 6, 8, 10, 22, 11};
static const char* const kKindNames[kKinds] = {"?", "IDirect3D9", "IDirect3DDevice9", "IDirect3DTexture9",
    "IDirect3DCubeTexture9", "IDirect3DSurface9", "IDirect3DVertexBuffer9", "IDirect3DIndexBuffer9",
    "IDirect3DVertexShader9", "IDirect3DPixelShader9", "IDirect3DVertexDeclaration9", "IDirect3DStateBlock9",
    "IDirect3DQuery9", "IDirect3DSwapChain9", "IDirect3DVolumeTexture9", "IDirect3DVolume9"};

extern "C" void acBridgeLockStats(uint64_t* ns, uint64_t* bytesIn, uint64_t* bytesOut, uint32_t* locks, uint32_t* shadowLocks);
extern "C" int acBridgeLog(int priority, const char* tag, const char* format, ...) {
    char line[1024];
    va_list ap; va_start(ap, format); vsnprintf(line, sizeof line, format, ap); va_end(ap);
    tm_log(priority >= 6 ? TM_LOG_ERR : priority == 5 ? TM_LOG_WARN : TM_LOG_INFO, "[%s] %s", tag, line);
    return 0;
}

/* Frame pacing and pause around Present (device method 17, swap chain method 3). */
static std::atomic<uint32_t> g_presents{0};
static std::atomic<int> g_max_fps{0};
static std::mutex g_pause_mu;
static std::condition_variable g_pause_cv;
static bool g_paused = false;
/* Frame timing (every 5 s, AC_FRAME_LOG=0 turns it off): frames, time from the end of one Present
 * to the start of the next (the game's CPU work + all other D3D calls) and time inside Present
 * (DXVK submission + waiting for a swap-chain image / vsync). */
static uint64_t ft_now() { return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static uint64_t ft_prev_end, ft_start, ft_cpu, ft_present, ft_win_start; static uint32_t ft_frames;
#ifdef __ANDROID__
/* Android ADPF (APerformanceHintManager, API 31+, resolved via dlsym so API 29 stays supported):
 * tells the SoC PowerHAL our frame budget (16.67 ms at 60 fps) and actual CPU work time per frame
 * so the governor boosts the Prime cluster instead of sitting at a low power cap. */
static void adpf_report(uint64_t work_ns, int target_fps) {
    struct APerformanceHintManager;
    struct APerformanceHintSession;
    using get_mgr_fn = APerformanceHintManager* (*)();
    using create_fn  = APerformanceHintSession* (*)(APerformanceHintManager*, const int32_t*, size_t, int64_t);
    using target_fn  = int (*)(APerformanceHintSession*, int64_t);
    using report_fn  = int (*)(APerformanceHintSession*, int64_t);
    static int init = 0;
    static APerformanceHintSession* sess = nullptr;
    static target_fn fn_target = nullptr;
    static report_fn fn_report = nullptr;
    static int64_t cur_target = 0;
    int64_t want = (target_fps > 0 && target_fps < 60) ? (1000000000ll / target_fps) : 16666666ll;
    if (!init) {
        init = 1;
        auto get_mgr = reinterpret_cast<get_mgr_fn>(dlsym(RTLD_DEFAULT, "APerformanceHint_getManager"));
        auto create  = reinterpret_cast<create_fn>(dlsym(RTLD_DEFAULT, "APerformanceHint_createSession"));
        fn_target    = reinterpret_cast<target_fn>(dlsym(RTLD_DEFAULT, "APerformanceHint_updateTargetWorkDuration"));
        fn_report    = reinterpret_cast<report_fn>(dlsym(RTLD_DEFAULT, "APerformanceHint_reportActualWorkDuration"));
        if (get_mgr && create && fn_report) {
            if (auto* mgr = get_mgr()) {
                int32_t tid = static_cast<int32_t>(syscall(SYS_gettid));
                sess = create(mgr, &tid, 1, want);
                cur_target = want;
                TM_INFO("ADPF performance hint session %s (tid %d, target %.2f ms)", sess ? "active" : "unavailable", tid, want / 1e6);
            }
        }
    }
    if (!sess) return;
    if (fn_target && want != cur_target) { fn_target(sess, want); cur_target = want; }
    if (work_ns > 0 && work_ns < 500000000ull) fn_report(sess, static_cast<int64_t>(work_ns));
}
#endif
static void before_present() {
    ft_start = ft_now();
    std::unique_lock<std::mutex> lk(g_pause_mu);
    if (!g_paused) return;
    TM_BLOCKING_BEGIN();
    g_pause_cv.wait(lk, [] { return !g_paused; });
    lk.unlock();
    TM_BLOCKING_END();
}
static void after_present() {
    g_presents.fetch_add(1, std::memory_order_relaxed);
    uint64_t last_cpu_ns = 0;
    {
        static int on = -1; if (on < 0) { const char* e = getenv("AC_FRAME_LOG"); on = !(e && *e == '0'); }
        uint64_t end = ft_now();
        if (ft_prev_end) {
            last_cpu_ns = (ft_start > ft_prev_end) ? (ft_start - ft_prev_end) : 0;
            ft_cpu += last_cpu_ns; ft_present += end - ft_start; ft_frames++;
        }
        if (!ft_win_start) {
            ft_win_start = end;
            if (on) tm_measure_machine_wait();
        }
        if (on && end - ft_win_start >= 5000000000ull && ft_frames) {
            double s = (end - ft_win_start) / 1e9;
            TM_INFO("frames: %.1f fps, game+D3D %.1f ms, Present %.1f ms per frame, including %.1f ms machine lock wait",
                    ft_frames / s, ft_cpu / 1e6 / ft_frames, ft_present / 1e6 / ft_frames,
                    tm_diag_take(0) / 1e6 / ft_frames);
            uint64_t lns, lin, lout; uint32_t lk, lsh;
            acBridgeLockStats(&lns, &lin, &lout, &lk, &lsh);
            TM_INFO("buffer locks: %.0f per frame (%.0f shadowed), copied in %.1f KB, out %.1f KB, %.2f ms per frame", double(lk) / ft_frames,
                    double(lsh) / ft_frames, lin / 1024.0 / ft_frames, lout / 1024.0 / ft_frames, lns / 1e6 / ft_frames);
            uint64_t machine_wait_ns = 0, machine_hold_ns = 0;
            uint32_t machine_waits = 0, machine_holds = 0;
            tm_machine_stats_take(&machine_wait_ns, &machine_hold_ns, &machine_waits, &machine_holds);
            TM_INFO("machine lock: waits=%u avg_wait=%.2f ms holds=%u avg_hold=%.2f ms (all guest threads, 5 s)",
                    machine_waits, machine_waits ? machine_wait_ns / 1e6 / machine_waits : 0.0,
                    machine_holds, machine_holds ? machine_hold_ns / 1e6 / machine_holds : 0.0);
            ft_cpu = ft_present = 0; ft_frames = 0; ft_win_start = end;
        }
        ft_prev_end = end;
    }
    static int fps = -1;
    if (fps < 0) { const char* e = getenv("TM_MAX_FPS"); fps = e ? atoi(e) : 0; if (g_max_fps.load() <= 0) g_max_fps = fps; }
    int limit = g_max_fps.load(std::memory_order_relaxed);
#ifdef __ANDROID__
    if (last_cpu_ns > 0) adpf_report(last_cpu_ns, limit);
#endif
    static int vsync = -1; if (vsync < 0) { const char* e = getenv("AC_VSYNC"); vsync = e && *e == '1'; }
    if (limit <= 0 || (vsync && limit >= 60)) { tm_machine_yield(); return; }  /* vsync paces 60 fps itself; 30 fps adds the limiter */
    using clk = std::chrono::steady_clock;
    static clk::time_point next = clk::now();
    auto period = std::chrono::nanoseconds(1000000000ll / limit);
    auto now = clk::now();
    next += period;
    if (next < now - period) next = now;          /* far behind: do not try to catch up */
    if (next > now) { TM_BLOCKING_BEGIN(); std::this_thread::sleep_until(next); TM_BLOCKING_END(); }
    else tm_machine_yield();
}
extern "C" uint32_t tm_gfx_present_count(void) { return g_presents.load(); }
extern "C" void tm_gfx_set_max_fps(int fps) { g_max_fps = fps; }
extern "C" void tm_wsi_pause(int paused, int wait_ms) {
    (void)wait_ms;
    { std::lock_guard<std::mutex> lk(g_pause_mu); g_paused = paused != 0; }
    g_pause_cv.notify_all();
}

/* Diagnostic trace (AC_D3D_TRACE): 1 = log every distinct render state value, FOURCC format checks,
 * query types and render-target/depth resources once; 2 = also one line per frame with draws,
 * occlusion-query results, readbacks and the first texel of small locked surfaces. */
static int g_trace = -1;
static std::string fourcc(uint32_t f) {
    char b[16];
    if (f > 0xff) snprintf(b, sizeof b, "'%c%c%c%c'", f & 0xff, (f >> 8) & 0xff, (f >> 16) & 0xff, f >> 24);
    else snprintf(b, sizeof b, "%u", f);
    return b;
}
struct FrameTrace { uint32_t draws, clears, qok, qwait, qsum, rtdata, stretch, locks; std::string lockinfo; };
static FrameTrace g_ft;
static void trace_after(uint32_t kind, uint32_t method, const uint32_t* a, uint32_t result) {
    static std::mutex mu; std::lock_guard<std::mutex> lk(mu);
    static std::map<uint64_t, int> seen;
    auto once = [](uint64_t key) { return seen.emplace(key, 1).second; };
    if (kind == 2 && method == 57 && once((1ull << 60) | (uint64_t(a[1]) << 32) | a[2]))
        TM_INFO("D3DTRACE rs %u = %08X (%s)", a[1], a[2], fourcc(a[2]).c_str());
    else if (kind == 1 && method == 10 && a[6] > 0xff && once((2ull << 60) | (uint64_t(a[6]) << 8) | (a[5] << 4) | (a[4] & 0xf)))
        TM_INFO("D3DTRACE CheckDeviceFormat(usage %08X, rtype %u, %s) -> %08X", a[4], a[5], fourcc(a[6]).c_str(), result);
    else if (kind == 1 && method == 5 && result == 0) {
        const uint8_t* id = static_cast<const uint8_t*>(G2H(a[3]));
        uint32_t vendor; memcpy(&vendor, id + 512 + 512 + 32 + 8, 4);
        TM_INFO("D3DTRACE adapter '%.64s' vendor %04X", (const char*)id + 512, vendor);
    } else if (kind == 2 && method == 118)
        TM_INFO("D3DTRACE CreateQuery(type %u) -> %08X obj %08X", a[1], result, a[2] ? rd32(a[2]) : 0);
    else if (kind == 2 && method == 23 && (a[4] & 3))
        TM_INFO("D3DTRACE CreateTexture %ux%u lv %u usage %08X fmt %s pool %u -> %08X obj %08X", a[1], a[2], a[3], a[4], fourcc(a[5]).c_str(), a[6], result, rd32(a[7]));
    else if (kind == 2 && (method == 28 || method == 29 || method == 36))
        TM_INFO("D3DTRACE Create%s %ux%u fmt %s ms %u -> %08X obj %08X", method == 28 ? "RenderTarget" : method == 29 ? "DepthStencil" : "OffscreenPlain",
                a[1], a[2], fourcc(a[3]).c_str(), method == 36 ? 0 : a[4], result, rd32(method == 28 ? a[7] : method == 29 ? a[7] : a[5]));
    if (g_trace < 2) return;
    if (kind == 2 && method >= 81 && method <= 84) g_ft.draws++;
    else if (kind == 2 && method == 43) g_ft.clears++;
    else if (kind == 2 && method == 32) g_ft.rtdata++;
    else if (kind == 2 && method == 34) g_ft.stretch++;
    else if (kind == 12 && method == 7) {
        if (result == 0 && a[1] && a[2] >= 4) { g_ft.qok++; g_ft.qsum += rd32(a[1]); }
        else if (result == 1) g_ft.qwait++;
    } else if (kind == 5 && method == 13 && result == 0) {
        g_ft.locks++;
        if (g_ft.lockinfo.size() < 200) {
            uint32_t bits = rd32(a[1] + 4); char b[64];
            snprintf(b, sizeof b, " [%08X:%08X %08X]", a[0], rd32(bits), rd32(bits + 4));
            g_ft.lockinfo += b;
        }
    }
}
static void trace_frame() {
    if (g_trace < 2) return;
    TM_INFO("D3DFRAME %u draws %u clears %u occl ok %u (sum %u) wait %u rtdata %u stretch %u locks %u%s", g_presents.load(), g_ft.draws, g_ft.clears,
            g_ft.qok, g_ft.qsum, g_ft.qwait, g_ft.rtdata, g_ft.stretch, g_ft.locks, g_ft.lockinfo.c_str());
    g_ft = FrameTrace{};
}

/* Frame dump (AC_D3D_DUMP_FILE=<path>): when that file appears, the next whole frame's D3D9 calls
 * are logged with their arguments, plus the data of vertex/index buffer locks (at Unlock) and of
 * DrawPrimitiveUP; the file is removed. */
static int g_dump = 0;                                     /* 0 off, 1 armed, 2 dumping */
static std::map<uint32_t, std::pair<uint32_t, uint32_t>> g_dump_locks;   /* buffer -> guest ptr, size */
static void dump_floats(const char* what, uint32_t va, uint32_t bytes) {
    char line[900]; int n = snprintf(line, sizeof line, "DUMP   %s:", what);
    for (uint32_t o = 0; o + 4 <= bytes && o < 4 * 48 && n < (int)sizeof line - 24; o += 4) {
        uint32_t v = rd32(va + o); float f; memcpy(&f, &v, 4);
        n += (f > -1e7f && f < 1e7f && (v == 0 || (v >> 23 & 0xff) != 0)) ? snprintf(line + n, sizeof line - n, " %g", f)
                                                                         : snprintf(line + n, sizeof line - n, " #%08X", v);
    }
    TM_INFO("%s", line);
}
static void dump_check_present() {
    if (g_dump == 2) { g_dump = 0; TM_INFO("DUMP end of frame %u", g_presents.load()); return; }
    if (g_dump == 1) { g_dump = 2; TM_INFO("DUMP frame %u", g_presents.load() + 1); return; }
    static const char* path = getenv("AC_D3D_DUMP_FILE");
    if (path && *path && g_presents.load() % 30 == 0 && remove(path) == 0) g_dump = 1;
}
static void dump_before(uint32_t kind, uint32_t method, const uint32_t* a) {
    if ((kind == 6 || kind == 7) && method == 12) {
        auto it = g_dump_locks.find(a[0]);
        if (it != g_dump_locks.end()) { dump_floats(kind == 6 ? "vb data" : "ib data", it->second.first, it->second.second); g_dump_locks.erase(it); }
    } else if (kind == 2 && method == 83) {
        uint32_t prims = a[2], stride = a[4], type = a[1];
        uint32_t verts = type == 4 ? prims * 3 : type == 5 || type == 6 ? prims + 2 : prims * 2;
        dump_floats("up data", a[3], std::min(verts * stride, 4u * 48));
    }
}
static void dump_after(uint32_t kind, uint32_t method, const uint32_t* a, uint32_t result) {
    TM_INFO("DUMP %s_%u %08X %08X %08X %08X %08X %08X %08X -> %08X", kind ? kKindNames[kind] + 9 : "?", method, a[0], a[1], a[2], a[3], a[4], a[5], a[6], result);
    if ((kind == 6 || kind == 7) && method == 11 && result == 0) g_dump_locks[a[0]] = {rd32(a[3]), a[2] ? a[2] : 256};
}

static __attribute__((noinline, cold)) void call_bridge_slow(uint32_t kind, uint32_t method) {
    const bool present = (kind == 2 && method == 17) || (kind == 13 && method == 3);
    if (g_trace < 0) { const char* e = getenv("AC_D3D_TRACE"); g_trace = e ? atoi(e) : 0; }
    if (present) { trace_frame(); dump_check_present(); before_present(); }
    const uint32_t* args = static_cast<const uint32_t*>(G2H(g_esp + 4u));
    if (g_dump == 2) dump_before(kind, method, args);
    uint32_t count = 0, result = 0;
    try {
        if (present) {
            /* Release the guest machine lock during Vulkan swapchain Present so queued
             * guest threads (especially DARE audio streaming) can run without stalling. */
            uint32_t saved_args[6];
            memcpy(saved_args, args, sizeof saved_args);
            TM_BLOCKING_BEGIN();
            result = dispatchGuestD3D9(kMethodBase + kind * 4096u + method * 16u, saved_args, &count);
            TM_BLOCKING_END();
        } else {
            result = dispatchGuestD3D9(kMethodBase + kind * 4096u + method * 16u, args, &count);
        }
    } catch (const std::exception& e) {
        tm_fatal("D3D9 %s method %u (this=%08X, caller %08X): %s", kKindNames[kind], method, args[0], g_cur_func, e.what());
    } catch (...) {
        tm_fatal("D3D9 %s method %u (this=%08X): unknown exception", kKindNames[kind], method, args[0]);
    }
    if (g_trace > 0) trace_after(kind, method, args, result);
    if (g_dump == 2) dump_after(kind, method, args, result);
    g_eax = result;
    g_esp += 4u + 4u * count;
    if (present) after_present();
}

#ifdef RECOMP_REG_ABI
__attribute__((visibility("hidden"))) recomp_regs_t acD3D9CallBridgeReg(
    uint32_t l_eax, uint32_t l_ecx, uint32_t l_edx, uint32_t l_esp,
    uint32_t l_ebx, uint32_t l_esi, uint32_t l_edi, uint32_t l_ebp,
    uint32_t kind, uint32_t method) {
    if (__builtin_expect((kind == 2 && method == 17) || (kind == 13 && method == 3) || g_trace != 0 || g_dump == 2, 0)) {
        recomp_cpu_t* cpu = RECOMP_CPU_GLOBAL;
        cpu->c_eax = l_eax; cpu->c_ecx = l_ecx; cpu->c_edx = l_edx; cpu->c_esp = l_esp;
        cpu->c_ebx = l_ebx; cpu->c_esi = l_esi; cpu->c_edi = l_edi; cpu->c_ebp = l_ebp;
        call_bridge_slow(kind, method);
        recomp_regs_t r;
        r.lo = recomp_v4u32{cpu->c_eax, cpu->c_ecx, cpu->c_edx, cpu->c_esp};
        r.hi = recomp_v4u32{cpu->c_ebx, cpu->c_esi, cpu->c_edi, cpu->c_ebp};
        return r;
    }
    const uint32_t* args = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(l_esp + 4u) + g_mem_base);
    uint32_t count = 0;
    uint32_t res = dispatchGuestD3D9(kMethodBase + (kind << 12) + (method << 4), args, &count);
    recomp_regs_t r;
    r.lo = recomp_v4u32{res, l_ecx, l_edx, l_esp + 4u + (count << 2)};
    r.hi = recomp_v4u32{l_ebx, l_esi, l_edi, l_ebp};
    return r;
}

template <uint32_t K, uint32_t M> static recomp_regs_t thunk(
    uint32_t a, uint32_t c, uint32_t d, uint32_t sp,
    uint32_t b, uint32_t si, uint32_t di, uint32_t bp) {
    return acD3D9CallBridgeReg(a, c, d, sp, b, si, di, bp, K, M);
}
template <uint32_t K, uint32_t... M>
static constexpr std::array<recomp_func_t, sizeof...(M)> row(std::integer_sequence<uint32_t, M...>) { return {{&thunk<K, M>...}}; }
template <uint32_t K> static const std::array<recomp_func_t, kMaxMethods>& table() {
    static const auto t = row<K>(std::make_integer_sequence<uint32_t, kMaxMethods>{});
    return t;
}
static recomp_func_t thunk_for(uint32_t kind, uint32_t method) {
    switch (kind) {
#define K(n) case n: return table<n>()[method];
    K(1) K(2) K(3) K(4) K(5) K(6) K(7) K(8) K(9) K(10) K(11) K(12) K(13) K(14) K(15)
#undef K
    default: return nullptr;
    }
}
#else
__attribute__((visibility("hidden"))) void acD3D9CallBridge(uint32_t kind, uint32_t method) {
    if (__builtin_expect((kind == 2 && method == 17) || (kind == 13 && method == 3) || g_trace != 0 || g_dump == 2, 0)) {
        call_bridge_slow(kind, method);
        return;
    }
    recomp_cpu_t* cpu = RECOMP_CPU_GLOBAL;
    const uint32_t* args = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(cpu->c_esp + 4u) + g_mem_base);
    uint32_t count = 0;
    cpu->c_eax = dispatchGuestD3D9(kMethodBase + (kind << 12) + (method << 4), args, &count);
    cpu->c_esp += 4u + (count << 2);
}

template <uint32_t K, uint32_t M> static void thunk() { acD3D9CallBridge(K, M); }
template <uint32_t K, uint32_t... M>
static constexpr std::array<tm_shim_fn, sizeof...(M)> row(std::integer_sequence<uint32_t, M...>) { return {{&thunk<K, M>...}}; }
template <uint32_t K> static const std::array<tm_shim_fn, kMaxMethods>& table() {
    static const auto t = row<K>(std::make_integer_sequence<uint32_t, kMaxMethods>{});
    return t;
}
static tm_shim_fn thunk_for(uint32_t kind, uint32_t method) {
    switch (kind) {
#define K(n) case n: return table<n>()[method];
    K(1) K(2) K(3) K(4) K(5) K(6) K(7) K(8) K(9) K(10) K(11) K(12) K(13) K(14) K(15)
#undef K
    default: return nullptr;
    }
}
#endif

static uint32_t g_vas[kKinds][kMaxMethods];
extern "C" uint32_t acD3D9MethodVA(uint32_t kind, uint32_t method) {
    if (kind >= kKinds || method >= kSizes[kind]) tm_fatal("D3D9 bridge: bad method %u/%u", kind, method);
    uint32_t& va = g_vas[kind][method];
    if (!va) {
        char name[64]; snprintf(name, sizeof name, "%s_%u", kKindNames[kind], method);
#ifdef RECOMP_REG_ABI
        tm_register_lifted_export("d3d9bridge.dll", name, thunk_for(kind, method));
        va = tm_import_va("d3d9bridge.dll", name, 0);
#else
        tm_shim_def d = {"d3d9bridge.dll", strdup(name), thunk_for(kind, method)};
        tm_register_shims(&d, 1);
        va = tm_import_va("d3d9bridge.dll", d.name, 0);
#endif
    }
    return va;
}

static uint32_t guest_alloc(uint32_t n) { return tm_galloc(n); }
static void guest_free(uint32_t va) { tm_gfree(va); }

static void shim_Direct3DCreate9() {
    static bool configured = false;
    if (!configured) {
        configured = true;
        configureD3D9Bridge(reinterpret_cast<void*>(g_mem_base), guest_alloc, guest_free);
    }
    uint32_t sdk = ARG(0), obj = 0;
    try { obj = createGuestD3D9(sdk); }
    catch (const std::exception& e) { tm_fatal("Direct3DCreate9(%u): %s", sdk, e.what()); }
    TM_INFO("Direct3DCreate9(%u) -> %08X", sdk, obj);
    RET(obj, 1);
}

extern "C" void ac_d3d9_register(void) {
    static const tm_shim_def defs[] = {{"d3d9.dll", "Direct3DCreate9", shim_Direct3DCreate9}};
    tm_register_shims(defs, 1);
}

/* Platform side (Android surface / host test window). */
extern "C" void ac_d3d9_set_window(void* window, int available) {
    setD3D9HostWindow(static_cast<ANativeWindow*>(window));
    acknowledgeD3D9Surface(available != 0);
}
extern "C" int ac_d3d9_wants_surface(void) { return d3d9RequestsSurface() ? 1 : 0; }
extern "C" void ac_d3d9_set_render_size(unsigned w, unsigned h) { setD3D9RenderSize(w, h); }
