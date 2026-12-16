// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of IOKit's registry and property tables (kernel/iokit.cpp): a registry made
// from a small tree answers the registry MIG routines as XNU's IOUserClient does.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../../kernel/battery.h"
#include "../../kernel/commpage.h"
#include "../../kernel/gpu.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/identity.h"
#include "../../kernel/iokit.h"
#include "../../kernel/ipc.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/mig.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/scaler.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

// The rest of the kernel is not part of this unit: the host hooks iokit.cpp links against
// are stubbed here; the shared arena and its lock are the real ones (kernel/shm.cpp), and
// so is path resolution (kernel/path.cpp), which finds the registry.
namespace idroid {

char g_exe_path[1024] = {};

static int g_thread_spawns = 0;
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) {
  ++g_thread_spawns;
  return 0;
}

namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  static uint32_t queues[2][0x10000 / sizeof(uint32_t)];
  static unsigned used;
  if (size != sizeof queues[0] || used == 2) return 1;
  *addr = reinterpret_cast<uint64_t>(queues[used++]);
  return 0;
}
int deallocate(uint64_t, uint64_t) { return 0; }
}  // namespace vm

static bool g_test_mac = false;

namespace identity {
unsigned display_scale() { return 2; }
bool mac() { return g_test_mac; }
const Identity& get() {
  static Identity i;
  return i;
}
}  // namespace identity

namespace proc {
Transfers& transfers() {
  static Transfers t{};
  return t;
}
}  // namespace proc

namespace commpage {
static int time_reads;
uint64_t absolute_time() { ++time_reads; return 0; }
}  // namespace commpage

namespace gpu {
bool available = false, excluded = false;
bool present() { return available; }
bool kept_from(const char* name) { return excluded && !strcmp(name, "cameracaptured"); }
bool kept_from_here() { return false; }
int32_t open(uint32_t) { return 0; }
void close(uint32_t) {}
int32_t method(uint32_t, uint32_t, const std::vector<uint64_t>&, const std::string&, uint64_t,
               std::vector<uint64_t>&, std::vector<uint8_t>&) { return 0; }
uint64_t event_port_open() { return 0; }
int32_t event_method(uint64_t, uint32_t, const std::vector<uint64_t>&, std::vector<uint64_t>&) { return 0; }
bool event_wait(uint64_t, uint64_t, uint32_t) { return true; }
void event_signal(uint64_t, uint64_t) {}
gpulink::SwapResult swap_surface(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t, uint64_t, uint64_t) {
  return gpulink::SwapResult::Separate;
}
bool present_surface(uint32_t, bool*, uint64_t, uint64_t) { return false; }
}  // namespace gpu

static int g_changed_calls = 0;

static struct {
  int img_calls = 0;
  uint32_t img_w = 0, img_h = 0;
  uint8_t img_px0[4] = {};
  int pos_calls = 0;
  int32_t x = 0, y = 0;
  uint32_t w = 0, h = 0, pw = 0, ph = 0;
  bool visible = false;
} g_cursor_rec;

namespace hostlink {
int g_refresh_hz = 60;
static InputSink deliver_input;
void start() {}
void set_input_sink(InputSink sink) { deliver_input = sink; }
void power(bool) {}
void brightness(uint32_t) {}
void sensor_interval(Sensor, uint32_t) {}
void set_scanout(bool (*)(Picture*), void (*)()) {}
void changed(bool) { ++g_changed_calls; }
void cursor_image(uint32_t w, uint32_t h, const uint8_t* rgba) {
  ++g_cursor_rec.img_calls;
  g_cursor_rec.img_w = w;
  g_cursor_rec.img_h = h;
  if (rgba) memcpy(g_cursor_rec.img_px0, rgba, 4);
}
void cursor_pos(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph, bool vis) {
  ++g_cursor_rec.pos_calls;
  g_cursor_rec.x = x;
  g_cursor_rec.y = y;
  g_cursor_rec.w = w;
  g_cursor_rec.h = h;
  g_cursor_rec.pw = pw;
  g_cursor_rec.ph = ph;
  g_cursor_rec.visible = vis;
}
}  // namespace hostlink

namespace battery {
bool g_enabled = false;
int g_interest_calls = 0;
bool enabled() { return g_enabled; }
bool current(Report*, int64_t*) { return false; }
uint64_t add_interest(uint32_t, const uint64_t[8], uint64_t) {
  ++g_interest_calls;
  return 0xBEEF;
}
}  // namespace battery

namespace wifi {
bool enabled() { return false; }
}  // namespace wifi

static uint8_t g_fake_cursor_bgra[128 * 128 * 4];
static uint8_t g_fake_desktop_bgra[64 * 64 * 4];

namespace iosurface {
bool hold(uint32_t id, Props* out, void** base) {
  if (!out || !base) return false;
  if (id == 9) {
    *out = Props{};
    out->width = 128;
    out->height = 128;
    out->bytes_per_row = 128 * 4;
    out->bytes_per_element = 4;
    out->element_width = 1;
    out->element_height = 1;
    out->alloc_size = sizeof g_fake_cursor_bgra;
    out->pixel_format = 0x42475241u;  // 'BGRA'
    *base = g_fake_cursor_bgra;
    return true;
  }
  if (id == 7) {
    *out = Props{};
    out->width = 64;
    out->height = 64;
    out->bytes_per_row = 64 * 4;
    out->bytes_per_element = 4;
    out->element_width = 1;
    out->element_height = 1;
    out->alloc_size = sizeof g_fake_desktop_bgra;
    out->pixel_format = 0x42475241u;  // 'BGRA'
    *base = g_fake_desktop_bgra;
    return true;
  }
  return false;
}
void unhold(uint32_t) {}
void cpu_reads(uint32_t) {}
void cpu_writes(uint32_t) {}
int32_t method(uint32_t, const std::vector<uint64_t>&, const std::string&, const Props*,
               std::vector<uint64_t>&, std::vector<uint8_t>&) { return -1; }
uint64_t trap(uint32_t, const uint64_t*) { return 0; }
}  // namespace iosurface

namespace scaler {
int32_t method(uint32_t, const std::string&) { return 0; }
bool knows(const iosurface::Props&) { return false; }
void copy(const iosurface::Props&, const uint8_t*, Rect, const iosurface::Props&, uint8_t*, Box, uint32_t, bool) {}
}  // namespace scaler

namespace ipc {
mig::Kobj kobject_of(uint32_t name, uint64_t* data) {
  if (name >= 0x4000) {
    if (data) *data = name - 0x4000;
    return mig::Kobj::kIoObject;
  }
  return mig::Kobj::kNone;
}
uint32_t kobject_port(mig::Kobj, uint64_t data) { return 0x4000 + static_cast<uint32_t>(data); }
uint32_t io_object_port(uint32_t node) { return 0x4000 + node; }
uint64_t kernel_send(uint32_t, uint32_t, const uint8_t*, uint32_t, uint64_t) { return 0; }
}  // namespace ipc

}  // namespace idroid

using namespace idroid;

// ---- a small OSSerializeBinary writer, for the registry file ------------------------------
// The format kernel/iokit.cpp reads (tools/fwprep/registry.go writes it): a 0xd3
// signature, then objects whose tag word is the type, the length and, on the last object
// of a collection, the end bit. A number's payload is always 8 bytes (XNU's
// OSSerializeBinary), a symbol's length counts its NUL, and payloads pad to 4.

struct Val {
  enum Kind { kStr, kNum, kBool, kData, kDict, kArr } kind = kStr;
  std::string s;
  uint64_t n = 0;
  bool b = false;
  std::vector<std::pair<std::string, Val>> dict;
  std::vector<Val> arr;
  Val() = default;
  explicit Val(const char* x) : kind(kStr), s(x) {}
  Val(std::string x) : kind(kStr), s(std::move(x)) {}
  Val(uint64_t x) : kind(kNum), n(x) {}
  Val(int x) : kind(kNum), n(static_cast<uint64_t>(x)) {}
  Val(bool x) : kind(kBool), b(x) {}
  static Val data(std::string x) { Val v; v.kind = kData; v.s = std::move(x); return v; }
  static Val dictOf(std::vector<std::pair<std::string, Val>> x) { Val v; v.kind = kDict; v.dict = std::move(x); return v; }
  static Val arrOf(std::vector<Val> x) { Val v; v.kind = kArr; v.arr = std::move(x); return v; }
};

static void put32(std::string& o, uint32_t w) { o.append(reinterpret_cast<const char*>(&w), 4); }
static void put64(std::string& o, uint64_t w) { o.append(reinterpret_cast<const char*>(&w), 8); }
static void putBytes(std::string& o, const char* p, size_t n) {
  o.append(p, n);
  while (o.size() & 3) o.push_back(0);
}

static void encode(const Val& v, bool last, std::string& o) {
  const uint32_t end = last ? 0x80000000u : 0;
  switch (v.kind) {
    case Val::kStr:
      put32(o, 0x09000000u | end | static_cast<uint32_t>(v.s.size()));
      putBytes(o, v.s.data(), v.s.size());
      break;
    case Val::kData:
      put32(o, 0x0a000000u | end | static_cast<uint32_t>(v.s.size()));
      putBytes(o, v.s.data(), v.s.size());
      break;
    case Val::kNum:
      put32(o, 0x04000000u | end | 64);
      o.append(reinterpret_cast<const char*>(&v.n), 8);
      break;
    case Val::kBool:
      put32(o, 0x0b000000u | end | (v.b ? 1u : 0u));
      break;
    case Val::kDict:
      // The last value of a collection carries the end bit, and so does a collection
      // that is itself the last object of its parent (XNU OSSerializeBinary).
      put32(o, 0x01000000u | end | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        put32(o, 0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        putBytes(o, v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        encode(v.dict[i].second, i + 1 == v.dict.size(), o);
      }
      break;
    case Val::kArr:
      put32(o, 0x02000000u | end | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) encode(v.arr[i], i + 1 == v.arr.size(), o);
      break;
  }
}

// ---- requests -----------------------------------------------------------------------------

static void putCStr(std::string& o, const char* x) {
  put32(o, 0);
  put32(o, static_cast<uint32_t>(strlen(x) + 1));
  o.append(x, strlen(x) + 1);
  while (o.size() & 3) o.push_back(0);
}

static int32_t ask(uint32_t id, uint32_t kobj_data, const std::string& data, std::string* payload = nullptr,
                   mig::Kobj kind = mig::Kobj::kIoObject, std::vector<uint32_t>* ports = nullptr,
                   std::string* ool = nullptr) {
  mig::Request rq{};
  rq.id = id;
  rq.kobj_data = kobj_data;
  rq.data = reinterpret_cast<const uint8_t*>(data.data());
  rq.data_size = static_cast<uint32_t>(data.size());
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out)) return 0x7fffffff;
  if (payload) payload->assign(out.payload.begin(), out.payload.end());
  if (ports) *ports = out.ports;
  if (ool) {
    if (out.has_ool && out.ool && out.ool_len)
      ool->assign(reinterpret_cast<const char*>(out.ool), out.ool_len);
    else
      ool->clear();
  }
  return out.ret;
}

static std::string cstrFrom(const std::string& payload) {
  if (payload.size() < 8) return {};
  uint32_t n = 0;
  memcpy(&n, payload.data() + 4, 4);
  if (8 + n > payload.size()) return {};
  std::string s = payload.substr(8, n);
  while (!s.empty() && s.back() == 0) s.pop_back();
  return s;
}

static std::string inbandFrom(const std::string& payload) {
  if (payload.size() < 4) return {};
  uint32_t n = 0;
  memcpy(&n, payload.data(), 4);
  if (4 + n > payload.size()) return {};
  return payload.substr(4, n);
}

static uint32_t u32At(const std::string& s, size_t at) {
  uint32_t v = 0;
  memcpy(&v, s.data() + at, 4);
  return v;
}

static int failures;

static void expect(const char* what, int32_t got, int32_t want) {
  if (got != want) {
    printf("FAIL %s: %#x, want %#x\n", what, static_cast<uint32_t>(got), static_cast<uint32_t>(want));
    ++failures;
  } else {
    printf("ok   %s: %#x\n", what, static_cast<uint32_t>(got));
  }
}

static constexpr int32_t kIOReturnIPCError = static_cast<int32_t>(0xe00002bf);
static constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);
static constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);

static Val hid_node(const char* name, int id, int page, int usage) {
  return Val::dictOf({
      {"name", Val(name)},
      {"class", Val("IOHIDEventDriver")},
      {"chain", Val::arrOf({Val("IOHIDEventDriver"), Val("IOHIDEventService"), Val("IOService")})},
      {"id", Val(id)},
      {"planes", Val(1)},
      {"props", Val::dictOf({{"PrimaryUsagePage", Val(page)}, {"PrimaryUsage", Val(usage)}})},
  });
}

static mig::ReplySpec hid_request(uint32_t routine, mig::Kobj kind, uint64_t obj, uint32_t arg = 0) {
  mig::Request rq{};
  rq.id = routine;
  rq.kobj_data = obj;
  rq.data = reinterpret_cast<const uint8_t*>(&arg);
  rq.data_size = sizeof arg;
  if (routine == 2818) {
    rq.nports = 1;
    rq.ports[0] = 42;
  }
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out)) out.ret = 0x7fffffff;
  return out;
}

static uint32_t* open_hid_queue(uint64_t node, uint64_t& conn) {
  auto opened = hid_request(2862, mig::Kobj::kIoObject, node, 0x65737563 /* esuc */);
  if (opened.ret || opened.ports.size() != 1) return nullptr;
  if (ipc::kobject_of(opened.ports[0], &conn) == mig::Kobj::kNone) return nullptr;
  auto mapped = hid_request(2863, mig::Kobj::kIoConnect, conn);
  if (mapped.ret || mapped.payload.size() < 16) return nullptr;
  uint64_t addr;
  memcpy(&addr, mapped.payload.data(), sizeof addr);
  return reinterpret_cast<uint32_t*>(addr);
}

static void test_touch_startup() {
  using Input = hostlink::Input;
  uint64_t pointer_conn, touch_conn;
  const auto* pointer = open_hid_queue(2, pointer_conn);
  if (!pointer || !hostlink::deliver_input || hid_request(2818, mig::Kobj::kIoConnect, pointer_conn).ret) {
    expect("open and arm pointer queue", 0, 1);
    return;
  }
  auto send = [](Input::Kind kind, int source, uint32_t finger, uint32_t phase, uint64_t time_ns = 0) {
    hostlink::deliver_input({.kind = kind, .source = source, .a = finger, .b = phase,
                             .x = .5f, .y = .5f, .time_ns = time_ns});
  };
  auto tap_trackpad = [&](uint64_t down_ns) {
    uint32_t offset = pointer[2];
    send(Input::kTrackpad, 2, 0, 0, down_ns);
    const bool quiet_on_down = pointer[2] == offset;
    send(Input::kTrackpad, 2, 0, 2, down_ns + 50'000'000);
    if (!quiet_on_down) return false;

    // A queue entry has a size word, a 28-byte event header and a 48-byte pointer report.
    // Use the entry size to skip the button child when advancing to the next report.
    constexpr uint32_t kMinReportBytes = 28 + 48;
    constexpr uint32_t kButtonMaskWord = (28 + 40) / sizeof(uint32_t);
    const uint32_t end = pointer[2];
    for (uint32_t mask : {1u, 0u}) {
      if (end - offset < sizeof(uint32_t) + kMinReportBytes) return false;
      const uint32_t* entry = pointer + 3 + offset / sizeof(uint32_t);
      const uint32_t size = entry[0];
      if (size < kMinReportBytes || size % sizeof(uint32_t) || size > end - offset - sizeof(uint32_t))
        return false;
      if (entry[1 + kButtonMaskWord] != mask) return false;
      offset += sizeof(uint32_t) + size;
    }
    return offset == end;
  };

  // Keep the taps a second apart so the second cannot start a tap-and-drag.
  send(Input::kTouch, 1, 1, 0);  // touchscreen exists but isn't open yet
  expect("explicit trackpad tap works before touchscreen opens", tap_trackpad(1'000'000'000), 1);
  const auto* touch = open_hid_queue(3, touch_conn);
  if (!touch) {
    expect("open touchscreen queue", 0, 1);
    return;
  }
  send(Input::kTouch, 1, 0, 0);  // even an open queue is not ready before its notification port
  expect("arm touchscreen queue", hid_request(2818, mig::Kobj::kIoConnect, touch_conn).ret, 0);
  send(Input::kTouch, 1, 0, 1);
  send(Input::kTouch, 1, 0, 2);
  send(Input::kTouch, 1, 1, 3);
  expect("discarded direct downs produce no orphan moves, ups or cancels", touch[2], 0);
  expect("trackpad still emits a left-click after the early touch ends", tap_trackpad(2'000'000'000), 1);
  uint32_t pointer_tail = pointer[2];
  send(Input::kTouch, 1, 0, 0);
  uint32_t touch_down_tail = touch[2];
  send(Input::kTouch, 1, 0, 2);
  expect("ready touchscreen receives both down and up", touch_down_tail != 0 && touch[2] > touch_down_tail, 1);
  expect("ready direct touch does not move the trackpad queue", pointer[2], pointer_tail);

  const uint32_t saved = g_log_mask;
  for (bool trace : {false, true}) {
    g_log_mask = trace ? static_cast<uint32_t>(Log::kFrames) : 0;
    commpage::time_reads = 0;
    for (uint32_t phase : {0u, 1u, 2u}) send(Input::kTouch, 1, 0, phase);
    expect(trace ? "only a move samples arrival time" : "one timestamp per touch event",
           commpage::time_reads, trace ? 4 : 3);
  }
  g_log_mask = saved;
}

// A request that answers with one port: what it names.
static uint64_t ask_port(uint32_t id, mig::Kobj kind, uint64_t kobj_data, const std::string& data = {}) {
  mig::Request rq{};
  rq.id = id;
  rq.kobj_data = kobj_data;
  rq.data = reinterpret_cast<const uint8_t*>(data.data());
  rq.data_size = static_cast<uint32_t>(data.size());
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out) || out.ret || out.ports.size() != 1 || out.ports[0] < 0x4000) return ~0ull;
  return out.ports[0] - 0x4000;
}

// Threads that look services up and open them all at once, from the process's first call on, which
// loads the registry: each gets its own iterator and its own connection, to the service it asked for.
static constexpr int kThreads = 8, kRounds = 4000;
static std::atomic<int> g_ready{0}, g_wrong_match{0}, g_wrong_connection{0};
static void* use_services(void* arg) {
  const uint64_t node = reinterpret_cast<uintptr_t>(arg) & 1;  // the root or the service
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>TestService</string></dict>");
  put32(type, 0);
  g_ready.fetch_add(1);
  while (g_ready.load() < kThreads) {}
  for (int i = 0; i < kRounds; ++i) {
    const uint64_t iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);  // io_service_get_matching_services
    if (ask_port(2802, mig::Kobj::kIoIterator, iter) != 1) ++g_wrong_match;  // io_iterator_next
    const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, type);  // io_service_open_extended
    if (ask_port(2817, mig::Kobj::kIoConnect, conn) != node) ++g_wrong_connection;  // io_connect_get_service
  }
  return nullptr;
}

static void test_swap() {
  using Result = gpulink::SwapResult;
  auto check = [](bool ready, bool shown, bool copy, bool signaled, Result want, int calls) {
    int order = 0;
    auto got = gpulink::run_swap(
        [&] { order = order * 10 + 1; return ready; },
        [&](uint64_t* copied) {
          order = order * 10 + 2;
          *copied = copy;
          return shown;
        },
        [&] { order = order * 10 + 3; return signaled; });
    expect("swap result", static_cast<int32_t>(got), static_cast<int32_t>(want));
    expect("swap call order", order, calls);
  };
  check(false, true, true, true, Result::WaitFailed, 1);
  check(true, false, true, true, Result::Panel, 12);
  check(true, true, false, true, Result::Held, 12);
  check(true, true, true, false, Result::Copied, 123);
  check(true, true, true, true, Result::Released, 123);
}

int main() {
  test_swap();
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax];
  snprintf(root, sizeof root, "%s/iokittest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }
  char dir[path::kMax], file[path::kMax];
  snprintf(dir, sizeof dir, "%s/System/Library/Caches/idroid", root);
  std::string mk = std::string("mkdir -p ") + dir;
  if (system(mk.c_str()) != 0) {
    fprintf(stderr, "mkdir -p failed\n");
    return 2;
  }
  snprintf(file, sizeof file, "%s/registry.bin", dir);

  // A property fixture, desktop HID services, framebuffer, Camera2 bridge, battery,
  // AppleARMPE, and DeviceTree root, in registry iterator order.
  Val service = Val::dictOf({
      {"name", Val("chosen")},
      {"class", Val("TestService")},
      {"chain", Val::arrOf({Val("TestService"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(2)},
      {"planes", Val(1)},
      {"props", Val::dictOf({
          {"display-scale", Val::data(std::string("\x03\0\0\0", 4))},
          {"Numeric", Val(100)},
          {"Flag", Val(true)},
          {"Text", Val("hello")},
          {"Blob", Val::data(std::string("\x01\x02", 2))},
      })},
      {"children", Val::arrOf({})},
  });
  Val fb = Val::dictOf({
      {"name", Val("disp0")},
      {"class", Val("IOMobileFramebufferShim")},
      {"chain", Val::arrOf({Val("IOMobileFramebufferShim"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(7)},
      {"planes", Val(1)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val camera = Val::dictOf({
      {"name", Val("iDroidCamera")}, {"class", Val("AppleCamera")}, {"id", Val(5)},
      {"chain", Val::arrOf({Val("AppleCamera"), Val("IOService")})},
  });
  Val powerSource = Val::dictOf({
      {"name", Val("AppleSmartBattery")}, {"class", Val("AppleSmartBattery")}, {"id", Val(6)},
      {"planes", Val(1)},
      {"chain", Val::arrOf({Val("AppleSmartBattery"), Val("IOPMPowerSource"), Val("IOService")})},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val platform = Val::dictOf({
      {"name", Val("D27AP")},
      {"class", Val("AppleARMPE")},
      {"chain", Val::arrOf({Val("AppleARMPE"), Val("IOPlatformExpert"), Val("IOService"),
                            Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(8)},
      {"planes", Val(1)},
      {"props", Val::dictOf({
          {"IOPlatformSerialNumber", Val("F2LXJ0NN0D27")},
          {"IOPlatformUUID", Val("6B0E3C9A-1D27-4F2A-9C11-D27A00000001")},
          {"model", Val::data(std::string("iPhone14,7\0", 11))},
          {"compatible", Val::data(std::string("D27AP\0iPhone14,7\0AppleARM\0", 26))},
      })},
      {"children", Val::arrOf({})},
  });
  Val dtRoot = Val::dictOf({
      {"name", Val("device-tree")},
      {"class", Val("IOService")},
      {"chain", Val::arrOf({Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(9)},
      {"planes", Val(2)},
      {"props", Val::dictOf({
          {"name", Val::data(std::string("device-tree\0", 12))},
      })},
      {"children", Val::arrOf({})},
  });
  Val rootVal = Val::dictOf({
      {"name", Val("Root")},
      {"class", Val("IORegistryEntry")},
      {"chain", Val::arrOf({Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(1)},
      {"planes", Val(3)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({service, hid_node("pointer", 3, 1, 2), hid_node("touchscreen", 4, 0xD, 4), fb, camera, powerSource, platform, dtRoot})},
  });
  std::string registry = std::string("\xd3\x00\x00\x00", 4);
  encode(rootVal, true, registry);
  if (FILE* f = fopen(file, "wb")) {
    fwrite(registry.data(), 1, registry.size(), f);
    fclose(f);
  } else {
    fprintf(stderr, "cannot write %s\n", file);
    return 2;
  }

  shm::init();
  iokit::init();
  path::set_root(root);

  // The registry loads once per process. Check the camera's class chain on
  // separate boots, including a GPU available only to wallpaper providers.
  std::string cameraClass;
  putCStr(cameraClass, "AppleCamera");
  constexpr int32_t notFound = static_cast<int32_t>(0xe00002f0);
  for (bool excluded : {false, true}) {
    pid_t child = fork();
    if (child == 0) {
      gpu::available = true;
      gpu::excluded = excluded;
      _exit(ask(2860, 0, cameraClass) == (excluded ? notFound : 0) ? 0 : 1);
    }
    int status = 0;
    expect(excluded ? "camera excluded" : "camera accelerated",
           child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }

  // Run before the parent's first IOKit call so these threads race on load().
  pthread_t threads[kThreads];
  for (int i = 0; i < kThreads; ++i)
    pthread_create(&threads[i], nullptr, use_services, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
  for (pthread_t t : threads) pthread_join(t, nullptr);
  expect("threads at once: matches of another's iterator", g_wrong_match.load(), 0);
  expect("threads at once: connections to another's service", g_wrong_connection.load(), 0);

  expect("camera without GPU", ask(2860, 0, cameraClass), notFound);

  std::string payload;
  // io_registry_entry_get_property_bytes (2812): a bool is "Yes"/"No", as XNU's
  // is_io_registry_entry_get_property_bytes makes it; a missing property is
  // kIOReturnNoResources; a buffer too small is kIOReturnIPCError, with nothing copied.
  std::string flag;
  putCStr(flag, "Flag");
  put32(flag, 16);
  expect("get_property_bytes bool", ask(2812, 1, flag, &payload), 0);
  if (payload.size() < 4 || u32At(payload, 0) != 4 || payload.substr(4, 4) != std::string("Yes\0", 4)) {
    printf("FAIL get_property_bytes bool: the payload is not Yes\\0\n");
    ++failures;
  }
  std::string scale;
  putCStr(scale, "display-scale");
  put32(scale, 4);
  expect("chosen display-scale", ask(2812, 1, scale, &payload), 0);
  if (payload.size() < 8 || u32At(payload, 0) != 4 || u32At(payload, 4) != 2) {
    printf("FAIL chosen display-scale: expected 2x\n");
    ++failures;
  }
  std::string miss;
  putCStr(miss, "Missing");
  put32(miss, 16);
  expect("get_property_bytes missing", ask(2812, 1, miss), kIOReturnNoResources);
  std::string text;
  putCStr(text, "Text");
  put32(text, 2);
  expect("get_property_bytes short buffer", ask(2812, 1, text), kIOReturnIPCError);

  test_touch_startup();

  // Battery interest registration must succeed when the battery link is enabled even
  // before the first reading arrives (late host connection after wait_for_report timeout).
  {
    std::string interest;
    const char kType[] = "IOGeneralInterest";
    const uint32_t size = sizeof(kType);  // includes NUL
    const uint32_t padded = (size + 3) & ~3u;
    put32(interest, 0);
    put32(interest, size);
    interest.append(kType, size);
    interest.append(padded - size, '\0');
    put32(interest, 1);  // ref count
    put32(interest, 0x12345678);
    put32(interest, 0);

    std::string matchBattery;
    putCStr(matchBattery, "<dict><key>IOProviderClass</key><string>IOPMPowerSource</string></dict>");
    const uint64_t biter = ask_port(2804, mig::Kobj::kIoObject, 0, matchBattery);
    const uint64_t bnode = ask_port(2802, mig::Kobj::kIoIterator, biter);
    expect("battery node found", bnode != ~0ull, 1);

    mig::Request rq{};
    rq.id = 2869;  // io_service_add_interest_notification_64
    rq.kobj_data = bnode;
    rq.nports = 1;
    rq.ports[0] = 0x100;
    rq.data = reinterpret_cast<const uint8_t*>(interest.data());
    rq.data_size = static_cast<uint32_t>(interest.size());

    battery::g_enabled = false;
    battery::g_interest_calls = 0;
    mig::ReplySpec outDisabled;
    expect("battery interest disabled without report",
           iokit::serve(mig::Kobj::kIoObject, rq, outDisabled) && outDisabled.ret == 0 &&
               outDisabled.reply_notifier == 0 && battery::g_interest_calls == 0, 1);

    battery::g_enabled = true;
    battery::g_interest_calls = 0;
    mig::ReplySpec outEnabled;
    expect("battery interest enabled before first report",
           iokit::serve(mig::Kobj::kIoObject, rq, outEnabled) && outEnabled.ret == 0 &&
               outEnabled.reply_notifier == 0xBEEF && battery::g_interest_calls == 1, 1);
  }

  // macOS SwapEnd hardware cursor extraction with default panel geometry (g_panel_width/height == 0).
  memset(g_fake_cursor_bgra, 0, sizeof g_fake_cursor_bgra);
  g_fake_cursor_bgra[0] = 0x11;  // B
  g_fake_cursor_bgra[1] = 0x22;  // G
  g_fake_cursor_bgra[2] = 0x33;  // R
  g_fake_cursor_bgra[3] = 0x44;  // A
  g_test_mac = true;
  iokit::g_panel_width = 0;
  iokit::g_panel_height = 0;

  auto fb_opened = hid_request(2862, mig::Kobj::kIoObject, 4, 0);
  uint64_t fb_conn = 0;
  expect("open IOMobileFramebufferShim",
         (!fb_opened.ret && fb_opened.ports.size() == 1 &&
          ipc::kobject_of(fb_opened.ports[0], &fb_conn) != mig::Kobj::kNone) ? 0 : 1,
         0);

  auto sendSwap = [&](const uint32_t ids[5], const int32_t dst[4], uint32_t mask) {
    std::string inband(0x2d0, '\0');
    memcpy(&inband[0x98], ids, 20);
    memcpy(&inband[0x11c], dst, 16);
    memcpy(&inband[0x14c], &mask, 4);
    std::string req;
    put32(req, 5);  // SwapEnd
    put32(req, 0);  // 0 input scalars
    put32(req, static_cast<uint32_t>(inband.size()));
    req.append(inband);
    while (req.size() & 3) req.push_back(0);
    put64(req, 0);  // ool_in
    put64(req, 0);  // ool_in_size
    put32(req, 0);  // inband_out
    put32(req, 0);  // scalar_out
    put64(req, 0);  // ool_addr
    put64(req, 0);  // ool_out
    return ask(2865, static_cast<uint32_t>(fb_conn), req, nullptr, mig::Kobj::kIoConnect);
  };

  const uint32_t c_ids[5] = {1, 0, 9, 0, 0};
  const int32_t c_dst1[4] = {100, 200, 128, 128};
  expect("SwapEnd cursor-only (no --panel)", sendSwap(c_ids, c_dst1, 2), 0);
  expect("cursor-only swap skipped present", g_changed_calls, 0);
  expect("cursor_image called once", g_cursor_rec.img_calls, 1);
  expect("cursor width", static_cast<int32_t>(g_cursor_rec.img_w), 128);
  expect("cursor pixel BGRA->RGBA",
         (g_cursor_rec.img_px0[0] == 0x33 && g_cursor_rec.img_px0[1] == 0x22 &&
          g_cursor_rec.img_px0[2] == 0x11 && g_cursor_rec.img_px0[3] == 0x44) ? 1 : 0,
         1);
  expect("cursor_pos x", g_cursor_rec.x, 100);
  expect("cursor_pos y", g_cursor_rec.y, 200);
  expect("cursor_pos fallback panel width", static_cast<int32_t>(g_cursor_rec.pw), 1170);
  expect("cursor_pos visible", g_cursor_rec.visible ? 1 : 0, 1);

  const uint32_t d_ids[5] = {2, 7, 0, 0, 0};
  const int32_t zero_dst[4] = {0, 0, 0, 0};
  expect("SwapEnd desktop-only preserves cursor", sendSwap(d_ids, zero_dst, 1), 0);
  expect("desktop swap ran present", g_changed_calls, 1);
  expect("cursor still visible after desktop swap", g_cursor_rec.visible ? 1 : 0, 1);

  const uint32_t move_ids[5] = {3, 7, 9, 0, 0};
  const int32_t c_dst2[4] = {120, 210, 128, 128};
  expect("SwapEnd cursor move with retained desktop ID", sendSwap(move_ids, c_dst2, 2), 0);
  expect("cursor move did not re-present desktop", g_changed_calls, 1);
  expect("cursor_image hashed skip", g_cursor_rec.img_calls, 1);
  expect("cursor_pos updated x", g_cursor_rec.x, 120);

  const uint32_t both_ids[5] = {4, 7, 9, 0, 0};
  expect("SwapEnd desktop and cursor", sendSwap(both_ids, c_dst1, 3), 0);
  expect("combined swap presented desktop", g_changed_calls, 2);
  expect("combined swap moved cursor", g_cursor_rec.x, 100);

  const uint32_t h_ids[5] = {5, 7, 0, 0, 0};
  expect("SwapEnd cursor hide", sendSwap(h_ids, zero_dst, 2), 0);
  expect("cursor hide did not re-present desktop", g_changed_calls, 2);
  expect("cursor hidden", g_cursor_rec.visible ? 1 : 0, 0);
  g_test_mac = false;

  // IOPlatformExpertDevice matching & serial number exposure (libMobileGestalt / AboutSettings).
  auto checkStr = [&](const char* what, const std::string& got, const std::string& want) {
    if (got != want) {
      printf("FAIL %s: got '%s', want '%s'\n", what, got.c_str(), want.c_str());
      ++failures;
    } else {
      printf("ok   %s\n", what);
    }
  };
  auto propBytes = [&](uint32_t node, const char* key) {
    std::string req, pl;
    putCStr(req, key);
    put32(req, 128);
    if (ask(2812, node, req, &pl) != 0) return std::string();
    return inbandFrom(pl);
  };
  auto propXml = [&](uint32_t node, const char* key) {
    std::string req, ool;
    putCStr(req, key);
    if (ask(2805, node, req, nullptr, mig::Kobj::kIoObject, nullptr, &ool) != 0) return std::string();
    while (!ool.empty() && ool.back() == 0) ool.pop_back();
    return ool;
  };

  std::vector<uint32_t> ports;
  std::string matchPed;
  putCStr(matchPed, "<dict><key>IOProviderClass</key><string>IOPlatformExpertDevice</string></dict>");
  expect("match IOPlatformExpertDevice", ask(2873, 0, matchPed, nullptr, mig::Kobj::kIoMain, &ports), 0);
  uint32_t pedNode = (!ports.empty() && ports[0] >= 0x4000) ? (ports[0] - 0x4000) : 0;
  expect("IOPlatformExpertDevice found", pedNode != 0 ? 1 : 0, 1);

  expect("IOPlatformExpertDevice class", ask(2800, pedNode, "", &payload), 0);
  checkStr("IOPlatformExpertDevice class name", cstrFrom(payload), "IOPlatformExpertDevice");
  std::string supReq;
  putCStr(supReq, "IOPlatformExpertDevice");
  expect("IOPlatformExpertDevice superclass", ask(2860, 0, supReq, &payload, mig::Kobj::kIoMain), 0);
  checkStr("IOPlatformExpertDevice superclass name", cstrFrom(payload), "IOService");

  // IODeviceTree:/ and IOService:/IOPlatformExpertDevice both resolve to IOPlatformExpertDevice.
  std::string dtPathReq, svcPedPathReq, svcArmPathReq;
  putCStr(dtPathReq, "IODeviceTree:/");
  expect("from_path IODeviceTree:/", ask(2809, 0, dtPathReq, nullptr, mig::Kobj::kIoMain, &ports), 0);
  expect("IODeviceTree:/ == IOPlatformExpertDevice", (!ports.empty() && ports[0] == 0x4000 + pedNode) ? 1 : 0, 1);

  putCStr(svcPedPathReq, "IOService:/IOPlatformExpertDevice");
  expect("from_path IOService:/IOPlatformExpertDevice",
         ask(2809, 0, svcPedPathReq, nullptr, mig::Kobj::kIoMain, &ports), 0);
  expect("IOService:/IOPlatformExpertDevice == IOPlatformExpertDevice",
         (!ports.empty() && ports[0] == 0x4000 + pedNode) ? 1 : 0, 1);

  putCStr(svcArmPathReq, "IOService:/D27AP");
  expect("from_path IOService:/D27AP", ask(2809, 0, svcArmPathReq, nullptr, mig::Kobj::kIoMain, &ports), 0);
  uint32_t armNode = (!ports.empty() && ports[0] >= 0x4000) ? (ports[0] - 0x4000) : 0;
  expect("IOService:/D27AP found", armNode != 0 ? 1 : 0, 1);

  checkStr("default IOPlatformSerialNumber XML", propXml(pedNode, "IOPlatformSerialNumber"),
           "<string>F2LXJ0NN0D27</string>");
  checkStr("default serial-number bytes", propBytes(pedNode, "serial-number"),
           std::string("F2LXJ0NN0D27\0", 13));
  checkStr("IOPlatformUUID copied to IOPlatformExpertDevice", propXml(pedNode, "IOPlatformUUID"),
           "<string>6B0E3C9A-1D27-4F2A-9C11-D27A00000001</string>");

  // Recursive downward property search from Root (kIORegistryIterateRecursively = 1).
  auto askRec = [&](uint32_t node, const char* plane, const char* key, std::string* ool) {
    std::string req;
    putCStr(req, plane);
    putCStr(req, key);
    put32(req, 1);
    int32_t ret = ask(2855, node, req, nullptr, mig::Kobj::kIoObject, nullptr, ool);
    if (ool)
      while (!ool->empty() && ool->back() == 0) ool->pop_back();
    return ret;
  };
  std::string recOol;
  expect("recursive downward IOPlatformSerialNumber",
         askRec(0, "IOService", "IOPlatformSerialNumber", &recOol), 0);
  checkStr("recursive IOPlatformSerialNumber value", recOol, "<string>F2LXJ0NN0D27</string>");
  expect("recursive downward IODeviceTree serial-number",
         askRec(0, "IODeviceTree", "serial-number", &recOol), 0);
  expect("recursive downward IODeviceTree skips IOService-only child",
         askRec(0, "IODeviceTree", "Text", &recOol), kIOReturnNotFound);
  // Empty or unknown planes must not descend into children, while still checking the start entry.
  expect("recursive empty plane does not descend",
         askRec(0, "", "IOPlatformSerialNumber", &recOol), kIOReturnNotFound);
  expect("recursive unknown plane does not descend",
         askRec(0, "UnknownPlane", "IOPlatformSerialNumber", &recOol), kIOReturnNotFound);
  expect("recursive empty plane still checks start entry",
         askRec(pedNode, "", "IOPlatformSerialNumber", &recOol), 0);
  checkStr("recursive empty plane start entry value", recOol, "<string>F2LXJ0NN0D27</string>");
  expect("recursive unknown plane still checks start entry",
         askRec(pedNode, "UnknownPlane", "IOPlatformSerialNumber", &recOol), 0);
  checkStr("recursive unknown plane start entry value", recOol, "<string>F2LXJ0NN0D27</string>");

  // Custom serial override (--serial) updates both IOPlatformExpertDevice and AppleARMPE.
  iokit::set_serial("C02CUSTOM987");
  checkStr("override IOPlatformSerialNumber on IOPlatformExpertDevice",
           propXml(pedNode, "IOPlatformSerialNumber"), "<string>C02CUSTOM987</string>");
  checkStr("override serial-number on IOPlatformExpertDevice",
           propBytes(pedNode, "serial-number"), std::string("C02CUSTOM987\0", 13));
  checkStr("override IOPlatformSerialNumber on AppleARMPE",
           propXml(armNode, "IOPlatformSerialNumber"), "<string>C02CUSTOM987</string>");

  // Clearing the override restores the registry's default serial number.
  iokit::set_serial("");
  checkStr("restored default IOPlatformSerialNumber",
           propXml(pedNode, "IOPlatformSerialNumber"), "<string>F2LXJ0NN0D27</string>");

  std::string rm = std::string("rm -rf ") + root;
  system(rm.c_str());

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
