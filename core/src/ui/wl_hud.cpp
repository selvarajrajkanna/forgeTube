#include "ui/wl_hud.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "util/log.h"

namespace omega::ui {
namespace {

// -----------------------------------------------------------------------------
// Compact 8x8 ASCII bitmap font (0x20..0x7E) rendered cleanly at 1x2 -> 8x16 px
// (plus centered middle-dot glyph for UTF-8 '·' / '•').
// Each glyph is 8 rows of 8 bits (MSB = left pixel).
// -----------------------------------------------------------------------------
// clang-format off
constexpr uint8_t kFont8x8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x18,0x18,0x18,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x6C,0x6C,0x24,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x6C,0xFE,0x6C,0x6C,0xFE,0x6C,0x00,0x00}, // '#'
    {0x18,0x7E,0xC0,0x7C,0x06,0xFC,0x18,0x00}, // '$'
    {0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00,0x00}, // '%'
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, // '&'
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, // '\''
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, // '('
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, // ')'
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, // '+'
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, // ','
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, // '.'
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x00,0x00}, // '/'
    {0x7C,0xC6,0xCE,0xD6,0xE6,0xC6,0x7C,0x00}, // '0'
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, // '1'
    {0x7C,0xC6,0x06,0x1C,0x30,0x60,0xFE,0x00}, // '2'
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, // '3'
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x00}, // '4'
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, // '5'
    {0x3C,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, // '6'
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, // '7'
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, // '8'
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, // '9'
    {0x00,0x18,0x18,0x00,0x18,0x18,0x00,0x00}, // ':'
    {0x00,0x18,0x18,0x00,0x18,0x18,0x30,0x00}, // ';'
    {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00}, // '<'
    {0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00}, // '='
    {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00}, // '>'
    {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00}, // '?'
    {0x7C,0xC6,0xDE,0xDE,0xDC,0xC0,0x7C,0x00}, // '@'
    {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, // 'A'
    {0xFC,0xC6,0xC6,0xFC,0xC6,0xC6,0xFC,0x00}, // 'B'
    {0x7C,0xC6,0xC0,0xC0,0xC0,0xC6,0x7C,0x00}, // 'C'
    {0xF8,0xCC,0xC6,0xC6,0xC6,0xCC,0xF8,0x00}, // 'D'
    {0xFE,0xC0,0xC0,0xF8,0xC0,0xC0,0xFE,0x00}, // 'E'
    {0xFE,0xC0,0xC0,0xF8,0xC0,0xC0,0xC0,0x00}, // 'F'
    {0x7C,0xC6,0xC0,0xCE,0xC6,0xC6,0x7E,0x00}, // 'G'
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, // 'H'
    {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, // 'I'
    {0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00}, // 'J'
    {0xC6,0xCC,0xD8,0xF0,0xD8,0xCC,0xC6,0x00}, // 'K'
    {0xC0,0xC0,0xC0,0xC0,0xC0,0xC0,0xFE,0x00}, // 'L'
    {0xC6,0xEE,0xFE,0xD6,0xC6,0xC6,0xC6,0x00}, // 'M'
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, // 'N'
    {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'O'
    {0xFC,0xC6,0xC6,0xFC,0xC0,0xC0,0xC0,0x00}, // 'P'
    {0x7C,0xC6,0xC6,0xC6,0xD6,0xCC,0x76,0x00}, // 'Q'
    {0xFC,0xC6,0xC6,0xFC,0xD8,0xCC,0xC6,0x00}, // 'R'
    {0x7C,0xC6,0xC0,0x7C,0x06,0xC6,0x7C,0x00}, // 'S'
    {0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, // 'T'
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'U'
    {0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00}, // 'V'
    {0xC6,0xC6,0xC6,0xD6,0xFE,0xEE,0xC6,0x00}, // 'W'
    {0xC6,0x6C,0x38,0x10,0x38,0x6C,0xC6,0x00}, // 'X'
    {0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x00}, // 'Y'
    {0xFE,0x0C,0x18,0x30,0x60,0xC0,0xFE,0x00}, // 'Z'
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, // '['
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x00,0x00}, // '\\'
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, // ']'
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, // '^'
    {0x00,0x00,0x00,0x00,0x00,0x00,0xFE,0x00}, // '_'
    {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, // '`'
    {0x00,0x00,0x7C,0x06,0x7E,0xC6,0x7E,0x00}, // 'a'
    {0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xFC,0x00}, // 'b'
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, // 'c'
    {0x06,0x06,0x7E,0xC6,0xC6,0xC6,0x7E,0x00}, // 'd'
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'e'
    {0x1C,0x30,0x7C,0x30,0x30,0x30,0x30,0x00}, // 'f'
    {0x00,0x00,0x7E,0xC6,0xC6,0x7E,0x06,0x7C}, // 'g'
    {0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xC6,0x00}, // 'h'
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, // 'i'
    {0x0C,0x00,0x1C,0x0C,0x0C,0xCC,0xCC,0x78}, // 'j'
    {0xC0,0xC0,0xCC,0xD8,0xF0,0xD8,0xCC,0x00}, // 'k'
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, // 'l'
    {0x00,0x00,0xEC,0xFE,0xD6,0xC6,0xC6,0x00}, // 'm'
    {0x00,0x00,0xFC,0xC6,0xC6,0xC6,0xC6,0x00}, // 'n'
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, // 'o'
    {0x00,0x00,0xFC,0xC6,0xC6,0xFC,0xC0,0xC0}, // 'p'
    {0x00,0x00,0x7E,0xC6,0xC6,0x7E,0x06,0x06}, // 'q'
    {0x00,0x00,0xDC,0xE6,0xC0,0xC0,0xC0,0x00}, // 'r'
    {0x00,0x00,0x7E,0xC0,0x7C,0x06,0xFC,0x00}, // 's'
    {0x30,0x30,0x7C,0x30,0x30,0x34,0x18,0x00}, // 't'
    {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0x7E,0x00}, // 'u'
    {0x00,0x00,0xC6,0xC6,0x6C,0x38,0x10,0x00}, // 'v'
    {0x00,0x00,0xC6,0xC6,0xD6,0xFE,0x6C,0x00}, // 'w'
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, // 'x'
    {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0x7C}, // 'y'
    {0x00,0x00,0xFE,0x0C,0x38,0x60,0xFE,0x00}, // 'z'
    {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00}, // '{'
    {0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, // '|'
    {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00}, // '}'
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}, // '~'
};
constexpr uint8_t kGlyphMidDot[8] = {0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00};
// clang-format on

inline uint32_t premul_argb(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const uint32_t pr = (static_cast<uint32_t>(r) * a + 127u) / 255u;
    const uint32_t pg = (static_cast<uint32_t>(g) * a + 127u) / 255u;
    const uint32_t pb = (static_cast<uint32_t>(b) * a + 127u) / 255u;
    return (static_cast<uint32_t>(a) << 24) | (pr << 16) | (pg << 8) | pb;
}

inline uint32_t blend_over(uint32_t dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    const uint32_t inv = 255u - sa;
    const uint32_t da = (dst >> 24) & 0xFFu;
    const uint32_t dr = (dst >> 16) & 0xFFu;
    const uint32_t dg = (dst >> 8) & 0xFFu;
    const uint32_t db = dst & 0xFFu;
    const uint32_t srp = (static_cast<uint32_t>(sr) * sa + 127u) / 255u;
    const uint32_t sgp = (static_cast<uint32_t>(sg) * sa + 127u) / 255u;
    const uint32_t sbp = (static_cast<uint32_t>(sb) * sa + 127u) / 255u;
    const uint32_t oa = sa + (da * inv + 127u) / 255u;
    const uint32_t or_ = srp + (dr * inv + 127u) / 255u;
    const uint32_t og = sgp + (dg * inv + 127u) / 255u;
    const uint32_t ob = sbp + (db * inv + 127u) / 255u;
    return (std::min(oa, 255u) << 24) | (std::min(or_, 255u) << 16) | (std::min(og, 255u) << 8) | std::min(ob, 255u);
}

void draw_glyph_8x16(uint32_t* dst, int width, int height, int gx, int gy, const uint8_t glyph[8], uint8_t tr,
                     uint8_t tg, uint8_t tb, uint8_t ta) {
    for (int row = 0; row < 8; ++row) {
        const uint8_t bits = glyph[row];
        if (!bits) continue;
        for (int dup = 0; dup < 2; ++dup) {
            const int py = gy + row * 2 + dup;
            if (py < 0 || py >= height) continue;
            uint32_t* line = dst + py * width;
            for (int col = 0; col < 8; ++col) {
                if ((bits & (0x80u >> col)) == 0) continue;
                const int px = gx + col;
                if (px < 0 || px >= width) continue;
                line[px] = blend_over(line[px], tr, tg, tb, ta);
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Runtime-loaded Wayland client + Ecore_Wl2 symbols (zero Tizen SDK headers)
// -----------------------------------------------------------------------------
struct wl_display;
struct wl_event_queue;
struct wl_proxy;
struct wl_interface {
    const char* name;
    int version;
    int method_count;
    const void* methods;
    int event_count;
    const void* events;
};

struct wl_registry_listener {
    void (*global)(void* data, void* registry, uint32_t name, const char* interface, uint32_t version);
    void (*global_remove)(void* data, void* registry, uint32_t name);
};

struct wl_buffer_listener {
    void (*release)(void* data, void* buffer);
};

struct WlApi {
    // libecore_wl2
    void* (*ewl_win_display_get)(void* win) = nullptr;
    wl_display* (*ewl_display_get)(void* ewd) = nullptr;
    void* (*ewl_win_surface_get)(void* win) = nullptr;

    // libwayland-client
    wl_event_queue* (*display_create_queue)(wl_display*) = nullptr;
    void (*event_queue_destroy)(wl_event_queue*) = nullptr;
    int (*display_roundtrip_queue)(wl_display*, wl_event_queue*) = nullptr;
    int (*display_dispatch_queue_pending)(wl_display*, wl_event_queue*) = nullptr;
    int (*display_flush)(wl_display*) = nullptr;
    void* (*proxy_create_wrapper)(void*) = nullptr;
    void (*proxy_wrapper_destroy)(void*) = nullptr;
    void (*proxy_set_queue)(wl_proxy*, wl_event_queue*) = nullptr;
    int (*proxy_add_listener)(wl_proxy*, void (**)(void), void*) = nullptr;
    void (*proxy_destroy)(wl_proxy*) = nullptr;
    void (*proxy_marshal)(wl_proxy*, uint32_t, ...) = nullptr;
    wl_proxy* (*proxy_marshal_constructor)(wl_proxy*, uint32_t, const wl_interface*, ...) = nullptr;
    wl_proxy* (*proxy_marshal_constructor_versioned)(wl_proxy*, uint32_t, const wl_interface*, uint32_t, ...) = nullptr;

    const wl_interface* iface_registry = nullptr;
    const wl_interface* iface_compositor = nullptr;
    const wl_interface* iface_subcompositor = nullptr;
    const wl_interface* iface_shm = nullptr;
    const wl_interface* iface_shm_pool = nullptr;
    const wl_interface* iface_surface = nullptr;
    const wl_interface* iface_subsurface = nullptr;
    const wl_interface* iface_buffer = nullptr;
    const wl_interface* iface_region = nullptr;

    bool tried = false;
    bool ok = false;
};

template <typename T>
bool sym(void* lib, T& fn, const char* name) {
    fn = reinterpret_cast<T>(dlsym(lib, name));
    if (!fn) OLOG("wl_hud: missing symbol %s", name);
    return fn != nullptr;
}

WlApi g_wl{};

bool load_wl() {
    if (g_wl.tried) return g_wl.ok;
    g_wl.tried = true;

    void* ewl = dlopen("libecore_wl2.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!ewl) ewl = dlopen("libecore_wl2.so", RTLD_LAZY | RTLD_LOCAL);
    void* wlc = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!wlc) wlc = dlopen("libwayland-client.so", RTLD_LAZY | RTLD_LOCAL);
    if (!ewl || !wlc) {
        OLOG("wl_hud: dlopen failed (ecore_wl2=%d wayland-client=%d)", ewl != nullptr, wlc != nullptr);
        return false;
    }

    bool ok = true;
    ok &= sym(ewl, g_wl.ewl_win_display_get, "ecore_wl2_window_display_get");
    ok &= sym(ewl, g_wl.ewl_display_get, "ecore_wl2_display_get");
    ok &= sym(ewl, g_wl.ewl_win_surface_get, "ecore_wl2_window_surface_get");

    ok &= sym(wlc, g_wl.display_create_queue, "wl_display_create_queue");
    ok &= sym(wlc, g_wl.event_queue_destroy, "wl_event_queue_destroy");
    ok &= sym(wlc, g_wl.display_roundtrip_queue, "wl_display_roundtrip_queue");
    ok &= sym(wlc, g_wl.display_dispatch_queue_pending, "wl_display_dispatch_queue_pending");
    ok &= sym(wlc, g_wl.display_flush, "wl_display_flush");
    ok &= sym(wlc, g_wl.proxy_create_wrapper, "wl_proxy_create_wrapper");
    ok &= sym(wlc, g_wl.proxy_wrapper_destroy, "wl_proxy_wrapper_destroy");
    ok &= sym(wlc, g_wl.proxy_set_queue, "wl_proxy_set_queue");
    ok &= sym(wlc, g_wl.proxy_add_listener, "wl_proxy_add_listener");
    ok &= sym(wlc, g_wl.proxy_destroy, "wl_proxy_destroy");
    ok &= sym(wlc, g_wl.proxy_marshal, "wl_proxy_marshal");
    ok &= sym(wlc, g_wl.proxy_marshal_constructor, "wl_proxy_marshal_constructor");
    ok &= sym(wlc, g_wl.proxy_marshal_constructor_versioned, "wl_proxy_marshal_constructor_versioned");

    ok &= sym(wlc, g_wl.iface_registry, "wl_registry_interface");
    ok &= sym(wlc, g_wl.iface_compositor, "wl_compositor_interface");
    ok &= sym(wlc, g_wl.iface_subcompositor, "wl_subcompositor_interface");
    ok &= sym(wlc, g_wl.iface_shm, "wl_shm_interface");
    ok &= sym(wlc, g_wl.iface_shm_pool, "wl_shm_pool_interface");
    ok &= sym(wlc, g_wl.iface_surface, "wl_surface_interface");
    ok &= sym(wlc, g_wl.iface_subsurface, "wl_subsurface_interface");
    ok &= sym(wlc, g_wl.iface_buffer, "wl_buffer_interface");
    ok &= sym(wlc, g_wl.iface_region, "wl_region_interface");

    g_wl.ok = ok;
    return ok;
}

int create_shm_fd(size_t size) {
    int fd = -1;
#ifdef SYS_memfd_create
    constexpr unsigned int kMfdCloexec = 0x0001u;
    fd = static_cast<int>(syscall(SYS_memfd_create, "omega-hud", kMfdCloexec));
#endif
    if (fd < 0) {
        char tmpl[] = "/tmp/omega-hud-XXXXXX";
        fd = mkstemp(tmpl);
        if (fd >= 0) unlink(tmpl);
    }
    if (fd < 0) return -1;
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

struct BufferSlot {
    wl_proxy* wl_buf = nullptr;
    uint32_t* pixels = nullptr;
    bool busy = false;
};

struct HudState {
    void* bound_ecore_window = nullptr;
    wl_display* display = nullptr;
    void* parent_surface = nullptr;
    wl_event_queue* queue = nullptr;
    wl_proxy* registry = nullptr;
    wl_proxy* compositor = nullptr;
    wl_proxy* subcompositor = nullptr;
    wl_proxy* shm = nullptr;
    wl_proxy* surface = nullptr;
    wl_proxy* subsurface = nullptr;
    wl_proxy* shm_pool = nullptr;

    uint32_t compositor_id = 0, compositor_ver = 0;
    uint32_t subcompositor_id = 0, subcompositor_ver = 0;
    uint32_t shm_id = 0, shm_ver = 0;

    int shm_fd = -1;
    uint8_t* shm_map = nullptr;
    size_t shm_size = 0;
    BufferSlot slots[2]{};
    bool visible = false;
    bool ready = false;
    bool failed = false;
};

std::mutex g_hud_mu;
HudState g_hud{};

void on_registry_global(void* data, void*, uint32_t name, const char* interface, uint32_t version) {
    auto* st = static_cast<HudState*>(data);
    if (!interface) return;
    if (std::strcmp(interface, "wl_compositor") == 0) {
        st->compositor_id = name;
        st->compositor_ver = std::min<uint32_t>(version, 4);
    } else if (std::strcmp(interface, "wl_subcompositor") == 0) {
        st->subcompositor_id = name;
        st->subcompositor_ver = std::min<uint32_t>(version, 1);
    } else if (std::strcmp(interface, "wl_shm") == 0) {
        st->shm_id = name;
        st->shm_ver = std::min<uint32_t>(version, 1);
    }
}

void on_registry_global_remove(void*, void*, uint32_t) {}

const wl_registry_listener kRegistryListener = {
    &on_registry_global,
    &on_registry_global_remove,
};

void on_buffer_release(void* data, void*) {
    auto* slot = static_cast<BufferSlot*>(data);
    if (slot) slot->busy = false;
}

const wl_buffer_listener kBufferListener = {
    &on_buffer_release,
};

void destroy_locked() {
    if (g_wl.ok) {
        for (auto& slot : g_hud.slots) {
            if (slot.wl_buf) {
                g_wl.proxy_marshal(slot.wl_buf, 0 /* wl_buffer::destroy */);
                g_wl.proxy_destroy(slot.wl_buf);
                slot.wl_buf = nullptr;
            }
            slot.pixels = nullptr;
            slot.busy = false;
        }
        if (g_hud.shm_pool) {
            g_wl.proxy_marshal(g_hud.shm_pool, 1 /* wl_shm_pool::destroy */);
            g_wl.proxy_destroy(g_hud.shm_pool);
            g_hud.shm_pool = nullptr;
        }
        if (g_hud.subsurface) {
            g_wl.proxy_marshal(g_hud.subsurface, 0 /* wl_subsurface::destroy */);
            g_wl.proxy_destroy(g_hud.subsurface);
            g_hud.subsurface = nullptr;
        }
        if (g_hud.surface) {
            g_wl.proxy_marshal(g_hud.surface, 0 /* wl_surface::destroy */);
            g_wl.proxy_destroy(g_hud.surface);
            g_hud.surface = nullptr;
        }
        if (g_hud.shm) {
            g_wl.proxy_destroy(g_hud.shm);
            g_hud.shm = nullptr;
        }
        if (g_hud.subcompositor) {
            g_wl.proxy_marshal(g_hud.subcompositor, 0 /* wl_subcompositor::destroy */);
            g_wl.proxy_destroy(g_hud.subcompositor);
            g_hud.subcompositor = nullptr;
        }
        if (g_hud.compositor) {
            g_wl.proxy_destroy(g_hud.compositor);
            g_hud.compositor = nullptr;
        }
        if (g_hud.registry) {
            g_wl.proxy_destroy(g_hud.registry);
            g_hud.registry = nullptr;
        }
        if (g_hud.display) {
            g_wl.display_flush(g_hud.display);
        }
        if (g_hud.queue) {
            g_wl.event_queue_destroy(g_hud.queue);
            g_hud.queue = nullptr;
        }
    }
    if (g_hud.shm_map && g_hud.shm_map != MAP_FAILED) {
        munmap(g_hud.shm_map, g_hud.shm_size);
        g_hud.shm_map = nullptr;
        g_hud.shm_size = 0;
    }
    if (g_hud.shm_fd >= 0) {
        close(g_hud.shm_fd);
        g_hud.shm_fd = -1;
    }
    g_hud.bound_ecore_window = nullptr;
    g_hud.display = nullptr;
    g_hud.parent_surface = nullptr;
    g_hud.compositor_id = g_hud.subcompositor_id = g_hud.shm_id = 0;
    g_hud.visible = false;
    g_hud.ready = false;
    g_hud.failed = false;
}

bool ensure_init_locked(void* ecore_window) {
    if (!ecore_window) return false;
    if (g_hud.ready && g_hud.bound_ecore_window == ecore_window) return true;
    if (g_hud.failed && g_hud.bound_ecore_window == ecore_window) return false;
    if (g_hud.ready || g_hud.failed) destroy_locked();

    g_hud.bound_ecore_window = ecore_window;
    if (!load_wl()) {
        g_hud.failed = true;
        return false;
    }

    void* ewd = g_wl.ewl_win_display_get(ecore_window);
    wl_display* disp = ewd ? g_wl.ewl_display_get(ewd) : nullptr;
    void* parent_surf = g_wl.ewl_win_surface_get(ecore_window);
    if (!disp || !parent_surf) {
        OLOG("wl_hud: ecore_wl2 handles unavailable (ewd=%d disp=%d surf=%d)", ewd != nullptr, disp != nullptr,
             parent_surf != nullptr);
        g_hud.failed = true;
        return false;
    }
    g_hud.display = disp;
    g_hud.parent_surface = parent_surf;

    g_hud.queue = g_wl.display_create_queue(disp);
    if (!g_hud.queue) {
        OLOG("wl_hud: wl_display_create_queue failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    void* disp_wrap = g_wl.proxy_create_wrapper(disp);
    if (!disp_wrap) {
        OLOG("wl_hud: wl_proxy_create_wrapper failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }
    g_wl.proxy_set_queue(static_cast<wl_proxy*>(disp_wrap), g_hud.queue);
    g_hud.registry = g_wl.proxy_marshal_constructor(static_cast<wl_proxy*>(disp_wrap), 1 /* wl_display::get_registry */,
                                                    g_wl.iface_registry, nullptr);
    g_wl.proxy_wrapper_destroy(disp_wrap);
    if (!g_hud.registry) {
        OLOG("wl_hud: wl_display::get_registry failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    g_wl.proxy_add_listener(g_hud.registry, reinterpret_cast<void (**)(void)>(const_cast<wl_registry_listener*>(&kRegistryListener)),
                            &g_hud);
    g_wl.display_roundtrip_queue(disp, g_hud.queue);

    if (!g_hud.compositor_id || !g_hud.subcompositor_id || !g_hud.shm_id) {
        OLOG("wl_hud: missing Wayland globals (comp=%u subcomp=%u shm=%u)", g_hud.compositor_id,
             g_hud.subcompositor_id, g_hud.shm_id);
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    g_hud.compositor = g_wl.proxy_marshal_constructor_versioned(
        g_hud.registry, 0 /* wl_registry::bind */, g_wl.iface_compositor, g_hud.compositor_ver, g_hud.compositor_id,
        g_wl.iface_compositor->name, g_hud.compositor_ver, nullptr);
    g_hud.subcompositor = g_wl.proxy_marshal_constructor_versioned(
        g_hud.registry, 0 /* wl_registry::bind */, g_wl.iface_subcompositor, g_hud.subcompositor_ver,
        g_hud.subcompositor_id, g_wl.iface_subcompositor->name, g_hud.subcompositor_ver, nullptr);
    g_hud.shm = g_wl.proxy_marshal_constructor_versioned(
        g_hud.registry, 0 /* wl_registry::bind */, g_wl.iface_shm, g_hud.shm_ver, g_hud.shm_id, g_wl.iface_shm->name,
        g_hud.shm_ver, nullptr);

    if (!g_hud.compositor || !g_hud.subcompositor || !g_hud.shm) {
        OLOG("wl_hud: failed to bind Wayland globals");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    g_hud.surface = g_wl.proxy_marshal_constructor(g_hud.compositor, 0 /* wl_compositor::create_surface */,
                                                   g_wl.iface_surface, nullptr);
    if (!g_hud.surface) {
        OLOG("wl_hud: create_surface failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    // Empty input region so remote/pointer events pass straight through to NUI.
    wl_proxy* empty_region = g_wl.proxy_marshal_constructor(g_hud.compositor, 1 /* wl_compositor::create_region */,
                                                            g_wl.iface_region, nullptr);
    if (empty_region) {
        g_wl.proxy_marshal(g_hud.surface, 5 /* wl_surface::set_input_region */, empty_region);
        g_wl.proxy_marshal(empty_region, 0 /* wl_region::destroy */);
        g_wl.proxy_destroy(empty_region);
    }

    g_hud.subsurface = g_wl.proxy_marshal_constructor(
        g_hud.subcompositor, 1 /* wl_subcompositor::get_subsurface */, g_wl.iface_subsurface, nullptr, g_hud.surface,
        parent_surf);
    if (!g_hud.subsurface) {
        OLOG("wl_hud: get_subsurface failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    g_wl.proxy_marshal(g_hud.subsurface, 1 /* wl_subsurface::set_position */, kHudX, kHudY);
    g_wl.proxy_marshal(g_hud.subsurface, 2 /* wl_subsurface::place_above */, parent_surf);
    g_wl.proxy_marshal(g_hud.subsurface, 5 /* wl_subsurface::set_desync */);

    // Double-buffered ARGB8888 wl_shm pool.
    const size_t stride = static_cast<size_t>(kHudWidth) * 4u;
    const size_t slot_bytes = stride * static_cast<size_t>(kHudHeight);
    g_hud.shm_size = slot_bytes * 2u;
    g_hud.shm_fd = create_shm_fd(g_hud.shm_size);
    if (g_hud.shm_fd < 0) {
        OLOG("wl_hud: create_shm_fd failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }
    g_hud.shm_map = static_cast<uint8_t*>(
        mmap(nullptr, g_hud.shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_hud.shm_fd, 0));
    if (g_hud.shm_map == MAP_FAILED) {
        g_hud.shm_map = nullptr;
        OLOG("wl_hud: mmap failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    g_hud.shm_pool = g_wl.proxy_marshal_constructor(
        g_hud.shm, 0 /* wl_shm::create_pool */, g_wl.iface_shm_pool, nullptr, g_hud.shm_fd,
        static_cast<int32_t>(g_hud.shm_size));
    if (!g_hud.shm_pool) {
        OLOG("wl_hud: wl_shm::create_pool failed");
        destroy_locked();
        g_hud.bound_ecore_window = ecore_window;
        g_hud.failed = true;
        return false;
    }

    for (int i = 0; i < 2; ++i) {
        const int32_t off = static_cast<int32_t>(static_cast<size_t>(i) * slot_bytes);
        g_hud.slots[i].pixels = reinterpret_cast<uint32_t*>(g_hud.shm_map + off);
        g_hud.slots[i].busy = false;
        g_hud.slots[i].wl_buf = g_wl.proxy_marshal_constructor(
            g_hud.shm_pool, 0 /* wl_shm_pool::create_buffer */, g_wl.iface_buffer, nullptr, off, kHudWidth, kHudHeight,
            static_cast<int32_t>(stride), uint32_t{0} /* WL_SHM_FORMAT_ARGB8888 */);
        if (!g_hud.slots[i].wl_buf) {
            OLOG("wl_hud: create_buffer(%d) failed", i);
            destroy_locked();
            g_hud.bound_ecore_window = ecore_window;
            g_hud.failed = true;
            return false;
        }
        g_wl.proxy_add_listener(
            g_hud.slots[i].wl_buf,
            reinterpret_cast<void (**)(void)>(const_cast<wl_buffer_listener*>(&kBufferListener)), &g_hud.slots[i]);
    }

    g_wl.display_flush(disp);
    g_hud.ready = true;
    OLOG("wl_hud: subsurface ready (%dx%d at %d,%d)", kHudWidth, kHudHeight, kHudX, kHudY);
    return true;
}

}  // namespace

void render_hud_argb8888(uint32_t* dst, int width, int height, const char* text, float opacity) {
    if (!dst || width <= 0 || height <= 0) return;
    const float op = std::clamp(opacity, 0.0f, 1.0f);

    // Count non-empty lines to fit pill height tightly (up to 4 lines).
    int line_count = 1;
    if (text) {
        for (const char* p = text; *p; ++p) {
            if (*p == '\n') ++line_count;
        }
    }
    line_count = std::clamp(line_count, 1, 5);
    constexpr int kPadX = 16;
    constexpr int kPadY = 12;
    constexpr int kLineH = 24;
    const int box_h = std::min(height, kPadY * 2 + line_count * kLineH);
    const int box_w = width;

    // Clear full buffer to transparent.
    std::memset(dst, 0, static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);

    // Rounded dark translucent card matching M3TitleSurface (0.08, 0.08, 0.10, 0.72 * opacity).
    constexpr float kRadius = 14.0f;
    const uint8_t bg_r = 20, bg_g = 20, bg_b = 26;
    const float bg_a_max = 0.72f * op * 255.0f;
    const uint32_t solid_bg = premul_argb(bg_r, bg_g, bg_b, static_cast<uint8_t>(std::lround(bg_a_max)));

    for (int y = 0; y < box_h; ++y) {
        uint32_t* row = dst + y * width;
        const bool near_top = y < static_cast<int>(kRadius);
        const bool near_bot = y >= box_h - static_cast<int>(kRadius);
        if (!near_top && !near_bot) {
            std::fill_n(row, box_w, solid_bg);
            continue;
        }
        const float dy = near_top ? (kRadius - (static_cast<float>(y) + 0.5f))
                                  : ((static_cast<float>(y) + 0.5f) - (static_cast<float>(box_h) - kRadius));
        for (int x = 0; x < box_w; ++x) {
            const bool near_left = x < static_cast<int>(kRadius);
            const bool near_right = x >= box_w - static_cast<int>(kRadius);
            if (!near_left && !near_right) {
                row[x] = solid_bg;
                continue;
            }
            const float dx = near_left ? (kRadius - (static_cast<float>(x) + 0.5f))
                                       : ((static_cast<float>(x) + 0.5f) - (static_cast<float>(box_w) - kRadius));
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float cov = std::clamp(kRadius + 0.5f - dist, 0.0f, 1.0f);
            if (cov > 0.0f) {
                row[x] = premul_argb(bg_r, bg_g, bg_b, static_cast<uint8_t>(std::lround(bg_a_max * cov)));
            }
        }
    }

    if (!text || !*text) return;

    const uint8_t tr = 245, tg = 245, tb = 248;
    const uint8_t ta = static_cast<uint8_t>(std::lround(255.0f * op));
    int cx = kPadX;
    int cy = kPadY + 4;
    constexpr int kCharAdv = 9;

    const auto* p = reinterpret_cast<const uint8_t*>(text);
    while (*p) {
        if (*p == '\n') {
            cx = kPadX;
            cy += kLineH;
            if (cy + 16 > box_h) break;
            ++p;
            continue;
        }
        if (*p == '\r') {
            ++p;
            continue;
        }
        const uint8_t* glyph = nullptr;
        if (*p < 0x80u) {
            const uint8_t ch = *p++;
            if (ch >= 0x20u && ch <= 0x7Eu) glyph = kFont8x8[ch - 0x20u];
        } else if (p[0] == 0xC2u && p[1] == 0xB7u) {
            // UTF-8 '·' (U+00B7 middle dot)
            glyph = kGlyphMidDot;
            p += 2;
        } else if (p[0] == 0xE2u && p[1] == 0x80u && p[2] == 0xA2u) {
            // UTF-8 '•' (U+2022 bullet)
            glyph = kGlyphMidDot;
            p += 3;
        } else {
            // Skip other multi-byte UTF-8 sequences cleanly.
            const uint8_t lead = *p++;
            int extra = (lead >= 0xF0u) ? 3 : (lead >= 0xE0u ? 2 : 1);
            while (extra-- > 0 && (*p & 0xC0u) == 0x80u) ++p;
            glyph = kFont8x8['?' - 0x20];
        }
        if (glyph && cx + 8 <= box_w - kPadX) {
            draw_glyph_8x16(dst, width, height, cx, cy, glyph, tr, tg, tb, ta);
        }
        cx += kCharAdv;
    }
}

void hud_update(void* ecore_window, const char* text, float opacity) {
    std::lock_guard<std::mutex> lock(g_hud_mu);
    if (!ensure_init_locked(ecore_window)) return;

    g_wl.display_dispatch_queue_pending(g_hud.display, g_hud.queue);
    int idx = !g_hud.slots[0].busy ? 0 : (!g_hud.slots[1].busy ? 1 : 0);
    BufferSlot& slot = g_hud.slots[idx];

    render_hud_argb8888(slot.pixels, kHudWidth, kHudHeight, text ? text : "", opacity);
    slot.busy = true;
    g_hud.visible = true;

    g_wl.proxy_marshal(g_hud.surface, 1 /* wl_surface::attach */, slot.wl_buf, int32_t{0}, int32_t{0});
    g_wl.proxy_marshal(g_hud.surface, 2 /* wl_surface::damage */, int32_t{0}, int32_t{0}, kHudWidth, kHudHeight);
    g_wl.proxy_marshal(g_hud.surface, 6 /* wl_surface::commit */);
    g_wl.display_flush(g_hud.display);
}

void hud_hide() {
    std::lock_guard<std::mutex> lock(g_hud_mu);
    if (!g_hud.ready || !g_hud.visible) return;
    g_hud.visible = false;
    g_wl.proxy_marshal(g_hud.surface, 1 /* wl_surface::attach */, nullptr, int32_t{0}, int32_t{0});
    g_wl.proxy_marshal(g_hud.surface, 6 /* wl_surface::commit */);
    g_wl.display_flush(g_hud.display);
}

void hud_destroy() {
    std::lock_guard<std::mutex> lock(g_hud_mu);
    destroy_locked();
}

}  // namespace omega::ui
