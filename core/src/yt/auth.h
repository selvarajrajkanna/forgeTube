#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace omega::yt {

struct DeviceCode {
    std::string device_code, user_code, verification_url;
    int interval_s = 5;
    int expires_in_s = 1800;
};

enum class PollResult { Pending, SlowDown, Done, Denied, Expired, Failed };

// One signed-in Google account: its OAuth token, the client pair that issued it, and a cached profile for the
// account picker (so the UI need not hit the network to draw avatars).
struct Account {
    std::string id;  // stable, assigned on sign-in, persisted
    std::string refresh_token, client_id, client_secret;
    std::string name, handle, photo;   // cached profile (may be empty until first fetched)
    std::string access_token;          // persisted OAuth access token (~1 h TTL) to skip cold-start refresh
    int64_t access_expires_epoch = 0;  // Unix epoch seconds when access_token expires
};

// Google OAuth 2.0 device flow + multi-account store, backed by Rust `omega_rust::auth`.
class Auth {
public:
    void init(const std::string& store_path);
    bool begin(DeviceCode& out, std::string& error);
    PollResult poll(const DeviceCode& code, std::string& error);
    void sign_out();
    bool signed_in();
    std::string access_token(std::string& error);

    std::vector<Account> accounts();
    std::string active_id();
    bool switch_to(const std::string& id);
    void cache_profile(const std::string& id, const std::string& name, const std::string& handle,
                       const std::string& photo);
};

Auth& shared_auth();

// The device page with the code pre-filled: the QR target, so a phone only has to confirm.
std::string prefilled_verification_url(const std::string& verification_url, const std::string& user_code);

}  // namespace omega::yt
