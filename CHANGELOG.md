# Changelog

Версии — из строки `FW_VERSION` в `wifiController_v5/wifiController_v5.ino`.
Versions come from the `FW_VERSION` string in the main sketch.

История до публикации репозитория велась только в этой строке, поэтому ниже
восстановлены лишь последние релизы.
Before the repository was published, history lived only in that string, so only
the most recent releases are reconstructed here.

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
