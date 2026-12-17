#include <ESP8266WiFi.h>
#include <WiFiClient.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <LittleFS.h>
#include <NTPClient.h>
#include <WiFiUdp.h>

// ******************************************************
// --- CREDENCIAIS DE WiFi ---
// ******************************************************
const char* SSID_NAME = "Mojo Dojo Casa House";
const char* PASSWORD = "rockstaRxD0123";
// ******************************************************

// --- Configurações de Segurança e Lógica ---
const String SECRET_TOKEN = "COMIDA";
const char* OTA_USER = "admin";
int FEED_INTERVAL_HOURS = 4;
int FEED_DURATION_MS = 900;
int megaLastFeedHour = -1;
bool megaIsInitialized = false;

// --- Constantes de Tempo ---
const int START_HOUR = 7;
const int END_HOUR = 20;
const unsigned long ONE_SECOND_MS = 1000UL;
const unsigned long ONE_MINUTE_MS = 60 * ONE_SECOND_MS;
const unsigned long ONE_HOUR_S = 3600UL;

// --- Variáveis de Estado ---
int lastMinute = -1;
String megaSerialBuffer = "";
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;

// NTP Client Setup (Timezone do Brasil: -3 horas)
const long utcOffsetInSeconds = -10800;
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", utcOffsetInSeconds);

// --- Protótipos de Funções ---
void send_time_interval(int value);
void send_feed_duration(int value);
void send_feed_now();
void handleRoot();
void handleFeedNow();
void handleFeedTime();
void handleFeedQuantity();
void handleNotFound();
void serveIndexHtml(String token, String alert, int fTime, int fQty);
void updateTime();
void send_feedback_and_refresh(String alert_message, String token_value, int fTime, int fQty);
String getNextFeedTimeDisplay(int lastHour, int intervalHours);
bool isTokenValid(String token);
void parseMegaResponse(String msg);

// ----------------------------------------------------------------------
// FUNÇÕES DE TEMPO E COMUNICAÇÃO SERIAL (ESP -> MEGA)
// ----------------------------------------------------------------------

void updateTime() {
    int minute = timeClient.getFormattedTime().substring(3, 5).toInt();
    if (minute != lastMinute) {
        timeClient.update();
        Serial.println(timeClient.getFormattedTime());
        lastMinute = minute;
    }
}

void send_time_interval(int value) {
    String command = "TIME=" + String(value);
    Serial.println(command);
}

void send_feed_duration(int value) {
    String command = "FEED_QUANTITY=" + String(value);
    Serial.println(command);
}

void send_feed_now() {
    timeClient.update();
    String command = "FEED_NOW=" + timeClient.getFormattedTime();
    Serial.println(command);
}

// ----------------------------------------------------------------------
// FUNÇÃO DE PARSING (MEGA -> ESP)
// ----------------------------------------------------------------------

void parseMegaResponse(String msg) {
    msg.trim();

    int eqPos = msg.indexOf('=');
    if (eqPos == -1) return;
    int value = msg.substring(eqPos + 1).toInt();

    if (msg.startsWith("LAST_HOUR=")) {
        megaLastFeedHour = value;
        megaIsInitialized = true;
    }
    else if (msg.startsWith("INIT_HOUR=")) {
        megaLastFeedHour = value;
        if (value != -1) megaIsInitialized = true;
    }
    else if (msg.startsWith("INIT_INTERVAL=")) {
        FEED_INTERVAL_HOURS = value;
    }
    else if (msg.startsWith("INIT_QUANTITY=")) {
        FEED_DURATION_MS = value;
    }
    else if (msg.startsWith("ACK_TIME=")) {
        FEED_INTERVAL_HOURS = value;
    }
    else if (msg.startsWith("ACK_QUANTITY=")) {
        FEED_DURATION_MS = value;
    }
}

// ----------------------------------------------------------------------
// FUNÇÃO PRINCIPAL: SETUP
// ----------------------------------------------------------------------

void setup() {
    Serial.begin(115200);

    // --- Inicialização Robusta do LittleFS ---
    const int MAX_LITTLEFS_TRIES = 5;
    bool littleFS_ok = false;

    for (int i = 0; i < MAX_LITTLEFS_TRIES; i++) {
        if (LittleFS.begin()) {
            littleFS_ok = true;
            break;
        }
        delay(100);
        yield();
    }

    if (!littleFS_ok) {
        return;
    }

    // --- Conexão WiFi Robusta e Silenciosa ---
    WiFi.mode(WIFI_STA);
    WiFi.begin(SSID_NAME, PASSWORD);

    int maxTries = 120;
    while (WiFi.status() != WL_CONNECTED && maxTries > 0) {
        delay(500);
        yield();
        maxTries--;
    }

    if (WiFi.status() == WL_CONNECTED) {
        timeClient.begin();
        timeClient.update();
        updateTime();
    }

    // --- Configuração das Rotas do Servidor ---
    server.on("/", handleRoot);
    server.on("/feed/now", handleFeedNow);
    server.on("/feedTime", handleFeedTime);
    server.on("/feedQuantity", handleFeedQuantity);
    server.on("/favicon.ico", []() { server.send(204); });
    server.onNotFound(handleNotFound);

    // --- Endpoint OTA (/update) protegido por usuário e senha ---
    httpUpdater.setup(&server, "/update", OTA_USER, SECRET_TOKEN);

    server.begin();
}

// ----------------------------------------------------------------------
// FUNÇÃO PRINCIPAL: LOOP
// ----------------------------------------------------------------------

void loop() {
    server.handleClient();

    // 1. Manutenção da Conexão WiFi (Assíncrona)
    if (WiFi.status() != WL_CONNECTED) {
        static unsigned long lastReconnectAttempt = 0;
        if (millis() - lastReconnectAttempt > 10000) {
            WiFi.begin(SSID_NAME, PASSWORD);
            lastReconnectAttempt = millis();
        }
    } else {
        // 2. Sincronização de Tempo (NTP -> Mega)
        updateTime();
    }

    // 3. Ouvir respostas do Mega (Mega -> ESP)
    while (Serial.available()) {
        char c = Serial.read();
        megaSerialBuffer += c;
        if (c == '\n') {
            parseMegaResponse(megaSerialBuffer);
            megaSerialBuffer = "";
        }
    }
}

// ----------------------------------------------------------------------
// FUNÇÕES DE SERVIDOR E ROTEAMENTO
// ----------------------------------------------------------------------

bool isTokenValid(String token) {
    token.toUpperCase();
    return (token == SECRET_TOKEN);
}

String getNextFeedTimeDisplay(int lastHour, int intervalHours) {
    if (!megaIsInitialized) {
        return "Sincronizando com Mega...";
    }

    int currentHour = timeClient.getHours();
    int currentMinute = timeClient.getMinutes();

    int nextFeedHour = lastHour + intervalHours;
    if (nextFeedHour >= 24) {
        nextFeedHour -= 24;
    }

    if (nextFeedHour >= END_HOUR || nextFeedHour < START_HOUR) {
        nextFeedHour = START_HOUR;
    }

    int currentTotalMinutes = currentHour * 60 + currentMinute;
    int nextTotalMinutes = nextFeedHour * 60;
    int diffMinutes = nextTotalMinutes - currentTotalMinutes;

    if (diffMinutes < 0) {
        if (currentHour == nextFeedHour) {
            diffMinutes = 0;
        } else {
            diffMinutes += 24 * 60;
        }
    }

    int h_restantes = diffMinutes / 60;
    int m_restantes = diffMinutes % 60;

    String result = "";
    if (h_restantes > 0) result += String(h_restantes) + "h ";
    result += String(m_restantes) + "m";
    return "Em " + result;
}

void send_feedback_and_refresh(String alert_message, String token_value, int fTime, int fQty) {
    String html = "<!DOCTYPE html><html><head>";
    html += "<meta http-equiv=\"refresh\" content=\"5; url=/\">";
    html += "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">";
    html += "<title>Processando...</title>";
    html += "<style>";
    html += "body{font-family:'Arial', sans-serif;margin:0;padding:20px;background-color:#f8f9fa;color:#495057; text-align: center;}";
    html += ".alert-success, .alert-warning{padding:12px;border-radius:6px;margin-bottom:15px;font-weight:bold; display: inline-block;}";
    html += ".alert-success{background-color:#d4edda;color:#155724;border:1px solid #c3e6cb;}";
    html += ".alert-warning{background-color:#f8d7da;color:#721c24;border:1px solid #f5c6cb;}";
    html += "</style></head><body>";

    String alertClass = (alert_message.startsWith("SUCESSO")) ? "alert-success" : "alert-warning";
    html += "<div class=\"" + alertClass + "\"><p>";
    html += alert_message;
    html += "</p></div>";

    html += "<p>Redirecionando em 5 segundos...</p>";
    html += "</body></html>";

    server.send(200, "text/html", html);
}

void serveIndexHtml(String token, String alert, int fTime, int fQty) {
    File file = LittleFS.open("/index.html", "r");
    if (!file) {
        server.send(500, "text/plain", "ERRO: index.html nao encontrado.");
        return;
    }

    String nextTimeDisplay = getNextFeedTimeDisplay(megaLastFeedHour, FEED_INTERVAL_HOURS);
    String fTimeStr = String(fTime);
    String fQtyStr = String(fQty);

    server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "text/html", "");

    String line;
    line.reserve(256);

    while (file.available()) {
        line = file.readStringUntil('\n');
        line += "\n";

        line.replace("[LAST_TOKEN_VALUE]", "");
        line.replace("[FEED_TIME]", fTimeStr);
        line.replace("[FEED_QUANTITY]", fQtyStr);
        line.replace("[NEXT_FEED_TIME]", nextTimeDisplay);

        if (line.length() > 0) {
            server.sendContent(line);
        }
        yield();
    }

    file.close();
    server.sendContent("");
}

void handleRoot() {
    serveIndexHtml("", "", FEED_INTERVAL_HOURS, FEED_DURATION_MS);
}

void handleFeedNow() {
    String token = server.arg("token");
    String alert = "";

    if (isTokenValid(token)) {
        send_feed_now();
        alert = "SUCESSO: Alimento dispensado manualmente! Comando enviado: FEED_NOW";
    } else {
        alert = "ERRO: Token invalido ou nao fornecido.";
    }

    send_feedback_and_refresh(alert, token, FEED_INTERVAL_HOURS, FEED_DURATION_MS);
}

void handleFeedTime() {
    String pathValue = server.arg("value");
    String token = server.arg("token");
    String alert = "";
    int newTime = pathValue.toInt();

    if (!isTokenValid(token)) {
        alert = "ERRO: Token invalido ou nao fornecido.";
    } else if (newTime >= 1 && newTime <= 24) {
        send_time_interval(newTime);
        alert = "SUCESSO: Intervalo de alimentacao definido para " + String(newTime) + " horas.";
    } else {
        alert = "ERRO: Valor de intervalo deve ser entre 1 e 24 horas.";
    }

    send_feedback_and_refresh(alert, token, FEED_INTERVAL_HOURS, FEED_DURATION_MS);
}

void handleFeedQuantity() {
    String pathValue = server.arg("value");
    String token = server.arg("token");
    String alert = "";
    int newQty = pathValue.toInt();

    if (!isTokenValid(token)) {
        alert = "ERRO: Token invalido ou nao fornecido.";
    } else if (newQty >= 100 && newQty <= 5000) {
        send_feed_duration(newQty);
        alert = "SUCESSO: Duracao da alimentacao definida para " + String(newQty) + " ms.";
    } else {
        alert = "ERRO: Valor de duracao deve ser entre 100 e 5000 ms.";
    }

    send_feedback_and_refresh(alert, token, FEED_INTERVAL_HOURS, FEED_DURATION_MS);
}

void handleNotFound() {
    server.send(404, "text/plain", "404: Nao Encontrado.");
}
