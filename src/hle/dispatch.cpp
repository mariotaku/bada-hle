#include "dispatch.h"
#include "cpu.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#if defined(__has_include)
#  if __has_include(<cxxabi.h>)
#    include <cxxabi.h>
#    define BADA_HAVE_CXXABI 1
#  endif
#endif
#include <map>
#include <unordered_map>
#include <vector>

namespace hle {

static std::unordered_map<std::string, Handler> g_handlers;
static std::map<std::string, uint64_t> g_calls; // name -> count
static std::unordered_map<std::string, bool> g_warned_unknown;

// Runtime call trace state (set_trace / trace_count).
static bool g_rt_trace = false;
static std::string g_rt_filter;
static uint64_t g_rt_count = 0;

void register_handler(const char* name, Handler h) { g_handlers[name] = h; }

void set_trace(bool on, const std::string& filter) {
    g_rt_trace = on;
    g_rt_filter = filter;
    if (on) {
        g_rt_count = 0;
    }
}

uint64_t trace_count() { return g_rt_count; }

std::string demangle(const std::string& name) {
#ifdef BADA_HAVE_CXXABI
    // Guest symbols use the Itanium C++ ABI mangling (GCC/Clang). Only the
    // Itanium demangler understands them; MSVC's UnDecorateSymbolName does not,
    // so on toolchains without <cxxabi.h> we leave the name mangled (it is only
    // used for diagnostic logging).
    int status = 0;
    char* d = abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status);
    if (status == 0 && d) {
        std::string r(d);
        free(d);
        return r;
    }
#endif
    return name;
}

void init_dispatch() {
    register_libc();
    register_gl();
    register_osp();
    register_io(); // after osp: real ByteBuffer/File override the audio stubs
    register_stdcxx();
    printf("[hle] %zu handlers registered\n", g_handlers.size());
}

void call(const std::string& name, Cpu& cpu) {
    static const bool g_trace = getenv("BADA_TRACE") != nullptr;
    if (g_trace) {
        fprintf(stderr, "[call] %s\n", name.c_str());
    }
    if (g_rt_trace && (g_rt_filter.empty() || name.find(g_rt_filter) != std::string::npos)) {
        g_rt_count++;
        printf("[trace] %s\n", demangle(name).c_str());
    }
    g_calls[name]++;
    auto it = g_handlers.find(name);
    if (it != g_handlers.end()) {
        it->second(cpu);
        return;
    }

    // Default behaviour: Osp::* and everything else -> log once, return 0.
    if (!g_warned_unknown[name]) {
        g_warned_unknown[name] = true;
        printf("[hle] STUB %s\n", demangle(name).c_str());
    }
    cpu.set_ret32(0);
}

void dump_stats() {
    printf("\n===== HLE call report (viability trace) =====\n");
    // Sort by count desc.
    std::vector<std::pair<std::string, uint64_t>> v(g_calls.begin(), g_calls.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    for (auto& [name, cnt] : v) {
        bool handled = g_handlers.count(name) > 0;
        printf("  %8llu  %-7s %s\n", (unsigned long long)cnt,
               handled ? "[impl]" : "[stub]", demangle(name).c_str());
    }
    printf("  total distinct symbols called: %zu\n", v.size());
}

} // namespace hle
