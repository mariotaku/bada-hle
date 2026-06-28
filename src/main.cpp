// Keep our own int main(): don't let SDL #define main -> SDL_main (which would
// require linking SDL2main and a WinMain shim). We call SDL_SetMainReady() below.
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <SDL2/SDL_opengl.h>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <cxxopts.hpp>
#include <pugixml.hpp>
#include "control.h"
#include "cpu.h"
#include "elf_loader.h"
#include "hle/dispatch.h"
namespace fs = std::filesystem;

// ---- stdin command interface (for scripted control: screenshots, quit) ----
// A reader thread blocks on std::cin and queues whole lines; the frame loop
// drains them without blocking. Commands: "screenshot [path]" / "shot [path]",
// "quit". Lets a driver capture the live framebuffer deterministically.
namespace {
std::mutex g_cmd_mtx;
std::deque<std::string> g_cmds;

void stdin_reader() {
    std::string line;
    while (std::getline(std::cin, line)) {
        std::lock_guard<std::mutex> lk(g_cmd_mtx);
        g_cmds.push_back(line);
    }
}
bool pop_cmd(std::string& out) {
    std::lock_guard<std::mutex> lk(g_cmd_mtx);
    if (g_cmds.empty()) {
        return false;
    }
    out = std::move(g_cmds.front());
    g_cmds.pop_front();
    return true;
}

// ---- control-server request marshaling ----
// Commands from the TCP control server (control.cpp) must run on the main/GL
// thread (they touch GL and re-enter the guest). The server thread enqueues a
// request and blocks until the frame loop processes it, then gets the reply.
struct CtlReq {
    std::string cmd;
    std::string reply;
    bool done = false;
    std::mutex m;
    std::condition_variable cv;
};
std::deque<CtlReq*> g_ctl_q;
std::mutex g_ctl_mtx;

std::string control_exec(const std::string& cmd) { // runs on the server thread
    CtlReq req;
    req.cmd = cmd;
    {
        std::lock_guard<std::mutex> lk(g_ctl_mtx);
        g_ctl_q.push_back(&req);
    }
    std::unique_lock<std::mutex> lk(req.m);
    req.cv.wait(lk, [&] { return req.done; });
    return req.reply;
}

// Write a surface to disk, picking the encoder from the path's extension:
//   .png -> IMG_SavePNG, .jpg/.jpeg -> IMG_SaveJPG (quality 90), else SDL_SaveBMP.
// Returns 0 on success (matching SDL's convention). PNG/JPG come from SDL2_image.
static int save_surface(SDL_Surface* s, const std::string& path) {
    std::string ext;
    if (auto dot = path.find_last_of('.'); dot != std::string::npos) {
        ext = path.substr(dot + 1);
        for (char& ch : ext) {
            ch = (char)tolower((unsigned char)ch);
        }
    }
    if (ext == "png") {
        return IMG_SavePNG(s, path.c_str());
    }
    if (ext == "jpg" || ext == "jpeg") {
        return IMG_SaveJPG(s, path.c_str(), 90);
    }
    return SDL_SaveBMP(s, path.c_str());
}

// Read the on-screen (front) framebuffer and save it. The output format follows
// the path extension (.png/.jpg/.bmp); see save_surface.
std::string save_screenshot(SDL_Window* win, const std::string& path) {
    int w = 0, h = 0;
    SDL_GL_GetDrawableSize(win, &w, &h);
    if (w <= 0 || h <= 0) {
        return "no drawable";
    }
    std::vector<uint8_t> px((size_t)w * h * 4);
    glReadBuffer(GL_FRONT); // what's actually displayed (post-swap)
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glReadBuffer(GL_BACK);
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ABGR8888);
    if (!s) {
        return std::string("surface alloc failed: ") + SDL_GetError();
    }
    for (int y = 0; y < h; y++) { // GL origin is bottom-left -> flip to top-left
        memcpy((uint8_t*)s->pixels + (size_t)y * s->pitch,
               px.data() + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4);
    }
    bool ok = save_surface(s, path) == 0;
    SDL_FreeSurface(s);
    char buf[512];
    snprintf(buf, sizeof buf, "%s %dx%d -> %s", ok ? "saved" : "save FAILED", w, h, path.c_str());
    return buf;
}

// Read back a host texture object's level-0 image (as RGBA8) and save it as BMP.
// Lets us tell whether a texture *uploaded* correctly vs. fails to *draw*.
std::string dump_texture(const std::string& arg) {
    int id = atoi(arg.c_str());
    std::string path = "tex.bmp";
    if (auto sp = arg.find(' '); sp != std::string::npos) {
        path = arg.substr(sp + 1);
    }
    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
    glBindTexture(GL_TEXTURE_2D, (GLuint)id);
    GLint w = 0, h = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
    char buf[512];
    if (w <= 0 || h <= 0) {
        glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
        snprintf(buf, sizeof buf, "tex %d has no level-0 image", id);
        return buf;
    }
    std::vector<uint8_t> px((size_t)w * h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ABGR8888);
    if (!s) {
        return "surface alloc failed";
    }
    memcpy(s->pixels, px.data(), px.size());
    bool ok = save_surface(s, path) == 0;
    SDL_FreeSurface(s);
    snprintf(buf, sizeof buf, "tex %d %dx%d -> %s%s", id, w, h, path.c_str(), ok ? "" : " (FAILED)");
    return buf;
}

// ---- touch injection via the Bada event path (FruitNinja) ----
// We deliver touches exactly as bada would: by calling the app form's
// ITouchEventListener overrides GlesForm::OnTouchPressed/Moved/Released(source,
// currentPosition, touchInfo). The form's TransformTouchPos scales the Point
// (device px -> logical) and forwards to Mortar::Touch; the only TouchEventInfo
// method it calls is GetPointId() (an Osp import whose default HLE stub returns
// 0 = a valid point id). Addresses are resolved by symbol name (see main()).
enum TouchKind { TK_PRESSED = 0, TK_MOVED = 1, TK_RELEASED = 2 };

uint32_t g_glesform = 0;                       // GlesForm `this` (from its ctor)
uint32_t g_on[3] = {0, 0, 0};                  // OnTouchPressed/Moved/Released addrs
uint32_t g_pt_obj = 0;                          // guest Osp::Graphics::Point (x@+4, y@+8)
uint32_t g_ti_obj = 0;                          // guest TouchEventInfo (dummy)
bool g_mouse_down = false;

struct GestureStep {
    int x, y, kind;
};
std::deque<GestureStep> g_gesture; // scripted multi-point gesture, one step/frame

// Deliver one touch event through the bada listener. wx,wy are window pixels.
void feed_touch(Cpu& cpu, SDL_Window* win, int kind, int wx, int wy) {
    if (!g_glesform || !g_on[kind] || !g_pt_obj) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            printf("[touch] ignored: GlesForm/handlers not captured (non-FruitNinja?)\n");
        }
        return;
    }
    int ww = 800, wh = 480;
    SDL_GetWindowSize(win, &ww, &wh);
    // window px -> device px (800x480) -- TransformTouchPos applies the rest.
    int dx = (int)((float)wx * 800.0f / (float)(ww ? ww : 800));
    int dy = (int)((float)wy * 480.0f / (float)(wh ? wh : 480));
    cpu.write_u32(g_pt_obj, 0);
    cpu.write_u32(g_pt_obj + 4, (uint32_t)dx); // Osp::Graphics::Point.x (@+4)
    cpu.write_u32(g_pt_obj + 8, (uint32_t)dy); // Osp::Graphics::Point.y (@+8)
    cpu.write_u32(g_pt_obj + 12, 0);
    uint32_t ret = 0;
    // OnTouch*(this=form, source=form, &currentPosition, &touchInfo)
    cpu.run_guest(g_on[kind], {g_glesform, g_glesform, g_pt_obj, g_ti_obj}, ret);
}

// ---- function argument tracer (stdin: "args <func> <types> [count]") ----
// Arms a patch on a guest function so the next N calls print their arguments.
// Each char of <types> is one argument, in order:
//   i=int  u=uint  x/p=hex pointer  f=float  s=C-string  b=bool
// Per the AAPCS hard-float ABI, integer/pointer args (r0-r3, then stack) and
// float args (s0..) are counted independently -- e.g. a member fn that takes
// (this, uint, bool, float, float, float) is "pubfff".
struct ArgTrace {
    std::string types;
    int remaining;
};
std::map<uint32_t, ArgTrace> g_arg_traces;

bool arg_trace_fn(Cpu& c) {
    uint32_t pc = c.reg(UC_ARM_REG_PC) & ~1u;
    auto it = g_arg_traces.find(pc);
    if (it == g_arg_traces.end() || it->second.remaining <= 0) {
        return false; // not armed -> run the function normally
    }
    std::string out;
    char buf[256];
    int ii = 0, fi = 0; // independent integer / float arg counters
    for (size_t k = 0; k < it->second.types.size(); k++) {
        if (k) {
            out += ", ";
        }
        switch (it->second.types[k]) {
        case 'f': snprintf(buf, sizeof buf, "%g", c.argf32(fi++)); break;
        case 'i': snprintf(buf, sizeof buf, "%d", (int)c.arg32(ii++)); break;
        case 'u': snprintf(buf, sizeof buf, "%u", c.arg32(ii++)); break;
        case 'b': snprintf(buf, sizeof buf, "%s", c.arg32(ii++) ? "true" : "false"); break;
        case 's': {
            uint32_t p = c.arg32(ii++);
            snprintf(buf, sizeof buf, "0x%x \"%s\"", p, p ? c.read_cstr(p, 120).c_str() : "");
            break;
        }
        default: snprintf(buf, sizeof buf, "0x%x", c.arg32(ii++)); break; // x/p/unknown
        }
        out += buf;
    }
    printf("[args] 0x%x(%s)\n", pc, out.c_str());
    it->second.remaining--;
    return false; // let the real function run
}

// Resolve a target to a guest address. The base is a literal (0xHEX or decimal,
// anything starting with a digit) or a symbol -- exact match first (FUNC or data
// OBJECT), then first FUNC whose mangled name contains the substring. An optional
// "+off" or "-off" suffix (hex or decimal) is added, e.g. "OnTouchMoved+0x4" or
// "0x80001000+24". Returns 0 if the base can't be resolved.
uint32_t resolve_addr(Cpu& cpu, const std::string& tok) {
    std::string base = tok;
    long long off = 0;
    size_t op = tok.find_first_of("+-");
    if (op != std::string::npos && op > 0) {
        base = tok.substr(0, op);
        long long mag = strtoll(tok.c_str() + op + 1, nullptr, 0);
        off = (tok[op] == '-') ? -mag : mag;
    }
    uint32_t a = 0;
    if (!base.empty() && base[0] >= '0' && base[0] <= '9') {
        a = (uint32_t)strtoul(base.c_str(), nullptr, 0); // 0x.. (hex) or decimal
    } else if (cpu.img) {
        a = cpu.img->resolve(base);
        if (!a) {
            a = cpu.img->resolve_contains(base);
        }
    }
    return a ? (uint32_t)((long long)a + off) : 0;
}

// Run one command line and return a reply string (sent to the control client and
// echoed to the console for stdin). Sets quit=true if the command asked to exit.
std::string run_command(Cpu& cpu, SDL_Window* win, std::string c, bool& quit) {
    quit = false;
    if (c.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        c.erase(0, 3); // strip a leading UTF-8 BOM (some stdin writers emit one)
    }
    size_t lead = c.find_first_not_of(" \t");
    if (lead != std::string::npos) {
        c.erase(0, lead);
    }
    while (!c.empty() && (c.back() == '\r' || c.back() == ' ' || c.back() == '\t')) {
        c.pop_back();
    }
    size_t sp = c.find(' ');
    std::string verb = c.substr(0, sp);
    std::string arg = (sp == std::string::npos) ? "" : c.substr(sp + 1);
    char buf[256];

    if (verb.empty()) {
        return "";
    } else if (verb == "screenshot" || verb == "shot") {
        return save_screenshot(win, arg.empty() ? "screenshot.bmp" : arg);
    } else if (verb == "dumptex") {
        return dump_texture(arg);
    } else if (verb == "touch") {
        char sub[16] = {0};
        int x = 0, y = 0;
        if (sscanf(arg.c_str(), "%15s %d %d", sub, &x, &y) < 1) {
            return "usage: touch down|move|up x y";
        }
        int kind = strcmp(sub, "up") == 0     ? TK_RELEASED
                   : strcmp(sub, "move") == 0 ? TK_MOVED
                                              : TK_PRESSED;
        feed_touch(cpu, win, kind, x, y);
        return "ok";
    } else if (verb == "gesture") {
        std::vector<int> pts;
        std::istringstream is(arg);
        int v;
        while (is >> v) {
            pts.push_back(v);
        }
        size_t n = pts.size() / 2;
        g_gesture.clear();
        for (size_t i = 0; i < n; i++) {
            int kind = (i == 0) ? TK_PRESSED : (i == n - 1) ? TK_RELEASED : TK_MOVED;
            g_gesture.push_back({pts[2 * i], pts[2 * i + 1], kind});
        }
        if (n == 1) {
            g_gesture.push_back({pts[0], pts[1], TK_RELEASED}); // single point = tap
        }
        snprintf(buf, sizeof buf, "queued %zu point(s)", n);
        return buf;
    } else if (verb == "args") {
        // args <func|0xADDR> <types> [count]
        char fn[192] = {0}, types[64] = {0};
        int count = 1;
        if (sscanf(arg.c_str(), "%191s %63s %d", fn, types, &count) < 2) {
            return "usage: args <func|0xADDR> <types> [count]";
        }
        uint32_t addr = resolve_addr(cpu, fn);
        if (!addr) {
            return std::string("function not found: ") + fn;
        }
        bool fresh = g_arg_traces.find(addr) == g_arg_traces.end();
        g_arg_traces[addr] = {types, count};
        if (fresh) {
            cpu.patch(addr, arg_trace_fn);
        }
        snprintf(buf, sizeof buf, "armed 0x%x types=%s count=%d", addr, types, count);
        return buf;
    } else if (verb == "trace") {
        // trace on [filter] | trace off  -- live-log every dispatched guest call
        // whose name contains <filter> (empty = all). Global form of `args`;
        // `trace off` unregisters it. Output is "[trace] <name>" on the console.
        char sub[16] = {0}, filt[192] = {0};
        int n = sscanf(arg.c_str(), "%15s %191s", sub, filt);
        if (n >= 1 && strcmp(sub, "off") == 0) {
            hle::set_trace(false, "");
            snprintf(buf, sizeof buf, "trace off (%llu call(s) logged)",
                     (unsigned long long)hle::trace_count());
            return buf;
        }
        if (n >= 1 && strcmp(sub, "on") == 0) {
            hle::set_trace(true, n >= 2 ? filt : "");
            if (n >= 2) {
                snprintf(buf, sizeof buf, "trace on filter=%s", filt);
            } else {
                snprintf(buf, sizeof buf, "trace on (all calls)");
            }
            return buf;
        }
        return "usage: trace on [filter] | trace off";
    } else if (verb == "addr" || verb == "resolve") {
        // addr <symbol|0xADDR>[+/-off]  -> resolved guest address (hex).
        // The inverse of peek: peek reads the value AT an address, this finds
        // the address of a symbol (so you can feed it to peek/poke/call/args).
        char tok[192] = {0};
        if (sscanf(arg.c_str(), "%191s", tok) != 1) {
            return "usage: addr <symbol|0xADDR>[+/-off]";
        }
        uint32_t addr = resolve_addr(cpu, tok);
        if (!addr) {
            return std::string("not found: ") + tok;
        }
        snprintf(buf, sizeof buf, "0x%x", addr);
        return buf;
    } else if (verb == "peek") {
        // peek <addr|symbol> <len>  -> hex
        char tok[192] = {0};
        uint32_t len = 0;
        if (sscanf(arg.c_str(), "%191s %u", tok, &len) != 2) {
            return "usage: peek <addr|symbol> <len>";
        }
        uint32_t addr = resolve_addr(cpu, tok);
        if (!addr) {
            return std::string("not found: ") + tok;
        }
        if (len > 4096) {
            len = 4096;
        }
        std::vector<uint8_t> b(len);
        cpu.read_mem(addr, b.data(), len);
        std::string out;
        for (uint32_t i = 0; i < len; i++) {
            snprintf(buf, sizeof buf, "%02x", b[i]);
            out += buf;
        }
        return out;
    } else if (verb == "poke") {
        // poke <addr|symbol> <hexbytes>
        char tok[192] = {0}, hx[8192] = {0};
        if (sscanf(arg.c_str(), "%191s %8191s", tok, hx) != 2) {
            return "usage: poke <addr|symbol> <hexbytes>";
        }
        uint32_t addr = resolve_addr(cpu, tok);
        if (!addr) {
            return std::string("not found: ") + tok;
        }
        std::vector<uint8_t> b;
        for (size_t i = 0; hx[i] && hx[i + 1]; i += 2) {
            unsigned byte = 0;
            sscanf(hx + i, "%2x", &byte);
            b.push_back((uint8_t)byte);
        }
        cpu.write_mem(addr, b.data(), (uint32_t)b.size());
        snprintf(buf, sizeof buf, "wrote %zu byte(s) @ 0x%x", b.size(), addr);
        return buf;
    } else if (verb == "call") {
        // call <func|0xADDR> [intarg ...]   (integer/pointer args only)
        std::istringstream is(arg);
        std::string fn;
        is >> fn;
        if (fn.empty()) {
            return "usage: call <func|0xADDR> [intarg ...]";
        }
        uint32_t addr = resolve_addr(cpu, fn);
        if (!addr) {
            return "function not found: " + fn;
        }
        std::vector<uint32_t> a;
        std::string t;
        while (is >> t) {
            a.push_back((uint32_t)strtoul(t.c_str(), nullptr, 0));
        }
        uint32_t r = 0;
        bool ok = cpu.run_guest(addr, a, r);
        snprintf(buf, sizeof buf, "%s r0=0x%x (%d)", ok ? "ok" : "FAULT", r, (int)r);
        return buf;
    } else if (verb == "quit" || verb == "q") {
        quit = true;
        return "bye";
    }
    return "unknown: " + verb;
}
} // namespace

// Find the app's executable (Bin/*.exe) inside a package directory.
static std::string find_exe(const std::string& binDir) {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(binDir, ec)) {
        if (e.path().extension() == ".exe") {
            return e.path().string();
        }
    }
    return "";
}

// Read the AppId from the package manifest (Info/Appinfo.sys: AppId="...";
// Info/manifest.xml: <Id>...</Id>).
// Read the package AppId from the Info/ metadata via a real XML parser. Sources,
// in priority order: Appinfo.sys (<Application AppId="...">), manifest.xml
// (<Manifest><Id>...</Id>). Returns "" if none parse / lack an id.
static std::string read_appid(const std::string& root) {
    pugi::xml_document doc;
    if (doc.load_file((root + "/Info/Appinfo.sys").c_str())) {
        if (auto id = doc.child("Application").attribute("AppId")) {
            return id.value();
        }
    }
    if (doc.load_file((root + "/Info/manifest.xml").c_str())) {
        if (auto id = doc.child("Manifest").child("Id")) {
            return id.child_value();
        }
    }
    return "";
}

// Walk up from an exe path to the directory containing Signature.xml; if none is
// found (a bare exe with no package), fall back to the exe's own directory.
static std::string find_root(const std::string& exe) {
    auto s0 = exe.find_last_of("/\\");
    std::string exedir = (s0 == std::string::npos) ? "." : exe.substr(0, s0);
    std::string p = exe;
    for (int up = 0; up < 8; up++) {
        auto s = p.find_last_of("/\\");
        if (s == std::string::npos) {
            break;
        }
        p = p.substr(0, s);
        std::error_code ec;
        if (fs::exists(p + "/Signature.xml", ec)) {
            return p;
        }
    }
    return exedir;
}

// Bada device screen (Samsung Wave-class): 480x800 portrait. FruitNinja renders
// 480x320 landscape, rotated 90 deg on-device. We open the real device size.
static const int DEV_W = 480;
static const int DEV_H = 800;

int main(int argc, char** argv) {
    setbuf(stdout, nullptr); // unbuffered so piped logs appear immediately
    // CLI: bada-hle <app-dir-or-exe> [AppId] [maxFrames] [--locale xx[_CC]]
    //   <app-dir>  : a bada package directory (has Signature.xml) -> resolves the
    //                exe (Bin/*.exe) and AppId (Info/Appinfo.sys) automatically.
    //   <exe>      : a bare .exe (e.g. the GlesCube sample, no package).
    // AppId/maxFrames stay positional for back-compat; --app-id/--max-frames also
    // work. --locale (or env BADA_LOCALE) overrides the reported system language.
    cxxopts::Options opts("bada-hle", "Samsung bada high-level emulator");
    opts.add_options()                                                                    //
        ("input", "bada package dir or bare .exe", cxxopts::value<std::string>())          //
        ("a,app-id", "AppId override", cxxopts::value<std::string>()->default_value(""))   //
        ("f,max-frames", "stop after N frames (0 = run until window close)",
         cxxopts::value<int>()->default_value("0"))                                        //
        ("l,locale", "system locale override, e.g. fre or fre_FR (or env BADA_LOCALE)",
         cxxopts::value<std::string>()->default_value(""))   //
        ("h,help", "show this help");
    opts.parse_positional({"input", "app-id", "max-frames"});
    opts.positional_help("<app-dir-or-exe> [AppId] [maxFrames]");

    std::string input, appid, locale;
    int max_frames = 0;
    try {
        auto res = opts.parse(argc, argv);
        if (res.count("help") || !res.count("input")) {
            printf("%s\n", opts.help().c_str());
            return res.count("help") ? 0 : 2;
        }
        input = res["input"].as<std::string>();
        appid = res["app-id"].as<std::string>();
        max_frames = res["max-frames"].as<int>();
        locale = res["locale"].as<std::string>();
    } catch (const std::exception& e) {
        printf("arg error: %s\n%s\n", e.what(), opts.help().c_str());
        return 2;
    }
    if (locale.empty()) {
        if (const char* e = getenv("BADA_LOCALE")) {
            locale = e;
        }
    }
    hle::set_locale(locale); // no-op when empty -> keeps the eng/US default

    std::string exe, root;
    std::error_code dec;
    if (fs::is_directory(input, dec)) {
        root = input;
        while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) {
            root.pop_back();
        }
        exe = find_exe(root + "/Bin");
        if (exe.empty()) {
            printf("no .exe found in %s/Bin\n", root.c_str());
            return 1;
        }
        if (appid.empty()) {
            appid = read_appid(root);
        }
    } else {
        exe = input;
        root = find_root(exe);
    }
    if (appid.empty()) {
        appid = "52469ud106";
    }
    printf("[boot] exe=%s\n[boot] package=%s AppId=%s frames=%s\n", exe.c_str(), root.c_str(),
           appid.c_str(), max_frames ? std::to_string(max_frames).c_str() : "infinite");

    // ---- SDL window + GL context (compatibility profile for fixed-function) ----
    SDL_SetMainReady(); // we used SDL_MAIN_HANDLED; tell SDL the entry point ran
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        printf("SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 16);
    std::string exe_name = exe.substr(exe.find_last_of("/\\") + 1);
    std::string base_title = "bada-hle [" + exe_name + "]";
    SDL_Window* win = SDL_CreateWindow(base_title.c_str(), SDL_WINDOWPOS_CENTERED,
                                       SDL_WINDOWPOS_CENTERED, DEV_W, DEV_H, SDL_WINDOW_OPENGL);
    if (!win) {
        printf("SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GLContext glctx = SDL_GL_CreateContext(win);
    if (!glctx) {
        printf("SDL_GL_CreateContext: %s\n", SDL_GetError());
        return 1;
    }
    printf("[gl] vendor=%s renderer=%s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER));
    printf("[gl] version=%s glsl=%s\n", glGetString(GL_VERSION), glGetString(GL_SHADING_LANGUAGE_VERSION));
    {
        int pf = 0;
        SDL_GL_GetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, &pf);
        printf("[gl] profile=%s\n", pf == SDL_GL_CONTEXT_PROFILE_COMPATIBILITY ? "compat" : pf == SDL_GL_CONTEXT_PROFILE_CORE ? "core"
                                                                                                                              : "es/other");
    }
    hle::gl_set_window(win); // sglSwapBuffers -> SDL_GL_SwapWindow

    // Clear once so the window is visibly alive before we start the guest.
    glClearColor(0.1f, 0.1f, 0.12f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    SDL_GL_SwapWindow(win);

    // ---- Load the bada executable ----
    ElfImage img;
    std::string err;
    if (!img.load(exe, err)) {
        printf("load failed: %s\n", err.c_str());
        return 1;
    }

    Cpu cpu;
    if (!cpu.init(img, err)) {
        printf("cpu init failed: %s\n", err.c_str());
        return 1;
    }

    hle::set_package_root(root);

    if (exe.find("FruitNinja") != std::string::npos) {
        // The TTF glyph-atlas page's texture ([page+0x40]) comes out garbage
        // (atlas/texture subsystem not fully wired). Skip *garbage* atlas
        // textures so the draw continues (text without glyph texture) rather
        // than deref a bad pointer; valid (heap) textures run unchanged.
        cpu.patch(0x259290, [](Cpu& c) -> bool { // TextureAtlasPage::GetTexture
            uint32_t tex = c.read_u32(c.reg(UC_ARM_REG_R1) + 0x40);
            if (tex >= 0x80000000u && tex < 0x88000000u) {
                return false;
            }
            uint32_t out = c.reg(UC_ARM_REG_R0);
            c.write_u32(out, 0); // null SmartPtr -> caller skips texture
            c.set_ret32(out);
            return true;
        });
        // Touch: resolve the bada listener entries by symbol name, capture the
        // GlesForm instance from its ctor, and allocate the Point + TouchEventInfo
        // arguments. Host mouse / scripted gestures then call OnTouch* (feed_touch).
        g_on[TK_PRESSED] = img.resolve(
            "_ZN8GlesForm14OnTouchPressedERKN3Osp2Ui7ControlERKNS0_8Graphics5PointERKNS1_14TouchEventInfoE");
        g_on[TK_MOVED] = img.resolve(
            "_ZN8GlesForm12OnTouchMovedERKN3Osp2Ui7ControlERKNS0_8Graphics5PointERKNS1_14TouchEventInfoE");
        g_on[TK_RELEASED] = img.resolve(
            "_ZN8GlesForm15OnTouchReleasedERKN3Osp2Ui7ControlERKNS0_8Graphics5PointERKNS1_14TouchEventInfoE");
        g_pt_obj = cpu.alloc(16); // Osp::Graphics::Point (x@+4, y@+8)
        g_ti_obj = cpu.alloc(16); // dummy TouchEventInfo (only GetPointId() is called)
        uint32_t gctor = img.resolve("_ZN8GlesFormC1EP10FruitNinja");
        if (gctor) {
            cpu.patch(gctor, [](Cpu& c) -> bool {
                if (!g_glesform) {
                    g_glesform = c.reg(UC_ARM_REG_R0);
                    printf("[touch] GlesForm @ 0x%x\n", g_glesform);
                }
                return false; // run the real ctor
            });
        }
        printf("[touch] OnTouch P/M/R=0x%x/0x%x/0x%x ctor=0x%x\n", g_on[0], g_on[1], g_on[2],
               gctor);
    }

    // ---- Run static constructors ----
    printf("\n[boot] running %zu init_array constructors...\n", img.init_array.size());
    cpu.run_init_array();

    // ---- Build argv and call OspMain (the real bada entry; e_entry is bogus) ----
    // OspMain elf_hash()es argv[0][44..54) against the AppId and bails on mismatch.
    std::string path(44, '/');
    path[1] = 'm'; // != 'O' so OspMain takes the offset-44 branch
    path += appid; // 10-char AppId at offset 44 -> elf_hash must match
    path += "/Bin/app";
    uint32_t path_len = (uint32_t)(path.size() + 1); // small, fixed-form path
    uint32_t str_addr = cpu.alloc(path_len);
    cpu.write_mem(str_addr, path.c_str(), path_len);
    uint32_t argv_addr = cpu.alloc(8);
    cpu.write_u32(argv_addr, str_addr); // argv[0]
    cpu.write_u32(argv_addr + 4, 0);    // argv[1] = NULL

    uint32_t ospmain = img.resolve("OspMain");
    printf("[boot] calling OspMain 0x%x (argv[0]=\"%s\") ...\n", ospmain, path.c_str());
    uint32_t ret = 0;
    bool ok = cpu.run_guest(ospmain, {1, argv_addr}, ret);
    printf("[boot] OspMain returned ok=%d r0=0x%x\n", ok, ret);

    // ---- Application lifecycle (host-driven; Execute handed control back) ----
    if (cpu.exec_requested) {
        printf("\n[boot] factory (app CreateInstance) ...\n");
        uint32_t app = 0;
        cpu.run_guest(cpu.exec_factory, {}, app);
        cpu.app_instance = app;
        printf("[boot] app instance = 0x%x\n", app);

        // OnAppInitializing(AppRegistry&) -- the big init (UI/GL/resources).
        // Match by signature substring so any app subclass works (not just FruitNinja).
        uint32_t reg = cpu.make_stub_object(128); // dummy AppRegistry w/ no-op vtable
        uint32_t oai = img.resolve_contains("17OnAppInitializingERN3Osp3App11AppRegistryE");
        printf("[boot] OnAppInitializing 0x%x(app=0x%x) ...\n", oai, app);
        uint32_t r = 0;
        bool ok2 = cpu.run_guest(oai, {app, reg}, r);
        printf("[boot] OnAppInitializing ok=%d -> %u\n", ok2, r);
        if (!ok2) {
            printf("[boot] init faulted; not entering frame loop\n");
            hle::dump_stats();
            return 0;
        }

        // ---- Timer-driven frame loop: each frame = one OnTimerExpired -> Draw ----
        uint32_t ote = img.resolve_contains("14OnTimerExpiredE");
        printf("[boot] OnTimerExpired @ 0x%x -- entering frame loop\n", ote);
        std::thread(stdin_reader).detach(); // scriptable: "screenshot <path>" / "quit"
        if (const char* cp = getenv("BADA_CONTROL_PORT")) { // localhost TCP control server
            start_control_server(atoi(cp), control_exec);
        }
        const uint32_t kFrameMs = 16; // ~60 fps target
        int frames = 0;
        uint32_t fps_t0 = SDL_GetTicks(); // window-title FPS counter
        int fps_frames = 0;
        uint32_t busy_ms = 0; // accumulated per-frame work time (diag)
        for (bool running = true; running;) {
            uint32_t frame_start = SDL_GetTicks();
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    running = false;
                } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                    g_mouse_down = true;
                    feed_touch(cpu, win, TK_PRESSED, ev.button.x, ev.button.y);
                } else if (ev.type == SDL_MOUSEMOTION && g_mouse_down) {
                    feed_touch(cpu, win, TK_MOVED, ev.motion.x, ev.motion.y);
                } else if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT) {
                    g_mouse_down = false;
                    feed_touch(cpu, win, TK_RELEASED, ev.button.x, ev.button.y);
                }
            }
            std::string cmd;
            while (pop_cmd(cmd)) { // stdin commands
                bool q = false;
                std::string r = run_command(cpu, win, cmd, q);
                if (!r.empty()) {
                    printf("%s\n", r.c_str());
                }
                running = running && !q;
            }
            for (;;) { // control-server commands (run here, reply to the client)
                CtlReq* req = nullptr;
                {
                    std::lock_guard<std::mutex> lk(g_ctl_mtx);
                    if (!g_ctl_q.empty()) {
                        req = g_ctl_q.front();
                        g_ctl_q.pop_front();
                    }
                }
                if (!req) {
                    break;
                }
                bool q = false;
                req->reply = run_command(cpu, win, req->cmd, q);
                {
                    std::lock_guard<std::mutex> lk(req->m);
                    req->done = true;
                }
                req->cv.notify_one();
                running = running && !q;
            }
            if (!g_gesture.empty()) { // play one scripted gesture step per frame
                GestureStep st = g_gesture.front();
                g_gesture.pop_front();
                feed_touch(cpu, win, st.kind, st.x, st.y);
            }
            if (ote) { // OnTimerExpired self-arms the timer and calls Draw()
                uint32_t rr = 0;
                if (!cpu.run_guest(ote, {cpu.app_instance, cpu.timer_obj}, rr)) {
                    break;
                }
            } else {
                glClear(GL_COLOR_BUFFER_BIT);
                SDL_GL_SwapWindow(win);
            }
            hle::player_pump(cpu); // signal no-op video clips as ended (intro skip)
            if (++frames == 1) {
                printf("[boot] first frame drawn\n");
            }
            // Pace to ~60 fps: sleep only the time left in this frame's budget,
            // not a flat 16 ms on top of the work (which capped us at ~45 fps).
            uint32_t work = SDL_GetTicks() - frame_start;
            busy_ms += work;
            if (work < kFrameMs) {
                SDL_Delay(kFrameMs - work);
            }
            if (uint32_t dt = SDL_GetTicks() - fps_t0; ++fps_frames, dt >= 500) {
                char title[256];
                snprintf(title, sizeof title, "%s %dfps (%.1fms cpu)", base_title.c_str(),
                         (int)(fps_frames * 1000.0 / dt + 0.5), (double)busy_ms / fps_frames);
                SDL_SetWindowTitle(win, title);
                fps_t0 += dt;
                fps_frames = 0;
                busy_ms = 0;
            }
            if (max_frames && frames >= max_frames) {
                running = false;
            }
        }
        printf("[boot] rendered %d frames\n", frames);
    }

    hle::dump_stats();
    SDL_GL_DeleteContext(glctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
