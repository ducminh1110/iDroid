// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/wifi.cpp and the Wi-Fi host link in kernel/hostlink.cpp
// (built for Android, run on the device or arm64 Linux via scripts/test-host.sh):
// 1. Unix socket report ingestion and validation (including security bounds).
// 2. Apple80211 ioctls: STATE, ASSOCIATE_RESULT, RSSI dBm unit, RSSI_BOUNDS,
//    channel-filtered SCAN_REQ/SCAN_RESULT, and Open/Unknown vs WPA2/WPA3 security.
// 3. PF_SYSTEM SYSPROTO_EVENT delivery: host power transitions, 0x21c-byte ASSOC_DONE,
//    data-link "en" unit 0, effective en0 IPv4 transitions (VPN/handover), and Wi-Fi
//    loss with cellular active.
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/battery.h"
#include "../../kernel/darwin.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/shm.h"
#include "../../kernel/torch.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"
#include "../../kernel/wifi.h"

namespace idroid {

uint32_t g_log_mask = 0;

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}

namespace battery {
void report(const Report&) {}
}  // namespace battery

namespace torch {
void set_bridge_enabled() {}
void report(const Status&) {}
bool desired(uint32_t*, float*, uint32_t*, int32_t*) { return false; }
void clear_owner_if(int32_t) {}
void wait_desired_change(uint32_t, int) {}
}  // namespace torch

static std::atomic<uint32_t> g_mock_en0_addr{0};
static std::atomic<uint32_t> g_mock_en0_mask{0};

namespace trap {
bool net_en0_ipv4(uint32_t* addr, uint32_t* mask) {
  uint32_t a = g_mock_en0_addr.load(std::memory_order_acquire);
  uint32_t m = g_mock_en0_mask.load(std::memory_order_acquire);
  if (addr) *addr = a;
  if (mask) *mask = m;
  return a != 0;
}
}  // namespace trap

}  // namespace idroid

using namespace idroid;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    ++g_failures;
  }
}

struct A80211Req {
  char ifname[16];
  uint32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  uint32_t pad;
  uint64_t req_data;
};
static_assert(sizeof(A80211Req) == 40);

struct A80211Channel {
  uint32_t version;
  uint32_t channel;
  uint32_t flags;
};
static_assert(sizeof(A80211Channel) == 12);

struct KevFilter {
  uint32_t vendor;
  uint32_t kev_class;
  uint32_t kev_subclass;
};

struct KevMsg {
  uint32_t total_size;
  uint32_t vendor_code;
  uint32_t kev_class;
  uint32_t kev_subclass;
  uint32_t id;
  uint32_t event_code;
  uint8_t data[600];
};

constexpr uint32_t kSiocGA80211 = 0xc02869c9u;
constexpr uint32_t kSiocSA80211 = 0x802869c8u;

uint8_t* g_guest_mem = nullptr;

uint8_t* init_guest_mem() {
  const uint64_t hints[] = {vm::kGuestLo, vm::kGuestLo + (1ull << 32), vm::kGuestLo + (1ull << 33)};
  for (uint64_t hint : hints) {
    void* p = mmap(reinterpret_cast<void*>(hint), 1 << 20, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED && vm::range_in_guest(reinterpret_cast<uint64_t>(p), 1 << 20))
      return static_cast<uint8_t*>(p);
    if (p != MAP_FAILED) munmap(p, 1 << 20);
  }
  fprintf(stderr, "wifitest: mmap guest memory failed\n");
  exit(1);
}

trap::Sys a80211_get(uint32_t type, void* buf, uint32_t len, int32_t* out_val = nullptr) {
  auto* req = reinterpret_cast<A80211Req*>(g_guest_mem);
  uint8_t* gbuf = g_guest_mem + 256;
  memset(req, 0, sizeof *req);
  memcpy(req->ifname, "en0", 4);
  req->req_type = type;
  req->req_len = len;
  req->req_data = buf ? reinterpret_cast<uint64_t>(gbuf) : 0;
  if (buf && len) memcpy(gbuf, buf, len);
  trap::Sys res{};
  bool handled = wifi::handle_ioctl(0, kSiocGA80211, reinterpret_cast<uint64_t>(req), &res);
  check(handled, "SIOCGA80211 handled");
  if (buf && len) memcpy(buf, gbuf, len);
  if (out_val) *out_val = req->req_val;
  return res;
}

trap::Sys a80211_set(uint32_t type, void* buf, uint32_t len) {
  auto* req = reinterpret_cast<A80211Req*>(g_guest_mem);
  uint8_t* gbuf = g_guest_mem + 256;
  memset(req, 0, sizeof *req);
  memcpy(req->ifname, "en0", 4);
  req->req_type = type;
  req->req_len = len;
  req->req_data = buf ? reinterpret_cast<uint64_t>(gbuf) : 0;
  if (buf && len) memcpy(gbuf, buf, len);
  trap::Sys res{};
  bool handled = wifi::handle_ioctl(0, kSiocSA80211, reinterpret_cast<uint64_t>(req), &res);
  check(handled, "SIOCSA80211 handled");
  return res;
}

bool has_ie(const uint8_t* ies, size_t len, uint8_t target_id, uint8_t* out_akm = nullptr) {
  size_t pos = 0;
  while (pos + 2 <= len) {
    uint8_t id = ies[pos];
    uint8_t elen = ies[pos + 1];
    if (pos + 2 + elen > len) break;
    if (id == target_id) {
      if (out_akm && id == 48 && elen >= 18) *out_akm = ies[pos + 2 + 17];
      return true;
    }
    pos += 2 + elen;
  }
  return false;
}

int open_filtered_kev(uint32_t kev_class, uint32_t kev_subclass) {
  int fd = wifi::open_kev_socket();
  check(fd >= 0, "open_kev_socket succeeded");
  auto* f = reinterpret_cast<KevFilter*>(g_guest_mem + 128);
  *f = KevFilter{1, kev_class, kev_subclass};
  trap::Sys res{};
  check(wifi::set_kev_filter(fd, reinterpret_cast<uint64_t>(f), &res) && !res.err,
        "set_kev_filter succeeded");
  return fd;
}

bool recv_kev(int fd, KevMsg* out, int timeout_ms = 500) {
  pollfd pfd{fd, POLLIN, 0};
  if (poll(&pfd, 1, timeout_ms) <= 0) return false;
  memset(out, 0, sizeof *out);
  ssize_t n = recv(fd, out, sizeof *out, 0);
  return n >= 24;
}

wifi::Report make_report(const char* ssid, uint8_t sec, uint32_t freq, uint32_t wifi_ip) {
  wifi::Report r{};
  r.powered = 1;
  r.associated = 1;
  r.rssi = -42;
  r.frequency = freq;
  r.link_speed = 866;
  r.ipv4_addr = wifi_ip;
  r.ipv4_mask = htonl(0xffffff00u);
  r.ipv4_gw = htonl(0xc0a80101u);
  r.ssid_len = static_cast<uint32_t>(strlen(ssid));
  memcpy(r.ssid, ssid, r.ssid_len);
  static constexpr uint8_t kBssid[6] = {0x02, 0xd2, 0x7a, 0x11, 0x22, 0x33};
  memcpy(r.bssid, kBssid, 6);
  r.security = sec;
  return r;
}

bool send_framed_report(int fd, const wifi::Report& r) {
  uint8_t pkt[4 + sizeof(wifi::Report)];
  uint32_t magic = wifi::kReportMagic;
  memcpy(pkt, &magic, 4);
  memcpy(pkt + 4, &r, sizeof r);
  return send(fd, pkt, sizeof pkt, 0) == static_cast<ssize_t>(sizeof pkt);
}

bool send_framed_scans(int fd, uint32_t seq, const std::vector<wifi::ScanEntry>& entries) {
  std::vector<uint8_t> pkt(12 + entries.size() * sizeof(wifi::ScanEntry), 0);
  uint32_t magic = wifi::kScanMagic;
  uint32_t count = static_cast<uint32_t>(entries.size());
  memcpy(pkt.data() + 0, &magic, 4);
  memcpy(pkt.data() + 4, &seq, 4);
  memcpy(pkt.data() + 8, &count, 4);
  if (!entries.empty())
    memcpy(pkt.data() + 12, entries.data(), entries.size() * sizeof(wifi::ScanEntry));
  size_t off = 0;
  while (off < pkt.size()) {
    ssize_t n = send(fd, pkt.data() + off, pkt.size() - off, 0);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

bool recv_command(int fd, wifi::Command* out, int timeout_ms = 1000) {
  uint8_t* p = reinterpret_cast<uint8_t*>(out);
  size_t off = 0;
  while (off < sizeof(*out)) {
    pollfd pfd{fd, POLLIN, 0};
    if (poll(&pfd, 1, timeout_ms) <= 0) return false;
    ssize_t n = recv(fd, p + off, sizeof(*out) - off, 0);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

void test_socket_and_security() {
  int pair[2];
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0,
        "wifi client socketpair");
  std::thread reader([fd = pair[0]]() {
    hostlink::serve_wifi_client(fd);
    close(fd);
  });

  const uint32_t eff_ip = htonl(0x0a000002u);
  g_mock_en0_addr.store(eff_ip, std::memory_order_release);
  g_mock_en0_mask.store(htonl(0xffffff00u), std::memory_order_release);

  wifi::Report wpa2 = make_report("CorpWiFi", wifi::kSecWpa2Psk, 5240, htonl(0xc0a80132u));
  check(send_framed_report(pair[1], wpa2), "send WPA2 report over socket");
  check(wifi::wait_for_report(), "wait_for_report woke up");

  // Reject out-of-range security without overwriting the current report.
  wifi::Report bad = wpa2;
  bad.security = 99;
  bad.rssi = -99;
  check(send_framed_report(pair[1], bad), "send invalid security report");
  close(pair[1]);
  reader.join();

  wifi::Report cur{};
  wifi::current(&cur);
  check(cur.rssi == -42 && cur.security == wifi::kSecWpa2Psk,
        "invalid security report ignored");

  // STATE (13), ASSOCIATE_RESULT (21), RSSI (16) dBm unit, RSSI_BOUNDS (106).
  int32_t st_data[2] = {};
  int32_t st_val = 0;
  check(!a80211_get(13, st_data, sizeof st_data, &st_val).err &&
            st_val == 4 && st_data[0] == 1 && st_data[1] == 4,
        "STATE returns req_val=4 and {1, 4}");

  int32_t assoc_res = 0;
  check(!a80211_get(21, nullptr, 0, &assoc_res).err && assoc_res == 1,
        "ASSOCIATE_RESULT returns 1 on success");

  uint32_t rssi_buf[13] = {};
  check(!a80211_get(16, rssi_buf, sizeof rssi_buf).err &&
            rssi_buf[2] == 0 && static_cast<int32_t>(rssi_buf[3]) == -42,
        "RSSI uses APPLE80211_UNIT_DBM (0) and real value");

  int32_t bounds[4] = {};
  check(!a80211_get(106, bounds, sizeof bounds).err &&
            bounds[0] == 1 && bounds[1] == -100 && bounds[2] == -20 && bounds[3] == -80,
        "RSSI_BOUNDS returns {1, -100, -20, -80}");

  // WPA2-PSK: AUTH_TYPE upper == 8, Privacy bit set, RSN IE with AKM PSK (2).
  uint32_t auth[4] = {};
  check(!a80211_get(2, auth, sizeof auth).err && auth[1] == 1 && auth[2] == 8,
        "WPA2-PSK AUTH_TYPE upper is 8");
  std::vector<uint8_t> scan(2280, 0);
  check(!a80211_get(103, scan.data(), static_cast<uint32_t>(scan.size())).err,
        "CURRENT_NETWORK succeeds for WPA2");
  uint16_t cap = 0, ie_len = 0;
  uint8_t akm = 0;
  memcpy(&cap, scan.data() + 0x1a, 2);
  memcpy(&ie_len, scan.data() + 0x8a, 2);
  check((cap & 0x0010) != 0 && has_ie(scan.data() + 0x8c, ie_len, 48, &akm) && akm == 2,
        "WPA2 scan sets Privacy bit and PSK RSN IE");

  // Open network: NO Privacy bit, NO RSN IE, AUTH_TYPE upper == 0.
  wifi::report(make_report("CafeOpen", wifi::kSecOpen, 5240, htonl(0xc0a80132u)));
  memset(auth, 0, sizeof auth);
  check(!a80211_get(2, auth, sizeof auth).err && auth[1] == 1 && auth[2] == 0,
        "Open AUTH_TYPE upper is 0");
  std::fill(scan.begin(), scan.end(), 0);
  check(!a80211_get(103, scan.data(), static_cast<uint32_t>(scan.size())).err,
        "CURRENT_NETWORK succeeds for Open");
  memcpy(&cap, scan.data() + 0x1a, 2);
  memcpy(&ie_len, scan.data() + 0x8a, 2);
  check((cap & 0x0010) == 0 && !has_ie(scan.data() + 0x8c, ie_len, 48),
        "Open scan clears Privacy bit and omits RSN IE");

  // Unknown security must not claim WPA2 either.
  wifi::report(make_report("UnknownNet", wifi::kSecUnknown, 5240, htonl(0xc0a80132u)));
  memset(auth, 0, sizeof auth);
  check(!a80211_get(2, auth, sizeof auth).err && auth[2] == 0,
        "Unknown security AUTH_TYPE upper is 0");
  std::fill(scan.begin(), scan.end(), 0);
  check(!a80211_get(103, scan.data(), static_cast<uint32_t>(scan.size())).err,
        "CURRENT_NETWORK succeeds for Unknown");
  memcpy(&cap, scan.data() + 0x1a, 2);
  memcpy(&ie_len, scan.data() + 0x8a, 2);
  check((cap & 0x0010) == 0 && !has_ie(scan.data() + 0x8c, ie_len, 48),
        "Unknown security clears Privacy bit and omits RSN IE");

  // WPA3-SAE: Privacy bit set, RSN IE with AKM SAE (8), AUTH_TYPE upper == 64.
  wifi::report(make_report("HomeWPA3", wifi::kSecWpa3Sae, 5240, htonl(0xc0a80132u)));
  memset(auth, 0, sizeof auth);
  check(!a80211_get(2, auth, sizeof auth).err && auth[2] == 64,
        "WPA3-SAE AUTH_TYPE upper is 64");
  std::fill(scan.begin(), scan.end(), 0);
  check(!a80211_get(103, scan.data(), static_cast<uint32_t>(scan.size())).err,
        "CURRENT_NETWORK succeeds for WPA3");
  memcpy(&cap, scan.data() + 0x1a, 2);
  memcpy(&ie_len, scan.data() + 0x8a, 2);
  akm = 0;
  check((cap & 0x0010) != 0 && has_ie(scan.data() + 0x8c, ie_len, 48, &akm) && akm == 8,
        "WPA3 scan sets Privacy bit and SAE RSN IE");

  // Channel-filtered SCAN_REQ (10): current freq 5240 MHz = channel 48.
  std::vector<uint8_t> scan_req(0x48 + 2 * sizeof(A80211Channel), 0);
  uint32_t ch_n = 2;
  memcpy(scan_req.data() + 0x44, &ch_n, 4);
  A80211Channel miss_chs[2] = {{1, 1, 0x0a}, {1, 6, 0x0a}};
  memcpy(scan_req.data() + 0x48, miss_chs, sizeof miss_chs);
  check(!a80211_set(10, scan_req.data(), static_cast<uint32_t>(scan_req.size())).err,
        "SCAN_REQ with non-matching channels accepted");
  check(a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err == darwin::EIO_,
        "SCAN_RESULT returns EIO when channel does not match");

  A80211Channel hit_chs[2] = {{1, 36, 0x12}, {1, 48, 0x12}};
  memcpy(scan_req.data() + 0x48, hit_chs, sizeof hit_chs);
  check(!a80211_set(10, scan_req.data(), static_cast<uint32_t>(scan_req.size())).err,
        "SCAN_REQ with matching channel accepted");
  check(!a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err,
        "SCAN_RESULT yields entry on matching channel");
  check(a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err == darwin::EIO_,
        "SCAN_RESULT returns EIO after first entry");
}

void test_events_and_handover() {
  int fd_80211 = open_filtered_kev(6, 1);
  int fd_dl = open_filtered_kev(1, 2);
  int fd_inet = open_filtered_kev(1, 1);

  // Drain initial LINK_CHANGED sent by set_kev_filter when already associated.
  KevMsg msg{};
  check(recv_kev(fd_80211, &msg) && msg.event_code == 4,
        "initial 802.11 LINK_CHANGED delivered on filter setup");

  // Reasserting power in response to a notification must not generate another one.
  // Even a request for the opposite state cannot change the Android radio.
  uint32_t power[6] = {1, 1, 1};  // version, radio count, state[4]
  check(!a80211_set(19, power, sizeof power).err, "POWER on acknowledged");
  power[2] = 0;
  check(!a80211_set(19, power, sizeof power).err, "POWER off acknowledged");
  check(!a80211_get(19, power, sizeof power).err && power[2] == 1,
        "POWER still reports Android's state");
  // SCAN_DONE follows both writes in the same event ring.
  check(!a80211_set(10, nullptr, 0).err && recv_kev(fd_80211, &msg) && msg.event_code == 10,
        "POWER writes do not echo POWER_CHANGED");

  // VPN changes effective en0 IP while underlying Wi-Fi IP stays unchanged.
  const uint32_t old_eff = g_mock_en0_addr.load(std::memory_order_acquire);
  const uint32_t vpn_eff = htonl(0xc6120005u);  // 198.18.0.5
  g_mock_en0_addr.store(vpn_eff, std::memory_order_release);
  g_mock_en0_mask.store(htonl(0xffff0000u), std::memory_order_release);
  wifi::report(make_report("HomeWPA3", wifi::kSecWpa3Sae, 5240, htonl(0xc0a80132u)));

  KevMsg del_msg{}, add_msg{};
  check(recv_kev(fd_inet, &del_msg) && del_msg.event_code == 3 &&
            del_msg.total_size == 24 + 52,
        "KEV_INET_ADDR_DELETED delivered with 52-byte payload");
  uint32_t del_unit = 99, del_ip = 0;
  memcpy(&del_unit, del_msg.data + 4, 4);
  memcpy(&del_ip, del_msg.data + 24, 4);
  check(strcmp(reinterpret_cast<const char*>(del_msg.data + 8), "en") == 0 &&
            del_unit == 0 && del_ip == old_eff,
        "KEV_INET_ADDR_DELETED names en unit 0 with previous effective IP");

  check(recv_kev(fd_inet, &add_msg) && add_msg.event_code == 1 &&
            add_msg.total_size == 24 + 52,
        "KEV_INET_NEW_ADDR delivered with 52-byte payload");
  uint32_t add_ip = 0;
  memcpy(&add_ip, add_msg.data + 24, 4);
  check(add_ip == vpn_eff, "KEV_INET_NEW_ADDR announces effective VPN IP, not raw Wi-Fi IP");

  // Wi-Fi turns off while cellular keeps en0 effective IP alive:
  // 802.11 LINK_CHANGED down fires, but KEV_DL_LINK_OFF must NOT tear down en0.
  const uint32_t cell_ip = htonl(0x0a6b0109u);
  g_mock_en0_addr.store(cell_ip, std::memory_order_release);
  wifi::Report wifi_off{};
  wifi_off.powered = 0;
  wifi_off.associated = 0;
  wifi::report(wifi_off);
  wifi::report(wifi_off);

  int power_events = 0;
  bool saw_80211_down = false;
  while (recv_kev(fd_80211, &msg, 100)) {
    if (msg.event_code == 1) ++power_events;
    if (msg.event_code == 4) {
      uint32_t down = 0;
      memcpy(&down, msg.data + 16, 4);
      if (down == 1) saw_80211_down = true;
    }
  }
  check(power_events == 1, "one POWER_CHANGED for Android turning Wi-Fi off");
  check(saw_80211_down, "802.11 LINK_CHANGED down emitted when Wi-Fi turns off");
  check(!recv_kev(fd_dl, &msg, 100),
        "no KEV_DL_LINK_OFF while cellular keeps en0 active");

  // Re-associating to Wi-Fi emits 0x21c-byte ASSOC_DONE and KEV_DL_LINK_ON on "en" unit 0.
  wifi::report(make_report("Rejoined", wifi::kSecWpa2Psk, 5240, htonl(0xc0a80132u)));
  power_events = 0;
  bool saw_assoc_done = false;
  while (recv_kev(fd_80211, &msg, 150)) {
    if (msg.event_code == 1) ++power_events;
    if (msg.event_code == 9 && msg.total_size == 24 + 16 + 0x21c) {
      int32_t res = 0;
      uint32_t given = 0;
      memcpy(&res, msg.data + 16 + 0x214, 4);
      memcpy(&given, msg.data + 16 + 0x218, 4);
      if (strcmp(reinterpret_cast<const char*>(msg.data), "en0") == 0 && res == 1 && given == 1)
        saw_assoc_done = true;
    }
  }
  check(power_events == 1, "one POWER_CHANGED for Android turning Wi-Fi on");
  check(saw_assoc_done, "ASSOC_DONE carries 0x21c payload with result=1 and given=1");

  check(recv_kev(fd_dl, &msg, 150) && msg.event_code == 13,
        "KEV_DL_LINK_ON delivered on re-association");
  uint32_t dl_unit = 99;
  memcpy(&dl_unit, msg.data + 4, 4);
  check(strcmp(reinterpret_cast<const char*>(msg.data + 8), "en") == 0 && dl_unit == 0,
        "KEV_DL_LINK_ON carries name \"en\" and unit 0");

  wifi::on_fd_closed(fd_80211);
  wifi::on_fd_closed(fd_dl);
  wifi::on_fd_closed(fd_inet);
  close(fd_80211);
  close(fd_dl);
  close(fd_inet);
}

void test_scans_and_commands() {
  int pair[2];
  check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0,
        "wifi full-duplex client socketpair");
  std::thread session([fd = pair[0]]() {
    hostlink::serve_wifi_client(fd);
    close(fd);
  });

  // Send initial associated report so the session is live and client_connected is set.
  wifi::Report init_r = make_report("HomeNet", wifi::kSecWpa2Psk, 5240, htonl(0xc0a80132u));
  check(send_framed_report(pair[1], init_r), "send initial report on full-duplex link");
  std::this_thread::sleep_for(std::chrono::milliseconds(40));

  int fd_80211 = open_filtered_kev(6, 1);
  KevMsg msg{};
  check(recv_kev(fd_80211, &msg) && msg.event_code == 4,
        "initial LINK_CHANGED delivered for scan/command test");

  // 1. SCAN_REQ completes immediately even before Android supplies scan results (so denied
  //    scan permission never stalls the guest) and debounces kCmdScan within 4s.
  check(!a80211_set(10, nullptr, 0).err, "SCAN_REQ succeeds");
  check(recv_kev(fd_80211, &msg, 200) && msg.event_code == 10,
        "SCAN_DONE delivered immediately when no scan table exists yet");
  wifi::Command cmd{};
  check(recv_command(pair[1], &cmd) && cmd.magic == wifi::kCommandMagic &&
            cmd.op == wifi::kCmdScan && cmd.seq > 0,
        "host receives kCmdScan over full-duplex socket");
  // Fallback yields associated network when no scan table exists; empty IDWS batches during
  // fallback enumeration must not reset scan_index before terminating EIO.
  std::vector<uint8_t> fallback_scan(2280, 0);
  check(!a80211_get(11, fallback_scan.data(), static_cast<uint32_t>(fallback_scan.size())).err &&
            fallback_scan[0x60] == 7 && memcmp(fallback_scan.data() + 0x61, "HomeNet", 7) == 0,
        "SCAN_RESULT falls back to associated network before scan table arrives");
  check(send_framed_scans(pair[1], 10, {}), "send empty IDWS batch before fallback EIO");
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  check(!recv_kev(fd_80211, &msg, 60), "no extra SCAN_DONE on empty IDWS during fallback");
  check(a80211_get(11, fallback_scan.data(), static_cast<uint32_t>(fallback_scan.size())).err ==
            darwin::EIO_,
        "fallback SCAN_RESULT returns EIO despite empty IDWS before EIO");
  check(!a80211_set(10, nullptr, 0).err, "follow-up SCAN_REQ without scan table succeeds");
  check(recv_kev(fd_80211, &msg, 200) && msg.event_code == 10,
        "follow-up SCAN_REQ still emits SCAN_DONE without scan table");
  check(!recv_command(pair[1], &cmd, 80),
        "kCmdScan debounced within 4s even when scan table is still empty");
  check(!a80211_get(11, fallback_scan.data(), static_cast<uint32_t>(fallback_scan.size())).err,
        "follow-up fallback SCAN_RESULT yields associated network");
  check(a80211_get(11, fallback_scan.data(), static_cast<uint32_t>(fallback_scan.size())).err ==
            darwin::EIO_,
        "follow-up fallback SCAN_RESULT drains to EIO");

  // 2. Host replies with multi-AP 'IDWS' batch carrying raw HT (45) + RSN (48) IEs (no IE 0).
  wifi::ScanEntry ap1{};
  ap1.rssi = -45;
  ap1.frequency = 5240;  // ch 48
  ap1.security = wifi::kSecWpa2Psk;
  ap1.ssid_len = 7;
  memcpy(ap1.ssid, "HomeNet", 7);
  uint8_t b1[6] = {0x02, 0xd2, 0x7a, 0x11, 0x22, 0x33};
  memcpy(ap1.bssid, b1, 6);
  // Raw IEs: HT Capabilities (ID 45, 4 bytes) + RSN (ID 48, 20 bytes, AKM PSK=2 + 2B RSN caps).
  static constexpr uint8_t kRawIes[] = {
      45, 4, 0xef, 0x01, 0x17, 0xff,
      48, 20, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
      0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
      0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
      0x00, 0x00,
  };
  ap1.ie_len = sizeof kRawIes;
  memcpy(ap1.ies, kRawIes, sizeof kRawIes);

  wifi::ScanEntry ap2{};
  ap2.rssi = -62;
  ap2.frequency = 2437;  // ch 6
  ap2.security = wifi::kSecOpen;
  ap2.ssid_len = 8;
  memcpy(ap2.ssid, "GuestAP2", 8);
  uint8_t b2[6] = {0x02, 0xd2, 0x7a, 0x44, 0x55, 0x66};
  memcpy(ap2.bssid, b2, 6);

  check(send_framed_scans(pair[1], 1, {ap1, ap2}), "send 2-AP IDWS scan batch");
  bool saw_scan_done = false;
  while (recv_kev(fd_80211, &msg, 300)) {
    if (msg.event_code == 10) saw_scan_done = true;
  }
  check(saw_scan_done, "SCAN_DONE delivered after IDWS batch");

  std::vector<uint8_t> scan(2280, 0);
  check(!a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err,
        "SCAN_RESULT yields first AP from IDWS table");
  uint16_t ie_len = 0;
  uint8_t akm = 0;
  memcpy(&ie_len, scan.data() + 0x8a, 2);
  const uint8_t* ie_ptr = scan.data() + 0x8c;
  check(scan[0x60] == 7 && memcmp(scan.data() + 0x61, "HomeNet", 7) == 0 &&
            ie_len == 2 + 7 + sizeof kRawIes &&
            ie_ptr[0] == 0 && ie_ptr[1] == 7 && memcmp(ie_ptr + 2, "HomeNet", 7) == 0 &&
            memcmp(ie_ptr + 9, kRawIes, sizeof kRawIes) == 0 &&
            has_ie(ie_ptr, ie_len, 45) &&
            has_ie(ie_ptr, ie_len, 48, &akm) && akm == 2,
        "first AP prepends missing SSID IE before exact raw HT+RSN IEs");

  // 3. An IDWS update arriving mid-iteration must not reset scan_index or corrupt AP2.
  wifi::ScanEntry ap3{};
  ap3.rssi = -50;
  ap3.frequency = 5180;
  ap3.security = wifi::kSecOpen;
  ap3.ssid_len = 7;
  memcpy(ap3.ssid, "LaterAP", 7);
  uint8_t b3[6] = {0x02, 0xd2, 0x7a, 0x77, 0x88, 0x99};
  memcpy(ap3.bssid, b3, 6);
  check(send_framed_scans(pair[1], 2, {ap3}), "send mid-iteration IDWS update");
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  check(!recv_kev(fd_80211, &msg, 60), "no extra SCAN_DONE emitted mid-iteration");

  std::fill(scan.begin(), scan.end(), 0);
  check(!a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err,
        "SCAN_RESULT still yields second AP from active snapshot");
  check(scan[0x60] == 8 && memcmp(scan.data() + 0x61, "GuestAP2", 8) == 0,
        "second AP matches GuestAP2 despite mid-iteration IDWS update");
  check(a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err == darwin::EIO_,
        "SCAN_RESULT returns EIO after last AP");

  // 4. Next SCAN_REQ adopts the single-AP batch (ap3); IDWS updates arriving before the first
  //    SCAN_RESULT and between the last result and EIO must keep the snapshot pinned.
  check(!a80211_set(10, nullptr, 0).err, "next SCAN_REQ succeeds");
  check(recv_kev(fd_80211, &msg, 200) && msg.event_code == 10,
        "cached SCAN_DONE emitted immediately on next SCAN_REQ");
  check(!recv_command(pair[1], &cmd, 80), "kCmdScan debounced within 4s window");
  check(send_framed_scans(pair[1], 3, {ap1}), "send IDWS before first SCAN_RESULT");
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  check(!recv_kev(fd_80211, &msg, 60), "no duplicate SCAN_DONE when IDWS arrives before first result");
  std::fill(scan.begin(), scan.end(), 0);
  check(!a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err &&
            scan[0x60] == 7 && memcmp(scan.data() + 0x61, "LaterAP", 7) == 0,
        "single-AP snapshot stays pinned to LaterAP despite IDWS before first result");
  check(send_framed_scans(pair[1], 4, {ap2}), "send IDWS between last single-AP result and EIO");
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  check(!recv_kev(fd_80211, &msg, 60), "no duplicate SCAN_DONE when IDWS arrives before EIO");
  check(a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err == darwin::EIO_,
        "single-AP SCAN_RESULT still terminates with EIO despite IDWS before EIO");

  // 5. Following EIO, the next SCAN_REQ snapshots the newest cached batch (ap2).
  check(!a80211_set(10, nullptr, 0).err, "post-EIO SCAN_REQ succeeds");
  check(recv_kev(fd_80211, &msg, 200) && msg.event_code == 10,
        "post-EIO SCAN_REQ emits SCAN_DONE");
  std::fill(scan.begin(), scan.end(), 0);
  check(!a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err &&
            scan[0x60] == 8 && memcmp(scan.data() + 0x61, "GuestAP2", 8) == 0,
        "post-EIO SCAN_REQ enumerates latest GuestAP2 batch");
  check(a80211_get(11, scan.data(), static_cast<uint32_t>(scan.size())).err == darwin::EIO_,
        "post-EIO SCAN_RESULT drains cleanly to EIO");

  close(pair[1]);
  session.join();
  wifi::on_fd_closed(fd_80211);
  close(fd_80211);
}

}  // namespace

int main() {
  g_guest_mem = init_guest_mem();
  shm::init();
  wifi::init();
  wifi::enable();

  test_socket_and_security();
  test_events_and_handover();
  test_scans_and_commands();

  if (g_failures) {
    fprintf(stderr, "wifitest: %d failure(s)\n", g_failures);
    return 1;
  }
  printf("wifitest: ok\n");
  return 0;
}
