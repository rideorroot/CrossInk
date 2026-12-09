#include "BackgroundSync.h"

#include <Arduino.h>
#include <BoardConfig.h>
#include <KOReaderCredentialStore.h>
#include <KOReaderSyncClient.h>
#include <Logging.h>
#include <WiFi.h>

#include <cmath>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "HalClock.h"
#include "WifiCredentialStore.h"
#include "network/ReadingSyncUpload.h"
#include "network/WifiUtils.h"
#include "sync/SyncParked.h"
#include "sync/SyncPending.h"

#ifndef SIMULATOR
#include <esp_mac.h>
#include <esp_sleep.h>
#include <esp_system.h>
#endif

namespace {
// Books handled per run. Each prepared position is a few hundred bytes; any
// further pending books are picked up by the next sleep.
constexpr size_t MAX_BOOKS = 16;
// The retry cadence the user asked for, and a cap so a reader left away from
// home does not keep waking for ever (36 x 2 h = 3 days).
constexpr uint64_t RETRY_INTERVAL_US = 2ULL * 60 * 60 * 1000 * 1000;
constexpr uint8_t MAX_RETRIES = 36;
// Below this the in-sleep path hands the work to a clean timer boot instead.
constexpr uint32_t MIN_MAX_ALLOC_FOR_INLINE = 45000;
constexpr uint64_t DEFERRED_WAKE_US = 10ULL * 1000 * 1000;
constexpr uint32_t CONNECT_TIMEOUT_MS = 12000;
constexpr uint8_t MAX_NETWORK_TRIES = 3;
// A remote position this far ahead of ours came from reading elsewhere.
constexpr float AHEAD_EPSILON = 0.0005f;

constexpr uint32_t STATE_MAGIC = 0x41535943;  // "ASYC"
struct RetryState {
  uint32_t magic;
  uint8_t retries;
  uint8_t armed;
};
#if FREEINK_MCU_C3 && !defined(SIMULATOR)
// RTC_NOINIT survives deep sleep but not power loss, which is what we want:
// a cold boot means the user woke the reader, not the timer.
RTC_NOINIT_ATTR RetryState retryState;
#endif

bool deferredToCleanBoot = false;

bool tryNetwork(const WifiCredential& cred) {
  LOG_INF("AUTOSYNC", "Joining saved network %s", cred.ssid.c_str());
  if (cred.password.empty()) {
    WiFi.begin(cred.ssid.c_str());
  } else {
    WiFi.begin(cred.ssid.c_str(), cred.password.c_str());
  }
  const uint32_t start = millis();
  while (millis() - start < CONNECT_TIMEOUT_MS) {
    if (hasActiveStationWifiConnection()) return true;
    const wl_status_t status = WiFi.status();
    if (status == WL_CONNECT_FAILED || status == WL_NO_SSID_AVAIL) break;
    delay(100);
  }
  LOG_INF("AUTOSYNC", "Could not join %s (status %d)", cred.ssid.c_str(), static_cast<int>(WiFi.status()));
  WiFi.disconnect(false, true);
  delay(50);
  return false;
}

// Scans once and joins a saved network that is in range, the last used one
// first. Away from home the scan finds none, so a failed try costs only the
// scan itself (a few seconds of radio time).
bool connectSavedNetwork() {
  const size_t saved = WIFI_STORE.getCredentialCount();
  if (saved == 0) {
    LOG_INF("AUTOSYNC", "No saved Wi-Fi networks");
    return false;
  }
  WiFi.persistent(false);
  if (!WiFi.mode(WIFI_STA)) {
    LOG_ERR("AUTOSYNC", "Could not start Wi-Fi station mode");
    return false;
  }
#ifndef SIMULATOR
  uint8_t mac[6] = {};
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
    char hostname[sizeof("CrossPoint-Reader-") + 12];
    snprintf(hostname, sizeof(hostname), "CrossPoint-Reader-%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5]);
    WiFi.setHostname(hostname);
  }
#endif

  const int16_t found = WiFi.scanNetworks(false, true);
  if (found <= 0) {
    LOG_INF("AUTOSYNC", "Wi-Fi scan found no networks (%d)", static_cast<int>(found));
    WiFi.scanDelete();
    return false;
  }
  auto inRange = [found](const std::string& ssid) {
    for (int16_t i = 0; i < found; ++i) {
      if (WiFi.SSID(i) == ssid.c_str()) return true;
    }
    return false;
  };

  // Candidates: the last used network first, then the other saved ones.
  std::vector<WifiCredential> candidates;
  candidates.reserve(MAX_NETWORK_TRIES);
  const std::string last = WIFI_STORE.getLastConnectedSsid();
  if (!last.empty() && inRange(last)) {
    if (auto cred = WIFI_STORE.findCredential(last)) candidates.push_back(std::move(*cred));
  }
  for (size_t i = 0; i < saved && candidates.size() < MAX_NETWORK_TRIES; ++i) {
    auto cred = WIFI_STORE.getCredentialAt(i);
    if (!cred || cred->ssid == last || !inRange(cred->ssid)) continue;
    candidates.push_back(std::move(*cred));
  }
  WiFi.scanDelete();
  if (candidates.empty()) {
    LOG_INF("AUTOSYNC", "No saved network in range");
    return false;
  }
  for (const auto& cred : candidates) {
    if (tryNetwork(cred)) return true;
  }
  return false;
}

void wifiOff() {
  WiFi.disconnect(true, true);
  WiFi.mode(WIFI_OFF);
}

bool isNetworkFailure(const KOReaderSyncClient::Error error) {
  return error == KOReaderSyncClient::NETWORK_ERROR || error == KOReaderSyncClient::SERVER_ERROR ||
         error == KOReaderSyncClient::LOW_MEMORY;
}

struct PreparedBook {
  std::string path;
  KOReaderProgress progress;
};
}  // namespace

namespace BackgroundSync {

Outcome run() {
  deferredToCleanBoot = false;
  if (!SETTINGS.autoSyncOnSleep) return Outcome::Nothing;
  if (!KOREADER_STORE.hasCredentials()) {
    LOG_DBG("AUTOSYNC", "No sync account; skipping");
    return Outcome::Nothing;
  }

  // 1. Books whose position changed since their last upload.
  std::vector<std::string> paths;
  {
    SyncPending::Cursor cursor;
    if (!cursor.begin()) return Outcome::Nothing;
    std::string path;
    uint8_t mask = 0;
    while (paths.size() < MAX_BOOKS && cursor.next(path, mask) == SyncPending::Cursor::Step::Entry) {
      if (mask & SyncPending::PROGRESS_BIT) paths.push_back(path);
    }
    cursor.end();
  }
  if (paths.empty()) {
    LOG_DBG("AUTOSYNC", "Nothing pending");
    return Outcome::Nothing;
  }

#if FREEINK_MCU_C3 && !defined(SIMULATOR)
  // Wi-Fi plus an EPUB load needs a sound heap. If the session left it
  // fragmented, wake again in a few seconds from a clean boot and do it there.
  if (ESP.getMaxAllocHeap() < MIN_MAX_ALLOC_FOR_INLINE) {
    LOG_INF("AUTOSYNC", "Heap fragmented (maxAlloc=%u); deferring to a clean boot", ESP.getMaxAllocHeap());
    deferredToCleanBoot = true;
    return Outcome::Retry;
  }
#endif

  // 2. Map each saved position to a sync position before Wi-Fi is up, so the
  // EPUB memory is released before any network buffers are allocated.
  std::vector<PreparedBook> books;
  books.reserve(paths.size());
  for (auto& path : paths) {
    PreparedBook book;
    if (!ReadingSyncUpload::prepareProgress(path, book.progress)) continue;
    SyncParked::Entry parked;
    if (SyncParked::find(book.progress.document, parked)) {
      // A remote position the reader could not apply yet: the foreground
      // sync compares the two. Never overwrite it unattended.
      LOG_INF("AUTOSYNC", "Leaving %s for a manual sync (parked remote position)", path.c_str());
      continue;
    }
    book.path = std::move(path);
    books.push_back(std::move(book));
  }
  paths.clear();
  if (books.empty()) return Outcome::Done;

  // 3. Upload.
  if (!connectSavedNetwork()) {
    wifiOff();
    return Outcome::Retry;
  }
  LOG_INF("AUTOSYNC", "Connected; uploading %u position(s)", static_cast<unsigned>(books.size()));

  // [Custom] Wi-Fi is up anyway: refresh the RTC so a clock that lost its time
  // (or drifted) is corrected without a manual Sync Date/Time.
  if (halClock.isAvailable()) {
    if (halClock.syncFromNTP()) {
      LOG_INF("AUTOSYNC", "RTC refreshed from NTP");
    } else {
      LOG_INF("AUTOSYNC", "RTC refresh from NTP failed");
    }
  }

  char ownId[32] = {};
  KOReaderSyncClient::readerId(ownId, sizeof(ownId));
  bool networkFailed = false;
  uint32_t uploaded = 0;
  for (auto& book : books) {
    KOReaderProgress remote{};
    const auto lookup = KOReaderSyncClient::getProgress(book.progress.document, remote);
    if (lookup == KOReaderSyncClient::OK) {
      const bool otherDevice = remote.deviceId != ownId;
      if (otherDevice && std::isfinite(remote.percentage) &&
          remote.percentage > book.progress.percentage + AHEAD_EPSILON) {
        // Read further on another reader since: don't move it back. The
        // pending bit stays, so the next manual sync shows both positions.
        LOG_INF("AUTOSYNC", "Remote ahead for %s (%.3f > %.3f); not uploading", book.path.c_str(), remote.percentage,
                book.progress.percentage);
        continue;
      }
    } else if (lookup != KOReaderSyncClient::NOT_FOUND) {
      LOG_ERR("AUTOSYNC", "Progress lookup failed: %s", KOReaderSyncClient::errorString(lookup).c_str());
      if (isNetworkFailure(lookup)) {
        networkFailed = true;
        break;
      }
      continue;
    }
    const auto result = KOReaderSyncClient::updateProgress(book.progress);
    if (result == KOReaderSyncClient::OK) {
      SyncPending::clear(book.path, SyncPending::PROGRESS_BIT);
      ++uploaded;
    } else {
      LOG_ERR("AUTOSYNC", "Upload failed for %s: %s", book.path.c_str(),
              KOReaderSyncClient::errorString(result).c_str());
      if (isNetworkFailure(result)) {
        networkFailed = true;
        break;
      }
    }
  }
  wifiOff();
  LOG_INF("AUTOSYNC", "Uploaded %u of %u position(s)", static_cast<unsigned>(uploaded),
          static_cast<unsigned>(books.size()));
  return networkFailed ? Outcome::Retry : Outcome::Done;
}

void scheduleNextWake(const Outcome outcome) {
#if FREEINK_MCU_C3 && !defined(SIMULATOR)
  if (retryState.magic != STATE_MAGIC) retryState = {STATE_MAGIC, 0, 0};
  if (outcome != Outcome::Retry) {
    retryState.retries = 0;
    retryState.armed = 0;
    return;
  }
  if (deferredToCleanBoot) {
    retryState.armed = 1;
    esp_sleep_enable_timer_wakeup(DEFERRED_WAKE_US);
    LOG_INF("AUTOSYNC", "Timer wake in %u s for a clean-boot sync", static_cast<unsigned>(DEFERRED_WAKE_US / 1000000));
    return;
  }
  if (retryState.retries >= MAX_RETRIES) {
    LOG_INF("AUTOSYNC", "Retry budget used up; waiting for the next sleep");
    retryState.armed = 0;
    return;
  }
  ++retryState.retries;
  retryState.armed = 1;
  esp_sleep_enable_timer_wakeup(RETRY_INTERVAL_US);
  LOG_INF("AUTOSYNC", "Retry %u/%u scheduled in 2 h", static_cast<unsigned>(retryState.retries),
          static_cast<unsigned>(MAX_RETRIES));
#else
  (void)outcome;
#endif
}

void resetRetryBudget() {
#if FREEINK_MCU_C3 && !defined(SIMULATOR)
  retryState = {STATE_MAGIC, 0, 0};
#endif
}

bool isScheduledWake() {
#if FREEINK_MCU_C3 && !defined(SIMULATOR)
  if (esp_reset_reason() != ESP_RST_DEEPSLEEP) return false;
  if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) return false;
  if (retryState.magic != STATE_MAGIC || !retryState.armed) return false;
  retryState.armed = 0;
  return true;
#else
  return false;
#endif
}

}  // namespace BackgroundSync
