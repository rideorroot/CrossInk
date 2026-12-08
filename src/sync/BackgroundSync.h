#pragma once

#include <cstdint>

// CrossInk custom: unattended progress upload while the reader sleeps.
//
// When "Auto Sync When Sleeping" is on, going to sleep pushes every book whose
// reading position is still pending (SyncPending PROGRESS_BIT) to the sync
// server over a saved Wi-Fi network, without touching the sleep screen. If no
// saved network or the server cannot be reached, the reader wakes on a timer
// every two hours and tries again, until the upload succeeds or the retry
// budget runs out. Pulling remote positions stays a foreground action.
namespace BackgroundSync {

enum class Outcome : uint8_t {
  Nothing,  // feature off, no account, or nothing pending
  Done,     // every pending position was uploaded or deliberately left alone
  Retry,    // no saved network in range or the server could not be reached
};

// Runs the upload with Storage mounted, SETTINGS and the sync store loaded.
// Blocks for up to roughly half a minute; leaves Wi-Fi off.
Outcome run();

// Arms (or clears) the timer wake for the next deep sleep, based on `outcome`.
// Call just before the deep sleep starts.
void scheduleNextWake(Outcome outcome);

// A sleep the user started gets the full retry budget again.
void resetRetryBudget();

// True when this boot is a timer wake that scheduleNextWake() armed.
bool isScheduledWake();

}  // namespace BackgroundSync
