// SPDX-License-Identifier: GPL-3.0-or-later

// Host Wi-Fi bridge for iOS's en0 control plane (Apple80211 ioctls and Darwin
// PF_SYSTEM SYSPROTO_EVENT delivery). The Android app streams live Wi-Fi state
// over --wifi-socket; ikernel keeps the latest snapshot in the shared arena so
// wifid, configd, and SpringBoard observe the same state.
#pragma once
#include <cstddef>
#include <cstdint>

#include "trap.h"

namespace idroid::wifi {

// Host-reported Wi-Fi security classification carried in Report::security.
enum Security : uint8_t {
  kSecUnknown = 0,
  kSecOpen = 1,
  kSecWep = 2,
  kSecWpa2Psk = 3,
  kSecWpa3Sae = 4,
  kSecEap = 5,
};

// Fixed-size payload following the 4-byte 'IDWF' magic on the Wi-Fi host link.
// All fields are little-endian except ipv4_addr / ipv4_mask / ipv4_gw (network byte order).
struct Report {
  uint32_t powered;     // 1 = Wi-Fi radio on, 0 = off
  uint32_t associated;  // 1 = connected to an AP, 0 = idle
  int32_t rssi;         // dBm (e.g. -55), 0 if unknown
  uint32_t frequency;   // MHz (e.g. 2437, 5180), 0 if unknown
  uint32_t link_speed;  // Mbps (e.g. 866), 0 if unknown
  uint32_t ipv4_addr;   // network byte order, 0 if none
  uint32_t ipv4_mask;   // network byte order, 0 if none
  uint32_t ipv4_gw;     // network byte order, 0 if none
  uint32_t ssid_len;    // 0..32
  uint8_t ssid[32];     // UTF-8 SSID bytes
  uint8_t bssid[6];     // AP MAC address
  uint8_t security;     // Security enum value (0 = unknown)
  uint8_t reserved[9];
};
static_assert(sizeof(Report) == 84);

inline constexpr uint8_t kEn0Mac[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01};

// Allocates shared arena state; call once before the first fork.
void init();

// Marks the Wi-Fi bridge active (called when --wifi-socket is given, before iokit::init()).
void enable();
bool enabled();

// Waits briefly for the host's first Wi-Fi report after the listener starts.
bool wait_for_report();

// Updates the shared Wi-Fi state and emits Darwin kernel events on transitions.
void report(const Report& r);

// Copies the latest Wi-Fi snapshot (returns a sensible fallback if no report arrived yet).
void current(Report* out);
bool powered();
bool associated();

// Fork hooks for per-process kernel-event socket state.
void before_fork();
void after_fork(bool child);

// Opens a PF_SYSTEM / SYSPROTO_EVENT socketpair delivering Apple80211 + network events.
int open_kev_socket();
bool set_kev_filter(int fd, uint64_t arg, trap::Sys* out);
void on_fd_closed(int fd);

// Handles Apple80211 ioctls (SIOCGA80211 / SIOCSA80211) and interface write acks.
// Returns true if handled.
bool handle_ioctl(int fd, uint32_t cmd, uint64_t arg, trap::Sys* out);

}  // namespace idroid::wifi
