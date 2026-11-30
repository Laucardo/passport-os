"""Exercise the phone hotspot's Wi-Fi QR credentials and import-window checks."""
import os
from pathlib import Path
import subprocess
import tempfile

source = Path("components/esp-wifi-connect/wifi_configuration_ap.cc").read_text(encoding="utf-8")
gate = source[source.index("static uint32_t socket_ipv4"):source.index("void WifiConfigurationAp::StartAccessPoint")]
prelude = r"""
#include "launcher/wifi_setup_qr.h"
#include <cassert>
#include <cstdint>
#include <cstring>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#endif
#define CONFIG_LWIP_IPV6 1
constexpr int ESP_OK = 0;
struct IP { uint32_t addr; };
struct esp_netif_ip_info_t { IP ip, netmask; };
struct Station { uint8_t mac[6]; };
struct wifi_sta_list_t { Station sta[4]; int num; };
struct esp_netif_pair_mac_ip_t { uint8_t mac[6]; IP ip; };
struct Netif { esp_netif_ip_info_t info; bool up; };
Netif hotspot{}, upstream{};
sockaddr_storage local{}, remote{};
int64_t now = 100;
int connected = 1;
uint32_t leased_ip;
bool lookup_failed = false;
int64_t esp_timer_get_time() { return now; }
bool esp_netif_is_netif_up(Netif *n) { return n->up; }
Netif *esp_netif_get_handle_from_ifkey(const char *) { return &upstream; }
int esp_netif_get_ip_info(Netif *n, esp_netif_ip_info_t *out) { *out = n->info; return ESP_OK; }
int esp_wifi_ap_get_sta_list(wifi_sta_list_t *list) {
    list->num = connected;
    list->sta[0].mac[0] = 42;
    return ESP_OK;
}
int esp_netif_dhcps_get_clients_by_mac(Netif *n, int count, esp_netif_pair_mac_ip_t *client) {
    assert(n == &hotspot && count == 1 && client->mac[0] == 42);
    client->ip.addr = leased_ip;
    return lookup_failed ? -1 : ESP_OK;
}
#define getsockname local_name
#define getpeername peer_name
int local_name(int fd, sockaddr *out, socklen_t *) {
    std::memcpy(out, &local, sizeof(local));
    return fd < 0 ? -1 : 0;
}
int peer_name(int fd, sockaddr *out, socklen_t *) {
    std::memcpy(out, &remote, sizeof(remote));
    return fd < 0 ? -1 : 0;
}
struct WifiConfigurationAp {
    Netif *ap_netif_ = &hotspot;
    int64_t import_deadline_us_ = 200;
    bool IsProtectedClient(int fd) const;
};
"""
checks = r"""
sockaddr_storage ipv4(uint32_t ip, bool mapped = false) {
    sockaddr_storage result{};
    if (mapped) {
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_addr.s6_addr[10] = a.sin6_addr.s6_addr[11] = 0xff;
        memcpy(a.sin6_addr.s6_addr + 12, &ip, 4);
        memcpy(&result, &a, sizeof(a));
    } else {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = ip;
        memcpy(&result, &a, sizeof(a));
    }
    return result;
}
int main() {
    assert(wifi_setup_qr_payload("Passport-WiFi-1234", "ABCD2345") ==
           "WIFI:T:WPA;S:Passport-WiFi-1234;P:ABCD2345;;");
    assert(wifi_setup_qr_payload(R"(a\b;c,d:e"f)", R"("e:d,c;b\a)") ==
           R"(WIFI:T:WPA;S:a\\b\;c\,d\:e\"f;P:\"e\:d\,c\;b\\a;;)");
    assert(wifi_setup_qr_payload("", "ABCD2345").empty());
    assert(wifi_setup_qr_payload("Passport-WiFi-1234", "").empty());

    const uint8_t ap[4]{192,168,4,1}, phone[4]{192,168,4,2}, mask[4]{255,255,255,0};
    memcpy(&hotspot.info.ip.addr, ap, 4);
    memcpy(&leased_ip, phone, 4);
    memcpy(&hotspot.info.netmask.addr, mask, 4);
    WifiConfigurationAp portal;
    for (bool mapped : {false, true}) {
        local = ipv4(hotspot.info.ip.addr, mapped);
        remote = ipv4(leased_ip, mapped);
        assert(portal.IsProtectedClient(1));
        assert(!portal.IsProtectedClient(-1));
        local = ipv4(leased_ip, mapped);
        assert(!portal.IsProtectedClient(1));
    }
    local = ipv4(hotspot.info.ip.addr);
    remote = ipv4(leased_ip ^ 1);
    assert(!portal.IsProtectedClient(1));
    remote = ipv4(leased_ip);
    upstream.up = true;
    upstream.info = hotspot.info;
    assert(!portal.IsProtectedClient(1));
    upstream.up = false;
    connected = 2;
    assert(!portal.IsProtectedClient(1));
    connected = 0;
    assert(!portal.IsProtectedClient(1));
    connected = 1;
    lookup_failed = true;
    assert(!portal.IsProtectedClient(1));
    lookup_failed = false;
    now = portal.import_deadline_us_;
    assert(!portal.IsProtectedClient(1));
    now = 100;
    portal.import_deadline_us_ = 0;
    assert(!portal.IsProtectedClient(1));
}
"""
with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "portal.cc"
    binary = Path(tmp) / ("portal.exe" if os.name == "nt" else "portal")
    cpp.write_text("#include <initializer_list>\n" + prelude + gate + checks, encoding="utf-8")
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-Imain", str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("Protected hotspot: Wi-Fi QR payload, AP socket, mapped IPv4, DHCP lease, overlapping LAN, window expiry PASS")
