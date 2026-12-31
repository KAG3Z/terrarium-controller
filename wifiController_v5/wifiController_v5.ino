/* Terrarium Controller — ESP32-S3 (DevKitC-1 N16R8)
 * LCD1602 I2C:  Wire  (SDA=17, SCL=18)  addr 0x27
 * DS3231  I2C:  Wire1 (SDA=8 , SCL=9 )
 * Relays: R1=10 (Daylight), R2=11 (UV), R3=12 (Heat), R4=13 (free)
 * AP fallback:  IP 192.168.4.1 (SSID/пароль — в secrets.h)
 */

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <RTClib.h>
#include <DHT.h>
#include <time.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <WiFiUdp.h>
#include <sys/time.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

#include <Update.h>
#include <esp_ota_ops.h>

#include <IRremoteESP8266.h>
#include <IRsend.h>
#include <IRac.h>
#include <IRrecv.h>
#include <IRutils.h>
#include <IRtext.h>

// Локальные учётные данные (OTA-логин, пароль точки доступа). Файл не хранится
// в git — при клонировании репозитория скопируйте secrets.example.h в secrets.h.
#include "secrets.h"

#define DBG(...) do{ if(debugOn){ Serial.printf(__VA_ARGS__); Serial.println(); } }while(0)

// ---- Forward declarations ----
// .ino автогенерирует прототипы, но порядок не гарантирован — объявляем явно
// всё, что вызывается выше по тексту, чем определено.
void saveSettings();
void loadSettings();
String timeStr();
bool syncNTP();
void startDNS();
void stopDNS();
void ensureAP(uint8_t channel);
void stopAP();
bool getLocalHM(int &h, int &m);
void sendTelegramMessage(const String& text);
bool relayGet(uint8_t idx);
void acSendState(bool on);
void acOffVerifyBegin(float t, unsigned long nowMs);
void acOffVerifyTick(bool shouldBeOn, bool nightNow, float ctrlT, unsigned long nowMs);
void applyControls();
String jsonEscape(const String& in);
void parseHM(const String& v, uint8_t& h, uint8_t& m);   // нужен mqtt_ha.ino
void acSetManual(uint8_t mode, const char* src);         // нужен mqtt_ha.ino
void relaySetManual(uint8_t idx, uint8_t mode, const char* src); // нужен mqtt_ha.ino
String agoStr(unsigned long sinceMs);                    // нужен mqtt_ha.ino
bool isDayPeriod(int h, int m);
String ipStr();
// ---- MQTT / Home Assistant (реализация в mqtt_ha.ino) ----
void mqttInitIds();
void mqttTick();
void mqttPublishState();
void mqttReconnectRequest();
String mqttStatusText();
extern uint16_t mqttRetainedSuspects;   // определена в mqtt_ha.ino

// ---- HTTP prototypes ----
void handleRoot(); void handleSettings(); void handleSave();
void handleTimeSync(); void handleSetTime(); void handleI2CScan(); void handleWifiInfo();
void handleForceAP();
void handleUpdatePage(); void handleUpdateResult(); void handleUpdateUpload();
void handleIRLearnPage(); void handleIRStartLearn(); void handleIRResult(); void handleIRApply();
void handleIRLearnStop(); void handleIRStatus(); void handleIRTry();

// ---- Reboot (manual) ----
void handleRebootPage();
void handleRebootDo();

// ---- OTA Auth (basic) ----
// Значения приходят из secrets.h, чтобы не лежать в публичном репозитории.
static const char* OTA_USER = SECRET_OTA_USER;
static const char* OTA_PASS = SECRET_OTA_PASS;

// ---- Pins ----
static const int PIN_RELAY1=10, PIN_RELAY2=11, PIN_RELAY3=12, PIN_RELAY4=13; // R1=daylight, R2=UV, R3=heat
static const int PIN_DHT1=21, PIN_DHT2=14;
static const int I2C0_SDA=17, I2C0_SCL=18; // LCD
static const int I2C1_SDA=8 , I2C1_SCL=9 ; // RTC
static const uint16_t PIN_IR_TX=5; // IR Transmitter
static const uint16_t PIN_IR_RX=6; // IR Receiver
static const uint8_t LCD_ADDR=0x27;
#define DHTTYPE DHT22
const int RELAY_ON=LOW, RELAY_OFF=HIGH;

// ---- Wi-Fi ----
// SSID/пароль точки доступа — тоже из secrets.h (см. secrets.example.h).
const char* AP_SSID=SECRET_AP_SSID;
const char* AP_PASS=SECRET_AP_PASS;
const IPAddress AP_IP(192,168,4,1), AP_GW(192,168,4,1), AP_MASK(255,255,255,0);
const byte DNS_PORT=53;
const uint32_t WIFI_CONNECT_TIMEOUT_MS=20000;   // предел одной попытки ассоциации
                                                // (на слабом сигнале 15 с не хватает)
const uint32_t WIFI_SCAN_TIMEOUT_MS=12000;      // предел ожидания результата скана
const uint8_t  WIFI_DIRECT_AFTER_FAILS=3;       // после N неудач пробуем begin() без канала/BSSID

// ---- Globals ----
Preferences prefs; WebServer server(80); DNSServer dnsServer;
bool debugOn=false; bool ac_spam_mode=false; uint32_t ac_raw_override=0;
// После загрузки с активным ручным режимом предупреждаем в телеграм — но
// только когда появится сеть, поэтому через флаг, а не сразу в setup().
bool bootOverrideNotice=false;
// Кто последним менял ручной режим кондиционера — видно в Home Assistant
// (диагностический сенсор) и в веб-интерфейсе. Нужно именно для разбора
// ситуаций «режим сам переключился».
String acLastModeSrc="загрузка";
unsigned long acLastModeMs=0;        // millis() последней смены; 0 = с момента загрузки не менялся

// То же самое для четырёх реле. Раньше источник писался только для
// кондиционера, и если «сам» переключался свет или обогрев — узнать виновника
// было нечем. Индексы как в S.manual[]: 0=свет, 1=УФ, 2=обогрев, 3=резерв.
String relayLastModeSrc[4] = {"загрузка","загрузка","загрузка","загрузка"};
unsigned long relayLastModeMs[4] = {0,0,0,0};
const char* const RELAY_NAMES[4] = {"Свет R1","УФ R2","Обогрев R3","Реле R4"};

unsigned long ac_spam_started_ms=0;
const unsigned long AC_SPAM_MAX_MS = 10UL*60UL*1000UL; // автостоп спам-режима

// Состояние сети разнесено на независимые флаги — раньше один isAP означал
// сразу и «AP поднят», и «нет STA», из-за чего DNS/портал гасились не вовремя.
bool isAP=false;   // показываем пользователю режим AP (нет активного STA)
bool apUp=false;   // softAP реально поднят
bool dnsUp=false;  // captive-DNS запущен
bool staOk=false;  // STA подключён и получил IP

// Доступ к S/prefs идёт из loop() и из задачи Telegram — нужен взаимоисключающий доступ.
SemaphoreHandle_t settingsMux = nullptr;

TwoWire Wire1RTC=TwoWire(1);
LiquidCrystal_I2C lcd(LCD_ADDR,16,2);
bool lcd_present = false;
RTC_DS3231 rtc; bool rtc_ok=false;
DHT dht1(PIN_DHT1,DHTTYPE), dht2(PIN_DHT2,DHTTYPE);

// Состояние фильтра ОДНОГО датчика DHT.
// Температура и влажность фильтруются НЕЗАВИСИМО друг от друга. Раньше
// счётчик отказов был общий: пока влажность читалась, он сбрасывался, и
// отвергнутая по скачку температура никогда не признавалась устаревшей —
// обогрев продолжал регулироваться по замороженному значению.
struct DhtFilter {
  float   lastT        = NAN;   // последнее ПРИНЯТОЕ значение температуры
  float   lastH        = NAN;   // последняя ПРИНЯТАЯ влажность
  float   candT        = NAN;   // кандидат на новый уровень температуры
  uint8_t candCount    = 0;     // сколько подряд согласованных кандидатов набрано
  uint8_t failT        = 0;     // подряд НЕ принятых температур (NaN или скачок)
  uint8_t failH        = 0;     // подряд НЕ принятых влажностей
  bool    spikeAlerted = false; // по текущей серии скачков уже слали Telegram
  unsigned long lastAlertMs = 0;// когда последний раз слали (ограничение частоты)
};

static DhtFilter fltHot, fltShade;

const char* FW_VERSION = "Terrarium v3.7.1 2026-12-31 (фикс залипания температуры)";

// Состояние реле держим в памяти: digitalRead() по пину, настроенному как
// OUTPUT, на ESP32 читает не уровень линии, а ноль (входной буфер отключён).
// Индексы: 0=daylight, 1=UV, 2=heat, 3=R4.
bool relayState[4] = {false,false,false,false};

IRac ac(PIN_IR_TX);
IRrecv irrecv(PIN_IR_RX, 1024, 50, true);
decode_results ir_results;

// ---- IR Learn: многошаговое определение протокола пульта ----
// Библиотека на один сигнал возвращает ТОЛЬКО первый подошедший протокол
// (декодеры внутри IRrecv приватные, перебрать все нельзя). Разные пульты
// пересекаются на отдельных кнопках, поэтому по одному нажатию судить нельзя.
// Собираем статистику по нескольким РАЗНЫМ кнопкам: настоящий протокол пульта
// подтверждается почти каждым нажатием, случайные совпадения — эпизодически.
const uint8_t  IR_CAND_MAX      = 12;   // сколько разных протоколов помним
const uint8_t  IR_SAMPLES_MAX   = 12;   // потолок нажатий в одной сессии
const uint8_t  IR_MIN_SAMPLES   = 3;    // минимум нажатий до вердикта
const uint8_t  IR_WIN_HITS      = 3;    // лидеру нужно столько подтверждений
// Автомат может и не сойтись: два протокола идут вровень, пульт даёт мало
// различающихся посылок. После этого числа нажатий перестаём ждать чуда и
// предлагаем выбрать вариант вручную — с проверкой на живом кондиционере.
const uint8_t  IR_DECIDE_SAMPLES = 5;
const unsigned long IR_LEARN_TIMEOUT_MS = 120000; // вся сессия обучения
const unsigned long IR_LEARN_IDLE_MS    = 45000;  // без нажатий — свернуть сессию

struct IrCand {
  int16_t proto;    // decode_type_t
  int16_t model;    // модель, если библиотека её определила
  uint8_t hits;     // сколько разных кнопок дали этот протокол
  uint8_t acOk;     // из них полноценно разобрались в состояние кондиционера
};

bool     ir_learn_mode = false;
String   ir_learn_result = "";            // последний разобранный сигнал (для UI)
unsigned long ir_learn_started_ms = 0;
unsigned long ir_learn_last_ms = 0;
IrCand   irCand[IR_CAND_MAX];
uint8_t  irCandCount = 0;
uint8_t  irSamples = 0;                   // принято УНИКАЛЬНЫХ сигналов
uint8_t  irDupWarn = 0;                   // счётчик повторов одной кнопки
uint8_t  irNonAc = 0;                     // сигналов не от кондиционера
uint32_t irSigHash[IR_SAMPLES_MAX];       // отпечатки принятых кнопок
int16_t  irWinnerProto = -1;              // вердикт (-1 = пока нет)
int16_t  irWinnerModel = -1;

WiFiUDP ntpUDP;
static const int NTP_PACKET_SIZE = 48;
byte ntpPacket[NTP_PACKET_SIZE];

// OTA/rollback state
bool otaPendingVerify = false;
unsigned long otaBootMs = 0;
volatile bool otaAuthOK = true;

// ---- Settings ----
struct Settings{
  // day
  float t1_min_day=26, t1_max_day=35; // T1 hot zone
  float t2_min_day=20, t2_max_day=30; // T2 shade
  // night
  float t1_min_night=22, t1_max_night=30;
  float t2_min_night=18, t2_max_night=28;

  // heat: OFF when Tmin + delta (editable)
  float heat_off_delta = 3.0; // °C

  // schedules
  uint8_t day_on_h=8, day_on_m=0, day_off_h=20, day_off_m=0;
  uint8_t uv_on_h=8, uv_on_m=5, uv_off_h=19, uv_off_m=0;
  uint8_t ac_on_h=8, ac_on_m=0, ac_off_h=20, ac_off_m=0;

  // mapping & manual (0=auto,1=forceOff,2=forceOn)
  uint8_t lamp_map[3]={1,2,3}; // [0]=daylight, [1]=UV, [2]=heat
  uint8_t manual[4]={0,0,0,0}; // [0]=daylight,[1]=UV,[2]=heat,[3]=Relay4

  // network/time
  String wifi_ssid="", wifi_pass="";
  int wifi_tx_power = 78; // 19.5 dBm — максимум; понижать только при сильном сигнале
  int tz_offset_min=300; String ntp_host="pool.ntp.org";
  String tg_token="", tg_chat_id="";

  // Home Assistant (MQTT Discovery) — см. mqtt_ha.ino
  bool   mqtt_enable = false;
  String mqtt_host = "";          // IP/DNS брокера (обычно это сам хост HA)
  int    mqtt_port = 1883;
  String mqtt_user = "", mqtt_pass = "";

  // AC thresholds
  float ac_on_day = 32.0;
  float ac_off_day = 28.0;
  float ac_on_night = 28.0;
  float ac_off_night = 24.0;
  
  // AC manual control (0=AUTO, 1=OFF, 2=ON)
  uint8_t ac_manual = 0;
  float ac_manual_temp = 22.0;
  uint8_t ac_manual_speed = 1; // 1=Low, 2=Med, 3=High

  // AC protocol (detected via IR learn)
  int16_t ac_protocol = (int16_t)decode_type_t::LG; // default LG
  int16_t ac_model = -1; // -1 = default model
} S;

// ---- State ----
float tHot=NAN,hHot=NAN,tShade=NAN,hShade=NAN;
unsigned long msSens=0,msLCD=0,msApply=0,msNetLog=0,msToggle=0,msNtp=0;
unsigned long msLcdReinit=0;
bool lcdSensors=true;
const unsigned long NTP_EVERY=30UL*60UL*1000UL;
const unsigned long NTP_RETRY_MS=5UL*60UL*1000UL; // пауза после неудачной синхронизации
uint8_t lastDiscReason=0;

// AC state
bool ac_is_on = false;
unsigned long ac_last_off_ms = 0;
unsigned long ac_last_on_ms = 0;

// ---- Контроль фактического выключения кондиционера (ночь) ----
// ИК-команда уходит «вслепую»: подтверждения от кондиционера нет. Судить о
// том, выключился ли он, можно только по температуре — если после команды OFF
// она продолжает падать, команда не дошла (сел пульт-передатчик, перекрыт
// обзор, кондиционер не в том режиме). Ночью это опасно для животных, поэтому
// повторяем команду и эскалируем в Telegram.
const unsigned long AC_OFF_RETRY_MS   = 3UL*60UL*1000UL;   // повтор OFF каждые 3 мин
const unsigned long AC_OFF_ALERT_MS   = 15UL*60UL*1000UL;  // алерт, если за 15 мин не помогло
const unsigned long AC_OFF_REALERT_MS = 30UL*60UL*1000UL;  // и далее напоминать раз в 30 мин
const float AC_OFF_FALL_EPS = 0.3f;   // падение считаем значимым от 0.3 °C за интервал

bool acOffVerify = false;             // идёт проверка результата выключения
unsigned long acOffVerifyStart = 0;
unsigned long acOffLastCheck = 0;
unsigned long acOffLastAlert = 0;
float acOffLastTemp = NAN;
float acOffStartTemp = NAN;           // температура в момент команды OFF
uint8_t acOffRetries = 0;
bool acOffAlerted = false;
// После выключения сплита воздух остывает ещё несколько минут по инерции.
// Чтобы не поднимать тревогу на этом «хвосте», для алерта требуем не только
// продолжающееся падение, но и заметный суммарный уход вниз от старта.
const float AC_OFF_TOTAL_DROP = 1.0f;

// ---- Wi-Fi state machine ----
// Обработчик событий Wi-Fi выполняется в системной задаче, поэтому он только
// выставляет флаги; все операции над стеком Wi-Fi делает wifiTick() из loop().
enum WifiPhase : uint8_t {
  WF_IDLE,        // учётка не задана — живём точкой доступа
  WF_BACKOFF,     // пауза перед следующей попыткой
  WF_SCANNING,    // идёт асинхронный поиск нужного SSID
  WF_CONNECTING,  // WiFi.begin() выполнен, ждём GOT_IP либо таймаут
  WF_CONNECTED    // есть IP
};
volatile WifiPhase wifiPhase = WF_IDLE;
volatile bool ev_got_ip = false;
volatile bool ev_disconnected = false;

unsigned long wifiPhaseStart = 0;   // момент входа в текущую фазу
unsigned long wifiBackoffUntil = 0;
uint8_t wifiFailCount = 0;
uint8_t apChannel = 1;              // канал, на котором сейчас поднят softAP
uint8_t targetChannel = 0;          // канал найденной сети (0 = неизвестен)
int32_t targetRssi = 0;             // её же RSSI (0 = ещё не сканировали)
uint8_t targetBssid[6] = {0};
bool    targetBssidValid = false;
bool    ntpDue = false;             // запросить синхронизацию при первой возможности

// AUTH_EXPIRE / ASSOC_EXPIRE лечатся немедленным повтором ассоциации, а не
// уходом в 30-секундную паузу: точка часто отвечает со второго-третьего раза.
volatile bool wifiQuickRetry = false;
uint8_t wifiQuickCount = 0;
const uint8_t WIFI_QUICK_RETRY_MAX = 3;
uint8_t connChannel = 0;            // параметры текущей попытки — для повтора

const unsigned long WIFI_RETRY_INTERVAL_MS = 30UL * 1000UL;

// LCD smart update state
bool lcd_initialized=false;
String lcd_last_l1="", lcd_last_l2="";

// ---- Helpers ----
int relayPinByNumber(uint8_t n){
  switch(n){
    case 1:return PIN_RELAY1;
    case 2:return PIN_RELAY2;
    case 3:return PIN_RELAY3;
    default:return PIN_RELAY4;
  }
}
int relayPinByLamp(uint8_t i){
  if(i>2)i=2;
  return relayPinByNumber(S.lamp_map[i]);
}
void relayWrite(int pin,bool on){digitalWrite(pin,on?RELAY_ON:RELAY_OFF);}

// Единая точка управления реле: пишет пин и запоминает состояние.
// idx: 0=daylight, 1=UV, 2=heat, 3=R4.
void relaySet(uint8_t idx,bool on){
  if(idx>3) return;
  relayWrite(idx==3 ? PIN_RELAY4 : relayPinByLamp(idx), on);
  relayState[idx]=on;
}
bool relayGet(uint8_t idx){ return idx<=3 ? relayState[idx] : false; }

// Синхронизирует relayState после прямой записи в пин по номеру реле (CLI).
void relayNoteByNumber(uint8_t n,bool on){
  for(uint8_t i=0;i<3;i++) if(S.lamp_map[i]==n) relayState[i]=on;
  if(n==4) relayState[3]=on;
}

int minutesOf(uint8_t h,uint8_t m){return h*60+m;}

// Текущее локальное время: RTC, иначе системные часы со сдвигом TZ.
// Раньше этот блок был скопирован в шести местах.
bool getLocalHM(int &h,int &m){
  if(rtc_ok){
    DateTime n=rtc.now();
    h=n.hour(); m=n.minute();
    return true;
  }
  time_t t; time(&t);
  if(t>1700000000){
    t+=(time_t)S.tz_offset_min*60;
    tm* lt=gmtime(&t);
    h=lt->tm_hour; m=lt->tm_min;
    return true;
  }
  h=0; m=0;
  return false; // времени нет — вызывающий решает, что делать
}
bool isDaylightPeriod(int h, int m){
  int on=minutesOf(S.day_on_h,S.day_on_m);
  int off=minutesOf(S.day_off_h,S.day_off_m);
  int cur=minutesOf(h,m);
  return (on<=off)?(cur>=on&&cur<off):(cur>=on||cur<off);
}
bool isDaylightPeriod(const DateTime& n){
  return isDaylightPeriod(n.hour(),n.minute());
}

bool isUvPeriod(int h, int m){
  int on=minutesOf(S.uv_on_h,S.uv_on_m);
  int off=minutesOf(S.uv_off_h,S.uv_off_m);
  int cur=minutesOf(h,m);
  return (on<=off)?(cur>=on&&cur<off):(cur>=on||cur<off);
}
bool isUvPeriod(const DateTime& n){
  return isUvPeriod(n.hour(),n.minute());
}

bool isAcPeriod(int h, int m){
  int on=minutesOf(S.ac_on_h,S.ac_on_m);
  int off=minutesOf(S.ac_off_h,S.ac_off_m);
  int cur=minutesOf(h,m);
  return (on<=off)?(cur>=on&&cur<off):(cur>=on||cur<off);
}
bool isAcPeriod(const DateTime& n){
  return isAcPeriod(n.hour(),n.minute());
}

bool isDayPeriod(int h, int m){
  return isDaylightPeriod(h,m) || isUvPeriod(h,m);
}
bool isDayPeriod(const DateTime& n){
  return isDaylightPeriod(n) || isUvPeriod(n);
}
String ipStr(){return (staOk?WiFi.localIP():WiFi.softAPIP()).toString();}

// ---- Ручной режим кондиционера: единая точка смены ----
// Раньше S.ac_manual писали из пяти мест (веб ×2, телеграм, serial, MQTT) без
// следа в логе — когда режим неожиданно возвращался в AUTO, виновника было не
// найти. Теперь любая смена проходит здесь и печатается в Serial ВСЕГДА,
// независимо от DBG, вместе с источником команды.
void acSetManual(uint8_t mode, const char* src){
  if(mode > 2) return;                       // мусор не пишем
  if(S.ac_manual != mode){
    Serial.printf("[AC] режим %u -> %u (источник: %s)\n",
                  (unsigned)S.ac_manual, (unsigned)mode, src ? src : "?");
    acLastModeSrc = src ? String(src) : String("?");
    acLastModeMs = millis();
  }
  S.ac_manual = mode;
}

// Единственная точка записи ручного режима реле — зеркало acSetManual().
// Всё, что меняет S.manual[], обязано идти через неё, иначе смена режима
// окажется без следа и разбирать «почему переключилось само» будет нечем.
void relaySetManual(uint8_t idx, uint8_t mode, const char* src){
  if(idx > 3 || mode > 2) return;            // мусор не пишем
  if(S.manual[idx] != mode){
    Serial.printf("[RELAY] %s: режим %u -> %u (источник: %s)\n",
                  RELAY_NAMES[idx], (unsigned)S.manual[idx], (unsigned)mode,
                  src ? src : "?");
    relayLastModeSrc[idx] = src ? String(src) : String("?");
    relayLastModeMs[idx] = millis();
  }
  S.manual[idx] = mode;
}

// «15 мин назад» вместо голого millis() — чтобы по дашборду сразу было видно,
// свежая это смена режима или она висит с прошлой недели.
String agoStr(unsigned long sinceMs){
  if(sinceMs == 0) return "с загрузки";
  unsigned long d = (millis() - sinceMs) / 1000UL;
  if(d < 60)    return String(d) + " с назад";
  if(d < 3600)  return String(d / 60UL) + " мин назад";
  if(d < 86400) return String(d / 3600UL) + " ч назад";
  return String(d / 86400UL) + " сут назад";
}

// Блокирующие настройки — берём мьютекс, т.к. пишем и из loop(), и из задачи бота.
void settingsLock(){ if(settingsMux) xSemaphoreTake(settingsMux, portMAX_DELAY); }
void settingsUnlock(){ if(settingsMux) xSemaphoreGive(settingsMux); }

// ---- Telegram ----
// Одна очередь + одна задача. Раньше на каждое сообщение создавалась новая
// FreeRTOS-задача с TLS-сессией: при серии событий это гарантированно съедало
// кучу, а результат xTaskCreate никто не проверял (утечка payload).
struct TgMsg { char text[512]; };
QueueHandle_t tgQueue = nullptr;

// Управляющие символы и кавычки внутри JSON-строки недопустимы.
// Без этого любое многострочное сообщение уходило как битый JSON
// и Telegram отвечал "Bad Request: can't parse JSON".
String jsonEscape(const String& in){
  String out;
  out.reserve(in.length() + 16);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    switch (c) {
      case '\"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if ((uint8_t)c < 0x20) {
          char b[7];
          snprintf(b, sizeof(b), "\\u%04X", (unsigned)(uint8_t)c);
          out += b;
        } else {
          out += c; // UTF-8 (кириллица, эмодзи) проходит как есть
        }
    }
  }
  return out;
}

// Безопасно вызывать из любого контекста, включая обработчики HTTP.
void sendTelegramMessage(const String& text) {
  if (!tgQueue) return;
  if (!S.tg_token.length() || !S.tg_chat_id.length()) return;

  TgMsg m;
  strlcpy(m.text, text.c_str(), sizeof(m.text));
  // Очередь переполнена — сообщение дропаем, но контроллер не тормозим.
  if (xQueueSend(tgQueue, &m, 0) != pdTRUE) {
    DBG("[TG] queue full, message dropped");
  }
}

void processTelegramCommand(const String& cmd) {
  String text = cmd;
  text.trim();
  
  int atIdx = text.indexOf('@');
  if (atIdx != -1) {
    text = text.substring(0, atIdx);
  }
  
  String reply = "";

  if (text == "/start" || text == "/help") {
    reply = "👋 Привет! Я контроллер террариума.\nСписок команд:\n"
            "/state - состояние системы\n"
            "/light_on / /light_off / /light_auto - управление светом\n"
            "/uv_on / /uv_off / /uv_auto - УФ-лампа\n"
            "/heat_on / /heat_off / /heat_auto - обогрев\n"
            "/ac_on / /ac_off / /ac_auto - кондиционер\n"
            "/ac_temp <t> - уставка кондиционера\n"
            "/who - кто последним менял режимы (диагностика)";
  } 
  else if (text == "/state" || text == "/temp") {
    reply = "📊 Состояние системы:\n";
    reply += "🌡️ T1 (Прогрев): " + (isnan(tHot) ? String("---") : String(tHot, 1) + " °C") + " / " + (isnan(hHot) ? String("---") : String(hHot, 0) + " %") + "\n";
    reply += "🌡️ T2 (Тень): " + (isnan(tShade) ? String("---") : String(tShade, 1) + " °C") + " / " + (isnan(hShade) ? String("---") : String(hShade, 0) + " %") + "\n";
    reply += "💡 Свет (R1): " + String(relayGet(0) ? "ВКЛ" : "ВЫКЛ") + " (Режим: " + String(S.manual[0]) + ")\n";
    reply += "☀️ УФ (R2): " + String(relayGet(1) ? "ВКЛ" : "ВЫКЛ") + " (Режим: " + String(S.manual[1]) + ")\n";
    reply += "🔥 Обогрев (R3): " + String(relayGet(2) ? "ВКЛ" : "ВЫКЛ") + " (Режим: " + String(S.manual[2]) + ")\n";
    reply += "❄️ Кондиционер: " + String(ac_is_on ? "ВКЛ" : "ВЫКЛ") + " (Режим: " + String(S.ac_manual) + ", Уставка: " + String(S.ac_manual_temp, 0) + " °C)\n";
    if (acOffVerify) {
      reply += "⚠️ Идёт контроль выключения: повторов " + String(acOffRetries) +
               ", " + String((millis() - acOffVerifyStart) / 60000UL) + " мин\n";
    }
    reply += "🌐 Сеть: " + String(staOk ? "STA" : "AP") + " / IP: " + ipStr() + "\n";
    if (staOk) {
      int rssi = WiFi.RSSI();
      String bars = rssi >= -50 ? "▂▄▆█" : rssi >= -60 ? "▂▄▆" : rssi >= -70 ? "▂▄" : "▂";
      reply += "📶 Wi-Fi: " + bars + " (" + String(rssi) + " dBm)\n";
    }
    reply += "🕒 Время: " + timeStr();
  }
  // Отдельная команда, а не часть /state: источники нужны при разборе
  // инцидента, а в обычной сводке это лишний шум.
  else if (text == "/who") {
    reply = "🔎 Кто последним менял ручные режимы:\n";
    for (int i = 0; i < 4; i++) {
      reply += String(RELAY_NAMES[i]) + ": " + relayLastModeSrc[i] +
               " (" + agoStr(relayLastModeMs[i]) + ")\n";
    }
    reply += "Кондиционер: " + acLastModeSrc + " (" + agoStr(acLastModeMs) + ")\n";
    reply += "MQTT-команд сразу после подписки: " + String(mqttRetainedSuspects) +
             (mqttRetainedSuspects ? " ⚠️ похоже на retained в брокере" : " (норма)");
  }
  else if (text == "/light_on") {
    relaySetManual(0, 2, "telegram /light_on");
    saveSettings();
    reply = "💡 Дневной свет переведен в режим: Принудительно ВКЛ";
  }
  else if (text == "/light_off") {
    relaySetManual(0, 1, "telegram /light_off");
    saveSettings();
    reply = "💡 Дневной свет переведен в режим: Принудительно ВЫКЛ";
  }
  else if (text == "/light_auto") {
    relaySetManual(0, 0, "telegram /light_auto");
    saveSettings();
    reply = "💡 Дневной свет переведен в режим: АВТО";
  }
  else if (text == "/uv_on") {
    relaySetManual(1, 2, "telegram /uv_on");
    saveSettings();
    reply = "☀️ УФ-лампа переведена в режим: Принудительно ВКЛ";
  }
  else if (text == "/uv_off") {
    relaySetManual(1, 1, "telegram /uv_off");
    saveSettings();
    reply = "☀️ УФ-лампа переведена в режим: Принудительно ВЫКЛ";
  }
  else if (text == "/uv_auto") {
    relaySetManual(1, 0, "telegram /uv_auto");
    saveSettings();
    reply = "☀️ УФ-лампа переведена в режим: АВТО";
  }
  else if (text == "/heat_on") {
    relaySetManual(2, 2, "telegram /heat_on");
    saveSettings();
    reply = "🔥 Обогрев переведен в режим: Принудительно ВКЛ";
  }
  else if (text == "/heat_off") {
    relaySetManual(2, 1, "telegram /heat_off");
    saveSettings();
    reply = "🔥 Обогрев переведен в режим: Принудительно ВЫКЛ";
  }
  else if (text == "/heat_auto") {
    relaySetManual(2, 0, "telegram /heat_auto");
    saveSettings();
    reply = "🔥 Обогрев переведен в режим: АВТО";
  }
  else if (text == "/ac_on") {
    acSetManual(2, "telegram /ac_on");
    ac_spam_mode = false;
    ac_raw_override = 0;
    saveSettings();
    reply = "❄️ Кондиционер переведен в режим: Принудительно ВКЛ";
  }
  else if (text == "/ac_off") {
    acSetManual(1, "telegram /ac_off");
    ac_spam_mode = false;
    ac_raw_override = 0;
    saveSettings();
    reply = "❄️ Кондиционер переведен в режим: Принудительно ВЫКЛ";
  }
  else if (text == "/ac_auto") {
    acSetManual(0, "telegram /ac_auto");
    ac_spam_mode = false;
    ac_raw_override = 0;
    saveSettings();
    reply = "❄️ Кондиционер переведен в режим: АВТО";
  }
  else if (text.startsWith("/ac_temp ")) {
    float temp = text.substring(9).toFloat();
    if (temp >= 16.0 && temp <= 30.0) {
      S.ac_manual_temp = temp;
      saveSettings();
      reply = "❄️ Уставка температуры кондиционера изменена на: " + String(temp, 0) + " °C";
    } else {
      reply = "❌ Неверная температура (разрешено от 16 до 30 °C)";
    }
  }
  
  if (reply.length() > 0) {
    sendTelegramMessage(reply);
  }
}

// Одна TLS-сессия за раз: сначала выгребаем очередь исходящих, потом опрашиваем
// обновления коротким long-poll. Две параллельные задачи с mbedTLS не помещались
// в кучу.
bool tgPost(const String& path, const String& body, String* respOut) {
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(15);
  HTTPClient http;
  String url = "https://api.telegram.org/bot" + S.tg_token + path;
  if (!http.begin(client, url)) return false;

  int code;
  if (body.length()) {
    http.addHeader("Content-Type", "application/json");
    code = http.POST(body);
  } else {
    code = http.GET();
  }
  bool ok = (code == HTTP_CODE_OK);
  if (ok && respOut) *respOut = http.getString();
  if (!ok && code != -11) {
    DBG("[TG] HTTP %d (%s)", code, HTTPClient::errorToString(code).c_str());
  }
  http.end();
  return ok;
}

void telegramTask(void* param) {
  // nextOffset — то, что уходит в getUpdates?offset=. Смысл по API Telegram:
  // «отдай обновления с id >= offset и подтверди (удали на сервере) всё, что
  // меньше». Отрицательный offset — особый случай: «отдай последние |offset|
  // обновлений», и при этом НИЧЕГО не подтверждается. Поэтому задерживаться
  // на отрицательном значении в рабочем режиме нельзя: сервер будет бесконечно
  // возвращать одно и то же сообщение, а мы — бесконечно его выполнять.
  long nextOffset = -1;
  bool primed = false;      // пока false — только выясняем позицию, команды не выполняем

  while (true) {
    bool netReady = staOk && WiFi.status() == WL_CONNECTED
                    && S.tg_token.length() && S.tg_chat_id.length();
    if (!netReady) {
      vTaskDelay(pdMS_TO_TICKS(3000));
      continue;
    }

    // 1) исходящие
    TgMsg out;
    uint8_t sentInRow = 0;
    while (sentInRow < 5 && xQueueReceive(tgQueue, &out, 0) == pdTRUE) {
      String body = "{\"chat_id\":\"" + jsonEscape(S.tg_chat_id) +
                    "\",\"text\":\"" + jsonEscape(String(out.text)) + "\"}";
      if (tgPost("/sendMessage", body, nullptr)) {
        DBG("[TG] sent");
      }
      sentInRow++;
    }

    // 2) входящие
    String resp;
    String path = "/getUpdates?offset=" + String(nextOffset) + "&timeout=5"
                  "&allowed_updates=[\"message\"]";
    if (tgPost(path, "", &resp)) {
      int idx = 0;
      long maxSeen = -1;     // максимальный id именно в ЭТОМ ответе
      bool sawAny = false;   // пришло ли вообще хоть одно обновление
      // Разбираем по update_id: у каждого апдейта он идёт первым полем,
      // поэтому "chat"/"text" ищем только внутри границ текущего апдейта.
      while ((idx = resp.indexOf("\"update_id\":", idx)) != -1) {
        int idStart = idx + 12;
        int idEnd = resp.indexOf(",", idStart);
        if (idEnd == -1) break;
        long updId = resp.substring(idStart, idEnd).toInt();
        int next = resp.indexOf("\"update_id\":", idEnd);
        int limit = (next == -1) ? resp.length() : next;

        // id у Telegram всегда положительный; 0 означает, что распарсить не
        // удалось (обрезанный ответ). Такой записи нельзя верить — ни
        // выполнять её, ни двигать по ней offset.
        if (updId <= 0) { idx = limit; continue; }

        sawAny = true;
        if (updId > maxSeen) maxSeen = updId;

        // Telegram повторно присылает неподтверждённые обновления после
        // каждого запроса, не дошедшего до сервера, — на слабом сигнале это
        // рутина. Без этой проверки одна команда выполнялась столько раз,
        // сколько её переслали: отсюда и шли очереди одинаковых ответов.
        bool alreadyHandled = primed && (updId < nextOffset);

        if (primed && !alreadyHandled) {
          int chatIdx = resp.indexOf("\"chat\":", idEnd);
          int textIdx = resp.indexOf("\"text\":", idEnd);
          if (chatIdx != -1 && chatIdx < limit && textIdx != -1 && textIdx < limit) {
            int cIdIdx = resp.indexOf("\"id\":", chatIdx);
            int cIdEnd = resp.indexOf(",", cIdIdx);
            if (cIdIdx != -1 && cIdEnd != -1 && cIdEnd < limit) {
              String chatId = resp.substring(cIdIdx + 5, cIdEnd);
              chatId.trim();
              chatId.replace("\"", "");
              if (chatId == S.tg_chat_id) {
                int tStart = resp.indexOf("\"", textIdx + 7);
                int tEnd = (tStart == -1) ? -1 : resp.indexOf("\"", tStart + 1);
                if (tStart != -1 && tEnd != -1 && tEnd < limit) {
                  processTelegramCommand(resp.substring(tStart + 1, tEnd));
                }
              }
            }
          }
        }
        idx = limit;
      }

      // Сдвигаем offset ТОЛЬКО если что-то действительно пришло. Раньше он рос
      // на +1 в каждом пустом опросе (то есть примерно каждые 5 секунд) и за
      // час убегал на сотни вперёд. После этого Telegram на такой offset молча
      // подтверждал и удалял новые команды, не отдавая их нам, — бот «глох».
      if (sawAny && maxSeen + 1 > nextOffset) nextOffset = maxSeen + 1;

      if (!primed) {
        // Первый успешный опрос только синхронизирует позицию: накопившийся
        // за время простоя бэклог команд не выполняем. Если очередь пуста,
        // оставлять offset = -1 нельзя (см. комментарий к nextOffset) —
        // переходим на 0, что по API означает «всё, что ещё не подтверждено».
        if (!sawAny) nextOffset = 0;
        primed = true;
      }
      DBG("[TG] offset=%ld, обновлений в ответе: %s", nextOffset, sawAny ? "есть" : "нет");
    }

    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

bool requireOtaAuth(){
  if(!server.authenticate(OTA_USER, OTA_PASS)){
    server.requestAuthentication();
    return false;
  }
  return true;
}

// ---- Storage ----
// Допустимые значения wifi_power_t (0.25 dBm на единицу).
bool isValidTxPower(int v){
  static const int allowed[] = {8,20,28,34,44,52,60,68,74,76,78};
  for (unsigned i=0;i<sizeof(allowed)/sizeof(allowed[0]);i++) if(allowed[i]==v) return true;
  return false;
}

void loadSettings(){
  settingsLock();
  prefs.begin("terr",true);
  S.t1_min_day=prefs.getFloat("t1mind",S.t1_min_day); S.t1_max_day=prefs.getFloat("t1maxd",S.t1_max_day);
  S.t2_min_day=prefs.getFloat("t2mind",S.t2_min_day); S.t2_max_day=prefs.getFloat("t2maxd",S.t2_max_day);
  S.t1_min_night=prefs.getFloat("t1minn",S.t1_min_night); S.t1_max_night=prefs.getFloat("t1maxn",S.t1_max_night);
  S.t2_min_night=prefs.getFloat("t2minn",S.t2_min_night); S.t2_max_night=prefs.getFloat("t2maxn",S.t2_max_night);

  S.heat_off_delta = prefs.getFloat("hDel", S.heat_off_delta);
  if(S.heat_off_delta < 0.5) S.heat_off_delta = 0.5;
  if(S.heat_off_delta > 10.0) S.heat_off_delta = 10.0;

  S.day_on_h=prefs.getUChar("dOnH",S.day_on_h); S.day_on_m=prefs.getUChar("dOnM",S.day_on_m);
  S.day_off_h=prefs.getUChar("dOffH",S.day_off_h); S.day_off_m=prefs.getUChar("dOffM",S.day_off_m);
  S.uv_on_h=prefs.getUChar("uOnH",S.uv_on_h);   S.uv_on_m=prefs.getUChar("uOnM",S.uv_on_m);
  S.uv_off_h=prefs.getUChar("uOffH",S.uv_off_h); S.uv_off_m=prefs.getUChar("uOffM",S.uv_off_m);
  S.ac_on_h=prefs.getUChar("acOnH",S.ac_on_h); S.ac_on_m=prefs.getUChar("acOnM",S.ac_on_m);
  S.ac_off_h=prefs.getUChar("acOffH",S.ac_off_h); S.ac_off_m=prefs.getUChar("acOffM",S.ac_off_m);
  S.lamp_map[0]=prefs.getUChar("mapD",S.lamp_map[0]);
  S.lamp_map[1]=prefs.getUChar("mapU",S.lamp_map[1]);
  S.lamp_map[2]=prefs.getUChar("mapH",S.lamp_map[2]);
  S.manual[0]=prefs.getUChar("mD",S.manual[0]);
  S.manual[1]=prefs.getUChar("mU",S.manual[1]);
  S.manual[2]=prefs.getUChar("mH",S.manual[2]);
  S.manual[3]=prefs.getUChar("m4",S.manual[3]);
  S.wifi_ssid=prefs.getString("ssid",S.wifi_ssid); S.wifi_pass=prefs.getString("pass",S.wifi_pass);
  S.wifi_tx_power=prefs.getInt("txPow",S.wifi_tx_power);
  S.tz_offset_min=prefs.getInt("tz",S.tz_offset_min); S.ntp_host=prefs.getString("ntp",S.ntp_host);
  S.tg_token=prefs.getString("tgTok",S.tg_token); S.tg_chat_id=prefs.getString("tgChat",S.tg_chat_id);

  S.mqtt_enable=prefs.getBool("mqEn",S.mqtt_enable);
  S.mqtt_host=prefs.getString("mqHost",S.mqtt_host);
  S.mqtt_port=prefs.getInt("mqPort",S.mqtt_port);
  S.mqtt_user=prefs.getString("mqUser",S.mqtt_user);
  S.mqtt_pass=prefs.getString("mqPass",S.mqtt_pass);

  S.ac_on_day=prefs.getFloat("acOnD",S.ac_on_day); S.ac_off_day=prefs.getFloat("acOffD",S.ac_off_day);
  S.ac_on_night=prefs.getFloat("acOnN",S.ac_on_night); S.ac_off_night=prefs.getFloat("acOffN",S.ac_off_night);
  S.ac_manual=prefs.getUChar("acMan",S.ac_manual);
  S.ac_manual_temp=prefs.getFloat("acManT",S.ac_manual_temp);
  S.ac_manual_speed=prefs.getUChar("acManS",S.ac_manual_speed);
  S.ac_protocol=prefs.getShort("acProto",S.ac_protocol);
  S.ac_model=prefs.getShort("acModel",S.ac_model);
  prefs.end();
  settingsUnlock();

  auto norm=[&](float &a,float &b){ if(b<a){float t=a;a=b;b=t;} };
  norm(S.t1_min_day,S.t1_max_day);
  norm(S.t2_min_day,S.t2_max_day);
  norm(S.t1_min_night,S.t1_max_night);
  norm(S.t2_min_night,S.t2_max_night);

  // Значения из NVS могут быть от старой прошивки или повреждены — проверяем.
  for(int i=0;i<3;i++){
    if(S.lamp_map[i]<1 || S.lamp_map[i]>4) S.lamp_map[i]=i+1;
  }
  for(int i=0;i<4;i++){
    if(S.manual[i]>2) S.manual[i]=0;
  }
  if(S.ac_manual>2) S.ac_manual=0;
  if(!isValidTxPower(S.wifi_tx_power)) S.wifi_tx_power=60; // 15 dBm
  if(S.day_on_h>23) S.day_on_h=8;   if(S.day_on_m>59) S.day_on_m=0;
  if(S.day_off_h>23) S.day_off_h=20; if(S.day_off_m>59) S.day_off_m=0;
  if(S.uv_on_h>23) S.uv_on_h=8;     if(S.uv_on_m>59) S.uv_on_m=0;
  if(S.uv_off_h>23) S.uv_off_h=19;  if(S.uv_off_m>59) S.uv_off_m=0;
  if(S.ac_on_h>23) S.ac_on_h=8;     if(S.ac_on_m>59) S.ac_on_m=0;
  if(S.ac_off_h>23) S.ac_off_h=20;  if(S.ac_off_m>59) S.ac_off_m=0;
  if(S.tz_offset_min<-840 || S.tz_offset_min>840) S.tz_offset_min=300;
  if(S.mqtt_port<1 || S.mqtt_port>65535) S.mqtt_port=1883;
}
void saveSettings(){
  settingsLock();
  prefs.begin("terr",false);
  prefs.putFloat("t1mind",S.t1_min_day); prefs.putFloat("t1maxd",S.t1_max_day);
  prefs.putFloat("t2mind",S.t2_min_day); prefs.putFloat("t2maxd",S.t2_max_day);
  prefs.putFloat("t1minn",S.t1_min_night); prefs.putFloat("t1maxn",S.t1_max_night);
  prefs.putFloat("t2minn",S.t2_min_night); prefs.putFloat("t2maxn",S.t2_max_night);

  prefs.putFloat("hDel", S.heat_off_delta);

  prefs.putUChar("dOnH",S.day_on_h); prefs.putUChar("dOnM",S.day_on_m);
  prefs.putUChar("dOffH",S.day_off_h); prefs.putUChar("dOffM",S.day_off_m);
  prefs.putUChar("uOnH",S.uv_on_h); prefs.putUChar("uOnM",S.uv_on_m);
  prefs.putUChar("uOffH",S.uv_off_h); prefs.putUChar("uOffM",S.uv_off_m);
  prefs.putUChar("acOnH",S.ac_on_h); prefs.putUChar("acOnM",S.ac_on_m);
  prefs.putUChar("acOffH",S.ac_off_h); prefs.putUChar("acOffM",S.ac_off_m);
  prefs.putUChar("mapD",S.lamp_map[0]);
  prefs.putUChar("mapU",S.lamp_map[1]);
  prefs.putUChar("mapH",S.lamp_map[2]);
  prefs.putUChar("mD",S.manual[0]);
  prefs.putUChar("mU",S.manual[1]);
  prefs.putUChar("mH",S.manual[2]);
  prefs.putUChar("m4",S.manual[3]);
  prefs.putString("ssid",S.wifi_ssid); prefs.putString("pass",S.wifi_pass);
  prefs.putInt("txPow",S.wifi_tx_power);
  prefs.putInt("tz",S.tz_offset_min); prefs.putString("ntp",S.ntp_host);
  prefs.putString("tgTok",S.tg_token); prefs.putString("tgChat",S.tg_chat_id);

  prefs.putBool("mqEn",S.mqtt_enable);
  prefs.putString("mqHost",S.mqtt_host);
  prefs.putInt("mqPort",S.mqtt_port);
  prefs.putString("mqUser",S.mqtt_user);
  prefs.putString("mqPass",S.mqtt_pass);

  prefs.putFloat("acOnD",S.ac_on_day); prefs.putFloat("acOffD",S.ac_off_day);
  prefs.putFloat("acOnN",S.ac_on_night); prefs.putFloat("acOffN",S.ac_off_night);
  prefs.putUChar("acMan",S.ac_manual);
  prefs.putFloat("acManT",S.ac_manual_temp);
  prefs.putUChar("acManS",S.ac_manual_speed);
  prefs.putShort("acProto",S.ac_protocol);
  prefs.putShort("acModel",S.ac_model);
  prefs.end();
  settingsUnlock();
}

// ---- Time ----
String timeStr(){
  char b[9];
  if(rtc_ok){
    DateTime n=rtc.now();
    snprintf(b,9,"%02d:%02d:%02d",n.hour(),n.minute(),n.second());
  } else {
    time_t t;
    time(&t);
    if(t>1700000000){
      t+=(time_t)S.tz_offset_min*60;
      tm* lt=gmtime(&t);
      snprintf(b,9,"%02d:%02d:%02d",lt->tm_hour,lt->tm_min,lt->tm_sec);
    } else {
      snprintf(b,9,"--:--:--");
    }
  }
  return b;
}

// NTP: выставляем системное время и, если есть, обновляем RTC
bool syncNTP() {
  if (!staOk || WiFi.status() != WL_CONNECTED) {
    DBG("[NTP] No STA, skip");
    return false;
  }

  const char* servers[] = {
    S.ntp_host.c_str(),
    "time.google.com",
    "time.cloudflare.com",
    "pool.ntp.org"
  };

  for (const char* host : servers) {
    if (!host || !host[0]) continue;

    DBG("[NTP] try %s", host);

    if (!ntpUDP.begin(2390)) {
      DBG("[NTP] UDP begin fail");
      continue;
    }

    memset(ntpPacket, 0, NTP_PACKET_SIZE);
    ntpPacket[0]  = 0b11100011; // LI, Version, Mode
    ntpPacket[1]  = 0;          // Stratum
    ntpPacket[2]  = 6;          // Polling Interval
    ntpPacket[3]  = 0xEC;       // Peer Clock Precision
    ntpPacket[12] = 49;
    ntpPacket[13] = 0x4E;
    ntpPacket[14] = 49;
    ntpPacket[15] = 52;

    IPAddress ntpIP;
    if (!WiFi.hostByName(host, ntpIP)) {
      DBG("[NTP] DNS fail for %s", host);
      ntpUDP.stop();
      continue;
    }

    ntpUDP.beginPacket(ntpIP, 123);
    ntpUDP.write(ntpPacket, NTP_PACKET_SIZE);
    ntpUDP.endPacket();

    uint32_t start = millis();
    bool got = false;
    time_t unixTime = 0;

    while (millis() - start < 2000) {
      int size = ntpUDP.parsePacket();
      if (size >= NTP_PACKET_SIZE) {
        // Принимаем только ответ от того адреса, которому слали запрос.
        if (ntpUDP.remoteIP() != ntpIP) { ntpUDP.flush(); continue; }
        ntpUDP.read(ntpPacket, NTP_PACKET_SIZE);

        unsigned long highWord       = word(ntpPacket[40], ntpPacket[41]);
        unsigned long lowWord        = word(ntpPacket[42], ntpPacket[43]);
        unsigned long secsSince1900  = (highWord << 16) | lowWord;
        const unsigned long seventyYears = 2208988800UL;
        if (secsSince1900 <= seventyYears) { // мусор вместо метки времени
          DBG("[NTP] bogus timestamp from %s", host);
          break;
        }
        unixTime = (time_t)(secsSince1900 - seventyYears);
        // 2023-11-14 .. 2100 — за пределами этого диапазона ответ не берём,
        // иначе одним битым пакетом сбивается всё расписание.
        if (unixTime < 1700000000L || unixTime > 4102444800L) {
          DBG("[NTP] timestamp out of range from %s", host);
          break;
        }
        got = true;
        break;
      }
      delay(10);
    }

    ntpUDP.stop();

    if (!got) {
      DBG("[NTP] timeout for %s", host);
      continue;
    }

    // 1) системные часы
    struct timeval tv;
    tv.tv_sec  = unixTime;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
    DBG("[NTP] system clock updated");

    // 2) RTC, если есть
    if (!rtc_ok) {
      rtc_ok = rtc.begin(&Wire1RTC);
    }

    if (rtc_ok) {
      time_t local = unixTime + (time_t)S.tz_offset_min * 60;
      tm* lt = gmtime(&local);
      rtc.adjust(DateTime(1900 + lt->tm_year,
                          1 + lt->tm_mon,
                          lt->tm_mday,
                          lt->tm_hour,
                          lt->tm_min,
                          lt->tm_sec));
      DBG("[NTP] RTC updated");
    } else {
      DBG("[NTP] RTC not available, using only system clock");
    }

    msNtp = millis();
    ntpDue = false;
    return true;
  }

  // Важно отметить попытку и при неудаче: иначе условие в loop() остаётся
  // истинным и syncNTP() (до 8 с блокировки) вызывается каждую итерацию.
  msNtp = millis() - (NTP_EVERY - NTP_RETRY_MS);
  ntpDue = false;
  DBG("[NTP] failed, retry in %lus", (unsigned long)(NTP_RETRY_MS/1000));
  return false;
}

// ---- Wi-Fi debug helpers ----
const char* wlStatusName(wl_status_t s){
  switch(s){
    case WL_IDLE_STATUS: return "IDLE";
    case WL_NO_SSID_AVAIL: return "NO_SSID";
    case WL_SCAN_COMPLETED: return "SCAN_DONE";
    case WL_CONNECTED: return "CONNECTED";
    case WL_CONNECT_FAILED: return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONN_LOST";
    case WL_DISCONNECTED: return "DISCONNECTED";
    default: return "UNKNOWN";
  }
}
// Тип шифрования сети — по нему сразу видно, поддерживается ли она вообще.
const char* authModeName(wifi_auth_mode_t m){
  switch(m){
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA-PSK";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2-PSK";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2-PSK";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-ENTERPRISE";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3-PSK";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3-PSK";
    case WIFI_AUTH_WAPI_PSK:        return "WAPI-PSK";
    default:                        return "UNKNOWN";
  }
}

const char* wifiPhaseName(){
  switch(wifiPhase){
    case WF_IDLE: return "IDLE (нет SSID)";
    case WF_BACKOFF: return "WAITING (пауза перед попыткой)";
    case WF_SCANNING: return "SCANNING";
    case WF_CONNECTING: return "CONNECTING";
    case WF_CONNECTED: return "CONNECTED";
    default: return "?";
  }
}
String reasonText(uint8_t r){
  switch(r){
    case 1:return "UNSPECIFIED";
    case 2:return "AUTH_EXPIRE";
    case 3:return "AUTH_LEAVE";
    case 4:return "ASSOC_EXPIRE";
    case 5:return "ASSOC_TOOMANY";
    case 6:return "NOT_AUTHED";
    case WIFI_REASON_NO_AP_FOUND:return "NO_AP_FOUND";
    case WIFI_REASON_AUTH_FAIL:return "AUTH_FAIL";
    case WIFI_REASON_BEACON_TIMEOUT:return "BEACON_TIMEOUT";
    default: {char b[16];snprintf(b,16,"REASON_%u",r);return b;}
  }
}

// ---- Wi-Fi events ----
// ВАЖНО: этот колбэк выполняется в системной задаче event-loop. Любые вызовы
// WiFi.disconnect()/mode()/softAP() отсюда реентерантно дёргают стек Wi-Fi и
// рвут текущую попытку ассоциации. Поэтому здесь — только флаги.
void WiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info){
  if(event == ARDUINO_EVENT_WIFI_STA_GOT_IP){
    ev_got_ip = true;
  }
  else if(event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED){
    lastDiscReason = info.wifi_sta_disconnected.reason;
    ev_disconnected = true;
  }
}

// ---- Wi-Fi control / DNS ----
void stopDNS(){ if(dnsUp){ dnsServer.stop(); dnsUp=false; } }
void startDNS(){ if(!dnsUp){ dnsServer.start(DNS_PORT,"*",AP_IP); dnsUp=true; } }

// Мощность передатчика применима только после того, как Wi-Fi запущен,
// иначе esp_wifi_set_max_tx_power возвращает ошибку и настройка теряется.
void applyTxPower(){
  if(!isValidTxPower(S.wifi_tx_power)) S.wifi_tx_power = 78;
  int p = S.wifi_tx_power;
  // При слабом сигнале мощность поднимаем до максимума независимо от настройки.
  // Связь несимметрична: модуль слышит бикон точки, а его собственные кадры
  // на пониженной мощности до неё не доходят — со стороны это выглядит как
  // AUTH_EXPIRE (точка просто не отвечает на аутентификацию).
  if(targetRssi != 0 && targetRssi < -70 && p < 78){
    DBG("[STA] слабый сигнал %d dBm — TX power поднят до максимума", (int)targetRssi);
    p = 78;
  }
  WiFi.setTxPower((wifi_power_t)p);
}

// Поднять softAP на заданном канале, не трогая STA.
// Идемпотентна: повторный вызов с тем же каналом ничего не делает, поэтому
// портал больше не пересоздаётся на каждой неудачной попытке подключения.
void ensureAP(uint8_t channel){
  if(channel<1 || channel>13) channel = 1;
  if(apUp && apChannel==channel){ startDNS(); return; }

  wifi_mode_t m = WiFi.getMode();
  bool staPresent = (m==WIFI_MODE_STA || m==WIFI_MODE_APSTA);
  WiFi.mode(staPresent ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
  WiFi.softAP(AP_SSID, AP_PASS, channel, false, 4);
  apChannel = channel;
  apUp = true;
  startDNS();
  DBG("[AP] up on ch%u, IP=%s", (unsigned)channel, WiFi.softAPIP().toString().c_str());
}

void stopAP(){
  if(!apUp) return;
  stopDNS();
  WiFi.softAPdisconnect(true);
  apUp = false;
  DBG("[AP] down");
}

// Планируем следующую попытку с нарастающей паузой; портал в это время живёт.
void wifiScheduleRetry(const char* why){
  if(wifiFailCount < 200) wifiFailCount++;  // счётчик только для выбора паузы
  unsigned long d = WIFI_RETRY_INTERVAL_MS;
  if(wifiFailCount > 3)  d = 60UL*1000UL;
  if(wifiFailCount > 6)  d = 180UL*1000UL;
  if(wifiFailCount > 10) d = 300UL*1000UL;
  wifiBackoffUntil = millis() + d;
  wifiPhase = WF_BACKOFF;
  wifiPhaseStart = millis();
  isAP = true;
  staOk = false;
  // В паузе STA полностью выключен — так точка доступа держится стабильно
  // и портал доступен для исправления учётки.
  WiFi.disconnect(false,false);
  WiFi.mode(WIFI_AP);
  apUp = false;              // режим сменили — softAP нужно поднять заново
  ensureAP(apChannel);
  DBG("[STA] retry #%u in %lus (%s)", (unsigned)wifiFailCount,
      (unsigned long)(d/1000), why ? why : "-");
}

// Асинхронный поиск нужной сети: узнаём канал и BSSID, чтобы подключаться
// адресно и поднять AP на том же канале (радио у S3 одно на оба интерфейса).
void wifiStartScan(){
  if(!S.wifi_ssid.length()){ wifiPhase = WF_IDLE; return; }
  WiFi.scanDelete();
  WiFi.mode(apUp ? WIFI_AP_STA : WIFI_STA);
  if(WiFi.scanNetworks(true /*async*/, true /*show hidden*/) == WIFI_SCAN_FAILED){
    wifiScheduleRetry("scan start failed");
    return;
  }
  wifiPhase = WF_SCANNING;
  wifiPhaseStart = millis();
  DBG("[STA] scanning for '%s'...", S.wifi_ssid.c_str());
}

// Запуск ассоциации. channel==0 — обычный begin() со сканом внутри драйвера.
void wifiBeginConnect(uint8_t channel, const uint8_t* bssid){
  // На время попытки softAP гасим полностью. У ESP32-S3 одно радио на оба
  // интерфейса: в режиме AP+STA станции недоступен WPA3-SAE, а согласование
  // PMF часто срывается — именно это даёт reason=AUTH_EXPIRE на роутерах
  // с WPA2/WPA3-mixed. Портал вернётся, если попытка не удастся.
  stopAP();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  // Минимальный уровень по умолчанию — WPA2. Роутеры в режиме WPA/WPA2-mixed
  // или с TKIP при этом отбрасываются ещё до аутентификации.
  WiFi.setMinSecurity(WIFI_AUTH_WPA_PSK);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  // Явно разрешаем 802.11b: у него самые низкие скорости и, соответственно,
  // самая высокая чувствительность — на слабом сигнале ассоциация проходит,
  // когда на 11g/n кадры уже теряются.
  esp_wifi_set_protocol(WIFI_IF_STA,
                        WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
  applyTxPower();

  connChannel = channel;
  wifiQuickCount = 0;
  wifiQuickRetry = false;

  uint8_t mac[6]={0}; esp_wifi_get_mac(WIFI_IF_STA,mac);
  DBG("[STA] MAC=%02X:%02X:%02X:%02X:%02X:%02X",mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
  DBG("[STA] begin '%s' (ssid %u chars, pass %u chars) ch=%u %s",
      S.wifi_ssid.c_str(), (unsigned)S.wifi_ssid.length(),
      (unsigned)S.wifi_pass.length(), (unsigned)channel,
      bssid ? "(bssid pinned)" : "");

  WiFi.begin(S.wifi_ssid.c_str(), S.wifi_pass.c_str(), channel, bssid, true);
  wifiPhase = WF_CONNECTING;
  wifiPhaseStart = millis();
}

// Причины, при которых ждать таймаут бессмысленно.
bool wifiFatalReason(uint8_t r){
  return r == WIFI_REASON_AUTH_FAIL
      || r == WIFI_REASON_NO_AP_FOUND
      || r == WIFI_REASON_HANDSHAKE_TIMEOUT;
}

void wifiOnGotIp(){
  staOk = true;
  isAP = false;
  wifiFailCount = 0;
  wifiPhase = WF_CONNECTED;
  wifiPhaseStart = millis();
  DBG("[STA] connected: %s RSSI=%d ch=%d",
      WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
  // По замыслу схемы после успешного подключения работаем STA-only:
  // так AP не мешает станции и не отъедает эфирное время.
  stopAP();
  WiFi.mode(WIFI_STA);
  applyTxPower();
  ntpDue = true;   // первичная синхронизация времени — теперь она реально срабатывает
}

void wifiOnDisconnected(){
  DBG("[STA] disconnected, reason=%s", reasonText(lastDiscReason).c_str());

  if(wifiPhase == WF_CONNECTED){
    // Связь была и пропала — поднимаем портал и сразу пробуем заново.
    staOk = false;
    isAP = true;
    WiFi.mode(WIFI_AP);
    apUp = false;
    ensureAP(apChannel);
    wifiFailCount = 0;
    wifiBackoffUntil = millis();
    wifiPhase = WF_BACKOFF;
    return;
  }

  if(wifiPhase == WF_CONNECTING){
    // Промежуточные DISCONNECTED в процессе ассоциации — норма. Раньше именно
    // здесь вызывался ensureAP(), который гасил STA и делал подключение
    // невозможным. Теперь ждём таймаут и обрываем только по фатальным причинам.
    if(wifiFatalReason(lastDiscReason)){
      if(lastDiscReason == WIFI_REASON_AUTH_FAIL ||
         lastDiscReason == WIFI_REASON_HANDSHAKE_TIMEOUT){
        DBG("[STA] auth rejected — проверьте пароль Wi-Fi");
      }
      WiFi.disconnect(false,false);
      wifiScheduleRetry(reasonText(lastDiscReason).c_str());
      return;
    }
    // «Протухшая» аутентификация/ассоциация: точка не ответила вовремя.
    // Ждать полный таймаут смысла нет — повторяем сразу, обычно помогает.
    if(lastDiscReason == WIFI_REASON_AUTH_EXPIRE ||
       lastDiscReason == WIFI_REASON_ASSOC_EXPIRE ||
       lastDiscReason == WIFI_REASON_NOT_AUTHED ||
       lastDiscReason == WIFI_REASON_NOT_ASSOCED){
      if(wifiQuickCount < WIFI_QUICK_RETRY_MAX) wifiQuickRetry = true;
    }
  }
}

// Вызывается из loop(): единственное место, где трогаем стек Wi-Fi.
void wifiTick(){
  unsigned long ms = millis();

  if(ev_got_ip){ ev_got_ip = false; wifiOnGotIp(); }
  if(ev_disconnected){ ev_disconnected = false; wifiOnDisconnected(); }

  switch(wifiPhase){
    case WF_IDLE:
      // Учётку могли задать через веб/CLI — тогда стартуем цикл подключения.
      if(S.wifi_ssid.length()){
        wifiBackoffUntil = ms;
        wifiPhase = WF_BACKOFF;
      }
      break;

    case WF_BACKOFF:
      if(!S.wifi_ssid.length()){ wifiPhase = WF_IDLE; break; }
      if((long)(ms - wifiBackoffUntil) >= 0){
        // После нескольких неудач адресного подключения чередуем стратегию:
        // обычный begin() без скана помогает для скрытых SSID и роутеров,
        // раздающих один SSID с нескольких BSSID.
        if(wifiFailCount >= WIFI_DIRECT_AFTER_FAILS && (wifiFailCount & 1)){
          DBG("[STA] fallback: direct begin() without scan");
          wifiBeginConnect(0, nullptr);
        } else {
          wifiStartScan();
        }
      }
      break;

    case WF_SCANNING: {
      int n = WiFi.scanComplete();
      if(n == WIFI_SCAN_RUNNING){
        if(ms - wifiPhaseStart > WIFI_SCAN_TIMEOUT_MS){
          WiFi.scanDelete();
          wifiScheduleRetry("scan timeout");
        }
        break;
      }
      if(n < 0){ wifiScheduleRetry("scan error"); break; }

      int best = -1; int32_t bestRssi = -127;
      for(int i=0;i<n;i++){
        if(WiFi.SSID(i) == S.wifi_ssid && WiFi.RSSI(i) > bestRssi){
          bestRssi = WiFi.RSSI(i);
          best = i;
        }
      }
      if(best < 0){
        WiFi.scanDelete();
        DBG("[STA] '%s' не найдена среди %d сетей", S.wifi_ssid.c_str(), n);
        wifiScheduleRetry("ssid not found");
        break;
      }

      targetChannel = (uint8_t)WiFi.channel(best);
      targetRssi = bestRssi;
      memcpy(targetBssid, WiFi.BSSID(best), 6);
      targetBssidValid = true;
      {
        wifi_auth_mode_t am = WiFi.encryptionType(best);
        DBG("[STA] найдена: ch=%u RSSI=%d auth=%s BSSID=%s",
            (unsigned)targetChannel, (int)bestRssi, authModeName(am),
            WiFi.BSSIDstr(best).c_str());
        if(am == WIFI_AUTH_WPA2_ENTERPRISE){
          DBG("[STA] сеть корпоративная (802.1X) — логин/пароль такой сети "
              "этой прошивкой не поддерживается");
        }
        if(bestRssi < -75){
          DBG("[STA] ВНИМАНИЕ: сигнал %d dBm — на грани. Ассоциация может "
              "срываться (AUTH_EXPIRE). Нужна антенна/перестановка ближе к точке.",
              (int)bestRssi);
        }
      }
      WiFi.scanDelete();
      // Первую попытку делаем без привязки к BSSID: жёсткий BSSID помогает
      // не всегда, а мешает роутерам с несколькими радиомодулями.
      wifiBeginConnect(targetChannel, nullptr);
      break;
    }

    case WF_CONNECTING:
      if(wifiQuickRetry){
        wifiQuickRetry = false;
        wifiQuickCount++;
        // Повтор уже без привязки к BSSID — если точка раздаёт один SSID
        // с нескольких радио, жёсткий BSSID мешает.
        DBG("[STA] quick retry %u/%u after %s",
            (unsigned)wifiQuickCount, (unsigned)WIFI_QUICK_RETRY_MAX,
            reasonText(lastDiscReason).c_str());
        WiFi.disconnect(false,false);
        WiFi.begin(S.wifi_ssid.c_str(), S.wifi_pass.c_str(), connChannel, nullptr, true);
        wifiPhaseStart = ms;
        break;
      }
      if(ms - wifiPhaseStart > WIFI_CONNECT_TIMEOUT_MS){
        WiFi.disconnect(false,false);
        wifiScheduleRetry("connect timeout");
      }
      break;

    case WF_CONNECTED:
      // Сторожевая проверка на случай, если событие разрыва потерялось.
      if(WiFi.status() != WL_CONNECTED){
        staOk = false;
        isAP = true;
        ensureAP(apChannel);
        wifiBackoffUntil = ms;
        wifiPhase = WF_BACKOFF;
      }
      break;
  }
}

// Запустить цикл подключения немедленно (после сохранения новой учётки).
void connectSTA(){
  wifiFailCount = 0;
  targetBssidValid = false;
  if(!S.wifi_ssid.length()){
    wifiPhase = WF_IDLE;
    isAP = true;
    ensureAP(apChannel);
    return;
  }
  if(staOk){ WiFi.disconnect(false,false); staOk=false; isAP=true; }
  ensureAP(apChannel);
  wifiBackoffUntil = millis();
  wifiPhase = WF_BACKOFF;
}

// Первая попытка при старте
void trySTA(){
  isAP = true;
  ensureAP(1);              // портал поднимаем сразу и держим до успеха
  if(!S.wifi_ssid.length()){
    wifiPhase = WF_IDLE;
    return;
  }
  wifiBackoffUntil = millis();
  wifiPhase = WF_BACKOFF;
}

void wifiClearAndAP(){
  S.wifi_ssid="";
  S.wifi_pass="";
  saveSettings();
  staOk = false;
  isAP = true;
  wifiPhase = WF_IDLE;
  WiFi.disconnect(true,false);
  ensureAP(apChannel);
  Serial.println("Wi-Fi creds cleared. AP: Terrarium Setup 192.168.4.1");
}

// ---- Web UI ----
String head(const char* t){
  return String(F(
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<style>"
    "body{font:14px system-ui,Arial;margin:16px}"
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:12px}"
    ".card{border:1px solid #ddd;border-radius:8px;padding:12px}"
    "input,select{display:block;margin:6px 0;padding:6px;width:100%}"
    "button{padding:6px 10px}"
    "label{font-weight:600;margin-top:4px;display:block}"
    "</style></head><body><h1>"
  ))+t+"</h1>";
}
String foot(){
  return F("<p><a href='/'>Dashboard</a> | <a href='/settings'>Settings</a> | <a href='/ac'>Air Conditioner</a> | <a href='/i2cscan'>I2C Scan</a> | <a href='/wifiinfo'>Wi-Fi Info</a> | <a href='/update'>OTA Update</a> | <a href='/reboot'>Reboot</a></p></body></html>");
}

void handleRoot(){
  String s=head("Dashboard");
  s+="<div class=grid>";
  int ch,cm;
  bool dayWin = getLocalHM(ch,cm) ? isDayPeriod(ch,cm) : true;
  s+="<div class=card><b>Network</b><br>Mode: "+String(staOk?"STA":"AP")+
     "<br>Wi-Fi: "+wifiPhaseName()+
     "<br>IP: "+ipStr()+
     "<br>SSID: "+(S.wifi_ssid.length()?S.wifi_ssid:"(unset)")+
     "<br>MQTT: "+mqttStatusText()+
     "<br>Time: "+timeStr()+" ("+(dayWin?"DAY":"NIGHT")+")</div>";

  s+="<div class=card><b>Sensors</b><br>"
     "T1 Hot: "+(isnan(tHot)?String("--"):String(tHot,1))+" °C / H1: "+(isnan(hHot)?String("--"):String(hHot,0))+" %"
     "<br>T2 Shade: "+(isnan(tShade)?String("--"):String(tShade,1))+" °C / H2: "+(isnan(hShade)?String("--"):String(hShade,0))+" %"
     "<br><small>T1 — зона прогрева; T2 — зона тени</small></div>";

  s+="<div class=card><b>Relays</b><br>";
  // Для каждого канала показываем не только режим, но и кто его поставил и
  // когда — без этого разбор «почему переключилось само» упирается в догадки.
  {
    const char* label[4] = {"Daylight (R1)","UV (R2)","Heat (R3)","Relay4 (R4)"};
    for(int i=0;i<4;i++){
      s+=String(label[i])+": "+String(relayGet(i)?"ON":"OFF")+
         " (mode "+String(S.manual[i])+
         // Источник — всегда одна из наших констант, не пользовательский ввод.
         ", задал: "+relayLastModeSrc[i]+
         ", "+agoStr(relayLastModeMs[i])+")<br>";
    }
  }
  s+="AC (LG): "+String(ac_is_on?"ON":"OFF")+" (mode "+String(S.ac_manual)+
     ", задал: "+acLastModeSrc+", "+agoStr(acLastModeMs)+")<br>";
  if(acOffVerify){
    s+="<span style='color:#b26a00'>Контроль выключения: повторов "+
       String(acOffRetries)+", идёт "+String((millis()-acOffVerifyStart)/60000UL)+
       " мин</span><br>";
  }
  s+="<small>mode: 0=AUTO, 1=OFF, 2=ON</small></div>";

  s+="</div>"+foot();
  server.send(200,"text/html; charset=utf-8",s);
}

void handleWifiInfo(){
  String s=head("Wi-Fi Info");
  s+="<div class=card><pre>";
  s+=String("Mode: ")+(staOk?"STA":"AP")+"\n";
  s+="Phase: "+String(wifiPhaseName())+"  fails: "+String(wifiFailCount)+"\n";
  s+="AP: "+String(apUp?"up":"down")+"  ch:"+String(apChannel)+"\n";
  s+="IP: "+ipStr()+"\n";
  s+="Status: "+String(wlStatusName(WiFi.status()))+"\n";
  s+="LastDiscReason: "+reasonText(lastDiscReason)+"\n";
  s+="MAC: "+WiFi.macAddress()+"\n";
  if(targetBssidValid){
    char bb[24];
    snprintf(bb,sizeof(bb),"%02X:%02X:%02X:%02X:%02X:%02X",
             targetBssid[0],targetBssid[1],targetBssid[2],
             targetBssid[3],targetBssid[4],targetBssid[5]);
    s+="Target: ch "+String(targetChannel)+"  RSSI "+String(targetRssi)+
       " dBm  BSSID "+String(bb)+"\n";
    if(targetRssi < -75) s+="  ! сигнал на грани — вероятны срывы ассоциации\n";
  }
  if(WiFi.status()==WL_CONNECTED){
    wifi_ap_record_t ap{};
    if(esp_wifi_sta_get_ap_info(&ap)==ESP_OK){
      s+="SSID: "+WiFi.SSID()+"  RSSI: "+String(WiFi.RSSI())+
         " dBm  BSSID: "+WiFi.BSSIDstr()+
         "  ch:"+String(ap.primary)+"  auth:"+String(ap.authmode)+"\n";
    }else{
      s+="SSID: "+WiFi.SSID()+"  RSSI: "+String(WiFi.RSSI())+
         " dBm  BSSID: "+WiFi.BSSIDstr()+"\n";
    }
  }
  s+="</pre></div>"+foot();
  server.send(200,"text/html; charset=utf-8",s);
}

void handleSettings(){
  char b[8]; String s=head("Settings");
  s+="<form method=POST action='/save'><div class=grid>";

  s+="<div class=card><b>Wi-Fi</b>"
     "<label>SSID</label><input name='ssid' value='"+S.wifi_ssid+"'>"
     "<label>Password</label><input name='pass' type='password' value='"+S.wifi_pass+"'>"
     "<label>Tx Power (Signal Strength)</label><select name='txPow'>"
     "<option value='78'"+String(S.wifi_tx_power==78?" selected":"")+">19.5 dBm (Max / 100mW)</option>"
     "<option value='68'"+String(S.wifi_tx_power==68?" selected":"")+">17.0 dBm (~50mW)</option>"
     "<option value='60'"+String(S.wifi_tx_power==60?" selected":"")+">15.0 dBm (~30mW)</option>"
     "<option value='52'"+String(S.wifi_tx_power==52?" selected":"")+">13.0 dBm (~20mW)</option>"
     "<option value='34'"+String(S.wifi_tx_power==34?" selected":"")+">8.5 dBm (Low)</option>"
     "</select>"
     "<button name='action' value='wifi'>Save & Connect</button>"
     "<p><a href='/ap'>Force AP</a> | <a href='/timesync'>Sync time</a> | <a href='/wifiinfo'>Wi-Fi info</a></p>"
     "</div>";

  snprintf(b,8,"%02u:%02u",S.day_on_h,S.day_on_m); String dOn=b;
  snprintf(b,8,"%02u:%02u",S.day_off_h,S.day_off_m); String dOff=b;
  snprintf(b,8,"%02u:%02u",S.uv_on_h,S.uv_on_m);   String uOn=b;
  snprintf(b,8,"%02u:%02u",S.uv_off_h,S.uv_off_m); String uOff=b;
  snprintf(b,8,"%02u:%02u",S.ac_on_h,S.ac_on_m);   String acOnS=b;
  snprintf(b,8,"%02u:%02u",S.ac_off_h,S.ac_off_m); String acOffS=b;

  s+="<div class=card><b>Schedules</b>"
     "<label>Day ON</label><input name='day_on' type='time' value='"+dOn+"'>"
     "<label>Day OFF</label><input name='day_off' type='time' value='"+dOff+"'>"
     "<label>UV ON</label><input name='uv_on' type='time' value='"+uOn+"'>"
     "<label>UV OFF</label><input name='uv_off' type='time' value='"+uOff+"'>"
     "<label>AC ON</label><input name='ac_on' type='time' value='"+acOnS+"'>"
     "<label>AC OFF</label><input name='ac_off' type='time' value='"+acOffS+"'>"
     "</div>";

  s+="<div class=card><b>Day thresholds (°C)</b>"
     "<small><br>T1 — зона прогрева, T2 — тень</small>"
     "<label>T1 Min/Max (day)</label>"
     "<input name='t1mind' type='number' step='0.1' value='"+String(S.t1_min_day,1)+"'>"
     "<input name='t1maxd' type='number' step='0.1' value='"+String(S.t1_max_day,1)+"'>"
     "<label>T2 Min/Max (day)</label>"
     "<input name='t2mind' type='number' step='0.1' value='"+String(S.t2_min_day,1)+"'>"
     "<input name='t2maxd' type='number' step='0.1' value='"+String(S.t2_max_day,1)+"'>"
     "</div>";

  s+="<div class=card><b>Night thresholds (°C)</b>"
     "<label>T1 Min/Max (night)</label>"
     "<input name='t1minn' type='number' step='0.1' value='"+String(S.t1_min_night,1)+"'>"
     "<input name='t1maxn' type='number' step='0.1' value='"+String(S.t1_max_night,1)+"'>"
     "<label>T2 Min/Max (night)</label>"
     "<input name='t2minn' type='number' step='0.1' value='"+String(S.t2_min_night,1)+"'>"
     "<input name='t2maxn' type='number' step='0.1' value='"+String(S.t2_max_night,1)+"'>"
     "</div>";

  s+="<div class=card><b>Heat control</b>"
     "<label>Heat OFF delta (°C)</label>"
     "<input name='hDel' type='number' step='0.1' value='"+String(S.heat_off_delta,1)+"'>"
     "<small>Догрев выключится при достижении Tmin + Δ. Max остаётся аварийным пределом.</small>"
     "</div>";

  s+="<div class=card><b>Air Conditioner (IR)</b>"
     "<label>AC ON (day/night °C)</label>"
     "<input name='acOnD' type='number' step='0.1' value='"+String(S.ac_on_day,1)+"'>"
     "<input name='acOnN' type='number' step='0.1' value='"+String(S.ac_on_night,1)+"'>"
     "<label>AC OFF (day/night °C)</label>"
     "<input name='acOffD' type='number' step='0.1' value='"+String(S.ac_off_day,1)+"'>"
     "<input name='acOffN' type='number' step='0.1' value='"+String(S.ac_off_night,1)+"'>"
     "</div>";

  s+="<div class=card><b>Time</b>"
     "<br>Current: "+timeStr()+"<br><br>"
     "<label>TZ offset (min)</label><input name='tz' type='number' value='"+String(S.tz_offset_min)+"'>"
     "<label>NTP host</label><input name='ntp' value='"+S.ntp_host+"'>"
     "<hr><b>Manual time set</b>"
     "<label>Date</label><input name='mdate' type='date'>"
     "<label>Time</label><input name='mtime' type='time' step='1'>"
     "<button type='button' onclick=\"fetch('/settime?d='+document.querySelector('[name=mdate]').value+'&t='+document.querySelector('[name=mtime]').value).then(r=>r.text()).then(t=>{alert(t);location.reload();})\">Set Time</button>"
     "<hr><button type='button' onclick=\"fetch('/timesync').then(r=>r.text()).then(t=>{alert(t);location.reload();})\">Sync NTP</button>"
     "</div>";

  s+="<div class=card><b>Telegram Notification</b>"
     "<label>Bot Token</label><input name='tgTok' value='"+S.tg_token+"'>"
     "<label>Chat ID</label><input name='tgChat' value='"+S.tg_chat_id+"'>"
     "</div>";

  s+="<div class=card><b>Home Assistant (MQTT)</b>"
     "<label>Включить</label><select name='mqEn'>"
     "<option value='0'"+String(S.mqtt_enable?"":" selected")+">Выключено</option>"
     "<option value='1'"+String(S.mqtt_enable?" selected":"")+">Включено</option>"
     "</select>"
     "<label>Брокер (IP хоста HA)</label><input name='mqHost' value='"+S.mqtt_host+"'>"
     "<label>Порт</label><input name='mqPort' type='number' value='"+String(S.mqtt_port)+"'>"
     "<label>Пользователь</label><input name='mqUser' value='"+S.mqtt_user+"'>"
     "<label>Пароль</label><input name='mqPass' type='password' value='"+S.mqtt_pass+"'>"
     "<small>Состояние: "+mqttStatusText()+"<br>"
     "Устройство появится в HA автоматически (MQTT Discovery), "
     "правки configuration.yaml не нужны.</small>"
     "</div>";

  // Вместе с селектом отдаём скрытое поле "<имя>w" — значение на момент
  // отрисовки страницы. handleSave применит режим только если пользователь
  // действительно его менял (см. там же про устаревшую форму).
  auto addRelaySelect = [&](String idName, const char* label, uint8_t mode){
    s+="<label>"+String(label)+"</label><select name='"+idName+"'>";
    s+="<option value='0'"; if(mode==0)s+=" selected"; s+=">AUTO</option>";
    s+="<option value='1'"; if(mode==1)s+=" selected"; s+=">OFF</option>";
    s+="<option value='2'"; if(mode==2)s+=" selected"; s+=">ON</option>";
    s+="</select>";
    s+="<input type='hidden' name='"+idName+"w' value='"+String((int)mode)+"'>";
  };

  s+="<div class=card><b>Relays manual control</b>";
  addRelaySelect("mD","Daylight (R1)",S.manual[0]);
  addRelaySelect("mU","UV (R2)",S.manual[1]);
  addRelaySelect("mH","Heat (R3)",S.manual[2]);
  addRelaySelect("m4","Relay 4 (free)",S.manual[3]);
  addRelaySelect("acMan","AC (IR)",S.ac_manual);
  
  s+="<small>0=AUTO (по логике контроллера), 1=принудительно выкл, 2=принудительно вкл.<br>"
     "Режимы сохраняются в памяти и <b>переживают перезагрузку</b>.<br>"
     "Сохранение этой страницы меняет только те режимы, которые вы здесь трогали.</small>";
  s+="</div>";

  s+="<div style='grid-column: 1 / -1; margin-top: 10px;'>"
     "<button name='action' value='save' style='background:#4caf50;color:white;font-weight:bold;font-size:1.1em;padding:10px;'>Save All Settings</button>"
     "</div>";

  s+="</div></form>"+foot();
  server.send(200,"text/html; charset=utf-8",s);
}

// Разбор "HH:MM" из <input type=time> с проверкой диапазона:
// раньше "99:99" молча уезжало в настройки и ломало расписание.
void parseHM(const String& v, uint8_t& h, uint8_t& m){
  if(v.length() < 5) return;
  int hh = v.substring(0,2).toInt();
  int mm = v.substring(3,5).toInt();
  if(hh < 0 || hh > 23 || mm < 0 || mm > 59) return;
  h = (uint8_t)hh;
  m = (uint8_t)mm;
}

void handleSave(){
  bool wifiChanged = false;
  if(server.hasArg("ssid")){
    String v=server.arg("ssid");
    if(v != S.wifi_ssid) wifiChanged = true;
    S.wifi_ssid=v;
  }
  if(server.hasArg("pass")){
    String v=server.arg("pass");
    if(v != S.wifi_pass) wifiChanged = true;
    S.wifi_pass=v;
  }
  if(server.hasArg("txPow")){
    int v=server.arg("txPow").toInt();
    if(isValidTxPower(v)) S.wifi_tx_power=v;
  }

  if(server.hasArg("day_on"))  parseHM(server.arg("day_on"),  S.day_on_h,  S.day_on_m);
  if(server.hasArg("day_off")) parseHM(server.arg("day_off"), S.day_off_h, S.day_off_m);
  if(server.hasArg("uv_on"))   parseHM(server.arg("uv_on"),   S.uv_on_h,   S.uv_on_m);
  if(server.hasArg("uv_off"))  parseHM(server.arg("uv_off"),  S.uv_off_h,  S.uv_off_m);
  if(server.hasArg("ac_on"))   parseHM(server.arg("ac_on"),   S.ac_on_h,   S.ac_on_m);
  if(server.hasArg("ac_off"))  parseHM(server.arg("ac_off"),  S.ac_off_h,  S.ac_off_m);

  if(server.hasArg("t1mind")) S.t1_min_day=server.arg("t1mind").toFloat();
  if(server.hasArg("t1maxd")) S.t1_max_day=server.arg("t1maxd").toFloat();
  if(server.hasArg("t2mind")) S.t2_min_day=server.arg("t2mind").toFloat();
  if(server.hasArg("t2maxd")) S.t2_max_day=server.arg("t2maxd").toFloat();
  if(server.hasArg("t1minn")) S.t1_min_night=server.arg("t1minn").toFloat();
  if(server.hasArg("t1maxn")) S.t1_max_night=server.arg("t1maxn").toFloat();
  if(server.hasArg("t2minn")) S.t2_min_night=server.arg("t2minn").toFloat();
  if(server.hasArg("t2maxn")) S.t2_max_night=server.arg("t2maxn").toFloat();

  if(server.hasArg("hDel")) S.heat_off_delta = server.arg("hDel").toFloat();
  if(S.heat_off_delta < 0.5) S.heat_off_delta = 0.5;
  if(S.heat_off_delta > 10.0) S.heat_off_delta = 10.0;

  if(server.hasArg("tz")){
    int v=server.arg("tz").toInt();
    if(v>=-840 && v<=840) S.tz_offset_min=v;  // ±14 ч
  }
  if(server.hasArg("ntp")){
    String v=server.arg("ntp"); v.trim();
    if(v.length()) S.ntp_host=v;              // пустой хост ломал бы syncNTP
  }
  if(server.hasArg("tgTok")) { S.tg_token=server.arg("tgTok"); S.tg_token.trim(); }
  if(server.hasArg("tgChat")) { S.tg_chat_id=server.arg("tgChat"); S.tg_chat_id.trim(); }

  // MQTT: если изменились реквизиты, соединение надо пересобрать — старое
  // живёт с прежним хостом и логином до самого разрыва.
  {
    bool mqttChanged = false;
    if(server.hasArg("mqEn")){
      bool v = server.arg("mqEn").toInt() != 0;
      if(v != S.mqtt_enable) mqttChanged = true;
      S.mqtt_enable = v;
    }
    if(server.hasArg("mqHost")){
      String v=server.arg("mqHost"); v.trim();
      if(v != S.mqtt_host) mqttChanged = true;
      S.mqtt_host=v;
    }
    if(server.hasArg("mqPort")){
      int v=server.arg("mqPort").toInt();
      if(v>0 && v<65536){
        if(v != S.mqtt_port) mqttChanged = true;
        S.mqtt_port=v;
      }
    }
    if(server.hasArg("mqUser")){
      String v=server.arg("mqUser"); v.trim();
      if(v != S.mqtt_user) mqttChanged = true;
      S.mqtt_user=v;
    }
    if(server.hasArg("mqPass")){
      String v=server.arg("mqPass");
      if(v != S.mqtt_pass) mqttChanged = true;
      S.mqtt_pass=v;
    }
    if(mqttChanged) mqttReconnectRequest();
  }

  // Режимы применяем ТОЛЬКО если пользователь менял их в этой форме.
  // Страница /settings могла быть открыта давно (например, пока настраивали
  // MQTT), а режим с тех пор сменили с /ac, из телеграма или из Home
  // Assistant — старое значение из такой формы молча возвращало всё в AUTO.
  // Скрытое поле "<имя>w" хранит значение на момент отрисовки страницы.
  auto applyMode=[&](const char* arg,const char* wasArg,uint8_t idx){
    if(!server.hasArg(arg)) return;
    int v=server.arg(arg).toInt();
    if(v<0 || v>2) return;
    if(server.hasArg(wasArg) && server.arg(wasArg).toInt()==v) return; // не трогал
    relaySetManual(idx, (uint8_t)v, "web /settings");
  };
  applyMode("mD","mDw",0);
  applyMode("mU","mUw",1);
  applyMode("mH","mHw",2);
  applyMode("m4","m4w",3);

  if(server.hasArg("acOnD")) S.ac_on_day=server.arg("acOnD").toFloat();
  if(server.hasArg("acOffD")) S.ac_off_day=server.arg("acOffD").toFloat();
  if(server.hasArg("acOnN")) S.ac_on_night=server.arg("acOnN").toFloat();
  if(server.hasArg("acOffN")) S.ac_off_night=server.arg("acOffN").toFloat();
  if(server.hasArg("acMan")) {
    int v=server.arg("acMan").toInt();
    bool untouched = server.hasArg("acManw") && server.arg("acManw").toInt()==v;
    if(!untouched && v>=0 && v<=2){
      acSetManual((uint8_t)v, "web /settings");
      ac_spam_mode = false;
      ac_raw_override = 0;
    }
  }
  if(server.hasArg("acManT")) S.ac_manual_temp=server.arg("acManT").toFloat();
  if(server.hasArg("acManS")) S.ac_manual_speed=server.arg("acManS").toInt();

  auto norm=[&](float &a,float &b){ if(b<a){float t=a;a=b;b=t;} };
  norm(S.t1_min_day,S.t1_max_day);
  norm(S.t2_min_day,S.t2_max_day);
  norm(S.t1_min_night,S.t1_max_night);
  norm(S.t2_min_night,S.t2_max_night);

  // Сначала нормализуем режимы, потом применяем — иначе мусорное значение
  // успевало щёлкнуть реле до проверки.
  for(int i=0;i<4;i++){
    if(S.manual[i]>2) S.manual[i]=0;
  }
  if(S.ac_manual>2) S.ac_manual=0;

  String action=server.hasArg("action")?server.arg("action"):"save";
  saveSettings();
  // Перезапускаем подключение только если учётка действительно изменилась,
  // иначе каждое сохранение настроек рвало рабочую связь.
  if(action=="wifi" && wifiChanged) connectSTA();
  server.sendHeader("Location","/settings");
  server.send(302,"text/plain","");
}

void handleACPage() {
  String s = head("Air Conditioner Control");
  s += "<form method=POST action='/save_ac'><div class=grid><div class=card>";
  
  s += "<label>Target Temperature (°C)</label>";
  s += "<input name='acManT' type='number' step='1' value='"+String(S.ac_manual_temp,0)+"'>";
  
  s += "<label>Fan Speed</label><select name='acManS'>";
  s += "<option value='1'"+String(S.ac_manual_speed==1?" selected":"")+">Low</option>";
  s += "<option value='2'"+String(S.ac_manual_speed==2?" selected":"")+">Medium</option>";
  s += "<option value='3'"+String(S.ac_manual_speed==3?" selected":"")+">High</option>";
  s += "</select>";
  
  s += "<label>Mode (0=AUTO, 1=Force OFF, 2=Force ON)</label><select name='acMan'>";
  s += "<option value='0'"+String((S.ac_manual==0 && !ac_spam_mode)?" selected":"")+">AUTO (by Temp thresholds)</option>";
  s += "<option value='1'"+String((S.ac_manual==1 && !ac_spam_mode)?" selected":"")+">Force OFF</option>";
  s += "<option value='2'"+String((S.ac_manual==2 && !ac_spam_mode)?" selected":"")+">Force ON</option>";
  s += "<option value='3'"+String(ac_spam_mode?" selected":"")+">SPAM MODE (Send ON every 1s)</option>";
  s += "</select>";
  // Режим на момент отрисовки — защита от сохранения устаревшей страницы
  // (режим могли сменить из HA/телеграма, пока вкладка была открыта).
  s += "<input type='hidden' name='acManw' value='"+String(ac_spam_mode?3:(int)S.ac_manual)+"'>";
  
  s += "<button type='submit' style='background:#4caf50;color:white;margin-top:12px'>Send to AC / Save</button>";
  s += "<hr><p>Protocol: <b>" + typeToString((decode_type_t)S.ac_protocol) + "</b> | <a href='/ir_learn'>Learn Remote</a></p>";
  s += "</div></div></form>" + foot();
  
  server.send(200, "text/html; charset=utf-8", s);
}

void handleSaveAC() {
  if(server.hasArg("acManT")) S.ac_manual_temp = server.arg("acManT").toFloat();
  if(server.hasArg("acManS")) S.ac_manual_speed = server.arg("acManS").toInt();
  if(server.hasArg("acMan")) {
    int val = server.arg("acMan").toInt();
    // val==3 (SPAM) применяем всегда — это явное действие, им же режим и
    // перезапускают. Обычные режимы — только если их реально меняли в форме.
    bool untouched = (val != 3) && server.hasArg("acManw") &&
                     server.arg("acManw").toInt() == val;
    if (val == 3) {
      acSetManual(2, "web /ac (SPAM)");   // в настройках остаётся Force ON
      ac_spam_mode = true;
      ac_spam_started_ms = millis();
    } else if (!untouched && val >= 0 && val <= 2) {
      acSetManual((uint8_t)val, "web /ac");
      ac_spam_mode = false;
    }
  }
  ac_raw_override = 0;
  saveSettings();
  server.sendHeader("Location", "/ac");
  server.send(302, "text/plain", "");
}

void handleTimeSync(){
  server.send(200,"text/plain", syncNTP()? "Time sync OK":"Time sync FAIL");
}
void handleSetTime(){
  String d = server.arg("d"); // YYYY-MM-DD
  String t = server.arg("t"); // HH:MM or HH:MM:SS
  if (d.length() < 10 || t.length() < 5) {
    server.send(400, "text/plain", "ERR: specify date and time");
    return;
  }
  int yr = d.substring(0,4).toInt();
  int mo = d.substring(5,7).toInt();
  int dy = d.substring(8,10).toInt();
  int hh = t.substring(0,2).toInt();
  int mm = t.substring(3,5).toInt();
  int ss = t.length() >= 8 ? t.substring(6,8).toInt() : 0;

  // Set RTC if available
  if (!rtc_ok) rtc_ok = rtc.begin(&Wire1RTC);
  if (rtc_ok) {
    rtc.adjust(DateTime(yr, mo, dy, hh, mm, ss));
    DBG("[TIME] RTC set to %04d-%02d-%02d %02d:%02d:%02d", yr, mo, dy, hh, mm, ss);
  }

  // Set system clock (convert local to UTC by subtracting TZ offset)
  struct tm tm_local;
  tm_local.tm_year = yr - 1900;
  tm_local.tm_mon  = mo - 1;
  tm_local.tm_mday = dy;
  tm_local.tm_hour = hh;
  tm_local.tm_min  = mm;
  tm_local.tm_sec  = ss;
  tm_local.tm_isdst = 0;
  time_t localEpoch = mktime(&tm_local);
  time_t utcEpoch = localEpoch - (time_t)S.tz_offset_min * 60;
  struct timeval tv;
  tv.tv_sec = utcEpoch;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  DBG("[TIME] System clock set (UTC epoch %ld)", (long)utcEpoch);

  char buf[32];
  snprintf(buf, sizeof(buf), "OK: %04d-%02d-%02d %02d:%02d:%02d", yr, mo, dy, hh, mm, ss);
  server.send(200, "text/plain", buf);
}

// ---- IR Learn ----

// Отпечаток сигнала, чтобы отличить повторное нажатие той же кнопки от новой.
// Длинные AC-посылки лежат в state[], короткие команды — в value.
uint32_t irSignalHash(const decode_results* r){
  uint32_t h = 2166136261UL;                       // FNV-1a
  h = (h ^ (uint32_t)r->decode_type) * 16777619UL;
  h = (h ^ (uint32_t)r->bits) * 16777619UL;
  if (r->bits > 64) {
    uint16_t nbytes = r->bits / 8;
    if (nbytes > kStateSizeMax) nbytes = kStateSizeMax;
    for (uint16_t i = 0; i < nbytes; i++) h = (h ^ r->state[i]) * 16777619UL;
  } else {
    for (uint8_t i = 0; i < 8; i++)
      h = (h ^ (uint8_t)((r->value >> (i * 8)) & 0xFF)) * 16777619UL;
  }
  return h;
}

void irLearnReset(){
  irCandCount = 0;
  irSamples = 0;
  irDupWarn = 0;
  irNonAc = 0;
  irWinnerProto = -1;
  irWinnerModel = -1;
  ir_learn_result = "";
  memset(irCand, 0, sizeof(irCand));
  memset(irSigHash, 0, sizeof(irSigHash));
}

// Кандидаты по убыванию убедительности: сначала те, кто разобрался в
// полноценное состояние кондиционера, потом — по числу подтверждений.
void irSortCandidates(){
  for (uint8_t i = 1; i < irCandCount; i++) {
    IrCand key = irCand[i];
    int8_t j = i - 1;
    while (j >= 0 &&
           (irCand[j].acOk < key.acOk ||
            (irCand[j].acOk == key.acOk && irCand[j].hits < key.hits))) {
      irCand[j + 1] = irCand[j];
      j--;
    }
    irCand[j + 1] = key;
  }
}

// Вердикт выносим, когда либо остался единственный кандидат, либо лидер
// уверенно оторвался от второго. Это и есть «сужение до одного пульта».
void irEvaluateCandidates(){
  irWinnerProto = -1;
  irWinnerModel = -1;
  if (!irCandCount || irSamples < IR_MIN_SAMPLES) return;

  irSortCandidates();

  // Единственный кандидат, подтверждённый несколькими разными кнопками.
  if (irCandCount == 1 && irCand[0].hits >= 2) {
    irWinnerProto = irCand[0].proto;
    irWinnerModel = irCand[0].model;
    return;
  }

  // Сильный признак: только один кандидат сумел разобрать посылки в реальное
  // состояние кондиционера. Случайное совпадение обычно даёт «протокол
  // опознан», но состояние из него не собирается.
  uint8_t withAc = 0;
  for (uint8_t i = 0; i < irCandCount; i++) if (irCand[i].acOk) withAc++;
  if (withAc == 1 && irCand[0].acOk >= 2) {
    irWinnerProto = irCand[0].proto;
    irWinnerModel = irCand[0].model;
    return;
  }

  // Иначе лидер должен набрать минимум подтверждений и заметно оторваться
  // от второго (строгое «вдвое» почти никогда не наступало).
  if (irCandCount > 1 &&
      irCand[0].hits >= IR_WIN_HITS &&
      irCand[0].hits >= (uint8_t)(irCand[1].hits + 2)) {
    irWinnerProto = irCand[0].proto;
    irWinnerModel = irCand[0].model;
  }
}

// Обработка одного захваченного сигнала. Вызывается из loop().
void irLearnFeed(decode_results* r){
  ir_learn_last_ms = millis();

  uint32_t h = irSignalHash(r);
  // Сравниваем только с реально сохранёнными отпечатками: irSamples может
  // превысить размер массива, если сессия затянулась.
  uint8_t stored = irSamples < IR_SAMPLES_MAX ? irSamples : IR_SAMPLES_MAX;
  for (uint8_t i = 0; i < stored; i++) {
    if (irSigHash[i] == h) {          // та же кнопка — сужения не даст
      irDupWarn++;
      DBG("[IR] duplicate button, ignored");
      return;
    }
  }

  decode_type_t proto = r->decode_type;
  bool supported = IRac::isProtocolSupported(proto);

  stdAc::state_t st;
  bool acOk = supported && IRAcUtils::decodeToState(r, &st);

  if (!supported) {
    // Кнопка не от кондиционера (или пульт вообще не AC) — в статистику
    // не берём, но пользователю об этом скажем.
    irNonAc++;
    DBG("[IR] %s не является протоколом кондиционера",
        typeToString(proto).c_str());
    return;
  }

  if (irSamples < IR_SAMPLES_MAX) irSigHash[irSamples] = h;
  if (irSamples < 255) irSamples++;

  int8_t idx = -1;
  for (uint8_t i = 0; i < irCandCount; i++) if (irCand[i].proto == (int16_t)proto) { idx = i; break; }
  if (idx < 0 && irCandCount < IR_CAND_MAX) {
    idx = irCandCount++;
    irCand[idx].proto = (int16_t)proto;
    irCand[idx].model = -1;
    irCand[idx].hits = 0;
    irCand[idx].acOk = 0;
  }
  if (idx >= 0) {
    irCand[idx].hits++;
    if (acOk) {
      irCand[idx].acOk++;
      if (st.model > 0) irCand[idx].model = st.model;   // модель, если известна
    }
  }

  // Подробности последнего сигнала — для отображения в интерфейсе.
  ir_learn_result = typeToString(proto) + ", " + String(r->bits) + " бит";
  if (acOk) {
    String info = IRAcUtils::resultAcToString(r);
    if (info.length()) ir_learn_result += " — " + info;
  }

  irEvaluateCandidates();
  DBG("[IR] sample #%u: %s (кандидатов %u, вердикт %s)",
      (unsigned)irSamples, typeToString(proto).c_str(), (unsigned)irCandCount,
      irWinnerProto >= 0 ? typeToString((decode_type_t)irWinnerProto).c_str() : "нет");

  // Дальше нажимать бессмысленно: либо уже определились, либо статистика
  // набрана и решение за пользователем.
  if (irWinnerProto >= 0 || irSamples >= IR_SAMPLES_MAX) {
    ir_learn_mode = false;
    DBG("[IR] learn finished (samples=%u)", (unsigned)irSamples);
  }
}

void handleIRLearnPage() {
  String s = head("IR Learn");
  s += "<div class=card>"
       "<b>Определение пульта кондиционера</b><br><br>"
       "<p>Текущий протокол: <b>" + typeToString((decode_type_t)S.ac_protocol) + "</b>"
       " (модель: " + String(S.ac_model) + ")</p>"
       "<hr>"
       "<p>Нажимайте на пульте <b>разные</b> кнопки, направив его на приёмник: "
       "температура +/−, режим, скорость вентилятора, вкл/выкл. Одного нажатия "
       "мало — разные пульты совпадают на отдельных командах, поэтому протокол "
       "подтверждается несколькими кнопками.</p>"
       "<p style='font-size:12px;color:#666'>Если после " + String(IR_DECIDE_SAMPLES) +
       " нажатий однозначного ответа не будет, контроллер покажет список вероятных "
       "вариантов — каждый можно проверить пробной посылкой на кондиционер и выбрать "
       "тот, на который он откликнется.</p>"
       "<button id='btnLearn' onclick='startLearn()' style='background:#2196F3;color:white;padding:12px 24px;font-size:16px'>Начать обучение</button> "
       "<button id='btnStop' onclick='stopLearn()' style='padding:12px 18px' disabled>Остановить</button>"
       "<div id='status' style='margin-top:16px'></div>"
       "<div id='cands' style='margin-top:12px'></div>"
       "<div id='last' style='margin-top:12px;color:#666;font-size:12px'></div>"
       "</div>"
       "<script>"
       "var timer=null;"
       "function startLearn(){"
         "document.getElementById('btnLearn').disabled=true;"
         "document.getElementById('btnStop').disabled=false;"
         "fetch('/ir_start_learn').then(()=>poll());"
       "}"
       "function stopLearn(){"
         "if(timer)clearTimeout(timer);"
         "fetch('/ir_learn_stop').then(()=>poll());"
       "}"
       "function esc(t){var d=document.createElement('div');d.textContent=t;return d.innerHTML;}"
       "function poll(){"
         "fetch('/ir_status').then(r=>r.json()).then(d=>{"
           "var st='';"
           "if(d.active){"
             "st='<b>Слушаю эфир…</b> принято нажатий: '+d.samples+'"
                 "&nbsp;|&nbsp; кандидатов: '+d.cands.length;"
             "if(d.dups)st+='<br><span style=\"color:#b26a00\">Повторные нажатия одной "
                 "кнопки не учитываются — нажмите другую ('+d.dups+').</span>';"
             "if(d.non_ac)st+='<br><span style=\"color:#b26a00\">Сигналов не от "
                 "кондиционера: '+d.non_ac+'.</span>';"
             "if(d.samples<d.min_samples)st+='<br>Нужно ещё минимум '+"
                 "(d.min_samples-d.samples)+' нажатий.';"
             "else if(d.winner<0)st+='<br>Пока однозначно не определилось — "
                 "нажмите ещё одну другую кнопку.';"
           "}else{"
             "document.getElementById('btnLearn').disabled=false;"
             "document.getElementById('btnStop').disabled=true;"
             "st=d.samples?'<b>Обучение завершено.</b> Нажатий: '+d.samples:"
                "'<b>Нажмите «Начать обучение».</b>';"
           "}"
           "if(d.winner>=0){"
             "st='<div style=\"color:green\"><b>Определён пульт: '+esc(d.winner_name)+'</b>'+"
                "(d.winner_model>0?' (модель '+d.winner_model+')':'')+'</div>';"
           "}else if(d.need_choice){"
             "st='<div style=\"color:#b26a00\"><b>Автоматически определить не удалось.</b><br>"
                 "Варианты ниже отсортированы по вероятности. Нажмите «Проверить» — "
                 "контроллер отправит команду включения этим протоколом. Тот, на который "
                 "кондиционер отреагирует, и есть нужный: нажмите рядом «Применить».</div>';"
           "}"
           "document.getElementById('status').innerHTML=st;"
           "var h='';"
           "if(d.cands.length){"
             "h='<table style=\"width:100%;text-align:left;border-collapse:collapse\">'+"
               "'<tr><th>Протокол</th><th>Подтверждений</th><th>Разобрано</th><th>Доля</th><th></th></tr>';"
             "for(var i=0;i<d.cands.length;i++){var c=d.cands[i];"
               "var win=(c.proto==d.winner);"
               "h+='<tr style=\"border-top:1px solid #eee\">'+"
                  "'<td>'+(win?'<b>':'')+esc(c.name)+(win?'</b>':'')+"
                  "(c.model>0?' <small>(мод. '+c.model+')</small>':'')+'</td>'+"
                  "'<td>'+c.hits+'</td>'+"
                  "'<td>'+c.ac_ok+'</td>'+"
                  "'<td>'+c.share+'%</td>'+"
                  "'<td><button onclick=\"tryProto('+c.proto+')\" style=\"padding:4px 10px\">Проверить</button> '+"
                  "'<button onclick=\"applyProto('+c.proto+')\" style=\"'+"
                  "(win?'background:#4CAF50;color:white;':'')+'padding:4px 10px\">Применить</button></td></tr>';"
             "}"
             "h+='</table>';"
             "if(d.winner<0&&d.samples>=d.min_samples&&!d.need_choice)"
               "h+='<p style=\"font-size:12px;color:#666\">Ещё '+(d.decide_samples-d.samples)+"
               "' нажатий — и, если не определится, предложу выбрать вручную.</p>';"
           "}"
           "document.getElementById('cands').innerHTML=h;"
           "document.getElementById('last').innerHTML=d.last?('Последний сигнал: '+esc(d.last)):'';"
           "if(d.active)timer=setTimeout(poll,1200);"
         "}).catch(()=>{timer=setTimeout(poll,2000);});"
       "}"
       "function applyProto(p){"
         "fetch('/ir_apply?p='+p).then(r=>r.text()).then(t=>{alert(t);location.reload();});"
       "}"
       "function tryProto(p){"
         "fetch('/ir_try?p='+p).then(r=>r.text()).then(t=>{alert(t);});"
       "}"
       "poll();"
       "</script>" + foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleIRStartLearn() {
  irLearnReset();
  ir_learn_mode = true;
  ir_learn_started_ms = millis();
  ir_learn_last_ms = millis();
  server.send(200, "text/plain", "OK");
}

void handleIRLearnStop() {
  ir_learn_mode = false;
  server.send(200, "text/plain", "OK");
}

// Состояние сессии обучения целиком — интерфейс опрашивает его раз в секунду.
void handleIRStatus() {
  irSortCandidates();
  String j = "{\"active\":";
  j += ir_learn_mode ? "true" : "false";
  j += ",\"samples\":" + String(irSamples);
  j += ",\"dups\":" + String(irDupWarn);
  j += ",\"non_ac\":" + String(irNonAc);
  j += ",\"min_samples\":" + String(IR_MIN_SAMPLES);
  // Автоопределение не сошлось — интерфейс переходит к ручному выбору.
  j += ",\"need_choice\":";
  j += (irWinnerProto < 0 && irSamples >= IR_DECIDE_SAMPLES) ? "true" : "false";
  j += ",\"decide_samples\":" + String(IR_DECIDE_SAMPLES);
  j += ",\"winner\":" + String(irWinnerProto);
  j += ",\"winner_model\":" + String(irWinnerModel);
  j += ",\"winner_name\":\"";
  j += jsonEscape(irWinnerProto >= 0 ? typeToString((decode_type_t)irWinnerProto) : String(""));
  j += "\",\"last\":\"" + jsonEscape(ir_learn_result) + "\",\"cands\":[";
  for (uint8_t i = 0; i < irCandCount; i++) {
    if (i) j += ",";
    j += "{\"proto\":" + String(irCand[i].proto);
    j += ",\"name\":\"" + jsonEscape(typeToString((decode_type_t)irCand[i].proto)) + "\"";
    j += ",\"hits\":" + String(irCand[i].hits);
    j += ",\"ac_ok\":" + String(irCand[i].acOk);
    j += ",\"share\":" + String(irSamples ? (irCand[i].hits * 100 / irSamples) : 0);
    j += ",\"model\":" + String(irCand[i].model) + "}";
  }
  j += "]}";
  server.send(200, "application/json", j);
}

// Совместимость со старым интерфейсом: отдаём последний разобранный сигнал.
void handleIRResult() {
  if (ir_learn_result.length() == 0) {
    server.send(200, "application/json", "{\"waiting\":true}");
  } else {
    server.send(200, "application/json",
                "{\"waiting\":false,\"info\":\"" + jsonEscape(ir_learn_result) + "\"}");
  }
}

// Пробная посылка кандидатом, без сохранения настроек: если кондиционер
// откликнулся — протокол верный. Это надёжнее любой статистики и решает
// случай, когда автоопределение не сошлось.
void handleIRTry() {
  if (!server.hasArg("p")) {
    server.send(400, "text/plain", "ERR: Missing protocol parameter");
    return;
  }
  int16_t proto = server.arg("p").toInt();
  if (!IRac::isProtocolSupported((decode_type_t)proto)) {
    server.send(400, "text/plain", "ERR: Protocol not supported as AC");
    return;
  }

  int16_t model = -1;
  for (uint8_t i = 0; i < irCandCount; i++) {
    if (irCand[i].proto == proto && irCand[i].model > 0) model = irCand[i].model;
  }

  // ac.next всё равно переинициализируется перед каждой штатной отправкой
  // в acSendState(), поэтому временная подмена ничего не ломает.
  ac.next.protocol = (decode_type_t)proto;
  ac.next.model    = model;
  ac.next.power    = true;
  ac.next.mode     = stdAc::opmode_t::kCool;
  ac.next.degrees  = S.ac_manual_temp;
  ac.next.celsius  = true;
  ac.next.fanspeed = S.ac_manual_speed == 1 ? stdAc::fanspeed_t::kLow :
                    (S.ac_manual_speed == 2 ? stdAc::fanspeed_t::kMedium
                                            : stdAc::fanspeed_t::kHigh);
  ac.sendAc();
  DBG("[IR] test send as %s", typeToString((decode_type_t)proto).c_str());

  server.send(200, "text/plain",
              "Отправлена команда включения протоколом " +
              typeToString((decode_type_t)proto) +
              ". Если кондиционер отреагировал — это ваш вариант, нажмите «Применить».");
}

void handleIRApply() {
  if (server.hasArg("p")) {
    int16_t proto = server.arg("p").toInt();
    if (IRac::isProtocolSupported((decode_type_t)proto)) {
      S.ac_protocol = proto;
      // Если протокол определился в обучении и у него нашлась модель — берём её.
      S.ac_model = -1;
      for (uint8_t i = 0; i < irCandCount; i++) {
        if (irCand[i].proto == proto && irCand[i].model > 0) S.ac_model = irCand[i].model;
      }
      saveSettings();
      ir_learn_mode = false;
      server.send(200, "text/plain",
                  "OK: выбран протокол " + typeToString((decode_type_t)proto) +
                  (S.ac_model > 0 ? (", модель " + String(S.ac_model)) : String("")));
    } else {
      server.send(400, "text/plain", "ERR: Protocol not supported as AC");
    }
  } else {
    server.send(400, "text/plain", "ERR: Missing protocol parameter");
  }
}

void handleForceAP(){
  // Принудительный возврат в режим портала: рвём STA и останавливаем автомат,
  // чтобы он тут же не начал новую попытку подключения.
  WiFi.disconnect(false,false);
  staOk = false;
  isAP = true;
  wifiPhase = WF_BACKOFF;
  wifiBackoffUntil = millis() + WIFI_RETRY_INTERVAL_MS;
  ensureAP(apChannel);
  server.sendHeader("Location","/");
  server.send(302,"text/plain","");
}

// ---- OTA Update (Auth + progress in browser) ----
void handleUpdatePage(){
  if(!requireOtaAuth()) return;

  String s=head("OTA Update");
  s += "<div class=card>"
       "<p><b>Firmware:</b> " + String(FW_VERSION) + "</p>"
       "<p><small>Login: " + String(OTA_USER) + "</small></p>"
       "<input id='fw' type='file' accept='.bin' required>"
       "<button id='btn'>Upload & Update</button>"
       "<div style='margin-top:10px;border:1px solid #ddd;border-radius:8px;height:18px;overflow:hidden'>"
       "<div id='bar' style='height:100%;width:0%;background:#4caf50'></div>"
       "</div>"
       "<div id='pct' style='margin-top:6px'>0%</div>"
       "<pre id='log' style='white-space:pre-wrap;margin-top:10px'></pre>"
       "<script>"
       "const btn=document.getElementById('btn');"
       "const fw=document.getElementById('fw');"
       "const bar=document.getElementById('bar');"
       "const pct=document.getElementById('pct');"
       "const log=document.getElementById('log');"
       "btn.onclick=()=>{"
       "  if(!fw.files.length){log.textContent='Select .bin file'; return;}"
       "  btn.disabled=true;"
       "  const fd=new FormData();"
       "  fd.append('firmware', fw.files[0]);"
       "  const xhr=new XMLHttpRequest();"
       "  xhr.open('POST','/update',true);"
       "  xhr.upload.onprogress=(e)=>{"
       "    if(e.lengthComputable){"
       "      const p=Math.round((e.loaded/e.total)*100);"
       "      bar.style.width=p+'%';"
       "      pct.textContent=p+'%';"
       "    }"
       "  };"
       "  xhr.onload=()=>{"
       "    log.textContent = xhr.status + ' ' + xhr.responseText;"
       "    if(xhr.status==200){pct.textContent='Done. Rebooting...';}"
       "    else {btn.disabled=false;}"
       "  };"
       "  xhr.onerror=()=>{log.textContent='Upload error'; btn.disabled=false;};"
       "  xhr.send(fd);"
       "};"
       "</script>"
       "</div>" + foot();

  server.send(200, "text/html; charset=utf-8", s);
}

void handleUpdateUpload(){
  HTTPUpload& upload = server.upload();

  if(upload.status == UPLOAD_FILE_START){
    otaAuthOK = server.authenticate(OTA_USER, OTA_PASS);
    if(!otaAuthOK){
      DBG("[OTA] Auth FAIL (upload start)");
      return;
    }

    DBG("[OTA] Start: %s", upload.filename.c_str());
    DBG("[OTA] Sketch size=%u, Free OTA=%u",
        (unsigned)ESP.getSketchSize(),
        (unsigned)ESP.getFreeSketchSpace());

    if(!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)){
      DBG("[OTA] Update.begin failed: %s", Update.errorString());
    }
  }
  else if(upload.status == UPLOAD_FILE_WRITE){
    if(!otaAuthOK) return;
    if(Update.write(upload.buf, upload.currentSize) != upload.currentSize){
      DBG("[OTA] Update.write failed: %s", Update.errorString());
    }
  }
  else if(upload.status == UPLOAD_FILE_END){
    if(!otaAuthOK) return;

    if(Update.end(true)){
      DBG("[OTA] Success, size=%u", (unsigned)upload.totalSize);
    } else {
      DBG("[OTA] Failed: %s", Update.errorString());
    }
  }
  else if(upload.status == UPLOAD_FILE_ABORTED){
    Update.end();
    DBG("[OTA] Aborted");
  }
}

void handleUpdateResult(){
  if(!requireOtaAuth()) return;

  if(!otaAuthOK){
    server.send(401, "text/plain", "Auth failed");
    return;
  }

  if(Update.hasError()){
    server.send(500, "text/plain", String("OTA FAILED: ") + Update.errorString());
    return;
  }

  server.send(200, "text/plain", "OTA OK. Rebooting...");
  delay(400);
  ESP.restart();
}

// ---- Manual Reboot (Web UI) ----
void handleRebootPage(){
  if(!requireOtaAuth()) return;

  String s = head("Reboot");
  s += "<div class=card>"
       "<p>Manual reboot of controller.</p>"
       "<form method='POST' action='/reboot'>"
       "<button type='submit' onclick=\"return confirm('Reboot controller now?');\">Reboot now</button>"
       "</form>"
       "</div>" + foot();

  server.send(200, "text/html; charset=utf-8", s);
}
void handleRebootDo(){
  if(!requireOtaAuth()) return;

  server.send(200, "text/plain; charset=utf-8", "Rebooting...");
  delay(400);
  ESP.restart();
}

// ---- I2C Scan ----
void scanBus(TwoWire &bus,String &out,const char* name){
  out+=String("Bus ")+name+":\n";
  byte cnt=0;
  for(byte a=1;a<127;a++){
    bus.beginTransmission(a);
    if(bus.endTransmission()==0){
      out+="  0x";
      char b[5];
      snprintf(b,5,"%02X",a);
      out+=b;
      out+="\n";
      cnt++;
    }
  }
  if(!cnt)out+="  (no devices)\n";
}
void handleI2CScan(){
  String p=head("I2C Scan"),o;
  scanBus(Wire,o,"I2C0 17/18");
  scanBus(Wire1RTC,o,"I2C1 8/9");
  p+=String("<div class=card><pre>")+o+"</pre></div>"+foot();
  server.send(200,"text/html; charset=utf-8",p);
}
void notFound(){
  // Captive-редирект имеет смысл, только пока поднят softAP.
  if(apUp){
    server.sendHeader("Location","http://"+WiFi.softAPIP().toString()+"/");
    server.send(302,"text/plain","");
  } else {
    server.send(404,"text/plain","Not found");
  }
}

// ---- LCD helpers ----
void lcdSafeInit() {
  Wire.beginTransmission(LCD_ADDR);
  if(Wire.endTransmission() == 0) {
    lcd_present = true;
    lcd.init();
    lcd.backlight();
    delay(50);
    lcd.clear();
    lcd.home();
    lcd.print("Booting...");
    lcd_initialized=false;
    lcd_last_l1="";
    lcd_last_l2="";
    Serial.println("LCD initialized");
  } else {
    lcd_present = false;
    if(debugOn) Serial.println("LCD not found, skipping");
  }
}

// Smart update: дополняем пробелами вручную
void lcdShowLines(const String &l1raw, const String &l2raw) {
  if (!lcd_present) return;
  String a = l1raw;
  String b = l2raw;

  if (a.length() < 16) {
    a.reserve(16);
    while (a.length() < 16) a += ' ';
  } else if (a.length() > 16) {
    a.remove(16);
  }

  if (b.length() < 16) {
    b.reserve(16);
    while (b.length() < 16) b += ' ';
  } else if (b.length() > 16) {
    b.remove(16);
  }

  if (!lcd_initialized || a != lcd_last_l1) {
    lcd.setCursor(0,0);
    lcd.print(a);
    lcd_last_l1 = a;
  }
  if (!lcd_initialized || b != lcd_last_l2) {
    lcd.setCursor(0,1);
    lcd.print(b);
    lcd_last_l2 = b;
  }
  lcd_initialized = true;
}

// ---- Sensors & LCD ----


// Уведомление по датчику с ограничением частоты: при залипшем датчике без
// этого бот шлёт сообщение каждые 3 секунды (интервал опроса).
// force=true — для событий, которые нельзя проглатывать (потеря доверия к датчику).
static void dhtAlert(DhtFilter &f, const String &msg, bool force) {
  const unsigned long COOLDOWN_MS = 60000;   // не чаще раза в минуту на датчик
  unsigned long now = millis();
  // Вычитание беззнаковых корректно переживает переполнение millis().
  if (!force && f.lastAlertMs != 0 && (now - f.lastAlertMs) < COOLDOWN_MS) return;
  f.lastAlertMs = now;
  sendTelegramMessage(msg);
}

// Один цикл опроса и фильтрации для одного датчика.
// outT/outH получают либо достоверное значение, либо NAN — если данных нет
// слишком долго. Замороженное показание наружу не отдаётся никогда.
static void dhtRead(DHT &dev, DhtFilter &f, const char *tag, const char *human,
                    float &outT, float &outH)
{
  const uint8_t FAIL_REINIT   = 20;     // ~1 минута при интервале 3 с — передёрнуть датчик
  const uint8_t FAIL_DEAD     = 60;     // ~3 минуты — признать показание недостоверным
  const uint8_t SPIKE_CONFIRM = 3;      // столько согласованных чтений принимают новый уровень
  const float   MAX_DELTA     = 5.0;    // макс. правдоподобный скачок за 3 с (°C)
  const float   T_ABS_MIN     = -10.0;  // физически невозможные значения
  const float   T_ABS_MAX     = 60.0;

  float t = dev.readTemperature();
  float h = dev.readHumidity();

  // --- Влажность: фильтра скачков нет, только контроль живости ---
  if (!isnan(h)) {
    f.lastH = h;
    f.failH = 0;
  } else if (f.failH < 255) {
    f.failH++;
  }

  // --- Температура ---
  bool accepted = false;

  if (isnan(t)) {
    // Датчик не ответил. Серию скачков не начинаем и кандидата не трогаем:
    // молчание линии — это не заявка на новый уровень.
  } else if (t < T_ABS_MIN || t > T_ABS_MAX) {
    // Физически невозможное значение — это брак линии, а не новый уровень,
    // поэтому в кандидаты оно не попадает никогда, сколько бы раз ни пришло.
    DBG("[DHT] %s spike REJECT (abs): %.1f °C вне диапазона", tag, (double)t);
  } else if (isnan(f.lastT) || fabsf(t - f.lastT) <= MAX_DELTA) {
    // Обычный случай: значение правдоподобно относительно принятого ранее.
    // isnan(f.lastT) — первое чтение или ребейз после потери доверия.
    accepted = true;
  } else {
    // Скачок. Два объяснения: помеха (следующее чтение вернётся к прежнему
    // уровню) либо РЕАЛЬНАЯ смена уровня — замена датчика, перенос зонда,
    // возврат после долгого молчания. Поэтому не отвергаем вечно, а копим
    // подтверждения: несколько согласованных между собой чтений подряд
    // означают новый уровень, а не помеху.
    if (isnan(f.candT) || fabsf(t - f.candT) > MAX_DELTA) {
      f.candT = t;                 // кандидаты между собой не сходятся — начинаем заново
      f.candCount = 1;
    } else {
      f.candT = t;
      if (f.candCount < 255) f.candCount++;
    }

    if (f.candCount >= SPIKE_CONFIRM) {
      DBG("[DHT] %s новый уровень подтверждён: %.1f -> %.1f °C",
          tag, (double)f.lastT, (double)t);
      dhtAlert(f, String("ℹ️ ") + human + ": принят новый уровень " +
                  String(f.lastT, 1) + " → " + String(t, 1) + " °C", false);
      accepted = true;
    } else {
      DBG("[DHT] %s spike REJECT: %.1f -> %.1f (delta %.1f > %.1f), подтверждений %u/%u",
          tag, (double)f.lastT, (double)t, (double)fabsf(t - f.lastT),
          (double)MAX_DELTA, (unsigned)f.candCount, (unsigned)SPIKE_CONFIRM);
      // Telegram — только на первом скачке серии (плюс общий кулдаун).
      if (!f.spikeAlerted) {
        f.spikeAlerted = true;
        dhtAlert(f, String("⚠️ ") + human + ": отброшен скачок " +
                    String(f.lastT, 1) + " → " + String(t, 1) + " °C", false);
      }
    }
  }

  if (accepted) {
    f.lastT        = t;
    f.failT        = 0;
    f.candT        = NAN;
    f.candCount    = 0;
    f.spikeAlerted = false;
  } else if (f.failT < 255) {
    f.failT++;
  }

  // Передёргиваем датчик, если он молчит или бредит достаточно долго —
  // по худшему из двух каналов.
  uint8_t worst = (f.failT > f.failH) ? f.failT : f.failH;
  if (worst == FAIL_REINIT || worst == 2 * FAIL_REINIT) {
    DBG("[DHT] %s reinit, failT=%u failH=%u", tag, (unsigned)f.failT, (unsigned)f.failH);
    dev.begin();
  }

  // Устаревшие данные наружу не отдаём: лучше честный NaN, по которому
  // сработает аварийная ветка управления, чем замороженное значение, по
  // которому обогрев будет греть вслепую.
  if (f.failT >= FAIL_DEAD) {
    if (!isnan(f.lastT)) {
      DBG("[DHT] %s: температура устарела (%u отказов подряд), отдаём NaN",
          tag, (unsigned)f.failT);
      dhtAlert(f, String("⛔ ") + human + ": температура недостоверна — "
                  "показание заморожено более 3 минут, управление по нему остановлено", true);
      // Сбрасываем базу, чтобы первое же правдоподобное чтение было принято
      // как новый уровень, а не сравнивалось со старым (иначе датчик
      // «воскресает» с устаревшим значением).
      f.lastT        = NAN;
      f.candT        = NAN;
      f.candCount    = 0;
      f.spikeAlerted = false;
    }
    outT = NAN;
  } else {
    outT = f.lastT;
  }

  outH = (f.failH >= FAIL_DEAD) ? NAN : f.lastH;
}

void readSensors() {
  dhtRead(dht1, fltHot,   "T1", "DHT1 (Прогрев)", tHot,   hHot);
  dhtRead(dht2, fltShade, "T2", "DHT2 (Тень)",    tShade, hShade);

  DBG("[DHT] T1=%.1f H1=%.0f (failT=%u failH=%u) | T2=%.1f H2=%.0f (failT=%u failH=%u)",
      (double)tHot,   (double)hHot,
      (unsigned)fltHot.failT,   (unsigned)fltHot.failH,
      (double)tShade, (double)hShade,
      (unsigned)fltShade.failT, (unsigned)fltShade.failH);
}

void lcdSensorsScreen(){
  char l1[17],l2[17];
  if(!isnan(tHot)&&!isnan(hHot))
    snprintf(l1,17,"T1H:%4.1f H:%2.0f",tHot,hHot);
  else
    snprintf(l1,17,"T1H: ---- H: --");
  if(!isnan(tShade)&&!isnan(hShade))
    snprintf(l2,17,"T2S:%4.1f H:%2.0f",tShade,hShade);
  else
    snprintf(l2,17,"T2S: ---- H: --");

  lcdShowLines(String(l1),String(l2));
}

void lcdWifiScreen(){
  int ch,cm;
  bool dayWin = getLocalHM(ch,cm) ? isDayPeriod(ch,cm) : true;
  String ip = ipStr();
  String mode = dayWin ? "D" : "N";
  String a = staOk ? (ip + " " + mode) : ("AP " + ip);
  String b=timeStr();
  lcdShowLines(a,b);
}

void lcdUpdate(){
  if(millis()-msToggle>10000){
    msToggle=millis();
    lcdSensors=!lcdSensors;
  }
  if(lcdSensors) lcdSensorsScreen();
  else lcdWifiScreen();
}

// Полностью заполняет ac.next перед каждой отправкой.
// Раньше периодический повтор состояния просто звал sendAc() поверх того, что
// осталось в ac.next от прошлого раза, и мог отправить OFF вместо ON.
void acSendState(bool on){
  ac.next.protocol = (decode_type_t)S.ac_protocol;
  ac.next.model    = S.ac_model;
  ac.next.power    = on;
  if(on){
    ac.next.mode     = stdAc::opmode_t::kCool;
    ac.next.degrees  = S.ac_manual_temp;
    ac.next.celsius  = true;
    ac.next.fanspeed = S.ac_manual_speed == 1 ? stdAc::fanspeed_t::kLow :
                      (S.ac_manual_speed == 2 ? stdAc::fanspeed_t::kMedium
                                              : stdAc::fanspeed_t::kHigh);
  }
  ac.sendAc();
}

// Отправка «сырого» кода вместо собранного пакета (режим отладки пульта).
void acSendRaw(uint32_t code){
  IRsend irsend(PIN_IR_TX);
  irsend.begin();
  irsend.send((decode_type_t)S.ac_protocol, (uint64_t)code, 28);
}

// Запускает наблюдение за температурой после отправки команды выключения.
void acOffVerifyBegin(float t, unsigned long nowMs){
  acOffVerify = true;
  acOffVerifyStart = nowMs;
  acOffLastCheck = nowMs;
  acOffLastTemp = t;
  acOffStartTemp = t;
  acOffRetries = 0;
  acOffAlerted = false;
  acOffLastAlert = 0;
  DBG("[AC] контроль выключения запущен, T=%.1f", (double)t);
}

void acOffVerifyStop(const char* why){
  if(!acOffVerify) return;
  acOffVerify = false;
  DBG("[AC] контроль выключения снят: %s", why);
}

// Раз в AC_OFF_RETRY_MS смотрим, продолжает ли падать температура. Если да —
// команда выключения не сработала, повторяем её. Через AC_OFF_ALERT_MS без
// улучшения зовём человека.
void acOffVerifyTick(bool shouldBeOn, bool nightNow, float ctrlT, unsigned long nowMs){
  if(!acOffVerify) return;

  if(shouldBeOn){ acOffVerifyStop("кондиционер снова нужен"); return; }
  if(!nightNow){ acOffVerifyStop("ночной период закончился"); return; }
  if(isnan(ctrlT)) return;               // нет датчика — судить не по чему
  if(nowMs - acOffLastCheck < AC_OFF_RETRY_MS) return;

  float prev = acOffLastTemp;
  acOffLastCheck = nowMs;
  acOffLastTemp = ctrlT;
  if(isnan(prev)) return;                // первая точка отсчёта

  float drop = prev - ctrlT;
  if(drop < AC_OFF_FALL_EPS){
    // Падение прекратилось — считаем, что кондиционер действительно выключен.
    if(acOffAlerted){
      sendTelegramMessage("✅ Температура стабилизировалась: " +
                          String(ctrlT,1) + " °C. Падение прекратилось.");
    }
    acOffVerifyStop("температура стабилизировалась");
    return;
  }

  // Температура всё ещё падает — повторяем команду выключения.
  acOffRetries++;
  acSendState(false);
  ac_last_off_ms = nowMs;
  DBG("[AC] температура падает (%.1f -> %.1f), повтор OFF #%u",
      (double)prev, (double)ctrlT, (unsigned)acOffRetries);

  unsigned long elapsed = nowMs - acOffVerifyStart;
  float totalDrop = isnan(acOffStartTemp) ? 0.0f : (acOffStartTemp - ctrlT);
  // Тревожим человека, только если падение не «хвост» инерции, а устойчивое.
  bool realFall = (totalDrop >= AC_OFF_TOTAL_DROP);
  bool firstAlert = (!acOffAlerted && elapsed >= AC_OFF_ALERT_MS && realFall);
  bool repeatAlert = (acOffAlerted && realFall &&
                      (nowMs - acOffLastAlert >= AC_OFF_REALERT_MS));
  if(firstAlert || repeatAlert){
    acOffAlerted = true;
    acOffLastAlert = nowMs;
    String m = "🚨 Ночь: температура продолжает падать!\n";
    m += "Текущая: " + String(ctrlT,1) + " °C, с момента выключения −" +
         String(totalDrop,1) + " °C (за последние " +
         String(AC_OFF_RETRY_MS/60000UL) + " мин: −" + String(drop,1) + " °C)\n";
    m += "Кондиционер не реагирует на команду выключения, попыток: " +
         String(acOffRetries) + " за " + String(elapsed/60000UL) + " мин.\n";
    m += "Нужно вмешаться вручную — выключите кондиционер пультом.";
    sendTelegramMessage(m);
  }
}

void applyAcLogic() {
  if (ac_raw_override != 0) return;
  int ch,cm;
  bool haveTime = getLocalHM(ch,cm);
  bool dayWindow    = haveTime ? isDayPeriod(ch,cm) : true;
  bool acSchedActive= haveTime ? isAcPeriod(ch,cm)  : true;

  unsigned long nowMs = millis();
  bool shouldBeOn = ac_is_on;
  String acReason = "";
  // Контрольная температура — та же, по которой принимается решение.
  float ctrlT = isnan(tHot) ? tShade : tHot;
  bool nightNow = !dayWindow;

  if (S.ac_manual == 1) {
    shouldBeOn = false;
    acReason = "Ручной режим: Выкл";
  } else if (S.ac_manual == 2) {
    shouldBeOn = true;
    acReason = "Ручной режим: Вкл";
  } else {
    if (!acSchedActive) {
      shouldBeOn = false;
      acReason = "Вне расписания кондиционера";
    } else {
      float currentT = isnan(tHot) ? tShade : tHot;
      if (isnan(currentT)) {
        // Без датчика решение не меняем, но из функции не выходим:
        // периодический повтор состояния ниже должен продолжать работать.
        acReason = "Нет данных с датчиков — состояние сохранено";
      } else {
        float acOn = dayWindow ? S.ac_on_day : S.ac_on_night;
        float acOff = dayWindow ? S.ac_off_day : S.ac_off_night;

        if (currentT >= acOn) {
          shouldBeOn = true;
          acReason = "Температура " + String(currentT, 1) + " °C >= " + String(acOn, 1) + " °C (Порог включения)";
        } else if (currentT <= acOff) {
          shouldBeOn = false;
          acReason = "Температура " + String(currentT, 1) + " °C <= " + String(acOff, 1) + " °C (Порог выключения)";
        }
      }
    }
  }

  if (shouldBeOn && !ac_is_on) {
    ac_is_on = true;
    acSendState(true);
    ac_last_on_ms = nowMs;
    DBG("[AC] Turned ON (Cool, %.1fC, proto=%s)", S.ac_manual_temp,
        typeToString((decode_type_t)S.ac_protocol).c_str());
    sendTelegramMessage("❄️ Кондиционер: ВКЛ\nТриггер: " + acReason);
    mqttPublishState();
  } else if (!shouldBeOn && ac_is_on) {
    ac_is_on = false;
    acSendState(false);
    ac_last_off_ms = nowMs;
    DBG("[AC] Turned OFF");
    sendTelegramMessage("❄️ Кондиционер: ВЫКЛ\nТриггер: " + acReason);
    // Ночью берём выключение под контроль: убедимся по температуре, что
    // кондиционер действительно перестал охлаждать.
    if (nightNow) acOffVerifyBegin(ctrlT, nowMs);
    mqttPublishState();
  }

  // Periodic repetition every 30 mins
  if (shouldBeOn && (nowMs - ac_last_on_ms > 30UL * 60UL * 1000UL)) {
    acSendState(true);
    ac_last_on_ms = nowMs;
    DBG("[AC] Resend ON state");
  } else if (!shouldBeOn && (nowMs - ac_last_off_ms > 30UL * 60UL * 1000UL)) {
    acSendState(false);
    ac_last_off_ms = nowMs;
    DBG("[AC] Resend OFF state");
    // Тот же контроль после планового повтора: покрывает случай, когда
    // контроллер перезагрузился, считает кондиционер выключенным, а тот
    // физически продолжает работать.
    if (nightNow && !acOffVerify) acOffVerifyBegin(ctrlT, nowMs);
  }

  acOffVerifyTick(shouldBeOn, nightNow, ctrlT, nowMs);
}

// ---- Control logic (with fallback) ----
void applyControls(){
  int curH,curM;
  bool haveTime = getLocalHM(curH,curM);
  bool daylightSched = haveTime ? isDaylightPeriod(curH,curM) : false;
  bool uvSched       = haveTime ? isUvPeriod(curH,curM)       : false;
  bool dayWindow = daylightSched || uvSched;

  float t1min= dayWindow?S.t1_min_day:S.t1_min_night;
  float t1max= dayWindow?S.t1_max_day:S.t1_max_night;
  float t2min= dayWindow?S.t2_min_day:S.t2_min_night;
  float t2max= dayWindow?S.t2_max_day:S.t2_max_night;

  float t1off = t1min + S.heat_off_delta;
  float t2off = t2min + S.heat_off_delta;

  static bool dayMain=false;
  static bool heat=false;

  bool hasT1=!isnan(tHot), hasT2=!isnan(tShade), bothOK=hasT1&&hasT2;

  // Main (R1) - Purely schedule-based daylight lamp (no sensor delay/checks in AUTO)
  bool newDayMain = false;
  String daylightReason = "";
  if(S.manual[0]==1) {
    newDayMain=false;
    daylightReason = "Ручной режим: Выкл";
  } else if(S.manual[0]==2) {
    newDayMain=true;
    daylightReason = "Ручной режим: Вкл";
  } else {
    newDayMain = daylightSched;
    daylightReason = daylightSched ? "Включение по расписанию" : "Выключение по расписанию";
  }

  // Heat (R3) - OFF at Tmin + delta, max is hard safety stop
  bool newHeat = false;
  String heatReason = "";
  if(S.manual[2]==1) {
    newHeat=false;
    heatReason = "Ручной режим: Выкл";
  } else if(S.manual[2]==2) {
    newHeat=true;
    heatReason = "Ручной режим: Вкл";
  } else {
    bool morningDelay = false;
    if(daylightSched && haveTime){
      int nowM = minutesOf((uint8_t)curH,(uint8_t)curM);
      int startM = minutesOf(S.day_on_h, S.day_on_m);
      int diffM = nowM - startM;
      if(diffM < 0) diffM += 1440;
      if(diffM < 30) morningDelay = true;
    }

    if(morningDelay){
      newHeat = false;
      heatReason = "Утренняя задержка обогрева (30 мин)";
    }
    else if(bothOK){
      if(dayWindow){
        if(tHot < t1min) {
          newHeat=true;
          heatReason = "Температура T1 " + String(tHot,1) + " °C < " + String(t1min,1) + " °C (Порог прогрева день)";
        } else if(tHot >= t1off) {
          newHeat=false;
          heatReason = "Температура T1 " + String(tHot,1) + " °C >= " + String(t1off,1) + " °C (Порог отключения день)";
        } else {
          newHeat = heat;
          heatReason = "Гистерезис (день)";
        }
        if(tHot >= t1max) {
          newHeat=false;
          heatReason = "Аварийное превышение T1: " + String(tHot,1) + " °C >= " + String(t1max,1) + " °C";
        }
      }else{
        bool needOn = (tHot < t1min) || (tShade < t2min);
        bool canOff = (tHot >= t1off) && (tShade >= t2off);
        if(needOn) {
          newHeat=true;
          if (tHot < t1min) {
            heatReason = "Температура T1 " + String(tHot,1) + " °C < " + String(t1min,1) + " °C (Порог прогрева ночь)";
          } else {
            heatReason = "Температура T2 " + String(tShade,1) + " °C < " + String(t2min,1) + " °C (Порог прогрева ночь)";
          }
        } else if(canOff) {
          newHeat=false;
          heatReason = "Достигнуты пороги выключения T1/T2: " + String(tHot,1) + " °C / " + String(tShade,1) + " °C";
        } else {
          newHeat = heat;
          heatReason = "Гистерезис (ночь)";
        }
        if(tHot >= t1max || tShade >= t2max) {
          newHeat=false;
          if (tHot >= t1max) {
            heatReason = "Аварийное превышение T1 (ночь): " + String(tHot,1) + " °C >= " + String(t1max,1) + " °C";
          } else {
            heatReason = "Аварийное превышение T2 (ночь): " + String(tShade,1) + " °C >= " + String(t2max,1) + " °C";
          }
        }
      }
    }else{
      bool have=false; float cur=0,mn=0,mx=0,off=0; String zone="";
      if(hasT1){cur=tHot;   mn=t1min; mx=t1max; off=t1off; have=true; zone="T1";}
      else if(hasT2){cur=tShade; mn=t2min; mx=t2max; off=t2off; have=true; zone="T2";}
      if(have){
        if(cur < mn) {
          newHeat=true;
          heatReason = "Аварийный режим " + zone + ": " + String(cur,1) + " °C < " + String(mn,1) + " °C";
        } else if(cur >= off) {
          newHeat=false;
          heatReason = "Аварийный режим " + zone + ": " + String(cur,1) + " °C >= " + String(off,1) + " °C";
        } else {
          newHeat = heat;
          heatReason = "Аварийный режим гистерезис";
        }
        if(cur >= mx) {
          newHeat=false;
          heatReason = "Аварийный датчик " + zone + " превышение: " + String(cur,1) + " °C >= " + String(mx,1) + " °C";
        }
      } else {
        newHeat=false;
        heatReason = "Датчики неисправны";
      }
    }
  }

  // UV (R2) - Purely schedule-based UV lamp
  bool newUvOn=false;
  String uvReason = "";
  if(S.manual[1]==1) {
    newUvOn=false;
    uvReason = "Ручной режим: Выкл";
  } else if(S.manual[1]==2) {
    newUvOn=true;
    uvReason = "Ручной режим: Вкл";
  } else {
    newUvOn = uvSched;
    uvReason = uvSched ? "Включение по расписанию" : "Выключение по расписанию";
  }

  // R4 раньше выставлялся только в момент сохранения формы и после
  // перезагрузки/смены режима из другого места оставался несинхронизированным.
  bool newR4 = (S.manual[3] == 2);

  // Сравниваем с сохранённым состоянием, а не с digitalRead() по OUTPUT-пину:
  // тот на ESP32 возвращает 0 независимо от уровня, из-за чего расхождение
  // «обнаруживалось» каждую секунду и Telegram заваливался сообщениями.
  bool relaysChanged = (newDayMain != relayGet(0)) || (newUvOn != relayGet(1)) ||
                       (newHeat != relayGet(2)) || (newR4 != relayGet(3));

  if (newDayMain != relayGet(0)) {
    sendTelegramMessage("💡 Дневной свет: " + String(newDayMain ? "ВКЛ" : "ВЫКЛ") + "\nТриггер: " + daylightReason);
  }
  if (newUvOn != relayGet(1)) {
    sendTelegramMessage("☀️ УФ лампа: " + String(newUvOn ? "ВКЛ" : "ВЫКЛ") + "\nТриггер: " + uvReason);
  }
  if (newHeat != relayGet(2)) {
    sendTelegramMessage("🔥 Обогрев: " + String(newHeat ? "ВКЛ" : "ВЫКЛ") + "\nТриггер: " + heatReason);
  }

  dayMain = newDayMain;
  heat = newHeat;

  relaySet(0,dayMain);
  relaySet(1,newUvOn);
  relaySet(2,heat);
  relaySet(3,newR4);

  // Home Assistant узнаёт о переключении сразу, а не на следующей
  // плановой отправке состояния.
  if (relaysChanged) mqttPublishState();
}

// ---- Serial CLI ----
void wifiInfoPrint(){
  Serial.printf("Mode=%s Phase=%s IP=%s Status=%s LastReason=%s\n",
    staOk?"STA":"AP", wifiPhaseName(), ipStr().c_str(),
    wlStatusName(WiFi.status()), reasonText(lastDiscReason).c_str());
  Serial.printf("MAC=%s\n", WiFi.macAddress().c_str());
  if(WiFi.status()==WL_CONNECTED){
    wifi_ap_record_t ap{};
    if(esp_wifi_sta_get_ap_info(&ap)==ESP_OK)
      Serial.printf("SSID=%s RSSI=%d BSSID=%s ch=%d auth=%d\n",
        WiFi.SSID().c_str(), WiFi.RSSI(), WiFi.BSSIDstr().c_str(), ap.primary, ap.authmode);
  }
}
void printHelp(){
  Serial.println(F("HELP | T | STATE | I2C SCAN | MODE"));
  Serial.println(F("R <1..4> ON|OFF|TOGGLE|AUTO"));
  Serial.println(F("AC ON|OFF|AUTO"));
  Serial.println(F("WIFI SET \"ssid\" \"pass\" | WIFI CONNECT | WIFI CLEAR | WIFI SCAN | WIFI INFO | WIFI DBG ON|OFF"));
  Serial.println(F("TIME TZ <±min> | TIME SYNC | TIME SHOW"));
}
void handleLine(String line){
  line.trim(); if(!line.length()) return; String up=line; up.toUpperCase();
  if(up=="HELP"){ printHelp(); return; }
  if(up=="T"){
    Serial.printf("T1(H)=%.1fC H1=%.0f%% | T2(S)=%.1fC H2=%.0f%%\n",
      (double)tHot,(double)hHot,(double)tShade,(double)hShade);
    return;
  }
  if(up=="I2C SCAN"){
    Serial.println("I2C0 (17/18):");
    byte c0=0;
    for(byte a=1;a<127;a++){
      Wire.beginTransmission(a);
      if(Wire.endTransmission()==0){
        Serial.printf("  0x%02X\n",a); c0++;
      }
    }
    if(!c0) Serial.println("  (no devices)");
    Serial.println("I2C1 (8/9):");
    byte c1=0;
    for(byte a=1;a<127;a++){
      Wire1RTC.beginTransmission(a);
      if(Wire1RTC.endTransmission()==0){
        Serial.printf("  0x%02X\n",a); c1++;
      }
    }
    if(!c1) Serial.println("  (no devices)");
    return;
  }
  if(up=="MODE"){ wifiInfoPrint(); return; }

  if(up=="STATE"){
    int ch,cm;
    bool dayWin = getLocalHM(ch,cm) ? isDayPeriod(ch,cm) : true;
    float t1min=dayWin?S.t1_min_day:S.t1_min_night, t1max=dayWin?S.t1_max_day:S.t1_max_night;
    float t2min=dayWin?S.t2_min_day:S.t2_min_night, t2max=dayWin?S.t2_max_day:S.t2_max_night;
    Serial.printf("MODE=%s  T1=%.1f(%s)  T2=%.1f(%s)\n",
      dayWin?"DAY":"NIGHT",
      (double)tHot, isnan(tHot)?"NaN":"OK",
      (double)tShade, isnan(tShade)?"NaN":"OK");
    Serial.printf("THR T1[%0.1f..%0.1f]  T2[%0.1f..%0.1f]  heatOffDelta=%.1f\n",
      (double)t1min,(double)t1max,(double)t2min,(double)t2max,(double)S.heat_off_delta);
    Serial.printf("Relays: MAIN=%d UV=%d HEAT=%d R4=%d AC=%d(m%d)\n",
      relayGet(0), relayGet(1), relayGet(2), relayGet(3),
      ac_is_on, S.ac_manual);
    return;
  }

  if(up=="WIFI SCAN"){
    int n=WiFi.scanNetworks(false,true);
    Serial.printf("Found %d\n",n);
    for(int i=0;i<n;i++){
      Serial.printf("#%d SSID='%s' RSSI=%d ch=%d enc=%d\n",
        i,WiFi.SSID(i).c_str(),WiFi.RSSI(i),WiFi.channel(i),WiFi.encryptionType(i));
    }
    return;
  }
  if(up=="WIFI INFO"){ wifiInfoPrint(); return; }
  if(up=="WIFI DBG ON"){ debugOn=true; Serial.println("DBG=ON"); return; }
  if(up=="WIFI DBG OFF"){ debugOn=false; Serial.println("DBG=OFF"); return; }

  if(up.startsWith("R ")){
    int sp=line.indexOf(' '), sp2=line.indexOf(' ',sp+1);
    if(sp2<0){ Serial.println("ERR"); return; }
    int n=line.substring(sp+1,sp2).toInt(); String a=line.substring(sp2+1); a.toUpperCase();
    if(n<1||n>4){ Serial.println("ERR"); return; }
    int pin=relayPinByNumber(n);
    // Текущее состояние берём из relayState, а не из digitalRead по OUTPUT-пину.
    bool cur=false;
    for(uint8_t i=0;i<3;i++) if(S.lamp_map[i]==n) cur=relayState[i];
    if(n==4) cur=relayState[3];

    if(a=="ON"){ relayWrite(pin,true); relayNoteByNumber(n,true); }
    else if(a=="OFF"){ relayWrite(pin,false); relayNoteByNumber(n,false); }
    else if(a=="TOGGLE"){
      relayWrite(pin,!cur); relayNoteByNumber(n,!cur);
      a = cur ? "OFF" : "ON";   // чтобы ниже сохранился корректный ручной режим
    }
    else if(a=="AUTO"){
      int idx=-1;
      if(n==S.lamp_map[0]) idx=0;
      if(n==S.lamp_map[1]) idx=1;
      if(n==S.lamp_map[2]) idx=2;
      if(n==4) idx=3;
      if(idx>=0){
        relaySetManual((uint8_t)idx, 0, "serial AUTO"); saveSettings(); Serial.println("OK AUTO");
      } else {
        Serial.println("ERR");
      }
      return;
    } else {
      Serial.println("ERR"); return;
    }
    int idx=-1;
    if(n==S.lamp_map[0]) idx=0;
    if(n==S.lamp_map[1]) idx=1;
    if(n==S.lamp_map[2]) idx=2;
    if(n==4) idx=3;
    if(idx>=0){
      relaySetManual((uint8_t)idx, (a=="OFF"?1:2), a=="OFF" ? "serial OFF" : "serial ON");
      saveSettings();
    }
    Serial.println("OK");
    return;
  }

  if(up.startsWith("AC ")){
    String a=line.substring(3); a.toUpperCase();
    if(a=="ON") { acSetManual(2, "serial AC ON"); ac_raw_override=0; saveSettings(); Serial.println("AC ON (manual)"); }
    else if(a=="OFF") { acSetManual(1, "serial AC OFF"); ac_spam_mode=false; ac_raw_override=0; saveSettings(); Serial.println("AC OFF (manual)"); }
    else if(a=="AUTO") { acSetManual(0, "serial AC AUTO"); ac_raw_override=0; saveSettings(); Serial.println("AC AUTO"); }
    else if(a.startsWith("SPAM")){
      ac_spam_mode = true;
      ac_spam_started_ms = millis();
      if (a.length() > 4) {
        String hexStr = line.substring(8); hexStr.trim();
        uint32_t val = strtoul(hexStr.c_str(), NULL, 16);
        if (val > 0) {
          ac_raw_override = val;
          Serial.printf("AC SPAM MODE STARTED (RAW: 0x%X)\n", (unsigned int)val);
        } else {
          ac_raw_override = 0;
          Serial.println("AC SPAM MODE STARTED (NORMAL)");
        }
      } else {
        ac_raw_override = 0;
        Serial.println("AC SPAM MODE STARTED (NORMAL)");
      }
      acSetManual(2, "serial AC SPAM");
      saveSettings();
    }
    else if(a=="STOP") { ac_spam_mode=false; ac_raw_override=0; Serial.println("AC SPAM MODE STOPPED"); }
    else if(a.startsWith("SEND ")){
      String hexStr = line.substring(8); hexStr.trim();
      uint32_t val = strtoul(hexStr.c_str(), NULL, 16);
      if(val > 0){
        ac_raw_override = val;
        acSendRaw(val);
        Serial.printf("[AC SEND RAW] 0x%X\n", (unsigned int)val);
      } else {
        Serial.println("ERR HEX");
      }
    }
    else { Serial.println("ERR"); }
    return;
  }

  if(up.startsWith("WIFI ")){
    if(up=="WIFI CONNECT"){
      if(!S.wifi_ssid.length()){ Serial.println("No SSID"); return; }
      connectSTA();
      // Подключение асинхронное — раньше здесь всегда печаталось "Connected".
      Serial.println("Connect started, see WIFI INFO / DBG for result");
      return;
    }
    if(up=="WIFI CLEAR"){ wifiClearAndAP(); return; }
    if(up.startsWith("WIFI SET ")){
      String a=line.substring(9);
      int q1=a.indexOf('"'),q2=a.indexOf('"',q1+1),q3=a.indexOf('"',q2+1),q4=a.indexOf('"',q3+1);
      if(q1>=0&&q2>q1&&q3>=0&&q4>q3){
        S.wifi_ssid=a.substring(q1+1,q2);
        S.wifi_pass=a.substring(q3+1,q4);
        saveSettings();
        Serial.println("Saved");
      } else {
        int sp=a.indexOf(' ');
        if(sp>0){
          S.wifi_ssid=a.substring(0,sp);
          S.wifi_pass=a.substring(sp+1);
          saveSettings();
          Serial.println("Saved");
        } else Serial.println("ERR");
      }
      return;
    }
  }

  if(up.startsWith("TIME ")){
    if(up=="TIME SYNC"){ Serial.println(syncNTP()?"OK":"FAIL"); return; }
    if(up=="TIME SHOW"){ Serial.println(timeStr()); return; }
    if(up.startsWith("TIME TZ ")){
      S.tz_offset_min=line.substring(8).toInt();
      saveSettings();
      Serial.printf("TZ=%d\n",S.tz_offset_min);
      return;
    }
  }
  Serial.println("ERR (HELP)");
}
void pollSerial(){
  static String sb;
  while(Serial.available()){
    char c=(char)Serial.read();
    if(c=='\r') continue;
    if(c=='\n'){ handleLine(sb); sb=""; }
    else if(sb.length()<256) sb+=c;
  }
}

// ---- Setup / Loop ----
void setup(){
  Serial.begin(115200); delay(200); Serial.println("[BOOT] S3");
  Serial.println();
  Serial.println("=== Terrarium Controller boot ===");
  Serial.println(FW_VERSION);

  Serial.printf("Flash chip size: %u bytes\n", (unsigned)ESP.getFlashChipSize());
  Serial.printf("Sketch size:     %u bytes\n", (unsigned)ESP.getSketchSize());
  Serial.printf("Free OTA space:  %u bytes\n", (unsigned)ESP.getFreeSketchSpace());

  // Очередь Telegram создаём до чего-либо, что может захотеть отправить
  // сообщение (readSensors умеет репортить отброшенные скачки).
  settingsMux = xSemaphoreCreateMutex();
  tgQueue = xQueueCreate(8, sizeof(TgMsg));
  if(!tgQueue) Serial.println("[TG] queue alloc FAILED");

  Serial.println("STEP: WiFi.onEvent");
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);  // реконнектом управляет наш автомат в wifiTick()
  WiFi.onEvent(WiFiEvent);

  Serial.println("STEP: Wire.begin");
  Wire.begin(I2C0_SDA,I2C0_SCL); Wire.setClock(100000);
  Wire1RTC.begin(I2C1_SDA,I2C1_SCL); Wire1RTC.setClock(100000);

  Serial.println("STEP: lcdSafeInit");
  lcdSafeInit();

  Serial.println("STEP: Pins Config"); Serial.flush();
  // Уровень выставляем ДО pinMode: иначе между сбросом и настройкой пина
  // линия висит в воздухе и реле успевает щёлкнуть.
  digitalWrite(PIN_RELAY1,RELAY_OFF); digitalWrite(PIN_RELAY2,RELAY_OFF);
  digitalWrite(PIN_RELAY3,RELAY_OFF); digitalWrite(PIN_RELAY4,RELAY_OFF);
  pinMode(PIN_RELAY1,OUTPUT); pinMode(PIN_RELAY2,OUTPUT); pinMode(PIN_RELAY3,OUTPUT); pinMode(PIN_RELAY4,OUTPUT);
  relayWrite(PIN_RELAY1,false); relayWrite(PIN_RELAY2,false); relayWrite(PIN_RELAY3,false); relayWrite(PIN_RELAY4,false);
  for(int i=0;i<4;i++) relayState[i]=false;

  Serial.println("STEP: DHT begin"); Serial.flush();
  dht1.begin(); dht2.begin(); 
  
  Serial.println("STEP: readSensors"); Serial.flush();
  readSensors();

  Serial.println("STEP: RTC ping"); Serial.flush();
  Wire1RTC.beginTransmission(0x68);
  if(Wire1RTC.endTransmission() == 0) {
    Serial.println("STEP: RTC init"); Serial.flush();
    rtc_ok=rtc.begin(&Wire1RTC);
    if(rtc_ok && rtc.lostPower()) rtc.adjust(DateTime(F(__DATE__),F(__TIME__)));
  } else {
    if(debugOn) Serial.println("RTC not found, skipping"); Serial.flush();
    rtc_ok = false;
  }

  Serial.println("STEP: loadSettings");
  loadSettings();

  // Ручные режимы ПЕРЕЖИВАЮТ перезагрузку (хранятся в NVS).
  // Раньше здесь всё принудительно сбрасывалось в AUTO, и после любого
  // ребута (просадка питания, watchdog, OTA) выставленный вручную режим
  // кондиционера тихо превращался в AUTO — выглядело как «само переключилось
  // спустя время». Вместо сброса громко сообщаем, что оверрайд активен,
  // чтобы забытый Force OFF не остался незамеченным.
  {
    bool anyOverride = (S.ac_manual != 0);
    for(int i=0;i<4;i++) if(S.manual[i] != 0) anyOverride = true;
    if(anyOverride){
      Serial.printf("[BOOT] активны ручные режимы: R1=%u R2=%u R3=%u R4=%u AC=%u "
                    "(0=AUTO,1=OFF,2=ON) — восстановлены из памяти\n",
                    (unsigned)S.manual[0], (unsigned)S.manual[1],
                    (unsigned)S.manual[2], (unsigned)S.manual[3],
                    (unsigned)S.ac_manual);
      bootOverrideNotice = true;   // телеграм отправим, когда поднимется сеть
    }
  }

  Serial.println("STEP: trySTA");
  // Поднимаем портал и запускаем автомат подключения; результат придёт
  // асинхронно в wifiTick(). Синхронную проверку статуса тут делать
  // бессмысленно — WiFi.begin() ещё даже не выполнен.
  trySTA();

  Serial.println("STEP: server.begin");
  server.on("/",HTTP_GET,handleRoot);
  server.on("/settings",HTTP_GET,handleSettings);
  server.on("/save",HTTP_POST,handleSave);
  server.on("/timesync",HTTP_GET,handleTimeSync);
  server.on("/settime",HTTP_GET,handleSetTime);
  server.on("/i2cscan",HTTP_GET,handleI2CScan);
  server.on("/wifiinfo",HTTP_GET,handleWifiInfo);
  server.on("/ap",HTTP_GET,handleForceAP);
  
  // AC routes
  server.on("/ac", HTTP_GET, handleACPage);
  server.on("/save_ac", HTTP_POST, handleSaveAC);

  // IR Learn routes
  server.on("/ir_learn", HTTP_GET, handleIRLearnPage);
  server.on("/ir_start_learn", HTTP_GET, handleIRStartLearn);
  server.on("/ir_learn_stop", HTTP_GET, handleIRLearnStop);
  server.on("/ir_status", HTTP_GET, handleIRStatus);
  server.on("/ir_result", HTTP_GET, handleIRResult);   // старый эндпоинт, оставлен
  server.on("/ir_try", HTTP_GET, handleIRTry);
  server.on("/ir_apply", HTTP_GET, handleIRApply);

  // OTA routes
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/update", HTTP_POST, handleUpdateResult, handleUpdateUpload);

  // Reboot routes (manual)
  server.on("/reboot", HTTP_GET,  handleRebootPage);
  server.on("/reboot", HTTP_POST, handleRebootDo);

  server.onNotFound(notFound);
  server.begin();

  // --- OTA rollback-safe: detect pending verify ---
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t st;
  if(running && esp_ota_get_state_partition(running, &st) == ESP_OK){
    if(st == ESP_OTA_IMG_PENDING_VERIFY){
      otaPendingVerify = true;
      otaBootMs = millis();
      Serial.println("[OTA] Pending verify: will mark VALID after 60s");
    }
  }

  Serial.println("STEP: MQTT ids");
  // Идентификаторы для Home Assistant считаем один раз: они строятся от MAC,
  // а он доступен только после инициализации Wi-Fi.
  mqttInitIds();

  Serial.println("STEP: irrecv.enableIRIn");
  irrecv.enableIRIn();
  if(tgQueue && xTaskCreate(telegramTask, "tgTask", 8192, NULL, 1, NULL) != pdPASS){
    Serial.println("[TG] task create FAILED");
  }
  Serial.println("STEP: setup DONE");

  msToggle=millis();
  msLcdReinit=millis();
  DBG("[NET] %s %s", staOk?"STA":"AP", ipStr().c_str());
}

void loop(){
  pollSerial();

  // Напоминание о ручных режимах, уцелевших после перезагрузки. Отправляем
  // один раз и только когда есть сеть — в setup() её ещё нет.
  if(bootOverrideNotice && staOk){
    bootOverrideNotice = false;
    const char* nm[3] = {"АВТО","принуд. ВЫКЛ","принуд. ВКЛ"};
    String m = "⚠️ Контроллер перезагрузился, ручные режимы сохранены:\n";
    m += "Свет R1: "   + String(nm[S.manual[0] <= 2 ? S.manual[0] : 0]) + "\n";
    m += "УФ R2: "     + String(nm[S.manual[1] <= 2 ? S.manual[1] : 0]) + "\n";
    m += "Обогрев R3: "+ String(nm[S.manual[2] <= 2 ? S.manual[2] : 0]) + "\n";
    m += "Реле R4: "   + String(nm[S.manual[3] <= 2 ? S.manual[3] : 0]) + "\n";
    m += "Кондиционер: "+String(nm[S.ac_manual  <= 2 ? S.ac_manual  : 0]);
    sendTelegramMessage(m);
  }

  if (ac_spam_mode) {
    // Автостоп: раньше режим долбил в эфир раз в секунду до перезагрузки.
    if (millis() - ac_spam_started_ms > AC_SPAM_MAX_MS) {
      ac_spam_mode = false;
      ac_raw_override = 0;
      Serial.println("[SPAM] auto-stop by timeout");
    } else {
      static unsigned long lastSpamMs = 0;
      if (millis() - lastSpamMs > 1000) {
        lastSpamMs = millis();
        if (ac_raw_override) {
          // Раньше raw-код в спам-режиме игнорировался и всё равно уходил
          // обычный собранный пакет.
          Serial.printf("[SPAM SEND] raw=0x%X\n", (unsigned int)ac_raw_override);
          acSendRaw(ac_raw_override);
        } else {
          Serial.printf("[SPAM SEND] proto=%s temp=%.0f\n",
                        typeToString((decode_type_t)S.ac_protocol).c_str(), S.ac_manual_temp);
          acSendState(true);
        }
      }
    }
  }

  wifiTick();                                  // единственное место работы со стеком Wi-Fi
  mqttTick();                                  // Home Assistant: коннект + отправка состояния
  if(apUp) dnsServer.processNextRequest();
  server.handleClient();

  unsigned long ms=millis();
  if(ms-msSens>3000){ msSens=ms; readSensors(); }
  if(ms-msLCD>1000){ msLCD=ms; lcdUpdate(); }

  // Переинициализируем дисплей только если он реально отвалился с шины,
  // иначе раз в минуту экран моргал и показывал "Booting...".
  if(ms-msLcdReinit>60000UL){
    msLcdReinit=ms;
    Wire.beginTransmission(LCD_ADDR);
    bool present = (Wire.endTransmission()==0);
    if(!present){
      lcd_present=false;
    } else if(!lcd_present){
      lcdSafeInit();
    }
  }

  if(ms-msApply>1000){ 
    msApply=ms; 
    applyControls(); 
    applyAcLogic();
  }

  static unsigned long msTgReport = 0;
  if (msTgReport == 0) {
    msTgReport = ms;
  }
  if (ms - msTgReport > 3600000UL) {
    msTgReport = ms;
    String report = "📊 Показания датчиков:\n";
    if (!isnan(tHot)) {
      report += "🌡️ T1 (Прогрев): " + String(tHot, 1) + " °C";
      if (!isnan(hHot)) report += " / H1: " + String(hHot, 0) + " %";
      report += "\n";
    } else {
      report += "🌡️ T1 (Прогрев): ---\n";
    }
    if (!isnan(tShade)) {
      report += "🌡️ T2 (Тень): " + String(tShade, 1) + " °C";
      if (!isnan(hShade)) report += " / H2: " + String(hShade, 0) + " %";
      report += "\n";
    } else {
      report += "🌡️ T2 (Тень): ---\n";
    }
    report += "🕒 Время: " + timeStr();
    sendTelegramMessage(report);
  }
  if(staOk && (ntpDue || ms-msNtp>NTP_EVERY)){ syncNTP(); }

  // Сессия обучения закрывается по общему лимиту либо по простою — чтобы не
  // висеть, если вкладку закрыли.
  if (ir_learn_mode &&
      ((ms - ir_learn_started_ms > IR_LEARN_TIMEOUT_MS) ||
       (ms - ir_learn_last_ms > IR_LEARN_IDLE_MS))) {
    ir_learn_mode = false;
    DBG("[IR] learn session closed (samples=%u, winner=%s)", (unsigned)irSamples,
        irWinnerProto >= 0 ? typeToString((decode_type_t)irWinnerProto).c_str() : "нет");
  }

  // IR Receiver processing
  if (irrecv.decode(&ir_results)) {
    Serial.printf("[IR RECV] Type: %d (%s), Value: 0x%llX, Bits: %d\n",
      (int)ir_results.decode_type,
      typeToString(ir_results.decode_type).c_str(),
      (unsigned long long)ir_results.value,
      ir_results.bits);

    if (ir_learn_mode) {
      // Идёт обучение: копим статистику по разным кнопкам.
      irLearnFeed(&ir_results);
    } else if (IRac::isProtocolSupported(ir_results.decode_type)) {
      // Universal AC state tracking from any remote.
      // Во время обучения этот блок пропускаем: нажатия делаются для
      // распознавания пульта, а не для управления кондиционером.
      stdAc::state_t incomingState;
      if (IRAcUtils::decodeToState(&ir_results, &incomingState)) {
        Serial.printf("[AC-IR] Decoded: proto=%s power=%s temp=%.0f\n",
            typeToString(ir_results.decode_type).c_str(),
            incomingState.power ? "ON" : "OFF",
            incomingState.degrees);
        if (incomingState.power) {
          ac_is_on = true;
          ac_last_on_ms = ms;
        } else {
          ac_is_on = false;
          ac_last_off_ms = ms;
        }
      }
    }
    irrecv.resume();
  }

  // Переподключением полностью управляет wifiTick() выше — отдельный
  // периодический trySTA() больше не нужен и только мешал автомату.

  // rollback-safe: mark image valid after stable run
  if(otaPendingVerify){
    if(ms - otaBootMs > 60000UL){
      esp_err_t r = esp_ota_mark_app_valid_cancel_rollback();
      Serial.printf("[OTA] mark VALID result=%d\n", (int)r);
      otaPendingVerify = false;
    }
  }

  if(ms-msNetLog>5000){
    msNetLog=ms;
    DBG("[NET] %s %s phase=%s T=%s", staOk?"STA":"AP", ipStr().c_str(),
        wifiPhaseName(), timeStr().c_str());
  }
}
