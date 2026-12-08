# Железо и распиновка / Hardware and pinout

Плата: **ESP32-S3 DevKitC-1 N16R8** (16 МБ flash, 8 МБ OPI PSRAM).
Board: **ESP32-S3 DevKitC-1 N16R8** (16 MB flash, 8 MB OPI PSRAM).

## Распиновка / Pinout

| GPIO | Назначение | Role | Примечание / Note |
|---|---|---|---|
| 10 | Реле R1 — дневной свет | Relay R1 — daylight | активный уровень LOW |
| 11 | Реле R2 — УФ-лампа | Relay R2 — UV lamp | активный уровень LOW |
| 12 | Реле R3 — обогрев | Relay R3 — heating | активный уровень LOW |
| 13 | Реле R4 — резерв | Relay R4 — spare | активный уровень LOW |
| 21 | DHT22 №1 — зона прогрева (T1) | DHT22 #1 — basking zone (T1) | подтяжка 10 кОм к 3V3 |
| 14 | DHT22 №2 — тень (T2) | DHT22 #2 — shade (T2) | подтяжка 10 кОм к 3V3 |
| 17 | I2C шина 0 — SDA | I2C bus 0 — SDA | LCD1602, адрес `0x27` |
| 18 | I2C шина 0 — SCL | I2C bus 0 — SCL | LCD1602 |
| 8 | I2C шина 1 — SDA | I2C bus 1 — SDA | DS3231 |
| 9 | I2C шина 1 — SCL | I2C bus 1 — SCL | DS3231 |
| 5 | ИК-передатчик | IR transmitter | через транзистор, см. ниже |
| 6 | ИК-приёмник | IR receiver | VS1838B, выход OUT |

Определения — в `wifiController_v5/wifiController_v5.ino`, блок `// ---- Pins ----`.
Definitions live in the `// ---- Pins ----` block of the main sketch.

## Почему две шины I2C / Why two I2C buses

LCD-бэкпак и DS3231 разнесены на `Wire` и `Wire1` специально. LCD1602 на
длинных проводах и при наводках от реле подвисает и тянет шину за собой; на
одной шине с ним часы начинают терять связь, а это ломает все расписания.
Разделение означает, что зависший экран не уносит с собой время.

The LCD backpack and the DS3231 sit on separate buses (`Wire` and `Wire1`) on
purpose. On long leads and with relay switching noise nearby, the LCD1602 locks
up and drags the bus down with it; sharing a bus, the clock then starts losing
contact, which breaks every schedule. Splitting them means a hung display
cannot take the clock with it.

Код умеет переинициализировать LCD, не трогая RTC, — ещё одна причина держать
их раздельно.

## Реле / Relays

Модуль с активным уровнем **LOW** (`RELAY_ON = LOW`). При старте ESP32 выводы
кратко находятся в неопределённом состоянии — выбирайте модуль с
оптоизоляцией и питайте его силовую часть отдельно от платы, иначе бросок тока
при включении реле роняет контроллер в brownout.

The relay module is **active LOW** (`RELAY_ON = LOW`). ESP32 pins float briefly
at boot, so use an opto-isolated module and power its coil side separately from
the board — otherwise the inrush when a relay closes drops the controller into
a brownout reset.

**Нагрузка 220 В — отдельная оговорка.** Силовая часть делается только с
пониманием, что делаешь: сечение провода под ток лампы и обогревателя, клеммы
под винт, корпус, автомат или предохранитель на линии. Ошибка здесь приводит к
пожару в закрытом объёме рядом с животным, а не к «не работает».

**Mains wiring is on you.** Only do the 230 V side if you know what you are
doing: conductor sized for the lamp and heater current, screw terminals, an
enclosure, and a breaker or fuse on the line. A mistake here causes a fire in a
closed enclosure next to an animal, not a "does not work".

## ИК-передатчик / IR transmitter

GPIO напрямую светодиод не раскачает — дальности не хватит, и кондиционер
команду не увидит. Схема: GPIO 5 → резистор 1 кОм → база NPN-транзистора
(2N2222, S8050 и аналоги), ИК-светодиод в коллекторе через токоограничивающий
резистор 10–22 Ом от 5 В, эмиттер на землю.

A bare GPIO cannot drive the LED hard enough — the range falls short and the AC
never sees the command. Use GPIO 5 → 1 kΩ → base of an NPN transistor (2N2222,
S8050 or similar), with the IR LED on the collector through a 10–22 Ω
current-limiting resistor from 5 V, emitter to ground.

Светодиод должен **видеть приёмник кондиционера** — прямая видимость или
отражение от светлой стены. Проверять дальность стоит на реальном месте
установки: именно отсюда растёт весь узел контроля выключения в прошивке.

Point the LED **at the AC's receiver** — line of sight, or a bounce off a light
wall. Test the range where the device will actually live; the firmware's
off-verification logic exists precisely because this link is unreliable.

## ИК-приёмник / IR receiver

Нужен только для обучения с родного пульта (страница `/ir_learn`). После того
как протокол определён и сохранён, приёмник можно снять.

Only needed to learn the protocol from the original remote (the `/ir_learn`
page). Once the protocol is identified and saved, the receiver can come off.

Ограничение библиотеки IRremoteESP8266: `IRrecv::decode()` возвращает только
первый подошедший протокол, а не список кандидатов. Поэтому обучение построено
на статистике по нескольким разным кнопкам пульта — нажмите их несколько, а не
одну.

A limitation of IRremoteESP8266: `IRrecv::decode()` returns only the first
matching protocol, not a list of candidates. Learning therefore works by
gathering statistics across several different remote buttons — press a few, not
just one.

## Питание / Power

DevKitC по USB тянет логику, но не релейный модуль с четырьмя сработавшими
катушками и не ИК-светодиод на полной мощности. Отдельный источник 5 В на 2 А
на силовую часть, общая земля с платой.

USB powers the logic but not a relay module with four coils energised, nor the
IR LED at full drive. Use a separate 5 V 2 A supply for the load side, with
ground common to the board.

DS3231 ставьте с батарейкой (CR2032). Без неё время теряется при каждом
отключении питания, и до первой успешной синхронизации NTP расписания не
работают — а если интернета нет, не заработают вообще.

Fit the DS3231 with its CR2032 cell. Without it the clock resets on every power
loss, and the schedules do nothing until NTP first succeeds — and never, if
there is no internet.

## Wi-Fi

Прошивка держит мощность передатчика на максимуме (`wifi_tx_power = 78`,
19.5 дБм) и рассчитана на слабый сигнал: эталонная установка живёт при
−79 дБм. Если у вас так же, проблемы со связью лечатся антенной и
расположением, а не настройками — сначала померьте RSSI на странице
`/wifiinfo`.

The firmware keeps TX power at maximum (`wifi_tx_power = 78`, 19.5 dBm) and is
built for a weak link: the reference installation runs at −79 dBm. If yours is
similar, connectivity problems are fixed with the antenna and placement, not
with settings — measure RSSI on the `/wifiinfo` page first.
