#include <cerrno>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

import kamiwayland;
import wl;
import xdg;
import xdg_decoration;
import std;

using std::int32_t;
using std::uint32_t;

static constexpr uint32_t COLOR = 0xFF'20'60'A0; // ARGB: opaque blue

struct App {
    kamiwayland::Global<wl::Compositor>                      compositor;
    kamiwayland::Global<wl::Shm>                             shm;
    kamiwayland::Global<xdg::WmBase>                         wm_base;
    kamiwayland::Global<xdg_decoration::DecorationManagerV1> deco_mgr;

    std::unique_ptr<wl::Surface>                          surface;
    std::unique_ptr<xdg::Surface>                         xdg_surface;
    std::unique_ptr<xdg::Toplevel>                        toplevel;
    std::unique_ptr<xdg_decoration::ToplevelDecorationV1> decoration;

    std::unique_ptr<wl::ShmPool> pool;
    std::unique_ptr<wl::Buffer>  buffer;
    void*                        pixels = nullptr;
    int32_t                      map_size = 0; // actual mapped size - needed for munmap

    int32_t width = 640, height = 480;
    int32_t nwidth = 640, nheight = 480; // compositor-requested size

    bool running = true;
    bool maximized = false;
    bool configured = false;

    ~App() {
        if (pixels) munmap(pixels, map_size);
    }
};

static void do_draw(App& app) {
    std::fill_n(static_cast<uint32_t*>(app.pixels), app.width * app.height, COLOR);
    app.surface->attach(app.buffer.get(), 0, 0);
    app.surface->damage(0, 0, app.width, app.height); // mark repainted region; compositor may skip unchanged areas
    app.surface->commit();
}

static bool create_buffer(App& app) {
    if (app.width > std::numeric_limits<int32_t>::max() / 4 / app.height) {
        std::println(std::cerr, "error: {} by {} exceeds the SHM pool size limit", app.width, app.height);
        return false;
    }
    if (app.pixels) {
        munmap(app.pixels, app.map_size); // use tracked size, not current width*height
        app.pixels = nullptr;
    }

    int32_t stride = app.width * 4;
    app.map_size = stride * app.height;

    // The client and compositor map the same anonymous file.
    kamiwayland::OwnedFd shm_fd{memfd_create("shm_window", MFD_CLOEXEC)};
    if (!shm_fd || ftruncate(shm_fd.get(), app.map_size) < 0) {
        std::println(std::cerr, "error: shm setup failed: {}", std::strerror(errno));
        return false;
    }
    app.pixels = mmap(nullptr, app.map_size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd.get(), 0);
    if (app.pixels == MAP_FAILED) {
        app.pixels = nullptr;
        std::println(std::cerr, "error: mmap failed: {}", std::strerror(errno));
        return false;
    }

    app.pool = app.shm->create_pool(shm_fd.get(), app.map_size);
    app.buffer = app.pool->create_buffer(0, app.width, app.height, stride, wl::ShmFormat::argb8888);
    return true;
}

int main() {
    auto result = kamiwayland::Display::connect();
    if (!result) {
        std::print(std::cerr, "error: {}\n", result.error());
        return 1;
    }
    auto& display = *result;

    App app;

    auto registry = wl::get_registry(display);
    registry->on_global = [&](const auto& global) {
        if (app.compositor.try_bind(global)) return;
        if (app.shm.try_bind(global)) return;
        if (app.deco_mgr.try_bind(global)) return;
        if (app.wm_base.try_bind(global)) {
            app.wm_base->on_ping = [](xdg::WmBase& wm, uint32_t serial) {
                wm.pong(serial);
            }; // compositor may mark us as unresponsive if we don't pong
        }
    };

    // on_global fires for each compositor global during this call
    if (auto r = display.roundtrip(); !r) {
        std::print(std::cerr, "error: {}\n", r.error());
        return 1;
    }
    if (!app.compositor || !app.shm || !app.wm_base) {
        std::print(std::cerr, "error: missing required globals\n");
        return 1;
    }

    app.surface = app.compositor->create_surface();
    // xdg_shell turns a bare wl_surface into a desktop window (title bar, resize, close)
    app.xdg_surface = app.wm_base->get_xdg_surface(*app.surface);
    app.toplevel = app.xdg_surface->get_toplevel();

    app.toplevel->set_title("shm_window");
    app.toplevel->set_app_id("kamiwayland.shm_window");
    app.toplevel->set_min_size(160, 120);

    if (app.deco_mgr) {
        app.decoration = app.deco_mgr->get_toplevel_decoration(*app.toplevel);
        app.decoration->set_mode(xdg_decoration::ToplevelDecorationV1Mode::server_side);
    }

    app.toplevel->on_close = [&]() { app.running = false; };

    app.toplevel->on_configure = [&](int32_t w, int32_t h, kamiwayland::Array states) {
        if (w > 0) app.nwidth = w;
        if (h > 0) app.nheight = h;
        app.maximized = std::ranges::contains(states.as<xdg::ToplevelState>(), xdg::ToplevelState::maximized);
    };

    bool buffer_failed = false;
    app.xdg_surface->on_configure = [&](xdg::Surface& surf, uint32_t serial) {
        surf.ack_configure(serial); // configure = compositor requesting new size/state; ack before next commit

        bool size_changed = (app.nwidth != app.width || app.nheight != app.height);
        if (!app.configured || size_changed) {
            app.width = app.nwidth;
            app.height = app.nheight;
            if (!create_buffer(app)) {
                buffer_failed = true;
                return;
            }
            app.configured = true;
            do_draw(app);
        }
    };

    app.surface->commit(); // trigger initial configure

    while (app.running && !buffer_failed) {
        if (auto r = display.dispatch_once(); !r) {
            std::print(std::cerr, "error: {}\n", r.error());
            return 1;
        }
    }
    return buffer_failed ? 1 : 0;
}
