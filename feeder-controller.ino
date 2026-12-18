// ESP8266 - Alimentador Mimi WiFi (V2.1)
//  - Hora via SNTP nativo (assíncrono, não bloqueia o servidor) enviada ao Mega 1x/min: "T=<epoch local>"
//  - Estado (última alimentação, intervalo, duração) vem do Mega por "STATUS=..."; o ESP não guarda nada
//  - index.html (LittleFS) é servido como arquivo estático; os valores dinâmicos vêm de GET /status (JSON)
//  - Comandos por POST em /api/feed, /api/interval, /api/quantity e /api/window (rotas antigas por GET seguem funcionando)
//  - Protocolo completo documentado no topo de automatic-feeder.ino (Mega)
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266mDNS.h>
#include <LittleFS.h>
#include <ctype.h>
#include <time.h>

// ******************************************************
// --- CREDENCIAIS DE WiFi ---
// ******************************************************
const char* SSID_NAME = "Mojo Dojo Casa House";
const char* PASSWORD = "rockstaRxD0123";
// ******************************************************

// --- Segurança ---
const char* SECRET_TOKEN = "COMIDA";   // chave digitada na página (maiúsculas/minúsculas tanto faz)
const char* OTA_USER = "admin";
const char* OTA_PASS = "rockstar";      // senha do /update (OTA); separada do token da página
const uint8_t MAX_BAD_TOKENS = 5;       // erros seguidos de token antes de bloquear...
const unsigned long BLOCK_MS = 60000UL; // ...por quanto tempo (1 min)

// --- Rede ---
const char* HOSTNAME = "comedouro";     // acesso em http://comedouro.local (além do IP)
const bool WIFI_SEM_ECONOMIA = true;    // true: páginas respondem mais rápido (consome um pouco mais). false: modem sleep

// --- Lógica ---
const long UTC_OFFSET_S = -3L * 3600L;  // Brasil (sem horário de verão)
const unsigned long MIN_VALID_EPOCH = 1700000000UL;
const unsigned long MEGA_TIMEOUT_MS = 150000UL;   // Mega responde a cada minuto; 2,5 min sem resposta = fora do ar
const unsigned long MANUAL_FEED_EXTRA_LOCK_MS = 3000UL;

// --- Espelho do estado do Mega (atualizado por STATUS=...) ---
int FEED_INTERVAL_HOURS = 4;
int FEED_DURATION_MS = 1000;
int windowStart = 7;                    // horário de funcionamento (quem manda é o Mega): [windowStart, windowEnd)
int windowEnd = 21;                     // 21 = até 20:59; 24 = até 23:59
unsigned long megaLastFeed = 0;         // epoch local da última alimentação (0 = desconhecida)
unsigned int megaFeeds = 0;             // contador de alimentações do Mega (o site usa p/ confirmar)
bool megaClockOk = false;
bool megaSeen = false;
unsigned long lastMegaMsg = 0;

// --- Buffer serial (Mega -> ESP) ---
char rxBuf[64];
uint8_t rxLen = 0;
bool rxOverflow = false;

// --- Servidor / rede ---
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;
WiFiEventHandler gotIpHandler;
volatile bool needNtp = false;
volatile bool needMdns = false;
bool mdnsRunning = false;
bool fsOk = false;

// --- Proteções ---
uint8_t badTokens = 0;
unsigned long blockedUntil = 0;
unsigned long feedLockUntil = 0;

// ----------------------------------------------------------------------
// UTILITÁRIOS
// ----------------------------------------------------------------------

bool deadlinePassed(unsigned long deadline) {
    return (long)(millis() - deadline) >= 0;
}

bool megaAlive() {
    return megaSeen && (millis() - lastMegaMsg) < MEGA_TIMEOUT_MS;
}

// Epoch no fuso local, ou false se o SNTP ainda não sincronizou
bool localTime(unsigned long* out) {
    time_t now = time(nullptr);
    if (now < (time_t)MIN_VALID_EPOCH) return false;
    *out = (unsigned long)((int64_t)now + UTC_OFFSET_S);
    return true;
}

bool validWindow(long s, long e) {
    return s >= 0 && s <= 23 && e >= 1 && e <= 24 && s < e;
}

// Instante (epoch local) da próxima alimentação prevista, ou 0 se ainda não dá para saber.
// Mesma regra do Mega: passou 1 intervalo desde a última E está dentro de windowStart..windowEnd.
unsigned long nextFeedLocal(unsigned long local) {
    if (!megaSeen || megaLastFeed == 0) return 0;

    unsigned long cand = megaLastFeed + (unsigned long)FEED_INTERVAL_HOURS * 3600UL;
    if (cand < local) cand = local;                       // atrasada: sai assim que a janela abrir

    unsigned long dayStart = cand - cand % 86400UL;
    int h = (int)((cand % 86400UL) / 3600UL);
    if (h >= windowEnd) cand = dayStart + 86400UL + (unsigned long)windowStart * 3600UL;
    else if (h < windowStart) cand = dayStart + (unsigned long)windowStart * 3600UL;
    return cand;
}

// ----------------------------------------------------------------------
// COMUNICAÇÃO SERIAL COM O MEGA
// ----------------------------------------------------------------------

void sendTimeToMega(unsigned long local) {
    Serial.print(F("T="));
    Serial.println(local);
}

bool parseStatus(const char* s) {
    char* e;
    unsigned long last = strtoul(s, &e, 10);   if (*e != ',') return false; s = e + 1;
    long interval = strtol(s, &e, 10);         if (*e != ',') return false; s = e + 1;
    long quantity = strtol(s, &e, 10);         if (*e != ',') return false; s = e + 1;
    long feeds = strtol(s, &e, 10);            if (*e != ',') return false; s = e + 1;
    long clockOk = strtol(s, &e, 10);
    if (interval < 1 || interval > 24 || quantity < 100 || quantity > 5000) return false;

    // Horário de funcionamento (V22.1 em diante). Se o Mega for mais antigo e não mandar, fica o último valor.
    long ws = windowStart, we = windowEnd;
    if (*e == ',') {
        s = e + 1;
        ws = strtol(s, &e, 10);                if (*e != ',') return false; s = e + 1;
        we = strtol(s, &e, 10);
        if (!validWindow(ws, we)) return false;
    }

    megaLastFeed = last;
    FEED_INTERVAL_HOURS = (int)interval;
    FEED_DURATION_MS = (int)quantity;
    megaFeeds = (unsigned int)feeds;
    megaClockOk = (clockOk != 0);
    windowStart = (int)ws;
    windowEnd = (int)we;
    return true;
}

void parseMegaLine(const char* msg) {
    if (strncmp(msg, "STATUS=", 7) != 0) return;     // lixo de boot, linha cortada etc.
    if (!parseStatus(msg + 7)) return;

    megaSeen = true;
    lastMegaMsg = millis();

    // Mega ligou/reiniciou sem relógio: manda a hora já, sem esperar o próximo minuto
    unsigned long local;
    if (!megaClockOk && localTime(&local)) sendTimeToMega(local);
}

void pollMega() {
    while (Serial.available()) {
        char c = Serial.read();
        if (c == '\r') continue;
        if (c == '\n') {
            if (!rxOverflow && rxLen > 0) {
                rxBuf[rxLen] = '\0';
                parseMegaLine(rxBuf);
            }
            rxLen = 0;
            rxOverflow = false;
        } else if (rxLen < sizeof(rxBuf) - 1) {
            rxBuf[rxLen++] = c;
        } else {
            rxOverflow = true;      // linha grande demais: descarta até o próximo \n
        }
    }
}

// Manda a hora ao Mega quando o minuto vira (sem criar nenhum String)
void clockTick() {
    static unsigned long lastCheck = 0;
    static unsigned long lastMinute = 0;

    unsigned long ms = millis();
    if (ms - lastCheck < 250UL) return;
    lastCheck = ms;

    unsigned long local;
    if (!localTime(&local)) return;
    if (local / 60UL != lastMinute) {
        lastMinute = local / 60UL;
        sendTimeToMega(local);
    }
}

// Enquanto o Mega não responder, pergunta o estado a cada 10 s (ESP reiniciou, Mega reiniciou, cabo solto...)
void megaSyncTick() {
    static unsigned long lastAsk = 0;
    if (megaAlive()) return;
    unsigned long ms = millis();
    if (ms - lastAsk < 10000UL) return;
    lastAsk = ms;
    Serial.println(F("SYNC"));
}

// ----------------------------------------------------------------------
// SERVIDOR HTTP
// ----------------------------------------------------------------------

void sendJson(int code, bool ok, const char* msg) {
    char buf[200];
    snprintf(buf, sizeof(buf), "{\"ok\":%s,\"msg\":\"%s\"}", ok ? "true" : "false", msg);
    server.sendHeader("Cache-Control", "no-store");
    server.send(code, "application/json", buf);
}

// Comparação sem diferenciar maiúsculas e sem sair cedo no primeiro caractere errado
bool tokenOk(const String& t) {
    size_t n = strlen(SECRET_TOKEN);
    uint8_t diff = (t.length() != n) ? 1 : 0;
    for (size_t i = 0; i < n; i++) {
        char a = (i < t.length()) ? t[i] : 0;
        if (toupper((unsigned char)a) != toupper((unsigned char)SECRET_TOKEN[i])) diff |= 1;
    }
    return diff == 0;
}

// Valida o token; em caso de erro já responde e devolve false
bool authorize() {
    if (blockedUntil != 0 && !deadlinePassed(blockedUntil)) {
        sendJson(429, false, "Muitas tentativas erradas. Aguarde 1 minuto.");
        return false;
    }
    if (!tokenOk(server.arg("token"))) {
        if (++badTokens >= MAX_BAD_TOKENS) {
            badTokens = 0;
            blockedUntil = millis() + BLOCK_MS;
            if (blockedUntil == 0) blockedUntil = 1;
        }
        sendJson(403, false, "Token inválido ou não fornecido.");
        return false;
    }
    badTokens = 0;
    return true;
}

void handleRoot() {
    if (!fsOk) {
        server.send(500, "text/plain", "LittleFS indisponivel.");
        return;
    }
    // Se existir index.html.gz (gzip do index.html) ele é servido no lugar: ~70% menos bytes no ar
    bool gz = LittleFS.exists("/index.html.gz");
    File f = LittleFS.open(gz ? "/index.html.gz" : "/index.html", "r");
    if (!f) {
        server.send(500, "text/plain", "index.html nao encontrado. Envie a pasta data/ para o LittleFS.");
        return;
    }
    if (gz) server.sendHeader("Content-Encoding", "gzip");
    server.sendHeader("Cache-Control", "no-cache");
    server.streamFile(f, "text/html");
    f.close();
}

void handleStatus() {
    unsigned long local = 0;
    bool timeOk = localTime(&local);

    char clk[8] = "--:--";
    char nextAt[8] = "--:--";
    long lastS = -1;
    long nextS = -1;

    if (timeOk) {
        snprintf(clk, sizeof(clk), "%02lu:%02lu", (local / 3600UL) % 24UL, (local / 60UL) % 60UL);
        if (megaLastFeed != 0 && local >= megaLastFeed) lastS = (long)(local - megaLastFeed);
        unsigned long nxt = nextFeedLocal(local);
        if (nxt != 0) {
            nextS = (long)(nxt - local);
            snprintf(nextAt, sizeof(nextAt), "%02lu:%02lu", (nxt / 3600UL) % 24UL, (nxt / 60UL) % 60UL);
        }
    }

    char buf[360];
    snprintf(buf, sizeof(buf),
        "{\"interval\":%d,\"quantity\":%d,\"feeds\":%u,\"mega\":%s,\"clock_ok\":%s,"
        "\"time\":\"%s\",\"last_s\":%ld,\"next_s\":%ld,\"next_at\":\"%s\","
        "\"start\":%d,\"end\":%d,\"rssi\":%d,\"heap\":%lu,\"up\":%lu}",
        FEED_INTERVAL_HOURS, FEED_DURATION_MS, megaFeeds,
        megaAlive() ? "true" : "false",
        (timeOk && megaClockOk) ? "true" : "false",
        clk, lastS, nextS, nextAt,
        windowStart, windowEnd, (int)WiFi.RSSI(),
        (unsigned long)ESP.getFreeHeap(), millis() / 1000UL);

    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", buf);
}

void handleFeedNow() {
    if (!authorize()) return;

    // Evita alimentar duas vezes por clique duplo / reenvio enquanto o motor ainda está girando
    if (feedLockUntil != 0 && !deadlinePassed(feedLockUntil)) {
        sendJson(429, false, "Alimentação em andamento. Aguarde alguns segundos.");
        return;
    }
    feedLockUntil = millis() + (unsigned long)FEED_DURATION_MS + MANUAL_FEED_EXTRA_LOCK_MS;
    if (feedLockUntil == 0) feedLockUntil = 1;

    Serial.println(F("FEED_NOW"));
    sendJson(200, true, "Comando enviado ao alimentador.");
}

void handleFeedTime() {
    if (!authorize()) return;

    long v = server.arg("value").toInt();
    if (v < 1 || v > 24) {
        sendJson(400, false, "Valor de intervalo deve ser entre 1 e 24 horas.");
        return;
    }
    Serial.print(F("TIME="));
    Serial.println(v);

    char msg[64];
    snprintf(msg, sizeof(msg), "Intervalo enviado: %ld h.", v);
    sendJson(200, true, msg);
}

void handleFeedQuantity() {
    if (!authorize()) return;

    long v = server.arg("value").toInt();
    if (v < 100 || v > 5000) {
        sendJson(400, false, "Valor de duração deve ser entre 100 e 5000 ms.");
        return;
    }
    Serial.print(F("FEED_QUANTITY="));
    Serial.println(v);

    char msg[64];
    snprintf(msg, sizeof(msg), "Duração enviada: %ld ms.", v);
    sendJson(200, true, msg);
}

// Só dígitos, 1 ou 2 caracteres ("", "abc", "-1", "7.5" e "007" são recusados)
bool parseHourArg(const String& a, long* out) {
    if (a.length() < 1 || a.length() > 2) return false;
    long v = 0;
    for (unsigned i = 0; i < a.length(); i++) {
        if (a[i] < '0' || a[i] > '9') return false;
        v = v * 10 + (a[i] - '0');
    }
    *out = v;
    return true;
}

void handleWindow() {
    if (!authorize()) return;

    long s, e;
    if (!parseHourArg(server.arg("start"), &s) || !parseHourArg(server.arg("end"), &e) || !validWindow(s, e)) {
        sendJson(400, false, "Horário inválido: o início vai de 0 a 23, o fim de 1 a 24, e o início precisa ser antes do fim.");
        return;
    }
    Serial.print(F("WINDOW="));
    Serial.print(s);
    Serial.print(',');
    Serial.println(e);

    char msg[64];
    snprintf(msg, sizeof(msg), "Horário enviado: %02ld:00 às %02ld:00.", s, e);
    sendJson(200, true, msg);
}

void handleNotFound() {
    server.send(404, "text/plain", "404: Nao Encontrado.");
}

// ----------------------------------------------------------------------
// SETUP / LOOP
// ----------------------------------------------------------------------

void setup() {
    Serial.begin(115200);

    for (int i = 0; i < 3 && !fsOk; i++) {
        fsOk = LittleFS.begin();
        if (!fsOk) delay(100);
    }
    // Se o LittleFS falhar o servidor sobe mesmo assim (/status e OTA continuam funcionando)

    // Conexão WiFi sem bloquear: o resto do sistema já funciona enquanto conecta/reconecta sozinho
    WiFi.persistent(false);                 // não regrava a flash a cada begin()
    WiFi.mode(WIFI_STA);
    WiFi.hostname(HOSTNAME);
    WiFi.setAutoReconnect(true);
    if (WIFI_SEM_ECONOMIA) WiFi.setSleepMode(WIFI_NONE_SLEEP);
    gotIpHandler = WiFi.onStationModeGotIP([](const WiFiEventStationModeGotIP&) {
        needNtp = true;                     // (re)inicia SNTP e mDNS quando ganhar IP
        needMdns = true;
    });
    WiFi.begin(SSID_NAME, PASSWORD);

    // --- Rotas ---
    server.on("/", HTTP_GET, handleRoot);
    server.on("/status", HTTP_GET, handleStatus);
    server.on("/api/feed", HTTP_POST, handleFeedNow);
    server.on("/api/interval", HTTP_POST, handleFeedTime);
    server.on("/api/quantity", HTTP_POST, handleFeedQuantity);
    server.on("/api/window", HTTP_POST, handleWindow);
    // Rotas antigas (aceitam GET): mantidas só para atalhos/favoritos que já existam.
    // Se não usa, apague as 3 linhas: GET com efeito colateral pode disparar sem querer (pré-carregamento, histórico).
    server.on("/feed/now", handleFeedNow);
    server.on("/feedTime", handleFeedTime);
    server.on("/feedQuantity", handleFeedQuantity);
    server.on("/favicon.ico", []() { server.send(204); });
    server.onNotFound(handleNotFound);

    // --- Endpoint OTA (/update) protegido por usuário e senha ---
    httpUpdater.setup(&server, "/update", OTA_USER, OTA_PASS);

    server.begin();
}

void loop() {
    server.handleClient();
    if (mdnsRunning) MDNS.update();

    pollMega();

    if (WiFi.status() == WL_CONNECTED) {
        if (needNtp) {
            needNtp = false;
            configTime(0, 0, "pool.ntp.org", "a.st1.ntp.br", "time.google.com");   // SNTP em segundo plano
        }
        if (needMdns) {
            mdnsRunning = MDNS.begin(HOSTNAME);
            needMdns = !mdnsRunning;        // tenta de novo no próximo loop se falhar
            if (mdnsRunning) MDNS.addService("http", "tcp", 80);
        }
    }

    clockTick();
    megaSyncTick();
}
