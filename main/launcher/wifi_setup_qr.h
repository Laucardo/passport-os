#pragma once

#include <string>

inline std::string wifi_setup_qr_payload(const std::string &ssid, const std::string &password) {
    if (ssid.empty() || password.empty()) return {};
    std::string payload = "WIFI:T:WPA;S:";
    auto append_field = [&](const std::string &field) {
        for (char c : field) {
            if (c == '\\' || c == ';' || c == ',' || c == ':' || c == '"') payload += '\\';
            payload += c;
        }
    };
    append_field(ssid);
    payload += ";P:";
    append_field(password);
    payload += ";;";
    return payload;
}
