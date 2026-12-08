// ---------------------------------------------------------------------------
// secrets.example.h — шаблон локальных учётных данных / local credentials
//
// RU: скопируйте этот файл в secrets.h (рядом, в той же папке) и подставьте
//     свои значения. secrets.h в репозиторий не попадает (см. .gitignore),
//     поэтому ваши пароли не утекут при push.
//         Copy-Item secrets.example.h secrets.h
//
// EN: copy this file to secrets.h in the same folder and put your own values
//     in. secrets.h is git-ignored, so your passwords never reach the repo.
//         cp secrets.example.h secrets.h
// ---------------------------------------------------------------------------
#pragma once

// Basic-auth для страницы OTA-обновления (/update).
// Login/password for the OTA update page (/update).
// ВАЖНО: смените оба значения — иначе любой, кто дотянется до устройства по
// сети, сможет залить свою прошивку.
#define SECRET_OTA_USER "admin"
#define SECRET_OTA_PASS "change-me"

// Точка доступа, которую контроллер поднимает, когда не смог подключиться
// к домашнему Wi-Fi (окно первичной настройки, http://192.168.4.1).
// Fallback access point used for initial setup.
// WPA2 требует минимум 8 символов. / WPA2 needs 8 characters minimum.
#define SECRET_AP_SSID "Terrarium Setup"
#define SECRET_AP_PASS "change-me-too"
