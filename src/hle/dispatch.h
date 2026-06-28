#pragma once
#include <string>

class Cpu;

namespace hle {

using Handler = void (*)(Cpu&);

void register_handler(const char* name, Handler h);
void init_dispatch(); // wires up libc/gl/osp tables
void call(const std::string& name, Cpu& cpu);
void dump_stats(); // viability report: call counts

// Runtime call trace: when on, every dispatched guest symbol whose (mangled)
// name contains `filter` is logged live to the console (empty filter = all).
// The global, toggleable counterpart to the per-function `args` tracer.
void set_trace(bool on, const std::string& filter);
uint64_t trace_count(); // # of calls logged since the last set_trace(true, ...)

// per-module registration
void register_libc();
void register_gl();
void register_osp();
void register_io();
void register_stdcxx();
void set_package_root(const std::string& root); // .../FruitNinjaBada

std::string demangle(const std::string& name);

void gl_set_window(void* sdl_window); // for sglSwapBuffers -> SDL_GL_SwapWindow

} // namespace hle
