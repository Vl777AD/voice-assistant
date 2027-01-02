/*
  ESP32-S3 Voice Assistant + Internet Radio  (власний аналог xiaozhi, Arduino IDE)

  Плата: ESP32-S3-DevKitC-1 N16R8 (16 МБ flash, 8 МБ PSRAM)
  Залізо та підключення (як у плати xiaozhi "Bread Compact WiFi"):
    INMP441 (L/R -> GND, VDD -> 3V3):   WS=4,  SCK=5,  SD=6
    MAX98357A (VIN -> 5V):              DIN=7, BCLK=15, LRC=16
    OLED SSD1306 128x64 (I2C):          SDA=41, SCL=42
    Кнопки (між піном і GND):           TALK=GPIO0 (BOOT), VOL-=39, VOL+=40

  Схема роботи (push-to-talk):
    тримаєте TALK -> запис у PSRAM -> Groq Whisper (розпізнавання)
    -> Groq Chat (відповідь + інструменти: play_radio / stop_radio / set_volume)
    -> Google Translate TTS (озвучка, MP3) -> динамік.
    Радіо під час розмови зупиняється і потім саме відновлюється.

  Налаштування Arduino IDE (Tools):
    Board: ESP32S3 Dev Module        Flash Size: 16MB
    PSRAM: "OPI PSRAM"               USB CDC On Boot: Enabled
    Partition Scheme: "16M Flash (3MB APP/9.9MB FATFS)" (або будь-яка з APP від 2 МБ)
    Ядро esp32 by Espressif: 2.0.17 (рекомендовано; з ядром 3.x можливий конфлікт драйверів I2S)

  Бібліотеки (Менеджер бібліотек):
    ESP8266Audio (Earle F. Philhower), U8g2 (olikraus), ArduinoJson 7.x (Benoit Blanchon)

  НАЛАШТУВАННЯ Wi-Fi І КЛЮЧА - НА САМІЙ ПЛАТІ (нічого не вписується у скетч):
    Перший запуск (або утримуйте кнопку VOL- під час увімкнення, або Wi-Fi не підключається):
    плата створює мережу "Voice-Setup" (пароль voice1234). Підключіться з телефона,
    відкрийте http://192.168.4.1 , введіть Wi-Fi і ключ Groq, натисніть "Зберегти".
    Дані зберігаються у пам'яті плати (NVS). Ключ не потрапляє у .bin.
  ОНОВЛЕННЯ ПО WI-FI: після першої прошивки відкрийте http://<IP плати> (IP видно на екрані;
    логін admin, пароль = AP_PASS). Там: кнопка "Оновити з GitHub" (береться Release "latest"
    вашого публічного репозиторію, вказаного на сторінці налаштувань) або завантаження файлу *.ino.bin.
    Потрібна схема розділів з двома OTA-слотами: "16M Flash (3MB APP/9.9MB FATFS)".
  УВАГА: TLS без перевірки сертифіката (setInsecure).
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiMulti.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Update.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <driver/i2s.h>
#include <vector>
#if __has_include(<esp_idf_version.h>)
#include <esp_idf_version.h>
#endif
#include "AudioFileSource.h"
#include "AudioFileSourceICYStream.h"
#include "AudioFileSourceBuffer.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"

// ===================== НАЛАШТУВАННЯ =====================
// Wi-Fi і ключ Groq вводяться через сторінку налаштувань на платі (див. вище)
String cfgSsid, cfgPass, cfgKey, cfgRepo;
const char* FW_VERSION = "2.6";
const char* DEFAULT_REPO = "Vl777AD/voice-assistant";   // GitHub: власник/назва (друга літера - мала L)
const char* FW_ASSET   = "VoiceAssistant_ESP32S3.ino.bin";   // файл у GitHub Release "latest"
WebServer* webSrv = nullptr;
bool wakeOn = false;      // голосове звертання (зберігається в налаштуваннях, за замовчуванням вимкнено)
bool wkLearning = false;       // іде навчання слова
int  wkTplCount = 0;      // скільки відбитків слова-активатора навчено (0 = не навчено)
bool micTestRequested = false; // запит на тест мікрофона з веб-сторінки
bool learnRequested = false;   // запит на навчання слова з веб-сторінки
bool talkArmed = false;   // кнопка TALK реагує лише після того, як її побачили відпущеною
bool otaBusy = false;     // під час оновлення прошивки мікрофон не слухаємо
const char* AP_NAME = "Voice-Setup";
const char* AP_PASS = "voice1234";

// Моделі Groq (безкоштовний ключ): змініть назву, якщо модель зникне зі списку Groq
const char* STT_MODEL    = "whisper-large-v3";
const char* STT_MODEL2   = "whisper-large-v3-turbo";   // запасна модель: у неї окремий ліміт Groq
const char* STT_LANGUAGE = "uk";          // "" = автовизначення мови
const char* CHAT_MODEL   = "openai/gpt-oss-20b";   // Groq; інструменти підтримуються
const char* TTS_LANG     = "uk";                  // мова озвучки (Google Translate TTS)

// Динамік (MAX98357A)
#define PIN_SPK_BCLK 15
#define PIN_SPK_LRC  16
#define PIN_SPK_DOUT 7
// Мікрофон (INMP441)
#define PIN_MIC_SCK  5
#define PIN_MIC_WS   4
#define PIN_MIC_SD   6
// Кнопки (між пiном і GND)
#define PIN_TALK     0     // кнопка BOOT на платі
#define PIN_VOL_DN   39
#define PIN_VOL_UP   40
// OLED
#define PIN_OLED_SDA 41
#define PIN_OLED_SCL 42

const float   MAX_GAIN     = 1.0f;   // верхня межа підсилення динаміка
const uint8_t VOL_STEPS    = 20;
const uint8_t VOL_DEFAULT  = 14;
const int     MIC_SHIFT    = 13;     // підсилення мікрофона: менше число = гучніше (16 = без підсилення)
const int     MAX_REC_SEC  = 12;
const bool    WAKE_ENABLED   = true;     // реагувати на звертання голосом (без кнопки), коли радіо вимкнене
const int     WAKE_SPEECH_LEVEL = 1000;   // мін. гучність голосу для слова-активатора і команди (шум плати нижче)
const int     WAKE_MIN_LEVEL = 600;      // поріг гучності для початку фрази (менше - чутливіше; більше - менше хибних спрацювань)
static const char* WAKE_WORDS[] = { "робот", "помічник", "помощник", "асистент", "ассистент" };
static const int   WAKE_WORD_COUNT = sizeof(WAKE_WORDS) / sizeof(WAKE_WORDS[0]);
const int     MIN_REC_MS   = 400;
const uint32_t RADIO_BUFFER = 64 * 1024;   // PSRAM дозволяє великий буфер
const uint32_t TTS_BUFFER   = 32 * 1024;

struct Station { const char* name; const char* alias; const char* url; };
// Перевірте URL: потоки можуть змінюватись. Потрібні MP3 по http.
Station stations[] = {
  { "SomaFM Groove Salad", "somafm groove salad ambient chill", "http://ice1.somafm.com/groovesalad-128-mp3" },
  { "Radio Paradise",      "paradise",                          "http://stream.radioparadise.com/mp3-128" },
  { "Radio ROKS",          "roks",                              "http://online.radioroks.ua/RadioROKS" },
  { "Hit FM",              "hit",                               "http://online.hitfm.ua/HitFM" },
  { "Kiss FM",             "kiss",                              "http://online.kissfm.ua/KissFM" },
};
const int STATION_COUNT = sizeof(stations) / sizeof(stations[0]);

// Типи для сигнатур функцій: мають бути оголошені ДО першої функції (автопрототипи Arduino)
enum Face { FACE_IDLE, FACE_LISTEN, FACE_THINK, FACE_SPEAK, FACE_HAPPY, FACE_SAD };
struct Resp { int status = 0; bool chunked = false; long len = -1; };
struct ChatResult { String content; String tool; String arg; bool ok = false; };
// ========================================================

static const char* API_HOST = "api.groq.com";
static const int   REC_RATE = 16000;
static const size_t MAX_REC_BYTES = (size_t)REC_RATE * 2 * MAX_REC_SEC;
static uint8_t* recBuf = nullptr;   // запис у PSRAM
static size_t   recLen = 0;

// Опис інструментів для моделі (аналог MCP-інструментів xiaozhi)
static const char* TOOLS_JSON = R"JSON([
 {"type":"function","function":{"name":"play_radio","description":"Увімкнути інтернет-радіо. Викликай, коли користувач просить увімкнути радіо чи станцію.",
  "parameters":{"type":"object","properties":{"station":{"type":"string","description":"Номер станції зі списку (бажано) або її назва"}},"required":["station"]}}},
 {"type":"function","function":{"name":"stop_radio","description":"Вимкнути радіо.","parameters":{"type":"object","properties":{}}}},
 {"type":"function","function":{"name":"set_volume","description":"Встановити гучність динаміка від 0 до 20.",
  "parameters":{"type":"object","properties":{"level":{"type":"integer","minimum":0,"maximum":20}},"required":["level"]}}}
])JSON";

// Якщо зображення перевернуте - замініть U8G2_R0 на U8G2_R2
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE, PIN_OLED_SCL, PIN_OLED_SDA);
WiFiMulti wifiMulti;
Preferences prefs;

AudioOutputI2S           *out  = nullptr;
AudioFileSourceICYStream *rFile = nullptr;
AudioFileSourceBuffer    *rBuff = nullptr;
AudioGeneratorMP3        *rMp3  = nullptr;

int      curStation  = 0;
uint8_t  volume      = VOL_DEFAULT;
bool     radioWanted = false;
uint32_t radioRetryAt = 0;
uint32_t lastWifiTry = 0;
uint32_t lastDraw    = 0;
bool     prefsDirty  = false;
uint32_t prefsDirtyAt = 0;
uint32_t volShownUntil = 0;
bool     volDnPrev = false, volUpPrev = false;

struct Turn { String role; String text; };
std::vector<Turn> hist;
const size_t HIST_MAX = 6;   // 3 пари запит/відповідь

// ============================ ДИСПЛЕЙ ============================
// Коли звук не грає, тримаємо лінії підсилювача на землі, щоб вони не ловили наводки
static inline void quietSpk() {
  pinMode(PIN_SPK_BCLK, OUTPUT); digitalWrite(PIN_SPK_BCLK, LOW);
  pinMode(PIN_SPK_LRC, OUTPUT);  digitalWrite(PIN_SPK_LRC, LOW);
  pinMode(PIN_SPK_DOUT, OUTPUT); digitalWrite(PIN_SPK_DOUT, LOW);
}

void drawWrapped(const String& s, int y, int lineH, int maxLines) {
  int i = 0, line = 0;
  String cur;
  while (i < (int)s.length() && line < maxLines) {
    int j = i + 1;
    while (j < (int)s.length() && ((s[j] & 0xC0) == 0x80)) j++;       // межа символу UTF-8
    String ch = s.substring(i, j);
    if (ch == "\n") {
      u8g2.drawUTF8(0, y + line * lineH, cur.c_str());
      line++; cur = ""; i = j; continue;
    }
    if (u8g2.getUTF8Width((cur + ch).c_str()) > 128) {
      u8g2.drawUTF8(0, y + line * lineH, cur.c_str());
      line++; cur = "";
    }
    cur += ch;
    i = j;
  }
  if (line < maxLines && cur.length()) u8g2.drawUTF8(0, y + line * lineH, cur.c_str());
}

void showStatus(const char* title, const String& detail = "") {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_7x13_t_cyrillic);
  u8g2.drawUTF8(0, 12, title);
  u8g2.drawHLine(0, 15, 128);
  u8g2.setFont(u8g2_font_6x12_t_cyrillic);
  drawWrapped(detail, 28, 12, 3);
  u8g2.sendBuffer();
}

// ============================ ОБЛИЧЧЯ РОБОТА ============================
// Верхні 16 рядків - заголовок (жовта зона на двокольоровому екрані), нижче - обличчя.
static void drawEye(int cx, int cy, int w, int h) { u8g2.drawRBox(cx - w / 2, cy - h / 2, w, h, 5); }
static void drawPupil(int cx, int cy, int r) {
  u8g2.setDrawColor(0); u8g2.drawDisc(cx, cy, r); u8g2.setDrawColor(1);
}

static void paintMouth(Face f, bool open, int level) {
  switch (f) {
    case FACE_SPEAK:
      if (open) u8g2.drawRBox(52, 45, 24, 14, 5); else u8g2.drawRBox(52, 51, 24, 5, 2);
      break;
    case FACE_LISTEN: {
      int r = 3 + (level * 8) / 32768;
      if (r > 11) r = 11;
      u8g2.drawCircle(64, 53, r);
      break;
    }
    case FACE_THINK: {
      u8g2.drawHLine(54, 54, 14);
      int n = (millis() / 350) % 4;
      for (int i = 0; i < n; i++) u8g2.drawDisc(78 + i * 8, 54, 2);
      break;
    }
    case FACE_HAPPY:
      u8g2.drawCircle(64, 45, 13, U8G2_DRAW_LOWER_LEFT | U8G2_DRAW_LOWER_RIGHT);
      u8g2.drawCircle(64, 46, 13, U8G2_DRAW_LOWER_LEFT | U8G2_DRAW_LOWER_RIGHT);
      break;
    case FACE_SAD:
      u8g2.drawCircle(64, 63, 9, U8G2_DRAW_UPPER_LEFT | U8G2_DRAW_UPPER_RIGHT);
      u8g2.drawCircle(64, 63, 8, U8G2_DRAW_UPPER_LEFT | U8G2_DRAW_UPPER_RIGHT);
      break;
    default:
      u8g2.drawCircle(64, 48, 9, U8G2_DRAW_LOWER_LEFT | U8G2_DRAW_LOWER_RIGHT);
      break;
  }
}

static void paintFace(Face f, bool open, int level) {
  const int ex1 = 36, ex2 = 92, ey = 34;
  switch (f) {
    case FACE_LISTEN:
      drawEye(ex1, ey, 26, 26); drawEye(ex2, ey, 26, 26);
      drawPupil(ex1, ey, 5); drawPupil(ex2, ey, 5);
      break;
    case FACE_THINK:
      drawEye(ex1, ey, 24, 24); drawEye(ex2, ey, 24, 24);
      drawPupil(ex1 + 5, ey - 5, 6); drawPupil(ex2 + 5, ey - 5, 6);
      break;
    case FACE_HAPPY:                                   // очі-дужки ^ ^
      for (int r = 8; r <= 10; r++) {
        u8g2.drawCircle(ex1, ey + 6, r, U8G2_DRAW_UPPER_LEFT | U8G2_DRAW_UPPER_RIGHT);
        u8g2.drawCircle(ex2, ey + 6, r, U8G2_DRAW_UPPER_LEFT | U8G2_DRAW_UPPER_RIGHT);
      }
      break;
    case FACE_SAD:
      drawEye(ex1, ey + 2, 20, 16); drawEye(ex2, ey + 2, 20, 16);
      drawPupil(ex1, ey + 6, 4); drawPupil(ex2, ey + 6, 4);
      u8g2.drawDisc(ex2 + 12, ey + 16, 2);             // сльозинка
      break;
    default: {                                          // IDLE і SPEAK: очі з морганням
      bool blink = (f == FACE_IDLE) && (millis() % 4200 < 300);
      if (blink) { u8g2.drawRBox(ex1 - 10, ey - 1, 20, 3, 1); u8g2.drawRBox(ex2 - 10, ey - 1, 20, 3, 1); }
      else { drawEye(ex1, ey, 20, 22); drawEye(ex2, ey, 20, 22); }
      break;
    }
  }
  paintMouth(f, open, level);
}

static void drawTitle(const char* title) {
  u8g2.setFont(u8g2_font_7x13_t_cyrillic);
  if (u8g2.getUTF8Width(title) > 128) u8g2.setFont(u8g2_font_6x12_t_cyrillic);
  u8g2.drawUTF8(0, 12, title);
  u8g2.drawHLine(0, 15, 128);
}

void drawFace(Face f, const char* title, bool open = false, int level = 0) {
  u8g2.clearBuffer();
  drawTitle(title);
  paintFace(f, open, level);
  u8g2.sendBuffer();
}

// Швидке оновлення лише рота під час озвучки (малий обсяг даних, щоб не переривати звук)
void speakFaceTick() {
  static uint32_t last = 0;
  static bool open = false;
  uint32_t n = millis();
  if (n - last < 170) return;
  last = n;
  open = !open;
  u8g2.setDrawColor(0);
  u8g2.drawBox(40, 40, 48, 24);
  u8g2.setDrawColor(1);
  paintMouth(FACE_SPEAK, open, 0);
  u8g2.updateDisplayArea(5, 5, 6, 3);
}

void drawIdle() {
  String title;
  Face f;
  if (WiFi.status() != WL_CONNECTED) {
    title = "Wi-Fi..."; f = FACE_SAD;
  } else if (radioWanted) {
    title = stations[curStation].name; f = FACE_HAPPY;
  } else {
    int ph = (millis() / 3500) % 3;
    if (ph == 0) title = "Голосовий помічник";
    else if (ph == 1) title = (WAKE_ENABLED && wakeOn && wkTplCount > 0) ? String("Привіт, Робот...") : String("Тримайте кнопку");
    else title = WiFi.localIP().toString();
    f = FACE_IDLE;
  }
  u8g2.clearBuffer();
  drawTitle(title.c_str());
  paintFace(f, false, 0);
  if (millis() < volShownUntil) {                      // смужка гучності поверх рота
    u8g2.setDrawColor(0); u8g2.drawBox(0, 50, 128, 14); u8g2.setDrawColor(1);
    u8g2.drawFrame(0, 52, 100, 10);
    u8g2.drawBox(2, 54, (96 * volume) / VOL_STEPS, 6);
    char v[8];
    snprintf(v, sizeof(v), "%2u", volume);
    u8g2.setFont(u8g2_font_6x12_t_cyrillic);
    u8g2.drawStr(108, 61, v);
  }
  u8g2.sendBuffer();
}

// ============================ ГУЧНІСТЬ ============================
void applyVolume() {
  float x = (float)volume / VOL_STEPS;
  out->SetGain(MAX_GAIN * x * x);
}
void markPrefs() { prefsDirty = true; prefsDirtyAt = millis(); }
void setVolume(int v) {
  if (v < 0) v = 0;
  if (v > VOL_STEPS) v = VOL_STEPS;
  volume = v;
  applyVolume();
  volShownUntil = millis() + 1500;
  markPrefs();
}

// ============================ РАДІО ============================
void stopRadioStream() {
  if (rMp3)  { rMp3->stop(); delete rMp3;  rMp3  = nullptr; }
  if (rBuff) { rBuff->close(); delete rBuff; rBuff = nullptr; }
  if (rFile) { rFile->close(); delete rFile; rFile = nullptr; }
}

void startRadioStream() {
  stopRadioStream();
  showStatus("Радіо", stations[curStation].name);
  rFile = new AudioFileSourceICYStream(stations[curStation].url);
  if (!rFile->isOpen()) {
    Serial.println("Радіо: не вдалося підключитись");
    stopRadioStream();
    radioRetryAt = millis() + 5000;
    return;
  }
  rBuff = new AudioFileSourceBuffer(rFile, RADIO_BUFFER);
  rMp3 = new AudioGeneratorMP3();
  if (!rMp3->begin(rBuff, out)) {
    Serial.println("Радіо: помилка декодера");
    stopRadioStream();
    radioRetryAt = millis() + 5000;
  }
}

int findStation(String q) {
  q.trim();
  q.toLowerCase();                                   // лише ASCII, для кирилиці модель дає номер
  if (q.length() && isDigit(q[0])) {
    int n = q.toInt();
    if (n >= 1 && n <= STATION_COUNT) return n - 1;
  }
  for (int i = 0; i < STATION_COUNT; i++) {
    String nm = String(stations[i].name); nm.toLowerCase();
    String al = String(stations[i].alias);
    if (q.length() && (nm.indexOf(q) >= 0 || al.indexOf(q) >= 0 || q.indexOf(nm) >= 0)) return i;
  }
  return -1;
}

// ============================ HTTPS (Groq) ============================

String readLineBlock(WiFiClientSecure& c, uint32_t timeoutMs) {
  String s;
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (c.available()) {
      char ch = c.read();
      if (ch == '\n') return s;
      if (ch != '\r') s += ch;
      t0 = millis();
    } else if (!c.connected()) {
      break;
    } else {
      delay(5);
    }
  }
  return s;
}

bool readResponseHeaders(WiFiClientSecure& c, Resp& r, uint32_t firstLineMs = 60000) {
  String st = readLineBlock(c, firstLineMs);
  if (!st.startsWith("HTTP/")) return false;
  r.status = st.substring(9, 12).toInt();
  while (true) {
    String h = readLineBlock(c, 10000);
    if (h.length() == 0) break;
    h.toLowerCase();
    if (h.startsWith("transfer-encoding:") && h.indexOf("chunked") >= 0) r.chunked = true;
    else if (h.startsWith("content-length:")) r.len = h.substring(15).toInt();
  }
  return true;
}

bool writeAll(WiFiClientSecure& c, const uint8_t* p, size_t n) {
  int stalls = 0;
  while (n) {
    size_t w = c.write(p, n);
    if (w == 0) {
      if (!c.connected() || ++stalls > 2000) return false;
      delay(2);
      continue;
    }
    stalls = 0; p += w; n -= w;
  }
  return true;
}

bool connectApi(WiFiClientSecure& c) {
  c.setInsecure();
  return c.connect(API_HOST, 443);
}

void sendRequestHead(WiFiClientSecure& c, const char* path, const String& contentType, size_t len) {
  c.printf("POST %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\nContent-Type: %s\r\n"
           "Content-Length: %u\r\nConnection: close\r\n\r\n",
           path, API_HOST, cfgKey.c_str(), contentType.c_str(), (unsigned)len);
}

bool postJson(WiFiClientSecure& c, const char* path, const String& body, Resp& r) {
  if (!connectApi(c)) return false;
  sendRequestHead(c, path, "application/json", body.length());
  if (!writeAll(c, (const uint8_t*)body.c_str(), body.length())) return false;
  return readResponseHeaders(c, r);
}

// Читач тіла відповіді (враховує chunked). Працює і як джерело для MP3-декодера.
class HttpBodySource : public AudioFileSource {
public:
  HttpBodySource(WiFiClientSecure& c, const Resp& r) : c_(c), chunked_(r.chunked), left_(r.len) {}
  uint32_t read(void* data, uint32_t len) override { return readNonBlock(data, len); }
  uint32_t readNonBlock(void* data, uint32_t len) override {
    if (done_) return 0;
    if (chunked_ && chunkLeft_ == 0) {
      if (!c_.available()) { if (!c_.connected()) done_ = true; return 0; }
      String l;
      for (int i = 0; i < 3; i++) {                       // пропускаємо CRLF після попереднього чанка
        l = readLineBlock(c_, 5000);
        l.trim();
        if (l.length()) break;
      }
      chunkLeft_ = strtol(l.c_str(), nullptr, 16);
      if (chunkLeft_ <= 0) { done_ = true; return 0; }
    }
    int avail = c_.available();
    if (avail <= 0) { if (!c_.connected()) done_ = true; return 0; }
    long want = len;
    if (chunked_ && want > chunkLeft_) want = chunkLeft_;
    if (!chunked_ && left_ >= 0 && want > left_) want = left_;
    if (want > avail) want = avail;
    int r = c_.read((uint8_t*)data, want);
    if (r <= 0) return 0;
    if (chunked_) chunkLeft_ -= r;
    else if (left_ >= 0) { left_ -= r; if (left_ == 0) done_ = true; }
    pos_ += r;
    return r;
  }
  bool seek(int32_t, int) override { return false; }
  bool close() override { closed_ = true; done_ = true; return true; }
  bool isOpen() override { return !closed_; }
  uint32_t getSize() override { return 0; }
  uint32_t getPos() override { return pos_; }
  bool finished() const { return done_; }
private:
  WiFiClientSecure& c_;
  bool chunked_;
  long left_;
  long chunkLeft_ = 0;
  bool done_ = false, closed_ = false;
  uint32_t pos_ = 0;
};

String readBodyString(WiFiClientSecure& c, const Resp& r, size_t maxBytes = 12000) {
  HttpBodySource src(c, r);
  String s;
  uint8_t buf[256];
  uint32_t t0 = millis();
  while (!src.finished() && s.length() < maxBytes && millis() - t0 < 30000) {
    uint32_t n = src.readNonBlock(buf, sizeof(buf));
    if (n) { s.concat((const char*)buf, n); t0 = millis(); }
    else delay(5);
  }
  return s;
}

static uint32_t cloudBlockedUntil = 0;      // до цього часу (millis) хмара відмовляє через ліміт

static uint32_t parseWaitMs(const String& t) {   // "14m24s", "1h2m3s", "5.2s", "340ms"
  float total = 0; size_t i = 0;
  while (i < t.length()) {
    String num;
    while (i < t.length() && ((t[i] >= '0' && t[i] <= '9') || t[i] == '.')) num += t[i++];
    if (!num.length() || i >= t.length()) break;
    char u = t[i++];
    float v = num.toFloat();
    if (u == 'h') total += v * 3600000.0f;
    else if (u == 'm') { if (i < t.length() && t[i] == 's') { total += v; i++; } else total += v * 60000.0f; }
    else if (u == 's') total += v * 1000.0f;
  }
  return (uint32_t)total;
}

void reportApiError(WiFiClientSecure& c, const Resp& r, const char* what) {
  String body = readBodyString(c, r, 600);
  Serial.printf("%s: HTTP %d %s\n", what, r.status, body.c_str());
  String d = String(what) + " HTTP " + String(r.status);
  int mi = body.indexOf("\"message\"");                    // показуємо причину від сервера
  if (mi < 0) mi = body.indexOf("\"error\"");
  String msg = body;
  if (mi >= 0) { msg = body.substring(mi + 9); msg.replace("\"", ""); msg.replace(":", " "); }
  msg.trim();
  int ta = msg.indexOf("try again in");                   // для лімітів: скільки чекати
  if (ta >= 0) {
    String tail = msg.substring(ta + 13);
    int dot = tail.indexOf(' '); if (dot > 0) tail = tail.substring(0, dot);
    int pr = msg.indexOf(" per ");
    String kind = (pr >= 0) ? msg.substring(pr + 5, min((int)msg.length(), pr + 15)) : String("");
    msg = "Зачекайте " + tail + " (" + kind + ")";
    uint32_t w = parseWaitMs(tail);
    if (r.status == 429 && w > 0) cloudBlockedUntil = millis() + w + 5000;
  }
  if (msg.length() > 70) msg = msg.substring(0, 70);
  showStatus("Помилка API", d + " " + msg);
  delay(7000);
}

// ============================ МІКРОФОН ============================
void micStart() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  cfg.sample_rate = REC_RATE;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = (i2s_comm_format_t)I2S_COMM_FORMAT_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;
  i2s_driver_install(I2S_NUM_1, &cfg, 0, NULL);

  i2s_pin_config_t pins = {};
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 4
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
#endif
  pins.bck_io_num = PIN_MIC_SCK;
  pins.ws_io_num = PIN_MIC_WS;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = PIN_MIC_SD;
  i2s_set_pin(I2S_NUM_1, &pins);
}

void micStop() { i2s_driver_uninstall(I2S_NUM_1); }

// Один відлік мікрофона: прибираємо постійну складову (DC-зсув INMP441) повільним фільтром
static float micDc = 0;
static bool  micDcInit = false;
static inline int16_t micSample(int32_t rawv) {
  float x = (float)(rawv >> MIC_SHIFT);
  if (!micDcInit) { micDc = x; micDcInit = true; }
  micDc += (x - micDc) * 0.002f;
  float y = x - micDc;
  if (y > 32767.0f) y = 32767.0f;
  if (y < -32768.0f) y = -32768.0f;
  return (int16_t)y;
}

// Записує у PSRAM, поки натиснута TALK. Повертає true, якщо запис достатньо довгий.
bool recordWhileHeld() {
  recLen = 0;
  static int32_t raw[512];
  int reads = 0;
  uint32_t t0 = millis(), lastUi = 0;
  micStart();
  while (digitalRead(PIN_TALK) == LOW && recLen + 1024 <= MAX_REC_BYTES) {
    size_t br = 0;
    i2s_read(I2S_NUM_1, raw, sizeof(raw), &br, 100 / portTICK_PERIOD_MS);
    if (++reads <= 3) continue;                       // відкидаємо стартовий шум і клацання кнопки
    int n = br / 4;
    int peak = 0;
    int16_t* dst = (int16_t*)(recBuf + recLen);
    for (int i = 0; i < n; i++) {
      int32_t v = micSample(raw[i]);
      dst[i] = (int16_t)v;
      int a = v < 0 ? -v : v;
      if (a > peak) peak = a;
    }
    recLen += (size_t)n * 2;
    if (millis() - lastUi > 150) {
      lastUi = millis();
      drawFace(FACE_LISTEN, "Слухаю...", false, peak);
    }
  }
  micStop();
  bool ok = (recLen >= (size_t)REC_RATE * 2 * MIN_REC_MS / 1000);
  Serial.printf("Записано %u байт\n", (unsigned)recLen);
  return ok;
}

// ============================ STT ============================
void makeWavHeader(uint8_t* h, uint32_t pcmBytes, uint32_t rate) {
  uint32_t byteRate = rate * 2, chunk = 36 + pcmBytes;
  memcpy(h, "RIFF", 4);  memcpy(h + 4, &chunk, 4);  memcpy(h + 8, "WAVEfmt ", 8);
  uint32_t fmtLen = 16; memcpy(h + 16, &fmtLen, 4);
  uint16_t fmt = 1, ch = 1, align = 2, bits = 16;
  memcpy(h + 20, &fmt, 2); memcpy(h + 22, &ch, 2);
  memcpy(h + 24, &rate, 4); memcpy(h + 28, &byteRate, 4);
  memcpy(h + 32, &align, 2); memcpy(h + 34, &bits, 2);
  memcpy(h + 36, "data", 4); memcpy(h + 40, &pcmBytes, 4);
}

String transcribeOnce(const char* model, bool last, int& status) {
  status = 0;
  size_t pcmBytes = recLen;
  if (!recBuf || pcmBytes == 0) return "";

  String boundary = "----ESP32VoiceBoundary7MA4YWxkTrZu0gW";
  String pre = String("--") + boundary + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n" + model + "\r\n";
  if (strlen(STT_LANGUAGE)) {
    pre += String("--") + boundary + "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\n" + STT_LANGUAGE + "\r\n";
  }
  pre += String("--") + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"rec.wav\"\r\n"
         "Content-Type: audio/wav\r\n\r\n";
  String post = String("\r\n--") + boundary + "--\r\n";
  uint8_t wav[44];
  makeWavHeader(wav, pcmBytes, REC_RATE);
  size_t total = pre.length() + 44 + pcmBytes + post.length();

  WiFiClientSecure c;
  if (!connectApi(c)) { Serial.println("STT: немає з'єднання"); return ""; }
  sendRequestHead(c, "/openai/v1/audio/transcriptions", "multipart/form-data; boundary=" + boundary, total);
  bool ok = writeAll(c, (const uint8_t*)pre.c_str(), pre.length()) && writeAll(c, wav, 44);
  if (ok) ok = writeAll(c, recBuf, pcmBytes);
  if (ok) ok = writeAll(c, (const uint8_t*)post.c_str(), post.length());
  if (!ok) { Serial.println("STT: помилка відправки"); return ""; }

  Resp r;
  if (!readResponseHeaders(c, r)) return "";
  status = r.status;
  if (r.status != 200) { if (last || r.status != 429) reportApiError(c, r, "STT"); return ""; }
  String body = readBodyString(c, r);
  JsonDocument doc;
  if (deserializeJson(doc, body)) return "";
  String text = doc["text"] | "";
  text.trim();
  Serial.printf("Ви: %s\n", text.c_str());
  return text;
}

// Розпізнавання з запасною моделлю, якщо основну обмежено (429)
String transcribe() {
  int st = 0;
  String t = transcribeOnce(STT_MODEL, false, st);
  if (st == 429) {
    Serial.println("STT: ліміт основної моделі, пробую турбо");
    t = transcribeOnce(STT_MODEL2, true, st);
  }
  return t;
}

// ============================ CHAT ============================

String systemPrompt() {
  String s = "Ти голосовий помічник у маленькому пристрої з динаміком. Відповідай мовою користувача, "
             "дуже коротко (одне-два речення), простими словами, без списків, емодзі та markdown. "
             "Ти можеш вмикати й вимикати інтернет-радіо та змінювати гучність, використовуючи інструменти. "
             "Станції радіо: ";
  for (int i = 0; i < STATION_COUNT; i++) {
    if (i) s += ", ";
    s += String(i + 1) + "=" + stations[i].name;
  }
  s += ". Поточна гучність: " + String(volume) + " з " + String(VOL_STEPS) + ". Радіо зараз ";
  if (radioWanted) s += String("увімкнено (") + stations[curStation].name + ").";
  else s += "вимкнено.";
  return s;
}

ChatResult chat(const String& userText) {
  ChatResult res;
  JsonDocument req;
  req["model"] = CHAT_MODEL;
  req["max_tokens"] = 600;
  req["reasoning_effort"] = "low";
  JsonArray msgs = req["messages"].to<JsonArray>();
  JsonObject sys = msgs.add<JsonObject>();
  sys["role"] = "system"; sys["content"] = systemPrompt();
  for (auto& t : hist) {
    JsonObject m = msgs.add<JsonObject>();
    m["role"] = t.role; m["content"] = t.text;
  }
  JsonObject um = msgs.add<JsonObject>();
  um["role"] = "user"; um["content"] = userText;
  JsonDocument tools;
  deserializeJson(tools, TOOLS_JSON);
  req["tools"] = tools;
  String body;
  serializeJson(req, body);

  WiFiClientSecure c;
  Resp r;
  if (!postJson(c, "/openai/v1/chat/completions", body, r)) { Serial.println("Chat: немає з'єднання"); return res; }
  if (r.status != 200) { reportApiError(c, r, "Chat"); return res; }
  String rb = readBodyString(c, r);
  JsonDocument doc;
  if (deserializeJson(doc, rb)) { Serial.println("Chat: помилка JSON"); return res; }

  JsonObject m = doc["choices"][0]["message"];
  res.content = m["content"] | "";
  JsonArray tc = m["tool_calls"];
  if (!tc.isNull() && tc.size() > 0) {
    res.tool = tc[0]["function"]["name"] | "";
    const char* args = tc[0]["function"]["arguments"] | "{}";
    JsonDocument a;
    deserializeJson(a, args);
    if (a["station"].is<const char*>()) res.arg = a["station"].as<String>();
    else if (a["station"].is<int>())    res.arg = String(a["station"].as<int>());
    else if (a["level"].is<int>())      res.arg = String(a["level"].as<int>());
  }
  res.ok = true;
  Serial.printf("Помічник: %s [tool=%s arg=%s]\n", res.content.c_str(), res.tool.c_str(), res.arg.c_str());
  return res;
}

void pushHistory(const String& user, const String& assistant) {
  hist.push_back({"user", user});
  hist.push_back({"assistant", assistant});
  while (hist.size() > HIST_MAX) hist.erase(hist.begin());
}

// ============================ TTS (Google Translate, безкоштовно) ============================
static String urlEncode(const String& in) {
  String o;
  char buf[4];
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t ch = (uint8_t)in[i];
    if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
        ch == '-' || ch == '_' || ch == '.' || ch == '~') o += (char)ch;
    else { snprintf(buf, sizeof(buf), "%%%02X", ch); o += buf; }
  }
  return o;
}

// Короткий звуковий сигнал (перевірка динаміка і підтвердження)
void beep(int hz, int ms) {
  if (!out) return;
  const int rate = 22050;
  out->SetRate(rate);
  if (!out->begin()) return;
  int total = rate * ms / 1000;
  for (int i = 0; i < total; i++) {
    float ph = 2.0f * 3.14159265f * hz * i / rate;
    int16_t v = (int16_t)(sinf(ph) * 12000.0f);
    int16_t smp[2] = { v, v };
    uint32_t t0 = millis();
    while (!out->ConsumeSample(smp) && millis() - t0 < 200) delay(1);
  }
  delay(60);
  out->stop();
}

// Озвучка одного короткого шматка (до ~180 символів)
bool speakChunk(const String& chunk) {
  WiFiClientSecure c;
  c.setInsecure();
  c.setHandshakeTimeout(10);
  c.setTimeout(10);
  uint32_t t0 = millis();
  Serial.printf("TTS: з'єднання з translate.google.com...\n");
  if (!c.connect("translate.google.com", 443)) { Serial.println("TTS: немає з'єднання"); return false; }
  Serial.printf("TTS: з'єднано за %u мс\n", (unsigned)(millis() - t0));
  c.printf("GET /translate_tts?ie=UTF-8&client=tw-ob&tl=%s&q=%s HTTP/1.1\r\n"
           "Host: translate.google.com\r\n"
           "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\n"
           "Accept: */*\r\nConnection: close\r\n\r\n",
           TTS_LANG, urlEncode(chunk).c_str());
  Resp r;
  if (!readResponseHeaders(c, r, 10000)) { Serial.println("TTS: немає відповіді"); return false; }
  Serial.printf("TTS: HTTP %d, chunked=%d, len=%ld\n", r.status, (int)r.chunked, r.len);
  if (r.status != 200) { reportApiError(c, r, "TTS"); return false; }

  HttpBodySource src(c, r);
  AudioFileSourceBuffer *b = new AudioFileSourceBuffer(&src, TTS_BUFFER);
  AudioGeneratorMP3 *gen = new AudioGeneratorMP3();
  bool played = false;
  if (gen->begin(b, out)) {
    uint32_t tp = millis();
    while (gen->isRunning() && millis() - tp < 30000) {
      if (!gen->loop()) break;
      speakFaceTick();
      played = true;
      if (src.finished() && b->getFillLevel() == 0) break;     // усе відтворено
    }
    delay(150);                                                // дати DMA дограти хвіст
  } else {
    Serial.println("TTS: не вдалося запустити MP3-декодер");
  }
  Serial.printf("TTS: готово, відтворено=%d\n", (int)played);
  gen->stop();
  delete gen;
  b->close();
  delete b;
  return played;
}

void speak(const String& text) {
  if (!text.length()) return;
  drawFace(FACE_SPEAK, "Говорю");

  const size_t MAXC = 170;
  bool failed = false;
  String rest = text;
  rest.trim();
  while (rest.length()) {
    String chunk;
    if (rest.length() <= MAXC) {
      chunk = rest; rest = "";
    } else {
      int cut = -1;
      for (int i = (int)MAXC; i > 40; i--) {                   // шукаємо кінець речення
        char ch = rest[i];
        if (ch == '.' || ch == '!' || ch == '?') { cut = i + 1; break; }
      }
      if (cut < 0) for (int i = (int)MAXC; i > 40; i--) {       // або кому/пробіл
        char ch = rest[i];
        if (ch == ',' || ch == ';' || ch == ' ') { cut = i + 1; break; }
      }
      if (cut < 0) {                                           // жорстка межа, не ламаючи UTF-8
        cut = MAXC;
        while (cut > 1 && ((uint8_t)rest[cut] & 0xC0) == 0x80) cut--;
      }
      chunk = rest.substring(0, cut);
      rest = rest.substring(cut);
    }
    chunk.trim(); rest.trim();
    if (chunk.length() && !speakChunk(chunk)) { failed = true; break; }
  }
  if (failed) {                                            // озвучка недоступна - показуємо текст
    showStatus("Відповідь", text);
    delay(5000);
  }
}

// ============================ ДІАЛОГ ============================
// Виконує команду (текст уже розпізнано): чат -> інструменти -> озвучка
void processCommand(const String& userText, bool& resumeRadio) {
  drawFace(FACE_THINK, "Думаю...");
  ChatResult cr = chat(userText);
  if (!cr.ok) {
    speak("Вибачте, сталася помилка зв'язку.");
    return;
  }
  String say = cr.content;
  if (cr.tool == "play_radio") {
    int idx = findStation(cr.arg);
    if (idx < 0) idx = curStation;
    curStation = idx; radioWanted = true; resumeRadio = true; markPrefs();
    if (!say.length()) say = String("Вмикаю ") + stations[idx].name;
  } else if (cr.tool == "stop_radio") {
    radioWanted = false; resumeRadio = false;
    if (!say.length()) say = "Радіо вимкнено";
  } else if (cr.tool == "set_volume") {
    setVolume(cr.arg.toInt());
    if (!say.length()) say = String("Гучність ") + volume;
  }
  pushHistory(userText, say);
  speak(say);
}

// ---------- Голосове звертання (без кнопки) ----------
static bool wakeMicOn = false;
static float noiseFloor = 150;
static uint32_t wakeCooldownUntil = 0, lastWakeStt = 0, lastVadLog = 0;

// Нижній регістр для латиниці й кирилиці (UTF-8); довжина в байтах не змінюється
static String utf8Lower(const String& in) {
  String o;
  o.reserve(in.length());
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = (uint8_t)in[i];
    if (c >= 'A' && c <= 'Z') { o += (char)(c + 32); continue; }
    if (c == 0xD0 && i + 1 < in.length()) {
      uint8_t d = (uint8_t)in[i + 1];
      if (d >= 0x90 && d <= 0x9F) { o += (char)0xD0; o += (char)(d + 0x20); i++; continue; }
      if (d >= 0xA0 && d <= 0xAF) { o += (char)0xD1; o += (char)(d - 0x20); i++; continue; }
      if (d == 0x81) { o += (char)0xD1; o += (char)0x91; i++; continue; }
      if (d == 0x84) { o += (char)0xD1; o += (char)0x94; i++; continue; }
      if (d == 0x86) { o += (char)0xD1; o += (char)0x96; i++; continue; }
      if (d == 0x87) { o += (char)0xD1; o += (char)0x97; i++; continue; }
    }
    if (c == 0xD2 && i + 1 < in.length() && (uint8_t)in[i + 1] == 0x90) { o += (char)0xD2; o += (char)0x91; i++; continue; }
    o += (char)c;
  }
  return o;
}

// true, якщо хмара ще на паузі через ліміт: показуємо скільки чекати і нічого не відправляємо
static bool cloudBlocked() {
  if ((int32_t)(cloudBlockedUntil - millis()) <= 0) return false;
  int mins = (int)((cloudBlockedUntil - millis()) / 60000) + 1;
  showStatus("Ліміт Groq", (String("ще ~") + mins + " хв").c_str());
  delay(2500);
  return true;
}

// Слухає мікрофон (вже увімкнений) і записує одну фразу в recBuf. true - фразу записано.
bool vadCapture(uint32_t startTimeoutMs, bool showFace) {
  static int32_t raw[512];
  int16_t tmp[512];
  recLen = 0;
  bool speaking = false;
  uint32_t tStart = millis(), lastLoud = 0, lastUi = 0;
  float maxLevel = 0;
  while (true) {
    if (webSrv) webSrv->handleClient();                     // веб-сторінка лишається доступною
    if (talkArmed && digitalRead(PIN_TALK) == LOW) return false;   // кнопка BOOT перериває прослуховування
    size_t br = 0;
    i2s_read(I2S_NUM_1, raw, sizeof(raw), &br, 100 / portTICK_PERIOD_MS);
    int n = br / 4;
    uint32_t now = millis();
    if (n <= 0) {
      if (!speaking && now - tStart > startTimeoutMs) return false;
      continue;
    }
    long sum = 0;
    for (int i = 0; i < n; i++) {
      int32_t v = micSample(raw[i]);
      tmp[i] = (int16_t)v;
      sum += v < 0 ? -v : v;
    }
    float level = (float)sum / n;
    if (level > maxLevel) maxLevel = level;
    float startThr = noiseFloor * 3.0f;
    if (startThr < WAKE_MIN_LEVEL) startThr = WAKE_MIN_LEVEL;
    float keepThr = noiseFloor * 2.5f;
    if (keepThr < WAKE_MIN_LEVEL * 0.6f) keepThr = WAKE_MIN_LEVEL * 0.6f;
    if (!speaking) {
      if (level < noiseFloor) noiseFloor = noiseFloor * 0.85f + level * 0.15f;      // тихішає - швидко слідуємо
      else if (level < noiseFloor * 1.6f + 60) noiseFloor = noiseFloor * 0.995f + level * 0.005f; // росте повільно
      if (noiseFloor < 40) noiseFloor = 40;
      if (noiseFloor > 2400) noiseFloor = 2400;
      if (now - lastVadLog > 5000) {
        lastVadLog = now;
        Serial.printf("VAD: шум=%.0f, макс=%.0f, поріг=%.0f\n", noiseFloor, maxLevel, startThr);
        maxLevel = 0;
      }
      if (level > startThr) { speaking = true; lastLoud = now; }
      else if (now - tStart > startTimeoutMs) return false;
    }
    if (speaking) {
      if (recLen + (size_t)n * 2 <= MAX_REC_BYTES) { memcpy(recBuf + recLen, tmp, (size_t)n * 2); recLen += (size_t)n * 2; }
      if (level > keepThr) lastLoud = now;
      if (showFace && now - lastUi > 150) { lastUi = now; drawFace(FACE_LISTEN, "Слухаю...", false, (int)(level * 4)); }
      if (now - lastLoud > 800 || recLen + 1024 > MAX_REC_BYTES) break;
    }
  }
  return recLen >= (size_t)REC_RATE * 2 * 900 / 1000;         // мінімум 0,9 с
}

// ---------- Локальне слово-активатор "Привіт, Робот" (без хмари) ----------
// Плата вчиться слову від вашого голосу: 3 записи -> "відбитки" (MFCC). Далі кожну фразу
// порівнюємо з відбитками методом DTW. У хмару йде лише команда після слова-активатора.
static const int WK_FFT = 512, WK_HOP = 256, WK_MEL = 24, WK_NC = 12, WK_MAXF = 140, WK_TPL_MAX = 3;
static const float WK_SENS_MUL[5] = { 0.8f, 0.9f, 1.0f, 1.15f, 1.3f };
static float *wkWin = nullptr, *wkCos = nullptr, *wkSin = nullptr, *wkMelW = nullptr, *wkDct = nullptr;
static float *wkUtt = nullptr, *wkUttN = nullptr;
static int   wkMelLo[WK_MEL], wkMelHi[WK_MEL];
static float *wkTpl[WK_TPL_MAX] = { nullptr, nullptr, nullptr };
static int   wkTplLen[WK_TPL_MAX] = { 0, 0, 0 };
static float wkThr = 0, wkLastDist = -1;
static int   wkSens = 2;

static void wkInit() {
  const int NB = WK_FFT / 2 + 1;
  wkWin  = (float*)ps_malloc(sizeof(float) * WK_FFT);
  wkCos  = (float*)ps_malloc(sizeof(float) * WK_FFT / 2);
  wkSin  = (float*)ps_malloc(sizeof(float) * WK_FFT / 2);
  wkMelW = (float*)ps_malloc(sizeof(float) * WK_MEL * NB);
  wkDct  = (float*)ps_malloc(sizeof(float) * WK_NC * WK_MEL);
  wkUtt  = (float*)ps_malloc(sizeof(float) * WK_MAXF * WK_NC);
  wkUttN = (float*)ps_malloc(sizeof(float) * WK_MAXF * WK_NC);
  if (!wkWin || !wkCos || !wkSin || !wkMelW || !wkDct || !wkUtt || !wkUttN) return;
  for (int i = 0; i < WK_FFT; i++) wkWin[i] = 0.54f - 0.46f * cosf(2.0f * 3.14159265f * i / (WK_FFT - 1));
  for (int k = 0; k < WK_FFT / 2; k++) { wkCos[k] = cosf(2.0f * 3.14159265f * k / WK_FFT); wkSin[k] = sinf(2.0f * 3.14159265f * k / WK_FFT); }
  float mlo = 2595.0f * log10f(1.0f + 100.0f / 700.0f), mhi = 2595.0f * log10f(1.0f + 7600.0f / 700.0f);
  float edge[WK_MEL + 2];
  for (int m = 0; m < WK_MEL + 2; m++) {
    float mel = mlo + (mhi - mlo) * m / (WK_MEL + 1);
    edge[m] = 700.0f * (powf(10.0f, mel / 2595.0f) - 1.0f);
  }
  for (int m = 0; m < WK_MEL; m++) {
    float lo = edge[m], ce = edge[m + 1], hi = edge[m + 2];
    wkMelLo[m] = NB; wkMelHi[m] = 0;
    for (int k = 0; k < NB; k++) {
      float f = (float)k * REC_RATE / WK_FFT, w = 0;
      if (f > lo && f < ce) w = (f - lo) / (ce - lo);
      else if (f >= ce && f < hi) w = (hi - f) / (hi - ce);
      wkMelW[m * NB + k] = w;
      if (w > 0) { if (k < wkMelLo[m]) wkMelLo[m] = k; if (k > wkMelHi[m]) wkMelHi[m] = k; }
    }
    if (wkMelLo[m] > wkMelHi[m]) { wkMelLo[m] = 0; wkMelHi[m] = 0; }
  }
  for (int c = 0; c < WK_NC; c++)
    for (int m = 0; m < WK_MEL; m++) wkDct[c * WK_MEL + m] = cosf(3.14159265f * (c + 1) * (m + 0.5f) / WK_MEL);
}

static void wkFFT(float* re, float* im) {
  const int N = WK_FFT;
  for (int i = 1, j = 0; i < N; i++) {
    int bit = N >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) { float t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
  }
  for (int len = 2; len <= N; len <<= 1) {
    int step = N / len;
    for (int i = 0; i < N; i += len) {
      for (int k = 0; k < len / 2; k++) {
        float wr = wkCos[k * step], wi = -wkSin[k * step];
        int a = i + k, b = i + k + len / 2;
        float xr = re[b] * wr - im[b] * wi;
        float xi = re[b] * wi + im[b] * wr;
        re[b] = re[a] - xr; im[b] = im[a] - xi;
        re[a] += xr; im[a] += xi;
      }
    }
  }
}

// MFCC-ознаки: out[T*WK_NC], eng[T] - лог-енергія кадру. Повертає кількість кадрів.
static int wkFeatures(const int16_t* pcm, int n, float* out, float* eng, int maxF) {
  static float re[WK_FFT], im[WK_FFT];
  const int NB = WK_FFT / 2 + 1;
  int T = 0;
  for (int s = 0; s + WK_FFT <= n && T < maxF; s += WK_HOP) {
    float e = 0;
    for (int i = 0; i < WK_FFT; i++) {
      float x = pcm[s + i];
      float prev = (s + i > 0) ? (float)pcm[s + i - 1] : 0.0f;
      re[i] = (x - 0.97f * prev) * wkWin[i];
      im[i] = 0;
      e += x * x;
    }
    eng[T] = logf(e / WK_FFT + 1.0f);
    wkFFT(re, im);
    float mel[WK_MEL];
    for (int m = 0; m < WK_MEL; m++) {
      const float* w = wkMelW + m * NB;
      float acc = 0;
      for (int k = wkMelLo[m]; k <= wkMelHi[m]; k++) acc += w[k] * (re[k] * re[k] + im[k] * im[k]);
      mel[m] = logf(acc + 1.0f);
    }
    for (int c = 0; c < WK_NC; c++) {
      float a = 0;
      const float* d = wkDct + c * WK_MEL;
      for (int m = 0; m < WK_MEL; m++) a += d[m] * mel[m];
      out[T * WK_NC + c] = a;
    }
    T++;
  }
  return T;
}

// Віднімаємо середнє по перших cnt кадрах (прибирає вплив мікрофона й гучності)
static void wkCmn(float* f, int T, int cnt) {
  if (cnt > T) cnt = T;
  if (cnt < 1) return;
  for (int c = 0; c < WK_NC; c++) {
    float m = 0;
    for (int t = 0; t < cnt; t++) m += f[t * WK_NC + c];
    m /= cnt;
    for (int t = 0; t < T; t++) f[t * WK_NC + c] -= m;
  }
}

// DTW з вільним кінцем: шаблон tpl (Nt кадрів) проти початку фрази utt (Nu кадрів).
// Повертає мінімальну нормовану відстань; endFrame - кадр фрази, де закінчується слово.
static float wkDtw(const float* tpl, int Nt, const float* utt, int Nu, int& endFrame) {
  static float prevRow[WK_MAXF], curRow[WK_MAXF];
  const float INF = 1e30f;
  float best = INF;
  endFrame = -1;
  for (int i = 0; i < Nt; i++) {
    for (int j = 0; j < Nu; j++) {
      if (j > 2 * i + 12 || i > 2 * j + 12) { curRow[j] = INF; continue; }
      float d = 0;
      for (int c = 0; c < WK_NC; c++) { float x = tpl[i * WK_NC + c] - utt[j * WK_NC + c]; d += x * x; }
      d = sqrtf(d);
      float m;
      if (i == 0 && j == 0) m = 2.0f * d;
      else {
        float c1 = (i > 0 && j > 0) ? prevRow[j - 1] + 2.0f * d : INF;
        float c2 = (i > 0) ? prevRow[j] + d : INF;
        float c3 = (j > 0) ? curRow[j - 1] + d : INF;
        m = c1; if (c2 < m) m = c2; if (c3 < m) m = c3;
        if (m > 1e29f) m = INF;
      }
      curRow[j] = m;
      if (i == Nt - 1 && m < INF) {
        float nd = m / (float)(Nt + j + 1);
        if (nd < best) { best = nd; endFrame = j; }
      }
    }
    memcpy(prevRow, curRow, sizeof(float) * Nu);
  }
  return best;
}

static void wkSave() {
  for (int k = 0; k < WK_TPL_MAX; k++) {
    if (!wkTpl[k]) return;
    int cnt = wkTplLen[k] * WK_NC;
    int16_t* q = (int16_t*)malloc(cnt * 2);
    if (!q) return;
    for (int i = 0; i < cnt; i++) {
      float v = wkTpl[k][i] * 256.0f;
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      q[i] = (int16_t)v;
    }
    char key[8]; snprintf(key, sizeof(key), "wk%d", k);
    prefs.putBytes(key, q, cnt * 2);
    free(q);
  }
  prefs.putFloat("wthr", wkThr);
  prefs.putUChar("wsens", (uint8_t)wkSens);
}

static void wkLoad() {
  wkTplCount = 0;
  wkThr = prefs.getFloat("wthr", 0);
  wkSens = prefs.getUChar("wsens", 2);
  if (wkSens < 0 || wkSens > 4) wkSens = 2;
  for (int k = 0; k < WK_TPL_MAX; k++) {
    char key[8]; snprintf(key, sizeof(key), "wk%d", k);
    size_t bytes = prefs.getBytesLength(key);
    if (bytes == 0 || bytes % (WK_NC * 2) != 0) return;
    int L = (int)(bytes / (WK_NC * 2));
    if (L > WK_MAXF) return;
    int16_t* q = (int16_t*)malloc(bytes);
    if (!q) return;
    prefs.getBytes(key, q, bytes);
    float* f = (float*)ps_malloc(sizeof(float) * L * WK_NC);
    if (!f) { free(q); return; }
    for (int i = 0; i < L * WK_NC; i++) f[i] = q[i] / 256.0f;
    free(q);
    if (wkTpl[k]) free(wkTpl[k]);
    wkTpl[k] = f; wkTplLen[k] = L;
  }
  if (wkThr > 0) wkTplCount = WK_TPL_MAX;
}

// Робить відбиток слова з останнього запису (recBuf) і кладе в комірку idx
static bool wkMakeTemplate(int idx) {
  int n = (int)(recLen / 2);
  int maxSamples = WK_FFT + WK_HOP * (WK_MAXF - 1);
  if (n > maxSamples) n = maxSamples;
  float eng[WK_MAXF];
  int T = wkFeatures((const int16_t*)recBuf, n, wkUtt, eng, WK_MAXF);
  if (T < 20) return false;
  float mx = -1e9f;
  for (int t = 0; t < T; t++) if (eng[t] > mx) mx = eng[t];
  int end = T - 1;
  while (end > 10 && eng[end] < mx - 3.5f) end--;       // обрізаємо тишу в кінці
  int len = end + 1;
  if (len < 20) return false;
  wkCmn(wkUtt, len, len);
  float* f = (float*)ps_malloc(sizeof(float) * len * WK_NC);
  if (!f) return false;
  memcpy(f, wkUtt, sizeof(float) * len * WK_NC);
  if (wkTpl[idx]) free(wkTpl[idx]);
  wkTpl[idx] = f; wkTplLen[idx] = len;
  return true;
}

static void learnWordInner() {
  stopRadioStream();
  if (wakeMicOn) { micStop(); wakeMicOn = false; }
  wkTplCount = 0;
  int got = 0, tries = 0;
  while (got < WK_TPL_MAX && tries < 9) {
    tries++;
    char l2[64];
    snprintf(l2, sizeof(l2), "Скажіть: Привіт, Робот (%d/%d)", got + 1, WK_TPL_MAX);
    showStatus("Навчання слова", l2);
    delay(700);
    beep(880, 120);
    micStart(); wakeMicOn = true;
    bool ok = vadCapture(7000, true);
    micStop(); wakeMicOn = false;
    if (!ok) { showStatus("Навчання слова", "Не почув, ще раз"); delay(1200); continue; }
    if (!wkMakeTemplate(got)) { showStatus("Навчання слова", "Надто коротко, ще раз"); delay(1200); continue; }
    got++;
    showStatus("Навчання слова", "Добре!");
    delay(700);
  }
  if (got < WK_TPL_MAX) {
    showStatus("Навчання слова", "Не вийшло. Спробуйте ще раз");
    delay(2500);
    wkLoad();
    return;
  }
  float sum = 0, mx = 0; int cnt = 0;
  for (int a = 0; a < WK_TPL_MAX; a++)
    for (int b = 0; b < WK_TPL_MAX; b++) if (a != b) {
      int e;
      float d = wkDtw(wkTpl[a], wkTplLen[a], wkTpl[b], wkTplLen[b], e);
      if (d < 1e29f) { sum += d; if (d > mx) mx = d; cnt++; }
    }
  float avg = cnt ? sum / cnt : 10.0f;
  float t1 = avg * 1.5f, t2 = mx * 1.2f;
  wkThr = (t1 > t2) ? t1 : t2;
  Serial.printf("Навчання: середня=%.2f, макс=%.2f, поріг=%.2f\n", avg, mx, wkThr);
  wkTplCount = WK_TPL_MAX;
  wkSave();
  wakeOn = true;
  prefs.putBool("wake", true);
  showStatus("Готово", "Слово запам'ятав");
  beep(660, 120); beep(880, 160);
  delay(1500);
}

void learnWord() {
  wkLearning = true;
  learnWordInner();
  wkLearning = false;
}

// Тест мікрофона: 25 с показує на екрані живі рівні (AC - сигнал, DC - зсув, raw - сирий відлік)
void micTest() {
  stopRadioStream();
  if (wakeMicOn) { micStop(); wakeMicOn = false; }
  micStart();
  static int32_t raw[512];
  uint32_t t0 = millis(), lastUi = 0;
  float dc = 0; bool init = false;
  float acc = 0; int cnt = 0; int pk = 0;
  int32_t lastRaw = 0;
  while (millis() - t0 < 25000) {
    if (webSrv) webSrv->handleClient();
    size_t br = 0;
    i2s_read(I2S_NUM_1, raw, sizeof(raw), &br, 100 / portTICK_PERIOD_MS);
    int n = (int)(br / 4);
    for (int i = 0; i < n; i++) {
      float x = (float)(raw[i] >> MIC_SHIFT);
      if (!init) { dc = x; init = true; }
      dc += (x - dc) * 0.002f;
      float y = x - dc;
      float ay = y < 0 ? -y : y;
      acc += ay; cnt++;
      if ((int)ay > pk) pk = (int)ay;
      lastRaw = raw[i];
    }
    if (millis() - lastUi > 400 && cnt > 0) {
      lastUi = millis();
      char hx[12]; snprintf(hx, sizeof(hx), "%08X", (unsigned)lastRaw);
      String d = String("AC ") + (int)(acc / cnt) + "  пік " + pk + "  DC " + (int)dc + "  raw " + hx;
      showStatus("Тест мікрофона", d);
      acc = 0; cnt = 0; pk = 0;
    }
  }
  micStop();
  showStatus("Тест завершено");
  delay(800);
}

// Найгучніший відрізок запису (середнє |x| за ~60 мс): відсіює шум плати і тишу
static float recLoudness(size_t fromSample) {
  const int16_t* d = (const int16_t*)recBuf;
  size_t total = recLen / 2;
  const size_t W = 960;
  float best = 0;
  for (size_t i = fromSample; i + W <= total; i += W / 2) {
    long sum = 0;
    for (size_t j = 0; j < W; j++) { int v = d[i + j]; sum += v < 0 ? -v : v; }
    float m = (float)sum / W;
    if (m > best) best = m;
  }
  return best;
}

void wakeStep() {
  if (wkTplCount == 0 || !wkUtt) return;
  if (!wakeMicOn) { micStart(); wakeMicOn = true; }
  if (!vadCapture(100, false)) return;
  micStop(); wakeMicOn = false;

  int totalSamples = (int)(recLen / 2);
  int n = totalSamples;
  int maxSamples = WK_FFT + WK_HOP * (WK_MAXF - 1);
  if (n > maxSamples) n = maxSamples;
  float eng[WK_MAXF];
  int T = wkFeatures((const int16_t*)recBuf, n, wkUtt, eng, WK_MAXF);

  float best = 1e30f; int bestEnd = -1;
  for (int k = 0; k < WK_TPL_MAX; k++) {
    int L = wkTplLen[k];
    int Nu = 2 * L + 14;
    if (Nu > T) Nu = T;
    if (Nu < L / 2) continue;
    memcpy(wkUttN, wkUtt, sizeof(float) * Nu * WK_NC);
    wkCmn(wkUttN, Nu, (Nu < L) ? Nu : L);
    int e;
    float d = wkDtw(wkTpl[k], L, wkUttN, Nu, e);
    if (d < best) { best = d; bestEnd = e; }
  }
  float thr = wkThr * WK_SENS_MUL[wkSens];
  wkLastDist = best;
  float phraseLoud = recLoudness(0);
  if (phraseLoud < WAKE_SPEECH_LEVEL) best = 1e30f;          // надто тихо - це шум, а не голос
  Serial.printf("WAKE: відстань=%.2f поріг=%.2f гучність=%.0f\n", best, thr, phraseLoud);
  if (bestEnd < 0 || best > thr) { wakeCooldownUntil = millis() + 300; return; }

  int endSample = (bestEnd + 1) * WK_HOP;
  int remainMs = (totalSamples - endSample) * 1000 / REC_RATE - 800;   // мінус хвіст тиші
  String cmd;
  bool resumeRadio = false;
  if (remainMs >= 500) {                                    // команда сказана одразу після слова
    size_t remain = (size_t)(totalSamples - endSample) * 2;
    memmove(recBuf, recBuf + (size_t)endSample * 2, remain);
    recLen = remain;
    if (recLoudness(0) < WAKE_SPEECH_LEVEL) { wakeCooldownUntil = millis() + 1500; return; }
    if (cloudBlocked()) { wakeCooldownUntil = millis() + 5000; return; }
    drawFace(FACE_THINK, "Розпізнаю...");
    cmd = transcribe();
  } else {                                                  // сказано лише "Привіт, Робот" - чекаємо команду
    beep(880, 120);
    drawFace(FACE_LISTEN, "Слухаю...");
    micStart(); wakeMicOn = true;
    bool ok = vadCapture(6000, true);
    micStop(); wakeMicOn = false;
    if (!ok || recLoudness(0) < WAKE_SPEECH_LEVEL) { wakeCooldownUntil = millis() + 2000; return; }
    if (cloudBlocked()) { wakeCooldownUntil = millis() + 5000; return; }
    drawFace(FACE_THINK, "Розпізнаю...");
    cmd = transcribe();
  }
  if (!cmd.length()) { wakeCooldownUntil = millis() + 3000; return; }
  Serial.printf("Команда: '%s'\n", cmd.c_str());
  processCommand(cmd, resumeRadio);
  if (resumeRadio && radioWanted) startRadioStream();
  wakeCooldownUntil = millis() + 1500;
}

void handleTalk() {
  if (wakeMicOn) { micStop(); wakeMicOn = false; }
  bool resumeRadio = radioWanted;
  stopRadioStream();                       // звільняємо пам'ять і I2S-вихід

  if (WiFi.status() != WL_CONNECTED) {
    drawFace(FACE_SAD, "Немає Wi-Fi");
    delay(1500);
  } else if (cloudBlocked()) {
    // ліміт хмари: пауза
  } else if (!recordWhileHeld()) {
    drawFace(FACE_SAD, "Надто коротко");
    delay(1200);
  } else {
    drawFace(FACE_THINK, "Розпізнаю...");
    String userText = transcribe();
    if (userText.length() == 0) speak("Не розчув, повторіть, будь ласка.");
    else processCommand(userText, resumeRadio);
  }
  uint32_t tw = millis();
  while (digitalRead(PIN_TALK) == LOW && millis() - tw < 4000) delay(10);   // чекаємо відпускання кнопки
  if (digitalRead(PIN_TALK) == LOW) {                                       // кнопка "залипла" (замкнений GPIO 0)
    talkArmed = false;
    Serial.println("УВАГА: GPIO 0 (BOOT) постійно в стані LOW - перевірте дроти/кнопку");
  }
  if (resumeRadio && radioWanted) startRadioStream();
  wakeCooldownUntil = millis() + 1500;
}

// ============================ SETUP / LOOP ============================
// ============================ ПОРТАЛ НАЛАШТУВАНЬ ============================
static String htmlEscape(const String& in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;"; else if (c == '"') o += "&quot;"; else o += c;
  }
  return o;
}

void runConfigPortal() {
  WebServer server(80);
  DNSServer dns;
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_NAME, AP_PASS);
  delay(300);
  dns.start(53, "*", WiFi.softAPIP());

  server.on("/save", HTTP_POST, [&]() {
    String ssid = server.arg("ssid"), pass = server.arg("pass"), key = server.arg("key"), repo = server.arg("repo");
    ssid.trim(); key.trim(); repo.trim();
    if (ssid.length() == 0) { server.send(200, "text/html; charset=utf-8", "<meta name=viewport content='width=device-width'><p>Вкажіть назву Wi-Fi.</p><a href='/'>Назад</a>"); return; }
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    prefs.putString("repo", repo);
    if (key.length()) prefs.putString("okey", key);          // порожнє поле = залишити старий ключ
    server.send(200, "text/html; charset=utf-8", "<meta name=viewport content='width=device-width'><h3>Збережено</h3><p>Плата перезапускається...</p>");
    delay(1500);
    ESP.restart();
  });
  auto page = [&]() {
    String h = "<!DOCTYPE html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<title>Voice setup</title><style>body{font-family:sans-serif;max-width:420px;margin:20px auto;padding:0 12px}"
               "input{width:100%;padding:10px;margin:6px 0 14px;box-sizing:border-box;font-size:16px}"
               "button{padding:12px 20px;font-size:16px}</style><h2>Голосовий помічник</h2>"
               "<form method=POST action=/save>"
               "<label>Назва Wi-Fi (SSID)</label><input name=ssid value=\"" + htmlEscape(cfgSsid) + "\">"
               "<label>Пароль Wi-Fi</label><input name=pass type=password>"
               "<label>Ключ Groq (gsk_...)</label><input name=key type=password placeholder=\"" +
               String(cfgKey.length() ? "збережено - залиште порожнім, щоб не змінювати" : "gsk_...") + "\">"
               "<label>GitHub-репозиторій для оновлень (власник/назва, необов'язково)</label><input name=repo value=\"" + htmlEscape(cfgRepo) + "\" placeholder=\"user/voice-assistant\">"
               "<button>Зберегти</button></form>";
    server.send(200, "text/html; charset=utf-8", h);
  };
  server.on("/", HTTP_GET, page);
  server.onNotFound(page);                                  // captive portal: будь-яка адреса відкриває форму
  server.begin();

  showStatus("Налаштування", String("Wi-Fi: ") + AP_NAME + "\nпароль " + AP_PASS + "\nhttp://192.168.4.1");
  uint32_t t0 = millis();
  while (millis() - t0 < 600000) {                          // 10 хв, далі перезапуск
    dns.processNextRequest();
    server.handleClient();
    delay(2);
  }
  ESP.restart();
}

void loadConfig() {
  cfgSsid = prefs.getString("ssid", "");
  cfgPass = prefs.getString("pass", "");
  cfgKey  = prefs.getString("okey", "");
  cfgRepo = prefs.getString("repo", "");
  if (cfgRepo.indexOf('/') < 1) cfgRepo = DEFAULT_REPO;   // репозиторій за замовчуванням
}

// ============================ ОНОВЛЕННЯ ПО WI-FI (OTA) ============================
void otaProgress(size_t done, size_t total) {
  static uint32_t last = 0;
  if (millis() - last < 300 && done < total) return;
  last = millis();
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_7x13_t_cyrillic);
  u8g2.drawUTF8(0, 12, "Оновлення...");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawFrame(0, 30, 128, 14);
  if (total) u8g2.drawBox(2, 32, (int)((uint64_t)124 * done / total), 10);
  u8g2.sendBuffer();
}

// Завантажує прошивку з GitHub Release "latest" і встановлює її. Репозиторій має бути публічним.
bool githubUpdate(String& msg) {
  if (cfgRepo.indexOf('/') < 1) { msg = "Не вказано GitHub-репозиторій (власник/назва)"; return false; }
  stopRadioStream();
  String url = "https://github.com/" + cfgRepo + "/releases/download/latest/" + FW_ASSET;
  Serial.println("OTA: " + url);
  WiFiClientSecure c;
  c.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(20000);
  if (!http.begin(c, url)) { msg = "Не вдалося почати запит"; return false; }
  int code = http.GET();
  if (code != 200) { msg = "GitHub відповів: HTTP " + String(code) + " (перевірте репозиторій і що збірка завершилась)"; http.end(); return false; }
  int len = http.getSize();
  if (len < 100000) { msg = "Файл прошивки підозріло малий"; http.end(); return false; }
  if (!Update.begin(len)) { msg = "Немає місця для оновлення (потрібна OTA-схема розділів)"; http.end(); return false; }
  Update.onProgress(otaProgress);
  size_t w = Update.writeStream(*http.getStreamPtr());
  http.end();
  if ((int)w != len) { Update.abort(); msg = "Завантажено лише " + String(w) + " з " + String(len) + " байт"; return false; }
  if (!Update.end(true)) { msg = String("Помилка завершення: ") + Update.errorString(); return false; }
  msg = "Оновлено. Перезапуск...";
  return true;
}

void startWebServer() {
  webSrv = new WebServer(80);
  MDNS.begin("voice");                                       // http://voice.local (на Windows 7 потрібен Bonjour) - або за IP з екрана
  auto authOk = []() -> bool {
    if (webSrv->authenticate("admin", AP_PASS)) return true;   // логін admin, пароль = AP_PASS
    webSrv->requestAuthentication();
    return false;
  };
  webSrv->on("/", HTTP_GET, [authOk]() {
    if (!authOk()) return;
    String h = "<!DOCTYPE html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
               "<title>Voice</title><style>body{font-family:sans-serif;max-width:460px;margin:20px auto;padding:0 12px}"
               "input,button{padding:10px;margin:6px 0;font-size:16px}</style><h2>Голосовий помічник</h2>";
    h += String("<p>Версія: ") + FW_VERSION + "<br>IP: " + WiFi.localIP().toString() +
         "<br>Станція: " + stations[curStation].name + "</p>";
    h += "<h3>Оновити з GitHub</h3><p>Репозиторій: " + htmlEscape(cfgRepo.length() ? cfgRepo : String("(не вказано)")) + "</p>"
         "<form method=POST action=/gh><button>Оновити з GitHub</button></form>";
    h += String("<h3>Голосове звертання</h3><p>Зараз: <b>") + (wakeOn ? "увімкнено" : "вимкнено") + "</b></p>"
         "<form method=POST action=/wake><input type=hidden name=on value=" + (wakeOn ? "0" : "1") + ">"
         "<button>" + (wakeOn ? "Вимкнути" : "Увімкнути") + "</button></form>";
    h += String("<h3>Слово-активатор</h3><p>") + (wkLearning ? "<b>Зараз іде навчання - дивіться на екран плати</b><br>" : "") + "Навчено: <b>" + (wkTplCount ? "так" : "ні") + "</b>"
         "<br>Остання відстань: " + (wkLastDist > 1e6f || wkLastDist < 0 ? String("-") : String(wkLastDist, 1)) + ", поріг: " + String(wkThr * WK_SENS_MUL[wkSens], 1) +
         "<br>Рівень шуму: " + String((int)noiseFloor) + "</p>"
         "<form method=POST action=/learn><button>Навчити слово «Привіт, Робот»</button></form>"
         "<form method=POST action=/sens>Чутливість: <select name=v>";
    for (int q = 0; q < 5; q++) h += String("<option value=") + q + (q == wkSens ? " selected>" : ">") + (q + 1) + "</option>";
    h += "</select> <button>Зберегти</button></form><p><small>1 - рідше реагує, 5 - легше реагує.</small></p>";
    h += "<form method=POST action=/mictest><button>Тест мікрофона (25 с, дивіться на екран плати)</button></form>";
    h += "<h3>Оновити з файлу .bin</h3>"
         "<form method=POST action=/update enctype='multipart/form-data'><input type=file name=fw accept='.bin'><br>"
         "<button>Завантажити прошивку</button></form>"
         "<p><small>Потрібен файл <b>*.ino.bin</b> (не merged).</small></p>";
    webSrv->send(200, "text/html; charset=utf-8", h);
  });
  webSrv->on("/wake", HTTP_POST, [authOk]() {
    if (!authOk()) return;
    wakeOn = (webSrv->arg("on") == "1");
    prefs.putBool("wake", wakeOn);
    webSrv->sendHeader("Location", "/");
    webSrv->send(303);
  });
  webSrv->on("/learn", HTTP_POST, [authOk]() {
    if (!authOk()) return;
    learnRequested = true;
    webSrv->sendHeader("Location", "/");
    webSrv->send(303);
  });
  webSrv->on("/mictest", HTTP_POST, [authOk]() {
    if (!authOk()) return;
    micTestRequested = true;
    webSrv->sendHeader("Location", "/");
    webSrv->send(303);
  });
  webSrv->on("/sens", HTTP_POST, [authOk]() {
    if (!authOk()) return;
    int v = webSrv->arg("v").toInt();
    if (v >= 0 && v <= 4) { wkSens = v; prefs.putUChar("wsens", (uint8_t)v); }
    webSrv->sendHeader("Location", "/");
    webSrv->send(303);
  });
  webSrv->on("/gh", HTTP_POST, [authOk]() {
    if (!authOk()) return;
    String msg;
    otaBusy = true;
    bool ok = githubUpdate(msg);
    if (!ok) otaBusy = false;
    webSrv->send(200, "text/html; charset=utf-8", "<meta charset=utf-8><meta name=viewport content='width=device-width'><p>" + htmlEscape(msg) + "</p><a href='/'>Назад</a>");
    if (ok) { delay(1000); ESP.restart(); }
    else showStatus("Помилка оновлення", msg);
  });
  webSrv->on("/update", HTTP_POST, [authOk]() {
    if (!authOk()) return;
    bool ok = !Update.hasError();
    if (!ok) otaBusy = false;
    webSrv->send(200, "text/html; charset=utf-8", ok ? "<meta charset=utf-8><p>Готово, перезапуск...</p>" : "<meta charset=utf-8><p>Помилка оновлення</p><a href='/'>Назад</a>");
    if (ok) { delay(1000); ESP.restart(); }
  }, []() {
    HTTPUpload& up = webSrv->upload();
    if (up.status == UPLOAD_FILE_START) {
      otaBusy = true;
      stopRadioStream();
      Update.onProgress(otaProgress);
      Update.begin(UPDATE_SIZE_UNKNOWN);
    } else if (up.status == UPLOAD_FILE_WRITE) {
      Update.write(up.buf, up.currentSize);
    } else if (up.status == UPLOAD_FILE_END) {
      Update.end(true);
    }
  });
  webSrv->begin();
}

void setup() {
  quietSpk();
  Serial.begin(115200);
  pinMode(PIN_TALK, INPUT_PULLUP);
  pinMode(PIN_VOL_DN, INPUT_PULLUP);
  pinMode(PIN_VOL_UP, INPUT_PULLUP);

  u8g2.begin();
  u8g2.setBusClock(400000);
  u8g2.enableUTF8Print();
  showStatus((String("Запуск v") + FW_VERSION).c_str());

  recBuf = (uint8_t*)ps_malloc(MAX_REC_BYTES);
  if (!recBuf) {
    showStatus("Немає PSRAM", "Tools > PSRAM > OPI PSRAM");
    while (true) delay(1000);
  }

  prefs.begin("voice", false);
  curStation = prefs.getInt("st", 0);
  if (curStation < 0 || curStation >= STATION_COUNT) curStation = 0;
  wakeOn = prefs.getBool("wake", false);
  wkInit();
  wkLoad();
  volume = prefs.getUChar("vol", VOL_DEFAULT);
  if (volume > VOL_STEPS) volume = VOL_DEFAULT;

  out = new AudioOutputI2S();
  out->SetPinout(PIN_SPK_BCLK, PIN_SPK_LRC, PIN_SPK_DOUT);
  out->SetOutputModeMono(true);
  applyVolume();

  loadConfig();
  bool forcePortal = (digitalRead(PIN_VOL_DN) == LOW);      // VOL- при вмиканні = налаштування
  if (forcePortal || cfgSsid.length() == 0 || cfgKey.length() < 10) runConfigPortal();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  wifiMulti.addAP(cfgSsid.c_str(), cfgPass.c_str());
  showStatus("Wi-Fi", cfgSsid);
  uint32_t t0 = millis();
  while (wifiMulti.run() != WL_CONNECTED && millis() - t0 < 25000) delay(200);
  if (WiFi.status() != WL_CONNECTED) {
    showStatus("Немає Wi-Fi", "Відкриваю налаштування");
    delay(1500);
    runConfigPortal();
  }
  startWebServer();
  {                                                        // діагностика: версія й стан кнопок (3 с)
    char l2[48];
    snprintf(l2, sizeof(l2), "G0=%d G39=%d G40=%d", digitalRead(PIN_TALK), digitalRead(PIN_VOL_DN), digitalRead(PIN_VOL_UP));
    showStatus((String("Версія ") + FW_VERSION).c_str(), l2);
    delay(3000);
  }
  beep(660, 120);                                          // сигнал готовності й перевірка динаміка
  beep(880, 160);
  Serial.printf("Версія %s, IP %s\n", FW_VERSION, WiFi.localIP().toString().c_str());
}

void loop() {
  if (webSrv) webSrv->handleClient();
  {
    static uint32_t lastQuiet = 0;
    if (!(rMp3 && rMp3->isRunning()) && millis() - lastQuiet > 300) { lastQuiet = millis(); quietSpk(); }
  }
  if (digitalRead(PIN_TALK) == HIGH) {
    talkArmed = true;
  } else if (talkArmed && millis() > 8000) {              // перші 8 с після запуску кнопка ігнорується
    showStatus("Кнопка BOOT", "натиснута");                // діагностика: плата бачить натискання
    bool held = true;                                      // кнопка має бути стабільно натиснута 200 мс
    for (int i = 0; i < 10 && held; i++) { delay(20); if (digitalRead(PIN_TALK) == HIGH) held = false; }
    if (held) handleTalk();
  }

  if (micTestRequested && !otaBusy) { micTestRequested = false; micTest(); }
  if (learnRequested && !otaBusy) { learnRequested = false; learnWord(); }
  if (WAKE_ENABLED && wakeOn && wkTplCount > 0 && !otaBusy && WiFi.status() == WL_CONNECTED && !radioWanted && millis() > wakeCooldownUntil) {
    wakeStep();
  } else if (wakeMicOn) {
    micStop(); wakeMicOn = false;
  }

  bool dn = (digitalRead(PIN_VOL_DN) == LOW), up = (digitalRead(PIN_VOL_UP) == LOW);
  if (dn && !volDnPrev) setVolume((int)volume - 1);
  if (up && !volUpPrev) setVolume((int)volume + 1);
  volDnPrev = dn; volUpPrev = up;

  if (WiFi.status() != WL_CONNECTED) {
    if (rMp3) stopRadioStream();
    if (millis() - lastWifiTry > 5000) { lastWifiTry = millis(); wifiMulti.run(); }
  } else if (radioWanted) {
    if (rMp3 && rMp3->isRunning()) {
      if (!rMp3->loop()) {                 // потік обірвався
        stopRadioStream();
        radioRetryAt = millis() + 3000;
      }
    } else if (millis() >= radioRetryAt) {
      startRadioStream();
    }
  }

  uint32_t now = millis();
  if (now - lastDraw > 250) { lastDraw = now; drawIdle(); }

  if (prefsDirty && now - prefsDirtyAt > 3000) {
    prefsDirty = false;
    prefs.putInt("st", curStation);
    prefs.putUChar("vol", volume);
  }
}
