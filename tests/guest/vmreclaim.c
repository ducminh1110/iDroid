// SPDX-License-Identifier: GPL-3.0-or-later

// Mach VM deferred reclamation ring buffer tests:
// - mach_vm_deferred_reclamation_buffer_allocate (MIG 4822)
// - mach_vm_deferred_reclamation_buffer_flush    (MIG 4823)
// - mach_vm_deferred_reclamation_buffer_resize   (MIG 4826)
// - mach_vm_deferred_reclamation_buffer_query    (MIG 4828)
// - mach_vm_reclaim_update_kernel_accounting_trap (Mach trap -63)
#include <errno.h>
#include <mach/mach.h>
#include <mach/ndr.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern kern_return_t mach_vm_allocate(vm_map_t, mach_vm_address_t*, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(vm_map_t, mach_vm_address_t, mach_vm_size_t);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static int call_task_read_for_pid(mach_port_name_t target_tport, int pid, mach_port_name_t* t) {
  return syscall(539, target_tport, pid, t);
}
#pragma clang diagnostic pop

#define VM_RECLAIM_RESOURCE_SHORTAGE ((kern_return_t)((0x8u << 26) | (1u << 14) | 6u))
#define KERN_INVALID_TASK_CODE 16

#pragma pack(push, 4)
typedef struct {
  mach_msg_header_t h;
  NDR_record_t ndr;
  uint32_t len;
  uint32_t max_len;
} alloc_req_t;

typedef struct {
  mach_msg_header_t h;
  NDR_record_t ndr;
  kern_return_t ret;
  uint64_t address;
  uint64_t sampling_period;
  mach_msg_trailer_t trailer;
} alloc_rep_t;

typedef struct {
  mach_msg_header_t h;
  NDR_record_t ndr;
  uint32_t count;
} u32_req_t;

typedef struct {
  mach_msg_header_t h;
  NDR_record_t ndr;
  kern_return_t ret;
  uint64_t bytes_reclaimed;
  uint64_t timestamp;
  mach_msg_trailer_t trailer;
} bytes_rep_t;

typedef struct {
  mach_msg_header_t h;
} query_req_t;

typedef struct {
  mach_msg_header_t h;
  NDR_record_t ndr;
  kern_return_t ret;
  uint64_t addr;
  uint64_t size;
  mach_msg_trailer_t trailer;
} query_rep_t;
#pragma pack(pop)

typedef struct {
  uint64_t address;
  uint32_t size;
  uint8_t behavior;
  uint8_t pad[3];
} reclaim_entry_t;

static kern_return_t mig_call(mach_msg_header_t* req, mach_msg_size_t req_sz,
                              mach_msg_header_t* rep, mach_msg_size_t rep_sz,
                              mach_port_t target, mach_msg_id_t id) {
  mach_port_t reply = mig_get_reply_port();
  req->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  req->msgh_size = req_sz;
  req->msgh_remote_port = target;
  req->msgh_local_port = reply;
  req->msgh_voucher_port = MACH_PORT_NULL;
  req->msgh_id = id;
  kern_return_t kr = mach_msg(req, MACH_SEND_MSG | MACH_RCV_MSG, req_sz, rep_sz, reply,
                              MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  if (kr != KERN_SUCCESS) return kr;
  if (rep != req) memcpy(rep, req, rep_sz);
  return KERN_SUCCESS;
}

static kern_return_t reclaim_alloc(mach_port_t target, uint32_t len, uint32_t max_len,
                                   uint64_t* addr, uint64_t* period) {
  union {
    alloc_req_t req;
    alloc_rep_t rep;
  } m;
  memset(&m, 0, sizeof m);
  m.req.ndr = NDR_record;
  m.req.len = len;
  m.req.max_len = max_len;
  kern_return_t kr = mig_call(&m.req.h, sizeof m.req, &m.rep.h, sizeof m.rep, target, 4822);
  if (kr != KERN_SUCCESS) return kr;
  if (m.rep.ret == KERN_SUCCESS) {
    *addr = m.rep.address;
    *period = m.rep.sampling_period;
  }
  return m.rep.ret;
}

static kern_return_t reclaim_flush(mach_port_t target, uint32_t n, uint64_t* bytes) {
  union {
    u32_req_t req;
    bytes_rep_t rep;
  } m;
  memset(&m, 0, sizeof m);
  m.req.ndr = NDR_record;
  m.req.count = n;
  kern_return_t kr = mig_call(&m.req.h, sizeof m.req, &m.rep.h, sizeof m.rep, target, 4823);
  if (kr != KERN_SUCCESS) return kr;
  if (m.rep.ret == KERN_SUCCESS) *bytes = m.rep.bytes_reclaimed;
  return m.rep.ret;
}

static kern_return_t reclaim_resize(mach_port_t target, uint32_t new_len, uint64_t* bytes) {
  union {
    u32_req_t req;
    bytes_rep_t rep;
  } m;
  memset(&m, 0, sizeof m);
  m.req.ndr = NDR_record;
  m.req.count = new_len;
  kern_return_t kr = mig_call(&m.req.h, sizeof m.req, &m.rep.h, sizeof m.rep, target, 4826);
  if (kr != KERN_SUCCESS) return kr;
  if (m.rep.ret == KERN_SUCCESS) *bytes = m.rep.bytes_reclaimed;
  return m.rep.ret;
}

static kern_return_t reclaim_query(mach_port_t target, uint64_t* addr, uint64_t* size) {
  union {
    query_req_t req;
    query_rep_t rep;
  } m;
  memset(&m, 0, sizeof m);
  kern_return_t kr = mig_call(&m.req.h, sizeof m.req, &m.rep.h, sizeof m.rep, target, 4828);
  if (kr != KERN_SUCCESS) return kr;
  if (m.rep.ret == KERN_SUCCESS) {
    *addr = m.rep.addr;
    *size = m.rep.size;
  }
  return m.rep.ret;
}

static kern_return_t accounting_trap(mach_port_name_t target, uint64_t* bytes, uint64_t* ts) {
  register uint64_t x0 asm("x0") = (uint64_t)target;
  register uint64_t x1 asm("x1") = (uint64_t)(uintptr_t)bytes;
  register uint64_t x2 asm("x2") = (uint64_t)(uintptr_t)ts;
  register int64_t x16 asm("x16") = -63;
  asm volatile("svc #0x80" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "cc", "memory");
  return (kern_return_t)x0;
}

int main(void) {
  int bad = 0;
  mach_port_t self = mach_task_self();
  mach_port_t host = mach_host_self();

  uint64_t q_addr = 0, q_size = 0;
  kern_return_t kr = reclaim_query(self, &q_addr, &q_size);
  if (kr != KERN_SUCCESS) {
    printf("initial query: FAIL kr=%#x\n", kr);
    return 1;
  }

  if (q_addr == 0) {
    // No ring allocated by libmalloc at startup: exercise full allocate/flush/resize flow.
    uint64_t addr = 0, period = 0;
    kr = reclaim_alloc(self, 64, 128, &addr, &period);
    int ok = (kr == KERN_SUCCESS && addr != 0 && period > 0);
    printf("allocate: kr=%#x addr=%#llx period=%llu -> %s\n", kr, (unsigned long long)addr,
           (unsigned long long)period, ok ? "ok" : "FAIL");
    bad += !ok;

    q_addr = 0;
    q_size = 0;
    kr = reclaim_query(self, &q_addr, &q_size);
    ok = (kr == KERN_SUCCESS && q_addr == addr && q_size >= 16384);
    printf("query: kr=%#x addr=%#llx size=%llu -> %s\n", kr, (unsigned long long)q_addr,
           (unsigned long long)q_size, ok ? "ok" : "FAIL");
    bad += !ok;

    if (addr) {
      // Enter one VM_RECLAIM_FREE page and one VM_RECLAIM_DEALLOCATE page, then flush.
      void* p1 = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      void* p2 = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      memset(p1, 0x5a, 16384);
      memset(p2, 0x7b, 16384);

      uint8_t* base = (uint8_t*)(uintptr_t)addr;
      _Atomic uint64_t* head = (_Atomic uint64_t*)(base + 88);
      _Atomic uint64_t* tail = (_Atomic uint64_t*)(base + 104);
      reclaim_entry_t* entries = (reclaim_entry_t*)(base + 128);

      entries[0] = (reclaim_entry_t){(uint64_t)(uintptr_t)p1, 16384, 1 /*FREE*/, {0}};
      entries[1] = (reclaim_entry_t){(uint64_t)(uintptr_t)p2, 16384, 2 /*DEALLOCATE*/, {0}};
      atomic_thread_fence(memory_order_seq_cst);
      atomic_store_explicit(tail, 2, memory_order_release);

      uint64_t bytes = 0;
      kr = reclaim_flush(self, 2, &bytes);
      int p1_zeroed = (((volatile uint8_t*)p1)[0] == 0 && ((volatile uint8_t*)p1)[4096] == 0);
      // Verify p2 is genuinely free in the guest VM allocator via fixed non-overwrite allocate.
      mach_vm_address_t probe = (mach_vm_address_t)(uintptr_t)p2;
      int p2_unmapped = (mach_vm_allocate(self, &probe, 16384, 0) == KERN_SUCCESS &&
                         probe == (mach_vm_address_t)(uintptr_t)p2);
      if (p2_unmapped) (void)mach_vm_deallocate(self, probe, 16384);
      ok = (kr == KERN_SUCCESS && bytes == 32768 && atomic_load(head) == 2 && p1_zeroed && p2_unmapped);
      printf("flush(free+dealloc): kr=%#x bytes=%llu head=%llu zero=%d unmap=%d -> %s\n",
             kr, (unsigned long long)bytes, (unsigned long long)atomic_load(head),
             p1_zeroed, p2_unmapped, ok ? "ok" : "FAIL");
      bad += !ok;

      // Sub-page FREE entry discards no full guest page and must report 0 reclaimed bytes.
      entries[2] = (reclaim_entry_t){(uint64_t)(uintptr_t)p1, 64, 1 /*FREE*/, {0}};
      atomic_thread_fence(memory_order_seq_cst);
      atomic_store_explicit(tail, 3, memory_order_release);
      bytes = 999;
      kr = reclaim_flush(self, 1, &bytes);
      ok = (kr == KERN_SUCCESS && bytes == 0 && atomic_load(head) == 3);
      printf("flush(sub-page free skipped): kr=%#x bytes=%llu head=%llu -> %s\n",
             kr, (unsigned long long)bytes, (unsigned long long)atomic_load(head),
             ok ? "ok" : "FAIL");
      bad += !ok;

      // Resize must drain any pending entry before applying the new capacity.
      memset(p1, 0x33, 16384);
      entries[3] = (reclaim_entry_t){(uint64_t)(uintptr_t)p1, 16384, 1 /*FREE*/, {0}};
      atomic_thread_fence(memory_order_seq_cst);
      atomic_store_explicit(tail, 4, memory_order_release);

      bytes = 0;
      kr = reclaim_resize(self, 128, &bytes);
      ok = (kr == KERN_SUCCESS && bytes == 16384 && atomic_load(head) == 4 &&
            ((volatile uint8_t*)p1)[0] == 0);
      printf("resize: kr=%#x bytes=%llu head=%llu -> %s\n", kr, (unsigned long long)bytes,
             (unsigned long long)atomic_load(head), ok ? "ok" : "FAIL");
      bad += !ok;
      munmap(p1, 16384);
    }
  } else {
    // Ring already allocated by libmalloc (xzm) at startup.
    int ok = (q_size >= 16384);
    uint64_t bytes = 0;
    kr = reclaim_flush(self, 1, &bytes);
    ok = ok && (kr == KERN_SUCCESS);
    printf("pre-initialized ring: addr=%#llx size=%llu flush=%#x -> %s\n",
           (unsigned long long)q_addr, (unsigned long long)q_size, kr, ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // Duplicate allocate must fail with VM_RECLAIM_RESOURCE_SHORTAGE.
  {
    uint64_t dup_addr = 0, dup_period = 0;
    kr = reclaim_alloc(self, 64, 128, &dup_addr, &dup_period);
    int ok = (kr == VM_RECLAIM_RESOURCE_SHORTAGE);
    printf("duplicate allocate: kr=%#x -> %s\n", kr, ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // Accounting trap succeeds for self and rejects non-task port.
  {
    uint64_t bytes = 12345, ts = 0;
    kr = accounting_trap(self, &bytes, &ts);
    kern_return_t bad_kr = accounting_trap(host, &bytes, &ts);
    int ok = (kr == KERN_SUCCESS && bytes == 0 && ts > 0 && bad_kr == KERN_INVALID_TASK_CODE);
    printf("accounting trap: kr=%#x ts=%llu bad_kr=%#x -> %s\n", kr, (unsigned long long)ts, bad_kr,
           ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // Remote query via task_read_for_pid reports the forked child's inherited ring immediately
  // after fork() returns, without waiting for any child-side synchronization.
  {
    int done[2];
    int ok = 0;
    if (pipe(done) == 0) {
      fflush(stdout);
      pid_t child = fork();
      if (child == 0) {
        close(done[1]);
        char c = 0;
        (void)read(done[0], &c, 1);
        close(done[0]);
        _exit(0);
      }
      close(done[0]);
      if (child > 0) {
        mach_port_name_t child_read = MACH_PORT_NULL;
        uint64_t c_addr = 0, c_size = 0;
        if (call_task_read_for_pid(self, child, &child_read) == 0 && child_read != MACH_PORT_NULL) {
          kr = reclaim_query(child_read, &c_addr, &c_size);
          ok = (kr == KERN_SUCCESS && c_addr == q_addr && c_size == q_size && c_addr != 0);
          mach_port_deallocate(self, child_read);
        }
        close(done[1]);
        int st = 0;
        (void)waitpid(child, &st, 0);
      } else {
        close(done[1]);
      }
    }
    printf("remote query (task_read_for_pid): %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  // Error validation paths.
  {
    uint64_t tmp1 = 0, tmp2 = 0;
    int ok = 1;
    if (reclaim_alloc(self, 0, 64, &tmp1, &tmp2) != KERN_INVALID_ARGUMENT) ok = 0;
    if (reclaim_alloc(self, 128, 64, &tmp1, &tmp2) != KERN_INVALID_ARGUMENT) ok = 0;
    if (reclaim_resize(self, 0, &tmp1) != KERN_INVALID_ARGUMENT) ok = 0;
    if (reclaim_alloc(host, 64, 128, &tmp1, &tmp2) != KERN_INVALID_TASK_CODE) ok = 0;
    if (reclaim_query(host, &tmp1, &tmp2) != KERN_INVALID_TASK_CODE) ok = 0;
    printf("error paths: %s\n", ok ? "ok" : "FAIL");
    bad += !ok;
  }

  printf(bad ? "FAILED\n" : "done\n");
  return bad ? 1 : 0;
}
