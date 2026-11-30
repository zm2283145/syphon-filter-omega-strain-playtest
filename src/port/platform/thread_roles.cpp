// Port-only (checkpoint 132vt1): thread roles, core pinning and busy-time accounting; see thread_roles.hpp.
#include "thread_roles.hpp"
#include "cpu_capture.hpp"

#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#include <cstdint>

#include <atomic>
#include <mutex>
#include <stdexcept>
#endif

namespace omega {

const char* thread_role_name(ThreadRole role) {
    switch (role) {
        case ThreadRole::simulation: return "simulation";
        case ThreadRole::render: return "render";
        case ThreadRole::worker: return "worker";
        case ThreadRole::loader: return "loader";
        case ThreadRole::audio: return "audio";
    }
    return "?";
}

unsigned thread_role_core(ThreadRole role) {
    switch (role) {
        case ThreadRole::simulation: return 0;
        case ThreadRole::render: return 1;
        case ThreadRole::worker:
        case ThreadRole::loader:
        case ThreadRole::audio: return 2;
    }
    return 0;
}

unsigned vita_thread_affinity_mask(ThreadRole role, bool fourth_core) {
    constexpr unsigned core0 = 0x10000;
    if (role == ThreadRole::worker)
        return (core0 << 1) | (core0 << 2) | (fourth_core ? core0 << 3 : 0);
    return core0 << thread_role_core(role);
}

#if defined(__vita__)

namespace {

// Priorities: the Vita's user range is 64 (highest) .. 191 (lowest); the main thread starts at 0x10000100 (the
// "default" relative value, 160 here). Audio must not starve behind the worker sharing its core, so it runs higher.
std::atomic<int> g_worker_priority{0};  // 132vc1: set_worker_priority (0: the default below)
std::atomic<unsigned> g_user_cores{3};

int role_priority(ThreadRole role) {
    if ((role == ThreadRole::worker) && g_worker_priority.load() != 0) return g_worker_priority.load();
    switch (role) {
        case ThreadRole::audio: return 64;
        case ThreadRole::render: return 96;
        case ThreadRole::simulation: return 128;
        case ThreadRole::worker:
        case ThreadRole::loader: return 144;
    }
    return 160;
}

struct Entry {
    SceUID id;
    ThreadUsage usage;
    bool gone = false;  // the thread has exited: its UID is never queried again
};

std::mutex g_mutex;
std::vector<Entry> g_threads;
thread_local std::size_t t_index = static_cast<std::size_t>(-1);

// A thread's exit (std::thread is a pthread here) marks its entry gone, so thread_usage() never asks the kernel about
// a deleted thread (Vita3K aborts on such queries some seconds later; a real kernel may have reused the UID).
pthread_key_t g_exit_key;
std::once_flag g_exit_once;
void mark_gone(void* slot) {
    const auto index = reinterpret_cast<std::uintptr_t>(slot) - 1;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (index < g_threads.size()) {
        cpu_capture::unregister_thread(g_threads[index].id);
        g_threads[index].gone = true;
    }
}

}  // namespace

unsigned vita_user_core_count() { return g_user_cores.load(); }

int configure_vita_worker_cores(bool allow_fourth_core) {
    g_user_cores.store(3);
    if (!allow_fourth_core) return 0;
    const SceUID probe = sceKernelCreateThread(
        "omega-core-probe", [](SceSize, void*) -> int { return 0; }, 144, 4096, 0,
        SCE_KERNEL_CPU_MASK_USER_2, nullptr);
    if (probe < 0)
        throw std::runtime_error("Vita worker core probe: create failed (" + std::to_string(probe) + ")");
    const unsigned wanted = vita_thread_affinity_mask(ThreadRole::worker, true);
    const int changed = sceKernelChangeThreadCpuAffinityMask(probe, static_cast<int>(wanted));
    const int actual = changed < 0 ? changed : sceKernelGetThreadCpuAffinityMask(probe);
    const int removed = sceKernelDeleteThread(probe);
    if (removed < 0)
        throw std::runtime_error("Vita worker core probe: delete failed (" + std::to_string(removed) + ")");
    if (actual < 0) return actual;
    if (static_cast<unsigned>(actual) != wanted)
        throw std::runtime_error("Vita worker core probe: affinity read-back differs");
    g_user_cores.store(4);
    return 0;
}

void set_worker_priority(int priority) {
    g_worker_priority.store(priority);
    // The pool's workers already running (the app's pool is made before the play host starts) take it too.
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Entry& e : g_threads)
        if (!e.gone && e.usage.role == ThreadRole::worker && e.usage.name.rfind("worker ", 0) == 0)
            sceKernelChangeThreadPriority(e.id, priority);
}

void enter_thread_role(ThreadRole role, const std::string& name) {
    std::call_once(g_exit_once, [] { pthread_key_create(&g_exit_key, mark_gone); });
    const SceUID id = sceKernelGetThreadId();
    cpu_capture::register_thread(id, static_cast<unsigned>(role));
    const int mask = static_cast<int>(vita_thread_affinity_mask(role, vita_user_core_count() == 4));
    const int set = sceKernelChangeThreadCpuAffinityMask(id, mask);
    const int prio = sceKernelChangeThreadPriority(id, role_priority(role));
    Entry e{};
    e.id = id;
    e.usage.name = name;
    e.usage.role = role;
    e.usage.affinity = static_cast<unsigned>(sceKernelGetThreadCpuAffinityMask(id));
    SceKernelThreadInfo info{};
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(id, &info) >= 0) e.usage.priority = info.currentPriority;
    if (set < 0 || prio < 0) e.usage.name += " (pinning failed)";
    std::lock_guard<std::mutex> lock(g_mutex);
    for (std::size_t i = 0; i < g_threads.size(); ++i)
        if (g_threads[i].id == id) {
            g_threads[i].usage.name = e.usage.name;
            g_threads[i].usage.role = role;
            g_threads[i].usage.affinity = e.usage.affinity;
            g_threads[i].usage.priority = e.usage.priority;
            g_threads[i].gone = false;
            t_index = i;
            pthread_setspecific(g_exit_key, reinterpret_cast<void*>(std::uintptr_t(i) + 1));
            return;
        }
    t_index = g_threads.size();
    g_threads.push_back(e);
    pthread_setspecific(g_exit_key, reinterpret_cast<void*>(std::uintptr_t(t_index) + 1));
}

std::vector<ThreadUsage> thread_usage() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<ThreadUsage> out;
    out.reserve(g_threads.size());
    for (Entry& e : g_threads) {
        SceKernelThreadInfo info{};
        info.size = sizeof(info);
        if (e.gone) {
        } else if (sceKernelGetThreadInfo(e.id, &info) >= 0) {
            e.usage.run_us = static_cast<std::uint64_t>(info.runClocks);
            e.usage.priority = info.currentPriority;
        } else {
            e.gone = true;
        }
        out.push_back(e.usage);
    }
    return out;
}

bool core_idle_us(std::uint64_t (&idle)[4]) {
    SceKernelSystemInfo info{};
    info.size = sizeof(info);
    if (sceKernelGetSystemInfo(&info) < 0) return false;
    bool any = false;
    for (unsigned i = 0; i < 4; ++i) {
        idle[i] = info.cpuInfo[i].idleClock;
        any = any || idle[i] != 0;
    }
    // Vita3K leaves the call unimplemented (success, nothing filled): an all-zero idle clock is "not available".
    return any;
}

void count_busy_time(std::uint64_t us) {
    if (t_index == static_cast<std::size_t>(-1)) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (t_index < g_threads.size()) g_threads[t_index].usage.busy_us += us;
}

ThreadBusyScope::ThreadBusyScope() : start_(sceKernelGetProcessTimeWide()) {}

ThreadBusyScope::~ThreadBusyScope() { count_busy_time(sceKernelGetProcessTimeWide() - start_); }

#else

void set_worker_priority(int) {}
void enter_thread_role(ThreadRole, const std::string&) {}
void count_busy_time(std::uint64_t) {}
std::vector<ThreadUsage> thread_usage() { return {}; }
bool core_idle_us(std::uint64_t (&)[4]) { return false; }

#endif

}  // namespace omega
