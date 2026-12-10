/**
 * @file prefs.h
 * @brief Интерфейс управления настройками (Preferences) - renamed to avoid header name collision with native library
 */

#ifndef PREFS_H
#define PREFS_H

#include <Preferences.h>
#include "config.h"
#include "structures.h"

// ============ УПРАВЛЕНИЕ НАСТРОЙКАМИ ============

/// Инициализация системы Preferences
void initializePreferences();

/// Загрузка всех настроек
void loadAllSettings();

/// Загрузка настроек из хранилища (старый метод)
void loadSettings();

/// Сохранение всех настроек
void saveAllSettings();

/// Сохранение настроек в хранилище (старый метод)
void saveSettings();

/// Запись настройки по умолчанию
void writeDefaultSettings();

/// Безопасная запись одной настройки
void safeWritePreference(const char* key, uint32_t value);

// ============ ИНИЦИАЛИЗАЦИЯ ПАРАМЕТРОВ ============

/// Загрузка таймеров из Preferences
void initTimersFromPreferences();

/// Загрузка параметров баков
void initTankParameters();

/// Загрузка расписания и ночного режима
void initScheduleAndNightMode();

/// Проверка корректности настроек
bool validateSettings();

/// Проверка валидности настроек в Preferences
bool validatePreferenceSettings();

/// Проверяет, инициализированы ли Preferences и можно ли безопасно к ним обращаться
bool prefsIsAvailable();

// ============ СОХРАНЕНИЕ ОТДЕЛЬНЫХ НАСТРОЕК ============

/// Сохранение настройки таймера
void saveTimerSetting(uint8_t timerType, uint8_t hours, uint8_t minutes, uint8_t seconds);

/// Сохранение настроек бака
void saveTankSettings(uint8_t tankNumber, int minLevel, int maxLevel);

/// Сохранение настроек расписания
void saveScheduleSettings();

/// Сохранение периода очистки фильтра (в секундах)
void saveFilterCleaningPeriod(uint32_t intervalSeconds);

/// Загрузка часового пояса из памяти
void loadTimeZoneSetting();

/// Сохраняет часовой пояс в память
void saveTimeZoneSetting();

/// Сохранение timestamp последней промывки фильтра
void saveBackwashTimestamp();

/// Восстановление отсчёта периода промывки после инициализации RTC
void restoreBackwashTimer();

// ============ ПЕРИОД ПРОМЫВКИ ФИЛЬТРА (wall-clock по RTC) ============
//
// Единый источник истины для отсчёта периода промывки — отметка времени
// последней промывки (lastBackwashTimestamp, unix-время RTC). Это делает
// таймер устойчивым к перезагрузкам и не зависит от millis()/uptime.

/// Количество секунд, прошедших с последней промывки фильтра (по RTC).
/// Fallback на uptime, если RTC недоступен.
uint32_t getFilterPeriodElapsedSeconds();

/// Оставшееся время до следующей промывки фильтра, секунды.
/// 0 — если период не задан или промывка уже требуется.
uint32_t getFilterPeriodRemainingSeconds();

/// true, если период промывки истёк (фильтр пора промыть).
bool isFilterPeriodExpired();

/// Сдвигает опорную отметку периода промывки на заданную дельту (секунды).
/// Вызывать при ЛЮБОМ изменении времени RTC (NTP, смена часового пояса,
/// ручная установка даты/времени), чтобы отсчёт периода промывки не «прыгал».
void adjustBackwashTimestamp(int64_t deltaSeconds);

/// Сдвигает отметку последней промывки при смене часового пояса,
/// чтобы отсчёт периода не «прыгал» (delta = newOffset - oldOffset, часы).
void adjustBackwashTimestampForTimezone(int8_t deltaHours);

/// Отмечает фильтр промытым «сейчас»: сбрасывает отсчёт периода на текущее
/// RTC-время и снимает признак «пора мыть». Вызывается при ручной промывке.
void markFilterWashedNow();

/// Сброс всех настроек к умолчаниям
void resetAllSettings();

// ============ СОХРАНЕНИЕ СОСТОЯНИЯ РАБОТЫ ============

/// Результат восстановления незавершённого цикла после перезагрузки
enum RuntimeRestoreResult {
  RT_RESTORE_NONE = 0,   ///< Чекпоинта нет (первый запуск / цикл не запускался)
  RT_RESTORE_OK = 1,     ///< Чекпоинт прочитан и применён к systemContext/flags
  RT_RESTORE_INVALID = 2 ///< Чекпоинт повреждён или несовместим — требуется безопасный старт
};

/// Сохранение чекпоинта незавершённого цикла (force=true — записать немедленно)
void saveRuntimeState(bool force = true);

/// Загрузка чекпоинта. Выходы (реле) НЕ применяются — это делает applyRestoredState()
RuntimeRestoreResult loadRuntimeState();

/// Количество восстановлений режима после сбоев питания (накопительно)
uint32_t getRuntimeRestoreCount();

/// Unix-время последнего восстановления (0, если RTC недоступен)
uint32_t getRuntimeLastRestoreTs();

/// Состояние, восстановленное из чекпоинта при последнем старте
SystemState getRuntimeRestoredState();

// ============ СТАТИСТИКА WATCHDOG ============

/// Сохранение статистики WDT в Preferences
void saveWDTStats();

/// Загрузка статистики WDT из Preferences
void loadWDTStats();

#endif // PREFS_H