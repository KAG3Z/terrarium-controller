# Changelog

Версии — из строки `FW_VERSION` в `wifiController_v5/wifiController_v5.ino`.
Versions come from the `FW_VERSION` string in the main sketch.

История до публикации репозитория велась только в этой строке, поэтому ниже
восстановлены лишь последние релизы.
Before the repository was published, history lived only in that string, so only
the most recent releases are reconstructed here.

## v3.7.1 — 2026-12-31

Исправлено залипание температуры — влияло на управление обогревом.
Fixed a stuck temperature reading that drove the heater.

- **Температура и влажность теперь фильтруются независимо.** Счётчик отказов
  был общий: пока влажность читалась, он сбрасывался, и температура,
  отвергнутая фильтром скачков, никогда не доживала до порога
  недостоверности. Показание замерзало на старом значении, а обогрев
  продолжал регулироваться по нему — включая аварийный порог перегрева,
  который при этом не срабатывал.
  Temperature and humidity are now filtered independently. A shared failure
  counter was reset by any successful humidity read, so a rejected temperature
  never aged out: the value froze and kept driving the heater, including the
  over-temperature cutoff, which could therefore never fire.
- **У фильтра скачков появился выход.** Три согласованных между собой чтения
  подряд принимаются как новый уровень. Раньше сравнение шло только с
  последним принятым значением, поэтому реальный скачок — замена датчика,
  перенос зонда, возврат после долгого молчания — отвергался бесконечно.
  The spike filter can now escape: three mutually consistent readings are
  accepted as a new level, instead of being rejected forever.
- **Устаревшее показание больше не «воскресает».** При потере доверия к
  датчику база сбрасывается, и первое правдоподобное чтение принимается
  заново, а не сравнивается со старым значением.
  A sensor that has lost trust re-baselines instead of resurrecting its stale
  value.
- Уведомления о скачках в Telegram ограничены по частоте: одно на серию плюс
  кулдаун в минуту. При залипшем датчике бот слал сообщение каждые 3 секунды.
  Spike notifications are rate-limited; a stuck sensor used to produce one
  Telegram message every 3 seconds.

## v3.7.0 — 2026-12-28

Диагностика: кто меняет ручные режимы.
Diagnostics: who changes the manual overrides.

- Все изменения ручного режима реле идут через единственную точку записи
  `relaySetManual()` с указанием источника — как было сделано для
  кондиционера. Раньше MQTT, веб и Serial писали в `S.manual[]` напрямую, и
  выяснить, кто переключил свет или обогрев, было нечем.
  All relay override changes now go through a single `relaySetManual()` that
  records the source, mirroring what the AC already had.
- Источник и давность последней смены видны на дашборде, в Home Assistant
  (4 новых диагностических сенсора) и по новой команде бота `/who`.
  The source and how long ago it changed are visible on the dashboard, in Home
  Assistant (4 new diagnostic sensors) and via the new `/who` bot command.
- Команды MQTT, пришедшие в первые 3 секунды после подписки, помечаются как
  вероятные retained-сообщения: громкая строка в Serial, пометка в источнике и
  счётчик, выведенный отдельным сенсором в Home Assistant.
  MQTT commands arriving within 3 seconds of subscribing are flagged as likely
  retained replays, with a loud serial line, a marked source and a counter
  exposed as its own Home Assistant sensor.

## v3.6.2 — 2026-12-28

- Исправлен повтор команд Telegram: `offset` в `getUpdates` не
  инициализировался, если первый опрос возвращал пустой ответ, сдвигался даже
  при отсутствии обновлений и не защищал от повторной доставки. В результате
  одна команда выполнялась десятки раз, а со временем бот переставал видеть
  новые сообщения.
  Fixed Telegram command replay: the `getUpdates` offset was left
  uninitialised when the first poll came back empty, advanced even when
  nothing arrived, and had no guard against re-delivery.

## v3.6.1 — 2026-12-07

Подготовка к публикации. Поведение устройства не изменилось.
Publication prep. No change in device behaviour.

- Логин к странице OTA и пароль точки доступа вынесены из скетча в
  `secrets.h`, который не хранится в git. Шаблон — `secrets.example.h`.
  OTA login and access-point password moved out of the sketch into a
  git-ignored `secrets.h`; template in `secrets.example.h`.

## v3.6 — 2026-12-06

- Ручные режимы реле и кондиционера больше не сбрасываются в AUTO при
  перезагрузке: сброс в `setup()` убран, состояние поднимается из NVS. После
  старта с активным ручным режимом приходит уведомление в Telegram.
  Manual relay and AC overrides no longer reset to AUTO on reboot; the reset in
  `setup()` is gone and state is restored from NVS, with a Telegram notice when
  the controller starts with an override active.
- Страница «Сохранить все настройки» больше не перетирает режимы, которые на
  ней не трогали: форма передаёт значение на момент отрисовки, и неизменённые
  поля игнорируются.
  The "save all settings" form no longer overwrites modes it did not touch: it
  submits the value as rendered, and unchanged fields are ignored.
- Все изменения ручного режима кондиционера идут через одну функцию
  `acSetManual()` с логированием источника (веб, Telegram, Home Assistant,
  Serial). Источник виден на дашборде и отдельным диагностическим сенсором в
  Home Assistant.
  Every AC mode change now goes through a single `acSetManual()` that logs its
  source; the source is shown on the dashboard and as a diagnostic sensor in
  Home Assistant.
- В Home Assistant добавлены температурные пороги (13 × `number`) и расписания
  (6 × `text`) — настройки меняются без веб-интерфейса.
  Home Assistant gained the temperature thresholds (13 `number` entities) and
  the schedules (6 `text` entities), so settings can be changed without the web
  UI.
- Уставка кондиционера из Home Assistant теперь округляется и зажимается в
  диапазон 16–30 °C вместо молчаливого отклонения; значения выше 45
  распознаются как Фаренгейты и пересчитываются.
  AC setpoints from Home Assistant are rounded and clamped to 16–30 °C instead
  of being silently rejected; values above 45 are treated as Fahrenheit and
  converted.
