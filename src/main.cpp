#include <GL/gl.h>
#include <SDL2/SDL.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
namespace fs = std::filesystem;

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
        int frames = 0;
        for (bool running = true; running;) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    running = false;
                }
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
