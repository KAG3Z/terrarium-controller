/* ============================================================================
 *  mqtt_ha.ino — интеграция с Home Assistant через MQTT Discovery
 * ----------------------------------------------------------------------------
 *  Контроллер сам рассказывает Home Assistant о себе: публикует конфигурации
 *  в homeassistant/<component>/<device>/<entity>/config с retain, и HA создаёт
 *  ОДНО устройство со всеми сущностями. Прописывать что-либо в
 *  configuration.yaml не нужно.
 *
 *  Все показания уходят ОДНИМ json-сообщением в <base>/state, а каждая
 *  сущность достаёт своё поле через value_template. Так вместо двух десятков
 *  топиков держим один — меньше трафика, меньше кода, атомарная картина
 *  состояния.
 *
 *  Доступность сделана через LWT: брокер сам опубликует "offline" в
 *  <base>/status, если контроллер пропадёт, и устройство в HA станет
 *  недоступным без таймаутов на стороне интеграции.
 *
 *  Этот файл лежит в папке скетча и компилируется вместе с основным —
 *  глобальные переменные и настройки (S, staOk, relayGet, ...) объявлены
 *  в wifiController_v5.ino, который идёт первым.
 * ========================================================================== */

#include <PubSubClient.h>

WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);

String mqttDevId;        // terr_<mac>
String mqttBase;         // terrarium/<id>
String mqttTopState;     // <base>/state
String mqttTopAvail;     // <base>/status
String mqttTopCmd;       // <base>/cmd/

bool mqttDiscoverySent = false;
unsigned long mqttLastTry = 0;
unsigned long mqttLastState = 0;
// Момент последней подписки. PubSubClient не отдаёт в колбэк флаг retained,
// поэтому отличить «человек нажал в HA» от «брокер переиграл залипшее
// retained-сообщение» можно только по времени: retained прилетают сразу после
// subscribe. Всё, что пришло в первые секунды после подключения, помечаем как
// подозрительное — это и есть главный инструмент для разбора «переключилось само».
unsigned long mqttSubscribedMs = 0;
const unsigned long MQTT_RETAINED_WINDOW_MS = 3000;
// Сколько команд прилетело в это окно с момента загрузки — счётчик виден в HA.
uint16_t mqttRetainedSuspects = 0;
uint8_t mqttFails = 0;

const unsigned long MQTT_STATE_EVERY_MS = 15000;   // регулярная отправка показаний
const unsigned long MQTT_RETRY_MIN_MS   = 5000;
const unsigned long MQTT_RETRY_MAX_MS   = 60000;

// Идентификаторы строим от MAC — они стабильны между перепрошивками,
// поэтому HA не плодит дубликаты устройств.
void mqttInitIds() {
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  mac.toLowerCase();
  mqttDevId    = "terr_" + mac;
  mqttBase     = "terrarium/" + mqttDevId;
  mqttTopState = mqttBase + "/state";
  mqttTopAvail = mqttBase + "/status";
  mqttTopCmd   = mqttBase + "/cmd/";
}

// Блок device повторяется в каждом конфиге — именно он склеивает все
// сущности в одно устройство в реестре Home Assistant.
String mqttDeviceBlock() {
  String d = "\"device\":{\"identifiers\":[\"" + mqttDevId + "\"]";
  d += ",\"name\":\"Terrarium Controller\"";
  d += ",\"model\":\"ESP32-S3 Terrarium\"";
  d += ",\"manufacturer\":\"DIY\"";
  d += ",\"sw_version\":\"" + jsonEscape(String(FW_VERSION)) + "\"";
  // Ссылка на веб-интерфейс контроллера прямо с карточки устройства в HA.
  if (staOk) d += ",\"configuration_url\":\"http://" + ipStr() + "\"";
  d += "}";
  return d;
}

// Публикует один discovery-конфиг. retain=true обязателен: иначе после
// рестарта HA устройство исчезнет до следующей переотправки.
bool mqttPubConfig(const char* component, const char* objId, const String& body) {
  String topic = "homeassistant/" + String(component) + "/" + mqttDevId + "/" +
                 String(objId) + "/config";
  String payload = "{" + body;
  payload += ",\"availability_topic\":\"" + mqttTopAvail + "\"";
  payload += ",\"unique_id\":\"" + mqttDevId + "_" + String(objId) + "\"";
  payload += "," + mqttDeviceBlock() + "}";
  bool ok = mqtt.publish(topic.c_str(), payload.c_str(), true);
  if (!ok) DBG("[MQTT] config %s FAILED (len=%u)", objId, (unsigned)payload.length());
  // Конфигов теперь больше сорока: отдаём их пачкой, но с паузой — иначе
  // TCP-буфер переполняется и часть сущностей до брокера не доезжает.
  delay(3);
  yield();
  return ok;
}

// Числовой или текстовый датчик, читающий одно поле из общего json.
void mqttCfgSensor(const char* objId, const char* name, const char* field,
                   const char* unit, const char* devClass, const char* icon,
                   bool diagnostic) {
  String b = "\"name\":\"" + String(name) + "\"";
  b += ",\"state_topic\":\"" + mqttTopState + "\"";
  b += ",\"value_template\":\"{{ value_json." + String(field) + " }}\"";
  if (unit && unit[0]) b += ",\"unit_of_measurement\":\"" + String(unit) + "\"";
  if (devClass && devClass[0]) {
    b += ",\"device_class\":\"" + String(devClass) + "\"";
    b += ",\"state_class\":\"measurement\"";
  }
  if (icon && icon[0]) b += ",\"icon\":\"" + String(icon) + "\"";
  if (diagnostic)      b += ",\"entity_category\":\"diagnostic\"";
  mqttPubConfig("sensor", objId, b);
}

// Бинарный датчик: 1/0 в json превращаем в ON/OFF.
void mqttCfgBinary(const char* objId, const char* name, const char* field,
                   const char* devClass, const char* icon) {
  String b = "\"name\":\"" + String(name) + "\"";
  b += ",\"state_topic\":\"" + mqttTopState + "\"";
  b += ",\"value_template\":\"{{ 'ON' if value_json." + String(field) + " else 'OFF' }}\"";
  b += ",\"payload_on\":\"ON\",\"payload_off\":\"OFF\"";
  if (devClass && devClass[0]) b += ",\"device_class\":\"" + String(devClass) + "\"";
  if (icon && icon[0])         b += ",\"icon\":\"" + String(icon) + "\"";
  mqttPubConfig("binary_sensor", objId, b);
}

// Режим реле: AUTO / OFF / ON. Отдельная сущность от факта включения —
// это разные вещи: режим задаёт человек, факт считает логика контроллера.
void mqttCfgModeSelect(const char* objId, const char* name, const char* field,
                       const char* cmd, const char* icon) {
  String b = "\"name\":\"" + String(name) + "\"";
  b += ",\"state_topic\":\"" + mqttTopState + "\"";
  b += ",\"value_template\":\"{{ {0:'AUTO',1:'OFF',2:'ON'}[value_json." +
       String(field) + "] }}\"";
  b += ",\"command_topic\":\"" + mqttTopCmd + String(cmd) + "\"";
  b += ",\"options\":[\"AUTO\",\"OFF\",\"ON\"]";
  if (icon && icon[0]) b += ",\"icon\":\"" + String(icon) + "\"";
  mqttPubConfig("select", objId, b);
}

void mqttCfgButton(const char* objId, const char* name, const char* cmd,
                   const char* devClass, const char* icon) {
  String b = "\"name\":\"" + String(name) + "\"";
  b += ",\"command_topic\":\"" + mqttTopCmd + String(cmd) + "\"";
  b += ",\"payload_press\":\"PRESS\"";
  if (devClass && devClass[0]) b += ",\"device_class\":\"" + String(devClass) + "\"";
  if (icon && icon[0])         b += ",\"icon\":\"" + String(icon) + "\"";
  b += ",\"entity_category\":\"config\"";
  mqttPubConfig("button", objId, b);
}

// Числовая уставка (пороги температуры, гистерезис).
// ВАЖНО: device_class="temperature" здесь намеренно НЕ задаётся. С ним Home
// Assistant пересчитывает значение в единицы своей системы измерения, и при
// имперских настройках пороги уезжают в Фаренгейты. Без device_class HA
// показывает число как есть и просто подписывает "°C" — предсказуемо.
void mqttCfgNumber(const char* objId, const char* name, const char* field,
                   const char* cmd, float mn, float mx, float step,
                   const char* unit, const char* icon) {
  String b = "\"name\":\"" + String(name) + "\"";
  b += ",\"state_topic\":\"" + mqttTopState + "\"";
  b += ",\"value_template\":\"{{ value_json." + String(field) + " }}\"";
  b += ",\"command_topic\":\"" + mqttTopCmd + String(cmd) + "\"";
  b += ",\"min\":" + String(mn, 1) + ",\"max\":" + String(mx, 1);
  b += ",\"step\":" + String(step, 1);
  b += ",\"mode\":\"box\"";
  if (unit && unit[0]) b += ",\"unit_of_measurement\":\"" + String(unit) + "\"";
  if (icon && icon[0]) b += ",\"icon\":\"" + String(icon) + "\"";
  b += ",\"entity_category\":\"config\"";
  mqttPubConfig("number", objId, b);
}

// Время расписания "HH:MM". В MQTT-интеграции HA нет платформы time, поэтому
// берём text с pattern: HA не даст ввести ерунду прямо в карточке, а
// контроллер всё равно перепроверяет значение через parseHM.
void mqttCfgTime(const char* objId, const char* name, const char* field,
                 const char* cmd, const char* icon) {
  String b = "\"name\":\"" + String(name) + "\"";
  b += ",\"state_topic\":\"" + mqttTopState + "\"";
  b += ",\"value_template\":\"{{ value_json." + String(field) + " }}\"";
  b += ",\"command_topic\":\"" + mqttTopCmd + String(cmd) + "\"";
  b += ",\"min\":5,\"max\":5";
  b += ",\"pattern\":\"^([01][0-9]|2[0-3]):[0-5][0-9]$\"";
  if (icon && icon[0]) b += ",\"icon\":\"" + String(icon) + "\"";
  b += ",\"entity_category\":\"config\"";
  mqttPubConfig("text", objId, b);
}

// Кондиционер отдаём полноценным термостатом: HA покажет карточку climate
// с режимом, уставкой, скоростью вентилятора и текущей температурой.
// Наш ac_manual (0=AUTO по логике контроллера, 1=OFF, 2=ON) ложится на
// hvac-режимы auto / off / cool.
void mqttCfgClimate() {
  String b = "\"name\":\"Кондиционер\"";
  b += ",\"modes\":[\"off\",\"cool\",\"auto\"]";
  b += ",\"mode_state_topic\":\"" + mqttTopState + "\"";
  b += ",\"mode_state_template\":\"{{ {0:'auto',1:'off',2:'cool'}[value_json.acm] }}\"";
  b += ",\"mode_command_topic\":\"" + mqttTopCmd + "ac_mode\"";
  b += ",\"temperature_state_topic\":\"" + mqttTopState + "\"";
  b += ",\"temperature_state_template\":\"{{ value_json.act }}\"";
  b += ",\"temperature_command_topic\":\"" + mqttTopCmd + "ac_temp\"";
  b += ",\"current_temperature_topic\":\"" + mqttTopState + "\"";
  b += ",\"current_temperature_template\":\"{{ value_json.t1 }}\"";
  b += ",\"fan_modes\":[\"low\",\"medium\",\"high\"]";
  b += ",\"fan_mode_state_topic\":\"" + mqttTopState + "\"";
  b += ",\"fan_mode_state_template\":\"{{ {1:'low',2:'medium',3:'high'}[value_json.acf] }}\"";
  b += ",\"fan_mode_command_topic\":\"" + mqttTopCmd + "ac_fan\"";
  // hvac_action — что кондиционер делает прямо сейчас, по нашему учёту.
  b += ",\"action_topic\":\"" + mqttTopState + "\"";
  b += ",\"action_template\":\"{{ 'cooling' if value_json.ac else ('off' if value_json.acm == 1 else 'idle') }}\"";
  // temperature_unit говорит HA, в каких единицах ПРИХОДЯТ наши значения.
  // Отображает HA всё равно в единицах своей системы измерения (Settings →
  // System → General → Unit system): при имперской настройке карточка будет в
  // °F, и это не лечится со стороны контроллера — в отличие от сенсоров, у
  // climate нет пер-энтити переопределения единиц. Приём команды при этом
  // устойчив к обеим единицам, см. обработчик ac_temp.
  b += ",\"min_temp\":16,\"max_temp\":30,\"temp_step\":1,\"temperature_unit\":\"C\"";
  mqttPubConfig("climate", "ac", b);
}

void mqttPublishDiscovery() {
  // --- Датчики среды ---
  mqttCfgSensor("t1", "T1 прогрев", "t1", "°C", "temperature", "", false);
  mqttCfgSensor("h1", "H1 прогрев", "h1", "%",       "humidity",    "", false);
  mqttCfgSensor("t2", "T2 тень",    "t2", "°C", "temperature", "", false);
  mqttCfgSensor("h2", "H2 тень",    "h2", "%",       "humidity",    "", false);

  // --- Диагностика (прячется в отдельный блок карточки устройства) ---
  mqttCfgSensor("rssi",   "Wi-Fi сигнал",      "rssi", "dBm", "signal_strength", "", true);
  mqttCfgSensor("uptime", "Время работы",      "up",   "s",   "duration",        "", true);
  mqttCfgSensor("ip",     "IP-адрес",          "ip",   "",    "", "mdi:ip-network",     true);
  mqttCfgSensor("proto",  "Протокол пульта",   "proto","",    "", "mdi:remote",         true);
  mqttCfgSensor("ctime",  "Время контроллера", "time", "",    "", "mdi:clock-outline",  true);
  // Кто последним переключил режим кондиционера: web /settings, web /ac,
  // telegram, serial, MQTT/HA. В истории HA сразу видно и источник, и время —
  // именно это отвечает на вопрос «почему режим вернулся в AUTO».
  mqttCfgSensor("ac_src", "AC · источник режима", "acsrc", "", "", "mdi:gesture-tap", true);

  // --- Диагностика: кто и когда менял ручной режим каждого реле ---
  // Нужно, чтобы «переключилось само» перестало быть загадкой: в HA видно
  // источник (telegram / web / MQTT/HA / serial) и давность последней смены.
  mqttCfgSensor("r1_src", "Свет R1 · источник режима",   "r1src", "", "", "mdi:gesture-tap", true);
  mqttCfgSensor("r2_src", "УФ R2 · источник режима",     "r2src", "", "", "mdi:gesture-tap", true);
  mqttCfgSensor("r3_src", "Обогрев R3 · источник режима","r3src", "", "", "mdi:gesture-tap", true);
  mqttCfgSensor("r4_src", "Реле R4 · источник режима",   "r4src", "", "", "mdi:gesture-tap", true);
  // Счётчик команд, прилетевших сразу после подписки, — индикатор залипших
  // retained-сообщений в брокере. В норме должен стоять на нуле.
  mqttCfgSensor("mqtt_retained", "MQTT · подозрение на retained", "mqret",
                "", "", "mdi:alert-decagram", true);

  // --- Фактическое состояние реле (только чтение) ---
  mqttCfgBinary("relay_light", "Свет R1",    "r1", "", "mdi:lightbulb");
  mqttCfgBinary("relay_uv",    "УФ R2",      "r2", "", "mdi:weather-sunny");
  mqttCfgBinary("relay_heat",  "Обогрев R3", "r3", "", "mdi:radiator");
  mqttCfgBinary("relay_r4",    "Реле R4",    "r4", "", "mdi:toggle-switch");
  mqttCfgBinary("ac_running",  "Кондиционер работает", "ac",  "running", "");
  mqttCfgBinary("daytime",     "Дневной период",       "day", "", "mdi:white-balance-sunny");
  // Проблемный датчик: кондиционер не реагирует на выключение ночью.
  // device_class=problem даёт в HA красный значок и удобен для автоматизаций.
  mqttCfgBinary("ac_stuck",    "AC не выключается",    "verify", "problem", "");

  // --- Управление режимами ---
  mqttCfgModeSelect("light_mode", "Свет R1 — режим",    "m1", "light_mode", "mdi:lightbulb-auto");
  mqttCfgModeSelect("uv_mode",    "УФ R2 — режим",      "m2", "uv_mode",    "mdi:weather-sunny-alert");
  mqttCfgModeSelect("heat_mode",  "Обогрев R3 — режим", "m3", "heat_mode",  "mdi:radiator-disabled");
  mqttCfgModeSelect("r4_mode",    "Реле R4 — режим",    "m4", "r4_mode",    "mdi:toggle-switch-off");

  mqttCfgClimate();

  // --- Пороги температуры ---
  // entity_category=config прячет их в блок «Настройка» карточки устройства,
  // чтобы основная часть карточки оставалась читаемой.
  mqttCfgNumber("t1_min_day",   "День · T1 мин",  "t1dmin", "t1_min_day",   5, 50, 0.5, "°C", "mdi:thermometer-low");
  mqttCfgNumber("t1_max_day",   "День · T1 макс", "t1dmax", "t1_max_day",   5, 50, 0.5, "°C", "mdi:thermometer-high");
  mqttCfgNumber("t2_min_day",   "День · T2 мин",  "t2dmin", "t2_min_day",   5, 50, 0.5, "°C", "mdi:thermometer-low");
  mqttCfgNumber("t2_max_day",   "День · T2 макс", "t2dmax", "t2_max_day",   5, 50, 0.5, "°C", "mdi:thermometer-high");
  mqttCfgNumber("t1_min_night", "Ночь · T1 мин",  "t1nmin", "t1_min_night", 5, 50, 0.5, "°C", "mdi:thermometer-low");
  mqttCfgNumber("t1_max_night", "Ночь · T1 макс", "t1nmax", "t1_max_night", 5, 50, 0.5, "°C", "mdi:thermometer-high");
  mqttCfgNumber("t2_min_night", "Ночь · T2 мин",  "t2nmin", "t2_min_night", 5, 50, 0.5, "°C", "mdi:thermometer-low");
  mqttCfgNumber("t2_max_night", "Ночь · T2 макс", "t2nmax", "t2_max_night", 5, 50, 0.5, "°C", "mdi:thermometer-high");
  mqttCfgNumber("heat_delta",   "Гистерезис обогрева", "hdelta", "heat_off_delta", 0, 10, 0.5, "°C", "mdi:delta");

  // --- Пороги кондиционера ---
  mqttCfgNumber("ac_on_day",    "AC · вкл (день)",  "acond",  "ac_on_day",    16, 45, 0.5, "°C", "mdi:snowflake-alert");
  mqttCfgNumber("ac_off_day",   "AC · выкл (день)", "acoffd", "ac_off_day",   16, 45, 0.5, "°C", "mdi:snowflake-off");
  mqttCfgNumber("ac_on_night",  "AC · вкл (ночь)",  "aconn",  "ac_on_night",  16, 45, 0.5, "°C", "mdi:snowflake-alert");
  mqttCfgNumber("ac_off_night", "AC · выкл (ночь)", "acoffn", "ac_off_night", 16, 45, 0.5, "°C", "mdi:snowflake-off");

  // --- Расписание ---
  mqttCfgTime("sched_day_on",  "Свет · включение",  "sday_on",  "day_on",  "mdi:weather-sunset-up");
  mqttCfgTime("sched_day_off", "Свет · выключение", "sday_off", "day_off", "mdi:weather-sunset-down");
  mqttCfgTime("sched_uv_on",   "УФ · включение",    "suv_on",   "uv_on",   "mdi:weather-sunset-up");
  mqttCfgTime("sched_uv_off",  "УФ · выключение",   "suv_off",  "uv_off",  "mdi:weather-sunset-down");
  mqttCfgTime("sched_ac_on",   "AC · начало окна",  "sac_on",   "ac_on",   "mdi:clock-start");
  mqttCfgTime("sched_ac_off",  "AC · конец окна",   "sac_off",  "ac_off",  "mdi:clock-end");

  mqttCfgButton("reboot", "Перезагрузить контроллер", "reboot", "restart", "");
  mqttCfgButton("ntp",    "Синхронизировать время",   "ntp",    "",        "mdi:clock-check");

  mqttDiscoverySent = true;
  DBG("[MQTT] discovery published");
}

// "HH:MM" для text-сущностей расписания.
String mqttHhmm(uint8_t h, uint8_t m) {
  char buf[8];
  snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)h, (unsigned)m);
  return String(buf);
}

String mqttStateJson() {
  int ch, cm;
  bool haveTime = getLocalHM(ch, cm);
  bool dayNow = haveTime ? isDayPeriod(ch, cm) : true;

  // Складываем пошагово (`+=` отдельной операцией на каждый кусок): смешивать
  // строковый литерал и String в одном выражении через `+` на разных ядрах
  // Arduino ведёт себя по-разному, здесь это лишний риск.
  String j = "{";

  // NaN отдаём как null — Home Assistant покажет "неизвестно", а не ноль.
  j += "\"t1\":";
  j += isnan(tHot)   ? String("null") : String(tHot, 1);
  j += ",\"h1\":";
  j += isnan(hHot)   ? String("null") : String(hHot, 0);
  j += ",\"t2\":";
  j += isnan(tShade) ? String("null") : String(tShade, 1);
  j += ",\"h2\":";
  j += isnan(hShade) ? String("null") : String(hShade, 0);

  j += ",\"rssi\":";   j += String(staOk ? WiFi.RSSI() : 0);
  j += ",\"up\":";     j += String(millis() / 1000UL);
  j += ",\"ip\":\"";   j += ipStr();                  j += "\"";

  j += ",\"r1\":";     j += relayGet(0) ? 1 : 0;
  j += ",\"r2\":";     j += relayGet(1) ? 1 : 0;
  j += ",\"r3\":";     j += relayGet(2) ? 1 : 0;
  j += ",\"r4\":";     j += relayGet(3) ? 1 : 0;

  j += ",\"m1\":";     j += S.manual[0];
  j += ",\"m2\":";     j += S.manual[1];
  j += ",\"m3\":";     j += S.manual[2];
  j += ",\"m4\":";     j += S.manual[3];

  j += ",\"ac\":";     j += ac_is_on ? 1 : 0;
  j += ",\"acm\":";    j += S.ac_manual;
  j += ",\"act\":";    j += String(S.ac_manual_temp, 0);
  j += ",\"acf\":";    j += S.ac_manual_speed;
  j += ",\"acsrc\":\"";
  j += jsonEscape(acLastModeSrc + " · " + agoStr(acLastModeMs));
  j += "\"";

  // Источник и давность смены режима по каждому реле — те же данные, что на
  // дашборде, но доступные автоматизациям и истории Home Assistant.
  {
    const char* key[4] = {"r1src","r2src","r3src","r4src"};
    for (int i = 0; i < 4; i++) {
      j += ",\""; j += key[i]; j += "\":\"";
      j += jsonEscape(relayLastModeSrc[i] + " · " + agoStr(relayLastModeMs[i]));
      j += "\"";
    }
  }
  j += ",\"mqret\":"; j += mqttRetainedSuspects;

  j += ",\"day\":";    j += dayNow ? 1 : 0;
  j += ",\"verify\":"; j += acOffVerify ? 1 : 0;

  // Пороги и расписание — иначе number/text в HA висят в "неизвестно".
  j += ",\"t1dmin\":"; j += String(S.t1_min_day, 1);
  j += ",\"t1dmax\":"; j += String(S.t1_max_day, 1);
  j += ",\"t2dmin\":"; j += String(S.t2_min_day, 1);
  j += ",\"t2dmax\":"; j += String(S.t2_max_day, 1);
  j += ",\"t1nmin\":"; j += String(S.t1_min_night, 1);
  j += ",\"t1nmax\":"; j += String(S.t1_max_night, 1);
  j += ",\"t2nmin\":"; j += String(S.t2_min_night, 1);
  j += ",\"t2nmax\":"; j += String(S.t2_max_night, 1);
  j += ",\"hdelta\":"; j += String(S.heat_off_delta, 1);

  j += ",\"acond\":";  j += String(S.ac_on_day, 1);
  j += ",\"acoffd\":"; j += String(S.ac_off_day, 1);
  j += ",\"aconn\":";  j += String(S.ac_on_night, 1);
  j += ",\"acoffn\":"; j += String(S.ac_off_night, 1);

  j += ",\"sday_on\":\"";  j += mqttHhmm(S.day_on_h,  S.day_on_m);  j += "\"";
  j += ",\"sday_off\":\""; j += mqttHhmm(S.day_off_h, S.day_off_m); j += "\"";
  j += ",\"suv_on\":\"";   j += mqttHhmm(S.uv_on_h,   S.uv_on_m);   j += "\"";
  j += ",\"suv_off\":\"";  j += mqttHhmm(S.uv_off_h,  S.uv_off_m);  j += "\"";
  j += ",\"sac_on\":\"";   j += mqttHhmm(S.ac_on_h,   S.ac_on_m);   j += "\"";
  j += ",\"sac_off\":\"";  j += mqttHhmm(S.ac_off_h,  S.ac_off_m);  j += "\"";

  j += ",\"proto\":\"";
  j += jsonEscape(typeToString((decode_type_t)S.ac_protocol));
  j += "\",\"time\":\"";
  j += timeStr();
  j += "\"}";
  return j;
}

void mqttPublishState() {
  if (!mqtt.connected()) return;
  String j = mqttStateJson();
  // retain: после перезапуска HA сразу увидит актуальные значения,
  // не дожидаясь следующего цикла отправки.
  if (!mqtt.publish(mqttTopState.c_str(), j.c_str(), true)) {
    DBG("[MQTT] state publish FAILED (len=%u)", (unsigned)j.length());
  }
  mqttLastState = millis();
}

// Пороги правятся одинаково, поэтому держим их таблицей, а не лесенкой из if:
// добавить новую уставку = одна строка здесь + одна в mqttPublishDiscovery().
// Границы здесь — последний рубеж валидации: HA их уже проверил по min/max в
// конфиге, но команда могла прийти и из mosquitto_pub мимо HA.
struct MqttNumBind { const char* cmd; float* ptr; float mn; float mx; };
MqttNumBind mqttNums[] = {
  { "t1_min_day",     &S.t1_min_day,    5.0f, 50.0f },
  { "t1_max_day",     &S.t1_max_day,    5.0f, 50.0f },
  { "t2_min_day",     &S.t2_min_day,    5.0f, 50.0f },
  { "t2_max_day",     &S.t2_max_day,    5.0f, 50.0f },
  { "t1_min_night",   &S.t1_min_night,  5.0f, 50.0f },
  { "t1_max_night",   &S.t1_max_night,  5.0f, 50.0f },
  { "t2_min_night",   &S.t2_min_night,  5.0f, 50.0f },
  { "t2_max_night",   &S.t2_max_night,  5.0f, 50.0f },
  { "heat_off_delta", &S.heat_off_delta, 0.0f, 10.0f },
  { "ac_on_day",      &S.ac_on_day,    16.0f, 45.0f },
  { "ac_off_day",     &S.ac_off_day,   16.0f, 45.0f },
  { "ac_on_night",    &S.ac_on_night,  16.0f, 45.0f },
  { "ac_off_night",   &S.ac_off_night, 16.0f, 45.0f },
};
const uint8_t MQTT_NUM_COUNT = sizeof(mqttNums) / sizeof(mqttNums[0]);

// Расписание: "HH:MM" -> пара полей часы/минуты.
struct MqttTimeBind { const char* cmd; uint8_t* h; uint8_t* m; };
MqttTimeBind mqttTimes[] = {
  { "day_on",  &S.day_on_h,  &S.day_on_m  },
  { "day_off", &S.day_off_h, &S.day_off_m },
  { "uv_on",   &S.uv_on_h,   &S.uv_on_m   },
  { "uv_off",  &S.uv_off_h,  &S.uv_off_m  },
  { "ac_on",   &S.ac_on_h,   &S.ac_on_m   },
  { "ac_off",  &S.ac_off_h,  &S.ac_off_m  },
};
const uint8_t MQTT_TIME_COUNT = sizeof(mqttTimes) / sizeof(mqttTimes[0]);

// Разбор команды из HA: берём последний сегмент топика после /cmd/.
void mqttCallback(char* topic, byte* payload, unsigned int len) {
  String t(topic);
  String p;
  p.reserve(len + 1);
  for (unsigned i = 0; i < len; i++) p += (char)payload[i];
  p.trim();

  int slash = t.lastIndexOf('/');
  String cmd = (slash >= 0) ? t.substring(slash + 1) : t;
  DBG("[MQTT] cmd %s = %s", cmd.c_str(), p.c_str());

  // Команда, пришедшая в первые секунды после subscribe, почти наверняка не
  // от человека, а переигранное брокером retained-сообщение. Отмечаем это в
  // источнике и в логе, иначе такие «самопроизвольные» переключения
  // неотличимы от действий пользователя.
  bool retainedSuspect = (millis() - mqttSubscribedMs) < MQTT_RETAINED_WINDOW_MS;
  const char* srcTag = retainedSuspect ? "MQTT/HA (retained?)" : "MQTT/HA";
  if (retainedSuspect) {
    if (mqttRetainedSuspects < 65535) mqttRetainedSuspects++;
    Serial.printf("[MQTT] ВНИМАНИЕ: '%s=%s' пришла через %lu мс после подписки — "
                  "похоже на retained-сообщение, а не на действие пользователя\n",
                  cmd.c_str(), p.c_str(), millis() - mqttSubscribedMs);
  }

  // Режимы реле: текст из select сопоставляем с нашим 0/1/2.
  int8_t relayIdx = -1;
  if      (cmd == "light_mode") relayIdx = 0;
  else if (cmd == "uv_mode")    relayIdx = 1;
  else if (cmd == "heat_mode")  relayIdx = 2;
  else if (cmd == "r4_mode")    relayIdx = 3;

  if (relayIdx >= 0) {
    uint8_t m = 255;
    if      (p.equalsIgnoreCase("AUTO")) m = 0;
    else if (p.equalsIgnoreCase("OFF"))  m = 1;
    else if (p.equalsIgnoreCase("ON"))   m = 2;
    if (m <= 2) {
      // Через relaySetManual — источник попадёт в Serial, на дашборд и в HA.
      relaySetManual((uint8_t)relayIdx, m, srcTag);
      saveSettings();
      applyControls();        // применяем сразу, не ждём следующего тика логики
      mqttPublishState();
    }
    return;
  }

  if (cmd == "ac_mode") {
    // Через acSetManual: смена режима попадёт в Serial с источником "MQTT/HA",
    // чтобы было видно, если режим переключает автоматизация Home Assistant.
    if      (p.equalsIgnoreCase("off"))  acSetManual(1, srcTag);
    else if (p.equalsIgnoreCase("cool")) acSetManual(2, srcTag);
    else if (p.equalsIgnoreCase("auto")) acSetManual(0, srcTag);
    else return;
    ac_spam_mode = false;
    ac_raw_override = 0;
    saveSettings();
    mqttPublishState();
    return;
  }

  if (cmd == "ac_temp") {
    float v = p.toFloat();
    if (v == 0.0f) return;                       // пустая строка / мусор
    // Страховка от Фаренгейта: если в Home Assistant выбрана имперская система
    // единиц, он может прислать 72 вместо 22. Уставкой кондиционера 45 °C быть
    // не может, поэтому всё, что выше, трактуем как °F и переводим.
    if (v > 45.0f) {
      float c = (v - 32.0f) * 5.0f / 9.0f;
      DBG("[MQTT] ac_temp %.1f принято за °F -> %.1f °C", v, c);
      v = c;
    }
    // После пересчёта HA присылает дробь (75 °F = 23.888…), а кондиционер
    // принимает только целые градусы.
    v = roundf(v);
    // Раньше значение вне диапазона молча игнорировалось — в HA ползунок
    // «отскакивал» назад и выглядело, будто уставка не меняется. Зажимаем.
    if (v < 16.0f) v = 16.0f;
    if (v > 30.0f) v = 30.0f;
    S.ac_manual_temp = v;
    saveSettings();
    // Если кондиционер сейчас включён — отправляем новую уставку сразу,
    // не дожидаясь периодического повтора ИК-команды.
    if (ac_is_on) acSendState(true);
    mqttPublishState();
    return;
  }

  if (cmd == "ac_fan") {
    uint8_t f = 0;
    if      (p.equalsIgnoreCase("low"))    f = 1;
    else if (p.equalsIgnoreCase("medium")) f = 2;
    else if (p.equalsIgnoreCase("high"))   f = 3;
    if (f) {
      S.ac_manual_speed = f;
      saveSettings();
      if (ac_is_on) acSendState(true);   // применяем скорость сразу
      mqttPublishState();
    }
    return;
  }

  // --- Пороги температуры ---
  for (uint8_t i = 0; i < MQTT_NUM_COUNT; i++) {
    if (cmd != mqttNums[i].cmd) continue;
    float v = p.toFloat();
    if (v < mqttNums[i].mn || v > mqttNums[i].mx) {
      DBG("[MQTT] %s=%s вне диапазона %.1f..%.1f — игнорируем",
          cmd.c_str(), p.c_str(), mqttNums[i].mn, mqttNums[i].mx);
      mqttPublishState();        // вернём в HA фактическое значение
      return;
    }
    *mqttNums[i].ptr = v;
    saveSettings();
    applyControls();             // новый порог применяем сразу
    mqttPublishState();
    return;
  }

  // --- Расписание ---
  for (uint8_t i = 0; i < MQTT_TIME_COUNT; i++) {
    if (cmd != mqttTimes[i].cmd) continue;
    // Формат проверяем до записи: parseHM молча игнорирует мусор, и без этой
    // проверки нельзя отличить «не приняли» от «прислали то же самое».
    bool okFmt = (p.length() == 5 && isdigit(p[0]) && isdigit(p[1]) &&
                  p[2] == ':' && isdigit(p[3]) && isdigit(p[4]));
    if (!okFmt) {
      DBG("[MQTT] %s=%s не принято (ожидается HH:MM)", cmd.c_str(), p.c_str());
      mqttPublishState();        // вернём в HA фактическое значение
      return;
    }
    parseHM(p, *mqttTimes[i].h, *mqttTimes[i].m);   // внутри ещё и range-check
    saveSettings();
    applyControls();
    mqttPublishState();
    return;
  }

  if (cmd == "ntp") { ntpDue = true; return; }

  if (cmd == "reboot") {
    // Отдаём брокеру "offline" до рестарта, чтобы в HA не висело "доступен".
    mqtt.publish(mqttTopAvail.c_str(), "offline", true);
    mqtt.loop();
    delay(200);
    ESP.restart();
    return;
  }
}

bool mqttTryConnect() {
  if (!S.mqtt_enable || !S.mqtt_host.length()) return false;
  if (!staOk || WiFi.status() != WL_CONNECTED) return false;

  mqtt.setServer(S.mqtt_host.c_str(), (uint16_t)S.mqtt_port);
  mqtt.setCallback(mqttCallback);
  // Discovery-конфиг climate не влезает в стандартные 256 байт PubSubClient.
  mqtt.setBufferSize(2048);
  mqtt.setKeepAlive(30);

  DBG("[MQTT] connecting to %s:%u", S.mqtt_host.c_str(), (unsigned)S.mqtt_port);

  bool ok;
  // LWT: брокер сам пометит устройство offline, если связь оборвётся.
  if (S.mqtt_user.length()) {
    ok = mqtt.connect(mqttDevId.c_str(), S.mqtt_user.c_str(), S.mqtt_pass.c_str(),
                      mqttTopAvail.c_str(), 0, true, "offline");
  } else {
    ok = mqtt.connect(mqttDevId.c_str(), NULL, NULL,
                      mqttTopAvail.c_str(), 0, true, "offline");
  }

  if (!ok) {
    if (mqttFails < 200) mqttFails++;
    DBG("[MQTT] connect failed, state=%d", mqtt.state());
    return false;
  }

  mqttFails = 0;
  mqtt.publish(mqttTopAvail.c_str(), "online", true);
  mqtt.subscribe((mqttTopCmd + "+").c_str());
  mqttSubscribedMs = millis();   // отсюда отсчитываем окно retained-подозрений
  // HA мог перезапуститься и потерять устройство — публикуем конфиги заново
  // при каждом подключении. Операция идемпотентна.
  mqttPublishDiscovery();
  mqttPublishState();
  Serial.printf("[MQTT] connected as %s\n", mqttDevId.c_str());
  return true;
}

// Вызывается из loop(): держит соединение и отправляет показания.
void mqttTick() {
  if (!S.mqtt_enable || !S.mqtt_host.length()) return;

  if (!mqtt.connected()) {
    if (!staOk) return;                  // в режиме точки доступа брокера нет
    // Нарастающая пауза, чтобы не дёргать брокер каждую секунду.
    unsigned long backoff = MQTT_RETRY_MIN_MS * (unsigned long)(mqttFails > 4 ? 4 : (mqttFails + 1));
    if (backoff > MQTT_RETRY_MAX_MS) backoff = MQTT_RETRY_MAX_MS;
    if (millis() - mqttLastTry < backoff) return;
    mqttLastTry = millis();
    mqttTryConnect();
    return;
  }

  mqtt.loop();
  if (millis() - mqttLastState > MQTT_STATE_EVERY_MS) mqttPublishState();
}

// Вызывается после смены настроек брокера: рвём текущее соединение, чтобы
// следующий mqttTick() подключился уже с новыми реквизитами.
void mqttReconnectRequest() {
  if (mqtt.connected()) {
    mqtt.publish(mqttTopAvail.c_str(), "offline", true);
    mqtt.loop();
    mqtt.disconnect();
  }
  mqttDiscoverySent = false;
  mqttFails = 0;
  mqttLastTry = 0;            // подключаемся на ближайшем тике, без паузы
  DBG("[MQTT] settings changed, reconnect requested");
}

// Короткая строка состояния для веб-интерфейса контроллера.
String mqttStatusText() {
  if (!S.mqtt_enable)        return "выключен";
  if (!S.mqtt_host.length()) return "не настроен (нет адреса брокера)";
  if (mqtt.connected())      return "подключён к " + S.mqtt_host + ":" + String(S.mqtt_port);
  return "нет соединения (state=" + String(mqtt.state()) + ", попыток " + String(mqttFails) + ")";
}
