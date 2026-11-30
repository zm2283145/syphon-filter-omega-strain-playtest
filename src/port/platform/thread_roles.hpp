#pragma once
// Port-only (checkpoint 132vt1, research/VITA.md "Threads and cores", research/THREADING.md): which core each of the
// port's threads runs on. The shared code's threads (the simulation thread, the render host threads, the worker pool,
// the audio output thread and, once THREADING.md step 4 lands, the background loader) name their role once at the top
// of their body; nothing else about them changes, so the simulation stays single-threaded and deterministic.
//
// PS Vita: the role pins the thread to the available user cores (sceKernelChangeThreadCpuAffinityMask), sets its
// priority and registers it for the per-thread busy-time report (thread_usage()):
//   simulation (+ mission scripts, the level load)  core 0
//   render (GXM submission, the loading screens)     core 1
//   worker (WorkerPool)                             cores 1 and 2, plus core 3 when unlocked, below render priority
//   loader                                          core 2
//   audio (SceAudioOut output)                       core 2, high priority
// Every other platform: enter_thread_role and ThreadBusyScope do nothing (the Windows build is unchanged).
#include <cstdint>
#include <string>
#include <vector>

namespace omega {

enum class ThreadRole : std::uint8_t { simulation, render, worker, loader, audio };

const char* thread_role_name(ThreadRole role);
// The role's home core (0..2) on the Vita. Workers may migrate; use their affinity mask for scheduling reports.
unsigned thread_role_core(ThreadRole role);
// Vita affinity policy, also available to the portable tests. Only workers may use an unlocked fourth core.
unsigned vita_thread_affinity_mask(ThreadRole role, bool fourth_core);

#if defined(__vita__)
// Before starting helper threads: probe on a dormant thread, never changing the caller's affinity. A rejected
// affinity leaves three usable cores and returns the kernel error for the app's log. Other probe failures throw.
int configure_vita_worker_cores(bool allow_fourth_core);
unsigned vita_user_core_count();
#endif

// Port-only (132vc1), PS Vita: the priority the pool's worker threads take, the running ones and later ones (64..191). A test switch of
// the Vita app (vita_test_worker_priority.txt); a no-op elsewhere.
void set_worker_priority(int priority);
// Called once by a thread at the top of its body (name: for the report, e.g. "worker 1").
void enter_thread_role(ThreadRole role, const std::string& name);

// One registered thread's state; the times are totals since it registered (microseconds).
struct ThreadUsage {
    std::string name;
    ThreadRole role = ThreadRole::simulation;
    unsigned affinity = 0;       // the kernel's affinity mask read back after pinning (Vita: 0x10000 << core)
    int priority = 0;            // the kernel's current priority
    std::uint64_t busy_us = 0;   // time inside ThreadBusyScope (the thread's work, not its waits)
    std::uint64_t run_us = 0;    // the kernel's run clock (0 where the kernel or emulator does not keep it)
};
std::vector<ThreadUsage> thread_usage();

// Per user core idle time since boot (sceKernelGetSystemInfo cpuInfo[].idleClock, microseconds). False where the
// kernel does not provide it (other platforms; Vita3K leaves sceKernelGetSystemInfo unimplemented).
bool core_idle_us(std::uint64_t (&idle)[4]);

// Counts time measured elsewhere (e.g. a frame's CPU part, which ends inside a wait) as the calling thread's busy
// time (Vita only).
void count_busy_time(std::uint64_t us);

// Counts the time between construction and destruction as the calling thread's busy time (Vita only).
class ThreadBusyScope {
public:
#if defined(__vita__)
    ThreadBusyScope();
    ~ThreadBusyScope();

private:
    std::uint64_t start_;
#else
    ThreadBusyScope() {}
#endif
    ThreadBusyScope(const ThreadBusyScope&) = delete;
    ThreadBusyScope& operator=(const ThreadBusyScope&) = delete;
};

}  // namespace omega
