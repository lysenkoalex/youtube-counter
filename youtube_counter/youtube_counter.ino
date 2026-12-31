// Настільний лічильник YouTube: ESP32-C3 Super Mini + OLED 0.96" SSD1306 + TTP223B
//
// Дотик: наступний екран. Утримання 1,5 с: вимкнути або ввімкнути дисплей.
// Бібліотеки: U8g2 (olikraus), ArduinoJson 7 (Benoit Blanchon).
// Усі налаштування у файлі config.h.

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Wire.h>
#include <time.h>
#include <U8g2lib.h>
#include <ArduinoJson.h>

#include "config.h"
#include "google_roots.h"

// ---------------------------------------------------------------- Дані

enum Status { ST_WIFI, ST_TIME, ST_LOADING, ST_OK, ST_NET, ST_KEY, ST_QUOTA, ST_CHANNEL };

enum Touch { TOUCH_NONE, TOUCH_TAP, TOUCH_LONG };

struct Stats {
  bool ready;           // дані отримано хоча б раз
  bool subsHidden;      // канал приховав кількість підписників
  uint64_t subs;
  uint64_t views;       // сума переглядів звичайних відео, без Shorts
  uint32_t videos;      // скільки їх; 0 = екран «Перегляди» сховано
  bool videosPart;      // відео забагато, пораховано лише останні
  int64_t today;        // приріст підписників за день
  uint64_t shortsViews; // сума переглядів усіх Shorts
  uint32_t shorts;      // скільки Shorts пораховано
  bool shortsPart;      // Shorts забагато, пораховано лише останні
  bool hasVideo;
  char videoTitle[256];
  uint64_t videoViews;
  uint64_t videoLikes;
  uint64_t videoComments;
};

struct Sum {
  uint64_t views;
  uint32_t count;
  bool part;                                       // список довший, пораховано не все
};

static Stats shared = {};                 // пише мережева задача
static volatile Status status = ST_WIFI;
static SemaphoreHandle_t dataLock;

U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(FLIP_SCREEN ? U8G2_R2 : U8G2_R0, U8X8_PIN_NONE, PIN_SCL, PIN_SDA);

// ---------------------------------------------------------------- Мережа

// 1234567 -> "1 234 567"
static String spaced(uint64_t n) {
  String raw((unsigned long long)n);
  String out;
  int len = raw.length();
  for (int i = 0; i < len; i++) {
    if (i && (len - i) % 3 == 0) out += ' ';
    out += raw[i];
  }
  return out;
}

static uint64_t toNumber(JsonVariantConst v) {
  // YouTube віддає лічильники рядками: "12300"
  const char *s = v.as<const char *>();
  return s ? strtoull(s, nullptr, 10) : 0;
}

static String urlEncode(const char *s) {
  String out;
  char hex[4];
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      snprintf(hex, sizeof(hex), "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

static uint32_t requests = 0;                      // кожен запит коштує 1 одиницю ліміту

// Запит до YouTube. Повертає код HTTP, а за успіху заповнює doc.
static int ytGet(const String &path, JsonDocument &doc) {
  WiFiClientSecure client;
  client.setCACert(GOOGLE_ROOTS);

  HTTPClient http;
  http.setConnectTimeout(15000);
  http.setTimeout(15000);
  if (!http.begin(client, "https://www.googleapis.com/youtube/v3/" + path)) return -1;
  http.addHeader("X-goog-api-key", YT_API_KEY);  // у заголовку, а не в адресі

  requests++;
  int code = http.GET();
  if (code > 0) {
    String body = http.getString();
    DeserializationError err = deserializeJson(doc, body);
    if (err && code == 200) code = -2;
  }
  http.end();
  if (code != 200) Serial.printf("YouTube: код %d\n", code);
  return code;
}

static Status errorStatus(int code, JsonDocument &doc) {
  if (code == 400 || code == 401 || code == 403) {
    const char *msg = doc["error"]["message"] | "";
    const char *reason = doc["error"]["errors"][0]["reason"] | "";
    Serial.printf("Причина: %s %s\n", reason, msg);
    if (strstr(reason, "quota") || strstr(reason, "Limit")) return ST_QUOTA;
    return ST_KEY;
  }
  return ST_NET;
}

// Приріст за день: перше значення доби зберігається у флеш-пам'яті.
static int64_t gainToday(uint64_t subs) {
  struct tm t;
  if (!getLocalTime(&t, 50)) return 0;
  uint32_t day = (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;

  Preferences prefs;
  prefs.begin("ytcounter", false);
  uint64_t base = prefs.getULong64("base", 0);
  if (prefs.getUInt("day", 0) != day || prefs.getString("chan", "") != YT_CHANNEL) {
    base = subs;
    prefs.putULong64("base", base);
    prefs.putUInt("day", day);
    prefs.putString("chan", YT_CHANNEL);
  }
  prefs.end();
  return (int64_t)subs - (int64_t)base;
}

// Лічильник каналу в YouTube відстає, а суми для Shorts немає зовсім. Тому беремо
// список відео й додаємо перегляди кожного, по 50 за запит.
const int LIST_PAGES = 10;                         // до 500 останніх відео

static bool sumViews(const String &list, Sum &out) {
  Sum sum = {};
  String page;
  for (int i = 0; i < LIST_PAGES; i++) {
    String ids;
    {
      JsonDocument doc;
      String path = "playlistItems?part=contentDetails&maxResults=50&fields=nextPageToken,items/contentDetails/videoId&playlistId=" + list;
      if (page.length()) path += "&pageToken=" + page;
      int code = ytGet(path, doc);
      if (code == 404 && i == 0) break;            // таких відео ще немає
      if (code != 200) return false;
      for (JsonVariantConst item : doc["items"].as<JsonArrayConst>()) {
        if (ids.length()) ids += ',';
        ids += item["contentDetails"]["videoId"] | "";
      }
      page = doc["nextPageToken"] | "";
    }
    if (ids.length()) {
      JsonDocument doc;
      if (ytGet("videos?part=statistics&maxResults=50&fields=items/statistics/viewCount&id=" + ids, doc) != 200) return false;
      for (JsonVariantConst item : doc["items"].as<JsonArrayConst>()) {
        sum.views += toNumber(item["statistics"]["viewCount"]);
        sum.count++;
      }
    }
    if (!page.length()) break;
  }
  sum.part = page.length() > 0;
  out = sum;
  return true;
}

static Status fetchAll() {
  Stats s = {};

  // 1. Канал
  String uploads;
  {
    JsonDocument doc;
    String who = YT_CHANNEL[0] == '@' ? "forHandle=" : "id=";
    int code = ytGet("channels?part=statistics,contentDetails&" + who + urlEncode(YT_CHANNEL), doc);
    if (code != 200) return errorStatus(code, doc);
    JsonVariantConst ch = doc["items"][0];
    if (ch.isNull()) return ST_CHANNEL;
    s.subsHidden = ch["statistics"]["hiddenSubscriberCount"] | false;
    s.subs = toNumber(ch["statistics"]["subscriberCount"]);
    uploads = ch["contentDetails"]["relatedPlaylists"]["uploads"] | "";
  }
  if (!s.subsHidden) s.today = gainToday(s.subs);

  // 2. Останнє відео. Якщо відео ще немає, YouTube відповідає 404: це не помилка.
  String videoId;
  if (uploads.length()) {
    JsonDocument doc;
    int code = ytGet("playlistItems?part=contentDetails&maxResults=1&playlistId=" + uploads, doc);
    if (code == 200) videoId = doc["items"][0]["contentDetails"]["videoId"] | "";
    else if (code != 404) return errorStatus(code, doc);
  }
  if (videoId.length()) {
    JsonDocument doc;
    int code = ytGet("videos?part=snippet,statistics&id=" + videoId, doc);
    if (code != 200) return errorStatus(code, doc);
    JsonVariantConst v = doc["items"][0];
    if (!v.isNull()) {
      s.hasVideo = true;
      strlcpy(s.videoTitle, v["snippet"]["title"] | "", sizeof(s.videoTitle));
      s.videoViews = toNumber(v["statistics"]["viewCount"]);
      s.videoLikes = toNumber(v["statistics"]["likeCount"]);
      s.videoComments = toNumber(v["statistics"]["commentCount"]);
    }
  }

  // 3. Суми. YouTube має окремі списки: "UULF..." для звичайних відео, "UUSH..." для
  // Shorts. У документації їх немає, тож якщо не вийшло, лишаємо попередні числа
  // (shared пише лише ця задача).
  Sum sum;
  if (uploads.length() && sumViews("UULF" + uploads.substring(2), sum)) {
    s.views = sum.views;
    s.videos = sum.count;
    s.videosPart = sum.part;
  } else {
    s.views = shared.views;
    s.videos = shared.videos;
    s.videosPart = shared.videosPart;
    Serial.println("Відео: не вдалося оновити");
  }
  if (uploads.length() && sumViews("UUSH" + uploads.substring(2), sum)) {
    s.shortsViews = sum.views;
    s.shorts = sum.count;
    s.shortsPart = sum.part;
  } else {
    s.shortsViews = shared.shortsViews;
    s.shorts = shared.shorts;
    s.shortsPart = shared.shortsPart;
    Serial.println("Shorts: не вдалося оновити");
  }

  s.ready = true;
  xSemaphoreTake(dataLock, portMAX_DELAY);
  shared = s;
  xSemaphoreGive(dataLock);
  Serial.println("Підписники: " + spaced(s.subs) +
                 ", відео: " + String(s.videos) + ", їхні перегляди: " + spaced(s.views) +
                 ", Shorts: " + String(s.shorts) + ", їхні перегляди: " + spaced(s.shortsViews));
  return ST_OK;
}

static void startWifi() {
  WiFi.disconnect();
  delay(100);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
#if WIFI_LOW_POWER
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
#endif
}

// Окрема задача: поки йде запит, екран і кнопка працюють далі.
static void netTask(void *) {
  WiFi.mode(WIFI_STA);
  startWifi();
  bool clockSet = false;
  for (;;) {
    int waited = 0;
    while (WiFi.status() != WL_CONNECTED) {
      status = ST_WIFI;
      delay(500);
      if (++waited % 40 == 0) startWifi();  // раз на 20 с пробуємо заново
    }

    // Без правильного часу не перевірити сертифікат і не порахувати добу
    if (!clockSet) {
      configTzTime(TIME_ZONE, "pool.ntp.org", "time.google.com");
      clockSet = true;
    }
    if (time(nullptr) < 1700000000) {
      status = ST_TIME;
      for (int i = 0; i < 40 && time(nullptr) < 1700000000; i++) delay(500);
      if (time(nullptr) < 1700000000) continue;
    }

    if (status != ST_OK) status = ST_LOADING;
    requests = 0;
    Status result = fetchAll();
    status = result;

    // Після збою мережі пробуємо за хвилину, інакше за розкладом
    uint32_t seconds = result == ST_NET ? 60 : UPDATE_MINUTES * 60;
    // YouTube дає 10 000 одиниць на добу: якщо відео багато, оновлюємо рідше
    seconds = max(seconds, (uint32_t)(requests * 86400UL / 9000));
    for (uint32_t i = 0; i < seconds; i++) delay(1000);
  }
}

// ---------------------------------------------------------------- Числа й текст

// 12345 -> "12.3K", 4500000 -> "4.5M"
static String compact(uint64_t n) {
  if (n < 10000) return String((unsigned long long)n);
  const char *unit = "K";
  uint64_t div = 1000;
  if (n >= 1000000000ULL) { unit = "B"; div = 1000000000ULL; }
  else if (n >= 1000000ULL) { unit = "M"; div = 1000000ULL; }
  uint64_t whole = n / div, tenth = (n % div) * 10 / div;
  String out((unsigned long)whole);
  if (whole < 100 && tenth) out += "." + String((unsigned long)tenth);
  return out + unit;
}

// Наступна кругла ціль: 10, 20, 50, 100, 200, 500, 1000...
static uint64_t goalFor(uint64_t subs) {
  if ((uint64_t)GOAL > 0) return GOAL;
  for (uint64_t p = 10;; p *= 10) {
    if (subs < p) return p;
    if (subs < 2 * p) return 2 * p;
    if (subs < 5 * p) return 5 * p;
  }
}

static void centered(const char *text, int y) {
  int w = oled.getUTF8Width(text);
  oled.drawUTF8(w < 128 ? (128 - w) / 2 : 0, y, text);
}

// Найбільший шрифт, у який число вміщається по ширині
static void bigNumber(const String &text, int y) {
  static const uint8_t *const fonts[] = {
    u8g2_font_logisoso28_tn, u8g2_font_logisoso22_tn, u8g2_font_logisoso16_tn
  };
  for (const uint8_t *font : fonts) {
    oled.setFont(font);
    if (oled.getUTF8Width(text.c_str()) <= 126) {
      centered(text.c_str(), y);
      return;
    }
  }
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  centered(text.c_str(), y);
}

// Довга назва біжить по літері (UTF-8), коротка стоїть на місці
static void marquee(const char *text, int y) {
  const int fit = 21;
  int len = 0;
  for (const char *p = text; *p; p++) if ((*p & 0xC0) != 0x80) len++;
  int skip = 0;
  if (len > fit) {
    int steps = len - fit + 12;                    // пауза на початку й наприкінці
    int pos = (int)((millis() / 220) % steps) - 6;
    skip = constrain(pos, 0, len - fit);
  }
  const char *start = text;
  while (skip > 0 && *start) {
    start++;
    while ((*start & 0xC0) == 0x80) start++;
    skip--;
  }
  const char *end = start;
  for (int n = 0; n < fit && *end; n++) {
    end++;
    while ((*end & 0xC0) == 0x80) end++;
  }
  char part[fit * 4 + 1];
  size_t bytes = min((size_t)(end - start), sizeof(part) - 1);
  memcpy(part, start, bytes);
  part[bytes] = 0;
  oled.drawUTF8(0, y, part);
}

// ---------------------------------------------------------------- Екрани

const int SCREENS = 5;
const int SCREEN_VIEWS = 2;

static int nextScreen(int screen, const Stats &s) {
  screen = (screen + 1) % SCREENS;
  if (screen == SCREEN_VIEWS && s.videos == 0) screen++;
  return screen;
}

// Жовта смужка: назва, годинник, Wi-Fi
static void header(const char *title) {
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  oled.drawUTF8(0, 12, title);

  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm t;
    localtime_r(&now, &t);
    char clock[6];
    snprintf(clock, sizeof(clock), "%02d:%02d", t.tm_hour, t.tm_min);
    oled.drawStr(81, 12, clock);
  }

  if (WiFi.status() != WL_CONNECTED || status > ST_OK) {
    oled.drawStr(119, 12, "!");                    // дані на екрані застарілі
    return;
  }
  int rssi = WiFi.RSSI();
  int bars = rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -78 ? 2 : 1;
  for (int i = 0; i < 4; i++) {
    int h = i < bars ? 3 + i * 2 : 1;
    oled.drawBox(115 + i * 3, 12 - h, 2, h);
  }
}

static void drawSubs(const Stats &s) {
  header("Підписники");
  if (s.subsHidden) {
    oled.setFont(u8g2_font_6x13_t_cyrillic);
    centered("Кількість приховано", 40);
    return;
  }
  bigNumber(spaced(s.subs), 48);
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  char line[40];
  snprintf(line, sizeof(line), "%+ld сьогодні", (long)s.today);
  centered(line, 62);
}

static void drawGoal(const Stats &s) {
  header("До цілі");
  if (s.subsHidden) {
    oled.setFont(u8g2_font_6x13_t_cyrillic);
    centered("Кількість приховано", 40);
    return;
  }
  uint64_t goal = goalFor(s.subs);
  uint64_t done = min(s.subs, goal);
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  String line = spaced(s.subs) + " / " + spaced(goal);
  if (line.length() > 21) line = compact(s.subs) + " / " + compact(goal);
  centered(line.c_str(), 31);

  oled.drawFrame(0, 36, 128, 11);
  int filled = 124 * done / goal;
  if (filled > 0) oled.drawBox(2, 38, filled, 7);

  line = done < goal ? "Ще " + spaced(goal - done) + "  (" + String((int)(100 * done / goal)) + "%)"
                     : String("Ціль досягнуто!");
  centered(line.c_str(), 61);
}

static void drawViews(const Stats &s) {
  header("Перегляди");
  bigNumber(spaced(s.views), 48);
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  String line = (s.videosPart ? "Останні відео: " : "Відео: ") + String(s.videos);
  centered(line.c_str(), 62);
}

static void drawShorts(const Stats &s) {
  header("Shorts");
  bigNumber(spaced(s.shortsViews), 48);
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  String line = s.shorts == 0 ? String("Shorts ще немає")
              : s.shortsPart  ? "За останні " + String(s.shorts)
                              : "Усього Shorts: " + String(s.shorts);
  centered(line.c_str(), 62);
}

static void drawVideo(const Stats &s) {
  header("Нове відео");
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  if (!s.hasVideo) {
    centered("Відео ще немає", 40);
    return;
  }
  marquee(s.videoTitle, 29);
  String line = "Перегляди: " + compact(s.videoViews);
  oled.drawUTF8(0, 45, line.c_str());
  line = "Лайки " + compact(s.videoLikes) + " Ком " + compact(s.videoComments);
  oled.drawUTF8(0, 61, line.c_str());
}

// Поки даних ще немає: що відбувається або що виправити
static void drawStatus() {
  const char *a = "", *b = "";
  switch (status) {
    case ST_WIFI:    a = "Шукаю Wi-Fi...";     b = WIFI_SSID; break;
    case ST_TIME:    a = "Дізнаюся час...";    break;
    case ST_LOADING: a = "Питаю YouTube...";   break;
    case ST_KEY:     a = "Ключ не прийнято";   b = "Перевірте API-ключ"; break;
    case ST_QUOTA:   a = "Ліміт запитів";      b = "Спробую пізніше"; break;
    case ST_CHANNEL: a = "Канал не знайдено";  b = "Перевірте ID каналу"; break;
    case ST_NET:     a = "Немає відповіді";    b = "Повтор за хвилину"; break;
    default:         break;
  }
  header("CH-01");
  oled.setFont(u8g2_font_6x13_t_cyrillic);
  centered(a, 36);
  centered(b, 54);
}

// ---------------------------------------------------------------- Заставка

static void column(int x, int y, int h) {
  if (x >= 0 && x < 128) oled.drawVLine(x, y, h);
}

// Планета з кільцем: спереду кільце темне, ззаду сховане
static void drawPlanet(int cx, int cy) {
  const int r = 8, ring = 14;
  oled.drawDisc(cx, cy, r);
  for (int dx = -ring; dx <= ring; dx++) {
    int dy = (int)(4.0f * sqrtf(1.0f - (float)(dx * dx) / (ring * ring)) + 0.5f);
    bool inside = dx * dx + dy * dy <= r * r;
    if (!inside) column(cx + dx, cy - dy, 1);
    oled.setDrawColor(inside ? 0 : 1);
    column(cx + dx, cy + dy, 1);
    oled.setDrawColor(1);
  }
}

// Ракета носом праворуч, x і y у центрі корпусу
static void drawRocket(int x, int y, uint32_t t, bool boost) {
  for (int i = 0; i < 5; i++) column(x - 8 + i, y - 7 + i, 15 - 2 * i);    // крила
  for (int i = 0; i < 14; i++) column(x - 8 + i, y - 3, 7);                // корпус
  for (int i = 0; i < 7; i++) column(x + 6 + i, y - (6 - i) / 2, (6 - i) / 2 * 2 + 1);
  oled.setDrawColor(0);                                                    // ілюмінатор
  for (int i = 0; i < 3; i++) column(x + 1 + i, y - 1, 3);
  oled.setDrawColor(1);
  int flame = (boost ? 14 : 5) + (int)(t / 60 % 3) * 2;
  for (int i = 0; i < flame; i++) {
    int h = 2 - i * 3 / flame;
    if ((i + t / 60) % 4 != 3) column(x - 10 - i, y - h, 2 * h + 1);
  }
}

// p: хід заставки від 0 до 1000, t: мілісекунди від початку
static void drawSplash(int p, uint32_t t) {
  bool boost = p >= 780;

  // Зорі, на розгоні витягуються в лінії
  for (int i = 0; i < 18; i++) {
    int speed = 1 + i % 3;
    int x = 127 - (int)((i * 53 + t * speed / (boost ? 12 : 40)) % 128);
    int len = boost ? 4 * speed : 1;
    for (int k = 0; k < len; k++) column(x + k, 18 + i * 37 % 35, 1);
  }

  oled.setFont(u8g2_font_6x13_t_cyrillic);
  centered(p < 260 ? "Космічний пост" : p < 520 ? "Паливо: норма" : p < 780 ? "Курс: YouTube" : "Старт!", 12);

  if (!boost) drawPlanet(110 - p / 50, 28);

  if (p < 900) {
    int x = 50;
    if (p < 250) x = 50 - 80 * (250 - p) / 250 * (250 - p) / 250;          // підлітає
    if (boost) x = 50 + 110 * (p - 780) / 120 * (p - 780) / 120;           // відлітає
    int y = 43 + (!boost && t / 300 % 2 ? 1 : 0);
    drawRocket(x, y, t, boost);
  } else {
    oled.setFont(u8g2_font_10x20_t_cyrillic);
    oled.setDrawColor(0);                          // зорі не перетинають напис
    oled.drawBox(20, 26, 88, 24);
    oled.setDrawColor(1);
    centered("ПОЇХАЛИ!", 45);
  }

  // Смужка завантаження з поділками
  oled.drawFrame(0, 55, 128, 9);
  int blocks = min(p, 780) * 20 / 780;
  for (int i = 0; i < blocks; i++) oled.drawBox(4 + i * 6, 57, 5, 5);
}

// Wi-Fi тим часом під'єднується у своїй задачі. Дотик пропускає заставку.
static void playSplash() {
  const uint32_t total = SPLASH_SECONDS * 1000UL;
  uint32_t start = millis(), t;
  while ((t = millis() - start) < total) {
    if (t > 800 && digitalRead(PIN_TOUCH) == TOUCH_ACTIVE) break;
    oled.clearBuffer();
    drawSplash((int)(t * 1000 / total), t);
    oled.sendBuffer();
    delay(10);
  }
}

// ---------------------------------------------------------------- Дотик

static Touch readTouch() {
  static bool raw = false, stable = false, longSent = false;
  static uint32_t changedAt = 0, pressedAt = 0;
  static bool first = true;
  uint32_t now = millis();

  bool level = digitalRead(PIN_TOUCH) == TOUCH_ACTIVE;
  if (first) { raw = stable = level; longSent = true; first = false; }
  if (level != raw) { raw = level; changedAt = now; }

  if (raw != stable && now - changedAt > 30) {
    stable = raw;
#if TOUCH_TOGGLE
    return TOUCH_TAP;                              // кожна зміна рівня = дотик
#else
    if (stable) { pressedAt = now; longSent = false; }
    else if (!longSent) return TOUCH_TAP;
#endif
  }
#if !TOUCH_TOGGLE
  if (stable && !longSent && now - pressedAt > 1500) {
    longSent = true;
    return TOUCH_LONG;
  }
#endif
  return TOUCH_NONE;
}

// ---------------------------------------------------------------- Головне

void setup() {
  Serial.begin(115200);
  pinMode(PIN_TOUCH, TOUCH_ACTIVE == HIGH ? INPUT_PULLDOWN : INPUT_PULLUP);

  Wire.begin(PIN_SDA, PIN_SCL);
  oled.setBusClock(400000);
  oled.begin();
  oled.setContrast(BRIGHTNESS);

  dataLock = xSemaphoreCreateMutex();
  xTaskCreate(netTask, "net", 16384, nullptr, 1, nullptr);
  playSplash();
  if (millis() < 1000) delay(600);                 // без заставки: сенсор калібрується
}

void loop() {
  static int screen = 0;
  static bool displayOn = true;
  static uint32_t switchedAt = 0, pausedAt = 0, flashAt = 0, drawnAt = 0;
  static bool paused = false, flashing = false;
  static bool haveLast = false;
  static uint64_t lastSubs = 0;
  static Stats s;
  uint32_t now = millis();

  Touch touch = readTouch();
  if (touch != TOUCH_NONE) Serial.println(touch == TOUCH_TAP ? "Дотик" : "Довгий дотик");
  if (touch == TOUCH_LONG || (touch == TOUCH_TAP && !displayOn)) {
    displayOn = !displayOn;
    oled.setPowerSave(displayOn ? 0 : 1);
    switchedAt = now;
  } else if (touch == TOUCH_TAP) {
    screen = nextScreen(screen, s);
    switchedAt = pausedAt = now;
    paused = true;
    flashing = false;
    drawnAt = 0;                                   // намалювати відразу
  }

  if (paused && now - pausedAt > TOUCH_PAUSE_S * 1000UL) { paused = false; switchedAt = now; }
  if (!paused && !flashing && now - switchedAt > SCREEN_SECONDS * 1000UL) {
    screen = nextScreen(screen, s);
    switchedAt = now;
  }

  if (displayOn && (drawnAt == 0 || now - drawnAt > 100)) {
    drawnAt = now;
    xSemaphoreTake(dataLock, portMAX_DELAY);
    s = shared;
    xSemaphoreGive(dataLock);

    if (screen == SCREEN_VIEWS && s.videos == 0) screen++;

    if (s.ready && !s.subsHidden) {
      if (haveLast && s.subs > lastSubs) {         // новий підписник: блимаємо
        flashing = true;
        flashAt = switchedAt = now;
        screen = 0;
      }
      lastSubs = s.subs;
      haveLast = true;
    }
    if (flashing && now - flashAt > 4000) { flashing = false; switchedAt = now; }

    oled.clearBuffer();
    if (!s.ready) drawStatus();
    else if (screen == 0) drawSubs(s);
    else if (screen == 1) drawGoal(s);
    else if (screen == SCREEN_VIEWS) drawViews(s);
    else if (screen == 3) drawShorts(s);
    else drawVideo(s);

    if (flashing && ((now - flashAt) / 400) % 2 == 0) {
      oled.setDrawColor(2);                        // інверсія синьої частини
      oled.drawBox(0, 16, 128, 48);
      oled.setDrawColor(1);
    }
    oled.sendBuffer();
  }
  delay(5);
}
