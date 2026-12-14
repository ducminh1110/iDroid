// SPDX-License-Identifier: GPL-3.0-or-later

// Mach thread_info (THREAD_BASIC_INFO, THREAD_IDENTIFIER_INFO, THREAD_EXTENDED_INFO):
// flavor counts, stable identifier relationships, suspension count, and short-buffer /
// unknown-flavor errors on both the calling thread and a live peer thread.
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "abi.h"

struct Peer {
  pthread_mutex_t lock;
  pthread_cond_t cv;
  int ready;
  int stop;
  uint64_t tid;
};

static void* peer_main(void* arg) {
  struct Peer* p = (struct Peer*)arg;
  uint64_t tid = 0;
  pthread_threadid_np(NULL, &tid);
  pthread_mutex_lock(&p->lock);
  p->tid = tid;
  p->ready = 1;
  pthread_cond_signal(&p->cv);
  while (!p->stop) pthread_cond_wait(&p->cv, &p->lock);
  pthread_mutex_unlock(&p->lock);
  return NULL;
}

static int basic_times_valid(const thread_basic_info_data_t* bi) {
  return bi->user_time.seconds >= 0 && bi->user_time.microseconds >= 0 &&
         bi->user_time.microseconds < 1000000 && bi->system_time.seconds >= 0 &&
         bi->system_time.microseconds >= 0 && bi->system_time.microseconds < 1000000;
}

static uint64_t basic_total_us(const thread_basic_info_data_t* bi) {
  return (uint64_t)bi->user_time.seconds * 1000000ULL + (uint64_t)bi->user_time.microseconds +
         (uint64_t)bi->system_time.seconds * 1000000ULL + (uint64_t)bi->system_time.microseconds;
}

int main(void) {
  mach_port_t self = mach_thread_self();
  thread_info_data_t big;

  // THREAD_BASIC_INFO on the calling thread.
  thread_basic_info_data_t bi;
  memset(&bi, 0, sizeof bi);
  mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
  kern_return_t kr = thread_info(self, THREAD_BASIC_INFO, (thread_info_t)&bi, &cnt);
  REC("basic self", "kr=%d count=%u", kr, cnt);

  cnt = THREAD_INFO_MAX;
  kr = thread_info(self, THREAD_BASIC_INFO, big, &cnt);
  REC("basic self oversized", "kr=%d count=%u", kr, cnt);

  REC("basic self running and timeshare", "%d",
      bi.run_state == TH_STATE_RUNNING && bi.policy == POLICY_TIMESHARE && bi.suspend_count == 0);
  REC("basic self times in range", "%d", basic_times_valid(&bi));

  // THREAD_IDENTIFIER_INFO on the calling thread.
  thread_identifier_info_data_t id1, id2;
  memset(&id1, 0, sizeof id1);
  memset(&id2, 0, sizeof id2);
  cnt = THREAD_IDENTIFIER_INFO_COUNT;
  kr = thread_info(self, THREAD_IDENTIFIER_INFO, (thread_info_t)&id1, &cnt);
  REC("identifier self", "kr=%d count=%u", kr, cnt);

  cnt = THREAD_INFO_MAX;
  kr = thread_info(self, THREAD_IDENTIFIER_INFO, big, &cnt);
  REC("identifier self oversized", "kr=%d count=%u", kr, cnt);

  uint64_t self_tid = 0;
  pthread_threadid_np(NULL, &self_tid);
  REC("identifier self matches pthread_threadid_np", "%d",
      id1.thread_id != 0 && id1.thread_id == self_tid);

  cnt = THREAD_IDENTIFIER_INFO_COUNT;
  kr = thread_info(self, THREAD_IDENTIFIER_INFO, (thread_info_t)&id2, &cnt);
  REC("identifier self stable and handle nonzero", "%d",
      kr == KERN_SUCCESS && id1.thread_handle != 0 && id1.thread_id == id2.thread_id &&
          id1.thread_handle == id2.thread_handle);

  // THREAD_EXTENDED_INFO on the calling thread.
  thread_extended_info_data_t ext;
  memset(&ext, 0, sizeof ext);
  cnt = THREAD_EXTENDED_INFO_COUNT;
  kr = thread_info(self, THREAD_EXTENDED_INFO, (thread_info_t)&ext, &cnt);
  REC("extended self", "kr=%d count=%u", kr, cnt);

  cnt = THREAD_INFO_MAX;
  kr = thread_info(self, THREAD_EXTENDED_INFO, big, &cnt);
  REC("extended self oversized", "kr=%d count=%u", kr, cnt);

  REC("extended self running and timeshare", "%d",
      ext.pth_run_state == TH_STATE_RUNNING && ext.pth_policy == POLICY_TIMESHARE);
  REC("extended self nanoseconds at least basic", "%d",
      ext.pth_user_time + ext.pth_system_time >= basic_total_us(&bi) * 1000ULL);
  REC("extended self name terminated", "%d", memchr(ext.pth_name, '\0', sizeof ext.pth_name) != NULL);

  // Live peer thread: flavor counts, distinct identifiers, and suspend/resume count.
  struct Peer peer;
  memset(&peer, 0, sizeof peer);
  pthread_mutex_init(&peer.lock, NULL);
  pthread_cond_init(&peer.cv, NULL);
  pthread_t pt;
  int prc = pthread_create(&pt, NULL, peer_main, &peer);
  REC("peer created", "%d", prc == 0);
  if (prc == 0) {
    pthread_mutex_lock(&peer.lock);
    while (!peer.ready) pthread_cond_wait(&peer.cv, &peer.lock);
    uint64_t peer_tid = peer.tid;
    pthread_mutex_unlock(&peer.lock);

    mach_port_t peer_port = pthread_mach_thread_np(pt);

    thread_basic_info_data_t pbi;
    memset(&pbi, 0, sizeof pbi);
    cnt = THREAD_BASIC_INFO_COUNT;
    kr = thread_info(peer_port, THREAD_BASIC_INFO, (thread_info_t)&pbi, &cnt);
    REC("basic peer", "kr=%d count=%u", kr, cnt);
    REC("basic peer times in range", "%d", basic_times_valid(&pbi));
    REC("basic peer live state and unsuspended", "%d",
        (pbi.run_state == TH_STATE_RUNNING || pbi.run_state == TH_STATE_WAITING) &&
            pbi.policy == POLICY_TIMESHARE && pbi.suspend_count == 0);

    thread_identifier_info_data_t pid1, pid2;
    memset(&pid1, 0, sizeof pid1);
    memset(&pid2, 0, sizeof pid2);
    cnt = THREAD_IDENTIFIER_INFO_COUNT;
    kr = thread_info(peer_port, THREAD_IDENTIFIER_INFO, (thread_info_t)&pid1, &cnt);
    REC("identifier peer", "kr=%d count=%u", kr, cnt);
    REC("identifier peer matches pthread_threadid_np", "%d",
        pid1.thread_id != 0 && pid1.thread_id == peer_tid);
    REC("identifier peer distinct from self", "%d",
        pid1.thread_id != id1.thread_id && pid1.thread_handle != 0 &&
            pid1.thread_handle != id1.thread_handle);
    cnt = THREAD_IDENTIFIER_INFO_COUNT;
    kr = thread_info(peer_port, THREAD_IDENTIFIER_INFO, (thread_info_t)&pid2, &cnt);
    REC("identifier peer stable", "%d",
        kr == KERN_SUCCESS && pid1.thread_id == pid2.thread_id &&
            pid1.thread_handle == pid2.thread_handle);

    thread_extended_info_data_t pext;
    memset(&pext, 0, sizeof pext);
    cnt = THREAD_EXTENDED_INFO_COUNT;
    kr = thread_info(peer_port, THREAD_EXTENDED_INFO, (thread_info_t)&pext, &cnt);
    REC("extended peer", "kr=%d count=%u", kr, cnt);
    REC("extended peer timeshare and name terminated", "%d",
        pext.pth_policy == POLICY_TIMESHARE &&
            memchr(pext.pth_name, '\0', sizeof pext.pth_name) != NULL);

    kern_return_t skr = thread_suspend(peer_port);
    cnt = THREAD_BASIC_INFO_COUNT;
    kr = thread_info(peer_port, THREAD_BASIC_INFO, (thread_info_t)&pbi, &cnt);
    REC("basic peer suspended", "suspend=%d kr=%d suspend_count=%d", skr, kr, pbi.suspend_count);

    kern_return_t rkr = thread_resume(peer_port);
    cnt = THREAD_BASIC_INFO_COUNT;
    kr = thread_info(peer_port, THREAD_BASIC_INFO, (thread_info_t)&pbi, &cnt);
    REC("basic peer resumed", "resume=%d kr=%d suspend_count=%d", rkr, kr, pbi.suspend_count);

    pthread_mutex_lock(&peer.lock);
    peer.stop = 1;
    pthread_cond_signal(&peer.cv);
    pthread_mutex_unlock(&peer.lock);
    pthread_join(pt, NULL);
  }
  pthread_cond_destroy(&peer.cv);
  pthread_mutex_destroy(&peer.lock);

  // Short counts and unknown flavor.
  cnt = THREAD_BASIC_INFO_COUNT - 1;
  REC("basic short count", "kr=%d",
      thread_info(self, THREAD_BASIC_INFO, big, &cnt));
  cnt = THREAD_IDENTIFIER_INFO_COUNT - 1;
  REC("identifier short count", "kr=%d",
      thread_info(self, THREAD_IDENTIFIER_INFO, big, &cnt));
  cnt = THREAD_EXTENDED_INFO_COUNT - 1;
  REC("extended short count", "kr=%d",
      thread_info(self, THREAD_EXTENDED_INFO, big, &cnt));
  cnt = THREAD_INFO_MAX;
  REC("unknown flavor", "kr=%d", thread_info(self, 999, big, &cnt));

  mach_port_deallocate(mach_task_self(), self);
  ABI_END();
  return 0;
}
