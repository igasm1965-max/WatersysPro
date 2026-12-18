/*
 * @file timers.h
 * @brief Интерфейс управления таймерами и RTC
 */

// Уникальный guard: FreeRTOS-заголовок <freertos/timers.h> также использует
// макрос TIMERS_H, поэтому имя гарда должно быть уникальным, иначе наш
// заголовок молча пропускается после подключения FreeRTOS.
#ifndef WATERSYS_TIMERS_H
#define WATERSYS_TIMERS_H

#include "config.h"
#include "structures.h"

// ============ ИНИЦИАЛИЗАЦИЯ ============

/// Инициализация RTC модуля
void initRTC();

/// Синхронизация времени через NTP сервер (неблокирующая — только конфигурирует SNTP)
void syncTimeWithNTP();

/// Неблокирующий опрос NTP-сессии; вызывать из главного цикла.
/// @return true — сессия завершена (успех или таймаут), false — ещё идёт
bool ntpSyncLoop();

/// Инициализация Watchdog
void initWatchdog();

/// Сброс watchdog таймера с учётом рантайм-настройки (safetySettings.watchdogEnabled)
void wdtReset();

/// Применяет текущую настройку watchdog (вкл/выкл/таймаут) к аппаратному TWDT.
/// Нужно вызывать после изменения safetySettings.watchdogEnabled/watchdogTimeout.
void applyWatchdogSetting();

/// Инициализация I2C шины
void initI2C();

// ============ ТАЙМЕРЫ ============

/// Запуск таймера озонации
void startOzonationTimer();

/// Запуск таймера аэрации
void startAerationTimer();

/// Запуск таймера отстаивания
void startSetlingTimer();

/// Запуск таймера обратной промывки
void startBackwashTimer();

/// Остановка всех таймеров
void stopAllTimers();

/// Сброс всех таймеров
void resetAllTimers();

/// Обновление обратного отсчета таймеров
void updateCountdownTimers();

/// Универсальный запуск таймера
void startTimer(uint32_t &timerStart, uint32_t duration);

/// Проверка истечения таймера
bool isTimerExpired(unsigned long timerStart, uint32_t duration);

/// Получить оставшееся время таймера
uint32_t getTimerRemaining(unsigned long timerStart, uint32_t duration);

// ============ СОГЛАСОВАНИЕ РАБОЧИХ ТАЙМЕРОВ И ТАЙМАУТОВ БЕЗОПАСНОСТИ ============
// Рабочий таймер режима не должен превышать (с учётом запаса) соответствующий
// таймаут безопасности из инженерного меню, иначе автомат уйдёт в аварию по
// таймауту раньше завершения режима. См. WORK_TIMER_SAFETY_MARGIN_* в config.h.

/// Максимально допустимая длительность рабочего таймера (в секундах) с учётом
/// текущего таймаута безопасности. 0 — для данного типа ограничения нет
/// (например, Backlight timer).
/// @param timerType 0=Settling, 1=Aeration, 2=Ozonation, 3=FilterWash, 4=Backlight
uint32_t getMaxWorkTimerSeconds(uint8_t timerType);

/// Минимально допустимый таймаут безопасности (в минутах) с учётом уже
/// заданного рабочего таймера. 0 — для данного типа ограничения нет.
/// @param timerType 0=Settling, 1=Aeration, 2=Ozonation, 3=FilterWash
uint16_t getMinSafetyTimeoutMinutes(uint8_t timerType);

// ============ ВСПОМОГАТЕЛЬНЫЕ ============

/// Перевод секунд в часы, минуты, секунды
void secondsToHMS(uint32_t seconds, uint8_t& hours, uint8_t& minutes, uint8_t& secs);

/// Перевод времени в миллисекунды
unsigned long timeToMs(byte hours, byte minutes, byte seconds);

/// Проверка истечения интервала времени
bool isTimeElapsed(unsigned long &lastTime, unsigned long interval);

/// Преобразует время из UTC в локальное время с использованием часового пояса
/// @param utcSeconds UTC время в секундах (unix timestamp)
/// @param tzOffsetHours Смещение часового пояса в часах
/// @return DateTime объект с локальным временем
DateTime utcToLocal(time_t utcSeconds, int8_t tzOffsetHours);

/// Преобразует локальное время обратно в UTC, используя часовой пояс
/// @param localTime Локальное время (DateTime объект)
/// @param tzOffsetHours Смещение часового пояса в часах
/// @return Unix timestamp (UTC)
time_t localToUTC(const DateTime& localTime, int8_t tzOffsetHours);

/// Обновление состояния мигания
void updateBlinkState();

/// Проверка зависания системы
void checkForHang();

/// Обработка сброса по Watchdog
void handleWatchdogReset();

/// Получить причину последнего сброса
const char* getResetReason();

/// Получить низкоуровневый код причины последнего сброса (esp_reset_reason)
uint8_t getResetReasonCode();

/// Обновление статистики WDT
void updateWDTStats();

/// Пересчитывает время в RTC при смене часового пояса
/// @param oldOffset Старое смещение часового пояса в часах
/// @param newOffset Новое смещение часового пояса в часах
void recalculateRTCForTimezone(int8_t oldOffset, int8_t newOffset);

/// Обновляет кэш текущего RTC-времени (unix, сек). Вызывать ТОЛЬКО из главного
/// цикла (раз в секунду). Сетевые задачи (web/MQTT) должны читать
/// getRtcNowCached() вместо прямого rtc.now(): шина I2C общая с LCD и не
/// защищена мьютексом, поэтому параллельное чтение RTC из разных задач даёт
/// «мусорное» время и ложные срабатывания (например, периода промывки).
/// Дополнительно детектирует и логирует скачки времени.
void refreshRtcTimeCache();

/// Текущее RTC-время (unix, сек) из кэша главного цикла. 0 — кэш ещё не готов.
uint32_t getRtcNowCached();

// ============ ДИСЦИПЛИНА ВРЕМЕНИ (NTP / RTC / NVS-чекпойнт) ============

/// Посев системного времени ESP32 из RTC (локальное -> UTC) при старте.
/// Вызывать после initRTC(). Делает time()/localtime() валидными даже без сети;
/// не перезаписывает RTC. Сеет только если время RTC достоверно (timeTrusted).
void seedSystemTimeFromRTC();

/// Периодические задачи времени из главного цикла: запись NVS-чекпойнта раз в
/// час и запуск периодической ресинхронизации NTP. Вызывать из loop().
void timeServiceLoop();

/// Единый аксессор локального настенного времени (unix, сек) — источник для LCD,
/// журнала, web и MQTT. Совпадает с getRtcNowCached(). 0 — время ещё не готово.
uint32_t getCurrentTimeLocalSec();

/// UTC-время (unix, сек) на основе локального времени RTC и часового пояса.
/// 0 — время ещё не готово.
uint32_t getCurrentTimeUtc();

/// true, если настенное время сейчас достоверно (нет потери питания RTC / есть NTP).
bool isTimeTrusted();

#endif // TIMERS_H