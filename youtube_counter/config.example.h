// ПРИКЛАД НАЛАШТУВАНЬ. Скопіюйте цей файл як config.h і заповніть перші чотири рядки.
// config.h у git не потрапляє: там ваш пароль і ключ.
#pragma once

// --- Обов'язково ---
#define WIFI_SSID      "НАЗВА_МЕРЕЖІ"        // лише мережа 2,4 ГГц
#define WIFI_PASSWORD  "ПАРОЛЬ"
#define YT_API_KEY     "ВАШ_КЛЮЧ"      // ключ YouTube Data API v3
#define YT_CHANNEL     "UC... або @назва"    // ID каналу (UC...) або @назва

// --- Екрани ---
#define GOAL           0       // ціль підписників; 0 = наступна кругла цифра
#define SPLASH_SECONDS 5       // космічна заставка після ввімкнення; 0 = без неї
#define SCREEN_SECONDS 8       // скільки секунд показувати кожен екран
#define TOUCH_PAUSE_S  30      // пауза автогортання після дотику, секунд
#define BRIGHTNESS     120     // яскравість 1..255; менша береже екран
#define FLIP_SCREEN    0       // 1 = перевернути зображення на 180 градусів

// --- Дані та час ---
#define UPDATE_MINUTES 15       // як часто питати YouTube
#define TIME_ZONE      "EET-2EEST,M3.5.0/3,M10.5.0/4"   // Київ

// --- Піни ESP32-C3 Super Mini ---
#define PIN_SDA        6
#define PIN_SCL        7
#define PIN_TOUCH      3
#define TOUCH_ACTIVE   HIGH    // LOW, якщо сенсор без дотику дає високий рівень
#define TOUCH_TOGGLE   0       // 1, якщо сенсор сам перемикається «увімк./вимк.»

// --- Wi-Fi ---
// 1 = менша потужність. Допомагає деяким платам Super Mini, що не під'єднуються.
#define WIFI_LOW_POWER 0
