/*
 * LED matrix message display  (ESP32 + 4x MAX7219 8x8 modules, FC16 type)
 *
 * How it works
 * ------------
 *  - A background task (CPU core 0) polls a Firebase Realtime Database via
 *    its REST API every 10 s. Expected JSON at /display.json:
 *        { "message":     "...", "brightness":     5, "on":     true,
 *          "message_lea": "...", "brightness_lea": 5, "on_lea": true }
 *    The LEA_DEVICE switch below decides which set of fields is used.
 *  - The Arduino loop (CPU core 1) does nothing but drive the display
 *    animation. Because the HTTPS request runs on the other core, the
 *    scrolling no longer freezes while data is being fetched.
 *  - A new message is only swapped in after the current scroll pass has
 *    finished, so text never jumps mid-scroll.
 *  - Brightness and on/off are applied immediately.
 *  - Firebase delivers text as UTF-8 (ä = 2 bytes). The MD_MAX72xx default
 *    font stores characters >= 128 in Latin-1 order (ä = 0xE4, ß = 0xDF),
 *    so the text is converted UTF-8 -> Latin-1 before it is displayed.
 *
 * Libraries: MD_Parola, MD_MAX72XX, ArduinoJson (v6 or v7)
 */
 
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <MD_Parola.h>
#include <MD_MAX72xx.h>
#include <SPI.h>
 
// ============================================================================
// Hardware
// ============================================================================
 
#define HARDWARE_TYPE MD_MAX72XX::FC16_HW  // the common blue "4 in 1" modules
#define MAX_DEVICES   4                    // number of chained 8x8 blocks
 
// Wiring (unchanged): CLK -> GPIO18, DIN -> GPIO23, CS -> GPIO5.
// 18/23 are the ESP32's default hardware SPI (VSPI) pins, so we can use the
// hardware-SPI constructor, which is much faster than the software
// bit-banging the old 5-argument constructor used.
#define CS_PIN 5
 
MD_Parola display(HARDWARE_TYPE, CS_PIN, MAX_DEVICES);
 
// ============================================================================
// Configuration
// ============================================================================
 
// >>> WHICH DISPLAY IS THIS? Set before flashing. <<<
//   false = Stian's display -> reads message / brightness / on
//   true  = Lea's display   -> reads message_lea / brightness_lea / on_lea
const bool LEA_DEVICE = false;
 
const char* WIFI_SSID = "A1-68CB0A11";
const char* WIFI_PASS = "vnNeoRJwXVm7k5";
 
// Both displays read the same database node; LEA_DEVICE picks the fields.
const char* FIREBASE_URL =
  "https://lea-led-display-default-rtdb.firebaseio.com/display.json";
 
// Field names in Firebase, built from LEA_DEVICE ("message" or "message_lea")
const char*  KEY_SUFFIX     = LEA_DEVICE ? "_lea" : "";
const String KEY_MESSAGE    = String("message")    + KEY_SUFFIX;
const String KEY_BRIGHTNESS = String("brightness") + KEY_SUFFIX;
const String KEY_ON         = String("on")         + KEY_SUFFIX;
 
const uint32_t POLL_INTERVAL_MS = 10000;  // how often Firebase is checked
const uint32_t HTTP_TIMEOUT_MS  = 5000;   // give up on a hanging request
const uint16_t SCROLL_SPEED     = 100;    // ms per animation frame (lower = faster)
const size_t   MSG_MAX          = 256;    // max. message length incl. '\0'
 
// ============================================================================
// Shared state: written by the fetch task, read by loop()
// ============================================================================
 
// Spinlock protecting the shared variables, because two cores access them.
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
 
char             pendingMsg[MSG_MAX] = "HELLO";  // latest text from Firebase
volatile uint8_t pendingBrightness   = 5;        // 0..15 (MAX7219 range)
volatile bool    pendingOn           = true;
 
// ============================================================================
// Display state: used only by loop()
// ============================================================================
 
// IMPORTANT: MD_Parola does not copy the text, it only keeps a POINTER to it
// while scrolling. That is why the text lives in a fixed buffer that is only
// changed between scroll passes. (The old code passed message.c_str() of a
// String that was reassigned every 10 s -> dangling pointer, garbage/crash.)
char    displayBuf[MSG_MAX];
bool    displayOn         = true;
uint8_t currentBrightness = 255;  // 255 = "not set yet", forces first update
 
// ============================================================================
// UTF-8 -> Latin-1 conversion (for ä ö ü Ä Ö Ü ß and other Latin-1 chars)
// ============================================================================
//
// UTF-8 encodes U+0080..U+00FF as two bytes: 0xC2 or 0xC3, then 0x80..0xBF.
// Latin-1 code = (lowest 2 bits of byte 1) << 6 | (lowest 6 bits of byte 2).
// Example: 'ä' = C3 A4  ->  (0x03 << 6) | 0x24 = 0xE4.
// Characters outside Latin-1 (emoji, €, ...) are replaced by '?'.
 
void utf8ToLatin1(const char* in, char* out, size_t outSize)
{
  size_t o = 0;
 
  while (*in && o < outSize - 1)
  {
    uint8_t c = (uint8_t)*in++;
 
    if (c < 0x80)
    {
      out[o++] = (char)c;  // plain ASCII, copy as is
    }
    else if ((c == 0xC2 || c == 0xC3) && ((uint8_t)*in & 0xC0) == 0x80)
    {
      uint8_t c2 = (uint8_t)*in++;
      out[o++] = (char)(((c & 0x03) << 6) | (c2 & 0x3F));
    }
    else
    {
      // Unsupported character: skip its continuation bytes, show '?'
      while (((uint8_t)*in & 0xC0) == 0x80) in++;
      out[o++] = '?';
    }
  }
 
  out[o] = '\0';
}
 
// ============================================================================
// WiFi
// ============================================================================
 
void connectWiFi()
{
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);  // the ESP32 reconnects by itself after drops
  WiFi.begin(WIFI_SSID, WIFI_PASS);
 
  display.displayText("WIFI", PA_CENTER, SCROLL_SPEED, 0,
                      PA_SCROLL_LEFT, PA_SCROLL_LEFT);
 
  // Keep animating while waiting. The old code set the text but never
  // called displayAnimate() in this loop, so "WIFI" was never visible.
  while (WiFi.status() != WL_CONNECTED)
  {
    if (display.displayAnimate())  // true = one scroll pass finished
    {
      display.displayReset();      // start "WIFI" again
    }
    delay(1);
  }
 
  Serial.print("WiFi connected, IP: ");
  Serial.println(WiFi.localIP());
}
 
// ============================================================================
// Firebase polling task (runs forever on core 0)
// ============================================================================
 
void fetchTask(void* parameter)
{
  WiFiClientSecure client;
 
  // Firebase uses HTTPS. setInsecure() skips the certificate check, which is
  // fine for reading a display text. (Without a client the behaviour of
  // http.begin(url) with HTTPS depends on the ESP32 core version.)
  client.setInsecure();
 
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
 
  for (;;)
  {
    if (WiFi.status() == WL_CONNECTED && http.begin(client, FIREBASE_URL))
    {
      int httpCode = http.GET();
 
      if (httpCode == HTTP_CODE_OK)
      {
        String payload = http.getString();
 
        // 1024 bytes: enough for a 256-char message plus the other fields.
        // (In ArduinoJson v7 this name is deprecated but still compiles.)
        StaticJsonDocument<1024> doc;
        DeserializationError error = deserializeJson(doc, payload);
 
        if (!error)
        {
          // "| default" = value to use if the field is missing or has the
          // wrong type. The old code would turn the display off
          // (on = false) and set brightness 0 if a field was missing.
          const char* msg = doc[KEY_MESSAGE]    | "";
          int  brightness = doc[KEY_BRIGHTNESS] | 5;
          bool on         = doc[KEY_ON]         | true;
 
          char converted[MSG_MAX];
          utf8ToLatin1(msg, converted, sizeof(converted));
 
          // Hand the new values over to loop()
          portENTER_CRITICAL(&stateMux);
          strlcpy(pendingMsg, converted, sizeof(pendingMsg));
          pendingBrightness = (uint8_t)constrain(brightness, 0, 15);
          pendingOn         = on;
          portEXIT_CRITICAL(&stateMux);
        }
        else
        {
          Serial.print("JSON error: ");
          Serial.println(error.c_str());
        }
      }
      else
      {
        Serial.print("HTTP error: ");
        Serial.println(httpCode);  // negative = connection problem
      }
 
      http.end();
    }
 
    vTaskDelay(pdMS_TO_TICKS(POLL_INTERVAL_MS));  // sleep without blocking
  }
}
 
// ============================================================================
// Setup & loop
// ============================================================================
 
void setup()
{
  Serial.begin(115200);
 
  display.begin();
  display.setIntensity(5);
  display.displayClear();
 
  connectWiFi();
 
  // Show "ONLINE" once; afterwards loop() switches to the Firebase text.
  strlcpy(displayBuf, "ONLINE", sizeof(displayBuf));
  display.displayText(displayBuf, PA_CENTER, SCROLL_SPEED, 0,
                      PA_SCROLL_LEFT, PA_SCROLL_LEFT);
 
  // Start the polling task on core 0 (loop() runs on core 1).
  // 8 KB stack: TLS + JSON need a fair amount of memory.
  xTaskCreatePinnedToCore(fetchTask, "fetch", 8192, nullptr, 1, nullptr, 0);
}
 
void loop()
{
  // --- Brightness: apply immediately, but only when it changed ---
  uint8_t brightness = pendingBrightness;
  if (brightness != currentBrightness)
  {
    display.setIntensity(brightness);
    currentBrightness = brightness;
  }
 
  // --- On/off: shutdown mode turns the LEDs off but keeps the content ---
  bool on = pendingOn;
  if (on != displayOn)
  {
    displayOn = on;
    display.displayShutdown(!on);
  }
 
  if (!displayOn)
  {
    delay(10);  // nothing to animate, don't spin at 100 % CPU
    return;
  }
 
  // --- Animation: advance one step; true = scroll pass finished ---
  if (display.displayAnimate())
  {
    // Safe moment to replace the text: MD_Parola is not reading it now.
    portENTER_CRITICAL(&stateMux);
    strlcpy(displayBuf, pendingMsg, sizeof(displayBuf));
    portEXIT_CRITICAL(&stateMux);
 
    display.displayText(displayBuf, PA_CENTER, SCROLL_SPEED, 0,
                        PA_SCROLL_LEFT, PA_SCROLL_LEFT);
  }
}
 
