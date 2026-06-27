// Keep our own int main(): don't let SDL #define main -> SDL_main (which would
// require linking SDL2main and a WinMain shim). We call SDL_SetMainReady() below.
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <SDL2/SDL_opengl.h>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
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

// Read the on-screen (front) framebuffer and save it as a BMP via SDL.
void save_screenshot(SDL_Window* win, const std::string& path) {
    int w = 0, h = 0;
    SDL_GL_GetDrawableSize(win, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    std::vector<uint8_t> px((size_t)w * h * 4);
    glReadBuffer(GL_FRONT); // what's actually displayed (post-swap)
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glReadBuffer(GL_BACK);
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ABGR8888);
    if (!s) {
        printf("[shot] surface alloc failed: %s\n", SDL_GetError());
        return;
    }
    for (int y = 0; y < h; y++) { // GL origin is bottom-left -> flip to top-left
        memcpy((uint8_t*)s->pixels + (size_t)y * s->pitch,
               px.data() + (size_t)(h - 1 - y) * w * 4, (size_t)w * 4);
    }
    printf(SDL_SaveBMP(s, path.c_str()) == 0 ? "[shot] saved %dx%d -> %s\n"
                                             : "[shot] save FAILED %dx%d -> %s\n",
           w, h, path.c_str());
    SDL_FreeSurface(s);
}

// Read back a host texture object's level-0 image (as RGBA8) and save it as BMP.
// Lets us tell whether a texture *uploaded* correctly vs. fails to *draw*.
void dump_texture(const std::string& arg) {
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
    if (w <= 0 || h <= 0) {
        printf("[dumptex] tex %d has no level-0 image\n", id);
        glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
        return;
    }
    std::vector<uint8_t> px((size_t)w * h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ABGR8888);
    if (s) {
        memcpy(s->pixels, px.data(), px.size());
        SDL_SaveBMP(s, path.c_str());
        SDL_FreeSurface(s);
        printf("[dumptex] tex %d %dx%d -> %s\n", id, w, h, path.c_str());
    }
}

// Handle one command line; returns false if it asked to quit.
bool handle_cmd(SDL_Window* win, std::string c) {
    if (c.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        c.erase(0, 3); // strip a leading UTF-8 BOM (some stdin writers emit one)
    }
    size_t lead = c.find_first_not_of(" \t");
    if (lead != std::string::npos) {
        c.erase(0, lead);
    }
    while (!c.empty() && (c.back() == '\r' || c.back() == ' ' || c.back() == '\t')) {
        c.pop_back(); // strip trailing CR/space (Windows pipes keep \r)
    }
    size_t sp = c.find(' ');
    std::string verb = c.substr(0, sp);
    std::string arg = (sp == std::string::npos) ? "" : c.substr(sp + 1);
    if (verb == "screenshot" || verb == "shot") {
        save_screenshot(win, arg.empty() ? "screenshot.bmp" : arg);
    } else if (verb == "dumptex") {
        dump_texture(arg);
    } else if (verb == "quit" || verb == "q") {
        return false;
    } else if (!verb.empty()) {
        printf("[cmd] unknown: %s\n", verb.c_str());
    }
    return true;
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
static std::string read_appid(const std::string& root) {
    for (const char* rel : {"/Info/Appinfo.sys", "/Info/manifest.xml", "/Info/application.xml"}) {
        std::ifstream f(root + rel);
        if (!f) {
            continue;
        }
        std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        auto p = s.find("AppId=\"");
        if (p != std::string::npos) {
            p += 7;
            auto q = s.find('"', p);
            if (q != std::string::npos) {
                return s.substr(p, q - p);
            }
        }
        p = s.find("<Id>");
        if (p != std::string::npos) {
            p += 4;
            auto q = s.find("</Id>", p);
            if (q != std::string::npos) {
                return s.substr(p, q - p);
            }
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
#include "cpu.h"
#include "elf_loader.h"
#include "hle/dispatch.h"

// Bada device screen (Samsung Wave-class): 480x800 portrait. FruitNinja renders
// 480x320 landscape, rotated 90 deg on-device. We open the real device size.
static const int DEV_W = 480;
static const int DEV_H = 800;

int main(int argc, char** argv) {
    setbuf(stdout, nullptr); // unbuffered so piped logs appear immediately
    // Usage: bada-hle <app-dir-or-exe> [AppId] [maxFrames]
    //   <app-dir>  : a bada package directory (has Signature.xml) -> resolves the
    //                exe (Bin/*.exe) and AppId (Info/Appinfo.sys) automatically.
    //   <exe>      : a bare .exe (e.g. the GlesCube sample, no package).
    if (argc < 2) {
        printf("usage: %s <app-dir-or-exe> [AppId] [maxFrames]\n", argv[0]);
        return 2;
    }
    std::string input = argv[1];
    std::string exe, root, appid;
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
        appid = read_appid(root);
    } else {
        exe = input;
        root = find_root(exe);
    }
    if (argc > 2 && argv[2][0]) {
        appid = argv[2]; // AppId override
    }
    if (appid.empty()) {
        appid = "52469ud106";
    }
    int max_frames = (argc > 3) ? atoi(argv[3]) : 0; // 0 = infinite (run until window close)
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
    SDL_Window* win = SDL_CreateWindow("bada-hle", SDL_WINDOWPOS_CENTERED,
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
    uint32_t str_addr = cpu.alloc(path.size() + 1);
    cpu.write_mem(str_addr, path.c_str(), path.size() + 1);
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
        int frames = 0;
        for (bool running = true; running;) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    running = false;
                }
            }
            std::string cmd;
            while (pop_cmd(cmd)) {
                running = handle_cmd(win, cmd) && running;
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
            if (++frames == 1) {
                printf("[boot] first frame drawn\n");
            }
            if (max_frames && frames >= max_frames) {
                running = false;
            }
            SDL_Delay(16);
        }
        printf("[boot] rendered %d frames\n", frames);
    }

    hle::dump_stats();
    SDL_GL_DeleteContext(glctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
