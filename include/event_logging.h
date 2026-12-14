/**
 * @file event_logging.h
 * @brief Интерфейс логирования событий системы
 */

#ifndef EVENT_LOGGING_H
#define EVENT_LOGGING_H

#include "config.h"
#include "structures.h"

// event source encoded in `additionalInfo` when helpful
enum LogSource : uint16_t {
    SRC_NONE = 0,
    SRC_WEB  = 1,
    SRC_MQTT = 2,
    SRC_BUTTON = 3,
    SRC_SYSTEM = 4
};

// ============ КАТЕГОРИИ (ГРУППЫ) СОБЫТИЙ ============
/// Группы событий для маркировки журнала и удобной навигации персонала.
/// Тег группы выводится в начале описания события, например: [NET] [I] Wi-Fi connected
enum EventCategory : uint8_t {
    CAT_AUTOMATION = 0,  ///< [AUTO] Автоматика (технологический процесс обработки воды)
    CAT_NETWORK    = 1,  ///< [NET]  Сеть и связь (Wi-Fi, MQTT, NTP)
    CAT_SYSTEM     = 2,  ///< [SYS]  Системные события (старт, настройки, сервис)
    CAT_ALARM      = 3   ///< [ALRM] Аварии и ошибки
};

/// Возвращает группу события по его типу
EventCategory getEventCategory(uint8_t eventType);

/// Возвращает текстовый тег группы (например, "[AUTO]")
const char* getEventCategoryTag(uint8_t eventType);

/// Возвращает читаемое имя группы (например, "Automation")
const char* getEventCategoryName(uint8_t eventType);

// ============ ИНИЦИАЛИЗАЦИЯ ФАЙЛОВОЙ СИСТЕМЫ ============

/// Migrate any existing binary-format event log to the new text format.
/// Called automatically during initialization but can be invoked manually.
void migrateOldBinaryLog();

/// Инициализация подсистемы журнала: создаёт мьютекс ОЗУ-буфера и согласует
/// номер активного файла журнала с NVS/каталогом SD. Вызывать из setup()
/// после initSD() и перед loadEventLogs().
void initEventLogging();

/// Возвращает путь к активному файлу журнала (например, "/logs/log-0001.txt").
/// Пустая строка, если журнал на SD недоступен.
String getActiveLogFilePath();

/// Принудительная ротация журнала: текущий активный файл становится архивом,
/// создаётся новый с инкрементированным номером. Возвращает true при успехе.
bool rotateEventLogFile();

// ============ ЛОГИРОВАНИЕ СОБЫТИЙ ============

/// Сохранение события в журнал (с двумя параметрами)
void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param);

/// Сохранение события в журнал (с тремя параметрами)
// `additionalInfo` is a free 16‑bit field; most callers use it to store
// an extra parameter, and manual‑operation/events may encode a LogSource
// value there as well.
void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param, uint16_t additionalInfo);

/// Монотонная версия журнала — инкрементируется при каждом новом событии.
/// Веб-сервер читает её для push-уведомления WebSocket-клиентов о новых логах.
uint32_t getLogVersion();

/// Обновляет RAM-кэш маски фильтра логов. Вызывать из главного цикла; внутри
/// троттлинг до 1 раза в секунду. Убирает чтение Preferences из сетевых задач.
void refreshLogFilterCache();

/// Экспорт событий в удобочитаемом текстовом формате
String exportEventsAsText();

/// Стримит события напрямую в Print-интерфейс (AsyncResponseStream)
/// без создания промежуточной String. Предотвращает ошибку 500 при нехватке кучи.
void streamEventsAsText(Print& output);

/// Поточный генератор текста журнала для chunked-ответов веб-сервера.
/// Формирует строки по мере отправки и НЕ держит весь ответ в ОЗУ —
/// устраняет перегрузку/перезагрузку устройства при просмотре логов.
class EventLogTextStreamer {
public:
  explicit EventLogTextStreamer(int maxEvents = 100);

  /// Заполняет буфер следующей порцией текста. Возвращает число записанных
  /// байт; 0 — данные закончились (конец ответа).
  size_t fill(uint8_t* buffer, size_t maxLen);

private:
  void initIfNeeded();

  int maxEvents_;
  int total_;
  int start_;
  int next_;
  bool initialized_;
  bool wroteAny_;
  char line_[EVENT_LOG_LINE_LEN];
  int lineLen_;
  int linePos_;
};

/// Поворот/архивация логов (events.log -> events.log.bak) и создание нового пустого журнала

/// Удаляет события старше указанного возраста (секунды) из памяти и диска
void pruneEventLogs(uint32_t maxAgeSeconds);

/// Загрузка журнала событий
void loadEventLogs();

/// Сохранение журнала в Preferences
void saveEventLogs();

/// Получение количества событий
int getEventCount();

/// Копирует событие по индексу (0=oldest, N-1=newest) в out.
/// Возвращает false, если индекс вне диапазона. Копия по значению (не указатель)
/// безопасна при параллельной записи saveEventLog из другой задачи.
bool getEventByIndexSimple(int index, EventLog& out);

/// Сравнение двух событий по времени
int compareEvents(EventLog* event1, EventLog* event2);

// ============ ОПИСАНИЯ СОБЫТИЙ ============

/// Получить краткое описание события
void getEventTypeShort(LogLevel level, uint8_t eventType, uint16_t param, char* buffer, uint8_t size);

/// Получить развернутое описание события
void getEventTypeLong(LogLevel level, uint8_t eventType, uint16_t param, char* buffer, uint8_t size);

/// Описание типа события
void getEventTypeDescription(uint8_t eventType, char* buffer, uint8_t size);

/// Описание состояния системы
void getStateDescription(uint8_t state, char* buffer, uint8_t size);

/// Описание типа настройки
void getSettingDescription(uint8_t settingType, char* buffer, uint8_t size);

/// Описание ручной операции
void getManualOperationDescription(uint8_t operation, char* buffer, uint8_t size);

/// Получить строку описания события
const char* getEventText(uint16_t eventCode);

// ============ ПРОСМОТР СОБЫТИЙ ============

/// Отображение списка событий
void displayEventList(int currentIndex, int totalEvents);

/// Отображение деталей события
void displayEventDetails(int eventIndex, int totalEvents);

/// Браузер журнала событий
void eventLogBrowser(int totalEvents);

/// Очистка старых событий (старше 90 дней)
void cleanOldLogs();

/// Проверка и очистка старых логов (вызывается периодически)
void checkAndCleanOldLogs();

/// Получает время последнего события указанного типа и параметра
/// Возвращает true если найдено, заполняет hour и minute
bool getLastEventTime(uint8_t eventType, uint16_t param, uint8_t &hour, uint8_t &minute);

/// Очистка всех событий
void clearEventLogs();

/// Удаляет старые события (старше N секунд)
void deleteOldEventLogs(uint32_t maxAgeSeconds);


/// Экспортирует файлы журнала из SPIFFS на карту SD (если доступна).
/// Возвращает true при успешном копировании.
bool exportLogsToSD();

/// Сбрасывает буферизованные строки журнала на SD-карту.
/// force=false — только если буфер заполнен или истёк интервал (для loop());
/// force=true  — немедленно (перед экспортом/очисткой/выключением).
void flushEventLogsToSD(bool force = false);

#endif // EVENT_LOGGING_H
