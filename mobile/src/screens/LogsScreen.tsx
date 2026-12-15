/**
 * @file LogsScreen.tsx
 * @brief Экран логов устройства — v5.0 (фильтры по группам событий + цветные теги)
 *
 * Изменения относительно v4.0:
 * - Добавлена панель фильтров по группам событий (Автоматика/Сеть/Системные/Аварии)
 *   по образцу веб-интерфейса (data/index.html, .logFilterChk / renderLogs)
 * - Группа строки определяется по тегу [AUTO]/[NET]/[SYS]/[ALRM] (без тега → SYS)
 * - Добавлена цветная подсветка группового тега в каждой строке
 * - Фильтрация применяется и к потоковым событиям (onSingleEvent)
 *
 * Ключевые особенности v4.0 (сохранены):
 * - Только MQTT-источник логов
 * - FlatList вместо ScrollView (производительность)
 * - Авто-скролл к новым строкам + кнопка "↓ Вниз"
 *
 * @see data/index.html (функции logGroupOf/renderLogs)
 * @see plans/logs_complete_rewrite_v3_plan.md
 */

import React, { memo, useCallback, useEffect, useLayoutEffect, useRef, useState } from 'react';
import { View, FlatList, Text, StyleSheet, Linking, Alert, TouchableOpacity } from 'react-native';
import { Card, Title, Button, ActivityIndicator, Chip } from 'react-native-paper';
import MqttService from '../services/mqttService';
import { useAppContext } from '../context/AppContext';

/** Группы событий журнала (совпадают с тегами прошивки и веб-интерфейсом). */
type LogGroup = 'AUTO' | 'NET' | 'SYS' | 'ALRM';

/**
 * Описание групп для панели фильтров.
 * Цвета соответствуют палитре веб-интерфейса (data/index.html: .tag-auto/.tag-net/
 * .tag-sys/.tag-alrm), но взяты в более тёмном варианте для читаемости
 * на светлом фоне мобильной темы.
 */
const LOG_GROUPS: { key: LogGroup; label: string; color: string }[] = [
  { key: 'AUTO', label: 'Автоматика', color: '#0284c7' }, // web: #38bdf8
  { key: 'NET', label: 'Сеть', color: '#059669' },        // web: #34d399
  { key: 'SYS', label: 'Системные', color: '#64748b' },   // web: #cbd5e1
  { key: 'ALRM', label: 'Аварии', color: '#dc2626' },     // web: #f87171
];

/** Быстрый доступ к цвету группы по её ключу. */
const GROUP_COLORS: Record<LogGroup, string> = {
  AUTO: '#0284c7',
  NET: '#059669',
  SYS: '#64748b',
  ALRM: '#dc2626',
};

/** Регулярное выражение для поиска группового тега в строке журнала. */
const TAG_RE = /\[(AUTO|NET|SYS|ALRM)\]/;

/**
 * Определяет группу строки журнала по тегу [AUTO]/[NET]/[SYS]/[ALRM].
 * Без тега → SYS (как в веб-интерфейсе: logGroupOf).
 */
function logGroupOf(line: string): LogGroup {
  if (line.indexOf('[AUTO]') !== -1) return 'AUTO';
  if (line.indexOf('[NET]') !== -1) return 'NET';
  if (line.indexOf('[ALRM]') !== -1) return 'ALRM';
  return 'SYS';
}

/**
 * Строка журнала с цветной подсветкой группового тега.
 * Тег выделяется отдельным вложенным <Text> с цветом группы.
 */
const LogLine = memo(function LogLine({ text }: { text: string }) {
  const m = TAG_RE.exec(text);
  if (!m) {
    return <Text style={styles.logText} selectable>{text}</Text>;
  }
  const tag = m[0]; // например "[NET]"
  const group = m[1] as LogGroup;
  const before = text.slice(0, m.index);
  const after = text.slice(m.index + tag.length);
  return (
    <Text style={styles.logText} selectable>
      {before}
      <Text style={[styles.tag, { color: GROUP_COLORS[group] }]}>{tag}</Text>
      {after}
    </Text>
  );
});

export default function LogsScreen() {
  // --- Состояния ---
  const [renderVersion, setRenderVersion] = useState(0);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const [mqttConnected, setMqttConnected] = useState(false);
  const [showScrollDown, setShowScrollDown] = useState(false);
  // Активные группы событий (все включены по умолчанию — как в веб-интерфейсе)
  const [enabledGroups, setEnabledGroups] = useState<Record<LogGroup, boolean>>({
    AUTO: true,
    NET: true,
    SYS: true,
    ALRM: true,
  });

  // --- Refs ---
  const flatListRef = useRef<FlatList>(null);
  const logLinesRef = useRef<string[]>([]);
  const isNearBottomRef = useRef(true);
  const { deviceIp } = useAppContext();

  // --- Подписки при монтировании ---
  useEffect(() => {
    logLinesRef.current = [];
    setRenderVersion(0);
    setLoading(true);
    setError(null);
    setShowScrollDown(false);
    isNearBottomRef.current = true;

    let destroyed = false;

    const unsubLogs = MqttService.onLogs((logsText: string) => {
      if (destroyed) return;

      const trimmed = logsText.trim();
      if (trimmed === '(no events)' || trimmed === '(no events)\n') {
        logLinesRef.current = [
          '(нет событий) — устройство не зафиксировало событий с момента запуска',
        ];
      } else {
        logLinesRef.current = logsText.split('\n').filter((line) => line.length > 0);
      }

      setError(null);
      setLoading(false);
      setRenderVersion((v) => v + 1);
    });

    const unsubEvent = MqttService.onSingleEvent((event) => {
      if (destroyed) return;
      const line = `${event.ts} - ${event.desc}`;
      logLinesRef.current.push(line);
      setRenderVersion((v) => v + 1);
    });

    const unsubConn = MqttService.onConnectionChange((connected: boolean) => {
      if (destroyed) return;
      setMqttConnected(connected);
      if (connected) {
        MqttService.publish('getlogs', '1');
      }
    });

    if (MqttService.connected) {
      setMqttConnected(true);
      MqttService.publish('getlogs', '1');
    }

    return () => {
      destroyed = true;
      unsubLogs();
      unsubEvent();
      unsubConn();
    };
  }, []);

  // --- Авто-скролл ---
  useLayoutEffect(() => {
    if (logLinesRef.current.length > 0 && isNearBottomRef.current) {
      const timer = setTimeout(() => {
        flatListRef.current?.scrollToEnd({ animated: true });
      }, 50);
      return () => clearTimeout(timer);
    }
  }, [renderVersion]);

  // --- Обработчик скролла ---
  const handleScroll = useCallback((e: any) => {
    const { contentOffset, contentSize, layoutMeasurement } = e.nativeEvent;
    const isNearBottom =
      contentOffset.y + layoutMeasurement.height >= contentSize.height - 60;
    isNearBottomRef.current = isNearBottom;
    setShowScrollDown(!isNearBottom);
  }, []);

  // --- Скролл вниз по кнопке ---
  const scrollToBottom = useCallback(() => {
    isNearBottomRef.current = true;
    setShowScrollDown(false);
    flatListRef.current?.scrollToEnd({ animated: true });
  }, []);

  // --- Переключение фильтра группы ---
  const toggleGroup = useCallback((group: LogGroup) => {
    setEnabledGroups((prev) => ({ ...prev, [group]: !prev[group] }));
  }, []);

  // --- Открыть веб-интерфейс ---
  const openWebInterface = useCallback(() => {
    if (!deviceIp) {
      Alert.alert(
        'IP не известен',
        'IP устройства пока не получен. Дождитесь телеметрии на главном экране.'
      );
      return;
    }
    Linking.openURL(`http://${deviceIp}/`).catch(() => {
      Alert.alert('Ошибка', 'Не удалось открыть браузер');
    });
  }, [deviceIp]);

  // --- Обновить логи ---
  const handleRefresh = useCallback(() => {
    setLoading(true);
    setError(null);
    logLinesRef.current = [];
    setRenderVersion((v) => v + 1);
    isNearBottomRef.current = true;

    if (MqttService.connected) {
      MqttService.publish('getlogs', '1');
    } else {
      setError('MQTT не подключён. Проверьте настройки подключения.');
      setLoading(false);
    }
  }, []);

  // --- Рендер строки лога (с цветной подсветкой тега) ---
  const renderLogItem = useCallback(
    ({ item }: { item: string }) => <LogLine text={item} />,
    []
  );

  const keyExtractor = useCallback((item: string, index: number) => `${index}-${item.length}`, []);

  // --- Фильтрация списка по активным группам ---
  // Вычисляется на каждом рендере (renderVersion меняется при приходе данных,
  // enabledGroups — при переключении фильтров).
  const allLines = logLinesRef.current;
  const visibleLines = allLines.filter((line) => enabledGroups[logGroupOf(line)]);
  const totalCount = allLines.length;
  const visibleCount = visibleLines.length;

  return (
    <View style={styles.container}>
      {/* Верхняя карточка с информацией */}
      <Card style={styles.headerCard}>
        <Card.Content>
          <Title>Логи устройства</Title>
          {deviceIp && (
            <Chip icon="wifi" style={styles.chip}>
              IP устройства: {deviceIp}
            </Chip>
          )}
          <Chip
            icon={mqttConnected ? 'check-circle' : 'alert'}
            style={[
              styles.chip,
              mqttConnected ? styles.chipConnected : styles.chipDisconnected,
            ]}
          >
            {mqttConnected ? 'MQTT подключён' : 'MQTT не подключён'}
          </Chip>
          <Button
            mode="contained"
            onPress={openWebInterface}
            style={styles.button}
            icon="open-in-new"
            disabled={!deviceIp}
          >
            Открыть веб-интерфейс
          </Button>
        </Card.Content>
      </Card>

      {/* Индикатор загрузки */}
      {loading && (
        <View style={styles.loadingContainer}>
          <ActivityIndicator size="large" />
          <Text style={styles.loadingText}>
            {mqttConnected ? 'Загрузка логов...' : 'Подключение к MQTT...'}
          </Text>
        </View>
      )}

      {/* Ошибка */}
      {error && (
        <Card style={[styles.card, styles.errorCard]}>
          <Card.Content>
            <Text style={styles.errorText}>{error}</Text>
            <Button
              mode="contained"
              onPress={handleRefresh}
              style={styles.retryButton}
              icon="refresh"
            >
              Повторить
            </Button>
          </Card.Content>
        </Card>
      )}

      {/* Список логов — FlatList для производительности */}
      {!loading && !error && (
        <View style={styles.logContainer}>
          {/* Панель фильтров по группам событий (как в веб-интерфейсе) */}
          <View style={styles.filterRow}>
            {LOG_GROUPS.map((g) => {
              const active = enabledGroups[g.key];
              return (
                <Chip
                  key={g.key}
                  selected={active}
                  showSelectedCheck={false}
                  onPress={() => toggleGroup(g.key)}
                  style={[
                    styles.filterChip,
                    active && {
                      backgroundColor: `${g.color}22`,
                      borderColor: g.color,
                    },
                  ]}
                  textStyle={[
                    styles.filterChipText,
                    { color: active ? g.color : '#9e9e9e' },
                  ]}
                >
                  {g.label}
                </Chip>
              );
            })}
          </View>

          <View style={styles.logHeader}>
            <Title>События</Title>
            <Text style={styles.logLineCount}>
              {visibleCount === totalCount
                ? `${totalCount} строк`
                : `${visibleCount} из ${totalCount} строк`}
            </Text>
          </View>
          <FlatList
            ref={flatListRef}
            data={visibleLines}
            keyExtractor={keyExtractor}
            renderItem={renderLogItem}
            style={styles.logScroll}
            initialNumToRender={100}
            maxToRenderPerBatch={50}
            windowSize={5}
            onScroll={handleScroll}
            scrollEventThrottle={100}
            ListEmptyComponent={
              <Text style={styles.emptyText}>Нет событий по выбранным фильтрам</Text>
            }
          />

          {/* Плавающая кнопка "↓ Вниз" */}
          {showScrollDown && (
            <TouchableOpacity
              style={styles.scrollDownButton}
              onPress={scrollToBottom}
              activeOpacity={0.7}
            >
              <Text style={styles.scrollDownText}>↓ Вниз</Text>
            </TouchableOpacity>
          )}

          <Button
            mode="outlined"
            onPress={handleRefresh}
            icon="refresh"
            style={styles.refreshButton}
          >
            Обновить
          </Button>
        </View>
      )}
    </View>
  );
}

const styles = StyleSheet.create({
  container: { flex: 1, backgroundColor: '#f5f5f5' },
  headerCard: { margin: 16 },
  card: { margin: 16 },
  errorCard: { backgroundColor: '#ffebee' },
  chip: { marginVertical: 4 },
  chipConnected: { backgroundColor: '#e8f5e9' },
  chipDisconnected: { backgroundColor: '#ffebee' },
  button: { marginVertical: 8 },
  retryButton: { marginTop: 12 },
  loadingContainer: { alignItems: 'center', padding: 32 },
  loadingText: { marginTop: 12, color: '#666' },
  // Панель фильтров
  filterRow: {
    flexDirection: 'row',
    flexWrap: 'wrap',
    marginBottom: 8,
  },
  filterChip: {
    marginRight: 6,
    marginBottom: 6,
    backgroundColor: '#f0f0f0',
    borderWidth: 1,
    borderColor: '#e0e0e0',
  },
  filterChipText: {
    fontSize: 12,
    fontWeight: '600',
  },
  logHeader: {
    flexDirection: 'row',
    justifyContent: 'space-between',
    alignItems: 'center',
    marginBottom: 8,
  },
  logLineCount: { color: '#666', fontSize: 14 },
  logContainer: {
    flex: 1,
    marginHorizontal: 16,
    marginBottom: 16,
    backgroundColor: '#fff',
    borderRadius: 8,
    elevation: 2,
    padding: 16,
  },
  logScroll: { flex: 1 },
  logText: {
    fontFamily: 'monospace',
    fontSize: 12,
    lineHeight: 18,
    color: '#333',
  },
  // Цветной групповой тег [AUTO]/[NET]/[SYS]/[ALRM]
  tag: {
    fontWeight: '700',
  },
  emptyText: {
    color: '#9e9e9e',
    fontSize: 13,
    textAlign: 'center',
    marginTop: 16,
  },
  errorText: { color: '#c62828', fontSize: 14, lineHeight: 20 },
  refreshButton: { marginTop: 8 },
  scrollDownButton: {
    position: 'absolute',
    bottom: 60,
    right: 16,
    backgroundColor: '#2196F3',
    paddingHorizontal: 16,
    paddingVertical: 8,
    borderRadius: 20,
    elevation: 4,
    shadowColor: '#000',
    shadowOffset: { width: 0, height: 2 },
    shadowOpacity: 0.3,
    shadowRadius: 4,
  },
  scrollDownText: {
    color: '#fff',
    fontSize: 14,
    fontWeight: 'bold',
  },
});
