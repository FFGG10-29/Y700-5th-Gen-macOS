// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurDpSleep.h: portable S2idle sleep/wake coordination state machine for SM8850 (baldur)
// Sm8750Dp external DisplayPort Alt Mode sessions.
//
// Why this is needed:
//   When the tablet enters S2idle with an external USB-C DP monitor attached, tearing down the
//   active DP0 / QMP v8 / DPU13 INTF0 stream before system suspend lets display/PHY power rails
//   quiesce cleanly and lets NativeGopDisplay detach the external surface before suspend. On
//   kIOMessageSystemHasPoweredOn, if the DP cable is still attached, the driver replays the
//   last known PortEvent to retrain the link and restore external output automatically.
#pragma once

#include <stdint.h>
#include "DpPort.h"

namespace sm8750dp::baldur {

struct DpPmCallbackAction {
  bool needAck = false;
  bool kickWorker = false;
  void *staleRef = nullptr;
};

struct BaldurDpSleep {
  static constexpr uint32_t kSleepAckUs = 5000000u; // 5 s budget for forceDisconnect + display detach

  bool sleeping = false;
  bool teardownPending = false;
  bool resumePending = false;
  bool hadActiveLinkBeforeSleep = false;
  bool pluggedWhileAsleep = false;
  bool hasLastEvent = false;
  PortEvent lastEvent{};
  void *pendingRef = nullptr;

  uint32_t sleeps = 0;
  uint32_t wakes = 0;
  uint32_t teardowns = 0;
  uint32_t resumes = 0;

  // Record every decoded PortEvent. Returns true if the caller should enqueue/dispatch it now,
  // or false while the system is asleep (the latest cable state is still remembered for wake).
  bool notePortEvent(const PortEvent &ev)
  {
    if (!ev.valid) return false;
    hasLastEvent = true;
    lastEvent = ev;
    if (sleeping) {
      if (ev.dp && ev.hpd) {
        pluggedWhileAsleep = true;
      } else {
        pluggedWhileAsleep = false;
        hadActiveLinkBeforeSleep = false;
      }
      return false;
    }
    return true;
  }

  // Called under queueLock from IOPMrootDomain's sleep/wake callback on kIOMessageSystemWillSleep.
  DpPmCallbackAction onWillSleep(void *powerRef, bool linkActive)
  {
    DpPmCallbackAction act{};
    if (sleeping && !teardownPending) {
      // Duplicate WillSleep while already parked asleep: acknowledge immediately.
      return act;
    }
    sleeping = true;
    resumePending = false;
    if (!linkActive) {
      ++sleeps;
      hadActiveLinkBeforeSleep = false;
      act.staleRef = pendingRef;
      pendingRef = nullptr;
      return act;
    }
    hadActiveLinkBeforeSleep = true;
    teardownPending = true;
    act.staleRef = pendingRef;
    pendingRef = powerRef;
    act.needAck = (powerRef != nullptr);
    act.kickWorker = true;
    return act;
  }

  // Called under queueLock from IOPMrootDomain's callback on kIOMessageSystemHasPoweredOn
  // or kIOMessageSystemWillNotSleep.
  DpPmCallbackAction onWake()
  {
    DpPmCallbackAction act{};
    const bool wasTeardownPending = teardownPending;
    sleeping = false;
    teardownPending = false;
    act.staleRef = pendingRef;
    pendingRef = nullptr;
    ++wakes;

    // If teardown never ran (WillNotSleep cancelled sleep before worker ran), the live link
    // is still intact; only trigger resume reprobe if we actually tore down or saw a plug asleep.
    const bool shouldResume =
        (!wasTeardownPending && hadActiveLinkBeforeSleep) || pluggedWhileAsleep;
    hadActiveLinkBeforeSleep = false;
    pluggedWhileAsleep = false;

    if (shouldResume && hasLastEvent && lastEvent.dp && lastEvent.hpd) {
      resumePending = true;
      act.kickWorker = true;
    }
    return act;
  }

  // Called under queueLock by the worker thread to claim a pending sleep teardown.
  bool takeTeardown()
  {
    if (!teardownPending) return false;
    teardownPending = false;
    return true;
  }

  // Called under queueLock after worker completes engine.forceDisconnect().
  // Always returns pendingRef (if any) for acknowledgeSleepWakeNotification() outside lock.
  void *finishTeardown()
  {
    ++sleeps;
    ++teardowns;
    void *ref = pendingRef;
    pendingRef = nullptr;
    return ref;
  }

  // Called under queueLock by the worker thread after wake to claim a pending link resume.
  bool takeResume(PortEvent &outEvent)
  {
    if (sleeping || !resumePending) return false;
    resumePending = false;
    if (!hasLastEvent || !lastEvent.dp || !lastEvent.hpd) return false;
    outEvent = lastEvent;
    ++resumes;
    return true;
  }
};

}  // namespace sm8750dp::baldur
