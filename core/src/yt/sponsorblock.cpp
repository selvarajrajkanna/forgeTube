#include "yt/sponsorblock.h"

#include <psa/crypto.h>

#include "net/http.h"
#include "util/log.h"
#include "util/remote_config.h"
#include "util/yjson.h"

namespace omega::yt {
namespace {

constexpr const char* kCategories =
    "%5B%22sponsor%22,%22selfpromo%22,%22interaction%22,%22intro%22,%22outro%22,%22preview%22,"
    "%22music_offtopic%22,%22filler%22%5D";

std::string sha256_hex(const std::string& s) {
    unsigned char digest[32]{};
    size_t digest_len = 0;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, reinterpret_cast<const unsigned char*>(s.data()), s.size(), digest,
                         sizeof(digest), &digest_len) != PSA_SUCCESS ||
        digest_len != sizeof(digest)) {
        return {};
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned char b : digest) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
    return out;
}

}  // namespace

bool sponsor_segments(const std::string& video_id, std::vector<SkipSegment>& out, std::string& error) {
    out.clear();
    net::Request req;
    req.url = cfg::str({"sponsorblock", "api"}) + "/api/skipSegments/" + sha256_hex(video_id).substr(0, 4) +
              "?categories=" + kCategories + "&actionType=skip";
    req.headers = {{"User-Agent", "forgetube"}};
    net::Response res = net::fetch(req);
    if (res.status == 404) return true;  // no segments for any video of this prefix
    if (!res.ok()) {
        error = "sponsorblock: " + (res.error.empty() ? "http " + std::to_string(res.status) : res.error);
        return false;
    }
    yjson::ReadDoc doc = yjson::ReadDoc::parse(res.body);
    yyjson_val* root = doc.root();
    if (!yyjson_is_arr(root)) {
        error = "sponsorblock: invalid json";
        return false;
    }
    yyjson_arr_iter vit = yyjson_arr_iter_with(root);
    while (yyjson_val* video = yyjson_arr_iter_next(&vit)) {
        if (!yyjson_is_obj(video) || yjson::get_str(video, "videoID") != video_id) continue;
        yyjson_val* segs = yyjson_obj_get(video, "segments");
        if (!yyjson_is_arr(segs)) continue;
        yyjson_arr_iter sit = yyjson_arr_iter_with(segs);
        while (yyjson_val* seg = yyjson_arr_iter_next(&sit)) {
            if (!yyjson_is_obj(seg)) continue;
            yyjson_val* range = yyjson_obj_get(seg, "segment");
            if (!yyjson_is_arr(range) || yyjson_arr_size(range) != 2) continue;
            yyjson_val* r0 = yyjson_arr_get(range, 0);
            yyjson_val* r1 = yyjson_arr_get(range, 1);
            if (!yyjson_is_num(r0) || !yyjson_is_num(r1)) continue;
            out.push_back({yjson::get_str(seg, "category"), yyjson_get_num(r0), yyjson_get_num(r1)});
        }
    }
    OLOG("sponsorblock %s: %zu segments", video_id.c_str(), out.size());
    return true;
}

}  // namespace omega::yt
