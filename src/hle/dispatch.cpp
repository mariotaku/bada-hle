#include "dispatch.h"
#include "cpu.h"
#include <algorithm>
#include <cctype>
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

namespace {
// Minimal Itanium C++ ABI demangler, used as the fallback on toolchains without
// <cxxabi.h> (MSVC -- its UnDecorateSymbolName can't read Itanium names). Handles
// the constructs that appear in bada guest symbols: nested names, ctors/dtors,
// builtin/pointer/ref/const types, std substitution shortcuts, the S_/S<n>_
// substitution table, and template args. Best-effort: on anything it doesn't
// understand it clears `ok`, and the caller falls back to the raw mangled name.
struct Demangler {
    const std::string& s;
    size_t i = 0;
    std::vector<std::string> subs; // substitution table (S_, S0_, ...)
    bool ok = true;

    explicit Demangler(const std::string& str) : s(str) {}

    char peek() const { return i < s.size() ? s[i] : 0; }
    char get() { return i < s.size() ? s[i++] : 0; }
    static std::string tail(const std::string& q) { // unqualified part after last ::
        auto p = q.rfind("::");
        return p == std::string::npos ? q : q.substr(p + 2);
    }

    int number() {
        int n = 0;
        bool any = false;
        while (std::isdigit((unsigned char)peek())) {
            n = n * 10 + (get() - '0');
            any = true;
        }
        if (!any) {
            ok = false;
        }
        return n;
    }

    std::string source_name() {
        int n = number();
        if (!ok || n < 0 || i + (size_t)n > s.size()) {
            ok = false;
            return "";
        }
        std::string r = s.substr(i, n);
        i += n;
        return r;
    }

    // <substitution> := S_ | S <seq-id> _ | S <std-abbrev>
    std::string substitution() {
        get(); // 'S'
        char c = peek();
        if (c == '_') {
            get();
            if (subs.empty()) {
                ok = false;
                return "";
            }
            return subs[0];
        }
        if (std::isdigit((unsigned char)c) || (c >= 'A' && c <= 'Z')) {
            int id = 0;
            for (;;) {
                char d = peek();
                int v;
                if (std::isdigit((unsigned char)d)) {
                    v = d - '0';
                } else if (d >= 'A' && d <= 'Z') {
                    v = d - 'A' + 10;
                } else {
                    break;
                }
                id = id * 36 + v;
                get();
            }
            if (get() != '_') {
                ok = false;
                return "";
            }
            size_t idx = (size_t)id + 1; // S_ = 0, S0_ = 1, ...
            if (idx >= subs.size()) {
                ok = false;
                return "";
            }
            return subs[idx];
        }
        get(); // consume the std-abbrev letter
        switch (c) {
        case 't': return "std";
        case 'a': return "std::allocator";
        case 'b': return "std::basic_string";
        case 's': return "std::string";
        case 'i': return "std::istream";
        case 'o': return "std::ostream";
        case 'd': return "std::iostream";
        default: ok = false; return "";
        }
    }

    // <template-args> := I <type>+ E  -> "<a, b, ...>"
    std::string template_args() {
        get(); // 'I'
        std::string r = "<";
        bool first = true;
        while (ok && peek() && peek() != 'E') {
            if (!first) {
                r += ", ";
            }
            first = false;
            r += type();
        }
        if (get() != 'E') {
            ok = false;
        }
        return r + ">";
    }

    // <nested-name> := N [CV] <component>+ E   (component = source-name | ctor |
    // dtor | substitution | template-args). Builds the qualified scope and grows
    // the substitution table with each prefix.
    std::string nested_name() {
        get(); // 'N'
        while (peek() == 'r' || peek() == 'V' || peek() == 'K') {
            get(); // CV / ref qualifiers (ignored in output)
        }
        std::string full, last_simple;
        bool firstc = true;
        while (ok && peek() && peek() != 'E') {
            char c = peek();
            if (c == 'I') {
                std::string ta = template_args();
                full += ta;
                last_simple += ta;
                subs.push_back(full);
                continue;
            }
            std::string comp;
            bool add = true;
            if (c == 'C') {
                get();
                get(); // C<n>
                comp = last_simple; // ctor: class simple name
                add = false;
            } else if (c == 'D') {
                get();
                get(); // D<n>
                comp = "~" + last_simple;
                add = false;
            } else if (c == 'S') {
                comp = substitution();
            } else if (std::isdigit((unsigned char)c)) {
                comp = source_name();
            } else {
                ok = false;
                break;
            }
            if (!ok) {
                break;
            }
            full = firstc ? comp : full + "::" + comp;
            last_simple = tail(comp);
            firstc = false;
            if (add) {
                subs.push_back(full);
            }
        }
        if (get() != 'E') {
            ok = false;
        }
        return full;
    }

    // <type> -- enough of the grammar for params/template-args.
    std::string type() {
        char c = peek();
        if (c == 'P') {
            get();
            return type() + "*";
        }
        if (c == 'R') {
            get();
            return type() + "&";
        }
        if (c == 'O') {
            get();
            return type() + "&&";
        }
        if (c == 'K') {
            get();
            return "const " + type();
        }
        if (c == 'N') {
            std::string r = nested_name();
            if (peek() == 'I') {
                r += template_args();
            }
            return r;
        }
        if (c == 'S') {
            std::string r = substitution();
            if (peek() == 'I') {
                r += template_args();
            }
            return r;
        }
        if (std::isdigit((unsigned char)c)) {
            std::string r = source_name();
            if (peek() == 'I') {
                r += template_args();
            }
            subs.push_back(r);
            return r;
        }
        get();
        switch (c) {
        case 'v': return "void";
        case 'b': return "bool";
        case 'c': return "char";
        case 'a': return "signed char";
        case 'h': return "unsigned char";
        case 'w': return "wchar_t";
        case 's': return "short";
        case 't': return "unsigned short";
        case 'i': return "int";
        case 'j': return "unsigned int";
        case 'l': return "long";
        case 'm': return "unsigned long";
        case 'x': return "long long";
        case 'y': return "unsigned long long";
        case 'f': return "float";
        case 'd': return "double";
        case 'e': return "long double";
        default: ok = false; return "";
        }
    }

    std::string run() {
        if (s.compare(0, 2, "_Z") != 0) {
            return ""; // not an Itanium-mangled name
        }
        i = 2;
        std::string name;
        if (peek() == 'N') {
            name = nested_name();
        } else if (std::isdigit((unsigned char)peek())) {
            name = source_name();
            if (peek() == 'I') {
                name += template_args();
            }
        } else {
            return "";
        }
        if (!ok) {
            return "";
        }
        // Parse the parameter types (best-effort: on failure show "(...)").
        std::vector<std::string> params;
        size_t save = i;
        bool params_ok = true;
        while (peek()) {
            std::string t = type();
            if (!ok) {
                params_ok = false;
                break;
            }
            params.push_back(t);
        }
        if (!params_ok) {
            ok = true;
            i = save;
            return name + "(...)";
        }
        if (params.size() == 1 && params[0] == "void") {
            params.clear();
        }
        std::string out = name + "(";
        for (size_t k = 0; k < params.size(); k++) {
            out += (k ? ", " : "") + params[k];
        }
        return out + ")";
    }
};

std::string itanium_demangle(const std::string& name) {
    Demangler d(name);
    std::string r = d.run();
    return d.ok ? r : std::string();
}
} // namespace

std::string demangle(const std::string& name) {
#ifdef BADA_HAVE_CXXABI
    // Guest symbols use the Itanium C++ ABI mangling (GCC/Clang). Prefer the real
    // demangler when available (Linux); MSVC lacks it, so fall back to our own.
    int status = 0;
    char* d = abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status);
    if (status == 0 && d) {
        std::string r(d);
        free(d);
        return r;
    }
#endif
    std::string r = itanium_demangle(name);
    return r.empty() ? name : r;
}

void init_dispatch() {
    register_libc();
    register_gl();
    register_osp();
    register_io(); // after osp: real ByteBuffer/File override the audio stubs
    register_stdcxx();
    printf("[hle] %zu handlers registered\n", g_handlers.size());
}

// Heuristic: an Itanium constructor mangling has the C1/C2/C3 (complete/base/
// allocating ctor) marker closing the nested name, i.e. "C1E"/"C2E"/"C3E".
static bool is_ctor_name(const std::string& n) {
    return n.find("C1E") != std::string::npos || n.find("C2E") != std::string::npos ||
           n.find("C3E") != std::string::npos;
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
    // Unhandled constructor: leave a valid no-op vtable on `this` (r0) and return
    // it, so a later virtual call on the object lands on a no-op instead of
    // jumping through an uninitialized vtable (e.g. Asphalt's Slider/OverlayPanel
    // built by BVideoPlayer -> wild PC). Mirrors stub_ctor for registered stubs.
    if (is_ctor_name(name)) {
        uint32_t self = cpu.reg(UC_ARM_REG_R0);
        if (self) {
            cpu.write_u32(self, cpu.noop_vtable());
        }
        cpu.set_ret32(self);
        return;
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
