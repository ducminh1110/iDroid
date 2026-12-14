// SPDX-License-Identifier: GPL-3.0-or-later

// What mach_vm_region answers from: the reader of /proc/self/maps (kernel/maps_reader.h) against a
// plain sscanf of each line, with the text cut anywhere, and the notes of memory ikernel made
// (kernel/region_notes.h) against a model that keeps every page. What the two answer
// together is in memobjtest.cpp. Also checks the collector's scan for mapped memory entries.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/entry_maps.h"
#include "../../kernel/maps_reader.h"
#include "../../kernel/region_notes.h"

using namespace idroid::memobj;

namespace {

constexpr uint64_t kLo = 0x100000000ull, kHi = 0x7000000000ull;
int g_fails;

void check(bool ok, const char* what) {
  printf("  %-60s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++g_fails;
}

struct Region {
  bool found = false;
  uint64_t lo = 0, hi = 0, offset = 0;
  int prot = 0;
  bool shared = false;
  bool operator==(const Region&) const = default;
};

// The same question by the book.
Region plain(const std::vector<std::string>& lines, uint64_t at) {
  for (const auto& l : lines) {
    unsigned long long a = 0, b = 0, o = 0;
    char perm[8] = {};
    if (sscanf(l.c_str(), "%llx-%llx %7s %llx", &a, &b, perm, &o) != 4) continue;
    if (b <= at || b <= kLo || a >= kHi) continue;
    if (perm[0] == '-' && perm[1] == '-' && perm[2] == '-') continue;
    return {true, a < kLo ? kLo : a, b, o,
            (perm[0] == 'r' ? 1 : 0) | (perm[1] == 'w' ? 2 : 0) | (perm[2] == 'x' ? 4 : 0), perm[3] == 's'};
  }
  return {};
}

std::vector<Region> snap_in_pieces(const std::string& text, std::mt19937& g, size_t piece) {
  std::vector<Region> out;
  MapsReader m(0, kLo, kHi);
  for (size_t i = 0; i < text.size();) {
    size_t n = text.size() - i;
    if (piece && n > piece) n = 1 + g() % piece;
    if (m.take_all(text.data() + i, n, [&](uint64_t lo, uint64_t hi, uint64_t off, int prot, bool sh) {
          out.push_back({true, lo, hi, off, prot, sh});
        }))
      break;
    i += n;
  }
  return out;
}

Region lookup_snap(const std::vector<Region>& snap, uint64_t at) {
  auto it = std::upper_bound(snap.begin(), snap.end(), at,
                             [](uint64_t addr, const Region& r) { return addr < r.hi; });
  return it == snap.end() ? Region{} : *it;
}

// Through the reader, in pieces of 1 to `piece` bytes (0: all at once).
Region read_in_pieces(const std::string& text, uint64_t at, std::mt19937& g, size_t piece) {
  MapsReader m(at, kLo, kHi);
  for (size_t i = 0; i < text.size();) {
    size_t n = text.size() - i;
    if (piece && n > piece) n = 1 + g() % piece;
    if (m.take(text.data() + i, n)) return {true, m.lo, m.hi, m.offset, m.prot, m.shared};
    i += n;
  }
  return {};
}

void test_reader() {
  std::mt19937 g(7);
  const char* perms[] = {"rw-p", "r--p", "r-xp", "---p", "rw-s", "---s", "-w-p"};
  bool same = true;
  for (int round = 0; round < 30; ++round) {
    std::vector<std::string> lines;
    std::string text;
    std::vector<uint64_t> at{0, kLo, kHi, ~0ull};
    uint64_t a = round % 2 ? 0x10000 : kLo - 0x4000;
    for (int i = 0, n = 1 + static_cast<int>(g() % 120); i < n; ++i) {
      if (g() % 3 == 0) a += (1 + g() % 64) * 4096ull;
      if (g() % 40 == 0) a += 0x100000000ull;
      const uint64_t b = a + (1 + g() % 64) * 4096ull;
      const std::string path = g() % 3 ? "" : std::string(g() % 600, 'x');  // longer than the line kept
      char l[900];
      snprintf(l, sizeof l, "%08llx-%08llx %s %08x fe:01 %u    %s\n", static_cast<unsigned long long>(a),
               static_cast<unsigned long long>(b), perms[g() % 7], static_cast<unsigned>(g() % 1000) * 4096,
               static_cast<unsigned>(g() % 99999), path.c_str());
      lines.push_back(l);
      text += l;
      at.insert(at.end(), {a, b - 1, b});
      a = b;
    }
    for (size_t piece : {size_t{0}, size_t{4096}, size_t{97}, size_t{3}}) {
      std::vector<Region> snap = snap_in_pieces(text, g, piece);
      for (uint64_t w : at) {
        Region want = plain(lines, w);
        same = same && want == read_in_pieces(text, w, g, piece) && want == lookup_snap(snap, w);
      }
    }
  }
  check(same, "the reader and full-snapshot binary search match sscanf");
}

void test_entry_maps() {
  const std::string prefix = "/.ikernel-shm/mem-";
  const std::string text = prefix + "27 (deleted)\n" + std::string(2048, 'x') + prefix + "4095\n" +
                           prefix + "0\n" + prefix + "4096\n" + prefix + std::string(80, '9') + "\n" + prefix + "1023";
  auto scan = [&](bool (&mapped)[4096], size_t piece, int error) {
    size_t pos = 0;
    return mark_mapped_entries(mapped, [&](char* buf, size_t cap) -> int {
      if (pos && error) {
        errno = error;
        error = 0;
        return -1;
      }
      const size_t n = std::min({cap, piece, text.size() - pos});
      memcpy(buf, text.data() + pos, n);
      pos += n;
      return static_cast<int>(n);
    });
  };
  bool right = true;
  for (size_t piece = 1; piece <= 128; ++piece) {
    bool mapped[4096] = {};
    right = right && scan(mapped, piece, EINTR) && mapped[27] && mapped[1023] && mapped[4095] &&
            std::count(mapped, mapped + 4096, true) == 3;
  }
  check(right, "entry names and ids across short reads, EINTR, long paths and EOF");

  bool partial[4096] = {};
  check(!scan(partial, 64, EIO) && partial[27], "a read error after a mapping leaves the scan incomplete");
}

void test_notes() {
  std::mt19937 g(11);
  RegionNotes notes;
  std::set<uint64_t> model;  // every page a note may speak of
  bool right = true, parted = true;
  int answered = 0;
  for (int i = 0; i < 30000; ++i) {
    const uint64_t lo = g() % 4000, hi = lo + 1 + g() % 40;
    switch (g() % 4) {
      case 0:
        notes.add(lo, hi);
        for (uint64_t x = lo; x < hi; ++x) model.insert(x);
        break;
      case 1:
        notes.forget(lo, hi);
        for (uint64_t x = lo; x < hi; ++x) model.erase(x);
        break;
      default: {
        uint64_t a, b;
        if (notes.find(lo, &a, &b)) {
          ++answered;
          right = right && a <= lo && lo < b;
          for (uint64_t x = a; x < b; ++x) right = right && model.count(x);
          break;
        }
        // The rest of a mapping that covers everything: it holds lo, and no page of a note.
        a = 0, b = 5000;
        notes.clip(lo, &a, &b);
        parted = parted && a <= lo && lo < b;
        uint64_t c, d;
        for (uint64_t x = a; x < b; ++x) parted = parted && !notes.find(x, &c, &d);
        parted = parted && (a == 0 || notes.find(a - 1, &c, &d)) && (b == 5000 || notes.find(b, &c, &d));
      }
    }
  }
  check(right && answered > 1000, "a note never speaks of memory that went or changed");
  check(parted, "what lies between notes ends where they begin");
  notes.reset(false);
  uint64_t a, b;
  bool none = true;
  for (uint64_t x = 0; x < 4100; ++x) none = none && !notes.find(x, &a, &b);
  check(none, "a new program starts without notes");
}

void test_threads() {
  RegionNotes notes;
  std::atomic<bool> right{true};
  std::vector<std::thread> threads;
  for (unsigned k = 0; k < 4; ++k)
    threads.emplace_back([&, k] {
      std::mt19937 g(k);
      for (int i = 0; i < 20000; ++i) {
        const uint64_t lo = k * 1000ull + g() % 900 + 1;
        uint64_t a, b;
        notes.add(lo, lo + 5);
        if (notes.find(lo, &a, &b) && !(a == lo && b == lo + 5)) right = false;
        notes.forget(lo, lo + 5);
        if (notes.find(lo, &a, &b)) right = false;
      }
    });
  for (auto& t : threads) t.join();
  check(right, "four threads at once");
}

}  // namespace

int main() {
  printf("regiontest:\n");
  test_reader();
  test_entry_maps();
  test_notes();
  test_threads();
  printf("regiontest: %s\n", g_fails ? "FAILED" : "all ok");
  return g_fails ? 1 : 0;
}
