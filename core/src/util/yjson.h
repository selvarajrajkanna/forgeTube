#pragma once

#include <yyjson.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace omega::yjson {

// Returns true if `s` is valid UTF-8 (fast path avoids any allocation on clean ASCII/UTF-8 strings).
inline bool is_valid_utf8(std::string_view s) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c < 0x80u) {
            ++i;
            continue;
        }
        if ((c & 0xE0u) == 0xC0u) {
            if (i + 1 >= n || c < 0xC2u || (p[i + 1] & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            if (i + 2 >= n || (p[i + 1] & 0xC0u) != 0x80u || (p[i + 2] & 0xC0u) != 0x80u) return false;
            if ((c == 0xE0u && p[i + 1] < 0xA0u) || (c == 0xEDu && p[i + 1] >= 0xA0u)) return false;
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (i + 3 >= n || c > 0xF4u || (p[i + 1] & 0xC0u) != 0x80u || (p[i + 2] & 0xC0u) != 0x80u ||
                (p[i + 3] & 0xC0u) != 0x80u)
                return false;
            if ((c == 0xF0u && p[i + 1] < 0x90u) || (c == 0xF4u && p[i + 1] >= 0x90u)) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

// Replaces invalid UTF-8 bytes with U+FFFD (matching nlohmann::json::error_handler_t::replace).
inline std::string sanitize_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c < 0x80u) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        if ((c & 0xE0u) == 0xC0u && i + 1 < n && c >= 0xC2u && (p[i + 1] & 0xC0u) == 0x80u) {
            out.append(reinterpret_cast<const char*>(p + i), 2);
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < n && (p[i + 1] & 0xC0u) == 0x80u && (p[i + 2] & 0xC0u) == 0x80u &&
                   !(c == 0xE0u && p[i + 1] < 0xA0u) && !(c == 0xEDu && p[i + 1] >= 0xA0u)) {
            out.append(reinterpret_cast<const char*>(p + i), 3);
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < n && c <= 0xF4u && (p[i + 1] & 0xC0u) == 0x80u &&
                   (p[i + 2] & 0xC0u) == 0x80u && (p[i + 3] & 0xC0u) == 0x80u &&
                   !(c == 0xF0u && p[i + 1] < 0x90u) && !(c == 0xF4u && p[i + 1] >= 0x90u)) {
            out.append(reinterpret_cast<const char*>(p + i), 4);
            i += 4;
        } else {
            out.append("\xEF\xBF\xBD", 3);
            ++i;
        }
    }
    return out;
}

// RAII wrapper for an immutable yyjson_doc.
struct ReadDoc {
    yyjson_doc* doc = nullptr;
    ReadDoc() = default;
    explicit ReadDoc(yyjson_doc* d) : doc(d) {}
    ~ReadDoc() { reset(); }
    ReadDoc(ReadDoc&& o) noexcept : doc(o.doc) { o.doc = nullptr; }
    ReadDoc& operator=(ReadDoc&& o) noexcept {
        if (this != &o) {
            reset();
            doc = o.doc;
            o.doc = nullptr;
        }
        return *this;
    }
    ReadDoc(const ReadDoc&) = delete;
    ReadDoc& operator=(const ReadDoc&) = delete;
    yyjson_val* root() const { return doc ? yyjson_doc_get_root(doc) : nullptr; }
    explicit operator bool() const { return doc != nullptr; }
    void reset() {
        if (doc) {
            yyjson_doc_free(doc);
            doc = nullptr;
        }
    }
    static ReadDoc parse(std::string_view s) {
        if (s.empty()) return {};
        return ReadDoc(yyjson_read(s.data(), s.size(), 0));
    }
};

// Safe immutable value getters (never throw or abort on type mismatch).
inline std::string get_str(yyjson_val* obj, const char* key, std::string_view def = {}) {
    if (!yyjson_is_obj(obj)) return std::string(def);
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (!yyjson_is_str(v)) return std::string(def);
    const char* s = yyjson_get_str(v);
    return s ? std::string(s, yyjson_get_len(v)) : std::string(def);
}

inline int64_t get_int64(yyjson_val* obj, const char* key, int64_t def = 0) {
    if (!yyjson_is_obj(obj)) return def;
    yyjson_val* v = yyjson_obj_get(obj, key);
    if (!v) return def;
    if (yyjson_is_sint(v)) return yyjson_get_sint(v);
    if (yyjson_is_uint(v)) return static_cast<int64_t>(yyjson_get_uint(v));
    if (yyjson_is_real(v)) return static_cast<int64_t>(yyjson_get_real(v));
    return def;
}

inline int get_int(yyjson_val* obj, const char* key, int def = 0) {
    return static_cast<int>(get_int64(obj, key, def));
}

inline bool get_bool(yyjson_val* obj, const char* key, bool def = false) {
    if (!yyjson_is_obj(obj)) return def;
    yyjson_val* v = yyjson_obj_get(obj, key);
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : def;
}

// RAII wrapper for a mutable yyjson_mut_doc used to serialize JSON without nlohmann/json.
struct MutDoc {
    yyjson_mut_doc* doc = nullptr;
    MutDoc() : doc(yyjson_mut_doc_new(nullptr)) {}
    explicit MutDoc(yyjson_mut_doc* d) : doc(d) {}
    ~MutDoc() { reset(); }
    MutDoc(MutDoc&& o) noexcept : doc(o.doc) { o.doc = nullptr; }
    MutDoc& operator=(MutDoc&& o) noexcept {
        if (this != &o) {
            reset();
            doc = o.doc;
            o.doc = nullptr;
        }
        return *this;
    }
    MutDoc(const MutDoc&) = delete;
    MutDoc& operator=(const MutDoc&) = delete;
    void reset() {
        if (doc) {
            yyjson_mut_doc_free(doc);
            doc = nullptr;
        }
    }
    yyjson_mut_val* obj() { return yyjson_mut_obj(doc); }
    yyjson_mut_val* arr() { return yyjson_mut_arr(doc); }
    void set_root(yyjson_mut_val* r) { yyjson_mut_doc_set_root(doc, r); }

    yyjson_mut_val* str_val(std::string_view s) {
        if (s.empty()) return yyjson_mut_str(doc, "");
        if (is_valid_utf8(s)) return yyjson_mut_strncpy(doc, s.data(), s.size());
        std::string clean = sanitize_utf8(s);
        return yyjson_mut_strncpy(doc, clean.data(), clean.size());
    }

    // Object helpers (all keys are string literals -> zero-copy key pointer; values copied into arena).
    void add_str(yyjson_mut_val* o, const char* k, std::string_view v) {
        yyjson_mut_obj_add(o, yyjson_mut_str(doc, k), str_val(v));
    }
    void put_str(yyjson_mut_val* o, const char* k, std::string_view v) {
        yyjson_mut_obj_put(o, yyjson_mut_str(doc, k), str_val(v));
    }
    void add_bool(yyjson_mut_val* o, const char* k, bool v) {
        yyjson_mut_obj_add(o, yyjson_mut_str(doc, k), yyjson_mut_bool(doc, v));
    }
    void add_int(yyjson_mut_val* o, const char* k, int64_t v) {
        yyjson_mut_obj_add(o, yyjson_mut_str(doc, k), yyjson_mut_sint(doc, v));
    }
    void add_uint(yyjson_mut_val* o, const char* k, uint64_t v) {
        yyjson_mut_obj_add(o, yyjson_mut_str(doc, k), yyjson_mut_uint(doc, v));
    }
    void add_real(yyjson_mut_val* o, const char* k, double v) {
        yyjson_mut_obj_add(o, yyjson_mut_str(doc, k), std::isfinite(v) ? yyjson_mut_real(doc, v) : yyjson_mut_null(doc));
    }
    void add_null(yyjson_mut_val* o, const char* k) {
        yyjson_mut_obj_add(o, yyjson_mut_str(doc, k), yyjson_mut_null(doc));
    }
    void add_val(yyjson_mut_val* o, const char* k, yyjson_mut_val* v) {
        yyjson_mut_obj_add(o, yyjson_mut_str(doc, k), v);
    }
    void put_val(yyjson_mut_val* o, const char* k, yyjson_mut_val* v) {
        yyjson_mut_obj_put(o, yyjson_mut_str(doc, k), v);
    }
    void arr_append(yyjson_mut_val* a, yyjson_mut_val* v) { yyjson_mut_arr_append(a, v); }
    void arr_append_str(yyjson_mut_val* a, std::string_view v) { yyjson_mut_arr_append(a, str_val(v)); }

    // Parse a JSON object string (e.g. ClientConfig::context_json) into a mutable object in this doc.
    yyjson_mut_val* copy_obj_from_json(std::string_view raw) {
        if (!raw.empty()) {
            ReadDoc rd = ReadDoc::parse(raw);
            if (yyjson_val* r = rd.root(); yyjson_is_obj(r)) {
                if (yyjson_mut_val* cp = yyjson_val_mut_copy(doc, r)) return cp;
            }
        }
        return yyjson_mut_obj(doc);
    }

    std::string dump() const {
        if (!doc) return "{}";
        size_t len = 0;
        char* raw = yyjson_mut_write(doc, 0, &len);
        if (!raw) return "{}";
        std::string out(raw, len);
        std::free(raw);
        return out;
    }

    std::string dump(yyjson_mut_val* r) {
        set_root(r);
        return dump();
    }

    // Ownership transferred to caller (freed with std::free / omega_free).
    char* dump_malloc() const {
        if (doc) {
            size_t len = 0;
            char* raw = yyjson_mut_write(doc, 0, &len);
            if (raw) return raw;
        }
        char* fb = static_cast<char*>(std::malloc(3));
        if (fb) std::memcpy(fb, "{}", 3);
        return fb;
    }

    char* dump_malloc(yyjson_mut_val* r) {
        set_root(r);
        return dump_malloc();
    }
};

}  // namespace omega::yjson
