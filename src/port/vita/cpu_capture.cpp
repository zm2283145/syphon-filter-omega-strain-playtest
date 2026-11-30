#include "cpu_capture.hpp"
#include "thread_roles.hpp"
#include "vita_file.hpp"
#include "omega_profiler_names.hpp"
#include <vitaprofiler.h>
#include <vitaprofiler_stream.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace omega::cpu_capture {
namespace {
constexpr std::uint32_t ring_capacity = 65536;
constexpr unsigned frame_limit = 900;
constexpr std::uint64_t time_limit_us = 120000000;
constexpr std::uint64_t event_limit = 1000000;
std::mutex producers, control;
std::condition_variable wake;
std::atomic<bool> accepting{false}, stop_requested{false};
bool quitting = false, requested = false, busy = false;
Logger logger = nullptr;
std::thread consumer;
int frame_thread = -1;
struct Thread { int id; unsigned role; };
std::vector<Thread> threads;

std::uint64_t clock_us(void*) { return sceKernelGetProcessTimeWide(); }
std::uint32_t thread_id(void*) { return static_cast<std::uint32_t>(sceKernelGetThreadId()); }
void message(const std::string& text) { logger(text.c_str()); }
void checked(int result, const char* operation) {
    if (result != VP_RESULT_OK)
        throw std::runtime_error(std::string(operation) + " failed (" + std::to_string(result) + ")");
}

struct Capture {
    vp_context context{};
    vp_name_dictionary dictionary{};
    vp_stream_writer writer{};
    std::vector<vp_slot> slots{ring_capacity};
    std::vector<vp_name_entry> entries{std::size(capture_names)};
    std::vector<char> text;
    std::vector<std::uint8_t> dictionary_wire;
    std::vector<char> file_buffer = std::vector<char>(65536);
    FILE* file = nullptr;
    bool context_ready = false, names_ready = false;
    std::uint64_t started = 0;
    std::uint32_t correlation = 0, frames = 0, errors = 0, snapshot_failures = 0;
    int file_error = 0;

    ~Capture() {
        if (file) std::fclose(file);
        if (names_ready) vp_name_dictionary_deinit(&dictionary);
        if (context_ready) vp_deinit(&context);
    }
    static int write(void* owner, const std::uint8_t* data, std::size_t count) {
        auto& self = *static_cast<Capture*>(owner);
        while (count) {
            const auto written = std::fwrite(data, 1, count, self.file);
            if (!written) { self.file_error = errno ? errno : EIO; return -1; }
            data += written; count -= written;
        }
        return 0;
    }
    void init(const std::string& path) {
        vp_config config{};
        config.slots = slots.data(); config.capacity = ring_capacity;
        config.clock = clock_us; config.thread_id = thread_id;
        checked(vp_init(&context, &config), "vp_init"); context_ready = true;
        std::size_t bytes = 0;
        for (const auto* name : capture_names) bytes += std::strlen(name) + 1;
        text.resize(bytes);
        vp_name_dictionary_config names{};
        names.entries = entries.data(); names.entry_capacity = entries.size();
        names.text = text.data(); names.text_capacity = text.size();
        checked(vp_name_dictionary_init(&dictionary, &names), "name dictionary init"); names_ready = true;
        for (std::size_t i = 0; i < std::size(capture_names); ++i) {
            std::uint32_t id = 0;
            checked(vp_name_dictionary_register(&dictionary, capture_names[i], &id), "register capture name");
            if (id != vp_name_id(capture_names[i]))
                throw std::runtime_error("Profiler name IDs differ from cached label hashes");
        }
        checked(vp_name_dictionary_seal(&dictionary), "seal capture names");
        std::size_t needed = 0;
        checked(vp_name_dictionary_wire_size(&dictionary, &needed), "dictionary wire size");
        dictionary_wire.resize(needed);
        file = std::fopen(path.c_str(), "wbx");
        if (!file) throw std::runtime_error("Cannot open capture file: " + std::string(std::strerror(errno)));
        if (std::setvbuf(file, file_buffer.data(), _IOFBF, file_buffer.size()) != 0)
            throw std::runtime_error("Cannot configure capture file buffering");
        vp_stream_writer_config stream{};
        stream.context = &context; stream.names = &dictionary;
        stream.write = write; stream.write_user = this;
        stream.dictionary_buffer = dictionary_wire.data(); stream.dictionary_buffer_capacity = dictionary_wire.size();
        checked(vp_stream_writer_init(&writer, &stream), "stream init");
        started = clock_us(nullptr);
        checked(vp_stream_writer_begin(&writer, started), "stream begin");
    }
    void result(int rc) {
        if (rc < 0) { ++errors; stop_requested.store(true); }
        if (rc == VP_RESULT_DROPPED) stop_requested.store(true);
    }
    void counter(std::uint32_t name, std::uint32_t tid, std::int64_t value) {
        vp_event event{};
        event.timestamp_us = clock_us(nullptr); event.name_id = name; event.thread_id = tid;
        event.value = value; event.type = VP_EVENT_COUNTER;
        result(vp_record(&context, &event));
    }
};
Capture* current = nullptr;  // producers owns admission and the complete raw-pair publication.

void stop_admission() {
    std::lock_guard lock(producers);
    accepting.store(false, std::memory_order_release);
    current = nullptr;
}

void snapshots(Capture& capture) {
    std::lock_guard lock(producers);
    for (const auto& thread : threads) {
        SceKernelThreadInfo info{}; info.size = sizeof(info);
        const int rc = sceKernelGetThreadInfo(thread.id, &info);
        if (rc < 0) { ++capture.snapshot_failures; continue; }
        capture.counter(name_id("thread.role"), thread.id, thread.role);
        capture.counter(name_id("thread.priority"), thread.id, info.currentPriority);
        if (info.runClocks <= std::uint64_t(std::numeric_limits<std::int64_t>::max()))
            capture.counter(name_id("thread.run_clocks.raw"), thread.id, static_cast<std::int64_t>(info.runClocks));
        else ++capture.snapshot_failures;
    }
}

void capture_file() {
    const std::string directory = std::string(vita_data_root) + "/profiles";
    std::filesystem::create_directories(directory);
    SceRtcTick tick{};
    const int clock_result = sceRtcGetCurrentTick(&tick);
    if (clock_result < 0) throw std::runtime_error("Capture filename clock failed (" + std::to_string(clock_result) + ")");
    const std::string base = directory + "/cpu-" + std::to_string(tick.tick);
    for (const auto* suffix : {".vptrace", ".vptrace.partial", ".stats.json", ".stats.json.partial"})
        if (std::filesystem::exists(base + suffix))
            throw std::runtime_error("Capture filename already exists: " + base);
    const std::string partial = base + ".vptrace.partial";
    Capture capture;
    struct AdmissionGuard { ~AdmissionGuard() { stop_admission(); } } admission;
    capture.init(partial);
    {
        std::lock_guard owner(control);
        if (quitting || stop_requested.load()) {
            message("CPU capture canceled during startup; no completed trace published");
            return;
        }
        std::lock_guard lock(producers);
        current = &capture;
        accepting.store(true, std::memory_order_release);
    }
    message("CPU capture started: " + partial + " (" + std::to_string(frame_limit) +
            " input frames, 120 seconds or 1M events; L + SELECT stops)");
    int stream_rc = VP_RESULT_OK;
    std::uint64_t snapshot_at = 0, events_drained = 0;
    while (!stop_requested.load()) {
        std::size_t written = 0;
        stream_rc = vp_stream_writer_drain(&capture.writer, 4096, &written);
        if (stream_rc != VP_RESULT_OK) break;
        events_drained += written;
        const auto now = clock_us(nullptr);
        if (now - capture.started >= time_limit_us || events_drained >= event_limit) break;
        if (now >= snapshot_at) { snapshots(capture); snapshot_at = now + 1000000; }
        if (!written) sceKernelDelayThread(10000);
    }
    stop_admission();  // Taking the same mutex waits out every admitted raw pair/frame/counter.
    while (stream_rc == VP_RESULT_OK) {
        std::size_t written = 0;
        stream_rc = vp_stream_writer_drain(&capture.writer, 4096, &written);
        if (!written) break;
    }
    if (stream_rc == VP_RESULT_OK) stream_rc = vp_stream_writer_close(&capture.writer);
    vp_stats ring{}; vp_stream_writer_stats stream{};
    checked(vp_get_stats(&capture.context, &ring), "ring stats");
    checked(vp_stream_writer_get_stats(&capture.writer, &stream), "writer stats");
    if (std::fflush(capture.file) != 0) capture.file_error = errno ? errno : EIO;
    if (std::fclose(capture.file) != 0) capture.file_error = errno ? errno : EIO;
    capture.file = nullptr;
    const bool complete = stream_rc == VP_RESULT_OK && stream.state == VP_STREAM_WRITER_CLOSED &&
        ring.accepted > 0 && !ring.pending && !ring.dropped && !stream.events_lost_to_sink && ring.accepted == stream.events_written &&
        !capture.errors && !capture.file_error && !capture.snapshot_failures;
    const std::string stats_path = base + ".stats.json";
    FILE* stats = std::fopen((stats_path + ".partial").c_str(), "wbx");
    if (!stats) throw std::runtime_error("Cannot open capture statistics");
    const int stats_written = std::fprintf(stats,
        "{\"complete\":%s,\"wire_version\":1,\"frame_markers\":%u,\"elapsed_us\":%llu,"
        "\"ring_capacity\":%u,\"accepted\":%u,\"pending\":%u,\"dropped\":%u,"
        "\"events_written\":%llu,\"events_lost_to_sink\":%u,\"bytes_written\":%llu,"
        "\"producer_errors\":%u,\"snapshot_failures\":%u,\"stream_result\":%d,\"stream_state\":%u,\"file_error\":%d,"
        "\"profiler_source\":\"%s\",\"build\":\"%s %s\",\"title_id\":\"%s\"}\n",
        complete ? "true" : "false", capture.frames, static_cast<unsigned long long>(clock_us(nullptr) - capture.started),
        ring.capacity, ring.accepted, ring.pending, ring.dropped,
        static_cast<unsigned long long>(stream.events_written), stream.events_lost_to_sink,
        static_cast<unsigned long long>(stream.bytes_written), capture.errors, capture.snapshot_failures,
        stream_rc, stream.state, capture.file_error, OMEGA_VITA_PROFILER_SOURCE_ID, __DATE__, __TIME__, OMEGA_VITA_PROFILER_TITLE_ID);
    const int stats_closed = std::fclose(stats);
    if (stats_written < 0 || stats_closed != 0) throw std::runtime_error("Cannot finish capture statistics");
    std::filesystem::rename(stats_path + ".partial", stats_path);
    if (!complete) {
        message("CPU capture FAILED; partial trace retained. Inspect " + stats_path);
        return;
    }
    std::filesystem::rename(partial, base + ".vptrace");
    message("CPU capture complete: " + base + ".vptrace; loss-free statistics: " + stats_path);
}

void run() {
    enter_thread_role(ThreadRole::worker, "CPU capture writer");
    std::unique_lock lock(control);
    for (;;) {
        wake.wait(lock, [] { return quitting || requested; });
        if (quitting) return;
        requested = false;
        busy = true;
        stop_requested.store(false);
        lock.unlock();
        try {
            capture_file();
        } catch (const std::exception& error) {
            stop_admission();
            message(std::string("CPU capture FAILED: ") + error.what() + "; partial files are not completed captures");
        }
        lock.lock();
        busy = false;
    }
}
}

std::uint32_t name_id(const char* name) {
    const auto at = std::lower_bound(std::begin(capture_names), std::end(capture_names), name,
        [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
    return at != std::end(capture_names) && std::strcmp(*at, name) == 0 ? vp_name_id(*at) : 0;
}
void start(Logger log) {
    if (!log || consumer.joinable()) throw std::runtime_error("Invalid CPU capture initialization");
    logger = log; frame_thread = sceKernelGetThreadId();
    consumer = std::thread(run);
    message("VitaDebugger CPU timelines enabled (debug build only): L + SELECT starts/stops a capture");
}
void shutdown() {
    if (!consumer.joinable()) return;
    { std::lock_guard lock(control); quitting = true; requested = false; stop_requested.store(true); }
    wake.notify_one();
    consumer.join();
}
bool input_frame(unsigned buttons) {
    if (sceKernelGetThreadId() != frame_thread) return false;
    static bool held = false;
    constexpr unsigned chord = SCE_CTRL_LTRIGGER | SCE_CTRL_SELECT;
    const bool down = (buttons & chord) == chord && !(buttons & (SCE_CTRL_START | SCE_CTRL_RTRIGGER));
    if (down && !held) {
        std::lock_guard lock(control);
        if (busy) stop_requested.store(true);
        else if (!quitting) { requested = true; wake.notify_one(); }
    }
    held = down;
    if (!accepting.load(std::memory_order_acquire)) return down;
    std::lock_guard lock(producers);
    if (!current) return down;
    current->result(vp_frame_mark(&current->context, name_id("input.frame")));
    if (++current->frames >= frame_limit) stop_requested.store(true);
    return down;
}
void interval(std::uint32_t name, std::uint64_t begin_us, std::uint64_t end_us) {
    if (!accepting.load(std::memory_order_acquire)) return;
    std::lock_guard lock(producers);
    if (!current || begin_us < current->started) return;
    if (!name || end_us < begin_us || end_us - begin_us > std::uint64_t(std::numeric_limits<std::int64_t>::max()) ||
        ++current->correlation == 0) {
        ++current->errors; stop_requested.store(true); return;
    }
    vp_event event{};
    event.timestamp_us = begin_us; event.name_id = name; event.thread_id = thread_id(nullptr);
    event.correlation_id = current->correlation; event.type = VP_EVENT_ZONE_BEGIN;
    const int rc = vp_record(&current->context, &event); current->result(rc);
    if (rc != VP_RESULT_OK) return;
    event.timestamp_us = end_us; event.value = static_cast<std::int64_t>(end_us - begin_us); event.type = VP_EVENT_ZONE_END;
    current->result(vp_record(&current->context, &event));
}
std::uint64_t begin() { return accepting.load(std::memory_order_acquire) ? clock_us(nullptr) : 0; }
void marker(std::uint32_t name, std::int64_t value) {
    if (!accepting.load(std::memory_order_acquire)) return;
    std::lock_guard lock(producers);
    if (!current) return;
    if (!name) {
        ++current->errors;
        stop_requested.store(true);
        return;
    }
    current->counter(name, thread_id(nullptr), value);
}
void end(std::uint32_t name, std::uint64_t begin_us) {
    if (begin_us) interval(name, begin_us, clock_us(nullptr));
}
void register_thread(int id, unsigned role) {
    std::lock_guard lock(producers);
    auto at = std::find_if(threads.begin(), threads.end(), [id](const Thread& t) { return t.id == id; });
    if (at == threads.end()) threads.push_back({id, role});
    else at->role = role;
}
void unregister_thread(int id) {
    std::lock_guard lock(producers);
    std::erase_if(threads, [id](const Thread& t) { return t.id == id; });
}
}
