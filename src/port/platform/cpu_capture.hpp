#pragma once
#include <cstdint>

namespace omega::cpu_capture {
#if defined(OMEGA_VITA_DEBUG_PROFILER)
using Logger = void (*)(const char*);
void start(Logger logger);
void shutdown();
bool input_frame(unsigned buttons);
std::uint32_t name_id(const char* name);
void interval(std::uint32_t name, std::uint64_t begin_us, std::uint64_t end_us);
void marker(std::uint32_t name, std::int64_t value);
std::uint64_t begin();
void end(std::uint32_t name, std::uint64_t begin_us);
void register_thread(int id, unsigned role);
void unregister_thread(int id);

class Scope {
public:
    explicit Scope(std::uint32_t name) : name_(name), begin_(begin()) {}
    ~Scope() { end(name_, begin_); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
private:
    std::uint32_t name_;
    std::uint64_t begin_;
};
#else
inline bool input_frame(unsigned) { return false; }
inline void register_thread(int, unsigned) {}
inline void unregister_thread(int) {}
#endif
}

#if defined(OMEGA_VITA_DEBUG_PROFILER)
#define OMEGA_CAPTURE_CAT_(a, b) a##b
#define OMEGA_CAPTURE_CAT(a, b) OMEGA_CAPTURE_CAT_(a, b)
#define OMEGA_CPU_CAPTURE(label) \
    static const auto OMEGA_CAPTURE_CAT(omega_capture_id_, __LINE__) = ::omega::cpu_capture::name_id(label); \
    ::omega::cpu_capture::Scope OMEGA_CAPTURE_CAT(omega_capture_, __LINE__){OMEGA_CAPTURE_CAT(omega_capture_id_, __LINE__)}
#define OMEGA_CPU_MARK(label, value) do { \
    static const auto omega_marker_id = ::omega::cpu_capture::name_id(label); \
    ::omega::cpu_capture::marker(omega_marker_id, value); \
} while (false)
#else
#define OMEGA_CPU_CAPTURE(label) do {} while (false)
#define OMEGA_CPU_MARK(label, value) do {} while (false)
#endif
