/**
 * @file ota_update.cpp
 * @brief Локальное OTA-обновление прошивки: через веб-загрузку и с SD-карты.
 *
 * Реализация построена поверх библиотеки ESP32 `Update` (входит в ядро и уже
 * слинкована в проект, т.к. её использует ArduinoOTA) и использует
 * OTA-совместимую таблицу разделов (partitions_ota.csv: два слота ota_0/ota_1).
 */

#include <Arduino.h>
#include <string.h>
#include <Update.h>
#include <SD.h>

#include "ota_update.h"
#include "config.h"
#include "structures.h"
#include "relay_control.h"
#include "prefs.h"
#include "event_logging.h"
#include "utils.h"

extern SystemFlags flags;

static bool sActive = false;          ///< Идёт запись образа в OTA-раздел
static bool sPendingReboot = false;   ///< Образ записан, ждём перезагрузки
static unsigned long sRebootAt = 0;   ///< Момент (millis), когда перезагружаться
static bool sFirstChunk = true;       ///< Ещё не проверяли magic-байт
static size_t sWritten = 0;           ///< Сколько байт записано
static char sError[80] = {0};         ///< Текст последней ошибки

static void setError(const char* msg) {
  strncpy(sError, msg ? msg : "unknown error", sizeof(sError) - 1);
  sError[sizeof(sError) - 1] = '\0';
}

void prepareForOta(const char* source) {
  // Безопасность: гасим реле и фиксируем IDLE, чтобы после перезагрузки
  // автоматика не возобновляла прерванную фазу (см. POWER_LOSS_RECOVERY_RU.md).
  turnOffAllRelays();
  systemContext.currentState = STATE_IDLE;
  systemContext.previousState = STATE_IDLE;
  flags.waterTreatmentInProgress = 0;
  flags.backwashInProgress = 0;
  saveRuntimeState(true);
  saveEventLog(LOG_INFO, EVENT_FIRMWARE_UPDATE_START, 0);
  Serial.printf("[OTA] prepare (%s): relays OFF, IDLE saved\n",
                source ? source : "?");
}

bool otaBegin(size_t sizeHint) {
  sError[0] = '\0';
  sWritten = 0;
  sFirstChunk = true;
  size_t sz = (sizeHint == 0) ? UPDATE_SIZE_UNKNOWN : sizeHint;
  if (!Update.begin(sz)) {
    Serial.print("[OTA] Update.begin failed: ");
    Update.printError(Serial);
    setError("cannot start update (flash)");
    sActive = false;
    return false;
  }
  sActive = true;
  return true;
}

bool otaWrite(const uint8_t* data, size_t len) {
  if (!sActive) return false;
  if (len == 0) return true;

  // Первый байт образа ESP32 всегда 0xE9 — быстрая отбраковка «не той» загрузки.
  if (sFirstChunk) {
    if (data[0] != 0xE9) {
      setError("not a firmware image (bad magic byte)");
      Update.abort();
      sActive = false;
      return false;
    }
    sFirstChunk = false;
  }

  size_t w = Update.write((uint8_t*)data, len);
  if (w != len) {
    Serial.print("[OTA] Update.write failed: ");
    Update.printError(Serial);
    setError("flash write failed");
    sActive = false;
    return false;
  }
  sWritten += w;
  WDT_RESET();
  return true;
}

bool otaFinish() {
  if (!sActive) return false;
  if (!Update.end(true)) {
    Serial.print("[OTA] Update.end failed: ");
    Update.printError(Serial);
    setError("image validation failed");
    sActive = false;
    saveEventLog(LOG_ERROR, EVENT_FIRMWARE_UPDATE_FAIL, 0);
    return false;
  }
  sActive = false;
  if (Update.hasError()) {
    setError("image rejected");
    saveEventLog(LOG_ERROR, EVENT_FIRMWARE_UPDATE_FAIL, 0);
    return false;
  }
  Serial.printf("[OTA] success: %u bytes written\n", (unsigned)sWritten);
  saveEventLog(LOG_INFO, EVENT_FIRMWARE_UPDATE_SUCCESS, 0);
  // Немедленно фиксируем событие на SD — далее будет перезагрузка.
  flushEventLogsToSD(true);
  // Ответ HTTP должен успеть уйти клиенту — перезагружаемся чуть позже.
  sPendingReboot = true;
  sRebootAt = millis() + 1500;
  return true;
}

void otaAbort() {
  if (sActive) Update.abort();
  sActive = false;
}

bool otaInProgress() { return sActive; }

const char* otaLastError() { return sError; }

bool otaFlashFromSd(const char* path, const char*& errOut) {
  errOut = nullptr;
  if (!sdPresent) {
    errOut = "no SD card";
    return false;
  }
  if (path == nullptr || path[0] == '\0') path = "/firmware.bin";

  File f;
  {
    SdLockGuard _sd;
    f = SD.open(path, FILE_READ);
  }
  if (!f) {
    errOut = "file not found on SD";
    return false;
  }

  size_t sz = 0;
  {
    SdLockGuard _sd;
    sz = f.size();
  }
  if (sz < 1024) {
    f.close();
    errOut = "file too small / empty";
    return false;
  }

  prepareForOta("sd");
  if (!otaBegin(sz)) {
    errOut = otaLastError();
    f.close();
    return false;
  }

  static uint8_t buf[4096];
  while (true) {
    size_t n = 0;
    {
      SdLockGuard _sd;
      n = f.read(buf, sizeof(buf));
    }
    if (n == 0) break;
    if (!otaWrite(buf, n)) {
      errOut = otaLastError();
      otaAbort();
      f.close();
      return false;
    }
  }
  f.close();

  if (!otaFinish()) {
    errOut = otaLastError();
    return false;
  }
  return true;
}

void otaLoop() {
  if (sPendingReboot && (long)(millis() - sRebootAt) >= 0) {
    sPendingReboot = false;
    Serial.println("[OTA] Rebooting into new firmware...");
    flushEventLogsToSD(true);   // не теряем буферизованные события при рестарте
    delay(100);
    ESP.restart();
  }
}
