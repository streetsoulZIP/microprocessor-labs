#include <WiFi.h>
#include <WebServer.h>

constexpr uint8_t LDR_PIN = 34;
constexpr uint8_t LED_PINS[] = {16, 17, 18};
bool ledStates[3] = {};
WebServer server(80);

#if __has_include("wifi_local.h")
#include "wifi_local.h"
#else
constexpr char WIFI_SSID[] = "Wokwi-GUEST";
constexpr char WIFI_PASSWORD[] = "";
#endif

#if __has_include("http_checks.h")
#include "http_checks.h"
#endif

float estimateLux(int raw) {
  // The Wokwi module has a 10 kΩ pull-up and the LDR on the GND side.
  const float voltageRatio = constrain(raw, 1, 4094) / 4095.0f;
  const float resistance = 10000.0f * voltageRatio / (1.0f - voltageRatio);
  return 10.0f * powf(50000.0f / resistance, 1.0f / 0.7f);
}

void handleRoot() {
  const int raw = analogRead(LDR_PIN);
  String page;
  page.reserve(3800);
  page += R"html(<!doctype html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Люксметр ESP32</title>
<style>
*{box-sizing:border-box}
body{margin:0;background:#f0f4f3;color:#19352e;font:16px/1.5 system-ui,sans-serif}
main{max-width:780px;margin:auto;padding:36px 20px}
h1{font-size:clamp(28px,6vw,42px);line-height:1.15;margin:0 0 24px}
h2{font-size:20px;margin:26px 0 12px}
.reading,article{background:#fff;border:1px solid #d5e0dc;border-radius:12px;padding:18px}
.reading{display:flex;align-items:flex-end;justify-content:space-between;gap:14px;flex-wrap:wrap}
.label,small{color:#465f57}.number{font-size:32px;font-weight:700;line-height:1.2}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:12px}
article{border-top:4px solid var(--led)}
header{display:flex;justify-content:space-between;align-items:center;gap:8px}
.state{color:#52655e}.state.on{color:#14633d;font-weight:700}
.actions{display:flex;gap:8px;margin-top:12px}
button,.refresh{font:inherit;border:1px solid #aebfb8;border-radius:7px;padding:6px 10px;
background:#fff;color:#19352e;cursor:pointer;text-decoration:none}
button:hover,.refresh:hover{background:#e2eee8}
button:focus-visible,.refresh:focus-visible{outline:2px solid #256b4f;outline-offset:2px}
</style></head><body><main>
<h1>Люксметр ESP32</h1>
<section class="reading" aria-label="Показания датчика"><div>
<div class="label">Освещённость</div><div class="number"><span id="lux">)html";
  page += String(estimateLux(raw), 1);
  page += R"html(</span> лк</div><small>АЦП <span id="raw">)html";
  page += String(raw);
  page += R"html(</span> / 4095</small></div><a class="refresh" href="/">Обновить</a></section>
<h2>Светодиоды</h2><section class="grid">)html";
  constexpr const char *colors[] = {"#be4d49", "#357c59", "#416ca5"};
  constexpr const char *names[] = {"красный", "зелёный", "синий"};
  for (uint8_t i = 0; i < 3; i++) {
    const String led(i + 1);
    page += "<article style='--led:" + String(colors[i]) + "'><header><strong>LED " + led;
    page += "</strong><span id='state" + led + "' class='state";
    page += ledStates[i] ? " on'>ВКЛ" : "'>ВЫКЛ";
    page += "</span></header><small>GPIO " + String(LED_PINS[i]) + " · " + names[i] + "</small>";
    page += "<form class='actions' method='post'><button formaction='/L" + led + "_ON'>ВКЛ</button>";
    page += "<button formaction='/L" + led + "_OFF'>ВЫКЛ</button></form></article>";
  }
  page += "</section></main></body></html>";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html; charset=utf-8", page);
  Serial.printf("L07:READ RAW=%d LUX=%.1f\n", raw, estimateLux(raw));
}

void setLed(uint8_t index, bool on) {
  ledStates[index] = on;
  digitalWrite(LED_PINS[index], on ? HIGH : LOW);
  server.sendHeader("Location", "/");
  server.send(303);
  Serial.printf("L07:LED %u=%u\n", index + 1, on);
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  analogSetPinAttenuation(LDR_PIN, ADC_11db);
  for (uint8_t pin : LED_PINS) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("L07:WIFI");
  while (WiFi.status() != WL_CONNECTED) {
    delay(250);
    Serial.print('.');
  }
  Serial.println();
  Serial.print("L07:IP ");
  Serial.println(WiFi.localIP());

  server.on("/", HTTP_GET, handleRoot);
  for (uint8_t i = 0; i < 3; i++) {
    const String route = "/L" + String(i + 1);
    server.on(route + "_ON", HTTP_POST, [i] { setLed(i, true); });
    server.on(route + "_OFF", HTTP_POST, [i] { setLed(i, false); });
  }
  server.onNotFound([] { server.send(404, "text/plain", "Not found"); });
  server.begin();
  Serial.println("L07:HTTP READY");
#if __has_include("http_checks.h")
  xTaskCreate(runHttpChecks, "http-checks", 6144, nullptr, 1, nullptr);
#endif
}

void loop() {
  server.handleClient();
  delay(1);
}
