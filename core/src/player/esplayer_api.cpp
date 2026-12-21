#include "player/esplayer_api.h"

#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>

#include "util/log.h"

namespace omega::esp {
namespace {

Api g_api{};
const Api* g_loaded = nullptr;

template <typename T>
bool bind(void* lib, T& fn, const char* name) {
    fn = reinterpret_cast<T>(dlsym(lib, name));
    if (!fn) OLOG("esplusplayer: missing symbol %s", name);
    return fn != nullptr;
}

template <typename T>
void bind_optional(void* lib, T& fn, const char* name) {
    if (lib) fn = reinterpret_cast<T>(dlsym(lib, name));
}

void load() {
    void* lib = dlopen("libesplusplayer.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        OLOG("esplusplayer: dlopen failed: %s", dlerror());
        return;
    }
    bool ok = true;
    ok &= bind(lib, g_api.create, "esplusplayer_create");
    ok &= bind(lib, g_api.open, "esplusplayer_open");
    ok &= bind(lib, g_api.close, "esplusplayer_close");
    ok &= bind(lib, g_api.destroy, "esplusplayer_destroy");
    ok &= bind(lib, g_api.prepare_async, "esplusplayer_prepare_async");
    ok &= bind(lib, g_api.start, "esplusplayer_start");
    ok &= bind(lib, g_api.stop, "esplusplayer_stop");
    ok &= bind(lib, g_api.pause, "esplusplayer_pause");
    ok &= bind(lib, g_api.resume, "esplusplayer_resume");
    ok &= bind(lib, g_api.seek, "esplusplayer_seek");
    ok &= bind(lib, g_api.set_playback_rate, "esplusplayer_set_playback_rate");
    ok &= bind(lib, g_api.get_state, "esplusplayer_get_state");
    ok &= bind(lib, g_api.set_ecore_display, "esplusplayer_set_ecore_display");
    ok &= bind(lib, g_api.set_display_mode, "esplusplayer_set_display_mode");
    ok &= bind(lib, g_api.set_app_info, "esplusplayer_set_app_info");
    bind_optional(lib, g_api.set_app_info_ex, "esplusplayer_set_app_info_ex");
    bind_optional(lib, g_api.set_sound_stream_info, "esplusplayer_set_sound_stream_info");
    ok &= bind(lib, g_api.set_audio_stream_info, "esplusplayer_set_audio_stream_info");
    ok &= bind(lib, g_api.set_video_stream_info, "esplusplayer_set_video_stream_info");
    bind_optional(lib, g_api.set_video_scan_type, "esplusplayer_set_video_scan_type");
    ok &= bind(lib, g_api.submit_packet, "esplusplayer_submit_packet");
    ok &= bind(lib, g_api.submit_eos_packet, "esplusplayer_submit_eos_packet");
    ok &= bind(lib, g_api.get_playing_time, "esplusplayer_get_playing_time");
    bind_optional(lib, g_api.get_adaptive_info, "esplusplayer_get_adaptive_info");
    ok &= bind(lib, g_api.set_error_cb, "esplusplayer_set_error_cb");
    ok &= bind(lib, g_api.set_buffer_status_cb, "esplusplayer_set_buffer_status_cb");
    ok &= bind(lib, g_api.set_eos_cb, "esplusplayer_set_eos_cb");
    ok &= bind(lib, g_api.set_ready_to_prepare_cb, "esplusplayer_set_ready_to_prepare_cb");
    ok &= bind(lib, g_api.set_prepare_async_done_cb, "esplusplayer_set_prepare_async_done_cb");
    ok &= bind(lib, g_api.set_resource_conflicted_cb, "esplusplayer_set_resource_conflicted_cb");
    ok &= bind(lib, g_api.set_ready_to_seek_cb, "esplusplayer_set_ready_to_seek_cb");
    ok &= bind(lib, g_api.set_seek_done_cb, "esplusplayer_set_seek_done_cb");
    bind_optional(lib, g_api.set_video_frame_dropped_cb, "esplusplayer_set_video_frame_dropped_cb");
    ok &= bind(lib, g_api.get_error_string, "esplusplayer_get_error_string");

    void* snd = dlopen("libcapi-media-sound-manager.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!snd) snd = dlopen("libcapi-media-sound-manager.so", RTLD_LAZY | RTLD_LOCAL);
    bind_optional(snd ? snd : lib, g_api.create_sound_stream_info, "sound_manager_create_stream_information");
    bind_optional(snd ? snd : lib, g_api.destroy_sound_stream_info, "sound_manager_destroy_stream_information");

    if (ok) g_loaded = &g_api;
}

using BusGetSyncFn = void* (*)(int bus_type, void* cancellable, void** error);
using BusCallSyncFn = void* (*)(void* conn, const char* bus_name, const char* object_path, const char* interface_name,
                                const char* method_name, void* parameters, const void* reply_type, int flags,
                                int timeout_msec, void* cancellable, void** error);
using VariantNChildrenFn = size_t (*)(void* value);
using VariantGetChildValueFn = void* (*)(void* value, size_t index);
using VariantLookupValueFn = void* (*)(void* dictionary, const char* key, const void* expected_type);
using VariantGetTypeStringFn = const char* (*)(void* value);
using VariantGetStringFn = const char* (*)(void* value, size_t* length);
using VariantGetUint16Fn = uint16_t (*)(void* value);
using VariantUnrefFn = void (*)(void* value);

struct GioApi {
    BusGetSyncFn bus_get_sync = nullptr;
    BusCallSyncFn bus_call_sync = nullptr;
    VariantNChildrenFn variant_n_children = nullptr;
    VariantGetChildValueFn variant_get_child_value = nullptr;
    VariantLookupValueFn variant_lookup_value = nullptr;
    VariantGetTypeStringFn variant_get_type_string = nullptr;
    VariantGetStringFn variant_get_string = nullptr;
    VariantGetUint16Fn variant_get_uint16 = nullptr;
    VariantUnrefFn variant_unref = nullptr;
    void* sys_bus = nullptr;
    bool ready = false;
};

GioApi g_gio{};
std::mutex g_bt_mutex;
int g_last_bt_delay = 0;
std::chrono::steady_clock::time_point g_last_bt_query{};

void load_gio() {
    void* gio = dlopen("libgio-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!gio) gio = dlopen("libgio-2.0.so", RTLD_LAZY | RTLD_LOCAL);
    void* glib = dlopen("libglib-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!glib) glib = dlopen("libglib-2.0.so", RTLD_LAZY | RTLD_LOCAL);
    if (!glib) glib = gio;
    if (!gio) return;
    bind_optional(gio, g_gio.bus_get_sync, "g_bus_get_sync");
    bind_optional(gio, g_gio.bus_call_sync, "g_dbus_connection_call_sync");
    bind_optional(glib, g_gio.variant_n_children, "g_variant_n_children");
    bind_optional(glib, g_gio.variant_get_child_value, "g_variant_get_child_value");
    bind_optional(glib, g_gio.variant_lookup_value, "g_variant_lookup_value");
    bind_optional(glib, g_gio.variant_get_type_string, "g_variant_get_type_string");
    bind_optional(glib, g_gio.variant_get_string, "g_variant_get_string");
    bind_optional(glib, g_gio.variant_get_uint16, "g_variant_get_uint16");
    bind_optional(glib, g_gio.variant_unref, "g_variant_unref");
    if (g_gio.bus_get_sync && g_gio.bus_call_sync && g_gio.variant_n_children && g_gio.variant_get_child_value &&
        g_gio.variant_lookup_value && g_gio.variant_get_type_string && g_gio.variant_get_string &&
        g_gio.variant_get_uint16 && g_gio.variant_unref) {
        g_gio.sys_bus = g_gio.bus_get_sync(1 /* G_BUS_TYPE_SYSTEM */, nullptr, nullptr);
        g_gio.ready = (g_gio.sys_bus != nullptr);
    }
}

using PowerLockFn = int (*)(int type, int timeout_ms);
using PowerUnlockFn = int (*)(int type);

struct PowerApi {
    PowerLockFn request_lock = nullptr;
    PowerUnlockFn release_lock = nullptr;
    bool loaded = false;
};

PowerApi g_power{};
std::mutex g_power_mu;
bool g_display_locked = false;
bool g_display_lock_denied = false;

void load_power() {
    void* dev = dlopen("libcapi-system-device.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!dev) dev = dlopen("libcapi-system-device.so", RTLD_LAZY | RTLD_LOCAL);
    if (!dev) return;
    bind_optional(dev, g_power.request_lock, "device_power_request_lock");
    bind_optional(dev, g_power.release_lock, "device_power_release_lock");
    g_power.loaded = (g_power.request_lock && g_power.release_lock);
}

}  // namespace

const Api* api() {
    static std::once_flag once;
    std::call_once(once, load);
    return g_loaded;
}

int query_bt_audio_delay_ms() {
    static std::once_flag gio_once;
    std::call_once(gio_once, load_gio);
    if (!g_gio.ready) return -1;

    std::lock_guard<std::mutex> lock(g_bt_mutex);
    auto now = std::chrono::steady_clock::now();
    if (g_last_bt_query != std::chrono::steady_clock::time_point{} &&
        now - g_last_bt_query < std::chrono::seconds(2)) {
        return g_last_bt_delay;
    }
    g_last_bt_query = now;

    void* res = g_gio.bus_call_sync(g_gio.sys_bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
                                    "GetManagedObjects", nullptr, nullptr, 0, 200, nullptr, nullptr);
    if (!res) {
        g_last_bt_delay = -1;
        return -1;
    }

    // Read (a{oa{sa{sv}}}) directly via GVariant without g_variant_print formatting/string scanning,
    // aligning with Tizen 10's kdbus GVariantVector fast path.
    unsigned long best_raw = 0;
    bool found_active = false;
    bool picked_active = false;
    if (g_gio.variant_n_children(res) >= 1) {
        void* objects = g_gio.variant_get_child_value(res, 0);
        if (objects) {
            const size_t n = g_gio.variant_n_children(objects);
            for (size_t i = 0; i < n; ++i) {
                void* entry = g_gio.variant_get_child_value(objects, i);
                if (!entry) continue;
                if (g_gio.variant_n_children(entry) >= 2) {
                    void* ifaces = g_gio.variant_get_child_value(entry, 1);
                    if (ifaces) {
                        void* props = g_gio.variant_lookup_value(ifaces, "org.bluez.MediaTransport1", nullptr);
                        if (props) {
                            bool is_active = false;
                            bool is_pending = false;
                            void* state_v = g_gio.variant_lookup_value(props, "State", nullptr);
                            if (state_v) {
                                const char* ts = g_gio.variant_get_type_string(state_v);
                                if (ts && std::strcmp(ts, "s") == 0) {
                                    const char* st = g_gio.variant_get_string(state_v, nullptr);
                                    if (st) {
                                        is_active = (std::strcmp(st, "active") == 0);
                                        is_pending = (std::strcmp(st, "pending") == 0);
                                    }
                                }
                                g_gio.variant_unref(state_v);
                            }
                            if (is_active || is_pending) {
                                found_active = true;
                                void* delay_v = g_gio.variant_lookup_value(props, "Delay", nullptr);
                                if (delay_v) {
                                    const char* ts = g_gio.variant_get_type_string(delay_v);
                                    if (ts && std::strcmp(ts, "q") == 0) {
                                        const uint16_t raw = g_gio.variant_get_uint16(delay_v);
                                        if (raw > 0 && (is_active || !picked_active)) {
                                            best_raw = raw;
                                            if (is_active) picked_active = true;
                                        }
                                    }
                                    g_gio.variant_unref(delay_v);
                                }
                            }
                            g_gio.variant_unref(props);
                        }
                        g_gio.variant_unref(ifaces);
                    }
                }
                g_gio.variant_unref(entry);
            }
            g_gio.variant_unref(objects);
        }
    }
    g_gio.variant_unref(res);

    if (!found_active) {
        g_last_bt_delay = 0;
        return 0;
    }
    // BlueZ MediaTransport1.Delay is in 1/10 ms (100 us) units; add 30 ms for A2DP encoder latency.
    // If an active A2DP transport omits DelayReport, fall back to 180 ms only while streaming.
    int delay_ms = (best_raw > 0) ? std::clamp(static_cast<int>((best_raw + 5) / 10) + 30, 40, 600) : 180;
    g_last_bt_delay = delay_ms;
    return delay_ms;
}

void set_display_wake_lock(bool on) {
    static std::once_flag power_once;
    std::call_once(power_once, load_power);
    if (!g_power.loaded) return;
    constexpr int kPowerLockDisplayNormal = 1;
    // TIZEN_ERROR_NOT_SUPPORTED (-(0x40000000 - 2)): expected on Tizen TV profiles (e.g. Tizen 10.0)
    // where POWER_LOCK_DISPLAY is unsupported even with the display privilege declared.
    constexpr int kTizenErrorNotSupported = -1073741822;
    std::lock_guard<std::mutex> lock(g_power_mu);
    if (on) {
        if (g_display_locked || g_display_lock_denied) return;
        const int rc = g_power.request_lock(kPowerLockDisplayNormal, 0);
        if (rc == 0) {
            g_display_locked = true;
        } else {
            g_display_lock_denied = true;
            if (rc != kTizenErrorNotSupported) {
                OLOG("power: device_power_request_lock(DISPLAY_NORMAL) -> %d", rc);
            }
        }
    } else if (g_display_locked) {
        g_power.release_lock(kPowerLockDisplayNormal);
        g_display_locked = false;
    }
}

}  // namespace omega::esp
