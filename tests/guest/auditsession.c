// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <bsm/audit.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
  auditinfo_addr_t initial, current;
  assert(getaudit_addr(&initial, sizeof initial) == 0);
  auditinfo_addr_t first = {.ai_auid = 501, .ai_asid = AU_ASSIGN_ASID,
                            .ai_termid = {.at_type = AU_IPv4}};
  assert(setaudit_addr(&first, sizeof first) == 0);
  assert(first.ai_mask.am_success == 0 && first.ai_mask.am_failure == 0);
  assert(first.ai_asid != AU_ASSIGN_ASID && first.ai_asid != AU_DEFAUDITSID);
  assert(first.ai_asid != initial.ai_asid);
  assert(getaudit_addr(&current, sizeof current) == 0);
  assert(current.ai_asid == first.ai_asid && current.ai_auid == 501);

  auditinfo_addr_t second = first;
  second.ai_asid = AU_DEFAUDITSID;
  second.ai_mask = (au_mask_t){.am_success = 0x100u, .am_failure = 0x200u};
  assert(setaudit_addr(&second, sizeof second) == 0);
  assert(second.ai_mask.am_success == 0x100u && second.ai_mask.am_failure == 0x200u);
  assert(second.ai_asid != AU_DEFAUDITSID && second.ai_asid != AU_ASSIGN_ASID);
  assert(second.ai_asid != first.ai_asid && second.ai_asid != initial.ai_asid);
  assert(getaudit_addr(&current, sizeof current) == 0 && current.ai_asid == second.ai_asid);

  size_t page = getpagesize();
  auditinfo_addr_t* ro = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  assert(ro != MAP_FAILED);
  *ro = first;
  assert(mprotect(ro, page, PROT_READ) == 0);
  assert(setaudit_addr(ro, sizeof *ro) == 0);  // An explicit ASID needs no copyout.
  assert(getaudit_addr(&current, sizeof current) == 0 && current.ai_asid == first.ai_asid);

  assert(mprotect(ro, page, PROT_READ | PROT_WRITE) == 0);
  ro->ai_asid = AU_ASSIGN_ASID;
  assert(mprotect(ro, page, PROT_READ) == 0);
  assert(setaudit_addr(ro, sizeof *ro) == -1 && errno == EFAULT);
  // As on XNU, allocation and adoption precede the failed writeback.
  assert(getaudit_addr(&current, sizeof current) == 0);
  assert(current.ai_asid != first.ai_asid && current.ai_asid != second.ai_asid);
  assert(current.ai_auid == 501 && ro->ai_asid == AU_ASSIGN_ASID);

  assert(mprotect(ro, page, PROT_NONE) == 0);
  assert(setaudit_addr(ro, sizeof *ro) == -1 && errno == EFAULT);
  auditinfo_addr_t after;
  assert(getaudit_addr(&after, sizeof after) == 0 && after.ai_asid == current.ai_asid);
  assert(munmap(ro, page) == 0);
  puts("done");
}
